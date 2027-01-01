/* Validate the real zpool ioctl's vdev tree and properties before opening
 * the dedicated, unallocated disk for any writes. libzpool's file backend
 * addresses exactly the same bytes that stock zpool calls a disk. */
static unsigned
count_pairs(nvlist_t *nvl)
{
	unsigned count = 0;
	for (nvpair_t *p = 0; (p = nvlist_next_nvpair(nvl, p)); )
		count++;
	return count;
}

static int
create_request(int fd, struct zvol_query *q)
{
	if (ioctl(fd, ZVOL_BLANK, 0))
		return EEXIST;
	nvlist_t *tree, **children, *props = 0;
	char *type, *path;
	unsigned count;
	u64 log, whole;
	if (nvlist_unpack(q->packed, q->size, &tree, 0) ||
	    count_pairs(tree) != 2 ||
	    nvlist_lookup_string(tree, "type", &type) || strcmp(type, "root") ||
	    nvlist_lookup_nvlist_array(tree, "children", &children, &count) || count != 1 ||
	    count_pairs(children[0]) != 4 ||
	    nvlist_lookup_string(children[0], "type", &type) || strcmp(type, "disk") ||
	    nvlist_lookup_string(children[0], "path", &path) || strcmp(path, DEV) ||
	    nvlist_lookup_uint64(children[0], "is_log", &log) || log ||
	    nvlist_lookup_uint64(children[0], "whole_disk", &whole) || whole)
		return ENOTSUP;

	int nomount = 0;
	if (q->cookie) {
		if (nvlist_unpack(q->packed + q->size, q->cookie, &props, 0))
			return EINVAL;
		for (nvpair_t *p = 0; (p = nvlist_next_nvpair(props, p)); ) {
			char *name = nvpair_name(p);
			if (!strcmp(name, "root-props-nvl")) {
				nvlist_t *fs;
				char *mount;
				if (nvlist_lookup_nvlist(props, name, &fs) || count_pairs(fs) != 1 ||
				    nvlist_lookup_string(fs, "mountpoint", &mount) || strcmp(mount, "none"))
					return ENOTSUP;
				nomount = 1;
			} else {
				u64 value;
				if (strncmp(name, "feature@", 8) || nvlist_lookup_uint64(props, name, &value) || value)
					return ENOTSUP;
			}
		}
		if (nomount && nvlist_remove_all(props, "root-props-nvl"))
			return EINVAL;
	}
	kernel_init(3);
	q->zp.nomount = nomount;
	int error = create_pool(fd, props, nomount);
	if (!error)
		error = spa_export(POOL, 0, 0, 0);
	kernel_fini();
	return error;
}
