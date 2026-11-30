/* Pudding-only bounded adapter; original VerifiedRoot verifier is unchanged. */
#ifndef WUJI_VERIFIED_ROOT_H
#define WUJI_VERIFIED_ROOT_H
#include "verified_root.h"
#define PV_PREFIX_BYTES (VR_HEADER_BYTES + VR_SIGNATURE_BYTES)
#define PV_MAX_IMAGE_BYTES 6077580800ULL
struct pv_geometry { uint64_t raw_base, raw_bytes, slice_offset; };
struct pv_io {
    void *context;
    int (*read)(void *, uint64_t, uint32_t, uint8_t *);
    int (*begin)(void *);
    int (*update)(void *, const void *, size_t);
    int (*end)(void *, uint8_t[32]);
};
static uint64_t pv_le(const uint8_t *p, unsigned n)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < n; ++i) v |= (uint64_t)p[i] << (8 * i);
    return v;
}
static int pv_same(const uint8_t *a, const uint8_t *b, size_t n)
{
    uint8_t diff = 0;
    for (size_t i = 0; i < n; ++i) diff |= a[i] ^ b[i];
    return diff == 0;
}
static int pv_geometry_valid(const struct pv_geometry *g, uint64_t source_bytes)
{
    return g && g->raw_bytes && g->raw_bytes <= PV_MAX_IMAGE_BYTES &&
        !(g->raw_base % VR_BLOCK_BYTES) &&
        g->raw_base <= source_bytes && g->raw_bytes <= source_bytes - g->raw_base &&
        (g->raw_bytes + VR_BLOCK_BYTES - 1) / VR_BLOCK_BYTES <=
            (source_bytes - g->raw_base) / VR_BLOCK_BYTES &&
        g->slice_offset < g->raw_bytes;
}
/* Full fetched blocks are indexed relative to the original signed window. */
static int pv_verify_range(const struct pv_geometry *g, const struct vr_view *v,
    uint64_t file_block, uint32_t count, const uint8_t *data, const struct vr_crypto *crypto)
{
    uint64_t start;
    if (!g || !v || !data || !count || g->raw_base % VR_BLOCK_BYTES ||
        v->image_bytes != g->raw_bytes || v->generation != 1 ||
        file_block < g->raw_base / VR_BLOCK_BYTES) return 0;
    start = file_block - g->raw_base / VR_BLOCK_BYTES;
    if (start >= v->block_count || count > v->block_count - start) return 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t remaining = g->raw_bytes - (start + i) * VR_BLOCK_BYTES;
        size_t bytes = remaining < VR_BLOCK_BYTES ? (size_t)remaining : VR_BLOCK_BYTES;
        if (vr_verify_block(v, start + i, data + (size_t)i * VR_BLOCK_BYTES,
            bytes, crypto) != VR_OK) return 0;
    }
    return 1;
}
/* Bounded host/runtime shared read-only reconstruction. Output stays empty on failure. */
static int pv_rebuild(const struct pv_geometry *g, uint64_t source_bytes,
    const uint8_t prefix[PV_PREFIX_BYTES], const uint8_t key[VR_KEY_BYTES],
    uint8_t *envelope, size_t envelope_bytes, uint8_t *scratch, size_t scratch_bytes,
    const struct pv_io *io, const struct vr_crypto *crypto, struct vr_view *out)
{
    struct vr_view view = {0};
    uint8_t digest[32];
    uint64_t count, block = 0;
    if (!out) return 0;
    *out = view;
    if (!pv_geometry_valid(g, source_bytes) || !prefix || !key || !envelope ||
        !scratch || scratch_bytes < VR_BLOCK_BYTES || scratch_bytes > 128 * 1024 ||
        !io || !io->read || !io->begin || !io->update || !io->end ||
        !crypto || !crypto->sha256 || !crypto->rsa3072_sha256) return 0;
    count = g->raw_bytes / VR_BLOCK_BYTES + (g->raw_bytes % VR_BLOCK_BYTES != 0);
    if (count > (SIZE_MAX - PV_PREFIX_BYTES) / 32 ||
        envelope_bytes != PV_PREFIX_BYTES + (size_t)count * 32 ||
        pv_le(prefix + 24, 8) != g->raw_bytes || pv_le(prefix + 32, 8) != count ||
        pv_le(prefix + 152, 8) != 1) return 0;
    for (size_t i = 0; i < PV_PREFIX_BYTES; ++i) envelope[i] = prefix[i];
    if (!io->begin(io->context)) return 0;
    while (block < count) {
        uint32_t batch = (uint32_t)(scratch_bytes / VR_BLOCK_BYTES);
        if (batch > count - block) batch = (uint32_t)(count - block);
        uint64_t left = g->raw_bytes - block * VR_BLOCK_BYTES;
        size_t bytes = (size_t)batch * VR_BLOCK_BYTES;
        if (bytes > left) bytes = (size_t)left;
        if (!io->read(io->context, g->raw_base / VR_BLOCK_BYTES + block, batch, scratch) ||
            !io->update(io->context, scratch, bytes)) return 0;
        for (uint32_t i = 0; i < batch; ++i) {
            size_t n = bytes - (size_t)i * VR_BLOCK_BYTES;
            if (n > VR_BLOCK_BYTES) n = VR_BLOCK_BYTES;
            if (!crypto->sha256(scratch + (size_t)i * VR_BLOCK_BYTES, n,
                envelope + PV_PREFIX_BYTES + (size_t)(block + i) * 32)) return 0;
        }
        block += batch;
    }
    if (!io->end(io->context, digest) ||
        vr_open(envelope, envelope_bytes, key, 1, crypto, &view) != VR_OK ||
        view.generation != 1 || !pv_same(view.image_sha256, digest, 32) ||
        !pv_same(view.volume_uuid, prefix + 40, 16)) return 0;
    *out = view;
    return 1;
}
/* Avoid overflowing GPT address arithmetic before even constructing a pointer. */
static int pv_partition(const uint8_t *buf, size_t n, const struct pv_geometry *g,
    uint64_t *base, uint64_t *blocks)
{
    static const uint8_t apfs_type[16] = {0xef,0x57,0x34,0x7c,0,0,0xaa,0x11,0xaa,0x11,0,0x30,0x65,0x43,0xec,0xac};
    static const uint8_t magic[8] = {'E','F','I',' ','P','A','R','T'};
    uint64_t array, first = 0, last = 0, sectors, bytes;
    uint32_t count, size;
    unsigned found = 0;
    if (!buf || !g || !base || !blocks || n < 1024 ||
        !pv_geometry_valid(g, UINT64_MAX) ||
        !pv_same(buf + 512, magic, 8)) return 0;
    array = pv_le(buf + 512 + 72, 8);
    count = (uint32_t)pv_le(buf + 512 + 80, 4);
    size = (uint32_t)pv_le(buf + 512 + 84, 4);
    if (!count || count > 128 || size < 128 || size > 512 ||
        array > n / 512 || (uint64_t)count * size > n - array * 512) return 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *e = buf + (size_t)array * 512 + (size_t)i * size;
        if (!pv_same(e, apfs_type, 16)) continue;
        ++found; first = pv_le(e + 32, 8); last = pv_le(e + 40, 8);
    }
    if (found != 1 || first > last || first > g->raw_bytes / 512 ||
        last >= g->raw_bytes / 512 || first * 512 != g->slice_offset) return 0;
    sectors = last - first + 1; bytes = sectors * 512;
    if (bytes < VR_BLOCK_BYTES || bytes % VR_BLOCK_BYTES ||
        bytes > g->raw_bytes - g->slice_offset ||
        g->raw_base > UINT64_MAX - g->slice_offset) return 0;
    *base = g->raw_base + g->slice_offset; *blocks = bytes / VR_BLOCK_BYTES;
    return 1;
}
#endif
