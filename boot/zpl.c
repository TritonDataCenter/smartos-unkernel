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
#include "ramfile.h"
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

static int request(unsigned, const char *, uint64_t, uint64_t, uint64_t);

static int
follow_leaf(int call, unsigned flags)
{
	if (call == SYS_open || call == SYS_open64)
		return !(flags & O_NOFOLLOW) && (flags & (O_CREAT | O_EXCL)) != (O_CREAT | O_EXCL);
	return call == 0 || call == SYS_stat || call == SYS_stat64 || call == SYS_chdir ||
	    call == SYS_access || call == SYS_statvfs || call == SYS_statvfs64;
}

/* Resolve links only inside image mounts. Insert the target
 * before the unconsumed suffix, then check each new component normally. */
static int
image_link(char *name, char *part, char *end, unsigned *floor, unsigned *links)
{
	unsigned prefix = zpl_image_prefix(name);
	if (!prefix || part <= name + prefix || zpl_control(name + prefix))
		return 0;
	if (end)
		*end = 0;
	int err = request(ZQ_READLINK, name, 0, 0, 0);
	if (end)
		*end = '/';
	if (err)
		return err == EINVAL || err == ENOENT ? 0 : err;
	if (++*links > MAXSYMLINKS)
		return ELOOP;
	if (!q.size || q.size >= ZPL_PATH_MAX)
		return ENAMETOOLONG;
	q.packed[q.size] = 0;
	if (q.packed[0] == '/' || strlen(q.packed) != q.size)
		return EXDEV;
	size_t n = end ? strlen(end) : 0;
	if (part - name + q.size + n >= ZPL_PATH_MAX)
		return ENAMETOOLONG;
	if (end)
		ovbcopy(end, part + q.size, n);
	bcopy(q.packed, part, q.size);
	part[q.size + n] = 0;
	*floor = prefix;
	return 0;
}

/* Check directory boundaries before removing dot components. A missing
 * name or a regular file followed by "/.." must still fail lookup. */
int
zpl_normalize(char *name, int call, unsigned flags)
{
	while (!strncmp(name, "/./", 3))
		ovbcopy(name + 2, name, strlen(name + 2) + 1);
	/* Only the image cache follows the mounted pool. Redirect both
	 * sides of rename, including imgadm's adjacent temporary file.
	 * Keep the volatile tree's one-level boundary on absolute paths. */
	if (mounted && zpl_within(name, IMAGES)) {
		const char *suffix = name + sizeof (IMAGES) - 1;
		const char *leaf = *suffix ? suffix + 1 : suffix;
		if (strchr(leaf, '/') || !strcmp(leaf, ".."))
			return EINVAL;
		if (zpl_prefix(ZPL_IMAGES))
			return EBUSY;
		struct stat64_32 st;
		int err = ram_stat(IMGADM, NULL, &st);
		if (err || !S_ISDIR(st.st_mode))
			return err ? err : ENOTDIR;
		_Static_assert(sizeof (ZPL_IMAGES) <= sizeof (IMAGES), "shorter alias");
		ovbcopy(suffix, name + sizeof (ZPL_IMAGES) - 1, strlen(suffix) + 1);
		bcopy(ZPL_IMAGES, name, sizeof (ZPL_IMAGES) - 1);
	}
	if (!zpl_path(name))
		return 0;
	unsigned floor = 0, links = 0;
	char *s = name + sizeof (ZPL_ROOT) - 1;
	while (*s) {
		while (s[1] == '/')
			ovbcopy(s + 1, s, strlen(s + 1) + 1);
		if (floor && zpl_control(name + floor))
			return EXDEV;
		char *part = s + 1;
		char *end = strchr(part, '/');
		int parent = !strcmp(part, "..") || !strncmp(part, "../", 3);
		int dot = !strcmp(part, ".") || !strncmp(part, "./", 2);
		if (!end && (parent || dot) && (call == SYS_rmdir ||
		    call == SYS_unlink || call == SYS_link || call == SYS_rename))
			return EINVAL;
		if (parent || dot || !*part || curproc->p_cred->cr_uid) {
			struct stat64_32 st;
			*s = 0;
			int err = zpl_stat(name, &st);
			*s = '/';
			if (err)
				return err;
			if (!S_ISDIR(st.st_mode))
				return ENOTDIR;
			if (zpl_access(name, &st, 1, 1))
				return EACCES;
		}
		if (!*part) {
			*s = 0;
			break;
		}
		if (dot || parent) {
			if (parent && floor && s <= name + floor)
				return EXDEV;
			if (parent)
				while (s > name && *--s != '/') {}
			if (end)
				ovbcopy(end, s, strlen(end) + 1);
			else
				*s = 0;
			if (s == name) {
				if (!*name)
					(void) strlcpy(name, "/", MAXPATHLEN);
				break;
			}
			continue;
		}
		if (end || follow_leaf(call, flags)) {
			unsigned before = links;
			int err = image_link(name, part, end, &floor, &links);
			if (err)
				return err;
			if (links != before)
				continue;
		}
		if (!end)
			break;
		if (call == SYS_mkdir && !end[1])
			*end = 0;
		s = end;
	}
	return 0;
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
	if (op == ZQ_APPEND_SA || op == ZQ_PATCH_SA)
		return zvol_mutate(&q);
	if (op == ZQ_LINK || op == ZQ_UNLINK || op == ZQ_RMDIR || op == ZQ_RENAME ||
	    op == ZQ_CHMOD || op == ZQ_MKDIR || op == ZQ_OPEN || op == ZQ_WRITE || op == ZQ_TRUNCATE)
		return zpl_image_prefix(name) ? EROFS : zvol_mutate(&q);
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
mount_options(unsigned *flags, int *rw)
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
	else if (!strcmp(options, "rw"))
		*rw = 1;
	else if (*options)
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
	int rw = 0;
	int error = flags & MS_OPTIONSTR ? mount_options(&flags, &rw) : 0;
	if (error)
		return -error;
	if (strcmp(src, "zones") || strcmp(dst, ZPL_ROOT))
		return zpl_child_mount(src, dst, flags, rw);
	if (mounted || zpl_busy(ZPL_ROOT))
		return -EBUSY;
	error = request(ZQ_STAT, ZPL_ROOT, 0, 0, 0);
	if (error)
		return -error;
	if (!S_ISDIR(q.zp.mode) || q.zp.nomount)
		return -EINVAL;
	/* Restore the volatile parent, without creating anything on disk. */
	(void) ram_setattr(IMGADM, SYS_mkdir, 0755, 0);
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

/* A mountpoint or a name pinned by a descriptor/cwd cannot be removed.
 * Until we have deferred reclamation, refuse these changes explicitly. */
static int
pinned(const char *name)
{
	return !strcmp(name, ZPL_ROOT) || zpl_prefix(name) == strlen(name) || zpl_busy(name);
}

int
zpl_change(const char *name, int call, const char *target)
{
	if (target && (!zpl_path(name) || !zpl_path(target) ||
	    zpl_device(name) != zpl_device(target)))
		return -EXDEV;
	if (!mounted || zpl_ro(name) || (target && zpl_ro(target)))
		return -EROFS;
	if (curproc->p_cred->cr_uid)
		return -EACCES;
	if (call != SYS_link && (pinned(name) || (target && pinned(target))))
		return -EBUSY;
	unsigned op = call == SYS_unlink ? ZQ_UNLINK : call == SYS_rmdir ? ZQ_RMDIR :
	    call == SYS_link ? ZQ_LINK : ZQ_RENAME;
	size_t size = 0;
	if (target) {
		size = strlcpy(q.packed, target, sizeof (q.name));
		if (size >= sizeof (q.name))
			return -ENAMETOOLONG;
	}
	return -request(op, name, 0, 0, size);
}

int
zpl_mkdir(const char *name, unsigned mode)
{
	if (!mounted || zpl_ro(name))
		return -EROFS;
	if (curproc->p_cred->cr_uid != 0)
		return -EACCES;
	if (zpl_prefix(name) == strlen(name))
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

/* Files in a snapshot can have the same inode number as the live
 * file. Give each snapshot its own device so cp can restore in place. */
static unsigned
stat_device(const char *path)
{
	if (q.object && q.object < 262144U - ZPL_SNAPSHOT_DEV)
		return ZPL_SNAPSHOT_DEV + q.object;
	return zpl_device(path);
}

static void
to_stat(struct stat64_32 *st)
{
	bzero(st, sizeof (*st));
	st->st_dev = stat_device(q.name);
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

/* Return the link bytes verbatim. A short read is not NUL-terminated. */
int
zpl_readlink(const char *name, uint32_t buf, unsigned len)
{
	int error = request(ZQ_READLINK, name, 0, 0, 0);
	if (error)
		return -error;
	if (q.size > sizeof (q.packed))
		return -EIO;
	unsigned n = MIN(len, q.size);
	return copyout(q.packed, (void *)(uintptr_t)buf, n) ? -EFAULT : (int)n;
}

/* The supported ZPL v2 objects have trivial ACLs derived from mode.
 * Descriptor I/O keeps the access granted at open, including after fork. */
int
zpl_access(const char *name, const struct stat64_32 *st, unsigned bits, int effective)
{
	if (zpl_ro(name) && (bits & 2))
		return EROFS;
	return boot_mode_access(st->st_uid, st->st_gid, st->st_mode, bits, effective);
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
	if (!err && S_ISLNK(st->st_mode) && (flags & O_NOFOLLOW))
		return ELOOP;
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
	if (zpl_image_prefix(name) && (err || acc != O_RDONLY)) {
		if (err || (flags & O_TRUNC) || curproc->p_cred->cr_uid)
			return EROFS;
		return request(flags & O_APPEND ? ZQ_APPEND_SA : ZQ_PATCH_SA,
		    name, st->st_ino, st->st_size, 0);
	}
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
	int image = write && zpl_image_prefix(name);
	if (image && curproc->p_cred->cr_uid)
		return -EROFS;
	if (image && n > sizeof (q.packed))
		return -EFBIG;
	uint64_t off = *pos;
	if (write && append) {
		int err = request(ZQ_STAT, name, 0, 0, 0);
		if (err)
			return -err;
		off = q.zp.size;
	}
	unsigned op = write ? ZQ_WRITE : ZQ_READ;
	if (image)
		op = append ? ZQ_APPEND_SA : ZQ_PATCH_SA;
	unsigned done = 0;
	while (done < n) {
		unsigned chunk = MIN(n - done, sizeof (q.packed));
		void *addr = (void *)(uintptr_t)(buf + done);
		if (write && copyin(addr, q.packed, chunk))
			return done ? (int)done : -EFAULT;
		int err = request(op, name, ino, off, chunk);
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

/* The Rust file replacer sets the temporary file's mode before
 * fsync and rename. The guest checks the inode again under ownership. */
int
zpl_fchmod(const char *name, ino_t ino, unsigned mode)
{
	if (!mounted || zpl_ro(name))
		return -EROFS;
	if (curproc->p_cred->cr_uid)
		return -EPERM;
	if (mode & 07000)
		return -ENOTSUP;
	return -request(ZQ_CHMOD, name, ino, 0, mode & 0777);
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
			char parent[ZPL_PATH_MAX];
			if (strlcpy(parent, name, sizeof (parent)) >= sizeof (parent))
				return -ENAMETOOLONG;
			*strrchr(parent, '/') = 0;
			int err = request(ZQ_STAT, parent, 0, 0, 0);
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
	.f_fsid = stat_device(name), .f_basetype = "zfs", .f_namemax = sizeof (q.name) - sizeof (ZPL_ROOT) - 1, \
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
