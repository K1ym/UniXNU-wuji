import struct, pathlib

def late_init_object(src, dst, symbol):
    """Linux equivalent of:
       llvm-objcopy --remove-section=__DATA,__mod_init_func --globalize-symbol=<symbol>
       The section carries exactly one initializer pointer in this object: zeroing it has the
       same load-time effect as removing it, and the Mach-O needs no relocation rewriting.
       The symbol gets its N_EXT bit set so the late-init caller can reference it."""
    data = bytearray(pathlib.Path(src).read_bytes())
    magic, cpu, sub, kind, ncmd, _ = struct.unpack_from("<6I", data)
    assert magic == 0xFEEDFACF and kind == 1, "expect relocatable Mach-O"
    symtab = None
    sections = []
    off = 32
    for _ in range(ncmd):
        cmd, ln = struct.unpack_from("<II", data, off)
        if cmd == 0x19:  # LC_SEGMENT_64
            name, va, vmsize, fileoff, filesize = struct.unpack_from("<16s4Q", data, off + 8)
            nsects = struct.unpack_from("<I", data, off + 64)[0]
            for i in range(nsects):
                s = off + 72 + 80 * i
                sect, seg = (data[s + k:s + k + 16].rstrip(b"\0").decode() for k in (0, 16))
                sva, ssz, soff = struct.unpack_from("<QQI", data, s + 32)
                sections.append((seg, sect, soff, ssz))
        elif cmd == 0x2:  # LC_SYMTAB
            symtab = struct.unpack_from("<4I", data, off + 8)
        off += ln
    # 1. zero the mod_init_func section contents
    hits = [s for s in sections if s[1] == "__mod_init_func"]
    assert len(hits) == 1, sections
    seg, sect, soff, ssz = hits[0]
    assert ssz <= 16, ssz
    data[soff:soff + ssz] = bytes(ssz)
    # 2. globalize the initializer symbol: set N_EXT (0x01) in its n_type
    symoff, nsyms, stroff, strsize = symtab
    done = False
    for i in range(nsyms):
        at = symoff + i * 16
        strx, typ, sect_n, desc, val = struct.unpack_from("<IBBHI", data, at)
        end = data.index(b"\0", stroff + strx)
        name = data[stroff + strx:end].decode()
        if name == symbol:
            struct.pack_into("<B", data, at + 5, typ | 0x01)
            done = True
    assert done, f"symbol {symbol} not found"
    pathlib.Path(dst).write_bytes(bytes(data))
    return True

if __name__ == "__main__":
    import sys
    late_init_object(sys.argv[1], sys.argv[2], sys.argv[3])
    print("late object written")
