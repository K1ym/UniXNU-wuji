/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850 qcom,canoe v2) Haptics Hardware Layer.
 */
#include "wuji_haptics_hw.h"

#define WUJI_HAPT_CLK_POLL_ITERS   500U
#define WUJI_HAPT_CLK_POLL_US      10U
#define WUJI_HAPT_RST_LOW_US       2000U
#define WUJI_HAPT_RST_HIGH_US      5000U

static inline void
hw_delay(const struct wuji_haptics_hw *hw, uint32_t us)
{
	if (hw->ops.delay_us && us > 0U) {
		hw->ops.delay_us(hw->ops.delay_ctx, us);
	}
}

static inline uint32_t
reg_rd(const struct wuji_hapt_reg_io *io, uint32_t off)
{
	return io->rd32(io->ctx, off);
}

static inline void
reg_wr(const struct wuji_hapt_reg_io *io, uint32_t off, uint32_t val)
{
	io->wr32(io->ctx, off, val);
}

static uint32_t
se6_i2c_rd32(void *ctx, uint32_t off)
{
	const struct wuji_haptics_hw *hw = (const struct wuji_haptics_hw *)ctx;
	return reg_rd(&hw->ops.se6, off);
}

static void
se6_i2c_wr32(void *ctx, uint32_t off, uint32_t val)
{
	const struct wuji_haptics_hw *hw = (const struct wuji_haptics_hw *)ctx;
	reg_wr(&hw->ops.se6, off, val);
}

static void
se6_i2c_delay(void *ctx, uint32_t us)
{
	const struct wuji_haptics_hw *hw = (const struct wuji_haptics_hw *)ctx;
	hw_delay(hw, us);
}

uint32_t
wuji_haptics_tlmm_build_i2c_cfg(uint32_t before_ctl, uint32_t func)
{
	uint32_t cfg = (WUJI_HAPT_TLMM_PULL_UP & 3U) |
	               ((func & 0xFU) << 2) |
	               ((WUJI_HAPT_TLMM_DRV_2MA & 7U) << 6) |
	               WUJI_HAPT_TLMM_I2C_PULL_BIT;
	if ((before_ctl & WUJI_HAPT_TLMM_EGPIO_PRESENT) != 0U) {
		cfg |= WUJI_HAPT_TLMM_EGPIO_PRESENT | WUJI_HAPT_TLMM_EGPIO_ENABLE;
	}
	return cfg;
}

uint32_t
wuji_haptics_tlmm_build_rst_cfg(uint32_t before_ctl)
{
	/* GPIO 215 & 216 are verified eGPIO-capable pins on SM8850 (pinctrl-canoe.ko):
	 * MUST assert EGPIO_ENABLE (BIT 12 = 1) so HLOS owns output drive, and preserve
	 * EGPIO_PRESENT (BIT 11) whenever present. */
	uint32_t cfg = (WUJI_HAPT_TLMM_PULL_UP & 3U) |
	               ((WUJI_HAPT_TLMM_DRV_2MA & 7U) << 6) |
	               WUJI_HAPT_TLMM_OE_BIT |
	               WUJI_HAPT_TLMM_EGPIO_ENABLE;
	if ((before_ctl & WUJI_HAPT_TLMM_EGPIO_PRESENT) != 0U) {
		cfg |= WUJI_HAPT_TLMM_EGPIO_PRESENT;
	}
	return cfg;
}

static bool
wait_cbcr_on(const struct wuji_haptics_hw *hw, uint32_t off, bool allow_hwcg)
{
	for (uint32_t i = 0U; i < WUJI_HAPT_CLK_POLL_ITERS; ++i) {
		uint32_t v = reg_rd(&hw->ops.gcc, off);
		if ((v & WUJI_HAPT_GCC_CBCR_CLK_OFF) == 0U) {
			return true;
		}
		if (allow_hwcg && (v & WUJI_HAPT_GCC_CBCR_HW_CTL) != 0U) {
			return true;
		}
		hw_delay(hw, WUJI_HAPT_CLK_POLL_US);
	}
	return false;
}

void
wuji_haptics_hw_init_struct(struct wuji_haptics_hw *hw, const struct wuji_haptics_hw_ops *ops)
{
	if (!hw) {
		return;
	}
	*hw = (struct wuji_haptics_hw){ 0 };
	if (ops) {
		hw->ops = *ops;
	}
	hw->i2c.ops.ctx        = hw;
	hw->i2c.ops.rd32       = se6_i2c_rd32;
	hw->i2c.ops.wr32       = se6_i2c_wr32;
	hw->i2c.ops.delay_us   = se6_i2c_delay;
	hw->i2c.bus_khz        = 400U;
	hw->i2c.poll_only      = true;

	wuji_aw86937_setup(&hw->left, &hw->i2c, WUJI_AW86937_ADDR_LEFT,
	                   hw->ops.delay_us, hw->ops.delay_ctx);
	wuji_aw86937_setup(&hw->right, &hw->i2c, WUJI_AW86937_ADDR_RIGHT,
	                   hw->ops.delay_us, hw->ops.delay_ctx);
}

int
wuji_haptics_hw_enable_clocks(struct wuji_haptics_hw *hw)
{
	if (!hw || !hw->ops.gcc.rd32 || !hw->ops.gcc.wr32) {
		return WUJI_I2C_ERR_INVAL;
	}
	if (hw->clocks_enabled) {
		return 0;
	}

	/* 1. Configure SE6 RCG2 to 19.2 MHz BI_TCXO bypass (src=0, hid_div=0, mode=0) */
	hw->saved_rcg_cfg = reg_rd(&hw->ops.gcc, WUJI_HAPT_GCC_RCG_CFG);
	reg_wr(&hw->ops.gcc, WUJI_HAPT_GCC_RCG_CFG, 0U);
	uint32_t cmd = reg_rd(&hw->ops.gcc, WUJI_HAPT_GCC_RCG_CMD);
	reg_wr(&hw->ops.gcc, WUJI_HAPT_GCC_RCG_CMD, cmd | WUJI_HAPT_GCC_RCG_UPDATE);

	bool rcg_ok = false;
	for (uint32_t i = 0U; i < WUJI_HAPT_CLK_POLL_ITERS; ++i) {
		if ((reg_rd(&hw->ops.gcc, WUJI_HAPT_GCC_RCG_CMD) & WUJI_HAPT_GCC_RCG_UPDATE) == 0U) {
			rcg_ok = true;
			break;
		}
		hw_delay(hw, WUJI_HAPT_CLK_POLL_US);
	}
	if (!rcg_ok) {
		hw->last_err = WUJI_I2C_ERR_TIMEDOUT;
		return WUJI_I2C_ERR_TIMEDOUT;
	}

	/* 2. Atomically vote Wrap1 common (bits 18..21) + SE6 (bit 28) on shared GCC+0x52008 */
	uint32_t before_vote = 0U;
	int rc = wuji_gcc_52008_rmw(hw->ops.gcc_owner_word,
	                            WUJI_GCC_OWNER_HAPT,
	                            WUJI_GCC_VOTE_REG_52008,
	                            WUJI_GCC_52008_HAPTICS_ALL,
	                            0U,
	                            0U,
	                            hw->ops.gcc.rd32,
	                            hw->ops.gcc.wr32,
	                            hw->ops.gcc.ctx,
	                            &before_vote,
	                            NULL);
	if (rc != 0) {
		hw->last_err = rc;
		return rc;
	}
	hw->saved_gcc_52008 = before_vote;
	hw->clocks_enabled  = true;

	/* 3. Verify all 5 SM8850 QUP1 SE6 CBCR branches unhalt */
	if (!wait_cbcr_on(hw, WUJI_HAPT_GCC_CBCR_M_AXI, true) ||
	    !wait_cbcr_on(hw, WUJI_HAPT_GCC_CBCR_S_AHB, true) ||
	    !wait_cbcr_on(hw, WUJI_HAPT_GCC_CBCR_CORE, false) ||
	    !wait_cbcr_on(hw, WUJI_HAPT_GCC_CBCR_CORE_2X, false) ||
	    !wait_cbcr_on(hw, WUJI_HAPT_GCC_CBCR_SE6, false)) {
		wuji_haptics_hw_release_clocks(hw);
		hw->last_err = WUJI_I2C_ERR_TIMEDOUT;
		return WUJI_I2C_ERR_TIMEDOUT;
	}

	return 0;
}

void
wuji_haptics_hw_release_clocks(struct wuji_haptics_hw *hw)
{
	if (!hw || !hw->clocks_enabled || !hw->ops.gcc.rd32 || !hw->ops.gcc.wr32) {
		return;
	}

	/* Inspect sibling SE votes inside GCC+0x52008 (bits 22..27) and GCC+0x52010 (bit 16)
	 * under the shared CAS lock so we NEVER drop Wrap1 common clocks while a sibling runs! */
	if (wuji_gcc_52008_lock(hw->ops.gcc_owner_word, WUJI_GCC_OWNER_HAPT, 0U) == 0) {
		uint32_t live_52008 = reg_rd(&hw->ops.gcc, WUJI_GCC_VOTE_REG_52008);
		uint32_t live_52010 = reg_rd(&hw->ops.gcc, WUJI_GCC_VOTE_REG_52010);
		uint32_t clear_mask = wuji_gcc_52008_qup1_se6_release_mask(
			hw->saved_gcc_52008, live_52008, live_52010);
		if (clear_mask != 0U) {
			reg_wr(&hw->ops.gcc, WUJI_GCC_VOTE_REG_52008, live_52008 & ~clear_mask);
		}
		(void)wuji_gcc_52008_unlock(hw->ops.gcc_owner_word, WUJI_GCC_OWNER_HAPT);
	}

	hw->clocks_enabled = false;
}

static void
save_pin(const struct wuji_hapt_reg_io *pin, struct wuji_hapt_saved_pin *dst)
{
	if (!pin->rd32 || !dst) {
		return;
	}
	dst->ctl   = reg_rd(pin, WUJI_HAPT_TLMM_CTL_OFF);
	dst->io    = reg_rd(pin, WUJI_HAPT_TLMM_IO_OFF);
	dst->valid = true;
}

static void
restore_pin(const struct wuji_hapt_reg_io *pin, struct wuji_hapt_saved_pin *saved)
{
	if (!pin->wr32 || !saved || !saved->valid) {
		return;
	}
	/* Always write IO before CTL so output glitches cannot occur */
	reg_wr(pin, WUJI_HAPT_TLMM_IO_OFF, saved->io);
	reg_wr(pin, WUJI_HAPT_TLMM_CTL_OFF, saved->ctl);
	saved->valid = false;
}

static void
drive_rst_pin(const struct wuji_hapt_reg_io *pin, uint32_t before_ctl, bool high)
{
	uint32_t ctl = wuji_haptics_tlmm_build_rst_cfg(before_ctl);
	/* Mandatory order: write IO output level BEFORE enabling OE in CTL */
	reg_wr(pin, WUJI_HAPT_TLMM_IO_OFF, high ? WUJI_HAPT_TLMM_IO_OUT_BIT : 0U);
	reg_wr(pin, WUJI_HAPT_TLMM_CTL_OFF, ctl);
}

int
wuji_haptics_hw_configure_pins(struct wuji_haptics_hw *hw, bool reset_pulse)
{
	if (!hw ||
	    !hw->ops.tlmm_sda.rd32   || !hw->ops.tlmm_sda.wr32 ||
	    !hw->ops.tlmm_scl.rd32   || !hw->ops.tlmm_scl.wr32 ||
	    !hw->ops.tlmm_rst_l.rd32 || !hw->ops.tlmm_rst_l.wr32 ||
	    !hw->ops.tlmm_rst_r.rd32 || !hw->ops.tlmm_rst_r.wr32) {
		return WUJI_I2C_ERR_INVAL;
	}

	if (!hw->pins_configured) {
		save_pin(&hw->ops.tlmm_sda, &hw->saved_sda);
		save_pin(&hw->ops.tlmm_scl, &hw->saved_scl);
		save_pin(&hw->ops.tlmm_rst_l, &hw->saved_rst_l);
		save_pin(&hw->ops.tlmm_rst_r, &hw->saved_rst_r);
	}

	/* Configure I2C6 SDA (GPIO 56) and SCL (GPIO 57) with mux=1 and I2C_PULL (BIT 13) */
	reg_wr(&hw->ops.tlmm_sda, WUJI_HAPT_TLMM_CTL_OFF,
	       wuji_haptics_tlmm_build_i2c_cfg(hw->saved_sda.ctl, 1U));
	reg_wr(&hw->ops.tlmm_scl, WUJI_HAPT_TLMM_CTL_OFF,
	       wuji_haptics_tlmm_build_i2c_cfg(hw->saved_scl.ctl, 1U));

	/* Configure Reset Left (GPIO 216) and Reset Right (GPIO 215) with EGPIO_ENABLE (BIT 12) */
	if (reset_pulse) {
		drive_rst_pin(&hw->ops.tlmm_rst_l, hw->saved_rst_l.ctl, false);
		drive_rst_pin(&hw->ops.tlmm_rst_r, hw->saved_rst_r.ctl, false);
		hw_delay(hw, WUJI_HAPT_RST_LOW_US);
	}
	drive_rst_pin(&hw->ops.tlmm_rst_l, hw->saved_rst_l.ctl, true);
	drive_rst_pin(&hw->ops.tlmm_rst_r, hw->saved_rst_r.ctl, true);
	hw_delay(hw, WUJI_HAPT_RST_HIGH_US);

	hw->pins_configured = true;
	return 0;
}

void
wuji_haptics_hw_restore_pins(struct wuji_haptics_hw *hw)
{
	if (!hw || !hw->pins_configured) {
		return;
	}
	restore_pin(&hw->ops.tlmm_rst_l, &hw->saved_rst_l);
	restore_pin(&hw->ops.tlmm_rst_r, &hw->saved_rst_r);
	restore_pin(&hw->ops.tlmm_sda, &hw->saved_sda);
	restore_pin(&hw->ops.tlmm_scl, &hw->saved_scl);
	hw->pins_configured = false;
}

int
wuji_haptics_hw_bringup(struct wuji_haptics_hw *hw, bool read_only)
{
	if (!hw) {
		return WUJI_I2C_ERR_INVAL;
	}
	hw->read_only  = read_only;
	hw->ready_mask = 0U;

	int rc = wuji_haptics_hw_enable_clocks(hw);
	if (rc != 0) {
		return rc;
	}
	rc = wuji_haptics_hw_configure_pins(hw, !read_only);
	if (rc != 0) {
		wuji_haptics_hw_release_clocks(hw);
		return rc;
	}
	rc = wuji_geni_i2c_init(&hw->i2c);
	if (rc != 0) {
		wuji_haptics_hw_restore_pins(hw);
		wuji_haptics_hw_release_clocks(hw);
		hw->last_err = rc;
		return rc;
	}

	int rc_l = read_only ? wuji_aw86937_probe(&hw->left) : wuji_aw86937_init(&hw->left);
	if (rc_l == 0) {
		if (!read_only) {
			(void)wuji_aw86937_load_ram(&hw->left);
		}
		hw->ready_mask |= WUJI_HAPT_CH_LEFT;
	}

	int rc_r = read_only ? wuji_aw86937_probe(&hw->right) : wuji_aw86937_init(&hw->right);
	if (rc_r == 0) {
		if (!read_only) {
			(void)wuji_aw86937_load_ram(&hw->right);
		}
		hw->ready_mask |= WUJI_HAPT_CH_RIGHT;
	}

	if (hw->ready_mask == 0U) {
		wuji_haptics_hw_teardown(hw);
		hw->last_err = (rc_l != 0) ? rc_l : WUJI_AW_ERR_NODEV;
		return hw->last_err;
	}
	hw->last_err = 0;
	return 0;
}

void
wuji_haptics_hw_teardown(struct wuji_haptics_hw *hw)
{
	if (!hw) {
		return;
	}
	if (!hw->read_only) {
		(void)wuji_haptics_hw_stop_all(hw);
	}
	hw->ready_mask = 0U;
	wuji_haptics_hw_restore_pins(hw);
	wuji_haptics_hw_release_clocks(hw);
}

int
wuji_haptics_hw_stop_all(struct wuji_haptics_hw *hw)
{
	if (!hw) {
		return WUJI_I2C_ERR_INVAL;
	}
	int rc = 0;
	if (hw->left.initialized) {
		int r = wuji_aw86937_stop(&hw->left);
		if (r != 0) {
			rc = r;
		}
	}
	if (hw->right.initialized) {
		int r = wuji_aw86937_stop(&hw->right);
		if (r != 0 && rc == 0) {
			rc = r;
		}
	}
	return rc;
}

int
wuji_haptics_hw_play_cont(struct wuji_haptics_hw *hw, uint8_t ch_mask,
                          uint8_t l_drv1, uint8_t r_drv1, uint32_t duration_ms)
{
	if (!hw || hw->read_only) {
		return WUJI_GCC_ERR_PERM;
	}
	uint8_t active = (uint8_t)(ch_mask & hw->ready_mask);
	if (active == 0U || duration_ms == 0U) {
		return WUJI_I2C_ERR_INVAL;
	}

	bool use_l = ((active & WUJI_HAPT_CH_LEFT) != 0U) && hw->left.initialized && (l_drv1 > 0U);
	bool use_r = ((active & WUJI_HAPT_CH_RIGHT) != 0U) && hw->right.initialized && (r_drv1 > 0U);
	if (!use_l && !use_r) {
		return WUJI_I2C_ERR_INVAL;
	}

	/* Phase alignment: arm BOTH actuators before issuing back-to-back GO commands */
	int rc = 0;
	if (use_l) {
		uint8_t drv2 = (uint8_t)(l_drv1 >> 2);
		rc = wuji_aw86937_cont_arm(&hw->left, l_drv1, drv2 ? drv2 : 1U,
		                           WUJI_AW_CONTCFG8_DRV1_TIME, WUJI_AW_CONTCFG9_DRV2_TIME_MAX);
		if (rc != 0) {
			return rc;
		}
	}
	if (use_r) {
		uint8_t drv2 = (uint8_t)(r_drv1 >> 2);
		rc = wuji_aw86937_cont_arm(&hw->right, r_drv1, drv2 ? drv2 : 1U,
		                           WUJI_AW_CONTCFG8_DRV1_TIME, WUJI_AW_CONTCFG9_DRV2_TIME_MAX);
		if (rc != 0) {
			return rc;
		}
	}

	if (use_l) {
		rc = wuji_aw86937_go(&hw->left);
	}
	if (use_r) {
		int rc_r = wuji_aw86937_go(&hw->right);
		if (rc == 0) {
			rc = rc_r;
		}
	}

	if (rc == 0) {
		hw_delay(hw, duration_ms * 1000U);
	}

	/* Mandatory 2-step STOP + fault check after every pulse */
	int stop_rc = 0;
	if (use_l) {
		int sr = wuji_aw86937_stop(&hw->left);
		if (sr != 0) {
			stop_rc = sr;
		}
	}
	if (use_r) {
		int sr = wuji_aw86937_stop(&hw->right);
		if (sr != 0 && stop_rc == 0) {
			stop_rc = sr;
		}
	}
	return (rc != 0) ? rc : stop_rc;
}

int
wuji_haptics_hw_play_ram(struct wuji_haptics_hw *hw, uint8_t ch_mask,
                         uint8_t l_gain, uint8_t r_gain, uint8_t loops, uint32_t wait_ms)
{
	if (!hw || hw->read_only) {
		return WUJI_GCC_ERR_PERM;
	}
	uint8_t active = (uint8_t)(ch_mask & hw->ready_mask);
	bool use_l = ((active & WUJI_HAPT_CH_LEFT) != 0U) && hw->left.ram_loaded && (l_gain > 0U);
	bool use_r = ((active & WUJI_HAPT_CH_RIGHT) != 0U) && hw->right.ram_loaded && (r_gain > 0U);
	if (!use_l && !use_r) {
		return WUJI_I2C_ERR_INVAL;
	}

	int rc = 0;
	if (use_l) {
		rc = wuji_aw86937_ram_arm(&hw->left, l_gain, loops);
		if (rc != 0) {
			return rc;
		}
	}
	if (use_r) {
		rc = wuji_aw86937_ram_arm(&hw->right, r_gain, loops);
		if (rc != 0) {
			return rc;
		}
	}

	if (use_l) {
		rc = wuji_aw86937_go(&hw->left);
	}
	if (use_r) {
		int rc_r = wuji_aw86937_go(&hw->right);
		if (rc == 0) {
			rc = rc_r;
		}
	}

	if (rc == 0 && wait_ms > 0U) {
		hw_delay(hw, wait_ms * 1000U);
	}

	int stop_rc = 0;
	if (use_l) {
		int sr = wuji_aw86937_stop(&hw->left);
		if (sr != 0) {
			stop_rc = sr;
		}
	}
	if (use_r) {
		int sr = wuji_aw86937_stop(&hw->right);
		if (sr != 0 && stop_rc == 0) {
			stop_rc = sr;
		}
	}
	return (rc != 0) ? rc : stop_rc;
}
