/*
 * hapsim_linux_display.c — Linux ARM64 native DisplayBackend shared library
 * (libhapsim_linux_display.so), ABI-compatible with native/window/hapsim_window.h.
 *
 * Features:
 *   - Thread-safe BGRA8888 framebuffer + 4096-entry lock-protected input event queue
 *   - Zero-dependency RFC 2083 lossless PNG encoder (uses libz.so.1 if present, else
 *     valid stored-deflate PNG so it works in ultra-minimal containers)
 *   - Atomic HFB1 shared framebuffer publishing (direct interop with linux/web_bridge.py
 *     and host/window_bridge.py) + POSIX shm mmap attachment
 *   - Runtime-probed EGL surfaceless / RK3588 Mali GBM / CPU raster status
 *   - Optional runtime-loaded X11 window sink (dlopen libX11.so.6, zero build dependency)
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "../../native/window/hapsim_window.h"
#include "hapsim_shm.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

extern int hapsim_linux_probe_gpu(HapsimLinuxGpuInfo *out);

#define EV_QUEUE_CAP 4096

/* Optional runtime-loaded X11 minimal types (no Xlib header required) */
typedef unsigned long XID;
typedef XID Window;
typedef void Display;
typedef void *GC;
typedef void Visual;

typedef struct {
    int width, height;
    int xoffset;
    int format;
    char *data;
    int byte_order;
    int bitmap_unit;
    int bitmap_bit_order;
    int bitmap_pad;
    int depth;
    int bytes_per_line;
    int bits_per_pixel;
    unsigned long red_mask, green_mask, blue_mask;
    char *obdata;
    struct {
        void *f1, *f2, *f3, *f4, *f5, *f6;
    } f;
} MinimalXImage;

typedef struct {
    void    *x11_so;
    Display *dpy;
    int      screen;
    Window   win;
    GC       gc;
    int      depth;
    Visual  *visual;
    int      active;

    Display *(*XOpenDisplay)(const char *);
    int      (*XCloseDisplay)(Display *);
    int      (*XDefaultScreen)(Display *);
    Window   (*XRootWindow)(Display *, int);
    int      (*XDefaultDepth)(Display *, int);
    Visual  *(*XDefaultVisual)(Display *, int);
    Window   (*XCreateSimpleWindow)(Display *, Window, int, int, unsigned int, unsigned int,
                                    unsigned int, unsigned long, unsigned long);
    int      (*XStoreName)(Display *, Window, const char *);
    int      (*XMapWindow)(Display *, Window);
    int      (*XDestroyWindow)(Display *, Window);
    GC       (*XDefaultGC)(Display *, int);
    MinimalXImage *(*XCreateImage)(Display *, Visual *, unsigned int, int, int, char *,
                                   unsigned int, unsigned int, int, int);
    int      (*XPutImage)(Display *, Window, GC, MinimalXImage *, int, int, int, int,
                          unsigned int, unsigned int);
    int      (*XFlush)(Display *);
    int      (*XFree)(void *);
} X11Sink;

static struct {
    pthread_mutex_t fb_lock;
    int      initialized;
    int32_t  width;
    int32_t  height;
    float    scale;
    int32_t  headless;
    int32_t  visible;
    int32_t  floating;
    uint64_t frames_presented;
    uint64_t vsync_count;
    uint8_t *bgra;
    size_t   bgra_cap;

    /* Optional HFB1 output file path (set via HAPSIM_SHM_OUT env or hapsim_linux_set_shm_out) */
    char     shm_out_path[512];

    /* Optional attached POSIX shm input buffer */
    int      shm_in_fd;
    uint8_t *shm_in_ptr;
    size_t   shm_in_size;
    int32_t  shm_in_w;
    int32_t  shm_in_h;

    /* Event ring queue */
    pthread_mutex_t q_lock;
    pthread_cond_t  q_cond;
    HapsimEvent     q_buf[EV_QUEUE_CAP];
    size_t          q_head;
    size_t          q_count;
    uint64_t        q_seq;
    uint64_t        q_dropped;
    int             stop_requested;

    HapsimLinuxGpuInfo gpu_info;
    X11Sink         x11;
} g_win = {
    .fb_lock = PTHREAD_MUTEX_INITIALIZER,
    .q_lock  = PTHREAD_MUTEX_INITIALIZER,
    .q_cond  = PTHREAD_COND_INITIALIZER,
    .shm_in_fd = -1,
};

static uint64_t monotonic_nanos(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* ---------------- Zero-dependency RFC 2083 PNG writer ---------------- */

static uint32_t crc32_ieee(const uint8_t *buf, size_t len, uint32_t seed) {
    uint32_t c = ~seed;
    for (size_t i = 0; i < len; i++) {
        c ^= buf[i];
        for (int k = 0; k < 8; k++) {
            c = (c >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(c & 1u)));
        }
    }
    return ~c;
}

static uint32_t adler32_calc(const uint8_t *buf, size_t len) {
    uint32_t s1 = 1, s2 = 0;
    for (size_t i = 0; i < len; i++) {
        s1 = (s1 + buf[i]) % 65521u;
        s2 = (s2 + s1) % 65521u;
    }
    return (s2 << 16) | s1;
}

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xFF);
    p[1] = (uint8_t)((v >> 16) & 0xFF);
    p[2] = (uint8_t)((v >> 8) & 0xFF);
    p[3] = (uint8_t)(v & 0xFF);
}

static int write_png_chunk(FILE *fp, const char tag[4], const uint8_t *data, uint32_t len) {
    uint8_t len_be[4], crc_be[4];
    put_be32(len_be, len);
    uint32_t crc = crc32_ieee((const uint8_t *)tag, 4, 0);
    if (len > 0 && data) crc = crc32_ieee(data, len, crc);
    put_be32(crc_be, crc);
    if (fwrite(len_be, 1, 4, fp) != 4) return -1;
    if (fwrite(tag, 1, 4, fp) != 4) return -1;
    if (len > 0 && fwrite(data, 1, len, fp) != len) return -1;
    if (fwrite(crc_be, 1, 4, fp) != 4) return -1;
    return 0;
}

/* Try runtime libz.so.1 compress2; fall back to valid uncompressed zlib stream */
typedef int (*pfn_compress2)(uint8_t *dest, unsigned long *destLen,
                             const uint8_t *source, unsigned long sourceLen, int level);
typedef unsigned long (*pfn_compressBound)(unsigned long sourceLen);

static uint8_t *zlib_wrap_bytes(const uint8_t *src, size_t src_len, size_t *out_len) {
    static int probed = 0;
    static pfn_compress2 fn_c2 = NULL;
    static pfn_compressBound fn_cb = NULL;
    if (!probed) {
        probed = 1;
        void *z = dlopen("libz.so.1", RTLD_LAZY | RTLD_LOCAL);
        if (!z) z = dlopen("libz.so", RTLD_LAZY | RTLD_LOCAL);
        if (z) {
            fn_c2 = (pfn_compress2)dlsym(z, "compress2");
            fn_cb = (pfn_compressBound)dlsym(z, "compressBound");
        }
    }
    if (fn_c2 && fn_cb) {
        unsigned long cap = fn_cb((unsigned long)src_len);
        uint8_t *dst = (uint8_t *)malloc(cap);
        if (dst) {
            unsigned long dlen = cap;
            if (fn_c2(dst, &dlen, src, (unsigned long)src_len, 6) == 0) {
                *out_len = (size_t)dlen;
                return dst;
            }
            free(dst);
        }
    }
    /* Stored-block fallback: 2-byte zlib hdr + N*(5 + <=65535) + 4-byte adler32 */
    size_t blocks = (src_len + 65534u) / 65535u;
    if (blocks == 0) blocks = 1;
    size_t total = 2u + blocks * 5u + src_len + 4u;
    uint8_t *out = (uint8_t *)malloc(total);
    if (!out) return NULL;
    size_t pos = 0;
    out[pos++] = 0x78;
    out[pos++] = 0x01;
    size_t rem = src_len;
    size_t off = 0;
    do {
        uint16_t chunk = rem > 65535u ? 65535u : (uint16_t)rem;
        int is_last = (rem <= 65535u);
        out[pos++] = (uint8_t)(is_last ? 0x01 : 0x00);
        out[pos++] = (uint8_t)(chunk & 0xFF);
        out[pos++] = (uint8_t)((chunk >> 8) & 0xFF);
        uint16_t nlen = (uint16_t)(~chunk);
        out[pos++] = (uint8_t)(nlen & 0xFF);
        out[pos++] = (uint8_t)((nlen >> 8) & 0xFF);
        if (chunk > 0) {
            memcpy(out + pos, src + off, chunk);
            pos += chunk;
            off += chunk;
            rem -= chunk;
        }
    } while (rem > 0);
    uint32_t adl = adler32_calc(src, src_len);
    put_be32(out + pos, adl);
    pos += 4;
    *out_len = pos;
    return out;
}

static int encode_bgra_png_file(const char *path, const uint8_t *bgra, int32_t w, int32_t h) {
    if (!path || !bgra || w <= 0 || h <= 0) return -1;
    size_t row_bytes = (size_t)w * 4u;
    size_t raw_len = ((size_t)row_bytes + 1u) * (size_t)h;
    uint8_t *raw = (uint8_t *)malloc(raw_len);
    if (!raw) return -2;

    for (int32_t y = 0; y < h; y++) {
        uint8_t *dst = raw + (size_t)y * (row_bytes + 1u);
        const uint8_t *src = bgra + (size_t)y * row_bytes;
        dst[0] = 0; /* filter: None */
        for (int32_t x = 0; x < w; x++) {
            dst[1 + x * 4 + 0] = src[x * 4 + 2]; /* R */
            dst[1 + x * 4 + 1] = src[x * 4 + 1]; /* G */
            dst[1 + x * 4 + 2] = src[x * 4 + 0]; /* B */
            dst[1 + x * 4 + 3] = src[x * 4 + 3]; /* A */
        }
    }

    size_t zlen = 0;
    uint8_t *zbuf = zlib_wrap_bytes(raw, raw_len, &zlen);
    free(raw);
    if (!zbuf) return -3;

    FILE *fp = fopen(path, "wb");
    if (!fp) {
        free(zbuf);
        return -4;
    }
    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    uint8_t ihdr[13];
    put_be32(ihdr + 0, (uint32_t)w);
    put_be32(ihdr + 4, (uint32_t)h);
    ihdr[8] = 8; /* bit depth */
    ihdr[9] = 6; /* RGBA */
    ihdr[10] = 0;
    ihdr[11] = 0;
    ihdr[12] = 0;

    int rc = 0;
    if (fwrite(sig, 1, 8, fp) != 8) rc = -5;
    if (rc == 0 && write_png_chunk(fp, "IHDR", ihdr, 13) != 0) rc = -6;
    if (rc == 0 && write_png_chunk(fp, "IDAT", zbuf, (uint32_t)zlen) != 0) rc = -7;
    if (rc == 0 && write_png_chunk(fp, "IEND", NULL, 0) != 0) rc = -8;
    fclose(fp);
    free(zbuf);
    return rc;
}

/* ---------------- Optional X11 window helper (dlopen only) ---------------- */

static int x11_init_locked(int32_t w, int32_t h, const char *title) {
    const char *disp = getenv("DISPLAY");
    if (!disp || !disp[0]) return -1;
    void *so = dlopen("libX11.so.6", RTLD_LAZY | RTLD_LOCAL);
    if (!so) return -2;

    X11Sink *x = &g_win.x11;
    memset(x, 0, sizeof(*x));
    x->x11_so = so;
    x->XOpenDisplay = (Display *(*)(const char *))dlsym(so, "XOpenDisplay");
    x->XCloseDisplay = (int (*)(Display *))dlsym(so, "XCloseDisplay");
    x->XDefaultScreen = (int (*)(Display *))dlsym(so, "XDefaultScreen");
    x->XRootWindow = (Window (*)(Display *, int))dlsym(so, "XRootWindow");
    x->XDefaultDepth = (int (*)(Display *, int))dlsym(so, "XDefaultDepth");
    x->XDefaultVisual = (Visual *(*)(Display *, int))dlsym(so, "XDefaultVisual");
    x->XCreateSimpleWindow = (Window (*)(Display *, Window, int, int, unsigned int, unsigned int,
                                         unsigned int, unsigned long, unsigned long))dlsym(so, "XCreateSimpleWindow");
    x->XStoreName = (int (*)(Display *, Window, const char *))dlsym(so, "XStoreName");
    x->XMapWindow = (int (*)(Display *, Window))dlsym(so, "XMapWindow");
    x->XDestroyWindow = (int (*)(Display *, Window))dlsym(so, "XDestroyWindow");
    x->XDefaultGC = (GC (*)(Display *, int))dlsym(so, "XDefaultGC");
    x->XCreateImage = (MinimalXImage *(*)(Display *, Visual *, unsigned int, int, int, char *,
                                          unsigned int, unsigned int, int, int))dlsym(so, "XCreateImage");
    x->XPutImage = (int (*)(Display *, Window, GC, MinimalXImage *, int, int, int, int,
                            unsigned int, unsigned int))dlsym(so, "XPutImage");
    x->XFlush = (int (*)(Display *))dlsym(so, "XFlush");
    x->XFree = (int (*)(void *))dlsym(so, "XFree");

    if (!x->XOpenDisplay || !x->XCreateSimpleWindow || !x->XPutImage || !x->XCreateImage) {
        dlclose(so);
        memset(x, 0, sizeof(*x));
        return -3;
    }
    x->dpy = x->XOpenDisplay(NULL);
    if (!x->dpy) {
        dlclose(so);
        memset(x, 0, sizeof(*x));
        return -4;
    }
    x->screen = x->XDefaultScreen(x->dpy);
    x->depth = x->XDefaultDepth(x->dpy, x->screen);
    x->visual = x->XDefaultVisual(x->dpy, x->screen);
    x->gc = x->XDefaultGC(x->dpy, x->screen);
    x->win = x->XCreateSimpleWindow(x->dpy, x->XRootWindow(x->dpy, x->screen),
                                    0, 0, (unsigned int)w, (unsigned int)h, 0, 0, 0);
    if (title && x->XStoreName) x->XStoreName(x->dpy, x->win, title);
    if (x->XMapWindow) x->XMapWindow(x->dpy, x->win);
    if (x->XFlush) x->XFlush(x->dpy);
    x->active = 1;
    return 0;
}

static void x11_present_locked(const uint8_t *bgra, int32_t w, int32_t h) {
    X11Sink *x = &g_win.x11;
    if (!x->active || !x->dpy || !bgra) return;
    /* ZPixmap == 2 in X11 */
    MinimalXImage *img = x->XCreateImage(x->dpy, x->visual, (unsigned int)x->depth,
                                         2, 0, (char *)bgra, (unsigned int)w, (unsigned int)h, 32, w * 4);
    if (!img) return;
    x->XPutImage(x->dpy, x->win, x->gc, img, 0, 0, 0, 0, (unsigned int)w, (unsigned int)h);
    x->XFlush(x->dpy);
    img->data = NULL; /* owned by g_win.bgra */
    x->XFree(img);
}

static void x11_destroy_locked(void) {
    X11Sink *x = &g_win.x11;
    if (x->active && x->dpy) {
        if (x->XDestroyWindow && x->win) x->XDestroyWindow(x->dpy, x->win);
        if (x->XCloseDisplay) x->XCloseDisplay(x->dpy);
    }
    if (x->x11_so) dlclose(x->x11_so);
    memset(x, 0, sizeof(*x));
}

/* ---------------- HFB1 atomic file publisher ---------------- */

static void publish_hfb1_locked(void) {
    if (!g_win.shm_out_path[0] || !g_win.bgra || g_win.width <= 0 || g_win.height <= 0) return;
    char tmp_path[540];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", g_win.shm_out_path);
    FILE *fp = fopen(tmp_path, "wb");
    if (!fp) return;

    HapsimFbHeaderV1 hdr;
    memcpy(hdr.magic, HAPSIM_FB_MAGIC_V1, 4);
    hdr.version = 1;
    hdr.seq = g_win.frames_presented;
    hdr.width = (uint32_t)g_win.width;
    hdr.height = (uint32_t)g_win.height;
    hdr.stride = (uint32_t)g_win.width * 4u;
    hdr.format = HAPSIM_FB_FMT_BGRA;

    size_t px_bytes = (size_t)g_win.width * (size_t)g_win.height * 4u;
    int ok = (fwrite(&hdr, 1, sizeof(hdr), fp) == sizeof(hdr)) &&
             (fwrite(g_win.bgra, 1, px_bytes, fp) == px_bytes);
    fclose(fp);
    if (ok) {
        rename(tmp_path, g_win.shm_out_path);
    } else {
        unlink(tmp_path);
    }
}

/* ---------------- Public C ABI (matches native/window/hapsim_window.h) ---------------- */

int hapsim_win_abi_version(void) {
    return HAPSIM_WINDOW_ABI_VERSION;
}

int hapsim_linux_set_shm_out(const char *path) {
    pthread_mutex_lock(&g_win.fb_lock);
    if (path && path[0]) {
        snprintf(g_win.shm_out_path, sizeof(g_win.shm_out_path), "%s", path);
    } else {
        g_win.shm_out_path[0] = '\0';
    }
    pthread_mutex_unlock(&g_win.fb_lock);
    return 0;
}

int hapsim_linux_get_gpu_info(HapsimLinuxGpuInfo *out) {
    if (!out) return -1;
    pthread_mutex_lock(&g_win.fb_lock);
    *out = g_win.gpu_info;
    pthread_mutex_unlock(&g_win.fb_lock);
    return 0;
}

int hapsim_win_create(const HapsimWindowConfig *cfg) {
    if (!cfg || cfg->width <= 0 || cfg->height <= 0) return -1;
    pthread_mutex_lock(&g_win.fb_lock);

    size_t need = (size_t)cfg->width * (size_t)cfg->height * 4u;
    uint8_t *buf = (uint8_t *)calloc(1, need);
    if (!buf) {
        pthread_mutex_unlock(&g_win.fb_lock);
        return -2;
    }
    free(g_win.bgra);
    g_win.bgra = buf;
    g_win.bgra_cap = need;
    g_win.width = cfg->width;
    g_win.height = cfg->height;
    g_win.scale = cfg->scale > 0.1f ? cfg->scale : 1.5f;
    g_win.headless = cfg->headless ? 1 : 0;
    g_win.floating = cfg->float_on_top ? 1 : 0;
    g_win.frames_presented = 0;
    g_win.vsync_count = 0;
    g_win.stop_requested = 0;

    const char *env_shm = getenv("HAPSIM_SHM_OUT");
    if (env_shm && env_shm[0] && !g_win.shm_out_path[0]) {
        snprintf(g_win.shm_out_path, sizeof(g_win.shm_out_path), "%s", env_shm);
    }

    hapsim_linux_probe_gpu(&g_win.gpu_info);
    g_win.visible = 0;
    if (!g_win.headless) {
        const char *win_mode = getenv("HAPSIM_LINUX_WINDOW");
        if ((!win_mode || strcmp(win_mode, "x11") == 0 || strcmp(win_mode, "auto") == 0) &&
            x11_init_locked(cfg->width, cfg->height, cfg->title ? cfg->title : "hapsim") == 0) {
            g_win.visible = 1;
            g_win.gpu_info.render_kind = HAPSIM_LINUX_RENDER_X11_SW;
        } else {
            /* Graceful headless fallback if no X11 display is reachable */
            g_win.headless = 1;
        }
    }

    g_win.initialized = 1;
    pthread_mutex_unlock(&g_win.fb_lock);
    return 0;
}

void hapsim_win_destroy(void) {
    hapsim_win_detach_shm();
    pthread_mutex_lock(&g_win.fb_lock);
    x11_destroy_locked();
    free(g_win.bgra);
    g_win.bgra = NULL;
    g_win.bgra_cap = 0;
    g_win.initialized = 0;
    g_win.visible = 0;
    pthread_mutex_unlock(&g_win.fb_lock);
}

void hapsim_win_run_loop(void) {
    pthread_mutex_lock(&g_win.q_lock);
    while (!g_win.stop_requested) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 50000000L; /* 50ms */
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&g_win.q_cond, &g_win.q_lock, &ts);
    }
    pthread_mutex_unlock(&g_win.q_lock);
}

void hapsim_win_pump_events(int32_t timeout_ms) {
    if (timeout_ms <= 0) return;
    struct timespec ts = { timeout_ms / 1000, (timeout_ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

void hapsim_win_stop(void) {
    pthread_mutex_lock(&g_win.q_lock);
    g_win.stop_requested = 1;
    pthread_cond_broadcast(&g_win.q_cond);
    pthread_mutex_unlock(&g_win.q_lock);
}

int hapsim_win_present_bgra(const uint8_t *bgra, int32_t width, int32_t height, int32_t stride_bytes) {
    if (!bgra || width <= 0 || height <= 0) return -1;
    int32_t row = width * 4;
    if (stride_bytes <= 0) stride_bytes = row;
    if (stride_bytes < row) return -2;

    pthread_mutex_lock(&g_win.fb_lock);
    size_t need = (size_t)row * (size_t)height;
    if (need > g_win.bgra_cap) {
        uint8_t *nb = (uint8_t *)realloc(g_win.bgra, need);
        if (!nb) {
            pthread_mutex_unlock(&g_win.fb_lock);
            return -3;
        }
        g_win.bgra = nb;
        g_win.bgra_cap = need;
    }
    g_win.width = width;
    g_win.height = height;
    if (stride_bytes == row) {
        memcpy(g_win.bgra, bgra, need);
    } else {
        for (int32_t y = 0; y < height; y++) {
            memcpy(g_win.bgra + (size_t)y * (size_t)row,
                   bgra + (size_t)y * (size_t)stride_bytes, (size_t)row);
        }
    }
    g_win.frames_presented++;
    g_win.vsync_count++;
    publish_hfb1_locked();
    if (g_win.x11.active) {
        x11_present_locked(g_win.bgra, width, height);
    }
    pthread_mutex_unlock(&g_win.fb_lock);
    return 0;
}

int hapsim_win_present_iosurface_id(uint32_t surface_id) {
    (void)surface_id;
    return -ENOSYS; /* macOS-only */
}

int hapsim_win_attach_shm(const char *shm_name, int32_t width, int32_t height) {
    if (!shm_name || width <= 0 || height <= 0) return -1;
    hapsim_win_detach_shm();

    size_t sz = (size_t)width * (size_t)height * 4u;
    int fd = open(shm_name, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        char path[256];
        snprintf(path, sizeof(path), "/dev/shm/%s", shm_name[0] == '/' ? shm_name + 1 : shm_name);
        fd = open(path, O_RDONLY | O_CLOEXEC);
    }
    if (fd < 0) return -2;

    void *ptr = mmap(NULL, sz, PROT_READ, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
        close(fd);
        return -3;
    }
    pthread_mutex_lock(&g_win.fb_lock);
    g_win.shm_in_fd = fd;
    g_win.shm_in_ptr = (uint8_t *)ptr;
    g_win.shm_in_size = sz;
    g_win.shm_in_w = width;
    g_win.shm_in_h = height;
    pthread_mutex_unlock(&g_win.fb_lock);
    return 0;
}

int hapsim_win_present_shm(void) {
    pthread_mutex_lock(&g_win.fb_lock);
    const uint8_t *p = g_win.shm_in_ptr;
    int32_t w = g_win.shm_in_w, h = g_win.shm_in_h;
    pthread_mutex_unlock(&g_win.fb_lock);
    if (!p || w <= 0 || h <= 0) return -1;
    return hapsim_win_present_bgra(p, w, h, w * 4);
}

void hapsim_win_detach_shm(void) {
    pthread_mutex_lock(&g_win.fb_lock);
    if (g_win.shm_in_ptr && g_win.shm_in_size > 0) {
        munmap(g_win.shm_in_ptr, g_win.shm_in_size);
    }
    if (g_win.shm_in_fd >= 0) close(g_win.shm_in_fd);
    g_win.shm_in_ptr = NULL;
    g_win.shm_in_size = 0;
    g_win.shm_in_fd = -1;
    g_win.shm_in_w = 0;
    g_win.shm_in_h = 0;
    pthread_mutex_unlock(&g_win.fb_lock);
}

int hapsim_win_save_png(const char *path) {
    pthread_mutex_lock(&g_win.fb_lock);
    if (!g_win.bgra || g_win.width <= 0 || g_win.height <= 0) {
        pthread_mutex_unlock(&g_win.fb_lock);
        return -1;
    }
    int32_t w = g_win.width, h = g_win.height;
    size_t sz = (size_t)w * (size_t)h * 4u;
    uint8_t *snap = (uint8_t *)malloc(sz);
    if (!snap) {
        pthread_mutex_unlock(&g_win.fb_lock);
        return -2;
    }
    memcpy(snap, g_win.bgra, sz);
    pthread_mutex_unlock(&g_win.fb_lock);

    int rc = encode_bgra_png_file(path, snap, w, h);
    free(snap);
    return rc;
}

int hapsim_win_copy_bgra(uint8_t *out_buf, size_t buf_size, int32_t *out_w, int32_t *out_h) {
    if (!out_buf) return -1;
    pthread_mutex_lock(&g_win.fb_lock);
    int32_t w = g_win.width, h = g_win.height;
    size_t need = (size_t)w * (size_t)h * 4u;
    if (!g_win.bgra || need == 0 || buf_size < need) {
        pthread_mutex_unlock(&g_win.fb_lock);
        return -2;
    }
    memcpy(out_buf, g_win.bgra, need);
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    pthread_mutex_unlock(&g_win.fb_lock);
    return (int)need;
}

int hapsim_win_record_start(const char *path) {
    (void)path;
    return -ENOSYS; /* Handled by Linux OpenH264/VP9/FFmpeg stream pipeline */
}

int64_t hapsim_win_record_stop(void) {
    return -1;
}

int hapsim_win_post_event(int32_t type, float x, float y, float v) {
    pthread_mutex_lock(&g_win.q_lock);
    if (g_win.q_count >= EV_QUEUE_CAP) {
        g_win.q_dropped++;
    } else {
        size_t idx = (g_win.q_head + g_win.q_count) % EV_QUEUE_CAP;
        g_win.q_buf[idx].type = type;
        g_win.q_buf[idx].x = x;
        g_win.q_buf[idx].y = y;
        g_win.q_buf[idx].v = v;
        g_win.q_buf[idx].nanos = monotonic_nanos();
        g_win.q_count++;
    }
    g_win.q_seq++;
    pthread_cond_broadcast(&g_win.q_cond);
    pthread_mutex_unlock(&g_win.q_lock);
    return 0;
}

int hapsim_win_poll_event(HapsimEvent *out_ev) {
    if (!out_ev) return 0;
    pthread_mutex_lock(&g_win.q_lock);
    if (g_win.q_count == 0) {
        pthread_mutex_unlock(&g_win.q_lock);
        return 0;
    }
    *out_ev = g_win.q_buf[g_win.q_head];
    g_win.q_head = (g_win.q_head + 1) % EV_QUEUE_CAP;
    g_win.q_count--;
    pthread_mutex_unlock(&g_win.q_lock);
    return 1;
}

uint64_t hapsim_win_wait_event(uint64_t seen_seq, int32_t timeout_ms) {
    pthread_mutex_lock(&g_win.q_lock);
    if (g_win.q_seq == seen_seq && timeout_ms > 0) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += timeout_ms / 1000;
        ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&g_win.q_cond, &g_win.q_lock, &ts);
    }
    uint64_t cur = g_win.q_seq;
    pthread_mutex_unlock(&g_win.q_lock);
    return cur;
}

uint64_t hapsim_win_event_seq(void) {
    pthread_mutex_lock(&g_win.q_lock);
    uint64_t s = g_win.q_seq;
    pthread_mutex_unlock(&g_win.q_lock);
    return s;
}

int hapsim_win_resize(int32_t width, int32_t height, float scale) {
    if (width <= 0 || height <= 0) return -1;
    pthread_mutex_lock(&g_win.fb_lock);
    size_t need = (size_t)width * (size_t)height * 4u;
    uint8_t *nb = (uint8_t *)calloc(1, need);
    if (!nb) {
        pthread_mutex_unlock(&g_win.fb_lock);
        return -2;
    }
    free(g_win.bgra);
    g_win.bgra = nb;
    g_win.bgra_cap = need;
    g_win.width = width;
    g_win.height = height;
    if (scale > 0.1f) g_win.scale = scale;
    pthread_mutex_unlock(&g_win.fb_lock);
    return 0;
}

void hapsim_win_set_title(const char *title, const char *subtitle) {
    (void)subtitle;
    pthread_mutex_lock(&g_win.fb_lock);
    if (g_win.x11.active && g_win.x11.XStoreName && title) {
        g_win.x11.XStoreName(g_win.x11.dpy, g_win.x11.win, title);
        g_win.x11.XFlush(g_win.x11.dpy);
    }
    pthread_mutex_unlock(&g_win.fb_lock);
}

void hapsim_win_set_mode(int32_t mode) { (void)mode; }
void hapsim_win_set_float(int32_t enabled) {
    pthread_mutex_lock(&g_win.fb_lock);
    g_win.floating = enabled ? 1 : 0;
    pthread_mutex_unlock(&g_win.fb_lock);
}
void hapsim_win_set_system_bars(int32_t status_px, int32_t nav_px, int32_t dark_status, int32_t dark_nav) {
    (void)status_px; (void)nav_px; (void)dark_status; (void)dark_nav;
}
void hapsim_win_set_cursor(float x, float y, int32_t pressed, int32_t hide) {
    (void)x; (void)y; (void)pressed; (void)hide;
}

void hapsim_win_get_stats(HapsimWindowStats *out_stats) {
    if (!out_stats) return;
    memset(out_stats, 0, sizeof(*out_stats));
    pthread_mutex_lock(&g_win.fb_lock);
    out_stats->width = g_win.width;
    out_stats->height = g_win.height;
    out_stats->scale = g_win.scale;
    out_stats->headless = g_win.headless;
    out_stats->visible = g_win.visible;
    out_stats->floating = g_win.floating;
    out_stats->recording = 0;
    out_stats->frames_presented = g_win.frames_presented;
    out_stats->vsync_count = g_win.vsync_count;
    out_stats->current_iosurface_id = 0;
    pthread_mutex_unlock(&g_win.fb_lock);

    pthread_mutex_lock(&g_win.q_lock);
    out_stats->queue_dropped = g_win.q_dropped;
    pthread_mutex_unlock(&g_win.q_lock);
}
