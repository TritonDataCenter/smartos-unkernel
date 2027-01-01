# Link only services reachable from the early boot entry. Missing services
# referenced before our explicit halt are fatal link errors.
ZLIB = $(UTS)/../contrib/zlib
BOOT_FLAGS = $(CORE_FLAGS) -I$(ZLIB) -DSMARTOS_BOOT -I$(UTS)/../common \
    -I$(UTS)/../common/zfs -I$(UTS)/common/fs/zfs/lua
build/zvolctl: zvol/build.sh zvol/main.c zvol/abi.h zvol/device.h zvol/create.h zvol/rename.h zvol/staging.h zvol/stream.h zvol/snapshot.h zvol/ctldir.h zvol/inspect.h zvol/directory.h zvol/write.c zvol/root.c zvol/receive.c zvol/read.c zvol/sa.h zvol/append.h \
    $(HEADERS) $(UTS)/../common/acl/acl_common.c
	UTS="$(UTS)" CLANG="$(CLANG)" sh zvol/build.sh

-include $(wildcard build/zvol-*.d)

build/boot/ufs.o audit: build/zvolctl

BOOT_LOCAL = boot/entry.c boot/platform.c boot/heap.c boot/cache.c \
    boot/procfs.c boot/sessions.c boot/evchannel.c boot/evpublish.c boot/legacy_events.c boot/zfs.c boot/spa.c \
    boot/threads.c boot/switch.c boot/sched_support.c boot/clock.c boot/timers.c boot/ufs.c boot/lofi.c boot/datalink.c boot/loopback.c boot/tcp.c boot/tcp_local.c boot/dns.c boot/udp.c boot/icmp.c boot/counter.c boot/devpoll.c boot/kstats.c \
    boot/support.c boot/signals.c boot/fork.c boot/lwp.c boot/credentials.c boot/process.c boot/rctl.c boot/config.c boot/context32.c boot/signal64.c boot/console.c boot/contracts.c boot/events.c boot/ports.c boot/fileport.c boot/doors.c boot/rpc.c boot/pipe.c boot/locks.c boot/mounts.c boot/files.c boot/disk.c boot/zpl.c boot/zpl_children.c boot/ramfile.c boot/object.c boot/paths.c kernel.c arena.c early.c
build/priv_impl_info.c: $(PRIV)/privs.awk $(PRIV)/priv_defs
	mkdir -p $(@D)
	awk -v cfile=$@ -f $< < $(PRIV)/priv_defs

BOOT_SRC = $(BOOT_LOCAL) build/priv_impl_info.c \
    $(addprefix $(UTS)/common/os/,cpu.c priv.c lgrp_topo.c vmem.c strext.c bitmap.c project.c sig.c schedctl.c) \
    $(UTS)/common/os/condvar.c $(UTS)/common/os/sleepq.c \
    $(UTS)/common/syscall/lgrpsys.c $(UTS)/common/syscall/resolvepath.c \
    $(addprefix $(UTS)/common/syscall/,getpid.c uid.c gid.c sigpending.c sigprocmask.c umask.c time.c times.c) \
    $(UTS)/common/fs/zfs/spa_config.c $(UTS)/common/os/nvpair_alloc_system.c \
    $(UTS)/../common/nvpair/nvpair.c $(UTS)/../common/nvpair/fnvpair.c \
    $(addprefix $(UTS)/common/rpc/,xdr.c xdr_array.c xdr_mem.c) \
    $(UTS)/common/fs/pathname.c \
    $(UTS)/common/disp/disp.c $(UTS)/common/disp/disp_lock.c $(UTS)/common/disp/sysclass.c \
    $(addprefix $(ZLIB)/,adler32.c crc32.c inffast.c inflate.c inftrees.c zutil.c) \
    $(UTS)/common/zmod/zmod.c $(UTS)/common/zmod/zmod_subr.c \
    $(UTS)/../common/secflags/secflags.c \
    $(UTS)/../common/avl/avl.c \
    $(UTS)/../common/list/list.c $(UTS)/../common/util/string.c
BOOT_OBJS = $(addprefix build/boot/,$(notdir $(BOOT_SRC:.c=.o)))
define boot_object
build/boot/$(notdir $(1:.c=.o)): $(1) $(HEADERS) Makefile core.mk boot.mk
	mkdir -p $$(@D)
	$$(CLANG) $$(BOOT_FLAGS) -flto -MMD -c $$< -o $$@
endef
$(foreach source,$(BOOT_SRC),$(eval $(call boot_object,$(source))))

# Zero the reserved words of struct sigaction32 on copyout.
build/boot/signals.o: BOOT_FLAGS += -ftrivial-auto-var-init=zero

build/boot/context.o: boot/context.S boot.mk
	mkdir -p $(@D)
	$(CLANG) --target=wasm64-unknown-unknown -c $< -o $@

build/boot.wasm: $(BOOT_OBJS) build/boot/context.o
	$(LDWASM) -mwasm64 --fatal-warnings --no-entry --export-memory -z stack-size=1048576 $^ -o $@

.PHONY: boot
boot: build/boot.wasm $(if $(PI),build/cpu.wasm)
	node $(JSPI_FLAGS) boot/run.mjs

-include $(BOOT_OBJS:.o=.d)
