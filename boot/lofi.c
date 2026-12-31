/* Read the indexed gzip lofi volume shipped in the SmartOS boot archive.
 * The index and per-segment flag match common/io/lofi.c. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/stat.h>
#include <sys/ddipropdefs.h>
#include <sys/lofi.h>
#include <sys/zmod.h>
#include <sys/kmem.h>
#include <sys/kobj.h>
#include "lofi.h"

#define SEGMENT (128 * 1024)
#define INDEX_MAX 8192
#define HEADER (MAXALGLEN + 12)
static uint64_t index_be[INDEX_MAX];
static uint32_t count, last, length;
static uint8_t packed[SEGMENT + 1], unpacked[SEGMENT];
static uint32_t cached = UINT32_MAX;

/* zmod's allocator uses the kernel object loader allocation interface. */
void *kobj_zalloc(size_t n, int flags) { return kmem_zalloc(n, KM_NOSLEEP); }
void zmemcpy(uint8_t *dst, const uint8_t *src, unsigned n) { bcopy(src, dst, n); }
void kobj_free(void *p, size_t n) { kmem_free(p, n); }

static int
map_volume(void)
{
	uint32_t hdr[HEADER / 4];
	if (boot_backing(0, hdr, HEADER))
		return EIO;
	uint32_t n = __builtin_bswap32(hdr[10]);
	last = __builtin_bswap32(hdr[11]);
	if (strncmp((char *)hdr, "gzip", 5) || __builtin_bswap32(hdr[9]) != SEGMENT ||
	    n < 2 || n > INDEX_MAX || !last || last > SEGMENT)
		return EINVAL;
	unsigned bytes = n * sizeof (uint64_t);
	if (boot_backing(HEADER, index_be, bytes) || index_be[0])
		return EIO;
	for (unsigned i = 0; i < n; i++) {
		uint64_t off = __builtin_bswap64(index_be[i]);
		if (off > INT32_MAX - HEADER - bytes)
			return EINVAL;
		index_be[i] = HEADER + bytes + off;
		if (i && (index_be[i] <= index_be[i - 1] ||
		    index_be[i] - index_be[i - 1] > sizeof (packed)))
			return EINVAL;
	}
	count = n - 1;
	length = (count - 1) * SEGMENT + last;
	return 0;
}

int
lofi_ioctl32(unsigned cmd, uint32_t ptr)
{
	if (cmd != LOFI_MAP_FILE)
		return -ENOTTY;
	struct lofi_ioctl li;
	if (copyin((void *)(uintptr_t)ptr, &li, sizeof (li)))
		return -EFAULT;
	if (li.li_crypto_enabled || li.li_labeled || li.li_id ||
	    strncmp(li.li_filename, USR_IMAGE, sizeof (USR_IMAGE)))
		return -ENOTSUP;
	if (count)
		return -EBUSY;
	int error = map_volume();
	if (error)
		return -error;
	li.li_id = 1;
	li.li_readonly = B_TRUE;
	bcopy("gzip", li.li_algorithm, 5);
	if (copyout(&li, (void *)(uintptr_t)ptr, sizeof (li))) {
		count = length = 0;
		return -EFAULT;
	}
	return 1;
}

int
lofi_stat(const char *path, struct stat64_32 *st)
{
	int control = !strcmp(path, "/dev/lofictl");
	if (!control && (!count || strcmp(path, USR_DEVICE)))
		return 0;
	bzero(st, sizeof (*st));
	st->st_dev = 3;
	st->st_ino = st->st_rdev = control ? LOFI_CONTROL : LOFI_VOLUME;
	st->st_mode = control ? S_IFCHR | 0600 : S_IFBLK | 0400;
	st->st_nlink = 1;
	st->st_size = control ? 0 : length;
	return 1;
}

static int
decode(uint32_t index)
{
	if (cached == index)
		return 0;
	unsigned bytes = index_be[index + 1] - index_be[index];
	if (boot_backing(index_be[index], packed, bytes))
		return EIO;
	cached = UINT32_MAX;
	size_t size = index + 1 == count ? last : SEGMENT;
	if (packed[0] == UNCOMPRESSED) {
		if (bytes != size + 1)
			return EIO;
		bcopy(packed + 1, unpacked, size);
	} else {
		size_t actual = size;
		if (z_uncompress(unpacked, &actual, packed + 1, bytes - 1) || size != actual)
			return EIO;
	}
	cached = index;
	return 0;
}

int
lofi_read(uint32_t off, void *dst, unsigned n)
{
	if (!count || off > length || n > length - off)
		return EIO;
	while (n) {
		if (decode(off / SEGMENT))
			return EIO;
		unsigned start = off % SEGMENT, part = SEGMENT - start;
		if (part > n)
			part = n;
		bcopy(unpacked + start, dst, part);
		dst = (char *)dst + part;
		n -= part;
		off += part;
	}
	return 0;
}

int
lofi_copy(size_t *off, uint32_t addr, unsigned n)
{
	uint8_t block[8192];
	if (*off >= length || !n)
		return 0;
	if (n > sizeof (block))
		n = sizeof (block);
	if (n > length - *off)
		n = length - *off;
	if (lofi_read(*off, block, n))
		return -EIO;
	if (copyout(block, (void *)(uintptr_t)addr, n))
		return -EFAULT;
	*off += n;
	return n;
}
