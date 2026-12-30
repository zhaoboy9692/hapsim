# `hapsim` 去 DevEco Studio / HarmonyOS SDK 化独立运行方案

> **硬性目标**：对齐 `apksim` 的“零 Android Studio / 零 Android SDK / 零虚拟机”交付标准，**彻底移除 `hapsim` 在运行期与构建期对 DevEco Studio、HarmonyOS SDK（HMS）及 OpenHarmony SDK 的任何本地安装依赖**。无论在 **macOS ARM64（Apple Silicon）** 还是 **任意 Linux ARM64（RK3588 / ARM64 服务器 / Docker）** 上，均做到**下载/解压 `hapsim` + 自包含运行时包即刻开跑**。

---

## 一、现状审计：当前对 DevEco Studio / HM SDK 的全部 6 处依赖

| # | 当前依赖项 | 当前来源路径 | 实际用途 | 去依赖后的独立替代方案 |
| :--- | :--- | :--- | :--- | :--- |
| **1** | ArkUI + 方舟 VM + Stage 宿主引擎 | `DevEco.../openharmony/previewer/common/bin/` (`Previewer`, `libace_compatible.dylib`, `libark_jsruntime.dylib`, `libability_simulator.dylib`, `libace_napi.dylib`, `librender_service_*.dylib`, `libglobal_resmgr_mac.dylib`) | 执行 `modules.abc`、渲染 ArkUI、导出控件树 | 从 **OpenHarmony 开源代码（Apache 2.0）** 自编跨平台预编译运行时包 `hapsim-runtime-{darwin,linux}-arm64.tar.gz`，并直接源码级合入全部 5 项底层补丁，**取代 `Previewer` 进程与二进制 patch** |
| **2** | EGL / GLESv3 渲染库（快手/抖音播放器 GPU 出帧） | `DevEco.../openharmony/previewer/common/bin/{libEGL,libGLESv2}.dylib` | ANGLE Metal 离屏渲染与 `glReadPixels` 回读 | macOS 打包开源 **Google ANGLE（Metal 后端）**；Linux ARM64 优先直通宿主机 Mali/Mesa EGL，无 GPU 回退 Mesa llvmpipe / SwiftShader（对齐 `apksim gles install`） |
| **3** | HMS 预置 Mock & SystemHSP | `DevEco.../hms/previewer/` (`apiMock/jsMockHmos.abc`, `module/*.dylib`, `systemHsp/*.hsp`) | 提供 `@hms.*` 桩与初始化钩子 | 完全独立化自研 `polyfills/build/hapsim_polyfill.abc`（不再合并 `jsMockHmos.abc`，不再软链 `hms/previewer`），原生能力全部由自研 `hapsim_net` / `hapsim_storage` / `hapsim_video` + 纯开源 JS/TS Polyfill 承担 |
| **4** | 构建工具链（`es2abc` / `restool` / OHOS clang） | `DevEco.../openharmony/{ets,toolchains,native/llvm}` | 编译 `hapsim_polyfill.abc` 与测试夹具 `.hap`/`.so` | **运行期零工具链依赖**（预编译 `hapsim_polyfill.abc` 随包分发）；**开发构建期** `es2abc` 随开源 `ets_runtime` 一并产出，测试 `.so` 改用开源 `zig cc -target aarch64-linux-musl` + 开源头文件 |
| **5** | 字体与 ICU 数据 | `DevEco.../previewer/common/bin/{fonts,fontconfig*.json,icudt72l.dat}` | 中文/西文文本排版与国际化 | 打包开源 **ICU `icudt72l.dat`** + 开源 **Noto Sans CJK SC / Source Han Sans SC** + 自带 `fontconfig.json` 进入运行时包 |
| **6** | 跨平台系统库（`libcurl` / `libcrypto` / `libuv`） | DevEco 随附 `.dylib` | 宿主机 HTTP / TLS / 事件循环 | macOS 用系统原生 `NSURLSession` + 开源 `libuv`；Linux ARM64 用系统或静态链接开源 `libcurl` + `openssl` + `libuv` |

---

## 二、目标架构：真正的单进程、零 DevEco、双平台 ARM64

彻底告别“拉起 `Previewer_adhoc` 子进程 + `DYLD_INSERT_LIBRARIES` 注入 + WebSocket JPEG 回传 + 二进制热修机器码”的过渡形态，升级为与 `apksim` 一致的**真正单进程原生架构**：

```text
./hapsim app.hap   （macOS ARM64 / Linux ARM64，零 DevEco、零 SDK、零虚拟机）
  │
  ├─ [1. 启动与包管理层] host/
  │    ├─ HAP / 多 HSP / .app 解析（module.json + resources.index + routerMap + appStartup）
  │    ├─ EL1 / EL2 虚拟沙箱 + 持久化存储 + 数据槽锁
  │    └─ 控制通道（TCP/Unix `ctl`）、浏览器推流（`serve`）、MCP Server（13 工具）
  │
  ├─ [2. 自研单进程开源引擎宿主] runtime/hapsim-engine (C++ / ObjC++)
  │    ├─ 直接链接开源自编的 libark_jsruntime + libace_compatible + libability_simulator
  │    ├─ 源码级内建 5 大核心能力（彻底告别二进制 patch 与 vptr 接管）：
  │    │    ① shared-module 循环依赖兼容（原 LazyExecuteModule patch）
  │    │    ② autoLazyImport 具名 .so 自动触发 EvaluateNativeModule
  │    │    ③ 裸 .so 路径与多 HSP pkgContextInfo 全模块镜像注册
  │    │    ④ Release 无 $debugLine 原生全树 Inspector 导出
  │    │    ⑤ 原生 NavigationRoute(routerMap) + appStartup + RenderService Skia 原位视频合成
  │    ├─ 内建宿主 NAPI 模块：hapsim_net（真 HTTPS/DNS）、hapsim_storage、hapsim_video、hapsim_loader
  │    └─ 零 CDP 调试协议、零 WebSocket 编解码开销：Skia 帧缓冲直通 DisplayBackend！
  │
  ├─ [3. 跨平台纯自研 Polyfill 层] polyfills/build/hapsim_polyfill.abc
  │    └─ 100% 独立编译，不合并任何华为专有 jsMockHmos.abc，macOS / Linux ARM64 共享同一份字节码
  │
  ├─ [4. 跨平台 ARM64 OHOS ELF 兼容层] native/elf/
  │    ├─ 通用三阶段 ld.so 加载器 + Shadow-RX（macOS 16KB 页）/ 零拷贝 mmap（Linux 4KB 页）
  │    ├─ musl ↔ Darwin / glibc 兼容层 + 真 CA 根证书 + DNS + Socket/Epoll + 真 FFRT + /dev/ashmem
  │    └─ 真 OH_NativeWindow + 开源 ANGLE Metal(macOS) / Mali-Mesa EGL(Linux) + OHAudio 实时时钟
  │
  └─ [5. 跨平台呈现层] DisplayBackend
       ├─ macOS ARM64：Cocoa NSWindow + 3-IOSurface 零拷贝直呈（免 JPEG 编解码！）+ 鼠键/触控板/粘贴
       └─ Linux ARM64：Headless / HFB1 SHM + 浏览器实时推流（serve）+ 可选 Mali GBM/Wayland/X11
```

### 相比当前过渡版（借用 DevEco）的 4 大直接收益
1. **彻底合法自包含、跨平台统一**：macOS ARM64 和 Linux ARM64 共享同一套开源 C++ 引擎与同一套运行逻辑，不再受限于“Linux ARM64 没有 DevEco Studio”。
2. **启动与帧率再翻倍**：去掉 `Previewer` 独立进程、去掉 `-d` 调试模式、去掉每帧 Skia → JPEG 编码 → WebSocket → ImageIO 解码的来回折腾，直接内存指针/IOSurface 零拷贝上屏。
3. **彻底消灭脆弱二进制补丁**：不再依赖 DevEco 特定版本的函数偏移（如 `0x589be4`、`0x588b18`、`slot=20`、`+0x330`），版本升级永不失效。
4. **无需任何签名魔改**：不再需要复制 `Previewer_adhoc` 或对抗 macOS Hardened Runtime。

---

## 三、分阶段实施路线（按 AI 时间评估）

### Stage 1：彻底剥离 `hms/previewer` 软链与 `jsMockHmos.abc`（AI 时间：约 30–60 分钟）
- **目标**：先斩断所有华为闭源 HMS 依赖（`hms/previewer`、`jsMockHmos.abc`、`hms/module/*.dylib`、`systemHsp/*.hsp`）。
- **具体动作**：
  1. 审计现有 8 大商业 App（微信/淘宝/拼多多/小红书/快手/抖音/美团/携程）实际触达的 `jsMockHmos.abc` 符号（大部分已被我们的 100 模块 `hapsim_polyfill.js` 覆盖），把剩余少量用到但尚未自研的 `@hms.*` 声明直接迁入 `polyfills/src/`；
  2. 修改 `polyfills/build_polyfill.py`：**不再读取/合并 `hms/previewer/apiMock/jsMockHmos.abc`**，输出 100% 独立、自包含的 `polyfills/build/hapsim_polyfill.abc`；
  3. 移除 `host/previewer_engine.py` 与 `prototypes/previewer/previewer_runtime.py` 对 `/Applications/DevEco-Studio.app/.../hms/previewer` 的软链和扫描；
  4. **验收**：在完全屏蔽 `hms/previewer` 的条件下，`test_polyfill.py` 全绿且 8 大商业 App 零回归。

### Stage 2：开源构建自包含 `hapsim-runtime`（macOS ARM64 + Linux ARM64）与源码级补丁（AI 时间：约 2–4 小时，主要耗时在首次拉取和 C++ 编译）
- **目标**：从 OpenHarmony 开源仓库（`arkcompiler/ets_runtime`、`foundation/arkui/ace_engine`、`foundation/ability/ability_runtime`、`foundation/arkui/napi`、`foundation/graphic/graphic_2d`、`base/global/resource_management`、`ide/tools/previewer`）独立构建出脱离 DevEco 的预编译运行时包，并打包开源字体、ICU 与开源 Google ANGLE（Metal）。
- **具体动作**：
  1. 维护一套极简补丁集 `runtime/patches/`（对应 5 项已验证的底层修复：shared-module 循环、`autoLazyImport` `.so`、裸 `.so` 路径、Release 无 `debugLine` Inspector、原位 `XComponent` 视频绘制钩子与 `NavigationRoute`/`appStartup` 原生支持），直接打在开源源码上；
  2. 编写 `scripts/build-runtime-bundle.sh`（支持在 macOS ARM64 本机编 `darwin-arm64`，在 `<rk3588-ip>` 等 Linux ARM64 机器或 `Dockerfile.arm64` 编 `linux-arm64`），同步编出独立的开源 `es2abc` 工具放入 `work/tools/`；
  3. 产出标准化预编译运行时归档：
     - `work/runtime/darwin-arm64/`（含开源 `libark_jsruntime.dylib`、`libace_compatible.dylib`、`libability_simulator.dylib`、开源 ANGLE `libEGL.dylib`/`libGLESv2.dylib`、开源 `icudt72l.dat` + Noto CJK 字体）；
     - `work/runtime/linux-arm64/`（同套 Linux ARM64 `.so` + 无头/GBM-Mali/llvmpipe 渲染后端）；
  4. `native/elf/ohos_media_gl.c` 改为从 `work/runtime/<os>-arm64/` 加载开源 ANGLE（macOS）或宿主机 Mali/Mesa（Linux），彻底删除 DevEco `libEGL.dylib` 路径引用。

### Stage 3：单进程原生引擎宿主 `runtime/hapsim_engine` 替换 `Previewer` 进程（AI 时间：约 1–2 小时）
- **目标**：用自研轻量 C++ 宿主 `libhapsim_engine.{dylib,so}` 直接在进程内调用开源 `AbilityRuntime::Simulator` + `AceContainer` + `libhapsim_elf`，彻底移除 `Previewer_adhoc`、`DYLD_INSERT_LIBRARIES` 注入、CDP 调试端口与 WebSocket JPEG 编解码。
- **具体动作**：
  1. 严格实现已有契约 [engine_abi.h](prototypes/previewer/engine_abi.h)（`hapsim_engine_{create,start,stop,send_touch,send_key,dump_tree,get_frame}`）；
  2. Skia 光栅化输出的 BGRA 帧直接零拷贝推给 `DisplayBackend`（macOS Cocoa IOSurface / Linux HFB1 SHM + `serve`）；
  3. 内置 `hapsim_net`（macOS 用 `NSURLSession`、Linux 用 `libcurl`）、`hapsim_storage`、`hapsim_video`、`hapsim_loader` 直接静态编译进宿主，不再走 dyld interpose。

### Stage 4：去 DevEco/SDK 强制门禁与双平台实机验收（AI 时间：约 30 分钟）
- **目标**：从代码、构建、运行三层锁死，杜绝任何 DevEco/SDK 依赖回流。
- **具体动作**：
  1. 新增 `scripts/check-no-deveco.sh`（纳入 CI 与 `./hapsim build`）：
     - 静态检查 `host/`、`native/`、`runtime/`、`polyfills/`、`linux/` 严禁出现 `DevEco-Studio`、`OpenHarmony/Sdk`、`Huawei/Sdk`、`jsMockHmos.abc` 硬编码路径；
     - 检查测试夹具 `.so` 交叉编译改用 `zig cc -target aarch64-linux-musl`（零 DevEco LLVM/sysroot 依赖）。
  2. **干净环境实机双平台验收**：
     - **macOS ARM64**：在不访问 `/Applications/DevEco-Studio.app` 与 `~/Library/OpenHarmony` 的隔离环境运行 `./hapsim`，验证 5 套自动化测试全绿 + 8 大商业 App（快手连刷视频、微信/拼多多/小红书/淘宝/携程登录、美团/抖音主界面）全部正常；
     - **Linux ARM64（实机 `<rk3588-ip>` RK3588 与纯净 Docker `linux/arm64`）**：直接部署 `hapsim` + `hapsim-runtime-linux-arm64.tar.gz`，验证零 DevEco/零 SDK 下单进程跑通商业 HAP + `./hapsim serve` 浏览器实时画面点击与刷视频。

---

## 四、给后续执行团队的 4 条硬纪律

1. **严禁新增任何指向 DevEco Studio / HM SDK / OpenHarmony SDK 本地安装路径的代码、软链或环境变量默认值。**
2. **运行时包自包含分发**：开源编译产物统一放入 `work/runtime/<os>-arm64/`（按平台发布独立 `.tar.gz`），像 `apksim` 下载 `android-all` 与 `gles` 一样支持一键 `./hapsim runtime install`。
3. **补丁源码化**：任何新发现的引擎/VM 兼容性问题，一律以 `runtime/patches/*.patch` 形式合入开源编译链，禁止再写针对特定闭源二进制偏移的机器码 patch。
4. **双平台同步门禁**：每一项新功能都必须同时通过 macOS ARM64 与 Linux ARM64（`<rk3588-ip>` 或 `zig cc` + `verify-linux-arm64.sh`）验证。
