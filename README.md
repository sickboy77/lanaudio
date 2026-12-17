# lanaudio

Przesyłanie dźwięku po sieci LAN z **minimalnym opóźnieniem** (kilka milisekund).
Pobiera dźwięk z dowolnej karty dźwiękowej na jednym komputerze i odtwarza go
na dowolnej karcie dźwiękowej na drugim. Działa na Debianie (i pochodnych:
Ubuntu, Raspberry Pi OS, Mint…), na x86-64 i ARM64.

## Dlaczego opóźnienie jest tak małe

- **Bez kompresji** – surowe PCM 16 bit. Sieć LAN ma dużo przepustowości
  (stereo 48 kHz ≈ 1,8 Mbit/s), a każdy kodek dodaje opóźnienie.
- **Małe pakiety UDP** – domyślnie 64 próbki = 1,3 ms dźwięku na pakiet,
  wysyłane wprost z wątku audio, bez dodatkowych kolejek.
- **Mały, adaptacyjny bufor** po stronie odbiorcy – domyślnie 2 ms zapasu.
  Jeśli zdarzy się przerwa (np. obciążony komputer, Wi-Fi), zapas sam rośnie
  o 1 ms, a gdy jest stabilnie – powoli wraca do minimum.
- **Kompensacja dryfu zegarów** – dwie karty dźwiękowe nigdy nie grają z
  idealnie tą samą częstotliwością. Program w sposób ciągły, niesłyszalnie
  (zwykle < 0,01 %) koryguje prędkość odtwarzania, więc opóźnienie nie
  narasta z czasem i nie ma trzasków.
- Pakiety mają oznaczenie QoS (DSCP EF), a wątki audio działają z
  priorytetem czasu rzeczywistego, jeśli system na to pozwala.

Typowe całkowite opóźnienie (karta → sieć → karta) przy kablu Ethernet i
bezpośrednim dostępie do karty: **ok. 5–10 ms**. Przez serwer dźwięku
(PipeWire/PulseAudio) zwykle 10–25 ms, zależnie od jego ustawień.

## Instalacja

### Sposób 1: gotowa paczka .deb (najprościej)

Pobierz plik `.deb` ze strony **Releases** tego repozytorium
(`amd64` – zwykły PC, `arm64` – np. Raspberry Pi 4/5 z 64-bitowym systemem)
i zainstaluj:

```bash
wget https://github.com/sickboy77/lanaudio/releases/latest/download/lanaudio_1.0.0_amd64.deb
sudo apt install ./lanaudio_1.0.0_amd64.deb
```

Odinstalowanie: `sudo apt remove lanaudio`

### Sposób 2: ze źródeł

```bash
sudo apt install git
git clone https://github.com/sickboy77/lanaudio.git
cd lanaudio
./install.sh
```

Skrypt doinstaluje potrzebne pakiety (`build-essential`, `portaudio19-dev`),
zbuduje paczkę `.deb` i zainstaluje ją.

Ręcznie, bez paczki: `sudo apt install build-essential portaudio19-dev && make && sudo make install`

## Użycie

### 1. Sprawdź dostępne karty dźwiękowe

```bash
lanaudio list
```

```
 Num  In Out  Rate    LowLat  API    Name
   0   2   2   44100    5.8ms  ALSA   HDA Intel PCH: ALC892 Analog (hw:0,0)
   1   2   0   48000    2.7ms  ALSA   USB Audio CODEC: Audio (hw:1,0)
*  4  32  32   44100    8.7ms  ALSA   default
```

Kartę wybierasz opcją `-d` – podając numer albo fragment nazwy
(np. `-d USB`). Bez `-d` używane jest urządzenie domyślne systemu.

### 2. Na komputerze, który ma GRAĆ (odbiornik)

```bash
lanaudio recv -v
```

### 3. Na komputerze, z którego dźwięk jest POBIERANY (nadajnik)

```bash
lanaudio send 192.168.1.20          # adres IP odbiornika
lanaudio send -d USB 192.168.1.20   # z konkretnej karty
```

Odbiornik sam dopasowuje się do częstotliwości i liczby kanałów nadajnika.
Jeśli nadajnik zostanie zatrzymany i uruchomiony ponownie, odbiornik po
prostu kontynuuje.

### Dźwięk w obie strony

Uruchom na każdym komputerze jednocześnie `recv` i `send` (w dwóch
terminalach) – każdy kierunek jest niezależny.

### Jeden nadajnik, wiele odbiorników

Użyj adresu multicast:

```bash
# odbiorniki:
lanaudio recv -g 239.0.0.1
# nadajnik:
lanaudio send 239.0.0.1
```

(albo adresu broadcast sieci, np. `192.168.1.255`, wtedy odbiorniki bez `-g`).

### Wszystkie opcje

```
lanaudio list                         lista kart dźwiękowych
lanaudio send [opcje] HOST            nadawanie do HOST
lanaudio recv [opcje]                 odbiór i odtwarzanie

Wspólne:
  -d, --device NAZWA|NUMER   karta dźwiękowa (numer z 'list' lub część nazwy)
  -p, --port PORT            port UDP (domyślnie 46000)
  -f, --frames N             próbek na pakiet/bufor (domyślnie 64 = 1,3 ms)
  -L, --device-latency MS    opóźnienie żądane od karty (domyślnie "low")
  -v, --verbose              statystyki co sekundę

Nadawanie:
  -r, --rate HZ              częstotliwość próbkowania (domyślnie 48000)
  -c, --channels N           liczba kanałów 1–8 (domyślnie 2)

Odbiór:
  -j, --jitter MS            minimalny zapas bufora (domyślnie 2 ms)
  -b, --bind ADRES           nasłuchuj tylko na tym adresie
  -g, --group ADRES          dołącz do grupy multicast
```

## Jak uzyskać najmniejsze opóźnienie

1. **Kabel Ethernet zamiast Wi-Fi.** Wi-Fi ma duże i nieregularne opóźnienia;
   jeśli musisz go użyć, daj `-j 15` lub więcej.
2. **Bezpośredni dostęp do karty (ALSA `hw:`)** jest najszybszy. Wybierz w
   `lanaudio list` pozycję z `(hw:X,Y)`. Uwaga: jeśli działa PipeWire lub
   PulseAudio, karta może być przez nie zajęta („Device busy”) – wtedy
   użyj urządzenia `default`/`pipewire` albo punktu 3.
3. **PipeWire (domyślny w Debianie 12+)** – uruchom przez JACK-a PipeWire, z
   małym kwantem:
   ```bash
   sudo apt install pipewire-jack
   PIPEWIRE_QUANTUM=64/48000 pw-jack lanaudio list   # pojawią się urządzenia "JACK"
   PIPEWIRE_QUANTUM=64/48000 pw-jack lanaudio recv -d JACK -v
   ```
4. **Priorytet czasu rzeczywistego.** Dodaj użytkownika do grupy `audio` i
   pozwól tej grupie na priorytety RT (wyloguj się i zaloguj ponownie):
   ```bash
   sudo usermod -aG audio $USER
   echo '@audio - rtprio 95
   @audio - memlock unlimited' | sudo tee /etc/security/limits.d/95-audio.conf
   ```
5. Możesz zmniejszyć pakiety (`-f 32`) i zapas (`-j 1`) – na dobrym sprzęcie
   z kablem działa to bez problemów. Jeśli słychać trzaski, zwiększ wartości.
6. Obie strony najlepiej na 48000 Hz (natywna częstotliwość większości kart).

Statystyki z `-v` po stronie odbiornika:

```
buffer  3.41 ms (margin  2.0)  drift   +18.2 ppm  pkts 750  lost 0  late 0  underruns 0  resyncs 0
```

- `buffer` – średnio buforowany dźwięk (część całkowitego opóźnienia),
- `margin` – aktualny minimalny zapas (rośnie po przerwach),
- `drift` – korekta prędkości w częściach na milion (różnica zegarów kart),
- `lost` / `late` – zgubione / spóźnione pakiety (sieć),
- `underruns` – przerwy w dźwięku, `resyncs` – skoki przy zbyt dużym buforze.

## Zapora sieciowa

Odbiornik nasłuchuje na **UDP 46000**. Jeśli masz włączony firewall:

```bash
sudo ufw allow 46000/udp                     # ufw
# lub
sudo nft add rule inet filter input udp dport 46000 accept
```

## Rozwiązywanie problemów

- **Brak dźwięku, odbiornik nic nie pokazuje** – sprawdź adres IP
  (`ip -4 addr`), firewall i czy oba komputery są w tej samej sieci.
- **„device has only 1 input channel”** – dodaj `-c 1` (np. mikrofon USB).
- **„Invalid sample rate”** – karta nie obsługuje 48 kHz, użyj `-r 44100`.
- **Trzaski** – zwiększ `-j` (np. 5–10) i/lub `-f` (np. 128); sprawdź, czy
  rośnie licznik `lost` (problem z siecią) czy `underruns` (zbyt mały bufor
  lub obciążony komputer).
- Pełne komunikaty diagnostyczne ALSA/PortAudio: `LANAUDIO_DEBUG=1 lanaudio list`.

## Protokół

Każdy pakiet UDP: 16-bajtowy nagłówek (`"LNA1"`, numer sekwencyjny,
częstotliwość, liczba próbek, liczba kanałów, format) + próbki PCM
16 bit little-endian z przeplotem kanałów. Pakiety mieszczą się w jednej
ramce Ethernet (≤ 1400 bajtów danych).

## Licencja

MIT
