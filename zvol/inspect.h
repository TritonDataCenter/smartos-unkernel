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
	/* libzpool creates the root directory but the _KERNEL-only ZPL
	 * initializer never runs. Do not send DMU_OST_NONE to libzfs. */
	if ((strncmp(q->name, POOL "/", sizeof (POOL)) &&
	    !(q->op == ZQ_CHILD && !strcmp(q->name, POOL))) ||
	    strchr(q->name, '$') || strchr(q->name, '%'))
		return ENOENT;
	if (q->op != ZQ_OBJSET) {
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
	if (stat.type != OST_ZVOL) {
		error = ENOENT;
	} else if (q->props && !(error = dsl_prop_get_all(os, out))) {
		dmu_objset_stats(os, *out);
		if (!stat.inconsistent)
			error = volume_props(os, *out);
	}
	dmu_objset_rele(os, volume);
	return error;
}

/* One read-only guest libzpool session. Return the native payloads of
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
	if (q->op == ZQ_OBJSET || q->op == ZQ_CHILD || q->op == ZQ_SNAPSHOT)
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

static _Noreturn void
inspect(void)
{
	static struct zvol_query q;
	int fd = open(DEV, 0);
	/* The exchange is available only on the separate read-only instance. */
	if (fd < 0 || ioctl(fd, ZVOL_EXCHANGE, &q))
		fail("No read-only inspector channel.\n");
	kernel_init(1); /* FREAD */
	import_pool(fd, 1);
	do {
		nvlist_t *out = 0;
		q.size = 0;
		q.error = query_pool(&q, &out);
		if (q.error && out) {
			nvlist_free(out);
			out = 0;
		}
		if (out) {
			char *data = q.packed;
			u64 size = sizeof (q.packed);
			/* ENOMEM from the fixed relay is not a signal for the
			 * caller to grow its own buffer and keep retrying. */
			q.error = nvlist_pack(out, &data, &size, 0, 0) ? EIO : 0;
			nvlist_free(out);
			if (!q.error)
				q.size = size;
		}
	} while (!ioctl(fd, ZVOL_EXCHANGE, &q));
	close(fd);
	/* As in zdb, spa_fini evicts the readonly pool. Export needs FWRITE. */
	kernel_fini();
	_exit(0);
}
