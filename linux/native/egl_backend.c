/*
 * egl_backend.c — Zero-link-dependency Linux ARM64 graphics & EGL probe/context manager.
 *
 * Dynamically opens libEGL.so.1, libGLESv2.so.2, and libgbm.so.1 via dlopen(3) so
 * libhapsim_linux_display.so loads cleanly on:
 *   1. Minimal headless Docker containers without Mesa installed (CPU raster fallback)
 *   2. Headless ARM64 servers / Docker with Mesa llvmpipe (`EGL_PLATFORM=surfaceless`)
 *   3. RK3588 / SBCs with Mali-G610 or Panfrost (`/dev/dri/renderD128` GBM or `/dev/mali0`)
 *   4. Linux ARM64 desktops with X11 (`$DISPLAY`) or Wayland (`$WAYLAND_DISPLAY`)
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "hapsim_shm.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Minimal EGL / GLES / GBM ABI constants (no compile-time Khronos header dependency) */
typedef void *EGLDisplay;
typedef void *EGLConfig;
typedef void *EGLContext;
typedef void *EGLSurface;
typedef unsigned int EGLBoolean;
typedef unsigned int EGLenum;
typedef int32_t EGLint;

#define EGL_FALSE                        0
#define EGL_TRUE                         1
#define EGL_NO_DISPLAY                   ((EGLDisplay)0)
#define EGL_NO_CONTEXT                   ((EGLContext)0)
#define EGL_NO_SURFACE                   ((EGLSurface)0)
#define EGL_DEFAULT_DISPLAY              ((void *)0)
#define EGL_VENDOR                       0x3053
#define EGL_EXTENSIONS                   0x3055
#define EGL_SURFACE_TYPE                 0x3033
#define EGL_PBUFFER_BIT                  0x0001
#define EGL_RENDERABLE_TYPE              0x3040
#define EGL_OPENGL_ES2_BIT               0x0004
#define EGL_OPENGL_ES3_BIT               0x0040
#define EGL_RED_SIZE                     0x3024
#define EGL_GREEN_SIZE                   0x3023
#define EGL_BLUE_SIZE                    0x3022
#define EGL_ALPHA_SIZE                   0x3021
#define EGL_NONE                         0x3038
#define EGL_WIDTH                        0x3057
#define EGL_HEIGHT                       0x3056
#define EGL_OPENGL_ES_API                0x30A0
#define EGL_CONTEXT_CLIENT_VERSION       0x3098
#define EGL_PLATFORM_GBM_KHR             0x31D7
#define EGL_PLATFORM_SURFACELESS_MESA    0x31DD
#define GL_RENDERER                      0x1F01
#define GL_RGBA                          0x1908
#define GL_UNSIGNED_BYTE                 0x1401
#define GL_COLOR_BUFFER_BIT              0x00004000
#define GL_SCISSOR_TEST                  0x0C11

typedef EGLDisplay (*pfn_eglGetDisplay)(void *);
typedef EGLDisplay (*pfn_eglGetPlatformDisplayEXT)(EGLenum, void *, const EGLint *);
typedef EGLBoolean (*pfn_eglInitialize)(EGLDisplay, EGLint *, EGLint *);
typedef EGLBoolean (*pfn_eglTerminate)(EGLDisplay);
typedef const char *(*pfn_eglQueryString)(EGLDisplay, EGLint);
typedef EGLBoolean (*pfn_eglBindAPI)(EGLenum);
typedef EGLBoolean (*pfn_eglChooseConfig)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
typedef EGLContext (*pfn_eglCreateContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
typedef EGLSurface (*pfn_eglCreatePbufferSurface)(EGLDisplay, EGLConfig, const EGLint *);
typedef EGLBoolean (*pfn_eglMakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
typedef EGLBoolean (*pfn_eglDestroySurface)(EGLDisplay, EGLSurface);
typedef EGLBoolean (*pfn_eglDestroyContext)(EGLDisplay, EGLContext);
typedef void *(*pfn_eglGetProcAddress)(const char *);

typedef const unsigned char *(*pfn_glGetString)(unsigned int);
typedef void (*pfn_glViewport)(int, int, int, int);
typedef void (*pfn_glClearColor)(float, float, float, float);
typedef void (*pfn_glClear)(unsigned int);
typedef void (*pfn_glEnable)(unsigned int);
typedef void (*pfn_glDisable)(unsigned int);
typedef void (*pfn_glScissor)(int, int, int, int);
typedef void (*pfn_glFinish)(void);
typedef void (*pfn_glReadPixels)(int, int, int, int, unsigned int, unsigned int, void *);

typedef void *(*pfn_gbm_create_device)(int fd);
typedef void (*pfn_gbm_device_destroy)(void *gbm);

typedef struct HapsimEglContext {
    void *egl_so;
    void *gles_so;
    void *gbm_so;
    int   drm_fd;
    void *gbm_dev;

    EGLDisplay dpy;
    EGLConfig  cfg;
    EGLContext ctx;
    EGLSurface surf;
    int32_t    width;
    int32_t    height;
    int32_t    render_kind;

    pfn_eglTerminate       fn_term;
    pfn_eglMakeCurrent     fn_make_current;
    pfn_eglDestroySurface  fn_destroy_surf;
    pfn_eglDestroyContext  fn_destroy_ctx;
    pfn_glViewport         fn_viewport;
    pfn_glClearColor       fn_clear_color;
    pfn_glClear            fn_clear;
    pfn_glEnable           fn_enable;
    pfn_glDisable          fn_disable;
    pfn_glScissor          fn_scissor;
    pfn_glFinish           fn_finish;
    pfn_glReadPixels       fn_read_pixels;
    pfn_gbm_device_destroy fn_gbm_destroy;
} HapsimEglContext;

static void *open_first_so(const char *const *cands) {
    for (int i = 0; cands[i]; i++) {
        void *h = dlopen(cands[i], RTLD_LAZY | RTLD_LOCAL);
        if (h) return h;
    }
    return NULL;
}

static void *open_egl_so(void) {
    /* Prefer RK3588 hardware Mali libraries when present, then standard Mesa/system EGL */
    static const char *const kEglCands[] = {
        "/usr/lib/aarch64-linux-gnu/mali/libEGL.so.1",
        "/usr/lib/aarch64-linux-gnu/mali/libEGL.so",
        "libEGL.so.1",
        "libEGL.so",
        NULL
    };
    return open_first_so(kEglCands);
}

static void *open_gles_so(void) {
    static const char *const kGlesCands[] = {
        "/usr/lib/aarch64-linux-gnu/mali/libGLESv2.so.2",
        "/usr/lib/aarch64-linux-gnu/mali/libGLESv2.so",
        "libGLESv2.so.2",
        "libGLESv2.so",
        NULL
    };
    return open_first_so(kGlesCands);
}

static void *open_gbm_so(void) {
    static const char *const kGbmCands[] = {
        "/usr/lib/aarch64-linux-gnu/mali/libgbm.so.1",
        "/usr/lib/aarch64-linux-gnu/mali/libgbm.so",
        "libgbm.so.1",
        "libgbm.so",
        NULL
    };
    return open_first_so(kGbmCands);
}

static int file_exists_rw_or_r(const char *path) {
    return access(path, R_OK) == 0;
}

static void copy_str_trunc(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/*
 * Probe Linux ARM64 graphics capabilities and optionally test-initialize an
 * offscreen EGL context (GBM/DRM on RK3588 Mali/Panfrost, or Mesa surfaceless).
 */
int hapsim_linux_probe_gpu(HapsimLinuxGpuInfo *out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    out->page_size = (int32_t)sysconf(_SC_PAGESIZE);
    out->render_kind = HAPSIM_LINUX_RENDER_CPU_RASTER;

    const char *drm_candidates[] = {
        "/dev/dri/renderD128",
        "/dev/dri/renderD129",
        NULL
    };
    for (int i = 0; drm_candidates[i]; i++) {
        if (file_exists_rw_or_r(drm_candidates[i])) {
            out->has_drm_render = 1;
            copy_str_trunc(out->drm_node, sizeof(out->drm_node), drm_candidates[i]);
            break;
        }
    }
    if (file_exists_rw_or_r("/dev/mali0")) {
        out->has_mali_dev = 1;
    }

    const char *disp = getenv("DISPLAY");
    if (disp && disp[0] != '\0') {
        void *x11 = dlopen("libX11.so.6", RTLD_LAZY | RTLD_LOCAL);
        if (x11) {
            out->has_x11_display = 1;
            dlclose(x11);
        }
    }
    const char *wdisp = getenv("WAYLAND_DISPLAY");
    if (wdisp && wdisp[0] != '\0') {
        out->has_wayland_display = 1;
    }

    const char *pref = getenv("HAPSIM_RENDER_BACKEND");
    if (pref && strcmp(pref, "cpu-raster") == 0) {
        out->render_kind = HAPSIM_LINUX_RENDER_CPU_RASTER;
        return 0;
    }

    void *egl_so = open_egl_so();
    if (!egl_so) {
        return 0; /* Pure CPU raster fallback is always valid */
    }

    pfn_eglGetDisplay fn_get_dpy = (pfn_eglGetDisplay)dlsym(egl_so, "eglGetDisplay");
    pfn_eglGetProcAddress fn_gpa = (pfn_eglGetProcAddress)dlsym(egl_so, "eglGetProcAddress");
    pfn_eglInitialize fn_init = (pfn_eglInitialize)dlsym(egl_so, "eglInitialize");
    pfn_eglTerminate fn_term = (pfn_eglTerminate)dlsym(egl_so, "eglTerminate");
    pfn_eglQueryString fn_qstr = (pfn_eglQueryString)dlsym(egl_so, "eglQueryString");
    pfn_eglBindAPI fn_bind = (pfn_eglBindAPI)dlsym(egl_so, "eglBindAPI");
    pfn_eglChooseConfig fn_choose = (pfn_eglChooseConfig)dlsym(egl_so, "eglChooseConfig");
    pfn_eglCreateContext fn_cctx = (pfn_eglCreateContext)dlsym(egl_so, "eglCreateContext");
    pfn_eglCreatePbufferSurface fn_cpbuf = (pfn_eglCreatePbufferSurface)dlsym(egl_so, "eglCreatePbufferSurface");
    pfn_eglMakeCurrent fn_mc = (pfn_eglMakeCurrent)dlsym(egl_so, "eglMakeCurrent");
    pfn_eglDestroySurface fn_ds = (pfn_eglDestroySurface)dlsym(egl_so, "eglDestroySurface");
    pfn_eglDestroyContext fn_dc = (pfn_eglDestroyContext)dlsym(egl_so, "eglDestroyContext");

    pfn_eglGetPlatformDisplayEXT fn_gpd = NULL;
    if (fn_gpa) {
        fn_gpd = (pfn_eglGetPlatformDisplayEXT)fn_gpa("eglGetPlatformDisplayEXT");
    }

    EGLDisplay dpy = EGL_NO_DISPLAY;
    int drm_fd = -1;
    void *gbm_so = NULL;
    void *gbm_dev = NULL;
    pfn_gbm_device_destroy fn_gbm_destroy = NULL;
    int kind = HAPSIM_LINUX_RENDER_CPU_RASTER;

    int want_gbm = (!pref || strcmp(pref, "auto") == 0 || strcmp(pref, "egl-gbm") == 0);
    int want_surfaceless = (!pref || strcmp(pref, "auto") == 0 || strcmp(pref, "egl-surfaceless") == 0);

    /* Priority 1: Hardware GBM/DRM (RK3588 Mali-G610 / Panfrost / Adreno / Mesa DRM) */
    if (want_gbm && out->has_drm_render && fn_gpd) {
        gbm_so = open_gbm_so();
        if (gbm_so) {
            pfn_gbm_create_device fn_gbm_create = (pfn_gbm_create_device)dlsym(gbm_so, "gbm_create_device");
            fn_gbm_destroy = (pfn_gbm_device_destroy)dlsym(gbm_so, "gbm_device_destroy");
            drm_fd = open(out->drm_node, O_RDWR | O_CLOEXEC);
            if (drm_fd >= 0 && fn_gbm_create) {
                gbm_dev = fn_gbm_create(drm_fd);
                if (gbm_dev) {
                    dpy = fn_gpd(EGL_PLATFORM_GBM_KHR, gbm_dev, NULL);
                    if (dpy != EGL_NO_DISPLAY && fn_init && fn_init(dpy, &out->egl_major, &out->egl_minor)) {
                        kind = HAPSIM_LINUX_RENDER_EGL_GBM_DRM;
                    } else {
                        dpy = EGL_NO_DISPLAY;
                    }
                }
            }
        }
    }

    /* Priority 2: EGL surfaceless platform (Mesa llvmpipe in headless containers/servers) */
    if (dpy == EGL_NO_DISPLAY && want_surfaceless && fn_init) {
        if (fn_gpd) {
            dpy = fn_gpd(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
        }
        if (dpy == EGL_NO_DISPLAY && fn_get_dpy) {
            dpy = fn_get_dpy(EGL_DEFAULT_DISPLAY);
        }
        if (dpy != EGL_NO_DISPLAY && fn_init(dpy, &out->egl_major, &out->egl_minor)) {
            kind = HAPSIM_LINUX_RENDER_EGL_SURFACELESS;
        } else {
            dpy = EGL_NO_DISPLAY;
        }
    }

    if (dpy != EGL_NO_DISPLAY) {
        out->has_egl = 1;
        out->render_kind = kind;
        if (fn_qstr) {
            copy_str_trunc(out->egl_vendor, sizeof(out->egl_vendor), fn_qstr(dpy, EGL_VENDOR));
        }
        void *gles_so = open_gles_so();
        if (gles_so) {
            out->has_gles3 = 1;
            pfn_glGetString fn_glstr = (pfn_glGetString)dlsym(gles_so, "glGetString");
            if (fn_bind && fn_choose && fn_cctx && fn_cpbuf && fn_mc && fn_glstr) {
                fn_bind(EGL_OPENGL_ES_API);
                const EGLint cfg_attrs[] = {
                    EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                    EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                    EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                    EGL_NONE
                };
                EGLConfig cfg = NULL;
                EGLint ncfg = 0;
                if (fn_choose(dpy, cfg_attrs, &cfg, 1, &ncfg) && ncfg > 0) {
                    const EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
                    EGLContext ctx = fn_cctx(dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
                    if (ctx == EGL_NO_CONTEXT) {
                        const EGLint ctx2_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
                        ctx = fn_cctx(dpy, cfg, EGL_NO_CONTEXT, ctx2_attrs);
                    }
                    const EGLint pbuf_attrs[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
                    EGLSurface surf = fn_cpbuf(dpy, cfg, pbuf_attrs);
                    if (ctx != EGL_NO_CONTEXT && surf != EGL_NO_SURFACE) {
                        if (fn_mc(dpy, surf, surf, ctx)) {
                            const char *rend = (const char *)fn_glstr(GL_RENDERER);
                            copy_str_trunc(out->gl_renderer, sizeof(out->gl_renderer), rend);
                            fn_mc(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
                        }
                    }
                    if (surf != EGL_NO_SURFACE && fn_ds) fn_ds(dpy, surf);
                    if (ctx != EGL_NO_CONTEXT && fn_dc) fn_dc(dpy, ctx);
                }
            }
            dlclose(gles_so);
        }
        if (fn_term) fn_term(dpy);
    }

    if (gbm_dev && fn_gbm_destroy) fn_gbm_destroy(gbm_dev);
    if (drm_fd >= 0) close(drm_fd);
    if (gbm_so) dlclose(gbm_so);
    dlclose(egl_so);
    return 0;
}

/*
 * Helper for creating an offscreen EGL pbuffer surface (used by Linux L2 engine
 * integration and RK3588 Mali / Mesa llvmpipe offscreen rendering).
 */
HapsimEglContext *hapsim_egl_create_offscreen(int32_t width, int32_t height, HapsimLinuxGpuInfo *info_out) {
    HapsimLinuxGpuInfo info;
    hapsim_linux_probe_gpu(&info);
    if (info_out) *info_out = info;
    if (!info.has_egl || width <= 0 || height <= 0) return NULL;

    HapsimEglContext *c = (HapsimEglContext *)calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->drm_fd = -1;
    c->width = width;
    c->height = height;
    c->render_kind = info.render_kind;

    c->egl_so = open_egl_so();
    c->gles_so = open_gles_so();
    if (!c->egl_so || !c->gles_so) goto fail;

    pfn_eglGetDisplay fn_get_dpy = (pfn_eglGetDisplay)dlsym(c->egl_so, "eglGetDisplay");
    pfn_eglGetProcAddress fn_gpa = (pfn_eglGetProcAddress)dlsym(c->egl_so, "eglGetProcAddress");
    pfn_eglInitialize fn_init = (pfn_eglInitialize)dlsym(c->egl_so, "eglInitialize");
    pfn_eglBindAPI fn_bind = (pfn_eglBindAPI)dlsym(c->egl_so, "eglBindAPI");
    pfn_eglChooseConfig fn_choose = (pfn_eglChooseConfig)dlsym(c->egl_so, "eglChooseConfig");
    pfn_eglCreateContext fn_cctx = (pfn_eglCreateContext)dlsym(c->egl_so, "eglCreateContext");
    pfn_eglCreatePbufferSurface fn_cpbuf = (pfn_eglCreatePbufferSurface)dlsym(c->egl_so, "eglCreatePbufferSurface");

    c->fn_term = (pfn_eglTerminate)dlsym(c->egl_so, "eglTerminate");
    c->fn_make_current = (pfn_eglMakeCurrent)dlsym(c->egl_so, "eglMakeCurrent");
    c->fn_destroy_surf = (pfn_eglDestroySurface)dlsym(c->egl_so, "eglDestroySurface");
    c->fn_destroy_ctx = (pfn_eglDestroyContext)dlsym(c->egl_so, "eglDestroyContext");
    c->fn_viewport = (pfn_glViewport)dlsym(c->gles_so, "glViewport");
    c->fn_clear_color = (pfn_glClearColor)dlsym(c->gles_so, "glClearColor");
    c->fn_clear = (pfn_glClear)dlsym(c->gles_so, "glClear");
    c->fn_enable = (pfn_glEnable)dlsym(c->gles_so, "glEnable");
    c->fn_disable = (pfn_glDisable)dlsym(c->gles_so, "glDisable");
    c->fn_scissor = (pfn_glScissor)dlsym(c->gles_so, "glScissor");
    c->fn_finish = (pfn_glFinish)dlsym(c->gles_so, "glFinish");
    c->fn_read_pixels = (pfn_glReadPixels)dlsym(c->gles_so, "glReadPixels");

    pfn_eglGetPlatformDisplayEXT fn_gpd = fn_gpa ? (pfn_eglGetPlatformDisplayEXT)fn_gpa("eglGetPlatformDisplayEXT") : NULL;
    if (info.render_kind == HAPSIM_LINUX_RENDER_EGL_GBM_DRM && info.drm_node[0] && fn_gpd) {
        c->gbm_so = open_gbm_so();
        if (c->gbm_so) {
            pfn_gbm_create_device fn_gc = (pfn_gbm_create_device)dlsym(c->gbm_so, "gbm_create_device");
            c->fn_gbm_destroy = (pfn_gbm_device_destroy)dlsym(c->gbm_so, "gbm_device_destroy");
            c->drm_fd = open(info.drm_node, O_RDWR | O_CLOEXEC);
            if (c->drm_fd >= 0 && fn_gc) {
                c->gbm_dev = fn_gc(c->drm_fd);
                if (c->gbm_dev) c->dpy = fn_gpd(EGL_PLATFORM_GBM_KHR, c->gbm_dev, NULL);
            }
        }
    }
    if (c->dpy == EGL_NO_DISPLAY && fn_gpd) {
        c->dpy = fn_gpd(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    }
    if (c->dpy == EGL_NO_DISPLAY && fn_get_dpy) {
        c->dpy = fn_get_dpy(EGL_DEFAULT_DISPLAY);
    }
    if (c->dpy == EGL_NO_DISPLAY || !fn_init || !fn_init(c->dpy, NULL, NULL)) goto fail;

    if (fn_bind) fn_bind(EGL_OPENGL_ES_API);
    const EGLint cfg_attrs[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    EGLint ncfg = 0;
    if (!fn_choose || !fn_choose(c->dpy, cfg_attrs, &c->cfg, 1, &ncfg) || ncfg <= 0) goto fail;

    const EGLint ctx3[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    c->ctx = fn_cctx(c->dpy, c->cfg, EGL_NO_CONTEXT, ctx3);
    if (c->ctx == EGL_NO_CONTEXT) {
        const EGLint ctx2[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
        c->ctx = fn_cctx(c->dpy, c->cfg, EGL_NO_CONTEXT, ctx2);
    }
    const EGLint pb[] = { EGL_WIDTH, width, EGL_HEIGHT, height, EGL_NONE };
    c->surf = fn_cpbuf(c->dpy, c->cfg, pb);
    if (c->ctx == EGL_NO_CONTEXT || c->surf == EGL_NO_SURFACE) goto fail;
    return c;

fail:
    if (c->surf && c->fn_destroy_surf) c->fn_destroy_surf(c->dpy, c->surf);
    if (c->ctx && c->fn_destroy_ctx) c->fn_destroy_ctx(c->dpy, c->ctx);
    if (c->dpy && c->fn_term) c->fn_term(c->dpy);
    if (c->gbm_dev && c->fn_gbm_destroy) c->fn_gbm_destroy(c->gbm_dev);
    if (c->drm_fd >= 0) close(c->drm_fd);
    if (c->gbm_so) dlclose(c->gbm_so);
    if (c->gles_so) dlclose(c->gles_so);
    if (c->egl_so) dlclose(c->egl_so);
    free(c);
    return NULL;
}

int hapsim_egl_readback_bgra(HapsimEglContext *c, uint8_t *dst_bgra, size_t dst_bytes) {
    if (!c || !dst_bgra || !c->fn_make_current || !c->fn_read_pixels) return -1;
    size_t need = (size_t)c->width * (size_t)c->height * 4u;
    if (dst_bytes < need) return -2;
    if (!c->fn_make_current(c->dpy, c->surf, c->surf, c->ctx)) return -3;

    /* GLES readback produces bottom-up RGBA; flip vertically and swap R<->B to top-down BGRA */
    uint8_t *tmp = (uint8_t *)malloc(need);
    if (!tmp) return -4;
    c->fn_read_pixels(0, 0, c->width, c->height, GL_RGBA, GL_UNSIGNED_BYTE, tmp);
    size_t row_bytes = (size_t)c->width * 4u;
    for (int32_t y = 0; y < c->height; y++) {
        const uint8_t *src = tmp + (size_t)(c->height - 1 - y) * row_bytes;
        uint8_t *dst = dst_bgra + (size_t)y * row_bytes;
        for (int32_t x = 0; x < c->width; x++) {
            dst[x * 4 + 0] = src[x * 4 + 2]; /* B */
            dst[x * 4 + 1] = src[x * 4 + 1]; /* G */
            dst[x * 4 + 2] = src[x * 4 + 0]; /* R */
            dst[x * 4 + 3] = src[x * 4 + 3]; /* A */
        }
    }
    free(tmp);
    return 0;
}

int hapsim_egl_render_test_frame(HapsimEglContext *c, uint8_t *dst_bgra, size_t dst_bytes) {
    if (!c || !dst_bgra || !c->fn_make_current || !c->fn_clear_color || !c->fn_clear) return -1;
    if (!c->fn_make_current(c->dpy, c->surf, c->surf, c->ctx)) return -2;
    if (c->fn_viewport) c->fn_viewport(0, 0, c->width, c->height);
    if (c->fn_disable) c->fn_disable(GL_SCISSOR_TEST);
    /* Background: deep HarmonyOS navy (R=16, G=32, B=64) */
    c->fn_clear_color(16.0f / 255.0f, 32.0f / 255.0f, 64.0f / 255.0f, 1.0f);
    c->fn_clear(GL_COLOR_BUFFER_BIT);
    /* Top-left quadrant in GL bottom-up coords -> y >= height/2: bright green (R=40, G=210, B=90) */
    if (c->fn_enable && c->fn_scissor) {
        c->fn_enable(GL_SCISSOR_TEST);
        c->fn_scissor(0, c->height / 2, c->width / 2, c->height - c->height / 2);
        c->fn_clear_color(40.0f / 255.0f, 210.0f / 255.0f, 90.0f / 255.0f, 1.0f);
        c->fn_clear(GL_COLOR_BUFFER_BIT);
        /* Bottom-right quadrant -> y < height/2, x >= width/2: warm coral (R=235, G=95, B=50) */
        c->fn_scissor(c->width / 2, 0, c->width - c->width / 2, c->height / 2);
        c->fn_clear_color(235.0f / 255.0f, 95.0f / 255.0f, 50.0f / 255.0f, 1.0f);
        c->fn_clear(GL_COLOR_BUFFER_BIT);
        c->fn_disable(GL_SCISSOR_TEST);
    }
    if (c->fn_finish) c->fn_finish();
    return hapsim_egl_readback_bgra(c, dst_bgra, dst_bytes);
}

void hapsim_egl_destroy(HapsimEglContext *c) {
    if (!c) return;
    if (c->dpy && c->fn_make_current) {
        c->fn_make_current(c->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
    if (c->surf && c->fn_destroy_surf) c->fn_destroy_surf(c->dpy, c->surf);
    if (c->ctx && c->fn_destroy_ctx) c->fn_destroy_ctx(c->dpy, c->ctx);
    if (c->dpy && c->fn_term) c->fn_term(c->dpy);
    if (c->gbm_dev && c->fn_gbm_destroy) c->fn_gbm_destroy(c->gbm_dev);
    if (c->drm_fd >= 0) close(c->drm_fd);
    if (c->gbm_so) dlclose(c->gbm_so);
    if (c->gles_so) dlclose(c->gles_so);
    if (c->egl_so) dlclose(c->egl_so);
    free(c);
}
