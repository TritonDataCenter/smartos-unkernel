/* Cooperative i386 and amd64 door calls. Each side copies its own addresses
 * while its process and kwemu instance are active. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/door.h>
#include <sys/errno.h>
#include <sys/cred_impl.h>
#include <sys/procfs.h>
#include <sys/ucred.h>
#include <sys/zone.h>
#include "doors.h"

static struct invocation {
	id_t client_tid, server_tid;
	pid_t server_pid, client_pid;
	int replied, event;
	struct boot_door *target, *returned;
	proc_t *client;
	door_arg32_t arg;
	uint32_t address, size;
	uint8_t bytes[65536];
} rpc, pending;

/* A server can sleep inside a request, for example when waiting for
 * repository notifications. Retain the call and use an idle server
 * thread for later requests from the same client process. */
__attribute__((export_name("deferCall")))
int
defer_call(void)
{
	if (rpc.event || !rpc.client || pending.client || curproc == rpc.client)
		return 0;
	int next = reserve_server();
	if (!next)
		return 0;
	pending = rpc;
	rpc.client = NULL;
	leave_server();
	return next;
}

static int
invoke(struct boot_door *d, door_arg32_t arg, uint32_t address, int event)
{
	proc_t *client = curproc;
	id_t tid = curthread->t_tid;
	int err = enter_server(d->owner);
	if (err)
		return err;
	rpc.client_tid = tid;
	rpc.server_pid = d->owner;
	rpc.server_tid = curthread->t_tid;
	rpc.target = d;
	rpc.client = client;
	rpc.client_pid = client->p_pid;
	rpc.event = event;
	rpc.arg = arg;
	rpc.address = address;
	return d->owner;
}

/* A kernel upcall has no guest client buffer. The server returns a
 * single status word, consumed in the kernel before resuming ioctl. */
int
begin_event(struct boot_door *d, const void *bytes, unsigned n)
{
	if (rpc.client)
		return -EBUSY;
	if (d->flags & DOOR_REVOKED)
		return -EBADF;
	if (n > sizeof (rpc.bytes) || n < d->params[DOOR_PARAM_DATA_MIN] ||
	    n > d->params[DOOR_PARAM_DATA_MAX])
		return -ENOBUFS;
	bcopy(bytes, rpc.bytes, n);
	door_arg32_t arg = { .data_size = n, .rsize = sizeof (int) };
	return invoke(d, arg, 0, 1);
}

__attribute__((export_name("beginCall")))
int
begin_call(unsigned fd, uint32_t address)
{
	if (rpc.client)
		return -EBUSY;
	struct boot_door *d = fd_door(fd);
	if (!d || (d->flags & DOOR_REVOKED))
		return -EBADF;
	door_arg32_t arg = {0};
	/* Calls use low-address guest mappings. Check the full LP64 fields
	 * before compacting to the shared representation. */
	if (address && curproc->p_model == DATAMODEL_LP64) {
		door_arg_t wide;
		if (copyin((void *)(uintptr_t)address, &wide, sizeof (wide)) ||
		    (uintptr_t)wide.data_ptr > UINT32_MAX ||
		    (uintptr_t)wide.rbuf > UINT32_MAX)
			return -EFAULT;
		if (wide.data_size > UINT32_MAX || wide.rsize > UINT32_MAX)
			return -E2BIG;
		arg.data_ptr = (uintptr_t)wide.data_ptr;
		arg.data_size = wide.data_size;
		arg.desc_num = wide.desc_num;
		arg.rbuf = (uintptr_t)wide.rbuf;
		arg.rsize = wide.rsize;
	} else if (address && copyin((void *)(uintptr_t)address, &arg, sizeof (arg))) {
		return -EFAULT;
	}
	if (arg.desc_num)
		return -ENOTSUP;
	if (arg.data_size < d->params[DOOR_PARAM_DATA_MIN] ||
	    arg.data_size > d->params[DOOR_PARAM_DATA_MAX])
		return -ENOBUFS;
	if (arg.data_size > sizeof (rpc.bytes))
		return -E2BIG;
	if (arg.data_size && copyin((void *)(uintptr_t)arg.data_ptr, rpc.bytes, arg.data_size))
		return -EFAULT;
	return invoke(d, arg, address, 0);
}

__attribute__((export_name("dispatchCall")))
int64_t
dispatch_call(uint32_t top, uint32_t space)
{
	if (!rpc.client || curproc == rpc.client)
		return -EINVAL;
	unsigned n = rpc.arg.data_size;
	int wide = curproc->p_model == DATAMODEL_LP64;
	unsigned size = wide ? sizeof (struct door_results) : sizeof (struct door_results32);
	if (space > top || space < n + 15 + size)
		return -E2BIG;
	uint32_t data = (top - n) & ~15u;
	uint32_t sp = data - size;
	if (n && copyout(rpc.bytes, (void *)(uintptr_t)data, n))
		return -EFAULT;
	if (wide) {
		struct door_results frame = {
			.cookie = (void *)(uintptr_t)rpc.target->cookie,
			.data_ptr = n ? (char *)(uintptr_t)data : NULL,
			.data_size = n,
			.pc = (void (*)())(uintptr_t)rpc.target->pc,
			.nservers = door_waiters()
		};
		if (copyout(&frame, (void *)(uintptr_t)sp, sizeof (frame)))
			return -EFAULT;
		return sp;
	}
	struct door_results32 frame = {
		.cookie = rpc.target->cookie,
		.data_ptr = n ? data : 0,
		.data_size = n,
		.pc = rpc.target->pc,
		.nservers = door_waiters()
	};
	if (copyout(&frame, (void *)(uintptr_t)sp, sizeof (frame)))
		return -EFAULT;
	return sp;
}

/* The i386 caller receives the client group list after the fixed fields. */
__attribute__((export_name("doorCred")))
int
door_cred(uint32_t addr)
{
	if (!rpc.client || curproc == rpc.client)
		return -EINVAL;
	uint32_t storage[256] = {0};
	struct ucred_s *uc = (void *)storage;
	uc->uc_privoff = UCRED_PRIV_OFF;
	uc->uc_credoff = UCRED_AUD_OFF;
	uc->uc_size = uc->uc_credoff + sizeof (prcred_t);
	cred_t *c = rpc.client->p_cred;
	unsigned count = c->cr_grps ? c->cr_grps->crg_ngroups : 0;
	if (count > 1)
		uc->uc_size += (count - 1) * sizeof (gid_t);
	if (uc->uc_size > sizeof (storage))
		return -EOVERFLOW;
	uc->uc_pid = rpc.client->p_pid;
	uc->uc_zoneid = rpc.client->p_zone->zone_id;
	cred2prpriv(c, UCPRIV(uc));
	prcred_t *pr = UCCRED(uc);
	pr->pr_euid = c->cr_uid;
	pr->pr_ruid = c->cr_ruid;
	pr->pr_suid = c->cr_suid;
	pr->pr_egid = c->cr_gid;
	pr->pr_rgid = c->cr_rgid;
	pr->pr_sgid = c->cr_sgid;
	pr->pr_ngroups = count;
	if (count)
		bcopy(c->cr_grps->crg_groups, pr->pr_groups, count * sizeof (gid_t));
	return -copyout(uc, (void *)(uintptr_t)addr, uc->uc_size);
}

/* A successful reply may carry a single session door. Hold a reference
 * across DOOR_RELEASE until the client has installed its own descriptor. */
static int
save_reply(struct invocation *call, uint32_t data, uint32_t n, uint32_t desc)
{
	if (!call->client || curproc == call->client)
		return -EINVAL;
	door_return_desc32_t list = {0};
	if (desc && curproc->p_model == DATAMODEL_LP64) {
		door_return_desc_t wide;
		if (copyin((void *)(uintptr_t)desc, &wide, sizeof (wide)) ||
		    (uintptr_t)wide.desc_ptr > UINT32_MAX)
			return -EFAULT;
		list.desc_ptr = (uintptr_t)wide.desc_ptr;
		list.desc_num = wide.desc_num;
	} else if (desc && copyin((void *)(uintptr_t)desc, &list, sizeof (list))) {
		return -EFAULT;
	}
	if (list.desc_num > 1)
		return -ENOTSUP;
	if (n > sizeof (call->bytes))
		return -E2BIG;
	uint32_t need = list.desc_num ? ((n + 3) & ~3u) + sizeof (door_desc_t) : n;
	if (need > call->arg.rsize || need > UINT32_MAX - call->arg.rbuf)
		return -EOVERFLOW;
	if (n && copyin((void *)(uintptr_t)data, call->bytes, n))
		return -EFAULT;
	if (list.desc_num) {
		door_desc_t item;
		if (copyin((void *)(uintptr_t)list.desc_ptr, &item, sizeof (item)))
			return -EFAULT;
		if ((item.d_attributes & ~DOOR_RELEASE) != DOOR_DESCRIPTOR)
			return -EINVAL;
		int fd = item.d_data.d_desc.d_descriptor;
		struct boot_door *d = fd_door(fd);
		if (!d)
			return -ENOTSUP;
		call->returned = d;
		d->refs++;
		if (item.d_attributes & DOOR_RELEASE)
			(void) boot_close_fd(fd);
	}
	call->size = n;
	return 0;
}

__attribute__((export_name("replyCall")))
int
reply_call(uint32_t data, uint32_t n, uint32_t desc)
{
	if (!rpc.client || curproc->p_pid != rpc.server_pid)
		return -EINVAL;
	if (curthread->t_tid != rpc.server_tid) {
		if (!pending.client || pending.replied ||
		    pending.server_pid != curproc->p_pid ||
		    pending.server_tid != curthread->t_tid)
			return -EINVAL;
		int err = save_reply(&pending, data, n, desc);
		if (err)
			return err;
		pending.replied = 1;
		return 1;
	}
	int err = save_reply(&rpc, data, n, desc);
	if (err)
		return err;
	leave_server();
	return 0;
}

__attribute__((export_name("abortCall")))
void
abort_call(void)
{
	if (rpc.client && curproc != rpc.client)
		leave_server();
	if (rpc.returned)
		boot_door_close(rpc.returned);
	rpc.returned = NULL;
	rpc.client = NULL;
}

static int
deliver_reply(struct invocation *call)
{
	if (!call->client || curproc != call->client)
		return -EINVAL;
	if (call->event) {
		int status;
		call->client = NULL;
		call->event = 0;
		if (call->size != sizeof (status))
			return -EPROTO;
		bcopy(call->bytes, &status, sizeof (status));
		return status == 0 ? 0 : -EAGAIN;
	}
	door_arg32_t *arg = &call->arg;
	arg->data_size = call->size;
	arg->data_ptr = call->size ? arg->rbuf : 0;
	arg->desc_ptr = 0;
	int fd = -1, err = 0;
	if (call->size && copyout(call->bytes, (void *)(uintptr_t)arg->rbuf, call->size))
		err = -EFAULT;
	struct boot_door *d = call->returned;
	if (!err && d) {
		fd = open_door(d, 0);
		if (fd < 0)
			err = fd;
		else {
			arg->desc_num = 1;
			arg->desc_ptr = arg->rbuf + ((call->size + 3) & ~3u);
			door_desc_t item = {0};
			item.d_attributes = DOOR_DESCRIPTOR | d->flags;
			item.d_data.d_desc.d_descriptor = fd;
			item.d_data.d_desc.d_id = d->id;
			if (copyout(&item, (void *)(uintptr_t)arg->desc_ptr, sizeof (item)))
				err = -EFAULT;
		}
	}
	if (!err && call->address) {
		void *dst = (void *)(uintptr_t)call->address;
		if (curproc->p_model == DATAMODEL_LP64) {
			door_arg_t wide = {
				.data_ptr = (char *)(uintptr_t)arg->data_ptr,
				.data_size = arg->data_size,
				.desc_ptr = (door_desc_t *)(uintptr_t)arg->desc_ptr,
				.desc_num = arg->desc_num,
				.rbuf = (char *)(uintptr_t)arg->rbuf,
				.rsize = arg->rsize
			};
			err = copyout(&wide, dst, sizeof (wide));
		} else {
			err = copyout(arg, dst, sizeof (*arg));
		}
	}
	if (err && fd >= 0)
		(void) boot_close_fd(fd);
	if (call->returned)
		boot_door_close(call->returned);
	call->returned = NULL;
	call->client = NULL;
	call->replied = 0;
	return err;
}

__attribute__((export_name("endCall")))
int
end_call(void)
{
	int result = deliver_reply(&rpc);
	/* A later shell command can reuse a stopped SMF client's slot. */
	if (pending.replied && pending.client == curproc &&
	    pending.client_pid == curproc->p_pid) {
		id_t tid = pending.client_tid;
		wake_client(tid, deliver_reply(&pending));
	}
	return result;
}
