# hapsim 系统架构设计（对标 apksim，原生支持 macOS ARM64 & Linux ARM64）

> **目标**：打造与 [`apksim`](https://apksim.dev) 一致开发与自动化体验的**单进程、无虚拟机、无 KVM、无安装步骤**原生鸿蒙（HarmonyOS NEXT / OpenHarmony）`.hap` / `.hsp` 模拟器，原生运行于 **Apple Silicon Mac (macOS ARM64)** 以及 **各类 Linux ARM64 机器**（RK3588、ARM64 云服务器、Docker `linux/arm64`）。

---

## 1. 总体架构总览（6 层单进程模型）

```mermaid
flowchart TB
    subgraph L1["① 启动层 Launch & CLI"]
        CLI["./hapsim CLI\n(run / inspect / unpack / runtime / ctl / serve / mcp / build)"]
        Standby["Standby 预热池\n(Unix Socket + SCM_RIGHTS 交接)"]
        CLI --> Standby
    end

    subgraph L2["② 包解析与虚拟沙箱层 Package & Sandbox"]
        Parser["HAP / HSP / .app 解析器\nmodule.json + Restool resources.index\n多 HSP 拓扑依赖图 + CodeProtect 校验"]
        Sandbox["Stage 虚拟沙箱映射\n/data/storage/el1|el2 -> work/data/<bundle>/<slot>/\n.lock 数据槽锁 + work/tmp/<pid>/ 实例发现"]
        Parser --> Sandbox
    end

    subgraph L3["③ ArkTS / ArkUI 运行时宿主层 RuntimeEngine"]
        EngineABI["平台无关 RuntimeEngine / EngineABI\n(帧回调 / 输入注入 / UI 树 / 日志流)"]
        MacPrev["macOS: 独立开源 OpenHarmony 运行时\nwork/runtime/darwin-arm64/ (libability_simulator +\nlibace_compatible + libark_jsruntime + 开源 ANGLE)"]
        LinuxEng["Linux ARM64: 独立开源 ArkUI 引擎\nwork/runtime/linux-arm64/ + Mali/Mesa EGL"]
        Builtin["BuiltinHostEngine\n(跨平台可交互自检宿主壳)"]
        Polyfill["纯自研独立 @ohos.* / @hms.* Polyfill\npolyfills/build/hapsim_polyfill.abc (零闭源 mock)"]
        EngineABI --> MacPrev
        EngineABI --> LinuxEng
        EngineABI --> Builtin
        MacPrev --- Polyfill
        LinuxEng --- Polyfill
    end

    subgraph L4["④ 原生 ARM64 .so 加载层 ELF Loader + musl/NAPI Shim"]
        ELFCore["跨平台 ARM64 ELF Loader (native/elf/)\nPT_LOAD / DT_RELR / TLSDESC / IFUNC / 仓颉子目录搜索"]
        ShimMac["macOS 适配 (shim_darwin.c)\n16KB 页重排 / Apple 变参跳板 / libSystem\nsvc #0 & tpidr_el0 & ctr_el0 指令重写"]
        ShimLin["Linux ARM64 适配 (shim_linux.c)\n4KB 零拷贝 mmap / musl->glibc / 原生 syscall"]
        NAPI["NAPI & OHOS NDK 桥\nnapi_module_register / hilog / rawfile / EGL"]
        ELFCore --> ShimMac
        ELFCore --> ShimLin
        ELFCore --> NAPI
    end

    subgraph L5["⑤ 跨平台呈现与输入层 DisplayBackend"]
        DispABI["DisplayBackend 统一接口"]
        Cocoa["macOS ARM64: libhapsim_window.dylib\nCocoa NSWindow + 3-IOSurface 零拷贝环\n120fps CADisplayLink / 菜单 / 录屏 / ImageIO PNG"]
        Headless["Linux ARM64 / CI: Headless + SHM 后端\nBGRA 内存帧缓冲 / stdlib PNG / HFB1 共享内存\n-> Web 推流 (serve) / 可选 X11/Wayland"]
        DispABI --> Cocoa
        DispABI --> Headless
    end

    subgraph L6["⑥ 控制通道与 UI 自动化生态 Control & Ecosystem"]
        CtrlSrv["ControlServer\nTCP 127.0.0.1:PORT + Unix Socket\nping/info/shot/tree/nodes/tap/swipe/text/key/back/logs/claim/quit"]
        CtlCLI["./hapsim ctl\n(list / @SEL / PORT / apps / erase)"]
        MCP["./hapsim mcp\n(stdio JSON-RPC 2.0: 2025-11-25 & 2026-07-28)"]
        HDC["类 hdc 桥接规划\n(hdc-compat daemon / shell / bm / aa / hilog)"]
        CtlCLI --> CtrlSrv
        MCP --> CtrlSrv
        HDC -.规划.-> CtrlSrv
    end

    L1 --> L2 --> L3
    L3 <--> L4
    L3 --> L5
    L6 <--> L3
    L6 <--> L5
```

---

## 2. 与 `apksim` 的逐层精确对标

| 架构层次 | `apksim`（Android APK） | `hapsim`（HarmonyOS HAP/HSP） | 关键差异与适配策略 |
| :--- | :--- | :--- | :--- |
| **① 启动与预热** | `./apksim app.apk` + Standby JVM 池 (`SCM_RIGHTS` 交接终端与 APK) | `./hapsim app.hap` / `./hapsim /dir/of/haps` / `./hapsim app.app` + Standby ArkRuntime 预热池 | 鸿蒙大厂普遍为「1 Entry HAP + N Shared HSP」（如小红书 18 模块、京东 5 模块），CLI 原生支持目录自动发现、拓扑排序与明文优选去重 |
| **② 包解析与沙箱** | 二进制 `AndroidManifest.xml` (AXML) + `resources.arsc`；`/data/data/<pkg>` 映射到 `work/cache/data/<pkg>/<slot>/` | 明文 JSON `module.json` + Restool 二进制 `resources.index` + `layered_image.json` 图标；Stage 模型 `/data/storage/el1\|el2/{base,database,distributedfiles}` 映射到 `work/data/<bundle>/<slot>/` | 增加 CodeProtect 精准检测：因加密态前 60B 保留 `PANDA\0\0\0`，必须联合校验 `class_idx_off` 与 `adler32(abc[12:]) == hdr.checksum` |
| **③ 应用运行时** | DEX→JVM 字节码实时翻译 + AOSP API 37 + Robolectric Shadows | ArkTS `ets/modules.abc` (Panda 字节码) + 独立开源 ArkUI 运行时 (`work/runtime/<os>-arm64/`) + 纯自研 `hapsim_polyfill.abc` | 无需字节码翻译、零 IDE/SDK 依赖：macOS 与 Linux ARM64 共享统一 `EngineABI` 与自包含开源运行时包，通过 `./hapsim runtime status` 与 `scripts/check-no-deveco.sh` 门禁校验 |
| **④ 原生 ARM64 `.so`** | `native/elfloader.c` + Bionic→macOS/Linux Shim + JNI 桥 | `native/elf/` 跨平台 ARM64 ELF Loader + musl→macOS (`shim_darwin.c`) / Linux (`shim_linux.c`) + `napi_module_register` 桥 | 基于 1,764 个大厂 `.so` 审计：96.4% 为 4KB 页对齐（macOS 须匿名拷贝重排，Linux 4KB 可直接 mmap），24.6% 含 `DT_RELR`，并需递归搜索仓颉子目录 `libs/arm64-v8a/{ohos,runtime}/` |
| **⑤ 窗口与渲染** | macOS `native/simwindow.m` (Cocoa + 3-IOSurface + 120fps) + Linux Headless/Serve | 抽象 `DisplayBackend`：macOS 用 `native/window/libhapsim_window.dylib` (Cocoa + 3-IOSurface + 120fps + ImageIO PNG + H.264 录屏)；Linux 用 `HeadlessDisplayBackend` + HFB1 SHM 推流/可选 X11/Wayland | 完全分离呈现层与逻辑层，macOS headless 与 Linux ARM64 均零 GUI 依赖稳定运行 |
| **⑥ 控制与自动化** | `--control PORT` 行协议 + `ctl.py` + `mcp.py` + `adb` 设备桥 | `--control PORT\|auto` + `--control-unix PATH` + `./hapsim ctl` + `./hapsim mcp` + 类 `hdc` 桥接规划 | 命令名与语义与 `apksim` 高度一致（含防 CSRF 拒绝 HTTP、`claim` 写租约、`nodes`/`tree`/`shot`/`tap`/`swipe`/`text`/`key`/`back`/`settle`/`logs`/`events`） |

---

## 3. 核心交互时序（输入 → 引擎 → 呈现 → 截图）

```mermaid
sequenceDiagram
    participant Client as CLI / ctl / MCP / Mac Window
    participant Ctrl as ControlServer (TCP/Unix)
    participant Host as HapsimHost (Single Process)
    participant Eng as RuntimeEngine (ArkUI / Builtin)
    participant Disp as DisplayBackend (Cocoa+IOSurface / Headless+SHM)

    Client->>Ctrl: tap 220 410\n
    Ctrl->>Host: handle_command("tap", "220 410")
    Host->>Disp: set_cursor(220, 410, pressed=1)
    Host->>Eng: dispatch_touch("down", 220, 410)
    Host->>Eng: dispatch_touch("up", 220, 410)
    Eng-->>Host: state dirty = true
    Host->>Eng: render_frame() -> BGRA (W x H x 4)
    Host->>Disp: present_bgra(bgra, W, H, W*4)
    Note over Disp: macOS: copy to next IOSurface in 3-ring<br/>update CALayer.contents on main thread<br/>Linux: update memory FB & atomic HFB1 SHM
    Ctrl-->>Client: ok 220,410\n

    Client->>Ctrl: shot /tmp/out.png\n
    Ctrl->>Host: handle_command("shot", "/tmp/out.png")
    Host->>Disp: save_png("/tmp/out.png")
    Note over Disp: macOS: ImageIO lossless PNG<br/>Linux: pure-stdlib BGRA->RGBA PNG
    Ctrl-->>Client: ok /tmp/out.png 450x960\n
```

---

## 4. 模块边界接口规范（C ABI & JSON IPC）

为确保 `host-shell`、`previewer-re`、`elf-musl-core`、`linux-arm64` 四个子系统无需耦合源码即可直接拼接，规定以下三大稳定边界接口：

### 4.1 Display C ABI（`native/window/hapsim_window.h`，ABI v1）

所有 macOS 呈现后端（及未来 Linux C/C++ X11/Wayland 后端）遵循统一 C ABI：

```c
// 生命周期与事件循环
int      hapsim_win_abi_version(void);                    // 返回 1
int      hapsim_win_create(const HapsimWindowConfig *cfg); // headless=1 时完全不触碰 AppKit/WindowServer
void     hapsim_win_destroy(void);
void     hapsim_win_run_loop(void);                       // 阻塞主线程跑 [NSApp run]
void     hapsim_win_pump_events(int32_t timeout_ms);      // 非阻塞泵送事件
void     hapsim_win_stop(void);

// 帧呈现（线程安全，BGRA 32-bit 像素格式）
int      hapsim_win_present_bgra(const uint8_t *bgra, int32_t w, int32_t h, int32_t stride);
int      hapsim_win_present_jpeg(const uint8_t *jpeg_data, size_t jpeg_len); // ImageIO 硬件级 JPEG->IOSurface 解码（Previewer WS 直通）
int      hapsim_win_present_iosurface_id(uint32_t surface_id);               // macOS 跨渲染器零拷贝
int      hapsim_win_attach_shm(const char *shm_name, int32_t w, int32_t h);
int      hapsim_win_present_shm(void);
int      hapsim_win_set_shm_out(const char *path);                           // 同步原子输出 HFB1 帧文件供 `hapsim serve` 消费

// 截图与录屏
int      hapsim_win_save_png(const char *path);           // headless & windowed 通用
int      hapsim_win_copy_bgra(uint8_t *out, size_t cap, int32_t *w, int32_t *h);
int      hapsim_win_record_start(const char *path);       // .mp4 / .mov H.264
int64_t  hapsim_win_record_stop(void);

// 线程安全输入事件队列 (4096 环形缓冲 + condvar)
int      hapsim_win_post_event(int32_t type, float x, float y, float v);
int      hapsim_win_poll_event(HapsimEvent *out_ev);
uint64_t hapsim_win_wait_event(uint64_t seen_seq, int32_t timeout_ms);
```

Linux ARM64 跨进程共享帧缓冲协议（**HFB1**，供 `linux/` Web Streamer 与 X11/Wayland Viewer 消费）：
- 32 字节小端文件头：`magic="HFB1"`(4B) | `version=1`(u32) | `seq`(u64) | `width`(u32) | `height`(u32) | `stride`(u32) | `fourcc=0x42475241('BGRA')`(u32)
- 紧跟 `height * stride` 字节的 32-bit BGRA 像素数据，通过临时文件 `os.replace` 或 POSIX SHM 原子发布。

### 4.2 Runtime Engine ABI（已与 `prototypes/previewer/engine_abi.h` 精确对齐）

Python 宿主侧定义在 `host/runtime_iface.py` 的 `RuntimeEngine` 抽象基类，运行时包定位由 `host/runtime_manager.py` 统一负责（按 `HAPSIM_RUNTIME_DIR` → `work/runtime/<os>-arm64/` → `~/.hapsim/runtime/<os>-arm64/` 顺序查找，严禁任何 IDE/SDK 硬编码）；原生 C/C++ 引擎（macOS 与 Linux ARM64 开源 ArkUI 后端）统一实现 `prototypes/previewer/engine_abi.h`（`HAPSIM_ENGINE_ABI_VERSION = 1`）：

```c
// 帧回调：支持进程内零拷贝 BGRA8888/RGBA8888 以及进程外 Previewer WebSocket JPEG 流
typedef void (*hapsim_frame_cb_t)(
    void *user_data, const uint8_t *data, size_t size,
    uint32_t width, uint32_t height, uint32_t stride,
    hapsim_pixel_format_t fmt, uint64_t timestamp_ns);

// NAPI 原生 .so 解析钩子（桥接 ArkTS `import xxx from 'libfoo.so'` -> elf-musl-core）
typedef bool (*hapsim_napi_loader_cb_t)(
    void *user_data, const char *module_name, const char *relative_path, bool is_app_module);

// 生命周期、输入注入、配置更新与 Inspector 树导出
hapsim_engine_t *hapsim_engine_create(const hapsim_engine_config_t *cfg);
int   hapsim_engine_start(hapsim_engine_t *eng);
int   hapsim_engine_stop(hapsim_engine_t *eng);
void  hapsim_engine_destroy(hapsim_engine_t *eng);
int   hapsim_engine_inject_touch(hapsim_engine_t *eng, hapsim_touch_action_t action, double x, double y, int32_t pointer_id);
int   hapsim_engine_inject_wheel(hapsim_engine_t *eng, double x, double y, double delta_y);
int   hapsim_engine_inject_key(hapsim_engine_t *eng, hapsim_key_action_t action, int32_t ohos_keycode, const char *key_str);
int   hapsim_engine_inject_ime_codepoint(hapsim_engine_t *eng, uint32_t unicode_codepoint);
int   hapsim_engine_inject_back(hapsim_engine_t *eng);
int   hapsim_engine_set_color_mode(hapsim_engine_t *eng, const char *mode);
int   hapsim_engine_set_resolution(hapsim_engine_t *eng, uint32_t width_px, uint32_t height_px, uint32_t density_dpi);
char *hapsim_engine_dump_inspector_tree(hapsim_engine_t *eng);
void  hapsim_engine_free_str(char *s);
```

Linux ARM64 渲染后端环境变量约定（对接 `linux-arm64`）：`HAPSIM_RENDER_BACKEND=auto|egl-surfaceless|egl-gbm|cpu-raster`，适配 RK3588 Mali / Mesa llvmpipe / 无 GPU 容器。

独立开源运行时 + `libhapsim_bridge.dylib` 总装环境变量契约（`host/previewer_engine.py` ↔ `native/bridge/`）：
- `HAPSIM_RUNTIME_DIR`：自包含开源运行时包根目录（`work/runtime/<os>-arm64/`，含开源 ANGLE/ICU/Noto 字体/ArkUI 库）
- `DYLD_INSERT_LIBRARIES`：`native/bridge/build/libhapsim_bridge.dylib`
- `HAPSIM_ELF_LIB`：`native/elf/build/libhapsim_elf.dylib`
- `HAPSIM_APP_LIB_DIRS`：`:` 分隔的解包 HAP/HSP `libs/arm64-v8a`（含仓颉 `ohos/`、`runtime/`）路径列表
- `HAPSIM_BUNDLE_NAME`、`HAPSIM_MODULE_NAME`、`HAPSIM_ABILITY_NAME`、`HAPSIM_ALL_MODULES`：当前包与全模块列表
- `HAPSIM_ROUTER_MAP_JSON`、`HAPSIM_APP_STARTUP_JSON`：全模块 `routerMap` 与 `appStartup` 配置路径列表
- `HAPSIM_SANDBOX_DIR`、`HAPSIM_RAWFILE_ROOT`：Stage EL1/EL2 沙箱（含 `<sandbox>/el1/bundle/<module>.{hap,hsp}` 及 `.idea/previewer/el1/bundle/` 原包软链）与 `resources/rawfile` 目录
- `HAPSIM_FIX_RELEASE_INSPECTOR=1`：开启无 `$debugLine` 的 Release HAP 完整控件树修复
- `HAPSIM_POLYFILL_DIR` / `HAPSIM_POLYFILL_ABC`：纯自研独立 `@ohos.*`/`@hms.*` Polyfill 目录与 `.abc`（自动合并 `polyfills/mock-config.json` 至 `entry/mock-config.json`）
- **OhmUrl 自动兼容规则**：`host/previewer_engine.py` 扫描 `ets/modules.abc` 是否含 `<bundleName>&`，仅对 Normalized OhmUrl 包自动补齐缺失的 `pkgContextInfo.json`，对旧式 OhmUrl（如华为计算器 `bundle/module/ets/...`）严格保持不误生，防止 `TransformToNormalizedOhmUrl` 破坏入口解析。

### 4.3 Native ELF Loader C ABI（已与 `native/elf/ohos_elf.h` 精确对齐）

定义于 `native/elf/ohos_elf.h`（产物路径自动兼容 `native/elf/build/libhapsim_elf.{dylib,so}` 与 `native/elf/libohos_elf.{dylib,so}`），由宿主 `ElfLoaderBridge` 及 `hapsim_napi_loader_cb_t` 回调调用：

```c
int   ohos_elf_init(void);
int   ohos_elf_add_search_dir(const char *dir);                      // 含 libs/arm64-v8a/ 及仓颉 ohos/、runtime/
int   ohos_elf_map_library(const char *soname, const char *host_path);
int   ohos_elf_add_path_map(const char *virtual_prefix, const char *host_prefix); // 映射 /data/storage/el1|el2
void  ohos_elf_set_process_name(const char *bundle_name);
OhosElfModule *ohos_elf_load(const char *path, char *err, size_t errlen);
void *ohos_elf_dlopen(const char *name, int flags);
void *ohos_elf_dlsym(void *handle, const char *symbol);
int   ohos_elf_dlclose(void *handle);
int   ohos_elf_close(OhosElfModule *mod);

// NAPI & NDK 桥接
int   ohos_napi_bind_host_dylib(const char *dylib_path);
int   ohos_napi_register_host_table(const OhosNapiSymEntry *entries, size_t count);
void  ohos_napi_set_register_observer(ohos_napi_register_observer cb, void *user_data);
void  ohos_hilog_set_callback(ohos_hilog_callback cb, void *user_data);
int   ohos_rawfile_set_root(const char *dir);
```

---

## 5. 包解析、虚拟沙箱与 Standby 预热池设计

### 5.1 包解析与多 HSP 拓扑图（`host/hap_parser.py`）
- **支持格式**：单 `.hap` / `.hsp`、多包目录、`.app` 嵌套归档、已解压模块目录。
- **元数据与资源**：解析明文 `module.json` 和二进制 Restool `resources.index`（支持 `KEYS`/`IDSS`/`RecordItem` 多配置匹配，自动解出中文应用名、页面列表、`layered_image.json` 分层图标的前景/背景 PNG/WebP）。
- **CodeProtect 加密检测**：检验 `PANDA\0\0\0` 魔数 + `class_idx_off` 偏移表合法性 + 全量 `zlib.adler32(abc[12:]) == header.checksum` + `encrypt/metadata.info` (`HCIF`) 偏移解析，区分 `plaintext` / `decrypted` / `encrypted_codeprotect` / `encrypted_unknown` / `no_abc`。
- **目录智能去重与拓扑加载**：同目录同时存在加密原包和 `.decrypted.signed.hap` 时自动优选明文版本并汇报被跳过的重复包；按 `dependencies` 拓扑排序（Shared HSP 优先，Entry HAP 垫底），标记缺失的本地或外部 HSP。

### 5.2 Stage 模型虚拟沙箱（`host/sandbox.py`）
- 每个应用数据隔离在 `work/data/<bundleName>/<slot>/`，通过 `fcntl.lockf` 在 `.lock` 加排他锁；支持多实例自动分配 `default`、`instance-1`... 以及 `--fresh` 重置。
- 标准映射表：
  - `/data/storage/el1/base` → `work/data/<bundle>/<slot>/el1/base`
  - `/data/storage/el1/database` → `work/data/<bundle>/<slot>/el1/database`
  - `/data/storage/el1/bundle` → `work/unpacked/<bundle>`
  - `/data/storage/el2/base` → `work/data/<bundle>/<slot>/el2/base`
  - `/data/storage/el2/database` → `work/data/<bundle>/<slot>/el2/database`
  - `/data/storage/el2/distributedfiles` → `work/data/<bundle>/<slot>/el2/distributedfiles`
- 运行实例信息发布到 `work/tmp/<pid>/`（`control.port`、`control.sock`、`launch.info`），支持 `hapsim ctl list` / `@SEL` 免端口控制。

### 5.3 Standby 预热池规划（二期性能加速）
- 对标 `apksim` 的 Standby 机制：后台预热进程提前完成开源 `libark_jsruntime` + `libace_compatible` + 纯自研 `hapsim_polyfill.abc` 初始化后休眠监听 `$TMPDIR/hapsim-standby-<hash>.sock`。
- 冷启动只需约 1~2s；热启动由轻量 C 客户端通过 `SCM_RIGHTS` 传递 HAP 路径、选项及 stdin/stdout/stderr fd，目标将首帧时间压低至 **200~400ms**，随后异步补齐下一个空闲 standby。

---

## 6. 控制通道、MCP 与类 `hdc` 生态

### 6.1 控制通道命令集（`host/control_server.py`）
监听 `127.0.0.1:<port>`（支持 `--control auto` 随机端口）与可选 `--control-unix <path>`，采用单行文本请求/响应协议，自动拦截 HTTP 请求以防浏览器 CSRF，并支持 `claim` 写租约隔离多客户端并发操作：

- **探活与自省**：`ping`、`info`、`stats`、`settle`、`logs [N|clear]`、`events [SINCE]`
- **截图与录屏**：`shot [FILE.png]`、`record [start FILE|stop]`
- **UI 树与交互**：`nodes`、`tree [json]`、`viewtree`、`tap X Y`、`tap-text TEXT`、`swipe X1 Y1 X2 Y2 [MS]`、`drag ...`、`wheel X Y DELTA`、`text STR`、`type STR`、`key NAME [N]`、`back`、`home`
- **设备与窗口控制**：`launch ABILITY`、`appearance dark|light|toggle`、`rotate left|right|portrait|landscape`、`device NAME|WxH[@scale]`、`window [front|nofocus|background|minimize|hide|float on|off]`、`claim [--force|status|use ID|release]`、`quit`

### 6.2 MCP Server（`host/mcp_server.py`）
- 通过 `./hapsim mcp --apps DIR [--out DIR] [--max 2] [--window]` 启动 stdio JSON-RPC 2.0 服务。
- 同时兼容 MCP `2026-07-28`（`server/discover`）与 `2025-11-25` / `2025-06-18`（`initialize`），暴露 13 个工具：`launch`, `instances`, `quit`, `tap`, `type`, `key`, `swipe`, `back`, `nodes`, `inspect`, `screenshot`, `logs`, `device`。
- 严格安全边界：`launch` 拒绝 `--apps` 白名单外的任意路径，截图仅允许写入 `--out`。

### 6.3 类 `hdc` 桥接规划（后续里程碑）
对标 `apksim` 的 `adb` 虚拟设备桥，后续将提供 `hapsim hdc` 兼容层，把常见 HarmonyOS 开发/测试工具命令透明映射到控制通道与沙箱：
- `hdc list targets` → 列出当前运行的 `hapsim` 实例（如 `hapsim-127.0.0.1:7400`）
- `hdc shell aa start -b <bundle> -a <ability>` → 路由至 `launch <ability>`
- `hdc shell uitest dumpLayout` / `uitest uiInput click X Y` → 路由至 `tree json` / `tap X Y`
- `hdc shell snapshot_display -f <file>` → 路由至 `shot`
- `hdc shell hilog` → 流式订阅宿主 `logs`
- `hdc file send/recv` → 直接读写虚拟沙箱 `work/data/<bundle>/<slot>/`
