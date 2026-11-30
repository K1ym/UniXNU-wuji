# M2.3 macOS arm64e Linux build status (2026-11-30)

## Done
- macos-27.3-26C5035r dual profile wired in board.toml (defconfig wuji_macos_defconfig, package.defconfig,
  os_overrides kernel/payload/adt/bootimg.image ramdisk_compression=uefi-chunks).
- xnu-12377 fetched (ac9718fb) + IPSW members via HTTP range (kernelcache.decompressed 124.5 MB, DeviceTree, 3 trust caches).
- Patch series resolved for xnu-12377: arm64e arch series + soc xnu-12377 context patches
  (native-smp-secondary, sheng-platform-power from sm8550-common) + device patches
  0001 sleep hook, 0002 LINUX-ONLY ptrauth workaround, 0003 inert owner-root globals.
- All patches apply cleanly; whole kernel compiles (~200 s) with LLVM 24 toolchain.
- Upstream kernel.py hardcodes fixed locally (worth upstreaming):
  DARWIN_TRIPLE hardcoded arm64-apple-ios17.0 -> derived from arch profile + os ios_version;
  UNIXNU_SDK_VERSION hardcoded 17.0 -> profile ios_version. Without these, -Werror driver builds die on
  '-mios-version-min=27.0' vs '--target=arm64e-apple-ios17.0.0'.
- defconfig: XNU_CRYPTO_BOOTSTRAP=source (prelinked mode undefines corecrypto symbols in xnu-12377), chained fixups.

## Remaining link blockers (final link, mach.development.bcm2837.unstripped.noctf)
1. libcc_kext.a built for iOS-arm64 (stale from before the triple fix) - rebuild fakeroot libs with correct env.
2. LLVM PGO runtime missing for arm64e: __llvm_profile_get_size_for_buffer_internal/__write_buffer_internal
   referenced by OSKext PGO grab; our toolchain ships no arm64e profile runtime.
3. _native_exit_trace referenced from kern_exit.o (boot-progress family); no definition found in the
   xnu-12377 patch series as applied - needs the upstream integration answer.
4. _native_owner_root_mount_device etc: solved via patch 0003 (inert globals) - verify applied in final link.

## Key finding
Upstream builds macOS kernels on macOS with Xcode 26 clang. On Linux this needs:
patched llvm for __ptrauth 4-arg form (we workaround semantically, see 0002), correct deployment triples,
and completion of the remaining integration (PGO runtime or CONFIG_PGO off, exit-trace provider).
