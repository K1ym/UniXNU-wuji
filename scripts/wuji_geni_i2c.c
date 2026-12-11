/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Qualcomm QUPv3 GENI Serial Engine I2C Master (FIFO/PIO Polled Mode).
 */
#include "wuji_geni_i2c.h"

#define WUJI_GENI_DEFAULT_TIMEOUT_US   25000U
#define WUJI_GENI_DEFAULT_POLL_STEP_US 10U
#define WUJI_GENI_CANCEL_POLL_LIMIT    200U
#define WUJI_GENI_CANCEL_STEP_US       50U

static inline uint32_t
se_rd(const struct wuji_geni_i2c *g, uint32_t reg)
{
	return g->ops.rd32(g->ops.ctx, reg);
}

static inline void
se_wr(const struct wuji_geni_i2c *g, uint32_t reg, uint32_t val)
{
	g->ops.wr32(g->ops.ctx, reg, val);
}

static inline void
se_delay(const struct wuji_geni_i2c *g, uint32_t us)
{
	if (g->ops.delay_us && us > 0U) {
		g->ops.delay_us(g->ops.ctx, us);
	}
}

static void
geni_i2c_irq_clear_all(const struct wuji_geni_i2c *g)
{
	se_wr(g, WUJI_GENI_M_IRQ_CLEAR, 0xFFFFFFFFU);
	se_wr(g, WUJI_GENI_S_IRQ_CLEAR, 0xFFFFFFFFU);
}

static void
geni_i2c_drain_rx_garbage(const struct wuji_geni_i2c *g)
{
	uint32_t cap = g->info.tx_fifo_depth ? (g->info.tx_fifo_depth * 2U) : 64U;
	for (uint32_t i = 0U; i < cap; ++i) {
		uint32_t rxfs = se_rd(g, WUJI_GENI_RX_FIFO_STATUS);
		if ((rxfs & WUJI_GENI_RX_WC_MASK) == 0U && (rxfs & WUJI_GENI_RX_LAST) == 0U) {
			break;
		}
		(void)se_rd(g, WUJI_GENI_RX_FIFOn);
	}
}

static void
geni_i2c_snapshot(struct wuji_geni_i2c *g, uint32_t irq_st)
{
	g->last_irq    = irq_st;
	g->last_status = se_rd(g, WUJI_GENI_STATUS);
	g->last_txfs   = se_rd(g, WUJI_GENI_TX_FIFO_STATUS);
	g->last_rxfs   = se_rd(g, WUJI_GENI_RX_FIFO_STATUS);
}

static int
geni_i2c_map_irq_err(uint32_t irq_st)
{
	if (irq_st & WUJI_GENI_M_GP_IRQ_0_NACK) {
		return WUJI_I2C_ERR_NXIO;
	}
	if (irq_st & WUJI_GENI_M_GP_IRQ_3_ARBLOST) {
		return WUJI_I2C_ERR_AGAIN;
	}
	if (irq_st & WUJI_GENI_M_GP_IRQ_1_PROTO) {
		return WUJI_I2C_ERR_PROTO;
	}
	return WUJI_I2C_ERR_IO;
}

static void
geni_i2c_cancel_abort(struct wuji_geni_i2c *g)
{
	se_wr(g, WUJI_GENI_TX_WATERMARK_REG, 0U);
	se_wr(g, WUJI_GENI_M_CMD_CTRL_REG, WUJI_GENI_M_CMD_CANCEL);

	bool cancelled = false;
	for (uint32_t i = 0U; i < WUJI_GENI_CANCEL_POLL_LIMIT; ++i) {
		uint32_t st = se_rd(g, WUJI_GENI_M_IRQ_STATUS);
		if (st & WUJI_GENI_M_CMD_CANCEL_DONE) {
			cancelled = true;
			break;
		}
		se_delay(g, WUJI_GENI_CANCEL_STEP_US);
	}
	geni_i2c_irq_clear_all(g);

	if (!cancelled || (se_rd(g, WUJI_GENI_STATUS) & WUJI_GENI_STATUS_M_ACTIVE)) {
		se_wr(g, WUJI_GENI_M_CMD_CTRL_REG, WUJI_GENI_M_CMD_ABORT);
		for (uint32_t i = 0U; i < WUJI_GENI_CANCEL_POLL_LIMIT; ++i) {
			uint32_t st = se_rd(g, WUJI_GENI_M_IRQ_STATUS);
			if (st & WUJI_GENI_M_CMD_ABORT_DONE) {
				break;
			}
			se_delay(g, WUJI_GENI_CANCEL_STEP_US);
		}
		geni_i2c_irq_clear_all(g);
	}
	geni_i2c_drain_rx_garbage(g);
}

static uint32_t
geni_i2c_poll_iters(const struct wuji_geni_i2c *g)
{
	uint32_t timeout = g->xfer_timeout_us ? g->xfer_timeout_us : WUJI_GENI_DEFAULT_TIMEOUT_US;
	uint32_t step    = g->poll_step_us ? g->poll_step_us : WUJI_GENI_DEFAULT_POLL_STEP_US;
	uint32_t iters   = timeout / step;
	return iters ? iters : 1U;
}

int
wuji_geni_i2c_read_info(struct wuji_geni_i2c *g)
{
	if (!g || !g->ops.rd32 || !g->ops.wr32) {
		return WUJI_I2C_ERR_INVAL;
	}
	g->info.fw_revision     = se_rd(g, WUJI_GENI_FW_REVISION_RO);
	g->info.protocol        = (g->info.fw_revision >> WUJI_GENI_FW_PROTO_SHIFT) & WUJI_GENI_FW_PROTO_MASK;
	g->info.if_disable      = se_rd(g, WUJI_GENI_IF_DISABLE_RO);
	g->info.fifo_disabled   = (g->info.if_disable & WUJI_GENI_FIFO_IF_DISABLE) != 0U;
	g->info.geni_status     = se_rd(g, WUJI_GENI_STATUS);
	g->info.hw_param0       = se_rd(g, WUJI_GENI_SE_HW_PARAM_0);
	g->info.tx_fifo_depth   = (g->info.hw_param0 >> 16) & 0xFFU;
	g->info.fifo_width_bits = (g->info.hw_param0 >> 24) & 0x3FU;
	return 0;
}

int
wuji_geni_i2c_set_bus_khz(struct wuji_geni_i2c *g, uint32_t khz)
{
	if (!g || !g->ops.rd32 || !g->ops.wr32) {
		return WUJI_I2C_ERR_INVAL;
	}
	if (khz == 400U || khz == 0U) {
		se_wr(g, WUJI_GENI_CLK_SEL, WUJI_GENI_I2C_400K_CLK_SEL);
		se_wr(g, WUJI_GENI_SER_M_CLK_CFG, WUJI_GENI_I2C_400K_SER_CLK);
		se_wr(g, WUJI_GENI_I2C_SCL_COUNTERS, WUJI_GENI_I2C_400K_SCL_CNT);
		g->bus_khz = 400U;
		return 0;
	}
	if (khz == 100U) {
		se_wr(g, WUJI_GENI_CLK_SEL, WUJI_GENI_I2C_100K_CLK_SEL);
		se_wr(g, WUJI_GENI_SER_M_CLK_CFG, WUJI_GENI_I2C_100K_SER_CLK);
		se_wr(g, WUJI_GENI_I2C_SCL_COUNTERS, WUJI_GENI_I2C_100K_SCL_CNT);
		g->bus_khz = 100U;
		return 0;
	}
	return WUJI_I2C_ERR_INVAL;
}

int
wuji_geni_i2c_init(struct wuji_geni_i2c *g)
{
	int rc = wuji_geni_i2c_read_info(g);
	if (rc != 0) {
		return rc;
	}
	if (g->info.protocol != WUJI_GENI_PROTO_I2C) {
		return WUJI_I2C_ERR_PROTO;
	}
	if (g->info.fifo_disabled && !g->allow_fifo_disabled) {
		return WUJI_I2C_ERR_NOTSUP;
	}
	if (g->info.tx_fifo_depth < 4U || g->info.fifo_width_bits != 32U) {
		return WUJI_I2C_ERR_NODEV;
	}

	if (!g->xfer_timeout_us) {
		g->xfer_timeout_us = WUJI_GENI_DEFAULT_TIMEOUT_US;
	}
	if (!g->poll_step_us) {
		g->poll_step_us = WUJI_GENI_DEFAULT_POLL_STEP_US;
	}

	if (se_rd(g, WUJI_GENI_STATUS) & WUJI_GENI_STATUS_M_ACTIVE) {
		geni_i2c_cancel_abort(g);
	}

	geni_i2c_irq_clear_all(g);
	se_wr(g, WUJI_GENI_CGC_CTRL, se_rd(g, WUJI_GENI_CGC_CTRL) | WUJI_GENI_DEFAULT_CGC_EN);
	se_wr(g, WUJI_GENI_SE_DMA_GEN_CFG, se_rd(g, WUJI_GENI_SE_DMA_GEN_CFG) | WUJI_GENI_DMA_CGC_ALL);
	se_wr(g, WUJI_GENI_OUTPUT_CTRL, WUJI_GENI_DEFAULT_OUTPUT_CTRL);
	se_wr(g, WUJI_GENI_FORCE_DEFAULT_REG, WUJI_GENI_FORCE_DEFAULT);

	/* Select pure FIFO/PIO mode (disable DMA & GSI) */
	se_wr(g, WUJI_GENI_DMA_MODE_EN, se_rd(g, WUJI_GENI_DMA_MODE_EN) & ~WUJI_GENI_DMA_MODE_BIT);
	se_wr(g, WUJI_GENI_GSI_EVENT_EN, 0U);

	/* Configure 8-bit x 4 bytes/word MSB-first packing for TX and RX */
	se_wr(g, WUJI_GENI_TX_PACKING_CFG0, WUJI_GENI_I2C_PACK_CFG0);
	se_wr(g, WUJI_GENI_TX_PACKING_CFG1, WUJI_GENI_I2C_PACK_CFG1);
	se_wr(g, WUJI_GENI_RX_PACKING_CFG0, WUJI_GENI_I2C_PACK_CFG0);
	se_wr(g, WUJI_GENI_RX_PACKING_CFG1, WUJI_GENI_I2C_PACK_CFG1);
	se_wr(g, WUJI_GENI_BYTE_GRAN, 0U);

	/* Set FIFO watermarks */
	uint32_t rx_wm  = (g->info.tx_fifo_depth > 3U) ? (g->info.tx_fifo_depth - 3U) : 1U;
	uint32_t rfr_wm = (g->info.tx_fifo_depth > 2U) ? (g->info.tx_fifo_depth - 2U) : 2U;
	se_wr(g, WUJI_GENI_TX_WATERMARK_REG, 0U);
	se_wr(g, WUJI_GENI_RX_WATERMARK_REG, rx_wm);
	se_wr(g, WUJI_GENI_RX_RFR_WATERMARK, rfr_wm);

	/* Latch status bits in M_IRQ_STATUS while masking GIC output in poll mode */
	se_wr(g, WUJI_GENI_M_IRQ_EN, WUJI_GENI_I2C_IRQ_EN_MASK);
	se_wr(g, WUJI_GENI_S_IRQ_EN, 0U);
	se_wr(g, WUJI_GENI_SE_IRQ_EN, g->poll_only ? 0U : 1U);
	geni_i2c_irq_clear_all(g);

	rc = wuji_geni_i2c_set_bus_khz(g, g->bus_khz ? g->bus_khz : 400U);
	if (rc != 0) {
		return rc;
	}

	g->initialized = true;
	return 0;
}

static uint8_t
tx_stream_byte(bool has_prefix, uint8_t prefix, const uint8_t *buf, size_t idx)
{
	if (has_prefix) {
		return (idx == 0U) ? prefix : buf[idx - 1U];
	}
	return buf[idx];
}

static int
geni_i2c_do_write(struct wuji_geni_i2c *g, uint8_t addr,
                  bool has_prefix, uint8_t prefix,
                  const uint8_t *tx, size_t data_len,
                  bool stop_stretch)
{
	size_t total_len = data_len + (has_prefix ? 1U : 0U);
	if (total_len == 0U || total_len > WUJI_GENI_TRANS_LEN_MAX) {
		return WUJI_I2C_ERR_INVAL;
	}

	geni_i2c_irq_clear_all(g);
	se_wr(g, WUJI_GENI_I2C_TX_TRANS_LEN, (uint32_t)total_len);

	uint32_t m_param = ((uint32_t)(addr & 0x7FU) << WUJI_GENI_I2C_SLV_ADDR_SHIFT) |
	                   (stop_stretch ? WUJI_GENI_I2C_STOP_STRETCH : 0U);
	uint32_t cmd0 = (WUJI_GENI_I2C_OP_WRITE << WUJI_GENI_M_OPCODE_SHIFT) | m_param;
	se_wr(g, WUJI_GENI_M_CMD0, cmd0);

	size_t sent = 0U;
	uint32_t depth = g->info.tx_fifo_depth ? g->info.tx_fifo_depth : 16U;
	uint32_t iters = geni_i2c_poll_iters(g);
	uint32_t step  = g->poll_step_us ? g->poll_step_us : WUJI_GENI_DEFAULT_POLL_STEP_US;

	for (uint32_t i = 0U; i < iters; ++i) {
		/* Feed TX FIFO while space is available */
		while (sent < total_len) {
			uint32_t used = se_rd(g, WUJI_GENI_TX_FIFO_STATUS) & WUJI_GENI_TX_WC_MASK;
			if (used >= depth) {
				break;
			}
			uint32_t word = 0U;
			size_t chunk = total_len - sent;
			if (chunk > 4U) {
				chunk = 4U;
			}
			for (size_t b = 0U; b < chunk; ++b) {
				word |= (uint32_t)tx_stream_byte(has_prefix, prefix, tx, sent + b) << (b * 8U);
			}
			se_wr(g, WUJI_GENI_TX_FIFOn, word);
			sent += chunk;
		}

		uint32_t irq_st = se_rd(g, WUJI_GENI_M_IRQ_STATUS);
		if (irq_st & WUJI_GENI_I2C_ERR_MASK) {
			geni_i2c_snapshot(g, irq_st);
			int err = geni_i2c_map_irq_err(irq_st);
			se_wr(g, WUJI_GENI_M_IRQ_CLEAR, irq_st);
			geni_i2c_cancel_abort(g);
			return err;
		}
		if (irq_st & WUJI_GENI_M_CMD_DONE) {
			se_wr(g, WUJI_GENI_M_IRQ_CLEAR, irq_st);
			return (sent == total_len) ? 0 : WUJI_I2C_ERR_IO;
		}
		if (irq_st != 0U) {
			se_wr(g, WUJI_GENI_M_IRQ_CLEAR, irq_st);
		}
		se_delay(g, step);
	}

	geni_i2c_snapshot(g, se_rd(g, WUJI_GENI_M_IRQ_STATUS));
	geni_i2c_cancel_abort(g);
	return WUJI_I2C_ERR_TIMEDOUT;
}

static void
geni_i2c_drain_rx_into(const struct wuji_geni_i2c *g, uint8_t *rx, size_t rx_len, size_t *pos_io)
{
	size_t pos = *pos_io;
	while (pos < rx_len) {
		uint32_t rxfs = se_rd(g, WUJI_GENI_RX_FIFO_STATUS);
		uint32_t wc   = rxfs & WUJI_GENI_RX_WC_MASK;
		bool is_last  = (rxfs & WUJI_GENI_RX_LAST) != 0U;
		uint32_t lv   = (rxfs >> WUJI_GENI_RX_LAST_VALID_SHIFT) & WUJI_GENI_RX_LAST_VALID_MASK;
		if (wc == 0U && !(is_last && lv != 0U)) {
			break;
		}
		uint32_t words = wc;
		if (words == 0U && is_last) {
			words = 1U;
		}
		for (uint32_t w = 0U; w < words && pos < rx_len; ++w) {
			uint32_t val = se_rd(g, WUJI_GENI_RX_FIFOn);
			size_t nbytes = 4U;
			if (is_last && (w + 1U == words) && lv != 0U && lv < 4U) {
				nbytes = lv;
			}
			if (nbytes > (rx_len - pos)) {
				nbytes = rx_len - pos;
			}
			for (size_t b = 0U; b < nbytes; ++b) {
				rx[pos++] = (uint8_t)((val >> (b * 8U)) & 0xFFU);
			}
		}
	}
	*pos_io = pos;
}

static int
geni_i2c_do_read(struct wuji_geni_i2c *g, uint8_t addr, uint8_t *rx, size_t rx_len)
{
	if (rx_len == 0U || rx_len > WUJI_GENI_TRANS_LEN_MAX || !rx) {
		return WUJI_I2C_ERR_INVAL;
	}

	geni_i2c_irq_clear_all(g);
	se_wr(g, WUJI_GENI_I2C_RX_TRANS_LEN, (uint32_t)rx_len);

	uint32_t m_param = ((uint32_t)(addr & 0x7FU) << WUJI_GENI_I2C_SLV_ADDR_SHIFT);
	uint32_t cmd0    = (WUJI_GENI_I2C_OP_READ << WUJI_GENI_M_OPCODE_SHIFT) | m_param;
	se_wr(g, WUJI_GENI_M_CMD0, cmd0);

	size_t got = 0U;
	uint32_t iters = geni_i2c_poll_iters(g);
	uint32_t step  = g->poll_step_us ? g->poll_step_us : WUJI_GENI_DEFAULT_POLL_STEP_US;

	for (uint32_t i = 0U; i < iters; ++i) {
		uint32_t irq_st = se_rd(g, WUJI_GENI_M_IRQ_STATUS);
		geni_i2c_drain_rx_into(g, rx, rx_len, &got);

		if (irq_st & WUJI_GENI_I2C_ERR_MASK) {
			geni_i2c_snapshot(g, irq_st);
			int err = geni_i2c_map_irq_err(irq_st);
			se_wr(g, WUJI_GENI_M_IRQ_CLEAR, irq_st);
			geni_i2c_cancel_abort(g);
			return err;
		}
		if (irq_st & WUJI_GENI_M_CMD_DONE) {
			se_wr(g, WUJI_GENI_M_IRQ_CLEAR, irq_st);
			geni_i2c_drain_rx_into(g, rx, rx_len, &got);
			return (got == rx_len) ? 0 : WUJI_I2C_ERR_IO;
		}
		if (irq_st != 0U) {
			se_wr(g, WUJI_GENI_M_IRQ_CLEAR, irq_st);
		}
		se_delay(g, step);
	}

	geni_i2c_snapshot(g, se_rd(g, WUJI_GENI_M_IRQ_STATUS));
	geni_i2c_cancel_abort(g);
	return WUJI_I2C_ERR_TIMEDOUT;
}

static int
geni_i2c_prepare_xfer(struct wuji_geni_i2c *g, uint8_t addr)
{
	if (!g || !g->initialized || !g->ops.rd32 || !g->ops.wr32 || addr > 0x7FU) {
		return WUJI_I2C_ERR_INVAL;
	}
	if (se_rd(g, WUJI_GENI_STATUS) & WUJI_GENI_STATUS_M_ACTIVE) {
		geni_i2c_cancel_abort(g);
	}
	return 0;
}

static int
geni_i2c_finish_rc(struct wuji_geni_i2c *g, int rc)
{
	g->xfer_count++;
	if (rc != 0) {
		g->fail_count++;
		g->last_err = rc;
	}
	return rc;
}

int
wuji_geni_i2c_probe_addr(struct wuji_geni_i2c *g, uint8_t addr)
{
	int rc = geni_i2c_prepare_xfer(g, addr);
	if (rc != 0) {
		return rc;
	}

	geni_i2c_irq_clear_all(g);
	uint32_t m_param = ((uint32_t)(addr & 0x7FU) << WUJI_GENI_I2C_SLV_ADDR_SHIFT);
	se_wr(g, WUJI_GENI_M_CMD0, (WUJI_GENI_I2C_OP_ADDR_ONLY << WUJI_GENI_M_OPCODE_SHIFT) | m_param);

	uint32_t iters = geni_i2c_poll_iters(g);
	uint32_t step  = g->poll_step_us ? g->poll_step_us : WUJI_GENI_DEFAULT_POLL_STEP_US;
	for (uint32_t i = 0U; i < iters; ++i) {
		uint32_t irq_st = se_rd(g, WUJI_GENI_M_IRQ_STATUS);
		if (irq_st & WUJI_GENI_I2C_ERR_MASK) {
			geni_i2c_snapshot(g, irq_st);
			int err = geni_i2c_map_irq_err(irq_st);
			se_wr(g, WUJI_GENI_M_IRQ_CLEAR, irq_st);
			geni_i2c_cancel_abort(g);
			return geni_i2c_finish_rc(g, err);
		}
		if (irq_st & WUJI_GENI_M_CMD_DONE) {
			se_wr(g, WUJI_GENI_M_IRQ_CLEAR, irq_st);
			return geni_i2c_finish_rc(g, 0);
		}
		se_delay(g, step);
	}

	geni_i2c_snapshot(g, se_rd(g, WUJI_GENI_M_IRQ_STATUS));
	geni_i2c_cancel_abort(g);
	return geni_i2c_finish_rc(g, WUJI_I2C_ERR_TIMEDOUT);
}

int
wuji_geni_i2c_write(struct wuji_geni_i2c *g, uint8_t addr, const uint8_t *tx, size_t tx_len)
{
	int rc = geni_i2c_prepare_xfer(g, addr);
	if (rc != 0) {
		return rc;
	}
	if (!tx || tx_len == 0U) {
		return WUJI_I2C_ERR_INVAL;
	}
	rc = geni_i2c_do_write(g, addr, false, 0U, tx, tx_len, false);
	return geni_i2c_finish_rc(g, rc);
}

int
wuji_geni_i2c_read(struct wuji_geni_i2c *g, uint8_t addr, uint8_t *rx, size_t rx_len)
{
	int rc = geni_i2c_prepare_xfer(g, addr);
	if (rc != 0) {
		return rc;
	}
	if (!rx || rx_len == 0U) {
		return WUJI_I2C_ERR_INVAL;
	}
	rc = geni_i2c_do_read(g, addr, rx, rx_len);
	return geni_i2c_finish_rc(g, rc);
}

int
wuji_geni_i2c_write_read(struct wuji_geni_i2c *g, uint8_t addr,
                         const uint8_t *tx, size_t tx_len,
                         uint8_t *rx, size_t rx_len)
{
	int rc = geni_i2c_prepare_xfer(g, addr);
	if (rc != 0) {
		return rc;
	}
	if (!tx || tx_len == 0U || !rx || rx_len == 0U) {
		return WUJI_I2C_ERR_INVAL;
	}
	/* Phase 1: WRITE with STOP_STRETCH so Phase 2 emits a Repeated-START */
	rc = geni_i2c_do_write(g, addr, false, 0U, tx, tx_len, true);
	if (rc != 0) {
		return geni_i2c_finish_rc(g, rc);
	}
	/* Phase 2: READ ending with STOP */
	rc = geni_i2c_do_read(g, addr, rx, rx_len);
	return geni_i2c_finish_rc(g, rc);
}

int
wuji_geni_i2c_write_reg_burst(struct wuji_geni_i2c *g, uint8_t addr,
                              uint8_t reg, const uint8_t *data, size_t len)
{
	int rc = geni_i2c_prepare_xfer(g, addr);
	if (rc != 0) {
		return rc;
	}
	if (len > 0U && !data) {
		return WUJI_I2C_ERR_INVAL;
	}
	rc = geni_i2c_do_write(g, addr, true, reg, data, len, false);
	return geni_i2c_finish_rc(g, rc);
}

int
wuji_geni_i2c_read_reg_burst(struct wuji_geni_i2c *g, uint8_t addr,
                             uint8_t reg, uint8_t *data, size_t len)
{
	return wuji_geni_i2c_write_read(g, addr, &reg, 1U, data, len);
}

int
wuji_geni_i2c_reg_write8(struct wuji_geni_i2c *g, uint8_t addr, uint8_t reg, uint8_t val)
{
	uint8_t buf[2] = { reg, val };
	return wuji_geni_i2c_write(g, addr, buf, sizeof(buf));
}

int
wuji_geni_i2c_reg_read8(struct wuji_geni_i2c *g, uint8_t addr, uint8_t reg, uint8_t *val_out)
{
	if (!val_out) {
		return WUJI_I2C_ERR_INVAL;
	}
	return wuji_geni_i2c_write_read(g, addr, &reg, 1U, val_out, 1U);
}
