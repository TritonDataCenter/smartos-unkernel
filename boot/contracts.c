/* Process-template subset of ctfs for early boot. Active templates
 * belong to an LWP, independently of the file description's lifetime. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/contract_impl.h>
#include <sys/contract/process.h>
#include <sys/ctfs.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include "host.h"
#include "contracts.h"

struct terms {
	uint64_t cookie;
	uint32_t param, fatal, critical, info;
	char fmri[512], aux[256];
};

static struct endpoint {
	unsigned refs;
	ctid_t id;
	enum { TEMPLATE, BUNDLE, STATUS, CONTROL } kind;
	uint64_t cursor;
	struct terms terms;
} endpoints[32];

static struct owner {
	struct endpoint *active;
	ctid_t latest;
} owners[BOOT_CHILDREN + 1][NLWP_BOOT];
static ctid_t membership[BOOT_CHILDREN + 1], serial;

#define CONTRACT_COUNT 64
static struct contract_record {
	ctid_t id;
	pid_t holder;
	struct terms terms;
} records[CONTRACT_COUNT];

void
boot_ct_depart(int code)
{
	ctid_t id = membership[boot_slot];
	if (!id || code < 0)
		return;
	struct contract_record *r = &records[id % CONTRACT_COUNT];
	if (r->id != id)
		return;
	unsigned mask = r->terms.critical | r->terms.info;
	if (mask & CT_PR_EV_EXIT)
		boot_event_post(r->holder, id, CT_PR_EV_EXIT,
		    (r->terms.critical & CT_PR_EV_EXIT) ? 0 : CTE_INFO, (code & 255) << 8);
	for (unsigned i = 0; i <= BOOT_CHILDREN; i++)
		if (i != boot_slot && membership[i] == id)
			return;
	if (mask & CT_PR_EV_EMPTY)
		boot_event_post(r->holder, id, CT_PR_EV_EMPTY,
		    (r->terms.critical & CT_PR_EV_EMPTY) ? 0 : CTE_INFO, 0);
}

static struct owner *
current(void)
{
	return &owners[boot_slot][curthread->t_tid - 1];
}

void
boot_ct_close(struct endpoint *ep)
{
	if (ep && --ep->refs == 0)
		bzero(ep, sizeof (*ep));
}

static void
activate(struct owner *owner, struct endpoint *ep)
{
	if (ep)
		ep->refs++;
	boot_ct_close(owner->active);
	owner->active = ep;
}

void
boot_ct_lwp(unsigned id)
{
	activate(&owners[boot_slot][id - 1], current()->active);
}

void
boot_ct_lwp_exit(unsigned id)
{
	struct owner *owner = &owners[boot_slot][id - 1];
	activate(owner, NULL);
	owner->latest = 0;
}

void
boot_ct_fork(unsigned child)
{
	struct owner *owner = current();
	struct endpoint *ep = owner->active;
	ctid_t id = membership[boot_slot];
	if (ep) {
		owner->latest = id = ++serial;
		records[id % CONTRACT_COUNT] = (struct contract_record){ id, curproc->p_pid, ep->terms };
	}
	membership[child] = id;
	activate(&owners[child][curthread->t_tid - 1], ep);
}

void
boot_ct_exit(void)
{
	for (unsigned i = 0; i < NLWP_BOOT; i++)
		boot_ct_close(owners[boot_slot][i].active);
	bzero(owners[boot_slot], sizeof (owners[0]));
	membership[boot_slot] = 0;
}

void
boot_ct_exec(void)
{
	struct endpoint *ep = current()->active;
	if (ep && (ep->terms.param & CT_PR_KEEP_EXEC))
		ep->refs++;
	else
		ep = NULL;
	ctid_t member = membership[boot_slot];
	boot_ct_exit();
	membership[boot_slot] = member;
	owners[boot_slot][0].active = ep;
}

int
boot_ct_file(const char *path, int flags, struct stat64_32 *st, struct endpoint **out)
{
	int latest = !strcmp(path, CTFS_ROOT "/process/latest");
	int bundle = !strcmp(path, CTFS_ROOT "/process/pbundle");
	int tmpl = !strcmp(path, CTFS_ROOT "/process/template");
	int control = 0;
	ctid_t id = latest ? current()->latest : 0;
	if (!latest && !bundle && !tmpl) {
		const char prefix[] = CTFS_ROOT "/process/";
		if (strncmp(path, prefix, sizeof (prefix) - 1))
			return 0;
		const char *s = path + sizeof (prefix) - 1;
		while (*s >= '0' && *s <= '9') {
			if (id > 32767)
				return -ENOENT;
			id = id * 10 + *s++ - '0';
		}
		control = !strcmp(s, "/ctl");
		if (!id || (!control && strcmp(s, "/status")))
			return -ENOENT;
	}
	struct contract_record *record = &records[id % CONTRACT_COUNT];
	if ((latest && !id) || (id && record->id != id))
		return -ENOENT;
	if (id && record->holder != curproc->p_pid)
		return -EACCES;
	if ((flags & O_ACCMODE) != (tmpl ? O_RDWR : control ? O_WRONLY : O_RDONLY))
		return -EACCES;
	if (flags & O_DIRECTORY)
		return -ENOTDIR;
	for (unsigned i = 0; i < 32; i++) {
		struct endpoint *ep = &endpoints[i];
		if (ep->refs)
			continue;
		ep->refs = 1;
		if (bundle) {
			ep->kind = BUNDLE;
		} else if (id) {
			ep->kind = control ? CONTROL : STATUS;
			ep->id = id;
			ep->terms = record->terms;
		} else {
			ep->terms.critical = CT_PR_EV_EMPTY | CT_PR_EV_HWERR;
			ep->terms.info = CT_PR_EV_CORE | CT_PR_EV_SIGNAL;
			ep->terms.fatal = CT_PR_EV_HWERR;
		}
		st->st_dev = 4;
		st->st_ino = 4 * id + ep->kind + 1;
		st->st_mode = S_IFREG | (tmpl ? 0600 : control ? 0200 : 0400);
		st->st_nlink = 1;
		bcopy("ctfs", st->st_fstype, 5);
		*out = ep;
		return 1;
	}
	return -ENFILE;
}

static int
set_term(struct terms *t, void *arg)
{
	ct_param32_t p;
	if (copyin(arg, &p, sizeof (p)))
		return -EFAULT;
	void *src = (void *)(uintptr_t)p.ctpm_value;
	if (p.ctpm_id == CTPP_SVC_FMRI || p.ctpm_id == CTPP_CREATOR_AUX) {
		int aux = p.ctpm_id == CTPP_CREATOR_AUX;
		char tmp[sizeof (t->fmri)];
		if (!p.ctpm_size || p.ctpm_size > (aux ? sizeof (t->aux) : sizeof (t->fmri)))
			return -EINVAL;
		if (copyin(src, tmp, p.ctpm_size))
			return -EFAULT;
		tmp[p.ctpm_size - 1] = 0;
		bcopy(tmp, aux ? t->aux : t->fmri, p.ctpm_size);
		return 0;
	}
	uint64_t v;
	if (p.ctpm_size != sizeof (v))
		return -EINVAL;
	if (copyin(src, &v, sizeof (v)))
		return -EFAULT;
	if (p.ctpm_id == CTP_COOKIE) {
		t->cookie = v;
		return 0;
	}
	if (v > UINT32_MAX)
		return -EINVAL;
	switch (p.ctpm_id) {
	case CTPP_PARAMS:
		if (v & ~CT_PR_ALLPARAM) return -EINVAL;
		t->param = v;
		break;
	case CTPP_EV_FATAL:
		if (v & ~CT_PR_ALLFATAL) return -EINVAL;
		t->fatal = v;
		break;
	case CTPP_SUBSUME: return v ? -ENOTSUP : 0;
	case CTP_EV_CRITICAL: t->critical = v; break;
	case CTP_EV_INFO: t->info = v; break;
	default: return -EINVAL;
	}
	return 0;
}

int
boot_ct_ioctl(struct endpoint *ep, unsigned cmd, uint32_t addr)
{
	void *arg = (void *)(uintptr_t)addr;
	if (ep->kind == BUNDLE)
		return boot_event_read(cmd, &ep->cursor, arg);
	if (ep->kind == CONTROL)
		return cmd == CT_CACK ? boot_event_ack(ep->id, arg) : -ENOTTY;
	if (ep->kind == STATUS) {
		ct_status32_t st;
		if (cmd != CT_SSTATUS) return -ENOTTY;
		if (copyin(arg, &st, sizeof (st))) return -EFAULT;
		if (st.ctst_detail != CTD_COMMON) return -ENOTSUP;
		bzero(&st, sizeof (st));
		st.ctst_id = ep->id;
		st.ctst_holder = records[ep->id % CONTRACT_COUNT].holder;
		st.ctst_type = CTT_PROCESS;
		st.ctst_state = CTS_OWNED;
		st.ctst_cookie = ep->terms.cookie;
		st.ctst_critical = ep->terms.critical;
		st.ctst_informative = ep->terms.info;
		return -copyout(&st, arg, sizeof (st));
	}
	switch (cmd) {
	case CT_TACTIVATE: activate(current(), ep); return 0;
	case CT_TCLEAR: activate(current(), NULL); return 0;
	case CT_TSET: return set_term(&ep->terms, arg);
	default: return -ENOTTY;
	}
}
