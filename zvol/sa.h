/* Read system attributes through the guest library's registered table,
 * as in illumos zfs_sa_setup. Each object can use a different SA layout. */
static int
open_sa(objset_t *os, uint64_t id, sa_attr_type_t **table, sa_handle_t **hdl)
{
	extern void *dlsym(void *, const char *);
	static sa_attr_reg_t *registration;
	if (!registration)
		registration = dlsym((void *)-1, "zfs_attr_table");
	if (!registration)
		return ENOTSUP;
	uint64_t attrs;
	int error = zap_lookup(os, MASTER_NODE_OBJ, ZFS_SA_ATTRS, 8, 1, &attrs);
	if (error)
		return error;
	if ((error = sa_setup(os, attrs, registration, ZPL_END, table)))
		return error;
	return sa_handle_get(os, id, NULL, SA_HDL_PRIVATE, hdl);
}

static int
readlink_sa(objset_t *os, struct zvol_query *q)
{
	if (!S_ISLNK(q->zp.mode))
		return EINVAL;
	sa_attr_type_t *table;
	sa_handle_t *hdl;
	int error = open_sa(os, q->zp.ino, &table, &hdl);
	if (error)
		return error;
	int n;
	error = sa_size(hdl, table[ZPL_SYMLINK], &n);
	if (!error && (n <= 0 || n > sizeof (q->packed) || n != q->zp.size))
		error = EIO;
	if (!error) {
		error = sa_lookup(hdl, table[ZPL_SYMLINK], q->packed, n);
		q->size = n;
	}
	sa_handle_destroy(hdl);
	return error;
}

static int
stat_sa(objset_t *os, uint64_t id, dmu_object_type_t type, struct zvol_stat *st)
{
	sa_attr_type_t *table;
	sa_handle_t *hdl;
	int error = open_sa(os, id, &table, &hdl);
	if (error)
		return error;
	uint64_t atime[2], mtime[2], ctime[2];
	*st = (struct zvol_stat){.ino = id};
	struct {
		unsigned attr;
		void *dst;
		uint32_t length;
	} fields[] = {
		{ZPL_MODE, &st->mode, 8}, {ZPL_PARENT, &st->parent, 8},
		{ZPL_SIZE, &st->size, 8}, {ZPL_LINKS, &st->links, 8},
		{ZPL_UID, &st->uid, 8}, {ZPL_GID, &st->gid, 8},
		{ZPL_ATIME, atime, sizeof (atime)}, {ZPL_MTIME, mtime, sizeof (mtime)},
		{ZPL_CTIME, ctime, sizeof (ctime)}
	};
	for (unsigned i = 0; !error && i < ARRAY_SIZE(fields); i++)
		error = sa_lookup(hdl, table[fields[i].attr], fields[i].dst, fields[i].length);
	if (!error) {
		st->atime = atime[0];
		st->mtime = mtime[0];
		st->ctime = ctime[0];
		if (type == DMU_OT_DIRECTORY_CONTENTS ? !S_ISDIR(st->mode) : S_ISDIR(st->mode))
			error = ENOTSUP;
	}
	sa_handle_destroy(hdl);
	return error;
}
