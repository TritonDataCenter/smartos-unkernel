# Preserve the guest LP64 ABI. Only the host wasm memory and table indices
# are narrowed. Only the boot module calls asynchronous host functions.
WASM_OPT = build/compat/node_modules/.bin/wasm-opt

$(WASM_OPT): compat/package.json compat/package-lock.json
	mkdir -p build/compat
	cp compat/package*.json build/compat/
	cd build/compat && npm ci --ignore-scripts --no-fund --no-audit

build/boot32.wasm: build/boot.wasm $(WASM_OPT) compat.mk
	$(WASM_OPT) $< --memory64-lowering --asyncify \
	    --pass-arg=asyncify-imports@host.enter,host.park,host.idle,host.block -o $@

# The CPU has a fixed per-process memory below 4 GiB even with a large
# kernel heap. The native JIT and compatibility interpreter both fit.
build/cpu32.wasm build/cpu-jit32.wasm: build/%32.wasm: build/%.wasm $(WASM_OPT) compat.mk
	$(WASM_OPT) $< --memory64-lowering -o $@

site: build/boot32.wasm build/cpu32.wasm

# The whole-disk tests exercise the guest on both host memory models.
ifneq ($(strip $(PI)),)
test: build/boot32.wasm build/cpu32.wasm
endif

.PHONY: test-compat
test-compat: build/boot32.wasm build/cpu32.wasm
	node --test tests/compat.mjs
