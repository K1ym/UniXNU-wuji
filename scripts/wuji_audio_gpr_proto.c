/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) AudioReach GPR v2,
 * Primary MI2S RX SD1 APM/PRM Builders, Apps-SMMU Bypass Planner,
 * DMA Ring Math, and Fixed-Point 750 Hz Tone Generator.
 */
#include "wuji_audio_gpr_proto.h"

#include <string.h>

/* --- Internal Little-Endian Wire Helpers --- */
static void
put32_le(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)((v >> 8) & 0xFFU);
	p[2] = (uint8_t)((v >> 16) & 0xFFU);
	p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static uint32_t
get32_le(const uint8_t *p)
{
	return (uint32_t)p[0] |
	       ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

/* =========================================================================
 * 1. GPR v2 Codec & SPF Readiness State Machine
 * ========================================================================= */

uint32_t
wuji_gpr_encode(uint8_t *out, uint32_t capacity,
                const struct wuji_gpr_packet *p,
                const void *payload, uint32_t payload_bytes)
{
	if (!out || !p) {
		return 0U;
	}
	if (payload_bytes > WUJI_GPR_MAX_PACKET - WUJI_GPR_HEADER_BYTES ||
	    (payload_bytes != 0U && !payload)) {
		return 0U;
	}
	uint32_t size = WUJI_GPR_HEADER_BYTES + payload_bytes;
	if (size > capacity) {
		return 0U;
	}
	/* Word 0: version [3:0], header size in 32-bit words [7:4], packet size in bytes [31:8] */
	put32_le(out + 0U, (WUJI_GPR_VERSION & 0xFU) |
	                   ((WUJI_GPR_HEADER_BYTES / 4U) << 4) |
	                   (size << 8));
	/* Word 1: dst_domain [7:0], src_domain [15:8] */
	put32_le(out + 4U, (p->dst_domain & 0xFFU) | ((p->src_domain & 0xFFU) << 8));
	put32_le(out + 8U, p->src_port);
	put32_le(out + 12U, p->dst_port);
	put32_le(out + 16U, p->token);
	put32_le(out + 20U, p->opcode);
	if (payload_bytes != 0U) {
		memcpy(out + WUJI_GPR_HEADER_BYTES, payload, payload_bytes);
	}
	return size;
}

int
wuji_gpr_decode(const uint8_t *in, uint32_t length, struct wuji_gpr_packet *p)
{
	if (!in || !p || length < WUJI_GPR_HEADER_BYTES) {
		return WUJI_GPR_SHORT;
	}
	uint32_t w0 = get32_le(in + 0U);
	uint32_t w1 = get32_le(in + 4U);
	p->version      = w0 & 0xFU;
	p->header_bytes = ((w0 >> 4) & 0xFU) * 4U;
	p->size         = w0 >> 8;
	if (p->version != WUJI_GPR_VERSION) {
		return WUJI_GPR_BAD_VERSION;
	}
	if (p->header_bytes < WUJI_GPR_HEADER_BYTES) {
		return WUJI_GPR_BAD_HEADER;
	}
	if (p->size < p->header_bytes || p->size > length) {
		return WUJI_GPR_BAD_SIZE;
	}
	p->dst_domain    = w1 & 0xFFU;
	p->src_domain    = (w1 >> 8) & 0xFFU;
	p->src_port      = get32_le(in + 8U);
	p->dst_port      = get32_le(in + 12U);
	p->token         = get32_le(in + 16U);
	p->opcode        = get32_le(in + 20U);
	p->payload       = in + p->header_bytes;
	p->payload_bytes = p->size - p->header_bytes;
	return WUJI_GPR_OK;
}

int
wuji_gpr_basic_result(const struct wuji_gpr_packet *p,
                      uint32_t *opcode_out, uint32_t *status_out)
{
	if (!p || !opcode_out || !status_out) {
		return -1;
	}
	if (p->opcode != WUJI_GPR_OP_BASIC_RESULT || p->payload_bytes < 8U) {
		return -1;
	}
	*opcode_out = get32_le(p->payload + 0U);
	*status_out = get32_le(p->payload + 4U);
	return 0;
}

void
wuji_gpr_spf_init(struct wuji_gpr_spf_probe *s, uint32_t port, uint32_t max_queries)
{
	if (!s) {
		return;
	}
	memset(s, 0, sizeof(*s));
	s->port        = port;
	s->max_queries = max_queries;
	s->state       = WUJI_SPF_IDLE;
}

uint32_t
wuji_gpr_spf_next(struct wuji_gpr_spf_probe *s, uint8_t out[WUJI_GPR_HEADER_BYTES])
{
	if (!s || !out || s->state != WUJI_SPF_IDLE || s->queries >= s->max_queries) {
		return 0U;
	}
	struct wuji_gpr_packet p;
	memset(&p, 0, sizeof(p));
	p.dst_domain = WUJI_GPR_DOMAIN_ADSP;
	p.src_domain = WUJI_GPR_DOMAIN_APPS;
	p.src_port   = s->port;
	p.dst_port   = WUJI_GPR_PORT_APM;
	p.token      = ++s->token;
	p.opcode     = WUJI_GPR_OP_APM_GET_SPF_STATE;
	s->queries++;
	s->state = WUJI_SPF_WAITING;
	return wuji_gpr_encode(out, WUJI_GPR_HEADER_BYTES, &p, NULL, 0U);
}

static int
spf_retry_or_stop(struct wuji_gpr_spf_probe *s)
{
	if (s->queries >= s->max_queries) {
		s->state = WUJI_SPF_GAVE_UP;
		return WUJI_SPF_EV_DONE;
	}
	s->state = WUJI_SPF_IDLE;
	return WUJI_SPF_EV_NOT_READY;
}

int
wuji_gpr_spf_receive(struct wuji_gpr_spf_probe *s, const uint8_t *data, uint32_t length)
{
	if (!s) {
		return WUJI_SPF_EV_IGNORED;
	}
	struct wuji_gpr_packet p;
	if (wuji_gpr_decode(data, length, &p) != WUJI_GPR_OK ||
	    p.dst_port != s->port || p.src_domain != WUJI_GPR_DOMAIN_ADSP) {
		s->ignored++;
		return WUJI_SPF_EV_IGNORED;
	}
	s->last_opcode = p.opcode;
	if (s->state != WUJI_SPF_WAITING || p.token != s->token) {
		s->ignored++;
		return WUJI_SPF_EV_IGNORED;
	}
	if (p.opcode == WUJI_GPR_OP_APM_SPF_STATE && p.payload_bytes >= 4U) {
		s->answers++;
		s->last_status = get32_le(p.payload);
		if (s->last_status == 1U) {
			s->state = WUJI_SPF_READY;
			return WUJI_SPF_EV_READY;
		}
		return spf_retry_or_stop(s);
	}
	uint32_t op = 0U, status = 0U;
	if (wuji_gpr_basic_result(&p, &op, &status) == 0 &&
	    op == WUJI_GPR_OP_APM_GET_SPF_STATE) {
		s->errors++;
		s->last_status = status;
		(void)spf_retry_or_stop(s);
		return WUJI_SPF_EV_ERROR;
	}
	s->ignored++;
	return WUJI_SPF_EV_IGNORED;
}

int
wuji_gpr_spf_timeout(struct wuji_gpr_spf_probe *s)
{
	if (!s || s->state != WUJI_SPF_WAITING) {
		return WUJI_SPF_EV_IGNORED;
	}
	s->timeouts++;
	return (spf_retry_or_stop(s) == WUJI_SPF_EV_DONE) ? WUJI_SPF_EV_DONE : WUJI_SPF_EV_IGNORED;
}

/* =========================================================================
 * 2. AudioReach APM & PRM Packet Builders (Wuji Primary MI2S RX SD1)
 * ========================================================================= */

#define AR_PARAM_HEADER           16U
#define AR_CMD_HEADER             16U
#define AR_PARAM_CONTAINER_CFG    0x08001000U
#define AR_PARAM_SG_CFG           0x08001001U
#define AR_PARAM_MODULE_LIST      0x08001002U
#define AR_PARAM_MODULE_PROP      0x08001003U
#define AR_PARAM_MODULE_CONN      0x08001004U
#define AR_PARAM_SG_LIST          0x08001005U
#define AR_PARAM_PCM_OUTPUT       0x08001008U
#define AR_PARAM_MEDIA_FORMAT     0x0800100CU
#define AR_PROP_SG_PERF           0x0800100EU
#define AR_PROP_SG_DIRECTION      0x0800100FU
#define AR_PROP_SG_SCENARIO       0x08001010U
#define AR_PROP_CONT_CAPS         0x08001011U
#define AR_PROP_CONT_POS          0x08001012U
#define AR_PROP_CONT_STACK        0x08001013U
#define AR_PROP_CONT_DOMAIN       0x08001014U
#define AR_PROP_PORT_INFO         0x08001015U
#define AR_PARAM_HW_EP_MF         0x08001017U
#define AR_PARAM_FRAME_FACTOR     0x08001018U
#define AR_PARAM_I2S_INTF         0x08001019U
#define AR_PARAM_PRM_CLK_CFG      0x0800102CU
#define AR_CONTAINER_GC           0x0B001001U
#define AR_MEDIA_PCM              0x09001000U
#define AR_PERF_LOW_LATENCY       2U
#define AR_DIR_TX                 1U
#define AR_DIR_RX                 2U
#define AR_SCENARIO_PLAYBACK      1U
#define AR_POS_STREAM             1U
#define AR_DOMAIN_ADSP            2U
#define AR_STACK_BYTES            8192U
#define AR_OUT_PORT               1U
#define AR_IN_PORT                2U
#define AR_INTERLEAVED            1U
#define AR_DEINTERLEAVED_UNPACKED 3U

struct ar_writer {
	uint8_t *p;
	uint32_t n;
	uint32_t cap;
	int      bad;
};

static uint32_t
align8(uint32_t v)
{
	return (v + 7U) & ~7U;
}

static void
w_put8(struct ar_writer *w, uint32_t v)
{
	if (w->bad || w->n + 1U > w->cap) {
		w->bad = 1;
		return;
	}
	w->p[w->n++] = (uint8_t)(v & 0xFFU);
}

static void
w_put16(struct ar_writer *w, uint32_t v)
{
	w_put8(w, v);
	w_put8(w, v >> 8);
}

static void
w_put32(struct ar_writer *w, uint32_t v)
{
	w_put16(w, v);
	w_put16(w, v >> 16);
}

static void
w_pad_to(struct ar_writer *w, uint32_t end)
{
	while (!w->bad && w->n < end) {
		w_put8(w, 0U);
	}
}

static void
w_set32(struct ar_writer *w, uint32_t at, uint32_t v)
{
	if (!w->bad && at + 4U <= w->n) {
		put32_le(w->p + at, v);
	}
}

static void
w_begin(struct ar_writer *w, uint8_t *out, uint32_t capacity,
        uint32_t port, uint32_t dst, uint32_t token, uint32_t opcode)
{
	w->p   = out;
	w->n   = 0U;
	w->cap = (capacity < WUJI_GPR_MAX_PACKET) ? capacity : WUJI_GPR_MAX_PACKET;
	w->bad = (out == NULL) ? 1 : 0;
	w_put32(w, 0U);
	w_put32(w, (WUJI_GPR_DOMAIN_ADSP & 0xFFU) | ((WUJI_GPR_DOMAIN_APPS & 0xFFU) << 8));
	w_put32(w, port);
	w_put32(w, dst);
	w_put32(w, token);
	w_put32(w, opcode);
}

static uint32_t
w_finish(struct ar_writer *w)
{
	if (w->bad || w->n < WUJI_GPR_HEADER_BYTES) {
		return 0U;
	}
	w_set32(w, 0U, (WUJI_GPR_VERSION & 0xFU) |
	               ((WUJI_GPR_HEADER_BYTES / 4U) << 4) |
	               (w->n << 8));
	return w->n;
}

static uint32_t
w_cmd_start(struct ar_writer *w)
{
	uint32_t at = w->n;
	w_put32(w, 0U);
	w_put32(w, 0U);
	w_put32(w, 0U);
	w_put32(w, 0U);
	return at;
}

static void
w_cmd_end(struct ar_writer *w, uint32_t at)
{
	if (!w->bad && w->n >= at + AR_CMD_HEADER) {
		w_set32(w, at + 12U, w->n - at - AR_CMD_HEADER);
	}
}

static uint32_t
w_param_begin(struct ar_writer *w, uint32_t iid, uint32_t param_id)
{
	uint32_t at = w->n;
	w_put32(w, iid);
	w_put32(w, param_id);
	w_put32(w, 0U);
	w_put32(w, 0U);
	return at;
}

static void
w_param_end(struct ar_writer *w, uint32_t at)
{
	w_pad_to(w, at + align8(w->n - at));
	if (!w->bad && w->n >= at + AR_PARAM_HEADER) {
		w_set32(w, at + 8U, w->n - at - AR_PARAM_HEADER);
	}
}

static bool
fmt_valid(const struct wuji_ar_format *f)
{
	if (!f) {
		return false;
	}
	if (f->rate < 8000U || f->rate > 192000U) {
		return false;
	}
	if (f->bits != 16U && f->bits != 24U && f->bits != 32U) {
		return false;
	}
	if (f->channels == 0U || f->channels > 8U) {
		return false;
	}
	return true;
}

static void
w_channel_map(struct ar_writer *w, uint32_t channels)
{
	for (uint32_t i = 0U; i < channels; ++i) {
		w_put8(w, i + 1U); /* FL=1, FR=2 */
	}
}

struct ar_sg_spec   { uint32_t id, perf, direction, scenario; };
struct ar_cont_spec { uint32_t id, position; };
struct ar_mod_spec  { uint32_t module, iid, inputs, outputs; };
struct ar_link_spec { uint32_t from, to; };

static uint32_t
ar_build_graph_open(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token,
                    const struct ar_sg_spec *sg, const struct ar_cont_spec *c,
                    const struct ar_mod_spec *mods, uint32_t num_mods,
                    const struct ar_link_spec *links, uint32_t num_links)
{
	struct ar_writer w;
	w_begin(&w, out, capacity, port, WUJI_AR_APM_IID, token, WUJI_AR_OP_GRAPH_OPEN);
	uint32_t cmd = w_cmd_start(&w);

	uint32_t at = w_param_begin(&w, WUJI_AR_APM_IID, AR_PARAM_SG_CFG);
	w_put32(&w, 1U);
	w_put32(&w, sg->id); w_put32(&w, 3U);
	w_put32(&w, AR_PROP_SG_PERF);      w_put32(&w, 4U); w_put32(&w, sg->perf);
	w_put32(&w, AR_PROP_SG_DIRECTION); w_put32(&w, 4U); w_put32(&w, sg->direction);
	w_put32(&w, AR_PROP_SG_SCENARIO);  w_put32(&w, 4U); w_put32(&w, sg->scenario);
	w_param_end(&w, at);

	at = w_param_begin(&w, WUJI_AR_APM_IID, AR_PARAM_CONTAINER_CFG);
	w_put32(&w, 1U);
	w_put32(&w, c->id); w_put32(&w, 4U);
	w_put32(&w, AR_PROP_CONT_CAPS);   w_put32(&w, 8U); w_put32(&w, 1U); w_put32(&w, AR_CONTAINER_GC);
	w_put32(&w, AR_PROP_CONT_POS);    w_put32(&w, 4U); w_put32(&w, c->position);
	w_put32(&w, AR_PROP_CONT_STACK);  w_put32(&w, 4U); w_put32(&w, AR_STACK_BYTES);
	w_put32(&w, AR_PROP_CONT_DOMAIN); w_put32(&w, 4U); w_put32(&w, AR_DOMAIN_ADSP);
	w_param_end(&w, at);

	at = w_param_begin(&w, WUJI_AR_APM_IID, AR_PARAM_MODULE_LIST);
	w_put32(&w, 1U);
	w_put32(&w, sg->id); w_put32(&w, c->id); w_put32(&w, num_mods);
	for (uint32_t i = 0U; i < num_mods; ++i) {
		w_put32(&w, mods[i].module);
		w_put32(&w, mods[i].iid);
	}
	w_param_end(&w, at);

	at = w_param_begin(&w, WUJI_AR_APM_IID, AR_PARAM_MODULE_PROP);
	w_put32(&w, num_mods);
	for (uint32_t i = 0U; i < num_mods; ++i) {
		w_put32(&w, mods[i].iid); w_put32(&w, 1U);
		w_put32(&w, AR_PROP_PORT_INFO); w_put32(&w, 8U);
		w_put32(&w, mods[i].inputs); w_put32(&w, mods[i].outputs);
	}
	w_param_end(&w, at);

	at = w_param_begin(&w, WUJI_AR_APM_IID, AR_PARAM_MODULE_CONN);
	w_put32(&w, num_links);
	for (uint32_t i = 0U; i < num_links; ++i) {
		w_put32(&w, links[i].from); w_put32(&w, AR_OUT_PORT);
		w_put32(&w, links[i].to);   w_put32(&w, AR_IN_PORT);
	}
	w_param_end(&w, at);

	w_cmd_end(&w, cmd);
	return w_finish(&w);
}

uint32_t
wuji_ar_open_speaker_device(uint8_t *out, uint32_t capacity,
                            uint32_t port, uint32_t token)
{
	static const struct ar_sg_spec   sg = { WUJI_AR_SG_SPEAKER, AR_PERF_LOW_LATENCY, AR_DIR_TX, AR_SCENARIO_PLAYBACK };
	static const struct ar_cont_spec c  = { WUJI_AR_SG_SPEAKER, AR_POS_STREAM };
	static const struct ar_mod_spec  m[] = {
		{ WUJI_AR_MOD_I2S_SINK, WUJI_AR_IID_SPEAKER_I2S, 1U, 0U },
	};
	return ar_build_graph_open(out, capacity, port, token, &sg, &c, m, 1U, NULL, 0U);
}

uint32_t
wuji_ar_config_speaker_device(uint8_t *out, uint32_t capacity,
                              uint32_t port, uint32_t token,
                              const struct wuji_ar_format *hw_fmt)
{
	if (!fmt_valid(hw_fmt)) {
		return 0U;
	}
	struct ar_writer w;
	w_begin(&w, out, capacity, port, WUJI_AR_APM_IID, token, WUJI_AR_OP_SET_CFG);
	uint32_t cmd = w_cmd_start(&w);

	/* Verified Wuji Primary MI2S RX SD1: lpaif=0, intf=0 (PRIMARY), sd_line=2 (SD1), ws_src=1 */
	uint32_t at = w_param_begin(&w, WUJI_AR_IID_SPEAKER_I2S, AR_PARAM_I2S_INTF);
	w_put32(&w, WUJI_AR_LPAIF_TYPE_LPAIF);
	w_put32(&w, WUJI_AR_I2S_INTF_PRIMARY);
	w_put16(&w, WUJI_AR_I2S_SD_LINE_SD1);
	w_put16(&w, WUJI_AR_WS_SRC_INTERNAL);
	w_param_end(&w, at);

	/* Hardware endpoint media format (48 kHz, 32-bit slot width, 2 ch, FIXED_POINT=1) */
	at = w_param_begin(&w, WUJI_AR_IID_SPEAKER_I2S, AR_PARAM_HW_EP_MF);
	w_put32(&w, hw_fmt->rate);
	w_put16(&w, hw_fmt->bits);
	w_put16(&w, hw_fmt->channels);
	w_put32(&w, 1U); /* DATA_FORMAT_FIXED_POINT */
	w_param_end(&w, at);

	at = w_param_begin(&w, WUJI_AR_IID_SPEAKER_I2S, AR_PARAM_FRAME_FACTOR);
	w_put32(&w, 1U);
	w_param_end(&w, at);

	w_cmd_end(&w, cmd);
	return w_finish(&w);
}

uint32_t
wuji_ar_open_playback_stream(uint8_t *out, uint32_t capacity,
                             uint32_t port, uint32_t token)
{
	static const struct ar_sg_spec   sg = { WUJI_AR_SG_PLAY, AR_PERF_LOW_LATENCY, AR_DIR_RX, AR_SCENARIO_PLAYBACK };
	static const struct ar_cont_spec c  = { WUJI_AR_SG_PLAY, AR_POS_STREAM };
	static const struct ar_mod_spec  m[] = {
		{ WUJI_AR_MOD_WR_SHMEM, WUJI_AR_IID_PLAY_SHMEM, 0U, 1U },
		{ WUJI_AR_MOD_PCM_DEC,  WUJI_AR_IID_PLAY_DEC,   1U, 1U },
		{ WUJI_AR_MOD_PCM_CNV,  WUJI_AR_IID_PLAY_CNV,   1U, 1U },
	};
	static const struct ar_link_spec l[] = {
		{ WUJI_AR_IID_PLAY_SHMEM, WUJI_AR_IID_PLAY_DEC },
		{ WUJI_AR_IID_PLAY_DEC,   WUJI_AR_IID_PLAY_CNV },
		{ WUJI_AR_IID_PLAY_CNV,   WUJI_AR_IID_SPEAKER_I2S },
	};
	return ar_build_graph_open(out, capacity, port, token, &sg, &c, m, 3U, l, 3U);
}

static void
w_pcm_output(struct ar_writer *w, uint32_t iid,
             const struct wuji_ar_format *f, uint32_t interleaving)
{
	uint32_t at = w_param_begin(w, iid, AR_PARAM_PCM_OUTPUT);
	w_put32(w, 1U); /* DATA_FORMAT_FIXED_POINT */
	w_put32(w, AR_MEDIA_PCM);
	w_put32(w, (16U + f->channels + 3U) & ~3U);
	w_put16(w, f->bits);              /* bit_width */
	w_put16(w, 1U);                   /* LSB aligned */
	w_put16(w, f->bits);              /* bits_per_sample */
	w_put16(w, (uint32_t)f->bits - 1U); /* q_factor (15, 23, or 31) */
	w_put16(w, 1U);                   /* little-endian */
	w_put16(w, interleaving);
	w_put16(w, 0U);                   /* reserved */
	w_put16(w, f->channels);
	w_channel_map(w, f->channels);
	w_param_end(w, at);
}

uint32_t
wuji_ar_config_playback_stream(uint8_t *out, uint32_t capacity,
                               uint32_t port, uint32_t token,
                               const struct wuji_ar_format *dec_fmt,
                               const struct wuji_ar_format *cnv_fmt)
{
	if (!fmt_valid(dec_fmt) || !fmt_valid(cnv_fmt)) {
		return 0U;
	}
	struct ar_writer w;
	w_begin(&w, out, capacity, port, WUJI_AR_APM_IID, token, WUJI_AR_OP_SET_CFG);
	uint32_t cmd = w_cmd_start(&w);
	w_pcm_output(&w, WUJI_AR_IID_PLAY_DEC, dec_fmt, AR_INTERLEAVED);
	w_pcm_output(&w, WUJI_AR_IID_PLAY_CNV, cnv_fmt, AR_DEINTERLEAVED_UNPACKED);
	w_cmd_end(&w, cmd);
	return w_finish(&w);
}

uint32_t
wuji_ar_config_playback_shmem(uint8_t *out, uint32_t capacity,
                              uint32_t port, uint32_t token,
                              const struct wuji_ar_format *stream_fmt)
{
	if (!fmt_valid(stream_fmt)) {
		return 0U;
	}
	struct ar_writer w;
	w_begin(&w, out, capacity, port, WUJI_AR_IID_PLAY_SHMEM, token, WUJI_AR_OP_SET_CFG);
	uint32_t cmd = w_cmd_start(&w);
	uint32_t at = w_param_begin(&w, WUJI_AR_IID_PLAY_SHMEM, AR_PARAM_MEDIA_FORMAT);
	uint32_t body = align8(12U + 16U + stream_fmt->channels);
	w_put32(&w, 1U); /* DATA_FORMAT_FIXED_POINT */
	w_put32(&w, AR_MEDIA_PCM);
	w_put32(&w, body + AR_PARAM_HEADER - 12U);
	w_put32(&w, stream_fmt->rate);
	w_put16(&w, stream_fmt->bits);
	w_put16(&w, 1U); /* LSB aligned */
	w_put16(&w, stream_fmt->bits);
	w_put16(&w, (uint32_t)stream_fmt->bits - 1U);
	w_put16(&w, 1U); /* little-endian */
	w_put16(&w, stream_fmt->channels);
	w_channel_map(&w, stream_fmt->channels);
	w_param_end(&w, at);
	w_cmd_end(&w, cmd);
	return w_finish(&w);
}

uint32_t
wuji_ar_graph_command(uint8_t *out, uint32_t capacity,
                      uint32_t port, uint32_t token,
                      uint32_t opcode, uint32_t sg)
{
	struct ar_writer w;
	w_begin(&w, out, capacity, port, WUJI_AR_APM_IID, token, opcode);
	uint32_t cmd = w_cmd_start(&w);
	uint32_t at = w_param_begin(&w, WUJI_AR_APM_IID, AR_PARAM_SG_LIST);
	w_put32(&w, 1U);
	w_put32(&w, sg);
	w_param_end(&w, at);
	w_cmd_end(&w, cmd);
	return w_finish(&w);
}

uint32_t
wuji_ar_mem_map(uint8_t *out, uint32_t capacity,
                uint32_t port, uint32_t token,
                uint64_t dsp_addr, uint32_t bytes)
{
	if (bytes == 0U || bytes > (0xFFFFFFFFU - 4095U)) {
		return 0U;
	}
	struct ar_writer w;
	w_begin(&w, out, capacity, port, WUJI_AR_APM_IID, token, WUJI_AR_OP_MEM_MAP);
	/* Shared 8-byte-aligned 4 KiB pool (3), 1 region, flags=0 */
	w_put16(&w, 3U);
	w_put16(&w, 1U);
	w_put32(&w, 0U);
	w_put32(&w, (uint32_t)(dsp_addr & 0xFFFFFFFFULL));
	w_put32(&w, (uint32_t)(dsp_addr >> 32));
	w_put32(&w, (bytes + 4095U) & ~4095U);
	w_pad_to(&w, w.n + AR_CMD_HEADER);
	return w_finish(&w);
}

uint32_t
wuji_ar_mem_unmap(uint8_t *out, uint32_t capacity,
                  uint32_t port, uint32_t token, uint32_t handle)
{
	struct ar_writer w;
	w_begin(&w, out, capacity, port, WUJI_AR_APM_IID, token, WUJI_AR_OP_MEM_UNMAP);
	w_put32(&w, handle);
	w_pad_to(&w, w.n + AR_CMD_HEADER);
	return w_finish(&w);
}

uint32_t
wuji_ar_write(uint8_t *out, uint32_t capacity,
              uint32_t port, uint32_t token,
              uint64_t dsp_addr, uint32_t handle, uint32_t bytes)
{
	struct ar_writer w;
	w_begin(&w, out, capacity, port, WUJI_AR_IID_PLAY_SHMEM, token, WUJI_AR_OP_WRITE);
	w_put32(&w, (uint32_t)(dsp_addr & 0xFFFFFFFFULL));
	w_put32(&w, (uint32_t)(dsp_addr >> 32));
	w_put32(&w, handle);
	w_put32(&w, bytes);
	w_put32(&w, 0U); w_put32(&w, 0U); w_put32(&w, 0U); /* timestamp lo/hi, flags */
	w_put32(&w, 0U); w_put32(&w, 0U); w_put32(&w, 0U); w_put32(&w, 0U); /* no metadata */
	return w_finish(&w);
}

uint32_t
wuji_ar_prm_clock(uint8_t *out, uint32_t capacity,
                  uint32_t port, uint32_t token,
                  uint32_t clock_id, uint32_t hz, uint32_t attribute)
{
	struct ar_writer w;
	w_begin(&w, out, capacity, port, WUJI_AR_PRM_IID, token,
	        hz ? WUJI_AR_OP_PRM_REQUEST : WUJI_AR_OP_PRM_RELEASE);
	uint32_t cmd = w_cmd_start(&w);
	uint32_t at = w_param_begin(&w, WUJI_AR_PRM_IID, AR_PARAM_PRM_CLK_CFG);
	w_put32(&w, 1U);
	w_put32(&w, clock_id);
	if (hz != 0U) {
		w_put32(&w, hz);
		w_put32(&w, attribute);
		w_put32(&w, 0U); /* default clock root */
	}
	/* Exact size: PRM does not pad clock request parameters */
	w_set32(&w, at + 8U, w.n - at - AR_PARAM_HEADER);
	w_cmd_end(&w, cmd);
	return w_finish(&w);
}

int
wuji_ar_parse(const uint8_t *in, uint32_t length, struct wuji_ar_answer *a)
{
	if (!a) {
		return WUJI_AR_ANS_BAD;
	}
	memset(a, 0, sizeof(*a));
	struct wuji_gpr_packet p;
	if (wuji_gpr_decode(in, length, &p) != WUJI_GPR_OK) {
		return WUJI_AR_ANS_BAD;
	}
	a->opcode   = p.opcode;
	a->token    = p.token;
	a->src_port = p.src_port;
	const uint8_t *d = p.payload;

	switch (p.opcode) {
	case WUJI_GPR_OP_BASIC_RESULT:
		if (p.payload_bytes < 8U) return WUJI_AR_ANS_BAD;
		a->result_opcode = get32_le(d + 0U);
		a->status        = get32_le(d + 4U);
		return WUJI_AR_ANS_BASIC_RESULT;
	case WUJI_AR_OP_PRM_REQUEST_DONE:
	case WUJI_AR_OP_PRM_RELEASE_DONE:
		if (p.payload_bytes < 4U) return WUJI_AR_ANS_BAD;
		a->status = get32_le(d + ((p.payload_bytes >= 8U) ? 4U : 0U));
		return WUJI_AR_ANS_PRM_DONE;
	case WUJI_GPR_OP_APM_SPF_STATE:
		if (p.payload_bytes < 4U) return WUJI_AR_ANS_BAD;
		a->status = get32_le(d + 0U);
		return WUJI_AR_ANS_FRAMEWORK_STATE;
	case WUJI_AR_OP_MEM_MAP_DONE:
		if (p.payload_bytes < 4U) return WUJI_AR_ANS_BAD;
		a->handle = get32_le(d + 0U);
		return WUJI_AR_ANS_MAPPED;
	case WUJI_AR_OP_WRITE_DONE:
		if (p.payload_bytes < 16U) return WUJI_AR_ANS_BAD;
		a->address = (uint64_t)get32_le(d + 0U) | ((uint64_t)get32_le(d + 4U) << 32);
		a->handle  = get32_le(d + 8U);
		a->status  = get32_le(d + 12U);
		return WUJI_AR_ANS_WRITE_DONE;
	case WUJI_AR_OP_READ_DONE:
		if (p.payload_bytes < 20U) return WUJI_AR_ANS_BAD;
		a->status     = get32_le(d + 0U);
		a->address    = (uint64_t)get32_le(d + 4U) | ((uint64_t)get32_le(d + 8U) << 32);
		a->handle     = get32_le(d + 12U);
		a->data_bytes = get32_le(d + 16U);
		a->offset     = (p.payload_bytes >= 24U) ? get32_le(d + 20U) : 0U;
		return WUJI_AR_ANS_READ_DONE;
	default:
		return WUJI_AR_ANS_UNKNOWN;
	}
}

/* =========================================================================
 * 3. Apps-SMMU Dynamic Dual-SID Masked Bypass Planner (0x1001/0x80, 0x1041/0x20)
 * ========================================================================= */

static bool
audio_smr_overlaps(uint16_t id_a, uint16_t mask_a, uint16_t id_b, uint16_t mask_b)
{
	uint16_t common_care = (uint16_t)(~(mask_a | mask_b) & 0x7FFFU);
	return ((id_a & common_care) == (id_b & common_care));
}

struct wuji_audio_smmu_plan
wuji_audio_smmu_plan_pair(
    uint32_t num_smrg, uint32_t ncb,
    const uint32_t *smr_tbl, const uint32_t *s2cr_tbl, const uint32_t *sctlr_tbl)
{
	struct wuji_audio_smmu_plan out;
	memset(&out, 0, sizeof(out));

	if (!smr_tbl || !s2cr_tbl || !sctlr_tbl ||
	    num_smrg < 10U || num_smrg > 128U ||
	    ncb < 16U || ncb > 128U) {
		out.err = 1U;
		return out;
	}

	static const uint16_t kSids[2]  = { WUJI_AUDIO_SMMU_SID0,  WUJI_AUDIO_SMMU_SID1  };
	static const uint16_t kMasks[2] = { WUJI_AUDIO_SMMU_MASK0, WUJI_AUDIO_SMMU_MASK1 };

	bool bank_used[128];
	bool slot_taken[128];
	memset(bank_used, 0, sizeof(bank_used));
	memset(slot_taken, 0, sizeof(slot_taken));

	/* Scan all existing valid SMRs to identify occupied slots and context banks. */
	for (uint32_t i = 0U; i < num_smrg; ++i) {
		uint32_t smr = smr_tbl[i];
		if ((smr & (1U << 31)) != 0U) {
			slot_taken[i] = true;
			uint32_t s2cr = s2cr_tbl[i];
			uint32_t type = (s2cr >> 16) & 3U;
			uint32_t cb   = s2cr & 0xFFU;
			if (type == 0U && cb < ncb) {
				bank_used[cb] = true;
			}
		}
	}

	/* Reserve UEFI/UFS slots 0..7 so we NEVER disturb boot storage or UEFI descriptors. */
	for (uint32_t i = 0U; i < 8U && i < num_smrg; ++i) {
		slot_taken[i] = true;
	}

	int shared_bypass_bank = -1;

	for (unsigned k = 0U; k < 2U; ++k) {
		uint16_t canon_sid = (uint16_t)(kSids[k] & (uint16_t)(~kMasks[k]));
		uint32_t want_smr  = (1U << 31) | ((uint32_t)kMasks[k] << 16) | (uint32_t)canon_sid;
		bool matched = false;

		for (uint32_t i = 0U; i < num_smrg; ++i) {
			uint32_t smr = smr_tbl[i];
			if ((smr & (1U << 31)) == 0U) {
				continue;
			}
			uint16_t cur_id   = (uint16_t)(smr & 0x7FFFU);
			uint16_t cur_mask = (uint16_t)((smr >> 16) & 0x7FFFU);
			uint32_t s2cr     = s2cr_tbl[i];
			uint32_t type     = (s2cr >> 16) & 3U;
			uint32_t cb       = s2cr & 0xFFU;

			if (i >= 8U && (cur_id & (uint16_t)(~cur_mask)) == canon_sid && cur_mask == kMasks[k]) {
				/* Exact existing non-UEFI slot: reuse only if pointing to a bypass CB >= 8. */
				if (type == 0U && cb >= 8U && cb < ncb && (sctlr_tbl[cb] & 1U) == 0U) {
					out.entry[k].reuse    = true;
					out.entry[k].slot     = (uint16_t)i;
					out.entry[k].bank     = (uint16_t)cb;
					out.entry[k].smr_val  = want_smr;
					out.entry[k].s2cr_val = cb;
					if (shared_bypass_bank < 0) {
						shared_bypass_bank = (int)cb;
					}
					matched = true;
					break;
				}
				out.err = 2U;
				return out;
			}
			if (audio_smr_overlaps(cur_id, cur_mask, canon_sid, kMasks[k])) {
				out.err = 2U;
				return out;
			}
		}

		if (matched) {
			continue;
		}

		/* Allocate a free SMR slot >= 8 */
		int free_slot = -1;
		for (uint32_t i = 8U; i < num_smrg; ++i) {
			if (!slot_taken[i]) {
				free_slot = (int)i;
				slot_taken[i] = true;
				break;
			}
		}
		if (free_slot < 0) {
			out.err = 3U;
			return out;
		}

		/* Allocate one fresh unused bypass CB (never touch CB 0..7; scan downward skipping used/enabled banks).
		 * Both audio SMR entries can safely share the same fresh bypass CB (SCTLR==0). */
		if (shared_bypass_bank < 0) {
			for (int b = (int)ncb - 1; b >= 8; --b) {
				if (!bank_used[b] && (sctlr_tbl[b] & 1U) == 0U) {
					shared_bypass_bank = b;
					bank_used[b] = true;
					break;
				}
			}
			if (shared_bypass_bank < 0) {
				out.err = 4U;
				return out;
			}
		}

		out.entry[k].reuse    = false;
		out.entry[k].slot     = (uint16_t)free_slot;
		out.entry[k].bank     = (uint16_t)shared_bypass_bank;
		out.entry[k].smr_val  = want_smr;
		out.entry[k].s2cr_val = (uint32_t)shared_bypass_bank;
	}

	out.ok  = true;
	out.err = 0U;
	return out;
}

/* =========================================================================
 * 4. DMA Ring Math, PCM Packing & Fixed-Point 750 Hz Tone Generator
 * ========================================================================= */

bool
wuji_audio_dma_ring_init(struct wuji_audio_dma_ring *r,
                         uint64_t pa, uint32_t region_bytes,
                         uint32_t period_frames, uint16_t stream_bits,
                         uint16_t channels)
{
	if (!r || (pa & 0xFFFULL) != 0ULL || pa + (uint64_t)region_bytes > 0x100000000ULL) {
		return false;
	}
	if (period_frames == 0U || channels == 0U || channels > 2U ||
	    (stream_bits != 16U && stream_bits != 24U)) {
		return false;
	}
	uint32_t bytes_per_sample = (uint32_t)stream_bits / 8U;
	uint32_t period_bytes = period_frames * (uint32_t)channels * bytes_per_sample;
	if (period_bytes == 0U || period_bytes > region_bytes) {
		return false;
	}
	uint32_t num_slots = region_bytes / period_bytes;
	if (num_slots < WUJI_AUDIO_INFLIGHT_TARGET) {
		return false;
	}
	r->pa            = pa;
	r->dsp_addr      = wuji_ar_encode_dsp_addr(pa);
	r->region_bytes  = region_bytes;
	r->period_frames = period_frames;
	r->period_bytes  = period_bytes;
	r->num_slots     = num_slots;
	r->stream_bits   = stream_bits;
	r->channels      = channels;
	return true;
}

uint32_t
wuji_audio_dma_ring_slot(const struct wuji_audio_dma_ring *r, uint64_t period_idx)
{
	if (!r || r->num_slots == 0U) {
		return 0U;
	}
	return (uint32_t)(period_idx % (uint64_t)r->num_slots);
}

uint32_t
wuji_audio_dma_ring_slot_offset(const struct wuji_audio_dma_ring *r, uint64_t period_idx)
{
	if (!r || r->num_slots == 0U) {
		return 0U;
	}
	return wuji_audio_dma_ring_slot(r, period_idx) * r->period_bytes;
}

uint64_t
wuji_audio_dma_ring_slot_dsp_addr(const struct wuji_audio_dma_ring *r, uint64_t period_idx)
{
	if (!r) {
		return 0ULL;
	}
	return r->dsp_addr + (uint64_t)wuji_audio_dma_ring_slot_offset(r, period_idx);
}

void
wuji_audio_s16_to_s24le(const int16_t *src, uint8_t *dst, uint32_t sample_count)
{
	if (!src || !dst) {
		return;
	}
	for (uint32_t i = 0U; i < sample_count; ++i) {
		uint16_t u = (uint16_t)src[i];
		dst[i * 3U + 0U] = 0U;
		dst[i * 3U + 1U] = (uint8_t)(u & 0xFFU);
		dst[i * 3U + 2U] = (uint8_t)((u >> 8) & 0xFFU);
	}
}

uint16_t
wuji_audio_ring_copy_period(int16_t *ring_s16, uint32_t ring_frames,
                            uint64_t start_frame, uint32_t period_frames,
                            uint8_t *dma_slot, uint16_t dma_bits,
                            bool clear_consumed, bool *had_hole_out)
{
	if (!ring_s16 || !dma_slot || ring_frames == 0U || period_frames == 0U ||
	    (dma_bits != 16U && dma_bits != 24U)) {
		if (had_hole_out) {
			*had_hole_out = false;
		}
		return 0U;
	}

	uint32_t peak = 0U;
	uint32_t zero_run = 0U;
	bool had_hole = false;
	uint32_t at = (uint32_t)(start_frame % (uint64_t)ring_frames);
	uint32_t head = ring_frames - at;
	if (head > period_frames) {
		head = period_frames;
	}
	uint32_t tail = period_frames - head;

	const uint32_t seg_starts[2] = { at, 0U };
	const uint32_t seg_lens[2]   = { head, tail };
	uint32_t out_frame = 0U;

	for (unsigned seg = 0U; seg < 2U; ++seg) {
		uint32_t len = seg_lens[seg];
		if (len == 0U) {
			continue;
		}
		int16_t *src = ring_s16 + seg_starts[seg] * 2U;
		for (uint32_t i = 0U; i < len; ++i) {
			int16_t l = src[i * 2U + 0U];
			int16_t r = src[i * 2U + 1U];
			uint32_t al = (l < 0) ? (uint32_t)(-(int32_t)l) : (uint32_t)l;
			uint32_t ar = (r < 0) ? (uint32_t)(-(int32_t)r) : (uint32_t)r;
			if (al > peak) peak = al;
			if (ar > peak) peak = ar;
			if (l == 0 && r == 0) {
				zero_run++;
				if (zero_run >= WUJI_AUDIO_HOLE_SILENCE_RUN) {
					had_hole = true;
				}
			} else {
				zero_run = 0U;
			}
			if (dma_bits == 16U) {
				int16_t *dst16 = (int16_t *)(void *)dma_slot;
				dst16[out_frame * 2U + 0U] = l;
				dst16[out_frame * 2U + 1U] = r;
			} else {
				uint16_t ul = (uint16_t)l;
				uint16_t ur = (uint16_t)r;
				uint8_t *p = dma_slot + out_frame * 6U;
				p[0] = 0U; p[1] = (uint8_t)(ul & 0xFFU); p[2] = (uint8_t)((ul >> 8) & 0xFFU);
				p[3] = 0U; p[4] = (uint8_t)(ur & 0xFFU); p[5] = (uint8_t)((ur >> 8) & 0xFFU);
			}
			out_frame++;
		}
		if (clear_consumed) {
			memset(src, 0, (size_t)len * 2U * sizeof(int16_t));
		}
	}

	if (had_hole_out) {
		*had_hole_out = had_hole;
	}
	return (peak > 32767U) ? 32767U : (uint16_t)peak;
}

/* Exact 64-entry Q15 sine lookup table: sin(2*pi*i/64) * 32767 (48000 Hz / 750 Hz = 64 exact!) */
static const int16_t kSine64Q15[64] = {
	     0,   3212,   6393,   9512,  12539,  15446,  18204,  20787,
	 23170,  25329,  27245,  28898,  30273,  31356,  32137,  32609,
	 32767,  32609,  32137,  31356,  30273,  28898,  27245,  25329,
	 23170,  20787,  18204,  15446,  12539,   9512,   6393,   3212,
	     0,  -3212,  -6393,  -9512, -12539, -15446, -18204, -20787,
	-23170, -25329, -27245, -28898, -30273, -31356, -32137, -32609,
	-32767, -32609, -32137, -31356, -30273, -28898, -27245, -25329,
	-23170, -20787, -18204, -15446, -12539,  -9512,  -6393,  -3212,
};

uint32_t
wuji_audio_gen_tone_s16(int16_t *dst_stereo, uint32_t frames,
                        uint32_t phase_idx, uint8_t ch_mask, uint16_t gain_q15)
{
	if (!dst_stereo || frames == 0U) {
		return phase_idx & 63U;
	}
	uint32_t ph = phase_idx & 63U;
	int32_t  g  = (gain_q15 > 32767U) ? 32767 : (int32_t)gain_q15;
	bool     en_l = (ch_mask & WUJI_AUDIO_TONE_LEFT) != 0U;
	bool     en_r = (ch_mask & WUJI_AUDIO_TONE_RIGHT) != 0U;

	for (uint32_t i = 0U; i < frames; ++i) {
		int32_t s = ((int32_t)kSine64Q15[ph] * g) >> 15;
		if (s > 32767)  s = 32767;
		if (s < -32767) s = -32767;
		dst_stereo[i * 2U + 0U] = en_l ? (int16_t)s : 0;
		dst_stereo[i * 2U + 1U] = en_r ? (int16_t)s : 0;
		ph = (ph + 1U) & 63U;
	}
	return ph;
}
