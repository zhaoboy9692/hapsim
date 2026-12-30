#!/usr/bin/env bash
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$DIR/../.." && pwd)"
SHOT_OUT="${1:-$DIR/previewer_first_frame.png}"

echo "=== [1/8] Build native/bridge (libhapsim_bridge.dylib, libhapsim_img.dylib, Previewer_adhoc, patched libark_jsruntime.dylib) ==="
make -C "$REPO_ROOT/native/bridge" clean check

echo "=== [2/8] Phase 1 regression: NAPI PoC + minimal ArkUI Stage HAP ==="
make -C "$DIR/napi_bridge_poc" clean all
python3 "$DIR/build_hello_stage.py"
python3 "$DIR/previewer_driver.py" \
  --bin "$DIR/napi_bridge_poc/Previewer_adhoc" \
  --dyld-insert "$DIR/napi_bridge_poc/libhapsim_napi_hook.dylib" \
  --mode simulator \
  --screenshot-out "$SHOT_OUT"

echo "=== [3/8] Phase 2/3 E2E: Real OHOS ARM64 ELF .so + hapsim_loader -> ArkUI + Release Inspector Fix ==="
python3 "$DIR/verify_elf_and_release_inspector.py"

echo "=== [4/8] Phase 4/5 E2E: Native NSURLSession + TCP/TLS Socket hapsim_net & Real-Sandbox hapsim_storage ==="
python3 "$DIR/verify_net_and_storage.py"

echo "=== [5/8] Phase 4 E2E: RenderService CPU Skia XComponent Video + Z-Order + Swiper + BG Thread ==="
python3 "$DIR/verify_xcomponent_video.py"

echo "=== [6/8] Phase 5 E2E: Dual-Mode Native WKWebView (Offscreen RSNode + Click + JSBridge & Host IPC) ==="
python3 "$DIR/verify_webview.py"

echo "=== [7/8] TextInput Caret + ICU 72 Auto-Init E2E (Type + Cmd+V Paste + Backspace) ==="
python3 "$DIR/verify_textfield_caret.py"

echo "=== [8/9] Real App: Tier 0.5 Huawei Calculator (Release HAP + native mathjs worker 7x6=42) ==="
python3 "$DIR/run_real_apps.py" calc

echo "=== [9/9] Wave 1 E2E: Multi-Thread hapsim_concurrency (4-Thread Main RTT < 10ms) + WebView Cookie Barrier + Worker Watchdog ==="
python3 "$DIR/verify_concurrency.py"
