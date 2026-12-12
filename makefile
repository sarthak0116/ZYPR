CFLAGS ?= -std=c99 -Wall -Wextra -O2
PREFIX ?= /usr/local

SRC = src/main.c src/zip.c src/inflate.c
HDR = include/zip.h include/inflate.h

zypr: $(SRC) $(HDR)
	$(CC) $(CFLAGS) -Iinclude -o zypr $(SRC)

test: zypr
	python3 tests/run_tests.py

install: zypr
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 755 zypr $(DESTDIR)$(PREFIX)/bin/zypr

clean:
	rm -f zypr

.PHONY: test install clean
