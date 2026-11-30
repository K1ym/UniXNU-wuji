# M2.3 macOS arm64e Linux build status (final, 2026-11-30)

## WORKING
- Dual profile wired (board.toml os_overrides for macos-27.3-26C5035r; iPadOS line unaffected, record check green).
- arm64e XNU 12377 kernel: all 66+ patches apply, full kernel compiles and LINKS on Linux (LLVM 24 toolchain).
- Device patch series xnu-12377: 0001 sleep hook, 0002 LINUX-ONLY ptrauth workaround, 0003 inert owner-root globals,
  0004 weak native_exit_trace stub + unixnu_kernel_stack_shift, 0005 LINUX-ONLY no-pgo.
- Upstream fixes (records/m23/kernel.py-triple-sdk-fix.patch, worth upstreaming):
  DARWIN_TRIPLE/UNIXNU_SDK_VERSION derived from arch+ios_version; prepare-xnu.py libcc target arch fix;
  build-corecrypto-14.py archives now use xcrun libtool -static instead of GNU ar xcrun fallback
  (GNU ar wrote no valid Mach-O SYMDEF, ld64 could not resolve corecrypto_kext_start).

## REMAINING BLOCKER (upstream tooling, host-independent)
emit_prelink.py pairs the fileset fine (3430 functions, 287 data of 3856 targets; 139 unpaired, 0 conflicts),
then Layout() calls kc_image.fixups() on the original macOS 27.3 fileset kernelcache and hits
'Chained fixup imports are not supported' (kc_image.py). The cache is verified byte-exact against the
profile pin d1003b51... so this is a parser limitation of XnuPrelink for this kernelcache's chained
import tables, not a Linux-specific failure. Needs upstream answer or fixture support.

## ptrauth status
0002 workaround is compile-validation only (drops the authenticates-null-values 4th arg).
Production macOS kernels must build on macos-26 runner with Xcode 26.
