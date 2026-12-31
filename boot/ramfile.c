/* Small, flat volatile directory. An open handle survives rename/unlink.
 * Contents belong to one boot instance and never reach the source UFS. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/user.h>
#include <sys/fcntl.h>
#include <sys/errno.h>
#include "ramfile.h"

__attribute__((import_module("user"), import_name("load8")))
extern int load8(uint32_t);

static struct ramfile {
	char name[MAXPATHLEN];
	unsigned refs;
	mode_t mode;
	size_t size;
	uint8_t bytes[65536];
} nodes[8];

int
ram_path(const char *path)
{
	static const char prefix[] = "/etc/svc/volatile/";
	if (strncmp(path, prefix, sizeof (prefix) - 1))
		return 0;
	const char *leaf = path + sizeof (prefix) - 1;
	if (!*leaf || !strcmp(leaf, ".") || !strcmp(leaf, ".."))
		return 0;
	for (; *leaf; leaf++)
		if (*leaf == '/')
			return 0;
	return 1;
}

static ramfile_t *
find_node(const char *path)
{
	for (ramfile_t *f = nodes; f < nodes + 8; f++)
		if (!strcmp(f->name, path))
			return f;
	return NULL;
}

int
ram_open(const char *name, int flags, int mode, ramfile_t **handle)
{
	if (flags & ~(O_CREAT | O_EXCL | O_TRUNC | O_WRONLY | O_RDWR |
	    O_LARGEFILE | O_CLOEXEC | O_NOFOLLOW | O_APPEND) || (flags & O_ACCMODE) == 3 ||
	    ((flags & O_TRUNC) && !(flags & O_ACCMODE)))
		return EINVAL;
	ramfile_t *f = find_node(name);
	if (!f) {
		if (!(flags & O_CREAT))
			return ENOENT;
		for (f = nodes; f < nodes + 8; f++)
			if (!f->refs && !f->name[0])
				break;
		if (f == nodes + 8)
			return ENOSPC;
		f->mode = S_IFREG | (mode & 0777 & ~PTOU(curproc)->u_cmask);
		bcopy(name, f->name, strlen(name) + 1);
		f->size = 0;
	} else if ((flags & O_CREAT) && (flags & O_EXCL)) {
		return EEXIST;
	}
	if (flags & O_TRUNC)
		f->size = 0;
	f->refs++;
	*handle = f;
	return 0;
}

void
ram_close(ramfile_t *f)
{
	f->refs--;
}

int
ram_remove(const char *path, const char *dest)
{
	if (!ram_path(path) || (dest && !ram_path(dest)))
		return EROFS;
	ramfile_t *f = find_node(path);
	if (!f)
		return ENOENT;
	if (dest) {
		ramfile_t *old = find_node(dest);
		if (old)
			old->name[0] = 0;
		bcopy(dest, f->name, strlen(dest) + 1);
	} else {
		f->name[0] = 0;
	}
	return 0;
}

int
ram_io(ramfile_t *f, int writing, size_t *off, uint32_t ptr, size_t len)
{
	if (writing) {
		if (*off > sizeof (f->bytes) || len > sizeof (f->bytes) - *off)
			return -EFBIG;
		if (*off > f->size)
			bzero(f->bytes + f->size, *off - f->size);
		for (size_t i = 0; i < len; i++) {
			int byte = (uint64_t)ptr + i <= UINT32_MAX ? load8(ptr + i) : -1;
			if (byte < 0)
				return i ? (int)i : -EFAULT;
			f->bytes[(*off)++] = byte;
			if (f->size < *off)
				f->size = *off;
		}
	} else {
		if (*off >= f->size)
			return 0;
		if (len > f->size - *off)
			len = f->size - *off;
		if (copyout(f->bytes + *off, (void *)(uintptr_t)ptr, len))
			return -EFAULT;
		*off += len;
	}
	return len;
}

int
ram_stat(const char *name, ramfile_t *f, struct stat64_32 *st)
{
	if (!f && !(f = find_node(name)))
		return ENOENT;
	bzero(st, sizeof (*st));
	st->st_dev = 2;
	st->st_ino = 1 + (f - nodes);
	st->st_mode = f->mode;
	st->st_size = f->size;
	st->st_nlink = f->name[0] != 0;
	st->st_blksize = 4096;
	st->st_blocks = (f->size + 511) / 512;
	bcopy("tmpfs", st->st_fstype, 6);
	return 0;
}
