#!/usr/bin/env python3
"""Deterministic offline SSCPACK1 archive generator for Lenovo Legion Y700 Wuji (TB324ZC).

Reads strictly read-only from stock Wuji EDL readback images:
  - persist.img:/sensors/               -> /mnt/vendor/persist/sensors/...
  - super.img (vendor_a):/etc/sensors/  -> /vendor/etc/sensors/... (+ generated json.lst)
  - dsp_a.img:/adsp/{sns_*,libsns_*}    -> /vendor/dsp/adsp/... & /dsp/adsp/...
  - generated /.pagani/library_path     -> "/vendor/dsp/adsp;/dsp/adsp"

Writes a deterministic SSCPACK1 binary (typically ~875 KiB) for staging at
/private/var/wuji/sensors/pack.bin on APFS Data. Proprietary blobs are NEVER
committed to git.
"""
import argparse
import hashlib
import os
from pathlib import Path
import struct
import sys

MAGIC = b'SSCPACK1'
VERSION = 1
MAX_PACK_BYTES = 4 * 1024 * 1024

DSP_SNS_LIBS = (
    'sns_tppe.so',
    'libsns_device_mode_skel.so',
    'libsns_direct_channel_skel.so',
    'libsns_dynamic_loader_skel.so',
    'libsns_remote_proc_state_skel.so',
)


class MultiExtentReader:
    """Read-only view over a list of (size_bytes, phys_offset) extents inside a file."""

    def __init__(self, path, extents):
        self._fp = open(path, 'rb')
        self._extents = extents
        self._pos = 0

    def close(self):
        self._fp.close()

    def seek(self, pos):
        self._pos = pos

    def read(self, n):
        out = bytearray()
        cur = self._pos
        rem = n
        off = 0
        for sz, po in self._extents:
            if cur < off + sz:
                take = min(rem, off + sz - cur)
                self._fp.seek(po + (cur - off))
                out.extend(self._fp.read(take))
                cur += take
                rem -= take
                if rem == 0:
                    break
            off += sz
        self._pos = cur
        return bytes(out)


class Ext4Reader:
    """Minimal read-only pure-Python ext4 extent-tree reader (zero external tools needed)."""

    def __init__(self, stream):
        self.s = stream
        self.s.seek(1024)
        sb = self.s.read(1024)
        magic = struct.unpack_from('<H', sb, 0x38)[0]
        if magic != 0xEF53:
            raise ValueError(f'Not an ext4 filesystem (magic={magic:#x})')
        self.bs = 1024 << struct.unpack_from('<I', sb, 24)[0]
        self.inodes_pg = struct.unpack_from('<I', sb, 40)[0]
        self.inode_sz = struct.unpack_from('<H', sb, 88)[0] or 128
        self.desc_sz = struct.unpack_from('<H', sb, 254)[0] or 32

    def _read_inode(self, ino):
        grp = (ino - 1) // self.inodes_pg
        idx = (ino - 1) % self.inodes_pg
        gd_off = (self.bs if self.bs > 1024 else 2048) + grp * self.desc_sz
        self.s.seek(gd_off)
        gd = self.s.read(self.desc_sz)
        itable = struct.unpack_from('<I', gd, 8)[0]
        if self.desc_sz >= 64:
            itable |= struct.unpack_from('<I', gd, 40)[0] << 32
        self.s.seek(itable * self.bs + idx * self.inode_sz)
        return self.s.read(self.inode_sz)

    def read_inode_data(self, ino):
        inb = self._read_inode(ino)
        mode = struct.unpack_from('<H', inb, 0)[0]
        sz = struct.unpack_from('<I', inb, 4)[0] | (struct.unpack_from('<I', inb, 108)[0] << 32)
        flags = struct.unpack_from('<I', inb, 32)[0]
        if (mode & 0xF000) == 0xA000 and sz <= 60:
            return inb[40:40 + sz]
        if not (flags & 0x80000):
            return b''

        def walk_ext(buf):
            emagic, entries, _, depth = struct.unpack_from('<HHHH', buf, 0)
            if emagic != 0xF30A:
                return []
            res = []
            if depth == 0:
                for i in range(entries):
                    blk, ln, shi, slo = struct.unpack_from('<IHHI', buf, 12 + i * 12)
                    res.append((blk, ln & 0x7FFF, (shi << 32) | slo))
            else:
                for i in range(entries):
                    _, lo, hi = struct.unpack_from('<IIH', buf, 12 + i * 12)
                    self.s.seek(((hi << 32) | lo) * self.bs)
                    res.extend(walk_ext(self.s.read(self.bs)))
            return res

        out = bytearray(sz)
        for blk, ln, phys in walk_ext(inb[40:100]):
            self.s.seek(phys * self.bs)
            chunk = self.s.read(ln * self.bs)
            dst = blk * self.bs
            if dst < sz:
                take = min(len(chunk), sz - dst)
                out[dst:dst + take] = chunk[:take]
        return bytes(out)

    def list_dir(self, ino):
        data = self.read_inode_data(ino)
        pos = 0
        out = {}
        while pos + 8 <= len(data):
            ci, rlen, nlen, ft = struct.unpack_from('<IHBB', data, pos)
            if rlen == 0:
                break
            if ci:
                name = data[pos + 8:pos + 8 + nlen].decode('utf-8', errors='ignore')
                if name not in ('.', '..'):
                    out[name] = (ci, ft)
            pos += rlen
        return out

    def lookup(self, path):
        ino = 2
        for part in path.strip('/').split('/'):
            if not part:
                continue
            d = self.list_dir(ino)
            if part not in d:
                return None
            ino = d[part][0]
        return ino

    def walk_files(self, root_path, prefix):
        ino = self.lookup(root_path)
        if ino is None:
            return []
        collected = []

        def rec(dir_ino, cur_pref):
            for name, (cino, ft) in sorted(self.list_dir(dir_ino).items()):
                full = f'{cur_pref}/{name}'
                if ft == 2:
                    rec(cino, full)
                elif ft == 1:
                    collected.append((full, self.read_inode_data(cino)))

        rec(ino, prefix.rstrip('/'))
        return collected


def find_lp_extents(super_path, part_name):
    with open(super_path, 'rb') as f:
        f.seek(0x3000)
        hdr = f.read(256)
        magic, _, _, hdr_sz, _, tbl_sz = struct.unpack_from('<IHHI32sI', hdr, 0)
        if magic != 0x414C5030:
            raise ValueError(f'Unexpected Android LP metadata magic {magic:#x} in {super_path}')
        part_off, part_n, part_es = struct.unpack_from('<III', hdr, 80)
        ext_off, _, ext_es = struct.unpack_from('<III', hdr, 92)
        f.seek(0x3000 + hdr_sz)
        tbl = f.read(tbl_sz)
        for i in range(part_n):
            e = tbl[part_off + i * part_es:part_off + (i + 1) * part_es]
            name = e[:36].split(b'\x00')[0].decode()
            if name != part_name:
                continue
            _, first_ext, num_ext, _ = struct.unpack_from('<IIII', e, 36)
            exts = []
            for j in range(num_ext):
                xe = tbl[ext_off + (first_ext + j) * ext_es:ext_off + (first_ext + j + 1) * ext_es]
                nsec, _, tdata, _ = struct.unpack_from('<QIQI', xe, 0)
                exts.append((nsec * 512, tdata * 512))
            return exts
    raise KeyError(f'Partition {part_name!r} not found in {super_path}')


def build_sscpack(files):
    """Serialize [(virtual_path, bytes), ...] into deterministic SSCPACK1 binary."""
    items = sorted({p: d for p, d in files}.items(), key=lambda kv: kv[0])
    count = len(items)
    header_and_table = 16 + count * 16

    str_blob = bytearray()
    str_offs = []
    for path, _ in items:
        enc = path.encode('utf-8')
        str_offs.append((len(str_blob), len(enc)))
        str_blob.extend(enc)
        str_blob.append(0)
    while len(str_blob) % 4 != 0:
        str_blob.append(0)

    data_base = header_and_table + len(str_blob)
    data_blob = bytearray()
    data_offs = []
    for _, content in items:
        data_offs.append((data_base + len(data_blob), len(content)))
        data_blob.extend(content)
        while len(data_blob) % 4 != 0:
            data_blob.append(0)

    out = bytearray()
    out.extend(MAGIC)
    out.extend(struct.pack('<II', VERSION, count))
    for i in range(count):
        p_rel, p_len = str_offs[i]
        d_abs, d_len = data_offs[i]
        out.extend(struct.pack('<IIII', header_and_table + p_rel, p_len, d_abs, d_len))
    out.extend(str_blob)
    out.extend(data_blob)
    if len(out) > MAX_PACK_BYTES:
        raise ValueError(f'SSCPACK1 size {len(out)} exceeds {MAX_PACK_BYTES} byte cap')
    return bytes(out)


def main():
    ap = argparse.ArgumentParser(description='Build Wuji TB324ZC SSCPACK1 sensor archive')
    ap.add_argument('--readback-dir', required=True, help='Stock EDL readback dir with persist.img, dsp_a.img, super.img')
    ap.add_argument('--output', required=True, help='Destination pack.bin path')
    args = ap.parse_args()

    rb = Path(args.readback_dir)
    persist_img = rb / 'persist.img'
    dsp_img = rb / 'dsp_a.img'
    super_img = rb / 'super.img'
    for p in (persist_img, dsp_img, super_img):
        if not p.is_file():
            raise SystemExit(f'Missing stock image: {p}')

    files = []

    # 1. persist.img:/sensors -> /mnt/vendor/persist/sensors
    with open(persist_img, 'rb') as fp:
        pr = Ext4Reader(fp)
        pfiles = pr.walk_files('/sensors', '/mnt/vendor/persist/sensors')
        files.extend(pfiles)
        print(f'persist.img:/sensors -> {len(pfiles)} files ({sum(len(d) for _, d in pfiles)} B)')

    # 2. super.img (vendor_a):/etc/sensors -> /vendor/etc/sensors (+ json.lst)
    v_exts = find_lp_extents(super_img, 'vendor_a')
    vs = MultiExtentReader(super_img, v_exts)
    try:
        vr = Ext4Reader(vs)
        vfiles = vr.walk_files('/etc/sensors', '/vendor/etc/sensors')
        files.extend(vfiles)
        jsons = sorted(
            os.path.basename(p)
            for p, _ in vfiles
            if p.startswith('/vendor/etc/sensors/config/') and p.endswith('.json')
        )
        if jsons:
            files.append(('/vendor/etc/sensors/config/json.lst', ('\n'.join(jsons) + '\n').encode('utf-8')))
        print(f'vendor_a:/etc/sensors -> {len(vfiles)} files + json.lst ({sum(len(d) for _, d in vfiles)} B)')
    finally:
        vs.close()

    # 3. dsp_a.img:/adsp/{sns_*.so, libsns_*.so} -> /vendor/dsp/adsp & /dsp/adsp
    with open(dsp_img, 'rb') as fp:
        dr = Ext4Reader(fp)
        adsp_dir = dr.lookup('/adsp')
        entries = dr.list_dir(adsp_dir) if adsp_dir else {}
        d_count = 0
        d_bytes = 0
        for name in DSP_SNS_LIBS:
            if name in entries:
                blob = dr.read_inode_data(entries[name][0])
                files.append((f'/vendor/dsp/adsp/{name}', blob))
                files.append((f'/dsp/adsp/{name}', blob))
                d_count += 1
                d_bytes += len(blob)
        print(f'dsp_a.img:/adsp -> {d_count} sensor libs ({d_bytes} B unique)')

    # 4. /.pagani/library_path
    files.append(('/.pagani/library_path', b'/vendor/dsp/adsp;/dsp/adsp'))

    blob = build_sscpack(files)
    out_path = Path(args.output)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(blob)
    digest = hashlib.sha256(blob).hexdigest()
    print(f'Wrote {out_path}: {len(blob)} bytes, {len({p for p, _ in files})} entries, sha256={digest}')


if __name__ == '__main__':
    main()
