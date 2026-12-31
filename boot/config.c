/* Only settings backed by the current platform are available. */
__attribute__((always_inline)) long sysconfig(int);
#include <syscall/sysconfig.c>

__attribute__((export_name("config")))
int
config(int which)
{
	switch (which) {
	case _CONFIG_PAGESIZE:
		return sysconfig(_CONFIG_PAGESIZE);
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
