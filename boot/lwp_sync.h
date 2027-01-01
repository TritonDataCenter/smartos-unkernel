/* Private x86 synchronization objects share their layout across guest
 * data models. Only the kernel worker dispatches syscalls, with every
 * user CPU stopped until release and queueing have both completed. */
#include <sys/synch.h>
#include <sys/synch32.h>

static int
private_cv(uint32_t addr)
{
	lwp_cond_t cv;
	if ((uint64_t)addr + sizeof (cv) > (1ULL << 32) ||
	    copyin((void *)(uintptr_t)addr, &cv, sizeof (cv)))
		return -EFAULT;
	return cv.cond_type == USYNC_THREAD ? 0 : -ENOTSUP;
}

static int
load_mutex(uint32_t lock, lwp_mutex_t *m)
{
	if ((uint64_t)lock + sizeof (*m) > (1ULL << 32) ||
	    copyin((void *)(uintptr_t)lock, m, sizeof (*m)))
		return -EFAULT;
	return (m->mutex_type & ~LOCK_ERRORCHECK) ? -ENOTSUP : 0;
}

/* An uncontended libc unlock runs in userland. When there are kernel
 * waiters, transfer the released lock directly to one LWP before it
 * resumes, preserving the waiters byte for the next unlock. */
static int
hand_off(uint32_t lock, lwp_mutex_t *m, int dropping)
{
	struct context *slots = groups[boot_slot].slots, *next = NULL;
	for (struct context *c = slots; c < slots + NLWP_BOOT; c++) {
		if (c->state != MUTEX_WAIT || c->wait_addr != lock)
			continue;
		if (next) {
			m->mutex_waiters = 1;
			break;
		}
		next = c;
		m->mutex_waiters = 0;
	}
	if (!next && !dropping)
		return 0;
	if (!dropping && m->mutex_lockw) {
		lwp_mutex_t *mp = (void *)(uintptr_t)lock;
		return subyte(&mp->mutex_waiters, 1) ? -EFAULT : 0;
	}
	if (!next)
		m->mutex_waiters = 0;
	m->mutex_lockw = !!next;
	m->mutex_owner = next ? next->owner : 0;
	m->mutex_ownerpid = 0;
	if (copyout(m, (void *)(uintptr_t)lock, sizeof (*m)))
		return -EFAULT;
	if (next) {
		next->state = READY;
		sched_state(next, SC_RUN);
		curproc->p_lwprcnt++;
	}
	return 0;
}

__attribute__((export_name("lwpMutex")))
int
lwp_mutex(uint32_t lock, uint32_t owner, int wake)
{
	lwp_mutex_t m;
	int err = load_mutex(lock, &m);
	if (err)
		return err;
	if (wake)
		return hand_off(lock, &m, 0);
	if (!m.mutex_lockw) {
		m.mutex_lockw = 1;
		m.mutex_owner = owner;
		return -copyout(&m, (void *)(uintptr_t)lock, sizeof (m));
	}
	lwp_mutex_t *mp = (void *)(uintptr_t)lock;
	if (subyte(&mp->mutex_waiters, 1))
		return -EFAULT;
	struct context *self = &groups[boot_slot].slots[curthread->t_tid - 1];
	self->wait_addr = lock;
	self->owner = owner;
	int next = switch_lwp(11);
	if (!next)
		(void) subyte(&mp->mutex_waiters, m.mutex_waiters);
	return next ? next : -EDEADLK;
}

__attribute__((export_name("condWait")))
int
cond_wait(uint32_t addr, uint32_t lock, uint32_t tsp)
{
	int err = private_cv(addr);
	if (err)
		return err;
	lwp_cond_t *cv = (void *)(uintptr_t)addr;
	lwp_mutex_t m;
	if ((err = load_mutex(lock, &m)) != 0)
		return err;
	if (!m.mutex_lockw)
		return -EPERM;
	hrtime_t delay = tsp ? boot_sleep_ns(tsp) : 0;
	if (delay < 0)
		return (int)delay;
	uint8_t hint;
	if (copyin(&cv->cond_waiters_kernel, &hint, 1) ||
	    subyte(&cv->cond_waiters_kernel, 1))
		return -EFAULT;
	lwp_mutex_t released = m;
	if (hand_off(lock, &released, 1)) {
		(void) subyte(&cv->cond_waiters_kernel, hint);
		return -EFAULT;
	}
	struct context *self = &groups[boot_slot].slots[curthread->t_tid - 1];
	self->deadline = tsp ? gethrtime() + delay : 0;
	self->wait_addr = addr;
	int next = switch_lwp(10);
	if (next)
		return next;
	/* A private wait needs a peer. Leave the caller's memory intact
	 * when the debugger has to stop this unsupported schedule. */
	(void) copyout(&m, (void *)(uintptr_t)lock, sizeof (m));
	(void) subyte(&cv->cond_waiters_kernel, hint);
	return -EDEADLK;
}

__attribute__((export_name("broadcast")))
int
broadcast(uint32_t addr, int one)
{
	int err = private_cv(addr);
	if (err)
		return err;
	lwp_cond_t *cv = (void *)(uintptr_t)addr;
	struct context *slots = groups[boot_slot].slots;
	(void) expire_waiters(slots);
	if (subyte(&cv->cond_waiters_kernel, 0))
		return -EFAULT;
	int count = 0;
	for (struct context *c = slots; c < slots + NLWP_BOOT; c++) {
		if (c->state == COND_WAIT && c->wait_addr == addr) {
			if (one && count)
				return subyte(&cv->cond_waiters_kernel, 1) ? -EFAULT : 0;
			c->state = READY;
			curproc->p_lwprcnt++;
			sched_state(c, SC_RUN);
			count++;
		}
	}
	return 0;
}
