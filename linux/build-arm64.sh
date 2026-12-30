#!/usr/bin/env bash
# Build hapsim for Linux ARM64 (and optional cross-platform components):
#   - On native Linux ARM64 (RK3588 / Graviton / container): compiles native/elf + linux/native natively
#   - With Docker/Buildx: builds multi-stage linux/arm64 container image (`linux/Dockerfile.arm64`)
#   - On macOS ARM64 without Docker (with Zig): cross-compiles linux/native & native/elf to real aarch64-linux-gnu ELFs
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MODE="auto"
IMAGE_TAG="hapsim:arm64"
EXTRA_DOCKER_ARGS=()

while [ $# -gt 0 ]; do
  case "$1" in
    --native)     MODE="native"; shift ;;
    --docker)     MODE="docker"; shift ;;
    --zig-cross)  MODE="zig"; shift ;;
    --tag)        IMAGE_TAG="$2"; shift 2 ;;
    --)           shift; EXTRA_DOCKER_ARGS+=("$@"); break ;;
    -h|--help)
      echo "Usage: $0 [--native|--docker|--zig-cross] [--tag IMAGE] [-- <docker build args>]"
      exit 0 ;;
    *)
      EXTRA_DOCKER_ARGS+=("$1"); shift ;;
  esac
done

OS="$(uname -s)"
ARCH="$(uname -m)"

if [ "${MODE}" = "auto" ]; then
  if [ "${OS}" = "Linux" ] && [ "${ARCH}" = "aarch64" ]; then
    MODE="native"
  elif command -v docker >/dev/null 2>&1 && docker info >/dev/null 2>&1; then
    MODE="docker"
  elif command -v zig >/dev/null 2>&1; then
    MODE="zig"
  else
    echo "error: need native aarch64 Linux, running Docker daemon, or Zig for cross-compilation" >&2
    exit 1
  fi
fi

echo "[hapsim-linux-build] mode=${MODE} host=${OS}/${ARCH} root=${ROOT}"

case "${MODE}" in
  native)
    if [ -f "${ROOT}/native/elf/shim_linux.c" ]; then
      echo "[hapsim-linux-build] Building native/elf for Linux ARM64..."
      make -C "${ROOT}/native/elf" UNAME_S=Linux CC="${CC:-gcc}" AR="${AR:-ar}" clean lib
    fi
    make -C "${ROOT}/linux/native" CC="${CC:-gcc}" clean all test
    ;;

  docker)
    if docker buildx version >/dev/null 2>&1; then
      docker buildx build --platform linux/arm64 --load \
        -f "${ROOT}/linux/Dockerfile.arm64" \
        -t "${IMAGE_TAG}" \
        "${EXTRA_DOCKER_ARGS[@]}" \
        "${ROOT}"
    else
      DOCKER_DEFAULT_PLATFORM=linux/arm64 docker build \
        -f "${ROOT}/linux/Dockerfile.arm64" \
        -t "${IMAGE_TAG}" \
        "${EXTRA_DOCKER_ARGS[@]}" \
        "${ROOT}"
    fi
    echo "[hapsim-linux-build] Built image: ${IMAGE_TAG}"
    ;;

  zig)
    ZIG_CC="zig cc -target aarch64-linux-gnu.2.36"
    echo "[hapsim-linux-build] Cross-compiling linux/native with: ${ZIG_CC}"
    make -C "${ROOT}/linux/native" CC="${ZIG_CC}" clean all
    echo "[hapsim-linux-build] Cross-compiled artifacts:"
    file "${ROOT}/linux/native/build/libhapsim_linux_display.so" \
         "${ROOT}/linux/native/build/librawslot.so" \
         "${ROOT}/linux/native/build/libhapsim_ohos_l1_shim.so" \
         "${ROOT}/linux/native/build/libhapsim_linux_engine.so" \
         "${ROOT}/linux/native/build/hapsim_linux_selftest" \
         "${ROOT}/linux/native/build/hapsim_linux_engine_cli"
    ;;
esac
