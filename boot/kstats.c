/* Read-only x86 kstat chain for the standalone global zone. */
#include <sys/param.h>
#include <sys/sysmacros.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/zone.h>
#include <sys/kstat.h>
#include <sys/cpuvar.h>
#include <sys/stat.h>
#include <sys/errno.h>
#include "kstats.h"
#include "sessions.h"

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

_Static_assert(sizeof (kstat_t) == 184, "amd64 kstat header");

/* Build both layouts from one set of records. No host pointer belongs
 * in the chain. libkstat maintains its own next and data pointers. */
static kstat_t
native_header(const kstat32_t *ks)
{
	kstat_t h = { .ks_kid = ks->ks_kid, .ks_instance = ks->ks_instance,
	    .ks_type = ks->ks_type, .ks_flags = ks->ks_flags,
	    .ks_ndata = ks->ks_ndata, .ks_data_size = ks->ks_data_size };
	bcopy(ks->ks_module, h.ks_module, sizeof (h.ks_module));
	bcopy(ks->ks_name, h.ks_name, sizeof (h.ks_name));
	bcopy(ks->ks_class, h.ks_class, sizeof (h.ks_class));
	return h;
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
	int wide = curproc->p_model == DATAMODEL_LP64;
	union { kstat32_t small; kstat_t native; } request;
	void *dest = (void *)(uintptr_t)addr;
	if (copyin(dest, &request, wide ? sizeof (request.native) : sizeof (request.small)))
		return -EFAULT;
	const zone_t *zone = curproc->p_zone;
	unsigned len = strlen(zone->zone_name) + 1;
	kstat_named_t boot = { .name = "boot_time",
	    .data_type = KSTAT_DATA_UINT32, .value.ui32 = session_boot_time() };
	kstat_named_t pages = { .name = "physmem",
	    .data_type = KSTAT_DATA_UINT32, .value.ui32 = physmem };
	struct {
		kstat_named_t field;
		char name[ZONENAME_MAX];
	} misc = { .field = { .name = "zonename", .data_type = KSTAT_DATA_STRING } };
	/* KSTAT_DATA_LONG is returned to i386 readers as KSTAT_DATA_INT32. */
	kstat_named_t info[] = {
		{ .name = "state", .data_type = KSTAT_DATA_CHAR },
		{ .name = "state_begin", .data_type = KSTAT_DATA_INT32 },
		{ .name = "cpu_type", .data_type = KSTAT_DATA_CHAR },
		{ .name = "fpu_type", .data_type = KSTAT_DATA_CHAR }
	};
	mutex_enter(&cpu_lock);
	const cpu_t *cp = cpu[0];
	(void) strlcpy(info[0].value.c, cpu_get_state_str(cp->cpu_flags),
	    sizeof (info[0].value.c));
	if (wide) {
		info[1].data_type = KSTAT_DATA_INT64;
		info[1].value.i64 = cp->cpu_state_begin;
	} else {
		info[1].value.i32 = cp->cpu_state_begin;
	}
	(void) strlcpy(info[2].value.c, cp->cpu_type_info.pi_processor_type,
	    sizeof (info[2].value.c));
	(void) strlcpy(info[3].value.c, cp->cpu_type_info.pi_fputypes,
	    sizeof (info[3].value.c));
	mutex_exit(&cpu_lock);
	kstat32_t headers[] = {
		{ .ks_module = "unix", .ks_name = "kstat_headers", .ks_class = "kstat",
		    .ks_flags = KSTAT_FLAG_VAR_SIZE, .ks_type = KSTAT_TYPE_RAW },
		{ .ks_module = "unix", .ks_name = "system_pages", .ks_class = "pages",
		    .ks_type = KSTAT_TYPE_NAMED, .ks_ndata = 1, .ks_data_size = sizeof (pages) },
		{ .ks_module = "zones", .ks_instance = zone->zone_id, .ks_class = "zone_misc",
		    .ks_type = KSTAT_TYPE_NAMED, .ks_flags = KSTAT_FLAG_LONGSTRINGS,
		    .ks_ndata = 1, .ks_data_size = sizeof (misc.field) + len },
		{ .ks_module = "cpu_info", .ks_name = "cpu_info0", .ks_class = "misc",
		    .ks_type = KSTAT_TYPE_NAMED, .ks_ndata = ARRAY_SIZE(info),
		    .ks_data_size = sizeof (info) },
		{ .ks_module = "unix", .ks_name = "system_misc", .ks_class = "misc",
		    .ks_type = KSTAT_TYPE_NAMED, .ks_ndata = 1, .ks_data_size = sizeof (boot) }
	};
	unsigned count = ARRAY_SIZE(headers);
	unsigned kid = wide ? request.native.ks_kid : request.small.ks_kid;
	if (kid >= count)
		return -ENXIO;
	for (unsigned i = 0; i < count; i++)
		headers[i].ks_kid = i;
	headers[0].ks_ndata = count;
	headers[0].ks_data_size = sizeof (headers);
	(void) strlcpy(headers[2].ks_name, zone->zone_name, sizeof (headers[2].ks_name));
	kstat_t native[ARRAY_SIZE(headers)];
	uintptr_t address;
	size_t capacity;
	if (wide) {
		headers[0].ks_data_size = sizeof (native);
		bzero(native, sizeof (native));
		for (unsigned i = 0; i < count; i++)
			native[i] = native_header(&headers[i]);
		kstat_t result = native[kid];
		result.ks_next = request.native.ks_next;
		result.ks_data = request.native.ks_data;
		result.ks_snaptime = gethrtime();
		if (copyout(&result, dest, sizeof (result)))
			return -EFAULT;
		address = (uintptr_t)result.ks_data;
		capacity = request.native.ks_data_size;
	} else {
		kstat32_t result = headers[kid];
		result.ks_next = request.small.ks_next;
		result.ks_data = request.small.ks_data;
		result.ks_snaptime = gethrtime();
		if (copyout(&result, dest, sizeof (result)))
			return -EFAULT;
		address = result.ks_data;
		capacity = request.small.ks_data_size;
	}
	size_t size = headers[kid].ks_data_size;
	if (capacity < size)
		return -ENOMEM;
	if (address > (1ULL << 32) - size)
		return -EFAULT;
	bcopy(zone->zone_name, misc.name, len);
	KSTAT_NAMED_STR_PTR(&misc.field) = (char *)(address + sizeof (misc.field));
	KSTAT_NAMED_STR_BUFLEN(&misc.field) = len;
	const void *data[] = { wide ? (void *)native : (void *)headers, &pages, &misc, info, &boot };
	return copyout(data[kid], (void *)address, size) ? -EFAULT : 1;
}
