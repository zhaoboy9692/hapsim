# hapsim v2：全 Go + Rust 多进程 / 真多线程 / 零拷贝渲染架构方案

> 状态：已立项并启动实施（2026-12-26）  
> 目标：彻底移除 Python 运行时中转、JPEG 压缩与单线程阻塞，打造**多进程强隔离、进程内真多线程、共享内存零拷贝 60fps+、全平台（macOS ARM64 + Linux ARM64）零 DevEco / 零 HM SDK** 的下一代纯血鸿蒙模拟器。

---

## 一、为什么从 Python 迁往 Go + Rust

| 痛点（v1 Python 过渡架构） | 根因 | v2 Go + Rust 根治方案 |
|---|---|---|
| **抖音/快手卡顿成 PPT** | `Previewer` CPU 画图 → `libjpeg` 压 1080×2340（~30ms）→ WebSocket → Python 解码 → 窗口 | **Rust 共享内存三缓冲帧环 (`hapsim-shm`) + `IOSurface`/SHM 零拷贝直通**，BGRA 像素直出上屏（**< 1ms/帧**），视频 YUV→RGBA 升级 ARM64 NEON |
| **重度 App 点击卡死** | `@ohos.taskpool`/`@ohos.worker` 全挤在主 ArkTS 线程；Python 管道读每秒数千行日志触发背压死锁 | **无锁异步日志分流**（绝不反压引擎）+ **真多线程原生 Worker/TaskPool 线程池**（后台 `EcmaVM` 线程） |
| **多开与崩溃隔离差** | 共享单宿主、Python 进程回收脆弱 | **Go 多进程控制面**（1 App = 1 独立 Rust 原生工作进程 + 独立进程组，互不干扰、崩溃自动上报与 0.2s 清理） |
| **修 A 坏 B 反复回归** | 缺自动化真画面回归门禁 | **Go `hapsim regress` 多进程并发门禁**：自动验 8 大商业 App 首帧非黑非白、0 崩溃、核心交互通过 |

---

## 二、核心铁律：Go 与 Rust 严禁 `cgo` 混编，严格进程隔离

```text
┌────────────────────────────────────────────────────────────────────┐
│  Go 1.25 控制进程 (go/cmd/hapsim -> bin/hapsim)                    │
│  - CLI / 多开多进程管理 / 崩溃监控 / 沙箱与 Polyfill 2ms 配置注入   │
│  - HAP/HSP/RestoolV2 原生解析 / 零 DevEco 运行时定位               │
│  - Control Server (Unix/TCP) / Web 推流 (serve) / MCP / regress    │
└──────────────────────────┬─────────────────────────────────────────┘
                           │ Unix Socket (NDJSON 控制/输入/WebView)
                           │ + POSIX SHM / IOSurface 共享内存像素环
          ┌────────────────┼────────────────┐
          ▼                ▼                ▼
┌──────────────────┐ ┌──────────────┐ ┌──────────────┐
│ Rust Worker #1   │ │ Rust Worker  │ │ Rust Worker  │
│ (抖音独立进程)    │ │ #2 (微信)    │ │ #3 (淘宝)    │
│ - 零GC/不抢信号   │ │              │ │              │
│ - 零拷贝SHM直读  │ │              │ │              │
│ - 原生窗口/Metal │ │              │ │              │
│ - 原生WKWebView  │ │              │ │              │
│ - 真多线程池     │ │              │ │              │
│ - 无锁日志环形区 │ │              │ │              │
│ - 复用 elf/bridge│ │              │ │              │
└──────────────────┘ └──────────────┘ └──────────────┘
```

- **绝不使用 `cgo` 把 Rust/C ELF Loader 塞进 Go 进程**：避免 Go 运行时信号抢占（`SIGSEGV`/`SIGBUS`/`SIGILL`）与 ARM64 ELF Loader 冲突。
- **零资产浪费**：已通过 214 项单测的 `native/elf/` 编译静态库 `libhapsim_elf.a` + 动态库 `libhapsim_elf.dylib` 直接复用；138 模块 `polyfills/` 与开源 `work/runtime/<os>-arm64/` 无缝复用。

---

## 三、目录与所有权划分

- **`go/`**（`host-shell`）：Go 1.25 多进程控制面（替代 `host/` Python）
  - `go/cmd/hapsim/`：统一主二进制 `bin/hapsim`
  - `go/internal/hap/`：`.hap`/`.hsp`/`.app` 解析、CodeProtect 校验、`pkgContextInfo.json` 合并、`RestoolV2` 中文名解析
  - `go/internal/runtime/`：零 DevEco 独立运行时探测、沙箱与微信 `el1/bundle` 双软链、2ms 原地修补 32KB Polyfill 配置槽
  - `go/internal/manager/`：多进程实例管理器、进程组快速收尸、无锁异步日志流与默认 `OHOS::RS` 噪声过滤
  - `go/internal/control/`：Unix/TCP 控制通道、`ctl`、`serve`（支持直读 SHM 帧推流）、MCP、以及 `regress` 8 大 App 防回归门禁
- **`rust/`**（`previewer-re`）：Rust 1.94 原生工作进程与零拷贝帧管线
  - `rust/crates/hapsim-shm/`：跨平台无锁三缓冲共享内存帧环（`HapsimShmHeader` + 3×BGRA 帧槽，原子 `seq` + `futex`/event 唤醒，macOS & Linux ARM64 通用）
  - `rust/crates/hapsim-ipc/`：低延迟 NDJSON 控制/输入/WebView 协议编解码
  - `rust/crates/hapsim-worker/`：原生 App 工作进程（直连 `libhapsim_window` / Cocoa 3-IOSurface / WKWebView，直接消费 `hapsim-shm` BGRA 像素上屏，**零 JPEG 压缩、零 WebSocket 中转**；内置低开销日志与输入直通）
- **`native/bridge/`**（`previewer-re`）：新增 `HAPSIM_SHM_PATH` 零拷贝渲染出口（在 `RSRenderThread` 产出像素后直接写入 `hapsim-shm` 帧槽并跳过 JPEG 编码）
- **`native/elf/`**（`elf-musl-core`）：
  - 视频 YV12/I420 → RGBA8888 升级 **ARM64 NEON 向量化**（`arm_neon.h`，10~20× 提速）；
  - 产出 `libhapsim_elf.a` 静态库供 Rust 直链；
  - 根治近期淘宝 `bufferToJSON` `rc=-11` 回归。
- **`polyfills/`**（`app-hunter`）：
  - 根治快手黑屏（兼容 `XComponent` 叶子与容器双模式）与携程「精彩即将呈现」回归；
  - 对齐真多线程 `TaskPool`/`Worker` 原生卸载 NAPI 契约。

---

## 四、分阶段实施里程碑

1. **Milestone 1（立刻启动）**：
   - `go/` 编出单文件 `bin/hapsim`（零 Python 启动、多进程管理、HAP/RestoolV2、异步日志、`runtime status`、`regress` 门禁）并通过 `go test ./...`；
   - `rust/` 编出 `hapsim-shm` + `hapsim-worker` 并打通 `native/bridge` BGRA 零拷贝写入 → `hapsim-worker` 零拷贝上屏（实测传帧 < 1ms，跳过 JPEG）；
   - `native/elf` 落地 ARM64 NEON YUV→RGBA + `libhapsim_elf.a` + 修淘宝 `rc=-11`；
   - `polyfills/` 修回快手黑屏 + 携程「精彩即将呈现」，恢复双视频流畅。
2. **Milestone 2（真多线程与彻底去 Python）**：
   - `native/bridge` + `rust/hapsim-worker` 落地真多线程 `EcmaVM` 池接管 `@ohos.taskpool` / `@ohos.worker`；
   - 顶层 `./hapsim` 切换直接执行 Go 编译的 `bin/hapsim`，正式下线 `host/*.py` 主链路；
   - 接入 `bin/hapsim regress` 8 大商业 App 自动门禁（快手/抖音/拼多多/携程/小红书/淘宝/微信/美团）。
3. **Milestone 3（Linux ARM64 RK3588 同源交付）**：
   - `go/` + `rust/` 交叉编译 `aarch64-unknown-linux-gnu`，与 RK3588 Mali-G610 硬件 EGL + `hapsim-shm` 对接，一套代码通吃 macOS ARM64 与 Linux ARM64。
