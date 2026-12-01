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
wuji_touch_map_coords(uint32_t raw_x, uint32_t raw_y,
                      uint32_t raw_max_x, uint32_t raw_max_y,
                      bool swap_xy, bool invert_x, bool invert_y,
                      uint16_t *disp_x, uint16_t *disp_y)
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

	uint32_t dx = (raw_x * WUJI_DISP_WIDTH + (raw_max_x / 2U)) / raw_max_x;
	uint32_t dy = (raw_y * WUJI_DISP_HEIGHT + (raw_max_y / 2U)) / raw_max_y;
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
		uint16_t dx = 0, dy = 0;
		wuji_touch_map_coords(rx, ry, raw_max_x, raw_max_y, swap_xy, invert_x, invert_y, &dx, &dy);
		out->pts[out_cnt].valid = 1U;
		out->pts[out_cnt].id = id;
		out->pts[out_cnt].x = dx;
		out->pts[out_cnt].y = dy;
		out->pts[out_cnt].w = rw;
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
	if (flen <= GT9976_THP_HDR_LEN || flen > 10240U) {
		return false;
	}
	*frame_len_out = flen;
	return true;
}

const int16_t *
wuji_goodix_extract_thp_mutual(const uint8_t *frame_buf, size_t frame_len,
                               uint8_t rows, uint8_t cols)
{
	if (!frame_buf || frame_len <= GT9976_THP_HDR_LEN || rows == 0U || cols == 0U) {
		return NULL;
	}
	size_t need_bytes = (size_t)rows * (size_t)cols * 2U;
	uint8_t sub_cnt = frame_buf[10]; /* Verified from goodix_poll_rawdata 0x109ec */
	if (sub_cnt > 0U) {
		size_t off = GT9976_THP_HDR_LEN;
		for (uint8_t i = 0; i < sub_cnt && off + 4U <= frame_len; i++) {
			uint16_t pkg_len  = rd_le16(frame_buf + off);
			uint16_t pkg_type = rd_le16(frame_buf + off + 2U);
			if (pkg_len < 4U || off + (size_t)pkg_len > frame_len) {
				break;
			}
			/* Verified from goodix_poll_rawdata 0x10a44..0x10ab4: type 0x000A mutual grid starts at +12 */
			if (pkg_type == GT9976_THP_PKG_MUTUAL &&
			    (size_t)pkg_len >= 12U + need_bytes &&
			    off + 12U + need_bytes <= frame_len) {
				return (const int16_t *)(frame_buf + off + 12U);
			}
			off += (size_t)pkg_len;
		}
		return NULL;
	}
	/* Direct grid fallback when sub_cnt == 0 */
	if (frame_len >= GT9976_THP_HDR_LEN + need_bytes) {
		return (const int16_t *)(frame_buf + GT9976_THP_HDR_LEN);
	}
	return NULL;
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

static inline int32_t
thp_abs_delta(int16_t sample, int16_t base)
{
	int32_t d = (int32_t)sample - (int32_t)base;
	return (d < 0) ? -d : d;
}

int
wuji_thp_tracker_process(struct wuji_thp_tracker *t, const int16_t *grid,
                         int16_t thresh, struct wuji_touch_frame *out)
{
	if (!t || !grid || !out || t->rows < 3U || t->cols < 3U) {
		return -1;
	}
	for (size_t i = 0; i < sizeof(*out); i++) ((uint8_t *)out)[i] = 0;

	size_t n = (size_t)t->rows * (size_t)t->cols;
	if (!t->base_ready) {
		if (t->base_frames == 0U) {
			for (size_t i = 0; i < n; i++) t->baseline[i] = grid[i];
		} else {
			for (size_t i = 0; i < n; i++) {
				t->baseline[i] = (int16_t)(((int32_t)t->baseline[i] * 3 + (int32_t)grid[i]) / 4);
			}
		}
		t->base_frames++;
		if (t->base_frames >= 4U) {
			t->base_ready = 1U;
		}
		return 0;
	}

	/* Find up to 10 local maxima above threshold (abs delta handles both raw mutual drop & positive diff). */
	uint8_t cnt = 0;
	for (uint8_t r = 0; r < t->rows && cnt < WUJI_TOUCH_MAX_CONTACTS; r++) {
		for (uint8_t c = 0; c < t->cols && cnt < WUJI_TOUCH_MAX_CONTACTS; c++) {
			int32_t d = thp_abs_delta(grid[(size_t)r * t->cols + c], t->baseline[(size_t)r * t->cols + c]);
			if (d < thresh) continue;
			bool is_peak = true;
			for (int dr = -1; dr <= 1 && is_peak; dr++) {
				for (int dc = -1; dc <= 1; dc++) {
					if (dr == 0 && dc == 0) continue;
					int nr = (int)r + dr, nc = (int)c + dc;
					if (nr < 0 || nr >= (int)t->rows || nc < 0 || nc >= (int)t->cols) continue;
					int32_t nd = thp_abs_delta(grid[(size_t)nr * t->cols + (size_t)nc],
					                           t->baseline[(size_t)nr * t->cols + (size_t)nc]);
					if (nd > d || (nd == d && (nr < (int)r || (nr == (int)r && nc < (int)c)))) {
						is_peak = false;
						break;
					}
				}
			}
			if (!is_peak) continue;

			int64_t sum_w = 0, sum_r = 0, sum_c = 0;
			for (int dr = -1; dr <= 1; dr++) {
				for (int dc = -1; dc <= 1; dc++) {
					int nr = (int)r + dr, nc = (int)c + dc;
					if (nr < 0 || nr >= (int)t->rows || nc < 0 || nc >= (int)t->cols) continue;
					int32_t nd = thp_abs_delta(grid[(size_t)nr * t->cols + (size_t)nc],
					                           t->baseline[(size_t)nr * t->cols + (size_t)nc]);
					if (nd > thresh / 4) {
						sum_w += nd;
						sum_r += (int64_t)nd * nr;
						sum_c += (int64_t)nd * nc;
					}
				}
			}
			if (sum_w <= 0) continue;
			uint32_t cx_q = (uint32_t)((sum_c * 256LL) / sum_w);
			uint32_t ry_q = (uint32_t)((sum_r * 256LL) / sum_w);
			uint16_t dx = 0, dy = 0;
			wuji_touch_map_coords(cx_q, ry_q,
			                      (uint32_t)(t->cols - 1U) * 256U,
			                      (uint32_t)(t->rows - 1U) * 256U,
			                      false, false, false, &dx, &dy);
			out->pts[cnt].valid = 1U;
			out->pts[cnt].id = cnt;
			out->pts[cnt].x = dx;
			out->pts[cnt].y = dy;
			out->pts[cnt].w = (uint16_t)(d > 0xFFFF ? 0xFFFF : d);
			cnt++;
		}
	}

	/* Nearest-neighbor persistent ID matching against previous frame. */
	uint16_t used_ids = 0;
	uint8_t assigned[WUJI_TOUCH_MAX_CONTACTS];
	for (uint8_t i = 0; i < cnt; i++) assigned[i] = 0xFFU;
	for (uint8_t i = 0; i < cnt; i++) {
		uint32_t best_dist = 320U * 320U;
		uint8_t best_id = 0xFFU;
		for (uint8_t j = 0; j < t->prev.count; j++) {
			uint8_t pid = t->prev.pts[j].id;
			if (pid >= WUJI_TOUCH_MAX_CONTACTS || (used_ids & (1U << pid))) continue;
			int32_t ex = (int32_t)out->pts[i].x - (int32_t)t->prev.pts[j].x;
			int32_t ey = (int32_t)out->pts[i].y - (int32_t)t->prev.pts[j].y;
			uint32_t dist = (uint32_t)(ex * ex + ey * ey);
			if (dist < best_dist) {
				best_dist = dist;
				best_id = pid;
			}
		}
		if (best_id != 0xFFU) {
			assigned[i] = best_id;
			used_ids |= (uint16_t)(1U << best_id);
		}
	}
	for (uint8_t i = 0; i < cnt; i++) {
		if (assigned[i] == 0xFFU) {
			for (uint8_t id = 0; id < WUJI_TOUCH_MAX_CONTACTS; id++) {
				if ((used_ids & (1U << id)) == 0U) {
					assigned[i] = id;
					used_ids |= (uint16_t)(1U << id);
					break;
				}
			}
		}
		out->pts[i].id = (assigned[i] < WUJI_TOUCH_MAX_CONTACTS) ? assigned[i] : i;
	}
	out->count = cnt;
	t->prev = *out;

	/* Gentle baseline drift tracking only when completely untouched. */
	if (cnt == 0U) {
		for (size_t i = 0; i < n; i++) {
			int32_t diff = (int32_t)grid[i] - (int32_t)t->baseline[i];
			if (diff > -thresh / 2 && diff < thresh / 2) {
				t->baseline[i] = (int16_t)(((int32_t)t->baseline[i] * 15 + (int32_t)grid[i]) / 16);
			}
		}
	}
	return (int)cnt;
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
	0x26, 0x40, 0x06,  /*   Logical Max (1600) */ \
	0x35, 0x00,        /*   Physical Min (0) */ \
	0x46, 0xAB, 0x04,  /*   Physical Max (1195 -> 11.95 cm) */ \
	0x75, 0x10,        /*   Report Size (16) */ \
	0x95, 0x01,        /*   Report Count (1) */ \
	0x81, 0x02,        /*   Input (Data,Var,Abs) */ \
	0x09, 0x31,        /*   Usage (Y) */ \
	0x15, 0x00,        /*   Logical Min (0) */ \
	0x26, 0x00, 0x0A,  /*   Logical Max (2560) */ \
	0x35, 0x00,        /*   Physical Min (0) */ \
	0x46, 0x78, 0x07,  /*   Physical Max (1912 -> 19.12 cm) */ \
	0x75, 0x10,        /*   Report Size (16) */ \
	0x95, 0x01,        /*   Report Count (1) */ \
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
	0x09, 0x56,        /* Usage (Relative Scan Time) */
	0x15, 0x00,        /* Logical Min (0) */
	0x27, 0xFF, 0xFF, 0x00, 0x00, /* Logical Max (65535) */
	0x75, 0x10,        /* Report Size (16) */
	0x95, 0x01,        /* Report Count (1) */
	0x81, 0x02,        /* Input (Data,Var,Abs) */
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

const uint8_t *
wuji_hid_get_report_descriptor(size_t *len_out)
{
	if (len_out) {
		*len_out = sizeof(kWujiHidReportDescriptor);
	}
	return kWujiHidReportDescriptor;
}

void
wuji_hid_encode_touch_report(const struct wuji_touch_frame *frame,
                             uint16_t scan_time,
                             uint8_t out[WUJI_HID_TOUCH_RPT_LEN])
{
	for (size_t i = 0; i < WUJI_HID_TOUCH_RPT_LEN; i++) out[i] = 0;
	out[0] = WUJI_HID_REPORT_TOUCH;

	uint8_t cnt = (frame && frame->count <= WUJI_TOUCH_MAX_CONTACTS) ? frame->count : 0U;
	for (uint8_t slot = 0; slot < WUJI_TOUCH_MAX_CONTACTS; slot++) {
		uint8_t *dst = out + 1U + (size_t)slot * 6U;
		if (slot < cnt && frame->pts[slot].valid) {
			/* TipSwitch=1, InRange=1, TouchValid=1, Untouch=0 */
			dst[0] = 0x07U;
			dst[1] = (frame->pts[slot].id < WUJI_TOUCH_MAX_CONTACTS) ? frame->pts[slot].id : slot;
			uint16_t x = frame->pts[slot].x;
			uint16_t y = frame->pts[slot].y;
			if (x > WUJI_DISP_WIDTH)  x = WUJI_DISP_WIDTH;
			if (y > WUJI_DISP_HEIGHT) y = WUJI_DISP_HEIGHT;
			dst[2] = (uint8_t)(x & 0xFFU);
			dst[3] = (uint8_t)(x >> 8);
			dst[4] = (uint8_t)(y & 0xFFU);
			dst[5] = (uint8_t)(y >> 8);
		} else {
			/* Lifted / inactive slot: TipSwitch=0, InRange=0, TouchValid=1, Untouch=1 */
			dst[0] = 0x0CU;
			dst[1] = slot;
		}
	}
	out[61] = cnt;
	out[62] = (uint8_t)(scan_time & 0xFFU);
	out[63] = (uint8_t)(scan_time >> 8);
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
