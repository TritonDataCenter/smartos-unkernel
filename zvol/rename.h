#include "staging.h"

/* Limit renames to native filesystems on this pool. A snapshot
 * can change its tag only, never the name of its owning dataset. */
static int
rename_dataset(struct zvol_query *q)
{
	extern int zpl_check_mountpoint(const char *);
	char *old = q->name, *dest = q->packed;
	if (old[sizeof (q->name) - 1] || !q->size || q->size > sizeof (q->name) ||
	    dest[q->size - 1] || strlen(dest) + 1 != q->size)
		return EINVAL;
	char *at = strchr(old, '@');
	if (at) {
		if (strncmp(old, dest, at - old + 1) || strchr(old, '%') || strchr(dest, '%'))
			return ENOTSUP;
		*at = 0;
		int staged = staged_image(old);
		*at = '@';
		if (staged) {
			if (zfs_component_namecheck(at + 1, 0, 0) ||
			    zfs_component_namecheck(strchr(dest, '@') + 1, 0, 0))
				return EINVAL;
		} else if (snapshot_name(old) || snapshot_name(dest)) {
			return ENOTSUP;
		}
	} else if (staged_image(old)) {
		/* The only nested promotion is to the same image UUID. */
		if (strlen(dest) != 42 || strncmp(old, dest, 42))
			return ENOTSUP;
	} else if (!child_name(old) || !child_name(dest) || image_holder(old)) {
		return ENOTSUP;
	}
	objset_t *os;
	int error = dmu_objset_hold(old, q, &os);
	if (error)
		return error;
	int fs = dmu_objset_type(os) == OST_ZFS;
	dmu_objset_rele(os, q);
	if (!fs)
		return ENOTSUP;
	if (at) {
		*at = 0;
		error = dsl_dataset_rename_snapshot(old, at + 1, strchr(dest, '@') + 1, 0);
		*at = '@';
		return error;
	}
	error = zpl_check_mountpoint(dest + sizeof (POOL) - 1);
	return error ? error : dsl_dir_rename(old, dest);
}
