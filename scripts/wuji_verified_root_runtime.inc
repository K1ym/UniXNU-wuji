/* Included only in wuji_ufs.c, after its read-only file-block transport. */
extern const struct vr_crypto vr_xnu_crypto;
extern int wuji_owner_crypto_ready(void);
extern int wuji_owner_publish_mounted_boot_manifest(const char *cache_path);
static struct {
    uint8_t *envelope;
    size_t envelope_bytes;
    struct vr_view view;
    uint8_t envelope_sha384[48];
    int authenticated;
} wuji_vr[2];

/* Scan accounting (mach absolute time): where the full scan spends its time. */
static uint64_t wuji_vr_read_abs, wuji_vr_sha_abs, wuji_vr_scan_bytes, wuji_vr_next_report;
#define WUJI_VR_REPORT_BYTES (1ULL << 30)
static uint64_t wuji_vr_ms(uint64_t abs)
{
    uint64_t ns;
    absolutetime_to_nanoseconds(abs, &ns);
    return ns / 1000000;
}
static int wuji_vr_hash(const void *p, size_t n, uint8_t out[32])
{
    uint64_t t0 = mach_absolute_time();
    int ok = wuji_owner_crypto_ready() && vr_xnu_crypto.sha256 &&
        vr_xnu_crypto.sha256(p, n, out);
    wuji_vr_sha_abs += mach_absolute_time() - t0;
    return ok;
}
static int wuji_vr_rsa(const uint8_t key[VR_KEY_BYTES], const uint8_t digest[32],
    const uint8_t signature[VR_SIGNATURE_BYTES])
{
    return wuji_owner_crypto_ready() && vr_xnu_crypto.rsa3072_sha256 &&
        vr_xnu_crypto.rsa3072_sha256(key, digest, signature);
}
static const struct vr_crypto wuji_vr_crypto = {wuji_vr_hash, wuji_vr_rsa};
static int wuji_vr_read(void *ctx, uint64_t block, uint32_t count, uint8_t *dst)
{
    uint64_t t0;
    int ok;
    (void)ctx;
    if (!(count && count <= DATA_BYTES / VR_BLOCK_BYTES &&
        block < WUJI_UFS_IMAGE_BLOCKS && count <= WUJI_UFS_IMAGE_BLOCKS - block)) return 0;
    t0 = mach_absolute_time();
    ok = ufs_read_file_blocks(block, count, dst) == 0;
    wuji_vr_read_abs += mach_absolute_time() - t0;
    wuji_vr_scan_bytes += (uint64_t)count * VR_BLOCK_BYTES;
    if (wuji_vr_scan_bytes >= wuji_vr_next_report) {
        wuji_vr_next_report += WUJI_VR_REPORT_BYTES;
        wuji_ufs_hex("vr: progress MiB", wuji_vr_scan_bytes >> 20);
    }
    return ok;
}
static int wuji_vr_begin(void *ctx)
{
    if (!wuji_owner_crypto_ready()) return 0;
    SHA256_Init((SHA256_CTX *)ctx); return 1;
}
static int wuji_vr_update(void *ctx, const void *p, size_t n)
{
    uint64_t t0;
    if (!wuji_owner_crypto_ready()) return 0;
    t0 = mach_absolute_time();
    SHA256_Update((SHA256_CTX *)ctx, p, n);
    wuji_vr_sha_abs += mach_absolute_time() - t0;
    return 1;
}
static int wuji_vr_end(void *ctx, uint8_t digest[32])
{
    if (!wuji_owner_crypto_ready()) return 0;
    SHA256_Final(digest, (SHA256_CTX *)ctx); return 1;
}
static void wuji_vr_discard(void)
{
    for (unsigned i = 0; i < 2; ++i) {
        wuji_vr[i].authenticated = 0;
        bzero(&wuji_vr[i].view, sizeof(wuji_vr[i].view));
        if (wuji_vr[i].envelope)
            kmem_free(kernel_map, (vm_offset_t)wuji_vr[i].envelope, wuji_vr[i].envelope_bytes);
        wuji_vr[i].envelope = NULL;
        wuji_vr[i].envelope_bytes = 0;
        bzero(wuji_vr[i].envelope_sha384, 48);
    }
}
/* Probe holds wuji_ufs_lock; no published reader or logger can use bounce. */
static int wuji_vr_authenticate(void)
{
    const uint8_t *prefix[2] = {wuji_vr_prefix_0, wuji_vr_prefix_1};
    const uint8_t *expected[2] = {wuji_vr_envelope_sha384_0, wuji_vr_envelope_sha384_1};
    uint8_t digest[32];
    const char *phase = "header";
    wuji_vr_discard();
    if (!wuji_owner_crypto_ready()) {
        wuji_fbcon_mark("vr: crypto not ready\n");
        return EAUTH;
    }
    if (
        WUJI_VR_SOURCE_BYTES != WUJI_UFS_IMAGE_BLOCKS * WUJI_UFS_BLOCK ||
        !wuji_vr_hash(wuji_ufs.bounce, 4096, digest) ||
        !pv_same(digest, wuji_vr_header_sha256, 32) ||
        pv_le(wuji_ufs.bounce + 8, 4) != 1 ||
        pv_le(wuji_ufs.bounce + 12, 4) != 2 ||
        pv_le(wuji_ufs.bounce + 16, 8) != WUJI_VR_SOURCE_BYTES) goto fail;
    for (unsigned i = 0; i < 2; ++i) {
        const uint8_t *e = wuji_ufs.bounce + 24 + 128 * i;
        if (!pv_geometry_valid(&wuji_vr_geometry[i], WUJI_VR_SOURCE_BYTES) ||
            pv_le(e + 32, 8) != wuji_vr_geometry[i].raw_base ||
            pv_le(e + 40, 8) != wuji_vr_geometry[i].raw_bytes) goto fail;
    }
    if (wuji_vr_geometry[0].raw_base + wuji_vr_geometry[0].raw_bytes >
        wuji_vr_geometry[1].raw_base) goto fail;
    for (unsigned i = 0; i < 2; ++i) {
        const struct pv_geometry *g = &wuji_vr_geometry[i];
        uint64_t count = g->raw_bytes / VR_BLOCK_BYTES + (g->raw_bytes % VR_BLOCK_BYTES != 0);
        size_t bytes = PV_PREFIX_BYTES + (size_t)count * 32;
        vm_offset_t va = 0;
        SHA256_CTX context;
        SHA384_CTX manifest_context;
        struct pv_io io = {&context, wuji_vr_read, wuji_vr_begin, wuji_vr_update, wuji_vr_end};
        uint64_t started = mach_absolute_time(), elapsed;
        wuji_ufs_hex("vr: scan begin window", i);
        wuji_vr_read_abs = wuji_vr_sha_abs = 0;
        if (i == 0) {
            wuji_vr_scan_bytes = 0;
            wuji_vr_next_report = WUJI_VR_REPORT_BYTES;
        }
        phase = "allocation";
        if (count > (SIZE_MAX - PV_PREFIX_BYTES) / 32 ||
            kmem_alloc(kernel_map, &va, bytes, KMA_NONE, VM_KERN_MEMORY_BSD) != KERN_SUCCESS || !va) goto fail;
        wuji_vr[i].envelope = (uint8_t *)va;
        wuji_vr[i].envelope_bytes = bytes;
        phase = "rebuild authentication";
        if (!pv_rebuild(g, WUJI_VR_SOURCE_BYTES, prefix[i], wuji_vr_key,
            (uint8_t *)va, bytes, wuji_ufs.bounce, DATA_BYTES, &io,
            &wuji_vr_crypto, &wuji_vr[i].view)) goto fail;
        phase = "envelope crypto readiness";
        if (!wuji_owner_crypto_ready()) goto fail;
        SHA384_Init(&manifest_context);
        if (!wuji_owner_crypto_ready()) goto fail;
        SHA384_Update(&manifest_context, (const void *)va, bytes);
        if (!wuji_owner_crypto_ready()) goto fail;
        SHA384_Final(wuji_vr[i].envelope_sha384, &manifest_context);
        phase = "envelope digest mismatch";
        if (!pv_same(wuji_vr[i].envelope_sha384, expected[i], 48)) goto fail;
        absolutetime_to_nanoseconds(mach_absolute_time() - started, &elapsed);
        wuji_ufs_hex("vr: scan done window", i);
        wuji_ufs_hex("vr: scan elapsed ms", elapsed / 1000000);
        wuji_ufs_hex("vr: scan read ms", wuji_vr_ms(wuji_vr_read_abs));
        wuji_ufs_hex("vr: scan sha256 ms", wuji_vr_ms(wuji_vr_sha_abs));
    }
    wuji_vr[0].authenticated = wuji_vr[1].authenticated = 1;
    wuji_fbcon_mark("vr: both windows authenticated\n");
    return 0;
fail:
    wuji_fbcon_mark("vr: failed ");
    wuji_fbcon_mark(phase);
    wuji_fbcon_mark("\n");
    wuji_ufs_hex("vr: error", EAUTH);
    wuji_vr_discard();
    return EAUTH;
}
static int wuji_vr_verify(unsigned window, uint64_t file_block, uint32_t count, const uint8_t *data)
{
    return window < 2 && wuji_vr[window].authenticated &&
        pv_verify_range(&wuji_vr_geometry[window], &wuji_vr[window].view,
            file_block, count, data, &wuji_vr_crypto);
}
static int wuji_vr_hex(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
int wuji_verified_block_manifest_sha384(dev_t device, const char *actual_volume_uuid, uint8_t out[48]);
int wuji_verified_block_manifest_sha384(dev_t device, const char *actual_volume_uuid, uint8_t out[48])
{
    uint8_t uuid[16];
    unsigned byte = 0;
    int w = minor(device);
    if (out) bzero(out, 48);
    if (!out || !actual_volume_uuid || !wuji_ufs.ready || w < 0 || w > 1 ||
        major(device) != wuji_ufs.bmajor || !wuji_ufs.win[w].valid ||
        !wuji_vr[w].authenticated || wuji_vr[w].view.generation != 1 ||
        strnlen(actual_volume_uuid, 37) != 36) return 0;
    for (unsigned pos = 0; pos < 36;) {
        if (pos == 8 || pos == 13 || pos == 18 || pos == 23) {
            if (actual_volume_uuid[pos++] != '-') return 0;
        } else {
            int hi = wuji_vr_hex(actual_volume_uuid[pos++]);
            int lo = wuji_vr_hex(actual_volume_uuid[pos++]);
            if (hi < 0 || lo < 0) return 0;
            uuid[byte++] = (uint8_t)((hi << 4) | lo);
        }
    }
    if (!pv_same(uuid, wuji_vr[w].view.volume_uuid, 16)) return 0;
    bcopy(wuji_vr[w].envelope_sha384, out, 48);
    return 1;
}
