CC      ?= cc
VERSION ?= 1.0
CFLAGS  ?= -O2 -Wall -Wextra -Wpedantic -std=c11 -D_FILE_OFFSET_BITS=64
LDFLAGS ?=

VER = -DTINYWEB_VERSION='"$(VERSION)"'

# Size-oriented flags for the shipped binary: -Os, no PIE, dead-section
# elimination, no unwind tables, no build id, no separate code segment.
STATIC_CFLAGS = -Os -static -s -no-pie \
                -ffunction-sections -fdata-sections \
                -fno-asynchronous-unwind-tables -fno-unwind-tables -fno-ident \
                -Wl,--gc-sections -Wl,--build-id=none \
                -Wl,-z,noseparate-code -Wl,-z,norelro $(VER)

all: tinyweb

tinyweb: tinyweb.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

# Fully static binary for the scratch image. Needs a musl toolchain
# (the Docker build stage has one; macOS does not).
static: tinyweb.c
	$(CC) $(STATIC_CFLAGS) -D_FILE_OFFSET_BITS=64 -o tinyweb $<

# Universal macOS binary (Apple clang only). macOS links libSystem
# dynamically; there is no static libc to link against, so this target
# produces the smallest correct binary rather than a static one.
macos: tinyweb.c
	$(CC) -Os -arch arm64 -arch x86_64 -Wl,-dead_strip \
	      -fno-asynchronous-unwind-tables -fno-unwind-tables $(VER) \
	      -o tinyweb-macos $<
	strip -x tinyweb-macos

run: tinyweb
	./tinyweb conf/dev.conf

clean:
	rm -f tinyweb

.PHONY: all static run clean
