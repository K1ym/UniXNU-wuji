import struct, pathlib


def late_init_object(src, dst, symbol):
    """Mach-O relocatable (.o) transform equivalent to:
       llvm-objcopy --remove-section=__DATA,__mod_init_func --globalize-symbol=<symbol>

    1. Neutralizes __mod_init_func in place (zeroes bytes, size=0, reloff=0, nreloc=0,
       flags=0, renames to __late_init_off) without shifting any section indices.
    2. Promotes <symbol> from local (N_SECT) to external defined (N_SECT | N_EXT) at
       n_type (offset +4 in nlist_64), swapping it to the boundary of LC_DYSYMTAB's
       local/extdef ranges (updating nlocalsym/iextdefsym/nextdefsym) and remapping
       any extern relocation references to the two swapped symbol indices.
    """
    data = bytearray(pathlib.Path(src).read_bytes())
    magic, cpu, sub, kind, ncmd, _ = struct.unpack_from("<6I", data)
    assert magic == 0xFEEDFACF and kind == 1, "expect 64-bit relocatable Mach-O"

    symtab = None
    dysymtab_off = None
    dysymtab = None
    mod_init_hits = []
    reloc_tables = []

    off = 32
    for _ in range(ncmd):
        cmd, ln = struct.unpack_from("<II", data, off)
        if cmd == 0x19:  # LC_SEGMENT_64
            nsects = struct.unpack_from("<I", data, off + 64)[0]
            for i in range(nsects):
                s = off + 72 + 80 * i
                sect = data[s : s + 16].rstrip(b"\0").decode()
                seg = data[s + 16 : s + 32].rstrip(b"\0").decode()
                sva, ssz, soff, salign, sreloff, snreloc, sflags = struct.unpack_from("<QQIIIII", data, s + 32)
                if sect == "__mod_init_func":
                    mod_init_hits.append((s, seg, sect, soff, ssz))
                elif snreloc > 0:
                    reloc_tables.append((sreloff, snreloc))
        elif cmd == 0x2:  # LC_SYMTAB
            symtab = struct.unpack_from("<4I", data, off + 8)
        elif cmd == 0xB:  # LC_DYSYMTAB
            dysymtab_off = off + 8
            dysymtab = list(struct.unpack_from("<18I", data, dysymtab_off))
        off += ln

    assert len(mod_init_hits) == 1, f"expected 1 __mod_init_func section, found {mod_init_hits}"
    s, seg, sect, soff, ssz = mod_init_hits[0]
    assert ssz <= 16, ssz
    # 1. Neutralize __mod_init_func section bytes and header
    data[soff : soff + ssz] = bytes(ssz)
    data[s : s + 16] = b"__late_init_off\0"
    struct.pack_into("<Q", data, s + 40, 0)  # size = 0
    struct.pack_into("<I", data, s + 56, 0)  # reloff = 0
    struct.pack_into("<I", data, s + 60, 0)  # nreloc = 0
    struct.pack_into("<I", data, s + 64, 0)  # flags = S_REGULAR

    # 2. Find symbol and promote to N_EXT while preserving LC_DYSYMTAB partitioning
    symoff, nsyms, stroff, strsize = symtab
    target_idx = None
    for i in range(nsyms):
        at = symoff + i * 16
        strx, typ, sect_n, desc, val = struct.unpack_from("<IBBHQ", data, at)
        end = data.index(b"\0", stroff + strx)
        name = data[stroff + strx : end].decode()
        if name == symbol:
            target_idx = i
            break
    assert target_idx is not None, f"symbol {symbol} not found"

    at_target = symoff + target_idx * 16
    # n_type is at +4 (NOT +5, which is n_sect!)
    cur_typ = data[at_target + 4]
    if (cur_typ & 0x01) == 0:
        data[at_target + 4] = cur_typ | 0x01
        if dysymtab is not None:
            ilocalsym, nlocalsym, iextdefsym, nextdefsym = dysymtab[0], dysymtab[1], dysymtab[2], dysymtab[3]
            assert ilocalsym <= target_idx < ilocalsym + nlocalsym, (
                f"{symbol} index {target_idx} outside local range [{ilocalsym}, {ilocalsym + nlocalsym})"
            )
            assert ilocalsym + nlocalsym == iextdefsym, "non-contiguous local/extdef symtab"
            swap_idx = ilocalsym + nlocalsym - 1
            if swap_idx != target_idx:
                a_off = symoff + target_idx * 16
                b_off = symoff + swap_idx * 16
                tmp = bytes(data[a_off : a_off + 16])
                data[a_off : a_off + 16] = data[b_off : b_off + 16]
                data[b_off : b_off + 16] = tmp
                # Remap any extern relocations referencing target_idx <-> swap_idx
                for reloff, nreloc in reloc_tables:
                    for r in range(nreloc):
                        ro = reloff + r * 8
                        r_addr, r_info = struct.unpack_from("<iI", data, ro)
                        r_extern = (r_info >> 27) & 1
                        if r_extern:
                            r_sym = r_info & 0x00FFFFFF
                            if r_sym == target_idx:
                                r_info = (r_info & ~0x00FFFFFF) | swap_idx
                                struct.pack_into("<I", data, ro + 4, r_info)
                            elif r_sym == swap_idx:
                                r_info = (r_info & ~0x00FFFFFF) | target_idx
                                struct.pack_into("<I", data, ro + 4, r_info)
            # Move boundary by 1: local shrinks by 1, extdef grows by 1
            dysymtab[1] = nlocalsym - 1
            dysymtab[2] = iextdefsym - 1
            dysymtab[3] = nextdefsym + 1
            struct.pack_into("<18I", data, dysymtab_off, *dysymtab)

    pathlib.Path(dst).write_bytes(bytes(data))
    return True


if __name__ == "__main__":
    import sys
    late_init_object(sys.argv[1], sys.argv[2], sys.argv[3])
    print("late object written")
