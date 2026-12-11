/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Host unit test for strictly read-only UFS LUN 4 GPT + FAT16 + VFAT LFN loader.
 *
 * Build & run:
 *   clang -std=c11 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror \
 *         -I../scripts ../scripts/wuji_ufs_fat16.c test_wuji_ufs_fat16.c -o /tmp/test_fat16
 *   /tmp/test_fat16                                      # self-contained synthetic suite
 *   /tmp/test_fat16 <gpt_main4.bin> <modem_a.img>        # synthetic + real stock Wuji LUN 4!
 */
#define _POSIX_C_SOURCE 200809L
#include "wuji_ufs_fat16.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

/* ---- Minimal freestanding SHA-256 for verifying stock modem_a blobs ---- */
struct sha256_ctx {
	uint32_t state[8];
	uint64_t bitlen;
	uint8_t  data[64];
	size_t   datalen;
};

static uint32_t rotr32(uint32_t x, unsigned n) { return (x >> n) | (x << (32U - n)); }

static void sha256_transform(struct sha256_ctx *c, const uint8_t d[64]) {
	static const uint32_t k[64] = {
		0x428a2f98U,0x71374491U,0xb5c0fbcfU,0xe9b5dba5U,0x3956c25bU,0x59f111f1U,0x923f82a4U,0xab1c5ed5U,
		0xd807aa98U,0x12835b01U,0x243185beU,0x550c7dc3U,0x72be5d74U,0x80deb1feU,0x9bdc06a7U,0xc19bf174U,
		0xe49b69c1U,0xefbe4786U,0x0fc19dc6U,0x240ca1ccU,0x2de92c6fU,0x4a7484aaU,0x5cb0a9dcU,0x76f988daU,
		0x983e5152U,0xa831c66dU,0xb00327c8U,0xbf597fc7U,0xc6e00bf3U,0xd5a79147U,0x06ca6351U,0x14292967U,
		0x27b70a85U,0x2e1b2138U,0x4d2c6dfcU,0x53380d13U,0x650a7354U,0x766a0abbU,0x81c2c92eU,0x92722c85U,
		0xa2bfe8a1U,0xa81a664bU,0xc24b8b70U,0xc76c51a3U,0xd192e819U,0xd6990624U,0xf40e3585U,0x106aa070U,
		0x19a4c116U,0x1e376c08U,0x2748774cU,0x34b0bcb5U,0x391c0cb3U,0x4ed8aa4aU,0x5b9cca4fU,0x682e6ff3U,
		0x748f82eeU,0x78a5636fU,0x84c87814U,0x8cc70208U,0x90befffaU,0xa4506cebU,0xbef9a3f7U,0xc67178f2U
	};
	uint32_t m[64];
	for (unsigned i = 0; i < 16U; ++i) {
		m[i] = ((uint32_t)d[i*4] << 24) | ((uint32_t)d[i*4+1] << 16) |
		       ((uint32_t)d[i*4+2] << 8) | (uint32_t)d[i*4+3];
	}
	for (unsigned i = 16U; i < 64U; ++i) {
		uint32_t s0 = rotr32(m[i-15], 7) ^ rotr32(m[i-15], 18) ^ (m[i-15] >> 3);
		uint32_t s1 = rotr32(m[i-2], 17) ^ rotr32(m[i-2], 19) ^ (m[i-2] >> 10);
		m[i] = m[i-16] + s0 + m[i-7] + s1;
	}
	uint32_t a=c->state[0], b=c->state[1], cc=c->state[2], dd=c->state[3];
	uint32_t e=c->state[4], f=c->state[5], g=c->state[6], h=c->state[7];
	for (unsigned i = 0; i < 64U; ++i) {
		uint32_t t1 = h + (rotr32(e,6)^rotr32(e,11)^rotr32(e,25)) + ((e&f)^(~e&g)) + k[i] + m[i];
		uint32_t t2 = (rotr32(a,2)^rotr32(a,13)^rotr32(a,22)) + ((a&b)^(a&cc)^(b&cc));
		h=g; g=f; f=e; e=dd+t1; dd=cc; cc=b; b=a; a=t1+t2;
	}
	c->state[0]+=a; c->state[1]+=b; c->state[2]+=cc; c->state[3]+=dd;
	c->state[4]+=e; c->state[5]+=f; c->state[6]+=g; c->state[7]+=h;
}

static void sha256_hex(const uint8_t *buf, size_t len, char out_hex[65]) {
	struct sha256_ctx c = {
		.state = { 0x6a09e667U,0xbb67ae85U,0x3c6ef372U,0xa54ff53aU,
		           0x510e527fU,0x9b05688cU,0x1f83d9abU,0x5be0cd19U },
		.bitlen = 0, .datalen = 0
	};
	for (size_t i = 0; i < len; ++i) {
		c.data[c.datalen++] = buf[i];
		if (c.datalen == 64U) {
			sha256_transform(&c, c.data);
			c.bitlen += 512ULL;
			c.datalen = 0;
		}
	}
	c.bitlen += (uint64_t)c.datalen * 8ULL;
	size_t i = c.datalen;
	c.data[i++] = 0x80U;
	if (i > 56U) {
		while (i < 64U) c.data[i++] = 0U;
		sha256_transform(&c, c.data);
		i = 0;
	}
	while (i < 56U) c.data[i++] = 0U;
	for (int s = 56; s >= 0; s -= 8) c.data[i++] = (uint8_t)(c.bitlen >> s);
	sha256_transform(&c, c.data);
	static const char hex[] = "0123456789abcdef";
	for (unsigned w = 0; w < 8U; ++w) {
		for (unsigned b = 0; b < 4U; ++b) {
			uint8_t v = (uint8_t)(c.state[w] >> (24U - b * 8U));
			out_hex[(w*4U + b)*2U]     = hex[v >> 4];
			out_hex[(w*4U + b)*2U + 1] = hex[v & 0xFU];
		}
	}
	out_hex[64] = '\0';
}

/* ---- Helpers for Synthetic Disk & FAT16 Image Builders ---- */

static void wr_le16(uint8_t *p, uint16_t v) { p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); }
static void wr_le32(uint8_t *p, uint32_t v) { wr_le16(p,(uint16_t)v); wr_le16(p+2,(uint16_t)(v>>16)); }
static void wr_le64(uint8_t *p, uint64_t v) { wr_le32(p,(uint32_t)v); wr_le32(p+4,(uint32_t)(v>>32)); }

struct mem_disk {
	uint8_t *data;
	uint64_t blocks;
	uint32_t block_bytes;
	uint64_t read_calls;
	bool     fail_io;
};

static int mem_read(void *ctx, uint64_t lba, uint32_t count, void *dst) {
	struct mem_disk *d = (struct mem_disk *)ctx;
	if (d->fail_io || lba > d->blocks || count > d->blocks - lba) return -1;
	memcpy(dst, d->data + lba * d->block_bytes, (size_t)count * d->block_bytes);
	d->read_calls++;
	return 0;
}

static uint8_t test_sfn_sum(const uint8_t sfn[11]) {
	uint8_t s = 0;
	for (unsigned i = 0; i < 11U; ++i) s = (uint8_t)(((s & 1U) ? 0x80U : 0U) + (s >> 1) + sfn[i]);
	return s;
}

static void emit_lfn_entry(uint8_t *dst, uint8_t ord, const char *name, size_t base, uint8_t sum) {
	static const uint8_t slots[13] = { 1,3,5,7,9,14,16,18,20,22,24,28,30 };
	memset(dst, 0xFF, 32);
	dst[0] = ord;
	dst[11] = 0x0F;
	dst[12] = 0;
	dst[13] = sum;
	dst[26] = 0;
	dst[27] = 0;
	size_t n = strlen(name);
	for (unsigned k = 0; k < 13U; ++k) {
		size_t idx = base + k;
		uint16_t ch = idx < n ? (uint16_t)(unsigned char)name[idx] : (idx == n ? 0x0000U : 0xFFFFU);
		wr_le16(dst + slots[k], ch);
	}
}

static void emit_sfn_entry(uint8_t *dst, const char sfn[11], uint8_t attr, uint16_t cluster, uint32_t size) {
	memset(dst, 0, 32);
	memcpy(dst, sfn, 11);
	dst[11] = attr;
	wr_le16(dst + 26, cluster);
	wr_le32(dst + 28, size);
}

static void test_gpt_synthetic(void) {
	const uint32_t bs = 4096U;
	const uint64_t total_blocks = 1024U;
	uint8_t *buf = (uint8_t *)calloc(total_blocks, bs);
	assert(buf != NULL);

	/* Build GPT partition array at LBA 2 (128 entries * 128 B = 4 blocks) */
	uint8_t *arr = buf + 2U * bs;
	/* Entry 5: modem_a */
	uint8_t *e5 = arr + 5U * 128U;
	e5[0] = 0xA2U; /* non-zero type GUID */
	wr_le64(e5 + 32, 64ULL);
	wr_le64(e5 + 40, 511ULL);
	const char *n5 = "modem_a";
	for (size_t i = 0; n5[i]; ++i) wr_le16(e5 + 56 + i * 2U, (uint16_t)n5[i]);

	/* Entry 47: modem_b */
	uint8_t *e47 = arr + 47U * 128U;
	e47[0] = 0xA2U;
	wr_le64(e47 + 32, 512ULL);
	wr_le64(e47 + 40, 999ULL);
	const char *n47 = "modem_b";
	for (size_t i = 0; n47[i]; ++i) wr_le16(e47 + 56 + i * 2U, (uint16_t)n47[i]);

	uint32_t arr_crc = wuji_gpt_crc32(arr, 128U * 128U);
	uint8_t *hdr = buf + 1U * bs;
	memcpy(hdr, "EFI PART", 8);
	wr_le32(hdr + 8, 0x00010000U);
	wr_le32(hdr + 12, 92U);
	wr_le64(hdr + 24, 1ULL);
	wr_le64(hdr + 32, total_blocks - 1ULL);
	wr_le64(hdr + 40, 6ULL);
	wr_le64(hdr + 48, total_blocks - 6ULL);
	wr_le64(hdr + 72, 2ULL);
	wr_le32(hdr + 80, 128U);
	wr_le32(hdr + 84, 128U);
	wr_le32(hdr + 88, arr_crc);
	wr_le32(hdr + 16, wuji_gpt_crc32(hdr, 92U));

	struct mem_disk disk = { buf, total_blocks, bs, 0, false };
	struct wuji_gpt_part p;

	assert(wuji_gpt_find_part(mem_read, &disk, bs, total_blocks, "modem_a", &p) == WUJI_FAT16_OK);
	assert(p.first_lba == 64ULL && p.last_lba == 511ULL && p.num_blocks == 448ULL && p.entry_index == 5U);

	assert(wuji_gpt_find_part(mem_read, &disk, bs, total_blocks, "modem_b", &p) == WUJI_FAT16_OK);
	assert(p.first_lba == 512ULL && p.last_lba == 999ULL && p.num_blocks == 488ULL && p.entry_index == 47U);

	assert(wuji_gpt_find_part(mem_read, &disk, bs, total_blocks, "missing", &p) == WUJI_FAT16_ERR_NOT_FOUND);

	/* Corrupt partition array CRC */
	arr[0] ^= 1U;
	assert(wuji_gpt_find_part(mem_read, &disk, bs, total_blocks, "modem_a", &p) == WUJI_FAT16_ERR_BAD_GPT);
	arr[0] ^= 1U;

	/* Corrupt header CRC */
	hdr[20] = 1U;
	assert(wuji_gpt_find_part(mem_read, &disk, bs, total_blocks, "modem_a", &p) == WUJI_FAT16_ERR_BAD_GPT);
	hdr[20] = 0U;

	/* IO error */
	disk.fail_io = true;
	assert(wuji_gpt_find_part(mem_read, &disk, bs, total_blocks, "modem_a", &p) == WUJI_FAT16_ERR_IO);

	free(buf);
	printf("[PASS] test_gpt_synthetic\n");
}

static void test_allowlist_and_mapping(void) {
	assert(wuji_fat16_path_allowed("image/peach/amss20.bin"));
	assert(wuji_fat16_path_allowed("image/peach/phy_ucode20.elf"));
	assert(wuji_fat16_path_allowed("image/peach/aux_ucode20.elf"));
	assert(wuji_fat16_path_allowed("image/peach/qdss_trace_config_v2.cfg"));
	assert(wuji_fat16_path_allowed("image/peach/regdb.bin"));
	assert(wuji_fat16_path_allowed("image/peach/bdwlan.elf"));
	assert(wuji_fat16_path_allowed("image/peach/Data20.msc"));
	assert(wuji_fat16_path_allowed("image/peach/bdwlan.e01"));
	assert(wuji_fat16_path_allowed("image/peach/bdwlan.e4f"));
	assert(wuji_fat16_path_allowed("image/peach/bdwlan.eff"));

	/* Rejections */
	assert(!wuji_fat16_path_allowed("image/peach/bdwlan.e00"));
	assert(!wuji_fat16_path_allowed("image/peach/bdwlan.e100"));
	assert(!wuji_fat16_path_allowed("image/peach/bdwlan.eg0"));
	assert(!wuji_fat16_path_allowed("image/peach/phy_ucode.elf"));
	assert(!wuji_fat16_path_allowed("/image/peach/amss20.bin"));
	assert(!wuji_fat16_path_allowed("image/peach/../amss20.bin"));
	assert(!wuji_fat16_path_allowed(""));
	assert(!wuji_fat16_path_allowed(NULL));

	char out[64];
	assert(wuji_wifi_fw_map_name("amss.bin", out, sizeof(out)) && strcmp(out, "image/peach/amss20.bin") == 0);
	assert(wuji_wifi_fw_map_name("ath12k/QCC2072/hw1.0/m3.bin", out, sizeof(out)) &&
	       strcmp(out, "image/peach/phy_ucode20.elf") == 0);
	assert(wuji_wifi_fw_map_name("aux_ucode.bin", out, sizeof(out)) &&
	       strcmp(out, "image/peach/aux_ucode20.elf") == 0);
	assert(wuji_wifi_fw_map_name("qdss_trace_config.cfg", out, sizeof(out)) &&
	       strcmp(out, "image/peach/qdss_trace_config_v2.cfg") == 0);
	assert(wuji_wifi_fw_map_name("ath12k/QCC2072/hw1.0/qdss_trace_config.bin", out, sizeof(out)) &&
	       strcmp(out, "image/peach/qdss_trace_config_v2.cfg") == 0);
	assert(wuji_wifi_fw_map_name("bdwlan.e4f", out, sizeof(out)) &&
	       strcmp(out, "image/peach/bdwlan.e4f") == 0);
	assert(wuji_wifi_fw_map_name("board.bin", out, sizeof(out)) &&
	       strcmp(out, "image/peach/bdwlan.elf") == 0);
	assert(wuji_wifi_fw_map_name("regdb.bin", out, sizeof(out)) &&
	       strcmp(out, "image/peach/regdb.bin") == 0);
	assert(!wuji_wifi_fw_map_name("board-2.bin", out, sizeof(out)));
	assert(!wuji_wifi_fw_map_name("ath12k/QCC2072/hw1.0/board-2.bin", out, sizeof(out)));
	assert(!wuji_wifi_fw_map_name("bdwlan.e00", out, sizeof(out)));
	assert(!wuji_wifi_fw_map_name("../amss.bin", out, sizeof(out)));
	assert(!wuji_wifi_fw_map_name("wlan_mac.bin", out, sizeof(out)));

	printf("[PASS] test_allowlist_and_mapping\n");
}

static void test_fat16_lfn_and_chains(void) {
	/*
	 * Build a minimal valid FAT16 image with 4096 B sectors, spc=1, 4200 data clusters:
	 *   rsvd=1, nfats=2, fat16_sz=3 (6144 entries), root_cnt=128 (1 sector),
	 *   data_sector = 1 + 6 + 1 = 8, total_sectors = 8 + 4200 = 4208 (~16.4 MiB).
	 */
	const uint32_t bs = 4096U;
	const uint32_t fat16_sz = 3U;
	const uint32_t data_sec = 1U + 2U * fat16_sz + 1U;
	const uint32_t total_sec = data_sec + 4200U;
	uint8_t *img = (uint8_t *)calloc(total_sec, bs);
	assert(img != NULL);

	/* BPB */
	wr_le16(img + 11, (uint16_t)bs);
	img[13] = 1U; /* spc = 1 -> 4096 B cluster */
	wr_le16(img + 14, 1U);
	img[16] = 2U;
	wr_le16(img + 17, 128U);
	wr_le16(img + 19, (uint16_t)total_sec);
	wr_le16(img + 22, (uint16_t)fat16_sz);
	img[510] = 0x55U;
	img[511] = 0xAAU;

	uint8_t *fat = img + 1U * bs;
	wr_le16(fat + 0, 0xFFF8U);
	wr_le16(fat + 2, 0xFFFFU);

	/* Root dir at sector 7 -> subdirectory "image" at cluster 2 */
	uint8_t *root = img + (1U + 2U * fat16_sz) * bs;
	emit_sfn_entry(root + 0, "IMAGE      ", 0x10, 2U, 0U);
	wr_le16(fat + 2U * 2U, 0xFFFFU);

	/* "image" dir at cluster 2 -> subdirectory "peach" at cluster 3 */
	uint8_t *c_image = img + (data_sec + 0U) * bs;
	emit_sfn_entry(c_image + 0, "PEACH      ", 0x10, 3U, 0U);
	wr_le16(fat + 3U * 2U, 0xFFFFU);

	/* "peach" dir at cluster 3:
	 * 1) hw1.0 "phy_ucode.elf" -> SFN "PHY_UCODELF" at cluster 4 (payload "HW10_WRONG")
	 * 2) hw2.0 "phy_ucode20.elf" -> SFN "PHY_UC~1ELF" at cluster 5->8->6 (fragmented, 9000 B!)
	 * 3) deleted LFN + valid 2-part LFN "qdss_trace_config_v2.cfg" -> SFN "QDSS_TRACFG" at cluster 9
	 * 4) cyclic FAT chain test file "regdb.bin" at cluster 10->11->10
	 * 5) corrupted LFN checksum entry for "aux_ucode20.elf" (must NOT match!)
	 * 6) valid "bdwlan.e4f" at cluster 12 (bad cluster 0xFFF7 at cluster 13)
	 */
	uint8_t *c_peach = img + (data_sec + 1U) * bs;
	wr_le16(fat + 3U * 2U, 0xFFFFU);
	size_t e = 0;

	/* 1) phy_ucode.elf (13 chars -> 1 LFN part) */
	uint8_t s1 = test_sfn_sum((const uint8_t *)"PHY_UCODELF");
	emit_lfn_entry(c_peach + e, 0x41, "phy_ucode.elf", 0, s1); e += 32;
	emit_sfn_entry(c_peach + e, "PHY_UCODELF", 0x20, 4U, 10U); e += 32;
	wr_le16(fat + 4U * 2U, 0xFFFFU);
	memcpy(img + (data_sec + 2U) * bs, "HW10_WRONG", 10);

	/* 2) phy_ucode20.elf (15 chars -> 2 LFN parts, fragmented 5 -> 8 -> 6, 9000 bytes) */
	uint8_t s2 = test_sfn_sum((const uint8_t *)"PHY_UC~1ELF");
	emit_lfn_entry(c_peach + e, 0x42, "phy_ucode20.elf", 13, s2); e += 32;
	emit_lfn_entry(c_peach + e, 0x01, "phy_ucode20.elf", 0, s2); e += 32;
	emit_sfn_entry(c_peach + e, "PHY_UC~1ELF", 0x20, 5U, 9000U); e += 32;
	wr_le16(fat + 5U * 2U, 8U);
	wr_le16(fat + 8U * 2U, 6U);
	wr_le16(fat + 6U * 2U, 0xFFFFU);
	uint8_t expected_phy20[9000];
	for (size_t i = 0; i < sizeof(expected_phy20); ++i) expected_phy20[i] = (uint8_t)((i * 37U + 13U) & 0xFFU);
	memcpy(img + (data_sec + (5U - 2U)) * bs, expected_phy20, 4096);
	memcpy(img + (data_sec + (8U - 2U)) * bs, expected_phy20 + 4096, 4096);
	memcpy(img + (data_sec + (6U - 2U)) * bs, expected_phy20 + 8192, 9000 - 8192);

	/* 3) Deleted stale LFN entry (0xE5) followed by valid qdss_trace_config_v2.cfg */
	c_peach[e] = 0xE5U; e += 32;
	uint8_t s3 = test_sfn_sum((const uint8_t *)"QDSS_TRACFG");
	emit_lfn_entry(c_peach + e, 0x42, "qdss_trace_config_v2.cfg", 13, s3); e += 32;
	emit_lfn_entry(c_peach + e, 0x01, "qdss_trace_config_v2.cfg", 0, s3); e += 32;
	emit_sfn_entry(c_peach + e, "QDSS_TRACFG", 0x20, 9U, 16U); e += 32;
	wr_le16(fat + 9U * 2U, 0xFFFFU);
	memcpy(img + (data_sec + (9U - 2U)) * bs, "QDSS_V2_PAYLOAD!", 16);

	/* 4) Cyclic FAT chain on regdb.bin (10 -> 11 -> 10) */
	emit_sfn_entry(c_peach + e, "REGDB   BIN", 0x20, 10U, 12000U); e += 32;
	wr_le16(fat + 10U * 2U, 11U);
	wr_le16(fat + 11U * 2U, 10U);

	/* 5) Bad LFN checksum on aux_ucode20.elf */
	uint8_t s5_bad = (uint8_t)(test_sfn_sum((const uint8_t *)"AUX_UCODELF") ^ 0xFFU);
	emit_lfn_entry(c_peach + e, 0x42, "aux_ucode20.elf", 13, s5_bad); e += 32;
	emit_lfn_entry(c_peach + e, 0x01, "aux_ucode20.elf", 0, s5_bad); e += 32;
	emit_sfn_entry(c_peach + e, "AUX_UCODELF", 0x20, 12U, 32U); e += 32;

	/* 6) bdwlan.e4f with bad cluster 0xFFF7 on second cluster */
	emit_sfn_entry(c_peach + e, "BDWLAN  E4F", 0x20, 13U, 8000U); e += 32;
	wr_le16(fat + 13U * 2U, 0xFFF7U);

	struct mem_disk disk = { img, total_sec, bs, 0, false };
	struct wuji_fat16_vol vol;
	assert(wuji_fat16_mount(&vol, mem_read, &disk, bs, 0ULL, total_sec) == WUJI_FAT16_OK);

	/* Test allowlist rejection of hw1.0 phy_ucode.elf */
	size_t sz = 0;
	uint8_t tmp[12000];
	assert(wuji_fat16_read_file(&vol, "image/peach/phy_ucode.elf", tmp, sizeof(tmp), &sz) == WUJI_FAT16_ERR_DENIED);

	/* Test hw2.0 phy_ucode20.elf matches LFN (NOT hw1.0) and reads fragmented 9000 B cleanly */
	assert(wuji_fat16_read_file(&vol, "image/peach/phy_ucode20.elf", NULL, 0U, &sz) == WUJI_FAT16_OK);
	assert(sz == 9000U);
	assert(wuji_fat16_read_file(&vol, "image/peach/phy_ucode20.elf", tmp, 8999U, &sz) == WUJI_FAT16_ERR_RANGE);
	assert(wuji_fat16_read_file(&vol, "image/peach/phy_ucode20.elf", tmp, sizeof(tmp), &sz) == WUJI_FAT16_OK);
	assert(sz == 9000U && memcmp(tmp, expected_phy20, 9000U) == 0);

	/* Test partial unaligned offset read across cluster boundary */
	struct wuji_fat16_file f;
	assert(wuji_fat16_open(&vol, "image/peach/phy_ucode20.elf", &f) == WUJI_FAT16_OK);
	uint8_t slice[1000];
	assert(wuji_fat16_read(&vol, &f, 3800ULL, slice, sizeof(slice)) == WUJI_FAT16_OK);
	assert(memcmp(slice, expected_phy20 + 3800U, sizeof(slice)) == 0);

	/* Test 2-part LFN after 0xE5 deleted entry */
	assert(wuji_fat16_read_file(&vol, "image/peach/qdss_trace_config_v2.cfg", tmp, sizeof(tmp), &sz) == WUJI_FAT16_OK);
	assert(sz == 16U && memcmp(tmp, "QDSS_V2_PAYLOAD!", 16) == 0);

	/* Test cyclic FAT chain returns WUJI_FAT16_ERR_DAMAGED (terminates, never hangs!) */
	assert(wuji_fat16_read_file(&vol, "image/peach/regdb.bin", tmp, sizeof(tmp), &sz) == WUJI_FAT16_ERR_DAMAGED);

	/* Test corrupted LFN checksum is ignored -> not found */
	assert(wuji_fat16_read_file(&vol, "image/peach/aux_ucode20.elf", tmp, sizeof(tmp), &sz) == WUJI_FAT16_ERR_NOT_FOUND);

	/* Test bad cluster 0xFFF7 -> WUJI_FAT16_ERR_DAMAGED */
	assert(wuji_fat16_read_file(&vol, "image/peach/bdwlan.e4f", tmp, sizeof(tmp), &sz) == WUJI_FAT16_ERR_DAMAGED);

	/* Test bad BPB signature rejected */
	img[511] = 0x00U;
	struct wuji_fat16_vol bad_vol;
	assert(wuji_fat16_mount(&bad_vol, mem_read, &disk, bs, 0ULL, total_sec) == WUJI_FAT16_ERR_BAD_FS);

	free(img);
	printf("[PASS] test_fat16_lfn_and_chains\n");
}

/* ---- Optional Real Stock Wuji LUN 4 Verification ---- */

struct file_disk {
	FILE    *fp;
	uint64_t base_lba;
	uint64_t blocks;
	uint32_t block_bytes;
};

static int file_disk_read(void *ctx, uint64_t lba, uint32_t count, void *dst) {
	struct file_disk *fd = (struct file_disk *)ctx;
	if (lba < fd->base_lba) return -1;
	uint64_t rel = lba - fd->base_lba;
	if (rel > fd->blocks || count > fd->blocks - rel) return -1;
	if (fseeko(fd->fp, (off_t)(rel * fd->block_bytes), SEEK_SET) != 0) return -1;
	size_t want = (size_t)count * fd->block_bytes;
	return fread(dst, 1U, want, fd->fp) == want ? 0 : -1;
}

static void test_real_stock_images(const char *gpt_path, const char *modem_path) {
	FILE *fg = fopen(gpt_path, "rb");
	assert(fg != NULL);
	assert(fseeko(fg, 0, SEEK_END) == 0);
	off_t gpt_sz = ftello(fg);
	assert(gpt_sz >= 6 * 4096);
	struct file_disk gd = { fg, 0ULL, (uint64_t)(gpt_sz / 4096), 4096U };

	struct wuji_gpt_part ma, mb;
	/* disk_blocks = 0 since gpt_main4.bin only contains the leading GPT blocks */
	assert(wuji_gpt_find_part(file_disk_read, &gd, 4096U, 0ULL, "modem_a", &ma) == WUJI_FAT16_OK);
	assert(ma.first_lba == 5638ULL && ma.last_lba == 95237ULL && ma.num_blocks == 89600ULL);
	assert(wuji_gpt_find_part(file_disk_read, &gd, 4096U, 0ULL, "modem_b", &mb) == WUJI_FAT16_OK);
	assert(mb.first_lba == 375566ULL && mb.last_lba == 465165ULL && mb.num_blocks == 89600ULL);
	fclose(fg);
	printf("[PASS] real gpt_main4.bin: modem_a=%llu+%llu modem_b=%llu+%llu\n",
	       (unsigned long long)ma.first_lba, (unsigned long long)ma.num_blocks,
	       (unsigned long long)mb.first_lba, (unsigned long long)mb.num_blocks);

	FILE *fm = fopen(modem_path, "rb");
	assert(fm != NULL);
	assert(fseeko(fm, 0, SEEK_END) == 0);
	off_t modem_sz = ftello(fm);
	assert((uint64_t)modem_sz == ma.num_blocks * 4096ULL);
	struct file_disk md = { fm, ma.first_lba, ma.num_blocks, 4096U };

	struct wuji_fat16_vol vol;
	assert(wuji_fat16_mount(&vol, file_disk_read, &md, 4096U, ma.first_lba, ma.num_blocks) == WUJI_FAT16_OK);
	assert(vol.sector_bytes == 4096U && vol.cluster_bytes == 16384U);

	static const struct {
		const char *key;
		size_t      bytes;
		const char *sha256;
	} kBlobs[] = {
		{ "amss.bin",              7471168U, "5bb47edc6b617c917e2292a3fee58ac5058e8183b37f0d6e99ca685173bbcaa2" },
		{ "m3.bin",                 290816U, "168ea30e851557d421aec179994d50c1b69f88b0d3d7095aa6adae4f08ee8a05" },
		{ "aux_ucode.bin",           61440U, "e7ab4badccd89dce6d98c48004888e2866baa4b973c0a3a39adce2d756b1e9c6" },
		{ "qdss_trace_config.cfg",    6245U, "4683d8683437a11172723dc5820801aaaf5eb082336875a7664142582cc90cbb" },
		{ "bdwlan.elf",             125420U, "d8fb4267ec67b3b7a6bb4336abfa7bc07008dc5f094c86cc48242663a0d5b0f1" },
		{ "regdb.bin",               24278U, "066aa8a9cbba2e1771af60a952e8b22003ab14bec78a48789db703800917cb79" },
		{ "Data20.msc",            2024168U, "3beefab547ce903056832d3ff167aeee90c09d66db5ba64794e4cfa0c5b72afb" },
	};

	for (size_t i = 0; i < sizeof(kBlobs) / sizeof(kBlobs[0]); ++i) {
		char mapped[64];
		assert(wuji_wifi_fw_map_name(kBlobs[i].key, mapped, sizeof(mapped)));
		size_t sz = 0;
		assert(wuji_fat16_read_file(&vol, mapped, NULL, 0U, &sz) == WUJI_FAT16_OK);
		assert(sz == kBlobs[i].bytes);
		uint8_t *buf = (uint8_t *)malloc(sz);
		assert(buf != NULL);
		assert(wuji_fat16_read_file(&vol, mapped, buf, sz, &sz) == WUJI_FAT16_OK);
		char digest[65];
		sha256_hex(buf, sz, digest);
		assert(strcmp(digest, kBlobs[i].sha256) == 0);
		free(buf);
		printf("[PASS] real modem_a %-24s -> %-36s (%zu B, sha256 OK)\n", kBlobs[i].key, mapped, sz);
	}

	/* Verify bdwlan.e01 .. bdwlan.e4f enumeration & reads */
	unsigned bdf_count = 0;
	size_t bdf_min = (size_t)-1, bdf_max = 0;
	for (unsigned id = 0x01U; id <= 0x4FU; ++id) {
		char key[24], mapped[64];
		snprintf(key, sizeof(key), "bdwlan.e%02x", id);
		assert(wuji_wifi_fw_map_name(key, mapped, sizeof(mapped)));
		size_t sz = 0;
		int rc = wuji_fat16_read_file(&vol, mapped, NULL, 0U, &sz);
		if (rc == WUJI_FAT16_OK) {
			assert(sz >= 4096U && sz <= 512U * 1024U);
			if (sz < bdf_min) bdf_min = sz;
			if (sz > bdf_max) bdf_max = sz;
			uint8_t *buf = (uint8_t *)malloc(sz);
			assert(buf != NULL);
			assert(wuji_fat16_read_file(&vol, mapped, buf, sz, &sz) == WUJI_FAT16_OK);
			/* Every bdwlan.eXX is a valid ELF ("\x7fELF") */
			assert(buf[0] == 0x7FU && buf[1] == 'E' && buf[2] == 'L' && buf[3] == 'F');
			free(buf);
			bdf_count++;
		} else {
			assert(rc == WUJI_FAT16_ERR_NOT_FOUND);
		}
	}
	assert(bdf_count == 72U);
	printf("[PASS] real modem_a bdwlan.e01..e4f: %u/72 valid ELF files (size %zu..%zu B)\n",
	       bdf_count, bdf_min, bdf_max);
	fclose(fm);
}

int main(int argc, char **argv) {
	test_gpt_synthetic();
	test_allowlist_and_mapping();
	test_fat16_lfn_and_chains();
	if (argc == 3) {
		test_real_stock_images(argv[1], argv[2]);
	}
	printf("ALL wuji_ufs_fat16 TESTS PASSED!\n");
	return 0;
}
