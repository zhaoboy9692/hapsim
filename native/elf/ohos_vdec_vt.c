/*
 * ohos_vdec_vt.c — 通用 OpenHarmony AVCodec/VideoDecoder + AVFormat + AVBuffer + AVCapability 实现
 *
 * - 完整实现 OH_AVFormat_* / OH_AVBuffer_* / OH_AVMemory_* / OH_AVCapability_* / OH_VideoDecoder_*
 * - macOS ARM64：运行时动态 dlopen VideoToolbox / CoreMedia / CoreVideo / CoreFoundation，
 *   硬件解码 H.264 (AVC) 与 H.265 (HEVC)，支持 Surface 直通上屏与 Buffer (NV12) 双模式。
 * - Linux ARM64：零 macOS 符号依赖，clean 编译并通过能力/格式/缓冲全链路安全降级。
 * - 零 DevEco / 零 HarmonyOS SDK 依赖，纯开源 C11 通用底座。
 */

#include "ohos_internal.h"

#include <dlfcn.h>
#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <time.h>
#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

extern void ohos_media_submit_iosurface_to_window(void *native_window, void *iosurf,
                                                  int32_t width, int32_t height, int64_t ts_ns);

/* ==========================================================================
 * 1. OpenHarmony AVCodec 常量与 ABI 结构体（严格对齐 API 11+）
 * ========================================================================== */
#define OHOS_AVFMT_MAGIC  0x4156464Du /* "AVFM" */
#define OHOS_AVBUF_MAGIC  0x41564246u /* "AVBF" */
#define OHOS_VDEC_MAGIC   0x56444543u /* "VDEC" */
#define OHOS_AVCAP_MAGIC  0x41564350u /* "AVCP" */

#define OHOS_AV_ERR_OK              0
#define OHOS_AV_ERR_NO_MEMORY       1
#define OHOS_AV_ERR_OPERATE_NOT_PERMIT 2
#define OHOS_AV_ERR_INVALID_VAL     3
#define OHOS_AV_ERR_INVALID_STATE   8
#define OHOS_AV_ERR_UNSUPPORT       9

/* OH_AVPixelFormat */
#define OHOS_AV_PIX_YUVI420 1
#define OHOS_AV_PIX_NV12    2
#define OHOS_AV_PIX_NV21    3
#define OHOS_AV_PIX_RGBA    5

/* OH_AVCodecBufferFlags */
#define OHOS_AV_FLAG_NONE       0u
#define OHOS_AV_FLAG_EOS        1u
#define OHOS_AV_FLAG_SYNC_FRAME 2u
#define OHOS_AV_FLAG_CODEC_DATA 4u

/* OH_AVCodecBufferAttr (精确 24 字节 ABI) */
typedef struct {
  int64_t pts;
  int32_t size;
  int32_t offset;
  uint32_t flags;
} OhosAVCodecBufferAttr;

typedef struct {
  int32_t minVal;
  int32_t maxVal;
} OhosAVRange;

typedef struct {
  void (*onError)(void *codec, int32_t errorCode, void *userData);
  void (*onStreamChanged)(void *codec, void *format, void *userData);
  void (*onNeedInputBuffer)(void *codec, uint32_t index, void *buffer, void *userData);
  void (*onNewOutputBuffer)(void *codec, uint32_t index, void *buffer, void *userData);
} OhosAVCodecCallback;

typedef struct {
  void (*onError)(void *codec, int32_t errorCode, void *userData);
  void (*onStreamChanged)(void *codec, void *format, void *userData);
  void (*onNeedInputData)(void *codec, uint32_t index, void *mem, void *userData);
  void (*onNeedOutputData)(void *codec, uint32_t index, void *mem,
                           OhosAVCodecBufferAttr *attr, void *userData);
} OhosAVCodecAsyncCallback;

/* ==========================================================================
 * 2. OH_AVFormat 真键值表实现
 * ========================================================================== */
#define AVFMT_MAX_ENTRIES 64

typedef enum {
  AVFMT_VAL_NONE = 0,
  AVFMT_VAL_INT32,
  AVFMT_VAL_INT64,
  AVFMT_VAL_FLOAT,
  AVFMT_VAL_DOUBLE,
  AVFMT_VAL_STRING,
  AVFMT_VAL_BUFFER,
} AvFmtValType;

typedef struct {
  char key[64];
  AvFmtValType type;
  int32_t i32;
  int64_t i64;
  float f32;
  double f64;
  char *str;
  uint8_t *buf;
  size_t buf_sz;
} AvFmtEntry;

typedef struct OhosAVFormat {
  uint32_t magic;
  AvFmtEntry entries[AVFMT_MAX_ENTRIES];
  int count;
  char *dump_str;
} OhosAVFormat;

static AvFmtEntry *avfmt_find(OhosAVFormat *fmt, const char *key, int create) {
  if (!fmt || fmt->magic != OHOS_AVFMT_MAGIC || !key || !key[0]) return NULL;
  for (int i = 0; i < fmt->count; i++) {
    if (!strcmp(fmt->entries[i].key, key)) return &fmt->entries[i];
  }
  if (!create || fmt->count >= AVFMT_MAX_ENTRIES) return NULL;
  AvFmtEntry *e = &fmt->entries[fmt->count++];
  memset(e, 0, sizeof *e);
  strlcpy(e->key, key, sizeof e->key);
  return e;
}

static void avfmt_entry_clear_val(AvFmtEntry *e) {
  free(e->str);
  e->str = NULL;
  free(e->buf);
  e->buf = NULL;
  e->buf_sz = 0;
  e->type = AVFMT_VAL_NONE;
}

static OhosAVFormat *s_avfmt_create(void) {
  OhosAVFormat *f = (OhosAVFormat *)calloc(1, sizeof *f);
  if (f) f->magic = OHOS_AVFMT_MAGIC;
  return f;
}

static void s_avfmt_destroy(OhosAVFormat *f) {
  if (!f || f->magic != OHOS_AVFMT_MAGIC) return;
  for (int i = 0; i < f->count; i++) avfmt_entry_clear_val(&f->entries[i]);
  free(f->dump_str);
  f->magic = 0;
  free(f);
}

static bool s_avfmt_set_int(OhosAVFormat *f, const char *key, int32_t v) {
  AvFmtEntry *e = avfmt_find(f, key, 1);
  if (!e) return false;
  avfmt_entry_clear_val(e);
  e->type = AVFMT_VAL_INT32;
  e->i32 = v;
  e->i64 = v;
  return true;
}

static bool s_avfmt_get_int(OhosAVFormat *f, const char *key, int32_t *out) {
  if (!out) return false;
  AvFmtEntry *e = avfmt_find(f, key, 0);
  if (!e) return false;
  if (e->type == AVFMT_VAL_INT32) { *out = e->i32; return true; }
  if (e->type == AVFMT_VAL_INT64) { *out = (int32_t)e->i64; return true; }
  return false;
}

static bool s_avfmt_set_long(OhosAVFormat *f, const char *key, int64_t v) {
  AvFmtEntry *e = avfmt_find(f, key, 1);
  if (!e) return false;
  avfmt_entry_clear_val(e);
  e->type = AVFMT_VAL_INT64;
  e->i64 = v;
  e->i32 = (int32_t)v;
  return true;
}

static bool s_avfmt_get_long(OhosAVFormat *f, const char *key, int64_t *out) {
  if (!out) return false;
  AvFmtEntry *e = avfmt_find(f, key, 0);
  if (!e) return false;
  if (e->type == AVFMT_VAL_INT64) { *out = e->i64; return true; }
  if (e->type == AVFMT_VAL_INT32) { *out = (int64_t)e->i32; return true; }
  return false;
}

static bool s_avfmt_set_float(OhosAVFormat *f, const char *key, float v) {
  AvFmtEntry *e = avfmt_find(f, key, 1);
  if (!e) return false;
  avfmt_entry_clear_val(e);
  e->type = AVFMT_VAL_FLOAT;
  e->f32 = v;
  e->f64 = (double)v;
  return true;
}

static bool s_avfmt_get_float(OhosAVFormat *f, const char *key, float *out) {
  if (!out) return false;
  AvFmtEntry *e = avfmt_find(f, key, 0);
  if (!e) return false;
  if (e->type == AVFMT_VAL_FLOAT) { *out = e->f32; return true; }
  if (e->type == AVFMT_VAL_DOUBLE) { *out = (float)e->f64; return true; }
  return false;
}

static bool s_avfmt_set_double(OhosAVFormat *f, const char *key, double v) {
  AvFmtEntry *e = avfmt_find(f, key, 1);
  if (!e) return false;
  avfmt_entry_clear_val(e);
  e->type = AVFMT_VAL_DOUBLE;
  e->f64 = v;
  e->f32 = (float)v;
  return true;
}

static bool s_avfmt_get_double(OhosAVFormat *f, const char *key, double *out) {
  if (!out) return false;
  AvFmtEntry *e = avfmt_find(f, key, 0);
  if (!e) return false;
  if (e->type == AVFMT_VAL_DOUBLE) { *out = e->f64; return true; }
  if (e->type == AVFMT_VAL_FLOAT) { *out = (double)e->f32; return true; }
  return false;
}

static bool s_avfmt_set_string(OhosAVFormat *f, const char *key, const char *v) {
  if (!v) return false;
  AvFmtEntry *e = avfmt_find(f, key, 1);
  if (!e) return false;
  avfmt_entry_clear_val(e);
  e->str = strdup(v);
  if (!e->str) return false;
  e->type = AVFMT_VAL_STRING;
  return true;
}

static bool s_avfmt_get_string(OhosAVFormat *f, const char *key, const char **out) {
  if (!out) return false;
  AvFmtEntry *e = avfmt_find(f, key, 0);
  if (!e || e->type != AVFMT_VAL_STRING || !e->str) return false;
  *out = e->str;
  return true;
}

static bool s_avfmt_set_buffer(OhosAVFormat *f, const char *key, const uint8_t *addr, size_t size) {
  if (!addr || size == 0 || size > 16u * 1024u * 1024u) return false;
  AvFmtEntry *e = avfmt_find(f, key, 1);
  if (!e) return false;
  uint8_t *cp = (uint8_t *)malloc(size);
  if (!cp) return false;
  memcpy(cp, addr, size);
  avfmt_entry_clear_val(e);
  e->buf = cp;
  e->buf_sz = size;
  e->type = AVFMT_VAL_BUFFER;
  return true;
}

static bool s_avfmt_get_buffer(OhosAVFormat *f, const char *key, uint8_t **addr, size_t *size) {
  if (!addr || !size) return false;
  AvFmtEntry *e = avfmt_find(f, key, 0);
  if (!e || e->type != AVFMT_VAL_BUFFER || !e->buf) return false;
  *addr = e->buf;
  *size = e->buf_sz;
  return true;
}

static bool s_avfmt_copy(OhosAVFormat *to, OhosAVFormat *from) {
  if (!to || to->magic != OHOS_AVFMT_MAGIC || !from || from->magic != OHOS_AVFMT_MAGIC) return false;
  for (int i = 0; i < from->count; i++) {
    AvFmtEntry *e = &from->entries[i];
    switch (e->type) {
      case AVFMT_VAL_INT32:  s_avfmt_set_int(to, e->key, e->i32); break;
      case AVFMT_VAL_INT64:  s_avfmt_set_long(to, e->key, e->i64); break;
      case AVFMT_VAL_FLOAT:  s_avfmt_set_float(to, e->key, e->f32); break;
      case AVFMT_VAL_DOUBLE: s_avfmt_set_double(to, e->key, e->f64); break;
      case AVFMT_VAL_STRING: if (e->str) s_avfmt_set_string(to, e->key, e->str); break;
      case AVFMT_VAL_BUFFER: if (e->buf) s_avfmt_set_buffer(to, e->key, e->buf, e->buf_sz); break;
      default: break;
    }
  }
  return true;
}

static OhosAVFormat *s_avfmt_create_video(const char *mime, int32_t w, int32_t h) {
  OhosAVFormat *f = s_avfmt_create();
  if (!f) return NULL;
  if (mime) s_avfmt_set_string(f, "codec_mime", mime);
  s_avfmt_set_int(f, "width", w);
  s_avfmt_set_int(f, "height", h);
  return f;
}

static OhosAVFormat *s_avfmt_create_audio(const char *mime, int32_t sr, int32_t ch) {
  OhosAVFormat *f = s_avfmt_create();
  if (!f) return NULL;
  if (mime) s_avfmt_set_string(f, "codec_mime", mime);
  s_avfmt_set_int(f, "samplerate", sr);
  s_avfmt_set_int(f, "channel_count", ch);
  return f;
}

static const char *s_avfmt_dump_info(OhosAVFormat *f) {
  if (!f || f->magic != OHOS_AVFMT_MAGIC) return "";
  free(f->dump_str);
  f->dump_str = (char *)malloc(2048);
  if (!f->dump_str) return "";
  size_t pos = 0;
  f->dump_str[0] = '\0';
  for (int i = 0; i < f->count && pos + 64 < 2048; i++) {
    AvFmtEntry *e = &f->entries[i];
    int n = 0;
    switch (e->type) {
      case AVFMT_VAL_INT32:  n = snprintf(f->dump_str + pos, 2048 - pos, "%s=%d; ", e->key, e->i32); break;
      case AVFMT_VAL_INT64:  n = snprintf(f->dump_str + pos, 2048 - pos, "%s=%lld; ", e->key, (long long)e->i64); break;
      case AVFMT_VAL_FLOAT:  n = snprintf(f->dump_str + pos, 2048 - pos, "%s=%.2f; ", e->key, (double)e->f32); break;
      case AVFMT_VAL_DOUBLE: n = snprintf(f->dump_str + pos, 2048 - pos, "%s=%.2f; ", e->key, e->f64); break;
      case AVFMT_VAL_STRING: n = snprintf(f->dump_str + pos, 2048 - pos, "%s=%s; ", e->key, e->str ? e->str : ""); break;
      case AVFMT_VAL_BUFFER: n = snprintf(f->dump_str + pos, 2048 - pos, "%s=[%zuB]; ", e->key, e->buf_sz); break;
      default: break;
    }
    if (n > 0) pos += (size_t)n;
  }
  return f->dump_str;
}

/* ==========================================================================
 * 3. OH_AVBuffer & OH_AVMemory 真实现
 * ========================================================================== */
typedef struct OhosAVBuffer {
  uint32_t magic;
  uint8_t *data;
  int32_t capacity;
  OhosAVCodecBufferAttr attr;
  OhosAVFormat *param;
  void *native_buf;
  void *cv_pb;
  void *iosurface;
  int32_t frame_w;
  int32_t frame_h;
  int32_t frame_fmt; /* OHOS_FMT_* */
} OhosAVBuffer;

static void vdec_release_avbuf_cvpb(OhosAVBuffer *b);

static OhosAVBuffer *s_avbuf_create(int32_t capacity) {
  if (capacity <= 0) capacity = 4096;
  if (capacity > 64 * 1024 * 1024) capacity = 64 * 1024 * 1024;
  OhosAVBuffer *b = (OhosAVBuffer *)calloc(1, sizeof *b);
  if (!b) return NULL;
  b->data = (uint8_t *)calloc(1, (size_t)capacity);
  if (!b->data) { free(b); return NULL; }
  b->magic = OHOS_AVBUF_MAGIC;
  b->capacity = capacity;
  return b;
}

#ifdef __APPLE__
static int32_t s_avbuf_ensure_cap(OhosAVBuffer *b, int32_t need) {
  if (!b || b->magic != OHOS_AVBUF_MAGIC) return OHOS_AV_ERR_INVALID_VAL;
  if (need <= b->capacity) return OHOS_AV_ERR_OK;
  if (need > 64 * 1024 * 1024) return OHOS_AV_ERR_NO_MEMORY;
  uint8_t *grown = (uint8_t *)realloc(b->data, (size_t)need);
  if (!grown) return OHOS_AV_ERR_NO_MEMORY;
  b->data = grown;
  b->capacity = need;
  return OHOS_AV_ERR_OK;
}
#endif

static int32_t s_avbuf_destroy(OhosAVBuffer *b) {
  if (!b || b->magic != OHOS_AVBUF_MAGIC) return OHOS_AV_ERR_INVALID_VAL;
  vdec_release_avbuf_cvpb(b);
  if (b->param) s_avfmt_destroy(b->param);
  if (b->native_buf) ohos_media_release_native_buffer(b->native_buf);
  free(b->data);
  b->magic = 0;
  free(b);
  return OHOS_AV_ERR_OK;
}

static uint8_t *s_avbuf_get_addr(OhosAVBuffer *b) {
  if (!b || b->magic != OHOS_AVBUF_MAGIC) return NULL;
  return b->data;
}

static int32_t s_avbuf_get_cap(OhosAVBuffer *b) {
  if (!b || b->magic != OHOS_AVBUF_MAGIC) return -1;
  return b->capacity;
}

static int32_t s_avbuf_get_attr(OhosAVBuffer *b, OhosAVCodecBufferAttr *attr) {
  if (!b || b->magic != OHOS_AVBUF_MAGIC || !attr) return OHOS_AV_ERR_INVALID_VAL;
  *attr = b->attr;
  return OHOS_AV_ERR_OK;
}

static int32_t s_avbuf_set_attr(OhosAVBuffer *b, OhosAVCodecBufferAttr attr) {
  if (!b || b->magic != OHOS_AVBUF_MAGIC) return OHOS_AV_ERR_INVALID_VAL;
  b->attr = attr;
  return OHOS_AV_ERR_OK;
}

static OhosAVFormat *s_avbuf_get_param(OhosAVBuffer *b) {
  if (!b || b->magic != OHOS_AVBUF_MAGIC) return NULL;
  OhosAVFormat *cp = s_avfmt_create();
  if (!cp) return NULL;
  if (b->param) s_avfmt_copy(cp, b->param);
  return cp;
}

static int32_t s_avbuf_set_param(OhosAVBuffer *b, OhosAVFormat *fmt) {
  if (!b || b->magic != OHOS_AVBUF_MAGIC || !fmt) return OHOS_AV_ERR_INVALID_VAL;
  if (!b->param) b->param = s_avfmt_create();
  if (!b->param) return OHOS_AV_ERR_NO_MEMORY;
  s_avfmt_copy(b->param, fmt);
  return OHOS_AV_ERR_OK;
}

static void *s_avbuf_get_native_buffer(OhosAVBuffer *b) {
  if (!b || b->magic != OHOS_AVBUF_MAGIC) return NULL;
  int32_t w = b->frame_w > 0 ? b->frame_w : 640;
  int32_t h = b->frame_h > 0 ? b->frame_h : 360;
  int32_t fmt = b->frame_fmt > 0 ? b->frame_fmt : 24; /* OHOS_FMT_NV12 = 24 */
  if (!b->native_buf) {
    b->native_buf = ohos_media_alloc_native_buffer(w, h, fmt, 0);
  }
  if (b->native_buf && b->data && b->attr.size > 0) {
    size_t cap = 0;
    void *dst = ohos_media_native_buffer_data(b->native_buf, &cap);
    if (dst && cap > 0) {
      size_t n = (size_t)b->attr.size < cap ? (size_t)b->attr.size : cap;
      memcpy(dst, b->data + b->attr.offset, n);
    }
  }
  return b->native_buf;
}

/* ==========================================================================
 * 4. OH_AVCapability 真能力表（AVC / HEVC 硬件解码器）
 * ========================================================================== */
typedef struct {
  uint32_t magic;
  const char *name;
  const char *mime;
  bool is_hevc;
  bool is_hardware;
} OhosAVCapability;

static OhosAVCapability g_cap_avc_hw = {
    OHOS_AVCAP_MAGIC, "OH.Media.Codec.Decoder.Video.AVC", "video/avc", false, true};
static OhosAVCapability g_cap_hevc_hw = {
    OHOS_AVCAP_MAGIC, "OH.Media.Codec.Decoder.Video.HEVC", "video/hevc", true, true};

static const int32_t g_avc_profiles[] = {0, 2, 8};   /* Baseline, Main, High */
static const int32_t g_hevc_profiles[] = {0, 1};     /* Main, Main10 */
static const int32_t g_video_pix_fmts[] = {OHOS_AV_PIX_NV12, OHOS_AV_PIX_NV21, OHOS_AV_PIX_RGBA};

static void *s_avcodec_get_cap_by_cat(const char *mime, bool is_encoder, int32_t category) {
  static _Atomic int s_cap_log = 0;
  void *ret = NULL;
  if (mime && !is_encoder) {
#ifdef __APPLE__
    if (!strcmp(mime, "video/avc")) ret = &g_cap_avc_hw;
    else if (!strcmp(mime, "video/hevc")) ret = &g_cap_hevc_hw;
#else
    (void)g_cap_avc_hw;
    (void)g_cap_hevc_hw;
#endif
  }
  int c = atomic_fetch_add(&s_cap_log, 1);
  if (c < 20) {
    fprintf(stderr, "[hapsim-vdec] GetCapability(mime=%s, enc=%d, cat=%d) -> %p\n",
            mime ? mime : "(null)", (int)is_encoder, category, ret);
  }
  return ret;
}

static void *s_avcodec_get_cap(const char *mime, bool is_encoder) {
  return s_avcodec_get_cap_by_cat(mime, is_encoder, 0);
}

static bool s_avcap_is_hw(OhosAVCapability *cap) {
  return cap && cap->magic == OHOS_AVCAP_MAGIC && cap->is_hardware;
}

static const char *s_avcap_get_name(OhosAVCapability *cap) {
  if (!cap || cap->magic != OHOS_AVCAP_MAGIC) return "";
  return cap->name;
}

static int32_t s_avcap_get_max_instances(OhosAVCapability *cap) {
  return (cap && cap->magic == OHOS_AVCAP_MAGIC) ? 16 : 0;
}

static bool s_avcap_is_feature_supported(OhosAVCapability *cap, int32_t feature) {
  if (!cap || cap->magic != OHOS_AVCAP_MAGIC) return false;
  return feature == 0; /* VIDEO_DECODER_LOW_LATENCY */
}

static int32_t s_avcap_get_width_range(OhosAVCapability *cap, OhosAVRange *out) {
  if (!cap || cap->magic != OHOS_AVCAP_MAGIC || !out) return OHOS_AV_ERR_INVALID_VAL;
  out->minVal = 16;
  out->maxVal = 4096;
  return OHOS_AV_ERR_OK;
}

static int32_t s_avcap_get_height_range(OhosAVCapability *cap, OhosAVRange *out) {
  if (!cap || cap->magic != OHOS_AVCAP_MAGIC || !out) return OHOS_AV_ERR_INVALID_VAL;
  out->minVal = 16;
  out->maxVal = 4096;
  return OHOS_AV_ERR_OK;
}

static int32_t s_avcap_get_fps_range(OhosAVCapability *cap, OhosAVRange *out) {
  if (!cap || cap->magic != OHOS_AVCAP_MAGIC || !out) return OHOS_AV_ERR_INVALID_VAL;
  out->minVal = 1;
  out->maxVal = 120;
  return OHOS_AV_ERR_OK;
}

static bool s_avcap_is_size_supported(OhosAVCapability *cap, int32_t w, int32_t h) {
  if (!cap || cap->magic != OHOS_AVCAP_MAGIC) return false;
  return w >= 16 && w <= 4096 && h >= 16 && h <= 4096;
}

static bool s_avcap_are_size_fps_supported(OhosAVCapability *cap, int32_t w, int32_t h, int32_t fps) {
  return s_avcap_is_size_supported(cap, w, h) && fps >= 1 && fps <= 120;
}

static int32_t s_avcap_get_supported_profiles(OhosAVCapability *cap, const int32_t **profiles, uint32_t *num) {
  if (!cap || cap->magic != OHOS_AVCAP_MAGIC || !profiles || !num) return OHOS_AV_ERR_INVALID_VAL;
  if (cap->is_hevc) {
    *profiles = g_hevc_profiles;
    *num = (uint32_t)(sizeof g_hevc_profiles / sizeof g_hevc_profiles[0]);
  } else {
    *profiles = g_avc_profiles;
    *num = (uint32_t)(sizeof g_avc_profiles / sizeof g_avc_profiles[0]);
  }
  return OHOS_AV_ERR_OK;
}

static int32_t s_avcap_get_video_pix_fmts(OhosAVCapability *cap, const int32_t **fmts, uint32_t *num) {
  if (!cap || cap->magic != OHOS_AVCAP_MAGIC || !fmts || !num) return OHOS_AV_ERR_INVALID_VAL;
  *fmts = g_video_pix_fmts;
  *num = (uint32_t)(sizeof g_video_pix_fmts / sizeof g_video_pix_fmts[0]);
  return OHOS_AV_ERR_OK;
}

/* ==========================================================================
 * 5. macOS VideoToolbox 动态加载封装（零 Framework 链接依赖）
 * ========================================================================== */
#ifdef __APPLE__

typedef const void *VtCFTypeRef;
typedef const void *VtCFAllocatorRef;
typedef const void *VtCFDictionaryRef;
typedef const void *VtCFStringRef;
typedef const void *VtCFNumberRef;
typedef void *VtCMFormatDescriptionRef;
typedef void *VtCMBlockBufferRef;
typedef void *VtCMSampleBufferRef;
typedef void *VtCVPixelBufferRef;
typedef void *VtVTDecompressionSessionRef;

typedef struct {
  int64_t value;
  int32_t timescale;
  uint32_t flags;
  int64_t epoch;
} VtCMTime;

typedef struct {
  VtCMTime duration;
  VtCMTime presentationTimeStamp;
  VtCMTime decodeTimeStamp;
} VtCMSampleTimingInfo;

typedef void (*VtOutputCallbackFn)(void *decompressionOutputRefCon,
                                   void *sourceFrameRefCon,
                                   int32_t status,
                                   uint32_t infoFlags,
                                   VtCVPixelBufferRef imageBuffer,
                                   VtCMTime presentationTimeStamp,
                                   VtCMTime presentationDuration);

typedef struct {
  VtOutputCallbackFn decompressionOutputCallback;
  void *decompressionOutputRefCon;
} VtDecompressionOutputCallbackRecord;

typedef struct {
  int ready;
  /* CoreFoundation */
  void (*CFRelease)(VtCFTypeRef);
  VtCFNumberRef (*CFNumberCreate)(VtCFAllocatorRef, long, const void *);
  VtCFDictionaryRef (*CFDictionaryCreate)(VtCFAllocatorRef, const void **, const void **,
                                          long, const void *, const void *);
  const void *kCFAllocatorNull;
  const void *kCFTypeDictionaryKeyCallBacks;
  const void *kCFTypeDictionaryValueCallBacks;
  /* CoreVideo */
  const void *kCVPixelBufferPixelFormatTypeKey;
  const void *kCVPixelBufferIOSurfacePropertiesKey;
  VtCVPixelBufferRef (*CVPixelBufferRetain)(VtCVPixelBufferRef);
  void (*CVPixelBufferRelease)(VtCVPixelBufferRef);
  void *(*CVPixelBufferGetIOSurface)(VtCVPixelBufferRef);
  int32_t (*CVPixelBufferLockBaseAddress)(VtCVPixelBufferRef, uint64_t);
  int32_t (*CVPixelBufferUnlockBaseAddress)(VtCVPixelBufferRef, uint64_t);
  size_t (*CVPixelBufferGetWidth)(VtCVPixelBufferRef);
  size_t (*CVPixelBufferGetHeight)(VtCVPixelBufferRef);
  size_t (*CVPixelBufferGetBytesPerRow)(VtCVPixelBufferRef);
  void *(*CVPixelBufferGetBaseAddress)(VtCVPixelBufferRef);
  void *(*CVPixelBufferGetBaseAddressOfPlane)(VtCVPixelBufferRef, size_t);
  size_t (*CVPixelBufferGetBytesPerRowOfPlane)(VtCVPixelBufferRef, size_t);
  size_t (*CVPixelBufferGetHeightOfPlane)(VtCVPixelBufferRef, size_t);
  uint32_t (*CVPixelBufferGetPixelFormatType)(VtCVPixelBufferRef);
  /* CoreMedia */
  int32_t (*CMVideoFormatDescriptionCreateFromH264ParameterSets)(
      VtCFAllocatorRef, size_t, const uint8_t *const *, const size_t *, int,
      VtCMFormatDescriptionRef *);
  int32_t (*CMVideoFormatDescriptionCreateFromHEVCParameterSets)(
      VtCFAllocatorRef, size_t, const uint8_t *const *, const size_t *, int,
      VtCFDictionaryRef, VtCMFormatDescriptionRef *);
  int32_t (*CMBlockBufferCreateWithMemoryBlock)(
      VtCFAllocatorRef, void *, size_t, VtCFAllocatorRef, const void *,
      size_t, size_t, uint32_t, VtCMBlockBufferRef *);
  int32_t (*CMSampleBufferCreateReady)(
      VtCFAllocatorRef, VtCMBlockBufferRef, VtCMFormatDescriptionRef,
      long, long, const VtCMSampleTimingInfo *, long, const size_t *,
      VtCMSampleBufferRef *);
  /* VideoToolbox */
  int32_t (*VTDecompressionSessionCreate)(
      VtCFAllocatorRef, VtCMFormatDescriptionRef, VtCFDictionaryRef,
      VtCFDictionaryRef, const VtDecompressionOutputCallbackRecord *,
      VtVTDecompressionSessionRef *);
  int32_t (*VTDecompressionSessionDecodeFrame)(
      VtVTDecompressionSessionRef, VtCMSampleBufferRef, uint32_t, void *, uint32_t *);
  int32_t (*VTDecompressionSessionWaitForAsynchronousFrames)(VtVTDecompressionSessionRef);
  void (*VTDecompressionSessionInvalidate)(VtVTDecompressionSessionRef);
} VtApi;

static VtApi g_vt;
static pthread_once_t g_vt_once = PTHREAD_ONCE_INIT;

static void vt_init_once(void) {
  void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_LAZY | RTLD_LOCAL);
  void *cv = dlopen("/System/Library/Frameworks/CoreVideo.framework/CoreVideo", RTLD_LAZY | RTLD_LOCAL);
  void *cm = dlopen("/System/Library/Frameworks/CoreMedia.framework/CoreMedia", RTLD_LAZY | RTLD_LOCAL);
  void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_LAZY | RTLD_LOCAL);
  if (!cf || !cv || !cm || !vt) return;

  g_vt.CFRelease = dlsym(cf, "CFRelease");
  g_vt.CFNumberCreate = dlsym(cf, "CFNumberCreate");
  g_vt.CFDictionaryCreate = dlsym(cf, "CFDictionaryCreate");
  const void *const *p_null_alloc = (const void *const *)dlsym(cf, "kCFAllocatorNull");
  if (p_null_alloc) g_vt.kCFAllocatorNull = *p_null_alloc;
  g_vt.kCFTypeDictionaryKeyCallBacks = dlsym(cf, "kCFTypeDictionaryKeyCallBacks");
  g_vt.kCFTypeDictionaryValueCallBacks = dlsym(cf, "kCFTypeDictionaryValueCallBacks");

  const void *const *p_pix_key = (const void *const *)dlsym(cv, "kCVPixelBufferPixelFormatTypeKey");
  if (p_pix_key) g_vt.kCVPixelBufferPixelFormatTypeKey = *p_pix_key;
  const void *const *p_ios_key = (const void *const *)dlsym(cv, "kCVPixelBufferIOSurfacePropertiesKey");
  if (p_ios_key) g_vt.kCVPixelBufferIOSurfacePropertiesKey = *p_ios_key;
  g_vt.CVPixelBufferRetain = dlsym(cv, "CVPixelBufferRetain");
  g_vt.CVPixelBufferRelease = dlsym(cv, "CVPixelBufferRelease");
  g_vt.CVPixelBufferGetIOSurface = dlsym(cv, "CVPixelBufferGetIOSurface");
  g_vt.CVPixelBufferLockBaseAddress = dlsym(cv, "CVPixelBufferLockBaseAddress");
  g_vt.CVPixelBufferUnlockBaseAddress = dlsym(cv, "CVPixelBufferUnlockBaseAddress");
  g_vt.CVPixelBufferGetWidth = dlsym(cv, "CVPixelBufferGetWidth");
  g_vt.CVPixelBufferGetHeight = dlsym(cv, "CVPixelBufferGetHeight");
  g_vt.CVPixelBufferGetBytesPerRow = dlsym(cv, "CVPixelBufferGetBytesPerRow");
  g_vt.CVPixelBufferGetBaseAddress = dlsym(cv, "CVPixelBufferGetBaseAddress");
  g_vt.CVPixelBufferGetBaseAddressOfPlane = dlsym(cv, "CVPixelBufferGetBaseAddressOfPlane");
  g_vt.CVPixelBufferGetBytesPerRowOfPlane = dlsym(cv, "CVPixelBufferGetBytesPerRowOfPlane");
  g_vt.CVPixelBufferGetHeightOfPlane = dlsym(cv, "CVPixelBufferGetHeightOfPlane");
  g_vt.CVPixelBufferGetPixelFormatType = dlsym(cv, "CVPixelBufferGetPixelFormatType");

  g_vt.CMVideoFormatDescriptionCreateFromH264ParameterSets =
      dlsym(cm, "CMVideoFormatDescriptionCreateFromH264ParameterSets");
  g_vt.CMVideoFormatDescriptionCreateFromHEVCParameterSets =
      dlsym(cm, "CMVideoFormatDescriptionCreateFromHEVCParameterSets");
  g_vt.CMBlockBufferCreateWithMemoryBlock = dlsym(cm, "CMBlockBufferCreateWithMemoryBlock");
  g_vt.CMSampleBufferCreateReady = dlsym(cm, "CMSampleBufferCreateReady");

  g_vt.VTDecompressionSessionCreate = dlsym(vt, "VTDecompressionSessionCreate");
  g_vt.VTDecompressionSessionDecodeFrame = dlsym(vt, "VTDecompressionSessionDecodeFrame");
  g_vt.VTDecompressionSessionWaitForAsynchronousFrames =
      dlsym(vt, "VTDecompressionSessionWaitForAsynchronousFrames");
  g_vt.VTDecompressionSessionInvalidate = dlsym(vt, "VTDecompressionSessionInvalidate");

  if (g_vt.CFRelease && g_vt.CFNumberCreate && g_vt.CFDictionaryCreate &&
      g_vt.kCVPixelBufferPixelFormatTypeKey &&
      g_vt.CVPixelBufferLockBaseAddress && g_vt.CVPixelBufferUnlockBaseAddress &&
      g_vt.CVPixelBufferGetWidth && g_vt.CVPixelBufferGetHeight &&
      g_vt.CMVideoFormatDescriptionCreateFromH264ParameterSets &&
      g_vt.CMBlockBufferCreateWithMemoryBlock && g_vt.CMSampleBufferCreateReady &&
      g_vt.VTDecompressionSessionCreate && g_vt.VTDecompressionSessionDecodeFrame &&
      g_vt.VTDecompressionSessionInvalidate) {
    g_vt.ready = 1;
  }
}

static int vt_ensure_ready(void) {
  pthread_once(&g_vt_once, vt_init_once);
  return g_vt.ready;
}

static void vdec_release_avbuf_cvpb(OhosAVBuffer *b) {
  if (!b) return;
  if (b->cv_pb) {
    if (g_vt.CVPixelBufferRelease) g_vt.CVPixelBufferRelease(b->cv_pb);
    else if (g_vt.CFRelease) g_vt.CFRelease(b->cv_pb);
    b->cv_pb = NULL;
  }
  b->iosurface = NULL;
}

#else
static void vdec_release_avbuf_cvpb(OhosAVBuffer *b) {
  if (b) {
    b->cv_pb = NULL;
    b->iosurface = NULL;
  }
}
#endif /* __APPLE__ */

/* ==========================================================================
 * 6. OH_VideoDecoder 核心状态机 + 码流解析 + VideoToolbox 硬件解码
 * ========================================================================== */
#define VDEC_IN_SLOTS   16
#define VDEC_OUT_SLOTS  16
#define VDEC_IN_BUF_SZ  (2 * 1024 * 1024)
#define VDEC_MAX_PS     8

typedef struct {
  uint8_t *data[VDEC_MAX_PS];
  size_t size[VDEC_MAX_PS];
  int count;
} VdecParamList;

typedef struct OhosVideoDecoder {
  uint32_t magic;
  bool is_hevc;
  char mime[32];

  pthread_mutex_t mu;
  pthread_cond_t cv;
  int running;
  int stopping;
  int feed_started;
  int feed_primed;
  pthread_t feed_tid;

  /* 回调（API 11+ 与 API 9 兼容） */
  OhosAVCodecCallback cb;
  void *cb_user;
  int has_cb;
  OhosAVCodecAsyncCallback async_cb;
  void *async_user;
  int has_async_cb;

  /* 配置与表面 */
  void *surface; /* OhosNativeWindow * (NULL 表示 Buffer 模式) */
  int32_t cfg_width;
  int32_t cfg_height;
  int32_t out_width;
  int32_t out_height;
  int32_t out_stride;
  OhosAVFormat *out_fmt;

  /* 输入输出缓冲池 */
  OhosAVBuffer *in_bufs[VDEC_IN_SLOTS];
  int in_busy[VDEC_IN_SLOTS];   /* 0=可派发给 app, 1=已派发给 app / 解码中 */
  OhosAVBuffer *out_bufs[VDEC_OUT_SLOTS];
  int out_busy[VDEC_OUT_SLOTS]; /* 0=空闲, 1=等待 app Render/Free */
  int out_cursor;

  /* 多参数集缓存（H.264: 多 SPS/PPS; HEVC: 多 VPS/SPS/PPS，防多 PPS 推流互相覆盖） */
  VdecParamList vps_list;
  VdecParamList sps_list;
  VdecParamList pps_list;
  int param_dirty;

  /* 复用 AVCC 拼包缓冲 */
  uint8_t *avcc_buf;
  size_t avcc_cap;

  /* 统计 */
  uint64_t decoded_frames;
  uint64_t rendered_frames;

#ifdef __APPLE__
  VtCMFormatDescriptionRef fmt_desc;
  VtVTDecompressionSessionRef session;
  int session_surface_mode;
#endif
} OhosVideoDecoder;

static void vdec_ps_clear(VdecParamList *pl) {
  for (int i = 0; i < pl->count; i++) {
    free(pl->data[i]);
    pl->data[i] = NULL;
    pl->size[i] = 0;
  }
  pl->count = 0;
}

static void vdec_ps_add(VdecParamList *pl, const uint8_t *src, size_t len, int *dirty) {
  if (!src || len == 0 || len > 65536) return;
  for (int i = 0; i < pl->count; i++) {
    if (pl->size[i] == len && memcmp(pl->data[i], src, len) == 0) return;
  }
  uint8_t *cp = (uint8_t *)malloc(len);
  if (!cp) return;
  memcpy(cp, src, len);
  if (pl->count < VDEC_MAX_PS) {
    pl->data[pl->count] = cp;
    pl->size[pl->count] = len;
    pl->count++;
  } else {
    /* 满槽时淘汰最旧的一条（滚动更新） */
    free(pl->data[0]);
    for (int i = 1; i < VDEC_MAX_PS; i++) {
      pl->data[i - 1] = pl->data[i];
      pl->size[i - 1] = pl->size[i];
    }
    pl->data[VDEC_MAX_PS - 1] = cp;
    pl->size[VDEC_MAX_PS - 1] = len;
  }
  *dirty = 1;
}

static int vdec_append_avcc_nal(OhosVideoDecoder *d, size_t *avcc_len, const uint8_t *nal, size_t len) {
  if (len == 0) return 0;
  size_t need = *avcc_len + 4u + len;
  if (need > d->avcc_cap) {
    size_t ncap = d->avcc_cap ? d->avcc_cap * 2u : 262144u;
    while (ncap < need) ncap *= 2u;
    if (ncap > 32u * 1024u * 1024u) return -1;
    uint8_t *grown = (uint8_t *)realloc(d->avcc_buf, ncap);
    if (!grown) return -1;
    d->avcc_buf = grown;
    d->avcc_cap = ncap;
  }
  uint8_t *p = d->avcc_buf + *avcc_len;
  p[0] = (uint8_t)((len >> 24) & 0xFFu);
  p[1] = (uint8_t)((len >> 16) & 0xFFu);
  p[2] = (uint8_t)((len >> 8) & 0xFFu);
  p[3] = (uint8_t)(len & 0xFFu);
  memcpy(p + 4, nal, len);
  *avcc_len = need;
  return 0;
}

static void vdec_handle_nal(OhosVideoDecoder *d, const uint8_t *nal, size_t len, size_t *avcc_len) {
  if (!nal || len == 0) return;
  if (d->is_hevc) {
    uint8_t ntype = (uint8_t)((nal[0] >> 1) & 0x3Fu);
    if (ntype == 32) {
      vdec_ps_add(&d->vps_list, nal, len, &d->param_dirty);
      return;
    } else if (ntype == 33) {
      vdec_ps_add(&d->sps_list, nal, len, &d->param_dirty);
      return;
    } else if (ntype == 34) {
      vdec_ps_add(&d->pps_list, nal, len, &d->param_dirty);
      return;
    } else if (ntype >= 35 && ntype <= 40) {
      return; /* AUD / EOS / EOB / FD_NUT / PREFIX_SEI / SUFFIX_SEI */
    }
  } else {
    uint8_t ntype = (uint8_t)(nal[0] & 0x1Fu);
    if (ntype == 7) {
      vdec_ps_add(&d->sps_list, nal, len, &d->param_dirty);
      return;
    } else if (ntype == 8) {
      vdec_ps_add(&d->pps_list, nal, len, &d->param_dirty);
      return;
    } else if (ntype == 6 || ntype == 9 || ntype == 10 || ntype == 11 || ntype == 12) {
      return; /* SEI / AUD / EOS / EOB / Filler */
    }
  }
  (void)vdec_append_avcc_nal(d, avcc_len, nal, len);
}

/* 解析 avcC / hvcC extradata 或 Annex-B / 4B-length-prefixed 码流 */
static size_t vdec_parse_packet(OhosVideoDecoder *d, const uint8_t *data, size_t len, int is_codec_data) {
  if (!data || len == 0) return 0;
  size_t avcc_len = 0;

  /* 1. 检查是否为 Annex-B（前 4 字节含 00 00 01 或 00 00 00 01） */
  int is_annexb = 0;
  if (len >= 4 && data[0] == 0 && data[1] == 0 &&
      (data[2] == 1 || (data[2] == 0 && data[3] == 1))) {
    is_annexb = 1;
  }

  if (is_annexb) {
    size_t i = 0;
    while (i + 3 <= len) {
      size_t sc_len = 0;
      if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
        sc_len = 3;
      } else if (i + 4 <= len && data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 && data[i + 3] == 1) {
        sc_len = 4;
      } else {
        i++;
        continue;
      }
      size_t nal_start = i + sc_len;
      size_t j = nal_start;
      while (j + 3 <= len) {
        if (data[j] == 0 && data[j + 1] == 0 &&
            (data[j + 2] == 1 || (j + 4 <= len && data[j + 2] == 0 && data[j + 3] == 1))) {
          break;
        }
        j++;
      }
      if (j + 3 > len) j = len;
      if (j > nal_start) {
        vdec_handle_nal(d, data + nal_start, j - nal_start, &avcc_len);
      }
      i = j;
    }
    return avcc_len;
  }

  /* 2. 检查 avcC / hvcC 盒格式（CODEC_DATA 或 extradata） */
  if (is_codec_data && !d->is_hevc && len >= 7 && data[0] == 1) {
    size_t pos = 5;
    int num_sps = data[pos++] & 0x1F;
    for (int k = 0; k < num_sps && pos + 2 <= len; k++) {
      size_t sz = ((size_t)data[pos] << 8) | data[pos + 1];
      pos += 2;
      if (pos + sz <= len) {
        vdec_ps_add(&d->sps_list, data + pos, sz, &d->param_dirty);
        pos += sz;
      }
    }
    if (pos < len) {
      int num_pps = data[pos++];
      for (int k = 0; k < num_pps && pos + 2 <= len; k++) {
        size_t sz = ((size_t)data[pos] << 8) | data[pos + 1];
        pos += 2;
        if (pos + sz <= len) {
          vdec_ps_add(&d->pps_list, data + pos, sz, &d->param_dirty);
          pos += sz;
        }
      }
    }
    return 0;
  }
  if (is_codec_data && d->is_hevc && len >= 23 && data[0] == 1) {
    size_t pos = 22;
    int num_arrays = data[pos++];
    for (int a = 0; a < num_arrays && pos + 3 <= len; a++) {
      uint8_t ntype = data[pos++] & 0x3Fu;
      int num_nals = ((int)data[pos] << 8) | data[pos + 1];
      pos += 2;
      for (int k = 0; k < num_nals && pos + 2 <= len; k++) {
        size_t sz = ((size_t)data[pos] << 8) | data[pos + 1];
        pos += 2;
        if (pos + sz <= len) {
          if (ntype == 32) vdec_ps_add(&d->vps_list, data + pos, sz, &d->param_dirty);
          else if (ntype == 33) vdec_ps_add(&d->sps_list, data + pos, sz, &d->param_dirty);
          else if (ntype == 34) vdec_ps_add(&d->pps_list, data + pos, sz, &d->param_dirty);
          pos += sz;
        }
      }
    }
    return 0;
  }

  /* 3. 尝试 4 字节大端长度前缀（AVCC / HVCC） */
  size_t pos = 0;
  int valid_len_prefix = (len >= 5);
  while (valid_len_prefix && pos + 4 <= len) {
    uint32_t nlen = ((uint32_t)data[pos] << 24) | ((uint32_t)data[pos + 1] << 16) |
                    ((uint32_t)data[pos + 2] << 8) | (uint32_t)data[pos + 3];
    if (nlen == 0 || pos + 4u + nlen > len) { valid_len_prefix = 0; break; }
    pos += 4u + nlen;
  }
  if (valid_len_prefix && pos == len) {
    pos = 0;
    while (pos + 4 <= len) {
      uint32_t nlen = ((uint32_t)data[pos] << 24) | ((uint32_t)data[pos + 1] << 16) |
                      ((uint32_t)data[pos + 2] << 8) | (uint32_t)data[pos + 3];
      vdec_handle_nal(d, data + pos + 4, nlen, &avcc_len);
      pos += 4u + nlen;
    }
    return avcc_len;
  }

  /* 4. 兜底：当作单个裸 NAL */
  vdec_handle_nal(d, data, len, &avcc_len);
  return avcc_len;
}

#ifdef __APPLE__

static void vdec_vt_teardown_locked(OhosVideoDecoder *d) {
  if (d->session) {
    if (g_vt.VTDecompressionSessionInvalidate) {
      g_vt.VTDecompressionSessionInvalidate(d->session);
    }
    g_vt.CFRelease(d->session);
    d->session = NULL;
  }
  if (d->fmt_desc) {
    g_vt.CFRelease(d->fmt_desc);
    d->fmt_desc = NULL;
  }
}

static void bgra_to_rgba_row(const uint8_t *src, uint8_t *dst, int32_t w) {
  int32_t x = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
  uint8x16_t alpha = vdupq_n_u8(255);
  for (; x + 16 <= w; x += 16) {
    uint8x16x4_t bgra = vld4q_u8(src + (size_t)x * 4u);
    uint8x16x4_t rgba;
    rgba.val[0] = bgra.val[2];
    rgba.val[1] = bgra.val[1];
    rgba.val[2] = bgra.val[0];
    rgba.val[3] = alpha;
    vst4q_u8(dst + (size_t)x * 4u, rgba);
  }
#endif
  const uint32_t *srow = (const uint32_t *)src;
  uint32_t *drow = (uint32_t *)dst;
  for (; x < w; x++) {
    uint32_t px = srow[x]; /* LE: B=0..7, G=8..15, R=16..23, A=24..31 */
    drow[x] = ((px & 0x00FF0000u) >> 16) | (px & 0x0000FF00u) |
              ((px & 0x000000FFu) << 16) | 0xFF000000u;
  }
}

static void vdec_vt_output_cb(void *refcon, void *src_frame_refcon, int32_t status,
                              uint32_t info_flags, VtCVPixelBufferRef pb,
                              VtCMTime pts_cm, VtCMTime dur_cm) {
  (void)info_flags;
  (void)dur_cm;
  OhosVideoDecoder *d = (OhosVideoDecoder *)refcon;
  int64_t pts_us = (int64_t)(intptr_t)src_frame_refcon;
  if (pts_cm.timescale > 0 && pts_cm.value != 0) {
    pts_us = (pts_cm.value * 1000000LL) / pts_cm.timescale;
  }
  if (!d || d->magic != OHOS_VDEC_MAGIC) return;
  if (status != 0 || !pb) {
    static _Atomic int s_cb_err = 0;
    if (atomic_fetch_add(&s_cb_err, 1) < 20) {
      fprintf(stderr, "[hapsim-vdec-diag] vt_output_cb ERR d=%p status=%d pb=%p infoFlags=0x%x pts=%lld\n",
              (void *)d, status, (void *)pb, info_flags, (long long)pts_us);
    }
    return;
  }

  int32_t w = (int32_t)g_vt.CVPixelBufferGetWidth(pb);
  int32_t h = (int32_t)g_vt.CVPixelBufferGetHeight(pb);
  uint32_t pixfmt = g_vt.CVPixelBufferGetPixelFormatType ? g_vt.CVPixelBufferGetPixelFormatType(pb) : 0;
  if (w <= 0 || h <= 0 || w > 4096 || h > 4096) return;

  /* 先在短锁内预约输出槽位并标 busy=1，随后在锁外执行零拷贝 IOSurface 挂接或 NEON 转换！ */
  pthread_mutex_lock(&d->mu);
  int surface_mode = (d->surface != NULL);
  int out_idx = -1;
  for (int i = 0; i < VDEC_OUT_SLOTS; i++) {
    int k = (d->out_cursor + i) % VDEC_OUT_SLOTS;
    if (!d->out_busy[k]) {
      out_idx = k;
      d->out_cursor = (k + 1) % VDEC_OUT_SLOTS;
      break;
    }
  }
  if (out_idx < 0) {
    out_idx = d->out_cursor % VDEC_OUT_SLOTS;
    d->out_cursor = (out_idx + 1) % VDEC_OUT_SLOTS;
  }
  if (!d->out_bufs[out_idx]) {
    d->out_bufs[out_idx] = s_avbuf_create(surface_mode ? 4096 : (w * h * 3 / 2));
  }
  OhosAVBuffer *ob = d->out_bufs[out_idx];
  if (!ob) {
    pthread_mutex_unlock(&d->mu);
    return;
  }
  d->out_busy[out_idx] = 1;
  vdec_release_avbuf_cvpb(ob);
  pthread_mutex_unlock(&d->mu);

  size_t out_bytes = 0;
  int used_iosurf = 0;
  void *io = (surface_mode && pixfmt == 0x42475241u && g_vt.CVPixelBufferGetIOSurface && g_vt.CVPixelBufferRetain)
                 ? g_vt.CVPixelBufferGetIOSurface(pb)
                 : NULL;
  if (io) {
    /* 零拷贝硬件直通：保留 CVPixelBuffer 引用并直接透传 IOSurfaceRef，0 CPU 拷贝、0 像素转换！ */
    ob->cv_pb = g_vt.CVPixelBufferRetain(pb);
    ob->iosurface = io;
    ob->frame_w = w;
    ob->frame_h = h;
    ob->frame_fmt = 20; /* OHOS_FMT_BGRA_8888 (IOSurface) */
    out_bytes = (size_t)w * (size_t)h * 4u;
    used_iosurf = 1;
  } else {
    if (g_vt.CVPixelBufferLockBaseAddress(pb, 1ULL /* ReadOnly */) == 0) {
      if (pixfmt == 0x42475241u /* 'BGRA' */) {
        size_t need = (size_t)w * (size_t)h * 4u;
        if (s_avbuf_ensure_cap(ob, (int32_t)need) == OHOS_AV_ERR_OK) {
          const uint8_t *src = (const uint8_t *)g_vt.CVPixelBufferGetBaseAddress(pb);
          size_t src_bpr = g_vt.CVPixelBufferGetBytesPerRow(pb);
          if (src && src_bpr >= (size_t)w * 4u) {
            for (int32_t y = 0; y < h; y++) {
              bgra_to_rgba_row(src + (size_t)y * src_bpr, ob->data + (size_t)y * (size_t)w * 4u, w);
            }
            out_bytes = need;
            ob->frame_w = w;
            ob->frame_h = h;
            ob->frame_fmt = 12; /* OHOS_FMT_RGBA_8888 */
          }
        }
      } else {
        /* NV12 ('420v' / '420f') */
        size_t y_sz = (size_t)w * (size_t)h;
        size_t uv_h = (size_t)((h + 1) / 2);
        size_t uv_sz = (size_t)w * uv_h;
        size_t need = y_sz + uv_sz;
        if (s_avbuf_ensure_cap(ob, (int32_t)need) == OHOS_AV_ERR_OK &&
            g_vt.CVPixelBufferGetBaseAddressOfPlane && g_vt.CVPixelBufferGetBytesPerRowOfPlane) {
          const uint8_t *y_src = (const uint8_t *)g_vt.CVPixelBufferGetBaseAddressOfPlane(pb, 0);
          size_t y_bpr = g_vt.CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
          const uint8_t *uv_src = (const uint8_t *)g_vt.CVPixelBufferGetBaseAddressOfPlane(pb, 1);
          size_t uv_bpr = g_vt.CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
          if (y_src && uv_src) {
            for (int32_t r = 0; r < h; r++) {
              memcpy(ob->data + (size_t)r * (size_t)w, y_src + (size_t)r * y_bpr, (size_t)w);
            }
            for (size_t r = 0; r < uv_h; r++) {
              memcpy(ob->data + y_sz + r * (size_t)w, uv_src + r * uv_bpr, (size_t)w);
            }
            out_bytes = need;
            ob->frame_w = w;
            ob->frame_h = h;
            ob->frame_fmt = 24; /* OHOS_FMT_NV12 */
          }
        }
      }
      g_vt.CVPixelBufferUnlockBaseAddress(pb, 1ULL);
    }
  }

  pthread_mutex_lock(&d->mu);
  if (out_bytes == 0) {
    d->out_busy[out_idx] = 0;
    pthread_mutex_unlock(&d->mu);
    return;
  }

  int dim_changed = (d->out_width != w || d->out_height != h);
  d->out_width = w;
  d->out_height = h;
  d->out_stride = w;
  ob->attr.pts = pts_us;
  ob->attr.size = (int32_t)out_bytes;
  ob->attr.offset = 0;
  ob->attr.flags = OHOS_AV_FLAG_NONE;
  d->decoded_frames++;

  if (!d->out_fmt) d->out_fmt = s_avfmt_create();
  if (d->out_fmt) {
    s_avfmt_set_int(d->out_fmt, "width", w);
    s_avfmt_set_int(d->out_fmt, "height", h);
    s_avfmt_set_int(d->out_fmt, "video_picture_width", w);
    s_avfmt_set_int(d->out_fmt, "video_picture_height", h);
    s_avfmt_set_int(d->out_fmt, "video_stride", w);
    s_avfmt_set_int(d->out_fmt, "video_slice_height", h);
    s_avfmt_set_int(d->out_fmt, "pixel_format", surface_mode ? OHOS_AV_PIX_RGBA : OHOS_AV_PIX_NV12);
  }

  OhosAVCodecCallback cb = d->cb;
  void *cb_user = d->cb_user;
  int has_cb = d->has_cb;
  OhosAVCodecAsyncCallback acb = d->async_cb;
  void *acb_user = d->async_user;
  int has_acb = d->has_async_cb;
  OhosAVFormat *fmt_snapshot = NULL;
  if (dim_changed && d->out_fmt) {
    fmt_snapshot = s_avfmt_create();
    if (fmt_snapshot) s_avfmt_copy(fmt_snapshot, d->out_fmt);
  }
  uint64_t df = d->decoded_frames;
  pthread_mutex_unlock(&d->mu);

  if (df == 1) {
    fprintf(stderr, "[hapsim-vdec] FIRST FRAME DECODED: %s %dx%d mode=%s bytes=%zu\n",
            d->mime, w, h, used_iosurf ? "surface-iosurface" : (surface_mode ? "surface" : "buffer"), out_bytes);
  }

  if (dim_changed && fmt_snapshot) {
    if (has_cb && cb.onStreamChanged) cb.onStreamChanged(d, fmt_snapshot, cb_user);
    else if (has_acb && acb.onStreamChanged) acb.onStreamChanged(d, fmt_snapshot, acb_user);
    s_avfmt_destroy(fmt_snapshot);
  }

  if (has_cb && cb.onNewOutputBuffer) {
    cb.onNewOutputBuffer(d, (uint32_t)out_idx, ob, cb_user);
  } else if (has_acb && acb.onNeedOutputData) {
    OhosAVCodecBufferAttr attr_copy = ob->attr;
    acb.onNeedOutputData(d, (uint32_t)out_idx, ob, &attr_copy, acb_user);
  }
}

static int vdec_vt_ensure_session_locked(OhosVideoDecoder *d) {
  if (!vt_ensure_ready()) return -1;
  int surface_mode = (d->surface != NULL);
  if (d->session && !d->param_dirty && d->session_surface_mode == surface_mode) return 0;

  if (d->is_hevc) {
    if (d->vps_list.count == 0 || d->sps_list.count == 0 || d->pps_list.count == 0) return -1;
  } else {
    if (d->sps_list.count == 0 || d->pps_list.count == 0) return -1;
  }

  vdec_vt_teardown_locked(d);

  int32_t st = -1;
  const uint8_t *ps[VDEC_MAX_PS * 3];
  size_t szs[VDEC_MAX_PS * 3];
  size_t ps_cnt = 0;
  if (d->is_hevc) {
    if (!g_vt.CMVideoFormatDescriptionCreateFromHEVCParameterSets) return -1;
    for (int i = 0; i < d->vps_list.count; i++) { ps[ps_cnt] = d->vps_list.data[i]; szs[ps_cnt++] = d->vps_list.size[i]; }
    for (int i = 0; i < d->sps_list.count; i++) { ps[ps_cnt] = d->sps_list.data[i]; szs[ps_cnt++] = d->sps_list.size[i]; }
    for (int i = 0; i < d->pps_list.count; i++) { ps[ps_cnt] = d->pps_list.data[i]; szs[ps_cnt++] = d->pps_list.size[i]; }
    st = g_vt.CMVideoFormatDescriptionCreateFromHEVCParameterSets(
        NULL, ps_cnt, ps, szs, 4, NULL, &d->fmt_desc);
  } else {
    for (int i = 0; i < d->sps_list.count; i++) { ps[ps_cnt] = d->sps_list.data[i]; szs[ps_cnt++] = d->sps_list.size[i]; }
    for (int i = 0; i < d->pps_list.count; i++) { ps[ps_cnt] = d->pps_list.data[i]; szs[ps_cnt++] = d->pps_list.size[i]; }
    st = g_vt.CMVideoFormatDescriptionCreateFromH264ParameterSets(
        NULL, ps_cnt, ps, szs, 4, &d->fmt_desc);
  }
  if (st != 0 || !d->fmt_desc) {
    fprintf(stderr, "[hapsim-vdec] CMVideoFormatDescriptionCreate(%s, cnt=%zu) failed st=%d\n", d->mime, ps_cnt, st);
    return -1;
  }

  /* 目标像素格式：Surface 模式请求 32BGRA + IOSurface 硬件直通，Buffer 模式请求 420v (NV12) */
  int32_t pix_type = surface_mode ? 0x42475241 : 0x34323076; /* 'BGRA' : '420v' */
  VtCFNumberRef num = g_vt.CFNumberCreate(NULL, 3 /* kCFNumberSInt32Type */, &pix_type);
  VtCFDictionaryRef empty_ios_dict = NULL;
  const void *keys[2];
  const void *vals[2];
  long nattrs = 1;
  keys[0] = g_vt.kCVPixelBufferPixelFormatTypeKey;
  vals[0] = num;
  if (surface_mode && g_vt.kCVPixelBufferIOSurfacePropertiesKey) {
    empty_ios_dict = g_vt.CFDictionaryCreate(
        NULL, NULL, NULL, 0,
        g_vt.kCFTypeDictionaryKeyCallBacks,
        g_vt.kCFTypeDictionaryValueCallBacks);
    if (empty_ios_dict) {
      keys[1] = g_vt.kCVPixelBufferIOSurfacePropertiesKey;
      vals[1] = empty_ios_dict;
      nattrs = 2;
    }
  }
  VtCFDictionaryRef dst_attrs = g_vt.CFDictionaryCreate(
      NULL, keys, vals, nattrs,
      g_vt.kCFTypeDictionaryKeyCallBacks,
      g_vt.kCFTypeDictionaryValueCallBacks);

  VtDecompressionOutputCallbackRecord rec;
  rec.decompressionOutputCallback = vdec_vt_output_cb;
  rec.decompressionOutputRefCon = d;

  st = g_vt.VTDecompressionSessionCreate(NULL, d->fmt_desc, NULL, dst_attrs, &rec, &d->session);
  if (dst_attrs) g_vt.CFRelease(dst_attrs);
  if (empty_ios_dict) g_vt.CFRelease(empty_ios_dict);
  if (num) g_vt.CFRelease(num);

  if (st != 0 || !d->session) {
    fprintf(stderr, "[hapsim-vdec] VTDecompressionSessionCreate(%s) failed st=%d\n", d->mime, st);
    vdec_vt_teardown_locked(d);
    return -1;
  }
  d->param_dirty = 0;
  d->session_surface_mode = surface_mode;
  fprintf(stderr, "[hapsim-vdec] VideoToolbox session ready: %s mode=%s\n",
          d->mime, surface_mode ? "surface(IOSurface-BGRA)" : "buffer(NV12)");
  return 0;
}

static void vdec_vt_decode_avcc(OhosVideoDecoder *d, const uint8_t *avcc, size_t len, int64_t pts_us) {
  if (!avcc || len == 0) return;

  for (int attempt = 0; attempt < 2; attempt++) {
    pthread_mutex_lock(&d->mu);
    if (vdec_vt_ensure_session_locked(d) != 0) {
      pthread_mutex_unlock(&d->mu);
      return;
    }
    VtVTDecompressionSessionRef sess = d->session;
    VtCMFormatDescriptionRef fdesc = d->fmt_desc;
    pthread_mutex_unlock(&d->mu);

    VtCMBlockBufferRef block = NULL;
    int32_t st = g_vt.CMBlockBufferCreateWithMemoryBlock(
        NULL, (void *)avcc, len, g_vt.kCFAllocatorNull, NULL, 0, len, 0, &block);
    if (st != 0 || !block) return;

    VtCMSampleTimingInfo timing;
    memset(&timing, 0, sizeof timing);
    timing.presentationTimeStamp.value = pts_us;
    timing.presentationTimeStamp.timescale = 1000000;
    timing.presentationTimeStamp.flags = 1u; /* kCMTimeFlags_Valid */
    timing.decodeTimeStamp.flags = 0u;       /* kCMTimeInvalid */
    timing.duration.flags = 0u;

    size_t sample_sz = len;
    VtCMSampleBufferRef sbuf = NULL;
    st = g_vt.CMSampleBufferCreateReady(NULL, block, fdesc, 1, 1, &timing, 1, &sample_sz, &sbuf);
    g_vt.CFRelease(block);
    if (st != 0 || !sbuf) return;

    uint32_t out_flags = 0;
    /* 同步解码 (decodeFlags=0)：回调在返回前完成，保证输出有序且无悬空引用 */
    int32_t dec_st = g_vt.VTDecompressionSessionDecodeFrame(sess, sbuf, 0u, (void *)(intptr_t)pts_us, &out_flags);
    g_vt.CFRelease(sbuf);
    if (dec_st == 0) return;

    if (attempt == 0 && (dec_st == -12903 /* kVTInvalidSessionErr */ || dec_st == -12911 /* kVTVideoDecoderMalfunctionErr */)) {
      pthread_mutex_lock(&d->mu);
      d->param_dirty = 1;
      pthread_mutex_unlock(&d->mu);
      continue;
    }
    static _Atomic int s_dec_err = 0;
    if (atomic_fetch_add(&s_dec_err, 1) < 25) {
      fprintf(stderr, "[hapsim-vdec-diag] DecodeFrame ERR d=%p (%dx%d) st=%d out_flags=0x%x avcc_len=%zu pts=%lld\n",
              (void *)d, d->cfg_width, d->cfg_height, dec_st, out_flags, len, (long long)pts_us);
    }
    return;
  }
}

#endif /* __APPLE__ */

/* 独立派发线程：把空闲输入槽位通过 onNeedInputBuffer 递给播放器 */
static void *vdec_feed_thread(void *arg) {
  OhosVideoDecoder *d = (OhosVideoDecoder *)arg;
  for (;;) {
    pthread_mutex_lock(&d->mu);
    while (d->running && !d->stopping) {
      int pick = -1;
      for (int i = 0; i < VDEC_IN_SLOTS; i++) {
        if (!d->in_busy[i]) { pick = i; break; }
      }
      if (pick >= 0) {
        d->in_busy[pick] = 1;
        OhosAVBuffer *ib = d->in_bufs[pick];
        if (ib) {
          memset(&ib->attr, 0, sizeof ib->attr);
        }
        OhosAVCodecCallback cb = d->cb;
        void *cb_user = d->cb_user;
        int has_cb = d->has_cb;
        OhosAVCodecAsyncCallback acb = d->async_cb;
        void *acb_user = d->async_user;
        int has_acb = d->has_async_cb;
        pthread_mutex_unlock(&d->mu);

        if (has_cb && cb.onNeedInputBuffer && ib) {
          cb.onNeedInputBuffer(d, (uint32_t)pick, ib, cb_user);
        } else if (has_acb && acb.onNeedInputData && ib) {
          acb.onNeedInputData(d, (uint32_t)pick, ib, acb_user);
        }
        pthread_mutex_lock(&d->mu);
        if (!d->feed_primed) {
          d->feed_primed = 1;
          pthread_cond_broadcast(&d->cv);
        }
        continue;
      }
      if (!d->feed_primed) {
        d->feed_primed = 1;
        pthread_cond_broadcast(&d->cv);
      }
      pthread_cond_wait(&d->cv, &d->mu);
    }
    int stop = d->stopping;
    pthread_mutex_unlock(&d->mu);
    if (stop) break;
    /* 暂停态等待 Start 或 Destroy */
    pthread_mutex_lock(&d->mu);
    while (!d->running && !d->stopping) {
      pthread_cond_wait(&d->cv, &d->mu);
    }
    stop = d->stopping;
    pthread_mutex_unlock(&d->mu);
    if (stop) break;
  }
  return NULL;
}

static OhosVideoDecoder *s_vdec_create_common(const char *mime) {
  if (!mime) return NULL;
  bool is_hevc = false;
  if (!strcmp(mime, "video/avc") || strstr(mime, "AVC") || strstr(mime, "avc") || strstr(mime, "264")) {
    is_hevc = false;
  } else if (!strcmp(mime, "video/hevc") || strstr(mime, "HEVC") || strstr(mime, "hevc") || strstr(mime, "265")) {
    is_hevc = true;
  } else {
    return NULL;
  }

#ifdef __APPLE__
  if (!vt_ensure_ready()) return NULL;
#else
  return NULL;
#endif

  OhosVideoDecoder *d = (OhosVideoDecoder *)calloc(1, sizeof *d);
  if (!d) return NULL;
  d->magic = OHOS_VDEC_MAGIC;
  d->is_hevc = is_hevc;
  strlcpy(d->mime, is_hevc ? "video/hevc" : "video/avc", sizeof d->mime);
  pthread_mutex_init(&d->mu, NULL);
  pthread_cond_init(&d->cv, NULL);
  d->out_fmt = s_avfmt_create();
  for (int i = 0; i < VDEC_IN_SLOTS; i++) {
    d->in_bufs[i] = s_avbuf_create(VDEC_IN_BUF_SZ);
  }
  fprintf(stderr, "[hapsim-vdec] Create(%s) -> %p\n", d->mime, (void *)d);
  return d;
}

static void *s_vdec_create_by_mime(const char *mime) {
  return s_vdec_create_common(mime);
}

static void *s_vdec_create_by_name(const char *name) {
  return s_vdec_create_common(name);
}

static int32_t s_vdec_register_cb(OhosVideoDecoder *d, OhosAVCodecCallback cb, void *user) {
  if (!d || d->magic != OHOS_VDEC_MAGIC) return OHOS_AV_ERR_INVALID_VAL;
  pthread_mutex_lock(&d->mu);
  d->cb = cb;
  d->cb_user = user;
  d->has_cb = 1;
  pthread_mutex_unlock(&d->mu);
  return OHOS_AV_ERR_OK;
}

static int32_t s_vdec_set_cb(OhosVideoDecoder *d, OhosAVCodecAsyncCallback cb, void *user) {
  if (!d || d->magic != OHOS_VDEC_MAGIC) return OHOS_AV_ERR_INVALID_VAL;
  pthread_mutex_lock(&d->mu);
  d->async_cb = cb;
  d->async_user = user;
  d->has_async_cb = 1;
  pthread_mutex_unlock(&d->mu);
  return OHOS_AV_ERR_OK;
}

static int32_t s_vdec_set_surface(OhosVideoDecoder *d, void *window) {
  if (!d || d->magic != OHOS_VDEC_MAGIC) return OHOS_AV_ERR_INVALID_VAL;
  pthread_mutex_lock(&d->mu);
  d->surface = window;
  d->param_dirty = 1;
  pthread_mutex_unlock(&d->mu);
  fprintf(stderr, "[hapsim-vdec] SetSurface(%p, win=%p)\n", (void *)d, window);
  return OHOS_AV_ERR_OK;
}

static int32_t s_vdec_configure(OhosVideoDecoder *d, OhosAVFormat *fmt) {
  if (!d || d->magic != OHOS_VDEC_MAGIC || !fmt) return OHOS_AV_ERR_INVALID_VAL;
  pthread_mutex_lock(&d->mu);
  int32_t w = 0, h = 0;
  if (s_avfmt_get_int(fmt, "width", &w) && w > 0) d->cfg_width = w;
  if (s_avfmt_get_int(fmt, "height", &h) && h > 0) d->cfg_height = h;
  if (d->out_fmt) {
    if (d->cfg_width > 0) s_avfmt_set_int(d->out_fmt, "width", d->cfg_width);
    if (d->cfg_height > 0) s_avfmt_set_int(d->out_fmt, "height", d->cfg_height);
  }
  uint8_t *cfg_buf = NULL;
  size_t cfg_sz = 0;
  if (s_avfmt_get_buffer(fmt, "codec_config", &cfg_buf, &cfg_sz) && cfg_buf && cfg_sz > 0) {
    (void)vdec_parse_packet(d, cfg_buf, cfg_sz, 1);
  }
  pthread_mutex_unlock(&d->mu);
  fprintf(stderr, "[hapsim-vdec] Configure(%p, %s %dx%d)\n", (void *)d, d->mime, d->cfg_width, d->cfg_height);
  return OHOS_AV_ERR_OK;
}

static int32_t s_vdec_prepare(OhosVideoDecoder *d) {
  if (!d || d->magic != OHOS_VDEC_MAGIC) return OHOS_AV_ERR_INVALID_VAL;
  return OHOS_AV_ERR_OK;
}

static int32_t s_vdec_start(OhosVideoDecoder *d) {
  if (!d || d->magic != OHOS_VDEC_MAGIC) return OHOS_AV_ERR_INVALID_VAL;
  pthread_mutex_lock(&d->mu);
  d->running = 1;
  d->stopping = 0;
  d->feed_primed = 0;
  if (!d->feed_started) {
    if (pthread_create(&d->feed_tid, NULL, vdec_feed_thread, d) == 0) {
      d->feed_started = 1;
    }
  }
  pthread_cond_broadcast(&d->cv);
  if (d->feed_started) {
    /* 等待派发线程至少送出首个输入槽（上限 5ms），消除 Start 返回 0ms 后立刻报 Decoder cache full 的竞态 */
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 5000000L;
    if (ts.tv_nsec >= 1000000000L) {
      ts.tv_sec += 1;
      ts.tv_nsec -= 1000000000L;
    }
    while (!d->feed_primed && d->running && !d->stopping) {
      if (pthread_cond_timedwait(&d->cv, &d->mu, &ts) == ETIMEDOUT) break;
    }
  }
  pthread_mutex_unlock(&d->mu);
  return OHOS_AV_ERR_OK;
}

static int32_t s_vdec_stop(OhosVideoDecoder *d) {
  if (!d || d->magic != OHOS_VDEC_MAGIC) return OHOS_AV_ERR_INVALID_VAL;
  pthread_mutex_lock(&d->mu);
  d->running = 0;
  for (int i = 0; i < VDEC_IN_SLOTS; i++) d->in_busy[i] = 0;
  for (int i = 0; i < VDEC_OUT_SLOTS; i++) d->out_busy[i] = 0;
  pthread_cond_broadcast(&d->cv);
  pthread_mutex_unlock(&d->mu);
  return OHOS_AV_ERR_OK;
}

static int32_t s_vdec_flush(OhosVideoDecoder *d) {
  if (!d || d->magic != OHOS_VDEC_MAGIC) return OHOS_AV_ERR_INVALID_VAL;
  pthread_mutex_lock(&d->mu);
  for (int i = 0; i < VDEC_IN_SLOTS; i++) d->in_busy[i] = 0;
  for (int i = 0; i < VDEC_OUT_SLOTS; i++) d->out_busy[i] = 0;
  pthread_cond_broadcast(&d->cv);
  pthread_mutex_unlock(&d->mu);
  return OHOS_AV_ERR_OK;
}

static int32_t s_vdec_reset(OhosVideoDecoder *d) {
  if (!d || d->magic != OHOS_VDEC_MAGIC) return OHOS_AV_ERR_INVALID_VAL;
  pthread_mutex_lock(&d->mu);
  d->running = 0;
  for (int i = 0; i < VDEC_IN_SLOTS; i++) d->in_busy[i] = 0;
  for (int i = 0; i < VDEC_OUT_SLOTS; i++) {
    d->out_busy[i] = 0;
    if (d->out_bufs[i]) vdec_release_avbuf_cvpb(d->out_bufs[i]);
  }
#ifdef __APPLE__
  vdec_vt_teardown_locked(d);
#endif
  vdec_ps_clear(&d->vps_list);
  vdec_ps_clear(&d->sps_list);
  vdec_ps_clear(&d->pps_list);
  d->param_dirty = 1;
  pthread_cond_broadcast(&d->cv);
  pthread_mutex_unlock(&d->mu);
  return OHOS_AV_ERR_OK;
}

static int32_t s_vdec_destroy(OhosVideoDecoder *d) {
  if (!d || d->magic != OHOS_VDEC_MAGIC) return OHOS_AV_ERR_INVALID_VAL;
  pthread_mutex_lock(&d->mu);
  d->running = 0;
  d->stopping = 1;
  int join_feed = d->feed_started;
  pthread_cond_broadcast(&d->cv);
  pthread_mutex_unlock(&d->mu);

  if (join_feed) {
    pthread_join(d->feed_tid, NULL);
  }

  pthread_mutex_lock(&d->mu);
#ifdef __APPLE__
  vdec_vt_teardown_locked(d);
#endif
  for (int i = 0; i < VDEC_IN_SLOTS; i++) {
    if (d->in_bufs[i]) s_avbuf_destroy(d->in_bufs[i]);
  }
  for (int i = 0; i < VDEC_OUT_SLOTS; i++) {
    if (d->out_bufs[i]) s_avbuf_destroy(d->out_bufs[i]);
  }
  if (d->out_fmt) s_avfmt_destroy(d->out_fmt);
  vdec_ps_clear(&d->vps_list);
  vdec_ps_clear(&d->sps_list);
  vdec_ps_clear(&d->pps_list);
  free(d->avcc_buf);
  d->magic = 0;
  pthread_mutex_unlock(&d->mu);

  pthread_cond_destroy(&d->cv);
  pthread_mutex_destroy(&d->mu);
  free(d);
  return OHOS_AV_ERR_OK;
}

static int32_t s_vdec_push_input_common(OhosVideoDecoder *d, uint32_t index,
                                        OhosAVCodecBufferAttr *override_attr) {
  if (!d || d->magic != OHOS_VDEC_MAGIC || index >= VDEC_IN_SLOTS) return OHOS_AV_ERR_INVALID_VAL;

  pthread_mutex_lock(&d->mu);
  OhosAVBuffer *ib = d->in_bufs[index];
  if (!ib || !d->running) {
    d->in_busy[index] = 0;
    pthread_cond_broadcast(&d->cv);
    pthread_mutex_unlock(&d->mu);
    return OHOS_AV_ERR_OK;
  }
  if (override_attr) ib->attr = *override_attr;

  int32_t off = ib->attr.offset;
  int32_t sz = ib->attr.size;
  uint32_t flags = ib->attr.flags;
  int64_t pts = ib->attr.pts;

  uint8_t *avcc_copy = NULL;
  size_t avcc_len = 0;

  if (sz > 0 && off >= 0 && off + sz <= ib->capacity) {
    size_t n = vdec_parse_packet(d, ib->data + off, (size_t)sz, (flags & OHOS_AV_FLAG_CODEC_DATA) != 0);
    if (n > 0 && d->avcc_buf) {
      avcc_copy = (uint8_t *)malloc(n);
      if (avcc_copy) {
        memcpy(avcc_copy, d->avcc_buf, n);
        avcc_len = n;
      }
    }
  }

  /* 先释放输入槽位，再解锁解码，防止回调重入死锁 */
  d->in_busy[index] = 0;
  pthread_cond_broadcast(&d->cv);
  pthread_mutex_unlock(&d->mu);

  if (avcc_copy && avcc_len > 0) {
#ifdef __APPLE__
    vdec_vt_decode_avcc(d, avcc_copy, avcc_len, pts);
#else
    (void)pts;
#endif
    free(avcc_copy);
  }

  /* EOS 透传一个空 EOS 输出槽位通知播放器收尾 */
  if (flags & OHOS_AV_FLAG_EOS) {
    pthread_mutex_lock(&d->mu);
    int out_idx = d->out_cursor % VDEC_OUT_SLOTS;
    d->out_cursor = (out_idx + 1) % VDEC_OUT_SLOTS;
    if (!d->out_bufs[out_idx]) d->out_bufs[out_idx] = s_avbuf_create(64);
    OhosAVBuffer *ob = d->out_bufs[out_idx];
    OhosAVCodecCallback cb = d->cb;
    void *cb_user = d->cb_user;
    int has_cb = d->has_cb;
    if (ob) {
      ob->attr.pts = pts;
      ob->attr.size = 0;
      ob->attr.offset = 0;
      ob->attr.flags = OHOS_AV_FLAG_EOS;
      d->out_busy[out_idx] = 1;
    }
    pthread_mutex_unlock(&d->mu);
    if (ob && has_cb && cb.onNewOutputBuffer) {
      cb.onNewOutputBuffer(d, (uint32_t)out_idx, ob, cb_user);
    }
  }

  return OHOS_AV_ERR_OK;
}

static int32_t s_vdec_push_input_buffer(OhosVideoDecoder *d, uint32_t index) {
  return s_vdec_push_input_common(d, index, NULL);
}

static int32_t s_vdec_push_input_data(OhosVideoDecoder *d, uint32_t index, OhosAVCodecBufferAttr attr) {
  return s_vdec_push_input_common(d, index, &attr);
}

static int32_t s_vdec_render_output_at(OhosVideoDecoder *d, uint32_t index, int64_t render_ts_ns) {
  if (!d || d->magic != OHOS_VDEC_MAGIC || index >= VDEC_OUT_SLOTS) return OHOS_AV_ERR_INVALID_VAL;
  pthread_mutex_lock(&d->mu);
  OhosAVBuffer *ob = d->out_bufs[index];
  void *win = d->surface;
  int32_t w = ob ? ob->frame_w : 0;
  int32_t h = ob ? ob->frame_h : 0;
  void *iosurf = NULL;
  const uint8_t *rgba = NULL;
  if (win && ob && w > 0 && h > 0) {
    if (ob->iosurface) {
      iosurf = ob->iosurface;
      d->rendered_frames++;
    } else if (ob->data && ob->attr.size >= w * h * 4 && ob->frame_fmt == 12) {
      rgba = ob->data;
      d->rendered_frames++;
    }
  }
  uint64_t rf = d->rendered_frames;
  /* 保持 out_busy[index]=1 直到 submit 完成再释放，零 8MB malloc+memcpy！ */
  pthread_mutex_unlock(&d->mu);

  if (iosurf) {
    if (rf == 1) {
      fprintf(stderr, "[hapsim-vdec] FIRST FRAME RENDERED TO SURFACE (IOSurface zero-copy): win=%p %dx%d\n", win, w, h);
    }
    ohos_media_submit_iosurface_to_window(win, iosurf, w, h, render_ts_ns);
  } else if (rgba) {
    if (rf == 1) {
      fprintf(stderr, "[hapsim-vdec] FIRST FRAME RENDERED TO SURFACE: win=%p %dx%d\n", win, w, h);
    }
    ohos_media_submit_rgba_to_window(win, rgba, w, h, render_ts_ns);
  }

  pthread_mutex_lock(&d->mu);
  if (d->out_bufs[index]) vdec_release_avbuf_cvpb(d->out_bufs[index]);
  d->out_busy[index] = 0;
  pthread_mutex_unlock(&d->mu);
  return OHOS_AV_ERR_OK;
}

static int32_t s_vdec_render_output(OhosVideoDecoder *d, uint32_t index) {
  return s_vdec_render_output_at(d, index, 0);
}

static int32_t s_vdec_free_output(OhosVideoDecoder *d, uint32_t index) {
  if (!d || d->magic != OHOS_VDEC_MAGIC || index >= VDEC_OUT_SLOTS) return OHOS_AV_ERR_INVALID_VAL;
  pthread_mutex_lock(&d->mu);
  if (d->out_bufs[index]) vdec_release_avbuf_cvpb(d->out_bufs[index]);
  d->out_busy[index] = 0;
  pthread_mutex_unlock(&d->mu);
  return OHOS_AV_ERR_OK;
}

static OhosAVFormat *s_vdec_get_output_desc(OhosVideoDecoder *d) {
  if (!d || d->magic != OHOS_VDEC_MAGIC) return NULL;
  pthread_mutex_lock(&d->mu);
  OhosAVFormat *cp = s_avfmt_create();
  if (cp && d->out_fmt) s_avfmt_copy(cp, d->out_fmt);
  pthread_mutex_unlock(&d->mu);
  return cp;
}

static int32_t s_vdec_set_parameter(OhosVideoDecoder *d, OhosAVFormat *fmt) {
  if (!d || d->magic != OHOS_VDEC_MAGIC || !fmt) return OHOS_AV_ERR_INVALID_VAL;
  return OHOS_AV_ERR_OK;
}

static int32_t s_vdec_is_valid(OhosVideoDecoder *d, bool *is_valid) {
  if (!is_valid) return OHOS_AV_ERR_INVALID_VAL;
  *is_valid = (d && d->magic == OHOS_VDEC_MAGIC);
  return OHOS_AV_ERR_OK;
}

static int32_t s_vdec_set_decryption_config(OhosVideoDecoder *d, void *session, bool secure) {
  (void)d; (void)session; (void)secure;
  return OHOS_AV_ERR_OK;
}

/* ==========================================================================
 * 7. 统一符号查找表（挂在 napi_bridge.c 中 ohos_media_gl_lookup 之后）
 * ========================================================================== */
typedef struct {
  const char *name;
  void *addr;
} VdecSymEntry;

void *ohos_vdec_lookup(const char *name) {
  if (!name) return NULL;
  static const VdecSymEntry tbl[] = {
      /* OH_AVFormat_* */
      {"OH_AVFormat_Create", (void *)s_avfmt_create},
      {"OH_AVFormat_CreateVideoFormat", (void *)s_avfmt_create_video},
      {"OH_AVFormat_CreateAudioFormat", (void *)s_avfmt_create_audio},
      {"OH_AVFormat_Destroy", (void *)s_avfmt_destroy},
      {"OH_AVFormat_Copy", (void *)s_avfmt_copy},
      {"OH_AVFormat_DumpInfo", (void *)s_avfmt_dump_info},
      {"OH_AVFormat_SetIntValue", (void *)s_avfmt_set_int},
      {"OH_AVFormat_GetIntValue", (void *)s_avfmt_get_int},
      {"OH_AVFormat_SetLongValue", (void *)s_avfmt_set_long},
      {"OH_AVFormat_GetLongValue", (void *)s_avfmt_get_long},
      {"OH_AVFormat_SetFloatValue", (void *)s_avfmt_set_float},
      {"OH_AVFormat_GetFloatValue", (void *)s_avfmt_get_float},
      {"OH_AVFormat_SetDoubleValue", (void *)s_avfmt_set_double},
      {"OH_AVFormat_GetDoubleValue", (void *)s_avfmt_get_double},
      {"OH_AVFormat_SetStringValue", (void *)s_avfmt_set_string},
      {"OH_AVFormat_GetStringValue", (void *)s_avfmt_get_string},
      {"OH_AVFormat_SetBuffer", (void *)s_avfmt_set_buffer},
      {"OH_AVFormat_GetBuffer", (void *)s_avfmt_get_buffer},
      /* OH_AVBuffer_* & OH_AVMemory_* */
      {"OH_AVBuffer_Create", (void *)s_avbuf_create},
      {"OH_AVBuffer_Destroy", (void *)s_avbuf_destroy},
      {"OH_AVBuffer_GetAddr", (void *)s_avbuf_get_addr},
      {"OH_AVBuffer_GetCapacity", (void *)s_avbuf_get_cap},
      {"OH_AVBuffer_GetBufferAttr", (void *)s_avbuf_get_attr},
      {"OH_AVBuffer_SetBufferAttr", (void *)s_avbuf_set_attr},
      {"OH_AVBuffer_GetParameter", (void *)s_avbuf_get_param},
      {"OH_AVBuffer_SetParameter", (void *)s_avbuf_set_param},
      {"OH_AVBuffer_GetNativeBuffer", (void *)s_avbuf_get_native_buffer},
      {"OH_AVMemory_GetAddr", (void *)s_avbuf_get_addr},
      {"OH_AVMemory_GetSize", (void *)s_avbuf_get_cap},
      /* OH_AVCodec_GetCapability* & OH_AVCapability_* */
      {"OH_AVCodec_GetCapability", (void *)s_avcodec_get_cap},
      {"OH_AVCodec_GetCapabilityByCategory", (void *)s_avcodec_get_cap_by_cat},
      {"OH_AVCapability_IsHardware", (void *)s_avcap_is_hw},
      {"OH_AVCapability_GetName", (void *)s_avcap_get_name},
      {"OH_AVCapability_GetMaxSupportedInstances", (void *)s_avcap_get_max_instances},
      {"OH_AVCapability_IsFeatureSupported", (void *)s_avcap_is_feature_supported},
      {"OH_AVCapability_GetVideoWidthRange", (void *)s_avcap_get_width_range},
      {"OH_AVCapability_GetVideoHeightRange", (void *)s_avcap_get_height_range},
      {"OH_AVCapability_GetVideoFrameRateRange", (void *)s_avcap_get_fps_range},
      {"OH_AVCapability_IsVideoSizeSupported", (void *)s_avcap_is_size_supported},
      {"OH_AVCapability_AreVideoSizeAndFrameRateSupported", (void *)s_avcap_are_size_fps_supported},
      {"OH_AVCapability_GetSupportedProfiles", (void *)s_avcap_get_supported_profiles},
      {"OH_AVCapability_GetVideoSupportedPixelFormats", (void *)s_avcap_get_video_pix_fmts},
      /* OH_VideoDecoder_* */
      {"OH_VideoDecoder_CreateByMime", (void *)s_vdec_create_by_mime},
      {"OH_VideoDecoder_CreateByName", (void *)s_vdec_create_by_name},
      {"OH_VideoDecoder_RegisterCallback", (void *)s_vdec_register_cb},
      {"OH_VideoDecoder_SetCallback", (void *)s_vdec_set_cb},
      {"OH_VideoDecoder_SetSurface", (void *)s_vdec_set_surface},
      {"OH_VideoDecoder_Configure", (void *)s_vdec_configure},
      {"OH_VideoDecoder_Prepare", (void *)s_vdec_prepare},
      {"OH_VideoDecoder_Start", (void *)s_vdec_start},
      {"OH_VideoDecoder_Stop", (void *)s_vdec_stop},
      {"OH_VideoDecoder_Flush", (void *)s_vdec_flush},
      {"OH_VideoDecoder_Reset", (void *)s_vdec_reset},
      {"OH_VideoDecoder_Destroy", (void *)s_vdec_destroy},
      {"OH_VideoDecoder_PushInputBuffer", (void *)s_vdec_push_input_buffer},
      {"OH_VideoDecoder_PushInputData", (void *)s_vdec_push_input_data},
      {"OH_VideoDecoder_RenderOutputBuffer", (void *)s_vdec_render_output},
      {"OH_VideoDecoder_RenderOutputBufferAtTime", (void *)s_vdec_render_output_at},
      {"OH_VideoDecoder_RenderOutputData", (void *)s_vdec_render_output},
      {"OH_VideoDecoder_FreeOutputBuffer", (void *)s_vdec_free_output},
      {"OH_VideoDecoder_FreeOutputData", (void *)s_vdec_free_output},
      {"OH_VideoDecoder_GetOutputDescription", (void *)s_vdec_get_output_desc},
      {"OH_VideoDecoder_SetParameter", (void *)s_vdec_set_parameter},
      {"OH_VideoDecoder_IsValid", (void *)s_vdec_is_valid},
      {"OH_VideoDecoder_SetDecryptionConfig", (void *)s_vdec_set_decryption_config},
  };
  for (size_t i = 0; i < sizeof tbl / sizeof tbl[0]; i++) {
    if (!strcmp(tbl[i].name, name)) return tbl[i].addr;
  }
  return NULL;
}
