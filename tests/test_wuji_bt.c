/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Comprehensive ASan+UBSan host unit test suite for Wuji fix19 WCN7860 Bluetooth:
 *   1. 3-way GCC+0x52018 atomic CAS arbiter isolation (BT / Touch / Wi-Fi) & sibling-safe release
 *   2. Shared refcounted wuji_wcn_power coexistence matrix & failure rollbacks
 *   3. Read-only FAT12 cluster chains, VFAT LFN, odd/even 12-bit FAT boundary, bad clusters,
 *      BT allowlist, QcaBluetooth hmt* -> brh* mapper, and optional live stock Wuji
 *      gpt_main4.bin + bluetooth_a.img extraction & TLV/NVM header verification
 *   4. SM8850 QUP3 SE5 dual-mode clock planner (Hardware DFS + Direct RCG2)
 *   5. TLMM pin configs, deterministic BT MAC, EDL version/board-ID & HCI scan ring parsers
 *   6. USB/usbmux console `bt` command parser (zero regression on `bl`, `BOOTFB!`, `wifi`)
 */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#include "wuji_gcc_arbiter.h"
#include "wuji_wcn_power.h"
#include "wuji_ufs_fat16.h"
#include "wuji_bt_proto.h"
#include "wuji_usb_cdc_proto.h"
#include "wuji_wifi_proto.h"

/* ---- Helpers ---- */

struct mock_gcc {
	uint32_t reg_52018;
	uint32_t reads;
	uint32_t writes;
};

static uint32_t mock_gcc_rd(void *ctx, uint32_t reg_off) {
	struct mock_gcc *m = (struct mock_gcc *)ctx;
	assert(reg_off == WUJI_GCC_VOTE_REG_52018);
	m->reads++;
	return m->reg_52018;
}

static void mock_gcc_wr(void *ctx, uint32_t reg_off, uint32_t val) {
	struct mock_gcc *m = (struct mock_gcc *)ctx;
	assert(reg_off == WUJI_GCC_VOTE_REG_52018);
	m->writes++;
	m->reg_52018 = val;
}

static void wr_le16(uint8_t *p, uint16_t v) {
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)(v >> 8);
}

static void wr_le32(uint8_t *p, uint32_t v) {
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)((v >> 8) & 0xFFU);
	p[2] = (uint8_t)((v >> 16) & 0xFFU);
	p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static void fat12_set(uint8_t *fat, uint32_t c, uint16_t val) {
	size_t off = (size_t)c + ((size_t)c >> 1);
	val &= 0x0FFFU;
	if ((c & 1U) == 0U) {
		fat[off]     = (uint8_t)(val & 0xFFU);
		fat[off + 1] = (uint8_t)((fat[off + 1] & 0xF0U) | ((val >> 8) & 0x0FU));
	} else {
		fat[off]     = (uint8_t)((fat[off] & 0x0FU) | ((val & 0x0FU) << 4));
		fat[off + 1] = (uint8_t)((val >> 4) & 0xFFU);
	}
}

/* ---- 1. 3-Way GCC+0x52018 CAS Arbiter Tests ---- */

static void test_gcc_52018_arbiter(void) {
	/* Disjoint domain bitmasks */
	uint32_t bt_mask    = wuji_gcc_52018_allowed_mask(WUJI_GCC_OWNER_BT);
	uint32_t touch_mask = wuji_gcc_52018_allowed_mask(WUJI_GCC_OWNER_TOUCH);
	uint32_t wifi_mask  = wuji_gcc_52018_allowed_mask(WUJI_GCC_OWNER_WIFI);
	assert(bt_mask == 0x00020F00U);
	assert(touch_mask == 0x07C00000U);
	assert(wifi_mask == 0x80000000U);
	assert((bt_mask & touch_mask) == 0U);
	assert((bt_mask & wifi_mask) == 0U);
	assert((touch_mask & wifi_mask) == 0U);
	/* HAPT belongs to 0x52008 only, NOT 0x52018 */
	assert(wuji_gcc_52018_allowed_mask(WUJI_GCC_OWNER_HAPT) == 0U);
	assert(wuji_gcc_52018_allowed_mask(WUJI_GCC_OWNER_NONE) == 0U);

	volatile uint32_t lock_word = WUJI_GCC_OWNER_NONE;
	struct mock_gcc m = { 0x00001000U /* Wrap3 sibling SE0 pre-set */, 0U, 0U };
	uint32_t before = 0U, after = 0U;

	/* Reject cross-domain mutation BEFORE touching MMIO */
	assert(wuji_gcc_52018_rmw(&lock_word, WUJI_GCC_OWNER_WIFI, WUJI_GCC_VOTE_REG_52018,
	                          WUJI_GCC_52018_BT_ALL, 0U, 100U,
	                          mock_gcc_rd, mock_gcc_wr, &m, &before, &after) == WUJI_GCC_ERR_INVAL);
	assert(wuji_gcc_52018_rmw(&lock_word, WUJI_GCC_OWNER_BT, WUJI_GCC_VOTE_REG_52018,
	                          0U, WUJI_GCC_52018_QUP4_TOUCH_ALL, 100U,
	                          mock_gcc_rd, mock_gcc_wr, &m, &before, &after) == WUJI_GCC_ERR_INVAL);
	assert(wuji_gcc_52018_rmw(&lock_word, WUJI_GCC_OWNER_TOUCH, WUJI_GCC_VOTE_REG_52018,
	                          WUJI_GCC_52018_PCIE0_PHY_AUX_BIT, 0U, 100U,
	                          mock_gcc_rd, mock_gcc_wr, &m, &before, &after) == WUJI_GCC_ERR_INVAL);
	assert(m.reads == 0U && m.writes == 0U);

	/* All three owners vote cleanly without clobbering each other or siblings */
	assert(wuji_gcc_52018_rmw(&lock_word, WUJI_GCC_OWNER_TOUCH, WUJI_GCC_VOTE_REG_52018,
	                          WUJI_GCC_52018_QUP4_TOUCH_ALL, 0U, 100U,
	                          mock_gcc_rd, mock_gcc_wr, &m, &before, &after) == 0);
	assert(after == 0x07C01000U);

	assert(wuji_gcc_52018_rmw(&lock_word, WUJI_GCC_OWNER_WIFI, WUJI_GCC_VOTE_REG_52018,
	                          WUJI_GCC_52018_PCIE0_PHY_AUX_BIT, 0U, 100U,
	                          mock_gcc_rd, mock_gcc_wr, &m, &before, &after) == 0);
	assert(after == 0x87C01000U);

	uint32_t bt_saved = 0U;
	assert(wuji_gcc_52018_rmw(&lock_word, WUJI_GCC_OWNER_BT, WUJI_GCC_VOTE_REG_52018,
	                          WUJI_GCC_52018_BT_ALL, 0U, 100U,
	                          mock_gcc_rd, mock_gcc_wr, &m, &bt_saved, &after) == 0);
	assert(bt_saved == 0x87C01000U);
	assert(after == 0x87C21F00U);

	/* Wi-Fi quiesces its bit 31: Touch (22..26) + BT (8..11,17) + sibling (12) stay untouched */
	assert(wuji_gcc_52018_rmw(&lock_word, WUJI_GCC_OWNER_WIFI, WUJI_GCC_VOTE_REG_52018,
	                          0U, WUJI_GCC_52018_PCIE0_PHY_AUX_BIT, 100U,
	                          mock_gcc_rd, mock_gcc_wr, &m, &before, &after) == 0);
	assert(after == 0x07C21F00U);

	/* BT IBS gate_only=true drops ONLY bit 17 (keeps QUP3 common bits 8..11) */
	uint32_t drop_gate = wuji_gcc_52018_qup3_se5_release_mask(0U, 0x07C20F00U, true);
	assert(drop_gate == WUJI_GCC_52018_QUP3_SE5_BIT);

	/* BT full teardown with Wrap3 sibling bit 12 active keeps QUP3 common bits 8..11 */
	uint32_t drop_sib = wuji_gcc_52018_qup3_se5_release_mask(bt_saved, m.reg_52018, false);
	assert(drop_sib == WUJI_GCC_52018_QUP3_SE5_BIT);

	/* BT full teardown with NO siblings active drops full BT mask minus pre-saved bits */
	uint32_t drop_nosib = wuji_gcc_52018_qup3_se5_release_mask(0x00000100U, 0x07C20F00U, false);
	assert(drop_nosib == (WUJI_GCC_52018_BT_ALL & ~0x00000100U));

	/* Contention timeout and wrong-owner unlock */
	assert(wuji_gcc_52018_lock(&lock_word, WUJI_GCC_OWNER_BT, 10U) == 0);
	assert(wuji_gcc_52018_lock(&lock_word, WUJI_GCC_OWNER_WIFI, 8U) == WUJI_GCC_ERR_TIMEDOUT);
	assert(wuji_gcc_52018_unlock(&lock_word, WUJI_GCC_OWNER_WIFI) == WUJI_GCC_ERR_PERM);
	assert(wuji_gcc_52018_unlock(&lock_word, WUJI_GCC_OWNER_BT) == 0);
	assert(lock_word == WUJI_GCC_OWNER_NONE);

	/* Direct MMIO helper */
	volatile uint32_t fake_mmio = 0x07C00000U;
	assert(wuji_gcc_52018_mmio_rmw(&fake_mmio, WUJI_GCC_OWNER_BT, WUJI_GCC_52018_BT_ALL, 0U, &before, &after) == 0);
	assert(before == 0x07C00000U && after == 0x07C20F00U && fake_mmio == 0x07C20F00U);

	printf("[PASS] test_gcc_52018_arbiter\n");
}

/* ---- 2. Shared Refcounted WCN7860 Power Matrix Tests ---- */

static void test_wcn_power_refcount(void) {
	struct wuji_wcn_pwr_state st;
	struct wuji_wcn_pwr_ops ops, rb;

	/* Scenario A: WLAN first -> BT second -> WLAN put -> BT put */
	memset(&st, 0, sizeof(st));
	assert(wuji_wcn_pwr_plan_get(&st, 99U, &ops) == -22);

	assert(wuji_wcn_pwr_plan_get(&st, WUJI_WCN_WLAN, &ops) == 0);
	assert(!ops.noop && ops.enable_shared && ops.enable_wlan_ant && !ops.enable_bt_ant && ops.hold_bt_en_low);
	wuji_wcn_pwr_finish_get(&st, WUJI_WCN_WLAN, &ops, true, NULL);
	assert(st.owners == WUJI_WCN_OWNER_WLAN && st.shared_on && st.wlan_rail_on && !st.bt_rail_on);

	/* Idempotent second WLAN get */
	assert(wuji_wcn_pwr_plan_get(&st, WUJI_WCN_WLAN, &ops) == 0);
	assert(ops.noop);

	/* BT joins while WLAN is active: shared already ON, enable L6K_E1 only */
	assert(wuji_wcn_pwr_plan_get(&st, WUJI_WCN_BT, &ops) == 0);
	assert(!ops.noop && !ops.enable_shared && !ops.enable_wlan_ant && ops.enable_bt_ant && !ops.hold_bt_en_low);
	wuji_wcn_pwr_finish_get(&st, WUJI_WCN_BT, &ops, true, NULL);
	assert(st.owners == (WUJI_WCN_OWNER_WLAN | WUJI_WCN_OWNER_BT) && st.shared_on && st.wlan_rail_on && st.bt_rail_on);

	/* WLAN puts while BT active: drop L3K_E1 only, keep 6 shared rails UP! */
	assert(wuji_wcn_pwr_plan_put(&st, WUJI_WCN_WLAN, &ops) == 0);
	assert(!ops.noop && ops.disable_wlan_ant && !ops.disable_bt_ant && !ops.disable_shared);
	wuji_wcn_pwr_finish_put(&st, WUJI_WCN_WLAN, &ops, true);
	assert(st.owners == WUJI_WCN_OWNER_BT && st.shared_on && !st.wlan_rail_on && st.bt_rail_on);

	/* BT puts as last owner: drop L6K_E1 AND 6 shared rails */
	assert(wuji_wcn_pwr_plan_put(&st, WUJI_WCN_BT, &ops) == 0);
	assert(!ops.noop && !ops.disable_wlan_ant && ops.disable_bt_ant && ops.disable_shared);
	wuji_wcn_pwr_finish_put(&st, WUJI_WCN_BT, &ops, true);
	assert(st.owners == 0U && !st.shared_on && !st.wlan_rail_on && !st.bt_rail_on);

	/* Scenario B (CRITICAL): BT first -> WLAN second -> MUST NOT pull BT_EN LOW! */
	assert(wuji_wcn_pwr_plan_get(&st, WUJI_WCN_BT, &ops) == 0);
	assert(ops.enable_shared && ops.enable_bt_ant && !ops.hold_bt_en_low);
	wuji_wcn_pwr_finish_get(&st, WUJI_WCN_BT, &ops, true, NULL);

	assert(wuji_wcn_pwr_plan_get(&st, WUJI_WCN_WLAN, &ops) == 0);
	assert(!ops.enable_shared && ops.enable_wlan_ant && !ops.hold_bt_en_low);
	wuji_wcn_pwr_finish_get(&st, WUJI_WCN_WLAN, &ops, true, NULL);
	assert(st.owners == 3U);

	/* Scenario C: Failure rollback when second radio fails -> MUST NOT drop shared rails! */
	assert(wuji_wcn_pwr_plan_put(&st, WUJI_WCN_WLAN, &ops) == 0);
	wuji_wcn_pwr_finish_put(&st, WUJI_WCN_WLAN, &ops, true);
	assert(st.owners == WUJI_WCN_OWNER_BT);
	assert(wuji_wcn_pwr_plan_get(&st, WUJI_WCN_WLAN, &ops) == 0);
	wuji_wcn_pwr_finish_get(&st, WUJI_WCN_WLAN, &ops, false, &rb);
	assert(!rb.noop && rb.disable_wlan_ant && !rb.disable_shared && st.owners == WUJI_WCN_OWNER_BT && st.shared_on);

	/* Failure rollback when FIRST radio fails -> drops shared + antenna rail cleanly */
	memset(&st, 0, sizeof(st));
	assert(wuji_wcn_pwr_plan_get(&st, WUJI_WCN_BT, &ops) == 0);
	wuji_wcn_pwr_finish_get(&st, WUJI_WCN_BT, &ops, false, &rb);
	assert(!rb.noop && rb.disable_bt_ant && rb.disable_shared && st.owners == 0U && !st.shared_on);

	printf("[PASS] test_wcn_power_refcount\n");
}

/* ---- 3. Read-Only FAT12 + Allowlist + Stock bluetooth_a.img Verification ---- */

struct mem_disk {
	const uint8_t *buf;
	uint64_t       blocks;
	uint32_t       bs;
};

static int mem_read(void *ctx, uint64_t lba, uint32_t count, void *dst) {
	struct mem_disk *d = (struct mem_disk *)ctx;
	if (lba + count > d->blocks) return -1;
	memcpy(dst, d->buf + lba * d->bs, (size_t)count * d->bs);
	return 0;
}

static uint8_t sfn_chk(const uint8_t sfn[11]) {
	uint8_t s = 0;
	for (unsigned i = 0; i < 11U; ++i)
		s = (uint8_t)(((s & 1U) ? 0x80U : 0U) + (s >> 1) + sfn[i]);
	return s;
}

static void emit_sfn(uint8_t *e, const char sfn11[11], uint8_t attr, uint16_t clus, uint32_t size) {
	memset(e, 0, 32);
	memcpy(e, sfn11, 11);
	e[11] = attr;
	wr_le16(e + 26, clus);
	wr_le32(e + 28, size);
}

static void emit_lfn_1(uint8_t *e, const char *name, const char sfn11[11]) {
	static const uint8_t slots[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
	memset(e, 0xFF, 32);
	e[0] = 0x41U;
	e[11] = 0x0FU;
	e[12] = 0x00U;
	e[13] = sfn_chk((const uint8_t *)sfn11);
	e[26] = 0x00U;
	e[27] = 0x00U;
	size_t n = strlen(name);
	for (size_t i = 0; i < 13U; ++i) {
		uint16_t ch = (i < n) ? (uint8_t)name[i] : (i == n ? 0x0000U : 0xFFFFU);
		wr_le16(e + slots[i], ch);
	}
}

static void test_bt_allowlist_and_mapper(void) {
	char out[WUJI_FAT16_MAX_PATH_BYTES];

	/* Valid QcaBluetooth -> Wuji Brahma mappings */
	assert(wuji_fat_map_qca_bt_fw("qca/hmtbtfw20.tlv", out, sizeof(out)) &&
	       strcmp(out, "image/brhbtfw20.tlv") == 0);
	assert(wuji_fat_map_qca_bt_fw("qca/hmtbtfw20.mbn", out, sizeof(out)) &&
	       strcmp(out, "image/brhbtfw20.mbn") == 0);
	assert(wuji_fat_map_qca_bt_fw("qca/hmtnv20.bin", out, sizeof(out)) &&
	       strcmp(out, "image/brhbtnv20.bin") == 0);
	assert(wuji_fat_map_qca_bt_fw("qca/hmtnv20.b34", out, sizeof(out)) &&
	       strcmp(out, "image/brhbtnv20.b34") == 0);
	assert(wuji_fat_map_qca_bt_fw("qca/hmtnv20.b2E", out, sizeof(out)) &&
	       strcmp(out, "image/brhbtnv20.b2e") == 0);
	assert(wuji_fat_map_qca_bt_fw("qca/hmtnv20.b0234", out, sizeof(out)) &&
	       strcmp(out, "image/brhbtnv20.b0234") == 0);
	assert(wuji_fat_map_qca_bt_fw("image/brhbtfw20.tlv", out, sizeof(out)) &&
	       strcmp(out, "image/brhbtfw20.tlv") == 0);

	/* Strict allowlist rejections */
	assert(!wuji_fat_bt_path_allowed("/image/brhbtfw20.tlv"));
	assert(!wuji_fat_bt_path_allowed("image/../brhbtfw20.tlv"));
	assert(!wuji_fat_bt_path_allowed("image/brhperifw20.tlv"));
	assert(!wuji_fat_bt_path_allowed("image/brhbcscal20.bin"));
	assert(!wuji_fat_bt_path_allowed("image/peach/amss20.bin"));
	assert(!wuji_fat_bt_path_allowed("image/sub/brhbtfw20.tlv"));
	assert(!wuji_fat_map_qca_bt_fw("qca/../hmtbtfw20.tlv", out, sizeof(out)));
	assert(!wuji_fat_map_qca_bt_fw("qca/crbtfw21.tlv", out, sizeof(out)));
	assert(!wuji_fat_map_qca_bt_fw("qca/hmtnv20.b1", out, sizeof(out)));
	assert(!wuji_fat_map_qca_bt_fw("qca/hmtnv20.b12345", out, sizeof(out)));

	printf("[PASS] test_bt_allowlist_and_mapper\n");
}

static void test_synthetic_fat12(void) {
	/* 4096 B sectors, spc=1, rsvd=1, nfats=2, fat_sz=2 (8192 B), root_cnt=128 (1 sec), 2800 clusters
	 * Cluster 2730..2731 span the 4096-byte sector boundary inside the FAT12 table! (2730 * 1.5 = 4095!) */
	const uint32_t bs = 4096U;
	const uint32_t fat_sz = 2U;
	const uint32_t data_sec = 1U + 2U * fat_sz + 1U; /* 6 */
	const uint32_t clusters = 2800U;                 /* < 4085 => FAT12! */
	const uint32_t total_sec = data_sec + clusters;
	uint8_t *img = (uint8_t *)calloc(total_sec, bs);
	assert(img != NULL);

	/* BPB */
	wr_le16(img + 11, (uint16_t)bs);
	img[13] = 1U;
	wr_le16(img + 14, 1U);
	img[16] = 2U;
	wr_le16(img + 17, 128U);
	wr_le16(img + 19, (uint16_t)total_sec);
	img[21] = 0xF8U;
	wr_le16(img + 22, (uint16_t)fat_sz);
	img[510] = 0x55U;
	img[511] = 0xAAU;

	uint8_t *fat  = img + 1U * bs;
	uint8_t *root = img + (1U + 2U * fat_sz) * bs;
	fat12_set(fat, 0U, 0xFF8U);
	fat12_set(fat, 1U, 0xFFFU);

	/* Root dir entry: IMAGE -> cluster 2 */
	emit_sfn(root, "IMAGE      ", 0x10U, 2U, 0U);
	fat12_set(fat, 2U, 0xFFFU);

	/* Inside IMAGE (cluster 2):
	 *   1) brhbtfw20.tlv: fragmented chain 3 -> 2730 -> 2731 -> 5 -> EOF (14,000 B)
	 *      Notice cluster 2730 is at FAT12 byte offset 4095..4096 (crosses 4096 B block boundary!)
	 *   2) brhbtnv20.b34: bad cluster 0xFF7 at cluster 6
	 *   3) brhbtnv20.bin: cyclic chain 7 -> 8 -> 7
	 *   4) brhperifw20.tlv: valid file but MUST be denied by BT allowlist */
	uint8_t *dir = img + (data_sec + (2U - 2U)) * bs;
	size_t e = 0;

	emit_lfn_1(dir + e, "brhbtfw20.tlv", "BRHBTF~1TLV"); e += 32;
	emit_sfn(dir + e, "BRHBTF~1TLV", 0x20U, 3U, 14000U); e += 32;
	fat12_set(fat, 3U, 2730U);
	fat12_set(fat, 2730U, 2731U);
	fat12_set(fat, 2731U, 5U);
	fat12_set(fat, 5U, 0xFF8U); /* Low EOF sentinel 0xFF8 */

	uint8_t expected[14000];
	for (size_t i = 0; i < sizeof(expected); ++i) {
		expected[i] = (uint8_t)((i * 37U + 13U) & 0xFFU);
	}
	memcpy(img + (data_sec + (3U    - 2U)) * bs, expected + 0U,     4096U);
	memcpy(img + (data_sec + (2730U - 2U)) * bs, expected + 4096U,  4096U);
	memcpy(img + (data_sec + (2731U - 2U)) * bs, expected + 8192U,  4096U);
	memcpy(img + (data_sec + (5U    - 2U)) * bs, expected + 12288U, 14000U - 12288U);

	emit_lfn_1(dir + e, "brhbtnv20.b34", "BRHBTN~1B34"); e += 32;
	emit_sfn(dir + e, "BRHBTN~1B34", 0x20U, 6U, 5000U); e += 32;
	fat12_set(fat, 6U, 0xFF7U); /* Bad cluster */

	emit_lfn_1(dir + e, "brhbtnv20.bin", "BRHBTN~1BIN"); e += 32;
	emit_sfn(dir + e, "BRHBTN~1BIN", 0x20U, 7U, 12000U); e += 32;
	fat12_set(fat, 7U, 8U);
	fat12_set(fat, 8U, 7U); /* Cycle */

	emit_lfn_1(dir + e, "brhperifw20.tlv", "BRHPER~1TLV"); e += 32;
	emit_sfn(dir + e, "BRHPER~1TLV", 0x20U, 9U, 128U); e += 32;
	fat12_set(fat, 9U, 0xFFFU);

	struct mem_disk disk = { img, total_sec, bs };
	struct wuji_fat16_vol vol;
	assert(wuji_fat16_mount(&vol, mem_read, &disk, bs, 0ULL, total_sec) == WUJI_FAT16_OK);
	assert(vol.is_fat12 == true && vol.clusters == clusters);

	/* Fragmented + FAT12 block-boundary-crossing read matches byte-for-byte */
	size_t sz = 0U;
	assert(wuji_fat_bt_read_file(&vol, "image/brhbtfw20.tlv", NULL, 0U, &sz) == WUJI_FAT16_OK);
	assert(sz == sizeof(expected));
	uint8_t got[14000];
	memset(got, 0, sizeof(got));
	assert(wuji_fat_bt_read_file(&vol, "image/brhbtfw20.tlv", got, sizeof(got), &sz) == WUJI_FAT16_OK);
	assert(memcmp(got, expected, sizeof(expected)) == 0);

	/* Bad cluster & cycle detection */
	assert(wuji_fat_bt_read_file(&vol, "image/brhbtnv20.b34", got, sizeof(got), &sz) == WUJI_FAT16_ERR_DAMAGED);
	assert(wuji_fat_bt_read_file(&vol, "image/brhbtnv20.bin", got, sizeof(got), &sz) == WUJI_FAT16_ERR_DAMAGED);
	/* Non-BT peripheral firmware denied */
	assert(wuji_fat_bt_read_file(&vol, "image/brhperifw20.tlv", got, sizeof(got), &sz) == WUJI_FAT16_ERR_DENIED);

	free(img);
	printf("[PASS] test_synthetic_fat12 (incl. FAT12 block-boundary cluster 2730)\n");
}

struct file_disk {
	FILE    *fp;
	uint64_t base_lba;
	uint64_t num_blocks;
	uint32_t bs;
};

static int file_disk_read(void *ctx, uint64_t lba, uint32_t count, void *dst) {
	struct file_disk *d = (struct file_disk *)ctx;
	if (lba < d->base_lba || lba + count > d->base_lba + d->num_blocks) return -1;
	uint64_t rel = lba - d->base_lba;
	if (fseeko(d->fp, (off_t)(rel * d->bs), SEEK_SET) != 0) return -1;
	return fread(dst, d->bs, count, d->fp) == count ? 0 : -1;
}

static void test_real_stock_bluetooth_a(void) {
	const char *dir = getenv("WUJI_LUN4_DIR");
	if (!dir || !dir[0]) {
		dir = "/mnt/c/Users/Lev/Downloads/y700字库/GeekFlashTool_Readback_20261029221901042";
	}
	char gpt_path[512], bt_path[512];
	snprintf(gpt_path, sizeof(gpt_path), "%s/gpt_main4.bin", dir);
	snprintf(bt_path, sizeof(bt_path), "%s/bluetooth_a.img", dir);

	FILE *fg = fopen(gpt_path, "rb");
	FILE *fb = fopen(bt_path, "rb");
	if (!fg || !fb) {
		if (fg) fclose(fg);
		if (fb) fclose(fb);
		printf("[SKIP] test_real_stock_bluetooth_a (local EDL dump not present)\n");
		return;
	}

	struct file_disk gd = { fg, 0ULL, 6ULL, 4096U };
	struct wuji_gpt_part bta, btb;
	assert(wuji_gpt_find_part(file_disk_read, &gd, 4096U, 0ULL, "bluetooth_a", &bta) == WUJI_FAT16_OK);
	assert(bta.first_lba == 95238ULL && bta.last_lba == 97285ULL && bta.num_blocks == 2048ULL);
	assert(wuji_gpt_find_part(file_disk_read, &gd, 4096U, 0ULL, "bluetooth_b", &btb) == WUJI_FAT16_OK);
	assert(btb.first_lba == 465166ULL && btb.last_lba == 467213ULL && btb.num_blocks == 2048ULL);
	fclose(fg);

	struct file_disk bd = { fb, bta.first_lba, bta.num_blocks, 4096U };
	struct wuji_fat16_vol vol;
	assert(wuji_fat16_mount(&vol, file_disk_read, &bd, 4096U, bta.first_lba, bta.num_blocks) == WUJI_FAT16_OK);
	assert(vol.is_fat12 == true && vol.clusters == 2027U && vol.sector_bytes == 4096U && vol.cluster_bytes == 4096U);

	/* 1) qca/hmtbtfw20.tlv -> image/brhbtfw20.tlv (299,212 B, TLV_TYPE_PATCH, product_id=0x0021, rom=0x0200) */
	char mapped[WUJI_FAT16_MAX_PATH_BYTES];
	assert(wuji_fat_map_qca_bt_fw("qca/hmtbtfw20.tlv", mapped, sizeof(mapped)));
	size_t sz = 0U;
	assert(wuji_fat_bt_read_file(&vol, mapped, NULL, 0U, &sz) == WUJI_FAT16_OK);
	assert(sz == 299212U);
	uint8_t *tlv = (uint8_t *)malloc(sz);
	assert(tlv != NULL);
	assert(wuji_fat_bt_read_file(&vol, mapped, tlv, sz, &sz) == WUJI_FAT16_OK);
	assert(tlv[0] == 0x01U); /* TLV_TYPE_PATCH */
	uint32_t tlv_len = (uint32_t)tlv[1] | ((uint32_t)tlv[2] << 8) | ((uint32_t)tlv[3] << 16);
	assert(tlv_len == 299208U);
	free(tlv);

	/* 2) qca/hmtnv20.bin -> image/brhbtnv20.bin (13,818 B, TLV_TYPE_NVM) */
	assert(wuji_fat_map_qca_bt_fw("qca/hmtnv20.bin", mapped, sizeof(mapped)));
	assert(wuji_fat_bt_read_file(&vol, mapped, NULL, 0U, &sz) == WUJI_FAT16_OK && sz == 13818U);
	uint8_t *nvm = (uint8_t *)malloc(sz);
	assert(nvm != NULL);
	assert(wuji_fat_bt_read_file(&vol, mapped, nvm, sz, &sz) == WUJI_FAT16_OK);
	assert(nvm[0] == 0x02U); /* TLV_TYPE_NVM */
	free(nvm);

	/* 3) Board-ID NVMs: b34 (13,818 B) & b2e (13,710 B) */
	assert(wuji_fat_map_qca_bt_fw("qca/hmtnv20.b34", mapped, sizeof(mapped)));
	assert(wuji_fat_bt_read_file(&vol, mapped, NULL, 0U, &sz) == WUJI_FAT16_OK && sz == 13818U);
	assert(wuji_fat_map_qca_bt_fw("qca/hmtnv20.b2e", mapped, sizeof(mapped)));
	assert(wuji_fat_bt_read_file(&vol, mapped, NULL, 0U, &sz) == WUJI_FAT16_OK && sz == 13710U);

	/* 4) Non-BT peripheral firmware inside bluetooth_a is strictly denied */
	assert(wuji_fat_bt_read_file(&vol, "image/brhperifw20.tlv", NULL, 0U, &sz) == WUJI_FAT16_ERR_DENIED);

	fclose(fb);
	printf("[PASS] test_real_stock_bluetooth_a (REAL stock gpt_main4.bin + bluetooth_a.img FAT12!)\n");
}

/* ---- 4. SM8850 QUP3 SE5 Dual-Mode Clock Planner Tests ---- */

static void test_qup3_se5_clocks(void) {
	static const uint32_t kBauds[] = { 115200U, 2000000U, 3000000U, 3200000U, 4000000U };
	for (size_t i = 0; i < sizeof(kBauds) / sizeof(kBauds[0]); ++i) {
		struct wuji_bt_clk_plan p;
		assert(wuji_bt_plan_direct_rcg2(kBauds[i], 16U, &p));
		assert(p.ok && !p.use_dfs && p.actual_baud == kBauds[i]);
		/* Cross-verify RCG2 registers round-trip through wuji_gcc_rcg2_dfs_calc_hz()! */
		uint32_t decoded = wuji_gcc_rcg2_dfs_calc_hz(p.cfg_rcgr, p.m_reg, p.n_reg);
		assert(decoded == p.se_hz);
		assert(p.se_hz / (p.geni_div * 16U) == kBauds[i]);
		if (kBauds[i] == 3000000U) {
			assert(p.se_hz == 48000000U && p.m_reg == 4U && p.geni_div == 1U);
		} else if (kBauds[i] == 3200000U) {
			assert(p.se_hz == 51200000U && p.m_reg == 64U && p.geni_div == 1U);
		}
	}
	struct wuji_bt_clk_plan bad;
	assert(!wuji_bt_plan_direct_rcg2(123456U, 16U, &bad));

	/* Hardware DFS table selection */
	const uint32_t dfs_tbl[WUJI_GCC_DFS_SLOTS] = {
		19200000U, 7372800U, 32000000U, 51200000U, 64000000U, 96000000U, 102400000U, 120000000U
	};
	struct wuji_bt_clk_plan dp;
	assert(wuji_bt_select_dfs_slot(dfs_tbl, 115200U, 16U, &dp));
	assert(dp.ok && dp.use_dfs && dp.dfs_slot == 1U && dp.geni_div == 4U && dp.actual_baud == 115200U);

	/* 3.2 Mbaud prefers 51.2 MHz (slot 3, div 1) over 102.4 MHz (slot 6, div 2) due to lower SE clock on exact tie */
	assert(wuji_bt_select_dfs_slot(dfs_tbl, 3200000U, 16U, &dp));
	assert(dp.ok && dp.use_dfs && dp.dfs_slot == 3U && dp.geni_div == 1U && dp.actual_baud == 3200000U);

	assert(wuji_bt_select_dfs_slot(dfs_tbl, 3000000U, 16U, &dp));
	assert(dp.ok && dp.use_dfs && dp.dfs_slot == 5U && dp.geni_div == 2U && dp.actual_baud == 3000000U);

	/* Table with only 19.2 MHz cannot hit 3.2 Mbaud within 1% -> rejected */
	const uint32_t poor_dfs[WUJI_GCC_DFS_SLOTS] = { 19200000U, 0, 0, 0, 0, 0, 0, 0 };
	assert(!wuji_bt_select_dfs_slot(poor_dfs, 3200000U, 16U, &dp));

	printf("[PASS] test_qup3_se5_clocks (Direct RCG2 + Hardware DFS)\n");
}

/* ---- 5. TLMM, MAC, EDL & HCI Scan Ring Tests ---- */

static void test_tlmm_mac_edl_and_scan(void) {
	/* Verified TLMM active & idle configs (CTS/RTS pull-down=1, TX/RX pull-up=3) */
	assert(wuji_bt_tlmm_uart_cfg(WUJI_BT_GPIO_CTS, 0U, true)  == 0x005U);
	assert(wuji_bt_tlmm_uart_cfg(WUJI_BT_GPIO_RTS, 0U, true)  == 0x005U);
	assert(wuji_bt_tlmm_uart_cfg(WUJI_BT_GPIO_TX,  0U, true)  == 0x007U);
	assert(wuji_bt_tlmm_uart_cfg(WUJI_BT_GPIO_RX,  0U, true)  == 0x007U);
	assert(wuji_bt_tlmm_uart_cfg(WUJI_BT_GPIO_CTS, 0U, false) == 0x001U);
	assert(wuji_bt_tlmm_uart_cfg(WUJI_BT_GPIO_RTS, 0U, false) == 0x001U);
	assert(wuji_bt_tlmm_uart_cfg(WUJI_BT_GPIO_TX,  0U, false) == 0x003U);
	assert(wuji_bt_tlmm_uart_cfg(WUJI_BT_GPIO_RX,  0U, false) == 0x003U);
	assert(WUJI_BT_TLMM_RX_WAKE_INTR_CFG == 0x79U);

	/* MAC derivation */
	const uint8_t zero_seed[8] = { 0 };
	uint8_t mac1[6], mac2[6];
	assert(!wuji_bt_derive_mac(zero_seed, sizeof(zero_seed), mac1));
	const uint8_t seed[8] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88 };
	assert(wuji_bt_derive_mac(seed, sizeof(seed), mac1));
	assert(wuji_bt_derive_mac(seed, sizeof(seed), mac2));
	assert(memcmp(mac1, mac2, 6U) == 0);
	assert((mac1[0] & 0x03U) == 0x02U); /* Locally administered unicast */

	/* Raw EDL version & board-ID request builders + parsers */
	uint8_t req[8];
	assert(wuji_bt_build_edl_ver_req(req) == 5U && req[0] == 0x01U && req[1] == 0x00U && req[2] == 0xFCU && req[4] == 0x19U);
	assert(wuji_bt_build_edl_boardid_req(req) == 5U && req[4] == 0x23U);

	/* Vendor-specific event reply (0xFF) matching Brahma WCN7860 product_id=0x21, patch=0x8f74, rom=0x0200, soc=0x40190200 */
	const uint8_t vse_ver[] = {
		0x04, 0xFF, 0x0E, 0x00, 0x02,
		0x21, 0x00, 0x00, 0x00,
		0x74, 0x8F,
		0x00, 0x02,
		0x00, 0x02, 0x19, 0x40
	};
	struct wuji_bt_edl_version v;
	assert(wuji_bt_parse_edl_ver_rsp(vse_ver, sizeof(vse_ver), &v));
	assert(v.valid && v.product_id == 0x0021U && v.patch_ver == 0x8F74U &&
	       v.rom_ver == 0x0200U && v.rom_ver_byte == 0x20U && v.soc_id == 0x40190200U);

	const uint8_t vse_bid[] = { 0x04, 0xFF, 0x05, 0x00, 0x23, 0x00, 0x00, 0x34 };
	uint16_t bid = 0U;
	assert(wuji_bt_parse_edl_boardid_rsp(vse_bid, sizeof(vse_bid), &bid) && bid == 0x0034U);

	/* HCI Scan command builders & scan ring parser */
	uint8_t cmd[16];
	assert(wuji_bt_build_hci_write_inq_mode(2U, cmd) == 5U && cmd[1] == 0x45U && cmd[2] == 0x0CU);
	assert(wuji_bt_build_hci_inquiry(4U, 0U, cmd) == 9U && cmd[1] == 0x01U && cmd[2] == 0x04U);
	assert(wuji_bt_build_hci_inquiry_cancel(cmd) == 4U && cmd[1] == 0x02U && cmd[2] == 0x04U);
	assert(wuji_bt_build_hci_le_ext_scan_params(0x60U, 0x30U, cmd) == 12U && cmd[1] == 0x41U && cmd[2] == 0x20U);
	assert(wuji_bt_build_hci_le_ext_scan_enable(true, cmd) == 10U && cmd[1] == 0x42U && cmd[2] == 0x20U);

	struct wuji_bt_scan_ring ring;
	wuji_bt_scan_ring_reset(&ring);

	/* Feed LE Extended Advertising Report (0x3E sub 0x0D) with Complete Local Name "AirPods" */
	const uint8_t le_ext[] = {
		0x04, 0x3E, 35, 0x0D, 0x01,
		0x13, 0x00,                         /* evtype */
		0x01,                               /* random addr */
		0x66, 0x55, 0x44, 0x33, 0x22, 0x11, /* LE bdaddr -> 11:22:33:44:55:66 */
		0x01, 0x00, 0xFF, 0x7F,             /* pphy, sphy, sid, txp */
		(uint8_t)-58,                       /* rssi */
		0x00, 0x00,                         /* per_adv_int */
		0x00, 0, 0, 0, 0, 0, 0,             /* dir addr */
		9,                                  /* dlen */
		8, 0x09, 'A', 'i', 'r', 'P', 'o', 'd', 's'
	};
	assert(wuji_bt_scan_ring_feed_h4(&ring, le_ext, sizeof(le_ext)));
	assert(wuji_bt_scan_ring_feed_h4(&ring, le_ext, sizeof(le_ext))); /* duplicate updates seen_count */
	assert(ring.count == 1U && ring.le_reports == 2U);
	assert(ring.entries[0].is_le && ring.entries[0].rssi == -58 && ring.entries[0].seen_count == 2U);
	assert(ring.entries[0].bdaddr[0] == 0x11U && ring.entries[0].bdaddr[5] == 0x66U);
	assert(strcmp(ring.entries[0].name, "AirPods") == 0);

	/* Feed Classic Extended Inquiry Result (0x2F) */
	const uint8_t eir[] = {
		0x04, 0x2F, 21, 0x01,
		0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, /* -> FF:EE:DD:CC:BB:AA */
		0x01, 0x00, 0x04, 0x04, 0x24, 0x00, 0x00,
		(uint8_t)-42,
		5, 0x09, 'B', 'o', 's', 'e'
	};
	assert(wuji_bt_scan_ring_feed_h4(&ring, eir, sizeof(eir)));
	assert(ring.count == 2U && ring.classic_reports == 1U);
	assert(!ring.entries[1].is_le && ring.entries[1].rssi == -42 && strcmp(ring.entries[1].name, "Bose") == 0);

	/* Apps-SMMU SID 0x04C3 plan alongside UFS + USB + DPU + Touch + Wi-Fi */
	uint32_t smr[122], s2cr[122], sctlr[80];
	memset(smr, 0, sizeof(smr));
	memset(s2cr, 0, sizeof(s2cr));
	memset(sctlr, 0, sizeof(sctlr));
	smr[0] = (1U << 31) | 0x0100U; s2cr[0] = 0U;  sctlr[0] = 1U;
	smr[1] = (1U << 31) | 0x0040U; s2cr[1] = 78U;
	smr[2] = (1U << 31) | (0x0002U << 16) | 0x0800U; s2cr[2] = 79U; sctlr[79] = 1U;
	smr[3] = (1U << 31) | 0x0523U; s2cr[3] = 77U;
	smr[4] = (1U << 31) | (0x0001U << 16) | 0x1400U; s2cr[4] = 76U;
	struct wuji_pcie_smmu_plan sp = wuji_pcie_smmu_plan_masked(
	    122U, 80U, smr, s2cr, sctlr, WUJI_BT_QUP3_SMMU_SID, WUJI_BT_QUP3_SMMU_MASK);
	assert(sp.ok && !sp.reuse && sp.slot == 5U && sp.bank == 75U);
	assert(sp.smr_val == ((1U << 31) | WUJI_BT_QUP3_SMMU_SID));

	printf("[PASS] test_tlmm_mac_edl_and_scan\n");
}

/* ---- 6. USB Console `bt` Command Parser Tests ---- */

static struct wuji_usb_cmd_result run_line(const char *s) {
	struct wuji_usb_cmd_parser p;
	struct wuji_usb_cmd_result r;
	wuji_usb_cmd_parser_init(&p);
	memset(&r, 0, sizeof(r));
	for (size_t i = 0; s[i] != '\0'; ++i) {
		(void)wuji_usb_cmd_parser_feed(&p, s[i], &r);
	}
	assert(wuji_usb_cmd_parser_feed(&p, '\n', &r));
	return r;
}

static void test_console_bt_cmd(void) {
	struct wuji_usb_cmd_result r;
	r = run_line("bt");        assert(r.kind == WUJI_CMD_BT && r.arg0 == -1);
	r = run_line("bt status"); assert(r.kind == WUJI_CMD_BT && r.arg0 == -1);
	r = run_line("bt 0");      assert(r.kind == WUJI_CMD_BT && r.arg0 == 0);
	r = run_line("bt 1");      assert(r.kind == WUJI_CMD_BT && r.arg0 == 1);
	r = run_line("bt 2");      assert(r.kind == WUJI_CMD_BT && r.arg0 == 2);
	r = run_line("BT 3");      assert(r.kind == WUJI_CMD_BT && r.arg0 == 3);
	r = run_line("BT scan");   assert(r.kind == WUJI_CMD_BT && r.arg0 == 10);
	r = run_line("bt 4");      assert(r.kind == WUJI_CMD_INVALID);
	r = run_line("bt foo");    assert(r.kind == WUJI_CMD_INVALID);
	/* Ensure zero regression on bl, BOOTFB!, wifi */
	r = run_line("bl 2048");   assert(r.kind == WUJI_CMD_SET_BACKLIGHT && r.arg0 == 2048);
	r = run_line("BOOTFB!");   assert(r.kind == WUJI_CMD_BOOTFB);
	r = run_line("wifi 2");    assert(r.kind == WUJI_CMD_WIFI && r.arg0 == 2);

	printf("[PASS] test_console_bt_cmd\n");
}

/* ---- 7. Post-LUN4 Wi-Fi Stage 2 Coexistence Wait Policy Tests ---- */

static void test_wifi_coex_wait_fsm(void) {
	uint32_t slp = 999U;
	/* Wi-Fi disabled or Stage 1 only -> immediate proceed */
	assert(wuji_bt_wifi_coex_step(0U, 0U, false, 0U, 20000U, 250U, &slp) == WUJI_BT_COEX_PROCEED && slp == 0U);
	assert(wuji_bt_wifi_coex_step(1U, 0U, false, 0U, 20000U, 250U, &slp) == WUJI_BT_COEX_PROCEED && slp == 0U);

	/* Wi-Fi Stage 2/3 still booting -> wait in 250 ms steps */
	assert(wuji_bt_wifi_coex_step(3U, 0U, false, 0U, 20000U, 250U, &slp) == WUJI_BT_COEX_WAIT && slp == 250U);
	assert(wuji_bt_wifi_coex_step(2U, 3U, false, 1000U, 20000U, 250U, &slp) == WUJI_BT_COEX_WAIT && slp == 250U);

	/* Final step clamped to remaining budget */
	assert(wuji_bt_wifi_coex_step(3U, 2U, false, 19900U, 20000U, 250U, &slp) == WUJI_BT_COEX_WAIT && slp == 100U);

	/* Wi-Fi reaches nw_stage >= 4 or terminal status -> proceed immediately */
	assert(wuji_bt_wifi_coex_step(3U, 4U, false, 2000U, 20000U, 250U, &slp) == WUJI_BT_COEX_PROCEED && slp == 0U);
	assert(wuji_bt_wifi_coex_step(3U, 0U, true,  500U,  20000U, 250U, &slp) == WUJI_BT_COEX_PROCEED && slp == 0U);

	/* Budget exhausted -> timeout (never deadlock BT) */
	assert(wuji_bt_wifi_coex_step(3U, 1U, false, 20000U, 20000U, 250U, &slp) == WUJI_BT_COEX_TIMEOUT && slp == 0U);
	assert(wuji_bt_wifi_coex_step(3U, 1U, false, 25000U, 20000U, 250U, NULL) == WUJI_BT_COEX_TIMEOUT);

	/* Status string parser */
	assert(!wuji_bt_wifi_status_is_terminal(NULL));
	assert(!wuji_bt_wifi_status_is_terminal(""));
	assert(!wuji_bt_wifi_status_is_terminal("\r\n[wuji-wifi-s2] mode=3 st=idle err=0 nw_stage=0(err=0)\r\n"));
	assert(!wuji_bt_wifi_status_is_terminal("\r\n[wuji-wifi-s2] mode=3 st=s2-wait-lun4 err=0 nw_stage=0(err=0)\r\n"));
	assert(!wuji_bt_wifi_status_is_terminal("\r\n[wuji-wifi-s2] mode=3 st=s2-ath12k err=-24 nw_stage=0(err=0)\r\n"));
	assert(!wuji_bt_wifi_status_is_terminal("\r\n[wuji-wifi-s2] mode=3 st=s2-booting err=0 nw_stage=2(err=0)\r\n"));
	assert(wuji_bt_wifi_status_is_terminal("\r\n[wuji-wifi-s2] mode=3 st=S2b-NET err=0 nw_stage=4(err=0)\r\n"));
	assert(wuji_bt_wifi_status_is_terminal("\r\n[wuji-wifi-s2] mode=2 st=S2a-READY err=0 nw_stage=4(err=0)\r\n"));
	assert(wuji_bt_wifi_status_is_terminal("\r\n[wuji-wifi-s2] mode=3 st=stopped err=0 nw_stage=0(err=0)\r\n"));
	assert(wuji_bt_wifi_status_is_terminal("\r\n[wuji-wifi-s2] mode=3 st=s2-fw-fail err=-5 nw_stage=0(err=0)\r\n"));
	assert(wuji_bt_wifi_status_is_terminal("\r\n[wuji-wifi-s2] mode=3 st=s2-start-fail err=-5 nw_stage=0(err=0)\r\n"));
	assert(wuji_bt_wifi_status_is_terminal("\r\n[wuji-wifi-s2] mode=3 st=s2-imsi-arm err=-5 nw_stage=0(err=0)\r\n"));

	/* fix25 default auto-retry schedule: proven 115200 across all 3 attempts */
	uint32_t rb = 0U, rbo = 999U;
	assert(wuji_bt_auto_retry_plan(0U, 0U, &rb, &rbo) && rb == 115200U && rbo == 0U);
	assert(wuji_bt_auto_retry_plan(1U, 0U, &rb, &rbo) && rb == 115200U && rbo == 2000U);
	assert(wuji_bt_auto_retry_plan(2U, 0U, &rb, &rbo) && rb == 115200U && rbo == 5000U);
	assert(!wuji_bt_auto_retry_plan(3U, 0U, &rb, &rbo) && rb == 0U && rbo == 0U);
	assert(!wuji_bt_auto_retry_plan(99U, 0U, NULL, NULL));

	/* Unsupported req_baud falls back to default 115200 */
	assert(wuji_bt_auto_retry_plan(0U, 9600U, &rb, &rbo) && rb == 115200U && rbo == 0U);
	assert(wuji_bt_auto_retry_plan(1U, 9600U, &rb, &rbo) && rb == 115200U && rbo == 2000U);
	assert(wuji_bt_auto_retry_plan(2U, 9600U, &rb, &rbo) && rb == 115200U && rbo == 5000U);

	/* Explicit 3200000 opt-in still supported */
	assert(wuji_bt_auto_retry_plan(0U, 3200000U, &rb, &rbo) && rb == 3200000U && rbo == 0U);
	assert(wuji_bt_auto_retry_plan(1U, 3200000U, &rb, &rbo) && rb == 3000000U && rbo == 2000U);
	assert(wuji_bt_auto_retry_plan(2U, 3200000U, &rb, &rbo) && rb == 115200U && rbo == 5000U);

	/* Explicit wuji-bt-baud overrides: req_baud first, then monotonic fallbacks */
	assert(wuji_bt_auto_retry_plan(0U, 4000000U, &rb, &rbo) && rb == 4000000U && rbo == 0U);
	assert(wuji_bt_auto_retry_plan(1U, 4000000U, &rb, &rbo) && rb == 3000000U && rbo == 2000U);
	assert(wuji_bt_auto_retry_plan(2U, 4000000U, &rb, &rbo) && rb == 115200U && rbo == 5000U);

	assert(wuji_bt_auto_retry_plan(0U, 3000000U, &rb, &rbo) && rb == 3000000U && rbo == 0U);
	assert(wuji_bt_auto_retry_plan(1U, 3000000U, &rb, &rbo) && rb == 115200U && rbo == 2000U);
	assert(wuji_bt_auto_retry_plan(2U, 3000000U, &rb, &rbo) && rb == 115200U && rbo == 5000U);

	assert(wuji_bt_auto_retry_plan(0U, 2000000U, &rb, &rbo) && rb == 2000000U && rbo == 0U);
	assert(wuji_bt_auto_retry_plan(1U, 2000000U, &rb, &rbo) && rb == 115200U && rbo == 2000U);
	assert(wuji_bt_auto_retry_plan(2U, 2000000U, &rb, &rbo) && rb == 115200U && rbo == 5000U);

	assert(wuji_bt_auto_retry_plan(0U, 115200U, &rb, &rbo) && rb == 115200U && rbo == 0U);
	assert(wuji_bt_auto_retry_plan(1U, 115200U, &rb, &rbo) && rb == 115200U && rbo == 2000U);
	assert(wuji_bt_auto_retry_plan(2U, 115200U, &rb, &rbo) && rb == 115200U && rbo == 5000U);
	assert(!wuji_bt_auto_retry_plan(3U, 115200U, &rb, &rbo) && rb == 0U && rbo == 0U);

	printf("[PASS] test_wifi_coex_wait_fsm\n");
}

/* ---- 8. In-Kernel HCI TX Filter (0x2001 BLE 5.x Mask + 0x200B/0x2041 Coex Clamp) ---- */

struct tx_cap {
	uint8_t  out[512];
	size_t   len;
	uint32_t cmd_hooks;
	uint32_t widened_hooks;
	uint32_t clamped_hooks;
	uint16_t ops[16];
};

static int tx_cap_emit(void *ctx, const uint8_t *data, size_t len) {
	struct tx_cap *c = (struct tx_cap *)ctx;
	assert(c->len + len <= sizeof(c->out));
	memcpy(c->out + c->len, data, len);
	c->len += len;
	return 0;
}

static void tx_cap_hook(void *ctx, uint16_t op, const uint8_t *h4, size_t h4_len,
                        bool widened, uint64_t orig_m, uint64_t new_m, bool clamped) {
	struct tx_cap *c = (struct tx_cap *)ctx;
	assert(h4 != NULL && h4_len >= 4U && h4[0] == 1U);
	if (c->cmd_hooks < 16U) c->ops[c->cmd_hooks] = op;
	c->cmd_hooks++;
	if (widened) {
		assert(op == WUJI_BT_HCI_OP_LE_SET_EVENT_MASK);
		assert((new_m & WUJI_BT_LE_EVENT_MASK_BLE5) == WUJI_BT_LE_EVENT_MASK_BLE5);
		assert(new_m != orig_m);
		c->widened_hooks++;
	}
	if (clamped) {
		assert(op == WUJI_BT_HCI_OP_LE_SET_SCAN_PARAMS || op == WUJI_BT_HCI_OP_LE_SET_EXT_SCAN_PARAMS);
		c->clamped_hooks++;
	}
}

static void test_hci_tx_filter(void) {
	/* 1) HCI_LE_Set_Event_Mask (0x2001) widening */
	uint8_t mask_cmd[11] = { 0x01, 0x20, 0x08, 0x1F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
	uint64_t orig_m = 0ULL, new_m = 0ULL;
	assert(wuji_bt_hci_widen_le_event_mask(mask_cmd, sizeof(mask_cmd), &orig_m, &new_m));
	assert(orig_m == 0x1FULL && new_m == 0x0086FA7FULL);
	assert(mask_cmd[3] == 0x7FU && mask_cmd[4] == 0xFAU && mask_cmd[5] == 0x86U && mask_cmd[6] == 0x00U);
	/* Second call on already-widened mask is a no-op */
	assert(!wuji_bt_hci_widen_le_event_mask(mask_cmd, sizeof(mask_cmd), &orig_m, &new_m));
	assert(orig_m == 0x0086FA7FULL && new_m == 0x0086FA7FULL);
	/* Preserve host-requested high bits */
	uint8_t hi_mask[11] = { 0x01, 0x20, 0x08, 0x1F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80 };
	assert(wuji_bt_hci_widen_le_event_mask(hi_mask, sizeof(hi_mask), &orig_m, &new_m));
	assert(new_m == 0x800000000086FA7FULL && hi_mask[10] == 0x80U);
	/* Reject malformed/wrong opcode */
	assert(!wuji_bt_hci_widen_le_event_mask(mask_cmd, 10U, NULL, NULL));
	uint8_t wrong_op[11] = { 0x02, 0x20, 0x08, 0x1F, 0, 0, 0, 0, 0, 0, 0 };
	assert(!wuji_bt_hci_widen_le_event_mask(wrong_op, sizeof(wrong_op), NULL, NULL));

	/* 2) Legacy HCI_LE_Set_Scan_Parameters (0x200B) coex clamp */
	uint8_t leg_pass[10] = { 0x0B, 0x20, 0x07, 0x00, 0x60, 0x00, 0x30, 0x00, 0x01, 0x00 };
	assert(!wuji_bt_hci_coex_clamp_le_scan(leg_pass, sizeof(leg_pass), false));
	assert(wuji_bt_hci_coex_clamp_le_scan(leg_pass, sizeof(leg_pass), true));
	/* Passive: win 48 -> 16 (10ms), interval 96 -> 160 (0x00A0, <=10% duty) */
	assert(leg_pass[4] == 0xA0U && leg_pass[5] == 0x00U && leg_pass[6] == 0x10U && leg_pass[7] == 0x00U);
	assert(!wuji_bt_hci_coex_clamp_le_scan(leg_pass, sizeof(leg_pass), true));

	uint8_t leg_act[10] = { 0x0B, 0x20, 0x07, 0x01, 0x20, 0x00, 0x20, 0x00, 0x01, 0x00 };
	assert(wuji_bt_hci_coex_clamp_le_scan(leg_act, sizeof(leg_act), true));
	/* Active: win 32 -> 16 (10ms), interval 32 -> 80 (0x0050, <=20% duty) */
	assert(leg_act[4] == 0x50U && leg_act[5] == 0x00U && leg_act[6] == 0x10U && leg_act[7] == 0x00U);

	/* Tiny nonzero window floored to 4 (2.5ms) -> passive interval >= 40 (0x0028) */
	uint8_t leg_tiny[10] = { 0x0B, 0x20, 0x07, 0x00, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00 };
	assert(wuji_bt_hci_coex_clamp_le_scan(leg_tiny, sizeof(leg_tiny), true));
	assert(leg_tiny[4] == 0x28U && leg_tiny[5] == 0x00U && leg_tiny[6] == 0x04U && leg_tiny[7] == 0x00U);

	/* 3) Extended HCI_LE_Set_Extended_Scan_Parameters (0x2041) dual PHY (1M + Coded) */
	uint8_t ext_dual[16] = {
		0x41, 0x20, 0x0D, 0x01, 0x00, 0x05,
		0x00, 0x60, 0x00, 0x30, 0x00, /* 1M passive: 96/48 -> 160/16 */
		0x01, 0x20, 0x00, 0x20, 0x00, /* Coded active: 32/32 -> 80/16 */
	};
	assert(wuji_bt_hci_coex_clamp_le_scan(ext_dual, sizeof(ext_dual), true));
	assert(ext_dual[7] == 0xA0U && ext_dual[8] == 0x00U && ext_dual[9] == 0x10U && ext_dual[10] == 0x00U);
	assert(ext_dual[12] == 0x50U && ext_dual[13] == 0x00U && ext_dual[14] == 0x10U && ext_dual[15] == 0x00U);
	/* Reject unsupported PHY bit 0x02 or bad length */
	uint8_t ext_bad[11] = { 0x41, 0x20, 0x08, 0x01, 0x00, 0x02, 0x01, 0x20, 0x00, 0x20, 0x00 };
	assert(!wuji_bt_hci_coex_clamp_le_scan(ext_bad, sizeof(ext_bad), true));

	/* 4) Streaming H4 TX filter across 1-byte chunks with interleaved CMD + ACL + SCO + ISO */
	const uint8_t stream[] = {
		/* HCI_Reset (4 B) */
		0x01, 0x03, 0x0C, 0x00,
		/* HCI_LE_Set_Event_Mask 0x1F (12 B) -> widened to 0x0086FA7F */
		0x01, 0x01, 0x20, 0x08, 0x1F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		/* ACL frame whose payload mimics 0x01 0x01 0x20 0x08 ... (16 B) -> untouched! */
		0x02, 0x01, 0x20, 0x0B, 0x00,
		0x01, 0x01, 0x20, 0x08, 0x1F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		/* HCI_LE_Set_Extended_Scan_Parameters 1M active (12 B) -> clamped to 80/16 */
		0x01, 0x41, 0x20, 0x08, 0x01, 0x00, 0x01, 0x01, 0x30, 0x00, 0x30, 0x00,
		/* SCO (6 B) + ISO (7 B) + unknown byte (1 B) */
		0x03, 0x10, 0x00, 0x02, 0xAA, 0xBB,
		0x05, 0x20, 0x00, 0x02, 0x00, 0xCC, 0xDD,
		0x99,
	};
	struct wuji_bt_tx_filter f;
	wuji_bt_tx_filter_init(&f);
	struct tx_cap cap;
	memset(&cap, 0, sizeof(cap));
	for (size_t i = 0U; i < sizeof(stream); ++i) {
		assert(wuji_bt_tx_filter_feed(&f, stream + i, 1U, true, tx_cap_emit, tx_cap_hook, &cap) == 0);
	}
	assert(cap.len == sizeof(stream));
	assert(f.cmds_seen == 3U && f.le_mask_widens == 1U && f.coex_clamps == 1U);
	assert(cap.cmd_hooks == 3U && cap.widened_hooks == 1U && cap.clamped_hooks == 1U);
	assert(cap.ops[0] == 0x0C03U && cap.ops[1] == 0x2001U && cap.ops[2] == 0x2041U);
	/* Verify 0x2001 widened at offset 8..10 */
	assert(cap.out[8] == 0x7FU && cap.out[9] == 0xFAU && cap.out[10] == 0x86U);
	/* Verify ACL payload at offset 21..31 was NOT modified */
	assert(memcmp(cap.out + 16, stream + 16, 16U) == 0);
	/* Verify 0x2041 clamped at offset 32..43 (interval=0x0050, win=0x0010) */
	assert(cap.out[40] == 0x50U && cap.out[41] == 0x00U && cap.out[42] == 0x10U && cap.out[43] == 0x00U);
	/* Verify SCO + ISO + unknown byte preserved verbatim */
	assert(memcmp(cap.out + 44, stream + 44, 14U) == 0);

	/* Partial command followed by disconnect reset preserves cumulative stats */
	const uint8_t partial[3] = { 0x01, 0x01, 0x20 };
	assert(wuji_bt_tx_filter_feed(&f, partial, sizeof(partial), true, tx_cap_emit, tx_cap_hook, &cap) == 0);
	assert(f.cmd_len == 3U && f.type == 1U);
	wuji_bt_tx_filter_reset_frame(&f);
	assert(f.cmd_len == 0U && f.type == 0U && f.cmds_seen == 3U && f.le_mask_widens == 1U && f.coex_clamps == 1U);

	printf("[PASS] test_hci_tx_filter (0x2001 BLE 5.x mask + 0x200B/0x2041 coex + streaming H4)\n");
}

/* ---- 9. IBS Keep-Awake SLEEP_IND (0xFE) Suppression ---- */

static void test_ibs_sleep_suppression(void) {
	const uint8_t sleep_ind[1] = { WUJI_BT_IBS_SLEEP_IND };
	const uint8_t wake_ind[1]  = { WUJI_BT_IBS_WAKE_IND };
	const uint8_t wake_ack[1]  = { WUJI_BT_IBS_WAKE_ACK };
	const uint8_t two_sleep[2] = { WUJI_BT_IBS_SLEEP_IND, WUJI_BT_IBS_SLEEP_IND };
	const uint8_t h4_reset[4]  = { 0x01U, 0x03U, 0x0CU, 0x00U };
	const uint8_t h4_fe_hdr[4] = { WUJI_BT_IBS_SLEEP_IND, 0x03U, 0x0CU, 0x00U };

	/* Only 1-byte 0xFE with keep_awake && ready_powered is suppressed */
	assert(wuji_bt_should_suppress_ibs_sleep(true, true, sleep_ind, 1U));
	assert(!wuji_bt_should_suppress_ibs_sleep(false, true, sleep_ind, 1U));
	assert(!wuji_bt_should_suppress_ibs_sleep(true, false, sleep_ind, 1U));
	assert(!wuji_bt_should_suppress_ibs_sleep(false, false, sleep_ind, 1U));

	/* NULL / empty / multi-byte buffers never suppressed */
	assert(!wuji_bt_should_suppress_ibs_sleep(true, true, NULL, 1U));
	assert(!wuji_bt_should_suppress_ibs_sleep(true, true, sleep_ind, 0U));
	assert(!wuji_bt_should_suppress_ibs_sleep(true, true, two_sleep, sizeof(two_sleep)));
	assert(!wuji_bt_should_suppress_ibs_sleep(true, true, h4_reset, sizeof(h4_reset)));
	assert(!wuji_bt_should_suppress_ibs_sleep(true, true, h4_fe_hdr, sizeof(h4_fe_hdr)));

	/* 0xFD (WAKE_IND) and 0xFC (WAKE_ACK) never suppressed */
	assert(!wuji_bt_should_suppress_ibs_sleep(true, true, wake_ind, 1U));
	assert(!wuji_bt_should_suppress_ibs_sleep(true, true, wake_ack, 1U));

	printf("[PASS] test_ibs_sleep_suppression\n");
}

int main(void) {
	test_gcc_52018_arbiter();
	test_wcn_power_refcount();
	test_bt_allowlist_and_mapper();
	test_synthetic_fat12();
	test_real_stock_bluetooth_a();
	test_qup3_se5_clocks();
	test_tlmm_mac_edl_and_scan();
	test_console_bt_cmd();
	test_wifi_coex_wait_fsm();
	test_hci_tx_filter();
	test_ibs_sleep_suppression();
	printf("test_wuji_bt: ALL PASSED\n");
	return 0;
}
