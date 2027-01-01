/* Worker-private ioctl. Succeeds only for a fresh, untouched ZFS disk. */
#define ZVOL_BLANK 0x5a560001

/* Native nvlists cross the read-only inspector boundary, never pointers. */
#define ZVOL_EXCHANGE 0x5a560002
#define ZQ_RW 0x80000000U
#define ZPL_OWNER "org.triton:browser"
enum { ZQ_CONFIGS = 1, ZQ_STATS, ZQ_PROPS, ZQ_OBJSET, ZQ_CHILD, ZQ_SNAPSHOT,
    ZQ_CREATE, ZQ_STAT, ZQ_READ, ZQ_READDIR, ZQ_OPEN, ZQ_WRITE, ZQ_TRUNCATE, ZQ_ZPLPROPS, ZQ_READLINK,
    ZQ_DATASET_CREATE = 30, ZQ_MKDIR, ZQ_UNLINK, ZQ_RMDIR, ZQ_RENAME, ZQ_LINK, ZQ_CHMOD, ZQ_APPEND_SA, ZQ_PATCH_SA,
    ZQ_SNAP_CREATE = 40, ZQ_CLONE, ZQ_RECEIVE = 51, ZQ_MORE, ZQ_DROP_HOLDER = 53, ZQ_DATASET_RENAME = 60 };
/* Only the mounted filesystem root owns this reserved directory. */
static inline int
zpl_control(const char *path)
{
	while (path[0] == '/' && path[1] == '/')
		path++;
	return !__builtin_strncmp(path, "/.zfs", 5) && (!path[5] || path[5] == '/');
}

enum { ZPL_AUTO, ZPL_NEVER, ZPL_MANUAL, ZPL_IMAGE = 4, ZPL_CAN_EDIT = 8 };

struct zvol_stat {
	unsigned long long ino, parent, size, links, mode, uid, gid, atime, mtime, ctime;
	unsigned long long referenced, available, usedobjs, availobjs, nomount;
};
struct zvol_query {
	unsigned op, error;
	unsigned long long cookie, size;
	unsigned long long object;
	unsigned simple, props;
	char name[256];
	unsigned char stats[288]; /* dmu_objset_stats_t, checked at both ends */
	struct zvol_stat zp;
	char packed[65536];
};
