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

/* lzc_create passes an int32 type and an optional property nvlist.
 * Support one level of filesystems. Reject unsupported options before
 * creating a dataset so there is no partial property application. */
static int
dataset_options(nvlist_t *input, int *nomount, u64 *quota)
{
	int type;
	nvlist_t *props;
	if (nvlist_lookup_int32(input, "type", &type) || type != OST_ZFS)
		return ENOTSUP;
	if (count_pairs(input) == 1)
		return 0;
	if (count_pairs(input) != 2 || nvlist_lookup_nvlist(input, "props", &props))
		return ENOTSUP;
	for (nvpair_t *p = 0; (p = nvlist_next_nvpair(props, p)); ) {
		char *name = nvpair_name(p), *mount;
		u64 value;
		if (!strcmp(name, "quota")) {
			if (nvlist_lookup_uint64(props, name, quota))
				return EINVAL;
		} else if (!strcmp(name, "mountpoint") && !*nomount &&
		    !nvlist_lookup_string(props, name, &mount) && !strcmp(mount, "none")) {
			*nomount = ZPL_NEVER;
		} else if (!strcmp(name, "canmount") && !*nomount &&
		    !nvlist_lookup_uint64(props, name, &value) && value == 2) {
			*nomount = ZPL_MANUAL;
		} else {
			return ENOTSUP;
		}
	}
	return 0;
}

static int
child_name(const char *name)
{
	return !strncmp(name, POOL "/", sizeof (POOL)) &&
	    !zfs_component_namecheck(name + sizeof (POOL), 0, 0) &&
	    strcmp(name, "zones/.") && strcmp(name, "zones/..") &&
	    strcmp(name, "zones/.zfs") && !strchr(name, '%');
}

static int
snapshot_name(const char *name)
{
	const char *at = strchr(name, '@');
	if (!at || strlen(name) >= 256 ||
	    zfs_component_namecheck(at + 1, 0, 0))
		return EINVAL;
	if (strncmp(name, POOL "@", sizeof (POOL))) {
		if (strncmp(name, POOL "/", sizeof (POOL)))
			return EINVAL;
		char child[256];
		u64 n = at - name - sizeof (POOL);
		__builtin_memcpy(child, name + sizeof (POOL), n);
		child[n] = 0;
		if (zfs_component_namecheck(child, 0, 0) || !strcmp(child, ".") ||
		    !strcmp(child, ".."))
			return EINVAL;
	}
	return 0;
}

/* Validate a clone's origin while holding its actual object set. Volumes
 * and unsupported filesystem formats must never become writable mounts. */
static int
clone_dataset(const char *target, nvlist_t *input)
{
	extern int resolve_path(objset_t *, const char *, struct zvol_stat *);
	extern int zpl_check_mountpoint(const char *);
	nvlist_t *props;
	char *origin;
	if (nvlist_lookup_string(input, "origin", &origin) || snapshot_name(origin))
		return EINVAL;
	if (count_pairs(input) != 1 && (count_pairs(input) != 2 ||
	    nvlist_lookup_nvlist(input, "props", &props) || count_pairs(props)))
		return ENOTSUP;
	objset_t *os;
	struct zvol_stat root;
	int error = dmu_objset_hold(origin, &root, &os);
	if (error)
		return error;
	error = resolve_path(os, "", &root);
	dmu_objset_rele(os, &root);
	if (!error)
		error = zpl_check_mountpoint(target + sizeof (POOL) - 1);
	return error ? error : dmu_objset_clone(target, origin);
}

static int
create_dataset(struct zvol_query *q)
{
	extern create_cb init_directories;
	extern int zpl_check_mountpoint(const char *);
	nvlist_t *input;
	int nomount = 0;
	if (!child_name(q->name))
		return EINVAL;
	if (nvlist_unpack(q->packed, q->size, &input, 0))
		return EINVAL;
	if (q->op == ZQ_CLONE) {
		int error = clone_dataset(q->name, input);
		nvlist_free(input);
		return error;
	}
	u64 quota = 0;
	int error = dataset_options(input, &nomount, &quota);
	nvlist_free(input);
	if (!error && !nomount)
		error = zpl_check_mountpoint(q->name + sizeof (POOL) - 1);
	if (error)
		return error;
	error = dmu_objset_create(q->name, OST_ZFS, 0, 0, init_directories, &nomount);
	if (!error && quota) {
		error = set_local_quota(q->name, quota);
		if (error && dsl_destroy_head(q->name))
			return EIO;
	}
	return error;
}
