/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) Hexagon ADSP FastRPC Wire Engine
 * and Reverse-RPC Listener (remotectl + apps_std backed by SSCPACK1).
 *
 * Binary-verified SM8850 Wuji constants (canoe_v2.dts:9748,9795 + frpc-adsprpc.ko):
 *   - WUJI_FASTRPC_CB_SID      = 6u  (compute-cb@4 reg=<0x06>, pd-type=5)
 *   - WUJI_FASTRPC_SID_POS     = 56u (0x38, qcom,dsp-iova-format=<0x01>)
 *   - WUJI_FASTRPC_PD_SENSORS  = 2u  (msg.ctx = (seq << 16) | (1u << 6) | 2u; low 6 bits = PD)
 *   - msg.addr & pages[i].addr = ((uint64_t)6u << 56) | iova32  (0x0600000010000000ULL)
 *   - rpra[i].pv               = plain 32-bit IOVA (0x1000xxxx)
 *
 * Binary-verified IDL methods (from stock Wuji frpc-adsprpc.ko + vendor_a/lib64/libadsprpc.so):
 *   - INIT_ATTACH (SNS PD=3->2):handle=1, sc=0x00010000 (method 0, 1 in = 4B tgid, 0 out, msg.pid=0)
 *   - remotectl_open:           handle=0, sc=0x00020200 (2 in, 2 out)
 *   - remotectl_close:          handle=0, sc=0x01010200 (1 in, 2 out)
 *   - adsp_default_listener_reg:handle=opened, sc=0x00000000
 *   - adsp_listener_init2:      handle=3, sc=0x03000000 (method 3)
 *   - adsp_listener_next2:      handle=3, sc=0x04020200 (method 4, 2 in, 2 out)
 *   - adsp_listener_get_in_bufs2:handle=3, sc=0x05010200 (method 5, 1 in, 2 out)
 *   - adsp_listener1_init2:     handle=7, sc=0x05000000 (method 5, multidomain)
 *   - adsp_listener1_next2:     handle=7, sc=0x06020200 (method 6, 2 in, 2 out)
 *   - adsp_listener1_get_in_bufs2:handle=7, sc=0x07010200 (method 7, 1 in, 2 out)
 *   - remotectl1_open1:         handle=8, sc=0x02020200 (method 2, 2 in, 2 out)
 *   - adsp_default_listener1_reg:handle=opened, sc=0x02000000 (method 2)
 *   - apps_std_skel:            handle=1, methods 0..30 + extended M31 (0x1f=stat, 0x20=ftrunc, 0x21=frename)
 *
 * Pure freestanding C11, -mgeneral-regs-only, zero FP/SIMD, ASan+UBSan tested.
 */
#ifndef WUJI_FASTRPC_H
#define WUJI_FASTRPC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "wuji_sscpack_fs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Binary-verified SM8850 Wuji FastRPC constants */
#define WUJI_FASTRPC_CB_SID          6U
#define WUJI_FASTRPC_SID_POS         56U /* 0x38: qcom,dsp-iova-format = 1 */
#define WUJI_FASTRPC_PD_SENSORS      2U  /* Sensors PD (sensor_pd) */
#define WUJI_FASTRPC_CLIENT_ID       1000

/* Reserved static FastRPC handles */
#define WUJI_FASTRPC_HDL_REMOTECTL   0U
#define WUJI_FASTRPC_HDL_INIT        1U /* Forward INIT_ATTACH; Reverse apps_std */
#define WUJI_FASTRPC_HDL_APPS_STD    1U
#define WUJI_FASTRPC_HDL_LISTENER    3U /* legacy adsp_listener */
#define WUJI_FRPC_HDL_LISTENER1      7U /* multidomain adsp_listener1 */
#define WUJI_FRPC_HDL_REMOTECTL1     8U /* multidomain remotectl1 */

/* FastRPC scalar packing (matches Qualcomm remote.h REMOTE_SCALARS_MAKEX) */
#define WUJI_FRPC_SCALARS_MAKE(method, nin, nout) \
	((((uint32_t)(method) & 0xFFU) << 24) | (((uint32_t)(nin) & 0xFFU) << 16) | (((uint32_t)(nout) & 0xFFU) << 8))
#define WUJI_FRPC_SCALARS_METHOD(sc) (((uint32_t)(sc) >> 24) & 0x1FU)
#define WUJI_FRPC_SCALARS_INBUFS(sc) (((uint32_t)(sc) >> 16) & 0xFFU)
#define WUJI_FRPC_SCALARS_OUTBUFS(sc)(((uint32_t)(sc) >> 8)  & 0xFFU)

/* Binary-verified scalars (frpc-adsprpc.ko fastrpc_init_attach 0x1248c..0x12498) */
#define WUJI_FRPC_SC_INIT_ATTACH     WUJI_FRPC_SCALARS_MAKE(0U, 1U, 0U) /* 0x00010000 */
#define WUJI_FRPC_SC_REMOTECTL_OPEN  WUJI_FRPC_SCALARS_MAKE(0U, 2U, 2U) /* 0x00020200 */
#define WUJI_FRPC_SC_REMOTECTL_CLOSE WUJI_FRPC_SCALARS_MAKE(1U, 1U, 2U) /* 0x01010200 */
#define WUJI_FRPC_SC_DEF_LISTENER_RG WUJI_FRPC_SCALARS_MAKE(0U, 0U, 0U) /* 0x00000000 */
#define WUJI_FRPC_SC_LISTENER_INIT2    WUJI_FRPC_SCALARS_MAKE(3U, 0U, 0U) /* 0x03000000 */
#define WUJI_FRPC_SC_LISTENER_NEXT2    WUJI_FRPC_SCALARS_MAKE(4U, 2U, 2U) /* 0x04020200 */
#define WUJI_FRPC_SC_LISTENER_GETIN2   WUJI_FRPC_SCALARS_MAKE(5U, 1U, 2U) /* 0x05010200 */

/* Multidomain adsp_listener1 (hdl=7) & remotectl1 (hdl=8) scalars (libsdsprpc.so + libadsp_default_listener.so) */
#define WUJI_FRPC_SC_LISTENER1_INIT2   WUJI_FRPC_SCALARS_MAKE(5U, 0U, 0U) /* 0x05000000 */
#define WUJI_FRPC_SC_LISTENER1_NEXT2   WUJI_FRPC_SCALARS_MAKE(6U, 2U, 2U) /* 0x06020200 */
#define WUJI_FRPC_SC_LISTENER1_GETIN2  WUJI_FRPC_SCALARS_MAKE(7U, 1U, 2U) /* 0x07010200 */
#define WUJI_FRPC_SC_REMOTECTL1_OPEN1  WUJI_FRPC_SCALARS_MAKE(2U, 2U, 2U) /* 0x02020200 */
#define WUJI_FRPC_SC_REMOTECTL1_CLOSE1 WUJI_FRPC_SCALARS_MAKE(3U, 1U, 2U) /* 0x03010200 */
#define WUJI_FRPC_SC_DEF_LISTENER1_REG WUJI_FRPC_SCALARS_MAKE(2U, 0U, 0U) /* 0x02000000 */

#define WUJI_FRPC_AEE_EINTERRUPTED     0x2E

/* Arena layout inside 2 MiB SMMU WC arena (0x10000000..0x10200000) */
#define WUJI_FRPC_META_OFF           0x00000000U /* 4 KiB metadata header */
#define WUJI_FRPC_META_PAGE_SZ       0x00001000U /* 4 KiB metadata page */
#define WUJI_FRPC_META_TRAILER       0x000001E4U /* 484B: fdlist(128)+crc(256)+poll(4)+perf(96) */
#define WUJI_FRPC_ARGS_OFF           0x00004000U /* Arg buffers starting +16 KiB */
#define WUJI_FRPC_INBUFS_MAX         (128U * 1024U)
#define WUJI_FRPC_OUTBUFS_MAX        (128U * 1024U)

/* Encode 32-bit SMMU IOVA into SM8850 64-bit DSP address (SID=6 @ bit 56). */
static inline uint64_t
wuji_fastrpc_dsp_addr(uint32_t iova32)
{
	return ((uint64_t)WUJI_FASTRPC_CB_SID << WUJI_FASTRPC_SID_POS) | (uint64_t)iova32;
}

/* Encode FastRPC invoke context token matching stock frpc-adsprpc.ko (0xbb18..0xbb3c, 0xd23c..0xd258):
 *   bits [63:16] = monotonic sequence (ctx_id)
 *   bits [15: 6] = non-zero IDR slot (1 -> 0x40)
 *   bits [ 5: 0] = PD selector (2 = PD_SENSORS; never pollute bits [5:2]!) */
static inline uint64_t
wuji_fastrpc_make_ctx(uint64_t ctx_id)
{
	return (ctx_id << 16) | (1ULL << 6) | (uint64_t)WUJI_FASTRPC_PD_SENSORS;
}

/* Match DSP response ctx against sent ctx (frpc-adsprpc.ko 0x92e8 masks low 4 PD bits). */
static inline bool
wuji_fastrpc_ctx_matches(uint64_t rsp_ctx, uint64_t want_ctx)
{
	return (rsp_ctx & ~0xFULL) == (want_ctx & ~0xFULL);
}

/* Wire structures matching Linux drivers/misc/fastrpc.c */
struct wuji_fastrpc_msg {
	int32_t  pid;
	int32_t  tid;
	uint64_t ctx;
	uint32_t handle;
	uint32_t sc;
	uint64_t addr;   /* wuji_fastrpc_dsp_addr(meta_iova) */
	uint64_t size;
};

struct wuji_fastrpc_rsp {
	uint64_t ctx;
	int32_t  retval;
	uint32_t reserved;        /* rsp_flags on 24B rspv2 */
	uint32_t early_wake_time; /* offset +16 on 24B rspv2 */
	uint32_t version;         /* offset +20 on 24B rspv2 (2 = v2) */
	bool     is_early_wakeup; /* true when len>=24 && version==2 && rsp_flags==1 */
};

struct wuji_fastrpc_remote_buf {
	uint64_t pv;     /* plain 32-bit IOVA */
	uint64_t len;
};

struct wuji_fastrpc_invoke_buf {
	uint32_t num;
	uint32_t pgidx;
};

struct wuji_fastrpc_phy_page {
	uint64_t addr;   /* wuji_fastrpc_dsp_addr(page_iova) */
	uint64_t size;
};

struct wuji_fastrpc_buf {
	void    *ptr;
	uint32_t len;
};

/* Transport callback: sends one 40-byte wuji_fastrpc_msg and waits for matching response.
 * Returns 0 on transport success (setting *dsp_retval), negative on transport/timeout error. */
typedef int (*wuji_fastrpc_xchg_fn)(void *ctx,
                                    const struct wuji_fastrpc_msg *msg,
                                    int32_t *dsp_retval);

struct wuji_fastrpc {
	uint8_t             *arena_va;
	uint32_t             arena_iova;
	uint32_t             arena_size;
	uint64_t             next_ctx_id;
	wuji_fastrpc_xchg_fn xchg;
	void                *xchg_ctx;
	struct wuji_sscfs   *fs;
	bool                 use_listener1;
	uint32_t             def_listener_hdl;
	/* Diagnostics */
	uint32_t             calls_ok;
	uint32_t             calls_err;
	uint32_t             rev_calls;
	uint32_t             rev_apps_std;
	uint32_t             rev_remotectl;
	uint32_t             rev_unknown;
};

/* Initialize FastRPC engine over a 2 MiB SMMU WC arena and SSCPACK1 VFS. */
int wuji_fastrpc_init(struct wuji_fastrpc *rpc,
                      uint8_t *arena_va, uint32_t arena_iova, uint32_t arena_size,
                      wuji_fastrpc_xchg_fn xchg, void *xchg_ctx,
                      struct wuji_sscfs *fs);

/* Parse a raw GLINK response frame (>= 12 bytes) into wuji_fastrpc_rsp. */
int wuji_fastrpc_parse_rsp(const uint8_t *raw, size_t len, struct wuji_fastrpc_rsp *out);

/* Marshal and execute one synchronous forward FastRPC invoke. */
int wuji_fastrpc_invoke(struct wuji_fastrpc *rpc,
                        uint32_t handle, uint32_t sc,
                        struct wuji_fastrpc_buf *bufs, uint32_t nbufs,
                        int32_t *dsp_retval);

/* High-level forward startup sequence helpers */
int wuji_fastrpc_init_attach(struct wuji_fastrpc *rpc, int32_t *dsp_rv);
int wuji_fastrpc_remotectl_open(struct wuji_fastrpc *rpc, const char *name,
                                uint32_t *handle_out, int32_t *dsp_rv);
int wuji_fastrpc_remotectl_close(struct wuji_fastrpc *rpc, uint32_t handle, int32_t *dsp_rv);
int wuji_fastrpc_register_default_listener(struct wuji_fastrpc *rpc, int32_t *dsp_rv);
int wuji_fastrpc_listener_init2(struct wuji_fastrpc *rpc, int32_t *dsp_rv);

/* Execute one adsp_listener_next2 roundtrip (and get_in_bufs2 if inBufs exceed initial buffer). */
int wuji_fastrpc_listener_next2(struct wuji_fastrpc *rpc,
                                uint32_t prev_ctx, int32_t prev_result,
                                const uint8_t *prev_outbufs, uint32_t prev_outlen,
                                uint32_t *ctx_out, uint32_t *handle_out, uint32_t *sc_out,
                                uint8_t *inbufs_dst, uint32_t inbufs_cap, uint32_t *inbufs_len_out,
                                int32_t *dsp_rv);

/* Fetch additional reverse-RPC input buffer bytes via adsp_listener_get_in_bufs2 (handle=3, method=5). */
int wuji_fastrpc_listener_get_in_bufs2(struct wuji_fastrpc *rpc,
                                       uint32_t ctx, uint32_t offset,
                                       uint8_t *dst, uint32_t len,
                                       uint32_t *req_out, int32_t *dsp_rv);

/* Dispatch one reverse-RPC request (handle=0 remotectl, handle=1 apps_std) using packed inBufs,
 * producing packed outBufs and returning the FastRPC method status (0 = AEE_SUCCESS). */
int32_t wuji_fastrpc_dispatch_reverse(struct wuji_fastrpc *rpc,
                                      uint32_t handle, uint32_t sc,
                                      const uint8_t *inbufs, uint32_t inlen,
                                      uint8_t *outbufs, uint32_t outcap, uint32_t *outlen_out);

/* Helpers for packing/unpacking adsp_listener reverse-RPC buffers (also used by host tests). */
int wuji_fastrpc_pack_bufs(const struct wuji_fastrpc_buf *bufs, uint32_t count,
                           const uint32_t *trailing_lens, uint32_t trailing_count,
                           uint8_t *dst, uint32_t cap, uint32_t *len_out);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_FASTRPC_H */
