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
