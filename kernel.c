/* Compile the platform queries from the local illumos tree. Restrict the
 * call site so the linker can discard paths requiring a running system. */
__attribute__((always_inline)) long systeminfo(int, char *, long);
#include <syscall/systeminfo.c>

struct utsname utsname = {
	.sysname = "SunOS", .nodename = "unkernel", .release = "5.11",
	.version = "wasm64", .machine = "i86pc"
};
char architecture_32[] = "i386";
char platform[] = "i86pc";
char *uts_nodename(void) { return utsname.nodename; }
#ifdef SMARTOS_BOOT
char *isa_list = "amd64 i386";
#else
char *isa_list = "i386";
#endif
char hw_provider[] = "unkernel";
char architecture[] = "wasm64";
static uint_t error_code;

uint_t
set_errno(uint_t error)
{
	error_code = error;
	return (uint_t)-1;
}

__attribute__((import_module("user"), import_name("store")))
extern int store(uint32_t, uint32_t);

int
subyte(void *addr, uint8_t value)
{
	if ((uintptr_t)addr > 0xffffffff)
		return -1;
	return store((uintptr_t)addr, value);
}

int
copyout(const void *from, void *to, size_t count)
{
	for (size_t i = 0; i < count; i++) {
		if (subyte((char *)to + i, ((const uint8_t *)from)[i]) < 0)
			return EFAULT;
	}
	return 0;
}

__attribute__((export_name("query")))
int
query(int cmd, uint32_t dest, int32_t count)
{
	error_code = 0;
#ifdef SMARTOS_BOOT
	/* The kernel itself remains wasm64. Report x86 to ISA dispatchers. */
	if (cmd == SI_ARCHITECTURE_64 || (cmd == SI_ARCHITECTURE_NATIVE &&
	    curproc->p_model == DATAMODEL_LP64)) {
		static const char isa[] = "amd64";
		if (count < 0)
			return -EINVAL;
		size_t n = MIN((size_t)count, sizeof (isa));
		if (n && (copyout(isa, (void *)(uintptr_t)dest, n - 1) ||
		    subyte((void *)(uintptr_t)dest + n - 1, 0)))
			return -EFAULT;
		return sizeof (isa);
	}
#endif
	if (cmd == SI_ARCHITECTURE_32 || cmd == SI_ARCHITECTURE_NATIVE)
		cmd = SI_ARCHITECTURE;
	char *buf = (char *)(uintptr_t)dest;
	long result;
	switch (cmd) {
#define QUERY(which) case which: result = systeminfo(which, buf, count); break
	QUERY(SI_SYSNAME);
	QUERY(SI_HOSTNAME);
	QUERY(SI_RELEASE);
	QUERY(SI_VERSION);
	QUERY(SI_MACHINE);
	QUERY(SI_PLATFORM);
	QUERY(SI_HW_PROVIDER);
	QUERY(SI_ARCHITECTURE);
	QUERY(SI_ARCHITECTURE_K);
	QUERY(SI_ISALIST);
	QUERY(SI_ADDRESS_WIDTH);
#undef QUERY
	default: return -EINVAL;
	}
	return error_code ? -(int)error_code : (int)result;
}

#ifdef SMARTOS_BOOT
int syscall_errno(void) { return error_code; }
#include <syscall/uname.c>

/* SYS_utssys UTS_UNAME uses five eight-byte fields and terminators.
 * Match utssys_uname32 in uts/common/syscall/utssys.c. */
__attribute__((export_name("oldUname")))
int
old_uname(uint32_t addr)
{
	const char *fields[] = {utsname.sysname, uts_nodename(),
	    utsname.release, utsname.version, utsname.machine};
	char data[5][9] = {0};
	for (unsigned i = 0; i < 5; i++)
		bcopy(fields[i], data[i], 8);
	return copyout(data, (void *)(uintptr_t)addr, sizeof (data)) ? -EFAULT : 1;
}

__attribute__((export_name("uname32")))
int
uname32(uint32_t addr)
{
	error_code = 0;
	int n = uname((void *)(uintptr_t)addr);
	return error_code ? -(int)error_code : n;
}

extern int resolvepath(char *, char *, size_t);

__attribute__((export_name("resolve")))
int
resolve(uint32_t path, uint32_t dest, uint32_t len)
{
	error_code = 0;
	int n = resolvepath((char *)(uintptr_t)path, (char *)(uintptr_t)dest, len);
	return error_code ? -(int)error_code : n;
}
#endif
