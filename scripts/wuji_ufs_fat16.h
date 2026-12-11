/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) strictly read-only UFS LUN 4
 * GPT + FAT12/FAT16 + VFAT LFN firmware loader for WCN7860 (Peach Wi-Fi
 * modem_a FAT16 & Brahma Bluetooth bluetooth_a FAT12).
 *
 * Pure freestanding C11, zero heap allocations, zero write paths.
 * Host-tested under ASan+UBSan against synthetic edge cases and stock
 * Wuji gpt_main4.bin + modem_a.img + bluetooth_a.img.
 */
#ifndef WUJI_UFS_FAT16_H
#define WUJI_UFS_FAT16_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WUJI_UFS_BLOCK_BYTES         4096U
#define WUJI_FAT16_MAX_SECTOR_BYTES  4096U
#define WUJI_FAT16_MAX_FILE_BYTES    (32U * 1024U * 1024U)
#define WUJI_FAT16_MAX_PATH_BYTES    128U

enum wuji_fat16_err {
	WUJI_FAT16_OK            = 0,
	WUJI_FAT16_ERR_ARG       = -1,
	WUJI_FAT16_ERR_IO        = -2,
	WUJI_FAT16_ERR_BAD_GPT   = -3,
	WUJI_FAT16_ERR_BAD_FS    = -4,
	WUJI_FAT16_ERR_NOT_FOUND = -5,
	WUJI_FAT16_ERR_NOT_DIR   = -6,
	WUJI_FAT16_ERR_IS_DIR    = -7,
	WUJI_FAT16_ERR_RANGE     = -8,
	WUJI_FAT16_ERR_DAMAGED   = -9,
	WUJI_FAT16_ERR_DENIED    = -10,
	WUJI_FAT16_ERR_TOO_BIG   = -11,
};

/*
 * Strictly read-only block reader callback: reads `count` blocks of
 * `block_bytes` starting at `lba` into `dst`. Returns 0 on success, non-zero
 * on error.
 */
typedef int (*wuji_block_read_fn)(void *ctx, uint64_t lba, uint32_t count, void *dst);

struct wuji_gpt_part {
	uint64_t first_lba;
	uint64_t last_lba;
	uint64_t num_blocks;
	uint32_t entry_index;
};

struct wuji_fat16_file {
	uint32_t first_cluster;
	uint32_t size;
	bool     is_dir;
};

struct wuji_fat16_vol {
	wuji_block_read_fn read_blocks;
	void              *read_ctx;
	uint64_t           part_first_lba;
	uint64_t           part_blocks;
	uint32_t           block_bytes;      /* Backing block size (4096 on Wuji UFS LUN 4) */
	uint32_t           sector_bytes;     /* FAT16 BPB bytes/sector (512..4096) */
	uint32_t           cluster_bytes;    /* sector_bytes * sectors_per_cluster */
	uint32_t           root_entries;
	uint32_t           clusters;         /* Data clusters (1..4084 FAT12, 4085..65524 FAT16) */
	uint64_t           fat_offset;       /* Byte offset from partition start */
	uint64_t           fat_bytes;
	uint64_t           root_offset;      /* Byte offset from partition start */
	uint64_t           root_bytes;
	uint64_t           data_offset;      /* Byte offset from partition start */
	uint64_t           part_bytes;
	uint64_t           cached_lba;       /* Cached backing block LBA (relative to partition) */
	uint64_t           cached_fat_lba;   /* Cached FAT backing block LBA (relative to partition) */
	uint8_t            block_buf[WUJI_FAT16_MAX_SECTOR_BYTES];
	uint8_t            fat_buf[WUJI_FAT16_MAX_SECTOR_BYTES];
	bool               is_fat12;
	bool               mounted;
};

/* IEEE 802.3 CRC32 (exported for GPT/test verification) */
uint32_t wuji_gpt_crc32(const void *data, size_t len);

/*
 * Strictly read-only GPT lookup on a block device (default 4096 B blocks).
 * Validates "EFI PART" signature, revision 1.0, header CRC32, and partition
 * entry array CRC32 before returning the matching partition.
 * If `disk_blocks` is non-zero, validates partition bounds against it.
 */
int wuji_gpt_find_part(wuji_block_read_fn read_blocks, void *ctx,
                       uint32_t block_bytes, uint64_t disk_blocks,
                       const char *part_name, struct wuji_gpt_part *out);

/*
 * Mount a read-only FAT16 volume starting at `part_first_lba` (`part_blocks`
 * blocks of `block_bytes`). Validates BPB signature, FAT16 cluster count, and
 * ensures all tables lie inside the partition bounds.
 */
int wuji_fat16_mount(struct wuji_fat16_vol *vol,
                     wuji_block_read_fn read_blocks, void *ctx,
                     uint32_t block_bytes,
                     uint64_t part_first_lba, uint64_t part_blocks);

/* Strictly allowlist only known WCN7860 Peach firmware paths under image/peach/. */
bool wuji_fat16_path_allowed(const char *path);

/*
 * Map an Ath12kWifi/ath12k firmware request key (e.g. "amss.bin", "m3.bin",
 * "aux_ucode.bin", "qdss_trace_config.cfg", "bdwlan.e1c", "bdwlan.elf",
 * "board.bin", "regdb.bin") to its allowlisted modem_a FAT16 path.
 * Returns true on match and writes NUL-terminated path into `out_path`.
 */
bool wuji_wifi_fw_map_name(const char *fw_key, char *out_path, size_t out_cap);

/* Open a file or directory using full VFAT LFN (+8.3 checksum) or 8.3 SFN. */
int wuji_fat16_open(struct wuji_fat16_vol *vol, const char *path,
                    struct wuji_fat16_file *out);

/* Read `len` bytes from an opened FAT16 regular file at byte `offset`. */
int wuji_fat16_read(struct wuji_fat16_vol *vol, const struct wuji_fat16_file *file,
                    uint64_t offset, void *dst, size_t len);

/*
 * High-level allowlisted Wi-Fi firmware reader: verifies `wuji_fat16_path_allowed(path)`,
 * opens the file, writes its exact byte length to `*size_out`, and if `dst != NULL`
 * reads the entire file (failing with WUJI_FAT16_ERR_RANGE if `dst_cap < file.size`).
 * Pass `dst == NULL, dst_cap == 0` to query the exact file size before allocating.
 */
int wuji_fat16_read_file(struct wuji_fat16_vol *vol, const char *path,
                         void *dst, size_t dst_cap, size_t *size_out);

/*
 * Strictly allowlist only WCN7860 Brahma Bluetooth firmware paths under
 * bluetooth_a:/image/:
 *   - image/brhbtfw<XX>.tlv | image/brhbtfw<XX>.mbn | image/brhbtfw<XX>.ver
 *   - image/brhbtnv<XX>.bin | image/brhbtnv<XX>.b<hex2..4>
 */
bool wuji_fat_bt_path_allowed(const char *path);

/*
 * Map a QcaBluetooth / Linux btqca.c firmware request (e.g. "qca/hmtbtfw20.tlv",
 * "qca/hmtnv20.bin", "qca/hmtnv20.b34") to its allowlisted Wuji bluetooth_a
 * FAT12 path ("image/brhbtfw20.tlv", "image/brhbtnv20.bin", "image/brhbtnv20.b34").
 * Also accepts already-mapped allowlisted "image/brhbt*" paths.
 */
bool wuji_fat_map_qca_bt_fw(const char *req, char *out_path, size_t out_cap);

/*
 * High-level allowlisted Bluetooth firmware reader for LUN 4 bluetooth_a (FAT12).
 * Enforces `wuji_fat_bt_path_allowed(path)` and a 4 MiB ceiling.
 */
int wuji_fat_bt_read_file(struct wuji_fat16_vol *vol, const char *path,
                          void *dst, size_t dst_cap, size_t *size_out);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_UFS_FAT16_H */
