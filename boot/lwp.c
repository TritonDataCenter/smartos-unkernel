/* Cooperative i386 LWPs. A process shares one running worker and VM.
 * Save the worker fields that belong to its current user thread. */
#include <sys/param.h>
#include <sys/sysmacros.h>
#include <sys/systm.h>
#include <sys/cpuvar.h>
#include <sys/errno.h>
#include <sys/lwp.h>
#include <sys/ucontext.h>
#include "host.h"

#include "contracts.h"
extern caddr32_t user_stack;

enum state { EMPTY, SUSPENDED, READY, PARKED, PARKED_STOPPED, DOOR_SERVER, DOOR_UNREF_WAIT, SIGNAL_WAIT, EVENT_WAIT };
struct context {
	klwp_t *lwp;
	k_sigset_t mask;
	caddr32_t stack;
	uint8_t unpark;
	hrtime_t deadline;
	uint32_t timeout;
	int error;
	enum state state;
	unsigned flags;
	greg32_t regs[_NGREG32];
};

static struct group {
	struct context slots[NLWP_BOOT];
	klwp_t extra[NLWP_BOOT - 1];
	klwp_t *initial;
} groups[BOOT_CHILDREN + 1];

void
lwp_start(void)
{
	struct group *g = &groups[boot_slot];
	bzero(g, sizeof (*g));
	g->initial = curthread->t_lwp;
	struct context *first = &g->slots[curthread->t_tid - 1];
	first->lwp = g->initial;
	first->state = READY;
}

void
lwp_reset(void)
{
	curthread->t_tid = curproc->p_lwpid = 1;
	curproc->p_lwpcnt = curproc->p_lwprcnt = 1;
	CPU->cpu_lwp = curthread->t_lwp = groups[boot_slot].initial;
	lwp_start();
}

/* libc setup_context passes the new TLS base in ESP, the stack in UESP.
 * See syslwp_create in common/syscall/lwp_create.c. */
__attribute__((export_name("createLwp")))
int
create_lwp(uint32_t addr, unsigned flags, uint32_t out)
{
	ucontext32_t uc;
	if (flags & ~(LWP_SUSPENDED | LWP_DETACHED | LWP_DAEMON))
		return -EINVAL;
	if (copyin((void *)(uintptr_t)addr, &uc, sizeof (uc)))
		return -EFAULT;
	if (!(uc.uc_flags & UC_CPU) || uc.uc_mcontext.gregs[GS] != ((56 << 3) | 3))
		return -ENOTSUP;
	id_t id = curproc->p_lwpid + 1;
	if (id > NLWP_BOOT)
		return -EAGAIN;
	if (out && copyout(&id, (void *)(uintptr_t)out, sizeof (id)))
		return -EFAULT;
	struct group *g = &groups[boot_slot];
	struct context *c = &g->slots[id - 1];
	c->lwp = &g->extra[id - 2];
	c->lwp->lwp_thread = curthread;
	c->lwp->lwp_procp = curproc;
	c->flags = flags;
	c->state = (flags & LWP_SUSPENDED) ? SUSPENDED : READY;
	sigutok(&uc.uc_sigmask, &c->mask);
	bcopy(uc.uc_mcontext.gregs, c->regs, sizeof (c->regs));
	boot_ct_lwp(id);
	curproc->p_lwpid = id;
	curproc->p_lwpcnt++;
	if (c->state == READY)
		curproc->p_lwprcnt++;
	return id;
}

__attribute__((export_name("lwpRegs")))
uintptr_t
lwp_regs(unsigned id)
{
	if (!id || id > curproc->p_lwpid)
		return 0;
	return (uintptr_t)groups[boot_slot].slots[id - 1].regs;
}

/* libc suspends other LWPs around fork1, including parked waiters. */
__attribute__((export_name("suspendLwp")))
int
suspend_lwp(unsigned id)
{
	if (!id || id > curproc->p_lwpid)
		return -ESRCH;
	if (id == curthread->t_tid)
		return -ENOTSUP;
	struct context *c = &groups[boot_slot].slots[id - 1];
	if (c->state == EMPTY)
		return -ESRCH;
	if (c->state == PARKED)
		c->state = PARKED_STOPPED;
	else if (c->state == READY) {
		c->state = SUSPENDED;
		curproc->p_lwprcnt--;
	}
	return 0;
}

__attribute__((export_name("continueLwp")))
int
continue_lwp(unsigned id, int detach)
{
	if (!id || id > curproc->p_lwpid)
		return -ESRCH;
	struct context *c = &groups[boot_slot].slots[id - 1];
	if (c->state == EMPTY)
		return -ESRCH;
	if (detach) {
		if (c->flags & LWP_DETACHED)
			return -EINVAL;
		c->flags |= LWP_DETACHED;
	} else if (c->state == PARKED_STOPPED) {
		c->state = PARKED;
	} else if (c->state == SUSPENDED) {
		c->state = READY;
		curproc->p_lwprcnt++;
	}
	return 0;
}

static int
finish_timeout(struct context *c, hrtime_t now)
{
	if (!c->timeout)
		return 0;
	hrtime_t left = MAX(0, c->deadline - now);
	timespec32_t ts = { left / NANOSEC, left % NANOSEC };
	uint32_t addr = c->timeout;
	c->timeout = 0;
	if (copyout(&ts, (void *)(uintptr_t)addr, sizeof (ts)))
		return -EFAULT;
	return left ? 0 : -ETIME;
}

/* Return the earliest pending deadline and make expired waiters runnable. */
static hrtime_t
expire_waiters(struct context *slots)
{
	hrtime_t now = gethrtime(), first = INT64_MAX;
	for (struct context *c = slots; c < slots + NLWP_BOOT; c++) {
		if (c->state != PARKED || !c->timeout)
			continue;
		if (c->deadline > now) {
			first = MIN(first, c->deadline);
			continue;
		}
		c->error = finish_timeout(c, now);
		c->state = READY;
		curproc->p_lwprcnt++;
	}
	return first;
}

__attribute__((export_name("parkError")))
int
park_error(void)
{
	struct context *c = &groups[boot_slot].slots[curthread->t_tid - 1];
	int error = c->error;
	c->error = 0;
	return error;
}

/* Switch at explicit scheduling points. A zero result means there is
 * no other runnable LWP. Keep the current context intact in that case. */
__attribute__((export_name("switchLwp")))
int
switch_lwp(int park)
{
	struct context *slots = groups[boot_slot].slots;
	(void) expire_waiters(slots);
	unsigned from = curthread->t_tid - 1, to = from;
	do {
		to = (to + 1) % NLWP_BOOT;
		if (to == from)
			return 0;
	} while (slots[to].state != READY);
	struct context *old = slots + from, *next = slots + to;
	old->mask = curthread->t_hold;
	old->stack = user_stack;
	old->unpark = curthread->t_unpark;
	if (park) {
		switch (park) {
		case 2: old->state = DOOR_SERVER; break;
		case 3: old->state = DOOR_UNREF_WAIT; break;
		case 4: old->state = SIGNAL_WAIT; break;
		case 5: old->state = EVENT_WAIT; break;
		default: old->state = PARKED; break;
		}
		curproc->p_lwprcnt--;
	}
	curthread->t_tid = to + 1;
	curthread->t_hold = next->mask;
	curthread->t_unpark = next->unpark;
	CPU->cpu_lwp = curthread->t_lwp = next->lwp;
	user_stack = next->stack;
	return to + 1;
}

/* syslwp_park's permit operations. A wake before park is consumed once. */
__attribute__((export_name("unpark")))
int
unpark(unsigned id, int cancel)
{
	if (!id || id > curproc->p_lwpid)
		return -ESRCH;
	struct context *c = &groups[boot_slot].slots[id - 1];
	if (c->state == EMPTY)
		return -ESRCH;
	if (id == curthread->t_tid)
		curthread->t_unpark = !cancel;
	else if (!cancel && (c->state == PARKED_STOPPED || c->state == PARKED)) {
		c->error = finish_timeout(c, gethrtime());
		if (c->state == PARKED_STOPPED)
			c->state = SUSPENDED;
		else {
			c->state = READY;
			curproc->p_lwprcnt++;
		}
	} else {
		c->unpark = !cancel;
	}
	return 0;
}

__attribute__((import_module("host"), import_name("idle")))
extern void idle_ns(hrtime_t);

__attribute__((export_name("park")))
int
boot_park(unsigned wake, uint32_t addr)
{
	if (wake)
		(void) unpark(wake, 0);
	struct context *slots = groups[boot_slot].slots;
	struct context *self = slots + curthread->t_tid - 1;
	if (addr) {
		timespec32_t ts;
		if (copyin((void *)(uintptr_t)addr, &ts, sizeof (ts)))
			return -EFAULT;
		if (ts.tv_sec < 0 || (unsigned)ts.tv_nsec >= NANOSEC)
			return -EINVAL;
		self->deadline = gethrtime() + (hrtime_t)ts.tv_sec * NANOSEC + ts.tv_nsec;
		self->timeout = addr;
	}
	if (curthread->t_unpark) {
		curthread->t_unpark = 0;
		/* A permit wins over a simultaneous timeout. */
		int error = finish_timeout(self, gethrtime());
		return error == -EFAULT ? error : switch_lwp(0);
	}
	for (;;) {
		hrtime_t first = expire_waiters(slots);
		if (addr && self->deadline <= gethrtime())
			return finish_timeout(self, gethrtime());
		int next = switch_lwp(1);
		if (next)
			return next;
		if (addr)
			first = MIN(first, self->deadline);
		if (first == INT64_MAX)
			return -EAGAIN;
		hrtime_t left = first - gethrtime();
		if (left > 0)
			idle_ns(left);
	}
}

unsigned
door_waiters(void)
{
	unsigned waiting = 0;
	for (unsigned i = 0; i < NLWP_BOOT; i++)
		if (groups[boot_slot].slots[i].state == DOOR_SERVER)
			waiting++;
	return waiting;
}
