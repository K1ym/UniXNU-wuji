/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Host ASan+UBSan unit tests for SM8850 DWC3 High-Speed USB CDC-ACM console (r40-usb). */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "wuji_usb_cdc_proto.c"

static void
test_descriptors(void)
{
	uint8_t dev[WUJI_USB_DEV_DESC_LEN];
	wuji_usb_cdc_get_device_desc(dev);
	assert(dev[0] == 18U && dev[1] == USB_DT_DEVICE);
	assert(dev[4] == 0x02U && dev[7] == 64U); /* CDC class, EP0 MPS=64 */
	assert(rd_le16(dev + 8) == WUJI_USB_VID && rd_le16(dev + 10) == WUJI_USB_PID);

	uint8_t qual[WUJI_USB_QUAL_DESC_LEN];
	wuji_usb_cdc_get_qualifier_desc(qual);
	assert(qual[0] == 10U && qual[1] == USB_DT_DEVICE_QUALIFIER && qual[7] == 64U);

	/* HS config: 67 B total, 2 interfaces, CDC functional descriptors + Bulk MPS=512 */
	uint8_t cfg[WUJI_USB_CFG_DESC_LEN];
	wuji_usb_cdc_get_config_desc(true, USB_DT_CONFIG, cfg);
	assert(cfg[0] == 9U && cfg[1] == USB_DT_CONFIG);
	assert(rd_le16(cfg + 2) == WUJI_USB_CFG_DESC_LEN);
	assert(cfg[4] == 2U && cfg[5] == 1U);
	/* Walk every sub-descriptor inside the 67B bundle to verify structural integrity */
	size_t off = 0, if_cnt = 0, ep_cnt = 0, cs_cnt = 0;
	uint16_t bulk_in_mps = 0, bulk_out_mps = 0;
	while (off < WUJI_USB_CFG_DESC_LEN) {
		uint8_t blen = cfg[off];
		uint8_t btype = cfg[off + 1];
		assert(blen >= 4U && off + blen <= WUJI_USB_CFG_DESC_LEN);
		if (btype == 0x04U) if_cnt++;
		else if (btype == 0x24U) cs_cnt++;
		else if (btype == 0x05U) {
			ep_cnt++;
			if (cfg[off + 2] == WUJI_USB_EP_BLK_IN_ADDR)  bulk_in_mps  = rd_le16(cfg + off + 4);
			if (cfg[off + 2] == WUJI_USB_EP_BLK_OUT_ADDR) bulk_out_mps = rd_le16(cfg + off + 4);
		}
		off += blen;
	}
	assert(off == WUJI_USB_CFG_DESC_LEN);
	assert(if_cnt == 2U && cs_cnt == 4U && ep_cnt == 3U);
	assert(bulk_in_mps == 512U && bulk_out_mps == 512U);

	/* FS config: Bulk MPS=64 */
	wuji_usb_cdc_get_config_desc(false, USB_DT_OTHER_SPEED_CONFIG, cfg);
	assert(cfg[1] == USB_DT_OTHER_SPEED_CONFIG);
	assert(rd_le16(cfg + 57) == 64U && rd_le16(cfg + 64) == 64U);

	/* Strings 0..3 */
	uint8_t sbuf[64];
	assert(wuji_usb_cdc_get_string_desc(0, sbuf, sizeof(sbuf)) == 4U && rd_le16(sbuf + 2) == 0x0409U);
	size_t s1 = wuji_usb_cdc_get_string_desc(1, sbuf, sizeof(sbuf));
	assert(s1 == 2U + 6U * 2U && sbuf[2] == 'U' && sbuf[3] == 0U);
	assert(wuji_usb_cdc_get_string_desc(2, sbuf, sizeof(sbuf)) > 10U);
	assert(wuji_usb_cdc_get_string_desc(3, sbuf, sizeof(sbuf)) > 10U);
	assert(wuji_usb_cdc_get_string_desc(9, sbuf, sizeof(sbuf)) == 0U);
}

static void
test_ep0_control(void)
{
	struct wuji_usb_cdc_state st;
	struct wuji_usb_setup_pkt req;
	struct wuji_ep0_result res;
	wuji_usb_cdc_state_init(&st);

	/* GET_DESCRIPTOR(DEVICE, len=8) */
	uint8_t raw_getdev[8] = { 0x80, USB_REQ_GET_DESCRIPTOR, 0x00, USB_DT_DEVICE, 0x00, 0x00, 0x08, 0x00 };
	wuji_usb_parse_setup(raw_getdev, &req);
	wuji_usb_cdc_handle_setup(&st, &req, &res);
	assert(res.action == WUJI_EP0_DATA_IN && res.length == 8U && res.data[1] == USB_DT_DEVICE);

	/* SET_ADDRESS(11) */
	uint8_t raw_addr[8] = { 0x00, USB_REQ_SET_ADDRESS, 11, 0x00, 0x00, 0x00, 0x00, 0x00 };
	wuji_usb_parse_setup(raw_addr, &req);
	wuji_usb_cdc_handle_setup(&st, &req, &res);
	assert(res.action == WUJI_EP0_STATUS_IN && st.address == 11U && st.set_addr_pending == 1U);

	/* SET_CONFIGURATION(1) */
	uint8_t raw_cfg1[8] = { 0x00, USB_REQ_SET_CONFIGURATION, 1, 0x00, 0x00, 0x00, 0x00, 0x00 };
	wuji_usb_parse_setup(raw_cfg1, &req);
	wuji_usb_cdc_handle_setup(&st, &req, &res);
	assert(res.action == WUJI_EP0_STATUS_IN && st.configured == 1U && st.set_cfg_changed == 1U);

	/* CDC SET_LINE_CODING (921600 8N1) */
	uint8_t raw_setlc[8] = { 0x21, CDC_REQ_SET_LINE_CODING, 0x00, 0x00, 0x00, 0x00, 7, 0x00 };
	wuji_usb_parse_setup(raw_setlc, &req);
	wuji_usb_cdc_handle_setup(&st, &req, &res);
	assert(res.action == WUJI_EP0_DATA_OUT && res.length == 7U);
	uint8_t lc_in[7] = { 0x00, 0x10, 0x0E, 0x00, 0x00, 0x00, 0x08 }; /* 921600 */
	assert(wuji_usb_cdc_handle_data_out(&st, lc_in, sizeof(lc_in)));
	assert(st.line_coding.dwDTERate == 921600U && st.line_coding.bDataBits == 8U);

	/* CDC GET_LINE_CODING readback */
	uint8_t raw_getlc[8] = { 0xA1, CDC_REQ_GET_LINE_CODING, 0x00, 0x00, 0x00, 0x00, 7, 0x00 };
	wuji_usb_parse_setup(raw_getlc, &req);
	wuji_usb_cdc_handle_setup(&st, &req, &res);
	assert(res.action == WUJI_EP0_DATA_IN && res.length == 7U && rd_le32(res.data) == 921600U);

	/* CDC SET_CONTROL_LINE_STATE (DTR=1, RTS=1) */
	uint8_t raw_dtr1[8] = { 0x21, CDC_REQ_SET_CONTROL_LINE_STATE, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00 };
	wuji_usb_parse_setup(raw_dtr1, &req);
	wuji_usb_cdc_handle_setup(&st, &req, &res);
	assert(res.action == WUJI_EP0_STATUS_IN && st.dtr == 1U && st.rts == 1U && st.dtr_rose == 1U);

	/* Unknown vendor request -> STALL */
	uint8_t raw_bad[8] = { 0xC0, 0xFE, 0, 0, 0, 0, 4, 0 };
	wuji_usb_parse_setup(raw_bad, &req);
	wuji_usb_cdc_handle_setup(&st, &req, &res);
	assert(res.action == WUJI_EP0_STALL);
}

static void
test_log_ring(void)
{
	static struct wuji_log_ring r;
	wuji_log_ring_init(&r);
	assert(wuji_log_ring_available(&r) == 0U);

	const char *msg = "wuji: usb-cdc online\n";
	assert(wuji_log_ring_write(&r, msg, strlen(msg)) == strlen(msg));
	assert(wuji_log_ring_available(&r) == strlen(msg));
	char out[64];
	size_t n = wuji_log_ring_read(&r, out, sizeof(out));
	assert(n == strlen(msg) && memcmp(out, msg, n) == 0 && wuji_log_ring_available(&r) == 0U);

	/* Wrap-around & overflow > 16 KiB keeps newest 16,384 bytes */
	static uint8_t chunk[10000];
	for (size_t i = 0; i < sizeof(chunk); i++) chunk[i] = (uint8_t)((i * 7U + 3U) & 0xFFU);
	wuji_log_ring_write(&r, chunk, sizeof(chunk));
	static uint8_t chunk2[10000];
	for (size_t i = 0; i < sizeof(chunk2); i++) chunk2[i] = (uint8_t)((i * 13U + 1U) & 0xFFU);
	wuji_log_ring_write(&r, chunk2, sizeof(chunk2));
	assert(wuji_log_ring_available(&r) == WUJI_USB_LOG_RING_SIZE);
	assert(r.dropped == 20000U - WUJI_USB_LOG_RING_SIZE);

	static uint8_t rb[WUJI_USB_LOG_RING_SIZE];
	assert(wuji_log_ring_read(&r, rb, sizeof(rb)) == WUJI_USB_LOG_RING_SIZE);
	/* Tail 10,000 bytes must match chunk2 verbatim */
	assert(memcmp(rb + (WUJI_USB_LOG_RING_SIZE - 10000U), chunk2, 10000U) == 0);
	assert(wuji_log_ring_available(&r) == 0U);
}

static void
test_smmu_and_trb(void)
{
	uint32_t smr[16], s2cr[16], sctlr[80];
	memset(smr, 0, sizeof(smr));
	memset(s2cr, 0, sizeof(s2cr));
	memset(sctlr, 0, sizeof(sctlr));

	/* Pre-occupied: UFS (slot 0, bank 79, SID=0x100), QUP4 (slot 1, bank 78, SID=0x523), OS CB (bank 77, SCTLR=1) */
	smr[0] = 0x80000100U; s2cr[0] = 79U;
	smr[1] = 0x80000523U; s2cr[1] = 78U;
	sctlr[77] = 1U;

	struct wuji_smmu_plan p = wuji_smmu_plan_bypass_slot(0x40U, smr, s2cr, 16U, sctlr, 80U);
	assert(p.ok && !p.reuse && p.slot == 2U && p.bank == 76U);

	/* Re-plan after installing SID=0x40 -> cleanly reuses slot 2 / bank 76 */
	smr[2] = 0x80000040U; s2cr[2] = 76U;
	struct wuji_smmu_plan p2 = wuji_smmu_plan_bypass_slot(0x40U, smr, s2cr, 16U, sctlr, 80U);
	assert(p2.ok && p2.reuse && p2.slot == 2U && p2.bank == 76U);

	/* DWC3 TRB builder check */
	struct wuji_dwc3_trb trb;
	wuji_dwc3_trb_fill(&trb, 0x0000000891234560ULL, 500U, DWC3_TRBCTL_NORMAL, DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_IOC);
	assert(trb.bpl == 0x91234560U && trb.bph == 0x00000008U && trb.size == 500U);
	assert(trb.ctrl == (DWC3_TRB_CTRL_HWO | DWC3_TRB_CTRL_TRBCTL(DWC3_TRBCTL_NORMAL) | DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_IOC));
}


static void
test_console_cmds_and_bootfb(void)
{
	struct wuji_usb_cmd_parser p;
	struct wuji_usb_cmd_result res;
	wuji_usb_cmd_parser_init(&p);

	/* Single-char instant commands */
	assert(wuji_usb_cmd_parser_feed(&p, 'h', &res) && res.kind == WUJI_CMD_HEARTBEAT);
	assert(wuji_usb_cmd_parser_feed(&p, 't', &res) && res.kind == WUJI_CMD_TOUCH_DUMP);
	assert(!wuji_usb_cmd_parser_feed(&p, 'r', &res));
	assert(wuji_usb_cmd_parser_feed(&p, '\n', &res) && res.kind == WUJI_CMD_REGS);
	assert(wuji_usb_cmd_parser_feed(&p, 'm', &res) && res.kind == WUJI_CMD_MATRIX);
	assert(wuji_usb_cmd_parser_feed(&p, 'c', &res) && res.kind == WUJI_CMD_RECAL);
	assert(wuji_usb_cmd_parser_feed(&p, '?', &res) && res.kind == WUJI_CMD_HELP);

	/* Line-buffered e <press> <rel> */
	const char *cmd_e = "e 150 80\n";
	for (size_t i = 0; i < strlen(cmd_e) - 1; i++) assert(!wuji_usb_cmd_parser_feed(&p, cmd_e[i], &res));
	assert(wuji_usb_cmd_parser_feed(&p, '\n', &res) && res.kind == WUJI_CMD_SET_THRESH && res.arg0 == 150 && res.arg1 == 80);

	/* Invalid threshold (rel >= press) rejected */
	const char *bad_e = "e 80 150\n";
	for (size_t i = 0; i < strlen(bad_e) - 1; i++) assert(!wuji_usb_cmd_parser_feed(&p, bad_e[i], &res));
	assert(wuji_usb_cmd_parser_feed(&p, '\n', &res) && res.kind == WUJI_CMD_INVALID);

	/* Line-buffered a <swap> <invx> <invy> */
	const char *cmd_a = "a 1 0 1\r";
	for (size_t i = 0; i < strlen(cmd_a) - 1; i++) assert(!wuji_usb_cmd_parser_feed(&p, cmd_a[i], &res));
	assert(wuji_usb_cmd_parser_feed(&p, '\r', &res) && res.kind == WUJI_CMD_SET_AXES && res.arg0 == 1 && res.arg1 == 0 && res.arg2 == 1);

	/* Strict BOOTFB! exact 7-byte match + CR/LF */
	const char *good_fb = "BOOTFB!\n";
	for (size_t i = 0; i < strlen(good_fb) - 1; i++) assert(!wuji_usb_cmd_parser_feed(&p, good_fb[i], &res));
	assert(wuji_usb_cmd_parser_feed(&p, '\n', &res) && res.kind == WUJI_CMD_BOOTFB);

	/* Any typo / wrong case / extra space MUST be rejected! */
	static const char *const bad_fbs[4] = { "bootfb!\n", "BOOTFB\n", "BOOTFB! \n", "XBOOTFB!\n" };
	for (int k = 0; k < 4; k++) {
		for (size_t i = 0; i < strlen(bad_fbs[k]) - 1; i++) (void)wuji_usb_cmd_parser_feed(&p, bad_fbs[k][i], &res);
		assert(wuji_usb_cmd_parser_feed(&p, '\n', &res) && res.kind == WUJI_CMD_INVALID);
	}

	/* PMK8850 SDAM2 restart@48 bits=<1,7> RMW & mandatory readback verify */
	assert(wuji_pmk8850_reboot_rmw(0x00U, WUJI_PMK8850_REASON_BOOTLOADER) == 0x04U);
	assert(wuji_pmk8850_reboot_rmw(0x01U, WUJI_PMK8850_REASON_BOOTLOADER) == 0x05U); /* preserves bit 0 */
	assert(wuji_pmk8850_reboot_rmw(0xFEU, WUJI_PMK8850_REASON_BOOTLOADER) == 0x04U);
	assert(wuji_pmk8850_reboot_verify(0x04U, 0x04U, WUJI_PMK8850_REASON_BOOTLOADER));
	assert(wuji_pmk8850_reboot_verify(0x05U, 0x05U, WUJI_PMK8850_REASON_BOOTLOADER));
	/* Readback mismatch -> MUST refuse reboot! */
	assert(!wuji_pmk8850_reboot_verify(0x04U, 0x00U, WUJI_PMK8850_REASON_BOOTLOADER));
	assert(!wuji_pmk8850_reboot_verify(0x04U, 0x02U, WUJI_PMK8850_REASON_BOOTLOADER));
	assert(!wuji_pmk8850_reboot_verify(0x04U, 0xFFU, WUJI_PMK8850_REASON_BOOTLOADER));
}

static void
test_hw_probe_cmds(void)
{
	struct wuji_usb_cmd_parser cp;
	struct wuji_usb_cmd_result cr;
	wuji_usb_cmd_parser_init(&cp);
	assert(!wuji_usb_cmd_parser_feed(&cp, 'b', &cr));
	assert(!wuji_usb_cmd_parser_feed(&cp, 'l', &cr));
	assert(!wuji_usb_cmd_parser_feed(&cp, ' ', &cr));
	assert(!wuji_usb_cmd_parser_feed(&cp, '9', &cr));
	assert(!wuji_usb_cmd_parser_feed(&cp, '1', &cr));
	assert(!wuji_usb_cmd_parser_feed(&cp, '5', &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\r', &cr));
	assert(cr.kind == WUJI_CMD_SET_BACKLIGHT && cr.arg0 == 915);

	assert(!wuji_usb_cmd_parser_feed(&cp, 'b', &cr));
	assert(!wuji_usb_cmd_parser_feed(&cp, 'l', &cr));
	assert(!wuji_usb_cmd_parser_feed(&cp, ' ', &cr));
	assert(!wuji_usb_cmd_parser_feed(&cp, '5', &cr));
	assert(!wuji_usb_cmd_parser_feed(&cp, '0', &cr));
	assert(!wuji_usb_cmd_parser_feed(&cp, '0', &cr));
	assert(!wuji_usb_cmd_parser_feed(&cp, '0', &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr));
	assert(cr.kind == WUJI_CMD_INVALID);

	for (const char *s = "probe"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr));
	assert(cr.kind == WUJI_CMD_HW_PROBE);

	/* fix10 engineering diagnostic commands: f, f <0..2>, disp, log, edge <0..100> */
	assert(!wuji_usb_cmd_parser_feed(&cp, 'f', &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\r', &cr) && cr.kind == WUJI_CMD_CPUFREQ && cr.arg0 == -1);

	for (const char *s = "f 1"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_CPUFREQ && cr.arg0 == 1);

	for (const char *s = "disp"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_DISP_DIAG);

	for (const char *s = "log"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_BOOT_LOG);

	for (const char *s = "edge 0"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_SET_EDGE && cr.arg0 == 0);

	for (const char *s = "edge 10"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_SET_EDGE && cr.arg0 == 10);

	for (const char *s = "edge 200"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_INVALID);

	for (const char *s = "wifi"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_WIFI && cr.arg0 == -1);

	for (const char *s = "wifi 1"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_WIFI && cr.arg0 == 1);

	for (const char *s = "wifi 0"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_WIFI && cr.arg0 == 0);

	for (const char *s = "wifi 2"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_WIFI && cr.arg0 == 2);

	for (const char *s = "wifi 3"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_WIFI && cr.arg0 == 3);

	for (const char *s = "wifi scan"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_WIFI && cr.arg0 == 10);

	for (const char *s = "wifi 4"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_INVALID);

	for (const char *s = "vib"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_VIB && cr.text[0] == '\0');

	for (const char *s = "vib lr"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_VIB && strcmp(cr.text, "lr") == 0);

	for (const char *s = "audio"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_AUDIO && cr.text[0] == '\0');

	for (const char *s = "audio test lr"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_AUDIO && strcmp(cr.text, "test lr") == 0);

	for (const char *s = "audio vol 65"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_AUDIO && strcmp(cr.text, "vol 65") == 0);

	for (const char *s = "aud probe"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_AUDIO && strcmp(cr.text, "probe") == 0);

	for (const char *s = "bt"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_BT && cr.arg0 == -1);

	for (const char *s = "bt 3"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_BT && cr.arg0 == 3);

	for (const char *s = "bt scan"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_BT && cr.arg0 == 10);

	for (const char *s = "adsp"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_ADSP);

	for (const char *s = "imu"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_IMU && cr.arg0 == -1);

	for (const char *s = "sns axis 0x1a"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_IMU && cr.arg0 == 0x1a);

	for (const char *s = "rot live"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_ROT && cr.arg0 == 10);

	for (const char *s = "rot"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_ROT && cr.arg0 == -2);

	for (const char *s = "rot 1"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_ROT && cr.arg0 == 1);

	for (const char *s = "ori 3"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_ROT && cr.arg0 == 3);

	for (const char *s = "rot off"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_ROT && cr.arg0 == -1);

	for (const char *s = "rot 9"; *s; s++) assert(!wuji_usb_cmd_parser_feed(&cp, *s, &cr));
	assert(wuji_usb_cmd_parser_feed(&cp, '\n', &cr) && cr.kind == WUJI_CMD_INVALID);
}

int
main(void)
{
	test_descriptors();
	test_ep0_control();
	test_log_ring();
	test_smmu_and_trb();
	test_console_cmds_and_bootfb();
	test_hw_probe_cmds();
	printf("wuji usb dwc3 cdc-acm + 64k ring + smmu sid=0x40 + cmds + BOOTFB! tests: ALL PASS\n");
	return 0;
}
