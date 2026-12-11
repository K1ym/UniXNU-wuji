/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) SSCPACK1 Virtual Sensor Filesystem
 * with Writable RAM Overlay (-mgeneral-regs-only, zero FP/SIMD, ASan+UBSan tested).
 */
#include "wuji_sscpack_fs.h"

static uint32_t
le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static size_t
str_len(const char *s)
{
	size_t n = 0U;
	while (s && s[n] != '\0') ++n;
	return n;
}

static bool
str_eq(const char *a, const char *b)
{
	if (!a || !b) return false;
	while (*a && *b) {
		if (*a != *b) return false;
		++a;
		++b;
	}
	return *a == *b;
}

static bool
str_eq_n(const char *a, const char *b, size_t n)
{
	for (size_t i = 0U; i < n; ++i) {
		if (a[i] != b[i]) return false;
	}
	return true;
}

static void
mem_copy(void *dst, const void *src, size_t n)
{
	uint8_t *d = (uint8_t *)dst;
	const uint8_t *s = (const uint8_t *)src;
	for (size_t i = 0U; i < n; ++i) d[i] = s[i];
}

static void
mem_zero(void *dst, size_t n)
{
	uint8_t *d = (uint8_t *)dst;
	for (size_t i = 0U; i < n; ++i) d[i] = 0U;
}

/* Canonicalize path into out[WUJI_SSCPACK_MAX_PATH]: always starts with '/', collapses "//", strips trailing '/'. */
static bool
canon_path(const char *in, char out[WUJI_SSCPACK_MAX_PATH])
{
	if (!in || in[0] == '\0') return false;
	size_t o = 0U;
	out[o++] = '/';
	size_t i = 0U;
	while (in[i] == '/') ++i;
	while (in[i] != '\0') {
		if (in[i] == '/') {
			while (in[i] == '/') ++i;
			if (in[i] == '\0') break;
			if (o + 1U >= WUJI_SSCPACK_MAX_PATH) return false;
			out[o++] = '/';
			continue;
		}
		if (o + 1U >= WUJI_SSCPACK_MAX_PATH) return false;
		out[o++] = in[i++];
	}
	out[o] = '\0';
	/* Reject path traversal ".." segments */
	for (size_t k = 0U; k < o; ++k) {
		if (out[k] == '.' && out[k + 1U] == '.' &&
		    (k == 0U || out[k - 1U] == '/') &&
		    (out[k + 2U] == '\0' || out[k + 2U] == '/')) {
			return false;
		}
	}
	return true;
}

static bool
read_pack_entry(const struct wuji_sscfs *fs, uint32_t idx, struct wuji_sscpack_entry *e)
{
	if (!fs || !fs->pack || idx >= fs->entry_count) return false;
	const size_t off = WUJI_SSCPACK_HEADER_BYTES + (size_t)idx * WUJI_SSCPACK_ENTRY_BYTES;
	if (off + WUJI_SSCPACK_ENTRY_BYTES > fs->pack_size) return false;
	const uint8_t *p = fs->pack + off;
	e->path_off = le32(p + 0U);
	e->path_len = le32(p + 4U);
	e->data_off = le32(p + 8U);
	e->data_len = le32(p + 12U);
	if ((size_t)e->path_off > fs->pack_size || (size_t)e->path_len + 1U > fs->pack_size - (size_t)e->path_off) {
		return false;
	}
	if ((size_t)e->data_off > fs->pack_size || (size_t)e->data_len > fs->pack_size - (size_t)e->data_off) {
		return false;
	}
	return fs->pack[e->path_off + e->path_len] == 0U;
}

static int32_t
find_pack_entry(const struct wuji_sscfs *fs, const char *cpath)
{
	if (!fs || !fs->pack || fs->entry_count == 0U) return -1;
	const size_t clen = str_len(cpath);
	for (uint32_t i = 0U; i < fs->entry_count; ++i) {
		struct wuji_sscpack_entry e;
		if (!read_pack_entry(fs, i, &e)) continue;
		if (e.path_len == clen && str_eq_n((const char *)(fs->pack + e.path_off), cpath, clen)) {
			return (int32_t)i;
		}
	}
	return -1;
}

static int32_t
find_overlay(const struct wuji_sscfs *fs, const char *cpath)
{
	for (uint32_t i = 0U; i < WUJI_SSCPACK_MAX_OVERLAY; ++i) {
		if (fs->overlay[i].used && str_eq(fs->overlay[i].path, cpath)) {
			return (int32_t)i;
		}
	}
	return -1;
}

static bool
is_implicit_dir(const struct wuji_sscfs *fs, const char *cpath)
{
	if (str_eq(cpath, "/")) return true;
	const size_t clen = str_len(cpath);
	/* Check overlay nodes */
	for (uint32_t i = 0U; i < WUJI_SSCPACK_MAX_OVERLAY; ++i) {
		if (!fs->overlay[i].used || fs->overlay[i].deleted) continue;
		if (fs->overlay[i].is_dir && str_eq(fs->overlay[i].path, cpath)) return true;
		const size_t nlen = str_len(fs->overlay[i].path);
		if (nlen > clen && str_eq_n(fs->overlay[i].path, cpath, clen) && fs->overlay[i].path[clen] == '/') {
			return true;
		}
	}
	/* Check pack entries */
	for (uint32_t i = 0U; i < fs->entry_count; ++i) {
		struct wuji_sscpack_entry e;
		if (!read_pack_entry(fs, i, &e)) continue;
		const char *ep = (const char *)(fs->pack + e.path_off);
		if (e.path_len > clen && str_eq_n(ep, cpath, clen) && ep[clen] == '/') {
			int32_t ov = find_overlay(fs, ep);
			if (ov >= 0 && fs->overlay[ov].deleted) continue;
			return true;
		}
	}
	return false;
}

int
wuji_sscfs_init(struct wuji_sscfs *fs,
                const uint8_t *pack, size_t pack_size,
                uint8_t *overlay_pool, size_t overlay_pool_cap)
{
	if (!fs) return -1;
	mem_zero(fs, sizeof(*fs));
	fs->overlay_pool     = overlay_pool;
	fs->overlay_pool_cap = overlay_pool ? overlay_pool_cap : 0U;

	if (!pack || pack_size == 0U) {
		return 0; /* Empty overlay-only VFS */
	}
	if (pack_size < WUJI_SSCPACK_HEADER_BYTES) return -2;
	if (!str_eq_n((const char *)pack, WUJI_SSCPACK_MAGIC, 8U)) return -3;
	const uint32_t ver   = le32(pack + 8U);
	const uint32_t count = le32(pack + 12U);
	if (ver != WUJI_SSCPACK_VERSION || count > WUJI_SSCPACK_MAX_ENTRIES) return -4;
	const size_t tbl_bytes = WUJI_SSCPACK_HEADER_BYTES + (size_t)count * WUJI_SSCPACK_ENTRY_BYTES;
	if (tbl_bytes > pack_size) return -5;

	fs->pack        = pack;
	fs->pack_size   = pack_size;
	fs->entry_count = count;

	/* Validate every entry upfront so runtime reads are guaranteed bounds-safe */
	for (uint32_t i = 0U; i < count; ++i) {
		struct wuji_sscpack_entry e;
		if (!read_pack_entry(fs, i, &e) || e.path_len == 0U || e.path_len >= WUJI_SSCPACK_MAX_PATH) {
			fs->pack = NULL;
			fs->pack_size = 0U;
			fs->entry_count = 0U;
			return -6;
		}
	}
	return 0;
}

bool
wuji_sscfs_exists(const struct wuji_sscfs *fs, const char *path, bool *is_dir_out, uint64_t *size_out)
{
	if (!fs) return false;
	char cpath[WUJI_SSCPACK_MAX_PATH];
	if (!canon_path(path, cpath)) return false;

	int32_t ov = find_overlay(fs, cpath);
	if (ov >= 0) {
		if (fs->overlay[ov].deleted) return false;
		if (is_dir_out) *is_dir_out = fs->overlay[ov].is_dir != 0U;
		if (size_out)   *size_out   = fs->overlay[ov].size;
		return true;
	}
	int32_t pi = find_pack_entry(fs, cpath);
	if (pi >= 0) {
		struct wuji_sscpack_entry e;
		if (read_pack_entry(fs, (uint32_t)pi, &e)) {
			if (is_dir_out) *is_dir_out = false;
			if (size_out)   *size_out   = e.data_len;
			return true;
		}
	}
	if (is_implicit_dir(fs, cpath)) {
		if (is_dir_out) *is_dir_out = true;
		if (size_out)   *size_out   = 0ULL;
		return true;
	}
	return false;
}

static int32_t
ensure_overlay_file(struct wuji_sscfs *fs, const char *cpath, uint32_t init_cap, bool copy_pack)
{
	int32_t ov = find_overlay(fs, cpath);
	if (ov >= 0) {
		if (fs->overlay[ov].is_dir && !fs->overlay[ov].deleted) return -1;
		if (fs->overlay[ov].deleted) {
			fs->overlay[ov].deleted = 0U;
			fs->overlay[ov].is_dir  = 0U;
			fs->overlay[ov].size    = 0U;
		}
		return ov;
	}
	int32_t free_slot = -1;
	for (uint32_t i = 0U; i < WUJI_SSCPACK_MAX_OVERLAY; ++i) {
		if (!fs->overlay[i].used) {
			free_slot = (int32_t)i;
			break;
		}
	}
	if (free_slot < 0) return -1;

	const uint8_t *src_data = NULL;
	uint32_t src_len = 0U;
	if (copy_pack) {
		int32_t pi = find_pack_entry(fs, cpath);
		if (pi >= 0) {
			struct wuji_sscpack_entry e;
			if (read_pack_entry(fs, (uint32_t)pi, &e)) {
				src_data = fs->pack + e.data_off;
				src_len  = e.data_len;
			}
		}
	}
	uint32_t cap = (src_len > init_cap) ? src_len : init_cap;
	if (cap < 4096U) cap = 4096U;
	cap = (cap + 63U) & ~63U;
	if (!fs->overlay_pool || cap > fs->overlay_pool_cap - fs->overlay_pool_used) {
		return -1;
	}

	struct wuji_sscfs_overlay_node *node = &fs->overlay[free_slot];
	mem_zero(node, sizeof(*node));
	node->used     = 1U;
	node->pool_off = (uint32_t)fs->overlay_pool_used;
	node->cap      = cap;
	node->size     = src_len;
	fs->overlay_pool_used += cap;
	mem_copy(node->path, cpath, str_len(cpath) + 1U);
	if (src_data && src_len > 0U) {
		mem_copy(fs->overlay_pool + node->pool_off, src_data, src_len);
	}
	return free_slot;
}

int
wuji_sscfs_fopen(struct wuji_sscfs *fs, const char *path, const char *mode, uint32_t *fd_out)
{
	if (!fs || !path || !mode || !fd_out) return -1;
	*fd_out = 0U;

	char cpath[WUJI_SSCPACK_MAX_PATH];
	if (!canon_path(path, cpath)) {
		fs->opens_miss++;
		return -2;
	}

	bool want_write  = false;
	bool want_trunc  = false;
	bool want_append = false;
	bool want_create = false;
	for (size_t i = 0U; mode[i] != '\0'; ++i) {
		if (mode[i] == 'w') { want_write = true; want_trunc = true; want_create = true; }
		else if (mode[i] == 'a') { want_write = true; want_append = true; want_create = true; }
		else if (mode[i] == '+') { want_write = true; }
	}

	int32_t slot = -1;
	for (uint32_t i = 0U; i < WUJI_SSCPACK_MAX_OPEN_FILES; ++i) {
		if (!fs->files[i].used) {
			slot = (int32_t)i;
			break;
		}
	}
	if (slot < 0) return -3;

	struct wuji_sscfs_file_slot *f = &fs->files[slot];
	mem_zero(f, sizeof(*f));

	if (want_write) {
		int32_t ov = find_overlay(fs, cpath);
		if (ov < 0 && !want_create && find_pack_entry(fs, cpath) < 0) {
			fs->opens_miss++;
			return -4;
		}
		ov = ensure_overlay_file(fs, cpath, 4096U, !want_trunc);
		if (ov < 0) {
			fs->opens_miss++;
			return -5;
		}
		if (want_trunc) {
			fs->overlay[ov].size = 0U;
		}
		f->used       = 1U;
		f->writable   = 1U;
		f->is_overlay = 1U;
		f->index      = ov;
		f->pos        = want_append ? fs->overlay[ov].size : 0U;
		*fd_out       = (uint32_t)slot + 1U;
		fs->opens_ok++;
		return 0;
	}

	/* Read-only open: check overlay first, then SSCPACK1 archive */
	int32_t ov = find_overlay(fs, cpath);
	if (ov >= 0) {
		if (fs->overlay[ov].deleted || fs->overlay[ov].is_dir) {
			fs->opens_miss++;
			return -4;
		}
		f->used       = 1U;
		f->is_overlay = 1U;
		f->index      = ov;
		f->pos        = 0U;
		*fd_out       = (uint32_t)slot + 1U;
		fs->opens_ok++;
		return 0;
	}

	int32_t pi = find_pack_entry(fs, cpath);
	if (pi < 0) {
		fs->opens_miss++;
		return -4;
	}
	f->used       = 1U;
	f->is_overlay = 0U;
	f->index      = pi;
	f->pos        = 0U;
	*fd_out       = (uint32_t)slot + 1U;
	fs->opens_ok++;
	return 0;
}

int
wuji_sscfs_fopen_with_env(struct wuji_sscfs *fs, const char *env_var, const char *delim,
                          const char *name, const char *mode, uint32_t *fd_out)
{
	if (!fs || !name || !mode || !fd_out) return -1;
	/* Direct path first if absolute or already found */
	if (name[0] == '/') {
		return wuji_sscfs_fopen(fs, name, mode, fd_out);
	}
	char env_val[256];
	uint32_t req = 0U;
	if (env_var && env_var[0] != '\0' &&
	    wuji_sscfs_getenv(fs, env_var, env_val, sizeof(env_val), &req) == 0) {
		const char sep = (delim && delim[0] != '\0') ? delim[0] : ';';
		size_t i = 0U;
		while (env_val[i] != '\0') {
			size_t start = i;
			while (env_val[i] != '\0' && env_val[i] != sep) ++i;
			size_t dlen = i - start;
			if (dlen > 0U) {
				char candidate[WUJI_SSCPACK_MAX_PATH];
				size_t nlen = str_len(name);
				if (dlen + 1U + nlen < sizeof(candidate)) {
					mem_copy(candidate, env_val + start, dlen);
					candidate[dlen] = '/';
					mem_copy(candidate + dlen + 1U, name, nlen + 1U);
					if (wuji_sscfs_fopen(fs, candidate, mode, fd_out) == 0) {
						return 0;
					}
				}
			}
			if (env_val[i] == sep) ++i;
		}
	}
	/* Fallback common DSP/sensor search roots */
	static const char *const kRoots[] = { "/vendor/dsp/adsp", "/dsp/adsp", "/vendor/etc/sensors", "/mnt/vendor/persist/sensors" };
	for (unsigned r = 0U; r < 4U; ++r) {
		char candidate[WUJI_SSCPACK_MAX_PATH];
		size_t rlen = str_len(kRoots[r]);
		size_t nlen = str_len(name);
		if (rlen + 1U + nlen < sizeof(candidate)) {
			mem_copy(candidate, kRoots[r], rlen);
			candidate[rlen] = '/';
			mem_copy(candidate + rlen + 1U, name, nlen + 1U);
			if (wuji_sscfs_fopen(fs, candidate, mode, fd_out) == 0) {
				return 0;
			}
		}
	}
	return wuji_sscfs_fopen(fs, name, mode, fd_out);
}

static struct wuji_sscfs_file_slot *
get_file(struct wuji_sscfs *fs, uint32_t fd)
{
	if (!fs || fd == 0U || fd > WUJI_SSCPACK_MAX_OPEN_FILES) return NULL;
	struct wuji_sscfs_file_slot *f = &fs->files[fd - 1U];
	return f->used ? f : NULL;
}

static bool
file_backing(const struct wuji_sscfs *fs, const struct wuji_sscfs_file_slot *f,
             const uint8_t **data_out, uint32_t *size_out)
{
	if (f->is_overlay) {
		if (f->index < 0 || f->index >= (int32_t)WUJI_SSCPACK_MAX_OVERLAY) return false;
		const struct wuji_sscfs_overlay_node *n = &fs->overlay[f->index];
		if (!n->used || n->deleted || n->is_dir) return false;
		*data_out = fs->overlay_pool + n->pool_off;
		*size_out = n->size;
		return true;
	}
	struct wuji_sscpack_entry e;
	if (!read_pack_entry(fs, (uint32_t)f->index, &e)) return false;
	*data_out = fs->pack + e.data_off;
	*size_out = e.data_len;
	return true;
}

int
wuji_sscfs_fclose(struct wuji_sscfs *fs, uint32_t fd)
{
	struct wuji_sscfs_file_slot *f = get_file(fs, fd);
	if (!f) return -1;
	mem_zero(f, sizeof(*f));
	return 0;
}

int
wuji_sscfs_fread(struct wuji_sscfs *fs, uint32_t fd, void *dst, uint32_t max_len,
                 uint32_t *read_out, int32_t *eof_out)
{
	struct wuji_sscfs_file_slot *f = get_file(fs, fd);
	if (!f || !read_out || !eof_out) return -1;
	*read_out = 0U;
	*eof_out  = 0;

	const uint8_t *data = NULL;
	uint32_t size = 0U;
	if (!file_backing(fs, f, &data, &size)) return -2;

	if (f->pos >= size) {
		f->eof   = 1U;
		*eof_out = 1;
		return 0;
	}
	const uint32_t avail = size - f->pos;
	const uint32_t take  = (max_len < avail) ? max_len : avail;
	if (take > 0U && dst) {
		mem_copy(dst, data + f->pos, take);
	}
	f->pos += take;
	*read_out = take;
	if (f->pos >= size && take < max_len) {
		f->eof   = 1U;
		*eof_out = 1;
	}
	return 0;
}

int
wuji_sscfs_fwrite(struct wuji_sscfs *fs, uint32_t fd, const void *src, uint32_t len,
                  uint32_t *written_out, int32_t *eof_out)
{
	struct wuji_sscfs_file_slot *f = get_file(fs, fd);
	if (!f || !f->writable || !f->is_overlay || !written_out || !eof_out) return -1;
	*written_out = 0U;
	*eof_out     = 0;

	struct wuji_sscfs_overlay_node *n = &fs->overlay[f->index];
	if (!n->used || n->deleted || n->is_dir) return -2;
	if (len > 0U && !src) return -1;
	if (f->pos > n->cap) return -3;
	const uint32_t room = n->cap - f->pos;
	const uint32_t put  = (len < room) ? len : room;
	if (put > 0U) {
		mem_copy(fs->overlay_pool + n->pool_off + f->pos, src, put);
		f->pos += put;
		if (f->pos > n->size) n->size = f->pos;
		fs->writes_ok++;
	}
	*written_out = put;
	if (put < len) *eof_out = 1;
	return 0;
}

int
wuji_sscfs_fseek(struct wuji_sscfs *fs, uint32_t fd, int32_t offset, int32_t whence)
{
	struct wuji_sscfs_file_slot *f = get_file(fs, fd);
	if (!f) return -1;
	const uint8_t *data = NULL;
	uint32_t size = 0U;
	if (!file_backing(fs, f, &data, &size)) return -2;

	int64_t target = 0;
	if (whence == WUJI_SSCFS_SEEK_SET)      target = (int64_t)offset;
	else if (whence == WUJI_SSCFS_SEEK_CUR) target = (int64_t)f->pos + (int64_t)offset;
	else if (whence == WUJI_SSCFS_SEEK_END) target = (int64_t)size + (int64_t)offset;
	else return -1;

	if (target < 0) return -3;
	if ((uint64_t)target > (uint64_t)size) target = (int64_t)size;
	f->pos = (uint32_t)target;
	f->eof = 0U;
	return 0;
}

int
wuji_sscfs_ftell(struct wuji_sscfs *fs, uint32_t fd, int32_t *pos_out)
{
	struct wuji_sscfs_file_slot *f = get_file(fs, fd);
	if (!f || !pos_out) return -1;
	*pos_out = (int32_t)f->pos;
	return 0;
}

int
wuji_sscfs_flen(struct wuji_sscfs *fs, uint32_t fd, uint64_t *len_out)
{
	struct wuji_sscfs_file_slot *f = get_file(fs, fd);
	if (!f || !len_out) return -1;
	const uint8_t *data = NULL;
	uint32_t size = 0U;
	if (!file_backing(fs, f, &data, &size)) return -2;
	*len_out = (uint64_t)size;
	return 0;
}

int
wuji_sscfs_fgets(struct wuji_sscfs *fs, uint32_t fd, char *dst, uint32_t max_len, int32_t *eof_out)
{
	struct wuji_sscfs_file_slot *f = get_file(fs, fd);
	if (!f || !dst || max_len == 0U || !eof_out) return -1;
	*eof_out = 0;
	dst[0] = '\0';

	const uint8_t *data = NULL;
	uint32_t size = 0U;
	if (!file_backing(fs, f, &data, &size)) return -2;
	if (f->pos >= size) {
		f->eof   = 1U;
		*eof_out = 1;
		return 0;
	}
	uint32_t n = 0U;
	while (n + 1U < max_len && f->pos < size) {
		char ch = (char)data[f->pos++];
		dst[n++] = ch;
		if (ch == '\n') break;
	}
	dst[n] = '\0';
	if (n == 0U && f->pos >= size) {
		f->eof   = 1U;
		*eof_out = 1;
	}
	return 0;
}

int
wuji_sscfs_ftrunc(struct wuji_sscfs *fs, uint32_t fd, int32_t new_len)
{
	struct wuji_sscfs_file_slot *f = get_file(fs, fd);
	if (!f || !f->writable || !f->is_overlay || new_len < 0) return -1;
	struct wuji_sscfs_overlay_node *n = &fs->overlay[f->index];
	if (!n->used || n->deleted || (uint32_t)new_len > n->cap) return -2;
	if ((uint32_t)new_len > n->size) {
		mem_zero(fs->overlay_pool + n->pool_off + n->size, (uint32_t)new_len - n->size);
	}
	n->size = (uint32_t)new_len;
	if (f->pos > n->size) f->pos = n->size;
	return 0;
}

int
wuji_sscfs_fremove(struct wuji_sscfs *fs, const char *path)
{
	if (!fs || !path) return -1;
	char cpath[WUJI_SSCPACK_MAX_PATH];
	if (!canon_path(path, cpath)) return -2;

	int32_t ov = find_overlay(fs, cpath);
	if (ov >= 0) {
		fs->overlay[ov].deleted = 1U;
		fs->overlay[ov].size    = 0U;
		return 0;
	}
	if (find_pack_entry(fs, cpath) >= 0) {
		for (uint32_t i = 0U; i < WUJI_SSCPACK_MAX_OVERLAY; ++i) {
			if (!fs->overlay[i].used) {
				mem_zero(&fs->overlay[i], sizeof(fs->overlay[i]));
				fs->overlay[i].used    = 1U;
				fs->overlay[i].deleted = 1U;
				mem_copy(fs->overlay[i].path, cpath, str_len(cpath) + 1U);
				return 0;
			}
		}
		return -3;
	}
	return -4;
}

int
wuji_sscfs_frename(struct wuji_sscfs *fs, const char *old_path, const char *new_path)
{
	if (!fs || !old_path || !new_path) return -1;
	char cold[WUJI_SSCPACK_MAX_PATH], cnew[WUJI_SSCPACK_MAX_PATH];
	if (!canon_path(old_path, cold) || !canon_path(new_path, cnew)) return -2;
	if (str_eq(cold, cnew)) return 0;

	/* Copy old file contents into new overlay slot and mark old path deleted */
	int32_t ov_old = find_overlay(fs, cold);
	const uint8_t *src = NULL;
	uint32_t slen = 0U;
	if (ov_old >= 0) {
		if (fs->overlay[ov_old].deleted || fs->overlay[ov_old].is_dir) return -4;
		src  = fs->overlay_pool + fs->overlay[ov_old].pool_off;
		slen = fs->overlay[ov_old].size;
	} else {
		int32_t pi = find_pack_entry(fs, cold);
		if (pi < 0) return -4;
		struct wuji_sscpack_entry e;
		if (!read_pack_entry(fs, (uint32_t)pi, &e)) return -4;
		src  = fs->pack + e.data_off;
		slen = e.data_len;
	}

	int32_t ov_new = ensure_overlay_file(fs, cnew, slen, false);
	if (ov_new < 0 || slen > fs->overlay[ov_new].cap) return -5;
	if (slen > 0U) {
		mem_copy(fs->overlay_pool + fs->overlay[ov_new].pool_off, src, slen);
	}
	fs->overlay[ov_new].size = slen;
	(void)wuji_sscfs_fremove(fs, cold);
	return 0;
}

int
wuji_sscfs_mkdir(struct wuji_sscfs *fs, const char *path)
{
	if (!fs || !path) return -1;
	char cpath[WUJI_SSCPACK_MAX_PATH];
	if (!canon_path(path, cpath)) return -2;
	bool is_dir = false;
	if (wuji_sscfs_exists(fs, cpath, &is_dir, NULL)) {
		return is_dir ? 0 : -3;
	}
	for (uint32_t i = 0U; i < WUJI_SSCPACK_MAX_OVERLAY; ++i) {
		if (!fs->overlay[i].used) {
			mem_zero(&fs->overlay[i], sizeof(fs->overlay[i]));
			fs->overlay[i].used   = 1U;
			fs->overlay[i].is_dir = 1U;
			mem_copy(fs->overlay[i].path, cpath, str_len(cpath) + 1U);
			return 0;
		}
	}
	return -4;
}

int
wuji_sscfs_rmdir(struct wuji_sscfs *fs, const char *path)
{
	if (!fs || !path) return -1;
	char cpath[WUJI_SSCPACK_MAX_PATH];
	if (!canon_path(path, cpath)) return -2;
	int32_t ov = find_overlay(fs, cpath);
	if (ov >= 0 && fs->overlay[ov].is_dir) {
		fs->overlay[ov].deleted = 1U;
		return 0;
	}
	return -4;
}

int
wuji_sscfs_opendir(struct wuji_sscfs *fs, const char *path, uint64_t *dir_out)
{
	if (!fs || !path || !dir_out) return -1;
	*dir_out = 0ULL;
	char cpath[WUJI_SSCPACK_MAX_PATH];
	if (!canon_path(path, cpath)) return -2;
	if (!is_implicit_dir(fs, cpath)) return -4;

	for (uint32_t i = 0U; i < WUJI_SSCPACK_MAX_OPEN_DIRS; ++i) {
		if (!fs->dirs[i].used) {
			mem_zero(&fs->dirs[i], sizeof(fs->dirs[i]));
			fs->dirs[i].used = 1U;
			mem_copy(fs->dirs[i].dir_path, cpath, str_len(cpath) + 1U);
			*dir_out = (uint64_t)(i + 1U);
			return 0;
		}
	}
	return -3;
}

int
wuji_sscfs_closedir(struct wuji_sscfs *fs, uint64_t dir_handle)
{
	if (!fs || dir_handle == 0ULL || dir_handle > WUJI_SSCPACK_MAX_OPEN_DIRS) return -1;
	struct wuji_sscfs_dir_slot *d = &fs->dirs[dir_handle - 1ULL];
	if (!d->used) return -1;
	mem_zero(d, sizeof(*d));
	return 0;
}

static bool
dir_extract_child(const char *dir_path, const char *full_path, char child[256])
{
	const size_t dlen = str_len(dir_path);
	const char *rest = NULL;
	if (dlen == 1U && dir_path[0] == '/') {
		if (full_path[0] != '/' || full_path[1] == '\0') return false;
		rest = full_path + 1U;
	} else {
		if (!str_eq_n(full_path, dir_path, dlen) || full_path[dlen] != '/' || full_path[dlen + 1U] == '\0') {
			return false;
		}
		rest = full_path + dlen + 1U;
	}
	size_t n = 0U;
	while (rest[n] != '\0' && rest[n] != '/' && n < 255U) {
		child[n] = rest[n];
		++n;
	}
	child[n] = '\0';
	return n > 0U;
}

static bool
dir_already_emitted(struct wuji_sscfs_dir_slot *d, const char *name)
{
	for (uint32_t i = 0U; i < d->emitted_count; ++i) {
		if (str_eq(d->emitted[i], name)) return true;
	}
	if (d->emitted_count < 128U) {
		size_t n = str_len(name);
		if (n >= 64U) n = 63U;
		mem_copy(d->emitted[d->emitted_count], name, n);
		d->emitted[d->emitted_count][n] = '\0';
		d->emitted_count++;
	}
	return false;
}

int
wuji_sscfs_readdir(struct wuji_sscfs *fs, uint64_t dir_handle,
                   int32_t *ino_out, char name_out[256], int32_t *eof_out)
{
	if (!fs || dir_handle == 0ULL || dir_handle > WUJI_SSCPACK_MAX_OPEN_DIRS ||
	    !ino_out || !name_out || !eof_out) {
		return -1;
	}
	struct wuji_sscfs_dir_slot *d = &fs->dirs[dir_handle - 1ULL];
	if (!d->used) return -1;

	*ino_out = 0;
	*eof_out = 0;
	name_out[0] = '\0';

	const uint32_t total = fs->entry_count + WUJI_SSCPACK_MAX_OVERLAY;
	while (d->cursor < total) {
		const uint32_t cur = d->cursor++;
		const char *fpath = NULL;
		if (cur < fs->entry_count) {
			struct wuji_sscpack_entry e;
			if (!read_pack_entry(fs, cur, &e)) continue;
			fpath = (const char *)(fs->pack + e.path_off);
			int32_t ov = find_overlay(fs, fpath);
			if (ov >= 0 && fs->overlay[ov].deleted) continue;
		} else {
			const uint32_t oi = cur - fs->entry_count;
			if (!fs->overlay[oi].used || fs->overlay[oi].deleted) continue;
			fpath = fs->overlay[oi].path;
		}
		char child[256];
		if (!dir_extract_child(d->dir_path, fpath, child)) continue;
		if (dir_already_emitted(d, child)) continue;
		mem_copy(name_out, child, str_len(child) + 1U);
		*ino_out = (int32_t)(cur + 1U);
		return 0;
	}

	*eof_out = 1;
	return 0;
}

int
wuji_sscfs_getenv(const struct wuji_sscfs *fs, const char *name,
                  char *val_out, uint32_t val_cap, uint32_t *req_len_out)
{
	if (!name || !req_len_out) return -1;
	*req_len_out = 0U;

	if (!str_eq(name, "ADSP_LIBRARY_PATH") && !str_eq(name, "DSP_LIBRARY_PATH")) {
		return -4;
	}

	const char *val = WUJI_SSCPACK_DEFAULT_LIBPATH;
	size_t vlen = str_len(val);
	if (fs) {
		int32_t pi = find_pack_entry(fs, "/.pagani/library_path");
		if (pi >= 0) {
			struct wuji_sscpack_entry e;
			if (read_pack_entry(fs, (uint32_t)pi, &e) && e.data_len > 0U) {
				val  = (const char *)(fs->pack + e.data_off);
				vlen = e.data_len;
				while (vlen > 0U && (val[vlen - 1U] == '\0' || val[vlen - 1U] == '\n' || val[vlen - 1U] == '\r')) {
					--vlen;
				}
			}
		}
	}

	*req_len_out = (uint32_t)(vlen + 1U);
	if (val_out && val_cap > 0U) {
		const size_t copy = (vlen < val_cap - 1U) ? vlen : (val_cap - 1U);
		mem_copy(val_out, val, copy);
		val_out[copy] = '\0';
	}
	return (val_cap >= vlen + 1U) ? 0 : -2;
}
