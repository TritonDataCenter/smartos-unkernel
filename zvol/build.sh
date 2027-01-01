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
mode=${1-build}
native() {
    src=$1 obj=$2
    set -- --target=x86_64-unknown-illumos -std=gnu11 -nostdinc -Ibuild/include \
        -I"$UTS/intel" -I"$UTS/i86pc" -I"$UTS/common" -I"$UTS/common/inet" \
        -I"$UTS/common/io" -I"$UTS/../common" -I"$UTS/../common/zfs" \
        -I"$UTS/common/fs/zfs" -D_KERNEL -D__sun -D__SVR4 -D_SYSCALL32 -D_SYSCALL32_IMPL \
        -ffreestanding -fno-stack-protector -O2 -ffunction-sections -fdata-sections \
        -Wno-ignored-pragmas -Wno-deprecated-non-prototype
    if [ "$mode" = "--analyze" ]; then
        "$cc" "$@" --analyze -Xanalyzer -analyzer-output=text "$src"
    else
        "$cc" "$@" -MMD -MF "build/zvol-$obj.d" -MT build/zvolctl -c "$src" -o "$out/$obj.o"
    fi
}
native zvol/receive.c receive
native zvol/root.c root
native zvol/write.c write
native zvol/read.c read
[ "$mode" = "build" ] || exit 0
stub libzpool dmu_recv_begin dmu_recv_stream dmu_recv_end dsl_prop_set_string dsl_prop_set_int \
    spa_strdup dmu_objset_is_snapshot dmu_objset_id dmu_objset_snap_cmtime dsl_dataset_snapshot dmu_objset_ds dmu_free_range dmu_object_free dmu_object_alloc dmu_tx_hold_bonus dmu_tx_hold_zap dmu_tx_hold_free zap_add \
    dmu_objset_userspace_present dsl_prop_get_int_ds dmu_tx_hold_sa sa_bulk_update dmu_buf_hold \
    dsl_dir_set_quota dsl_destroy_head sa_setup sa_handle_get sa_handle_destroy sa_lookup sa_size \
    dmu_objset_space dsl_prop_get zap_cursor_advance zap_cursor_fini \
    zap_cursor_init_serialized zap_cursor_retrieve zap_cursor_serialize \
    dmu_bonus_hold dmu_buf_rele dmu_buf_will_dirty dmu_objset_create_impl \
    dmu_objset_from_ds dmu_tx_get_txg dmu_tx_pool dsl_dataset_get_blkptr dsl_dataset_hold \
    dsl_dataset_rele dsl_prop_set_sync_impl dsl_sync_task zap_create zfs_obj_to_path zfs_obj_to_stats \
    dmu_object_info dmu_objset_stats dsl_prop_get_all dsl_prop_nvlist_add_uint64 \
    spa_all_configs spa_get_stats spa_open spa_close spa_prop_get \
    kernel_init kernel_fini spa_create spa_import spa_export \
    dmu_object_claim dmu_objset_create dmu_objset_own dmu_objset_disown dmu_objset_pool \
    dmu_objset_snapshot_one dmu_objset_hold dmu_objset_rele dmu_snapshot_list_next \
    dmu_objset_fast_stat dmu_objset_clone dmu_dir_list_next \
    dsl_dir_rename dsl_dataset_rename_snapshot \
    dmu_objset_type zfs_component_namecheck \
    dmu_tx_create dmu_tx_hold_write dmu_tx_assign dmu_tx_commit dmu_tx_abort \
    dmu_write dmu_read txg_wait_synced zap_create_claim zap_update zap_lookup zap_remove zap_count
stub libnvpair nvlist_lookup_boolean nvlist_lookup_int32 nvlist_unpack nvlist_remove_all nvlist_lookup_nvlist_array nvlist_next_nvpair nvpair_name \
    nvlist_size nvlist_pack nvlist_free nvlist_alloc nvlist_add_string nvlist_add_uint64 nvlist_add_nvlist \
    nvlist_add_nvlist_array nvlist_lookup_uint64 nvlist_lookup_nvlist nvlist_lookup_string
stub libc _strdup dladdr strrchr strlcpy bcopy time memcpy memset _exit open close ioctl read lseek write strlen strchr strlcat strcmp strncmp dlsym _thr_create
stub libzutil zpool_read_label
"$cc" --target=x86_64-unknown-illumos -Wall -Wextra -Werror -O2 -ffreestanding \
    -fno-stack-protector -c zvol/main.c -o "$out/main.o"
native "$UTS/../common/acl/acl_common.c" acl
"$ld" --gc-sections -z interpose --export-dynamic-symbol=vn_rdwr --export-dynamic-symbol=strdup --export-dynamic-symbol=taskq_create_proc --export-dynamic-symbol=thr_create \
    --hash-style=sysv --dynamic-linker=/lib/amd64/ld.so.1 -z now -z max-page-size=4096 \
    --image-base=0x400000 -o build/zvolctl "$out/main.o" "$out/receive.o" "$out/root.o" "$out/write.o" "$out/read.o" "$out/acl.o" "$out/libzpool.so.1" \
    "$out/libnvpair.so.1" "$out/libc.so.1" "$out/libzutil.so.1"
