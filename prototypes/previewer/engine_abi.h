/*
 * hapsim Cross-Platform ARM64 Engine ABI (macOS ARM64 & Linux ARM64)
 *
 * Platform-independent C ABI contract separating:
 *   - Host Shell / DisplayBackend (Cocoa+IOSurface on macOS; Headless/SHM/Web/EGL on Linux)
 *   - ArkUI / ArkTS Runtime Engine Backend:
 *       * macOS ARM64 backend: standalone open-source OpenHarmony runtime dylibs
 *           (libability_simulator.dylib + libace_compatible.dylib + libark_jsruntime.dylib
 *            + libace_napi.dylib + libpreviewer_window.dylib + libglfw_render_context.dylib)
 *       * Linux ARM64 backend: OHOS userspace ELF engine (L1) or native Linux ArkUI/ETS build (L2)
 *   - OHOS ARM64 ELF .so Loader (elf-musl-core) via NAPI module hook callback
 */

#ifndef HAPSIM_ENGINE_ABI_H
#define HAPSIM_ENGINE_ABI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HAPSIM_ENGINE_ABI_VERSION 1

typedef enum {
    HAPSIM_PIXEL_BGRA8888 = 0,
    HAPSIM_PIXEL_RGBA8888 = 1,
    HAPSIM_PIXEL_JPEG     = 2,
} hapsim_pixel_format_t;

typedef enum {
    HAPSIM_TOUCH_DOWN   = 0,
    HAPSIM_TOUCH_MOVE   = 1,
    HAPSIM_TOUCH_UP     = 2,
    HAPSIM_TOUCH_CANCEL = 3,
} hapsim_touch_action_t;

typedef enum {
    HAPSIM_KEY_DOWN = 0,
    HAPSIM_KEY_UP   = 1,
} hapsim_key_action_t;

typedef enum {
    HAPSIM_RUN_PAGE_MODE      = 0, /* AceAbility direct page load (fast preview) */
    HAPSIM_RUN_SIMULATOR_MODE = 1, /* AbilityRuntime::Simulator full EntryAbility lifecycle */
} hapsim_run_mode_t;

typedef struct {
    const char* module_name;  /* e.g. "entry", "map_hsp_module" */
    const char* bundle_name;  /* e.g. "com.example.app" */
    const char* package_name; /* npm/ohpm pkg name */
    const char* unpacked_dir; /* directory containing module.json, resources.index, ets/modules.abc */
    const char* hsp_file;     /* optional zipped .hsp path */
    const char* native_lib_dir; /* directory containing libs/arm64-v8a .so files */
} hapsim_module_spec_t;

/*
 * Frame delivery callback invoked by the engine whenever a new frame is composed.
 * Zero-copy raw BGRA/RGBA when hosted in-process via PreviewerWindow/UIContent,
 * or JPEG bytes when driven via out-of-process Previewer WebSocket transport.
 */
typedef void (*hapsim_frame_cb_t)(
    void* user_data,
    const uint8_t* data,
    size_t size,
    uint32_t width,
    uint32_t height,
    uint32_t stride,
    hapsim_pixel_format_t fmt,
    uint64_t timestamp_ns
);

/*
 * NAPI native .so resolution hook (connects Previewer/ArkTS runtime -> elf-musl-core).
 * Called when ArkTS executes `import foo from 'libfoo.so'` or `requireNapi(name, isApp)`
 * and no native host macOS/Linux module is registered in NativeModuleManager cache.
 *
 * The callback should:
 *   1. Locate `<native_lib_dir>/lib<module_name>.so` (or exact filename).
 *   2. Load it via `ohos_elf_dlopen()`.
 *   3. Forward any `napi_module_register()` triggered in `.init_array` to the host
 *      `libace_napi` `napi_module_register()` (with `nm_filename = ""` for cache hit).
 * Returns true if the module was loaded and registered into NativeModuleManager.
 */
typedef bool (*hapsim_napi_loader_cb_t)(
    void* user_data,
    const char* module_name,
    const char* relative_path,
    bool is_app_module
);

typedef struct {
    uint32_t abi_version;
    hapsim_run_mode_t run_mode;

    /* Primary entry HAP specification */
    hapsim_module_spec_t entry;

    /* Additional HSP / feature HAP modules */
    const hapsim_module_spec_t* extra_modules;
    size_t extra_module_count;

    /* Launch target */
    const char* ability_name;  /* e.g. "EntryAbility" */
    const char* ability_path;  /* e.g. "ets/entryability/EntryAbility.ets" */
    const char* initial_page;  /* e.g. "pages/Index" */

    /* Standalone runtime asset paths (anonymous union keeps ABI compatibility with Linux host) */
    union {
        const char* runtime_dir;       /* dir with libace_compatible, libark_jsruntime, fonts, icudt72l.dat */
        const char* previewer_bin_dir;
    };
    union {
        const char* polyfill_dir;      /* dir with standalone hapsim_polyfill.abc & mock-config.json */
        const char* hms_sdk_dir;
    };
    const char* mock_config_json;  /* optional mock-config.json path for custom JS overrides */
    const char* sandbox_data_dir;  /* maps /data/storage/el1|el2/base -> host work/data/<bundle> */

    /* Display configuration */
    uint32_t width_px;
    uint32_t height_px;
    uint32_t density_dpi;      /* e.g. 320 (2.0x), 480 (3.0x) */
    const char* device_type;   /* "phone", "tablet", "2in1", "wearable" */
    const char* color_mode;    /* "light" or "dark" */
    const char* language;      /* e.g. "zh_CN" */
    /* Render backend selection (aligned with HAPSIM_RENDER_BACKEND env):
     *   "auto" | "glfw-gl" (macOS Previewer) | "egl-surfaceless" | "egl-gbm" | "cpu-raster"
     */
    const char* render_backend;
    bool headless;

    /* Callbacks */
    hapsim_frame_cb_t on_frame;
    void* frame_user_data;
    hapsim_napi_loader_cb_t on_load_napi_so;
    void* napi_user_data;
} hapsim_engine_config_t;

typedef struct hapsim_engine hapsim_engine_t;

/* Lifecycle */
hapsim_engine_t* hapsim_engine_create(const hapsim_engine_config_t* cfg);
int  hapsim_engine_start(hapsim_engine_t* eng);
int  hapsim_engine_stop(hapsim_engine_t* eng);
void hapsim_engine_destroy(hapsim_engine_t* eng);

/* Input injection (coordinates in physical viewport pixels [0..width_px, 0..height_px]) */
int hapsim_engine_inject_touch(hapsim_engine_t* eng, hapsim_touch_action_t action, double x, double y, int32_t pointer_id);
int hapsim_engine_inject_wheel(hapsim_engine_t* eng, double x, double y, double delta_y);
int hapsim_engine_inject_key(hapsim_engine_t* eng, hapsim_key_action_t action, int32_t ohos_keycode, const char* key_str);
int hapsim_engine_inject_ime_codepoint(hapsim_engine_t* eng, uint32_t unicode_codepoint);
int hapsim_engine_inject_back(hapsim_engine_t* eng);

/* Runtime configuration updates */
int hapsim_engine_set_color_mode(hapsim_engine_t* eng, const char* mode); /* "light" | "dark" */
int hapsim_engine_set_resolution(hapsim_engine_t* eng, uint32_t width_px, uint32_t height_px, uint32_t density_dpi);

/* Introspection (caller must free returned UTF-8 JSON via hapsim_engine_free_str) */
char* hapsim_engine_dump_inspector_tree(hapsim_engine_t* eng);
void  hapsim_engine_free_str(char* s);

#ifdef __cplusplus
}
#endif

#endif /* HAPSIM_ENGINE_ABI_H */
