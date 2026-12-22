/* SPDX-License-Identifier: MIT */
/* Host ASan+UBSan unit tests for the wuji launchd job policy builder (fix12). */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "wuji_launch_policy.h"

static int
count(const char *hay, const char *needle)
{
	int n = 0;
	for (const char *p = strstr(hay, needle); p; p = strstr(p + 1, needle)) {
		n++;
	}
	return n;
}

static void
test_nothing_wanted(void)
{
	assert(!wuji_launch_policy_wanted(0, 0, "", ""));
	assert(!wuji_launch_policy_wanted(0, 0, NULL, NULL));
	assert(!wuji_launch_policy_wanted(2, 3, "", "")); /* only the documented values count */
	assert(wuji_launch_policy_wanted(1, 0, "", ""));
	assert(wuji_launch_policy_wanted(0, 1, "", ""));
	assert(wuji_launch_policy_wanted(0, 2, "", ""));
	assert(wuji_launch_policy_wanted(0, 0, "com.apple.x", ""));
	assert(wuji_launch_policy_wanted(0, 0, "", "com.apple.x"));
}

static void
test_watchdogd_only(void)
{
	char buf[WUJI_LAUNCH_POLICY_MAX];
	size_t len = 0;
	assert(wuji_launch_policy_build(buf, sizeof(buf), 1, 0, "", "", &len) == 0);
	assert(len == strlen(buf));
	assert(strncmp(buf, "<?xml version=\"1.0\"", 19) == 0);
	assert(strstr(buf, "<plist version=\"1.0\"><dict><key>com.apple.watchdogd</key><true/></dict></plist>\n"));
	assert(count(buf, "<key>") == 1);
}

static void
test_lite_lists(void)
{
	char buf[WUJI_LAUNCH_POLICY_MAX];
	size_t len = 0;
	assert(wuji_launch_policy_build(buf, sizeof(buf), 1, 1, "", "", &len) == 0);
	/* The jobs sheng's record names as required for SpringBoard and lockdownd on 24A446. */
	static const char *const must[] = {
		"com.apple.watchdogd", "com.apple.identityservicesd", "com.apple.CommCenter",
		"com.apple.fairplayd.A2", "com.apple.adid", "com.apple.coreduetd", "com.apple.PerfPowerServices",
		"com.apple.cameracaptured", "com.apple.passd", "com.apple.aonsensed",
		"com.apple.tailspind", "com.apple.hangreporter", "com.apple.corecaptured", "com.apple.analyticsd",
		"com.apple.coresymbolicationd", "com.apple.ReportCrash", "com.apple.lskdd", "com.apple.prngseedd",
		"com.apple.nfcd", "com.apple.seld", "com.apple.modelmanagerd", "com.apple.generativeexperiencesd",
		"com.apple.privatecloudcomputed", "com.apple.intelligencetasksd", "com.apple.biomed", "com.apple.triald",
		"com.apple.triald.system", "com.apple.osanalytics.osanalyticshelper",
		"com.apple.spindump", "com.apple.symptomsd", "com.apple.suggestd", "com.apple.proactiveeventtracker",
		"com.apple.homed", "com.apple.UsageTrackingAgent", "com.apple.diagnosticd",
	};
	for (size_t i = 0; i < sizeof(must) / sizeof(must[0]); i++) {
		char key[128];
		snprintf(key, sizeof(key), "<key>%s</key><true/>", must[i]);
		assert(count(buf, key) == 1);
	}
	/* Daily-use services must never be in the lite list. */
	static const char *const never[] = {
		"com.apple.SpringBoard", "com.apple.backboardd", "com.apple.mobile.lockdown", "com.apple.configd",
		"com.apple.iconservices.iconservicesagent", "com.apple.mobileactivationd", "com.apple.usb", "com.apple.lsd", "com.apple.fskitd", "com.apple.locationd",
	};
	for (size_t i = 0; i < sizeof(never) / sizeof(never[0]); i++) {
		assert(!strstr(buf, never[i]));
	}
	assert(count(buf, "<key>") == count(buf, "</key><true/>"));
	assert(count(buf, "<false/>") == 0);
	size_t lite1 = len;
	printf("lite=1 plist bytes: %zu / %d\n", lite1, WUJI_LAUNCH_POLICY_MAX);

	assert(wuji_launch_policy_build(buf, sizeof(buf), 1, 2, "", "", &len) == 0);
	assert(len > lite1);
	assert(count(buf, "<key>com.apple.iconservices.iconservicesagent</key><true/>") == 1);
	printf("lite=2 plist bytes: %zu / %d\n", len, WUJI_LAUNCH_POLICY_MAX);

	/* Unknown lite values mean no lite list. */
	assert(wuji_launch_policy_build(buf, sizeof(buf), 0, 7, "", "", &len) == 0);
	assert(count(buf, "<key>") == 0);
}

static void
test_disable_enable_order(void)
{
	char buf[WUJI_LAUNCH_POLICY_MAX];
	size_t len = 0;
	assert(wuji_launch_policy_build(buf, sizeof(buf), 0, 1, "com.apple.customjob1,,com.apple.customjob2,",
	    "com.apple.CommCenter", &len) == 0);
	assert(count(buf, "<key>com.apple.customjob1</key><true/>") == 1);
	assert(count(buf, "<key>com.apple.customjob2</key><true/>") == 1);
	assert(count(buf, "<key></key>") == 0); /* empty items are skipped */
	/* enable-jobs wins: its entry is the last duplicate. */
	const char *off = strstr(buf, "<key>com.apple.CommCenter</key><true/>");
	const char *on = strstr(buf, "<key>com.apple.CommCenter</key><false/>");
	assert(off && on && on > off);
	assert(strstr(on, "</dict></plist>\n") == on + strlen("<key>com.apple.CommCenter</key><false/>"));
}

static void
test_rejects_markup_and_overflow(void)
{
	char buf[WUJI_LAUNCH_POLICY_MAX];
	size_t len = 123;
	assert(wuji_launch_policy_build(buf, sizeof(buf), 1, 1, "com.apple.x</key><false/>", "", &len) == WUJI_LAUNCH_POLICY_EINVAL);
	assert(len == 0 && buf[0] == '\0');
	assert(wuji_launch_policy_build(buf, sizeof(buf), 1, 1, "", "a b", &len) == WUJI_LAUNCH_POLICY_EINVAL);
	assert(wuji_launch_policy_build(buf, sizeof(buf), 1, 1, "a/b", "", &len) == WUJI_LAUNCH_POLICY_EINVAL);

	/* Every capacity below the needed one fails cleanly and never writes past cap (ASan checks the heap block). */
	size_t need = 0;
	assert(wuji_launch_policy_build(buf, sizeof(buf), 1, 2, "com.apple.a,com.apple.b", "com.apple.c", &need) == 0);
	assert(need > 1000 && need < WUJI_LAUNCH_POLICY_MAX - 512); /* room left for 2 x 255-byte boot-arg lists */
	for (size_t cap = 0; cap <= need + 1; cap++) {
		char *small = malloc(cap ? cap : 1);
		assert(small);
		int rc = wuji_launch_policy_build(small, cap, 1, 2, "com.apple.a,com.apple.b", "com.apple.c", &len);
		if (cap <= need) {
			assert(rc == WUJI_LAUNCH_POLICY_ENOSPC && len == 0);
		} else {
			assert(rc == 0 && len == need && small[len] == '\0');
		}
		free(small);
	}

	/* Worst case from the kernel: two full 255-byte boot-arg lists on top of lite=2 still fit. */
	char big[256];
	memset(big, 'a', sizeof(big) - 1);
	for (size_t i = 20; i < sizeof(big) - 1; i += 21) {
		big[i] = ',';
	}
	big[sizeof(big) - 1] = '\0';
	assert(wuji_launch_policy_build(buf, sizeof(buf), 1, 2, big, big, &len) == 0);
	assert(len < WUJI_LAUNCH_POLICY_MAX);
	printf("worst-case plist bytes (lite=2 + 2x255): %zu / %d\n", len, WUJI_LAUNCH_POLICY_MAX);
}

/* The kernel compiles bsd/kern/wuji_launch_policy.h from the patch: it must equal scripts/wuji_launch_policy.h. */
static char *
slurp(const char *path, size_t *len)
{
	FILE *f = fopen(path, "rb");
	if (!f) {
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	char *b = malloc((size_t)n + 1);
	assert(b && fread(b, 1, (size_t)n, f) == (size_t)n);
	b[n] = '\0';
	fclose(f);
	*len = (size_t)n;
	return b;
}

static void
test_patch_copy_matches(void)
{
	size_t hl = 0, pl = 0;
	char *hdr = slurp("scripts/wuji_launch_policy.h", &hl);
	char *patch = slurp("patches/xnu-12377/0015-wuji-launch-policy.patch", &pl);
	assert(hdr && patch);
	const char *at = strstr(patch, "+++ b/bsd/kern/wuji_launch_policy.h\n");
	assert(at);
	at = strchr(at, '\n') + 1;
	assert(strncmp(at, "@@ ", 3) == 0);
	at = strchr(at, '\n') + 1;
	char *copy = malloc(pl + 1);
	size_t cl = 0;
	assert(copy);
	while (*at == '+') {
		const char *eol = strchr(at, '\n');
		assert(eol);
		memcpy(copy + cl, at + 1, (size_t)(eol - at));
		cl += (size_t)(eol - at);
		at = eol + 1;
	}
	assert(cl == hl && memcmp(copy, hdr, hl) == 0);
	free(copy);
	free(patch);
	free(hdr);
}

int
main(void)
{
	test_nothing_wanted();
	test_watchdogd_only();
	test_lite_lists();
	test_disable_enable_order();
	test_rejects_markup_and_overflow();
	test_patch_copy_matches();
	printf("test_wuji_launch_policy: ALL PASS\n");
	return 0;
}
