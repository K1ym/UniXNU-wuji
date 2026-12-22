/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Host ASan+UBSan unit tests for Lenovo Legion Y700 Wuji Track C1b:
 *   - wuji_accel_service.h: orientation -> Q16.16 gravity mapping, cycle wraparound, interval clamping
 *   - scripts/hid-event-service-24A446.json: 24A446 kernelcache SHA, 219 vtable slots, key diversities,
 *     and IOHIDEvent factory addresses (accelerometerEvent, gyroEvent, orientationEvent).
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wuji_accel_service.h"

static void
test_gravity_mapping(void)
{
	int32_t x = 0, y = 0, z = 0;

	/* Portrait (0): (0, -1G, 0) */
	assert(wuji_accel_orient_valid(WUJI_ORIENT_PORTRAIT));
	assert(wuji_accel_orient_to_gravity_mg(WUJI_ORIENT_PORTRAIT, &x, &y, &z));
	assert(x == 0 && y == -1000 && z == 0);
	assert(wuji_accel_orient_to_fixed16(WUJI_ORIENT_PORTRAIT, &x, &y, &z));
	assert(x == 0 && y == -65536 && z == 0);
	assert(strcmp(wuji_accel_orient_name(WUJI_ORIENT_PORTRAIT), "portrait") == 0);

	/* Landscape Left (1): (-1G, 0, 0) */
	assert(wuji_accel_orient_valid(WUJI_ORIENT_LANDSCAPE_LEFT));
	assert(wuji_accel_orient_to_gravity_mg(WUJI_ORIENT_LANDSCAPE_LEFT, &x, &y, &z));
	assert(x == -1000 && y == 0 && z == 0);
	assert(wuji_accel_orient_to_fixed16(WUJI_ORIENT_LANDSCAPE_LEFT, &x, &y, &z));
	assert(x == -65536 && y == 0 && z == 0);
	assert(strcmp(wuji_accel_orient_name(WUJI_ORIENT_LANDSCAPE_LEFT), "landscape-left") == 0);

	/* Portrait Upside Down (2): (0, +1G, 0) */
	assert(wuji_accel_orient_valid(WUJI_ORIENT_PORTRAIT_UPSIDE_DOWN));
	assert(wuji_accel_orient_to_gravity_mg(WUJI_ORIENT_PORTRAIT_UPSIDE_DOWN, &x, &y, &z));
	assert(x == 0 && y == 1000 && z == 0);
	assert(wuji_accel_orient_to_fixed16(WUJI_ORIENT_PORTRAIT_UPSIDE_DOWN, &x, &y, &z));
	assert(x == 0 && y == 65536 && z == 0);
	assert(strcmp(wuji_accel_orient_name(WUJI_ORIENT_PORTRAIT_UPSIDE_DOWN), "upside-down") == 0);

	/* Landscape Right (3): (+1G, 0, 0) */
	assert(wuji_accel_orient_valid(WUJI_ORIENT_LANDSCAPE_RIGHT));
	assert(wuji_accel_orient_to_gravity_mg(WUJI_ORIENT_LANDSCAPE_RIGHT, &x, &y, &z));
	assert(x == 1000 && y == 0 && z == 0);
	assert(wuji_accel_orient_to_fixed16(WUJI_ORIENT_LANDSCAPE_RIGHT, &x, &y, &z));
	assert(x == 65536 && y == 0 && z == 0);
	assert(strcmp(wuji_accel_orient_name(WUJI_ORIENT_LANDSCAPE_RIGHT), "landscape-right") == 0);

	/* Disabled (-1): valid state, returns false (inactive) and zeroed vector */
	assert(wuji_accel_orient_valid(WUJI_ORIENT_DISABLED));
	assert(!wuji_accel_orient_to_fixed16(WUJI_ORIENT_DISABLED, &x, &y, &z));
	assert(x == 0 && y == 0 && z == 0);
	assert(strcmp(wuji_accel_orient_name(WUJI_ORIENT_DISABLED), "off") == 0);

	/* Out-of-range invalid orientations */
	assert(!wuji_accel_orient_valid(-2));
	assert(!wuji_accel_orient_valid(4));
	assert(!wuji_accel_orient_valid(99));
	assert(!wuji_accel_orient_to_fixed16(4, &x, &y, &z));
	assert(x == 0 && y == 0 && z == 0);

	/* Fractional milli-G -> Q16.16 integer conversion (zero FP) */
	assert(wuji_accel_mg_to_fixed16(0)     == 0);
	assert(wuji_accel_mg_to_fixed16(500)   == 32768);
	assert(wuji_accel_mg_to_fixed16(-500)  == -32768);
	assert(wuji_accel_mg_to_fixed16(250)   == 16384);
	assert(wuji_accel_mg_to_fixed16(-1000) == -65536);
}

static void
test_cycle_and_intervals(void)
{
	/* Full 4-way cycle wraparound: 0 -> 1 -> 2 -> 3 -> 0 -> 1 */
	int cur = WUJI_ORIENT_PORTRAIT;
	cur = wuji_accel_next_orient(cur);
	assert(cur == WUJI_ORIENT_LANDSCAPE_LEFT);
	cur = wuji_accel_next_orient(cur);
	assert(cur == WUJI_ORIENT_PORTRAIT_UPSIDE_DOWN);
	cur = wuji_accel_next_orient(cur);
	assert(cur == WUJI_ORIENT_LANDSCAPE_RIGHT);
	cur = wuji_accel_next_orient(cur);
	assert(cur == WUJI_ORIENT_PORTRAIT);
	cur = wuji_accel_next_orient(cur);
	assert(cur == WUJI_ORIENT_LANDSCAPE_LEFT);

	/* Resuming from paused (-1) or invalid goes cleanly to Portrait (0) */
	assert(wuji_accel_next_orient(WUJI_ORIENT_DISABLED) == WUJI_ORIENT_PORTRAIT);
	assert(wuji_accel_next_orient(-99) == WUJI_ORIENT_PORTRAIT);
	assert(wuji_accel_next_orient(42)  == WUJI_ORIENT_PORTRAIT);

	/* Report interval clamping (raw + screen-on keep-alive floor) */
	assert(wuji_accel_clamp_interval_us(0U)      == 0U);
	assert(wuji_accel_clamp_interval_us(1000U)   == WUJI_ACCEL_MIN_INTERVAL_US);
	assert(wuji_accel_clamp_interval_us(40000U)  == 40000U);
	assert(wuji_accel_clamp_interval_us(250000U) == WUJI_ACCEL_MAX_INTERVAL_US);
	assert(wuji_accel_clamp_active_interval_us(0U, true)      == WUJI_ACCEL_IDLE_FLOOR_US);
	assert(wuji_accel_clamp_active_interval_us(0U, false)     == 0U);
	assert(wuji_accel_clamp_active_interval_us(1000U, true)   == WUJI_ACCEL_MIN_INTERVAL_US);
	assert(wuji_accel_clamp_active_interval_us(40000U, true)  == 40000U);
	assert(wuji_accel_clamp_active_interval_us(250000U, true) == WUJI_ACCEL_MAX_INTERVAL_US);

	/* CoreMotion orientation usage mapping */
	assert(wuji_accel_orient_to_cm_usage(WUJI_ORIENT_PORTRAIT)             == 0x65U);
	assert(wuji_accel_orient_to_cm_usage(WUJI_ORIENT_LANDSCAPE_LEFT)       == 0x67U);
	assert(wuji_accel_orient_to_cm_usage(WUJI_ORIENT_PORTRAIT_UPSIDE_DOWN) == 0x66U);
	assert(wuji_accel_orient_to_cm_usage(WUJI_ORIENT_LANDSCAPE_RIGHT)      == 0x68U);
	assert(wuji_accel_orient_to_cm_usage(WUJI_ORIENT_DISABLED)             == 0x64U);
	assert(wuji_accel_orient_to_cm_usage(-99)                              == 0x64U);
	assert(wuji_accel_orient_to_cm_usage(42)                               == 0x64U);
}

static char *
read_json_fixture(size_t *len_out)
{
	static const char *const kPaths[] = {
		"scripts/hid-event-service-24A446.json",
		"../scripts/hid-event-service-24A446.json",
		"/home/lev/unixnu-work/UniXNU-wuji/scripts/hid-event-service-24A446.json"
	};
	FILE *fp = NULL;
	for (size_t i = 0U; i < sizeof(kPaths) / sizeof(kPaths[0]); ++i) {
		fp = fopen(kPaths[i], "rb");
		if (fp) {
			break;
		}
	}
	assert(fp != NULL);
	assert(fseek(fp, 0, SEEK_END) == 0);
	long sz = ftell(fp);
	assert(sz > 1000 && sz < 1024 * 1024);
	assert(fseek(fp, 0, SEEK_SET) == 0);
	char *buf = (char *)malloc((size_t)sz + 1U);
	assert(buf != NULL);
	assert(fread(buf, 1U, (size_t)sz, fp) == (size_t)sz);
	buf[sz] = '\0';
	fclose(fp);
	*len_out = (size_t)sz;
	return buf;
}

static void
test_24a446_json_schema_and_slots(void)
{
	size_t len = 0U;
	char *json = read_json_fixture(&len);
	assert(len > 5000U);

	/* Required top-level metadata verified against 24A446 kernelcache */
	assert(strstr(json, "\"kernelcache_sha256\": \"38e6d9fa5f789b8228f4617ef4c6d2a3fd8ab564abdc9b62920f1db53fc1780a\"") != NULL);
	assert(strstr(json, "\"collection_slide\": \"0x1f000000000\"") != NULL);
	assert(strstr(json, "\"vtable\": \"0xfffffe000834e758\"") != NULL);
	assert(strstr(json, "\"instance_size\": \"0xc8\"") != NULL);
	assert(strstr(json, "\"base_slots\": 168") != NULL);

	/* Required IOHIDEventService & IOHIDEvent factory bindings */
	assert(strstr(json, "\"__ZN17IOHIDEventServiceC2EPK11OSMetaClass\": \"0xfffffe000a1da618\"") != NULL);
	assert(strstr(json, "\"__ZN17IOHIDEventServiceD2Ev\": \"0xfffffe000a1da650\"") != NULL);
	assert(strstr(json, "\"__ZN17IOHIDEventService10gMetaClassE\": \"0xfffffe000bb413b8\"") != NULL);
	assert(strstr(json, "\"__ZTV17IOHIDEventService\": \"0xfffffe000834e748\"") != NULL);
	assert(strstr(json, "\"__ZN10IOHIDEvent18accelerometerEventEyiiijjjj\": \"0xfffffe000a1e6ff4\"") != NULL);
	assert(strstr(json, "\"__ZN10IOHIDEvent9gyroEventEyiiijjjj\": \"0xfffffe000a1e7054\"") != NULL);
	assert(strstr(json, "\"__ZN10IOHIDEvent16orientationEventEyjj\": \"0xfffffe000a1e8558\"") != NULL);
	assert(strstr(json, "\"__ZN10IOHIDEvent18vendorDefinedEventEyjjjPhjj\": \"0xfffffe000a1e7f18\"") != NULL);
	assert(strstr(json, "\"__ZN10IOHIDEvent11appendChildEPS_\": \"0xfffffe000a1e8900\"") != NULL);
	assert(strstr(json, "\"__ZN10IOHIDEvent15setIntegerValueEjij\": \"0xfffffe000a1ec9e8\"") != NULL);

	/* Parse every slot [va, div] inside "slots": [ ... ] and verify exact 219-slot layout */
	const char *slots_pos = strstr(json, "\"slots\":");
	assert(slots_pos != NULL);
	const char *bindings_pos = strstr(slots_pos, "\"bindings\":");
	assert(bindings_pos != NULL);

	uint64_t slot_va[256];
	uint32_t slot_div[256];
	size_t   slot_cnt = 0U;

	const char *cur = slots_pos;
	while (cur < bindings_pos) {
		const char *open = strchr(cur, '[');
		if (!open || open >= bindings_pos) {
			break;
		}
		const char *q1 = strchr(open + 1, '"');
		const char *next_open = strchr(open + 1, '[');
		if (next_open && next_open < q1) {
			cur = next_open;
			continue;
		}
		if (!q1 || q1 >= bindings_pos) {
			break;
		}
		char *end1 = NULL;
		uint64_t va = strtoull(q1 + 1, &end1, 16);
		assert(end1 && *end1 == '"');
		const char *q2 = strchr(end1 + 1, '"');
		assert(q2 && q2 < bindings_pos);
		char *end2 = NULL;
		uint64_t div = strtoull(q2 + 1, &end2, 16);
		assert(end2 && *end2 == '"');

		assert(slot_cnt < 256U);
		assert((va & 0xFFFFFE0000000000ULL) == 0xFFFFFE0000000000ULL);
		assert(div > 0ULL && div <= 0xFFFFULL);
		slot_va[slot_cnt]  = va;
		slot_div[slot_cnt] = (uint32_t)div;
		slot_cnt++;
		cur = end2 + 1;
	}

	assert(slot_cnt == 219U);

	/* Verify key IOHIDEventService vtable slots (matches 24A446 disassembly) */
	assert(slot_va[0]   == 0xfffffe000a1da658ULL && slot_div[0]   == 0x3771U);
	assert(slot_va[1]   == 0xfffffe000a1da660ULL && slot_div[1]   == 0x56b7U);
	assert(slot_va[7]   == 0xfffffe000a1da6c0ULL && slot_div[7]   == 0xfffcU);
	assert(slot_va[14]  == 0xfffffe000a1dd050ULL && slot_div[14]  == 0xedc5U);
	assert(slot_va[44]  == 0xfffffe000a1dcc4cULL && slot_div[44]  == 0x7c85U);
	assert(slot_va[86]  == 0xfffffe000a1da7c4ULL && slot_div[86]  == 0x3c68U);
	assert(slot_va[87]  == 0xfffffe000a1dc3a4ULL && slot_div[87]  == 0xb085U);
	assert(slot_va[168] == 0xfffffe000a1dd65cULL && slot_div[168] == 0x96c3U);
	assert(slot_va[169] == 0xfffffe000a1dd668ULL && slot_div[169] == 0x4cb5U);
	assert(slot_va[170] == 0xfffffe000a1dd670ULL && slot_div[170] == 0x19b8U);
	assert(slot_va[178] == 0xfffffe000a1dd750ULL && slot_div[178] == 0xae57U);
	assert(slot_va[180] == 0xfffffe000a1ddcf8ULL && slot_div[180] == 0x5299U);
	assert(slot_va[190] == 0xfffffe000a1de180ULL && slot_div[190] == 0xefa8U);
	assert(slot_va[191] == 0xfffffe000a1de468ULL && slot_div[191] == 0x9835U);
	assert(slot_va[198] == 0xfffffe000a1df6fcULL && slot_div[198] == 0x1134U);
	assert(slot_va[199] == 0xfffffe000a1df9a8ULL && slot_div[199] == 0x7ecaU);
	assert(slot_va[200] == 0xfffffe000a1dfad8ULL && slot_div[200] == 0xf128U);

	free(json);
}

int
main(void)
{
	test_gravity_mapping();
	test_cycle_and_intervals();
	test_24a446_json_schema_and_slots();
	printf("PASS: test_wuji_accel (orientation->gravity Q16.16, 4-way cycle wraparound, and 24A446 219-slot ABI fixture)\n");
	return 0;
}
