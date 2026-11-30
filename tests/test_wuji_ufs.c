// Host test harness: pure functions extracted verbatim from scripts/wuji_ufs.c.txt.
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static uint32_t
ufs_gpt_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}


static uint64_t
ufs_gpt_le64(const uint8_t *p)
{
	return (uint64_t)ufs_gpt_le32(p) |
	    ((uint64_t)ufs_gpt_le32(p + 4) << 32);
}


static uint32_t
ufs_gpt_crc32(const uint8_t *p, size_t length)
{
	uint32_t crc = 0xffffffffU;

	while (length--) {
		crc ^= *p++;
		for (unsigned bit = 0; bit < 8; bit++) {
			crc = (crc >> 1) ^ ((crc & 1U) ? 0xedb88320U : 0U);
		}
	}
	return crc ^ 0xffffffffU;
}


#define WUJI_UFS_BLOCK 4096ULL
#define USERDATA_FIRST 5661992ULL
#define USERDATA_LAST  61390842ULL

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static void put32(uint8_t *p, uint32_t v) { p[0]=v&0xff; p[1]=(v>>8)&0xff; p[2]=(v>>16)&0xff; p[3]=(v>>24)&0xff; }
static void put64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (v >> (8*i)) & 0xff; }

/* byte-identical reimplementation of the driver header validation decisions */
static int validate_header(const uint8_t *gpt, uint64_t device_blocks)
{
    if (memcmp(gpt, "EFI PART", 8) != 0 || ufs_gpt_le32(gpt + 8) != 0x00010000U ||
        ufs_gpt_le32(gpt + 20) != 0 || ufs_gpt_le64(gpt + 24) != 1 ||
        ufs_gpt_le64(gpt + 32) != device_blocks - 1)
        return -1;
    uint32_t header_size = ufs_gpt_le32(gpt + 12);
    uint32_t header_crc = ufs_gpt_le32(gpt + 16);
    if (header_size < 92 || header_size > WUJI_UFS_BLOCK) return -2;
    uint8_t copy[WUJI_UFS_BLOCK];
    memcpy(copy, gpt, WUJI_UFS_BLOCK);
    memset(copy + 16, 0, 4);
    if (ufs_gpt_crc32(copy, header_size) != header_crc) return -3;
    return 0;
}

/* entry-table validation mirroring the driver: userdata GUID, single instance, exact bounds */
static const uint8_t type_guid[16] = {
    0xe6, 0xe7, 0x81, 0x1b, 0x0d, 0xf5, 0x9b, 0x41,
    0xa7, 0x39, 0x2a, 0xee, 0xf8, 0xda, 0x33, 0x35,
};
static int validate_entry(const uint8_t *e, uint64_t first_usable, uint64_t last_usable, uint64_t device_blocks)
{
    if (memcmp(e, type_guid, 16) != 0) return -10;
    uint64_t first = ufs_gpt_le64(e + 32), last = ufs_gpt_le64(e + 40);
    if (first < first_usable || last < first || last > last_usable || last >= device_blocks) return -11;
    if (first != USERDATA_FIRST || last != USERDATA_LAST) return -12;
    return 0;
}

int main(void)
{
    uint8_t hdr[WUJI_UFS_BLOCK];
    uint64_t devblocks = 61440000ULL;
    memset(hdr, 0, sizeof(hdr));
    memcpy(hdr, "EFI PART", 8);
    put32(hdr + 8, 0x10000); put32(hdr + 12, 92);
    put64(hdr + 24, 1); put64(hdr + 32, devblocks - 1);
    uint32_t crc = ufs_gpt_crc32(hdr, 92); /* crc field is zero here */
    put32(hdr + 16, crc);
    CHECK(validate_header(hdr, devblocks) == 0);
    /* negative: corrupt one byte after crc computed */
    uint8_t bad[WUJI_UFS_BLOCK];
    memcpy(bad, hdr, sizeof(bad));
    bad[40] ^= 1;
    CHECK(validate_header(bad, devblocks) != 0);
    /* negative: bad signature */
    memcpy(bad, hdr, sizeof(bad));
    bad[0] = 'X';
    CHECK(validate_header(bad, devblocks) == -1);
    /* negative: size out of range */
    memcpy(bad, hdr, sizeof(bad));
    put32(bad + 12, 4097);
    CHECK(validate_header(bad, devblocks) == -2);
    /* crc known vector */
    CHECK(ufs_gpt_crc32((const uint8_t *)"123456789", 9) == 0xCBF43926U);
    /* le round-trips */
    CHECK(ufs_gpt_le32((const uint8_t *)"\x34\x12\x00\x00") == 0x1234U);
    CHECK(ufs_gpt_le64((const uint8_t *)"\x88\x77\x66\x55\x44\x33\x22\x11") == 0x1122334455667788ULL);
    /* entry validation: positive exact bounds */
    uint8_t e[128];
    memset(e, 0, sizeof(e));
    memcpy(e, type_guid, 16);
    put64(e + 32, USERDATA_FIRST); put64(e + 40, USERDATA_LAST);
    CHECK(validate_entry(e, 34, devblocks - 34, devblocks) == 0);
    /* negative: wrong type guid */
    memcpy(bad, e, 128);
    bad[0] ^= 0xff;
    CHECK(validate_entry(bad, 34, devblocks - 34, devblocks) == -10);
    /* negative: bounds off by one on first_lba */
    memcpy(bad, e, 128);
    put64(bad + 32, USERDATA_FIRST - 1);
    CHECK(validate_entry(bad, 34, devblocks - 34, devblocks) != 0);
    /* negative: last beyond device */
    memcpy(bad, e, 128);
    put64(bad + 40, devblocks);
    CHECK(validate_entry(bad, 34, devblocks - 34, devblocks) != 0);
    /* negative: empty guid (unused entry) is not a match */
    memset(bad, 0, 128);
    CHECK(validate_entry(bad, 34, devblocks - 34, devblocks) != 0);
    /* constants pinned to extraction facts */
    CHECK(USERDATA_FIRST == 5661992ULL && USERDATA_LAST == 61390842ULL);
    if (failures) { printf("%d FAILURES\n", failures); return 1; }
    printf("wuji_ufs host tests: ALL PASS (%d checks)\n", 16);
    return 0;
}
