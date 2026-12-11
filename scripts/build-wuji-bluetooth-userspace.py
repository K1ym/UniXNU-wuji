#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage signed native iPadOS 27 Bluetooth userland for Lenovo Legion Y700 Wuji.

Invoked by UniXNU-27/scripts/build-boot-runtime.py when `bluetooth_tool` is set
in board.toml [payload.runtime].

Builds & ad-hoc signs BlueTool, QcaBTType0.dylib, and patched 24A446 bluetoothd
from pinned UniXNU/QcaBluetooth @ a47409377c4f150fa8a92e5c6199a1c9bb376e2b.
Stages ZERO proprietary Bluetooth firmware blobs into the Data addon: Wuji loads
brhbtfw20.tlv + brhbtnv20.bXX strictly read-only from UFS LUN 4 `bluetooth_a`.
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

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_COMPONENT = ROOT / ".cache/qca-bluetooth-wuji/QcaBluetooth"

BLUETOOL_LAUNCHD_OVERRIDES = {
    "com.apple.BlueTool": {
        "UserName": "root",
        "EnableTransactions": True,
        "EnablePressuredExit": False,
        "ThrottleInterval": 3,
    }
}


def ensure_component(component: Path) -> Path:
    if (component / "tools/build-userland.py").is_file():
        return component
    cache = DEFAULT_COMPONENT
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


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("target", choices=("ios27", "macos27"))
    parser.add_argument("--os-root", type=Path, default=None,
                        help="Mounted OS image root containing usr/sbin/bluetoothd")
    parser.add_argument("--component", type=Path, default=None,
                        help="Resolved UniXNU/QcaBluetooth checkout")
    parser.add_argument("--dry-run-stage", action="store_true",
                        help="Stage directories/marker/report without compiling or codesigning (non-macOS CI)")
    args = parser.parse_args()

    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    (out / "report.json").unlink(missing_ok=True)

    userland = out / "userland"
    (userland / "bin").mkdir(parents=True, exist_ok=True)
    (userland / "lib").mkdir(parents=True, exist_ok=True)

    macos = args.target == "macos27"
    names = ("sbin", "lib") if macos else ("bluetooth-bin", "bluetooth-lib")

    if args.dry_run_stage:
        marker = {
            "dry_run": True,
            "target": args.target,
            "commit": QBT_COMMIT,
            "firmware_source": "ufs-lun4-bluetooth_a-fat12",
        }
        marker_path = userland / "bin/QcaBluetooth.runtime"
        marker_path.write_text(json.dumps(marker, sort_keys=True) + "\n")
        report = {
            "built": False,
            "dry_run": True,
            "target": args.target,
            "hardware_verified": False,
            "commit": QBT_COMMIT,
            # Zero firmware blobs staged into Data addon (Wuji loads from UFS LUN 4 bluetooth_a)
            "firmware_prefix": "",
            "directories": {
                names[0]: "userland/bin",
                names[1]: "userland/lib",
            },
            "files": {},
            "launchd_job_overrides": {} if macos else BLUETOOL_LAUNCHD_OVERRIDES,
            "runtime_marker_sha256": hashlib.sha256(marker_path.read_bytes()).hexdigest(),
        }
        (out / "report.json").write_text(json.dumps(report, indent=2) + "\n")
        print(f"[wuji-bluetooth-userspace] dry-run staged {out} (target={args.target}, firmware_prefix='')")
        return

    if args.os_root is None:
        parser.error("--os-root is required unless --dry-run-stage is passed")

    cand = args.component or Path(os.environ.get("QCA_BLUETOOTH_DIR", str(DEFAULT_COMPONENT)))
    component = ensure_component(cand.resolve())

    subprocess.run(
        [
            sys.executable,
            str(component / "tools/build-userland.py"),
            str(userland),
            "--bluetoothd", str(args.os_root / "usr/sbin/bluetoothd"),
            "--os", args.target,
        ],
        check=True,
    )

    report = json.loads((userland / "report.json").read_text())
    # Strictly zero firmware directories in Data addon; Wuji reads LUN 4 bluetooth_a FAT12.
    report["firmware_prefix"] = ""
    report["directories"] = {
        names[0]: "userland/bin",
        names[1]: "userland/lib",
    }
    if not macos and not report.get("launchd_job_overrides"):
        report["launchd_job_overrides"] = BLUETOOL_LAUNCHD_OVERRIDES

    # Unique upper-layer marker verified by XNU 0017-wuji-bluetooth-xnu.patch before /usr/sbin mount.
    marker = {
        "native_input_sha256": report["native_input_sha256"],
        "files": {name: item["sha256"] for name, item in report["files"].items()},
    }
    marker_path = userland / "bin/QcaBluetooth.runtime"
    marker_path.write_text(json.dumps(marker, sort_keys=True) + "\n")
    report["runtime_marker_sha256"] = hashlib.sha256(marker_path.read_bytes()).hexdigest()

    (out / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"[wuji-bluetooth-userspace] staged {out} (target={args.target}, firmware_prefix='')")


if __name__ == "__main__":
    main()
