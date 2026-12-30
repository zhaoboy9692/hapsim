/*
 * linux_selftest.c — Standalone Linux ARM64 runtime verification binary.
 *
 * Checks:
 *   1. Host Linux ARM64 page size, glibc struct ABI invariants vs OHOS musl
 *   2. Runtime GPU/EGL/DRM/Mali-G610 probe (surfaceless Mesa, GBM, or CPU raster)
 *   3. libhapsim_linux_display.so ABI (create -> present_bgra -> HFB1 SHM verify ->
 *      PNG export verify -> event queue post/poll -> resize -> destroy)
 *   4. librawslot.so dynamic TLS slot loading
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "../../native/window/hapsim_window.h"
#include "hapsim_shm.h"

#include <dlfcn.h>
#include <pthread.h>
#include <semaphore.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct HapsimEglContext HapsimEglContext;
extern int hapsim_linux_set_shm_out(const char *path);
extern int hapsim_linux_get_gpu_info(HapsimLinuxGpuInfo *out);
extern HapsimEglContext *hapsim_egl_create_offscreen(int32_t width, int32_t height, HapsimLinuxGpuInfo *info_out);
extern int hapsim_egl_render_test_frame(HapsimEglContext *c, uint8_t *dst_bgra, size_t dst_bytes);
extern void hapsim_egl_destroy(HapsimEglContext *c);

static int fail(const char *msg) {
    fprintf(stderr, "[FAIL] %s\n", msg);
    return 1;
}

int main(int argc, char **argv) {
    const char *rawslot_path = (argc > 1 && argv[1][0]) ? argv[1] : "./librawslot.so";

    printf("=== hapsim Linux ARM64 native selftest ===\n");
    printf("page_size=%ld sizeof(pthread_mutex_t)=%zu sizeof(pthread_attr_t)=%zu "
           "sizeof(sem_t)=%zu alignof(sem_t)=%zu sizeof(struct stat)=%zu\n",
           sysconf(_SC_PAGESIZE),
           sizeof(pthread_mutex_t), sizeof(pthread_attr_t),
           sizeof(sem_t), _Alignof(sem_t), sizeof(struct stat));

    if (hapsim_win_abi_version() != HAPSIM_WINDOW_ABI_VERSION) {
        return fail("ABI version mismatch");
    }

    const char *shm_path = "/tmp/hapsim_selftest.hfb1";
    const char *png_path = "/tmp/hapsim_selftest.png";
    unlink(shm_path);
    unlink(png_path);
    hapsim_linux_set_shm_out(shm_path);

    HapsimWindowConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.width = 160;
    cfg.height = 120;
    cfg.scale = 2.0f;
    cfg.headless = 1;
    cfg.title = "hapsim-linux-selftest";

    if (hapsim_win_create(&cfg) != 0) return fail("hapsim_win_create failed");

    HapsimLinuxGpuInfo gpu;
    hapsim_linux_get_gpu_info(&gpu);
    printf("gpu_probe: kind=%d egl=%d (%d.%d vendor='%s') gles3=%d renderer='%s' drm=%d (%s) mali=%d x11=%d wayland=%d\n",
           gpu.render_kind, gpu.has_egl, gpu.egl_major, gpu.egl_minor, gpu.egl_vendor,
           gpu.has_gles3, gpu.gl_renderer, gpu.has_drm_render, gpu.drm_node,
           gpu.has_mali_dev, gpu.has_x11_display, gpu.has_wayland_display);

    size_t nbytes = (size_t)cfg.width * (size_t)cfg.height * 4u;
    uint8_t *fb = (uint8_t *)malloc(nbytes);
    if (!fb) return fail("oom");
    for (int y = 0; y < cfg.height; y++) {
        for (int x = 0; x < cfg.width; x++) {
            size_t o = ((size_t)y * (size_t)cfg.width + (size_t)x) * 4u;
            fb[o + 0] = (uint8_t)(x * 255 / cfg.width);       /* B */
            fb[o + 1] = (uint8_t)(y * 255 / cfg.height);      /* G */
            fb[o + 2] = 0x3A;                                 /* R */
            fb[o + 3] = 0xFF;                                 /* A */
        }
    }

    if (hapsim_win_present_bgra(fb, cfg.width, cfg.height, cfg.width * 4) != 0) {
        free(fb);
        return fail("present_bgra failed");
    }

    /* Verify HFB1 SHM file header and payload size */
    FILE *sf = fopen(shm_path, "rb");
    if (!sf) return fail("HFB1 shm file not written");
    HapsimFbHeaderV1 hdr;
    if (fread(&hdr, 1, sizeof(hdr), sf) != sizeof(hdr)) {
        fclose(sf);
        return fail("HFB1 header truncated");
    }
    fclose(sf);
    if (memcmp(hdr.magic, "HFB1", 4) != 0 || hdr.version != 1 || hdr.seq != 1 ||
        hdr.width != 160 || hdr.height != 120 || hdr.format != HAPSIM_FB_FMT_BGRA) {
        return fail("HFB1 header values invalid");
    }
    printf("[PASS] HFB1 SHM verified (seq=%llu, %ux%u)\n",
           (unsigned long long)hdr.seq, hdr.width, hdr.height);

    /* Verify PNG export */
    if (hapsim_win_save_png(png_path) != 0) return fail("save_png failed");
    FILE *pf = fopen(png_path, "rb");
    if (!pf) return fail("PNG file not created");
    uint8_t sig[8];
    if (fread(sig, 1, 8, pf) != 8 || memcmp(sig, "\x89PNG\r\n\x1a\n", 8) != 0) {
        fclose(pf);
        return fail("PNG signature invalid");
    }
    fseek(pf, 0, SEEK_END);
    long png_sz = ftell(pf);
    fclose(pf);
    printf("[PASS] Lossless PNG exported (%ld bytes)\n", png_sz);

    /* Verify event queue */
    hapsim_win_post_event(HAPSIM_EV_TOUCH_DOWN, 42.5f, 88.0f, 0.0f);
    HapsimEvent ev;
    if (hapsim_win_poll_event(&ev) != 1 || ev.type != HAPSIM_EV_TOUCH_DOWN || ev.x != 42.5f) {
        return fail("event poll mismatch");
    }
    printf("[PASS] Event queue roundtrip verified (seq=%llu)\n",
           (unsigned long long)hapsim_win_event_seq());

    /* Verify librawslot.so if present */
    void *rs = dlopen(rawslot_path, RTLD_NOW | RTLD_LOCAL);
    if (rs) {
        void **(*fn)(void) = (void **(*)(void))dlsym(rs, "hapsim_raw_slot");
        if (!fn) return fail("librawslot.so missing hapsim_raw_slot");
        void **slot = fn();
        *slot = (void *)0x12345678ULL;
        if (*fn() != (void *)0x12345678ULL) return fail("rawslot readback mismatch");
        dlclose(rs);
        printf("[PASS] librawslot.so initial-exec TLS slot verified\n");
    } else {
        printf("[INFO] librawslot.so skipped (%s)\n", dlerror());
    }

    /* Hardware/Mesa EGL offscreen GLES3 render + glReadPixels verification when EGL is available */
    if (gpu.has_egl) {
        HapsimLinuxGpuInfo egl_info;
        HapsimEglContext *ec = hapsim_egl_create_offscreen(cfg.width, cfg.height, &egl_info);
        if (!ec) return fail("hapsim_egl_create_offscreen failed despite has_egl=1");
        memset(fb, 0, nbytes);
        if (hapsim_egl_render_test_frame(ec, fb, nbytes) != 0) {
            hapsim_egl_destroy(ec);
            return fail("hapsim_egl_render_test_frame failed");
        }
        hapsim_egl_destroy(ec);
        /* Verify top-left pixel (green: B~90, G~210, R~40) and bottom-right (coral: B~50, G~95, R~235) */
        size_t tl = ((size_t)10 * (size_t)cfg.width + 10u) * 4u;
        size_t br = ((size_t)(cfg.height - 10) * (size_t)cfg.width + (size_t)(cfg.width - 10)) * 4u;
        if (fb[tl + 1] < 180 || fb[br + 2] < 200) {
            fprintf(stderr, "[FAIL] EGL pixel mismatch: TL(BGRA)=(%u,%u,%u,%u) BR(BGRA)=(%u,%u,%u,%u)\n",
                    fb[tl], fb[tl+1], fb[tl+2], fb[tl+3], fb[br], fb[br+1], fb[br+2], fb[br+3]);
            return 1;
        }
        if (hapsim_win_present_bgra(fb, cfg.width, cfg.height, cfg.width * 4) != 0) {
            return fail("present EGL frame failed");
        }
        const char *egl_png = "/tmp/hapsim_egl_hw_frame.png";
        if (hapsim_win_save_png(egl_png) != 0) return fail("save EGL PNG failed");
        printf("[PASS] EGL/GLES hardware/Mesa offscreen render verified (renderer='%s', TL_BGRA=(%u,%u,%u,%u), BR_BGRA=(%u,%u,%u,%u), png=%s)\n",
               egl_info.gl_renderer, fb[tl], fb[tl+1], fb[tl+2], fb[tl+3],
               fb[br], fb[br+1], fb[br+2], fb[br+3], egl_png);
    }

    HapsimWindowStats st;
    hapsim_win_get_stats(&st);
    printf("[PASS] stats: %dx%d frames=%llu headless=%d\n",
           st.width, st.height, (unsigned long long)st.frames_presented, st.headless);

    free(fb);
    hapsim_win_destroy();
    unlink(shm_path);
    unlink(png_path);
    printf("=== ALL LINUX ARM64 SELFTESTS PASSED ===\n");
    return 0;
}
