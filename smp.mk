# Keep the ordinary interpreter and JIT libraries independent of atomics.
SMP_LIB = build/smp-lib/lib/libkwemu.a
$(SMP_LIB): $(KW)/build.zig smp.mk
	cd "$(KW)" && zig build -Dkwemu-x86=true -Dkwemu-atomics=true --prefix "$(CURDIR)/build/smp-lib"

build/cpu-smp.o: cpu.c boot/limits.h boot/secondary.h $(KW)/include/kw_emu.h smp.mk
	mkdir -p build
	$(CLANG) $(CFLAGS) -matomics -DSMARTOS_SMP -c $< -o $@

build/cpu-smp.wasm: build/cpu-smp.o $(SMP_LIB)
	$(LDWASM) -mwasm64 --no-entry --shared-memory --import-memory --export-memory \
	    --export=__stack_pointer --initial-memory=352321536 --max-memory=352321536 \
	    -z stack-size=1048576 $^ -o $@

.PHONY: site-smp test-smp
site-smp: site build/cpu-smp.wasm
	cp build/cpu-smp.wasm build/site/

test-smp: site-smp
	node $(JSPI_FLAGS) --test tests/smp.mjs

.PHONY: serve-smp
serve-smp: site-smp
	python3 tests/isolated_server.py
