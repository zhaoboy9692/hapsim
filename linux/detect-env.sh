#!/usr/bin/env bash
# Detect Linux ARM64 (RK3588 / Graviton / Docker) or macOS host capabilities for hapsim.
set -euo pipefail

OS="$(uname -s)"
ARCH="$(uname -m)"
KERNEL="$(uname -r)"
PAGE_SIZE="$(getconf PAGESIZE 2>/dev/null || python3 -c 'import resource; print(resource.getpagesize())')"

has_cmd() { command -v "$1" >/dev/null 2>&1; }

echo "=== hapsim Cross-Platform ARM64 Environment Detection ==="
echo "OS            : ${OS}"
echo "Arch          : ${ARCH}"
echo "Kernel        : ${KERNEL}"
echo "Page Size     : ${PAGE_SIZE} bytes"

if [ "${OS}" = "Linux" ]; then
  echo "--- Linux Hardware & Graphics ---"
  SOC="unknown"
  if [ -r /proc/device-tree/compatible ]; then
    SOC="$(tr '\0' ',' < /proc/device-tree/compatible)"
  fi
  echo "SoC/DT        : ${SOC}"
  echo "DRM Render    : $(ls /dev/dri/renderD* 2>/dev/null | tr '\n' ' ' || echo 'none')"
  echo "Mali Device   : $([ -e /dev/mali0 ] && echo '/dev/mali0 (present)' || echo 'none')"
  echo "Binder        : $(ls /dev/*binder* 2>/dev/null | tr '\n' ' ' || echo 'none')"
  echo "Ashmem        : $([ -e /dev/ashmem ] && echo '/dev/ashmem (present)' || echo 'absent (use memfd_create shim)')"
  echo "OHOS Params   : $([ -d /dev/__parameters__ ] && echo 'present' || echo 'absent (use user-space shim)')"
  echo "DISPLAY       : ${DISPLAY:-<unset>}"
  echo "WAYLAND       : ${WAYLAND_DISPLAY:-<unset>}"
  if has_cmd ldconfig; then
    echo "EGL/GLES/GBM  : $(ldconfig -p 2>/dev/null | grep -E 'libEGL\.so|libGLESv2\.so|libgbm\.so|libX11\.so' | awk '{print $1}' | sort -u | tr '\n' ' ')"
  fi
  if [ "${PAGE_SIZE}" = "4096" ]; then
    echo "ELF Mapping   : 4KB page -> zero-copy direct mmap for 96.4% of OHOS .so"
  else
    echo "ELF Mapping   : ${PAGE_SIZE}B page -> enable move_shared_data relocation fallback"
  fi
fi

echo "--- Container & Cross-Compile Toolchains ---"
CONTAINERS=""
for c in docker orb orbctl colima limactl podman nerdctl container; do
  if has_cmd "$c"; then
    CONTAINERS="${CONTAINERS}${c} "
  fi
done
echo "Container CLI : ${CONTAINERS:-none}"
if has_cmd docker; then
  docker info --format 'Docker Daemon : {{.Name}} ({{.OperatingSystem}} / {{.Architecture}})' 2>&1 || echo "Docker Daemon : unreachable"
fi
echo "Zig           : $(has_cmd zig && zig version || echo 'none')"
echo "Clang/GCC     : $(has_cmd clang && clang --version | head -n1 || echo 'no clang') | $(has_cmd gcc && gcc --version | head -n1 || echo 'no gcc')"
echo "Python3       : $(has_cmd python3 && python3 --version || echo 'none')"
echo "QEMU          : $(has_cmd qemu-system-aarch64 && qemu-system-aarch64 --version | head -n1 || echo 'none')"

if [ "${OS}" = "Darwin" ] && [ -z "${CONTAINERS}" ]; then
  echo "--- Recommendation ---"
  echo "No local Linux container engine detected on macOS."
  echo "  * Cross-compile & verify Linux ARM64 ELF binaries right now via Zig:"
  echo "      bash linux/build-arm64.sh --zig-cross"
  echo "  * For full Linux ARM64 container execution on Apple Silicon:"
  echo "      brew install colima docker docker-buildx && colima start --vm-type vz --cpu 4 --memory 8"
fi
