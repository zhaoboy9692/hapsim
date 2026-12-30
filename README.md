<p align="center">
  <img src="docs/images/hero_banner.png" width="100%" alt="hapsim — VM-Free Native HarmonyOS .hap Simulator for Apple Silicon macOS"/>
</p>

# hapsim

English | [简体中文](README.zh-CN.md)

**VM-free native HarmonyOS NEXT / OpenHarmony `.hap` simulator for Apple Silicon macOS (M-series).**

> **Platform Notice**: Currently **verified only on Apple Silicon macOS (M-series)**. **Linux ARM64 has NOT been tested on real hardware yet** (only cross-compilation of the Go/Rust control plane and `native/elf` core has been checked).

`hapsim` runs standard unencrypted HarmonyOS `.hap` / `.hsp` / `.app` packages directly as native processes — no virtual machine, no KVM, no install step, and zero dependency on closed-source IDEs or proprietary SDKs. It combines a **zero-cgo Go multi-process control plane**, a **Rust zero-copy shared-memory worker**, a **custom OHOS ARM64 ELF/musl/NDK/GLES/VideoToolbox runtime**, and a **standalone open-source ArkUI/WebView bridge** with a scriptable control CLI and built-in MCP Server for AI agents.

---

## Screenshots (Apple Silicon macOS)

| WeChat | Device Identity (`HUAWEI Mate`) | WeChat Mini-Game (3D WebGL) | Douyin Short Video | Map & Location |
| :---: | :---: | :---: | :---: | :---: |
| <img src="docs/images/wechat.png" width="170" alt="WeChat"/> | <img src="docs/images/device_profile.png" width="170" alt="Device Identity"/> | <img src="docs/images/minigame.jpg" width="170" alt="WeChat Mini-Game"/> | <img src="docs/images/douyin.jpg" width="170" alt="Douyin"/> | <img src="docs/images/amap.jpg" width="170" alt="Map & Location"/> |

---

## Status Board (Continuously Updated)

### Platform Support

| Platform | Control Plane (Go) | Worker (Rust) | OHOS ARM64 ELF Core (`native/elf`) | Polyfills | GUI Window & Media | Overall Status |
| :--- | :---: | :---: | :---: | :---: | :---: | :--- |
| **macOS ARM64 (Apple Silicon M-series)** | Verified | Verified | Verified | Verified (69 VM tests) | Cocoa + 3-IOSurface + WKWebView + VideoToolbox | **Verified & Daily Usable** |
| **Linux ARM64 (RK3588 / Cloud)** | Cross-compiled only | Cross-compiled only | Cross-compiled only (`zig cc -Werror`) | Shared JS/ABC | Not yet implemented / untested | **Not Tested on Hardware Yet** |

### Core Capabilities Overview (macOS ARM64)

| Subsystem | Status | Highlights |
| :--- | :---: | :--- |
| **HAP / HSP Package & Multi-Module Loader** | Verified | `module.json` & binary `resources.index` parsing, topological HSP dependency graph, package integrity checks |
| **OHOS ARM64 ELF & NDK Runtime** | Verified | 16KB page Shadow-RX mirror, ±4GB thunk relocation, `tpidr_el0`/`ctr_el0`/`svc #0` rewrite, musl/POSIX/epoll/timerfd/ashmem/MMKV/FFRT/libuv |
| **Graphics & Hardware Video** | Verified | ANGLE Metal GLES 3, dynamic `OH_NativeWindow` geometry resize, unified `EGLSurface`/`EGLImage` extension wrapper, `VideoToolbox` + `IOSurface` GPU-to-GPU zero-copy H.264/HEVC decoding, NEON YUV→RGBA |
| **ArkUI WebView, Mini-Programs & Mini-Games** | Verified | `OH_ArkWeb` native bus, `<WKURLSchemeHandler>` local resource interception, ShadowDOM deep touch, same-layer `<embed type="native/video">` hardware playback, `pageZoom` logical width sync, ArkUI modal auto-yield, `MagicBrush` / `PAGView` |
| **System Polyfills (`@ohos.*` / `@hms.*`)** | Verified | 142 standalone open-source modules incl. `@ohos.arkui.observer`, `@ohos.geoLocationManager`, `@ohos.file.fs`, `@ohos.net.http`, `Navigation` & `XComponent` lifecycle |
| **Automation & MCP Server** | Verified | Line-oriented TCP/Unix control channel (`hapsim ctl`) + stdio JSON-RPC 2.0 MCP Server (`hapsim mcp`) |

---

## Architecture

```text
┌────────────────────────────────────────────────────────────────────┐
│  hapsim CLI / MCP Server / Control Bus (Go, CGO_ENABLED=0)         │
│  HAP/HSP Inspector · Sandbox Manager · Multi-Instance Orchestrator │
└───────────────────────────────┬────────────────────────────────────┘
                                │ Unix Socket IPC + HFB1 Triple-Buffer SHM
┌───────────────────────────────▼────────────────────────────────────┐
│  hapsim-worker (Rust) + Native Window / WKWebView (Cocoa/IOSurface)│
└───────────────────────────────┬────────────────────────────────────┘
                                │
┌───────────────────────────────▼────────────────────────────────────┐
│  Standalone OpenHarmony ArkUI Runtime + libhapsim_bridge           │
│  hapsim_net · hapsim_storage · hapsim_webview · hapsim_video       │
│  polyfills/build/hapsim_polyfill.abc (142 @ohos.* / @hms.* modules)│
└───────────────────────────────┬────────────────────────────────────┘
                                │
┌───────────────────────────────▼────────────────────────────────────┐
│  OHOS ARM64 ELF Runtime (native/elf/libhapsim_elf)                 │
│  ELF Loader · musl/NDK Shims · NAPI Bridge · ANGLE GL · VideoToolbox│
└────────────────────────────────────────────────────────────────────┘
```

---

## Quick Start (Apple Silicon macOS)

### Prerequisites

- Apple Silicon Mac (M-series, macOS 14+) with Xcode Command Line Tools
- Go 1.23+, Rust 1.80+, Python 3.10+

### 1. Build Native Components & Polyfills

```bash
./hapsim build
```

Check standalone open-source runtime discovery (`HAPSIM_RUNTIME_DIR` → `work/runtime/<os>-arm64/` → `~/.hapsim/runtime/<os>-arm64/`):

```bash
./hapsim runtime status
```

### 2. Inspect a `.hap` / `.hsp` Package

```bash
./hapsim inspect work/apps/com.tencent.wechat/
./hapsim inspect --json /path/to/app.hap
```

### 3. Launch an Application

```bash
# Interactive native window with automatic control port
./hapsim work/apps/com.tencent.wechat/ --control auto

# Headless automation mode
./hapsim --headless --control 7400 work/apps/com.tencent.wechat/

# Browser live preview
./hapsim serve --port 8080 work/apps/com.tencent.wechat/
```

### 4. Control a Running Instance (`hapsim ctl`)

```bash
./hapsim ctl list
./hapsim ctl 7400 ping
./hapsim ctl 7400 info
./hapsim ctl 7400 nodes
./hapsim ctl 7400 tap 540 1200
./hapsim ctl 7400 tap-text Login
./hapsim ctl 7400 swipe 540 1800 540 600 300
./hapsim ctl 7400 text "hello"
./hapsim ctl 7400 back
./hapsim ctl 7400 shot /tmp/screen.png
./hapsim ctl 7400 quit
```

### 5. Connect an AI Agent via MCP (stdio JSON-RPC 2.0)

```json
{
  "mcpServers": {
    "hapsim": {
      "command": "/path/to/hapsim/hapsim",
      "args": ["mcp", "--apps", "/path/to/apps", "--out", "/tmp/hapsim-mcp"]
    }
  }
}
```

---

## Repository Layout

```text
hapsim/
├── hapsim                  # Unified CLI entry point
├── go/                     # Zero-cgo Go control plane, HAP/HSP parser, log bus & MCP
├── rust/                   # Rust triple-buffer SHM & worker process (hapsim-worker)
├── native/
│   ├── elf/                # OHOS ARM64 ELF loader, musl/NDK, ANGLE GL, VideoToolbox
│   ├── bridge/             # ArkUI runtime bridge (net/storage/webview/video/XComponent)
│   └── window/             # macOS Cocoa + 3-IOSurface + WKWebView native window
├── polyfills/              # Standalone open-source @ohos.* / @hms.* JS runtime & tests
├── runtime/                # Standalone open-source runtime manifest & discovery
├── linux/                  # Experimental Linux ARM64 cross-compile scaffolding (untested on hardware)
├── scripts/                # Compliance gate & build verification scripts
└── docs/                   # Architecture documents & screenshots
```

---

## Verification & Test Gates

```bash
# 1. OHOS ARM64 ELF / NDK / EGL / VideoToolbox test suite
make -C native/elf clean all static test

# 2. Native Cocoa window & WKWebView regression tests
make -C native/window clean test

# 3. Bridge strict compilation check (-Werror)
make -C native/bridge check

# 4. Standalone polyfill ArkVM test suite (69 tests)
python3 polyfills/build_polyfill.py && python3 polyfills/tests/test_polyfill.py

# 5. Go control plane & Rust worker unit tests
(cd go && go test -count=1 ./...)
(cd rust && cargo test --workspace)

# 6. Zero closed-source IDE/SDK dependency static gate
bash scripts/check-no-deveco.sh
```

---

## License

Licensed under the [Apache License, Version 2.0](LICENSE).

---

## Disclaimer

This project is intended solely for HarmonyOS / OpenHarmony application development, debugging, automated testing, and cross-platform runtime research. Users are responsible for obtaining legally authorized `.hap` packages and open-source runtime binaries, and for complying with all applicable laws and application terms of service.
