/* One-shot i386 file associations. Keep the pending event in its watch
 * until the creator copies it out. A fork shares the underlying port, but
 * file object addresses and user cookies belong to a single process. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/errno.h>
#include <sys/port.h>
#include <sys/port_impl.h>
#include "host.h"
#include "ramfile.h"
#include "ports.h"

#define FILE_WATCHES 64
static struct file_watch {
	struct event_queue *queue;
	unsigned owner, object, mask, cookie, events;
	uint64_t sequence;
	char name[sizeof ("/tmp/") + 255];
} watches[FILE_WATCHES];
static uint64_t sequence;

/* A changed file can wake a listener's helper even when its parent
 * has no TCP traffic. An unchanged event must not cause a busy loop. */
uint64_t
port_file_sequence(void)
{
	return sequence;
}

void
forget_port_files(struct event_queue *q)
{
	for (unsigned i = 0; i < FILE_WATCHES; i++)
		if (watches[i].queue == q && watches[i].owner == boot_slot)
			watches[i].queue = NULL;
}

/* Never copy into another process's address space. switch_lwp checks
 * port_ready again when the owning process gets a turn. */
void
port_file_changed(const char *name, unsigned bits)
{
	if (strncmp(name, "/tmp", 4))
		return;
	for (unsigned i = 0; i < FILE_WATCHES; i++) {
		struct file_watch *w = &watches[i];
		if (!w->queue || w->events || strcmp(w->name, name))
			continue;
		w->events = bits & (w->mask | FILE_EXCEPTION);
		if (w->events)
			w->sequence = ++sequence;
	}
}

int
port_file_call(struct event_queue *q, unsigned op, uint32_t object,
    unsigned mask, uint32_t cookie)
{
	if (curproc->p_model == DATAMODEL_LP64)
		return -ENOTSUP;
	struct file_watch *slot = NULL;
	for (unsigned i = 0; i < FILE_WATCHES; i++) {
		struct file_watch *w = &watches[i];
		if (!w->queue)
			slot = w;
		else if (w->queue == q && w->owner == boot_slot && w->object == object) {
			slot = w;
			break;
		}
	}
	if (op == PORT_DISSOCIATE) {
		if (!slot || !slot->queue)
			return -ENOENT;
		slot->queue = NULL;
		return 0;
	}
	if (!mask || (mask & ~(FILE_MODIFIED | FILE_TRUNC)))
		return -ENOTSUP;
	file_obj32_t obj;
	if (copyin((void *)(uintptr_t)object, &obj, sizeof (obj)))
		return -EFAULT;
	char name[sizeof (slot->name)];
	int error = copyinstr((char *)(uintptr_t)obj.fo_name, name, sizeof (name), NULL);
	if (error)
		return -error;
	int dir = !strcmp(name, "/tmp");
	if (dir) {
		if (!ram_mounted(name))
			return -ENOTSUP;
	} else if (strncmp(name, "/tmp/", 5) || strchr(name + 5, '/') || !ram_path(name)) {
		return -ENOTSUP;
	}
	struct stat64_32 st;
	if ((error = ram_stat(name, NULL, &st)))
		return -error;
	if (!dir && !S_ISREG(st.st_mode))
		return -ENOTSUP;
	if (!slot)
		return -EAGAIN;
	*slot = (struct file_watch){ .queue = q, .owner = boot_slot,
	    .object = object, .mask = mask, .cookie = cookie };
	bcopy(name, slot->name, strlen(name) + 1);
	/* Catch mutations between the caller's stat and association. A zero
	 * timestamp asks to watch future changes only. */
	if ((mask & FILE_MODIFIED) && (obj.fo_mtime.tv_sec || obj.fo_mtime.tv_nsec) &&
	    (obj.fo_mtime.tv_sec != st.st_mtim.tv_sec ||
	    obj.fo_mtime.tv_nsec != st.st_mtim.tv_nsec)) {
		slot->events = FILE_MODIFIED;
		slot->sequence = ++sequence;
	}
	return 0;
}

unsigned
pending_port_files(struct event_queue *q)
{
	unsigned n = 0;
	for (unsigned i = 0; i < FILE_WATCHES; i++)
		if (watches[i].queue == q && watches[i].owner == boot_slot && watches[i].events)
			n++;
	return n;
}

int
receive_port_file(struct event_queue *q, uint32_t addr)
{
	struct file_watch *first = NULL;
	for (unsigned i = 0; i < FILE_WATCHES; i++) {
		struct file_watch *w = &watches[i];
		if (w->queue == q && w->owner == boot_slot && w->events &&
		    (!first || w->sequence < first->sequence))
			first = w;
	}
	if (!first)
		return -EAGAIN;
	port_event32_t event = { .portev_events = first->events,
	    .portev_source = PORT_SOURCE_FILE, .portev_object = first->object,
	    .portev_user = first->cookie };
	if (copyout(&event, (void *)(uintptr_t)addr, sizeof (event)))
		return -EFAULT;
	first->queue = NULL;
	return 0;
}
