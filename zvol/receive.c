/* Replay a complete, uncompressed filesystem substream with the PI's
 * libzpool. The caller serializes access to the browser pool. */
#include <sys/types.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/dsl_dataset.h>
#include <sys/dsl_prop.h>
#include <sys/dmu_objset.h>
#include <sys/dmu_recv.h>
#include <sys/zfs_ioctl.h>
#include <sys/fcntl.h>
#include "device.h"

static int
replay(char *name, char *snap, dmu_replay_record_t *header, vnode_t *vp, int staged)
{
	dmu_recv_cookie_t drc;
	int error = dmu_recv_begin(name, snap, header, B_FALSE, B_FALSE,
	    NULL, NULL, NULL, &drc);
	if (error)
		return error;

	/* As in zfs_ioc_recv_impl, apply the property before streaming.
	 * A successful begin must always reach stream for DMU cleanup.
	 * On a property failure give stream EOF to abort this new target. */
	int prop = staged ? dsl_prop_set_int(name, "canmount", ZPROP_SRC_LOCAL,
	    ZFS_CANMOUNT_NOAUTO) : dsl_prop_set_string(name, "mountpoint", ZPROP_SRC_LOCAL, "none");
	offset_t off = prop ? 0 : sizeof (*header);
	error = dmu_recv_stream(&drc, vp, &off, -1, NULL);
	if (!error)
		error = dmu_recv_end(&drc, NULL);
	return prop ? prop : error;
}

int
receive_stream(struct zvol_query *q, void *input, int staged)
{
	dmu_replay_record_t header;
	if (q->size != sizeof (header))
		return EINVAL;
	bcopy(q->packed, &header, sizeof (header));
	struct drr_begin *b = &header.drr_u.drr_begin;
	if (header.drr_type != DRR_BEGIN || header.drr_payloadlen ||
	    b->drr_magic != DMU_BACKUP_MAGIC || b->drr_type != DMU_OST_ZFS ||
	    DMU_GET_STREAM_HDRTYPE(b->drr_versioninfo) != DMU_SUBSTREAM ||
	    (DMU_GET_FEATUREFLAGS(b->drr_versioninfo) & ~DMU_BACKUP_FEATURE_SA_SPILL) ||
	    b->drr_fromguid || (b->drr_flags & ~(DRR_FLAG_FREERECORDS | DRR_FLAG_SPILL_BLOCK)))
		return ENOTSUP;
	char *snap = strchr(q->name, '@');
	if (!snap)
		return EINVAL;
	*snap++ = 0;
	if (staged) {
		char *slash = strrchr(q->name, '/');
		*slash = 0;
		uint64_t policy, quota;
		int err = dsl_prop_get(q->name, "canmount", sizeof (policy), 1, &policy, NULL);
		if (!err)
			err = dsl_prop_get(q->name, "quota", sizeof (quota), 1, &quota, NULL);
		*slash = '/';
		if (err || policy != ZFS_CANMOUNT_NOAUTO || !quota)
			return err ? err : ENOTSUP;
	}
	objset_t *os;
	int error = dmu_objset_hold(q->name, q, &os);
	if (!error) {
		dmu_objset_rele(os, q);
		return EEXIST;
	}
	if (error != ENOENT)
		return error;

	return replay(q->name, snap, &header, input, staged);
}
