/* First-level dataset mounts over real, empty ZPL directories. The worker
 * keeps mount state only. Names and metadata come from the guest DMU. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/stat.h>
#include <sys/proc.h>
#include <sys/cred_impl.h>
#include <sys/errno.h>
#include <sys/mount.h>
#include "disk.h"
#include "../zvol/device.h"
#include "../zvol/staging.h"
#include "zpl.h"

static struct child_mount {
	char path[ZPL_PATH_MAX];
	unsigned len;
	int readonly, image;
} children[ZPL_CHILDREN];
static unsigned count;

unsigned
zpl_child_count(void)
{
	return count;
}

static struct child_mount *
find_mount(const char *path)
{
	for (unsigned i = 0; i < ZPL_CHILDREN; i++) {
		struct child_mount *m = &children[i];
		if (m->len && !strncmp(m->path, path, m->len) &&
		    (!path[m->len] || path[m->len] == '/'))
			return m;
	}
	return NULL;
}

unsigned
zpl_prefix(const char *path)
{
	struct child_mount *m = find_mount(path);
	return m ? m->len : 0;
}

unsigned
zpl_image_prefix(const char *path)
{
	struct child_mount *m = find_mount(path);
	return m && m->image ? m->len : 0;
}

unsigned
zpl_device(const char *path)
{
	struct child_mount *m = find_mount(path);
	return m ? ZPL_CHILD_DEV + (m - children) : ZPL_FS;
}

int
zpl_ro(const char *path)
{
	struct child_mount *m = find_mount(path);
	if (zpl_path(path) && zpl_control(path + (m ? m->len : sizeof (ZPL_ROOT) - 1)))
		return 1;
	return m ? m->readonly : zpl_readonly();
}

static int
child_mount(const char *src, const char *dst, unsigned flags, int automatic, int rw)
{
	if (!zpl_mounted() || strncmp(dst, ZPL_ROOT "/", sizeof (ZPL_ROOT)) ||
	    !dst[sizeof (ZPL_ROOT)] ||
	    (strchr(dst + sizeof (ZPL_ROOT), '/') && !staged_image(src)) ||
	    strcmp(src, dst + 1))
		return -ENOTSUP;
	if (strlen(dst) >= ZPL_PATH_MAX)
		return -ENAMETOOLONG;
	if (find_mount(dst) || zpl_busy(dst))
		return -EBUSY;
	if (count == ZPL_CHILDREN)
		return -ENOSPC;
	struct stat64_32 st;
	int error = zpl_stat(dst, &st);
	if (error)
		return -error;
	if (!S_ISDIR(st.st_mode))
		return -ENOTDIR;
	if (st.st_size != 2)
		return -ENOTEMPTY;
	static struct zvol_query q;
	q.op = ZQ_STAT;
	q.props = strlcpy(q.name, dst, sizeof (q.name));
	if (zvol_query(&q))
		return -EIO;
	if (q.error)
		return -q.error;
	unsigned policy = q.zp.nomount & ~(ZPL_IMAGE | ZPL_CAN_APPEND);
	if (!S_ISDIR(q.zp.mode) || policy == ZPL_NEVER ||
	    (automatic && policy == ZPL_MANUAL))
		return -EINVAL;
	/* A received image stays read-only on auto and default mounts.
	 * Only explicit -o rw may opt a writable clone into SA append. */
	int image = q.zp.nomount & ZPL_IMAGE;
	int ro = zpl_readonly() || (flags & MS_RDONLY);
	if (image && rw && (ro || !(q.zp.nomount & ZPL_CAN_APPEND)))
		return -EROFS;
	struct child_mount *m = children;
	while (m->len)
		m++;
	m->len = strlcpy(m->path, dst, sizeof (m->path));
	m->image = image;
	m->readonly = ro || (image && !rw);
	count++;
	return 0;
}

int
zpl_child_mount(const char *src, const char *dst, unsigned flags, int rw)
{
	return child_mount(src, dst, flags, 0, rw);
}

int
zpl_child_unmount(const char *dst)
{
	if (curproc->p_cred->cr_uid)
		return -EPERM;
	struct child_mount *m = find_mount(dst);
	if (!m || strcmp(dst, m->path))
		return -EINVAL;
	if (zpl_busy(dst))
		return -EBUSY;
	m->len = 0;
	count--;
	return 0;
}

void
zpl_restore_children(void)
{
	static struct zvol_query q;
	q.cookie = 0;
	while (count < ZPL_CHILDREN) {
		q.op = ZQ_CHILD;
		q.props = 0;
		strlcpy(q.name, "zones", sizeof (q.name));
		if (zvol_query(&q) || q.error)
			break;
		char dst[ZPL_PATH_MAX] = "/";
		if (strlcat(dst, q.name, sizeof (dst)) < sizeof (dst))
			(void) child_mount(q.name, dst, 0, 1, 0);
	}
}

/* The caller reserves ZPL_CHILDREN rows of ZPL_ROW_MAX bytes each. */
size_t
zpl_mount_rows(char *out)
{
	size_t used = 0;
	for (unsigned i = 0; i < ZPL_CHILDREN; i++) {
		struct child_mount *m = &children[i];
		if (!m->len)
			continue;
		char *row = out + used;
		size_t n = strlcpy(row, m->path + 1, ZPL_ROW_MAX);
		row[n++] = '\t';
		n += strlcpy(row + n, m->path, ZPL_ROW_MAX - n);
		n += strlcpy(row + n, m->readonly ? "\tzfs\tro\t0\n" : "\tzfs\trw\t0\n", ZPL_ROW_MAX - n);
		used += n;
	}
	return used;
}
