/* A short-lived guest client for a single, dedicated OPFS vdev.
 * libzpool owns the pool only until the end of the operation. */
#include "abi.h"
#include "device.h"

#define DEV "/dev/dsk/c0t0d0"
#define POOL "zones"
#define SIZE (64UL << 20)
enum { OST_ZVOL = 3, OT_ZVOL = 23, OT_ZVOL_PROP = 24, DATA = 1, PROPS = 2 };
static char volume[] = POOL "/browser";

/* The loader supplies the native argc and argv directly on the stack. */
__asm__(".globl _start\n_start:\n movq (%rsp),%rdi\n leaq 8(%rsp),%rsi\n"
    " andq $-16,%rsp\n call run\n ud2");

/* Bound libfakekernel's worker queues to fit the guest process. */
int
thr_create(void *stack, u64 size, void *(*fn)(void *), void *arg,
    long flags, unsigned *id)
{
	return _thr_create(stack, stack || size ? size : 128 * 1024, fn, arg, flags, id);
}

void *
taskq_create_proc(const char *name, int n, short pri, int min, int max,
    void *proc, unsigned flags)
{
	__typeof__(&taskq_create_proc) create = dlsym((void *)-1, "taskq_create_proc");
	if (!create)
		_exit(92);
	if (!(flags & 8) && n > 4) /* TASKQ_THREADS_CPU_PCT uses percentages */
		n = 4;
	return create(name, n, pri, min, max, proc, flags);
}

static _Noreturn void
fail(const char *msg)
{
	write(2, msg, strlen(msg));
	_exit(1);
}

#define CHECK(expr) do { if ((expr) != 0) fail("zvolctl failed in " #expr "\n"); } while (0)

/* Same on-disk objects as zvol_create_cb in illumos zvol.c. */
static void
make_volume(objset_t *os, void *arg, void *cred, dmu_tx_t *tx)
{
	(void)arg;
	(void)cred;
	u64 size = SIZE;
	CHECK(dmu_object_claim(os, DATA, OT_ZVOL, 8192, 0, 0, tx));
	CHECK(zap_create_claim(os, PROPS, OT_ZVOL_PROP, 0, 0, tx));
	CHECK(zap_update(os, PROPS, "size", 8, 1, &size, tx));
}

static nvlist_t *
tree(nvlist_t *leaf)
{
	nvlist_t *root;
	CHECK(nvlist_alloc(&root, 1, 0));
	CHECK(nvlist_add_string(root, "type", "root"));
	CHECK(nvlist_add_nvlist_array(root, "children", &leaf, 1));
	return root;
}

static void
create_pool(int fd)
{
	if (ioctl(fd, ZVOL_BLANK, 0))
		fail("This disk already contains data. Creation refused.\n");
	nvlist_t *leaf;
	CHECK(nvlist_alloc(&leaf, 1, 0));
	CHECK(nvlist_add_string(leaf, "type", "file"));
	CHECK(nvlist_add_string(leaf, "path", DEV));
	CHECK(nvlist_add_uint64(leaf, "ashift", 12));
	CHECK(spa_create(POOL, tree(leaf), 0, 0, 0));
	CHECK(dmu_objset_create(volume, OST_ZVOL, 0, 0, make_volume, 0));
}

static void
import_pool(int fd)
{
	nvlist_t *cfg = 0, *leaf;
	u64 guid;
	char *name, *path, *type;
	CHECK(zpool_read_label(fd, &cfg, 0));
	if (!cfg)
		fail("No pool found. Run zvolctl create on an empty ZFS disk.\n");
	CHECK(nvlist_lookup_uint64(cfg, "pool_guid", &guid));
	CHECK(nvlist_lookup_string(cfg, "name", &name));
	CHECK(nvlist_lookup_nvlist(cfg, "vdev_tree", &leaf));
	CHECK(nvlist_lookup_string(leaf, "path", &path));
	CHECK(nvlist_lookup_string(leaf, "type", &type));
	if (strcmp(name, POOL) || strcmp(path, DEV) || strcmp(type, "file"))
		fail("Unexpected ZFS pool layout.\n");
	nvlist_t *root = tree(leaf);
	CHECK(nvlist_add_uint64(root, "guid", guid));
	CHECK(nvlist_add_uint64(root, "id", 0));
	CHECK(nvlist_add_nvlist(cfg, "vdev_tree", root));
	CHECK(spa_import(POOL, cfg, 0, 0));
}

static u64
number(const char *s)
{
	u64 n = 0;
	if (!*s)
		fail("Expected a byte count.\n");
	for (; *s; s++) {
		if (*s < '0' || *s > '9' || (n = n * 10 + *s - '0') > SIZE)
			fail("Invalid byte count or offset.\n");
	}
	return n;
}

void
run(long argc, char **argv)
{
	int create = argc == 2 && !strcmp(argv[1], "create");
	int put = argc == 4 && !strcmp(argv[1], "write");
	if (!create && !put && (argc != 4 || strcmp(argv[1], "read")))
		fail("Usage: zvolctl create | write OFFSET TEXT | read OFFSET LENGTH\n");
	u64 offset = create ? 0 : number(argv[2]);
	u64 len = create ? 0 : put ? strlen(argv[3]) : number(argv[3]);
	static char buf[8192];
	if (!create && (!len || len > sizeof (buf) || offset + len > SIZE))
		fail("Use 1 to 8192 bytes within the 64 MiB volume.\n");

	int fd = open(DEV, 0);
	if (fd < 0)
		fail("Missing ZFS disk.\n");
	kernel_init(3); /* FREAD | FWRITE */
	if (create) {
		create_pool(fd);
	} else {
		import_pool(fd);
		objset_t *os;
		CHECK(dmu_objset_own(volume, OST_ZVOL, 0, 1, volume, &os));
		u64 size;
		CHECK(zap_lookup(os, PROPS, "size", 8, 1, &size));
		if (size != SIZE)
			fail("Unexpected volume size.\n");
		if (put) {
			dmu_tx_t *tx = dmu_tx_create(os);
			dmu_tx_hold_write(tx, DATA, offset, len);
			if (dmu_tx_assign(tx, 1)) { /* TXG_WAIT */
				dmu_tx_abort(tx);
				fail("Cannot assign ZFS transaction.\n");
			}
			dmu_write(os, DATA, offset, len, argv[3], tx);
			dmu_tx_commit(tx);
			txg_wait_synced(dmu_objset_pool(os), 0);
		} else {
			CHECK(dmu_read(os, DATA, offset, len, buf, 0));
		}
		dmu_objset_disown(os, 1, volume);
	}
	close(fd);
	CHECK(spa_export(POOL, 0, 0, 0));
	kernel_fini();
	if (create)
		write(1, "Created zones/browser (64 MiB)\n", sizeof ("Created zones/browser (64 MiB)\n") - 1);
	else if (!put && write(1, buf, len) != (long)len)
		fail("Short output write.\n");
	_exit(0);
}
