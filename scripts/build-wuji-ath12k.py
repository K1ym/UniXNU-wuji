#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the Peach (WCN7860, 17cb:110e) Ath12kWifi kernel runtime archive for
Lenovo Legion Y700 Wuji (iPadOS 27.0.1 24A446, arm64e-apple-ios27.0).

Zero proprietary blobs in repository. Fetches pinned public sources:
  - UniXNU/Ath12kWifi @ 61c3fac122ccfdc54c4adc70eae93c545918928c
  - Linux v7.0.14      @ 458c6079fc1d41d564c37679c8ace02cd83ee817 (via fetch-sources.sh)
  - wpa_supplicant 2.12 (via fetch-sources.sh)

Applies all 10 verified WCN7860 (Peach, 17cb:110e) patches with strict assertion
guards, compiles ~125 arm64e kernel objects, namespaces internal globals with
`_nwk` via llvm-objcopy, and produces `libWujiAth12kPeach.a` + `build-report.json`.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys

ATH12K_REPO = "https://github.com/UniXNU/Ath12kWifi.git"
ATH12K_COMMIT = "61c3fac122ccfdc54c4adc70eae93c545918928c"
DEFAULT_TRIPLE = "arm64e-apple-ios27.0"

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_CACHE_DIR = ROOT / ".cache/ath12k-wuji/Ath12kWifi"
DEFAULT_OUT_DIR = ROOT / "build/wuji-ath12k"


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def detach_symlink(path: Path) -> None:
    """Replace a symlink into deps/linux with a writable local copy before patching."""
    if path.is_symlink():
        data = path.read_bytes()
        path.unlink()
        path.write_bytes(data)


def patch_once(path: Path, old: str, new: str, *, marker: str = "", count: int = 1, label: str = "") -> None:
    detach_symlink(path)
    text = path.read_text()
    if marker and marker in text:
        return
    if not marker and new in text:
        return
    actual = text.count(old)
    if actual != count:
        raise AssertionError(
            f"{path.name} [{label or 'patch'}]: expected {count} match(es), found {actual} for {old[:80]!r}"
        )
    path.write_text(text.replace(old, new, count))


def ensure_module_checkout(module_dir: Path) -> None:
    """Clone or verify pinned UniXNU/Ath12kWifi@61c3fac checkout."""
    module_dir.parent.mkdir(parents=True, exist_ok=True)
    if (module_dir / ".git").exists():
        head = subprocess.run(
            ["git", "-C", str(module_dir), "rev-parse", "HEAD"],
            capture_output=True,
            text=True,
            check=False,
        ).stdout.strip()
        if head == ATH12K_COMMIT:
            # Reset tracked source files to pristine pinned commit before re-applying patches
            subprocess.run(["git", "-C", str(module_dir), "checkout", "--", "."], check=True)
            return
        shutil.rmtree(module_dir)
    subprocess.run(["git", "clone", "--quiet", ATH12K_REPO, str(module_dir)], check=True)
    subprocess.run(["git", "-C", str(module_dir), "checkout", "--quiet", ATH12K_COMMIT], check=True)


def patch_fetch_sources_pinned_commit(module: Path) -> None:
    """Fix upstream fetch-sources.py when a locked branch (e.g. FreeBSD releng/15.1) advances."""
    fs = module / "tools/fetch-sources.py"
    txt = fs.read_text()
    old = (
        '    revision = git(directory, "rev-parse", "HEAD")\n'
        '    if revision != source["commit"]:\n'
        '        raise SystemExit(f"{name}: expected {source[\'commit\']}, found {revision}; preserve the existing checkout and select the locked source")\n'
    )
    new = (
        '    revision = git(directory, "rev-parse", "HEAD")\n'
        '    if revision != source["commit"] and not check_only:\n'
        '        subprocess.run(["git", "-C", str(directory), "fetch", "--depth", "1", "origin", source["commit"]], check=True)\n'
        '        subprocess.run(["git", "-C", str(directory), "checkout", "--quiet", source["commit"]], check=True)\n'
        '        revision = git(directory, "rev-parse", "HEAD")\n'
        '    if revision != source["commit"]:\n'
        '        raise SystemExit(f"{name}: expected {source[\'commit\']}, found {revision}; preserve the existing checkout and select the locked source")\n'
    )
    if "fetch\", \"--depth\", \"1\", \"origin\", source[\"commit\"]" not in txt:
        assert txt.count(old) == 1, "fetch-sources.py pinned commit anchor mismatch"
        fs.write_text(txt.replace(old, new, 1))


def apply_peach_patches(module: Path) -> list[str]:
    """Apply all 10 verified WCN7860 (Peach, 17cb:110e) patches with strict assertions."""
    applied: list[str] = []
    ath = module / "out/ath12k-src"
    mhi = module / "out/mhi-src"

    # 1. WCN7860 (17cb:110e) PCI ID + Peach GCC hot reset (0x1e40304) + external sleep clock
    patch_once(
        ath / "wifi7/pci.c",
        "#define QCC2072_DEVICE_ID\t\t0x1112\n",
        "#define QCC2072_DEVICE_ID\t\t0x1112\n#define WCN7860_DEVICE_ID\t\t0x110e\t/* Wuji Peach HW2.0 */\n",
        marker="WCN7860_DEVICE_ID",
        label="pci-id-def",
    )
    patch_once(
        ath / "wifi7/pci.c",
        "\t{ PCI_VDEVICE(QCOM, QCC2072_DEVICE_ID) },\n",
        "\t{ PCI_VDEVICE(QCOM, QCC2072_DEVICE_ID) },\n\t{ PCI_VDEVICE(QCOM, WCN7860_DEVICE_ID) },\n",
        marker="PCI_VDEVICE(QCOM, WCN7860_DEVICE_ID)",
        label="pci-id-table",
    )
    patch_once(
        ath / "wifi7/pci.c",
        "\tcase QCC2072_DEVICE_ID:\n\t\tab->id.bdf_search",
        "\tcase QCC2072_DEVICE_ID:\n\tcase WCN7860_DEVICE_ID:\n\t\tab->id.bdf_search",
        marker="case WCN7860_DEVICE_ID:",
        label="pci-probe-case",
    )
    patch_once(
        ath / "wifi7/hal_qcc2072.c",
        ".gcc_gcc_pcie_hot_rst = 0x1e65304,",
        ".gcc_gcc_pcie_hot_rst = 0x1e40304,\t/* Peach GCC @ 0x1e40000 */",
        marker="0x1e40304",
        label="peach-gcc-hot-rst",
    )
    hw_c = ath / "wifi7/hw.c"
    detach_symlink(hw_c)
    hw_txt = hw_c.read_text()
    qcc_idx = hw_txt.index('.name = "qcc2072 hw1.0"')
    if "/* wuji-peach-sleep-clk */" not in hw_txt:
        slp_old = ".internal_sleep_clock = true,"
        slp_idx = hw_txt.index(slp_old, qcc_idx)
        hw_txt = (
            hw_txt[:slp_idx]
            + ".internal_sleep_clock = false,\t/* wuji-peach-sleep-clk: external PMK8850 GPIO3 32kHz */"
            + hw_txt[slp_idx + len(slp_old):]
        )
    if "/* wuji-peach-qmi-bitmap */" not in hw_txt:
        bm_old = (
            ".qmi_cnss_feature_bitmap = BIT(CNSS_QDSS_CFG_MISS_V01) |\n"
            "\t\t\t\t\t   BIT(CNSS_PCIE_PERST_NO_PULL_V01) |\n"
            "\t\t\t\t\t   BIT(CNSS_AUX_UC_SUPPORT_V01),"
        )
        bm_idx = hw_txt.index(bm_old, qcc_idx)
        hw_txt = (
            hw_txt[:bm_idx]
            + ".qmi_cnss_feature_bitmap = BIT(CNSS_PCIE_PERST_NO_PULL_V01) |\n"
            + "\t\t\t\t\t   BIT(CNSS_AUX_UC_SUPPORT_V01),\t/* wuji-peach-qmi-bitmap */"
            + hw_txt[bm_idx + len(bm_old):]
        )
    hw_c.write_text(hw_txt)
    applied.append("1-wcn7860-hw20-pci-hal-hw")

    # 2. Preserve 512 B PCIe MRRS on 0x110e (skip 128 B WCN7850 clamp)
    patch_once(
        module / "src/nw_pci.c",
        '  { u32 ctl = 0; if (!nw_board->cfg_read(0x80000008, 2, &ctl)) { nw_board->cfg_write(0x80000008, 2, ctl & ~0x7000u); nw_board->cfg_read(0x80000008, 2, &sub_ctl_after); lx_log(6, "pci: device control %04x -> %04x", ctl, sub_ctl_after); } }',
        '  { u32 ctl = 0; if (!nw_board->cfg_read(0x80000008, 2, &ctl)) { if (nw_board->device_id != 0x110e) { nw_board->cfg_write(0x80000008, 2, ctl & ~0x7000u); nw_board->cfg_read(0x80000008, 2, &sub_ctl_after); } else { sub_ctl_after = ctl; } lx_log(6, "pci: device control %04x -> %04x", ctl, sub_ctl_after); } }',
        marker="device_id != 0x110e",
        label="peach-512b-mrrs",
    )
    applied.append("2-preserve-512b-mrrs")

    # 3. MHI synchronous disable flush + PCIe global reset posted-write flush
    patch_once(
        mhi / "pm.c",
        "\t/* Wait for shutdown to complete */\n\tflush_work(&mhi_cntrl->st_worker);\n",
        "\t/* Wait for shutdown to complete (lx_rt flush_work cancels; run inline) */\n"
        "\tif (cancel_work_sync(&mhi_cntrl->st_worker))\n"
        "\t\tmhi_cntrl->st_worker.func(&mhi_cntrl->st_worker);\n",
        marker="mhi_cntrl->st_worker.func(&mhi_cntrl->st_worker)",
        label="mhi-pm-flush-work",
    )
    patch_once(
        ath / "pci.c",
        "\tath12k_pci_write32(ab, PCIE_SOC_GLOBAL_RESET, val);",
        "\tath12k_pci_write32(ab, PCIE_SOC_GLOBAL_RESET, val);\n"
        "\t(void)ath12k_pci_read32(ab, PCIE_SOC_GLOBAL_RESET);",
        marker="ath12k_pci_read32(ab, PCIE_SOC_GLOBAL_RESET)",
        count=2,
        label="pci-global-reset-flush",
    )
    applied.append("3-mhi-flush-and-reset-readback")

    # 4. Peach GNG 2.0 QMI handshake: non-fatal aux_uc, omit forced TLV 0x33, respect !ag->mlo_capable
    patch_once(
        ath / "qmi.c",
        '\t\t\tath12k_warn(ab, "qmi failed to send aux_uc info req: %d\\n", ret);\n\t\t\treturn ret;\n',
        '\t\t\tath12k_warn(ab, "qmi failed to send aux_uc info req: %d (non-fatal on Peach)\\n", ret);\n\t\t\tret = 0;\n',
        marker="non-fatal on Peach",
        label="qmi-aux-uc-nonfatal",
    )
    patch_once(
        ath / "qmi.c",
        "\treq.nw_on_demand_mem_valid = 1;\n\treq.nw_on_demand_mem = 1;\n",
        "\t/* Peach cnss2 omits TLV 0x33 unless firmware explicitly advertises nw_on_demand_ddr */\n"
        "\tif (nw_on_demand_ddr) {\n\t\treq.nw_on_demand_mem_valid = 1;\n\t\treq.nw_on_demand_mem = 1;\n\t}\n",
        marker="if (nw_on_demand_ddr)",
        label="qmi-tlv33-gate",
    )
    patch_once(
        ath / "qmi.c",
        "\tif (!ab->qmi.num_radios || ab->qmi.num_radios == U8_MAX) {",
        '\tif (!ag->mlo_capable) {\n'
        '\t\tath12k_dbg(ab, ATH12K_DBG_QMI, "MLO disabled on Peach, skip QMI MLO cap\\n");\n'
        '\t\treturn 0;\n'
        '\t}\n\n'
        "\tif (!ab->qmi.num_radios || ab->qmi.num_radios == U8_MAX) {",
        marker="MLO disabled on Peach",
        label="qmi-mlo-respect",
    )
    applied.append("4-peach-qmi-handshake")

    # 5. OTP board_id dynamic BDF lookup (bdwlan.e<XX> -> bdwlan.elf fallback)
    patch_once(
        ath / "core.c",
        "\tbd_api = 1;\n\tret = ath12k_core_fetch_board_data_api_1(ab, bd, ATH12K_DEFAULT_BOARD_FILE);\n",
        "\tbd_api = 1;\n\t{\n"
        "\t\tchar peach_bdf[24];\n"
        "\t\tu32 bid = ab->qmi.target.board_id;\n"
        "\t\tif (bid == 0 || bid == 0xff)\n"
        '\t\t\tsnprintf(peach_bdf, sizeof(peach_bdf), "bdwlan.elf");\n'
        "\t\telse if (bid < 0xff)\n"
        '\t\t\tsnprintf(peach_bdf, sizeof(peach_bdf), "bdwlan.e%02x", bid);\n'
        "\t\telse\n"
        '\t\t\tsnprintf(peach_bdf, sizeof(peach_bdf), "bdwlan%02x.e%02x", (bid >> 8) & 0xff, bid & 0xff);\n'
        '\t\tath12k_info(ab, "peach board_id=0x%x -> %s\\n", bid, peach_bdf);\n'
        "\t\tif (!ath12k_core_fetch_board_data_api_1(ab, bd, peach_bdf) ||\n"
        '\t\t    !ath12k_core_fetch_board_data_api_1(ab, bd, "bdwlan.elf"))\n'
        "\t\t\tgoto success;\n"
        "\t}\n"
        "\tret = ath12k_core_fetch_board_data_api_1(ab, bd, ATH12K_DEFAULT_BOARD_FILE);\n",
        marker="peach_bdf",
        label="core-otp-bdf-lookup",
    )
    applied.append("5-otp-board-id-bdf")

    # 6. Disable MLO by default on Peach (avoids GNG 2.0 EAPOL 2/4 drop on MLO links)
    patch_once(
        ath / "core.c",
        "\tag->mlo_capable = true;\n",
        "\tag->mlo_capable = (ab->hw_rev != ATH12K_HW_QCC2072_HW10);\t/* wuji-peach-no-mlo */\n",
        marker="wuji-peach-no-mlo",
        label="core-disable-peach-mlo",
    )
    applied.append("6-disable-peach-mlo")

    # 7. Scan dwell tuning (35ms active / 110ms passive) + skip 6 GHz / DFS in unconstrained scans
    patch_once(
        ath / "wmi.c",
        "\targ->dwell_time_active = 50;\n\targ->dwell_time_active_2g = 0;\n\targ->dwell_time_passive = 150;",
        "\targ->dwell_time_active = 35;\n\targ->dwell_time_active_2g = 0;\n\targ->dwell_time_passive = 110;",
        marker="arg->dwell_time_active = 35;",
        label="wmi-scan-dwell",
    )
    patch_once(
        module / "src/nw_cfg80211_control.c",
        "    if (freq_bytes) continue;\n"
        "    for (unsigned i = 0; i < supported->n_channels; i++)\n"
        "      if (!(supported->channels[i].flags & (IEEE80211_CHAN_DISABLED | IEEE80211_CHAN_NO_20MHZ)))\n"
        "        request->req.channels[request->req.n_channels++] = &supported->channels[i];",
        "    if (freq_bytes) continue;\n"
        "    if (band == NL80211_BAND_6GHZ) continue;\n"
        "    for (unsigned i = 0; i < supported->n_channels; i++)\n"
        "      if (!(supported->channels[i].flags & (IEEE80211_CHAN_DISABLED | IEEE80211_CHAN_NO_20MHZ | IEEE80211_CHAN_RADAR)))\n"
        "        request->req.channels[request->req.n_channels++] = &supported->channels[i];",
        marker="band == NL80211_BAND_6GHZ",
        label="cfg80211-skip-6ghz-unconstrained",
    )
    applied.append("7-scan-dwell-and-skip-6ghz")

    # 8. Always bind deterministic board MAC (matches /arm-io/wlan + en0 LLADDR)
    patch_once(
        ath / "mac.c",
        "\t\tif (!is_valid_ether_addr(ar->mac_addr) ||\n"
        "\t\t    (!ar->mac_addr[0] && ar->mac_addr[1] == 0x03 && ar->mac_addr[2] == 0x7f)) {\n",
        "\t\t{\t/* wuji-always-board-mac: match en0 and /arm-io/wlan */\n",
        marker="wuji-always-board-mac",
        label="mac-always-board-mac",
    )
    applied.append("8-always-board-mac")

    # 9. GTK rekey fix + peer_id==0 reconnect fix + Tier-2 TX pool/queue tuning
    patch_once(
        module / "src/nw_cfg80211_control.c",
        "  assoc_request.crypto.control_port_no_encrypt = true;",
        "  assoc_request.crypto.control_port_no_encrypt = !wpa_versions;",
        marker="control_port_no_encrypt = !wpa_versions;",
        label="gtk-rekey-control-port",
    )
    patch_once(
        ath / "dp_peer.c",
        "\tif (!peer_id || peer_id >= ATH12K_DP_PEER_ID_INVALID)",
        "\tif (peer_id >= ATH12K_DP_PEER_ID_INVALID)",
        marker="if (peer_id >= ATH12K_DP_PEER_ID_INVALID)",
        label="dp-peer-allow-id0",
    )
    patch_once(
        ath / "dp_rx.c",
        "\tif (rxcb->peer_id)\n\t\tpeer = ath12k_dp_link_peer_find_by_peerid(dp_pdev, rxcb->peer_id);",
        "\tif (rxcb->peer_id != HAL_INVALID_PEERID)\n\t\tpeer = ath12k_dp_link_peer_find_by_peerid(dp_pdev, rxcb->peer_id);",
        marker="rxcb->peer_id != HAL_INVALID_PEERID",
        label="dp-rx-allow-id0",
    )
    patch_once(
        ath / "wifi7/dp_mon.c",
        "\t\tif (peer_id)\n\t\t\tppdu_info->peer_id = peer_id;",
        "\t\tif (peer_id != HAL_INVALID_PEERID)\n\t\t\tppdu_info->peer_id = peer_id;",
        marker="peer_id != HAL_INVALID_PEERID",
        label="dp-mon-allow-id0",
    )
    patch_once(
        module / "src/nw_wifi.c",
        "  nw_wifi_buffer_pool_configure(1024 * 1024);",
        "  nw_wifi_buffer_pool_configure(4 * 1024 * 1024);",
        marker="nw_wifi_buffer_pool_configure(4 * 1024 * 1024);",
        label="tx-4m-pool",
    )
    patch_once(
        module / "src/nw_wifi.c",
        "  static unsigned last_frames; nw_wifi_control_poll(); lx_pump(); nw_mainline_run(); wmi_stuck();",
        "  static unsigned last_frames; nw_wifi_control_poll(); nw_mainline_run(); lx_pump(); wmi_stuck();",
        marker="nw_wifi_control_poll(); nw_mainline_run(); lx_pump();",
        label="tx-step-order",
    )
    patch_once(
        module / "src/nw_mainline.c",
        "  if (stopping || status.state != NW_STA_UP || tx_count >= 256 || tx_bytes + length > 512 * 1024) {",
        "  if (stopping || status.state != NW_STA_UP || tx_count >= 1024 || tx_bytes + length > 2048 * 1024) {",
        marker="tx_count >= 1024",
        label="tx-queue-budget",
    )
    patch_once(
        module / "src/nw_mainline.c",
        "  for (unsigned budget = 0; budget < 64; budget++) {",
        "  for (unsigned budget = 0; budget < 128; budget++) {",
        marker="budget < 128",
        label="tx-burst-count",
    )
    patch_once(
        module / "src/nw_mainline.c",
        "    if (lx_now_ns() - started >= 2000000ULL) return;",
        "    if (lx_now_ns() - started >= 4000000ULL) return;",
        marker="4000000ULL",
        label="tx-burst-time",
    )
    patch_once(
        module / "shim/include/lx_os.h",
        "#define dma_unmap_single(d, h, n, dir) lx_dma_sync(d, h, n, dir)",
        "#define dma_unmap_single(d, h, n, dir) ((dir) == DMA_TO_DEVICE ? (void)0 : lx_dma_sync((d), (h), (n), (dir)))",
        marker="(dir) == DMA_TO_DEVICE ? (void)0",
        label="dma-unmap-tx-skip",
    )
    applied.append("9-gtk-rekey-peer0-tx-tuning")

    # 10. Kernel-only direct scan entry point `nw_wifi_direct_scan()` for Stage 2a (`wuji-wifi=2`)
    patch_once(
        module / "include/nw_abi.h",
        "int nw_wifi_scan(const uint8_t *ssid, size_t len);                       /* ssid may be NULL (all networks) */",
        "int nw_wifi_scan(const uint8_t *ssid, size_t len);                       /* ssid may be NULL (all networks) */\n"
        "int nw_wifi_direct_scan(void);                                           /* Stage 2a kernel-only scan (no supplicant) */",
        marker="int nw_wifi_direct_scan(void);",
        label="abi-direct-scan",
    )
    patch_once(
        module / "src/nw_cfg80211_control.h",
        "int nw_cfg80211_set_power(int enabled);",
        "int nw_cfg80211_set_power(int enabled);\nint nw_cfg80211_direct_scan(void);",
        marker="nw_cfg80211_direct_scan",
        label="ctl-h-direct-scan",
    )
    patch_once(
        module / "src/nw_cfg80211_control.c",
        "int nw_cfg80211_set_power(int enabled) {",
        "int nw_cfg80211_direct_scan(void) {\n"
        "  if (!primary || !primary->registered) return -ENODEV;\n"
        "  if (owner) return -EBUSY;\n"
        "  if (!radio_enabled) return -ERFKILL;\n"
        "  struct cfg80211_registered_device *rdev = wiphy_to_rdev(primary->ieee80211_ptr->wiphy);\n"
        "  rtnl_lock();\n"
        "  int result = dev_open(primary, NULL);\n"
        "  if (!result) {\n"
        "    wiphy_lock(&rdev->wiphy);\n"
        "    result = scan(rdev, NULL);\n"
        "    wiphy_unlock(&rdev->wiphy);\n"
        "  }\n"
        "  rtnl_unlock();\n"
        "  return result;\n"
        "}\n"
        "int nw_cfg80211_set_power(int enabled) {",
        marker="int nw_cfg80211_direct_scan(void)",
        label="ctl-c-direct-scan",
    )
    patch_once(
        module / "src/nw_mainline.c",
        "static bool scan_ack_pending;",
        "static bool scan_ack_pending;\nstatic bool direct_scan_pending;",
        marker="direct_scan_pending",
        label="ml-direct-scan-flag",
    )
    patch_once(
        module / "src/nw_mainline.c",
        "  memset(&radio, 0, sizeof(radio)); radio.enabled = true; scan_waiting = false; scan_deadline = 0;",
        "  memset(&radio, 0, sizeof(radio)); radio.enabled = true; scan_waiting = false; scan_deadline = 0; direct_scan_pending = false;",
        marker="direct_scan_pending = false;",
        label="ml-direct-scan-init",
    )
    patch_once(
        module / "src/nw_mainline.c",
        "int nw_wifi_scan(const u8 *ssid, size_t length) { return nw_wifi_scan_frequencies(ssid, length, NULL, 0); }",
        "int nw_wifi_scan(const u8 *ssid, size_t length) { return nw_wifi_scan_frequencies(ssid, length, NULL, 0); }\n"
        "int nw_wifi_direct_scan(void) {\n"
        "  lx_shared_spin_lock(&boundary_lock);\n"
        "  if (stopping || !radio.enabled) { lx_shared_spin_unlock(&boundary_lock); return -ENETDOWN; }\n"
        "  if (scan_waiting) { lx_shared_spin_unlock(&boundary_lock); return 0; }\n"
        "  direct_scan_pending = true; scan_waiting = true; scan_deadline = lx_now_ms() + 15000;\n"
        "  lx_shared_spin_unlock(&boundary_lock);\n"
        "  return 0;\n"
        "}",
        marker="int nw_wifi_direct_scan(void)",
        label="ml-direct-scan-fn",
    )
    patch_once(
        module / "src/nw_mainline.c",
        "  bool scan_ack = scan_ack_pending; scan_ack_pending = false;\n"
        "  pending = ui; bool power_changing = radio.pending; lx_shared_spin_unlock(&boundary_lock);\n"
        "  if (scan_ack && nw_events.scan_done) nw_events.scan_done();",
        "  bool scan_ack = scan_ack_pending; scan_ack_pending = false;\n"
        "  bool do_direct_scan = direct_scan_pending; direct_scan_pending = false;\n"
        "  pending = ui; bool power_changing = radio.pending; lx_shared_spin_unlock(&boundary_lock);\n"
        "  if (scan_ack && nw_events.scan_done) nw_events.scan_done();\n"
        "  if (do_direct_scan && !power_changing) {\n"
        "    int drc = nw_cfg80211_direct_scan();\n"
        "    if (drc < 0) {\n"
        "      lx_shared_spin_lock(&boundary_lock); scan_waiting = false; lx_shared_spin_unlock(&boundary_lock);\n"
        '      lx_log(4, "wifi: direct scan failed: %d", drc);\n'
        "    }\n"
        "  }",
        marker="do_direct_scan",
        label="ml-direct-scan-run",
    )
    applied.append("10-kernel-only-direct-scan")
    return applied


def find_llvm_tool(name: str) -> str:
    brew = shutil.which("brew")
    if brew:
        r = subprocess.run([brew, "--prefix", "llvm"], capture_output=True, text=True, check=False)
        if r.returncode == 0:
            cand = Path(r.stdout.strip()) / "bin" / name
            if cand.is_file():
                return str(cand)
    found = shutil.which(name)
    if found:
        return found
    raise SystemExit(f"required LLVM tool not found: {name}")


def compile_archive(module: Path, out: Path, triple: str, jobs_count: int) -> Path:
    out.mkdir(parents=True, exist_ok=True)
    raw = out / "raw"
    raw.mkdir(exist_ok=True)
    inc_out = out / "include"
    inc_out.mkdir(exist_ok=True)
    for h in ("nw_abi.h", "nw_control.h", "nw_control_endpoint.h"):
        shutil.copy2(module / "include" / h, inc_out / h)

    if shutil.which("xcrun"):
        clang = subprocess.check_output(["xcrun", "-f", "clang"], text=True).strip()
        ar_cmd = ["xcrun", "ar"]
    else:
        clang = shutil.which("clang") or ""
        ar_cmd = [find_llvm_tool("llvm-ar")]
    if not clang:
        raise SystemExit("clang not found")
    resource = subprocess.check_output([clang, "-print-resource-dir"], text=True).strip() + "/include"

    flags = [
        "-target", triple, "-mkernel", "-O2", "-g0", "-ffreestanding", "-fno-builtin",
        "-fno-common", "-fno-strict-aliasing", "-fwrapv", "-fno-stack-protector",
        "-Wno-incompatible-pointer-types", "-Wno-error", "-fno-delete-null-pointer-checks",
        "-mgeneral-regs-only", "-momit-leaf-frame-pointer", "-std=gnu11", "-w",
        f"-fmacro-prefix-map={module}=Ath12kWifi",
        "-DCONFIG_ATH12K_DEBUG", "-DCONFIG_CFG80211=1", "-DCONFIG_MAC80211=1",
        "-DCONFIG_MAC80211_STA_HASH_MAX_SIZE=0", '-DCONFIG_MAC80211_RC_DEFAULT=""',
        "-nostdinc", "-isystem", str(module / "shim/libc"), "-isystem", resource,
        "-include", "lx_pci.h",
        "-I", str(module / "shim/include"), "-I", str(module / "include"),
        "-I", str(module / "out/pinned"), "-I", str(module / "src"), "-I", str(module / "out"),
    ]
    trees = {
        "ath12k": ["-I", str(module / "out/ath12k-src"), "-I", str(module / "out/ath12k-src/wifi7")],
        "mhi": ["-I", str(module / "out/mhi-src")],
        "qmi": ["-I", str(module / "out/os-src")],
        "mac80211": ["-I", str(module / "out/mac80211")],
        "cfg80211": ["-I", str(module / "out/cfg80211")],
        "generated": ["-I", str(module / "out/cfg80211")],
        "crypto": ["-I", str(module / "shim/crypto"), "-I", str(module / "out/crypto")],
    }

    jobs: list[tuple[Path, Path, list[str]]] = []
    for line in (module / "tools/sources.txt").read_text().splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        tree, _, name = line.partition(":") if ":" in line else ("", "", line)
        if tree == "ath12k":
            src = module / "out/ath12k-src" / name
        elif tree == "mhi":
            src = module / "out/mhi-src" / name
        elif tree == "qmi":
            src = module / "out/os-src" / name
        elif tree in ("mac80211", "cfg80211", "crypto"):
            src = module / "out" / tree / name
        elif tree == "generated":
            src = module / "out" / name
        else:
            src = module / name
        prefix = "w7_" if "/wifi7/" in str(src) else (tree + "_" if tree else "")
        obj = out / f"{prefix}{src.stem}.o"
        extra = list(trees.get(tree, trees["ath12k"] if name.startswith("src/") else []))
        if name.startswith("src/nw_cfg80211_"):
            extra = list(trees["cfg80211"])
        if name == "src/nw_fils.c":
            extra = list(trees["mac80211"])
        if name == "src/nw_crypto_mac80211.c":
            extra = list(trees["crypto"]) + list(trees["mac80211"])
        if tree == "crypto" and name == "aes-siv.c":
            extra += ["-Daes_siv_encrypt=nw_aes_siv_encrypt", "-Daes_siv_decrypt=nw_aes_siv_decrypt"]
        jobs.append((src, obj, extra))

    def build_one(job: tuple[Path, Path, list[str]]) -> Path:
        src, obj, extra = job
        raw_obj = raw / obj.name
        dep_file = raw_obj.with_suffix(".d")
        id_file = raw_obj.with_suffix(".inputs.json")
        cmd = [clang, "-c", *extra, *flags, "-MD", "-MF", str(dep_file), str(src), "-o", str(raw_obj)]
        if raw_obj.exists() and id_file.exists():
            rec = json.loads(id_file.read_text())
            if (
                rec.get("schema") == 1
                and rec.get("command") == cmd
                and rec.get("object_sha256") == sha256_file(raw_obj)
                and all(
                    Path(p).is_file() and sha256_file(Path(p)) == digest
                    for p, digest in rec.get("dependencies", {}).items()
                )
            ):
                return raw_obj
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            sys.stderr.write(res.stderr)
            raise SystemExit(f"compile failed: {src}")
        hdrs = shlex.split(dep_file.read_text().replace("\\\n", "").partition(":")[2])
        id_file.write_text(
            json.dumps(
                {
                    "schema": 1,
                    "command": cmd,
                    "object_sha256": sha256_file(raw_obj),
                    "dependencies": {str(Path(p).absolute()): sha256_file(Path(p)) for p in hdrs},
                },
                sort_keys=True,
            )
            + "\n"
        )
        return raw_obj

    with ThreadPoolExecutor(max_workers=jobs_count) as pool:
        raw_objs = list(pool.map(build_one, jobs))

    keep = {
        "_nw_wifi_start", "_nw_wifi_step", "_nw_wifi_stop", "_nw_wifi_stats",
        "_nw_wifi_set_events", "_nw_wifi_scan", "_nw_wifi_scan_frequencies",
        "_nw_wifi_direct_scan",
        "_nw_wifi_bss_count", "_nw_wifi_bss_get", "_nw_wifi_connect", "_nw_wifi_disconnect",
        "_nw_wifi_tx", "_nw_wifi_tx_packet", "_nw_wifi_status_get", "_nw_wifi_where",
        "_nw_wifi_power", "_nw_wifi_link_state", "_nw_wifi_tx_reasons",
        "_nw_wifi_buffer_stats_get", "_nw_wifi_buffer_pool_configure", "_nw_wifi_buffer_pool_trim",
        "_nw_wifi_irq_mode", "_nw_wifi_irq_pending", "_nw_wifi_wait_ms", "_nw_wifi_poll",
        "_nw_wifi_control_transport_set", "_nw_wifi_control_attach", "_nw_wifi_control_detach",
        "_nw_wifi_control_receive", "_nw_wifi_control_writable", "_nw_wifi_control_stats_get",
        "_nw_wifi_set_platform",
    }

    llvm_nm = find_llvm_tool("llvm-nm")
    llvm_objcopy = find_llvm_tool("llvm-objcopy")
    names: set[str] = set()
    for ro in raw_objs:
        nm_out = subprocess.check_output([llvm_nm, "-g", "--defined-only", str(ro)], text=True)
        for line in nm_out.splitlines():
            parts = line.split()
            if len(parts) == 3 and parts[2] not in keep:
                names.add(parts[2])

    mapping = out / "rename.txt"
    mapping.write_text("".join(f"{n} _nwk{n}\n" for n in sorted(names)))

    objs = [o for _, o, _ in jobs]
    for o in objs:
        shutil.copyfile(raw / o.name, o)
        subprocess.run([llvm_objcopy, f"--redefine-syms={mapping}", str(o)], check=True)

    archive = out / "libWujiAth12kPeach.a"
    archive.unlink(missing_ok=True)
    subprocess.run([*ar_cmd, "rcs", str(archive), *[str(o) for o in objs]], check=True)

    report = {
        "runtime": "mainline-peach-17cb-110e",
        "triple": triple,
        "ath12kwifi_commit": ATH12K_COMMIT,
        "objects_count": len(objs),
        "archive": str(archive),
        "archive_bytes": archive.stat().st_size,
        "archive_sha256": sha256_file(archive),
        "source_identity": json.loads((module / "out/source-identity.json").read_text()),
    }
    (out / "build-report.json").write_text(json.dumps(report, indent=2) + "\n")
    for o in objs:
        print(f"OBJ {o}")
    print(f"ARCHIVE {archive}")
    return archive


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--module-dir", type=Path, default=DEFAULT_CACHE_DIR,
                        help="Path for pinned UniXNU/Ath12kWifi checkout")
    parser.add_argument("--output", type=Path, default=DEFAULT_OUT_DIR,
                        help="Output directory for objects and libWujiAth12kPeach.a")
    parser.add_argument("--triple", default=DEFAULT_TRIPLE)
    parser.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 4))
    parser.add_argument("--prepare-only", action="store_true",
                        help="Fetch pinned sources, run prepare.sh, apply all 10 Peach patches, and exit")
    args = parser.parse_args()

    module = args.module_dir.resolve()
    out = args.output.resolve()

    ensure_module_checkout(module)
    patch_fetch_sources_pinned_commit(module)
    subprocess.run(["bash", str(module / "tools/fetch-sources.sh")], check=True)
    subprocess.run(["bash", str(module / "tools/prepare.sh")], check=True)
    patches = apply_peach_patches(module)
    print(f"[wuji-ath12k] prepared & applied {len(patches)} Peach 17cb:110e patch groups: {', '.join(patches)}")

    if args.prepare_only:
        out.mkdir(parents=True, exist_ok=True)
        (out / "peach-patches.json").write_text(
            json.dumps({"ath12kwifi_commit": ATH12K_COMMIT, "patches": patches}, indent=2) + "\n"
        )
        return

    compile_archive(module, out, args.triple, args.jobs)


if __name__ == "__main__":
    main()
