# M2.3 COMPLETE (2026-11-30)

## macOS 27.3 (26C5035r) arm64e on Linux — full offline chain verified
- kernel.macho prelinked: 142,114,816 B sha256 f863bb262b52a8d890587749dc58644b18bb36851e619a8bc94f8f6e14e663cc
- prelink pairing: 3430 functions + 287 data of 3856 kext-facing targets, 139 unpaired, 0 conflicts
- payload.img 192 MiB FAT (Mac17,11 ADT, 3-module trust bundle 451,264 B sha256 002db2e6)
- boot.img 44,269,568 B < 96 MiB boot_a limit (uefi-chunks compression, ramdisk_bytes 40,054,936)

## The chained-imports root cause (confirmed)
native kernel had ONE chained-fixups import: _native_exit_trace. Weak DEFINITIONS (even local
stubs) make cctools ld64 emit chained import entries, which XnuPrelink's parser rejects
(kc_image.py 'Chained fixup imports are not supported'). Strong definition resolves it.
unixnu_kernel_stack_shift follows sheng zzzz-sheng-ipados27-bringup.patch: aligned allocation
(kernel_stack_size + 3 pages), shift 15 on 4 KiB.

## ptrauth / production note
0002 ptrauth workaround and 0005 no-pgo are compile-validation only. Production kernels: macos-26 runner.
