#include "ohos_internal.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

/* ==========================================================================
 * 1. 共享视频帧提交总线（供 NativeWindow FlushBuffer & ANGLE eglSwapBuffers 共用）
 *    - 128 槽 + 每槽独立互斥锁，彻底消灭全局大锁 8MB memcpy 竞争；
 *    - macOS ARM64 支持 IOSurfaceRef 零拷贝 GPU->GPU 直通，消灭多上下文并发 glReadPixels 瓶颈；
 *    - CPU / Linux ARM64 统一输出紧凑 RGBA8888 (stride = width * 4, top-down) 供宿主渲染合成。
 * ========================================================================== */
#define MAX_VIDEO_SURFACES 128
#define MAX_VIDEO_DIM 4096

#ifdef __APPLE__
typedef struct {
  int ready;
  const void *(*CFRetain)(const void *);
  void (*CFRelease)(const void *);
  const void *(*CFNumberCreate)(const void *, long, const void *);
  const void *(*CFDictionaryCreate)(const void *, const void **, const void **, long, const void *, const void *);
  const void *kCFTypeDictionaryKeyCallBacks;
  const void *kCFTypeDictionaryValueCallBacks;
  void *(*IOSurfaceCreate)(const void *);
  int32_t (*IOSurfaceLock)(void *, uint32_t, uint32_t *);
  int32_t (*IOSurfaceUnlock)(void *, uint32_t, uint32_t *);
  void *(*IOSurfaceGetBaseAddress)(void *);
  size_t (*IOSurfaceGetBytesPerRow)(void *);
  size_t (*IOSurfaceGetWidth)(void *);
  size_t (*IOSurfaceGetHeight)(void *);
  const void *kIOSurfaceWidth;
  const void *kIOSurfaceHeight;
  const void *kIOSurfaceBytesPerElement;
  const void *kIOSurfacePixelFormat;
} IosApi;

static IosApi g_ios;
static pthread_once_t g_ios_once = PTHREAD_ONCE_INIT;

static void ios_init_once(void) {
  void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_LAZY | RTLD_LOCAL);
  void *io = dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface", RTLD_LAZY | RTLD_LOCAL);
  if (!cf || !io) return;
  g_ios.CFRetain = dlsym(cf, "CFRetain");
  g_ios.CFRelease = dlsym(cf, "CFRelease");
  g_ios.CFNumberCreate = dlsym(cf, "CFNumberCreate");
  g_ios.CFDictionaryCreate = dlsym(cf, "CFDictionaryCreate");
  g_ios.kCFTypeDictionaryKeyCallBacks = dlsym(cf, "kCFTypeDictionaryKeyCallBacks");
  g_ios.kCFTypeDictionaryValueCallBacks = dlsym(cf, "kCFTypeDictionaryValueCallBacks");

  g_ios.IOSurfaceCreate = dlsym(io, "IOSurfaceCreate");
  g_ios.IOSurfaceLock = dlsym(io, "IOSurfaceLock");
  g_ios.IOSurfaceUnlock = dlsym(io, "IOSurfaceUnlock");
  g_ios.IOSurfaceGetBaseAddress = dlsym(io, "IOSurfaceGetBaseAddress");
  g_ios.IOSurfaceGetBytesPerRow = dlsym(io, "IOSurfaceGetBytesPerRow");
  g_ios.IOSurfaceGetWidth = dlsym(io, "IOSurfaceGetWidth");
  g_ios.IOSurfaceGetHeight = dlsym(io, "IOSurfaceGetHeight");

  const void *const *p;
  if ((p = (const void *const *)dlsym(io, "kIOSurfaceWidth"))) g_ios.kIOSurfaceWidth = *p;
  if ((p = (const void *const *)dlsym(io, "kIOSurfaceHeight"))) g_ios.kIOSurfaceHeight = *p;
  if ((p = (const void *const *)dlsym(io, "kIOSurfaceBytesPerElement"))) g_ios.kIOSurfaceBytesPerElement = *p;
  if ((p = (const void *const *)dlsym(io, "kIOSurfacePixelFormat"))) g_ios.kIOSurfacePixelFormat = *p;

  if (g_ios.CFRetain && g_ios.CFRelease && g_ios.CFNumberCreate && g_ios.CFDictionaryCreate &&
      g_ios.IOSurfaceCreate && g_ios.IOSurfaceLock && g_ios.IOSurfaceUnlock &&
      g_ios.IOSurfaceGetBaseAddress && g_ios.IOSurfaceGetBytesPerRow &&
      g_ios.kIOSurfaceWidth && g_ios.kIOSurfaceHeight &&
      g_ios.kIOSurfaceBytesPerElement && g_ios.kIOSurfacePixelFormat) {
    g_ios.ready = 1;
  }
}

static int ios_ensure_ready(void) {
  pthread_once(&g_ios_once, ios_init_once);
  return g_ios.ready;
}

static void *ios_create_bgra(int32_t w, int32_t h) {
  if (!ios_ensure_ready() || w <= 0 || h <= 0 || w > MAX_VIDEO_DIM || h > MAX_VIDEO_DIM) return NULL;
  int32_t bpe = 4;
  int32_t pix = 0x42475241; /* 'BGRA' */
  const void *nw = g_ios.CFNumberCreate(NULL, 3, &w);
  const void *nh = g_ios.CFNumberCreate(NULL, 3, &h);
  const void *nb = g_ios.CFNumberCreate(NULL, 3, &bpe);
  const void *np = g_ios.CFNumberCreate(NULL, 3, &pix);
  const void *keys[4] = {g_ios.kIOSurfaceWidth, g_ios.kIOSurfaceHeight,
                         g_ios.kIOSurfaceBytesPerElement, g_ios.kIOSurfacePixelFormat};
  const void *vals[4] = {nw, nh, nb, np};
  const void *dict = g_ios.CFDictionaryCreate(NULL, keys, vals, 4,
                                              g_ios.kCFTypeDictionaryKeyCallBacks,
                                              g_ios.kCFTypeDictionaryValueCallBacks);
  void *surf = dict ? g_ios.IOSurfaceCreate(dict) : NULL;
  if (dict) g_ios.CFRelease(dict);
  if (nw) g_ios.CFRelease(nw);
  if (nh) g_ios.CFRelease(nh);
  if (nb) g_ios.CFRelease(nb);
  if (np) g_ios.CFRelease(np);
  return surf;
}

static inline void *ios_retain(void *io) {
  if (io && ios_ensure_ready()) return (void *)g_ios.CFRetain(io);
  return NULL;
}

static inline void ios_release(void *io) {
  if (io && ios_ensure_ready()) g_ios.CFRelease(io);
}
#else
static inline __attribute__((unused)) void *ios_retain(void *io) { (void)io; return NULL; }
static inline __attribute__((unused)) void ios_release(void *io) { (void)io; }
#endif

typedef struct {
  pthread_mutex_t mu;
  int in_use;
  uint64_t surface_id;
  int32_t reg_w;
  int32_t reg_h;
  uint8_t *rgba;
  size_t rgba_cap;
  int32_t frame_w;
  int32_t frame_h;
  void *iosurface;
  int32_t io_w;
  int32_t io_h;
  int io_from_gl;
  int64_t timestamp_ns;
  uint64_t seq;
} VideoSurfaceSlot;

static pthread_mutex_t g_video_tbl_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t g_video_slots_once = PTHREAD_ONCE_INIT;
static VideoSurfaceSlot g_video_slots[MAX_VIDEO_SURFACES];
static uint64_t g_last_active_surface_id = 0;
static OhosVideoFrameCallback g_video_cb = NULL;
static void *g_video_cb_user = NULL;

static void video_slots_init_once(void) {
  for (int i = 0; i < MAX_VIDEO_SURFACES; i++) {
    pthread_mutex_init(&g_video_slots[i].mu, NULL);
  }
}

static inline void ensure_video_slots(void) {
  pthread_once(&g_video_slots_once, video_slots_init_once);
}

static int64_t monotonic_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

/* 查找或分配槽位（仅持表管理轻锁，返回后调用方自行加 s->mu 做数据读写！） */
static VideoSurfaceSlot *find_or_alloc_slot(uint64_t surface_id, int create) {
  ensure_video_slots();
  pthread_mutex_lock(&g_video_tbl_mu);
  int free_idx = -1;
  int oldest_idx = 0;
  uint64_t oldest_seq = UINT64_MAX;
  for (int i = 0; i < MAX_VIDEO_SURFACES; i++) {
    if (g_video_slots[i].in_use) {
      if (g_video_slots[i].surface_id == surface_id) {
        pthread_mutex_unlock(&g_video_tbl_mu);
        return &g_video_slots[i];
      }
      if (g_video_slots[i].seq < oldest_seq) {
        oldest_seq = g_video_slots[i].seq;
        oldest_idx = i;
      }
    } else if (free_idx < 0) {
      free_idx = i;
    }
  }
  if (!create) {
    pthread_mutex_unlock(&g_video_tbl_mu);
    return NULL;
  }
  int idx = (free_idx >= 0) ? free_idx : oldest_idx;
  VideoSurfaceSlot *s = &g_video_slots[idx];
  pthread_mutex_lock(&s->mu);
  void *old_io = s->iosurface;
  s->in_use = 1;
  s->surface_id = surface_id;
  s->reg_w = 0;
  s->reg_h = 0;
  s->frame_w = 0;
  s->frame_h = 0;
  s->iosurface = NULL;
  s->io_w = 0;
  s->io_h = 0;
  s->io_from_gl = 0;
  s->timestamp_ns = 0;
  s->seq = 0;
  pthread_mutex_unlock(&s->mu);
  pthread_mutex_unlock(&g_video_tbl_mu);
  if (old_io) ios_release(old_io);
  return s;
}

void ohos_video_set_frame_callback(OhosVideoFrameCallback cb, void *user) {
  pthread_mutex_lock(&g_video_tbl_mu);
  g_video_cb = cb;
  g_video_cb_user = user;
  pthread_mutex_unlock(&g_video_tbl_mu);
}

void ohos_video_register_surface(uint64_t surface_id, int32_t width, int32_t height) {
  VideoSurfaceSlot *s = find_or_alloc_slot(surface_id, 1);
  if (!s) return;
  pthread_mutex_lock(&s->mu);
  if (s->in_use && s->surface_id == surface_id) {
    if (width > 0 && width <= MAX_VIDEO_DIM) s->reg_w = width;
    if (height > 0 && height <= MAX_VIDEO_DIM) s->reg_h = height;
  }
  pthread_mutex_unlock(&s->mu);
}

void ohos_video_unregister_surface(uint64_t surface_id) {
  ensure_video_slots();
  void *old_io = NULL;
  uint8_t *old_rgba = NULL;
  pthread_mutex_lock(&g_video_tbl_mu);
  for (int i = 0; i < MAX_VIDEO_SURFACES; i++) {
    VideoSurfaceSlot *s = &g_video_slots[i];
    if (s->in_use && s->surface_id == surface_id) {
      pthread_mutex_lock(&s->mu);
      old_io = s->iosurface;
      old_rgba = s->rgba;
      s->in_use = 0;
      s->surface_id = 0;
      s->reg_w = 0;
      s->reg_h = 0;
      s->rgba = NULL;
      s->rgba_cap = 0;
      s->frame_w = 0;
      s->frame_h = 0;
      s->iosurface = NULL;
      s->io_w = 0;
      s->io_h = 0;
      s->io_from_gl = 0;
      s->timestamp_ns = 0;
      s->seq = 0;
      pthread_mutex_unlock(&s->mu);
      if (g_last_active_surface_id == surface_id) g_last_active_surface_id = 0;
      break;
    }
  }
  pthread_mutex_unlock(&g_video_tbl_mu);
  free(old_rgba);
  if (old_io) ios_release(old_io);
}

static void video_lookup_reg_size(uint64_t surface_id, int32_t *w, int32_t *h) {
  VideoSurfaceSlot *s = find_or_alloc_slot(surface_id, 0);
  if (!s) return;
  pthread_mutex_lock(&s->mu);
  if (s->in_use && s->surface_id == surface_id && s->reg_w > 0 && s->reg_h > 0) {
    *w = s->reg_w;
    *h = s->reg_h;
  }
  pthread_mutex_unlock(&s->mu);
}

static int ni_is_registered_surface(uint64_t surface_id);

static void ohos_video_submit_frame(uint64_t surface_id, const uint8_t *rgba,
                                    int32_t width, int32_t height, int64_t ts_ns) {
  if (!rgba || width <= 0 || height <= 0 || width > MAX_VIDEO_DIM || height > MAX_VIDEO_DIM) return;
  size_t need = (size_t)width * (size_t)height * 4u;
  if (ts_ns <= 0) ts_ns = monotonic_ns();

  int is_ni = ni_is_registered_surface(surface_id);
  VideoSurfaceSlot *s = find_or_alloc_slot(surface_id, 1);
  void *old_io = NULL;
  if (s) {
    pthread_mutex_lock(&s->mu);
    if (s->in_use && s->surface_id == surface_id) {
      if (s->rgba_cap < need) {
        uint8_t *grown = (uint8_t *)realloc(s->rgba, need);
        if (grown) {
          s->rgba = grown;
          s->rgba_cap = need;
        }
      }
      if (s->rgba && s->rgba_cap >= need) {
        memcpy(s->rgba, rgba, need);
        s->frame_w = width;
        s->frame_h = height;
        old_io = s->iosurface;
        s->iosurface = NULL;
        s->io_w = 0;
        s->io_h = 0;
        s->io_from_gl = 0;
        s->timestamp_ns = ts_ns;
        s->seq++;
      }
    }
    pthread_mutex_unlock(&s->mu);
  }
  if (old_io) ios_release(old_io);

  OhosVideoFrameCallback cb = NULL;
  void *cb_user = NULL;
  if (!is_ni) {
    pthread_mutex_lock(&g_video_tbl_mu);
    g_last_active_surface_id = surface_id;
    cb = g_video_cb;
    cb_user = g_video_cb_user;
    pthread_mutex_unlock(&g_video_tbl_mu);
  }
  if (cb) {
    cb(surface_id, rgba, width, height, width * 4, ts_ns, cb_user);
  }
}

#ifdef __APPLE__
static void ohos_video_submit_iosurface(uint64_t surface_id, void *iosurf,
                                        int32_t width, int32_t height, int from_gl, int64_t ts_ns) {
  if (!iosurf || width <= 0 || height <= 0 || width > MAX_VIDEO_DIM || height > MAX_VIDEO_DIM) return;
  if (ts_ns <= 0) ts_ns = monotonic_ns();
  VideoSurfaceSlot *s = find_or_alloc_slot(surface_id, 1);
  if (!s) return;
  void *retained = ios_retain(iosurf);
  if (!retained) return;
  void *old_io = NULL;
  pthread_mutex_lock(&s->mu);
  if (s->in_use && s->surface_id == surface_id) {
    old_io = s->iosurface;
    s->iosurface = retained;
    s->io_w = width;
    s->io_h = height;
    s->io_from_gl = from_gl;
    s->frame_w = width;
    s->frame_h = height;
    s->timestamp_ns = ts_ns;
    s->seq++;
    retained = NULL;
  }
  pthread_mutex_unlock(&s->mu);
  if (old_io) ios_release(old_io);
  if (retained) ios_release(retained);
}
#endif

#ifdef __APPLE__
static void ios_bgra_to_rgba_neon(const uint8_t *src, size_t src_bpr, uint8_t *dst, int32_t w, int32_t h) {
  for (int32_t y = 0; y < h; y++) {
    const uint8_t *sr = src + (size_t)y * src_bpr;
    uint8_t *dr = dst + (size_t)y * (size_t)w * 4u;
    int32_t x = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
    uint8x16_t alpha = vdupq_n_u8(255);
    for (; x + 16 <= w; x += 16) {
      uint8x16x4_t bgra = vld4q_u8(sr + (size_t)x * 4u);
      uint8x16x4_t rgba;
      rgba.val[0] = bgra.val[2];
      rgba.val[1] = bgra.val[1];
      rgba.val[2] = bgra.val[0];
      rgba.val[3] = alpha;
      vst4q_u8(dr + (size_t)x * 4u, rgba);
    }
#endif
    for (; x < w; x++) {
      dr[x * 4 + 0] = sr[x * 4 + 2];
      dr[x * 4 + 1] = sr[x * 4 + 1];
      dr[x * 4 + 2] = sr[x * 4 + 0];
      dr[x * 4 + 3] = 255;
    }
  }
}
#endif

int ohos_video_copy_latest_frame(uint64_t surface_id, uint64_t *last_seq,
                                 uint8_t *dst_rgba, size_t dst_cap,
                                 int32_t *out_w, int32_t *out_h, uint64_t *out_surface_id) {
  ensure_video_slots();
  VideoSurfaceSlot *s = NULL;
  if (surface_id != 0) {
    s = find_or_alloc_slot(surface_id, 0);
  } else {
    pthread_mutex_lock(&g_video_tbl_mu);
    uint64_t active_id = g_last_active_surface_id;
    pthread_mutex_unlock(&g_video_tbl_mu);
    if (active_id != 0) s = find_or_alloc_slot(active_id, 0);
    if (!s || (!s->rgba && !s->iosurface) || s->seq == 0) {
      s = NULL;
      uint64_t best_seq = 0;
      pthread_mutex_lock(&g_video_tbl_mu);
      for (int i = 0; i < MAX_VIDEO_SURFACES; i++) {
        if (g_video_slots[i].in_use && (g_video_slots[i].rgba || g_video_slots[i].iosurface) &&
            g_video_slots[i].seq > best_seq) {
          best_seq = g_video_slots[i].seq;
          s = &g_video_slots[i];
        }
      }
      pthread_mutex_unlock(&g_video_tbl_mu);
    }
  }
  if (!s) return 0;
  pthread_mutex_lock(&s->mu);
  if (!s->in_use || s->seq == 0) {
    pthread_mutex_unlock(&s->mu);
    return 0;
  }
  if (last_seq && *last_seq == s->seq) {
    pthread_mutex_unlock(&s->mu);
    return 0;
  }
  int32_t fw = s->iosurface ? s->io_w : s->frame_w;
  int32_t fh = s->iosurface ? s->io_h : s->frame_h;
  if (fw <= 0 || fh <= 0) {
    pthread_mutex_unlock(&s->mu);
    return 0;
  }
  size_t need = (size_t)fw * (size_t)fh * 4u;
  if (out_w) *out_w = fw;
  if (out_h) *out_h = fh;
  if (out_surface_id) *out_surface_id = s->surface_id;
  if (!dst_rgba || dst_cap < need) {
    pthread_mutex_unlock(&s->mu);
    return -1;
  }
#ifdef __APPLE__
  if (s->iosurface && ios_ensure_ready()) {
    void *io = ios_retain(s->iosurface);
    uint64_t seq = s->seq;
    pthread_mutex_unlock(&s->mu);
    if (!io) return 0;
    if (g_ios.IOSurfaceLock(io, 1u, NULL) == 0) {
      const uint8_t *base = (const uint8_t *)g_ios.IOSurfaceGetBaseAddress(io);
      size_t bpr = g_ios.IOSurfaceGetBytesPerRow(io);
      if (base && bpr >= (size_t)fw * 4u) {
        ios_bgra_to_rgba_neon(base, bpr, dst_rgba, fw, fh);
      }
      g_ios.IOSurfaceUnlock(io, 1u, NULL);
    }
    ios_release(io);
    if (last_seq) *last_seq = seq;
    return 1;
  }
#endif
  if (!s->rgba) {
    pthread_mutex_unlock(&s->mu);
    return 0;
  }
  memcpy(dst_rgba, s->rgba, need);
  if (last_seq) *last_seq = s->seq;
  pthread_mutex_unlock(&s->mu);
  return 1;
}

/* ==========================================================================
 * 2. 真实 OH_NativeWindow / OH_NativeBuffer / OH_NativeImage 实现
 *    严格对齐 OpenHarmony NDK buffer_handle.h / external_window.h / native_buffer.h
 * ========================================================================== */
#define OHOS_NW_MAGIC 0x4f484e57u  /* "OHNW" */
#define OHOS_NWB_MAGIC 0x4f484e42u /* "OHNB" */
#define OHOS_NI_MAGIC 0x4f484e49u  /* "OHNI" */

/* OpenHarmony NDK OH_NativeBuffer_Format 枚举精确值 */
enum {
  OHOS_FMT_RGB_565 = 3,
  OHOS_FMT_RGBX_8888 = 11,
  OHOS_FMT_RGBA_8888 = 12,
  OHOS_FMT_RGB_888 = 13,
  OHOS_FMT_BGRX_8888 = 19,
  OHOS_FMT_BGRA_8888 = 20,
  OHOS_FMT_NV12 = 24, /* NATIVEBUFFER_PIXEL_FMT_YCBCR_420_SP */
  OHOS_FMT_NV21 = 25, /* NATIVEBUFFER_PIXEL_FMT_YCRCB_420_SP */
  OHOS_FMT_I420 = 28, /* NATIVEBUFFER_PIXEL_FMT_YCBCR_420_P */
  OHOS_FMT_YV12 = 29, /* NATIVEBUFFER_PIXEL_FMT_YCRCB_420_P */
};

/* OpenHarmony NDK NativeWindowOperation 枚举精确值 */
enum {
  NW_OP_SET_BUFFER_GEOMETRY = 0,
  NW_OP_GET_BUFFER_GEOMETRY = 1,
  NW_OP_GET_FORMAT = 2,
  NW_OP_SET_FORMAT = 3,
  NW_OP_GET_USAGE = 4,
  NW_OP_SET_USAGE = 5,
  NW_OP_SET_STRIDE = 6,
  NW_OP_GET_STRIDE = 7,
  NW_OP_SET_SWAP_INTERVAL = 8,
  NW_OP_GET_SWAP_INTERVAL = 9,
  NW_OP_SET_TIMEOUT = 10,
  NW_OP_GET_TIMEOUT = 11,
  NW_OP_SET_COLOR_GAMUT = 12,
  NW_OP_GET_COLOR_GAMUT = 13,
  NW_OP_SET_TRANSFORM = 14,
  NW_OP_GET_TRANSFORM = 15,
  NW_OP_SET_UI_TIMESTAMP = 16,
  NW_OP_GET_BUFFERQUEUE_SIZE = 17,
  NW_OP_SET_SOURCE_TYPE = 18,
  NW_OP_GET_SOURCE_TYPE = 19,
  NW_OP_SET_APP_FRAMEWORK_TYPE = 20,
  NW_OP_GET_APP_FRAMEWORK_TYPE = 21,
  NW_OP_SET_HDR_WHITE_POINT = 22,
  NW_OP_SET_SDR_WHITE_POINT = 23,
  NW_OP_SET_DESIRED_PRESENT_TS = 24,
};

/* 严格对齐 OpenHarmony NDK native_window/buffer_handle.h */
typedef struct {
  int32_t fd;
  int32_t width;
  int32_t stride;
  int32_t height;
  int32_t size;
  int32_t format;
  uint64_t usage;
  void *virAddr;
  int32_t key;
  uint64_t phyAddr;
  uint32_t reserveFds;
  uint32_t reserveInts;
} OhosBufferHandle;

typedef struct {
  int32_t width;
  int32_t height;
  int32_t format;
  int32_t usage;
  int32_t stride;
} OhosNativeBufferConfig;

typedef struct {
  uint64_t offset;
  uint32_t rowStride;
  uint32_t columnStride;
} OhosNativeBufferPlane;

typedef struct {
  uint32_t planeCount;
  OhosNativeBufferPlane planes[4];
} OhosNativeBufferPlanes;

typedef struct {
  int32_t x, y;
  uint32_t w, h;
} OhosRegionRect;

typedef struct {
  OhosRegionRect *rects;
  int32_t rectNumber;
} OhosRegion;

typedef struct OhosNativeWindowBuffer {
  uint32_t magic;
  _Atomic int refcount;
  uint32_t seq_num;
  int in_use;
  int is_mmap;
  void *iosurface;
  int io_from_gl;
  int io_locked;
  OhosBufferHandle handle;
  size_t alloc_cap;
} OhosNativeWindowBuffer;

#define NW_SLOT_COUNT 4

typedef struct OhosNativeWindow {
  uint32_t magic;
  _Atomic int refcount;
  pthread_mutex_t mu;
  uint64_t surface_id;
  int32_t width;
  int32_t height;
  int32_t format;
  int32_t stride;
  uint64_t usage;
  int32_t swap_interval;
  int32_t timeout;
  int32_t color_gamut;
  int32_t color_space;
  int32_t transform;
  int32_t scaling_mode;
  int32_t source_type;
  int64_t ui_timestamp;
  OhosNativeWindowBuffer *slots[NW_SLOT_COUNT];
  uint8_t *conv_rgba;
  size_t conv_cap;
} OhosNativeWindow;

typedef struct OhosNativeImage {
  uint32_t magic;
  uint64_t surface_id;
  uint32_t tex_id;
  uint32_t tex_target;
  OhosNativeWindow *window;
  OhosNativeWindowBuffer *acquired_nwb;
  uint8_t *upload_buf;
  size_t upload_cap;
  int32_t tex_w;
  int32_t tex_h;
  int last_io_from_gl;
  void *bound_dpy;
  void *bound_pbuf;
  void *bound_iosurf;
  int32_t bound_w;
  int32_t bound_h;
  int64_t last_ts;
  uint64_t last_acq_seq;
  void (*on_frame_cb)(void *context);
  void *on_frame_ctx;
} OhosNativeImage;

#define MAX_NATIVE_IMAGES 128
static pthread_mutex_t g_ni_reg_mu = PTHREAD_MUTEX_INITIALIZER;
static OhosNativeImage *g_ni_reg[MAX_NATIVE_IMAGES];

static void ni_register(OhosNativeImage *ni) {
  pthread_mutex_lock(&g_ni_reg_mu);
  for (int i = 0; i < MAX_NATIVE_IMAGES; i++) {
    if (!g_ni_reg[i]) { g_ni_reg[i] = ni; break; }
  }
  pthread_mutex_unlock(&g_ni_reg_mu);
}

static void ni_unregister(OhosNativeImage *ni) {
  pthread_mutex_lock(&g_ni_reg_mu);
  for (int i = 0; i < MAX_NATIVE_IMAGES; i++) {
    if (g_ni_reg[i] == ni) { g_ni_reg[i] = NULL; break; }
  }
  pthread_mutex_unlock(&g_ni_reg_mu);
}

static int ni_is_registered_surface(uint64_t surface_id) {
  int found = 0;
  pthread_mutex_lock(&g_ni_reg_mu);
  for (int i = 0; i < MAX_NATIVE_IMAGES; i++) {
    OhosNativeImage *ni = g_ni_reg[i];
    if (ni && ni->magic == OHOS_NI_MAGIC && ni->surface_id == surface_id) {
      found = 1;
      break;
    }
  }
  pthread_mutex_unlock(&g_ni_reg_mu);
  return found;
}

static void ni_notify_surface_frame(uint64_t surface_id, int64_t ts_ns) {
  void (*cb)(void *) = NULL;
  void *ctx = NULL;
  pthread_mutex_lock(&g_ni_reg_mu);
  for (int i = 0; i < MAX_NATIVE_IMAGES; i++) {
    OhosNativeImage *ni = g_ni_reg[i];
    if (ni && ni->magic == OHOS_NI_MAGIC && ni->surface_id == surface_id) {
      ni->last_ts = ts_ns;
      cb = ni->on_frame_cb;
      ctx = ni->on_frame_ctx;
      break;
    }
  }
  pthread_mutex_unlock(&g_ni_reg_mu);
  if (cb) cb(ctx);
}

static _Atomic uint32_t g_nb_seq = 1;
static _Atomic uint64_t g_auto_surface_id = 0x10000ULL;

static inline uint8_t clamp_u8(int v) {
  if (v < 0) return 0;
  if (v > 255) return 255;
  return (uint8_t)v;
}

static void compute_buffer_layout(int32_t w, int32_t h, int32_t fmt, int32_t *out_stride, int32_t *out_size) {
  if (w <= 0) w = 720;
  if (h <= 0) h = 1280;
  int32_t stride = 0, size = 0;
  switch (fmt) {
    case OHOS_FMT_RGB_565:
      stride = ((w * 2) + 63) & ~63;
      size = stride * h;
      break;
    case OHOS_FMT_RGB_888:
      stride = ((w * 3) + 63) & ~63;
      size = stride * h;
      break;
    case OHOS_FMT_NV12:
    case OHOS_FMT_NV21:
    case OHOS_FMT_I420:
    case OHOS_FMT_YV12:
      stride = (w + 63) & ~63;
      size = stride * h + stride * ((h + 1) / 2);
      break;
    default: /* RGBA_8888 / RGBX_8888 / BGRA_8888 / BGRX_8888 */
      stride = ((w * 4) + 63) & ~63;
      size = stride * h;
      break;
  }
  *out_stride = stride;
  *out_size = size;
}

static void release_nwb_storage(OhosNativeWindowBuffer *b) {
  if (!b) return;
  if (b->handle.virAddr) {
    if (b->is_mmap && b->alloc_cap > 0) {
      munmap(b->handle.virAddr, b->alloc_cap);
    } else if (!b->is_mmap) {
      free(b->handle.virAddr);
    }
    b->handle.virAddr = NULL;
  }
  if (b->handle.fd >= 0) {
    close(b->handle.fd);
    b->handle.fd = -1;
  }
  b->alloc_cap = 0;
  b->is_mmap = 0;
}

static int ensure_nwb_storage(OhosNativeWindowBuffer *b, int32_t w, int32_t h, int32_t fmt, uint64_t usage) {
  int32_t stride = 0, size = 0;
  compute_buffer_layout(w, h, fmt, &stride, &size);
  size_t need_cap = ((size_t)size + 16383u) & ~(size_t)16383u;
  if (need_cap < 16384u) need_cap = 16384u;

  if (b->alloc_cap < need_cap || !b->handle.virAddr || b->handle.fd < 0) {
    release_nwb_storage(b);
    /* 匿名共享文件 + MAP_SHARED：使 libttplayer/oh_render 等直接对 BufferHandle->fd
     * 调用 mmap(PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0) 写入的像素与 handle.virAddr 零拷贝共享 */
    char tmpl[] = "/tmp/hapsim_nwb_XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd >= 0) {
      unlink(tmpl);
      fcntl(fd, F_SETFD, FD_CLOEXEC);
      if (ftruncate(fd, (off_t)need_cap) == 0) {
        void *mem = mmap(NULL, need_cap, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (mem != MAP_FAILED) {
          b->handle.fd = fd;
          b->handle.virAddr = mem;
          b->alloc_cap = need_cap;
          b->is_mmap = 1;
        } else {
          close(fd);
        }
      } else {
        close(fd);
      }
    }
    if (!b->handle.virAddr) {
      void *mem = calloc(1, need_cap);
      if (!mem) return -1;
      b->handle.fd = -1;
      b->handle.virAddr = mem;
      b->alloc_cap = need_cap;
      b->is_mmap = 0;
    }
  }
  b->handle.width = w;
  b->handle.height = h;
  b->handle.stride = stride;
  b->handle.size = size;
  b->handle.format = fmt;
  b->handle.usage = usage;
  return 0;
}

static OhosNativeWindowBuffer *alloc_nwb(int32_t w, int32_t h, int32_t fmt, uint64_t usage) {
  OhosNativeWindowBuffer *b = (OhosNativeWindowBuffer *)calloc(1, sizeof *b);
  if (!b) return NULL;
  b->magic = OHOS_NWB_MAGIC;
  b->handle.fd = -1;
  atomic_init(&b->refcount, 1);
  b->seq_num = atomic_fetch_add(&g_nb_seq, 1u);
  if (ensure_nwb_storage(b, w, h, fmt, usage) != 0) {
    free(b);
    return NULL;
  }
  return b;
}

static void free_nwb(OhosNativeWindowBuffer *b) {
  if (!b) return;
#ifdef __APPLE__
  if (b->io_locked && b->iosurface && ios_ensure_ready()) {
    g_ios.IOSurfaceUnlock(b->iosurface, 1u, NULL);
    b->io_locked = 0;
  }
#endif
  if (b->iosurface) {
    ios_release(b->iosurface);
    b->iosurface = NULL;
  }
  release_nwb_storage(b);
  free(b);
}

#if defined(__ARM_NEON) || defined(__aarch64__)
/* ARM64 NEON 16 像素并行 BT.601 limited-range YUV420 -> RGBA8888：
 * c = (max(0, Y-16) * 149) >> 1  (等价于 298/4，范围 0..17805 零溢出)
 * R = vqrshrun_n_s16(vqaddq_s16(c, V*102), 6)
 * G = vqrshrun_n_s16(vqsubq_s16(c, U*25 + V*52), 6)
 * B = vqrshrun_n_s16(vqaddq_s16(c, U*129), 6)
 * vst4q_u8 硬件 4 路交织写出 64B 紧凑 RGBA8888。 */
static inline void yuv420_neon_block16(const uint8_t *yr, uint8x8_t u8, uint8x8_t v8, uint8_t *dr) {
  uint8x16_t y16 = vqsubq_u8(vld1q_u8(yr), vdupq_n_u8(16));
  uint8x8x2_t uz = vzip_u8(u8, u8);
  uint8x8x2_t vz = vzip_u8(v8, v8);
  uint8x8_t k149 = vdup_n_u8(149);
  int16x8_t k128 = vdupq_n_s16(128);

  int16x8_t c_lo = vreinterpretq_s16_u16(vshrq_n_u16(vmull_u8(vget_low_u8(y16), k149), 1));
  int16x8_t c_hi = vreinterpretq_s16_u16(vshrq_n_u16(vmull_u8(vget_high_u8(y16), k149), 1));
  int16x8_t u_lo = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(uz.val[0])), k128);
  int16x8_t u_hi = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(uz.val[1])), k128);
  int16x8_t v_lo = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vz.val[0])), k128);
  int16x8_t v_hi = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vz.val[1])), k128);

  uint8x8_t r_lo = vqrshrun_n_s16(vqaddq_s16(c_lo, vmulq_n_s16(v_lo, 102)), 6);
  uint8x8_t r_hi = vqrshrun_n_s16(vqaddq_s16(c_hi, vmulq_n_s16(v_hi, 102)), 6);
  uint8x8_t g_lo = vqrshrun_n_s16(vqsubq_s16(c_lo, vaddq_s16(vmulq_n_s16(u_lo, 25), vmulq_n_s16(v_lo, 52))), 6);
  uint8x8_t g_hi = vqrshrun_n_s16(vqsubq_s16(c_hi, vaddq_s16(vmulq_n_s16(u_hi, 25), vmulq_n_s16(v_hi, 52))), 6);
  uint8x8_t b_lo = vqrshrun_n_s16(vqaddq_s16(c_lo, vmulq_n_s16(u_lo, 129)), 6);
  uint8x8_t b_hi = vqrshrun_n_s16(vqaddq_s16(c_hi, vmulq_n_s16(u_hi, 129)), 6);

  uint8x16x4_t rgba;
  rgba.val[0] = vcombine_u8(r_lo, r_hi);
  rgba.val[1] = vcombine_u8(g_lo, g_hi);
  rgba.val[2] = vcombine_u8(b_lo, b_hi);
  rgba.val[3] = vdupq_n_u8(255);
  vst4q_u8(dr, rgba);
}
#endif

static int convert_to_rgba8888(const OhosBufferHandle *h, uint8_t *dst) {
  if (!h || !h->virAddr || !dst || h->width <= 0 || h->height <= 0) return -1;
  const uint8_t *src = (const uint8_t *)h->virAddr;
  int32_t w = h->width, hh = h->height, st = h->stride;

  switch (h->format) {
    case OHOS_FMT_RGBA_8888:
    case OHOS_FMT_RGBX_8888:
      for (int32_t y = 0; y < hh; y++) {
        const uint8_t *sr = src + (size_t)y * (size_t)st;
        uint8_t *dr = dst + (size_t)y * (size_t)w * 4u;
        memcpy(dr, sr, (size_t)w * 4u);
        if (h->format == OHOS_FMT_RGBX_8888) {
          for (int32_t x = 0; x < w; x++) dr[x * 4 + 3] = 255;
        }
      }
      return 0;

    case OHOS_FMT_BGRA_8888:
    case OHOS_FMT_BGRX_8888:
      for (int32_t y = 0; y < hh; y++) {
        const uint8_t *sr = src + (size_t)y * (size_t)st;
        uint8_t *dr = dst + (size_t)y * (size_t)w * 4u;
        for (int32_t x = 0; x < w; x++) {
          dr[x * 4 + 0] = sr[x * 4 + 2];
          dr[x * 4 + 1] = sr[x * 4 + 1];
          dr[x * 4 + 2] = sr[x * 4 + 0];
          dr[x * 4 + 3] = (h->format == OHOS_FMT_BGRX_8888) ? 255 : sr[x * 4 + 3];
        }
      }
      return 0;

    case OHOS_FMT_RGB_888:
      for (int32_t y = 0; y < hh; y++) {
        const uint8_t *sr = src + (size_t)y * (size_t)st;
        uint8_t *dr = dst + (size_t)y * (size_t)w * 4u;
        for (int32_t x = 0; x < w; x++) {
          dr[x * 4 + 0] = sr[x * 3 + 0];
          dr[x * 4 + 1] = sr[x * 3 + 1];
          dr[x * 4 + 2] = sr[x * 3 + 2];
          dr[x * 4 + 3] = 255;
        }
      }
      return 0;

    case OHOS_FMT_RGB_565:
      for (int32_t y = 0; y < hh; y++) {
        const uint16_t *sr = (const uint16_t *)(src + (size_t)y * (size_t)st);
        uint8_t *dr = dst + (size_t)y * (size_t)w * 4u;
        for (int32_t x = 0; x < w; x++) {
          uint16_t p = sr[x];
          dr[x * 4 + 0] = (uint8_t)(((p >> 11) & 0x1f) * 255 / 31);
          dr[x * 4 + 1] = (uint8_t)(((p >> 5) & 0x3f) * 255 / 63);
          dr[x * 4 + 2] = (uint8_t)((p & 0x1f) * 255 / 31);
          dr[x * 4 + 3] = 255;
        }
      }
      return 0;

    case OHOS_FMT_NV12:
    case OHOS_FMT_NV21: {
      const uint8_t *y_plane = src;
      const uint8_t *uv_plane = src + (size_t)st * (size_t)hh;
      int is_nv21 = (h->format == OHOS_FMT_NV21);
      for (int32_t y = 0; y < hh; y++) {
        const uint8_t *yr = y_plane + (size_t)y * (size_t)st;
        const uint8_t *uvr = uv_plane + (size_t)(y >> 1) * (size_t)st;
        uint8_t *dr = dst + (size_t)y * (size_t)w * 4u;
        int32_t x = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
        for (; x + 16 <= w; x += 16) {
          uint8x8x2_t uv = vld2_u8(uvr + x);
          uint8x8_t u8 = is_nv21 ? uv.val[1] : uv.val[0];
          uint8x8_t v8 = is_nv21 ? uv.val[0] : uv.val[1];
          yuv420_neon_block16(yr + x, u8, v8, dr + (size_t)x * 4u);
        }
#endif
        for (; x < w; x++) {
          int Y = (int)yr[x] - 16;
          int u_off = (x & ~1);
          int U = (int)uvr[is_nv21 ? (u_off + 1) : u_off] - 128;
          int V = (int)uvr[is_nv21 ? u_off : (u_off + 1)] - 128;
          int C = Y < 0 ? 0 : Y * 298;
          dr[x * 4 + 0] = clamp_u8((C + 409 * V + 128) >> 8);
          dr[x * 4 + 1] = clamp_u8((C - 100 * U - 208 * V + 128) >> 8);
          dr[x * 4 + 2] = clamp_u8((C + 516 * U + 128) >> 8);
          dr[x * 4 + 3] = 255;
        }
      }
      return 0;
    }

    case OHOS_FMT_I420:
    case OHOS_FMT_YV12: {
      const uint8_t *y_plane = src;
      int32_t uv_st = (st + 1) >> 1;
      int32_t uv_h = (hh + 1) >> 1;
      const uint8_t *p1 = src + (size_t)st * (size_t)hh;
      const uint8_t *p2 = p1 + (size_t)uv_st * (size_t)uv_h;
      const uint8_t *u_plane = (h->format == OHOS_FMT_I420) ? p1 : p2;
      const uint8_t *v_plane = (h->format == OHOS_FMT_I420) ? p2 : p1;
      for (int32_t y = 0; y < hh; y++) {
        const uint8_t *yr = y_plane + (size_t)y * (size_t)st;
        const uint8_t *ur = u_plane + (size_t)(y >> 1) * (size_t)uv_st;
        const uint8_t *vr = v_plane + (size_t)(y >> 1) * (size_t)uv_st;
        uint8_t *dr = dst + (size_t)y * (size_t)w * 4u;
        int32_t x = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
        for (; x + 16 <= w; x += 16) {
          uint8x8_t u8 = vld1_u8(ur + (x >> 1));
          uint8x8_t v8 = vld1_u8(vr + (x >> 1));
          yuv420_neon_block16(yr + x, u8, v8, dr + (size_t)x * 4u);
        }
#endif
        for (; x < w; x++) {
          int Y = (int)yr[x] - 16;
          int U = (int)ur[x >> 1] - 128;
          int V = (int)vr[x >> 1] - 128;
          int C = Y < 0 ? 0 : Y * 298;
          dr[x * 4 + 0] = clamp_u8((C + 409 * V + 128) >> 8);
          dr[x * 4 + 1] = clamp_u8((C - 100 * U - 208 * V + 128) >> 8);
          dr[x * 4 + 2] = clamp_u8((C + 516 * U + 128) >> 8);
          dr[x * 4 + 3] = 255;
        }
      }
      return 0;
    }

    default:
      for (int32_t y = 0; y < hh; y++) {
        const uint8_t *sr = src + (size_t)y * (size_t)st;
        uint8_t *dr = dst + (size_t)y * (size_t)w * 4u;
        memcpy(dr, sr, (size_t)w * 4u);
      }
      return 0;
  }
}

static OhosNativeWindow *create_native_window_internal(uint64_t surface_id) {
  OhosNativeWindow *w = (OhosNativeWindow *)calloc(1, sizeof *w);
  if (!w) return NULL;
  w->magic = OHOS_NW_MAGIC;
  atomic_init(&w->refcount, 1);
  pthread_mutex_init(&w->mu, NULL);
  w->surface_id = surface_id;
  w->width = 720;
  w->height = 1280;
  video_lookup_reg_size(surface_id, &w->width, &w->height);
  w->format = OHOS_FMT_RGBA_8888;
  int32_t sz = 0;
  compute_buffer_layout(w->width, w->height, w->format, &w->stride, &sz);
  w->usage = 0x3ULL; /* CPU_READ | CPU_WRITE */
  w->swap_interval = 1;
  w->timeout = 3000;
  return w;
}

static void destroy_native_window_internal(OhosNativeWindow *w) {
  if (!w) return;
  for (int i = 0; i < NW_SLOT_COUNT; i++) {
    if (w->slots[i]) free_nwb(w->slots[i]);
  }
  free(w->conv_rgba);
  pthread_mutex_destroy(&w->mu);
  w->magic = 0;
  free(w);
}

static int32_t s_nw_create_from_surface_id(uint64_t surface_id, OhosNativeWindow **out_win) {
  if (!out_win) return 40001000; /* NATIVE_ERROR_INVALID_ARGUMENTS */
  OhosNativeWindow *w = create_native_window_internal(surface_id);
  if (!w) return 40001000;
  *out_win = w;
  return 0;
}

static void s_nw_destroy(OhosNativeWindow *w) {
  if (!w || w->magic != OHOS_NW_MAGIC) return;
  if (atomic_fetch_sub(&w->refcount, 1) <= 1) destroy_native_window_internal(w);
}

static int32_t s_nw_obj_ref(void *obj) {
  if (!obj) return 40001000;
  uint32_t m = *(const uint32_t *)obj;
  if (m == OHOS_NW_MAGIC) {
    atomic_fetch_add(&((OhosNativeWindow *)obj)->refcount, 1);
    return 0;
  }
  if (m == OHOS_NWB_MAGIC) {
    atomic_fetch_add(&((OhosNativeWindowBuffer *)obj)->refcount, 1);
    return 0;
  }
  return 0;
}

static int32_t s_nw_obj_unref(void *obj) {
  if (!obj) return 40001000;
  uint32_t m = *(const uint32_t *)obj;
  if (m == OHOS_NW_MAGIC) {
    OhosNativeWindow *w = (OhosNativeWindow *)obj;
    if (atomic_fetch_sub(&w->refcount, 1) <= 1) destroy_native_window_internal(w);
    return 0;
  }
  if (m == OHOS_NWB_MAGIC) {
    OhosNativeWindowBuffer *b = (OhosNativeWindowBuffer *)obj;
    if (atomic_fetch_sub(&b->refcount, 1) <= 1) free_nwb(b);
    return 0;
  }
  return 0;
}

/* 关键：OH_NativeWindow_NativeWindowHandleOpt 在 OHOS ARM64 (AAPCS64) 为变参函数，
 * 变参位于寄存器 x2..x5；在 macOS Apple ARM64 上绝不能用 va_arg（读栈），而必须以固定参数接收！ */
static int32_t s_nw_handle_opt(OhosNativeWindow *w, int code,
                               uintptr_t a2, uintptr_t a3, uintptr_t a4, uintptr_t a5) {
  (void)a4;
  (void)a5;
  if (!w || w->magic != OHOS_NW_MAGIC) return 40001000;
  pthread_mutex_lock(&w->mu);
  switch (code) {
    case NW_OP_SET_BUFFER_GEOMETRY: {
      int32_t nw = (int32_t)a2, nh = (int32_t)a3;
      if (nw > 0 && nw <= MAX_VIDEO_DIM) w->width = nw;
      if (nh > 0 && nh <= MAX_VIDEO_DIM) w->height = nh;
      int32_t sz = 0;
      compute_buffer_layout(w->width, w->height, w->format, &w->stride, &sz);
      uint64_t sid = w->surface_id;
      int32_t rw = w->width, rh = w->height;
      pthread_mutex_unlock(&w->mu);
      if (sid != 0 && rw > 0 && rh > 0) ohos_video_register_surface(sid, rw, rh);
      return 0;
    }
    case NW_OP_GET_BUFFER_GEOMETRY:
      /* OpenHarmony 官方文档明确：[out] int32_t *height, [out] int32_t *width */
      if (a2) *(int32_t *)a2 = w->height;
      if (a3) *(int32_t *)a3 = w->width;
      break;
    case NW_OP_GET_FORMAT:
      if (a2) *(int32_t *)a2 = w->format;
      break;
    case NW_OP_SET_FORMAT: {
      w->format = (int32_t)a2;
      int32_t sz = 0;
      compute_buffer_layout(w->width, w->height, w->format, &w->stride, &sz);
      break;
    }
    case NW_OP_GET_USAGE:
      if (a2) *(uint64_t *)a2 = w->usage;
      break;
    case NW_OP_SET_USAGE:
      w->usage = (uint64_t)a2;
      break;
    case NW_OP_SET_STRIDE:
      if ((int32_t)a2 > 0) w->stride = (int32_t)a2;
      break;
    case NW_OP_GET_STRIDE:
      if (a2) *(int32_t *)a2 = w->stride;
      break;
    case NW_OP_SET_SWAP_INTERVAL:
      w->swap_interval = (int32_t)a2;
      break;
    case NW_OP_GET_SWAP_INTERVAL:
      if (a2) *(int32_t *)a2 = w->swap_interval;
      break;
    case NW_OP_SET_TIMEOUT:
      w->timeout = (int32_t)a2;
      break;
    case NW_OP_GET_TIMEOUT:
      if (a2) *(int32_t *)a2 = w->timeout;
      break;
    case NW_OP_SET_COLOR_GAMUT:
      w->color_gamut = (int32_t)a2;
      break;
    case NW_OP_GET_COLOR_GAMUT:
      if (a2) *(int32_t *)a2 = w->color_gamut;
      break;
    case NW_OP_SET_TRANSFORM:
      w->transform = (int32_t)a2;
      break;
    case NW_OP_GET_TRANSFORM:
      if (a2) *(int32_t *)a2 = w->transform;
      break;
    case NW_OP_SET_UI_TIMESTAMP:
    case NW_OP_SET_DESIRED_PRESENT_TS:
      w->ui_timestamp = (int64_t)a2;
      break;
    case NW_OP_GET_BUFFERQUEUE_SIZE:
      if (a2) *(int32_t *)a2 = NW_SLOT_COUNT;
      break;
    case NW_OP_SET_SOURCE_TYPE:
      w->source_type = (int32_t)a2;
      break;
    case NW_OP_GET_SOURCE_TYPE:
      if (a2) *(int32_t *)a2 = w->source_type;
      break;
    case NW_OP_GET_APP_FRAMEWORK_TYPE:
      if (a2) *(const char **)a2 = "ArkUI";
      break;
    default:
      break;
  }
  pthread_mutex_unlock(&w->mu);
  return 0;
}

static int32_t s_nw_request_buffer(OhosNativeWindow *w, OhosNativeWindowBuffer **out_buf, int *fence_fd) {
  if (!w || w->magic != OHOS_NW_MAGIC || !out_buf) return 40001000;
  pthread_mutex_lock(&w->mu);
  int pick = -1;
  for (int i = 0; i < NW_SLOT_COUNT; i++) {
    if (!w->slots[i]) {
      w->slots[i] = alloc_nwb(w->width, w->height, w->format, w->usage);
      if (w->slots[i]) { pick = i; break; }
    } else if (!w->slots[i]->in_use) {
      pick = i;
      break;
    }
  }
  if (pick < 0) pick = 0; /* 极端情况复用槽 0 防死锁 */
  OhosNativeWindowBuffer *b = w->slots[pick];
  if (!b || ensure_nwb_storage(b, w->width, w->height, w->format, w->usage) != 0) {
    pthread_mutex_unlock(&w->mu);
    return 40001000;
  }
  b->in_use = 1;
  *out_buf = b;
  if (fence_fd) *fence_fd = -1;
  pthread_mutex_unlock(&w->mu);
  return 0;
}

static OhosBufferHandle *s_nw_get_buffer_handle(OhosNativeWindowBuffer *b) {
  if (!b || b->magic != OHOS_NWB_MAGIC) return NULL;
  return &b->handle;
}

static int32_t s_nw_flush_buffer(OhosNativeWindow *w, OhosNativeWindowBuffer *b, int fence_fd, OhosRegion region) {
  (void)region;
  if (fence_fd >= 0) close(fence_fd);
  if (!w || w->magic != OHOS_NW_MAGIC || !b || b->magic != OHOS_NWB_MAGIC) return 40001000;

  pthread_mutex_lock(&w->mu);
  int32_t fw = b->handle.width, fh = b->handle.height;
  size_t need = (fw > 0 && fh > 0 && fw <= MAX_VIDEO_DIM && fh <= MAX_VIDEO_DIM)
                    ? (size_t)fw * (size_t)fh * 4u
                    : 0;
  if (need > 0) {
    if (w->conv_cap < need) {
      uint8_t *grown = (uint8_t *)realloc(w->conv_rgba, need);
      if (grown) {
        w->conv_rgba = grown;
        w->conv_cap = need;
      }
    }
    if (w->conv_rgba && w->conv_cap >= need && convert_to_rgba8888(&b->handle, w->conv_rgba) == 0) {
      int64_t ts = w->ui_timestamp ? w->ui_timestamp : monotonic_ns();
      uint64_t sid = w->surface_id;
      ohos_video_submit_frame(sid, w->conv_rgba, fw, fh, ts);
    }
  }
  b->in_use = 0;
  pthread_mutex_unlock(&w->mu);
  return 0;
}

static int32_t s_nw_abort_buffer(OhosNativeWindow *w, OhosNativeWindowBuffer *b) {
  if (!w || w->magic != OHOS_NW_MAGIC || !b || b->magic != OHOS_NWB_MAGIC) return 0;
  pthread_mutex_lock(&w->mu);
  b->in_use = 0;
  pthread_mutex_unlock(&w->mu);
  return 0;
}

static int32_t s_nw_set_scaling(OhosNativeWindow *w, uint32_t seq, int mode) {
  (void)seq;
  if (w && w->magic == OHOS_NW_MAGIC) w->scaling_mode = mode;
  return 0;
}
static int32_t s_nw_set_scaling_v2(OhosNativeWindow *w, int mode) {
  if (w && w->magic == OHOS_NW_MAGIC) w->scaling_mode = mode;
  return 0;
}
static int32_t s_nw_get_surface_id(OhosNativeWindow *w, uint64_t *sid) {
  if (!w || w->magic != OHOS_NW_MAGIC || !sid) return 40001000;
  *sid = w->surface_id;
  return 0;
}
static int32_t s_nw_set_color_space(OhosNativeWindow *w, int32_t cs) {
  if (w && w->magic == OHOS_NW_MAGIC) w->color_space = cs;
  return 0;
}
static int32_t s_nw_get_color_space(OhosNativeWindow *w, int32_t *cs) {
  if (cs) *cs = (w && w->magic == OHOS_NW_MAGIC) ? w->color_space : 0;
  return 0;
}
static int32_t s_nw_get_last_flushed(OhosNativeWindow *w, OhosNativeWindowBuffer **out_b, int *fence, float *mat) {
  if (fence) *fence = -1;
  if (mat) {
    memset(mat, 0, 16 * sizeof(float));
    mat[0] = mat[5] = mat[10] = mat[15] = 1.0f;
  }
  if (!w || w->magic != OHOS_NW_MAGIC || !out_b) return 40001000;
  pthread_mutex_lock(&w->mu);
  *out_b = w->slots[0];
  pthread_mutex_unlock(&w->mu);
  return (*out_b) ? 0 : 40001000;
}

/* OH_NativeBuffer_* 复用 OhosNativeWindowBuffer */
static OhosNativeWindowBuffer *s_nb_alloc(const OhosNativeBufferConfig *cfg) {
  if (!cfg) return NULL;
  return alloc_nwb(cfg->width, cfg->height, cfg->format, (uint64_t)(uint32_t)cfg->usage);
}
static OhosNativeWindowBuffer *s_nw_create_buf_from_nb(OhosNativeWindowBuffer *nb) {
  if (!nb || ((uintptr_t)nb <= 0x10000ULL) || nb->magic != OHOS_NWB_MAGIC) return NULL;
  atomic_fetch_add(&nb->refcount, 1);
  return nb;
}
static int32_t s_nw_destroy_buf(OhosNativeWindowBuffer *b) {
  if (!b || ((uintptr_t)b <= 0x10000ULL) || b->magic != OHOS_NWB_MAGIC) return 40001000;
  return s_nw_obj_unref(b);
}
static int32_t s_nb_set_color_space(OhosNativeWindowBuffer *b, int32_t cs) {
  (void)cs;
  if (!b || ((uintptr_t)b <= 0x10000ULL) || b->magic != OHOS_NWB_MAGIC) return 40001000;
  return 0;
}
static int32_t s_nb_from_nwb(OhosNativeWindowBuffer *nwb, OhosNativeWindowBuffer **out_nb) {
  if (!nwb || nwb->magic != OHOS_NWB_MAGIC || !out_nb) return 40001000;
  atomic_fetch_add(&nwb->refcount, 1);
  *out_nb = nwb;
  return 0;
}
static void s_nb_get_config(OhosNativeWindowBuffer *b, OhosNativeBufferConfig *cfg) {
  if (!b || b->magic != OHOS_NWB_MAGIC || !cfg) return;
  cfg->width = b->handle.width;
  cfg->height = b->handle.height;
  cfg->format = b->handle.format;
  cfg->usage = (int32_t)b->handle.usage;
  cfg->stride = b->handle.stride;
}
static int32_t s_nb_map(OhosNativeWindowBuffer *b, void **vir) {
  if (!b || b->magic != OHOS_NWB_MAGIC || !vir) return 40001000;
#ifdef __APPLE__
  if (b->iosurface && ios_ensure_ready()) {
    if (!b->io_locked) {
      if (g_ios.IOSurfaceLock(b->iosurface, 1u, NULL) == 0) b->io_locked = 1;
    }
    *vir = g_ios.IOSurfaceGetBaseAddress(b->iosurface);
    return (*vir) ? 0 : 40001000;
  }
#endif
  *vir = b->handle.virAddr;
  return 0;
}
static int32_t s_nb_map_planes(OhosNativeWindowBuffer *b, void **vir, OhosNativeBufferPlanes *planes) {
  if (!b || b->magic != OHOS_NWB_MAGIC || !vir) return 40001000;
#ifdef __APPLE__
  if (b->iosurface && ios_ensure_ready()) {
    if (!b->io_locked) {
      if (g_ios.IOSurfaceLock(b->iosurface, 1u, NULL) == 0) b->io_locked = 1;
    }
    *vir = g_ios.IOSurfaceGetBaseAddress(b->iosurface);
  } else
#endif
  {
    *vir = b->handle.virAddr;
  }
  if (planes) {
    memset(planes, 0, sizeof *planes);
    int32_t f = b->handle.format, st = b->handle.stride, hh = b->handle.height;
    if (f == OHOS_FMT_NV12 || f == OHOS_FMT_NV21) {
      planes->planeCount = 2;
      planes->planes[0] = (OhosNativeBufferPlane){0, (uint32_t)st, 1};
      planes->planes[1] = (OhosNativeBufferPlane){(uint64_t)st * (uint64_t)hh, (uint32_t)st, 2};
    } else if (f == OHOS_FMT_I420 || f == OHOS_FMT_YV12) {
      uint32_t uv_st = (uint32_t)((st + 1) >> 1);
      uint64_t y_sz = (uint64_t)st * (uint64_t)hh;
      uint64_t uv_sz = (uint64_t)uv_st * (uint64_t)((hh + 1) >> 1);
      planes->planeCount = 3;
      planes->planes[0] = (OhosNativeBufferPlane){0, (uint32_t)st, 1};
      planes->planes[1] = (OhosNativeBufferPlane){y_sz, uv_st, 1};
      planes->planes[2] = (OhosNativeBufferPlane){y_sz + uv_sz, uv_st, 1};
    } else {
      planes->planeCount = 1;
      planes->planes[0] = (OhosNativeBufferPlane){0, (uint32_t)st, 4};
    }
  }
  return 0;
}
static int32_t s_nb_unmap(OhosNativeWindowBuffer *b) {
#ifdef __APPLE__
  if (b && b->magic == OHOS_NWB_MAGIC && b->io_locked && b->iosurface && ios_ensure_ready()) {
    g_ios.IOSurfaceUnlock(b->iosurface, 1u, NULL);
    b->io_locked = 0;
  }
#else
  (void)b;
#endif
  return 0;
}
static uint32_t s_nb_get_seq_num(OhosNativeWindowBuffer *b) {
  return (b && b->magic == OHOS_NWB_MAGIC) ? b->seq_num : 0;
}

/* OH_NativeImage_* */
static OhosNativeImage *s_ni_create(uint32_t tex_id, uint32_t tex_target) {
  OhosNativeImage *ni = (OhosNativeImage *)calloc(1, sizeof *ni);
  if (!ni) return NULL;
  ni->magic = OHOS_NI_MAGIC;
  ni->surface_id = atomic_fetch_add(&g_auto_surface_id, 1ULL);
  ni->tex_id = tex_id;
  ni->tex_target = tex_target;
  ni->window = create_native_window_internal(ni->surface_id);
  ni_register(ni);
  return ni;
}
static int32_t s_ni_attach_context(OhosNativeImage *ni, uint32_t tex_id) {
  if (!ni || ni->magic != OHOS_NI_MAGIC) return 40001000;
  if (ni->tex_id != tex_id) {
    ni->tex_id = tex_id;
    ni->tex_w = 0;
    ni->tex_h = 0;
  }
  return 0;
}
static int32_t s_ni_detach_context(OhosNativeImage *ni) {
  if (!ni || ni->magic != OHOS_NI_MAGIC) return 40001000;
  ni->tex_id = 0;
  return 0;
}
static OhosNativeWindow *s_ni_acquire_window(OhosNativeImage *ni) {
  if (!ni || ni->magic != OHOS_NI_MAGIC) return NULL;
  if (!ni->window) ni->window = create_native_window_internal(ni->surface_id);
  if (ni->window) atomic_fetch_add(&ni->window->refcount, 1);
  return ni->window;
}
static int32_t s_ni_get_surface_id(OhosNativeImage *ni, uint64_t *sid) {
  if (!ni || ni->magic != OHOS_NI_MAGIC || !sid) return 40001000;
  *sid = ni->surface_id;
  return 0;
}
static int32_t s_ni_get_transform(OhosNativeImage *ni, float matrix[16]) {
  if (!matrix) return 40001000;
  memset(matrix, 0, 16 * sizeof(float));
  matrix[0] = 1.0f;
  matrix[10] = 1.0f;
  matrix[15] = 1.0f;
  if (ni && ni->magic == OHOS_NI_MAGIC && ni->last_io_from_gl) {
    /* GL 离屏渲染到 IOSurface 零拷贝直通（未做 CPU 翻转）：返回标准 OpenGL Y-flip 纹理矩阵对齐 top-down */
    matrix[5] = -1.0f;
    matrix[13] = 1.0f;
  } else {
    matrix[5] = 1.0f;
  }
  return 0;
}
static int64_t s_ni_get_ts(OhosNativeImage *ni) {
  return (ni && ni->magic == OHOS_NI_MAGIC) ? ni->last_ts : 0;
}
static void ohos_ni_upload_gl_texture(OhosNativeImage *ni);

static int32_t s_ni_update(OhosNativeImage *ni) {
  if (ni && ni->magic == OHOS_NI_MAGIC) {
    ni->last_ts = monotonic_ns();
    ohos_ni_upload_gl_texture(ni);
  }
  return 0;
}
typedef struct {
  void *context;
  void (*onFrameAvailable)(void *context);
} OhosOnFrameAvailableListener;
static int32_t s_ni_set_listener(OhosNativeImage *ni, OhosOnFrameAvailableListener l) {
  if (ni && ni->magic == OHOS_NI_MAGIC) {
    pthread_mutex_lock(&g_ni_reg_mu);
    ni->on_frame_ctx = l.context;
    ni->on_frame_cb = l.onFrameAvailable;
    pthread_mutex_unlock(&g_ni_reg_mu);
  }
  return 0;
}
static int32_t s_ni_unset_listener(OhosNativeImage *ni) {
  if (ni && ni->magic == OHOS_NI_MAGIC) {
    pthread_mutex_lock(&g_ni_reg_mu);
    ni->on_frame_ctx = NULL;
    ni->on_frame_cb = NULL;
    pthread_mutex_unlock(&g_ni_reg_mu);
  }
  return 0;
}
static void ohos_ni_release_bound_pbuf(OhosNativeImage *ni);

static int32_t s_ni_acquire_nwb(OhosNativeImage *ni, OhosNativeWindowBuffer **out_nwb, int *fence_fd) {
  if (fence_fd) *fence_fd = -1;
  if (!ni || ni->magic != OHOS_NI_MAGIC || !out_nwb) return 40001000;
  *out_nwb = NULL;

  VideoSurfaceSlot *s = find_or_alloc_slot(ni->surface_id, 0);
  if (!s) return 41207000; /* SURFACE_ERROR_NO_BUFFER */

  pthread_mutex_lock(&s->mu);
  if (!s->in_use || s->surface_id != ni->surface_id || s->seq == 0) {
    pthread_mutex_unlock(&s->mu);
    return 41207000;
  }
#ifdef __APPLE__
  if (s->iosurface && s->io_w > 0 && s->io_h > 0 && ios_ensure_ready()) {
    void *io = ios_retain(s->iosurface);
    int32_t fw = s->io_w;
    int32_t fh = s->io_h;
    int from_gl = s->io_from_gl;
    uint64_t seq = s->seq;
    pthread_mutex_unlock(&s->mu);
    if (!io) return 40001000;

    OhosNativeWindowBuffer *b = (OhosNativeWindowBuffer *)calloc(1, sizeof *b);
    if (!b) {
      ios_release(io);
      return 40001000;
    }
    b->magic = OHOS_NWB_MAGIC;
    b->handle.fd = -1;
    atomic_init(&b->refcount, 1);
    b->seq_num = atomic_fetch_add(&g_nb_seq, 1u);
    b->iosurface = io;
    b->io_from_gl = from_gl;
    b->handle.width = fw;
    b->handle.height = fh;
    b->handle.stride = (int32_t)g_ios.IOSurfaceGetBytesPerRow(io);
    b->handle.size = b->handle.stride * fh;
    b->handle.format = OHOS_FMT_BGRA_8888;
    b->handle.usage = 0x3ULL;

    ni->last_io_from_gl = from_gl;
    if (ni->last_acq_seq == 0) {
      fprintf(stderr, "[hapsim-ni] FIRST AcquireNativeWindowBuffer (IOSurface zero-copy): sid=%llu %dx%d stride=%d from_gl=%d\n",
              (unsigned long long)ni->surface_id, fw, fh, b->handle.stride, from_gl);
    }
    ni->last_acq_seq = seq;
    *out_nwb = b;
    return 0;
  }
#endif
  if (!s->rgba || s->frame_w <= 0 || s->frame_h <= 0) {
    pthread_mutex_unlock(&s->mu);
    return 41207000;
  }
  int32_t fw = s->frame_w;
  int32_t fh = s->frame_h;
  uint64_t seq = s->seq;
  if (!ni->acquired_nwb) {
    ni->acquired_nwb = alloc_nwb(fw, fh, OHOS_FMT_RGBA_8888, 0);
  } else if (ensure_nwb_storage(ni->acquired_nwb, fw, fh, OHOS_FMT_RGBA_8888, 0) != 0) {
    pthread_mutex_unlock(&s->mu);
    return 40001000;
  }
  OhosNativeWindowBuffer *b = ni->acquired_nwb;
  if (!b || !b->handle.virAddr) {
    pthread_mutex_unlock(&s->mu);
    return 40001000;
  }
  size_t row_bytes = (size_t)fw * 4u;
  int32_t dst_stride = b->handle.stride;
  uint8_t *dst = (uint8_t *)b->handle.virAddr;
  if (dst_stride == (int32_t)row_bytes) {
    memcpy(dst, s->rgba, row_bytes * (size_t)fh);
  } else if (dst_stride >= (int32_t)row_bytes) {
    for (int32_t y = 0; y < fh; y++) {
      memcpy(dst + (size_t)y * (size_t)dst_stride, s->rgba + (size_t)y * row_bytes, row_bytes);
    }
  }
  pthread_mutex_unlock(&s->mu);

  ni->last_io_from_gl = 0;
  if (ni->last_acq_seq == 0) {
    fprintf(stderr, "[hapsim-ni] FIRST AcquireNativeWindowBuffer: sid=%llu %dx%d stride=%d\n",
            (unsigned long long)ni->surface_id, fw, fh, dst_stride);
  }
  ni->last_acq_seq = seq;
  atomic_fetch_add(&b->refcount, 1);
  *out_nwb = b;
  return 0;
}

static int32_t s_ni_release_nwb(OhosNativeImage *ni, OhosNativeWindowBuffer *nwb, int fence_fd) {
  (void)ni;
  if (fence_fd >= 0) close(fence_fd);
  if (nwb) s_nw_obj_unref(nwb);
  return 0;
}

static void s_ni_destroy(OhosNativeImage **pni) {
  if (!pni || !*pni) return;
  OhosNativeImage *ni = *pni;
  if (ni->magic == OHOS_NI_MAGIC) {
    uint64_t sid = ni->surface_id;
    pthread_mutex_lock(&g_ni_reg_mu);
    ni->on_frame_cb = NULL;
    ni->on_frame_ctx = NULL;
    pthread_mutex_unlock(&g_ni_reg_mu);
    ni_unregister(ni);
    ohos_ni_release_bound_pbuf(ni);
    if (ni->acquired_nwb) { s_nw_obj_unref(ni->acquired_nwb); ni->acquired_nwb = NULL; }
    free(ni->upload_buf);
    ni->upload_buf = NULL;
    if (ni->window) s_nw_destroy(ni->window);
    ni->magic = 0;
    free(ni);
    ohos_video_unregister_surface(sid);
  }
  *pni = NULL;
}

/* 供 ohos_vdec_vt.c 调用的跨文件内部接口 */
void ohos_media_submit_rgba_to_window(void *native_window, const uint8_t *rgba,
                                      int32_t width, int32_t height, int64_t ts_ns) {
  if (!native_window || !rgba || width <= 0 || height <= 0) return;
  if ((uintptr_t)native_window <= 0x10000ULL) return;
  OhosNativeWindow *w = (OhosNativeWindow *)native_window;
  if (w->magic != OHOS_NW_MAGIC) return;
  if (ts_ns <= 0) ts_ns = monotonic_ns();
  uint64_t sid = w->surface_id;
  ohos_video_submit_frame(sid, rgba, width, height, ts_ns);
  ni_notify_surface_frame(sid, ts_ns);
}

void ohos_media_submit_iosurface_to_window(void *native_window, void *iosurf,
                                           int32_t width, int32_t height, int64_t ts_ns) {
  if (!native_window || !iosurf || width <= 0 || height <= 0) return;
  if ((uintptr_t)native_window <= 0x10000ULL) return;
  OhosNativeWindow *w = (OhosNativeWindow *)native_window;
  if (w->magic != OHOS_NW_MAGIC) return;
  if (ts_ns <= 0) ts_ns = monotonic_ns();
  uint64_t sid = w->surface_id;
#ifdef __APPLE__
  if (ni_is_registered_surface(sid)) {
    /* OH_NativeImage 消费端：100% 零拷贝 IOSurface GPU 直通 */
    ohos_video_submit_iosurface(sid, iosurf, width, height, 0 /* from_gl=0: top-down VideoToolbox */, ts_ns);
    ni_notify_surface_frame(sid, ts_ns);
  } else if (ios_ensure_ready()) {
    /* 非 NativeImage（直出宿主屏幕 XComponent）：NEON 转 RGBA 并推送给宿主显示回调 */
    size_t need = (size_t)width * (size_t)height * 4u;
    pthread_mutex_lock(&w->mu);
    if (w->conv_cap < need) {
      uint8_t *grown = (uint8_t *)realloc(w->conv_rgba, need);
      if (grown) { w->conv_rgba = grown; w->conv_cap = need; }
    }
    uint8_t *dst = (w->conv_cap >= need) ? w->conv_rgba : NULL;
    if (dst && g_ios.IOSurfaceLock(iosurf, 1u, NULL) == 0) {
      const uint8_t *base = (const uint8_t *)g_ios.IOSurfaceGetBaseAddress(iosurf);
      size_t bpr = g_ios.IOSurfaceGetBytesPerRow(iosurf);
      if (base && bpr >= (size_t)width * 4u) {
        ios_bgra_to_rgba_neon(base, bpr, dst, width, height);
        ohos_video_submit_frame(sid, dst, width, height, ts_ns);
      }
      g_ios.IOSurfaceUnlock(iosurf, 1u, NULL);
    }
    pthread_mutex_unlock(&w->mu);
  }
#else
  (void)sid;
#endif
}

void *ohos_media_alloc_native_buffer(int32_t width, int32_t height, int32_t format, uint64_t usage) {
  return alloc_nwb(width, height, format, usage);
}

void ohos_media_release_native_buffer(void *nb) {
  if (nb) s_nw_obj_unref(nb);
}

void *ohos_media_native_buffer_data(void *nb, size_t *out_cap) {
  OhosNativeWindowBuffer *b = (OhosNativeWindowBuffer *)nb;
  if (!b || b->magic != OHOS_NWB_MAGIC) return NULL;
  if (out_cap) *out_cap = b->alloc_cap;
  return b->handle.virAddr;
}
static void *s_consumer_surface_create(void) {
  return create_native_window_internal(atomic_fetch_add(&g_auto_surface_id, 1ULL));
}
static int32_t s_consumer_surface_set_default_size(void *surf, int32_t w, int32_t h) {
  OhosNativeWindow *nw = (OhosNativeWindow *)surf;
  if (nw && nw->magic == OHOS_NW_MAGIC) {
    if (w > 0) nw->width = w;
    if (h > 0) nw->height = h;
  }
  return 0;
}
static int32_t s_consumer_surface_set_default_usage(void *surf, uint64_t usage) {
  OhosNativeWindow *nw = (OhosNativeWindow *)surf;
  if (nw && nw->magic == OHOS_NW_MAGIC) nw->usage = usage;
  return 0;
}

/* ==========================================================================
 * 2.5 OH_NativeXComponent 完整生命周期与宿主对接（快手 libAemonPlayerNapi / 抖音 libttplayer）
 *     严格对齐 OpenHarmony NDK ace/xcomponent/native_interface_xcomponent.h
 * ========================================================================== */
#define OHOS_XC_MAGIC 0x4f485843u /* "OHXC" */

typedef struct {
  void (*OnSurfaceCreated)(void *component, void *window);
  void (*OnSurfaceChanged)(void *component, void *window);
  void (*OnSurfaceDestroyed)(void *component, void *window);
  void (*DispatchTouchEvent)(void *component, void *window);
} OhosNativeXComponentCallback;

/* 严格对齐 OpenHarmony native_interface_xcomponent.h 二进制布局（由 libxweb_glue.so 0x2cbed0 实锤锁定） */
typedef struct {
  int32_t id;
  float screenX;
  float screenY;
  float x;
  float y;
  int32_t type;
  double size;
  float force;
  int64_t timeStamp;
  bool isPressed;
} OhosXcTouchPoint;
_Static_assert(sizeof(OhosXcTouchPoint) == 56, "OH_NativeXComponent_TouchPoint ABI mismatch");

typedef struct {
  int32_t id;
  float screenX;
  float screenY;
  float x;
  float y;
  int32_t type; /* 0=DOWN, 1=UP, 2=MOVE, 3=CANCEL */
  double size;
  float force;
  int64_t deviceId;
  int64_t timeStamp;
  OhosXcTouchPoint touchPoints[10];
  uint32_t numPoints;
} OhosXcTouchEvent;
_Static_assert(sizeof(OhosXcTouchEvent) == 624 &&
                   offsetof(OhosXcTouchEvent, x) == 0x0c &&
                   offsetof(OhosXcTouchEvent, type) == 0x14 &&
                   offsetof(OhosXcTouchEvent, numPoints) == 0x268,
               "OH_NativeXComponent_TouchEvent ABI mismatch");

typedef struct {
  int32_t action; /* 0=DOWN, 1=UP */
  int32_t code;
  int32_t source_type;
  int64_t device_id;
  int64_t timestamp;
} OhosXcKeyEvent;

typedef struct OhosNativeXComponent {
  uint32_t magic;
  pthread_mutex_t mu;
  char id[129];
  uint64_t surface_id;
  OhosNativeWindow *window;
  OhosNativeXComponentCallback cb;
  int cb_registered;
  int surface_created_sent;
  double offset_x;
  double offset_y;
  OhosXcTouchEvent last_touch;
  OhosXcKeyEvent last_key;
  void (*key_cb)(void *component, void *window);
  void (*surface_show_cb)(void *component, void *window);
  void (*surface_hide_cb)(void *component, void *window);
  void (*focus_cb)(void *component, void *window);
  void (*blur_cb)(void *component, void *window);
} OhosNativeXComponent;

void *ohos_xcomponent_create(const char *id, uint64_t surface_id, int32_t width, int32_t height) {
  OhosNativeXComponent *xc = (OhosNativeXComponent *)calloc(1, sizeof *xc);
  if (!xc) return NULL;
  xc->magic = OHOS_XC_MAGIC;
  pthread_mutex_init(&xc->mu, NULL);
  if (id && id[0]) {
    size_t n = strlen(id);
    if (n >= sizeof xc->id) n = sizeof xc->id - 1;
    memcpy(xc->id, id, n);
    xc->id[n] = '\0';
  }
  xc->surface_id = surface_id ? surface_id : atomic_fetch_add(&g_auto_surface_id, 1ULL);
  if (width > 0 && height > 0) {
    ohos_video_register_surface(xc->surface_id, width, height);
  }
  xc->window = create_native_window_internal(xc->surface_id);
  if (xc->window && width > 0 && height > 0) {
    s_nw_handle_opt(xc->window, NW_OP_SET_BUFFER_GEOMETRY, (uintptr_t)width, (uintptr_t)height, 0, 0);
  }
  return xc;
}

void ohos_xcomponent_resize(void *xc_ptr, int32_t width, int32_t height) {
  OhosNativeXComponent *xc = (OhosNativeXComponent *)xc_ptr;
  if (!xc || xc->magic != OHOS_XC_MAGIC) return;
  if (width <= 0 || height <= 0 || width > MAX_VIDEO_DIM || height > MAX_VIDEO_DIM) return;
  void (*on_changed)(void *, void *) = NULL;
  OhosNativeWindow *win = NULL;
  pthread_mutex_lock(&xc->mu);
  win = xc->window;
  ohos_video_register_surface(xc->surface_id, width, height);
  if (win) {
    s_nw_handle_opt(win, NW_OP_SET_BUFFER_GEOMETRY, (uintptr_t)width, (uintptr_t)height, 0, 0);
  }
  if (xc->cb_registered && xc->cb.OnSurfaceChanged && win) {
    on_changed = xc->cb.OnSurfaceChanged;
  }
  pthread_mutex_unlock(&xc->mu);
  if (on_changed) on_changed(xc, win);
}

static void egl_rebind_window_surface_id(OhosNativeWindow *win, uint64_t new_surface_id);

void ohos_xcomponent_notify_surface_show(void *xc_ptr) {
  OhosNativeXComponent *xc = (OhosNativeXComponent *)xc_ptr;
  if (!xc || xc->magic != OHOS_XC_MAGIC) return;
  void (*cb)(void *, void *) = NULL;
  OhosNativeWindow *win = NULL;
  pthread_mutex_lock(&xc->mu);
  cb = xc->surface_show_cb;
  win = xc->window;
  pthread_mutex_unlock(&xc->mu);
  if (cb && win) cb(xc, win);
}

void ohos_xcomponent_notify_surface_hide(void *xc_ptr) {
  OhosNativeXComponent *xc = (OhosNativeXComponent *)xc_ptr;
  if (!xc || xc->magic != OHOS_XC_MAGIC) return;
  void (*cb)(void *, void *) = NULL;
  OhosNativeWindow *win = NULL;
  pthread_mutex_lock(&xc->mu);
  cb = xc->surface_hide_cb;
  win = xc->window;
  pthread_mutex_unlock(&xc->mu);
  if (cb && win) cb(xc, win);
}

/* BuilderNode<XComponent> 跨页 reparent / surfaceId 重绑定：
 * 保持 OH_NativeXComponent 与 OHNativeWindow 指针不变（避免 Flutter/Skyline 触发 OnSurfaceDestroyed），
 * 原地切换目标 surface_id 与窗口尺寸，同步更新所有已绑定的 EGLWinSurf 并按需触发 OnSurfaceChanged。 */
void ohos_xcomponent_rebind_surface(void *xc_ptr, uint64_t surface_id, int32_t width, int32_t height) {
  OhosNativeXComponent *xc = (OhosNativeXComponent *)xc_ptr;
  if (!xc || xc->magic != OHOS_XC_MAGIC) return;
  void (*on_changed)(void *, void *) = NULL;
  OhosNativeWindow *win = NULL;
  int size_changed = 0;

  pthread_mutex_lock(&xc->mu);
  win = xc->window;
  if (surface_id != 0) {
    xc->surface_id = surface_id;
  }
  uint64_t sid = xc->surface_id;
  if (win) {
    pthread_mutex_lock(&win->mu);
    if (sid != 0) win->surface_id = sid;
    if (width > 0 && width <= MAX_VIDEO_DIM && height > 0 && height <= MAX_VIDEO_DIM) {
      if (win->width != width || win->height != height) {
        win->width = width;
        win->height = height;
        size_changed = 1;
      }
    }
    int32_t reg_w = win->width > 0 ? win->width : width;
    int32_t reg_h = win->height > 0 ? win->height : height;
    pthread_mutex_unlock(&win->mu);
    if (sid != 0 && reg_w > 0 && reg_h > 0) {
      ohos_video_register_surface(sid, reg_w, reg_h);
    }
  } else if (sid != 0 && width > 0 && height > 0) {
    ohos_video_register_surface(sid, width, height);
  }
  if (size_changed && xc->cb_registered && xc->cb.OnSurfaceChanged && win) {
    on_changed = xc->cb.OnSurfaceChanged;
  }
  pthread_mutex_unlock(&xc->mu);

  if (win && sid != 0) {
    egl_rebind_window_surface_id(win, sid);
  }
  if (on_changed) on_changed(xc, win);
}

void ohos_xcomponent_destroy(void *xc_ptr) {
  OhosNativeXComponent *xc = (OhosNativeXComponent *)xc_ptr;
  if (!xc || xc->magic != OHOS_XC_MAGIC) return;
  void (*on_destroyed)(void *, void *) = NULL;
  OhosNativeWindow *win = NULL;
  pthread_mutex_lock(&xc->mu);
  win = xc->window;
  if (xc->cb_registered && xc->surface_created_sent && xc->cb.OnSurfaceDestroyed && win) {
    on_destroyed = xc->cb.OnSurfaceDestroyed;
  }
  xc->cb_registered = 0;
  xc->surface_created_sent = 0;
  pthread_mutex_unlock(&xc->mu);
  if (on_destroyed) on_destroyed(xc, win);
  if (win) s_nw_destroy(win);
  pthread_mutex_destroy(&xc->mu);
  xc->magic = 0;
  free(xc);
}

static int32_t s_xc_get_id(OhosNativeXComponent *xc, char *id_out, uint64_t *size) {
  if (!xc || xc->magic != OHOS_XC_MAGIC || !id_out || !size) return -2;
  pthread_mutex_lock(&xc->mu);
  size_t len = strlen(xc->id);
  uint64_t cap = *size;
  if (cap == 0) {
    *size = (uint64_t)len;
    pthread_mutex_unlock(&xc->mu);
    return -2;
  }
  size_t copy = (len < (size_t)(cap - 1)) ? len : (size_t)(cap - 1);
  memcpy(id_out, xc->id, copy);
  id_out[copy] = '\0';
  *size = (uint64_t)copy;
  pthread_mutex_unlock(&xc->mu);
  return 0;
}

static int32_t s_xc_get_size(OhosNativeXComponent *xc, const void *window, uint64_t *w, uint64_t *h) {
  if (!xc || xc->magic != OHOS_XC_MAGIC || !w || !h) return -2;
  pthread_mutex_lock(&xc->mu);
  const OhosNativeWindow *nw =
      (window && ((uintptr_t)window > 0x10000ULL) && *(const uint32_t *)window == OHOS_NW_MAGIC)
          ? (const OhosNativeWindow *)window
          : xc->window;
  *w = nw ? (uint64_t)(nw->width > 0 ? nw->width : 720) : 720ULL;
  *h = nw ? (uint64_t)(nw->height > 0 ? nw->height : 1280) : 1280ULL;
  pthread_mutex_unlock(&xc->mu);
  return 0;
}

static int32_t s_xc_get_offset(OhosNativeXComponent *xc, const void *window, double *x, double *y) {
  (void)window;
  if (!xc || xc->magic != OHOS_XC_MAGIC) return -2;
  pthread_mutex_lock(&xc->mu);
  if (x) *x = xc->offset_x;
  if (y) *y = xc->offset_y;
  pthread_mutex_unlock(&xc->mu);
  return 0;
}

void ohos_xcomponent_set_offset(void *xc_ptr, double x, double y) {
  OhosNativeXComponent *xc = (OhosNativeXComponent *)xc_ptr;
  if (!xc || xc->magic != OHOS_XC_MAGIC) return;
  pthread_mutex_lock(&xc->mu);
  xc->offset_x = x;
  xc->offset_y = y;
  pthread_mutex_unlock(&xc->mu);
}

void ohos_xcomponent_dispatch_touch(void *xc_ptr, int32_t type, float x, float y,
                                    float screen_x, float screen_y, int32_t id, int64_t timestamp_ns) {
  OhosNativeXComponent *xc = (OhosNativeXComponent *)xc_ptr;
  if (!xc || xc->magic != OHOS_XC_MAGIC) return;
  if (timestamp_ns <= 0) timestamp_ns = monotonic_ns();
  void (*cb_touch)(void *, void *) = NULL;
  OhosNativeWindow *win = NULL;
  pthread_mutex_lock(&xc->mu);
  memset(&xc->last_touch, 0, sizeof xc->last_touch);
  xc->last_touch.id = id;
  xc->last_touch.screenX = screen_x;
  xc->last_touch.screenY = screen_y;
  xc->last_touch.x = x;
  xc->last_touch.y = y;
  xc->last_touch.type = type;
  xc->last_touch.size = 1.0;
  xc->last_touch.force = (type == 1 || type == 3) ? 0.0f : 1.0f;
  xc->last_touch.deviceId = 0;
  xc->last_touch.timeStamp = timestamp_ns;
  xc->last_touch.numPoints = 1u;
  xc->last_touch.touchPoints[0].id = id;
  xc->last_touch.touchPoints[0].screenX = screen_x;
  xc->last_touch.touchPoints[0].screenY = screen_y;
  xc->last_touch.touchPoints[0].x = x;
  xc->last_touch.touchPoints[0].y = y;
  xc->last_touch.touchPoints[0].type = type;
  xc->last_touch.touchPoints[0].size = 1.0;
  xc->last_touch.touchPoints[0].force = xc->last_touch.force;
  xc->last_touch.touchPoints[0].timeStamp = timestamp_ns;
  xc->last_touch.touchPoints[0].isPressed = (type == 0 || type == 2);
  win = xc->window;
  if (xc->cb_registered && xc->cb.DispatchTouchEvent && win) cb_touch = xc->cb.DispatchTouchEvent;
  pthread_mutex_unlock(&xc->mu);
  if (cb_touch) cb_touch(xc, win);
}

void ohos_xcomponent_dispatch_key(void *xc_ptr, int32_t action, int32_t code, int64_t timestamp_ns) {
  OhosNativeXComponent *xc = (OhosNativeXComponent *)xc_ptr;
  if (!xc || xc->magic != OHOS_XC_MAGIC) return;
  if (timestamp_ns <= 0) timestamp_ns = monotonic_ns();
  void (*cb_key)(void *, void *) = NULL;
  OhosNativeWindow *win = NULL;
  pthread_mutex_lock(&xc->mu);
  xc->last_key.action = action;
  xc->last_key.code = code;
  xc->last_key.source_type = 2; /* KEYBOARD */
  xc->last_key.device_id = 0;
  xc->last_key.timestamp = timestamp_ns;
  win = xc->window;
  if (xc->key_cb && win) cb_key = xc->key_cb;
  pthread_mutex_unlock(&xc->mu);
  if (cb_key) cb_key(xc, win);
}

static int32_t s_xc_get_touch_event(OhosNativeXComponent *xc, const void *window, OhosXcTouchEvent *ev) {
  (void)window;
  if (!xc || xc->magic != OHOS_XC_MAGIC || !ev) return -2;
  pthread_mutex_lock(&xc->mu);
  *ev = xc->last_touch;
  pthread_mutex_unlock(&xc->mu);
  return 0;
}

static int32_t s_xc_register_key_cb(OhosNativeXComponent *xc, void (*cb)(void *, void *)) {
  if (!xc || xc->magic != OHOS_XC_MAGIC) return -2;
  pthread_mutex_lock(&xc->mu);
  xc->key_cb = cb;
  pthread_mutex_unlock(&xc->mu);
  return 0;
}

static int32_t s_xc_get_key_event(OhosNativeXComponent *xc, OhosXcKeyEvent **out) {
  if (!xc || xc->magic != OHOS_XC_MAGIC || !out) return -2;
  *out = &xc->last_key;
  return 0;
}
static int32_t s_xc_get_key_action(const OhosXcKeyEvent *ke, int32_t *action) {
  if (!ke || !action) return -2;
  *action = ke->action;
  return 0;
}
static int32_t s_xc_get_key_code(const OhosXcKeyEvent *ke, int32_t *code) {
  if (!ke || !code) return -2;
  *code = ke->code;
  return 0;
}
static int32_t s_xc_get_key_source(const OhosXcKeyEvent *ke, int32_t *src) {
  if (!ke || !src) return -2;
  *src = ke->source_type;
  return 0;
}
static int32_t s_xc_get_key_devid(const OhosXcKeyEvent *ke, int64_t *dev) {
  if (!ke || !dev) return -2;
  *dev = ke->device_id;
  return 0;
}
static int32_t s_xc_get_key_ts(const OhosXcKeyEvent *ke, int64_t *ts) {
  if (!ke || !ts) return -2;
  *ts = ke->timestamp;
  return 0;
}

static int32_t s_xc_register_surface_show_cb(OhosNativeXComponent *xc, void (*cb)(void *, void *)) {
  if (!xc || xc->magic != OHOS_XC_MAGIC) return -2;
  OhosNativeWindow *win = NULL;
  pthread_mutex_lock(&xc->mu);
  xc->surface_show_cb = cb;
  win = xc->window;
  pthread_mutex_unlock(&xc->mu);
  if (cb && win) cb(xc, win); /* 注册时即刻激活 XWeb 合成输出 */
  return 0;
}
static int32_t s_xc_register_surface_hide_cb(OhosNativeXComponent *xc, void (*cb)(void *, void *)) {
  if (!xc || xc->magic != OHOS_XC_MAGIC) return -2;
  pthread_mutex_lock(&xc->mu);
  xc->surface_hide_cb = cb;
  pthread_mutex_unlock(&xc->mu);
  return 0;
}
static int32_t s_xc_register_focus_cb(OhosNativeXComponent *xc, void (*cb)(void *, void *)) {
  if (!xc || xc->magic != OHOS_XC_MAGIC) return -2;
  OhosNativeWindow *win = NULL;
  pthread_mutex_lock(&xc->mu);
  xc->focus_cb = cb;
  win = xc->window;
  pthread_mutex_unlock(&xc->mu);
  if (cb && win) cb(xc, win); /* 注册时即刻激活 XWeb 焦点 */
  return 0;
}
static int32_t s_xc_register_blur_cb(OhosNativeXComponent *xc, void (*cb)(void *, void *)) {
  if (!xc || xc->magic != OHOS_XC_MAGIC) return -2;
  pthread_mutex_lock(&xc->mu);
  xc->blur_cb = cb;
  pthread_mutex_unlock(&xc->mu);
  return 0;
}
static int32_t s_arkui_xc_get_native_window(void *node, void **out_win) {
  OhosNativeXComponent *xc = (OhosNativeXComponent *)node;
  if (xc && ((uintptr_t)xc > 0x10000ULL) && xc->magic == OHOS_XC_MAGIC && out_win) {
    *out_win = xc->window;
    return 0;
  }
  return -2;
}

static int32_t s_xc_register_cb(OhosNativeXComponent *xc, const OhosNativeXComponentCallback *cb) {
  if (!xc || xc->magic != OHOS_XC_MAGIC || !cb) return -2;
  void (*on_created)(void *, void *) = NULL;
  OhosNativeWindow *win = NULL;
  pthread_mutex_lock(&xc->mu);
  xc->cb = *cb;
  xc->cb_registered = 1;
  win = xc->window;
  if (win && xc->cb.OnSurfaceCreated && !xc->surface_created_sent) {
    xc->surface_created_sent = 1;
    on_created = xc->cb.OnSurfaceCreated;
  }
  pthread_mutex_unlock(&xc->mu);
  if (on_created) on_created(xc, win);
  return 0;
}

static int32_t s_xc_noop(void) { return 0; }

/* ==========================================================================
 * 3. 开源 ANGLE Metal (macOS) / Mali & Mesa (Linux ARM64) EGL 1.5 + GLES 3.0 离屏渲染与视频帧回读引擎
 *    动态加载 HAPSIM_RUNTIME_DIR / work/runtime/<os>-arm64 开源库或系统 Mali/Mesa（零外部 IDE 依赖）
 * ========================================================================== */
#define OHOS_EGL_NO_DISPLAY ((void *)0)
#define OHOS_EGL_NO_SURFACE ((void *)0)
#define OHOS_EGL_DEFAULT_DISPLAY ((void *)0)
#define OHOS_EGL_TRUE 1u
#define OHOS_EGL_FALSE 0u
#define OHOS_EGL_NONE 0x3038
#define OHOS_EGL_SURFACE_TYPE 0x3033
#define OHOS_EGL_PBUFFER_BIT 0x0001
#define OHOS_EGL_WINDOW_BIT 0x0004
#define OHOS_EGL_WIDTH 0x3057
#define OHOS_EGL_HEIGHT 0x3056
#define OHOS_EGL_DRAW 0x3059
#define OHOS_EGL_RECORDABLE_ANDROID 0x3142
#define OHOS_GL_RGBA 0x1908u
#define OHOS_GL_UNSIGNED_BYTE 0x1401u
#define OHOS_GL_PACK_ALIGNMENT 0x0D05u

#define OHOS_EGL_PLATFORM_ANGLE_ANGLE 0x3202u
#define OHOS_EGL_PLATFORM_ANGLE_TYPE_ANGLE 0x3203
#define OHOS_EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE 0x3489

typedef void *(*FnEglGetDisplay)(void *);
typedef void *(*FnEglGetPlatformDisplay)(unsigned int, void *, const intptr_t *);
typedef unsigned int (*FnEglInitialize)(void *, int32_t *, int32_t *);
typedef unsigned int (*FnEglChooseConfig)(void *, const int32_t *, void **, int32_t, int32_t *);
typedef void *(*FnEglCreatePbufferSurface)(void *, void *, const int32_t *);
typedef unsigned int (*FnEglDestroySurface)(void *, void *);
typedef void *(*FnEglCreateContext)(void *, void *, void *, const int32_t *);
typedef unsigned int (*FnEglDestroyContext)(void *, void *);
typedef unsigned int (*FnEglMakeCurrent)(void *, void *, void *, void *);
typedef unsigned int (*FnEglSwapBuffers)(void *, void *);
typedef unsigned int (*FnEglQuerySurface)(void *, void *, int32_t, int32_t *);
typedef unsigned int (*FnEglSurfaceAttrib)(void *, void *, int32_t, int32_t);
typedef void *(*FnEglGetCurrentSurface)(int32_t);
typedef void *(*FnEglGetCurrentContext)(void);
typedef void *(*FnEglGetCurrentDisplay)(void);
typedef void *(*FnEglCreatePbufferFromClientBuffer)(void *, unsigned int, void *, void *, const int32_t *);
typedef unsigned int (*FnEglBindTexImage)(void *, void *, int32_t);
typedef unsigned int (*FnEglReleaseTexImage)(void *, void *, int32_t);
typedef void *(*FnEglGetProcAddress)(const char *);
typedef void (*FnGlFinish)(void);
typedef void (*FnGlFlush)(void);
typedef void (*FnGlClear)(unsigned int);
typedef void (*FnGlDrawArrays)(unsigned int, int32_t, int32_t);
typedef void (*FnGlDrawElements)(unsigned int, int32_t, unsigned int, const void *);
typedef void (*FnGlTexImage2D)(unsigned int, int32_t, int32_t, int32_t, int32_t, int32_t, unsigned int, unsigned int, const void *);
typedef void (*FnGlTexSubImage2D)(unsigned int, int32_t, int32_t, int32_t, int32_t, int32_t, unsigned int, unsigned int, const void *);
typedef void (*FnGlGetIntegerv)(unsigned int, int32_t *);
typedef void (*FnGlPixelStorei)(unsigned int, int32_t);
typedef void (*FnGlReadPixels)(int32_t, int32_t, int32_t, int32_t, unsigned int, unsigned int, void *);
typedef void (*FnGlBindTexture)(unsigned int, unsigned int);
typedef void (*FnGlBindFramebuffer)(unsigned int, unsigned int);
typedef void (*FnGlTexParameteri)(unsigned int, unsigned int, int32_t);
typedef void (*FnGlTexParameterf)(unsigned int, unsigned int, float);
typedef void (*FnGlTexParameteriv)(unsigned int, unsigned int, const int32_t *);
typedef void (*FnGlTexParameterfv)(unsigned int, unsigned int, const float *);
typedef void (*FnGlShaderSource)(unsigned int, int32_t, const char *const *, const int32_t *);
typedef void (*FnGlBindBuffer)(unsigned int, unsigned int);
typedef void *(*FnEglCreateImageKHR)(void *, void *, unsigned int, void *, const int32_t *);
typedef void *(*FnEglCreateImage)(void *, void *, unsigned int, void *, const intptr_t *);
typedef unsigned int (*FnEglDestroyImageKHR)(void *, void *);
typedef unsigned int (*FnEglPresentationTimeANDROID)(void *, void *, int64_t);
typedef unsigned int (*FnEglSetDamageRegionKHR)(void *, void *, int32_t *, int32_t);
typedef void (*FnGlEglImageTargetTex2DOES)(unsigned int, void *);
typedef const unsigned char *(*FnGlGetString)(unsigned int);
typedef const unsigned char *(*FnGlGetStringi)(unsigned int, unsigned int);

static pthread_once_t g_angle_once = PTHREAD_ONCE_INIT;
static void *g_egl_lib = NULL;
static void *g_gles_lib = NULL;
static int g_angle_ready = 0;

static FnEglGetDisplay p_eglGetDisplay = NULL;
static FnEglGetPlatformDisplay p_eglGetPlatformDisplay = NULL;
static FnEglInitialize p_eglInitialize = NULL;
static FnEglChooseConfig p_eglChooseConfig = NULL;
static FnEglCreatePbufferSurface p_eglCreatePbufferSurface = NULL;
static FnEglDestroySurface p_eglDestroySurface = NULL;
static FnEglCreateContext p_eglCreateContext = NULL;
static FnEglDestroyContext p_eglDestroyContext = NULL;
static FnEglMakeCurrent p_eglMakeCurrent = NULL;
static FnEglSwapBuffers p_eglSwapBuffers = NULL;
static FnEglQuerySurface p_eglQuerySurface = NULL;
static FnEglSurfaceAttrib p_eglSurfaceAttrib = NULL;
static FnEglGetCurrentSurface p_eglGetCurrentSurface = NULL;
static FnEglGetCurrentContext p_eglGetCurrentContext = NULL;
static FnEglGetCurrentDisplay p_eglGetCurrentDisplay = NULL;
static FnEglCreatePbufferFromClientBuffer p_eglCreatePbufferFromClientBuffer = NULL;
static FnEglBindTexImage p_eglBindTexImage = NULL;
static FnEglReleaseTexImage p_eglReleaseTexImage = NULL;
static FnEglGetProcAddress p_eglGetProcAddress = NULL;
static FnGlFinish p_glFinish = NULL;
static FnGlFlush p_glFlush = NULL;
static FnGlClear p_glClear = NULL;
static FnGlDrawArrays p_glDrawArrays = NULL;
static FnGlDrawElements p_glDrawElements = NULL;
static FnGlTexImage2D p_glTexImage2D = NULL;
static FnGlTexSubImage2D p_glTexSubImage2D = NULL;
static FnGlGetIntegerv p_glGetIntegerv = NULL;
static FnGlPixelStorei p_glPixelStorei = NULL;
static FnGlReadPixels p_glReadPixels = NULL;
static FnGlBindTexture p_glBindTexture = NULL;
static FnGlBindFramebuffer p_glBindFramebuffer = NULL;
static FnGlTexParameteri p_glTexParameteri = NULL;
static FnGlTexParameterf p_glTexParameterf = NULL;
static FnGlTexParameteriv p_glTexParameteriv = NULL;
static FnGlTexParameterfv p_glTexParameterfv = NULL;
static FnGlShaderSource p_glShaderSource = NULL;
static FnGlBindBuffer p_glBindBuffer = NULL;
static FnEglCreateImageKHR p_eglCreateImageKHR = NULL;
static FnEglCreateImage p_eglCreateImage = NULL;
static FnEglDestroyImageKHR p_eglDestroyImageKHR = NULL;
static FnEglPresentationTimeANDROID p_eglPresentationTimeANDROID = NULL;
static FnEglSetDamageRegionKHR p_eglSetDamageRegionKHR = NULL;
static FnGlEglImageTargetTex2DOES p_glEGLImageTargetTexture2DOES = NULL;
static FnGlGetString p_glGetString = NULL;
static FnGlGetStringi p_glGetStringi = NULL;

static void try_open_gl_from_dir(const char *dir) {
  if (!dir || !dir[0] || (g_egl_lib && g_gles_lib)) return;
  char p[1024];
#ifdef __APPLE__
  static const char *const k_egl_names[] = {"libEGL.dylib", NULL};
  static const char *const k_gles_names[] = {"libGLESv2.dylib", NULL};
#else
  static const char *const k_egl_names[] = {"libEGL.so.1", "libEGL.so", NULL};
  static const char *const k_gles_names[] = {"libGLESv2.so.2", "libGLESv2.so", NULL};
#endif
  for (int i = 0; !g_egl_lib && k_egl_names[i]; i++) {
    int n = snprintf(p, sizeof p, "%s/%s", dir, k_egl_names[i]);
    if (n > 0 && (size_t)n < sizeof p && access(p, R_OK) == 0) g_egl_lib = dlopen(p, RTLD_LAZY | RTLD_LOCAL);
  }
  for (int i = 0; !g_gles_lib && k_gles_names[i]; i++) {
    int n = snprintf(p, sizeof p, "%s/%s", dir, k_gles_names[i]);
    if (n > 0 && (size_t)n < sizeof p && access(p, R_OK) == 0) g_gles_lib = dlopen(p, RTLD_LAZY | RTLD_LOCAL);
  }
}

static void try_open_gl_runtime_root(const char *root) {
  if (!root || !root[0] || (g_egl_lib && g_gles_lib)) return;
  try_open_gl_from_dir(root);
  char sub[1024];
  int n1 = snprintf(sub, sizeof sub, "%s/lib", root);
  if (n1 > 0 && (size_t)n1 < sizeof sub) try_open_gl_from_dir(sub);
  int n2 = snprintf(sub, sizeof sub, "%s/angle", root);
  if (n2 > 0 && (size_t)n2 < sizeof sub) try_open_gl_from_dir(sub);
}

static void angle_init_once(void) {
  const char *env_angle = getenv("HAPSIM_ANGLE_DIR");
  const char *env_rt = getenv("HAPSIM_RUNTIME_DIR");
  const char *home = getenv("HOME");
#ifdef __APPLE__
  const char *plat = "darwin-arm64";
#else
  const char *plat = "linux-arm64";
#endif

  /* 1. 显式环境变量优先：HAPSIM_ANGLE_DIR / HAPSIM_RUNTIME_DIR */
  try_open_gl_from_dir(env_angle);
  try_open_gl_runtime_root(env_rt);

  /* 2. 自动根据自身库/可执行文件位置向上探测 <repo>/work/runtime/<os>-arm64 */
  Dl_info dli;
  if ((!g_egl_lib || !g_gles_lib) && dladdr((const void *)angle_init_once, &dli) && dli.dli_fname) {
    char cur[1024];
    snprintf(cur, sizeof cur, "%s", dli.dli_fname);
    for (int depth = 0; depth < 6 && (!g_egl_lib || !g_gles_lib); depth++) {
      char *slash = strrchr(cur, '/');
      if (!slash || slash == cur) break;
      *slash = '\0';
      char cand[1024];
      int n = snprintf(cand, sizeof cand, "%s/work/runtime/%s", cur, plat);
      if (n > 0 && (size_t)n < sizeof cand) try_open_gl_runtime_root(cand);
    }
  }

  /* 3. 工作目录相对路径与用户缓存目录 ~/.hapsim/runtime/<os>-arm64 */
  if (!g_egl_lib || !g_gles_lib) {
    char cand[1024];
    int n = snprintf(cand, sizeof cand, "work/runtime/%s", plat);
    if (n > 0 && (size_t)n < sizeof cand) try_open_gl_runtime_root(cand);
    n = snprintf(cand, sizeof cand, "../../work/runtime/%s", plat);
    if (n > 0 && (size_t)n < sizeof cand) try_open_gl_runtime_root(cand);
    if (home && home[0]) {
      n = snprintf(cand, sizeof cand, "%s/.hapsim/runtime/%s", home, plat);
      if (n > 0 && (size_t)n < sizeof cand) try_open_gl_runtime_root(cand);
    }
  }

#ifndef __APPLE__
  /* 4. Linux ARM64 优先直通宿主机 Mali-G610 / Mesa / 系统原生 EGL & GLESv2 */
  static const char *const k_linux_dirs[] = {
      "/usr/lib/aarch64-linux-gnu/mali",
      "/usr/lib/aarch64-linux-gnu",
      "/usr/lib64",
      "/usr/lib",
      NULL,
  };
  for (int i = 0; (!g_egl_lib || !g_gles_lib) && k_linux_dirs[i]; i++) {
    try_open_gl_from_dir(k_linux_dirs[i]);
  }
  if (!g_egl_lib) g_egl_lib = dlopen("libEGL.so.1", RTLD_LAZY | RTLD_LOCAL);
  if (!g_egl_lib) g_egl_lib = dlopen("libEGL.so", RTLD_LAZY | RTLD_LOCAL);
  if (!g_gles_lib) g_gles_lib = dlopen("libGLESv2.so.2", RTLD_LAZY | RTLD_LOCAL);
  if (!g_gles_lib) g_gles_lib = dlopen("libGLESv2.so", RTLD_LAZY | RTLD_LOCAL);
#endif
  if (!g_egl_lib || !g_gles_lib) return;

  p_eglGetDisplay = (FnEglGetDisplay)dlsym(g_egl_lib, "eglGetDisplay");
  p_eglGetPlatformDisplay = (FnEglGetPlatformDisplay)dlsym(g_egl_lib, "eglGetPlatformDisplay");
  p_eglInitialize = (FnEglInitialize)dlsym(g_egl_lib, "eglInitialize");
  p_eglChooseConfig = (FnEglChooseConfig)dlsym(g_egl_lib, "eglChooseConfig");
  p_eglCreatePbufferSurface = (FnEglCreatePbufferSurface)dlsym(g_egl_lib, "eglCreatePbufferSurface");
  p_eglDestroySurface = (FnEglDestroySurface)dlsym(g_egl_lib, "eglDestroySurface");
  p_eglCreateContext = (FnEglCreateContext)dlsym(g_egl_lib, "eglCreateContext");
  p_eglDestroyContext = (FnEglDestroyContext)dlsym(g_egl_lib, "eglDestroyContext");
  p_eglMakeCurrent = (FnEglMakeCurrent)dlsym(g_egl_lib, "eglMakeCurrent");
  p_eglSwapBuffers = (FnEglSwapBuffers)dlsym(g_egl_lib, "eglSwapBuffers");
  p_eglQuerySurface = (FnEglQuerySurface)dlsym(g_egl_lib, "eglQuerySurface");
  p_eglSurfaceAttrib = (FnEglSurfaceAttrib)dlsym(g_egl_lib, "eglSurfaceAttrib");
  p_eglGetCurrentSurface = (FnEglGetCurrentSurface)dlsym(g_egl_lib, "eglGetCurrentSurface");
  p_eglGetCurrentContext = (FnEglGetCurrentContext)dlsym(g_egl_lib, "eglGetCurrentContext");
  p_eglGetCurrentDisplay = (FnEglGetCurrentDisplay)dlsym(g_egl_lib, "eglGetCurrentDisplay");
  p_eglCreatePbufferFromClientBuffer = (FnEglCreatePbufferFromClientBuffer)dlsym(g_egl_lib, "eglCreatePbufferFromClientBuffer");
  p_eglBindTexImage = (FnEglBindTexImage)dlsym(g_egl_lib, "eglBindTexImage");
  p_eglReleaseTexImage = (FnEglReleaseTexImage)dlsym(g_egl_lib, "eglReleaseTexImage");
  p_eglGetProcAddress = (FnEglGetProcAddress)dlsym(g_egl_lib, "eglGetProcAddress");
  p_glFinish = (FnGlFinish)dlsym(g_gles_lib, "glFinish");
  p_glFlush = (FnGlFlush)dlsym(g_gles_lib, "glFlush");
  p_glClear = (FnGlClear)dlsym(g_gles_lib, "glClear");
  p_glDrawArrays = (FnGlDrawArrays)dlsym(g_gles_lib, "glDrawArrays");
  p_glDrawElements = (FnGlDrawElements)dlsym(g_gles_lib, "glDrawElements");
  p_glTexImage2D = (FnGlTexImage2D)dlsym(g_gles_lib, "glTexImage2D");
  p_glTexSubImage2D = (FnGlTexSubImage2D)dlsym(g_gles_lib, "glTexSubImage2D");
  p_glGetIntegerv = (FnGlGetIntegerv)dlsym(g_gles_lib, "glGetIntegerv");
  p_glPixelStorei = (FnGlPixelStorei)dlsym(g_gles_lib, "glPixelStorei");
  p_glReadPixels = (FnGlReadPixels)dlsym(g_gles_lib, "glReadPixels");
  p_glBindTexture = (FnGlBindTexture)dlsym(g_gles_lib, "glBindTexture");
  p_glBindFramebuffer = (FnGlBindFramebuffer)dlsym(g_gles_lib, "glBindFramebuffer");
  p_glTexParameteri = (FnGlTexParameteri)dlsym(g_gles_lib, "glTexParameteri");
  p_glTexParameterf = (FnGlTexParameterf)dlsym(g_gles_lib, "glTexParameterf");
  p_glTexParameteriv = (FnGlTexParameteriv)dlsym(g_gles_lib, "glTexParameteriv");
  p_glTexParameterfv = (FnGlTexParameterfv)dlsym(g_gles_lib, "glTexParameterfv");
  p_glShaderSource = (FnGlShaderSource)dlsym(g_gles_lib, "glShaderSource");
  p_glBindBuffer = (FnGlBindBuffer)dlsym(g_gles_lib, "glBindBuffer");
  p_eglCreateImageKHR = (FnEglCreateImageKHR)(p_eglGetProcAddress ? p_eglGetProcAddress("eglCreateImageKHR") : NULL);
  p_eglCreateImage = (FnEglCreateImage)dlsym(g_egl_lib, "eglCreateImage");
  if (!p_eglCreateImage && p_eglGetProcAddress) {
    p_eglCreateImage = (FnEglCreateImage)p_eglGetProcAddress("eglCreateImage");
  }
  p_eglDestroyImageKHR = (FnEglDestroyImageKHR)(p_eglGetProcAddress ? p_eglGetProcAddress("eglDestroyImageKHR") : NULL);
  p_eglPresentationTimeANDROID =
      (FnEglPresentationTimeANDROID)(p_eglGetProcAddress ? p_eglGetProcAddress("eglPresentationTimeANDROID") : NULL);
  p_eglSetDamageRegionKHR =
      (FnEglSetDamageRegionKHR)(p_eglGetProcAddress ? p_eglGetProcAddress("eglSetDamageRegionKHR") : NULL);
  p_glEGLImageTargetTexture2DOES = (FnGlEglImageTargetTex2DOES)(p_eglGetProcAddress ? p_eglGetProcAddress("glEGLImageTargetTexture2DOES") : NULL);
  p_glGetString = (FnGlGetString)dlsym(g_gles_lib, "glGetString");
  p_glGetStringi = (FnGlGetStringi)dlsym(g_gles_lib, "glGetStringi");

  if (p_eglGetDisplay && p_eglChooseConfig && p_eglCreatePbufferSurface && p_glReadPixels) {
    g_angle_ready = 1;
  }
}

static int ensure_angle(void) {
  pthread_once(&g_angle_once, angle_init_once);
  return g_angle_ready;
}

#define MAX_EGL_WIN_SURFS 128
#define OHOS_EGL_WINSURF_MAGIC 0x45474C53u /* 'EGLS' */
typedef struct {
  int in_use;
  uint32_t magic;
  void *dpy;
  void *config;
  void *surf;       /* 底层可按 SET_BUFFER_GEOMETRY 动态重建的真实 ANGLE EGLSurface */
  void *iosurface;
  int is_ni_prod;
  OhosNativeWindow *win;
  uint64_t surface_id;
  int32_t width;
  int32_t height;
  uint8_t *raw_buf;
  uint8_t *flip_buf;
  size_t buf_cap;
} EglWinSurf;

static pthread_mutex_t g_egl_surf_mu = PTHREAD_MUTEX_INITIALIZER;
static EglWinSurf g_egl_surfs[MAX_EGL_WIN_SURFS];
static void *g_angle_default_dpy = NULL;

/* O(1) 指针区间判定，绝不解引用 ANGLE 返回的小整数 EGLSurface 句柄 */
static inline EglWinSurf *egl_as_winsurf(void *s) {
  uintptr_t p = (uintptr_t)s;
  uintptr_t lo = (uintptr_t)&g_egl_surfs[0];
  uintptr_t hi = (uintptr_t)&g_egl_surfs[MAX_EGL_WIN_SURFS];
  if (p >= lo && p < hi && ((p - lo) % sizeof(EglWinSurf)) == 0) {
    return (EglWinSurf *)s;
  }
  return NULL;
}

static void *egl_unwrap_surf_locked(void *s) {
  EglWinSurf *es = egl_as_winsurf(s);
  if (es && es->in_use && es->magic == OHOS_EGL_WINSURF_MAGIC) return es->surf;
  return s;
}

static void *egl_wrap_surf_from_angle(void *angle_surf) {
  if (!angle_surf || angle_surf == OHOS_EGL_NO_SURFACE) return angle_surf;
  pthread_mutex_lock(&g_egl_surf_mu);
  for (int i = 0; i < MAX_EGL_WIN_SURFS; i++) {
    if (g_egl_surfs[i].in_use && g_egl_surfs[i].magic == OHOS_EGL_WINSURF_MAGIC &&
        g_egl_surfs[i].surf == angle_surf) {
      void *h = (void *)&g_egl_surfs[i];
      pthread_mutex_unlock(&g_egl_surf_mu);
      return h;
    }
  }
  pthread_mutex_unlock(&g_egl_surf_mu);
  return angle_surf;
}

#ifdef __APPLE__
static void *g_angle_iosurf_cfg = NULL;
#define OHOS_EGL_IOSURFACE_ANGLE                0x3454u
#define OHOS_EGL_IOSURFACE_PLANE_ANGLE          0x345A
#define OHOS_EGL_TEXTURE_TYPE_ANGLE             0x345C
#define OHOS_EGL_TEXTURE_INTERNAL_FORMAT_ANGLE  0x345D
#define OHOS_EGL_TEXTURE_FORMAT                 0x3080
#define OHOS_EGL_TEXTURE_TARGET                 0x3081
#define OHOS_EGL_TEXTURE_RGBA                   0x305E
#define OHOS_EGL_TEXTURE_2D                     0x305F
#define OHOS_EGL_BACK_BUFFER                    0x3084
#define OHOS_GL_BGRA_EXT                        0x80E1

static void *angle_get_iosurf_config(void *dpy) {
  if (!dpy || !p_eglChooseConfig) return NULL;
  if (g_angle_iosurf_cfg && g_angle_default_dpy == dpy) return g_angle_iosurf_cfg;
  static const int32_t attr[] = {
      OHOS_EGL_SURFACE_TYPE, OHOS_EGL_PBUFFER_BIT,
      0x3040 /* RENDERABLE_TYPE */, 0x0040 /* OPENGL_ES3_BIT */,
      0x3024 /* RED */, 8, 0x3023 /* GREEN */, 8, 0x3022 /* BLUE */, 8, 0x3021 /* ALPHA */, 8,
      OHOS_EGL_NONE,
  };
  void *cfg = NULL;
  int32_t n = 0;
  if (p_eglChooseConfig(dpy, attr, &cfg, 1, &n) && n > 0 && cfg) {
    g_angle_default_dpy = dpy;
    g_angle_iosurf_cfg = cfg;
    return cfg;
  }
  return NULL;
}

static void *angle_create_iosurf_pbuf(void *dpy, void *cfg, void *io_surf, int32_t w, int32_t h) {
  if (!dpy || !io_surf || w <= 0 || h <= 0 || !p_eglCreatePbufferFromClientBuffer) return NULL;
  if (!cfg) cfg = angle_get_iosurf_config(dpy);
  if (!cfg) return NULL;
  int32_t pattr[] = {
      OHOS_EGL_WIDTH, w,
      OHOS_EGL_HEIGHT, h,
      OHOS_EGL_IOSURFACE_PLANE_ANGLE, 0,
      OHOS_EGL_TEXTURE_TARGET, OHOS_EGL_TEXTURE_2D,
      OHOS_EGL_TEXTURE_INTERNAL_FORMAT_ANGLE, OHOS_GL_BGRA_EXT,
      OHOS_EGL_TEXTURE_FORMAT, OHOS_EGL_TEXTURE_RGBA,
      OHOS_EGL_TEXTURE_TYPE_ANGLE, (int32_t)OHOS_GL_UNSIGNED_BYTE,
      OHOS_EGL_NONE,
  };
  return p_eglCreatePbufferFromClientBuffer(dpy, OHOS_EGL_IOSURFACE_ANGLE, io_surf, cfg, pattr);
}
#endif

static void ohos_ni_release_bound_pbuf(OhosNativeImage *ni) {
  if (!ni) return;
#ifdef __APPLE__
  if (ni->bound_pbuf && ni->bound_dpy) {
    if (p_eglReleaseTexImage) p_eglReleaseTexImage(ni->bound_dpy, ni->bound_pbuf, OHOS_EGL_BACK_BUFFER);
    if (p_eglDestroySurface) p_eglDestroySurface(ni->bound_dpy, ni->bound_pbuf);
  }
  ni->bound_dpy = NULL;
  ni->bound_pbuf = NULL;
  if (ni->bound_iosurf) {
    ios_release(ni->bound_iosurf);
    ni->bound_iosurf = NULL;
  }
  ni->bound_w = 0;
  ni->bound_h = 0;
#endif
}

static void *w_egl_get_display(void *native_dpy) {
  (void)native_dpy;
  if (!ensure_angle()) return (void *)0x1;
  void *dpy = NULL;
#ifdef __APPLE__
  /* 强制直切原生 ANGLE Metal 后端，彻底抛弃 macOS CGL/GLEngine；ANGLE 内部自带线程安全，严禁套全局大锁防多上下文 Metal CommandBuffer AB-BA 死锁 */
  if (p_eglGetPlatformDisplay) {
    static const intptr_t metal_attr[] = {
        OHOS_EGL_PLATFORM_ANGLE_TYPE_ANGLE,
        OHOS_EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE,
        OHOS_EGL_NONE,
    };
    dpy = p_eglGetPlatformDisplay(OHOS_EGL_PLATFORM_ANGLE_ANGLE, OHOS_EGL_DEFAULT_DISPLAY, metal_attr);
  }
#endif
  if (!dpy) dpy = p_eglGetDisplay(OHOS_EGL_DEFAULT_DISPLAY);
  if (dpy && !g_angle_default_dpy) g_angle_default_dpy = dpy;
  return dpy;
}

static unsigned int w_egl_initialize(void *dpy, int32_t *maj, int32_t *mn) {
  if (!ensure_angle()) {
    if (maj) *maj = 1;
    if (mn) *mn = 5;
    return OHOS_EGL_TRUE;
  }
  return p_eglInitialize ? p_eglInitialize(dpy, maj, mn) : OHOS_EGL_TRUE;
}

static unsigned int w_egl_terminate(void *dpy) {
  /* 多播放器共享唯一 ANGLE Metal EGLDisplay：单播放器析构绝不摧毁进程级 Display，
   * 单个 EGLContext / EGLSurface 由 w_egl_destroy_{context,surface} 正常回收 */
  (void)dpy;
  return OHOS_EGL_TRUE;
}

#define MAX_TRACKED_EGL_CTXS 128
typedef struct {
  void *ctx;
  int is_shared;
} TrackedEglCtx;
static pthread_mutex_t g_egl_ctx_mu = PTHREAD_MUTEX_INITIALIZER;
static TrackedEglCtx g_egl_ctxs[MAX_TRACKED_EGL_CTXS];

static void egl_ctx_track_create(void *ctx, void *share) {
  if (!ctx) return;
  pthread_mutex_lock(&g_egl_ctx_mu);
  int shared = (share != NULL);
  if (share) {
    for (int i = 0; i < MAX_TRACKED_EGL_CTXS; i++) {
      if (g_egl_ctxs[i].ctx == share) {
        g_egl_ctxs[i].is_shared = 1;
        break;
      }
    }
  }
  for (int i = 0; i < MAX_TRACKED_EGL_CTXS; i++) {
    if (!g_egl_ctxs[i].ctx || g_egl_ctxs[i].ctx == ctx) {
      g_egl_ctxs[i].ctx = ctx;
      g_egl_ctxs[i].is_shared = shared;
      break;
    }
  }
  pthread_mutex_unlock(&g_egl_ctx_mu);
}

static void egl_ctx_track_destroy(void *ctx) {
  if (!ctx) return;
  pthread_mutex_lock(&g_egl_ctx_mu);
  for (int i = 0; i < MAX_TRACKED_EGL_CTXS; i++) {
    if (g_egl_ctxs[i].ctx == ctx) {
      g_egl_ctxs[i].ctx = NULL;
      g_egl_ctxs[i].is_shared = 0;
      break;
    }
  }
  pthread_mutex_unlock(&g_egl_ctx_mu);
}

static int egl_ctx_is_shared(void *ctx) {
  if (!ctx) return 0;
  int shared = 0;
  pthread_mutex_lock(&g_egl_ctx_mu);
  for (int i = 0; i < MAX_TRACKED_EGL_CTXS; i++) {
    if (g_egl_ctxs[i].ctx == ctx) {
      shared = g_egl_ctxs[i].is_shared;
      break;
    }
  }
  pthread_mutex_unlock(&g_egl_ctx_mu);
  return shared;
}

static void *w_egl_create_context(void *dpy, void *cfg, void *share, const int32_t *attribs) {
  if (!ensure_angle()) return (void *)0x3;
  void *ctx = p_eglCreateContext ? p_eglCreateContext(dpy, cfg, share, attribs) : NULL;
  if (ctx) egl_ctx_track_create(ctx, share);
  return ctx;
}

static unsigned int w_egl_destroy_context(void *dpy, void *ctx) {
  if (!ensure_angle()) return OHOS_EGL_TRUE;
  egl_ctx_track_destroy(ctx);
  return p_eglDestroyContext ? p_eglDestroyContext(dpy, ctx) : OHOS_EGL_TRUE;
}

static void *egl_create_backing_surface(void *dpy, void *config, int32_t w, int32_t h,
                                        int is_ni_prod, void **out_iosurf) {
  if (out_iosurf) *out_iosurf = NULL;
  void *surf = OHOS_EGL_NO_SURFACE;
  void *io_surf = NULL;
#ifdef __APPLE__
  /* 对于 OH_NativeImage 生产端表面（非直出宿主 SHM 的屏幕），使用 IOSurface 零拷贝 Pbuffer，
   * 彻底免除多播放器并发 glReadPixels 导致的 ANGLE Metal 100x 性能雪崩！ */
  if (is_ni_prod && p_eglCreatePbufferFromClientBuffer) {
    io_surf = ios_create_bgra(w, h);
    if (io_surf) {
      surf = angle_create_iosurf_pbuf(dpy, config, io_surf, w, h);
      if (!surf) surf = angle_create_iosurf_pbuf(dpy, NULL, io_surf, w, h);
      if (!surf) {
        ios_release(io_surf);
        io_surf = NULL;
      }
    }
  }
#else
  (void)is_ni_prod;
#endif
  if (!surf && p_eglCreatePbufferSurface) {
    int32_t pattr[] = {OHOS_EGL_WIDTH, w, OHOS_EGL_HEIGHT, h, OHOS_EGL_NONE};
    surf = p_eglCreatePbufferSurface(dpy, config, pattr);
  }
  if (surf && out_iosurf) *out_iosurf = io_surf;
  else if (io_surf) {
#ifdef __APPLE__
    ios_release(io_surf);
#endif
  }
  return surf;
}

/* 当 OH_NativeWindow_NativeWindowHandleOpt(SET_BUFFER_GEOMETRY) 改变窗口尺寸（如小游戏 MagicBrush
 * 将 1080x2340 画布设为逻辑尺寸 360x780）时，按保存的 EGLConfig 无缝重建底层 ANGLE Pbuffer，
 * 根治画面缩死在 OpenGL 左下角 1/3x1/3 且其余 8/9 全黑的问题！ */
static void egl_winsurf_maybe_resize(EglWinSurf *es, void **old_surf_out, void **old_io_out,
                                     void **old_dpy_out) {
  if (!es) return;
  pthread_mutex_lock(&g_egl_surf_mu);
  if (!es->in_use || es->magic != OHOS_EGL_WINSURF_MAGIC || !es->win) {
    pthread_mutex_unlock(&g_egl_surf_mu);
    return;
  }
  OhosNativeWindow *win = es->win;
  int32_t cur_w = es->width, cur_h = es->height;
  void *dpy = es->dpy;
  void *cfg = es->config;
  int is_ni_prod = es->is_ni_prod;
  pthread_mutex_unlock(&g_egl_surf_mu);

  int32_t nw = 0, nh = 0;
  pthread_mutex_lock(&win->mu);
  nw = win->width;
  nh = win->height;
  pthread_mutex_unlock(&win->mu);

  if (nw <= 0 || nh <= 0 || nw > MAX_VIDEO_DIM || nh > MAX_VIDEO_DIM) return;
  if (nw == cur_w && nh == cur_h) return;

  void *new_io = NULL;
  void *new_surf = egl_create_backing_surface(dpy, cfg, nw, nh, is_ni_prod, &new_io);
  if (!new_surf) return;

  pthread_mutex_lock(&g_egl_surf_mu);
  if (es->in_use && es->magic == OHOS_EGL_WINSURF_MAGIC) {
    if (old_surf_out) *old_surf_out = es->surf;
    if (old_io_out) *old_io_out = es->iosurface;
    if (old_dpy_out) *old_dpy_out = es->dpy;
    es->surf = new_surf;
    es->iosurface = new_io;
    es->width = nw;
    es->height = nh;
    pthread_mutex_unlock(&g_egl_surf_mu);
    return;
  }
  pthread_mutex_unlock(&g_egl_surf_mu);
  if (p_eglDestroySurface) p_eglDestroySurface(dpy, new_surf);
#ifdef __APPLE__
  if (new_io) ios_release(new_io);
#endif
}

static unsigned int w_egl_make_current(void *dpy, void *draw, void *read, void *ctx) {
  if (!ensure_angle()) return OHOS_EGL_TRUE;
  EglWinSurf *draw_es = egl_as_winsurf(draw);
  EglWinSurf *read_es = egl_as_winsurf(read);
  void *old_s1 = NULL, *old_io1 = NULL, *old_dpy1 = NULL;
  void *old_s2 = NULL, *old_io2 = NULL, *old_dpy2 = NULL;

  /* 先检查关联 NativeWindow 几何尺寸是否已由 SET_BUFFER_GEOMETRY 更新；若已变更则重建底层 Pbuffer */
  if (draw_es) egl_winsurf_maybe_resize(draw_es, &old_s1, &old_io1, &old_dpy1);
  if (read_es && read_es != draw_es) egl_winsurf_maybe_resize(read_es, &old_s2, &old_io2, &old_dpy2);

  pthread_mutex_lock(&g_egl_surf_mu);
  void *real_draw = egl_unwrap_surf_locked(draw);
  void *real_read = egl_unwrap_surf_locked(read);
  pthread_mutex_unlock(&g_egl_surf_mu);

  void *cur_ctx = p_eglGetCurrentContext ? p_eglGetCurrentContext() : NULL;
  void *cur_draw = p_eglGetCurrentSurface ? p_eglGetCurrentSurface(OHOS_EGL_DRAW) : OHOS_EGL_NO_SURFACE;
  void *cur_read = p_eglGetCurrentSurface ? p_eglGetCurrentSurface(0x305A /* EGL_READ */) : OHOS_EGL_NO_SURFACE;
  if (cur_ctx == ctx && cur_draw == real_draw && cur_read == real_read) {
    return OHOS_EGL_TRUE;
  }
  /* 仅当当前上下文属于共享组（如 Flutter root.1.io <-> root.1.raster）且将切出/解绑时，
   * 才执行 glFinish 防止未提交 MTLCommandBuffer 跨线程互等；非共享独立上下文仅 glFlush，彻底消除 100~425ms 停顿 */
  if (cur_draw != OHOS_EGL_NO_SURFACE && cur_ctx != NULL) {
    if (egl_ctx_is_shared(cur_ctx)) {
      if (p_glFinish) p_glFinish();
    } else if (p_glFlush) {
      p_glFlush();
    }
  }
  unsigned int ok = p_eglMakeCurrent ? p_eglMakeCurrent(dpy, real_draw, real_read, ctx) : OHOS_EGL_TRUE;
  /* 切换成功后安全回收旧底层表面，避免销毁正绑定表面 */
  if (old_s1 && p_eglDestroySurface) p_eglDestroySurface(old_dpy1 ? old_dpy1 : dpy, old_s1);
  if (old_s2 && p_eglDestroySurface) p_eglDestroySurface(old_dpy2 ? old_dpy2 : dpy, old_s2);
#ifdef __APPLE__
  if (old_io1) ios_release(old_io1);
  if (old_io2) ios_release(old_io2);
#endif
  return ok;
}

static void w_gl_clear(unsigned int mask) {
  if (!ensure_angle() || !p_glClear) return;
  p_glClear(mask);
}
static void w_gl_draw_arrays(unsigned int mode, int32_t first, int32_t count) {
  if (!ensure_angle() || !p_glDrawArrays) return;
  p_glDrawArrays(mode, first, count);
}
static void w_gl_draw_elements(unsigned int mode, int32_t count, unsigned int type, const void *indices) {
  if (!ensure_angle() || !p_glDrawElements) return;
  p_glDrawElements(mode, count, type, indices);
}
static void w_gl_finish(void) {
  if (!ensure_angle() || !p_glFinish) return;
  p_glFinish();
}
static void w_gl_flush(void) {
  if (!ensure_angle()) return;
  if (p_glFlush) p_glFlush();
}
#define OHOS_GL_TEXTURE_2D                  0x0DE1u
#define OHOS_GL_TEXTURE_EXTERNAL_OES        0x8D65u
#define OHOS_GL_TEXTURE_BINDING_2D          0x8069u
#define OHOS_GL_TEXTURE_BINDING_EXTERNAL_OES 0x8D67u
#define OHOS_GL_TEXTURE_MIN_FILTER          0x2801u
#define OHOS_GL_TEXTURE_MAG_FILTER          0x2800u
#define OHOS_GL_TEXTURE_WRAP_S              0x2802u
#define OHOS_GL_TEXTURE_WRAP_T              0x2803u
#define OHOS_GL_LINEAR                      0x2601
#define OHOS_GL_CLAMP_TO_EDGE               0x812F
#define OHOS_GL_UNPACK_ALIGNMENT            0x0CF5u
#define OHOS_GL_UNPACK_ROW_LENGTH           0x0CF2u
#define OHOS_GL_PIXEL_UNPACK_BUFFER         0x88ECu
#define OHOS_GL_PIXEL_UNPACK_BUFFER_BINDING 0x88EFu
#define OHOS_GL_EXTENSIONS                  0x1F03u
#define OHOS_GL_NUM_EXTENSIONS              0x821Du

static pthread_mutex_t g_gl_ext_mu = PTHREAD_MUTEX_INITIALIZER;
static char *g_gl_ext_augmented = NULL;
static _Atomic int32_t g_gl_orig_num_ext = -1;
static int g_gl_add_ext_count = 0;
static const char *g_gl_add_exts[2];

static void gl_ext_probe_once_in_ctx(void) {
  if (atomic_load_explicit(&g_gl_orig_num_ext, memory_order_acquire) >= 0) return;
  if (!p_glGetString || !p_glGetIntegerv) return;
  const char *raw = (const char *)p_glGetString(OHOS_GL_EXTENSIONS);
  int32_t cnt = 0;
  p_glGetIntegerv(OHOS_GL_NUM_EXTENSIONS, &cnt);
  if (!raw || cnt <= 0) return;
  pthread_mutex_lock(&g_gl_ext_mu);
  if (atomic_load_explicit(&g_gl_orig_num_ext, memory_order_relaxed) < 0) {
    int has_oes = (strstr(raw, "GL_OES_EGL_image_external") != NULL);
    int has_essl3 = (strstr(raw, "GL_OES_EGL_image_external_essl3") != NULL);
    int add_cnt = 0;
    if (!has_oes) g_gl_add_exts[add_cnt++] = "GL_OES_EGL_image_external";
    if (!has_essl3) g_gl_add_exts[add_cnt++] = "GL_OES_EGL_image_external_essl3";
    g_gl_add_ext_count = add_cnt;
    if (add_cnt > 0) {
      size_t sz = strlen(raw) + 80u;
      char *aug = (char *)malloc(sz);
      if (aug) {
        snprintf(aug, sz, "%s%s%s", raw,
                 has_oes ? "" : " GL_OES_EGL_image_external",
                 has_essl3 ? "" : " GL_OES_EGL_image_external_essl3");
        g_gl_ext_augmented = aug;
      }
    }
    /* 先写完 g_gl_add_exts / g_gl_add_ext_count / g_gl_ext_augmented，最后以 release 发布，
     * 防止 Flutter + PAG 等多渲染线程并发读取未初始化扩展表。 */
    atomic_store_explicit(&g_gl_orig_num_ext, cnt, memory_order_release);
  }
  pthread_mutex_unlock(&g_gl_ext_mu);
}

static const unsigned char *w_gl_get_string(unsigned int name) {
  if (!ensure_angle() || !p_glGetString) return (const unsigned char *)"";
  if (name == OHOS_GL_EXTENSIONS) {
    gl_ext_probe_once_in_ctx();
    if (atomic_load_explicit(&g_gl_orig_num_ext, memory_order_acquire) >= 0 && g_gl_ext_augmented) {
      return (const unsigned char *)g_gl_ext_augmented;
    }
  }
  return p_glGetString(name);
}

static const unsigned char *w_gl_get_stringi(unsigned int name, unsigned int index) {
  if (!ensure_angle() || !p_glGetStringi) return NULL;
  if (name == OHOS_GL_EXTENSIONS) {
    gl_ext_probe_once_in_ctx();
    int32_t orig_cnt = atomic_load_explicit(&g_gl_orig_num_ext, memory_order_acquire);
    if (orig_cnt >= 0 && (int32_t)index >= orig_cnt) {
      int32_t extra = (int32_t)index - orig_cnt;
      if (extra >= 0 && extra < g_gl_add_ext_count) {
        return (const unsigned char *)g_gl_add_exts[extra];
      }
    }
  }
  return p_glGetStringi(name, index);
}

static void w_gl_get_integerv(unsigned int pname, int32_t *data) {
  if (!ensure_angle() || !p_glGetIntegerv || !data) return;
  if (pname == OHOS_GL_TEXTURE_BINDING_EXTERNAL_OES) {
    p_glGetIntegerv(OHOS_GL_TEXTURE_BINDING_2D, data);
    return;
  }
  p_glGetIntegerv(pname, data);
  if (pname == OHOS_GL_NUM_EXTENSIONS) {
    gl_ext_probe_once_in_ctx();
    if (atomic_load_explicit(&g_gl_orig_num_ext, memory_order_acquire) >= 0) {
      *data += g_gl_add_ext_count;
    }
  }
}

static inline unsigned int map_oes_target(unsigned int target) {
  return (target == OHOS_GL_TEXTURE_EXTERNAL_OES) ? OHOS_GL_TEXTURE_2D : target;
}

static void w_gl_bind_texture(unsigned int target, unsigned int texture) {
  if (!ensure_angle() || !p_glBindTexture) return;
  p_glBindTexture(map_oes_target(target), texture);
}
static void w_gl_tex_parameteri(unsigned int target, unsigned int pname, int32_t param) {
  if (!ensure_angle() || !p_glTexParameteri) return;
  p_glTexParameteri(map_oes_target(target), pname, param);
}
static void w_gl_tex_parameterf(unsigned int target, unsigned int pname, float param) {
  if (!ensure_angle() || !p_glTexParameterf) return;
  p_glTexParameterf(map_oes_target(target), pname, param);
}
static void w_gl_tex_parameteriv(unsigned int target, unsigned int pname, const int32_t *params) {
  if (!ensure_angle() || !p_glTexParameteriv) return;
  p_glTexParameteriv(map_oes_target(target), pname, params);
}
static void w_gl_tex_parameterfv(unsigned int target, unsigned int pname, const float *params) {
  if (!ensure_angle() || !p_glTexParameterfv) return;
  p_glTexParameterfv(map_oes_target(target), pname, params);
}

/* 通用 OES 外部纹理着色器降级：将 samplerExternalOES -> sampler2D，注释 GL_OES_EGL_image_external 扩展声明 */
static void w_gl_shader_source(unsigned int shader, int32_t count,
                               const char *const *strings, const int32_t *lengths) {
  if (!ensure_angle() || !p_glShaderSource) return;
  if (count <= 0 || !strings) {
    p_glShaderSource(shader, count, strings, lengths);
    return;
  }
  size_t total = 0;
  for (int32_t i = 0; i < count; i++) {
    if (!strings[i]) continue;
    size_t l = (lengths && lengths[i] >= 0) ? (size_t)lengths[i] : strlen(strings[i]);
    total += l;
  }
  if (total == 0 || total > 512u * 1024u) {
    p_glShaderSource(shader, count, strings, lengths);
    return;
  }
  char *merged = (char *)malloc(total + 1u);
  if (!merged) {
    p_glShaderSource(shader, count, strings, lengths);
    return;
  }
  size_t off = 0;
  for (int32_t i = 0; i < count; i++) {
    if (!strings[i]) continue;
    size_t l = (lengths && lengths[i] >= 0) ? (size_t)lengths[i] : strlen(strings[i]);
    memcpy(merged + off, strings[i], l);
    off += l;
  }
  merged[off] = '\0';
  if (!strstr(merged, "samplerExternalOES") && !strstr(merged, "GL_OES_EGL_image_external")) {
    free(merged);
    p_glShaderSource(shader, count, strings, lengths);
    return;
  }

  /* 替换 samplerExternalOES -> sampler2D 并注释 #extension GL_OES_EGL_image_external* 整行 */
  char *out = (char *)malloc(off + 64u);
  if (!out) {
    free(merged);
    p_glShaderSource(shader, count, strings, lengths);
    return;
  }
  size_t r = 0, w = 0;
  while (r < off) {
    if (merged[r] == '#' && !strncmp(merged + r, "#extension", 10)) {
      const char *nl = strchr(merged + r, '\n');
      size_t line_len = nl ? (size_t)(nl - (merged + r)) : (off - r);
      int is_ext = 0;
      for (size_t k = 0; k + 24 <= line_len; k++) {
        if (!strncmp(merged + r + k, "GL_OES_EGL_image_external", 25)) { is_ext = 1; break; }
      }
      if (is_ext) {
        out[w++] = '/';
        out[w++] = '/';
        memcpy(out + w, merged + r, line_len);
        w += line_len;
        r += line_len;
        continue;
      }
    }
    if (r + 18 <= off && !strncmp(merged + r, "samplerExternalOES", 18)) {
      memcpy(out + w, "sampler2D", 9);
      w += 9;
      r += 18;
      continue;
    }
    out[w++] = merged[r++];
  }
  out[w] = '\0';
  const char *ptr = out;
  int32_t len32 = (int32_t)w;
  static _Atomic int s_sh_log = 0;
  if (atomic_fetch_add(&s_sh_log, 1) < 6) {
    fprintf(stderr, "[hapsim-ni] ShaderSource rewrote OES->2D (len=%d)\n", len32);
  }
  p_glShaderSource(shader, 1, &ptr, &len32);
  free(out);
  free(merged);
}

typedef struct {
  uint8_t *raw;
  uint8_t *flip;
  size_t cap;
} EglTlsReadback;
static EglTlsReadback *egl_tls_ensure(size_t need);

static void ohos_ni_upload_gl_texture(OhosNativeImage *ni) {
  if (!ni || ni->magic != OHOS_NI_MAGIC || ni->tex_id == 0) return;
  if (!ensure_angle() || !p_glBindTexture || !p_glTexImage2D) return;
  if (p_eglGetCurrentSurface && p_eglGetCurrentSurface(OHOS_EGL_DRAW) == OHOS_EGL_NO_SURFACE) return;

  uint64_t sid = ni->surface_id;
  VideoSurfaceSlot *s = find_or_alloc_slot(sid, 0);
  if (!s) return;

  int32_t fw = 0, fh = 0;
  uint64_t seq = 0;
  uint8_t *rgba = NULL;
  void *io_ref = NULL;
  int io_from_gl = 0;

  pthread_mutex_lock(&s->mu);
  if (s->in_use && s->surface_id == sid && s->seq != ni->last_acq_seq && s->seq != 0) {
#ifdef __APPLE__
    if (s->iosurface && s->io_w > 0 && s->io_h > 0 && p_eglBindTexImage && p_eglCreatePbufferFromClientBuffer) {
      io_ref = ios_retain(s->iosurface);
      fw = s->io_w;
      fh = s->io_h;
      io_from_gl = s->io_from_gl;
      seq = s->seq;
    } else
#endif
    if (s->rgba && s->frame_w > 0 && s->frame_h > 0) {
      fw = s->frame_w;
      fh = s->frame_h;
      seq = s->seq;
      size_t bytes = (size_t)fw * (size_t)fh * 4u;
      if (ni->upload_cap < bytes) {
        uint8_t *grown = (uint8_t *)realloc(ni->upload_buf, bytes);
        if (grown) { ni->upload_buf = grown; ni->upload_cap = bytes; }
      }
      if (ni->upload_buf && ni->upload_cap >= bytes) {
        memcpy(ni->upload_buf, s->rgba, bytes);
        rgba = ni->upload_buf;
      }
    }
  }
  pthread_mutex_unlock(&s->mu);

#ifdef __APPLE__
  if (io_ref) {
    void *cur_dpy = p_eglGetCurrentDisplay ? p_eglGetCurrentDisplay() : g_angle_default_dpy;
    if (!cur_dpy) cur_dpy = g_angle_default_dpy;
    int32_t saved_tex = 0;
    if (p_glGetIntegerv) p_glGetIntegerv(OHOS_GL_TEXTURE_BINDING_2D, &saved_tex);
    p_glBindTexture(OHOS_GL_TEXTURE_2D, ni->tex_id);
    if (p_glTexParameteri) {
      p_glTexParameteri(OHOS_GL_TEXTURE_2D, OHOS_GL_TEXTURE_MIN_FILTER, OHOS_GL_LINEAR);
      p_glTexParameteri(OHOS_GL_TEXTURE_2D, OHOS_GL_TEXTURE_MAG_FILTER, OHOS_GL_LINEAR);
      p_glTexParameteri(OHOS_GL_TEXTURE_2D, OHOS_GL_TEXTURE_WRAP_S, OHOS_GL_CLAMP_TO_EDGE);
      p_glTexParameteri(OHOS_GL_TEXTURE_2D, OHOS_GL_TEXTURE_WRAP_T, OHOS_GL_CLAMP_TO_EDGE);
    }
    int ok_bind = 0;
    if (ni->bound_pbuf && ni->bound_dpy == cur_dpy && ni->bound_iosurf == io_ref &&
        ni->bound_w == fw && ni->bound_h == fh) {
      ok_bind = 1;
    } else {
      ohos_ni_release_bound_pbuf(ni);
      void *pbuf = angle_create_iosurf_pbuf(cur_dpy, NULL, io_ref, fw, fh);
      if (pbuf && p_eglBindTexImage(cur_dpy, pbuf, OHOS_EGL_BACK_BUFFER)) {
        ni->bound_dpy = cur_dpy;
        ni->bound_pbuf = pbuf;
        ni->bound_iosurf = ios_retain(io_ref);
        ni->bound_w = fw;
        ni->bound_h = fh;
        ok_bind = 1;
      } else if (pbuf && p_eglDestroySurface) {
        p_eglDestroySurface(cur_dpy, pbuf);
      }
    }
    if (ok_bind) {
      ni->last_io_from_gl = io_from_gl;
      if (ni->last_acq_seq == 0) {
        fprintf(stderr, "[hapsim-ni] FIRST UpdateSurfaceImage GL bind (IOSurface zero-copy): sid=%llu tex=%u %dx%d\n",
                (unsigned long long)sid, ni->tex_id, fw, fh);
      }
      ni->last_acq_seq = seq;
    }
    p_glBindTexture(OHOS_GL_TEXTURE_2D, (unsigned int)saved_tex);
    ios_release(io_ref);
    if (ok_bind) return;
  }
#else
  (void)io_ref;
  (void)io_from_gl;
#endif
  if (!rgba) return;

  int32_t saved_tex = 0, saved_align = 4, saved_row_len = 0, saved_pbo = 0;
  if (p_glGetIntegerv) {
    p_glGetIntegerv(OHOS_GL_TEXTURE_BINDING_2D, &saved_tex);
    p_glGetIntegerv(OHOS_GL_UNPACK_ALIGNMENT, &saved_align);
    p_glGetIntegerv(OHOS_GL_UNPACK_ROW_LENGTH, &saved_row_len);
    p_glGetIntegerv(OHOS_GL_PIXEL_UNPACK_BUFFER_BINDING, &saved_pbo);
  }
  if (p_glBindBuffer && saved_pbo != 0) p_glBindBuffer(OHOS_GL_PIXEL_UNPACK_BUFFER, 0);
  if (p_glPixelStorei) {
    if (saved_align != 4) p_glPixelStorei(OHOS_GL_UNPACK_ALIGNMENT, 4);
    if (saved_row_len != 0) p_glPixelStorei(OHOS_GL_UNPACK_ROW_LENGTH, 0);
  }
  p_glBindTexture(OHOS_GL_TEXTURE_2D, ni->tex_id);
  if (p_glTexParameteri) {
    p_glTexParameteri(OHOS_GL_TEXTURE_2D, OHOS_GL_TEXTURE_MIN_FILTER, OHOS_GL_LINEAR);
    p_glTexParameteri(OHOS_GL_TEXTURE_2D, OHOS_GL_TEXTURE_MAG_FILTER, OHOS_GL_LINEAR);
    p_glTexParameteri(OHOS_GL_TEXTURE_2D, OHOS_GL_TEXTURE_WRAP_S, OHOS_GL_CLAMP_TO_EDGE);
    p_glTexParameteri(OHOS_GL_TEXTURE_2D, OHOS_GL_TEXTURE_WRAP_T, OHOS_GL_CLAMP_TO_EDGE);
  }
  if (ni->tex_w == fw && ni->tex_h == fh && p_glTexSubImage2D) {
    p_glTexSubImage2D(OHOS_GL_TEXTURE_2D, 0, 0, 0, fw, fh,
                      OHOS_GL_RGBA, OHOS_GL_UNSIGNED_BYTE, rgba);
  } else {
    p_glTexImage2D(OHOS_GL_TEXTURE_2D, 0, (int32_t)OHOS_GL_RGBA, fw, fh, 0,
                   OHOS_GL_RGBA, OHOS_GL_UNSIGNED_BYTE, rgba);
    ni->tex_w = fw;
    ni->tex_h = fh;
  }
  ni->last_io_from_gl = 0;
  if (ni->last_acq_seq == 0) {
    fprintf(stderr, "[hapsim-ni] FIRST UpdateSurfaceImage GL upload: sid=%llu tex=%u %dx%d\n",
            (unsigned long long)sid, ni->tex_id, fw, fh);
  }
  ni->last_acq_seq = seq;
  p_glBindTexture(OHOS_GL_TEXTURE_2D, (unsigned int)saved_tex);
  if (p_glPixelStorei) {
    if (saved_row_len != 0) p_glPixelStorei(OHOS_GL_UNPACK_ROW_LENGTH, saved_row_len);
    if (saved_align != 4) p_glPixelStorei(OHOS_GL_UNPACK_ALIGNMENT, saved_align);
  }
  if (p_glBindBuffer && saved_pbo != 0) p_glBindBuffer(OHOS_GL_PIXEL_UNPACK_BUFFER, (unsigned int)saved_pbo);
}

/* ==========================================================================
 * 3.5 EGL_KHR_image_base + GL_OES_EGL_image_external 通用桥接
 *     把 OH_NativeWindowBuffer 包装为 EGLImageKHR，并在 glEGLImageTargetTexture2DOES
 *     时优先通过 IOSurface eglBindTexImage 零拷贝绑定到当前 GL_TEXTURE_2D，
 *     Linux / CPU 帧自动紧凑打包上传，彻底打通 Flutter ExternalTexture！
 * ========================================================================== */
#define OHOS_EGLIMG_MAGIC 0x45474C49u /* "EGLI" */

typedef struct OhosEglImage {
  uint32_t magic;
  OhosNativeWindowBuffer *nwb;
  void *bound_dpy;
  void *bound_pbuf;
} OhosEglImage;

static void *w_egl_create_image_khr(void *dpy, void *ctx, unsigned int target,
                                    void *buffer, const int32_t *attrib_list) {
  if (buffer && ((uintptr_t)buffer > 0x10000ULL) && *(const uint32_t *)buffer == OHOS_NWB_MAGIC) {
    OhosEglImage *img = (OhosEglImage *)calloc(1, sizeof *img);
    if (!img) return NULL;
    img->magic = OHOS_EGLIMG_MAGIC;
    img->nwb = (OhosNativeWindowBuffer *)buffer;
    atomic_fetch_add(&img->nwb->refcount, 1);
    return img;
  }
  if (ensure_angle() && p_eglCreateImageKHR) {
    return p_eglCreateImageKHR(dpy, ctx, target, buffer, attrib_list);
  }
  return NULL;
}

static void *w_egl_create_image(void *dpy, void *ctx, unsigned int target,
                                void *buffer, const intptr_t *attrib_list) {
  if (buffer && ((uintptr_t)buffer > 0x10000ULL) && *(const uint32_t *)buffer == OHOS_NWB_MAGIC) {
    return w_egl_create_image_khr(dpy, ctx, target, buffer, NULL);
  }
  if (ensure_angle() && p_eglCreateImage) {
    return p_eglCreateImage(dpy, ctx, target, buffer, attrib_list);
  }
  return NULL;
}

static unsigned int w_egl_destroy_image_khr(void *dpy, void *image) {
  if (image && ((uintptr_t)image > 0x10000ULL) && *(const uint32_t *)image == OHOS_EGLIMG_MAGIC) {
    OhosEglImage *img = (OhosEglImage *)image;
#ifdef __APPLE__
    if (img->bound_pbuf && img->bound_dpy) {
      if (p_eglReleaseTexImage) p_eglReleaseTexImage(img->bound_dpy, img->bound_pbuf, OHOS_EGL_BACK_BUFFER);
      if (p_eglDestroySurface) p_eglDestroySurface(img->bound_dpy, img->bound_pbuf);
    }
    img->bound_pbuf = NULL;
    img->bound_dpy = NULL;
#endif
    if (img->nwb) s_nw_obj_unref(img->nwb);
    img->magic = 0;
    free(img);
    return OHOS_EGL_TRUE;
  }
  if (ensure_angle() && p_eglDestroyImageKHR) {
    return p_eglDestroyImageKHR(dpy, image);
  }
  return OHOS_EGL_TRUE;
}

static void w_gl_egl_image_target_tex_2d_oes(unsigned int target, void *image) {
  if (image && ((uintptr_t)image > 0x10000ULL) && *(const uint32_t *)image == OHOS_EGLIMG_MAGIC) {
    OhosEglImage *img = (OhosEglImage *)image;
    OhosNativeWindowBuffer *b = img->nwb;
    if (!b || b->magic != OHOS_NWB_MAGIC) return;
    if (!ensure_angle() || !p_glTexImage2D) return;
    int32_t fw = b->handle.width;
    int32_t fh = b->handle.height;
    int32_t stride = b->handle.stride;
    if (fw <= 0 || fh <= 0 || fw > MAX_VIDEO_DIM || fh > MAX_VIDEO_DIM) return;
    unsigned int gl_tgt = map_oes_target(target);

#ifdef __APPLE__
    if (b->iosurface && p_eglCreatePbufferFromClientBuffer && p_eglBindTexImage) {
      void *cur_dpy = p_eglGetCurrentDisplay ? p_eglGetCurrentDisplay() : g_angle_default_dpy;
      if (!cur_dpy) cur_dpy = g_angle_default_dpy;
      if (img->bound_pbuf && img->bound_dpy) {
        if (p_eglReleaseTexImage) p_eglReleaseTexImage(img->bound_dpy, img->bound_pbuf, OHOS_EGL_BACK_BUFFER);
        if (p_eglDestroySurface) p_eglDestroySurface(img->bound_dpy, img->bound_pbuf);
        img->bound_pbuf = NULL;
        img->bound_dpy = NULL;
      }
      if (p_glTexParameteri) {
        p_glTexParameteri(gl_tgt, OHOS_GL_TEXTURE_MIN_FILTER, OHOS_GL_LINEAR);
        p_glTexParameteri(gl_tgt, OHOS_GL_TEXTURE_MAG_FILTER, OHOS_GL_LINEAR);
        p_glTexParameteri(gl_tgt, OHOS_GL_TEXTURE_WRAP_S, OHOS_GL_CLAMP_TO_EDGE);
        p_glTexParameteri(gl_tgt, OHOS_GL_TEXTURE_WRAP_T, OHOS_GL_CLAMP_TO_EDGE);
      }
      void *pbuf = angle_create_iosurf_pbuf(cur_dpy, NULL, b->iosurface, fw, fh);
      if (pbuf && p_eglBindTexImage(cur_dpy, pbuf, OHOS_EGL_BACK_BUFFER)) {
        img->bound_dpy = cur_dpy;
        img->bound_pbuf = pbuf;
        static _Atomic int s_io_img_log = 0;
        if (atomic_fetch_add(&s_io_img_log, 1) < 8) {
          int32_t cur_tex = 0;
          if (p_glGetIntegerv) p_glGetIntegerv(OHOS_GL_TEXTURE_BINDING_2D, &cur_tex);
          fprintf(stderr, "[hapsim-ni] EGLImageTargetTexture2DOES (IOSurface zero-copy) %dx%d curTex2D=%d\n",
                  fw, fh, cur_tex);
        }
        return;
      }
      if (pbuf && p_eglDestroySurface) p_eglDestroySurface(cur_dpy, pbuf);
    }
#endif

    if (!b->handle.virAddr) return;
    int32_t saved_align = 4, saved_row_len = 0, saved_pbo = 0;
    if (p_glGetIntegerv) {
      p_glGetIntegerv(OHOS_GL_UNPACK_ALIGNMENT, &saved_align);
      p_glGetIntegerv(OHOS_GL_UNPACK_ROW_LENGTH, &saved_row_len);
      p_glGetIntegerv(OHOS_GL_PIXEL_UNPACK_BUFFER_BINDING, &saved_pbo);
    }
    if (p_glBindBuffer && saved_pbo != 0) p_glBindBuffer(OHOS_GL_PIXEL_UNPACK_BUFFER, 0);
    if (p_glPixelStorei) {
      if (saved_align != 4) p_glPixelStorei(OHOS_GL_UNPACK_ALIGNMENT, 4);
      if (saved_row_len != 0) p_glPixelStorei(OHOS_GL_UNPACK_ROW_LENGTH, 0);
    }
    if (p_glTexParameteri) {
      p_glTexParameteri(gl_tgt, OHOS_GL_TEXTURE_MIN_FILTER, OHOS_GL_LINEAR);
      p_glTexParameteri(gl_tgt, OHOS_GL_TEXTURE_MAG_FILTER, OHOS_GL_LINEAR);
      p_glTexParameteri(gl_tgt, OHOS_GL_TEXTURE_WRAP_S, OHOS_GL_CLAMP_TO_EDGE);
      p_glTexParameteri(gl_tgt, OHOS_GL_TEXTURE_WRAP_T, OHOS_GL_CLAMP_TO_EDGE);
    }
    const void *upload_ptr = b->handle.virAddr;
    size_t row_bytes = (size_t)fw * 4u;
    if (b->handle.format != OHOS_FMT_RGBA_8888 || stride != (int32_t)row_bytes) {
      /* 统一转为无行尾 padding 的紧凑 RGBA8888（兼容 BGRA/RGBX/RGB565/YUV 及非 16px 对齐 stride） */
      EglTlsReadback *rb = egl_tls_ensure(row_bytes * (size_t)fh);
      if (rb && rb->raw && convert_to_rgba8888(&b->handle, rb->raw) == 0) {
        upload_ptr = rb->raw;
      }
    }
    p_glTexImage2D(gl_tgt, 0, (int32_t)OHOS_GL_RGBA, fw, fh, 0,
                   OHOS_GL_RGBA, OHOS_GL_UNSIGNED_BYTE, upload_ptr);
    if (p_glPixelStorei) {
      if (saved_row_len != 0) p_glPixelStorei(OHOS_GL_UNPACK_ROW_LENGTH, saved_row_len);
      if (saved_align != 4) p_glPixelStorei(OHOS_GL_UNPACK_ALIGNMENT, saved_align);
    }
    if (p_glBindBuffer && saved_pbo != 0) p_glBindBuffer(OHOS_GL_PIXEL_UNPACK_BUFFER, (unsigned int)saved_pbo);
    static _Atomic int s_img_log = 0;
    if (atomic_fetch_add(&s_img_log, 1) < 4) {
      int32_t cur_tex = 0;
      if (p_glGetIntegerv) p_glGetIntegerv(OHOS_GL_TEXTURE_BINDING_2D, &cur_tex);
      fprintf(stderr, "[hapsim-ni] EGLImageTargetTexture2DOES uploaded %dx%d stride=%d curTex2D=%d\n",
              fw, fh, stride, cur_tex);
    }
    return;
  }
  if (ensure_angle() && p_glEGLImageTargetTexture2DOES) {
    p_glEGLImageTargetTexture2DOES(map_oes_target(target), image);
  }
}

static int w_egl_dup_native_fence_fd_android(void *dpy, void *sync) {
  (void)dpy;
  (void)sync;
  return -1; /* EGL_NO_NATIVE_FENCE_FD_ANDROID: macOS ANGLE Metal 无 Android sync_file fd */
}

static void w_gl_tex_image_2d(unsigned int tgt, int32_t lv, int32_t ifmt, int32_t w, int32_t h,
                              int32_t border, unsigned int fmt, unsigned int type, const void *px) {
  if (!ensure_angle() || !p_glTexImage2D) return;
  p_glTexImage2D(map_oes_target(tgt), lv, ifmt, w, h, border, fmt, type, px);
}
static void w_gl_tex_sub_image_2d(unsigned int tgt, int32_t lv, int32_t x, int32_t y, int32_t w, int32_t h,
                                  unsigned int fmt, unsigned int type, const void *px) {
  if (!ensure_angle() || !p_glTexSubImage2D) return;
  p_glTexSubImage2D(map_oes_target(tgt), lv, x, y, w, h, fmt, type, px);
}
static void w_gl_read_pixels(int32_t x, int32_t y, int32_t w, int32_t h,
                             unsigned int fmt, unsigned int type, void *px) {
  if (!ensure_angle() || !p_glReadPixels) return;
  p_glReadPixels(x, y, w, h, fmt, type, px);
}

static unsigned int w_egl_choose_config(void *dpy, const int32_t *attribs,
                                        void **configs, int32_t config_sz, int32_t *num_cfg) {
  if (!ensure_angle()) {
    if (configs && config_sz > 0) configs[0] = (void *)0x1;
    if (num_cfg) *num_cfg = 1;
    return OHOS_EGL_TRUE;
  }
  int32_t patched[96];
  int out = 0;
  int has_surf_type = 0;
  if (attribs) {
    for (int i = 0; attribs[i] != OHOS_EGL_NONE && out < 90; i += 2) {
      int32_t k = attribs[i], v = attribs[i + 1];
      if (k == OHOS_EGL_RECORDABLE_ANDROID) continue; /* 剥除 Android/OHOS 私有属性 */
      if (k == OHOS_EGL_SURFACE_TYPE) {
        has_surf_type = 1;
        /* 把 WINDOW_BIT 映射为 PBUFFER_BIT 保证离屏 Pbuffer 100% 可创建 */
        v = (v & ~OHOS_EGL_WINDOW_BIT) | OHOS_EGL_PBUFFER_BIT;
      }
      patched[out++] = k;
      patched[out++] = v;
    }
  }
  if (!has_surf_type && out < 92) {
    patched[out++] = OHOS_EGL_SURFACE_TYPE;
    patched[out++] = OHOS_EGL_PBUFFER_BIT;
  }
  patched[out++] = OHOS_EGL_NONE;
  unsigned int ok = p_eglChooseConfig(dpy, patched, configs, config_sz, num_cfg);
  if (!ok || (num_cfg && *num_cfg == 0)) {
    /* 降级 1：仅剥离 MSAA (EGL_SAMPLES / EGL_SAMPLE_BUFFERS)，保留原始 DEPTH / STENCIL / RENDERABLE_TYPE */
    int32_t no_msaa[96];
    int m = 0;
    for (int i = 0; patched[i] != OHOS_EGL_NONE && m < 92; i += 2) {
      if (patched[i] == 0x3031 /* EGL_SAMPLES */ || patched[i] == 0x3032 /* EGL_SAMPLE_BUFFERS */) {
        continue;
      }
      no_msaa[m++] = patched[i];
      no_msaa[m++] = patched[i + 1];
    }
    no_msaa[m++] = OHOS_EGL_NONE;
    ok = p_eglChooseConfig(dpy, no_msaa, configs, config_sz, num_cfg);
  }
  if (!ok || (num_cfg && *num_cfg == 0)) {
    /* 降级 2：标准 RGBA8888 + Depth24/Stencil8 + ES3 Pbuffer（保障 Pixi/Skia/3D 游戏裁剪与深度测试） */
    static const int32_t fb_d24s8[] = {
        OHOS_EGL_SURFACE_TYPE, OHOS_EGL_PBUFFER_BIT,
        0x3040 /* EGL_RENDERABLE_TYPE */, 0x0040 /* EGL_OPENGL_ES3_BIT */,
        0x3024 /* RED */, 8, 0x3023 /* GREEN */, 8, 0x3022 /* BLUE */, 8, 0x3021 /* ALPHA */, 8,
        0x3025 /* DEPTH */, 24, 0x3026 /* STENCIL */, 8,
        OHOS_EGL_NONE,
    };
    ok = p_eglChooseConfig(dpy, fb_d24s8, configs, config_sz, num_cfg);
  }
  if (!ok || (num_cfg && *num_cfg == 0)) {
    /* 降级 3：最简 RGBA8888 Pbuffer */
    static const int32_t fb_attr[] = {
        OHOS_EGL_SURFACE_TYPE, OHOS_EGL_PBUFFER_BIT,
        0x3024 /* RED */, 8, 0x3023 /* GREEN */, 8, 0x3022 /* BLUE */, 8, 0x3021 /* ALPHA */, 8,
        OHOS_EGL_NONE,
    };
    ok = p_eglChooseConfig(dpy, fb_attr, configs, config_sz, num_cfg);
  }
  return ok;
}

static void *w_egl_create_window_surface(void *dpy, void *config, void *native_win, const int32_t *attribs) {
  (void)attribs;
  if (!ensure_angle()) return (void *)0x2;

  OhosNativeWindow *win = NULL;
  int32_t w = 720, h = 1280;
  uint64_t sid = 0;
  if (native_win && ((uintptr_t)native_win > 0x10000ULL) &&
      *(const uint32_t *)native_win == OHOS_NW_MAGIC) {
    win = (OhosNativeWindow *)native_win;
    pthread_mutex_lock(&win->mu);
    if (win->width > 0 && win->width <= MAX_VIDEO_DIM) w = win->width;
    if (win->height > 0 && win->height <= MAX_VIDEO_DIM) h = win->height;
    sid = win->surface_id;
    pthread_mutex_unlock(&win->mu);
    if (sid != 0) {
      int32_t rw = 0, rh = 0;
      video_lookup_reg_size(sid, &rw, &rh);
      if (rw > 0 && rh > 0 && w == 720 && h == 1280) {
        w = rw;
        h = rh;
      }
    }
  }

  int is_ni_prod = (sid != 0 && ni_is_registered_surface(sid)) ? 1 : 0;
  void *io_surf = NULL;
  void *surf = egl_create_backing_surface(dpy, config, w, h, is_ni_prod, &io_surf);
  if (!surf) {
    return OHOS_EGL_NO_SURFACE;
  }

  EglWinSurf *handle = NULL;
  pthread_mutex_lock(&g_egl_surf_mu);
  for (int i = 0; i < MAX_EGL_WIN_SURFS; i++) {
    if (!g_egl_surfs[i].in_use) {
      g_egl_surfs[i].in_use = 1;
      g_egl_surfs[i].magic = OHOS_EGL_WINSURF_MAGIC;
      g_egl_surfs[i].dpy = dpy;
      g_egl_surfs[i].config = config;
      g_egl_surfs[i].surf = surf;
      g_egl_surfs[i].iosurface = io_surf;
      g_egl_surfs[i].is_ni_prod = is_ni_prod;
      g_egl_surfs[i].win = win;
      g_egl_surfs[i].surface_id = sid;
      g_egl_surfs[i].width = w;
      g_egl_surfs[i].height = h;
      g_egl_surfs[i].raw_buf = NULL;
      g_egl_surfs[i].flip_buf = NULL;
      g_egl_surfs[i].buf_cap = 0;
      if (win) atomic_fetch_add(&win->refcount, 1);
      handle = &g_egl_surfs[i];
      break;
    }
  }
  pthread_mutex_unlock(&g_egl_surf_mu);
  /* 池满极端兜底：直接返回底层 ANGLE surface */
  return handle ? (void *)handle : surf;
}

static void egl_rebind_window_surface_id(OhosNativeWindow *win, uint64_t new_surface_id) {
  if (!win || new_surface_id == 0) return;
  pthread_mutex_lock(&g_egl_surf_mu);
  for (int i = 0; i < MAX_EGL_WIN_SURFS; i++) {
    if (g_egl_surfs[i].in_use && g_egl_surfs[i].magic == OHOS_EGL_WINSURF_MAGIC &&
        g_egl_surfs[i].win == win) {
      g_egl_surfs[i].surface_id = new_surface_id;
    }
  }
  pthread_mutex_unlock(&g_egl_surf_mu);
}

static unsigned int w_egl_destroy_surface(void *dpy, void *surf) {
  if (!ensure_angle()) return OHOS_EGL_TRUE;
  OhosNativeWindow *unref_win = NULL;
  void *old_io = NULL;
  void *real_surf = surf;
  EglWinSurf *es = egl_as_winsurf(surf);
  pthread_mutex_lock(&g_egl_surf_mu);
  if (es && es->in_use && es->magic == OHOS_EGL_WINSURF_MAGIC) {
    real_surf = es->surf;
    unref_win = es->win;
    old_io = es->iosurface;
    free(es->raw_buf);
    free(es->flip_buf);
    memset(es, 0, sizeof *es);
  } else {
    for (int i = 0; i < MAX_EGL_WIN_SURFS; i++) {
      if (g_egl_surfs[i].in_use && g_egl_surfs[i].surf == surf) {
        unref_win = g_egl_surfs[i].win;
        old_io = g_egl_surfs[i].iosurface;
        free(g_egl_surfs[i].raw_buf);
        free(g_egl_surfs[i].flip_buf);
        memset(&g_egl_surfs[i], 0, sizeof g_egl_surfs[i]);
        break;
      }
    }
  }
  pthread_mutex_unlock(&g_egl_surf_mu);
  unsigned int r = p_eglDestroySurface ? p_eglDestroySurface(dpy, real_surf) : OHOS_EGL_TRUE;
#ifdef __APPLE__
  if (old_io) ios_release(old_io);
#else
  (void)old_io;
#endif
  if (unref_win) s_nw_destroy(unref_win);
  return r;
}

static unsigned int w_egl_query_surface(void *dpy, void *surf, int32_t attr, int32_t *val) {
  if (!ensure_angle()) {
    if (val) *val = (attr == OHOS_EGL_WIDTH) ? 720 : ((attr == OHOS_EGL_HEIGHT) ? 1280 : 0);
    return OHOS_EGL_TRUE;
  }
  EglWinSurf *es = egl_as_winsurf(surf);
  void *real_surf = surf;
  if (es) {
    OhosNativeWindow *win = NULL;
    int32_t ew = 0, eh = 0;
    pthread_mutex_lock(&g_egl_surf_mu);
    if (es->in_use && es->magic == OHOS_EGL_WINSURF_MAGIC) {
      real_surf = es->surf;
      win = es->win;
      ew = es->width;
      eh = es->height;
    }
    pthread_mutex_unlock(&g_egl_surf_mu);
    if (val && (attr == OHOS_EGL_WIDTH || attr == OHOS_EGL_HEIGHT)) {
      if (win) {
        pthread_mutex_lock(&win->mu);
        if (win->width > 0 && win->width <= MAX_VIDEO_DIM) ew = win->width;
        if (win->height > 0 && win->height <= MAX_VIDEO_DIM) eh = win->height;
        pthread_mutex_unlock(&win->mu);
      }
      *val = (attr == OHOS_EGL_WIDTH) ? ew : eh;
      return OHOS_EGL_TRUE;
    }
  }
  return p_eglQuerySurface ? p_eglQuerySurface(dpy, real_surf, attr, val) : OHOS_EGL_TRUE;
}

static unsigned int w_egl_surface_attrib(void *dpy, void *surf, int32_t attr, int32_t val) {
  if (!ensure_angle()) return OHOS_EGL_TRUE;
  pthread_mutex_lock(&g_egl_surf_mu);
  void *real_surf = egl_unwrap_surf_locked(surf);
  pthread_mutex_unlock(&g_egl_surf_mu);
  return p_eglSurfaceAttrib ? p_eglSurfaceAttrib(dpy, real_surf, attr, val) : OHOS_EGL_TRUE;
}

static void *w_egl_get_current_surface(int32_t readdraw) {
  if (!ensure_angle() || !p_eglGetCurrentSurface) return OHOS_EGL_NO_SURFACE;
  return egl_wrap_surf_from_angle(p_eglGetCurrentSurface(readdraw));
}

static unsigned int w_egl_bind_tex_image(void *dpy, void *surf, int32_t buffer) {
  if (!ensure_angle()) return OHOS_EGL_TRUE;
  pthread_mutex_lock(&g_egl_surf_mu);
  void *real_surf = egl_unwrap_surf_locked(surf);
  pthread_mutex_unlock(&g_egl_surf_mu);
  return p_eglBindTexImage ? p_eglBindTexImage(dpy, real_surf, buffer) : OHOS_EGL_TRUE;
}

static unsigned int w_egl_release_tex_image(void *dpy, void *surf, int32_t buffer) {
  if (!ensure_angle()) return OHOS_EGL_TRUE;
  pthread_mutex_lock(&g_egl_surf_mu);
  void *real_surf = egl_unwrap_surf_locked(surf);
  pthread_mutex_unlock(&g_egl_surf_mu);
  return p_eglReleaseTexImage ? p_eglReleaseTexImage(dpy, real_surf, buffer) : OHOS_EGL_TRUE;
}

/* 线程局部 readback 缓冲：无锁并行 glReadPixels + 垂直翻转，彻底避免多渲染线程持锁死锁与 UAF */
static pthread_key_t g_egl_tls_key;
static pthread_once_t g_egl_tls_once = PTHREAD_ONCE_INIT;
static void egl_tls_dtor(void *p) {
  EglTlsReadback *b = (EglTlsReadback *)p;
  if (b) {
    free(b->raw);
    free(b->flip);
    free(b);
  }
}
static void egl_tls_init(void) { pthread_key_create(&g_egl_tls_key, egl_tls_dtor); }
static EglTlsReadback *egl_tls_ensure(size_t need) {
  pthread_once(&g_egl_tls_once, egl_tls_init);
  EglTlsReadback *b = (EglTlsReadback *)pthread_getspecific(g_egl_tls_key);
  if (!b) {
    b = (EglTlsReadback *)calloc(1, sizeof(*b));
    if (!b) return NULL;
    pthread_setspecific(g_egl_tls_key, b);
  }
  if (b->cap < need) {
    uint8_t *r2 = (uint8_t *)realloc(b->raw, need);
    if (!r2) return NULL;
    b->raw = r2;
    uint8_t *f2 = (uint8_t *)realloc(b->flip, need);
    if (!f2) return NULL;
    b->flip = f2;
    b->cap = need;
  }
  return b;
}

static unsigned int w_egl_swap_buffers(void *dpy, void *surf) {
  if (!ensure_angle()) return OHOS_EGL_TRUE;

  uint64_t sid = 0;
  int32_t w = 0, h = 0;
  int found = 0;
  void *io_ref = NULL;
  void *real_surf = surf;
  OhosNativeWindow *win = NULL;

  EglWinSurf *es = egl_as_winsurf(surf);
  pthread_mutex_lock(&g_egl_surf_mu);
  if (es && es->in_use && es->magic == OHOS_EGL_WINSURF_MAGIC) {
    real_surf = es->surf;
    w = es->width;
    h = es->height;
    sid = es->surface_id;
    win = es->win;
#ifdef __APPLE__
    if (es->iosurface) io_ref = ios_retain(es->iosurface);
#endif
    found = (w > 0 && h > 0);
  } else {
    for (int i = 0; i < MAX_EGL_WIN_SURFS; i++) {
      EglWinSurf *it = &g_egl_surfs[i];
      if (it->in_use && it->surf == surf) {
        real_surf = it->surf;
        w = it->width;
        h = it->height;
        sid = it->surface_id;
        win = it->win;
#ifdef __APPLE__
        if (it->iosurface) io_ref = ios_retain(it->iosurface);
#endif
        found = (w > 0 && h > 0);
        break;
      }
    }
  }
  pthread_mutex_unlock(&g_egl_surf_mu);

#ifdef __APPLE__
  /* IOSurface 零拷贝快路径：仅 glFlush 提交 Metal 命令并通知消费端，零 glReadPixels、零 CPU 拷贝！ */
  if (found && io_ref) {
    if (p_glFlush) p_glFlush();
    int64_t ts = monotonic_ns();
    ohos_video_submit_iosurface(sid, io_ref, w, h, 1 /* from_gl=1 */, ts);
    ni_notify_surface_frame(sid, ts);
    ios_release(io_ref);
    return OHOS_EGL_TRUE;
  }
  if (io_ref) ios_release(io_ref);
#else
  (void)io_ref;
#endif

  /* 宿主屏幕 / Linux ARM64 路径：在当前 GL 上下文线程无锁执行 glReadPixels */
  if (found && p_eglGetCurrentSurface && p_eglGetCurrentSurface(OHOS_EGL_DRAW) == real_surf) {
    /* 若本帧在 MakeCurrent 后刚通过 SET_BUFFER_GEOMETRY 改小画布（如 1080x2340 -> 360x780），
     * 立即按有效绘制区 (0, 0, read_w, read_h) 精准裁剪读回，防止首帧带 8/9 黑边；下一帧 MakeCurrent 会彻底重建 Pbuffer */
    int32_t read_w = w, read_h = h;
    if (win) {
      int32_t ww = 0, wh = 0;
      pthread_mutex_lock(&win->mu);
      ww = win->width;
      wh = win->height;
      pthread_mutex_unlock(&win->mu);
      if (ww > 0 && ww < read_w) read_w = ww;
      if (wh > 0 && wh < read_h) read_h = wh;
    }
    size_t need = (size_t)read_w * (size_t)read_h * 4u;
    EglTlsReadback *rb = (need > 0) ? egl_tls_ensure(need) : NULL;
    if (rb) {
      /* 完整保存并临时重置 READ_FRAMEBUFFER / PIXEL_PACK_BUFFER / PACK_* 状态，
       * 防止 PixiJS / Cocos / Skia 挂着离屏 FBO 或 PBO 时 glReadPixels 读错缓冲或报 GL_INVALID_OPERATION */
      int32_t saved_read_fbo = 0, saved_pbo = 0;
      int32_t saved_align = 4, saved_row_len = 0, saved_skip_px = 0, saved_skip_rows = 0;
      if (p_glGetIntegerv) {
        p_glGetIntegerv(0x8CAAu /* GL_READ_FRAMEBUFFER_BINDING */, &saved_read_fbo);
        p_glGetIntegerv(0x88EDu /* GL_PIXEL_PACK_BUFFER_BINDING */, &saved_pbo);
        p_glGetIntegerv(OHOS_GL_PACK_ALIGNMENT, &saved_align);
        p_glGetIntegerv(0x0D02u /* GL_PACK_ROW_LENGTH */, &saved_row_len);
        p_glGetIntegerv(0x0D04u /* GL_PACK_SKIP_PIXELS */, &saved_skip_px);
        p_glGetIntegerv(0x0D03u /* GL_PACK_SKIP_ROWS */, &saved_skip_rows);
      }
      if (saved_read_fbo != 0 && p_glBindFramebuffer) {
        p_glBindFramebuffer(0x8CA8u /* GL_READ_FRAMEBUFFER */, 0);
      }
      if (saved_pbo != 0 && p_glBindBuffer) {
        p_glBindBuffer(0x88EBu /* GL_PIXEL_PACK_BUFFER */, 0);
      }
      if (p_glPixelStorei) {
        if (saved_align != 4) p_glPixelStorei(OHOS_GL_PACK_ALIGNMENT, 4);
        if (saved_row_len != 0) p_glPixelStorei(0x0D02u, 0);
        if (saved_skip_px != 0) p_glPixelStorei(0x0D04u, 0);
        if (saved_skip_rows != 0) p_glPixelStorei(0x0D03u, 0);
      }

      p_glReadPixels(0, 0, read_w, read_h, OHOS_GL_RGBA, OHOS_GL_UNSIGNED_BYTE, rb->raw);

      if (p_glPixelStorei) {
        if (saved_align != 4) p_glPixelStorei(OHOS_GL_PACK_ALIGNMENT, saved_align);
        if (saved_row_len != 0) p_glPixelStorei(0x0D02u, saved_row_len);
        if (saved_skip_px != 0) p_glPixelStorei(0x0D04u, saved_skip_px);
        if (saved_skip_rows != 0) p_glPixelStorei(0x0D03u, saved_skip_rows);
      }
      if (saved_pbo != 0 && p_glBindBuffer) {
        p_glBindBuffer(0x88EBu /* GL_PIXEL_PACK_BUFFER */, (unsigned int)saved_pbo);
      }
      if (saved_read_fbo != 0 && p_glBindFramebuffer) {
        p_glBindFramebuffer(0x8CA8u /* GL_READ_FRAMEBUFFER */, (unsigned int)saved_read_fbo);
      }

      size_t row_bytes = (size_t)read_w * 4u;
      for (int32_t y = 0; y < read_h; y++) {
        memcpy(rb->flip + (size_t)y * row_bytes, rb->raw + (size_t)(read_h - 1 - y) * row_bytes, row_bytes);
      }
      int64_t ts = monotonic_ns();
      ohos_video_submit_frame(sid, rb->flip, read_w, read_h, ts);
      ni_notify_surface_frame(sid, ts);

      /* 通用保障：若引擎从不解绑 Surface 而连续 SwapBuffers，在帧提交后立即同步重建新尺寸 Pbuffer */
      if (es && win) {
        int32_t ww = 0, wh = 0;
        pthread_mutex_lock(&win->mu);
        ww = win->width;
        wh = win->height;
        pthread_mutex_unlock(&win->mu);
        if (ww > 0 && wh > 0 && (ww != w || wh != h)) {
          void *old_s = NULL, *old_io = NULL, *old_dpy = NULL;
          egl_winsurf_maybe_resize(es, &old_s, &old_io, &old_dpy);
          if (old_s) {
            pthread_mutex_lock(&g_egl_surf_mu);
            void *new_real = egl_unwrap_surf_locked(surf);
            pthread_mutex_unlock(&g_egl_surf_mu);
            void *cur_ctx = p_eglGetCurrentContext ? p_eglGetCurrentContext() : NULL;
            void *cur_read = p_eglGetCurrentSurface ? p_eglGetCurrentSurface(0x305A) : OHOS_EGL_NO_SURFACE;
            void *new_read = (cur_read == old_s) ? new_real : cur_read;
            if (p_eglMakeCurrent && cur_ctx) {
              p_eglMakeCurrent(dpy, new_real, new_read, cur_ctx);
            }
            if (p_eglDestroySurface) p_eglDestroySurface(old_dpy ? old_dpy : dpy, old_s);
#ifdef __APPLE__
            if (old_io) ios_release(old_io);
#endif
          }
        }
      }
      return OHOS_EGL_TRUE;
    }
  }
  return p_eglSwapBuffers ? p_eglSwapBuffers(dpy, real_surf) : OHOS_EGL_TRUE;
}

/* --------------------------------------------------------------------------
 * EGL Surface / Image 扩展通用安全包装：
 *   w_egl_create_window_surface 返回给 ELF 的 EGLSurface 是内部 EglWinSurf* 句柄，
 *   绝不能被 eglGetProcAddress 或直接 PLT 透传给原生 ANGLE（否则 ANGLE 将指针当成
 *   SurfaceID 查表得 NULL 并解引用 [NULL+0xf0] 触发 SIGSEGV，典型如 libpag.so 的
 *   eglPresentationTimeANDROID）。此处统一解包/安全处理所有接受 EGLSurface 的扩展。
 * -------------------------------------------------------------------------- */
static unsigned int w_egl_presentation_time_android(void *dpy, void *surf, int64_t time_ns) {
  (void)time_ns;
  if (!surf || surf == OHOS_EGL_NO_SURFACE) return OHOS_EGL_FALSE;
  /* 离屏包装的 EglWinSurf*（Pbuffer/IOSurface）直接按成功返回，避免传入 ANGLE 触发空指针或 EGL_BAD_SURFACE */
  if (egl_as_winsurf(surf) != NULL) return OHOS_EGL_TRUE;
  if (ensure_angle() && p_eglPresentationTimeANDROID) {
    return p_eglPresentationTimeANDROID(dpy, surf, time_ns);
  }
  return OHOS_EGL_TRUE;
}

static unsigned int w_egl_swap_buffers_with_damage(void *dpy, void *surf,
                                                   const int32_t *rects, int32_t n_rects) {
  (void)rects;
  (void)n_rects;
  return w_egl_swap_buffers(dpy, surf);
}

static unsigned int w_egl_set_damage_region_khr(void *dpy, void *surf,
                                                int32_t *rects, int32_t n_rects) {
  if (!surf || surf == OHOS_EGL_NO_SURFACE) return OHOS_EGL_FALSE;
  if (egl_as_winsurf(surf) != NULL) return OHOS_EGL_TRUE;
  if (ensure_angle() && p_eglSetDamageRegionKHR) {
    return p_eglSetDamageRegionKHR(dpy, surf, rects, n_rects);
  }
  return OHOS_EGL_TRUE;
}

static void *w_egl_create_platform_window_surface(void *dpy, void *config,
                                                  void *native_win, const intptr_t *attribs) {
  (void)attribs;
  return w_egl_create_window_surface(dpy, config, native_win, NULL);
}

static unsigned int w_egl_query_surface64_khr(void *dpy, void *surf, int32_t attr, intptr_t *val) {
  int32_t v32 = 0;
  unsigned int ok = w_egl_query_surface(dpy, surf, attr, &v32);
  if (ok && val) *val = (intptr_t)v32;
  return ok;
}

static unsigned int w_egl_prepare_swap_buffers_angle(void *dpy, void *surf) {
  (void)dpy;
  if (!surf || surf == OHOS_EGL_NO_SURFACE) return OHOS_EGL_FALSE;
  return OHOS_EGL_TRUE;
}

static unsigned int w_egl_post_sub_buffer_nv(void *dpy, void *surf,
                                             int32_t x, int32_t y, int32_t w, int32_t h) {
  (void)x; (void)y; (void)w; (void)h;
  return w_egl_swap_buffers(dpy, surf);
}

static unsigned int w_egl_copy_buffers(void *dpy, void *surf, void *target) {
  (void)dpy; (void)surf; (void)target;
  return OHOS_EGL_FALSE;
}

static unsigned int w_egl_lock_surface_khr(void *dpy, void *surf, const int32_t *attribs) {
  (void)dpy; (void)surf; (void)attribs;
  return OHOS_EGL_FALSE;
}

static unsigned int w_egl_unlock_surface_khr(void *dpy, void *surf) {
  (void)dpy; (void)surf;
  return OHOS_EGL_TRUE;
}

static unsigned int w_egl_compositor_timing_supported_android(void *dpy, void *surf, int32_t name) {
  (void)dpy; (void)surf; (void)name;
  return OHOS_EGL_FALSE;
}

static unsigned int w_egl_get_compositor_timing_android(void *dpy, void *surf, int32_t num,
                                                        const int32_t *names, int64_t *values) {
  (void)dpy; (void)surf; (void)num; (void)names; (void)values;
  return OHOS_EGL_FALSE;
}

static unsigned int w_egl_get_next_frame_id_android(void *dpy, void *surf, uint64_t *frame_id) {
  (void)dpy; (void)surf;
  if (frame_id) *frame_id = 0;
  return OHOS_EGL_FALSE;
}

static unsigned int w_egl_frame_timestamp_supported_android(void *dpy, void *surf, int32_t ts) {
  (void)dpy; (void)surf; (void)ts;
  return OHOS_EGL_FALSE;
}

static unsigned int w_egl_get_frame_timestamps_android(void *dpy, void *surf, uint64_t frame_id,
                                                       int32_t num, const int32_t *timestamps,
                                                       int64_t *values) {
  (void)dpy; (void)surf; (void)frame_id; (void)num; (void)timestamps; (void)values;
  return OHOS_EGL_FALSE;
}

static unsigned int w_egl_get_msc_rate_angle(void *dpy, void *surf, int32_t *num, int32_t *den) {
  (void)dpy; (void)surf;
  if (num) *num = 60;
  if (den) *den = 1;
  return OHOS_EGL_TRUE;
}

static unsigned int w_egl_get_sync_values_chromium(void *dpy, void *surf,
                                                   uint64_t *ust, uint64_t *msc, uint64_t *sbc) {
  (void)dpy; (void)surf;
  if (ust) *ust = (uint64_t)(monotonic_ns() / 1000LL);
  if (msc) *msc = 0;
  if (sbc) *sbc = 0;
  return OHOS_EGL_TRUE;
}

static void *w_egl_get_proc_address(const char *proc);

/* 单一共享 EGL/GLES 拦截表：供 ohos_media_gl_lookup 与 w_egl_get_proc_address 共用，杜绝双表漂移 */
static void *egl_gl_lookup_wrapped(const char *name) {
  if (!name) return NULL;
  static const struct {
    const char *name;
    void *addr;
  } k_wrapped[] = {
      {"eglGetDisplay", (void *)w_egl_get_display},
      {"eglInitialize", (void *)w_egl_initialize},
      {"eglTerminate", (void *)w_egl_terminate},
      {"eglChooseConfig", (void *)w_egl_choose_config},
      {"eglCreateContext", (void *)w_egl_create_context},
      {"eglDestroyContext", (void *)w_egl_destroy_context},
      {"eglMakeCurrent", (void *)w_egl_make_current},
      {"eglCreateWindowSurface", (void *)w_egl_create_window_surface},
      {"eglCreatePlatformWindowSurface", (void *)w_egl_create_platform_window_surface},
      {"eglCreatePlatformWindowSurfaceEXT", (void *)w_egl_create_platform_window_surface},
      {"eglDestroySurface", (void *)w_egl_destroy_surface},
      {"eglQuerySurface", (void *)w_egl_query_surface},
      {"eglQuerySurface64KHR", (void *)w_egl_query_surface64_khr},
      {"eglSurfaceAttrib", (void *)w_egl_surface_attrib},
      {"eglGetCurrentSurface", (void *)w_egl_get_current_surface},
      {"eglBindTexImage", (void *)w_egl_bind_tex_image},
      {"eglReleaseTexImage", (void *)w_egl_release_tex_image},
      {"eglSwapBuffers", (void *)w_egl_swap_buffers},
      {"eglSwapBuffersWithDamageKHR", (void *)w_egl_swap_buffers_with_damage},
      {"eglSwapBuffersWithDamageEXT", (void *)w_egl_swap_buffers_with_damage},
      {"eglSetDamageRegionKHR", (void *)w_egl_set_damage_region_khr},
      {"eglPresentationTimeANDROID", (void *)w_egl_presentation_time_android},
      {"eglPrepareSwapBuffersANGLE", (void *)w_egl_prepare_swap_buffers_angle},
      {"eglPostSubBufferNV", (void *)w_egl_post_sub_buffer_nv},
      {"eglCopyBuffers", (void *)w_egl_copy_buffers},
      {"eglLockSurfaceKHR", (void *)w_egl_lock_surface_khr},
      {"eglUnlockSurfaceKHR", (void *)w_egl_unlock_surface_khr},
      {"eglGetCompositorTimingSupportedANDROID", (void *)w_egl_compositor_timing_supported_android},
      {"eglGetCompositorTimingANDROID", (void *)w_egl_get_compositor_timing_android},
      {"eglGetNextFrameIdANDROID", (void *)w_egl_get_next_frame_id_android},
      {"eglGetFrameTimestampSupportedANDROID", (void *)w_egl_frame_timestamp_supported_android},
      {"eglGetFrameTimestampsANDROID", (void *)w_egl_get_frame_timestamps_android},
      {"eglGetMscRateANGLE", (void *)w_egl_get_msc_rate_angle},
      {"eglGetSyncValuesCHROMIUM", (void *)w_egl_get_sync_values_chromium},
      {"eglGetProcAddress", (void *)w_egl_get_proc_address},
      {"eglCreateImage", (void *)w_egl_create_image},
      {"eglDestroyImage", (void *)w_egl_destroy_image_khr},
      {"eglCreateImageKHR", (void *)w_egl_create_image_khr},
      {"eglDestroyImageKHR", (void *)w_egl_destroy_image_khr},
      {"glEGLImageTargetTexture2DOES", (void *)w_gl_egl_image_target_tex_2d_oes},
      {"eglDupNativeFenceFDANDROID", (void *)w_egl_dup_native_fence_fd_android},
      {"glClear", (void *)w_gl_clear},
      {"glDrawArrays", (void *)w_gl_draw_arrays},
      {"glDrawElements", (void *)w_gl_draw_elements},
      {"glFinish", (void *)w_gl_finish},
      {"glFlush", (void *)w_gl_flush},
      {"glTexImage2D", (void *)w_gl_tex_image_2d},
      {"glTexSubImage2D", (void *)w_gl_tex_sub_image_2d},
      {"glReadPixels", (void *)w_gl_read_pixels},
      {"glBindTexture", (void *)w_gl_bind_texture},
      {"glTexParameteri", (void *)w_gl_tex_parameteri},
      {"glTexParameterf", (void *)w_gl_tex_parameterf},
      {"glTexParameteriv", (void *)w_gl_tex_parameteriv},
      {"glTexParameterfv", (void *)w_gl_tex_parameterfv},
      {"glShaderSource", (void *)w_gl_shader_source},
      {"glGetString", (void *)w_gl_get_string},
      {"glGetStringi", (void *)w_gl_get_stringi},
      {"glGetIntegerv", (void *)w_gl_get_integerv},
  };
  for (size_t i = 0; i < sizeof k_wrapped / sizeof k_wrapped[0]; i++) {
    if (!strcmp(k_wrapped[i].name, name)) return k_wrapped[i].addr;
  }
  return NULL;
}

static void *w_egl_get_proc_address(const char *proc) {
  if (!proc) return NULL;
  void *wrapped = egl_gl_lookup_wrapped(proc);
  if (wrapped) return wrapped;
  if (!ensure_angle()) return NULL;
  void *p = p_eglGetProcAddress ? p_eglGetProcAddress(proc) : NULL;
  if (!p && g_gles_lib) p = dlsym(g_gles_lib, proc);
  if (!p && g_egl_lib) p = dlsym(g_egl_lib, proc);
  return p;
}

/* ==========================================================================
 * 4. 真实 OHAudio (OH_AudioStreamBuilder_* / OH_AudioRenderer_*) 音频时钟驱动引擎
 *    按真实采样率定时拉取 OnWriteData 并精确推进 framesWritten 与 CLOCK_MONOTONIC 时间戳，
 *    确保 libttplayer / libuniplayer / libAemonPlayer 音画主时钟顺滑推进、视频不停首帧！
 * ========================================================================== */
enum {
  OHOS_AUDIO_OK = 0,
  OHOS_AUDIO_ERR_INVALID = 1,
  OHOS_AUDIO_STATE_PREPARED = 1,
  OHOS_AUDIO_STATE_RUNNING = 2,
  OHOS_AUDIO_STATE_STOPPED = 3,
  OHOS_AUDIO_STATE_RELEASED = 4,
  OHOS_AUDIO_STATE_PAUSED = 5,
};

typedef struct {
  int32_t (*on_write_data)(void *renderer, void *user_data, void *buffer, int32_t length);
  int32_t (*on_stream_event)(void *renderer, void *user_data, int32_t event);
  int32_t (*on_interrupt)(void *renderer, void *user_data, int32_t force_type, int32_t hint);
  int32_t (*on_error)(void *renderer, void *user_data, int32_t error);
} OhosAudioRendererCallbacks;

typedef int32_t (*OhosAudioWriteDataCb)(void *renderer, void *user_data, void *buffer, int32_t length);

typedef struct {
  int32_t stream_type;
  int32_t sample_rate;
  int32_t channel_count;
  int32_t sample_format; /* 0:U8, 1:S16LE, 2:S24LE, 3:S32LE, 4:F32LE */
  int32_t encoding_type;
  int32_t latency_mode;
  int32_t frame_size;
  int32_t usage;
  OhosAudioRendererCallbacks cb;
  void *cb_user;
  OhosAudioWriteDataCb write_cb;
  void *write_cb_user;
} OhosAudioBuilder;

typedef struct {
  OhosAudioBuilder cfg;
  pthread_mutex_t mu;
  pthread_cond_t cv;
  pthread_t thread;
  int thread_started;
  int stop_thread;
  _Atomic int state;
  _Atomic int64_t frames_written;
  _Atomic int64_t last_ts_ns;
  float volume;
  float speed;
} OhosAudioRenderer;

static int audio_bytes_per_sample(int fmt) {
  switch (fmt) {
    case 0: return 1;
    case 2: return 3;
    case 3: case 4: return 4;
    default: return 2; /* S16LE */
  }
}

static void *audio_clock_thread_main(void *arg) {
  OhosAudioRenderer *r = (OhosAudioRenderer *)arg;
  int sr = r->cfg.sample_rate > 0 ? r->cfg.sample_rate : 48000;
  int ch = r->cfg.channel_count > 0 ? r->cfg.channel_count : 2;
  int bps = audio_bytes_per_sample(r->cfg.sample_format);
  int frame_bytes = ch * bps;
  int chunk_frames = r->cfg.frame_size > 0 ? r->cfg.frame_size : (sr / 50); /* 默认 20ms */
  if (chunk_frames < 128) chunk_frames = 128;
  if (chunk_frames > sr / 5) chunk_frames = sr / 5;
  int32_t chunk_bytes = chunk_frames * frame_bytes;
  uint8_t *pcm = (uint8_t *)calloc(1, (size_t)chunk_bytes);
  if (!pcm) return NULL;

  int64_t next_tick = monotonic_ns();
  for (;;) {
    pthread_mutex_lock(&r->mu);
    while (!r->stop_thread && atomic_load(&r->state) != OHOS_AUDIO_STATE_RUNNING) {
      pthread_cond_wait(&r->cv, &r->mu);
      next_tick = monotonic_ns();
    }
    int done = r->stop_thread;
    float spd = r->speed > 0.1f ? r->speed : 1.0f;
    pthread_mutex_unlock(&r->mu);
    if (done) break;

    memset(pcm, 0, (size_t)chunk_bytes);
    if (r->cfg.write_cb) {
      (void)r->cfg.write_cb(r, r->cfg.write_cb_user, pcm, chunk_bytes);
    } else if (r->cfg.cb.on_write_data) {
      (void)r->cfg.cb.on_write_data(r, r->cfg.cb_user, pcm, chunk_bytes);
    }
    int64_t now = monotonic_ns();
    atomic_fetch_add(&r->frames_written, (int64_t)chunk_frames);
    atomic_store(&r->last_ts_ns, now);

    int64_t step_ns = (int64_t)((double)chunk_frames * 1e9 / ((double)sr * (double)spd));
    next_tick += step_ns;
    int64_t sleep_ns = next_tick - monotonic_ns();
    if (sleep_ns > 0) {
      if (sleep_ns > 100000000LL) sleep_ns = 100000000LL;
      struct timespec ts = {sleep_ns / 1000000000LL, sleep_ns % 1000000000LL};
      nanosleep(&ts, NULL);
    } else if (sleep_ns < -200000000LL) {
      next_tick = monotonic_ns();
    }
  }
  free(pcm);
  return NULL;
}

static int32_t s_asb_create(OhosAudioBuilder **out, int32_t type) {
  if (!out) return OHOS_AUDIO_ERR_INVALID;
  OhosAudioBuilder *b = (OhosAudioBuilder *)calloc(1, sizeof *b);
  if (!b) return OHOS_AUDIO_ERR_INVALID;
  b->stream_type = type;
  b->sample_rate = 48000;
  b->channel_count = 2;
  b->sample_format = 1; /* S16LE */
  b->frame_size = 960;
  *out = b;
  return OHOS_AUDIO_OK;
}
static int32_t s_asb_destroy(OhosAudioBuilder *b) { free(b); return OHOS_AUDIO_OK; }
static int32_t s_asb_set_sr(OhosAudioBuilder *b, int32_t sr) { if (b && sr > 0) b->sample_rate = sr; return OHOS_AUDIO_OK; }
static int32_t s_asb_set_ch(OhosAudioBuilder *b, int32_t ch) { if (b && ch > 0) b->channel_count = ch; return OHOS_AUDIO_OK; }
static int32_t s_asb_set_fmt(OhosAudioBuilder *b, int32_t fmt) { if (b) b->sample_format = fmt; return OHOS_AUDIO_OK; }
static int32_t s_asb_set_enc(OhosAudioBuilder *b, int32_t enc) { if (b) b->encoding_type = enc; return OHOS_AUDIO_OK; }
static int32_t s_asb_set_lat(OhosAudioBuilder *b, int32_t lat) { if (b) b->latency_mode = lat; return OHOS_AUDIO_OK; }
static int32_t s_asb_set_rinfo(OhosAudioBuilder *b, int32_t usage) { if (b) b->usage = usage; return OHOS_AUDIO_OK; }
static int32_t s_asb_set_fsz(OhosAudioBuilder *b, int32_t fsz) { if (b && fsz > 0) b->frame_size = fsz; return OHOS_AUDIO_OK; }
static int32_t s_asb_set_rcb(OhosAudioBuilder *b, OhosAudioRendererCallbacks cb, void *user) {
  if (b) { b->cb = cb; b->cb_user = user; }
  return OHOS_AUDIO_OK;
}
static int32_t s_asb_set_wcb(OhosAudioBuilder *b, OhosAudioWriteDataCb cb, void *user) {
  if (b) { b->write_cb = cb; b->write_cb_user = user; }
  return OHOS_AUDIO_OK;
}
static int32_t s_asb_gen_renderer(OhosAudioBuilder *b, OhosAudioRenderer **out) {
  if (!b || !out) return OHOS_AUDIO_ERR_INVALID;
  OhosAudioRenderer *r = (OhosAudioRenderer *)calloc(1, sizeof *r);
  if (!r) return OHOS_AUDIO_ERR_INVALID;
  r->cfg = *b;
  pthread_mutex_init(&r->mu, NULL);
  pthread_cond_init(&r->cv, NULL);
  atomic_init(&r->state, OHOS_AUDIO_STATE_PREPARED);
  atomic_init(&r->frames_written, 0);
  atomic_init(&r->last_ts_ns, monotonic_ns());
  r->volume = 1.0f;
  r->speed = 1.0f;
  *out = r;
  return OHOS_AUDIO_OK;
}
static int32_t s_ar_start(OhosAudioRenderer *r) {
  if (!r) return OHOS_AUDIO_ERR_INVALID;
  pthread_mutex_lock(&r->mu);
  atomic_store(&r->state, OHOS_AUDIO_STATE_RUNNING);
  atomic_store(&r->last_ts_ns, monotonic_ns());
  if (!r->thread_started) {
    if (pthread_create(&r->thread, NULL, audio_clock_thread_main, r) == 0) {
      r->thread_started = 1;
    }
  }
  pthread_cond_signal(&r->cv);
  pthread_mutex_unlock(&r->mu);
  return OHOS_AUDIO_OK;
}
static int32_t s_ar_pause(OhosAudioRenderer *r) {
  if (!r) return OHOS_AUDIO_ERR_INVALID;
  pthread_mutex_lock(&r->mu);
  atomic_store(&r->state, OHOS_AUDIO_STATE_PAUSED);
  pthread_mutex_unlock(&r->mu);
  return OHOS_AUDIO_OK;
}
static int32_t s_ar_stop(OhosAudioRenderer *r) {
  if (!r) return OHOS_AUDIO_ERR_INVALID;
  pthread_mutex_lock(&r->mu);
  atomic_store(&r->state, OHOS_AUDIO_STATE_STOPPED);
  pthread_mutex_unlock(&r->mu);
  return OHOS_AUDIO_OK;
}
static int32_t s_ar_flush(OhosAudioRenderer *r) {
  if (!r) return OHOS_AUDIO_ERR_INVALID;
  atomic_store(&r->frames_written, 0);
  atomic_store(&r->last_ts_ns, monotonic_ns());
  return OHOS_AUDIO_OK;
}
static int32_t s_ar_release(OhosAudioRenderer *r) {
  if (!r) return OHOS_AUDIO_OK;
  pthread_mutex_lock(&r->mu);
  r->stop_thread = 1;
  atomic_store(&r->state, OHOS_AUDIO_STATE_RELEASED);
  pthread_cond_broadcast(&r->cv);
  int started = r->thread_started;
  pthread_mutex_unlock(&r->mu);
  if (started) pthread_join(r->thread, NULL);
  pthread_cond_destroy(&r->cv);
  pthread_mutex_destroy(&r->mu);
  free(r);
  return OHOS_AUDIO_OK;
}
static int32_t s_ar_get_state(OhosAudioRenderer *r, int32_t *st) {
  if (st) *st = r ? atomic_load(&r->state) : OHOS_AUDIO_STATE_RELEASED;
  return OHOS_AUDIO_OK;
}
static int32_t s_ar_get_sr(OhosAudioRenderer *r, int32_t *sr) {
  if (sr) *sr = r ? r->cfg.sample_rate : 48000;
  return OHOS_AUDIO_OK;
}
static int32_t s_ar_get_ch(OhosAudioRenderer *r, int32_t *ch) {
  if (ch) *ch = r ? r->cfg.channel_count : 2;
  return OHOS_AUDIO_OK;
}
static int32_t s_ar_get_fmt(OhosAudioRenderer *r, int32_t *fmt) {
  if (fmt) *fmt = r ? r->cfg.sample_format : 1;
  return OHOS_AUDIO_OK;
}
static int32_t s_ar_get_fsz(OhosAudioRenderer *r, int32_t *fsz) {
  if (fsz) *fsz = r ? r->cfg.frame_size : 960;
  return OHOS_AUDIO_OK;
}
static int32_t s_ar_get_frames(OhosAudioRenderer *r, int64_t *frames) {
  if (frames) *frames = r ? atomic_load(&r->frames_written) : 0;
  return OHOS_AUDIO_OK;
}
static int32_t s_ar_get_ts(OhosAudioRenderer *r, int32_t clock_id, int64_t *pos, int64_t *ts) {
  (void)clock_id;
  if (!r) return OHOS_AUDIO_ERR_INVALID;
  if (pos) *pos = atomic_load(&r->frames_written);
  if (ts) *ts = atomic_load(&r->last_ts_ns);
  return OHOS_AUDIO_OK;
}
static int32_t s_ar_set_vol(OhosAudioRenderer *r, float v) { if (r) r->volume = v; return OHOS_AUDIO_OK; }
static int32_t s_ar_get_vol(OhosAudioRenderer *r, float *v) { if (v) *v = r ? r->volume : 1.0f; return OHOS_AUDIO_OK; }
static int32_t s_ar_set_spd(OhosAudioRenderer *r, float s) { if (r && s > 0.0f) r->speed = s; return OHOS_AUDIO_OK; }
static int32_t s_ar_get_spd(OhosAudioRenderer *r, float *s) { if (s) *s = r ? r->speed : 1.0f; return OHOS_AUDIO_OK; }
static int32_t s_ar_get_stream_id(OhosAudioRenderer *r, uint32_t *id_out) {
  (void)r;
  if (id_out) *id_out = 1u;
  return OHOS_AUDIO_OK;
}
static int32_t s_asb_set_dev_change_cb(void *b, void *cb, void *ud) {
  (void)b; (void)cb; (void)ud;
  return OHOS_AUDIO_OK;
}

/* ==========================================================================
 * 5. OH_AVPlayer_* 状态机与回调管理（覆盖 libThumbPlayer.so / libuniplayer.so / libttplayer.so）
 * ========================================================================== */
typedef void (*OhosAvpOnInfoFn)(void *player, int32_t type, int32_t extra);
typedef void (*OhosAvpOnErrorFn)(void *player, int32_t err_code, const char *err_msg);
typedef void (*OhosAvpOnInfoExFn)(void *player, int32_t type, void *info_body, void *user_data);
typedef void (*OhosAvpOnErrorExFn)(void *player, int32_t err_code, const char *err_msg, void *user_data);

typedef struct {
  OhosAvpOnInfoFn onInfo;
  OhosAvpOnErrorFn onError;
} OhosAvpCallback;

typedef struct {
  int32_t state; /* 0:IDLE, 1:INITIALIZED, 2:PREPARED, 3:PLAYING, 4:PAUSED, 5:STOPPED, 6:COMPLETED, 7:RELEASED */
  int32_t current_ms;
  int32_t duration_ms;
  int32_t video_w;
  int32_t video_h;
  int32_t fd;
  int64_t fd_offset;
  int64_t fd_size;
  int32_t selected_track[4];
  uint32_t bitrate;
  int looping;
  float volume;
  int speed;
  OhosNativeWindow *surface;
  OhosAvpCallback legacy_cb;
  OhosAvpOnInfoExFn info_cb;
  void *info_user;
  OhosAvpOnErrorExFn error_cb;
  void *error_user;
} OhosAvPlayer;

static void avp_notify_state(OhosAvPlayer *p, int32_t new_state) {
  if (!p) return;
  p->state = new_state;
  if (p->legacy_cb.onInfo) {
    /* AV_INFO_TYPE_STATE_CHANGE = 0 */
    p->legacy_cb.onInfo(p, 0, new_state);
  }
}

static OhosAvPlayer *s_avp_create(void) {
  OhosAvPlayer *p = (OhosAvPlayer *)calloc(1, sizeof *p);
  if (p) {
    p->volume = 1.0f;
    p->speed = 1; /* AV_SPEED_FORWARD_1_00_X */
    p->fd = -1;
    for (int i = 0; i < 4; i++) p->selected_track[i] = -1;
  }
  return p;
}
static int32_t s_avp_release(OhosAvPlayer *p) {
  if (p) {
    p->state = 7;
    free(p);
  }
  return 0;
}
static int32_t s_avp_set_url(OhosAvPlayer *p, const char *url) {
  (void)url;
  if (!p) return 3;
  avp_notify_state(p, 1);
  return 0;
}
static int32_t s_avp_set_fd(OhosAvPlayer *p, int32_t fd, int64_t offset, int64_t size) {
  if (!p || fd < 0) return 3;
  p->fd = fd;
  p->fd_offset = offset;
  p->fd_size = size;
  avp_notify_state(p, 1);
  return 0;
}
static int32_t s_avp_set_surface(OhosAvPlayer *p, OhosNativeWindow *w) {
  if (!p) return 3;
  p->surface = w;
  if (w && ((uintptr_t)w > 0x10000ULL) && w->magic == OHOS_NW_MAGIC) {
    pthread_mutex_lock(&w->mu);
    if (w->width > 0) p->video_w = w->width;
    if (w->height > 0) p->video_h = w->height;
    pthread_mutex_unlock(&w->mu);
  }
  return 0;
}
static int32_t s_avp_prepare(OhosAvPlayer *p) {
  if (!p) return 3;
  avp_notify_state(p, 2);
  return 0;
}
static int32_t s_avp_play(OhosAvPlayer *p) {
  if (!p) return 3;
  avp_notify_state(p, 3);
  return 0;
}
static int32_t s_avp_pause(OhosAvPlayer *p) {
  if (!p) return 3;
  avp_notify_state(p, 4);
  return 0;
}
static int32_t s_avp_stop(OhosAvPlayer *p) {
  if (!p) return 3;
  avp_notify_state(p, 5);
  return 0;
}
static int32_t s_avp_reset(OhosAvPlayer *p) {
  if (!p) return 3;
  p->current_ms = 0;
  p->duration_ms = 0;
  p->fd = -1;
  avp_notify_state(p, 0);
  return 0;
}
static int32_t s_avp_get_state(OhosAvPlayer *p, int32_t *st) { if (st) *st = p ? p->state : 0; return 0; }
static int32_t s_avp_get_time(OhosAvPlayer *p, int32_t *ms) { if (ms) *ms = p ? p->current_ms : 0; return 0; }
static int32_t s_avp_get_duration(OhosAvPlayer *p, int32_t *ms) { if (ms) *ms = p ? p->duration_ms : 0; return 0; }
static int32_t s_avp_seek(OhosAvPlayer *p, int32_t ms, int mode) { (void)mode; if (p) p->current_ms = ms; return 0; }
static int32_t s_avp_set_loop(OhosAvPlayer *p, bool loop) { if (p) p->looping = loop ? 1 : 0; return 0; }
static bool s_avp_is_looping(OhosAvPlayer *p) { return p ? (p->looping != 0) : false; }
static bool s_avp_is_playing(OhosAvPlayer *p) { return p ? (p->state == 3) : false; }
static int32_t s_avp_set_vol(OhosAvPlayer *p, float l, float r) { (void)r; if (p) p->volume = l; return 0; }
static int32_t s_avp_set_spd(OhosAvPlayer *p, int spd) { if (p) p->speed = spd; return 0; }
static int32_t s_avp_get_spd(OhosAvPlayer *p, int *spd) { if (spd) *spd = p ? p->speed : 1; return 0; }
static int32_t s_avp_get_video_w(OhosAvPlayer *p, int32_t *w) {
  if (!w) return 3;
  int32_t vw = p ? p->video_w : 0;
  if (vw <= 0 && p && p->surface && ((uintptr_t)p->surface > 0x10000ULL) &&
      p->surface->magic == OHOS_NW_MAGIC) {
    pthread_mutex_lock(&p->surface->mu);
    vw = p->surface->width;
    pthread_mutex_unlock(&p->surface->mu);
  }
  *w = vw;
  return 0;
}
static int32_t s_avp_get_video_h(OhosAvPlayer *p, int32_t *h) {
  if (!h) return 3;
  int32_t vh = p ? p->video_h : 0;
  if (vh <= 0 && p && p->surface && ((uintptr_t)p->surface > 0x10000ULL) &&
      p->surface->magic == OHOS_NW_MAGIC) {
    pthread_mutex_lock(&p->surface->mu);
    vh = p->surface->height;
    pthread_mutex_unlock(&p->surface->mu);
  }
  *h = vh;
  return 0;
}
static int32_t s_avp_set_player_cb(OhosAvPlayer *p, OhosAvpCallback cb) {
  if (!p) return 3;
  p->legacy_cb = cb;
  return 0;
}
static int32_t s_avp_set_info_cb(OhosAvPlayer *p, OhosAvpOnInfoExFn cb, void *user) {
  if (!p) return 3;
  p->info_cb = cb;
  p->info_user = user;
  return 0;
}
static int32_t s_avp_set_error_cb(OhosAvPlayer *p, OhosAvpOnErrorExFn cb, void *user) {
  if (!p) return 3;
  p->error_cb = cb;
  p->error_user = user;
  return 0;
}
static int32_t s_avp_select_track(OhosAvPlayer *p, int32_t idx) {
  if (!p) return 3;
  p->selected_track[0] = idx;
  return 0;
}
static int32_t s_avp_deselect_track(OhosAvPlayer *p, int32_t idx) {
  if (!p) return 3;
  for (int i = 0; i < 4; i++) {
    if (p->selected_track[i] == idx) p->selected_track[i] = -1;
  }
  return 0;
}
static int32_t s_avp_get_current_track(OhosAvPlayer *p, int32_t track_type, int32_t *idx) {
  if (!idx) return 3;
  if (!p) { *idx = -1; return 3; }
  int slot = (track_type >= 0 && track_type < 4) ? track_type : 0;
  *idx = p->selected_track[slot];
  return 0;
}
static int32_t s_avp_select_bitrate(OhosAvPlayer *p, uint32_t bitrate) {
  if (!p) return 3;
  p->bitrate = bitrate;
  return 0;
}
static int32_t s_avp_noop(void) { return 0; }

/* ==========================================================================
 * 6. 统一查找入口（优先于 ohos_ndk_stubs_lookup，提供全真 NativeWindow/ANGLE/Audio/AVPlayer）
 * ========================================================================== */
typedef struct {
  const char *name;
  void *addr;
} MediaGlEntry;

void *ohos_media_gl_lookup(const char *name) {
  if (!name) return NULL;

  static const MediaGlEntry tbl[] = {
      /* OH_NativeWindow_* */
      {"OH_NativeWindow_CreateNativeWindowFromSurfaceId", (void *)s_nw_create_from_surface_id},
      {"OH_NativeWindow_DestroyNativeWindow", (void *)s_nw_destroy},
      {"OH_NativeWindow_CreateNativeWindowBufferFromNativeBuffer", (void *)s_nw_create_buf_from_nb},
      {"OH_NativeWindow_DestroyNativeWindowBuffer", (void *)s_nw_destroy_buf},
      {"OH_NativeWindow_NativeObjectReference", (void *)s_nw_obj_ref},
      {"OH_NativeWindow_NativeObjectUnreference", (void *)s_nw_obj_unref},
      {"OH_NativeWindow_NativeWindowHandleOpt", (void *)s_nw_handle_opt},
      {"OH_NativeWindow_NativeWindowRequestBuffer", (void *)s_nw_request_buffer},
      {"OH_NativeWindow_GetBufferHandleFromNative", (void *)s_nw_get_buffer_handle},
      {"OH_NativeWindow_NativeWindowFlushBuffer", (void *)s_nw_flush_buffer},
      {"OH_NativeWindow_NativeWindowAbortBuffer", (void *)s_nw_abort_buffer},
      {"OH_NativeWindow_NativeWindowSetScalingMode", (void *)s_nw_set_scaling},
      {"OH_NativeWindow_NativeWindowSetScalingModeV2", (void *)s_nw_set_scaling_v2},
      {"OH_NativeWindow_GetSurfaceId", (void *)s_nw_get_surface_id},
      {"OH_NativeWindow_SetColorSpace", (void *)s_nw_set_color_space},
      {"OH_NativeWindow_GetColorSpace", (void *)s_nw_get_color_space},
      {"OH_NativeWindow_GetLastFlushedBufferV2", (void *)s_nw_get_last_flushed},
      {"OH_ConsumerSurface_Create", (void *)s_consumer_surface_create},
      {"OH_ConsumerSurface_SetDefaultSize", (void *)s_consumer_surface_set_default_size},
      {"OH_ConsumerSurface_SetDefaultUsage", (void *)s_consumer_surface_set_default_usage},
      /* OH_NativeBuffer_* */
      {"OH_NativeBuffer_Alloc", (void *)s_nb_alloc},
      {"OH_NativeBuffer_FromNativeWindowBuffer", (void *)s_nb_from_nwb},
      {"OH_NativeBuffer_Reference", (void *)s_nw_obj_ref},
      {"OH_NativeBuffer_Unreference", (void *)s_nw_obj_unref},
      {"OH_NativeBuffer_GetConfig", (void *)s_nb_get_config},
      {"OH_NativeBuffer_Map", (void *)s_nb_map},
      {"OH_NativeBuffer_MapPlanes", (void *)s_nb_map_planes},
      {"OH_NativeBuffer_Unmap", (void *)s_nb_unmap},
      {"OH_NativeBuffer_GetSeqNum", (void *)s_nb_get_seq_num},
      {"OH_NativeBuffer_SetColorSpace", (void *)s_nb_set_color_space},
      /* OH_NativeImage_* */
      {"OH_NativeImage_Create", (void *)s_ni_create},
      {"OH_NativeImage_AttachContext", (void *)s_ni_attach_context},
      {"OH_NativeImage_DetachContext", (void *)s_ni_detach_context},
      {"OH_NativeImage_AcquireNativeWindow", (void *)s_ni_acquire_window},
      {"OH_NativeImage_AcquireNativeWindowBuffer", (void *)s_ni_acquire_nwb},
      {"OH_NativeImage_ReleaseNativeWindowBuffer", (void *)s_ni_release_nwb},
      {"OH_NativeImage_GetSurfaceId", (void *)s_ni_get_surface_id},
      {"OH_NativeImage_GetTransformMatrix", (void *)s_ni_get_transform},
      {"OH_NativeImage_GetTransformMatrixV2", (void *)s_ni_get_transform},
      {"OH_NativeImage_GetTimestamp", (void *)s_ni_get_ts},
      {"OH_NativeImage_UpdateSurfaceImage", (void *)s_ni_update},
      {"OH_NativeImage_SetOnFrameAvailableListener", (void *)s_ni_set_listener},
      {"OH_NativeImage_UnsetOnFrameAvailableListener", (void *)s_ni_unset_listener},
      {"OH_NativeImage_Destroy", (void *)s_ni_destroy},
      /* OH_NativeXComponent_* */
      {"OH_NativeXComponent_GetXComponentId", (void *)s_xc_get_id},
      {"OH_NativeXComponent_GetXComponentSize", (void *)s_xc_get_size},
      {"OH_NativeXComponent_GetXComponentOffset", (void *)s_xc_get_offset},
      {"OH_NativeXComponent_RegisterCallback", (void *)s_xc_register_cb},
      {"OH_NativeXComponent_GetTouchEvent", (void *)s_xc_get_touch_event},
      {"OH_NativeXComponent_RegisterKeyEventCallback", (void *)s_xc_register_key_cb},
      {"OH_NativeXComponent_GetKeyEvent", (void *)s_xc_get_key_event},
      {"OH_NativeXComponent_GetKeyEventAction", (void *)s_xc_get_key_action},
      {"OH_NativeXComponent_GetKeyEventCode", (void *)s_xc_get_key_code},
      {"OH_NativeXComponent_GetKeyEventSourceType", (void *)s_xc_get_key_source},
      {"OH_NativeXComponent_GetKeyEventDeviceId", (void *)s_xc_get_key_devid},
      {"OH_NativeXComponent_GetKeyEventTimestamp", (void *)s_xc_get_key_ts},
      {"OH_NativeXComponent_RegisterSurfaceShowCallback", (void *)s_xc_register_surface_show_cb},
      {"OH_NativeXComponent_RegisterSurfaceHideCallback", (void *)s_xc_register_surface_hide_cb},
      {"OH_NativeXComponent_RegisterFocusEventCallback", (void *)s_xc_register_focus_cb},
      {"OH_NativeXComponent_RegisterBlurEventCallback", (void *)s_xc_register_blur_cb},
      {"OH_NativeXComponent_RegisterMouseEventCallback", (void *)s_xc_noop},
      {"OH_NativeXComponent_GetMouseEvent", (void *)s_xc_noop},
      {"OH_NativeXComponent_RegisterUIInputEventCallback", (void *)s_xc_noop},
      {"OH_NativeXComponent_SetExpectedFrameRateRange", (void *)s_xc_noop},
      {"OH_NativeXComponent_RegisterOnFrameCallback", (void *)s_xc_noop},
      {"OH_NativeXComponent_UnregisterOnFrameCallback", (void *)s_xc_noop},
      {"OH_ArkUI_XComponent_GetNativeWindow", (void *)s_arkui_xc_get_native_window},
      /* OHAudio (libohaudio.so) 真实时钟驱动 */
      {"OH_AudioStreamBuilder_Create", (void *)s_asb_create},
      {"OH_AudioStreamBuilder_Destroy", (void *)s_asb_destroy},
      {"OH_AudioStreamBuilder_SetSamplingRate", (void *)s_asb_set_sr},
      {"OH_AudioStreamBuilder_SetChannelCount", (void *)s_asb_set_ch},
      {"OH_AudioStreamBuilder_SetSampleFormat", (void *)s_asb_set_fmt},
      {"OH_AudioStreamBuilder_SetEncodingType", (void *)s_asb_set_enc},
      {"OH_AudioStreamBuilder_SetLatencyMode", (void *)s_asb_set_lat},
      {"OH_AudioStreamBuilder_SetRendererInfo", (void *)s_asb_set_rinfo},
      {"OH_AudioStreamBuilder_SetFrameSizeInCallback", (void *)s_asb_set_fsz},
      {"OH_AudioStreamBuilder_SetRendererCallback", (void *)s_asb_set_rcb},
      {"OH_AudioStreamBuilder_SetRendererWriteDataCallback", (void *)s_asb_set_wcb},
      {"OH_AudioStreamBuilder_SetRendererWriteDataCallbackAdvanced", (void *)s_asb_set_wcb},
      {"OH_AudioStreamBuilder_SetRendererOutputDeviceChangeCallback", (void *)s_asb_set_dev_change_cb},
      {"OH_AudioStreamBuilder_GenerateRenderer", (void *)s_asb_gen_renderer},
      {"OH_AudioRenderer_Start", (void *)s_ar_start},
      {"OH_AudioRenderer_Pause", (void *)s_ar_pause},
      {"OH_AudioRenderer_Stop", (void *)s_ar_stop},
      {"OH_AudioRenderer_Flush", (void *)s_ar_flush},
      {"OH_AudioRenderer_Release", (void *)s_ar_release},
      {"OH_AudioRenderer_GetCurrentState", (void *)s_ar_get_state},
      {"OH_AudioRenderer_GetSamplingRate", (void *)s_ar_get_sr},
      {"OH_AudioRenderer_GetChannelCount", (void *)s_ar_get_ch},
      {"OH_AudioRenderer_GetSampleFormat", (void *)s_ar_get_fmt},
      {"OH_AudioRenderer_GetFrameSizeInCallback", (void *)s_ar_get_fsz},
      {"OH_AudioRenderer_GetFramesWritten", (void *)s_ar_get_frames},
      {"OH_AudioRenderer_GetTimestamp", (void *)s_ar_get_ts},
      {"OH_AudioRenderer_SetVolume", (void *)s_ar_set_vol},
      {"OH_AudioRenderer_GetVolume", (void *)s_ar_get_vol},
      {"OH_AudioRenderer_SetSpeed", (void *)s_ar_set_spd},
      {"OH_AudioRenderer_GetSpeed", (void *)s_ar_get_spd},
      {"OH_AudioRenderer_GetStreamId", (void *)s_ar_get_stream_id},
      /* OH_AVPlayer_* */
      {"OH_AVPlayer_Create", (void *)s_avp_create},
      {"OH_AVPlayer_Release", (void *)s_avp_release},
      {"OH_AVPlayer_SetURLSource", (void *)s_avp_set_url},
      {"OH_AVPlayer_SetFDSource", (void *)s_avp_set_fd},
      {"OH_AVPlayer_SetVideoSurface", (void *)s_avp_set_surface},
      {"OH_AVPlayer_Prepare", (void *)s_avp_prepare},
      {"OH_AVPlayer_Play", (void *)s_avp_play},
      {"OH_AVPlayer_Pause", (void *)s_avp_pause},
      {"OH_AVPlayer_Stop", (void *)s_avp_stop},
      {"OH_AVPlayer_Reset", (void *)s_avp_reset},
      {"OH_AVPlayer_GetState", (void *)s_avp_get_state},
      {"OH_AVPlayer_GetCurrentTime", (void *)s_avp_get_time},
      {"OH_AVPlayer_GetDuration", (void *)s_avp_get_duration},
      {"OH_AVPlayer_Seek", (void *)s_avp_seek},
      {"OH_AVPlayer_SetLooping", (void *)s_avp_set_loop},
      {"OH_AVPlayer_IsLooping", (void *)s_avp_is_looping},
      {"OH_AVPlayer_IsPlaying", (void *)s_avp_is_playing},
      {"OH_AVPlayer_SetVolume", (void *)s_avp_set_vol},
      {"OH_AVPlayer_SetPlaybackSpeed", (void *)s_avp_set_spd},
      {"OH_AVPlayer_GetPlaybackSpeed", (void *)s_avp_get_spd},
      {"OH_AVPlayer_GetVideoWidth", (void *)s_avp_get_video_w},
      {"OH_AVPlayer_GetVideoHeight", (void *)s_avp_get_video_h},
      {"OH_AVPlayer_SetPlayerCallback", (void *)s_avp_set_player_cb},
      {"OH_AVPlayer_SetOnInfoCallback", (void *)s_avp_set_info_cb},
      {"OH_AVPlayer_SetOnErrorCallback", (void *)s_avp_set_error_cb},
      {"OH_AVPlayer_SelectTrack", (void *)s_avp_select_track},
      {"OH_AVPlayer_DeselectTrack", (void *)s_avp_deselect_track},
      {"OH_AVPlayer_GetCurrentTrack", (void *)s_avp_get_current_track},
      {"OH_AVPlayer_SelectBitRate", (void *)s_avp_select_bitrate},
  };

  void *wrapped_gl = egl_gl_lookup_wrapped(name);
  if (wrapped_gl) return wrapped_gl;

  for (size_t i = 0; i < sizeof tbl / sizeof tbl[0]; i++) {
    if (!strcmp(tbl[i].name, name)) return tbl[i].addr;
  }

  /* 其余全部 EGL / GLESv3 符号优先直通真 ANGLE Metal libEGL.dylib / libGLESv2.dylib */
  if (!strncmp(name, "egl", 3) && name[3] >= 'A' && name[3] <= 'Z') {
    if (ensure_angle()) {
      void *p = dlsym(g_egl_lib, name);
      if (!p && p_eglGetProcAddress) p = p_eglGetProcAddress(name);
      if (p) return p;
    }
    return NULL; /* 回退 ohos_ndk_stubs_lookup 安全降级 */
  }
  if (!strncmp(name, "gl", 2) && name[2] >= 'A' && name[2] <= 'Z') {
    if (ensure_angle()) {
      void *p = dlsym(g_gles_lib, name);
      if (!p && p_eglGetProcAddress) p = p_eglGetProcAddress(name);
      if (p) return p;
    }
    return NULL; /* 回退 ohos_ndk_stubs_lookup 安全降级 */
  }
  if (!strncmp(name, "OH_AVPlayer_", 12)) {
    return (void *)s_avp_noop;
  }
  return NULL;
}
