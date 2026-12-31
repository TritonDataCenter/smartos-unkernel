KW ?= $(CURDIR)/vendor/unkernel
REV = 9734344e4bd04ca715993e2d0a0f693e220c8297
LIB = $(KW)/zig-out/lib/libkwemu.a
CLANG ?= clang
LDWASM ?= wasm-ld
CFLAGS = --target=wasm64-unknown-unknown -std=c11 -ffreestanding -mbulk-memory -O2 -Wall -Wextra -Werror -I$(KW)/include
.PHONY: all deps test audit
all: build/cpu.wasm

deps:
	test -d "$(KW)/.git" || git clone --no-checkout https://github.com/pithings/unkernel.git "$(KW)"
	test -f "$(KW)/build.zig" || git -C "$(KW)" checkout --detach $(REV)
	test "$$(git -C "$(KW)" rev-parse HEAD)" = "$(REV)"
	cd "$(KW)" && zig build -Dkwemu-x86=true

build/cpu.wasm: cpu.c $(LIB) $(KW)/include/kw_emu.h Makefile
	mkdir -p build
	$(CLANG) $(CFLAGS) -c cpu.c -o build/cpu.o
	$(LDWASM) -mwasm64 --no-entry --export-memory -z stack-size=1048576 build/cpu.o $(LIB) -o $@

test: all
	node --test tests/*.test.mjs

audit:
	test "$$(git -C "$(KW)" rev-parse HEAD)" = "$(REV)"
	git -C "$(KW)" diff --exit-code HEAD -- src include build.zig build.zig.zon
	$(CLANG) $(CFLAGS) --analyze -Xanalyzer -analyzer-output=text cpu.c

.PHONY: site serve probe
site: all
	mkdir -p build/site
	cp index.html exec.mjs archive.mjs build/cpu.wasm build/site/

serve: site
	python3 -m http.server 8048 --bind 127.0.0.1 --directory build/site

probe: all
	node probe.mjs "$(PI)"
