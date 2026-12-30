<p align="center">
  <img src="docs/images/hero_banner.png" width="100%" alt="hapsim — Apple Silicon macOS 原生无虚拟机鸿蒙应用模拟器"/>
</p>

# hapsim

[English](README.md) | 简体中文

**面向 Apple Silicon macOS（M 系列芯片）的原生无虚拟机 HarmonyOS NEXT / OpenHarmony `.hap` 模拟器。**

> **平台说明**：当前**仅在 Apple Silicon macOS（M 系列芯片）上测试通过**；**Linux ARM64 尚未在实机测试**（目前仅完成 Go/Rust 控制面与 `native/elf` 底座的交叉编译）。

`hapsim` 无需虚拟机、无需 KVM、无需安装步骤，也不依赖任何闭源 IDE 或商业 SDK，直接以原生进程运行标准未加密的 HarmonyOS `.hap` / `.hsp` / `.app` 应用包。项目采用 **Go 零 cgo 多进程控制面 + Rust 零拷贝工作进程 + 自研 OHOS ARM64 ELF/musl/NDK/GLES/VideoToolbox 引擎 + 独立开源 ArkUI/WebView 桥接** 架构，提供原生桌面窗口、脚本化控制协议与面向 AI Agent 的内置 MCP Server。

---

## 实机运行截图（Apple Silicon macOS）

| 微信 | 设备识别（`HUAWEI Mate`） | 微信小游戏（3D WebGL） | 抖音短视频 | 地图与定位 |
| :---: | :---: | :---: | :---: | :---: |
| <img src="docs/images/wechat.png" width="170" alt="微信"/> | <img src="docs/images/device_profile.png" width="170" alt="设备识别"/> | <img src="docs/images/minigame.jpg" width="170" alt="微信小游戏"/> | <img src="docs/images/douyin.jpg" width="170" alt="抖音短视频"/> | <img src="docs/images/amap.jpg" width="170" alt="地图与定位"/> |

---

## 总览看板（持续更新）

### 平台支持状态

| 平台 | 控制面 (Go) | 工作进程 (Rust) | OHOS ARM64 ELF 底座 (`native/elf`) | Polyfills | GUI 窗口与媒体后端 | 当前状态 |
| :--- | :---: | :---: | :---: | :---: | :---: | :--- |
| **macOS ARM64（Apple Silicon M 系列）** | 已验证 | 已验证 | 已验证 | 已验证（69 项 VM 单测） | Cocoa + 3-IOSurface + WKWebView + VideoToolbox | **已测试通过，可日常运行** |
| **Linux ARM64（RK3588 / 云端）** | 仅交叉编译 | 仅交叉编译 | 仅交叉编译（`zig cc -Werror`） | 共用 JS/ABC | 尚未适配完成 | **尚未在实机测试** |

### 核心能力总览（macOS ARM64）

| 模块 / 子系统 | 状态 | 能力说明 |
| :--- | :---: | :--- |
| **HAP / HSP 包解析与多模块加载** | 已验证 | `module.json` 与二进制 `resources.index` 解析、多 HSP 拓扑依赖图、包完整性校验 |
| **OHOS ARM64 ELF 与 NDK 底座** | 已验证 | 16KB 页 Shadow-RX 镜像、±4GB Thunk 重定位、`tpidr_el0`/`ctr_el0`/`svc #0` 重写、musl/POSIX/epoll/timerfd/ashmem/MMKV/FFRT/libuv |
| **图形与硬件媒体引擎** | 已验证 | ANGLE Metal GLES 3、`OH_NativeWindow` 动态几何重建、`EGLSurface`/`EGLImage` 扩展统一封装、`VideoToolbox` + `IOSurface` GPU 零拷贝 H.264/HEVC 硬解、ARM64 NEON YUV→RGBA |
| **ArkUI WebView、小程序与小游戏** | 已验证 | `OH_ArkWeb` 原生总线、`<WKURLSchemeHandler>` 本地包资源拦截、ShadowDOM 穿透触摸、同层 `<embed type="native/video">` 硬解播放、`pageZoom` 逻辑宽同步、ArkUI 弹窗自动退避、`MagicBrush` / `PAGView` |
| **系统 Polyfill（`@ohos.*` / `@hms.*`）** | 已验证 | 142 个独立开源模块，含 `@ohos.arkui.observer`、`@ohos.geoLocationManager`、`@ohos.file.fs`、`@ohos.net.http`、`Navigation` 与 `XComponent` 生命周期 |
| **自动化控制与 MCP Server** | 已验证 | 面向行协议的 TCP/Unix 控制端（`hapsim ctl`）+ 标准 stdio JSON-RPC 2.0 MCP Server（`hapsim mcp`） |

---

## 架构概览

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

## 快速开始（Apple Silicon macOS）

### 环境依赖

- Apple Silicon Mac（M 系列芯片，macOS 14+），已安装 Xcode Command Line Tools
- Go 1.23+、Rust 1.80+、Python 3.10+

### 1. 构建全部原生组件与 Polyfill

```bash
./hapsim build
```

检查独立开源运行时发现状态（默认按 `HAPSIM_RUNTIME_DIR` → `work/runtime/<os>-arm64/` → `~/.hapsim/runtime/<os>-arm64/` 顺序查找）：

```bash
./hapsim runtime status
```

### 2. 解析 `.hap` / `.hsp` 应用包

```bash
./hapsim inspect work/apps/com.tencent.wechat/
./hapsim inspect --json /path/to/app.hap
```

### 3. 启动应用

```bash
# 打开交互式原生窗口（自动开启控制端口）
./hapsim work/apps/com.tencent.wechat/ --control auto

# 无头自动化模式
./hapsim --headless --control 7400 work/apps/com.tencent.wechat/

# 浏览器实时预览
./hapsim serve --port 8080 work/apps/com.tencent.wechat/
```

### 4. 使用 `hapsim ctl` 控制运行中实例

```bash
./hapsim ctl list
./hapsim ctl 7400 ping
./hapsim ctl 7400 info
./hapsim ctl 7400 nodes
./hapsim ctl 7400 tap 540 1200
./hapsim ctl 7400 tap-text 登录
./hapsim ctl 7400 swipe 540 1800 540 600 300
./hapsim ctl 7400 text "hello"
./hapsim ctl 7400 back
./hapsim ctl 7400 shot /tmp/screen.png
./hapsim ctl 7400 quit
```

### 5. 接入 MCP Server（AI Agent 自动化）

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

## 目录结构

```text
hapsim/
├── hapsim                  # 统一入口脚本
├── go/                     # Go 零 cgo 控制面、包解析、多进程与日志总线
├── rust/                   # Rust 三缓冲 SHM 与工作进程 (hapsim-worker)
├── native/
│   ├── elf/                # OHOS ARM64 ELF 加载器、musl/NDK、ANGLE GL、VideoToolbox
│   ├── bridge/             # ArkUI 运行时桥接 (net/storage/webview/video/XComponent)
│   └── window/             # macOS Cocoa + 3-IOSurface + WKWebView 窗口库
├── polyfills/              # 独立开源 @ohos.* / @hms.* JS 运行时与单测
├── runtime/                # 独立开源运行时清单与发现逻辑
├── linux/                  # 实验性 Linux ARM64 交叉编译骨架（尚未实机测试）
├── scripts/                # 合规门禁与自动化检查脚本
└── docs/                   # 架构文档与实机截图
```

---

## 测试与门禁

```bash
# 1. ARM64 ELF / NDK / EGL / VideoToolbox 单元测试
make -C native/elf clean all static test

# 2. 原生窗口与 WKWebView 回归测试
make -C native/window clean test

# 3. 桥接库严格编译检查 (-Werror)
make -C native/bridge check

# 4. Polyfill ArkVM 单元测试（69 项）
python3 polyfills/build_polyfill.py && python3 polyfills/tests/test_polyfill.py

# 5. Go 控制面与 Rust 工作进程单测
(cd go && go test -count=1 ./...)
(cd rust && cargo test --workspace)

# 6. 零闭源 IDE/SDK 依赖静态门禁
bash scripts/check-no-deveco.sh
```

---

## 开源协议

本项目基于 [Apache License 2.0](LICENSE) 协议开源。

---

## 声明

本项目仅用于 HarmonyOS / OpenHarmony 应用开发调试、自动化测试与跨平台运行时技术研究。使用者需自行获取合法授权的 `.hap` 应用包与开源运行时组件，并遵守相关法律法规及目标应用的服务条款。
