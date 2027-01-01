/* Process-template subset of ctfs for early boot. Active templates
 * belong to an LWP, independently of the file description's lifetime. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/contract_impl.h>
#include <sys/contract/process.h>
#include <sys/ctfs.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/nvpair.h>
#include <sys/kmem.h>
#include "host.h"
#include "procfs.h"
#include "contracts.h"

struct terms {
	uint64_t cookie;
	uint32_t param, fatal, critical, info;
	char fmri[512], aux[256], creator[MAXCOMLEN + 1];
	ctid_t service;
};

static struct endpoint {
	unsigned refs;
	ctid_t id;
	pid_t holder;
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

ctid_t
boot_ct_member(proc_t *p)
{
	for (unsigned i = 0; i <= BOOT_CHILDREN; i++)
		if (membership[i] && boot_proc(i, NULL) == p)
			return membership[i];
	return -1;
}

static int
has_members(ctid_t id)
{
	for (unsigned i = 0; i <= BOOT_CHILDREN; i++)
		if (membership[i] == id)
			return 1;
	return 0;
}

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
		struct contract_record *parent = &records[id % CONTRACT_COUNT];
		/* A long-running daemon may outlive more than one record ring.
		 * There are always fewer process slots than contract records. */
		struct contract_record *record;
		do {
			id = ++serial;
			record = &records[id % CONTRACT_COUNT];
		} while (record->id && has_members(record->id));
		owner->latest = id;
		*record = (struct contract_record){ id, curproc->p_pid, ep->terms };
		struct terms *t = &record->terms;
		(void) strlcpy(t->creator, PTOU(curproc)->u_comm, sizeof (t->creator));
		t->service = id;
		if (!t->fmri[0] && membership[boot_slot]) {
			(void) strlcpy(t->fmri, parent->terms.fmri, sizeof (t->fmri));
			t->service = parent->terms.service;
		}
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
	if (id && record->holder != curproc->p_pid &&
	    (control || id != membership[boot_slot]))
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
			ep->holder = record->holder;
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

/* libcontract queries the packed length before supplying a user buffer.
 * Return the same fields as contract_process_status() for our guest slots. */
static int
status_detail(struct endpoint *ep, unsigned detail, uintptr_t dst, size_t *size)
{
	if (detail != CTD_FIXED && detail != CTD_ALL)
		return EINVAL;
	nvlist_t *nvl;
	int error = nvlist_alloc(&nvl, NV_UNIQUE_NAME, KM_NOSLEEP);
	if (error)
		return error;
	struct terms *t = &ep->terms;
	if (nvlist_add_uint32(nvl, CTPS_PARAMS, t->param) ||
	    nvlist_add_uint32(nvl, CTPS_EV_FATAL, t->fatal) ||
	    nvlist_add_int32(nvl, CTPS_SVC_CTID, t->service) ||
	    nvlist_add_string(nvl, CTPS_SVC_FMRI, t->fmri))
		error = ENOMEM;
	if (!error && detail == CTD_ALL) {
		uint32_t members[BOOT_CHILDREN + 1], n = 0;
		for (unsigned i = 0; i <= BOOT_CHILDREN; i++) {
			proc_t *p = boot_proc(i, NULL);
			if (p && membership[i] == ep->id)
				members[n++] = p->p_pid;
		}
		if (nvlist_add_uint32_array(nvl, CTPS_MEMBERS, members, n) ||
		    nvlist_add_uint32_array(nvl, CTPS_CONTRACTS, members, 0) ||
		    nvlist_add_string(nvl, CTPS_CREATOR_AUX, t->aux) ||
		    nvlist_add_string(nvl, CTPS_SVC_CREATOR, t->creator))
			error = ENOMEM;
	}
	size_t capacity = *size;
	if (!error)
		error = nvlist_size(nvl, size, NV_ENCODE_NATIVE);
	if (!error && capacity >= *size) {
		if (dst > UINT32_MAX || *size > (UINT64_C(1) << 32) - dst) {
			nvlist_free(nvl);
			return EFAULT;
		}
		char *buf = NULL;
		error = nvlist_pack(nvl, &buf, size, NV_ENCODE_NATIVE, KM_NOSLEEP);
		if (!error) {
			if (copyout(buf, (void *)dst, *size))
				error = EFAULT;
			kmem_free(buf, *size);
		}
	}
	nvlist_free(nvl);
	return error;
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
		if (cmd != CT_SSTATUS)
			return -ENOTTY;
		int wide = curproc->p_model == DATAMODEL_LP64;
		ct_status_t native;
		ct_status32_t small;
		unsigned detail;
		size_t size;
		uintptr_t dst;
		if (wide) {
			if (copyin(arg, &native, sizeof (native)))
				return -EFAULT;
			detail = native.ctst_detail;
			size = native.ctst_nbytes;
			dst = (uintptr_t)native.ctst_buffer;
		} else {
			if (copyin(arg, &small, sizeof (small)))
				return -EFAULT;
			detail = small.ctst_detail;
			size = small.ctst_nbytes;
			dst = small.ctst_buffer;
		}
		if (detail != CTD_COMMON) {
			int err = status_detail(ep, detail, dst, &size);
			if (err)
				return -err;
		} else {
			size = dst = 0;
		}
#define CT_STATUS_FIELDS .ctst_id = ep->id, .ctst_holder = ep->holder, \
	.ctst_type = CTT_PROCESS, .ctst_state = CTS_OWNED, .ctst_detail = detail, \
	.ctst_nbytes = size, .ctst_cookie = ep->terms.cookie, \
	.ctst_critical = ep->terms.critical, .ctst_informative = ep->terms.info
		if (wide) {
			native = (ct_status_t){ CT_STATUS_FIELDS, .ctst_buffer = (char *)dst };
			return -copyout(&native, arg, sizeof (native));
		}
		small = (ct_status32_t){ CT_STATUS_FIELDS, .ctst_buffer = dst };
#undef CT_STATUS_FIELDS
		return -copyout(&small, arg, sizeof (small));
	}
	switch (cmd) {
	case CT_TACTIVATE: activate(current(), ep); return 0;
	case CT_TCLEAR: activate(current(), NULL); return 0;
	case CT_TSET: return set_term(&ep->terms, arg);
	default: return -ENOTTY;
	}
}
