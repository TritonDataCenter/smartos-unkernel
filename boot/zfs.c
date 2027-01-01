/* A limited subset of the native /dev/zfs ioctl protocol. LTO retains
 * the gate's internal zfs_ioc_pool_configs() and put_nvlist() paths. */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wswitch"
#include <zfs_ioctl.c>
#pragma clang diagnostic pop
#include <sys/cred_impl.h>
#include "zfs.h"
#include "disk.h"
#include "doors.h"
#include "zpl.h"
#include "../zvol/staging.h"
#include "../zvol/device.h"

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

/* libzpool in the isolated reader already packed the native nvlist.
 * Follow put_nvlist's size negotiation and never pass guest pointers. */
static int
inspect_pool(unsigned cmd, zfs_cmd_t *zc)
{
	static struct zvol_query q;
	switch (cmd) {
	case ZFS_IOC_POOL_CONFIGS: q.op = ZQ_CONFIGS; break;
	case ZFS_IOC_POOL_STATS: q.op = ZQ_STATS; break;
	case ZFS_IOC_POOL_GET_PROPS: q.op = ZQ_PROPS; break;
	case ZFS_IOC_OBJSET_ZPLPROPS: q.op = ZQ_ZPLPROPS; break;
	case ZFS_IOC_OBJSET_STATS: q.op = ZQ_OBJSET; break;
	case ZFS_IOC_DATASET_LIST_NEXT: q.op = ZQ_CHILD; break;
	case ZFS_IOC_SNAPSHOT_LIST_NEXT: q.op = ZQ_SNAPSHOT; break;
	default: return ENOTSUP;
	}
	q.cookie = zc->zc_cookie;
	q.props = zc->zc_nvlist_dst != 0;
	q.simple = zc->zc_simple;
	q.object = 0;
	zc->zc_name[sizeof (zc->zc_name) - 1] = 0;
	if (strlcpy(q.name, zc->zc_name, sizeof (q.name)) >= sizeof (q.name))
		return ENOENT;
	if (zvol_query(&q) || q.size > sizeof (q.packed))
		return EIO;
	if (q.error)
		return q.error;
	zc->zc_cookie = q.cookie;
	if (q.op >= ZQ_OBJSET) {
		CTASSERT(sizeof (q.stats) == sizeof (zc->zc_objset_stats));
		zc->zc_obj = q.object;
		strlcpy(zc->zc_name, q.name, sizeof (zc->zc_name));
		if (q.op == ZQ_SNAPSHOT && q.simple)
			return 0;
		bcopy(q.stats, &zc->zc_objset_stats, sizeof (q.stats));
		if (!q.props)
			return 0;
	}
	int error = 0;
	if (q.size > zc->zc_nvlist_dst_size)
		error = ENOMEM;
	else if (ddi_copyout(q.packed, (void *)(uintptr_t)zc->zc_nvlist_dst,
	    q.size, 0))
		error = EFAULT;
	zc->zc_nvlist_dst_size = q.size;
	zc->zc_nvlist_dst_filled = B_TRUE;
	return error;
}

static int
copy_request(uint64_t ptr, uint64_t len, char *dst)
{
	if (len == 0)
		return 0;
	if (ptr > UINT32_MAX || len > (1ULL << 32) - ptr)
		return EFAULT;
	return copyin((void *)(uintptr_t)ptr, dst, len) ? EFAULT : 0;
}

static int
create_pool(zfs_cmd_t *zc)
{
	static struct zvol_query q;
	if (strncmp(zc->zc_name, "zones", sizeof ("zones")))
		return ENOTSUP;
	q.size = zc->zc_nvlist_conf_size;
	q.cookie = zc->zc_nvlist_src_size;
	if (!q.size || q.size > sizeof (q.packed) || q.cookie > sizeof (q.packed) - q.size)
		return EINVAL;
	if (copy_request(zc->zc_nvlist_conf, q.size, q.packed) ||
	    copy_request(zc->zc_nvlist_src, q.cookie, q.packed + q.size))
		return EFAULT;
	q.op = ZQ_CREATE;
	return zvol_mutate(&q);
}

/* Copy libzfs_core requests through the guest address space. zvol_mutate
 * verifies the browser ZPL root before granting a writable import. */
static int
change_dataset(unsigned cmd, zfs_cmd_t *zc)
{
	static struct zvol_query q;
	int snapshot = cmd == ZFS_IOC_SNAPSHOT;
	if (!zvol_active() || (snapshot ? strncmp(zc->zc_name, "zones", 6) :
	    strncmp(zc->zc_name, "zones/", 6)))
		return ENOENT;
	if (!zc->zc_nvlist_src_size || zc->zc_nvlist_src_size > sizeof (q.packed))
		return EINVAL;
	if (curproc->p_cred->cr_uid != 0)
		return EPERM;
	/* Leave room for the leading slash in the guest mountpoint. */
	if (strnlen(zc->zc_name, sizeof (q.name)) >= sizeof (q.name) - 1)
		return ENAMETOOLONG;
	strlcpy(q.name, zc->zc_name, sizeof (q.name));
	q.op = snapshot ? ZQ_SNAP_CREATE : cmd == ZFS_IOC_CLONE ? ZQ_CLONE : ZQ_DATASET_CREATE;
	q.cookie = 0;
	q.size = zc->zc_nvlist_src_size;
	if (copy_request(zc->zc_nvlist_src, q.size, q.packed))
		return EFAULT;
	int error = zvol_mutate(&q);
	/* dsl_dataset_snapshot can return a per-dataset error nvlist. */
	if (snapshot && error && q.cookie) {
		if (q.cookie > sizeof (q.packed))
			return EIO;
		if (q.cookie > zc->zc_nvlist_dst_size)
			return ENOMEM;
		if (ddi_copyout(q.packed, (void *)(uintptr_t)zc->zc_nvlist_dst, q.cookie, 0))
			return EFAULT;
		zc->zc_nvlist_dst_size = q.cookie;
		zc->zc_nvlist_dst_filled = B_TRUE;
	}
	return error;
}

/* imgadm uses zfs destroy -r on failure. libzfs submits one ioctl
 * per dataset. Only the empty temporary holder itself is supported. */
static int
drop_holder(zfs_cmd_t *zc)
{
	static struct zvol_query q;
	if (curproc->p_cred->cr_uid)
		return EPERM;
	if (!image_holder(zc->zc_name) || zc->zc_defer_destroy || !zpl_mounted())
		return ENOTSUP;
	if (zpl_readonly())
		return EROFS;
	char path[ZPL_PATH_MAX] = "/";
	strlcat(path, zc->zc_name, sizeof (path));
	if (zpl_prefix(path) || zpl_busy(path))
		return EBUSY;
	q.op = ZQ_DROP_HOLDER;
	q.size = zc->zc_nvlist_src_size;
	if (q.size > sizeof (q.packed))
		return EINVAL;
	if (copy_request(zc->zc_nvlist_src, q.size, q.packed))
		return EFAULT;
	strlcpy(q.name, zc->zc_name, sizeof (q.name));
	return zvol_mutate(&q);
}

/* libzfs_core consumes DRR_BEGIN before handing us the open stream.
 * Transfer a single full filesystem stream in bounded requests. */
static int
receive_dataset(zfs_cmd_t *zc)
{
	static struct zvol_query q;
	if (curproc->p_cred->cr_uid != 0)
		return EPERM;
	if (!zvol_active())
		return ENOENT;
	if (zc->zc_guid || zc->zc_resumable || zc->zc_string[0] ||
	    zc->zc_nvlist_src_size || zc->zc_nvlist_conf_size ||
	    zc->zc_history_len || zc->zc_action_handle)
		return ENOTSUP;
	if (strnlen(zc->zc_value, sizeof (q.name)) >= sizeof (q.name) ||
	    strncmp(zc->zc_value, "zones/", 6))
		return EINVAL;
	static pid_t waiting;
	static uint64_t input;
	static char target[sizeof (q.name)];
	int error = 0;
	if (waiting == curproc->p_pid && input == zc->zc_cookie &&
	    !strcmp(target, zc->zc_value)) {
		waiting = 0;
	} else {
		waiting = 0;
		input = zc->zc_cookie;
		strlcpy(target, zc->zc_value, sizeof (target));
		bzero(&q, sizeof (q));
		strlcpy(q.name, target, sizeof (q.name));
		q.op = ZQ_RECEIVE;
		q.size = sizeof (zc->zc_begin_record);
		bcopy(&zc->zc_begin_record, q.packed, q.size);
		error = zvol_mutate(&q);
	}
	while (!error && q.op == ZQ_MORE) {
		int bytes = boot_zfs_input(input, q.packed, sizeof (q.packed));
		if (bytes == -EAGAIN) {
			waiting = curproc->p_pid;
			return EAGAIN;
		}
		q.size = bytes < 0 ? 0 : bytes;
		q.error = bytes < 0 ? -bytes : 0;
		error = zvol_mutate(&q);
		if (bytes < 0)
			return -bytes;
	}
	if (error)
		return error;
	zc->zc_cookie = q.cookie;
	zc->zc_obj = 0;
	if (zc->zc_nvlist_dst_size) {
		if (q.size > sizeof (q.packed) || q.size > zc->zc_nvlist_dst_size)
			return EINVAL;
		if (ddi_copyout(q.packed, (void *)(uintptr_t)zc->zc_nvlist_dst, q.size, 0))
			return EFAULT;
		zc->zc_nvlist_dst_filled = B_TRUE;
		zc->zc_nvlist_dst_size = q.size;
	}
	return 0;
}

/* libzfs unmounts filesystems before renaming them and mounts the new
 * name afterwards. Do not leave an old mapping behind on raw ioctls. */
static int
rename_request(zfs_cmd_t *zc)
{
	static struct zvol_query q;
	if (curproc->p_cred->cr_uid)
		return EPERM;
	if (zpl_readonly())
		return EROFS;
	if (zc->zc_cookie || zc->zc_objset_type != DMU_OST_ZFS)
		return ENOTSUP;
	if (strnlen(zc->zc_name, sizeof (q.name)) >= sizeof (q.name) ||
	    strnlen(zc->zc_value, sizeof (q.name)) >= sizeof (q.name))
		return EINVAL;
	char path[ZPL_PATH_MAX] = "/";
	if (strlcat(path, zc->zc_name, sizeof (path)) >= sizeof (path))
		return ENAMETOOLONG;
	char *at = strchr(path, '@');
	if (at) {
		*at = 0;
		if (strlcat(path, "/.zfs/snapshot/", sizeof (path)) >= sizeof (path) ||
		    strlcat(path, strchr(zc->zc_name, '@') + 1, sizeof (path)) >= sizeof (path))
			return ENAMETOOLONG;
	} else if (zpl_prefix(path)) {
		return EBUSY;
	}
	if (zpl_busy(path))
		return EBUSY;
	strlcpy(q.name, zc->zc_name, sizeof (q.name));
	q.size = strlcpy(q.packed, zc->zc_value, sizeof (q.name)) + 1;
	q.op = ZQ_DATASET_RENAME;
	return zvol_mutate(&q);
}

int
boot_zfs_ioctl(unsigned cmd, uint32_t addr)
{
	/* The worker waits for each ioctl to finish. Keep zfs_cmd_t
	 * off the kernel stack, just as the regular driver does. */
	static zfs_cmd_t zc;
	static int initialized;

	if (cmd != ZFS_IOC_RENAME && cmd != ZFS_IOC_RECV && cmd != ZFS_IOC_DESTROY && cmd != ZFS_IOC_CLONE && cmd != ZFS_IOC_SNAPSHOT &&
	    cmd != ZFS_IOC_CREATE && cmd != ZFS_IOC_POOL_CREATE &&
	    cmd != ZFS_IOC_POOL_CONFIGS && cmd != ZFS_IOC_POOL_STATS &&
	    cmd != ZFS_IOC_DATASET_LIST_NEXT && cmd != ZFS_IOC_SNAPSHOT_LIST_NEXT &&
	    cmd != ZFS_IOC_OBJSET_ZPLPROPS && cmd != ZFS_IOC_OBJSET_STATS && cmd != ZFS_IOC_POOL_GET_PROPS)
		return -ENOTSUP;
	void *user = (void *)(uintptr_t)addr;
	if ((uint64_t)addr + sizeof (zc) > (1ULL << 32) ||
	    copyin(user, &zc, sizeof (zc)))
		return -EFAULT;

	if (cmd == ZFS_IOC_RENAME)
		return -rename_request(&zc);
	if (cmd == ZFS_IOC_RECV) {
		int error = receive_dataset(&zc);
		if (!error && copyout(&zc, user, sizeof (zc)))
			return -EFAULT;
		return -error;
	}
	if (cmd == ZFS_IOC_DESTROY)
		return -drop_holder(&zc);
	if (cmd == ZFS_IOC_CLONE || cmd == ZFS_IOC_CREATE || cmd == ZFS_IOC_SNAPSHOT) {
		zc.zc_nvlist_dst_filled = B_FALSE;
		int error = change_dataset(cmd, &zc);
		if (!error && cmd != ZFS_IOC_SNAPSHOT)
			return zfs_history_event(zc.zc_name,
			    cmd == ZFS_IOC_CLONE ? "clone" : "create");
		if (zc.zc_nvlist_dst_filled && copyout(&zc, user, sizeof (zc)))
			return -EFAULT;
		return -error;
	}
	if (cmd == ZFS_IOC_POOL_CREATE)
		return -create_pool(&zc);
	if (zvol_active()) {
		int error = inspect_pool(cmd, &zc);
		if (copyout(&zc, user, sizeof (zc)))
			return -EFAULT;
		return -error;
	}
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
