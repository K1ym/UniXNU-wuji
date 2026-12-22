/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Comprehensive ASan+UBSan host unit tests for Wuji SM8850 fix19 Hexagon ADSP
 * PAS + GLINK/QRTR + APPS SMMU + FastRPC (SID_POS=56, SID=6) + SSCPACK1 +
 * QMI SNS (SVC 400) ST LSM6DSV IMU + Orientation Hysteresis + Console Commands.
 */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wuji_accel_service.h"
#include "wuji_adsp_iface.h"
#include "adreno840/platform/sm8750/Sm8750Scm.h"
#include "wuji_adsp_pas_proto.h"
#include "wuji_fastrpc.h"
#include "wuji_qcom_glink.h"
#include "wuji_qcom_mdt.h"
#include "wuji_qcom_qmp.h"
#include "wuji_qcom_qrtr.h"
#include "wuji_qcom_rpmh.h"
#include "wuji_qcom_scm.h"
#include "wuji_qcom_smem.h"
#include "wuji_qcom_smp2p.h"
#include "wuji_sensors_pb.h"
#include "wuji_sensors_smmu.h"
#include "wuji_sensors_ssc.h"
#include "wuji_sscpack_fs.h"
#include "wuji_ufs_fat16.h"
#include "wuji_usb_cdc_proto.h"

static void
wr32_le(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)((v >> 8) & 0xFFU);
	p[2] = (uint8_t)((v >> 16) & 0xFFU);
	p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static void
wr16_le(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static uint32_t
rd32_le(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t
rd64_le(const uint8_t *p)
{
	return (uint64_t)rd32_le(p) | ((uint64_t)rd32_le(p + 4U) << 32);
}

/* ========================================================================= */
/* 1. Boot Policy, Normal-NC Range & FAT16 Allowlist                         */
/* ========================================================================= */
static void
test_policy_and_allowlist(void)
{
	struct wuji_adsp_boot_policy p;

	/* wuji-adsp=0 -> strictly inert */
	p = wuji_adsp_resolve_policy(0U, false, 0U, false, 0U);
	assert(!p.enabled && !p.boot_pas && p.sns_mode == 0U);
	p = wuji_adsp_resolve_policy(0U, false, 0U, true, 2U);
	assert(!p.enabled && !p.boot_pas && p.sns_mode == 0U);

	/* wuji-adsp=1 + wuji-adsp-ro=1 -> read-only survey */
	p = wuji_adsp_resolve_policy(1U, true, 1U, false, 0U);
	assert(p.enabled && p.read_only && !p.boot_pas && p.sns_mode == 0U);

	/* wuji-adsp=1 -> PAS + GLINK probe */
	p = wuji_adsp_resolve_policy(1U, false, 0U, false, 0U);
	assert(p.enabled && !p.read_only && p.boot_pas && p.sns_mode == 0U);

	/* wuji-adsp=2 -> full PAS + GLINK + SNS IMU */
	p = wuji_adsp_resolve_policy(2U, false, 0U, false, 0U);
	assert(p.enabled && !p.read_only && p.boot_pas && p.sns_mode == 2U);

	/* wuji-adsp=2 wuji-sns=0 -> PAS + GLINK without SNS */
	p = wuji_adsp_resolve_policy(2U, false, 0U, true, 0U);
	assert(p.enabled && p.boot_pas && p.sns_mode == 0U);

	/* Normal-NC pmap range verification (must match 0017-wuji-adsp-pmap.patch) */
	assert(wuji_adsp_pa_is_normal_nc(0x81C60000ULL, 0x00020000ULL)); /* cmd-db */
	assert(wuji_adsp_pa_is_normal_nc(0x81D00000ULL, 0x00200000ULL)); /* SMEM */
	assert(wuji_adsp_pa_is_normal_nc(0xA1380000ULL, 0x00080000ULL)); /* ADSP DTB 512 KiB */
	assert(wuji_adsp_pa_is_normal_nc(0xA1400000ULL, 0x04600000ULL)); /* ADSP exact 70 MiB */
	assert(!wuji_adsp_pa_is_normal_nc(0xA1400000ULL, 0x04601000ULL)); /* >70 MiB REJECTED */
	assert(!wuji_adsp_pa_is_normal_nc(0xA137F000ULL, 0x00001000ULL)); /* below DTB */
	assert(!wuji_adsp_pa_is_normal_nc(0x07988000ULL, 0x00004000ULL)); /* XPU-locked SSC_QUP */
	assert(!wuji_adsp_pa_is_normal_nc(0xA1400000ULL, 0ULL));

	/* FAT16 allowlist for ADSP + ADSP DTB */
	assert(wuji_fat16_path_allowed("image/adsp.mdt"));
	assert(wuji_fat16_path_allowed("image/adsp.b00"));
	assert(wuji_fat16_path_allowed("image/adsp.b54"));
	assert(wuji_fat16_path_allowed("image/adsp.b99"));
	assert(wuji_fat16_path_allowed("image/adsp_dtb.mdt"));
	assert(wuji_fat16_path_allowed("image/adsp_dtb.b00"));
	assert(wuji_fat16_path_allowed("image/adsp_dtb.b02"));
	assert(wuji_fat16_path_allowed("IMAGE/ADSP.B54"));
	assert(!wuji_fat16_path_allowed("image/adsp.b100"));
	assert(!wuji_fat16_path_allowed("image/adsp.b0a"));
	assert(!wuji_fat16_path_allowed("image/adsp_dtb.b10"));
	assert(!wuji_fat16_path_allowed("image/modem.mdt"));
	assert(!wuji_fat16_path_allowed("../image/adsp.mdt"));
	assert(!wuji_fat16_path_allowed("/image/adsp.mdt"));
	printf("[PASS] boot policy, pmap Normal-NC bounds, and FAT16 allowlist\n");
}

/* ========================================================================= */
/* 2. Real Stock modem_a.img ADSP & ADSP_DTB ELF/MDT Bounds Checks           */
/* ========================================================================= */
struct img_file_ctx {
	FILE    *fp;
	uint64_t blocks;
};

static int
host_file_read_blocks(void *ctx, uint64_t lba, uint32_t count, void *dst)
{
	struct img_file_ctx *c = (struct img_file_ctx *)ctx;
	if (lba + count > c->blocks) return -1;
	if (fseeko(c->fp, (off_t)(lba * 4096ULL), SEEK_SET) != 0) return -1;
	return fread(dst, 4096U, count, c->fp) == count ? 0 : -1;
}

struct host_split_ctx {
	struct wuji_fat16_vol  *vol;
	QcomMdtSplit           *split;
	struct wuji_fat16_file  piece[QCOM_MDT_MAX_SEGMENTS];
};

static int
host_piece_read(void *ctx, unsigned piece, uint64_t offset, void *to, size_t length)
{
	struct host_split_ctx *sc = (struct host_split_ctx *)ctx;
	return wuji_fat16_read(sc->vol, &sc->piece[piece], offset, to, length) == WUJI_FAT16_OK ? 0 : -1;
}

static int
host_mdt_read(void *ctx, uint64_t offset, void *to, size_t length)
{
	struct host_split_ctx *sc = (struct host_split_ctx *)ctx;
	return qcom_mdt_split_read(sc->split, host_piece_read, sc, offset, to, length);
}

static void
verify_real_modem_mdt(struct wuji_fat16_vol *vol, const char *name,
                      uint64_t exp_base, uint64_t exp_cap, uint64_t exp_exact_span)
{
	char path[64];
	snprintf(path, sizeof(path), "image/%s.b00", name);
	assert(wuji_fat16_path_allowed(path));
	struct wuji_fat16_file b00;
	assert(wuji_fat16_open(vol, path, &b00) == WUJI_FAT16_OK);
	uint8_t *hdr = (uint8_t *)malloc(b00.size);
	assert(hdr != NULL);
	assert(wuji_fat16_read(vol, &b00, 0ULL, hdr, b00.size) == WUJI_FAT16_OK);

	QcomMdtSplit split;
	assert(qcom_mdt_split(&split, hdr, b00.size) == QcomMdtOk);
	free(hdr);

	struct host_split_ctx sc;
	memset(&sc, 0, sizeof(sc));
	sc.vol   = vol;
	sc.split = &split;
	for (unsigned i = 0U; i < split.count; ++i) {
		if (split.piece[i].size == 0ULL) continue;
		snprintf(path, sizeof(path), "image/%s.b%02u", name, i);
		assert(wuji_fat16_path_allowed(path));
		assert(wuji_fat16_open(vol, path, &sc.piece[i]) == WUJI_FAT16_OK);
		assert(sc.piece[i].size >= split.piece[i].size);
	}

	QcomMdtImage img;
	assert(qcom_mdt_parse(&img, split.size, host_mdt_read, &sc) == QcomMdtOk);
	assert(img.relocatable == 1U);
	const uint64_t span = qcom_mdt_span(&img);
	if (exp_exact_span != 0ULL) {
		assert(span == exp_exact_span);
	}
	assert(span <= exp_cap);
	assert(qcom_mdt_validate_region(&img, exp_base, exp_cap) == QcomMdtOk);

	/* Verify metadata reconstructed from split .b00 + hash matches stock .mdt byte-for-byte! */
	const uint64_t msz = qcom_mdt_metadata_size(&img);
	uint8_t *rebuilt = (uint8_t *)malloc((size_t)msz);
	assert(rebuilt != NULL);
	assert(qcom_mdt_metadata(&img, host_mdt_read, &sc, rebuilt, msz) == QcomMdtOk);

	snprintf(path, sizeof(path), "image/%s.mdt", name);
	size_t stock_msz = 0U;
	assert(wuji_fat16_read_file(vol, path, NULL, 0U, &stock_msz) == WUJI_FAT16_OK);
	assert(stock_msz == (size_t)msz);
	uint8_t *stock = (uint8_t *)malloc(stock_msz);
	assert(stock != NULL);
	assert(wuji_fat16_read_file(vol, path, stock, stock_msz, &stock_msz) == WUJI_FAT16_OK);
	assert(memcmp(rebuilt, stock, stock_msz) == 0);
	free(rebuilt);
	free(stock);

	/* Negative overflow test: shrink region by 4 KiB -> MUST fail QcomMdtOutside! */
	assert(qcom_mdt_validate_region(&img, exp_base, span - 4096ULL) == QcomMdtOutside);
	/* Mutate max_address past carveout cap -> MUST fail! */
	QcomMdtImage bad = img;
	bad.max_address = bad.min_address + exp_cap + 4096ULL;
	assert(qcom_mdt_validate_region(&bad, exp_base, exp_cap) == QcomMdtOutside);
}

static void
test_real_modem_img_mdt(void)
{
	const char *p = "/mnt/c/Users/Lev/Downloads/y700\xe5\xad\x97\xe5\xba\x93/GeekFlashTool_Readback_20261029221901042/modem_a.img";
	FILE *fp = fopen(p, "rb");
	if (!fp) {
		printf("[SKIP] stock modem_a.img not found at %s\n", p);
		return;
	}
	assert(fseeko(fp, 0, SEEK_END) == 0);
	off_t fsz = ftello(fp);
	assert(fsz > 0);
	struct img_file_ctx ctx = { fp, (uint64_t)fsz / 4096ULL };
	struct wuji_fat16_vol *vol = (struct wuji_fat16_vol *)calloc(1U, sizeof(*vol));
	assert(vol != NULL);
	assert(wuji_fat16_mount(vol, host_file_read_blocks, &ctx, 4096U, 0ULL, ctx.blocks) == WUJI_FAT16_OK);

	/* Real adsp_dtb: must fit strictly inside 512 KiB @ 0xA1380000 */
	verify_real_modem_mdt(vol, "adsp_dtb", WUJI_PA_ADSP_DTB, WUJI_SZ_ADSP_DTB, 0x0002C000ULL);
	/* Real adsp: must span EXACTLY 70.000 MiB (0x04600000) @ 0xA1400000 */
	verify_real_modem_mdt(vol, "adsp", WUJI_PA_ADSP, WUJI_SZ_ADSP, WUJI_SZ_ADSP);

	free(vol);
	fclose(fp);
	printf("[PASS] real stock modem_a.img ADSP_DTB (512KiB) + ADSP (exact 70.00MiB) ELF/MDT verified\n");
}

/* ========================================================================= */
/* 3. Qualcomm Transport Core (SMEM, SMP2P, QMP, RPMh, GLINK, QRTR/SERVLOC)  */
/* ========================================================================= */
static int g_qmp_kicks = 0;
static void mock_qmp_kick(void *ctx) { (void)ctx; g_qmp_kicks++; }

struct glink_rx_capture {
	int      up;
	uint32_t rx_count;
	uint32_t last_len;
	uint8_t  last[256];
};

static void glink_cap_state(void *ctx, QcomGlinkChannel *ch, int up)
{
	(void)ch;
	((struct glink_rx_capture *)ctx)->up = up;
}

static void glink_cap_rx(void *ctx, QcomGlinkChannel *ch, const uint8_t *data, uint32_t len)
{
	(void)ch;
	struct glink_rx_capture *c = (struct glink_rx_capture *)ctx;
	c->rx_count++;
	c->last_len = len;
	if (len <= sizeof(c->last)) memcpy(c->last, data, len);
}

struct qrtr_tx_cap { uint8_t pkt[256]; uint32_t len, count; };
struct qrtr_rx_cap { uint32_t port, node, from, len, calls; };
static int qrtr_cap_send(void *c, const uint8_t *pkt, uint32_t n) {
	struct qrtr_tx_cap *t = (struct qrtr_tx_cap *)c;
	assert(n <= sizeof(t->pkt));
	memcpy(t->pkt, pkt, n); t->len = n; t->count++;
	return 0;
}
static void qrtr_cap_rx(void *c, QcomQrtr *qq, uint32_t port, uint32_t node, uint32_t from,
                        const uint8_t *data, uint32_t n) {
	(void)qq; (void)data;
	struct qrtr_rx_cap *r = (struct qrtr_rx_cap *)c;
	r->port = port; r->node = node; r->from = from; r->len = n; r->calls++;
}

static void
test_qcom_transport_core(void)
{
	/* SMEM partition + item alloc/find */
	uint8_t *smem_mem = (uint8_t *)calloc(1U, 0x20000U);
	assert(smem_mem != NULL);
	const uint32_t toc = 0x20000U - 0x1000U;
	wr32_le(smem_mem + toc + 0U, 0x434F5424U); /* "$TOC" */
	wr32_le(smem_mem + toc + 4U, 1U);
	wr32_le(smem_mem + toc + 8U, 1U);
	/* Entry 0: APPS(0) <-> ADSP(2) at 0x1000, size 0x10000 */
	wr32_le(smem_mem + toc + 32U + 0U,  0x1000U);
	wr32_le(smem_mem + toc + 32U + 4U,  0x10000U);
	wr32_le(smem_mem + toc + 32U + 12U, (2U << 16) | 0U);
	wr32_le(smem_mem + toc + 32U + 16U, 64U);
	/* Partition header at 0x1000 */
	wr32_le(smem_mem + 0x1000U + 0U,  0x54525024U); /* "$PRT" */
	wr32_le(smem_mem + 0x1000U + 4U,  (2U << 16) | 0U);
	wr32_le(smem_mem + 0x1000U + 8U,  0x10000U);
	wr32_le(smem_mem + 0x1000U + 12U, 32U);
	wr32_le(smem_mem + 0x1000U + 16U, 0x10000U);

	QcomSmem smem = { smem_mem, 0x20000U };
	QcomSmemPartition part;
	assert(qcom_smem_partition(&smem, 0U, 2U, &part) == QcomSmemOk);
	assert(qcom_smem_alloc(&smem, &part, WUJI_ADSP_ITEM_SMP2P_OUT, QCOM_SMP2P_ITEM_BYTES) == QcomSmemOk);
	uint32_t off = 0U, sz = 0U;
	assert(qcom_smem_find(&smem, &part, WUJI_ADSP_ITEM_SMP2P_OUT, &off, &sz) == QcomSmemOk);
	assert(sz == QCOM_SMP2P_ITEM_BYTES);

	/* SMP2P init & service */
	uint32_t p2p_in[QCOM_SMP2P_ITEM_BYTES / 4U] = { 0 };
	QcomSmp2p p2p_dsp, p2p_ap;
	qcom_smp2p_init_out(&p2p_dsp, p2p_in, 2U, 0U);
	int sk = qcom_smp2p_add_entry(&p2p_dsp, "slave-kernel");
	assert(sk >= 0);
	(void)qcom_smp2p_update(&p2p_dsp, sk, 0xFFFFFFFFU, WUJI_ADSP_SMP2P_READY | WUJI_ADSP_SMP2P_HANDOVER);

	qcom_smp2p_init_out(&p2p_ap, (volatile uint32_t *)(smem_mem + off), 0U, 2U);
	p2p_ap.in = p2p_in;
	uint32_t sval = 0U, schg = 0U;
	(void)qcom_smp2p_service(&p2p_ap, "slave-kernel", &sval, &schg);
	assert(sval == (WUJI_ADSP_SMP2P_READY | WUJI_ADSP_SMP2P_HANDOVER));
	assert(schg == sval);

	/* AOSS QMP handshake + message send */
	uint32_t qmp_ram[0x400U / 4U] = { 0 };
	qmp_ram[0]  = 0x4D41494CU; /* "MAIL" */
	qmp_ram[1]  = 1U;
	qmp_ram[3]  = 0xFFFFU;     /* ucore link */
	qmp_ram[13] = 0x100U;      /* mcore box size */
	qmp_ram[14] = 0x80U;       /* mcore box offset */
	QcomQmp qmp;
	qcom_qmp_init(&qmp, qmp_ram, sizeof(qmp_ram), mock_qmp_kick, NULL);
	assert(qcom_qmp_step(&qmp) == QcomQmpLinkWait);
	qmp_ram[10] = 0xFFFFU;     /* mcore link ack */
	assert(qcom_qmp_step(&qmp) == QcomQmpChannelWait);
	qmp_ram[5]  = 0xFFFFU;     /* ucore ch */
	assert(qcom_qmp_step(&qmp) == QcomQmpAckWait);
	qmp_ram[12] = 0xFFFFU;     /* mcore ch ack */
	assert(qcom_qmp_step(&qmp) == QcomQmpOpen);
	assert(qcom_qmp_send(&qmp, "{class: image, res: load_state, name: adsp, val: on}") == QcomQmpSending);
	assert(qmp_ram[0x80U / 4U] == QCOM_QMP_MESSAGE);
	qmp_ram[0x80U / 4U] = 0U;  /* AOP ack */
	assert(qcom_qmp_step(&qmp) == QcomQmpOpen);

	/* RPMh cmd-db + polled TCS 1 plan (never writes TCS 0!) */
	uint8_t cdb[2048];
	memset(cdb, 0, sizeof(cdb));
	wr32_le(cdb + 4U, QCOM_CMD_DB_MAGIC);
	/* Slave 0: ARC + BCM entries (7 entries @ header_off=0, aux_data_off=256) */
	wr16_le(cdb + 8U + 0U, 3U);   /* slave id */
	wr16_le(cdb + 8U + 2U, 0U);   /* header offset */
	wr16_le(cdb + 8U + 4U, 256U); /* data offset */
	wr16_le(cdb + 8U + 6U, 7U);   /* entry count */
	const char *names[7] = { "lcx.lvl", "lmx.lvl", "xo.lvl", "LP0", "MC0", "SH0", "SN0" };
	for (unsigned i = 0U; i < 7U; ++i) {
		uint8_t *e = cdb + 144U + 24U * i;
		memcpy(e, names[i], strlen(names[i]));
		wr32_le(e + 16U, 0x30000U + 0x10U * i);
		wr16_le(e + 20U, 6U);
		wr16_le(e + 22U, (uint16_t)(8U * i));
		uint8_t *aux = cdb + 144U + 256U + 8U * i;
		wr16_le(aux + 0U, 0U);
		wr16_le(aux + 2U, 64U);
		wr16_le(aux + 4U, 256U);
	}
	struct wuji_adsp_rpmh_plan rplan;
	assert(wuji_adsp_plan_rpmh(cdb, sizeof(cdb), &rplan) == QcomRpmhOk);
	assert(rplan.lcx_max_idx == 2U && rplan.lmx_max_idx == 2U && rplan.has_xo == 1U && rplan.bcm_count == 4U);
	QcomRscLayout layout = qcom_rsc_layout(3U << 16);
	uint32_t addrs[2] = { rplan.lcx.address, rplan.lmx.address };
	uint32_t vals[2]  = { rplan.lcx_max_idx, rplan.lmx_max_idx };
	QcomRpmhWrite writes[16];
	unsigned nw = qcom_rpmh_active_request(&layout, WUJI_RSC_ADSP_TCS, addrs, vals, 2U, writes, 16U);
	assert(nw > 0U);
	/* Ensure TCS 1 writes only touch irq_clear (0x08) or TCS 1 (>= 672), NEVER TCS 0! */
	for (unsigned i = 0U; i < nw; ++i) {
		assert(writes[i].offset == layout.irq_clear || writes[i].offset >= layout.tcs_stride);
	}

	/* GLINK full two-sided loopback */
	uint32_t desc[4] = { 0 };
	uint8_t fifo_ab[4096] = { 0 }, fifo_ba[4096] = { 0 };
	QcomGlink g_ap, g_dsp;
	QcomGlinkFifo ap_tx = { &desc[1], &desc[0], fifo_ab, sizeof(fifo_ab) };
	QcomGlinkFifo ap_rx = { &desc[3], &desc[2], fifo_ba, sizeof(fifo_ba) };
	QcomGlinkFifo ds_tx = { &desc[3], &desc[2], fifo_ba, sizeof(fifo_ba) };
	QcomGlinkFifo ds_rx = { &desc[1], &desc[0], fifo_ab, sizeof(fifo_ab) };
	qcom_glink_init(&g_ap, ap_tx, ap_rx, NULL, NULL);
	qcom_glink_init(&g_dsp, ds_tx, ds_rx, NULL, NULL);

	struct glink_rx_capture cap_ap = { 0 }, cap_dsp = { 0 };
	uint8_t st_ap[512 * 4], st_dsp[512 * 4];
	QcomGlinkClient cli = { glink_cap_state, glink_cap_rx };
	QcomGlinkChannel *ch_ap  = qcom_glink_channel(&g_ap,  "IPCRTR", 512U, 4U, st_ap,  &cli, &cap_ap,  0);
	QcomGlinkChannel *ch_dsp = qcom_glink_channel(&g_dsp, "IPCRTR", 512U, 4U, st_dsp, &cli, &cap_dsp, 1);
	for (int k = 0; k < 8; ++k) {
		qcom_glink_poll(&g_ap);
		qcom_glink_poll(&g_dsp);
	}
	assert(g_ap.version_agreed && g_dsp.version_agreed);
	assert(cap_ap.up == 1 && cap_dsp.up == 1);
	const char ping[] = "wuji-glink-ok";
	assert(qcom_glink_send(&g_ap, ch_ap, ping, sizeof(ping)) == QcomGlinkOk);
	qcom_glink_poll(&g_dsp);
	qcom_glink_poll(&g_ap);
	assert(cap_dsp.rx_count == 1U && cap_dsp.last_len == sizeof(ping));
	assert(memcmp(cap_dsp.last, ping, sizeof(ping)) == 0);
	(void)ch_dsp;

	/* QRTR Service Locator response for Wuji sensor_pd / audio_pd (instance 74) */
	static const char *const kAud[] = { "avs/audio", NULL };
	static const QcomPdDomain kDom[] = {
		{ "msm/adsp/sensor_pd", 74U, NULL },
		{ "msm/adsp/audio_pd",  74U, kAud },
	};
	/* QMI GET_DOMAIN_LIST request for "tms/servreg" */
	uint8_t sl_req[7 + 3 + 11];
	sl_req[0] = QCOM_QMI_REQUEST;
	wr16_le(sl_req + 1U, 1U);
	wr16_le(sl_req + 3U, QCOM_SERVLOC_GET_DOMAIN_LIST);
	wr16_le(sl_req + 5U, 14U);
	sl_req[7] = 0x01U;
	wr16_le(sl_req + 8U, 11U);
	memcpy(sl_req + 10U, "tms/servreg", 11U);
	uint8_t sl_ans[256];
	uint32_t sl_len = qcom_servloc_answer(kDom, 2U, sl_req, sizeof(sl_req), sl_ans, sizeof(sl_ans));
	assert(sl_len > QCOM_QMI_HEADER);
	QcomQmiMessage qm;
	assert(qcom_qmi_parse(sl_ans, sl_len, &qm) == 0 && qm.type == QCOM_QMI_RESPONSE);
	uint32_t list_sz = 0U;
	const uint8_t *list = qcom_qmi_tlv(&qm, 0x12U, &list_sz);
	assert(list != NULL && list[0] == 2U);

	/* QRTR client port (service=0, port=2) routing & RESUME_TX {local_node, dst_port} check */
	struct qrtr_tx_cap qtx;
	struct qrtr_rx_cap qrx;
	memset(&qtx, 0, sizeof(qtx));
	memset(&qrx, 0, sizeof(qrx));
	QcomQrtr qr;
	qcom_qrtr_init(&qr, 1U, qrtr_cap_send, &qtx);
	assert(qcom_qrtr_add_service(&qr, 0U, 0U, 2U, qrtr_cap_rx, &qrx) == 0);
	uint8_t qin[40];
	memset(qin, 0, sizeof(qin));
	wr32_le(qin + 0U, 1U);                 /* version */
	wr32_le(qin + 4U, QCOM_QRTR_DATA);    /* type */
	wr32_le(qin + 8U, 5U);                 /* src_node */
	wr32_le(qin + 12U, 20U);               /* src_port */
	wr32_le(qin + 16U, 1U);                /* confirm_rx */
	wr32_le(qin + 20U, 4U);                /* size */
	wr32_le(qin + 24U, 1U);                /* dst_node */
	wr32_le(qin + 28U, 2U);                /* dst_port (client port, service=0) */
	assert(qcom_qrtr_receive(&qr, qin, 36U) == 0);
	assert(qrx.calls == 1U && qrx.port == 2U && qrx.node == 5U && qrx.from == 20U && qrx.len == 4U);
	assert(qtx.count == 1U);
	assert(rd32_le(qtx.pkt + 4U) == QCOM_QRTR_RESUME_TX);
	assert(rd32_le(qtx.pkt + QCOM_QRTR_HEADER + 4U) == 1U); /* local_node */
	assert(rd32_le(qtx.pkt + QCOM_QRTR_HEADER + 8U) == 2U); /* dst_port */

	free(smem_mem);
	printf("[PASS] Qcom SMEM, SMP2P, AOSS QMP, RPMh TCS 1, GLINK loopback, QRTR SERVLOC\n");
}

/* ========================================================================= */
/* 4. APPS SMMU 0x15000000 Planner, Conflict Guard & TLBIASID Invariant      */
/* ========================================================================= */
struct mock_smmu {
	uint32_t *regs;
	uint32_t  words;
	uint32_t  tlbiasid_writes;
	uint32_t  tlbsync_writes;
	uint32_t  tlbiall_writes;
	uint32_t  s2cr_before_smr_ok;
	uint8_t   s2cr_written[128];
};

static uint32_t
msmmu_rd(void *ctx, uint32_t off)
{
	struct mock_smmu *m = (struct mock_smmu *)ctx;
	assert((off & 3U) == 0U && (off >> 2) < m->words);
	return m->regs[off >> 2];
}

static void
msmmu_wr(void *ctx, uint32_t off, uint32_t val)
{
	struct mock_smmu *m = (struct mock_smmu *)ctx;
	assert((off & 3U) == 0U && (off >> 2) < m->words);
	m->regs[off >> 2] = val;
	if (off >= 0xC00U && off < 0xE00U) {
		m->s2cr_written[(off - 0xC00U) >> 2] = 1U;
	}
	if (off >= 0x800U && off < 0xA00U) {
		uint32_t slot = (off - 0x800U) >> 2;
		if (m->s2cr_written[slot]) m->s2cr_before_smr_ok++;
	}
	/* Detect CB-relative TLB register writes */
	const uint32_t cb_reg = off & 0xFFFU;
	if (off >= 0x40000U) {
		if (cb_reg == WUJI_SMMU_CB_TLBIASID) m->tlbiasid_writes++;
		if (cb_reg == WUJI_SMMU_CB_TLBSYNC)  m->tlbsync_writes++;
		if (cb_reg == 0x618U /* CB_TLBIALL */) m->tlbiall_writes++;
	}
}

static void
test_sensors_smmu(void)
{
	struct mock_smmu m;
	memset(&m, 0, sizeof(m));
	m.words = (WUJI_SMMU_MAP_SIZE) / 4U;
	m.regs  = (uint32_t *)calloc(m.words, sizeof(uint32_t));
	assert(m.regs != NULL);

	/* 64 SMRs, 80 CBs, 4 KiB pages, num_pages = 64 (0x40000 bytes before CB0) */
	m.regs[WUJI_SMMU_GR0_IDR0 >> 2] = 64U;
	m.regs[WUJI_SMMU_GR0_IDR1 >> 2] = (5U << 28) | 80U; /* 1 << (5+1) = 64 pages */

	/* Active drivers: UFS SMR0->CB0, USB SMR1->CB1, Wi-Fi SMR16(0x1400/mask 1)->CB76,
	 * DPU SMR17(0x800)->CB78, UEFI bypass CB79 (ncb-1) */
	m.regs[WUJI_SMMU_GR0_SMR(0) >> 2]  = (1U << 31) | 0x0000U;
	m.regs[WUJI_SMMU_GR0_S2CR(0) >> 2] = 0U;
	m.regs[WUJI_SMMU_GR0_SMR(1) >> 2]  = (1U << 31) | 0x0040U;
	m.regs[WUJI_SMMU_GR0_S2CR(1) >> 2] = 1U;
	m.regs[WUJI_SMMU_GR0_SMR(16) >> 2]  = (1U << 31) | (1U << 16) | 0x1400U;
	m.regs[WUJI_SMMU_GR0_S2CR(16) >> 2] = 76U;
	m.regs[WUJI_SMMU_GR0_SMR(17) >> 2]  = (1U << 31) | 0x0800U;
	m.regs[WUJI_SMMU_GR0_S2CR(17) >> 2] = 78U;
	/* Active SCTLR on CB0, CB78, CBAR on CB76; stale non-zero CBAR on UNUSED CB77 must NOT block allocation! */
	m.regs[((64U + 0U) * 4096U) >> 2]  = 1U;
	m.regs[((64U + 78U) * 4096U) >> 2] = 1U;
	m.regs[(4096U + WUJI_SMMU_GR1_CBAR(76)) >> 2] = 0x10000U;
	m.regs[(4096U + WUJI_SMMU_GR1_CBAR(77)) >> 2] = 0x10000U;

	struct wuji_sns_smmu_io io = { &m, msmmu_rd, msmmu_wr, NULL };
	struct wuji_sns_smmu_plan plan;
	assert(wuji_sns_smmu_plan(&io, &plan) == WUJI_SNS_SMMU_OK);
	/* Must skip CB79 (ncb-1), CB78 (DPU), CB76 (Wi-Fi) -> picks CB77! */
	assert(plan.cb == 77U);
	assert(plan.asid == 3U);
	assert(plan.smr_slots[0] == 18U && plan.smr_slots[3] == 21U);
	assert(plan.sids[0] == 0x1006U && plan.sids[1] == 0x1046U &&
	       plan.sids[2] == 0x1066U && plan.sids[3] == 0x1086U);

	/* Build 3-level 4K Stage-1 page tables & commit */
	uint64_t l1[512], l2[512], l3[512];
	assert(wuji_sns_smmu_build_pt(l1, 0x88000000ULL, l2, 0x88001000ULL,
	                              l3, 0x88002000ULL, 0x90000000ULL, WUJI_SNS_IOVA_SIZE) == WUJI_SNS_SMMU_OK);
	assert((l1[0] & 0xFFFULL) == 3ULL && (l1[0] & ~0xFFFULL) == 0x88001000ULL);
	assert((l2[128] & 0xFFFULL) == 3ULL && (l2[128] & ~0xFFFULL) == 0x88002000ULL);
	assert((l3[0] & 0x0000FFFFFFFFF000ULL) == 0x90000000ULL);
	assert((l3[511] & 0x0000FFFFFFFFF000ULL) == 0x901FF000ULL);

	assert(wuji_sns_smmu_commit(&io, &plan, 0x88000000ULL) == WUJI_SNS_SMMU_OK);
	assert(m.regs[(plan.gr1_off + WUJI_SMMU_GR1_CBAR(plan.cb)) >> 2] ==
	       ((1U << 16) | (0xFU << 12) | (3U << 8) | ((plan.cb + 1U) & 0xFFU)));
	assert(m.regs[(plan.cb_off + WUJI_SMMU_CB_TCR2) >> 2] == ((2U << 0) | (7U << 15)));
	assert(m.tlbiasid_writes == 1U && m.tlbsync_writes == 1U);
	assert(m.tlbiall_writes == 0U); /* STRICT SM8850 QSMMU-v500 INVARIANT! */
	assert(m.s2cr_before_smr_ok == 4U);

	/* Conflict detection: re-planning now that our 4 SIDs are installed MUST fail CONFLICT! */
	struct wuji_sns_smmu_plan plan2;
	assert(wuji_sns_smmu_plan(&io, &plan2) == WUJI_SNS_SMMU_ERR_CONFLICT);

	free(m.regs);
	printf("[PASS] APPS SMMU {0x1006,0x1046,0x1066,0x1086} planner, CB77, TLBIASID-only, 2-phase commit\n");
}

/* ========================================================================= */
/* 5. SM8850 FastRPC (SID_POS=56, CB_SID=6, PD=2) + SSCPACK1 + apps_std      */
/* ========================================================================= */
struct mock_frpc_dsp {
	uint8_t                *arena;
	struct wuji_fastrpc_msg last_msg;
	uint32_t                call_count;
	bool                    reject_listener1;
	bool                    reject_remotectl1;
	bool                    fail_reg_invoke;
	uint32_t                close_calls;
	char                    last_open_uri[160];
};

static int
mock_frpc_xchg(void *ctx, const struct wuji_fastrpc_msg *msg, int32_t *dsp_retval)
{
	struct mock_frpc_dsp *d = (struct mock_frpc_dsp *)ctx;
	d->last_msg = *msg;
	d->call_count++;
	/* Verify SM8850 PD_SENSORS = 2 in ctx low 6 bits (frpc-adsprpc.ko 0xbb18..0xbb3c + 0xd23c..0xd258) */
	assert((msg->ctx & 0x3FULL) == WUJI_FASTRPC_PD_SENSORS);
	assert(((msg->ctx >> 6) & 0x3FFULL) == 1ULL);
	/* CRITICAL (frpc-adsprpc.ko 0xc584, 0xd260): ALWAYS pass 4 KiB metadata page even when nbufs == 0! */
	assert(msg->addr == wuji_fastrpc_dsp_addr(WUJI_SNS_IOVA_BASE));
	assert(msg->size == WUJI_FRPC_META_PAGE_SZ);
	assert((msg->addr >> 56) == WUJI_FASTRPC_CB_SID);
	assert((msg->addr & 0xFFFFFFFFULL) == WUJI_SNS_IOVA_BASE);

	const uint32_t nin  = WUJI_FRPC_SCALARS_INBUFS(msg->sc);
	const uint32_t nout = WUJI_FRPC_SCALARS_OUTBUFS(msg->sc);
	const uint32_t nbufs = nin + nout;
	if (nbufs == 0U) {
		/* Verify full 4 KiB metadata page is zeroed before glink_send! */
		for (uint32_t z = 0U; z < WUJI_FRPC_META_PAGE_SZ; ++z) {
			assert(d->arena[z] == 0U);
		}
	} else {
		const struct wuji_fastrpc_remote_buf *rpra = (const struct wuji_fastrpc_remote_buf *)d->arena;
		const struct wuji_fastrpc_phy_page *pages = (const struct wuji_fastrpc_phy_page *)(
			d->arena + nbufs * sizeof(struct wuji_fastrpc_remote_buf) +
			nbufs * sizeof(struct wuji_fastrpc_invoke_buf));
		for (uint32_t i = 0U; i < nbufs; ++i) {
			/* rpra[i].pv MUST be plain 32-bit IOVA (top 32 bits == 0)! */
			assert((rpra[i].pv >> 32) == 0ULL);
			if (rpra[i].len > 0ULL) {
				/* pages[i].addr MUST carry SID=6 @ bit 56! */
				assert((pages[i].addr >> 56) == WUJI_FASTRPC_CB_SID);
				assert((pages[i].addr & 0xFFFFFFFFULL) == rpra[i].pv);
			}
		}
		/* Mock remotectl1_open1 (hdl=8, sc=0x02020200) -> handle 0x77 */
		if (msg->handle == WUJI_FRPC_HDL_REMOTECTL1 && msg->sc == WUJI_FRPC_SC_REMOTECTL1_OPEN1) {
			if (d->reject_remotectl1) {
				*dsp_retval = 39; /* AEE_ENOSUCH */
				return 0;
			}
			uint32_t in1_off = (uint32_t)(rpra[1].pv - WUJI_SNS_IOVA_BASE);
			size_t copy_n = (rpra[1].len < sizeof(d->last_open_uri)) ? (size_t)rpra[1].len : (sizeof(d->last_open_uri) - 1U);
			memcpy(d->last_open_uri, d->arena + in1_off, copy_n);
			d->last_open_uri[copy_n] = '\0';
			uint32_t out0_off = (uint32_t)(rpra[2].pv - WUJI_SNS_IOVA_BASE);
			wr32_le(d->arena + out0_off + 0U, 0x77U);
			wr32_le(d->arena + out0_off + 4U, 0U);
		}
		/* Mock remotectl_open (hdl=0, sc=0x00020200) -> handle 0x42 */
		if (msg->handle == WUJI_FASTRPC_HDL_REMOTECTL && msg->sc == WUJI_FRPC_SC_REMOTECTL_OPEN) {
			uint32_t in1_off = (uint32_t)(rpra[1].pv - WUJI_SNS_IOVA_BASE);
			size_t copy_n = (rpra[1].len < sizeof(d->last_open_uri)) ? (size_t)rpra[1].len : (sizeof(d->last_open_uri) - 1U);
			memcpy(d->last_open_uri, d->arena + in1_off, copy_n);
			d->last_open_uri[copy_n] = '\0';
			uint32_t out0_off = (uint32_t)(rpra[2].pv - WUJI_SNS_IOVA_BASE);
			wr32_le(d->arena + out0_off + 0U, 0x42U);
			wr32_le(d->arena + out0_off + 4U, 0U);
		}
		/* Track remotectl[1]_close calls */
		if ((msg->handle == WUJI_FASTRPC_HDL_REMOTECTL && msg->sc == WUJI_FRPC_SC_REMOTECTL_CLOSE) ||
		    (msg->handle == WUJI_FRPC_HDL_REMOTECTL1 && msg->sc == WUJI_FRPC_SC_REMOTECTL1_CLOSE1)) {
			d->close_calls++;
		}
	}

	if (msg->handle == WUJI_FRPC_HDL_LISTENER1 && msg->sc == WUJI_FRPC_SC_LISTENER1_INIT2 && d->reject_listener1) {
		*dsp_retval = 20; /* AEE_EUNSUPPORTED */
		return 0;
	}
	if (d->fail_reg_invoke &&
	    ((msg->handle == 0x77U && msg->sc == WUJI_FRPC_SC_DEF_LISTENER1_REG) ||
	     (msg->handle == 0x42U && msg->sc == WUJI_FRPC_SC_DEF_LISTENER_RG))) {
		*dsp_retval = 1; /* AEE_EFAILED */
		return 0;
	}
	*dsp_retval = 0;
	return 0;
}

static void
test_fastrpc_and_sscpack(void)
{
	assert(wuji_fastrpc_dsp_addr(0x10000000U) == 0x0600000010000000ULL);
	assert(wuji_fastrpc_make_ctx(1ULL) == 0x00010042ULL);
	assert(wuji_fastrpc_make_ctx(2ULL) == 0x00020042ULL);
	assert((wuji_fastrpc_make_ctx(99ULL) & 0x3FULL) == WUJI_FASTRPC_PD_SENSORS);
	assert(wuji_fastrpc_ctx_matches(0x00010042ULL, 0x00010042ULL));
	assert(wuji_fastrpc_ctx_matches(0x00010040ULL, 0x00010042ULL));
	assert(!wuji_fastrpc_ctx_matches(0x00020042ULL, 0x00010042ULL));

	/* Verify 24B fastrpc_invoke_rspv2 early-wakeup hint detection */
	uint8_t rsp_raw[24];
	memset(rsp_raw, 0, sizeof(rsp_raw));
	wr32_le(rsp_raw + 0U, 0x00010042U);
	wr32_le(rsp_raw + 4U, 0U);
	wr32_le(rsp_raw + 8U, 0U);
	wr32_le(rsp_raw + 12U, 1U); /* rsp_flags = FASTRPC_EARLY_WAKEUP_INDICATION */
	wr32_le(rsp_raw + 16U, 500U);
	wr32_le(rsp_raw + 20U, 2U); /* version = 2 */
	struct wuji_fastrpc_rsp rsp_chk;
	assert(wuji_fastrpc_parse_rsp(rsp_raw, sizeof(rsp_raw), &rsp_chk) == 0);
	assert(rsp_chk.is_early_wakeup);
	wr32_le(rsp_raw + 12U, 0U); /* normal completion */
	assert(wuji_fastrpc_parse_rsp(rsp_raw, sizeof(rsp_raw), &rsp_chk) == 0);
	assert(!rsp_chk.is_early_wakeup && rsp_chk.version == 2U);

	/* Build a synthetic SSCPACK1 buffer with 2 files */
	const char *p0 = "/mnt/vendor/persist/sensors/test.txt";
	const char *d0 = "hello\nworld\n";
	const char *p1 = "/vendor/dsp/adsp/sns_tppe.so";
	const char *d1 = "\x7f""ELF_MOCK_SNS";
	uint8_t pack[1024];
	memset(pack, 0, sizeof(pack));
	memcpy(pack, "SSCPACK1", 8U);
	wr32_le(pack + 8U, 1U);
	wr32_le(pack + 12U, 2U);
	uint32_t po0 = 16U + 32U;
	uint32_t po1 = po0 + (uint32_t)strlen(p0) + 1U;
	uint32_t do0 = 256U;
	uint32_t do1 = 320U;
	wr32_le(pack + 16U + 0U, po0); wr32_le(pack + 16U + 4U, (uint32_t)strlen(p0));
	wr32_le(pack + 16U + 8U, do0); wr32_le(pack + 16U + 12U, (uint32_t)strlen(d0));
	wr32_le(pack + 32U + 0U, po1); wr32_le(pack + 32U + 4U, (uint32_t)strlen(p1));
	wr32_le(pack + 32U + 8U, do1); wr32_le(pack + 32U + 12U, (uint32_t)strlen(d1));
	memcpy(pack + po0, p0, strlen(p0) + 1U);
	memcpy(pack + po1, p1, strlen(p1) + 1U);
	memcpy(pack + do0, d0, strlen(d0));
	memcpy(pack + do1, d1, strlen(d1));

	uint8_t *overlay_pool = (uint8_t *)calloc(1U, WUJI_SSCPACK_OVERLAY_POOL_SZ);
	uint8_t *arena = (uint8_t *)calloc(1U, WUJI_SNS_IOVA_SIZE);
	assert(overlay_pool && arena);

	struct wuji_sscfs *fs = (struct wuji_sscfs *)calloc(1U, sizeof(*fs));
	assert(fs != NULL);
	assert(wuji_sscfs_init(fs, pack, sizeof(pack), overlay_pool, WUJI_SSCPACK_OVERLAY_POOL_SZ) == 0);

	struct mock_frpc_dsp mdsp;
	memset(&mdsp, 0, sizeof(mdsp));
	mdsp.arena = arena;
	struct wuji_fastrpc rpc;
	assert(wuji_fastrpc_init(&rpc, arena, WUJI_SNS_IOVA_BASE, WUJI_SNS_IOVA_SIZE,
	                         mock_frpc_xchg, &mdsp, fs) == 0);

	/* Forward startup sequence matching stock frpc-adsprpc.ko + libsdsprpc.so order */
	int32_t rv = -1;
	assert(wuji_fastrpc_init_attach(&rpc, &rv) == 0 && rv == 0);
	/* Binary-verified stock frpc-adsprpc.ko INIT_ATTACH wire check:
	 * handle=1, sc=0x00010000 (nin=1), pid=0, size=4096, arg0=4-byte LE tgid(1000)! */
	assert(mdsp.last_msg.handle == WUJI_FASTRPC_HDL_INIT);
	assert(mdsp.last_msg.sc == WUJI_FRPC_SC_INIT_ATTACH && mdsp.last_msg.sc == 0x00010000U);
	assert(mdsp.last_msg.pid == 0 && mdsp.last_msg.tid == WUJI_FASTRPC_CLIENT_ID);
	assert(mdsp.last_msg.addr == wuji_fastrpc_dsp_addr(WUJI_SNS_IOVA_BASE));
	assert(mdsp.last_msg.size == WUJI_FRPC_META_PAGE_SZ);
	assert(rd32_le(arena + WUJI_FRPC_ARGS_OFF) == (uint32_t)WUJI_FASTRPC_CLIENT_ID);

	/* Path A: Primary multidomain adsp_listener1 (hdl=7) + remotectl1 (hdl=8) */
	memset(arena, 0xAA, WUJI_FRPC_META_PAGE_SZ); /* Dirty metadata page to prove zeroing */
	assert(wuji_fastrpc_listener_init2(&rpc, &rv) == 0 && rv == 0);
	assert(rpc.use_listener1 == true);
	assert(mdsp.last_msg.pid == WUJI_FASTRPC_CLIENT_ID);
	assert(mdsp.last_msg.handle == WUJI_FRPC_HDL_LISTENER1 && mdsp.last_msg.handle == 7U);
	assert(mdsp.last_msg.sc == WUJI_FRPC_SC_LISTENER1_INIT2 && mdsp.last_msg.sc == 0x05000000U);
	assert(mdsp.last_msg.addr == wuji_fastrpc_dsp_addr(WUJI_SNS_IOVA_BASE));
	assert(mdsp.last_msg.size == 4096ULL);

	memset(arena, 0xBB, WUJI_FRPC_META_PAGE_SZ);
	assert(wuji_fastrpc_register_default_listener(&rpc, &rv) == 0 && rv == 0);
	assert(strcmp(mdsp.last_open_uri,
	              "file:///libadsp_default_listener1_skel.so?adsp_default_listener1_skel_handle_invoke&_modver=1.0") == 0);
	assert(rpc.def_listener_hdl == 0x77U);
	assert(mdsp.close_calls == 0U); /* CRITICAL: def_listener_hdl MUST NOT be closed! */
	assert(mdsp.last_msg.handle == 0x77U);
	assert(mdsp.last_msg.sc == WUJI_FRPC_SC_DEF_LISTENER1_REG && mdsp.last_msg.sc == 0x02000000U);
	assert(mdsp.last_msg.addr == wuji_fastrpc_dsp_addr(WUJI_SNS_IOVA_BASE));
	assert(mdsp.last_msg.size == 4096ULL);

	/* Verify adsp_listener1_next2 & get_in_bufs2 dispatch to hdl=7 */
	uint32_t n_ctx = 0U, n_hdl = 0U, n_sc = 0U, n_inlen = 0U, g_req = 0U;
	uint8_t tmp_in[64];
	assert(wuji_fastrpc_listener_next2(&rpc, 0U, -1, NULL, 0U,
	                                   &n_ctx, &n_hdl, &n_sc, tmp_in, sizeof(tmp_in), &n_inlen, &rv) == 0 && rv == 0);
	assert(mdsp.last_msg.handle == WUJI_FRPC_HDL_LISTENER1 && mdsp.last_msg.sc == WUJI_FRPC_SC_LISTENER1_NEXT2);
	assert(wuji_fastrpc_listener_get_in_bufs2(&rpc, 1U, 0U, tmp_in, sizeof(tmp_in), &g_req, &rv) == 0 && rv == 0);
	assert(mdsp.last_msg.handle == WUJI_FRPC_HDL_LISTENER1 && mdsp.last_msg.sc == WUJI_FRPC_SC_LISTENER1_GETIN2);

	/* Path B: Legacy adsp_listener (hdl=3) + remotectl (hdl=0) fallback */
	struct mock_frpc_dsp mdsp_leg;
	memset(&mdsp_leg, 0, sizeof(mdsp_leg));
	mdsp_leg.arena = arena;
	mdsp_leg.reject_listener1 = true;
	mdsp_leg.reject_remotectl1 = true;
	struct wuji_fastrpc rpc_leg;
	assert(wuji_fastrpc_init(&rpc_leg, arena, WUJI_SNS_IOVA_BASE, WUJI_SNS_IOVA_SIZE,
	                         mock_frpc_xchg, &mdsp_leg, fs) == 0);
	memset(arena, 0xCC, WUJI_FRPC_META_PAGE_SZ);
	assert(wuji_fastrpc_listener_init2(&rpc_leg, &rv) == 0 && rv == 0);
	assert(rpc_leg.use_listener1 == false);
	assert(mdsp_leg.last_msg.handle == WUJI_FASTRPC_HDL_LISTENER && mdsp_leg.last_msg.handle == 3U);
	assert(mdsp_leg.last_msg.sc == WUJI_FRPC_SC_LISTENER_INIT2 && mdsp_leg.last_msg.sc == 0x03000000U);
	assert(mdsp_leg.last_msg.addr == wuji_fastrpc_dsp_addr(WUJI_SNS_IOVA_BASE));
	assert(mdsp_leg.last_msg.size == 4096ULL);

	memset(arena, 0xDD, WUJI_FRPC_META_PAGE_SZ);
	assert(wuji_fastrpc_register_default_listener(&rpc_leg, &rv) == 0 && rv == 0);
	assert(strcmp(mdsp_leg.last_open_uri, "adsp_default_listener") == 0);
	assert(rpc_leg.def_listener_hdl == 0x42U);
	assert(mdsp_leg.close_calls == 0U); /* CRITICAL: legacy def_listener_hdl MUST NOT be closed! */
	assert(mdsp_leg.last_msg.handle == 0x42U);
	assert(mdsp_leg.last_msg.sc == WUJI_FRPC_SC_DEF_LISTENER_RG && mdsp_leg.last_msg.sc == 0x00000000U);
	assert(mdsp_leg.last_msg.addr == wuji_fastrpc_dsp_addr(WUJI_SNS_IOVA_BASE));
	assert(mdsp_leg.last_msg.size == 4096ULL);

	assert(wuji_fastrpc_listener_next2(&rpc_leg, 0U, -1, NULL, 0U,
	                                   &n_ctx, &n_hdl, &n_sc, tmp_in, sizeof(tmp_in), &n_inlen, &rv) == 0 && rv == 0);
	assert(mdsp_leg.last_msg.handle == WUJI_FASTRPC_HDL_LISTENER && mdsp_leg.last_msg.sc == WUJI_FRPC_SC_LISTENER_NEXT2);
	assert(wuji_fastrpc_listener_get_in_bufs2(&rpc_leg, 1U, 0U, tmp_in, sizeof(tmp_in), &g_req, &rv) == 0 && rv == 0);
	assert(mdsp_leg.last_msg.handle == WUJI_FASTRPC_HDL_LISTENER && mdsp_leg.last_msg.sc == WUJI_FRPC_SC_LISTENER_GETIN2);

	/* Path C: Register invoke failure closes opened handles cleanly */
	struct mock_frpc_dsp mdsp_err;
	memset(&mdsp_err, 0, sizeof(mdsp_err));
	mdsp_err.arena = arena;
	mdsp_err.fail_reg_invoke = true;
	struct wuji_fastrpc rpc_err;
	assert(wuji_fastrpc_init(&rpc_err, arena, WUJI_SNS_IOVA_BASE, WUJI_SNS_IOVA_SIZE,
	                         mock_frpc_xchg, &mdsp_err, fs) == 0);
	assert(wuji_fastrpc_register_default_listener(&rpc_err, &rv) == 0 && rv != 0);
	assert(rpc_err.def_listener_hdl == 0U);
	assert(mdsp_err.close_calls == 2U); /* Closed both remotectl1 and legacy remotectl handles on error */

	/* Reverse-RPC: remotectl_open("apps_std") -> handle=1 (8-byte aligned adsp_listener_next2 format!) */
	uint8_t inb[1024], outb[1024];
	uint32_t inlen = 0U, outlen = 0U;
	uint8_t r_in0[8]; wr32_le(r_in0, 9U); wr32_le(r_in0 + 4U, 128U);
	struct wuji_fastrpc_buf rb[2] = { { r_in0, 8U }, { (void *)"apps_std", 9U } };
	uint32_t rout_lens[2] = { 8U, 128U };
	assert(wuji_fastrpc_pack_bufs(rb, 2U, rout_lens, 2U, inb, sizeof(inb), &inlen) == 0);
	assert(wuji_fastrpc_dispatch_reverse(&rpc, 0U, WUJI_FRPC_SC_REMOTECTL_OPEN,
	                                     inb, inlen, outb, sizeof(outb), &outlen) == 0);
	assert(rd32_le(outb + 0U) == 8U && rd32_le(outb + 8U) == WUJI_FASTRPC_HDL_APPS_STD);
	assert(rd32_le(outb + 16U) == 128U && outlen == 24U + 128U);

	/* Reverse-RPC: apps_std fopen_with_env("ADSP_LIBRARY_PATH", ";", "sns_tppe.so", "rb") */
	uint8_t fwe0[16];
	wr32_le(fwe0 + 0U, 18U); wr32_le(fwe0 + 4U, 2U); wr32_le(fwe0 + 8U, 12U); wr32_le(fwe0 + 12U, 3U);
	struct wuji_fastrpc_buf fweb[5] = {
		{ fwe0, 16U }, { (void *)"ADSP_LIBRARY_PATH", 18U }, { (void *)";", 2U },
		{ (void *)"sns_tppe.so", 12U }, { (void *)"rb", 3U }
	};
	uint32_t fwe_ol[1] = { 4U };
	assert(wuji_fastrpc_pack_bufs(fweb, 5U, fwe_ol, 1U, inb, sizeof(inb), &inlen) == 0);
	assert(wuji_fastrpc_dispatch_reverse(&rpc, 1U, WUJI_FRPC_SCALARS_MAKE(19U, 5U, 1U),
	                                     inb, inlen, outb, sizeof(outb), &outlen) == 0);
	assert(rd32_le(outb + 0U) == 4U && outlen == 12U);
	uint32_t fd = rd32_le(outb + 8U);
	assert(fd >= 1U);

	/* Reverse-RPC: apps_std fread -> "\x7fELF_MOCK_SNS" (preserves full out_len[1]=64, 8B aligned @ +24) */
	uint8_t fr0[8]; wr32_le(fr0, fd); wr32_le(fr0 + 4U, 64U);
	struct wuji_fastrpc_buf frb[1] = { { fr0, 8U } };
	uint32_t fr_ol[2] = { 8U, 64U };
	assert(wuji_fastrpc_pack_bufs(frb, 1U, fr_ol, 2U, inb, sizeof(inb), &inlen) == 0);
	assert(wuji_fastrpc_dispatch_reverse(&rpc, 1U, WUJI_FRPC_SCALARS_MAKE(4U, 1U, 2U),
	                                     inb, inlen, outb, sizeof(outb), &outlen) == 0);
	assert(rd32_le(outb + 0U) == 8U && rd32_le(outb + 8U) == (uint32_t)strlen(d1));
	assert(rd32_le(outb + 16U) == 64U && outlen == 24U + 64U);
	assert(memcmp(outb + 24U, d1, strlen(d1)) == 0);

	/* Reverse-RPC: apps_std feof -> 1 now that fd reached EOF */
	uint8_t eof0[4]; wr32_le(eof0, fd);
	struct wuji_fastrpc_buf eofb[1] = { { eof0, 4U } };
	uint32_t eof_ol[1] = { 4U };
	assert(wuji_fastrpc_pack_bufs(eofb, 1U, eof_ol, 1U, inb, sizeof(inb), &inlen) == 0);
	assert(wuji_fastrpc_dispatch_reverse(&rpc, 1U, WUJI_FRPC_SCALARS_MAKE(12U, 1U, 1U),
	                                     inb, inlen, outb, sizeof(outb), &outlen) == 0);
	assert(rd32_le(outb + 8U) == 1U);

	/* Reverse-RPC: apps_std fileExists (1-byte out @ +8) + extended M31 stat (96-byte out @ +8) */
	uint8_t fe0[4]; wr32_le(fe0, (uint32_t)strlen(p0) + 1U);
	struct wuji_fastrpc_buf feb[2] = { { fe0, 4U }, { (void *)p0, (uint32_t)strlen(p0) + 1U } };
	uint32_t fe_ol[1] = { 1U };
	assert(wuji_fastrpc_pack_bufs(feb, 2U, fe_ol, 1U, inb, sizeof(inb), &inlen) == 0);
	assert(wuji_fastrpc_dispatch_reverse(&rpc, 1U, WUJI_FRPC_SCALARS_MAKE(22U, 2U, 1U),
	                                     inb, inlen, outb, sizeof(outb), &outlen) == 0);
	assert(rd32_le(outb + 0U) == 1U && outb[8] == 1U && outlen == 9U);

	uint8_t st0[8]; wr32_le(st0 + 0U, 0x1FU); wr32_le(st0 + 4U, (uint32_t)strlen(p0) + 1U);
	struct wuji_fastrpc_buf stb[2] = { { st0, 8U }, { (void *)p0, (uint32_t)strlen(p0) + 1U } };
	uint32_t st_ol[1] = { 96U };
	assert(wuji_fastrpc_pack_bufs(stb, 2U, st_ol, 1U, inb, sizeof(inb), &inlen) == 0);
	assert(wuji_fastrpc_dispatch_reverse(&rpc, 1U, WUJI_FRPC_SCALARS_MAKE(31U, 2U, 1U),
	                                     inb, inlen, outb, sizeof(outb), &outlen) == 0);
	assert(rd32_le(outb + 0U) == 96U && outlen == 104U);
	assert(rd32_le(outb + 8U + 24U) == 0100644U && rd32_le(outb + 8U + 28U) == 1U);
	assert(rd64_le(outb + 8U + 40U) == strlen(d0));

	/* Reverse-RPC: apps_std opendir + readdir (264B out @ +8, name @ +8+4=+12) + closedir */
	uint8_t od0[4]; wr32_le(od0, 28U);
	struct wuji_fastrpc_buf odb[2] = { { od0, 4U }, { (void *)"/mnt/vendor/persist/sensors", 28U } };
	uint32_t od_ol[1] = { 8U };
	assert(wuji_fastrpc_pack_bufs(odb, 2U, od_ol, 1U, inb, sizeof(inb), &inlen) == 0);
	assert(wuji_fastrpc_dispatch_reverse(&rpc, 1U, WUJI_FRPC_SCALARS_MAKE(26U, 2U, 1U),
	                                     inb, inlen, outb, sizeof(outb), &outlen) == 0);
	uint64_t dh = rd64_le(outb + 8U);
	assert(dh >= 1ULL);
	uint8_t rd0[8]; wr32_le(rd0, (uint32_t)dh); wr32_le(rd0 + 4U, (uint32_t)(dh >> 32));
	struct wuji_fastrpc_buf rdb[1] = { { rd0, 8U } };
	uint32_t rd_ol[1] = { 264U };
	assert(wuji_fastrpc_pack_bufs(rdb, 1U, rd_ol, 1U, inb, sizeof(inb), &inlen) == 0);
	assert(wuji_fastrpc_dispatch_reverse(&rpc, 1U, WUJI_FRPC_SCALARS_MAKE(28U, 1U, 1U),
	                                     inb, inlen, outb, sizeof(outb), &outlen) == 0);
	assert(rd32_le(outb + 0U) == 264U && strcmp((const char *)(outb + 12U), "test.txt") == 0);

	/* Overlay write -> rename -> readback -> remove */
	uint32_t wfd = 0U, wrn = 0U, rdn = 0U;
	int32_t eof = 0;
	assert(wuji_sscfs_fopen(fs, "/mnt/vendor/persist/sensors/cal.tmp", "wb", &wfd) == 0);
	assert(wuji_sscfs_fwrite(fs, wfd, "cal=ok", 6U, &wrn, &eof) == 0 && wrn == 6U);
	assert(wuji_sscfs_fclose(fs, wfd) == 0);
	assert(wuji_sscfs_frename(fs, "/mnt/vendor/persist/sensors/cal.tmp", "/mnt/vendor/persist/sensors/cal.bin") == 0);
	assert(!wuji_sscfs_exists(fs, "/mnt/vendor/persist/sensors/cal.tmp", NULL, NULL));
	assert(wuji_sscfs_fopen(fs, "/mnt/vendor/persist/sensors/cal.bin", "rb", &wfd) == 0);
	char rchk[16] = { 0 };
	assert(wuji_sscfs_fread(fs, wfd, rchk, sizeof(rchk), &rdn, &eof) == 0 && rdn == 6U && strcmp(rchk, "cal=ok") == 0);
	assert(wuji_sscfs_fclose(fs, wfd) == 0);

	/* If real /tmp/wuji_test_pack.bin was built by build-wuji-sscpack.py, verify it end-to-end! */
	FILE *pfp = fopen("/tmp/wuji_test_pack.bin", "rb");
	if (pfp) {
		assert(fseek(pfp, 0, SEEK_END) == 0);
		long psz = ftell(pfp);
		assert(psz > 100000 && fseek(pfp, 0, SEEK_SET) == 0);
		uint8_t *real_pack = (uint8_t *)malloc((size_t)psz);
		assert(real_pack && fread(real_pack, 1U, (size_t)psz, pfp) == (size_t)psz);
		fclose(pfp);
		assert(wuji_sscfs_init(fs, real_pack, (size_t)psz, overlay_pool, WUJI_SSCPACK_OVERLAY_POOL_SZ) == 0);
		assert(fs->entry_count >= 450U);
		assert(wuji_sscfs_exists(fs, "/mnt/vendor/persist/sensors/sensors_list.txt", NULL, NULL));
		assert(wuji_sscfs_exists(fs, "/vendor/etc/sensors/sns_reg_config", NULL, NULL));
		assert(wuji_sscfs_exists(fs, "/vendor/dsp/adsp/sns_tppe.so", NULL, NULL));
		uint32_t sfd = 0U;
		assert(wuji_sscfs_fopen_with_env(fs, "ADSP_LIBRARY_PATH", ";", "sns_tppe.so", "rb", &sfd) == 0);
		uint64_t fl = 0ULL;
		assert(wuji_sscfs_flen(fs, sfd, &fl) == 0 && fl == 308856ULL);
		assert(wuji_sscfs_fclose(fs, sfd) == 0);
		free(real_pack);
		printf("[PASS] real stock Wuji SSCPACK1 archive (468 entries, sns_tppe.so=308856B) verified\n");
	}

	free(fs);
	free(arena);
	free(overlay_pool);
	printf("[PASS] SM8850 FastRPC (SID_POS=56, SID=6, PD=2) + SSCPACK1 + apps_std reverse-RPC\n");
}

/* ========================================================================= */
/* 6. QMI SNS (SVC 400) Protobuf + ST LSM6DSV Pure-Integer Math & Hysteresis */
/* ========================================================================= */
struct ind_capture {
	int                  suid_hits;
	char                 last_dtype[32];
	struct wuji_ssc_suid last_suid;
	int                  sample_hits;
	uint64_t             last_ts;
	uint32_t             last_data[3];
	uint32_t             last_status;
};

static void
cap_on_suid(void *ctx, const char *dtype, struct wuji_ssc_suid suid)
{
	struct ind_capture *c = (struct ind_capture *)ctx;
	c->suid_hits++;
	strncpy(c->last_dtype, dtype, sizeof(c->last_dtype) - 1U);
	c->last_dtype[sizeof(c->last_dtype) - 1U] = '\0';
	c->last_suid = suid;
}

static void
cap_on_sample(void *ctx, struct wuji_ssc_suid suid, uint64_t ts,
              const uint32_t data[3], uint32_t count, uint32_t status)
{
	(void)suid; (void)count;
	struct ind_capture *c = (struct ind_capture *)ctx;
	c->sample_hits++;
	c->last_ts = ts;
	c->last_data[0] = data[0];
	c->last_data[1] = data[1];
	c->last_data[2] = data[2];
	c->last_status = status;
}

static void
test_qmi_sns_and_imu_math(void)
{
	/* Verify integer -> IEEE-754 float32 conversion (zero FP instructions!) */
	assert(wuji_sns_u32_to_f32_bits(25U)  == 0x41C80000U);
	assert(wuji_sns_u32_to_f32_bits(50U)  == 0x42480000U);
	assert(wuji_sns_u32_to_f32_bits(100U) == 0x42C80000U);
	assert(wuji_sns_u32_to_f32_bits(1U)   == 0x3F800000U);

	/* Build QMI 0x20 SUID request and verify binary wire structure (SZ_IS_16 u16 array prefix) */
	uint8_t req[256];
	uint32_t rlen = wuji_ssc_build_suid_req(7U, "accel", true, true, req, sizeof(req));
	assert(rlen > QCOM_QMI_HEADER + 5U);
	assert(req[0] == QCOM_QMI_REQUEST && req[3] == 0x20U && req[7] == WUJI_QMI_SNS_TLV_REQ_PAYLOAD);
	size_t qmi_msg_len = (size_t)req[5] | ((size_t)req[6] << 8);
	size_t tlv_len     = (size_t)req[8] | ((size_t)req[9] << 8);
	size_t pb_len      = (size_t)req[10] | ((size_t)req[11] << 8);
	assert(rlen == QCOM_QMI_HEADER + qmi_msg_len);
	assert(qmi_msg_len == 3U + tlv_len);
	assert(tlv_len == 2U + pb_len);

	/* Verify sns_client_request_msg field 2 is fixed32 (wire tag 0x15) == 512! */
	const uint8_t *pb = req + 12U;
	struct wuji_pb_dec d;
	wuji_pb_dec_init(&d, pb, pb_len);
	struct wuji_pb_field f;
	bool saw_fixed32_msgid = false;
	while (wuji_pb_dec_next(&d, &f)) {
		if (f.field_num == 2U) {
			assert(f.wire_type == WUJI_PB_WT_FIXED32);
			assert(f.varint_val == WUJI_SSC_MSG_SUID_REQ);
			saw_fixed32_msgid = true;
		}
	}
	assert(saw_fixed32_msgid && !d.error);

	/* Build sensor config 25 Hz and disable req */
	struct wuji_ssc_suid acc_suid = { 0x1122334455667788ULL, 0x99AABBCCDDEEFF00ULL };
	assert(wuji_ssc_build_sensor_config(8U, acc_suid, 25U, WUJI_SSC_DELIVERY_NO_WAKEUP, req, sizeof(req)) > 20U);
	assert(wuji_ssc_build_disable_req(9U, acc_suid, req, sizeof(req)) > 20U);

	/* Build synthetic QMI 0x21 SUID_EVENT (768) + SENSOR_EVENT (1025) indication */
	uint8_t suid_pb[24];
	struct wuji_pb_enc es;
	wuji_pb_enc_init(&es, suid_pb, sizeof(suid_pb));
	wuji_pb_enc_fixed64(&es, 1U, acc_suid.lo);
	wuji_pb_enc_fixed64(&es, 2U, acc_suid.hi);

	uint8_t suid_ev[64];
	struct wuji_pb_enc e1;
	wuji_pb_enc_init(&e1, suid_ev, sizeof(suid_ev));
	wuji_pb_enc_string(&e1, 1U, "accel");
	wuji_pb_enc_bytes(&e1, 2U, suid_pb, es.pos);

	/* Upright Portrait Android m/s^2: (0.0, +9.80665, 0.0) -> f32 bits: 0x0, 0x411CE80A, 0x0 */
	uint8_t sens_ev[64];
	struct wuji_pb_enc e2;
	wuji_pb_enc_init(&e2, sens_ev, sizeof(sens_ev));
	wuji_pb_enc_fixed32(&e2, 1U, 0x00000000U);
	wuji_pb_enc_fixed32(&e2, 1U, 0x411CE80AU); /* +9.80665f */
	wuji_pb_enc_fixed32(&e2, 1U, 0x00000000U);
	wuji_pb_enc_varint(&e2, 2U, 3U); /* high accuracy */

	uint8_t ev_item1[96], ev_item2[96];
	struct wuji_pb_enc ei;
	wuji_pb_enc_init(&ei, ev_item1, sizeof(ev_item1));
	wuji_pb_enc_fixed32(&ei, 1U, WUJI_SSC_MSG_SUID_EVENT);
	wuji_pb_enc_fixed64(&ei, 2U, 123456ULL);
	wuji_pb_enc_bytes(&ei, 3U, suid_ev, e1.pos);
	size_t ev1_len = ei.pos;

	wuji_pb_enc_init(&ei, ev_item2, sizeof(ev_item2));
	wuji_pb_enc_fixed32(&ei, 1U, WUJI_SSC_MSG_SENSOR_EVENT);
	wuji_pb_enc_fixed64(&ei, 2U, 789012ULL);
	wuji_pb_enc_bytes(&ei, 3U, sens_ev, e2.pos);
	size_t ev2_len = ei.pos;

	/* Verify QMI 0x20 response parser (success, failure, optional client_id & sns_std_error) */
	uint8_t rsp[48];
	rsp[0] = QCOM_QMI_RESPONSE;
	wr16_le(rsp + 1U, 7U);
	wr16_le(rsp + 3U, WUJI_QMI_SNS_REQ_MSG_ID);
	wr16_le(rsp + 5U, 7U + 11U + 7U);
	rsp[7] = WUJI_QMI_SNS_TLV_RESP_RESULT; wr16_le(rsp + 8U, 4U);
	wr16_le(rsp + 10U, 1U); /* QMI_RESULT_FAILURE */
	wr16_le(rsp + 12U, 49U); /* QMI_ERR_MALFORMED_MSG */
	rsp[14] = WUJI_QMI_SNS_TLV_RESP_CLIENT_ID; wr16_le(rsp + 15U, 8U);
	for (unsigned b = 0U; b < 8U; ++b) rsp[17U + b] = (uint8_t)((0x0102030405060708ULL >> (8U * b)) & 0xFFU);
	rsp[25] = WUJI_QMI_SNS_TLV_RESP_SNS_ERR; wr16_le(rsp + 26U, 4U);
	wr16_le(rsp + 28U, 5U); wr16_le(rsp + 30U, 0U);
	struct wuji_ssc_qmi_resp qrsp;
	assert(wuji_ssc_parse_qmi_resp(rsp, 32U, &qrsp) == 1);
	assert(qrsp.txn == 7U && qrsp.msg_id == WUJI_QMI_SNS_REQ_MSG_ID);
	assert(qrsp.qmi_result == 1U && qrsp.qmi_error == 49U);
	assert(qrsp.has_client_id && qrsp.client_id == 0x0102030405060708ULL);
	assert(qrsp.has_sns_err && qrsp.sns_err == 5U);

	/* Build compliant QMI 0x21 Report Small indication:
	 *   TLV 0x01: u64 client_id (8B)
	 *   TLV 0x02: u16 payload_len (SZ_IS_16) + sns_client_event_msg protobuf */
	uint8_t ind[340];
	struct wuji_pb_enc em;
	wuji_pb_enc_init(&em, ind + 23U, sizeof(ind) - 23U);
	wuji_pb_enc_bytes(&em, 1U, suid_pb, es.pos);
	wuji_pb_enc_bytes(&em, 2U, ev_item1, ev1_len);
	wuji_pb_enc_bytes(&em, 2U, ev_item2, ev2_len);
	ind[0] = QCOM_QMI_INDICATION;
	wr16_le(ind + 1U, 1U);
	wr16_le(ind + 3U, WUJI_QMI_SNS_IND_MSG_ID);
	wr16_le(ind + 5U, (uint16_t)(11U + 5U + em.pos));
	ind[7] = WUJI_QMI_SNS_TLV_IND_CLIENT_ID;
	wr16_le(ind + 8U, 8U);
	for (unsigned b = 0U; b < 8U; ++b) ind[10U + b] = (uint8_t)(b + 1U);
	ind[18] = WUJI_QMI_SNS_TLV_IND_PAYLOAD;
	wr16_le(ind + 19U, (uint16_t)(2U + em.pos));
	wr16_le(ind + 21U, (uint16_t)em.pos);

	struct ind_capture cap;
	memset(&cap, 0, sizeof(cap));
	struct wuji_ssc_ind_cbs cbs = { cap_on_suid, cap_on_sample };
	assert(wuji_ssc_parse_qmi_ind(ind, (uint32_t)(23U + em.pos), &cbs, &cap) == 2);
	assert(cap.suid_hits == 1 && strcmp(cap.last_dtype, "accel") == 0);
	assert(wuji_ssc_suid_eq(cap.last_suid, acc_suid));
	assert(cap.sample_hits == 1 && cap.last_ts == 789012ULL && cap.last_status == 3U);

	/* Also accept QMI 0x0022 Report Large / Jumbo indication */
	wr16_le(ind + 3U, WUJI_QMI_SNS_JUMBO_IND_MSG_ID);
	memset(&cap, 0, sizeof(cap));
	assert(wuji_ssc_parse_qmi_ind(ind, (uint32_t)(23U + em.pos), &cbs, &cap) == 2);
	assert(cap.suid_hits == 1 && cap.sample_hits == 1);

	/* Reject malformed indication missing TLV 0x02 (e.g. legacy TLV 0x01-only) */
	uint8_t bad_ind[18];
	bad_ind[0] = QCOM_QMI_INDICATION;
	wr16_le(bad_ind + 1U, 1U);
	wr16_le(bad_ind + 3U, WUJI_QMI_SNS_IND_MSG_ID);
	wr16_le(bad_ind + 5U, 11U);
	bad_ind[7] = WUJI_QMI_SNS_TLV_IND_CLIENT_ID;
	wr16_le(bad_ind + 8U, 8U);
	memset(bad_ind + 10U, 0xAA, 8U);
	assert(wuji_ssc_parse_qmi_ind(bad_ind, sizeof(bad_ind), &cbs, &cap) == -3);

	/* Pure-integer ST LSM6DSV axis math across all 4 orientations */
	int32_t fx = 0, fy = 0, fz = 0;
	/* Upright Portrait: Android (0, +9.80665, 0) -> Apple (0, -65536, 0) */
	wuji_sns_transform_accel_fixed16(cap.last_data, 0U, &fx, &fy, &fz);
	assert(fx == 0 && fy >= -65538 && fy <= -65534 && fz == 0);
	assert(wuji_sns_fixed16_to_mg(fy) == -1000);

	/* Landscape Left: Android (+9.80665, 0, 0) -> Apple (-65536, 0, 0) */
	const uint32_t raw_ll[3] = { 0x411CE80AU, 0U, 0U };
	wuji_sns_transform_accel_fixed16(raw_ll, 0U, &fx, &fy, &fz);
	assert(fx >= -65538 && fx <= -65534 && fy == 0 && fz == 0);

	/* Field calibration axis_mask SWAP_XY | FLIP_Y */
	wuji_sns_transform_accel_fixed16(raw_ll, WUJI_SNS_AXIS_SWAP_XY | WUJI_SNS_AXIS_FLIP_Y, &fx, &fy, &fz);
	assert(fx == 0 && fy >= 65534 && fy <= 65538 && fz == 0);

	/* Gyro: 1.0 rad/s (0x3F800000) -> +57.29578 deg/s (~3754936 in Q16.16) */
	const uint32_t raw_g[3] = { 0x3F800000U, 0xBF800000U, 0x7FC00000U /* NaN -> safe 0 */ };
	int32_t gx = 0, gy = 0, gz = 0;
	wuji_sns_transform_gyro_fixed16(raw_g, 0U, &gx, &gy, &gz);
	assert(gx >= 3754900 && gx <= 3755000);
	assert(gy <= -3754900 && gy >= -3755000);
	assert(gz == 0); /* NaN safely clamped to 0 */

	/* Smooth orientation hysteresis filter */
	struct wuji_sns_orient_filter of;
	wuji_sns_orient_init(&of, WUJI_ORIENT_PORTRAIT, 6U);
	bool chg = false;
	/* Flat face-up (0, 0, -1G) -> stays Portrait */
	for (int i = 0; i < 10; ++i) {
		assert(wuji_sns_orient_update(&of, 0, 0, -65536, &chg) == WUJI_ORIENT_PORTRAIT);
		assert(!chg);
	}
	/* 45 deg diagonal -> inside hysteresis deadzone, stays Portrait */
	for (int i = 0; i < 10; ++i) {
		assert(wuji_sns_orient_update(&of, -46000, -46000, 0, &chg) == WUJI_ORIENT_PORTRAIT);
		assert(!chg);
	}
	/* Brief 3-sample bump to Landscape Left -> rejected */
	for (int i = 0; i < 3; ++i) {
		assert(wuji_sns_orient_update(&of, -65536, 0, 0, &chg) == WUJI_ORIENT_PORTRAIT);
		assert(!chg);
	}
	/* Back to Portrait resets counter */
	assert(wuji_sns_orient_update(&of, 0, -65536, 0, &chg) == WUJI_ORIENT_PORTRAIT && !chg);
	/* Sustained 6 samples in Landscape Left -> transitions cleanly on sample 6! */
	for (int i = 0; i < 5; ++i) {
		assert(wuji_sns_orient_update(&of, -65536, 0, 0, &chg) == WUJI_ORIENT_PORTRAIT && !chg);
	}
	assert(wuji_sns_orient_update(&of, -65536, 0, 0, &chg) == WUJI_ORIENT_LANDSCAPE_LEFT && chg);

	printf("[PASS] QMI SNS SVC 400 protobuf codec, ST LSM6DSV integer math, orientation hysteresis\n");
}

/* ========================================================================= */
/* 7. USB CDC Console Command Parser ('adsp', 'imu', 'sns', 'rot live')      */
/* ========================================================================= */
static struct wuji_usb_cmd_result
feed_line(const char *s)
{
	struct wuji_usb_cmd_parser p;
	struct wuji_usb_cmd_result res;
	wuji_usb_cmd_parser_init(&p);
	bool fired = false;
	for (size_t i = 0U; s[i] != '\0'; ++i) {
		fired = wuji_usb_cmd_parser_feed(&p, s[i], &res);
		if (s[i + 1U] != '\0') assert(!fired);
	}
	assert(fired);
	return res;
}

static void
test_console_commands(void)
{
	struct wuji_usb_cmd_result r;

	r = feed_line("adsp\n");
	assert(r.kind == WUJI_CMD_ADSP);

	r = feed_line("imu\n");
	assert(r.kind == WUJI_CMD_IMU && r.arg0 == -1);

	r = feed_line("sns\r");
	assert(r.kind == WUJI_CMD_IMU && r.arg0 == -1);

	r = feed_line("imu axis 0x13\n");
	assert(r.kind == WUJI_CMD_IMU && r.arg0 == 0x13);

	r = feed_line("sns axis 08\n");
	assert(r.kind == WUJI_CMD_IMU && r.arg0 == 0x08);

	r = feed_line("sns axis 0x20\n");
	assert(r.kind == WUJI_CMD_INVALID);

	r = feed_line("rot live\n");
	assert(r.kind == WUJI_CMD_ROT && r.arg0 == 10);

	r = feed_line("rot auto\n");
	assert(r.kind == WUJI_CMD_ROT && r.arg0 == 10);

	printf("[PASS] USB CDC console commands (adsp, imu, sns axis, rot live/auto)\n");
}

/* ========================================================================= */
/* 8. SM8850 Sm8750Scm ADSP PAS (INTERRUPTED x0=1, WAITQ, EBUSY, XPU align)  */
/* ========================================================================= */
struct mock_scm_env {
	uint64_t now_us;
	uint32_t locks;
	uint32_t unlocks;
	uint32_t sleeps;
	uint32_t step;
	uint32_t wq_pending;
	uint32_t wq_ctx;
	uint32_t call_ctx;
	int      fail_x1_auth;
	int      gpu_irq_drives_wake;
	Sm8750Scm *gpu_scm;
};

static uint64_t mock_scm_now(void *c) { return ((struct mock_scm_env *)c)->now_us; }
static void mock_scm_sleep(void *c, uint32_t us) {
	struct mock_scm_env *e = (struct mock_scm_env *)c;
	e->now_us += us;
	e->sleeps++;
	if (e->gpu_irq_drives_wake && e->gpu_scm && !e->wq_pending) {
		/* TZ signals wake asynchronously while ADSP sleeps; GPU INTID 994 ISR consumes it into all_wakes[] */
		e->wq_pending = 1U;
		Sm8750ScmWaitqIrq(e->gpu_scm);
	}
}
static void mock_scm_lock(void *c)   { ((struct mock_scm_env *)c)->locks++; }
static void mock_scm_unlock(void *c) { ((struct mock_scm_env *)c)->unlocks++; }

static int
mock_scm_smc(void *c, uint64_t regs[8])
{
	struct mock_scm_env *e = (struct mock_scm_env *)c;
	const uint64_t fid = regs[0];

	if (fid == SM8750_SCM_WAITQ_GET_WQ_CTX) {
		if (e->wq_pending) {
			e->wq_pending = 0U;
			regs[0] = 0ULL;
			regs[1] = e->wq_ctx;
			regs[2] = Sm8750ScmWakeOne;
			regs[3] = 0ULL; /* more_pending = 0 */
		} else {
			regs[0] = (uint64_t)(int64_t)Sm8750ScmX0Error;
		}
		return 0;
	}

	if (fid == SM8750_SCM_PAS_INIT_IMAGE) {
		/* First call returns EBUSY (-12), second returns INTERRUPTED (1) with session x6=0x55AA */
		if (e->step == 0U) {
			e->step = 1U;
			regs[0] = (uint64_t)(int64_t)Sm8750ScmX0Busy;
			return 0;
		}
		if (e->step == 1U) {
			e->step = 2U;
			regs[0] = (uint64_t)(int64_t)Sm8750ScmX0Interrupted;
			regs[6] = 0x55AAULL;
			return 0;
		}
		regs[0] = 0ULL;
		regs[1] = 0ULL;
		return 0;
	}

	if (fid == (uint64_t)Sm8750ScmX0Interrupted) {
		/* CRITICAL invariant: INTERRUPTED continuation MUST pass x0=1 and returned x6 session! */
		assert(regs[6] == 0x55AAULL);
		e->step = 3U;
		regs[0] = 0ULL;
		regs[1] = 0ULL;
		return 0;
	}

	if (fid == SM8750_SCM_PAS_MEM_SETUP) {
		assert(regs[2] == WUJI_PAS_ID_ADSP_DTB || regs[2] == WUJI_PAS_ID_ADSP);
		assert((regs[3] & 0xFFFULL) == 0ULL);
		regs[0] = 0ULL;
		regs[1] = 0ULL;
		return 0;
	}

	if (fid == SM8750_SCM_PAS_AUTH_AND_RESET) {
		/* Park on SM8850 TrustZone WAITQ_SLEEP (x0=2, x1=wq_ctx, x2=call_ctx) */
		e->wq_pending = e->gpu_irq_drives_wake ? 0U : 1U;
		e->wq_ctx     = 1U;
		e->call_ctx   = 0x42U;
		regs[0] = (uint64_t)(int64_t)Sm8750ScmX0WaitqSleep;
		regs[1] = e->wq_ctx;
		regs[2] = e->call_ctx;
		return 0;
	}

	if (fid == SM8750_SCM_WAITQ_RESUME) {
		assert(regs[2] == e->call_ctx);
		regs[0] = 0ULL;
		regs[1] = e->fail_x1_auth ? 0xDEAD0001ULL : 0ULL;
		return 0;
	}

	regs[0] = (uint64_t)(int64_t)Sm8750ScmX0NotSupported;
	return 0;
}

static void
test_sm8750_scm_adsp_pas(void)
{
	struct mock_scm_env env;
	memset(&env, 0, sizeof(env));

	Sm8750ScmOps ops = {
		&env, mock_scm_smc, mock_scm_now, mock_scm_sleep,
		mock_scm_lock, mock_scm_unlock, NULL, NULL,
	};
	Sm8750Scm adsp_scm;
	Sm8750ScmInit(&adsp_scm, &ops);
	adsp_scm.budget_us = 10U * 1000000U;

	/* 1. Unaligned metadata PA MUST be refused before touching SMC! */
	Sm8750SmcResult res;
	assert(Sm8750ScmPasInitImage(&adsp_scm, WUJI_PAS_ID_ADSP_DTB, 0x81234567ULL, &res) == Sm8750ScmArgument);
	assert(env.locks == 0U);

	/* 2. ADSP_DTB (PAS 36): EBUSY retry -> INTERRUPTED(x0=1, x6=0x55AA) -> MEM_SETUP -> WAITQ_SLEEP/RESUME */
	assert(Sm8750ScmPasInitImage(&adsp_scm, WUJI_PAS_ID_ADSP_DTB, 0x90001000ULL, &res) == Sm8750ScmOk);
	assert(res.busy == 1U && res.interrupted == 1U && res.x0 == 0 && res.x1 == 0ULL);
	assert(Sm8750ScmPasMemSetup(&adsp_scm, WUJI_PAS_ID_ADSP_DTB, WUJI_PA_ADSP_DTB, 0x2C000ULL, &res) == Sm8750ScmOk);
	assert(Sm8750ScmPasAuthAndReset(&adsp_scm, WUJI_PAS_ID_ADSP_DTB, &res) == Sm8750ScmOk);
	assert(res.waitq == 1U && res.x0 == 0 && res.x1 == 0ULL);
	assert(env.locks == env.unlocks && env.locks > 0U);

	/* 3. ADSP (PAS 1): cross-instance shared all_wakes[] wake via GPU INTID 994 Sm8750ScmWaitqIrq */
	Sm8750Scm gpu_scm;
	Sm8750ScmInit(&gpu_scm, &ops);
	env.gpu_irq_drives_wake = 1;
	env.gpu_scm = &gpu_scm;
	assert(Sm8750ScmPasInitImage(&adsp_scm, WUJI_PAS_ID_ADSP, 0x90010000ULL, &res) == Sm8750ScmOk);
	assert(Sm8750ScmPasMemSetup(&adsp_scm, WUJI_PAS_ID_ADSP, WUJI_PA_ADSP, WUJI_SZ_ADSP, &res) == Sm8750ScmOk);
	assert(Sm8750ScmPasAuthAndReset(&adsp_scm, WUJI_PAS_ID_ADSP, &res) == Sm8750ScmOk);
	assert(res.waitq == 1U && gpu_scm.irqs == 1U);

	/* 4. Non-zero PAS result in x1 MUST fail with Sm8750ScmResultError (metadata stays XPU-locked!) */
	env.fail_x1_auth = 1;
	assert(Sm8750ScmPasAuthAndReset(&adsp_scm, WUJI_PAS_ID_ADSP, &res) == Sm8750ScmResultError);
	assert(res.x0 == 0 && res.x1 == 0xDEAD0001ULL);

	printf("[PASS] Sm8750Scm ADSP PAS (36+1): EBUSY, INTERRUPTED(x0=1,x6), WAITQ+all_wakes[], 4K align\n");
}

int
main(void)
{
	test_policy_and_allowlist();
	test_real_modem_img_mdt();
	test_qcom_transport_core();
	test_sensors_smmu();
	test_fastrpc_and_sscpack();
	test_qmi_sns_and_imu_math();
	test_console_commands();
	test_sm8750_scm_adsp_pas();
	printf("ALL WUJI FIX21 ADSP(Sm8750Scm) + FASTRPC + ST LSM6DSV IMU TESTS PASSED!\n");
	return 0;
}
