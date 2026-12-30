// hapsim_shm_export.cpp — Zero-copy BGRA frame ring producer & Previewer RenderService frame hook.
//
// Intercepts OHOS::Rosen::RSSurfaceNode::Create (cross-dylib call from libpreviewer_window.dylib
// into librender_service_client.dylib) using standard Mach-O __DATA,__interpose (zero __TEXT patching).
//
// When HAPSIM_SHM_PATH is set:
//   - Wraps VirtualScreenImpl::Callback(const void *data, size_t size, int32_t w, int32_t h, uint64_t ts)
//   - Converts incoming RGBA8888 pixels to BGRA8888 via ARM64 NEON (vld4q_u8/vst4q_u8) directly into
//     the next slot of the lock-free 3-buffer shared memory ring (`hapsim-shm`), taking < 0.5 ms for
//     1080x2340 frames.
//   - Atomically publishes `seq` (memory_order_release) for zero-copy consumption by `hapsim-worker`.
//   - Skips Previewer's expensive ~30ms libjpeg compression (`VirtualScreen::RgbToJpg`) and WebSocket
//     copy after the first frame (default HAPSIM_SHM_SKIP_JPEG=1; =2 skips even frame 1; =0 keeps
//     full passthrough to WebSocket for backwards compatibility).

#include "hapsim_shm.h"

#include <atomic>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <memory>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#define HAPSIM_SHM_INTERPOSE(replacement, replacee)                                      \
  __attribute__((used)) static struct {                                                  \
    const void *rep;                                                                     \
    const void *orig;                                                                    \
  } _hapsim_shm_interpose_##replacement __attribute__((section("__DATA,__interpose"))) = { \
      (const void *)(replacement), (const void *)(replacee)                              \
  }

struct HapsimShmWriter {
  int fd;
  void *map_base;
  size_t map_len;
  uint32_t slot_count;
  uint32_t slot_capacity;
  uint64_t local_seq;
  uint32_t next_slot;
  uint32_t flags;
  pthread_mutex_t mu;
};

static inline uint64_t shm_monotonic_ns() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

static inline uint32_t align_up_16k(uint32_t v) {
  constexpr uint32_t kMask = 16384u - 1u;
  return (v + kMask) & ~kMask;
}

static void rgba_to_bgra_fast(uint8_t *dst, const uint8_t *src, size_t pixel_count) {
  size_t i = 0;
#if defined(__aarch64__)
  // Process 16 pixels (64 bytes) per NEON iteration: R<->B swap with zero extra buffers.
  const size_t vec_end = pixel_count & ~static_cast<size_t>(15);
  for (; i < vec_end; i += 16) {
    uint8x16x4_t px = vld4q_u8(src + i * 4);
    uint8x16_t tmp = px.val[0];
    px.val[0] = px.val[2];
    px.val[2] = tmp;
    vst4q_u8(dst + i * 4, px);
  }
#endif
  for (; i < pixel_count; i++) {
    const uint8_t *s = src + i * 4;
    uint8_t *d = dst + i * 4;
    d[0] = s[2];
    d[1] = s[1];
    d[2] = s[0];
    d[3] = s[3];
  }
}

static void atomic_store_u64_release(uint64_t *ptr, uint64_t val) {
  __atomic_store_n(ptr, val, __ATOMIC_RELEASE);
}

static void atomic_store_u32_relaxed(uint32_t *ptr, uint32_t val) {
  __atomic_store_n(ptr, val, __ATOMIC_RELAXED);
}

extern "C" {

__attribute__((visibility("default")))
HapsimShmWriter *hapsim_shm_writer_open(const char *path, uint32_t slot_capacity) {
  if (!path || !path[0]) return nullptr;

  uint32_t cap = slot_capacity ? align_up_16k(slot_capacity) : HAPSIM_SHM_DEFAULT_SLOT_CAPACITY;
  size_t total = static_cast<size_t>(HAPSIM_SHM_HEADER_BYTES) +
                 static_cast<size_t>(HAPSIM_SHM_SLOTS) * static_cast<size_t>(cap);

  int fd = open(path, O_RDWR | O_CREAT, 0600);
  if (fd < 0) {
    fprintf(stderr, "[hapsim-shm] open('%s') failed: %s\n", path, strerror(errno));
    return nullptr;
  }

  struct stat st;
  if (fstat(fd, &st) == 0 && static_cast<size_t>(st.st_size) >= total) {
    // Reuse pre-sized mapping created by Go/Rust worker (keep exact capacity if header already valid)
    total = static_cast<size_t>(st.st_size);
    if (total > HAPSIM_SHM_HEADER_BYTES) {
      size_t avail_cap = (total - HAPSIM_SHM_HEADER_BYTES) / HAPSIM_SHM_SLOTS;
      if (avail_cap >= cap && avail_cap <= 0x40000000u) {
        cap = static_cast<uint32_t>(avail_cap);
      }
    }
  } else {
    if (ftruncate(fd, static_cast<off_t>(total)) != 0) {
      fprintf(stderr, "[hapsim-shm] ftruncate('%s', %zu) failed: %s\n", path, total, strerror(errno));
      close(fd);
      return nullptr;
    }
  }

  void *base = mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (base == MAP_FAILED) {
    fprintf(stderr, "[hapsim-shm] mmap('%s', %zu) failed: %s\n", path, total, strerror(errno));
    close(fd);
    return nullptr;
  }

  auto *hdr = reinterpret_cast<HapsimShmHeader *>(base);
  uint64_t init_seq = 0;
  uint32_t init_slot = 0;
  if (hdr->magic == HAPSIM_SHM_MAGIC && hdr->version == HAPSIM_SHM_VERSION &&
      hdr->header_bytes == HAPSIM_SHM_HEADER_BYTES && hdr->slot_count == HAPSIM_SHM_SLOTS &&
      hdr->slot_capacity > 0 &&
      HAPSIM_SHM_HEADER_BYTES + static_cast<size_t>(hdr->slot_count) * hdr->slot_capacity <= total) {
    cap = hdr->slot_capacity;
    init_seq = __atomic_load_n(&hdr->seq, __ATOMIC_ACQUIRE);
    init_slot = (hdr->active_slot + 1u) % HAPSIM_SHM_SLOTS;
  } else {
    memset(hdr, 0, sizeof(HapsimShmHeader));
    hdr->magic = HAPSIM_SHM_MAGIC;
    hdr->version = HAPSIM_SHM_VERSION;
    hdr->header_bytes = HAPSIM_SHM_HEADER_BYTES;
    hdr->slot_count = HAPSIM_SHM_SLOTS;
    hdr->slot_capacity = cap;
    hdr->pixel_format = HAPSIM_PIXFMT_BGRA8888;
    hdr->active_slot = 0;
    atomic_store_u64_release(&hdr->seq, 0);
  }
  atomic_store_u32_relaxed(&hdr->writer_pid, static_cast<uint32_t>(getpid()));
  atomic_store_u32_relaxed(&hdr->flags, HAPSIM_SHM_FLAG_WRITER_ALIVE);

  auto *w = new HapsimShmWriter();
  w->fd = fd;
  w->map_base = base;
  w->map_len = total;
  w->slot_count = HAPSIM_SHM_SLOTS;
  w->slot_capacity = cap;
  w->local_seq = init_seq;
  w->next_slot = init_slot;
  w->flags = HAPSIM_SHM_FLAG_WRITER_ALIVE;
  pthread_mutex_init(&w->mu, nullptr);
  return w;
}

static int shm_writer_publish(HapsimShmWriter *w, const uint8_t *src, size_t len,
                              uint32_t width, uint32_t height, uint64_t timestamp_ns,
                              bool convert_rgba_to_bgra) {
  if (!w || !w->map_base || !src || width == 0 || height == 0) return -1;
  uint64_t pixels = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
  uint64_t need_bytes = pixels * 4ULL;
  if (need_bytes == 0 || need_bytes > static_cast<uint64_t>(w->slot_capacity) || len < need_bytes) {
    return -2;
  }

  pthread_mutex_lock(&w->mu);
  uint32_t slot = w->next_slot % w->slot_count;
  uint8_t *dst = static_cast<uint8_t *>(w->map_base) + HAPSIM_SHM_HEADER_BYTES +
                 static_cast<size_t>(slot) * static_cast<size_t>(w->slot_capacity);

  if (convert_rgba_to_bgra) {
    rgba_to_bgra_fast(dst, src, static_cast<size_t>(pixels));
  } else {
    memcpy(dst, src, static_cast<size_t>(need_bytes));
  }

  auto *hdr = reinterpret_cast<HapsimShmHeader *>(w->map_base);
  atomic_store_u32_relaxed(&hdr->pixel_format, HAPSIM_PIXFMT_BGRA8888);
  atomic_store_u32_relaxed(&hdr->width, width);
  atomic_store_u32_relaxed(&hdr->height, height);
  atomic_store_u32_relaxed(&hdr->stride, width * 4u);
  atomic_store_u32_relaxed(&hdr->active_slot, slot);
  __atomic_store_n(&hdr->timestamp_ns, timestamp_ns ? timestamp_ns : shm_monotonic_ns(), __ATOMIC_RELAXED);
  atomic_store_u32_relaxed(&hdr->flags, w->flags);

  w->local_seq += 1;
  atomic_store_u64_release(&hdr->seq, w->local_seq);
  w->next_slot = (slot + 1u) % w->slot_count;
  pthread_mutex_unlock(&w->mu);
  return 0;
}

__attribute__((visibility("default")))
int hapsim_shm_writer_write_rgba(HapsimShmWriter *w, const uint8_t *rgba, size_t len,
                                 uint32_t width, uint32_t height, uint64_t timestamp_ns) {
  return shm_writer_publish(w, rgba, len, width, height, timestamp_ns, true);
}

__attribute__((visibility("default")))
int hapsim_shm_writer_write_bgra(HapsimShmWriter *w, const uint8_t *bgra, size_t len,
                                 uint32_t width, uint32_t height, uint64_t timestamp_ns) {
  return shm_writer_publish(w, bgra, len, width, height, timestamp_ns, false);
}

__attribute__((visibility("default")))
void hapsim_shm_writer_close(HapsimShmWriter *w) {
  if (!w) return;
  pthread_mutex_lock(&w->mu);
  if (w->map_base) {
    auto *hdr = reinterpret_cast<HapsimShmHeader *>(w->map_base);
    atomic_store_u32_relaxed(&hdr->flags, 0);
    munmap(w->map_base, w->map_len);
    w->map_base = nullptr;
  }
  if (w->fd >= 0) {
    close(w->fd);
    w->fd = -1;
  }
  pthread_mutex_unlock(&w->mu);
  pthread_mutex_destroy(&w->mu);
  delete w;
}

}  // extern "C"

// ============================================================================
// Previewer RenderService Zero-Copy Frame Hook (RSSurfaceNode::Create)
// ============================================================================
// Cross-dylib call from libpreviewer_window.dylib (WindowImpl::CreateSurfaceNode) into
// librender_service_client.dylib:
//   RSSurfaceNode::Create(const RSSurfaceNodeConfig &config, bool isWindow,
//                         std::shared_ptr<RSUIContext> rsUIContext)
// Verified by disassembly of WindowImpl::CreateSurfaceNode (0xa830..0xa848):
//   config + 0x00 : std::string SurfaceNodeName (24 bytes)
//   config + 0x18 : bool (*OnRenderCallback)(const void *, size_t, int32_t, int32_t, uint64_t)
extern std::shared_ptr<void> orig_rs_surface_node_create(
    const void *config, bool is_window, std::shared_ptr<void> rs_ui_ctx)
    asm("__ZN4OHOS5Rosen13RSSurfaceNode6CreateERKNS0_19RSSurfaceNodeConfigEbNSt3__110shared_ptrINS0_11RSUIContextEEE");

namespace {

using SurfaceFrameCb = bool (*)(const void *, size_t, int32_t, int32_t, uint64_t);

static pthread_once_t g_shm_env_once = PTHREAD_ONCE_INIT;
static HapsimShmWriter *g_bridge_shm = nullptr;
static int g_skip_jpeg_mode = 1;  // 0 = passthrough all, 1 = passthrough frame 1 only, 2 = skip all JPEG
static std::atomic<SurfaceFrameCb> g_orig_surface_cb{nullptr};
static std::atomic<uint64_t> g_exported_frames{0};
static std::atomic<uint64_t> g_skipped_jpeg_frames{0};

static void init_bridge_shm_once() {
  const char *path = getenv("HAPSIM_SHM_PATH");
  if (!path || !path[0]) return;

  const char *skip_env = getenv("HAPSIM_SHM_SKIP_JPEG");
  if (skip_env && skip_env[0]) {
    g_skip_jpeg_mode = atoi(skip_env);
  } else {
    g_skip_jpeg_mode = 1;
  }

  uint32_t cap = 0;
  const char *cap_env = getenv("HAPSIM_SHM_SLOT_BYTES");
  if (cap_env && cap_env[0]) {
    unsigned long v = strtoul(cap_env, nullptr, 10);
    if (v >= 65536ul && v <= 0x20000000ul) {
      cap = static_cast<uint32_t>(v);
    }
  }

  g_bridge_shm = hapsim_shm_writer_open(path, cap);
  if (g_bridge_shm) {
    if (g_skip_jpeg_mode > 0) {
      g_bridge_shm->flags |= HAPSIM_SHM_FLAG_SKIP_JPEG;
    }
    fprintf(stderr,
            "[hapsim-shm] zero-copy BGRA ring active: path='%s' slots=%u slot_cap=%u skip_jpeg=%d\n",
            path, g_bridge_shm->slot_count, g_bridge_shm->slot_capacity, g_skip_jpeg_mode);
  }
}

static bool hapsim_shm_surface_callback(const void *data, size_t size,
                                        int32_t width, int32_t height, uint64_t timestamp) {
  pthread_once(&g_shm_env_once, init_bridge_shm_once);
  SurfaceFrameCb orig = g_orig_surface_cb.load(std::memory_order_acquire);

  if (g_bridge_shm && data && width > 0 && height > 0) {
    uint64_t t0 = shm_monotonic_ns();
    int rc = hapsim_shm_writer_write_rgba(
        g_bridge_shm, static_cast<const uint8_t *>(data), size,
        static_cast<uint32_t>(width), static_cast<uint32_t>(height),
        timestamp ? timestamp : t0);
    if (rc == 0) {
      uint64_t n = g_exported_frames.fetch_add(1, std::memory_order_relaxed) + 1;
      if (n == 1) {
        uint64_t dt_us = (shm_monotonic_ns() - t0) / 1000ULL;
        fprintf(stderr,
                "[hapsim-shm] FIRST ZERO-COPY FRAME: %dx%d (%zu B) written in %llu us (skip_jpeg=%d)\n",
                width, height, size, static_cast<unsigned long long>(dt_us), g_skip_jpeg_mode);
      }
      bool skip_orig = (g_skip_jpeg_mode >= 2) || (g_skip_jpeg_mode == 1 && n > 1);
      if (skip_orig) {
        g_skipped_jpeg_frames.fetch_add(1, std::memory_order_relaxed);
        return true;
      }
    }
  }

  return orig ? orig(data, size, width, height, timestamp) : true;
}

static std::shared_ptr<void> hapsim_rs_surface_node_create(
    const void *config, bool is_window, std::shared_ptr<void> rs_ui_ctx) {
  const char *shm_path = getenv("HAPSIM_SHM_PATH");
  if (shm_path && shm_path[0] && is_window && config) {
    auto *cb_slot = reinterpret_cast<SurfaceFrameCb *>(
        const_cast<uint8_t *>(static_cast<const uint8_t *>(config) + 0x18));
    SurfaceFrameCb orig_cb = *cb_slot;
    Dl_info dli;
    if (orig_cb && dladdr(reinterpret_cast<const void *>(orig_cb), &dli) != 0 && dli.dli_fbase) {
      pthread_once(&g_shm_env_once, init_bridge_shm_once);
      if (g_bridge_shm) {
        g_orig_surface_cb.store(orig_cb, std::memory_order_release);
        const auto *node_name = static_cast<const std::string *>(config);
        fprintf(stderr,
                "[hapsim-shm] hooked RSSurfaceNode::Create('%s') orig_cb=%p (%s) -> zero-copy ring\n",
                node_name->c_str(), reinterpret_cast<void *>(orig_cb),
                dli.dli_sname ? dli.dli_sname : "cb");
        *cb_slot = &hapsim_shm_surface_callback;
        std::shared_ptr<void> ret =
            orig_rs_surface_node_create(config, is_window, std::move(rs_ui_ctx));
        *cb_slot = orig_cb;
        return ret;
      }
    }
  }
  return orig_rs_surface_node_create(config, is_window, std::move(rs_ui_ctx));
}

HAPSIM_SHM_INTERPOSE(hapsim_rs_surface_node_create, orig_rs_surface_node_create);

}  // namespace
