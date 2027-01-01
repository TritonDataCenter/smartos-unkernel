/* Whole-disk block and raw nodes for the optional worker-owned data disk. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/stat.h>
#include <sys/proc.h>
#include <sys/errno.h>
#include <sys/dkio.h>
#include "disk.h"
#include "../zvol/device.h"

static int zvol, blank;

static uint64_t capacity;
static uint8_t buffer[65536];

enum { DISK_READ, DISK_WRITE, DISK_FLUSH, DISK_QUERY, DISK_REPLY };
__attribute__((import_module("host"), import_name("block")))
extern int block_io(unsigned, uint64_t, void *, unsigned);

__attribute__((export_name("attachDisk")))
void
attach_disk(uint64_t bytes, int dedicated, int empty)
{
	capacity = bytes;
	zvol = dedicated;
	blank = dedicated && empty;
}

int
zvol_command(const char *path)
{
	return zvol && !strcmp(path, "/sbin/zvolctl");
}

int
disk_directory(const char *path)
{
	if (!capacity)
		return 0;
	if (!strcmp(path, "/dev/dsk") || !strcmp(path, "/dev/dsk/"))
		return 100;
	if (!strcmp(path, "/dev/rdsk") || !strcmp(path, "/dev/rdsk/"))
		return 101;
	return 0;
}

int
disk_stat(const char *path, struct stat64_32 *st)
{
	if (!capacity)
		return 0;
	if (zvol_command(path)) {
		bzero(st, sizeof (*st));
		st->st_dev = 3;
		st->st_ino = 102;
		st->st_mode = S_IFREG | 0555;
		st->st_nlink = 1;
		return 1;
	}
	int dir = disk_directory(path);
	if (dir) {
		bzero(st, sizeof (*st));
		st->st_dev = DISK_DIR;
		st->st_ino = dir;
		st->st_nlink = 2;
		st->st_mode = S_IFDIR | 0755;
		st->st_blksize = 4096;
		return 1;
	}
	int raw = !strcmp(path, "/dev/rdsk/" DISK_NAME);
	if (!raw && strcmp(path, "/dev/dsk/" DISK_NAME))
		return 0;
	bzero(st, sizeof (*st));
	st->st_dev = 3;
	st->st_ino = raw ? 101 : 100;
	st->st_rdev = 100;
	st->st_mode = (raw ? S_IFCHR : S_IFBLK) | 0600;
	st->st_nlink = 1;
	st->st_size = capacity;
	st->st_blksize = 4096;
	bcopy("devfs", st->st_fstype, 6);
	return 1;
}

int
zvol_active(void)
{
	return zvol == 1 && !blank;
}

int
zvol_query(struct zvol_query *q)
{
	return block_io(DISK_QUERY, 0, q, sizeof (*q));
}

int
disk_flush(void)
{
	return block_io(DISK_FLUSH, 0, NULL, 0);
}

int
disk_ioctl(unsigned cmd, uint32_t addr)
{
	void *dst = (void *)(uintptr_t)addr;
	struct dk_minfo_ext media = {
		.dki_media_type = DK_FIXED_DISK, .dki_lbsize = DEV_BSIZE,
		.dki_capacity = capacity / DEV_BSIZE, .dki_pbsize = 4096
	};
	switch (cmd) {
	case ZVOL_EXCHANGE: {
		static struct zvol_query q;
		if (zvol != 2)
			return -ENOTTY;
		if (copyin(dst, &q, sizeof (q)))
			return -EFAULT;
		if (block_io(DISK_REPLY, 0, &q, sizeof (q)))
			return -EIO;
		return -copyout(&q, dst, sizeof (q));
	}
	case ZVOL_BLANK:
		return blank ? 0 : -EPERM;
	case DKIOCFLUSHWRITECACHE:
		return disk_flush();
	case DKIOCGMEDIAINFO:
		return -copyout(&media, dst, sizeof (struct dk_minfo));
	case DKIOCGMEDIAINFOEXT:
		return -copyout(&media, dst, curproc->p_model == DATAMODEL_ILP32 ?
		    sizeof (struct dk_minfo_ext32) : sizeof (media));
	case DKIOCINFO: {
		struct dk_cinfo info = {
			.dki_cname = "kwblk", .dki_dname = "kwblk",
			.dki_ctype = DKC_DIRECT,
			.dki_maxtransfer = sizeof (buffer) / DEV_BSIZE
		};
		return -copyout(&info, dst, sizeof (info));
	}
	default:
		return -ENOTTY;
	}
}

/* The guest waits for completion before resuming or reusing the buffer. */
int
disk_io(int write, size_t *off, uint32_t addr, unsigned len)
{
	if (!len)
		return 0;
	if (len > INT32_MAX)
		return -EINVAL;
	if (*off >= capacity)
		return write ? -ENOSPC : 0;
	if (len > capacity - *off) {
		if (write)
			return -ENOSPC;
		len = capacity - *off;
	}
	if ((uint64_t)addr + len > (1ULL << 32))
		return -EFAULT;

	unsigned done = 0;
	while (done < len) {
		unsigned n = len - done;
		if (n > sizeof (buffer))
			n = sizeof (buffer);
		void *ptr = (void *)(uintptr_t)(addr + done);
		if (write && zvol == 2)
			return -EROFS;
		if (write && copyin(ptr, buffer, n))
			return done ? (int)done : -EFAULT;
		if (write)
			blank = 0;
		int rc = block_io(write ? DISK_WRITE : DISK_READ, *off, buffer, n);
		if (rc)
			return done ? (int)done : rc;
		if (!write && copyout(buffer, ptr, n))
			return done ? (int)done : -EFAULT;
		*off += n;
		done += n;
	}
	return done;
}
