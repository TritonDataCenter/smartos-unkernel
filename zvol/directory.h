/* Serialized ZPL v2 namespace operations. Check both endpoints and hold
 * all metadata before assigning the transaction. The worker refuses open
 * victims so unlink does not require a deferred-reclamation queue. */
static int
parent_of(objset_t *os, const char *path, uint64_t *id, const char **leaf)
{
	char dir[256];
	const char *slash = path;
	for (const char *p = path; *p; p++)
		if (*p == '/')
			slash = p;
	if (*slash != '/' || slash - path >= sizeof (dir))
		return EINVAL;
	*leaf = slash + 1;
	if (!**leaf || !strcmp(*leaf, ".") || !strcmp(*leaf, "..") ||
	    !strcmp(*leaf, ".zfs"))
		return EINVAL;
	bcopy(path, dir, slash - path);
	dir[slash - path] = 0;
	struct zvol_stat st;
	int error = resolve_path(os, dir, &st);
	if (error || !S_ISDIR(st.mode))
		return error ? error : ENOTDIR;
	*id = st.ino;
	return 0;
}

static int
removable(objset_t *os, const struct zvol_stat *st, int dir)
{
	if (!dir)
		return S_ISDIR(st->mode) ? EISDIR : st->links != 1 ? ENOTSUP : 0;
	if (!S_ISDIR(st->mode))
		return ENOTDIR;
	uint64_t count;
	int error = zap_count(os, st->ino, &count);
	if (error)
		return error;
	return count || st->size != 2 || st->links != 2 ? ENOTEMPTY : 0;
}

static void
adjust_parent(dmu_buf_t *db, int change, int dir, uint64_t now, dmu_tx_t *tx)
{
	dmu_buf_will_dirty(db, tx);
	znode_phys_t *zp = db->db_data;
	zp->zp_size += change;
	if (dir)
		zp->zp_links += change;
	stamp(zp, now);
}

/* A successful rename replaces the target in the same txg. Restore both
 * names before committing if an unexpected DMU failure interrupts it. */
static int
change_name(objset_t *os, const char *path, const struct zvol_stat *st,
    const char *target, int remove_dir, uint64_t now)
{
	uint64_t src, dst = 0, victim = 0;
	const char *name, *to = NULL;
	int error = parent_of(os, path, &src, &name);
	if (error || src != st->parent)
		return error ? error : EIO;
	int dir = S_ISDIR(st->mode);
	if (target) {
		if (!strcmp(path, target))
			return 0;
		if (dir && !strncmp(target, path, strlen(path)) && target[strlen(path)] == '/')
			return EINVAL;
		if ((error = parent_of(os, target, &dst, &to)))
			return error;
		struct zvol_stat old;
		error = resolve_path(os, target, &old);
		if (!error) {
			if (old.ino == st->ino)
				return 0;
			if ((error = removable(os, &old, dir)))
				return error;
			victim = old.ino;
		} else if (error != ENOENT) {
			return error;
		}
	} else {
		if ((error = removable(os, st, remove_dir)))
			return error;
		victim = st->ino;
	}
	dmu_buf_t *from = NULL, *dest = NULL, *moved = NULL;
	dmu_object_type_t type = dir ? DMU_OT_DIRECTORY_CONTENTS : DMU_OT_PLAIN_FILE_CONTENTS;
	if ((error = hold_node(os, src, DMU_OT_DIRECTORY_CONTENTS, &from)))
		return error;
	if (target && ((error = hold_node(os, dst, DMU_OT_DIRECTORY_CONTENTS, &dest)) ||
	    (error = hold_node(os, st->ino, type, &moved))))
		goto out;
	dmu_tx_t *tx = dmu_tx_create(os);
	dmu_tx_hold_bonus(tx, src);
	dmu_tx_hold_zap(tx, src, B_FALSE, name);
	if (target) {
		dmu_tx_hold_bonus(tx, dst);
		dmu_tx_hold_bonus(tx, st->ino);
		dmu_tx_hold_zap(tx, dst, B_TRUE, to);
	}
	if (victim)
		dmu_tx_hold_free(tx, victim, 0, DMU_OBJECT_END);
	if ((error = dmu_tx_assign(tx, TXG_WAIT))) {
		dmu_tx_abort(tx);
		goto out;
	}
	uint64_t tagbits = (uint64_t)IFTODT(st->mode) << 60;
	uint64_t value = st->ino | tagbits;
	if (target)
		error = zap_update(os, dst, to, 8, 1, &value, tx);
	if (!error) {
		error = zap_remove(os, src, name, tx);
		if (!error && victim) {
			error = dmu_object_free(os, victim, tx);
			if (error)
				(void) zap_add(os, src, name, 8, 1, &value, tx);
		}
		if (error && target) {
			uint64_t old = victim | tagbits;
			if (victim)
				(void) zap_update(os, dst, to, 8, 1, &old, tx);
			else
				(void) zap_remove(os, dst, to, tx);
		}
	}
	if (!error) {
		adjust_parent(from, -1, dir, now, tx);
		if (target) {
			adjust_parent(dest, !victim, dir, now, tx);
			dmu_buf_will_dirty(moved, tx);
			znode_phys_t *zp = moved->db_data;
			zp->zp_parent = dst;
			zp->zp_ctime[0] = now;
			zp->zp_ctime[1] = 0;
		}
	}
	dmu_tx_commit(tx);
out:
	if (moved)
		dmu_buf_rele(moved, &tag);
	if (dest)
		dmu_buf_rele(dest, &tag);
	dmu_buf_rele(from, &tag);
	return error;
}
