/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoFirmware.h"
#include "NativeAdrenoSha256.h"
#include <string.h>

namespace {
/* Pinned Lenovo Legion Y700 Wuji (SM8850 Adreno 840v2) gen80200_* firmware images */
const NativeAdrenoFirmwarePin kPins[NativeAdrenoFirmwareCount] = {
    {"gen80200_gmu.bin", 114231ull,
     {0x25,0x9c,0x6a,0x9f,0x3b,0x59,0x33,0x3d,0xa4,0xd9,0x9a,0x96,0x6d,0xc3,0x13,0x85,
      0x3b,0x57,0x19,0x89,0xb3,0x50,0x22,0x46,0x4c,0xeb,0x38,0xe9,0xaa,0xef,0x4e,0x8c}, 0u},
    {"gen80200_sqe.fw",  121172ull,
     {0x1f,0x1c,0x7b,0xae,0x80,0x50,0xa9,0x91,0x09,0x02,0xec,0x42,0xb3,0xd7,0x41,0xff,
      0x3a,0x68,0xbc,0x21,0x11,0x4d,0xea,0x96,0x6a,0x50,0x2a,0xde,0x2a,0x9b,0x60,0x6d}, 4u},
    {"gen80200_aqe.fw",   25880ull,
     {0xed,0x79,0x16,0xca,0x84,0xe6,0x63,0xd6,0x3f,0xa9,0x4b,0x0d,0x40,0xcc,0x8c,0x22,
      0x2e,0x36,0x2e,0x6c,0xff,0x86,0x0c,0x53,0x9a,0x8c,0xca,0x30,0xd3,0x72,0x1b,0x68}, 4u},
    {"gen80200_zap.mbn",  12288ull,
     {0x21,0x81,0x40,0xbf,0x23,0x41,0x84,0xd4,0x5a,0x03,0x55,0x87,0x93,0xc8,0x63,0xb5,
      0xd6,0x6d,0xde,0x7a,0x6c,0x20,0xd0,0xd0,0xd3,0xc0,0x67,0xd8,0xab,0x8e,0x42,0x5b}, 0u},
};
}

const NativeAdrenoFirmwarePin *NativeAdrenoFirmware::pin(unsigned image)
{
    return image < NativeAdrenoFirmwareCount ? &kPins[image] : nullptr;
}

IOReturn NativeAdrenoFirmware::pinnedRules(unsigned image, NativeAdrenoFirmwareRules *rules)
{
    if (!rules || image >= NativeAdrenoFirmwareCount) return kIOReturnBadArgument;
    rules->bytes = kPins[image].bytes;
    memcpy(rules->sha256, kPins[image].sha256, 32u);
    return kIOReturnSuccess;
}

bool NativeAdrenoFirmware::matchesPin(unsigned image, const NativeAdrenoFirmwareRules &rules)
{
    if (image >= NativeAdrenoFirmwareCount) return false;
    return rules.bytes == kPins[image].bytes && memcmp(rules.sha256, kPins[image].sha256, 32u) == 0;
}

IOReturn NativeAdrenoFirmware::validate(const uint8_t *image, uint64_t length,
    const NativeAdrenoFirmwareRules *rules, NativeAdrenoFirmwareView *view)
{
    if (!view) return kIOReturnBadArgument;
    *view = {};
    if (!rules || !image || !length || length != rules->bytes || length > uint64_t(SIZE_MAX))
        return kIOReturnBadArgument;
    uint8_t digest[32] = {};
    NativeAdrenoSha256::hash(image, size_t(length), digest);
    if (memcmp(digest, rules->sha256, 32u) != 0) return kIOReturnIOError;
    view->bytes = image;
    view->length = size_t(length);
    memcpy(view->sha256, digest, 32u);
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoFirmware::validatePinned(unsigned image, const uint8_t *bytes, uint64_t length,
    NativeAdrenoFirmwareView *view)
{
    NativeAdrenoFirmwareRules rules{};
    const IOReturn r = pinnedRules(image, &rules);
    if (r != kIOReturnSuccess) return r;
    return validate(bytes, length, &rules, view);
}
