CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -D_FORTIFY_SOURCE=2 -fstack-protector-strong
PREFIX  ?= /usr/local

all: droidjoyd

droidjoyd: droidjoyd.c
	$(CC) $(CFLAGS) -o $@ $<

install: droidjoyd
	install -Dm755 droidjoyd $(DESTDIR)$(PREFIX)/bin/droidjoyd

clean:
	rm -f droidjoyd

.PHONY: all install clean
