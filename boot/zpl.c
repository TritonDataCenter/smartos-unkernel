/* Filesystem mounts over the dedicated disk. The resident libzpool instance owns
 * DMU objects. Here we hold only paths, inode numbers and file positions.
 * The worker serializes syscalls, including across a suspended query. */
#include <sys/param.h>
#include <sys/sysmacros.h>
#include <sys/systm.h>
#include <sys/user.h>
#include <sys/cred_impl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/mount.h>
#include <sys/ucontext.h>
#include <sys/fcntl.h>
#include <sys/syscall.h>
#include <sys/errno.h>
#include "disk.h"
#include "../zvol/device.h"
#include "volume.h"
#include "zpl.h"

static struct zvol_query q;
static int present, mounted, readonly;
int zpl_present(void) { return present; }
__attribute__((export_name("zplMounted")))
int zpl_mounted(void) { return mounted; }
int zpl_readonly(void) { return readonly; }

int
zpl_within(const char *name, const char *mount)
{
	size_t n = strlen(mount);
	return !strncmp(name, mount, n) && (!name[n] || name[n] == '/');
}

int
zpl_path(const char *name)
{
	return zpl_within(name, ZPL_ROOT);
}

/* Only collapse dot components across known directory boundaries. */
void
zpl_normalize(char *name)
{
	while (!strncmp(name, "/./", 3))
		ovbcopy(name + 2, name, strlen(name + 2) + 1);
	if (!zpl_path(name))
		return;
	char *s = name + sizeof (ZPL_ROOT) - 1;
	while (!strncmp(s, "/./", 3))
		ovbcopy(s + 2, s, strlen(s + 2) + 1);
	unsigned prefix = zpl_prefix(name);
	if (prefix) {
		char *rest = name + prefix;
		while (!strncmp(rest, "/./", 3))
			ovbcopy(rest + 2, rest, strlen(rest + 2) + 1);
		if (!strcmp(rest, "/") || !strcmp(rest, "/.")) {
			*rest = 0;
			return;
		}
		if (!strcmp(rest, "/..") || !strncmp(rest, "/../", 4))
			ovbcopy(rest + 3, s, strlen(rest + 3) + 1);
	}
	if (!strcmp(s, "/") || !strcmp(s, "/."))
		*s = 0;
	else if (present && !strcmp(s, "/.."))
		(void) strlcpy(name, "/", MAXPATHLEN);
	else if (present && !strncmp(s, "/../", 4))
		ovbcopy(s + 3, name, strlen(s + 3) + 1);
}

static int
request(unsigned op, const char *name, uint64_t object, uint64_t off, uint64_t size)
{
	if (!zvol_active())
		return ENODEV;
	if (strlcpy(q.name, name, sizeof (q.name)) >= sizeof (q.name))
		return ENAMETOOLONG;
	q.op = op;
	q.error = q.simple = 0;
	q.props = zpl_prefix(name);
	q.object = object;
	q.cookie = off;
	q.size = size;
	q.zp = (struct zvol_stat){ .mtime = gethrestime_sec() };
	if (op == ZQ_MKDIR || op == ZQ_OPEN || op == ZQ_WRITE || op == ZQ_TRUNCATE)
		return zvol_mutate(&q);
	if (zvol_query(&q))
		return EIO;
	return q.error;
}

/* mount(2) passes arguments 7 and 8 on the user stack. On amd64 they
 * follow the return address, on i386 the first six arguments are also
 * on the stack. libzfs puts "-o ro" here instead of setting MS_RDONLY. */
__attribute__((import_module("user"), import_name("reg32")))
extern uint32_t reg32(unsigned);

static int
mount_options(unsigned *flags)
{
	uint64_t sp = reg32(UESP), addr;
	uint32_t size;
	if (curproc->p_model == DATAMODEL_LP64) {
		uint64_t tail[2];
		if (sp + 24 > 1ULL << 32 || copyin((void *)(uintptr_t)(sp + 8), tail, sizeof (tail)))
			return EFAULT;
		addr = tail[0];
		size = tail[1];
	} else {
		uint32_t tail[2];
		if (sp + 36 > 1ULL << 32 || copyin((void *)(uintptr_t)(sp + 28), tail, sizeof (tail)))
			return EFAULT;
		addr = tail[0];
		size = tail[1];
	}
	char options[MAXPATHLEN];
	if (!size || size > sizeof (options))
		return EINVAL;
	if (addr > UINT32_MAX || copyinstr((void *)(uintptr_t)addr, options, size, NULL))
		return EFAULT;
	if (!strcmp(options, "ro"))
		*flags |= MS_RDONLY;
	else if (*options && strcmp(options, "rw"))
		return ENOTSUP;
	return 0;
}

int
zpl_mount(const char *src, const char *dst, unsigned flags)
{
	if (flags & ~(MS_FSS | MS_DATA | MS_OPTIONSTR | MS_RDONLY | MS_NOSUID))
		return -ENOTSUP;
	if (curproc->p_cred->cr_uid)
		return -EPERM;
	int error = flags & MS_OPTIONSTR ? mount_options(&flags) : 0;
	if (error)
		return -error;
	if (strcmp(src, "zones") || strcmp(dst, ZPL_ROOT))
		return zpl_child_mount(src, dst, flags);
	if (mounted || zpl_busy(ZPL_ROOT))
		return -EBUSY;
	error = request(ZQ_STAT, ZPL_ROOT, 0, 0, 0);
	if (error)
		return -error;
	if (!S_ISDIR(q.zp.mode) || q.zp.nomount)
		return -EINVAL;
	present = mounted = 1;
	readonly = !!(flags & MS_RDONLY);
	return 0;
}

/* Fresh disks are mounted by zpool(8) after creation. Restore only
 * already formatted disks whose root dataset has a mountpoint. */
__attribute__((export_name("restoreZones")))
int
restore_zones(void)
{
	if (!zvol_active())
		return 0;
	int error = zpl_mount("zones", ZPL_ROOT, 0);
	if (!error)
		zpl_restore_children();
	return error;
}

/* Only an immediate mountpoint may be created under the pool root. */
int
zpl_mkdir(const char *name, unsigned mode)
{
	if (!mounted || readonly)
		return -EROFS;
	if (curproc->p_cred->cr_uid != 0)
		return -EACCES;
	if (strchr(name + sizeof (ZPL_ROOT), '/'))
		return -ENOTSUP;
	if (zpl_prefix(name))
		return -EEXIST;
	mode &= 0777 & ~PTOU(curproc)->u_cmask;
	return -request(ZQ_MKDIR, name, 0, 0, mode);
}

int
zpl_directory(int call)
{
	if (curproc->p_cred->cr_uid)
		return -EPERM;
	if (call == SYS_mkdir) {
		if (present)
			return -EEXIST;
		if (!zvol_active())
			return -EROFS;
		present = 1;
		return 0;
	}
	if (!present)
		return -ENOENT;
	if (call == SYS_umount2) {
		if (!mounted)
			return -EINVAL;
		if (zpl_child_count() || zpl_busy(ZPL_ROOT))
			return -EBUSY;
		mounted = readonly = 0;
		return 0;
	}
	if (mounted || zpl_busy(ZPL_ROOT))
		return -EBUSY;
	present = 0;
	return 0;
}

static void
to_stat(struct stat64_32 *st)
{
	bzero(st, sizeof (*st));
	st->st_dev = zpl_device(q.name);
	st->st_ino = q.zp.ino;
	st->st_mode = q.zp.mode;
	st->st_nlink = q.zp.links;
	st->st_uid = q.zp.uid;
	st->st_gid = q.zp.gid;
	st->st_size = q.zp.size;
	st->st_blocks = (q.zp.size + DEV_BSIZE - 1) / DEV_BSIZE;
	st->st_blksize = 8192;
	st->st_atim.tv_sec = q.zp.atime;
	st->st_mtim.tv_sec = q.zp.mtime;
	st->st_ctim.tv_sec = q.zp.ctime;
	bcopy("zfs", st->st_fstype, 4);
}

int
zpl_stat(const char *name, struct stat64_32 *st)
{
	if (!mounted) {
		if (!present || strcmp(name, ZPL_ROOT))
			return ENOENT;
		bzero(st, sizeof (*st));
		st->st_dev = ZPL_DIR;
		st->st_mode = S_IFDIR | 0755;
		st->st_nlink = 2;
		st->st_ino = ZPL_NODE;
		bcopy("tmpfs", st->st_fstype, 6);
		return 0;
	}
	int err = request(ZQ_STAT, name, 0, 0, 0);
	if (!err)
		to_stat(st);
	return err;
}

/* The supported ZPL v2 objects have trivial ACLs derived from mode.
 * Descriptor I/O keeps the access granted at open, including after fork. */
int
zpl_access(const char *name, const struct stat64_32 *st, unsigned bits, int effective)
{
	if (zpl_ro(name) && (bits & 2))
		return EROFS;
	const cred_t *cr = curproc->p_cred;
	uid_t uid = effective ? cr->cr_uid : cr->cr_ruid;
	if (uid == 0)
		return (bits & 1) && !S_ISDIR(st->st_mode) && !(st->st_mode & 0111) ? EACCES : 0;
	unsigned shift = 0;
	if (uid == st->st_uid) {
		shift = 6;
	} else {
		const credgrp_t *g = cr->cr_grps;
		if ((effective ? cr->cr_gid : cr->cr_rgid) == st->st_gid)
			shift = 3;
		for (int i = 0; g && i < g->crg_ngroups; i++)
			if (g->crg_groups[i] == st->st_gid)
				shift = 3;
	}
	return ((st->st_mode >> shift) & bits) == bits ? 0 : EACCES;
}

int
zpl_open(const char *name, unsigned flags, unsigned mode, struct stat64_32 *st)
{
	unsigned acc = flags & O_ACCMODE;
	if (acc > O_RDWR && acc != O_SEARCH)
		return EINVAL;
	int err = zpl_stat(name, st);
	if (err && (err != ENOENT || !(flags & O_CREAT)))
		return err;
	if (!err && (flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL))
		return EEXIST;
	if (!err && S_ISDIR(st->st_mode)) {
		if ((acc != O_RDONLY && acc != O_SEARCH) || (flags & O_TRUNC))
			return EISDIR;
		return zpl_access(name, st, acc == O_SEARCH ? 1 : 4, 1);
	}
	if (flags & O_DIRECTORY || acc == O_SEARCH)
		return ENOTDIR;
	if (!err) {
		int denied = zpl_access(name, st, acc == O_RDWR ? 6 : acc == O_WRONLY ? 2 : 4, 1);
		if (denied)
			return denied;
	}
	if (!mounted || (zpl_ro(name) && (err || (flags & O_TRUNC))))
		return EROFS;
	if ((flags & O_TRUNC) && acc == O_RDONLY)
		return EINVAL;
	if (!err && !(flags & O_TRUNC))
		return S_ISREG(st->st_mode) ? 0 : ENOTSUP;
	if (curproc->p_cred->cr_uid != 0)
		return EACCES;
	mode &= 0777 & ~PTOU(curproc)->u_cmask;
	err = request(ZQ_OPEN, name, 0, flags, mode);
	if (!err)
		to_stat(st);
	return err;
}

int
zpl_io(const char *name, ino_t ino, int write, int append, size_t *pos,
    uint32_t buf, unsigned n)
{
	if (write && zpl_ro(name))
		return -EROFS;
	if (n > INT32_MAX)
		return -EINVAL;
	if (!n)
		return 0;
	if ((uint64_t)buf + n > 1ULL << 32)
		return -EFAULT;
	uint64_t off = *pos;
	if (write && append) {
		int err = request(ZQ_STAT, name, 0, 0, 0);
		if (err)
			return -err;
		off = q.zp.size;
	}
	unsigned done = 0;
	while (done < n) {
		unsigned chunk = MIN(n - done, sizeof (q.packed));
		void *addr = (void *)(uintptr_t)(buf + done);
		if (write && copyin(addr, q.packed, chunk))
			return done ? (int)done : -EFAULT;
		int err = request(write ? ZQ_WRITE : ZQ_READ, name, ino, off, chunk);
		if (!err && (q.size > chunk || (write && !q.size)))
			err = EIO;
		if (!err && !write && q.size && copyout(q.packed, addr, q.size))
			err = EFAULT;
		if (err)
			return done ? (int)done : -err;
		done += q.size;
		off += q.size;
		*pos = off;
		if (q.size < chunk)
			break;
	}
	return done;
}

int
zpl_truncate(const char *name, ino_t ino, int cmd, uint32_t addr)
{
	if (zpl_ro(name))
		return -EROFS;
	void *p = (void *)(uintptr_t)addr;
	int64_t start;
#define RANGE(type) do { \
	type range; \
	if (copyin(p, &range, sizeof (range))) return -EFAULT; \
	if (range.l_whence || range.l_len) return -ENOTSUP; \
	start = range.l_start; \
} while (0)
	if (curproc->p_model == DATAMODEL_LP64)
		RANGE(flock_t);
	else if (cmd == F_FREESP64)
		RANGE(flock64_32_t);
	else
		RANGE(flock32_t);
#undef RANGE
	return start < 0 ? -EINVAL : -request(ZQ_TRUNCATE, name, ino, 0, start);
}

int
zpl_entries(const char *name, ino_t ino, size_t *pos, uint32_t addr,
    unsigned len, int wide)
{
	size_t next = *pos + 1;
	const char *entry;
	if (*pos < 2) {
		entry = *pos ? ".." : ".";
		if (*pos && strcmp(name, ZPL_ROOT)) {
			int err = request(ZQ_STAT, ZPL_ROOT, 0, 0, 0);
			if (err)
				return -err;
			ino = q.zp.ino;
		} else if (*pos) {
			ino = 2;
		}
	} else {
		if (!mounted)
			return 0;
		int err = request(ZQ_READDIR, name, 0, *pos - 2, 0);
		if (err)
			return err == ENOENT ? 0 : -err;
		if (q.cookie > SIZE_MAX - 2 || q.cookie == *pos - 2 ||
		    !q.size || q.size >= MAXNAMELEN || q.packed[q.size])
			return -EIO;
		ino = q.zp.ino;
		next = q.cookie + 2;
		entry = q.packed;
	}
	int n = emit_entry(ino, next, entry, strlen(entry), addr, len, wide);
	if (n > 0)
		*pos = next;
	return n;
}

int
zpl_statfs(const char *name, uint32_t buf, int wide)
{
	int err = request(ZQ_STAT, name, 0, 0, 0);
	if (err)
		return -err;
	uint64_t free = q.zp.available / DEV_BSIZE;
	uint64_t blocks = q.zp.referenced / DEV_BSIZE + free;
	uint64_t slots = q.zp.availobjs, files = q.zp.usedobjs + slots;
#define ZPL_STAT { .f_bsize = 8192, .f_frsize = DEV_BSIZE, \
	.f_blocks = blocks, .f_bfree = free, .f_bavail = free, \
	.f_files = files, .f_ffree = slots, .f_favail = slots, \
	.f_fsid = zpl_device(name), .f_basetype = "zfs", .f_namemax = sizeof (q.name) - sizeof (ZPL_ROOT) - 1, \
	.f_flag = zpl_ro(name) ? ST_RDONLY : 0 }
	void *dst = (void *)(uintptr_t)buf;
	if (curproc->p_model == DATAMODEL_LP64) {
		statvfs_t native = ZPL_STAT;
		return -copyout(&native, dst, sizeof (native));
	}
	if (wide) {
		statvfs64_32_t large = ZPL_STAT;
		return -copyout(&large, dst, sizeof (large));
	}
	if (blocks > UINT32_MAX || files > UINT32_MAX)
		return -EOVERFLOW;
	statvfs32_t small = ZPL_STAT;
#undef ZPL_STAT
	return -copyout(&small, dst, sizeof (small));
}
