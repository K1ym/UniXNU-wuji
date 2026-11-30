# ld64-956.6 segfault root cause (2026-11-30)

## Root cause CONFIRMED
cctools-port ld64-956.6 segfaults in the full kernel link when NativeLegacyDisplay.o
carries its LLVM-24 DWARF5 debug info (the object is 500,992 B of which ~80% is debug
sections). Stripping debug info (strip -S -> 92,136 B, zero __debug sections) makes the
identical link produce clean undefined-symbol errors instead of crashing, and with the
board-hook stub set complete the kernel links fully.

## NOT the cause (all bisected)
- original-bindings.o absolute symbols: present or absent, crash identical
- the python late-init Mach-O transform: plain object crashes the same
- memory (6 GiB free), parallel make (-j1 crashes identically), object corruption
- weak-vs-strong duplicate rules: ld64 reports real duplicate errors once DWARF is gone

## Resolution chain that closed the link
1. strip -S the driver object (proper fix queued: compile the driver with -g0 in
   build-gop-legacy-display.py or the driver replay; sheng presumably hits this on
   macOS where ld64 handles the DWARF fine)
2. 30 board-hook weak stubs (scripts/wuji_display_stubs.c) for the probe-implemented
   surface + 2 probe entry points; 9 surface/vsync hooks come from original-bindings.o
   absolute symbols (original kernelcache methods, intentionally NOT stubbed)
3. duplicate-symbol trap avoided by computing the stub set as bindings complement

## Result
kernel.macho 51,175,424 B sha256 b299c5799bc3fd1e1d567cf8fa1afaf4e1f69603efdbc2388035e60a71b1dbf5
79 NativeLegacyDisplay + 19 wuji_ufs symbols linked, full prelink.
