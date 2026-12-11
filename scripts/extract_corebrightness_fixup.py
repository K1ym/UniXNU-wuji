#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""
Extract the exact XNU native-text-fixup entry for disabling CoreBrightness SyncDBV
on iPadOS 27.0.1 (24A446 arm64e) or any compatible arm64/arm64e dyld_shared_cache.

Mechanism (proven on iPadOS 27 24B156 / Elden):
  CoreBrightness initializes SyncDBV using a GOT load of _kCFBooleanTrue next to the
  "SyncDBV" CFString/cstring reference:
      adrp xM, #got_page
      ldr  xD, [xM, #kCFBooleanTrue_got_off]
  Patching that single 4-byte LDR instruction to load the adjacent _kCFBooleanFalse
  GOT slot in the same page forces SyncDBV=false inside CoreBrightness itself, causing
  Display to use its native 60 Hz GCD fade timer (display->fade.timer != 0) instead of
  the stalled CBFrameLink path.

Usage:
  python3 scripts/extract_corebrightness_fixup.py /path/to/dyld_dir_or_mounted_os_root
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


def reg_name(r: int, sp_ok: bool = False) -> str:
    if r == 31:
        return "sp" if sp_ok else "xzr"
    return f"x{r}"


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
    if is_call_insn(insn):
        return f"call ({insn:#010x})"
    if is_ret_or_uncond_branch(insn):
        return f"branch/ret ({insn:#010x})"
    return f".word {insn:#010x}"


# ---------------------------------------------------------------------------
# Dyld Shared Cache Reader & Slide Info Pointer Decoder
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
    # Unslid / raw pointer (strip potential TBI/PAC upper byte if canonical)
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
        # version(4), page_size(4), page_starts_count(4), pad(4), value_add(8)
        value_add = struct.unpack_from("<Q", head, 16)[0]
        return SlideInfo(version=5, value_add=value_add)
    if ver == 3 and len(head) >= 24:
        # version(4), page_size(4), page_starts_count(4), pad(4), auth_value_add(8)
        auth_value_add = struct.unpack_from("<Q", head, 16)[0]
        return SlideInfo(version=3, value_add=auth_value_add)
    if ver == 2 and len(head) >= 40:
        # version(4), page_size(4), 4*uint32 offsets/counts(16), delta_mask(8), value_add(8)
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


class DyldSharedCache:
    def __init__(self, dsc_dir: str, prefix: str) -> None:
        self.dsc_dir = dsc_dir
        self.prefix = prefix
        self.mappings: List[DscMapping] = []
        self.images: Dict[str, int] = {}
        self.base_address: int = 0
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

    def _load_all(self) -> None:
        files: List[str] = []
        main_path = os.path.join(self.dsc_dir, self.prefix)
        if os.path.isfile(main_path):
            files.append(main_path)
        for p in sorted(glob.glob(os.path.join(self.dsc_dir, self.prefix + ".*"))):
            if p.endswith((".map", ".symbols", ".json", ".txt")):
                continue
            if os.path.isfile(p):
                files.append(p)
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
                # dyldBaseAddress / first mapping address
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
                    va, sz, foff, sioff, sisz, _flags, maxp, initp = struct.unpack_from("<6Q2I", raw, i * 56)
                    if sz == 0:
                        continue
                    slide = parse_slide_info(f, sioff, sisz)
                    self.mappings.append(DscMapping(va, va + sz, p, fname, foff, initp, maxp, slide))
            else:
                f.seek(mo)
                raw = f.read(mc * 32)
                for i in range(mc):
                    va, sz, foff, maxp, initp = struct.unpack_from("<3Q2I", raw, i * 32)
                    if sz == 0:
                        continue
                    self.mappings.append(DscMapping(va, va + sz, p, fname, foff, initp, maxp, SlideInfo()))

            # Populate image table once (from main cache or first subcache containing images)
            if not self.images:
                io, ic = (io_new, ic_new) if ic_new > 0 else (io_old, ic_old)
                if ic > 0 and io > 0:
                    f.seek(io)
                    tbl = f.read(ic * 32)
                    for i in range(ic):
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
    segments: Dict[str, Tuple[int, int, int, int]]  # name -> (vmaddr, vmsize, fileoff, filesize)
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
# SyncDBV Fixup Extraction Engine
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
    syncdbv_kind: str  # "cfstring" or "cstring"
    dist_insns: int
    same_4k_page: bool
    context_lines: List[str]

    @property
    def orig_hex(self) -> str:
        return struct.pack("<I", self.orig_insn).hex()

    @property
    def new_hex(self) -> str:
        return struct.pack("<I", self.new_insn).hex()

    @property
    def fixup_string(self) -> str:
        return f"{self.subcache_name},{self.file_offset:x},{self.orig_hex},{self.new_hex}"


def find_syncdbv_targets(
    dsc: DyldSharedCache, cb: MachOImage, target_str: bytes
) -> Dict[int, str]:
    """Return {va: kind} for every CFString and CString matching target_str inside CoreBrightness."""
    targets: Dict[int, str] = {}
    needle = target_str + b"\0"

    # 1. Exact CStrings in CoreBrightness __TEXT,__cstring
    for sec in cb.sections:
        if sec.sectname == "__cstring" and sec.size > 0:
            data = dsc.read_va(sec.addr, sec.size)
            if not data:
                continue
            start = 0
            while True:
                idx = data.find(needle, start)
                if idx < 0:
                    break
                if idx == 0 or data[idx - 1] == 0:
                    targets[sec.addr + idx] = "cstring"
                start = idx + 1

    # 2. CFString structs in CoreBrightness __cfstring (handles cross-dylib coalesced cstrings!)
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


def pointer_matches_va(raw: int, decoded: int, target_va: int, base_addr: int = 0) -> bool:
    if decoded == target_va or raw == target_va:
        return True
    # Tolerate TBI/high-byte tags on unauthenticated pointers
    if (decoded & 0x00FFFFFFFFFFFFFF) == (target_va & 0x00FFFFFFFFFFFFFF):
        return True
    # Fallback for v5/future 34-bit runtimeOffset chained pointers if slide info was absent
    if base_addr != 0 and raw != 0 and (base_addr + (raw & 0x3FFFFFFFF)) == target_va:
        return True
    return False


def find_got_slot_in_page(
    dsc: DyldSharedCache, base_page: int, target_va: int
) -> Optional[Tuple[int, bool]]:
    """Search for an 8-byte GOT slot holding target_va reachable via LDR Xt, [xM, #0..0x7FF8].
    Prefers the exact same 4 KiB page first. Returns (slot_va, same_4k_page) or None."""
    # Pass 1: same 4 KiB page [base_page, base_page + 0xFF8]
    for off in range(0, 0x1000, 8):
        ptr = dsc.read_pointer(base_page + off)
        if ptr is not None and pointer_matches_va(ptr[0], ptr[1], target_va, dsc.base_address):
            return base_page + off, True
    # Pass 2: extended LDR 64-bit unsigned-offset window [base_page + 0x1000, base_page + 0x7FF8]
    for off in range(0x1000, 0x8000, 8):
        ptr = dsc.read_pointer(base_page + off)
        if ptr is not None and pointer_matches_va(ptr[0], ptr[1], target_va, dsc.base_address):
            return base_page + off, False
    return None


def extract_corebrightness_fixups(
    dsc: DyldSharedCache,
    target_str: str = "SyncDBV",
    window_insns: int = 64,
    verbose: bool = False,
) -> Tuple[List[FixupCandidate], Dict[str, object]]:
    cf_va = dsc.images.get(COREFOUNDATION_PATH)
    cb_va = dsc.images.get(COREBRIGHTNESS_PATH)
    if cf_va is None:
        raise RuntimeError(f"{COREFOUNDATION_PATH} not found in dyld_shared_cache image list")
    if cb_va is None:
        raise RuntimeError(f"{COREBRIGHTNESS_PATH} not found in dyld_shared_cache image list")

    cf_img = parse_macho64(dsc, cf_va)
    cb_img = parse_macho64(dsc, cb_va)

    va_true = resolve_exported_symbol(dsc, cf_img, "_kCFBooleanTrue")
    va_false = resolve_exported_symbol(dsc, cf_img, "_kCFBooleanFalse")
    if va_true is None or va_false is None:
        raise RuntimeError(
            f"Failed to resolve _kCFBooleanTrue ({va_true}) / _kCFBooleanFalse ({va_false}) from CoreFoundation"
        )

    syncdbv_targets = find_syncdbv_targets(dsc, cb_img, target_str.encode("utf-8"))
    if not syncdbv_targets:
        raise RuntimeError(f"String/CFString {target_str!r} not found in CoreBrightness")

    text_secs = [s for s in cb_img.sections if s.segname == "__TEXT" and s.sectname == "__text" and s.size > 0]
    if not text_secs:
        raise RuntimeError("No __TEXT,__text section found in CoreBrightness")

    # Pass 1: Scan __TEXT,__text tracking ADRP pages to collect SyncDBV xrefs & kCFBooleanTrue GOT loads
    syncdbv_xrefs: List[Tuple[int, int, str]] = []  # (pc, target_va, kind)
    true_loads: List[Tuple[int, int, int, int, int, int, int]] = []  # (pc, insn, rt, rn, base_page, off, got_va)
    text_blobs: List[Tuple[int, bytes]] = []

    for sec in text_secs:
        code = dsc.read_va(sec.addr, sec.size)
        if not code:
            continue
        text_blobs.append((sec.addr, code))
        n_insns = len(code) // 4
        reg_page: Dict[int, int] = {}

        for i in range(n_insns):
            pc = sec.addr + i * 4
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

    def dump_context(center_pc: int) -> List[str]:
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

    # Pass 2: Match kCFBooleanTrue GOT loads near SyncDBV references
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

        # Double-check the exact 4 bytes directly in the subcache file on disk
        with open(mapping.file_path, "rb") as vf:
            vf.seek(file_off)
            disk_bytes = vf.read(4)
        if struct.unpack("<I", disk_bytes)[0] != orig_insn:
            raise RuntimeError(f"Disk byte mismatch at {mapping.file_name}+{file_off:#x}")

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
            context_lines=dump_context(load_pc),
        )
        if not UNIXNU_FIXUP_RE.fullmatch(cand.fixup_string) or len(cand.fixup_string) >= 160:
            raise RuntimeError(f"Generated fixup failed UniXNU regex validation: {cand.fixup_string!r}")

        seen_pcs.add(load_pc)
        candidates.append(cand)

    # Sort best candidates first: CFString xref > CString xref, same 4K page > extended, closest distance
    candidates.sort(
        key=lambda c: (
            0 if c.syncdbv_kind == "cfstring" else 1,
            0 if c.same_4k_page else 1,
            c.dist_insns,
            c.pc_va,
        )
    )

    meta: Dict[str, object] = {
        "corefoundation_va": f"{cf_va:#x}",
        "corebrightness_va": f"{cb_va:#x}",
        "kCFBooleanTrue_va": f"{va_true:#x}",
        "kCFBooleanFalse_va": f"{va_false:#x}",
        "syncdbv_targets": {f"{k:#x}": v for k, v in sorted(syncdbv_targets.items())},
        "syncdbv_xref_count": len(syncdbv_xrefs),
        "kCFBooleanTrue_load_count": len(true_loads),
        "verbose": verbose,
    }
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
    # Root node with direct edge per symbol (valid trie since symbols are distinct)
    children_blobs: List[Tuple[bytes, bytes]] = []
    for name, off in exports:
        term = _encode_uleb128(0) + _encode_uleb128(off)  # flags=0 (REGULAR), sym_off
        node = _encode_uleb128(len(term)) + term + b"\x00"  # 0 children
        children_blobs.append((name.encode("utf-8") + b"\x00", node))

    # Iteratively settle root size since child ULEB offsets depend on root size
    root_sz = 2 + sum(len(edge) + 2 for edge, _ in children_blobs)
    for _ in range(4):
        offsets: List[int] = []
        cur = root_sz
        for _, node in children_blobs:
            offsets.append(cur)
            cur += len(node)
        root = bytearray()
        root.append(0)  # terminal_size = 0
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
) -> None:
    """Write a synthetic dyld_v1 arm64e subcache file with mappingWithSlideInfo and optional image table."""
    # Layout:
    # 0x000..0x1FF: header (mappingOffset=0x200, mappingWithSlideOffset=0x300, imagesOffset=0x500)
    # 0x200..0x2FF: dyld_cache_mapping_info[]
    # 0x300..0x4FF: dyld_cache_mapping_and_slide_info[]
    # 0x500..0xFFF: images + strings + slide_info structs
    # 0x1000..: payload blobs at each mapping's file_offset (or 0x0 for header mapping)
    buf_size = 0x1000
    for _va, sz, foff, _prot, _blob, _si in mappings:
        buf_size = max(buf_size, foff + sz)
    buf = bytearray(buf_size)

    buf[0:16] = b"dyld_v1  arm64e\0"
    map_off = 0x200
    ms_off = 0x300
    img_off = 0x500 if images else 0

    struct.pack_into("<4I", buf, 0x10, map_off, len(mappings), 0, 0)
    struct.pack_into("<2I", buf, 0x138, ms_off, len(mappings))
    if images:
        struct.pack_into("<2I", buf, 0x1C0, img_off, len(images))

    # Write images table & paths
    str_pos = 0x700
    for idx, (ipath, iva) in enumerate(images):
        struct.pack_into("<3Q2I", buf, img_off + idx * 32, iva, 0, 0, str_pos, 0)
        enc = ipath.encode("utf-8") + b"\0"
        buf[str_pos : str_pos + len(enc)] = enc
        str_pos += len(enc)

    si_pos = 0xA00
    for idx, (va, sz, foff, prot, blob, si_spec) in enumerate(mappings):
        struct.pack_into("<3Q2I", buf, map_off + idx * 32, va, sz, foff, prot, prot)
        sioff = 0
        sisz = 0
        if si_spec is not None:
            ver, val_add = si_spec
            sioff = si_pos
            sisz = 24
            struct.pack_into("<4IQ", buf, si_pos, ver, 0x4000, 0, 0, val_add)
            si_pos += 32
        struct.pack_into("<6Q2I", buf, ms_off + idx * 56, va, sz, foff, sioff, sisz, 0, prot, prot)
        if blob:
            buf[foff : foff + len(blob)] = blob

    with open(path, "wb") as f:
        f.write(buf)


def run_self_test() -> None:
    # 1. Exact bit-for-bit verification of Elden 24B156 proven CoreBrightness SyncDBV patch!
    elden_orig = struct.unpack("<I", bytes.fromhex("082141f9"))[0]
    elden_new = struct.unpack("<I", bytes.fromhex("081541f9"))[0]
    assert elden_orig == 0xF9412108
    assert elden_new == 0xF9411508
    assert decode_ldr_uimm64(elden_orig) == (8, 8, 0x240)
    assert decode_ldr_uimm64(elden_new) == (8, 8, 0x228)
    assert encode_ldr_uimm64(8, 8, 0x228) == elden_new
    assert struct.pack("<I", encode_ldr_uimm64(8, 8, 0x228)).hex() == "081541f9"

    # 2. ADRP positive & negative displacement, ADD (imm12 & lsl #12), MOV, LDR boundary checks
    for pc, target_page in [
        (0x22CA3FD50, 0x250120000),
        (0x22CA3FD50, 0x1F0000000),
        (0x180004004, 0x180004000),
    ]:
        for rd in (0, 8, 16, 29, 30):
            w = encode_adrp(rd, pc, target_page)
            assert decode_adrp(w, pc) == (rd, target_page)

    assert decode_add_imm64(encode_add_imm64(1, 9, 0x420)) == (1, 9, 0x420)
    assert decode_add_imm64(encode_add_imm64(2, 10, 0x5000)) == (2, 10, 0x5000)
    assert decode_ldr_uimm64(encode_ldr_uimm64(0, 30, 0x7FF8)) == (0, 30, 0x7FF8)
    assert decode_mov_reg64(0xAA0803E9) == (9, 8)  # mov x9, x8

    # Reject unaligned or out-of-range LDR offsets
    for bad_off in (-8, 4, 0x8000):
        try:
            encode_ldr_uimm64(8, 8, bad_off)
            raise AssertionError(f"Expected ValueError for offset {bad_off}")
        except ValueError:
            pass

    # 3. Slide info pointer decoding (v0, v2, v3 plain/auth, v5 plain/auth)
    base = 0x180000000
    target = 0x1E67375C8
    rel = target - base
    assert decode_dsc_pointer(target, SlideInfo(version=0)) == target
    assert decode_dsc_pointer((1 << 63) | (0x1234 << 45) | rel, SlideInfo(version=5, value_add=base)) == target
    assert decode_dsc_pointer((5 << 34) | rel, SlideInfo(version=5, value_add=base)) == target
    assert decode_dsc_pointer((1 << 63) | rel, SlideInfo(version=3, value_add=base)) == target
    assert decode_dsc_pointer((7 << 51) | target, SlideInfo(version=3, value_add=base)) == target
    assert decode_dsc_pointer((3 << 40) | rel, SlideInfo(version=2, value_add=base, value_mask=0xFFFFFFFFFF)) == target

    # 4. End-to-end synthetic multi-subcache arm64e DSC extraction test (slide v5 auth GOT + CFString)
    with tempfile.TemporaryDirectory(prefix="wuji_cb_selftest_") as tmpdir:
        dsc_base = 0x180000000
        cf_va = 0x184000000
        cf_bool_true_va = cf_va + 0x2010
        cf_bool_false_va = cf_va + 0x2018
        le_va = 0x260000000
        cb_va = 0x22CA00000
        cb_text_va = cb_va + 0x1000
        cb_cstr_va = cb_va + 0x2000
        cb_data_va = 0x250120000  # separate data subcache with slide-v5!
        cb_cfstr_va = cb_data_va + 0x000
        cb_got_va = cb_data_va + 0x200
        false_got_va = cb_data_va + 0x228
        true_got_va = cb_data_va + 0x240

        # Build CoreFoundation export trie
        trie = _build_simple_export_trie([
            ("_kCFBooleanTrue", cf_bool_true_va - cf_va),
            ("_kCFBooleanFalse", cf_bool_false_va - cf_va),
        ])
        cf_hdr = _build_macho64_bytes(
            cf_va,
            [
                ("__TEXT", cf_va, 0x3000, 0x1000, 0x3000, []),
                ("__LINKEDIT", le_va, 0x2000, 0x100000, 0x2000, []),
            ],
            exports_off=0x100100,
            exports_size=len(trie),
        )

        # Build CoreBrightness Mach-O + __TEXT,__text containing:
        #   adrp x1, cb_data_va        ; load CFSTR("SyncDBV")
        #   add  x1, x1, #0x000
        #   adrp x8, cb_data_va        ; load GOT page
        #   ldr  x8, [x8, #0x240]      ; EXACT Elden opcode 082141f9 -> must patch to 081541f9!
        #   ldr  x2, [x8, #0x0]        ; dereference kCFBooleanTrue
        #   ret
        pc0 = cb_text_va + 0x100
        code_insns = [
            encode_adrp(1, pc0 + 0, cb_data_va),
            encode_add_imm64(1, 1, cb_cfstr_va - cb_data_va),
            encode_adrp(8, pc0 + 8, cb_data_va),
            encode_ldr_uimm64(8, 8, true_got_va - cb_data_va),   # pc0 + 12 (0xF9412108 -> 082141f9)
            encode_ldr_uimm64(2, 8, 0),
            0xD65F03C0,  # ret
        ]
        cb_text = bytearray(0x1000)
        for idx, insn in enumerate(code_insns):
            struct.pack_into("<I", cb_text, 0x100 + idx * 4, insn)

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

        # Build __DATA_CONST with slide-v5 authenticated/chained pointers
        cb_data = bytearray(0x1000)
        # CFString at cb_cfstr_va (+0x10 = slide-v5 pointer to "SyncDBV", +0x18 = len 7)
        cstr_v5 = (1 << 63) | (0xABCD << 45) | (syncdbv_cstr_va - dsc_base)
        struct.pack_into("<4Q", cb_data, 0, 0, 0x7C8, cstr_v5, 7)
        # GOT slots at +0x228 (_kCFBooleanFalse) and +0x240 (_kCFBooleanTrue)
        false_v5 = (1 << 63) | (0x1111 << 45) | (cf_bool_false_va - dsc_base)
        true_v5 = (1 << 63) | (0x2222 << 45) | (cf_bool_true_va - dsc_base)
        struct.pack_into("<Q", cb_data, false_got_va - cb_data_va, false_v5)
        struct.pack_into("<Q", cb_data, true_got_va - cb_data_va, true_v5)

        # Write synthetic multi-file DSC (main + .01 CF + .38 CB __TEXT + .39 CB __DATA_CONST + .52 linkedit)
        _write_subcache(
            os.path.join(tmpdir, "dyld_shared_cache_arm64e"),
            [(dsc_base, 0x1000, 0x0, 5, b"", None)],
            images=[
                (COREFOUNDATION_PATH, cf_va),
                (COREBRIGHTNESS_PATH, cb_va),
            ],
        )
        _write_subcache(
            os.path.join(tmpdir, "dyld_shared_cache_arm64e.01"),
            [(cf_va, 0x3000, 0x1000, 5, cf_hdr.ljust(0x3000, b"\0"), None)],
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
            cands, meta = extract_corebrightness_fixups(dsc, verbose=True)
        finally:
            dsc.close()

        assert len(cands) == 1, f"Expected 1 candidate, got {len(cands)}"
        c = cands[0]
        assert c.subcache_name == "dyld_shared_cache_arm64e.38"
        # cb_va mapped at foff 0x1000; pc0+12 = cb_va + 0x110C -> file_offset = 0x210C
        assert c.file_offset == 0x210C, f"Unexpected file_offset {c.file_offset:#x}"
        assert c.orig_hex == "082141f9", f"Unexpected orig_hex {c.orig_hex}"
        assert c.new_hex == "081541f9", f"Unexpected new_hex {c.new_hex}"
        assert c.fixup_string == "dyld_shared_cache_arm64e.38,210c,082141f9,081541f9"
        assert c.syncdbv_kind == "cfstring"
        assert c.same_4k_page is True
        assert UNIXNU_FIXUP_RE.fullmatch(c.fixup_string)

    print("extract_corebrightness_fixup.py --self-test: ALL PASS")


def main(argv: Optional[Sequence[str]] = None) -> int:
    ap = argparse.ArgumentParser(
        description="Locate CoreBrightness SyncDBV kCFBooleanTrue GOT load in dyld_shared_cache "
                    "and emit a verified UniXNU native-text-fixup entry."
    )
    ap.add_argument(
        "dsc_dir",
        nargs="?",
        help="Path to dyld_shared_cache directory, main cache file, or mounted iPadOS OS root",
    )
    ap.add_argument(
        "--arch",
        default="auto",
        choices=("auto", "arm64e", "arm64"),
        help="Cache architecture suffix (default: auto, preferring arm64e)",
    )
    ap.add_argument(
        "--symbol",
        default="SyncDBV",
        help="CoreBrightness property string to anchor on (default: SyncDBV)",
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
            dsc, target_str=args.symbol, window_insns=args.window, verbose=args.verbose
        )
    finally:
        dsc.close()

    if args.json:
        out = {
            "meta": meta,
            "candidates": [
                {
                    "fixup": c.fixup_string,
                    "subcache": c.subcache_name,
                    "file_offset": f"{c.file_offset:#x}",
                    "pc_va": f"{c.pc_va:#x}",
                    "orig_hex": c.orig_hex,
                    "new_hex": c.new_hex,
                    "orig_insn": format_insn_brief(c.orig_insn, c.pc_va),
                    "new_insn": format_insn_brief(c.new_insn, c.pc_va),
                    "true_got_va": f"{c.true_got_va:#x}",
                    "false_got_va": f"{c.false_got_va:#x}",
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

    print(f"DSC dir        : {dsc_dir} ({prefix})")
    print(f"CoreFoundation : {meta['corefoundation_va']}")
    print(f"CoreBrightness : {meta['corebrightness_va']}")
    print(f"_kCFBooleanTrue: {meta['kCFBooleanTrue_va']}")
    print(f"_kCFBooleanFalse: {meta['kCFBooleanFalse_va']}")
    print(f"{args.symbol!r} targets: {meta['syncdbv_targets']}")
    print(
        f"Scan summary   : {meta['syncdbv_xref_count']} {args.symbol!r} xrefs, "
        f"{meta['kCFBooleanTrue_load_count']} kCFBooleanTrue GOT loads"
    )

    if not cands:
        print(
            f"\nERROR: No kCFBooleanTrue GOT load with reachable kCFBooleanFalse slot found "
            f"within +/-{args.window} instructions of {args.symbol!r}. Try --window 128 -v.",
            file=sys.stderr,
        )
        return 2

    for idx, c in enumerate(cands):
        tag = "PRIMARY" if idx == 0 else f"ALT-{idx}"
        print(f"\n=== [{tag}] Verified native-text-fixup ===")
        print(f"  PC VA        : {c.pc_va:#x} ({c.subcache_name} + {c.file_offset:#x})")
        print(f"  Original     : {c.orig_hex}  ({format_insn_brief(c.orig_insn, c.pc_va)} -> GOT {c.true_got_va:#x})")
        print(f"  Replacement  : {c.new_hex}  ({format_insn_brief(c.new_insn, c.pc_va)} -> GOT {c.false_got_va:#x})")
        print(
            f"  Anchor       : {args.symbol!r} ({c.syncdbv_kind}) xref @ {c.syncdbv_xref_va:#x} "
            f"(dist={c.dist_insns} insns, same_4k_page={c.same_4k_page})"
        )
        print("  Context      :")
        for line in c.context_lines:
            print(f"   {line}")

    best = cands[0]
    print("\n=== Ready-to-Use UniXNU Configuration ===")
    print(f"boot-arg (pack_variant.py A/B test):")
    print(f"  text-fixup0={best.fixup_string}")
    print(f"\nboard.toml [payload]:")
    print(f'  text_fixups = [\n    "{best.fixup_string}",\n  ]')
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
