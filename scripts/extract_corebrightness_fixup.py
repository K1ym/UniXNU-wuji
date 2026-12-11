#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""
Extract the exact XNU native-text-fixup entry for disabling CoreBrightness SyncDBV
on iPadOS 27 (both 24A446 arm64e and 24B156 arm64e) or any compatible arm64/arm64e
dyld_shared_cache.

Supported mechanisms:
  1. iPadOS 27.0.1 (24A446) MG gate in _DisplayCreateWithCapabilitiesAndID:
       adrp x0, #cfstring_page
       add  x0, x0, #off              ; CFString "DeviceSupportsFrameSynchronousBrightness"
       bl   _MGGetBoolAnswer_stub
       cbz  w0, +disp                 ; skips "Enabling SyncDBV" + CBFrameLink setup
     Patching that single 4-byte CBZ instruction to an unconditional B +disp
     (e.g. 0x22a81c3d8: 40070034 -> 3a000014) cleanly disables SyncDBV and forces
     CoreBrightness onto its native GCD fade timer path.

  2. iPadOS 27 (24B156 / Elden) GOT load next to "SyncDBV":
       adrp xM, #got_page
       ldr  xD, [xM, #kCFBooleanTrue_got_off]
     Patching that single 4-byte LDR instruction to load the adjacent _kCFBooleanFalse
     GOT slot in the same page forces SyncDBV=false inside CoreBrightness.

Usage:
  python3 scripts/extract_corebrightness_fixup.py /path/to/dyld_dir_or_mounted_os_root
  python3 scripts/extract_corebrightness_fixup.py --mode 24a446 /path/to/dyld_dir
  python3 scripts/extract_corebrightness_fixup.py --self-test
"""

from __future__ import annotations

import argparse
import glob
import json
import os
import re
import struct
import sys
import tempfile
from dataclasses import dataclass
from typing import Dict, List, Optional, Sequence, Set, Tuple

UNIXNU_FIXUP_RE = re.compile(
    r"^[A-Za-z0-9_.\-]{1,63},[0-9a-fA-F]{1,16},(?:[0-9a-fA-F]{2}){1,16},(?:[0-9a-fA-F]{2}){1,16}$"
)

# Mach-O 64-bit constants
MH_MAGIC_64 = 0xFEEDFACF
LC_SEGMENT_64 = 0x19
LC_DYLD_INFO = 0x22
LC_DYLD_INFO_ONLY = 0x80000022
LC_DYLD_EXPORTS_TRIE = 0x80000033

COREFOUNDATION_PATH = "/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation"
COREBRIGHTNESS_PATH = "/System/Library/PrivateFrameworks/CoreBrightness.framework/CoreBrightness"

MG_SYNCDBV_KEY = "DeviceSupportsFrameSynchronousBrightness"
ENABLING_SYNCDBV_LOG = "Enabling SyncDBV"


# ---------------------------------------------------------------------------
# ARM64 Instruction Decoders / Encoders
# ---------------------------------------------------------------------------

def sign_extend(val: int, bits: int) -> int:
    sign_bit = 1 << (bits - 1)
    return (val & (sign_bit - 1)) - (val & sign_bit)


def decode_adrp(insn: int, pc: int) -> Optional[Tuple[int, int]]:
    """Decode ADRP Xd, #page. Returns (rd, target_page) or None."""
    if (insn & 0x9F000000) != 0x90000000:
        return None
    rd = insn & 0x1F
    immlo = (insn >> 29) & 0x3
    immhi = (insn >> 5) & 0x7FFFF
    imm21 = sign_extend((immhi << 2) | immlo, 21)
    target_page = (pc & ~0xFFF) + (imm21 << 12)
    return rd, target_page


def encode_adrp(rd: int, pc: int, target_page: int) -> int:
    """Encode ADRP Xd, #page (used in self-tests and verification)."""
    if not (0 <= rd <= 31) or (target_page & 0xFFF) != 0:
        raise ValueError(f"invalid ADRP args rd={rd} target_page={target_page:#x}")
    delta_pages = (target_page - (pc & ~0xFFF)) >> 12
    if not (-(1 << 20) <= delta_pages < (1 << 20)):
        raise ValueError(f"ADRP delta out of range: {delta_pages:#x} pages")
    imm21 = delta_pages & 0x1FFFFF
    immlo = imm21 & 0x3
    immhi = (imm21 >> 2) & 0x7FFFF
    return 0x90000000 | (immlo << 29) | (immhi << 5) | rd


def decode_adr(insn: int, pc: int) -> Optional[Tuple[int, int]]:
    """Decode ADR Xd, #offset. Returns (rd, target_va) or None."""
    if (insn & 0x9F000000) != 0x10000000:
        return None
    rd = insn & 0x1F
    immlo = (insn >> 29) & 0x3
    immhi = (insn >> 5) & 0x7FFFF
    imm21 = sign_extend((immhi << 2) | immlo, 21)
    return rd, pc + imm21


def decode_add_imm64(insn: int) -> Optional[Tuple[int, int, int]]:
    """Decode 64-bit ADD Xd, Xn, #imm12{, lsl #12}. Returns (rd, rn, imm) or None."""
    if (insn & 0xFF800000) != 0x91000000:
        return None
    sh = (insn >> 22) & 1
    imm12 = (insn >> 10) & 0xFFF
    rn = (insn >> 5) & 0x1F
    rd = insn & 0x1F
    return rd, rn, imm12 << (12 if sh else 0)


def encode_add_imm64(rd: int, rn: int, imm: int) -> int:
    """Encode 64-bit ADD Xd, Xn, #imm12{, lsl #12}."""
    if not (0 <= rd <= 31 and 0 <= rn <= 31):
        raise ValueError("invalid reg")
    if 0 <= imm <= 0xFFF:
        sh, imm12 = 0, imm
    elif (imm & 0xFFF) == 0 and 0 <= (imm >> 12) <= 0xFFF:
        sh, imm12 = 1, imm >> 12
    else:
        raise ValueError(f"ADD immediate out of range: {imm:#x}")
    return 0x91000000 | (sh << 22) | (imm12 << 10) | (rn << 5) | rd


def decode_ldr_uimm64(insn: int) -> Optional[Tuple[int, int, int]]:
    """Decode 64-bit unsigned-offset LDR Xt, [Xn, #pimm]. Returns (rt, rn, byte_offset) or None."""
    if (insn & 0xFFC00000) != 0xF9400000:
        return None
    imm12 = (insn >> 10) & 0xFFF
    rn = (insn >> 5) & 0x1F
    rt = insn & 0x1F
    return rt, rn, imm12 * 8


def encode_ldr_uimm64(rt: int, rn: int, byte_offset: int) -> int:
    """Encode 64-bit unsigned-offset LDR Xt, [Xn, #pimm]."""
    if not (0 <= rt <= 31 and 0 <= rn <= 31):
        raise ValueError(f"invalid ARM64 register rt={rt} rn={rn}")
    if (byte_offset & 7) != 0 or not (0 <= byte_offset <= 0x7FF8):
        raise ValueError(f"LDR 64-bit unsigned offset out of range/unaligned: {byte_offset:#x}")
    imm12 = byte_offset >> 3
    return 0xF9400000 | (imm12 << 10) | (rn << 5) | rt


def decode_mov_reg64(insn: int) -> Optional[Tuple[int, int]]:
    """Decode 64-bit MOV Xd, Xm (ORR Xd, XZR, Xm). Returns (rd, rm) or None."""
    if (insn & 0xFFE0FFE0) != 0xAA0003E0:
        return None
    rd = insn & 0x1F
    rm = (insn >> 16) & 0x1F
    return rd, rm


def decode_cbz_cbnz(insn: int, pc: int) -> Optional[Tuple[bool, bool, int, int, int]]:
    """Decode CBZ/CBNZ Wt/Xt, label. Returns (is_64, is_nz, rt, disp, target_va) or None."""
    if (insn & 0x7E000000) != 0x34000000:
        return None
    is_64 = bool((insn >> 31) & 1)
    is_nz = bool((insn >> 24) & 1)
    rt = insn & 0x1F
    imm19 = sign_extend((insn >> 5) & 0x7FFFF, 19)
    disp = imm19 << 2
    return is_64, is_nz, rt, disp, pc + disp


def encode_cbz(rt: int, disp: int, is_64: bool = False, is_nz: bool = False) -> int:
    """Encode CBZ/CBNZ Wt/Xt, +disp."""
    if not (0 <= rt <= 31):
        raise ValueError(f"invalid register rt={rt}")
    if (disp & 3) != 0 or not (-(1 << 20) <= disp < (1 << 20)):
        raise ValueError(f"CBZ displacement out of range/unaligned: {disp:#x}")
    imm19 = (disp >> 2) & 0x7FFFF
    op = (0xB4000000 if is_64 else 0x34000000) | (0x01000000 if is_nz else 0)
    return op | (imm19 << 5) | rt


def decode_tbz_tbnz(insn: int, pc: int) -> Optional[Tuple[bool, int, int, int, int]]:
    """Decode TBZ/TBNZ Rt, #bit, label. Returns (is_nz, bit, rt, disp, target_va) or None."""
    if (insn & 0x7E000000) != 0x36000000:
        return None
    is_nz = bool((insn >> 24) & 1)
    bit = (((insn >> 31) & 1) << 5) | ((insn >> 19) & 0x1F)
    rt = insn & 0x1F
    imm14 = sign_extend((insn >> 5) & 0x3FFF, 14)
    disp = imm14 << 2
    return is_nz, bit, rt, disp, pc + disp


def decode_b_bl(insn: int, pc: int) -> Optional[Tuple[bool, int, int]]:
    """Decode B/BL label. Returns (is_link, disp, target_va) or None."""
    if (insn & 0x7C000000) != 0x14000000:
        return None
    is_link = bool((insn >> 31) & 1)
    imm26 = sign_extend(insn & 0x03FFFFFF, 26)
    disp = imm26 << 2
    return is_link, disp, pc + disp


def encode_b(disp: int, is_link: bool = False) -> int:
    """Encode unconditional B/BL +disp."""
    if (disp & 3) != 0 or not (-(1 << 27) <= disp < (1 << 27)):
        raise ValueError(f"B/BL displacement out of range/unaligned: {disp:#x}")
    imm26 = (disp >> 2) & 0x03FFFFFF
    return (0x94000000 if is_link else 0x14000000) | imm26


def is_call_insn(insn: int) -> bool:
    """True for BL / BLR / BLRAA / BLRAB / BLRAAZ / BLRABZ."""
    if (insn & 0xFC000000) == 0x94000000:  # BL
        return True
    if (insn & 0xFFFFFC1F) == 0xD63F0000:  # BLR
        return True
    if (insn & 0xFEFFF800) == 0xD63F0800:  # BLRAAZ/BLRABZ/BLRAA/BLRAB
        return True
    return False


def is_ret_or_uncond_branch(insn: int) -> bool:
    """True for RET / RETAA / RETAB / B."""
    if (insn & 0xFFFFFC1F) == 0xD65F0000:  # RET
        return True
    if insn in (0xD65F0BFF, 0xD65F0FFF):  # RETAA / RETAB
        return True
    if (insn & 0xFC000000) == 0x14000000:  # B
        return True
    return False


def insn_rd_conservative(insn: int) -> Optional[int]:
    """Return destination register Rd written by common data-proc / load instructions, if any."""
    # Stores (STR/STP) and branches do not write GPRs at bits [4:0]
    op0 = (insn >> 25) & 0xF
    if op0 in (0b1010, 0b1011):  # branches / system
        return None
    if (insn & 0x3B000000) == 0x39000000 and ((insn >> 22) & 3) == 0:  # STR unsigned imm
        return None
    if (insn & 0x3A000000) == 0x28000000 and ((insn >> 22) & 1) == 0:  # STP
        return None
    return insn & 0x1F


def reg_name(r: int, sp_ok: bool = False, width: int = 64) -> str:
    if r == 31:
        if sp_ok:
            return "sp" if width == 64 else "wsp"
        return "xzr" if width == 64 else "wzr"
    return f"{'x' if width == 64 else 'w'}{r}"


def format_insn_brief(insn: int, pc: int) -> str:
    adrp = decode_adrp(insn, pc)
    if adrp is not None:
        return f"adrp {reg_name(adrp[0])}, {adrp[1]:#x}"
    adr = decode_adr(insn, pc)
    if adr is not None:
        return f"adr {reg_name(adr[0])}, {adr[1]:#x}"
    add = decode_add_imm64(insn)
    if add is not None:
        return f"add {reg_name(add[0], True)}, {reg_name(add[1], True)}, #{add[2]:#x}"
    ldr = decode_ldr_uimm64(insn)
    if ldr is not None:
        return f"ldr {reg_name(ldr[0])}, [{reg_name(ldr[1], True)}, #{ldr[2]:#x}]"
    mov = decode_mov_reg64(insn)
    if mov is not None:
        return f"mov {reg_name(mov[0])}, {reg_name(mov[1])}"
    cb = decode_cbz_cbnz(insn, pc)
    if cb is not None:
        is_64, is_nz, rt, disp, tgt = cb
        mnem = "cbnz" if is_nz else "cbz"
        return f"{mnem} {reg_name(rt, width=64 if is_64 else 32)}, {tgt:#x} ({disp:+#x})"
    tb = decode_tbz_tbnz(insn, pc)
    if tb is not None:
        is_nz, bit, rt, disp, tgt = tb
        mnem = "tbnz" if is_nz else "tbz"
        return f"{mnem} {reg_name(rt, width=64 if bit >= 32 else 32)}, #{bit}, {tgt:#x} ({disp:+#x})"
    br = decode_b_bl(insn, pc)
    if br is not None:
        is_link, disp, tgt = br
        return f"{'bl' if is_link else 'b'} {tgt:#x} ({disp:+#x})"
    if is_call_insn(insn):
        return f"call ({insn:#010x})"
    if is_ret_or_uncond_branch(insn):
        return f"branch/ret ({insn:#010x})"
    return f".word {insn:#010x}"


# ---------------------------------------------------------------------------
# Dyld Shared Cache Reader (Multi-Subcache v1/v2) & Slide Info Pointer Decoder
# ---------------------------------------------------------------------------

@dataclass
class SlideInfo:
    version: int = 0
    value_add: int = 0
    value_mask: int = 0xFFFFFFFFFFFFFFFF


@dataclass
class DscMapping:
    va_start: int
    va_end: int
    file_path: str
    file_name: str
    file_offset: int
    init_prot: int
    max_prot: int
    slide: SlideInfo


@dataclass
class SubCacheEntry:
    index: int
    uuid: bytes
    cache_vm_offset: int
    file_suffix: str
    file_path: str
    uuid_verified: bool


def decode_dsc_pointer(raw: int, slide: SlideInfo) -> int:
    """Decode an on-disk dyld_shared_cache pointer using its mapping's slide info (v0/v2/v3/v5)."""
    if raw == 0:
        return 0
    if slide.version == 5:
        # dyld_cache_slide_pointer5: both regular and auth store 34-bit runtimeOffset in bits [33:0]
        return slide.value_add + (raw & 0x3FFFFFFFF)
    if slide.version == 3:
        # dyld_cache_slide_pointer3: bit 63 = authenticated
        if (raw >> 63) & 1:
            return slide.value_add + (raw & 0xFFFFFFFF)
        # plain: pointerValue in bits [50:0]
        return raw & ((1 << 51) - 1)
    if slide.version == 2:
        val = raw & slide.value_mask
        return (val + slide.value_add) if val != 0 else 0
    return raw


def parse_slide_info(f, si_off: int, si_sz: int) -> SlideInfo:
    if si_off == 0 or si_sz < 4:
        return SlideInfo()
    f.seek(si_off)
    head = f.read(min(si_sz, 48))
    if len(head) < 4:
        return SlideInfo()
    ver = struct.unpack_from("<I", head, 0)[0]
    if ver == 5 and len(head) >= 24:
        value_add = struct.unpack_from("<Q", head, 16)[0]
        return SlideInfo(version=5, value_add=value_add)
    if ver == 3 and len(head) >= 24:
        auth_value_add = struct.unpack_from("<Q", head, 16)[0]
        return SlideInfo(version=3, value_add=auth_value_add)
    if ver == 2 and len(head) >= 40:
        delta_mask, value_add = struct.unpack_from("<2Q", head, 24)
        return SlideInfo(version=2, value_add=value_add, value_mask=(~delta_mask) & 0xFFFFFFFFFFFFFFFF)
    return SlideInfo(version=ver)


def resolve_dsc_dir(input_path: str, arch: str) -> Tuple[str, str]:
    """Accept a DSC directory, a single main cache file, or a mounted iPadOS root."""
    p = os.path.abspath(input_path)
    if os.path.isfile(p):
        base = os.path.basename(p)
        d = os.path.dirname(p)
        prefix = base.split(".", 1)[0]
        return d, prefix

    candidates = [
        p,
        os.path.join(p, "System", "Library", "Caches", "com.apple.dyld"),
        os.path.join(p, "private", "preboot", "Cryptexes", "OS", "System", "Library", "Caches", "com.apple.dyld"),
        os.path.join(p, "System", "Cryptexes", "OS", "System", "Library", "Caches", "com.apple.dyld"),
    ]
    prefixes = (
        ["dyld_shared_cache_arm64e", "dyld_shared_cache_arm64"]
        if arch == "auto"
        else [f"dyld_shared_cache_{arch}"]
    )
    for cand in candidates:
        if not os.path.isdir(cand):
            continue
        for pref in prefixes:
            if os.path.isfile(os.path.join(cand, pref)) or glob.glob(os.path.join(cand, pref + ".*")):
                return cand, pref
    raise FileNotFoundError(
        f"No dyld_shared_cache ({', '.join(prefixes)}) found under {input_path}"
    )


def _is_valid_subcache_suffix(raw32: bytes) -> bool:
    if not raw32 or raw32[0] != ord("."):
        return False
    nul = raw32.find(0)
    if nul <= 1:
        return False
    body = raw32[:nul]
    return all(0x21 <= b <= 0x7E for b in body)


class DyldSharedCache:
    def __init__(self, dsc_dir: str, prefix: str) -> None:
        self.dsc_dir = dsc_dir
        self.prefix = prefix
        self.mappings: List[DscMapping] = []
        self.subcaches: List[SubCacheEntry] = []
        self.images: Dict[str, int] = {}
        self.base_address: int = 0
        self.main_uuid: bytes = b""
        self._handles: Dict[str, object] = {}
        self._load_all()

    def close(self) -> None:
        for f in self._handles.values():
            try:
                f.close()
            except Exception:
                pass
        self._handles.clear()

    def _open(self, path: str):
        f = self._handles.get(path)
        if f is None:
            f = open(path, "rb")
            self._handles[path] = f
        return f

    def _parse_subcache_array(self, main_path: str, f, hdr: bytes, mo: int) -> List[str]:
        """Parse Apple's dyld_cache_header subCacheArrayOffset/Count (0x188/0x18C).
        Supports both v2 (56-byte dyld_subcache_entry with fileSuffix[32]) and
        v1 (24-byte dyld_subcache_entry_v1)."""
        if mo < 0x190 or len(hdr) < 0x190:
            return []
        sc_off, sc_cnt = struct.unpack_from("<2I", hdr, 0x188)
        if sc_off == 0 or sc_cnt == 0 or sc_cnt > 512:
            return []

        file_size = os.path.getsize(main_path)
        if sc_off >= file_size:
            return []

        # Detect v2 (56-byte with fileSuffix[32]) vs v1 (24-byte without fileSuffix)
        use_v2 = False
        if sc_off + sc_cnt * 56 <= file_size:
            f.seek(sc_off)
            probe = f.read(56)
            if len(probe) == 56 and _is_valid_subcache_suffix(probe[24:56]):
                use_v2 = True

        entry_sz = 56 if use_v2 else 24
        if sc_off + sc_cnt * entry_sz > file_size:
            return []

        f.seek(sc_off)
        table = f.read(sc_cnt * entry_sz)
        resolved: List[str] = []

        for idx in range(sc_cnt):
            off = idx * entry_sz
            sc_uuid = table[off : off + 16]
            vm_off = struct.unpack_from("<Q", table, off + 16)[0]
            sub_path = ""
            suffix = ""

            if use_v2:
                raw_suf = table[off + 24 : off + 56]
                suffix = raw_suf.split(b"\0", 1)[0].decode("ascii", "replace")
                cand = os.path.join(self.dsc_dir, self.prefix + suffix)
                if os.path.isfile(cand):
                    sub_path = cand
            else:
                for cand_suf in (f".{idx + 1}", f".{idx + 1:02d}"):
                    cand = os.path.join(self.dsc_dir, self.prefix + cand_suf)
                    if os.path.isfile(cand):
                        suffix = cand_suf
                        sub_path = cand
                        break

            uuid_ok = False
            if sub_path:
                sf = self._open(sub_path)
                sf.seek(0)
                shdr = sf.read(0x68)
                if len(shdr) >= 0x68 and shdr.startswith(b"dyld_v1"):
                    sub_uuid = shdr[0x58:0x68]
                    uuid_ok = (sc_uuid == b"\0" * 16) or (sub_uuid == sc_uuid)
                resolved.append(sub_path)

            self.subcaches.append(
                SubCacheEntry(
                    index=idx,
                    uuid=sc_uuid,
                    cache_vm_offset=vm_off,
                    file_suffix=suffix,
                    file_path=sub_path,
                    uuid_verified=uuid_ok,
                )
            )
        return resolved

    def _load_all(self) -> None:
        files: List[str] = []
        seen: Set[str] = set()

        def add_file(path: str) -> None:
            ap = os.path.abspath(path)
            if ap not in seen and os.path.isfile(ap):
                seen.add(ap)
                files.append(ap)

        main_path = os.path.join(self.dsc_dir, self.prefix)
        if os.path.isfile(main_path):
            add_file(main_path)
            mf = self._open(os.path.abspath(main_path))
            mf.seek(0)
            mhdr = mf.read(0x200)
            if len(mhdr) >= 0x68 and mhdr.startswith(b"dyld_v1"):
                self.main_uuid = mhdr[0x58:0x68]
                mo = struct.unpack_from("<I", mhdr, 0x10)[0]
                for sc_path in self._parse_subcache_array(os.path.abspath(main_path), mf, mhdr, mo):
                    add_file(sc_path)

        # Also include any companion subcache files on disk not listed (e.g. stripped/synthetic tests)
        for p in sorted(glob.glob(os.path.join(self.dsc_dir, self.prefix + ".*"))):
            if p.endswith((".map", ".symbols", ".json", ".txt")):
                continue
            add_file(p)

        if not files:
            raise FileNotFoundError(f"No subcache files matching {self.prefix}* in {self.dsc_dir}")

        for p in files:
            f = self._open(p)
            f.seek(0)
            hdr = f.read(0x200)
            if len(hdr) < 0x30 or not hdr.startswith(b"dyld_v1"):
                continue
            mo, mc, io_old, ic_old = struct.unpack_from("<4I", hdr, 0x10)
            if self.base_address == 0 and len(hdr) >= 0x28:
                dyld_base = struct.unpack_from("<Q", hdr, 0x20)[0]
                if dyld_base:
                    self.base_address = dyld_base
            ms_off, ms_cnt = (struct.unpack_from("<2I", hdr, 0x138) if mo >= 0x140 and len(hdr) >= 0x140 else (0, 0))
            io_new, ic_new = (struct.unpack_from("<2I", hdr, 0x1C0) if mo >= 0x1C8 and len(hdr) >= 0x1C8 else (0, 0))

            fname = os.path.basename(p)
            if ms_cnt > 0 and ms_off > 0:
                f.seek(ms_off)
                raw = f.read(ms_cnt * 56)
                for i in range(ms_cnt):
                    if (i + 1) * 56 > len(raw):
                        break
                    va, sz, foff, sioff, sisz, _flags, maxp, initp = struct.unpack_from("<6Q2I", raw, i * 56)
                    if sz == 0:
                        continue
                    slide = parse_slide_info(f, sioff, sisz)
                    self.mappings.append(DscMapping(va, va + sz, p, fname, foff, initp, maxp, slide))
            elif mc > 0 and mo > 0:
                f.seek(mo)
                raw = f.read(mc * 32)
                for i in range(mc):
                    if (i + 1) * 32 > len(raw):
                        break
                    va, sz, foff, maxp, initp = struct.unpack_from("<3Q2I", raw, i * 32)
                    if sz == 0:
                        continue
                    self.mappings.append(DscMapping(va, va + sz, p, fname, foff, initp, maxp, SlideInfo()))

            if not self.images:
                io, ic = (io_new, ic_new) if ic_new > 0 else (io_old, ic_old)
                if ic > 0 and io > 0:
                    f.seek(io)
                    tbl = f.read(ic * 32)
                    for i in range(ic):
                        if (i + 1) * 32 > len(tbl):
                            break
                        addr, _mtime, _inode, path_off, _pad = struct.unpack_from("<3Q2I", tbl, i * 32)
                        f.seek(path_off)
                        raw_path = f.read(256).split(b"\0", 1)[0].decode("utf-8", "replace")
                        if raw_path:
                            self.images[raw_path] = addr

        self.mappings.sort(key=lambda m: m.va_start)
        if self.base_address == 0 and self.mappings:
            self.base_address = self.mappings[0].va_start

    def find_mapping(self, va: int) -> Optional[DscMapping]:
        lo, hi = 0, len(self.mappings) - 1
        while lo <= hi:
            mid = (lo + hi) // 2
            m = self.mappings[mid]
            if va < m.va_start:
                hi = mid - 1
            elif va >= m.va_end:
                lo = mid + 1
            else:
                return m
        return None

    def va_to_file(self, va: int) -> Optional[Tuple[DscMapping, int]]:
        m = self.find_mapping(va)
        if m is None:
            return None
        return m, m.file_offset + (va - m.va_start)

    def read_va(self, va: int, size: int) -> Optional[bytes]:
        loc = self.va_to_file(va)
        if loc is None:
            return None
        m, foff = loc
        if va + size > m.va_end:
            return None
        f = self._open(m.file_path)
        f.seek(foff)
        data = f.read(size)
        return data if len(data) == size else None

    def read_cstring(self, va: int, max_len: int = 128) -> Optional[bytes]:
        m = self.find_mapping(va)
        if m is None:
            return None
        avail = min(max_len, m.va_end - va)
        if avail <= 0:
            return None
        data = self.read_va(va, avail)
        if not data:
            return None
        nul = data.find(b"\0")
        return data[:nul] if nul >= 0 else data

    def read_pointer(self, va: int) -> Optional[Tuple[int, int]]:
        """Read 8-byte pointer at VA; returns (raw_u64, decoded_va) or None."""
        loc = self.va_to_file(va)
        if loc is None:
            return None
        m, foff = loc
        if va + 8 > m.va_end:
            return None
        f = self._open(m.file_path)
        f.seek(foff)
        raw_bytes = f.read(8)
        if len(raw_bytes) != 8:
            return None
        raw = struct.unpack("<Q", raw_bytes)[0]
        return raw, decode_dsc_pointer(raw, m.slide)


# ---------------------------------------------------------------------------
# Mach-O 64-bit & Export Trie Parser
# ---------------------------------------------------------------------------

@dataclass
class MachOSection:
    segname: str
    sectname: str
    addr: int
    size: int
    offset: int


@dataclass
class MachOImage:
    va: int
    segments: Dict[str, Tuple[int, int, int, int]]
    sections: List[MachOSection]
    exports_off: int
    exports_size: int


def parse_macho64(dsc: DyldSharedCache, image_va: int) -> MachOImage:
    hdr = dsc.read_va(image_va, 32)
    if not hdr:
        raise RuntimeError(f"Cannot read Mach-O header at {image_va:#x}")
    magic, _cputype, _cpusub, _ftype, ncmds, sizeofcmds, _flags, _res = struct.unpack("<8I", hdr)
    if magic != MH_MAGIC_64:
        raise RuntimeError(f"Unexpected Mach-O magic {magic:#x} at {image_va:#x}")
    cmds = dsc.read_va(image_va + 32, sizeofcmds)
    if not cmds:
        raise RuntimeError(f"Cannot read Mach-O load commands ({sizeofcmds} bytes) at {image_va:#x}")

    segments: Dict[str, Tuple[int, int, int, int]] = {}
    sections: List[MachOSection] = []
    exports_off = 0
    exports_size = 0
    pos = 0
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<2I", cmds, pos)
        if cmd == LC_SEGMENT_64:
            segname = cmds[pos + 8 : pos + 24].split(b"\0", 1)[0].decode("utf-8", "replace")
            vmaddr, vmsize, fileoff, filesize, _maxp, _initp, nsects, _sflags = struct.unpack_from(
                "<4Q4I", cmds, pos + 24
            )
            segments[segname] = (vmaddr, vmsize, fileoff, filesize)
            spos = pos + 72
            for _s in range(nsects):
                sectname = cmds[spos : spos + 16].split(b"\0", 1)[0].decode("utf-8", "replace")
                s_segname = cmds[spos + 16 : spos + 32].split(b"\0", 1)[0].decode("utf-8", "replace")
                s_addr, s_size, s_off = struct.unpack_from("<2QI", cmds, spos + 32)
                sections.append(MachOSection(s_segname, sectname, s_addr, s_size, s_off))
                spos += 80
        elif cmd == LC_DYLD_EXPORTS_TRIE:
            exports_off, exports_size = struct.unpack_from("<2I", cmds, pos + 8)
        elif cmd in (LC_DYLD_INFO, LC_DYLD_INFO_ONLY) and exports_size == 0:
            exports_off, exports_size = struct.unpack_from("<2I", cmds, pos + 40)
        pos += cmdsize

    return MachOImage(image_va, segments, sections, exports_off, exports_size)


def read_uleb128(buf: bytes, pos: int) -> Tuple[int, int]:
    val = 0
    shift = 0
    while True:
        b = buf[pos]
        pos += 1
        val |= (b & 0x7F) << shift
        if (b & 0x80) == 0:
            return val, pos
        shift += 7


def lookup_export_trie(trie: bytes, symbol: str) -> Optional[int]:
    """Look up an exported symbol in a Mach-O LC_DYLD_EXPORTS_TRIE. Returns image-relative offset."""
    def walk(off: int, prefix: str) -> Optional[int]:
        term_sz, pos = read_uleb128(trie, off)
        if term_sz > 0 and prefix == symbol:
            flags, p2 = read_uleb128(trie, pos)
            kind = flags & 0x3
            if (flags & 0x08) != 0:  # REEXPORT
                return None
            if kind == 0:  # REGULAR
                sym_off, _ = read_uleb128(trie, p2)
                return sym_off
        child_pos = pos + term_sz
        if child_pos >= len(trie):
            return None
        nchild = trie[child_pos]
        child_pos += 1
        for _ in range(nchild):
            end = trie.index(0, child_pos)
            edge = trie[child_pos:end].decode("utf-8", "replace")
            child_pos = end + 1
            next_off, child_pos = read_uleb128(trie, child_pos)
            cand = prefix + edge
            if symbol.startswith(cand):
                res = walk(next_off, cand)
                if res is not None:
                    return res
        return None

    if not trie:
        return None
    return walk(0, "")


def resolve_exported_symbol(dsc: DyldSharedCache, img: MachOImage, symbol: str) -> Optional[int]:
    if img.exports_size == 0 or "__LINKEDIT" not in img.segments:
        return None
    le_va, _le_sz, le_foff, _le_fsz = img.segments["__LINKEDIT"]
    exp_va = le_va + (img.exports_off - le_foff)
    trie = dsc.read_va(exp_va, img.exports_size)
    if not trie:
        return None
    off = lookup_export_trie(trie, symbol)
    return (img.va + off) if off is not None else None


# ---------------------------------------------------------------------------
# SyncDBV Fixup Extraction Engine (24A446 CBZ->B + 24B156 kCFBooleanTrue GOT)
# ---------------------------------------------------------------------------

@dataclass
class FixupCandidate:
    subcache_name: str
    subcache_path: str
    file_offset: int
    pc_va: int
    orig_insn: int
    new_insn: int
    rt: int
    rn: int
    got_page_va: int
    true_got_va: int
    false_got_va: int
    old_off: int
    new_off: int
    syncdbv_xref_va: int
    syncdbv_target_va: int
    syncdbv_kind: str  # "cfstring" or "cstring" or "oslogstring"
    dist_insns: int
    same_4k_page: bool
    context_lines: List[str]
    strategy: str = "24b156_cfbool_got"  # "24a446_cbz_to_b" or "24b156_cfbool_got"
    anchor_label: str = "SyncDBV"
    corroborated: bool = False
    bl_pc_va: int = 0
    branch_target_va: int = 0
    orig_bytes: bytes = b""
    new_bytes: bytes = b""

    @property
    def orig_hex(self) -> str:
        return self.orig_bytes.hex() if self.orig_bytes else struct.pack("<I", self.orig_insn).hex()

    @property
    def new_hex(self) -> str:
        return self.new_bytes.hex() if self.new_bytes else struct.pack("<I", self.new_insn).hex()

    @property
    def fixup_string(self) -> str:
        return f"{self.subcache_name},{self.file_offset:x},{self.orig_hex},{self.new_hex}"


def find_string_targets(
    dsc: DyldSharedCache,
    cb: MachOImage,
    target_str: bytes,
    include_oslog: bool = False,
) -> Dict[int, str]:
    """Return {va: kind} for every CFString and CString/OSLogString matching target_str inside CoreBrightness."""
    targets: Dict[int, str] = {}
    needle = target_str + b"\0"
    str_sects = {"__cstring"} | ({"__oslogstring"} if include_oslog else set())

    # 1. Exact CStrings (and optionally __TEXT,__oslogstring)
    for sec in cb.sections:
        if sec.sectname in str_sects and sec.size > 0:
            data = dsc.read_va(sec.addr, sec.size)
            if not data:
                continue
            kind = "oslogstring" if sec.sectname == "__oslogstring" else "cstring"
            start = 0
            while True:
                idx = data.find(needle, start)
                if idx < 0:
                    break
                if idx == 0 or data[idx - 1] == 0:
                    targets[sec.addr + idx] = kind
                start = idx + 1

    # 2. CFString structs across __DATA_CONST/__AUTH_CONST/__DATA,__cfstring
    for sec in cb.sections:
        if sec.sectname == "__cfstring" and sec.size >= 32:
            for off in range(0, sec.size - 31, 32):
                cf_va = sec.addr + off
                meta = dsc.read_va(cf_va + 24, 8)
                if not meta:
                    continue
                length = struct.unpack("<Q", meta)[0]
                if length != len(target_str):
                    continue
                ptr_res = dsc.read_pointer(cf_va + 16)
                if ptr_res is None:
                    continue
                raw_ptr, dec_va = ptr_res
                for cand_va in (dec_va, raw_ptr):
                    if cand_va == 0:
                        continue
                    s = dsc.read_cstring(cand_va, len(target_str) + 2)
                    if s == target_str:
                        targets[cf_va] = "cfstring"
                        targets.setdefault(cand_va, "cstring")
                        break

    return targets


def find_syncdbv_targets(
    dsc: DyldSharedCache, cb: MachOImage, target_str: bytes
) -> Dict[int, str]:
    """Compatibility wrapper for find_string_targets."""
    return find_string_targets(dsc, cb, target_str, include_oslog=False)


def pointer_matches_va(raw: int, decoded: int, target_va: int, base_addr: int = 0) -> bool:
    if decoded == target_va or raw == target_va:
        return True
    if (decoded & 0x00FFFFFFFFFFFFFF) == (target_va & 0x00FFFFFFFFFFFFFF):
        return True
    if base_addr != 0 and raw != 0 and (base_addr + (raw & 0x3FFFFFFFF)) == target_va:
        return True
    return False


def find_got_slot_in_page(
    dsc: DyldSharedCache, base_page: int, target_va: int
) -> Optional[Tuple[int, bool]]:
    """Search for an 8-byte GOT slot holding target_va reachable via LDR Xt, [xM, #0..0x7FF8].
    Prefers the exact same 4 KiB page first. Returns (slot_va, same_4k_page) or None."""
    for off in range(0, 0x1000, 8):
        ptr = dsc.read_pointer(base_page + off)
        if ptr is not None and pointer_matches_va(ptr[0], ptr[1], target_va, dsc.base_address):
            return base_page + off, True
    for off in range(0x1000, 0x8000, 8):
        ptr = dsc.read_pointer(base_page + off)
        if ptr is not None and pointer_matches_va(ptr[0], ptr[1], target_va, dsc.base_address):
            return base_page + off, False
    return None


def _dump_context(text_blobs: Sequence[Tuple[int, bytes]], center_pc: int) -> List[str]:
    lines: List[str] = []
    for base_va, code in text_blobs:
        if base_va <= center_pc < base_va + len(code):
            lo = max(base_va, center_pc - 16)
            hi = min(base_va + len(code), center_pc + 20)
            for a in range(lo, hi, 4):
                w = struct.unpack_from("<I", code, a - base_va)[0]
                mark = " >>> " if a == center_pc else "     "
                lines.append(f"{mark}{a:#x}: {struct.pack('<I', w).hex()}  {format_insn_brief(w, a)}")
            break
    return lines


def _verify_disk_bytes(mapping: DscMapping, file_off: int, expected: bytes) -> None:
    with open(mapping.file_path, "rb") as vf:
        vf.seek(file_off)
        disk_bytes = vf.read(len(expected))
    if disk_bytes != expected:
        raise RuntimeError(f"Disk byte mismatch at {mapping.file_name}+{file_off:#x}")


def _verify_disk_insn(mapping: DscMapping, file_off: int, orig_insn: int) -> None:
    _verify_disk_bytes(mapping, file_off, struct.pack("<I", orig_insn))


def _extract_24a446_mg_gate(
    dsc: DyldSharedCache,
    cb_img: MachOImage,
    text_blobs: Sequence[Tuple[int, bytes]],
    mg_key: str = MG_SYNCDBV_KEY,
) -> Tuple[List[FixupCandidate], Dict[str, object]]:
    """Locate iPadOS 27.0.1 (24A446) _DisplayCreateWithCapabilitiesAndID SyncDBV gate:
       adrp/add x0, CFString("DeviceSupportsFrameSynchronousBrightness")
       bl _MGGetBoolAnswer_stub
       cbz w0, +disp   -> patch to: b +disp
    Corroborated when "Enabling SyncDBV" xref lies strictly inside (cbz_pc, cbz_pc + disp).
    """
    mg_targets = find_string_targets(dsc, cb_img, mg_key.encode("utf-8"), include_oslog=False)
    enabling_targets = find_string_targets(
        dsc, cb_img, ENABLING_SYNCDBV_LOG.encode("utf-8"), include_oslog=True
    )

    mg_xrefs: List[Tuple[int, int, int, str, int, bytes]] = []  # (pc, rd, target_va, kind, base_va, code)
    enabling_xref_pcs: List[int] = []

    if mg_targets:
        for base_va, code in text_blobs:
            n_insns = len(code) // 4
            reg_page: Dict[int, int] = {}

            for i in range(n_insns):
                pc = base_va + i * 4
                insn = struct.unpack_from("<I", code, i * 4)[0]

                adrp = decode_adrp(insn, pc)
                if adrp is not None:
                    reg_page[adrp[0]] = adrp[1]
                    continue

                adr = decode_adr(insn, pc)
                if adr is not None:
                    rd, target = adr
                    reg_page.pop(rd, None)
                    if target in mg_targets:
                        mg_xrefs.append((pc, rd, target, mg_targets[target], base_va, code))
                    if target in enabling_targets:
                        enabling_xref_pcs.append(pc)
                    continue

                add = decode_add_imm64(insn)
                if add is not None:
                    rd, rn, imm = add
                    base = reg_page.get(rn)
                    reg_page.pop(rd, None)
                    if base is not None:
                        target = base + imm
                        if target in mg_targets:
                            mg_xrefs.append((pc, rd, target, mg_targets[target], base_va, code))
                        if target in enabling_targets:
                            enabling_xref_pcs.append(pc)
                    continue

                ldr = decode_ldr_uimm64(insn)
                if ldr is not None:
                    rt, rn, byte_off = ldr
                    base = reg_page.get(rn)
                    reg_page.pop(rt, None)
                    if base is not None:
                        slot_va = base + byte_off
                        if slot_va in mg_targets:
                            mg_xrefs.append((pc, rt, slot_va, mg_targets[slot_va], base_va, code))
                        elif slot_va in enabling_targets:
                            enabling_xref_pcs.append(pc)
                        else:
                            ptr = dsc.read_pointer(slot_va)
                            if ptr is not None:
                                for cand_va in (ptr[1], ptr[0]):
                                    if cand_va in mg_targets:
                                        mg_xrefs.append((pc, rt, cand_va, mg_targets[cand_va], base_va, code))
                                        break
                                    if cand_va in enabling_targets:
                                        enabling_xref_pcs.append(pc)
                                        break
                    continue

                mov = decode_mov_reg64(insn)
                if mov is not None:
                    rd, rm = mov
                    if rm in reg_page:
                        reg_page[rd] = reg_page[rm]
                    else:
                        reg_page.pop(rd, None)
                    continue

                if is_call_insn(insn):
                    for r in range(19):
                        reg_page.pop(r, None)
                    continue

                if is_ret_or_uncond_branch(insn):
                    reg_page.clear()
                    continue

                rd = insn_rd_conservative(insn)
                if rd is not None:
                    reg_page.pop(rd, None)

    candidates: List[FixupCandidate] = []
    seen_pcs: Set[int] = set()

    for xref_pc, rd, target_va, kind, base_va, code in mg_xrefs:
        idx = (xref_pc - base_va) // 4
        n_insns = len(code) // 4

        # Step 1: Locate BL call (_MGGetBoolAnswer_stub) within next 1..6 instructions
        bl_idx: Optional[int] = None
        for step in range(1, 7):
            j = idx + step
            if j >= n_insns:
                break
            w = struct.unpack_from("<I", code, j * 4)[0]
            if is_ret_or_uncond_branch(w):
                break
            if is_call_insn(w):
                bl_idx = j
                break
        if bl_idx is None:
            # 24A446 tail-call wrapper (e.g. _CBU_IsSyncBrightnessTransactionsSupported):
            #   adrp x0, #page
            #   add  x0, x0, #off   ; xref_pc
            #   b    _MGGetBoolAnswer ; xref_pc + 4 (tail call -> unsigned LR, restored SP)
            # Patch the 8 bytes at xref_pc..xref_pc+8 to `mov w0, #0; ret` (00008052c0035fd6).
            if rd == 0 and idx + 1 < n_insns and xref_pc not in seen_pcs:
                b_pc = xref_pc + 4
                w_xref = struct.unpack_from("<I", code, idx * 4)[0]
                w_b = struct.unpack_from("<I", code, (idx + 1) * 4)[0]
                b_dec = decode_b_bl(w_b, b_pc)
                if b_dec is not None and not b_dec[0]:
                    # Verify no unclosed PAC prologue (pacibsp/paciasp) precedes xref_pc.
                    saw_aut = False
                    unclosed_pac = False
                    for back in range(idx - 1, max(-1, idx - 13), -1):
                        wb = struct.unpack_from("<I", code, back * 4)[0]
                        if wb in (0xD65F03C0, 0xD65F0BFF, 0xD65F0FFF) or (wb & 0xFC000000) == 0x14000000:
                            break
                        if wb in (0xD50323FF, 0xD50323BF):  # autibsp / autiasp
                            saw_aut = True
                        elif wb in (0xD503237F, 0xD503233F) and not saw_aut:  # pacibsp / paciasp
                            unclosed_pac = True
                            break
                    if not unclosed_pac:
                        loc0 = dsc.va_to_file(xref_pc)
                        loc1 = dsc.va_to_file(b_pc)
                        if loc0 is not None and loc1 is not None and loc0[0].file_path == loc1[0].file_path and loc1[1] == loc0[1] + 4:
                            mapping, file_off = loc0
                            orig_bytes = struct.pack("<2I", w_xref, w_b)
                            new_bytes = struct.pack("<2I", 0x52800000, 0xD65F03C0)  # mov w0, #0; ret
                            _verify_disk_bytes(mapping, file_off, orig_bytes)
                            cand = FixupCandidate(
                                subcache_name=mapping.file_name,
                                subcache_path=mapping.file_path,
                                file_offset=file_off,
                                pc_va=xref_pc,
                                orig_insn=w_xref,
                                new_insn=0x52800000,
                                rt=0,
                                rn=0,
                                got_page_va=0,
                                true_got_va=0,
                                false_got_va=0,
                                old_off=0,
                                new_off=0,
                                syncdbv_xref_va=xref_pc,
                                syncdbv_target_va=target_va,
                                syncdbv_kind=kind,
                                dist_insns=0,
                                same_4k_page=True,
                                context_lines=_dump_context(text_blobs, xref_pc),
                                strategy="24a446_tailcall_ret0",
                                anchor_label=mg_key,
                                corroborated=True,
                                bl_pc_va=b_pc,
                                branch_target_va=b_dec[2],
                                orig_bytes=orig_bytes,
                                new_bytes=new_bytes,
                            )
                            if not UNIXNU_FIXUP_RE.fullmatch(cand.fixup_string) or len(cand.fixup_string) >= 160:
                                raise RuntimeError(f"Generated tailcall fixup failed UniXNU regex: {cand.fixup_string!r}")
                            seen_pcs.add(xref_pc)
                            candidates.append(cand)
            continue

        bl_pc = base_va + bl_idx * 4

        # Step 2: Locate forward CBZ w0/x0 or TBZ w0,#0 right after the BL (1..3 insns)
        for step in range(1, 4):
            k = bl_idx + step
            if k >= n_insns:
                break
            cbz_pc = base_va + k * 4
            w = struct.unpack_from("<I", code, k * 4)[0]

            disp: Optional[int] = None
            target_pc = 0
            cb = decode_cbz_cbnz(w, cbz_pc)
            if cb is not None:
                _is_64, is_nz, rt, d, tgt = cb
                if not is_nz and rt == 0 and 4 <= d <= 0x2000:
                    disp, target_pc = d, tgt
            else:
                tb = decode_tbz_tbnz(w, cbz_pc)
                if tb is not None:
                    is_nz, bit, rt, d, tgt = tb
                    if not is_nz and bit == 0 and rt == 0 and 4 <= d <= 0x2000:
                        disp, target_pc = d, tgt

            if disp is None:
                if is_call_insn(w) or is_ret_or_uncond_branch(w):
                    break
                continue

            if cbz_pc in seen_pcs:
                break

            new_insn = encode_b(disp, is_link=False)
            redec = decode_b_bl(new_insn, cbz_pc)
            if redec != (False, disp, target_pc):
                raise AssertionError("B instruction re-decode verification failed")

            loc = dsc.va_to_file(cbz_pc)
            if loc is None:
                break
            mapping, file_off = loc
            _verify_disk_insn(mapping, file_off, w)

            corroborated = any(cbz_pc < epc < target_pc for epc in enabling_xref_pcs)

            cand = FixupCandidate(
                subcache_name=mapping.file_name,
                subcache_path=mapping.file_path,
                file_offset=file_off,
                pc_va=cbz_pc,
                orig_insn=w,
                new_insn=new_insn,
                rt=0,
                rn=0,
                got_page_va=0,
                true_got_va=0,
                false_got_va=0,
                old_off=0,
                new_off=0,
                syncdbv_xref_va=xref_pc,
                syncdbv_target_va=target_va,
                syncdbv_kind=kind,
                dist_insns=(cbz_pc - xref_pc) // 4,
                same_4k_page=True,
                context_lines=_dump_context(text_blobs, cbz_pc),
                strategy="24a446_cbz_to_b",
                anchor_label=mg_key,
                corroborated=corroborated,
                bl_pc_va=bl_pc,
                branch_target_va=target_pc,
            )
            if not UNIXNU_FIXUP_RE.fullmatch(cand.fixup_string) or len(cand.fixup_string) >= 160:
                raise RuntimeError(f"Generated fixup failed UniXNU regex validation: {cand.fixup_string!r}")

            seen_pcs.add(cbz_pc)
            candidates.append(cand)
            break

    candidates.sort(
        key=lambda c: (
            0 if c.strategy == "24a446_cbz_to_b" else 1,
            0 if c.corroborated else 1,
            0 if c.syncdbv_kind == "cfstring" else 1,
            c.dist_insns,
            c.pc_va,
        )
    )
    meta = {
        "mg_key_targets": {f"{k:#x}": v for k, v in sorted(mg_targets.items())},
        "mg_key_xref_count": len(mg_xrefs),
        "enabling_syncdbv_targets": {f"{k:#x}": v for k, v in sorted(enabling_targets.items())},
        "enabling_syncdbv_xrefs": [f"{p:#x}" for p in enabling_xref_pcs],
    }
    return candidates, meta


def _extract_24b156_got_swap(
    dsc: DyldSharedCache,
    cb_img: MachOImage,
    text_blobs: Sequence[Tuple[int, bytes]],
    target_str: str = "SyncDBV",
    window_insns: int = 64,
) -> Tuple[List[FixupCandidate], Dict[str, object]]:
    """Locate iPadOS 27 (24B156) SyncDBV _kCFBooleanTrue GOT load and rewrite to _kCFBooleanFalse."""
    cf_va = dsc.images.get(COREFOUNDATION_PATH)
    if cf_va is None:
        return [], {"corefoundation_va": None, "kCFBooleanTrue_va": None, "kCFBooleanFalse_va": None,
                    "syncdbv_targets": {}, "syncdbv_xref_count": 0, "kCFBooleanTrue_load_count": 0}

    cf_img = parse_macho64(dsc, cf_va)
    va_true = resolve_exported_symbol(dsc, cf_img, "_kCFBooleanTrue")
    va_false = resolve_exported_symbol(dsc, cf_img, "_kCFBooleanFalse")
    if va_true is None or va_false is None:
        return [], {
            "corefoundation_va": f"{cf_va:#x}",
            "kCFBooleanTrue_va": f"{va_true:#x}" if va_true else None,
            "kCFBooleanFalse_va": f"{va_false:#x}" if va_false else None,
            "syncdbv_targets": {},
            "syncdbv_xref_count": 0,
            "kCFBooleanTrue_load_count": 0,
        }

    syncdbv_targets = find_string_targets(dsc, cb_img, target_str.encode("utf-8"), include_oslog=False)
    if not syncdbv_targets:
        return [], {
            "corefoundation_va": f"{cf_va:#x}",
            "kCFBooleanTrue_va": f"{va_true:#x}",
            "kCFBooleanFalse_va": f"{va_false:#x}",
            "syncdbv_targets": {},
            "syncdbv_xref_count": 0,
            "kCFBooleanTrue_load_count": 0,
        }

    syncdbv_xrefs: List[Tuple[int, int, str]] = []
    true_loads: List[Tuple[int, int, int, int, int, int, int]] = []

    for base_va, code in text_blobs:
        n_insns = len(code) // 4
        reg_page: Dict[int, int] = {}

        for i in range(n_insns):
            pc = base_va + i * 4
            insn = struct.unpack_from("<I", code, i * 4)[0]

            adrp = decode_adrp(insn, pc)
            if adrp is not None:
                reg_page[adrp[0]] = adrp[1]
                continue

            adr = decode_adr(insn, pc)
            if adr is not None:
                rd, target = adr
                reg_page.pop(rd, None)
                if target in syncdbv_targets:
                    syncdbv_xrefs.append((pc, target, syncdbv_targets[target]))
                continue

            add = decode_add_imm64(insn)
            if add is not None:
                rd, rn, imm = add
                base = reg_page.get(rn)
                reg_page.pop(rd, None)
                if base is not None:
                    target = base + imm
                    if target in syncdbv_targets:
                        syncdbv_xrefs.append((pc, target, syncdbv_targets[target]))
                continue

            ldr = decode_ldr_uimm64(insn)
            if ldr is not None:
                rt, rn, byte_off = ldr
                base = reg_page.get(rn)
                reg_page.pop(rt, None)
                if base is not None:
                    slot_va = base + byte_off
                    if slot_va in syncdbv_targets:
                        syncdbv_xrefs.append((pc, slot_va, syncdbv_targets[slot_va]))
                    else:
                        ptr = dsc.read_pointer(slot_va)
                        if ptr is not None:
                            if pointer_matches_va(ptr[0], ptr[1], va_true, dsc.base_address):
                                true_loads.append((pc, insn, rt, rn, base, byte_off, slot_va))
                            elif ptr[1] in syncdbv_targets:
                                syncdbv_xrefs.append((pc, ptr[1], syncdbv_targets[ptr[1]]))
                            elif ptr[0] in syncdbv_targets:
                                syncdbv_xrefs.append((pc, ptr[0], syncdbv_targets[ptr[0]]))
                continue

            mov = decode_mov_reg64(insn)
            if mov is not None:
                rd, rm = mov
                if rm in reg_page:
                    reg_page[rd] = reg_page[rm]
                else:
                    reg_page.pop(rd, None)
                continue

            if is_call_insn(insn):
                for r in range(19):
                    reg_page.pop(r, None)
                continue

            if is_ret_or_uncond_branch(insn):
                reg_page.clear()
                continue

            rd = insn_rd_conservative(insn)
            if rd is not None:
                reg_page.pop(rd, None)

    candidates: List[FixupCandidate] = []
    seen_pcs: Set[int] = set()
    max_dist_bytes = window_insns * 4

    for load_pc, orig_insn, rt, rn, base_page, old_off, true_got_va in true_loads:
        best_xref: Optional[Tuple[int, int, str, int]] = None
        for xref_pc, target_va, kind in syncdbv_xrefs:
            dist = abs(load_pc - xref_pc)
            if dist <= max_dist_bytes:
                if best_xref is None or dist < best_xref[3]:
                    best_xref = (xref_pc, target_va, kind, dist)
        if best_xref is None or load_pc in seen_pcs:
            continue

        false_slot = find_got_slot_in_page(dsc, base_page, va_false)
        if false_slot is None:
            continue
        false_got_va, same_4k = false_slot
        new_off = false_got_va - base_page
        if new_off == old_off:
            continue

        new_insn = encode_ldr_uimm64(rt, rn, new_off)
        redec = decode_ldr_uimm64(new_insn)
        if redec != (rt, rn, new_off):
            raise AssertionError("LDR re-decode verification failed")

        loc = dsc.va_to_file(load_pc)
        if loc is None:
            continue
        mapping, file_off = loc
        _verify_disk_insn(mapping, file_off, orig_insn)

        cand = FixupCandidate(
            subcache_name=mapping.file_name,
            subcache_path=mapping.file_path,
            file_offset=file_off,
            pc_va=load_pc,
            orig_insn=orig_insn,
            new_insn=new_insn,
            rt=rt,
            rn=rn,
            got_page_va=base_page,
            true_got_va=true_got_va,
            false_got_va=false_got_va,
            old_off=old_off,
            new_off=new_off,
            syncdbv_xref_va=best_xref[0],
            syncdbv_target_va=best_xref[1],
            syncdbv_kind=best_xref[2],
            dist_insns=best_xref[3] // 4,
            same_4k_page=same_4k,
            context_lines=_dump_context(text_blobs, load_pc),
            strategy="24b156_cfbool_got",
            anchor_label=target_str,
            corroborated=True,
        )
        if not UNIXNU_FIXUP_RE.fullmatch(cand.fixup_string) or len(cand.fixup_string) >= 160:
            raise RuntimeError(f"Generated fixup failed UniXNU regex validation: {cand.fixup_string!r}")

        seen_pcs.add(load_pc)
        candidates.append(cand)

    candidates.sort(
        key=lambda c: (
            0 if c.syncdbv_kind == "cfstring" else 1,
            0 if c.same_4k_page else 1,
            c.dist_insns,
            c.pc_va,
        )
    )
    meta = {
        "corefoundation_va": f"{cf_va:#x}",
        "kCFBooleanTrue_va": f"{va_true:#x}",
        "kCFBooleanFalse_va": f"{va_false:#x}",
        "syncdbv_targets": {f"{k:#x}": v for k, v in sorted(syncdbv_targets.items())},
        "syncdbv_xref_count": len(syncdbv_xrefs),
        "kCFBooleanTrue_load_count": len(true_loads),
    }
    return candidates, meta


def extract_corebrightness_fixups(
    dsc: DyldSharedCache,
    target_str: str = "SyncDBV",
    window_insns: int = 64,
    verbose: bool = False,
    mode: str = "auto",
) -> Tuple[List[FixupCandidate], Dict[str, object]]:
    cb_va = dsc.images.get(COREBRIGHTNESS_PATH)
    if cb_va is None:
        raise RuntimeError(f"{COREBRIGHTNESS_PATH} not found in dyld_shared_cache image list")

    cb_img = parse_macho64(dsc, cb_va)
    text_secs = [s for s in cb_img.sections if s.segname == "__TEXT" and s.sectname == "__text" and s.size > 0]
    if not text_secs:
        raise RuntimeError("No __TEXT,__text section found in CoreBrightness")

    text_blobs: List[Tuple[int, bytes]] = []
    for sec in text_secs:
        code = dsc.read_va(sec.addr, sec.size)
        if code:
            text_blobs.append((sec.addr, code))

    candidates: List[FixupCandidate] = []
    meta: Dict[str, object] = {
        "corebrightness_va": f"{cb_va:#x}",
        "subcache_entries": len(dsc.subcaches),
        "mapping_count": len(dsc.mappings),
        "mode": mode,
        "verbose": verbose,
    }

    if mode in ("auto", "24a446"):
        c_24a, m_24a = _extract_24a446_mg_gate(dsc, cb_img, text_blobs)
        candidates.extend(c_24a)
        meta.update(m_24a)

    if mode in ("auto", "24b156"):
        c_24b, m_24b = _extract_24b156_got_swap(
            dsc, cb_img, text_blobs, target_str=target_str, window_insns=window_insns
        )
        candidates.extend(c_24b)
        meta.update(m_24b)

    # Prefer corroborated matches first, then cfstring anchors, then shortest distance
    candidates.sort(
        key=lambda c: (
            0 if c.corroborated else 1,
            0 if c.strategy == "24a446_cbz_to_b" else (1 if c.strategy == "24a446_tailcall_ret0" else 2),
            0 if c.syncdbv_kind == "cfstring" else 1,
            0 if c.same_4k_page else 1,
            c.dist_insns,
            c.pc_va,
        )
    )
    return candidates, meta


# ---------------------------------------------------------------------------
# Built-In Self-Test (--self-test)
# ---------------------------------------------------------------------------

def _encode_uleb128(val: int) -> bytes:
    out = bytearray()
    while True:
        b = val & 0x7F
        val >>= 7
        if val:
            out.append(b | 0x80)
        else:
            out.append(b)
            break
    return bytes(out)


def _build_simple_export_trie(exports: Sequence[Tuple[str, int]]) -> bytes:
    """Build a valid Mach-O LC_DYLD_EXPORTS_TRIE for unit testing."""
    children_blobs: List[Tuple[bytes, bytes]] = []
    for name, off in exports:
        term = _encode_uleb128(0) + _encode_uleb128(off)
        node = _encode_uleb128(len(term)) + term + b"\x00"
        children_blobs.append((name.encode("utf-8") + b"\x00", node))

    root_sz = 2 + sum(len(edge) + 2 for edge, _ in children_blobs)
    for _ in range(4):
        offsets: List[int] = []
        cur = root_sz
        for _, node in children_blobs:
            offsets.append(cur)
            cur += len(node)
        root = bytearray()
        root.append(0)
        root.append(len(children_blobs))
        for (edge, _), off in zip(children_blobs, offsets):
            root.extend(edge)
            root.extend(_encode_uleb128(off))
        if len(root) == root_sz:
            return bytes(root) + b"".join(node for _, node in children_blobs)
        root_sz = len(root)
    raise AssertionError("failed to converge export trie layout")


def _build_macho64_bytes(
    image_va: int,
    segments: Sequence[Tuple[str, int, int, int, int, Sequence[Tuple[str, int, int, int]]]],
    exports_off: int = 0,
    exports_size: int = 0,
) -> bytes:
    cmds = bytearray()
    ncmds = 0
    for segname, vmaddr, vmsize, fileoff, filesize, sects in segments:
        cmdsize = 72 + 80 * len(sects)
        seg_b = segname.encode("ascii").ljust(16, b"\0")
        cmds.extend(
            struct.pack(
                "<2I16s4Q4I",
                LC_SEGMENT_64,
                cmdsize,
                seg_b,
                vmaddr,
                vmsize,
                fileoff,
                filesize,
                5,
                5,
                len(sects),
                0,
            )
        )
        for sectname, s_addr, s_size, s_off in sects:
            sect_b = sectname.encode("ascii").ljust(16, b"\0")
            cmds.extend(
                struct.pack(
                    "<16s16s2Q8I",
                    sect_b,
                    seg_b,
                    s_addr,
                    s_size,
                    s_off,
                    0,
                    0,
                    0,
                    0,
                    0,
                    0,
                    0,
                )
            )
        ncmds += 1
    if exports_size > 0:
        cmds.extend(struct.pack("<4I", LC_DYLD_EXPORTS_TRIE, 16, exports_off, exports_size))
        ncmds += 1
    hdr = struct.pack("<8I", MH_MAGIC_64, 0x0100000C, 2, 6, ncmds, len(cmds), 0, 0)
    return hdr + bytes(cmds)


def _write_subcache(
    path: str,
    mappings: Sequence[Tuple[int, int, int, int, bytes, Optional[Tuple[int, int]]]],
    images: Sequence[Tuple[str, int]] = (),
    uuid_bytes: Optional[bytes] = None,
    subcache_entries: Sequence[Tuple[bytes, int, Optional[str]]] = (),
) -> None:
    """Write a synthetic dyld_shared_cache / subcache file with slide info & optional subCacheArray."""
    buf = bytearray(0x4000)
    buf[0:16] = b"dyld_v1  arm64e\0"
    if uuid_bytes is not None:
        assert len(uuid_bytes) == 16
        buf[0x58:0x68] = uuid_bytes

    mo = 0x200
    ms_off = 0x300
    io_off = 0x600
    str_off = 0x900
    sc_off = 0xB00
    si_cursor = 0xD00

    struct.pack_into("<4I", buf, 0x10, mo, len(mappings), io_off if images else 0, len(images))
    struct.pack_into("<2I", buf, 0x138, ms_off, len(mappings))
    if subcache_entries:
        struct.pack_into("<2I", buf, 0x188, sc_off, len(subcache_entries))
    if images:
        struct.pack_into("<2I", buf, 0x1C0, io_off, len(images))

    # Write subCacheArray (v2 56-byte if suffix given, else v1 24-byte)
    if subcache_entries:
        is_v2 = subcache_entries[0][2] is not None
        esz = 56 if is_v2 else 24
        for idx, (sc_uuid, vm_off, suffix) in enumerate(subcache_entries):
            pos = sc_off + idx * esz
            buf[pos : pos + 16] = sc_uuid
            struct.pack_into("<Q", buf, pos + 16, vm_off)
            if is_v2:
                assert suffix is not None
                suf_b = suffix.encode("ascii") + b"\0"
                buf[pos + 24 : pos + 24 + len(suf_b)] = suf_b

    for idx, (va, sz, foff, prot, data, slide_spec) in enumerate(mappings):
        sioff, sisz = 0, 0
        if slide_spec is not None:
            ver, value_add = slide_spec
            sioff = si_cursor
            sisz = 32
            struct.pack_into("<4IQ", buf, sioff, ver, 0x4000, 0, 0, value_add)
            si_cursor += 32
        struct.pack_into("<3Q2I", buf, mo + idx * 32, va, sz, foff, prot, prot)
        struct.pack_into("<6Q2I", buf, ms_off + idx * 56, va, sz, foff, sioff, sisz, 0, prot, prot)
        if data:
            end = foff + len(data)
            if end > len(buf):
                buf.extend(b"\0" * (end - len(buf)))
            buf[foff:end] = data

    str_cur = str_off
    for idx, (img_path, img_va) in enumerate(images):
        raw_p = img_path.encode("utf-8") + b"\0"
        buf[str_cur : str_cur + len(raw_p)] = raw_p
        struct.pack_into("<3Q2I", buf, io_off + idx * 32, img_va, 0, 0, str_cur, 0)
        str_cur += len(raw_p)

    with open(path, "wb") as f:
        f.write(buf)


def _self_test_24a446() -> None:
    """Self-test 24A446 pattern (DeviceSupportsFrameSynchronousBrightness -> bl -> cbz w0 -> b)
    using exact 24A446 instruction encodings (40070034 -> 3a000014) and v2 multi-subcache array."""
    with tempfile.TemporaryDirectory(prefix="wuji_cb_24a446_test_") as tmpdir:
        dsc_base = 0x180000000
        # Use exact 24A446 CoreBrightness base & instruction offsets from cb-24A446-clues.txt
        cb_va = 0x22A737000
        # Place a compact synthetic __text covering 0x22a81c000..0x22a81d000, __cstring & __oslogstring
        cb_text_va = 0x22A81C000
        cb_cstr_va = 0x22A8C6000
        cb_oslog_va = 0x22A8DC000
        cb_auth_va = 0x273FB9000  # __AUTH_CONST,__cfstring in separate subcache .40

        mg_cstr_va = cb_cstr_va + 0xD30  # 0x22a8c6d30
        enabling_va = cb_oslog_va + 0xBD4  # 0x22a8dcbd4
        mg_cfstr_va = cb_auth_va + 0x0C0  # 0x273fb90c0

        cb_text = bytearray(0x1000)
        # 0x22a81c3cc: adrp x0, 0x273fb9000
        # 0x22a81c3d0: add  x0, x0, #0xc0
        # 0x22a81c3d4: bl   _MGGetBoolAnswer_stub (0x9562c287)
        # 0x22a81c3d8: cbz  w0, +0xe8 (0x34000740 -> bytes 40070034)
        # ...
        # 0x22a81c41c: adrp x3, 0x22a8dc000
        # 0x22a81c420: add  x3, x3, #0xbd4 ("Enabling SyncDBV")
        # ...
        # 0x22a81c4c0: mov  w8, #0xbf800000 (target of cbz)
        insns = {
            0x3CC: encode_adrp(0, cb_text_va + 0x3CC, cb_auth_va),
            0x3D0: encode_add_imm64(0, 0, mg_cfstr_va - cb_auth_va),
            0x3D4: encode_b(0x1000, is_link=True),
            0x3D8: encode_cbz(0, 0xE8, is_64=False, is_nz=False),
            0x41C: encode_adrp(3, cb_text_va + 0x41C, cb_oslog_va),
            0x420: encode_add_imm64(3, 3, enabling_va - cb_oslog_va),
            0x4C0: 0xD65F03C0,  # ret
            # Synthetic _CBU_IsSyncBrightnessTransactionsSupported (frameless BTI + tail call)
            0x500: 0xD503245F,  # bti c
            0x504: encode_adrp(0, cb_text_va + 0x504, cb_auth_va),
            0x508: encode_add_imm64(0, 0, mg_cfstr_va - cb_auth_va),
            0x50C: encode_b(0x1000, is_link=False),  # b _MGGetBoolAnswer
        }
        assert insns[0x3D8] == 0x34000740, f"Unexpected cbz encoding {insns[0x3D8]:#x}"
        for off, w in insns.items():
            struct.pack_into("<I", cb_text, off, w)

        cb_cstr = bytearray(0x1000)
        mg_bytes = MG_SYNCDBV_KEY.encode("utf-8") + b"\0"
        cb_cstr[0xD30 : 0xD30 + len(mg_bytes)] = mg_bytes

        cb_oslog = bytearray(0x1000)
        en_bytes = ENABLING_SYNCDBV_LOG.encode("utf-8") + b"\0"
        cb_oslog[0xBD4 : 0xBD4 + len(en_bytes)] = en_bytes

        cb_hdr = _build_macho64_bytes(
            cb_va,
            [
                (
                    "__TEXT",
                    cb_va,
                    0x1B0000,
                    0,
                    0x1B0000,
                    [
                        ("__text", cb_text_va, 0x1000, 0),
                        ("__cstring", cb_cstr_va, 0x1000, 0),
                        ("__oslogstring", cb_oslog_va, 0x1000, 0),
                    ],
                ),
                (
                    "__AUTH_CONST",
                    cb_auth_va,
                    0x1000,
                    0,
                    0x1000,
                    [
                        ("__cfstring", cb_auth_va, 0x200, 0),
                    ],
                ),
            ],
        )

        cb_auth = bytearray(0x1000)
        cstr_v5 = (1 << 63) | (0x5555 << 45) | (mg_cstr_va - dsc_base)
        struct.pack_into("<4Q", cb_auth, 0xC0, 0, 0x7C8, cstr_v5, len(MG_SYNCDBV_KEY))

        uuid_main = bytes(range(0x10, 0x20))
        uuid_38 = bytes(range(0x30, 0x40))
        uuid_40 = bytes(range(0x40, 0x50))

        # Subcache .38 holds CoreBrightness __TEXT mappings at non-trivial file offsets
        _write_subcache(
            os.path.join(tmpdir, "dyld_shared_cache_arm64e"),
            [(dsc_base, 0x1000, 0x0, 5, b"", None)],
            images=[(COREBRIGHTNESS_PATH, cb_va)],
            uuid_bytes=uuid_main,
            subcache_entries=[
                (uuid_38, cb_va - dsc_base, ".38"),
                (uuid_40, cb_auth_va - dsc_base, ".40"),
            ],
        )
        _write_subcache(
            os.path.join(tmpdir, "dyld_shared_cache_arm64e.38"),
            [
                (cb_va, 0x1000, 0x2000, 5, cb_hdr.ljust(0x1000, b"\0"), None),
                (cb_text_va, 0x1000, 0x4000, 5, bytes(cb_text), None),
                (cb_cstr_va, 0x1000, 0x5000, 5, bytes(cb_cstr), None),
                (cb_oslog_va, 0x1000, 0x6000, 5, bytes(cb_oslog), None),
            ],
            uuid_bytes=uuid_38,
        )
        _write_subcache(
            os.path.join(tmpdir, "dyld_shared_cache_arm64e.40"),
            [(cb_auth_va, 0x1000, 0x2000, 3, bytes(cb_auth), (5, dsc_base))],
            uuid_bytes=uuid_40,
        )

        dsc = DyldSharedCache(tmpdir, "dyld_shared_cache_arm64e")
        try:
            assert len(dsc.subcaches) == 2, f"Expected 2 parsed v2 subcaches, got {len(dsc.subcaches)}"
            assert all(sc.uuid_verified for sc in dsc.subcaches), "Subcache UUID verification failed"
            cands, meta = extract_corebrightness_fixups(dsc, verbose=True)
        finally:
            dsc.close()

        assert len(cands) == 2, f"Expected 2 24A446 candidates (cbz + tailcall), got {len(cands)}"
        c = cands[0]
        assert c.strategy == "24a446_cbz_to_b"
        assert c.corroborated is True
        assert c.subcache_name == "dyld_shared_cache_arm64e.38"
        assert c.pc_va == 0x22A81C3D8
        assert c.branch_target_va == 0x22A81C4C0
        assert c.file_offset == 0x43D8, f"Unexpected file_offset {c.file_offset:#x}"
        assert c.orig_hex == "40070034", f"Unexpected orig_hex {c.orig_hex}"
        assert c.new_hex == "3a000014", f"Unexpected new_hex {c.new_hex}"
        assert c.fixup_string == "dyld_shared_cache_arm64e.38,43d8,40070034,3a000014"
        assert UNIXNU_FIXUP_RE.fullmatch(c.fixup_string)
        c2 = cands[1]
        assert c2.strategy == "24a446_tailcall_ret0"
        assert c2.corroborated is True
        assert c2.subcache_name == "dyld_shared_cache_arm64e.38"
        assert c2.pc_va == cb_text_va + 0x508
        assert c2.file_offset == 0x4508, f"Unexpected tailcall file_offset {c2.file_offset:#x}"
        assert c2.new_hex == "00008052c0035fd6", f"Unexpected tailcall new_hex {c2.new_hex}"
        assert UNIXNU_FIXUP_RE.fullmatch(c2.fixup_string)
        assert meta["subcache_entries"] == 2


def _self_test_24b156() -> None:
    """Self-test 24B156 pattern (SyncDBV + _kCFBooleanTrue GOT load -> _kCFBooleanFalse)
    with v1 24-byte subcache entries."""
    with tempfile.TemporaryDirectory(prefix="wuji_cb_24b156_test_") as tmpdir:
        dsc_base = 0x180000000
        cf_va = 0x180010000
        cb_va = 0x190000000
        cb_text_va = cb_va + 0x1000
        cb_cstr_va = cb_va + 0x2000
        cb_data_va = 0x1D0000000
        cb_cfstr_va = cb_data_va + 0x000
        cb_got_va = cb_data_va + 0x200
        le_va = 0x1E0000000

        cf_bool_false_va = cf_va + 0x2000
        cf_bool_true_va = cf_va + 0x2010

        trie = _build_simple_export_trie(
            [
                ("_kCFBooleanFalse", cf_bool_false_va - cf_va),
                ("_kCFBooleanTrue", cf_bool_true_va - cf_va),
            ]
        )
        cf_hdr = _build_macho64_bytes(
            cf_va,
            [
                ("__TEXT", cf_va, 0x3000, 0, 0x3000, []),
                ("__LINKEDIT", le_va, 0x2000, 0x10000, 0x2000, []),
            ],
            exports_off=0x10100,
            exports_size=len(trie),
        )

        pc0 = cb_text_va + 0x100
        false_got_va = cb_got_va + 0x28
        true_got_va = cb_got_va + 0x40
        insns = [
            encode_adrp(0, pc0 + 0, cb_data_va),
            encode_add_imm64(0, 0, cb_cfstr_va - cb_data_va),
            encode_adrp(8, pc0 + 8, cb_data_va),
            encode_ldr_uimm64(8, 8, true_got_va - cb_data_va),
            0xD65F03C0,
        ]
        cb_text = bytearray(0x1000)
        for idx, w in enumerate(insns):
            struct.pack_into("<I", cb_text, 0x100 + idx * 4, w)

        cb_cstr = bytearray(0x1000)
        cstr_off = 0x40
        cb_cstr[cstr_off : cstr_off + 8] = b"SyncDBV\0"
        syncdbv_cstr_va = cb_cstr_va + cstr_off

        cb_hdr = _build_macho64_bytes(
            cb_va,
            [
                (
                    "__TEXT",
                    cb_va,
                    0x3000,
                    0x1000,
                    0x3000,
                    [
                        ("__text", cb_text_va, 0x1000, 0x2000),
                        ("__cstring", cb_cstr_va, 0x1000, 0x3000),
                    ],
                ),
                (
                    "__DATA_CONST",
                    cb_data_va,
                    0x1000,
                    0x1000,
                    0x1000,
                    [
                        ("__cfstring", cb_cfstr_va, 0x200, 0x1000),
                        ("__got", cb_got_va, 0x200, 0x1200),
                    ],
                ),
            ],
        )

        cb_data = bytearray(0x1000)
        cstr_v5 = (1 << 63) | (0xABCD << 45) | (syncdbv_cstr_va - dsc_base)
        struct.pack_into("<4Q", cb_data, 0, 0, 0x7C8, cstr_v5, 7)
        false_v5 = (1 << 63) | (0x1111 << 45) | (cf_bool_false_va - dsc_base)
        true_v5 = (1 << 63) | (0x2222 << 45) | (cf_bool_true_va - dsc_base)
        struct.pack_into("<Q", cb_data, false_got_va - cb_data_va, false_v5)
        struct.pack_into("<Q", cb_data, true_got_va - cb_data_va, true_v5)

        uuid_01 = bytes([0xA1] * 16)
        _write_subcache(
            os.path.join(tmpdir, "dyld_shared_cache_arm64e"),
            [(dsc_base, 0x1000, 0x0, 5, b"", None)],
            images=[
                (COREFOUNDATION_PATH, cf_va),
                (COREBRIGHTNESS_PATH, cb_va),
            ],
            subcache_entries=[(uuid_01, cf_va - dsc_base, None)],  # v1 24-byte entry
        )
        _write_subcache(
            os.path.join(tmpdir, "dyld_shared_cache_arm64e.01"),
            [(cf_va, 0x3000, 0x1000, 5, cf_hdr.ljust(0x3000, b"\0"), None)],
            uuid_bytes=uuid_01,
        )
        cb_text_seg = cb_hdr.ljust(0x1000, b"\0") + bytes(cb_text) + bytes(cb_cstr)
        _write_subcache(
            os.path.join(tmpdir, "dyld_shared_cache_arm64e.38"),
            [(cb_va, 0x3000, 0x1000, 5, cb_text_seg, None)],
        )
        _write_subcache(
            os.path.join(tmpdir, "dyld_shared_cache_arm64e.39"),
            [(cb_data_va, 0x1000, 0x1000, 3, bytes(cb_data), (5, dsc_base))],
        )
        le_blob = bytearray(0x2000)
        le_blob[0x100 : 0x100 + len(trie)] = trie
        _write_subcache(
            os.path.join(tmpdir, "dyld_shared_cache_arm64e.52.dyldlinkedit"),
            [(le_va, 0x2000, 0x1000, 1, bytes(le_blob), None)],
        )

        dsc = DyldSharedCache(tmpdir, "dyld_shared_cache_arm64e")
        try:
            assert len(dsc.subcaches) == 1 and dsc.subcaches[0].uuid_verified
            cands, _meta = extract_corebrightness_fixups(dsc, verbose=True)
        finally:
            dsc.close()

        assert len(cands) == 1, f"Expected 1 24B156 candidate, got {len(cands)}"
        c = cands[0]
        assert c.strategy == "24b156_cfbool_got"
        assert c.subcache_name == "dyld_shared_cache_arm64e.38"
        assert c.file_offset == 0x210C, f"Unexpected file_offset {c.file_offset:#x}"
        assert c.orig_hex == "082141f9", f"Unexpected orig_hex {c.orig_hex}"
        assert c.new_hex == "081541f9", f"Unexpected new_hex {c.new_hex}"
        assert c.fixup_string == "dyld_shared_cache_arm64e.38,210c,082141f9,081541f9"
        assert c.syncdbv_kind == "cfstring"
        assert c.same_4k_page is True
        assert UNIXNU_FIXUP_RE.fullmatch(c.fixup_string)


def run_self_test() -> None:
    # Sanity-check exact 24A446 CBZ -> B encoding
    orig_u32 = struct.unpack("<I", bytes.fromhex("40070034"))[0]
    cb = decode_cbz_cbnz(orig_u32, 0x22A81C3D8)
    assert cb == (False, False, 0, 0xE8, 0x22A81C4C0), f"Unexpected cbz decode: {cb}"
    new_u32 = encode_b(0xE8)
    assert struct.pack("<I", new_u32).hex() == "3a000014"

    _self_test_24a446()
    _self_test_24b156()
    print("extract_corebrightness_fixup.py --self-test: ALL PASS (24A446 CBZ->B + 24B156 GOT + multi-subcache v1/v2)")


def main(argv: Optional[Sequence[str]] = None) -> int:
    ap = argparse.ArgumentParser(
        description="Locate CoreBrightness SyncDBV enable gate (24A446 CBZ->B or 24B156 kCFBooleanTrue GOT) "
                    "in dyld_shared_cache and emit a verified UniXNU native-text-fixup entry."
    )
    ap.add_argument(
        "dsc_dir",
        nargs="?",
        help="Path to dyld_shared_cache directory, main cache file, or mounted iPadOS root",
    )
    ap.add_argument(
        "--arch",
        default="auto",
        choices=("auto", "arm64e", "arm64"),
        help="Cache architecture suffix (default: auto, preferring arm64e)",
    )
    ap.add_argument(
        "--mode",
        default="auto",
        choices=("auto", "24a446", "24b156"),
        help="Detection strategy (default: auto, supporting both 24A446 and 24B156)",
    )
    ap.add_argument(
        "--symbol",
        default="SyncDBV",
        help="CoreBrightness property string for 24B156 GOT mode (default: SyncDBV)",
    )
    ap.add_argument(
        "--window",
        type=int,
        default=64,
        help="Max instruction distance from SyncDBV xref to kCFBooleanTrue GOT load (default: 64)",
    )
    ap.add_argument("-v", "--verbose", action="store_true", help="Print detailed diagnostics")
    ap.add_argument("--json", action="store_true", help="Emit JSON output")
    ap.add_argument("--self-test", action="store_true", help="Run built-in unit self-test and exit")
    args = ap.parse_args(argv)

    if args.self_test:
        run_self_test()
        return 0

    if not args.dsc_dir:
        ap.error("dsc_dir is required unless --self-test is given")

    dsc_dir, prefix = resolve_dsc_dir(args.dsc_dir, args.arch)
    dsc = DyldSharedCache(dsc_dir, prefix)
    try:
        cands, meta = extract_corebrightness_fixups(
            dsc,
            target_str=args.symbol,
            window_insns=args.window,
            verbose=args.verbose,
            mode=args.mode,
        )
    finally:
        dsc.close()

    if args.json:
        out = {
            "meta": meta,
            "candidates": [
                {
                    "strategy": c.strategy,
                    "fixup": c.fixup_string,
                    "subcache": c.subcache_name,
                    "file_offset": f"{c.file_offset:#x}",
                    "pc_va": f"{c.pc_va:#x}",
                    "orig_hex": c.orig_hex,
                    "new_hex": c.new_hex,
                    "orig_insn": format_insn_brief(c.orig_insn, c.pc_va),
                    "new_insn": format_insn_brief(c.new_insn, c.pc_va),
                    "anchor_label": c.anchor_label,
                    "corroborated": c.corroborated,
                    "bl_pc_va": f"{c.bl_pc_va:#x}" if c.bl_pc_va else None,
                    "branch_target_va": f"{c.branch_target_va:#x}" if c.branch_target_va else None,
                    "true_got_va": f"{c.true_got_va:#x}" if c.true_got_va else None,
                    "false_got_va": f"{c.false_got_va:#x}" if c.false_got_va else None,
                    "syncdbv_xref_va": f"{c.syncdbv_xref_va:#x}",
                    "syncdbv_kind": c.syncdbv_kind,
                    "dist_insns": c.dist_insns,
                    "same_4k_page": c.same_4k_page,
                }
                for c in cands
            ],
        }
        print(json.dumps(out, indent=2))
        return 0 if cands else 2

    print(f"DSC dir        : {dsc_dir} ({prefix}, mappings={meta['mapping_count']}, subcaches={meta['subcache_entries']})")
    print(f"CoreBrightness : {meta['corebrightness_va']}")
    if meta.get("corefoundation_va"):
        print(f"CoreFoundation : {meta['corefoundation_va']}")
    if meta.get("mg_key_xref_count") is not None:
        print(
            f"24A446 scan    : {meta.get('mg_key_xref_count', 0)} {MG_SYNCDBV_KEY!r} xrefs, "
            f"{len(meta.get('enabling_syncdbv_xrefs', []))} {ENABLING_SYNCDBV_LOG!r} xrefs"
        )
    if meta.get("syncdbv_xref_count") is not None:
        print(
            f"24B156 scan    : {meta.get('syncdbv_xref_count', 0)} {args.symbol!r} xrefs, "
            f"{meta.get('kCFBooleanTrue_load_count', 0)} kCFBooleanTrue GOT loads"
        )

    if not cands:
        print(
            f"\nERROR: No CoreBrightness SyncDBV disable candidate found (mode={args.mode}). "
            f"Try --window 128 -v.",
            file=sys.stderr,
        )
        return 2

    for idx, c in enumerate(cands):
        tag = "PRIMARY" if idx == 0 else f"ALT-{idx}"
        print(f"\n=== [{tag}] Verified native-text-fixup ({c.strategy}) ===")
        print(f"  PC VA        : {c.pc_va:#x} ({c.subcache_name} + {c.file_offset:#x})")
        if c.strategy == "24a446_tailcall_ret0":
            print(f"  Original     : {c.orig_hex}  ({format_insn_brief(c.orig_insn, c.pc_va)}; b {c.branch_target_va:#x})")
            print(f"  Replacement  : {c.new_hex}  (mov w0, #0; ret)")
            print(
                f"  Anchor       : {c.anchor_label!r} ({c.syncdbv_kind}) @ {c.syncdbv_xref_va:#x} -> "
                f"tail-call B @ {c.bl_pc_va:#x} -> target {c.branch_target_va:#x}"
            )
        elif c.strategy == "24a446_cbz_to_b":
            print(f"  Original     : {c.orig_hex}  ({format_insn_brief(c.orig_insn, c.pc_va)})")
            print(f"  Replacement  : {c.new_hex}  ({format_insn_brief(c.new_insn, c.pc_va)})")
            print(
                f"  Anchor       : {c.anchor_label!r} ({c.syncdbv_kind}) @ {c.syncdbv_xref_va:#x} -> "
                f"BL @ {c.bl_pc_va:#x} -> target {c.branch_target_va:#x} "
                f"(enabling_syncdbv_corroborated={c.corroborated})"
            )
        else:
            print(f"  Original     : {c.orig_hex}  ({format_insn_brief(c.orig_insn, c.pc_va)})")
            print(f"  Replacement  : {c.new_hex}  ({format_insn_brief(c.new_insn, c.pc_va)})")
            print(
                f"  Anchor       : {c.anchor_label!r} ({c.syncdbv_kind}) xref @ {c.syncdbv_xref_va:#x} "
                f"(dist={c.dist_insns} insns, same_4k_page={c.same_4k_page}, "
                f"GOT {c.true_got_va:#x} -> {c.false_got_va:#x})"
            )
        print("  Context      :")
        for line in c.context_lines:
            print(f"   {line}")

    selected = [c for c in cands if c.strategy.startswith("24a446_") and c.corroborated] or [cands[0]]
    print("\n=== Ready-to-Use UniXNU Configuration ===")
    print("boot-arg (pack_variant.py A/B test):")
    for si, sc in enumerate(selected):
        print(f"  text-fixup{si}={sc.fixup_string}")
    print("\nboard.toml [payload]:")
    toml_entries = "".join(f'    "{sc.fixup_string}",\n' for sc in selected)
    print(f"  text_fixups = [\n{toml_entries}  ]")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
