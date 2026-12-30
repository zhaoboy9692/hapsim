#!/usr/bin/env bash
# Standalone Linux ARM64 self-contained runtime builder & packager (`work/runtime/linux-arm64/`).
#
# Assembles a standalone Linux ARM64 runtime directory without any proprietary IDE,
# closed-source SDK, or proprietary HMS mock binaries:
#   1. Native Linux ARM64 OHOS ELF loader (`libhapsim_elf.so`, `libohos_elf.so`)
#   2. Native Linux ARM64 Display/EGL/SHM/EngineABI/L1-shim (`linux/native/build/*`)
#   3. Hardware Mali-G610 / Panfrost or Mesa EGL/GLESv3 configuration (`render-env.sh`)
#   4. Open-source CJK fonts (`fontconfig.json`), system ICU data discovery, and
#      standalone open-source `polyfills/build/hapsim_polyfill.abc` + `mock-config.json`
#   5. Optional L2 OpenHarmony open-source engine integration (`--with-l2-dir <dir>`)
#
# Usage:
#   bash linux/build-linux-runtime.sh [--out work/runtime/linux-arm64] [--pack out.tar.gz] [--status]
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT_DIR="${ROOT}/work/runtime/linux-arm64"
PACK_FILE=""
L2_DIR=""
STATUS_ONLY=0
SKIP_BUILD=0

while [ $# -gt 0 ]; do
  case "$1" in
    --out)         OUT_DIR="$2"; shift 2 ;;
    --pack)        PACK_FILE="$2"; shift 2 ;;
    --with-l2-dir) L2_DIR="$2"; shift 2 ;;
    --status)      STATUS_ONLY=1; shift ;;
    --skip-build)  SKIP_BUILD=1; shift ;;
    -h|--help)
      sed -n '2,15p' "$0"
      exit 0 ;;
    *)
      echo "Unknown option: $1" >&2; exit 2 ;;
  esac
done

if [ "${STATUS_ONLY}" = "1" ]; then
  if [ -f "${OUT_DIR}/runtime-manifest.json" ]; then
    cat "${OUT_DIR}/runtime-manifest.json"
    exit 0
  else
    echo "No Linux ARM64 runtime manifest at ${OUT_DIR}/runtime-manifest.json"
    exit 1
  fi
fi

OS="$(uname -s)"
ARCH="$(uname -m)"
mkdir -p "${OUT_DIR}/lib" "${OUT_DIR}/bin" "${OUT_DIR}/fonts" "${OUT_DIR}/polyfills"

# 1. Build native Linux ARM64 binaries (native gcc on aarch64 Linux, or Zig cross on macOS)
if [ "${SKIP_BUILD}" != "1" ]; then
  if [ "${OS}" = "Linux" ] && [ "${ARCH}" = "aarch64" ]; then
    echo "[hapsim-runtime-linux] Native build on Linux ARM64..."
    make -C "${ROOT}/native/elf" UNAME_S=Linux CC="${CC:-gcc}" AR="${AR:-ar}" \
      LDFLAGS="-lpthread -ldl -lm -Wl,--no-undefined" clean lib
    make -C "${ROOT}/linux/native" CC="${CC:-gcc}" clean all test
    ELF_SO="${ROOT}/native/elf/build/libhapsim_elf.so"
  elif command -v zig >/dev/null 2>&1; then
    echo "[hapsim-runtime-linux] Zig cross-compile for aarch64-linux-gnu.2.36..."
    TMP_ELF="$(mktemp -d /tmp/hapsim-rt-elf.XXXXXX)"
    trap 'rm -rf "${TMP_ELF}"' EXIT
    make -C "${ROOT}/native/elf" UNAME_S=Linux CC="zig cc -target aarch64-linux-gnu.2.36" AR="zig ar" \
      LDFLAGS="-lpthread -ldl -lm -Wl,--no-undefined" BUILD_DIR="${TMP_ELF}" lib
    make -C "${ROOT}/linux/native" CC="zig cc -target aarch64-linux-gnu.2.36" clean all
    ELF_SO="${TMP_ELF}/libhapsim_elf.so"
  else
    echo "error: need Linux aarch64 host or Zig to build Linux ARM64 runtime" >&2
    exit 1
  fi

  cp -f "${ELF_SO}" "${OUT_DIR}/lib/libhapsim_elf.so"
  ln -sf libhapsim_elf.so "${OUT_DIR}/lib/libohos_elf.so"
  for f in libhapsim_linux_display.so librawslot.so libhapsim_ohos_l1_shim.so libhapsim_linux_engine.so; do
    cp -f "${ROOT}/linux/native/build/${f}" "${OUT_DIR}/lib/${f}"
  done
  for f in hapsim_linux_selftest hapsim_linux_engine_cli; do
    cp -f "${ROOT}/linux/native/build/${f}" "${OUT_DIR}/bin/${f}"
    chmod +x "${OUT_DIR}/bin/${f}"
  done
fi

# 2. Copy standalone open-source Polyfills (zero proprietary HMS assets)
POLY_ABC="${ROOT}/polyfills/build/hapsim_polyfill.abc"
POLY_CFG="${ROOT}/polyfills/mock-config.json"
if [ -f "${POLY_ABC}" ]; then
  cp -f "${POLY_ABC}" "${OUT_DIR}/polyfills/hapsim_polyfill.abc"
  ln -sf polyfills/hapsim_polyfill.abc "${OUT_DIR}/hapsim_polyfill.abc"
fi
if [ -f "${POLY_CFG}" ]; then
  cp -f "${POLY_CFG}" "${OUT_DIR}/polyfills/mock-config.json"
fi

# 3. Optional L2 OpenHarmony open-source engine libs (ace_engine + ets_runtime + ability_simulator)
L2_PRESENT=0
if [ -n "${L2_DIR}" ] && [ -d "${L2_DIR}" ]; then
  cp -a "${L2_DIR}/." "${OUT_DIR}/lib/"
  L2_PRESENT=1
fi

# 4. Probe host Mali/Mesa EGL/GLES, open-source fonts, and system ICU data (Linux only)
GPU_MODE="cpu-raster"
EGL_LIB=""
GLES_LIB=""
GBM_LIB=""
if [ "${OS}" = "Linux" ]; then
  if [ -e /dev/mali0 ] && [ -e /usr/lib/aarch64-linux-gnu/mali/libEGL.so ]; then
    GPU_MODE="egl-gbm-mali"
    EGL_LIB="/usr/lib/aarch64-linux-gnu/mali/libEGL.so"
    GLES_LIB="/usr/lib/aarch64-linux-gnu/mali/libGLESv2.so"
    GBM_LIB="/usr/lib/aarch64-linux-gnu/mali/libgbm.so"
  elif [ -e /dev/dri/renderD128 ] && ldconfig -p 2>/dev/null | grep -q 'libgbm\.so'; then
    GPU_MODE="egl-gbm"
    EGL_LIB="$(ldconfig -p | awk '/libEGL\.so\.1/{print $NF; exit}')"
    GLES_LIB="$(ldconfig -p | awk '/libGLESv2\.so\.2/{print $NF; exit}')"
    GBM_LIB="$(ldconfig -p | awk '/libgbm\.so\.1/{print $NF; exit}')"
  elif ldconfig -p 2>/dev/null | grep -q 'libEGL\.so'; then
    GPU_MODE="egl-surfaceless"
    EGL_LIB="$(ldconfig -p | awk '/libEGL\.so\.1/{print $NF; exit}')"
    GLES_LIB="$(ldconfig -p | awk '/libGLESv2\.so\.2/{print $NF; exit}')"
  fi

  # Symlink open-source system fonts if present
  for fp in \
    /usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc \
    /usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc \
    /usr/share/fonts/truetype/dejavu/DejaVuSans.ttf \
    /usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf; do
    if [ -f "${fp}" ]; then
      ln -sf "${fp}" "${OUT_DIR}/fonts/$(basename "${fp}")"
    fi
  done
fi

# 5. Generate open-source fontconfig.json & render-env.sh
cat > "${OUT_DIR}/fontconfig.json" <<'EOF'
{
  "fontdir": ["./fonts", "/usr/share/fonts/opentype/noto", "/usr/share/fonts/truetype/dejavu"],
  "generic": [
    { "family": "HarmonyOS-Sans", "alias": ["Noto Sans CJK SC", "DejaVu Sans", "Liberation Sans"] },
    { "family": "sans-serif",     "alias": ["Noto Sans CJK SC", "DejaVu Sans", "Liberation Sans"] }
  ]
}
EOF

cat > "${OUT_DIR}/render-env.sh" <<EOF
# Source this file on Linux ARM64 before running hapsim
export HAPSIM_RUNTIME_DIR="${OUT_DIR}"
export HAPSIM_ELF_SO="${OUT_DIR}/lib/libhapsim_elf.so"
export HAPSIM_LINUX_DISPLAY_SO="${OUT_DIR}/lib/libhapsim_linux_display.so"
export HAPSIM_RAWSLOT_SO="${OUT_DIR}/lib/librawslot.so"
export HAPSIM_L1_SHIM_SO="${OUT_DIR}/lib/libhapsim_ohos_l1_shim.so"
export HAPSIM_POLYFILL_ABC="${OUT_DIR}/polyfills/hapsim_polyfill.abc"
export SSL_CERT_FILE="/etc/ssl/certs/ca-certificates.crt"
export SSL_CERT_DIR="/etc/ssl/certs"
export HAPSIM_RENDER_BACKEND="${GPU_MODE}"
$([ "${GPU_MODE}" = "egl-surfaceless" ] && echo 'export EGL_PLATFORM="surfaceless"' || echo 'export EGL_PLATFORM="gbm"')
EOF

# 6. Write runtime-manifest.json
python3 - "${OUT_DIR}" "${OS}" "${ARCH}" "${GPU_MODE}" "${EGL_LIB}" "${GLES_LIB}" "${GBM_LIB}" "${L2_PRESENT}" <<'PY'
import json, os, sys, time
out_dir, host_os, arch, gpu_mode, egl, gles, gbm, l2 = sys.argv[1:9]
libs = sorted(os.listdir(os.path.join(out_dir, "lib")))
bins = sorted(os.listdir(os.path.join(out_dir, "bin")))
fonts = sorted(os.listdir(os.path.join(out_dir, "fonts")))
poly_abc = os.path.join(out_dir, "polyfills", "hapsim_polyfill.abc")
manifest = {
    "schema": "hapsim-runtime-linux-arm64-v1",
    "standalone_no_deveco": True,
    "built_on": f"{host_os}/{arch}",
    "timestamp_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
    "gpu_mode": gpu_mode,
    "graphics_libs": {"egl": egl, "glesv2": gles, "gbm": gbm},
    "l2_openharmony_engine_present": bool(int(l2)),
    "polyfill_abc_bytes": os.path.getsize(poly_abc) if os.path.isfile(poly_abc) else 0,
    "libs": libs,
    "bins": bins,
    "fonts": fonts,
}
mp = os.path.join(out_dir, "runtime-manifest.json")
with open(mp, "w") as f:
    json.dump(manifest, f, indent=2)
    f.write("\n")
print(f"[PASS] Standalone Linux ARM64 runtime assembled -> {out_dir}")
print(f"       libs={len(libs)}, bins={len(bins)}, gpu_mode={gpu_mode}, polyfill_abc={manifest['polyfill_abc_bytes']}B, no_deveco=True")
PY

if [ -n "${PACK_FILE}" ]; then
  mkdir -p "$(dirname "$(realpath -m "${PACK_FILE}" 2>/dev/null || echo "${PACK_FILE}")")"
  tar -czf "${PACK_FILE}" -C "$(dirname "${OUT_DIR}")" "$(basename "${OUT_DIR}")"
  echo "[PASS] Packed standalone runtime -> ${PACK_FILE} ($(du -h "${PACK_FILE}" | awk '{print $1}'))"
fi
