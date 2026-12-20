/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) Hexagon ADSP FastRPC Wire Engine
 * and Reverse-RPC Listener (-mgeneral-regs-only, zero FP/SIMD, ASan+UBSan tested).
 */
#include "wuji_fastrpc.h"

#define AEE_SUCCESS      0
#define AEE_EFAILED      1
#define AEE_ENOMEMORY    2
#define AEE_EUNSUPPORTED 20
#define AEE_EBADPARM     14
#define AEE_ENOSUCH      39

#define FRPC_MAX_BUFS    16U

static uint32_t
align8(uint32_t v)
{
	return (v + 7U) & ~7U;
}

static uint32_t
align4k(uint32_t v)
{
	return (v + 4095U) & ~4095U;
}

static uint32_t
rd_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t
rd_le64(const uint8_t *p)
{
	return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4U) << 32);
}

static void
wr_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static void
wr_le64(uint8_t *p, uint64_t v)
{
	wr_le32(p, (uint32_t)v);
	wr_le32(p + 4U, (uint32_t)(v >> 32));
}

static void
mcpy(void *dst, const void *src, size_t n)
{
	uint8_t *d = (uint8_t *)dst;
	const uint8_t *s = (const uint8_t *)src;
	for (size_t i = 0U; i < n; ++i) d[i] = s[i];
}

static void
mzero(void *dst, size_t n)
{
	uint8_t *d = (uint8_t *)dst;
	for (size_t i = 0U; i < n; ++i) d[i] = 0U;
}

static size_t
slen(const char *s)
{
	size_t n = 0U;
	while (s && s[n] != '\0') ++n;
	return n;
}

static bool
seq(const char *a, const char *b)
{
	if (!a || !b) return false;
	while (*a && *b) {
		if (*a != *b) return false;
		++a; ++b;
	}
	return *a == *b;
}

int
wuji_fastrpc_init(struct wuji_fastrpc *rpc,
                  uint8_t *arena_va, uint32_t arena_iova, uint32_t arena_size,
                  wuji_fastrpc_xchg_fn xchg, void *xchg_ctx,
                  struct wuji_sscfs *fs)
{
	if (!rpc || !arena_va || !xchg || arena_size < 0x40000U || (arena_iova & 0xFFFU)) {
		return -1;
	}
	mzero(rpc, sizeof(*rpc));
	rpc->arena_va    = arena_va;
	rpc->arena_iova  = arena_iova;
	rpc->arena_size  = arena_size;
	rpc->next_ctx_id = 1ULL;
	rpc->xchg        = xchg;
	rpc->xchg_ctx    = xchg_ctx;
	rpc->fs          = fs;
	return 0;
}

int
wuji_fastrpc_parse_rsp(const uint8_t *raw, size_t len, struct wuji_fastrpc_rsp *out)
{
	if (!raw || !out || len < 12U) return -1;
	mzero(out, sizeof(*out));
	out->ctx      = rd_le64(raw + 0U);
	out->retval   = (int32_t)rd_le32(raw + 8U);
	out->reserved = (len >= 16U) ? rd_le32(raw + 12U) : 0U;
	if (len >= 24U) {
		out->early_wake_time = rd_le32(raw + 16U);
		out->version         = rd_le32(raw + 20U);
		/* frpc-adsprpc.ko 0x90f4..0x9378: v2 rsp_flags==1 is FASTRPC_EARLY_WAKEUP_INDICATION */
		if (out->version == 2U && out->reserved == 1U) {
			out->is_early_wakeup = true;
		}
	}
	return 0;
}

int
wuji_fastrpc_invoke(struct wuji_fastrpc *rpc,
                    uint32_t handle, uint32_t sc,
                    struct wuji_fastrpc_buf *bufs, uint32_t nbufs,
                    int32_t *dsp_retval)
{
	if (!rpc || !rpc->arena_va || !rpc->xchg) return -1;
	const uint32_t nin  = WUJI_FRPC_SCALARS_INBUFS(sc);
	const uint32_t nout = WUJI_FRPC_SCALARS_OUTBUFS(sc);
	if (nin + nout != nbufs || nbufs > FRPC_MAX_BUFS) return -2;

	/* Metadata table layout at arena offset 0 (4 KiB):
	 *   rpra[nbufs]   (16 B each) -> pv = plain 32-bit IOVA!
	 *   ibuf[nbufs]   ( 8 B each) -> num=1, pgidx=i
	 *   pages[nbufs]  (16 B each) -> addr = ((6ULL << 56) | page_iova)! */
	const uint32_t rpra_bytes  = nbufs * (uint32_t)sizeof(struct wuji_fastrpc_remote_buf);
	const uint32_t ibuf_bytes  = nbufs * (uint32_t)sizeof(struct wuji_fastrpc_invoke_buf);
	const uint32_t pages_bytes = nbufs * (uint32_t)sizeof(struct wuji_fastrpc_phy_page);
	const uint32_t meta_bytes  = rpra_bytes + ibuf_bytes + pages_bytes;
	const uint32_t meta_total  = meta_bytes + WUJI_FRPC_META_TRAILER;
	if (meta_total < WUJI_FRPC_META_TRAILER || meta_total > WUJI_FRPC_META_PAGE_SZ ||
	    WUJI_FRPC_META_PAGE_SZ > WUJI_FRPC_ARGS_OFF) {
		return -3;
	}

	uint8_t *meta = rpc->arena_va + WUJI_FRPC_META_OFF;
	/* Always zero the full 4 KiB metadata page (including 484B fdlist/crc/poll/perf trailer) */
	mzero(meta, WUJI_FRPC_META_PAGE_SZ);

	struct wuji_fastrpc_remote_buf *rpra  = (struct wuji_fastrpc_remote_buf *)meta;
	struct wuji_fastrpc_invoke_buf *ibuf  = (struct wuji_fastrpc_invoke_buf *)(meta + rpra_bytes);
	struct wuji_fastrpc_phy_page   *pages = (struct wuji_fastrpc_phy_page *)(meta + rpra_bytes + ibuf_bytes);

	uint32_t cursor = WUJI_FRPC_ARGS_OFF;
	uint32_t arg_off[FRPC_MAX_BUFS];
	for (uint32_t i = 0U; i < nbufs; ++i) {
		const uint32_t blen = bufs[i].len;
		const uint32_t span = (blen > 0U) ? align4k(blen) : 4096U;
		if (cursor > rpc->arena_size || span > rpc->arena_size - cursor) {
			return -4;
		}
		arg_off[i] = cursor;
		const uint32_t iova = rpc->arena_iova + cursor;

		rpra[i].pv    = (blen > 0U) ? (uint64_t)iova : 0ULL;
		rpra[i].len   = (uint64_t)blen;
		ibuf[i].num   = (blen > 0U) ? 1U : 0U;
		ibuf[i].pgidx = i;
		pages[i].addr = (blen > 0U) ? wuji_fastrpc_dsp_addr(iova) : 0ULL;
		pages[i].size = (blen > 0U) ? (uint64_t)span : 0ULL;

		if (blen > 0U) {
			if (i < nin) {
				if (bufs[i].ptr) mcpy(rpc->arena_va + cursor, bufs[i].ptr, blen);
				else mzero(rpc->arena_va + cursor, blen);
			} else {
				mzero(rpc->arena_va + cursor, blen);
			}
		}
		cursor += span;
	}

	struct wuji_fastrpc_msg msg;
	mzero(&msg, sizeof(msg));
	/* frpc-adsprpc.ko fastrpc_invoke_send (0xd230..0xd238): kernel handle=1 sends pid=0 */
	msg.pid    = (handle == WUJI_FASTRPC_HDL_INIT) ? 0 : WUJI_FASTRPC_CLIENT_ID;
	msg.tid    = WUJI_FASTRPC_CLIENT_ID;
	msg.ctx    = wuji_fastrpc_make_ctx(rpc->next_ctx_id++);
	msg.handle = handle;
	msg.sc     = sc;
	/* Stock frpc-adsprpc.ko (0xc584, 0xd260): ALWAYS pass the zeroed 4 KiB metadata page
	 * in msg.addr and msg.size even when nbufs == 0 (meta_total = 484 -> align4k = 4096). */
	msg.addr   = wuji_fastrpc_dsp_addr(rpc->arena_iova + WUJI_FRPC_META_OFF);
	msg.size   = (uint64_t)align4k(meta_total);

#if defined(__aarch64__) && defined(KERNEL)
	__asm__ volatile("dsb sy" ::: "memory");
#endif

	int32_t rv = -1;
	const int rc = rpc->xchg(rpc->xchg_ctx, &msg, &rv);
	if (dsp_retval) *dsp_retval = rv;
	if (rc != 0) {
		rpc->calls_err++;
		return rc;
	}

#if defined(__aarch64__) && defined(KERNEL)
	__asm__ volatile("dsb sy" ::: "memory");
#endif

	if (rv == 0) {
		for (uint32_t i = nin; i < nbufs; ++i) {
			if (bufs[i].len > 0U && bufs[i].ptr) {
				mcpy(bufs[i].ptr, rpc->arena_va + arg_off[i], bufs[i].len);
			}
		}
		rpc->calls_ok++;
	} else {
		rpc->calls_err++;
	}
	return 0;
}

int
wuji_fastrpc_init_attach(struct wuji_fastrpc *rpc, int32_t *dsp_rv)
{
	/* Stock Wuji frpc-adsprpc.ko fastrpc_init_attach (0x12448..0x12498):
	 * handle=1, sc=0x00010000 (method=0, nin=1, nout=0), in[0]=4-byte tgid, msg.pid=0. */
	uint8_t tgid_buf[4];
	wr_le32(tgid_buf, (uint32_t)WUJI_FASTRPC_CLIENT_ID);
	struct wuji_fastrpc_buf bufs[1] = {
		{ tgid_buf, (uint32_t)sizeof(tgid_buf) },
	};
	return wuji_fastrpc_invoke(rpc, WUJI_FASTRPC_HDL_INIT, WUJI_FRPC_SC_INIT_ATTACH, bufs, 1U, dsp_rv);
}

static int
remotectl_open_ex(struct wuji_fastrpc *rpc, uint32_t ctl_handle, uint32_t sc,
                  const char *name, uint32_t *handle_out, int32_t *dsp_rv)
{
	if (!rpc || !name || !handle_out) return -1;
	*handle_out = 0U;

	const uint32_t nlen = (uint32_t)slen(name) + 1U;
	uint8_t in0[8];
	uint8_t out0[8];
	char dlerr[128];
	mzero(out0, sizeof(out0));
	mzero(dlerr, sizeof(dlerr));
	wr_le32(in0 + 0U, nlen);
	wr_le32(in0 + 4U, (uint32_t)sizeof(dlerr));

	struct wuji_fastrpc_buf bufs[4] = {
		{ in0, sizeof(in0) },
		{ (void *)name, nlen },
		{ out0, sizeof(out0) },
		{ dlerr, (uint32_t)sizeof(dlerr) },
	};
	int32_t rv = -1;
	int rc = wuji_fastrpc_invoke(rpc, ctl_handle, sc, bufs, 4U, &rv);
	if (dsp_rv) *dsp_rv = rv;
	if (rc == 0 && rv == 0) {
		*handle_out = rd_le32(out0 + 0U);
	}
	return rc;
}

static int
remotectl_close_ex(struct wuji_fastrpc *rpc, uint32_t ctl_handle, uint32_t sc,
                   uint32_t handle, int32_t *dsp_rv)
{
	if (!rpc) return -1;
	uint8_t in0[8];
	uint8_t out0[4];
	char dlerr[128];
	mzero(out0, sizeof(out0));
	mzero(dlerr, sizeof(dlerr));
	wr_le32(in0 + 0U, handle);
	wr_le32(in0 + 4U, (uint32_t)sizeof(dlerr));

	struct wuji_fastrpc_buf bufs[3] = {
		{ in0, sizeof(in0) },
		{ out0, sizeof(out0) },
		{ dlerr, (uint32_t)sizeof(dlerr) },
	};
	return wuji_fastrpc_invoke(rpc, ctl_handle, sc, bufs, 3U, dsp_rv);
}

int
wuji_fastrpc_remotectl_open(struct wuji_fastrpc *rpc, const char *name,
                            uint32_t *handle_out, int32_t *dsp_rv)
{
	return remotectl_open_ex(rpc, WUJI_FASTRPC_HDL_REMOTECTL, WUJI_FRPC_SC_REMOTECTL_OPEN,
	                         name, handle_out, dsp_rv);
}

int
wuji_fastrpc_remotectl_close(struct wuji_fastrpc *rpc, uint32_t handle, int32_t *dsp_rv)
{
	return remotectl_close_ex(rpc, WUJI_FASTRPC_HDL_REMOTECTL, WUJI_FRPC_SC_REMOTECTL_CLOSE,
	                          handle, dsp_rv);
}

int
wuji_fastrpc_register_default_listener(struct wuji_fastrpc *rpc, int32_t *dsp_rv)
{
	if (!rpc) return -1;
	static const char kDefListener1Uri[] =
	    "file:///libadsp_default_listener1_skel.so?adsp_default_listener1_skel_handle_invoke&_modver=1.0";

	/* Try multidomain remotectl1_open1 (hdl=8, sc=0x02020200) + register1 (sc=0x02000000) first */
	uint32_t hdl = 0U;
	int32_t rv = -1;
	int rc = remotectl_open_ex(rpc, WUJI_FRPC_HDL_REMOTECTL1, WUJI_FRPC_SC_REMOTECTL1_OPEN1,
	                           kDefListener1Uri, &hdl, &rv);
	if (rc == 0 && rv == 0) {
		rc = wuji_fastrpc_invoke(rpc, hdl, WUJI_FRPC_SC_DEF_LISTENER1_REG, NULL, 0U, &rv);
		if (rc == 0 && rv == 0) {
			/* CRITICAL: keep hdl open for the lifetime of the listener thread! */
			rpc->def_listener_hdl = hdl;
			if (dsp_rv) *dsp_rv = rv;
			return 0;
		}
		int32_t close_rv = 0;
		(void)remotectl_close_ex(rpc, WUJI_FRPC_HDL_REMOTECTL1, WUJI_FRPC_SC_REMOTECTL1_CLOSE1,
		                         hdl, &close_rv);
	}

	/* Fall back to legacy remotectl_open (hdl=0, sc=0x00020200) + register (sc=0x00000000) */
	hdl = 0U;
	rv = -1;
	rc = wuji_fastrpc_remotectl_open(rpc, "adsp_default_listener", &hdl, &rv);
	if (rc != 0 || rv != 0) {
		if (dsp_rv) *dsp_rv = rv;
		return rc;
	}
	rc = wuji_fastrpc_invoke(rpc, hdl, WUJI_FRPC_SC_DEF_LISTENER_RG, NULL, 0U, &rv);
	if (dsp_rv) *dsp_rv = rv;
	if (rc == 0 && rv == 0) {
		/* CRITICAL: keep hdl open for the lifetime of the listener thread! */
		rpc->def_listener_hdl = hdl;
		return 0;
	}
	int32_t close_rv = 0;
	(void)wuji_fastrpc_remotectl_close(rpc, hdl, &close_rv);
	return rc;
}

int
wuji_fastrpc_listener_init2(struct wuji_fastrpc *rpc, int32_t *dsp_rv)
{
	if (!rpc) return -1;
	int32_t rv = -1;
	/* Try multidomain adsp_listener1_init2 (hdl=7, sc=0x05000000) first */
	int rc = wuji_fastrpc_invoke(rpc, WUJI_FRPC_HDL_LISTENER1, WUJI_FRPC_SC_LISTENER1_INIT2, NULL, 0U, &rv);
	if (rc == 0 && rv == 0) {
		rpc->use_listener1 = true;
		if (dsp_rv) *dsp_rv = rv;
		return 0;
	}
	/* Fall back to legacy adsp_listener_init2 (hdl=3, sc=0x03000000) */
	rpc->use_listener1 = false;
	return wuji_fastrpc_invoke(rpc, WUJI_FASTRPC_HDL_LISTENER, WUJI_FRPC_SC_LISTENER_INIT2, NULL, 0U, dsp_rv);
}

int
wuji_fastrpc_listener_next2(struct wuji_fastrpc *rpc,
                            uint32_t prev_ctx, int32_t prev_result,
                            const uint8_t *prev_outbufs, uint32_t prev_outlen,
                            uint32_t *ctx_out, uint32_t *handle_out, uint32_t *sc_out,
                            uint8_t *inbufs_dst, uint32_t inbufs_cap, uint32_t *inbufs_len_out,
                            int32_t *dsp_rv)
{
	if (!rpc || !ctx_out || !handle_out || !sc_out || !inbufs_dst || !inbufs_len_out || inbufs_cap == 0U) {
		return -1;
	}
	uint8_t in0[16];
	uint8_t out0[16];
	mzero(out0, sizeof(out0));
	wr_le32(in0 + 0U,  prev_ctx);
	wr_le32(in0 + 4U,  (uint32_t)prev_result);
	wr_le32(in0 + 8U,  prev_outlen);
	wr_le32(in0 + 12U, inbufs_cap);

	struct wuji_fastrpc_buf bufs[4] = {
		{ in0, sizeof(in0) },
		{ (void *)prev_outbufs, prev_outlen },
		{ out0, sizeof(out0) },
		{ inbufs_dst, inbufs_cap },
	};
	const uint32_t hdl_req = rpc->use_listener1 ? WUJI_FRPC_HDL_LISTENER1 : WUJI_FASTRPC_HDL_LISTENER;
	const uint32_t sc_req  = rpc->use_listener1 ? WUJI_FRPC_SC_LISTENER1_NEXT2 : WUJI_FRPC_SC_LISTENER_NEXT2;
	int32_t rv = -1;
	int rc = wuji_fastrpc_invoke(rpc, hdl_req, sc_req, bufs, 4U, &rv);
	if (dsp_rv) *dsp_rv = rv;
	if (rc != 0 || rv != 0) return rc;

	const uint32_t ctx = rd_le32(out0 + 0U);
	const uint32_t hdl = rd_le32(out0 + 4U);
	const uint32_t sc  = rd_le32(out0 + 8U);
	const uint32_t req = rd_le32(out0 + 12U);

	*ctx_out        = ctx;
	*handle_out     = hdl;
	*sc_out         = sc;
	*inbufs_len_out = (req <= inbufs_cap) ? req : inbufs_cap;

	/* If DSP had more input bytes than fit in initial buffer, fetch remainder via get_in_bufs2 */
	if (req > inbufs_cap) {
		return -5; /* Caller's buffer too small; callers allocate 128 KiB */
	}
	return 0;
}

int
wuji_fastrpc_listener_get_in_bufs2(struct wuji_fastrpc *rpc,
                                   uint32_t ctx, uint32_t offset,
                                   uint8_t *dst, uint32_t len,
                                   uint32_t *req_out, int32_t *dsp_rv)
{
	if (!rpc || !dst || len == 0U) return -1;
	uint8_t in0[12];
	uint8_t out0[4];
	mzero(out0, sizeof(out0));
	wr_le32(in0 + 0U, ctx);
	wr_le32(in0 + 4U, offset);
	wr_le32(in0 + 8U, len);

	struct wuji_fastrpc_buf bufs[3] = {
		{ in0, sizeof(in0) },
		{ out0, sizeof(out0) },
		{ dst, len },
	};
	const uint32_t hdl_req = rpc->use_listener1 ? WUJI_FRPC_HDL_LISTENER1 : WUJI_FASTRPC_HDL_LISTENER;
	const uint32_t sc_req  = rpc->use_listener1 ? WUJI_FRPC_SC_LISTENER1_GETIN2 : WUJI_FRPC_SC_LISTENER_GETIN2;
	int32_t rv = -1;
	int rc = wuji_fastrpc_invoke(rpc, hdl_req, sc_req, bufs, 3U, &rv);
	if (dsp_rv) *dsp_rv = rv;
	if (rc == 0 && rv == 0 && req_out) {
		*req_out = rd_le32(out0);
	}
	return rc;
}

/* --- Reverse-RPC Packed Buffer Helpers ---
 * Exact Qualcomm adsp_listener_next2 packed format:
 *   each buffer starts with a 4-byte LE length; if length > 0, the body starts at
 *   align8(pos) (zero-padded between length and body), followed immediately by
 *   the next 4-byte length (no trailing pad). Output buffer lengths follow inputs. */
int
wuji_fastrpc_pack_bufs(const struct wuji_fastrpc_buf *bufs, uint32_t count,
                       const uint32_t *trailing_lens, uint32_t trailing_count,
                       uint8_t *dst, uint32_t cap, uint32_t *len_out)
{
	if (!dst || !len_out) return -1;
	uint32_t pos = 0U;
	for (uint32_t i = 0U; i < count; ++i) {
		const uint32_t blen = bufs[i].len;
		if (pos > cap || cap - pos < 4U) return -2;
		wr_le32(dst + pos, blen);
		pos += 4U;
		if (blen > 0U) {
			const uint32_t start = align8(pos);
			if (start > cap || blen > cap - start) return -2;
			while (pos < start) dst[pos++] = 0U;
			if (bufs[i].ptr) {
				mcpy(dst + pos, bufs[i].ptr, blen);
			} else {
				mzero(dst + pos, blen);
			}
			pos += blen;
		}
	}
	for (uint32_t i = 0U; i < trailing_count; ++i) {
		if (pos > cap || cap - pos < 4U) return -2;
		wr_le32(dst + pos, trailing_lens[i]);
		pos += 4U;
	}
	*len_out = pos;
	return 0;
}

struct unpacked_rev {
	const uint8_t *in_ptr[FRPC_MAX_BUFS];
	uint32_t       in_len[FRPC_MAX_BUFS];
	uint32_t       out_len[FRPC_MAX_BUFS];
	uint32_t       nin;
	uint32_t       nout;
};

static int
unpack_inbufs(uint32_t sc, const uint8_t *raw, uint32_t len, struct unpacked_rev *u)
{
	mzero(u, sizeof(*u));
	u->nin  = WUJI_FRPC_SCALARS_INBUFS(sc);
	u->nout = WUJI_FRPC_SCALARS_OUTBUFS(sc);
	if (u->nin > FRPC_MAX_BUFS || u->nout > FRPC_MAX_BUFS) return -1;

	uint32_t pos = 0U;
	for (uint32_t i = 0U; i < u->nin; ++i) {
		if (pos > len || len - pos < 4U) return -2;
		const uint32_t blen = rd_le32(raw + pos);
		pos += 4U;
		if (blen > 0U) {
			pos = align8(pos);
			if (pos > len || blen > len - pos) return -3;
			u->in_ptr[i] = raw + pos;
			u->in_len[i] = blen;
			pos += blen;
		} else {
			u->in_ptr[i] = NULL;
			u->in_len[i] = 0U;
		}
	}
	for (uint32_t i = 0U; i < u->nout; ++i) {
		if (pos > len || len - pos < 4U) return -4;
		u->out_len[i] = rd_le32(raw + pos);
		pos += 4U;
	}
	return 0;
}

static bool
copy_cstr_buf(const uint8_t *src, uint32_t len, char *dst, size_t cap)
{
	if (!src || len == 0U || !dst || cap == 0U) return false;
	uint32_t n = len;
	while (n > 0U && src[n - 1U] == 0U) --n;
	if (n >= cap) return false;
	mcpy(dst, src, n);
	dst[n] = '\0';
	return true;
}

/* --- Reverse-RPC remotectl (handle = 0) --- */
static int32_t
handle_rev_remotectl(struct wuji_fastrpc *rpc, uint32_t sc,
                     const struct unpacked_rev *u,
                     uint8_t *outbufs, uint32_t outcap, uint32_t *outlen_out)
{
	rpc->rev_remotectl++;
	const uint32_t method = WUJI_FRPC_SCALARS_METHOD(sc);
	if (method == 0U /* open */ && u->nin >= 2U && u->nout >= 2U) {
		char name[64];
		if (!copy_cstr_buf(u->in_ptr[1], u->in_len[1], name, sizeof(name))) return AEE_EBADPARM;
		uint8_t out0[8] = { 0 };
		if (seq(name, "apps_std")) {
			wr_le32(out0 + 0U, WUJI_FASTRPC_HDL_APPS_STD);
			wr_le32(out0 + 4U, 0U);
			struct wuji_fastrpc_buf ob[2] = { { out0, 8U }, { NULL, u->out_len[1] } };
			if (wuji_fastrpc_pack_bufs(ob, 2U, NULL, 0U, outbufs, outcap, outlen_out) != 0) {
				return AEE_ENOMEMORY;
			}
			return AEE_SUCCESS;
		}
		return AEE_ENOSUCH;
	}
	if (method == 1U /* close */ && u->nin >= 1U && u->nout >= 2U) {
		uint8_t out0[4] = { 0 };
		struct wuji_fastrpc_buf ob[2] = { { out0, 4U }, { NULL, u->out_len[1] } };
		if (wuji_fastrpc_pack_bufs(ob, 2U, NULL, 0U, outbufs, outcap, outlen_out) != 0) {
			return AEE_ENOMEMORY;
		}
		return AEE_SUCCESS;
	}
	return AEE_EUNSUPPORTED;
}

/* --- Reverse-RPC apps_std (handle = 1, all methods verified from stock libadsprpc.so) --- */
static int32_t
handle_rev_apps_std(struct wuji_fastrpc *rpc, uint32_t sc,
                    const struct unpacked_rev *u,
                    uint8_t *outbufs, uint32_t outcap, uint32_t *outlen_out)
{
	rpc->rev_apps_std++;
	if (!rpc->fs) return AEE_EFAILED;

	uint32_t method = WUJI_FRPC_SCALARS_METHOD(sc);
	/* Binary-verified QAIC extended method escape: M31 carries actual method in in[0][0..3] */
	uint32_t in0_off = 0U;
	if (method == 31U) {
		if (u->nin < 1U || u->in_len[0] < 4U) return AEE_EBADPARM;
		method  = rd_le32(u->in_ptr[0]);
		in0_off = 4U;
	}

	switch (method) {
	case 0U: /* fopen(name, mode) -> FILE */ {
		if (u->nin < 3U || u->nout < 1U) return AEE_EBADPARM;
		char path[WUJI_SSCPACK_MAX_PATH], mode[16];
		if (!copy_cstr_buf(u->in_ptr[1], u->in_len[1], path, sizeof(path)) ||
		    !copy_cstr_buf(u->in_ptr[2], u->in_len[2], mode, sizeof(mode))) {
			return AEE_EBADPARM;
		}
		uint32_t fd = 0U;
		if (wuji_sscfs_fopen(rpc->fs, path, mode, &fd) != 0) return AEE_ENOSUCH;
		uint8_t out0[4];
		wr_le32(out0, fd);
		struct wuji_fastrpc_buf ob[1] = { { out0, 4U } };
		(void)wuji_fastrpc_pack_bufs(ob, 1U, NULL, 0U, outbufs, outcap, outlen_out);
		return AEE_SUCCESS;
	}
	case 2U: /* fflush */
	case 14U: /* clearerr */
	case 23U: /* fsync */
		return AEE_SUCCESS;
	case 3U: /* fclose(sin) */ {
		if (u->nin < 1U || u->in_len[0] < 4U) return AEE_EBADPARM;
		const uint32_t fd = rd_le32(u->in_ptr[0]);
		return (wuji_sscfs_fclose(rpc->fs, fd) == 0) ? AEE_SUCCESS : AEE_EFAILED;
	}
	case 4U: /* fread(sin, bufLen) -> {readLen, bEOF}, buf */ {
		if (u->nin < 1U || u->in_len[0] < 8U || u->nout < 2U) return AEE_EBADPARM;
		const uint32_t fd       = rd_le32(u->in_ptr[0] + 0U);
		uint32_t req_len        = rd_le32(u->in_ptr[0] + 4U);
		const uint32_t out1_len = u->out_len[1];
		if (outcap < 24U || out1_len > outcap - 24U) return AEE_ENOMEMORY;
		if (req_len > out1_len) req_len = out1_len;
		/* Exact 8-byte aligned adsp_listener_next2 packing:
		 *   +0: len0=8, +4: pad=0, +8: got, +12: eof, +16: len1=out1_len, +20: pad=0, +24: data[out1_len] */
		uint32_t got = 0U;
		int32_t eof = 0;
		if (req_len > 0U) {
			if (wuji_sscfs_fread(rpc->fs, fd, outbufs + 24U, req_len, &got, &eof) != 0) {
				return AEE_EFAILED;
			}
		}
		if (got < out1_len) {
			mzero(outbufs + 24U + got, out1_len - got);
		}
		wr_le32(outbufs + 0U,  8U);
		wr_le32(outbufs + 4U,  0U);
		wr_le32(outbufs + 8U,  got);
		wr_le32(outbufs + 12U, (uint32_t)eof);
		wr_le32(outbufs + 16U, out1_len);
		if (out1_len > 0U) {
			wr_le32(outbufs + 20U, 0U);
			*outlen_out = 24U + out1_len;
		} else {
			*outlen_out = 20U;
		}
		return AEE_SUCCESS;
	}
	case 5U: /* fwrite(sin, buf) -> {written, bEOF} */ {
		if (u->nin < 2U || u->in_len[0] < 8U || u->nout < 1U) return AEE_EBADPARM;
		const uint32_t fd = rd_le32(u->in_ptr[0] + 0U);
		uint32_t wlen = rd_le32(u->in_ptr[0] + 4U);
		if (wlen > u->in_len[1]) wlen = u->in_len[1];
		uint32_t written = 0U;
		int32_t eof = 0;
		if (wuji_sscfs_fwrite(rpc->fs, fd, u->in_ptr[1], wlen, &written, &eof) != 0) return AEE_EFAILED;
		uint8_t out0[8];
		wr_le32(out0 + 0U, written);
		wr_le32(out0 + 4U, (uint32_t)eof);
		struct wuji_fastrpc_buf ob[1] = { { out0, 8U } };
		(void)wuji_fastrpc_pack_bufs(ob, 1U, NULL, 0U, outbufs, outcap, outlen_out);
		return AEE_SUCCESS;
	}
	case 8U: /* ftell(sin) -> pos */ {
		if (u->nin < 1U || u->in_len[0] < 4U || u->nout < 1U) return AEE_EBADPARM;
		int32_t pos = 0;
		if (wuji_sscfs_ftell(rpc->fs, rd_le32(u->in_ptr[0]), &pos) != 0) return AEE_EFAILED;
		uint8_t out0[4];
		wr_le32(out0, (uint32_t)pos);
		struct wuji_fastrpc_buf ob[1] = { { out0, 4U } };
		(void)wuji_fastrpc_pack_bufs(ob, 1U, NULL, 0U, outbufs, outcap, outlen_out);
		return AEE_SUCCESS;
	}
	case 9U: /* fseek(sin, offset, whence) */ {
		if (u->nin < 1U || u->in_len[0] < 12U) return AEE_EBADPARM;
		const uint32_t fd   = rd_le32(u->in_ptr[0] + 0U);
		const int32_t off   = (int32_t)rd_le32(u->in_ptr[0] + 4U);
		const int32_t wh    = (int32_t)rd_le32(u->in_ptr[0] + 8U);
		return (wuji_sscfs_fseek(rpc->fs, fd, off, wh) == 0) ? AEE_SUCCESS : AEE_EFAILED;
	}
	case 10U: /* flen(sin) -> uint64_t len */ {
		if (u->nin < 1U || u->in_len[0] < 4U || u->nout < 1U) return AEE_EBADPARM;
		uint64_t fl = 0ULL;
		if (wuji_sscfs_flen(rpc->fs, rd_le32(u->in_ptr[0]), &fl) != 0) return AEE_EFAILED;
		uint8_t out0[8];
		wr_le64(out0, fl);
		struct wuji_fastrpc_buf ob[1] = { { out0, 8U } };
		(void)wuji_fastrpc_pack_bufs(ob, 1U, NULL, 0U, outbufs, outcap, outlen_out);
		return AEE_SUCCESS;
	}
	case 11U: /* rewind(sin) */ {
		if (u->nin < 1U || u->in_len[0] < 4U) return AEE_EBADPARM;
		return (wuji_sscfs_fseek(rpc->fs, rd_le32(u->in_ptr[0]), 0, WUJI_SSCFS_SEEK_SET) == 0)
		    ? AEE_SUCCESS : AEE_EFAILED;
	}
	case 12U: /* feof(sin) -> bEOF */
	case 13U: /* ferror(sin) -> err */ {
		if (u->nin < 1U || u->in_len[0] < 4U || u->nout < 1U) return AEE_EBADPARM;
		uint8_t out0[4] = { 0 };
		if (method == 12U) {
			int32_t pos = 0;
			uint64_t fl = 0ULL;
			const uint32_t fd = rd_le32(u->in_ptr[0]);
			if (wuji_sscfs_ftell(rpc->fs, fd, &pos) == 0 &&
			    wuji_sscfs_flen(rpc->fs, fd, &fl) == 0 &&
			    pos >= 0 && (uint64_t)pos >= fl) {
				wr_le32(out0, 1U);
			}
		}
		struct wuji_fastrpc_buf ob[1] = { { out0, 4U } };
		(void)wuji_fastrpc_pack_bufs(ob, 1U, NULL, 0U, outbufs, outcap, outlen_out);
		return AEE_SUCCESS;
	}
	case 15U: /* print_string */
		return AEE_SUCCESS;
	case 16U: /* getenv(name) -> {valLenReq}, val */ {
		if (u->nin < 2U || u->nout < 2U) return AEE_EBADPARM;
		char ename[64];
		if (!copy_cstr_buf(u->in_ptr[1], u->in_len[1], ename, sizeof(ename))) return AEE_EBADPARM;
		char val[256];
		mzero(val, sizeof(val));
		uint32_t req = 0U;
		uint32_t vcap = (u->out_len[1] < sizeof(val)) ? u->out_len[1] : (uint32_t)sizeof(val);
		if (wuji_sscfs_getenv(rpc->fs, ename, val, vcap, &req) != 0 && req == 0U) {
			return AEE_ENOSUCH;
		}
		uint8_t out0[4];
		wr_le32(out0, req);
		struct wuji_fastrpc_buf ob[2] = { { out0, 4U }, { val, vcap } };
		(void)wuji_fastrpc_pack_bufs(ob, 2U, NULL, 0U, outbufs, outcap, outlen_out);
		return AEE_SUCCESS;
	}
	case 19U: /* fopen_with_env(env, delim, name, mode) -> FILE */ {
		if (u->nin < 5U || u->nout < 1U) return AEE_EBADPARM;
		char env[64], delim[8], name[WUJI_SSCPACK_MAX_PATH], mode[16];
		if (!copy_cstr_buf(u->in_ptr[1], u->in_len[1], env, sizeof(env)) ||
		    !copy_cstr_buf(u->in_ptr[2], u->in_len[2], delim, sizeof(delim)) ||
		    !copy_cstr_buf(u->in_ptr[3], u->in_len[3], name, sizeof(name)) ||
		    !copy_cstr_buf(u->in_ptr[4], u->in_len[4], mode, sizeof(mode))) {
			return AEE_EBADPARM;
		}
		uint32_t fd = 0U;
		if (wuji_sscfs_fopen_with_env(rpc->fs, env, delim, name, mode, &fd) != 0) return AEE_ENOSUCH;
		uint8_t out0[4];
		wr_le32(out0, fd);
		struct wuji_fastrpc_buf ob[1] = { { out0, 4U } };
		(void)wuji_fastrpc_pack_bufs(ob, 1U, NULL, 0U, outbufs, outcap, outlen_out);
		return AEE_SUCCESS;
	}
	case 20U: /* fgets(sin, bufLen) -> {bEOF}, buf */ {
		if (u->nin < 1U || u->in_len[0] < 8U || u->nout < 2U) return AEE_EBADPARM;
		const uint32_t fd       = rd_le32(u->in_ptr[0] + 0U);
		const uint32_t out1_len = u->out_len[1];
		if (outcap < 16U || out1_len > outcap - 16U) return AEE_ENOMEMORY;
		/* Exact 8-byte aligned packing:
		 *   +0: len0=4, +4: pad=0, +8: eof, +12: len1=out1_len, +16: line[out1_len] */
		if (out1_len > 0U) mzero(outbufs + 16U, out1_len);
		int32_t eof = 0;
		if (wuji_sscfs_fgets(rpc->fs, fd, (char *)(outbufs + 16U), out1_len, &eof) != 0) {
			return AEE_EFAILED;
		}
		wr_le32(outbufs + 0U,  4U);
		wr_le32(outbufs + 4U,  0U);
		wr_le32(outbufs + 8U,  (uint32_t)eof);
		wr_le32(outbufs + 12U, out1_len);
		*outlen_out = 16U + out1_len;
		return AEE_SUCCESS;
	}
	case 22U: /* fileExists(path) -> uint8_t exists (verified 1-byte out[0] in libadsprpc.so!) */ {
		if (u->nin < 2U || u->nout < 1U) return AEE_EBADPARM;
		char path[WUJI_SSCPACK_MAX_PATH];
		if (!copy_cstr_buf(u->in_ptr[1], u->in_len[1], path, sizeof(path))) return AEE_EBADPARM;
		uint8_t ex = wuji_sscfs_exists(rpc->fs, path, NULL, NULL) ? 1U : 0U;
		struct wuji_fastrpc_buf ob[1] = { { &ex, 1U } };
		(void)wuji_fastrpc_pack_bufs(ob, 1U, NULL, 0U, outbufs, outcap, outlen_out);
		return AEE_SUCCESS;
	}
	case 24U: /* fremove(name) */ {
		if (u->nin < 2U) return AEE_EBADPARM;
		char path[WUJI_SSCPACK_MAX_PATH];
		if (!copy_cstr_buf(u->in_ptr[1], u->in_len[1], path, sizeof(path))) return AEE_EBADPARM;
		return (wuji_sscfs_fremove(rpc->fs, path) == 0) ? AEE_SUCCESS : AEE_ENOSUCH;
	}
	case 26U: /* opendir(name) -> uint64_t dir_handle */ {
		if (u->nin < 2U || u->nout < 1U) return AEE_EBADPARM;
		char path[WUJI_SSCPACK_MAX_PATH];
		if (!copy_cstr_buf(u->in_ptr[1], u->in_len[1], path, sizeof(path))) return AEE_EBADPARM;
		uint64_t dh = 0ULL;
		if (wuji_sscfs_opendir(rpc->fs, path, &dh) != 0) return AEE_ENOSUCH;
		uint8_t out0[8];
		wr_le64(out0, dh);
		struct wuji_fastrpc_buf ob[1] = { { out0, 8U } };
		(void)wuji_fastrpc_pack_bufs(ob, 1U, NULL, 0U, outbufs, outcap, outlen_out);
		return AEE_SUCCESS;
	}
	case 27U: /* closedir(uint64_t dir_handle) */ {
		if (u->nin < 1U || u->in_len[0] < 8U) return AEE_EBADPARM;
		return (wuji_sscfs_closedir(rpc->fs, rd_le64(u->in_ptr[0])) == 0) ? AEE_SUCCESS : AEE_EFAILED;
	}
	case 28U: /* readdir(uint64_t dir_handle) -> 264B {int32_t ino, char name[256], int32_t bEOF} */ {
		if (u->nin < 1U || u->in_len[0] < 8U || u->nout < 1U) return AEE_EBADPARM;
		int32_t ino = 0, eof = 0;
		char name[256];
		mzero(name, sizeof(name));
		if (wuji_sscfs_readdir(rpc->fs, rd_le64(u->in_ptr[0]), &ino, name, &eof) != 0) {
			return AEE_EFAILED;
		}
		uint8_t out0[264];
		mzero(out0, sizeof(out0));
		wr_le32(out0 + 0U, (uint32_t)ino);
		mcpy(out0 + 4U, name, 256U);
		wr_le32(out0 + 260U, (uint32_t)eof);
		struct wuji_fastrpc_buf ob[1] = { { out0, sizeof(out0) } };
		(void)wuji_fastrpc_pack_bufs(ob, 1U, NULL, 0U, outbufs, outcap, outlen_out);
		return AEE_SUCCESS;
	}
	case 29U: /* mkdir(name, mode) */ {
		if (u->nin < 2U) return AEE_EBADPARM;
		char path[WUJI_SSCPACK_MAX_PATH];
		if (!copy_cstr_buf(u->in_ptr[1], u->in_len[1], path, sizeof(path))) return AEE_EBADPARM;
		return (wuji_sscfs_mkdir(rpc->fs, path) == 0) ? AEE_SUCCESS : AEE_EFAILED;
	}
	case 30U: /* rmdir(name) */ {
		if (u->nin < 2U) return AEE_EBADPARM;
		char path[WUJI_SSCPACK_MAX_PATH];
		if (!copy_cstr_buf(u->in_ptr[1], u->in_len[1], path, sizeof(path))) return AEE_EBADPARM;
		return (wuji_sscfs_rmdir(rpc->fs, path) == 0) ? AEE_SUCCESS : AEE_ENOSUCH;
	}
	case 31U: /* extended 0x1f: stat(name) -> 96-byte apps_std_STAT (verified 0x60 in libadsprpc.so!) */ {
		if (u->nin < 2U || u->nout < 1U) return AEE_EBADPARM;
		char path[WUJI_SSCPACK_MAX_PATH];
		if (!copy_cstr_buf(u->in_ptr[1], u->in_len[1], path, sizeof(path))) return AEE_EBADPARM;
		bool is_dir = false;
		uint64_t sz = 0ULL;
		if (!wuji_sscfs_exists(rpc->fs, path, &is_dir, &sz)) return AEE_ENOSUCH;
		uint8_t st[96];
		mzero(st, sizeof(st));
		/* apps_std_STAT layout: dev@0(8), rdev@8(8), ino@16(8), mode@24(4), nlink@28(4), size@40(8) */
		wr_le64(st + 16U, 1ULL);                              /* tst_ino */
		wr_le32(st + 24U, is_dir ? 0040755U : 0100644U);      /* tst_mode */
		wr_le32(st + 28U, is_dir ? 2U : 1U);                  /* tst_nlink */
		wr_le64(st + 40U, sz);                                /* tst_size */
		struct wuji_fastrpc_buf ob[1] = { { st, sizeof(st) } };
		(void)wuji_fastrpc_pack_bufs(ob, 1U, NULL, 0U, outbufs, outcap, outlen_out);
		return AEE_SUCCESS;
	}
	case 32U: /* extended 0x20: ftrunc(sin, pos) */ {
		if (u->nin < 1U || u->in_len[0] < in0_off + 8U) return AEE_EBADPARM;
		const uint32_t fd = rd_le32(u->in_ptr[0] + in0_off + 0U);
		const int32_t len = (int32_t)rd_le32(u->in_ptr[0] + in0_off + 4U);
		return (wuji_sscfs_ftrunc(rpc->fs, fd, len) == 0) ? AEE_SUCCESS : AEE_EFAILED;
	}
	case 33U: /* extended 0x21: frename(old, new) */ {
		if (u->nin < 3U) return AEE_EBADPARM;
		char oldp[WUJI_SSCPACK_MAX_PATH], newp[WUJI_SSCPACK_MAX_PATH];
		if (!copy_cstr_buf(u->in_ptr[1], u->in_len[1], oldp, sizeof(oldp)) ||
		    !copy_cstr_buf(u->in_ptr[2], u->in_len[2], newp, sizeof(newp))) {
			return AEE_EBADPARM;
		}
		return (wuji_sscfs_frename(rpc->fs, oldp, newp) == 0) ? AEE_SUCCESS : AEE_ENOSUCH;
	}
	default:
		rpc->rev_unknown++;
		return AEE_EUNSUPPORTED;
	}
}

int32_t
wuji_fastrpc_dispatch_reverse(struct wuji_fastrpc *rpc,
                              uint32_t handle, uint32_t sc,
                              const uint8_t *inbufs, uint32_t inlen,
                              uint8_t *outbufs, uint32_t outcap, uint32_t *outlen_out)
{
	if (!rpc || !outbufs || !outlen_out) return AEE_EBADPARM;
	*outlen_out = 0U;
	rpc->rev_calls++;

	struct unpacked_rev u;
	if (unpack_inbufs(sc, inbufs, inlen, &u) != 0) {
		return AEE_EBADPARM;
	}
	if (handle == WUJI_FASTRPC_HDL_REMOTECTL) {
		return handle_rev_remotectl(rpc, sc, &u, outbufs, outcap, outlen_out);
	}
	if (handle == WUJI_FASTRPC_HDL_APPS_STD) {
		return handle_rev_apps_std(rpc, sc, &u, outbufs, outcap, outlen_out);
	}
	rpc->rev_unknown++;
	return AEE_EUNSUPPORTED;
}
