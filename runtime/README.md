# `runtime/` — OpenHarmony 独立开源运行时构建与单进程宿主

本目录承载 `hapsim` 彻底脱离外部 IDE 与闭源 SDK 后的独立开源运行时基础设施（详见 [STANDALONE_NO_DEVECO_PLAN.md](../docs/STANDALONE_NO_DEVECO_PLAN.md)）。

## 目录结构

```text
runtime/
├── build-openharmony-runtime.sh        # 一键组装/源码构建/补丁校验/验收打包脚本
├── assets/
│   └── fontconfig_opensource.json      # 开源 Noto Sans CJK SC + Noto Sans Latin 字体配置
├── patches/                            # 7 份针对 OpenHarmony-6.0-Release 源码的 unified diff 补丁
│   ├── 01-ets_runtime-lazy-execute-module-no-abort.patch
│   ├── 02-ets_runtime-lazy-native-exports.patch
│   ├── 03-ets_runtime-bare-so-path-helper.patch
│   ├── 04-ace_engine-release-inspector-tree.patch
│   ├── 05-graphic_2d-rs-render-node-video-hook.patch
│   ├── 06-ability_runtime-standalone-polyfill-and-hsp.patch
│   └── 07-ide_previewer-stage-context-null-guard.patch
└── hapsim_engine/                      # 单进程 C++ 宿主（实现 prototypes/previewer/engine_abi.h）
    ├── hapsim_engine.cpp
    ├── test_engine_abi.c
    └── Makefile
```

## 常用命令

```bash
# 1. 一键组装纯开源独立运行时到 work/runtime/darwin-arm64/ 与 work/tools/
bash runtime/build-openharmony-runtime.sh

# 2. 校验 work/runtime/darwin-arm64/（含 es2abc 编译 PANDA 验证 + ANGLE Metal glReadPixels）
bash runtime/build-openharmony-runtime.sh --verify

# 3. 拉取 OpenHarmony-6.0-Release 开源参考源码并验证全部 6 份源码补丁 git apply --check
bash runtime/build-openharmony-runtime.sh --check-patches

# 4. 编译并验证单进程引擎宿主 (libhapsim_engine.dylib + test_engine_abi)
make -C runtime/hapsim_engine clean test

# 5. 打包可分发运行时压缩包 work/runtime/hapsim-runtime-<os>-arm64.tar.gz
bash runtime/build-openharmony-runtime.sh --pack
```

## 开源组件与许可证

| 组件 | 版本 | 开源协议 | 用途 |
| :--- | :--- | :--- | :--- |
| OpenHarmony Runtime (`libace_compatible`, `libark_jsruntime`, `libability_simulator`, `libace_napi`, `librender_service_*`, `es2abc`, `restool`, `resources/`) | `6.0-Release` | Apache-2.0 | ArkUI / ArkTS Stage 引擎、系统主题资源与字节码工具 |
| Google ANGLE (Metal 后端 `libEGL.dylib`, `libGLESv2.dylib`) | `chromium-7151_rev2` | BSD-3-Clause | macOS Apple Silicon Metal 离屏 EGL/GLESv3 GPU 渲染 |
| Unicode ICU Data (`icudt72l.dat`) | `release-72-1` | Unicode-DFS-2016 | 国际化/文本断行/日历数据 |
| Google Noto Sans CJK SC & Noto Sans Latin | `main` | SIL OFL-1.1 | 中日韩与西文开源字体 |
