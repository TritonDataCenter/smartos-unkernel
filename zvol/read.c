/* Resolve paths in the dedicated ZPL v2 root. Reject unsupported object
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
#include "device.h"

static int
stat_inode(objset_t *os, uint64_t id, struct zvol_stat *st)
{
	dmu_object_info_t info;
	int error = dmu_object_info(os, id, &info);
	if (error)
		return error;
	if ((info.doi_type != DMU_OT_DIRECTORY_CONTENTS && info.doi_type != DMU_OT_PLAIN_FILE_CONTENTS) ||
	    info.doi_bonus_type != DMU_OT_ZNODE || info.doi_bonus_size < sizeof (znode_phys_t))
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

int
resolve_path(objset_t *os, const char *path, struct zvol_stat *st)
{
	if (dmu_objset_type(os) != DMU_OST_ZFS || strncmp(path, "/zones", 6) ||
	    (path[6] && path[6] != '/'))
		return ENOENT;
	uint64_t version, id;
	int error = zap_lookup(os, MASTER_NODE_OBJ, ZPL_VERSION_STR, 8, 1, &version);
	if (error || version != ZPL_VERSION_2)
		return ENOTSUP;
	error = zap_lookup(os, MASTER_NODE_OBJ, ZFS_ROOT_OBJ, 8, 1, &id);
	path += 6;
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

int
zpl_query(struct zvol_query *q)
{
	char mount[MAXPATHLEN];
	int error = dsl_prop_get("zones", "mountpoint", 1, sizeof (mount), mount, NULL);
	if (error)
		return error;
	/* Auto-mount only a dataset initialized by this disk format. */
	char owner[16];
	if (dsl_prop_get("zones", ZPL_OWNER, 1, sizeof (owner), owner, NULL) ||
	    strcmp(owner, "1"))
		return ENOTSUP;
	objset_t *os;
	if ((error = dmu_objset_hold("zones", q, &os)) != 0)
		return error;
	error = resolve_path(os, q->name, &q->zp);
	if (!error && q->op == ZQ_STAT) {
		uint64_t ref, avail, usedobjs, availobjs;
		dmu_objset_space(os, &ref, &avail, &usedobjs, &availobjs);
		q->zp.referenced = ref;
		q->zp.available = avail;
		q->zp.usedobjs = usedobjs;
		q->zp.availobjs = availobjs;
		q->zp.nomount = !strcmp(mount, "none");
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

/* zfs_get_zplprop reads these master-node entries. ZPL v2 predates the
 * case, normalization and UTF-8 controls and uses the illumos defaults. */
int
zpl_properties(objset_t *os, nvlist_t **out)
{
	uint64_t version;
	int error = zap_lookup(os, MASTER_NODE_OBJ, ZPL_VERSION_STR, 8, 1, &version);
	if (error || version != ZPL_VERSION_2)
		return ENOTSUP;
	if ((error = nvlist_alloc(out, NV_UNIQUE_NAME, 0)) ||
	    (error = nvlist_add_uint64(*out, "version", version)) ||
	    (error = nvlist_add_uint64(*out, "normalization", 0)) ||
	    (error = nvlist_add_uint64(*out, "utf8only", 0)) ||
	    (error = nvlist_add_uint64(*out, "casesensitivity", ZFS_CASE_SENSITIVE)))
		return error;
	return 0;
}
