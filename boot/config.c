/* Only settings backed by the current platform are available. */
__attribute__((always_inline)) long sysconfig(int);
#include <syscall/sysconfig.c>
#include "host.h"

__attribute__((export_name("config")))
int
config(int which)
{
	switch (which) {
	case _CONFIG_TIMER_MAX:
		return 1;
	case _CONFIG_STACK_PROT:
		return PROT_READ | PROT_WRITE;
	case _CONFIG_PAGESIZE:
		return sysconfig(_CONFIG_PAGESIZE);
	case _CONFIG_NGROUPS:
		return NGROUPS_MAX_DEFAULT;
	case _CONFIG_POSIX_VER:
		return sysconfig(_CONFIG_POSIX_VER);
	case _CONFIG_XOPEN_VER:
		return sysconfig(_CONFIG_XOPEN_VER);
	case _CONFIG_CHILD_MAX:
		return boot_child_limit + 1;
	case _CONFIG_OPEN_FILES:
		return BOOT_NFDS;
	case _CONFIG_PHYS_PAGES:
		/* The standalone global zone has one permanently backed heap. */
		return physmem;
	case _CONFIG_NPROC_MAX:
		return sysconfig(_CONFIG_NPROC_MAX);
	case _CONFIG_CPUID_MAX:
		return sysconfig(_CONFIG_CPUID_MAX);
	case _CONFIG_NPROC_CONF:
		return ncpus;
	case _CONFIG_NPROC_ONLN:
		return ncpus_online;
	case _CONFIG_SIGRT_MIN:
		return sysconfig(_CONFIG_SIGRT_MIN);
	case _CONFIG_SIGRT_MAX:
		return sysconfig(_CONFIG_SIGRT_MAX);
	case _CONFIG_CLK_TCK:
		return sysconfig(_CONFIG_CLK_TCK);
	default:
		return -EINVAL;
	}
}
