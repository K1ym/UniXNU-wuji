/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Goodix GT9976N (BRL-D) protocol, THP centroid fallback, button debouncer, and Apple HID encoder. */
#include "wuji_goodix_proto.h"

static inline uint16_t
rd_le16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t
rd_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

uint16_t
wuji_goodix_sum16(const uint8_t *buf, size_t len)
{
	uint32_t s = 0;
	for (size_t i = 0; i < len; i++) {
		s += buf[i];
	}
	return (uint16_t)(s & 0xFFFFU);
}

size_t
wuji_goodix_build_read_tx(uint32_t addr, size_t read_len, uint8_t *tx_buf, size_t tx_cap)
{
	size_t total = GT9976_SPI_RD_PREFIX + read_len;
	if (!tx_buf || total > tx_cap) {
		return 0;
	}
	tx_buf[0] = GT9976_SPI_FLAG_RD;
	tx_buf[1] = (uint8_t)((addr >> 24) & 0xFFU);
	tx_buf[2] = (uint8_t)((addr >> 16) & 0xFFU);
	tx_buf[3] = (uint8_t)((addr >>  8) & 0xFFU);
	tx_buf[4] = (uint8_t)(addr & 0xFFU);
	tx_buf[5] = 0xFFU;
	tx_buf[6] = 0xFFU;
	tx_buf[7] = 0xFFU;
	for (size_t i = GT9976_SPI_RD_PREFIX; i < total; i++) {
		tx_buf[i] = 0xFFU;
	}
	return total;
}

size_t
wuji_goodix_build_write_tx(uint32_t addr, const uint8_t *data, size_t len, uint8_t *tx_buf, size_t tx_cap)
{
	size_t total = GT9976_SPI_WR_PREFIX + len;
	if (!tx_buf || (len > 0 && !data) || total > tx_cap) {
		return 0;
	}
	tx_buf[0] = GT9976_SPI_FLAG_WR;
	tx_buf[1] = (uint8_t)((addr >> 24) & 0xFFU);
	tx_buf[2] = (uint8_t)((addr >> 16) & 0xFFU);
	tx_buf[3] = (uint8_t)((addr >>  8) & 0xFFU);
	tx_buf[4] = (uint8_t)(addr & 0xFFU);
	for (size_t i = 0; i < len; i++) {
		tx_buf[GT9976_SPI_WR_PREFIX + i] = data[i];
	}
	return total;
}

bool
wuji_goodix_parse_version(const uint8_t buf[GT9976_VERSION_LEN], struct wuji_goodix_version *out)
{
	if (!buf || !out) {
		return false;
	}
	for (size_t i = 0; i < sizeof(*out); i++) {
		((uint8_t *)out)[i] = 0;
	}
	/* Check all-0x00 or all-0xFF */
	uint8_t all0 = 1, allf = 1;
	for (size_t i = 0; i < GT9976_VERSION_LEN; i++) {
		if (buf[i] != 0x00U) all0 = 0;
		if (buf[i] != 0xFFU) allf = 0;
	}
	if (all0 || allf) {
		return false;
	}
	uint16_t calc = wuji_goodix_sum16(buf, 26U);
	uint16_t want = rd_le16(buf + 26U);
	if (calc != want) {
		return false;
	}
	for (size_t i = 0; i < 6U; i++) {
		out->rom_pid[i] = (buf[i] >= 0x20U && buf[i] <= 0x7EU) ? (char)buf[i] : '.';
	}
	out->rom_pid[6] = '\0';
	for (size_t i = 0; i < 3U; i++) {
		out->rom_vid[i] = buf[6U + i];
	}
	for (size_t i = 0; i < 8U; i++) {
		uint8_t c = buf[10U + i];
		if (c == 0U) {
			out->patch_pid[i] = '\0';
			break;
		}
		out->patch_pid[i] = (c >= 0x20U && c <= 0x7EU) ? (char)c : '.';
	}
	out->patch_pid[8] = '\0';
	for (size_t i = 0; i < 4U; i++) {
		out->patch_vid[i] = buf[18U + i];
	}
	out->valid = true;
	return true;
}

static inline bool
goodix_sram_addr_ok(uint32_t a)
{
	return a >= 0x10000U && a < 0x40000U;
}

bool
wuji_goodix_parse_ic_info(const uint8_t *buf, size_t buf_len, struct wuji_goodix_ic_info *out)
{
	if (!buf || !out || buf_len < 16U) {
		return false;
	}
	for (size_t i = 0; i < sizeof(*out); i++) {
		((uint8_t *)out)[i] = 0;
	}
	out->touch_data_addr = GT9976_ADDR_COORD_DEF;
	out->cmd_addr = GT9976_ADDR_CMD_DEF;
	out->max_x = WUJI_RAW_MAX_X_DEFAULT;
	out->max_y = WUJI_RAW_MAX_Y_DEFAULT;
	out->drv_num = 28U; /* Stock TB324ZC GT9976N panel: 28 drv (X) x 44 sen (Y) */
	out->sen_num = 44U;

	uint16_t len = rd_le16(buf);
	if (len < 16U || len > buf_len || len > GT9976_IC_INFO_MAX_LEN) {
		return false;
	}
	uint16_t calc = wuji_goodix_sum16(buf, (size_t)(len - 2U));
	uint16_t want = rd_le16(buf + (len - 2U));
	if (calc != want) {
		return false;
	}
	out->length = len;
	out->info_ver = buf[3];

	if (out->info_ver == 2U) {
		/* Verified from stock TB324ZC libgdix_afe.so init_fw_info() (0x11d70..0x121d8) + print_fw_info():
		 * TLV records start at offset 12: hdr = le32, rec_len = hdr & 0xFF, rec_type = (hdr >> 20) & 0xFFF. */
		size_t off = 12U;
		size_t limit = (size_t)(len - 2U);
		while (off + 4U <= limit) {
			uint32_t hdr = rd_le32(buf + off);
			uint8_t rec_len = (uint8_t)(hdr & 0xFFU);
			uint16_t rec_type = (uint16_t)((hdr >> 20) & 0xFFFU);
			if (rec_len < 4U || off + rec_len > limit) {
				break;
			}
			const uint8_t *p = buf + off + 4U;
			size_t plen = (size_t)(rec_len - 4U);
			if (rec_type == 0x14U && plen >= 2U) {
				/* Panel sensor geometry: p[0]=drv_num, p[1]=sen_num */
				if (p[0] >= 8U && p[0] <= WUJI_THP_MAX_DIM &&
				    p[1] >= 8U && p[1] <= WUJI_THP_MAX_DIM) {
					out->drv_num = p[0];
					out->sen_num = p[1];
				}
			} else if (rec_type == 0x78U) {
				/* Command & FW buffer block: p+0x00=cmd_addr, p+0x12=fw_buffer_addr */
				if (plen >= 4U) {
					uint32_t a = rd_le32(p + 0x00U);
					if (goodix_sram_addr_ok(a)) out->cmd_addr = a;
				}
				if (plen >= 0x16U) {
					uint32_t a = rd_le32(p + 0x12U);
					if (goodix_sram_addr_ok(a)) out->fw_buf_addr = a;
				}
			} else if (rec_type == 0xA0U) {
				/* Frame-Head-Data & Touch-Data block (verified in libgdix_afe.so 0x12128..0x12168):
				 * p+0x00=frame_data_addr, p+0x04=frame_data_len(u16),
				 * p+0x07=touch_data_addr, p+0x0F=real_max_x(u16), p+0x11=real_max_y(u16). */
				if (plen >= 4U) {
					uint32_t a = rd_le32(p + 0x00U);
					if (goodix_sram_addr_ok(a)) out->frame_addr = a;
				}
				if (plen >= 6U) {
					out->frame_len = rd_le16(p + 0x04U);
				}
				if (plen >= 11U) {
					uint32_t a = rd_le32(p + 0x07U);
					if (goodix_sram_addr_ok(a)) out->touch_data_addr = a;
				}
				if (plen >= 19U) {
					uint16_t mx = rd_le16(p + 0x0FU);
					uint16_t my = rd_le16(p + 0x11U);
					if (mx >= 100U && my >= 100U) {
						out->max_x = mx;
						out->max_y = my;
					}
				}
			} else if (rec_type == 0x12CU) {
				if (plen >= 4U) {
					uint32_t a = rd_le32(p + 0x00U);
					if (goodix_sram_addr_ok(a)) out->mutual_raw_addr = a;
				}
				if (plen >= 0x3AU) {
					uint32_t a = rd_le32(p + 0x36U);
					if (goodix_sram_addr_ok(a)) out->esd_addr = a;
				}
			}
			off += rec_len;
		}
	} else if (len >= 0x38U) {
		/* v1 packed fw_info format (verified in libgdix_afe.so convert_fw_info 0xf9b4):
		 * drv=buf[0x1C], sen=buf[0x1D], then 5 variable-length u16 freq arrays from 0x20, then tail block. */
		uint8_t drv = buf[0x1CU];
		uint8_t sen = buf[0x1DU];
		if (drv >= 8U && drv <= WUJI_THP_MAX_DIM && sen >= 8U && sen <= WUJI_THP_MAX_DIM) {
			out->drv_num = drv;
			out->sen_num = sen;
		}
		size_t pos = 0x20U;
		size_t limit = (size_t)(len - 2U);
		bool ok = true;
		for (unsigned k = 0; k < 5U; k++) {
			if (pos >= limit) { ok = false; break; }
			uint8_t cnt = buf[pos++];
			if (cnt > 8U || pos + (size_t)cnt * 2U > limit) { ok = false; break; }
			pos += (size_t)cnt * 2U;
		}
		if (ok && pos + 0x38U <= limit) {
			const uint8_t *t = buf + pos;
			uint32_t ca = rd_le32(t + 0x00U);
			uint32_t fa = rd_le32(t + 0x18U);
			uint32_t ta = rd_le32(t + 0x2CU);
			if (goodix_sram_addr_ok(ca)) out->cmd_addr = ca;
			if (goodix_sram_addr_ok(fa)) out->frame_addr = fa;
			if (goodix_sram_addr_ok(ta)) out->touch_data_addr = ta;
		}
	}

	out->valid = true;
	return true;
}

void
wuji_touch_map_coords_subpx(uint32_t raw_x, uint32_t raw_y,
                            uint32_t raw_max_x, uint32_t raw_max_y,
                            bool swap_xy, bool invert_x, bool invert_y,
                            uint16_t *sub_x, uint16_t *sub_y)
{
	if (raw_max_x == 0U) raw_max_x = WUJI_RAW_MAX_X_DEFAULT;
	if (raw_max_y == 0U) raw_max_y = WUJI_RAW_MAX_Y_DEFAULT;
	if (raw_x > raw_max_x) raw_x = raw_max_x;
	if (raw_y > raw_max_y) raw_y = raw_max_y;

	if (swap_xy) {
		uint32_t tmp = raw_x; raw_x = raw_y; raw_y = tmp;
		uint32_t tm  = raw_max_x; raw_max_x = raw_max_y; raw_max_y = tm;
	}
	if (invert_x) raw_x = raw_max_x - raw_x;
	if (invert_y) raw_y = raw_max_y - raw_y;

	uint64_t sx = ((uint64_t)raw_x * WUJI_TOUCH_SUBPX_MAX_X + (raw_max_x / 2U)) / raw_max_x;
	uint64_t sy = ((uint64_t)raw_y * WUJI_TOUCH_SUBPX_MAX_Y + (raw_max_y / 2U)) / raw_max_y;
	if (sx > WUJI_TOUCH_SUBPX_MAX_X) sx = WUJI_TOUCH_SUBPX_MAX_X;
	if (sy > WUJI_TOUCH_SUBPX_MAX_Y) sy = WUJI_TOUCH_SUBPX_MAX_Y;
	*sub_x = (uint16_t)sx;
	*sub_y = (uint16_t)sy;
}

void
wuji_touch_map_coords(uint32_t raw_x, uint32_t raw_y,
                      uint32_t raw_max_x, uint32_t raw_max_y,
                      bool swap_xy, bool invert_x, bool invert_y,
                      uint16_t *disp_x, uint16_t *disp_y)
{
	uint16_t sx = 0, sy = 0;
	wuji_touch_map_coords_subpx(raw_x, raw_y, raw_max_x, raw_max_y,
	                            swap_xy, invert_x, invert_y, &sx, &sy);
	uint32_t dx = ((uint32_t)sx + 5U) / 10U;
	uint32_t dy = ((uint32_t)sy + 5U) / 10U;
	if (dx > WUJI_DISP_WIDTH)  dx = WUJI_DISP_WIDTH;
	if (dy > WUJI_DISP_HEIGHT) dy = WUJI_DISP_HEIGHT;
	*disp_x = (uint16_t)dx;
	*disp_y = (uint16_t)dy;
}

int
wuji_goodix_parse_coord_packet(const uint8_t *pkt, size_t pkt_len,
                               uint32_t raw_max_x, uint32_t raw_max_y,
                               bool swap_xy, bool invert_x, bool invert_y,
                               struct wuji_touch_frame *out)
{
	if (!pkt || !out || pkt_len < GT9976_COORD_HDR_LEN) {
		return -1;
	}
	for (size_t i = 0; i < sizeof(*out); i++) {
		((uint8_t *)out)[i] = 0;
	}
	/* Bit 7 (0x80) = touch event ready; header checksum = sum16(pkt[0..5]) == le16(pkt[6..7]). */
	if ((pkt[0] & 0x80U) == 0U) {
		return -1;
	}
	if (wuji_goodix_sum16(pkt, 6U) != rd_le16(pkt + 6U)) {
		return -1;
	}
	uint8_t touch_num = pkt[2] & 0x0FU;
	if (touch_num > WUJI_TOUCH_MAX_CONTACTS) {
		return -1;
	}
	if (touch_num == 0U) {
		out->count = 0U;
		return 0;
	}
	size_t need = GT9976_COORD_HDR_LEN + (size_t)touch_num * GT9976_COORD_PT_LEN + 2U;
	if (pkt_len < need) {
		return -1;
	}
	const uint8_t *pts = pkt + GT9976_COORD_HDR_LEN;
	size_t pt_bytes = (size_t)touch_num * GT9976_COORD_PT_LEN;
	if (wuji_goodix_sum16(pts, pt_bytes) != rd_le16(pts + pt_bytes)) {
		return -1;
	}

	uint8_t out_cnt = 0;
	for (uint8_t i = 0; i < touch_num; i++) {
		const uint8_t *p = pts + (size_t)i * GT9976_COORD_PT_LEN;
		uint8_t ptype = p[0] & 0x0FU;
		if (ptype != 0U && ptype != 1U) {
			/* 0 = finger, 1 = stylus/finger; skip non-touch aux records */
			continue;
		}
		uint8_t id = (p[0] >> 4) & 0x0FU;
		if (id >= WUJI_TOUCH_MAX_CONTACTS) {
			id = out_cnt;
		}
		uint16_t rx = rd_le16(p + 2U);
		uint16_t ry = rd_le16(p + 4U);
		uint16_t rw = rd_le16(p + 6U);
		uint16_t sx = 0, sy = 0;
		wuji_touch_map_coords_subpx(rx, ry, raw_max_x, raw_max_y, swap_xy, invert_x, invert_y, &sx, &sy);
		uint16_t dx = (uint16_t)(((uint32_t)sx + 5U) / 10U);
		uint16_t dy = (uint16_t)(((uint32_t)sy + 5U) / 10U);
		if (dx > WUJI_DISP_WIDTH)  dx = WUJI_DISP_WIDTH;
		if (dy > WUJI_DISP_HEIGHT) dy = WUJI_DISP_HEIGHT;
		uint32_t r01 = (rw > 0U) ? ((uint32_t)rw * 25U / 10U) : WUJI_THP_RADIUS_DEF_01MM;
		if (r01 < WUJI_THP_RADIUS_MIN_01MM) r01 = WUJI_THP_RADIUS_MIN_01MM;
		if (r01 > WUJI_THP_RADIUS_MAX_01MM) r01 = WUJI_THP_RADIUS_MAX_01MM;
		out->pts[out_cnt].valid   = 1U;
		out->pts[out_cnt].id      = id;
		out->pts[out_cnt].x       = dx;
		out->pts[out_cnt].y       = dy;
		out->pts[out_cnt].x_sub   = sx;
		out->pts[out_cnt].y_sub   = sy;
		out->pts[out_cnt].w       = rw;
		out->pts[out_cnt].major_r = (uint8_t)r01;
		out->pts[out_cnt].minor_r = (uint8_t)r01;
		out_cnt++;
	}
	out->count = out_cnt;
	return (int)out_cnt;
}

bool
wuji_goodix_check_thp_hdr(const uint8_t hdr[GT9976_THP_HDR_LEN], uint16_t *frame_len_out)
{
	if (!hdr || !frame_len_out) {
		return false;
	}
	if (wuji_goodix_sum16(hdr, 14U) != rd_le16(hdr + 14U)) {
		return false;
	}
	uint16_t flen = rd_le16(hdr + 3U);
	if (flen <= GT9976_THP_HDR_LEN + 6U || flen > 10240U) {
		return false;
	}
	*frame_len_out = flen;
	return true;
}

bool
wuji_goodix_validate_thp_frame(const uint8_t *frame_buf, size_t frame_len,
                               struct wuji_thp_frame_meta *meta_out)
{
	struct wuji_thp_frame_meta m;
	for (size_t i = 0; i < sizeof(m); i++) ((uint8_t *)&m)[i] = 0;
	if (!frame_buf || frame_len < GT9976_THP_HDR_LEN) {
		m.fail_reason = WUJI_THP_FAIL_FLEN;
		if (meta_out) *meta_out = m;
		return false;
	}
	m.head_seq = rd_le16(frame_buf + 1U);
	m.frame_len = rd_le16(frame_buf + 3U);
	m.sub_cnt = frame_buf[10];
	if (wuji_goodix_sum16(frame_buf, 14U) != rd_le16(frame_buf + 14U)) {
		m.fail_reason = WUJI_THP_FAIL_HDRSUM;
		if (meta_out) *meta_out = m;
		return false;
	}
	uint16_t flen = m.frame_len;
	if (flen <= GT9976_THP_HDR_LEN + 6U || flen > 10240U || (size_t)flen > frame_len) {
		m.fail_reason = WUJI_THP_FAIL_FLEN;
		if (meta_out) *meta_out = m;
		return false;
	}
	/* Verified from TB324ZC libgdix_tsa.so ParseFramedataThp4 (0x17c8f8..0x17c904):
	 * head_seq = le16(frame + 1), tail_seq = le16(frame + flen - 6).
	 * Mismatch means GT9976N overwrote the SRAM buffer mid-SPI-read (torn frame -> discard!). */
	m.tail_seq = rd_le16(frame_buf + (size_t)flen - 6U);
	if (m.head_seq != m.tail_seq) {
		m.fail_reason = WUJI_THP_FAIL_SEQ;
		if (meta_out) *meta_out = m;
		return false;
	}
	m.fail_reason = WUJI_THP_FAIL_NONE;
	if (meta_out) *meta_out = m;
	return true;
}

const int16_t *
wuji_goodix_extract_thp_mutual_ex(const uint8_t *frame_buf, size_t frame_len,
                                  uint8_t rows, uint8_t cols,
                                  struct wuji_thp_frame_meta *meta_out)
{
	if (!frame_buf || rows == 0U || cols == 0U) {
		return NULL;
	}
	struct wuji_thp_frame_meta meta;
	for (size_t i = 0; i < sizeof(meta); i++) ((uint8_t *)&meta)[i] = 0;
	if (!wuji_goodix_validate_thp_frame(frame_buf, frame_len, &meta)) {
		if (meta_out) *meta_out = meta;
		return NULL;
	}
	size_t flen = (size_t)meta.frame_len;
	size_t need_bytes = (size_t)rows * (size_t)cols * 2U;
	uint8_t sub_cnt = meta.sub_cnt;
	if (sub_cnt > 0U) {
		size_t off = GT9976_THP_HDR_LEN;
		for (uint8_t i = 0; i < sub_cnt && off + 4U <= flen; i++) {
			uint16_t pkg_len  = rd_le16(frame_buf + off);
			uint16_t pkg_type = rd_le16(frame_buf + off + 2U);
			if (pkg_len < 4U || off + (size_t)pkg_len > flen) {
				break;
			}
			/* Verified from libgdix_tsa.so ParseFramedataThp4 (0x17cac4..0x17cd64) &
			 * ParseFramedata+0x304 (0x17bb2c..0x17bb64): both 0x000A (single mutual) and
			 * 0x000B (dual mutual) store uncompressed int16_t[rows*cols] starting at +12. */
			if ((pkg_type == GT9976_THP_PKG_MUTUAL || pkg_type == GT9976_THP_PKG_MUTUAL_EX) &&
			    (size_t)pkg_len >= 12U + need_bytes &&
			    off + 12U + need_bytes <= flen) {
				meta.pkg_type   = pkg_type;
				meta.mutual_len = pkg_len;
				if (meta_out) *meta_out = meta;
				return (const int16_t *)(frame_buf + off + 12U);
			}
			off += (size_t)pkg_len;
		}
		meta.fail_reason = WUJI_THP_FAIL_SUB;
		if (meta_out) *meta_out = meta;
		return NULL;
	}
	/* Direct grid fallback when sub_cnt == 0 */
	if (flen >= GT9976_THP_HDR_LEN + need_bytes + 6U) {
		meta.pkg_type   = 0U;
		meta.mutual_len = (uint16_t)need_bytes;
		if (meta_out) *meta_out = meta;
		return (const int16_t *)(frame_buf + GT9976_THP_HDR_LEN);
	}
	meta.fail_reason = WUJI_THP_FAIL_SUB;
	if (meta_out) *meta_out = meta;
	return NULL;
}

const int16_t *
wuji_goodix_extract_thp_mutual(const uint8_t *frame_buf, size_t frame_len,
                               uint8_t rows, uint8_t cols)
{
	return wuji_goodix_extract_thp_mutual_ex(frame_buf, frame_len, rows, cols, NULL);
}

/* Verified live on TB324ZC GT9976N (r41 COM4 top-left hold): raw THP4 mutual matrix is stored in
 * TX-major order src[tx * rx_cnt + rx] (28 TX drive rows x 44 RX sense cols, stride=44).
 * Transpose into display-aligned RX-major dst[rx * tx_cnt + tx] (44 rows Y x 28 cols X) so a
 * single finger forms one compact 3x2 blob with (tx=0..27 -> X=0..1600, rx=0..43 -> Y=0..2560). */
void
wuji_goodix_transpose_thp_tx_major(const int16_t *src_tx_major, int16_t *dst_rx_major,
                                   uint8_t tx_cnt, uint8_t rx_cnt)
{
	if (!src_tx_major || !dst_rx_major || tx_cnt == 0U || rx_cnt == 0U) {
		return;
	}
	for (uint8_t tx = 0; tx < tx_cnt; tx++) {
		const int16_t *tx_row = src_tx_major + (size_t)tx * (size_t)rx_cnt;
		for (uint8_t rx = 0; rx < rx_cnt; rx++) {
			dst_rx_major[(size_t)rx * (size_t)tx_cnt + (size_t)tx] = tx_row[rx];
		}
	}
}

void
wuji_thp_tracker_init(struct wuji_thp_tracker *t, uint8_t rows, uint8_t cols)
{
	if (!t) return;
	for (size_t i = 0; i < sizeof(*t); i++) ((uint8_t *)t)[i] = 0;
	if (rows > WUJI_THP_MAX_DIM) rows = WUJI_THP_MAX_DIM;
	if (cols > WUJI_THP_MAX_DIM) cols = WUJI_THP_MAX_DIM;
	t->rows = rows;
	t->cols = cols;
}

void
wuji_thp_tracker_recal(struct wuji_thp_tracker *t, bool skip_warmup)
{
	if (!t) return;
	size_t n = (size_t)t->rows * (size_t)t->cols;
	t->base_ready = 0U;
	t->warmup_skipped = skip_warmup ? (uint8_t)WUJI_THP_WARMUP_SKIP : 0U;
	t->base_frames = 0U;
	t->quiet_frames = 0U;
	t->multi_finger_streak = 0U;
	t->cm_bad_streak = 0U;
	t->has_touch_ts = 0U;
	t->last_touch_ms = 0U;
	t->palm_halo_wr = 0U;
	t->has_prev_raw = 0U;
	for (size_t i = 0; i < sizeof(t->palm_halos); i++) ((uint8_t *)t->palm_halos)[i] = 0;
	for (size_t i = 0; i < n; i++) {
		t->base_accum[i] = 0;
		t->stat_cnt[i] = 0U;
	}
	for (size_t i = 0; i < sizeof(t->slots); i++) ((uint8_t *)t->slots)[i] = 0;
	for (size_t i = 0; i < sizeof(t->prev); i++) ((uint8_t *)&t->prev)[i] = 0;
	t->rebal_count++;
}

void
wuji_thp_tracker_set_thresholds(struct wuji_thp_tracker *t, int16_t press_peak, int16_t release_peak)
{
	if (!t) return;
	if (press_peak >= 40 && press_peak <= 2000) {
		t->press_peak_cfg = press_peak;
		if (release_peak >= 20 && release_peak < press_peak) {
			t->release_peak_cfg = release_peak;
		} else {
			int32_t rel = ((int32_t)press_peak * 53) / 100;
			if (rel < 40) rel = 40;
			if (rel >= press_peak) rel = press_peak - 1;
			t->release_peak_cfg = (int16_t)rel;
		}
	}
}

/* Verified from TB324ZC libgdix_tsa.so RefUpdate (0x1516e0) & GetDiff (0x16d868):
 * Finger touch REDUCES mutual capacitance (raw drops below baseline), so true signal is
 * unidirectional: diff = baseline - sample > 0. */
static inline int32_t
thp_touch_diff(int16_t sample, int16_t base)
{
	return (int32_t)base - (int32_t)sample;
}

static inline int32_t
thp_i32_abs(int32_t v)
{
	return (v < 0) ? -v : v;
}

/* Iterative O(n) quickselect median (zero recursion, safe on kernel stack) */
static int32_t
thp_kth_i32(int32_t *a, size_t n, size_t k)
{
	size_t lo = 0U, hi = n - 1U;
	while (lo < hi) {
		size_t mid = lo + ((hi - lo) >> 1);
		int32_t pivot = a[mid];
		a[mid] = a[hi];
		a[hi] = pivot;
		size_t store = lo;
		for (size_t i = lo; i < hi; i++) {
			if (a[i] < pivot) {
				int32_t tmp = a[i];
				a[i] = a[store];
				a[store] = tmp;
				store++;
			}
		}
		a[hi] = a[store];
		a[store] = pivot;
		if (store == k) return a[k];
		if (store < k) lo = store + 1U;
		else hi = store - 1U;
	}
	return a[k];
}

static int32_t
thp_median_i32(int32_t *a, size_t n)
{
	if (n == 0U) return 0;
	int32_t hi_m = thp_kth_i32(a, n, n / 2U);
	if ((n & 1U) != 0U) return hi_m;
	int32_t lo_m = thp_kth_i32(a, n / 2U, (n / 2U) - 1U);
	return (int32_t)(((int64_t)lo_m + (int64_t)hi_m) / 2LL);
}

/* Pure integer 64-bit floor square root (zero FP instructions). */
static uint64_t
thp_isqrt64(uint64_t x)
{
	uint64_t res = 0ULL;
	uint64_t bit = 1ULL << 62;
	while (bit > x) bit >>= 2;
	while (bit != 0ULL) {
		if (x >= res + bit) {
			x -= res + bit;
			res = (res >> 1) + bit;
		} else {
			res >>= 1;
		}
		bit >>= 2;
	}
	return res;
}

/* Pure integer Q16.16 One-Euro smoothing factor alpha = (2*pi*fc*dt) / (1 + 2*pi*fc*dt). */
static int32_t
thp_one_euro_alpha_q16(int32_t cutoff_q16, uint32_t dt_us)
{
	if (dt_us < 1000U) dt_us = 1000U;
	if (dt_us > 100000U) dt_us = 100000U;
	if (cutoff_q16 < 6553) cutoff_q16 = 6553;
	if (cutoff_q16 > 65536000) cutoff_q16 = 65536000;
	uint64_t t1 = ((uint64_t)411775U * (uint64_t)dt_us) / 1000000ULL;
	uint64_t k_q16 = (t1 * (uint64_t)cutoff_q16) >> 16;
	uint64_t alpha = (k_q16 << 16) / (65536ULL + k_q16);
	if (alpha < 1ULL) alpha = 1ULL;
	if (alpha > 65535ULL) alpha = 65535ULL;
	return (int32_t)alpha;
}

int32_t
wuji_one_euro_step_q16(int32_t raw_sub, int32_t *filt_q16, int32_t *d_filt_q16,
                       int32_t *prev_raw_sub, uint8_t *initialized,
                       uint32_t dt_us, int32_t min_cutoff_q16,
                       int32_t beta_q16, int32_t d_cutoff_q16)
{
	if (!filt_q16 || !d_filt_q16 || !prev_raw_sub || !initialized) {
		return raw_sub;
	}
	if (dt_us < 1000U) dt_us = 1000U;
	if (dt_us > 100000U) dt_us = 100000U;
	if (!*initialized) {
		*initialized  = 1U;
		*filt_q16     = (int32_t)((int64_t)raw_sub << 16);
		*d_filt_q16   = 0;
		*prev_raw_sub = raw_sub;
		return raw_sub;
	}
	int64_t dx = ((int64_t)(raw_sub - *prev_raw_sub) * 1000000LL) / (int64_t)dt_us;
	if (dx > 500000LL) dx = 500000LL;
	if (dx < -500000LL) dx = -500000LL;
	*prev_raw_sub = raw_sub;

	int32_t alpha_d = thp_one_euro_alpha_q16(d_cutoff_q16, dt_us);
	int64_t d_prev  = (int64_t)*d_filt_q16;
	int64_t d_new   = d_prev + (((dx - d_prev) * (int64_t)alpha_d) >> 16);
	*d_filt_q16 = (int32_t)d_new;

	int64_t edx = (d_new < 0) ? -d_new : d_new;
	int64_t cutoff_q16 = (int64_t)min_cutoff_q16 + (int64_t)beta_q16 * edx;
	if (cutoff_q16 > 65536000LL) cutoff_q16 = 65536000LL;
	int32_t alpha = thp_one_euro_alpha_q16((int32_t)cutoff_q16, dt_us);

	int64_t raw_q16 = (int64_t)raw_sub << 16;
	int64_t f_prev  = (int64_t)*filt_q16;
	int64_t f_new   = f_prev + (((raw_q16 - f_prev) * (int64_t)alpha) >> 16);
	*filt_q16 = (int32_t)f_new;

	int32_t out = (int32_t)((f_new >= 0) ? ((f_new + 32768LL) >> 16)
	                                     : ((f_new - 32768LL) >> 16));
	return out;
}

/* Subtle 1/16-cell edge mapping: maps [1/16, dim-1-1/16] linearly onto [0, max_subpx],
 * clamped cleanly so glass-edge touches reach exact 0 and 16000/25600 without shifting
 * top tab-bar rows into the status bar. */
static void
thp_map_cell_q8_to_subpx(const struct wuji_thp_tracker *t,
                         int32_t r_q, int32_t c_q,
                         uint16_t *sub_x_out, uint16_t *sub_y_out,
                         uint16_t *x_out, uint16_t *y_out)
{
	int32_t max_c_q = (int32_t)(t->cols - 1U) * 256;
	int32_t max_r_q = (int32_t)(t->rows - 1U) * 256;
	int32_t edge_off = 16; /* 1/16 cell offset (~7 px) */
	int32_t span_c = (t->cols > 2U) ? ((int32_t)(t->cols - 1U) * 256 - 2 * edge_off) : max_c_q;
	int32_t span_r = (t->rows > 2U) ? ((int32_t)(t->rows - 1U) * 256 - 2 * edge_off) : max_r_q;
	int32_t adj_c = c_q - ((t->cols > 2U) ? edge_off : 0);
	int32_t adj_r = r_q - ((t->rows > 2U) ? edge_off : 0);
	if (adj_c < 0) adj_c = 0;
	if (adj_c > span_c) adj_c = span_c;
	if (adj_r < 0) adj_r = 0;
	if (adj_r > span_r) adj_r = span_r;

	uint16_t sx = 0, sy = 0;
	wuji_touch_map_coords_subpx((uint32_t)adj_c, (uint32_t)adj_r,
	                            (uint32_t)span_c, (uint32_t)span_r,
	                            false, false, false, &sx, &sy);
	uint16_t dx = (uint16_t)(((uint32_t)sx + 5U) / 10U);
	uint16_t dy = (uint16_t)(((uint32_t)sy + 5U) / 10U);
	if (dx > WUJI_DISP_WIDTH)  dx = WUJI_DISP_WIDTH;
	if (dy > WUJI_DISP_HEIGHT) dy = WUJI_DISP_HEIGHT;
	*sub_x_out = sx;
	*sub_y_out = sy;
	*x_out     = dx;
	*y_out     = dy;
}

struct thp_cand {
	uint16_t r_q;
	uint16_t c_q;
	uint16_t x_sub;
	uint16_t y_sub;
	uint16_t x;
	uint16_t y;
	int32_t  peak;
	int32_t  sum3x3;
	uint8_t  pos_cells;
	uint8_t  box_cells;
	uint8_t  comp_cells;
	uint8_t  peak_r;
	uint8_t  peak_c;
	uint8_t  major_r;
	uint8_t  minor_r;
};

/* Adaptive 5x5 centroid (pedestal = max(noise_floor, peak/8)) + 2D parabolic peak refinement
 * + weighted 2nd-moment MajorRadius/MinorRadius (0.1 mm, clamped 3.5..10.0 mm). Pure integer math. */
static bool
thp_box_centroid(const struct wuji_thp_tracker *t,
                 int r_lo, int r_hi, int c_lo, int c_hi,
                 int32_t ped, uint8_t peak_r, uint8_t peak_c,
                 bool apply_parabolic,
                 uint16_t *r_q_out, uint16_t *c_q_out,
                 uint16_t *sub_x_out, uint16_t *sub_y_out,
                 uint16_t *x_out, uint16_t *y_out,
                 uint8_t *major_r_out, uint8_t *minor_r_out)
{
	if (r_lo < 0) r_lo = 0;
	if (r_hi >= (int)t->rows) r_hi = (int)t->rows - 1;
	if (c_lo < 0) c_lo = 0;
	if (c_hi >= (int)t->cols) c_hi = (int)t->cols - 1;

	int64_t sum_w = 0, sum_r = 0, sum_c = 0;
	for (int nr = r_lo; nr <= r_hi; nr++) {
		for (int nc = c_lo; nc <= c_hi; nc++) {
			size_t nidx = (size_t)nr * t->cols + (size_t)nc;
			if (t->palm_vis[nidx] == 255U) continue;
			int32_t nd = t->net_scratch[nidx];
			if (nd > ped) {
				int32_t w = nd - ped;
				sum_w += (int64_t)w;
				sum_r += (int64_t)w * (int64_t)nr;
				sum_c += (int64_t)w * (int64_t)nc;
			}
		}
	}
	if (sum_w <= 0) return false;

	int32_t max_c_q = (int32_t)(t->cols - 1U) * 256;
	int32_t max_r_q = (int32_t)(t->rows - 1U) * 256;
	int32_t ry_q = (int32_t)((sum_r * 256LL + (sum_w / 2LL)) / sum_w);
	int32_t cx_q = (int32_t)((sum_c * 256LL + (sum_w / 2LL)) / sum_w);

	/* 2D quadratic/parabolic peak refinement on cardinal neighbors (immune to diagonal hover fringe). */
	if (apply_parabolic) {
		int32_t f0 = t->net_scratch[(size_t)peak_r * t->cols + (size_t)peak_c];
		if (peak_r > 0U && peak_r + 1U < t->rows) {
			int32_t fm = t->net_scratch[(size_t)(peak_r - 1U) * t->cols + (size_t)peak_c];
			int32_t fp = t->net_scratch[(size_t)(peak_r + 1U) * t->cols + (size_t)peak_c];
			if (fm < 0) fm = 0;
			if (fp < 0) fp = 0;
			int32_t den = 2 * f0 - fm - fp;
			if (den > 0) {
				int32_t dr_p = ((fp - fm) * 128) / den;
				if (dr_p > 128) dr_p = 128;
				if (dr_p < -128) dr_p = -128;
				int32_t pr_q = (int32_t)peak_r * 256 + dr_p;
				ry_q = (ry_q + pr_q * 2 + 1) / 3;
			}
		}
		if (peak_c > 0U && peak_c + 1U < t->cols) {
			int32_t fm = t->net_scratch[(size_t)peak_r * t->cols + (size_t)(peak_c - 1U)];
			int32_t fp = t->net_scratch[(size_t)peak_r * t->cols + (size_t)(peak_c + 1U)];
			if (fm < 0) fm = 0;
			if (fp < 0) fp = 0;
			int32_t den = 2 * f0 - fm - fp;
			if (den > 0) {
				int32_t dc_p = ((fp - fm) * 128) / den;
				if (dc_p > 128) dc_p = 128;
				if (dc_p < -128) dc_p = -128;
				int32_t pc_q = (int32_t)peak_c * 256 + dc_p;
				cx_q = (cx_q + pc_q * 2 + 1) / 3;
			}
		}
	}

	if (cx_q < 0) cx_q = 0;
	if (cx_q > max_c_q) cx_q = max_c_q;
	if (ry_q < 0) ry_q = 0;
	if (ry_q > max_r_q) ry_q = max_r_q;

	/* Weighted 2nd-moment covariance matrix in Q16 cell^2 units -> eigenvalues -> 0.1 mm radius. */
	uint8_t maj_r = WUJI_THP_RADIUS_DEF_01MM;
	uint8_t min_r = WUJI_THP_RADIUS_DEF_01MM;
	if (major_r_out || minor_r_out) {
		int64_t sum_rr = 0, sum_cc = 0, sum_rc = 0;
		for (int nr = r_lo; nr <= r_hi; nr++) {
			for (int nc = c_lo; nc <= c_hi; nc++) {
				size_t nidx = (size_t)nr * t->cols + (size_t)nc;
				if (t->palm_vis[nidx] == 255U) continue;
				int32_t nd = t->net_scratch[nidx];
				if (nd > ped) {
					int64_t w  = (int64_t)(nd - ped);
					int64_t dr = (int64_t)nr * 256LL - (int64_t)ry_q;
					int64_t dc = (int64_t)nc * 256LL - (int64_t)cx_q;
					sum_rr += w * dr * dr;
					sum_cc += w * dc * dc;
					sum_rc += w * dr * dc;
				}
			}
		}
		int64_t var_r = sum_rr / sum_w;
		int64_t var_c = sum_cc / sum_w;
		int64_t cov   = sum_rc / sum_w;
		int64_t trace = var_r + var_c;
		int64_t diff  = var_r - var_c;
		uint64_t d2   = (uint64_t)(diff * diff) + 4ULL * (uint64_t)(cov * cov);
		int64_t disc  = (int64_t)thp_isqrt64(d2);
		int64_t lmax  = (trace + disc) / 2LL;
		int64_t lmin  = (trace - disc) / 2LL;
		if (lmax < 0) lmax = 0;
		if (lmin < 0) lmin = 0;
		/* Panel pitch ~4.44 mm/cell -> 2*sigma in 0.1 mm = (sigma_q8 * 89) / 256. */
		uint64_t smax_q8 = thp_isqrt64((uint64_t)lmax);
		uint64_t smin_q8 = thp_isqrt64((uint64_t)lmin);
		uint32_t r_maj = (uint32_t)((smax_q8 * 89ULL + 128ULL) >> 8);
		uint32_t r_min = (uint32_t)((smin_q8 * 89ULL + 128ULL) >> 8);
		if (r_maj < WUJI_THP_RADIUS_MIN_01MM) r_maj = WUJI_THP_RADIUS_MIN_01MM;
		if (r_maj > WUJI_THP_RADIUS_MAX_01MM) r_maj = WUJI_THP_RADIUS_MAX_01MM;
		if (r_min < WUJI_THP_RADIUS_MIN_01MM) r_min = WUJI_THP_RADIUS_MIN_01MM;
		if (r_min > WUJI_THP_RADIUS_MAX_01MM) r_min = WUJI_THP_RADIUS_MAX_01MM;
		if (r_min > r_maj) r_min = r_maj;
		maj_r = (uint8_t)r_maj;
		min_r = (uint8_t)r_min;
	}

	thp_map_cell_q8_to_subpx(t, ry_q, cx_q, sub_x_out, sub_y_out, x_out, y_out);
	*r_q_out = (uint16_t)ry_q;
	*c_q_out = (uint16_t)cx_q;
	if (major_r_out) *major_r_out = maj_r;
	if (minor_r_out) *minor_r_out = min_r;
	return true;
}

int
wuji_thp_tracker_process_ex(struct wuji_thp_tracker *t, const int16_t *grid,
                            int16_t thresh, uint32_t now_ms, uint32_t dt_us,
                            struct wuji_touch_frame *out)
{
	if (!t || !grid || !out || t->rows < 3U || t->cols < 3U) {
		return -1;
	}
	for (size_t i = 0; i < sizeof(*out); i++) ((uint8_t *)out)[i] = 0;

	size_t n = (size_t)t->rows * (size_t)t->cols;
	int16_t g_min = grid[0], g_max = grid[0];
	int64_t g_sum = 0;
	for (size_t i = 0; i < n; i++) {
		int16_t v = grid[i];
		if (v < g_min) g_min = v;
		if (v > g_max) g_max = v;
		g_sum += (int64_t)v;
	}
	t->last_min = g_min;
	t->last_max = g_max;
	t->valid_frames++;

	/* Phase 1: Startup warmup — discard first 64 valid frames, then average next 32 into Q6 baseline. */
	if (!t->base_ready) {
		if (t->warmup_skipped < WUJI_THP_WARMUP_SKIP) {
			t->warmup_skipped++;
			t->last_base_avg = (int16_t)(g_sum / (int64_t)n);
			return 0;
		}
		for (size_t i = 0; i < n; i++) {
			t->base_accum[i] += (int32_t)grid[i];
		}
		t->base_frames++;
		if (t->base_frames >= WUJI_THP_BASE_AVG_FRAMES) {
			int64_t b_sum = 0;
			for (size_t i = 0; i < n; i++) {
				int32_t avg = (t->base_accum[i] + (int32_t)(WUJI_THP_BASE_AVG_FRAMES / 2U))
				              / (int32_t)WUJI_THP_BASE_AVG_FRAMES;
				if (avg > 32767) avg = 32767;
				if (avg < -32768) avg = -32768;
				t->baseline[i] = (int16_t)avg;
				t->base_q6[i]  = avg << 6;
				t->prev_raw[i] = grid[i];
				t->stat_cnt[i] = 0U;
				b_sum += avg;
			}
			t->has_prev_raw = 1U;
			t->last_base_avg = (int16_t)(b_sum / (int64_t)n);
			t->noise_floor = 16;
			t->base_ready = 1U;
		} else {
			t->last_base_avg = (int16_t)(g_sum / (int64_t)n);
		}
		return 0;
	}

	/* Phase 2: Whole-frame Common-Mode MEDIAN Rejection (CMR).
	 * Exact median cancels uniform thermal warming shifts (+280, +350, etc.) to 0
	 * BEFORE peak detection — zero ghost touches and zero abrupt mid-use recalibrations! */
	int64_t base_sum = 0;
	size_t  huge_cells = 0;
	for (size_t i = 0; i < n; i++) {
		int32_t d = thp_touch_diff(grid[i], t->baseline[i]);
		t->net_scratch[i] = d;
		t->med_scratch[i] = d;
		if (thp_i32_abs(d) > WUJI_THP_GLITCH_DELTA) huge_cells++;
		base_sum += (int64_t)t->baseline[i];
	}
	t->last_base_avg = (int16_t)(base_sum / (int64_t)n);

	if (huge_cells * 10U > n * 3U) {
		t->glitch_drops++;
		*out = t->prev;
		return (int)out->count;
	}

	int32_t cm_offset = thp_median_i32(t->med_scratch, n);
	t->last_cm_offset = cm_offset;

	for (size_t i = 0; i < n; i++) {
		t->net_scratch[i] -= cm_offset;
	}

	/* Phase 2b: 2D Separable Row (RX) + Column (TX) Median Common-Mode Rejection */
	if (t->cols >= 12U) {
		for (uint8_t r = 0; r < t->rows; r++) {
			size_t row_off = (size_t)r * t->cols;
			for (uint8_t c = 0; c < t->cols; c++) {
				t->med_scratch[c] = t->net_scratch[row_off + c];
			}
			int32_t row_cm = thp_median_i32(t->med_scratch, t->cols);
			if (row_cm > WUJI_THP_ROW_CMR_CLAMP) row_cm = WUJI_THP_ROW_CMR_CLAMP;
			if (row_cm < -WUJI_THP_ROW_CMR_CLAMP) row_cm = -WUJI_THP_ROW_CMR_CLAMP;
			if (row_cm != 0) {
				for (uint8_t c = 0; c < t->cols; c++) {
					t->net_scratch[row_off + c] -= row_cm;
				}
			}
		}
	}
	if (t->rows >= 16U) {
		for (uint8_t c = 0; c < t->cols; c++) {
			for (uint8_t r = 0; r < t->rows; r++) {
				t->med_scratch[r] = t->net_scratch[(size_t)r * t->cols + c];
			}
			int32_t col_cm = thp_median_i32(t->med_scratch, t->rows);
			if (col_cm > WUJI_THP_COL_CMR_CLAMP) col_cm = WUJI_THP_COL_CMR_CLAMP;
			if (col_cm < -WUJI_THP_COL_CMR_CLAMP) col_cm = -WUJI_THP_COL_CMR_CLAMP;
			if (col_cm != 0) {
				for (uint8_t r = 0; r < t->rows; r++) {
					t->net_scratch[(size_t)r * t->cols + c] -= col_cm;
				}
			}
		}
	}

	int32_t max_abs_net = 0;
	int32_t max_pos_net = 0;
	size_t  jump_cells = 0;
	size_t  bg_cnt = 0;
	int64_t bg_abs_sum = 0;
	t->top5_cnt = 0U;
	for (uint8_t r = 0; r < t->rows; r++) {
		for (uint8_t c = 0; c < t->cols; c++) {
			size_t idx = (size_t)r * t->cols + c;
			int32_t net = t->net_scratch[idx];
			if (net > max_pos_net) max_pos_net = net;
			int32_t an = thp_i32_abs(net);
			if (an > max_abs_net) max_abs_net = an;
			if (an > WUJI_THP_REBAL_JUMP_CELL) jump_cells++;
			if (an < 64) {
				bg_abs_sum += (int64_t)an;
				bg_cnt++;
			}

			uint8_t pos = t->top5_cnt;
			if (pos < 5U) {
				t->top5_cnt++;
			} else if (net <= t->top5[4].net) {
				continue;
			} else {
				pos = 4U;
			}
			while (pos > 0U && net > t->top5[pos - 1U].net) {
				t->top5[pos] = t->top5[pos - 1U];
				pos--;
			}
			t->top5[pos].r   = r;
			t->top5[pos].c   = c;
			t->top5[pos].raw = grid[idx];
			t->top5[pos].ref = t->baseline[idx];
			t->top5[pos].net = net;
		}
	}
	if (bg_cnt * 2U >= n) {
		int32_t est = (int32_t)((bg_abs_sum * 3LL) / (int64_t)bg_cnt);
		if (est < 16) est = 16;
		if (est > 45) est = 45;
		t->noise_floor = est;
	} else if (t->noise_floor < 16) {
		t->noise_floor = 16;
	}

	uint8_t active_before = 0U;
	for (uint8_t s = 0; s < WUJI_TOUCH_MAX_CONTACTS; s++) {
		if (t->slots[s].state != 0U) active_before++;
	}
	bool touch_cooldown_done = (!t->has_touch_ts || (uint32_t)(now_ms - t->last_touch_ms) > WUJI_THP_REBAL_COOLDOWN_MS);
	/* Disable abrupt mid-use full rebal while hand/warmth is present or right after touch! */
	if (active_before == 0U && touch_cooldown_done && jump_cells * 4U > n) {
		wuji_thp_tracker_recal(t, true);
		return 0;
	}
	t->cm_bad_streak = 0U;

	if (max_pos_net > t->max_peak_diff) {
		t->max_peak_diff = max_pos_net;
	}

	/* Clean hysteresis dual-threshold (enter >= 175, exit <= 90, instant >= 225 by default) */
	int32_t press_peak = (t->press_peak_cfg > 0) ? (int32_t)t->press_peak_cfg
	                                             : ((thresh > 0) ? (int32_t)thresh : WUJI_THP_PRESS_PEAK);
	int32_t release_peak = (t->release_peak_cfg > 0)
	    ? (int32_t)t->release_peak_cfg
	    : ((press_peak == WUJI_THP_PRESS_PEAK) ? (int32_t)WUJI_THP_RELEASE_PEAK
	                                           : ((press_peak * 49) / 100));
	if (release_peak < 40) release_peak = 40;
	if (release_peak >= press_peak) release_peak = (press_peak > 1) ? (press_peak - 1) : 1;
	int32_t press_sum = (press_peak == WUJI_THP_PRESS_PEAK)
	    ? (int32_t)WUJI_THP_PRESS_SUM3X3
	    : ((press_peak * 159) / 100);
	int32_t release_sum = (release_peak == WUJI_THP_RELEASE_PEAK)
	    ? (int32_t)WUJI_THP_RELEASE_SUM3X3
	    : ((release_peak * 163) / 100);
	int32_t neighbor_min = press_peak / 4;
	if (neighbor_min < 20) neighbor_min = 20;
	int32_t noise_floor  = (t->noise_floor >= 16) ? t->noise_floor : 16;
	t->last_press_peak   = (int16_t)press_peak;
	t->last_release_peak = (int16_t)release_peak;

	/* Expire stale palm halos cleanly before recording new palms this frame. */
	for (uint8_t hi = 0; hi < WUJI_THP_PALM_HALO_MAX; hi++) {
		if (t->palm_halos[hi].active != 0U && (int32_t)(t->palm_halos[hi].until_ms - now_ms) < 0) {
			t->palm_halos[hi].active = 0U;
		}
	}

	/* Phase 3: Palm rejection via connected-component area (>28 cells above release_peak -> palm)
	 * plus 150 ms palm-halo centroid ring. Non-palm cells store their exact component size (1..28);
	 * palm cells store 255U. */
	for (size_t i = 0; i < n; i++) t->palm_vis[i] = 0U;
	for (size_t i = 0; i < n; i++) {
		if (t->palm_vis[i] != 0U || t->net_scratch[i] < release_peak) continue;
		size_t qh = 0U, qt = 0U;
		t->bfs_q[qt++] = (uint16_t)i;
		t->palm_vis[i] = 1U;
		while (qh < qt) {
			uint16_t cur_idx = t->bfs_q[qh++];
			uint8_t cr = (uint8_t)(cur_idx / t->cols);
			uint8_t cc = (uint8_t)(cur_idx % t->cols);
			static const int8_t kDr[4] = { -1, 1, 0, 0 };
			static const int8_t kDc[4] = { 0, 0, -1, 1 };
			for (int d = 0; d < 4; d++) {
				int nr = (int)cr + kDr[d], nc = (int)cc + kDc[d];
				if (nr < 0 || nr >= (int)t->rows || nc < 0 || nc >= (int)t->cols) continue;
				size_t nidx = (size_t)nr * t->cols + (size_t)nc;
				if (t->palm_vis[nidx] == 0U && t->net_scratch[nidx] >= release_peak) {
					t->palm_vis[nidx] = 1U;
					t->bfs_q[qt++] = (uint16_t)nidx;
				}
			}
		}
		if (qt > WUJI_THP_PALM_MAX_CELLS) {
			t->palm_drops++;
			uint64_t r_sum = 0ULL, c_sum = 0ULL;
			for (size_t k = 0; k < qt; k++) {
				uint16_t pidx = t->bfs_q[k];
				r_sum += (uint64_t)(pidx / t->cols);
				c_sum += (uint64_t)(pidx % t->cols);
				t->palm_vis[pidx] = 255U;
			}
			uint8_t hw = (uint8_t)(t->palm_halo_wr % WUJI_THP_PALM_HALO_MAX);
			t->palm_halos[hw].r_q      = (uint16_t)((r_sum * 256ULL + (uint64_t)(qt / 2U)) / (uint64_t)qt);
			t->palm_halos[hw].c_q      = (uint16_t)((c_sum * 256ULL + (uint64_t)(qt / 2U)) / (uint64_t)qt);
			t->palm_halos[hw].until_ms = now_ms + WUJI_THP_PALM_HALO_TTL_MS;
			t->palm_halos[hw].active   = 1U;
			t->palm_halo_wr = (uint8_t)((hw + 1U) % WUJI_THP_PALM_HALO_MAX);
		} else {
			uint8_t csz = (uint8_t)qt;
			for (size_t k = 0; k < qt; k++) {
				t->palm_vis[t->bfs_q[k]] = csz;
			}
		}
	}

	/* Collect local positive maxima above release_peak with adaptive 5x5 centroid
	 * (pedestal = max(noise_floor, peak/8)) + 2D parabolic refinement + 2nd-moment radius. */
	struct thp_cand raw_cands[16];
	uint8_t raw_cnt = 0;

	for (uint8_t r = 0; r < t->rows; r++) {
		for (uint8_t c = 0; c < t->cols; c++) {
			size_t idx = (size_t)r * t->cols + c;
			if (t->palm_vis[idx] == 255U) continue;
			int32_t d = t->net_scratch[idx];
			if (d < release_peak) continue;

			bool is_peak = true;
			for (int dr = -1; dr <= 1 && is_peak; dr++) {
				for (int dc = -1; dc <= 1; dc++) {
					if (dr == 0 && dc == 0) continue;
					int nr = (int)r + dr, nc = (int)c + dc;
					if (nr < 0 || nr >= (int)t->rows || nc < 0 || nc >= (int)t->cols) continue;
					int32_t nd = t->net_scratch[(size_t)nr * t->cols + (size_t)nc];
					if (nd > d || (nd == d && (nr < (int)r || (nr == (int)r && nc < (int)c)))) {
						is_peak = false;
						break;
					}
				}
			}
			if (!is_peak) continue;

			int32_t sum3x3 = 0;
			uint8_t pos_cells = 0;
			uint8_t box_cells = 0;
			for (int dr = -1; dr <= 1; dr++) {
				for (int dc = -1; dc <= 1; dc++) {
					int nr = (int)r + dr, nc = (int)c + dc;
					if (nr < 0 || nr >= (int)t->rows || nc < 0 || nc >= (int)t->cols) continue;
					box_cells++;
					int32_t nd = t->net_scratch[(size_t)nr * t->cols + (size_t)nc];
					if (nd > 0) sum3x3 += nd;
					if (nd >= neighbor_min) pos_cells++;
				}
			}
			uint8_t eff_box = (box_cells >= 1U) ? box_cells : 9U;
			int32_t eff_release_sum = (release_sum * (int32_t)eff_box) / 9;
			if (sum3x3 < eff_release_sum) continue;

			int32_t ped = d / 8;
			if (ped < noise_floor) ped = noise_floor;
			struct thp_cand item;
			if (!thp_box_centroid(t, (int)r - 2, (int)r + 2, (int)c - 2, (int)c + 2,
			                      ped, r, c, true,
			                      &item.r_q, &item.c_q,
			                      &item.x_sub, &item.y_sub,
			                      &item.x, &item.y,
			                      &item.major_r, &item.minor_r)) {
				continue;
			}
			item.peak       = d;
			item.sum3x3     = sum3x3;
			item.pos_cells  = pos_cells;
			item.box_cells  = eff_box;
			item.comp_cells = t->palm_vis[idx];
			item.peak_r     = r;
			item.peak_c     = c;

			uint8_t pos = raw_cnt;
			if (raw_cnt < 16U) {
				raw_cnt++;
			} else if (item.peak <= raw_cands[15].peak) {
				continue;
			} else {
				pos = 15U;
			}
			while (pos > 0U && item.peak > raw_cands[pos - 1U].peak) {
				raw_cands[pos] = raw_cands[pos - 1U];
				pos--;
			}
			raw_cands[pos] = item;
		}
	}

	/* Tightened Peak NMS: merge ONLY immediate neighbors (dr^2 + dc^2 <= 2) OR broad flat-top
	 * split peaks within dr^2 + dc^2 <= 5 whose valley is >= 80% of the weaker peak. */
	struct thp_cand cands[WUJI_TOUCH_MAX_CONTACTS];
	uint8_t cand_cnt = 0;
	for (uint8_t ri = 0; ri < raw_cnt; ri++) {
		bool merged = false;
		for (uint8_t ai = 0; ai < cand_cnt; ai++) {
			int dr_i = (int)raw_cands[ri].peak_r - (int)cands[ai].peak_r;
			int dc_i = (int)raw_cands[ri].peak_c - (int)cands[ai].peak_c;
			int d2_i = dr_i * dr_i + dc_i * dc_i;
			bool should_merge = false;
			if (d2_i <= 2) {
				should_merge = true;
			} else if (d2_i <= 5) {
				int32_t valley = raw_cands[ri].peak;
				bool has_mid = false;
				for (int k = 1; k <= 3; k++) {
					int sr = ((int)cands[ai].peak_r * (4 - k) + (int)raw_cands[ri].peak_r * k + 2) / 4;
					int sc = ((int)cands[ai].peak_c * (4 - k) + (int)raw_cands[ri].peak_c * k + 2) / 4;
					if ((sr == (int)cands[ai].peak_r && sc == (int)cands[ai].peak_c) ||
					    (sr == (int)raw_cands[ri].peak_r && sc == (int)raw_cands[ri].peak_c)) {
						continue;
					}
					int32_t v = t->net_scratch[(size_t)sr * t->cols + (size_t)sc];
					if (!has_mid || v < valley) {
						valley = v;
						has_mid = true;
					}
				}
				if (has_mid && valley * 100 >= raw_cands[ri].peak * 80) {
					should_merge = true;
				}
			}
			if (should_merge) {
				int r_lo = (cands[ai].peak_r < raw_cands[ri].peak_r ? (int)cands[ai].peak_r : (int)raw_cands[ri].peak_r) - 2;
				int r_hi = (cands[ai].peak_r > raw_cands[ri].peak_r ? (int)cands[ai].peak_r : (int)raw_cands[ri].peak_r) + 2;
				int c_lo = (cands[ai].peak_c < raw_cands[ri].peak_c ? (int)cands[ai].peak_c : (int)raw_cands[ri].peak_c) - 2;
				int c_hi = (cands[ai].peak_c > raw_cands[ri].peak_c ? (int)cands[ai].peak_c : (int)raw_cands[ri].peak_c) + 2;
				int32_t ped = cands[ai].peak / 8;
				if (ped < noise_floor) ped = noise_floor;
				(void)thp_box_centroid(t, r_lo, r_hi, c_lo, c_hi, ped,
				                       cands[ai].peak_r, cands[ai].peak_c, false,
				                       &cands[ai].r_q, &cands[ai].c_q,
				                       &cands[ai].x_sub, &cands[ai].y_sub,
				                       &cands[ai].x, &cands[ai].y,
				                       &cands[ai].major_r, &cands[ai].minor_r);
				if (raw_cands[ri].pos_cells > cands[ai].pos_cells) {
					cands[ai].pos_cells = raw_cands[ri].pos_cells;
				}
				if (raw_cands[ri].box_cells > cands[ai].box_cells) {
					cands[ai].box_cells = raw_cands[ri].box_cells;
				}
				if (raw_cands[ri].comp_cells > cands[ai].comp_cells) {
					cands[ai].comp_cells = raw_cands[ri].comp_cells;
				}
				merged = true;
				break;
			}
		}
		if (!merged && cand_cnt < WUJI_TOUCH_MAX_CONTACTS) {
			cands[cand_cnt++] = raw_cands[ri];
		}
	}

	bool cand_used[WUJI_TOUCH_MAX_CONTACTS];
	bool slot_matched[WUJI_TOUCH_MAX_CONTACTS];
	bool slot_was_active[WUJI_TOUCH_MAX_CONTACTS];
	bool slot_handled[WUJI_TOUCH_MAX_CONTACTS];
	for (uint8_t i = 0; i < WUJI_TOUCH_MAX_CONTACTS; i++) {
		cand_used[i]       = false;
		slot_matched[i]    = false;
		slot_was_active[i] = (t->slots[i].state == 2U);
		slot_handled[i]    = false;
	}

	/* Pass 1: closest-pair velocity-aware matching (tight 358 Q8 ~82 px stationary radius). */
	const int32_t stat_r  = WUJI_THP_STAT_MATCH_Q8;
	const int64_t stat_d2 = (int64_t)stat_r * (int64_t)stat_r;
	for (uint8_t iter = 0; iter < WUJI_TOUCH_MAX_CONTACTS; iter++) {
		int best_s = -1, best_ci = -1;
		int64_t best_d2 = 0;
		for (uint8_t s = 0; s < WUJI_TOUCH_MAX_CONTACTS; s++) {
			if (t->slots[s].state != 2U || slot_handled[s]) continue;
			int32_t prev_vr  = (int32_t)t->slots[s].vr_q;
			int32_t prev_vc  = (int32_t)t->slots[s].vc_q;
			int32_t prev_spd = thp_i32_abs(prev_vr) + thp_i32_abs(prev_vc);
			int32_t max_r    = stat_r;
			if (prev_spd > 128) {
				max_r += prev_spd;
				if (max_r > 973) max_r = 973;
			}
			int64_t max_d2 = (int64_t)max_r * (int64_t)max_r;
			for (uint8_t ci = 0; ci < cand_cnt; ci++) {
				if (cand_used[ci]) continue;
				int64_t dr = (int64_t)cands[ci].r_q - (int64_t)t->slots[s].r_q;
				int64_t dc = (int64_t)cands[ci].c_q - (int64_t)t->slots[s].c_q;
				int64_t d2 = dr * dr + dc * dc;
				if (d2 > max_d2) continue;
				if (d2 > stat_d2 && (dr * (int64_t)prev_vr + dc * (int64_t)prev_vc) <= 0LL) continue;
				if (best_s < 0 || d2 < best_d2) {
					best_d2 = d2;
					best_s  = (int)s;
					best_ci = (int)ci;
				}
			}
		}
		if (best_s < 0) break;

		uint8_t s  = (uint8_t)best_s;
		uint8_t ci = (uint8_t)best_ci;
		slot_handled[s] = true;
		cand_used[ci]   = true;

		int32_t vr = (int32_t)cands[ci].r_q - (int32_t)t->slots[s].r_q;
		int32_t vc = (int32_t)cands[ci].c_q - (int32_t)t->slots[s].c_q;
		if (vr > 1536) vr = 1536; else if (vr < -1536) vr = -1536;
		if (vc > 1536) vc = 1536; else if (vc < -1536) vc = -1536;
		t->slots[s].vr_q    = (int16_t)vr;
		t->slots[s].vc_q    = (int16_t)vc;
		t->slots[s].r_q     = cands[ci].r_q;
		t->slots[s].c_q     = cands[ci].c_q;
		t->slots[s].major_r = cands[ci].major_r;
		t->slots[s].minor_r = cands[ci].minor_r;
		t->slots[s].weight  = (uint16_t)(cands[ci].peak > 65535 ? 65535 : cands[ci].peak);

		/* Smooth integer fixed-point Q16.16 One-Euro Filter (NO liftoff_drop freeze). */
		uint8_t init_x = t->slots[s].filt_init;
		uint8_t init_y = t->slots[s].filt_init;
		int32_t fx = wuji_one_euro_step_q16((int32_t)cands[ci].x_sub,
		                                    &t->slots[s].filt_x_q16,
		                                    &t->slots[s].dx_filt_q16,
		                                    &t->slots[s].prev_raw_x_sub,
		                                    &init_x,
		                                    dt_us,
		                                    WUJI_ONE_EURO_MIN_CUTOFF_Q16,
		                                    WUJI_ONE_EURO_BETA_Q16,
		                                    WUJI_ONE_EURO_D_CUTOFF_Q16);
		int32_t fy = wuji_one_euro_step_q16((int32_t)cands[ci].y_sub,
		                                    &t->slots[s].filt_y_q16,
		                                    &t->slots[s].dy_filt_q16,
		                                    &t->slots[s].prev_raw_y_sub,
		                                    &init_y,
		                                    dt_us,
		                                    WUJI_ONE_EURO_MIN_CUTOFF_Q16,
		                                    WUJI_ONE_EURO_BETA_Q16,
		                                    WUJI_ONE_EURO_D_CUTOFF_Q16);
		t->slots[s].filt_init = 1U;
		if (fx < 0) fx = 0;
		if (fx > (int32_t)WUJI_TOUCH_SUBPX_MAX_X) fx = (int32_t)WUJI_TOUCH_SUBPX_MAX_X;
		if (fy < 0) fy = 0;
		if (fy > (int32_t)WUJI_TOUCH_SUBPX_MAX_Y) fy = (int32_t)WUJI_TOUCH_SUBPX_MAX_Y;
		t->slots[s].smooth_x_sub = (uint16_t)fx;
		t->slots[s].smooth_y_sub = (uint16_t)fy;
		t->slots[s].smooth_x = (uint16_t)(((uint32_t)fx + 5U) / 10U);
		t->slots[s].smooth_y = (uint16_t)(((uint32_t)fy + 5U) / 10U);
		if (t->slots[s].smooth_x > WUJI_DISP_WIDTH)  t->slots[s].smooth_x = WUJI_DISP_WIDTH;
		if (t->slots[s].smooth_y > WUJI_DISP_HEIGHT) t->slots[s].smooth_y = WUJI_DISP_HEIGHT;

		/* Stuck-slot protection: stationary <15 px for >10s (1200 frames) -> auto-lift & local re-converge */
		int32_t ax = thp_i32_abs((int32_t)t->slots[s].smooth_x - (int32_t)t->slots[s].anchor_x);
		int32_t ay = thp_i32_abs((int32_t)t->slots[s].smooth_y - (int32_t)t->slots[s].anchor_y);
		if (ax + ay < 15) {
			if (t->slots[s].still_frames < 65535U) t->slots[s].still_frames++;
		} else {
			t->slots[s].anchor_x = t->slots[s].smooth_x;
			t->slots[s].anchor_y = t->slots[s].smooth_y;
			t->slots[s].still_frames = 0U;
		}
		if (t->slots[s].still_frames >= WUJI_THP_STUCK_FRAMES) {
			int cr = (int)(t->slots[s].r_q >> 8);
			int cc = (int)(t->slots[s].c_q >> 8);
			for (int dr = -2; dr <= 2; dr++) {
				for (int dc = -2; dc <= 2; dc++) {
					int nr = cr + dr, nc = cc + dc;
					if (nr < 0 || nr >= (int)t->rows || nc < 0 || nc >= (int)t->cols) continue;
					size_t nidx = (size_t)nr * t->cols + (size_t)nc;
					t->baseline[nidx] = grid[nidx];
					t->base_q6[nidx]  = (int32_t)grid[nidx] << 6;
				}
			}
			t->slots[s].state = 0U;
			t->slots[s].filt_init = 0U;
			t->slots[s].still_frames = 0U;
		} else {
			slot_matched[s] = true;
		}
	}

	/* Pass 1b: Match pending (state == 1U) slots against remaining unmatched candidates
	 * so a 2-frame confirm candidate in [press_peak, instant_peak - 1] promotes cleanly. */
	for (uint8_t iter = 0; iter < WUJI_TOUCH_MAX_CONTACTS; iter++) {
		int best_s = -1, best_ci = -1;
		int64_t best_d2 = 0;
		for (uint8_t s = 0; s < WUJI_TOUCH_MAX_CONTACTS; s++) {
			if (t->slots[s].state != 1U || slot_handled[s]) continue;
			for (uint8_t ci = 0; ci < cand_cnt; ci++) {
				if (cand_used[ci]) continue;
				int32_t box_n = (cands[ci].box_cells >= 1U) ? (int32_t)cands[ci].box_cells : 9;
				int32_t eff_press_sum = (press_sum * box_n) / 9;
				int32_t eff_bezel_sum = ((int32_t)WUJI_THP_BEZEL_PRESS_SUM3X3 * box_n) / 9;
				if (cands[ci].peak < press_peak || cands[ci].sum3x3 < eff_press_sum || cands[ci].pos_cells < 2U) continue;
				bool in_any_bezel = (cands[ci].peak_r < WUJI_THP_BEZEL_MARGIN ||
				                     cands[ci].peak_r >= (uint8_t)(t->rows - WUJI_THP_BEZEL_MARGIN) ||
				                     cands[ci].peak_c < WUJI_THP_BEZEL_MARGIN ||
				                     cands[ci].peak_c >= (uint8_t)(t->cols - WUJI_THP_BEZEL_MARGIN));
				bool in_side_bezel = (cands[ci].peak_c < WUJI_THP_BEZEL_MARGIN ||
				                      cands[ci].peak_c >= (uint8_t)(t->cols - WUJI_THP_BEZEL_MARGIN));
				if (in_any_bezel && cands[ci].comp_cells > WUJI_THP_BEZEL_MAX_POS_CELLS) {
					continue;
				}
				if (in_side_bezel && cands[ci].comp_cells >= 6U &&
				    (cands[ci].peak < WUJI_THP_BEZEL_PRESS_PEAK ||
				     cands[ci].sum3x3 < eff_bezel_sum)) {
					continue;
				}
				int64_t dr = (int64_t)cands[ci].r_q - (int64_t)t->slots[s].r_q;
				int64_t dc = (int64_t)cands[ci].c_q - (int64_t)t->slots[s].c_q;
				int64_t d2 = dr * dr + dc * dc;
				if (d2 > stat_d2) continue;
				if (best_s < 0 || d2 < best_d2) {
					best_d2 = d2;
					best_s  = (int)s;
					best_ci = (int)ci;
				}
			}
		}
		if (best_s < 0) break;

		uint8_t s  = (uint8_t)best_s;
		uint8_t ci = (uint8_t)best_ci;
		slot_handled[s] = true;
		slot_matched[s] = true;
		cand_used[ci]   = true;

		if (t->slots[s].confirm_frames < 255U) t->slots[s].confirm_frames++;
		t->slots[s].r_q            = cands[ci].r_q;
		t->slots[s].c_q            = cands[ci].c_q;
		t->slots[s].major_r        = cands[ci].major_r;
		t->slots[s].minor_r        = cands[ci].minor_r;
		t->slots[s].weight         = (uint16_t)(cands[ci].peak > 65535 ? 65535 : cands[ci].peak);
		t->slots[s].smooth_x_sub   = cands[ci].x_sub;
		t->slots[s].smooth_y_sub   = cands[ci].y_sub;
		t->slots[s].smooth_x       = cands[ci].x;
		t->slots[s].smooth_y       = cands[ci].y;
		t->slots[s].anchor_x       = cands[ci].x;
		t->slots[s].anchor_y       = cands[ci].y;
		t->slots[s].still_frames   = 0U;
		t->slots[s].filt_init      = 1U;
		t->slots[s].filt_x_q16     = (int32_t)((int64_t)cands[ci].x_sub << 16);
		t->slots[s].filt_y_q16     = (int32_t)((int64_t)cands[ci].y_sub << 16);
		t->slots[s].dx_filt_q16    = 0;
		t->slots[s].dy_filt_q16    = 0;
		t->slots[s].prev_raw_x_sub = (int32_t)cands[ci].x_sub;
		t->slots[s].prev_raw_y_sub = (int32_t)cands[ci].y_sub;
		if (cands[ci].peak >= WUJI_THP_INSTANT_PEAK ||
		    t->slots[s].confirm_frames >= WUJI_THP_CONFIRM_FRAMES) {
			t->slots[s].state = 2U;
		}
	}

	/* Clear unmatched slots cleanly */
	for (uint8_t s = 0; s < WUJI_TOUCH_MAX_CONTACTS; s++) {
		if (!slot_matched[s]) {
			t->slots[s].state          = 0U;
			t->slots[s].filt_init      = 0U;
			t->slots[s].confirm_frames = 0U;
			t->slots[s].vr_q           = 0;
			t->slots[s].vc_q           = 0;
			t->slots[s].still_frames   = 0U;
			t->slots[s].filt_x_q16     = 0;
			t->slots[s].filt_y_q16     = 0;
			t->slots[s].dx_filt_q16    = 0;
			t->slots[s].dy_filt_q16    = 0;
		}
	}

	/* Pass 2: NEW (unmatched) candidates with side-only broad bezel-grip guard, 150 ms palm-halo
	 * suppression, and two-tier confirm (instant frame 1 at >= 225, 2-frame confirm for press..224). */
	const int64_t palm_halo_d2 = (int64_t)WUJI_THP_PALM_HALO_RADIUS_Q8 * (int64_t)WUJI_THP_PALM_HALO_RADIUS_Q8;
	for (uint8_t ci = 0; ci < cand_cnt; ci++) {
		if (cand_used[ci]) continue;
		int32_t box_n = (cands[ci].box_cells >= 1U) ? (int32_t)cands[ci].box_cells : 9;
		int32_t eff_press_sum = (press_sum * box_n) / 9;
		int32_t eff_bezel_sum = ((int32_t)WUJI_THP_BEZEL_PRESS_SUM3X3 * box_n) / 9;
		if (cands[ci].peak < press_peak || cands[ci].sum3x3 < eff_press_sum || cands[ci].pos_cells < 2U) continue;

		/* Outer-2-cell bezel guard (NEW candidates only; active slides untouched):
		 * reject elongated >16-cell contacts on any bezel, and apply elevated peak/sum
		 * threshold only to broad (comp_cells >= 6) side-bezel grips. */
		bool in_any_bezel = (cands[ci].peak_r < WUJI_THP_BEZEL_MARGIN ||
		                     cands[ci].peak_r >= (uint8_t)(t->rows - WUJI_THP_BEZEL_MARGIN) ||
		                     cands[ci].peak_c < WUJI_THP_BEZEL_MARGIN ||
		                     cands[ci].peak_c >= (uint8_t)(t->cols - WUJI_THP_BEZEL_MARGIN));
		bool in_side_bezel = (cands[ci].peak_c < WUJI_THP_BEZEL_MARGIN ||
		                      cands[ci].peak_c >= (uint8_t)(t->cols - WUJI_THP_BEZEL_MARGIN));
		if (in_any_bezel && cands[ci].comp_cells > WUJI_THP_BEZEL_MAX_POS_CELLS) {
			continue;
		}
		if (in_side_bezel && cands[ci].comp_cells >= 6U &&
		    (cands[ci].peak < WUJI_THP_BEZEL_PRESS_PEAK ||
		     cands[ci].sum3x3 < eff_bezel_sum)) {
			continue;
		}

		/* 150 ms palm-halo suppression within 4.5 cells (1152 Q8, squared distance check). */
		bool in_palm_halo = false;
		for (uint8_t hi = 0; hi < WUJI_THP_PALM_HALO_MAX; hi++) {
			if (t->palm_halos[hi].active == 0U) continue;
			if ((int32_t)(t->palm_halos[hi].until_ms - now_ms) < 0) {
				t->palm_halos[hi].active = 0U;
				continue;
			}
			int64_t dr = (int64_t)cands[ci].r_q - (int64_t)t->palm_halos[hi].r_q;
			int64_t dc = (int64_t)cands[ci].c_q - (int64_t)t->palm_halos[hi].c_q;
			if (dr * dr + dc * dc <= palm_halo_d2) {
				in_palm_halo = true;
				break;
			}
		}
		if (in_palm_halo) continue;

		int pick = -1;
		for (uint8_t s = 0; s < WUJI_TOUCH_MAX_CONTACTS; s++) {
			if (t->slots[s].state == 0U && !slot_was_active[s]) {
				pick = (int)s;
				break;
			}
		}
		if (pick < 0) {
			for (uint8_t s = 0; s < WUJI_TOUCH_MAX_CONTACTS; s++) {
				if (t->slots[s].state == 0U) {
					pick = (int)s;
					break;
				}
			}
		}
		if (pick >= 0) {
			uint8_t s = (uint8_t)pick;
			t->slots[s].state          = (cands[ci].peak >= WUJI_THP_INSTANT_PEAK) ? 2U : 1U;
			t->slots[s].confirm_frames = 1U;
			t->slots[s].filt_init      = 1U;
			t->slots[s].major_r        = cands[ci].major_r;
			t->slots[s].minor_r        = cands[ci].minor_r;
			t->slots[s].vr_q           = 0;
			t->slots[s].vc_q           = 0;
			t->slots[s].r_q            = cands[ci].r_q;
			t->slots[s].c_q            = cands[ci].c_q;
			t->slots[s].smooth_x_sub   = cands[ci].x_sub;
			t->slots[s].smooth_y_sub   = cands[ci].y_sub;
			t->slots[s].smooth_x       = cands[ci].x;
			t->slots[s].smooth_y       = cands[ci].y;
			t->slots[s].anchor_x       = cands[ci].x;
			t->slots[s].anchor_y       = cands[ci].y;
			t->slots[s].still_frames   = 0U;
			t->slots[s].weight         = (uint16_t)(cands[ci].peak > 65535 ? 65535 : cands[ci].peak);
			t->slots[s].filt_x_q16     = (int32_t)((int64_t)cands[ci].x_sub << 16);
			t->slots[s].filt_y_q16     = (int32_t)((int64_t)cands[ci].y_sub << 16);
			t->slots[s].dx_filt_q16    = 0;
			t->slots[s].dy_filt_q16    = 0;
			t->slots[s].prev_raw_x_sub = (int32_t)cands[ci].x_sub;
			t->slots[s].prev_raw_y_sub = (int32_t)cands[ci].y_sub;
		}
	}

	uint8_t out_cnt = 0;
	for (uint8_t s = 0; s < WUJI_TOUCH_MAX_CONTACTS; s++) {
		if (t->slots[s].state == 2U) {
			out->pts[out_cnt].valid   = 1U;
			out->pts[out_cnt].id      = s;
			out->pts[out_cnt].x       = t->slots[s].smooth_x;
			out->pts[out_cnt].y       = t->slots[s].smooth_y;
			out->pts[out_cnt].x_sub   = t->slots[s].smooth_x_sub;
			out->pts[out_cnt].y_sub   = t->slots[s].smooth_y_sub;
			out->pts[out_cnt].w       = t->slots[s].weight;
			out->pts[out_cnt].major_r = t->slots[s].major_r;
			out->pts[out_cnt].minor_r = t->slots[s].minor_r;
			out_cnt++;
		}
	}

	/* Anti-Stuck Safety Valve: >=5 simultaneous fingers for >=15 consecutive frames -> clear & recal */
	if (out_cnt >= WUJI_THP_REBAL_FINGERS) {
		t->multi_finger_streak++;
		if (t->multi_finger_streak >= WUJI_THP_REBAL_STREAK) {
			wuji_thp_tracker_recal(t, true);
			out->count = 0U;
			return 0;
		}
	} else {
		t->multi_finger_streak = 0U;
	}

	out->count = out_cnt;
	t->prev = *out;

	if (out_cnt > 0U) {
		t->last_touch_x  = out->pts[0].x;
		t->last_touch_y  = out->pts[0].y;
		t->last_touch_ms = now_ms;
		t->has_touch_ts  = 1U;
		t->quiet_frames  = 0U;
	} else {
		t->last_idle_maxd = max_abs_net;
		bool ema_allowed = (max_pos_net < press_peak) &&
		                   (!t->has_touch_ts || (uint32_t)(now_ms - t->last_touch_ms) > WUJI_THP_IDLE_EMA_MIN_MS);
		bool any_slot_active = false;
		for (uint8_t s = 0; s < WUJI_TOUCH_MAX_CONTACTS; s++) {
			if (t->slots[s].state != 0U) {
				any_slot_active = true;
				break;
			}
		}
		bool hot_ema_tick = ((t->valid_frames & (WUJI_THP_STAT_HOT_EMA_DIV - 1U)) == 0U);
		for (size_t i = 0; i < n; i++) {
			int32_t net = t->net_scratch[i];
			bool did_idle_ema = false;
			if (ema_allowed && net <= 16 && thp_i32_abs(net) < WUJI_THP_IDLE_CELL_MAX) {
				/* Slow per-cell thermal baseline EMA (1/64 Q6) with negative-cap clamp. */
				int32_t b_cur = t->baseline[i];
				int32_t delta = (int32_t)grid[i] - b_cur;
				if (delta < -8) delta = -8;
				if (delta > 32) delta = 32;
				int32_t q6 = t->base_q6[i] + delta;
				t->base_q6[i] = q6;
				int32_t b = (q6 >= 0) ? ((q6 + 32) >> 6) : ((q6 - 32) >> 6);
				if (b > 32767) b = 32767;
				if (b < -32768) b = -32768;
				t->baseline[i] = (int16_t)b;
				did_idle_ema = true;
			}
			/* Stationary localized thermal hotspot absorption:
			 * When no slot is active and a cell stays in (0, 260) with |raw - prev_raw| < 18
			 * for >= 180 consecutive frames (~1.5s at 120 Hz), absorb it slowly via 1/64 EMA
			 * every 8 frames so SoC heat tracks out without affecting real fingers. */
			if (!any_slot_active && t->has_prev_raw != 0U &&
			    net > 0 && net < WUJI_THP_STAT_HOT_MAX_NET &&
			    thp_i32_abs((int32_t)grid[i] - (int32_t)t->prev_raw[i]) < WUJI_THP_STAT_HOT_DELTA_MAX) {
				if (t->stat_cnt[i] < 255U) t->stat_cnt[i]++;
				if (!did_idle_ema && hot_ema_tick && t->stat_cnt[i] >= WUJI_THP_STAT_HOT_FRAMES) {
					int32_t q6 = t->base_q6[i] - net;
					t->base_q6[i] = q6;
					int32_t b = (q6 >= 0) ? ((q6 + 32) >> 6) : ((q6 - 32) >> 6);
					if (b > 32767) b = 32767;
					if (b < -32768) b = -32768;
					t->baseline[i] = (int16_t)b;
				}
			} else {
				t->stat_cnt[i] = 0U;
			}
		}
	}
	if (out_cnt > 0U) {
		for (size_t i = 0; i < n; i++) t->stat_cnt[i] = 0U;
	}
	for (size_t i = 0; i < n; i++) t->prev_raw[i] = grid[i];
	t->has_prev_raw = 1U;

	return (int)out_cnt;
}

int
wuji_thp_tracker_process(struct wuji_thp_tracker *t, const int16_t *grid,
                         int16_t thresh, struct wuji_touch_frame *out)
{
	if (!t) return -1;
	uint32_t fake_ms = (t->valid_frames + 1U) * 8U;
	return wuji_thp_tracker_process_ex(t, grid, thresh, fake_ms, 8333U, out);
}

void
wuji_btn_debouncer_init(struct wuji_btn_debouncer *d, uint8_t threshold)
{
	if (!d) return;
	d->raw_prev = 0;
	d->stable = 0;
	d->same_cnt = 0;
	d->threshold = (threshold == 0U) ? 2U : threshold;
	d->emitted = 0;
}

bool
wuji_btn_debouncer_update(struct wuji_btn_debouncer *d, uint8_t raw_mask, uint8_t *out_mask)
{
	if (!d || !out_mask) return false;
	if (raw_mask == d->raw_prev) {
		if (d->same_cnt < 255U) d->same_cnt++;
	} else {
		d->raw_prev = raw_mask;
		d->same_cnt = 1U;
	}
	if (d->same_cnt >= d->threshold) {
		d->stable = raw_mask;
	}
	/* Ergonomic chord: Vol+ & Vol- pressed together emits AC Home instead of dual volume. */
	uint8_t eff = d->stable;
	if ((eff & (WUJI_BTN_VOL_UP | WUJI_BTN_VOL_DOWN)) == (WUJI_BTN_VOL_UP | WUJI_BTN_VOL_DOWN)) {
		eff = (uint8_t)((eff & ~(WUJI_BTN_VOL_UP | WUJI_BTN_VOL_DOWN)) | WUJI_BTN_HOME);
	}
	*out_mask = eff;
	if (eff != d->emitted) {
		d->emitted = eff;
		return true;
	}
	return false;
}

/*
 * Apple iPadOS 17.7.11 (21H461) IOHIDEventDriver-verified Report Descriptor:
 *  - Collection 1 (Report ID 1): Digitizer / Touch Screen (0x0D/0x04), 10 Finger (0x0D/0x22)
 *    physical collections with TipSwitch(0x42), InRange(0x32), TouchValid(0x47), Untouch(0x34),
 *    TransducerIndex(0x38), X(0..1600, 11.95cm), Y(0..2560, 19.12cm), ContactCount(0x54),
 *    RelativeScanTime(0x56). Untouch(0x34) triggers IOHIDEventDriver collectionDispatch=true.
 *  - Collection 2 (Report ID 2): Consumer / Consumer Control (0x0C/0x01) with Power(0x30),
 *    VolumeIncrement(0xE9), VolumeDecrement(0xEA), ACHome(0x223).
 *    Paired with Transport="FIFO", matches prelinked "Peppy Touch Display" (non-deferred!).
 */
#define WUJI_FINGER_DESC \
	0x05, 0x0D,        /* Usage Page (Digitizer) */ \
	0x09, 0x22,        /* Usage (Finger) */ \
	0xA1, 0x02,        /* Collection (Logical) */ \
	0x09, 0x42,        /*   Usage (Tip Switch) */ \
	0x09, 0x32,        /*   Usage (In Range) */ \
	0x09, 0x47,        /*   Usage (Touch Valid / Confidence) */ \
	0x09, 0x34,        /*   Usage (Untouch -> enables collectionDispatch) */ \
	0x15, 0x00,        /*   Logical Min (0) */ \
	0x25, 0x01,        /*   Logical Max (1) */ \
	0x75, 0x01,        /*   Report Size (1) */ \
	0x95, 0x04,        /*   Report Count (4) */ \
	0x81, 0x02,        /*   Input (Data,Var,Abs) */ \
	0x75, 0x04,        /*   Report Size (4) */ \
	0x95, 0x01,        /*   Report Count (1) */ \
	0x81, 0x03,        /*   Input (Const,Var,Abs) */ \
	0x09, 0x38,        /*   Usage (Transducer Index) */ \
	0x15, 0x00,        /*   Logical Min (0) */ \
	0x25, 0x09,        /*   Logical Max (9) */ \
	0x75, 0x08,        /*   Report Size (8) */ \
	0x95, 0x01,        /*   Report Count (1) */ \
	0x81, 0x02,        /*   Input (Data,Var,Abs) */ \
	0x05, 0x01,        /*   Usage Page (Generic Desktop) */ \
	0x55, 0x0E,        /*   Unit Exponent (-2: 0.01 cm) */ \
	0x65, 0x11,        /*   Unit (Centimeter) */ \
	0x09, 0x30,        /*   Usage (X) */ \
	0x15, 0x00,        /*   Logical Min (0) */ \
	0x26, 0x80, 0x3E,  /*   Logical Max (16000 -> 0.1 px subpixel) */ \
	0x35, 0x00,        /*   Physical Min (0) */ \
	0x46, 0xAB, 0x04,  /*   Physical Max (1195 -> 119.5 mm) */ \
	0x75, 0x10,        /*   Report Size (16) */ \
	0x95, 0x01,        /*   Report Count (1) */ \
	0x81, 0x02,        /*   Input (Data,Var,Abs) */ \
	0x09, 0x31,        /*   Usage (Y) */ \
	0x15, 0x00,        /*   Logical Min (0) */ \
	0x26, 0x00, 0x64,  /*   Logical Max (25600 -> 0.1 px subpixel) */ \
	0x35, 0x00,        /*   Physical Min (0) */ \
	0x46, 0x78, 0x07,  /*   Physical Max (1912 -> 191.2 mm) */ \
	0x75, 0x10,        /*   Report Size (16) */ \
	0x95, 0x01,        /*   Report Count (1) */ \
	0x81, 0x02,        /*   Input (Data,Var,Abs) */ \
	0x05, 0x0D,        /*   Usage Page (Digitizer) */ \
	0x09, 0x48,        /*   Usage (Width, 0.1 mm / 0.01 cm) */ \
	0x09, 0x49,        /*   Usage (Height, 0.1 mm / 0.01 cm) */ \
	0x15, 0x00,        /*   Logical Min (0) */ \
	0x26, 0xFF, 0x00,  /*   Logical Max (255 -> 25.5 mm) */ \
	0x35, 0x00,        /*   Physical Min (0) */ \
	0x46, 0xFF, 0x00,  /*   Physical Max (255 -> 25.5 mm) */ \
	0x75, 0x08,        /*   Report Size (8) */ \
	0x95, 0x02,        /*   Report Count (2) */ \
	0x81, 0x02,        /*   Input (Data,Var,Abs) */ \
	0x55, 0x00,        /*   Unit Exponent (0) */ \
	0x65, 0x00,        /*   Unit (None) */ \
	0xC0               /* End Collection */

static const uint8_t kWujiHidReportDescriptor[] = {
	/* --- Report ID 1: 10-Finger Multi-Touch Digitizer (0x0D / 0x04) --- */
	0x05, 0x0D,        /* Usage Page (Digitizer) */
	0x09, 0x04,        /* Usage (Touch Screen) */
	0xA1, 0x01,        /* Collection (Application) */
	0x85, WUJI_HID_REPORT_TOUCH,
	WUJI_FINGER_DESC,
	WUJI_FINGER_DESC,
	WUJI_FINGER_DESC,
	WUJI_FINGER_DESC,
	WUJI_FINGER_DESC,
	WUJI_FINGER_DESC,
	WUJI_FINGER_DESC,
	WUJI_FINGER_DESC,
	WUJI_FINGER_DESC,
	WUJI_FINGER_DESC,
	0x05, 0x0D,        /* Usage Page (Digitizer) */
	0x09, 0x54,        /* Usage (Contact Count) */
	0x15, 0x00,        /* Logical Min (0) */
	0x25, 0x0A,        /* Logical Max (10) */
	0x75, 0x08,        /* Report Size (8) */
	0x95, 0x01,        /* Report Count (1) */
	0x81, 0x02,        /* Input (Data,Var,Abs) */
	0x55, 0x0C,        /* Unit Exponent (-4: 100 us) */
	0x66, 0x01, 0x10,  /* Unit (Seconds, SI Time) */
	0x09, 0x56,        /* Usage (Relative Scan Time) */
	0x15, 0x00,        /* Logical Min (0) */
	0x27, 0xFF, 0xFF, 0x00, 0x00, /* Logical Max (65535) */
	0x75, 0x10,        /* Report Size (16) */
	0x95, 0x01,        /* Report Count (1) */
	0x81, 0x02,        /* Input (Data,Var,Abs) */
	0x55, 0x00,        /* Unit Exponent (0) */
	0x65, 0x00,        /* Unit (None) */
	0xC0,              /* End Collection (Touch Screen) */

	/* --- Report ID 2: Consumer Control Buttons (0x0C / 0x01) --- */
	0x05, 0x0C,        /* Usage Page (Consumer) */
	0x09, 0x01,        /* Usage (Consumer Control) */
	0xA1, 0x01,        /* Collection (Application) */
	0x85, WUJI_HID_REPORT_BUTTONS,
	0x15, 0x00,        /* Logical Min (0) */
	0x25, 0x01,        /* Logical Max (1) */
	0x75, 0x01,        /* Report Size (1) */
	0x09, 0x30,        /* Usage (Power) */
	0x09, 0xE9,        /* Usage (Volume Increment) */
	0x09, 0xEA,        /* Usage (Volume Decrement) */
	0x09, 0x40,        /* Usage (Menu = iOS/iPadOS Hardware Home Button) */
	0x95, 0x04,        /* Report Count (4) */
	0x81, 0x02,        /* Input (Data,Var,Abs) */
	0x75, 0x04,        /* Report Size (4) */
	0x95, 0x01,        /* Report Count (1) */
	0x81, 0x03,        /* Input (Const,Var,Abs) */
	0xC0               /* End Collection (Consumer Control) */
};

static const uint8_t kWujiHidTouchDescriptor[] = {
	/* Dedicated 10-Finger Multi-Touch Digitizer (Report ID 1) + minimal unused Consumer Control
	 * collection (Report ID 4, never emitted). On iPadOS 27 (24A446 IOHIDFamily-2360.2.2),
	 * IOHIDEventDriver has no standalone (0x0D/0x04) personality; 'Peppy Touch Display' matches
	 * non-deferred on Transport=FIFO + DeviceUsagePairs (0x0C/0x01) + HIDDefaultBehavior="".
	 * Keeping real button reports on WujiHidInput(btn) avoids 'null event' spam and avoids
	 * advertising a fake hardware keyboard (which would suppress the on-screen keyboard). */
	0x05, 0x0D,        /* Usage Page (Digitizer) */
	0x09, 0x04,        /* Usage (Touch Screen) */
	0xA1, 0x01,        /* Collection (Application) */
	0x85, WUJI_HID_REPORT_TOUCH,
	WUJI_FINGER_DESC,
	WUJI_FINGER_DESC,
	WUJI_FINGER_DESC,
	WUJI_FINGER_DESC,
	WUJI_FINGER_DESC,
	WUJI_FINGER_DESC,
	WUJI_FINGER_DESC,
	WUJI_FINGER_DESC,
	WUJI_FINGER_DESC,
	WUJI_FINGER_DESC,
	0x05, 0x0D,        /* Usage Page (Digitizer) */
	0x09, 0x54,        /* Usage (Contact Count) */
	0x15, 0x00,        /* Logical Min (0) */
	0x25, 0x0A,        /* Logical Max (10) */
	0x75, 0x08,        /* Report Size (8) */
	0x95, 0x01,        /* Report Count (1) */
	0x81, 0x02,        /* Input (Data,Var,Abs) */
	0x55, 0x0C,        /* Unit Exponent (-4: 100 us) */
	0x66, 0x01, 0x10,  /* Unit (Seconds, SI Time) */
	0x09, 0x56,        /* Usage (Relative Scan Time) */
	0x15, 0x00,        /* Logical Min (0) */
	0x27, 0xFF, 0xFF, 0x00, 0x00, /* Logical Max (65535) */
	0x75, 0x10,        /* Report Size (16) */
	0x95, 0x01,        /* Report Count (1) */
	0x81, 0x02,        /* Input (Data,Var,Abs) */
	0x55, 0x00,        /* Unit Exponent (0) */
	0x65, 0x00,        /* Unit (None) */
	0xC0,              /* End Collection (Touch Screen) */

	0x05, 0x0C,        /* Usage Page (Consumer) - matches 24A446 Peppy Touch Display (never emitted) */
	0x09, 0x01,        /* Usage (Consumer Control) */
	0xA1, 0x01,        /* Collection (Application) */
	0x85, 0x04,        /* Report ID 4 (unused) */
	0x15, 0x00,
	0x25, 0x01,
	0x75, 0x01,
	0x95, 0x01,
	0x09, 0x40,        /* Menu */
	0x81, 0x02,        /* Input (Data,Var,Abs) */
	0x75, 0x07,
	0x95, 0x01,
	0x81, 0x03,        /* Padding */
	0xC0               /* End Collection (Consumer) */
};

static const uint8_t kWujiHidButtonDescriptor[] = {
	/* Dedicated Consumer Control Hardware Buttons (Report ID 2: Power / Vol+ / Vol- / Home).
	 * Matches 24A446 IOHIDEventDriver 'Peppy Touch Display' (Transport=FIFO + Consumer 0x0C/0x01)
	 * with NO fake Keyboard (0x01/0x06) collection, keeping the iPadOS software keyboard enabled
	 * and keeping Report ID 2 isolated from the 10-finger digitizer (zero 'null event' spam). */
	0x05, 0x0C,        /* Usage Page (Consumer) */
	0x09, 0x01,        /* Usage (Consumer Control) */
	0xA1, 0x01,        /* Collection (Application) */
	0x85, WUJI_HID_REPORT_BUTTONS,
	0x15, 0x00,
	0x25, 0x01,
	0x75, 0x01,
	0x95, 0x04,
	0x09, 0x30,        /* Power */
	0x09, 0xE9,        /* Volume Increment */
	0x09, 0xEA,        /* Volume Decrement */
	0x09, 0x40,        /* Menu / Home */
	0x81, 0x02,        /* Input (Data,Var,Abs) */
	0x75, 0x04,
	0x95, 0x01,
	0x81, 0x03,        /* Padding */
	0xC0               /* End Collection (Consumer) */
};

const uint8_t *
wuji_hid_get_report_descriptor(size_t *len_out)
{
	if (len_out) {
		*len_out = sizeof(kWujiHidReportDescriptor);
	}
	return kWujiHidReportDescriptor;
}

const uint8_t *
wuji_hid_get_touch_report_descriptor(size_t *len_out)
{
	if (len_out) {
		*len_out = sizeof(kWujiHidTouchDescriptor);
	}
	return kWujiHidTouchDescriptor;
}

const uint8_t *
wuji_hid_get_button_report_descriptor(size_t *len_out)
{
	if (len_out) {
		*len_out = sizeof(kWujiHidButtonDescriptor);
	}
	return kWujiHidButtonDescriptor;
}

void
wuji_hid_encode_touch_report_ex(const struct wuji_touch_frame *frame,
                                const struct wuji_touch_frame *prev_frame,
                                uint16_t scan_time,
                                uint8_t out[WUJI_HID_TOUCH_RPT_LEN])
{
	for (size_t i = 0; i < WUJI_HID_TOUCH_RPT_LEN; i++) out[i] = 0;
	out[0] = WUJI_HID_REPORT_TOUCH;

	/* Map active contacts into their fixed per-ID HID logical collection (slot == id),
	 * and preserve (prev.x, prev.y) on Lift-Up so Apple IOHIDEventDriver/UIKit never sees
	 * a (0,0) teleport on UITouchPhaseEnded (which turned taps into touchUpOutside!). */
	const struct wuji_touch_point *cur_by_slot[WUJI_TOUCH_MAX_CONTACTS];
	const struct wuji_touch_point *prev_by_slot[WUJI_TOUCH_MAX_CONTACTS];
	for (uint8_t s = 0; s < WUJI_TOUCH_MAX_CONTACTS; s++) {
		cur_by_slot[s] = NULL;
		prev_by_slot[s] = NULL;
	}
	uint8_t cnt = (frame && frame->count <= WUJI_TOUCH_MAX_CONTACTS) ? frame->count : 0U;
	uint8_t active_cnt = 0;
	for (uint8_t i = 0; i < cnt; i++) {
		if (!frame->pts[i].valid) continue;
		uint8_t slot = (frame->pts[i].id < WUJI_TOUCH_MAX_CONTACTS) ? frame->pts[i].id : i;
		if (cur_by_slot[slot] != NULL) {
			for (uint8_t alt = 0; alt < WUJI_TOUCH_MAX_CONTACTS; alt++) {
				if (cur_by_slot[alt] == NULL) { slot = alt; break; }
			}
		}
		if (cur_by_slot[slot] == NULL) {
			cur_by_slot[slot] = &frame->pts[i];
			active_cnt++;
		}
	}
	uint8_t pcnt = (prev_frame && prev_frame->count <= WUJI_TOUCH_MAX_CONTACTS) ? prev_frame->count : 0U;
	for (uint8_t i = 0; i < pcnt; i++) {
		if (!prev_frame->pts[i].valid) continue;
		uint8_t slot = (prev_frame->pts[i].id < WUJI_TOUCH_MAX_CONTACTS) ? prev_frame->pts[i].id : i;
		if (prev_by_slot[slot] == NULL) {
			prev_by_slot[slot] = &prev_frame->pts[i];
		}
	}

	for (uint8_t slot = 0; slot < WUJI_TOUCH_MAX_CONTACTS; slot++) {
		uint8_t *dst = out + 1U + (size_t)slot * WUJI_HID_TOUCH_SLOT_LEN;
		if (cur_by_slot[slot] != NULL) {
			/* Active contact: TipSwitch=1, InRange=1, TouchValid=1, Untouch=0 */
			dst[0] = 0x07U;
			dst[1] = slot;
			const struct wuji_touch_point *pt = cur_by_slot[slot];
			uint16_t sx = (pt->x_sub != 0U || pt->x == 0U) ? pt->x_sub : (uint16_t)(pt->x * 10U);
			uint16_t sy = (pt->y_sub != 0U || pt->y == 0U) ? pt->y_sub : (uint16_t)(pt->y * 10U);
			if (sx > WUJI_TOUCH_SUBPX_MAX_X) sx = WUJI_TOUCH_SUBPX_MAX_X;
			if (sy > WUJI_TOUCH_SUBPX_MAX_Y) sy = WUJI_TOUCH_SUBPX_MAX_Y;
			uint32_t maj_r = pt->major_r ? (uint32_t)pt->major_r : WUJI_THP_RADIUS_DEF_01MM;
			uint32_t min_r = pt->minor_r ? (uint32_t)pt->minor_r : maj_r;
			uint32_t wd = maj_r * 2U;
			uint32_t ht = min_r * 2U;
			if (wd > 255U) wd = 255U;
			if (ht > 255U) ht = 255U;
			dst[2] = (uint8_t)(sx & 0xFFU);
			dst[3] = (uint8_t)(sx >> 8);
			dst[4] = (uint8_t)(sy & 0xFFU);
			dst[5] = (uint8_t)(sy >> 8);
			dst[6] = (uint8_t)wd;
			dst[7] = (uint8_t)ht;
		} else if (prev_by_slot[slot] != NULL) {
			/* Genuine Lift-Up transition: TipSwitch=0, InRange=0, TouchValid=1, Untouch=1,
			 * preserving last subpixel coordinates so UITouchPhaseEnded stays on target. */
			dst[0] = 0x0CU;
			dst[1] = slot;
			const struct wuji_touch_point *pt = prev_by_slot[slot];
			uint16_t sx = (pt->x_sub != 0U || pt->x == 0U) ? pt->x_sub : (uint16_t)(pt->x * 10U);
			uint16_t sy = (pt->y_sub != 0U || pt->y == 0U) ? pt->y_sub : (uint16_t)(pt->y * 10U);
			if (sx > WUJI_TOUCH_SUBPX_MAX_X) sx = WUJI_TOUCH_SUBPX_MAX_X;
			if (sy > WUJI_TOUCH_SUBPX_MAX_Y) sy = WUJI_TOUCH_SUBPX_MAX_Y;
			dst[2] = (uint8_t)(sx & 0xFFU);
			dst[3] = (uint8_t)(sx >> 8);
			dst[4] = (uint8_t)(sy & 0xFFU);
			dst[5] = (uint8_t)(sy >> 8);
			dst[6] = 0U;
			dst[7] = 0U;
		} else {
			/* Unused idle slot: TouchValid=0, TipSwitch=0, InRange=0, Untouch=0 */
			dst[0] = 0x00U;
			dst[1] = slot;
		}
	}
	out[WUJI_HID_TOUCH_CNT_OFF]      = active_cnt;
	out[WUJI_HID_TOUCH_TIME_OFF]     = (uint8_t)(scan_time & 0xFFU);
	out[WUJI_HID_TOUCH_TIME_OFF + 1] = (uint8_t)(scan_time >> 8);
}

void
wuji_hid_encode_touch_report(const struct wuji_touch_frame *frame,
                             uint16_t scan_time,
                             uint8_t out[WUJI_HID_TOUCH_RPT_LEN])
{
	wuji_hid_encode_touch_report_ex(frame, NULL, scan_time, out);
}

void
wuji_hid_encode_button_report(uint8_t btn_mask, uint8_t out[WUJI_HID_BUTTON_RPT_LEN])
{
	out[0] = WUJI_HID_REPORT_BUTTONS;
	out[1] = btn_mask & 0x0FU;
}

static void
proto_zero(void *dst, size_t n)
{
	uint8_t *b = (uint8_t *)dst;
	for (size_t i = 0; i < n; i++) b[i] = 0;
}

static bool
proto_eq8(const uint8_t *a, const char *b)
{
	for (size_t i = 0; i < 8U; i++) {
		if (a[i] != (uint8_t)b[i]) return false;
	}
	return true;
}

static uint16_t
rd_le16_u(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t
rd_le32_u(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

bool
wuji_cmd_db_parse(const uint8_t *buf, size_t buf_len,
                  const char *res_name, struct wuji_cmd_db_info *info_out)
{
	if (!buf || buf_len < WUJI_CMD_DB_DATA_OFF || !res_name) {
		return false;
	}
	struct wuji_cmd_db_info info;
	proto_zero(&info, sizeof(info));
	info.version = rd_le32_u(buf + 0x00U);
	info.magic   = rd_le32_u(buf + 0x04U);
	if (info.magic != WUJI_CMD_DB_MAGIC) {
		if (info_out) *info_out = info;
		return false;
	}

	/* Build 8-byte null-padded query key matching stock cmd_db_get_header */
	char key[8];
	proto_zero(key, sizeof(key));
	for (size_t i = 0; i < 8U && res_name[i] != '\0'; i++) {
		key[i] = res_name[i];
	}

	bool found = false;
	for (uint32_t r = 0; r < 8U; r++) {
		uint32_t rh_off = WUJI_CMD_DB_RSC_HDR_OFF + r * WUJI_CMD_DB_RSC_HDR_STRIDE;
		uint16_t slv_id  = rd_le16_u(buf + rh_off + 0x00U);
		uint16_t hdr_off = rd_le16_u(buf + rh_off + 0x02U);
		uint16_t cnt     = rd_le16_u(buf + rh_off + 0x06U);
		if (slv_id == 0U) {
			break; /* stock cmd_db_get_header terminates on slv_id == 0 */
		}
		if (slv_id == WUJI_CMD_DB_SLV_VRM) {
			info.vrm_count += cnt;
		}
		if (cnt == 0U) {
			continue;
		}
		size_t base = (size_t)WUJI_CMD_DB_DATA_OFF + (size_t)hdr_off;
		for (uint32_t e = 0; e < cnt; e++) {
			size_t e_off = base + (size_t)e * WUJI_CMD_DB_ENTRY_STRIDE;
			if (e_off + WUJI_CMD_DB_ENTRY_STRIDE > buf_len) {
				break;
			}
			const uint8_t *ent = buf + e_off;
			if (slv_id == WUJI_CMD_DB_SLV_VRM && info.l_sample_count < 8U &&
			    (ent[0] == 'L' || ent[0] == 'l')) {
				char *dst = info.l_samples[info.l_sample_count++];
				for (size_t k = 0; k < 8U; k++) {
					uint8_t ch = ent[k];
					dst[k] = (ch >= 0x20U && ch < 0x7FU) ? (char)ch : '\0';
				}
				dst[8] = '\0';
			}
			if (!found && proto_eq8(ent, key)) {
				info.found_addr   = rd_le32_u(ent + WUJI_CMD_DB_ENTRY_ADDR_OFF);
				info.found_slv_id = slv_id;
				found = (info.found_addr != 0U);
			}
		}
	}

	if (info_out) {
		*info_out = info;
	}
	return found;
}

uint16_t
wuji_spmi_arb_extract_ppid(uint32_t core_ver, uint32_t map_word)
{
	if (wuji_spmi_arb_is_v8(core_ver)) {
		/* stock pmic_arb_init_apid_v8: and x12, x21, #0x1fff */
		return (uint16_t)(map_word & 0x1FFFU);
	}
	/* stock pmic_arb_read_apid_map_v5 / v7: ubfx w8, w21, #8, #12 */
	return (uint16_t)((map_word >> 8) & 0x0FFFU);
}

int32_t
wuji_spmi_arb_select_apid(uint32_t core_ver,
                          const uint32_t *map_words,
                          const uint32_t *owner_words,
                          uint32_t apid_count,
                          uint8_t sid, uint8_t pid,
                          uint8_t want_ee,
                          uint8_t *owner_out)
{
	if (!map_words || apid_count == 0U) {
		if (owner_out) *owner_out = 0xFFU;
		return -1;
	}
	uint16_t target_ppid = (uint16_t)(((uint16_t)(sid & 0x0FU) << 8) | (uint16_t)pid);
	int32_t fallback_apid = -1;
	uint8_t fallback_owner = 0xFFU;

	for (uint32_t apid = 0; apid < apid_count; apid++) {
		uint32_t w = map_words[apid];
		if (w == 0U) continue;
		uint16_t ppid = wuji_spmi_arb_extract_ppid(core_ver, w);
		if (ppid != target_ppid) continue;

		uint8_t own = owner_words ? (uint8_t)(owner_words[apid] & 0x7U) : 0xFFU;
		if (own == want_ee) {
			if (owner_out) *owner_out = own;
			return (int32_t)apid;
		}
		if (fallback_apid < 0) {
			fallback_apid = (int32_t)apid;
			fallback_owner = own;
		}
	}
	if (owner_out) *owner_out = fallback_owner;
	return fallback_apid;
}

bool
wuji_spmi_arb_slot_offset(uint32_t core_ver, uint32_t apid, uint8_t ee,
                          bool is_obsrvr, uint8_t owner, uint32_t region_size,
                          uint32_t *off_out)
{
	if (!off_out) return false;
	/* Never compute a writable chnls slot if owner != ee (prevents XPU Read/Write SEA!) */
	if (!is_obsrvr && owner != ee) {
		return false;
	}
	uint64_t off = 0;
	uint32_t slot_sz = 0;
	if (wuji_spmi_arb_is_v8(core_ver)) {
		if (is_obsrvr) {
			/* stock pmic_arb_offset_v8 (type==1): (apid << 5) + (ee << 18) */
			off = ((uint64_t)(apid & 0xFFFFU) << 5) + ((uint64_t)ee << 18);
			slot_sz = 0x20U;
		} else {
			/* stock pmic_arb_offset_v8 (type==0): apid << 9 */
			off = ((uint64_t)(apid & 0xFFFFU) << 9);
			slot_sz = 0x200U;
		}
	} else {
		if (is_obsrvr) {
			/* v7 obsrvr: apid * 0x1000 + ee * 0x800000 */
			off = ((uint64_t)(apid & 0xFFFFU) << 12) + ((uint64_t)ee << 23);
			slot_sz = 0x1000U;
		} else {
			/* v7 chnls: apid * 0x1000 */
			off = ((uint64_t)(apid & 0xFFFFU) << 12);
			slot_sz = 0x1000U;
		}
	}
	if (off + slot_sz > (uint64_t)region_size) {
		return false;
	}
	*off_out = (uint32_t)off;
	return true;
}

uint32_t
wuji_tlmm_build_gpio_cfg(uint32_t old_cfg, bool output, uint32_t pull, uint32_t drv_str)
{
	uint32_t cfg = (pull & 3U) | ((drv_str & 7U) << 6) | (output ? (1U << 9) : 0U);
	if ((old_cfg & WUJI_TLMM_EGPIO_PRESENT) != 0U) {
		cfg |= WUJI_TLMM_EGPIO_ENABLE;
	}
	return cfg;
}

uint32_t
wuji_tlmm_build_func_cfg(uint32_t old_cfg, uint32_t func, uint32_t pull, uint32_t drv_str)
{
	uint32_t cfg = (pull & 3U) | ((func & 0xFU) << 2) | ((drv_str & 7U) << 6);
	if ((old_cfg & WUJI_TLMM_EGPIO_PRESENT) != 0U) {
		cfg |= WUJI_TLMM_EGPIO_ENABLE;
	}
	return cfg;
}

/* SM8850 (gcc-canoe.ko) QUPv3 RCG2 Hardware DFS rate calculator (matches Linux clk-rcg2.c calc_rate) */
uint32_t
wuji_gcc_rcg2_dfs_calc_hz(uint32_t perf_cfg, uint32_t perf_m, uint32_t perf_n)
{
	uint32_t src_cfg = (perf_cfg >> 8) & 0x7U;
	uint64_t parent_hz = 0;
	if (src_cfg == 0U) {
		parent_hz = 19200000ULL;  /* bi_tcxo */
	} else if (src_cfg == 1U) {
		parent_hz = 600000000ULL; /* gcc_gpll0 */
	} else if (src_cfg == 6U) {
		parent_hz = 300000000ULL; /* gcc_gpll0_out_even */
	} else {
		return 0U;
	}
	uint32_t hid_div = perf_cfg & 0x1FU;
	uint64_t rate = parent_hz;
	if (hid_div > 1U) {
		rate = (rate * 2ULL) / (uint64_t)(hid_div + 1U);
	}
	uint32_t mode = (perf_cfg >> 12) & 0x3U;
	if (mode != 0U) {
		uint32_t m = perf_m & 0xFFFFU;
		uint32_t not_n_minus_m = (~perf_n) & 0xFFFFU;
		uint32_t n = not_n_minus_m + m;
		if (m == 0U || n == 0U || m > n) {
			return 0U;
		}
		rate = (rate * (uint64_t)m) / (uint64_t)n;
	}
	return (rate > 0xFFFFFFFFULL) ? 0xFFFFFFFFU : (uint32_t)rate;
}

size_t
wuji_gcc_rcg2_build_spi_plan(const uint32_t dfs_hz[WUJI_GCC_DFS_SLOTS],
                             uint32_t max_spi_hz,
                             struct wuji_spi_clk_cand *out,
                             size_t max_out)
{
	if (!dfs_hz || !out || max_out == 0U || max_spi_hz == 0U) return 0U;

	/* Target SPI wire speeds in descending preference (capped at max_spi_hz; stock TB324ZC DT max is 30 MHz).
	 * Prefer div >= 2 on high-rate DFS slots first (cleanest 50% duty cycle), then div == 1. */
	static const uint32_t kTargets[8] = {
		30000000U, 25000000U, 20000000U, 19200000U, 16000000U, 15000000U, 10000000U, 5000000U
	};
	size_t cnt = 0;
	for (unsigned pass = 0; pass < 2U && cnt < max_out; pass++) {
		/* pass 0: prefer div >= 2 (se_hz >= 2 * target); pass 1: allow div == 1 (e.g. 19.2M / 1) */
		for (unsigned ti = 0; ti < 8U && cnt < max_out; ti++) {
			uint32_t tgt = kTargets[ti];
			if (tgt > max_spi_hz) tgt = max_spi_hz;
			int best_slot = -1;
			uint32_t best_actual = 0;
			uint32_t best_div = 0;
			for (unsigned si = 0; si < WUJI_GCC_DFS_SLOTS; si++) {
				uint32_t se = dfs_hz[si];
				if (se < 1000000U) continue;
				uint32_t div = (se + tgt - 1U) / tgt;
				if (div == 0U || div > 255U) continue;
				if (pass == 0U && div < 2U) continue;
				if (pass == 1U && div != 1U) continue;
				uint32_t act = se / div;
				if (act > max_spi_hz + 500000U) continue;
				if (act < (tgt * 7U) / 10U) continue;
				if (act > best_actual || (act == best_actual && best_slot >= 0 && se < dfs_hz[best_slot])) {
					best_actual = act;
					best_div = div;
					best_slot = (int)si;
				}
			}
			if (best_slot >= 0) {
				bool dup = false;
				for (size_t k = 0; k < cnt; k++) {
					if (out[k].clk_sel == (uint8_t)best_slot && out[k].div == (uint8_t)best_div) {
						dup = true;
						break;
					}
				}
				if (!dup) {
					out[cnt].clk_sel   = (uint8_t)best_slot;
					out[cnt].div       = (uint8_t)best_div;
					out[cnt].se_hz     = dfs_hz[best_slot];
					out[cnt].req_hz    = tgt;
					out[cnt].actual_hz = best_actual;
					cnt++;
				}
			}
		}
	}
	return cnt;
}
