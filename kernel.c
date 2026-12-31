/* Compile the platform queries from the local illumos tree. Restrict the
 * call site so the linker can discard paths requiring a running system. */
__attribute__((always_inline)) long systeminfo(int, char *, long);
#include <syscall/systeminfo.c>

struct utsname utsname = { .machine = "i86pc" };
char platform[] = "i86pc";
static uint_t error_code;

uint_t
set_errno(uint_t error)
{
	error_code = error;
	return (uint_t)-1;
}

size_t
strlen(const char *s)
{
	size_t n = 0;
	while (s[n] != 0)
		n++;
	return n;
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
	if (cmd != SI_MACHINE && cmd != SI_PLATFORM)
		return -EINVAL;
	char *buf = (char *)(uintptr_t)dest;
	long result = cmd == SI_MACHINE ?
	    systeminfo(SI_MACHINE, buf, count) :
	    systeminfo(SI_PLATFORM, buf, count);
	return error_code ? -(int)error_code : (int)result;
}
