/* Read ordinary, uncompressed files with illumos boot_ufs. There is
 * one active read per descriptor, including uncached indirect blocks. */
#include <sys/param.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <sys/filep.h>
#include <sys/bootvfs.h>
#include <sys/kmem.h>
#include <sys/kobj.h>
#include <sys/elf.h>
#include <sys/pathname.h>
#include <sys/vmem.h>
#include <vm/seg_kmem.h>
#include "host.h"
#include "volume.h"
#include "lofi.h"
extern devid_t usr_disk;

extern void run_process(void);

extern struct boot_fs_ops bufs_ops;
int bootrd_debug;

__attribute__((import_module("host"), import_name("read")))
extern void read_blocks(unsigned, void *, unsigned);

int
diskread(fileid_t *fp)
{
	if (fp->fi_blocknum < 0 || fp->fi_blocknum > UINT32_MAX / DEV_BSIZE ||
	    !fp->fi_count || fp->fi_count > sizeof (fp->fi_buf))
		__builtin_trap();
	if (!fp->fi_memp)
		fp->fi_memp = fp->fi_buf;
	if (fp->fi_devp == &usr_disk)
		return lofi_read(fp->fi_blocknum * DEV_BSIZE, fp->fi_memp, fp->fi_count);
	read_blocks(fp->fi_blocknum * DEV_BSIZE, fp->fi_memp, fp->fi_count);
	return 0;
}

void *bkmem_alloc(size_t n) { return kmem_zalloc(n, KM_SLEEP); }
void bkmem_free(void *p, size_t n) { kmem_free(p, n); }
void kobj_printf(char *fmt, ...) { __builtin_trap(); }
int cf_check_compressed(fileid_t *fp) { return 0; }
void cf_close(fileid_t *fp) {}
void cf_seek(fileid_t *fp, off_t off, int whence) { __builtin_trap(); }
int cf_read(fileid_t *fp, caddr_t buf, size_t n) { __builtin_trap(); }

static int
read_elf(char *path, unsigned stage)
{
	int fd = boot_open_volume(path, boot_volume(path));
	struct bootstat st;
	if (fd < 0)
		return ENOENT;
	if (bufs_ops.fsw_fstat(fd, &st) || st.st_mode != S_IFREG ||
	    st.st_size < sizeof (Elf32_Ehdr) || st.st_size > 4 * 1024 * 1024) {
		bufs_ops.fsw_close(fd);
		return ENOEXEC;
	}

	/* File buffers use resident pages directly. Oversized slab requests
	 * can enter the firmware redzone allocator during early boot. */
	Elf32_Ehdr *elf = vmem_alloc(heap_arena, st.st_size, VM_NOSLEEP);
	if (!elf) {
		bufs_ops.fsw_close(fd);
		return ENOMEM;
	}
	ssize_t n = bufs_ops.fsw_read(fd, (char *)elf, st.st_size);
	int error = bufs_ops.fsw_close(fd) || n != st.st_size ? EIO : 0;
	unsigned char *id = elf->e_ident;
	if (!error && (id[EI_MAG0] != ELFMAG0 || id[EI_MAG1] != ELFMAG1 ||
	    id[EI_MAG2] != ELFMAG2 || id[EI_MAG3] != ELFMAG3 ||
	    id[EI_CLASS] != ELFCLASS32 || id[EI_DATA] != ELFDATA2LSB ||
	    elf->e_machine != EM_386))
		error = ENOEXEC;
	if (!error)
		report(stage, (uintptr_t)elf, st.st_size);
	vmem_free(heap_arena, elf, st.st_size);
	return error;
}

char canonical[MAXPATHLEN];
static char candidate[MAXPATHLEN];
static char executable[MAXPATHLEN] = "/sbin/init";
extern int boot_lookup(pathname_t *, pathname_t *, struct inode **);

__attribute__((export_name("programName")))
uintptr_t program_name(void) { return (uintptr_t)executable; }

const char *boot_executable(void) { return canonical; }

static int
prepare_path(pathname_t *in)
{
	pathname_t out = { .pn_buf = candidate, .pn_bufsize = sizeof (candidate) };
	struct inode *ip;
	int error = boot_lookup(in, &out, &ip);
	if (!error && ((ip->i_mode & S_IFMT) != S_IFREG || !(ip->i_mode & 0111)))
		error = EACCES;
	return -(error ? error : read_elf(candidate, 12));
}

__attribute__((export_name("prepareImage")))
int
prepare_image(uint32_t path)
{
	pathname_t in;
	int error = pn_get((void *)(uintptr_t)path, UIO_USERSPACE, &in);
	if (error)
		return -error;
	int result = prepare_path(&in);
	pn_free(&in);
	return result;
}

int
prepare_shell(void)
{
	char name[MAXPATHLEN] = "/sbin/sh";
	pathname_t in = { .pn_buf = name, .pn_bufsize = sizeof (name),
	    .pn_path = name, .pn_pathlen = strlen(name) };
	return prepare_path(&in);
}

void
commit_image(void)
{
	bcopy(candidate, canonical, sizeof (canonical));
}

void
read_archive(void)
{
	if (bufs_ops.fsw_mountroot("boot_archive"))
		__builtin_trap();

	pathname_t in = { .pn_buf = executable, .pn_bufsize = sizeof (executable),
	    .pn_path = executable, .pn_pathlen = strlen(executable) };
	pathname_t out = { .pn_buf = canonical, .pn_bufsize = sizeof (canonical) };
	if (boot_lookup(&in, &out, NULL))
		__builtin_trap();
	if (read_elf(canonical, 6) || read_elf("/lib/ld.so.1", 7))
		__builtin_trap();
	run_process();
	if (bufs_ops.fsw_unmountroot())
		__builtin_trap();
}
