VERSION ?= 1.1.0
PREFIX  ?= /usr/local
BINDIR  ?= $(PREFIX)/bin
SYSCONFDIR ?= /etc
SYSTEMDUNITDIR ?= $(PREFIX)/lib/systemd/system
SYSTEMDUSERUNITDIR ?= $(PREFIX)/lib/systemd/user
DESTDIR ?=
CC      ?= gcc
CFLAGS  ?= -O2 -g
ALL_CFLAGS = -Wall -Wextra -std=gnu11 -DLANAUDIO_VERSION=\"$(VERSION)\" $(CFLAGS)
LIBS    = -lportaudio -lm -lpthread

SUBST = sed -e 's|@BINDIR@|$(BINDIR)|g' -e 's|@SYSCONFDIR@|$(SYSCONFDIR)|g'

all: lanaudio

lanaudio: src/lanaudio.c
	$(CC) $(CPPFLAGS) $(ALL_CFLAGS) $(LDFLAGS) -o $@ $< $(LIBS) $(LDLIBS)

install: lanaudio
	install -D -m 0755 lanaudio $(DESTDIR)$(BINDIR)/lanaudio
	install -D -m 0644 README.md $(DESTDIR)$(PREFIX)/share/doc/lanaudio/README.md
	install -d $(DESTDIR)$(SYSTEMDUNITDIR) $(DESTDIR)$(SYSTEMDUSERUNITDIR)
	$(SUBST) systemd/lanaudio@.service.in > $(DESTDIR)$(SYSTEMDUNITDIR)/lanaudio@.service
	$(SUBST) systemd/lanaudio-user@.service.in > $(DESTDIR)$(SYSTEMDUSERUNITDIR)/lanaudio@.service
	chmod 0644 $(DESTDIR)$(SYSTEMDUNITDIR)/lanaudio@.service $(DESTDIR)$(SYSTEMDUSERUNITDIR)/lanaudio@.service
	install -d $(DESTDIR)$(SYSCONFDIR)/lanaudio
	for f in recv send; do \
	  [ -e $(DESTDIR)$(SYSCONFDIR)/lanaudio/$$f.conf ] || \
	    install -m 0644 config/$$f.conf $(DESTDIR)$(SYSCONFDIR)/lanaudio/$$f.conf; \
	done
	@if [ -z "$(DESTDIR)" ] && [ -d /run/systemd/system ]; then systemctl daemon-reload || true; fi

# configuration files in $(SYSCONFDIR)/lanaudio are kept
uninstall:
	rm -f $(DESTDIR)$(BINDIR)/lanaudio
	rm -rf $(DESTDIR)$(PREFIX)/share/doc/lanaudio
	rm -f $(DESTDIR)$(SYSTEMDUNITDIR)/lanaudio@.service $(DESTDIR)$(SYSTEMDUSERUNITDIR)/lanaudio@.service

deb:
	./packaging/build-deb.sh

clean:
	rm -rf lanaudio build

.PHONY: all install uninstall deb clean
