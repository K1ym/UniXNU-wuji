# UniXNU-wuji

UniXNU device repository for the **Lenovo Legion Y700 Wuji** (TB324ZC, Qualcomm SM8850 `canoe` v2, 12 GiB, 256 GB UFS).

Status: **M0** — Format 2 repository, local SM8850 layer and board DTS. Bootloader is locked; nothing has booted.
See [porting.toml](porting.toml) for per-area state and evidence.

| Item | Value |
| --- | --- |
| SoC | SM8850 canoe, soc_id 0x294 rev 2.0, vendor DTB index 8 + DTBO index 35 |
| RAM | 12 GiB: 0x80000000 + 2 GiB, 0x880000000 + 10 GiB |
| Panel | RM693A0 Tianma AMOLED 1600x2560, command mode, DSC |
| Touch | Goodix GT9976N on QUP SE19 SPI |
| GPU | Adreno840v2 (gen8-2-1), firmware gen80200_* |
| userdata | LUN 0, LBA 4096, 5661992..61390842 |

## Layout

- `soc/sm8850/` — local transition SoC layer (selected by `feeds.toml` `local = "soc/sm8850"`) until a reviewed `UniXNU-sm8850-common` exists.
- `dts/wuji.dts` — board DTS.
- `proprietary-files.txt` — firmware inputs and hashes; copies stay in the ignored `.cache/`.

## Check

From the UniXNU checkout:

```sh
./unixnu defconfig wuji_defconfig -D ../UniXNU-wuji
./unixnu status --json -D ../UniXNU-wuji
./unixnu tree -D ../UniXNU-wuji
python3 scripts/porting-record.py check --device ../UniXNU-wuji
```

Guides: [Port a device](https://unixnu.com/porting/), [device repository](https://unixnu.com/porting/device-repository),
[SoC support](https://unixnu.com/porting/soc-support), [records](https://unixnu.com/porting/records).
