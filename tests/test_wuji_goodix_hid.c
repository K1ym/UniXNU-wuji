/* Host ASan+UBSan unit test for Goodix GT9976N SPI framing, Berlin-D + THP centroid parsing,
 * coordinate mapping, button debouncer + chord, and Apple 21H461 IOHIDEventDriver reports. */
#include <assert.h>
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

	/* 3. ic_info (0x10070) TLV + Berlin-D offsets */
	uint8_t ibuf[160];
	memset(ibuf, 0, sizeof(ibuf));
	wr_le16(ibuf, 160U);
	/* TLV record 0 at offset 12 (len 28 -> next @ 40 = 0x28), TLV record 1 @ 0x28 type 0x78 len 0x1E */
	wr_le32(ibuf + 12, (0x01U << 20) | 28U);
	ibuf[0x24] = 24U; ibuf[0x25] = 38U;
	wr_le32(ibuf + 40, (0x78U << 20) | 0x1EU);
	wr_le32(ibuf + 40 + 0x16, 0x00010400U);
	wr_le32(ibuf + 0x5C, 0x00010174U);
	wr_le32(ibuf + 0x70, 0x00010308U);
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

	/* 5. THP 16-byte header + 2D centroid tracker (calibrate -> 2 fingers -> move -> lift) */
	uint8_t thdr[16];
	memset(thdr, 0, sizeof(thdr));
	wr_le16(thdr + 3, 2000U);
	wr_le16(thdr + 14, wuji_goodix_sum16(thdr, 14));
	uint16_t flen = 0;
	assert(wuji_goodix_check_thp_hdr(thdr, &flen) && flen == 2000U);

	struct wuji_thp_tracker tr;
	wuji_thp_tracker_init(&tr, 16U, 10U);
	int16_t grid[16 * 10];
	for (size_t i = 0; i < 160; i++) grid[i] = 1000;
	for (int k = 0; k < 4; k++) assert(wuji_thp_tracker_process(&tr, grid, 120, &f) == 0);
	/* Touch at (r=8, c=5) and (r=3, c=2) */
	grid[8 * 10 + 5] = 1600; grid[8 * 10 + 4] = 1200; grid[8 * 10 + 6] = 1200;
	grid[3 * 10 + 2] = 1500;
	assert(wuji_thp_tracker_process(&tr, grid, 120, &f) == 2);
	uint8_t id_a = f.pts[0].id, id_b = f.pts[1].id;
	assert(id_a != id_b);
	/* Move slightly -> persistent IDs preserved */
	for (size_t i = 0; i < 160; i++) grid[i] = 1000;
	grid[9 * 10 + 5] = 1600;
	grid[3 * 10 + 3] = 1500;
	assert(wuji_thp_tracker_process(&tr, grid, 120, &f) == 2);
	assert(f.pts[0].id == id_a && f.pts[1].id == id_b);
	/* Lift */
	for (size_t i = 0; i < 160; i++) grid[i] = 1000;
	assert(wuji_thp_tracker_process(&tr, grid, 120, &f) == 0 && f.count == 0);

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
	assert(trpt[1] == 0x07U && trpt[2] == 2U); /* active: Tip|InRange|Valid, Untouch=0 */
	assert(rd_le16(trpt + 3) == 800U && rd_le16(trpt + 5) == 2400U);
	assert(trpt[7] == 0x0CU); /* inactive slot: TouchValid=1, Untouch=1 */
	assert(trpt[61] == 1U && rd_le16(trpt + 62) == 0x1234U);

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
	printf("goodix gt9976n + buttons + apple hid tests: 30/30 PASS\n");
	return 0;
}
