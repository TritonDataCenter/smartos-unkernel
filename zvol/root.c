/* libzpool omits the kernel's zfs_create_fs hook. Initialize the pool's
 * empty root in a syncing transaction using the legacy, fixed-size ZPL. */
#include <sys/types.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/dsl_dataset.h>
#include <sys/dsl_dir.h>
#include <sys/dsl_synctask.h>
#include <sys/dsl_prop.h>
#include <sys/dmu_objset.h>
#include <sys/dmu_tx.h>
#include <sys/stat.h>
#include <sys/zap.h>
#include <sys/zfs_znode.h>
#include <sys/zfs_sa.h>
#include <sys/zfs_stat.h>
#include <acl/acl_common.h>
#include "device.h"

extern time_t time(time_t *);
extern _Noreturn void root_failure(const char *);
#define REQUIRE(expr) do { if (!(expr)) root_failure("ZPL initialization failed: " #expr "\n"); } while (0)

/* Use the same access masks as illumos for a trivial mode-based ACL. */
void
zpl_acl(znode_phys_t *zp)
{
	trivial_acl_t a;
	acl_trivial_access_masks(zp->zp_mode, S_ISDIR(zp->zp_mode), &a);
	zfs_acl_phys_v0_t acl = {0};
#define ADD(who, mask, type) do { \
	if (mask) acl.z_ace_data[acl.z_acl_count++] = \
	    (zfs_oldace_t){ UINT32_MAX, mask, who, type }; \
} while (0)
	ADD(ACE_OWNER, a.allow0, ACE_ACCESS_ALLOWED_ACE_TYPE);
	ADD(ACE_OWNER, a.deny1, ACE_ACCESS_DENIED_ACE_TYPE);
	ADD(ACE_GROUP | ACE_IDENTIFIER_GROUP, a.deny2, ACE_ACCESS_DENIED_ACE_TYPE);
	ADD(ACE_OWNER, a.owner, ACE_ACCESS_ALLOWED_ACE_TYPE);
	ADD(ACE_GROUP | ACE_IDENTIFIER_GROUP, a.group, ACE_ACCESS_ALLOWED_ACE_TYPE);
	ADD(ACE_EVERYONE, a.everyone, ACE_ACCESS_ALLOWED_ACE_TYPE);
#undef ADD
	_Static_assert(sizeof (acl) == sizeof (zp->zp_acl), "legacy ACL layout");
	bcopy(&acl, &zp->zp_acl, sizeof (acl));
	zp->zp_flags |= ZFS_ACL_TRIVIAL;
	if ((zp->zp_mode & 0111) == 0111)
		zp->zp_flags |= ZFS_NO_EXECS_DENIED;
}

static void
directory(objset_t *os, const char *key, mode_t mode, dmu_tx_t *tx)
{
	uint64_t id = zap_create(os, DMU_OT_DIRECTORY_CONTENTS, DMU_OT_ZNODE,
	    sizeof (znode_phys_t), tx);
	dmu_buf_t *db;
	REQUIRE(dmu_bonus_hold(os, id, tx, &db) == 0);
	dmu_buf_will_dirty(db, tx);
	znode_phys_t zp = {0};
	zp.zp_atime[0] = zp.zp_mtime[0] = zp.zp_ctime[0] = zp.zp_crtime[0] = time(NULL);
	zp.zp_mode = S_IFDIR | mode;
	zp.zp_gen = dmu_tx_get_txg(tx);
	zp.zp_parent = id;
	zp.zp_size = zp.zp_links = 2;
	zpl_acl(&zp);
	bcopy(&zp, db->db_data, sizeof (zp));
	dmu_buf_rele(db, tx);
	REQUIRE(zap_update(os, MASTER_NODE_OBJ, key, 8, 1, &id, tx) == 0);
}

/* dmu_objset_create calls this while syncing, also used by the pool root. */
void
init_directories(objset_t *os, void *arg, cred_t *cr, dmu_tx_t *tx)
{
	(void)cr;
	REQUIRE(zap_create_claim(os, MASTER_NODE_OBJ, DMU_OT_MASTER_NODE, DMU_OT_NONE, 0, tx) == 0);
	uint64_t version = ZPL_VERSION_2;
	REQUIRE(zap_update(os, MASTER_NODE_OBJ, ZPL_VERSION_STR, 8, 1, &version, tx) == 0);
	uint64_t queue = zap_create(os, DMU_OT_UNLINKED_SET, DMU_OT_NONE, 0, tx);
	REQUIRE(zap_update(os, MASTER_NODE_OBJ, ZFS_UNLINKED_SET, 8, 1, &queue, tx) == 0);
	directory(os, ZFS_ROOT_OBJ, 0755, tx);
	directory(os, ZFS_SHARES_DIR, 0555, tx);
	if (*(int *)arg == ZPL_MANUAL) {
		uint64_t value = ZFS_CANMOUNT_NOAUTO;
		dsl_prop_set_sync_impl(dmu_objset_ds(os), "canmount",
		    ZPROP_SRC_LOCAL, sizeof (value), 1, &value, tx);
	} else if (*(int *)arg == ZPL_NEVER)
		dsl_prop_set_sync_impl(dmu_objset_ds(os), "mountpoint", ZPROP_SRC_LOCAL, 1, sizeof ("none"), "none", tx);
}

int
set_local_quota(const char *name, uint64_t value)
{
	return dsl_dir_set_quota(name, ZPROP_SRC_LOCAL, value);
}

struct root_args {
	spa_t *spa;
	int nomount;
};
static void
root_sync(void *arg, dmu_tx_t *tx)
{
	struct root_args *a = arg;
	dsl_dataset_t *ds;
	objset_t *os;
	REQUIRE(dsl_dataset_hold(dmu_tx_pool(tx), "zones", arg, &ds) == 0);
	REQUIRE(dmu_objset_from_ds(ds, &os) == 0);
	REQUIRE(dmu_objset_type(os) == DMU_OST_NONE);
	os = dmu_objset_create_impl(a->spa, ds, dsl_dataset_get_blkptr(ds), DMU_OST_ZFS, tx);
	init_directories(os, &a->nomount, NULL, tx);
	dsl_prop_set_sync_impl(ds, ZPL_OWNER, ZPROP_SRC_LOCAL, 1, sizeof ("1"), "1", tx);
	dsl_dataset_rele(ds, arg);
}

void
init_root(int nomount)
{
	struct root_args args = {NULL, nomount};
	REQUIRE(spa_open("zones", &args.spa, &args) == 0);
	REQUIRE(dsl_sync_task("zones", NULL, root_sync, &args, 8, ZFS_SPACE_CHECK_NORMAL) == 0);
	spa_close(args.spa, &args);
	objset_t *os;
	uint64_t id;
	char path[128];
	zfs_stat_t st;
	REQUIRE(dmu_objset_hold("zones", &args, &os) == 0);
	REQUIRE(zap_lookup(os, MASTER_NODE_OBJ, ZFS_ROOT_OBJ, 8, 1, &id) == 0);
	REQUIRE(zfs_obj_to_stats(os, id, &st, path, sizeof (path)) == 0);
	REQUIRE(st.zs_mode == (S_IFDIR | 0755) && st.zs_links == 2);
	REQUIRE(zfs_obj_to_path(os, id, path, sizeof (path)) == 0 && !strcmp(path, "/"));
	dmu_objset_rele(os, &args);
}
