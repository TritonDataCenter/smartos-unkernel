KW ?= $(CURDIR)/vendor/unkernel
REV = 9734344e4bd04ca715993e2d0a0f693e220c8297
LIB = $(KW)/zig-out/lib/libkwemu.a
CLANG ?= clang
LDWASM ?= wasm-ld
JSPI_FLAGS ?= --experimental-wasm-jspi
CFLAGS = --target=wasm64-unknown-unknown -std=c11 -ffreestanding -mbulk-memory -O2 -Wall -Wextra -Werror -I$(KW)/include
.PHONY: all deps test audit
all: build/cpu.wasm build/kernel.wasm build/boot.wasm

deps:
	test -d "$(KW)/.git" || git clone --no-checkout https://github.com/pithings/unkernel.git "$(KW)"
	test -f "$(KW)/build.zig" || git -C "$(KW)" checkout --detach $(REV)
	test "$$(git -C "$(KW)" rev-parse HEAD)" = "$(REV)"
	cd "$(KW)" && zig build -Dkwemu-x86=true

build/cpu.o: cpu.c boot/limits.h $(KW)/include/kw_emu.h Makefile
	mkdir -p build
	$(CLANG) $(CFLAGS) -c cpu.c -o $@

build/cpu.wasm: build/cpu.o $(LIB)
	$(LDWASM) -mwasm64 --no-entry --export-memory -z stack-size=1048576 build/cpu.o $(LIB) -o $@

build/cpu-jit.wasm: build/cpu.o $(KW)/zig-out/lib/kwemu-jit.o
	$(LDWASM) -mwasm64 --no-entry --export-memory --export-table -z stack-size=1048576 $^ -o $@

.PHONY: test-jit
test-jit: site
	node $(JSPI_FLAGS) --test tests/jit.mjs

test: all
	node $(JSPI_FLAGS) --test tests/*.test.mjs

audit: $(HEADERS)
	test "$$(git -C "$(KW)" rev-parse HEAD)" = "$(REV)"
	git -C "$(KW)" diff --exit-code HEAD -- src include js LICENSE-MIT build.zig build.zig.zon
	$(CLANG) $(CFLAGS) --analyze -Xanalyzer -analyzer-output=text cpu.c
	$(CLANG) --target=x86_64-unknown-illumos -ffreestanding --analyze -Xanalyzer -analyzer-output=text zvol/main.c
	$(CLANG) $(KFLAGS) --analyze -Xanalyzer -analyzer-output=text kernel.c arena.c early.c probe_support.c
	$(CLANG) $(BOOT_FLAGS) --analyze -Xanalyzer -analyzer-output=text $(BOOT_LOCAL)

.PHONY: site serve probe
site: all build/cpu-jit32.wasm
	mkdir -p build/site/boot build/site/desktop
	cp desktop/coast.jpg desktop/screen.css desktop/window.mjs desktop/boot-cache.mjs desktop/image-hash.mjs desktop/startup.mjs desktop/preview.mjs desktop/disks.mjs build/site/desktop/
	node compat/disk.mjs "$(KW)" build/site/unkernel
	mkdir -p build/site/boot/hashes
	cp build/compat/node_modules/@noble/hashes/LICENSE build/site/boot/hashes/
	set -e; for name in sha2 _md _u64 utils; do \
	    sed "/^import /s/\.js'/\.mjs'/g" build/compat/node_modules/@noble/hashes/$$name.js >build/site/boot/hashes/$$name.mjs; \
	done
	cp boot/inspect.mjs boot/ranges.mjs boot/quick.mjs boot/smp.mjs boot/peer.mjs boot/jit.mjs boot/storage.mjs boot/backup.mjs boot/block.mjs boot/transport.mjs boot/start.mjs boot/continuations.mjs boot/stacks.mjs boot/worker.mjs boot/complete.mjs build/site/boot/
	cp index.html wisp.mjs release.mjs rust-image.mjs image.mjs spawn.mjs console.mjs process.mjs exec.mjs archive.mjs build/cpu-jit32.wasm build/cpu.wasm build/kernel.wasm build/boot.wasm build/boot32.wasm build/cpu32.wasm build/site/

serve: site
	python3 -m http.server 8048 --bind 127.0.0.1 --directory build/site

probe: all
	node probe.mjs "$(PI)"

UTS ?= $(if $(wildcard ../illumos-joyent/usr/src/uts),../illumos-joyent/usr/src/uts,../../illumos-joyent/usr/src/uts)
KFLAGS = --target=wasm64-unknown-unknown -mbulk-memory -nostdinc -ffreestanding -std=gnu11 -O2 \
    -D_KERNEL -D__sun -D__SVR4 -D__amd64 -D__x86_64 -D__amd64__ -D__x86_64__ \
    -D_SYSCALL32 -D_SYSCALL32_IMPL -I$(UTS)/intel -I$(UTS)/i86pc -I$(UTS)/common \
    -I$(UTS)/common/inet -I$(UTS)/common/io

KOBJS = build/probe_support.o build/kernel.o build/arena.o build/early.o build/vmem.o
build/kernel.wasm: $(KOBJS)
	$(LDWASM) -mwasm64 --fatal-warnings --no-entry --export-memory $(KOBJS) -o $@

build/%.o: %.c Makefile
	mkdir -p build
	$(CLANG) $(KFLAGS) -MMD -c $< -o $@

# panic.h uses a Sun Studio alignment pragma.
build/vmem.o: $(UTS)/common/os/vmem.c Makefile
	mkdir -p build
	$(CLANG) $(KFLAGS) -Wno-ignored-pragmas -MMD -c $< -o $@

-include $(KOBJS:.o=.d)

include core.mk
include boot.mk
include compat.mk

include smp.mk
