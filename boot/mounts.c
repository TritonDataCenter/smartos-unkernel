/* Read-only /etc/mnttab for active volumes. No wall-clock mount
 * timestamp is recorded during bootstrap. Rows use the epoch. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/stat.h>
#include <sys/mntio.h>
#include <sys/proc.h>
#include "lofi.h"
#include "volume.h"
#include "zpl.h"
#include "ramfile.h"

#define ROOT_ROW "boot_archive\t/\tufs\tro\t0\n"
#define ROOT_SIZE (sizeof (ROOT_ROW) - 1)
#define USR_ROW USR_DEVICE "\t/usr\tufs\tro\t0\n"
#define ZPL_ROW(mode) "zones\t/zones\tzfs\t" mode "\t0\n"
#define TMP_ROW "swap\t/tmp\ttmpfs\trw\t0\n"
#define RUN_ROW "swap\t/var/run\ttmpfs\trw\t0\n"
static char mounts[sizeof (ROOT_ROW USR_ROW TMP_ROW RUN_ROW ZPL_ROW("rw")) +
    ZPL_CHILDREN * ZPL_ROW_MAX] = ROOT_ROW;

size_t
mount_table_size(void)
{
	size_t end = ROOT_SIZE;
	if (boot_volume("/usr") == USR_FS) {
		bcopy(USR_ROW, mounts + end, sizeof (USR_ROW) - 1);
		end += sizeof (USR_ROW) - 1;
	}
	if (ram_mounted("/tmp")) {
		bcopy(TMP_ROW, mounts + end, sizeof (TMP_ROW) - 1);
		end += sizeof (TMP_ROW) - 1;
	}
	if (ram_mounted("/var/run")) {
		bcopy(RUN_ROW, mounts + end, sizeof (RUN_ROW) - 1);
		end += sizeof (RUN_ROW) - 1;
	}
	if (zpl_mounted()) {
		bcopy(zpl_readonly() ? ZPL_ROW("ro") : ZPL_ROW("rw"),
		    mounts + end, sizeof (ZPL_ROW("rw")) - 1);
		end += sizeof (ZPL_ROW("rw")) - 1;
		end += zpl_mount_rows(mounts + end);
	}
	return end;
}

int
mount_table_read(size_t *off, uint32_t buf, size_t n)
{
	size_t end = mount_table_size();
	if (*off >= end || !n)
		return 0;
	if (n > end - *off)
		n = end - *off;
	if (copyout(mounts + *off, (void *)(uintptr_t)buf, n))
		return -EFAULT;
	*off += n;
	return n;
}

/* i386 and amd64 mntentbuf and extmnttab. All five strings live in the caller's
 * buffer. Only advance on success so libc can retry with more space. */
int
mount_table_ioctl(size_t *off, unsigned cmd, uint32_t arg)
{
	size_t end = mount_table_size();
	if (cmd == MNTIOC_NMNTS) {
		uint32_t count = 1 + (boot_volume("/usr") == USR_FS) +
		    ram_mounted("/tmp") + ram_mounted("/var/run") +
		    zpl_mounted() + zpl_child_count();
		return copyout(&count, (void *)(uintptr_t)arg, sizeof (count)) ? -EFAULT : 0;
	}
	if (cmd != MNTIOC_GETMNTENT && cmd != MNTIOC_GETEXTMNTENT)
		return -ENOTTY;
	if (*off >= end)
		return MNTFS_EOF;
	if (*off && mounts[*off - 1] != '\n')
		return -EINVAL;
	int wide = curproc->p_model == DATAMODEL_LP64;
	struct { uint64_t entry, size, buf; } request;
	if (wide) {
		if (copyin((void *)(uintptr_t)arg, &request, sizeof (request)))
			return -EFAULT;
	} else {
		struct { uint32_t entry, size, buf; } small;
		if (copyin((void *)(uintptr_t)arg, &small, sizeof (small)))
			return -EFAULT;
		request.entry = small.entry;
		request.size = small.size;
		request.buf = small.buf;
	}
	size_t n = 1;
	while (*off + n < end && mounts[*off + n - 1] != '\n')
		n++;
	if (request.size < n)
		return MNTFS_TOOLONG;
	if (request.entry > UINT32_MAX || request.buf > UINT32_MAX - (n - 1))
		return -EFAULT;
	char row[ZPL_ROW_MAX];
	if (n > sizeof (row))
		return MNTFS_TOOLONG;
	bcopy(mounts + *off, row, n);
	uint32_t dev = !*off ? ROOT_FS : row[0] == 'z' ? ZPL_FS : USR_FS;
	uint32_t fields[12] = { request.buf };
	unsigned next = 1;
	for (size_t i = 0; i < n; i++) {
		if (row[i] == '\t') {
			row[i] = 0;
			fields[next++ * (wide ? 2 : 1)] = request.buf + i + 1;
		}
	}
	row[n - 1] = 0;
	const char *path = row + strlen(row) + 1;
	if (dev == ZPL_FS)
		dev = zpl_device(path);
	else if (!strcmp(path, "/tmp"))
		dev = BOOT_TMPFS;
	else if (!strcmp(path, "/var/run"))
		dev = BOOT_RUNFS;
	fields[wide ? 11 : 6] = dev;
	size_t size = 5 * (wide ? 8 : 4);
	if (cmd == MNTIOC_GETEXTMNTENT)
		size += 2 * sizeof (uint32_t);
	if (copyout(row, (void *)(uintptr_t)request.buf, n) ||
	    copyout(fields, (void *)(uintptr_t)request.entry, size))
		return -EFAULT;
	*off += n;
	return 0;
}
