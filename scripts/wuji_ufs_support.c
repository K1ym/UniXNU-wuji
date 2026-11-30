/*
 * WUJI UFS SUPPORT - board externs for wuji_ufs.c (offline bring-up stage).
 * fbcon markers degrade to printf; sc536/debugger gates closed; minimal static
 * log ring for the flush path; owner/APFS-synth hooks are weak ENOTSUP stubs
 * replaced as those stages land (records/m3/STATUS.md).
 */
#include <sys/types.h>
#include <libkern/libkern.h>
#include <sys/errno.h>
#include <string.h>

void wuji_fbcon_mark(const char *s);
void
wuji_fbcon_mark(const char *s)
{
	if (s) {
		printf("wuji: %s", s);
	}
}

volatile int wuji_sc536_trace_active = 0;
volatile unsigned int wuji_debugger_sync_clean = 0;

#define WUJI_LOG_RING_BYTES 65536U
static uint8_t wuji_log_ring[WUJI_LOG_RING_BYTES];
static volatile uint64_t wuji_log_ring_bytes;

uint64_t wuji_log_bytes(void);
uint64_t
wuji_log_bytes(void)
{
	return wuji_log_ring_bytes;
}

uint32_t wuji_log_ring_size(void);
uint32_t
wuji_log_ring_size(void)
{
	return WUJI_LOG_RING_BYTES;
}

void wuji_log_copy(uint64_t offset, void *dst, size_t len);
void
wuji_log_copy(uint64_t offset, void *dst, size_t len)
{
	if (!dst || offset >= WUJI_LOG_RING_BYTES) {
		return;
	}
	if (len > WUJI_LOG_RING_BYTES - (size_t)offset) {
		len = WUJI_LOG_RING_BYTES - (size_t)offset;
	}
	memcpy(dst, wuji_log_ring + offset, len);
}

__attribute__((weak)) void wuji_panic_snapshot_append_to_log(void) {}
__attribute__((weak)) int wuji_owner_crypto_ready(void) { return 0; }
__attribute__((weak)) int wuji_owner_publish_mounted_boot_manifest(const char *path)
{
	(void)path;
	return ENOTSUP;
}
__attribute__((weak)) int apfs_synth_mkdir(const char *path)
{
	(void)path;
	return ENOTSUP;
}
__attribute__((weak)) int apfs_synth_alias(const char *path, const char *target)
{
	(void)path;
	(void)target;
	return ENOTSUP;
}
