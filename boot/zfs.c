/* A read-only subset of the native /dev/zfs ioctl protocol. LTO retains
 * the gate's internal zfs_ioc_pool_configs() and put_nvlist() paths. */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wswitch"
#include <zfs_ioctl.c>
#pragma clang diagnostic pop
#include "zfs.h"

int
boot_zfs_stat(const char *name, struct stat64_32 *st)
{
	if (strcmp(name, ZFS_DEV))
		return 0;
	bzero(st, sizeof (*st));
	st->st_dev = 3;
	st->st_ino = st->st_rdev = BOOT_ZFS;
	st->st_mode = S_IFCHR | 0600;
	st->st_nlink = 1;
	bcopy("devfs", st->st_fstype, 6);
	return 1;
}

/* The bootstrap has no kernel-mode ioctl callers. Always copy through
 * the active guest translation, even if the request supplied FKIOCTL. */
int
ddi_copyout(const void *from, void *to, size_t n, int flags)
{
	if (flags || (uintptr_t)to > UINT32_MAX || n > (1ULL << 32) - (uintptr_t)to)
		return EFAULT;
	return copyout(from, to, n);
}

int
boot_zfs_ioctl(unsigned cmd, uint32_t addr)
{
	/* One cooperative caller, no suspension in this path. Keep zfs_cmd_t
	 * off the kernel stack, just as the regular driver does. */
	static zfs_cmd_t zc;
	static int initialized;

	if (cmd != ZFS_IOC_POOL_CONFIGS && cmd != ZFS_IOC_POOL_STATS &&
	    cmd != ZFS_IOC_OBJSET_STATS)
		return -ENOTSUP;
	void *user = (void *)(uintptr_t)addr;
	if ((uint64_t)addr + sizeof (zc) > (1ULL << 32) ||
	    copyin(user, &zc, sizeof (zc)))
		return -EFAULT;

	if (!initialized) {
		boot_spa_init();
		initialized = 1;
	}
	if (cmd != ZFS_IOC_POOL_CONFIGS) {
		/* A missing pool is distinguishable from a stats request that
		 * would need a running storage engine. */
		zc.zc_name[sizeof (zc.zc_name) - 1] = 0;
		mutex_enter(&spa_namespace_lock);
		spa_t *spa = spa_lookup(zc.zc_name);
		mutex_exit(&spa_namespace_lock);
		return spa == NULL ? -ENOENT : -ENOTSUP;
	}

	zc.zc_iflags = 0;
	int error = zfs_ioc_pool_configs(&zc);
	/* The caller also needs the required byte count on ENOMEM. */
	if (copyout(&zc, user, sizeof (zc)))
		return -EFAULT;
	return -error;
}
