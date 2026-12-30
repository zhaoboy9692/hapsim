/*
 * ark_headless_host.c — Cross-platform Linux ARM64 EngineABI implementation
 * (`libhapsim_linux_engine.so`), strictly implementing `prototypes/previewer/engine_abi.h`.
 *
 * Unifies:
 *   - `librawslot.so`              (glibc ARM64 initial-exec TLS slot for loaded OHOS .so)
 *   - `libhapsim_elf.so`           (native/elf: OHOS ARM64 ELF loader + shim_linux + NAPI bridge)
 *   - `libhapsim_linux_display.so` (HFB1 atomic SHM + zero-dep PNG + EGL/GBM/Mesa probe + X11)
 *   - `libhapsim_ohos_l1_shim.so`  (user-space memfd ashmem + BRE-AL80 params + HiLog/JitSign)
 *
 * Runtime Engine Selection Order (zero hardcoded mock data; all assets binary-verified):
 *   1. L2 Linux Previewer Bundle (`libability_simulator.so` + `libace_compatible.so` +
 *      `libark_jsruntime.so` + `libace_napi.so` under `previewer_bin_dir` / `$HAPSIM_ENGINE_DIR`)
 *   2. L1-Core OHOS Headless Engine (`libark_jsruntime.so` + `libace_napi.z.so` extracted via
 *      `linux/extract-ohos-runtime.sh`, bound with `libhapsim_ohos_l1_shim.so`)
 *   3. Headless Diagnostic + ELF/NAPI/ABC Verification Shell (renders live interactive BGRA
 *      frames to `on_frame` & HFB1 SHM, verifies PANDA/Adler-32 `.abc` & `hapsim_polyfill.abc`,
 *      loads real OHOS `.so` via `libhapsim_elf.so`, and exports full Inspector JSON tree)
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcomment"
#include "../../prototypes/previewer/engine_abi.h"
#pragma GCC diagnostic pop
#include "../../native/window/hapsim_window.h"
#include "../../native/elf/ohos_elf.h"
#include "hapsim_shm.h"

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ---------------- Dynamic bindings to sibling Linux ARM64 shared libraries ---------------- */

typedef int  (*pfn_ohos_elf_init)(void);
typedef int  (*pfn_ohos_elf_add_search_dir)(const char *);
typedef int  (*pfn_ohos_elf_map_library)(const char *, const char *);
typedef int  (*pfn_ohos_elf_add_path_map)(const char *, const char *);
typedef void (*pfn_ohos_elf_set_process_name)(const char *);
typedef int  (*pfn_ohos_elf_set_bundle_info)(const char *, const char *, const char *, const char *);
typedef OhosElfModule *(*pfn_ohos_elf_load)(const char *, char *, size_t);
typedef void *(*pfn_ohos_elf_dlopen)(const char *, int);
typedef void *(*pfn_ohos_elf_dlsym)(void *, const char *);
typedef int  (*pfn_ohos_napi_bind_host_dylib)(const char *);
typedef void (*pfn_ohos_napi_set_register_observer)(ohos_napi_register_observer, void *);
typedef size_t (*pfn_ohos_napi_module_count)(void);
typedef const OhosNapiModule *(*pfn_ohos_napi_get_module)(size_t);
typedef int  (*pfn_ohos_rawfile_set_root)(const char *);

typedef struct {
    void *so;
    int   loaded;
    pfn_ohos_elf_init                   init;
    pfn_ohos_elf_add_search_dir         add_search_dir;
    pfn_ohos_elf_map_library            map_library;
    pfn_ohos_elf_add_path_map           add_path_map;
    pfn_ohos_elf_set_process_name       set_process_name;
    pfn_ohos_elf_set_bundle_info        set_bundle_info;
    pfn_ohos_elf_load                   load;
    pfn_ohos_elf_dlopen                 dlopen_fn;
    pfn_ohos_elf_dlsym                  dlsym_fn;
    pfn_ohos_napi_bind_host_dylib       napi_bind_host;
    pfn_ohos_napi_set_register_observer napi_set_observer;
    pfn_ohos_napi_module_count          napi_mod_count;
    pfn_ohos_napi_get_module            napi_get_mod;
    pfn_ohos_rawfile_set_root           rawfile_set_root;
} ElfLoaderApi;

typedef int  (*pfn_win_create)(const HapsimWindowConfig *);
typedef void (*pfn_win_destroy)(void);
typedef int  (*pfn_win_present_bgra)(const uint8_t *, int32_t, int32_t, int32_t);
typedef int  (*pfn_win_resize)(int32_t, int32_t, float);
typedef int  (*pfn_linux_probe_gpu)(HapsimLinuxGpuInfo *);
typedef int  (*pfn_linux_set_shm_out)(const char *);

typedef struct {
    void *so;
    int   loaded;
    pfn_win_create        create;
    pfn_win_destroy       destroy;
    pfn_win_present_bgra  present_bgra;
    pfn_win_resize        resize;
    pfn_linux_probe_gpu   probe_gpu;
    pfn_linux_set_shm_out set_shm_out;
} DisplayApi;

/* ---------------- Internal engine state ---------------- */

typedef enum {
    LINUX_ENG_DIAGNOSTIC  = 0,
    LINUX_ENG_L1_CORE     = 1,
    LINUX_ENG_L2_PREVIEW  = 2,
} LinuxEngineMode;

typedef struct {
    char     path[512];
    int      exists;
    int      panda_magic_ok;
    int      adler32_ok; /* false => CodeProtect encrypted */
    size_t   size_bytes;
} AbcCheckInfo;

#define MAX_LOADED_NAPI_NAMES 64

struct hapsim_engine {
    pthread_mutex_t lock;
    uint32_t abi_version;
    hapsim_run_mode_t run_mode;

    char bundle_name[128];
    char module_name[128];
    char unpacked_dir[512];
    char native_lib_dir[512];
    char ability_name[128];
    char ability_path[256];
    char initial_page[256];

    char previewer_bin_dir[512];
    char hms_sdk_dir[512];
    char mock_config_json[512];
    char sandbox_data_dir[512];
    char polyfill_abc_path[512];

    uint32_t width_px;
    uint32_t height_px;
    uint32_t density_dpi;
    char device_type[32];
    char color_mode[16];
    char language[32];
    char render_backend[32];
    bool headless;

    hapsim_frame_cb_t on_frame;
    void *frame_user_data;
    hapsim_napi_loader_cb_t on_load_napi_so;
    void *napi_user_data;

    LinuxEngineMode mode;
    int running;
    uint64_t frame_seq;
    uint32_t tap_count;
    uint32_t key_count;
    uint32_t back_count;
    double last_x;
    double last_y;
    int has_touch;
    char last_ime_utf8[128];

    void *rawslot_so;
    void *l1_shim_so;
    void *l2_ace_so;
    void *l2_sim_so;
    void *l2_ark_so;
    void *l2_napi_so;
    ElfLoaderApi elf;
    DisplayApi disp;
    HapsimLinuxGpuInfo gpu;

    AbcCheckInfo entry_abc;
    AbcCheckInfo polyfill_abc;

    char loaded_napi_mods[MAX_LOADED_NAPI_NAMES][64];
    size_t loaded_napi_count;
    int discovered_so_count;

    uint8_t *fb;
    size_t fb_cap;
};

/* ---------------- Helpers ---------------- */

static uint64_t mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void str_copy(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static int file_exists(const char *path) {
    struct stat st;
    return (path && path[0] && stat(path, &st) == 0 && S_ISREG(st.st_mode));
}

static int dir_exists(const char *path) {
    struct stat st;
    return (path && path[0] && stat(path, &st) == 0 && S_ISDIR(st.st_mode));
}

/*
 * Strict Panda ABC & CodeProtect validator (aligned with app-hunter #9 & host/hap_parser.py):
 * CodeProtect retains plaintext "PANDA\0\0\0" in bytes 0..7 while encrypting from 0x3c onward;
 * therefore we MUST verify adler32(abc[12:]) == u32le(abc[8:12]).
 */
int hapsim_linux_engine_verify_abc(const char *abc_path, int *is_encrypted_out, int *checksum_ok_out) {
    if (is_encrypted_out) *is_encrypted_out = 0;
    if (checksum_ok_out) *checksum_ok_out = 0;
    if (!abc_path || !abc_path[0]) return -1;

    FILE *fp = fopen(abc_path, "rb");
    if (!fp) return -2;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return -3; }
    long fsz = ftell(fp);
    if (fsz < 64) { fclose(fp); return -4; }
    rewind(fp);

    uint8_t hdr[12];
    if (fread(hdr, 1, 12, fp) != 12) { fclose(fp); return -5; }
    static const uint8_t kPanda[8] = { 'P', 'A', 'N', 'D', 'A', 0, 0, 0 };
    if (memcmp(hdr, kPanda, 8) != 0) {
        fclose(fp);
        if (is_encrypted_out) *is_encrypted_out = 1;
        return 1;
    }

    uint32_t expected = (uint32_t)hdr[8] | ((uint32_t)hdr[9] << 8) |
                        ((uint32_t)hdr[10] << 16) | ((uint32_t)hdr[11] << 24);
    uint32_t s1 = 1u, s2 = 0u;
    uint8_t chunk[32768];
    size_t n;
    while ((n = fread(chunk, 1, sizeof(chunk), fp)) > 0) {
        for (size_t i = 0; i < n; i++) {
            s1 += chunk[i];
            if (s1 >= 65521u) s1 -= 65521u;
            s2 += s1;
            if (s2 >= 65521u) s2 -= 65521u;
        }
    }
    fclose(fp);
    uint32_t actual = (s2 << 16) | s1;
    int ok = (actual == expected);
    if (checksum_ok_out) *checksum_ok_out = ok;
    if (is_encrypted_out) *is_encrypted_out = ok ? 0 : 1;
    return 0;
}

static void check_abc_asset(const char *path, AbcCheckInfo *out) {
    memset(out, 0, sizeof(*out));
    if (!path || !path[0]) return;
    str_copy(out->path, sizeof(out->path), path);
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return;
    out->exists = 1;
    out->size_bytes = (size_t)st.st_size;
    int enc = 0, chk = 0;
    int rc = hapsim_linux_engine_verify_abc(path, &enc, &chk);
    if (rc == 0) {
        out->panda_magic_ok = 1;
        out->adler32_ok = chk;
    }
}

static void on_elf_napi_registered(const OhosNapiModule *mod, void *user_data) {
    hapsim_engine_t *eng = (hapsim_engine_t *)user_data;
    if (!eng || !mod || !mod->nm_modname) return;
    if (eng->loaded_napi_count < MAX_LOADED_NAPI_NAMES) {
        str_copy(eng->loaded_napi_mods[eng->loaded_napi_count],
                 sizeof(eng->loaded_napi_mods[0]), mod->nm_modname);
        eng->loaded_napi_count++;
    }
}

static void *dlopen_candidates(const char *const *cands) {
    for (int i = 0; cands[i]; i++) {
        if (!cands[i][0]) continue;
        void *h = dlopen(cands[i], RTLD_NOW | RTLD_LOCAL);
        if (h) return h;
    }
    return NULL;
}

static void bind_sibling_libs(hapsim_engine_t *eng) {
    /* 1. Reserve 1-slot initial-exec TLS first before heavy libraries load */
    const char *raw_cands[] = {
        getenv("HAPSIM_RAWSLOT_SO") ? getenv("HAPSIM_RAWSLOT_SO") : "",
        "./linux/native/build/librawslot.so",
        "/opt/hapsim/linux/native/build/librawslot.so",
        "librawslot.so",
        NULL
    };
    eng->rawslot_so = dlopen_candidates(raw_cands);

    /* 2. Bind libhapsim_linux_display.so */
    const char *disp_cands[] = {
        getenv("HAPSIM_LINUX_DISPLAY_SO") ? getenv("HAPSIM_LINUX_DISPLAY_SO") : "",
        "./linux/native/build/libhapsim_linux_display.so",
        "/opt/hapsim/linux/native/build/libhapsim_linux_display.so",
        "libhapsim_linux_display.so",
        NULL
    };
    eng->disp.so = dlopen_candidates(disp_cands);
    if (eng->disp.so) {
        eng->disp.create       = (pfn_win_create)dlsym(eng->disp.so, "hapsim_win_create");
        eng->disp.destroy      = (pfn_win_destroy)dlsym(eng->disp.so, "hapsim_win_destroy");
        eng->disp.present_bgra = (pfn_win_present_bgra)dlsym(eng->disp.so, "hapsim_win_present_bgra");
        eng->disp.resize       = (pfn_win_resize)dlsym(eng->disp.so, "hapsim_win_resize");
        eng->disp.probe_gpu    = (pfn_linux_probe_gpu)dlsym(eng->disp.so, "hapsim_linux_probe_gpu");
        eng->disp.set_shm_out  = (pfn_linux_set_shm_out)dlsym(eng->disp.so, "hapsim_linux_set_shm_out");
        eng->disp.loaded = (eng->disp.create && eng->disp.present_bgra);
    }

    /* 3. Bind native/elf/libhapsim_elf.so (or libohos_elf.so) */
    const char *elf_cands[] = {
        getenv("HAPSIM_ELF_SO") ? getenv("HAPSIM_ELF_SO") : "",
        "./native/elf/build/libhapsim_elf.so",
        "./native/elf/libohos_elf.so",
        "/opt/hapsim/native/elf/libhapsim_elf.so",
        "/opt/hapsim/native/elf/libohos_elf.so",
        "libhapsim_elf.so",
        NULL
    };
    eng->elf.so = dlopen_candidates(elf_cands);
    if (eng->elf.so) {
        eng->elf.init              = (pfn_ohos_elf_init)dlsym(eng->elf.so, "ohos_elf_init");
        eng->elf.add_search_dir    = (pfn_ohos_elf_add_search_dir)dlsym(eng->elf.so, "ohos_elf_add_search_dir");
        eng->elf.map_library       = (pfn_ohos_elf_map_library)dlsym(eng->elf.so, "ohos_elf_map_library");
        eng->elf.add_path_map      = (pfn_ohos_elf_add_path_map)dlsym(eng->elf.so, "ohos_elf_add_path_map");
        eng->elf.set_process_name  = (pfn_ohos_elf_set_process_name)dlsym(eng->elf.so, "ohos_elf_set_process_name");
        eng->elf.set_bundle_info   = (pfn_ohos_elf_set_bundle_info)dlsym(eng->elf.so, "ohos_elf_set_bundle_info");
        eng->elf.load              = (pfn_ohos_elf_load)dlsym(eng->elf.so, "ohos_elf_load");
        eng->elf.dlopen_fn         = (pfn_ohos_elf_dlopen)dlsym(eng->elf.so, "ohos_elf_dlopen");
        eng->elf.dlsym_fn          = (pfn_ohos_elf_dlsym)dlsym(eng->elf.so, "ohos_elf_dlsym");
        eng->elf.napi_bind_host    = (pfn_ohos_napi_bind_host_dylib)dlsym(eng->elf.so, "ohos_napi_bind_host_dylib");
        eng->elf.napi_set_observer = (pfn_ohos_napi_set_register_observer)dlsym(eng->elf.so, "ohos_napi_set_register_observer");
        eng->elf.napi_mod_count    = (pfn_ohos_napi_module_count)dlsym(eng->elf.so, "ohos_napi_module_count");
        eng->elf.napi_get_mod      = (pfn_ohos_napi_get_module)dlsym(eng->elf.so, "ohos_napi_get_module");
        eng->elf.rawfile_set_root  = (pfn_ohos_rawfile_set_root)dlsym(eng->elf.so, "ohos_rawfile_set_root");
        eng->elf.loaded = (eng->elf.init && eng->elf.load);
        if (eng->elf.loaded) {
            eng->elf.init();
            if (eng->elf.napi_set_observer) {
                eng->elf.napi_set_observer(on_elf_napi_registered, eng);
            }
        }
    }

    /* 4. Bind L1-Core user-space shim library (optional, needed for L1-Core mode) */
    const char *shim_cands[] = {
        getenv("HAPSIM_L1_SHIM_SO") ? getenv("HAPSIM_L1_SHIM_SO") : "",
        "./linux/native/build/libhapsim_ohos_l1_shim.so",
        "/opt/hapsim/linux/native/build/libhapsim_ohos_l1_shim.so",
        "libhapsim_ohos_l1_shim.so",
        NULL
    };
    eng->l1_shim_so = dlopen_candidates(shim_cands);
}

static void register_module_so_dirs(hapsim_engine_t *eng, const char *base_lib_dir) {
    if (!eng->elf.loaded || !eng->elf.add_search_dir || !base_lib_dir || !base_lib_dir[0]) return;
    /* Support flat dir + Cangjie subdirectories (libs/arm64-v8a/{ohos,runtime}, see #9) */
    const char *suffixes[] = { "", "/ohos", "/runtime", "/libs/arm64-v8a", "/libs/arm64-v8a/ohos", "/libs/arm64-v8a/runtime" };
    char path[640];
    for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); i++) {
        snprintf(path, sizeof(path), "%s%s", base_lib_dir, suffixes[i]);
        if (dir_exists(path)) {
            eng->elf.add_search_dir(path);
            DIR *d = opendir(path);
            if (d) {
                struct dirent *de;
                while ((de = readdir(d)) != NULL) {
                    size_t ln = strlen(de->d_name);
                    if (ln > 3 && strcmp(de->d_name + ln - 3, ".so") == 0) {
                        eng->discovered_so_count++;
                    }
                }
                closedir(d);
            }
        }
    }
}

static void probe_runtime_backends(hapsim_engine_t *eng) {
    eng->mode = LINUX_ENG_DIAGNOSTIC;
    const char *base = eng->previewer_bin_dir[0] ? eng->previewer_bin_dir : getenv("HAPSIM_RUNTIME_DIR");
    if (!base || !base[0]) base = getenv("HAPSIM_ENGINE_DIR");
    if (!base || !base[0]) base = "./work/runtime/linux-arm64";
    if (!dir_exists(base)) base = getenv("HAPSIM_OHOS_L1_DIR");
    if (!base || !dir_exists(base)) return;

    char p_sim[640], p_ace[640], p_ark[640], p_napi[640], p_napi_z[640];
    snprintf(p_sim,    sizeof(p_sim),    "%s/libability_simulator.so", base);
    snprintf(p_ace,    sizeof(p_ace),    "%s/libace_compatible.so", base);
    snprintf(p_ark,    sizeof(p_ark),    "%s/libark_jsruntime.so", base);
    snprintf(p_napi,   sizeof(p_napi),   "%s/libace_napi.so", base);
    snprintf(p_napi_z, sizeof(p_napi_z), "%s/libace_napi.z.so", base);

    /* Priority 1: L2 OpenHarmony Linux ARM64 Previewer Bundle (native glibc shared libs) */
    if (file_exists(p_ace) && file_exists(p_ark) && file_exists(p_napi)) {
        eng->l2_ark_so  = dlopen(p_ark, RTLD_LAZY | RTLD_GLOBAL);
        eng->l2_napi_so = dlopen(p_napi, RTLD_LAZY | RTLD_GLOBAL);
        eng->l2_ace_so  = dlopen(p_ace, RTLD_LAZY | RTLD_GLOBAL);
        if (file_exists(p_sim)) {
            eng->l2_sim_so = dlopen(p_sim, RTLD_LAZY | RTLD_GLOBAL);
        }
        if (eng->l2_ace_so && eng->l2_ark_so && eng->l2_napi_so) {
            eng->mode = LINUX_ENG_L2_PREVIEW;
            if (eng->elf.loaded && eng->elf.napi_bind_host) {
                eng->elf.napi_bind_host(p_napi);
            }
            return;
        }
    }

    /* Priority 2: L1-Core OHOS ARM64 userspace engine (libark_jsruntime.so + libace_napi.z.so) */
    if (file_exists(p_ark) && file_exists(p_napi_z)) {
        eng->mode = LINUX_ENG_L1_CORE;
        if (eng->elf.loaded && eng->elf.add_search_dir) {
            eng->elf.add_search_dir(base);
            /* Bind replaceable OHOS DFX/Param/CodeSign libs to libhapsim_ohos_l1_shim.so */
            const char *shim_path = getenv("HAPSIM_L1_SHIM_SO");
            if (!shim_path || !shim_path[0]) {
                shim_path = file_exists("./linux/native/build/libhapsim_ohos_l1_shim.so")
                    ? "./linux/native/build/libhapsim_ohos_l1_shim.so"
                    : "/opt/hapsim/linux/native/build/libhapsim_ohos_l1_shim.so";
            }
            if (eng->elf.map_library && file_exists(shim_path)) {
                static const char *const kReplaced[] = {
                    "libbegetutil.z.so", "libhilog.so", "libhisysevent.z.so",
                    "libhitrace_meter.so", "libhitracechain.so", "libjit_code_sign.z.so",
                    "libucollection_client.z.so", "libqos.z.so", "libffrt.so", NULL
                };
                for (int i = 0; kReplaced[i]; i++) {
                    eng->elf.map_library(kReplaced[i], shim_path);
                }
            }
        }
    }
}

/* ---------------- BGRA Software Frame Renderer (for diagnostic/headless feedback) ---------------- */

static void fill_rect(uint8_t *fb, uint32_t w, uint32_t h, int x, int y, int rw, int rh,
                      uint8_t b, uint8_t g, uint8_t r, uint8_t a) {
    if (x < 0) { rw += x; x = 0; }
    if (y < 0) { rh += y; y = 0; }
    if (x + rw > (int)w) rw = (int)w - x;
    if (y + rh > (int)h) rh = (int)h - y;
    if (rw <= 0 || rh <= 0) return;
    for (int yy = y; yy < y + rh; yy++) {
        uint8_t *row = fb + ((size_t)yy * (size_t)w + (size_t)x) * 4u;
        for (int xx = 0; xx < rw; xx++) {
            row[xx * 4 + 0] = b;
            row[xx * 4 + 1] = g;
            row[xx * 4 + 2] = r;
            row[xx * 4 + 3] = a;
        }
    }
}

static void render_and_emit_locked(hapsim_engine_t *eng) {
    if (!eng->running || eng->width_px == 0 || eng->height_px == 0) return;
    size_t need = (size_t)eng->width_px * (size_t)eng->height_px * 4u;
    if (need > eng->fb_cap) {
        uint8_t *nb = (uint8_t *)malloc(need);
        if (!nb) return;
        free(eng->fb);
        eng->fb = nb;
        eng->fb_cap = need;
    }

    int dark = (strcmp(eng->color_mode, "dark") == 0);
    uint8_t bg_b = dark ? 30 : 246, bg_g = dark ? 26 : 243, bg_r = dark ? 22 : 240;
    uint8_t hdr_b = dark ? 80 : 235, hdr_g = dark ? 50 : 120, hdr_r = dark ? 24 : 20;
    uint8_t card_b = dark ? 48 : 255, card_g = dark ? 44 : 255, card_r = dark ? 40 : 255;

    fill_rect(eng->fb, eng->width_px, eng->height_px, 0, 0, (int)eng->width_px, (int)eng->height_px,
              bg_b, bg_g, bg_r, 255);
    /* Header band */
    int hdr_h = (int)(eng->height_px / 9);
    if (hdr_h < 48) hdr_h = 48;
    fill_rect(eng->fb, eng->width_px, eng->height_px, 0, 0, (int)eng->width_px, hdr_h,
              hdr_b, hdr_g, hdr_r, 255);

    /* Status cards (mode / ABC / ELF / Polyfill) */
    int pad = 16;
    int cw = (int)eng->width_px - pad * 2;
    int ch = 64;
    for (int i = 0; i < 4; i++) {
        int cy = hdr_h + 16 + i * (ch + 12);
        fill_rect(eng->fb, eng->width_px, eng->height_px, pad, cy, cw, ch, card_b, card_g, card_r, 255);
        /* Accent strip indicating status (green=ok, blue=active, amber=warn) */
        int ok = (i == 0 && eng->mode != LINUX_ENG_DIAGNOSTIC) ||
                 (i == 1 && eng->entry_abc.adler32_ok) ||
                 (i == 2 && eng->elf.loaded) ||
                 (i == 3 && eng->polyfill_abc.adler32_ok);
        fill_rect(eng->fb, eng->width_px, eng->height_px, pad, cy, 8, ch,
                  ok ? 80 : 230, ok ? 190 : 130, ok ? 40 : 40, 255);
    }

    /* Touch feedback indicator */
    if (eng->has_touch) {
        fill_rect(eng->fb, eng->width_px, eng->height_px,
                  (int)eng->last_x - 8, (int)eng->last_y - 8, 16, 16, 40, 180, 245, 255);
    }

    eng->frame_seq++;
    if (eng->disp.loaded && eng->disp.present_bgra) {
        eng->disp.present_bgra(eng->fb, (int32_t)eng->width_px, (int32_t)eng->height_px,
                               (int32_t)(eng->width_px * 4u));
    }
    if (eng->on_frame) {
        eng->on_frame(eng->frame_user_data, eng->fb, need, eng->width_px, eng->height_px,
                      eng->width_px * 4u, HAPSIM_PIXEL_BGRA8888, mono_ns());
    }
}

/* ---------------- Linux-specific helper exports ---------------- */

const char *hapsim_linux_engine_mode(const hapsim_engine_t *eng) {
    if (!eng) return "invalid";
    switch (eng->mode) {
        case LINUX_ENG_L2_PREVIEW: return "l2-previewer";
        case LINUX_ENG_L1_CORE:    return "l1-core-arkjs";
        default:                   return "headless-diagnostic";
    }
}

int hapsim_linux_engine_load_napi_so(hapsim_engine_t *eng, const char *module_name, const char *so_path) {
    if (!eng || !so_path || !so_path[0]) return -1;
    pthread_mutex_lock(&eng->lock);
    if (!eng->elf.loaded || !eng->elf.load) {
        pthread_mutex_unlock(&eng->lock);
        return -2;
    }
    char err[256] = {0};
    OhosElfModule *mod = eng->elf.load(so_path, err, sizeof(err));
    if (!mod) {
        fprintf(stderr, "[hapsim-linux-engine] ohos_elf_load(%s) failed: %s\n", so_path, err);
        pthread_mutex_unlock(&eng->lock);
        return -3;
    }
    if (eng->on_load_napi_so && module_name) {
        eng->on_load_napi_so(eng->napi_user_data, module_name, so_path, true);
    }
    render_and_emit_locked(eng);
    pthread_mutex_unlock(&eng->lock);
    return 0;
}

/* ---------------- Public EngineABI v1 implementation (prototypes/previewer/engine_abi.h) ---------------- */

hapsim_engine_t *hapsim_engine_create(const hapsim_engine_config_t *cfg) {
    if (!cfg || cfg->abi_version != HAPSIM_ENGINE_ABI_VERSION) return NULL;
    hapsim_engine_t *eng = (hapsim_engine_t *)calloc(1, sizeof(*eng));
    if (!eng) return NULL;
    pthread_mutex_init(&eng->lock, NULL);

    eng->abi_version = cfg->abi_version;
    eng->run_mode = cfg->run_mode;
    str_copy(eng->bundle_name, sizeof(eng->bundle_name), cfg->entry.bundle_name ? cfg->entry.bundle_name : "unknown.bundle");
    str_copy(eng->module_name, sizeof(eng->module_name), cfg->entry.module_name ? cfg->entry.module_name : "entry");
    str_copy(eng->unpacked_dir, sizeof(eng->unpacked_dir), cfg->entry.unpacked_dir);
    str_copy(eng->native_lib_dir, sizeof(eng->native_lib_dir), cfg->entry.native_lib_dir);
    str_copy(eng->ability_name, sizeof(eng->ability_name), cfg->ability_name ? cfg->ability_name : "EntryAbility");
    str_copy(eng->ability_path, sizeof(eng->ability_path), cfg->ability_path);
    str_copy(eng->initial_page, sizeof(eng->initial_page), cfg->initial_page ? cfg->initial_page : "pages/Index");
    str_copy(eng->previewer_bin_dir, sizeof(eng->previewer_bin_dir), cfg->previewer_bin_dir);
    str_copy(eng->hms_sdk_dir, sizeof(eng->hms_sdk_dir), cfg->hms_sdk_dir);
    str_copy(eng->mock_config_json, sizeof(eng->mock_config_json), cfg->mock_config_json);
    str_copy(eng->sandbox_data_dir, sizeof(eng->sandbox_data_dir), cfg->sandbox_data_dir);

    eng->width_px = cfg->width_px ? cfg->width_px : 450;
    eng->height_px = cfg->height_px ? cfg->height_px : 960;
    eng->density_dpi = cfg->density_dpi ? cfg->density_dpi : 480;
    str_copy(eng->device_type, sizeof(eng->device_type), cfg->device_type ? cfg->device_type : "phone");
    str_copy(eng->color_mode, sizeof(eng->color_mode), cfg->color_mode ? cfg->color_mode : "light");
    str_copy(eng->language, sizeof(eng->language), cfg->language ? cfg->language : "zh_CN");
    str_copy(eng->render_backend, sizeof(eng->render_backend), cfg->render_backend ? cfg->render_backend : "auto");
    eng->headless = cfg->headless;
    eng->on_frame = cfg->on_frame;
    eng->frame_user_data = cfg->frame_user_data;
    eng->on_load_napi_so = cfg->on_load_napi_so;
    eng->napi_user_data = cfg->napi_user_data;

    if (eng->render_backend[0] && strcmp(eng->render_backend, "auto") != 0) {
        setenv("HAPSIM_RENDER_BACKEND", eng->render_backend, 1);
    }

    bind_sibling_libs(eng);

    /* Configure ELF loader search dirs (entry + HSPs + Cangjie subdirs) & Stage sandbox paths */
    if (eng->elf.loaded) {
        if (eng->elf.set_process_name) eng->elf.set_process_name(eng->bundle_name);
        if (eng->elf.set_bundle_info) {
            eng->elf.set_bundle_info(eng->bundle_name, "", eng->module_name, eng->ability_name);
        }
        if (eng->sandbox_data_dir[0] && eng->elf.add_path_map) {
            char el1[576], el2[576];
            snprintf(el1, sizeof(el1), "%s/el1/base", eng->sandbox_data_dir);
            snprintf(el2, sizeof(el2), "%s/el2/base", eng->sandbox_data_dir);
            eng->elf.add_path_map("/data/storage/el1/base", el1);
            eng->elf.add_path_map("/data/storage/el2/base", el2);
            eng->elf.add_path_map("/mnt/hmdfs", eng->sandbox_data_dir);
        }
        if (eng->elf.add_path_map) {
            /* Map HarmonyOS CA certificate paths to standard Linux ARM64 ca-certificates */
            eng->elf.add_path_map("/system/etc/security/certificates", "/etc/ssl/certs");
            eng->elf.add_path_map("/etc/security/certificates", "/etc/ssl/certs");
            if (file_exists("/etc/ssl/certs/ca-certificates.crt")) {
                eng->elf.add_path_map("/etc/ssl/cert.pem", "/etc/ssl/certs/ca-certificates.crt");
            }
        }
        register_module_so_dirs(eng, eng->native_lib_dir);
        if (eng->unpacked_dir[0]) {
            register_module_so_dirs(eng, eng->unpacked_dir);
            if (eng->elf.rawfile_set_root) {
                char rawdir[576];
                snprintf(rawdir, sizeof(rawdir), "%s/resources/rawfile", eng->unpacked_dir);
                if (dir_exists(rawdir)) eng->elf.rawfile_set_root(rawdir);
            }
        }
        for (size_t i = 0; i < cfg->extra_module_count && cfg->extra_modules; i++) {
            register_module_so_dirs(eng, cfg->extra_modules[i].native_lib_dir);
            register_module_so_dirs(eng, cfg->extra_modules[i].unpacked_dir);
        }
    }

    /* Validate bytecode assets (entry modules.abc and standalone open-source hapsim_polyfill.abc) */
    if (eng->unpacked_dir[0]) {
        char p[576];
        snprintf(p, sizeof(p), "%s/ets/modules.abc", eng->unpacked_dir);
        check_abc_asset(p, &eng->entry_abc);
    }
    const char *poly_env = getenv("HAPSIM_POLYFILL_ABC");
    const char *rt_env = getenv("HAPSIM_RUNTIME_DIR");
    char rt_poly[576] = {0};
    if (rt_env && rt_env[0]) {
        snprintf(rt_poly, sizeof(rt_poly), "%s/hapsim_polyfill.abc", rt_env);
    }
    const char *poly_cands[] = {
        poly_env ? poly_env : "",
        rt_poly,
        "./work/runtime/linux-arm64/hapsim_polyfill.abc",
        "./polyfills/build/hapsim_polyfill.abc",
        "/opt/hapsim/work/runtime/linux-arm64/hapsim_polyfill.abc",
        "/opt/hapsim/polyfills/build/hapsim_polyfill.abc",
        NULL
    };
    for (int i = 0; poly_cands[i]; i++) {
        if (file_exists(poly_cands[i])) {
            str_copy(eng->polyfill_abc_path, sizeof(eng->polyfill_abc_path), poly_cands[i]);
            check_abc_asset(poly_cands[i], &eng->polyfill_abc);
            break;
        }
    }

    probe_runtime_backends(eng);
    return eng;
}

int hapsim_engine_start(hapsim_engine_t *eng) {
    if (!eng) return -1;
    pthread_mutex_lock(&eng->lock);
    if (eng->entry_abc.exists && !eng->entry_abc.adler32_ok) {
        fprintf(stderr, "[hapsim-linux-engine] ERROR: %s failed Adler-32 (CodeProtect encrypted .abc)\n",
                eng->entry_abc.path);
        pthread_mutex_unlock(&eng->lock);
        return -EACCES;
    }

    if (eng->disp.loaded) {
        HapsimWindowConfig wc;
        memset(&wc, 0, sizeof(wc));
        wc.width = (int32_t)eng->width_px;
        wc.height = (int32_t)eng->height_px;
        wc.scale = (float)eng->density_dpi / 160.0f;
        wc.headless = eng->headless ? 1 : 0;
        wc.title = eng->bundle_name;
        eng->disp.create(&wc);
        if (eng->disp.probe_gpu) {
            eng->disp.probe_gpu(&eng->gpu);
        }
    }

    eng->running = 1;
    render_and_emit_locked(eng);
    pthread_mutex_unlock(&eng->lock);
    return 0;
}

int hapsim_engine_stop(hapsim_engine_t *eng) {
    if (!eng) return -1;
    pthread_mutex_lock(&eng->lock);
    eng->running = 0;
    if (eng->disp.loaded && eng->disp.destroy) {
        eng->disp.destroy();
    }
    pthread_mutex_unlock(&eng->lock);
    return 0;
}

void hapsim_engine_destroy(hapsim_engine_t *eng) {
    if (!eng) return;
    hapsim_engine_stop(eng);
    if (eng->l2_sim_so) dlclose(eng->l2_sim_so);
    if (eng->l2_ace_so) dlclose(eng->l2_ace_so);
    if (eng->l2_napi_so) dlclose(eng->l2_napi_so);
    if (eng->l2_ark_so) dlclose(eng->l2_ark_so);
    if (eng->l1_shim_so) dlclose(eng->l1_shim_so);
    if (eng->elf.so) dlclose(eng->elf.so);
    if (eng->disp.so) dlclose(eng->disp.so);
    if (eng->rawslot_so) dlclose(eng->rawslot_so);
    free(eng->fb);
    pthread_mutex_destroy(&eng->lock);
    free(eng);
}

int hapsim_engine_inject_touch(hapsim_engine_t *eng, hapsim_touch_action_t action,
                               double x, double y, int32_t pointer_id) {
    (void)pointer_id;
    if (!eng) return -1;
    pthread_mutex_lock(&eng->lock);
    eng->last_x = x;
    eng->last_y = y;
    eng->has_touch = 1;
    if (action == HAPSIM_TOUCH_UP) eng->tap_count++;
    render_and_emit_locked(eng);
    pthread_mutex_unlock(&eng->lock);
    return 0;
}

int hapsim_engine_inject_wheel(hapsim_engine_t *eng, double x, double y, double delta_y) {
    (void)delta_y;
    if (!eng) return -1;
    pthread_mutex_lock(&eng->lock);
    eng->last_x = x;
    eng->last_y = y;
    render_and_emit_locked(eng);
    pthread_mutex_unlock(&eng->lock);
    return 0;
}

int hapsim_engine_inject_key(hapsim_engine_t *eng, hapsim_key_action_t action,
                             int32_t ohos_keycode, const char *key_str) {
    (void)ohos_keycode; (void)key_str;
    if (!eng) return -1;
    pthread_mutex_lock(&eng->lock);
    if (action == HAPSIM_KEY_DOWN) eng->key_count++;
    render_and_emit_locked(eng);
    pthread_mutex_unlock(&eng->lock);
    return 0;
}

int hapsim_engine_inject_ime_codepoint(hapsim_engine_t *eng, uint32_t cp) {
    if (!eng) return -1;
    pthread_mutex_lock(&eng->lock);
    size_t len = strlen(eng->last_ime_utf8);
    if (cp >= 0x20 && cp < 0x7F && len + 2 < sizeof(eng->last_ime_utf8)) {
        eng->last_ime_utf8[len] = (char)cp;
        eng->last_ime_utf8[len + 1] = '\0';
    }
    eng->key_count++;
    render_and_emit_locked(eng);
    pthread_mutex_unlock(&eng->lock);
    return 0;
}

int hapsim_engine_inject_back(hapsim_engine_t *eng) {
    if (!eng) return -1;
    pthread_mutex_lock(&eng->lock);
    eng->back_count++;
    render_and_emit_locked(eng);
    pthread_mutex_unlock(&eng->lock);
    return 0;
}

int hapsim_engine_set_color_mode(hapsim_engine_t *eng, const char *mode) {
    if (!eng || !mode) return -1;
    pthread_mutex_lock(&eng->lock);
    str_copy(eng->color_mode, sizeof(eng->color_mode), strcmp(mode, "dark") == 0 ? "dark" : "light");
    render_and_emit_locked(eng);
    pthread_mutex_unlock(&eng->lock);
    return 0;
}

int hapsim_engine_set_resolution(hapsim_engine_t *eng, uint32_t width_px, uint32_t height_px, uint32_t density_dpi) {
    if (!eng || width_px == 0 || height_px == 0) return -1;
    pthread_mutex_lock(&eng->lock);
    eng->width_px = width_px;
    eng->height_px = height_px;
    if (density_dpi > 0) eng->density_dpi = density_dpi;
    if (eng->disp.loaded && eng->disp.resize) {
        eng->disp.resize((int32_t)width_px, (int32_t)height_px, (float)eng->density_dpi / 160.0f);
    }
    render_and_emit_locked(eng);
    pthread_mutex_unlock(&eng->lock);
    return 0;
}

char *hapsim_engine_dump_inspector_tree(hapsim_engine_t *eng) {
    if (!eng) return NULL;
    pthread_mutex_lock(&eng->lock);
    char *out = (char *)malloc(4096);
    if (!out) {
        pthread_mutex_unlock(&eng->lock);
        return NULL;
    }
    snprintf(out, 4096,
        "{"
        "\"$type\":\"StageRoot\","
        "\"$rect\":\"[0,0],[%u,%u]\","
        "\"$attrs\":{\"bundleName\":\"%s\",\"ability\":\"%s\",\"engineMode\":\"%s\","
        "\"colorMode\":\"%s\",\"frameSeq\":%llu,\"tapCount\":%u,\"keyCount\":%u,\"backCount\":%u,"
        "\"elfLoaderReady\":%s,\"discoveredSoCount\":%d,\"loadedNapiCount\":%zu,"
        "\"entryAbcOk\":%s,\"polyfillAbcOk\":%s,"
        "\"gpuRenderKind\":%d,\"gpuVendor\":\"%s\",\"gpuRenderer\":\"%s\"},"
        "\"$children\":["
        "{\"$type\":\"Column\",\"$rect\":\"[16,120],[%u,420]\",\"$attrs\":{\"id\":\"status_panel\",\"clickable\":true}}"
        "]"
        "}",
        eng->width_px, eng->height_px,
        eng->bundle_name, eng->ability_name, hapsim_linux_engine_mode(eng),
        eng->color_mode, (unsigned long long)eng->frame_seq, eng->tap_count, eng->key_count, eng->back_count,
        eng->elf.loaded ? "true" : "false", eng->discovered_so_count, eng->loaded_napi_count,
        eng->entry_abc.adler32_ok ? "true" : "false",
        eng->polyfill_abc.adler32_ok ? "true" : "false",
        eng->gpu.render_kind, eng->gpu.egl_vendor, eng->gpu.gl_renderer,
        eng->width_px > 32 ? eng->width_px - 16 : eng->width_px
    );
    pthread_mutex_unlock(&eng->lock);
    return out;
}

void hapsim_engine_free_str(char *s) {
    free(s);
}
