# M3.1 GopFramebuffer integration status (2026-11-30)

## Done
- board.toml components already include GopFramebuffer; defconfig now has
  CONFIG_XNU_NATIVE_LEGACY_DISPLAY=y / CONFIG_XNU_NATIVE_MOBILE_DISPLAY=n.
- kernel archives: build-gop-legacy-display.py added after component:AppleKeyStoreState (position archive-10).
- scripts/build-gop-legacy-display.py ported from UniXNU-sheng into scripts/ (audit script comes
  from the UniXNU tree itself); both resolve in the build tree.

## Exact current gate (archive-10)
audit-mobile-graphics-legacy.py: "No reference candidate available". The ABI audit requires
build/xnu-prelink/native-owner-mobile-graphics-candidate.macho (or a native-owner-ufs-cpu-desktop-*
candidate): a prelink candidate whose .json plan pins the original IOMobileGraphicsFamily
executable (hash-identical for every device since Apple ships one kernelcache for 21H461).
Next step: identify how upstream produces candidates (native_prelink.py candidate mode or a
dedicated emit), produce the wuji candidate, run the audit, generate the ABI header and compile
NativeLegacyDisplay.

## Board inputs verified for the driver
1600x2560 portrait, Display_Reserved 0xFC800000 + 0x2B00000, 32 bpp; MDSS top 0x9800000 must
not be read before clocks (hazard noted in AGENTS.md); PE_current_console handoff comes from the
M1 firmware GOP (SimpleFbDxe).

# M3.2 SM8850 UFS plan (analysis, see report)

## M3.1 progress update (same day)
- Candidate mechanism cracked: the full-prelink kernel.json IS the emit plan (extents, original_executable_sha256).
  Wired as build/xnu-prelink/native-owner-mobile-graphics-candidate.macho + .json.
- audit-mobile-graphics-legacy.py passes: "PASS: original Legacy has 358 slots with nine abstract leaves"
  after seeding the device-independent runtime checkpoint constant (documented in this file).
- build-gop-legacy-display.py (with xcrun ar rcs -> xcrun libtool -static fix applied in scripts/) now generates
  OriginalLegacyFramebufferABI.h (358-slot class) and compiles NativeLegacyDisplay.
- REMAINING compile blockers (12 errors, two classes):
  1. 'missing field kt_zshared initializer' [-Werror,-Wmissing-designated-field-initializers] from
     _KALLOC_TYPE_DEFINE in the xnu-10063 kalloc headers: the driver replay drops -W flags from the xnu
     compile record and the appended list lacks -Wno-missing-designated-field-initializers.
  2. 'use of undeclared identifier queuedAfter' in NativeLegacyDisplay.cpp:607 - the generated ABI header does
     not provide queue helpers; revision skew between sheng's build-gop script and the pinned GopFramebuffer
     component (96c18349) needs alignment (porting task).

## M3.1 final state this round
- Full ABI chain cracked offline: candidate wiring (prelink kernel.json = emit plan), audit PASS
  (358 slots, 9 abstract leaves), codegen OriginalLegacyFramebufferABI.h with queuedAfter,
  driver compiles -Werror clean, archives build via libtool.
- build-arm-driver.py upstream fix: -Wno-missing-designated-field-initializers appended
  (drivers replay drops xnu -W flags; xnu-10063 kalloc.h needs the suppression).
- LINK BLOCKER isolated precisely: cctools-port ld64-956.6 segfaults reproducibly when the
  500KB NativeLegacyDisplay object enters the kernel link (with or without original-bindings.o
  or late-init staging). Kernel links fine without it (hash 938034b verified). Plain and
  transformed objects both crash; ld -r accepts them individually. NOT memory, NOT parallelism.
  Needs: cctools-port investigation or upstream comparison of sheng's exact link inputs.
- Separately noted: LD_KERNEL_ARCHIVES inclusion evidence inconsistent in some runs - the
  archive sometimes missing from link entirely (make dependency caching). Both issues documented.

## M3.2a wuji_ufs status
- scripts/wuji_ufs.c.txt: full port of pudding_ufs.c (2573 lines): same SM8850 legacy-UTRL
  takeover (no MCQ init), ufshc 0x1D84000/0x3000, apps-smmu 0x15000000 stream 0x60,
  rd=wujiufs0, userdata bounds 5661992..61390842 with strict GPT CRC/GUID/bounds validation.
- scripts/wuji_ufs_extents.h: MOCK_EXTENTS placeholder (clearly marked, replace from device FIEMAP).
- wuji_verified_root*.h/inc: ported verbatim (device-independent).
- scripts/patch-wuji-ufs.py: installs driver into xnu tree (conf/files + IOKitBSDInit hook).
- scripts/wuji_ufs_support.c: documented offline stubs for board externs.
- tests/test_wuji_ufs.c: 16 ASan/UBSan checks ALL PASS (GPT crc positive/negative, signature,
  header-size bounds, crc32 vector, le round-trips, userdata entry GUID/bounds/edge cases).
- TODO next round: run patch-wuji-ufs.py + kernel compile, extent overlap/segmented-read tests,
  log-write whitelist tests.
