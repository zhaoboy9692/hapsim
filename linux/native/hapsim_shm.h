/*
 * hapsim_shm.h — Cross-platform BGRA shared framebuffer protocol for hapsim.
 *
 * Compatible with host/window_bridge.py HeadlessDisplayBackend ("HFB1") and
 * extends it with an optional lock-free double-buffered seqlock layout ("HFB2")
 * for high-FPS Linux ARM64 streaming (inspired by ReHarmony RK3588 SHM seqlock).
 */

#ifndef HAPSIM_SHM_H
#define HAPSIM_SHM_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HAPSIM_FB_MAGIC_V1 "HFB1"
#define HAPSIM_FB_MAGIC_V2 "HFB2"
#define HAPSIM_FB_FMT_BGRA 0x42475241u /* 'BGRA' */
#define HAPSIM_FB_FMT_RGBA 0x52474241u /* 'RGBA' */

/*
 * HFB1: 32-byte little-endian header followed immediately by `height * stride`
 * bytes of BGRA8888 pixels. Published atomically via temp file + rename(2)
 * or POSIX shm write + seq bump.
 *
 * Matches host/window_bridge.py:
 *   struct.pack("<4sIQIIII", b"HFB1", 1, seq, width, height, row, 0x42475241)
 */
#pragma pack(push, 1)
typedef struct {
    char     magic[4];   /* "HFB1" */
    uint32_t version;    /* 1 */
    uint64_t seq;        /* monotonic frame counter (starts at 1) */
    uint32_t width;      /* pixels */
    uint32_t height;     /* pixels */
    uint32_t stride;     /* bytes per row (>= width * 4) */
    uint32_t format;     /* HAPSIM_FB_FMT_BGRA */
} HapsimFbHeaderV1;
#pragma pack(pop)

_Static_assert(sizeof(HapsimFbHeaderV1) == 32, "HapsimFbHeaderV1 must be exactly 32 bytes");

/*
 * HFB2: 64-byte cache-line-aligned seqlock header for mmap/POSIX shm double buffering.
 * Writer increments `seq` to odd before writing slot `(seq/2) & 1`, issues release fence,
 * updates `active_slot`, then increments `seq` to even.
 * Reader loads `seq` (retry if odd), reads `active_slot`, copies pixels, re-reads `seq`
 * (retry up to 5 times if changed -> tear-free snapshot).
 */
typedef struct {
    char     magic[4];       /* "HFB2" */
    uint32_t version;        /* 2 */
    uint64_t seq;            /* atomic seqlock counter (even = quiescent) */
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t format;         /* HAPSIM_FB_FMT_BGRA */
    uint32_t active_slot;    /* 0 or 1 */
    uint32_t slot_bytes;     /* byte size of each pixel slot */
    uint64_t timestamp_ns;   /* CLOCK_MONOTONIC capture timestamp */
    uint8_t  reserved[16];
} HapsimFbHeaderV2;

_Static_assert(sizeof(HapsimFbHeaderV2) == 64, "HapsimFbHeaderV2 must be exactly 64 bytes");

/* Linux ARM64 GPU / render backend capabilities probed at runtime */
typedef enum {
    HAPSIM_LINUX_RENDER_CPU_RASTER      = 0,
    HAPSIM_LINUX_RENDER_EGL_SURFACELESS = 1, /* Mesa llvmpipe / lavapipe (headless CI/Docker) */
    HAPSIM_LINUX_RENDER_EGL_GBM_DRM     = 2, /* Hardware GPU via /dev/dri/renderD128 (RK3588 Mali/Panfrost) */
    HAPSIM_LINUX_RENDER_X11_SW          = 3, /* Local desktop X11 window (BGRA XImage) */
    HAPSIM_LINUX_RENDER_WAYLAND_SHM     = 4, /* Local desktop Wayland wl_shm (planned hook) */
} HapsimLinuxRenderKind;

typedef struct {
    int32_t render_kind;          /* HapsimLinuxRenderKind */
    int32_t page_size;            /* sysconf(_SC_PAGESIZE): 4096 / 16384 / 65536 */
    int32_t has_egl;              /* libEGL.so.1 loaded & initialized */
    int32_t has_gles3;            /* libGLESv2.so.2 loaded */
    int32_t has_drm_render;       /* /dev/dri/renderD128 accessible */
    int32_t has_mali_dev;         /* /dev/mali0 present (RK3588 / Rockchip Mali-G610) */
    int32_t has_x11_display;      /* $DISPLAY set and libX11.so.6 loadable */
    int32_t has_wayland_display;  /* $WAYLAND_DISPLAY set */
    int32_t egl_major;
    int32_t egl_minor;
    char    egl_vendor[128];
    char    gl_renderer[128];
    char    drm_node[64];
} HapsimLinuxGpuInfo;

#ifdef __cplusplus
}
#endif

#endif /* HAPSIM_SHM_H */
