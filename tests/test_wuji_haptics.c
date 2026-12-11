/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Host ASan+UBSan unit tests for Lenovo Legion Y700 Wuji Track C1a:
 *   - wuji_gcc_arbiter.{h,c}: shared GCC+0x52008 CAS arbiter & domain/sibling safety
 *   - wuji_geni_i2c.{h,c}:    GENI SE6 I2C FIFO packing, 400 kHz timing, repeated-START, errors, cancel/abort
 *   - wuji_aw86937.{h,c}:     8.5 V boost hard cap, analog trims, 2-step STOP, 146 B SRAM verify, faults
 *   - wuji_haptics_hw.{h,c}:  SM8850 QUP1 SE6 clocks, TLMM GPIO 56/57/215/216 EGPIO bit-12 & IO-before-OE, dual play
 *   - wuji_haptics_patterns.{h,c}: 13 patterns, sys:<id>, custom clamping, balance, thermal sliding-window budget
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "wuji_aw86937.h"
#include "wuji_gcc_arbiter.h"
#include "wuji_geni_i2c.h"
#include "wuji_haptics_hw.h"
#include "wuji_haptics_patterns.h"

struct mock_aw_chip {
	bool     present;
	uint8_t  addr;
	uint8_t  regs[128];
	uint8_t  sram[8192];
	uint16_t sram_ptr;
	bool     corrupt_sram_read;
	uint16_t corrupt_sram_off;
	bool     stick_glbrd5;
	uint32_t go_order_seq;
	uint32_t stop_seq_ok;
	bool     saw_stop_mode_before_go;
	uint32_t srst_count;
	uint32_t go_count;
};

struct mock_pin_log {
	uint32_t ctl;
	uint32_t io;
	bool     io_written_before_oe;
	bool     saw_oe_enable;
	uint32_t io_writes;
	uint32_t ctl_writes;
};

struct mock_platform {
	uint32_t gcc_52008;
	uint32_t gcc_52010;
	uint32_t gcc_rcg_cmd;
	uint32_t gcc_rcg_cfg;
	uint32_t gcc_cbcr_m_axi;
	uint32_t gcc_cbcr_s_ahb;
	uint32_t gcc_cbcr_core;
	uint32_t gcc_cbcr_core_2x;
	uint32_t gcc_cbcr_se6;
	volatile uint32_t gcc_owner;

	struct mock_pin_log pin_sda;
	struct mock_pin_log pin_scl;
	struct mock_pin_log pin_rst_l;
	struct mock_pin_log pin_rst_r;

	uint32_t se_regs[0x1000 / 4];
	uint8_t  tx_buf[512];
	size_t   tx_expected;
	size_t   tx_got;
	uint8_t  rx_buf[512];
	size_t   rx_len;
	size_t   rx_pos;
	bool     stretched;
	uint8_t  stretch_addr;
	uint8_t  stretch_reg;

	uint32_t inject_irq_err;
	bool     inject_timeout;
	bool     saw_cancel;
	bool     saw_abort;
	uint32_t delay_total_us;

	struct mock_aw_chip left;
	struct mock_aw_chip right;
	uint32_t global_go_seq;
	uint8_t  go_log[16];
	uint32_t go_log_len;
};

static void
mock_aw_reset_defaults(struct mock_aw_chip *c, uint8_t addr)
{
	memset(c->regs, 0, sizeof(c->regs));
	c->present                   = true;
	c->addr                      = addr;
	c->regs[WUJI_AW_REG_CHIPIDH] = 0x93U;
	c->regs[WUJI_AW_REG_CHIPIDL] = 0x70U;
	c->regs[WUJI_AW_REG_REVID]   = 0x02U;
	c->regs[WUJI_AW_REG_PLAYCFG1] = 0x0FU;
	c->regs[WUJI_AW_REG_GLBRD5]  = 0x00U;
	c->sram_ptr                  = 0U;
}

static struct mock_aw_chip *
mock_find_chip(struct mock_platform *p, uint8_t addr)
{
	if (p->left.present && p->left.addr == addr) return &p->left;
	if (p->right.present && p->right.addr == addr) return &p->right;
	return NULL;
}

static void
mock_aw_write_reg(struct mock_platform *p, struct mock_aw_chip *c, uint8_t reg, uint8_t val)
{
	if (reg == WUJI_AW_REG_SRST && val == WUJI_AW_SRST_VALUE) {
		c->srst_count++;
		bool keep_corrupt = c->corrupt_sram_read;
		uint16_t keep_off = c->corrupt_sram_off;
		uint8_t addr = c->addr;
		mock_aw_reset_defaults(c, addr);
		c->corrupt_sram_read = keep_corrupt;
		c->corrupt_sram_off  = keep_off;
		return;
	}
	if (reg == WUJI_AW_REG_RAMADDRH) {
		c->regs[reg] = val;
		c->sram_ptr = (uint16_t)((((uint16_t)(val & 0x1FU)) << 8) | (c->sram_ptr & 0xFFU));
		return;
	}
	if (reg == WUJI_AW_REG_RAMADDRL) {
		c->regs[reg] = val;
		c->sram_ptr = (uint16_t)((c->sram_ptr & 0xFF00U) | val);
		return;
	}
	if (reg == WUJI_AW_REG_RAMDATA) {
		if ((c->regs[WUJI_AW_REG_SYSCTRL3] & WUJI_AW_SYSCTRL3_EN_RAMINIT) != 0U &&
		    c->sram_ptr < sizeof(c->sram)) {
			c->sram[c->sram_ptr++] = val;
		}
		return;
	}
	if (reg == WUJI_AW_REG_PLAYCFG4 && (val & WUJI_AW_PLAYCFG4_GO) != 0U) {
		uint8_t mode = (uint8_t)(c->regs[WUJI_AW_REG_PLAYCFG3] & WUJI_AW_PLAYCFG3_MODE_MASK);
		if (mode == WUJI_AW_PLAYCFG3_MODE_STOP) {
			c->saw_stop_mode_before_go = true;
			c->stop_seq_ok++;
			if (!c->stick_glbrd5) {
				c->regs[WUJI_AW_REG_GLBRD5] = WUJI_AW_GLBRD5_STANDBY;
			}
		} else {
			c->regs[WUJI_AW_REG_GLBRD5] = (mode == WUJI_AW_PLAYCFG3_MODE_CONT) ? 0x06U : 0x07U;
			c->go_count++;
			c->go_order_seq = ++p->global_go_seq;
			if (p->go_log_len < sizeof(p->go_log)) {
				p->go_log[p->go_log_len++] = c->addr;
			}
		}
		c->regs[reg] = val;
		return;
	}
	if (reg == WUJI_AW_REG_SYSCTRL3 && (val & WUJI_AW_SYSCTRL3_STANDBY) != 0U) {
		c->regs[WUJI_AW_REG_GLBRD5] = WUJI_AW_GLBRD5_STANDBY;
	}
	if (reg < sizeof(c->regs)) {
		c->regs[reg] = val;
	}
}

static uint8_t
mock_aw_read_reg(struct mock_aw_chip *c, uint8_t reg)
{
	if (reg == WUJI_AW_REG_RAMDATA) {
		if ((c->regs[WUJI_AW_REG_SYSCTRL3] & WUJI_AW_SYSCTRL3_EN_RAMINIT) != 0U &&
		    c->sram_ptr < sizeof(c->sram)) {
			uint16_t idx = c->sram_ptr++;
			uint8_t b = c->sram[idx];
			if (c->corrupt_sram_read && idx == c->corrupt_sram_off) {
				b ^= 0x5AU;
			}
			return b;
		}
		return 0xFFU;
	}
	if (reg == WUJI_AW_REG_SYSINT) {
		uint8_t v = c->regs[reg];
		c->regs[reg] = 0U;
		return v;
	}
	return (reg < sizeof(c->regs)) ? c->regs[reg] : 0U;
}

static uint32_t
mock_gcc_rd32(void *ctx, uint32_t off)
{
	struct mock_platform *p = (struct mock_platform *)ctx;
	switch (off) {
	case WUJI_GCC_VOTE_REG_52008:     return p->gcc_52008;
	case WUJI_GCC_VOTE_REG_52010:     return p->gcc_52010;
	case WUJI_HAPT_GCC_RCG_CMD:       return p->gcc_rcg_cmd;
	case WUJI_HAPT_GCC_RCG_CFG:       return p->gcc_rcg_cfg;
	case WUJI_HAPT_GCC_CBCR_M_AXI:    return p->gcc_cbcr_m_axi;
	case WUJI_HAPT_GCC_CBCR_S_AHB:    return p->gcc_cbcr_s_ahb;
	case WUJI_HAPT_GCC_CBCR_CORE:     return p->gcc_cbcr_core;
	case WUJI_HAPT_GCC_CBCR_CORE_2X:  return p->gcc_cbcr_core_2x;
	case WUJI_HAPT_GCC_CBCR_SE6:      return p->gcc_cbcr_se6;
	default:                          return 0U;
	}
}

static void
mock_gcc_wr32(void *ctx, uint32_t off, uint32_t val)
{
	struct mock_platform *p = (struct mock_platform *)ctx;
	switch (off) {
	case WUJI_GCC_VOTE_REG_52008:
		p->gcc_52008 = val;
		if (val & WUJI_GCC_52008_QUP1_M_AXI_BIT)   p->gcc_cbcr_m_axi   &= ~WUJI_HAPT_GCC_CBCR_CLK_OFF;
		if (val & WUJI_GCC_52008_QUP1_S_AHB_BIT)   p->gcc_cbcr_s_ahb   &= ~WUJI_HAPT_GCC_CBCR_CLK_OFF;
		if (val & WUJI_GCC_52008_QUP1_CORE_BIT)    p->gcc_cbcr_core    &= ~WUJI_HAPT_GCC_CBCR_CLK_OFF;
		if (val & WUJI_GCC_52008_QUP1_CORE_2X_BIT) p->gcc_cbcr_core_2x &= ~WUJI_HAPT_GCC_CBCR_CLK_OFF;
		if (val & WUJI_GCC_52008_QUP1_SE6_BIT)     p->gcc_cbcr_se6     &= ~WUJI_HAPT_GCC_CBCR_CLK_OFF;
		break;
	case WUJI_HAPT_GCC_RCG_CFG:
		p->gcc_rcg_cfg = val;
		break;
	case WUJI_HAPT_GCC_RCG_CMD:
		p->gcc_rcg_cmd = val & ~WUJI_HAPT_GCC_RCG_UPDATE;
		break;
	default:
		break;
	}
}

static uint32_t
mock_pin_rd32(void *ctx, uint32_t off)
{
	struct mock_pin_log *pin = (struct mock_pin_log *)ctx;
	return (off == WUJI_HAPT_TLMM_IO_OFF) ? pin->io : pin->ctl;
}

static void
mock_pin_wr32(void *ctx, uint32_t off, uint32_t val)
{
	struct mock_pin_log *pin = (struct mock_pin_log *)ctx;
	if (off == WUJI_HAPT_TLMM_IO_OFF) {
		pin->io = val;
		pin->io_writes++;
		if (!pin->saw_oe_enable) {
			pin->io_written_before_oe = true;
		}
	} else {
		pin->ctl = val;
		pin->ctl_writes++;
		if ((val & WUJI_HAPT_TLMM_OE_BIT) != 0U) {
			pin->saw_oe_enable = true;
		}
	}
}

static void
mock_se_complete_tx(struct mock_platform *p)
{
	uint32_t cmd0  = p->se_regs[WUJI_GENI_M_CMD0 / 4];
	uint8_t  addr  = (uint8_t)((cmd0 >> WUJI_GENI_I2C_SLV_ADDR_SHIFT) & 0x7FU);
	bool stretch   = (cmd0 & WUJI_GENI_I2C_STOP_STRETCH) != 0U;
	struct mock_aw_chip *c = mock_find_chip(p, addr);

	if (p->inject_irq_err != 0U) {
		p->se_regs[WUJI_GENI_M_IRQ_STATUS / 4] |= p->inject_irq_err;
		return;
	}
	if (!c) {
		p->se_regs[WUJI_GENI_M_IRQ_STATUS / 4] |= WUJI_GENI_M_GP_IRQ_0_NACK;
		return;
	}
	if (stretch && p->tx_got == 1U) {
		p->stretched    = true;
		p->stretch_addr = addr;
		p->stretch_reg  = p->tx_buf[0];
	} else if (p->tx_got >= 2U) {
		uint8_t reg = p->tx_buf[0];
		for (size_t i = 1U; i < p->tx_got; ++i) {
			uint8_t target = (reg == WUJI_AW_REG_RAMDATA) ? reg : (uint8_t)(reg + (i - 1U));
			mock_aw_write_reg(p, c, target, p->tx_buf[i]);
		}
		p->stretched = false;
	}
	if (!p->inject_timeout) {
		p->se_regs[WUJI_GENI_STATUS / 4] &= ~WUJI_GENI_STATUS_M_ACTIVE;
		p->se_regs[WUJI_GENI_M_IRQ_STATUS / 4] |= WUJI_GENI_M_CMD_DONE;
	}
}

static uint32_t
mock_se_rd32(void *ctx, uint32_t off)
{
	struct mock_platform *p = (struct mock_platform *)ctx;
	if (off == WUJI_GENI_TX_FIFO_STATUS) {
		return 0U;
	}
	if (off == WUJI_GENI_RX_FIFO_STATUS) {
		if (p->rx_pos >= p->rx_len) return 0U;
		size_t rem = p->rx_len - p->rx_pos;
		uint32_t words = (uint32_t)((rem + 3U) / 4U);
		uint32_t last_valid = (uint32_t)(rem % 4U);
		uint32_t st = words;
		if (words == 1U) {
			st |= WUJI_GENI_RX_LAST | ((last_valid & 7U) << WUJI_GENI_RX_LAST_VALID_SHIFT);
		}
		return st;
	}
	if (off == WUJI_GENI_RX_FIFOn) {
		uint32_t word = 0U;
		for (size_t b = 0U; b < 4U && p->rx_pos < p->rx_len; ++b) {
			word |= (uint32_t)p->rx_buf[p->rx_pos++] << (b * 8U);
		}
		return word;
	}
	return p->se_regs[off / 4];
}

static void
mock_se_wr32(void *ctx, uint32_t off, uint32_t val)
{
	struct mock_platform *p = (struct mock_platform *)ctx;
	if (off == WUJI_GENI_M_IRQ_CLEAR) {
		p->se_regs[WUJI_GENI_M_IRQ_STATUS / 4] &= ~val;
		return;
	}
	if (off == WUJI_GENI_M_CMD_CTRL_REG) {
		if (val & WUJI_GENI_M_CMD_CANCEL) {
			p->saw_cancel = true;
			p->se_regs[WUJI_GENI_M_IRQ_STATUS / 4] |= WUJI_GENI_M_CMD_CANCEL_DONE;
			if (!p->inject_timeout) {
				p->se_regs[WUJI_GENI_STATUS / 4] &= ~WUJI_GENI_STATUS_M_ACTIVE;
			}
		}
		if (val & WUJI_GENI_M_CMD_ABORT) {
			p->saw_abort = true;
			p->se_regs[WUJI_GENI_M_IRQ_STATUS / 4] |= WUJI_GENI_M_CMD_ABORT_DONE;
			p->se_regs[WUJI_GENI_STATUS / 4] &= ~WUJI_GENI_STATUS_M_ACTIVE;
		}
		return;
	}
	p->se_regs[off / 4] = val;

	if (off == WUJI_GENI_M_CMD0) {
		uint32_t op   = (val >> WUJI_GENI_M_OPCODE_SHIFT) & 0x1FU;
		uint8_t  addr = (uint8_t)((val >> WUJI_GENI_I2C_SLV_ADDR_SHIFT) & 0x7FU);
		p->se_regs[WUJI_GENI_STATUS / 4] |= WUJI_GENI_STATUS_M_ACTIVE;

		if (op == WUJI_GENI_I2C_OP_WRITE) {
			p->tx_expected = p->se_regs[WUJI_GENI_I2C_TX_TRANS_LEN / 4];
			p->tx_got      = 0U;
		} else if (op == WUJI_GENI_I2C_OP_READ) {
			p->rx_len = p->se_regs[WUJI_GENI_I2C_RX_TRANS_LEN / 4];
			p->rx_pos = 0U;
			struct mock_aw_chip *c = mock_find_chip(p, addr);
			if (p->inject_irq_err != 0U) {
				p->se_regs[WUJI_GENI_M_IRQ_STATUS / 4] |= p->inject_irq_err;
			} else if (!c) {
				p->se_regs[WUJI_GENI_M_IRQ_STATUS / 4] |= WUJI_GENI_M_GP_IRQ_0_NACK;
			} else if (!p->inject_timeout) {
				uint8_t reg = (p->stretched && p->stretch_addr == addr) ? p->stretch_reg : 0U;
				for (size_t i = 0U; i < p->rx_len; ++i) {
					uint8_t src = (reg == WUJI_AW_REG_RAMDATA) ? reg : (uint8_t)(reg + i);
					p->rx_buf[i] = mock_aw_read_reg(c, src);
				}
				p->stretched = false;
				p->se_regs[WUJI_GENI_STATUS / 4] &= ~WUJI_GENI_STATUS_M_ACTIVE;
				p->se_regs[WUJI_GENI_M_IRQ_STATUS / 4] |= WUJI_GENI_M_CMD_DONE;
			}
		} else if (op == WUJI_GENI_I2C_OP_ADDR_ONLY) {
			struct mock_aw_chip *c = mock_find_chip(p, addr);
			if (p->inject_irq_err != 0U) {
				p->se_regs[WUJI_GENI_M_IRQ_STATUS / 4] |= p->inject_irq_err;
			} else if (!c) {
				p->se_regs[WUJI_GENI_M_IRQ_STATUS / 4] |= WUJI_GENI_M_GP_IRQ_0_NACK;
			} else if (!p->inject_timeout) {
				p->se_regs[WUJI_GENI_STATUS / 4] &= ~WUJI_GENI_STATUS_M_ACTIVE;
				p->se_regs[WUJI_GENI_M_IRQ_STATUS / 4] |= WUJI_GENI_M_CMD_DONE;
			}
		}
		return;
	}

	if (off == WUJI_GENI_TX_FIFOn) {
		for (size_t b = 0U; b < 4U && p->tx_got < p->tx_expected; ++b) {
			p->tx_buf[p->tx_got++] = (uint8_t)((val >> (b * 8U)) & 0xFFU);
		}
		if (p->tx_got == p->tx_expected) {
			mock_se_complete_tx(p);
		}
	}
}

static void
mock_delay_us(void *ctx, uint32_t us)
{
	struct mock_platform *p = (struct mock_platform *)ctx;
	p->delay_total_us += us;
}

static void
mock_platform_init(struct mock_platform *p)
{
	memset(p, 0, sizeof(*p));
	p->gcc_52008        = WUJI_GCC_52008_PCIE0_BITS | (1U << 26);
	p->gcc_52010        = 0U;
	p->gcc_cbcr_m_axi   = WUJI_HAPT_GCC_CBCR_CLK_OFF | WUJI_HAPT_GCC_CBCR_HW_CTL;
	p->gcc_cbcr_s_ahb   = WUJI_HAPT_GCC_CBCR_CLK_OFF | WUJI_HAPT_GCC_CBCR_HW_CTL;
	p->gcc_cbcr_core    = WUJI_HAPT_GCC_CBCR_CLK_OFF;
	p->gcc_cbcr_core_2x = WUJI_HAPT_GCC_CBCR_CLK_OFF;
	p->gcc_cbcr_se6     = WUJI_HAPT_GCC_CBCR_CLK_OFF;
	p->pin_rst_l.ctl    = WUJI_HAPT_TLMM_EGPIO_PRESENT;
	p->pin_rst_r.ctl    = WUJI_HAPT_TLMM_EGPIO_PRESENT;
	p->se_regs[WUJI_GENI_FW_REVISION_RO / 4] = (WUJI_GENI_PROTO_I2C << WUJI_GENI_FW_PROTO_SHIFT) | 0x20001U;
	p->se_regs[WUJI_GENI_SE_HW_PARAM_0 / 4]  = (32U << 24) | (16U << 16);
	mock_aw_reset_defaults(&p->left, WUJI_AW86937_ADDR_LEFT);
	mock_aw_reset_defaults(&p->right, WUJI_AW86937_ADDR_RIGHT);
}

static struct wuji_haptics_hw_ops
mock_make_hw_ops(struct mock_platform *p)
{
	struct wuji_haptics_hw_ops ops = { 0 };
	ops.gcc            = (struct wuji_hapt_reg_io){ p, mock_gcc_rd32, mock_gcc_wr32 };
	ops.se6            = (struct wuji_hapt_reg_io){ p, mock_se_rd32,  mock_se_wr32  };
	ops.tlmm_sda       = (struct wuji_hapt_reg_io){ &p->pin_sda,   mock_pin_rd32, mock_pin_wr32 };
	ops.tlmm_scl       = (struct wuji_hapt_reg_io){ &p->pin_scl,   mock_pin_rd32, mock_pin_wr32 };
	ops.tlmm_rst_l     = (struct wuji_hapt_reg_io){ &p->pin_rst_l, mock_pin_rd32, mock_pin_wr32 };
	ops.tlmm_rst_r     = (struct wuji_hapt_reg_io){ &p->pin_rst_r, mock_pin_rd32, mock_pin_wr32 };
	ops.delay_us       = mock_delay_us;
	ops.delay_ctx      = p;
	ops.gcc_owner_word = &p->gcc_owner;
	return ops;
}

static void
test_gcc_arbiter(void)
{
	volatile uint32_t owner = WUJI_GCC_OWNER_NONE;
	assert(wuji_gcc_52008_lock(&owner, WUJI_GCC_OWNER_NONE, 10U) == WUJI_GCC_ERR_INVAL);
	assert(wuji_gcc_52008_unlock(&owner, WUJI_GCC_OWNER_NONE) == WUJI_GCC_ERR_INVAL);
	assert(wuji_gcc_52008_lock(&owner, WUJI_GCC_OWNER_HAPT, 100U) == 0);
	assert(owner == WUJI_GCC_OWNER_HAPT);
	assert(wuji_gcc_52008_lock(&owner, WUJI_GCC_OWNER_WIFI, 16U) == WUJI_GCC_ERR_TIMEDOUT);
	assert(wuji_gcc_52008_unlock(&owner, WUJI_GCC_OWNER_WIFI) == WUJI_GCC_ERR_PERM);
	assert(wuji_gcc_52008_unlock(&owner, WUJI_GCC_OWNER_HAPT) == 0);
	assert(owner == WUJI_GCC_OWNER_NONE);

	struct mock_platform p;
	mock_platform_init(&p);
	uint32_t orig = p.gcc_52008;

	assert(wuji_gcc_52008_rmw(&p.gcc_owner, WUJI_GCC_OWNER_HAPT, WUJI_GCC_VOTE_REG_52008,
	                          WUJI_GCC_52008_PCIE0_BITS, 0U, 100U,
	                          mock_gcc_rd32, mock_gcc_wr32, &p, NULL, NULL) == WUJI_GCC_ERR_INVAL);
	assert(wuji_gcc_52008_rmw(&p.gcc_owner, WUJI_GCC_OWNER_HAPT, WUJI_GCC_VOTE_REG_52008,
	                          0U, (1U << 26), 100U,
	                          mock_gcc_rd32, mock_gcc_wr32, &p, NULL, NULL) == WUJI_GCC_ERR_INVAL);
	assert(wuji_gcc_52008_rmw(&p.gcc_owner, WUJI_GCC_OWNER_WIFI, WUJI_GCC_VOTE_REG_52008,
	                          WUJI_GCC_52008_QUP1_SE6_BIT, 0U, 100U,
	                          mock_gcc_rd32, mock_gcc_wr32, &p, NULL, NULL) == WUJI_GCC_ERR_INVAL);
	assert(p.gcc_52008 == orig);

	uint32_t before = 0U, after = 0U;
	assert(wuji_gcc_52008_rmw(&p.gcc_owner, WUJI_GCC_OWNER_HAPT, WUJI_GCC_VOTE_REG_52008,
	                          WUJI_GCC_52008_HAPTICS_ALL, 0U, 100U,
	                          mock_gcc_rd32, mock_gcc_wr32, &p, &before, &after) == 0);
	assert(before == orig && after == (orig | WUJI_GCC_52008_HAPTICS_ALL));

	volatile uint32_t fake_mmio = after;
	assert(wuji_gcc_52008_mmio_rmw(&fake_mmio, WUJI_GCC_OWNER_WIFI,
	                               WUJI_GCC_52008_PCIE0_PIPE_BIT, 0U, &before, &after) == 0);
	assert(after == (orig | WUJI_GCC_52008_HAPTICS_ALL | WUJI_GCC_52008_PCIE0_PIPE_BIT));
	assert(wuji_gcc_52008_mmio_rmw(&fake_mmio, WUJI_GCC_OWNER_WIFI,
	                               0U, WUJI_GCC_52008_PCIE0_ALL, NULL, &after) == 0);
	assert((after & WUJI_GCC_52008_HAPTICS_ALL) == WUJI_GCC_52008_HAPTICS_ALL);
	assert((after & (1U << 26)) != 0U && (after & WUJI_GCC_52008_PCIE0_ALL) == 0U);

	assert(wuji_gcc_52008_qup1_se6_release_mask(0U, WUJI_GCC_52008_HAPTICS_ALL | (1U << 26), 0U) ==
	       WUJI_GCC_52008_QUP1_SE6_BIT);
	assert(wuji_gcc_52008_qup1_se6_release_mask(0U, WUJI_GCC_52008_HAPTICS_ALL, WUJI_GCC_52010_QUP1_SE7_BIT) ==
	       WUJI_GCC_52008_QUP1_SE6_BIT);
	assert(wuji_gcc_52008_qup1_se6_release_mask(WUJI_GCC_52008_QUP1_M_AXI_BIT, WUJI_GCC_52008_HAPTICS_ALL, 0U) ==
	       (WUJI_GCC_52008_HAPTICS_ALL & ~WUJI_GCC_52008_QUP1_M_AXI_BIT));
	assert(wuji_gcc_52008_qup1_se6_release_mask(WUJI_GCC_52008_PCIE0_ALL,
	                                            WUJI_GCC_52008_PCIE0_ALL | WUJI_GCC_52008_HAPTICS_ALL, 0U) ==
	       WUJI_GCC_52008_HAPTICS_ALL);
}

static void
test_geni_i2c(void)
{
	struct mock_platform p;
	mock_platform_init(&p);
	struct wuji_geni_i2c g = { 0 };
	g.ops.ctx = &p; g.ops.rd32 = mock_se_rd32; g.ops.wr32 = mock_se_wr32; g.ops.delay_us = mock_delay_us;
	g.bus_khz = 400U; g.poll_only = true; g.xfer_timeout_us = 1000U;

	p.se_regs[WUJI_GENI_FW_REVISION_RO / 4] = (1U << 8);
	assert(wuji_geni_i2c_init(&g) == WUJI_I2C_ERR_PROTO);

	p.se_regs[WUJI_GENI_FW_REVISION_RO / 4] = (WUJI_GENI_PROTO_I2C << 8);
	assert(wuji_geni_i2c_init(&g) == 0);
	assert(p.se_regs[WUJI_GENI_CLK_SEL / 4]          == 0U);
	assert(p.se_regs[WUJI_GENI_SER_M_CLK_CFG / 4]    == 0x21U);
	assert(p.se_regs[WUJI_GENI_I2C_SCL_COUNTERS / 4] == 0x00502C16U);
	assert(p.se_regs[WUJI_GENI_TX_PACKING_CFG0 / 4]  == WUJI_GENI_I2C_PACK_CFG0);
	assert(p.se_regs[WUJI_GENI_TX_PACKING_CFG1 / 4]  == WUJI_GENI_I2C_PACK_CFG1);
	assert(p.se_regs[WUJI_GENI_SE_IRQ_EN / 4]        == 0U);

	assert(wuji_geni_i2c_probe_addr(&g, WUJI_AW86937_ADDR_LEFT) == 0);
	assert(wuji_geni_i2c_probe_addr(&g, 0x5CU) == WUJI_I2C_ERR_NXIO);

	assert(wuji_geni_i2c_reg_write8(&g, WUJI_AW86937_ADDR_LEFT, WUJI_AW_REG_PLAYCFG2, 0xABU) == 0);
	uint8_t val = 0U;
	assert(wuji_geni_i2c_reg_read8(&g, WUJI_AW86937_ADDR_LEFT, WUJI_AW_REG_PLAYCFG2, &val) == 0);
	assert(val == 0xABU);

	p.inject_irq_err = WUJI_GENI_M_GP_IRQ_3_ARBLOST;
	assert(wuji_geni_i2c_reg_read8(&g, WUJI_AW86937_ADDR_LEFT, WUJI_AW_REG_CHIPIDH, &val) == WUJI_I2C_ERR_AGAIN);
	p.inject_irq_err = WUJI_GENI_M_GP_IRQ_1_PROTO;
	assert(wuji_geni_i2c_reg_read8(&g, WUJI_AW86937_ADDR_LEFT, WUJI_AW_REG_CHIPIDH, &val) == WUJI_I2C_ERR_PROTO);
	p.inject_irq_err = 0U;

	p.inject_timeout = true;
	p.saw_cancel = false;
	p.saw_abort  = false;
	assert(wuji_geni_i2c_reg_write8(&g, WUJI_AW86937_ADDR_LEFT, WUJI_AW_REG_PLAYCFG2, 0x55U) == WUJI_I2C_ERR_TIMEDOUT);
	assert(p.saw_cancel && p.saw_abort);
	assert((p.se_regs[WUJI_GENI_STATUS / 4] & WUJI_GENI_STATUS_M_ACTIVE) == 0U);
}

static void
test_aw86937_safety(void)
{
	assert(wuji_aw86937_mv_to_vref(5000U)  == 0x05U);
	assert(wuji_aw86937_mv_to_vref(6000U)  == 0x05U);
	assert(wuji_aw86937_mv_to_vref(8500U)  == 0x0FU);
	assert(wuji_aw86937_mv_to_vref(9000U)  == 0x0FU);
	assert(wuji_aw86937_mv_to_vref(11000U) == 0x0FU);

	size_t wf_len = 0U;
	const uint8_t *wf = wuji_aw86937_get_ram_waveform(&wf_len);
	assert(wf != NULL && wf_len == WUJI_AW_RAM_WAVEFORM_LEN);
	assert(wf[0] == 0x01U && wf[1] == 0x08U && wf[2] == 0x05U && wf[3] == 0x08U && wf[4] == 0x91U);

	struct mock_platform p;
	mock_platform_init(&p);
	struct wuji_geni_i2c g = { 0 };
	g.ops.ctx = &p; g.ops.rd32 = mock_se_rd32; g.ops.wr32 = mock_se_wr32; g.ops.delay_us = mock_delay_us;
	g.bus_khz = 400U; g.poll_only = true;
	assert(wuji_geni_i2c_init(&g) == 0);

	struct wuji_aw86937 dev;
	wuji_aw86937_setup(&dev, &g, WUJI_AW86937_ADDR_LEFT, mock_delay_us, &p);

	assert(wuji_aw86937_probe(&dev) == 0);
	assert(dev.present && dev.chip_id == WUJI_AW86937_CHIP_ID && dev.rev_id == 0x02U && p.left.srst_count == 0U);

	assert(wuji_aw86937_init(&dev) == 0);
	assert(dev.initialized && p.left.srst_count == 1U);
	assert(p.left.regs[WUJI_AW_REG_TMCFG]    == WUJI_AW_TMCFG_LOCK);
	assert(p.left.regs[WUJI_AW_REG_ANACFG10] == 0x1CU);
	assert(p.left.regs[WUJI_AW_REG_ANACFG11] == 0x0EU);
	assert(p.left.regs[WUJI_AW_REG_ANACFG13] == 0x03U);
	assert(p.left.regs[WUJI_AW_REG_ANACFG18] == 0x80U);
	assert(p.left.regs[WUJI_AW_REG_ANACFG24] == 0x41U);
	assert((p.left.regs[WUJI_AW_REG_PLAYCFG1] & 0x1FU) == 0x0FU);
	assert((p.left.regs[WUJI_AW_REG_PLAYCFG1] & WUJI_AW_PLAYCFG1_BST_MODE_BIT) == 0U);

	assert(wuji_aw86937_set_boost_mv(&dev, 10500U) == 0);
	assert((p.left.regs[WUJI_AW_REG_PLAYCFG1] & 0x1FU) == 0x0FU);

	p.left.regs[WUJI_AW_REG_PLAYCFG1] = 0x15U;
	assert(wuji_aw86937_cont_arm(&dev, 0x60U, 0x18U, 4U, 0xFFU) == WUJI_AW_ERR_ILSEQ);
	assert((p.left.regs[WUJI_AW_REG_PLAYCFG1] & 0x1FU) <= 0x0FU);

	assert(wuji_aw86937_load_ram(&dev) == 0);
	assert(dev.ram_loaded);
	assert((p.left.regs[WUJI_AW_REG_SYSCTRL3] & WUJI_AW_SYSCTRL3_EN_RAMINIT) == 0U);
	assert(memcmp(&p.left.sram[WUJI_AW_RAM_BASE_ADDR], wf, wf_len) == 0);

	p.left.corrupt_sram_read = true;
	p.left.corrupt_sram_off  = WUJI_AW_RAM_BASE_ADDR + 73U;
	assert(wuji_aw86937_load_ram(&dev) == WUJI_AW_ERR_ILSEQ);
	assert(!dev.ram_loaded);
	assert((p.left.regs[WUJI_AW_REG_SYSCTRL3] & WUJI_AW_SYSCTRL3_EN_RAMINIT) == 0U);
	p.left.corrupt_sram_read = false;
	assert(wuji_aw86937_load_ram(&dev) == 0);

	assert(wuji_aw86937_ram_arm(&dev, 0x80U, 2U) == 0);
	assert((p.left.regs[WUJI_AW_REG_PLAYCFG1] & WUJI_AW_PLAYCFG1_BST_MODE_BIT) != 0U);
	assert((p.left.regs[WUJI_AW_REG_PLAYCFG3] & WUJI_AW_PLAYCFG3_AUTO_BST) != 0U);
	assert(wuji_aw86937_go(&dev) == 0);
	assert(p.left.regs[WUJI_AW_REG_GLBRD5] != 0U);

	p.left.saw_stop_mode_before_go = false;
	assert(wuji_aw86937_stop(&dev) == 0);
	assert(p.left.saw_stop_mode_before_go);
	assert(p.left.regs[WUJI_AW_REG_GLBRD5] == 0U);
	assert((p.left.regs[WUJI_AW_REG_PLAYCFG3] & WUJI_AW_PLAYCFG3_AUTO_BST) == 0U);
	assert((p.left.regs[WUJI_AW_REG_PLAYCFG1] & WUJI_AW_PLAYCFG1_BST_MODE_BIT) == 0U);

	p.left.regs[WUJI_AW_REG_GLBRD5] = 0x06U;
	p.left.stick_glbrd5 = true;
	assert(wuji_aw86937_stop(&dev) == 0);
	assert(p.left.regs[WUJI_AW_REG_GLBRD5] == 0U);
	p.left.stick_glbrd5 = false;

	p.left.regs[WUJI_AW_REG_SYSINT] = WUJI_AW_SYSINT_BST_OVPI;
	uint8_t si = 0U;
	assert(wuji_aw86937_check_faults(&dev, &si) == WUJI_AW_ERR_IO);
	assert(si == WUJI_AW_SYSINT_BST_OVPI && dev.fault_count == 1U && dev.last_fault == WUJI_AW_SYSINT_BST_OVPI);
}

static void
test_haptics_hw_sm8850(void)
{
	uint32_t sda_ctl = wuji_haptics_tlmm_build_i2c_cfg(0U, 1U);
	assert(((sda_ctl >> 2) & 0xFU) == 1U && (sda_ctl & WUJI_HAPT_TLMM_I2C_PULL_BIT) != 0U &&
	       (sda_ctl & WUJI_HAPT_TLMM_OE_BIT) == 0U);

	uint32_t rst_ctl = wuji_haptics_tlmm_build_rst_cfg(WUJI_HAPT_TLMM_EGPIO_PRESENT);
	assert((rst_ctl & WUJI_HAPT_TLMM_OE_BIT) != 0U && (rst_ctl & WUJI_HAPT_TLMM_EGPIO_ENABLE) != 0U &&
	       (rst_ctl & WUJI_HAPT_TLMM_EGPIO_PRESENT) != 0U && ((rst_ctl >> 2) & 0xFU) == 0U);
	assert((wuji_haptics_tlmm_build_rst_cfg(0U) & WUJI_HAPT_TLMM_EGPIO_ENABLE) != 0U);

	struct mock_platform p;
	mock_platform_init(&p);
	struct wuji_haptics_hw_ops ops = mock_make_hw_ops(&p);
	struct wuji_haptics_hw hw;
	wuji_haptics_hw_init_struct(&hw, &ops);

	assert(wuji_haptics_hw_bringup(&hw, true) == 0);
	assert(hw.ready_mask == WUJI_HAPT_CH_BOTH && hw.left.present && hw.right.present);
	assert(!hw.left.initialized && !hw.right.initialized);
	assert(p.pin_rst_l.io_written_before_oe && p.pin_rst_r.io_written_before_oe);
	assert((p.pin_rst_l.ctl & WUJI_HAPT_TLMM_EGPIO_ENABLE) != 0U);
	assert((p.pin_rst_r.ctl & WUJI_HAPT_TLMM_EGPIO_ENABLE) != 0U);
	assert(wuji_haptics_hw_play_cont(&hw, WUJI_HAPT_CH_BOTH, 0x60U, 0x60U, 15U) == WUJI_GCC_ERR_PERM);
	wuji_haptics_hw_teardown(&hw);

	assert((p.gcc_52008 & WUJI_GCC_52008_QUP1_SE6_BIT) == 0U);
	assert((p.gcc_52008 & WUJI_GCC_52008_QUP1_COMMON) == WUJI_GCC_52008_QUP1_COMMON);
	assert((p.gcc_52008 & (1U << 26)) != 0U);
	assert((p.gcc_52008 & WUJI_GCC_52008_PCIE0_BITS) == WUJI_GCC_52008_PCIE0_BITS);

	mock_platform_init(&p);
	p.gcc_52008 = WUJI_GCC_52008_PCIE0_BITS;
	ops = mock_make_hw_ops(&p);
	wuji_haptics_hw_init_struct(&hw, &ops);

	assert(wuji_haptics_hw_bringup(&hw, false) == 0);
	assert(hw.ready_mask == WUJI_HAPT_CH_BOTH && hw.left.ram_loaded && hw.right.ram_loaded);

	p.go_log_len = 0U;
	assert(wuji_haptics_hw_play_cont(&hw, WUJI_HAPT_CH_BOTH, 0x70U, 0x70U, 20U) == 0);
	assert(p.go_log_len == 2U && p.go_log[0] == WUJI_AW86937_ADDR_LEFT && p.go_log[1] == WUJI_AW86937_ADDR_RIGHT);
	assert(p.left.regs[WUJI_AW_REG_GLBRD5] == 0U && p.right.regs[WUJI_AW_REG_GLBRD5] == 0U);

	p.go_log_len = 0U;
	assert(wuji_haptics_hw_play_ram(&hw, WUJI_HAPT_CH_BOTH, 0xA0U, 0xA0U, 2U, 15U) == 0);
	assert(p.go_log_len == 2U && p.go_log[0] == WUJI_AW86937_ADDR_LEFT && p.go_log[1] == WUJI_AW86937_ADDR_RIGHT);

	wuji_haptics_hw_teardown(&hw);
	assert((p.gcc_52008 & WUJI_GCC_52008_HAPTICS_ALL) == 0U);
	assert((p.gcc_52008 & WUJI_GCC_52008_PCIE0_BITS) == WUJI_GCC_52008_PCIE0_BITS);
}

static void
test_patterns_and_budget(void)
{
	for (int pat = (int)WUJI_HAPTIC_SELECTION; pat <= (int)WUJI_HAPTIC_SWEEP; ++pat) {
		struct wuji_haptics_seq seq;
		assert(wuji_haptics_build_pattern((enum wuji_haptic_pattern)pat, &seq));
		assert(seq.step_count >= 1U && seq.step_count <= WUJI_HAPT_MAX_STEPS);
		assert(seq.total_active_ms <= WUJI_HAPT_SEQ_MAX_ACTIVE_MS);
		assert(seq.total_wall_ms <= WUJI_HAPT_SEQ_MAX_WALL_MS);
		for (uint8_t i = 0U; i < seq.step_count; ++i) {
			assert(seq.steps[i].duration_ms >= WUJI_HAPT_STEP_MIN_MS &&
			       seq.steps[i].duration_ms <= WUJI_HAPT_STEP_MAX_MS);
			assert(seq.steps[i].drv1_lvl <= WUJI_HAPT_MAX_DRV1_LVL);
			assert(seq.steps[i].ram_loops >= 1U && seq.steps[i].ram_loops <= WUJI_HAPT_MAX_RAM_LOOPS);
		}
	}

	struct wuji_haptics_seq cseq;
	assert(wuji_haptics_build_custom(0xFFU, 500U, WUJI_HAPT_PAT_CH_LEFT, &cseq));
	assert(cseq.steps[0].drv1_lvl == WUJI_HAPT_MAX_DRV1_LVL &&
	       cseq.steps[0].duration_ms == WUJI_HAPT_STEP_MAX_MS &&
	       cseq.steps[0].ch_mask == WUJI_HAPT_PAT_CH_LEFT);

	struct wuji_haptics_seq huge = { 0 };
	huge.step_count = 4U;
	for (uint8_t i = 0U; i < 4U; ++i) {
		huge.steps[i].drv1_lvl = 0xFFU; huge.steps[i].ram_loops = 99U;
		huge.steps[i].duration_ms = 45U; huge.steps[i].gap_after_ms = 200U;
	}
	wuji_haptics_sanitize_seq(&huge);
	assert(huge.total_active_ms <= WUJI_HAPT_SEQ_MAX_ACTIVE_MS &&
	       huge.total_wall_ms <= WUJI_HAPT_SEQ_MAX_WALL_MS && huge.step_count == 2U);

	uint8_t l = 0U, r = 0U;
	wuji_haptics_apply_balance(100U, 0, WUJI_HAPT_PAT_CH_BOTH, &l, &r);
	assert(l == 100U && r == 100U);
	wuji_haptics_apply_balance(100U, -100, WUJI_HAPT_PAT_CH_BOTH, &l, &r);
	assert(l == 100U && r == 0U);
	wuji_haptics_apply_balance(100U, 50, WUJI_HAPT_PAT_CH_BOTH, &l, &r);
	assert(l == 50U && r == 100U);

	struct wuji_haptics_parsed_cmd cmd;
	assert(wuji_haptics_parse_cmd("", &cmd) && cmd.kind == WUJI_HAPT_CMD_STATUS);
	assert(wuji_haptics_parse_cmd("stop", &cmd) && cmd.kind == WUJI_HAPT_CMD_STOP);
	assert(wuji_haptics_parse_cmd("test", &cmd) && cmd.kind == WUJI_HAPT_CMD_SELFTEST);
	assert(wuji_haptics_parse_cmd("l", &cmd) && cmd.kind == WUJI_HAPT_CMD_PATTERN && cmd.seq.pattern == WUJI_HAPTIC_LEFT);
	assert(wuji_haptics_parse_cmd("r", &cmd) && cmd.kind == WUJI_HAPT_CMD_PATTERN && cmd.seq.pattern == WUJI_HAPTIC_RIGHT);
	assert(wuji_haptics_parse_cmd("lr", &cmd) && cmd.kind == WUJI_HAPT_CMD_PATTERN && cmd.seq.pattern == WUJI_HAPTIC_IMPACT_MEDIUM);
	assert(wuji_haptics_parse_cmd("play:1", &cmd) && cmd.kind == WUJI_HAPT_CMD_SET_PLAY && cmd.play_mode == WUJI_HAPT_PLAY_PREFER_RAM);
	assert(wuji_haptics_parse_cmd("play:heavy", &cmd) && cmd.kind == WUJI_HAPT_CMD_PATTERN && cmd.seq.pattern == WUJI_HAPTIC_IMPACT_HEAVY);
	assert(wuji_haptics_parse_cmd("sys:1520", &cmd) && cmd.kind == WUJI_HAPT_CMD_PATTERN && cmd.seq.pattern == WUJI_HAPTIC_IMPACT_MEDIUM);
	assert(wuji_haptics_parse_cmd("sys:1521", &cmd) && cmd.kind == WUJI_HAPT_CMD_PATTERN && cmd.seq.pattern == WUJI_HAPTIC_NOTIFY_ERROR);
	assert(wuji_haptics_parse_cmd("custom:0x70:20:r", &cmd) && cmd.kind == WUJI_HAPT_CMD_PATTERN &&
	       cmd.seq.steps[0].drv1_lvl == 0x70U && cmd.seq.steps[0].duration_ms == 20U &&
	       cmd.seq.steps[0].ch_mask == WUJI_HAPT_PAT_CH_RIGHT);
	assert(wuji_haptics_parse_cmd("bal:-40", &cmd) && cmd.kind == WUJI_HAPT_CMD_SET_BAL && cmd.balance == -40);
	assert(!wuji_haptics_parse_cmd("play:9", &cmd));
	assert(!wuji_haptics_parse_cmd("bal:150", &cmd));
	assert(!wuji_haptics_parse_cmd("bogus_cmd", &cmd));

	struct wuji_haptics_budget b;
	wuji_haptics_budget_init(&b);
	assert(wuji_haptics_budget_try_consume(&b, 1000ULL, 80U, 80U));
	assert(!wuji_haptics_budget_try_consume(&b, 1090ULL, 20U, 20U));
	assert(wuji_haptics_budget_try_consume(&b, 1100ULL, 80U, 80U));
	assert(wuji_haptics_budget_try_consume(&b, 1200ULL, 80U, 80U));
	assert(!wuji_haptics_budget_try_consume(&b, 1300ULL, 20U, 20U));
	assert(wuji_haptics_budget_try_consume(&b, 1300ULL, 10U, 10U));
	assert(wuji_haptics_budget_try_consume(&b, 2085ULL, 80U, 80U));
	assert(b.throttled_count == 2U && b.allowed_count == 5U);
}

int
main(void)
{
	test_gcc_arbiter();
	test_geni_i2c();
	test_aw86937_safety();
	test_haptics_hw_sm8850();
	test_patterns_and_budget();
	printf("PASS: test_wuji_haptics (all GCC arbiter, GENI I2C, AW86937 safety, SM8850 HW, and pattern/budget tests)\n");
	return 0;
}
