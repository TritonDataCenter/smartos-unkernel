# Link only services reachable from the early boot entry. Missing services
# referenced before our explicit halt are fatal link errors.
BOOT_LOCAL = boot/entry.c boot/platform.c boot/heap.c boot/cache.c boot/ufs.c boot/support.c early.c
BOOT_SRC = $(BOOT_LOCAL) $(addprefix $(UTS)/common/os/,cpu.c lgrp_topo.c vmem.c strext.c) \
    $(UTS)/common/disp/disp.c $(UTS)/../common/avl/avl.c \
    $(UTS)/../common/list/list.c $(UTS)/../common/util/string.c $(UTS)/../common/fs/ufsops.c
BOOT_OBJS = $(addprefix build/boot/,$(notdir $(BOOT_SRC:.c=.o)))
define boot_object
build/boot/$(notdir $(1:.c=.o)): $(1) $(HEADERS) Makefile core.mk boot.mk
	mkdir -p $$(@D)
	$$(CLANG) $$(CORE_FLAGS) -flto -MMD -c $$< -o $$@
endef
$(foreach source,$(BOOT_SRC),$(eval $(call boot_object,$(source))))

build/boot.wasm: $(BOOT_OBJS)
	$(LDWASM) -mwasm64 --fatal-warnings --no-entry --export-memory -z stack-size=1048576 $^ -o $@

.PHONY: boot
boot: build/boot.wasm
	node boot/run.mjs

-include $(BOOT_OBJS:.o=.d)
