/* Regular files in a dedicated, legacy ZPL v2 root. The caller imports
 * exclusively, serializes requests and syncs before acknowledging writes. */
#include <sys/types.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/dmu_objset.h>
#include <sys/dmu_tx.h>
#include <sys/fcntl.h>
#include <sys/stat.h>
#include <sys/zap.h>
#include <sys/zfs_znode.h>
#include <sys/zfs_sa.h>
#include <sys/zfs_stat.h>
#include "device.h"

extern int zpl_target(const struct zvol_query *, char *, const char **);
extern int resolve_path(objset_t *, const char *, struct zvol_stat *);
extern void zpl_acl(znode_phys_t *);
static char tag;

static int
hold_node(objset_t *os, uint64_t id, dmu_object_type_t type, dmu_buf_t **db)
{
	dmu_object_info_t info;
	int error = dmu_object_info(os, id, &info);
	if (error)
		return error;
	if (info.doi_type != type || info.doi_bonus_type != DMU_OT_ZNODE ||
	    info.doi_bonus_size < sizeof (znode_phys_t))
		return EIO;
	return dmu_bonus_hold(os, id, &tag, db);
}

static void
stamp(znode_phys_t *zp, uint64_t now)
{
	zp->zp_mtime[0] = zp->zp_ctime[0] = now;
	zp->zp_mtime[1] = zp->zp_ctime[1] = 0;
}

#include "directory.h"

/* Link the new znode and update the parent's entry count in one txg. */
static int
create_node(objset_t *os, const char *path, mode_t mode, uint64_t now, int directory)
{
	uint64_t root;
	const char *name;
	int error = parent_of(os, path, &root, &name);
	if (error)
		return error;
	dmu_buf_t *dir;
	if ((error = hold_node(os, root, DMU_OT_DIRECTORY_CONTENTS, &dir)))
		return error;
	dmu_tx_t *tx = dmu_tx_create(os);
	dmu_tx_hold_bonus(tx, root);
	dmu_tx_hold_zap(tx, root, B_TRUE, name);
	dmu_tx_hold_bonus(tx, DMU_NEW_OBJECT);
	if (directory)
		dmu_tx_hold_zap(tx, DMU_NEW_OBJECT, B_FALSE, NULL);
	error = dmu_tx_assign(tx, TXG_WAIT);
	if (error) {
		dmu_tx_abort(tx);
		goto out;
	}
	uint64_t id = directory ?
	    zap_create(os, DMU_OT_DIRECTORY_CONTENTS, DMU_OT_ZNODE, sizeof (znode_phys_t), tx) :
	    dmu_object_alloc(os, DMU_OT_PLAIN_FILE_CONTENTS,
	    8192, DMU_OT_ZNODE, sizeof (znode_phys_t), tx);
	dmu_buf_t *file;
	error = dmu_bonus_hold(os, id, &tag, &file);
	if (!error) {
		dmu_buf_will_dirty(file, tx);
		znode_phys_t *zp = file->db_data;
		*zp = (znode_phys_t){ .zp_gen = dmu_tx_get_txg(tx),
		    .zp_mode = (directory ? S_IFDIR : S_IFREG) | (mode & 0777), .zp_parent = root,
		    .zp_size = directory ? 2 : 0, .zp_links = directory ? 2 : 1, .zp_atime = {now, 0}, .zp_crtime = {now, 0} };
		stamp(zp, now);
		zpl_acl(zp);
		uint64_t value = id | ((uint64_t)IFTODT(zp->zp_mode) << 60);
		error = zap_add(os, root, name, 8, 1, &value, tx);
		dmu_buf_rele(file, &tag);
	}
	if (error) {
		(void)dmu_object_free(os, id, tx);
	} else {
		dmu_buf_will_dirty(dir, tx);
		znode_phys_t *parent = dir->db_data;
		parent->zp_size++;
		if (directory)
			parent->zp_links++;
		stamp(parent, now);
	}
	dmu_tx_commit(tx);
out:
	dmu_buf_rele(dir, &tag);
	return error;
}

/* Rebuild only browser-created trivial ACLs. Never replace an extended
 * ACL or convert a foreign file's permissions into owner/group/other. */
static int
change_mode(objset_t *os, struct zvol_query *q, uint64_t id)
{
	dmu_buf_t *db;
	int error = hold_node(os, id, DMU_OT_PLAIN_FILE_CONTENTS, &db);
	if (error)
		return error;
	znode_phys_t *zp = db->db_data;
	if (!(zp->zp_flags & ZFS_ACL_TRIVIAL) || zp->zp_acl.z_acl_extern_obj ||
	    zp->zp_acl.z_acl_version || zp->zp_uid || q->size > 0777) {
		dmu_buf_rele(db, &tag);
		return ENOTSUP;
	}
	dmu_tx_t *tx = dmu_tx_create(os);
	dmu_tx_hold_bonus(tx, id);
	error = dmu_tx_assign(tx, TXG_WAIT);
	if (error) {
		dmu_tx_abort(tx);
	} else {
		dmu_buf_will_dirty(db, tx);
		zp = db->db_data;
		zp->zp_mode = S_IFREG | q->size;
		zp->zp_flags &= ~ZFS_NO_EXECS_DENIED;
		zpl_acl(zp);
		zp->zp_ctime[0] = q->zp.mtime;
		zp->zp_ctime[1] = 0;
		dmu_tx_commit(tx);
	}
	dmu_buf_rele(db, &tag);
	return error;
}

static int
change_file(objset_t *os, struct zvol_query *q, uint64_t id)
{
	int write = q->op == ZQ_WRITE;
	uint64_t n = q->op == ZQ_OPEN ? 0 : q->size;
	if (write && n > sizeof (q->packed))
		return EINVAL;
	if (n > MAXOFFSET_T || (write && q->cookie > MAXOFFSET_T - n))
		return EFBIG;
	dmu_buf_t *db;
	int error = hold_node(os, id, DMU_OT_PLAIN_FILE_CONTENTS, &db);
	if (error)
		return error;
	znode_phys_t *zp = db->db_data;
	uint64_t old = zp->zp_size;
	if ((write && n == 0) || (!write && n == old))
		goto out;
	dmu_tx_t *tx = dmu_tx_create(os);
	dmu_tx_hold_bonus(tx, id);
	if (write)
		dmu_tx_hold_write(tx, id, q->cookie, n);
	else if (n < old)
		dmu_tx_hold_free(tx, id, n, DMU_OBJECT_END);
	error = dmu_tx_assign(tx, TXG_WAIT);
	if (error) {
		dmu_tx_abort(tx);
		goto out;
	}
	if (write)
		dmu_write(os, id, q->cookie, n, q->packed, tx);
	else if (n < old)
		error = dmu_free_range(os, id, n, DMU_OBJECT_END, tx);
	if (!error) {
		dmu_buf_will_dirty(db, tx);
		zp = db->db_data;
		zp->zp_size = write ? MAX(old, q->cookie + n) : n;
		stamp(zp, q->zp.mtime);
	}
	dmu_tx_commit(tx);
out:
	dmu_buf_rele(db, &tag);
	return error;
}

int
zpl_write(struct zvol_query *q)
{
	int edit = q->op == ZQ_LINK || q->op == ZQ_RENAME || q->op == ZQ_UNLINK || q->op == ZQ_RMDIR;
	if (!edit && q->op != ZQ_CHMOD && q->op != ZQ_MKDIR && q->op != ZQ_OPEN && q->op != ZQ_WRITE && q->op != ZQ_TRUNCATE)
		return EINVAL;
	char dataset[sizeof (q->name)];
	const char *path;
	if (zpl_target(q, dataset, &path) || !*path)
		return EINVAL;
	const char *target = NULL;
	if (q->op == ZQ_RENAME || q->op == ZQ_LINK) {
		size_t len = strlen(dataset) + 1;
		if (!q->size || q->size >= sizeof (q->name) || q->packed[q->size] ||
		    q->size <= len || strncmp(q->packed, q->name, len) || q->packed[len] != '/')
			return EXDEV;
		target = q->packed + len;
	}
	if (zpl_control(path) || (target && zpl_control(target)))
		return EROFS;
	objset_t *os;
	int error = dmu_objset_own(dataset, DMU_OST_ZFS, B_FALSE, B_TRUE, &tag, &os);
	if (error)
		return error;
	/* A received ZPL v5 filesystem can contain legacy znodes alongside
	 * SA objects. Never apply any legacy mutation to either kind. */
	uint64_t version;
	error = zap_lookup(os, MASTER_NODE_OBJ, ZPL_VERSION_STR, 8, 1, &version);
	if (error || version != ZPL_VERSION_2) {
		dmu_objset_disown(os, B_TRUE, &tag);
		return error ? error : EROFS;
	}
	struct zvol_stat old = {0};
	error = resolve_path(os, path, &old);
	if (q->op == ZQ_LINK) {
		if (!error)
			error = hard_link(os, &old, target, q->zp.mtime);
	} else if (edit) {
		if (!error)
			error = change_name(os, path, &old, target, q->op == ZQ_RMDIR, q->zp.mtime);
	} else if (q->op == ZQ_MKDIR)
		error = error == ENOENT ? create_node(os, path, q->size, q->zp.mtime, 1) :
		    error ? error : EEXIST;
	else if (q->op == ZQ_OPEN && error == ENOENT && (q->cookie & O_CREAT)) {
		error = create_node(os, path, q->size, q->zp.mtime, 0);
	} else if (!error) {
		if (!S_ISREG(old.mode))
			error = EISDIR;
		else if (q->op != ZQ_OPEN && q->object != old.ino)
			error = ESTALE;
		else if (q->op == ZQ_CHMOD)
			error = change_mode(os, q, old.ino);
		else if (q->op == ZQ_OPEN && (q->cookie & O_CREAT) && (q->cookie & O_EXCL))
			error = EEXIST;
		else if (q->op != ZQ_OPEN || (q->cookie & O_TRUNC))
			error = change_file(os, q, old.ino);
	}
	if (!error && !edit)
		error = resolve_path(os, path, &q->zp);
	/* A worker can be closed without a final export. Never acknowledge a
	 * successful mutation before the transaction group reaches the disk. */
	if (!error)
		txg_wait_synced(dmu_objset_pool(os), 0);
	dmu_objset_disown(os, B_TRUE, &tag);
	return error;
}
