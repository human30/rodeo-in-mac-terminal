# The source launcher remains usable as /bin/sh on hosts without dash.
PREFIX ?= $(HOME)/.local
CFLAGS ?= -O3 -flto
DITTO ?= /usr/bin/ditto

.DELETE_ON_ERROR:

.PHONY: all install clean test
all: build/hdr build/libhdr.dylib

build/hdr: hdr Makefile
	mkdir -p build
	if test -x /bin/dash; then sed '1s|/bin/sh|/bin/dash|' hdr > $@; else cp hdr $@; fi
	chmod 755 $@

build/libhdr.dylib: libhdr.c Makefile
	mkdir -p build
	$(CC) $(CFLAGS) -dynamiclib -fvisibility=hidden -Wl,-x,-dead_strip \
		-Wl,-install_name,@rpath/libhdr.dylib $(LDFLAGS) -o $@ libhdr.c

install: all
	install -d "$(PREFIX)/bin" "$(PREFIX)/lib" "$(PREFIX)/share/hdr"
	# Cloning skips compression. Stage on the destination volume so rename
	# preserves it and running processes keep their original mapped file.
	@set -eu; \
	tmp=$$(mktemp "$(PREFIX)/lib/.libhdr.XXXXXXXX"); \
	trap 'rm -f "$$tmp"' EXIT; \
	if ! "$(DITTO)" --noclone --hfsCompression --noextattr --noacl build/libhdr.dylib "$$tmp"; then \
		install -m 755 build/libhdr.dylib "$$tmp"; \
	fi; \
	cmp build/libhdr.dylib "$$tmp"; \
	chmod 755 "$$tmp"; \
	mv -f "$$tmp" "$(PREFIX)/lib/libhdr.dylib"
	install -m 755 build/hdr "$(PREFIX)/bin/hdr"
	install -m 644 hdr-fast.zsh "$(PREFIX)/share/hdr/hdr-fast.zsh"

clean:
	rm -rf build

test:
	./tests/run.sh
