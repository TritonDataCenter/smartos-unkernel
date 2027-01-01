/* As in zfs_ctldir.c the control directories are virtual. Snapshots
 * and their directory contents are always read from the native DMU. */
#include <sys/zfs_ctldir.h>
#include <zfs_namecheck.h>

static int
control_target(char *dataset, const char **path, int *ctl)
{
	const char *s = *path;
	while (s[1] == '/')
		s++;
	if (!strcmp(s, "/.zfs")) {
		*ctl = ZFSCTL_INO_ROOT;
		return 0;
	}
	if (!strcmp(s, "/.zfs/snapshot")) {
		*ctl = ZFSCTL_INO_SNAPDIR;
		return 0;
	}
	const char prefix[] = "/.zfs/snapshot/";
	if (strncmp(s, prefix, sizeof (prefix) - 1))
		return ENOENT;
	s += sizeof (prefix) - 1;
	const char *end = strchr(s, '/');
	if (end == NULL)
		end = s + strlen(s);
	size_t n = strlen(dataset);
	if (n + 1 + (end - s) >= ZFS_MAX_DATASET_NAME_LEN)
		return ENAMETOOLONG;
	dataset[n++] = '@';
	bcopy(s, dataset + n, end - s);
	dataset[n + (end - s)] = 0;
	if (zfs_component_namecheck(dataset + n, NULL, NULL))
		return ENOENT;
	*path = end;
	return 0;
}

static int
control_next(objset_t *os, int ctl, struct zvol_query *q)
{
	if (ctl == ZFSCTL_INO_ROOT) {
		if (q->cookie)
			return ENOENT;
		q->size = strlcpy(q->packed, "snapshot", MAXNAMELEN);
		q->cookie = 1;
		q->zp.ino = ZFSCTL_INO_SNAPDIR;
		return 0;
	}
	uint64_t id, cursor = q->cookie;
	int error = dmu_snapshot_list_next(os, MAXNAMELEN, q->packed, &id, &cursor, NULL);
	if (!error) {
		q->size = strlen(q->packed);
		q->cookie = cursor;
		q->zp.ino = id;
	}
	return error;
}

static int
control_stat(objset_t *os, int ctl, struct zvol_stat *st)
{
	int error = resolve_path(os, "", st);
	if (error)
		return error;
	st->parent = ctl == ZFSCTL_INO_ROOT ? st->ino : ZFSCTL_INO_ROOT;
	st->ino = ctl;
	st->mode = S_IFDIR | 0555;
	st->links = st->size = 3;
	if (ctl == ZFSCTL_INO_SNAPDIR) {
		char name[MAXNAMELEN];
		uint64_t id, cursor = 0, count = 0;
		while (!(error = dmu_snapshot_list_next(os, sizeof (name), name, &id, &cursor, NULL)))
			count++;
		if (error != ENOENT)
			return error;
		st->links = st->size = count + 2;
		st->mtime = st->ctime = dmu_objset_snap_cmtime(os).tv_sec;
	}
	return 0;
}
