/* One early process. Snapshot the metadata before closing a boot_ufs
 * descriptor, since a close can invalidate the entire boot inode cache. */
#include <sys/param.h>
#include <sys/sysmacros.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <sys/filep.h>
#include <sys/bootvfs.h>
#include <sys/pathname.h>
#include <sys/stat.h>
#include <sys/proc.h>
#include <sys/fcntl.h>
#include <sys/unistd.h>
#include <sys/acl.h>
#include <sys/fdsync.h>
#include <sys/syscall.h>
#include <sys/errno.h>
#include "ramfile.h"
#include "lofi.h"
#include "disk.h"
#include "zfs.h"
#include "datalink.h"
#include <sys/socket.h>
#include <netinet/in.h>
#include "loopback.h"
#include "tcp.h"
#include "counter.h"
#include "devpoll.h"
#include "kstats.h"
#include "procfs.h"
#include "sessions.h"
#include "evchannel.h"
#include <sys/poll.h>
#include "volume.h"
#include "zpl.h"
#include "host.h"
#include "console.h"
#include "contracts.h"
#include "pipe.h"
#include "doors.h"
#include "ports.h"

extern const char *boot_executable(void);
__attribute__((import_module("user"), import_name("random")))
extern int random_bytes(uint32_t, unsigned);
extern int console_input(uint32_t, unsigned);
extern int console_output(uint32_t, uint32_t);
extern int console_stat(const char *, struct stat64_32 *);
extern int console_ioctl(unsigned, uint32_t);
extern struct boot_fs_ops bufs_ops;
extern void unlock_file(const struct stat64_32 *, const struct description *);
extern int lock_file(const struct stat64_32 *, int, int, uint32_t, off64_t,
    const struct description *);
extern int boot_walk(pathname_t *, pathname_t *, struct inode **, int);

/* The extra init processes share the existing open-file pool. */
static struct description {
	char path[MAXPATHLEN];
	ramfile_t *ram;
	struct endpoint *endpoint;
	struct pipe_end *pipe;
	struct boot_door *door;
	struct event_queue *port;
	struct local_udp *udp;
	struct tcp_stream tcp;
	struct counter event;
	struct devpoll *devpoll;
	struct boot_channel *channel;
	size_t offset, staged;
	int access, refs, append, disk;
	struct stat64_32 st;
} pool[BOOT_NFDS * (BOOT_SHELL_CHILDREN + 1)], *files[BOOT_NFDS];
static int fdflags[BOOT_NFDS];

int
zpl_busy(const char *mount)
{
	for (unsigned i = 0; i < sizeof (pool) / sizeof (*pool); i++)
		if (pool[i].refs && (IS_ZPL(pool[i].st.st_dev) || pool[i].st.st_dev == ZPL_DIR) &&
		    zpl_within(pool[i].path, mount))
			return 1;
	return zpl_cwd_busy(mount);
}

static struct description *
allocate_file(void)
{
	for (unsigned i = 0; i < sizeof (pool) / sizeof (*pool); i++)
		if (!pool[i].refs) {
			bzero(&pool[i], sizeof (pool[i]));
			return &pool[i];
		}
	return NULL;
}

static void
close_file(unsigned fd)
{
	struct description *f = files[fd];
	if (f->pipe) {
		cancel_pipe_wait(fd);
		forget_pipe_fd(fd);
	}
	if (f->port) {
		/* Inherited ports share user events, but never file pointers. */
		unsigned i;
		for (i = 0; i < BOOT_NFDS; i++)
			if (i != fd && files[i] == f)
				break;
		if (i == BOOT_NFDS)
			forget_port_files(f->port);
	}
	unlock_file(&f->st, NULL);
	if (--f->refs == 0) {
		if (S_ISREG(f->st.st_mode))
			unlock_file(&f->st, f);
		evchannel_close(&f->channel);
		if (f->devpoll)
			devpoll_close(f->devpoll);
		if (is_counter(&f->st) || f->pipe || f->tcp.peer.sin_family)
			devpoll_forget(f);
		if (f->ram)
			ram_close(f->ram);
		boot_ct_close(f->endpoint);
		if (f->door)
			boot_door_close(f->door);
		if (f->port)
			close_port(f->port);
		if (f->pipe && f->ram)
			fifo_close(f->pipe, f->access);
		else if (f->pipe)
			pipe_close(f->pipe);
		tcp_close(&f->tcp);
		if (f->udp)
			udp_close(f->udp);
	}
	files[fd] = NULL;
	fdflags[fd] = 0;
}

void
console_init(void)
{
	extern void reset_console(void);
	reset_console();
	for (int fd = 0; fd < 3; fd++) {
		const char *name = terminal_name();
		files[fd] = allocate_file();
		files[fd]->refs = 1;
		bcopy(name, files[fd]->path, strlen(name) + 1);
		console_stat(name, &files[fd]->st);
		files[fd]->access = fd ? O_WRONLY : O_RDONLY;
	}
}

static int
lookup(char *name, struct stat64_32 *st, int follow)
{
	if (zpl_path(name))
		return zpl_stat(name, st);
	if (procfs_path(name))
		return procfs_stat(name, st);
	/* Walk the resolved *at input, keeping scratch space for symlinks. */
	char input[MAXPATHLEN];
	size_t len = strlcpy(input, name, sizeof (input));
	if (len >= sizeof (input))
		return ENAMETOOLONG;
	pathname_t in = { .pn_path = input, .pn_buf = input,
	    .pn_bufsize = sizeof (input), .pn_pathlen = len };
	pathname_t out = { .pn_buf = name, .pn_bufsize = MAXPATHLEN };
	struct inode *ip;
	int error = boot_walk(&in, &out, &ip, follow);
	if (error)
		return error;
	bzero(st, sizeof (*st));
	st->st_dev = boot_volume(name);
	st->st_ino = ip->i_number;
	st->st_mode = ip->i_mode;
	st->st_nlink = ip->i_nlink;
	st->st_uid = ip->i_uid;
	st->st_gid = ip->i_gid;
	st->st_size = !strcmp(name, BOOT_MNTTAB) ? mount_table_size() : ip->i_size;
	st->st_blocks = ip->i_blocks;
	st->st_blksize = 4096;
	st->st_atim.tv_sec = ip->i_atime.tv_sec;
	st->st_mtim.tv_sec = ip->i_mtime.tv_sec;
	st->st_ctim.tv_sec = ip->i_ctime.tv_sec;
	bcopy("ufs", st->st_fstype, 4);
	return 0;
}

static int
valid(unsigned fd)
{
	return fd < BOOT_NFDS && files[fd] != NULL;
}

/* The writer owns the pool while receiving. Never recurse through
 * mounted ZPL. An empty pipe returns EAGAIN to the scheduler. */
int
boot_zfs_input(uint64_t fd, void *dst, size_t limit)
{
	if (fd >= BOOT_NFDS || !valid(fd))
		return -EBADF;
	struct description *file = files[fd];
	if ((file->access & O_ACCMODE) == O_WRONLY)
		return -EBADF;
	if (file->pipe)
		return pipe_copy(file->pipe, dst, limit);
	struct stat64_32 st;
	if (!file->ram || ram_stat(NULL, file->ram, &st) || !S_ISREG(st.st_mode))
		return -ENOTSUP;
	return ram_copy(file->ram, &file->offset, dst, limit);
}

struct devpoll *
fd_devpoll(unsigned fd)
{
	return valid(fd) ? files[fd]->devpoll : NULL;
}

int
devpoll_source(unsigned fd, unsigned events, struct description **out)
{
	if (!valid(fd))
		return -EBADF;
	if (!files[fd]->tcp.peer.sin_family && !files[fd]->pipe &&
	    ((events & POLLOUT) || !is_counter(&files[fd]->st)))
		return -ENOTSUP;
	*out = files[fd];
	return 0;
}

int
watched_socket(struct description *f, int streams)
{
	return f->tcp.peer.sin_family && (local_tcp_listener(f->tcp.local) ||
	    (streams && f->tcp.local && f->tcp.peer.sin_port));
}

unsigned
devpoll_events(struct description *f, unsigned mask, uint64_t *generation, int *remote)
{
	if (f->tcp.peer.sin_family) {
		*generation = 0;
		*remote |= f->tcp.id != 0;
		int events = tcp_events(&f->tcp);
		return events & POLLHUP ? events | POLLRDHUP | POLLIN : events;
	}
	if (f->pipe) {
		*generation = pipe_generation(f->pipe, mask);
		unsigned events = pipe_ready(f->pipe);
		return events & POLLHUP ? events | POLLRDHUP | POLLIN : events;
	}
	*generation = f->event.generation;
	return f->event.value ? POLLIN : 0;
}

__attribute__((export_name("diskFd")))
int
disk_fd(unsigned fd)
{
	return valid(fd) && files[fd]->disk;
}

__attribute__((export_name("consoleFd")))
int
console_fd(unsigned fd)
{
	return valid(fd) && S_ISCHR(files[fd]->st.st_mode) && files[fd]->st.st_rdev == terminal_device(curproc);
}

extern int console_events(void);

__attribute__((export_name("fifoPoll")))
int
fifo_poll(uint32_t addr, unsigned count)
{
	struct pollfd p;
	return count == 1 && !copyin((void *)(uintptr_t)addr, &p, sizeof (p)) &&
	    valid(p.fd) && files[p.fd]->ram && files[p.fd]->pipe;
}

/* A worker retries the complete poll list when Wisp signals activity. */
__attribute__((export_name("pollFiles")))
int
poll_files(uint32_t addr, unsigned count, int timed)
{
	if (count > BOOT_NFDS)
		return -EINVAL;
	struct pollfd list[BOOT_NFDS];
	unsigned bytes = sizeof (list[0]) * count;
	if (copyin((void *)(uintptr_t)addr, list, bytes))
		return -EFAULT;
	int ready = 0, stream = 0;
	for (unsigned i = 0; i < count; i++) {
		struct pollfd *p = &list[i];
		p->revents = 0;
		if (p->fd < 0)
			continue;
		if (!valid(p->fd)) {
			p->revents = POLLNVAL;
		} else {
			struct description *f = files[p->fd];
			int events = POLLIN | POLLRDNORM | POLLOUT;
			if (f->pipe) {
				events = pipe_ready(f->pipe);
			} else if (f->tcp.peer.sin_family) {
				stream |= f->tcp.id != 0;
				events = tcp_events(&f->tcp);
			} else if (f->udp) {
				if (!udp_ready(f->udp))
					events &= ~(POLLIN | POLLRDNORM);
			} else if (is_counter(&f->st)) {
				if (!f->event.value)
					events &= ~(POLLIN | POLLRDNORM);
				if (f->event.value == UINT64_MAX - 1)
					events &= ~POLLOUT;
			} else if (S_ISCHR(f->st.st_mode) && f->st.st_rdev == BOOT_RANDOM) {
				events = POLLIN | POLLRDNORM;
			} else if (console_fd(p->fd)) {
				events = console_events();
				if (!timed && count == 1 && p->fd == 0 &&
				    (p->events & (POLLIN | POLLRDNORM)) &&
				    !(p->events & events))
					return -EAGAIN;
			} else if (!f->disk && !S_ISREG(f->st.st_mode) &&
			    !(S_ISCHR(f->st.st_mode) && (f->st.st_rdev == 2 || f->st.st_rdev == BOOT_ZERO))) {
				return -ENOTSUP;
			}
			p->revents = (p->events | POLLHUP | POLLERR) & events;
		}
		if (p->revents)
			ready++;
	}
	if (copyout(list, (void *)(uintptr_t)addr, bytes))
		return -EFAULT;
	if (!ready && stream)
		return TCP_WAIT;
	return ready || timed ? ready : -ENOTSUP;
}

struct boot_door *
fd_door(unsigned fd)
{
	return valid(fd) ? files[fd]->door : NULL;
}

__attribute__((export_name("blockingPipe")))
int
blocking_pipe(unsigned fd)
{
	return valid(fd) && files[fd]->pipe &&
	    !(files[fd]->access & (O_NONBLOCK | O_NDELAY));
}

struct pipe_end *
fd_pipe(unsigned fd)
{
	return valid(fd) ? files[fd]->pipe : NULL;
}

struct event_queue *
fd_port(unsigned fd)
{
	return valid(fd) ? files[fd]->port : NULL;
}

static int
new_special_fd(void)
{
	unsigned fd = 0;
	while (valid(fd))
		fd++;
	if (fd == BOOT_NFDS)
		return -EMFILE;
	struct description *f = allocate_file();
	if (!f)
		return -ENFILE;
	f->refs = 1;
	files[fd] = f;
	return fd;
}

/* libsocket passes two already-open AF_UNIX sockets to so_socketpair. */
static int
local_stream(struct description *f)
{
	return S_ISSOCK(f->st.st_mode) && !f->udp && !f->tcp.peer.sin_family;
}

static int
pair_option(struct pipe_end *end, int op, unsigned level, unsigned opt,
    uint32_t ptr, uint32_t len)
{
	if (level != SOL_SOCKET || (opt != SO_SNDBUF && opt != SO_RCVBUF))
		return -ENOPROTOOPT;
	int send = opt == SO_SNDBUF, bytes;
	if (op == SYS_getsockopt) {
		bytes = pipe_buffer(end, send, 0);
		return tcp_result(&bytes, sizeof (bytes), ptr, len);
	}
	if (len != sizeof (bytes))
		return -EINVAL;
	if (copyin((void *)(uintptr_t)ptr, &bytes, sizeof (bytes)))
		return -EFAULT;
	return bytes > 0 ? pipe_buffer(end, send, bytes) : -EINVAL;
}

static int
connect_pair(uint32_t addr)
{
	int pair[2];
	if (copyin((void *)(uintptr_t)addr, pair, sizeof (pair)))
		return -EFAULT;
	if (!valid(pair[0]) || !valid(pair[1]))
		return -EBADF;
	struct description *a = files[pair[0]], *b = files[pair[1]];
	if (!local_stream(a) || !local_stream(b))
		return -ENOTSOCK;
	if (a == b)
		return -EINVAL;
	if (a->pipe || b->pipe)
		return -EISCONN;
	a->pipe = pipe_pair(1);
	if (!a->pipe)
		return -ENOBUFS;
	b->pipe = pipe_peer(a->pipe);
	return 0;
}

__attribute__((export_name("blockingAccept")))
int
blocking_accept(unsigned fd)
{
	return valid(fd) && local_tcp_listener(files[fd]->tcp.local) &&
	    !(files[fd]->access & (O_NONBLOCK | O_NDELAY));
}

static int
stream_call(struct description *f, int op, uint32_t b, uint32_t c, uint32_t d, uint32_t e)
{
	int rc = tcp_call(&f->tcp, &f->access, op, b, c, d, e);
	if (op == SYS_recv || op == SYS_read || op == SYS_send ||
	    op == SYS_write || op == SYS_writev)
		devpoll_consumed(f);
	return rc;
}

__attribute__((export_name("socketCall")))
int
socket_call(int op, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t g)
{
	if (op == SYS_so_socketpair)
		return connect_pair(a);
	if (op != SYS_so_socket) {
		if (!valid(a))
			return -EBADF;
		if (op == SYS_accept && files[a]->tcp.peer.sin_family) {
			if (e & ~(SOCK_NONBLOCK | SOCK_NDELAY | SOCK_CLOEXEC | SOCK_CLOFORK))
				return -EINVAL;
			int fd = socket_call(SYS_so_socket, AF_INET, SOCK_STREAM | e, 0, 0, 0, 0);
			if (fd < 0)
				return fd;
			int err = local_tcp_accept(&files[a]->tcp, &files[fd]->tcp, b, c);
			if (err)
				close_file(fd);
			devpoll_consumed(files[a]);
			return err ? err : fd;
		}
		if (files[a]->tcp.peer.sin_family)
			return stream_call(files[a], op, b, c, d, e);
		if (local_stream(files[a])) {
			if (!files[a]->pipe)
				return -ENOTCONN;
			if (op == SYS_getsockopt || op == SYS_setsockopt)
				return pair_option(files[a]->pipe, op, b, c, d, e);
			if ((op != SYS_send && op != SYS_recv) ||
			    (d & ~(MSG_DONTWAIT | (op == SYS_send ? MSG_NOSIGNAL : 0))))
				return -ENOTSUP;
			return pipe_io(files[a]->pipe, op == SYS_send, b, c);
		}
		return files[a]->udp ? udp_call(files[a]->udp, op, b, c, d, e, g) : -ENOTSOCK;
	}
	if (a != AF_INET && a != AF_INET6 && a != AF_UNIX)
		return -EAFNOSUPPORT;
	int tcp = a == AF_INET && (b & SOCK_TYPE_MASK) == SOCK_STREAM;
	int raw = (b & SOCK_TYPE_MASK) == SOCK_RAW;
	if (raw) {
		if (d || !((a == AF_INET && c == IPPROTO_ICMP) ||
		    (a == AF_INET6 && c == IPPROTO_ICMPV6)))
			return -EPROTONOSUPPORT;
	} else if (tcp) {
		if (d || (c && c != IPPROTO_TCP))
			return -EPROTONOSUPPORT;
	} else if (a == AF_UNIX) {
		if ((b & SOCK_TYPE_MASK) != SOCK_STREAM || c || d)
			return -EPROTONOSUPPORT;
	} else if ((b & SOCK_TYPE_MASK) != SOCK_DGRAM || (c && c != IPPROTO_UDP) || d)
		return -EPROTONOSUPPORT;
	if (b & ~(SOCK_TYPE_MASK | SOCK_NONBLOCK | SOCK_NDELAY | SOCK_CLOEXEC | SOCK_CLOFORK))
		return -EINVAL;
	int fd = new_special_fd();
	if (fd < 0)
		return fd;
	struct description *f = files[fd];
	if (tcp)
		f->tcp.peer.sin_family = AF_INET;
	else if (a != AF_UNIX && !(f->udp = udp_open(a, raw))) {
		close_file(fd);
		return -ENOBUFS;
	}
	f->st.st_mode = S_IFSOCK | 0600;
	f->st.st_dev = 9;
	f->st.st_nlink = 1;
	f->access = O_RDWR | (b & SOCK_NONBLOCK ? O_NONBLOCK : 0) |
	    (b & SOCK_NDELAY ? O_NDELAY : 0);
	fdflags[fd] = (b & SOCK_CLOEXEC ? FD_CLOEXEC : 0) |
	    (b & SOCK_CLOFORK ? FD_CLOFORK : 0);
	return fd;
}

int
new_port_fd(struct event_queue *q, unsigned id)
{
	int fd = new_special_fd();
	if (fd >= 0) {
		struct description *f = files[fd];
		f->port = q;
		f->st.st_mode = S_IFPORT | 0600;
		f->st.st_dev = 7;
		f->st.st_ino = id;
		f->st.st_nlink = 1;
		bcopy("portfs", f->st.st_fstype, 7);
	}
	return fd;
}

int
new_door_fd(struct boot_door *door)
{
	int fd = new_special_fd();
	if (fd >= 0) {
		struct description *f = files[fd];
		f->door = door;
		f->access = O_RDWR;
		door_stat(door, &f->st);
		fdflags[fd] = FD_CLOEXEC;
	}
	return fd;
}

static int
make_pair(uint32_t addr, unsigned flags)
{
	if (flags & ~(O_NONBLOCK | O_CLOEXEC | O_CLOFORK))
		return -EINVAL;
	int pair[2], count = 0;
	for (int i = 0; i < BOOT_NFDS && count < 2; i++)
		if (!valid(i))
			pair[count++] = i;
	if (count < 2)
		return -EMFILE;
	struct pipe_end *end = pipe_pair(0);
	if (!end)
		return -ENFILE;
	for (unsigned i = 0; i < 2; i++) {
		int fd = pair[i];
		struct description *f = files[fd] = allocate_file();
		f->refs = 1;
		f->pipe = end;
		end = pipe_peer(end);
		f->access = O_RDWR | (flags & O_NONBLOCK);
		f->st.st_mode = S_IFIFO | 0600;
		f->st.st_dev = 5;
		f->st.st_ino = pipe_inode(f->pipe);
		f->st.st_nlink = 1;
		f->st.st_blksize = PIPE_BUF;
		fdflags[fd] = (flags & O_CLOEXEC ? FD_CLOEXEC : 0) |
		    (flags & O_CLOFORK ? FD_CLOFORK : 0);
	}
	if (copyout(pair, (void *)(uintptr_t)addr, sizeof (pair))) {
		close_file(pair[0]);
		close_file(pair[1]);
		return -EFAULT;
	}
	return 0;
}

int
tzsync_fd(unsigned fd)
{
	return valid(fd) && files[fd]->st.st_dev == SESSION_DEVICE &&
	    files[fd]->st.st_ino == TZSYNC_INO;
}

/* Reopening avoids keeping pointers into boot_ufs's shared inode cache. */
static int
read_ufs(unsigned fd, uint32_t buf, size_t count, size_t *position)
{
	if (files[fd]->st.st_dev == BOOT_PROCFS)
		return procfs_read(files[fd]->st.st_ino, position, buf, count);
	if (files[fd]->st.st_dev == SESSION_DEVICE)
		return session_read(tzsync_fd(fd), position, buf, count);
	char bytes[8192];
	if (!strcmp(files[fd]->path, BOOT_MNTTAB))
		return mount_table_read(position, buf, count);
	size_t off = *position;
	if (!count || off >= files[fd]->st.st_size)
		return 0;
	if (count > INT32_MAX)
		return -EINVAL;
	count = MIN(count, files[fd]->st.st_size - off);
	if ((uint64_t)buf + count > (1ULL << 32))
		return -EFAULT;
	int f = boot_open_volume(files[fd]->path, files[fd]->st.st_dev);
	if (f < 0)
		return -EIO;
	/* Bash sources a script with a single read sized from fstat. */
	int error = bufs_ops.fsw_lseek(f, off, 0) ? EIO : 0;
	size_t done = 0;
	while (!error && done < count) {
		ssize_t n = bufs_ops.fsw_read(f, bytes, MIN(count - done, sizeof (bytes)));
		if (n <= 0) {
			error = n < 0 ? EIO : 0;
			break;
		}
		if (copyout(bytes, (void *)(uintptr_t)(buf + done), n))
			error = EFAULT;
		else
			done += n;
	}
	bufs_ops.fsw_close(f);
	*position += done;
	return done ? (int)done : -error;
}

/* The PI's empty temporary directories expose the session's RAM files.
 * libc tmpfile(3C) uses /var/tmp even when TMPDIR points elsewhere. */
static const char *
temp_directory(const char *path)
{
	if (!strcmp(path, "/tmp") || !strcmp(path, "/tmp/"))
		return "/tmp";
	if (!strcmp(path, "/var/tmp") || !strcmp(path, "/var/tmp/"))
		return "/var/tmp";
	return NULL;
}

/* svc.startd joins a directory ending in / with /<service>.log.
 * Normalize separators before dispatch to the volatile tree. */
static int
copy_path(unsigned dir, uint32_t addr, char *path)
{
	int error = copyinstr((char *)(uintptr_t)addr, path, MAXPATHLEN, NULL);
	if (error)
		return error;
	char *dst = path;
	for (char *src = path; *src; src++)
		if (*src != '/' || dst == path || dst[-1] != '/')
			*dst++ = *src;
	*dst = 0;
	if (dst > path + 1 && dst[-1] == '/') {
		dst[-1] = 0;
		if (!ram_mounted(path))
			dst[-1] = '/';
	}
	if (*path == '/' || dir == AT_FDCWD)
		return boot_absolute(path);
	if (!valid(dir))
		return EBADF;
	struct description *base = files[dir];
	if (!S_ISDIR(base->st.st_mode))
		return ENOTDIR;
	if (base->ram) {
		/* An unlinked directory can be replaced at the same path. */
		struct stat64_32 st;
		if (ram_stat(base->path, NULL, &st) || st.st_ino != base->st.st_ino)
			return ENOENT;
	}
	return boot_relative(path, base->path);
}

int
boot_close_fd(unsigned fd)
{
	if (!valid(fd))
		return -EBADF;
	close_file(fd);
	return 0;
}

/* boot_ufs scans a directory from the beginning for every lookup.
 * Avoid repeating that scan for stat, pathconf and ACL queries on the
 * same immutable /usr files. Never cache a mutable or synthetic device,
 * an unresolved lookup, or an entry before /usr has mounted. */
static int
metadata(char *name, struct stat64_32 *st, int follow)
{
	if (boot_volume(name) != USR_FS)
		return lookup(name, st, follow);
	static struct entry {
		char path[128];
		struct stat64_32 st;
	} cache[1024];
	size_t len = strlen(name);
	if (len >= sizeof (cache[0].path))
		return lookup(name, st, follow);
	unsigned hash = 0;
	for (size_t i = 0; i < len; i++)
		hash = hash * 33 + (unsigned char)name[i];
	struct entry *e = &cache[hash % 1024];
	if ((!follow || !S_ISLNK(e->st.st_mode)) &&
	    !strcmp(name, e->path)) {
		*st = e->st;
		return 0;
	}
	char path[sizeof (e->path)];
	bcopy(name, path, len + 1);
	int error = lookup(name, st, follow);
	if (!error && st->st_dev == USR_FS && !strcmp(name, path)) {
		bcopy(path, e->path, len + 1);
		e->st = *st;
	}
	return error;
}

/* The boot reader exposes only mode bits. Use the four base entries
 * from illumos fs_fab_acl. No named principals or default ACLs. */
static int
mode_acl(const struct stat64_32 *st, unsigned cmd, int count, uint32_t buf)
{
	if (cmd == GETACLCNT)
		return MIN_ACL_ENTRIES;
	if (cmd != GETACL)
		return -ENOTSUP;
	if (count < 3)
		return -EINVAL;
	if (!buf)
		return -EFAULT;
	if (count < MIN_ACL_ENTRIES)
		return -ENOSPC;
	aclent_t entries[MIN_ACL_ENTRIES] = {
		{ USER_OBJ, st->st_uid, (st->st_mode >> 6) & 7 },
		{ GROUP_OBJ, st->st_gid, (st->st_mode >> 3) & 7 },
		{ CLASS_OBJ, (uid_t)-1, 7 },
		{ OTHER_OBJ, (uid_t)-1, st->st_mode & 7 }
	};
	int err = copyout(entries, (void *)(uintptr_t)buf, sizeof (entries));
	return err ? -err : MIN_ACL_ENTRIES;
}

/* Bound one read so the worker can yield between large requests. */
static int
zero_io(int write, uint32_t addr, uint32_t size)
{
	static const char zeros[65536];
	if (size > INT32_MAX)
		return -EINVAL;
	if (write)
		return size;
	size = MIN(size, sizeof (zeros));
	return copyout(zeros, (void *)(uintptr_t)addr, size) ? -EFAULT : (int)size;
}

__attribute__((export_name("fileCall")))
int
file_call(int call, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t high)
{
	char name[MAXPATHLEN], dest[MAXPATHLEN];
	struct stat64_32 st;
	int error;
	unsigned dir = AT_FDCWD, target_dir = AT_FDCWD;
	int effective = call == SYS_faccessat && (d & AT_EACCESS);
	/* Translate the *at ABI once, before path resolution. Immutable
	 * mounts are already local (_AT_TRIGGER). The SMF backup link
	 * has its own bounded lookup below. */
	switch (call) {
	case SYS_openat:
	case SYS_openat64:
		call = call == SYS_openat ? SYS_open : SYS_open64;
		break;
	case SYS_fstatat:
	case SYS_fstatat64:
		if (d & ~(AT_SYMLINK_NOFOLLOW | _AT_TRIGGER))
			return -EINVAL;
		if (call == SYS_fstatat)
			call = d & AT_SYMLINK_NOFOLLOW ? SYS_lstat : SYS_stat;
		else
			call = d & AT_SYMLINK_NOFOLLOW ? SYS_lstat64 : SYS_stat64;
		break;
	case SYS_mknodat:
		call = SYS_mknod;
		break;
	case SYS_mkdirat:
		call = SYS_mkdir;
		break;
	case SYS_linkat:
	case SYS_renameat:
		if (call == SYS_linkat && (high & ~AT_SYMLINK_FOLLOW))
			return -EINVAL;
		target_dir = c;
		c = d;
		call = call == SYS_linkat ? SYS_link : SYS_rename;
		break;
	case SYS_unlinkat:
		if (c & ~AT_REMOVEDIR)
			return -EINVAL;
		call = c ? SYS_rmdir : SYS_unlink;
		break;
	case SYS_faccessat:
		/* The bootstrap uses mode bits for both real and effective IDs. */
		if (d & ~AT_EACCESS)
			return -EINVAL;
		c &= ~010; /* clear legacy E_OK */
		call = SYS_access;
		break;
	case SYS_fchownat:
	case SYS_fchmodat:
		if ((call == SYS_fchownat ? high : d) & ~AT_SYMLINK_NOFOLLOW)
			return -EINVAL;
		call = call == SYS_fchownat ? SYS_chown : SYS_chmod;
		break;
	default:
		goto ordinary;
	}
	dir = a;
	a = b;
	b = c;
	c = d;
ordinary:
	if (call == SYS_mknod || call == SYS_pathconf || call == SYS_acl ||
	    call == SYS_statvfs || call == SYS_statvfs64 || call == SYS_chdir || call == SYS_open || call == SYS_open64 || call == SYS_stat64 || call == SYS_stat ||
	    call == SYS_lstat || call == SYS_lstat64 || call == SYS_access ||
	    call == SYS_umount2 || call == SYS_chmod || call == SYS_chown || call == SYS_mkdir || call == SYS_rmdir ||
	    call == SYS_readlink || call == SYS_unlink || call == SYS_link || call == SYS_rename) {
		error = copy_path(dir, a, name);
		if (error)
			return -error;
		if ((error = zpl_normalize(name, call, b)) != 0)
			return -error;
		if (!strcmp(name, ZPL_ROOT) && (call == SYS_mkdir || call == SYS_rmdir ||
		    call == SYS_umount2))
			return call == SYS_umount2 && b ? -ENOTSUP : zpl_directory(call);
		if (zpl_path(name) && (call == SYS_rmdir || call == SYS_unlink))
			return zpl_change(name, call, NULL);
		if (zpl_path(name) && call == SYS_mkdir)
			return zpl_mkdir(name, b);
		if (zpl_path(name) && call == SYS_umount2)
			return b ? -ENOTSUP : zpl_child_unmount(name);
	}
	if (call == SYS_symlink) {
		error = copyinstr((char *)(uintptr_t)a, dest, sizeof (dest), NULL);
		if (!error)
			error = copy_path(AT_FDCWD, b, name);
		return error ? -error : -ram_symlink(dest, name);
	}
	if (call == SYS_open || call == SYS_open64 || call == SYS_stat ||
	    call == SYS_stat64 || call == SYS_access || call == SYS_statvfs ||
	    call == SYS_statvfs64 || call == SYS_readlink) {
		const char *target = ram_link_target(name);
		if (target && call == SYS_readlink) {
			const char *leaf = strrchr(target, '/') + 1;
			size_t n = MIN(c, strlen(leaf));
			return copyout(leaf, (void *)(uintptr_t)b, n) ? -EFAULT : (int)n;
		}
		if (target) {
			if (call == SYS_open || call == SYS_open64) {
				if ((b & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL))
					return -EEXIST;
				if (b & O_NOFOLLOW)
					return -ELOOP;
			}
			(void) strlcpy(name, target, sizeof (name));
		}
	}
	if ((call == SYS_read || call == SYS_write || call == SYS_pread ||
	    call == SYS_pwrite || call == SYS_pread64 || call == SYS_pwrite64) &&
	    valid(a) && (files[a]->access & O_SEARCH))
		return -EBADF;
	switch (call) {
	case SYS_utimesys:
		if (a == 1) { /* utimensat */
			if (high & ~AT_SYMLINK_NOFOLLOW)
				return -EINVAL;
			error = copy_path(b, c, name);
			return error ? -error : -ram_setattr(name, call, d, 0);
		}
		if (a)
			return -EINVAL;
		if (!valid(b))
			return -EBADF;
		return files[b]->ram ? -ram_touch(files[b]->ram, c) : -EROFS;
	case SYS_close_range: {
		if (a > b || (c & ~(CLOSE_RANGE_CLOEXEC | CLOSE_RANGE_CLOFORK)))
			return -EINVAL;
		int flags = ((c & CLOSE_RANGE_CLOEXEC) ? FD_CLOEXEC : 0) |
		    ((c & CLOSE_RANGE_CLOFORK) ? FD_CLOFORK : 0);
		for (unsigned fd = a; fd < BOOT_NFDS && fd <= b; fd++) {
			if (!valid(fd))
				continue;
			if (flags)
				fdflags[fd] |= flags;
			else
				close_file(fd);
		}
		return 0;
	}
	case SYS_umount2:
		return detach_door(name, b);
	case SYS_fchown:
		return valid(a) ? -ram_chown(files[a]->ram, b, c) : -EBADF;
	case SYS_mknod:
		return -ram_mkfifo(name, b);
	case SYS_fchmod:
		if (!valid(a))
			return -EBADF;
		if (IS_ZPL(files[a]->st.st_dev))
			return zpl_fchmod(files[a]->path, files[a]->st.st_ino, b);
		return -ram_chmod(files[a]->ram, b);
	case SYS_chown:
	case SYS_chmod:
	case SYS_mkdir:
		return -ram_setattr(name, call, b, c);
	case SYS_pipe:
		return make_pair(a, b);
	case SYS_fchdir:
		if (!valid(a))
			return -EBADF;
		if (!S_ISDIR(files[a]->st.st_mode))
			return -ENOTDIR;
		if (files[a]->ram) {
			if (ram_stat(files[a]->path, NULL, &st) ||
			    st.st_ino != files[a]->st.st_ino)
				return -ENOENT;
		} else if (!IS_BOOT_FS(files[a]->st.st_dev) && files[a]->st.st_dev != DISK_DIR &&
		    !IS_ZPL(files[a]->st.st_dev) && files[a]->st.st_dev != ZPL_DIR) {
			return -ENOTSUP;
		}
		bcopy(files[a]->path, boot_cwd, strlen(files[a]->path) + 1);
		return 0;
	case SYS_statvfs:
	case SYS_statvfs64:
		if (ram_path(name)) {
			error = ram_stat(name, NULL, &st);
			return error ? -error : ram_statfs(b, st.st_dev, call == SYS_statvfs64);
		}
		if ((error = lookup(name, &st, 1)) != 0)
			return -error;
		if (IS_ZPL(st.st_dev))
			return zpl_statfs(name, b, call == SYS_statvfs64);
		if (st.st_dev == ZPL_DIR || ram_var_dir(name))
			return ram_statfs(b, st.st_dev, call == SYS_statvfs64);
		return boot_statfs(b, st.st_dev, call == SYS_statvfs64);
	case SYS_chdir:
		if (ram_path(name)) {
			if ((error = ram_stat(name, NULL, &st)) != 0)
				return -error;
		} else if (!disk_stat(name, &st) && (error = lookup(name, &st, 1)) != 0) {
			return -error;
		}
		if (!S_ISDIR(st.st_mode))
			return -ENOTDIR;
		bcopy(name, boot_cwd, strlen(name) + 1);
		return 0;
	case SYS_open:
	case SYS_open64: {
		/* libc probes address families via the UDP transport devices. */
		if (!strcmp(name, "/dev/udp") || !strcmp(name, "/dev/udp6")) {
			if (b & ~(O_LARGEFILE | O_CLOEXEC))
				return -EACCES;
			int family = !strcmp(name, "/dev/udp") ? AF_INET : AF_INET6;
			int fd = socket_call(SYS_so_socket, family,
			    SOCK_DGRAM | (b & O_CLOEXEC ? SOCK_CLOEXEC : 0), 0, 0, 0, 0);
			if (fd >= 0)
				files[fd]->access = O_RDONLY;
			return fd;
		}
		/* Bash process substitution passes a pipe as /dev/fd/N. */
		int numbered = !strncmp(name, "/dev/fd/", 8);
		if (numbered || !strcmp(name, "/dev/stdin")) {
			unsigned src = 0;
			if (numbered) {
				if (!name[8])
					return -ENOENT;
				for (char *s = name + 8; *s; s++) {
					if (*s < '0' || *s > '9')
						return -ENOENT;
					src = src * 10 + (*s - '0');
					if (src >= BOOT_NFDS)
						return -EBADF;
				}
			}
			if (!valid(src))
				return -EBADF;
			if ((b & ~(O_LARGEFILE | O_CLOEXEC)) ||
			    (files[src]->access & O_ACCMODE) == O_WRONLY)
				return -EACCES;
			return file_call(SYS_fcntl, src,
			    b & O_CLOEXEC ? F_DUPFD_CLOEXEC : F_DUPFD, 0, 0, 0);
		}
		int fd;
		for (fd = 0; fd < BOOT_NFDS && valid(fd); fd++)
			;
		if (fd == BOOT_NFDS)
			return -EMFILE;
		struct boot_door *door = named_door(name);
		if (door)
			return open_door(door, b);
		struct description *f = allocate_file();
		if (!f)
			return -ENFILE;
		error = boot_ct_file(name, b, &f->st, &f->endpoint);
		if (error < 0)
			return error;
		int data_device = disk_stat(name, &f->st);
		if (zvol_command(name))
			return -ENOTSUP; /* exec-only, never alias the disk node */
		if (zpl_path(name)) {
			if ((error = zpl_open(name, b, c, &f->st)) != 0)
				return -error;
		} else if (data_device || boot_zfs_stat(name, &f->st)) {
			if ((b & O_ACCMODE) > O_RDWR)
				return -EINVAL;
			if ((b & O_DIRECTORY) && !S_ISDIR(f->st.st_mode))
				return -ENOTDIR;
			if (S_ISDIR(f->st.st_mode) && (b & (O_ACCMODE | O_TRUNC)))
				return -EISDIR;
			if ((b & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL))
				return -EEXIST;
			f->disk = data_device && !S_ISDIR(f->st.st_mode);
		} else if (evchannel_stat(name, &f->st)) {
			if (boot_mode_access(f->st.st_uid, f->st.st_gid, f->st.st_mode, 6, 1))
				return -EACCES;
			if (b & O_DIRECTORY)
				return -ENOTDIR;
			if ((b & ~(O_LARGEFILE | O_CLOEXEC | O_NONBLOCK | O_NDELAY)) != O_RDWR)
				return -EINVAL;
		} else if (devpoll_stat(name, &f->st)) {
			if ((b & O_ACCMODE) != O_RDWR)
				return -EINVAL;
			if (!(f->devpoll = devpoll_open()))
				return -ENFILE;
		} else if (session_stat(name, &f->st)) {
			if (b & (O_ACCMODE | O_TRUNC))
				return -EACCES;
			if (b & O_DIRECTORY)
				return -ENOTDIR;
		} else if (error || kstats_stat(name, &f->st) || console_stat(name, &f->st) || lofi_stat(name, &f->st) ||
		    datalink_stat(name, &f->st) || counter_stat(name, &f->st)) {
			if (S_ISCHR(f->st.st_mode) &&
			    (f->st.st_rdev == BOOT_RANDOM || f->st.st_rdev == BOOT_KSTAT) &&
			    (b & (O_ACCMODE | O_TRUNC)))
				return -EACCES;
			if (S_ISBLK(f->st.st_mode) && (b & (O_ACCMODE | O_TRUNC)))
				return -EROFS;
			if ((b & O_ACCMODE) > O_RDWR)
				return -EINVAL;
		} else if (ram_path(name) || ram_config_write(name, b)) {
			if ((error = ram_open(name, b, c, &f->ram)) != 0)
				return -error;
			(void) ram_stat(NULL, f->ram, &f->st);
			if (S_ISFIFO(f->st.st_mode) && (error = fifo_open(f->ram, b, &f->pipe))) {
				ram_close(f->ram);
				return -error;
			}
		} else {
			if (b & ~(O_LARGEFILE | O_CLOEXEC | O_NDELAY | O_NONBLOCK | O_DIRECTORY))
				return -EROFS;
			if ((error = lookup(name, &f->st, 1)) != 0)
				return -error;
			if ((b & O_DIRECTORY) && !S_ISDIR(f->st.st_mode))
				return -ENOTDIR;
			if (!S_ISREG(f->st.st_mode) && !S_ISDIR(f->st.st_mode))
				return -ENXIO;
		}
		if (S_ISCHR(f->st.st_mode)) {
			if (f->st.st_rdev == TERMINAL_ALIAS || f->st.st_rdev == 1)
				console_stat(terminal_name(), &f->st);
			if (TERMINAL_SLAVE(f->st.st_rdev) && f->st.st_rdev != terminal_device(curproc))
				return -EACCES;
		}
		files[fd] = f;
		f->refs = 1;
		f->access = b & (O_ACCMODE | (f->ram ? O_NONBLOCK : 0));
		f->append = b & O_APPEND;
		fdflags[fd] = b & O_CLOEXEC ? FD_CLOEXEC : 0;
		files[fd]->offset = 0;
		bcopy(name, files[fd]->path, strlen(name) + 1);
		return fd;
	}
	case SYS_access:
		if (b & ~7)
			return -EINVAL;
		if (zvol_command(name))
			return b & 2 ? -EROFS : 0;
		if (boot_zfs_stat(name, &st) || disk_stat(name, &st))
			return b & (S_ISDIR(st.st_mode) ? 2 : 1) ? -EACCES : 0;
		if (evchannel_stat(name, &st))
			return -boot_mode_access(st.st_uid, st.st_gid, st.st_mode, b, effective);
		if (session_stat(name, &st) || kstats_stat(name, &st))
			return b & 3 ? -EACCES : 0;
		if (console_stat(name, &st))
			return (b & 1) || ((b & 2) && st.st_rdev == BOOT_RANDOM) ? -EACCES : 0;
		if (ram_path(name))
			error = ram_stat(name, NULL, &st);
		else
			error = lookup(name, &st, 1);
		if (error)
			return -error;
		if (S_ISDIR(st.st_mode) && (!strcmp(name, "/etc/svc/volatile") ||
		    !strcmp(name, "/etc/svc/volatile/") ||
		    temp_directory(name)))
			return 0;
		if (IS_ZPL(st.st_dev) || st.st_dev == ZPL_DIR)
			return -zpl_access(name, &st, b, effective);
		if ((b & 2) && IS_BOOT_FS(st.st_dev))
			return -EROFS;
		if ((b & 1) && !S_ISDIR(st.st_mode) && !(st.st_mode & 0111))
			return -EACCES;
		return 0;
	case SYS_readlink: {
		if (strcmp(name, "/proc/self/path/a.out")) {
			if ((error = lookup(name, &st, 0)) != 0)
				return -error;
			if (zpl_path(name))
				return zpl_readlink(name, b, c);
			return boot_readlink(st.st_ino, st.st_dev, b, c);
		}
		const char *path = boot_executable();
		size_t n = strlen(path);
		if (n > c)
			n = c;
		return copyout(path, (void *)(uintptr_t)b, n) ? -EFAULT : (int)n;
	}
	case SYS_rmdir:
		return -ram_rmdir(name);
	case SYS_unlink:
		if (named_door(name)) return -EBUSY;
		return -ram_remove(name, NULL);
	case SYS_link:
	case SYS_rename:
		error = copy_path(target_dir, b, dest);
		if (!error)
			error = zpl_normalize(dest, call, 0);
		if (!error && (zpl_path(name) || zpl_path(dest)))
			return zpl_change(name, call, dest);
		if (call == SYS_link)
			return error ? -error : -ENOTSUP;
		if (!error && (named_door(name) || named_door(dest))) return -EBUSY;
		return error ? -error : -ram_remove(name, dest);
	case SYS_fcntl:
		if (!valid(a))
			return -EBADF;
		switch (b) {
		case F_ISSTREAM: return 0;
		case F_FREESP:
		case F_FREESP64:
			if (IS_ZPL(files[a]->st.st_dev)) {
				if ((files[a]->access & O_ACCMODE) == O_RDONLY)
					return -EBADF;
				return zpl_truncate(files[a]->path, files[a]->st.st_ino, b, c);
			}
			if (files[a]->pipe || b != F_FREESP64 || !files[a]->ram || curproc->p_model == DATAMODEL_LP64)
				return -ENOTSUP;
			if ((files[a]->access & O_ACCMODE) == O_RDONLY)
				return -EBADF;
			return -ram_truncate(files[a]->ram, c);
		case F_SETLK:
		case F_GETLK:
		case F_SETLKW:
		case F_SETLK64:
		case F_GETLK64:
		case F_SETLKW64:
			return lock_file(&files[a]->st, files[a]->access, b, c,
			    files[a]->offset, NULL);
		case F_FLOCK:
		case F_FLOCKW:
		case F_FLOCK64:
		case F_FLOCKW64:
			return lock_file(&files[a]->st, files[a]->access, b, c,
			    files[a]->offset, files[a]);
		case F_DUP2FD:
		case F_DUP2FD_CLOEXEC:
			if (c >= BOOT_NFDS)
				return -EBADF;
			if (a == c)
				return c;
			if (valid(c))
				close_file(c);
			files[c] = files[a];
			files[c]->refs++;
			fdflags[c] = b == F_DUP2FD ? 0 : FD_CLOEXEC;
			return c;
		case F_DUPFD:
		case F_DUPFD_CLOEXEC:
			if (c >= BOOT_NFDS)
				return -EINVAL;
			while (valid(c))
				c++;
			if (c == BOOT_NFDS)
				return -EMFILE;
			files[c] = files[a];
			files[c]->refs++;
			fdflags[c] = b == F_DUPFD ? 0 : FD_CLOEXEC;
			return c;
		case F_SETFL:
			if (IS_ZPL(files[a]->st.st_dev)) {
				files[a]->append = c & O_APPEND;
				return 0;
			}
			if (!files[a]->tcp.peer.sin_family && !files[a]->pipe)
				return -ENOTSUP;
			files[a]->access = (files[a]->access & O_ACCMODE) |
			    (c & (O_NONBLOCK | O_NDELAY));
			return 0;
		case F_GETFL: return files[a]->access | files[a]->append;
		case F_GETFD: return fdflags[a];
		case F_SETFD: fdflags[a] = c & (FD_CLOEXEC | FD_CLOFORK); return 0;
		default: return -ENOTSUP;
		}
	case SYS_fdsync:
		if (!valid(a))
			return -EBADF;
		if (b != FDSYNC_FILE && b != FDSYNC_DATA && b != FDSYNC_FS)
			return -EINVAL;
		if (files[a]->disk || IS_ZPL(files[a]->st.st_dev))
			return disk_flush();
		/* Volatile writes are synchronous and UFS has no dirty buffers. */
		return files[a]->ram || IS_BOOT_FS(files[a]->st.st_dev) ? 0 : -EINVAL;
	case SYS_fstatvfs:
	case SYS_fstatvfs64:
		if (!valid(a))
			return -EBADF;
		if (IS_ZPL(files[a]->st.st_dev))
			return zpl_statfs(files[a]->path, b, call == SYS_fstatvfs64);
		if (files[a]->ram || files[a]->st.st_dev == ZPL_DIR ||
		    ram_var_dir(files[a]->path))
			return ram_statfs(b, files[a]->st.st_dev, call == SYS_fstatvfs64);
		return IS_BOOT_FS(files[a]->st.st_dev) ? boot_statfs(b, files[a]->st.st_dev, call == SYS_fstatvfs64) : -ENOTSUP;
	case SYS_getdents:
	case SYS_getdents64: {
		if (!valid(a))
			return -EBADF;
		if (!S_ISDIR(files[a]->st.st_mode))
			return -ENOTDIR;
		if (IS_ZPL(files[a]->st.st_dev) || files[a]->st.st_dev == ZPL_DIR)
			return zpl_entries(files[a]->path, files[a]->st.st_ino, &files[a]->offset, b, c,
			    call == SYS_getdents64 || curproc->p_model == DATAMODEL_LP64);
		if (files[a]->st.st_dev == BOOT_PROCFS)
			return procfs_entries(files[a]->st.st_ino, &files[a]->offset, b, c,
			    call == SYS_getdents64 || curproc->p_model == DATAMODEL_LP64);
		const char *dirpath = files[a]->ram ? files[a]->path : temp_directory(files[a]->path);
		if (dirpath)
			return ram_entries(dirpath,
			    files[a]->st.st_ino, &files[a]->offset, b, c,
			    call == SYS_getdents64 || curproc->p_model == DATAMODEL_LP64);
		return boot_entries(files[a]->st.st_ino, &files[a]->offset, b, c,
		    call == SYS_getdents64 || curproc->p_model == DATAMODEL_LP64, files[a]->st.st_dev);
	}
	case SYS_ioctl:
		if (!valid(a))
			return -EBADF;
		if (S_ISCHR(files[a]->st.st_mode) && files[a]->st.st_rdev == BOOT_SYSEVENT)
			return evchannel_ioctl(&files[a]->channel, b, c);
		if (S_ISCHR(files[a]->st.st_mode) && files[a]->st.st_rdev == BOOT_SAD)
			return console_validate(b, c);
		if (files[a]->disk)
			return disk_ioctl(b, c);
		if (S_ISCHR(files[a]->st.st_mode) && files[a]->st.st_rdev == BOOT_ZFS)
			return boot_zfs_ioctl(b, c);
		if (S_ISCHR(files[a]->st.st_mode) && files[a]->st.st_rdev == BOOT_KSTAT)
			return kstats_ioctl(b, c);
		if (S_ISCHR(files[a]->st.st_mode) && files[a]->st.st_rdev == LOFI_CONTROL)
			return lofi_ioctl32(b, c);
		if (!strcmp(files[a]->path, BOOT_MNTTAB))
			return mount_table_ioctl(&files[a]->offset, b, c);
		if (S_ISCHR(files[a]->st.st_mode) && files[a]->st.st_rdev == DLD_CONTROL)
			return datalink_ioctl(b, c);
		if (files[a]->devpoll)
			return devpoll_call(files[a]->devpoll, call, b, c);
		if (is_counter(&files[a]->st))
			return counter_call(&files[a]->event, call, b, c);
		if (files[a]->tcp.peer.sin_family)
			return tcp_call(&files[a]->tcp, &files[a]->access, call, b, c, 0, 0);
		if (files[a]->udp != NULL)
			return udp_call(files[a]->udp, call, b, c, 0, 0, 0);
		if (files[a]->endpoint)
			return boot_ct_ioctl(files[a]->endpoint, b, c);
		return console_fd(a) ?
		    console_ioctl(b, c) : -ENOTTY;
	case SYS_pwrite:
	case SYS_pwrite64:
	case SYS_pread:
	case SYS_pread64: {
		int write = call == SYS_pwrite || call == SYS_pwrite64;
		int wide = curproc->p_model == DATAMODEL_LP64 ||
		    call == SYS_pread64 || call == SYS_pwrite64;
		if (!valid(a) || (files[a]->access & O_ACCMODE) == (write ? O_RDONLY : O_WRONLY))
			return -EBADF;
		if (S_ISDIR(files[a]->st.st_mode))
			return -EISDIR;
		if (S_ISCHR(files[a]->st.st_mode) && files[a]->st.st_rdev == BOOT_ZERO)
			return zero_io(write, b, c);
		if (!files[a]->disk && !S_ISREG(files[a]->st.st_mode))
			return -ESPIPE;
		size_t pos = wide ? ((uint64_t)high << 32) | d : d;
		if (pos > (wide ? INT64_MAX : INT32_MAX) || c > INT32_MAX)
			return -EINVAL;
		if (IS_ZPL(files[a]->st.st_dev))
			return zpl_io(files[a]->path, files[a]->st.st_ino, write, 0, &pos, b, c);
		if (files[a]->disk)
			return disk_io(write, &pos, b, c);
		if (files[a]->ram)
			return ram_io(files[a]->ram, write, &pos, b, c);
		if (write)
			return -EROFS;
		return read_ufs(a, b, c, &pos);
	}
	case SYS_writev:
		if (!valid(a))
			return -EBADF;
		if (!files[a]->tcp.peer.sin_family)
			return -ENOTSUP;
		return stream_call(files[a], call, b, c, 0, 0);
	case SYS_write:
	case SYS_read:
		if (!valid(a) || files[a]->port ||
		    (files[a]->access & O_ACCMODE) == (call == SYS_write ? O_RDONLY : O_WRONLY))
			return -EBADF;
		if (files[a]->tcp.peer.sin_family)
			return stream_call(files[a], call, b, c, 0, 0);
		if (files[a]->udp != NULL)
			return udp_call(files[a]->udp, call, b, c, 0, 0, 0);
		if (files[a]->disk)
			return disk_io(call == SYS_write, &files[a]->offset, b, c);
		if (files[a]->devpoll)
			return devpoll_call(files[a]->devpoll, call, b, c);
		if (is_counter(&files[a]->st))
			return counter_call(&files[a]->event, call, b, c);
		if (files[a]->pipe)
			return pipe_io(files[a]->pipe, call == SYS_write, b, c);
		if (local_stream(files[a]))
			return -ENOTCONN;
		if (files[a]->endpoint || files[a]->door)
			return -EINVAL;
		if (S_ISCHR(files[a]->st.st_mode) && files[a]->st.st_rdev == BOOT_ZERO)
			return zero_io(call == SYS_write, b, c);
		if (S_ISCHR(files[a]->st.st_mode) && files[a]->st.st_rdev == BOOT_RANDOM)
			return random_bytes(b, c > 4096 ? 4096 : c);
		if (S_ISCHR(files[a]->st.st_mode) && files[a]->st.st_rdev == 2)
			return call == SYS_read ? 0 : (c > INT32_MAX ? -EINVAL : (int)c);
		if (S_ISCHR(files[a]->st.st_mode) &&
		    (files[a]->st.st_rdev == BOOT_SYSEVENT || files[a]->st.st_rdev == BOOT_KSTAT ||
		    files[a]->st.st_rdev == BOOT_SAD || files[a]->st.st_rdev == LOFI_CONTROL ||
		    files[a]->st.st_rdev == DLD_CONTROL || files[a]->st.st_rdev == BOOT_ZFS))
			return -ENXIO;
		if (S_ISBLK(files[a]->st.st_mode) && files[a]->st.st_rdev == LOFI_VOLUME)
			return call == SYS_write ? -EROFS : lofi_copy(&files[a]->offset, b, c);
		if (S_ISCHR(files[a]->st.st_mode))
			return call == SYS_write ? console_output(b, c) : console_input(b, c);
		if (S_ISDIR(files[a]->st.st_mode))
			return -EISDIR;
		if (IS_ZPL(files[a]->st.st_dev))
			return zpl_io(files[a]->path, files[a]->st.st_ino, call == SYS_write,
			    files[a]->append, &files[a]->offset, b, c);
		if (!files[a]->ram)
			return read_ufs(a, b, c, &files[a]->offset);
		if (call == SYS_write && files[a]->append) {
			(void) ram_stat(NULL, files[a]->ram, &st);
			files[a]->offset = st.st_size;
		}
		if (call == SYS_read)
			return ram_read(files[a]->ram, &files[a]->offset, b, c, &files[a]->staged);
		return ram_io(files[a]->ram, 1, &files[a]->offset, b, c);
	case SYS_close:
		return boot_close_fd(a);
	case SYS_pathconf:
	case SYS_acl:
	case SYS_lstat:
	case SYS_lstat64:
	case SYS_stat:
	case SYS_stat64:
		if (!strcmp(name, "/dev/stdin")) {
			if (!valid(0))
				return -EBADF;
			if (files[0]->ram)
				(void) ram_stat(NULL, files[0]->ram, &st);
			else
				st = files[0]->st;
			break;
		}
		if (boot_zfs_stat(name, &st) || disk_stat(name, &st) ||
		    session_stat(name, &st) || kstats_stat(name, &st) ||
		    console_stat(name, &st) || lofi_stat(name, &st) ||
		    datalink_stat(name, &st) || counter_stat(name, &st) ||
		    devpoll_stat(name, &st) || evchannel_stat(name, &st))
			break;
		if (named_door(name)) {
			door_stat(named_door(name), &st);
			break;
		}
		error = ram_path(name) ? ram_stat(name, NULL, &st) : metadata(name, &st,
		    call != SYS_lstat && call != SYS_lstat64);
		if (error)
			return -error;
		break;
	case SYS_fpathconf:
	case SYS_facl:
	case SYS_fstat:
	case SYS_fstat64:
		if (!valid(a))
			return -EBADF;
		if (IS_ZPL(files[a]->st.st_dev)) {
			if ((error = zpl_stat(files[a]->path, &st)) != 0)
				return -error;
		} else if (files[a]->ram)
			(void) ram_stat(NULL, files[a]->ram, &st);
		else
			st = files[a]->st;
		break;
	default:
		return -ENOSYS;
	}
	if (call == SYS_acl || call == SYS_facl)
		return mode_acl(&st, b, c, d);
	if (call == SYS_pathconf || call == SYS_fpathconf) {
		switch (b) {
		case _PC_ACL_ENABLED: return _ACL_ACLENT_ENABLED;
		case _PC_XATTR_ENABLED:
		case _PC_XATTR_EXISTS: return 0;
		case _PC_PIPE_BUF: return PIPE_BUF;
		case _PC_NAME_MAX: return MAXNAMELEN - 1;
		case _PC_PATH_MAX: return MAXPATHLEN;
		default: return -EINVAL;
		}
	}
	if (call == SYS_stat || call == SYS_lstat || call == SYS_fstat) {
		if (curproc->p_model == DATAMODEL_LP64) {
			struct stat native = {
				.st_dev = st.st_dev, .st_ino = st.st_ino, .st_mode = st.st_mode,
				.st_nlink = st.st_nlink, .st_uid = st.st_uid, .st_gid = st.st_gid,
				.st_rdev = TERMINAL_SLAVE(st.st_rdev) ? DEVEXPL(st.st_rdev) : st.st_rdev,
				.st_size = st.st_size,
				.st_atim = {st.st_atim.tv_sec, st.st_atim.tv_nsec},
				.st_mtim = {st.st_mtim.tv_sec, st.st_mtim.tv_nsec},
				.st_ctim = {st.st_ctim.tv_sec, st.st_ctim.tv_nsec},
				.st_blocks = st.st_blocks, .st_blksize = st.st_blksize
			};
			bcopy(st.st_fstype, native.st_fstype, sizeof (native.st_fstype));
			return -copyout(&native, (void *)(uintptr_t)b, sizeof (native));
		}
		if (st.st_ino > UINT32_MAX || st.st_size > INT32_MAX || st.st_blocks > INT32_MAX)
			return -EOVERFLOW;
		struct stat32 small = {
			.st_dev = st.st_dev, .st_ino = st.st_ino, .st_mode = st.st_mode,
			.st_nlink = st.st_nlink, .st_uid = st.st_uid, .st_gid = st.st_gid,
			.st_rdev = st.st_rdev, .st_size = st.st_size, .st_atim = st.st_atim,
			.st_mtim = st.st_mtim, .st_ctim = st.st_ctim, .st_blocks = st.st_blocks,
			.st_blksize = st.st_blksize
		};
		bcopy(st.st_fstype, small.st_fstype, sizeof (small.st_fstype));
		return -copyout(&small, (void *)(uintptr_t)b, sizeof (small));
	}
	return -copyout(&st, (void *)(uintptr_t)b, sizeof (st));
}

/* Reopen by canonical name only on the immutable archive. */
int
open_object(unsigned fd, size_t *len)
{
	if (!valid(fd))
		return -EBADF;
	if (files[fd]->ram || IS_ZPL(files[fd]->st.st_dev) || !S_ISREG(files[fd]->st.st_mode))
		return -ENOEXEC;
	/* No DTrace helper device. Reject the optional native provider
	 * at dlopen so the PI's JS provider can select its own fallback. */
	if (!strcmp(files[fd]->path, "/usr/node/0.10/node_modules/src/build/"
	    "Release/DTraceProviderBindings.node"))
		return -ENOTSUP;
	*len = files[fd]->st.st_size;
	if (!*len || *len > INT32_MAX)
		return -ENOEXEC;
	int file = boot_open_volume(files[fd]->path, files[fd]->st.st_dev);
	return file < 0 ? -EIO : file;
}

static int64_t
seek_limit(unsigned fd, int64_t delta, int whence, int64_t limit)
{
	if (!valid(fd))
		return -EBADF;
	struct stat64_32 st;
	if (whence == 2 && IS_ZPL(files[fd]->st.st_dev)) {
		int err = zpl_stat(files[fd]->path, &st);
		if (err)
			return -err;
	} else if (files[fd]->ram)
		(void) ram_stat(NULL, files[fd]->ram, &st);
	else
		st = files[fd]->st;
	if (!files[fd]->disk && (S_ISCHR(st.st_mode) || S_ISFIFO(st.st_mode)))
		return -ESPIPE;
	int64_t base;
	switch (whence) {
	case 0: base = 0; break;
	case 1: base = files[fd]->offset; break;
	case 2: base = st.st_size; break;
	default: return -EINVAL;
	}
	if (delta < -base)
		return -EINVAL;
	if (delta > limit - base)
		return -EOVERFLOW;
	files[fd]->offset = base + delta;
	return files[fd]->offset;
}

__attribute__((export_name("seek")))
int
seek(unsigned fd, int64_t delta, int whence)
{
	return seek_limit(fd, delta, whence, INT32_MAX);
}

__attribute__((export_name("seek64")))
int64_t
seek64(unsigned fd, int64_t delta, int whence)
{
	return seek_limit(fd, delta, whence, disk_fd(fd) ? INT64_MAX : INT32_MAX);
}

/* A suspended process retains its existing description references. */
static struct description *saved_files[BOOT_CHILDREN + 1][BOOT_NFDS];
static int saved_flags[BOOT_CHILDREN + 1][BOOT_NFDS];

void
save_files(unsigned slot)
{
	bcopy(files, saved_files[slot], sizeof (files));
	bcopy(fdflags, saved_flags[slot], sizeof (fdflags));
}

void
fork_files(void)
{
	for (int i = 0; i < BOOT_NFDS; i++) {
		if (fdflags[i] & FD_CLOFORK) {
			files[i] = NULL;
			fdflags[i] = 0;
		} else if (valid(i)) {
			files[i]->refs++;
		}
	}
}

void
restore_files(unsigned slot)
{
	bcopy(saved_files[slot], files, sizeof (files));
	bcopy(saved_flags[slot], fdflags, sizeof (fdflags));
}

void
exit_files(void)
{
	for (int i = 0; i < BOOT_NFDS; i++)
		if (valid(i))
			close_file(i);
}

void
exec_files(void)
{
	for (int i = 0; i < BOOT_NFDS; i++)
		if (valid(i) && (fdflags[i] & FD_CLOEXEC))
			close_file(i);
		else if (valid(i) && files[i]->port)
			forget_port_files(files[i]->port); /* previous address space */
}
