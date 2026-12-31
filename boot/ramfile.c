/* Small, flat volatile directory. An open handle survives rename/unlink.
 * Contents belong to one boot instance and never reach the source UFS. */
#include <sys/param.h>
#include <sys/sysmacros.h>
#include <sys/systm.h>
#include <sys/user.h>
#include <sys/fcntl.h>
#include <sys/errno.h>
#include <sys/vmem.h>
#include <vm/seg_kmem.h>
#include "ramfile.h"

#define CHUNK_SIZE (16 * 1024)
#define FILE_LIMIT (8 * 1024 * 1024)
#define NODE_COUNT 256

__attribute__((import_module("user"), import_name("load8")))
extern int load8(uint32_t);

static struct ramfile {
	char name[MAXPATHLEN];
	unsigned refs;
	mode_t mode;
	size_t size;
	uint8_t *chunk[FILE_LIMIT / CHUNK_SIZE];
} nodes[NODE_COUNT];

static void
discard(ramfile_t *f)
{
	for (unsigned i = 0; i < FILE_LIMIT / CHUNK_SIZE; i++)
		if (f->chunk[i]) {
			vmem_free(heap_arena, f->chunk[i], CHUNK_SIZE);
			f->chunk[i] = NULL;
		}
	f->size = 0;
}

static void
remove_name(ramfile_t *f)
{
	f->name[0] = 0;
	if (!f->refs)
		discard(f);
}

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
	for (ramfile_t *f = nodes; f < nodes + NODE_COUNT; f++)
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
		for (f = nodes; f < nodes + NODE_COUNT; f++)
			if (!f->refs && !f->name[0])
				break;
		if (f == nodes + NODE_COUNT)
			return ENOSPC;
		f->mode = S_IFREG | (mode & 0777 & ~PTOU(curproc)->u_cmask);
		bcopy(name, f->name, strlen(name) + 1);
		f->size = 0;
	} else if ((flags & O_CREAT) && (flags & O_EXCL)) {
		return EEXIST;
	}
	if (flags & O_TRUNC)
		discard(f);
	f->refs++;
	*handle = f;
	return 0;
}

void
ram_close(ramfile_t *f)
{
	if (--f->refs == 0 && !f->name[0])
		discard(f);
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
		if (old == f)
			return 0;
		if (old)
			remove_name(old);
		bcopy(dest, f->name, strlen(dest) + 1);
	} else {
		remove_name(f);
	}
	return 0;
}

int
ram_io(ramfile_t *f, int writing, size_t *off, uint32_t ptr, size_t len)
{
	static const uint8_t zero[CHUNK_SIZE];
	if (!len || (!writing && *off >= f->size))
		return 0;
	if (writing && (*off >= FILE_LIMIT || len > FILE_LIMIT - *off))
		return -EFBIG;
	if (!writing && len > f->size - *off)
		len = f->size - *off;
	if ((uint64_t)ptr + len > (1ULL << 32))
		return -EFAULT;
	size_t done = 0;
	while (done < len) {
		unsigned idx = *off / CHUNK_SIZE, within = *off % CHUNK_SIZE;
		size_t n = MIN(len - done, CHUNK_SIZE - within);
		uint8_t *chunk = f->chunk[idx];
		if (writing) {
			if (!chunk) {
				chunk = vmem_alloc(heap_arena, CHUNK_SIZE, VM_NOSLEEP);
				if (!chunk)
					return done ? (int)done : -ENOSPC;
				bzero(chunk, CHUNK_SIZE);
				f->chunk[idx] = chunk;
			}
			for (size_t i = 0; i < n; i++) {
				int byte = load8(ptr + done);
				if (byte < 0)
					return done ? (int)done : -EFAULT;
				chunk[within + i] = byte;
				done++;
				(*off)++;
				if (*off > f->size)
					f->size = *off;
			}
		} else {
			const uint8_t *src = chunk ? chunk : zero;
			if (copyout(src + within, (void *)(uintptr_t)(ptr + done), n))
				return done ? (int)done : -EFAULT;
			done += n;
			*off += n;
		}
	}
	return done;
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
