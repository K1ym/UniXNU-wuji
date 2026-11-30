#!/usr/bin/env python3
"""Install the stock wuji UEFI modules as Binaries/wuji (local only) and port the Mu-Silicium patches whose sites map 1:1."""
import json, shutil, struct, hashlib, pathlib
SRC = pathlib.Path("/mnt/c/Users/Lev/Downloads/y700字库/unixnu_extract/uefi/Binaries_wuji")
U = pathlib.Path.home() / "unixnu-work/uefi-wuji"
INF = U / "Binaries/infiniti/QcomPkg/Drivers"
DST = U / "Binaries/wuji"
if DST.exists(): shutil.rmtree(DST)
(DST / "QcomPkg/Drivers").mkdir(parents=True)
shutil.copytree(SRC / "RawFiles", DST / "RawFiles")
man = json.load(open(SRC / "manifest.json"))
for m in man["modules"]:
    shutil.copytree(SRC / "Modules" / m["name"], DST / "QcomPkg/Drivers" / m["name"])

def word(b, o): return struct.unpack_from("<I", b, o)[0]
log = []
def patch(mod, edits, why, src="Binaries/infiniti/README.md"):
    d = DST / "QcomPkg/Drivers" / mod; efi = d / f"{mod}.efi"
    b = bytearray(efi.read_bytes()); before = hashlib.sha256(b).hexdigest()
    for off, old, new in edits:
        old_b, new_b = bytes.fromhex(old), bytes.fromhex(new)
        assert b[off:off+len(old_b)] == old_b, f"{mod}@0x{off:x}: expected {old} found {b[off:off+len(old_b)].hex()}"
        b[off:off+len(new_b)] = new_b
    pe = d / f"{mod}.patched.efi"; pe.write_bytes(b)
    inf = d / f"{mod}.inf"; inf.write_text(inf.read_text().replace(f"PE32|{mod}.efi|", f"PE32|{mod}.patched.efi|"))
    log.append(dict(module=mod, reason=why, edits=[dict(offset=hex(o), old=x, new=y) for o, x, y in edits],
                    stock_sha256=before, patched_sha256=hashlib.sha256(b).hexdigest()))

# Sites located in the wuji build (BOOT.MXF.2.5.3-00312) by instruction-pattern match against infiniti (00131).
patch("ButtonsDxe", [(0x3810, "4820", "a801"), (0x3814, "e8ffff17", "0a000014")],
      "Power key: Qcom special key code 0x102 -> Enter 0xD (infiniti patch, identical offsets in wuji)")
patch("SPMI", [(0x2ea0, "fd7bbda9f65701a9", "e0031f2ac0035fd6")],
      "Remove SPMI PIC init (pair of the PmicDxe patch; identical offset in wuji)")
patch("PmicDxe", [(0x4260, word_hex, "1f2003d5") for word_hex in []] or [], "placeholder")
log.pop()
b = (DST / "QcomPkg/Drivers/PmicDxe/PmicDxe.efi").read_bytes()
pm = []
for off in (0x4260, 0x4268, 0x4270):
    w = word(b, off); assert (w & 0xFC000000) == 0x94000000, hex(w)
    pm.append((off, b[off:off+4].hex(), "1f2003d5"))
patch("PmicDxe", pm, "Patch Nr. 1: NOP the three minimal-PMIC-init calls (infiniti 0x41c4/0x41cc/0x41d4 -> wuji 0x4260/0x4268/0x4270, 48/48 pattern match). The two infiniti function-return patches (0x8fd8, 0x2768c; Nr. 2 is OnePlus-only) were not located and are not applied.")
patch("TzDxeLA", [(0xf5f0, "00", "01")], "Global TZ applet flag FALSE -> TRUE (same .data offset, same single xref ldrb at 0x33c8 in both builds)")
b = (DST / "QcomPkg/Drivers/UsbConfigDxe/UsbConfigDxe.efi").read_bytes()
assert word(b, 0x560c) == 0x34000128, hex(word(b, 0x560c))
patch("UsbConfigDxe", [(0x560c, "28010034", "09000014")], "Skip IOMMU detach at ExitBootServices: cbz w8,#36 -> b #36 (infiniti 0x4cec -> wuji 0x560c, 47/48 match)")
b = (DST / "QcomPkg/Drivers/UsbMsdDxe/UsbMsdDxe.efi").read_bytes()
assert word(b, 0x4214) == 0x52801008, hex(word(b, 0x4214))
patch("UsbMsdDxe", [(0x4214, "08108052", "e8031f2a")], "Removable -> non-removable: mov w8,#0x80 -> mov w8,wzr (infiniti 0x3f74 -> wuji 0x4214)")

# UFSDxe: structural patch (patched image is 4 KiB larger), cannot be ported byte-for-byte -> use infiniti's patched driver.
u = DST / "QcomPkg/Drivers/UFSDxe"; shutil.rmtree(u); shutil.copytree(INF / "UFSDxe", u)
for p in u.glob("UFSDxe.efi"): p.unlink()   # keep only the patched image the INF references
log.append(dict(module="UFSDxe", reason="Structural Mu-Silicium patch (sleep->wakeup, link wake-up; image grows 159744->163840 B) cannot be ported; infiniti UFSDxe.patched.efi (BOOT.MXF.2.5.3-00131) used instead of wuji stock (00312)",
                edits=[], stock_sha256=hashlib.sha256((SRC / "Modules/UFSDxe/UFSDxe.efi").read_bytes()).hexdigest(),
                patched_sha256=hashlib.sha256((u / "UFSDxe.patched.efi").read_bytes()).hexdigest(), source="Binaries/infiniti"))
(DST / "PATCHES.json").write_text(json.dumps(log, indent=1))
(DST / "README.md").write_text("Local only. Stock modules of Lenovo TB324ZC uefi_a.img (ZUXOS 2.0.10.262, BOOT.MXF.2.5.3-00312-KAANAPALI-1), extracted read-only from the 2026-10-29 EDL readback. Not for redistribution. Patches: PATCHES.json.\n")
for e in log: print(e["module"], "|", e["reason"][:90], "|", [x["offset"] for x in e["edits"]])
print("modules", len(list((DST / "QcomPkg/Drivers").iterdir())), "raw", len(list((DST / "RawFiles").iterdir())))
