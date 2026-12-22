/* Host ASan+UBSan unit test for Goodix GT9976N SPI framing, Berlin-D + THP centroid parsing,
 * coordinate mapping, button debouncer + chord, and Apple 21H461 IOHIDEventDriver reports. */
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "wuji_goodix_proto.c"

static void
wr_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)(v >> 8);
}

static void
wr_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)((v >> 8) & 0xFFU);
	p[2] = (uint8_t)((v >> 16) & 0xFFU);
	p[3] = (uint8_t)((v >> 24) & 0xFFU);
}


static void
test_cmd_db_and_spmi_v8_v7(void)
{
	/* Build a realistic stock cmd-db.ko binary image (ver@+0x00, magic@+0x04, rsc_hdr[8]@+0x08 stride 0x10,
	 * data@+0x90, entries stride 0x18 with addr@+0x10). */
	uint8_t db[512];
	memset(db, 0, sizeof(db));
	/* version = 1, magic = 0x0C0330DB */
	db[0] = 1;
	db[4] = 0xDB; db[5] = 0x30; db[6] = 0x03; db[7] = 0x0C;

	/* rsc_hdr[0] @ 0x08: ARC (slv_id=3), hdr_off=0x00, cnt=1 */
	db[0x08] = 3; db[0x09] = 0;
	db[0x0A] = 0; db[0x0B] = 0;
	db[0x0E] = 1; db[0x0F] = 0;
	/* rsc_hdr[1] @ 0x18: VRM (slv_id=4), hdr_off=0x18, cnt=3 */
	db[0x18] = 4; db[0x19] = 0;
	db[0x1A] = 0x18; db[0x1B] = 0;
	db[0x1E] = 3; db[0x1F] = 0;

	/* Entry 0 @ 0x90 (ARC): "cx.lvl" -> 0x30000 */
	memcpy(db + 0x90, "cx.lvl", 6);
	db[0x90 + 0x10] = 0x00; db[0x90 + 0x11] = 0x00; db[0x90 + 0x12] = 0x03;

	/* VRM Entry 0 @ 0xA8: "L1B_E0" -> 0x40100 */
	memcpy(db + 0xA8, "L1B_E0", 6);
	db[0xA8 + 0x10] = 0x00; db[0xA8 + 0x11] = 0x01; db[0xA8 + 0x12] = 0x04;
	/* VRM Entry 1 @ 0xC0: "L4B_E0" -> 0x40400 */
	memcpy(db + 0xC0, "L4B_E0", 6);
	db[0xC0 + 0x10] = 0x00; db[0xC0 + 0x11] = 0x04; db[0xC0 + 0x12] = 0x04;
	/* VRM Entry 2 @ 0xD8: "S2B_E0" -> 0x40200 */
	memcpy(db + 0xD8, "S2B_E0", 6);
	db[0xD8 + 0x10] = 0x00; db[0xD8 + 0x11] = 0x02; db[0xD8 + 0x12] = 0x04;

	struct wuji_cmd_db_info info;
	assert(wuji_cmd_db_parse(db, sizeof(db), "L4B_E0", &info));
	assert(info.magic == WUJI_CMD_DB_MAGIC);
	assert(info.version == 1U);
	assert(info.vrm_count == 3U);
	assert(info.found_slv_id == WUJI_CMD_DB_SLV_VRM);
	assert(info.found_addr == 0x40400U);
	assert(info.l_sample_count == 2U);
	assert(strcmp(info.l_samples[0], "L1B_E0") == 0);
	assert(strcmp(info.l_samples[1], "L4B_E0") == 0);

	/* Missing name returns false but still populates diagnostic L-samples */
	assert(!wuji_cmd_db_parse(db, sizeof(db), "L9Z_NOPE", &info));
	assert(info.vrm_count == 3U && info.l_sample_count == 2U);

	/* Bad magic rejected */
	db[4] = 0x00;
	assert(!wuji_cmd_db_parse(db, sizeof(db), "L4B_E0", &info));

	/* PMIC Arbiter v8 (SM8850, ver >= 0x80000000): ppid in bits [12:0], obsrvr=apid*0x20, chnls=apid*0x200 */
	const uint32_t ver_v8 = 0x80000000U;
	const uint32_t ver_v7 = 0x70000000U;
	uint32_t map_v8[8] = {
		0U,
		0x8000088FU, /* apid 1: SID=8 PID=0x8F (pmh0110 gpio8), owned by EE=2 (AOP/TZ) */
		0x00000013U, /* apid 2: SID=0 PID=0x13 (pmk8850 pon_hlos), owned by EE=1 */
		0x0000088FU, /* apid 3: SID=8 PID=0x8F (pmh0110 gpio8), owned by EE=0 (APPS!) */
		0U, 0U, 0U, 0U
	};
	uint32_t own_v8[8] = { 0U, 2U, 1U, 0U, 0U, 0U, 0U, 0U };

	uint8_t own = 0xFFU;
	/* Must prefer APID 3 (owner==0) over APID 1 (owner==2) for SID=8 PID=0x8F! */
	int32_t apid_avdd = wuji_spmi_arb_select_apid(ver_v8, map_v8, own_v8, 8U, 8U, 0x8FU, 0U, &own);
	assert(apid_avdd == 3 && own == 0U);

	uint32_t off = 0;
	/* v8 chnls (owner==0): apid * 0x200 == 0x600 */
	assert(wuji_spmi_arb_slot_offset(ver_v8, 3U, 0U, false, 0U, 0x400000U, &off) && off == 0x600U);
	/* v8 chnls MUST refuse if owner != ee (prevents XPU SEA!) */
	assert(!wuji_spmi_arb_slot_offset(ver_v8, 1U, 0U, false, 2U, 0x400000U, &off));
	/* v8 obsrvr is read-only safe even when owner != ee: apid * 0x20 */
	int32_t apid_pon = wuji_spmi_arb_select_apid(ver_v8, map_v8, own_v8, 8U, 0U, 0x13U, 0U, &own);
	assert(apid_pon == 2 && own == 1U);
	assert(wuji_spmi_arb_slot_offset(ver_v8, 2U, 0U, true, own, 0x400000U, &off) && off == 0x40U);

	/* v7 fallback: ppid in bits [19:8], stride 0x1000 */
	uint32_t map_v7[4] = { 0U, (0x088FU << 8), 0U, 0U };
	uint32_t own_v7[4] = { 0U, 0U, 0U, 0U };
	assert(wuji_spmi_arb_select_apid(ver_v7, map_v7, own_v7, 4U, 8U, 0x8FU, 0U, &own) == 1 && own == 0U);
	assert(wuji_spmi_arb_slot_offset(ver_v7, 1U, 0U, false, 0U, 0x400000U, &off) && off == 0x1000U);
}

int
main(void)
{
	/* 1. GT9976N SPI 8-byte read / 5-byte write framing */
	uint8_t tx[64];
	assert(wuji_goodix_build_read_tx(0x00010014U, 28U, tx, sizeof(tx)) == 36U);
	assert(tx[0] == 0xF1U && tx[1] == 0x00U && tx[2] == 0x01U && tx[3] == 0x00U && tx[4] == 0x14U);
	assert(tx[5] == 0xFFU && tx[6] == 0xFFU && tx[7] == 0xFFU && tx[35] == 0xFFU);

	uint8_t pat[5] = { 0xAA, 0xAA, 0xAA, 0xAA, 0xAA };
	assert(wuji_goodix_build_write_tx(0x00010000U, pat, 5U, tx, sizeof(tx)) == 10U);
	assert(tx[0] == 0xF0U && tx[1] == 0x00U && tx[2] == 0x01U && tx[3] == 0x00U && tx[4] == 0x00U);
	assert(tx[5] == 0xAAU && tx[9] == 0xAAU);

	/* 2. Version block (0x10014, 28 bytes) valid + bad checksum + all-00/all-FF */
	uint8_t vbuf[28];
	memset(vbuf, 0, sizeof(vbuf));
	struct wuji_goodix_version ver;
	assert(!wuji_goodix_parse_version(vbuf, &ver));
	memset(vbuf, 0xFF, sizeof(vbuf));
	assert(!wuji_goodix_parse_version(vbuf, &ver));

	memset(vbuf, 0, sizeof(vbuf));
	memcpy(vbuf, "BERLIN", 6);
	vbuf[6] = 1; vbuf[7] = 2; vbuf[8] = 3;
	memcpy(vbuf + 10, "9976N", 5);
	vbuf[18] = 0x10; vbuf[19] = 0x20; vbuf[20] = 0x30; vbuf[21] = 0x40;
	wr_le16(vbuf + 26, wuji_goodix_sum16(vbuf, 26));
	assert(wuji_goodix_parse_version(vbuf, &ver));
	assert(strcmp(ver.rom_pid, "BERLIN") == 0);
	assert(strcmp(ver.patch_pid, "9976N") == 0);
	vbuf[26] ^= 1U;
	assert(!wuji_goodix_parse_version(vbuf, &ver));

	/* 3. ic_info (0x10070) v1 packed layout (libgdix_afe.so convert_fw_info) */
	uint8_t ibuf[160];
	memset(ibuf, 0, sizeof(ibuf));
	wr_le16(ibuf, 160U);
	ibuf[3] = 1U; /* v1 packed */
	ibuf[0x1C] = 24U; ibuf[0x1D] = 38U;
	/* 5 frequency arrays at 0x20: counts = 1, 2, 0, 0, 0 -> tail starts at 0x20 + 5 + 6 = 0x2B */
	ibuf[0x20] = 1U; ibuf[0x23] = 2U; ibuf[0x28] = 0U; ibuf[0x29] = 0U; ibuf[0x2A] = 0U;
	wr_le32(ibuf + 0x2B + 0x00, 0x00010174U); /* cmd_addr */
	wr_le32(ibuf + 0x2B + 0x18, 0x00010400U); /* frame_addr */
	wr_le32(ibuf + 0x2B + 0x2C, 0x00010308U); /* touch_data_addr */
	wr_le16(ibuf + 158, wuji_goodix_sum16(ibuf, 158));
	struct wuji_goodix_ic_info ic;
	assert(wuji_goodix_parse_ic_info(ibuf, sizeof(ibuf), &ic));
	assert(ic.valid && ic.length == 160U && ic.frame_addr == 0x10400U);
	assert(ic.drv_num == 24U && ic.sen_num == 38U);
	assert(ic.cmd_addr == 0x10174U && ic.touch_data_addr == 0x10308U);

	/* 4. Berlin-D multi-touch coordinate packet (2 fingers + lift + bad checksum) */
	uint8_t pkt[8 + 2 * 8 + 2];
	memset(pkt, 0, sizeof(pkt));
	pkt[0] = 0x80U; pkt[2] = 2U;
	wr_le16(pkt + 6, wuji_goodix_sum16(pkt, 6));
	/* Finger 0: id=0, raw (8000, 12800) -> disp (800, 1280) */
	pkt[8 + 0] = (0U << 4) | 0U;
	wr_le16(pkt + 8 + 2, 8000U);
	wr_le16(pkt + 8 + 4, 12800U);
	wr_le16(pkt + 8 + 6, 40U);
	/* Finger 1: id=3, raw (16000, 25600) -> disp (1600, 2560) */
	pkt[16 + 0] = (3U << 4) | 0U;
	wr_le16(pkt + 16 + 2, 16000U);
	wr_le16(pkt + 16 + 4, 25600U);
	wr_le16(pkt + 16 + 6, 55U);
	wr_le16(pkt + 24, wuji_goodix_sum16(pkt + 8, 16));

	struct wuji_touch_frame f;
	assert(wuji_goodix_parse_coord_packet(pkt, sizeof(pkt), 16000U, 25600U, false, false, false, &f) == 2);
	assert(f.count == 2 && f.pts[0].id == 0 && f.pts[0].x == 800 && f.pts[0].y == 1280);
	assert(f.pts[1].id == 3 && f.pts[1].x == 1600 && f.pts[1].y == 2560);
	pkt[24] ^= 0xFFU;
	assert(wuji_goodix_parse_coord_packet(pkt, sizeof(pkt), 16000U, 25600U, false, false, false, &f) == -1);

	/* Lift packet (0 fingers) */
	uint8_t lift[8] = { 0x80U, 0, 0, 0, 0, 0, 0, 0 };
	wr_le16(lift + 6, wuji_goodix_sum16(lift, 6));
	assert(wuji_goodix_parse_coord_packet(lift, sizeof(lift), 16000U, 25600U, false, false, false, &f) == 0);
	assert(f.count == 0);

	/* 5. THP 16-byte header + 16+16 warmup + unidirectional polarity + 2-frame debounce + hysteresis */
	uint8_t thdr[16];
	memset(thdr, 0, sizeof(thdr));
	wr_le16(thdr + 3, 2000U);
	wr_le16(thdr + 14, wuji_goodix_sum16(thdr, 14));
	uint16_t flen = 0;
	assert(wuji_goodix_check_thp_hdr(thdr, &flen) && flen == 2000U);

	static struct wuji_thp_tracker tr;
	wuji_thp_tracker_init(&tr, 16U, 10U);
	int16_t grid[16 * 10];
	/* First 16 warmup frames have settling AFE values (8000) -> MUST be discarded */
	for (size_t i = 0; i < 160; i++) grid[i] = 8000;
	for (int k = 0; k < 64; k++) assert(wuji_thp_tracker_process(&tr, grid, 320, &f) == 0 && !tr.base_ready);
	/* Next 16 frames average cleanly to 4000 */
	for (int k = 0; k < 32; k++) {
		int16_t val = (k & 1) ? 4010 : 3990;
		for (size_t i = 0; i < 160; i++) grid[i] = val;
		assert(wuji_thp_tracker_process(&tr, grid, 320, &f) == 0);
	}
	assert(tr.base_ready == 1U && tr.baseline[0] == 4000);

	/* Negative polarity (grid > baseline = anti-touch noise) -> MUST produce 0 touches */
	for (size_t i = 0; i < 160; i++) grid[i] = 4000;
	grid[8 * 10 + 5] = 4800; grid[8 * 10 + 4] = 4400; grid[8 * 10 + 6] = 4400;
	assert(wuji_thp_tracker_process(&tr, grid, 320, &f) == 0 && f.count == 0);
	assert(wuji_thp_tracker_process(&tr, grid, 320, &f) == 0 && f.count == 0);

	/* Single-cell electrical spike (no corroborating neighbors, sum3x3 < 512) -> rejected even across 2 frames */
	for (size_t i = 0; i < 160; i++) grid[i] = 4000;
	grid[5 * 10 + 5] = 3600;
	assert(wuji_thp_tracker_process(&tr, grid, 320, &f) == 0 && f.count == 0);
	assert(wuji_thp_tracker_process(&tr, grid, 320, &f) == 0 && f.count == 0);

	/* Single-cell strong glitch (pos_cells == 1, even if sum3x3 >= press_sum) -> deferred on frame 1 (0 ghosts!) */
	for (size_t i = 0; i < 160; i++) grid[i] = 4000;
	grid[8 * 10 + 5] = 3400; /* peak=600, neighbors=0 -> pos_cells=1 -> pending only */
	assert(wuji_thp_tracker_process(&tr, grid, 320, &f) == 0 && f.count == 0);
	for (size_t i = 0; i < 160; i++) grid[i] = 4000;
	assert(wuji_thp_tracker_process(&tr, grid, 320, &f) == 0 && f.count == 0);

	/* Real 2-finger mutual-cap touch (multi-cell fingertip blobs) -> confirmed IMMEDIATELY on frame 1 with persistent IDs */
	for (size_t i = 0; i < 160; i++) grid[i] = 4000;
	grid[8 * 10 + 5] = 3300; grid[8 * 10 + 4] = 3700; grid[8 * 10 + 6] = 3700;
	grid[3 * 10 + 2] = 3350; grid[3 * 10 + 1] = 3750; grid[3 * 10 + 3] = 3750;
	assert(wuji_thp_tracker_process(&tr, grid, 320, &f) == 2 && f.count == 2); /* frame 1: instant confirm! */
	uint8_t id_a = f.pts[0].id, id_b = f.pts[1].id;
	assert(id_a != id_b);
	/* Move slightly & drop pressure into hysteresis band (peak=220 between release=160 and press=320) -> sustained! */
	for (size_t i = 0; i < 160; i++) grid[i] = 4000;
	grid[9 * 10 + 5] = 3780; grid[9 * 10 + 4] = 3900; grid[9 * 10 + 6] = 3900;
	grid[3 * 10 + 3] = 3760; grid[3 * 10 + 2] = 3880; grid[3 * 10 + 4] = 3880;
	assert(wuji_thp_tracker_process(&tr, grid, 320, &f) == 2);
	assert(f.pts[0].id == id_a && f.pts[1].id == id_b);
	/* Baseline MUST stay frozen during touch */
	assert(tr.baseline[9 * 10 + 5] == 4000);
	/* Lift */
	for (size_t i = 0; i < 160; i++) grid[i] = 4000;
	assert(wuji_thp_tracker_process(&tr, grid, 320, &f) == 0 && f.count == 0);

	/* 6. Button debouncer + Vol+/Vol- -> AC Home chord */
	struct wuji_btn_debouncer deb;
	wuji_btn_debouncer_init(&deb, 2U);
	uint8_t out_b = 0;
	assert(!wuji_btn_debouncer_update(&deb, WUJI_BTN_VOL_UP, &out_b)); /* 1st sample: bounce ignored */
	assert(wuji_btn_debouncer_update(&deb, WUJI_BTN_VOL_UP, &out_b) && out_b == WUJI_BTN_VOL_UP);
	assert(!wuji_btn_debouncer_update(&deb, WUJI_BTN_VOL_UP | WUJI_BTN_VOL_DOWN, &out_b));
	assert(wuji_btn_debouncer_update(&deb, WUJI_BTN_VOL_UP | WUJI_BTN_VOL_DOWN, &out_b) && out_b == WUJI_BTN_HOME);
	assert(!wuji_btn_debouncer_update(&deb, 0, &out_b));
	assert(wuji_btn_debouncer_update(&deb, 0, &out_b) && out_b == 0);

	/* 7. Apple 21H461 HID descriptor + report encoding */
	size_t dlen = 0;
	const uint8_t *desc = wuji_hid_get_report_descriptor(&dlen);
	assert(desc != NULL && dlen > 500U);
	struct wuji_touch_frame tf;
	memset(&tf, 0, sizeof(tf));
	tf.count = 1;
	tf.pts[0].valid = 1; tf.pts[0].id = 2; tf.pts[0].x = 800; tf.pts[0].y = 2400;
	uint8_t trpt[WUJI_HID_TOUCH_RPT_LEN];
	wuji_hid_encode_touch_report(&tf, 0x1234U, trpt);
	assert(trpt[0] == WUJI_HID_REPORT_TOUCH);
	/* Fixed per-ID HID logical collection: id=2 lands at slot 2 (offset 1 + 2*8 = 17) */
	assert(trpt[1] == 0x00U && trpt[2] == 0U); /* unused idle slot 0: TouchValid=0! */
	assert(trpt[17] == 0x07U && trpt[18] == 2U); /* active slot 2: Tip|InRange|Valid, Untouch=0 */
	assert(rd_le16(trpt + 19) == 8000U && rd_le16(trpt + 21) == 24000U); /* 0.1 px subpixel! */
	assert(trpt[9] == 0x00U); /* unused idle slot 1: TouchValid=0! */
	assert(trpt[WUJI_HID_TOUCH_CNT_OFF] == 1U && rd_le16(trpt + WUJI_HID_TOUCH_TIME_OFF) == 0x1234U);

	uint8_t brpt[WUJI_HID_BUTTON_RPT_LEN];
	wuji_hid_encode_button_report(WUJI_BTN_VOL_UP | WUJI_BTN_POWER, brpt);
	assert(brpt[0] == WUJI_HID_REPORT_BUTTONS && brpt[1] == (WUJI_BTN_VOL_UP | WUJI_BTN_POWER));

	test_cmd_db_and_spmi_v8_v7();

	/* 9. SM8850 TLMM eGPIO ownership bit 11/12 (pinctrl-canoe.ko + pinctrl-msm.ko) */
	/* eGPIO-capable pins (GPIO 7, 48..51) have bit 11=1 -> MUST set bit 12 (0x1000) for APPS TLMM */
	assert(wuji_tlmm_build_gpio_cfg(0x0B40U, true,  0U, 5U) == 0x1340U);
	assert(wuji_tlmm_build_gpio_cfg(0x0940U, false, 0U, 5U) == 0x1140U);
	assert(wuji_tlmm_build_gpio_cfg(0x1B40U, true,  3U, 2U) == 0x1283U);
	/* Non-eGPIO pins (GPIO 101 Vol+, GPIO 158 IRQ) have bit 11=0 -> bit 12 stays 0 */
	assert(wuji_tlmm_build_gpio_cfg(0x0003U, false, 3U, 0U) == 0x0003U);
	assert(wuji_tlmm_build_gpio_cfg(0x0000U, true,  0U, 5U) == 0x0340U);

	/* 10. Real TB324ZC GT9976N ic_info v2 TLV (len=229, buf[3]==2, rec 0x14/0x78/0xA0/0x12C) */
	{
		uint8_t icv2[229];
		memset(icv2, 0, sizeof(icv2));
		wr_le16(icv2 + 0, 229U);
		icv2[3] = 2U; /* info_version_id == 2 -> TLV */
		size_t off = 12U;
		/* rec 0x14: len=8, drv=28, sen=44 */
		wr_le32(icv2 + off, (0x14U << 20) | 8U);
		icv2[off + 4] = 28U; icv2[off + 5] = 44U;
		off += 8U;
		/* rec 0x78: len=26, cmd_addr=0x10174 at p+0, fw_buf=0x11000 at p+0x12 */
		wr_le32(icv2 + off, (0x78U << 20) | 26U);
		wr_le32(icv2 + off + 4U + 0x00U, 0x10174U);
		wr_le32(icv2 + off + 4U + 0x12U, 0x11000U);
		off += 26U;
		/* rec 0xA0: len=24, frame_addr=0x10400 at p+0, frame_len=2800 at p+4, touch_data=0x10308 at p+7, max=16000x25600 at p+0x0F */
		wr_le32(icv2 + off, (0xA0U << 20) | 24U);
		wr_le32(icv2 + off + 4U + 0x00U, 0x10400U);
		wr_le16(icv2 + off + 4U + 0x04U, 2800U);
		wr_le32(icv2 + off + 4U + 0x07U, 0x10308U);
		wr_le16(icv2 + off + 4U + 0x0FU, 16000U);
		wr_le16(icv2 + off + 4U + 0x11U, 25600U);
		off += 24U;
		/* rec 0x12C: len=64, mutual_raw=0x12000 at p+0, esd=0x1017C at p+0x36 */
		wr_le32(icv2 + off, (0x12CU << 20) | 64U);
		wr_le32(icv2 + off + 4U + 0x00U, 0x12000U);
		wr_le32(icv2 + off + 4U + 0x36U, 0x1017CU);
		off += 64U;
		uint16_t csum = wuji_goodix_sum16(icv2, 227U);
		wr_le16(icv2 + 227U, csum);

		struct wuji_goodix_ic_info parsed;
		assert(wuji_goodix_parse_ic_info(icv2, sizeof(icv2), &parsed));
		assert(parsed.valid && parsed.length == 229U && parsed.info_ver == 2U);
		assert(parsed.drv_num == 28U && parsed.sen_num == 44U);
		assert(parsed.cmd_addr == 0x10174U && parsed.fw_buf_addr == 0x11000U);
		assert(parsed.frame_addr == 0x10400U && parsed.frame_len == 2800U);
		assert(parsed.touch_data_addr == 0x10308U);
		assert(parsed.max_x == 16000U && parsed.max_y == 25600U);
		assert(parsed.mutual_raw_addr == 0x12000U && parsed.esd_addr == 0x1017CU);
	}

	/* 11. GT9976N THP4 torn-frame tail-seq guard + 0x000A/0x000B + 44x28 3x3 centroid & idle drift */
	{
		static uint8_t pkt[16U + 20U + 12U + 44U * 28U * 2U + 8U];
		memset(pkt, 0, sizeof(pkt));
		pkt[0] = 0x80U;
		wr_le16(pkt + 1U, 0x1234U); /* head_seq */
		wr_le16(pkt + 3U, (uint16_t)sizeof(pkt));
		pkt[10] = 2U; /* 2 sub-packages: 0x0014 self (20B) then 0x000A mutual (12 + 2464B) */
		wr_le16(pkt + 14U, wuji_goodix_sum16(pkt, 14U));
		wr_le16(pkt + 16U, 20U);
		wr_le16(pkt + 18U, GT9976_THP_PKG_SELF);
		size_t moff = 36U;
		wr_le16(pkt + moff, (uint16_t)(12U + 44U * 28U * 2U));
		wr_le16(pkt + moff + 2U, GT9976_THP_PKG_MUTUAL);
		int16_t *cells = (int16_t *)(pkt + moff + 12U);
		for (size_t i = 0; i < 44U * 28U; i++) cells[i] = 5000;

		/* Torn frame: tail_seq != head_seq -> MUST be rejected! */
		wr_le16(pkt + sizeof(pkt) - 6U, 0x1235U);
		struct wuji_thp_frame_meta meta;
		assert(!wuji_goodix_validate_thp_frame(pkt, sizeof(pkt), &meta));
		assert(meta.head_seq == 0x1234U && meta.tail_seq == 0x1235U);
		assert(wuji_goodix_extract_thp_mutual_ex(pkt, sizeof(pkt), 44U, 28U, &meta) == NULL);

		/* Matching tail_seq == head_seq -> accepted! */
		wr_le16(pkt + sizeof(pkt) - 6U, 0x1234U);
		uint16_t flen44 = 0;
		assert(wuji_goodix_check_thp_hdr(pkt, &flen44) && flen44 == sizeof(pkt));
		const int16_t *mut = wuji_goodix_extract_thp_mutual_ex(pkt, flen44, 44U, 28U, &meta);
		assert(mut == cells && meta.pkg_type == GT9976_THP_PKG_MUTUAL && meta.sub_cnt == 2U);

		/* 0x000B dual mutual sub-package is also accepted */
		wr_le16(pkt + moff + 2U, GT9976_THP_PKG_MUTUAL_EX);
		assert(wuji_goodix_extract_thp_mutual_ex(pkt, flen44, 44U, 28U, &meta) == cells);
		assert(meta.pkg_type == GT9976_THP_PKG_MUTUAL_EX);
		wr_le16(pkt + moff + 2U, GT9976_THP_PKG_MUTUAL);

		static struct wuji_thp_tracker tr44;
		wuji_thp_tracker_init(&tr44, 44U, 28U);
		struct wuji_touch_frame f44;
		/* 16 warmup discard + 16 baseline average = 32 frames */
		for (int k = 0; k < 96; k++) assert(wuji_thp_tracker_process(&tr44, mut, WUJI_THP_PRESS_PEAK, &f44) == 0);
		assert(tr44.base_ready == 1U && tr44.last_base_avg == 5000);

		/* Quiet-only slow 1/32 Q5 IIR idle drift (+32 global shift): CMR cancels net to 0 while Q5 IIR tracks! */
		for (size_t i = 0; i < 44U * 28U; i++) cells[i] = 5032;
		assert(wuji_thp_tracker_process(&tr44, mut, WUJI_THP_PRESS_PEAK, &f44) == 0);
		assert(tr44.baseline[0] == 5001 && tr44.last_cm_offset == -32 && tr44.last_idle_maxd == 0);
		for (size_t i = 0; i < 44U * 28U; i++) { cells[i] = 5000; tr44.baseline[i] = 5000; }

		/* Whole-frame glitch (>30% cells jump >2000) -> discarded with 0 ghost touches */
		for (size_t i = 0; i < 44U * 28U; i++) cells[i] = 2000;
		assert(wuji_thp_tracker_process(&tr44, mut, WUJI_THP_PRESS_PEAK, &f44) == 0 && tr44.glitch_drops == 1U);
		for (size_t i = 0; i < 44U * 28U; i++) cells[i] = 5000;

		/* Simulate mutual-capacitance finger drop (-800 at center row 22, col 14) -> instant frame-1 confirm */
		cells[22U * 28U + 14U] = 4200;
		cells[22U * 28U + 13U] = 4600;
		cells[22U * 28U + 15U] = 4600;
		assert(wuji_thp_tracker_process(&tr44, mut, WUJI_THP_PRESS_PEAK, &f44) == 1); /* frame 1: instant confirm! */
		/* Expected exact center: col 14/27 * 1600 = 830, row 22/43 * 2560 = 1310 */
		assert(f44.count == 1U && f44.pts[0].x >= 820U && f44.pts[0].x <= 840U);
		assert(f44.pts[0].y >= 1300U && f44.pts[0].y <= 1320U);

		/* Edge touch at top-left (r=0, c=0) reaches near (0,0) via edge extrapolation */
		for (size_t i = 0; i < 44U * 28U; i++) cells[i] = 5000;
		assert(wuji_thp_tracker_process(&tr44, mut, WUJI_THP_PRESS_PEAK, &f44) == 0);
		cells[0] = 4100; cells[1] = 4700; cells[28] = 4700;
		assert(wuji_thp_tracker_process(&tr44, mut, WUJI_THP_PRESS_PEAK, &f44) == 1);
		assert(f44.pts[0].x <= 25U && f44.pts[0].y <= 25U);
	}
	/* 12. r36 fail_reason diagnostics (1=hdrsum, 2=flen, 3=seq, 4=sub) & TLMM func mux EGPIO preservation */
	{
		uint8_t bad[64];
		memset(bad, 0, sizeof(bad));
		bad[0] = 0x80U; wr_le16(bad + 1U, 0x0102U); wr_le16(bad + 3U, 64U); bad[10] = 1U;
		wr_le16(bad + 14U, (uint16_t)(wuji_goodix_sum16(bad, 14U) ^ 1U));
		struct wuji_thp_frame_meta m;
		assert(!wuji_goodix_validate_thp_frame(bad, sizeof(bad), &m) && m.fail_reason == WUJI_THP_FAIL_HDRSUM);

		wr_le16(bad + 3U, 4000U); /* flen > buffer */
		wr_le16(bad + 14U, wuji_goodix_sum16(bad, 14U));
		assert(!wuji_goodix_validate_thp_frame(bad, sizeof(bad), &m) && m.fail_reason == WUJI_THP_FAIL_FLEN);

		wr_le16(bad + 3U, 64U);
		wr_le16(bad + 14U, wuji_goodix_sum16(bad, 14U));
		wr_le16(bad + 64U - 6U, 0x0105U); /* tail_seq != head_seq */
		assert(!wuji_goodix_validate_thp_frame(bad, sizeof(bad), &m) && m.fail_reason == WUJI_THP_FAIL_SEQ);
		assert(m.head_seq == 0x0102U && m.tail_seq == 0x0105U);

		wr_le16(bad + 64U - 6U, 0x0102U); /* valid seq, but no 0x000A sub-package */
		wr_le16(bad + 16U, 20U); wr_le16(bad + 18U, GT9976_THP_PKG_SELF);
		assert(wuji_goodix_extract_thp_mutual_ex(bad, sizeof(bad), 44U, 28U, &m) == NULL && m.fail_reason == WUJI_THP_FAIL_SUB);

		/* GPIO 48..51 qup4_se0_l0..l3: func=1, pull=0, drv=2 (6mA), preserve EGPIO_ENABLE (bit 12) */
		assert(wuji_tlmm_build_func_cfg(0x1B40U, 1U, 0U, 2U) == 0x1084U);
		assert(wuji_tlmm_build_func_cfg(0x0940U, 1U, 0U, 2U) == 0x1084U);
		assert(wuji_tlmm_build_func_cfg(0x0000U, 1U, 0U, 2U) == 0x0084U);
	}
	/* 13. r37 Real-size 3,402-byte THP4 frame (sub=7) + 3,410-byte SPI TX builder */
	{
		static uint8_t tx3410[3402U + GT9976_SPI_RD_PREFIX];
		size_t txn = wuji_goodix_build_read_tx(0x00010474U, 3402U, tx3410, sizeof(tx3410));
		assert(txn == 3402U + GT9976_SPI_RD_PREFIX && tx3410[0] == GT9976_SPI_FLAG_RD);
		assert(tx3410[3] == 0x04U && tx3410[4] == 0x74U);

		/* Realistic 3,402-byte THP4 frame with 7 sub-packages (including 0x000A mutual 44x28) */
		static uint8_t f3402[3402U];
		memset(f3402, 0, sizeof(f3402));
		f3402[0] = 0x80U;
		wr_le16(f3402 + 1U, 0x055AU); /* head_seq */
		wr_le16(f3402 + 3U, 3402U);
		f3402[10] = 7U; /* sub=7 matching real TB324ZC r36 telemetry! */
		wr_le16(f3402 + 14U, wuji_goodix_sum16(f3402, 14U));
		size_t off = 16U;
		/* 5 small aux/self sub-packages before mutual */
		static const uint16_t aux_lens[5]  = { 32U, 158U, 48U, 64U, 120U };
		static const uint16_t aux_types[5] = { 0x0001U, 0x0014U, 0x0028U, 0x0046U, 0x044CU };
		for (int k = 0; k < 5; k++) {
			wr_le16(f3402 + off, aux_lens[k]);
			wr_le16(f3402 + off + 2U, aux_types[k]);
			off += aux_lens[k];
		}
		/* 6th sub-package: 0x000A mutual (12 + 2464 + 10 trailer = 2486B) */
		size_t moff = off;
		wr_le16(f3402 + off, 2486U);
		wr_le16(f3402 + off + 2U, GT9976_THP_PKG_MUTUAL);
		int16_t *g3402 = (int16_t *)(f3402 + off + 12U);
		for (size_t i = 0; i < 44U * 28U; i++) g3402[i] = 4500;
		off += 2486U;
		/* 7th sub-package: remaining aux bytes before 6B tail */
		size_t rem = 3402U - 6U - off;
		wr_le16(f3402 + off, (uint16_t)rem);
		wr_le16(f3402 + off + 2U, 0x0640U);
		wr_le16(f3402 + 3402U - 6U, 0x055AU); /* matching tail_seq */

		struct wuji_thp_frame_meta m3402;
		const int16_t *got = wuji_goodix_extract_thp_mutual_ex(f3402, sizeof(f3402), 44U, 28U, &m3402);
		assert(got == (const int16_t *)(f3402 + moff + 12U));
		assert(m3402.fail_reason == WUJI_THP_FAIL_NONE && m3402.frame_len == 3402U && m3402.sub_cnt == 7U);
		assert(m3402.pkg_type == GT9976_THP_PKG_MUTUAL && m3402.mutual_len == 2486U);
	}
	/* 14. r39: SM8850 GCC RCG2 DFS rate calculator, SPI plan selector, light-tap Down->Up, fast swipe & lift coords */
	{
		/* 14a. Exact gcc-canoe.ko ftbl_gcc_qupv3_wrap1_s4_clk_src entries */
		assert(wuji_gcc_rcg2_dfs_calc_hz(0x00000001U, 0U, 0U) == 19200000U);   /* bi_tcxo / 1 */
		assert(wuji_gcc_rcg2_dfs_calc_hz(0x00000609U, 0U, 0U) == 60000000U);   /* GPLL0_OUT_EVEN 300M / 5 */
		assert(wuji_gcc_rcg2_dfs_calc_hz(0x00000607U, 0U, 0U) == 75000000U);   /* GPLL0_OUT_EVEN 300M / 4 */
		assert(wuji_gcc_rcg2_dfs_calc_hz(0x0000010BU, 0U, 0U) == 100000000U);  /* GPLL0 600M / 6 */
		assert(wuji_gcc_rcg2_dfs_calc_hz(0x00000109U, 0U, 0U) == 120000000U);  /* GPLL0 600M / 5 */
		/* Dual-edge M/N mode (mode=2): 300M * 4 / 25 = 48M -> M=4, N=~(25-4)=~21=0xFFEA */
		assert(wuji_gcc_rcg2_dfs_calc_hz(0x00002601U, 4U, (~21U) & 0xFFFFU) == 48000000U);
		/* Dual-edge M/N mode: 300M * 4 / 15 = 80M -> M=4, N=~(15-4)=~11=0xFFF4 */
		assert(wuji_gcc_rcg2_dfs_calc_hz(0x00002601U, 4U, (~11U) & 0xFFFFU) == 80000000U);

		uint32_t dfs_tbl[WUJI_GCC_DFS_SLOTS] = { 19200000U, 32000000U, 48000000U, 60000000U, 75000000U, 100000000U, 0U, 0U };
		struct wuji_spi_clk_cand plan[WUJI_SPI_CAND_MAX];
		size_t np = wuji_gcc_rcg2_build_spi_plan(dfs_tbl, 20000000U, plan, WUJI_SPI_CAND_MAX);
		assert(np >= 3U);
		/* Best candidate MUST select DFS slot 3 (60 MHz / 3 = 20 MHz, div >= 2) when capped at 20 MHz */
		assert(plan[0].clk_sel == 3U && plan[0].div == 3U && plan[0].actual_hz == 20000000U);
		/* Stock TB324ZC DT max 30 MHz: picks 60M/2=30M when present, or 100M/4=25M on 100M-only slot */
		size_t np30 = wuji_gcc_rcg2_build_spi_plan(dfs_tbl, 30000000U, plan, WUJI_SPI_CAND_MAX);
		assert(np30 >= 3U && plan[0].clk_sel == 3U && plan[0].div == 2U && plan[0].actual_hz == 30000000U);
		uint32_t dfs_100[WUJI_GCC_DFS_SLOTS] = { 19200000U, 100000000U, 0, 0, 0, 0, 0, 0 };
		size_t np25 = wuji_gcc_rcg2_build_spi_plan(dfs_100, 30000000U, plan, WUJI_SPI_CAND_MAX);
		assert(np25 >= 2U && plan[0].clk_sel == 1U && plan[0].div == 4U && plan[0].actual_hz == 25000000U);
		assert(plan[1].clk_sel == 1U && plan[1].div == 5U && plan[1].actual_hz == 20000000U);

		/* Fallback when only slot 0 = 19.2 MHz is populated: offers 9.6 MHz (div=2) AND 19.2 MHz (div=1) */
		uint32_t dfs_19[WUJI_GCC_DFS_SLOTS] = { 19200000U, 0, 0, 0, 0, 0, 0, 0 };
		size_t np19 = wuji_gcc_rcg2_build_spi_plan(dfs_19, 20000000U, plan, WUJI_SPI_CAND_MAX);
		assert(np19 >= 2U);
		bool has_19m = false;
		for (size_t i = 0; i < np19; i++) {
			if (plan[i].clk_sel == 0U && plan[i].div == 1U && plan[i].actual_hz == 19200000U) has_19m = true;
		}
		assert(has_19m);

		/* 14b. Real TB324ZC r38 noise floor (base=9970, idle noise +/-109) -> 0 ghosts;
		 * light tap (peak=210, 3 adjacent cells, sum3x3=370) -> instant Down + stateful Lift-Up! */
		static struct wuji_thp_tracker tr;
		wuji_thp_tracker_init(&tr, 44U, 28U);
		static int16_t g[44U * 28U];
		struct wuji_touch_frame cur, prev;
		memset(&prev, 0, sizeof(prev));
		for (size_t i = 0; i < 44U * 28U; i++) g[i] = 9970;
		for (int k = 0; k < 96; k++) assert(wuji_thp_tracker_process(&tr, g, WUJI_THP_PRESS_PEAK, &cur) == 0);
		/* Idle noise +/-109 everywhere -> MUST produce 0 touches */
		for (uint8_t r = 0; r < 44U; r++) for (uint8_t c = 0; c < 28U; c++) g[(size_t)r * 28U + c] = (int16_t)(9970 + (((r ^ c) & 1U) ? 109 : -109));
		assert(wuji_thp_tracker_process(&tr, g, WUJI_THP_PRESS_PEAK, &cur) == 0 && cur.count == 0U);
		assert(tr.last_idle_maxd == 109);

		/* Light quick tap at (row=30, col=7): peak=210 (175..224) -> frame 1 pending (blocks EMI), frame 2 Down! */
		for (size_t i = 0; i < 44U * 28U; i++) g[i] = 9970;
		g[30U * 28U + 7U] = 9970 - 210;
		g[30U * 28U + 6U] = 9970 - 80;
		g[30U * 28U + 8U] = 9970 - 80;
		assert(wuji_thp_tracker_process(&tr, g, WUJI_THP_PRESS_PEAK, &cur) == 0 && cur.count == 0U);
		assert(wuji_thp_tracker_process(&tr, g, WUJI_THP_PRESS_PEAK, &cur) == 1 && cur.count == 1U);
		assert(tr.max_peak_diff >= 210);
		uint16_t tap_x_sub = cur.pts[0].x_sub, tap_y_sub = cur.pts[0].y_sub;
		uint8_t tap_id = cur.pts[0].id;
		uint8_t rpt_down[WUJI_HID_TOUCH_RPT_LEN], rpt_up[WUJI_HID_TOUCH_RPT_LEN];
		wuji_hid_encode_touch_report_ex(&cur, &prev, 1000U, rpt_down);
		assert(rpt_down[1U + tap_id * WUJI_HID_TOUCH_SLOT_LEN] == 0x07U && rpt_down[WUJI_HID_TOUCH_CNT_OFF] == 1U);
		prev = cur;

		/* Immediate Lift-Up -> MUST preserve subpixel (tap_x_sub, tap_y_sub) with TipSwitch=0, InRange=0, Untouch=1, Count=0! */
		for (size_t i = 0; i < 44U * 28U; i++) g[i] = 9970;
		assert(wuji_thp_tracker_process(&tr, g, WUJI_THP_PRESS_PEAK, &cur) == 0 && cur.count == 0U);
		wuji_hid_encode_touch_report_ex(&cur, &prev, 1083U, rpt_up);
		uint8_t *slot_up = rpt_up + 1U + (size_t)tap_id * WUJI_HID_TOUCH_SLOT_LEN;
		assert(slot_up[0] == 0x0CU && slot_up[1] == tap_id && rpt_up[WUJI_HID_TOUCH_CNT_OFF] == 0U);
		assert(rd_le16(slot_up + 2U) == tap_x_sub && rd_le16(slot_up + 4U) == tap_y_sub);
		assert(rd_le16(rpt_up + WUJI_HID_TOUCH_TIME_OFF) == 1083U);
		/* Unused slots MUST have TouchValid=0! */
		for (uint8_t s = 0; s < WUJI_TOUCH_MAX_CONTACTS; s++) {
			if (s != tap_id) assert(rpt_up[1U + (size_t)s * WUJI_HID_TOUCH_SLOT_LEN] == 0x00U);
		}
		prev = cur;

		/* 14c. Accelerating 120 Hz fling: 1-row launch -> 2-row -> sustained 3 rows/frame */
		static const uint8_t kSwipeRows[7] = { 10U, 11U, 13U, 16U, 19U, 22U, 25U };
		uint8_t swipe_id = 0xFFU;
		uint16_t prev_y = 0;
		for (uint8_t step = 0; step < 7U; step++) {
			for (size_t i = 0; i < 44U * 28U; i++) g[i] = 9970;
			uint8_t r = kSwipeRows[step];
			g[r * 28U + 14U] = 9970 - 280;
			g[r * 28U + 13U] = 9970 - 110;
			g[r * 28U + 15U] = 9970 - 110;
			assert(wuji_thp_tracker_process(&tr, g, WUJI_THP_PRESS_PEAK, &cur) == 1 && cur.count == 1U);
			if (step == 0U) {
				swipe_id = cur.pts[0].id;
			} else {
				assert(cur.pts[0].id == swipe_id);
				assert(cur.pts[0].y > prev_y);
			}
			prev_y = cur.pts[0].y;
		}
		/* Glitch / torn frame preservation: active slot survives a single glitch frame without lift-up */
		for (size_t i = 0; i < 44U * 28U; i++) g[i] = 5000;
		assert(wuji_thp_tracker_process(&tr, g, WUJI_THP_PRESS_PEAK, &cur) == 1 && cur.pts[0].id == swipe_id);
	}
	/* 15. r41: Common-Mode Rejection (+350 global drift = 0 ghosts), >=5-finger self-heal, 2-tier confirm, palm, top5 & stuck-slot */
	{
		static struct wuji_thp_tracker t41;
		static int16_t g41[44U * 28U];
		struct wuji_touch_frame f41;
		wuji_thp_tracker_init(&t41, 44U, 28U);
		for (size_t i = 0; i < 44U * 28U; i++) g41[i] = 9980;
		for (int k = 0; k < 96; k++) assert(wuji_thp_tracker_process(&t41, g41, WUJI_THP_PRESS_PEAK, &f41) == 0);
		assert(t41.base_ready == 1U);

		/* 15a. Whole-panel +350 common-mode drift (raw drops to 9630 everywhere) -> 0 ghost touches! */
		for (size_t i = 0; i < 44U * 28U; i++) g41[i] = 9980 - 350;
		assert(wuji_thp_tracker_process(&t41, g41, WUJI_THP_PRESS_PEAK, &f41) == 0 && f41.count == 0U);
		assert(t41.last_cm_offset == 350 && t41.last_idle_maxd == 0);
		/* Clear fingertip ON TOP of the +350 drift still confirms immediately on frame 1! */
		g41[20U * 28U + 14U] = 9980 - 350 - 320;
		g41[20U * 28U + 13U] = 9980 - 350 - 140;
		g41[20U * 28U + 15U] = 9980 - 350 - 140;
		assert(wuji_thp_tracker_process(&t41, g41, WUJI_THP_PRESS_PEAK, &f41) == 1 && f41.count == 1U);
		assert(t41.top5_cnt == 5U && t41.top5[0].r == 20U && t41.top5[0].c == 14U && t41.top5[0].net == 320);

		/* Reset grid & lift */
		for (size_t i = 0; i < 44U * 28U; i++) { g41[i] = 9980; t41.baseline[i] = 9980; t41.base_q6[i] = 9980 << 6; }
		assert(wuji_thp_tracker_process(&t41, g41, WUJI_THP_PRESS_PEAK, &f41) == 0);

		/* 15b. Single-cell spike (pos_cells == 1) -> blocked by pos_cells >= 2; 2-cell peak=210 confirms on frame 2 */
		g41[10U * 28U + 10U] = 9980 - 210;
		assert(wuji_thp_tracker_process(&t41, g41, WUJI_THP_PRESS_PEAK, &f41) == 0);
		g41[10U * 28U + 10U] = 9980 - 210;
		g41[10U * 28U + 11U] = 9980 - 120;
		assert(wuji_thp_tracker_process(&t41, g41, WUJI_THP_PRESS_PEAK, &f41) == 0);
		assert(wuji_thp_tracker_process(&t41, g41, WUJI_THP_PRESS_PEAK, &f41) == 1);
		for (size_t i = 0; i < 44U * 28U; i++) g41[i] = 9980;
		assert(wuji_thp_tracker_process(&t41, g41, WUJI_THP_PRESS_PEAK, &f41) == 0);

		/* 15c. Palm blob (7x7 = 49 cells > 28) -> filtered with palm_drops++, 0 contacts! */
		for (int r = 15; r < 22; r++)
			for (int c = 10; c < 17; c++)
				g41[r * 28 + c] = 9980 - 300;
		assert(wuji_thp_tracker_process(&t41, g41, WUJI_THP_PRESS_PEAK, &f41) == 0 && f41.count == 0U);
		assert(t41.palm_drops >= 1U);

		/* 15d. >=5 simultaneous fingers for 15 frames -> anti-stuck safety valve triggers rebal++ & clears slots! */
		for (size_t i = 0; i < 44U * 28U; i++) g41[i] = 9980;
		static const uint8_t fr[6] = { 4, 4, 16, 16, 30, 30 };
		static const uint8_t fc[6] = { 5, 20, 5, 20, 5, 20 };
		for (int p_i = 0; p_i < 6; p_i++) {
			g41[fr[p_i] * 28U + fc[p_i]]      = 9980 - 320;
			g41[fr[p_i] * 28U + fc[p_i] - 1U] = 9980 - 150;
			g41[fr[p_i] * 28U + fc[p_i] + 1U] = 9980 - 150;
		}
		uint32_t prev_rebal = t41.rebal_count;
		for (int k = 0; k < 14; k++) assert(wuji_thp_tracker_process(&t41, g41, WUJI_THP_PRESS_PEAK, &f41) == 6);
		assert(wuji_thp_tracker_process(&t41, g41, WUJI_THP_PRESS_PEAK, &f41) == 0);
		assert(t41.rebal_count == prev_rebal + 1U && t41.base_ready == 0U);
		/* Cleanly re-captures baseline in 32 frames */
		for (size_t i = 0; i < 44U * 28U; i++) g41[i] = 9950;
		for (int k = 0; k < 32; k++) assert(wuji_thp_tracker_process(&t41, g41, WUJI_THP_PRESS_PEAK, &f41) == 0);
		assert(t41.base_ready == 1U && t41.baseline[0] == 9950);

		/* 15e. Runtime hot-tuning thresholds + stuck-slot >10s (1200 frames) auto-lift */
		wuji_thp_tracker_set_thresholds(&t41, 150, 80);
		g41[22U * 28U + 14U] = 9950 - 300;
		g41[22U * 28U + 13U] = 9950 - 140;
		g41[22U * 28U + 15U] = 9950 - 140;
		assert(wuji_thp_tracker_process(&t41, g41, WUJI_THP_PRESS_PEAK, &f41) == 1);
		assert(t41.last_press_peak == 150 && t41.last_release_peak == 80);
		for (int k = 0; k < 1199; k++) assert(wuji_thp_tracker_process(&t41, g41, WUJI_THP_PRESS_PEAK, &f41) == 1);
		/* Frame 1200 stationary -> auto-lifts & locally re-converges baseline! */
		assert(wuji_thp_tracker_process(&t41, g41, WUJI_THP_PRESS_PEAK, &f41) == 0 && f41.count == 0U);
		assert(t41.baseline[22U * 28U + 14U] == 9950 - 300);
	}
	/* 16. r42: TX-major (28x44) -> RX-major (44x28) transpose + live top-left replay + per-TX-line OLED CMR */
	{
		static struct wuji_thp_tracker t42;
		static int16_t raw_tx[28U * 44U];
		static int16_t grid_rx[44U * 28U];
		struct wuji_touch_frame f42;
		wuji_thp_tracker_init(&t42, 44U, 28U);
		for (size_t i = 0; i < 28U * 44U; i++) raw_tx[i] = 10000;
		wuji_goodix_transpose_thp_tx_major(raw_tx, grid_rx, 28U, 44U);
		for (int k = 0; k < 96; k++) assert(wuji_thp_tracker_process(&t42, grid_rx, WUJI_THP_PRESS_PEAK, &f42) == 0);
		assert(t42.base_ready == 1U);

		/* 16a. Replay exact live r41 top-left hold linear indices (44, 88, 89, 132, 133):
		 * Under wrong stride=28 this shattered into 4 phantom fingers; with TX-major transpose
		 * it MUST produce EXACTLY 1 instant contact near top-left (X~124, Y~27)! */
		for (size_t i = 0; i < 28U * 44U; i++) raw_tx[i] = 10000;
		raw_tx[44]  = 10000 - 233; /* tx=1, rx=0 */
		raw_tx[88]  = 10000 - 276; /* tx=2, rx=0 */
		raw_tx[89]  = 10000 - 281; /* tx=2, rx=1 */
		raw_tx[132] = 10000 - 274; /* tx=3, rx=0 */
		raw_tx[133] = 10000 - 259; /* tx=3, rx=1 */
		wuji_goodix_transpose_thp_tx_major(raw_tx, grid_rx, 28U, 44U);
		assert(wuji_thp_tracker_process(&t42, grid_rx, WUJI_THP_PRESS_PEAK, &f42) == 1);
		assert(f42.count == 1U);
		assert(f42.pts[0].x >= 60U && f42.pts[0].x <= 180U);
		assert(f42.pts[0].y <= 80U);
		assert(t42.top5[0].c == 2U && t42.top5[0].r == 1U && t42.top5[0].net == 281);

		/* Lift finger */
		for (size_t i = 0; i < 28U * 44U; i++) raw_tx[i] = 10000;
		wuji_goodix_transpose_thp_tx_major(raw_tx, grid_rx, 28U, 44U);
		assert(wuji_thp_tracker_process(&t42, grid_rx, WUJI_THP_PRESS_PEAK, &f42) == 0 && f42.count == 0U);

		/* 16b. Rolling TX-line OLED scan band (+125 across all 44 RX cells of tx=12) ->
		 * MUST cancel completely to idle_maxd=0, palm_drops=0, rebal=0, count=0! */
		uint32_t palm_before = t42.palm_drops;
		uint32_t rebal_before = t42.rebal_count;
		for (size_t i = 0; i < 28U * 44U; i++) raw_tx[i] = 10000;
		for (uint8_t rx = 0; rx < 44U; rx++) raw_tx[12U * 44U + rx] = 10000 - 125;
		wuji_goodix_transpose_thp_tx_major(raw_tx, grid_rx, 28U, 44U);
		assert(wuji_thp_tracker_process(&t42, grid_rx, WUJI_THP_PRESS_PEAK, &f42) == 0 && f42.count == 0U);
		assert(t42.last_idle_maxd == 0 && t42.palm_drops == palm_before && t42.rebal_count == rebal_before);

		/* 16c. Real finger directly ON TOP of a +125 rolling TX-line OLED band (tx=12, rx=20) ->
		 * MUST still detect cleanly as 1 contact with 0 palm drops! */
		raw_tx[12U * 44U + 20U] = 10000 - 125 - 250;
		raw_tx[12U * 44U + 19U] = 10000 - 125 - 140;
		raw_tx[12U * 44U + 21U] = 10000 - 125 - 140;
		raw_tx[11U * 44U + 20U] = 10000 - 130;
		raw_tx[13U * 44U + 20U] = 10000 - 130;
		wuji_goodix_transpose_thp_tx_major(raw_tx, grid_rx, 28U, 44U);
		assert(wuji_thp_tracker_process(&t42, grid_rx, WUJI_THP_PRESS_PEAK, &f42) == 1 && f42.count == 1U);
		assert(t42.palm_drops == palm_before);

		/* Lift finger */
		for (size_t i = 0; i < 28U * 44U; i++) raw_tx[i] = 10000;
		wuji_goodix_transpose_thp_tx_major(raw_tx, grid_rx, 28U, 44U);
		assert(wuji_thp_tracker_process(&t42, grid_rx, WUJI_THP_PRESS_PEAK, &f42) == 0 && f42.count == 0U);

		/* 16d. r43: Bright-screen bottom-bezel OLED horizontal row band (rx=41..43 offset +118 across all 28 TX) ->
		 * 2D Row+Col CMR MUST cancel to idle_maxd=0, palm_drops=0, count=0! */
		for (size_t i = 0; i < 28U * 44U; i++) raw_tx[i] = 10000;
		for (uint8_t tx = 0; tx < 28U; tx++) {
			raw_tx[(size_t)tx * 44U + 41U] = 10000 - 108;
			raw_tx[(size_t)tx * 44U + 42U] = 10000 - 115;
			raw_tx[(size_t)tx * 44U + 43U] = 10000 - 118;
		}
		wuji_goodix_transpose_thp_tx_major(raw_tx, grid_rx, 28U, 44U);
		assert(wuji_thp_tracker_process(&t42, grid_rx, WUJI_THP_PRESS_PEAK, &f42) == 0 && f42.count == 0U);
		assert(t42.last_idle_maxd == 0 && t42.palm_drops == palm_before);

		/* 16e. r43: Home Indicator bottom-edge finger press (tx=14, rx=43) ON TOP of +118 rx=41..43 OLED band ->
		 * peak=250 >= WUJI_THP_INSTANT_PEAK (225) confirms cleanly on frame 1 with Y >= 2500 and 0 palm drops! */
		raw_tx[14U * 44U + 43U] -= 250;
		raw_tx[13U * 44U + 43U] -= 140;
		raw_tx[15U * 44U + 43U] -= 140;
		raw_tx[14U * 44U + 42U] -= 160;
		wuji_goodix_transpose_thp_tx_major(raw_tx, grid_rx, 28U, 44U);
		assert(wuji_thp_tracker_process(&t42, grid_rx, WUJI_THP_PRESS_PEAK, &f42) == 1 && f42.count == 1U);
		assert(f42.pts[0].y >= 2500U && t42.palm_drops == palm_before);
	}
	/* 17. fix6: Split HID descriptors (zero null-event spam) + 1-frame 2-cell instant tap + per-cell idle tracking */
	{
		size_t tlen = 0, blen = 0;
		const uint8_t *td = wuji_hid_get_touch_report_descriptor(&tlen);
		const uint8_t *bd = wuji_hid_get_button_report_descriptor(&blen);
		assert(td != NULL && tlen > 500U);
		assert(bd != NULL && blen >= 25U && blen < 80U);
		/* Touch descriptor: Digitizer (0x0D/0x04) + minimal unused Consumer Control (0x0C/0x01, Report ID 4)
		 * so 24A446 IOHIDEventDriver 'Peppy Touch Display' matches non-deferred without advertising Keyboard. */
		assert(td[0] == 0x05U && td[1] == 0x0DU && td[2] == 0x09U && td[3] == 0x04U);
		bool td_has_peppy_cons = false;
		for (size_t i = 0; i + 3U < tlen; i++) {
			if (td[i] == 0x05U && td[i + 1U] == 0x0CU && td[i + 2U] == 0x09U && td[i + 3U] == 0x01U) {
				td_has_peppy_cons = true;
			}
			/* Must NOT contain Report ID 2 (WUJI_HID_REPORT_BUTTONS) or Keyboard (0x05 0x07) */
			assert(!(td[i] == 0x85U && td[i + 1U] == WUJI_HID_REPORT_BUTTONS));
			assert(!(td[i] == 0x05U && td[i + 1U] == 0x07U));
		}
		assert(td_has_peppy_cons);
		/* Buttons-only descriptor: pure Consumer Control (0x0C/0x01, Report ID 2), NO Keyboard & NO Digitizer */
		assert(bd[0] == 0x05U && bd[1] == 0x0CU && bd[2] == 0x09U && bd[3] == 0x01U);
		bool bd_has_id2 = false;
		for (size_t i = 0; i + 1U < blen; i++) {
			if (bd[i] == 0x85U && bd[i + 1U] == WUJI_HID_REPORT_BUTTONS) bd_has_id2 = true;
			assert(!(bd[i] == 0x05U && bd[i + 1U] == 0x0DU));
			assert(!(bd[i] == 0x05U && bd[i + 1U] == 0x07U));
		}
		assert(bd_has_id2);

		/* 2-frame confirm on peak=210 with 2 cells (sum3x3=330 >= 270) */
		static struct wuji_thp_tracker t6;
		static int16_t g6[44U * 28U];
		struct wuji_touch_frame f6;
		wuji_thp_tracker_init(&t6, 44U, 28U);
		for (size_t i = 0; i < 44U * 28U; i++) g6[i] = 9900;
		for (int k = 0; k < 96; k++) assert(wuji_thp_tracker_process(&t6, g6, WUJI_THP_PRESS_PEAK, &f6) == 0);
		g6[20U * 28U + 14U] = 9900 - 210;
		g6[20U * 28U + 15U] = 9900 - 120;
		assert(wuji_thp_tracker_process(&t6, g6, WUJI_THP_PRESS_PEAK, &f6) == 0 && f6.count == 0U);
		assert(wuji_thp_tracker_process(&t6, g6, WUJI_THP_PRESS_PEAK, &f6) == 1 && f6.count == 1U);

		/* Per-cell idle baseline tracking: 1 noisy edge cell (net=140) must NOT freeze cell (5,5) drifting by +32 */
		for (size_t i = 0; i < 44U * 28U; i++) g6[i] = 9900;
		assert(wuji_thp_tracker_process(&t6, g6, WUJI_THP_PRESS_PEAK, &f6) == 0);
		int16_t base_before = t6.baseline[5U * 28U + 5U];
		g6[43U * 28U + 0U] = 9900 - 140;
		g6[5U * 28U + 5U]  = 9900 + 32;
		/* Advance past 400 ms confirmed-idle thermal EMA gate (>50 frames * 8 ms) */
		for (int k = 0; k < 80; k++) assert(wuji_thp_tracker_process(&t6, g6, WUJI_THP_PRESS_PEAK, &f6) == 0);
		assert(t6.baseline[5U * 28U + 5U] > base_before);
		assert(t6.baseline[43U * 28U + 0U] == 9900); /* noisy cell >95 NOT baked into baseline */

		/* 17b. fix8: Dock icon tap on row 41..42 must NOT hard-snap to 2560 or enter 32px FromEdgeTip zone (>=2528)! */
		for (size_t i = 0; i < 44U * 28U; i++) g6[i] = 9900;
		g6[41U * 28U + 14U] = 9900 - 280;
		g6[42U * 28U + 14U] = 9900 - 200;
		g6[41U * 28U + 13U] = 9900 - 120;
		g6[41U * 28U + 15U] = 9900 - 120;
		assert(wuji_thp_tracker_process(&t6, g6, WUJI_THP_PRESS_PEAK, &f6) == 1 && f6.count == 1U);
		assert(f6.pts[0].y >= 2420U && f6.pts[0].y < 2528U);
	}
	/* 18. fix21: Keyboard anti-mistouch, velocity-aware slot matching, flat-thumb NMS & pedestal centroid */
	{
		static struct wuji_thp_tracker tk;
		static int16_t gk[44U * 28U];
		struct wuji_touch_frame fk, fk_prev;
		memset(&fk_prev, 0, sizeof(fk_prev));
		wuji_thp_tracker_init(&tk, 44U, 28U);
		for (size_t i = 0; i < 44U * 28U; i++) gk[i] = 10000;
		for (int k = 0; k < 96; k++) assert(wuji_thp_tracker_process(&tk, gk, WUJI_THP_PRESS_PEAK, &fk) == 0);
		assert(tk.base_ready == 1U);

		/* 18a. Rapid two-finger alternating keyboard taps ~180 px apart (col 8 -> col 11, 3.0 cells)
		 * on consecutive frames with ZERO gap frame: MUST emit Lift-Up on key 1 slot + distinct new
		 * slot Touch-Down on key 2 (NO same-slot swipe teleport!). */
		for (size_t i = 0; i < 44U * 28U; i++) gk[i] = 10000;
		gk[32U * 28U + 8U] = 10000 - 320;
		gk[32U * 28U + 7U] = 10000 - 140;
		gk[32U * 28U + 9U] = 10000 - 140;
		assert(wuji_thp_tracker_process(&tk, gk, WUJI_THP_PRESS_PEAK, &fk) == 1 && fk.count == 1U);
		assert(tk.last_press_peak == WUJI_THP_PRESS_PEAK && tk.last_release_peak == WUJI_THP_RELEASE_PEAK);
		assert(wuji_thp_tracker_process(&tk, gk, WUJI_THP_PRESS_PEAK, &fk) == 1 && fk.count == 1U);
		uint8_t key1_id = fk.pts[0].id;
		uint16_t key1_x = fk.pts[0].x; (void)fk.pts[0].y;
		fk_prev = fk;

		/* Next frame: Finger 1 lifts off Key A (col 8) and Finger 2 lands on Key B (col 11, ~178 px away) */
		for (size_t i = 0; i < 44U * 28U; i++) gk[i] = 10000;
		gk[32U * 28U + 11U] = 10000 - 320;
		gk[32U * 28U + 10U] = 10000 - 140;
		gk[32U * 28U + 12U] = 10000 - 140;
		assert(wuji_thp_tracker_process(&tk, gk, WUJI_THP_PRESS_PEAK, &fk) == 1 && fk.count == 1U);
		uint8_t key2_id = fk.pts[0].id;
		uint16_t key2_x = fk.pts[0].x; (void)fk.pts[0].y;
		assert(key2_id != key1_id);
		assert(key2_x >= key1_x + 165U && key2_x <= key1_x + 195U);

		/* Verify HID report encodes BOTH clean Lift-Up (0x0C) on key1_id at (key1_x,key1_y)
		 * AND clean Touch-Down (0x07) on key2_id at (key2_x,key2_y)! */
		uint8_t rpt_alt[WUJI_HID_TOUCH_RPT_LEN];
		wuji_hid_encode_touch_report_ex(&fk, &fk_prev, 2000U, rpt_alt);
		const uint8_t *s1 = rpt_alt + 1U + (size_t)key1_id * WUJI_HID_TOUCH_SLOT_LEN;
		const uint8_t *s2 = rpt_alt + 1U + (size_t)key2_id * WUJI_HID_TOUCH_SLOT_LEN;
		assert(s1[0] == 0x0CU && rd_le16(s1 + 2U) == fk_prev.pts[0].x_sub && rd_le16(s1 + 4U) == fk_prev.pts[0].y_sub);
		assert(s2[0] == 0x07U && rd_le16(s2 + 2U) == fk.pts[0].x_sub && rd_le16(s2 + 4U) == fk.pts[0].y_sub);
		assert(rpt_alt[WUJI_HID_TOUCH_CNT_OFF] == 1U);

		/* 18a-2. Dying-slot rising-peak anti-theft: Finger on col 11 drops sharply (320->165, drop_flag=1),
		 * next frame disappears while fresh peak (310 > 165+100) lands 2.0 cells away (col 13, ~118 px):
		 * MUST emit Lift-Up on key2_id + new distinct slot! */
		for (size_t i = 0; i < 44U * 28U; i++) gk[i] = 10000;
		gk[32U * 28U + 11U] = 10000 - 165;
		gk[32U * 28U + 10U] = 10000 - 70;
		gk[32U * 28U + 12U] = 10000 - 70;
		assert(wuji_thp_tracker_process(&tk, gk, WUJI_THP_PRESS_PEAK, &fk) == 1 && fk.pts[0].id == key2_id);
		for (size_t i = 0; i < 44U * 28U; i++) gk[i] = 10000;
		gk[32U * 28U + 13U] = 10000 - 310;
		gk[32U * 28U + 12U] = 10000 - 140;
		gk[32U * 28U + 14U] = 10000 - 140;
		assert(wuji_thp_tracker_process(&tk, gk, WUJI_THP_PRESS_PEAK, &fk) == 1 && fk.count == 1U);
		assert(fk.pts[0].id != key2_id);

		/* Lift */
		for (size_t i = 0; i < 44U * 28U; i++) gk[i] = 10000;
		assert(wuji_thp_tracker_process(&tk, gk, WUJI_THP_PRESS_PEAK, &fk) == 0);

		/* 18b. Single broad flat-topped thumb with +10 noise ripple -> MUST merge into 1 rock-steady contact! */
		for (size_t i = 0; i < 44U * 28U; i++) gk[i] = 10000;
		gk[30U * 28U + 9U]  = 10000 - 150;
		gk[30U * 28U + 10U] = 10000 - 315;
		gk[30U * 28U + 11U] = 10000 - 295; /* shallow dip on same flat thumb (96% of weaker peak) */
		gk[30U * 28U + 12U] = 10000 - 305;
		gk[30U * 28U + 13U] = 10000 - 150;
		gk[29U * 28U + 10U] = 10000 - 180; gk[29U * 28U + 11U] = 10000 - 190; gk[29U * 28U + 12U] = 10000 - 180;
		gk[31U * 28U + 10U] = 10000 - 180; gk[31U * 28U + 11U] = 10000 - 190; gk[31U * 28U + 12U] = 10000 - 180;
		assert(wuji_thp_tracker_process(&tk, gk, WUJI_THP_PRESS_PEAK, &fk) == 1 && fk.count == 1U);
		uint8_t thumb_id = fk.pts[0].id;
		uint16_t thumb_x1 = fk.pts[0].x;
		/* Center around col 11/27 * 1600 = 652 px */
		assert(thumb_x1 >= 640U && thumb_x1 <= 664U);
		/* Flip +10 noise ripple to opposite side of flat pad -> MUST stay 1 contact with <=4 px stability! */
		gk[30U * 28U + 10U] = 10000 - 305;
		gk[30U * 28U + 12U] = 10000 - 315;
		assert(wuji_thp_tracker_process(&tk, gk, WUJI_THP_PRESS_PEAK, &fk) == 1 && fk.count == 1U);
		assert(fk.pts[0].id == thumb_id);
		int32_t thumb_dx = (int32_t)fk.pts[0].x - (int32_t)thumb_x1;
		if (thumb_dx < 0) thumb_dx = -thumb_dx;
		assert(thumb_dx <= 4);

		/* Lift */
		for (size_t i = 0; i < 44U * 28U; i++) gk[i] = 10000;
		assert(wuji_thp_tracker_process(&tk, gk, WUJI_THP_PRESS_PEAK, &fk) == 0);

		/* 18c. Two genuinely distinct fingers 3 cells apart with valley between them -> MUST stay 2 contacts! */
		for (size_t i = 0; i < 44U * 28U; i++) gk[i] = 10000;
		gk[30U * 28U + 9U]  = 10000 - 320;
		gk[30U * 28U + 8U]  = 10000 - 130;
		gk[30U * 28U + 10U] = 10000 - 120;
		gk[30U * 28U + 11U] = 10000 - 120;
		gk[30U * 28U + 12U] = 10000 - 310;
		gk[30U * 28U + 13U] = 10000 - 130;
		assert(wuji_thp_tracker_process(&tk, gk, WUJI_THP_PRESS_PEAK, &fk) == 2 && fk.count == 2U);
		assert(fk.pts[0].id != fk.pts[1].id);
		/* Even two narrow fingertips 2 cells apart with a deep valley (70 < 65% of 310) stay 2 separate contacts! */
		for (size_t i = 0; i < 44U * 28U; i++) gk[i] = 10000;
		assert(wuji_thp_tracker_process(&tk, gk, WUJI_THP_PRESS_PEAK, &fk) == 0);
		gk[30U * 28U + 9U]  = 10000 - 320;
		gk[30U * 28U + 8U]  = 10000 - 130;
		gk[30U * 28U + 10U] = 10000 - 70; /* deep valley between 2 distinct fingertips */
		gk[30U * 28U + 11U] = 10000 - 310;
		gk[30U * 28U + 12U] = 10000 - 130;
		assert(wuji_thp_tracker_process(&tk, gk, WUJI_THP_PRESS_PEAK, &fk) == 2 && fk.count == 2U);

		/* 18d. Two-thumb closest-pair anti-steal: Left thumb (col 10) & Right thumb (col 12, 2.0 cells apart)
		 * both active; Left thumb lifts -> Right thumb MUST keep its own ID (slot 0 must NOT steal slot 1)! */
		for (size_t i = 0; i < 44U * 28U; i++) gk[i] = 10000;
		assert(wuji_thp_tracker_process(&tk, gk, WUJI_THP_PRESS_PEAK, &fk) == 0);
		gk[32U * 28U + 10U] = 10000 - 320; gk[32U * 28U + 9U]  = 10000 - 140;
		gk[32U * 28U + 11U] = 10000 - 60;
		gk[32U * 28U + 12U] = 10000 - 310; gk[32U * 28U + 13U] = 10000 - 140;
		assert(wuji_thp_tracker_process(&tk, gk, WUJI_THP_PRESS_PEAK, &fk) == 2 && fk.count == 2U);
		uint8_t right_id = (fk.pts[0].x > fk.pts[1].x) ? fk.pts[0].id : fk.pts[1].id;
		/* Left thumb lifts cleanly while Right thumb remains */
		for (size_t i = 0; i < 44U * 28U; i++) gk[i] = 10000;
		gk[32U * 28U + 12U] = 10000 - 310; gk[32U * 28U + 11U] = 10000 - 140; gk[32U * 28U + 13U] = 10000 - 140;
		assert(wuji_thp_tracker_process(&tk, gk, WUJI_THP_PRESS_PEAK, &fk) == 1 && fk.count == 1U);
		assert(fk.pts[0].id == right_id);

		/* 18e. Clean hysteresis (enter=175, exit=90): NO liftoff_drop freeze, NO premature <press_peak release! */
		for (size_t i = 0; i < 44U * 28U; i++) gk[i] = 10000;
		gk[32U * 28U + 12U] = 10000 - 80; gk[32U * 28U + 11U] = 10000 - 40; gk[32U * 28U + 13U] = 10000 - 40;
		assert(wuji_thp_tracker_process(&tk, gk, WUJI_THP_PRESS_PEAK, &fk) == 0 && fk.count == 0U);
		/* Press 340 -> drop 145 (stays tracked & continues moving!) -> drop 125 (still >85, NO premature release!) -> drop 75 (clean release!) */
		for (size_t i = 0; i < 44U * 28U; i++) gk[i] = 10000;
		gk[22U * 28U + 14U] = 10000 - 340; gk[22U * 28U + 13U] = 10000 - 140; gk[22U * 28U + 15U] = 10000 - 140;
		assert(wuji_thp_tracker_process(&tk, gk, WUJI_THP_PRESS_PEAK, &fk) == 1);
		uint16_t start_x_sub = fk.pts[0].x_sub;
		gk[22U * 28U + 14U] = 10000 - 145; gk[22U * 28U + 13U] = 10000 - 20; gk[22U * 28U + 15U] = 10000 - 110;
		assert(wuji_thp_tracker_process(&tk, gk, WUJI_THP_PRESS_PEAK, &fk) == 1);
		assert(fk.pts[0].x_sub > start_x_sub); /* NOT frozen during flick lift-off! */
		uint16_t mid_x_sub = fk.pts[0].x_sub;
		gk[22U * 28U + 14U] = 10000 - 125; gk[22U * 28U + 13U] = 10000 - 10; gk[22U * 28U + 15U] = 10000 - 100;
		assert(wuji_thp_tracker_process(&tk, gk, WUJI_THP_PRESS_PEAK, &fk) == 1);
		assert(fk.pts[0].x_sub >= mid_x_sub); /* preserves flick velocity until clean <=85 release! */
		gk[22U * 28U + 14U] = 10000 - 75; gk[22U * 28U + 13U] = 10000 - 20; gk[22U * 28U + 15U] = 10000 - 40;
		assert(wuji_thp_tracker_process(&tk, gk, WUJI_THP_PRESS_PEAK, &fk) == 0 && fk.count == 0U);

		/* 18f. Pedestal-subtracted sub-cell centroid accuracy with asymmetric hover fringe:
		 * True symmetric fingertip at (22, 14) = 360 (neighbors 120) + asymmetric hover fringe
		 * (65 counts on right diagonals, below ped = 360/5 = 72) -> MUST stay centered within <=2 px of 830! */
		for (size_t i = 0; i < 44U * 28U; i++) gk[i] = 10000;
		gk[22U * 28U + 14U] = 10000 - 360;
		gk[22U * 28U + 13U] = 10000 - 120;
		gk[22U * 28U + 15U] = 10000 - 120;
		gk[21U * 28U + 14U] = 10000 - 120;
		gk[23U * 28U + 14U] = 10000 - 120;
		/* Asymmetric right-side hover fringe (65 counts > old centroid_min 21, but < ped 72!) */
		gk[21U * 28U + 15U] = 10000 - 65;
		gk[23U * 28U + 15U] = 10000 - 65;
		assert(wuji_thp_tracker_process(&tk, gk, WUJI_THP_PRESS_PEAK, &fk) == 1 && fk.count == 1U);
		/* True exact center: col 14/27 * 1600 = 830 px, row 22/43 * 2560 = 1310 px */
		assert(fk.pts[0].x >= 828U && fk.pts[0].x <= 832U);
		assert(fk.pts[0].y >= 1308U && fk.pts[0].y <= 1312U);
	}
	/* 19. Track 2 fix26 verification suite */
	{
		static struct wuji_thp_tracker t26;
		static int16_t g26[44U * 28U];
		struct wuji_touch_frame f26, f26_prev;
		memset(&f26_prev, 0, sizeof(f26_prev));
		wuji_thp_tracker_init(&t26, 44U, 28U);
		for (size_t i = 0; i < 44U * 28U; i++) g26[i] = 10000;
		for (int k = 0; k < 96; k++) assert(wuji_thp_tracker_process_ex(&t26, g26, WUJI_THP_PRESS_PEAK, (uint32_t)(k * 8), 8333U, &f26) == 0);
		assert(t26.base_ready == 1U);

		/* 19a. Subpixel smoothness & monotonicity across 4 cell boundaries (Gaussian sigma=0.85 cell) */
		uint16_t last_x_sub = 0;
		int distinct_subpx = 0;
		for (int step = 0; step <= 40; step++) {
			double cx = 8.0 + (double)step * 0.1; /* 8.0 -> 12.0 cells */
			for (int r = 0; r < 44; r++) {
				for (int c = 0; c < 28; c++) {
					double dr = (double)r - 20.0;
					double dc = (double)c - cx;
					double val = 380.0 * exp(-(dr * dr + dc * dc) / (2.0 * 0.85 * 0.85));
					g26[r * 28 + c] = (int16_t)(10000 - (int)val);
				}
			}
			assert(wuji_thp_tracker_process_ex(&t26, g26, WUJI_THP_PRESS_PEAK, (uint32_t)(1000 + step * 8), 8333U, &f26) == 1);
			if (step > 0) {
				assert(f26.pts[0].x_sub >= last_x_sub); /* strictly monotonic! */
				if (f26.pts[0].x_sub != last_x_sub) distinct_subpx++;
			}
			/* Real 2nd-moment radius must be within realistic finger range 3.5..10.0 mm */
			assert(f26.pts[0].major_r >= 35U && f26.pts[0].major_r <= 100U);
			assert(f26.pts[0].minor_r >= 35U && f26.pts[0].minor_r <= f26.pts[0].major_r);
			last_x_sub = f26.pts[0].x_sub;
		}
		assert(distinct_subpx >= 35); /* smooth 0.1 px updates, no integer/cell stepping */

		/* 19b. Edge swipe reachability: exact 0 and 16000 / 25600 at glass edges with edge_off=16 */
		{
			uint16_t sx0 = 1, sy0 = 1, dx0 = 1, dy0 = 1;
			uint16_t sx1 = 0, sy1 = 0, dx1 = 0, dy1 = 0;
			uint16_t sx_r1 = 0, sy_r1 = 0, dx_r1 = 0, dy_r1 = 0;
			thp_map_cell_q8_to_subpx(&t26, 0, 0, &sx0, &sy0, &dx0, &dy0);
			thp_map_cell_q8_to_subpx(&t26, 43 * 256, 27 * 256, &sx1, &sy1, &dx1, &dy1);
			thp_map_cell_q8_to_subpx(&t26, 256, 14 * 256, &sx_r1, &sy_r1, &dx_r1, &dy_r1);
			assert(sx0 == 0U && sy0 == 0U && dx0 == 0U && dy0 == 0U);
			assert(sx1 == WUJI_TOUCH_SUBPX_MAX_X && sy1 == WUJI_TOUCH_SUBPX_MAX_Y);
			assert(dx1 == WUJI_DISP_WIDTH && dy1 == WUJI_DISP_HEIGHT);
			assert(dy_r1 >= 50U && dy_r1 <= 65U); /* r=1.0 lands in Safari tab bar, not 31 px status bar */
		}
		for (size_t i = 0; i < 44U * 28U; i++) g26[i] = 10000;
		assert(wuji_thp_tracker_process_ex(&t26, g26, WUJI_THP_PRESS_PEAK, 2000U, 8333U, &f26) == 0);
		/* Left/top edge tap */
		g26[0] = 10000 - 380; g26[1] = 10000 - 150; g26[28] = 10000 - 150;
		assert(wuji_thp_tracker_process_ex(&t26, g26, WUJI_THP_PRESS_PEAK, 2008U, 8333U, &f26) == 1);
		assert(f26.pts[0].x <= 15U && f26.pts[0].y <= 15U);
		/* Lift & right/bottom edge tap */
		for (size_t i = 0; i < 44U * 28U; i++) g26[i] = 10000;
		assert(wuji_thp_tracker_process_ex(&t26, g26, WUJI_THP_PRESS_PEAK, 2016U, 8333U, &f26) == 0);
		g26[43U * 28U + 27U] = 10000 - 380; g26[43U * 28U + 26U] = 10000 - 150; g26[42U * 28U + 27U] = 10000 - 150;
		assert(wuji_thp_tracker_process_ex(&t26, g26, WUJI_THP_PRESS_PEAK, 2024U, 8333U, &f26) == 1);
		assert(f26.pts[0].x >= WUJI_DISP_WIDTH - 15U && f26.pts[0].y >= WUJI_DISP_HEIGHT - 15U);

		/* 19c. Two-thumb close-pitch typing (~95 px apart) with ZERO key steal */
		for (size_t i = 0; i < 44U * 28U; i++) g26[i] = 10000;
		assert(wuji_thp_tracker_process_ex(&t26, g26, WUJI_THP_PRESS_PEAK, 2100U, 8333U, &f26) == 0);
		g26[30U * 28U + 10U] = 10000 - 320; g26[30U * 28U + 9U] = 10000 - 120;
		assert(wuji_thp_tracker_process_ex(&t26, g26, WUJI_THP_PRESS_PEAK, 2108U, 8333U, &f26) == 1);
		uint8_t left_id = f26.pts[0].id;
		uint16_t left_x = f26.pts[0].x;
		/* Next frame: left lifts, right lands ~95 px (~1.55 cells) away -> MUST get NEW slot ID! */
		for (size_t i = 0; i < 44U * 28U; i++) g26[i] = 10000;
		g26[30U * 28U + 11U] = 10000 - 200; g26[30U * 28U + 12U] = 10000 - 330;
		assert(wuji_thp_tracker_process_ex(&t26, g26, WUJI_THP_PRESS_PEAK, 2116U, 8333U, &f26) == 1);
		assert(f26.pts[0].id != left_id);
		assert(f26.pts[0].x >= left_x + 85U);

		/* 19d. Uniform thermal drift (+280) + localized warm drift -> 0 ghost touches & 0 rebal! */
		uint32_t rebal0 = t26.rebal_count;
		for (int k = 0; k < 60; k++) {
			for (size_t i = 0; i < 44U * 28U; i++) g26[i] = 10000 - 280; /* +280 uniform warming */
			/* Localized warm patch (+80 on top of +280 across 4x4 region) */
			for (int r = 18; r < 22; r++)
				for (int c = 12; c < 16; c++)
					g26[r * 28 + c] = 10000 - 360;
			assert(wuji_thp_tracker_process_ex(&t26, g26, WUJI_THP_PRESS_PEAK, (uint32_t)(3000 + k * 8), 8333U, &f26) == 0);
		}
		assert(t26.rebal_count == rebal0); /* zero abrupt mid-use full rebal! */
		/* Baseline must NOT have been pulled negative by a lingering dip */
		assert(t26.baseline[19U * 28U + 13U] >= 9900);

		/* 19e. Idle slot TouchValid == 0 + real Width/Height from 2nd-moment radius */
		for (size_t i = 0; i < 44U * 28U; i++) g26[i] = 10000;
		g26[22U * 28U + 14U] = 10000 - 350;
		g26[22U * 28U + 13U] = 10000 - 160; g26[22U * 28U + 15U] = 10000 - 160;
		g26[21U * 28U + 14U] = 10000 - 160; g26[23U * 28U + 14U] = 10000 - 160;
		assert(wuji_thp_tracker_process_ex(&t26, g26, WUJI_THP_PRESS_PEAK, 4000U, 8333U, &f26) == 1);
		uint8_t rpt26[WUJI_HID_TOUCH_RPT_LEN];
		wuji_hid_encode_touch_report_ex(&f26, &f26_prev, 5000U, rpt26);
		uint8_t active_id = f26.pts[0].id;
		for (uint8_t s = 0; s < WUJI_TOUCH_MAX_CONTACTS; s++) {
			const uint8_t *slot = rpt26 + 1U + (size_t)s * WUJI_HID_TOUCH_SLOT_LEN;
			if (s == active_id) {
				assert(slot[0] == 0x07U);
				assert(slot[6] >= 70U && slot[6] <= 200U); /* 2 * (3.5..10.0 mm) in 0.1 mm */
				assert(slot[7] >= 70U && slot[7] <= 200U);
			} else {
				assert((slot[0] & 0x04U) == 0U && slot[0] == 0x00U); /* TouchValid == 0! */
			}
		}

		/* 19f. Fixed-point Q16.16 One-Euro Filter: low idle jitter + low fast-swipe lag, zero jumps */
		int32_t f_q16 = 0, df_q16 = 0, prev_raw = 0;
		uint8_t finit = 0;
		int32_t min_o = 100000, max_o = -100000;
		for (int k = 0; k < 40; k++) {
			int32_t noisy = 8000 + ((k & 1) ? 8 : -8); /* +-0.8 px jitter */
			int32_t o = wuji_one_euro_step_q16(noisy, &f_q16, &df_q16, &prev_raw, &finit, 8333U,
			                                   WUJI_ONE_EURO_MIN_CUTOFF_Q16, WUJI_ONE_EURO_BETA_Q16, WUJI_ONE_EURO_D_CUTOFF_Q16);
			if (k > 5) { if (o < min_o) min_o = o; if (o > max_o) max_o = o; }
		}
		assert(max_o - min_o <= 4); /* heavily damped idle jitter (<=0.4 px p-p from 1.6 px input!) */
		/* Fast swipe ramp: 300 subpx (30 px) per 8.33 ms = 3600 px/s -> tiny lag (<6 px)! */
		int32_t last_o = 8000;
		for (int k = 1; k <= 12; k++) {
			int32_t target = 8000 + k * 300;
			int32_t o = wuji_one_euro_step_q16(target, &f_q16, &df_q16, &prev_raw, &finit, 8333U,
			                                   WUJI_ONE_EURO_MIN_CUTOFF_Q16, WUJI_ONE_EURO_BETA_Q16, WUJI_ONE_EURO_D_CUTOFF_Q16);
			assert(o >= last_o && o <= target + 1); /* zero overshoot, monotonic */
			last_o = o;
		}
		assert((8000 + 12 * 300) - last_o <= 60); /* <= 6.0 px lag at 3600 px/s! */
	}
	/* 20. Track 3 fix27 anti-ghost overhaul verification suite */
	{
		static struct wuji_thp_tracker t27;
		static int16_t g27[44U * 28U];
		struct wuji_touch_frame f27;
		wuji_thp_tracker_init(&t27, 44U, 28U);
		for (size_t i = 0; i < 44U * 28U; i++) g27[i] = 10000;
		for (int k = 0; k < 96; k++) assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, (uint32_t)(k * 8), 8333U, &f27) == 0);
		assert(t27.base_ready == 1U);

		/* 20a. Two-tier confirm: instant frame-1 at >= 225, 2-frame at 210, single-frame spike at 210 ignored */
		g27[15U * 28U + 14U] = 10000 - 210;
		g27[15U * 28U + 15U] = 10000 - 120;
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 1000U, 8333U, &f27) == 0 && f27.count == 0U);
		/* Single-frame spike disappears on frame 2 -> MUST stay 0! */
		for (size_t i = 0; i < 44U * 28U; i++) g27[i] = 10000;
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 1008U, 8333U, &f27) == 0 && f27.count == 0U);
		/* Sustained 210 tap: frame 1 pending (0), frame 2 confirmed (1)! */
		g27[15U * 28U + 14U] = 10000 - 210;
		g27[15U * 28U + 15U] = 10000 - 120;
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 1016U, 8333U, &f27) == 0 && f27.count == 0U);
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 1024U, 8333U, &f27) == 1 && f27.count == 1U);
		/* Lift */
		for (size_t i = 0; i < 44U * 28U; i++) g27[i] = 10000;
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 1032U, 8333U, &f27) == 0 && f27.count == 0U);
		/* Instant frame-1 confirm at exact boundary peak=225 */
		g27[15U * 28U + 14U] = 10000 - 225;
		g27[15U * 28U + 15U] = 10000 - 100;
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 1040U, 8333U, &f27) == 1 && f27.count == 1U);
		/* Lift */
		for (size_t i = 0; i < 44U * 28U; i++) g27[i] = 10000;
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 1048U, 8333U, &f27) == 0 && f27.count == 0U);

		/* 20b. fix28 Safari top tab-bar & corner taps + side-only broad bezel-grip guard */
		/* Safari top-edge (r=0, 6-cell box) tap at peak=210 -> 2-frame confirm (NOT blocked by bezel guard!) */
		g27[0U * 28U + 14U] = 10000 - 210;
		g27[0U * 28U + 13U] = 10000 - 80;
		g27[0U * 28U + 15U] = 10000 - 80;
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 1100U, 8333U, &f27) == 0 && f27.count == 0U);
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 1108U, 8333U, &f27) == 1 && f27.count == 1U);
		/* Lift */
		for (size_t i = 0; i < 44U * 28U; i++) g27[i] = 10000;
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 1116U, 8333U, &f27) == 0 && f27.count == 0U);
		/* Safari top-edge (r=0, 6-cell box) tap at peak=235 -> instant frame-1 confirm! */
		g27[0U * 28U + 14U] = 10000 - 235;
		g27[0U * 28U + 13U] = 10000 - 80;
		g27[0U * 28U + 15U] = 10000 - 80;
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 1124U, 8333U, &f27) == 1 && f27.count == 1U);
		/* Lift */
		for (size_t i = 0; i < 44U * 28U; i++) g27[i] = 10000;
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 1132U, 8333U, &f27) == 0 && f27.count == 0U);
		/* Safari top-corner (r=0, c=27, 4-cell box: '+' / Tab Overview) compact tap -> passes cleanly! */
		g27[0U * 28U + 27U] = 10000 - 210;
		g27[0U * 28U + 26U] = 10000 - 60;
		g27[1U * 28U + 27U] = 10000 - 60;
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 1140U, 8333U, &f27) == 0 && f27.count == 0U);
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 1148U, 8333U, &f27) == 1 && f27.count == 1U);
		assert(f27.pts[0].x >= WUJI_DISP_WIDTH - 20U && f27.pts[0].y <= 20U);
		/* Lift */
		for (size_t i = 0; i < 44U * 28U; i++) g27[i] = 10000;
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 1156U, 8333U, &f27) == 0 && f27.count == 0U);
		/* r=1.0 Y coordinate check (symmetric tap centered at row=1 -> 50..65 px, NOT 31 px!) */
		g27[1U * 28U + 14U] = 10000 - 300;
		g27[0U * 28U + 14U] = 10000 - 110;
		g27[2U * 28U + 14U] = 10000 - 110;
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 1164U, 8333U, &f27) == 1 && f27.count == 1U);
		assert(f27.pts[0].y >= 50U && f27.pts[0].y <= 65U);
		/* Lift */
		for (size_t i = 0; i < 44U * 28U; i++) g27[i] = 10000;
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 1172U, 8333U, &f27) == 0 && f27.count == 0U);
		/* Side-bezel broad grip (c=0, comp_cells=7 >= 6, peak=210 < 240) -> STILL REJECTED over 4 frames! */
		for (uint8_t r = 18U; r < 25U; r++) g27[(size_t)r * 28U + 0U] = 10000 - 120;
		g27[21U * 28U + 0U] = 10000 - 210;
		for (int k = 0; k < 4; k++) {
			assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, (uint32_t)(1180 + k * 8), 8333U, &f27) == 0);
		}
		/* Elongated bezel grip along r=0 (18 cells > 16, <= 28 so not palm) -> rejected over 4 frames */
		for (size_t i = 0; i < 44U * 28U; i++) g27[i] = 10000;
		for (uint8_t c = 4U; c < 22U; c++) g27[c] = (int16_t)(10000 - 150);
		g27[12U] = 10000 - 280;
		for (int k = 0; k < 4; k++) {
			assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, (uint32_t)(1200 + k * 8), 8333U, &f27) == 0);
		}
		/* Strong compact bezel tap (r=0, peak=280, sum3x3=480 >= 380, comp_cells=3 <= 16) -> instant confirm! */
		for (size_t i = 0; i < 44U * 28U; i++) g27[i] = 10000;
		g27[0U * 28U + 14U] = 10000 - 280;
		g27[0U * 28U + 13U] = 10000 - 100;
		g27[0U * 28U + 15U] = 10000 - 100;
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 1300U, 8333U, &f27) == 1 && f27.count == 1U);
		/* Lift */
		for (size_t i = 0; i < 44U * 28U; i++) g27[i] = 10000;
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 1308U, 8333U, &f27) == 0 && f27.count == 0U);
		/* Active interior slot sliding into bezel (r=4 -> r=0) at reduced peak=160 MUST stay alive! */
		g27[4U * 28U + 14U] = 10000 - 300;
		g27[4U * 28U + 13U] = 10000 - 120;
		g27[4U * 28U + 15U] = 10000 - 120;
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 1400U, 8333U, &f27) == 1);
		uint8_t slide_id = f27.pts[0].id;
		for (uint8_t step = 1U; step <= 4U; step++) {
			uint8_t rr = (uint8_t)(4U - step);
			for (size_t i = 0; i < 44U * 28U; i++) g27[i] = 10000;
			g27[(size_t)rr * 28U + 14U] = 10000 - 160;
			g27[(size_t)rr * 28U + 13U] = 10000 - 70;
			g27[(size_t)rr * 28U + 15U] = 10000 - 70;
			assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, (uint32_t)(1400U + step * 8U), 8333U, &f27) == 1);
			assert(f27.pts[0].id == slide_id);
		}
		/* Lift */
		for (size_t i = 0; i < 44U * 28U; i++) g27[i] = 10000;
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 1440U, 8333U, &f27) == 0 && f27.count == 0U);

		/* 20c. 150 ms palm-halo suppression (30-cell palm > 28 rejects & blocks rim side-lobe <= 4.5 cells) */
		uint32_t p0 = t27.palm_drops;
		for (int r = 18; r < 24; r++)
			for (int c = 12; c < 17; c++)
				g27[r * 28 + c] = 10000 - 280; /* 6x5 = 30 cells > 28 */
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 2000U, 8333U, &f27) == 0 && f27.count == 0U);
		assert(t27.palm_drops == p0 + 1U);
		/* Detached rim side-lobe at (20, 18) (~4.0 cells from centroid (20.5, 14.0)) rejected at +50 ms */
		for (size_t i = 0; i < 44U * 28U; i++) g27[i] = 10000;
		g27[20U * 28U + 18U] = 10000 - 300;
		g27[20U * 28U + 19U] = 10000 - 120;
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 2050U, 8333U, &f27) == 0 && f27.count == 0U);
		/* Distant finger at (20, 21) (~7.0 cells away) is NOT suppressed during active halo! */
		for (size_t i = 0; i < 44U * 28U; i++) g27[i] = 10000;
		g27[20U * 28U + 21U] = 10000 - 300;
		g27[20U * 28U + 22U] = 10000 - 120;
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 2100U, 8333U, &f27) == 1 && f27.count == 1U);
		for (size_t i = 0; i < 44U * 28U; i++) g27[i] = 10000;
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 2110U, 8333U, &f27) == 0 && f27.count == 0U);
		/* Rim side-lobe still rejected at +150 ms exact boundary */
		g27[20U * 28U + 18U] = 10000 - 300;
		g27[20U * 28U + 19U] = 10000 - 120;
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 2150U, 8333U, &f27) == 0 && f27.count == 0U);
		/* After >150 ms (now_ms = 2151), side-lobe at (20, 18) is ALLOWED immediately! */
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 2151U, 8333U, &f27) == 1 && f27.count == 1U);
		/* Verify now_ms == 0 palm halo works gracefully and expires at 151 ms */
		for (size_t i = 0; i < 44U * 28U; i++) g27[i] = 10000;
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 2160U, 8333U, &f27) == 0);
		for (int r = 18; r < 24; r++)
			for (int c = 12; c < 17; c++)
				g27[r * 28 + c] = 10000 - 280;
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 0U, 8333U, &f27) == 0);
		for (size_t i = 0; i < 44U * 28U; i++) g27[i] = 10000;
		g27[20U * 28U + 18U] = 10000 - 300;
		g27[20U * 28U + 19U] = 10000 - 120;
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 100U, 8333U, &f27) == 0);
		assert(wuji_thp_tracker_process_ex(&t27, g27, WUJI_THP_PRESS_PEAK, 151U, 8333U, &f27) == 1);

		/* 20d. Stationary localized thermal hotspot at (25, 24) (net=+210, |delta|<18) absorbed after ~1.5s */
		static struct wuji_thp_tracker t_hot;
		wuji_thp_tracker_init(&t_hot, 44U, 28U);
		for (size_t i = 0; i < 44U * 28U; i++) g27[i] = 10000;
		for (int k = 0; k < 96; k++) assert(wuji_thp_tracker_process_ex(&t_hot, g27, WUJI_THP_PRESS_PEAK, (uint32_t)(k * 8), 8333U, &f27) == 0);
		const size_t hot_idx = 25U * 28U + 24U;
		assert(t_hot.baseline[hot_idx] == 10000);
		/* Before 180 frames, baseline MUST NOT absorb the hotspot */
		for (int k = 0; k < 179; k++) {
			for (size_t i = 0; i < 44U * 28U; i++) g27[i] = 10000;
			g27[hot_idx] = (int16_t)(10000 - 210 + ((k & 1) ? 4 : -4)); /* |delta| = 8 < 18 */
			assert(wuji_thp_tracker_process_ex(&t_hot, g27, WUJI_THP_PRESS_PEAK, (uint32_t)(1000 + k * 8), 8333U, &f27) == 0);
		}
		assert(t_hot.baseline[hot_idx] == 10000);
		/* Moving cell (|delta| >= 18) resets stat_cnt and prevents absorption */
		g27[hot_idx] = 10000 - 234; /* jump 20 >= 18 from 9786 */
		assert(wuji_thp_tracker_process_ex(&t_hot, g27, WUJI_THP_PRESS_PEAK, 2500U, 8333U, &f27) == 0);
		assert(t_hot.stat_cnt[hot_idx] == 0U && t_hot.baseline[hot_idx] == 10000);
		/* Now hold stationary (net=+210, |delta|<18) for 720 frames (~6s) -> absorbed well below press/release! */
		for (int k = 0; k < 720; k++) {
			for (size_t i = 0; i < 44U * 28U; i++) g27[i] = 10000;
			g27[hot_idx] = (int16_t)(10000 - 210 + ((k & 1) ? 4 : -4));
			assert(wuji_thp_tracker_process_ex(&t_hot, g27, WUJI_THP_PRESS_PEAK, (uint32_t)(2600 + k * 8), 8333U, &f27) == 0);
		}
		assert(t_hot.baseline[hot_idx] <= 9900); /* absorbed >100 counts toward 9790! */
		assert((int32_t)t_hot.baseline[hot_idx] - (10000 - 210) < WUJI_THP_RELEASE_PEAK);
	}
	printf("goodix gt9976n + buttons + apple hid tests: 100/100 PASS\n");
	return 0;
}
