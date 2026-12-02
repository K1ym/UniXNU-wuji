/*
 * WUJI writable /private/var (and /private/tmp) bootstrap + lightweight UI proc tracer.
 *
 * Sequence (inside load_init_program, before the executable loads):
 *   1. hold the lower readonly APFS /private/var root vnode
 *   2. load com.apple.filesystems.tmpfs (prelinked original kext)
 *   3. mount writable 512 MiB tmpfs over /private/var (user-memory mount ABI)
 *   4. copy the lower skeleton across via a non-recursive heap-allocated BFS
 *      worklist using the exact kernel struct dirent ABI, preserving va_uid,
 *      va_gid, and va_mode on every copied directory, file, and symlink
 *   5. recursively create required parent+leaf dirs with explicit POSIX ownership
 *      (mobile subtree 501:501, containers, sticky tmp dirs 01777, no cores) and
 *      write all seed plists (mobile plists owned by 501:501)
 *   6. mount a 64 MiB writable tmpfs (mode 01777) over /private/tmp if read-only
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
#include <sys/proc_internal.h>
#include <sys/kauth.h>
#include <sys/vnode.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/bsdtask_info.h>
#include <kern/locks.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#include <libkern/libkern.h>
#include <mach/vm_param.h>
#include <mach/arm/thread_status.h>
#include <arm/thread.h>
#include <vm/vm_map.h>
#include <vm/vm_shared_region.h>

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

#define WUJI_TMPFS_MAX_PAGES     524288ULL /* 2048 MiB (at 4K/page) for /private/var */
#define WUJI_TMPFS_MAX_NODES     131072ULL
#define WUJI_TMP_TMPFS_MAX_PAGES 65536ULL  /* 256 MiB (at 4K/page) for /private/tmp */
#define WUJI_TMP_TMPFS_MAX_NODES 16384ULL
#define WUJI_READDIR_BUF         4096
#define WUJI_COPY_BUF            8192
#define WUJI_VAR_MAX_DEPTH       16
#define WUJI_VAR_MAX_DIRS        16384
#define WUJI_MOBILE_UID          501U
#define WUJI_MOBILE_GID          501U
#define WUJI_INSTALLD_UID        33U
#define WUJI_INSTALLD_GID        33U
#define WUJI_NETWORKD_UID        24U
#define WUJI_NETWORKD_GID        24U
#define WUJI_SECURITYD_UID       64U
#define WUJI_SECURITYD_GID       64U
#define WUJI_USBMUXD_UID         213U
#define WUJI_USBMUXD_GID         213U
#define WUJI_ANALYTICSD_UID      263U
#define WUJI_ANALYTICSD_GID      263U
#define WUJI_TIMED_UID           266U
#define WUJI_TIMED_GID           266U
#define WUJI_TRUSTD_UID          282U
#define WUJI_TRUSTD_GID          282U
#define WUJI_ELIGIBILITYD_UID    297U
#define WUJI_ELIGIBILITYD_GID    297U
#define WUJI_SYSTEMUSERS_GID     299U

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

/* --- Lightweight UI lifecycle tracer (called from kern_exec / proc_prepareexit) --- */
extern char native_lookup_log[160][112];
extern volatile unsigned native_lookup_count;

static int
wuji_is_ui_proc(const char *name)
{
	if (name == NULL || name[0] == '\0') {
		return 0;
	}
	return !strcmp(name, "SpringBoard") ||
	       !strcmp(name, "backboardd") ||
	       !strcmp(name, "runningboardd") ||
	       !strcmp(name, "lsd") ||
	       !strcmp(name, "keybagd") ||
	       !strcmp(name, "containermanagerd") ||
	       !strcmp(name, "containermanagerd_system") ||
	       !strcmp(name, "installd") ||
	       !strcmp(name, "usermanagerd") ||
	       !strcmp(name, "PosterBoard");
}

static void
wuji_dump_lsd_lookups(const char *proc_name)
{
	unsigned total = native_lookup_count;
	unsigned printed = 0;

	if (total > 160) {
		total = 160;
	}
	for (unsigned i = 0; i < total && printed < 12; i++) {
		if (native_lookup_log[i][0] == 'L') {
			printf("wuji: lookup[%u]: %s\n", printed, native_lookup_log[i]);
			printed++;
		}
	}
	if (printed == 0) {
		printf("wuji: lookup (%s): none (total=%u)\n", proc_name, total);
	}
}

static volatile int wuji_post_early_boot = 0;

void wuji_trace_ui_exec(proc_t p);
void
wuji_trace_ui_exec(proc_t p)
{
	static int remindd_exec_count = 0;
	const char *name;
	kauth_cred_t cred;
	uid_t uid = (uid_t)-1;

	if (p == NULL) {
		return;
	}
	name = p->p_name[0] ? p->p_name : p->p_comm;
	if (!wuji_post_early_boot && name != NULL &&
	    (!strcmp(name, "backboardd") || !strcmp(name, "SpringBoard") ||
	     !strcmp(name, "runningboardd"))) {
		wuji_post_early_boot = 1;
	}
	if (!wuji_is_ui_proc(name)) {
		if (name != NULL && !strcmp(name, "remindd")) {
			if (remindd_exec_count >= 2) {
				return;
			}
			remindd_exec_count++;
		} else {
			return;
		}
	}
	cred = kauth_cred_proc_ref(p);
	if (cred != NOCRED) {
		uid = kauth_cred_getuid(cred);
		kauth_cred_unref(&cred);
	}
	printf("wuji: ui-exec pid=%d uid=%u %s\n", proc_getpid(p), (unsigned)uid, name);
}

/* --- lsd failing-syscall ring buffer + first SIGABRT user backtrace --- */
struct wuji_lsd_sc_entry {
	uint16_t code;
	uint16_t err;
};

static struct wuji_lsd_sc_entry wuji_lsd_sc_ring[16];
static uint32_t wuji_lsd_sc_head = 0;
static uint32_t wuji_lsd_sc_count = 0;
static int wuji_lsd_sc_pid = 0;
static volatile int wuji_lsd_abrt_dumped = 0;

static struct wuji_lsd_sc_entry wuji_cm_sc_ring[16];
static uint32_t wuji_cm_sc_head = 0;
static uint32_t wuji_cm_sc_count = 0;
static uint32_t wuji_cm_enoent_cnt = 0;
static volatile int wuji_cm_sc_dumped = 0;

static struct wuji_lsd_sc_entry wuji_cms_sc_ring[16];
static uint32_t wuji_cms_sc_head = 0;
static uint32_t wuji_cms_sc_count = 0;
static uint32_t wuji_cms_enoent_cnt = 0;

static struct wuji_lsd_sc_entry wuji_sb_sc_ring[16];
static uint32_t wuji_sb_sc_head = 0;
static uint32_t wuji_sb_sc_count = 0;
static uint32_t wuji_sb_enoent_cnt = 0;

static struct wuji_lsd_sc_entry wuji_bb_sc_ring[16];
static uint32_t wuji_bb_sc_head = 0;
static uint32_t wuji_bb_sc_count = 0;
static uint32_t wuji_bb_enoent_cnt = 0;

static struct wuji_lsd_sc_entry wuji_act_sc_ring[16];
static uint32_t wuji_act_sc_head = 0;
static uint32_t wuji_act_sc_count = 0;
static uint32_t wuji_act_enoent_cnt = 0;

static struct wuji_lsd_sc_entry wuji_sec_sc_ring[16];
static uint32_t wuji_sec_sc_head = 0;
static uint32_t wuji_sec_sc_count = 0;
static uint32_t wuji_sec_enoent_cnt = 0;

volatile uint32_t wuji_var_copy_dirs = 0;
volatile uint32_t wuji_var_copy_files = 0;
volatile uint32_t wuji_var_copy_links = 0;

void wuji_trace_lsd_syscall_err(proc_t p, unsigned short code, int error);
void
wuji_trace_lsd_syscall_err(proc_t p, unsigned short code, int error)
{
	int pid;

	if (p == NULL || error == 0) {
		return;
	}
	if (!wuji_lsd_abrt_dumped &&
	    p->p_name[0] == 'l' && p->p_name[1] == 's' &&
	    p->p_name[2] == 'd' && p->p_name[3] == '\0') {
		pid = proc_getpid(p);
		if (pid != wuji_lsd_sc_pid) {
			wuji_lsd_sc_pid = pid;
			wuji_lsd_sc_head = 0;
			wuji_lsd_sc_count = 0;
		}
		if (wuji_lsd_sc_count > 0) {
			uint32_t prev = (wuji_lsd_sc_head + 15U) & 15U;
			if (wuji_lsd_sc_ring[prev].code == (uint16_t)code &&
			    wuji_lsd_sc_ring[prev].err == (uint16_t)error) {
				return;
			}
		}
		wuji_lsd_sc_ring[wuji_lsd_sc_head & 15U].code = (uint16_t)code;
		wuji_lsd_sc_ring[wuji_lsd_sc_head & 15U].err = (uint16_t)error;
		wuji_lsd_sc_head = (wuji_lsd_sc_head + 1U) & 15U;
		if (wuji_lsd_sc_count < 16U) {
			wuji_lsd_sc_count++;
		}
		return;
	}
	if (!wuji_cm_sc_dumped &&
	    p->p_name[0] == 'c' && p->p_name[1] == 'o' &&
	    !strcmp(p->p_name, "containermanagerd")) {
		if (error == ENOENT) {
			wuji_cm_enoent_cnt++;
			return;
		}
		if (wuji_cm_sc_count > 0) {
			uint32_t prev = (wuji_cm_sc_head + 15U) & 15U;
			if (wuji_cm_sc_ring[prev].code == (uint16_t)code &&
			    wuji_cm_sc_ring[prev].err == (uint16_t)error) {
				return;
			}
		}
		wuji_cm_sc_ring[wuji_cm_sc_head & 15U].code = (uint16_t)code;
		wuji_cm_sc_ring[wuji_cm_sc_head & 15U].err = (uint16_t)error;
		wuji_cm_sc_head = (wuji_cm_sc_head + 1U) & 15U;
		if (wuji_cm_sc_count < 16U) {
			wuji_cm_sc_count++;
		}
		return;
	}
	if (!wuji_cm_sc_dumped &&
	    p->p_name[0] == 'c' && p->p_name[1] == 'o' &&
	    !strcmp(p->p_name, "containermanagerd_system")) {
		if (error == ENOENT) {
			wuji_cms_enoent_cnt++;
			return;
		}
		if (wuji_cms_sc_count > 0) {
			uint32_t prev = (wuji_cms_sc_head + 15U) & 15U;
			if (wuji_cms_sc_ring[prev].code == (uint16_t)code &&
			    wuji_cms_sc_ring[prev].err == (uint16_t)error) {
				return;
			}
		}
		wuji_cms_sc_ring[wuji_cms_sc_head & 15U].code = (uint16_t)code;
		wuji_cms_sc_ring[wuji_cms_sc_head & 15U].err = (uint16_t)error;
		wuji_cms_sc_head = (wuji_cms_sc_head + 1U) & 15U;
		if (wuji_cms_sc_count < 16U) {
			wuji_cms_sc_count++;
		}
		return;
	}
	if (p->p_name[0] == 'S' && p->p_name[1] == 'p' &&
	    !strcmp(p->p_name, "SpringBoard")) {
		if (error == ENOENT) {
			wuji_sb_enoent_cnt++;
			return;
		}
		if (wuji_sb_sc_count > 0) {
			uint32_t prev = (wuji_sb_sc_head + 15U) & 15U;
			if (wuji_sb_sc_ring[prev].code == (uint16_t)code &&
			    wuji_sb_sc_ring[prev].err == (uint16_t)error) {
				return;
			}
		}
		wuji_sb_sc_ring[wuji_sb_sc_head & 15U].code = (uint16_t)code;
		wuji_sb_sc_ring[wuji_sb_sc_head & 15U].err = (uint16_t)error;
		wuji_sb_sc_head = (wuji_sb_sc_head + 1U) & 15U;
		if (wuji_sb_sc_count < 16U) {
			wuji_sb_sc_count++;
		}
		return;
	}
	if (p->p_name[0] == 'b' && p->p_name[1] == 'a' &&
	    !strcmp(p->p_name, "backboardd")) {
		if (error == ENOENT) {
			wuji_bb_enoent_cnt++;
			return;
		}
		if (wuji_bb_sc_count > 0) {
			uint32_t prev = (wuji_bb_sc_head + 15U) & 15U;
			if (wuji_bb_sc_ring[prev].code == (uint16_t)code &&
			    wuji_bb_sc_ring[prev].err == (uint16_t)error) {
				return;
			}
		}
		wuji_bb_sc_ring[wuji_bb_sc_head & 15U].code = (uint16_t)code;
		wuji_bb_sc_ring[wuji_bb_sc_head & 15U].err = (uint16_t)error;
		wuji_bb_sc_head = (wuji_bb_sc_head + 1U) & 15U;
		if (wuji_bb_sc_count < 16U) {
			wuji_bb_sc_count++;
		}
		return;
	}
	if (p->p_name[0] == 'm' && p->p_name[1] == 'o' &&
	    !strcmp(p->p_name, "mobileactivationd")) {
		if (error == ENOENT) {
			wuji_act_enoent_cnt++;
			return;
		}
		if (wuji_act_sc_count > 0) {
			uint32_t prev = (wuji_act_sc_head + 15U) & 15U;
			if (wuji_act_sc_ring[prev].code == (uint16_t)code &&
			    wuji_act_sc_ring[prev].err == (uint16_t)error) {
				return;
			}
		}
		wuji_act_sc_ring[wuji_act_sc_head & 15U].code = (uint16_t)code;
		wuji_act_sc_ring[wuji_act_sc_head & 15U].err = (uint16_t)error;
		wuji_act_sc_head = (wuji_act_sc_head + 1U) & 15U;
		if (wuji_act_sc_count < 16U) {
			wuji_act_sc_count++;
		}
		return;
	}
	if (p->p_name[0] == 's' && p->p_name[1] == 'e' &&
	    !strcmp(p->p_name, "securityd")) {
		if (error == ENOENT) {
			wuji_sec_enoent_cnt++;
			return;
		}
		if (wuji_sec_sc_count > 0) {
			uint32_t prev = (wuji_sec_sc_head + 15U) & 15U;
			if (wuji_sec_sc_ring[prev].code == (uint16_t)code &&
			    wuji_sec_sc_ring[prev].err == (uint16_t)error) {
				return;
			}
		}
		wuji_sec_sc_ring[wuji_sec_sc_head & 15U].code = (uint16_t)code;
		wuji_sec_sc_ring[wuji_sec_sc_head & 15U].err = (uint16_t)error;
		wuji_sec_sc_head = (wuji_sec_sc_head + 1U) & 15U;
		if (wuji_sec_sc_count < 16U) {
			wuji_sec_sc_count++;
		}
	}
}

static void wuji_dump_cm_enoents(void);

void wuji_dump_cm_syscalls(void);
void
wuji_dump_cm_syscalls(void)
{
	uint32_t count = wuji_cm_sc_count;
	uint32_t start = (count < 16U) ? 0U : wuji_cm_sc_head;

	printf("wuji: cm-syscalls:");
	if (count == 0) {
		printf(" (none)");
	} else {
		for (uint32_t i = 0; i < count; i++) {
			uint32_t idx = (start + i) & 15U;
			printf(" #%u:%u", (unsigned)wuji_cm_sc_ring[idx].code,
			    (unsigned)wuji_cm_sc_ring[idx].err);
		}
	}
	printf(" enoent=%u\n", (unsigned)wuji_cm_enoent_cnt);

	count = wuji_cms_sc_count;
	start = (count < 16U) ? 0U : wuji_cms_sc_head;
	printf("wuji: cms-syscalls:");
	if (count == 0) {
		printf(" (none)");
	} else {
		for (uint32_t i = 0; i < count; i++) {
			uint32_t idx = (start + i) & 15U;
			printf(" #%u:%u", (unsigned)wuji_cms_sc_ring[idx].code,
			    (unsigned)wuji_cms_sc_ring[idx].err);
		}
	}
	printf(" enoent=%u\n", (unsigned)wuji_cms_enoent_cnt);
	wuji_dump_cm_enoents();
}

static int
wuji_is_cm_proc(proc_t p)
{
	const char *name;
	if (p == NULL) {
		return 0;
	}
	name = p->p_name[0] ? p->p_name : p->p_comm;
	if (name[0] != 'c' || name[1] != 'o') {
		return 0;
	}
	return !strcmp(name, "containermanagerd") ||
	       !strcmp(name, "containermanagerd_system");
}

static char wuji_cm_enoent_seen[8][128];
static volatile uint32_t wuji_cm_fsctl_logged = 0;
static volatile uint32_t wuji_cm_enoent_logged = 0;
static volatile uint32_t wuji_cm_log_lock = 0;
static char wuji_act_enoent_seen[8][96];
static uint32_t wuji_act_enoent_head = 0;
static uint32_t wuji_act_enoent_count = 0;

void wuji_cm_log_fsctl(proc_t p, unsigned long cmd, int error, user_addr_t upath);
void
wuji_cm_log_fsctl(proc_t p, unsigned long cmd, int error, user_addr_t upath)
{
	char path_buf[160];
	size_t got = 0;
	if (__atomic_load_n(&wuji_cm_fsctl_logged, __ATOMIC_RELAXED) >= 5U || !wuji_is_cm_proc(p)) {
		return;
	}
	path_buf[0] = '\0';
	if (upath != 0 && copyinstr(upath, path_buf, sizeof(path_buf), &got) != 0) {
		strlcpy(path_buf, "(copyinstr-err)", sizeof(path_buf));
	}
	if (__atomic_fetch_add(&wuji_cm_fsctl_logged, 1U, __ATOMIC_RELAXED) < 5U) {
		printf("wuji: cm-fsctl cmd=0x%lx err=%d path=%s\n", cmd, error, path_buf);
	}
}

void wuji_cm_log_unlink(proc_t p, int error, user_addr_t upath);
void
wuji_cm_log_unlink(proc_t p, int error, user_addr_t upath)
{
	(void)p; (void)error; (void)upath;
}

void wuji_cm_log_enoent(proc_t p, user_addr_t upath);
void
wuji_cm_log_enoent(proc_t p, user_addr_t upath)
{
	size_t got = 0;
	if (p == NULL || upath == 0) {
		return;
	}
	if (p->p_name[0] == 'm' && p->p_name[1] == 'o' &&
	    !strcmp(p->p_name, "mobileactivationd")) {
		char act_tmp[96];
		if (copyinstr(upath, act_tmp, sizeof(act_tmp), &got) == 0 && act_tmp[0] != '\0') {
			if (__atomic_exchange_n(&wuji_cm_log_lock, 1U, __ATOMIC_ACQUIRE) == 0U) {
				int dup = 0;
				for (uint32_t i = 0; i < wuji_act_enoent_count && i < 8U; i++) {
					if (!strcmp(wuji_act_enoent_seen[i], act_tmp)) {
						dup = 1;
						break;
					}
				}
				if (!dup) {
					strlcpy(wuji_act_enoent_seen[wuji_act_enoent_head & 7U], act_tmp, sizeof(wuji_act_enoent_seen[0]));
					wuji_act_enoent_head = (wuji_act_enoent_head + 1U) & 7U;
					if (wuji_act_enoent_count < 8U) {
						wuji_act_enoent_count++;
					}
				}
				__atomic_store_n(&wuji_cm_log_lock, 0U, __ATOMIC_RELEASE);
			}
		}
		return;
	}
	if (__atomic_load_n(&wuji_cm_enoent_logged, __ATOMIC_RELAXED) >= 8U || !wuji_is_cm_proc(p)) {
		return;
	}
	{
		char cm_tmp[160];
		if (copyinstr(upath, cm_tmp, sizeof(cm_tmp), &got) != 0) {
			return;
		}
		if (strncmp(cm_tmp, "/private/var/", 13) != 0 &&
		    strncmp(cm_tmp, "/var/", 5) != 0) {
			return;
		}
		if (__atomic_exchange_n(&wuji_cm_log_lock, 1U, __ATOMIC_ACQUIRE) == 0U) {
			uint32_t cnt = wuji_cm_enoent_logged;
			int dup = 0;
			for (uint32_t i = 0; i < cnt && i < 8U; i++) {
				if (!strncmp(wuji_cm_enoent_seen[i], cm_tmp,
				    sizeof(wuji_cm_enoent_seen[0]) - 1)) {
					dup = 1;
					break;
				}
			}
			if (!dup && cnt < 8U) {
				strlcpy(wuji_cm_enoent_seen[cnt], cm_tmp,
				    sizeof(wuji_cm_enoent_seen[0]));
				wuji_cm_enoent_logged = cnt + 1U;
			}
			__atomic_store_n(&wuji_cm_log_lock, 0U, __ATOMIC_RELEASE);
		}
	}
}

struct wuji_mac_sc_entry {
	char tag[4];
	char policy[20];
	int call;
	int err;
};
static struct wuji_mac_sc_entry wuji_mac_sc_ring[8];
static uint32_t wuji_mac_sc_count = 0;

void wuji_record_mac_syscall_err(proc_t p, const char *policy, int call, int error);
void
wuji_record_mac_syscall_err(proc_t p, const char *policy, int call, int error)
{
	const char *name;
	const char *tag = NULL;

	if (wuji_mac_sc_count >= 8U || p == NULL || policy == NULL || error == 0) {
		return;
	}
	name = p->p_name[0] ? p->p_name : p->p_comm;
	if (name[0] == 'c' && !strcmp(name, "containermanagerd")) {
		tag = "cm";
	} else if (name[0] == 'c' && !strcmp(name, "containermanagerd_system")) {
		tag = "cms";
	} else if (name[0] == 'l' && name[1] == 's' && name[2] == 'd' && name[3] == '\0') {
		tag = "lsd";
	} else {
		return;
	}
	for (uint32_t i = 0; i < wuji_mac_sc_count; i++) {
		if (wuji_mac_sc_ring[i].call == call &&
		    wuji_mac_sc_ring[i].err == error &&
		    !strcmp(wuji_mac_sc_ring[i].tag, tag) &&
		    !strcmp(wuji_mac_sc_ring[i].policy, policy)) {
			return;
		}
	}
	strlcpy(wuji_mac_sc_ring[wuji_mac_sc_count].tag, tag, sizeof(wuji_mac_sc_ring[0].tag));
	strlcpy(wuji_mac_sc_ring[wuji_mac_sc_count].policy, policy, sizeof(wuji_mac_sc_ring[0].policy));
	wuji_mac_sc_ring[wuji_mac_sc_count].call = call;
	wuji_mac_sc_ring[wuji_mac_sc_count].err = error;
	wuji_mac_sc_count++;
}

static void
wuji_dump_cm_enoents(void)
{
	uint32_t m = wuji_mac_sc_count;
	if (m > 8U) {
		m = 8U;
	}
	printf("wuji: mac-sys:");
	if (m == 0) {
		printf(" (none)");
	} else {
		for (uint32_t i = 0; i < m; i++) {
			printf(" %s:%s#%d=%d",
			    wuji_mac_sc_ring[i].tag,
			    wuji_mac_sc_ring[i].policy,
			    wuji_mac_sc_ring[i].call,
			    wuji_mac_sc_ring[i].err);
		}
	}
	printf("\n");

	uint32_t n = wuji_cm_enoent_logged;
	if (n > 8U) {
		n = 8U;
	}
	for (uint32_t i = 0; i < n; i++) {
		printf("wuji: cm-enoent[%u]: %s\n", (unsigned)i, wuji_cm_enoent_seen[i]);
	}
}

static void
wuji_dump_lsd_abrt_diag(proc_t p)
{
	uint32_t count = wuji_lsd_sc_count;
	uint32_t start = (count < 16U) ? 0U : wuji_lsd_sc_head;

	printf("wuji: lsd-syscalls:");
	if (count == 0) {
		printf(" (none)");
	} else {
		for (uint32_t i = 0; i < count; i++) {
			uint32_t idx = (start + i) & 15U;
			printf(" #%u:%u", (unsigned)wuji_lsd_sc_ring[idx].code,
			    (unsigned)wuji_lsd_sc_ring[idx].err);
		}
	}
	printf("\n");
	wuji_dump_cm_syscalls();

	if (p != current_proc()) {
		printf("wuji: lsd-bt: non-current proc\n");
		return;
	}

	{
		struct arm_saved_state *regs = find_user_regs(current_thread());
		uint64_t sr_base = 0;
		vm_shared_region_t sr = vm_shared_region_get(current_task());
		if (sr != NULL) {
			mach_vm_offset_t start_addr = 0;
			if (vm_shared_region_start_address(sr, &start_addr, current_task()) == KERN_SUCCESS) {
				sr_base = (uint64_t)start_addr;
			}
			vm_shared_region_deallocate(sr);
		}
		if (regs == NULL || !is_saved_state64(regs)) {
			printf("wuji: lsd-bt: no arm64 regs sr=0x%llx\n", (unsigned long long)sr_base);
			return;
		}
		uint64_t pc = (uint64_t)get_saved_state_pc(regs);
		uint64_t lr = (uint64_t)get_saved_state_lr(regs);
		uint64_t fp = (uint64_t)get_saved_state_fp(regs);
		uint64_t x0 = (uint64_t)get_saved_state_reg(regs, 0);
		uint64_t frames[6] = { 0, 0, 0, 0, 0, 0 };
		uint64_t cur_fp = fp;
		for (int fi = 0; fi < 6; fi++) {
			uint64_t pair[2] = { 0, 0 };
			if (cur_fp == 0 || (cur_fp & 7ULL) != 0 ||
			    cur_fp < 0x10000ULL || cur_fp >= 0x0000800000000000ULL) {
				break;
			}
			if (copyin((user_addr_t)cur_fp, pair, sizeof(pair)) != 0) {
				break;
			}
			frames[fi] = pair[1];
			if (pair[0] <= cur_fp) {
				break;
			}
			cur_fp = pair[0];
		}
		printf("wuji: lsd-bt: pc=0x%llx lr=0x%llx fp=0x%llx x0=0x%llx sr=0x%llx\n",
		    (unsigned long long)pc, (unsigned long long)lr,
		    (unsigned long long)fp, (unsigned long long)x0,
		    (unsigned long long)sr_base);
		printf("wuji: lsd-bt2: f0=0x%llx f1=0x%llx f2=0x%llx f3=0x%llx f4=0x%llx f5=0x%llx\n",
		    (unsigned long long)frames[0], (unsigned long long)frames[1],
		    (unsigned long long)frames[2], (unsigned long long)frames[3],
		    (unsigned long long)frames[4], (unsigned long long)frames[5]);

		/*
		 * Read container_query_t (x19 at [fp_abort - 8]) -> last_error at
		 * OFF_LAST_ERR = 0x0 (verified from container_query_get_last_error:
		 * ldr x0, [x0]; ret) -> container_error_t (+0x00 type, +0x08 cat,
		 * +0x10 path, +0x18 posix_errno), plus fallback raw x19[0..7] and
		 * _pthread_kill saved x22/x21 ([fp0 - 32]).
		 */
		{
			static char err_path[128];
			uint64_t fp0_pair[2] = { 0, 0 };
			uint64_t saved_x22_x21[2] = { 0, 0 };
			uint64_t saved_x20_x19[2] = { 0, 0 };
			uint64_t x19_q[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
			uint64_t err_q[4] = { 0, 0, 0, 0 };
			uint64_t fp_abort = 0;

			if (fp >= 0x10020ULL && fp < 0x0000800000000000ULL && (fp & 7ULL) == 0) {
				(void)copyin((user_addr_t)fp, fp0_pair, sizeof(fp0_pair));
				(void)copyin((user_addr_t)(fp - 32ULL), saved_x22_x21, sizeof(saved_x22_x21));
				fp_abort = fp0_pair[0];
			}
			if (fp_abort >= 0x10020ULL && fp_abort < 0x0000800000000000ULL &&
			    (fp_abort & 7ULL) == 0 &&
			    copyin((user_addr_t)(fp_abort - 16ULL), saved_x20_x19, sizeof(saved_x20_x19)) == 0) {
				uint64_t x19_ptr = saved_x20_x19[1];
				uint64_t err_ptr = 0;
				uint64_t etype = 0, ecat = 0, epath_ptr = 0;
				int32_t eposix = 0;
				int x19_ok = 0;
				strlcpy(err_path, "(null)", sizeof(err_path));

				if (x19_ptr >= 0x10000ULL && x19_ptr < 0x0000800000000000ULL &&
				    copyin((user_addr_t)x19_ptr, x19_q, sizeof(x19_q)) == 0) {
					x19_ok = 1;
					err_ptr = x19_q[0];
					if (err_ptr >= 0x10000ULL && err_ptr < 0x0000800000000000ULL &&
					    copyin((user_addr_t)err_ptr, err_q, sizeof(err_q)) == 0) {
						etype = err_q[0];
						ecat = err_q[1];
						epath_ptr = err_q[2];
						eposix = (int32_t)(err_q[3] & 0xffffffffULL);
						if (epath_ptr >= 0x10000ULL && epath_ptr < 0x0000800000000000ULL) {
							size_t got = 0;
							if (copyinstr((user_addr_t)epath_ptr, err_path, sizeof(err_path), &got) != 0) {
								strlcpy(err_path, "(copyinstr-err)", sizeof(err_path));
							}
						}
					}
				}
				printf("wuji: lsd-mcm-err: x19=0x%llx err=0x%llx type=%llu cat=%llu errno=%d path=%s\n",
				    (unsigned long long)x19_ptr, (unsigned long long)err_ptr,
				    (unsigned long long)etype, (unsigned long long)ecat,
				    (int)eposix, err_path);
				if (!x19_ok || err_ptr == 0 || etype > 200ULL || ecat > 20ULL) {
					printf("wuji: lsd-x19: %llx %llx %llx %llx %llx %llx %llx %llx (x21=%llx x22=%llx)\n",
					    (unsigned long long)x19_q[0], (unsigned long long)x19_q[1],
					    (unsigned long long)x19_q[2], (unsigned long long)x19_q[3],
					    (unsigned long long)x19_q[4], (unsigned long long)x19_q[5],
					    (unsigned long long)x19_q[6], (unsigned long long)x19_q[7],
					    (unsigned long long)saved_x22_x21[1], (unsigned long long)saved_x22_x21[0]);
				}
			} else {
				printf("wuji: lsd-mcm-err: fp_abort=0x%llx (unreadable)\n",
				    (unsigned long long)fp_abort);
			}
		}
	}
}

struct wuji_proc_snap {
	uint32_t total;
	int sb, rb, cm, cms, kb, bb, lsd, um;
};

static int
wuji_proc_snap_cb(proc_t p, void *arg)
{
	struct wuji_proc_snap *s = (struct wuji_proc_snap *)arg;
	const char *name;
	int pid;

	if (p == NULL) {
		return PROC_RETURNED;
	}
	s->total++;
	name = p->p_name[0] ? p->p_name : p->p_comm;
	pid = proc_getpid(p);
	if (!strcmp(name, "SpringBoard")) {
		s->sb = pid;
	} else if (!strcmp(name, "runningboardd")) {
		s->rb = pid;
	} else if (!strcmp(name, "containermanagerd")) {
		s->cm = pid;
	} else if (!strcmp(name, "containermanagerd_system")) {
		s->cms = pid;
	} else if (!strcmp(name, "keybagd")) {
		s->kb = pid;
	} else if (!strcmp(name, "backboardd")) {
		s->bb = pid;
	} else if (!strcmp(name, "lsd")) {
		s->lsd = pid;
	} else if (!strcmp(name, "usermanagerd")) {
		s->um = pid;
	}
	return PROC_RETURNED;
}

extern uint32_t processor_avail_count;
extern volatile uint32_t armcpu_registered;
extern volatile uint32_t armcpu_smp_step[8];
extern volatile uint32_t armcpu_smp_fail[8];
extern volatile int32_t armcpu_smp_psci_rc[8];
extern volatile uint32_t armcpu_core_timer[8];
extern volatile uint32_t armcpu_core_sgi[8];
extern volatile uint64_t armcpu_ipi_sent;
extern volatile uint64_t armcpu_ipi_interrupts;

static void
wuji_smp_health(uint32_t *reg_out, uint32_t *tmask_out, uint32_t *imask_out)
{
	uint32_t reg = __atomic_load_n(&armcpu_registered, __ATOMIC_RELAXED) ? 1U : 0U;
	uint32_t tmask = 0, imask = 0;

	for (unsigned i = 0; i < 8U; i++) {
		if (i > 0 && __atomic_load_n(&armcpu_smp_step[i], __ATOMIC_RELAXED) >= 2U) {
			reg++;
		}
		if (__atomic_load_n(&armcpu_core_timer[i], __ATOMIC_RELAXED) != 0U) {
			tmask |= (1U << i);
		}
		if (__atomic_load_n(&armcpu_core_sgi[i], __ATOMIC_RELAXED) != 0U) {
			imask |= (1U << i);
		}
	}
	*reg_out = reg;
	*tmask_out = tmask;
	*imask_out = imask;
}

void wuji_print_proc_snapshot(void);
void
wuji_print_proc_snapshot(void)
{
	struct wuji_proc_snap s;
	uint32_t reg = 0, tmask = 0, imask = 0;

	bzero(&s, sizeof(s));
	proc_iterate(PROC_ALLPROCLIST | PROC_NOWAITTRANS, wuji_proc_snap_cb, &s, NULL, NULL);
	wuji_smp_health(&reg, &tmask, &imask);
	printf("wuji: procs total=%u sb=%d rb=%d cm=%d cms=%d kb=%d bb=%d lsd=%d um=%d\n",
	    s.total, s.sb, s.rb, s.cm, s.cms, s.kb, s.bb, s.lsd, s.um);
	printf("wuji: smp: reg=%u online=%u T=0x%02x I=0x%02x ipi=%llu/%llu\n",
	    (unsigned)reg, (unsigned)processor_avail_count,
	    (unsigned)tmask, (unsigned)imask,
	    (unsigned long long)__atomic_load_n(&armcpu_ipi_sent, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&armcpu_ipi_interrupts, __ATOMIC_RELAXED));
	if (!wuji_cm_sc_dumped && wuji_cm_sc_count > 0) {
		wuji_cm_sc_dumped = 1;
		wuji_dump_cm_syscalls();
	}
}

/* --- r18: /private/var free-space probe, 8-tick heartbeat, and any-exit monitor --- */
extern void wuji_display_get_stats(uint32_t *frames, uint32_t *vsync_arm, uint32_t *vsync_sent);
extern void wuji_input_get_stats(uint32_t *tch_frames, uint32_t *tch_active, uint32_t *btn_events);
extern void wuji_input_dump_summary(void);
extern void wuji_usb_cdc_dump_summary(void);

static uint32_t
wuji_get_var_free_mb(uint32_t *total_mb_out, uint32_t *bsize_out)
{
	vnode_t vp = NULLVP;
	vfs_context_t ctx = vfs_context_kernel();
	uint32_t free_mb = 0;

	if (vnode_lookup("/private/var", 0, &vp, ctx) == 0 && vp != NULLVP) {
		mount_t mp = vnode_mount(vp);
		if (mp != NULL) {
			(void)vfs_update_vfsstat(mp, ctx, VFS_KERNEL_EVENT);
			struct vfsstatfs *s = vfs_statfs(mp);
			if (s != NULL && s->f_bsize > 0) {
				uint64_t bsz = (uint64_t)s->f_bsize;
				free_mb = (uint32_t)((s->f_bfree * bsz) / (1024ULL * 1024ULL));
				if (total_mb_out != NULL) {
					*total_mb_out = (uint32_t)((s->f_blocks * bsz) / (1024ULL * 1024ULL));
				}
				if (bsize_out != NULL) {
					*bsize_out = s->f_bsize;
				}
			}
		}
		vnode_put(vp);
	}
	return free_mb;
}

struct wuji_hb_snap {
	int total;
	int sb, bb, rb, lsd, inst, icn, act, sec, bud;
};

static int
wuji_hb_snap_cb(proc_t p, void *arg)
{
	struct wuji_hb_snap *s = (struct wuji_hb_snap *)arg;
	const char *name;
	int pid;

	if (p == NULL) {
		return PROC_RETURNED;
	}
	s->total++;
	name = p->p_name[0] ? p->p_name : p->p_comm;
	pid = proc_getpid(p);
	if (!strcmp(name, "SpringBoard")) {
		s->sb = pid;
	} else if (!strcmp(name, "backboardd")) {
		s->bb = pid;
	} else if (!strcmp(name, "runningboardd")) {
		s->rb = pid;
	} else if (!strcmp(name, "lsd")) {
		s->lsd = pid;
	} else if (!strcmp(name, "installd")) {
		s->inst = pid;
	} else if (!strcmp(name, "iconservicesagent")) {
		s->icn = pid;
	} else if (!strcmp(name, "iconservicesd") && s->icn == 0) {
		s->icn = pid;
	} else if (!strcmp(name, "mobileactivationd")) {
		s->act = pid;
	} else if (!strcmp(name, "securityd")) {
		s->sec = pid;
	} else if (!strcmp(name, "Setup") || !strcmp(name, "PurpleBuddy")) {
		s->bud = pid;
	}
	return PROC_RETURNED;
}

static void
wuji_sample_proc_cpu(int pid, uint64_t *cpu_ms_out, int *thr_out)
{
	static struct proc_taskinfo_internal ti;
	proc_t p;

	*cpu_ms_out = 0;
	*thr_out = 0;
	if (pid <= 0) {
		return;
	}
	p = proc_find(pid);
	if (p == PROC_NULL) {
		return;
	}
	task_t t = proc_task(p);
	if (t != TASK_NULL) {
		uint64_t ns = 0;
		bzero(&ti, sizeof(ti));
		fill_taskprocinfo(t, &ti);
		absolutetime_to_nanoseconds(ti.pti_total_user + ti.pti_total_system, &ns);
		*cpu_ms_out = ns / 1000000ULL;
		*thr_out = (int)ti.pti_threadnum;
	}
	proc_rele(p);
}

static void
wuji_dump_proc_sc_ring(const char *tag, const struct wuji_lsd_sc_entry *ring,
    uint32_t head, uint32_t count, uint32_t enoent,
    uint64_t cpu_ms, int64_t delta_ms, int thr)
{
	uint32_t start = (count < 16U) ? 0U : head;

	printf("wuji: %s:", tag);
	if (count == 0) {
		printf(" (none)");
	} else {
		for (uint32_t i = 0; i < count; i++) {
			uint32_t idx = (start + i) & 15U;
			printf(" #%u:%u", (unsigned)ring[idx].code, (unsigned)ring[idx].err);
		}
	}
	printf(" enoent=%u cpu=%llums(%+lldms) thr=%d\n",
	    (unsigned)enoent, (unsigned long long)cpu_ms, (long long)delta_ms, thr);
}

static const uint32_t wuji_hb_deltas[8] = { 15, 15, 15, 15, 30, 30, 60, 60 };
static const uint32_t wuji_hb_times[8]  = { 15, 30, 45, 60, 90, 120, 180, 240 };
static thread_call_t wuji_hb_call = NULL;
static volatile uint32_t wuji_hb_armed = 0;
static uint32_t wuji_hb_idx = 0;
static uint64_t wuji_hb_prev_sb_ms = 0;
static uint64_t wuji_hb_prev_bb_ms = 0;
static int wuji_hb_prev_sb_pid = 0;
static int wuji_hb_prev_bb_pid = 0;

struct wuji_th_reg_snap {
	uint64_t pc;
	uint64_t lr;
	uint64_t fp;
	uint64_t x0;
	uint64_t x1;
	uint64_t x2;
	uint64_t x3;
	uint64_t x4;
};

extern int wuji_snapshot_task_user_regs(task_t task, struct wuji_th_reg_snap *out, int max_threads);
extern int wuji_lookup_port_peer_pid(task_t task, uint32_t port_name);
extern kern_return_t vm_map_read_user(vm_map_t map, vm_map_offset_t src_addr, void *dst_p, vm_size_t size);

static void
wuji_walk_map_frames(vm_map_t map, uint64_t start_fp, uint64_t *frames, int max_frames)
{
	uint64_t cur_fp = start_fp;

	bzero(frames, (size_t)max_frames * sizeof(uint64_t));
	for (int fi = 0; fi < max_frames; fi++) {
		uint64_t pair[2] = { 0, 0 };
		if (cur_fp < 0x100000000ULL || cur_fp >= 0x0000800000000000ULL ||
		    (cur_fp & 7ULL) != 0) {
			break;
		}
		if (vm_map_read_user(map, (vm_map_offset_t)cur_fp, pair, sizeof(pair)) != KERN_SUCCESS) {
			break;
		}
		frames[fi] = pair[1];
		if (pair[0] <= cur_fp) {
			break;
		}
		cur_fp = pair[0];
	}
}

__attribute__((noinline)) static void
wuji_dump_sb_blackbox(int pid)
{
	static struct wuji_th_reg_snap snaps[1];
	static uint64_t frames[16];
	static char peer_name[32];
	proc_t p;
	task_t task;
	vm_map_t map;
	uint64_t sr_base = 0;
	int n;

	if (pid <= 0) {
		return;
	}
	p = proc_find(pid);
	if (p == PROC_NULL) {
		return;
	}
	task = proc_task(p);
	if (task == TASK_NULL) {
		proc_rele(p);
		return;
	}
	n = wuji_snapshot_task_user_regs(task, snaps, 1);
	{
		vm_shared_region_t sr = vm_shared_region_get(task);
		if (sr != NULL) {
			mach_vm_offset_t start_addr = 0;
			if (vm_shared_region_start_address(sr, &start_addr, task) == KERN_SUCCESS) {
				sr_base = (uint64_t)start_addr;
			}
			vm_shared_region_deallocate(sr);
		}
	}
	map = get_task_map_reference(task);
	if (n <= 0 || map == VM_MAP_NULL) {
		if (map != VM_MAP_NULL) {
			vm_map_deallocate(map);
		}
		proc_rele(p);
		printf("wuji: sb-th[0]: sr=0x%llx (unavailable n=%d)\n", (unsigned long long)sr_base, n);
		return;
	}

	/* 1. 16-frame full stack of sb-th[0] (3 lines) */
	wuji_walk_map_frames(map, snaps[0].fp, frames, 16);
	printf("wuji: sb-th[0]: sr=0x%llx pc=0x%llx lr=0x%llx f0=0x%llx f1=0x%llx f2=0x%llx f3=0x%llx f4=0x%llx f5=0x%llx\n",
	    (unsigned long long)sr_base,
	    (unsigned long long)snaps[0].pc, (unsigned long long)snaps[0].lr,
	    (unsigned long long)frames[0], (unsigned long long)frames[1],
	    (unsigned long long)frames[2], (unsigned long long)frames[3],
	    (unsigned long long)frames[4], (unsigned long long)frames[5]);
	printf("wuji: sb-th0-mid: f6=0x%llx f7=0x%llx f8=0x%llx f9=0x%llx f10=0x%llx\n",
	    (unsigned long long)frames[6], (unsigned long long)frames[7],
	    (unsigned long long)frames[8], (unsigned long long)frames[9],
	    (unsigned long long)frames[10]);
	printf("wuji: sb-th0-hi: f11=0x%llx f12=0x%llx f13=0x%llx f14=0x%llx f15=0x%llx\n",
	    (unsigned long long)frames[11], (unsigned long long)frames[12],
	    (unsigned long long)frames[13], (unsigned long long)frames[14],
	    (unsigned long long)frames[15]);

	/* 2. Decode mach_msg header at x0 (+ mach_msg2_trap reg fallback x2/x3/x4) and peer daemon */
	{
		uint32_t hdr[6] = { 0, 0, 0, 0, 0, 0 };
		uint64_t x0 = snaps[0].x0;
		uint32_t bits, sz, rem, loc;
		int32_t msgh_id;
		int peer_pid = -1;

		if (x0 >= 0x100000000ULL && x0 < 0x0000800000000000ULL && (x0 & 3ULL) == 0) {
			(void)vm_map_read_user(map, (vm_map_offset_t)x0, hdr, sizeof(hdr));
		}
		bits = hdr[0] ? hdr[0] : (uint32_t)(snaps[0].x2 & 0xffffffffULL);
		sz   = hdr[1] ? hdr[1] : (uint32_t)(snaps[0].x2 >> 32);
		rem  = hdr[2] ? hdr[2] : (uint32_t)(snaps[0].x3 & 0xffffffffULL);
		loc  = hdr[3] ? hdr[3] : (uint32_t)(snaps[0].x3 >> 32);
		msgh_id = hdr[5] ? (int32_t)hdr[5] : (int32_t)(snaps[0].x4 >> 32);

		strlcpy(peer_name, "(unknown)", sizeof(peer_name));
		if (rem != 0) {
			peer_pid = wuji_lookup_port_peer_pid(task, rem);
			if (peer_pid > 0) {
				proc_t pp = proc_find(peer_pid);
				if (pp != PROC_NULL) {
					const char *pn = pp->p_name[0] ? pp->p_name : pp->p_comm;
					if (pn != NULL && pn[0] != '\0') {
						strlcpy(peer_name, pn, sizeof(peer_name));
					}
					proc_rele(pp);
				}
			}
		}
		printf("wuji: sb-wait: x0=0x%llx opt=0x%llx bits=0x%x sz=%u rem=0x%x loc=0x%x id=%d peer=%s(%d)\n",
		    (unsigned long long)x0, (unsigned long long)snaps[0].x1,
		    (unsigned)bits, (unsigned)sz, (unsigned)rem, (unsigned)loc,
		    (int)msgh_id, peer_name, peer_pid);
	}

	vm_map_deallocate(map);
	proc_rele(p);
}

__attribute__((noinline)) static void
wuji_dump_bb_blackbox(int pid)
{
	static struct wuji_th_reg_snap snaps[16];
	static uint64_t frames[12];
	proc_t p;
	task_t task;
	vm_map_t map;
	uint64_t sr_base = 0;
	uint64_t bb0_f2 = 0, bb0_f3 = 0;
	int n, printed = 0;

	if (pid <= 0) {
		return;
	}
	p = proc_find(pid);
	if (p == PROC_NULL) {
		return;
	}
	task = proc_task(p);
	if (task == TASK_NULL) {
		proc_rele(p);
		return;
	}
	n = wuji_snapshot_task_user_regs(task, snaps, 16);
	{
		vm_shared_region_t sr = vm_shared_region_get(task);
		if (sr != NULL) {
			mach_vm_offset_t start_addr = 0;
			if (vm_shared_region_start_address(sr, &start_addr, task) == KERN_SUCCESS) {
				sr_base = (uint64_t)start_addr;
			}
			vm_shared_region_deallocate(sr);
		}
	}
	map = get_task_map_reference(task);
	proc_rele(p);
	if (n <= 0 || map == VM_MAP_NULL) {
		if (map != VM_MAP_NULL) {
			vm_map_deallocate(map);
		}
		return;
	}

	/* Capture thread 0 (main CFRunLoop baseline) */
	wuji_walk_map_frames(map, snaps[0].fp, frames, 12);
	bb0_f2 = frames[2];
	bb0_f3 = frames[3];

	/* Scan threads 1..n-1 for non-RunLoop / non-idle-workq blocked threads (max 2) */
	for (int i = 1; i < n && printed < 2; i++) {
		if (snaps[i].pc == 0) {
			continue;
		}
		wuji_walk_map_frames(map, snaps[i].fp, frames, 12);
		/* Skip idle workq threads (shallow <= 2 frames) */
		if (frames[0] == 0 || frames[1] == 0 || frames[2] == 0) {
			continue;
		}
		/* Skip CFRunLoop threads matching bb-th[0] mach_msg + CFRunLoop frames */
		if (snaps[i].pc == snaps[0].pc &&
		    ((bb0_f2 != 0 && frames[2] == bb0_f2) ||
		     (bb0_f3 != 0 && frames[3] == bb0_f3))) {
			continue;
		}
		printf("wuji: bb-th[%d]: sr=0x%llx pc=0x%llx lr=0x%llx f0=0x%llx f1=0x%llx f2=0x%llx f3=0x%llx f4=0x%llx f5=0x%llx\n",
		    i, (unsigned long long)sr_base,
		    (unsigned long long)snaps[i].pc, (unsigned long long)snaps[i].lr,
		    (unsigned long long)frames[0], (unsigned long long)frames[1],
		    (unsigned long long)frames[2], (unsigned long long)frames[3],
		    (unsigned long long)frames[4], (unsigned long long)frames[5]);
		printf("wuji: bb-th[%d]-hi: f6=0x%llx f7=0x%llx f8=0x%llx f9=0x%llx f10=0x%llx f11=0x%llx\n",
		    i, (unsigned long long)frames[6], (unsigned long long)frames[7],
		    (unsigned long long)frames[8], (unsigned long long)frames[9],
		    (unsigned long long)frames[10], (unsigned long long)frames[11]);
		printed++;
	}

	if (printed == 0) {
		wuji_walk_map_frames(map, snaps[0].fp, frames, 4);
		printf("wuji: bb-th[0]: sr=0x%llx pc=0x%llx lr=0x%llx f0=0x%llx f1=0x%llx f2=0x%llx f3=0x%llx (all %d idle/rl)\n",
		    (unsigned long long)sr_base,
		    (unsigned long long)snaps[0].pc, (unsigned long long)snaps[0].lr,
		    (unsigned long long)frames[0], (unsigned long long)frames[1],
		    (unsigned long long)frames[2], (unsigned long long)frames[3], n);
	}
	vm_map_deallocate(map);
}

__attribute__((noinline)) static void
wuji_dump_cur_proc_bt(proc_t p, const char *name)
{
	if (p != current_proc()) {
		printf("wuji: crash-bt(%s): non-current proc\n", name);
		return;
	}
	struct arm_saved_state *regs = find_user_regs(current_thread());
	uint64_t sr_base = 0;
	vm_shared_region_t sr = vm_shared_region_get(current_task());
	if (sr != NULL) {
		mach_vm_offset_t start_addr = 0;
		if (vm_shared_region_start_address(sr, &start_addr, current_task()) == KERN_SUCCESS) {
			sr_base = (uint64_t)start_addr;
		}
		vm_shared_region_deallocate(sr);
	}
	if (regs == NULL || !is_saved_state64(regs)) {
		printf("wuji: crash-bt(%s): no arm64 regs sr=0x%llx\n", name, (unsigned long long)sr_base);
		return;
	}
	uint64_t pc = (uint64_t)get_saved_state_pc(regs);
	uint64_t lr = (uint64_t)get_saved_state_lr(regs);
	uint64_t fp = (uint64_t)get_saved_state_fp(regs);
	uint64_t frames[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
	uint64_t cur_fp = fp;
	for (int fi = 0; fi < 8; fi++) {
		uint64_t pair[2] = { 0, 0 };
		if (cur_fp < 0x100000000ULL || cur_fp >= 0x0000800000000000ULL ||
		    (cur_fp & 7ULL) != 0) {
			break;
		}
		if (copyin((user_addr_t)cur_fp, pair, sizeof(pair)) != 0) {
			break;
		}
		frames[fi] = pair[1];
		if (pair[0] <= cur_fp) {
			break;
		}
		cur_fp = pair[0];
	}
	printf("wuji: crash-bt(%s): pc=0x%llx lr=0x%llx sr=0x%llx f0=0x%llx f1=0x%llx f2=0x%llx f3=0x%llx f4=0x%llx f5=0x%llx f6=0x%llx f7=0x%llx\n",
	    name, (unsigned long long)pc, (unsigned long long)lr, (unsigned long long)sr_base,
	    (unsigned long long)frames[0], (unsigned long long)frames[1],
	    (unsigned long long)frames[2], (unsigned long long)frames[3],
		(unsigned long long)frames[4], (unsigned long long)frames[5],
	    (unsigned long long)frames[6], (unsigned long long)frames[7]);
	if (!strcmp(name, "mobileactivationd")) {
		wuji_dump_proc_sc_ring("act-syscalls", wuji_act_sc_ring,
		    wuji_act_sc_head, wuji_act_sc_count, wuji_act_enoent_cnt, 0, 0, 0);
		wuji_dump_proc_sc_ring("sec-syscalls", wuji_sec_sc_ring,
		    wuji_sec_sc_head, wuji_sec_sc_count, wuji_sec_enoent_cnt, 0, 0, 0);
		uint32_t n = wuji_act_enoent_count;
		uint32_t st = (n < 8U) ? 0U : wuji_act_enoent_head;
		for (uint32_t i = 0; i < n; i++) {
			printf("wuji: act-enoent[%u]: %s\n", (unsigned)i, wuji_act_enoent_seen[(st + i) & 7U]);
		}
	}
}

static void
wuji_hb_callback(thread_call_param_t param0 __unused, thread_call_param_t param1 __unused)
{
	struct wuji_hb_snap s;
	uint32_t idx = wuji_hb_idx;
	uint32_t frames = 0, vsync_arm = 0, vsync_sent = 0;
	uint32_t var_free_mb;
	uint64_t sb_ms = 0, bb_ms = 0;
	int sb_thr = 0, bb_thr = 0;
	int64_t sb_delta = 0, bb_delta = 0;
	uint32_t t_sec;

	if (idx >= 8U) {
		return;
	}
	t_sec = wuji_hb_times[idx];
	wuji_hb_idx = idx + 1U;

	wuji_display_get_stats(&frames, &vsync_arm, &vsync_sent);
	var_free_mb = wuji_get_var_free_mb(NULL, NULL);
	bzero(&s, sizeof(s));
	proc_iterate(PROC_ALLPROCLIST | PROC_NOWAITTRANS, wuji_hb_snap_cb, &s, NULL, NULL);

	{
		uint32_t smp_reg = 0, smp_t = 0, smp_i = 0;
		uint32_t tch_f = 0, tch_a = 0, btn_e = 0;
		wuji_smp_health(&smp_reg, &smp_t, &smp_i);
		wuji_input_get_stats(&tch_f, &tch_a, &btn_e);
		printf("wuji: hb t=%us cpus=%u/%u T=%02x I=%02x frames=%u vsync=%u/%u var_free=%uM procs=%d sb=%d bb=%d rb=%d lsd=%d inst=%d icn=%d act=%d sec=%d bud=%d tch=%u/%u btn=%u\n",
		    (unsigned)t_sec, (unsigned)processor_avail_count, (unsigned)smp_reg,
		    (unsigned)smp_t, (unsigned)smp_i,
		    (unsigned)frames, (unsigned)vsync_arm, (unsigned)vsync_sent,
		    (unsigned)var_free_mb, s.total, s.sb, s.bb, s.rb, s.lsd, s.inst, s.icn, s.act, s.sec, s.bud,
		    (unsigned)tch_f, (unsigned)tch_a, (unsigned)btn_e);
		if (t_sec == 15U) {
			wuji_input_dump_summary();
			wuji_usb_cdc_dump_summary();
		}
		if (t_sec == 15U && (processor_avail_count < 8U || smp_t != 0xffU || smp_i != 0xffU)) {
		printf("wuji: smp-diag: step=%u,%u,%u,%u,%u,%u,%u,%u fail=%u,%u,%u,%u,%u,%u,%u,%u rc=%d,%d,%d,%d,%d,%d,%d,%d\n",
		    armcpu_smp_step[0], armcpu_smp_step[1], armcpu_smp_step[2], armcpu_smp_step[3],
		    armcpu_smp_step[4], armcpu_smp_step[5], armcpu_smp_step[6], armcpu_smp_step[7],
		    armcpu_smp_fail[0], armcpu_smp_fail[1], armcpu_smp_fail[2], armcpu_smp_fail[3],
		    armcpu_smp_fail[4], armcpu_smp_fail[5], armcpu_smp_fail[6], armcpu_smp_fail[7],
		    armcpu_smp_psci_rc[0], armcpu_smp_psci_rc[1], armcpu_smp_psci_rc[2], armcpu_smp_psci_rc[3],
		    armcpu_smp_psci_rc[4], armcpu_smp_psci_rc[5], armcpu_smp_psci_rc[6], armcpu_smp_psci_rc[7]);
	}
	}

	wuji_sample_proc_cpu(s.sb, &sb_ms, &sb_thr);
	wuji_sample_proc_cpu(s.bb, &bb_ms, &bb_thr);
	if (s.sb > 0 && s.sb == wuji_hb_prev_sb_pid) {
		sb_delta = (int64_t)sb_ms - (int64_t)wuji_hb_prev_sb_ms;
	} else {
		sb_delta = (int64_t)sb_ms;
	}
	if (s.bb > 0 && s.bb == wuji_hb_prev_bb_pid) {
		bb_delta = (int64_t)bb_ms - (int64_t)wuji_hb_prev_bb_ms;
	} else {
		bb_delta = (int64_t)bb_ms;
	}
	wuji_hb_prev_sb_pid = s.sb;
	wuji_hb_prev_sb_ms = sb_ms;
	wuji_hb_prev_bb_pid = s.bb;
	wuji_hb_prev_bb_ms = bb_ms;

	if ((t_sec == 30U || t_sec == 90U) && frames <= 5U) {
		wuji_dump_proc_sc_ring("sb-syscalls", wuji_sb_sc_ring,
		    wuji_sb_sc_head, wuji_sb_sc_count, wuji_sb_enoent_cnt,
		    sb_ms, sb_delta, sb_thr);
		wuji_dump_proc_sc_ring("bb-syscalls", wuji_bb_sc_ring,
		    wuji_bb_sc_head, wuji_bb_sc_count, wuji_bb_enoent_cnt,
		    bb_ms, bb_delta, bb_thr);
		if (t_sec == 30U) {
			wuji_dump_sb_blackbox(s.sb);
			wuji_dump_bb_blackbox(s.bb);
		}
	}

	if (wuji_hb_idx < 8U && wuji_hb_call != NULL) {
		uint64_t deadline = 0;
		clock_interval_to_deadline(wuji_hb_deltas[wuji_hb_idx], NSEC_PER_SEC, &deadline);
		thread_call_enter_delayed(wuji_hb_call, deadline);
	}
}

void wuji_hb_arm(void);
void
wuji_hb_arm(void)
{
	wuji_post_early_boot = 1;
	if (!OSCompareAndSwap(0U, 1U, (UInt32 *)&wuji_hb_armed)) {
		return;
	}
	wuji_hb_call = thread_call_allocate(wuji_hb_callback, NULL);
	if (wuji_hb_call != NULL) {
		uint64_t deadline = 0;
		clock_interval_to_deadline(wuji_hb_deltas[0], NSEC_PER_SEC, &deadline);
		thread_call_enter_delayed(wuji_hb_call, deadline);
	}
}

static char wuji_any_exit_seen[12][32];
static uint32_t wuji_any_exit_count = 0;
static volatile uint32_t wuji_any_exit_lock = 0;

static void
wuji_record_any_exit(proc_t p, const char *name, int rv, uint64_t code, const char *desc)
{
	int sig = WTERMSIG(rv);
	int exit_code = WIFEXITED(rv) ? WEXITSTATUS(rv) : 0;
	unsigned show_code;
	const char *dstr;
	int should_log = 0;

	if (!wuji_post_early_boot || (sig == 0 && exit_code == 0) ||
	    name == NULL || name[0] == '\0') {
		return;
	}
	while (!OSCompareAndSwap(0U, 1U, (UInt32 *)&wuji_any_exit_lock)) {
		/* short spin */
	}
	if (wuji_any_exit_count < 12U) {
		int dup = 0;
		for (uint32_t i = 0; i < wuji_any_exit_count; i++) {
			if (!strncmp(wuji_any_exit_seen[i], name, sizeof(wuji_any_exit_seen[i]) - 1U)) {
				dup = 1;
				break;
			}
		}
		if (!dup) {
			strlcpy(wuji_any_exit_seen[wuji_any_exit_count], name, sizeof(wuji_any_exit_seen[0]));
			wuji_any_exit_count++;
			should_log = 1;
		}
	}
	__atomic_store_n(&wuji_any_exit_lock, 0U, __ATOMIC_RELEASE);
	if (!should_log) {
		return;
	}
	show_code = (code != 0) ? (unsigned)code : (unsigned)exit_code;
	dstr = (desc != NULL && desc[0] != '\0') ? desc : "(none)";
	printf("wuji: any-exit pid=%d comm=%s sig=%d code=0x%x desc=%s\n",
	    proc_getpid(p), name, sig, show_code, dstr);
	if (sig != 0 && sig != 9) {
		static volatile SInt32 wuji_any_bt_count = 0;
		if (OSIncrementAtomic(&wuji_any_bt_count) < 4) {
			wuji_dump_cur_proc_bt(p, name);
		}
	}
}

void wuji_trace_ui_exit(proc_t p, int rv, uint32_t ns, uint64_t code, const char *desc);
void
wuji_trace_ui_exit(proc_t p, int rv, uint32_t ns, uint64_t code, const char *desc)
{
	static int remindd_exit_count = 0;
	static int lsd_lookup_dumped = 0;
	static int sb_lookup_dumped = 0;
	const char *name;
	const char *dstr;
	int sig;

	if (p == NULL) {
		return;
	}
	name = p->p_name[0] ? p->p_name : p->p_comm;
	if (!wuji_is_ui_proc(name)) {
		if (name != NULL && !strcmp(name, "remindd")) {
			if (remindd_exit_count >= 2) {
				return;
			}
			remindd_exit_count++;
		} else {
			wuji_record_any_exit(p, name, rv, code, desc);
			return;
		}
	}
	sig = WTERMSIG(rv);
	dstr = (desc != NULL && desc[0] != '\0') ? desc : "(none)";
	printf("wuji: ui-exit pid=%d %s sig=%d ns=%u code=0x%llx desc=%s\n",
	    proc_getpid(p), name, sig, ns, (unsigned long long)code, dstr);
	if (sig == 6 && !strcmp(name, "lsd") && !wuji_lsd_abrt_dumped) {
		wuji_lsd_abrt_dumped = 1;
		wuji_dump_lsd_abrt_diag(p);
	}
	if (rv != 0) {
		if (!strcmp(name, "lsd") && !lsd_lookup_dumped) {
			lsd_lookup_dumped = 1;
			wuji_dump_lsd_lookups(name);
		} else if (!strcmp(name, "SpringBoard") && !sb_lookup_dumped) {
			sb_lookup_dumped = 1;
			wuji_dump_lsd_lookups(name);
		}
	}
}

/* --- Non-recursive worklist helpers --- */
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

/* Apply uid, gid, and mode to an open vnode using only sc->va. */
static int
wuji_var_setattr_vp(struct wuji_var_scratch *sc, vnode_t vp,
    uid_t uid, gid_t gid, mode_t mode, vfs_context_t ctx)
{
	VATTR_INIT(&sc->va);
	VATTR_SET(&sc->va, va_uid, uid);
	VATTR_SET(&sc->va, va_gid, gid);
	VATTR_SET(&sc->va, va_mode, mode & ALLPERMS);
	return vnode_setattr(vp, &sc->va, ctx);
}

/* Apply uid, gid, and mode to a path (without following symlinks) using only sc->va. */
static int
wuji_var_apply_attr(struct wuji_var_scratch *sc, const char *path,
    uid_t uid, gid_t gid, mode_t mode, vfs_context_t ctx)
{
	vnode_t vp = NULLVP;
	int error;

	error = vnode_lookup(path, VNODE_LOOKUP_NOFOLLOW, &vp, ctx);
	if (error != 0) {
		return error;
	}
	error = wuji_var_setattr_vp(sc, vp, uid, gid, mode, ctx);
	vnode_put(vp);
	return error;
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
    uint32_t length, uid_t uid, gid_t gid, int mode, vfs_context_t ctx)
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
	if (error == 0) {
		(void)wuji_var_setattr_vp(sc, vp, uid, gid, (mode_t)mode, ctx);
	}
	(void)vnode_close(vp, FWRITE, ctx);
	return error;
}

/* Copy one regular file child -> dst_path preserving uid/gid/mode using sc->copy_buf and sc->va. */
static int
wuji_var_copy_file(struct wuji_var_scratch *sc, vnode_t src, const char *dst_path,
    uid_t uid, gid_t gid, mode_t mode, vfs_context_t ctx)
{
	vnode_t out = NULLVP;
	int error;
	off_t read_off = 0;
	off_t write_off = 0;

	if ((mode & ALLPERMS) == 0) {
		mode = 0644;
	}
	error = vnode_open(dst_path, FWRITE | O_CREAT | O_TRUNC | O_NOFOLLOW,
	    (int)(mode & ALLPERMS), 0, &out, ctx);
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
	if (error == 0) {
		(void)wuji_var_setattr_vp(sc, out, uid, gid, mode, ctx);
	}
	(void)vnode_close(out, FWRITE, ctx);
	return error;
}

/* Symlink creation using only sc->nd and sc->va. */
static int
wuji_var_symlink(struct wuji_var_scratch *sc, const char *target, const char *path,
    uid_t uid, gid_t gid, mode_t mode, vfs_context_t ctx)
{
	vnode_t dvp;
	int error;

	VATTR_INIT(&sc->va);
	VATTR_SET(&sc->va, va_mode, (mode & ALLPERMS) ? (mode & ALLPERMS) : 0777);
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
	if (error == 0 && sc->nd.ni_vp != NULLVP) {
		(void)wuji_var_setattr_vp(sc, sc->nd.ni_vp, uid, gid,
		    (mode & ALLPERMS) ? mode : 0777, ctx);
	}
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
 * tmpfs mount, preserving va_uid, va_gid, and va_mode for every entry.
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
				uid_t src_uid = 0;
				gid_t src_gid = 0;
				mode_t src_mode = (vt == VDIR) ? 0755 : (vt == VLNK ? 0777 : 0644);
				VATTR_INIT(&sc->va);
				VATTR_WANTED(&sc->va, va_uid);
				VATTR_WANTED(&sc->va, va_gid);
				VATTR_WANTED(&sc->va, va_mode);
				if (vnode_getattr(child, &sc->va, ctx) == 0) {
					if (VATTR_IS_SUPPORTED(&sc->va, va_uid)) {
						src_uid = sc->va.va_uid;
					}
					if (VATTR_IS_SUPPORTED(&sc->va, va_gid)) {
						src_gid = sc->va.va_gid;
					}
					if (VATTR_IS_SUPPORTED(&sc->va, va_mode) &&
					    (sc->va.va_mode & ALLPERMS)) {
						src_mode = sc->va.va_mode & ALLPERMS;
					}
				}
				if (cur->depth == 0 && !strcmp(sc->name_buf, "mobile")) {
					printf("wuji: lower /private/var/mobile uid=%u gid=%u mode=0%o\n",
					    (unsigned)src_uid, (unsigned)src_gid, (unsigned)src_mode);
				}

				int cerr = 0;
				if (vt == VDIR) {
					cerr = wuji_mkdir_p(sc, sc->child_dst, (int)src_mode, ctx);
					if (cerr == 0) {
						(void)wuji_var_apply_attr(sc, sc->child_dst,
						    src_uid, src_gid, src_mode, ctx);
						n_dirs++;
						if (cur->depth + 1 < WUJI_VAR_MAX_DEPTH &&
						    n_dirs < WUJI_VAR_MAX_DIRS) {
							int qerr = wuji_dir_queue_push(&q_head, &q_tail,
							    child, sc->child_dst, cur->depth + 1, 1);
							if (qerr == 0) {
								child = NULLVP;
							} else {
								cerr = qerr;
							}
						}
					}
				} else if (vt == VREG) {
					cerr = wuji_var_copy_file(sc, child, sc->child_dst,
					    src_uid, src_gid, src_mode, ctx);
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
							    sc->child_dst, src_uid, src_gid, src_mode, ctx);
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

	while (q_head != NULL) {
		wuji_dir_item_free(wuji_dir_queue_pop(&q_head, &q_tail));
	}

	wuji_var_copy_dirs = n_dirs;
	wuji_var_copy_files = n_files;
	wuji_var_copy_links = n_links;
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
		printf("wuji: var mount %llu pages rc=%d, retrying 262144\n",
		    (unsigned long long)WUJI_TMPFS_MAX_PAGES, error);
		error = wuji_mount_tmpfs(p, scratch, "/private/var",
		    262144ULL, WUJI_TMPFS_MAX_NODES);
	}
	if (error) {
		printf("wuji: var mount 262144 pages rc=%d, retrying 131072\n", error);
		error = wuji_mount_tmpfs(p, scratch, "/private/var",
		    131072ULL, 65536ULL);
	}
	if (error) {
		printf("wuji: var mount failed rc=%d\n", error);
		goto out;
	}
	{
		uint32_t total_mb = 0, bsz = 0;
		uint32_t free_mb = wuji_get_var_free_mb(&total_mb, &bsz);
		printf("wuji: var tmpfs bsize=%u total=%uM free=%uM\n",
		    (unsigned)bsz, (unsigned)total_mb, (unsigned)free_mb);
	}
	printf("wuji: /private/var writable\n");

	error = wuji_var_copy_tree(sc, lower, "/private/var", ctx);
	if (error) {
		printf("wuji: var copy rc=%d\n", error);
	}
	vnode_put(lower);
	lower = NULLVP;

	static const struct { const char *path; uid_t uid; gid_t gid; int mode; } dirs[] = {
		{ "keybags", 0, 0, 0755 },
		{ "Keychains", WUJI_SECURITYD_UID, WUJI_SYSTEMUSERS_GID, 0775 },
		{ "Keychains/Analytics", WUJI_SECURITYD_UID, WUJI_SYSTEMUSERS_GID, 0775 },
		{ "installd", WUJI_INSTALLD_UID, WUJI_INSTALLD_GID, 0755 },
		{ "mobile", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0755 },
		{ "mobile/tmp", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0777 },
		{ "mobile/Applications", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0755 },
		{ "mobile/Library", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0755 },
		{ "mobile/Library/Application Support", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0755 },
		{ "mobile/Library/Preferences", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0755 },
		{ "mobile/Library/Caches", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0755 },
		{ "mobile/Library/Caches/com.apple.containermanagerd", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0755 },
		{ "mobile/Library/MobileContainerManager", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0755 },
		{ "mobile/Library/Logs", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0775 },
		{ "mobile/Library/Logs/CrashReporter", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0775 },
		{ "mobile/Library/Logs/CrashReporter/DiagnosticLogs", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0755 },
		{ "mobile/Library/Cookies", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0700 },
		{ "mobile/Library/Keyboard", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0700 },
		{ "mobile/Library/Inboxes", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0755 },
		{ "mobile/Library/WebClips", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0700 },
		{ "mobile/Library/Safari", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0700 },
		{ "mobile/Media", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0750 },
		{ "mobile/Media/DCIM", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0750 },
		{ "mobile/Media/PhotoData", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0750 },
		{ "mobile/Media/Photos", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0750 },
		{ "mobile/Containers", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0755 },
		{ "mobile/Containers/Temp", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0755 },
		{ "mobile/Containers/Data", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0755 },
		{ "mobile/Containers/Data/Application", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0755 },
		{ "mobile/Containers/Data/InternalDaemon", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0755 },
		{ "mobile/Containers/Data/PluginKitPlugin", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0755 },
		{ "mobile/Containers/Data/VPNPlugin", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0755 },
		{ "mobile/Containers/Shared", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0755 },
		{ "mobile/Containers/Shared/AppGroup", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0755 },
		{ "root", 0, 0, 0755 },
		{ "root/Library", 0, 0, 0755 },
		{ "root/Library/Preferences", 0, 0, 0755 },
		{ "root/Library/Caches", 0, 0, 0755 },
		{ "root/Library/Caches/com.apple.containermanagerd", 0, 0, 0755 },
		{ "root/Library/MobileContainerManager", 0, 0, 0755 },
		{ "tmp", 0, 0, 01777 },
		{ "run", 0, 0, 0755 },
		{ "log", 0, 0, 0755 },
		{ "log/com.apple.xpc.launchd", 0, 0, 0755 },
		{ "logs", 0, 0, 0770 },
		{ "logs/WindowServer", 0, 0, 0755 },
		{ "db", 0, 0, 0755 },
		{ "db/timezone", 0, 0, 0755 },
		{ "db/com.apple.xpc.launchd", 0, 0, 0755 },
		{ "db/com.apple.xpc.launchd/config", 0, 0, 0755 },
		{ "db/lsd", 0, 0, 0755 },
		{ "db/Sandbox", 0, 0, 0700 },
		{ "db/lockdown", WUJI_USBMUXD_UID, WUJI_USBMUXD_GID, 0755 },
		{ "db/os_eligibility", WUJI_ELIGIBILITYD_UID, WUJI_ELIGIBILITYD_GID, 0755 },
		{ "db/eligibilityd", WUJI_ELIGIBILITYD_UID, WUJI_ELIGIBILITYD_GID, 0755 },
		{ "db/biome", 0, 0, 0751 },
		{ "db/diagnostics", 0, 0, 0751 },
		{ "db/timed", WUJI_TIMED_UID, WUJI_TIMED_GID, 0750 },
		{ "db/analyticsd", WUJI_ANALYTICSD_UID, WUJI_ANALYTICSD_GID, 0755 },
		{ "networkd", WUJI_NETWORKD_UID, WUJI_NETWORKD_GID, 0755 },
		{ "db/systemstats", 0, 0, 0755 },
		{ "dirs_cleaner", 0, 0, 0755 },
		{ "containers", 0, 0, 0755 },
		{ "containers/Bundle", WUJI_INSTALLD_UID, WUJI_INSTALLD_GID, 0755 },
		{ "containers/Bundle/Application", WUJI_INSTALLD_UID, WUJI_INSTALLD_GID, 0755 },
		{ "containers/Data", 0, 0, 0755 },
		{ "containers/Data/System", 0, 0, 0755 },
		{ "containers/Data/Application", 0, 0, 0755 },
		{ "containers/Data/InternalDaemon", 0, 0, 0755 },
		{ "containers/Shared", 0, 0, 0755 },
		{ "containers/Shared/SystemGroup", 0, 0, 0755 },
		{ "hardware", 0, 0, 0755 },
		{ "hardware/MobileActivation", 0, 0, 0755 },
		{ "hardware/dcrt", 0, 0, 0755 },
		{ "hardware/sdcrt", 0, 0, 0755 },
		{ "hardware/factory", 0, 0, 0755 },
		{ "hardware/factory/mfi", 0, 0, 0755 },
		{ "mobile/Library/mad", 0, 0, 0755 },
		{ "mobile/Library/mad/activation_records", 0, 0, 0755 },
		{ "mobile/Library/Logs/mobileactivationd", 0, 0, 0755 },
		{ "logs/mobileactivationd_restore", 0, 0, 0755 },
		{ "logs/mobileactivationd_restore/logs", 0, 0, 0755 },
		{ "logs/mobileactivationd_restore/splunk", 0, 0, 0755 },
		{ "root/Library/Lockdown", 0, 0, 0755 },
		{ "containers/Temp", 0, 0, 0755 },
		{ "containers/Temp/System", 0, 0, 0755 },
		{ "containers/Temp/Bundle", WUJI_INSTALLD_UID, WUJI_INSTALLD_GID, 0755 },
		{ "containers/Temp/Data", 0, 0, 0755 },
		{ "containers/Temp/Data/InternalDaemon", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0755 },
		{ "Managed Preferences", 0, 0, 0755 },
		{ "Managed Preferences/mobile", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0755 },
		{ "OOPJit", 0, 0, 0777 },
		{ "buddy", WUJI_MOBILE_UID, WUJI_MOBILE_GID, 0700 },
		{ "datamigrator", 0, 0, 0755 },
		{ "folders", 0, 0, 0755 },
		{ "protected", 0, 0, 0755 },
		{ "protected/trustd", WUJI_TRUSTD_UID, WUJI_TRUSTD_GID, 0755 },
		{ "vm", 0, 0, 0755 },
		{ "msgs", 0, 0, 0755 },
		{ "audit", 0, 0, 0700 },
	};
	for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		snprintf(sc->path_buf, sizeof(sc->path_buf), "/private/var/%s", dirs[i].path);
		int rc = wuji_mkdir_p(sc, sc->path_buf, dirs[i].mode, ctx);
		if (rc != 0) {
			printf("wuji: var mkdir_p %s rc=%d\n", sc->path_buf, rc);
		} else {
			int arc = wuji_var_apply_attr(sc, sc->path_buf,
			    dirs[i].uid, dirs[i].gid, (mode_t)dirs[i].mode, ctx);
			if (arc != 0) {
				printf("wuji: var setattr %s rc=%d\n", sc->path_buf, arc);
			}
		}
	}

	for (unsigned i = 0; i < sizeof(wuji_seed_files) / sizeof(wuji_seed_files[0]); i++) {
		int is_mobile = (strncmp(wuji_seed_files[i].path, "mobile/", 7) == 0);
		uid_t fuid = is_mobile ? WUJI_MOBILE_UID : 0;
		gid_t fgid = is_mobile ? WUJI_MOBILE_GID : 0;

		snprintf(sc->path_buf, sizeof(sc->path_buf), "/private/var/%s", wuji_seed_files[i].path);
		error = wuji_var_write_file(sc, sc->path_buf, wuji_seed_files[i].bytes,
		    wuji_seed_files[i].length, fuid, fgid, (int)wuji_seed_files[i].mode, ctx);
		if (error) {
			printf("wuji: var seed write %s rc=%d\n", sc->path_buf, error);
			goto out;
		}
	}

	/* Create /private/var/OOPJit/anchor (matches data.dbr) */
	{
		static const uint8_t zero = 0;
		(void)wuji_var_write_file(sc, "/private/var/OOPJit/anchor", &zero, 0, 0, 0, 0644, ctx);
	}

	/* Verify final /private/var/mobile ownership on tmpfs */
	{
		vnode_t mvp = NULLVP;
		uid_t muid = (uid_t)-1;
		gid_t mgid = (gid_t)-1;
		if (vnode_lookup("/private/var/mobile", 0, &mvp, ctx) == 0) {
			VATTR_INIT(&sc->va);
			VATTR_WANTED(&sc->va, va_uid);
			VATTR_WANTED(&sc->va, va_gid);
			if (vnode_getattr(mvp, &sc->va, ctx) == 0) {
				if (VATTR_IS_SUPPORTED(&sc->va, va_uid)) muid = sc->va.va_uid;
				if (VATTR_IS_SUPPORTED(&sc->va, va_gid)) mgid = sc->va.va_gid;
			}
			vnode_put(mvp);
		}
		printf("wuji: /private/var seed done (mobile_uid=%u mobile_gid=%u, watchdogd+lite disabled, no cores)\n",
		    (unsigned)muid, (unsigned)mgid);
	}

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
				if (trc != 0) {
					trc = wuji_mount_tmpfs(p, scratch, "/private/tmp",
					    16384ULL, 8192ULL);
				}
				if (trc == 0) {
					(void)wuji_var_apply_attr(sc, "/private/tmp", 0, 0, 01777, ctx);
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
