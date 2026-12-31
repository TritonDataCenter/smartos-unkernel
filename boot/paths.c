/* Use the same inode and directory reader as boot_ufs. The full vnode
 * lookup path depends on a mounted VFS and a process credential. */
#include <fs/ufsops.c>
#include <sys/pathname.h>
#include <sys/errno.h>

__attribute__((import_module("user"), import_name("load8")))
extern int load8(uint32_t);

int
copyinstr(const char *src, char *dst, size_t cap, size_t *used)
{
	uintptr_t addr = (uintptr_t)src;
	for (size_t i = 0; i < cap; ++i) {
		int byte = addr <= UINT32_MAX ? load8(addr++) : -1;
		if (byte < 0)
			return EFAULT;
		dst[i] = byte;
		if (byte == 0) {
			if (used)
				*used = i + 1;
			return 0;
		}
	}
	return ENAMETOOLONG;
}

void ovbcopy(const void *src, void *dst, size_t n) { bcopy(src, dst, n); }

/* Resolve absolute paths from the read-only archive root. A symlink
 * rewrites the pending pathname, retaining its parent for relative links. */
int
boot_lookup(pathname_t *in, pathname_t *out, struct inode **node)
{
	if (!ufs_devp)
		return ENODEV;
	if (!in->pn_pathlen || in->pn_path[0] != '/')
		return ENOENT;
	fileid_t f = { .fi_devp = ufs_devp };
	char component[MAXNAMELEN];
	unsigned links = 0;
	size_t n = 0;
	ino_t parent = UFSROOTINO;
	while (in->pn_pathlen) {
		if (openi(&f, parent) || !f.fi_inode)
			return EIO;
		if ((f.fi_inode->i_smode & IFMT) != IFDIR)
			return ENOTDIR;
		pn_skipslash(in);
		if (!in->pn_pathlen)
			break;
		int error = pn_getcomponent(in, component);
		if (error)
			return error;
		if (strcmp(component, ".") == 0)
			continue;
		ino_t ino = dlook(&f, component);
		if (!ino)
			return ENOENT;
		if (openi(&f, ino) || !f.fi_inode)
			return EIO;
		if ((f.fi_inode->i_smode & IFMT) == IFLNK) {
			if (++links > MAXSYMLINKS)
				return ELOOP;
			size_t size = f.fi_inode->i_size;
			if (!size || size > DEV_BSIZE)
				return ENAMETOOLONG;
			f.fi_blocknum = fsbtodb(&ufs_devp->un_fs.di_fs, f.fi_inode->i_db[0]);
			f.fi_count = DEV_BSIZE;
			f.fi_memp = NULL;
			if (diskread(&f))
				return EIO;
			pathname_t link = { .pn_path = f.fi_memp, .pn_pathlen = size };
			if (*link.pn_path == '/') {
				n = 0;
				parent = UFSROOTINO;
			}
			if ((error = pn_insert(in, &link, strlen(component))) != 0)
				return error;
			continue;
		}
		parent = ino;
		if (strcmp(component, "..") == 0) {
			while (n && out->pn_buf[--n] != '/') {}
			continue;
		}
		size_t len = strlen(component);
		if (n + 1 + len >= out->pn_bufsize)
			return ENAMETOOLONG;
		out->pn_buf[n++] = '/';
		bcopy(component, out->pn_buf + n, len);
		n += len;
	}
	if (!n)
		out->pn_buf[n++] = '/';
	out->pn_buf[n] = 0;
	out->pn_path = out->pn_buf;
	out->pn_pathlen = n;
	if (node)
		*node = f.fi_inode;
	return 0;
}

int
lookuppn(pathname_t *in, pathname_t *out, int follow, vnode_t **dir, vnode_t **vp)
{
	if (!out || dir || vp || follow != FOLLOW)
		return ENOTSUP;
	return boot_lookup(in, out, NULL);
}
