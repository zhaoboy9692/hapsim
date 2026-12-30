# hapsim Cross-Platform `@ohos.*` / `@hms.*` Kit Polyfill Layer (v2.0 — Standalone, Zero-SDK)

本目录实现**100% 纯自研、零第三方 IDE / 闭源 SDK 依赖**、跨平台（**macOS ARM64 与 Linux ARM64 共享同一份 `PANDA\0\0\0` 字节码**）的 HarmonyOS `@ohos.*` 与 `@hms.*` Kit 运行时 Polyfill 层。

## 目录结构

| 文件 | 说明 |
| :--- | :--- |
| [src/hapsim_sendable.ts](polyfills/src/hapsim_sendable.ts) | 真 ArkTS Sendable 字节码层（`es2abc --target-api-version=12` 编译出原生 `callruntime.definesendableclass` 指令，零词法闭包捕获、经 `globalThis.__hs` 共享存储），实现 `collections.{Array,Map,Set,BitVector,ArrayBuffer,TypedArray}`、`ArkTSUtils.{locks.AsyncLock,ConditionVariable,SendableLruCache}`、`SendablePreferences`、`SendableContextHandle`、`SendableStartupTask` |
| [src/hapsim_polyfill.js](polyfills/src/hapsim_polyfill.js) | 纯 ES2020 跨平台 Polyfill 源码：覆盖 **77 个高频 `@ohos.*` + 59 个纯自研 `@hms.*`（共 136 模块，100% 覆盖 11 大商业 HAP 的全部 51 个 `@hms.*` 导入）**，内置 32KB ASCII 零工具链运行时配置槽，完整实现真联网 HTTP/WebSocket/RCP/`@ohos.net.socket` (TCP+TLS)、真沙箱 POSIX 磁盘直通 `@ohos.file.fs`（对接 `hapsim_storage.fs*Sync`，与 C++ ELF 共享真实目录/字节与秒级 `st_mtime`，并含 `/data/storage/el1/bundle/**` 只读 `Stat` 兜底）、真磁盘落盘 Preferences/RDB、纯 `BigInt` 真 RSA、HUKS AES-GCM/HMAC、原生 `XComponent` 视频流桥接、原子叶子宿主 ArkUI `Web` / `@ohos.web.webview` → macOS 原生 `WKWebView` 桥接（`width/height:'auto'` 自动撑满 + 微信 `libmmkv.so` 安全克隆包装开启官方 `xweb_debug_disable_xweb` 切换至原生 `WKWebView`）、`@ohos.promptAction` 防 `100001` 安全兜底、`globalThis.__getUIContext__(0)` 真原生 `UIContext`、ES6 词法 `ViewPU`/`ViewV2`、`globalThis.canIUse` 接管、`@ohos.taskpool` 宏任务分片、无条件降级 `localeCompare`/`Intl.Collator`、真实 `util.getHash`、RFC 4122 OAID、`inputMethod.getSetting().getAllInputMethodsSync`、原型链安全 `ResourceManager`/`Context`/`WindowStage`/`UIAbility`、通用进程内 `@ohos.worker` 与 `SafeProxy` + `[MISSING]` 遥测 |
| [build_polyfill.py](polyfills/build_polyfill.py) | 纯开源构建与零工具链打包脚本：开发期优先调用 `HAPSIM_ES2ABC` / `work/tools/es2abc` / `work/runtime/<os>-arm64/bin/es2abc` 编译 `build/hapsim_polyfill.abc` 与 `mock-config.json`；运行期提供 **`prepare_standalone_polyfill_dir()`**，通过 `patch_prebuilt_polyfill_abc()` 在 ~2ms 内原地将每个 App 的真实 `module.json` 元数据、`appStartup` 与视口尺寸打入 32KB 槽位并重算 Adler-32，**零外部软链、零运行期编译器依赖** |
| [build/hapsim_polyfill.abc](polyfills/build/hapsim_polyfill.abc) | 跨平台预编译 PANDA 字节码（**533,036 B**，`PANDA\0\0\0` v12.0.2.0 + `Adler-32` + 32KB 运行时配置槽），macOS ARM64 与 Linux ARM64 宿主直接共享 |
| `build/systemHsp/**/*.hsp` | 7 个纯开源自研最小 SystemHSP 包（总计 ~15KB，覆盖全部 11 大商业 HAP 的 10 个 `@bundle:` 系统 HSP 导入：`mapLibrary.hsp`、`HealthService.hsp`、`HealthStore.hsp`、`WearEngine.hsp`、`walletKit.hsp`、`interactivelivenessHsp.hsp`、`textReaderHsp.hsp`），零外部闭源软链 |
| [mock-config.json](polyfills/mock-config.json) | 独立模块覆写清单（**136 个模块**：77 `@ohos.*` + 59 `@hms.*`） |
| [tests/test_polyfill.py](polyfills/tests/test_polyfill.py) | 纯开源端到端自测：Step 1 验证预编译 `.abc`（魔数/Adler-32/32KB 槽位）、136 模块清单及**无 `es2abc` 零工具链模式**下 `prepare_standalone_polyfill_dir()` 产出零外部软链的独立目录；Step 2 使用纯 Python 生成的 `resources.index`（零 `restool` 依赖）在开源 OpenHarmony 6.0 ArkJS VM 内实跑 **41/41 项全量断言**（含真沙箱 POSIX 磁盘 `fs*Sync` 与 `promptAction` 安全兜底）+ 真实首帧 + `[MISSING]` 遥测 |

## 架构设计要点（v2.0 去 IDE / 去闭源 SDK 化）

1. **100% 独立纯自研，彻底剥离闭源 HMS 依赖**：
   - 不合并任何外部闭源字节码，不创建任何指向外部 SDK 的软链；
   - 全量自研补齐 11 大商业 HAP 实际引用的全部 51 个 `@hms.*` Kit（新增 35 个高频模块：`@hms.core.iap`、`@hms.core.liveview.*`、`@hms.core.scan.{customScan,detectBarcode}`、`@hms.core.map.*`、`@hms.mapservice.kit`、`@hms.core.appgalleryservice.{updateManager,commentManager}`、`@hms.core.payment.paymentService`、`@hms.filemanagement.filepreview`、`@hms.networkboost.{handover,netBoost}`、`@hms.security.{ifaa,securityAudit}`、`@hms.ai.*`、`@hms.carService.*`、`@hms.officeservice.*` 等，共 **59 `@hms.*` + 77 `@ohos.*` = 136 模块**）。
2. **运行期零工具链依赖（32KB PANDA 配置槽 2ms 原地注入）**：
   - `build/hapsim_polyfill.abc` 内置 32,768 字节纯 ASCII 配置槽（`__HAPSIM_CFG_BEGIN__`..`__HAPSIM_CFG_END__`）；
   - `prepare_standalone_polyfill_dir(out_dir, app_dir=..., width=..., height=..., density=...)` 直接拷贝预编译 `.abc`、原地写入 `module.json` 元数据 JSON 并重算 PANDA Header Adler-32，同时生成 `mock-config.json` 与 `runtime-config.json`；无 `es2abc` 的纯净 macOS / RK3588 Linux ARM64 机器 2ms 即刻开跑。
3. **100% 真联网、真落盘、真视频流与原型链安全加固**：
   - `@ohos.net.{http,webSocket}` & `@hms.collaboration.rcp` 直连 `hapsim_net` 真外网 TLS + 系统 CA（严禁假 200）；`@ohos.file.fs` 严格 EOF 且未知 fd 抛 EBADF `13900008`；
   - `installXComponentVideoBridge()` 对接 `hapsim_video` 解锁快手连续上下滑刷 1→2→3 条 1080×2340 高清真短视频；
   - `globalThis.__getUIContext__(0)` 真原生 `UIContext`、ES6 词法 `ViewPU`/`ViewV2`、`globalThis.canIUse` 接管、`@ohos.taskpool` 宏任务分片与原型链感知 `patchContextPrototype` 全面护航 8 大商业巨头。

## 构建与验收

```bash
# 1. 使用开源 work/tools/es2abc（或 HAPSIM_ES2ABC）重建 136 模块 polyfill 产物
python3 polyfills/build_polyfill.py

# 2. 纯零工具链校验（无需 es2abc，直接验证预编译 ABC + 32KB 槽位 + 生成独立目录）
python3 polyfills/build_polyfill.py --verify-only --standalone-out /tmp/hapsim_poly_standalone

# 3. 运行独立端到端测试（Step 1 零工具链独立包校验 + Step 2 开源 ArkJS VM 41/41 断言）
python3 polyfills/tests/test_polyfill.py
```
