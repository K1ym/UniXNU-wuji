/* Weak stubs for optional GPU / DPU / trace hooks not enabled on wuji r8.
 * All native_legacy_* probe and callback entry points live in wuji_legacy_display_probe.cpp. */

__attribute__((weak)) long native_adreno_arm_display_watch(void) { return 0; }
__attribute__((weak)) long native_adreno_disarm_display_watch(void) { return 0; }
__attribute__((weak)) long native_adreno_fences(void) { return 0; }
__attribute__((weak)) long native_adreno_fences_detail(void) { return 0; }
__attribute__((weak)) long native_adreno_register_display_wake(void) { return 0; }
__attribute__((weak)) long native_adreno_surface_fence(void) { return 0; }
__attribute__((weak)) long native_gpu_trace_enabled(void) { return 0; }
__attribute__((weak)) long native_gpu_trace_record(void) { return 0; }
__attribute__((weak)) long native_ufs_dpu_map(void) { return 0; }
__attribute__((weak)) long native_ufs_dpu_state(void) { return 0; }

__attribute__((weak)) void wuji_input_get_stats(unsigned *a, unsigned *b, unsigned *c) { if (a) *a = 0; if (b) *b = 0; if (c) *c = 0; }

__attribute__((weak)) void wuji_input_dump_summary(void) {}
__attribute__((weak)) void wuji_usb_cdc_dump_summary(void) {}
