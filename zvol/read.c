/* Resolve paths in legacy and SA filesystems. Reject other object
 * types before reading their bonus data as a legacy znode. */
#include <sys/types.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/dsl_prop.h>
#include <sys/dmu_objset.h>
#include <sys/stat.h>
#include <sys/zap.h>
#include <sys/zfs_znode.h>
#include <sys/zfs_sa.h>
#include <sys/zfs_ioctl.h>
#include <sys/dsl_destroy.h>
#include "device.h"
#include "staging.h"
#include "sa.h"

static int
stat_inode(objset_t *os, uint64_t id, struct zvol_stat *st)
{
	dmu_object_info_t info;
	int error = dmu_object_info(os, id, &info);
	if (error)
		return error;
	if (info.doi_type != DMU_OT_DIRECTORY_CONTENTS && info.doi_type != DMU_OT_PLAIN_FILE_CONTENTS)
		return ENOTSUP;
	if (info.doi_bonus_type == DMU_OT_SA)
		return stat_sa(os, id, info.doi_type, st);
	if (info.doi_bonus_type != DMU_OT_ZNODE || info.doi_bonus_size < sizeof (znode_phys_t))
		return ENOTSUP;
	dmu_buf_t *db;
	if ((error = dmu_bonus_hold(os, id, st, &db)) != 0)
		return error;
	const znode_phys_t *zp = db->db_data;
	*st = (struct zvol_stat){
	    .ino = id, .parent = zp->zp_parent, .size = zp->zp_size, .links = zp->zp_links,
	    .mode = zp->zp_mode, .uid = zp->zp_uid, .gid = zp->zp_gid,
	    .atime = zp->zp_atime[0], .mtime = zp->zp_mtime[0], .ctime = zp->zp_ctime[0]
	};
	dmu_buf_rele(db, st);
	if (info.doi_type == DMU_OT_DIRECTORY_CONTENTS ? !S_ISDIR(st->mode) : !S_ISREG(st->mode))
		return ENOTSUP;
	return 0;
}

/* For ZPL requests q.props is the length of the mounted child prefix.
 * Zero selects the pool root. Never derive a dataset from a file name. */
int
zpl_target(const struct zvol_query *q, char *dataset, const char **path)
{
	unsigned n = q->props ? q->props : 6;
	if (q->name[sizeof (q->name) - 1] || n > strlen(q->name) ||
	    strncmp(q->name, "/zones", 6) || (q->name[6] && q->name[6] != '/') ||
	    (q->name[n] && q->name[n] != '/') || (q->props && n < 8))
		return EINVAL;
	bcopy(q->name + 1, dataset, n - 1);
	dataset[n - 1] = 0;
	if (q->props && ((strchr(dataset + 6, '/') && !staged_image(dataset)) || strchr(dataset, '@') ||
	    strchr(dataset, '%') || strchr(dataset, '$') || strchr(dataset, '#')))
		return EINVAL;
	*path = q->name + n;
	return 0;
}

int
resolve_path(objset_t *os, const char *path, struct zvol_stat *st)
{
	if (dmu_objset_type(os) != DMU_OST_ZFS || (*path && *path != '/'))
		return ENOENT;
	uint64_t version, id;
	int error = zap_lookup(os, MASTER_NODE_OBJ, ZPL_VERSION_STR, 8, 1, &version);
	if (error || (version != ZPL_VERSION_2 && version != ZPL_VERSION_SA))
		return ENOTSUP;
	error = zap_lookup(os, MASTER_NODE_OBJ, ZFS_ROOT_OBJ, 8, 1, &id);
	while (!error) {
		error = stat_inode(os, id, st);
		if (error || !*path)
			break;
		if (!S_ISDIR(st->mode))
			return ENOTDIR;
		while (*path == '/')
			path++;
		if (!*path)
			break;
		char name[256];
		unsigned n = 0;
		while (*path && *path != '/') {
			if (n == sizeof (name) - 1)
				return ENAMETOOLONG;
			name[n++] = *path++;
		}
		name[n] = 0;
		if (!strcmp(name, ".") || !strcmp(name, ".."))
			return EINVAL;
		uint64_t entry;
		error = zap_lookup(os, id, name, 8, 1, &entry);
		if (!error)
			id = ZFS_DIRENT_OBJ(entry);
	}
	return error;
}

/* The dedicated worker serializes mutations. Require a real empty ZPL
 * root on our pool and the properties used by imgadm. The DMU refuses
 * to destroy a head with children or snapshots. Never recurse here. */
int
drop_empty_holder(const char *name)
{
	uint64_t canmount, quota;
	char owner[16];
	if (!image_holder(name) ||
	    dsl_prop_get("zones", ZPL_OWNER, 1, sizeof (owner), owner, NULL) ||
	    strcmp(owner, "1") ||
	    dsl_prop_get(name, "canmount", sizeof (canmount), 1, &canmount, NULL) ||
	    canmount != ZFS_CANMOUNT_NOAUTO ||
	    dsl_prop_get(name, "quota", sizeof (quota), 1, &quota, NULL) || !quota)
		return ENOTSUP;
	struct zvol_stat root;
	objset_t *os;
	int error = dmu_objset_hold(name, &root, &os);
	if (error)
		return error;
	dmu_objset_stats_t stats = {0};
	dmu_objset_fast_stat(os, &stats);
	if (stats.dds_inconsistent || stats.dds_is_snapshot || stats.dds_origin[0])
		error = ENOTSUP;
	else
		error = resolve_path(os, "", &root);
	if (!error && (!S_ISDIR(root.mode) || root.size != 2))
		error = EBUSY;
	if (!error) {
		/* Require an empty ZAP as well as the znode's entry count. */
		zap_cursor_t cursor;
		zap_attribute_t attr;
		zap_cursor_init_serialized(&cursor, os, root.ino, 0);
		if (zap_cursor_retrieve(&cursor, &attr) != ENOENT)
			error = EBUSY;
		zap_cursor_fini(&cursor);
	}
	dmu_objset_rele(os, &root);
	return error ? error : dsl_destroy_head(name);
}

/* Check the underlying directory, even if a child is currently mounted.
 * The caller serializes all mutations until creation is complete. */
int
zpl_check_mountpoint(const char *path)
{
	struct zvol_stat st;
	objset_t *os;
	int error = dmu_objset_hold("zones", &st, &os);
	if (error)
		return error;
	error = resolve_path(os, path, &st);
	dmu_objset_rele(os, &st);
	if (error)
		return error == ENOENT ? 0 : error;
	return S_ISDIR(st.mode) && st.size == 2 ? 0 : EEXIST;
}

static int
read_dir(objset_t *os, struct zvol_query *q)
{
	if (!S_ISDIR(q->zp.mode))
		return ENOTDIR;
	zap_cursor_t cursor;
	zap_attribute_t attr;
	zap_cursor_init_serialized(&cursor, os, q->zp.ino, q->cookie);
	int error = zap_cursor_retrieve(&cursor, &attr);
	if (!error) {
		zap_cursor_advance(&cursor);
		q->cookie = zap_cursor_serialize(&cursor);
	}
	zap_cursor_fini(&cursor);
	if (error)
		return error;
	if (attr.za_integer_length != 8 || attr.za_num_integers != 1)
		return EIO;
	q->size = strlcpy(q->packed, attr.za_name, sizeof (q->packed));
	return stat_inode(os, ZFS_DIRENT_OBJ(attr.za_first_integer), &q->zp);
}

#include "ctldir.h"
#include "append.h"

int
zpl_query(struct zvol_query *q)
{
	char dataset[sizeof (q->name)], mount[MAXPATHLEN];
	const char *path;
	int error = zpl_target(q, dataset, &path);
	if (error)
		return error;
	error = dsl_prop_get(dataset, "mountpoint", 1, sizeof (mount), mount, NULL);
	if (error)
		return error;
	uint64_t canmount = ZFS_CANMOUNT_ON;
	if (q->op == ZQ_STAT && !*path) {
		error = dsl_prop_get(dataset, "canmount", sizeof (canmount), 1, &canmount, NULL);
		if (error)
			return error;
	}
	/* Auto-mount only a dataset initialized by this disk format. */
	char owner[16];
	if (dsl_prop_get("zones", ZPL_OWNER, 1, sizeof (owner), owner, NULL) ||
	    strcmp(owner, "1"))
		return ENOTSUP;
	int ctl = 0;
	if (zpl_control(path)) {
		error = control_target(dataset, &path, &ctl);
		if (error)
			return error;
	}
	objset_t *os;
	if ((error = dmu_objset_hold(dataset, q, &os)) != 0)
		return error;
	if (ctl && q->op == ZQ_READDIR) {
		error = control_next(os, ctl, q);
		dmu_objset_rele(os, q);
		return error;
	}
	error = ctl ? control_stat(os, ctl, &q->zp) : resolve_path(os, path, &q->zp);
	if (!error && q->op == ZQ_STAT) {
		uint64_t ref, avail, usedobjs, availobjs;
		dmu_objset_space(os, &ref, &avail, &usedobjs, &availobjs);
		q->object = dmu_objset_is_snapshot(os) ? dmu_objset_id(os) : 0;
		q->zp.referenced = ref;
		q->zp.available = avail;
		q->zp.usedobjs = usedobjs;
		q->zp.availobjs = availobjs;
		q->zp.nomount = !strcmp(mount, "none") ? ZPL_NEVER : ZPL_AUTO;
		if (!q->zp.nomount && canmount != ZFS_CANMOUNT_ON)
			q->zp.nomount = canmount == ZFS_CANMOUNT_NOAUTO ? ZPL_MANUAL : ZPL_NEVER;
		if (!*path) {
			uint64_t version;
			error = zap_lookup(os, MASTER_NODE_OBJ, ZPL_VERSION_STR, 8, 1, &version);
			if (!error && version == ZPL_VERSION_SA) {
				q->zp.nomount |= ZPL_IMAGE;
				if (writable_clone(os))
					q->zp.nomount |= ZPL_CAN_APPEND;
			}
		}
	} else if (!error && q->op == ZQ_READLINK) {
		error = readlink_sa(os, q);
	} else if (!error && q->op == ZQ_READDIR) {
		error = read_dir(os, q);
	} else if (!error && q->op == ZQ_READ) {
		if (q->size > sizeof (q->packed))
			error = EINVAL;
		else if (!S_ISREG(q->zp.mode))
			error = EISDIR;
		else if (q->cookie >= q->zp.size)
			q->size = 0;
		else {
			if (q->size > q->zp.size - q->cookie)
				q->size = q->zp.size - q->cookie;
			error = dmu_read(os, q->zp.ino, q->cookie, q->size, q->packed, DMU_READ_PREFETCH);
		}
	}
	dmu_objset_rele(os, q);
	return error;
}

/* Match zfs_get_zplprop's master-node names and missing defaults. */
int
zpl_properties(objset_t *os, nvlist_t **out)
{
	uint64_t version;
	int error = zap_lookup(os, MASTER_NODE_OBJ, ZPL_VERSION_STR, 8, 1, &version);
	if (error || (version != ZPL_VERSION_2 && version != ZPL_VERSION_SA))
		return ENOTSUP;
	if ((error = nvlist_alloc(out, NV_UNIQUE_NAME, 0)) ||
	    (error = nvlist_add_uint64(*out, "version", version)))
		return error;
	const char *names[] = {"normalization", "utf8only", "casesensitivity"};
	for (unsigned i = 0; i < ARRAY_SIZE(names); i++) {
		uint64_t value;
		error = zap_lookup(os, MASTER_NODE_OBJ, names[i], 8, 1, &value);
		if (error == ENOENT)
			value = i == 2 ? ZFS_CASE_SENSITIVE : 0;
		else if (error)
			return error;
		if ((error = nvlist_add_uint64(*out, names[i], value)))
			return error;
	}
	return 0;
}
