/* A short-lived guest client for a single, dedicated OPFS vdev.
 * libzpool owns the pool only until the end of the operation. */
#include "abi.h"
#include "device.h"

#define DEV "/dev/dsk/c0t0d0"
#define POOL "zones"
#define SIZE (64UL << 20)
enum { OST_ZFS = 2, OST_ZVOL = 3, OT_ZVOL = 23, OT_ZVOL_PROP = 24, DATA = 1, PROPS = 2 };
#define VOLUME POOL "/browser"
static char volume[] = VOLUME;
#define CLONE_PREFIX "browser-"
#define CLONE POOL "/" CLONE_PREFIX

/* The loader supplies the native argc and argv directly on the stack. */
__asm__(".globl _start\n_start:\n movq (%rsp),%rdi\n leaq 8(%rsp),%rsi\n"
    " andq $-16,%rsp\n call run\n ud2");

/* The guest libzpool's empty receive-resume strings are allocated via
 * strdup but released with libfakekernel strfree (kmem_free). Keep
 * these allocations in the matching kmem cache. Other DSOs, including
 * libc itself, retain their normal libc strdup/free contract. */
char *
strdup(const char *s)
{
	struct dl_info {
		const char *fname;
		void *base;
		const char *sname;
		void *addr;
	} caller;
	extern int dladdr(void *, struct dl_info *);
	extern char *_strdup(const char *);
	extern char *spa_strdup(const char *);
	extern char *strrchr(const char *, int);

	if (!*s && dladdr(__builtin_return_address(0), &caller) && caller.fname) {
		const char *slash = strrchr(caller.fname, '/');
		if (!strcmp(slash ? slash + 1 : caller.fname, "libzpool.so.1"))
			return spa_strdup(s);
	}
	return _strdup(s);
}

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

extern void init_root(int);
_Noreturn void root_failure(const char *msg) { fail(msg); }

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

static int
create_pool(int fd, nvlist_t *props, int nomount)
{
	if (ioctl(fd, ZVOL_BLANK, 0))
		fail("This disk already contains data. Creation refused.\n");
	nvlist_t *leaf;
	CHECK(nvlist_alloc(&leaf, 1, 0));
	CHECK(nvlist_add_string(leaf, "type", "file"));
	CHECK(nvlist_add_string(leaf, "path", DEV));
	CHECK(nvlist_add_uint64(leaf, "ashift", 12));
	int error = spa_create(POOL, tree(leaf), props, 0, 0);
	if (error)
		return error;
	init_root(nomount);
	return 0;
}

static void
import_pool(int fd, int readonly)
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
	nvlist_t *props = 0;
	if (readonly) {
		CHECK(nvlist_alloc(&props, 1, 0));
		CHECK(nvlist_add_uint64(props, "readonly", 1));
	}
	CHECK(spa_import(POOL, cfg, props, 0));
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

static int
check_volume(objset_t *os)
{
	u64 size;
	if (dmu_objset_type(os) != OST_ZVOL ||
	    zap_lookup(os, PROPS, "size", 8, 1, &size) || size != SIZE)
		return EINVAL;
	return 0;
}

/* dmu_snapshot_list_next requires the pool configuration lock held by
 * dmu_objset_hold. Release it before creating a snapshot or exporting. */
static int
snapshots(const char *name)
{
	objset_t *os;
	int error = dmu_objset_hold(volume, volume, &os);
	if (error)
		return error;
	error = check_volume(os);
	if (!error && !name) {
		char snap[256];
		u64 cursor = 0;
		while (!(error = dmu_snapshot_list_next(os, sizeof (snap), snap,
		    0, &cursor, 0))) {
			long n = strlen(snap);
			if (write(1, snap, n) != n || write(1, "\n", 1) != 1) {
				error = EIO;
				break;
			}
		}
		if (error == ENOENT) /* end of iteration */
			error = 0;
	}
	dmu_objset_rele(os, volume);
	if (!error && name)
		error = dmu_objset_snapshot_one(volume, name);
	return error;
}

/* Check a snapshot before cloning or verify an existing clone's origin.
 * dmu_objset_fast_stat needs the config lock provided by hold, not own.
 * Release it before a sync task, dataset ownership or another hold. */
static int
check_dataset(const char *path, int snapshot, dmu_objset_stats_t *stat)
{
	objset_t *os;
	int error = dmu_objset_hold(path, volume, &os);
	if (error)
		return error;
	error = check_volume(os);
	if (!error) {
		dmu_objset_fast_stat(os, stat);
		if (stat->inconsistent || stat->is_snapshot != snapshot)
			error = EINVAL;
		if (!snapshot && strncmp(stat->origin, VOLUME "@", sizeof (VOLUME)))
			error = EINVAL;
	}
	dmu_objset_rele(os, volume);
	return error;
}

static int
list_clones(void)
{
	u64 cursor = 0;
	for (;;) {
		char name[256], path[256] = POOL "/";
		objset_t *os;
		int error = dmu_objset_hold(POOL, volume, &os);
		if (error)
			return error;
		error = dmu_dir_list_next(os, sizeof (name), name, 0, &cursor);
		dmu_objset_rele(os, volume);
		if (error)
			return error == ENOENT ? 0 : error;
		if (strncmp(name, CLONE_PREFIX, sizeof (CLONE_PREFIX) - 1))
			continue;
		if (strlcat(path, name, sizeof (path)) >= sizeof (path))
			return EINVAL;
		dmu_objset_stats_t stat;
		error = check_dataset(path, 0, &stat);
		if (error)
			return error;
		const char *shortname = name + sizeof (CLONE_PREFIX) - 1;
		long len = strlen(shortname), n = strlen(stat.origin);
		if (write(1, shortname, len) != len || write(1, "\t", 1) != 1 ||
		    write(1, stat.origin, n) != n || write(1, "\n", 1) != 1)
			return EIO;
	}
}

static int
transfer(const char *target, u64 offset, u64 len, int put, char *buf)
{
	objset_t *os;
	int error = dmu_objset_own(target, OST_ZVOL, !put, 1, volume, &os);
	if (error)
		return error;
	error = check_volume(os);
	if (!error && put) {
		dmu_tx_t *tx = dmu_tx_create(os);
		dmu_tx_hold_write(tx, DATA, offset, len);
		error = dmu_tx_assign(tx, 1); /* TXG_WAIT */
		if (error) {
			dmu_tx_abort(tx);
		} else {
			dmu_write(os, DATA, offset, len, buf, tx);
			dmu_tx_commit(tx);
			txg_wait_synced(dmu_objset_pool(os), 0);
		}
	} else if (!error) {
		error = dmu_read(os, DATA, offset, len, buf, 0);
	}
	dmu_objset_disown(os, 1, volume);
	return error;
}

/* Stage the entire guest file before importing the pool. A missing,
 * oversized or short input must leave every byte on disk untouched. */
#define MAX_IO (1UL << 20)
static char buf[MAX_IO];

static u64
load_file(const char *path)
{
	int fd = open(path, 0);
	if (fd < 0)
		fail("Cannot open input file.\n");
	long len = lseek(fd, 0, 2);
	if (len < 1 || len > (long)MAX_IO || lseek(fd, 0, 0))
		fail("Expected a seekable input file of 1 to 1048576 bytes.\n");
	for (long done = 0; done < len; ) {
		long n = read(fd, buf + done, len - done);
		if (n <= 0)
			fail("Cannot read entire input file.\n");
		done += n;
	}
	close(fd);
	return len;
}

enum action { CREATE, SNAPSHOT, SNAPSHOTS, CLONE_VOLUME, CLONES, READ, WRITE, LOAD };

static enum action
parse(long argc, char **argv, int selected)
{
	if (argc == 4 && !strcmp(argv[1], "load"))
		return LOAD;
	if (argc == 4 && !strcmp(argv[1], "write"))
		return WRITE;
	if ((argc == 4 || (!selected && argc == 5)) && !strcmp(argv[1], "read"))
		return READ;
	if (!selected) {
		if (argc == 2 && !strcmp(argv[1], "create"))
			return CREATE;
		if (argc == 2 && !strcmp(argv[1], "snapshots"))
			return SNAPSHOTS;
		if (argc == 3 && !strcmp(argv[1], "snapshot"))
			return SNAPSHOT;
		if (argc == 4 && !strcmp(argv[1], "clone"))
			return CLONE_VOLUME;
		if (argc == 2 && !strcmp(argv[1], "clones"))
			return CLONES;
	}
	fail("Usage: zvolctl create | snapshot NAME | snapshots | "
	    "clone SNAPSHOT CLONE | clones | write OFFSET TEXT | "
	    "load OFFSET FILE | read OFFSET LENGTH [SNAPSHOT]\n"
	    "       zvolctl -c CLONE read OFFSET LENGTH | write OFFSET TEXT | "
	    "load OFFSET FILE\n");
}

#include "create.h"
#include "snapshot.h"
#include "rename.h"
#include "stream.h"
#include "inspect.h"

void
run(long argc, char **argv)
{
	if (argc == 2 && !strcmp(argv[1], "--inspect"))
		inspect();
	const char *selected = 0;
	if (argc >= 3 && !strcmp(argv[1], "-c")) {
		selected = argv[2];
		argc -= 2;
		argv += 2;
	}
	enum action op = parse(argc, argv, selected != 0);
	int put = op == WRITE || op == LOAD, get = op == READ;
	const char *dest = op == CLONE_VOLUME ? argv[3] : selected;
	static char path[256] = CLONE;
	if (dest && (zfs_component_namecheck(dest, 0, 0) ||
	    strlcat(path, dest, sizeof (path)) >= sizeof (path)))
		fail("Invalid clone name.\n");
	const char *name = op == SNAPSHOT || op == CLONE_VOLUME ? argv[2] :
	    argc == 5 ? argv[4] : 0;
	static char target[256] = VOLUME "@";
	if (name && (zfs_component_namecheck(name, 0, 0) ||
	    strlcat(target, name, sizeof (target)) >= sizeof (target)))
		fail("Invalid snapshot name.\n");
	u64 offset = put || get ? number(argv[2]) : 0;
	u64 len = op == LOAD ? load_file(argv[3]) :
	    op == WRITE ? strlen(argv[3]) : get ? number(argv[3]) : 0;
	if ((put || get) && (!len || len > MAX_IO || offset + len > SIZE))
		fail("Use 1 to 1048576 bytes within the 64 MiB volume.\n");

	int fd = open(DEV, 0);
	if (fd < 0)
		fail("Missing ZFS disk.\n");
	kernel_init(3); /* FREAD | FWRITE */
	int error = 0;
	if (op == CREATE) {
		CHECK(create_pool(fd, 0, 1));
		CHECK(dmu_objset_create(volume, OST_ZVOL, 0, 0, make_volume, 0));
	} else {
		import_pool(fd, 0);
		dmu_objset_stats_t stat;
		if (op == SNAPSHOTS || op == SNAPSHOT)
			error = snapshots(name);
		else if (op == CLONES)
			error = list_clones();
		else if (op == CLONE_VOLUME) {
			error = check_dataset(target, 1, &stat);
			if (!error)
				error = dmu_objset_clone(path, target);
		} else {
			const char *source = name ? target : volume;
			if (selected) {
				error = check_dataset(path, 0, &stat);
				source = path;
			}
			if (!error)
				error = transfer(source, offset, len, put,
				    op == WRITE ? argv[3] : buf);
		}
	}
	close(fd);
	CHECK(spa_export(POOL, 0, 0, 0));
	kernel_fini();
	if (error == EEXIST && op == CLONE_VOLUME)
		fail("Clone already exists.\n");
	if (error == ENOENT && selected)
		fail("Clone not found.\n");
	if (error == EEXIST && op == SNAPSHOT)
		fail("Snapshot already exists.\n");
	if (error == ENOENT && (get || op == CLONE_VOLUME) && name)
		fail("Snapshot not found.\n");
	if (error)
		fail("Cannot access ZFS volume or snapshot.\n");
	if (op == CREATE)
		write(1, "Created zones/browser (64 MiB)\n", sizeof ("Created zones/browser (64 MiB)\n") - 1);
	else if (get && write(1, buf, len) != (long)len)
		fail("Short output write.\n");
	_exit(0);
}
