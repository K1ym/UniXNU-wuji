#!/usr/bin/env python3
"""Install the read-only BSD APFS reader into the wuji XNU work tree.

The sources live in scripts/vendor/apfs (a copy of the reference XNU APFS
reader, adapted to compile against the iPadOS 17.7.11 tree).  This script
copies them into <xnu-work>/bsd/miscfs/apfs and makes the four build-system
edits APFS needs:

  1. bsd/conf/files          -- the seven apfs .c files as `optional apfs`
  2. config/MASTER           -- `options APFS`
  3. bsd/vfs/vfs_conf.c      -- vfsops/mountroot externs, FT_APFS, the
                                vfstable entry and the vnodeopv desc
  4. bsd/conf/Makefile.arm64 -- -idirafter .../include for apfs_deflate.o

Every edit is guarded by a marker, so running the script again is a no-op.
Usage:

    python3 scripts/patch-wuji-apfs.py [--xnu-work PATH] [--check]

--xnu-work defaults to the wuji build's tree/.cache/xnu-work.  --check
reports what would change without writing anything.
"""

import argparse
import re
import shutil
import sys
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
VENDOR = SCRIPT_DIR / "vendor" / "apfs"

DEFAULT_XNU_WORK = Path(
    "/mnt/c/Users/Konoh/Documents/unixnu-research/UniXNU/out/wuji/"
    "ipados-17.7.11-21H461/wuji/tree/.cache/xnu-work"
)

# conf/files order: the decompressors first, then the library, then the layers.
APFS_SOURCES = [
    "apfs_deflate.c",
    "apfs_zbitmap.c",
    "apfs_lib.c",
    "apfs_write.c",
    "apfs_store.c",
    "apfs_vfsops.c",
    "apfs_vnops.c",
]

MAKEFILE_ANCHOR = "fbt_arm.o_CFLAGS_ADD += $(CFLAGS_NOLTO_FLAG)"
MAKEFILE_ADD = """
# libdeflate's arm headers (bsd/miscfs/apfs/libdeflate) include the compiler's own
# <arm_acle.h> and <arm_neon.h>, which the kernel's include paths do not have: they come
# after those paths, so the kernel's <stdint.h> and the rest are still the ones found.
apfs_deflate.o_CFLAGS_ADD += -idirafter $(shell $(CC) -print-resource-dir)/include
"""

VFS_EXTERN_BLOCK = """
extern  struct vfsops apfs_vfsops;
extern  int apfs_mountroot(mount_t, vnode_t, vfs_context_t);
"""

VFSSTABLE_BLOCK = """
\t/*
\t * Apple File System, read only: the root and every image of this port's (the RAM
\t * disks are APFS containers).  Before mockfs, which accepts any root device: a device
\t * that is not APFS comes back EINVAL and vfs_mountroot() goes on to the next.
\t */
\t{
\t\t.vfc_vfsops = &apfs_vfsops,
\t\t.vfc_name = "apfs",
\t\t.vfc_typenum = FT_APFS,
\t\t.vfc_refcount = 0,
\t\t.vfc_flags = MNT_LOCAL | MNT_RDONLY,
\t\t.vfc_mountroot = apfs_mountroot,
\t\t.vfc_next = NULL,
\t\t.vfc_reserved1 = 0,
\t\t.vfc_reserved2 = 0,
\t\t/*
\t\t * Generic args, not local: a kernel mount of a filesystem marked
\t\t * VFC_VFSLOCALARGS is refused outright (mount_common), and this one has to be
\t\t * mountable from the kernel.  So apfs_mount() takes the device's path as its
\t\t * mount data and opens it itself.
\t\t */
\t\t.vfc_vfsflags = VFC_VFSGENERICARGS | VFC_VFS64BITREADY | VFC_VFSNATIVEXATTR,
\t\t.vfc_descptr = NULL,
\t\t.vfc_descsize = 0,
\t\t.vfc_sysctl = NULL
\t},
"""

OPV_EXTERN_BLOCK = """
extern const struct vnodeopv_desc apfs_vnodeop_opv_desc;
"""

OPV_ARRAY_BLOCK = """
\t&apfs_vnodeop_opv_desc,
"""


class Installer:
    def __init__(self, xnu_work: Path, check: bool):
        self.xnu = xnu_work
        self.check = check
        self.changes = []
        self.skipped = []

    # -- helpers ---------------------------------------------------------

    def _write(self, path: Path, text: str):
        if self.check:
            return
        path.write_text(text, encoding="utf-8", newline="")

    def _note(self, msg):
        self.changes.append(msg)

    def _skip(self, msg):
        self.skipped.append(msg)

    def edit(self, path: Path, label: str, mutator):
        """Apply mutator(text) -> new_text if label is absent; record result."""
        text = path.read_text(encoding="utf-8", errors="surrogateescape")
        if label in text:
            self._skip(f"{path.name}: already patched ({label})")
            return
        new_text = mutator(text)
        if new_text is None or new_text == text:
            raise SystemExit(f"error: {path}: anchor for {label!r} not found")
        self._write(path, new_text)
        self._note(f"{path}: {label}")

    # -- steps -----------------------------------------------------------

    def copy_sources(self):
        dest = self.xnu / "bsd" / "miscfs" / "apfs"
        if not VENDOR.is_dir():
            raise SystemExit(f"error: vendor tree not found: {VENDOR}")
        copied = unchanged = 0
        for src in sorted(p for p in VENDOR.rglob("*") if p.is_file()):
            rel = src.relative_to(VENDOR)
            dst = dest / rel
            data = src.read_bytes()
            if dst.is_file() and dst.read_bytes() == data:
                unchanged += 1
                continue
            if not self.check:
                dst.parent.mkdir(parents=True, exist_ok=True)
                dst.write_bytes(data)
            copied += 1
        self._note(f"{dest}: {copied} file(s) copied, {unchanged} already current")

    def patch_files(self):
        path = self.xnu / "bsd" / "conf" / "files"
        text = path.read_text(encoding="utf-8")
        if "bsd/miscfs/apfs/apfs_lib.c" in text:
            # Older runs wrote "optional apfs", which the kernel's config step never turned on: the
            # files are built unconditionally, like bsd/dev/wuji_ufs.c.
            upgraded = 0
            lines = text.splitlines(keepends=True)
            for index, line in enumerate(lines):
                if line.startswith("bsd/miscfs/apfs/") and "optional apfs" in line:
                    lines[index] = line.replace("optional apfs", "standard")
                    upgraded += 1
            if upgraded:
                self._write(path, "".join(lines))
                self._note(f"{path.name}: {upgraded} line(s) optional apfs -> standard")
            else:
                self._skip(f"{path.name}: apfs lines already present")
            return
        block = [
            "",
            "#",
            "# APFS (read-only Apple File System) -- added by patch-wuji-apfs.py",
            "#",
        ]
        for name in APFS_SOURCES:
            block.append(f"bsd/miscfs/apfs/{name}\t\tstandard")
        new_text = text
        if not new_text.endswith("\n"):
            new_text += "\n"
        new_text += "\n".join(block) + "\n"
        self._write(path, new_text)
        self._note(f"{path.name}: {len(APFS_SOURCES)} optional apfs lines")

    def patch_master(self):
        path = self.xnu / "config" / "MASTER"
        text = path.read_text(encoding="utf-8")
        if re.search(r"^[ \t]*options[ \t]+APFS\b", text, re.M):
            self._skip(f"{path.name}: options APFS already present")
            return
        anchor = re.search(
            r"^[ \t]*options[ \t]+MOCKFS\b.*\n", text, re.M
        )
        line = "options\t\tAPFS\t\t# Apple File System, read only\t# <apfs>\n"
        if anchor:
            new_text = text[: anchor.end()] + line + text[anchor.end():]
        else:
            new_text = text
            if not new_text.endswith("\n"):
                new_text += "\n"
            new_text += line
        self._write(path, new_text)
        self._note(f"{path.name}: options APFS")

    def patch_vfs_conf(self):
        path = self.xnu / "bsd" / "vfs" / "vfs_conf.c"

        # Earlier runs guarded the apfs blocks with "#if APFS", and the kernel's config step never
        # defined APFS (options APFS in config/MASTER reaches no object), so the filesystem was
        # never registered: the blocks are unconditional now.
        text = path.read_text(encoding="utf-8", errors="surrogateescape")
        if "#if APFS" in text or "#endif /* APFS */" in text:
            kept = [line for line in text.splitlines(keepends=True)
                    if line.strip() not in ("#if APFS", "#endif /* APFS */")]
            self._write(path, "".join(kept))
            self._note(f"{path.name}: removed #if APFS guards")

        def add_after(anchor, addition):
            def mut(text):
                idx = text.find(anchor)
                if idx < 0:
                    return None
                end = idx + len(anchor)
                return text[:end] + addition + text[end:]

            return mut

        def add_before(anchor, addition):
            def mut(text):
                idx = text.find(anchor)
                if idx < 0:
                    return None
                return text[:idx] + addition + text[idx:]

            return mut

        self.edit(
            path,
            "struct vfsops apfs_vfsops",
            add_after(
                "#if MOCKFS\n"
                "extern  struct vfsops mockfs_vfsops;\n"
                "extern  int mockfs_mountroot(mount_t, vnode_t, vfs_context_t);\n"
                "#endif /* MOCKFS */",
                VFS_EXTERN_BLOCK,
            ),
        )
        self.edit(
            path,
            "FT_APFS",
            add_after("\tFT_MOCKFS  = 0x6D6F636B", ",\n\tFT_APFS    = 0x61706673"),
        )
        self.edit(
            path,
            '.vfc_name = "apfs"',
            add_before(
                "#if MOCKFS\n"
                "\t/* If we are configured for it, mockfs should always be the last "
                "standard entry",
                VFSSTABLE_BLOCK,
            ),
        )
        self.edit(
            path,
            "extern const struct vnodeopv_desc apfs_vnodeop_opv_desc",
            add_after(
                "#if MOCKFS\n"
                "extern const struct vnodeopv_desc mockfs_vnodeop_opv_desc;\n"
                "#endif /* MOCKFS */",
                OPV_EXTERN_BLOCK,
            ),
        )
        self.edit(
            path,
            "&apfs_vnodeop_opv_desc",
            add_after(
                "#if MOCKFS\n" "\t&mockfs_vnodeop_opv_desc,\n" "#endif /* MOCKFS */",
                OPV_ARRAY_BLOCK,
            ),
        )

    def patch_makefile(self):
        path = self.xnu / "bsd" / "conf" / "Makefile.arm64"
        text = path.read_text(encoding="utf-8")
        if "apfs_deflate.o_CFLAGS_ADD" in text:
            self._skip(f"{path.name}: apfs_deflate CFLAGS already present")
            return
        idx = text.find(MAKEFILE_ANCHOR)
        if idx < 0:
            new_text = text
            if not new_text.endswith("\n"):
                new_text += "\n"
            new_text += MAKEFILE_ADD
        else:
            end = idx + len(MAKEFILE_ANCHOR)
            new_text = text[:end] + "\n" + MAKEFILE_ADD + text[end:]
        self._write(path, new_text)
        self._note(f"{path.name}: apfs_deflate.o_CFLAGS_ADD")

    def run(self):
        if not self.xnu.is_dir():
            raise SystemExit(f"error: XNU work tree not found: {self.xnu}")
        self.copy_sources()
        self.patch_files()
        self.patch_master()
        self.patch_vfs_conf()
        self.patch_makefile()

        mode = "would change" if self.check else "changed"
        print(f"xnu-work: {self.xnu}")
        for msg in self.changes:
            print(f"  [{mode}] {msg}")
        for msg in self.skipped:
            print(f"  [ok] {msg}")
        if not self.changes:
            print("  nothing to do (tree already installed)")
        return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument(
        "--xnu-work",
        default=None,
        help=f"XNU work tree (default: {DEFAULT_XNU_WORK})",
    )
    ap.add_argument("--check", action="store_true", help="report, do not write")
    args = ap.parse_args(argv)
    xnu_work = Path(args.xnu_work).expanduser() if args.xnu_work else DEFAULT_XNU_WORK
    return Installer(xnu_work, args.check).run()


if __name__ == "__main__":
    sys.exit(main())
