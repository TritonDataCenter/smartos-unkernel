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
		if (out) {
			char *data = q.packed;
			u64 size = sizeof (q.packed);
			q.error = nvlist_pack(out, &data, &size, 0, 0);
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
