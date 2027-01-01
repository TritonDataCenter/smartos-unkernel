/* A relative CLOCK_REALTIME timer per i386 process. As with SIGCLD,
 * delivery is cooperative, at a blocking call on the initial LWP. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include "host.h"

static struct timer_slot {
	int allocated;
	hrtime_t deadline;
} timers[BOOT_CHILDREN + 1];
extern int can_pause_alarm(void);
static hrtime_t real_deadlines[BOOT_CHILDREN + 1];

void
reset_timer(void)
{
	timers[boot_slot] = (struct timer_slot){0};
	real_deadlines[boot_slot] = 0;
}

static int
remaining(struct timer_slot *t, uint32_t addr)
{
	hrtime_t left = t->deadline - gethrtime();
	timespec32_t value[2] = {0};
	if (left > 0) {
		value[1].tv_sec = left / NANOSEC;
		value[1].tv_nsec = left % NANOSEC;
	}
	return -copyout(value, (void *)(uintptr_t)addr, sizeof (value));
}

/* ITIMER_REAL is independent of timer_create. Store its relative deadline
 * on the monotonic clock. Copy out the previous setting before
 * reading the replacement, as in illumos common/os/timers.c. */
static int
real_interval(int op, unsigned which, uint32_t addr, uint32_t old)
{
	struct itimerval32 value;
	struct itimerval *current = &curproc->p_realitimer;
	if (which != ITIMER_REAL)
		return which <= ITIMER_REALPROF ? -ENOTSUP : -EINVAL;
	if (op == SYS_getitimer || old) {
		ITIMERVAL_TO_ITIMERVAL32(&value, current);
		hrtime_t left = real_deadlines[boot_slot] - gethrtime();
		if (left < 0)
			left = 0;
		value.it_value.tv_sec = left / NANOSEC;
		value.it_value.tv_usec = (left % NANOSEC) / 1000;
		uint32_t out = op == SYS_getitimer ? addr : old;
		if (copyout(&value, (void *)(uintptr_t)out, sizeof (value)))
			return -EFAULT;
	}
	if (op == SYS_getitimer || !addr)
		return 0;
	if (copyin((void *)(uintptr_t)addr, &value, sizeof (value)))
		return -EFAULT;
	/* Match itimerfix: invalid intervals are ignored for disarm.
	 * Round valid positive sub-tick intervals to one tick. */
	int active = value.it_value.tv_sec || value.it_value.tv_usec;
	if ((unsigned)value.it_value.tv_sec > 100000000 ||
	    (unsigned)value.it_value.tv_usec >= MICROSEC ||
	    (active && ((unsigned)value.it_interval.tv_sec > 100000000 ||
	    (unsigned)value.it_interval.tv_usec >= MICROSEC)))
		return -EINVAL;
	if (active && (value.it_interval.tv_sec || value.it_interval.tv_usec ||
	    !can_pause_alarm() || curthread->t_tid != 1 ||
	    (uintptr_t)PTOU(curproc)->u_signal[SIGALRM - 1] <= 1))
		return -ENOTSUP;
	if (active && !value.it_value.tv_sec && value.it_value.tv_usec < MICROSEC / hz)
		value.it_value.tv_usec = MICROSEC / hz;
	real_deadlines[boot_slot] = active ? gethrtime() +
	    (hrtime_t)value.it_value.tv_sec * NANOSEC +
	    (hrtime_t)value.it_value.tv_usec * 1000 : 0;
	if (!value.it_interval.tv_sec && value.it_interval.tv_usec > 0 &&
	    value.it_interval.tv_usec < MICROSEC / hz)
		value.it_interval.tv_usec = MICROSEC / hz;
	ITIMERVAL32_TO_ITIMERVAL(current, &value);
	return 0;
}

__attribute__((export_name("timerCall")))
int
timer_call(int op, unsigned id, unsigned flags, uint32_t addr, uint32_t old)
{
	struct timer_slot *t = &timers[boot_slot];
	if (op == SYS_getitimer || op == SYS_setitimer)
		return real_interval(op, id, flags, addr);
	if (op == SYS_alarm)
		return id ? -ENOTSUP : 0; /* alarm uses a separate p_alarmid */
	if (op == SYS_timer_create) {
		if (id != CLOCK_REALTIME || flags)
			return -ENOTSUP;
		if (t->allocated)
			return -EAGAIN;
		int handle = 0;
		if (copyout(&handle, (void *)(uintptr_t)addr, sizeof (handle)))
			return -EFAULT;
		t->allocated = 1;
		return 0;
	}
	if (!t->allocated || id != 0)
		return -EINVAL;
	switch (op) {
	case SYS_timer_getoverrun:
		return 0;
	case SYS_timer_delete:
		*t = (struct timer_slot){0};
		return 0;
	case SYS_timer_gettime:
		return remaining(t, flags);
	case SYS_timer_settime: {
		timespec32_t value[2];
		if (copyin((void *)(uintptr_t)addr, value, sizeof (value)))
			return -EFAULT;
		for (int i = 0; i < 2; i++)
			if (value[i].tv_sec < 0 || (unsigned)value[i].tv_nsec >= NANOSEC)
				return -EINVAL;
		if (flags || value[0].tv_sec || value[0].tv_nsec)
			return -ENOTSUP;
		if (old && remaining(t, old))
			return -EFAULT;
		hrtime_t ns = (hrtime_t)value[1].tv_sec * NANOSEC + value[1].tv_nsec;
		t->deadline = ns ? gethrtime() + ns : 0;
		return 0;
	}
	default:
		return -ENOSYS;
	}
}

__attribute__((export_name("timerArmed")))
int
timer_armed(void)
{
	return timers[boot_slot].deadline != 0 && curthread->t_tid == 1;
}

__attribute__((import_module("host"), import_name("idle")))
extern int idle_ns(hrtime_t);

extern uint64_t deliver_signal(int, uint32_t, uint32_t, uint32_t);

hrtime_t
real_deadline(void)
{
	if (sigismember(&curthread->t_hold, SIGALRM) ||
	    (uintptr_t)PTOU(curproc)->u_signal[SIGALRM - 1] <= 1)
		return 0;
	return real_deadlines[boot_slot];
}

__attribute__((export_name("deliverAlarm")))
uint64_t
deliver_alarm(uint32_t bottom, uint32_t top)
{
	hrtime_t deadline = real_deadline();
	if (!deadline || gethrtime() < deadline)
		return 0;
	uint64_t frame = deliver_signal(SIGALRM, 0, bottom, top);
	if (frame)
		real_deadlines[boot_slot] = 0;
	return frame;
}

__attribute__((export_name("waitTimer")))
uint64_t
wait_timer(uint32_t bottom, uint32_t top)
{
	struct timer_slot *t = &timers[boot_slot];
	if (!timer_armed() || sigismember(&curthread->t_hold, SIGALRM) ||
	    (uintptr_t)PTOU(curproc)->u_signal[SIGALRM - 1] <= 1)
		return 0;
	hrtime_t left;
	while ((left = t->deadline - gethrtime()) > 0)
		if (idle_ns(left > 60LL * NANOSEC ? 60LL * NANOSEC : left))
			return 0;
	t->deadline = 0;
	return deliver_signal(SIGALRM, 0, bottom, top);
}
