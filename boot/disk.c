/* Whole-disk block and raw nodes for the optional worker-owned data disk. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/stat.h>
#include <sys/proc.h>
#include <sys/errno.h>
#include <sys/dkio.h>
#include "disk.h"
#include "../zvol/device.h"

/* Matches the disk roles passed by boot/start.mjs. Only a separate
 * helper sees the ioctl exchange. Raw disks can host a pool but do
 * not expose the volume creation shortcut. */
enum { DISK_PLAIN, DISK_ZFS, DISK_READER, DISK_WRITER, DISK_RAW };
static int zvol, blank, verified;
static int pool_disk(void) { return zvol == DISK_ZFS || zvol == DISK_RAW; }
int zvol_writer(void) { return zvol == DISK_WRITER; }

static uint64_t capacity;
static uint8_t buffer[65536];

enum { DISK_READ, DISK_WRITE, DISK_FLUSH, DISK_QUERY, DISK_REPLY, DISK_MUTATE, DISK_ACTIVE };
__attribute__((import_module("host"), import_name("block")))
extern int block_io(unsigned, uint64_t, void *, unsigned);

__attribute__((export_name("attachDisk")))
void
attach_disk(uint64_t bytes, int role, int empty)
{
	capacity = bytes;
	zvol = role;
	verified = 0;
	blank = role && empty;
}

int
zvol_command(const char *path)
{
	return zvol && zvol != DISK_RAW && !strcmp(path, "/sbin/zvolctl");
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
	return pool_disk() && !blank;
}

int
zvol_query(struct zvol_query *q)
{
	if (verified) {
		q->op |= ZQ_RW;
		return block_io(DISK_ACTIVE, 0, q, sizeof (*q));
	}
	int rc = block_io(DISK_QUERY, 0, q, sizeof (*q));
	if (q->op == ZQ_STAT && !strcmp(q->name, "/zones")) {
		/* A raw disk can contain arbitrary bytes. Leave the namespace
		 * empty unless the read-only probe recognized our ZPL root. */
		if (!rc && !q->error && S_ISDIR(q->zp.mode))
			verified = !q->zp.nomount;
		else if (zvol == DISK_RAW)
			zvol = DISK_PLAIN;
	}
	return rc;
}

int
zvol_mutate(struct zvol_query *q)
{
	if (!pool_disk())
		return ENOTSUP;
	if (q->op == ZQ_CREATE ? !blank : blank)
		return q->op == ZQ_CREATE ? EEXIST : ENOENT;
	if (q->op != ZQ_CREATE) {
		if (!verified) {
			static struct zvol_query root;
			root.op = ZQ_STAT;
			(void) strlcpy(root.name, "/zones", sizeof (root.name));
			if (zvol_query(&root) || root.error)
				return EIO;
			/* Metadata operations can target an unmounted root. */
			if (!verified && root.zp.nomount &&
			    (q->op == ZQ_DATASET_CREATE || q->op == ZQ_SNAP_CREATE || q->op == ZQ_CLONE)) {
				q->op |= ZQ_RW;
				return block_io(DISK_ACTIVE, 0, q, sizeof (*q)) ? EIO : q->error;
			}
			if (!verified)
				return ENOTSUP;
		}
		return zvol_query(q) ? EIO : q->error;
	}
	int result = block_io(DISK_MUTATE, 0, q, sizeof (*q));
	if (result > 0 && !q->error && !q->zp.nomount)
		verified = 1;
	/* Preserve the blank state on preflight rejection only. */
	if (result != 0)
		blank = 0;
	return result < 0 ? EIO : q->error;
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
		if (zvol != DISK_READER && zvol != DISK_WRITER)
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
		if (write && zvol == DISK_READER)
			return -EROFS;
		if (write && copyin(ptr, buffer, n))
			return done ? (int)done : -EFAULT;
		if (write) {
			if (zvol == DISK_RAW && blank)
				zvol = DISK_PLAIN;
			verified = blank = 0;
		}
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
