#!/usr/bin/env bash
# One-command remote verification harness for real RK3588 Ubuntu ARM64 hardware.
# Safely operates ONLY inside `~/hapsim-linux-test/` on the remote target.
#
# Usage:
#   bash linux/rk3588-remote-verify.sh [user@host] [remote_dir]
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
REMOTE="${1:-user@rk3588-host}"
RDIR="${2:-hapsim-linux-test}"

echo "=== Syncing hapsim Linux ARM64 tree to ${REMOTE}:~/${RDIR}/ ==="
ssh -o BatchMode=yes "${REMOTE}" "mkdir -p ~/${RDIR}/native/window ~/${RDIR}/prototypes/previewer ~/${RDIR}/polyfills/build"
rsync -az --delete --exclude='build/' --exclude='__pycache__/' --exclude='*.o' --exclude='*.dylib' \
  "${ROOT}/linux/" "${REMOTE}:~/${RDIR}/linux/"
rsync -az --delete --exclude='build/' --exclude='*.o' --exclude='*.dylib' \
  "${ROOT}/native/elf/" "${REMOTE}:~/${RDIR}/native/elf/"
rsync -az --delete --exclude='__pycache__/' \
  "${ROOT}/host/" "${REMOTE}:~/${RDIR}/host/"
rsync -az "${ROOT}/hapsim" "${REMOTE}:~/${RDIR}/hapsim"
rsync -az "${ROOT}/native/window/hapsim_window.h" "${REMOTE}:~/${RDIR}/native/window/"
rsync -az "${ROOT}/prototypes/previewer/engine_abi.h" "${REMOTE}:~/${RDIR}/prototypes/previewer/"
if [ -f "${ROOT}/polyfills/build/hapsim_polyfill.abc" ]; then
  rsync -az "${ROOT}/polyfills/build/hapsim_polyfill.abc" "${REMOTE}:~/${RDIR}/polyfills/build/"
fi
if [ -f "${ROOT}/polyfills/mock-config.json" ]; then
  rsync -az "${ROOT}/polyfills/mock-config.json" "${REMOTE}:~/${RDIR}/polyfills/"
fi

echo "=== Running native RK3588 ARM64 build, Mali EGL, ELF .so & serve verification ==="
ssh -o BatchMode=yes "${REMOTE}" "cd ~/${RDIR} && bash -s" <<'REMOTE_EOF'
set -euo pipefail
echo "--- [RK3588 1/5] Environment Detection ---"
bash linux/detect-env.sh

echo ""
echo "--- [RK3588 2/5] Standalone Linux ARM64 Runtime Build & Mali EGL Selftest ---"
bash linux/build-linux-runtime.sh --out work/runtime/linux-arm64

echo ""
echo "--- [RK3588 3/5] Native GCC Build & Execution of Real Commercial OHOS .so Loader ---"
make -C linux/native CC=gcc build/rk3588_elf_so_test
if [ -d test_samples/samples ]; then
  LD_LIBRARY_PATH="native/elf/build:linux/native/build" \
    ./linux/native/build/rk3588_elf_so_test test_samples/samples test_samples/pdd_so
else
  echo "[SKIP] test_samples/samples not synced"
fi

echo ""
echo "--- [RK3588 4/5] Native EngineABI CLI Selftest (with real ELF loader & polyfill.abc) ---"
LD_LIBRARY_PATH="linux/native/build:native/elf/build" \
  HAPSIM_RUNTIME_DIR="$PWD/work/runtime/linux-arm64" \
  HAPSIM_ELF_SO="$PWD/native/elf/build/libhapsim_elf.so" \
  HAPSIM_LINUX_DISPLAY_SO="$PWD/linux/native/build/libhapsim_linux_display.so" \
  HAPSIM_RAWSLOT_SO="$PWD/linux/native/build/librawslot.so" \
  HAPSIM_L1_SHIM_SO="$PWD/linux/native/build/libhapsim_ohos_l1_shim.so" \
  HAPSIM_POLYFILL_ABC="$PWD/work/runtime/linux-arm64/polyfills/hapsim_polyfill.abc" \
  ./linux/native/build/hapsim_linux_engine_cli

echo ""
echo "--- [RK3588 5/5] Full Verification Harness & ./hapsim serve E2E ---"
if [ -f test_samples/Calculator.hap ]; then
  bash linux/verify-linux-arm64.sh test_samples/Calculator.hap
else
  bash linux/verify-linux-arm64.sh
fi
REMOTE_EOF
