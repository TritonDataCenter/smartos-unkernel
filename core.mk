# Compile machine-independent illumos code separately from the loader test.
# Dependencies left undefined here must be satisfied by real kernel services.
NM_WASM ?= llvm-nm
CORE = os/main os/lgrp disp/thread disp/disp vm/vm_as os/grow fs/lookup \
    os/exec fs/vfs vm/seg_vn vm/seg_kmem vm/vm_page os/kmem os/vmem \
    fs/pathname fs/vnode syscall/resolvepath syscall/systeminfo exec/elf/elf \
    fs/ufs/ufs_vfsops fs/ufs/ufs_vnops fs/ufs/ufs_dir
CORE_OBJS = $(addprefix build/core/,$(addsuffix .o,$(CORE)))
GEN = build/include
PRIV = $(UTS)/common/os
HEADERS = $(GEN)/sys/priv_const.h $(GEN)/sys/priv_names.h $(GEN)/rpc/rpc_sztypes.h
CORE_FLAGS = $(KFLAGS) -D_MACHDEP -I$(GEN) -I$(UTS)/common/fs/zfs \
    -I$(UTS)/../common/core -Wno-ignored-pragmas -Wno-parentheses \
    -Wno-tautological-compare -Wno-deprecated-non-prototype

$(GEN)/sys/priv_const.h: $(PRIV)/privs.awk $(PRIV)/priv_defs
	mkdir -p $(@D)
	awk -v privhfile=$@ -f $< < $(PRIV)/priv_defs

$(GEN)/sys/priv_names.h: $(PRIV)/privs.awk $(PRIV)/priv_defs
	mkdir -p $(@D)
	awk -v pubhfile=$@ -f $< < $(PRIV)/priv_defs

$(GEN)/rpc/rpc_sztypes.h: $(UTS)/common/rpc/rpc_sztypes.x
	mkdir -p $(@D)
	rpcgen -C -h $< > $@.tmp
	sed 's/u_int64_t/uint64_t/g' $@.tmp > $@

# ELF and UFS are normally separate loadable modules with identical exports.
build/core/exec/elf/elf.o: MOD = elf
build/core/fs/ufs/ufs_vfsops.o: MOD = ufs
MOD_FLAGS = $(if $(MOD),-D_init=$(MOD)_mod_init -D_fini=$(MOD)_mod_fini -D_info=$(MOD)_mod_info)
build/core/%.o: $(UTS)/common/%.c $(HEADERS) Makefile core.mk
	mkdir -p $(@D)
	$(CLANG) $(CORE_FLAGS) $(MOD_FLAGS) -MMD -c $< -o $@

build/core.o: $(CORE_OBJS)
	$(LDWASM) -mwasm64 --fatal-warnings -r $^ -o $@

.PHONY: core
core: build/core.o
	$(NM_WASM) --defined-only $< > build/core.symbols
	$(NM_WASM) --undefined-only $< > build/core.undefined
	node --test tests/core.check.mjs
	@echo "Unresolved symbol count in the partial link"
	@wc -l build/core.undefined

-include $(CORE_OBJS:.o=.d)
