/* As in zvol_get_stats: use the volume ZAP and object metadata.
 * Keep the native dataset property numbers from sys/fs/zfs.h. */
static int
volume_props(objset_t *os, nvlist_t *props)
{
	enum { PROP_VOLSIZE = 10, PROP_VOLBLOCKSIZE = 11 };
	dmu_object_info_t info;
	u64 size;
	int error = zap_lookup(os, PROPS, "size", 8, 1, &size);
	if (error)
		return error;
	error = dmu_object_info(os, DATA, &info);
	if (error)
		return error;
	dsl_prop_nvlist_add_uint64(props, PROP_VOLSIZE, size);
	dsl_prop_nvlist_add_uint64(props, PROP_VOLBLOCKSIZE, info.data_block_size);
	return 0;
}

/* Hold the parent while advancing the native ZAP cursor. This reader
 * is immutable until shutdown, so it can drop the hold before looking
 * up the returned child or snapshot under its own configuration lock. */
static int
next_dataset(struct zvol_query *q)
{
	objset_t *parent;
	int error = dmu_objset_hold(q->name, volume, &parent);
	if (error)
		return error == ENOENT ? ESRCH : error;
	int snap = q->op == ZQ_SNAPSHOT;
	u64 id = 0, cursor = q->cookie;
	char leaf[256];
	do {
		error = snap ? dmu_snapshot_list_next(parent, sizeof (leaf),
		    leaf, &id, &cursor, 0) : dmu_dir_list_next(parent,
		    sizeof (leaf), leaf, 0, &cursor);
	} while (!error && (strchr(leaf, '$') || strchr(leaf, '%')));
	dmu_objset_rele(parent, volume);
	if (error)
		return error == ENOENT ? ESRCH : error;
	if (strlcat(q->name, snap ? "@" : "/", sizeof (q->name)) >= sizeof (q->name) ||
	    strlcat(q->name, leaf, sizeof (q->name)) >= sizeof (q->name))
		return ESRCH;
	q->object = id;
	q->cookie = cursor;
	return 0;
}

static int
query_dataset(struct zvol_query *q, nvlist_t **out)
{
	/* Older volume-only pools have a DMU_OST_NONE root. */
	if ((strncmp(q->name, POOL "/", sizeof (POOL)) &&
	    strncmp(q->name, POOL "@", sizeof (POOL)) && strcmp(q->name, POOL)) ||
	    strchr(q->name, '$') || strchr(q->name, '%'))
		return ENOENT;
	if (q->op != ZQ_OBJSET && q->op != ZQ_ZPLPROPS) {
		int error = next_dataset(q);
		if (error || (q->op == ZQ_SNAPSHOT && q->simple))
			return error;
	}
	objset_t *os;
	int error = dmu_objset_hold(q->name, volume, &os);
	if (error)
		return error;
	dmu_objset_stats_t stat = {0};
	_Static_assert(sizeof (q->stats) == sizeof (stat), "unexpected dmu stats ABI");
	dmu_objset_fast_stat(os, &stat);
	__builtin_memcpy(q->stats, &stat, sizeof (stat));
	if (q->op == ZQ_ZPLPROPS) {
		extern int zpl_properties(objset_t *, nvlist_t **);
		error = stat.type == OST_ZFS && q->props && !stat.inconsistent ?
		    zpl_properties(os, out) : ENOENT;
	} else if (stat.type != OST_ZVOL && stat.type != OST_ZFS) {
		error = ENOENT;
	} else if (q->props && !(error = dsl_prop_get_all(os, out))) {
		dmu_objset_stats(os, *out);
		if (!stat.inconsistent && stat.type == OST_ZVOL)
			error = volume_props(os, *out);
	}
	dmu_objset_rele(os, volume);
	return error;
}

/* One isolated guest libzpool session. Return the native payloads of
 * zfs_ioc_pool_configs, zfs_ioc_pool_stats and zfs_ioc_pool_get_props. */
static int
query_pool(struct zvol_query *q, nvlist_t **out)
{
	if (q->op == ZQ_CONFIGS) {
		u64 generation = q->cookie;
		*out = spa_all_configs(&generation);
		q->cookie = generation;
		return *out ? 0 : EEXIST;
	}
	if (q->op == ZQ_ZPLPROPS || q->op == ZQ_OBJSET || q->op == ZQ_CHILD || q->op == ZQ_SNAPSHOT)
		return query_dataset(q, out);
	if (strcmp(q->name, POOL))
		return ENOENT;
	if (q->op == ZQ_STATS) {
		int error = spa_get_stats(q->name, out, 0, 0);
		q->cookie = error;
		return *out ? 0 : error;
	}
	if (q->op == ZQ_PROPS) {
		void *spa;
		int error = spa_open(q->name, &spa, volume);
		if (error)
			return error;
		error = spa_prop_get(spa, out);
		spa_close(spa, volume);
		return error;
	}
	return EINVAL;
}

static void
pack_reply(struct zvol_query *q, nvlist_t *out)
{
	q->size = 0;
	if (q->error && out) {
		nvlist_free(out);
		out = 0;
	}
	if (out) {
		char *data = q->packed;
		u64 size = sizeof (q->packed);
		/* ENOMEM from the fixed relay is not a signal for the
		 * caller to grow its own buffer and keep retrying. */
		q->error = nvlist_size(out, &size, 0) || size > sizeof (q->packed) ||
		    nvlist_pack(out, &data, &size, 0, 0) ? EIO : 0;
		nvlist_free(out);
		if (!q->error)
			q->size = size;
	}
}

static void
read_request(struct zvol_query *q)
{
	if (q->op == ZQ_STAT || q->op == ZQ_READ || q->op == ZQ_READDIR || q->op == ZQ_READLINK) {
		extern int zpl_query(struct zvol_query *);
		q->error = zpl_query(q);
		return;
	}
	nvlist_t *out = 0;
	q->error = query_pool(q, &out);
	pack_reply(q, out);
}

static _Noreturn void
inspect(void)
{
	static struct zvol_query q;
	int fd = open(DEV, 0);
	/* The exchange is available only on the separate helper instance. */
	if (fd < 0 || ioctl(fd, ZVOL_EXCHANGE, &q))
		fail("No inspector channel.\n");
	if (q.op == ZQ_CREATE) {
		q.error = create_request(fd, &q);
		ioctl(fd, ZVOL_EXCHANGE, &q);
		close(fd);
		_exit(0);
	}
	int writable = !!(q.op & ZQ_RW);
	kernel_init(writable ? 3 : 1);
	import_pool(fd, !writable);
	do {
		q.op &= ~ZQ_RW;
		if (q.op == ZQ_APPEND_SA || q.op == ZQ_PATCH_SA) {
			extern int edit_sa(struct zvol_query *);
			q.error = writable ? edit_sa(&q) : ENOTSUP;
			continue;
		}
		if (q.op == ZQ_DROP_HOLDER) {
			extern int drop_empty_holder(const char *);
			q.error = ENOTSUP;
			if (!writable)
				continue;
			if (q.size) {
				nvlist_t *input;
				if (q.size > sizeof (q.packed) || nvlist_unpack(q.packed, q.size, &input, 0)) {
					q.error = EINVAL;
					continue;
				}
				int options = count_pairs(input);
				nvlist_free(input);
				if (options)
					continue;
			}
			q.error = drop_empty_holder(q.name);
			continue;
		}
		if (q.op == ZQ_DATASET_RENAME) {
			q.error = writable ? rename_dataset(&q) : ENOTSUP;
			continue;
		}
		if (q.op == ZQ_SNAP_CREATE) {
			q.error = writable ? create_snapshots(&q) : ENOTSUP;
			continue;
		}
		if (q.op == ZQ_DATASET_CREATE || q.op == ZQ_CLONE) {
			q.error = writable ? create_dataset(&q) : ENOTSUP;
			continue;
		}
		if (q.op == ZQ_LINK || q.op == ZQ_UNLINK || q.op == ZQ_RMDIR || q.op == ZQ_RENAME ||
		    q.op == ZQ_CHMOD || q.op == ZQ_MKDIR || q.op == ZQ_OPEN || q.op == ZQ_WRITE || q.op == ZQ_TRUNCATE) {
			extern int zpl_write(struct zvol_query *);
			q.error = writable ? zpl_write(&q) : ENOTSUP;
			continue;
		}
		if (q.op == ZQ_RECEIVE) {
			nvlist_t *out = 0;
			q.error = writable ? receive_request(&q, fd) : ENOTSUP;
			if (!q.error)
				q.error = nvlist_alloc(&out, 1, 0);
			pack_reply(&q, out);
		} else {
			read_request(&q);
		}
	} while (!ioctl(fd, ZVOL_EXCHANGE, &q));
	close(fd);
	if (writable)
		CHECK(spa_export(POOL, 0, 0, 0));
	kernel_fini();
	_exit(0);
}
