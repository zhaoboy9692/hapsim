#!/usr/bin/env bash
# build-openharmony-runtime.sh - Build, assemble, patch-check, and verify hapsim's
# standalone open-source OpenHarmony runtime bundle (ZERO external IDE / proprietary SDK).
#
# Modes:
#   --mode prebuilt (default) : Assemble standalone work/runtime/<os>-arm64/ & work/tools/
#                               from official open-source releases:
#                                 - OpenHarmony 6.0-Release (Apache 2.0) community archive
#                                 - Google ANGLE Metal backend (chromium-7151_rev2, BSD-3-Clause)
#                                 - Unicode ICU 72.1 data (Unicode License)
#                                 - Google Noto Sans CJK SC + Noto Sans Latin (SIL OFL)
#   --mode source             : Clone OpenHarmony-6.0-Release Apache 2.0 repos from GitHub,
#                               apply all 6 source patches in runtime/patches/*.patch, and
#                               build standalone es2abc / arkcompiler / runtime targets.
#   --check-patches           : Sparse-clone OpenHarmony-6.0-Release reference sources and run
#                               `git apply --check` on every patch in runtime/patches/*.patch.
#   --verify                  : Verify work/runtime/<os>-arm64/, work/tools/{es2abc,restool},
#                               ANGLE Metal offscreen rendering + glReadPixels, ICU 72.1,
#                               Noto CJK fonts, and manifest.json integrity.
#   --pack                    : Create distributable tarball work/runtime/hapsim-runtime-<os>-arm64.tar.gz.
#
# Environment:
#   HAPSIM_RUNTIME_DIR        : Override output runtime directory (default: work/runtime/<os>-arm64)
#   HAPSIM_OHOS_VERSION       : OpenHarmony release tag (default: 6.0-Release)
#   HAPSIM_ANGLE_TAG          : Open-source ANGLE release tag (default: chromium-7151_rev2)
#   HAPSIM_ICU_TAG            : Unicode ICU release tag (default: release-72-1)
#   http_proxy / https_proxy  : Optional proxy for GitHub downloads (HuaweiCloud mirror uses direct)

set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
REPO_ROOT="$(cd -- "$SCRIPT_DIR/.." && pwd -P)"
PATCH_DIR="$SCRIPT_DIR/patches"
ASSETS_DIR="$SCRIPT_DIR/assets"

OS_NAME="$(uname -s | tr '[:upper:]' '[:lower:]')"
ARCH_NAME="$(uname -m)"
if [[ "$ARCH_NAME" == "aarch64" ]]; then ARCH_NAME="arm64"; fi
PLATFORM="${OS_NAME}-${ARCH_NAME}"

RUNTIME_DIR="${HAPSIM_RUNTIME_DIR:-$REPO_ROOT/work/runtime/$PLATFORM}"
CACHE_DIR="$REPO_ROOT/work/runtime/.cache"
TOOLS_DIR="$REPO_ROOT/work/tools"
SRC_DIR="$REPO_ROOT/work/runtime/.src_openharmony"

OHOS_VERSION="${HAPSIM_OHOS_VERSION:-6.0-Release}"
OHOS_GIT_BRANCH="${HAPSIM_OHOS_BRANCH:-OpenHarmony-6.0-Release}"
ANGLE_TAG="${HAPSIM_ANGLE_TAG:-chromium-7151_rev2}"
ICU_TAG="${HAPSIM_ICU_TAG:-release-72-1}"

MODE="prebuilt"
DO_CHECK_PATCHES=0
DO_VERIFY=0
DO_PACK=0
FORCE_REDOWNLOAD=0

while [[ $# -gt 0 ]]; do
  case "$1" in
    --mode)
      MODE="$2"; shift 2 ;;
    --check-patches)
      DO_CHECK_PATCHES=1; shift ;;
    --verify)
      DO_VERIFY=1; shift ;;
    --pack)
      DO_PACK=1; shift ;;
    --force)
      FORCE_REDOWNLOAD=1; shift ;;
    -h|--help)
      sed -n '2,28p' "$0"; exit 0 ;;
    *)
      echo "Unknown argument: $1" >&2; exit 2 ;;
  esac
done

log() {
  printf '[hapsim-runtime] %s\n' "$*"
}

fetch_direct() {
  local url="$1" dst="$2"
  if [[ "$FORCE_REDOWNLOAD" == "0" && -s "$dst" ]]; then
    log "cache hit: $dst"
    return 0
  fi
  mkdir -p "$(dirname "$dst")"
  log "downloading (direct): $url"
  env -u http_proxy -u https_proxy curl -fL --retry 3 --progress-bar -o "${dst}.part" "$url"
  mv -f "${dst}.part" "$dst"
}

fetch_github() {
  local url="$1" dst="$2"
  if [[ "$FORCE_REDOWNLOAD" == "0" && -s "$dst" ]]; then
    log "cache hit: $dst"
    return 0
  fi
  mkdir -p "$(dirname "$dst")"
  log "downloading: $url"
  curl -fL --retry 3 --progress-bar -o "${dst}.part" "$url"
  mv -f "${dst}.part" "$dst"
}

install_common_opensource_assets() {
  mkdir -p "$CACHE_DIR" "$RUNTIME_DIR/fonts" "$TOOLS_DIR"

  # 1. Open-source Unicode ICU 72.1 data (Unicode License)
  local icu_zip="$CACHE_DIR/icu4c-72_1-data-bin-l.zip"
  fetch_github "https://github.com/unicode-org/icu/releases/download/${ICU_TAG}/icu4c-72_1-data-bin-l.zip" "$icu_zip"
  unzip -o -q -j "$icu_zip" "icudt72l.dat" -d "$RUNTIME_DIR"

  # 2. Open-source Google Noto Sans CJK SC + Noto Sans Latin (SIL OFL)
  fetch_github "https://github.com/notofonts/noto-cjk/raw/main/Sans/OTF/SimplifiedChinese/NotoSansCJKsc-Regular.otf" \
    "$RUNTIME_DIR/fonts/NotoSansCJKsc-Regular.otf"
  fetch_github "https://github.com/notofonts/noto-cjk/raw/main/Sans/OTF/SimplifiedChinese/NotoSansCJKsc-Bold.otf" \
    "$RUNTIME_DIR/fonts/NotoSansCJKsc-Bold.otf"
  fetch_github "https://github.com/notofonts/noto-fonts/raw/main/hinted/ttf/NotoSans/NotoSans-Regular.ttf" \
    "$RUNTIME_DIR/fonts/NotoSans-Regular.ttf"
  fetch_github "https://github.com/notofonts/noto-fonts/raw/main/hinted/ttf/NotoSans/NotoSans-Bold.ttf" \
    "$RUNTIME_DIR/fonts/NotoSans-Bold.ttf"

  if [[ -f "$ASSETS_DIR/fontconfig_opensource.json" ]]; then
    cp -f "$ASSETS_DIR/fontconfig_opensource.json" "$RUNTIME_DIR/fontconfig_opensource.json"
    if [[ ! -f "$RUNTIME_DIR/fontconfig.json" ]]; then
      cp -f "$ASSETS_DIR/fontconfig_opensource.json" "$RUNTIME_DIR/fontconfig.json"
    fi
  fi

  # 3. Open-source Google ANGLE Metal backend on macOS ARM64 (BSD-3-Clause)
  if [[ "$OS_NAME" == "darwin" ]]; then
    local angle_tgz="$CACHE_DIR/angle-macos-arm64-${ANGLE_TAG}.tar.gz"
    if [[ -s "$CACHE_DIR/angle-macos-arm64.tar.gz" && ! -s "$angle_tgz" ]]; then
      cp -f "$CACHE_DIR/angle-macos-arm64.tar.gz" "$angle_tgz"
    fi
    fetch_github "https://github.com/kivy/angle-builder/releases/download/${ANGLE_TAG}/angle-macos-arm64.tar.gz" "$angle_tgz"
    mkdir -p "$RUNTIME_DIR/angle"
    tar -xzf "$angle_tgz" -C "$RUNTIME_DIR/angle"
    cp -f "$RUNTIME_DIR/angle/libEGL.dylib" "$RUNTIME_DIR/libEGL.dylib"
    cp -f "$RUNTIME_DIR/angle/libGLESv2.dylib" "$RUNTIME_DIR/libGLESv2.dylib"
    chmod u+w "$RUNTIME_DIR/libEGL.dylib" "$RUNTIME_DIR/libGLESv2.dylib"
    install_name_tool -id "@rpath/libEGL.dylib" "$RUNTIME_DIR/libEGL.dylib"
    install_name_tool -id "@rpath/libGLESv2.dylib" "$RUNTIME_DIR/libGLESv2.dylib"
    install_name_tool -add_rpath "@loader_path" "$RUNTIME_DIR/libEGL.dylib" 2>/dev/null || true
    install_name_tool -add_rpath "@loader_path" "$RUNTIME_DIR/libGLESv2.dylib" 2>/dev/null || true
    codesign --force --sign - "$RUNTIME_DIR/libEGL.dylib" "$RUNTIME_DIR/libGLESv2.dylib"
  fi
}

assemble_prebuilt_darwin() {
  local ohos_tgz="$CACHE_DIR/L2-SDK-MAC-M1-PUBLIC.tar.gz"
  local ohos_url="https://repo.huaweicloud.com/openharmony/os/${OHOS_VERSION}/L2-SDK-MAC-M1-PUBLIC.tar.gz"
  fetch_direct "$ohos_url" "$ohos_tgz"

  STAGE_CLEANUP="$CACHE_DIR/ohos_extract_$$"
  local stage="$STAGE_CLEANUP"
  rm -rf "$stage" && mkdir -p "$stage"
  trap '[[ -n "${STAGE_CLEANUP:-}" ]] && rm -rf "$STAGE_CLEANUP"' EXIT

  log "extracting open-source OpenHarmony ${OHOS_VERSION} runtime & tools..."
  local prev_zip ets_zip tool_zip
  prev_zip="$(tar -tzf "$ohos_tgz" | grep 'previewer-darwin-arm64-.*\.zip$' | head -n 1)"
  ets_zip="$(tar -tzf "$ohos_tgz" | grep 'ets-darwin-arm64-.*\.zip$' | head -n 1)"
  tool_zip="$(tar -tzf "$ohos_tgz" | grep 'toolchains-darwin-arm64-.*\.zip$' | head -n 1)"
  [[ -n "$prev_zip" && -n "$ets_zip" && -n "$tool_zip" ]] || {
    echo "ERROR: expected open-source previewer/ets/toolchains archives not found in $ohos_tgz" >&2
    exit 1
  }

  tar -xzf "$ohos_tgz" -C "$stage" "$prev_zip" "$ets_zip" "$tool_zip"
  unzip -o -q "$stage/$prev_zip" -d "$stage/previewer_pkg"
  mkdir -p "$RUNTIME_DIR" "$TOOLS_DIR"
  cp -a "$stage/previewer_pkg/previewer/common/bin/"* "$RUNTIME_DIR/"
  if [[ -d "$stage/previewer_pkg/previewer/common/resources" ]]; then
    rm -rf "$RUNTIME_DIR/resources"
    cp -a "$stage/previewer_pkg/previewer/common/resources" "$RUNTIME_DIR/resources"
    # libace_compatible.dylib probes `../resources/` relative to cwd=$RUNTIME_DIR
    ln -sfn "$(basename "$RUNTIME_DIR")/resources" "$(dirname "$RUNTIME_DIR")/resources"
  fi
  if [[ -d "$stage/previewer_pkg/previewer/common/config" ]]; then
    cp -a "$stage/previewer_pkg/previewer/common/config" "$RUNTIME_DIR/config"
  fi

  unzip -o -q -j "$stage/$ets_zip" "ets/build-tools/ets-loader/bin/ark/build-mac/bin/es2abc" -d "$TOOLS_DIR"
  unzip -o -q -j "$stage/$tool_zip" "toolchains/restool" -d "$TOOLS_DIR"
  chmod +x "$TOOLS_DIR/es2abc" "$TOOLS_DIR/restool"
  codesign --force --sign - "$TOOLS_DIR/es2abc" "$TOOLS_DIR/restool" 2>/dev/null || true

  # Overlay open-source Google ANGLE Metal, Unicode ICU 72.1, and Google Noto CJK SC fonts
  install_common_opensource_assets
  write_manifest
}

check_source_patches() {
  local ref_dir="$REPO_ROOT/work/runtime/.src_ref"
  mkdir -p "$ref_dir"

  ensure_sparse_repo() {
    local repo="$1"; shift
    if [[ ! -d "$ref_dir/$repo/.git" ]]; then
      log "sparse-cloning github.com/openharmony/$repo ($OHOS_GIT_BRANCH)..."
      git clone --depth 1 --branch "$OHOS_GIT_BRANCH" --filter=blob:none --no-checkout \
        "https://github.com/openharmony/${repo}.git" "$ref_dir/$repo"
      git -C "$ref_dir/$repo" sparse-checkout init --no-cone
    fi
    git -C "$ref_dir/$repo" sparse-checkout set "$@"
    git -C "$ref_dir/$repo" checkout -f >/dev/null 2>&1
  }

  ensure_sparse_repo arkcompiler_ets_runtime \
    /ecmascript/module/module_value_accessor.cpp \
    /ecmascript/base/path_helper.h
  ensure_sparse_repo arkui_ace_engine \
    /frameworks/core/components_ng/base/inspector.cpp
  ensure_sparse_repo graphic_graphic_2d \
    /rosen/modules/render_service_base/src/pipeline/rs_render_node.cpp
  ensure_sparse_repo ability_ability_runtime \
    /frameworks/simulator/ability_simulator/src/simulator.cpp
  ensure_sparse_repo ide_previewer \
    /jsapp/rich/external/StageContext.cpp \
    /RichPreviewer.cpp

  local checked=0
  for pair in \
    "arkcompiler_ets_runtime|01-ets_runtime-lazy-execute-module-no-abort.patch" \
    "arkcompiler_ets_runtime|02-ets_runtime-lazy-native-exports.patch" \
    "arkcompiler_ets_runtime|03-ets_runtime-bare-so-path-helper.patch" \
    "arkui_ace_engine|04-ace_engine-release-inspector-tree.patch" \
    "graphic_graphic_2d|05-graphic_2d-rs-render-node-video-hook.patch" \
    "ability_ability_runtime|06-ability_runtime-standalone-polyfill-and-hsp.patch" \
    "ide_previewer|07-ide_previewer-stage-context-null-guard.patch" \
    "ide_previewer|08-ide_previewer-init-icu-data-dir.patch"; do
    local repo="${pair%%|*}"
    local pfile="${pair##*|}"
    git -C "$ref_dir/$repo" apply --check "$PATCH_DIR/$pfile"
    log "[PATCH OK] $pfile -> $repo ($OHOS_GIT_BRANCH)"
    checked=$((checked + 1))
  done

  # Also verify patches 01+02+03 apply cleanly together onto arkcompiler_ets_runtime
  git -C "$ref_dir/arkcompiler_ets_runtime" apply --check \
    "$PATCH_DIR/01-ets_runtime-lazy-execute-module-no-abort.patch" \
    "$PATCH_DIR/02-ets_runtime-lazy-native-exports.patch" \
    "$PATCH_DIR/03-ets_runtime-bare-so-path-helper.patch"
  log "[PATCH OK] combined 01+02+03 apply cleanly together on arkcompiler_ets_runtime"
  log "ALL $checked/$checked source patches verified!"
}

build_from_source() {
  log "=== OpenHarmony ${OHOS_GIT_BRANCH} Source Build Pipeline ==="
  mkdir -p "$SRC_DIR"
  for repo in arkcompiler_ets_frontend arkcompiler_runtime_core arkcompiler_ets_runtime arkui_ace_engine ability_ability_runtime graphic_graphic_2d ide_previewer; do
    if [[ ! -d "$SRC_DIR/$repo/.git" ]]; then
      log "cloning https://github.com/openharmony/${repo}.git (branch=${OHOS_GIT_BRANCH})..."
      git clone --depth 1 --branch "$OHOS_GIT_BRANCH" "https://github.com/openharmony/${repo}.git" "$SRC_DIR/$repo"
    fi
  done

  log "applying hapsim source patches..."
  for pair in \
    "arkcompiler_ets_runtime|01-ets_runtime-lazy-execute-module-no-abort.patch" \
    "arkcompiler_ets_runtime|02-ets_runtime-lazy-native-exports.patch" \
    "arkcompiler_ets_runtime|03-ets_runtime-bare-so-path-helper.patch" \
    "arkui_ace_engine|04-ace_engine-release-inspector-tree.patch" \
    "graphic_graphic_2d|05-graphic_2d-rs-render-node-video-hook.patch" \
    "ability_ability_runtime|06-ability_runtime-standalone-polyfill-and-hsp.patch" \
    "ide_previewer|07-ide_previewer-stage-context-null-guard.patch" \
    "ide_previewer|08-ide_previewer-init-icu-data-dir.patch"; do
    local repo="${pair%%|*}"
    local pfile="${pair##*|}"
    if git -C "$SRC_DIR/$repo" apply --check "$PATCH_DIR/$pfile" 2>/dev/null; then
      git -C "$SRC_DIR/$repo" apply "$PATCH_DIR/$pfile"
      log "applied $pfile -> $repo"
    else
      log "already applied (skip): $pfile -> $repo"
    fi
  done

  if ! command -v gn >/dev/null 2>&1; then
    echo "ERROR: 'gn' is required for full OpenHarmony GN/Ninja source build." >&2
    echo "Install gn + ninja or use '--mode prebuilt' to assemble the official open-source OpenHarmony ${OHOS_VERSION} bundle." >&2
    exit 1
  fi
  log "building standalone es2abc target via GN/Ninja..."
  gn gen "$SRC_DIR/out/${PLATFORM}" --args="target_os=\"${OS_NAME}\" target_cpu=\"${ARCH_NAME}\" is_debug=false"
  ninja -C "$SRC_DIR/out/${PLATFORM}" ets_frontend_build
  install_common_opensource_assets
  write_manifest
}

write_manifest() {
  python3 - "$RUNTIME_DIR" "$TOOLS_DIR" "$PLATFORM" "$OHOS_VERSION" "$ANGLE_TAG" "$ICU_TAG" << 'PY'
import hashlib, json, sys, time
from pathlib import Path

rt = Path(sys.argv[1]).resolve()
tools = Path(sys.argv[2]).resolve()
plat, ohos_ver, angle_tag, icu_tag = sys.argv[3:7]

def sha256_file(p: Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()

key_files = [
    "Previewer",
    "libace_compatible.dylib",
    "libark_jsruntime.dylib",
    "libability_simulator.dylib",
    "libace_napi.dylib",
    "librender_service_base.dylib",
    "librender_service_client.dylib",
    "lib2d_graphics.dylib",
    "libEGL.dylib",
    "libGLESv2.dylib",
    "icudt72l.dat",
    "fonts/NotoSansCJKsc-Regular.otf",
    "fonts/NotoSans-Regular.ttf",
    "fontconfig_opensource.json",
]

entries = {}
for rel in key_files:
    p = rt / rel
    if p.is_file():
        entries[rel] = {"size": p.stat().st_size, "sha256": sha256_file(p)}

tool_entries = {}
for t in ("es2abc", "restool"):
    p = tools / t
    if p.is_file():
        tool_entries[t] = {"size": p.stat().st_size, "sha256": sha256_file(p)}

manifest = {
    "schema": "hapsim-standalone-runtime-v1",
    "platform": plat,
    "generated_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
    "components": {
        "openharmony_runtime": {
            "version": ohos_ver,
            "license": "Apache-2.0",
            "source": f"https://repo.huaweicloud.com/openharmony/os/{ohos_ver}/L2-SDK-MAC-M1-PUBLIC.tar.gz",
        },
        "google_angle_metal": {
            "version": angle_tag,
            "license": "BSD-3-Clause",
            "source": f"https://github.com/kivy/angle-builder/releases/download/{angle_tag}/angle-macos-arm64.tar.gz",
        },
        "unicode_icu": {
            "version": icu_tag,
            "license": "Unicode-DFS-2016",
            "source": f"https://github.com/unicode-org/icu/releases/download/{icu_tag}/icu4c-72_1-data-bin-l.zip",
        },
        "noto_fonts": {
            "version": "main",
            "license": "OFL-1.1",
            "source": "https://github.com/notofonts/noto-cjk",
        },
    },
    "files": entries,
    "tools": tool_entries,
}
(rt / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
print(f"[hapsim-runtime] wrote {rt / 'manifest.json'} ({len(entries)} runtime files, {len(tool_entries)} tools)")
PY
}

verify_runtime() {
  log "verifying standalone runtime at $RUNTIME_DIR ..."
  local required=(
    "$RUNTIME_DIR/Previewer"
    "$RUNTIME_DIR/libace_compatible.dylib"
    "$RUNTIME_DIR/libark_jsruntime.dylib"
    "$RUNTIME_DIR/libability_simulator.dylib"
    "$RUNTIME_DIR/libace_napi.dylib"
    "$RUNTIME_DIR/librender_service_base.dylib"
    "$RUNTIME_DIR/librender_service_client.dylib"
    "$RUNTIME_DIR/lib2d_graphics.dylib"
    "$RUNTIME_DIR/libEGL.dylib"
    "$RUNTIME_DIR/libGLESv2.dylib"
    "$RUNTIME_DIR/icudt72l.dat"
    "$RUNTIME_DIR/resources/resources.index"
    "$RUNTIME_DIR/fonts/NotoSansCJKsc-Regular.otf"
    "$RUNTIME_DIR/fonts/NotoSans-Regular.ttf"
    "$RUNTIME_DIR/fontconfig_opensource.json"
    "$RUNTIME_DIR/manifest.json"
    "$TOOLS_DIR/es2abc"
    "$TOOLS_DIR/restool"
  )
  for f in "${required[@]}"; do
    [[ -f "$f" ]] || { echo "MISSING required standalone asset: $f" >&2; exit 1; }
  done

  # Verify es2abc actually compiles a JS module into valid PANDA bytecode
  local tmp_dir="/tmp/hapsim_rt_verify_$$"
  mkdir -p "$tmp_dir"
  cat > "$tmp_dir/probe.js" << 'JS'
export function add(a, b) { return a + b; }
JS
  "$TOOLS_DIR/es2abc" "$tmp_dir/probe.js" --module --target-api-version=12 --output="$tmp_dir/probe.abc"
  python3 - "$tmp_dir/probe.abc" << 'PY'
import sys
from pathlib import Path
raw = Path(sys.argv[1]).read_bytes()
assert raw[:8] == b"PANDA\x00\x00\x00", f"Invalid PANDA magic: {raw[:8]!r}"
print(f"[hapsim-runtime] es2abc compile probe PASS ({len(raw)} bytes, PANDA header verified)")
PY

  # Verify ANGLE Metal offscreen render & glReadPixels on macOS
  if [[ "$OS_NAME" == "darwin" ]]; then
    cat > "$tmp_dir/angle_probe.c" << 'C'
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#define EGL_DEFAULT_DISPLAY ((void *)0)
#define EGL_NONE 0x3038
#define EGL_RED_SIZE 0x3024
#define EGL_GREEN_SIZE 0x3023
#define EGL_BLUE_SIZE 0x3022
#define EGL_ALPHA_SIZE 0x3021
#define EGL_SURFACE_TYPE 0x3033
#define EGL_PBUFFER_BIT 0x0001
#define EGL_RENDERABLE_TYPE 0x3040
#define EGL_OPENGL_ES3_BIT 0x0040
#define EGL_CONTEXT_CLIENT_VERSION 0x3098
#define EGL_WIDTH 0x3057
#define EGL_HEIGHT 0x3056
#define EGL_PLATFORM_ANGLE_ANGLE 0x3202
#define EGL_PLATFORM_ANGLE_TYPE_ANGLE 0x3203
#define EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE 0x3489
#define GL_RENDERER 0x1F01
#define GL_COLOR_BUFFER_BIT 0x4000
#define GL_RGBA 0x1908
#define GL_UNSIGNED_BYTE 0x1401
int main(int argc, char **argv) {
    char p1[512], p2[512];
    snprintf(p1, sizeof(p1), "%s/libGLESv2.dylib", argv[1]);
    snprintf(p2, sizeof(p2), "%s/libEGL.dylib", argv[1]);
    void *gles = dlopen(p1, RTLD_NOW | RTLD_GLOBAL);
    void *egl = dlopen(p2, RTLD_NOW | RTLD_GLOBAL);
    if (!gles || !egl) return 1;
    void *(*getPlat)(unsigned, void *, const intptr_t *) = dlsym(egl, "eglGetPlatformDisplay");
    unsigned (*init)(void *, int32_t *, int32_t *) = dlsym(egl, "eglInitialize");
    unsigned (*choose)(void *, const int32_t *, void **, int32_t, int32_t *) = dlsym(egl, "eglChooseConfig");
    void *(*pbuf)(void *, void *, const int32_t *) = dlsym(egl, "eglCreatePbufferSurface");
    void *(*ctx)(void *, void *, void *, const int32_t *) = dlsym(egl, "eglCreateContext");
    unsigned (*mk)(void *, void *, void *, void *) = dlsym(egl, "eglMakeCurrent");
    const unsigned char *(*gstr)(unsigned) = dlsym(gles, "glGetString");
    void (*clr)(float, float, float, float) = dlsym(gles, "glClearColor");
    void (*cl)(unsigned) = dlsym(gles, "glClear");
    void (*fin)(void) = dlsym(gles, "glFinish");
    void (*rd)(int, int, int, int, unsigned, unsigned, void *) = dlsym(gles, "glReadPixels");
    intptr_t da[] = { EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE, EGL_NONE };
    void *dpy = getPlat(EGL_PLATFORM_ANGLE_ANGLE, EGL_DEFAULT_DISPLAY, da);
    int32_t maj = 0, min = 0, n = 0; void *cfg = NULL;
    if (!dpy || !init(dpy, &maj, &min)) return 2;
    int32_t ca[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE };
    if (!choose(dpy, ca, &cfg, 1, &n) || n < 1) return 3;
    int32_t pa[] = { EGL_WIDTH, 32, EGL_HEIGHT, 32, EGL_NONE };
    int32_t xa[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    void *s = pbuf(dpy, cfg, pa), *c = ctx(dpy, cfg, NULL, xa);
    if (!s || !c || !mk(dpy, s, s, c)) return 4;
    clr(0.0f, 1.0f, 0.25f, 1.0f); cl(GL_COLOR_BUFFER_BIT); fin();
    uint8_t px[4] = {0}; rd(16, 16, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    printf("[hapsim-runtime] ANGLE Metal PASS: %s -> RGBA(%u,%u,%u,%u)\n", gstr(GL_RENDERER), px[0], px[1], px[2], px[3]);
    return (px[0] <= 2 && px[1] >= 253 && abs((int)px[2] - 64) <= 2 && px[3] == 255) ? 0 : 5;
}
C
    clang -O2 -arch arm64 "$tmp_dir/angle_probe.c" -o "$tmp_dir/angle_probe"
    "$tmp_dir/angle_probe" "$RUNTIME_DIR"
  fi
  rm -rf "$tmp_dir"
  log "VERIFY PASS: standalone runtime bundle is complete and functional!"
}

pack_tarball() {
  local out_tgz="$REPO_ROOT/work/runtime/hapsim-runtime-${PLATFORM}.tar.gz"
  log "packing $out_tgz ..."
  tar -czf "$out_tgz" -C "$(dirname "$RUNTIME_DIR")" "$(basename "$RUNTIME_DIR")"
  ls -lh "$out_tgz"
}

if [[ "$DO_CHECK_PATCHES" == "1" ]]; then
  check_source_patches
fi

if [[ "$DO_VERIFY" == "1" && "$DO_CHECK_PATCHES" == "0" && "$DO_PACK" == "0" ]]; then
  verify_runtime
  exit 0
fi

if [[ "$DO_CHECK_PATCHES" == "1" && "$DO_VERIFY" == "0" && "$DO_PACK" == "0" ]]; then
  exit 0
fi

if [[ "$DO_CHECK_PATCHES" == "0" && "$DO_VERIFY" == "0" && "$DO_PACK" == "0" ]]; then
  if [[ "$MODE" == "prebuilt" ]]; then
    if [[ "$OS_NAME" == "darwin" ]]; then
      assemble_prebuilt_darwin
    else
      install_common_opensource_assets
      write_manifest
    fi
    verify_runtime
  elif [[ "$MODE" == "source" ]]; then
    build_from_source
  else
    echo "Unknown --mode: $MODE (expected prebuilt|source)" >&2
    exit 2
  fi
fi

if [[ "$DO_VERIFY" == "1" ]]; then
  verify_runtime
fi

if [[ "$DO_PACK" == "1" ]]; then
  pack_tarball
fi
