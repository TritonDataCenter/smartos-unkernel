/* A single outstanding real-time callout for the single sleeping worker.
 * Run its callback on the boot thread only when CPU 0 has no queued work. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/callo.h>
#include <sys/cpuvar.h>
#include <sys/disp.h>
#include <sys/msacct.h>

__attribute__((import_module("host"), import_name("now")))
extern hrtime_t monotonic_ns(void);
__attribute__((import_module("host"), import_name("idle")))
extern void idle_ns(hrtime_t);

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
	if (elapsed > 0 && elapsed <= INT64_MAX - *ns)
		*ns += elapsed;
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
