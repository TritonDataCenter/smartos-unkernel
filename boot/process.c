/* One initial i386 process during the boot worker's user entry. The worker
 * owns the active LWP until the host returns. No PID hash or reaper yet. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/pgrpsys.h>
#include <sys/session.h>
#include <sys/ulimit.h>
#include <c2/audit.h>
#include "host.h"
#include "doors.h"
#include "volume.h"
#include "sessions.h"
#include <sys/stat.h>
#include "disk.h"
#include <sys/cred_impl.h>
#include <sys/syscall.h>
#include <sys/tsol/tsyscall.h>
#include <sys/modctl.h>
#include <sys/cpuvar.h>
#include <sys/cpupart.h>
#include <sys/pset.h>
#include <sys/zone.h>
#include <sys/uadmin.h>
#include <sys/swap.h>
#include <sys/errno.h>
#include <vm/as.h>

__attribute__((import_module("host"), import_name("enter")))
extern void enter_user(void);
extern void console_init(void);
extern void boot_initial_task(proc_t *);
extern int64_t getpid(void), getuid(void), getgid(void);

static struct pid parent_id, child_id = { .pid_id = 1, .pid_ref = 1 };
static sess_t session = { .s_sidp = &child_id };
static struct plock lock;
static struct as space;
static zone_t boot_zone = { .zone_id = GLOBAL_ZONEID, .zone_name = "global",
    .zone_status = ZONE_IS_RUNNING, .zone_shares = 1 };
zone_t *global_zone = &boot_zone;

static struct cred root = { .cr_ref = 2, .cr_zone = &boot_zone };
static klwp_t initial;
static proc_t child;

/* No datasets delegated to non-global zones. */
int
zone_dataset_visible(const char *name, int *writable)
{
	return 0;
}

void
run_process(void)
{
	kthread_t *t = curthread;
	proc_t *p = &child;
	if (curproc != &p0 || t->t_lwp || CPU->cpu_lwp || p0.p_child)
		__builtin_trap();
	p0.p_pidp = &parent_id;
	p0.p_child = p;
	p->p_parent = &p0;
	p->p_ppid = p0.p_pid;
	p->p_pgidp = p->p_pidp = &child_id;
	p->p_sessp = &session;
	p->p_lockp = &lock;
	p->p_zone = &boot_zone;
	boot_zone.zone_proc_initpid = p->p_pid;
	priv_fillset(&priv_fullset);
	CR_LPRIV(&root) = priv_fullset;
	boot_zone.zone_privset = &priv_fullset;
	PTOU(p)->u_cmask = 022;
	boot_initial_task(p);
	psecflags_default(&p->p_secflags);
	p->p_model = DATAMODEL_ILP32;
	p->p_as = &space;
	p->p_stat = SRUN;
	p->p_tlist = t;
	p->p_lwpid = p->p_lwpcnt = p->p_lwprcnt = 1;
	initial.lwp_thread = t;
	initial.lwp_procp = p;

	kthread_t *forward = t->t_forw, *back = t->t_back;
	k_sigset_t hold = t->t_hold;
	sigemptyset(&t->t_hold);
	id_t tid = t->t_tid;
	cred_t *cred = t->t_cred;
	t->t_procp = p;
	t->t_plockp = &p->p_lock;
	t->t_cred = p->p_cred = &root;
	t->t_tid = p->p_lwpid;
	t->t_forw = t->t_back = t;
	CPU->cpu_lwp = t->t_lwp = &initial;
	initial.lwp_sigaltstack.ss_flags = SS_DISABLE;
	console_init();
	lwp_start();
	enter_user();
	lwp_reset();
	if (curthread != t || curproc != p || CPU->cpu_lwp != &initial)
		__builtin_trap();
	CPU->cpu_lwp = t->t_lwp = NULL;
	t->t_forw = forward;
	t->t_back = back;
	t->t_hold = hold;
	t->t_tid = tid;
	t->t_cred = cred;
	t->t_plockp = &p0.p_lock;
	t->t_procp = &p0;
	p0.p_child = NULL;
	p->p_tlist = NULL;
	p->p_stat = 0;
}

__attribute__((export_name("identity")))
int64_t
identity(int call)
{
	if (curproc->p_zone != &boot_zone)
		__builtin_trap();
	switch (call) {
	case SYS_getpid: return getpid();
	case SYS_getuid: return getuid();
	case SYS_getgid: return getgid();
	case SYS_lwp_self: return curthread->t_tid;
	default: return -ENOSYS;
	}
}

extern int group_call(int, pid_t, pid_t);
extern int umask(int);
extern time_t gtime(void);

/* cpu_list_init installs the boot CPU in the default partition. No
 * private processor sets exist and the default set is not enumerable. */
static int
boot_pset(unsigned op, psetid_t id, uint32_t type, uint32_t count, uint32_t list)
{
	uint_t capacity = 0;
	int unbound = PS_NONE;
	if (op == PSET_LIST) {
		/* The list length is the second argument for pset_list(2). */
		uint_t empty = 0;
		if (type && copyin((void *)(uintptr_t)type, &capacity, sizeof (capacity)))
			return -EFAULT;
		return type ? -copyout(&empty, (void *)(uintptr_t)type, sizeof (empty)) : 0;
	}
	if (op == PSET_GETLOADAVG) {
		/* The sole partition gets the whole worker's measured load.
		 * pset_getloadavg returns zero, not the number of samples. */
		if (id != PS_NONE && id != PS_MYID)
			return -EINVAL;
		int n = session_load(type, (int)count);
		return n < 0 ? n : 0;
	}
	if (op != PSET_INFO)
		return -ENOTSUP;
	if (count && copyin((void *)(uintptr_t)count, &capacity, sizeof (capacity)))
		return -EFAULT;
	if (id != PS_NONE && id != PS_MYID)
		return -EINVAL;
	mutex_enter(&cpu_lock);
	cpupart_t *part = id == PS_MYID ? curthread->t_cpupart : &cp_default;
	uint_t total = part->cp_ncpus;
	if (total != 1) {
		mutex_exit(&cpu_lock);
		return -ENOTSUP;
	}
	processorid_t cpu_id = part->cp_cpulist->cpu_id;
	mutex_exit(&cpu_lock);
	if ((list && capacity && copyout(&cpu_id, (void *)(uintptr_t)list, sizeof (cpu_id))) ||
	    (type && copyout(&unbound, (void *)(uintptr_t)type, sizeof (unbound))) ||
	    (count && copyout(&total, (void *)(uintptr_t)count, sizeof (total))))
		return -EFAULT;
	return 0;
}

__attribute__((export_name("processInfo")))
int
process_info(int call, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e)
{
	if (curproc->p_zone != &boot_zone)
		__builtin_trap();
	switch (call) {
	case SYS_pset:
		return boot_pset(a, b, c, d, e);
	case SYS_processor_info:
	case SYS_p_online: {
		mutex_enter(&cpu_lock);
		if (a > max_cpuid || !CPU_IN_SET(cpu_available, a)) {
			mutex_exit(&cpu_lock);
			return -EINVAL;
		}
		if (call == SYS_p_online) {
			int state = cpu_get_state(cpu[a]);
			mutex_exit(&cpu_lock);
			return (b & ~P_FORCED) == P_STATUS ? state : -ENOTSUP;
		}
		processor_info_t info = cpu[a]->cpu_type_info;
		mutex_exit(&cpu_lock);
		return -copyout(&info, (void *)(uintptr_t)b, sizeof (info));
	}
	case SYS_uadmin:
		/* libdiskmgt checks for swap consumers before selecting a vdev.
		 * The bootstrap has no configured swap resources. */
		return a == A_SWAPCTL && b == SC_GETNSWP ? 0 : -ENOTSUP;
	case SYS_labelsys:
		return a == TSOL_SYSLABELING ? 0 : -ENOTSUP;
	case SYS_modctl: {
		if (a == MODEVENTS && b == MODEVENTS_REGISTER_EVENT)
			return legacy_registration(c, d, e);
		if (a == MODEVENTS && b == MODEVENTS_POST_EVENT)
			return legacy_post(c, d, e);
		if (a == MODEVENTS)
			return boot_events(b, c);
		if (a != MODGETMAJBIND)
			return -ENOTSUP;
		char name[256];
		if (!c)
			return -EINVAL;
		int err = copyinstr((char *)(uintptr_t)b, name,
		    c < sizeof (name) ? c : sizeof (name), NULL);
		/* No driver is registered with the early kernel DDI. */
		return err ? -err : -ENODEV;
	}
	case SYS_auditsys: {
		if (a != BSM_AUDITCTL || b != A_GETCOND)
			return -ENOTSUP;
		int state = AUC_DISABLED;
		if (d < sizeof (state))
			return -EINVAL;
		return -copyout(&state, (void *)(uintptr_t)c, sizeof (state));
	}
	case SYS_ulimit:
		return a == UL_GDESLIM ? BOOT_NFDS : -ENOTSUP;
	case SYS_pgrpsys:
		return group_call(a, b, c);
	case SYS_kill:
		/* PID 1 is outside a child's signal domain. */
		if (a == 1 && curproc->p_pid != 1 && b > 0 && b < NSIG)
			return -EPERM;
		if (b == SIGUSR1 && a == curproc->p_ppid && a > 1)
			return signal_launcher();
		return b ? -ENOTSUP : group_call(-1, a, 0);
	case SYS_getcwd:
		if (b <= strlen(boot_cwd))
			return -ERANGE;
		return -copyout(boot_cwd, (void *)(uintptr_t)a, strlen(boot_cwd) + 1);
	case SYS_time:
		return gtime();
	case SYS_privsys:
		if (a == PRIVSYS_GETPPRIV || a == PRIVSYS_SETPPRIV) {
			priv_set_t set;
			cred_t *cr = curproc->p_cred;
			if (e < sizeof (set))
				return -ENOMEM;
			if (c >= PRIV_NSET)
				return -EINVAL;
			if (a == PRIVSYS_GETPPRIV)
				return -copyout(priv_getset(cr, c), (void *)(uintptr_t)d, sizeof (set));
			if (!PRIV_VALIDOP(b))
				return -EINVAL;
			if (copyin((void *)(uintptr_t)d, &set, sizeof (set)))
				return -EFAULT;
			if (c == PRIV_LIMIT || c == PRIV_INHERITABLE) {
				/* Service launchers may shrink these sets only. */
				if (b != PRIV_SET)
					return -ENOTSUP;
				if (!priv_issubset(&set, priv_getset(cr, c)))
					return -EPERM;
				priv_set_PA(cr);
				CR_PRIVS(cr)->crprivs[c] = set;
				return 0;
			}
			if (b != PRIV_OFF && !priv_issubset(&set, &CR_OPPRIV(cr)))
				return -EPERM;

			/* Each guest process owns its credential. Materialize
			 * root's observed sets before the first change. */
			priv_set_PA(cr);
			priv_set_t *target = &CR_PRIVS(cr)->crprivs[c];
			if (b == PRIV_OFF) {
				priv_inverse(&set);
				priv_intersect(&set, target);
			} else if (b == PRIV_ON) {
				priv_union(&set, target);
			} else {
				*target = set;
			}
			if (c == PRIV_PERMITTED)
				priv_intersect(target, &CR_EPRIV(cr));
			return 0;
		}
		if (a == PRIVSYS_GETIMPLINFO)
			return -copyout(priv_info, (void *)(uintptr_t)d,
			    e < privinfosize ? e : privinfosize);
		return a == PRIVSYS_ISSETUGID ? ((curproc->p_flag & SUGID) != 0) : -ENOTSUP;
	case SYS_umask:
		return umask(a);
	case SYS_zone:
		if (a == ZONE_LIST) {
			uint_t count, actual = 1;
			void *num = (void *)(uintptr_t)c;
			if (copyin(num, &count, sizeof (count)) ||
			    copyout(&actual, num, sizeof (actual)))
				return -EFAULT;
			if (b && count && copyout(&boot_zone.zone_id,
			    (void *)(uintptr_t)b, sizeof (zoneid_t)))
				return -EFAULT;
			return 0;
		}
		if (a == ZONE_GETATTR && b == boot_zone.zone_id && c == ZONE_ATTR_STATUS) {
			size_t size = sizeof (zone_status_t);
			if (d && e && copyout(&boot_zone.zone_status, (void *)(uintptr_t)d,
			    e < size ? e : size))
				return -EFAULT;
			return size;
		}
		if (a == ZONE_LOOKUP) {
			if (!b)
				return boot_zone.zone_id;
			char name[ZONENAME_MAX];
			int err = copyinstr((void *)(uintptr_t)b, name, sizeof (name), NULL);
			if (err)
				return -err;
			return !strcmp(name, boot_zone.zone_name) ? boot_zone.zone_id : -EINVAL;
		}
		if (a == ZONE_GETATTR && b == boot_zone.zone_id && c == ZONE_ATTR_NAME) {
			size_t size = strlen(boot_zone.zone_name) + 1;
			if (d && e && copyout(boot_zone.zone_name, (void *)(uintptr_t)d,
			    e < size ? e : size))
				return -EFAULT;
			return size;
		}
		if (a == ZONE_GETATTR && b == boot_zone.zone_id && c == ZONE_ATTR_PRIVSET) {
			size_t size = sizeof (priv_set_t);
			if (d && copyout(boot_zone.zone_privset, (void *)(uintptr_t)d,
			    e < size ? e : size))
				return -EFAULT;
			return size;
		}
		if (a == ZONE_GETATTR && b == boot_zone.zone_id && c == ZONE_ATTR_INITPID) {
			pid_t id = boot_zone.zone_proc_initpid;
			int err = copyout(&id, (void *)(uintptr_t)d, e < sizeof (id) ? e : sizeof (id));
			return err ? -err : (int)sizeof (id);
		}
		return -ENOTSUP;
	default:
		return -ENOSYS;
	}
}

__attribute__((import_module("user"), import_name("segment")))
extern void segment(uint32_t, uint32_t, const void *, uint32_t, uint32_t);

/* Growth only. Preserve any existing data on the last partial ELF page. */
__attribute__((export_name("brk32")))
int
brk32(uint32_t base, uint32_t requested)
{
	proc_t *p = curproc;
	if (p->p_zone != &boot_zone || !base || base >= 0x40000000)
		return -EINVAL;
	if (!p->p_brkbase)
		p->p_brkbase = (caddr_t)(uintptr_t)base;
	if ((uintptr_t)p->p_brkbase != base)
		return -EINVAL;
	uint32_t old = base + p->p_brksize;
	if (!requested)
		return old;
	if (requested < old || requested >= 0x40000000 ||
	    requested - base > (zvol_writer() ? 208 : 32) * 1024 * 1024)
		return -ENOMEM;
	uint32_t from = (old + 4095) & ~4095;
	if (requested > from)
		segment(from, requested - from, NULL, 0, 3);
	p->p_brksize = requested - base;
	return 0;
}
