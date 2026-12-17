VERSION ?= 1.0.0
PREFIX  ?= /usr/local
DESTDIR ?=
CC      ?= gcc
CFLAGS  ?= -O2 -g
ALL_CFLAGS = -Wall -Wextra -std=gnu11 -DLANAUDIO_VERSION=\"$(VERSION)\" $(CFLAGS)
LIBS    = -lportaudio -lm -lpthread

all: lanaudio

lanaudio: src/lanaudio.c
	$(CC) $(CPPFLAGS) $(ALL_CFLAGS) $(LDFLAGS) -o $@ $< $(LIBS) $(LDLIBS)

install: lanaudio
	install -D -m 0755 lanaudio $(DESTDIR)$(PREFIX)/bin/lanaudio
	install -D -m 0644 README.md $(DESTDIR)$(PREFIX)/share/doc/lanaudio/README.md

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/lanaudio
	rm -rf $(DESTDIR)$(PREFIX)/share/doc/lanaudio

deb:
	./packaging/build-deb.sh

clean:
	rm -rf lanaudio build

.PHONY: all install uninstall deb clean
