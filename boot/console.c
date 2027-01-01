/* Output console for the bootstrap process. No host device or file access. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/stat.h>
#include <sys/proc.h>
#include <sys/session.h>
#include <sys/poll.h>
#include <sys/termio.h>
#include <sys/stropts.h>
#include <sys/sad.h>
#include "host.h"
#include "console.h"
#include "sessions.h"

#define MODULE_LIMIT 16

static const struct termios defaults = {
	.c_iflag = ICRNL, .c_oflag = OPOST | ONLCR, .c_cflag = B9600 | CREAD | CS8,
	.c_lflag = ISIG | ICANON | ECHO, .c_cc = { [VSUSP] = CSUSP }
};
static struct terminal {
	struct termios tty;
	struct winsize win;
	const char *modules[MODULE_LIMIT];
	unsigned depth;
	char output[65536], input[4096];
	unsigned used, head, tail;
	pid_t foreground;
	int eof, active;
	time_t last_input;
} terminals[BOOT_TERMINALS];

static struct terminal *
current(void)
{
	return &terminals[boot_terminal()];
}

__attribute__((export_name("foregroundGroup")))
pid_t
foreground_group(int suspend)
{
	struct terminal *t = current();
	if (suspend && (!(t->tty.c_lflag & ISIG) || t->tty.c_cc[VSUSP] != CSUSP))
		return 0;
	return t->foreground;
}

const char *
terminal_name(void)
{
	static const char *names[BOOT_TERMINALS] = {
		"/dev/console", "/dev/pts/1", "/dev/pts/2", "/dev/pts/3"
	};
	return names[boot_terminal()];
}

__attribute__((export_name("resizeTerminal")))
int
resize_terminal(unsigned index, unsigned rows, unsigned cols)
{
	if (index >= BOOT_TERMINALS || !rows || !cols || rows > 65535 || cols > 65535)
		return -EINVAL;
	terminals[index].win = (struct winsize){ .ws_row = rows, .ws_col = cols };
	return 0;
}

void
terminal_detach(void)
{
	bzero(current(), sizeof (struct terminal));
}

void
reset_console(void)
{
	struct terminal *t = current();
	t->active = 1;
	t->last_input = gethrestime_sec();
	session_boot(t->last_input);
	t->tty = defaults;
	t->win = (struct winsize){ .ws_row = 24, .ws_col = 80 };
	t->foreground = curproc->p_pgrp;
	t->head = t->tail = t->used = t->eof = 0;
}

__attribute__((export_name("consoleBytes")))
uintptr_t console_bytes(void) { return (uintptr_t)current()->output; }
__attribute__((export_name("consoleSize")))
unsigned console_size(void) { return current()->used; }

/* Keep room for an interactive prompt even after a long listing. */
static void
make_room(unsigned n)
{
	struct terminal *t = current();
	if (n > sizeof (t->output) - t->used) {
		unsigned keep = t->used / 2;
		if (keep > sizeof (t->output) - n)
			keep = sizeof (t->output) - n;
		ovbcopy(t->output + t->used - keep, t->output, keep);
		t->used = keep;
	}
}

__attribute__((export_name("consoleNotice")))
uintptr_t
console_notice(unsigned n)
{
	struct terminal *t = current();
	if (n > 256)
		return 0;
	make_room(n);
	t->used += n;
	return (uintptr_t)(t->output + t->used - n);
}

int
console_output(uint32_t addr, uint32_t n)
{
	struct terminal *t = current();
	if (n >= sizeof (t->output))
		return -ENOSPC;
	make_room(n);
	if (copyin((void *)(uintptr_t)addr, t->output + t->used, n))
		return -EFAULT;
	t->used += n;
	return n;
}

int
console_stat(const char *path, struct stat64_32 *st)
{
	int random = !strcmp(path, "/dev/urandom") || !strcmp(path, "/dev/random");
	int zero = !strcmp(path, "/dev/zero") || !strcmp(path, "/devices/pseudo/mm@0:zero");
	int sad = !strcmp(path, "/dev/sad/user");
	if (sad || random || zero || !strcmp(path, "/dev/null")) {
		bzero(st, sizeof (*st));
		st->st_dev = 3;
		st->st_ino = st->st_rdev = sad ? BOOT_SAD :
		    random ? BOOT_RANDOM : zero ? BOOT_ZERO : 2;
		st->st_nlink = 1;
		st->st_mode = S_IFCHR | (random ? 0444 : 0666);
		return 1;
	}
	unsigned index = 0;
	if (!strncmp(path, "/dev/pts/", 9)) {
		index = path[9] - '0';
		if (!index || index >= BOOT_TERMINALS || path[10] || !terminals[index].active)
			return 0;
	} else if (strcmp(path, "/dev/console") && strcmp(path, "/dev/syscon") &&
	    strcmp(path, "/dev/wscons") && strcmp(path, "/dev/tty") &&
	    strcmp(path, "/dev/msglog") &&
	    strcmp(path, "/dev/sysmsg")) {
		return 0;
	}
	bzero(st, sizeof (*st));
	st->st_dev = 3;
	st->st_ino = st->st_rdev = !strcmp(path, "/dev/tty") ? TERMINAL_ALIAS : TERMINAL_DEV(index);
	st->st_nlink = 1;
	st->st_mode = S_IFCHR | 0600;
	st->st_atim.tv_sec = st->st_rdev == TERMINAL_ALIAS ?
	    current()->last_input : terminals[index].last_input;
	st->st_blksize = 4096;
	return 1;
}

/* The browser terminal implements canonical lines and legacy termio.
 * Expose just those disciplines, with a stack shared by terminal aliases. */
static const char *
discipline(const char *name)
{
	if (!strcmp(name, "ldterm"))
		return "ldterm";
	if (!strcmp(name, "ttcompat"))
		return "ttcompat";
	return NULL;
}

int
console_validate(unsigned cmd, uint32_t addr)
{
	if (cmd != SAD_VML)
		return -ENOTTY;
	union { struct str_list native; struct str_list32 small; } list;
	int wide = curproc->p_model == DATAMODEL_LP64;
	if (copyin((void *)(uintptr_t)addr, &list,
	    wide ? sizeof (list.native) : sizeof (list.small)))
		return -EFAULT;
	int count = list.small.sl_nmods;
	struct str_mlist mods[MODULE_LIMIT];
	if (count <= 0 || count > MODULE_LIMIT)
		return -EINVAL;
	uintptr_t ptr = wide ? (uintptr_t)list.native.sl_modlist : list.small.sl_modlist;
	if (ptr > UINT32_MAX || copyin((void *)ptr, mods, count * sizeof (*mods)))
		return -EFAULT;
	for (int i = 0; i < count; i++) {
		mods[i].l_name[FMNAMESZ] = 0;
		if (!discipline(mods[i].l_name))
			return 1;
	}
	return 0;
}

int
console_ioctl(unsigned cmd, uint32_t addr)
{
	struct terminal *t = current();
	void *buf = (void *)(uintptr_t)addr;
	struct termio old = {0};
	struct termios next;
	pid_t group;
	switch (cmd) {
	case I_FLUSH:
		if (addr != FLUSHR && addr != FLUSHW && addr != FLUSHRW)
			return -EINVAL;
		if (addr & FLUSHR)
			t->head = t->tail = t->eof = 0;
		return 0;
	case TCSBRK:
		/* Output is already in the transcript. No physical break. */
		return addr ? 0 : -ENOTSUP;
	case I_PUSH:
	case I_FIND: {
		char name[FMNAMESZ + 1];
		int err = copyinstr(buf, name, sizeof (name), NULL);
		if (err)
			return -err;
		const char *module = discipline(name);
		if (!module)
			return -EINVAL;
		if (cmd == I_FIND) {
			for (unsigned i = 0; i < t->depth; i++)
				if (!strcmp(module, t->modules[i]))
					return 1;
			return 0;
		}
		if (t->depth == MODULE_LIMIT)
			return -ENOSPC;
		t->modules[t->depth++] = module;
		return 0;
	}
	case I_POP:
		if (!t->depth)
			return -EINVAL;
		t->depth--;
		return 0;
	case I_LOOK: {
		if (!t->depth)
			return -EINVAL;
		const char *name = t->modules[t->depth - 1];
		return -copyout(name, buf, strlen(name) + 1);
	}
	case TIOCGPGRP:
	case TIOCGSID:
		group = cmd == TIOCGSID ? curproc->p_sessp->s_sid : t->foreground;
		return -copyout(&group, buf, sizeof (group));
	case TIOCSPGRP:
		if (copyin(buf, &group, sizeof (group)))
			return -EFAULT;
		if (group != curproc->p_pgrp) {
			proc_t *child = curproc->p_child;
			while (child && (child->p_pgrp != group ||
			    child->p_sessp != curproc->p_sessp))
				child = child->p_sibling;
			if (!child)
				return -EPERM;
		}
		t->foreground = group;
		return 0;
	case TCGETA:
		old.c_iflag = t->tty.c_iflag;
		old.c_oflag = t->tty.c_oflag;
		old.c_cflag = t->tty.c_cflag;
		old.c_lflag = t->tty.c_lflag;
		bcopy(t->tty.c_cc, old.c_cc, sizeof (old.c_cc));
		return -copyout(&old, buf, sizeof (old));
	case TCGETS:
		return -copyout(&t->tty, buf, sizeof (t->tty));
	case TCSETS:
	case TCSETSW:
	case TCSETSF:
		if (copyin(buf, &next, sizeof (next)))
			return -EFAULT;
		t->tty = next;
		return 0;
	case TIOCSWINSZ: {
		struct winsize next;
		if (copyin(buf, &next, sizeof (next)))
			return -EFAULT;
		t->win = next;
		return 0;
	}
	case TIOCGWINSZ:
		return -copyout(&t->win, buf, sizeof (t->win));
	default:
		return -ENOTTY;
	}
}

/* The worker supplies a complete canonical line while kwemu is suspended. */

__attribute__((export_name("lineBuffer")))
uintptr_t line_buffer(void) { return (uintptr_t)current()->input; }

__attribute__((export_name("feed")))
int
feed(unsigned n)
{
	struct terminal *t = current();
	if (n > sizeof (t->input) || t->head != t->tail || t->eof)
		return -1;
	make_room(n + 256);
	t->head = 0;
	t->tail = n;
	t->eof = !n;
	if (n)
		t->last_input = gethrestime_sec();
	if (t->tty.c_lflag & ECHO) {
		bcopy(t->input, t->output + t->used, n);
		t->used += n;
	}
	return 0;
}

int
console_input(uint32_t addr, unsigned count)
{
	struct terminal *t = current();
	if (!count || t->eof)
		return 0;
	if (t->head == t->tail)
		return -EAGAIN;
	if (count > t->tail - t->head)
		count = t->tail - t->head;
	if (copyout(t->input + t->head, (void *)(uintptr_t)addr, count))
		return -EFAULT;
	t->head += count;
	return count;
}

int
console_events(void)
{
	struct terminal *t = current();
	return POLLOUT | ((t->head != t->tail || t->eof) ? POLLIN | POLLRDNORM : 0);
}
