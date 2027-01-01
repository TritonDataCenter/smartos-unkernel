/* Read-only /proc for the cooperative boot worker. Inodes include the
 * monotonically assigned PID so a reused slot never retargets an open fd. */
#include <sys/param.h>
#include <sys/sysmacros.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/cpuvar.h>
#include <sys/session.h>
#include <sys/cred_impl.h>
#include <sys/task.h>
#include <sys/project.h>
#include <sys/zone.h>
#include <sys/procfs.h>
#include <sys/stat.h>
#include <sys/dirent.h>
#include <sys/errno.h>
#include <vm/as.h>
#include "host.h"
#include "console.h"
#include "procfs.h"
#include "contracts.h"

enum node { ROOT = 1, PIDDIR, PSINFO, STATUS, SIGACT, AUXV };
#define INODE(pid, kind) (((pid) << 4) | (kind))
static const char *const names[] = { "psinfo", "status", "sigact", "auxv" };

__attribute__((export_name("procArgs")))
uintptr_t
proc_args(void)
{
	extern const char *boot_executable(void);
	struct user *u = PTOU(curproc);
	if (!u->u_start.tv_sec)
		u->u_start.tv_sec = gethrestime_sec();
	const char *name = boot_executable();
	for (const char *s = name; *s; s++)
		if (*s == '/')
			name = s + 1;
	(void) strlcpy(u->u_comm, name, sizeof (u->u_comm));
	bzero(u->u_psargs, sizeof (u->u_psargs));
	bzero(u->u_auxv, sizeof (u->u_auxv));
	return (uintptr_t)u->u_psargs;
}

/* Keep the exec-time vector independent of subsequent stack writes. */
__attribute__((export_name("procAux")))
void
proc_aux(unsigned index, unsigned type, uint32_t value)
{
	if (index >= __KERN_NAUXV_IMPL)
		__builtin_trap();
	auxv_t *entry = &PTOU(curproc)->u_auxv[index];
	entry->a_type = type;
	entry->a_un.a_val = value;
}

/* kwemu commits every mapped user page. Exclude page tables, free frames
 * and address-only reservations from the resident footprint. */
__attribute__((export_name("procPages")))
void
proc_pages(unsigned pages)
{
	curproc->p_as->a_size = (size_t)pages * PAGESIZE;
}

static uint32_t
resident_kib(proc_t *p)
{
	return p->p_stat == SZOMB ? 0 : p->p_as->a_size / 1024;
}

/* The worker samples between execution slices, without entering a guest
 * syscall. Export only short names, never the argument or environment. */
__attribute__((export_name("processSnapshot")))
uintptr_t
process_snapshot(void)
{
	static struct sample {
		uint32_t pid, ppid, zone, kib, ms;
		char name[20];
	} rows[BOOT_CHILDREN + 2];
	_Static_assert(sizeof (struct sample) == 40, "worker process record");

	unsigned count = 0;
	for (unsigned i = 0; i <= BOOT_CHILDREN; i++) {
		hrtime_t ns;
		proc_t *p = boot_proc(i, &ns);
		if (!p)
			continue;
		struct sample *r = &rows[count++];
		r->pid = p->p_pid;
		r->ppid = p->p_ppid;
		r->zone = p->p_zone->zone_id;
		r->kib = resident_kib(p);
		r->ms = ns / 1000000;
		(void) strlcpy(r->name, PTOU(p)->u_comm, sizeof (r->name));
	}
	rows[count].pid = 0;
	return (uintptr_t)rows;
}

static proc_t *
find_pid(pid_t pid, hrtime_t *time)
{
	for (unsigned i = 0; i <= BOOT_CHILDREN; i++) {
		proc_t *p = boot_proc(i, time);
		if (p && p->p_pid == pid)
			return p;
	}
	return NULL;
}

int
procfs_path(const char *path)
{
	return !strncmp(path, "/proc", 5) && (!path[5] || path[5] == '/');
}

static size_t
record_size(enum node kind)
{
	int wide = curproc->p_model == DATAMODEL_LP64;
	switch (kind) {
	case PSINFO: return wide ? sizeof (psinfo_t) : sizeof (psinfo32_t);
	case STATUS: return wide ? sizeof (pstatus_t) : sizeof (pstatus32_t);
	case SIGACT: return (NSIG - 1) * (wide ? sizeof (struct sigaction) :
	    sizeof (struct sigaction32));
	case AUXV: return __KERN_NAUXV_IMPL * (wide ? sizeof (auxv_t) :
	    sizeof (auxv32_t));
	default: return 0;
	}
}

static const char *
skip_dot(const char *s)
{
	while (*s == '.' && (!s[1] || s[1] == '/'))
		s += s[1] ? 2 : 1;
	return s;
}

int
procfs_stat(const char *path, struct stat64_32 *st)
{
	const char *s = path + 5;
	if (*s == '/')
		s++;
	s = skip_dot(s);
	proc_t *subject = boot_proc(0, NULL);
	pid_t pid = 0;
	enum node kind = ROOT;
	if (*s) {
		if (!strncmp(s, "self", 4)) {
			pid = curproc->p_pid;
			s += 4;
		} else {
			while (*s >= '0' && *s <= '9') {
				pid = pid * 10 + *s++ - '0';
				if (pid > 32767)
					return ENOENT;
			}
		}
		subject = find_pid(pid, NULL);
		if (!subject || (*s && *s != '/'))
			return ENOENT;
		kind = PIDDIR;
		if (*s == '/')
			s = skip_dot(s + 1);
		if (*s) {
			for (kind = PSINFO; kind <= AUXV; kind++)
				if (!strcmp(s, names[kind - PSINFO]))
					break;
			if (kind > AUXV)
				return ENOENT;
		}
	}
	bzero(st, sizeof (*st));
	st->st_dev = BOOT_PROCFS;
	st->st_uid = subject->p_cred->cr_uid;
	st->st_gid = subject->p_cred->cr_gid;
	st->st_atim.tv_sec = st->st_mtim.tv_sec = st->st_ctim.tv_sec =
	    PTOU(subject)->u_start.tv_sec;
	st->st_ino = INODE(pid, kind);
	st->st_mode = kind <= PIDDIR ? S_IFDIR | 0555 : S_IFREG | 0444;
	st->st_nlink = kind <= PIDDIR ? 2 : 1;
	st->st_size = record_size(kind);
	st->st_blksize = 4096;
	bcopy("proc", st->st_fstype, 5);
	return 0;
}

/* Fill matching fields in the reader's ABI. The reported model belongs
 * to the subject and can differ from the reader's model. */
#define IDENTITY(r) do { \
	(r).pr_pid = p->p_pid; \
	(r).pr_ppid = p->p_ppid; \
	(r).pr_pgid = p->p_pgrp; \
	(r).pr_sid = p->p_sessp->s_sid; \
	(r).pr_nlwp = p->p_stat == SZOMB ? 0 : p->p_lwpcnt; \
	(r).pr_dmodel = p->p_model == DATAMODEL_LP64 ? PR_MODEL_LP64 : PR_MODEL_ILP32; \
	(r).pr_taskid = p->p_task->tk_tkid; \
	(r).pr_projid = p->p_task->tk_proj->kpj_id; \
	(r).pr_zoneid = p->p_zone->zone_id; \
	(r).pr_lwp.pr_lwpid = p == curproc ? curthread->t_tid : 1; \
} while (0)
#define CPU_TIME(t) do { \
	(t).tv_sec = ns / NANOSEC; \
	(t).tv_nsec = ns % NANOSEC; \
} while (0)
#define PS_FIELDS(r) do { \
	IDENTITY(r); \
	(r).pr_size = (r).pr_rssize = resident_kib(p); \
	(r).pr_contract = boot_ct_member(p); \
	(r).pr_uid = p->p_cred->cr_ruid; \
	(r).pr_euid = p->p_cred->cr_uid; \
	(r).pr_gid = p->p_cred->cr_rgid; \
	(r).pr_egid = p->p_cred->cr_gid; \
	(r).pr_ttydev = (typeof ((r).pr_ttydev))(wide ? DEVEXPL(terminal_device(p)) : terminal_device(p)); \
	(r).pr_start.tv_sec = PTOU(p)->u_start.tv_sec; \
	CPU_TIME((r).pr_time); \
	(r).pr_lwp.pr_nice = NZERO + boot_nice(p); \
	(r).pr_lwp.pr_time = (r).pr_time; \
	(r).pr_lwp.pr_start = (r).pr_start; \
	(r).pr_lwp.pr_state = p->p_stat == SZOMB ? SZOMB : p->p_stat == SSTOP ? SSTOP : p == curproc ? SONPROC : SSLEEP; \
	(r).pr_lwp.pr_sname = p->p_stat == SZOMB ? 'Z' : p->p_stat == SSTOP ? 'T' : p == curproc ? 'O' : 'S'; \
	(r).pr_lwp.pr_bindpro = (r).pr_lwp.pr_bindpset = -1; \
	(void) strlcpy((r).pr_fname, PTOU(p)->u_comm, sizeof ((r).pr_fname)); \
	bcopy(PTOU(p)->u_psargs, (r).pr_psargs, sizeof ((r).pr_psargs) - 1); \
} while (0)
#define STATUS_FIELDS(r) do { \
	IDENTITY(r); \
	(r).pr_brkbase = (uintptr_t)p->p_brkbase; \
	(r).pr_brksize = p->p_brksize; \
	CPU_TIME((r).pr_utime); \
	(r).pr_lwp.pr_utime = (r).pr_utime; \
} while (0)

int
procfs_read(uint64_t ino, size_t *position, uint32_t addr, size_t count)
{
	enum node kind = ino & 15;
	hrtime_t ns;
	proc_t *p = find_pid(ino >> 4, &ns);
	if (!p)
		return -ENOENT;
	if (kind != PSINFO && p != curproc && curproc->p_cred->cr_uid != 0 &&
	    curproc->p_cred->cr_uid != p->p_cred->cr_uid)
		return -EACCES;
	size_t size = record_size(kind);
	if (*position >= size || !count)
		return 0;
	union {
		psinfo_t ps;
		psinfo32_t ps32;
		pstatus_t status;
		pstatus32_t status32;
		struct sigaction act[NSIG - 1];
		struct sigaction32 act32[NSIG - 1];
		auxv_t aux[__KERN_NAUXV_IMPL];
		auxv32_t aux32[__KERN_NAUXV_IMPL];
	} record;
	bzero(&record, sizeof (record));
	int wide = curproc->p_model == DATAMODEL_LP64;
	if (kind == PSINFO) {
		if (wide)
			PS_FIELDS(record.ps);
		else
			PS_FIELDS(record.ps32);
	} else if (kind == STATUS) {
		if (wide)
			STATUS_FIELDS(record.status);
		else
			STATUS_FIELDS(record.status32);
	} else if (kind == AUXV) {
		const auxv_t *aux = PTOU(p)->u_auxv;
		if (wide) {
			bcopy(aux, record.aux, sizeof (record.aux));
		} else {
			for (int i = 0; i < __KERN_NAUXV_IMPL; i++) {
				record.aux32[i].a_type = aux[i].a_type;
				record.aux32[i].a_un.a_val = aux[i].a_un.a_val;
			}
		}
	} else {
		for (int i = 0; i < NSIG - 1; i++) {
			void (*fn)() = PTOU(p)->u_signal[i];
			if (wide)
				record.act[i].sa_handler = fn;
			else
				record.act32[i].sa_handler = (uintptr_t)fn;
		}
	}
	if (count > size - *position)
		count = size - *position;
	if (copyout((char *)&record + *position, (void *)(uintptr_t)addr, count))
		return -EFAULT;
	*position += count;
	return count;
}

int
procfs_entries(uint64_t ino, size_t *pos, uint32_t addr, unsigned len, int wide)
{
	pid_t pid = ino >> 4;
	if (pid && !find_pid(pid, NULL))
		return -ENOENT;
	unsigned used = 0;
	unsigned end = pid ? 2 + (sizeof (names) / sizeof (names[0])) : 3 + BOOT_CHILDREN;
	for (; *pos < end; (*pos)++) {
		char digits[12] = {0};
		const char *name;
		ino_t number;
		if (*pos < 2) {
			name = *pos ? ".." : ".";
			number = *pos ? (pid ? ROOT : 2) : ino;
		} else if (pid) {
			name = names[*pos - 2];
			number = INODE(pid, PSINFO + *pos - 2);
		} else {
			proc_t *p = boot_proc(*pos - 2, NULL);
			if (!p)
				continue;
			number = INODE(p->p_pid, PIDDIR);
			char *s = digits + sizeof (digits) - 1;
			for (unsigned n = p->p_pid; n; n /= 10)
				*--s = '0' + n % 10;
			name = s;
		}
		unsigned n = wide ? DIRENT64_RECLEN(strlen(name)) :
		    DIRENT32_RECLEN(strlen(name));
		if (n > len - used)
			return used ? (int)used : -EINVAL;
		union {
			dirent32_t small;
			dirent64_t large;
			char storage[DIRENT64_RECLEN(sizeof (digits))];
		} d;
		bzero(&d, sizeof (d));
		if (wide) {
			d.large.d_ino = number;
			d.large.d_off = *pos + 1;
			d.large.d_reclen = n;
		} else {
			d.small.d_ino = number;
			d.small.d_off = *pos + 1;
			d.small.d_reclen = n;
		}
		bcopy(name, wide ? d.large.d_name : d.small.d_name, strlen(name));
		if (copyout(&d, (void *)((uintptr_t)addr + used), n))
			return -EFAULT;
		used += n;
	}
	return used;
}
