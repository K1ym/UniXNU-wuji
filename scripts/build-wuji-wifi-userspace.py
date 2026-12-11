#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage the native Wuji Wi-Fi userspace daemon (unixnu-wpa_supplicant 2.12),
wpa_supplicant.conf, and launchd job plist for the iPadOS 27 Data addon.

Zero proprietary firmware blobs are staged: Wuji loads all WCN7860 (Peach)
firmware strictly read-only from UFS LUN 4 `modem_a/image/peach/` at runtime,
so `report.json` emits `"firmware_prefix": ""` (honored by UniXNU-27's
`scripts/build-boot-runtime.py`).

Usage:
  build-wuji-wifi-userspace.py <output_dir> <ios27|macos27> [--component <dir>] [--dry-run-stage]
"""
import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
ATH12K_REPO = "https://github.com/UniXNU/Ath12kWifi.git"
ATH12K_COMMIT = "61c3fac122ccfdc54c4adc70eae93c545918928c"
DEFAULT_COMPONENT = ROOT / ".cache/ath12k-wuji/Ath12kWifi"


def ensure_component(component: Path) -> None:
    if (component / "tools/build-supplicant.py").is_file() and (component / "deps/wpa_supplicant-2.12").is_dir():
        return
    if not (component / "tools/build-supplicant.py").is_file():
        component.parent.mkdir(parents=True, exist_ok=True)
        if component.exists():
            shutil.rmtree(component)
        subprocess.run(["git", "clone", "--quiet", ATH12K_REPO, str(component)], check=True)
        subprocess.run(["git", "-C", str(component), "checkout", "--quiet", ATH12K_COMMIT], check=True)
    fs = component / "tools/fetch-sources.py"
    txt = fs.read_text()
    old = (
        '    revision = git(directory, "rev-parse", "HEAD")\n'
        '    if revision != source["commit"]:\n'
        '        raise SystemExit(f"{name}: expected {source[\'commit\']}, found {revision}; preserve the existing checkout and select the locked source")\n'
    )
    if 'fetch", "--depth", "1", "origin", source["commit"]' not in txt and old in txt:
        new = (
            '    revision = git(directory, "rev-parse", "HEAD")\n'
            '    if revision != source["commit"] and not check_only:\n'
            '        subprocess.run(["git", "-C", str(directory), "fetch", "--depth", "1", "origin", source["commit"]], check=True)\n'
            '        subprocess.run(["git", "-C", str(directory), "checkout", "--quiet", source["commit"]], check=True)\n'
            '        revision = git(directory, "rev-parse", "HEAD")\n'
            '    if revision != source["commit"]:\n'
            '        raise SystemExit(f"{name}: expected {source[\'commit\']}, found {revision}; preserve the existing checkout and select the locked source")\n'
        )
        fs.write_text(txt.replace(old, new, 1))
    subprocess.run(["bash", str(component / "tools/fetch-sources.sh")], check=True)


def write_config_and_plist(out: Path, macos: bool) -> None:
    for sub in ("bin", "etc/wifi", "daemons"):
        (out / sub).mkdir(parents=True, exist_ok=True)

    (out / "etc/wifi/wpa_supplicant.conf").write_text(
        "# Wuji WCN7860: networks arrive over org.unixnu.wifi.control from iPadOS wifid.\n"
        "ap_scan=1\n"
    )

    job = {
        "Label": "org.unixnu.wifi.supplicant",
        "ProgramArguments": [
            "/private/var/ngpu/bin/unixnu-wpa_supplicant" if macos else "/usr/libexec/unixnu-wpa_supplicant",
            "-Dsheng",
            "-ien0",
            "-c/private/var/ngpu/etc/wifi/wpa_supplicant.conf",
            "-q",
            "-s",
        ],
        "RunAtLoad": True,
        "KeepAlive": True,
        "ThrottleInterval": 3,
        "UserName": "root",
        "Umask": 0o77,
        "ProcessType": "Interactive",
    }
    (out / "daemons/org.unixnu.wifi.supplicant.plist").write_bytes(plistlib.dumps(job))


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("target", choices=("ios27", "macos27"))
    parser.add_argument("--component", type=Path, default=DEFAULT_COMPONENT,
                        help="Path to pinned UniXNU/Ath12kWifi checkout")
    parser.add_argument("--dry-run-stage", action="store_true",
                        help="Stage conf/plist/report without compiling or codesigning (for non-macOS CI checks)")
    args = parser.parse_args()

    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    (out / "report.json").unlink(missing_ok=True)
    macos = args.target == "macos27"
    supplicant_target = "macos" if macos else "ios"

    write_config_and_plist(out, macos)

    cdhash = ""
    supplicant_report: dict = {}
    if not args.dry_run_stage:
        component = args.component.resolve()
        ensure_component(component)
        subprocess.run(
            [sys.executable, str(component / "tools/build-supplicant.py"), "--target", supplicant_target],
            check=True,
        )
        binary = out / "bin/unixnu-wpa_supplicant"
        shutil.copy2(component / f"out/wpa-{supplicant_target}/bin/wpa_supplicant", binary)
        binary.chmod(0o755)

        entitlements = out / "entitlements.plist"
        entitlements.write_bytes(
            plistlib.dumps({} if macos else {"com.apple.private.security.no-container": True})
        )
        subprocess.run(
            [
                "codesign", "--force", "--sign", "-", "--pagesize", "4096",
                "--identifier", "org.unixnu.wifi.supplicant",
                "--entitlements", str(entitlements), str(binary),
            ],
            check=True,
        )
        subprocess.run(["codesign", "--verify", "--strict", str(binary)], check=True)
        detail = subprocess.run(
            ["codesign", "--display", "--verbose=4", str(binary)],
            check=True, capture_output=True, text=True,
        ).stderr
        match = re.search(r"^CDHash=([0-9a-f]{40})$", detail, re.M)
        if not match:
            raise SystemExit("signed unixnu-wpa_supplicant has no CDHash")
        cdhash = match.group(1)
        rep_path = component / f"out/wpa-{supplicant_target}/report.json"
        if rep_path.is_file():
            supplicant_report = json.loads(rep_path.read_text())

    files = [
        path
        for sub in ("bin", "etc/wifi", "daemons")
        for path in sorted((out / sub).rglob("*"))
        if path.is_file()
    ]
    report = {
        "built": not args.dry_run_stage,
        "target": args.target,
        "cdhash": cdhash,
        "hardware_verified": False,
        # Empty firmware_prefix tells UniXNU-27 build-boot-runtime.py NOT to pack
        # any proprietary firmware into Data addon (Wuji loads from UFS LUN 4 modem_a).
        "firmware_prefix": "",
        "daemons_prefix": "Library/LaunchDaemons" if macos else "daemons",
        "files": {
            str(p.relative_to(out)): hashlib.sha256(p.read_bytes()).hexdigest()
            for p in files
        },
        "supplicant": supplicant_report,
    }
    (out / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"[wuji-wifi-userspace] staged {out} (target={args.target}, firmware_prefix='', cdhash={cdhash or 'dry-run'})")


if __name__ == "__main__":
    main()
