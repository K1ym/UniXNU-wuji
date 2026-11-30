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
