/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Goodix GT9976N (BRL-D) SPI framing, dual-mode touch parser (Berlin-D coords + THP centroid),
 * button debouncer, and Apple 21H461 IOHIDEventDriver report encoder.
 * Pure freestanding C: shared identically between XNU kernel and ASan+UBSan host tests. */
#ifndef WUJI_GOODIX_PROTO_H
#define WUJI_GOODIX_PROTO_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WUJI_TOUCH_MAX_CONTACTS  10U
#define WUJI_DISP_WIDTH          1600U
#define WUJI_DISP_HEIGHT         2560U
#define WUJI_RAW_MAX_X_DEFAULT   16000U
#define WUJI_RAW_MAX_Y_DEFAULT   25600U

/* Exact GT9976N SPI framing (verified from TB324ZC gt9976n_thp_core.ko). */
#define GT9976_SPI_FLAG_WR       0xF0U
#define GT9976_SPI_FLAG_RD       0xF1U
#define GT9976_SPI_WR_PREFIX     5U   /* [0xF0, addr3, addr2, addr1, addr0] */
#define GT9976_SPI_RD_PREFIX     8U   /* [0xF1, addr3, addr2, addr1, addr0, 0xFF, 0xFF, 0xFF] */

#define GT9976_ADDR_LINK_TEST    0x00010000U
#define GT9976_ADDR_VERSION      0x00010014U
#define GT9976_ADDR_IC_INFO      0x00010070U
#define GT9976_ADDR_COORD_DEF    0x00010308U
#define GT9976_ADDR_CMD_DEF      0x00010174U

#define GT9976_VERSION_LEN       28U
#define GT9976_IC_INFO_MAX_LEN   256U
#define GT9976_THP_HDR_LEN       16U
#define GT9976_COORD_HDR_LEN     8U
#define GT9976_COORD_PT_LEN      8U

/* HID Report IDs & lengths */
#define WUJI_HID_REPORT_TOUCH    1U
#define WUJI_HID_REPORT_BUTTONS  2U
#define WUJI_HID_REPORT_KEYBOARD 3U
#define WUJI_HID_TOUCH_RPT_LEN   64U  /* 1B ID + 10*(1B flags + 1B id + 2B x + 2B y) + 1B count + 2B scan_time */
#define WUJI_HID_BUTTON_RPT_LEN  2U   /* 1B ID + 1B bitmask (Power, Vol+, Vol-, AC Home) */

#define WUJI_BTN_POWER           (1U << 0)
#define WUJI_BTN_VOL_UP          (1U << 1)
#define WUJI_BTN_VOL_DOWN        (1U << 2)
#define WUJI_BTN_HOME            (1U << 3)

struct wuji_touch_point {
	uint8_t  valid;
	uint8_t  id;
	uint16_t x;       /* display coords 0..WUJI_DISP_WIDTH */
	uint16_t y;       /* display coords 0..WUJI_DISP_HEIGHT */
	uint16_t w;       /* width/pressure */
};

struct wuji_touch_frame {
	uint8_t count;
	struct wuji_touch_point pts[WUJI_TOUCH_MAX_CONTACTS];
};

struct wuji_goodix_version {
	char    rom_pid[7];
	uint8_t rom_vid[3];
	char    patch_pid[9];
	uint8_t patch_vid[4];
	bool    valid;
};

#define GT9976_THP_PKG_MUTUAL    0x000AU
#define GT9976_THP_PKG_MUTUAL_EX 0x000BU
#define GT9976_THP_PKG_SELF      0x0014U
#define WUJI_THP_MAX_DIM         48U

/* r41 THP4 calibration & anti-ghost constants (tuned to 101 KB COM4 live data: idle_maxd=22..42, finger pkd=474) */
#define WUJI_THP_WARMUP_SKIP      64U
#define WUJI_THP_BASE_AVG_FRAMES  32U
#define WUJI_THP_PRESS_PEAK       155
#define WUJI_THP_RELEASE_PEAK     105
#define WUJI_THP_INSTANT_PEAK     185  /* >=185 & >=2 cells -> 1-frame instant tap; 155..184 -> 2-frame (~16 ms) */
#define WUJI_THP_PRESS_SUM3X3     250
#define WUJI_THP_RELEASE_SUM3X3   140
#define WUJI_THP_IDLE_CELL_MAX    95   /* per-cell idle baseline update gate (isolated edge noise never freezes panel) */
#define WUJI_THP_CMR_BG_MAX       120  /* exclude |diff| > 120 when computing trimmed common-mode background mean */
#define WUJI_THP_ROW_CMR_CLAMP    140  /* per-RX-row CMR clamp (cancels horizontal OLED scan & bottom-bezel drift) */
#define WUJI_THP_COL_CMR_CLAMP    140  /* per-TX-col CMR clamp (cancels vertical TX excitation ripples) */
#define WUJI_THP_REBAL_CM_LIMIT   150  /* persistent |cm_offset| > 150 triggers baseline recalibration */
#define WUJI_THP_REBAL_JUMP_CELL  120  /* >25% of cells with |net| > 120 triggers immediate recalibration */
#define WUJI_THP_REBAL_FINGERS    5U   /* >=5 simultaneous contacts for >=15 frames triggers recalibration */
#define WUJI_THP_REBAL_STREAK     15U
#define WUJI_THP_PALM_MAX_CELLS   48U  /* connected component >48 cells filtered as palm (allows wide thumb swipes) */
#define WUJI_THP_STUCK_FRAMES     1200U /* >10s stationary <15px auto-lifts & locally re-converges */
#define WUJI_THP_IDLE_DRIFT_MAX   120
#define WUJI_THP_GLITCH_DELTA     2000

struct wuji_goodix_ic_info {
	uint16_t length;
	uint8_t  info_ver;
	uint32_t touch_data_addr;
	uint32_t cmd_addr;
	uint32_t frame_addr;
	uint16_t frame_len;
	uint32_t fw_buf_addr;
	uint32_t mutual_raw_addr;
	uint32_t esd_addr;
	uint16_t max_x;
	uint16_t max_y;
	uint8_t  drv_num;
	uint8_t  sen_num;
	bool     valid;
};

#define WUJI_THP_FAIL_NONE       0U
#define WUJI_THP_FAIL_HDRSUM     1U
#define WUJI_THP_FAIL_FLEN       2U
#define WUJI_THP_FAIL_SEQ        3U
#define WUJI_THP_FAIL_SUB        4U

struct wuji_thp_frame_meta {
	uint16_t frame_len;
	uint16_t head_seq;
	uint16_t tail_seq;
	uint8_t  sub_cnt;
	uint8_t  fail_reason; /* 0=ok, 1=hdrsum, 2=flen, 3=seq(torn), 4=sub */
	uint16_t pkg_type;
	uint16_t mutual_len;
};

struct wuji_thp_slot {
	uint8_t  state;     /* 0 = free, 1 = pending (1st frame), 2 = confirmed active */
	uint8_t  drop_flag; /* 1 if previous frame saw sharp liftoff capacitance drop */
	uint16_t r_q;       /* Q8 row coordinate */
	uint16_t c_q;       /* Q8 col coordinate */
	int16_t  vr_q;      /* previous-frame Q8 row velocity (for velocity-aware match radius) */
	int16_t  vc_q;      /* previous-frame Q8 col velocity (for velocity-aware match radius) */
	uint16_t smooth_x;  /* smoothed display X (0..WUJI_DISP_WIDTH) */
	uint16_t smooth_y;  /* smoothed display Y (0..WUJI_DISP_HEIGHT) */
	uint16_t anchor_x;  /* stuck-slot stationary anchor X */
	uint16_t anchor_y;  /* stuck-slot stationary anchor Y */
	uint16_t still_frames;
	uint16_t weight;    /* peak net diff */
};

struct wuji_thp_top_cell {
	uint8_t  r;
	uint8_t  c;
	int16_t  raw;
	int16_t  ref;
	int32_t  net;
};

struct wuji_thp_tracker {
	uint8_t  rows;
	uint8_t  cols;
	uint8_t  base_ready;
	uint8_t  warmup_skipped;
	uint8_t  base_frames;
	uint8_t  quiet_frames;
	uint8_t  multi_finger_streak;
	uint8_t  cm_bad_streak;
	int16_t  press_peak_cfg;   /* runtime-tunable via COM4 `e <press> <rel>` (0 = use arg/default) */
	int16_t  release_peak_cfg; /* runtime-tunable via COM4 `e <press> <rel>` (0 = auto ~68% / WUJI_THP_RELEASE_PEAK) */
	int16_t  baseline[WUJI_THP_MAX_DIM * WUJI_THP_MAX_DIM];
	int32_t  base_q5[WUJI_THP_MAX_DIM * WUJI_THP_MAX_DIM];   /* Q5 fixed-point baseline for zero-drift 1/32 IIR */
	int32_t  base_accum[WUJI_THP_MAX_DIM * WUJI_THP_MAX_DIM];
	struct wuji_thp_slot slots[WUJI_TOUCH_MAX_CONTACTS];
	struct wuji_touch_frame prev;
	/* Calibration & runtime telemetry (read by wuji: tch-cal: & COM4 `m`) */
	int16_t  last_base_avg;
	int16_t  last_min;
	int16_t  last_max;
	int32_t  last_cm_offset;
	int32_t  last_idle_maxd;
	int32_t  max_peak_diff;
	int16_t  last_press_peak;
	int16_t  last_release_peak;
	uint16_t last_touch_x;
	uint16_t last_touch_y;
	uint32_t valid_frames;
	uint32_t glitch_drops;
	uint32_t rebal_count;
	uint32_t palm_drops;
	struct wuji_thp_top_cell top5[5];
	uint8_t  top5_cnt;
	/* Reusable scratch arrays (avoid allocating >10 KB on 16 KiB XNU thread_call stack) */
	int32_t  net_scratch[WUJI_THP_MAX_DIM * WUJI_THP_MAX_DIM];
	int32_t  med_scratch[WUJI_THP_MAX_DIM * WUJI_THP_MAX_DIM];
	uint8_t  palm_vis[WUJI_THP_MAX_DIM * WUJI_THP_MAX_DIM];
	uint16_t bfs_q[WUJI_THP_MAX_DIM * WUJI_THP_MAX_DIM];
};

struct wuji_btn_debouncer {
	uint8_t raw_prev;
	uint8_t stable;
	uint8_t same_cnt;
	uint8_t threshold;
	uint8_t emitted;
};

uint16_t wuji_goodix_sum16(const uint8_t *buf, size_t len);
size_t   wuji_goodix_build_read_tx(uint32_t addr, size_t read_len, uint8_t *tx_buf, size_t tx_cap);
size_t   wuji_goodix_build_write_tx(uint32_t addr, const uint8_t *data, size_t len, uint8_t *tx_buf, size_t tx_cap);

bool     wuji_goodix_parse_version(const uint8_t buf[GT9976_VERSION_LEN], struct wuji_goodix_version *out);
bool     wuji_goodix_parse_ic_info(const uint8_t *buf, size_t buf_len, struct wuji_goodix_ic_info *out);

void     wuji_touch_map_coords(uint32_t raw_x, uint32_t raw_y,
                               uint32_t raw_max_x, uint32_t raw_max_y,
                               bool swap_xy, bool invert_x, bool invert_y,
                               uint16_t *disp_x, uint16_t *disp_y);

/* Mode A: Goodix Berlin-D standard coordinate packet parser. Returns >=0 on valid frame, -1 on invalid. */
int      wuji_goodix_parse_coord_packet(const uint8_t *pkt, size_t pkt_len,
                                        uint32_t raw_max_x, uint32_t raw_max_y,
                                        bool swap_xy, bool invert_x, bool invert_y,
                                        struct wuji_touch_frame *out);

/* Mode B: THP4 raw-frame header + torn-frame tail-seq check, 0x000A/0x000B extractor, and anti-ghost tracker. */
bool     wuji_goodix_check_thp_hdr(const uint8_t hdr[GT9976_THP_HDR_LEN], uint16_t *frame_len_out);
bool     wuji_goodix_validate_thp_frame(const uint8_t *frame_buf, size_t frame_len,
                                        struct wuji_thp_frame_meta *meta_out);
const int16_t *wuji_goodix_extract_thp_mutual_ex(const uint8_t *frame_buf, size_t frame_len,
                                                 uint8_t rows, uint8_t cols,
                                                 struct wuji_thp_frame_meta *meta_out);
void     wuji_goodix_transpose_thp_tx_major(const int16_t *src_tx_major, int16_t *dst_rx_major,
                                            uint8_t tx_cnt, uint8_t rx_cnt);
const int16_t *wuji_goodix_extract_thp_mutual(const uint8_t *frame_buf, size_t frame_len,
                                              uint8_t rows, uint8_t cols);
void     wuji_thp_tracker_init(struct wuji_thp_tracker *t, uint8_t rows, uint8_t cols);
void     wuji_thp_tracker_recal(struct wuji_thp_tracker *t, bool skip_warmup);
void     wuji_thp_tracker_set_thresholds(struct wuji_thp_tracker *t, int16_t press_peak, int16_t release_peak);
int      wuji_thp_tracker_process(struct wuji_thp_tracker *t, const int16_t *grid,
                                  int16_t thresh, struct wuji_touch_frame *out);

/* Button debouncer: returns true if emitted mask changed (including Vol+ & Vol- -> Home chord). */
void     wuji_btn_debouncer_init(struct wuji_btn_debouncer *d, uint8_t threshold);
bool     wuji_btn_debouncer_update(struct wuji_btn_debouncer *d, uint8_t raw_mask, uint8_t *out_mask);

/* Apple 21H461 IOHIDEventDriver report descriptor & report encoders. */
const uint8_t *wuji_hid_get_report_descriptor(size_t *len_out);
const uint8_t *wuji_hid_get_touch_report_descriptor(size_t *len_out);
const uint8_t *wuji_hid_get_button_report_descriptor(size_t *len_out);
void     wuji_hid_encode_touch_report_ex(const struct wuji_touch_frame *frame,
                                         const struct wuji_touch_frame *prev_frame,
                                         uint16_t scan_time,
                                         uint8_t out[WUJI_HID_TOUCH_RPT_LEN]);
void     wuji_hid_encode_touch_report(const struct wuji_touch_frame *frame,
                                      uint16_t scan_time,
                                      uint8_t out[WUJI_HID_TOUCH_RPT_LEN]);
void     wuji_hid_encode_button_report(uint8_t btn_mask,
                                       uint8_t out[WUJI_HID_BUTTON_RPT_LEN]);


/* --- Stock SM8850 cmd-db.ko (0x81C60000) & spmi-pmic-arb.ko (v8/v7) pure helpers --- */
#define WUJI_CMD_DB_MAGIC          0x0C0330DBU
#define WUJI_CMD_DB_SLV_ARC        3U
#define WUJI_CMD_DB_SLV_VRM        4U
#define WUJI_CMD_DB_SLV_BCM        5U
#define WUJI_CMD_DB_RSC_HDR_OFF    0x08U
#define WUJI_CMD_DB_RSC_HDR_STRIDE 0x10U
#define WUJI_CMD_DB_DATA_OFF       0x90U
#define WUJI_CMD_DB_ENTRY_STRIDE   0x18U
#define WUJI_CMD_DB_ENTRY_ADDR_OFF 0x10U

struct wuji_cmd_db_info {
	uint32_t version;
	uint32_t magic;
	uint32_t vrm_count;
	uint32_t found_addr;
	uint16_t found_slv_id;
	uint8_t  l_sample_count;
	char     l_samples[8][9];
};

/* Parse a cmd-db buffer (exact stock cmd-db.ko layout) for target resource name. */
bool     wuji_cmd_db_parse(const uint8_t *buf, size_t buf_len,
                           const char *res_name, struct wuji_cmd_db_info *info_out);

/* PMIC Arbiter v8 (ver >= 0x80000000) vs v7 PPID extraction & channel/observer slot offset math. */
static inline bool     wuji_spmi_arb_is_v8(uint32_t core_ver) { return (core_ver & 0x80000000U) != 0U; }
uint16_t wuji_spmi_arb_extract_ppid(uint32_t core_ver, uint32_t map_word);
int32_t  wuji_spmi_arb_select_apid(uint32_t core_ver,
                                   const uint32_t *map_words,
                                   const uint32_t *owner_words,
                                   uint32_t apid_count,
                                   uint8_t sid, uint8_t pid,
                                   uint8_t want_ee,
                                   uint8_t *owner_out);
bool     wuji_spmi_arb_slot_offset(uint32_t core_ver, uint32_t apid, uint8_t ee,
                                   bool is_obsrvr, uint8_t owner, uint32_t region_size,
                                   uint32_t *off_out);

/* SM8850 (Canoe) TLMM eGPIO mux ownership (pinctrl-canoe.ko + pinctrl-msm.ko msm_pinmux_set_mux):
 * When bit 11 (EGPIO_PRESENT) is 1 on a pin (GPIO 0..7, 28..29, 48..51, 163..216),
 * bit 12 (EGPIO_ENABLE) MUST be 1 to route the pin to APPS/HLOS TLMM (0 routes away to remote eGPIO). */
#define WUJI_TLMM_EGPIO_PRESENT    (1U << 11)
#define WUJI_TLMM_EGPIO_ENABLE     (1U << 12)
uint32_t wuji_tlmm_build_gpio_cfg(uint32_t old_cfg, bool output, uint32_t pull, uint32_t drv_str);
uint32_t wuji_tlmm_build_func_cfg(uint32_t old_cfg, uint32_t func, uint32_t pull, uint32_t drv_str);

/* SM8850 (gcc-canoe.ko) QUPv3 RCG2 Hardware DFS rate calculator & SPI clock plan selector.
 * Verified from gcc_parent_map_0: cfg=0 -> 19.2 MHz (bi_tcxo), cfg=1 -> 600 MHz (GPLL0), cfg=6 -> 300 MHz (GPLL0_OUT_EVEN). */
#define WUJI_GCC_DFS_SLOTS       8U
#define WUJI_SPI_CAND_MAX        16U

struct wuji_spi_clk_cand {
	uint8_t  clk_sel;
	uint8_t  div;
	uint32_t se_hz;
	uint32_t req_hz;
	uint32_t actual_hz;
};

uint32_t wuji_gcc_rcg2_dfs_calc_hz(uint32_t perf_cfg, uint32_t perf_m, uint32_t perf_n);
size_t   wuji_gcc_rcg2_build_spi_plan(const uint32_t dfs_hz[WUJI_GCC_DFS_SLOTS],
                                      uint32_t max_spi_hz,
                                      struct wuji_spi_clk_cand *out,
                                      size_t max_out);

#ifdef __cplusplus
}
#endif
#endif /* WUJI_GOODIX_PROTO_H */
