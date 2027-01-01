/* A single-block edit to an existing SA file. Include from read.c so
 * validation and mutation share the same path and SA layout lookups. */
#include <sys/dmu_tx.h>

/* The caller holds the pool config lock through dmu_objset_hold().
 * libzpool has no ZPL quota callback. Do not modify an accounted dataset. */
static int
writable_clone(objset_t *os)
{
	dmu_objset_stats_t stats = {0};
	dmu_objset_fast_stat(os, &stats);
	uint64_t ro;
	return stats.dds_type == DMU_OST_ZFS && !stats.dds_inconsistent &&
	    !stats.dds_is_snapshot && stats.dds_origin[0] &&
	    !dmu_objset_userspace_present(os) &&
	    !dsl_prop_get_int_ds(dmu_objset_ds(os), "readonly", &ro) && !ro;
}

/* Hold the existing data before assigning the transaction. Change only
 * fixed-size SA fields already read by stat_sa and the flags below.
 * The data and SA updates commit together, without rewriting the ACL. */
static int
edit_block(objset_t *os, sa_handle_t *hdl, sa_attr_type_t *table,
    struct zvol_query *q)
{
	uint64_t flags;
	int error = sa_lookup(hdl, table[ZPL_FLAGS], &flags, sizeof (flags));
	if (error)
		return error;
	if (!(flags & ZFS_ACL_TRIVIAL) ||
	    (flags & ~(ZFS_ACL_TRIVIAL | ZFS_ARCHIVE | ZFS_AV_MODIFIED)))
		return ENOTSUP;
	if (!q->size)
		return 0; /* open(2) preflight */
	dmu_buf_t *db;
	if ((error = dmu_buf_hold(os, q->object, 0, q, &db, 0)))
		return error;
	if (db->db_offset || db->db_size < q->cookie + q->size) {
		dmu_buf_rele(db, q);
		return EFBIG;
	}
	dmu_tx_t *tx = dmu_tx_create(os);
	dmu_tx_hold_sa(tx, hdl, B_FALSE);
	dmu_tx_hold_write(tx, q->object, q->cookie, q->size);
	error = dmu_tx_assign(tx, TXG_WAIT);
	if (error) {
		dmu_tx_abort(tx);
	} else {
		uint64_t now[2] = { q->zp.mtime, 0 }, size = q->cookie + q->size;
		sa_bulk_attr_t attrs[4];
		int count = 0;
		flags |= ZFS_ARCHIVE | ZFS_AV_MODIFIED;
		SA_ADD_BULK_ATTR(attrs, count, table[ZPL_MTIME], NULL, now, sizeof (now));
		SA_ADD_BULK_ATTR(attrs, count, table[ZPL_CTIME], NULL, now, sizeof (now));
		SA_ADD_BULK_ATTR(attrs, count, table[ZPL_FLAGS], NULL, &flags, sizeof (flags));
		if (q->op == ZQ_APPEND_SA) {
			SA_ADD_BULK_ATTR(attrs, count, table[ZPL_SIZE], NULL, &size, sizeof (size));
		}
		error = sa_bulk_update(hdl, attrs, count, tx);
		if (!error) {
			dmu_buf_will_dirty(db, tx);
			bcopy(q->packed, (char *)db->db_data + q->cookie, q->size);
		}
		dmu_tx_commit(tx);
	}
	dmu_buf_rele(db, q);
	return error;
}

static int
edit_file(objset_t *os, const char *path, struct zvol_query *q)
{
	uint64_t version;
	if (zap_lookup(os, MASTER_NODE_OBJ, ZPL_VERSION_STR, 8, 1, &version) ||
	    version != ZPL_VERSION_SA)
		return EROFS;
	struct zvol_stat st;
	int error = resolve_path(os, path, &st);
	if (error)
		return error;
	if (st.ino != q->object ||
	    ((q->op == ZQ_APPEND_SA || !q->size) && st.size != q->cookie))
		return ESTALE;
	if (st.mode != (S_IFREG | 0644) || st.uid || st.links != 1 || !st.size)
		return ENOTSUP;
	dmu_object_info_t info;
	if ((error = dmu_object_info(os, st.ino, &info)))
		return error;
	if (info.doi_type != DMU_OT_PLAIN_FILE_CONTENTS ||
	    info.doi_bonus_type != DMU_OT_SA || info.doi_fill_count != 1)
		return ENOTSUP;
	/* A positional edit never extends a file. Check the entire range
	 * before assigning a transaction, including offsets past EOF. */
	uint64_t limit = q->op == ZQ_APPEND_SA ? info.doi_data_block_size : st.size;
	if (st.size > info.doi_data_block_size || q->cookie > limit ||
	    (q->op == ZQ_APPEND_SA && q->cookie == limit) ||
	    q->size > limit - q->cookie || q->size > sizeof (q->packed))
		return EFBIG;
	sa_attr_type_t *table;
	sa_handle_t *hdl;
	if ((error = open_sa(os, st.ino, &table, &hdl)))
		return error;
	error = edit_block(os, hdl, table, q);
	sa_handle_destroy(hdl);
	return error;
}

int
edit_sa(struct zvol_query *q)
{
	char dataset[sizeof (q->name)], owner[16];
	const char *path;
	if (!q->props || zpl_target(q, dataset, &path) || !*path ||
	    zpl_control(path) || staged_image(dataset) ||
	    dsl_prop_get("zones", ZPL_OWNER, 1, sizeof (owner), owner, NULL) ||
	    strcmp(owner, "1"))
		return EROFS;
	objset_t *os;
	int error = dmu_objset_hold(dataset, q, &os);
	if (error)
		return error;
	int allowed = writable_clone(os);
	dmu_objset_rele(os, q);
	if (!allowed)
		return EROFS;
	/* The isolated helper serializes dataset operations. There is no
	 * other writer between the property check and exclusive ownership. */
	error = dmu_objset_own(dataset, DMU_OST_ZFS, B_FALSE, B_TRUE, q, &os);
	if (error)
		return error;
	error = edit_file(os, path, q);
	if (!error && q->size)
		txg_wait_synced(dmu_objset_pool(os), 0);
	dmu_objset_disown(os, B_TRUE, q);
	return error;
}
