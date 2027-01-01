/* Cooperative x86 LWPs. A process shares one running worker and VM.
 * Save the worker fields that belong to its current user thread. */
#include <sys/param.h>
#include <sys/sysmacros.h>
#include <sys/systm.h>
#include <sys/cpuvar.h>
#include <sys/errno.h>
#include <sys/lwp.h>
#include <sys/schedctl.h>
#include <sys/ucontext.h>
#include "host.h"

#include "contracts.h"
#include "ports.h"
#include "pipe.h"
#include "devpoll.h"
extern caddr32_t user_stack;

extern void reset_timer(void);
extern void reset_delivery(void);

enum state { EMPTY, SLEEPING, SUSPENDED, READY, PARKED, PARKED_STOPPED, DOOR_SERVER, DOOR_UNREF_WAIT, SIGNAL_WAIT, EVENT_WAIT, PORT_WAIT, DOOR_CLIENT, JOIN_WAIT, COND_WAIT, MUTEX_WAIT, DP_WAIT, PIPE_WAIT };
struct context {
	klwp_t *lwp;
	k_sigset_t mask;
	caddr32_t stack;
	uint8_t unpark;
	hrtime_t deadline;
	uint32_t timeout;
	uint32_t sched;
	int error;
	struct event_queue *queue;
	struct devpoll_wait poll;
	struct {
		unsigned fd, size;
		uint32_t addr;
		int write;
	} pipe;
	uint32_t event_addr;
	uint32_t wait_addr, owner;
	hrtime_t port_deadline;
	enum state state;
	unsigned flags;
	unsigned join_id;
	uint32_t departed;
	union {
		greg32_t compat[_NGREG32];
		greg_t native[_NGREG];
	} regs;
};

static struct group {
	struct context slots[NLWP_BOOT];
	klwp_t extra[NLWP_BOOT - 1];
	klwp_t *initial;
	uint8_t zombie[NLWP_BOOT];
	hrtime_t boot_poll_wait;
} groups[BOOT_CHILDREN + 1];

void
lwp_start(void)
{
	struct group *g = &groups[boot_slot];
	bzero(g, sizeof (*g));
	reset_timer();
	reset_delivery();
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
	curthread->t_lwp->lwp_sigaltstack = (stack_t){ .ss_flags = SS_DISABLE };
	lwp_start();
}

/* libc setup_context passes the new TLS base in ESP, the stack in UESP.
 * Native libc sets REG_FSBASE directly and passes ulwp in REG_RDI.
 * See syslwp_create in common/syscall/lwp_create.c. */
__attribute__((export_name("createLwp")))
int
create_lwp(uint32_t addr, unsigned flags, uint32_t out)
{
	union {
		ucontext32_t compat;
		ucontext_t native;
	} uc;
	int wide = curproc->p_model == DATAMODEL_LP64;
	size_t size = wide ? sizeof (uc.native) : sizeof (uc.compat);
	if (flags & ~(LWP_SUSPENDED | LWP_DETACHED | LWP_DAEMON))
		return -EINVAL;
	if (copyin((void *)(uintptr_t)addr, &uc, size))
		return -EFAULT;
	if (wide) {
		greg_t *r = uc.native.uc_mcontext.gregs;
		if (!(uc.native.uc_flags & UC_CPU) || r[REG_FS] || r[REG_GS])
			return -ENOTSUP;
		if ((uint64_t)(r[REG_RIP] | r[REG_RSP] | r[REG_FSBASE] |
		    r[REG_GSBASE]) > UINT32_MAX)
			return -EFAULT;
	} else if (!(uc.compat.uc_flags & UC_CPU) ||
	    uc.compat.uc_mcontext.gregs[GS] != ((56 << 3) | 3))
		return -ENOTSUP;
	id_t id = curproc->p_lwpid + 1;
	if (id > NLWP_BOOT) {
		for (id = 2; id <= NLWP_BOOT; id++)
			if (groups[boot_slot].slots[id - 1].state == EMPTY &&
			    !groups[boot_slot].zombie[id - 1])
				break;
		if (id > NLWP_BOOT)
			return -EAGAIN;
	}
	if (out && copyout(&id, (void *)(uintptr_t)out, sizeof (id)))
		return -EFAULT;
	struct group *g = &groups[boot_slot];
	struct context *c = &g->slots[id - 1];
	c->lwp = &g->extra[id - 2];
	c->lwp->lwp_sigaltstack = (stack_t){ .ss_flags = SS_DISABLE };
	c->lwp->lwp_thread = curthread;
	c->lwp->lwp_procp = curproc;
	c->flags = flags;
	c->state = (flags & LWP_SUSPENDED) ? SUSPENDED : READY;
	if (wide) {
		sigutok(&uc.native.uc_sigmask, &c->mask);
		bcopy(uc.native.uc_mcontext.gregs, c->regs.native, sizeof (c->regs.native));
	} else {
		sigutok(&uc.compat.uc_sigmask, &c->mask);
		bcopy(uc.compat.uc_mcontext.gregs, c->regs.compat, sizeof (c->regs.compat));
	}
	boot_ct_lwp(id);
	if (id > curproc->p_lwpid)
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
	struct context *c = &groups[boot_slot].slots[id - 1];
	return c->state == EMPTY ? 0 : (uintptr_t)&c->regs;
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

static int wake_joiners(struct group *, unsigned, int);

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
		(void) wake_joiners(&groups[boot_slot], id, 1);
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
	void *addr = (void *)(uintptr_t)c->timeout;
	c->timeout = 0;
	if (curproc->p_model == DATAMODEL_LP64) {
		timespec_t ts = { left / NANOSEC, left % NANOSEC };
		if (copyout(&ts, addr, sizeof (ts)))
			return -EFAULT;
	} else {
		timespec32_t ts = { left / NANOSEC, left % NANOSEC };
		if (copyout(&ts, addr, sizeof (ts)))
			return -EFAULT;
	}
	return left ? 0 : -ETIME;
}

/* Return the earliest pending deadline and make expired waiters runnable. */
/* While this worker is idle, a relay can gain credit or receive data
 * independently of the guest LWPs. Yield to the worker's event loop
 * without extending the original timeout or delaying an earlier peer. */
static hrtime_t
poll_deadline(struct devpoll_wait *wait, hrtime_t now)
{
	return wait->remote && wait->deadline != INT64_MAX ?
	    MIN(wait->deadline, now + 10 * (NANOSEC / 1000)) : wait->deadline;
}

static hrtime_t
expire_waiters(struct context *slots)
{
	hrtime_t now = gethrtime(), first = INT64_MAX;
	for (struct context *c = slots; c < slots + NLWP_BOOT; c++) {
		if (c->state == PIPE_WAIT) {
			struct pipe_end *end = fd_pipe(c->pipe.fd);
			int count = end ? pipe_io(end, c->pipe.write,
			    c->pipe.addr, c->pipe.size) : -EBADF;
			if (count != -EAGAIN) {
				c->error = count > 0 ? count + 1 : count;
				c->state = READY;
				curproc->p_lwprcnt++;
			}
			continue;
		}
		if (c->state == DP_WAIT) {
			int count = devpoll_pending(&c->poll);
			if (count == -EAGAIN) {
				first = MIN(first, poll_deadline(&c->poll, now));
			} else {
				/* parkError reserves 1 for port_getn timeout. */
				c->error = count > 0 ? count + 1 : count;
				c->state = READY;
				curproc->p_lwprcnt++;
			}
			continue;
		}
		if (c->state == PORT_WAIT && c->port_deadline) {
			if (c->port_deadline > now) {
				first = MIN(first, c->port_deadline);
			} else {
				c->queue = NULL;
				c->error = 1; /* port_getn reports ETIME in the second return register */
				c->state = READY;
				curproc->p_lwprcnt++;
			}
			continue;
		}
		if (c->state != SLEEPING && !(c->state == COND_WAIT && c->deadline) &&
		    !(c->state == PARKED && c->timeout))
			continue;
		if (c->deadline > now) {
			first = MIN(first, c->deadline);
			continue;
		}
		c->error = c->state == COND_WAIT ? -ETIME :
		    c->state == SLEEPING ? 0 : finish_timeout(c, now);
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

static void
sched_state(struct context *c, ushort_t state)
{
	if (c->sched)
		(void) copyout(&state, (void *)(uintptr_t)c->sched, sizeof (state));
}

__attribute__((export_name("schedPage")))
int
sched_page(uint32_t base)
{
	_Static_assert(NLWP_BOOT * sizeof (sc_shared_t) <= 4096, "schedctl page");
	unsigned id = curthread->t_tid - 1;
	struct context *c = &groups[boot_slot].slots[id];
	if (c->sched)
		return c->sched;
	uint32_t addr = base + id * sizeof (sc_shared_t);
	sc_shared_t sc = { .sc_state = SC_ONPROC };
	if (copyout(&sc, (void *)(uintptr_t)addr, sizeof (sc)))
		return -EFAULT;
	c->sched = addr;
	return addr;
}

static int
switch_to(unsigned to, int park)
{
	struct context *slots = groups[boot_slot].slots;
	unsigned from = curthread->t_tid - 1;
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
		case 6: old->state = PORT_WAIT; break;
		case 7: old->state = DOOR_CLIENT; break;
		case 8: old->state = JOIN_WAIT; break;
		case 9: old->state = SLEEPING; break;
		case 10: old->state = COND_WAIT; break;
		case 11: old->state = MUTEX_WAIT; break;
		case 12: old->state = DP_WAIT; break;
		case 13: old->state = PIPE_WAIT; break;
		default: old->state = PARKED; break;
		}
		curproc->p_lwprcnt--;
	}
	sched_state(old, park ? SC_SLEEP : SC_RUN);
	sched_state(next, SC_ONPROC);
	curthread->t_tid = to + 1;
	curthread->t_hold = next->mask;
	curthread->t_unpark = next->unpark;
	CPU->cpu_lwp = curthread->t_lwp = next->lwp;
	user_stack = next->stack;
	return to + 1;
}

/* Only lend an inactive, runnable register set. The dispatcher cannot
 * re-enter this kernel until both CPUs have returned from user mode. */
__attribute__((export_name("readyPeer")))
unsigned
ready_peer(void)
{
	if (curproc->p_lwprcnt < 2)
		return 0;
	struct context *slots = groups[boot_slot].slots;
	for (unsigned id = 1; id <= curproc->p_lwpid; id++)
		if (id != curthread->t_tid && slots[id - 1].state == READY &&
		    !slots[id - 1].error)
			return id;
	return 0;
}

/* Switch at explicit scheduling points. A zero result means there is
 * no other runnable LWP. Keep the current context intact in that case. */
__attribute__((export_name("switchLwp")))
int
switch_lwp(int park)
{
	struct context *slots = groups[boot_slot].slots;
	/* The peer can have made a watched pipe ready since the last
	 * switch. Only this process can copy into its waiters' buffers. */
	for (struct context *c = slots; c < slots + NLWP_BOOT; c++) {
		if (c->state == PORT_WAIT && port_ready(c->queue))
			wake_port(c->queue, 0);
	}
	(void) expire_waiters(slots);
	unsigned from = curthread->t_tid - 1, to = from;
	do {
		to = (to + 1) % NLWP_BOOT;
		if (to == from)
			return 0;
	} while (slots[to].state != READY);
	return switch_to(to, park);
}

static int
departed_id(unsigned id, uint32_t addr)
{
	return addr && copyout(&id, (void *)(uintptr_t)addr, sizeof (id)) ? -EFAULT : 0;
}

/* Join a secondary LWP. Like a port wait, a positive return
 * names the runnable peer to switch to, not a user-space return value. */
__attribute__((export_name("waitLwp")))
int
wait_lwp(unsigned id, uint32_t addr)
{
	struct group *g = &groups[boot_slot];
	if (!id && curthread->t_tid != 1)
		return -ENOTSUP;
	if (!id) {
		/* thr_join(0) waits for any undetached peer. A pipe waiter
		 * may need its parent process to produce data before it can exit. */
		int pipe = 0, live = 0;
		for (unsigned i = 2; i <= curproc->p_lwpid; ++i) {
			if (g->zombie[i - 1]) {
				g->zombie[i - 1] = 0;
				return departed_id(i, addr);
			}
			struct context *peer = &g->slots[i - 1];
			if (i != curthread->t_tid && peer->state != EMPTY &&
			    !(peer->flags & LWP_DETACHED)) {
				live++;
				pipe |= peer->state == PIPE_WAIT;
			}
		}
		if (!live)
			return -ESRCH;
		struct context *self = &g->slots[curthread->t_tid - 1];
		int next = switch_lwp(8);
		if (!next)
			return pipe ? -EAGAIN : -EDEADLK;
		self->join_id = 0;
		self->departed = addr;
		return next;
	}
	if (id == 1)
		return -ENOTSUP;
	if (id == curthread->t_tid)
		return -EDEADLK;
	if (id > curproc->p_lwpid)
		return -ESRCH;
	if (g->zombie[id - 1]) {
		g->zombie[id - 1] = 0;
		return departed_id(id, addr);
	}
	struct context *target = &g->slots[id - 1];
	if (target->state == EMPTY || (target->flags & LWP_DETACHED))
		return -ESRCH;
	struct context *self = &g->slots[curthread->t_tid - 1];
	int next = switch_lwp(8);
	if (!next)
		return -EDEADLK;
	self->join_id = id;
	self->departed = addr;
	return next;
}

static int
wake_joiners(struct group *g, unsigned id, int detached)
{
	int consumed = detached;
	for (struct context *c = g->slots; c < g->slots + NLWP_BOOT; c++) {
		if (c->state != JOIN_WAIT || c->join_id != id)
			continue;
		c->error = consumed ? -ESRCH : departed_id(id, c->departed);
		consumed = 1;
		c->state = READY;
		sched_state(c, SC_RUN);
		curproc->p_lwprcnt++;
	}
	if (!consumed) {
		for (struct context *c = g->slots; c < g->slots + NLWP_BOOT; c++) {
			if (c->state != JOIN_WAIT || c->join_id)
				continue;
			c->error = departed_id(id, c->departed);
			c->state = READY;
			sched_state(c, SC_RUN);
			curproc->p_lwprcnt++;
			return 1;
		}
	}
	return consumed;
}

/* A final worker thread can finish before a sleeping or polling peer
 * wakes. Return a relative delay to the host without switching away
 * from the exiting thread or suspending on a shared kernel stack. */
__attribute__((export_name("exitDelay")))
hrtime_t
exit_delay(void)
{
	struct context *slots = groups[boot_slot].slots;
	hrtime_t first = expire_waiters(slots);
	for (unsigned i = 0; i < NLWP_BOOT; i++)
		if (i + 1 != curthread->t_tid && slots[i].state == READY)
			return 0;
	return first == INT64_MAX ? -1 : MAX(0, first - gethrtime());
}

__attribute__((export_name("exitLwp")))
int
exit_lwp(void)
{
	id_t id = curthread->t_tid;
	struct group *g = &groups[boot_slot];
	struct context *old = &g->slots[id - 1];
	if (old->lwp == g->initial)
		return -ENOTSUP;
	int consumed = wake_joiners(g, id, old->flags & LWP_DETACHED);
	int next = switch_lwp(1);
	if (!next)
		return -EAGAIN;
	g->zombie[id - 1] = !consumed;
	sched_state(old, SC_FREE);
	boot_ct_lwp_exit(id);
	bzero(old->lwp, sizeof (*old->lwp));
	bzero(old, sizeof (*old));
	curproc->p_lwpcnt--;
	return next;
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
			sched_state(c, SC_RUN);
			curproc->p_lwprcnt++;
		}
	} else {
		c->unpark = !cancel;
	}
	return 0;
}

__attribute__((import_module("host"), import_name("idle")))
extern int idle_ns(hrtime_t);

/* A peer LWP can still be feeding a child's stdin while this one
 * drains stderr. Keep the pending I/O in the calling process's VM. */
__attribute__((export_name("waitPipe")))
int
wait_pipe(unsigned fd, int write, uint32_t addr, unsigned size)
{
	struct context *self = &groups[boot_slot].slots[curthread->t_tid - 1];
	self->pipe.fd = fd;
	self->pipe.write = write;
	self->pipe.addr = addr;
	self->pipe.size = size;
	return switch_lwp(13);
}

/* A peer may close and reuse this descriptor before our next switch. */
void
cancel_pipe_wait(unsigned fd)
{
	struct context *slots = groups[boot_slot].slots;
	for (struct context *c = slots; c < slots + NLWP_BOOT; c++)
		if (c->state == PIPE_WAIT && c->pipe.fd == fd)
			c->pipe.fd = UINT32_MAX;
}

/* A timer or computation LWP can be the last one to block while
 * another thread polls a local listener or an indefinite event stream.
 * A timed stream read must still observe its deadline. */
struct devpoll *
sleeping_listener(void)
{
	struct context *slots = groups[boot_slot].slots;
	for (struct context *c = slots; c < slots + NLWP_BOOT; c++)
		if (c->state == DP_WAIT &&
		    devpoll_socket(c->poll.poll, c->poll.deadline == INT64_MAX))
			return c->poll.poll;
	return NULL;
}

__attribute__((export_name("waitDevpoll")))
int
wait_devpoll(unsigned fd, uint32_t addr, int inspect)
{
	struct context *slots = groups[boot_slot].slots;
	struct context *self = slots + curthread->t_tid - 1;
	int err = devpoll_arm(&self->poll, fd, addr);
	if (err)
		return err;
	for (;;) {
		int to = switch_lwp(12);
		if (to)
			return to;
		int count = devpoll_pending(&self->poll);
		if (count != -EAGAIN) {
			if (count <= 0)
				return count;
			self->error = count + 1; /* resume via parkError */
			return 0;
		}
		hrtime_t first = expire_waiters(slots);
		hrtime_t now = gethrtime();
		first = MIN(first, poll_deadline(&self->poll, now));
		if (inspect && first > now && devpoll_socket(self->poll.poll, 0))
			return -EAGAIN;
		if (first == INT64_MAX)
			return -ENOTSUP;
		/* A service retry loop can otherwise occupy the entire offline
		 * startup worker. Leave the syscall unanswered for inspection
		 * before this image would spend over ten seconds asleep here. */
		if (inspect && first > now) {
			hrtime_t *spent = &groups[boot_slot].boot_poll_wait;
			if (first - now > 10LL * NANOSEC - *spent)
				return -ETIME;
			*spent += first - now;
		}
		if (first > now && idle_ns(first - now))
			return -EINTR;
	}
}
extern hrtime_t boot_sleep_ns(uint32_t);

/* nanosleep has no unpark permit and never writes the request back.
 * If no peer can run, the caller uses clockCall's normal idle path. */
__attribute__((export_name("sleepLwp")))
int
sleep_lwp(uint32_t addr)
{
	hrtime_t ns = boot_sleep_ns(addr);
	if (ns < 0)
		return (int)ns;
	struct context *self = &groups[boot_slot].slots[curthread->t_tid - 1];
	self->deadline = gethrtime() + ns;
	return switch_lwp(9);
}

/* The worker can schedule another process while this LWP sleeps. */
__attribute__((export_name("sleepDeadline")))
hrtime_t
sleep_deadline(void)
{
	return groups[boot_slot].slots[curthread->t_tid - 1].deadline;
}

__attribute__((export_name("park")))
int
boot_park(unsigned wake, uint32_t addr, int defer)
{
	if (wake)
		(void) unpark(wake, 0);
	struct context *slots = groups[boot_slot].slots;
	struct context *self = slots + curthread->t_tid - 1;
	if (self->sched) {
		sc_shared_t sc;
		if (copyin((void *)(uintptr_t)self->sched, &sc, sizeof (sc)))
			return -EFAULT;
		if (!(sc.sc_flgs & SC_PARK_FLG)) {
			curthread->t_unpark = 0;
			return -EINTR;
		}
	}
	if (addr) {
		timespec_t ts;
		if (curproc->p_model == DATAMODEL_LP64) {
			if (copyin((void *)(uintptr_t)addr, &ts, sizeof (ts)))
				return -EFAULT;
		} else {
			timespec32_t small;
			if (copyin((void *)(uintptr_t)addr, &small, sizeof (small)))
				return -EFAULT;
			ts.tv_sec = small.tv_sec;
			ts.tv_nsec = small.tv_nsec;
		}
		hrtime_t now = gethrtime();
		if (ts.tv_sec < 0 || (uint64_t)ts.tv_nsec >= NANOSEC ||
		    ts.tv_sec > (INT64_MAX - now - ts.tv_nsec) / NANOSEC)
			return -EINVAL;
		self->deadline = now + ts.tv_sec * NANOSEC + ts.tv_nsec;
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
		if (defer == 1)
			return -EAGAIN;
		if (defer == 2 && first - gethrtime() > 100 * (NANOSEC / 1000) &&
		    sleeping_listener())
			return -EAGAIN;
		if (first == INT64_MAX) {
			self->timeout = 0;
			return -EAGAIN;
		}
		hrtime_t left = first - gethrtime();
		if (left > 0 && idle_ns(left))
			return -EINTR;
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

/* Save the destination in the sleeping LWP. Only the active address
 * space can receive events, since user pointers belong to its VM. */
__attribute__((export_name("waitPort")))
int
wait_port(unsigned fd, uint32_t addr, uint32_t timeout)
{
	struct context *c = &groups[boot_slot].slots[curthread->t_tid - 1];
	struct event_queue *q = fd_port(fd);
	if (!q)
		return -EBADF;
	c->port_deadline = 0;
	if (timeout) {
		timespec32_t ts;
		if (copyin((void *)(uintptr_t)timeout, &ts, sizeof (ts)))
			return -EFAULT;
		if (ts.tv_sec < 0 || (unsigned)ts.tv_nsec >= NANOSEC)
			return -EINVAL;
		c->port_deadline = gethrtime() + (hrtime_t)ts.tv_sec * NANOSEC + ts.tv_nsec;
	}
	int to = switch_lwp(6);
	if (to) {
		c->queue = q;
		c->event_addr = addr;
	}
	return to;
}

void
wake_port(struct event_queue *q, int closed)
{
	for (unsigned i = 0; i < NLWP_BOOT; i++) {
		struct context *c = &groups[boot_slot].slots[i];
		if (c->state != PORT_WAIT || c->queue != q)
			continue;
		c->error = closed ? -EBADF : receive_port(q, c->event_addr);
		c->queue = NULL;
		c->state = READY;
		curproc->p_lwprcnt++;
		if (!c->error)
			break;
	}
}

/* Transfer an idle server process to another LWP parked in door_return.
 * Called only after a park found no runnable peer. */
__attribute__((export_name("reserveServer")))
int
reserve_server(void)
{
	struct context *slots = groups[boot_slot].slots;
	for (unsigned i = 0; i < NLWP_BOOT; i++) {
		if (slots[i].state != DOOR_SERVER)
			continue;
		slots[i].state = READY;
		curproc->p_lwprcnt++;
		return switch_to(i, 1);
	}
	return 0;
}

void
wake_client(unsigned id, int error)
{
	struct context *c = &groups[boot_slot].slots[id - 1];
	if (c->state != DOOR_CLIENT)
		__builtin_trap();
	c->state = READY;
	c->error = error;
	sched_state(c, SC_RUN);
	curproc->p_lwprcnt++;
}

#include "lwp_sync.h"
