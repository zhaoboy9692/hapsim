/*
 * linux_engine_cli.c — Standalone CLI driver & self-test for libhapsim_linux_engine.so
 * (EngineABI v1 on Linux ARM64).
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcomment"
#include "../../prototypes/previewer/engine_abi.h"
#pragma GCC diagnostic pop

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const char *hapsim_linux_engine_mode(const hapsim_engine_t *eng);
extern int hapsim_linux_engine_load_napi_so(hapsim_engine_t *eng, const char *module_name, const char *so_path);

typedef struct {
    int count;
    size_t last_size;
    uint32_t last_w;
    uint32_t last_h;
} FrameCounter;

static void on_frame(void *ud, const uint8_t *data, size_t size, uint32_t w, uint32_t h,
                     uint32_t stride, hapsim_pixel_format_t fmt, uint64_t ts) {
    (void)data; (void)stride; (void)fmt; (void)ts;
    FrameCounter *fc = (FrameCounter *)ud;
    fc->count++;
    fc->last_size = size;
    fc->last_w = w;
    fc->last_h = h;
}

int main(int argc, char **argv) {
    const char *unpacked = (argc > 1 && argv[1][0]) ? argv[1] : "";
    const char *test_so  = (argc > 2 && argv[2][0]) ? argv[2] : "";

    FrameCounter fc = {0};
    hapsim_engine_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.abi_version = HAPSIM_ENGINE_ABI_VERSION;
    cfg.run_mode = HAPSIM_RUN_SIMULATOR_MODE;
    cfg.entry.module_name = "entry";
    cfg.entry.bundle_name = "com.hapsim.linux.selftest";
    cfg.entry.unpacked_dir = unpacked;
    cfg.ability_name = "EntryAbility";
    cfg.width_px = 360;
    cfg.height_px = 780;
    cfg.density_dpi = 320;
    cfg.device_type = "phone";
    cfg.color_mode = "light";
    cfg.language = "zh_CN";
    cfg.render_backend = "auto";
    cfg.headless = true;
    cfg.on_frame = on_frame;
    cfg.frame_user_data = &fc;

    hapsim_engine_t *eng = hapsim_engine_create(&cfg);
    if (!eng) {
        fprintf(stderr, "[FAIL] hapsim_engine_create returned NULL\n");
        return 1;
    }
    if (hapsim_engine_start(eng) != 0) {
        fprintf(stderr, "[FAIL] hapsim_engine_start failed\n");
        hapsim_engine_destroy(eng);
        return 2;
    }

    if (test_so[0]) {
        int rc = hapsim_linux_engine_load_napi_so(eng, "test_native", test_so);
        printf("[INFO] load_napi_so(%s) rc=%d\n", test_so, rc);
    }

    hapsim_engine_set_color_mode(eng, "dark");
    hapsim_engine_inject_touch(eng, HAPSIM_TOUCH_DOWN, 180.0, 240.0, 0);
    hapsim_engine_inject_touch(eng, HAPSIM_TOUCH_UP, 180.0, 240.0, 0);
    hapsim_engine_inject_ime_codepoint(eng, 'H');
    hapsim_engine_inject_back(eng);

    char *tree = hapsim_engine_dump_inspector_tree(eng);
    printf("[PASS] engine_mode=%s frames=%d (%ux%u, %zuB)\n",
           hapsim_linux_engine_mode(eng), fc.count, fc.last_w, fc.last_h, fc.last_size);
    printf("[PASS] inspector_tree=%s\n", tree ? tree : "<null>");
    hapsim_engine_free_str(tree);

    hapsim_engine_destroy(eng);
    return (fc.count >= 4) ? 0 : 3;
}
