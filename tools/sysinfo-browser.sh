# Probe the standalone SmartOS worker. It has no firmware tables, physical
# NICs, SMF repository, VM monitor or kernel-imported pool.
HW_Family=$(uname -v) || exit 1
if [[ $HW_Family != wasm64 ]]; then
    echo 'This sysinfo build requires SmartOS on Unkernel.' >&2
    exit 1
fi
Product='SmartOS on Unkernel'
Uname_System=$UNAME_S
Hostname=$(hostname) || exit 1
read -r os Live_Image arch < /etc/release || exit 1
if [[ -f /.smartdc_version ]]; then
    SMARTDC_VERSION=$(cat /.smartdc_version) || exit 1
fi
Setup_complete=false
VM_Capable=false
Bhyve_Capable=false
Bhyve_Max_Vcpus=0
HVM_API=false
CPU_Virtualization=none
CPU_Version=$(isainfo -n) || exit 1
CPU_Count=$(psrinfo -t) || exit 1
CPU_Core_Count=$(psrinfo -t -c) || exit 1
CPU_Socket_Count=$(psrinfo -t -p) || exit 1
CPU_Online_Count=$(psrinfo -t -S on-line) || exit 1

# Preserve the platform's kstat units (epoch seconds and physical pages).
function worker_stat()
{
    local entry
    entry=$(kstat -p "$1") || return 1
    REPLY=${entry##*$'\t'}
    [[ $REPLY =~ ^[0-9]+$ ]]
}

worker_stat unix:0:system_misc:boot_time || exit 1
Boot_Time=$REPLY
worker_stat unix:0:system_pages:physmem || exit 1
page_size=$(pagesize) || exit 1
Memory_in_MiB=$((REPLY * page_size / 1048576))

# The raw and ZFS choices expose the same whole-disk node, one at a time.
if [[ -b /dev/dsk/c0t0d0 ]]; then
    size=$(stat -c %s /dev/dsk/c0t0d0) || exit 1
    Disks[0]="c0t0d0=$size"
fi
