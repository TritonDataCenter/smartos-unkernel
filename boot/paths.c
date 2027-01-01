/* Use the same inode and directory reader as boot_ufs. The full vnode
 * lookup path depends on a mounted VFS and a process credential. */
#include <fs/ufsops.c>
#include <sys/pathname.h>
#include <sys/errno.h>
#include <sys/dirent.h>
#include <sys/statvfs.h>
#include <sys/systm.h>
#include "lofi.h"
#include "volume.h"
#include "zpl.h"
#include "ramfile.h"
#include "disk.h"
#include <sys/mount.h>

devid_t usr_disk;
static int usr_mounted;
static int mount_usr(void);

__attribute__((export_name("mountUfs")))
int
mount_ufs(uint32_t spec, uint32_t path, unsigned flags, uint32_t type,
    uint32_t data, uint32_t length, uint32_t options)
{
	char fs[16], src[MAXPATHLEN], dst[MAXPATHLEN];
	if (copyinstr((void *)(uintptr_t)type, fs, sizeof (fs), NULL) ||
	    copyinstr((void *)(uintptr_t)path, dst, sizeof (dst), NULL) ||
	    copyinstr((void *)(uintptr_t)spec, src, sizeof (src), NULL))
		return -EFAULT;
	if (!strcmp(fs, "zfs"))
		return zpl_mount(src, dst, flags);
	if (!strcmp(fs, "tmpfs") && !strcmp(src, "swap") &&
	    !(flags & ~(MS_OVERLAY | MS_OPTIONSTR))) {
		if (data || length)
			return -ENOTSUP;
		if (flags & MS_OPTIONSTR) {
			char option;
			if (!options || copyin((void *)(uintptr_t)options, &option, 1))
				return -EFAULT;
			if (option)
				return -ENOTSUP;
		}
		return -ram_mount(dst);
	}
	/* fs-root's remount enables only the in-memory SMF overlay.
	 * The underlying UFS and all other archive files remain read-only. */
	if (!strcmp(fs, "ufs") && !strcmp(src, "/devices/ramdisk:a") &&
	    !strcmp(dst, "/") && (flags & MS_REMOUNT) &&
	    !(flags & ~(MS_REMOUNT | MS_OPTIONSTR | MS_DATA)))
		return -ram_enable_repository();
	if (strcmp(fs, "ufs") || strcmp(src, USR_DEVICE) || strcmp(dst, "/usr") ||
	    !(flags & MS_RDONLY) || flags & ~(MS_RDONLY | MS_OPTIONSTR | MS_DATA))
		return -ENOTSUP;
	return mount_usr();
}

/* A standalone console skips the SMF method that maps /usr.lgz. */
__attribute__((export_name("shellUsr")))
int
shell_usr(void)
{
	int err = lofi_map();
	return err ? -err : mount_usr();
}

static int
mount_usr(void)
{
	if (usr_mounted)
		return -EBUSY;
	struct fs *sb = &usr_disk.un_fs.di_fs;
	if (lofi_read(SBOFF, sb, SBSIZE))
		return -EIO;
	if (sb->fs_magic != FS_MAGIC || (sb->fs_bshift != 12 && sb->fs_bshift != 13) ||
	    sb->fs_bsize != 1 << sb->fs_bshift || sb->fs_bsize > MAXBSIZE ||
	    sb->fs_nindir != sb->fs_bsize / sizeof (daddr32_t) ||
	    !sb->fs_ipg || sb->fs_inopb != sb->fs_bsize / sizeof (struct dinode) ||
	    sb->fs_fsbtodb < 0 || sb->fs_fsbtodb > 4 ||
	    sb->fs_fsize != DEV_BSIZE << sb->fs_fsbtodb)
		return -EINVAL;
	usr_mounted = 1;
	return 0;
}

int
boot_volume(const char *path)
{
	return usr_mounted && !strncmp(path, "/usr", 4) && (!path[4] || path[4] == '/') ?
	    USR_FS : ROOT_FS;
}

/* boot_ufs caches by inode number alone. Retire the old cache when
 * crossing the mount boundary. No open descriptor holds an inode
 * pointer between worker calls. */
static void
select_disk(devid_t *disk)
{
	static devid_t *last;
	if (last != disk) {
		free_cache();
		last = disk;
	}
}

int
boot_open_volume(char *path, int dev)
{
	devid_t *root = ufs_devp;
	if (dev == USR_FS) {
		ufs_devp = &usr_disk;
		path = path[4] ? path + 4 : "/";
	}
	select_disk(ufs_devp);
	int fd = bufs_ops.fsw_open(path, 0);
	ufs_devp = root;
	return fd;
}

static int
walk_inode(fileid_t *file, ino_t ino)
{
	select_disk(file->fi_devp);
	return openi(file, ino) || !file->fi_inode;
}

__attribute__((import_module("user"), import_name("load8")))
extern int load8(uint32_t);

int
copyinstr(const char *src, char *dst, size_t cap, size_t *used)
{
	uintptr_t addr = (uintptr_t)src;
	for (size_t i = 0; i < cap; ++i) {
		int byte = addr <= UINT32_MAX ? load8(addr++) : -1;
		if (byte < 0)
			return EFAULT;
		dst[i] = byte;
		if (byte == 0) {
			if (used)
				*used = i + 1;
			return 0;
		}
	}
	return ENAMETOOLONG;
}

void ovbcopy(const void *src, void *dst, size_t n) { bcopy(src, dst, n); }

/* Directories in the UFS images cannot be renamed or removed. Retain
 * the physical pathname across fork, exec and server activations. */
char boot_cwd[MAXPATHLEN] = "/";

int
boot_absolute(char *path)
{
	return boot_relative(path, boot_cwd);
}

int
boot_relative(char *path, const char *directory)
{
	if (*path == '/')
		return 0;
	if (!*path)
		return ENOENT;
	size_t prefix = strlen(directory), len = strlen(path);
	/* Synthetic device directories can retain a trailing slash. */
	int slash = prefix && directory[prefix - 1] != '/';
	if (prefix + slash + len >= MAXPATHLEN)
		return ENAMETOOLONG;
	ovbcopy(path, path + prefix + slash, len + 1);
	bcopy(directory, path, prefix);
	if (slash)
		path[prefix] = '/';
	return 0;
}

static int
link_data(fileid_t *f)
{
	if ((f->fi_inode->i_smode & IFMT) != IFLNK)
		return EINVAL;
	if (!f->fi_inode->i_size || f->fi_inode->i_size > DEV_BSIZE)
		return ENAMETOOLONG;
	f->fi_blocknum = fsbtodb(&f->fi_devp->un_fs.di_fs, f->fi_inode->i_db[0]);
	f->fi_count = DEV_BSIZE;
	f->fi_memp = NULL;
	return diskread(f) ? EIO : 0;
}

int
boot_readlink(ino_t ino, int dev, uint32_t addr, unsigned len)
{
	fileid_t f = { .fi_devp = dev == USR_FS ? &usr_disk : ufs_devp };
	if (walk_inode(&f, ino))
		return -EIO;
	int err = link_data(&f);
	if (err)
		return -err;
	if (len > f.fi_inode->i_size)
		len = f.fi_inode->i_size;
	return copyout(f.fi_memp, (void *)(uintptr_t)addr, len) ? -EFAULT : (int)len;
}

/* A symlink rewrites the pending pathname, retaining its parent for relative links. */
int
boot_walk(pathname_t *in, pathname_t *out, struct inode **node, int follow)
{
	if (!ufs_devp)
		return ENODEV;
	if (in->pn_path[0] != '/') {
		if (in->pn_path != in->pn_buf || in->pn_bufsize < MAXPATHLEN)
			return ENAMETOOLONG;
		int err = boot_absolute(in->pn_path);
		if (err)
			return err;
		in->pn_pathlen = strlen(in->pn_path);
	}
	fileid_t f = { .fi_devp = ufs_devp };
	char component[MAXNAMELEN];
	unsigned links = 0;
	size_t n = 0;
	ino_t parent = UFSROOTINO;
	while (in->pn_pathlen) {
		if (walk_inode(&f, parent))
			return EIO;
		if ((f.fi_inode->i_smode & IFMT) != IFDIR)
			return ENOTDIR;
		pn_skipslash(in);
		if (!in->pn_pathlen)
			break;
		int error = pn_getcomponent(in, component);
		if (error)
			return error;
		if (strcmp(component, ".") == 0)
			continue;
		ino_t ino;
		if (usr_mounted && !n && !strcmp(component, "usr")) {
			f.fi_devp = &usr_disk;
			ino = UFSROOTINO;
		} else if (f.fi_devp == &usr_disk && n == 4 && !strcmp(component, "..")) {
			f.fi_devp = ufs_devp;
			ino = UFSROOTINO;
		} else {
			ino = dlook(&f, component);
			if (!ino)
				return ENOENT;
		}
		if (walk_inode(&f, ino))
			return EIO;
		if ((follow || in->pn_pathlen) && (f.fi_inode->i_smode & IFMT) == IFLNK) {
			if (++links > MAXSYMLINKS)
				return ELOOP;
			if ((error = link_data(&f)) != 0)
				return error;
			pathname_t link = { .pn_path = f.fi_memp, .pn_pathlen = f.fi_inode->i_size };
			if (*link.pn_path == '/') {
				n = 0;
				parent = UFSROOTINO;
				f.fi_devp = ufs_devp;
			}
			if ((error = pn_insert(in, &link, strlen(component))) != 0)
				return error;
			continue;
		}
		parent = ino;
		if (strcmp(component, "..") == 0) {
			while (n && out->pn_buf[--n] != '/') {}
			continue;
		}
		size_t len = strlen(component);
		if (n + 1 + len >= out->pn_bufsize)
			return ENAMETOOLONG;
		out->pn_buf[n++] = '/';
		bcopy(component, out->pn_buf + n, len);
		n += len;
	}
	if (!n)
		out->pn_buf[n++] = '/';
	out->pn_buf[n] = 0;
	out->pn_path = out->pn_buf;
	out->pn_pathlen = n;
	if (node)
		*node = f.fi_inode;
	return 0;
}

int
boot_lookup(pathname_t *in, pathname_t *out, struct inode **node)
{
	return boot_walk(in, out, node, 1);
}

int
lookuppn(pathname_t *in, pathname_t *out, int follow, vnode_t **dir, vnode_t **vp)
{
	if (!out || dir || vp || follow != FOLLOW)
		return ENOTSUP;
	struct stat64_32 st;
	if (zpl_path(in->pn_path)) {
		if (in->pn_buf != in->pn_path || in->pn_bufsize < ZPL_PATH_MAX)
			return ENAMETOOLONG;
		int err = zpl_normalize(in->pn_path, 0, 0);
		if (err)
			return err;
		if (zpl_path(in->pn_path)) {
			err = zpl_stat(in->pn_path, &st);
			if (err)
				return err;
		}
	}
	if (zpl_path(in->pn_path) || disk_stat(in->pn_path, &st)) {
		size_t n = strlcpy(out->pn_buf, in->pn_path, out->pn_bufsize);
		if (n >= out->pn_bufsize)
			return ENAMETOOLONG;
		out->pn_path = out->pn_buf;
		out->pn_pathlen = n;
		return 0;
	}
	return boot_lookup(in, out, NULL);
}

/* Called only while the line editor has the guest stopped. Keep the
 * scratch space separate from user addresses and open descriptions. */
static char names[65536];

__attribute__((export_name("completionBuffer")))
uintptr_t completion_buffer(void) { return (uintptr_t)names; }

/* At an idle prompt, copy one regular tmpfs file through the same
 * scratch buffer. No descriptor or user mapping survives a call. */
__attribute__((export_name("exportChunk")))
int
export_chunk(unsigned offset)
{
	const char prefix[] = "/var/tmp/";
	if (strnlen(names, MAXPATHLEN) >= MAXPATHLEN ||
	    strncmp(names, prefix, sizeof (prefix) - 1))
		return -EINVAL;
	const char *leaf = names + sizeof (prefix) - 1;
	if (!*leaf || *leaf == '.' || strchr(leaf, '/'))
		return -EINVAL;
	struct stat64_32 st;
	int err = ram_stat(names, NULL, &st);
	if (err)
		return -err;
	if (!S_ISREG(st.st_mode) || boot_mode_access(st.st_uid, st.st_gid, st.st_mode, 4, 1))
		return -EACCES;
	if (st.st_size > 8 * 1024 * 1024)
		return -EFBIG;
	ramfile_t *file;
	err = ram_open(names, 0, 0, &file);
	if (err)
		return -err;
	size_t pos = offset;
	int n = ram_copy(file, &pos, names, sizeof (names));
	ram_close(file);
	return n;
}

__attribute__((export_name("completionLookup")))
int
completion_lookup(int directory)
{
	char path[MAXPATHLEN] = {0};
	pathname_t in = { .pn_buf = names, .pn_bufsize = MAXPATHLEN,
	    .pn_path = names, .pn_pathlen = strnlen(names, MAXPATHLEN) };
	if (!in.pn_pathlen)
		return -ENOENT;
	if (in.pn_pathlen >= MAXPATHLEN)
		return -ENAMETOOLONG;
	if (disk_directory(names)) {
		if (!directory)
			return IFDIR | 0755;
		bcopy(DISK_NAME, names, sizeof (DISK_NAME));
		return sizeof (DISK_NAME);
	}
	pathname_t out = { .pn_buf = path, .pn_bufsize = sizeof (path) };
	struct inode *ip = NULL;
	int err = boot_lookup(&in, &out, &ip);
	if (err || !ip)
		return err ? -err : -EIO;
	if (!directory)
		return ip->i_mode;
	if ((ip->i_mode & IFMT) != IFDIR)
		return -ENOTDIR;
	fileid_t file = { .fi_devp = boot_volume(path) == USR_FS ? &usr_disk : ufs_devp,
	    .fi_inode = ip };
	file.fi_memp = file.fi_buf;
	struct dirinfo cursor = { .fi = &file };
	struct direct *d;
	unsigned used = 0;
	while ((d = readdir(&cursor)) != NULL) {
		if (d->d_namlen > MAXNAMLEN || d->d_reclen < DIRSIZ(d))
			return -EIO;
		if (used + d->d_namlen >= sizeof (names))
			return -ENOSPC;
		bcopy(d->d_name, names + used, d->d_namlen);
		used += d->d_namlen;
		names[used++] = 0;
	}
	return used;
}

int
emit_entry(ino_t ino, size_t next, const char *entry, unsigned namelen,
    uintptr_t addr, unsigned len, int wide)
{
	if (namelen > MAXNAMLEN)
		return -ENAMETOOLONG;
	unsigned n = wide ? DIRENT64_RECLEN(namelen) :
	    DIRENT32_RECLEN(namelen);
	if (n > len)
		return -EINVAL;
	union {
		dirent32_t small;
		dirent64_t large;
		char storage[DIRENT64_RECLEN(MAXNAMLEN)];
	} record;
	bzero(&record, sizeof (record));
	char *name;
	if (wide) {
		record.large.d_ino = ino;
		record.large.d_off = next;
		record.large.d_reclen = n;
		name = record.large.d_name;
	} else {
		record.small.d_ino = ino;
		record.small.d_off = next;
		record.small.d_reclen = n;
		name = record.small.d_name;
	}
	bcopy(entry, name, namelen);
	if (copyout(&record, (void *)addr, n))
		return -EFAULT;
	return n;
}

/* Reopen by inode on each call. Refill the containing UFS block before
 * resuming at a nonzero offset, as readdir retains a block pointer. */
int
boot_entries(ino_t ino, size_t *pos, uint32_t addr, unsigned len, int wide, int dev)
{
	if (dev == DISK_DIR) {
		static const char *const entries[] = { ".", "..", DISK_NAME };
		if (*pos >= 3)
			return 0;
		const char *name = entries[*pos];
		int n = emit_entry(*pos == 1 ? 2 : ino, *pos + 1, name,
		    strlen(name), addr, len, wide);
		if (n > 0)
			(*pos)++;
		return n;
	}
	fileid_t file = { .fi_devp = dev == USR_FS ? &usr_disk : ufs_devp };
	if (walk_inode(&file, ino))
		return -EIO;
	if (dev == ROOT_FS && ino == UFSROOTINO && *pos == file.fi_inode->i_size &&
	    zpl_present()) {
		int n = emit_entry(ZPL_NODE, *pos + 1, "zones", 5, addr, len, wide);
		if (n > 0)
			(*pos)++;
		return n;
	}
	if (*pos >= file.fi_inode->i_size)
		return 0;
	struct dirinfo cursor = { .fi = &file,
	    .loc = *pos - blkoff(&file.fi_devp->un_fs.di_fs, *pos) };
	if (cursor.loc < 0 || blkoff(&file.fi_devp->un_fs.di_fs, cursor.loc) != 0)
		return -EIO;
	/* A cached inode can leave fi_memp unset. The first readdir starts
	 * at the block boundary and diskread fills this same local buffer. */
	file.fi_memp = file.fi_buf;
	unsigned used = 0;
	if (len > MAXGETDENTS_SIZE)
		len = MAXGETDENTS_SIZE;
	struct direct *d;
	while ((d = readdir(&cursor)) != NULL) {
		if (cursor.loc <= *pos)
			continue;
		if (d->d_namlen > MAXNAMLEN || d->d_reclen < DIRSIZ(d))
			return -EIO;
		int n = emit_entry(d->d_ino, cursor.loc, d->d_name, d->d_namlen,
		    (uintptr_t)addr + used, len - used, wide);
		if (n < 0)
			return n == -EINVAL && used ? (int)used : n;
		used += n;
		*pos = cursor.loc;
	}
	return used;
}

int
boot_statfs(uint32_t buf, int dev, int wide)
{
	struct fs *fs = dev == USR_FS ? &usr_disk.un_fs.di_fs : &ufs_devp->un_fs.di_fs;
	statvfs64_32_t st = {0};
	st.f_bsize = fs->fs_bsize;
	st.f_frsize = fs->fs_fsize;
	st.f_blocks = fs->fs_dsize;
	st.f_bfree = (uint64_t)fs->fs_cstotal.cs_nbfree * fs->fs_frag +
	    fs->fs_cstotal.cs_nffree;
	st.f_files = (uint64_t)fs->fs_ncg * fs->fs_ipg;
	st.f_ffree = fs->fs_cstotal.cs_nifree;
	st.f_fsid = dev;
	bcopy("ufs", st.f_basetype, 4);
	st.f_flag = ST_RDONLY;
	st.f_namemax = MAXNAMLEN;
	if (!wide) {
		if (st.f_blocks > UINT32_MAX || st.f_bfree > UINT32_MAX ||
		    st.f_files > UINT32_MAX || st.f_ffree > UINT32_MAX)
			return -EOVERFLOW;
		statvfs32_t small = {
			.f_bsize = st.f_bsize, .f_frsize = st.f_frsize,
			.f_blocks = st.f_blocks, .f_bfree = st.f_bfree,
			.f_files = st.f_files, .f_ffree = st.f_ffree,
			.f_fsid = dev, .f_flag = ST_RDONLY, .f_namemax = MAXNAMLEN
		};
		bcopy("ufs", small.f_basetype, 4);
		return -copyout(&small, (void *)(uintptr_t)buf, sizeof (small));
	}
	return -copyout(&st, (void *)(uintptr_t)buf, sizeof (st));
}

/* Keep a private inode copy across boot_ufs cache evictions. Read
 * through the outer UFS device even while serving a nested disk read. */
int
boot_backing(uint32_t off, void *dst, unsigned n)
{
	static struct inode backing;
	static devid_t *outer;
	if (!outer) {
		fileid_t f = { .fi_devp = ufs_devp };
		if (openi(&f, UFSROOTINO) || !f.fi_inode)
			return EIO;
		ino_t ino = dlook(&f, &USR_IMAGE[1]);
		if (!ino || openi(&f, ino) || !f.fi_inode ||
		    (f.fi_inode->i_smode & IFMT) != IFREG || f.fi_inode->i_size > INT32_MAX)
			return EIO;
		backing = *f.fi_inode;
		outer = ufs_devp;
	}
	if ((uint64_t)off + n > backing.i_size)
		return EIO;
	fileid_t f = { .fi_devp = outer, .fi_inode = &backing, .fi_offset = off };
	while (n) {
		f.fi_count = 0;
		if (getblock_noopt(&f) || !f.fi_count)
			return EIO;
		unsigned part = n < f.fi_count ? n : f.fi_count;
		bcopy(f.fi_memp, dst, part);
		n -= part;
		f.fi_offset += part;
		dst = (char *)dst + part;
	}
	return 0;
}
