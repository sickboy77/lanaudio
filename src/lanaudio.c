/*
 * lanaudio - ultra low latency audio streaming over LAN
 *
 * Captures audio from any sound card and sends it as uncompressed PCM over
 * UDP, or receives such a stream and plays it on any sound card.
 *
 * Latency design:
 *   - no codec (raw 16-bit PCM, a LAN has plenty of bandwidth),
 *   - tiny packets (64 frames = 1.3 ms at 48 kHz by default),
 *   - packets are sent directly from the audio callback (no extra queue),
 *   - small, adaptive jitter buffer on the receiver,
 *   - clock drift between the two sound cards is compensated by a very
 *     gentle, continuous resampling (PI controller on the buffer fill),
 *     so the buffer never slowly grows (latency creep) or drains (clicks).
 *
 * License: MIT
 */
#define _GNU_SOURCE
#include <portaudio.h>
#include <pa_linux_alsa.h>

#include <arpa/inet.h>
#include <ctype.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <math.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#ifndef LANAUDIO_VERSION
#define LANAUDIO_VERSION "1.0.0"
#endif

#define PKT_MAGIC        0x4C4E4131u /* "LNA1" */
#define PKT_FMT_S16LE    1
#define DEFAULT_PORT     46000
#define MAX_CHANNELS     8
#define MAX_PAYLOAD      1400        /* stay below a 1500 byte Ethernet MTU */
#define RING_FRAMES      32768       /* power of two */

struct pkt_hdr {
    uint32_t magic;    /* network order */
    uint32_t seq;      /* network order */
    uint32_t rate;     /* network order */
    uint16_t frames;   /* network order */
    uint8_t  channels;
    uint8_t  fmt;
} __attribute__((packed));

static volatile sig_atomic_t g_running = 1;
static void on_signal(int sig) { (void)sig; g_running = 0; }

/* ------------------------------------------------------------------------ */
/* options                                                                  */
/* ------------------------------------------------------------------------ */

struct opts {
    const char *device;
    const char *host;      /* send: destination */
    const char *bind_addr; /* recv: local address */
    const char *group;     /* recv: multicast group */
    int port;
    int rate;
    int channels;
    int frames;            /* frames per packet / audio buffer */
    double dev_latency_ms; /* <0 = device default low latency */
    double jitter_ms;      /* recv: safety margin in the buffer */
    int verbose;
};

static void usage(FILE *f)
{
    fprintf(f,
"lanaudio %s - ultra low latency audio streaming over LAN\n"
"\n"
"Usage:\n"
"  lanaudio list                         list sound devices\n"
"  lanaudio send [options] HOST          capture and send to HOST\n"
"  lanaudio recv [options]               receive and play\n"
"\n"
"Common options:\n"
"  -d, --device NAME|NUM    sound device (number from 'list', or part of its\n"
"                           name or API name, e.g. USB, hw:1, JACK).\n"
"                           Default: system default device\n"
"  -p, --port PORT          UDP port (default %d)\n"
"  -f, --frames N           frames per packet / audio buffer (default 64,\n"
"                           = 1.3 ms at 48 kHz). Smaller = lower latency\n"
"  -L, --device-latency MS  latency requested from the sound card\n"
"                           (default: the card's 'low latency' value)\n"
"  -v, --verbose            print statistics every second\n"
"\n"
"Send options:\n"
"  -r, --rate HZ            sample rate (default 48000)\n"
"  -c, --channels N         channels, 1-%d (default 2)\n"
"  HOST may be a unicast, broadcast or multicast (e.g. 239.0.0.1) address.\n"
"\n"
"Receive options:\n"
"  -j, --jitter MS          safety margin of the jitter buffer (default 2 ms).\n"
"                           Grows automatically by 1 ms after each dropout\n"
"                           and slowly shrinks back. Use 10-20 on Wi-Fi\n"
"  -b, --bind ADDR          local address to listen on (default all)\n"
"  -g, --group ADDR         join a multicast group\n"
"\n"
"Examples:\n"
"  machine A:  lanaudio recv -v\n"
"  machine B:  lanaudio send -d USB 192.168.1.20\n",
        LANAUDIO_VERSION, DEFAULT_PORT, MAX_CHANNELS);
}

static int parse_opts(int argc, char **argv, struct opts *o)
{
    static const struct option lo[] = {
        {"device", required_argument, 0, 'd'},
        {"port", required_argument, 0, 'p'},
        {"rate", required_argument, 0, 'r'},
        {"channels", required_argument, 0, 'c'},
        {"frames", required_argument, 0, 'f'},
        {"device-latency", required_argument, 0, 'L'},
        {"jitter", required_argument, 0, 'j'},
        {"bind", required_argument, 0, 'b'},
        {"group", required_argument, 0, 'g'},
        {"verbose", no_argument, 0, 'v'},
        {"help", no_argument, 0, 'h'},
        {0, 0, 0, 0}};
    int c;
    while ((c = getopt_long(argc, argv, "d:p:r:c:f:L:j:b:g:vh", lo, NULL)) != -1) {
        switch (c) {
        case 'd': o->device = optarg; break;
        case 'p': o->port = atoi(optarg); break;
        case 'r': o->rate = atoi(optarg); break;
        case 'c': o->channels = atoi(optarg); break;
        case 'f': o->frames = atoi(optarg); break;
        case 'L': o->dev_latency_ms = atof(optarg); break;
        case 'j': o->jitter_ms = atof(optarg); break;
        case 'b': o->bind_addr = optarg; break;
        case 'g': o->group = optarg; break;
        case 'v': o->verbose = 1; break;
        case 'h': usage(stdout); exit(0);
        default: usage(stderr); return -1;
        }
    }
    if (optind < argc) o->host = argv[optind++];
    if (o->port <= 0 || o->port > 65535) { fprintf(stderr, "bad port\n"); return -1; }
    if (o->channels < 1 || o->channels > MAX_CHANNELS) { fprintf(stderr, "channels must be 1-%d\n", MAX_CHANNELS); return -1; }
    if (o->rate < 8000 || o->rate > 192000) { fprintf(stderr, "bad sample rate\n"); return -1; }
    if (o->frames < 8) { fprintf(stderr, "frames must be >= 8\n"); return -1; }
    if (o->jitter_ms < 0.5) o->jitter_ms = 0.5;
    return 0;
}

/* ------------------------------------------------------------------------ */
/* helpers                                                                  */
/* ------------------------------------------------------------------------ */

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static int pa_check(PaError e, const char *what)
{
    if (e != paNoError) {
        fprintf(stderr, "%s: %s\n", what, Pa_GetErrorText(e));
        return -1;
    }
    return 0;
}

static void try_realtime(void)
{
    struct sched_param sp = {.sched_priority = 70};
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != 0) {
        /* not fatal: works without, just slightly less robust under load */
    }
    /* lock memory only when allowed without limit: with a small
       RLIMIT_MEMLOCK, MCL_FUTURE would make later allocations fail */
    struct rlimit rl;
    if (getrlimit(RLIMIT_MEMLOCK, &rl) == 0 && rl.rlim_cur == RLIM_INFINITY)
        mlockall(MCL_CURRENT | MCL_FUTURE);
}

static int ci_contains(const char *hay, const char *needle)
{
    size_t n = strlen(needle);
    for (; *hay; hay++)
        if (strncasecmp(hay, needle, n) == 0) return 1;
    return 0;
}

/* want_input: 1 = capture device, 0 = playback device */
static PaDeviceIndex find_device(const char *spec, int want_input)
{
    int n = Pa_GetDeviceCount();
    if (!spec || !*spec)
        return want_input ? Pa_GetDefaultInputDevice() : Pa_GetDefaultOutputDevice();

    char *end;
    long idx = strtol(spec, &end, 10);
    if (*end == '\0') {
        if (idx < 0 || idx >= n) return paNoDevice;
        return (PaDeviceIndex)idx;
    }
    for (int i = 0; i < n; i++) {
        const PaDeviceInfo *di = Pa_GetDeviceInfo(i);
        int ch = want_input ? di->maxInputChannels : di->maxOutputChannels;
        const PaHostApiInfo *hi = Pa_GetHostApiInfo(di->hostApi);
        if (ch > 0 && (ci_contains(di->name, spec) ||
                       (hi && ci_contains(hi->name, spec)))) return i;
    }
    return paNoDevice;
}

static void enable_alsa_rt(PaStream *s, PaDeviceIndex dev)
{
    const PaDeviceInfo *di = Pa_GetDeviceInfo(dev);
    const PaHostApiInfo *hi = Pa_GetHostApiInfo(di->hostApi);
    if (hi && hi->type == paALSA) PaAlsa_EnableRealtimeScheduling(s, 1);
}

static int cmd_list(void)
{
    int n = Pa_GetDeviceCount();
    PaDeviceIndex di_in = Pa_GetDefaultInputDevice();
    PaDeviceIndex di_out = Pa_GetDefaultOutputDevice();
    printf(" Num  In Out  Rate    LowLat  API    Name\n");
    for (int i = 0; i < n; i++) {
        const PaDeviceInfo *d = Pa_GetDeviceInfo(i);
        const PaHostApiInfo *h = Pa_GetHostApiInfo(d->hostApi);
        double ll = d->maxInputChannels ? d->defaultLowInputLatency
                                        : d->defaultLowOutputLatency;
        printf("%s%3d  %2d %3d  %6.0f  %5.1fms  %-6s %s\n",
               (i == di_in || i == di_out) ? "*" : " ", i,
               d->maxInputChannels, d->maxOutputChannels, d->defaultSampleRate,
               ll * 1000.0, h ? h->name : "?", d->name);
    }
    printf("\n* = system default. Use the number or part of the name with -d.\n");
    return 0;
}

/* ------------------------------------------------------------------------ */
/* sender                                                                   */
/* ------------------------------------------------------------------------ */

struct sender {
    int sock;
    struct sockaddr_in dst;
    int channels;
    int rate;
    int frames;  /* max frames per packet */
    uint32_t seq;
    uint8_t buf[sizeof(struct pkt_hdr) + MAX_PAYLOAD];
    atomic_ulong sent, errors, cb_overflows;
};

static int send_cb(const void *input, void *output, unsigned long nframes,
                   const PaStreamCallbackTimeInfo *ti,
                   PaStreamCallbackFlags flags, void *user)
{
    (void)output; (void)ti;
    struct sender *s = user;
    const int16_t *in = input;
    if (flags & paInputOverflow) atomic_fetch_add(&s->cb_overflows, 1);
    if (!in) return paContinue;

    unsigned long off = 0;
    while (off < nframes) {
        unsigned long n = nframes - off;
        if (n > (unsigned long)s->frames) n = s->frames;

        struct pkt_hdr *h = (struct pkt_hdr *)s->buf;
        h->magic = htonl(PKT_MAGIC);
        h->seq = htonl(s->seq++);
        h->rate = htonl((uint32_t)s->rate);
        h->frames = htons((uint16_t)n);
        h->channels = (uint8_t)s->channels;
        h->fmt = PKT_FMT_S16LE;

        uint16_t *p = (uint16_t *)(s->buf + sizeof(*h));
        const int16_t *src = in + off * s->channels;
        size_t ns = n * s->channels;
        for (size_t i = 0; i < ns; i++) p[i] = htole16((uint16_t)src[i]);

        size_t len = sizeof(*h) + ns * 2;
        if (sendto(s->sock, s->buf, len, MSG_DONTWAIT,
                   (struct sockaddr *)&s->dst, sizeof(s->dst)) < 0)
            atomic_fetch_add(&s->errors, 1);
        else
            atomic_fetch_add(&s->sent, 1);
        off += n;
    }
    return paContinue;
}

static int cmd_send(struct opts *o)
{
    if (!o->host) { fprintf(stderr, "send: destination HOST missing\n\n"); usage(stderr); return 1; }

    static struct sender s;
    s.channels = o->channels;
    s.rate = o->rate;
    s.frames = o->frames;
    int max_frames = MAX_PAYLOAD / (2 * o->channels);
    if (s.frames > max_frames) s.frames = max_frames; /* split into several packets */

    /* destination */
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_DGRAM}, *ai;
    char portstr[16];
    snprintf(portstr, sizeof portstr, "%d", o->port);
    int r = getaddrinfo(o->host, portstr, &hints, &ai);
    if (r != 0) { fprintf(stderr, "cannot resolve %s: %s\n", o->host, gai_strerror(r)); return 1; }
    memcpy(&s.dst, ai->ai_addr, sizeof(s.dst));
    freeaddrinfo(ai);

    s.sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (s.sock < 0) { perror("socket"); return 1; }
    int one = 1, tos = 0xB8 /* DSCP EF */, prio = 6;
    setsockopt(s.sock, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
    setsockopt(s.sock, IPPROTO_IP, IP_TOS, &tos, sizeof tos);
    setsockopt(s.sock, SOL_SOCKET, SO_PRIORITY, &prio, sizeof prio);
    if (IN_MULTICAST(ntohl(s.dst.sin_addr.s_addr))) {
        unsigned char ttl = 1, loop = 1;
        setsockopt(s.sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
        setsockopt(s.sock, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof loop);
    }

    PaDeviceIndex dev = find_device(o->device, 1);
    if (dev == paNoDevice) { fprintf(stderr, "input device '%s' not found (see 'lanaudio list')\n", o->device ? o->device : "default"); return 1; }
    const PaDeviceInfo *di = Pa_GetDeviceInfo(dev);
    if (di->maxInputChannels < o->channels) {
        fprintf(stderr, "device '%s' has only %d input channel(s), use -c %d\n",
                di->name, di->maxInputChannels, di->maxInputChannels);
        return 1;
    }

    PaStreamParameters ip = {
        .device = dev,
        .channelCount = o->channels,
        .sampleFormat = paInt16,
        .suggestedLatency = o->dev_latency_ms >= 0 ? o->dev_latency_ms / 1000.0
                                                   : di->defaultLowInputLatency,
    };
    PaStream *st;
    if (pa_check(Pa_OpenStream(&st, &ip, NULL, o->rate, o->frames,
                               paClipOff | paDitherOff, send_cb, &s),
                 "open input stream")) return 1;
    enable_alsa_rt(st, dev);
    if (pa_check(Pa_StartStream(st), "start input stream")) return 1;

    const PaStreamInfo *si = Pa_GetStreamInfo(st);
    char dst[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &s.dst.sin_addr, dst, sizeof dst);
    fprintf(stderr, "Sending '%s' -> %s:%d  %d Hz, %d ch, %d frames/pkt (%.2f ms), card latency %.1f ms\n",
            di->name, dst, o->port, o->rate, o->channels, s.frames,
            1000.0 * s.frames / o->rate, si ? si->inputLatency * 1000.0 : -1.0);
    fprintf(stderr, "Ctrl+C to stop.\n");

    unsigned long last = 0;
    while (g_running && Pa_IsStreamActive(st) == 1) {
        sleep(1);
        if (o->verbose) {
            unsigned long sent = atomic_load(&s.sent);
            fprintf(stderr, "pkts/s %lu  send errors %lu  capture overflows %lu\n",
                    sent - last, atomic_load(&s.errors), atomic_load(&s.cb_overflows));
            last = sent;
        }
    }
    int failed = g_running; /* loop ended but nobody asked us to stop */
    if (failed) fprintf(stderr, "Audio input stream stopped unexpectedly (device removed?)\n");
    Pa_StopStream(st);
    Pa_CloseStream(st);
    close(s.sock);
    return failed ? 1 : 0;
}

/* ------------------------------------------------------------------------ */
/* receiver                                                                 */
/* ------------------------------------------------------------------------ */

struct receiver {
    /* ring buffer of float frames, single producer (network) / single
       consumer (audio callback), indices are monotonically increasing */
    float *ring;           /* RING_FRAMES * in_ch */
    int in_ch, out_ch, rate, pkt_frames;
    _Atomic uint64_t widx;
    _Atomic uint64_t ridx;

    /* consumer state (audio thread only).
       The controller regulates the LOWEST buffer fill seen in each window
       (the safety margin before an underrun) instead of the average fill.
       This works with regular hardware callbacks as well as with bursty
       sound servers (PipeWire/PulseAudio), and keeps latency minimal. */
    double frac;
    double integ;          /* integral term of the PI controller */
    double ratio;
    int buffering;
    double base_margin;    /* frames, from -j */
    double margin;         /* frames, current (grows after underruns) */
    double max_margin;
    double win_min;        /* lowest fill in current window */
    double win_len;        /* frames elapsed in current window */
    double win_avg_acc, win_avg_n;
    double quiet;          /* frames since last underrun */
    double kp, ki;

    /* stats */
    atomic_ulong underruns, skips, lost, late, pkts;
    _Atomic double stat_fill, stat_ratio, stat_margin;
};

static void rx_reset(struct receiver *r)
{
    atomic_store(&r->widx, 0);
    atomic_store(&r->ridx, 0);
    r->frac = 0;
    r->integ = 0;
    r->ratio = 1.0;
    r->buffering = 1;
    r->margin = r->base_margin;
    r->win_min = 1e18;
    r->win_len = r->win_avg_acc = r->win_avg_n = 0;
    r->quiet = 0;
    atomic_store(&r->stat_ratio, 1.0);
    atomic_store(&r->stat_margin, r->margin);
}

static void rx_underrun(struct receiver *r)
{
    r->buffering = 1;
    atomic_fetch_add(&r->underruns, 1);
    /* adaptive: every underrun buys 1 ms more safety margin */
    r->margin += r->rate * 0.001;
    if (r->margin > r->max_margin) r->margin = r->max_margin;
    r->quiet = 0;
    r->win_min = 1e18;
    r->win_len = r->win_avg_acc = r->win_avg_n = 0;
}

static int recv_cb(const void *input, void *output, unsigned long nframes,
                   const PaStreamCallbackTimeInfo *ti,
                   PaStreamCallbackFlags flags, void *user)
{
    (void)input; (void)ti; (void)flags;
    struct receiver *r = user;
    float *out = output;
    const int ic = r->in_ch, oc = r->out_ch;
    const uint64_t mask = RING_FRAMES - 1;

    uint64_t w = atomic_load_explicit(&r->widx, memory_order_acquire);
    uint64_t rd = atomic_load_explicit(&r->ridx, memory_order_relaxed);
    double avail = (double)(w - rd) - r->frac;

    if (r->buffering) {
        /* (re)start once margin + one packet + this callback are buffered */
        if (avail >= r->margin + r->pkt_frames + nframes) {
            r->buffering = 0;
        } else {
            memset(out, 0, nframes * oc * sizeof(float));
            atomic_store(&r->stat_fill, avail);
            return paContinue;
        }
    }

    const double ratio = r->ratio;
    unsigned long i = 0;
    for (; i < nframes; i++) {
        if (w - rd < 2) { rx_underrun(r); break; }
        const float *a = r->ring + (rd & mask) * ic;
        const float *b = r->ring + ((rd + 1) & mask) * ic;
        float f = (float)r->frac;
        float *o = out + i * oc;
        if (oc == 1 && ic > 1) {
            float s = 0;
            for (int c = 0; c < ic; c++) s += a[c] + (b[c] - a[c]) * f;
            o[0] = s / ic;
        } else {
            for (int c = 0; c < oc; c++) {
                int src = c % ic;
                o[c] = a[src] + (b[src] - a[src]) * f;
            }
        }
        r->frac += ratio;
        while (r->frac >= 1.0) { r->frac -= 1.0; rd++; }
    }
    if (i < nframes) {
        memset(out + i * oc, 0, (nframes - i) * oc * sizeof(float));
        atomic_store_explicit(&r->ridx, rd, memory_order_release);
        return paContinue;
    }

    /* fill level right after this callback = the dip we must protect */
    double after = (double)(w - rd) - r->frac;
    if (after < r->win_min) r->win_min = after;
    r->win_avg_acc += avail; r->win_avg_n += 1;
    r->win_len += nframes;
    r->quiet += nframes;

    /* slowly give back margin when it has been stable for 30 s */
    if (r->quiet > r->rate * 30.0 && r->margin > r->base_margin) {
        r->margin -= r->rate * 0.0005;
        if (r->margin < r->base_margin) r->margin = r->base_margin;
        r->quiet = r->rate * 20.0;
    }

    /* controller update every 500 ms */
    const double win = r->rate * 0.5;
    if (r->win_len >= win) {
        double err = r->win_min - r->margin;          /* frames */
        double dt = r->win_len / r->rate;
        if (err > r->rate * 0.050) {
            /* far too much latency (e.g. sender burst): jump forward */
            rd += (uint64_t)(err - r->rate * 0.001);
            r->integ = 0;
            atomic_fetch_add(&r->skips, 1);
        } else {
            r->integ += r->ki * err * dt;
            if (r->integ > 0.002) r->integ = 0.002;
            if (r->integ < -0.002) r->integ = -0.002;
            double rt = 1.0 + r->kp * err + r->integ;
            if (rt > 1.005) rt = 1.005;
            if (rt < 0.995) rt = 0.995;
            r->ratio = rt;
        }
        atomic_store(&r->stat_fill, r->win_avg_acc / r->win_avg_n);
        atomic_store(&r->stat_ratio, r->ratio);
        atomic_store(&r->stat_margin, r->margin);
        r->win_min = 1e18;
        r->win_len = r->win_avg_acc = r->win_avg_n = 0;
    }

    atomic_store_explicit(&r->ridx, rd, memory_order_release);
    return paContinue;
}

/* producer side: append frames to ring (drops if full) */
static void rx_write(struct receiver *r, const uint8_t *payload, int frames)
{
    uint64_t w = atomic_load_explicit(&r->widx, memory_order_relaxed);
    uint64_t rd = atomic_load_explicit(&r->ridx, memory_order_acquire);
    if (w - rd + frames > RING_FRAMES - 2) return; /* full, consumer will resync */
    const uint64_t mask = RING_FRAMES - 1;
    const int ic = r->in_ch;
    for (int i = 0; i < frames; i++) {
        float *dst = r->ring + ((w + i) & mask) * ic;
        if (payload) {
            const uint8_t *src = payload + (size_t)i * ic * 2;
            for (int c = 0; c < ic; c++) {
                int16_t v = (int16_t)(src[2 * c] | (src[2 * c + 1] << 8));
                dst[c] = v * (1.0f / 32768.0f);
            }
        } else {
            for (int c = 0; c < ic; c++) dst[c] = 0.0f;
        }
    }
    atomic_store_explicit(&r->widx, w + frames, memory_order_release);
}

static PaStream *rx_open(struct receiver *r, struct opts *o, PaDeviceIndex dev,
                         int rate, int ch, int pkt_frames)
{
    const PaDeviceInfo *di = Pa_GetDeviceInfo(dev);
    int oc = ch;
    if (ch == 1 && di->maxOutputChannels >= 2) oc = 2;  /* mono -> both speakers */
    if (oc > di->maxOutputChannels) oc = di->maxOutputChannels;

    r->in_ch = ch;
    r->out_ch = oc;
    r->rate = rate;
    free(r->ring);
    r->ring = calloc((size_t)RING_FRAMES * ch, sizeof(float));
    if (!r->ring) { perror("calloc"); return NULL; }

    r->pkt_frames = pkt_frames;
    r->base_margin = o->jitter_ms * rate / 1000.0;
    r->max_margin = r->base_margin + rate * 0.050;
    /* kp: 1 ms of error -> 300 ppm; ki: 1 ms of error integrates 100 ppm/s */
    r->kp = 0.3 / rate;
    r->ki = 0.1 / rate;
    rx_reset(r);

    PaStreamParameters op = {
        .device = dev,
        .channelCount = oc,
        .sampleFormat = paFloat32,
        .suggestedLatency = o->dev_latency_ms >= 0 ? o->dev_latency_ms / 1000.0
                                                   : di->defaultLowOutputLatency,
    };
    PaStream *st;
    if (pa_check(Pa_OpenStream(&st, NULL, &op, rate, o->frames, paClipOff | paDitherOff,
                               recv_cb, r),
                 "open output stream")) return NULL;
    enable_alsa_rt(st, dev);
    if (pa_check(Pa_StartStream(st), "start output stream")) { Pa_CloseStream(st); return NULL; }
    const PaStreamInfo *si = Pa_GetStreamInfo(st);
    fprintf(stderr, "Playing on '%s'  %d Hz, %d ch -> %d ch, safety margin %.1f ms, card latency %.1f ms\n",
            di->name, rate, ch, oc, o->jitter_ms,
            si ? si->outputLatency * 1000.0 : -1.0);
    return st;
}

static int cmd_recv(struct opts *o)
{
    PaDeviceIndex dev = find_device(o->device, 0);
    if (dev == paNoDevice) { fprintf(stderr, "output device '%s' not found (see 'lanaudio list')\n", o->device ? o->device : "default"); return 1; }

    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) { perror("socket"); return 1; }
    int one = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in la = {.sin_family = AF_INET, .sin_port = htons(o->port),
                             .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (o->bind_addr && inet_pton(AF_INET, o->bind_addr, &la.sin_addr) != 1) {
        fprintf(stderr, "bad bind address %s\n", o->bind_addr); return 1;
    }
    if (bind(sock, (struct sockaddr *)&la, sizeof la) < 0) { perror("bind"); return 1; }
    if (o->group) {
        struct ip_mreq mr = {0};
        if (inet_pton(AF_INET, o->group, &mr.imr_multiaddr) != 1) {
            fprintf(stderr, "bad multicast group %s\n", o->group); return 1;
        }
        mr.imr_interface.s_addr = htonl(INADDR_ANY);
        if (setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof mr) < 0) {
            perror("IP_ADD_MEMBERSHIP"); return 1;
        }
    }
    struct timeval tv = {.tv_sec = 0, .tv_usec = 250000};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

    try_realtime();

    fprintf(stderr, "Listening on UDP port %d%s%s, output '%s'. Ctrl+C to stop.\n",
            o->port, o->group ? ", group " : "", o->group ? o->group : "",
            Pa_GetDeviceInfo(dev)->name);

    static struct receiver r;
    PaStream *st = NULL;
    int cur_rate = 0, cur_ch = 0, have_seq = 0;
    uint32_t expect = 0;
    struct sockaddr_in cur_src = {0};
    double last_pkt = 0, last_stat = now_s();
    int silent_reported = 1;
    uint8_t buf[2048];

    while (g_running) {
        struct sockaddr_in src;
        socklen_t sl = sizeof src;
        ssize_t n = recvfrom(sock, buf, sizeof buf, 0, (struct sockaddr *)&src, &sl);
        double t = now_s();

        if (st && Pa_IsStreamActive(st) != 1) {
            fprintf(stderr, "Audio output stream stopped unexpectedly (device removed?)\n");
            Pa_CloseStream(st);
            close(sock);
            free(r.ring);
            return 1;
        }

        if (o->verbose && st && t - last_stat >= 1.0) {
            last_stat = t;
            fprintf(stderr, "buffer %5.2f ms (margin %4.1f)  drift %+7.1f ppm  pkts %lu  lost %lu  late %lu  underruns %lu  resyncs %lu\n",
                    1000.0 * atomic_load(&r.stat_fill) / r.rate,
                    1000.0 * atomic_load(&r.stat_margin) / r.rate,
                    (atomic_load(&r.stat_ratio) - 1.0) * 1e6,
                    atomic_exchange(&r.pkts, 0), atomic_load(&r.lost),
                    atomic_load(&r.late), atomic_load(&r.underruns),
                    atomic_load(&r.skips));
        }

        if (n < 0) {
            if (!silent_reported && t - last_pkt > 1.0) {
                fprintf(stderr, "No data from sender...\n");
                silent_reported = 1;
                have_seq = 0;
            }
            continue;
        }
        if ((size_t)n < sizeof(struct pkt_hdr)) continue;
        struct pkt_hdr *h = (struct pkt_hdr *)buf;
        if (ntohl(h->magic) != PKT_MAGIC || h->fmt != PKT_FMT_S16LE) continue;
        int rate = (int)ntohl(h->rate), ch = h->channels, fr = ntohs(h->frames);
        if (ch < 1 || ch > MAX_CHANNELS || rate < 8000 || rate > 192000) continue;
        if ((size_t)n < sizeof(*h) + (size_t)fr * ch * 2) continue;

        /* lock onto one sender; switch only if it went silent */
        if (cur_src.sin_port && (cur_src.sin_addr.s_addr != src.sin_addr.s_addr ||
                                 cur_src.sin_port != src.sin_port)) {
            if (t - last_pkt < 1.0) continue;
        }
        if (cur_src.sin_addr.s_addr != src.sin_addr.s_addr || cur_src.sin_port != src.sin_port) {
            char a[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &src.sin_addr, a, sizeof a);
            fprintf(stderr, "Receiving from %s:%d\n", a, ntohs(src.sin_port));
            cur_src = src;
            have_seq = 0;
        }
        last_pkt = t;
        silent_reported = 0;

        if (!st || rate != cur_rate || ch != cur_ch) {
            if (st) { Pa_StopStream(st); Pa_CloseStream(st); st = NULL; }
            st = rx_open(&r, o, dev, rate, ch, fr);
            if (!st) { close(sock); return 1; }
            cur_rate = rate; cur_ch = ch; have_seq = 0;
        }

        uint32_t seq = ntohl(h->seq);
        if (have_seq) {
            int32_t d = (int32_t)(seq - expect);
            if (d < 0) {
                if (d > -64) { atomic_fetch_add(&r.late, 1); continue; } /* late / duplicate */
                /* sender restarted: accept */
            } else if (d > 0 && d <= 32) {
                atomic_fetch_add(&r.lost, d);
                rx_write(&r, NULL, d * fr); /* keep timing: fill gap with silence */
            } else if (d > 32) {
                atomic_fetch_add(&r.lost, d);
            }
        }
        have_seq = 1;
        expect = seq + 1;
        atomic_fetch_add(&r.pkts, 1);
        rx_write(&r, buf + sizeof(*h), fr);
    }

    if (st) { Pa_StopStream(st); Pa_CloseStream(st); }
    close(sock);
    free(r.ring);
    return 0;
}

/* ------------------------------------------------------------------------ */

int main(int argc, char **argv)
{
    if (argc < 2) { usage(stderr); return 1; }
    const char *cmd = argv[1];
    if (!strcmp(cmd, "-h") || !strcmp(cmd, "--help") || !strcmp(cmd, "help")) { usage(stdout); return 0; }
    if (!strcmp(cmd, "-V") || !strcmp(cmd, "--version")) { printf("lanaudio %s\n", LANAUDIO_VERSION); return 0; }

    struct opts o = {.port = DEFAULT_PORT, .rate = 48000, .channels = 2, .frames = 64,
                     .dev_latency_ms = -1, .jitter_ms = 2.0};
    if (parse_opts(argc - 1, argv + 1, &o) < 0) return 1;

    struct sigaction sa = {.sa_handler = on_signal};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    /* PortAudio probes every ALSA device and prints lots of noise on stderr;
       silence it during initialisation */
    int saved = dup(2);
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0 && !getenv("LANAUDIO_DEBUG")) dup2(devnull, 2);
    PaError e = Pa_Initialize();
    if (saved >= 0) { dup2(saved, 2); close(saved); }
    if (devnull >= 0) close(devnull);
    if (pa_check(e, "PortAudio init")) return 1;

    int rc;
    if (!strcmp(cmd, "list")) rc = cmd_list();
    else if (!strcmp(cmd, "send")) rc = cmd_send(&o);
    else if (!strcmp(cmd, "recv") || !strcmp(cmd, "receive")) rc = cmd_recv(&o);
    else { fprintf(stderr, "unknown command '%s'\n\n", cmd); usage(stderr); rc = 1; }

    Pa_Terminate();
    return rc;
}
