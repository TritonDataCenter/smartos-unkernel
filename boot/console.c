/* Output console for the bootstrap process. No host device or file access. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/stat.h>
#include <sys/proc.h>
#include <sys/session.h>
#include <sys/poll.h>
#include <sys/termio.h>
#include "host.h"
#include "sessions.h"

static const struct termios defaults = {
	.c_iflag = ICRNL, .c_oflag = OPOST | ONLCR, .c_cflag = B9600 | CREAD | CS8,
	.c_lflag = ISIG | ICANON | ECHO
};
static struct termios tty;
static char output[65536];
static unsigned used;
static pid_t foreground;
static char input[4096];
static unsigned head, tail;
static int eof;
static time_t last_input;

void
reset_console(void)
{
	last_input = gethrestime_sec();
	session_boot(last_input);
	tty = defaults;
	foreground = curproc->p_pgrp;
	head = tail = used = eof = 0;
}

__attribute__((export_name("consoleBytes")))
uintptr_t console_bytes(void) { return (uintptr_t)output; }
__attribute__((export_name("consoleSize")))
unsigned console_size(void) { return used; }

/* Keep room for an interactive prompt even after a long listing. */
static void
make_room(unsigned n)
{
	if (n > sizeof (output) - used) {
		unsigned keep = used / 2;
		if (keep > sizeof (output) - n)
			keep = sizeof (output) - n;
		ovbcopy(output + used - keep, output, keep);
		used = keep;
	}
}

__attribute__((export_name("consoleNotice")))
uintptr_t
console_notice(unsigned n)
{
	if (n > 256)
		return 0;
	make_room(n);
	used += n;
	return (uintptr_t)(output + used - n);
}

int
console_output(uint32_t addr, uint32_t n)
{
	if (n >= sizeof (output))
		return -ENOSPC;
	make_room(n);
	if (copyin((void *)(uintptr_t)addr, output + used, n))
		return -EFAULT;
	used += n;
	return n;
}

int
console_stat(const char *path, struct stat64_32 *st)
{
	int random = !strcmp(path, "/dev/urandom") || !strcmp(path, "/dev/random");
	if (random || !strcmp(path, "/dev/null")) {
		bzero(st, sizeof (*st));
		st->st_dev = 3;
		st->st_ino = st->st_rdev = random ? BOOT_RANDOM : 2;
		st->st_nlink = 1;
		st->st_mode = S_IFCHR | (random ? 0444 : 0666);
		return 1;
	}
	if (strcmp(path, "/dev/console") && strcmp(path, "/dev/syscon") &&
	    strcmp(path, "/dev/tty") && strcmp(path, "/dev/msglog") &&
	    strcmp(path, "/dev/sysmsg"))
		return 0;
	bzero(st, sizeof (*st));
	st->st_dev = 3;
	st->st_ino = st->st_rdev = st->st_nlink = 1;
	st->st_mode = S_IFCHR | 0600;
	st->st_atim.tv_sec = last_input;
	st->st_blksize = 4096;
	return 1;
}

int
console_ioctl(unsigned cmd, uint32_t addr)
{
	void *buf = (void *)(uintptr_t)addr;
	struct winsize win = { .ws_row = 24, .ws_col = 80 };
	struct termio old = {0};
	struct termios next;
	pid_t group;
	switch (cmd) {
	case TIOCGPGRP:
	case TIOCGSID:
		group = cmd == TIOCGSID ? curproc->p_sessp->s_sid : foreground;
		return -copyout(&group, buf, sizeof (group));
	case TIOCSPGRP:
		if (copyin(buf, &group, sizeof (group)))
			return -EFAULT;
		if (group != curproc->p_pgrp && (!curproc->p_child ||
		    group != curproc->p_child->p_pgrp))
			return -EPERM;
		foreground = group;
		return 0;
	case TCGETA:
		old.c_iflag = tty.c_iflag;
		old.c_oflag = tty.c_oflag;
		old.c_cflag = tty.c_cflag;
		old.c_lflag = tty.c_lflag;
		bcopy(tty.c_cc, old.c_cc, sizeof (old.c_cc));
		return -copyout(&old, buf, sizeof (old));
	case TCGETS:
		return -copyout(&tty, buf, sizeof (tty));
	case TCSETS:
	case TCSETSW:
	case TCSETSF:
		if (copyin(buf, &next, sizeof (next)))
			return -EFAULT;
		tty = next;
		return 0;
	case TIOCGWINSZ:
		return -copyout(&win, buf, sizeof (win));
	default:
		return -ENOTTY;
	}
}

/* The worker supplies a complete canonical line while kwemu is suspended. */

__attribute__((export_name("lineBuffer")))
uintptr_t line_buffer(void) { return (uintptr_t)input; }

__attribute__((export_name("feed")))
int
feed(unsigned n)
{
	if (n > sizeof (input) || head != tail || eof)
		return -1;
	make_room(n + 256);
	head = 0;
	tail = n;
	eof = !n;
	if (n)
		last_input = gethrestime_sec();
	if (tty.c_lflag & ECHO) {
		bcopy(input, output + used, n);
		used += n;
	}
	return 0;
}

int
console_input(uint32_t addr, unsigned count)
{
	if (!count || eof)
		return 0;
	if (head == tail)
		return -EAGAIN;
	if (count > tail - head)
		count = tail - head;
	if (copyout(input + head, (void *)(uintptr_t)addr, count))
		return -EFAULT;
	head += count;
	return count;
}

__attribute__((export_name("pollInput")))
int
poll_input(uint32_t addr)
{
	struct pollfd p;
	if (copyin((void *)(uintptr_t)addr, &p, sizeof (p)))
		return -EFAULT;
	if (p.fd != 0 || !(p.events & (POLLIN | POLLRDNORM)))
		return -ENOTSUP;
	if (head == tail && !eof)
		return -EAGAIN;
	p.revents = p.events & (POLLIN | POLLRDNORM);
	return copyout(&p, (void *)(uintptr_t)addr, sizeof (p)) ? -EFAULT : 1;
}
