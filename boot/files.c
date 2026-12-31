/* One early process. Snapshot the metadata before closing a boot_ufs
 * descriptor, since a close can invalidate the entire boot inode cache. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <sys/filep.h>
#include <sys/bootvfs.h>
#include <sys/pathname.h>
#include <sys/stat.h>
#include <sys/fcntl.h>
#include <sys/syscall.h>
#include <sys/errno.h>
#include <sys/vmem.h>
#include <vm/seg_kmem.h>
#include "ramfile.h"

extern struct boot_fs_ops bufs_ops;
extern int boot_lookup(pathname_t *, pathname_t *, struct inode **);
#define NFDS 32
static struct {
	char path[MAXPATHLEN];
	ramfile_t *ram;
	size_t offset;
	int access;
	struct stat64_32 st;
} files[NFDS];

static int
lookup(uint32_t path, char *name, struct stat64_32 *st)
{
	pathname_t in;
	int error = pn_get((char *)(uintptr_t)path, UIO_USERSPACE, &in);
	if (error)
		return error;
	pathname_t out = { .pn_buf = name, .pn_bufsize = MAXPATHLEN };
	struct inode *ip;
	error = boot_lookup(&in, &out, &ip);
	pn_free(&in);
	if (error)
		return error;
	bzero(st, sizeof (*st));
	st->st_dev = 1;
	st->st_ino = ip->i_number;
	st->st_mode = ip->i_mode;
	st->st_nlink = ip->i_nlink;
	st->st_uid = ip->i_uid;
	st->st_gid = ip->i_gid;
	st->st_size = ip->i_size;
	st->st_blocks = ip->i_blocks;
	st->st_blksize = 4096;
	st->st_atim.tv_sec = ip->i_atime.tv_sec;
	st->st_mtim.tv_sec = ip->i_mtime.tv_sec;
	st->st_ctim.tv_sec = ip->i_ctime.tv_sec;
	bcopy("ufs", st->st_fstype, 4);
	return 0;
}

static int
valid(unsigned fd)
{
	return fd >= 3 && fd < NFDS && files[fd].path[0];
}

/* Reopening avoids keeping pointers into boot_ufs's shared inode cache. */
static int
read_ufs(unsigned fd, uint32_t buf, size_t count)
{
	char bytes[8192];
	size_t off = files[fd].offset;
	if (!count || off >= files[fd].st.st_size)
		return 0;
	if (count > sizeof (bytes))
		count = sizeof (bytes);
	int f = bufs_ops.fsw_open(files[fd].path, 0);
	if (f < 0)
		return -EIO;
	ssize_t n = bufs_ops.fsw_lseek(f, off, 0) ? -1 :
	    bufs_ops.fsw_read(f, bytes, count);
	bufs_ops.fsw_close(f);
	if (n < 0)
		return -EIO;
	if (copyout(bytes, (void *)(uintptr_t)buf, n))
		return -EFAULT;
	files[fd].offset += n;
	return n;
}

__attribute__((export_name("fileCall")))
int
file_call(int call, uint32_t a, uint32_t b, uint32_t c)
{
	char name[MAXPATHLEN], dest[MAXPATHLEN];
	struct stat64_32 st;
	int error;
	if (call == SYS_open || call == SYS_open64 || call == SYS_stat64 ||
	    call == SYS_unlink || call == SYS_rename) {
		error = copyinstr((char *)(uintptr_t)a, name, sizeof (name), NULL);
		if (error)
			return -error;
	}
	switch (call) {
	case SYS_open:
	case SYS_open64: {
		int fd;
		for (fd = 3; fd < NFDS && valid(fd); fd++)
			;
		if (fd == NFDS)
			return -EMFILE;
		if (ram_path(name)) {
			if ((error = ram_open(name, b, c, &files[fd].ram)) != 0)
				return -error;
		} else {
			if (b & ~(O_LARGEFILE | O_CLOEXEC))
				return -EROFS;
			if ((error = lookup(a, name, &files[fd].st)) != 0)
				return -error;
			if (!S_ISREG(files[fd].st.st_mode))
				return -EISDIR;
		}
		files[fd].access = b & O_ACCMODE;
		files[fd].offset = 0;
		bcopy(name, files[fd].path, strlen(name) + 1);
		return fd;
	}
	case SYS_unlink:
		return -ram_remove(name, NULL);
	case SYS_rename:
		error = copyinstr((char *)(uintptr_t)b, dest, sizeof (dest), NULL);
		return error ? -error : -ram_remove(name, dest);
	case SYS_ioctl:
		return valid(a) ? -ENOTTY : -EBADF;
	case SYS_write:
	case SYS_read:
		if (!valid(a) || (call == SYS_write && files[a].access == O_RDONLY) ||
		    (call == SYS_read && files[a].access == O_WRONLY))
			return -EBADF;
		if (!files[a].ram)
			return read_ufs(a, b, c);
		return ram_io(files[a].ram, call == SYS_write, &files[a].offset, b, c);
	case SYS_close:
		if (!valid(a))
			return -EBADF;
		if (files[a].ram)
			ram_close(files[a].ram);
		files[a].ram = NULL;
		files[a].path[0] = 0;
		return 0;
	case SYS_stat64:
		error = ram_path(name) ? ram_stat(name, NULL, &st) : lookup(a, name, &st);
		if (error)
			return -error;
		break;
	case SYS_fstat64:
		if (!valid(a))
			return -EBADF;
		if (files[a].ram)
			(void) ram_stat(NULL, files[a].ram, &st);
		else
			st = files[a].st;
		break;
	default:
		return -ENOSYS;
	}
	return -copyout(&st, (void *)(uintptr_t)b, sizeof (st));
}

/* Reopen by canonical name only on the immutable archive. */
int
read_object(unsigned fd, void **data, size_t *len)
{
	if (!valid(fd))
		return EBADF;
	if (files[fd].ram)
		return ENOEXEC;
	*len = files[fd].st.st_size;
	if (!*len || *len > 8 * 1024 * 1024)
		return ENOEXEC;
	int file = bufs_ops.fsw_open(files[fd].path, 0);
	if (file < 0)
		return EIO;
	*data = vmem_alloc(heap_arena, *len, VM_NOSLEEP);
	ssize_t n = *data ? bufs_ops.fsw_read(file, *data, *len) : 0;
	bufs_ops.fsw_close(file);
	if (!*data)
		return ENOMEM;
	if (n != *len) {
		vmem_free(heap_arena, *data, *len);
		return EIO;
	}
	return 0;
}

/* Boot archive offsets fit signed 32 bits, even for SYS_llseek. */
__attribute__((export_name("seek")))
int
seek(unsigned fd, int64_t delta, int whence)
{
	if (!valid(fd))
		return -EBADF;
	struct stat64_32 st;
	if (files[fd].ram)
		(void) ram_stat(NULL, files[fd].ram, &st);
	else
		st = files[fd].st;
	int64_t base;
	switch (whence) {
	case 0: base = 0; break;
	case 1: base = files[fd].offset; break;
	case 2: base = st.st_size; break;
	default: return -EINVAL;
	}
	if (delta < -base)
		return -EINVAL;
	if (delta > INT32_MAX - base)
		return -EOVERFLOW;
	files[fd].offset = base + delta;
	return files[fd].offset;
}
