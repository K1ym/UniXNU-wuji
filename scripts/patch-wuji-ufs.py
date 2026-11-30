#!/usr/bin/env python3
"""Install the wuji UFS pinned-image block device into the XNU work tree.

Idempotent.  Same mechanism as scripts/patch-wuji-rd.py:

  bsd/dev/wuji_ufs.c            - the driver, from scripts/wuji_ufs.c.txt
  bsd/dev/wuji_ufs_extents.h    - baked extent table, from scripts/wuji_ufs_extents.h
  bsd/conf/files                   - one `standard` line
  iokit/bsddev/IOKitBSDInit.cpp    - handle rd=wujiufs0 in IOFindBSDRoot()
"""
import argparse
import hashlib
import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
SOURCES = [
    ("scripts/wuji_ufs.c.txt", "bsd/dev/wuji_ufs.c"),
    ("scripts/wuji_ufs_extents.h", "bsd/dev/wuji_ufs_extents.h"),
    ("scripts/wuji_verified_root.h", "bsd/dev/wuji_verified_root.h"),
    ("scripts/wuji_verified_root_data.h", "bsd/dev/wuji_verified_root_data.h"),
    ("scripts/wuji_verified_root_runtime.inc", "bsd/dev/wuji_verified_root_runtime.inc"),
    ("scripts/wuji_ufs_support.c", "bsd/dev/wuji_ufs_support.c"),
]
ORIGINALS = [
    ("include/verified_root.h", "bsd/dev/verified_root.h", "f2adaf66667c291123b850564a778db1618f96cd8d5b3c0122ac7d9c3882da9b"),
    ("src/verified_root.c", "bsd/dev/wuji_verified_root_core.c", "9f61a30277c28eec8d11b4ac088275389917894349bb18e2cf09f697eec1e1e3"),
    ("adapters/xnu_crypto.c", "bsd/dev/wuji_verified_root_crypto.c", "af24f73b42dbbd3d99d346fda62596bd2f6e525d7185d435a712b2b8a66d21b7"),
]
COMPILE_SOURCES = ["bsd/dev/wuji_ufs.c", "bsd/dev/wuji_ufs_support.c", "bsd/dev/wuji_verified_root_core.c",
                   "bsd/dev/wuji_verified_root_crypto.c"]

HOOK = """
	//
	//	WUJI: root on the pinned APFS image read through UFS (bsd/dev/wuji_ufs.c)
	//
	if (strcmp(rdBootVar, "wujiufs0") == 0) {
		extern int wuji_ufs_rootdev(dev_t *dev);
		int ufs_error = wuji_ufs_rootdev(root);
		if (ufs_error) {
			panic("IOFindBSDRoot: wuji UFS root unavailable: %d", ufs_error);
		}
		strlcpy(rootName, rdBootVar, rootNameSize);
		*oflags = 0;
		IOLog("BSD root: %s, major %d, minor %d\\n", rootName, major(*root), minor(*root));
		goto iofrootx;
	}

"""

ANCHOR = "//\tNow check if we are trying to root on a memory device"


def find_work_tree():
    # One selected board/profile, never whichever unrelated tree was touched last.
    work = REPO.parent / "UniXNU/out/wuji/ipados-17.7.11-21H461/wuji/tree/.cache/xnu-work"
    if not (work / "bsd/dev").is_dir():
        sys.exit("selected wuji xnu-work is missing; pass --work explicitly")
    return work


def install_sources(work, verified_root=None):
    verified_root = verified_root or REPO.parent / "UniXNU/kits/VerifiedRoot"
    payloads = [(target, (REPO / source).read_bytes()) for source, target in SOURCES]
    for source, target, digest in ORIGINALS:
        data = (verified_root / source).read_bytes()
        if hashlib.sha256(data).hexdigest() != digest:
            sys.exit(f"original VerifiedRoot source changed: {source}")
        payloads.append((target, data))
    # Validate all source hashes before modifying any generated file.
    for target, data in payloads:
        path = work / target
        if path.exists() and path.read_bytes() == data:
            print(f"unchanged: {target}")
            continue
        path.write_bytes(data)
        print(f"written: {target} ({len(data)} bytes)")


def install_conf_files(work):
    path = work / "bsd" / "conf" / "files"
    text = path.read_text()
    missing = []
    for source in COMPILE_SOURCES:
        matches = re.findall(r"^" + re.escape(source) + r"\s+standard$", text, re.M)
        if len(matches) > 1:
            sys.exit(f"duplicate compile registration: {source}")
        if not matches:
            missing.append(source + "\t\t\tstandard")
    if not missing:
        print("conf/files: all UFS verifier sources already registered")
        return
    match = re.search(r"^bsd/dev/memdev\.c\t\t\tstandard$", text, re.M)
    if not match:
        sys.exit("bsd/conf/files: memdev.c anchor not found")
    text = text[:match.end()] + "\n" + "\n".join(missing) + text[match.end():]
    path.write_text(text)
    print("conf/files: UFS verifier sources registered")


def install_hook(work):
    path = work / "iokit" / "bsddev" / "IOKitBSDInit.cpp"
    text = path.read_text()
    if "wuji_ufs_rootdev" in text:
        print("IOKitBSDInit.cpp already carries the UFS hook")
        return
    if ANCHOR not in text:
        sys.exit("IOKitBSDInit.cpp: memory-device anchor not found")
    text = text.replace(ANCHOR, HOOK.lstrip("\n") + ANCHOR, 1)
    path.write_text(text)
    print("IOKitBSDInit.cpp: rd=wujiufs0 hook added")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", type=Path)
    parser.add_argument("--verified-root", type=Path)
    args = parser.parse_args()
    work_tree = args.work or find_work_tree()
    print(f"work tree: {work_tree}")
    install_sources(work_tree, args.verified_root)
    install_conf_files(work_tree)
    install_hook(work_tree)
