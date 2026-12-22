#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Build upgraded Wuji (Lenovo Legion Y700 SM8850 / Adreno 840v2) GPU Addon
# (45-patch Mesa Turnip Gen8 + metal2vulkan v2 bridge + 4-patch AdrenoMetal plugin)
# on a macOS host (e.g. Devin Apple Silicon VM) and stage NGPUADD2 output into
# WUJI_DIR/.cache/gpu-addon-<target>/wuji-gpu-addon.bin.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DEFAULT_WUJI_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
if [ -d "$(dirname "$DEFAULT_WUJI_DIR")/UniXNU-27" ]; then
  DEFAULT_UNIXNU_DIR="$(dirname "$DEFAULT_WUJI_DIR")/UniXNU-27"
else
  DEFAULT_UNIXNU_DIR="$(dirname "$DEFAULT_WUJI_DIR")/UniXNU"
fi

UNIXNU_DIR="${UNIXNU_DIR:-}"
WUJI_DIR="${WUJI_DIR:-$DEFAULT_WUJI_DIR}"
UNIXNU_REV="${UNIXNU_REV:-0ae5817064e64896e2bdb1b73ec5bbce6d7d68ff}"
TARGET="${TARGET:-ios27}"
PUBLISH="${PUBLISH:-1}"
PATCHES_ONLY="${PATCHES_ONLY:-0}"

usage() {
  cat <<EOF
Usage: $(basename "$0") [options] [UNIXNU_DIR [WUJI_DIR]]

Options:
  --unixnu-dir DIR    Path to UniXNU core checkout (default: $DEFAULT_UNIXNU_DIR)
  --wuji-dir DIR      Path to UniXNU-wuji checkout (default: $DEFAULT_WUJI_DIR)
  --unixnu-rev SHA    UniXNU commit SHA if auto-cloning (default: $UNIXNU_REV)
  --target TARGET     Build target: ios27 (default) or ios
  --no-publish        Omit --publish flag when calling make-gpu-addon.py
  --patches-only      Stage and validate all Mesa + AdrenoMetal patches, then exit
  -h, --help          Show this help text

Environment overrides: UNIXNU_DIR, WUJI_DIR, UNIXNU_REV, TARGET, PUBLISH, PATCHES_ONLY
EOF
}

POSITIONAL=()
while [ $# -gt 0 ]; do
  case "$1" in
    --unixnu-dir)   UNIXNU_DIR="$2"; shift 2 ;;
    --wuji-dir)     WUJI_DIR="$2"; shift 2 ;;
    --unixnu-rev)   UNIXNU_REV="$2"; shift 2 ;;
    --target)       TARGET="$2"; shift 2 ;;
    --no-publish)   PUBLISH=0; shift ;;
    --patches-only) PATCHES_ONLY=1; shift ;;
    -h|--help)      usage; exit 0 ;;
    --)             shift; POSITIONAL+=("$@"); break ;;
    -*)             echo "ERROR: unknown option: $1" >&2; usage >&2; exit 2 ;;
    *)              POSITIONAL+=("$1"); shift ;;
  esac
done

POS_COUNT="${POSITIONAL[@]+${#POSITIONAL[@]}}"
POS_COUNT="${POS_COUNT:-0}"
if [ "$POS_COUNT" -ge 1 ] && [ -z "$UNIXNU_DIR" ]; then
  UNIXNU_DIR="${POSITIONAL[0]}"
fi
if [ "$POS_COUNT" -ge 2 ]; then
  WUJI_DIR="${POSITIONAL[1]}"
fi
UNIXNU_DIR="${UNIXNU_DIR:-$DEFAULT_UNIXNU_DIR}"

if [ "$TARGET" != "ios27" ] && [ "$TARGET" != "ios" ]; then
  echo "ERROR: --target must be 'ios27' or 'ios' (got '$TARGET')" >&2
  exit 2
fi

WUJI_DIR="$(cd "$WUJI_DIR" && pwd)"

WUJI_MESA_PATCHES=(
  "wuji-a840-kgsl-chipid.patch"
  "wuji-01-gen8-submit-barriers.patch"
  "wuji-02-a8xx-tex-line-offset-bits.patch"
  "wuji-03-a840-ir3-fp16-and-preamble.patch"
  "wuji-04-a840-errata-and-fixes.patch"
  "wuji-05-a8xx-mutable-ubwc-and-cche-gate.patch"
  "wuji-06-a8xx-tile-cull-load-store-pred.patch"
  "wuji-07-darwin-async-bo-reap.patch"
  "wuji-08-bo-cache-and-coherent-writeback.patch"
)

WUJI_ADRENO_METAL_PATCHES=(
  "0001-wuji-ios27-copy-readable-direct.patch"
  "0002-wuji-shared-shader-cache-sandbox-and-no-mesa-threads.patch"
  "0003-wuji-ios27-triple-buffer-and-hdr-sdr-clamp.patch"
  "0004-wuji-ios27-no-sandbox-mig-spam.patch"
)

echo "=== Wuji Adreno 840 GPU Addon Build ==="
echo "  WUJI_DIR:     $WUJI_DIR"
echo "  UNIXNU_DIR:   $UNIXNU_DIR"
echo "  TARGET:       $TARGET"
echo "  PUBLISH:      $PUBLISH"
echo "  PATCHES_ONLY: $PATCHES_ONLY"

# Verify all Wuji patch inputs exist before mutating anything.
for p in "${WUJI_MESA_PATCHES[@]}"; do
  if [ ! -f "$WUJI_DIR/patches/mesa/$p" ]; then
    echo "ERROR: missing Mesa patch: $WUJI_DIR/patches/mesa/$p" >&2
    exit 1
  fi
done
for p in "${WUJI_ADRENO_METAL_PATCHES[@]}"; do
  if [ ! -f "$WUJI_DIR/patches/adreno-metal/$p" ]; then
    echo "ERROR: missing AdrenoMetal patch: $WUJI_DIR/patches/adreno-metal/$p" >&2
    exit 1
  fi
done

# 1. Bootstrap UniXNU core + required GPU submodules if UNIXNU_DIR does not yet exist.
if [ ! -e "$UNIXNU_DIR/.git" ]; then
  echo "=== [1/7] Bootstrapping UniXNU core @ $UNIXNU_REV into $UNIXNU_DIR ==="
  mkdir -p "$UNIXNU_DIR"
  git init "$UNIXNU_DIR"
  git -C "$UNIXNU_DIR" remote add origin https://github.com/UniXNU/UniXNU.git
  git -C "$UNIXNU_DIR" fetch --depth=1 origin "$UNIXNU_REV"
  git -C "$UNIXNU_DIR" checkout --detach FETCH_HEAD
  git -C "$UNIXNU_DIR" submodule update --init --depth=1 -- \
    drivers/Adreno740 drivers/AdrenoMetal drivers/GopFramebuffer kits/AdrenoPM4
else
  echo "=== [1/7] Using existing UniXNU checkout at $UNIXNU_DIR ($(git -C "$UNIXNU_DIR" rev-parse --short HEAD)) ==="
fi
UNIXNU_DIR="$(cd "$UNIXNU_DIR" && pwd)"

# 2. Stage Wuji Mesa patches, update adreno-compiler-inputs.json, checkout Mesa, apply & validate all 44 patches.
echo "=== [2/7] Staging & validating 36 UniXNU + ${#WUJI_MESA_PATCHES[@]} Wuji A840 Mesa patches ==="
for p in "${WUJI_MESA_PATCHES[@]}"; do
  cp "$WUJI_DIR/patches/mesa/$p" "$UNIXNU_DIR/patches/mesa/$p"
done

python3 - "$UNIXNU_DIR" "${WUJI_MESA_PATCHES[@]}" <<'PY'
import json
import subprocess
import sys
from pathlib import Path

root = Path(sys.argv[1]).resolve()
wuji_patches = [f'patches/mesa/{name}' for name in sys.argv[2:]]

sys.path.insert(0, str(root / 'scripts'))
from mesa_patch_identity import validate_recorded_patches

def ensure_checkout(path: Path, pin: dict, clean: bool) -> None:
    commit = pin['commit']
    repo = pin.get('mirror', pin['repository'])
    if (path / '.git').exists():
        head = subprocess.run(
            ['git', '-C', str(path), 'rev-parse', 'HEAD'],
            capture_output=True, text=True
        )
        if head.returncode == 0 and head.stdout.strip() == commit:
            if clean:
                subprocess.run(['git', '-C', str(path), 'reset', '--hard', 'HEAD'], check=True)
                subprocess.run(['git', '-C', str(path), 'clean', '-fdx', '-q'], check=True)
            return
    path.mkdir(parents=True, exist_ok=True)
    if not (path / '.git').exists():
        subprocess.run(['git', 'init', '-q', str(path)], check=True)
    subprocess.run(['git', '-C', str(path), 'fetch', '--depth=1', repo, commit], check=True)
    subprocess.run(['git', '-C', str(path), 'checkout', '-f', '--detach', 'FETCH_HEAD'], check=True)
    if clean:
        subprocess.run(['git', '-C', str(path), 'clean', '-fdx', '-q'], check=True)

# Ensure pinned metal2vulkan translator checkout exists (keep intact if already at exact pin).
m2v_pin = json.loads((root / 'scripts/data/gpu-metal-vulkan-inputs.json').read_text())['translator']
ensure_checkout(root / '.cache/gpu-reference/metal2vulkan', m2v_pin, clean=False)

# Idempotently record the exact ordered 8 Wuji Mesa patches after UniXNU's base patches.
pins_path = root / 'scripts/data/adreno-compiler-inputs.json'
pins = json.loads(pins_path.read_text())
base_patches = [p for p in pins['patches'] if not Path(p).name.startswith('wuji-')]
pins['patches'] = base_patches + wuji_patches
pins_path.write_text(json.dumps(pins, indent=2) + '\n')

mesa = root / '.cache/mesa-work'
ensure_checkout(mesa, pins['mesa'], clean=True)
for idx, patch in enumerate(pins['patches'], 1):
    patch_file = root / patch
    subprocess.run(['git', '-C', str(mesa), 'apply', '--check', str(patch_file)], check=True)
    subprocess.run(['git', '-C', str(mesa), 'apply', str(patch_file)], check=True)
validate_recorded_patches(root, mesa, pins)
print(f'PASS: ALL {len(pins["patches"])} MESA PATCHES APPLIED & VALIDATED (36 UniXNU + {len(wuji_patches)} Wuji A840)')
PY

# 3. Idempotently apply the 4 Wuji AdrenoMetal v2 frontend patches (leaves bridge/patches/* untouched).
echo "=== [3/7] Applying ${#WUJI_ADRENO_METAL_PATCHES[@]} Wuji AdrenoMetal v2 frontend patches ==="
AM_DIR="$UNIXNU_DIR/drivers/AdrenoMetal"
for p in "${WUJI_ADRENO_METAL_PATCHES[@]}"; do
  patch_path="$WUJI_DIR/patches/adreno-metal/$p"
  if git -C "$AM_DIR" apply --reverse --check "$patch_path" 2>/dev/null; then
    echo "  [already applied] $p"
  else
    git -C "$AM_DIR" apply --check "$patch_path"
    git -C "$AM_DIR" apply "$patch_path"
    echo "  [applied cleanly] $p"
  fi
done

# 4. Idempotently ensure -Wl,-fixup_chains in build-turnip-darwin.py and disable LLVM
# Machine Outliner in build-adreno-metal-bridge.py (keeps rust-pac-rewrite.py fail-closed).
echo "=== [4/7] Ensuring -Wl,-fixup_chains and bridge outliner flag ==="
python3 - "$UNIXNU_DIR/scripts/build-turnip-darwin.py" <<'PY'
import sys
from pathlib import Path

bp = Path(sys.argv[1])
bs = bp.read_text()
if '-Wl,-fixup_chains' in bs:
    print('  [already present] -Wl,-fixup_chains')
else:
    needle = "(k, flags) for k in ('c_args', 'cpp_args', 'objc_args', 'c_link_args', 'cpp_link_args',"
    repl = "(k, flags + (['-Wl,-fixup_chains'] if 'link_args' in k else [])) for k in ('c_args', 'cpp_args', 'objc_args', 'c_link_args', 'cpp_link_args',"
    assert needle in bs, 'build-turnip-darwin.py link_args line not found'
    bp.write_text(bs.replace(needle, repl, 1))
    print('  [patched] added -Wl,-fixup_chains to build-turnip-darwin.py')
PY

python3 - "$UNIXNU_DIR/scripts/build-adreno-metal-bridge.py" <<'PY'
import sys
from pathlib import Path

bp = Path(sys.argv[1])
bs = bp.read_text()
flag = '-C llvm-args=-enable-machine-outliner=never'
if flag in bs:
    print('  [already present] -enable-machine-outliner=never in build-adreno-metal-bridge.py')
else:
    needle = "if ARM64E:\n    env['RUSTC_BOOTSTRAP'] = '1'\n"
    inject = (
        "if ARM64E:\n"
        "    env['RUSTC_BOOTSTRAP'] = '1'\n"
        "# Disable LLVM Machine Outliner so arm64e Rust 1.98+ never emits _OUTLINED_FUNCTION_*\n"
        "# tail-jumps via callee-saved registers while keeping rust-pac-rewrite.py fail-closed.\n"
        "if '-enable-machine-outliner=never' not in env.get('RUSTFLAGS', ''):\n"
        "    env['RUSTFLAGS'] = (env.get('RUSTFLAGS', '') + ' -C llvm-args=-enable-machine-outliner=never').strip()\n"
    )
    assert needle in bs, 'build-adreno-metal-bridge.py ARM64E/RUSTC_BOOTSTRAP anchor not found'
    bp.write_text(bs.replace(needle, inject, 1))
    print('  [patched] injected -enable-machine-outliner=never into build-adreno-metal-bridge.py')
PY

if [ "$PATCHES_ONLY" = "1" ]; then
  echo "=== --patches-only complete: all $((36 + ${#WUJI_MESA_PATCHES[@]})) Mesa patches + ${#WUJI_ADRENO_METAL_PATCHES[@]} AdrenoMetal patches verified! ==="
  exit 0
fi

# 5. Verify macOS toolchain prerequisites & Mesa Python venv.
if [ "$(uname -s)" != "Darwin" ]; then
  echo "ERROR: building Mach-O arm64e iOS binaries requires macOS (Darwin); use --patches-only on Linux." >&2
  exit 1
fi

export PATH="/opt/homebrew/opt/llvm/bin:/opt/homebrew/opt/bison/bin:/opt/homebrew/bin:/usr/local/opt/llvm/bin:/usr/local/opt/bison/bin:${CARGO_HOME:-$HOME/.cargo}/bin:$PATH"

echo "=== [5/7] Checking macOS build tools & Mesa Python venv ==="
xcrun --sdk iphoneos --show-sdk-path
for tool in glslangValidator glslc spirv-val ninja llvm-as bison cargo rustup; do
  if ! command -v "$tool" >/dev/null 2>&1; then
    echo "ERROR: required tool '$tool' not found in PATH (brew install glslang shaderc spirv-tools bison llvm ninja; install rustup)" >&2
    exit 1
  fi
done

RUST_VER="$(python3 -c "import re, sys; s=open(sys.argv[1]).read(); m=re.search(r'\+([0-9]+\.[0-9]+\.[0-9]+)', s); print(m.group(1) if m else '1.98.0')" "$UNIXNU_DIR/scripts/build-adreno-metal-bridge.py")"
echo "  Required Rust toolchain: +$RUST_VER"
if ! rustup toolchain list | grep "^${RUST_VER}" >/dev/null; then
  if ! rustup toolchain install "$RUST_VER" --profile minimal --component rust-src; then
    echo "  Toolchain $RUST_VER not on rustup channel; linking stable sysroot as $RUST_VER"
    rustup toolchain install stable --profile minimal --component rust-src
    rustup toolchain link "$RUST_VER" "$(rustc +stable --print sysroot)"
  fi
fi
rustup component add --toolchain "$RUST_VER" rust-src >/dev/null 2>&1 || true
rustup target add --toolchain "$RUST_VER" aarch64-apple-ios >/dev/null 2>&1 || true

MESA_VENV="$UNIXNU_DIR/.cache/mesa-venv"
if [ ! -x "$MESA_VENV/bin/meson" ]; then
  echo "  Creating Mesa Python venv at $MESA_VENV ..."
  python3 -m venv "$MESA_VENV"
  "$MESA_VENV/bin/python" -m pip install --upgrade pip
  "$MESA_VENV/bin/python" -m pip install -r "$UNIXNU_DIR/scripts/requirements-adreno-compiler.txt"
fi

# 6. Build Turnip (libvulkan_freedreno.dylib) + verify mandatory A840 gates.
echo "=== [6/7] Building Turnip (Adreno 840 Gen8 + $((36 + ${#WUJI_MESA_PATCHES[@]})) patches) for --target $TARGET ==="
(
  cd "$UNIXNU_DIR"
  python3 scripts/build-turnip-darwin.py --target "$TARGET"
  TURNIP_LIB="build/mesa-tu-${TARGET}/src/freedreno/vulkan/libvulkan_freedreno.dylib"
  ls -lh "$TURNIP_LIB"
  # Avoid SIGPIPE under `set -o pipefail` (grep -q exits early while strings/otool/nm still writes)
  otool -l "$TURNIP_LIB" | grep -F 'cmd LC_DYLD_CHAINED_FIXUPS' >/dev/null
  TURNIP_STRS="$(mktemp)"
  TURNIP_SYMS="$(mktemp)"
  strings "$TURNIP_LIB" > "$TURNIP_STRS"
  nm -gU "$TURNIP_LIB" > "$TURNIP_SYMS"
  grep -Fq 'Adreno (TM) 840' "$TURNIP_STRS"
  grep -Fq 'wuji-a840-fp16-v1' "$TURNIP_STRS"
  grep -Fq '_vk_icdGetInstanceProcAddr' "$TURNIP_SYMS"
  grep -Fq '_tu_p3_opt_stats' "$TURNIP_SYMS"
  grep -Fq '_tu_p3_load_stats' "$TURNIP_SYMS"
  grep -Fq '_tu_darwin_bo_cache_trim' "$TURNIP_SYMS"
  rm -f "$TURNIP_STRS" "$TURNIP_SYMS"
  echo "PASS: Turnip post-build Mach-O + A840 symbol gates verified!"
)

# 7. Build metal2vulkan Rust bridge + AdrenoMetal plugin + pack NGPUADD2 wuji-gpu-addon.bin.
echo "=== [7/7] Building metal2vulkan bridge, AdrenoMetal plugin, and packing wuji-gpu-addon.bin ==="
OUT_DIR="$WUJI_DIR/.cache/gpu-addon-${TARGET}"
mkdir -p "$OUT_DIR"
TMP_ADDON="$OUT_DIR/.wuji-gpu-addon.bin.tmp.$$"
trap 'rm -f "$TMP_ADDON"' EXIT

(
  cd "$UNIXNU_DIR"
  # Disable LLVM Machine Outliner so arm64e Rust builds never emit _OUTLINED_FUNCTION_*
  # tail-jumps via callee-saved registers (e.g. `br x23`), keeping rust-pac-rewrite.py
  # strict FAIL-CLOSED PAC verification 100% intact and unrelaxed.
  RUSTFLAGS="${RUSTFLAGS:+$RUSTFLAGS }-C llvm-args=-enable-machine-outliner=never" \
    python3 scripts/build-adreno-metal-bridge.py --target "$TARGET"
  BRIDGE_META="$UNIXNU_DIR/build/adreno-metal-bridge/${TARGET}/libadreno_metal_bridge.a.json"
  # Pass NMB_PREBUILT_BRIDGE so build-adreno-metal-plugin.py verifies exact identity + sha256
  # and reuses the freshly compiled Rust bridge without a duplicate fat-LTO rebuild on a
  # patched drivers/AdrenoMetal/bridge/NativeMetalHostMapping.rs tree.
  NMB_PREBUILT_BRIDGE="$BRIDGE_META" \
    python3 scripts/build-adreno-metal-plugin.py --target "$TARGET" --no-replay

  if [ "$TARGET" = "ios27" ]; then
    PLUGIN_DIR="$UNIXNU_DIR/build/adreno-metal-plugin27"
  else
    PLUGIN_DIR="$UNIXNU_DIR/build/adreno-metal-plugin"
  fi

  PUB_ARGS=()
  if [ "$PUBLISH" = "1" ]; then
    PUB_ARGS+=(--publish)
  fi

  ADRENO_PLUGIN_DIR="$PLUGIN_DIR" \
    python3 scripts/make-gpu-addon.py ${PUB_ARGS[@]+"${PUB_ARGS[@]}"} "$TMP_ADDON"
  mv -f "$TMP_ADDON" "$OUT_DIR/wuji-gpu-addon.bin"
  cp "$PLUGIN_DIR/trust.json" "$OUT_DIR/trust.json"
  if [ -f "$PLUGIN_DIR/build-report.json" ]; then
    cp "$PLUGIN_DIR/build-report.json" "$OUT_DIR/build-report.json"
  fi

  python3 - "$UNIXNU_DIR" "$OUT_DIR" <<'PY'
import hashlib
import importlib.util
import sys
from pathlib import Path

root = Path(sys.argv[1]).resolve()
out_dir = Path(sys.argv[2]).resolve()
addon = out_dir / 'wuji-gpu-addon.bin'

sys.path.insert(0, str(root / 'scripts'))
spec = importlib.util.spec_from_file_location('bbr', root / 'scripts/build-boot-runtime.py')
bbr = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bbr)

work = root / 'build/wuji-cdhash-work'
work.mkdir(parents=True, exist_ok=True)
hashes = bbr.addon_hashes(addon, work)
(out_dir / 'cdhashes.txt').write_text('\n'.join(hashes) + '\n')

sha = hashlib.sha256(addon.read_bytes()).hexdigest()
(out_dir / 'SHA256SUMS').write_text(f'{sha}  wuji-gpu-addon.bin\n')

print('=== BUILD COMPLETE ===')
print(f'  Addon:     {addon}')
print(f'  Size:      {addon.stat().st_size} bytes')
print(f'  SHA-256:   {sha}')
print(f'  CDHashes ({len(hashes)}):')
for h in hashes:
    print(f'    {h}')
PY
)
