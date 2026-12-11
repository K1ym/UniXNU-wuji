/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * SM8850 DWC3 High-Speed USB CDC-ACM protocol, descriptors, EP0 control state machine,
 * 64 KiB lock-free log ring buffer, DWC3 TRB builder, and SMMU bypass slot planner. */
#include "wuji_usb_cdc_proto.h"

static inline uint16_t rd_le16(const uint8_t *p) {
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}
static inline uint32_t rd_le32(const uint8_t *p) {
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline void wr_le32(uint8_t *p, uint32_t v) {
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)((v >> 8) & 0xFFU);
	p[2] = (uint8_t)((v >> 16) & 0xFFU);
	p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

/* --- 64 KiB Lock-Free Ring Buffer --- */
void
wuji_log_ring_init(struct wuji_log_ring *r)
{
	if (!r) return;
	__atomic_store_n(&r->head, 0U, __ATOMIC_RELAXED);
	__atomic_store_n(&r->tail, 0U, __ATOMIC_RELAXED);
	__atomic_store_n(&r->dropped, 0U, __ATOMIC_RELAXED);
}

size_t
wuji_log_ring_available(const struct wuji_log_ring *r)
{
	if (!r) return 0U;
	uint32_t h = __atomic_load_n(&r->head, __ATOMIC_ACQUIRE);
	uint32_t t = __atomic_load_n(&r->tail, __ATOMIC_ACQUIRE);
	uint32_t avail = h - t;
	return (avail > WUJI_USB_LOG_RING_SIZE) ? WUJI_USB_LOG_RING_SIZE : (size_t)avail;
}

size_t
wuji_log_ring_write(struct wuji_log_ring *r, const void *data, size_t len)
{
	if (!r || !data || len == 0U) return 0U;
	const uint8_t *src = (const uint8_t *)data;
	/* If a single write exceeds full ring capacity, keep the newest 64 KiB tail. */
	if (len > WUJI_USB_LOG_RING_SIZE) {
		size_t skip = len - WUJI_USB_LOG_RING_SIZE;
		__atomic_fetch_add(&r->dropped, (uint32_t)skip, __ATOMIC_RELAXED);
		src += skip;
		len = WUJI_USB_LOG_RING_SIZE;
	}
	uint32_t h = __atomic_load_n(&r->head, __ATOMIC_RELAXED);
	uint32_t t = __atomic_load_n(&r->tail, __ATOMIC_ACQUIRE);
	uint32_t used = h - t;
	if (used + (uint32_t)len > WUJI_USB_LOG_RING_SIZE) {
		uint32_t overflow = (used + (uint32_t)len) - WUJI_USB_LOG_RING_SIZE;
		__atomic_store_n(&r->tail, t + overflow, __ATOMIC_RELEASE);
		__atomic_fetch_add(&r->dropped, overflow, __ATOMIC_RELAXED);
	}
	for (size_t i = 0; i < len; i++) {
		r->buf[(h + (uint32_t)i) & WUJI_USB_LOG_RING_MASK] = src[i];
	}
	__atomic_store_n(&r->head, h + (uint32_t)len, __ATOMIC_RELEASE);
	return len;
}

size_t
wuji_log_ring_read(struct wuji_log_ring *r, void *dst, size_t max_len)
{
	if (!r || !dst || max_len == 0U) return 0U;
	uint32_t h = __atomic_load_n(&r->head, __ATOMIC_ACQUIRE);
	uint32_t t = __atomic_load_n(&r->tail, __ATOMIC_ACQUIRE);
	uint32_t avail = h - t;
	if (avail == 0U) return 0U;
	if (avail > WUJI_USB_LOG_RING_SIZE) {
		t = h - WUJI_USB_LOG_RING_SIZE;
		avail = WUJI_USB_LOG_RING_SIZE;
	}
	size_t n = (avail < max_len) ? (size_t)avail : max_len;
	uint8_t *out = (uint8_t *)dst;
	for (size_t i = 0; i < n; i++) {
		out[i] = r->buf[(t + (uint32_t)i) & WUJI_USB_LOG_RING_MASK];
	}
	__atomic_store_n(&r->tail, t + (uint32_t)n, __ATOMIC_RELEASE);
	return n;
}

/* --- USB 2.0 High-Speed / Full-Speed CDC-ACM Descriptors --- */
void
wuji_usb_cdc_get_device_desc(uint8_t out[WUJI_USB_DEV_DESC_LEN])
{
	static const uint8_t kDev[WUJI_USB_DEV_DESC_LEN] = {
		18,   /* bLength */
		0x01, /* bDescriptorType = DEVICE */
		0x00, 0x02, /* bcdUSB = 2.00 */
		0x02, /* bDeviceClass = CDC (auto-binds Windows 10/11 usbser.sys!) */
		0x00, /* bDeviceSubClass */
		0x00, /* bDeviceProtocol */
		64,   /* bMaxPacketSize0 */
		(uint8_t)(WUJI_USB_VID & 0xFFU), (uint8_t)(WUJI_USB_VID >> 8),
		(uint8_t)(WUJI_USB_PID & 0xFFU), (uint8_t)(WUJI_USB_PID >> 8),
		0x00, 0x01, /* bcdDevice = 1.00 */
		1,    /* iManufacturer */
		2,    /* iProduct */
		3,    /* iSerialNumber */
		1     /* bNumConfigurations */
	};
	for (size_t i = 0; i < WUJI_USB_DEV_DESC_LEN; i++) out[i] = kDev[i];
}

void
wuji_usb_cdc_get_qualifier_desc(uint8_t out[WUJI_USB_QUAL_DESC_LEN])
{
	static const uint8_t kQual[WUJI_USB_QUAL_DESC_LEN] = {
		10,   /* bLength */
		0x06, /* bDescriptorType = DEVICE_QUALIFIER */
		0x00, 0x02, /* bcdUSB = 2.00 */
		0x02, /* bDeviceClass = CDC */
		0x00, 0x00,
		64,   /* bMaxPacketSize0 */
		1,    /* bNumConfigurations */
		0
	};
	for (size_t i = 0; i < WUJI_USB_QUAL_DESC_LEN; i++) out[i] = kQual[i];
}

void
wuji_usb_cdc_get_config_desc(bool high_speed, uint8_t desc_type,
                             uint8_t out[WUJI_USB_CFG_DESC_LEN])
{
	uint16_t bulk_mps = high_speed ? 512U : 64U;
	uint8_t  int_ival = high_speed ? 9U   : 16U;
	const uint8_t cfg[WUJI_USB_CFG_DESC_LEN] = {
		/* Configuration Descriptor (9 B) */
		9, desc_type, (uint8_t)(WUJI_USB_CFG_DESC_LEN & 0xFFU), 0x00,
		2,    /* bNumInterfaces (Comm + Data) */
		1,    /* bConfigurationValue */
		0,    /* iConfiguration */
		0xC0, /* bmAttributes: Self-Powered */
		50,   /* bMaxPower: 100 mA */

		/* Interface 0: CDC Communication / ACM (9 B) */
		9, 0x04, 0, 0, 1, 0x02, 0x02, 0x00, 0,

		/* CDC Header Functional Descriptor (5 B) */
		5, 0x24, 0x00, 0x10, 0x01,

		/* CDC Call Management Functional Descriptor (5 B) */
		5, 0x24, 0x01, 0x00, 1,

		/* CDC ACM Functional Descriptor (4 B): supports Line Coding & Control Line State */
		4, 0x24, 0x02, 0x02,

		/* CDC Union Functional Descriptor (5 B): Master=0, Slave=1 */
		5, 0x24, 0x06, 0, 1,

		/* Endpoint 0x81: Interrupt IN (7 B) */
		7, 0x05, WUJI_USB_EP_INT_IN_ADDR, 0x03, 16, 0x00, int_ival,

		/* Interface 1: CDC Data (9 B) */
		9, 0x04, 1, 0, 2, 0x0A, 0x00, 0x00, 0,

		/* Endpoint 0x82: Bulk IN (7 B) */
		7, 0x05, WUJI_USB_EP_BLK_IN_ADDR, 0x02,
		(uint8_t)(bulk_mps & 0xFFU), (uint8_t)(bulk_mps >> 8), 0,

		/* Endpoint 0x02: Bulk OUT (7 B) */
		7, 0x05, WUJI_USB_EP_BLK_OUT_ADDR, 0x02,
		(uint8_t)(bulk_mps & 0xFFU), (uint8_t)(bulk_mps >> 8), 0
	};
	for (size_t i = 0; i < WUJI_USB_CFG_DESC_LEN; i++) out[i] = cfg[i];
}

size_t
wuji_usb_cdc_get_string_desc(uint8_t index, uint8_t *out, size_t max_len)
{
	if (!out || max_len < 4U) return 0U;
	if (index == 0U) {
		/* Language ID: US English 0x0409 */
		out[0] = 4U; out[1] = USB_DT_STRING; out[2] = 0x09U; out[3] = 0x04U;
		return 4U;
	}
	const char *str = NULL;
	if (index == 1U) str = "UniXNU";
	else if (index == 2U) str = "Wuji XNU Debug Console";
	else if (index == 3U) str = "WUJI-SM8850";
	else return 0U;

	size_t slen = 0;
	while (str[slen] != '\0') slen++;
	size_t total = 2U + slen * 2U;
	if (total > max_len || total > 254U) return 0U;
	out[0] = (uint8_t)total;
	out[1] = USB_DT_STRING;
	for (size_t i = 0; i < slen; i++) {
		out[2U + i * 2U]      = (uint8_t)str[i];
		out[2U + i * 2U + 1U] = 0U;
	}
	return total;
}

/* --- EP0 Standard & CDC-ACM Control Request Handler --- */
void
wuji_usb_cdc_state_init(struct wuji_usb_cdc_state *st)
{
	if (!st) return;
	for (size_t i = 0; i < sizeof(*st); i++) ((uint8_t *)st)[i] = 0;
	st->high_speed               = 1U;
	st->line_coding.dwDTERate    = 115200U;
	st->line_coding.bCharFormat  = 0U;
	st->line_coding.bParityType  = 0U;
	st->line_coding.bDataBits    = 8U;
}

void
wuji_usb_cdc_state_reset(struct wuji_usb_cdc_state *st)
{
	if (!st) return;
	uint8_t hs = st->high_speed;
	wuji_usb_cdc_state_init(st);
	st->high_speed = hs;
}

void
wuji_usb_parse_setup(const uint8_t raw[8], struct wuji_usb_setup_pkt *out)
{
	if (!raw || !out) return;
	out->bmRequestType = raw[0];
	out->bRequest      = raw[1];
	out->wValue        = rd_le16(raw + 2);
	out->wIndex        = rd_le16(raw + 4);
	out->wLength       = rd_le16(raw + 6);
}

void
wuji_usb_cdc_handle_setup(struct wuji_usb_cdc_state *st,
                          const struct wuji_usb_setup_pkt *req,
                          struct wuji_ep0_result *res)
{
	if (!st || !req || !res) return;
	res->action = WUJI_EP0_STALL;
	res->length = 0U;
	st->set_addr_pending = 0U;
	st->set_cfg_changed  = 0U;
	st->dtr_rose         = 0U;
	st->pending_out_req  = 0U;
	st->pending_out_len  = 0U;

	uint8_t req_type = req->bmRequestType & 0x60U; /* 0x00=Standard, 0x20=Class */
	uint8_t dir_in   = req->bmRequestType & 0x80U;

	if (req_type == 0x00U) {
		switch (req->bRequest) {
		case USB_REQ_GET_DESCRIPTOR: {
			if (!dir_in) return;
			uint8_t dt  = (uint8_t)(req->wValue >> 8);
			uint8_t idx = (uint8_t)(req->wValue & 0xFFU);
			size_t len = 0;
			if (dt == USB_DT_DEVICE) {
				wuji_usb_cdc_get_device_desc(res->data);
				len = WUJI_USB_DEV_DESC_LEN;
			} else if (dt == USB_DT_CONFIG) {
				wuji_usb_cdc_get_config_desc(st->high_speed != 0U, USB_DT_CONFIG, res->data);
				len = WUJI_USB_CFG_DESC_LEN;
			} else if (dt == USB_DT_OTHER_SPEED_CONFIG) {
				wuji_usb_cdc_get_config_desc(st->high_speed == 0U, USB_DT_OTHER_SPEED_CONFIG, res->data);
				len = WUJI_USB_CFG_DESC_LEN;
			} else if (dt == USB_DT_DEVICE_QUALIFIER) {
				wuji_usb_cdc_get_qualifier_desc(res->data);
				len = WUJI_USB_QUAL_DESC_LEN;
			} else if (dt == USB_DT_STRING) {
				len = wuji_usb_cdc_get_string_desc(idx, res->data, sizeof(res->data));
			}
			if (len == 0U) return;
			if (req->wLength < len) len = req->wLength;
			res->action = WUJI_EP0_DATA_IN;
			res->length = (uint16_t)len;
			return;
		}
		case USB_REQ_SET_ADDRESS: {
			if (dir_in || req->wLength != 0U || req->wValue > 127U) return;
			st->address          = (uint8_t)(req->wValue & 0x7FU);
			st->set_addr_pending = 1U;
			res->action          = WUJI_EP0_STATUS_IN;
			return;
		}
		case USB_REQ_SET_CONFIGURATION: {
			if (dir_in || req->wLength != 0U) return;
			uint8_t cfg = (uint8_t)(req->wValue & 0xFFU);
			if (cfg != 0U && cfg != 1U) return;
			if (st->configured != cfg) {
				st->configured      = cfg;
				st->set_cfg_changed = 1U;
				if (cfg == 0U) { st->dtr = 0U; st->rts = 0U; }
			}
			res->action = WUJI_EP0_STATUS_IN;
			return;
		}
		case USB_REQ_GET_CONFIGURATION: {
			if (!dir_in || req->wLength < 1U) return;
			res->data[0] = st->configured;
			res->action  = WUJI_EP0_DATA_IN;
			res->length  = 1U;
			return;
		}
		case USB_REQ_GET_STATUS: {
			if (!dir_in || req->wLength < 2U) return;
			uint8_t recip = req->bmRequestType & 0x1FU;
			/* Device: Self-Powered (bit 0 = 1); Interface/Endpoint: 0 */
			res->data[0] = (recip == 0U) ? 0x01U : 0x00U;
			res->data[1] = 0x00U;
			res->action  = WUJI_EP0_DATA_IN;
			res->length  = 2U;
			return;
		}
		case USB_REQ_GET_INTERFACE: {
			if (!dir_in || req->wLength < 1U) return;
			res->data[0] = 0U;
			res->action  = WUJI_EP0_DATA_IN;
			res->length  = 1U;
			return;
		}
		case USB_REQ_SET_INTERFACE:
		case USB_REQ_CLEAR_FEATURE:
		case USB_REQ_SET_FEATURE: {
			if (dir_in || req->wLength != 0U) return;
			res->action = WUJI_EP0_STATUS_IN;
			return;
		}
		default:
			return;
		}
	}

	if (req_type == 0x20U) {
		/* CDC-ACM Class Requests */
		switch (req->bRequest) {
		case CDC_REQ_SET_LINE_CODING: {
			if (dir_in || req->wLength != 7U) return;
			st->pending_out_req = CDC_REQ_SET_LINE_CODING;
			st->pending_out_len = 7U;
			res->action         = WUJI_EP0_DATA_OUT;
			res->length         = 7U;
			return;
		}
		case CDC_REQ_GET_LINE_CODING: {
			if (!dir_in || req->wLength < 7U) return;
			wr_le32(res->data + 0, st->line_coding.dwDTERate);
			res->data[4] = st->line_coding.bCharFormat;
			res->data[5] = st->line_coding.bParityType;
			res->data[6] = st->line_coding.bDataBits;
			res->action  = WUJI_EP0_DATA_IN;
			res->length  = 7U;
			return;
		}
		case CDC_REQ_SET_CONTROL_LINE_STATE: {
			if (dir_in || req->wLength != 0U) return;
			uint8_t new_dtr = (req->wValue & 0x01U) ? 1U : 0U;
			uint8_t new_rts = (req->wValue & 0x02U) ? 1U : 0U;
			if (!st->dtr && new_dtr) {
				st->dtr_rose = 1U;
			}
			st->dtr = new_dtr;
			st->rts = new_rts;
			res->action = WUJI_EP0_STATUS_IN;
			return;
		}
		case CDC_REQ_SEND_BREAK: {
			if (dir_in || req->wLength != 0U) return;
			res->action = WUJI_EP0_STATUS_IN;
			return;
		}
		default:
			return;
		}
	}
}

bool
wuji_usb_cdc_handle_data_out(struct wuji_usb_cdc_state *st,
                             const uint8_t *buf, size_t len)
{
	if (!st || !buf) return false;
	if (st->pending_out_req == CDC_REQ_SET_LINE_CODING && len >= 7U) {
		st->line_coding.dwDTERate   = rd_le32(buf);
		st->line_coding.bCharFormat = buf[4];
		st->line_coding.bParityType = buf[5];
		st->line_coding.bDataBits   = buf[6];
		st->pending_out_req = 0U;
		st->pending_out_len = 0U;
		return true;
	}
	st->pending_out_req = 0U;
	st->pending_out_len = 0U;
	return false;
}

/* --- DWC3 TRB Builder --- */
void
wuji_dwc3_trb_fill(struct wuji_dwc3_trb *trb, uint64_t dma_addr,
                   uint32_t len, uint32_t trbctl, uint32_t extra_flags)
{
	if (!trb) return;
	trb->bpl  = (uint32_t)(dma_addr & 0xFFFFFFFFULL);
	trb->bph  = (uint32_t)(dma_addr >> 32);
	trb->size = len & 0x00FFFFFFU;
	trb->ctrl = DWC3_TRB_CTRL_HWO | DWC3_TRB_CTRL_TRBCTL(trbctl) | extra_flags;
}

/* --- SM8850 apps-smmu@15000000 Pure Bypass Slot Planner --- */
struct wuji_smmu_plan
wuji_smmu_plan_bypass_slot(uint32_t sid,
                           const uint32_t *smr_table,
                           const uint32_t *s2cr_table,
                           uint32_t smr_count,
                           const uint32_t *cb_sctlr,
                           uint32_t bank_count)
{
	struct wuji_smmu_plan plan = { false, false, 0U, 0U };
	if (!smr_table || !s2cr_table || !cb_sctlr || smr_count == 0U || bank_count < 2U) {
		return plan;
	}
	if (smr_count > 128U) smr_count = 128U;
	if (bank_count > 128U) bank_count = 128U;

	for (uint32_t attempt = 0; attempt < 16U && attempt < bank_count - 1U; attempt++) {
		uint32_t bank = bank_count - 1U - attempt;
		if ((cb_sctlr[bank] & 1U) != 0U) continue; /* CB already active with Stage-1 MMU enabled */

		uint32_t slot = 0xFFFFFFFFU;
		bool reuse = false;
		bool bad = false;
		uint32_t matches = 0U;
		for (uint32_t i = 0; i < smr_count; i++) {
			uint32_t smr = smr_table[i];
			if ((smr & 0x80000000U) == 0U) {
				if (slot == 0xFFFFFFFFU) slot = i;
				continue;
			}
			uint32_t s2cr = s2cr_table[i];
			uint32_t mask = (smr >> 16) & 0x7FFFU;
			bool match = (((smr ^ sid) & 0xFFFFU & ~mask) == 0U);
			bool our_bank = (((s2cr >> 16) & 3U) == 0U && (s2cr & 0xFFU) == bank);
			if (match) {
				matches++;
				if (matches > 1U || mask != 0U || !our_bank) {
					bad = true;
					break;
				}
				reuse = true;
				slot = i;
			} else if (our_bank) {
				/* Bank already owned by another device (e.g., UFS or QUP4 SID=0x523) */
				bad = true;
				break;
			}
		}
		if (bad || slot == 0xFFFFFFFFU) continue;
		plan.ok    = true;
		plan.reuse = reuse;
		plan.slot  = slot;
		plan.bank  = bank;
		return plan;
	}
	return plan;
}

/* --- COM4 Interactive Console Command Parser --- */
void
wuji_usb_cmd_parser_init(struct wuji_usb_cmd_parser *p)
{
	if (!p) return;
	p->len = 0U;
	p->overflow = 0U;
	for (size_t i = 0; i < sizeof(p->line); i++) p->line[i] = 0;
}

static bool
parse_next_int(const char **pp, int32_t *val_out)
{
	const char *s = *pp;
	while (*s == ' ' || *s == '\t') s++;
	if (*s < '0' || *s > '9') return false;
	int32_t v = 0;
	while (*s >= '0' && *s <= '9') {
		if (v > 100000) return false;
		v = v * 10 + (int32_t)(*s - '0');
		s++;
	}
	if (*s != '\0' && *s != ' ' && *s != '\t') return false;
	*val_out = v;
	*pp = s;
	return true;
}

static bool
match_exact_str(const char *buf, uint8_t len, const char *lit, uint8_t lit_len)
{
	if (len != lit_len) return false;
	for (uint8_t i = 0; i < lit_len; i++) {
		if (buf[i] != lit[i]) return false;
	}
	return true;
}

bool
wuji_usb_cmd_parser_feed(struct wuji_usb_cmd_parser *p, char ch, struct wuji_usb_cmd_result *out)
{
	if (!p || !out) return false;
	out->kind = WUJI_CMD_NONE;
	out->arg0 = out->arg1 = out->arg2 = 0;
	out->text[0] = '\0';

	/* Instant single-char diagnostic commands when line buffer is empty
	 * (r/R moved to line-buffered so multi-char 'rot' command parses cleanly) */
	if (p->len == 0U && p->overflow == 0U) {
		if (ch == 'h' || ch == 'H') { out->kind = WUJI_CMD_HEARTBEAT;  return true; }
		if (ch == 't' || ch == 'T') { out->kind = WUJI_CMD_TOUCH_DUMP; return true; }
		if (ch == 'm' || ch == 'M') { out->kind = WUJI_CMD_MATRIX;     return true; }
		if (ch == 'c' || ch == 'C') { out->kind = WUJI_CMD_RECAL;      return true; }
		if (ch == '?')              { out->kind = WUJI_CMD_HELP;       return true; }
		if (ch == '\r' || ch == '\n') { return false; }
	}

	if (ch == '\r' || ch == '\n') {
		uint8_t n = p->len;
		uint8_t ovf = p->overflow;
		char buf[48];
		for (uint8_t i = 0; i < n && i < 47U; i++) buf[i] = p->line[i];
		buf[n < 47U ? n : 47U] = '\0';
		p->len = 0U;
		p->overflow = 0U;
		if (ovf || n == 0U) {
			out->kind = ovf ? WUJI_CMD_INVALID : WUJI_CMD_NONE;
			return ovf != 0U;
		}
		/* Strict 7-byte exact match for BOOTFB! (case-sensitive, zero trailing/leading junk!) */
		if (match_exact_str(buf, n, "BOOTFB!", 7U)) {
			out->kind = WUJI_CMD_BOOTFB;
			return true;
		}
		if (match_exact_str(buf, n, "BOOTOS!", 7U)) {
			out->kind = WUJI_CMD_BOOTOS;
			return true;
		}
		/* GPU commands: g (status+trace), g0..g8 / g <0..8> (step), gl (trace), gp <0|1> (profile) */
		if (n == 1U && (buf[0] == 'g' || buf[0] == 'G')) {
			out->kind = WUJI_CMD_GPU_STATUS;
			return true;
		}
		if (n == 2U && (buf[0] == 'g' || buf[0] == 'G') && (buf[1] == 'l' || buf[1] == 'L')) {
			out->kind = WUJI_CMD_GPU_TRACE;
			return true;
		}
		if (n == 2U && (buf[0] == 'g' || buf[0] == 'G') && buf[1] >= '0' && buf[1] <= '9') {
			out->kind = WUJI_CMD_GPU_STEP;
			out->arg0 = (int32_t)(buf[1] - '0');
			return true;
		}
		if (n == 3U && (buf[0] == 'g' || buf[0] == 'G') && buf[1] == '1' && buf[2] == '0') {
			out->kind = WUJI_CMD_GPU_STEP;
			out->arg0 = 10;
			return true;
		}
		if ((buf[0] == 'g' || buf[0] == 'G') && (buf[1] == ' ' || buf[1] == '\t')) {
			const char *s = buf + 1;
			int32_t st = -1;
			if (parse_next_int(&s, &st)) {
				while (*s == ' ' || *s == '\t') s++;
				if (*s == '\0' && st >= 0 && st <= 10) {
					out->kind = WUJI_CMD_GPU_STEP;
					out->arg0 = st;
					return true;
				}
			}
			out->kind = WUJI_CMD_INVALID;
			return true;
		}
		if ((buf[0] == 'g' || buf[0] == 'G') && (buf[1] == 'p' || buf[1] == 'P') && (buf[2] == ' ' || buf[2] == '\t')) {
			const char *s = buf + 2;
			int32_t pr = -1;
			if (parse_next_int(&s, &pr)) {
				while (*s == ' ' || *s == '\t') s++;
				if (*s == '\0' && (pr == 0 || pr == 1)) {
					out->kind = WUJI_CMD_GPU_PROFILE;
					out->arg0 = pr;
					return true;
				}
			}
			out->kind = WUJI_CMD_INVALID;
			return true;
		}
		/* e <press> <rel> */
		if ((buf[0] == 'e' || buf[0] == 'E') && (buf[1] == ' ' || buf[1] == '\t')) {
			const char *s = buf + 1;
			int32_t a = 0, b = 0;
			if (parse_next_int(&s, &a) && parse_next_int(&s, &b)) {
				while (*s == ' ' || *s == '\t') s++;
				if (*s == '\0' && a >= 40 && a <= 2000 && b >= 20 && b < a) {
					out->kind = WUJI_CMD_SET_THRESH;
					out->arg0 = a;
					out->arg1 = b;
					return true;
				}
			}
			out->kind = WUJI_CMD_INVALID;
			return true;
		}
		/* a <swap> <invx> <invy> */
		if ((buf[0] == 'a' || buf[0] == 'A') && (buf[1] == ' ' || buf[1] == '\t')) {
			const char *s = buf + 1;
			int32_t sw = 0, ix = 0, iy = 0;
			if (parse_next_int(&s, &sw) && parse_next_int(&s, &ix) && parse_next_int(&s, &iy)) {
				while (*s == ' ' || *s == '\t') s++;
				if (*s == '\0' && (sw == 0 || sw == 1) && (ix == 0 || ix == 1) && (iy == 0 || iy == 1)) {
					out->kind = WUJI_CMD_SET_AXES;
					out->arg0 = sw;
					out->arg1 = ix;
					out->arg2 = iy;
					return true;
				}
			}
			out->kind = WUJI_CMD_INVALID;
			return true;
		}
		/* p <phase_us> (0..99999; >=20000 disables TE sync) */
		if ((buf[0] == 'p' || buf[0] == 'P') && (buf[1] == ' ' || buf[1] == '\t')) {
			const char *s = buf + 1;
			int32_t ph = -1;
			if (parse_next_int(&s, &ph)) {
				while (*s == ' ' || *s == '\t') s++;
				if (*s == '\0' && ph >= 0 && ph <= 99999) {
					out->kind = WUJI_CMD_SET_TE_PHASE;
					out->arg0 = ph;
					return true;
				}
			}
			out->kind = WUJI_CMD_INVALID;
			return true;
		}
		/* bl <0..4095>: RM693A0 AMOLED DSI0 DCS 0x51 brightness */
		if ((buf[0] == 'b' || buf[0] == 'B') && (buf[1] == 'l' || buf[1] == 'L') &&
		    (buf[2] == ' ' || buf[2] == '\t')) {
			const char *s = buf + 2;
			int32_t lvl = -1;
			if (parse_next_int(&s, &lvl)) {
				while (*s == ' ' || *s == '\t') s++;
				if (*s == '\0' && lvl >= 0 && lvl <= 4095) {
					out->kind = WUJI_CMD_SET_BACKLIGHT;
					out->arg0 = lvl;
					return true;
				}
			}
			out->kind = WUJI_CMD_INVALID;
			return true;
		}
		/* hw: read-only SM8850 full-subsystem probe */
		if (n == 5U && (buf[0] == 'p' || buf[0] == 'P') && (buf[1] == 'r' || buf[1] == 'R') && (buf[2] == 'o' || buf[2] == 'O') && (buf[3] == 'b' || buf[3] == 'B') && (buf[4] == 'e' || buf[4] == 'E')) {
			out->kind = WUJI_CMD_HW_PROBE;
			return true;
		}
		/* f or f <0|1|2>: pure CPU/SCMI diagnostics & live governor mode */
		if (n == 1U && (buf[0] == 'f' || buf[0] == 'F')) {
			out->kind = WUJI_CMD_CPUFREQ;
			out->arg0 = -1;
			return true;
		}
		if ((buf[0] == 'f' || buf[0] == 'F') && (buf[1] == ' ' || buf[1] == '\t')) {
			const char *s = buf + 1;
			int32_t md = -1;
			if (parse_next_int(&s, &md)) {
				while (*s == ' ' || *s == '\t') s++;
				if (*s == '\0' && md >= 0 && md <= 2) {
					out->kind = WUJI_CMD_CPUFREQ;
					out->arg0 = md;
					return true;
				}
			}
			out->kind = WUJI_CMD_INVALID;
			return true;
		}
		/* disp: pure software display/format/TE diagnostics (no DPU MMIO) */
		if (n == 4U && (buf[0] == 'd' || buf[0] == 'D') && (buf[1] == 'i' || buf[1] == 'I') &&
		    (buf[2] == 's' || buf[2] == 'S') && (buf[3] == 'p' || buf[3] == 'P')) {
			out->kind = WUJI_CMD_DISP_DIAG;
			return true;
		}
		/* log: dump sticky 16 KiB early-boot wuji: driver log */
		if (n == 3U && (buf[0] == 'l' || buf[0] == 'L') && (buf[1] == 'o' || buf[1] == 'O') &&
		    (buf[2] == 'g' || buf[2] == 'G')) {
			out->kind = WUJI_CMD_BOOT_LOG;
			return true;
		}
		/* edge <0..100>: live-tune bottom FromEdgeTip pixel height (0 disables bottom edge intercept) */
		if (n >= 6U && (buf[0] == 'e' || buf[0] == 'E') && (buf[1] == 'd' || buf[1] == 'D') &&
		    (buf[2] == 'g' || buf[2] == 'G') && (buf[3] == 'e' || buf[3] == 'E') &&
		    (buf[4] == ' ' || buf[4] == '\t')) {
			const char *s = buf + 4;
			int32_t px = -1;
			if (parse_next_int(&s, &px)) {
				while (*s == ' ' || *s == '\t') s++;
				if (*s == '\0' && px >= 0 && px <= 100) {
					out->kind = WUJI_CMD_SET_EDGE;
					out->arg0 = px;
					return true;
				}
			}
			out->kind = WUJI_CMD_INVALID;
			return true;
		}
		/* wifi / 'wifi 0' / 'wifi 1': WCN7860 Stage 1 status, quiesce, or PCIe0 bring-up */
		if (n == 4U && (buf[0] == 'w' || buf[0] == 'W') && (buf[1] == 'i' || buf[1] == 'I') &&
		    (buf[2] == 'f' || buf[2] == 'F') && (buf[3] == 'i' || buf[3] == 'I')) {
			out->kind = WUJI_CMD_WIFI;
			out->arg0 = -1;
			return true;
		}
		if (n >= 6U && (buf[0] == 'w' || buf[0] == 'W') && (buf[1] == 'i' || buf[1] == 'I') &&
		    (buf[2] == 'f' || buf[2] == 'F') && (buf[3] == 'i' || buf[3] == 'I') &&
		    (buf[4] == ' ' || buf[4] == '\t')) {
			const char *s = buf + 4;
			while (*s == ' ' || *s == '\t') s++;
			if ((s[0] == 's' || s[0] == 'S') && (s[1] == 'c' || s[1] == 'C') &&
			    (s[2] == 'a' || s[2] == 'A') && (s[3] == 'n' || s[3] == 'N') && s[4] == '\0') {
				out->kind = WUJI_CMD_WIFI;
				out->arg0 = 10;
				return true;
			}
			int32_t act = -1;
			if (parse_next_int(&s, &act)) {
				while (*s == ' ' || *s == '\t') s++;
				if (*s == '\0' && (act >= 0 && act <= 3)) {
					out->kind = WUJI_CMD_WIFI;
					out->arg0 = act;
					return true;
				}
			}
			out->kind = WUJI_CMD_INVALID;
			return true;
		}
		/* bt / 'bt <0|1|2|3|scan|status>': WCN7860 Brahma Bluetooth bring-up & diag */
		if (n == 2U && (buf[0] == 'b' || buf[0] == 'B') && (buf[1] == 't' || buf[1] == 'T')) {
			out->kind = WUJI_CMD_BT;
			out->arg0 = -1;
			return true;
		}
		if (n >= 4U && (buf[0] == 'b' || buf[0] == 'B') && (buf[1] == 't' || buf[1] == 'T') &&
		    (buf[2] == ' ' || buf[2] == '\t')) {
			const char *s = buf + 2;
			while (*s == ' ' || *s == '\t') s++;
			if ((s[0] == 's' || s[0] == 'S') && (s[1] == 'c' || s[1] == 'C') &&
			    (s[2] == 'a' || s[2] == 'A') && (s[3] == 'n' || s[3] == 'N') && s[4] == '\0') {
				out->kind = WUJI_CMD_BT;
				out->arg0 = 10;
				return true;
			}
			if ((s[0] == 's' || s[0] == 'S') && (s[1] == 't' || s[1] == 'T') &&
			    (s[2] == 'a' || s[2] == 'A') && (s[3] == 't' || s[3] == 'T') &&
			    (s[4] == 'u' || s[4] == 'U') && (s[5] == 's' || s[5] == 'S') && s[6] == '\0') {
				out->kind = WUJI_CMD_BT;
				out->arg0 = -1;
				return true;
			}
			int32_t act = -1;
			if (parse_next_int(&s, &act)) {
				while (*s == ' ' || *s == '\t') s++;
				if (*s == '\0' && (act >= 0 && act <= 3)) {
					out->kind = WUJI_CMD_BT;
					out->arg0 = act;
					return true;
				}
			}
			out->kind = WUJI_CMD_INVALID;
			return true;
		}
		/* r: Goodix register dump (line-buffered so 'rot' can share leading r) */
		if (n == 1U && (buf[0] == 'r' || buf[0] == 'R')) {
			out->kind = WUJI_CMD_REGS;
			return true;
		}
		/* vib or 'vib <arg>': dual AW8693x haptics status / trigger / selftest */
		if (n >= 3U && (buf[0] == 'v' || buf[0] == 'V') && (buf[1] == 'i' || buf[1] == 'I') &&
		    (buf[2] == 'b' || buf[2] == 'B') && (n == 3U || buf[3] == ' ' || buf[3] == '\t')) {
			out->kind = WUJI_CMD_VIB;
			out->text[0] = '\0';
			if (n > 3U) {
				const char *s = buf + 3;
				while (*s == ' ' || *s == '\t') s++;
				size_t k = 0U;
				while (s[k] != '\0' && k + 1U < sizeof(out->text)) {
					out->text[k] = s[k];
					k++;
				}
				out->text[k] = '\0';
			}
			return true;
		}
		/* audio / aud or 'audio <arg>': dual AW88480 SmartPA + AudioReach GPR diagnostics */
		if ((n >= 5U && (buf[0] == 'a' || buf[0] == 'A') && (buf[1] == 'u' || buf[1] == 'U') &&
		     (buf[2] == 'd' || buf[2] == 'D') && (buf[3] == 'i' || buf[3] == 'I') &&
		     (buf[4] == 'o' || buf[4] == 'O') && (n == 5U || buf[5] == ' ' || buf[5] == '\t')) ||
		    (n >= 3U && (buf[0] == 'a' || buf[0] == 'A') && (buf[1] == 'u' || buf[1] == 'U') &&
		     (buf[2] == 'd' || buf[2] == 'D') && (n == 3U || buf[3] == ' ' || buf[3] == '\t'))) {
			size_t plen = ((buf[3] == 'i' || buf[3] == 'I') ? 5U : 3U);
			out->kind = WUJI_CMD_AUDIO;
			out->text[0] = '\0';
			if (n > plen) {
				const char *s = buf + plen;
				while (*s == ' ' || *s == '\t') s++;
				size_t k = 0U;
				while (s[k] != '\0' && k + 1U < sizeof(out->text)) {
					out->text[k] = s[k];
					k++;
				}
				out->text[k] = '\0';
			}
			return true;
		}
		/* rot/ori / 'rot <0|1|2|3|off|live|auto>': immediate landscape/portrait rotation control */
		if (n >= 3U &&
		    (((buf[0] == 'r' || buf[0] == 'R') && (buf[1] == 'o' || buf[1] == 'O') && (buf[2] == 't' || buf[2] == 'T')) ||
		     ((buf[0] == 'o' || buf[0] == 'O') && (buf[1] == 'r' || buf[1] == 'R') && (buf[2] == 'i' || buf[2] == 'I'))) &&
		    (n == 3U || buf[3] == ' ' || buf[3] == '\t')) {
			if (n == 3U) {
				out->kind = WUJI_CMD_ROT;
				out->arg0 = -2;
				return true;
			}
			const char *s = buf + 3;
			while (*s == ' ' || *s == '\t') s++;
			if ((s[0] == 'o' || s[0] == 'O') && (s[1] == 'f' || s[1] == 'F') &&
			    (s[2] == 'f' || s[2] == 'F') && s[3] == '\0') {
				out->kind = WUJI_CMD_ROT;
				out->arg0 = -1;
				return true;
			}
			if (((s[0] == 'l' || s[0] == 'L') && (s[1] == 'i' || s[1] == 'I') &&
			     (s[2] == 'v' || s[2] == 'V') && (s[3] == 'e' || s[3] == 'E') && s[4] == '\0') ||
			    ((s[0] == 'a' || s[0] == 'A') && (s[1] == 'u' || s[1] == 'U') &&
			     (s[2] == 't' || s[2] == 'T') && (s[3] == 'o' || s[3] == 'O') && s[4] == '\0')) {
				out->kind = WUJI_CMD_ROT;
				out->arg0 = 10; /* resume live ST LSM6DSV rotation */
				return true;
			}
			int32_t ori = -2;
			if (parse_next_int(&s, &ori)) {
				while (*s == ' ' || *s == '\t') s++;
				if (*s == '\0' && ori >= 0 && ori <= 3) {
					out->kind = WUJI_CMD_ROT;
					out->arg0 = ori;
					return true;
				}
			}
			out->kind = WUJI_CMD_INVALID;
			return true;
		}
		/* adsp: Hexagon ADSP PAS + SMP2P + GLINK status */
		if (n == 4U && (buf[0] == 'a' || buf[0] == 'A') && (buf[1] == 'd' || buf[1] == 'D') &&
		    (buf[2] == 's' || buf[2] == 'S') && (buf[3] == 'p' || buf[3] == 'P')) {
			out->kind = WUJI_CMD_ADSP;
			return true;
		}
		/* imu / sns / 'imu axis <hex>' / 'sns axis <hex>': Sensor Hub & LSM6DSV IMU diagnostics */
		if (n >= 3U &&
		    (((buf[0] == 'i' || buf[0] == 'I') && (buf[1] == 'm' || buf[1] == 'M') && (buf[2] == 'u' || buf[2] == 'U')) ||
		     ((buf[0] == 's' || buf[0] == 'S') && (buf[1] == 'n' || buf[1] == 'N') && (buf[2] == 's' || buf[2] == 'S'))) &&
		    (n == 3U || buf[3] == ' ' || buf[3] == '\t')) {
			if (n == 3U) {
				out->kind = WUJI_CMD_IMU;
				out->arg0 = -1;
				return true;
			}
			const char *s = buf + 3;
			while (*s == ' ' || *s == '\t') s++;
			if ((s[0] == 'a' || s[0] == 'A') && (s[1] == 'x' || s[1] == 'X') &&
			    (s[2] == 'i' || s[2] == 'I') && (s[3] == 's' || s[3] == 'S') &&
			    (s[4] == ' ' || s[4] == '\t')) {
				s += 4;
				while (*s == ' ' || *s == '\t') s++;
				if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
				int32_t mask = 0;
				bool any = false;
				while (*s != '\0' && *s != ' ' && *s != '\t') {
					int d = -1;
					if (*s >= '0' && *s <= '9') d = *s - '0';
					else if (*s >= 'a' && *s <= 'f') d = 10 + (*s - 'a');
					else if (*s >= 'A' && *s <= 'F') d = 10 + (*s - 'A');
					else { any = false; break; }
					mask = (mask << 4) | d;
					if (mask > 0x1F) { any = false; break; }
					any = true;
					s++;
				}
				while (*s == ' ' || *s == '\t') s++;
				if (any && *s == '\0') {
					out->kind = WUJI_CMD_IMU;
					out->arg0 = mask;
					return true;
				}
			}
			out->kind = WUJI_CMD_INVALID;
			return true;
		}
		out->kind = WUJI_CMD_INVALID;
		return true;
	}

	/* Handle backspace */
	if (ch == 0x08 || ch == 0x7F) {
		if (p->len > 0U) p->len--;
		return false;
	}
	if ((uint8_t)ch >= 0x20U && (uint8_t)ch < 0x7FU) {
		if (p->len < 47U) {
			p->line[p->len++] = ch;
		} else {
			p->overflow = 1U;
		}
	}
	return false;
}
