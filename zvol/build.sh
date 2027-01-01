#!/bin/sh
# Link an amd64 guest program without an illumos sysroot. Generate link-only
# import libraries. All implementations are resolved from the guest PI.
set -eu
out=build/zvol
mkdir -p "$out"
cc=${CLANG:-clang}
ld=${LDLLD:-ld.lld}
stub() {
    soname="$1.so.1"
    shift
    for symbol do
        printf '.globl %s\n.type %s,@function\n%s: ud2\n' "$symbol" "$symbol" "$symbol"
    done | "$cc" --target=x86_64-unknown-illumos -x assembler -c - -o "$out/stub.o"
    "$ld" -shared -soname "$soname" "$out/stub.o" -o "$out/$soname"
}
stub libzpool dmu_object_info dmu_objset_stats dsl_prop_get_all dsl_prop_nvlist_add_uint64 \
    spa_all_configs spa_get_stats spa_open spa_close spa_prop_get \
    kernel_init kernel_fini spa_create spa_import spa_export \
    dmu_object_claim dmu_objset_create dmu_objset_own dmu_objset_disown dmu_objset_pool \
    dmu_objset_snapshot_one dmu_objset_hold dmu_objset_rele dmu_snapshot_list_next \
    dmu_objset_fast_stat dmu_objset_clone dmu_dir_list_next \
    dmu_objset_type zfs_component_namecheck \
    dmu_tx_create dmu_tx_hold_write dmu_tx_assign dmu_tx_commit dmu_tx_abort \
    dmu_write dmu_read txg_wait_synced zap_create_claim zap_update zap_lookup
stub libnvpair nvlist_pack nvlist_free nvlist_alloc nvlist_add_string nvlist_add_uint64 nvlist_add_nvlist \
    nvlist_add_nvlist_array nvlist_lookup_uint64 nvlist_lookup_nvlist nvlist_lookup_string
stub libc memcpy memset _exit open close ioctl read lseek write strlen strchr strlcat strcmp strncmp dlsym _thr_create
stub libzutil zpool_read_label
"$cc" --target=x86_64-unknown-illumos -Wall -Wextra -Werror -O2 -ffreestanding \
    -fno-stack-protector -c zvol/main.c -o "$out/main.o"
"$ld" -z interpose --export-dynamic-symbol=taskq_create_proc --export-dynamic-symbol=thr_create \
    --hash-style=sysv --dynamic-linker=/lib/amd64/ld.so.1 -z now -z max-page-size=4096 \
    --image-base=0x400000 -o build/zvolctl "$out/main.o" "$out/libzpool.so.1" \
    "$out/libnvpair.so.1" "$out/libc.so.1" "$out/libzutil.so.1"
