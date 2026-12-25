# net - the Kosmos network tools

PREFIX  ?= /usr
BINDIR  ?= $(PREFIX)/bin
SBINDIR ?= $(PREFIX)/sbin
LIBDIR  ?= $(PREFIX)/lib/net
MANDIR  ?= $(PREFIX)/share/man/man8

CC      ?= cc
CFLAGS  ?= -O2
CFLAGS  += -std=c99 -Wall -Wextra -pedantic

all: net dhcp

net: net.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ net.c

dhcp: dhcp.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ dhcp.c

install: all
	install -d $(DESTDIR)$(BINDIR) $(DESTDIR)$(SBINDIR) \
		$(DESTDIR)$(LIBDIR) $(DESTDIR)$(MANDIR)
	install -m 755 net $(DESTDIR)$(BINDIR)/net
	install -m 755 dhcp $(DESTDIR)$(SBINDIR)/dhcp
	install -m 755 wifi-action $(DESTDIR)$(LIBDIR)/wifi-action
	install -m 644 net.8 dhcp.8 $(DESTDIR)$(MANDIR)

clean:
	rm -f net dhcp

.PHONY: all install clean
