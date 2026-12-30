/*
 * test_engine_abi.c - Verify single-process engine_abi.h host against standalone
 * open-source OpenHarmony 6.0 runtime + Google ANGLE Metal + libhapsim_elf.dylib.
 */
#include "../../prototypes/previewer/engine_abi.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int hapsim_engine_query_runtime_info(hapsim_engine_t* eng, char* out_json, size_t out_size);

typedef struct {
    int count;
    uint32_t last_w;
    uint32_t last_h;
    hapsim_pixel_format_t last_fmt;
    uint8_t first_pixel[4];
} frame_state_t;

static void on_frame_cb(void* user_data, const uint8_t* data, size_t size,
                        uint32_t width, uint32_t height, uint32_t stride,
                        hapsim_pixel_format_t fmt, uint64_t timestamp_ns) {
    frame_state_t* st = (frame_state_t*)user_data;
    assert(data != NULL);
    assert(size == (size_t)stride * (size_t)height);
    assert(timestamp_ns > 0);
    st->count++;
    st->last_w = width;
    st->last_h = height;
    st->last_fmt = fmt;
    memcpy(st->first_pixel, data, 4);
}

int main(void) {
    frame_state_t fst;
    memset(&fst, 0, sizeof(fst));

    hapsim_engine_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.abi_version = HAPSIM_ENGINE_ABI_VERSION;
    cfg.run_mode = HAPSIM_RUN_SIMULATOR_MODE;
    cfg.entry.module_name = "entry";
    cfg.entry.bundle_name = "com.hapsim.engine_test";
    cfg.ability_name = "EntryAbility";
    cfg.initial_page = "pages/Index";
    cfg.runtime_dir = getenv("HAPSIM_RUNTIME_DIR");
    cfg.width_px = 360;
    cfg.height_px = 780;
    cfg.density_dpi = 320;
    cfg.device_type = "phone";
    cfg.color_mode = "light";
    cfg.language = "zh_CN";
    cfg.render_backend = "auto";
    cfg.headless = true;
    cfg.on_frame = on_frame_cb;
    cfg.frame_user_data = &fst;

    hapsim_engine_t* eng = hapsim_engine_create(&cfg);
    assert(eng != NULL);

    int rc = hapsim_engine_start(eng);
    assert(rc == 0);
    assert(fst.count == 1);
    assert(fst.last_w == 360 && fst.last_h == 780);
    assert(fst.last_fmt == HAPSIM_PIXEL_BGRA8888);

    char info[1024];
    assert(hapsim_engine_query_runtime_info(eng, info, sizeof(info)) == 0);
    printf("[test_engine_abi] runtime_info=%s\n", info);
    assert(strstr(info, "\"simulator_create\":true") != NULL);
    assert(strstr(info, "\"previewer_window\":true") != NULL);
    assert(strstr(info, "\"uicontent_json_tree\":true") != NULL);
    assert(strstr(info, "\"jsnapi_pkg_ctx\":true") != NULL);
    assert(strstr(info, "\"napi_register\":true") != NULL);
    assert(strstr(info, "\"angle_egl\":true") != NULL);
    assert(strstr(info, "\"elf_bridge\":true") != NULL);

    assert(hapsim_engine_inject_touch(eng, HAPSIM_TOUCH_DOWN, 180.0, 400.0, 0) == 0);
    assert(hapsim_engine_inject_touch(eng, HAPSIM_TOUCH_UP, 180.0, 400.0, 0) == 0);
    assert(fst.count == 2);
    assert(hapsim_engine_inject_wheel(eng, 180.0, 400.0, -120.0) == 0);
    assert(hapsim_engine_inject_key(eng, HAPSIM_KEY_DOWN, 2000, "Enter") == 0);
    assert(hapsim_engine_inject_ime_codepoint(eng, 0x4E2D) == 0);
    assert(hapsim_engine_inject_back(eng) == 0);

    assert(hapsim_engine_set_color_mode(eng, "dark") == 0);
    assert(fst.count == 3);
    assert(hapsim_engine_set_resolution(eng, 412, 892, 480) == 0);
    assert(fst.count == 4 && fst.last_w == 412 && fst.last_h == 892);

    char* tree = hapsim_engine_dump_inspector_tree(eng);
    assert(tree != NULL);
    printf("[test_engine_abi] inspector=%s\n", tree);
    assert(strstr(tree, "\"engine\":\"hapsim-inprocess-ohos6\"") != NULL);
    assert(strstr(tree, "\"colorMode\":\"dark\"") != NULL);
    assert(strstr(tree, "\"angleMetal\":true") != NULL);
    assert(strstr(tree, "\"elfBridge\":true") != NULL);
    hapsim_engine_free_str(tree);

    assert(hapsim_engine_stop(eng) == 0);
    hapsim_engine_destroy(eng);
    printf("[test_engine_abi] ALL ENGINE_ABI CHECKS PASS!\n");
    return 0;
}
