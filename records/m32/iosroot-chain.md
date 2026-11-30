# iosroot.img offline chain status (2026-11-30)

## DONE
- userdata-root.img built: 9,382,658,048 B (8.74 GiB) at out/wuji/ipados-17.7.11-21H461/wuji/userdata/
  OS 6,077,580,800 B @0x100000 sha256 e5634d04a8ac35f024845f583394e0a35deb26a04cb0c00286a8674e25a9a4f2
  SystemOS 3,303,014,400 B @0x16a600000 sha256 b4908cde41d23e6bc05e6af51a2c9eeb00cf0f863a6a18b1600c96a3fd70414f
  layout identical to pudding GEOMETRY (same 21H461 IPSW).
- tools/pinfile: static aarch64 ELF (F2FS_IOC_SET_PIN_FILE + FIEMAP JSON extents export), host-verified compile.
  NOT run on device - nothing flashed or pushed.

## REMAINING (next round, all offline-capable)
1. make-root-policies.py --window OS=<os-image>:<uuid> --window SystemOS=<systemos-image>:<uuid>
   (volume UUIDs extracted from the APFS superblocks of the two windows inside userdata-root.img;
   pudding gen-pudding-verified-root.py shows the extraction+validation contract)
2. host verification (VerifiedRoot tests/check.py) then gen-wuji-verified-root.py -> wuji_verified_root_data.h
3. on-device step (LATER, with user present): copy image to /data/local/tmp/iosroot.img, run pinfile pin,
   pinfile extents > json -> regenerate scripts/wuji_ufs_extents.h replacing MOCK_EXTENTS.
