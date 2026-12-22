/* SPDX-License-Identifier: MIT */
/*
 * WUJI launchd job policy (fix12): pure, host-testable builder of
 * /private/var/db/com.apple.xpc.launchd/disabled.plist.
 *
 * Ported from UniXNU-sheng package/BootWatchdogPolicy.c (MIT). The kernel writes the result
 * after the Data volume mounts and before the unchanged launchd exec (patch 0015), so that
 * `disable-watchdogd=1`, `lite=1`, `disable-jobs=` and `enable-jobs=` take effect on wuji.
 * This file is duplicated byte-for-byte as bsd/kern/wuji_launch_policy.h by
 * patches/xnu-12377/0015-wuji-launch-policy.patch; tests/test_wuji_launch_policy.c checks both.
 */
#ifndef WUJI_LAUNCH_POLICY_H
#define WUJI_LAUNCH_POLICY_H

#include <stddef.h>

#define WUJI_LAUNCH_POLICY_MAX     8192
#define WUJI_LAUNCH_POLICY_EINVAL  22
#define WUJI_LAUNCH_POLICY_ENOSPC  28

static const char wuji_launch_policy_head[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\"><dict>";
static const char wuji_launch_policy_tail[] = "</dict></plist>\n";

/*
 * lite=1: the job list sheng qualified on iPadOS 27.0.1 (24A446) hardware. identityservicesd,
 * locationd and CommCenter form a cycle of synchronous XPC waits; fairplayd.A2 is KeepAlive and
 * exits at once; with fairplayd.A2 and adid enabled SpringBoard does not finish starting (sheng
 * usb record); coreduetd and PerfPowerServices burn CPU for the whole boot. cameracaptured is
 * sheng's built-in default (no camera: it holds a GPU client and retries every 5 s).
 */
static const char wuji_launch_policy_lite_jobs[] =
    "com.apple.identityservicesd,com.apple.locationd,com.apple.CommCenter,"
    "com.apple.photoanalysisd,com.apple.mediaanalysisd,com.apple.mediastream.mstreamd,com.apple.icloud.searchpartyd,"
    "com.apple.findmy.findmybeaconingd,com.apple.familycircled,com.apple.financed,com.apple.softwareupdateservicesd,"
    "com.apple.ndoagent,com.apple.biomesyncd,com.apple.email.maild,com.apple.amsengagementd,com.apple.adid,com.apple.eyereliefd,"
    "com.apple.fairplayd.A2,com.apple.passd,com.apple.mobile.obliteration,com.apple.coreduetd,"
    "com.apple.PerfPowerServices,com.apple.PerfPowerServicesExtended,com.apple.perfpowermetricd,com.apple.siriinferenced,"
    "com.apple.siriknowledged,com.apple.siriactionsd,com.apple.duetexpertd,com.apple.modelcatalogd,"
    "com.apple.cameracaptured,com.apple.aonsensed,"
    "com.apple.tailspind,com.apple.hangreporter,com.apple.corecaptured,com.apple.analyticsd,com.apple.coresymbolicationd,"
    "com.apple.ReportCrash,com.apple.lskdd,com.apple.prngseedd,com.apple.nfcd,com.apple.seld,"
    "com.apple.modelmanagerd,com.apple.generativeexperiencesd,com.apple.privatecloudcomputed,com.apple.intelligencetasksd,"
    "com.apple.biomed,com.apple.triald,com.apple.triald.system,com.apple.osanalytics.osanalyticshelper,"
    "com.apple.spindump,com.apple.symptomsd,com.apple.suggestd,com.apple.proactiveeventtracker,com.apple.homed,"
    "com.apple.UsageTrackingAgent,com.apple.manageddeviced,com.apple.rtcreportingd,com.apple.watchlistd,"
    "com.apple.finhealthd,com.apple.remotemanagementd,com.apple.DumpPanic,com.apple.adprivacyd,"
    "com.apple.milod,com.apple.corerepaird,com.apple.diagnosticd";
/* lite=2 also disables the icon service (icons lose their artwork; diagnosis only). */
static const char wuji_launch_policy_lite2_jobs[] = "com.apple.iconservices.iconservicesagent";

struct wuji_launch_policy_out {
	char  *buf;
	size_t cap;
	size_t len;
};

static inline int
wuji_launch_policy_put(struct wuji_launch_policy_out *o, const char *s, size_t n)
{
	if (n >= o->cap || o->len >= o->cap - n) {
		return WUJI_LAUNCH_POLICY_ENOSPC;
	}
	for (size_t i = 0; i < n; i++) {
		o->buf[o->len + i] = s[i];
	}
	o->len += n;
	o->buf[o->len] = '\0';
	return 0;
}

/* Labels are launchd job labels: letters, digits, '.', '-', '_' separated by ','. */
static inline int
wuji_launch_policy_list_ok(const char *list)
{
	if (!list) {
		return 1;
	}
	for (const char *c = list; *c; ++c) {
		if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') ||
		    *c == '.' || *c == '-' || *c == '_' || *c == ',')) {
			return 0;
		}
	}
	return 1;
}

static inline int
wuji_launch_policy_append_list(struct wuji_launch_policy_out *o, const char *list, int disabled)
{
	static const char key_open[] = "<key>";
	static const char val_true[] = "</key><true/>";
	static const char val_false[] = "</key><false/>";
	if (!list) {
		return 0;
	}
	const char *c = list;
	while (*c) {
		const char *e = c;
		while (*e && *e != ',') {
			e++;
		}
		if (e > c) {
			int error = wuji_launch_policy_put(o, key_open, sizeof(key_open) - 1);
			if (!error) {
				error = wuji_launch_policy_put(o, c, (size_t)(e - c));
			}
			if (!error) {
				error = disabled ? wuji_launch_policy_put(o, val_true, sizeof(val_true) - 1)
				                 : wuji_launch_policy_put(o, val_false, sizeof(val_false) - 1);
			}
			if (error) {
				return error;
			}
		}
		c = *e ? e + 1 : e;
	}
	return 0;
}

/* True when the boot arguments ask for any policy at all; otherwise the existing file is left alone. */
static inline int
wuji_launch_policy_wanted(int disable_watchdogd, int lite, const char *disable_jobs, const char *enable_jobs)
{
	return disable_watchdogd == 1 || lite == 1 || lite == 2 ||
	       (disable_jobs && disable_jobs[0]) || (enable_jobs && enable_jobs[0]);
}

/*
 * Build the plist into buf (NUL terminated). enable-jobs entries come last, so a label that is
 * both disabled and enabled ends up enabled (launchd keeps the last duplicate key).
 * Returns 0, WUJI_LAUNCH_POLICY_EINVAL (bad label characters) or WUJI_LAUNCH_POLICY_ENOSPC.
 */
static inline int
wuji_launch_policy_build(char *buf, size_t cap, int disable_watchdogd, int lite,
    const char *disable_jobs, const char *enable_jobs, size_t *len_out)
{
	struct wuji_launch_policy_out o = { buf, cap, 0 };
	if (len_out) {
		*len_out = 0;
	}
	if (!buf || cap < 2) {
		return WUJI_LAUNCH_POLICY_ENOSPC;
	}
	buf[0] = '\0';
	if (!wuji_launch_policy_list_ok(disable_jobs) || !wuji_launch_policy_list_ok(enable_jobs)) {
		return WUJI_LAUNCH_POLICY_EINVAL;
	}
	if (lite != 1 && lite != 2) {
		lite = 0;
	}
	int error = wuji_launch_policy_put(&o, wuji_launch_policy_head, sizeof(wuji_launch_policy_head) - 1);
	if (!error && disable_watchdogd == 1) {
		error = wuji_launch_policy_append_list(&o, "com.apple.watchdogd", 1);
	}
	if (!error && lite) {
		error = wuji_launch_policy_append_list(&o, wuji_launch_policy_lite_jobs, 1);
	}
	if (!error && lite == 2) {
		error = wuji_launch_policy_append_list(&o, wuji_launch_policy_lite2_jobs, 1);
	}
	if (!error) {
		error = wuji_launch_policy_append_list(&o, disable_jobs, 1);
	}
	if (!error) {
		error = wuji_launch_policy_append_list(&o, enable_jobs, 0);
	}
	if (!error) {
		error = wuji_launch_policy_put(&o, wuji_launch_policy_tail, sizeof(wuji_launch_policy_tail) - 1);
	}
	if (len_out) {
		*len_out = error ? 0 : o.len;
	}
	return error;
}

#endif /* WUJI_LAUNCH_POLICY_H */
