/* Current worker's console and load, for the image's libc and utilities. */
#include <sys/param.h>
#include <sys/sysmacros.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/session.h>
#include <sys/stat.h>
#include <sys/loadavg.h>
#include "sessions.h"
#include "ramfile.h"
#include "console.h"

/* usr/src/head/utmpx.h uses the same on-disk futmpx for both data models.
 * The in-memory libc utmpx has a different timeval on amd64. */
enum { BOOT_TIME = 2, USER_PROCESS = 7 };
static struct {
	char user[32], id[4], line[32];
	pid32_t pid;
	int16_t type, termination, status;
	struct timeval32 stamp;
	int32_t session, reserved[5];
	int16_t hostlen;
	char host[257];
} records[BOOT_TERMINALS + 1] = {
	{ .type = BOOT_TIME, .line = "system boot" }
};
_Static_assert(sizeof (records[0]) == 372, "illumos futmpx");
static unsigned entries;

void
session_boot(time_t now)
{
	if (!entries) {
		records[0].stamp.tv_sec = now - gethrtime() / NANOSEC;
		entries = 1;
	}
}

uint32_t
session_boot_time(void)
{
	return records[0].stamp.tv_sec;
}

/* Called once by the launcher for a real interactive root shell. */
__attribute__((export_name("sessionStart")))
void
session_start(void)
{
	for (unsigned i = 1; i < entries; i++)
		if (records[i].pid == curproc->p_pid)
			return;
	if (entries >= BOOT_TERMINALS + 1)
		return;
	unsigned i = entries++;
	bzero(&records[i], sizeof (records[i]));
	records[i].pid = curproc->p_pid;
	records[i].session = curproc->p_sessp->s_sid;
	records[i].type = USER_PROCESS;
	bcopy("root", records[i].user, 4);
	bcopy("cons", records[i].id, 4);
	if (boot_terminal())
		records[i].id[3] = '0' + boot_terminal();
	(void) strlcpy(records[i].line, terminal_name() + 5, sizeof (records[i].line));
	records[i].stamp.tv_sec = gethrestime_sec();
}

void
session_end(void)
{
	for (unsigned i = 1; i < entries; i++) {
		if (records[i].pid == curproc->p_pid) {
			records[i] = records[--entries];
			return;
		}
	}
}

/* tzreload -I creates a zero page. The archive's zoneinfo and
 * /etc/default/init are immutable for the lifetime of this session. */
const unsigned char tzsync_page[PAGESIZE];

int
session_stat(const char *name, struct stat64_32 *st)
{
	int tz = !strcmp(name, "/var/run/tzsync");
	if (!entries || (!tz && (strcmp(name, "/var/adm/utmpx") || ram_path(name))))
		return 0;
	bzero(st, sizeof (*st));
	st->st_dev = SESSION_DEVICE;
	st->st_ino = tz ? TZSYNC_INO : 1;
	st->st_nlink = 1;
	st->st_mode = S_IFREG | 0444;
	st->st_size = tz ? PAGESIZE : entries * sizeof (records[0]);
	st->st_blksize = 4096;
	st->st_blocks = howmany(st->st_size, DEV_BSIZE);
	st->st_mtim.tv_sec = records[tz ? 0 : entries - 1].stamp.tv_sec;
	st->st_atim = st->st_ctim = st->st_mtim;
	return 1;
}

int
session_read(int tz, size_t *position, uint32_t addr, size_t count)
{
	const void *data = tz ? (const void *)tzsync_page : (const void *)records;
	size_t size = tz ? PAGESIZE : entries * sizeof (records[0]);
	if (!count || *position >= size)
		return 0;
	count = MIN(count, size - *position);
	if (copyout((const char *)data + *position, (void *)(uintptr_t)addr, count))
		return -EFAULT;
	*position += count;
	return count;
}

/* The cooperative worker measures kwemu time only. Accumulate the active
 * fraction of each second, applying illumos calcloadavg's Q13 decay factors.
 * No background timer is needed while blocked on the console. */
static hrtime_t average[LOADAVG_NSTATS];

void
session_account(hrtime_t elapsed)
{
	static const int factor[] = {135, 27, 9};
	static hrtime_t next = NANOSEC, busy;
	hrtime_t now = gethrtime();
	elapsed = MIN(elapsed, now);
	hrtime_t start = now - elapsed;

	/* After six hours even the 15-minute average is below 1 ns.
	 * Bound catch-up work when a suspended browser tab wakes up. */
	if (now - next > 21600LL * NANOSEC) {
		bzero(average, sizeof (average));
		busy = 0;
		next = (now / NANOSEC - 21600) * NANOSEC;
	}
	for (; next <= now; next += NANOSEC) {
		if (start < next)
			busy += MIN(next - start, NANOSEC);
		for (int i = 0; i < LOADAVG_NSTATS; i++)
			average[i] += ((busy - average[i]) * factor[i]) >> 13;
		busy = 0;
	}
	busy += MIN(elapsed, now - (next - NANOSEC));
}

__attribute__((export_name("loadAverage")))
int
session_load(uint32_t addr, int count)
{
	int values[LOADAVG_NSTATS];
	if (count < 0)
		return -EINVAL;
	if (!count)
		return 0;
	count = MIN(count, LOADAVG_NSTATS);
	session_account(0);
	for (int i = 0; i < count; i++)
		values[i] = average[i] * FSCALE / NANOSEC;
	return copyout(values, (void *)(uintptr_t)addr, count * sizeof (int))
	    ? -EFAULT : count;
}
