/* Worker-private ioctl. Succeeds only for a fresh, untouched ZFS disk. */
#define ZVOL_BLANK 0x5a560001

/* Native nvlists cross the read-only inspector boundary, never pointers. */
#define ZVOL_EXCHANGE 0x5a560002
enum { ZQ_CONFIGS = 1, ZQ_STATS, ZQ_PROPS, ZQ_OBJSET, ZQ_CHILD, ZQ_SNAPSHOT };
struct zvol_query {
	unsigned op, error;
	unsigned long long cookie, size;
	unsigned long long object;
	unsigned simple, props;
	char name[256];
	unsigned char stats[288]; /* dmu_objset_stats_t, checked at both ends */
	char packed[65536];
};
