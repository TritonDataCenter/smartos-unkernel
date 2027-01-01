/* Worker-private ioctl. Succeeds only for a fresh, untouched ZFS disk. */
#define ZVOL_BLANK 0x5a560001

/* Native nvlists cross the read-only inspector boundary, never pointers. */
#define ZVOL_EXCHANGE 0x5a560002
enum { ZQ_CONFIGS = 1, ZQ_STATS, ZQ_PROPS };
struct zvol_query {
	unsigned op, error;
	unsigned long long cookie, size;
	char name[256];
	char packed[65536];
};
