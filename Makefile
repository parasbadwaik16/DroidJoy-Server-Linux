CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -D_FORTIFY_SOURCE=2 -fstack-protector-strong
LDLIBS  ?= -lm
PREFIX  ?= /usr/local

all: droidjoyd

droidjoyd: droidjoyd.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

install: droidjoyd
	install -Dm755 droidjoyd $(DESTDIR)$(PREFIX)/bin/droidjoyd

# self-tests, no phone / uinput / Bluetooth hardware needed
check: droidjoyd
	python3 test_multi.py --verify --phones 8
	python3 test_bt.py

clean:
	rm -f droidjoyd

.PHONY: all install check clean
