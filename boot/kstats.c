/* Read-only i386 kstat chain for the standalone global zone. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/zone.h>
#include <sys/kstat.h>
#include <sys/stat.h>
#include <sys/errno.h>
#include "kstats.h"

_Static_assert(sizeof (kstat32_t) == 152, "i386 kstat header");
_Static_assert(sizeof (kstat_named_t) == 48, "i386 named data");

int
kstats_stat(const char *name, struct stat64_32 *st)
{
	if (strcmp(name, "/dev/kstat"))
		return 0;
	bzero(st, sizeof (*st));
	st->st_dev = 3;
	st->st_ino = st->st_rdev = BOOT_KSTAT;
	st->st_mode = S_IFCHR | 0444;
	st->st_nlink = 1;
	return 1;
}

/* libkstat discovers the chain by reading kid zero with an empty
 * buffer. The size and flags on ENOMEM tell it how much to allocate. */
int
kstats_ioctl(unsigned op, uint32_t addr)
{
	if (op == (KSTAT_IOC_CHAIN_ID))
		return 1;
	if (op != (KSTAT_IOC_READ))
		return op == (KSTAT_IOC_WRITE) ? -EACCES : -ENOTTY;
	kstat32_t request;
	void *dest = (void *)(uintptr_t)addr;
	if (copyin(dest, &request, sizeof (request)))
		return -EFAULT;
	const zone_t *zone = curproc->p_zone;
	unsigned len = strlen(zone->zone_name) + 1;
	kstat_named_t pages = { .name = "physmem",
	    .data_type = KSTAT_DATA_UINT32, .value.ui32 = physmem };
	struct {
		kstat_named_t field;
		char name[ZONENAME_MAX];
	} misc = { .field = { .name = "zonename", .data_type = KSTAT_DATA_STRING } };
	kstat32_t headers[] = {
		{ .ks_module = "unix", .ks_name = "kstat_headers", .ks_class = "kstat",
		    .ks_flags = KSTAT_FLAG_VAR_SIZE, .ks_type = KSTAT_TYPE_RAW },
		{ .ks_module = "unix", .ks_name = "system_pages", .ks_class = "pages",
		    .ks_type = KSTAT_TYPE_NAMED, .ks_ndata = 1, .ks_data_size = sizeof (pages) },
		{ .ks_module = "zones", .ks_instance = zone->zone_id, .ks_class = "zone_misc",
		    .ks_type = KSTAT_TYPE_NAMED, .ks_flags = KSTAT_FLAG_LONGSTRINGS,
		    .ks_ndata = 1, .ks_data_size = sizeof (misc.field) + len }
	};
	unsigned count = sizeof (headers) / sizeof (*headers);
	unsigned kid = request.ks_kid;
	if (kid >= count)
		return -ENXIO;
	for (unsigned i = 0; i < count; i++)
		headers[i].ks_kid = i;
	headers[0].ks_ndata = count;
	headers[0].ks_data_size = sizeof (headers);
	(void) strlcpy(headers[2].ks_name, zone->zone_name, sizeof (headers[2].ks_name));
	kstat32_t result = headers[kid];
	result.ks_next = request.ks_next;
	result.ks_data = request.ks_data;
	result.ks_snaptime = gethrtime();
	if (copyout(&result, dest, sizeof (result)))
		return -EFAULT;
	if (request.ks_data_size < result.ks_data_size)
		return -ENOMEM;
	if ((uint64_t)result.ks_data + result.ks_data_size > (1ULL << 32))
		return -EFAULT;
	bcopy(zone->zone_name, misc.name, len);
	KSTAT_NAMED_STR_PTR(&misc.field) = (char *)(uintptr_t)(result.ks_data + sizeof (misc.field));
	KSTAT_NAMED_STR_BUFLEN(&misc.field) = len;
	const void *data[] = {headers, &pages, &misc};
	return copyout(data[kid], (void *)(uintptr_t)result.ks_data,
	    result.ks_data_size) ? -EFAULT : 1;
}
