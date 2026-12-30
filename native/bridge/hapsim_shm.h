// hapsim_shm.h — Cross-platform lock-free triple-buffered BGRA/RGBA shared memory frame ring ABI.
//
// Binary layout shared identically across:
//   - C/C++ producer (native/bridge/hapsim_shm_export.cpp inside Previewer/RenderService)
//   - Rust consumer/producer (rust/crates/hapsim-shm & rust/crates/hapsim-worker)
//   - Go control plane (go/internal/control for `serve` / `regress` zero-copy frame read)
//
// Memory map layout (file-backed mmap, MAP_SHARED):
//   [0x00 .. 0x40)                         : HapsimShmHeader (64 bytes, cache-line aligned)
//   [0x40 + 0 * slot_capacity .. +cap)     : Slot 0 pixels (BGRA8888 tightly packed, stride = width * 4)
//   [0x40 + 1 * slot_capacity .. +cap)     : Slot 1 pixels
//   [0x40 + 2 * slot_capacity .. +cap)     : Slot 2 pixels
//
// Lock-free synchronization protocol:
//   Writer:
//     1. next = (active_slot + 1) % slot_count
//     2. Write pixels into slot[next]
//     3. Store width, height, stride, pixel_format, timestamp_ns, active_slot = next (relaxed)
//     4. Atomic store-release seq = prev_seq + 1
//   Reader:
//     1. s1 = atomic load-acquire seq; if s1 == 0 or s1 == last_seq -> no new frame
//     2. Read active_slot, width, height, stride, pixel_format, timestamp_ns
//     3. Consume slot[active_slot] zero-copy
//     4. Optional tear check: s2 = atomic load-acquire seq; safe while (s2 - s1) < (slot_count - 1)

#ifndef HAPSIM_SHM_H
#define HAPSIM_SHM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HAPSIM_SHM_MAGIC          0x4D485348u /* "HSHM" little-endian */
#define HAPSIM_SHM_VERSION        1u
#define HAPSIM_SHM_HEADER_BYTES   64u
#define HAPSIM_SHM_SLOTS          3u
#define HAPSIM_SHM_DEFAULT_SLOT_CAPACITY (16u * 1024u * 1024u) /* 16 MiB/slot -> supports up to ~2048x2048 or 1440x2900 */

#define HAPSIM_PIXFMT_BGRA8888    1u
#define HAPSIM_PIXFMT_RGBA8888    2u

#define HAPSIM_SHM_FLAG_WRITER_ALIVE (1u << 0)
#define HAPSIM_SHM_FLAG_SKIP_JPEG    (1u << 1)

typedef struct __attribute__((aligned(64))) {
  uint32_t magic;          /* +0x00: HAPSIM_SHM_MAGIC */
  uint32_t version;        /* +0x04: HAPSIM_SHM_VERSION */
  uint32_t header_bytes;   /* +0x08: 64 */
  uint32_t slot_count;     /* +0x0C: 3 */
  uint32_t slot_capacity;  /* +0x10: bytes per slot (page-aligned) */
  uint32_t pixel_format;   /* +0x14: HAPSIM_PIXFMT_BGRA8888 (1) or RGBA8888 (2) */
  uint32_t width;          /* +0x18: frame width in px */
  uint32_t height;         /* +0x1C: frame height in px */
  uint32_t stride;         /* +0x20: bytes per row (width * 4) */
  uint32_t active_slot;    /* +0x24: [0, slot_count) */
  uint64_t seq;            /* +0x28: monotonic atomic publish sequence (release/acquire) */
  uint64_t timestamp_ns;   /* +0x30: frame timestamp in nanoseconds */
  uint32_t writer_pid;     /* +0x38: PID of active producer */
  uint32_t flags;          /* +0x3C: HAPSIM_SHM_FLAG_* */
} HapsimShmHeader;

#ifdef __cplusplus
static_assert(sizeof(HapsimShmHeader) == 64, "HapsimShmHeader must be exactly 64 bytes");
#else
_Static_assert(sizeof(HapsimShmHeader) == 64, "HapsimShmHeader must be exactly 64 bytes");
#endif

typedef struct HapsimShmWriter HapsimShmWriter;

/* Opens or creates a shared memory ring file at `path`. `slot_capacity == 0` uses default 16 MiB. */
HapsimShmWriter *hapsim_shm_writer_open(const char *path, uint32_t slot_capacity);
/* Writes an RGBA8888 frame (NEON-accelerated RGBA->BGRA swizzle into next ring slot) and publishes seq. */
int hapsim_shm_writer_write_rgba(HapsimShmWriter *w, const uint8_t *rgba, size_t len,
                                 uint32_t width, uint32_t height, uint64_t timestamp_ns);
/* Writes an already-BGRA8888 frame into next ring slot and publishes seq. */
int hapsim_shm_writer_write_bgra(HapsimShmWriter *w, const uint8_t *bgra, size_t len,
                                 uint32_t width, uint32_t height, uint64_t timestamp_ns);
/* Marks writer offline and unmaps/closes the ring. */
void hapsim_shm_writer_close(HapsimShmWriter *w);

#ifdef __cplusplus
}
#endif

#endif /* HAPSIM_SHM_H */
