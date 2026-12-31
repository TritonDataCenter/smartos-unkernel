/* Read-only /etc/mnttab for the two boot volumes. No wall-clock mount
 * timestamp is recorded during bootstrap. Both rows use the epoch. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/stat.h>
#include <sys/mntio.h>
#include "lofi.h"
#include "volume.h"

#define ROOT_ROW "boot_archive\t/\tufs\tro\t0\n"
#define ROOT_SIZE (sizeof (ROOT_ROW) - 1)
static const char mounts[] = ROOT_ROW USR_DEVICE "\t/usr\tufs\tro\t0\n";

size_t
mount_table_size(void)
{
	return boot_volume("/usr") == USR_FS ? sizeof (mounts) - 1 : ROOT_SIZE;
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

/* i386 mntentbuf and extmnttab. All five strings live in the caller's
 * buffer. Only advance on success so libc can retry with more space. */
int
mount_table_ioctl(size_t *off, unsigned cmd, uint32_t arg)
{
	size_t end = mount_table_size();
	if (cmd == MNTIOC_NMNTS) {
		uint32_t count = end == ROOT_SIZE ? 1 : 2;
		return copyout(&count, (void *)(uintptr_t)arg, sizeof (count)) ? -EFAULT : 0;
	}
	if (cmd != MNTIOC_GETMNTENT && cmd != MNTIOC_GETEXTMNTENT)
		return -ENOTTY;
	if (*off >= end)
		return MNTFS_EOF;
	if (*off != 0 && *off != ROOT_SIZE)
		return -EINVAL;
	struct { uint32_t entry, size, buf; } request;
	if (copyin((void *)(uintptr_t)arg, &request, sizeof (request)))
		return -EFAULT;
	size_t n = *off ? end - ROOT_SIZE : ROOT_SIZE;
	if (request.size < n)
		return MNTFS_TOOLONG;
	if (request.buf > UINT32_MAX - (n - 1))
		return -EFAULT;
	char row[sizeof (mounts)];
	bcopy(mounts + *off, row, n);
	uint32_t fields[7] = { request.buf, 0, 0, 0, 0, 0, *off ? USR_FS : ROOT_FS };
	unsigned next = 1;
	for (size_t i = 0; i < n; i++) {
		if (row[i] == '\t') {
			row[i] = 0;
			fields[next++] = request.buf + i + 1;
		}
	}
	row[n - 1] = 0;
	size_t size = cmd == MNTIOC_GETEXTMNTENT ? sizeof (fields) : 5 * sizeof (uint32_t);
	if (copyout(row, (void *)(uintptr_t)request.buf, n) ||
	    copyout(fields, (void *)(uintptr_t)request.entry, size))
		return -EFAULT;
	*off += n;
	return 0;
}
