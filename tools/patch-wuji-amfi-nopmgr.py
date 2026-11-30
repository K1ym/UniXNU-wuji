#!/usr/bin/env python3
"""wuji: let the unchanged, prelinked AppleMobileFileIntegrity live without an ApplePMGRNub.

AMFI's developer-mode latch (iPadOS 17.7.11 21H461 kernelcache, prelinked by XnuPrelink with slide -0x1000000):

  fffffff004aaeb00  adrp/add x0, "ApplePMGRNub"          (0xfffffff0042dde02)
  fffffff004aaeb0c  bl  IOService::serviceMatching
  fffffff004aaeb20  bl  IOService::waitForMatchingService(dict, 0x6fc23ac00 ns ~= 30 s)
  fffffff004aaeb34  bl  OSMetaClassBase::safeMetaCast
  fffffff004aaeb38  cbz x0, fffffff004aaecfc     -> bl panic thunk fffffff004ac93e4
                                                    "AMFI: No PMGR?\\n" @ConfigurationSettings.cpp:235
  fffffff004aaeb40  read / orr #4 / write through the PMGR provider (nub+0x88, vtable slots 320/321)
  fffffff004aaeb74  release the matching dictionary (x19), continue at fffffff004aaeb88

The patch retargets the cbz to fffffff004aaeb74: with no PMGR the latch write is skipped (no replacement
nub, no MMIO) and boot continues; with a PMGR the original path is unchanged.
On-device verified 2026-11-30 (wuji-m2-am-boot.img): no panic, kernel waits for the root device.

Board alternatives that avoid patching Apple code: reduce kernel.prelink.roots like the SM8750 ports
(erhai), or instantiate the original ApplePMGR/ApplePMGRNub like UniXNU-sheng.
"""
import struct, sys

SITE = 0xFFFFFFF004AAEB38
CONTEXT = {  # original instructions that must match before patching
    0xFFFFFFF004AAEB34: 0x94006C64,   # bl safeMetaCast
    0xFFFFFFF004AAEB38: 0xB4000E20,   # cbz x0, ...ecfc
    0xFFFFFFF004AAEB3C: 0xAA0003F4,   # mov x20, x0
    0xFFFFFFF004AAEB40: 0x94006C46,   # bl provider read
    0xFFFFFFF004AAEB44: 0x321E0015,   # orr w21, w0, #4
    0xFFFFFFF004AAED04: 0x940069B8,   # bl panic thunk (No PMGR)
}
TARGET = 0xFFFFFFF004AAEB74
NEW = 0xB4000000 | (((TARGET - SITE) // 4) << 5)  # cbz x0, ...eb74


def main(path):
    d = bytearray(open(path, 'rb').read())
    ncmds = struct.unpack_from('<I', d, 16)[0]; off = 32; segs = []
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from('<II', d, off)
        if cmd == 0x19:
            vm, vs, fo, fs = struct.unpack_from('<QQQQ', d, off + 24); segs.append((vm, fs, fo))
        off += sz

    def fo(va):
        for vm, fs, f in segs:
            if vm <= va < vm + fs:
                return f + va - vm
        raise SystemExit(f'{va:#x} is not file-backed')

    cur = struct.unpack_from('<I', d, fo(SITE))[0]
    if cur == NEW:
        print('AMFI no-PMGR fix already applied'); return
    for va, want in CONTEXT.items():
        got = struct.unpack_from('<I', d, fo(va))[0]
        if got != want:
            raise SystemExit(f'{va:#x} holds {got:#010x}, expected {want:#010x}: not the 21H461 AMFI this fix is for')
    struct.pack_into('<I', d, fo(SITE), NEW)
    open(path, 'wb').write(d)
    print(f'AMFI no-PMGR: cbz at {SITE:#x} -> {TARGET:#x}')


if __name__ == '__main__':
    main(sys.argv[1])
