/*
 * WUJI writable /private/var (and /private/tmp) bootstrap.
 *
 * Sequence (inside load_init_program, before the executable loads):
 *   1. hold the lower readonly APFS /private/var root vnode
 *   2. load com.apple.filesystems.tmpfs (prelinked original kext)
 *   3. mount writable 512 MiB tmpfs over /private/var (user-memory mount ABI)
 *   4. copy the lower skeleton across by vnode-relative traversal using the
 *      exact kernel struct dirent ABI (the mount now covers the path, so path
 *      lookup cannot reach the lower volume)
 *   5. recursively create required parent+leaf dirs (wuji_mkdir_p) and write
 *      the 9 bring-up binary preference plists
 *   6. if /private/tmp exists on a read-only mount, mount a 64 MiB writable
 *      tmpfs over /private/tmp (mode 01777) so /tmp -> /private/tmp is writable
 */
#include <stddef.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/mount_internal.h>
#include <sys/vnode_internal.h>
#include <sys/namei.h>
#include <sys/dirent.h>
#include <sys/uio.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/stat.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/vm_param.h>

#include "wuji_var_seed_plists.h"

/* struct mount_args is generated-only in this tree; define the syscall ABI locally
 * with exactly the layout mount(2) uses (and offline-owner-systemos-mount.patch assumes). */
struct mount_args {
	user_addr_t type;
	user_addr_t path;
	int flags;
	user_addr_t data;
};

extern int wuji_load_tmpfs(void);
#include <libkern/copyio.h>
extern int mount(proc_t, struct mount_args *, int32_t *);

struct wuji_tmpfs_args {
	uint64_t max_pages;
	uint64_t max_nodes;
	uint64_t flags;
};

#define WUJI_TMPFS_MAX_PAGES     131072ULL /* 512 MiB for /private/var */
#define WUJI_TMPFS_MAX_NODES     65536ULL
#define WUJI_TMP_TMPFS_MAX_PAGES 16384ULL  /* 64 MiB for /private/tmp */
#define WUJI_TMP_TMPFS_MAX_NODES 8192ULL
#define WUJI_COPYBUF             8192

static int
wuji_var_mkdir(const char *path, int mode, vfs_context_t ctx)
{
	struct nameidata nd;
	struct vnode_attr va;
	vnode_t dvp;
	int error;

	VATTR_INIT(&va);
	VATTR_SET(&va, va_mode, mode & ALLPERMS);
	VATTR_SET(&va, va_type, VDIR);
	NDINIT(&nd, CREATE, OP_MKDIR, LOCKPARENT | AUDITVNPATH1, UIO_SYSSPACE,
	    CAST_USER_ADDR_T(path), ctx);
	nd.ni_cnd.cn_flags |= WILLBEDIR;
	nd.ni_flag = NAMEI_COMPOUNDMKDIR;
	error = namei(&nd);
	if (error) {
		return error;
	}
	dvp = nd.ni_dvp;
	if (nd.ni_vp != NULLVP) {
		int isdir = vnode_isdir(nd.ni_vp);
		vnode_put(nd.ni_vp);
		nameidone(&nd);
		vnode_put(dvp);
		return isdir ? 0 : EEXIST;
	}
	error = vn_authorize_mkdir(dvp, &nd.ni_cnd, &va, ctx, NULL);
	if (error == 0) {
		error = VNOP_MKDIR(dvp, &nd.ni_vp, &nd.ni_cnd, &va, ctx);
	}
	if (nd.ni_vp != NULLVP) {
		vnode_put(nd.ni_vp);
	}
	nameidone(&nd);
	vnode_put(dvp);
	return error;
}

/* Recursively ensure every parent directory and the leaf directory exist. */
static int
wuji_mkdir_p(const char *path, int mode, vfs_context_t ctx)
{
	char buf[MAXPATHLEN];
	size_t len;

	if (path == NULL || path[0] == '\0') {
		return EINVAL;
	}
	len = strlcpy(buf, path, sizeof(buf));
	if (len >= sizeof(buf)) {
		return ENAMETOOLONG;
	}
	while (len > 1 && buf[len - 1] == '/') {
		buf[--len] = '\0';
	}
	for (char *p = buf + 1; *p != '\0'; p++) {
		if (*p == '/') {
			*p = '\0';
			int rc = wuji_var_mkdir(buf, 0755, ctx);
			*p = '/';
			if (rc != 0 && rc != EEXIST) {
				/* Existing read-only ancestors (e.g. /private) may return EROFS;
				 * verify whether the component already exists as a directory. */
				vnode_t check = NULLVP;
				*p = '\0';
				int lerr = vnode_lookup(buf, 0, &check, ctx);
				*p = '/';
				if (lerr == 0) {
					int isdir = vnode_isdir(check);
					vnode_put(check);
					if (isdir) {
						continue;
					}
				}
				return rc;
			}
		}
	}
	int rc = wuji_var_mkdir(buf, mode, ctx);
	return (rc == EEXIST) ? 0 : rc;
}

static int
wuji_var_write_file(const char *path, const uint8_t *bytes, uint32_t length,
    int mode, vfs_context_t ctx)
{
	vnode_t vp = NULLVP;
	int error, remaining = -1;
	char parent[MAXPATHLEN];

	strlcpy(parent, path, sizeof(parent));
	char *slash = strrchr(parent, '/');
	if (slash != NULL && slash != parent) {
		*slash = 0;
		error = wuji_mkdir_p(parent, 0755, ctx);
		if (error != 0) {
			printf("wuji: var seed mkdir_p %s rc=%d\n", parent, error);
			return error;
		}
	}
	error = vnode_open(path, FWRITE | O_CREAT | O_TRUNC | O_NOFOLLOW, mode, 0, &vp, ctx);
	if (error) {
		return error;
	}
	error = vn_rdwr(UIO_WRITE, vp, (caddr_t)bytes, (int)length, 0,
	    UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &remaining, vfs_context_proc(ctx));
	if (!error && remaining != 0) {
		error = EIO;
	}
	(void)vnode_close(vp, FWRITE, ctx);
	return error;
}

/* copy one regular file child -> dst path, kernel-space both ends */
static int
wuji_var_copy_file(vnode_t src, const char *dst_path, vfs_context_t ctx)
{
	struct vnode_attr va;
	vnode_t out = NULLVP;
	uint8_t *buf;
	int error;
	mode_t mode = 0644;
	off_t read_off = 0;
	off_t write_off = 0;

	buf = kalloc_data(WUJI_COPYBUF, Z_WAITOK);
	if (buf == NULL) {
		return ENOMEM;
	}
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_mode);
	if (vnode_getattr(src, &va, ctx) == 0 && (va.va_mode & ACCESSPERMS)) {
		mode = va.va_mode & ACCESSPERMS;
	}
	error = vnode_open(dst_path, FWRITE | O_CREAT | O_TRUNC | O_NOFOLLOW, mode, 0, &out, ctx);
	if (error) {
		kfree_data(buf, WUJI_COPYBUF);
		return error;
	}
	for (;;) {
		uio_t rd = uio_create(1, read_off, UIO_SYSSPACE, UIO_READ);
		size_t got;

		if (rd == NULL) {
			error = ENOMEM;
			break;
		}
		uio_addiov(rd, CAST_USER_ADDR_T(buf), WUJI_COPYBUF);
		error = VNOP_READ(src, rd, 0, ctx);
		got = WUJI_COPYBUF - (size_t)uio_resid(rd);
		read_off += (off_t)got;
		uio_free(rd);
		if (error || got == 0) {
			break;
		}
		int remaining = -1;
		int werr = vn_rdwr(UIO_WRITE, out, (caddr_t)buf, (int)got, write_off,
		    UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &remaining, vfs_context_proc(ctx));
		if (werr == 0 && remaining != 0) {
			werr = EIO;
		}
		if (werr) {
			error = werr;
			break;
		}
		write_off += (off_t)got;
	}
	(void)vnode_close(out, FWRITE, ctx);
	kfree_data(buf, WUJI_COPYBUF);
	return error;
}

/* symlink creation */
static int
wuji_var_symlink(const char *target, const char *path, vfs_context_t ctx)
{
	struct nameidata nd;
	struct vnode_attr va;
	vnode_t dvp;
	int error;

	VATTR_INIT(&va);
	VATTR_SET(&va, va_mode, 0777);
	VATTR_SET(&va, va_type, VLNK);
	NDINIT(&nd, CREATE, OP_SYMLINK, LOCKPARENT, UIO_SYSSPACE, CAST_USER_ADDR_T(path), ctx);
	error = namei(&nd);
	if (error) {
		return error;
	}
	dvp = nd.ni_dvp;
	if (nd.ni_vp != NULLVP) {
		vnode_put(nd.ni_vp);
		nameidone(&nd);
		vnode_put(dvp);
		return 0;
	}
	error = VNOP_SYMLINK(dvp, &nd.ni_vp, &nd.ni_cnd, &va, (char *)target, ctx);
	if (nd.ni_vp != NULLVP) {
		vnode_put(nd.ni_vp);
	}
	nameidone(&nd);
	vnode_put(dvp);
	return error;
}

/* the lookup helper: componentname-relative, coverage-proof */
static int
wuji_var_lookup_child(vnode_t parent, const char *name, vnode_t *out, vfs_context_t ctx)
{
	struct componentname cn;

	memset(&cn, 0, sizeof(cn));
	cn.cn_nameiop = LOOKUP;
	cn.cn_flags = ISLASTCN;
	cn.cn_nameptr = (char *)name;
	cn.cn_namelen = (int)strlen(name);
	return VNOP_LOOKUP(parent, out, &cn, ctx);
}

/*
 * Recursively copy a directory's children from the lower volume into the writable
 * mount.  All source access is vnode-relative so the covered /private/var path
 * cannot confuse the traversal.
 */
static int
wuji_var_copy_children(vnode_t src_dir, const char *dst_path, vfs_context_t ctx, int depth)
{
	const size_t hdr_len = offsetof(struct dirent, d_name);
	char *buf;
	off_t cookie = 0;
	int eof = 0, error = 0, entries = 0;

	if (depth > 8) {
		return EINVAL;
	}
	buf = kalloc_data(WUJI_COPYBUF, Z_WAITOK);
	if (buf == NULL) {
		return ENOMEM;
	}
	while (!error && !eof) {
		uio_t uio = uio_create(1, cookie, UIO_SYSSPACE, UIO_READ);
		int num = 0;
		user_ssize_t resid;
		size_t avail, off;

		if (uio == NULL) {
			error = ENOMEM;
			break;
		}
		uio_addiov(uio, CAST_USER_ADDR_T(buf), WUJI_COPYBUF);
		error = VNOP_READDIR(src_dir, uio, 0, &eof, &num, ctx);
		resid = uio_resid(uio);
		avail = (resid >= 0 && (size_t)resid <= WUJI_COPYBUF)
		    ? (WUJI_COPYBUF - (size_t)resid) : 0;
		cookie = uio_offset(uio);
		uio_free(uio);
		if (error) {
			printf("wuji: var readdir rc=%d resid=%lld eof=%d num=%d at %s\n",
			    error, (long long)resid, eof, num, dst_path);
			break;
		}
		if (avail == 0) {
			if (depth == 0 && entries == 0) {
				printf("wuji: var readdir empty rc=0 resid=%lld eof=%d num=%d at %s\n",
				    (long long)resid, eof, num, dst_path);
			}
			break;
		}
		off = 0;
		while (off + hdr_len <= avail) {
			const struct dirent *de = (const struct dirent *)(const void *)(buf + off);
			uint16_t reclen = de->d_reclen;
			uint8_t namelen = de->d_namlen;
			char name[MAXNAMLEN + 1], child_dst[MAXPATHLEN];

			if (reclen < hdr_len || off + reclen > avail ||
			    namelen == 0 || namelen > MAXNAMLEN ||
			    hdr_len + namelen > reclen) {
				printf("wuji: var readdir bad record at %s off=%zu avail=%zu hdr=%zu reclen=%u namelen=%u\n",
				    dst_path, off, avail, hdr_len, (unsigned)reclen, (unsigned)namelen);
				break;
			}
			memcpy(name, de->d_name, namelen);
			name[namelen] = '\0';
			off += reclen;
			if (!strcmp(name, ".") || !strcmp(name, "..") || !strcmp(name, "staged_system_apps")) {
				continue;
			}
			entries++;
			/* resolve the child inside the source volume relative to this directory */
			vnode_t child = NULLVP;
			int lerr = wuji_var_lookup_child(src_dir, name, &child, ctx);
			if (lerr) {
				printf("wuji: var copy child %s/%s lookup rc=%d\n", dst_path, name, lerr);
				continue;
			}
			snprintf(child_dst, sizeof(child_dst), "%s/%s", dst_path, name);
			enum vtype vt = vnode_vtype(child);
			int cerr = 0;
			if (vt == VDIR) {
				cerr = wuji_mkdir_p(child_dst, 0755, ctx);
				if (cerr == 0) {
					cerr = wuji_var_copy_children(child, child_dst, ctx, depth + 1);
				}
			} else if (vt == VREG) {
				cerr = wuji_var_copy_file(child, child_dst, ctx);
			} else if (vt == VLNK) {
				char target[MAXPATHLEN];
				uio_t luio = uio_create(1, 0, UIO_SYSSPACE, UIO_READ);
				if (luio != NULL) {
					uio_addiov(luio, CAST_USER_ADDR_T(target), sizeof(target) - 1);
					int rerr = VNOP_READLINK(child, luio, ctx);
					size_t tl = sizeof(target) - 1 - (size_t)uio_resid(luio);
					uio_free(luio);
					if (!rerr && tl < sizeof(target)) {
						target[tl] = 0;
						cerr = wuji_var_symlink(target, child_dst, ctx);
					}
				}
			}
			vnode_put(child);
			if (cerr) {
				printf("wuji: var copy %s rc=%d\n", child_dst, cerr);
			}
		}
		if (eof) {
			break;
		}
	}
	kfree_data(buf, WUJI_COPYBUF);
	if (!error) {
		if (depth == 0 || entries == 0) {
			printf("wuji: var copy entries=%d at %s\n", entries, dst_path);
		}
	}
	return error;
}

static int
wuji_mount_tmpfs(proc_t p, user_addr_t scratch, const char *mountpoint,
    uint64_t max_pages, uint64_t max_nodes)
{
	struct wuji_tmpfs_args args = {
		.max_pages = max_pages,
		.max_nodes = max_nodes,
		.flags = 0,
	};
	struct mount_args request = {
		.type = scratch + 0x100,
		.path = scratch + 0x120,
		.flags = 0,
		.data = scratch + 0x200,
	};
	size_t path_len = strlen(mountpoint) + 1;
	int32_t result = 0;
	vnode_t mvp = NULLVP;
	int error;

	if (path_len > 0xe0) {
		return ENAMETOOLONG;
	}
	error = copyout("tmpfs", request.type, 6);
	if (!error) error = copyout(mountpoint, request.path, path_len);
	if (!error) error = copyout(&args, request.data, sizeof(args));
	if (error) {
		printf("wuji: tmpfs copyout %s rc=%d\n", mountpoint, error);
		return error;
	}
	error = mount(p, &request, &result);
	printf("wuji: tmpfs mount %s rc=%d result=%d\n", mountpoint, error, result);
	if (error) {
		return error;
	}
	error = vnode_lookup(mountpoint, 0, &mvp, vfs_context_kernel());
	if (!error) {
		mount_t mp = vnode_mount(mvp);
		int rdonly = mp && (vfs_flags(mp) & MNT_RDONLY) != 0;
		const char *fstype = mp && vfs_statfs(mp) ? vfs_statfs(mp)->f_fstypename : "???";

		printf("wuji: %s fstype=%s readonly=%d\n", mountpoint, fstype, rdonly);
		if (!mp || rdonly || strcmp(fstype, "tmpfs")) {
			vnode_put(mvp);
			return EINVAL;
		}
		vnode_put(mvp);
		return 0;
	}
	printf("wuji: %s lookup rc=%d\n", mountpoint, error);
	return error;
}

int wuji_var_prepare(proc_t p, user_addr_t scratch);
int
wuji_var_prepare(proc_t p, user_addr_t scratch)
{
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t lower = NULLVP;
	int error;

	/* capture the lower readonly /private/var before covering it */
	error = vnode_lookup("/private/var", 0, &lower, ctx);
	if (error) {
		printf("wuji: lower /private/var lookup rc=%d\n", error);
		return error;
	}
	printf("wuji: lower /private/var held\n");

	error = wuji_load_tmpfs();
	printf("wuji: tmpfs kext load rc=%d\n", error);
	if (error != 0 && error != EEXIST) {
		vnode_put(lower);
		return error;
	}
	error = wuji_mount_tmpfs(p, scratch, "/private/var",
	    WUJI_TMPFS_MAX_PAGES, WUJI_TMPFS_MAX_NODES);
	if (error) {
		printf("wuji: var mount failed rc=%d\n", error);
		vnode_put(lower);
		return error;
	}
	printf("wuji: /private/var writable\n");

	error = wuji_var_copy_children(lower, "/private/var", ctx, 0);
	if (error) {
		printf("wuji: var copy rc=%d\n", error);
	}
	vnode_put(lower);

	static const struct { const char *path; int mode; } dirs[] = {
		{ "keybags", 0755 }, { "mobile/tmp", 0755 }, { "tmp", 01777 }, { "run", 0755 },
		{ "log/com.apple.xpc.launchd", 0755 }, { "db/timezone", 0755 }, { "cores", 0755 },
		{ "dirs_cleaner", 0755 }, { "containers/Bundle", 0755 }, { "containers/Data/System", 0755 },
		{ "containers/Shared/SystemGroup", 0755 }, { "containers/Temp", 0755 },
		{ "mobile/Library/Preferences", 0755 }, { "root/Library/Preferences", 0755 },
	};
	for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		char path[MAXPATHLEN];
		snprintf(path, sizeof(path), "/private/var/%s", dirs[i].path);
		int rc = wuji_mkdir_p(path, dirs[i].mode, ctx);
		if (rc != 0) {
			printf("wuji: var mkdir_p %s rc=%d\n", path, rc);
		}
	}

	for (unsigned i = 0; i < sizeof(wuji_seed_files) / sizeof(wuji_seed_files[0]); i++) {
		char path[MAXPATHLEN];
		snprintf(path, sizeof(path), "/private/var/%s", wuji_seed_files[i].path);
		error = wuji_var_write_file(path, wuji_seed_files[i].bytes,
		    wuji_seed_files[i].length, (int)wuji_seed_files[i].mode, ctx);
		if (error) {
			printf("wuji: var seed write %s rc=%d\n", path, error);
			return error;
		}
	}
	printf("wuji: /private/var seed done\n");

	/* Also mount a small writable tmpfs on /private/tmp if it exists on a read-only
	 * mount (iOS /tmp -> private/tmp lives outside /private/var). Non-fatal if absent. */
	{
		vnode_t tmpvp = NULLVP;
		if (vnode_lookup("/private/tmp", 0, &tmpvp, ctx) == 0) {
			mount_t tmp_mp = vnode_mount(tmpvp);
			int is_dir = vnode_isdir(tmpvp);
			int is_ro = tmp_mp && (vfs_flags(tmp_mp) & MNT_RDONLY) != 0;
			vnode_put(tmpvp);
			if (is_dir && is_ro) {
				int trc = wuji_mount_tmpfs(p, scratch, "/private/tmp",
				    WUJI_TMP_TMPFS_MAX_PAGES, WUJI_TMP_TMPFS_MAX_NODES);
				if (trc == 0) {
					vnode_t new_tmp = NULLVP;
					if (vnode_lookup("/private/tmp", 0, &new_tmp, ctx) == 0) {
						struct vnode_attr tva;
						VATTR_INIT(&tva);
						VATTR_SET(&tva, va_mode, 01777);
						(void)vnode_setattr(new_tmp, &tva, ctx);
						vnode_put(new_tmp);
					}
					printf("wuji: /private/tmp writable\n");
				}
			}
		}
	}

	return 0;
}
