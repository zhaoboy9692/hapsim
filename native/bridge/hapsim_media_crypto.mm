// hapsim_media_crypto.mm - 全格式原生 ImageIO 解码引擎 (hapsim_image)、
// ArkUI DownloadManagerPrview libcurl 网络图增强拦截、以及真 OpenSSL 密码学模块 (hapsim_crypto)
//
// 纯开源运行时 + macOS 系统框架零外部依赖：
//   - ImageIO.framework + CoreGraphics.framework（原生硬解 JPEG / PNG / WebP / GIF / HEIC / AVIF）
//   - @rpath/libcurl_shared.dylib（增强原厂 DownloadManagerPrview：302 跳转 / 真实 UA / AVIF·HEIC 透明转 PNG / 去刷屏 verbose）
//   - @rpath/libcrypto_openssl.dylib（真 AES-128/192/256 GCM/CBC/ECB/CTR/CFB/OFB + MD5/SHA/SM3 + HMAC + PBKDF2 + CSPRNG）

#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <CommonCrypto/CommonDigest.h>

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <unordered_map>
#include <vector>

#include "../elf/ohos_elf.h"

#define HAPSIM_MC_INTERPOSE(replacement, replacee)                                       \
  __attribute__((used)) static struct {                                                  \
    const void *rep;                                                                     \
    const void *orig;                                                                    \
  } _hapsim_mc_interpose_##replacement __attribute__((section("__DATA,__interpose"))) = { \
      (const void *)(replacement), (const void *)(replacee)                              \
  }

// ============================================================================
// 0. 最小 NAPI ABI（与 libace_napi.dylib 保持一致）
// ============================================================================
namespace {

typedef void *napi_env;
typedef void *napi_value;
typedef void *napi_callback_info;
typedef int napi_status;

constexpr int napi_ok = 0;
constexpr int napi_undefined = 0;
constexpr int napi_null = 1;
constexpr int napi_number = 3;
constexpr int napi_string = 4;
constexpr int napi_object = 6;

typedef napi_value (*napi_callback)(napi_env env, napi_callback_info info);

struct napi_property_descriptor {
  const char *utf8name;
  napi_value name;
  napi_callback method;
  napi_callback getter;
  napi_callback setter;
  napi_value value;
  int attributes;
  void *data;
};

struct NapiApi {
  bool ready = false;
  void (*module_register)(OhosNapiModule *) = nullptr;
  napi_status (*define_properties)(napi_env, napi_value, size_t, const napi_property_descriptor *) = nullptr;
  napi_status (*get_cb_info)(napi_env, napi_callback_info, size_t *, napi_value *, napi_value *, void **) = nullptr;
  napi_status (*typeof_fn)(napi_env, napi_value, int *) = nullptr;
  napi_status (*get_undefined)(napi_env, napi_value *) = nullptr;
  napi_status (*get_null)(napi_env, napi_value *) = nullptr;
  napi_status (*get_boolean)(napi_env, bool, napi_value *) = nullptr;
  napi_status (*get_value_bool)(napi_env, napi_value, bool *) = nullptr;
  napi_status (*get_value_int32)(napi_env, napi_value, int32_t *) = nullptr;
  napi_status (*get_value_double)(napi_env, napi_value, double *) = nullptr;
  napi_status (*get_value_string_utf8)(napi_env, napi_value, char *, size_t, size_t *) = nullptr;
  napi_status (*create_string_utf8)(napi_env, const char *, size_t, napi_value *) = nullptr;
  napi_status (*create_int32)(napi_env, int32_t, napi_value *) = nullptr;
  napi_status (*create_double)(napi_env, double, napi_value *) = nullptr;
  napi_status (*create_object)(napi_env, napi_value *) = nullptr;
  napi_status (*set_named_property)(napi_env, napi_value, const char *, napi_value) = nullptr;
  napi_status (*get_named_property)(napi_env, napi_value, const char *, napi_value *) = nullptr;
  napi_status (*has_named_property)(napi_env, napi_value, const char *, bool *) = nullptr;
  napi_status (*is_arraybuffer)(napi_env, napi_value, bool *) = nullptr;
  napi_status (*get_arraybuffer_info)(napi_env, napi_value, void **, size_t *) = nullptr;
  napi_status (*create_arraybuffer)(napi_env, size_t, void **, napi_value *) = nullptr;
  napi_status (*is_typedarray)(napi_env, napi_value, bool *) = nullptr;
  napi_status (*get_typedarray_info)(napi_env, napi_value, int *, size_t *, void **, napi_value *, size_t *) = nullptr;
  napi_status (*is_dataview)(napi_env, napi_value, bool *) = nullptr;
  napi_status (*get_dataview_info)(napi_env, napi_value, size_t *, void **, napi_value *, size_t *) = nullptr;
};

static NapiApi g_napi;

template <typename Fn>
static void load_sym(Fn &out, const char *name) {
  out = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, name));
}

static bool ensure_napi() {
  if (g_napi.ready) return true;
  load_sym(g_napi.module_register, "napi_module_register");
  load_sym(g_napi.define_properties, "napi_define_properties");
  load_sym(g_napi.get_cb_info, "napi_get_cb_info");
  load_sym(g_napi.typeof_fn, "napi_typeof");
  load_sym(g_napi.get_undefined, "napi_get_undefined");
  load_sym(g_napi.get_null, "napi_get_null");
  load_sym(g_napi.get_boolean, "napi_get_boolean");
  load_sym(g_napi.get_value_bool, "napi_get_value_bool");
  load_sym(g_napi.get_value_int32, "napi_get_value_int32");
  load_sym(g_napi.get_value_double, "napi_get_value_double");
  load_sym(g_napi.get_value_string_utf8, "napi_get_value_string_utf8");
  load_sym(g_napi.create_string_utf8, "napi_create_string_utf8");
  load_sym(g_napi.create_int32, "napi_create_int32");
  load_sym(g_napi.create_double, "napi_create_double");
  load_sym(g_napi.create_object, "napi_create_object");
  load_sym(g_napi.set_named_property, "napi_set_named_property");
  load_sym(g_napi.get_named_property, "napi_get_named_property");
  load_sym(g_napi.has_named_property, "napi_has_named_property");
  load_sym(g_napi.is_arraybuffer, "napi_is_arraybuffer");
  load_sym(g_napi.get_arraybuffer_info, "napi_get_arraybuffer_info");
  load_sym(g_napi.create_arraybuffer, "napi_create_arraybuffer");
  load_sym(g_napi.is_typedarray, "napi_is_typedarray");
  load_sym(g_napi.get_typedarray_info, "napi_get_typedarray_info");
  load_sym(g_napi.is_dataview, "napi_is_dataview");
  load_sym(g_napi.get_dataview_info, "napi_get_dataview_info");
  g_napi.ready = (g_napi.module_register != nullptr && g_napi.define_properties != nullptr);
  return g_napi.ready;
}

static napi_value make_str(napi_env env, const std::string &s) {
  napi_value v = nullptr;
  g_napi.create_string_utf8(env, s.c_str(), s.size(), &v);
  return v;
}

static napi_value make_ab(napi_env env, const void *data, size_t len) {
  void *ptr = nullptr;
  napi_value ab = nullptr;
  if (g_napi.create_arraybuffer(env, len, &ptr, &ab) != napi_ok) return nullptr;
  if (len > 0 && ptr && data) memcpy(ptr, data, len);
  return ab;
}

static bool js_to_str(napi_env env, napi_value v, std::string &out) {
  if (!v) return false;
  int t = napi_undefined;
  if (g_napi.typeof_fn(env, v, &t) != napi_ok || t != napi_string) return false;
  size_t len = 0;
  if (g_napi.get_value_string_utf8(env, v, nullptr, 0, &len) != napi_ok) return false;
  out.assign(len, '\0');
  if (len > 0) {
    size_t copied = 0;
    if (g_napi.get_value_string_utf8(env, v, &out[0], len + 1, &copied) != napi_ok) return false;
    out.resize(copied);
  }
  return true;
}

static bool get_prop(napi_env env, napi_value obj, const char *key, napi_value &out) {
  out = nullptr;
  if (!obj) return false;
  int t = napi_undefined;
  if (g_napi.typeof_fn(env, obj, &t) != napi_ok || t != napi_object) return false;
  bool has = false;
  if (g_napi.has_named_property(env, obj, key, &has) != napi_ok || !has) return false;
  if (g_napi.get_named_property(env, obj, key, &out) != napi_ok || !out) return false;
  int vt = napi_undefined;
  if (g_napi.typeof_fn(env, out, &vt) != napi_ok || vt == napi_undefined || vt == napi_null) {
    out = nullptr;
    return false;
  }
  return true;
}

static int typedarray_elem_size(int ta_type) {
  switch (ta_type) {
    case 0: case 1: case 2: return 1;  // Int8, Uint8, Uint8Clamped
    case 3: case 4: return 2;          // Int16, Uint16
    case 5: case 6: case 7: return 4;  // Int32, Uint32, Float32
    case 8: case 9: case 10: return 8; // Float64, BigInt64, BigUint64
    default: return 1;
  }
}

static bool extract_bytes(napi_env env, napi_value val, std::vector<uint8_t> &out) {
  out.clear();
  if (!val) return false;
  int t = napi_undefined;
  if (g_napi.typeof_fn(env, val, &t) != napi_ok) return false;
  if (t == napi_string) {
    std::string s;
    if (!js_to_str(env, val, s)) return false;
    out.assign(reinterpret_cast<const uint8_t *>(s.data()),
               reinterpret_cast<const uint8_t *>(s.data()) + s.size());
    return true;
  }
  if (t != napi_object) return false;

  bool is_ab = false;
  if (g_napi.is_arraybuffer && g_napi.is_arraybuffer(env, val, &is_ab) == napi_ok && is_ab) {
    void *ptr = nullptr;
    size_t len = 0;
    if (g_napi.get_arraybuffer_info(env, val, &ptr, &len) == napi_ok) {
      if (len > 0 && ptr) {
        const auto *p = static_cast<const uint8_t *>(ptr);
        out.assign(p, p + len);
      }
      return true;
    }
  }
  bool is_ta = false;
  if (g_napi.is_typedarray && g_napi.is_typedarray(env, val, &is_ta) == napi_ok && is_ta) {
    int ta_type = 0;
    size_t elem_count = 0, byte_off = 0;
    void *ptr = nullptr;
    napi_value ab = nullptr;
    if (g_napi.get_typedarray_info(env, val, &ta_type, &elem_count, &ptr, &ab, &byte_off) == napi_ok) {
      size_t blen = elem_count * static_cast<size_t>(typedarray_elem_size(ta_type));
      if (blen > 0 && ptr) {
        const auto *p = static_cast<const uint8_t *>(ptr);
        out.assign(p, p + blen);
      }
      return true;
    }
  }
  bool is_dv = false;
  if (g_napi.is_dataview && g_napi.is_dataview(env, val, &is_dv) == napi_ok && is_dv) {
    size_t blen = 0, byte_off = 0;
    void *ptr = nullptr;
    napi_value ab = nullptr;
    if (g_napi.get_dataview_info(env, val, &blen, &ptr, &ab, &byte_off) == napi_ok) {
      if (blen > 0 && ptr) {
        const auto *p = static_cast<const uint8_t *>(ptr);
        out.assign(p, p + blen);
      }
      return true;
    }
  }
  return false;
}

static void mkdirs_p(const std::string &path) {
  std::string cur;
  size_t pos = 0;
  if (!path.empty() && path[0] == '/') {
    cur = "/";
    pos = 1;
  }
  while (pos <= path.size()) {
    size_t sl = path.find('/', pos);
    std::string part = (sl == std::string::npos) ? path.substr(pos) : path.substr(pos, sl - pos);
    if (!part.empty()) {
      if (cur.size() > 1 || (cur.size() == 1 && cur[0] != '/')) cur += "/";
      cur += part;
      mkdir(cur.c_str(), 0755);
    }
    if (sl == std::string::npos) break;
    pos = sl + 1;
  }
}

static std::string get_sandbox_dir() {
  const char *sb = getenv("HAPSIM_SANDBOX_DIR");
  if (!sb || !sb[0]) sb = getenv("HAPSIM_SANDBOX_ROOT");
  std::string base = (sb && sb[0]) ? std::string(sb) : "/tmp/hapsim_sandbox";
  while (base.size() > 1 && base.back() == '/') base.pop_back();
  return base;
}

static std::string resolve_input_path(const std::string &raw) {
  std::string p = raw;
  if (p.rfind("file://", 0) == 0) {
    p = p.substr(7);
    // 处理 file://docs/... 或 file://<bundle>/data/storage/...
    if (!p.empty() && p[0] != '/') {
      size_t sl = p.find('/');
      if (sl != std::string::npos) p = p.substr(sl);
    }
  }
  std::string base = get_sandbox_dir();
  if (p.rfind("/data/storage/el1/", 0) == 0 || p == "/data/storage/el1") {
    std::string sub = p.substr(17);
    std::string c1 = base + "/el1" + sub;
    struct stat st;
    if (stat(c1.c_str(), &st) == 0) return c1;
    std::string c2 = base + "/.idea/previewer/el1" + sub;
    if (stat(c2.c_str(), &st) == 0) return c2;
    return c1;
  }
  if (p.rfind("/data/storage/el2/", 0) == 0 || p == "/data/storage/el2") {
    std::string sub = p.substr(17);
    std::string c1 = base + "/el2" + sub;
    struct stat st;
    if (stat(c1.c_str(), &st) == 0) return c1;
    std::string c2 = base + "/.idea/previewer/el2" + sub;
    if (stat(c2.c_str(), &st) == 0) return c2;
    return c1;
  }
  return p;
}

static bool read_file_all(const std::string &path, std::vector<uint8_t> &out) {
  out.clear();
  FILE *fp = fopen(path.c_str(), "rb");
  if (!fp) return false;
  fseek(fp, 0, SEEK_END);
  long sz = ftell(fp);
  fseek(fp, 0, SEEK_SET);
  if (sz <= 0 || sz > 64 * 1024 * 1024) {
    fclose(fp);
    return false;
  }
  out.resize(static_cast<size_t>(sz));
  size_t nr = fread(out.data(), 1, static_cast<size_t>(sz), fp);
  fclose(fp);
  if (nr != static_cast<size_t>(sz)) {
    out.clear();
    return false;
  }
  return true;
}

static bool read_fd_all(int fd, std::vector<uint8_t> &out) {
  out.clear();
  if (fd < 0) return false;
  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > 64 * 1024 * 1024) return false;
  size_t sz = static_cast<size_t>(st.st_size);
  out.resize(sz);
  size_t off = 0;
  while (off < sz) {
    ssize_t n = pread(fd, out.data() + off, sz - off, static_cast<off_t>(off));
    if (n <= 0) break;
    off += static_cast<size_t>(n);
  }
  if (off == 0) {
    out.clear();
    return false;
  }
  out.resize(off);
  return true;
}

static bool extract_image_input_bytes(napi_env env, napi_value arg, std::vector<uint8_t> &out) {
  out.clear();
  if (!arg) return false;
  int t = napi_undefined;
  if (g_napi.typeof_fn(env, arg, &t) != napi_ok) return false;
  if (t == napi_string) {
    std::string p;
    if (!js_to_str(env, arg, p) || p.empty()) return false;
    return read_file_all(resolve_input_path(p), out);
  }
  if (t == napi_number) {
    int32_t fd = -1;
    if (g_napi.get_value_int32(env, arg, &fd) != napi_ok || fd < 0) return false;
    return read_fd_all(fd, out);
  }
  if (t == napi_object) {
    if (extract_bytes(env, arg, out) && !out.empty()) return true;
    // 兼容 { bytes / buffer / path / fd } 包装对象
    napi_value v = nullptr;
    if (get_prop(env, arg, "bytes", v) && extract_bytes(env, v, out) && !out.empty()) return true;
    if (get_prop(env, arg, "buffer", v) && extract_bytes(env, v, out) && !out.empty()) return true;
    if (get_prop(env, arg, "path", v)) {
      std::string p;
      if (js_to_str(env, v, p) && read_file_all(resolve_input_path(p), out)) return true;
    }
  }
  return false;
}

// ============================================================================
// 1. 原生 macOS ImageIO 全格式解码/编码核心（JPEG/PNG/WebP/GIF/HEIC/AVIF）
// ============================================================================
static std::string uti_to_mime(CFStringRef uti) {
  if (!uti) return "application/octet-stream";
  @autoreleasepool {
    NSString *s = (__bridge NSString *)uti;
    if ([s isEqualToString:@"public.jpeg"]) return "image/jpeg";
    if ([s isEqualToString:@"public.png"]) return "image/png";
    if ([s isEqualToString:@"org.webmproject.webp"]) return "image/webp";
    if ([s isEqualToString:@"com.compuserve.gif"]) return "image/gif";
    if ([s isEqualToString:@"public.avif"]) return "image/avif";
    if ([s isEqualToString:@"public.heic"] || [s isEqualToString:@"public.heif"]) return "image/heic";
    if ([s isEqualToString:@"com.microsoft.bmp"]) return "image/bmp";
    return "image/png";
  }
}

static bool is_jpeg_magic(const uint8_t *d, size_t n) {
  return n >= 3 && d[0] == 0xFF && d[1] == 0xD8 && d[2] == 0xFF;
}

static bool is_png_magic(const uint8_t *d, size_t n) {
  return n >= 8 && d[0] == 0x89 && d[1] == 0x50 && d[2] == 0x4E && d[3] == 0x47 &&
         d[4] == 0x0D && d[5] == 0x0A && d[6] == 0x1A && d[7] == 0x0A;
}

static bool is_avif_or_heif_magic(const uint8_t *d, size_t n) {
  if (n < 12) return false;
  if (memcmp(d + 4, "ftyp", 4) != 0) return false;
  const char *brand = reinterpret_cast<const char *>(d + 8);
  if (memcmp(brand, "avif", 4) == 0 || memcmp(brand, "avis", 4) == 0 ||
      memcmp(brand, "heic", 4) == 0 || memcmp(brand, "heix", 4) == 0 ||
      memcmp(brand, "hevc", 4) == 0 || memcmp(brand, "mif1", 4) == 0 ||
      memcmp(brand, "msf1", 4) == 0) {
    return true;
  }
  return false;
}

static std::string sha256_hex_16(const void *data, size_t len, const char *salt) {
  CC_SHA256_CTX ctx;
  CC_SHA256_Init(&ctx);
  if (data && len > 0) CC_SHA256_Update(&ctx, data, static_cast<CC_LONG>(len));
  if (salt && salt[0]) CC_SHA256_Update(&ctx, salt, static_cast<CC_LONG>(strlen(salt)));
  uint8_t digest[CC_SHA256_DIGEST_LENGTH];
  CC_SHA256_Final(digest, &ctx);
  static const char kHex[] = "0123456789abcdef";
  std::string out(32, '0');
  for (int i = 0; i < 16; i++) {
    out[i * 2] = kHex[(digest[i] >> 4) & 0xF];
    out[i * 2 + 1] = kHex[digest[i] & 0xF];
  }
  return out;
}

struct DecodedImageInfo {
  int32_t width = 0;
  int32_t height = 0;
  int32_t frame_count = 0;
  int32_t orientation = 1;
  std::string mime_type;
};

static bool imageio_get_info(const uint8_t *data, size_t len, DecodedImageInfo &out) {
  if (!data || len < 4) return false;
  CFDataRef cf_data = CFDataCreateWithBytesNoCopy(kCFAllocatorDefault, data,
                                                  static_cast<CFIndex>(len), kCFAllocatorNull);
  if (!cf_data) return false;
  CGImageSourceRef src = CGImageSourceCreateWithData(cf_data, nullptr);
  CFRelease(cf_data);
  if (!src) return false;

  size_t count = CGImageSourceGetCount(src);
  if (count == 0) {
    CFRelease(src);
    return false;
  }
  out.frame_count = static_cast<int32_t>(count);
  out.mime_type = uti_to_mime(CGImageSourceGetType(src));

  CFDictionaryRef props = CGImageSourceCopyPropertiesAtIndex(src, 0, nullptr);
  if (props) {
    CFNumberRef wnum = static_cast<CFNumberRef>(CFDictionaryGetValue(props, kCGImagePropertyPixelWidth));
    CFNumberRef hnum = static_cast<CFNumberRef>(CFDictionaryGetValue(props, kCGImagePropertyPixelHeight));
    CFNumberRef onum = static_cast<CFNumberRef>(CFDictionaryGetValue(props, kCGImagePropertyOrientation));
    if (wnum) CFNumberGetValue(wnum, kCFNumberSInt32Type, &out.width);
    if (hnum) CFNumberGetValue(hnum, kCFNumberSInt32Type, &out.height);
    if (onum) CFNumberGetValue(onum, kCFNumberSInt32Type, &out.orientation);
    CFRelease(props);
  }
  if (out.width <= 0 || out.height <= 0) {
    CGImageRef cg = CGImageSourceCreateImageAtIndex(src, 0, nullptr);
    if (cg) {
      out.width = static_cast<int32_t>(CGImageGetWidth(cg));
      out.height = static_cast<int32_t>(CGImageGetHeight(cg));
      CGImageRelease(cg);
    }
  }
  CFRelease(src);
  return out.width > 0 && out.height > 0;
}

static bool imageio_decode_to_pixels(const uint8_t *data, size_t len,
                                     int32_t req_w, int32_t req_h,
                                     size_t frame_idx, bool bgra,
                                     std::vector<uint8_t> &out_px,
                                     int32_t &out_w, int32_t &out_h,
                                     std::string &out_mime) {
  out_px.clear();
  out_w = 0;
  out_h = 0;
  if (!data || len < 4) return false;

  CFDataRef cf_data = CFDataCreateWithBytesNoCopy(kCFAllocatorDefault, data,
                                                  static_cast<CFIndex>(len), kCFAllocatorNull);
  if (!cf_data) return false;
  CGImageSourceRef src = CGImageSourceCreateWithData(cf_data, nullptr);
  CFRelease(cf_data);
  if (!src) return false;

  size_t count = CGImageSourceGetCount(src);
  if (count == 0) {
    CFRelease(src);
    return false;
  }
  if (frame_idx >= count) frame_idx = 0;
  out_mime = uti_to_mime(CGImageSourceGetType(src));

  CGImageRef cg = CGImageSourceCreateImageAtIndex(src, frame_idx, nullptr);
  CFRelease(src);
  if (!cg) return false;

  int32_t src_w = static_cast<int32_t>(CGImageGetWidth(cg));
  int32_t src_h = static_cast<int32_t>(CGImageGetHeight(cg));
  int32_t dst_w = (req_w > 0 && req_w <= 8192) ? req_w : src_w;
  int32_t dst_h = (req_h > 0 && req_h <= 8192) ? req_h : src_h;
  if (dst_w <= 0 || dst_h <= 0 || dst_w > 8192 || dst_h > 8192) {
    CGImageRelease(cg);
    return false;
  }

  size_t stride = static_cast<size_t>(dst_w) * 4;
  out_px.assign(stride * static_cast<size_t>(dst_h), 0);

  CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
  CGBitmapInfo bi = bgra
      ? (static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst) | kCGBitmapByteOrder32Little)
      : (static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedLast) | kCGBitmapByteOrder32Big);
  CGContextRef ctx = CGBitmapContextCreate(out_px.data(), static_cast<size_t>(dst_w),
                                           static_cast<size_t>(dst_h), 8, stride, cs, bi);
  CGColorSpaceRelease(cs);
  if (!ctx) {
    CGImageRelease(cg);
    out_px.clear();
    return false;
  }
  CGContextSetInterpolationQuality(ctx, kCGInterpolationMedium);
  CGContextDrawImage(ctx, CGRectMake(0, 0, dst_w, dst_h), cg);
  CGContextRelease(ctx);
  CGImageRelease(cg);

  out_w = dst_w;
  out_h = dst_h;
  return true;
}

static bool imageio_encode_cgimage(CGImageRef cg, const std::string &mime, float quality,
                                   std::vector<uint8_t> &out_encoded) {
  out_encoded.clear();
  if (!cg) return false;
  CFStringRef uti = CFSTR("public.png");
  if (mime == "image/jpeg" || mime == "image/jpg") uti = CFSTR("public.jpeg");
  else if (mime == "image/webp") uti = CFSTR("org.webmproject.webp");
  else if (mime == "image/gif") uti = CFSTR("com.compuserve.gif");

  CFMutableDataRef mdata = CFDataCreateMutable(kCFAllocatorDefault, 0);
  if (!mdata) return false;
  CGImageDestinationRef dst = CGImageDestinationCreateWithData(mdata, uti, 1, nullptr);
  if (!dst) {
    // 若目标格式（如 webp 编码器）不可用，降级为 PNG
    dst = CGImageDestinationCreateWithData(mdata, CFSTR("public.png"), 1, nullptr);
  }
  if (!dst) {
    CFRelease(mdata);
    return false;
  }
  NSDictionary *opts = nil;
  if (quality > 0.0f && quality <= 1.0f) {
    opts = @{ (__bridge NSString *)kCGImageDestinationLossyCompressionQuality : @(quality) };
  }
  CGImageDestinationAddImage(dst, cg, (__bridge CFDictionaryRef)opts);
  bool ok = CGImageDestinationFinalize(dst);
  CFRelease(dst);
  if (ok && CFDataGetLength(mdata) > 0) {
    const uint8_t *p = CFDataGetBytePtr(mdata);
    out_encoded.assign(p, p + CFDataGetLength(mdata));
  } else {
    ok = false;
  }
  CFRelease(mdata);
  return ok;
}

static bool imageio_encode_pixels(const uint8_t *px, int32_t w, int32_t h, bool bgra,
                                  const std::string &mime, float quality,
                                  std::vector<uint8_t> &out_encoded) {
  if (!px || w <= 0 || h <= 0 || w > 8192 || h > 8192) return false;
  size_t stride = static_cast<size_t>(w) * 4;
  size_t total = stride * static_cast<size_t>(h);
  CFDataRef cf_px = CFDataCreate(kCFAllocatorDefault, px, static_cast<CFIndex>(total));
  if (!cf_px) return false;
  CGDataProviderRef prov = CGDataProviderCreateWithCFData(cf_px);
  CFRelease(cf_px);
  if (!prov) return false;

  CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
  CGBitmapInfo bi = bgra
      ? (static_cast<CGBitmapInfo>(kCGImageAlphaFirst) | kCGBitmapByteOrder32Little)
      : (static_cast<CGBitmapInfo>(kCGImageAlphaLast) | kCGBitmapByteOrder32Big);
  CGImageRef cg = CGImageCreate(static_cast<size_t>(w), static_cast<size_t>(h), 8, 32, stride,
                                cs, bi, prov, nullptr, false, kCGRenderingIntentDefault);
  CGColorSpaceRelease(cs);
  CGDataProviderRelease(prov);
  if (!cg) return false;

  bool ok = imageio_encode_cgimage(cg, mime, quality, out_encoded);
  CGImageRelease(cg);
  return ok;
}

static bool imageio_transcode_to_png(const uint8_t *data, size_t len, std::vector<uint8_t> &out_png) {
  out_png.clear();
  if (!data || len < 4) return false;
  CFDataRef cf_data = CFDataCreateWithBytesNoCopy(kCFAllocatorDefault, data,
                                                  static_cast<CFIndex>(len), kCFAllocatorNull);
  if (!cf_data) return false;
  CGImageSourceRef src = CGImageSourceCreateWithData(cf_data, nullptr);
  CFRelease(cf_data);
  if (!src) return false;
  if (CGImageSourceGetCount(src) == 0) {
    CFRelease(src);
    return false;
  }
  CGImageRef cg = CGImageSourceCreateImageAtIndex(src, 0, nullptr);
  CFRelease(src);
  if (!cg) return false;
  bool ok = imageio_encode_cgimage(cg, "image/png", 0.92f, out_png);
  CGImageRelease(cg);
  return ok;
}

static bool atomic_write_file(const std::string &path, const void *data, size_t len) {
  struct stat st;
  if (stat(path.c_str(), &st) == 0 && static_cast<size_t>(st.st_size) == len) {
    return true;  // 已存在同内容哈希缓存文件，零 I/O 复用
  }
  std::string tmp = path + ".tmp." + std::to_string(static_cast<unsigned long long>(pthread_mach_thread_np(pthread_self())));
  FILE *fp = fopen(tmp.c_str(), "wb");
  if (!fp) return false;
  bool ok = (len == 0) || (fwrite(data, 1, len, fp) == len);
  fclose(fp);
  if (!ok) {
    unlink(tmp.c_str());
    return false;
  }
  if (rename(tmp.c_str(), path.c_str()) != 0) {
    unlink(tmp.c_str());
    return false;
  }
  return true;
}

// ---- hapsim_image NAPI 回调 ----

static napi_value napi_img_get_info_sync(napi_env env, napi_callback_info info) {
  napi_value null_val = nullptr;
  g_napi.get_null(env, &null_val);
  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1) return null_val;

  std::vector<uint8_t> raw;
  if (!extract_image_input_bytes(env, argv[0], raw) || raw.empty()) return null_val;

  DecodedImageInfo dinfo;
  if (!imageio_get_info(raw.data(), raw.size(), dinfo)) return null_val;

  napi_value obj = nullptr;
  g_napi.create_object(env, &obj);
  napi_value vw = nullptr, vh = nullptr, vfc = nullptr, vor = nullptr;
  g_napi.create_int32(env, dinfo.width, &vw);
  g_napi.create_int32(env, dinfo.height, &vh);
  g_napi.create_int32(env, dinfo.frame_count, &vfc);
  g_napi.create_int32(env, dinfo.orientation, &vor);
  g_napi.set_named_property(env, obj, "width", vw);
  g_napi.set_named_property(env, obj, "height", vh);
  g_napi.set_named_property(env, obj, "frameCount", vfc);
  g_napi.set_named_property(env, obj, "orientation", vor);
  g_napi.set_named_property(env, obj, "mimeType", make_str(env, dinfo.mime_type));
  return obj;
}

static napi_value napi_img_decode_to_rgba_sync(napi_env env, napi_callback_info info) {
  napi_value null_val = nullptr;
  g_napi.get_null(env, &null_val);
  size_t argc = 2;
  napi_value argv[2] = {nullptr, nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1) return null_val;

  std::vector<uint8_t> raw;
  if (!extract_image_input_bytes(env, argv[0], raw) || raw.empty()) return null_val;

  int32_t req_w = 0, req_h = 0, frame_idx = 0, pix_fmt = 3;
  if (argc >= 2 && argv[1]) {
    napi_value v = nullptr;
    if (get_prop(env, argv[1], "desiredSize", v)) {
      napi_value vw = nullptr, vh = nullptr;
      if (get_prop(env, v, "width", vw)) g_napi.get_value_int32(env, vw, &req_w);
      if (get_prop(env, v, "height", vh)) g_napi.get_value_int32(env, vh, &req_h);
    }
    if (get_prop(env, argv[1], "width", v)) g_napi.get_value_int32(env, v, &req_w);
    if (get_prop(env, argv[1], "height", v)) g_napi.get_value_int32(env, v, &req_h);
    if (get_prop(env, argv[1], "index", v)) g_napi.get_value_int32(env, v, &frame_idx);
    if (get_prop(env, argv[1], "pixelFormat", v)) g_napi.get_value_int32(env, v, &pix_fmt);
    if (get_prop(env, argv[1], "desiredPixelFormat", v)) g_napi.get_value_int32(env, v, &pix_fmt);
  }
  bool bgra = (pix_fmt == 4);

  std::vector<uint8_t> px;
  int32_t out_w = 0, out_h = 0;
  std::string mime;
  if (!imageio_decode_to_pixels(raw.data(), raw.size(), req_w, req_h,
                                frame_idx > 0 ? static_cast<size_t>(frame_idx) : 0,
                                bgra, px, out_w, out_h, mime)) {
    return null_val;
  }

  napi_value ab = make_ab(env, px.data(), px.size());
  if (!ab) return null_val;
  napi_value obj = nullptr;
  g_napi.create_object(env, &obj);
  napi_value vw = nullptr, vh = nullptr, vst = nullptr;
  g_napi.create_int32(env, out_w, &vw);
  g_napi.create_int32(env, out_h, &vh);
  g_napi.create_int32(env, out_w * 4, &vst);
  g_napi.set_named_property(env, obj, "width", vw);
  g_napi.set_named_property(env, obj, "height", vh);
  g_napi.set_named_property(env, obj, "stride", vst);
  g_napi.set_named_property(env, obj, "mimeType", make_str(env, mime));
  g_napi.set_named_property(env, obj, "bytes", ab);
  return obj;
}

static napi_value napi_img_decode_to_file_sync(napi_env env, napi_callback_info info) {
  napi_value null_val = nullptr;
  g_napi.get_null(env, &null_val);
  size_t argc = 2;
  napi_value argv[2] = {nullptr, nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1) return null_val;

  std::vector<uint8_t> raw;
  if (!extract_image_input_bytes(env, argv[0], raw) || raw.empty()) return null_val;

  int32_t req_w = 0, req_h = 0, frame_idx = 0;
  if (argc >= 2 && argv[1]) {
    napi_value v = nullptr;
    if (get_prop(env, argv[1], "desiredSize", v)) {
      napi_value vw = nullptr, vh = nullptr;
      if (get_prop(env, v, "width", vw)) g_napi.get_value_int32(env, vw, &req_w);
      if (get_prop(env, v, "height", vh)) g_napi.get_value_int32(env, vh, &req_h);
    }
    if (get_prop(env, argv[1], "index", v)) g_napi.get_value_int32(env, v, &frame_idx);
  }

  DecodedImageInfo dinfo;
  if (!imageio_get_info(raw.data(), raw.size(), dinfo)) return null_val;

  std::string cache_dir = get_sandbox_dir() + "/el2/cache/hapsim_img";
  mkdirs_p(cache_dir);

  char salt_buf[64];
  snprintf(salt_buf, sizeof(salt_buf), "%dx%d#%d", req_w, req_h, frame_idx);
  std::string hash = sha256_hex_16(raw.data(), raw.size(), salt_buf);

  std::string out_path;
  int32_t out_w = dinfo.width;
  int32_t out_h = dinfo.height;

  // 若原图已是标准 JPEG / PNG 且未指定缩放与非首帧，直接零重编码落盘，最高速！
  bool passthrough = (req_w <= 0 && req_h <= 0 && frame_idx <= 0 &&
                      (is_jpeg_magic(raw.data(), raw.size()) || is_png_magic(raw.data(), raw.size())));
  if (passthrough) {
    const char *ext = is_jpeg_magic(raw.data(), raw.size()) ? ".jpg" : ".png";
    out_path = cache_dir + "/" + hash + ext;
    if (!atomic_write_file(out_path, raw.data(), raw.size())) return null_val;
  } else {
    out_path = cache_dir + "/" + hash + ".png";
    struct stat st;
    if (stat(out_path.c_str(), &st) == 0 && st.st_size > 16) {
      if (req_w > 0 && req_h > 0) {
        out_w = req_w;
        out_h = req_h;
      }
    } else {
      std::vector<uint8_t> encoded;
      if (req_w <= 0 && req_h <= 0 && frame_idx <= 0) {
        if (!imageio_transcode_to_png(raw.data(), raw.size(), encoded)) return null_val;
      } else {
        std::vector<uint8_t> px;
        std::string tmp_mime;
        if (!imageio_decode_to_pixels(raw.data(), raw.size(), req_w, req_h,
                                      frame_idx > 0 ? static_cast<size_t>(frame_idx) : 0,
                                      false, px, out_w, out_h, tmp_mime)) {
          return null_val;
        }
        if (!imageio_encode_pixels(px.data(), out_w, out_h, false, "image/png", 0.92f, encoded)) {
          return null_val;
        }
      }
      if (!atomic_write_file(out_path, encoded.data(), encoded.size())) return null_val;
    }
  }

  napi_value obj = nullptr;
  g_napi.create_object(env, &obj);
  napi_value vw = nullptr, vh = nullptr;
  g_napi.create_int32(env, out_w, &vw);
  g_napi.create_int32(env, out_h, &vh);
  g_napi.set_named_property(env, obj, "uri", make_str(env, "file://" + out_path));
  g_napi.set_named_property(env, obj, "path", make_str(env, out_path));
  g_napi.set_named_property(env, obj, "width", vw);
  g_napi.set_named_property(env, obj, "height", vh);
  g_napi.set_named_property(env, obj, "mimeType", make_str(env, dinfo.mime_type));
  return obj;
}

static napi_value napi_img_encode_rgba_to_file_sync(napi_env env, napi_callback_info info) {
  napi_value null_val = nullptr;
  g_napi.get_null(env, &null_val);
  size_t argc = 4;
  napi_value argv[4] = {nullptr, nullptr, nullptr, nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 3) return null_val;

  std::vector<uint8_t> px;
  int32_t w = 0, h = 0, pix_fmt = 3;
  if (!extract_bytes(env, argv[0], px)) return null_val;
  if (g_napi.get_value_int32(env, argv[1], &w) != napi_ok ||
      g_napi.get_value_int32(env, argv[2], &h) != napi_ok) return null_val;
  if (argc >= 4 && argv[3]) g_napi.get_value_int32(env, argv[3], &pix_fmt);
  if (w <= 0 || h <= 0 || w > 8192 || h > 8192) return null_val;
  if (px.size() < static_cast<size_t>(w) * static_cast<size_t>(h) * 4) return null_val;

  bool bgra = (pix_fmt == 4);
  std::string cache_dir = get_sandbox_dir() + "/el2/cache/hapsim_img";
  mkdirs_p(cache_dir);
  char salt_buf[64];
  snprintf(salt_buf, sizeof(salt_buf), "px:%dx%d:%d", w, h, pix_fmt);
  std::string hash = sha256_hex_16(px.data(), static_cast<size_t>(w) * static_cast<size_t>(h) * 4, salt_buf);
  std::string out_path = cache_dir + "/" + hash + ".png";

  struct stat st;
  if (!(stat(out_path.c_str(), &st) == 0 && st.st_size > 16)) {
    std::vector<uint8_t> png;
    if (!imageio_encode_pixels(px.data(), w, h, bgra, "image/png", 0.92f, png)) return null_val;
    if (!atomic_write_file(out_path, png.data(), png.size())) return null_val;
  }

  napi_value obj = nullptr;
  g_napi.create_object(env, &obj);
  napi_value vw = nullptr, vh = nullptr;
  g_napi.create_int32(env, w, &vw);
  g_napi.create_int32(env, h, &vh);
  g_napi.set_named_property(env, obj, "uri", make_str(env, "file://" + out_path));
  g_napi.set_named_property(env, obj, "path", make_str(env, out_path));
  g_napi.set_named_property(env, obj, "width", vw);
  g_napi.set_named_property(env, obj, "height", vh);
  return obj;
}

static napi_value napi_img_pack_to_data_sync(napi_env env, napi_callback_info info) {
  napi_value null_val = nullptr;
  g_napi.get_null(env, &null_val);
  size_t argc = 2;
  napi_value argv[2] = {nullptr, nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1) return null_val;

  std::string fmt = "image/jpeg";
  float quality = 0.9f;
  if (argc >= 2 && argv[1]) {
    napi_value v = nullptr;
    if (get_prop(env, argv[1], "format", v)) js_to_str(env, v, fmt);
    if (get_prop(env, argv[1], "quality", v)) {
      double q = 90.0;
      if (g_napi.get_value_double(env, v, &q) == napi_ok && std::isfinite(q)) {
        if (q > 1.0) q /= 100.0;
        quality = static_cast<float>(std::max(0.05, std::min(1.0, q)));
      }
    }
  }

  std::vector<uint8_t> encoded;
  // 1) 若参数为 { bytes, width, height, pixelFormat? } 像素对象
  napi_value vb = nullptr, vw = nullptr, vh = nullptr;
  if (get_prop(env, argv[0], "bytes", vb) && get_prop(env, argv[0], "width", vw) && get_prop(env, argv[0], "height", vh)) {
    std::vector<uint8_t> px;
    int32_t w = 0, h = 0, pf = 3;
    napi_value vpf = nullptr;
    if (get_prop(env, argv[0], "pixelFormat", vpf)) g_napi.get_value_int32(env, vpf, &pf);
    if (extract_bytes(env, vb, px) &&
        g_napi.get_value_int32(env, vw, &w) == napi_ok &&
        g_napi.get_value_int32(env, vh, &h) == napi_ok &&
        w > 0 && h > 0 && px.size() >= static_cast<size_t>(w) * static_cast<size_t>(h) * 4) {
      if (!imageio_encode_pixels(px.data(), w, h, pf == 4, fmt, quality, encoded)) return null_val;
    }
  } else {
    // 2) 直接输入原图文件/路径/ArrayBuffer
    std::vector<uint8_t> raw;
    if (!extract_image_input_bytes(env, argv[0], raw) || raw.empty()) return null_val;
    CFDataRef cf_data = CFDataCreateWithBytesNoCopy(kCFAllocatorDefault, raw.data(),
                                                    static_cast<CFIndex>(raw.size()), kCFAllocatorNull);
    if (!cf_data) return null_val;
    CGImageSourceRef src = CGImageSourceCreateWithData(cf_data, nullptr);
    CFRelease(cf_data);
    if (!src) return null_val;
    CGImageRef cg = CGImageSourceCreateImageAtIndex(src, 0, nullptr);
    CFRelease(src);
    if (!cg) return null_val;
    bool ok = imageio_encode_cgimage(cg, fmt, quality, encoded);
    CGImageRelease(cg);
    if (!ok) return null_val;
  }

  napi_value ab = make_ab(env, encoded.data(), encoded.size());
  return ab ? ab : null_val;
}

// ============================================================================
// 2. ArkUI DownloadManagerPrview libcurl 增强拦截
//    修复原厂：无 302 跳转、硬编码 libcurl-agent/1.0、verbose 日志刷屏、AVIF/HEIC Skia 无法解码
// ============================================================================
extern "C" {
int curl_easy_setopt(void *curl, int option, ...);
int curl_easy_perform(void *curl);
void curl_easy_cleanup(void *curl);
}

static constexpr int kCurlOptWriteData = 10001;
static constexpr int kCurlOptUserAgent = 10018;
static constexpr int kCurlOptWriteFunction = 20011;
static constexpr int kCurlOptVerbose = 41;
static constexpr int kCurlOptFollowLocation = 52;
static constexpr int kCurlOptMaxRedirs = 68;
static constexpr int kCurlOptConnectTimeout = 78;
static constexpr int kCurlOptTimeout = 13;

typedef size_t (*CurlWriteFn)(void *ptr, size_t size, size_t nmemb, void *userdata);

struct CurlInterceptState {
  CurlWriteFn orig_write_fn = nullptr;
  void *orig_write_data = nullptr;
  bool has_custom_ua = false;
  bool is_preview_img_dl = false;
  std::vector<uint8_t> buf;
};

static pthread_mutex_t g_curl_mu = PTHREAD_MUTEX_INITIALIZER;
static std::unordered_map<void *, CurlInterceptState *> g_curl_states;

static size_t hapsim_curl_capture_write(void *ptr, size_t size, size_t nmemb, void *userdata) {
  auto *st = static_cast<CurlInterceptState *>(userdata);
  size_t total = size * nmemb;
  if (!st || !ptr || total == 0) return total;
  if (st->buf.size() + total > 32 * 1024 * 1024) return 0;  // 32MB 安全上限
  const auto *p = static_cast<const uint8_t *>(ptr);
  st->buf.insert(st->buf.end(), p, p + total);
  return total;
}

static int hapsim_curl_easy_setopt(void *curl, int option, ...) {
  va_list ap;
  va_start(ap, option);
  uintptr_t arg = va_arg(ap, uintptr_t);
  va_end(ap);

  if (curl) {
    if (option == kCurlOptVerbose && arg != 0) {
      // DownloadManagerPrview 原厂硬编码 CURLOPT_VERBOSE=1 致终端刷屏，默认静默
      const char *keep_v = getenv("HAPSIM_CURL_VERBOSE");
      if (!keep_v || strcmp(keep_v, "1") != 0) {
        return curl_easy_setopt(curl, option, static_cast<long>(0));
      }
    }
    if (option == kCurlOptUserAgent && arg != 0) {
      const char *ua = reinterpret_cast<const char *>(arg);
      if (strcmp(ua, "libcurl-agent/1.0") == 0) {
        pthread_mutex_lock(&g_curl_mu);
        auto *&st = g_curl_states[curl];
        if (!st) st = new CurlInterceptState();
        st->is_preview_img_dl = true;
        pthread_mutex_unlock(&g_curl_mu);
        static const char *kMobileUA =
            "Mozilla/5.0 (Phone; OpenHarmony 5.1) AppleWebKit/537.36 (KHTML, like Gecko) Mobile Safari/537.36";
        return curl_easy_setopt(curl, option, kMobileUA);
      }
    }
    if (option == kCurlOptWriteFunction || option == kCurlOptWriteData) {
      pthread_mutex_lock(&g_curl_mu);
      auto *&st = g_curl_states[curl];
      if (!st) st = new CurlInterceptState();
      if (option == kCurlOptWriteFunction) st->orig_write_fn = reinterpret_cast<CurlWriteFn>(arg);
      else st->orig_write_data = reinterpret_cast<void *>(arg);
      pthread_mutex_unlock(&g_curl_mu);
    }
  }
  return curl_easy_setopt(curl, option, arg);
}

static int hapsim_curl_easy_perform(void *curl) {
  CurlInterceptState *st = nullptr;
  if (curl) {
    pthread_mutex_lock(&g_curl_mu);
    auto it = g_curl_states.find(curl);
    if (it != g_curl_states.end()) st = it->second;
    pthread_mutex_unlock(&g_curl_mu);
  }

  if (st && st->is_preview_img_dl && st->orig_write_fn && st->orig_write_data) {
    st->buf.clear();
    curl_easy_setopt(curl, kCurlOptFollowLocation, static_cast<long>(1));
    curl_easy_setopt(curl, kCurlOptMaxRedirs, static_cast<long>(8));
    curl_easy_setopt(curl, kCurlOptConnectTimeout, static_cast<long>(10));
    curl_easy_setopt(curl, kCurlOptTimeout, static_cast<long>(20));
    curl_easy_setopt(curl, kCurlOptWriteFunction, reinterpret_cast<void *>(&hapsim_curl_capture_write));
    curl_easy_setopt(curl, kCurlOptWriteData, static_cast<void *>(st));

    int rc = curl_easy_perform(curl);

    // 还原原回调，避免复用句柄异常
    curl_easy_setopt(curl, kCurlOptWriteFunction, reinterpret_cast<void *>(st->orig_write_fn));
    curl_easy_setopt(curl, kCurlOptWriteData, st->orig_write_data);

    if (rc == 0 && !st->buf.empty()) {
      const uint8_t *deliver_ptr = st->buf.data();
      size_t deliver_len = st->buf.size();
      std::vector<uint8_t> png;
      if (is_avif_or_heif_magic(deliver_ptr, deliver_len)) {
        if (imageio_transcode_to_png(deliver_ptr, deliver_len, png) && !png.empty()) {
          deliver_ptr = png.data();
          deliver_len = png.size();
        }
      }
      st->orig_write_fn(const_cast<uint8_t *>(deliver_ptr), 1, deliver_len, st->orig_write_data);
    }
    st->buf.clear();
    return rc;
  }

  return curl_easy_perform(curl);
}

static void hapsim_curl_easy_cleanup(void *curl) {
  if (curl) {
    CurlInterceptState *st = nullptr;
    pthread_mutex_lock(&g_curl_mu);
    auto it = g_curl_states.find(curl);
    if (it != g_curl_states.end()) {
      st = it->second;
      g_curl_states.erase(it);
    }
    pthread_mutex_unlock(&g_curl_mu);
    delete st;
  }
  curl_easy_cleanup(curl);
}

HAPSIM_MC_INTERPOSE(hapsim_curl_easy_setopt, curl_easy_setopt);
HAPSIM_MC_INTERPOSE(hapsim_curl_easy_perform, curl_easy_perform);
HAPSIM_MC_INTERPOSE(hapsim_curl_easy_cleanup, curl_easy_cleanup);

// ============================================================================
// 3. 原生 OpenSSL 密码学模块 (hapsim_crypto -> @rpath/libcrypto_openssl.dylib)
// ============================================================================
extern "C" {
typedef struct evp_cipher_st EVP_CIPHER;
typedef struct evp_cipher_ctx_st EVP_CIPHER_CTX;
typedef struct evp_md_st EVP_MD;
typedef struct engine_st ENGINE;

const EVP_CIPHER *EVP_aes_128_gcm(void);
const EVP_CIPHER *EVP_aes_192_gcm(void);
const EVP_CIPHER *EVP_aes_256_gcm(void);
const EVP_CIPHER *EVP_aes_128_cbc(void);
const EVP_CIPHER *EVP_aes_192_cbc(void);
const EVP_CIPHER *EVP_aes_256_cbc(void);
const EVP_CIPHER *EVP_aes_128_ecb(void);
const EVP_CIPHER *EVP_aes_192_ecb(void);
const EVP_CIPHER *EVP_aes_256_ecb(void);
const EVP_CIPHER *EVP_aes_128_ctr(void);
const EVP_CIPHER *EVP_aes_192_ctr(void);
const EVP_CIPHER *EVP_aes_256_ctr(void);
const EVP_CIPHER *EVP_aes_128_cfb128(void);
const EVP_CIPHER *EVP_aes_192_cfb128(void);
const EVP_CIPHER *EVP_aes_256_cfb128(void);
const EVP_CIPHER *EVP_aes_128_ofb(void);
const EVP_CIPHER *EVP_aes_192_ofb(void);
const EVP_CIPHER *EVP_aes_256_ofb(void);

EVP_CIPHER_CTX *EVP_CIPHER_CTX_new(void);
void EVP_CIPHER_CTX_free(EVP_CIPHER_CTX *c);
int EVP_CIPHER_CTX_set_padding(EVP_CIPHER_CTX *c, int pad);
int EVP_CIPHER_CTX_ctrl(EVP_CIPHER_CTX *ctx, int type, int arg, void *ptr);
int EVP_EncryptInit_ex(EVP_CIPHER_CTX *ctx, const EVP_CIPHER *cipher, ENGINE *impl,
                       const unsigned char *key, const unsigned char *iv);
int EVP_EncryptUpdate(EVP_CIPHER_CTX *ctx, unsigned char *out, int *outl,
                      const unsigned char *in, int inl);
int EVP_EncryptFinal_ex(EVP_CIPHER_CTX *ctx, unsigned char *out, int *outl);
int EVP_DecryptInit_ex(EVP_CIPHER_CTX *ctx, const EVP_CIPHER *cipher, ENGINE *impl,
                       const unsigned char *key, const unsigned char *iv);
int EVP_DecryptUpdate(EVP_CIPHER_CTX *ctx, unsigned char *out, int *outl,
                      const unsigned char *in, int inl);
int EVP_DecryptFinal_ex(EVP_CIPHER_CTX *ctx, unsigned char *outm, int *outl);

const EVP_MD *EVP_md5(void);
const EVP_MD *EVP_sha1(void);
const EVP_MD *EVP_sha224(void);
const EVP_MD *EVP_sha256(void);
const EVP_MD *EVP_sha384(void);
const EVP_MD *EVP_sha512(void);
const EVP_MD *EVP_sm3(void);
int EVP_Digest(const void *data, size_t count, unsigned char *md, unsigned int *size,
               const EVP_MD *type, ENGINE *impl);
unsigned char *HMAC(const EVP_MD *evp_md, const void *key, int key_len,
                    const unsigned char *d, size_t n, unsigned char *md, unsigned int *md_len);
int PKCS5_PBKDF2_HMAC(const char *pass, int passlen, const unsigned char *salt, int saltlen,
                      int iter, const EVP_MD *digest, int keylen, unsigned char *out);
int RAND_bytes(unsigned char *buf, int num);
}

static constexpr int kEvpCtrlGcmSetIvLen = 0x9;
static constexpr int kEvpCtrlGcmGetTag = 0x10;
static constexpr int kEvpCtrlGcmSetTag = 0x11;

static std::string to_upper_ascii(std::string s) {
  for (char &c : s) {
    if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
  }
  return s;
}

static const EVP_MD *resolve_evp_md(const std::string &alg_raw) {
  std::string a = to_upper_ascii(alg_raw);
  std::string norm;
  for (char c : a) {
    if (c != '-' && c != '_') norm.push_back(c);
  }
  if (norm == "MD5") return EVP_md5();
  if (norm == "SHA1") return EVP_sha1();
  if (norm == "SHA224") return EVP_sha224();
  if (norm == "SHA256") return EVP_sha256();
  if (norm == "SHA384") return EVP_sha384();
  if (norm == "SHA512") return EVP_sha512();
  if (norm == "SM3") return EVP_sm3();
  return nullptr;
}

static const EVP_CIPHER *resolve_aes_cipher(size_t key_len, const std::string &mode_raw) {
  std::string m = to_upper_ascii(mode_raw);
  if (m == "GCM") {
    if (key_len == 16) return EVP_aes_128_gcm();
    if (key_len == 24) return EVP_aes_192_gcm();
    if (key_len == 32) return EVP_aes_256_gcm();
  } else if (m == "CBC") {
    if (key_len == 16) return EVP_aes_128_cbc();
    if (key_len == 24) return EVP_aes_192_cbc();
    if (key_len == 32) return EVP_aes_256_cbc();
  } else if (m == "ECB") {
    if (key_len == 16) return EVP_aes_128_ecb();
    if (key_len == 24) return EVP_aes_192_ecb();
    if (key_len == 32) return EVP_aes_256_ecb();
  } else if (m == "CTR") {
    if (key_len == 16) return EVP_aes_128_ctr();
    if (key_len == 24) return EVP_aes_192_ctr();
    if (key_len == 32) return EVP_aes_256_ctr();
  } else if (m == "CFB" || m == "CFB128") {
    if (key_len == 16) return EVP_aes_128_cfb128();
    if (key_len == 24) return EVP_aes_192_cfb128();
    if (key_len == 32) return EVP_aes_256_cfb128();
  } else if (m == "OFB") {
    if (key_len == 16) return EVP_aes_128_ofb();
    if (key_len == 24) return EVP_aes_192_ofb();
    if (key_len == 32) return EVP_aes_256_ofb();
  }
  return nullptr;
}

static napi_value napi_crypto_aes_gcm_crypt_sync(napi_env env, napi_callback_info info) {
  napi_value obj = nullptr;
  g_napi.create_object(env, &obj);
  auto fail = [&](const char *msg) {
    g_napi.set_named_property(env, obj, "error", make_str(env, msg));
    return obj;
  };

  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1) {
    return fail("missing opts");
  }

  bool encrypt = true;
  std::vector<uint8_t> key, iv, data, aad, tag;
  int32_t tag_len = 16;

  napi_value v = nullptr;
  if (get_prop(env, argv[0], "encrypt", v)) g_napi.get_value_bool(env, v, &encrypt);
  if (get_prop(env, argv[0], "key", v)) extract_bytes(env, v, key);
  if (get_prop(env, argv[0], "iv", v)) extract_bytes(env, v, iv);
  if (get_prop(env, argv[0], "data", v)) extract_bytes(env, v, data);
  if (get_prop(env, argv[0], "aad", v)) extract_bytes(env, v, aad);
  if (get_prop(env, argv[0], "authTag", v)) extract_bytes(env, v, tag);
  if (get_prop(env, argv[0], "tagLen", v)) g_napi.get_value_int32(env, v, &tag_len);
  if (tag_len < 4 || tag_len > 16) tag_len = 16;

  const EVP_CIPHER *cipher = resolve_aes_cipher(key.size(), "GCM");
  if (!cipher) return fail("invalid AES-GCM key length (must be 16/24/32)");
  if (iv.empty()) return fail("empty AES-GCM iv");

  EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
  if (!ctx) return fail("EVP_CIPHER_CTX_new failed");

  std::vector<uint8_t> out(data.size() + 32, 0);
  int outl1 = 0, outl2 = 0;

  if (encrypt) {
    bool ok = EVP_EncryptInit_ex(ctx, cipher, nullptr, nullptr, nullptr) == 1 &&
              EVP_CIPHER_CTX_ctrl(ctx, kEvpCtrlGcmSetIvLen, static_cast<int>(iv.size()), nullptr) == 1 &&
              EVP_EncryptInit_ex(ctx, nullptr, nullptr, key.data(), iv.data()) == 1;
    if (ok && !aad.empty()) {
      int dummy = 0;
      ok = EVP_EncryptUpdate(ctx, nullptr, &dummy, aad.data(), static_cast<int>(aad.size())) == 1;
    }
    if (ok && !data.empty()) {
      ok = EVP_EncryptUpdate(ctx, out.data(), &outl1, data.data(), static_cast<int>(data.size())) == 1;
    }
    if (ok) {
      ok = EVP_EncryptFinal_ex(ctx, out.data() + outl1, &outl2) == 1;
    }
    std::vector<uint8_t> out_tag(static_cast<size_t>(tag_len), 0);
    if (ok) {
      ok = EVP_CIPHER_CTX_ctrl(ctx, kEvpCtrlGcmGetTag, tag_len, out_tag.data()) == 1;
    }
    EVP_CIPHER_CTX_free(ctx);
    if (!ok) return fail("AES-GCM encrypt failed");
    out.resize(static_cast<size_t>(outl1 + outl2));
    g_napi.set_named_property(env, obj, "data", make_ab(env, out.data(), out.size()));
    g_napi.set_named_property(env, obj, "authTag", make_ab(env, out_tag.data(), out_tag.size()));
    return obj;
  } else {
    // 支持 authTag 单独传入，或省略时自动从密文末尾剥离 tag_len 字节
    const uint8_t *ct_ptr = data.data();
    size_t ct_len = data.size();
    std::vector<uint8_t> use_tag = tag;
    if (use_tag.empty()) {
      if (ct_len < static_cast<size_t>(tag_len)) {
        EVP_CIPHER_CTX_free(ctx);
        return fail("ciphertext shorter than authTag");
      }
      use_tag.assign(ct_ptr + (ct_len - static_cast<size_t>(tag_len)), ct_ptr + ct_len);
      ct_len -= static_cast<size_t>(tag_len);
    }

    bool ok = EVP_DecryptInit_ex(ctx, cipher, nullptr, nullptr, nullptr) == 1 &&
              EVP_CIPHER_CTX_ctrl(ctx, kEvpCtrlGcmSetIvLen, static_cast<int>(iv.size()), nullptr) == 1 &&
              EVP_DecryptInit_ex(ctx, nullptr, nullptr, key.data(), iv.data()) == 1;
    if (ok && !aad.empty()) {
      int dummy = 0;
      ok = EVP_DecryptUpdate(ctx, nullptr, &dummy, aad.data(), static_cast<int>(aad.size())) == 1;
    }
    if (ok && ct_len > 0) {
      ok = EVP_DecryptUpdate(ctx, out.data(), &outl1, ct_ptr, static_cast<int>(ct_len)) == 1;
    }
    if (ok) {
      ok = EVP_CIPHER_CTX_ctrl(ctx, kEvpCtrlGcmSetTag, static_cast<int>(use_tag.size()),
                               const_cast<uint8_t *>(use_tag.data())) == 1;
    }
    if (ok) {
      ok = EVP_DecryptFinal_ex(ctx, out.data() + outl1, &outl2) == 1;
    }
    EVP_CIPHER_CTX_free(ctx);
    if (!ok) return fail("AES-GCM decrypt/authTag verification failed");
    out.resize(static_cast<size_t>(outl1 + outl2));
    g_napi.set_named_property(env, obj, "data", make_ab(env, out.data(), out.size()));
    return obj;
  }
}

static napi_value napi_crypto_aes_cipher_sync(napi_env env, napi_callback_info info) {
  napi_value null_val = nullptr;
  g_napi.get_null(env, &null_val);
  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1) return null_val;

  bool encrypt = true;
  std::string mode = "CBC";
  std::string padding = "PKCS7";
  std::vector<uint8_t> key, iv, data;

  napi_value v = nullptr;
  if (get_prop(env, argv[0], "encrypt", v)) g_napi.get_value_bool(env, v, &encrypt);
  if (get_prop(env, argv[0], "mode", v)) js_to_str(env, v, mode);
  if (get_prop(env, argv[0], "padding", v)) js_to_str(env, v, padding);
  if (get_prop(env, argv[0], "key", v)) extract_bytes(env, v, key);
  if (get_prop(env, argv[0], "iv", v)) extract_bytes(env, v, iv);
  if (get_prop(env, argv[0], "data", v)) extract_bytes(env, v, data);

  const EVP_CIPHER *cipher = resolve_aes_cipher(key.size(), mode);
  if (!cipher) return null_val;
  if (to_upper_ascii(mode) != "ECB" && iv.size() < 16) iv.resize(16, 0);

  EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
  if (!ctx) return null_val;

  bool use_pad = (to_upper_ascii(padding) != "NONE" && to_upper_ascii(padding) != "NOPADDING");
  std::vector<uint8_t> out(data.size() + 32, 0);
  int outl1 = 0, outl2 = 0;
  bool ok = false;

  if (encrypt) {
    ok = EVP_EncryptInit_ex(ctx, cipher, nullptr, key.data(), iv.empty() ? nullptr : iv.data()) == 1;
    if (ok) EVP_CIPHER_CTX_set_padding(ctx, use_pad ? 1 : 0);
    if (ok && !data.empty()) {
      ok = EVP_EncryptUpdate(ctx, out.data(), &outl1, data.data(), static_cast<int>(data.size())) == 1;
    }
    if (ok) ok = EVP_EncryptFinal_ex(ctx, out.data() + outl1, &outl2) == 1;
  } else {
    ok = EVP_DecryptInit_ex(ctx, cipher, nullptr, key.data(), iv.empty() ? nullptr : iv.data()) == 1;
    if (ok) EVP_CIPHER_CTX_set_padding(ctx, use_pad ? 1 : 0);
    if (ok && !data.empty()) {
      ok = EVP_DecryptUpdate(ctx, out.data(), &outl1, data.data(), static_cast<int>(data.size())) == 1;
    }
    if (ok) ok = EVP_DecryptFinal_ex(ctx, out.data() + outl1, &outl2) == 1;
  }
  EVP_CIPHER_CTX_free(ctx);
  if (!ok) return null_val;
  out.resize(static_cast<size_t>(outl1 + outl2));
  napi_value ab = make_ab(env, out.data(), out.size());
  return ab ? ab : null_val;
}

static napi_value napi_crypto_digest_sync(napi_env env, napi_callback_info info) {
  napi_value null_val = nullptr;
  g_napi.get_null(env, &null_val);
  size_t argc = 2;
  napi_value argv[2] = {nullptr, nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 2) return null_val;

  std::string alg;
  std::vector<uint8_t> data;
  if (!js_to_str(env, argv[0], alg) || !extract_bytes(env, argv[1], data)) return null_val;
  const EVP_MD *md = resolve_evp_md(alg);
  if (!md) return null_val;

  uint8_t out[64];
  unsigned int out_len = 0;
  if (EVP_Digest(data.data(), data.size(), out, &out_len, md, nullptr) != 1) return null_val;
  napi_value ab = make_ab(env, out, out_len);
  return ab ? ab : null_val;
}

static napi_value napi_crypto_hmac_sync(napi_env env, napi_callback_info info) {
  napi_value null_val = nullptr;
  g_napi.get_null(env, &null_val);
  size_t argc = 3;
  napi_value argv[3] = {nullptr, nullptr, nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 3) return null_val;

  std::string alg;
  std::vector<uint8_t> key, data;
  if (!js_to_str(env, argv[0], alg) || !extract_bytes(env, argv[1], key) || !extract_bytes(env, argv[2], data)) {
    return null_val;
  }
  const EVP_MD *md = resolve_evp_md(alg);
  if (!md) return null_val;

  uint8_t out[64];
  unsigned int out_len = 0;
  if (!HMAC(md, key.data(), static_cast<int>(key.size()), data.data(), data.size(), out, &out_len)) {
    return null_val;
  }
  napi_value ab = make_ab(env, out, out_len);
  return ab ? ab : null_val;
}

static napi_value napi_crypto_pbkdf2_sync(napi_env env, napi_callback_info info) {
  napi_value null_val = nullptr;
  g_napi.get_null(env, &null_val);
  size_t argc = 5;
  napi_value argv[5] = {nullptr, nullptr, nullptr, nullptr, nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 4) return null_val;

  std::vector<uint8_t> pass, salt;
  int32_t iters = 0, key_len = 0;
  std::string alg = "SHA256";
  if (!extract_bytes(env, argv[0], pass) || !extract_bytes(env, argv[1], salt)) return null_val;
  if (g_napi.get_value_int32(env, argv[2], &iters) != napi_ok ||
      g_napi.get_value_int32(env, argv[3], &key_len) != napi_ok) return null_val;
  if (argc >= 5 && argv[4]) js_to_str(env, argv[4], alg);
  if (iters <= 0 || key_len <= 0 || key_len > 1024) return null_val;

  const EVP_MD *md = resolve_evp_md(alg);
  if (!md) return null_val;
  std::vector<uint8_t> out(static_cast<size_t>(key_len), 0);
  if (PKCS5_PBKDF2_HMAC(reinterpret_cast<const char *>(pass.data()), static_cast<int>(pass.size()),
                        salt.data(), static_cast<int>(salt.size()),
                        iters, md, key_len, out.data()) != 1) {
    return null_val;
  }
  napi_value ab = make_ab(env, out.data(), out.size());
  return ab ? ab : null_val;
}

static napi_value napi_crypto_random_bytes_sync(napi_env env, napi_callback_info info) {
  napi_value null_val = nullptr;
  g_napi.get_null(env, &null_val);
  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1) return null_val;
  int32_t len = 0;
  if (g_napi.get_value_int32(env, argv[0], &len) != napi_ok || len < 0 || len > 1024 * 1024) return null_val;
  std::vector<uint8_t> out(static_cast<size_t>(len), 0);
  if (len > 0 && RAND_bytes(out.data(), len) != 1) return null_val;
  napi_value ab = make_ab(env, out.data(), out.size());
  return ab ? ab : null_val;
}

// ============================================================================
// 4. NAPI 模块注册表
// ============================================================================
static ohos_napi_value hapsim_image_init(ohos_napi_env env_ptr, ohos_napi_value exports_ptr) {
  napi_env env = reinterpret_cast<napi_env>(env_ptr);
  napi_value exports = reinterpret_cast<napi_value>(exports_ptr);
  if (!ensure_napi()) return exports_ptr;
  napi_property_descriptor descs[] = {
      {"getImageInfoSync", nullptr, napi_img_get_info_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"decodeToRgbaSync", nullptr, napi_img_decode_to_rgba_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"decodeToFileSync", nullptr, napi_img_decode_to_file_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"encodeRgbaToFileSync", nullptr, napi_img_encode_rgba_to_file_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"packToDataSync", nullptr, napi_img_pack_to_data_sync, nullptr, nullptr, nullptr, 0, nullptr},
  };
  g_napi.define_properties(env, exports, sizeof(descs) / sizeof(descs[0]), descs);
  return exports_ptr;
}

static ohos_napi_value hapsim_crypto_init(ohos_napi_env env_ptr, ohos_napi_value exports_ptr) {
  napi_env env = reinterpret_cast<napi_env>(env_ptr);
  napi_value exports = reinterpret_cast<napi_value>(exports_ptr);
  if (!ensure_napi()) return exports_ptr;
  napi_property_descriptor descs[] = {
      {"aesGcmCryptSync", nullptr, napi_crypto_aes_gcm_crypt_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"aesCipherSync", nullptr, napi_crypto_aes_cipher_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"digestSync", nullptr, napi_crypto_digest_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"hmacSync", nullptr, napi_crypto_hmac_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"pbkdf2Sync", nullptr, napi_crypto_pbkdf2_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"randomBytesSync", nullptr, napi_crypto_random_bytes_sync, nullptr, nullptr, nullptr, 0, nullptr},
  };
  g_napi.define_properties(env, exports, sizeof(descs) / sizeof(descs[0]), descs);
  return exports_ptr;
}

static OhosNapiModule g_hapsim_image_mod = {
    1, 0, "", hapsim_image_init, "hapsim_image", nullptr, {nullptr, nullptr, nullptr, nullptr}};
static OhosNapiModule g_hapsim_image_mod_def = {
    1, 0, "", hapsim_image_init, "default/hapsim_image", nullptr, {nullptr, nullptr, nullptr, nullptr}};

static OhosNapiModule g_hapsim_crypto_mod = {
    1, 0, "", hapsim_crypto_init, "hapsim_crypto", nullptr, {nullptr, nullptr, nullptr, nullptr}};
static OhosNapiModule g_hapsim_crypto_mod_def = {
    1, 0, "", hapsim_crypto_init, "default/hapsim_crypto", nullptr, {nullptr, nullptr, nullptr, nullptr}};

}  // namespace

// ============================================================================
// 5. 公开 C 导出（供 libhapsim_elf.dylib 或原生组件调用）与桥接注册入口
// ============================================================================
extern "C" __attribute__((visibility("default")))
int hapsim_image_decode_to_rgba(const uint8_t *data, size_t len,
                                uint8_t **out_rgba, int32_t *out_w, int32_t *out_h) {
  if (!data || len < 4 || !out_rgba || !out_w || !out_h) return -1;
  std::vector<uint8_t> px;
  int32_t w = 0, h = 0;
  std::string mime;
  if (!imageio_decode_to_pixels(data, len, 0, 0, 0, false, px, w, h, mime) || px.empty()) return -1;
  auto *buf = static_cast<uint8_t *>(malloc(px.size()));
  if (!buf) return -1;
  memcpy(buf, px.data(), px.size());
  *out_rgba = buf;
  *out_w = w;
  *out_h = h;
  return 0;
}

extern "C" __attribute__((visibility("default")))
int hapsim_image_encode_rgba_to_png(const uint8_t *rgba, int32_t w, int32_t h,
                                    uint8_t **out_png, size_t *out_len) {
  if (!rgba || w <= 0 || h <= 0 || !out_png || !out_len) return -1;
  std::vector<uint8_t> png;
  if (!imageio_encode_pixels(rgba, w, h, false, "image/png", 0.92f, png) || png.empty()) return -1;
  auto *buf = static_cast<uint8_t *>(malloc(png.size()));
  if (!buf) return -1;
  memcpy(buf, png.data(), png.size());
  *out_png = buf;
  *out_len = png.size();
  return 0;
}

extern "C" void hapsim_register_media_crypto_modules(void) {
  if (!ensure_napi() || !g_napi.module_register) return;
  g_napi.module_register(&g_hapsim_image_mod);
  g_napi.module_register(&g_hapsim_image_mod_def);
  g_napi.module_register(&g_hapsim_crypto_mod);
  g_napi.module_register(&g_hapsim_crypto_mod_def);
  fprintf(stderr, "[hapsim-bridge] registered built-in NAPI modules: hapsim_image, hapsim_crypto (+ libcurl image enhancer)\n");
}
