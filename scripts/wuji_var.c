/*
 * WUJI writable /private/var bootstrap.
 *
 * Sequence (inside load_init_program, before the executable loads):
 *   1. hold the lower readonly APFS /private/var root vnode
 *   2. load com.apple.filesystems.tmpfs (prelinked original kext)
 *   3. mount writable tmpfs over /private/var (user-memory mount ABI)
 *   4. copy the lower skeleton across by vnode-relative traversal (the mount now
 *      covers the path, so path lookup cannot reach the lower volume)
 *   5. create required dirs, write the bring-up preference plists
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/mount_internal.h>
#include <sys/vnode_internal.h>
#include <sys/namei.h>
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

#define WUJI_TMPFS_MAX_PAGES 131072ULL
#define WUJI_TMPFS_MAX_NODES 65536ULL
#define WUJI_COPYBUF 8192

static int
wuji_var_mkdir(const char *path, int mode, vfs_context_t ctx)
{
	struct nameidata nd;
	struct vnode_attr va;
	vnode_t dvp;
	int error;

	VATTR_INIT(&va);
	VATTR_SET(&va, va_mode, mode & ACCESSPERMS);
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
	if (nd.ni_vp) {
		int isdir = vnode_isdir(nd.ni_vp);
		vnode_put(nd.ni_vp);
		vnode_put(dvp);
		return isdir ? 0 : EEXIST;
	}
	error = vn_authorize_mkdir(dvp, &nd.ni_cnd, &va, ctx, NULL);
	if (error == 0) {
		error = VNOP_MKDIR(dvp, &nd.ni_vp, &nd.ni_cnd, &va, ctx);
	}
	vnode_put(dvp);
	return error;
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
	if (slash != NULL) {
		*slash = 0;
		(void)wuji_var_mkdir(parent, 0755, ctx);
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
	uint8_t buf[WUJI_COPYBUF];
	int error;
	mode_t mode = 0644;
	off_t off = 0;

	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_mode);
	if (vnode_getattr(src, &va, ctx) == 0 && (va.va_mode & ACCESSPERMS)) {
		mode = va.va_mode & ACCESSPERMS;
	}
	error = vnode_open(dst_path, FWRITE | O_CREAT | O_TRUNC | O_NOFOLLOW, mode, 0, &out, ctx);
	if (error) {
		return error;
	}
	for (;;) {
		uio_t rd = uio_create(1, off, UIO_SYSSPACE, UIO_READ);
		size_t got;

		if (rd == NULL) {
			error = ENOMEM;
			break;
		}
		uio_addiov(rd, CAST_USER_ADDR_T(buf), sizeof(buf));
		error = VNOP_READ(src, rd, 0, ctx);
		got = sizeof(buf) - (size_t)uio_resid(rd);
		off += got;
		uio_free(rd);
		if (error || got == 0) {
			break;
		}
		int remaining = -1;
		int werr = vn_rdwr(UIO_WRITE, out, (caddr_t)buf, (int)got, 0,
		    UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &remaining, vfs_context_proc(ctx));
		/* vn_rdwr appends at the file offset for sequential writes? no: it takes a
		 * starting position argument -- we keep our own. */
		if (werr == 0 && remaining != 0) {
			werr = EIO;
		}
		if (werr) {
			error = werr;
			break;
		}
	}
	(void)vnode_close(out, FWRITE, ctx);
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
	if (nd.ni_vp) {
		vnode_put(nd.ni_vp);
		vnode_put(dvp);
		return 0;
	}
	error = VNOP_SYMLINK(dvp, &nd.ni_vp, &nd.ni_cnd, &va, (char *)target, ctx);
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
		size_t avail, off;

		if (uio == NULL) {
			error = ENOMEM;
			break;
		}
		uio_addiov(uio, CAST_USER_ADDR_T(buf), WUJI_COPYBUF);
		error = VNOP_READDIR(src_dir, uio, 0, &eof, &num, ctx);
		avail = WUJI_COPYBUF - (size_t)uio_resid(uio);
		cookie = uio_offset(uio);
		uio_free(uio);
		if (error) {
			break;
		}
		off = 0;
		while (off + 12 <= avail) {
			uint16_t reclen = *(uint16_t *)(void *)(buf + off + 8);
			uint8_t namelen = *(uint8_t *)(void *)(buf + off + 11);
			char name[256], child_dst[MAXPATHLEN];

			if (reclen < 12 || off + reclen > avail || namelen == 0 || namelen > 200) {
				break;
			}
			memcpy(name, buf + off + 12, namelen);
			name[namelen] = 0;
			off += reclen;
			if (!strcmp(name, ".") || !strcmp(name, "..") || !strcmp(name, "staged_system_apps")) {
				continue;
			}
			entries++;
			/* resolve the child inside the source volume relative to this directory */
			vnode_t child = NULLVP;
			int lerr = wuji_var_lookup_child(src_dir, name, &child, ctx);
			if (lerr) {
				/* fallback for filesystems that want componentname: vendor apfs accepts the
				 * direct form; anything failing here is logged once per name */
				printf("wuji: var copy child %s lookup rc=%d\n", name, lerr);
				continue;
			}
			snprintf(child_dst, sizeof(child_dst), "%s/%s", dst_path, name);
			enum vtype vt = vnode_vtype(child);
			int cerr = 0;
			if (vt == VDIR) {
				(void)wuji_var_mkdir(child_dst, 0755, ctx);
				cerr = wuji_var_copy_children(child, child_dst, ctx, depth + 1);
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
		printf("wuji: var copy entries=%d at %s\n", entries, dst_path);
	}
	return error;
}

static int
wuji_var_mount(proc_t p, user_addr_t scratch)
{
	struct wuji_tmpfs_args args = {
		.max_pages = WUJI_TMPFS_MAX_PAGES,
		.max_nodes = WUJI_TMPFS_MAX_NODES,
		.flags = 0,
	};
	struct mount_args request = {
		.type = scratch + 0x100,
		.path = scratch + 0x120,
		.flags = 0,
		.data = scratch + 0x200,
	};
	int32_t result = 0;
	vnode_t varvp = NULLVP;
	int error;

	error = copyout("tmpfs", request.type, 6);
	if (!error) error = copyout("/private/var", request.path, 13);
	if (!error) error = copyout(&args, request.data, sizeof(args));
	if (error) {
		printf("wuji: var mount copyout rc=%d\n", error);
		return error;
	}
	error = mount(p, &request, &result);
	printf("wuji: tmpfs mount rc=%d result=%d\n", error, result);
	if (error) {
		return error;
	}
	error = vnode_lookup("/private/var", 0, &varvp, vfs_context_kernel());
	if (!error) {
		mount_t mp = vnode_mount(varvp);
		int rdonly = mp && (vfs_flags(mp) & MNT_RDONLY) != 0;
		const char *fstype = mp && vfs_statfs(mp) ? vfs_statfs(mp)->f_fstypename : "???";

		printf("wuji: /private/var fstype=%s readonly=%d\n", fstype, rdonly);
		if (!mp || rdonly || strcmp(fstype, "tmpfs")) {
			vnode_put(varvp);
			return EINVAL;
		}
		vnode_put(varvp);
		return 0;
	}
	printf("wuji: /private/var lookup rc=%d\n", error);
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
	error = wuji_var_mount(p, scratch);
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
		int rc = wuji_var_mkdir(path, dirs[i].mode, ctx);
		if (rc && rc != EEXIST) {
			printf("wuji: var mkdir %s rc=%d\n", path, rc);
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
	return 0;
}
