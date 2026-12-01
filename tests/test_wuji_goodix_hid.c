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

	printf("goodix gt9976n + buttons + apple hid tests: 24/24 PASS\n");
	return 0;
}
