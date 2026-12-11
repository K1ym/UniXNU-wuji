/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji Haptics Pattern Library, Command Parser, Stereo Balance,
 * and Thermal Duty-Cycle Budget Guard.
 */
#include "wuji_haptics_patterns.h"

static bool
is_space(char c)
{
	return (c == ' ' || c == '\t' || c == '\r' || c == '\n');
}

static char
to_lower(char c)
{
	return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static bool
streq_ci(const char *a, const char *b)
{
	while (*a && *b) {
		if (to_lower(*a) != to_lower(*b)) {
			return false;
		}
		++a;
		++b;
	}
	return (*a == '\0' && *b == '\0');
}

static bool
starts_with_ci(const char *s, const char *prefix)
{
	while (*prefix) {
		if (to_lower(*s) != to_lower(*prefix)) {
			return false;
		}
		++s;
		++prefix;
	}
	return true;
}

static bool
parse_u32(const char **pp, uint32_t *out)
{
	const char *s = *pp;
	while (is_space(*s)) {
		++s;
	}
	if (*s == '\0') {
		return false;
	}
	uint32_t base = 10U;
	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
		base = 16U;
		s += 2;
	}
	uint32_t val = 0U;
	bool any = false;
	while (*s) {
		uint32_t d;
		if (*s >= '0' && *s <= '9') {
			d = (uint32_t)(*s - '0');
		} else if (base == 16U && *s >= 'a' && *s <= 'f') {
			d = (uint32_t)(*s - 'a' + 10);
		} else if (base == 16U && *s >= 'A' && *s <= 'F') {
			d = (uint32_t)(*s - 'A' + 10);
		} else {
			break;
		}
		if (val > (0xFFFFFFFFU - d) / base) {
			return false;
		}
		val = val * base + d;
		any = true;
		++s;
	}
	if (!any) {
		return false;
	}
	*pp = s;
	*out = val;
	return true;
}

static bool
parse_i32(const char **pp, int32_t *out)
{
	const char *s = *pp;
	while (is_space(*s)) {
		++s;
	}
	bool neg = false;
	if (*s == '-') {
		neg = true;
		++s;
	} else if (*s == '+') {
		++s;
	}
	uint32_t mag = 0U;
	if (!parse_u32(&s, &mag)) {
		return false;
	}
	if (neg) {
		if (mag > 0x7FFFFFFFU) {
			return false;
		}
		*out = -(int32_t)mag;
	} else {
		if (mag > 0x7FFFFFFFU) {
			return false;
		}
		*out = (int32_t)mag;
	}
	*pp = s;
	return true;
}

static uint8_t
clamp_u8(uint32_t v, uint8_t lo, uint8_t hi)
{
	if (v < (uint32_t)lo) {
		return lo;
	}
	if (v > (uint32_t)hi) {
		return hi;
	}
	return (uint8_t)v;
}

static uint16_t
clamp_u16(uint32_t v, uint16_t lo, uint16_t hi)
{
	if (v < (uint32_t)lo) {
		return lo;
	}
	if (v > (uint32_t)hi) {
		return hi;
	}
	return (uint16_t)v;
}

static uint8_t
loops_for_ms(uint16_t ms)
{
	/* 170.2 Hz waveform = 5.875 ms/cycle -> ceil(ms / 6), clamped 1..4 */
	uint32_t l = ((uint32_t)ms + 5U) / 6U;
	return clamp_u8(l, 1U, WUJI_HAPT_MAX_RAM_LOOPS);
}

void
wuji_haptics_sanitize_seq(struct wuji_haptics_seq *seq)
{
	if (!seq) {
		return;
	}
	if (seq->step_count > WUJI_HAPT_MAX_STEPS) {
		seq->step_count = WUJI_HAPT_MAX_STEPS;
	}

	uint16_t active_sum = 0U;
	uint16_t wall_sum   = 0U;
	uint8_t  kept       = 0U;

	for (uint8_t i = 0U; i < seq->step_count; ++i) {
		struct wuji_haptics_step *st = &seq->steps[i];
		st->ch_mask &= WUJI_HAPT_PAT_CH_BOTH;
		if (st->ch_mask == 0U) {
			st->ch_mask = WUJI_HAPT_PAT_CH_BOTH;
		}
		st->drv1_lvl    = clamp_u8(st->drv1_lvl, WUJI_HAPT_MIN_DRV1_LVL, WUJI_HAPT_MAX_DRV1_LVL);
		st->ram_gain    = clamp_u8(st->ram_gain, 0x10U, 0xFFU);
		st->ram_loops   = clamp_u8(st->ram_loops, 1U, WUJI_HAPT_MAX_RAM_LOOPS);
		st->duration_ms = clamp_u16(st->duration_ms, WUJI_HAPT_STEP_MIN_MS, WUJI_HAPT_STEP_MAX_MS);

		if (active_sum >= WUJI_HAPT_SEQ_MAX_ACTIVE_MS || wall_sum >= WUJI_HAPT_SEQ_MAX_WALL_MS) {
			break;
		}
		uint16_t rem_active = (uint16_t)(WUJI_HAPT_SEQ_MAX_ACTIVE_MS - active_sum);
		uint16_t rem_wall   = (uint16_t)(WUJI_HAPT_SEQ_MAX_WALL_MS - wall_sum);
		uint16_t rem        = (rem_active < rem_wall) ? rem_active : rem_wall;
		if (rem < WUJI_HAPT_STEP_MIN_MS) {
			break;
		}
		if (st->duration_ms > rem) {
			st->duration_ms = rem;
		}
		active_sum = (uint16_t)(active_sum + st->duration_ms);
		wall_sum   = (uint16_t)(wall_sum + st->duration_ms);

		if (i + 1U == seq->step_count) {
			st->gap_after_ms = 0U;
		} else {
			uint16_t gap_rem = (uint16_t)(WUJI_HAPT_SEQ_MAX_WALL_MS - wall_sum);
			if (st->gap_after_ms > gap_rem) {
				st->gap_after_ms = gap_rem;
			}
			wall_sum = (uint16_t)(wall_sum + st->gap_after_ms);
		}
		kept++;
	}

	if (kept > 0U && kept < seq->step_count) {
		/* Reclaim trailing gap on the newly truncated last step */
		uint16_t trailing = seq->steps[kept - 1U].gap_after_ms;
		seq->steps[kept - 1U].gap_after_ms = 0U;
		if (wall_sum >= trailing) {
			wall_sum = (uint16_t)(wall_sum - trailing);
		}
	}

	seq->step_count      = kept;
	seq->total_active_ms = active_sum;
	seq->total_wall_ms   = wall_sum;
}

static void
set_step(struct wuji_haptics_step *st, uint8_t ch, uint8_t drv1, uint8_t gain,
         uint16_t dur_ms, uint16_t gap_ms)
{
	st->ch_mask      = ch;
	st->drv1_lvl     = drv1;
	st->ram_gain     = gain;
	st->ram_loops    = loops_for_ms(dur_ms);
	st->duration_ms  = dur_ms;
	st->gap_after_ms = gap_ms;
}

bool
wuji_haptics_build_pattern(enum wuji_haptic_pattern pat, struct wuji_haptics_seq *out)
{
	if (!out) {
		return false;
	}
	*out = (struct wuji_haptics_seq){ 0 };
	out->pattern = pat;

	switch (pat) {
	case WUJI_HAPTIC_SELECTION:
		out->step_count = 1U;
		set_step(&out->steps[0], WUJI_HAPT_PAT_CH_BOTH, 0x38U, 0x58U, 8U, 0U);
		break;
	case WUJI_HAPTIC_IMPACT_LIGHT:
		out->step_count = 1U;
		set_step(&out->steps[0], WUJI_HAPT_PAT_CH_BOTH, 0x48U, 0x70U, 10U, 0U);
		break;
	case WUJI_HAPTIC_IMPACT_MEDIUM:
		out->step_count = 1U;
		set_step(&out->steps[0], WUJI_HAPT_PAT_CH_BOTH, 0x62U, 0xA0U, 14U, 0U);
		break;
	case WUJI_HAPTIC_IMPACT_HEAVY:
		out->step_count = 1U;
		set_step(&out->steps[0], WUJI_HAPT_PAT_CH_BOTH, 0x7CU, 0xE0U, 22U, 0U);
		break;
	case WUJI_HAPTIC_IMPACT_RIGID:
		out->step_count = 1U;
		set_step(&out->steps[0], WUJI_HAPT_PAT_CH_BOTH, 0x78U, 0xD8U, 8U, 0U);
		break;
	case WUJI_HAPTIC_IMPACT_SOFT:
		out->step_count = 1U;
		set_step(&out->steps[0], WUJI_HAPT_PAT_CH_BOTH, 0x3EU, 0x64U, 18U, 0U);
		break;
	case WUJI_HAPTIC_NOTIFY_SUCCESS:
		out->step_count = 2U;
		set_step(&out->steps[0], WUJI_HAPT_PAT_CH_BOTH, 0x4AU, 0x78U, 10U, 60U);
		set_step(&out->steps[1], WUJI_HAPT_PAT_CH_BOTH, 0x72U, 0xC8U, 16U, 0U);
		break;
	case WUJI_HAPTIC_NOTIFY_WARNING:
		out->step_count = 2U;
		set_step(&out->steps[0], WUJI_HAPT_PAT_CH_BOTH, 0x6CU, 0xB8U, 14U, 75U);
		set_step(&out->steps[1], WUJI_HAPT_PAT_CH_BOTH, 0x5CU, 0x98U, 14U, 0U);
		break;
	case WUJI_HAPTIC_NOTIFY_ERROR:
		out->step_count = 3U;
		set_step(&out->steps[0], WUJI_HAPT_PAT_CH_BOTH, 0x68U, 0xB0U, 12U, 45U);
		set_step(&out->steps[1], WUJI_HAPT_PAT_CH_BOTH, 0x68U, 0xB0U, 12U, 45U);
		set_step(&out->steps[2], WUJI_HAPT_PAT_CH_BOTH, 0x7CU, 0xE0U, 18U, 0U);
		break;
	case WUJI_HAPTIC_LEFT:
		out->step_count = 1U;
		set_step(&out->steps[0], WUJI_HAPT_PAT_CH_LEFT, 0x6CU, 0xC0U, 20U, 0U);
		break;
	case WUJI_HAPTIC_RIGHT:
		out->step_count = 1U;
		set_step(&out->steps[0], WUJI_HAPT_PAT_CH_RIGHT, 0x6CU, 0xC0U, 20U, 0U);
		break;
	case WUJI_HAPTIC_SWEEP:
		out->step_count = 3U;
		set_step(&out->steps[0], WUJI_HAPT_PAT_CH_LEFT,  0x64U, 0xB0U, 18U, 65U);
		set_step(&out->steps[1], WUJI_HAPT_PAT_CH_RIGHT, 0x64U, 0xB0U, 18U, 65U);
		set_step(&out->steps[2], WUJI_HAPT_PAT_CH_BOTH,  0x78U, 0xD8U, 22U, 0U);
		break;
	default:
		return false;
	}

	wuji_haptics_sanitize_seq(out);
	return out->step_count > 0U;
}

bool
wuji_haptics_build_custom(uint32_t drv1_lvl, uint32_t duration_ms, uint8_t ch_mask,
                          struct wuji_haptics_seq *out)
{
	if (!out) {
		return false;
	}
	*out = (struct wuji_haptics_seq){ 0 };
	out->pattern    = WUJI_HAPTIC_CUSTOM;
	out->step_count = 1U;

	uint8_t ch   = (ch_mask & WUJI_HAPT_PAT_CH_BOTH) ? (uint8_t)(ch_mask & WUJI_HAPT_PAT_CH_BOTH)
	                                                 : WUJI_HAPT_PAT_CH_BOTH;
	uint8_t drv1 = clamp_u8(drv1_lvl, WUJI_HAPT_MIN_DRV1_LVL, WUJI_HAPT_MAX_DRV1_LVL);
	uint8_t gain = clamp_u8((uint32_t)drv1 * 2U, 0x20U, 0xFFU);
	uint16_t ms  = clamp_u16(duration_ms, WUJI_HAPT_STEP_MIN_MS, WUJI_HAPT_STEP_MAX_MS);
	set_step(&out->steps[0], ch, drv1, gain, ms, 0U);
	wuji_haptics_sanitize_seq(out);
	return out->step_count > 0U;
}

enum wuji_haptic_pattern
wuji_haptics_map_syssound(uint32_t sound_id)
{
	switch (sound_id) {
	case 1519U: /* Peek */
		return WUJI_HAPTIC_IMPACT_LIGHT;
	case 1520U: /* Pop */
		return WUJI_HAPTIC_IMPACT_MEDIUM;
	case 1521U: /* Nope / 3-tap */
		return WUJI_HAPTIC_NOTIFY_ERROR;
	case 1104U: /* Tock */
	case 1156U: /* Key press */
	case 1306U: /* Keyboard click */
		return WUJI_HAPTIC_SELECTION;
	case 1352U: /* Vibrate */
	case 4095U: /* kSystemSoundID_Vibrate */
		return WUJI_HAPTIC_IMPACT_HEAVY;
	default:
		return WUJI_HAPTIC_IMPACT_LIGHT;
	}
}

void
wuji_haptics_apply_balance(uint8_t base_lvl, int8_t balance, uint8_t ch_mask,
                           uint8_t *left_out, uint8_t *right_out)
{
	if (balance < -100) {
		balance = -100;
	}
	if (balance > 100) {
		balance = 100;
	}
	uint32_t l = (ch_mask & WUJI_HAPT_PAT_CH_LEFT) ? (uint32_t)base_lvl : 0U;
	uint32_t r = (ch_mask & WUJI_HAPT_PAT_CH_RIGHT) ? (uint32_t)base_lvl : 0U;

	/* Only attenuate the opposite channel when both channels are requested */
	if (ch_mask == WUJI_HAPT_PAT_CH_BOTH) {
		if (balance < 0) {
			uint32_t scale = (uint32_t)(100 + balance); /* 0..99 */
			r = (r * scale) / 100U;
		} else if (balance > 0) {
			uint32_t scale = (uint32_t)(100 - balance); /* 0..99 */
			l = (l * scale) / 100U;
		}
	}
	if (left_out) {
		*left_out = (uint8_t)l;
	}
	if (right_out) {
		*right_out = (uint8_t)r;
	}
}

static bool
match_pattern_name(const char *s, enum wuji_haptic_pattern *pat_out)
{
	if (streq_ci(s, "selection") || streq_ci(s, "sel")) {
		*pat_out = WUJI_HAPTIC_SELECTION;
		return true;
	}
	if (streq_ci(s, "light")) {
		*pat_out = WUJI_HAPTIC_IMPACT_LIGHT;
		return true;
	}
	if (streq_ci(s, "medium") || streq_ci(s, "med") || streq_ci(s, "lr") || streq_ci(s, "both")) {
		*pat_out = WUJI_HAPTIC_IMPACT_MEDIUM;
		return true;
	}
	if (streq_ci(s, "heavy")) {
		*pat_out = WUJI_HAPTIC_IMPACT_HEAVY;
		return true;
	}
	if (streq_ci(s, "rigid")) {
		*pat_out = WUJI_HAPTIC_IMPACT_RIGID;
		return true;
	}
	if (streq_ci(s, "soft")) {
		*pat_out = WUJI_HAPTIC_IMPACT_SOFT;
		return true;
	}
	if (streq_ci(s, "success")) {
		*pat_out = WUJI_HAPTIC_NOTIFY_SUCCESS;
		return true;
	}
	if (streq_ci(s, "warning") || streq_ci(s, "warn")) {
		*pat_out = WUJI_HAPTIC_NOTIFY_WARNING;
		return true;
	}
	if (streq_ci(s, "error") || streq_ci(s, "err")) {
		*pat_out = WUJI_HAPTIC_NOTIFY_ERROR;
		return true;
	}
	if (streq_ci(s, "left") || streq_ci(s, "l")) {
		*pat_out = WUJI_HAPTIC_LEFT;
		return true;
	}
	if (streq_ci(s, "right") || streq_ci(s, "r")) {
		*pat_out = WUJI_HAPTIC_RIGHT;
		return true;
	}
	if (streq_ci(s, "sweep")) {
		*pat_out = WUJI_HAPTIC_SWEEP;
		return true;
	}
	return false;
}

bool
wuji_haptics_parse_cmd(const char *cmd, struct wuji_haptics_parsed_cmd *out)
{
	if (!out) {
		return false;
	}
	*out = (struct wuji_haptics_parsed_cmd){ 0 };
	if (!cmd) {
		out->kind = WUJI_HAPT_CMD_STATUS;
		return true;
	}

	/* Trim leading/trailing whitespace into a small stack buffer */
	while (is_space(*cmd)) {
		++cmd;
	}
	char buf[64];
	size_t n = 0U;
	while (cmd[n] != '\0' && n + 1U < sizeof(buf)) {
		buf[n] = cmd[n];
		++n;
	}
	while (n > 0U && is_space(buf[n - 1U])) {
		--n;
	}
	buf[n] = '\0';

	if (n == 0U || streq_ci(buf, "status")) {
		out->kind = WUJI_HAPT_CMD_STATUS;
		return true;
	}
	if (streq_ci(buf, "stop")) {
		out->kind = WUJI_HAPT_CMD_STOP;
		return true;
	}
	if (streq_ci(buf, "test") || streq_ci(buf, "selftest")) {
		out->kind = WUJI_HAPT_CMD_SELFTEST;
		return true;
	}

	/* play:<0..2> sets play mode; play:<pattern> triggers pattern (SpringBoard UDP bridge compat) */
	if (starts_with_ci(buf, "play:")) {
		const char *arg = buf + 5;
		const char *p = arg;
		uint32_t mode = 0U;
		if (parse_u32(&p, &mode) && *p == '\0') {
			if (mode <= (uint32_t)WUJI_HAPT_PLAY_FORCE_CONT) {
				out->kind      = WUJI_HAPT_CMD_SET_PLAY;
				out->play_mode = (enum wuji_haptics_play_mode)mode;
				return true;
			}
			out->kind = WUJI_HAPT_CMD_INVALID;
			return false;
		}
		enum wuji_haptic_pattern pat = WUJI_HAPTIC_NONE;
		if (match_pattern_name(arg, &pat) && wuji_haptics_build_pattern(pat, &out->seq)) {
			out->kind = WUJI_HAPT_CMD_PATTERN;
			return true;
		}
		out->kind = WUJI_HAPT_CMD_INVALID;
		return false;
	}

	/* bal:<-100..100> or balance:<-100..100> */
	if (starts_with_ci(buf, "bal:") || starts_with_ci(buf, "balance:")) {
		const char *p = starts_with_ci(buf, "balance:") ? (buf + 8) : (buf + 4);
		int32_t bal = 0;
		if (parse_i32(&p, &bal) && *p == '\0' && bal >= -100 && bal <= 100) {
			out->kind    = WUJI_HAPT_CMD_SET_BAL;
			out->balance = (int8_t)bal;
			return true;
		}
		out->kind = WUJI_HAPT_CMD_INVALID;
		return false;
	}

	/* sys:<AudioServicesSystemSoundID> */
	if (starts_with_ci(buf, "sys:")) {
		const char *p = buf + 4;
		uint32_t sid = 0U;
		if (parse_u32(&p, &sid) && *p == '\0') {
			enum wuji_haptic_pattern pat = wuji_haptics_map_syssound(sid);
			if (wuji_haptics_build_pattern(pat, &out->seq)) {
				out->kind = WUJI_HAPT_CMD_PATTERN;
				return true;
			}
		}
		out->kind = WUJI_HAPT_CMD_INVALID;
		return false;
	}

	/* custom:<lvl>:<ms>[:<l|r|lr>] */
	if (starts_with_ci(buf, "custom:")) {
		const char *p = buf + 7;
		uint32_t lvl = 0U, ms = 0U;
		if (!parse_u32(&p, &lvl) || *p != ':') {
			out->kind = WUJI_HAPT_CMD_INVALID;
			return false;
		}
		++p;
		if (!parse_u32(&p, &ms)) {
			out->kind = WUJI_HAPT_CMD_INVALID;
			return false;
		}
		uint8_t ch = WUJI_HAPT_PAT_CH_BOTH;
		if (*p == ':') {
			++p;
			if (streq_ci(p, "l") || streq_ci(p, "left")) {
				ch = WUJI_HAPT_PAT_CH_LEFT;
			} else if (streq_ci(p, "r") || streq_ci(p, "right")) {
				ch = WUJI_HAPT_PAT_CH_RIGHT;
			} else if (streq_ci(p, "lr") || streq_ci(p, "both")) {
				ch = WUJI_HAPT_PAT_CH_BOTH;
			} else {
				out->kind = WUJI_HAPT_CMD_INVALID;
				return false;
			}
		} else if (*p != '\0') {
			out->kind = WUJI_HAPT_CMD_INVALID;
			return false;
		}
		if (wuji_haptics_build_custom(lvl, ms, ch, &out->seq)) {
			out->kind = WUJI_HAPT_CMD_PATTERN;
			return true;
		}
		out->kind = WUJI_HAPT_CMD_INVALID;
		return false;
	}

	/* Direct pattern name */
	enum wuji_haptic_pattern pat = WUJI_HAPTIC_NONE;
	if (match_pattern_name(buf, &pat) && wuji_haptics_build_pattern(pat, &out->seq)) {
		out->kind = WUJI_HAPT_CMD_PATTERN;
		return true;
	}

	out->kind = WUJI_HAPT_CMD_INVALID;
	return false;
}

void
wuji_haptics_budget_init(struct wuji_haptics_budget *b)
{
	if (!b) {
		return;
	}
	*b = (struct wuji_haptics_budget){ 0 };
}

uint32_t
wuji_haptics_budget_used_ms(const struct wuji_haptics_budget *b, uint64_t now_ms)
{
	if (!b) {
		return 0U;
	}
	uint32_t sum = 0U;
	uint32_t n = (b->count < WUJI_HAPT_BUDGET_SLOTS) ? b->count : WUJI_HAPT_BUDGET_SLOTS;
	for (uint32_t i = 0U; i < n; ++i) {
		const struct wuji_haptics_budget_entry *e = &b->hist[i];
		if (e->end_ms <= now_ms && (now_ms - e->end_ms) < WUJI_HAPT_BUDGET_WINDOW_MS) {
			sum += (uint32_t)e->active_ms;
		} else if (e->end_ms > now_ms) {
			/* Future/in-flight playback still counts toward budget */
			sum += (uint32_t)e->active_ms;
		}
	}
	return sum;
}

bool
wuji_haptics_budget_try_consume(struct wuji_haptics_budget *b, uint64_t now_ms,
                                uint16_t active_ms, uint16_t wall_ms)
{
	if (!b || active_ms == 0U || active_ms > WUJI_HAPT_SEQ_MAX_ACTIVE_MS ||
	    wall_ms > WUJI_HAPT_SEQ_MAX_WALL_MS) {
		if (b) {
			b->throttled_count++;
		}
		return false;
	}

	/* Enforce minimum cooldown since end of previous playback */
	if (b->has_played) {
		if (now_ms < b->last_end_ms ||
		    (now_ms - b->last_end_ms) < WUJI_HAPT_BUDGET_COOLDOWN_MS) {
			b->throttled_count++;
			return false;
		}
	}

	/* Enforce <= 250 ms active drive within sliding 1000 ms window */
	uint32_t used = wuji_haptics_budget_used_ms(b, now_ms);
	if (used + (uint32_t)active_ms > WUJI_HAPT_BUDGET_MAX_ACTIVE_MS) {
		b->throttled_count++;
		return false;
	}

	uint64_t end_ms = now_ms + (uint64_t)(wall_ms ? wall_ms : active_ms);
	uint32_t slot   = b->head % WUJI_HAPT_BUDGET_SLOTS;
	b->hist[slot].end_ms    = end_ms;
	b->hist[slot].active_ms = active_ms;
	b->head = (b->head + 1U) % WUJI_HAPT_BUDGET_SLOTS;
	if (b->count < WUJI_HAPT_BUDGET_SLOTS) {
		b->count++;
	}
	b->last_end_ms = end_ms;
	b->has_played  = true;
	b->allowed_count++;
	return true;
}

const char *
wuji_haptics_pattern_name(enum wuji_haptic_pattern pat)
{
	switch (pat) {
	case WUJI_HAPTIC_SELECTION:      return "selection";
	case WUJI_HAPTIC_IMPACT_LIGHT:   return "light";
	case WUJI_HAPTIC_IMPACT_MEDIUM:  return "medium";
	case WUJI_HAPTIC_IMPACT_HEAVY:   return "heavy";
	case WUJI_HAPTIC_IMPACT_RIGID:   return "rigid";
	case WUJI_HAPTIC_IMPACT_SOFT:    return "soft";
	case WUJI_HAPTIC_NOTIFY_SUCCESS: return "success";
	case WUJI_HAPTIC_NOTIFY_WARNING: return "warning";
	case WUJI_HAPTIC_NOTIFY_ERROR:   return "error";
	case WUJI_HAPTIC_LEFT:           return "left";
	case WUJI_HAPTIC_RIGHT:          return "right";
	case WUJI_HAPTIC_SWEEP:          return "sweep";
	case WUJI_HAPTIC_CUSTOM:         return "custom";
	default:                         return "none";
	}
}
