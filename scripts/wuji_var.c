/*
 * WUJI writable /private/var (and /private/tmp) bootstrap.
 *
 * Sequence (inside load_init_program, before the executable loads):
 *   1. hold the lower readonly APFS /private/var root vnode
 *   2. load com.apple.filesystems.tmpfs (prelinked original kext)
 *   3. mount writable 512 MiB tmpfs over /private/var (user-memory mount ABI)
 *   4. copy the lower skeleton across via a non-recursive heap-allocated BFS
 *      worklist using the exact kernel struct dirent ABI and heap scratch
 *      buffers (keeping peak kernel stack well under 1-2 KiB on 16 KiB stack)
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
#define WUJI_READDIR_BUF         4096
#define WUJI_COPY_BUF            8192
#define WUJI_VAR_MAX_DEPTH       16
#define WUJI_VAR_MAX_DIRS        16384

/* Single heap-allocated scratch context shared across all helpers so no function
 * places large path buffers, I/O buffers, nameidata, or vnode_attr on the 16 KiB
 * kernel stack.  Helpers use disjoint fields (no aliasing). */
struct wuji_var_scratch {
	char              readdir_buf[WUJI_READDIR_BUF];
	uint8_t           copy_buf[WUJI_COPY_BUF];
	char              name_buf[MAXNAMLEN + 1];
	char              child_dst[MAXPATHLEN];
	char              link_target[MAXPATHLEN];
	char              mkdir_buf[MAXPATHLEN];
	char              parent_buf[MAXPATHLEN];
	char              path_buf[MAXPATHLEN];
	struct nameidata  nd;
	struct vnode_attr va;
};

struct wuji_dir_item {
	struct wuji_dir_item *next;
	vnode_t               dir_vp;
	char                 *dst_path;
	size_t                dst_alloc;
	int                   depth;
	int                   own_vp;
};

static void
wuji_dir_item_free(struct wuji_dir_item *item)
{
	if (item == NULL) {
		return;
	}
	if (item->own_vp && item->dir_vp != NULLVP) {
		vnode_put(item->dir_vp);
	}
	if (item->dst_path != NULL) {
		kfree_data(item->dst_path, item->dst_alloc);
	}
	kfree_data(item, sizeof(*item));
}

static int
wuji_dir_queue_push(struct wuji_dir_item **head, struct wuji_dir_item **tail,
    vnode_t dir_vp, const char *dst_path, int depth, int own_vp)
{
	struct wuji_dir_item *item;
	size_t alloc_len;

	if (dst_path == NULL) {
		return EINVAL;
	}
	alloc_len = strlen(dst_path) + 1;
	item = kalloc_data(sizeof(*item), Z_WAITOK);
	if (item == NULL) {
		return ENOMEM;
	}
	item->dst_path = kalloc_data(alloc_len, Z_WAITOK);
	if (item->dst_path == NULL) {
		kfree_data(item, sizeof(*item));
		return ENOMEM;
	}
	memcpy(item->dst_path, dst_path, alloc_len);
	item->next = NULL;
	item->dir_vp = dir_vp;
	item->dst_alloc = alloc_len;
	item->depth = depth;
	item->own_vp = own_vp;

	if (*tail != NULL) {
		(*tail)->next = item;
	} else {
		*head = item;
	}
	*tail = item;
	return 0;
}

static struct wuji_dir_item *
wuji_dir_queue_pop(struct wuji_dir_item **head, struct wuji_dir_item **tail)
{
	struct wuji_dir_item *item = *head;

	if (item == NULL) {
		return NULL;
	}
	*head = item->next;
	if (*head == NULL) {
		*tail = NULL;
	}
	item->next = NULL;
	return item;
}

/* Uses only sc->nd and sc->va. */
static int
wuji_var_mkdir(struct wuji_var_scratch *sc, const char *path, int mode, vfs_context_t ctx)
{
	vnode_t dvp;
	int error;

	VATTR_INIT(&sc->va);
	VATTR_SET(&sc->va, va_mode, mode & ALLPERMS);
	VATTR_SET(&sc->va, va_type, VDIR);
	NDINIT(&sc->nd, CREATE, OP_MKDIR, LOCKPARENT | AUDITVNPATH1, UIO_SYSSPACE,
	    CAST_USER_ADDR_T(path), ctx);
	sc->nd.ni_cnd.cn_flags |= WILLBEDIR;
	sc->nd.ni_flag = NAMEI_COMPOUNDMKDIR;
	error = namei(&sc->nd);
	if (error) {
		return error;
	}
	dvp = sc->nd.ni_dvp;
	if (sc->nd.ni_vp != NULLVP) {
		int isdir = vnode_isdir(sc->nd.ni_vp);
		vnode_put(sc->nd.ni_vp);
		nameidone(&sc->nd);
		vnode_put(dvp);
		return isdir ? 0 : EEXIST;
	}
	error = vn_authorize_mkdir(dvp, &sc->nd.ni_cnd, &sc->va, ctx, NULL);
	if (error == 0) {
		error = VNOP_MKDIR(dvp, &sc->nd.ni_vp, &sc->nd.ni_cnd, &sc->va, ctx);
	}
	if (sc->nd.ni_vp != NULLVP) {
		vnode_put(sc->nd.ni_vp);
	}
	nameidone(&sc->nd);
	vnode_put(dvp);
	return error;
}

/* Recursively ensure every parent directory and the leaf directory exist.
 * Uses sc->mkdir_buf, sc->nd, sc->va. */
static int
wuji_mkdir_p(struct wuji_var_scratch *sc, const char *path, int mode, vfs_context_t ctx)
{
	size_t len;

	if (path == NULL || path[0] == '\0') {
		return EINVAL;
	}
	len = strlcpy(sc->mkdir_buf, path, sizeof(sc->mkdir_buf));
	if (len >= sizeof(sc->mkdir_buf)) {
		return ENAMETOOLONG;
	}
	while (len > 1 && sc->mkdir_buf[len - 1] == '/') {
		sc->mkdir_buf[--len] = '\0';
	}
	for (char *p = sc->mkdir_buf + 1; *p != '\0'; p++) {
		if (*p == '/') {
			*p = '\0';
			int rc = wuji_var_mkdir(sc, sc->mkdir_buf, 0755, ctx);
			if (rc != 0 && rc != EEXIST) {
				/* Existing read-only ancestors (e.g. /private) may return EROFS;
				 * verify whether the component already exists as a directory. */
				vnode_t check = NULLVP;
				int lerr = vnode_lookup(sc->mkdir_buf, 0, &check, ctx);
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
			*p = '/';
		}
	}
	int rc = wuji_var_mkdir(sc, sc->mkdir_buf, mode, ctx);
	return (rc == EEXIST) ? 0 : rc;
}

/* Uses sc->parent_buf (and wuji_mkdir_p -> sc->mkdir_buf, sc->nd, sc->va). */
static int
wuji_var_write_file(struct wuji_var_scratch *sc, const char *path, const uint8_t *bytes,
    uint32_t length, int mode, vfs_context_t ctx)
{
	vnode_t vp = NULLVP;
	int error, remaining = -1;

	strlcpy(sc->parent_buf, path, sizeof(sc->parent_buf));
	char *slash = strrchr(sc->parent_buf, '/');
	if (slash != NULL && slash != sc->parent_buf) {
		*slash = '\0';
		error = wuji_mkdir_p(sc, sc->parent_buf, 0755, ctx);
		if (error != 0) {
			printf("wuji: var seed mkdir_p %s rc=%d\n", sc->parent_buf, error);
			return error;
		}
	}
	error = vnode_open(path, FWRITE | O_CREAT | O_TRUNC | O_NOFOLLOW, mode, 0, &vp, ctx);
	if (error) {
		return error;
	}
	if (length > 0) {
		error = vn_rdwr(UIO_WRITE, vp, (caddr_t)bytes, (int)length, 0,
		    UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &remaining, vfs_context_proc(ctx));
		if (!error && remaining != 0) {
			error = EIO;
		}
	}
	(void)vnode_close(vp, FWRITE, ctx);
	return error;
}

/* Copy one regular file child -> dst_path using sc->copy_buf and sc->va. */
static int
wuji_var_copy_file(struct wuji_var_scratch *sc, vnode_t src, const char *dst_path,
    vfs_context_t ctx)
{
	vnode_t out = NULLVP;
	int error;
	mode_t mode = 0644;
	off_t read_off = 0;
	off_t write_off = 0;

	VATTR_INIT(&sc->va);
	VATTR_WANTED(&sc->va, va_mode);
	if (vnode_getattr(src, &sc->va, ctx) == 0 && (sc->va.va_mode & ACCESSPERMS)) {
		mode = sc->va.va_mode & ACCESSPERMS;
	}
	error = vnode_open(dst_path, FWRITE | O_CREAT | O_TRUNC | O_NOFOLLOW, mode, 0, &out, ctx);
	if (error) {
		return error;
	}
	for (;;) {
		uio_t rd = uio_create(1, read_off, UIO_SYSSPACE, UIO_READ);
		size_t got;

		if (rd == NULL) {
			error = ENOMEM;
			break;
		}
		uio_addiov(rd, CAST_USER_ADDR_T(sc->copy_buf), sizeof(sc->copy_buf));
		error = VNOP_READ(src, rd, 0, ctx);
		got = sizeof(sc->copy_buf) - (size_t)uio_resid(rd);
		read_off += (off_t)got;
		uio_free(rd);
		if (error || got == 0) {
			break;
		}
		int remaining = -1;
		int werr = vn_rdwr(UIO_WRITE, out, (caddr_t)sc->copy_buf, (int)got, write_off,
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
	return error;
}

/* Symlink creation using only sc->nd and sc->va. */
static int
wuji_var_symlink(struct wuji_var_scratch *sc, const char *target, const char *path,
    vfs_context_t ctx)
{
	vnode_t dvp;
	int error;

	VATTR_INIT(&sc->va);
	VATTR_SET(&sc->va, va_mode, 0777);
	VATTR_SET(&sc->va, va_type, VLNK);
	NDINIT(&sc->nd, CREATE, OP_SYMLINK, LOCKPARENT, UIO_SYSSPACE, CAST_USER_ADDR_T(path), ctx);
	error = namei(&sc->nd);
	if (error) {
		return error;
	}
	dvp = sc->nd.ni_dvp;
	if (sc->nd.ni_vp != NULLVP) {
		vnode_put(sc->nd.ni_vp);
		nameidone(&sc->nd);
		vnode_put(dvp);
		return 0;
	}
	error = VNOP_SYMLINK(dvp, &sc->nd.ni_vp, &sc->nd.ni_cnd, &sc->va, (char *)target, ctx);
	if (sc->nd.ni_vp != NULLVP) {
		vnode_put(sc->nd.ni_vp);
	}
	nameidone(&sc->nd);
	vnode_put(dvp);
	return error;
}

/* Componentname-relative child lookup, coverage-proof. */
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
 * Non-recursive BFS copy of the lower readonly /private/var tree into the writable
 * tmpfs mount.  All source directory access is vnode-relative so the covering mount
 * cannot obscure the lower volume, and all queue entries + buffers live on the heap.
 */
static int
wuji_var_copy_tree(struct wuji_var_scratch *sc, vnode_t lower_root,
    const char *root_dst, vfs_context_t ctx)
{
	const size_t hdr_len = offsetof(struct dirent, d_name);
	struct wuji_dir_item *q_head = NULL, *q_tail = NULL;
	uint32_t n_dirs = 0, n_files = 0, n_links = 0;
	int fatal_error;

	fatal_error = wuji_dir_queue_push(&q_head, &q_tail, lower_root, root_dst, 0, 0);
	if (fatal_error != 0) {
		return fatal_error;
	}

	while (q_head != NULL) {
		struct wuji_dir_item *cur = wuji_dir_queue_pop(&q_head, &q_tail);
		off_t cookie = 0;
		int eof = 0, dir_err = 0;

		while (!dir_err && !eof) {
			uio_t uio = uio_create(1, cookie, UIO_SYSSPACE, UIO_READ);
			int num = 0;
			user_ssize_t resid;
			size_t avail, off;

			if (uio == NULL) {
				dir_err = ENOMEM;
				break;
			}
			uio_addiov(uio, CAST_USER_ADDR_T(sc->readdir_buf), sizeof(sc->readdir_buf));
			dir_err = VNOP_READDIR(cur->dir_vp, uio, 0, &eof, &num, ctx);
			resid = uio_resid(uio);
			avail = (resid >= 0 && (size_t)resid <= sizeof(sc->readdir_buf))
			    ? (sizeof(sc->readdir_buf) - (size_t)resid) : 0;
			cookie = uio_offset(uio);
			uio_free(uio);
			if (dir_err != 0) {
				printf("wuji: var readdir rc=%d resid=%lld eof=%d num=%d at %s\n",
				    dir_err, (long long)resid, eof, num, cur->dst_path);
				break;
			}
			if (avail == 0) {
				break;
			}
			off = 0;
			while (off + hdr_len <= avail) {
				const struct dirent *de =
				    (const struct dirent *)(const void *)(sc->readdir_buf + off);
				uint16_t reclen = de->d_reclen;
				uint8_t namelen = de->d_namlen;

				if (reclen < hdr_len || off + reclen > avail ||
				    namelen == 0 || namelen > MAXNAMLEN ||
				    hdr_len + namelen > reclen) {
					printf("wuji: var readdir bad record at %s off=%zu avail=%zu hdr=%zu reclen=%u namelen=%u\n",
					    cur->dst_path, off, avail, hdr_len,
					    (unsigned)reclen, (unsigned)namelen);
					break;
				}
				memcpy(sc->name_buf, de->d_name, namelen);
				sc->name_buf[namelen] = '\0';
				off += reclen;
				if (!strcmp(sc->name_buf, ".") || !strcmp(sc->name_buf, "..") ||
				    !strcmp(sc->name_buf, "staged_system_apps") ||
				    (cur->depth == 0 && !strcmp(sc->name_buf, "cores"))) {
					continue;
				}

				vnode_t child = NULLVP;
				int lerr = wuji_var_lookup_child(cur->dir_vp, sc->name_buf, &child, ctx);
				if (lerr != 0) {
					printf("wuji: var copy child %s/%s lookup rc=%d\n",
					    cur->dst_path, sc->name_buf, lerr);
					continue;
				}
				int plen = snprintf(sc->child_dst, sizeof(sc->child_dst),
				    "%s/%s", cur->dst_path, sc->name_buf);
				if (plen < 0 || (size_t)plen >= sizeof(sc->child_dst)) {
					vnode_put(child);
					continue;
				}
				enum vtype vt = vnode_vtype(child);
				int cerr = 0;
				if (vt == VDIR) {
					cerr = wuji_mkdir_p(sc, sc->child_dst, 0755, ctx);
					if (cerr == 0) {
						n_dirs++;
						if (cur->depth + 1 < WUJI_VAR_MAX_DEPTH &&
						    n_dirs < WUJI_VAR_MAX_DIRS) {
							int qerr = wuji_dir_queue_push(&q_head, &q_tail,
							    child, sc->child_dst, cur->depth + 1, 1);
							if (qerr == 0) {
								/* Queue item now owns child's iocount. */
								child = NULLVP;
							} else {
								cerr = qerr;
							}
						}
					}
				} else if (vt == VREG) {
					cerr = wuji_var_copy_file(sc, child, sc->child_dst, ctx);
					if (cerr == 0) {
						n_files++;
					}
				} else if (vt == VLNK) {
					uio_t luio = uio_create(1, 0, UIO_SYSSPACE, UIO_READ);
					if (luio != NULL) {
						uio_addiov(luio, CAST_USER_ADDR_T(sc->link_target),
						    sizeof(sc->link_target) - 1);
						int rerr = VNOP_READLINK(child, luio, ctx);
						size_t tl = (sizeof(sc->link_target) - 1) -
						    (size_t)uio_resid(luio);
						uio_free(luio);
						if (!rerr && tl < sizeof(sc->link_target)) {
							sc->link_target[tl] = '\0';
							cerr = wuji_var_symlink(sc, sc->link_target,
							    sc->child_dst, ctx);
							if (cerr == 0) {
								n_links++;
							}
						} else if (rerr) {
							cerr = rerr;
						}
					} else {
						cerr = ENOMEM;
					}
				}
				if (child != NULLVP) {
					vnode_put(child);
				}
				if (cerr != 0) {
					printf("wuji: var copy %s rc=%d\n", sc->child_dst, cerr);
				}
			}
			if (eof) {
				break;
			}
		}

		wuji_dir_item_free(cur);
	}

	/* Defensive drain in case future changes break out early. */
	while (q_head != NULL) {
		wuji_dir_item_free(wuji_dir_queue_pop(&q_head, &q_tail));
	}

	printf("wuji: var copy done dirs=%u files=%u links=%u\n", n_dirs, n_files, n_links);
	return 0;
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
	struct wuji_var_scratch *sc = NULL;
	vnode_t lower = NULLVP;
	int error;

	sc = kalloc_data(sizeof(*sc), Z_WAITOK);
	if (sc == NULL) {
		return ENOMEM;
	}

	/* capture the lower readonly /private/var before covering it */
	error = vnode_lookup("/private/var", 0, &lower, ctx);
	if (error) {
		printf("wuji: lower /private/var lookup rc=%d\n", error);
		goto out;
	}
	printf("wuji: lower /private/var held\n");

	error = wuji_load_tmpfs();
	printf("wuji: tmpfs kext load rc=%d\n", error);
	if (error != 0 && error != EEXIST) {
		goto out;
	}
	error = wuji_mount_tmpfs(p, scratch, "/private/var",
	    WUJI_TMPFS_MAX_PAGES, WUJI_TMPFS_MAX_NODES);
	if (error) {
		printf("wuji: var mount failed rc=%d\n", error);
		goto out;
	}
	printf("wuji: /private/var writable\n");

	error = wuji_var_copy_tree(sc, lower, "/private/var", ctx);
	if (error) {
		printf("wuji: var copy rc=%d\n", error);
	}
	vnode_put(lower);
	lower = NULLVP;

	static const struct { const char *path; int mode; } dirs[] = {
		{ "keybags", 0755 }, { "mobile/tmp", 0755 }, { "tmp", 01777 }, { "run", 0755 },
		{ "log/com.apple.xpc.launchd", 0755 }, { "db/timezone", 0755 },
		{ "dirs_cleaner", 0755 }, { "containers/Bundle", 0755 }, { "containers/Data/System", 0755 },
		{ "containers/Shared/SystemGroup", 0755 }, { "containers/Temp", 0755 },
		{ "mobile/Library/Preferences", 0755 }, { "root/Library/Preferences", 0755 },
	};
	for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		snprintf(sc->path_buf, sizeof(sc->path_buf), "/private/var/%s", dirs[i].path);
		int rc = wuji_mkdir_p(sc, sc->path_buf, dirs[i].mode, ctx);
		if (rc != 0) {
			printf("wuji: var mkdir_p %s rc=%d\n", sc->path_buf, rc);
		}
	}

	for (unsigned i = 0; i < sizeof(wuji_seed_files) / sizeof(wuji_seed_files[0]); i++) {
		snprintf(sc->path_buf, sizeof(sc->path_buf), "/private/var/%s", wuji_seed_files[i].path);
		error = wuji_var_write_file(sc, sc->path_buf, wuji_seed_files[i].bytes,
		    wuji_seed_files[i].length, (int)wuji_seed_files[i].mode, ctx);
		if (error) {
			printf("wuji: var seed write %s rc=%d\n", sc->path_buf, error);
			goto out;
		}
	}
	printf("wuji: /private/var seed done (watchdogd+lite disabled, no cores)\n");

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
						VATTR_INIT(&sc->va);
						VATTR_SET(&sc->va, va_mode, 01777);
						(void)vnode_setattr(new_tmp, &sc->va, ctx);
						vnode_put(new_tmp);
					}
					printf("wuji: /private/tmp writable\n");
				}
			}
		}
	}
	error = 0;

out:
	if (lower != NULLVP) {
		vnode_put(lower);
	}
	if (sc != NULL) {
		kfree_data(sc, sizeof(*sc));
	}
	return error;
}
