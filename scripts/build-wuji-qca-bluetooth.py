#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Fetch, prepare, and compile pinned UniXNU/QcaBluetooth for Wuji (arm64e iPadOS 27).

Zero proprietary firmware blobs in repository. Fetches or verifies pinned public
sources:
  - UniXNU/QcaBluetooth @ a47409377c4f150fa8a92e5c6199a1c9bb376e2b
  - Linux btqca.c / btqca.h (byte-identical SHA-256 verified by tools/prepare-linux.py)

Compiles qbt_core.c, qbt_linux.c, qbt_geni.c, qbt_transport.c (or qbt_tty.c on macOS),
and out/linux/btqca.c using XNU's recorded BSD compile command (kern_exec.o.json) so
Skywalk/kern_control/sysctl/lock headers match 24A446 ABI bit-for-bit.
Emits `OBJ <path>` lines and `libWujiQcaBluetooth.a` + `build-report.json`.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

QBT_REPO = "https://github.com/UniXNU/QcaBluetooth.git"
QBT_COMMIT = "a47409377c4f150fa8a92e5c6199a1c9bb376e2b"
DEFAULT_TRIPLE = "arm64e-apple-ios27.0"

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_CACHE_DIR = ROOT / ".cache/qca-bluetooth-wuji/QcaBluetooth"
DEFAULT_OUT_DIR = ROOT / "build/wuji-qca-bluetooth"


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def ensure_component(component: Path) -> Path:
    """Locate or clone pinned UniXNU/QcaBluetooth@a47409377c4f."""
    if (component / "include/qbt.h").is_file():
        if (component / ".git").exists():
            head = subprocess.run(
                ["git", "-C", str(component), "rev-parse", "HEAD"],
                capture_output=True, text=True, check=False,
            ).stdout.strip()
            if head == QBT_COMMIT:
                return component
        else:
            return component

    cache = DEFAULT_CACHE_DIR
    cache.parent.mkdir(parents=True, exist_ok=True)
    if (cache / ".git").exists():
        head = subprocess.run(
            ["git", "-C", str(cache), "rev-parse", "HEAD"],
            capture_output=True, text=True, check=False,
        ).stdout.strip()
        if head == QBT_COMMIT:
            return cache
        shutil.rmtree(cache)
    subprocess.run(["git", "clone", "--quiet", QBT_REPO, str(cache)], check=True)
    subprocess.run(["git", "-C", str(cache), "checkout", "--quiet", QBT_COMMIT], check=True)
    return cache


def load_bsd_compile_record(xnu_tree: Path) -> tuple[list[str], Path, str]:
    bsd_json = xnu_tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/kern_exec.o.json"
    if not bsd_json.is_file():
        raise SystemExit(f"Missing XNU BSD compile record: {bsd_json}")
    rec = json.loads(bsd_json.read_text().strip().rstrip(","))
    if isinstance(rec, list):
        rec = rec[0]
    return list(rec["arguments"]), Path(rec["directory"]), str(rec["file"])


def build_compile_cmd(base_args: list[str], orig_file: str, src: Path, obj: Path,
                      includes: list[Path]) -> list[str]:
    cmd: list[str] = []
    i = 0
    while i < len(base_args):
        v = base_args[i]
        if v == orig_file:
            cmd.append(str(src))
        elif v == "-o":
            cmd += ["-o", str(obj)]
            i += 1
        elif v in ("-MF", "-MT", "-MJ"):
            i += 1
        elif v == "-Xclang" and i + 1 < len(base_args) and base_args[i + 1].startswith("-W"):
            i += 1
        elif v.startswith("-O") and len(v) <= 5:
            pass
        elif not v.startswith("-W"):
            cmd.append(v)
        i += 1
    for d in includes:
        cmd += ["-I", str(d)]
    cmd += [
        "-Oz", "-mno-outline",
        "-mgeneral-regs-only",
        "-Wall", "-Wextra", "-Werror",
        "-Wno-unknown-warning-option",
        "-Wno-unused-parameter",
        "-Wno-sign-compare",
        "-Wno-unused-but-set-variable",
        "-Wno-unused-but-set-global",
        "-Wno-missing-field-initializers",
        "-Wno-missing-designated-field-initializers",
        "-Wno-deprecated-volatile",
        "-Wno-unused-function",
    ]
    return cmd


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--component", type=Path, default=None,
                        help="Existing UniXNU/QcaBluetooth checkout (falls back to drivers/QcaBluetooth or cache)")
    parser.add_argument("--xnu-tree", type=Path, default=ROOT,
                        help="UniXNU assembled build tree containing build/xnu/ios-obj/...")
    parser.add_argument("--output", type=Path, default=DEFAULT_OUT_DIR)
    parser.add_argument("--triple", default=DEFAULT_TRIPLE)
    parser.add_argument("--prepare-only", action="store_true",
                        help="Verify/stage QcaBluetooth + Linux btqca.c + headers without compiling")
    args = parser.parse_args()

    xnu_tree = args.xnu_tree.resolve()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)

    cand = args.component
    if cand is None:
        env_dir = os.environ.get("QCA_BLUETOOTH_DIR")
        if env_dir:
            cand = Path(env_dir)
        elif (xnu_tree / "drivers/QcaBluetooth/include/qbt.h").is_file():
            cand = xnu_tree / "drivers/QcaBluetooth"
        else:
            cand = DEFAULT_CACHE_DIR
    component = ensure_component(cand.resolve())

    subprocess.run([sys.executable, str(component / "tools/prepare-linux.py")], check=True)

    inc_out = out / "include"
    inc_out.mkdir(parents=True, exist_ok=True)
    for hdr in ("qbt.h", "qbt_geni.h", "qbt_transport.h"):
        shutil.copy2(component / "include" / hdr, inc_out / hdr)

    front = "src/qbt_tty.c" if os.environ.get("UNIXNU_XNU_TARGET") == "macosx" else "src/qbt_transport.c"
    sources = [
        component / "src/qbt_core.c",
        component / "src/qbt_linux.c",
        component / "src/qbt_geni.c",
        component / front,
        component / "out/linux/btqca.c",
    ]
    for s in sources:
        if not s.is_file():
            raise SystemExit(f"Missing QcaBluetooth source: {s}")

    if args.prepare_only:
        report = {
            "prepared": True,
            "commit": QBT_COMMIT,
            "component": str(component),
            "include_dir": str(inc_out),
            "sources": {s.name: sha256_file(s) for s in sources},
        }
        (out / "build-report.json").write_text(json.dumps(report, indent=2) + "\n")
        print(f"[wuji-qca-bluetooth] prepared {len(sources)} sources (commit={QBT_COMMIT[:12]})")
        return

    base_args, cwd, orig_file = load_bsd_compile_record(xnu_tree)
    includes = [
        component / "include",
        component / "src",
        component / "shim",
        component / "out/linux",
    ]

    objects: list[Path] = []
    for src in sources:
        obj = out / f"{src.stem}.o"
        cmd = build_compile_cmd(base_args, orig_file, src, obj, includes)
        res = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
        (out / f"{src.stem}.log").write_text(res.stdout + res.stderr)
        if res.returncode != 0:
            sys.stderr.write(res.stdout + res.stderr)
            raise SystemExit(f"compile failed: {src}")
        objects.append(obj)

    archive = out / "libWujiQcaBluetooth.a"
    archive.unlink(missing_ok=True)
    ar_cmd = ["xcrun", "ar"] if sys.platform == "darwin" else ["ar"]
    subprocess.run([*ar_cmd, "rcs", str(archive), *[str(o) for o in objects]], check=True)

    report = {
        "built": True,
        "triple": args.triple,
        "commit": QBT_COMMIT,
        "archive": str(archive),
        "archive_sha256": sha256_file(archive),
        "objects": {o.name: sha256_file(o) for o in objects},
    }
    (out / "build-report.json").write_text(json.dumps(report, indent=2) + "\n")
    for o in objects:
        print(f"OBJ {o}")
    print(f"ARCHIVE {archive}")


if __name__ == "__main__":
    main()
