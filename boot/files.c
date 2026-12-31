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

extern struct boot_fs_ops bufs_ops;
extern int boot_lookup(pathname_t *, pathname_t *, struct inode **);
#define NFDS 32
static struct {
	char path[MAXPATHLEN];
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

__attribute__((export_name("fileCall")))
int
file_call(int call, uint32_t a, uint32_t b, uint32_t c)
{
	char name[MAXPATHLEN];
	struct stat64_32 st;
	int error;
	switch (call) {
	case SYS_open:
	case SYS_open64:
		if (b & ~(O_LARGEFILE | O_CLOEXEC))
			return -EROFS;
		if ((error = lookup(a, name, &st)) != 0)
			return -error;
		if (!S_ISREG(st.st_mode))
			return -EISDIR;
		for (int fd = 3; fd < NFDS; fd++) {
			if (!valid(fd)) {
				bcopy(name, files[fd].path, strlen(name) + 1);
				files[fd].st = st;
				return fd;
			}
		}
		return -EMFILE;
	case SYS_close:
		if (!valid(a))
			return -EBADF;
		files[a].path[0] = 0;
		return 0;
	case SYS_stat64:
		if ((error = lookup(a, name, &st)) != 0)
			return -error;
		break;
	case SYS_fstat64:
		if (!valid(a))
			return -EBADF;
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
