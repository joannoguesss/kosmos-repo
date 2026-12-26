# kpm - the Kosmos package manager

PREFIX  ?= /usr
BINDIR  ?= $(PREFIX)/bin
MANDIR  ?= $(PREFIX)/share/man/man8

CC      ?= cc
CFLAGS  ?= -O2
CFLAGS  += -std=c99 -Wall -Wextra -pedantic
# Static: it must work when the system's libc does not.
LDFLAGS += -static

all: kpm

kpm: kpm.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ kpm.c

install: kpm
	install -d $(DESTDIR)$(BINDIR) $(DESTDIR)$(MANDIR)
	install -m 755 kpm $(DESTDIR)$(BINDIR)/kpm
	install -m 644 kpm.8 $(DESTDIR)$(MANDIR)/kpm.8

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/kpm $(DESTDIR)$(MANDIR)/kpm.8

clean:
	rm -f kpm

.PHONY: all install uninstall clean
