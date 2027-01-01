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

build/cpu32.wasm: build/cpu.wasm $(WASM_OPT) compat.mk
	$(WASM_OPT) $< --memory64-lowering -o $@

site: build/boot32.wasm build/cpu32.wasm

.PHONY: test-compat
test-compat: build/boot32.wasm build/cpu32.wasm
	node --test tests/compat.mjs
