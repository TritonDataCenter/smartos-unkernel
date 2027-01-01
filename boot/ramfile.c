/* Small volatile tree with nested service paths under /var/run. An open handle survives rename/unlink.
 * Contents belong to one boot instance and never reach the source UFS. */
#include <sys/param.h>
#include <sys/sysmacros.h>
#include <sys/systm.h>
#include <sys/user.h>
#include <sys/syscall.h>
#include <sys/cred_impl.h>
#include <sys/fcntl.h>
#include <sys/errno.h>
#include <sys/vmem.h>
#include <sys/bootvfs.h>
#include <sys/statvfs.h>
#include <vm/seg_kmem.h>
#include <sys/port.h>
#include "ramfile.h"
#include "ports.h"
#include "volume.h"
#include "zpl.h"

#define CHUNK_SIZE (16 * 1024)
#define FILE_LIMIT (8 * 1024 * 1024)
#define STAGING_LIMIT (512 * 1024 * 1024)
#define CHUNKS (FILE_LIMIT / CHUNK_SIZE)
#define GROUPS (STAGING_LIMIT / FILE_LIMIT)
#define NODE_COUNT 256

extern struct boot_fs_ops bufs_ops;

__attribute__((import_module("user"), import_name("load8")))
extern int load8(uint32_t);

static struct ramfile {
	char name[MAXPATHLEN];
	unsigned refs, dev;
	mode_t mode;
	uid_t uid;
	gid_t gid;
	timespec32_t atime, mtime, ctime;
	size_t size, contiguous;
	size_t limit;
	uint8_t *chunk[CHUNKS];
	uint8_t **extra[GROUPS - 1];
} nodes[NODE_COUNT];

/* The first 8 MiB use the existing inline index. Allocate one pointer
 * table for each additional 8 MiB range touched by a staging write. */
static uint8_t **
chunk_table(ramfile_t *f, unsigned group, int create)
{
	if (!group)
		return f->chunk;
	uint8_t **table = f->extra[group - 1];
	if (!table && create) {
		table = vmem_alloc(heap_arena, sizeof (f->chunk), VM_NOSLEEP);
		if (table) {
			bzero(table, sizeof (f->chunk));
			f->extra[group - 1] = table;
		}
	}
	return table;
}

static void
resize(ramfile_t *f, size_t n)
{
	for (unsigned group = n / FILE_LIMIT; group < f->limit / FILE_LIMIT; group++) {
		uint8_t **table = chunk_table(f, group, 0);
		if (!table)
			continue;
		size_t keep = group == n / FILE_LIMIT ? n % FILE_LIMIT : 0;
		unsigned tail = keep % CHUNK_SIZE;
		if (tail && table[keep / CHUNK_SIZE])
			bzero(table[keep / CHUNK_SIZE] + tail, CHUNK_SIZE - tail);
		for (unsigned i = (keep + CHUNK_SIZE - 1) / CHUNK_SIZE; i < CHUNKS; i++)
			if (table[i]) {
				vmem_free(heap_arena, table[i], CHUNK_SIZE);
				table[i] = NULL;
			}
		if (group && !keep) {
			vmem_free(heap_arena, table, sizeof (f->chunk));
			f->extra[group - 1] = NULL;
		}
	}
	f->size = n;
	if (n < f->contiguous)
		f->contiguous = n;
}

/* SQLite 2 rolls back with ftruncate64(3C) even if the size is unchanged. */
int
ram_truncate(ramfile_t *f, uint32_t addr)
{
	flock64_32_t range;
	if (copyin((void *)(uintptr_t)addr, &range, sizeof (range)))
		return EFAULT;
	if (range.l_whence || range.l_len)
		return ENOTSUP;
	if (range.l_start < 0)
		return EINVAL;
	if ((uint64_t)range.l_start > f->limit)
		return EFBIG;
	resize(f, range.l_start);
	f->mtime = f->ctime = (timespec32_t){ .tv_sec = gethrestime_sec() };
	port_file_changed(f->name, FILE_MODIFIED | FILE_TRUNC);
	return 0;
}

static void
remove_name(ramfile_t *f)
{
	f->name[0] = 0;
	if (!f->refs)
		resize(f, 0);
}

static ramfile_t *find_node(const char *);

#define VOLATILE "/etc/svc/volatile/"
#define REPOSITORY "/etc/svc/repository.db"
#define RCTL_CONFIG "/etc/rctladm.conf"
#define BACKUP_LEAF "repository-boot"
#define BACKUP "/etc/svc/" BACKUP_LEAF
static int repository_enabled;

/* The boot archive stays immutable. After fs-root, the session owns
 * accounting records along with the existing RAM-backed /var state. */
int
ram_var_dir(const char *name)
{
	return repository_enabled && (!strcmp(name, "/var") || !strcmp(name, "/var/adm"));
}

static int
accounting_path(const char *name)
{
	return repository_enabled && !strcmp(name, "/var/adm/utmpx");
}

static int
repository_path(const char *path)
{
	return repository_enabled && (!strcmp(path, REPOSITORY) ||
	    !strcmp(path, REPOSITORY "-journal") || !strcmp(path, BACKUP) ||
	    (!strncmp(path, BACKUP "-", sizeof (BACKUP)) &&
	    !strchr(path + sizeof (BACKUP), '/') && strlen(path) < MAXNAMELEN));
}

/* configd updates a relative link to its newly renamed boot backup.
 * Permit this single hop within the backup directory only. */
const char *
ram_link_target(const char *path)
{
	if (strcmp(path, BACKUP))
		return NULL;
	ramfile_t *f = find_node(path);
	return f && S_ISLNK(f->mode) ? (char *)f->chunk[0] : NULL;
}

int
ram_symlink(const char *target, const char *path)
{
	char resolved[MAXPATHLEN] = "/etc/svc/";
	if (strcmp(path, BACKUP) || strncmp(target, BACKUP_LEAF "-", sizeof (BACKUP_LEAF)) ||
	    strchr(target, '/') ||
	    strlcat(resolved, target, sizeof (resolved)) >= sizeof (resolved) ||
	    !repository_path(resolved))
		return EROFS;
	ramfile_t *f;
	int err = ram_open(path, O_CREAT | O_EXCL, 0777, &f);
	if (err)
		return err;
	f->chunk[0] = vmem_alloc(heap_arena, CHUNK_SIZE, VM_NOSLEEP);
	if (f->chunk[0]) {
		f->mode = S_IFLNK | 0777;
		f->size = strlen(target);
		bcopy(resolved, f->chunk[0], strlen(resolved) + 1);
	} else {
		remove_name(f);
		err = ENOSPC;
	}
	ram_close(f);
	return err;
}

#define TEMP "/tmp/"
#define VARTMP "/var/tmp/"

static const char *
temp_prefix(const char *path)
{
	if (!strncmp(path, TEMP, sizeof (TEMP) - 1))
		return TEMP;
	if (!strncmp(path, VARTMP, sizeof (VARTMP) - 1))
		return VARTMP;
	return NULL;
}

#define RUNDIR "/var/run/"
static int have_tmp, have_run;

int
ram_mounted(const char *path)
{
	return (!strcmp(path, "/tmp") && have_tmp) ||
	    (!strcmp(path, "/var/run") && have_run);
}

static unsigned
ram_device(const char *path)
{
	if (have_tmp && (!strcmp(path, "/tmp") ||
	    !strncmp(path, TEMP, sizeof (TEMP) - 1)))
		return BOOT_TMPFS;
	if (have_run && (!strcmp(path, "/var/run") ||
	    !strncmp(path, RUNDIR, sizeof (RUNDIR) - 1)))
		return BOOT_RUNFS;
	return 2;
}

/* Publish the bootstrap RAM tree through fs-minimal's two mountpoints.
 * Existing temporary files remain visible to their owners. */
int
ram_mount(const char *path)
{
	if (curproc->p_cred->cr_uid)
		return EPERM;
	if (strcmp(path, "/tmp") && strcmp(path, "/var/run"))
		return ENOTSUP;
	if (ram_mounted(path))
		return EBUSY;
	ramfile_t *dir;
	int err = ram_open(path, O_CREAT | O_EXCL, 0, &dir);
	if (err)
		return err;
	if (!strcmp(path, "/tmp")) {
		dir->mode = S_IFDIR | 01777;
		have_tmp = 1;
	} else {
		dir->mode = S_IFDIR | 0755;
		have_run = 1;
	}
	for (ramfile_t *f = nodes; f < nodes + NODE_COUNT; f++)
		if (f->name[0])
			f->dev = ram_device(f->name);
	ram_close(dir);
	return 0;
}

/* The standalone console skips the fs-minimal boot method. */
__attribute__((export_name("shellRun")))
int
shell_run(void)
{
	return -ram_mount("/var/run");
}

static int
runtime_file(const char *path)
{
	return have_run && !strncmp(path, RUNDIR, sizeof (RUNDIR) - 1);
}

/* Walk only the mounted run tree. Each prefix must already be a
 * directory. Never resolve dot components into the archive or follow
 * a link in an ancestor. Path and node limits bound this traversal. */
static int
runtime_lookup(const char *path)
{
	char parent[MAXPATHLEN];
	for (const char *part = path + sizeof (RUNDIR) - 1; ; ) {
		const char *slash = strchr(part, '/');
		size_t n = slash ? (size_t)(slash - part) : strlen(part);
		if (!n || (n == 1 && *part == '.') ||
		    (n == 2 && !strncmp(part, "..", 2)))
			return EINVAL;
		if (n >= MAXNAMELEN)
			return ENAMETOOLONG;
		if (!slash)
			return 0;
		size_t len = slash - path;
		if (len >= sizeof (parent))
			return ENAMETOOLONG;
		bcopy(path, parent, len);
		parent[len] = 0;
		ramfile_t *dir = find_node(parent);
		if (!dir)
			return ENOENT;
		if (!S_ISDIR(dir->mode))
			return ENOTDIR;
		if (boot_mode_access(dir->uid, dir->gid, dir->mode, 1, 1))
			return EACCES;
		part = slash + 1;
	}
}

#define CRON_LOG "/var/cron/log"
#define CRON_FIFO "/etc/cron.d/FIFO"

static int
image_path(const char *path)
{
	return !strcmp(path, IMGADM) || !strncmp(path, IMGADM "/", sizeof (IMGADM));
}

/* rctladm saves its complete configuration after listing controls.
 * Reads still see the archive until this session writes a replacement. */
int
ram_config_write(const char *path, int flags)
{
	if (!strcmp(path, CRON_LOG))
		return (flags & (O_CREAT | O_APPEND | O_ACCMODE | O_TRUNC)) ==
		    (O_CREAT | O_APPEND | O_WRONLY);
	return !strcmp(path, RCTL_CONFIG) &&
	    (flags & (O_CREAT | O_TRUNC | O_ACCMODE | O_EXCL)) == (O_CREAT | O_TRUNC | O_WRONLY);
}

int
ram_path(const char *path)
{
	const char *leaf, *tmp = temp_prefix(path);
	if (!strcmp(path, RCTL_CONFIG) || !strcmp(path, CRON_FIFO) || !strcmp(path, CRON_LOG))
		return find_node(path) != NULL;
	if (repository_path(path) || ram_mounted(path) || accounting_path(path))
		return 1;
	if (runtime_file(path))
		return runtime_lookup(path) == 0;
	if (!strncmp(path, VOLATILE, sizeof (VOLATILE) - 1))
		leaf = path + sizeof (VOLATILE) - 1;
	else if (tmp)
		leaf = path + strlen(tmp);
	else if (!strncmp(path, IMAGES "/", sizeof (IMAGES)))
		leaf = path + sizeof (IMGADM); /* require the images directory below */
	else if (image_path(path))
		leaf = path + sizeof ("/var/") - 1;
	else
		return 0;
	const char *slash = strchr(leaf, '/');
	if (slash) {
		char parent[MAXPATHLEN];
		if (slash == leaf || slash - path >= sizeof (parent))
			return 0;
		bcopy(path, parent, slash - path);
		parent[slash - path] = 0;
		ramfile_t *dir = find_node(parent);
		if (!dir || !S_ISDIR(dir->mode))
			return 0;
		leaf = slash + 1;
	}
	return *leaf && strlen(leaf) <= 255 && !strchr(leaf, '/') &&
	    strcmp(leaf, ".") && strcmp(leaf, "..");
}

static ramfile_t *
find_node(const char *path)
{
	for (ramfile_t *f = nodes; f < nodes + NODE_COUNT; f++)
		if (!strcmp(f->name, path))
			return f;
	return NULL;
}

static timespec32_t
now(void)
{
	return (timespec32_t){ .tv_sec = gethrestime_sec() };
}

/* Only direct children change the watched directory. Writing an
 * existing file changes that file alone. */
static void
entry_changed(const char *path)
{
	if (!have_tmp || strncmp(path, TEMP, sizeof (TEMP) - 1) ||
	    strchr(path + sizeof (TEMP) - 1, '/'))
		return;
	ramfile_t *dir = find_node("/tmp");
	dir->mtime = dir->ctime = now();
	port_file_changed("/tmp", FILE_MODIFIED);
}

int
ram_touch(ramfile_t *f, uint32_t addr)
{
	timespec32_t stamp = now();
	timespec32_t times[2] = { stamp, stamp };
	if (addr && curproc->p_model == DATAMODEL_LP64) {
		timespec_t wide[2];
		if (copyin((void *)(uintptr_t)addr, wide, sizeof (wide)))
			return EFAULT;
		for (unsigned i = 0; i < 2; i++) {
			long ns = wide[i].tv_nsec;
			if (ns != UTIME_OMIT && ns != UTIME_NOW) {
				if (ns < 0 || ns >= NANOSEC)
					return EINVAL;
				if (wide[i].tv_sec < INT32_MIN || wide[i].tv_sec > INT32_MAX)
					return EOVERFLOW;
			}
			times[i] = (timespec32_t){ wide[i].tv_sec, ns };
		}
	} else if (addr && copyin((void *)(uintptr_t)addr, times, sizeof (times))) {
		return EFAULT;
	}
	for (unsigned i = 0; i < 2; i++) {
		long ns = times[i].tv_nsec;
		if (ns == UTIME_NOW)
			times[i] = stamp;
		else if (ns != UTIME_OMIT && (ns < 0 || ns >= NANOSEC))
			return EINVAL;
	}
	if (times[0].tv_nsec != UTIME_OMIT)
		f->atime = times[0];
	if (times[1].tv_nsec != UTIME_OMIT) {
		f->mtime = times[1];
		port_file_changed(f->name, FILE_MODIFIED);
	}
	if (times[0].tv_nsec != UTIME_OMIT || times[1].tv_nsec != UTIME_OMIT)
		f->ctime = stamp;
	return 0;
}

int
ram_open(const char *name, int flags, int mode, ramfile_t **handle)
{
	if (curproc->p_cred->cr_uid && (repository_path(name) || !strcmp(name, RCTL_CONFIG) ||
	    !strcmp(name, CRON_LOG) ||
	    ((runtime_file(name) || image_path(name) || accounting_path(name)) &&
	    (flags & (O_CREAT | O_TRUNC | O_ACCMODE)))))
		return EACCES;
	ramfile_t *f = find_node(name);
	if (f && runtime_file(name) && boot_mode_access(f->uid, f->gid, f->mode, 4, 1))
		return EACCES;
	if ((flags & O_SEARCH) || (f && S_ISDIR(f->mode) &&
	    !(flags & ~(O_DIRECTORY | O_CLOEXEC | O_LARGEFILE | O_NDELAY | O_NONBLOCK)))) {
		if ((flags & O_SEARCH) &&
		    (flags & ~(O_SEARCH | O_CLOEXEC | O_DIRECTORY | O_LARGEFILE)))
			return EINVAL;
		if (!f)
			return ENOENT;
		if (!S_ISDIR(f->mode))
			return ENOTDIR;
		if (curproc->p_cred->cr_uid)
			return EACCES;
		f->refs++;
		*handle = f;
		return 0;
	}
	if (flags & ~(O_CREAT | O_EXCL | O_TRUNC | O_WRONLY | O_RDWR |
	    O_LARGEFILE | O_CLOEXEC | O_NOFOLLOW | O_APPEND | O_NONBLOCK) || (flags & O_ACCMODE) == 3 ||
	    ((flags & O_TRUNC) && !(flags & O_ACCMODE)))
		return EINVAL;
	if (!f) {
		if (!(flags & O_CREAT))
			return ENOENT;
		for (f = nodes; f < nodes + NODE_COUNT; f++)
			if (!f->refs && !f->name[0])
				break;
		if (f == nodes + NODE_COUNT)
			return ENOSPC;
		f->atime = f->mtime = f->ctime = now();
		f->dev = ram_device(name);
		/* Keep the creation limit across rename and unlink. */
		f->limit = !strncmp(name, VARTMP, sizeof (VARTMP) - 1) ?
		    STAGING_LIMIT : FILE_LIMIT;
		f->uid = curproc->p_cred->cr_uid;
		f->gid = curproc->p_cred->cr_gid;
		f->mode = S_IFREG | (mode & 0777 & ~PTOU(curproc)->u_cmask);
		bcopy(name, f->name, strlen(name) + 1);
		f->size = f->contiguous = 0;
		entry_changed(name);
	} else if ((flags & O_CREAT) && (flags & O_EXCL)) {
		return EEXIST;
	}
	if (S_ISDIR(f->mode))
		return EISDIR;
	if (S_ISFIFO(f->mode)) {
		if (curproc->p_cred->cr_uid && curproc->p_cred->cr_uid != f->uid)
			return EACCES;
	} else if (flags & O_TRUNC) {
		resize(f, 0);
		f->mtime = f->ctime = now();
		port_file_changed(f->name, FILE_MODIFIED | FILE_TRUNC);
	}
	f->refs++;
	*handle = f;
	return 0;
}

/* The archive stays read-only. Allow cron to own one volatile FIFO
 * without exposing its configuration directory to regular-file writes. */
int
ram_mkfifo(const char *path, int mode)
{
	if ((mode & S_IFMT) != S_IFIFO)
		return ENOTSUP;
	if (!strcmp(path, CRON_FIFO)) {
		if (curproc->p_cred->cr_uid)
			return EACCES;
	} else if (!ram_path(path) || (!temp_prefix(path) && !runtime_file(path))) {
		return EROFS;
	}
	ramfile_t *f;
	int err = ram_open(path, O_CREAT | O_EXCL, mode, &f);
	if (err)
		return err;
	f->mode = S_IFIFO | (f->mode & 0777);
	ram_close(f);
	return 0;
}

void
ram_close(ramfile_t *f)
{
	if (--f->refs == 0 && !f->name[0])
		resize(f, 0);
}

int
ram_chmod(ramfile_t *f, uint32_t mode)
{
	if (!f)
		return EROFS;
	if (curproc->p_cred->cr_uid)
		return EPERM;
	if (mode & 07000)
		return ENOTSUP;
	f->mode = (f->mode & S_IFMT) | (mode & 0777);
	return 0;
}

int
ram_setattr(const char *name, int call, uint32_t a, uint32_t b)
{
	int run = runtime_file(name);
	if (run) {
		int error = runtime_lookup(name);
		if (error)
			return error;
	} else if (!ram_path(name)) {
		return EROFS;
	}
	if (curproc->p_cred->cr_uid)
		return EPERM;
	if (call == SYS_mkdir) {
		if (ram_mounted(name))
			return EEXIST;
		const char *base = temp_prefix(name);
		if (!base)
			base = VOLATILE;
		if (!run && strcmp(name, IMGADM) && strcmp(name, IMAGES) &&
		    (strncmp(name, base, strlen(base)) ||
		    strchr(name + strlen(base), '/')))
			return ENOTSUP;
		ramfile_t *dir;
		int err = ram_open(name, O_CREAT | O_EXCL, a, &dir);
		if (err)
			return err;
		dir->mode = S_IFDIR | (dir->mode & 0777);
		ram_close(dir);
		return 0;
	}
	ramfile_t *f = find_node(name);
	if (!f)
		return ENOENT;
	if (call == SYS_utimesys)
		return ram_touch(f, a);
	if (call == SYS_chmod)
		return ram_chmod(f, a);
	return ram_chown(f, a, b);
}

int
ram_chown(ramfile_t *f, uint32_t a, uint32_t b)
{
	if (!f)
		return EROFS;
	if (curproc->p_cred->cr_uid)
		return EPERM;
	if ((a != UINT32_MAX && a > MAXUID) || (b != UINT32_MAX && b > MAXUID))
		return EINVAL;
	if (a != UINT32_MAX)
		f->uid = a;
	if (b != UINT32_MAX)
		f->gid = b;
	f->ctime = now();
	return 0;
}

static const char *
child_name(const char *parent, const char *path)
{
	size_t len = strlen(parent);
	if (strncmp(path, parent, len) || path[len] != '/')
		return NULL;
	const char *leaf = path + len + 1;
	return strchr(leaf, '/') ? NULL : leaf;
}

int
ram_rmdir(const char *path)
{
	if (!ram_path(path))
		return EROFS;
	if (ram_mounted(path) || (zpl_mounted() && !strcmp(path, IMGADM)))
		return EBUSY;
	if ((runtime_file(path) || image_path(path)) && curproc->p_cred->cr_uid)
		return EACCES;
	ramfile_t *dir = find_node(path);
	if (!dir)
		return ENOENT;
	if (!S_ISDIR(dir->mode))
		return ENOTDIR;
	for (unsigned i = 0; i < NODE_COUNT; i++)
		if (child_name(path, nodes[i].name))
			return ENOTEMPTY;
	entry_changed(path);
	remove_name(dir);
	return 0;
}

/* Directory offsets are stable node slots, even as names are removed. */
int
ram_entries(const char *path, ino_t ino, size_t *pos, uint32_t addr, unsigned len, int wide)
{
	int cache = zpl_mounted() && !strcmp(path, IMGADM);
	while (*pos < NODE_COUNT + 2) {
		unsigned i = *pos;
		const char *name = i == 0 ? "." : i == 1 ? ".." :
		    child_name(path, nodes[i - 2].name);
		if (!name || (cache && !strcmp(name, "images"))) {
			(*pos)++;
			continue;
		}
		int n = emit_entry(i == 0 ? ino : i == 1 ? 2 : i - 1, i + 1,
		    name, strlen(name), addr, len, wide);
		if (n > 0)
			(*pos)++;
		return n;
	}
	if (cache && *pos == NODE_COUNT + 2 && !zpl_prefix(ZPL_IMAGES)) {
		struct stat64_32 st;
		int err = zpl_stat(ZPL_IMAGES, &st);
		if (err)
			return err == ENOENT ? 0 : -err;
		int n = emit_entry(st.st_ino, *pos + 1, "images", 6, addr, len, wide);
		if (n > 0)
			(*pos)++;
		return n;
	}
	return 0;
}

int
ram_remove(const char *path, const char *dest)
{
	if (!strcmp(path, CRON_FIFO) || (dest && !strcmp(dest, CRON_FIFO))) {
		if (dest || curproc->p_cred->cr_uid)
			return EACCES;
		if (!find_node(path))
			return ENOENT;
	}
	if (!ram_path(path) || (dest && !ram_path(dest)))
		return EROFS;
	if (dest && ram_device(path) != ram_device(dest))
		return EXDEV;
	if (!strcmp(path, CRON_LOG) || (dest && !strcmp(dest, CRON_LOG)))
		return EROFS;
	if (!strcmp(path, RCTL_CONFIG) || (dest && !strcmp(dest, RCTL_CONFIG)))
		return EROFS;
	if ((runtime_file(path) || repository_path(path) || accounting_path(path) || image_path(path) ||
	    (dest && (repository_path(dest) || accounting_path(dest) || image_path(dest)))) &&
	    curproc->p_cred->cr_uid)
		return EACCES;
	ramfile_t *f = find_node(path);
	if (!f)
		return ENOENT;
	if (S_ISDIR(f->mode))
		return EISDIR;
	if (dest) {
		if (S_ISLNK(f->mode))
			return ENOTSUP;
		ramfile_t *old = find_node(dest);
		if (old && S_ISDIR(old->mode))
			return EISDIR;
		if (old == f)
			return 0;
		port_file_changed(f->name, FILE_RENAME_FROM);
		if (old) {
			port_file_changed(old->name, FILE_RENAME_TO);
			remove_name(old);
		}
		entry_changed(f->name);
		entry_changed(dest);
		bcopy(dest, f->name, strlen(dest) + 1);
	} else {
		port_file_changed(f->name, FILE_DELETE);
		entry_changed(f->name);
		remove_name(f);
	}
	return 0;
}

static int
transfer(ramfile_t *f, int writing, size_t *off, uint32_t ptr, size_t len, char *dst)
{
	static const uint8_t zero[CHUNK_SIZE];
	if (!len || (!writing && *off >= f->size))
		return 0;
	if (writing && (*off >= f->limit || len > f->limit - *off))
		return -EFBIG;
	if (!writing && len > f->size - *off)
		len = f->size - *off;
	if ((uint64_t)ptr + len > (1ULL << 32))
		return -EFAULT;
	size_t done = 0;
	while (done < len) {
		unsigned idx = *off / CHUNK_SIZE, within = *off % CHUNK_SIZE;
		size_t n = MIN(len - done, CHUNK_SIZE - within);
		uint8_t **table = chunk_table(f, idx / CHUNKS, writing);
		if (!table && writing)
			return done ? (int)done : -ENOSPC;
		uint8_t *chunk = table ? table[idx % CHUNKS] : NULL;
		if (writing) {
			if (!chunk) {
				chunk = vmem_alloc(heap_arena, CHUNK_SIZE, VM_NOSLEEP);
				if (!chunk)
					return done ? (int)done : -ENOSPC;
				bzero(chunk, CHUNK_SIZE);
				table[idx % CHUNKS] = chunk;
			}
			for (size_t i = 0; i < n; i++) {
				int byte = load8(ptr + done);
				if (byte < 0)
					return done ? (int)done : -EFAULT;
				if (!done)
					f->mtime = f->ctime = now();
				chunk[within + i] = byte;
				done++;
				(*off)++;
				if (*off > f->size)
					f->size = *off;
			}
		} else {
			const uint8_t *src = chunk ? chunk : zero;
			if (dst)
				bcopy(src + within, dst + done, n);
			else if (copyout(src + within, (void *)(uintptr_t)(ptr + done), n))
				return done ? (int)done : -EFAULT;
			done += n;
			*off += n;
		}
	}
	return done;
}

int
ram_io(ramfile_t *f, int writing, size_t *off, uint32_t ptr, size_t len)
{
	size_t start = *off;
	int n = transfer(f, writing, off, ptr, len, NULL);
	if (writing && n > 0) {
		if (start <= f->contiguous && *off > f->contiguous)
			f->contiguous = *off;
		port_file_changed(f->name, FILE_MODIFIED);
	}
	return n;
}

/* Count progress on large staged files only. A dup or rewind shares
 * the same high-water mark. Holes and failed reads earn no credit. */
static uint64_t staged;

__attribute__((export_name("stageBytes")))
double
stage_bytes(void)
{
	return (double)staged;
}

int
ram_read(ramfile_t *f, size_t *off, uint32_t ptr, size_t len, size_t *through)
{
	size_t start = *off;
	int n = transfer(f, 0, off, ptr, len, NULL);
	if (n > 0 && f->limit == STAGING_LIMIT && f->contiguous >= 64 * 1024 * 1024 &&
	    start <= *through && *through < f->contiguous && *off > *through) {
		size_t end = MIN(*off, f->contiguous);
		staged += end - *through;
		*through = end;
	}
	return n;
}

int
ram_copy(ramfile_t *f, size_t *off, void *dst, size_t len)
{
	return transfer(f, 0, off, 0, len, dst);
}

int
ram_stat(const char *name, ramfile_t *f, struct stat64_32 *st)
{
	if (!f && !(f = find_node(name)))
		return ENOENT;
	bzero(st, sizeof (*st));
	st->st_dev = f->dev;
	st->st_ino = 1 + (f - nodes);
	st->st_mode = f->mode;
	st->st_uid = f->uid;
	st->st_gid = f->gid;
	st->st_atim = f->atime;
	st->st_mtim = f->mtime;
	st->st_ctim = f->ctime;
	st->st_size = f->size;
	st->st_nlink = f->name[0] != 0;
	st->st_blksize = 4096;
	st->st_blocks = (f->size + 511) / 512;
	bcopy("tmpfs", st->st_fstype, 6);
	return 0;
}

/* Publish the writable database only after the entire UFS snapshot is in RAM.
 * Existing descriptions still point at their immutable archive inodes. */
int
ram_enable_repository(void)
{
	if (curproc->p_cred->cr_uid)
		return EPERM;
	if (repository_enabled)
		return 0;
	char path[] = REPOSITORY;
	int fd = boot_open_volume(path, ROOT_FS);
	if (fd < 0)
		return ENOENT;
	struct bootstat st;
	int error = EIO;
	if (bufs_ops.fsw_fstat(fd, &st) || st.st_mode != S_IFREG ||
	    st.st_size <= 0 || st.st_size > FILE_LIMIT)
		goto done;
	ramfile_t *f;
	error = ram_open(REPOSITORY, O_CREAT | O_EXCL, 0600, &f);
	if (error)
		goto done;
	while (f->size < st.st_size) {
		size_t n = MIN(CHUNK_SIZE, st.st_size - f->size);
		uint8_t *chunk = vmem_alloc(heap_arena, CHUNK_SIZE, VM_NOSLEEP);
		if (!chunk) {
			error = ENOSPC;
			break;
		}
		f->chunk[f->size / CHUNK_SIZE] = chunk;
		bzero(chunk, CHUNK_SIZE);
		if (bufs_ops.fsw_read(fd, (char *)chunk, n) != n) {
			error = EIO;
			break;
		}
		f->size += n;
	}
	if (error)
		remove_name(f);
	else
		repository_enabled = 1;
	ram_close(f);
done:
	bufs_ops.fsw_close(fd);
	return error;
}

/* Report the writable tree from the same node pool and kernel heap that
 * back writes. Guest statvfs uses three different record layouts. */
int
ram_statfs(uint32_t buf, unsigned dev, int wide)
{
	size_t free = vmem_size(heap_arena, VMEM_FREE) / CHUNK_SIZE;
	size_t blocks = free, slots = 0;
	for (ramfile_t *f = nodes; f < nodes + NODE_COUNT; f++) {
		if (!f->name[0] && !f->refs)
			slots++;
		else
			for (unsigned g = 0; g < f->limit / FILE_LIMIT; g++) {
				uint8_t **table = chunk_table(f, g, 0);
				if (table)
					for (unsigned i = 0; i < CHUNKS; i++)
						blocks += table[i] != NULL;
			}
	}
#define RAM_STAT { .f_bsize = CHUNK_SIZE, .f_frsize = CHUNK_SIZE, \
	.f_blocks = blocks, .f_bfree = free, .f_bavail = free, \
	.f_files = NODE_COUNT, .f_ffree = slots, .f_favail = slots, \
	.f_fsid = dev, .f_basetype = "tmpfs", .f_namemax = 255 }
	void *dst = (void *)(uintptr_t)buf;
	if (curproc->p_model == DATAMODEL_LP64) {
		statvfs_t native = RAM_STAT;
		return -copyout(&native, dst, sizeof (native));
	}
	if (wide) {
		statvfs64_32_t large = RAM_STAT;
		return -copyout(&large, dst, sizeof (large));
	}
	statvfs32_t small = RAM_STAT;
#undef RAM_STAT
	return -copyout(&small, dst, sizeof (small));
}
