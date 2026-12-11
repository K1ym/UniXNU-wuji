/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) SSCPACK1 Virtual Sensor Filesystem
 * with Writable RAM Overlay (for Hexagon ADSP FastRPC apps_std reverse-RPC).
 *
 * Binary SSCPACK1 format (all little-endian):
 *   Header (16 bytes):
 *     [0..7]   magic[8]    = "SSCPACK1"
 *     [8..11]  version     = 1
 *     [12..15] entry_count = N (<= WUJI_SSCPACK_MAX_ENTRIES)
 *   Entry table (N * 16 bytes starting at offset 16):
 *     [0..3]   path_off    (byte offset from file start to NUL-terminated path)
 *     [4..7]   path_len    (bytes excluding NUL)
 *     [8..11]  data_off    (byte offset from file start to file bytes)
 *     [12..15] data_len    (bytes)
 *
 * All paths use canonical leading-slash POSIX style (e.g.
 * "/mnt/vendor/persist/sensors/registry/registry/...",
 * "/vendor/etc/sensors/sns_reg_config", "/vendor/dsp/adsp/sns_tppe.so").
 *
 * Pure freestanding C11, -mgeneral-regs-only, zero heap allocations inside this
 * module (caller supplies pack buffer and RAM overlay pool).
 */
#ifndef WUJI_SSCPACK_FS_H
#define WUJI_SSCPACK_FS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WUJI_SSCPACK_MAGIC            "SSCPACK1"
#define WUJI_SSCPACK_VERSION          1U
#define WUJI_SSCPACK_HEADER_BYTES     16U
#define WUJI_SSCPACK_ENTRY_BYTES      16U
#define WUJI_SSCPACK_MAX_ENTRIES      2048U
#define WUJI_SSCPACK_MAX_PATH         256U
#define WUJI_SSCPACK_MAX_OPEN_FILES   32U
#define WUJI_SSCPACK_MAX_OPEN_DIRS    16U
#define WUJI_SSCPACK_MAX_OVERLAY      64U
#define WUJI_SSCPACK_OVERLAY_POOL_SZ  (256U * 1024U) /* 256 KiB heap-allocated RAM overlay */

/* Default ADSP library search path (overridden by /.pagani/library_path if present in pack) */
#define WUJI_SSCPACK_DEFAULT_LIBPATH  "/vendor/dsp/adsp;/dsp/adsp"

enum wuji_sscfs_seek {
	WUJI_SSCFS_SEEK_SET = 0,
	WUJI_SSCFS_SEEK_CUR = 1,
	WUJI_SSCFS_SEEK_END = 2,
};

struct wuji_sscpack_entry {
	uint32_t path_off;
	uint32_t path_len;
	uint32_t data_off;
	uint32_t data_len;
};

struct wuji_sscfs_overlay_node {
	uint8_t  used;
	uint8_t  deleted;
	uint8_t  is_dir;
	uint32_t pool_off;
	uint32_t size;
	uint32_t cap;
	char     path[WUJI_SSCPACK_MAX_PATH];
};

struct wuji_sscfs_file_slot {
	uint8_t  used;
	uint8_t  writable;
	uint8_t  eof;
	uint8_t  is_overlay;
	int32_t  index;      /* pack entry index or overlay slot index */
	uint32_t pos;
};

struct wuji_sscfs_dir_slot {
	uint8_t  used;
	uint32_t cursor;
	uint32_t emitted_count;
	char     dir_path[WUJI_SSCPACK_MAX_PATH];
	char     emitted[128][64]; /* dedup direct child names across pack + overlay */
};

struct wuji_sscfs {
	const uint8_t *pack;
	size_t         pack_size;
	uint32_t       entry_count;
	uint8_t       *overlay_pool;
	size_t         overlay_pool_cap;
	size_t         overlay_pool_used;
	struct wuji_sscfs_overlay_node overlay[WUJI_SSCPACK_MAX_OVERLAY];
	struct wuji_sscfs_file_slot    files[WUJI_SSCPACK_MAX_OPEN_FILES];
	struct wuji_sscfs_dir_slot     dirs[WUJI_SSCPACK_MAX_OPEN_DIRS];
	uint32_t       opens_ok;
	uint32_t       opens_miss;
	uint32_t       writes_ok;
};

/* Initialize VFS over an optional SSCPACK1 buffer + caller-provided RAM overlay pool.
 * Returns 0 on success (pack==NULL is allowed for empty overlay-only mode), <0 on corrupt pack. */
int wuji_sscfs_init(struct wuji_sscfs *fs,
                    const uint8_t *pack, size_t pack_size,
                    uint8_t *overlay_pool, size_t overlay_pool_cap);

/* Path lookup helpers (canonicalizes "//", trailing "/", optional leading "/"). */
bool wuji_sscfs_exists(const struct wuji_sscfs *fs, const char *path, bool *is_dir_out, uint64_t *size_out);

/* File handle operations (handle >= 1; returns 0 on error for open, or 0 / negative error). */
int  wuji_sscfs_fopen(struct wuji_sscfs *fs, const char *path, const char *mode, uint32_t *fd_out);
int  wuji_sscfs_fopen_with_env(struct wuji_sscfs *fs, const char *env_var, const char *delim,
                               const char *name, const char *mode, uint32_t *fd_out);
int  wuji_sscfs_fclose(struct wuji_sscfs *fs, uint32_t fd);
int  wuji_sscfs_fread(struct wuji_sscfs *fs, uint32_t fd, void *dst, uint32_t max_len,
                      uint32_t *read_out, int32_t *eof_out);
int  wuji_sscfs_fwrite(struct wuji_sscfs *fs, uint32_t fd, const void *src, uint32_t len,
                       uint32_t *written_out, int32_t *eof_out);
int  wuji_sscfs_fseek(struct wuji_sscfs *fs, uint32_t fd, int32_t offset, int32_t whence);
int  wuji_sscfs_ftell(struct wuji_sscfs *fs, uint32_t fd, int32_t *pos_out);
int  wuji_sscfs_flen(struct wuji_sscfs *fs, uint32_t fd, uint64_t *len_out);
int  wuji_sscfs_fgets(struct wuji_sscfs *fs, uint32_t fd, char *dst, uint32_t max_len, int32_t *eof_out);
int  wuji_sscfs_ftrunc(struct wuji_sscfs *fs, uint32_t fd, int32_t new_len);
int  wuji_sscfs_fremove(struct wuji_sscfs *fs, const char *path);
int  wuji_sscfs_frename(struct wuji_sscfs *fs, const char *old_path, const char *new_path);

/* Directory operations */
int  wuji_sscfs_mkdir(struct wuji_sscfs *fs, const char *path);
int  wuji_sscfs_rmdir(struct wuji_sscfs *fs, const char *path);
int  wuji_sscfs_opendir(struct wuji_sscfs *fs, const char *path, uint64_t *dir_out);
int  wuji_sscfs_closedir(struct wuji_sscfs *fs, uint64_t dir_handle);
int  wuji_sscfs_readdir(struct wuji_sscfs *fs, uint64_t dir_handle,
                        int32_t *ino_out, char name_out[256], int32_t *eof_out);

/* Environment variable lookup (e.g. ADSP_LIBRARY_PATH / DSP_LIBRARY_PATH). */
int  wuji_sscfs_getenv(const struct wuji_sscfs *fs, const char *name,
                       char *val_out, uint32_t val_cap, uint32_t *req_len_out);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_SSCPACK_FS_H */
