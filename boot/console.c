/* Output console for the bootstrap process. No host device or file access. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/stat.h>
#include <sys/termio.h>

static struct termios tty = {
	.c_iflag = ICRNL, .c_oflag = OPOST | ONLCR, .c_cflag = B9600 | CREAD | CS8,
	.c_lflag = ISIG | ICANON | ECHO
};
static char output[65536];
static unsigned used;

__attribute__((export_name("consoleBytes")))
uintptr_t console_bytes(void) { return (uintptr_t)output; }
__attribute__((export_name("consoleSize")))
unsigned console_size(void) { return used; }

int
console_output(uint32_t addr, uint32_t n)
{
	if (n > sizeof (output) - used)
		return -ENOSPC;
	if (copyin((void *)(uintptr_t)addr, output + used, n))
		return -EFAULT;
	used += n;
	return n;
}

int
console_stat(const char *path, struct stat64_32 *st)
{
	if (strcmp(path, "/dev/console") && strcmp(path, "/dev/syscon") &&
	    strcmp(path, "/dev/tty") && strcmp(path, "/dev/msglog"))
		return 0;
	bzero(st, sizeof (*st));
	st->st_dev = 3;
	st->st_ino = st->st_rdev = st->st_nlink = 1;
	st->st_mode = S_IFCHR | 0600;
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
	switch (cmd) {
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
