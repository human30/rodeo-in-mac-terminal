# The source launcher remains usable as /bin/sh on hosts without dash.
PREFIX ?= $(HOME)/.local
CFLAGS ?= -O3

.PHONY: all install test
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
	install -d "$(PREFIX)/bin" "$(PREFIX)/lib"
	install -m 755 build/libhdr.dylib "$(PREFIX)/lib/libhdr.dylib"
	install -m 755 build/hdr "$(PREFIX)/bin/hdr"

test:
	./tests/run.sh
