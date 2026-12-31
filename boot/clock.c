/* A single outstanding real-time callout for the single sleeping worker.
 * Run its callback on the boot thread only when CPU 0 has no queued work. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/callo.h>
#include <sys/cpuvar.h>
#include <sys/disp.h>
#include <sys/msacct.h>
#include <sys/errno.h>
#include <sys/syscall.h>
#include <sys/systm.h>
#include <sys/time.h>
#include "sessions.h"

__attribute__((import_module("host"), import_name("now")))
extern hrtime_t monotonic_ns(void);
__attribute__((import_module("host"), import_name("idle")))
extern int idle_ns(hrtime_t);

#define BOOT_HZ 100
int hz = BOOT_HZ;
int nsec_per_tick = NANOSEC / BOOT_HZ;
__attribute__((export_name("monotonic")))
hrtime_t gethrtime(void) { return monotonic_ns(); }
/* Charge the interval spent in kwemu to this LWP. Time in kernel calls,
 * console input and other LWPs is outside the measured interval. */
__attribute__((export_name("userTime")))
hrtime_t
user_time(hrtime_t elapsed)
{
	hrtime_t *ns = &curthread->t_lwp->lwp_mstate.ms_acct[LMS_USER];
	if (elapsed > 0 && elapsed <= INT64_MAX - *ns) {
		*ns += elapsed;
		session_account(elapsed);
	}
	return *ns;
}

hrtime_t gethrtime_unscaled(void) { return gethrtime(); }
void scalehrtime(hrtime_t *t) {}
clock_t ddi_get_lbolt(void) { return NSEC_TO_TICK(gethrtime()); }

static struct {
	callout_id_t id;
	void (*func)(void *);
	void *arg;
	hrtime_t deadline;
} timer;

callout_id_t
timeout_generic(int type, void (*fn)(void *), void *arg, hrtime_t tim,
    hrtime_t res, int flags)
{
	hrtime_t now = gethrtime();
	if (timer.func || type != CALLOUT_REALTIME || !fn || flags ||
	    res != nsec_per_tick || tim <= 0 || tim > INT64_MAX - now)
		__builtin_trap();
	timer.func = fn;
	timer.arg = arg;
	timer.deadline = now + tim;
	return ++timer.id;
}

clock_t
untimeout_default(callout_id_t id, int nowait)
{
	if (!timer.func || id != timer.id)
		return -1;
	timer.func = NULL;
	hrtime_t left = timer.deadline - gethrtime();
	return left > 0 ? NSEC_TO_TICK(left) : 0;
}

void
idle_until_timeout(void)
{
	if (!timer.func || curthread != &t0 || CPU->cpu_disp->disp_nrunnable)
		__builtin_trap();
	hrtime_t left;
	while ((left = timer.deadline - gethrtime()) > 0)
		idle_ns(left);
	void (*fn)(void *) = timer.func;
	timer.func = NULL;
	fn(timer.arg);
}

__attribute__((import_module("host"), import_name("seconds")))
extern time_t wall_seconds(void);
time_t gethrestime_sec(void) { return wall_seconds(); }


/* Native LP64 and compat i386 timespec/timeval. JSPI suspends just this
 * worker for the interval, as it does for the boot idle timer. */
__attribute__((export_name("clockCall")))
int
clock_call(int op, uint32_t a, uint32_t b, int64_t wall_ms)
{
	int wide = curproc->p_model == DATAMODEL_LP64;
	int32_t small[2];
	int64_t pair[2];
	if (op == SYS_nanosleep) {
		if (wide) {
			if (copyin((void *)(uintptr_t)a, pair, sizeof (pair)))
				return -EFAULT;
		} else {
			if (copyin((void *)(uintptr_t)a, small, sizeof (small)))
				return -EFAULT;
			pair[0] = small[0];
			pair[1] = small[1];
		}
		if (pair[0] < 0 || pair[0] > INT32_MAX || pair[1] < 0 || pair[1] >= NANOSEC)
			return -EINVAL;
		hrtime_t left = (hrtime_t)pair[0] * NANOSEC + pair[1];
		hrtime_t deadline = gethrtime() + left;
		while (left > 0) {
			if (idle_ns(left > 60LL * NANOSEC ? 60LL * NANOSEC : left))
				return -EINTR;
			left = deadline - gethrtime();
		}
		return 0;
	}
	int us = op == SYS_gettimeofday;
	if (us) {
		b = a;
		a = CLOCK_REALTIME;
	}
	hrtime_t ns;
	switch (a) {
	case __CLOCK_REALTIME0:
	case CLOCK_REALTIME: ns = wall_ms * 1000000; break;
	case CLOCK_MONOTONIC: ns = gethrtime(); break;
	case CLOCK_VIRTUAL: ns = user_time(0); break;
	default: return -EINVAL;
	}
	if (op == SYS_clock_getres) {
		if (!b)
			return 0;
		ns = (a == CLOCK_REALTIME || !a) ? 1000000 : 1000;
	}
	pair[0] = ns / NANOSEC;
	pair[1] = (ns % NANOSEC) / (us ? 1000 : 1);
	if (wide)
		return -copyout(pair, (void *)(uintptr_t)b, sizeof (pair));
	small[0] = pair[0];
	small[1] = pair[1];
	return -copyout(small, (void *)(uintptr_t)b, sizeof (small));
}
