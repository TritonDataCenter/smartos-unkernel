/* Accept the stock lzc_snapshot format. Validate the entire set before
 * submitting a single atomic, possibly recursive, illumos snapshot task. */
static int
snapshot_set(nvlist_t *args, nvlist_t **snaps)
{
	nvlist_t *props;
	if (nvlist_lookup_nvlist(args, "snaps", snaps) || !count_pairs(*snaps))
		return EINVAL;
	if (count_pairs(args) != 1 && (count_pairs(args) != 2 ||
	    nvlist_lookup_nvlist(args, "props", &props) || count_pairs(props)))
		return ENOTSUP;
	for (nvpair_t *p = 0; (p = nvlist_next_nvpair(*snaps, p)); ) {
		const char *name = nvpair_name(p);
		if (nvlist_lookup_boolean(*snaps, name) || snapshot_name(name))
			return EINVAL;
		const char *at = strchr(name, '@');
		for (nvpair_t *other = p; (other = nvlist_next_nvpair(*snaps, other)); )
			if (!strncmp(name, nvpair_name(other), at - name + 1))
				return EXDEV; /* multiple names on one dataset */
	}
	return 0;
}

static int
create_snapshots(struct zvol_query *q)
{
	nvlist_t *args, *snaps, *errors = 0;
	if (nvlist_unpack(q->packed, q->size, &args, 0))
		return EINVAL;
	int error = snapshot_set(args, &snaps);
	if (!error)
		error = nvlist_alloc(&errors, 1, 0);
	if (!error)
		error = dsl_dataset_snapshot(snaps, 0, errors);
	if (error && errors && count_pairs(errors)) {
		char *data = q->packed;
		u64 size;
		if (!nvlist_size(errors, &size, 0) && size <= sizeof (q->packed) &&
		    !nvlist_pack(errors, &data, &size, 0, 0))
			q->cookie = size;
	}
	nvlist_free(errors);
	nvlist_free(args);
	return error;
}
