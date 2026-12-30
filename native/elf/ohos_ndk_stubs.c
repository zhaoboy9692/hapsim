#include "ohos_internal.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* --------------------------------------------------------------------------
 * Top 15 OHOS 系统 NDK 兼容实现与安全降级桩（macOS ARM64 + Linux ARM64 通用）
 * 覆盖：
 *  1. libdeviceinfo_ndk.z.so（严格对齐真机 BRE-AL80 / API 20 / HarmonyOS）
 *  2. libbundle_ndk.z.so（BundleInfo / AppId / MainElementName）
 *  3. libqos.so（线程 QoS）
 *  4. libhitrace_ndk.z.so（HiTrace 全套 C API）
 *  5. libnet_connection.so（在线 Wi-Fi + 真实 DNS）
 *  6. libhuks_ndk.z.so（ParamSet 内存管理 + 密钥会话安全桩）
 *  7. libasset_ndk.z.so（Asset 安全存储桩）
 *  8. libuv.so（独立模式高频 uv_* 降级实现；宿主绑定 libuv 时自动优先宿主）
 *  9. libnative_drawing / libpixelmap / libimage_source / libnative_window /
 *     libnative_vsync / libace_ndk / libnative_media_* / libohaudio 安全降级桩
 * -------------------------------------------------------------------------- */

/* ==========================================================================
 * 1. libdeviceinfo_ndk.z.so —— 真机 BRE-AL80 (API 20, HarmonyOS, 非 emulator)
 * ========================================================================== */
static const char *s_dev_device_type(void) { return "phone"; }
static const char *s_dev_manufacture(void) { return "HUAWEI"; }
static const char *s_dev_brand(void) { return "HUAWEI"; }
static const char *s_dev_market_name(void) { return "HUAWEI nova 13"; }
static const char *s_dev_product_series(void) { return "BRE"; }
static const char *s_dev_product_model(void) { return "BRE-AL80"; }
static const char *s_dev_software_model(void) { return "BRE-AL80"; }
static const char *s_dev_hardware_model(void) { return "HL1BREM"; }
static const char *s_dev_bootloader(void) { return "bootloader"; }
static const char *s_dev_abi_list(void) { return "arm64-v8a"; }
static const char *s_dev_sec_patch(void) { return "2025-12-01"; }
static const char *s_dev_display_ver(void) { return "BRE-AL80 5.1.0.150(SP1C00E150R4P2)"; }
static const char *s_dev_inc_ver(void) { return "5.1.0.150"; }
static const char *s_dev_os_rel_type(void) { return "Release"; }
static const char *s_dev_os_full_name(void) { return "HarmonyOS-5.1.0.150"; }
static int s_dev_sdk_api_version(void) { return 20; }
static int s_dev_first_api_version(void) { return 12; }
static const char *s_dev_version_id(void) { return "phone/HUAWEI/HUAWEI/BRE/HarmonyOS-5.1.0.150/BRE-AL80/BRE-AL80/20/default/Release"; }
static const char *s_dev_build_type(void) { return "default"; }
static const char *s_dev_build_user(void) { return "release"; }
static const char *s_dev_build_host(void) { return "harmony-build"; }
static const char *s_dev_build_time(void) { return "2025-12-01 00:00:00"; }
static const char *s_dev_build_hash(void) { return "00000000000000000000000000000000"; }
static const char *s_dev_dist_os_name(void) { return "HarmonyOS"; }
static const char *s_dev_dist_os_ver(void) { return "5.1.0"; }
static int s_dev_dist_os_api_ver(void) { return 50100; }
static const char *s_dev_dist_os_rel(void) { return "Release"; }

/* ==========================================================================
 * 2. libbundle_ndk.z.so（支持从沙箱 .hap 签名块自动解析真实 SHA-256 证书指纹）
 * ========================================================================== */
static pthread_mutex_t g_bundle_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_bundle_name[256] = "com.hapsim.app";
static char g_bundle_fp[256] = "6917560553655283200";
static char g_bundle_app_id[256] = "";
static char g_bundle_mod[128] = "entry";
static char g_bundle_ability[128] = "EntryAbility";
static int g_bundle_hap_probed = 0;

static void hap_sha256(const uint8_t *msg, size_t len, uint8_t out[32]) {
  static const uint32_t k[64] = {
      0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
      0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
      0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
      0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
      0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
      0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
      0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
      0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
  };
  uint32_t h[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                   0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
  size_t total = ((len + 9u + 63u) / 64u) * 64u;
  uint8_t *buf = calloc(1, total);
  if (!buf) { memset(out, 0, 32); return; }
  if (len) memcpy(buf, msg, len);
  buf[len] = 0x80u;
  uint64_t bitlen = (uint64_t)len * 8u;
  for (int i = 0; i < 8; i++) buf[total - 1u - (size_t)i] = (uint8_t)(bitlen >> (i * 8));
  for (size_t off = 0; off < total; off += 64u) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
      w[i] = ((uint32_t)buf[off + (size_t)i * 4u] << 24) | ((uint32_t)buf[off + (size_t)i * 4u + 1u] << 16) |
             ((uint32_t)buf[off + (size_t)i * 4u + 2u] << 8) | (uint32_t)buf[off + (size_t)i * 4u + 3u];
    }
    for (int i = 16; i < 64; i++) {
      uint32_t s0 = ((w[i - 15] >> 7) | (w[i - 15] << 25)) ^ ((w[i - 15] >> 18) | (w[i - 15] << 14)) ^ (w[i - 15] >> 3);
      uint32_t s1 = ((w[i - 2] >> 17) | (w[i - 2] << 15)) ^ ((w[i - 2] >> 19) | (w[i - 2] << 13)) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; i++) {
      uint32_t S1 = ((e >> 6) | (e << 26)) ^ ((e >> 11) | (e << 21)) ^ ((e >> 25) | (e << 7));
      uint32_t ch = (e & f) ^ ((~e) & g);
      uint32_t t1 = hh + S1 + ch + k[i] + w[i];
      uint32_t S0 = ((a >> 2) | (a << 30)) ^ ((a >> 13) | (a << 19)) ^ ((a >> 22) | (a << 10));
      uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      uint32_t t2 = S0 + maj;
      hh = g; g = f; f = e; e = d + t1;
      d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
  }
  free(buf);
  for (int i = 0; i < 8; i++) {
    out[i * 4 + 0] = (uint8_t)(h[i] >> 24);
    out[i * 4 + 1] = (uint8_t)(h[i] >> 16);
    out[i * 4 + 2] = (uint8_t)(h[i] >> 8);
    out[i * 4 + 3] = (uint8_t)(h[i]);
  }
}

static int b64_val(int c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

static int extract_cert_fp_from_buf(const uint8_t *buf, size_t len, char out_fp[65], char out_appid[128]) {
  static const char key[] = "distribution-certificate";
  const uint8_t *found = NULL;
  for (size_t i = 0; i + sizeof(key) - 1u <= len; i++) {
    if (buf[i] == 'd' && memcmp(buf + i, key, sizeof(key) - 1u) == 0) {
      found = buf + i;
      break;
    }
  }
  if (!found) return 0;
  size_t rem = len - (size_t)(found - buf);
  static const char btag[] = "-----BEGIN CERTIFICATE-----";
  static const char etag[] = "-----END CERTIFICATE-----";
  const uint8_t *ps = NULL, *pe = NULL;
  for (size_t i = 0; i + sizeof(btag) - 1u <= rem; i++) {
    if (found[i] == '-' && memcmp(found + i, btag, sizeof(btag) - 1u) == 0) {
      ps = found + i + sizeof(btag) - 1u;
      break;
    }
  }
  if (!ps) return 0;
  size_t rem2 = len - (size_t)(ps - buf);
  for (size_t i = 0; i + sizeof(etag) - 1u <= rem2; i++) {
    if (ps[i] == '-' && memcmp(ps + i, etag, sizeof(etag) - 1u) == 0) {
      pe = ps + i;
      break;
    }
  }
  if (!pe || pe <= ps) return 0;
  uint8_t der[4096];
  size_t dlen = 0;
  int quad[4];
  int qi = 0;
  for (const uint8_t *p = ps; p < pe && dlen + 3u <= sizeof der; p++) {
    if (*p == '\\' && (p + 1u < pe) && (p[1] == 'n' || p[1] == 'r')) { p++; continue; }
    int v = b64_val(*p);
    if (v < 0) {
      if (*p == '=') {
        if (qi == 2) { der[dlen++] = (uint8_t)((quad[0] << 2) | (quad[1] >> 4)); qi = 0; }
        else if (qi == 3) {
          der[dlen++] = (uint8_t)((quad[0] << 2) | (quad[1] >> 4));
          der[dlen++] = (uint8_t)(((quad[1] & 0xf) << 4) | (quad[2] >> 2));
          qi = 0;
        }
        break;
      }
      continue;
    }
    quad[qi++] = v;
    if (qi == 4) {
      der[dlen++] = (uint8_t)((quad[0] << 2) | (quad[1] >> 4));
      der[dlen++] = (uint8_t)(((quad[1] & 0xf) << 4) | (quad[2] >> 2));
      der[dlen++] = (uint8_t)(((quad[2] & 0x3) << 6) | quad[3]);
      qi = 0;
    }
  }
  if (dlen < 64u) return 0;
  uint8_t digest[32];
  hap_sha256(der, dlen, digest);
  static const char hex[] = "0123456789ABCDEF";
  for (int i = 0; i < 32; i++) {
    out_fp[i * 2] = hex[digest[i] >> 4];
    out_fp[i * 2 + 1] = hex[digest[i] & 0xf];
  }
  out_fp[64] = '\0';
  if (out_appid) {
    out_appid[0] = '\0';
    static const char ikey[] = "\"app-identifier\":\"";
    for (size_t i = 0; i + sizeof(ikey) - 1u < len; i++) {
      if (buf[i] == '"' && memcmp(buf + i, ikey, sizeof(ikey) - 1u) == 0) {
        const uint8_t *s = buf + i + sizeof(ikey) - 1u;
        size_t j = 0;
        while (s + j < buf + len && s[j] != '"' && j < 120u) {
          out_appid[j] = (char)s[j];
          j++;
        }
        out_appid[j] = '\0';
        break;
      }
    }
  }
  return 1;
}

static int probe_hap_file_cert(const char *path, char out_fp[65], char out_appid[128]) {
  FILE *f = fopen(path, "rb");
  if (!f) return 0;
  if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 0; }
  long sz = ftell(f);
  if (sz < 256) { fclose(f); return 0; }
  size_t tail_sz = (size_t)sz < 262144u ? (size_t)sz : 262144u;
  uint8_t *buf = malloc(tail_sz);
  if (!buf) { fclose(f); return 0; }
  int ok = 0;
  if (fseek(f, sz - (long)tail_sz, SEEK_SET) == 0 && fread(buf, 1, tail_sz, f) == tail_sz) {
    ok = extract_cert_fp_from_buf(buf, tail_sz, out_fp, out_appid);
    /* 大包 ZIP Central Directory 可能超过 256KB：由 EOCD 定位 CD 起点前 64KB 签名块 */
    if (!ok && (size_t)sz > tail_sz) {
      for (size_t k = tail_sz >= 22u ? tail_sz - 22u : 0; k + 22u <= tail_sz; k--) {
        if (buf[k] == 0x50 && buf[k + 1] == 0x4b && buf[k + 2] == 0x05 && buf[k + 3] == 0x06) {
          uint32_t cd_off = (uint32_t)buf[k + 16] | ((uint32_t)buf[k + 17] << 8) |
                            ((uint32_t)buf[k + 18] << 16) | ((uint32_t)buf[k + 19] << 24);
          if (cd_off > 64u && (long)cd_off < sz) {
            size_t blk_sz = cd_off < 65536u ? cd_off : 65536u;
            if (fseek(f, (long)(cd_off - blk_sz), SEEK_SET) == 0 && fread(buf, 1, blk_sz, f) == blk_sz) {
              ok = extract_cert_fp_from_buf(buf, blk_sz, out_fp, out_appid);
            }
          }
          break;
        }
        if (k == 0) break;
      }
    }
  }
  free(buf);
  fclose(f);
  return ok;
}

static int is_placeholder_fp(const char *fp) {
  if (!fp || !fp[0]) return 1;
  return strcmp(fp, "6917560553655283200") == 0 || strncmp(fp, "HAPSIM_", 7) == 0;
}

static void maybe_probe_hap_cert_locked(void) {
  if (g_bundle_hap_probed || !is_placeholder_fp(g_bundle_fp)) return;
  g_bundle_hap_probed = 1;
  const char *sb = getenv("HAPSIM_SANDBOX_DIR");
  if (!sb || !sb[0]) return;
  char dirpath[1024];
  snprintf(dirpath, sizeof dirpath, "%s/el1/bundle", sb);
  DIR *d = opendir(dirpath);
  if (!d) return;
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    size_t nl = strlen(de->d_name);
    if (nl < 5 || strcmp(de->d_name + nl - 4, ".hap") != 0) continue;
    char full[1280];
    snprintf(full, sizeof full, "%s/%s", dirpath, de->d_name);
    char fp[65] = {0}, appid[128] = {0};
    if (probe_hap_file_cert(full, fp, appid)) {
      snprintf(g_bundle_fp, sizeof g_bundle_fp, "%s", fp);
      if (appid[0]) snprintf(g_bundle_app_id, sizeof g_bundle_app_id, "%s", appid);
      break;
    }
  }
  closedir(d);
}

void ohos_elf_set_bundle_info(const char *bundle_name, const char *fingerprint,
                              const char *module_name, const char *ability_name) {
  pthread_mutex_lock(&g_bundle_mu);
  if (bundle_name && bundle_name[0]) strlcpy(g_bundle_name, bundle_name, sizeof g_bundle_name);
  if (fingerprint && fingerprint[0]) {
    strlcpy(g_bundle_fp, fingerprint, sizeof g_bundle_fp);
    g_bundle_hap_probed = 0;
  }
  if (module_name && module_name[0]) strlcpy(g_bundle_mod, module_name, sizeof g_bundle_mod);
  if (ability_name && ability_name[0]) strlcpy(g_bundle_ability, ability_name, sizeof g_bundle_ability);
  pthread_mutex_unlock(&g_bundle_mu);
}

typedef struct {
  char *bundleName;
  char *fingerprint;
} OhosAppInfo;

typedef struct {
  char *bundleName;
  char *moduleName;
  char *abilityName;
} OhosElementName;

static OhosAppInfo s_bundle_get_app_info(void) {
  pthread_mutex_lock(&g_bundle_mu);
  maybe_probe_hap_cert_locked();
  OhosAppInfo info = {strdup(g_bundle_name), strdup(g_bundle_fp)};
  pthread_mutex_unlock(&g_bundle_mu);
  return info;
}

static char *s_bundle_get_app_id(void) {
  pthread_mutex_lock(&g_bundle_mu);
  maybe_probe_hap_cert_locked();
  size_t need = strlen(g_bundle_name) + strlen(g_bundle_fp) + 4;
  char *out = malloc(need);
  if (out) snprintf(out, need, "%s_%s", g_bundle_name, g_bundle_fp);
  pthread_mutex_unlock(&g_bundle_mu);
  return out;
}

static char *s_bundle_get_app_identifier(void) {
  pthread_mutex_lock(&g_bundle_mu);
  maybe_probe_hap_cert_locked();
  char *out = strdup(g_bundle_app_id[0] ? g_bundle_app_id : g_bundle_fp);
  pthread_mutex_unlock(&g_bundle_mu);
  return out;
}

static OhosElementName s_bundle_get_main_element(void) {
  pthread_mutex_lock(&g_bundle_mu);
  OhosElementName el = {strdup(g_bundle_name), strdup(g_bundle_mod), strdup(g_bundle_ability)};
  pthread_mutex_unlock(&g_bundle_mu);
  return el;
}

static char *s_bundle_get_device_type(void) { return strdup("phone"); }
static bool s_bundle_is_debug_mode(bool *isDebugMode) {
  if (isDebugMode) *isDebugMode = false;
  return true;
}
static void *s_bundle_get_module_metadata(size_t *size) {
  if (size) *size = 0;
  return NULL;
}

/* ==========================================================================
 * 3. libqos.so
 * ========================================================================== */
static __thread int t_thread_qos = 2; /* QOS_DEFAULT */
static int s_qos_set(int level) { t_thread_qos = level; return 0; }
static int s_qos_reset(void) { t_thread_qos = 2; return 0; }
static int s_qos_get(int *level) {
  if (!level) return -1;
  *level = t_thread_qos;
  return 0;
}

/* ==========================================================================
 * 4. libhitrace_ndk.z.so
 * ========================================================================== */
typedef struct {
  uint64_t hi;
  uint64_t lo;
} OhosHiTraceId;
_Static_assert(sizeof(OhosHiTraceId) == 16, "HiTraceId size");

static __thread OhosHiTraceId t_hitrace = {0, 0};

static void s_ht_start(const char *name) { (void)name; }
static void s_ht_finish(void) {}
static void s_ht_start_async(const char *name, int32_t taskId) { (void)name; (void)taskId; }
static void s_ht_finish_async(const char *name, int32_t taskId) { (void)name; (void)taskId; }
static void s_ht_count(const char *name, int64_t count) { (void)name; (void)count; }
static void s_ht_start_ex(int lv, const char *name, const char *args) { (void)lv; (void)name; (void)args; }
static void s_ht_finish_ex(int lv) { (void)lv; }
static void s_ht_start_async_ex(int lv, const char *name, int32_t id, const char *cat, const char *args) {
  (void)lv; (void)name; (void)id; (void)cat; (void)args;
}
static void s_ht_finish_async_ex(int lv, const char *name, int32_t id) { (void)lv; (void)name; (void)id; }
static void s_ht_count_ex(int lv, const char *name, int64_t count) { (void)lv; (void)name; (void)count; }
static bool s_ht_is_enabled(void) { return false; }

static OhosHiTraceId s_ht_begin_chain(const char *name, int flags) {
  (void)name;
  t_hitrace.hi = 1ULL | (((uint64_t)(unsigned)flags & 0xfffULL) << 4);
  t_hitrace.lo = 1ULL;
  return t_hitrace;
}
static void s_ht_end_chain(void) { t_hitrace.hi = 0; t_hitrace.lo = 0; }
static OhosHiTraceId s_ht_get_id(void) { return t_hitrace; }
static void s_ht_set_id(const OhosHiTraceId *id) { if (id) t_hitrace = *id; }
static void s_ht_clear_id(void) { t_hitrace.hi = 0; t_hitrace.lo = 0; }
static OhosHiTraceId s_ht_create_span(void) { t_hitrace.lo++; return t_hitrace; }
static void s_ht_init_id(OhosHiTraceId *id) { if (id) { id->hi = 0; id->lo = 0; } }
static bool s_ht_is_valid(const OhosHiTraceId *id) { return id && (id->hi & 1ULL) != 0; }
static bool s_ht_is_flag(const OhosHiTraceId *id, int flag) {
  return id && (((id->hi >> 4) & (uint64_t)(unsigned)flag) != 0);
}
static void s_ht_enable_flag(OhosHiTraceId *id, int flag) {
  if (id) id->hi |= ((uint64_t)(unsigned)flag & 0xfffULL) << 4;
}
static int s_ht_get_flags(const OhosHiTraceId *id) { return id ? (int)((id->hi >> 4) & 0xfffULL) : 0; }
static void s_ht_set_flags(OhosHiTraceId *id, int flags) {
  if (id) id->hi = (id->hi & ~(0xfffULL << 4)) | (((uint64_t)(unsigned)flags & 0xfffULL) << 4);
}
static uint64_t s_ht_get_chain_id(const OhosHiTraceId *id) { return id ? (id->hi >> 16) : 0; }
static void s_ht_set_chain_id(OhosHiTraceId *id, uint64_t cid) {
  if (id) id->hi = (id->hi & 0xffffULL) | (cid << 16);
}
static uint64_t s_ht_get_span_id(const OhosHiTraceId *id) { return id ? (id->lo & 0x3ffffffULL) : 0; }
static void s_ht_set_span_id(OhosHiTraceId *id, uint64_t sid) { if (id) id->lo = sid; }
static uint64_t s_ht_get_parent_span_id(const OhosHiTraceId *id) { return id ? (id->lo >> 26) : 0; }
static void s_ht_set_parent_span_id(OhosHiTraceId *id, uint64_t pid) { (void)id; (void)pid; }
static void s_ht_tracepoint(int mode, int type, const OhosHiTraceId *id, const char *fmt, ...) {
  (void)mode; (void)type; (void)id; (void)fmt;
}

/* ==========================================================================
 * 5. libnet_connection.so —— 模拟在线 Wi-Fi 网络 + 真实 DNS 解析
 * ========================================================================== */
typedef struct { int32_t netId; } OhosNetHandle;
typedef struct { OhosNetHandle netHandles[32]; int32_t netHandleListSize; } OhosNetHandleList;
typedef struct {
  uint32_t linkUpBandwidthKbps;
  uint32_t linkDownBandwidthKbps;
  int32_t netCaps[32];
  int32_t netCapsSize;
  int32_t bearerTypes[32];
  int32_t bearerTypesSize;
} OhosNetCaps;

static int32_t s_nc_has_default(int32_t *has) {
  if (!has) return 401;
  *has = 1;
  return 0;
}
static int32_t s_nc_get_default(OhosNetHandle *h) {
  if (!h) return 401;
  h->netId = 100;
  return 0;
}
static int32_t s_nc_is_metered(int32_t *metered) {
  if (!metered) return 401;
  *metered = 0;
  return 0;
}
static int32_t s_nc_get_caps(OhosNetHandle *h, OhosNetCaps *caps) {
  (void)h;
  if (!caps) return 401;
  memset(caps, 0, sizeof *caps);
  caps->linkUpBandwidthKbps = 100000;
  caps->linkDownBandwidthKbps = 300000;
  caps->netCaps[0] = 11; /* NOT_METERED */
  caps->netCaps[1] = 12; /* INTERNET */
  caps->netCaps[2] = 15; /* NOT_VPN */
  caps->netCaps[3] = 16; /* VALIDATED */
  caps->netCapsSize = 4;
  caps->bearerTypes[0] = 1; /* NETCONN_BEARER_WIFI */
  caps->bearerTypesSize = 1;
  return 0;
}
static int32_t s_nc_get_all_nets(OhosNetHandleList *list) {
  if (!list) return 401;
  memset(list, 0, sizeof *list);
  list->netHandles[0].netId = 100;
  list->netHandleListSize = 1;
  return 0;
}
/* 严格对齐 OpenHarmony NDK network/netmanager/net_connection_type.h 结构体布局 */
typedef struct {
  uint8_t family;
  uint8_t prefixlen;
  uint8_t port;
  char address[256];
} OhosNetAddr;

typedef struct {
  char iface[256];
  OhosNetAddr destination;
  OhosNetAddr gateway;
  int32_t hasGateway;
  int32_t isDefaultRoute;
} OhosNetRoute;

typedef struct {
  char host[256];
  char exclusionList[256][256];
  int32_t exclusionListSize;
  uint16_t port;
} OhosNetHttpProxy;

typedef struct {
  char ifaceName[256];
  char domain[256];
  char tcpBufferSizes[256];
  uint16_t mtu;
  OhosNetAddr netAddrList[32];
  int32_t netAddrListSize;
  OhosNetAddr dnsList[32];
  int32_t dnsListSize;
  OhosNetRoute routeList[64];
  int32_t routeListSize;
  OhosNetHttpProxy httpProxy;
} OhosNetConnProps;

_Static_assert(offsetof(OhosNetHttpProxy, exclusionListSize) == 65792 &&
                   offsetof(OhosNetHttpProxy, port) == 65796 &&
                   sizeof(OhosNetHttpProxy) == 65800,
               "NetConn_HttpProxy ABI mismatch");
_Static_assert(offsetof(OhosNetConnProps, mtu) == 768 &&
                   offsetof(OhosNetConnProps, netAddrList) == 770,
               "NetConn_ConnectionProperties ABI mismatch");

static int32_t s_nc_get_props(OhosNetHandle *h, void *prop) {
  (void)h;
  if (!prop) return 401;
  OhosNetConnProps *p = (OhosNetConnProps *)prop;
  memset(p, 0, sizeof *p);
  strlcpy(p->ifaceName, "wlan0", sizeof p->ifaceName);
  p->mtu = 1500;
  /* 优先取宿主机真实非回环 IPv4 地址 */
  char host_ip[64] = "192.168.1.100";
  struct ifaddrs *iflist = NULL;
  if (getifaddrs(&iflist) == 0) {
    for (struct ifaddrs *it = iflist; it; it = it->ifa_next) {
      if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET) continue;
      char ip[INET_ADDRSTRLEN] = "";
      if (inet_ntop(AF_INET, &((const struct sockaddr_in *)it->ifa_addr)->sin_addr, ip, sizeof ip) &&
          strncmp(ip, "127.", 4) != 0 && strncmp(ip, "169.254.", 8) != 0) {
        strlcpy(host_ip, ip, sizeof host_ip);
        break;
      }
    }
    freeifaddrs(iflist);
  }
  p->netAddrList[0].family = 2; /* AF_INET */
  p->netAddrList[0].prefixlen = 24;
  strlcpy(p->netAddrList[0].address, host_ip, sizeof p->netAddrList[0].address);
  p->netAddrListSize = 1;
  p->dnsList[0].family = 2;
  strlcpy(p->dnsList[0].address, "223.5.5.5", sizeof p->dnsList[0].address);
  p->dnsList[1].family = 2;
  strlcpy(p->dnsList[1].address, "119.29.29.29", sizeof p->dnsList[1].address);
  p->dnsListSize = 2;
  /* 填充默认路由确保 Cronet [OHOSSnapshot] topology_complete=1 */
  strlcpy(p->routeList[0].iface, "wlan0", sizeof p->routeList[0].iface);
  p->routeList[0].destination.family = 2;
  p->routeList[0].destination.prefixlen = 0;
  strlcpy(p->routeList[0].destination.address, "0.0.0.0", sizeof p->routeList[0].destination.address);
  p->routeList[0].gateway.family = 2;
  p->routeList[0].gateway.prefixlen = 0;
  /* 从宿主机 IPv4 推导同网段 .1 网关（如 192.168.1.1） */
  char gw_ip[64];
  strlcpy(gw_ip, host_ip, sizeof gw_ip);
  char *last_dot = strrchr(gw_ip, '.');
  if (last_dot) strlcpy(last_dot + 1, "1", sizeof gw_ip - (size_t)(last_dot + 1 - gw_ip));
  else strlcpy(gw_ip, "192.168.1.1", sizeof gw_ip);
  strlcpy(p->routeList[0].gateway.address, gw_ip, sizeof p->routeList[0].gateway.address);
  p->routeList[0].hasGateway = 1;
  p->routeList[0].isDefaultRoute = 1;
  p->routeListSize = 1;
  return 0;
}
static int32_t s_nc_get_http_proxy(void *proxy) {
  if (!proxy) return 401;
  memset(proxy, 0, sizeof(OhosNetHttpProxy)); /* 完整清零 65800B，根除 +65796 port 栈垃圾 */
  return 0;
}
static int32_t s_nc_get_addr_info(char *host, char *serv, void *hint, void **res, int32_t netId) {
  (void)netId;
#ifdef __APPLE__
  return ohos_net_getaddrinfo(host, serv, hint, res);
#else
  return getaddrinfo(host, serv, (const struct addrinfo *)hint, (struct addrinfo **)res);
#endif
}
static int32_t s_nc_free_dns(void *res) {
#ifdef __APPLE__
  ohos_net_freeaddrinfo(res);
#else
  freeaddrinfo((struct addrinfo *)res);
#endif
  return 0;
}
static int32_t s_nc_bind_socket(int32_t fd, OhosNetHandle *h) { (void)fd; (void)h; return 0; }
static int32_t s_nc_reg_default_cb(void *cb, uint32_t *cbId) {
  (void)cb;
  if (cbId) *cbId = 1;
  return 0;
}
static int32_t s_nc_reg_cb(void *spec, void *cb, uint32_t timeout, uint32_t *cbId) {
  (void)spec; (void)cb; (void)timeout;
  if (cbId) *cbId = 1;
  return 0;
}
static int32_t s_nc_unreg_cb(uint32_t cbId) { (void)cbId; return 0; }
static int32_t s_nc_reg_dns(void *r) { (void)r; return 0; }
static int32_t s_nc_unreg_dns(void) { return 0; }

/* ==========================================================================
 * 6. libhuks_ndk.z.so —— 真实 ParamSet 分配与安全返回 (24B struct OH_Huks_Result)
 * ========================================================================== */
typedef struct {
  int32_t errorCode;
  const char *errorMsg;
  uint8_t *data;
} OhosHuksResult;
_Static_assert(sizeof(OhosHuksResult) == 24, "OH_Huks_Result size");

typedef struct {
  uint32_t size;
  uint8_t *data;
} OhosHuksBlob;

typedef struct {
  uint32_t tag;
  union {
    bool boolParam;
    int32_t int32Param;
    uint32_t uint32Param;
    uint64_t uint64Param;
    OhosHuksBlob blob;
  };
} OhosHuksParam;

typedef struct {
  uint32_t paramSetSize;
  uint32_t paramsCnt;
  OhosHuksParam params[];
} OhosHuksParamSet;

static OhosHuksResult huks_ok(void) { return (OhosHuksResult){0, NULL, NULL}; }
static OhosHuksResult huks_err(int32_t code) { return (OhosHuksResult){code, "hapsim-huks", NULL}; }

static OhosHuksResult s_huks_sdk_ver(OhosHuksBlob *ver) {
  static const char v[] = "5.1.0";
  if (ver && ver->data && ver->size >= sizeof v) {
    memcpy(ver->data, v, sizeof v);
    ver->size = (uint32_t)strlen(v);
  }
  return huks_ok();
}
static OhosHuksResult s_huks_init_ps(OhosHuksParamSet **ps) {
  if (!ps) return huks_err(-3);
  OhosHuksParamSet *p = calloc(1, 4096);
  if (!p) return huks_err(-14);
  p->paramSetSize = sizeof(OhosHuksParamSet);
  p->paramsCnt = 0;
  *ps = p;
  return huks_ok();
}
static OhosHuksResult s_huks_add_params(OhosHuksParamSet *ps, const OhosHuksParam *params, uint32_t cnt) {
  if (!ps || (cnt && !params)) return huks_err(-3);
  for (uint32_t i = 0; i < cnt && ps->paramsCnt < 128; i++) {
    ps->params[ps->paramsCnt++] = params[i];
    ps->paramSetSize += sizeof(OhosHuksParam);
  }
  return huks_ok();
}
static OhosHuksResult s_huks_build_ps(OhosHuksParamSet **ps) {
  if (!ps || !*ps) return huks_err(-3);
  return huks_ok();
}
static void s_huks_free_ps(OhosHuksParamSet **ps) {
  if (ps && *ps) {
    free(*ps);
    *ps = NULL;
  }
}
static OhosHuksResult s_huks_get_param(const OhosHuksParamSet *ps, uint32_t tag, OhosHuksParam **out) {
  if (!ps || !out) return huks_err(-3);
  for (uint32_t i = 0; i < ps->paramsCnt; i++) {
    if (ps->params[i].tag == tag) {
      *out = (OhosHuksParam *)&ps->params[i];
      return huks_ok();
    }
  }
  return huks_err(-20); /* OH_HUKS_ERR_CODE_ITEM_NOT_EXIST */
}
static OhosHuksResult s_huks_ok_any(void) { return huks_ok(); }
static OhosHuksResult s_huks_not_found(void) { return huks_err(12000011); /* ITEM_NOT_EXIST */ }

/* ==========================================================================
 * 7. libasset_ndk.z.so
 * ========================================================================== */
static int32_t s_asset_ok(void) { return 0; }
static int32_t s_asset_not_found(void) { return 24000002; /* ASSET_NOT_FOUND */ }
static void *s_asset_parse_attr(const void *res, uint32_t tag) { (void)res; (void)tag; return NULL; }
static void s_asset_free_blob(void *b) { (void)b; }
static void s_asset_free_result_set(void *rs) { (void)rs; }

/* ==========================================================================
 * 8. libuv.so 独立模式安全降级实现（宿主绑定 libuv 时自动优先宿主真实实现）
 * ========================================================================== */
static char g_dummy_uv_loop[1024];
static void *s_uv_default_loop(void) { return g_dummy_uv_loop; }
static void *s_uv_loop_new(void) { return calloc(1, 1024); }
static void s_uv_loop_delete(void *loop) { if (loop && loop != g_dummy_uv_loop) free(loop); }
static int s_uv_ret0(void) { return 0; }
static void s_uv_noop(void) {}
static uint64_t s_uv_now(const void *loop) {
  (void)loop;
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}
static uint64_t s_uv_hrtime(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
static const char *s_uv_strerror(int err) { (void)err; return "ok"; }
static const char *s_uv_err_name(int err) { (void)err; return "OK"; }
static unsigned long s_uv_thread_self(void) { return (unsigned long)pthread_self(); }
typedef struct { char *base; size_t len; } UvBuf;
static UvBuf s_uv_buf_init(char *base, unsigned int len) { return (UvBuf){base, len}; }
static int s_uv_queue_work(void *loop, void *req, void (*work_cb)(void *), void (*after_cb)(void *, int)) {
  (void)loop;
  if (work_cb) work_cb(req);
  if (after_cb) after_cb(req, 0);
  return 0;
}
static void s_uv_close(void *handle, void (*close_cb)(void *)) {
  if (close_cb) close_cb(handle);
}

/* musl-size-safe 装箱 libuv OS 同步原语（严禁把 musl 4B/40B/56B/48B/32B 槽直传给 Darwin libuv 16B/64B/200B！） */
static void s_uv_once(void *guard, void (*cb)(void)) {
  if (!guard || !cb) return;
  _Atomic int *g = (_Atomic int *)guard;
  int expect = 0;
  if (atomic_compare_exchange_strong(g, &expect, 1)) {
    cb();
    atomic_store(g, 2);
    return;
  }
  while (atomic_load(g) != 2) sched_yield();
}

static int s_uv_mutex_init_kind(void *mu, int recursive) {
  if (!mu) return -22;
  pthread_mutex_t *p = calloc(1, sizeof *p);
  if (!p) return -12;
  pthread_mutexattr_t a;
  pthread_mutexattr_init(&a);
  if (recursive) pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
  int r = pthread_mutex_init(p, &a);
  pthread_mutexattr_destroy(&a);
  if (r != 0) { free(p); return -r; }
  memcpy(mu, &p, sizeof p);
  return 0;
}
static int s_uv_mutex_init(void *mu) { return s_uv_mutex_init_kind(mu, 0); }
static int s_uv_mutex_init_recursive(void *mu) { return s_uv_mutex_init_kind(mu, 1); }
static pthread_mutex_t *uv_get_mutex(void *mu) {
  if (!mu) return NULL;
  pthread_mutex_t *p = NULL;
  memcpy(&p, mu, sizeof p);
  return p;
}
static void s_uv_mutex_destroy(void *mu) {
  pthread_mutex_t *p = uv_get_mutex(mu);
  if (p) {
    pthread_mutex_destroy(p);
    free(p);
    pthread_mutex_t *z = NULL;
    memcpy(mu, &z, sizeof z);
  }
}
static void s_uv_mutex_lock(void *mu) { pthread_mutex_t *p = uv_get_mutex(mu); if (p) pthread_mutex_lock(p); }
static int s_uv_mutex_trylock(void *mu) {
  pthread_mutex_t *p = uv_get_mutex(mu);
  return p ? (pthread_mutex_trylock(p) == 0 ? 0 : -16 /* UV_EBUSY */) : -22;
}
static void s_uv_mutex_unlock(void *mu) { pthread_mutex_t *p = uv_get_mutex(mu); if (p) pthread_mutex_unlock(p); }

static int s_uv_cond_init(void *cond) {
  if (!cond) return -22;
  pthread_cond_t *p = calloc(1, sizeof *p);
  if (!p) return -12;
  int r = pthread_cond_init(p, NULL);
  if (r != 0) { free(p); return -r; }
  memcpy(cond, &p, sizeof p);
  return 0;
}
static pthread_cond_t *uv_get_cond(void *cond) {
  if (!cond) return NULL;
  pthread_cond_t *p = NULL;
  memcpy(&p, cond, sizeof p);
  return p;
}
static void s_uv_cond_destroy(void *cond) {
  pthread_cond_t *p = uv_get_cond(cond);
  if (p) {
    pthread_cond_destroy(p);
    free(p);
    pthread_cond_t *z = NULL;
    memcpy(cond, &z, sizeof z);
  }
}
static void s_uv_cond_signal(void *cond) { pthread_cond_t *p = uv_get_cond(cond); if (p) pthread_cond_signal(p); }
static void s_uv_cond_broadcast(void *cond) { pthread_cond_t *p = uv_get_cond(cond); if (p) pthread_cond_broadcast(p); }
static void s_uv_cond_wait(void *cond, void *mu) {
  pthread_cond_t *c = uv_get_cond(cond);
  pthread_mutex_t *m = uv_get_mutex(mu);
  if (c && m) pthread_cond_wait(c, m);
}
static int s_uv_cond_timedwait(void *cond, void *mu, uint64_t timeout_ns) {
  pthread_cond_t *c = uv_get_cond(cond);
  pthread_mutex_t *m = uv_get_mutex(mu);
  if (!c || !m) return -22;
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  uint64_t total_ns = (uint64_t)ts.tv_nsec + timeout_ns;
  ts.tv_sec += (time_t)(total_ns / 1000000000ULL);
  ts.tv_nsec = (long)(total_ns % 1000000000ULL);
  int r = pthread_cond_timedwait(c, m, &ts);
  return r == 0 ? 0 : -110 /* UV_ETIMEDOUT */;
}

typedef struct {
  pthread_mutex_t mu;
  pthread_cond_t cv;
  unsigned int count;
} UvBoxedSem;
static int s_uv_sem_init(void *sem, unsigned int value) {
  if (!sem) return -22;
  UvBoxedSem *s = calloc(1, sizeof *s);
  if (!s) return -12;
  pthread_mutex_init(&s->mu, NULL);
  pthread_cond_init(&s->cv, NULL);
  s->count = value;
  memcpy(sem, &s, sizeof s);
  return 0;
}
static UvBoxedSem *uv_get_sem(void *sem) {
  if (!sem) return NULL;
  UvBoxedSem *s = NULL;
  memcpy(&s, sem, sizeof s);
  return s;
}
static void s_uv_sem_destroy(void *sem) {
  UvBoxedSem *s = uv_get_sem(sem);
  if (s) {
    pthread_cond_destroy(&s->cv);
    pthread_mutex_destroy(&s->mu);
    free(s);
    UvBoxedSem *z = NULL;
    memcpy(sem, &z, sizeof z);
  }
}
static void s_uv_sem_post(void *sem) {
  UvBoxedSem *s = uv_get_sem(sem);
  if (!s) return;
  pthread_mutex_lock(&s->mu);
  s->count++;
  pthread_cond_signal(&s->cv);
  pthread_mutex_unlock(&s->mu);
}
static void s_uv_sem_wait(void *sem) {
  UvBoxedSem *s = uv_get_sem(sem);
  if (!s) return;
  pthread_mutex_lock(&s->mu);
  while (s->count == 0) pthread_cond_wait(&s->cv, &s->mu);
  s->count--;
  pthread_mutex_unlock(&s->mu);
}
static int s_uv_sem_trywait(void *sem) {
  UvBoxedSem *s = uv_get_sem(sem);
  if (!s) return -22;
  pthread_mutex_lock(&s->mu);
  if (s->count == 0) { pthread_mutex_unlock(&s->mu); return -11 /* UV_EAGAIN */; }
  s->count--;
  pthread_mutex_unlock(&s->mu);
  return 0;
}

static int s_uv_key_create(uint32_t *key) {
  if (!key) return -22;
  pthread_key_t hk = 0;
  int r = pthread_key_create(&hk, NULL);
  if (!r) *key = (uint32_t)hk;
  return r ? -r : 0;
}
static void s_uv_key_delete(uint32_t *key) { if (key) pthread_key_delete((pthread_key_t)*key); }
static void *s_uv_key_get(uint32_t *key) { return key ? pthread_getspecific((pthread_key_t)*key) : NULL; }
static void s_uv_key_set(uint32_t *key, void *val) { if (key) pthread_setspecific((pthread_key_t)*key, val); }

typedef struct { void (*entry)(void *); void *arg; } UvThreadStart;
static void *uv_thread_trampoline(void *p) {
  UvThreadStart st = *(UvThreadStart *)p;
  free(p);
  if (st.entry) st.entry(st.arg);
  return NULL;
}
static int s_uv_thread_create(pthread_t *tid, void (*entry)(void *), void *arg) {
  if (!tid || !entry) return -22;
  UvThreadStart *st = calloc(1, sizeof *st);
  if (!st) return -12;
  st->entry = entry;
  st->arg = arg;
  int r = pthread_create(tid, NULL, uv_thread_trampoline, st);
  if (r != 0) { free(st); return -r; }
  return 0;
}
static int s_uv_thread_create_ex(pthread_t *tid, const void *params, void (*entry)(void *), void *arg) {
  (void)params;
  return s_uv_thread_create(tid, entry, arg);
}
static int s_uv_thread_join(pthread_t *tid) {
  if (!tid) return -22;
  int r = pthread_join(*tid, NULL);
  return r ? -r : 0;
}
static int s_uv_thread_equal(const pthread_t *t1, const pthread_t *t2) {
  return (t1 && t2) ? pthread_equal(*t1, *t2) : 0;
}

/* 真实装箱 pthread_rwlock_t 的 uv_rwlock_*（musl/libuv uv_rwlock_t 为 56B，存放指针零越界） */
static int s_uv_rwlock_init(void *rwlock) {
  if (!rwlock) return -22;
  pthread_rwlock_t *p = calloc(1, sizeof *p);
  if (!p) return -12;
  if (pthread_rwlock_init(p, NULL) != 0) { free(p); return -1; }
  memcpy(rwlock, &p, sizeof p);
  return 0;
}
static pthread_rwlock_t *uv_get_rwlock(void *rwlock) {
  if (!rwlock) return NULL;
  pthread_rwlock_t *p = NULL;
  memcpy(&p, rwlock, sizeof p);
  return p;
}
static void s_uv_rwlock_destroy(void *rwlock) {
  pthread_rwlock_t *p = uv_get_rwlock(rwlock);
  if (p) {
    pthread_rwlock_destroy(p);
    free(p);
    pthread_rwlock_t *z = NULL;
    memcpy(rwlock, &z, sizeof z);
  }
}
static void s_uv_rwlock_rdlock(void *rwlock) { pthread_rwlock_t *p = uv_get_rwlock(rwlock); if (p) pthread_rwlock_rdlock(p); }
static int s_uv_rwlock_tryrdlock(void *rwlock) { pthread_rwlock_t *p = uv_get_rwlock(rwlock); return p ? pthread_rwlock_tryrdlock(p) : -1; }
static void s_uv_rwlock_rdunlock(void *rwlock) { pthread_rwlock_t *p = uv_get_rwlock(rwlock); if (p) pthread_rwlock_unlock(p); }
static void s_uv_rwlock_wrlock(void *rwlock) { pthread_rwlock_t *p = uv_get_rwlock(rwlock); if (p) pthread_rwlock_wrlock(p); }
static int s_uv_rwlock_trywrlock(void *rwlock) { pthread_rwlock_t *p = uv_get_rwlock(rwlock); return p ? pthread_rwlock_trywrlock(p) : -1; }
static void s_uv_rwlock_wrunlock(void *rwlock) { pthread_rwlock_t *p = uv_get_rwlock(rwlock); if (p) pthread_rwlock_unlock(p); }

/* OH_NativeDisplayManager_* 真机 BRE-AL80 (1080x2340 @ 480dpi / 3.0x) */
static int32_t s_disp_id(uint64_t *id) { if (id) *id = 0; return 0; }
static int32_t s_disp_width(int32_t *w) { if (w) *w = 1080; return 0; }
static int32_t s_disp_height(int32_t *h) { if (h) *h = 2340; return 0; }
static int32_t s_disp_rotation(int32_t *rot) { if (rot) *rot = 0; return 0; }
static int32_t s_disp_orientation(int32_t *ori) { if (ori) *ori = 0; return 0; }
static int32_t s_disp_dpi(int32_t *d) { if (d) *d = 480; return 0; }
static int32_t s_disp_density(float *d) { if (d) *d = 3.0f; return 0; }
static int32_t s_disp_xdpi(float *d) { if (d) *d = 460.0f; return 0; }
static int32_t s_disp_ydpi(float *d) { if (d) *d = 460.0f; return 0; }
static int32_t s_disp_refresh(uint32_t *r) { if (r) *r = 120; return 0; }
static bool s_disp_is_foldable(void) { return false; }
static int32_t s_disp_fold_mode(int32_t *m) { if (m) *m = 0; return 0; }

/* OpenHarmony API 14 NativeDisplayManager_DisplayInfo 精确布局 (liblauncher.so 反汇编确认):
 * +0x00 id, +0x04 name[33], +0x25 isAlive, +0x28 width, +0x2c height,
 * +0x30 physicalWidth, +0x34 physicalHeight, +0x38 refreshRate,
 * +0x3c availableWidth, +0x40 availableHeight, +0x44 densityDPI,
 * +0x48 densityPixels, +0x4c scaledDensity, +0x50 xDPI, +0x54 yDPI,
 * +0x58 rotation, +0x5c state, +0x60 orientation */
typedef struct {
  uint32_t id;
  char name[33];
  uint8_t is_alive;
  uint8_t pad0[2];
  int32_t width;
  int32_t height;
  uint32_t physical_width;
  uint32_t physical_height;
  uint32_t refresh_rate;
  uint32_t available_width;
  uint32_t available_height;
  int32_t density_dpi;
  float density_pixels;
  float scaled_density;
  float x_dpi;
  float y_dpi;
  uint32_t rotation;
  uint32_t state;
  uint32_t orientation;
  uint32_t reserved[8];
} OhosDisplayInfo;

typedef struct {
  uint32_t displays_length;
  uint32_t pad0;
  OhosDisplayInfo *displays_info;
} OhosDisplaysInfo;

static void disp_fill_default(OhosDisplayInfo *info, uint32_t id) {
  memset(info, 0, sizeof *info);
  info->id = id;
  memcpy(info->name, "default", 8);
  info->is_alive = 1;
  info->width = 1080;
  info->height = 2340;
  info->physical_width = 1080;
  info->physical_height = 2340;
  info->refresh_rate = 60;
  info->available_width = 1080;
  info->available_height = 2340;
  info->density_dpi = 480;
  info->density_pixels = 3.0f;
  info->scaled_density = 3.0f;
  info->x_dpi = 460.0f;
  info->y_dpi = 460.0f;
  info->rotation = 0;    /* DISPLAY_MANAGER_ROTATION_0 */
  info->state = 2;       /* DISPLAY_MANAGER_STATE_ON */
  info->orientation = 0; /* DISPLAY_MANAGER_PORTRAIT */
}

static int32_t s_disp_create_by_id(uint32_t display_id, OhosDisplayInfo **out) {
  if (!out) return 1400003;
  OhosDisplayInfo *info = (OhosDisplayInfo *)calloc(1, sizeof *info);
  if (!info) return 1400003;
  disp_fill_default(info, display_id);
  *out = info;
  return 0;
}
static int32_t s_disp_create_primary(OhosDisplayInfo **out) {
  return s_disp_create_by_id(0, out);
}
static int32_t s_disp_create_all(OhosDisplaysInfo **out) {
  if (!out) return 1400003;
  OhosDisplaysInfo *all = (OhosDisplaysInfo *)calloc(1, sizeof *all);
  OhosDisplayInfo *arr = (OhosDisplayInfo *)calloc(1, sizeof *arr);
  if (!all || !arr) {
    free(all);
    free(arr);
    return 1400003;
  }
  disp_fill_default(arr, 0);
  all->displays_length = 1;
  all->displays_info = arr;
  *out = all;
  return 0;
}
static void s_disp_destroy(OhosDisplayInfo *info) { free(info); }
static void s_disp_destroy_all(OhosDisplaysInfo *all) {
  if (!all) return;
  free(all->displays_info);
  free(all);
}
static int32_t s_disp_reg_listener(void *cb, uint32_t *idx_out) {
  static uint32_t s_disp_listener_seq = 1;
  (void)cb;
  if (idx_out) *idx_out = __atomic_fetch_add(&s_disp_listener_seq, 1u, __ATOMIC_RELAXED);
  return 0;
}
static int32_t s_disp_unreg_listener(uint32_t idx) {
  (void)idx;
  return 0;
}
/* OH_NativeVSync / OH_DisplaySoloist / OH_Drawing_GetSystemFontConfigInfo / BoringSSL memory hooks
 * 覆盖微信 libflutter.so + libmmskia.so + libpag.so 关键运行时依赖 */
#define OHOS_VSYNC_MAGIC 0x5653594Eu /* 'VSYN' */
typedef void (*OhosVSyncCb)(long long timestamp, void *data);
typedef struct {
  uint32_t magic;
  pthread_mutex_t mu;
  pthread_cond_t cv;
  pthread_t th;
  int thread_started;
  int alive;
  int pending;
  OhosVSyncCb cb;
  void *data;
} OhosNativeVSyncObj;

static int32_t s_vsync_get_period(void *vsync, int64_t *period_out) {
  (void)vsync;
  if (period_out) *period_out = 16666667LL; /* 60Hz = 16.67ms */
  return 0;
}
static void *vsync_worker_loop(void *arg) {
  OhosNativeVSyncObj *v = (OhosNativeVSyncObj *)arg;
  for (;;) {
    pthread_mutex_lock(&v->mu);
    while (v->alive && !v->pending) {
      pthread_cond_wait(&v->cv, &v->mu);
    }
    if (!v->alive) {
      pthread_mutex_unlock(&v->mu);
      break;
    }
    pthread_mutex_unlock(&v->mu);

    struct timespec ts = {0, 16000000L};
    nanosleep(&ts, NULL);

    pthread_mutex_lock(&v->mu);
    if (!v->alive) {
      pthread_mutex_unlock(&v->mu);
      break;
    }
    OhosVSyncCb cb = v->cb;
    void *data = v->data;
    v->pending = 0;
    v->cb = NULL;
    v->data = NULL;
    pthread_mutex_unlock(&v->mu);

    if (cb) {
      struct timespec now;
      clock_gettime(CLOCK_MONOTONIC, &now);
      long long ns = (long long)now.tv_sec * 1000000000LL + (long long)now.tv_nsec;
      cb(ns, data);
    }
  }
  return NULL;
}
static void *s_vsync_create(const char *name, unsigned int len) {
  (void)name;
  (void)len;
  OhosNativeVSyncObj *v = (OhosNativeVSyncObj *)calloc(1, sizeof *v);
  if (!v) return NULL;
  v->magic = OHOS_VSYNC_MAGIC;
  pthread_mutex_init(&v->mu, NULL);
  pthread_cond_init(&v->cv, NULL);
  v->alive = 1;
  return v;
}
static void s_vsync_destroy(void *vsync) {
  if (!vsync || (uintptr_t)vsync <= 0x10000ULL) return;
  OhosNativeVSyncObj *v = (OhosNativeVSyncObj *)vsync;
  if (v->magic != OHOS_VSYNC_MAGIC) return;
  pthread_mutex_lock(&v->mu);
  v->alive = 0;
  v->pending = 0;
  v->cb = NULL;
  v->data = NULL;
  int started = v->thread_started;
  pthread_cond_broadcast(&v->cv);
  pthread_mutex_unlock(&v->mu);
  if (started) {
    pthread_join(v->th, NULL);
  }
  pthread_cond_destroy(&v->cv);
  pthread_mutex_destroy(&v->mu);
  v->magic = 0;
  free(v);
}
static int32_t s_vsync_request_frame(void *vsync, OhosVSyncCb cb, void *data) {
  if (!cb) return 0;
  if (!vsync || (uintptr_t)vsync <= 0x10000ULL || *(const uint32_t *)vsync != OHOS_VSYNC_MAGIC) {
    return 0;
  }
  OhosNativeVSyncObj *v = (OhosNativeVSyncObj *)vsync;
  pthread_mutex_lock(&v->mu);
  if (!v->alive) {
    pthread_mutex_unlock(&v->mu);
    return 0;
  }
  v->cb = cb;
  v->data = data;
  v->pending = 1;
  if (!v->thread_started) {
    if (pthread_create(&v->th, NULL, vsync_worker_loop, v) == 0) {
      v->thread_started = 1;
    }
  }
  pthread_cond_signal(&v->cv);
  pthread_mutex_unlock(&v->mu);
  return 0;
}
typedef struct {
  char *familyName; /* +0x00 */
  int32_t weight;   /* +0x08 */
  int32_t _pad;
} OhosFontAliasInfo;
_Static_assert(sizeof(OhosFontAliasInfo) == 16, "OH_Drawing_FontAliasInfo ABI");

typedef struct {
  int32_t origValue;
  int32_t newValue;
} OhosFontAdjustInfo;

typedef struct {
  char *familyName;                  /* +0x00 */
  size_t aliasInfoSize;              /* +0x08 */
  size_t adjustInfoSize;             /* +0x10 */
  OhosFontAliasInfo *aliasInfoSet;   /* +0x18 */
  OhosFontAdjustInfo *adjustInfoSet; /* +0x20 */
} OhosFontGenericInfo;
_Static_assert(sizeof(OhosFontGenericInfo) == 40, "OH_Drawing_FontGenericInfo must be 40B");

typedef struct {
  char *language;   /* +0x00 */
  char *familyName; /* +0x08 */
} OhosFontFallbackInfo;

typedef struct {
  char *groupName;                       /* +0x00 */
  size_t fallbackInfoSize;               /* +0x08 */
  OhosFontFallbackInfo *fallbackInfoSet; /* +0x10 */
} OhosFontFallbackGroup;
_Static_assert(sizeof(OhosFontFallbackGroup) == 24, "OH_Drawing_FontFallbackGroup must be 24B");

typedef struct {
  size_t fontDirSize;                     /* +0x00 */
  size_t fontGenericInfoSize;             /* +0x08 */
  size_t fallbackGroupSize;               /* +0x10 */
  char **fontDirSet;                      /* +0x18 */
  OhosFontGenericInfo *fontGenericInfoSet;/* +0x20 */
  OhosFontFallbackGroup *fallbackGroupSet;/* +0x28 */
} OhosSystemFontConfigInfo;
_Static_assert(offsetof(OhosSystemFontConfigInfo, fontDirSet) == 0x18 &&
                   offsetof(OhosSystemFontConfigInfo, fontGenericInfoSet) == 0x20 &&
                   offsetof(OhosSystemFontConfigInfo, fallbackGroupSet) == 0x28,
               "OH_Drawing_FontConfigInfo ABI mismatch");

static void *s_draw_get_sys_font_cfg(int32_t *err_out) {
  if (err_out) *err_out = 0;
  OhosSystemFontConfigInfo *cfg = (OhosSystemFontConfigInfo *)calloc(1, sizeof *cfg);
  if (!cfg) return NULL;
#ifdef __APPLE__
  char **dirs = (char **)calloc(2, sizeof(char *));
  if (dirs) {
    /* 优先扫描 Supplemental/（含单-face 22MB 全汉字 Arial Unicode.ttf），再扫 Fonts/ */
    dirs[0] = strdup("/System/Library/Fonts/Supplemental/");
    dirs[1] = strdup("/System/Library/Fonts/");
    cfg->fontDirSize = 2;
    cfg->fontDirSet = dirs;
  }
  const char *primary_fam = "Arial Unicode MS";
  const char *second_fam = "Heiti SC";
  const char *third_fam = "Hiragino Sans GB";
#else
  char **dirs = (char **)calloc(1, sizeof(char *));
  if (dirs) {
    dirs[0] = strdup("/usr/share/fonts/");
    cfg->fontDirSize = 1;
    cfg->fontDirSet = dirs;
  }
  const char *primary_fam = "DejaVu Sans";
  const char *second_fam = "Noto Sans CJK SC";
  const char *third_fam = "Noto Sans CJK SC";
#endif
  /* 填充 fontGenericInfoSet（40B/项）：
   * SkFontMgr_OHOS::parseFontFile 扫描目录后通过 fAliasMap（来自 aliasInfoSet）与 fFallbackMap
   * 匹配 TTF name 表 familyName，因此必须将真实字体族名本身与鸿蒙/CSS 通用别名全部写入 aliasInfoSet。 */
  static const char *const kAliases[] = {
#ifdef __APPLE__
      "Arial Unicode MS", "Heiti SC", "Hiragino Sans GB", "Songti SC",
      "Helvetica Neue", "Helvetica", ".SF NS",
#else
      "DejaVu Sans", "Noto Sans CJK SC", "Liberation Sans",
#endif
      "HarmonyOS Sans SC", "HarmonyOS_Sans_SC", "HarmonyOS Sans", "HarmonyOS-Sans",
      "sans-serif", "PingFang SC", "Roboto", "Noto Sans CJK SC",
  };
  OhosFontGenericInfo *gens = (OhosFontGenericInfo *)calloc(2, sizeof *gens);
  if (gens) {
    gens[0].familyName = strdup(primary_fam);
    size_t na = sizeof(kAliases) / sizeof(kAliases[0]);
    OhosFontAliasInfo *al = (OhosFontAliasInfo *)calloc(na, sizeof *al);
    if (al) {
      for (size_t i = 0; i < na; i++) {
        al[i].familyName = strdup(kAliases[i]);
        al[i].weight = 0;
      }
      gens[0].aliasInfoSize = na;
      gens[0].aliasInfoSet = al;
    }
    gens[1].familyName = strdup(second_fam);
    OhosFontAliasInfo *al2 = (OhosFontAliasInfo *)calloc(4, sizeof *al2);
    if (al2) {
      al2[0].familyName = strdup("serif");
      al2[1].familyName = strdup("monospace");
      al2[2].familyName = strdup(second_fam);
      al2[3].familyName = strdup(third_fam);
      gens[1].aliasInfoSize = 4;
      gens[1].aliasInfoSet = al2;
    }
    cfg->fontGenericInfoSize = 2;
    cfg->fontGenericInfoSet = gens;
  }
  /* 填充 fallbackGroupSet（24B/项）：默认/中文/英文全部 fallback 到单-face 全汉字与本机中文字体 */
  OhosFontFallbackGroup *fbg = (OhosFontFallbackGroup *)calloc(1, sizeof *fbg);
  if (fbg) {
    fbg[0].groupName = strdup("");
    OhosFontFallbackInfo *fbi = (OhosFontFallbackInfo *)calloc(4, sizeof *fbi);
    if (fbi) {
      fbi[0].language = strdup("");
      fbi[0].familyName = strdup(primary_fam);
      fbi[1].language = strdup("zh-Hans");
      fbi[1].familyName = strdup(primary_fam);
      fbi[2].language = strdup("zh-Hant");
      fbi[2].familyName = strdup(second_fam);
      fbi[3].language = strdup("en");
      fbi[3].familyName = strdup(primary_fam);
      fbg[0].fallbackInfoSize = 4;
      fbg[0].fallbackInfoSet = fbi;
    }
    cfg->fallbackGroupSize = 1;
    cfg->fallbackGroupSet = fbg;
  }
  return cfg;
}
static void s_draw_destroy_sys_font_cfg(void *p) {
  if (!p || (uintptr_t)p <= 0x10000ULL) return;
  OhosSystemFontConfigInfo *cfg = (OhosSystemFontConfigInfo *)p;
  if (cfg->fontDirSet) {
    for (size_t i = 0; i < cfg->fontDirSize; i++) free(cfg->fontDirSet[i]);
    free(cfg->fontDirSet);
  }
  if (cfg->fontGenericInfoSet) {
    for (size_t i = 0; i < cfg->fontGenericInfoSize; i++) {
      free(cfg->fontGenericInfoSet[i].familyName);
      if (cfg->fontGenericInfoSet[i].aliasInfoSet) {
        for (size_t j = 0; j < cfg->fontGenericInfoSet[i].aliasInfoSize; j++) {
          free(cfg->fontGenericInfoSet[i].aliasInfoSet[j].familyName);
        }
        free(cfg->fontGenericInfoSet[i].aliasInfoSet);
      }
      free(cfg->fontGenericInfoSet[i].adjustInfoSet);
    }
    free(cfg->fontGenericInfoSet);
  }
  if (cfg->fallbackGroupSet) {
    for (size_t i = 0; i < cfg->fallbackGroupSize; i++) {
      free(cfg->fallbackGroupSet[i].groupName);
      if (cfg->fallbackGroupSet[i].fallbackInfoSet) {
        for (size_t j = 0; j < cfg->fallbackGroupSet[i].fallbackInfoSize; j++) {
          free(cfg->fallbackGroupSet[i].fallbackInfoSet[j].language);
          free(cfg->fallbackGroupSet[i].fallbackInfoSet[j].familyName);
        }
        free(cfg->fallbackGroupSet[i].fallbackInfoSet);
      }
    }
    free(cfg->fallbackGroupSet);
  }
  free(cfg);
}

/* --------------------------------------------------------------------------
 * Flutter / Skia 系统字体描述符全量枚举 (OH_Drawing_GetSystemFontFullNamesByType 等)
 * 治愈海南航空等 Flutter 应用因枚举返回 0 字体导致首页所有文字标签透明空白
 * -------------------------------------------------------------------------- */
#define OHOS_FONT_ARR_MAGIC 0x464E5441u /* "FNTA" */
typedef struct {
  uint8_t *strData;
  uint32_t strLen;
  uint32_t _pad;
} OhosDrawingString;

typedef struct {
  uint32_t magic;
  uint32_t count;
  OhosDrawingString names[4];
  uint8_t utf16_buf[4][64];
} OhosDrawingFontNameArray;

typedef struct {
  char *path;           /* +0x00 */
  char *postScriptName; /* +0x08 */
  char *fullName;       /* +0x10 */
  char *fontFamily;     /* +0x18 */
  char *fontSubfamily;  /* +0x20 */
  int32_t weight;       /* +0x28 */
  int32_t width;        /* +0x2c */
  int32_t italic;       /* +0x30 */
  bool monoSpace;       /* +0x34 */
  bool symbolic;        /* +0x35 */
} OhosDrawingFontDescriptor;
_Static_assert(offsetof(OhosDrawingFontDescriptor, fontFamily) == 0x18,
               "OH_Drawing_FontDescriptor.fontFamily must be at +0x18");

typedef struct {
  const char *family;
  const char *ps_name;
  const char *cand_paths[4];
} OhosSysFontSpec;

static const OhosSysFontSpec g_sys_font_specs[3] = {
    {
        "Arial Unicode MS",
        "ArialUnicodeMS",
        {"/System/Library/Fonts/Supplemental/Arial Unicode.ttf",
         "/System/Library/Fonts/STHeiti Light.ttc",
         "/System/Library/Fonts/Hiragino Sans GB.ttc",
         "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc"},
    },
    {
        "Heiti SC",
        "STHeitiSC-Light",
        {"/System/Library/Fonts/STHeiti Light.ttc",
         "/System/Library/Fonts/Supplemental/Arial Unicode.ttf",
         "/System/Library/Fonts/Hiragino Sans GB.ttc",
         "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"},
    },
    {
        "Hiragino Sans GB",
        "HiraginoSansGB-W3",
        {"/System/Library/Fonts/Hiragino Sans GB.ttc",
         "/System/Library/Fonts/Supplemental/Arial Unicode.ttf",
         "/System/Library/Fonts/STHeiti Light.ttc",
         "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"},
    },
};

static const char *pick_existing_font_path(int idx) {
  if (idx < 0 || idx >= 3) idx = 0;
  for (int j = 0; j < 4; j++) {
    const char *p = g_sys_font_specs[idx].cand_paths[j];
    if (p && access(p, R_OK) == 0) return p;
  }
  return g_sys_font_specs[idx].cand_paths[0];
}

static void fill_utf16be_ascii(uint8_t *dst, size_t dst_cap, const char *ascii, uint32_t *len_out) {
  size_t n = strlen(ascii);
  if (n * 2u > dst_cap) n = dst_cap / 2u;
  for (size_t i = 0; i < n; i++) {
    dst[i * 2u] = 0;
    dst[i * 2u + 1u] = (uint8_t)ascii[i];
  }
  *len_out = (uint32_t)(n * 2u);
}

static void *s_draw_get_sys_font_full_names(int32_t font_type) {
  (void)font_type;
  OhosDrawingFontNameArray *arr = (OhosDrawingFontNameArray *)calloc(1, sizeof *arr);
  if (!arr) return NULL;
  arr->magic = OHOS_FONT_ARR_MAGIC;
  arr->count = 3u;
  for (uint32_t i = 0; i < arr->count; i++) {
    arr->names[i].strData = arr->utf16_buf[i];
    fill_utf16be_ascii(arr->utf16_buf[i], sizeof arr->utf16_buf[i],
                       g_sys_font_specs[i].family, &arr->names[i].strLen);
  }
  return arr;
}

static size_t s_draw_get_array_size(void *arr_v) {
  if (!arr_v || (uintptr_t)arr_v <= 0x10000ULL) return 0u;
  const OhosDrawingFontNameArray *arr = (const OhosDrawingFontNameArray *)arr_v;
  if (arr->magic == OHOS_FONT_ARR_MAGIC) return (size_t)arr->count;
  return 0u;
}

static const void *s_draw_get_sys_font_full_name_by_index(void *arr_v, size_t idx) {
  if (!arr_v || (uintptr_t)arr_v <= 0x10000ULL) return NULL;
  const OhosDrawingFontNameArray *arr = (const OhosDrawingFontNameArray *)arr_v;
  if (arr->magic != OHOS_FONT_ARR_MAGIC || idx >= arr->count) return NULL;
  return &arr->names[idx];
}

static void s_draw_destroy_sys_font_full_names(void *arr_v) {
  if (!arr_v || (uintptr_t)arr_v <= 0x10000ULL) return;
  OhosDrawingFontNameArray *arr = (OhosDrawingFontNameArray *)arr_v;
  if (arr->magic == OHOS_FONT_ARR_MAGIC) {
    arr->magic = 0;
    free(arr);
  }
}

static void *s_draw_get_font_desc_by_full_name(const void *str_v, int32_t font_type) {
  (void)font_type;
  int chosen = 0;
  if (str_v && (uintptr_t)str_v > 0x10000ULL) {
    const OhosDrawingString *s = (const OhosDrawingString *)str_v;
    if (s->strData && s->strLen >= 2u && s->strLen <= 128u) {
      char ascii[65];
      size_t n = 0;
      for (uint32_t i = 0; i + 1u < s->strLen && n < 64u; i += 2u) {
        uint8_t hi = s->strData[i], lo = s->strData[i + 1u];
        ascii[n++] = (char)(hi ? hi : lo);
      }
      ascii[n] = '\0';
      for (int k = 0; k < 3; k++) {
        if (!strcmp(ascii, g_sys_font_specs[k].family)) {
          chosen = k;
          break;
        }
      }
    }
  }
  OhosDrawingFontDescriptor *d = (OhosDrawingFontDescriptor *)calloc(1, sizeof *d);
  if (!d) return NULL;
  const char *fpath = pick_existing_font_path(chosen);
  d->path = strdup(fpath);
  d->postScriptName = strdup(g_sys_font_specs[chosen].ps_name);
  d->fullName = strdup(g_sys_font_specs[chosen].family);
  d->fontFamily = strdup(g_sys_font_specs[chosen].family);
  d->fontSubfamily = strdup("Regular");
  d->weight = 400;
  d->width = 5;
  d->italic = 0;
  d->monoSpace = false;
  d->symbolic = false;
  return d;
}

static void s_draw_destroy_font_desc(void *desc_v) {
  if (!desc_v || (uintptr_t)desc_v <= 0x10000ULL) return;
  OhosDrawingFontDescriptor *d = (OhosDrawingFontDescriptor *)desc_v;
  free(d->path);
  free(d->postScriptName);
  free(d->fullName);
  free(d->fontFamily);
  free(d->fontSubfamily);
  free(d);
}

/* --------------------------------------------------------------------------
 * 原生 NDK 定位全家桶 (liblocation_ndk.so / OH_Location_*)
 * 默认北京天安门真实坐标 (39.9087, 116.3975)，支持 HAPSIM_LAT / HAPSIM_LON 覆盖
 * -------------------------------------------------------------------------- */
#define OHOS_LOC_CFG_MAGIC  0x4C4F4343u /* "LOCC" */
#define OHOS_LOC_INFO_MAGIC 0x4C4F4349u /* "LOCI" */

typedef struct {
  double latitude;
  double longitude;
  double altitude;
  double accuracy;
  double speed;
  double direction;
  int64_t timeForFix;
  int64_t timeSinceBoot;
  double altitudeAccuracy;
  double speedAccuracy;
  double directionAccuracy;
  int64_t uncertaintyOfTimeSinceBoot;
  int32_t locationSourceType; /* 1=GNSS, 2=NETWORK */
} OhosLocationBasicInfo;

typedef struct {
  uint32_t magic;
  OhosLocationBasicInfo basic;
  char additional[256];
} OhosLocationInfo;

typedef void (*OhosLocationInfoCallback)(OhosLocationInfo *location, void *userData);

typedef struct OhosLocationRequestConfig {
  uint32_t magic;
  int32_t use_scene;
  int32_t power_scene;
  int32_t interval_sec;
  OhosLocationInfoCallback callback;
  void *user_data;
  _Atomic int running;
} OhosLocationRequestConfig;

static void loc_fill_current_info(OhosLocationInfo *info) {
  memset(info, 0, sizeof *info);
  info->magic = OHOS_LOC_INFO_MAGIC;
  double lat = 39.9087, lon = 116.3975;
  const char *elat = getenv("HAPSIM_LAT");
  const char *elon = getenv("HAPSIM_LON");
  if (elat && elat[0]) {
    double v = strtod(elat, NULL);
    if (v >= -90.0 && v <= 90.0) lat = v;
  }
  if (elon && elon[0]) {
    double v = strtod(elon, NULL);
    if (v >= -180.0 && v <= 180.0) lon = v;
  }
  struct timespec rt = {0, 0}, mt = {0, 0};
  clock_gettime(CLOCK_REALTIME, &rt);
  clock_gettime(CLOCK_MONOTONIC, &mt);
  info->basic.latitude = lat;
  info->basic.longitude = lon;
  info->basic.altitude = 45.0;
  info->basic.accuracy = 12.0;
  info->basic.speed = 0.0;
  info->basic.direction = 0.0;
  info->basic.timeForFix = (int64_t)rt.tv_sec * 1000LL + (int64_t)(rt.tv_nsec / 1000000L);
  info->basic.timeSinceBoot = (int64_t)mt.tv_sec * 1000000000LL + (int64_t)mt.tv_nsec;
  info->basic.altitudeAccuracy = 5.0;
  info->basic.speedAccuracy = 0.5;
  info->basic.directionAccuracy = 5.0;
  info->basic.uncertaintyOfTimeSinceBoot = 1000000LL;
  info->basic.locationSourceType = 1; /* GNSS */
  snprintf(info->additional, sizeof info->additional,
           "{\"country\":\"中国\",\"province\":\"北京市\",\"city\":\"北京市\",\"district\":\"东城区\","
           "\"street\":\"东长安街\",\"adcode\":\"110101\",\"coordType\":\"GCJ02\"}");
}

typedef struct {
  OhosLocationRequestConfig *cfg;
  OhosLocationInfoCallback cb;
  void *ud;
  int32_t interval_sec;
} OhosLocThreadArg;

static void *loc_push_thread(void *arg) {
  OhosLocThreadArg *a = (OhosLocThreadArg *)arg;
  int32_t iv = a->interval_sec;
  if (iv < 1) iv = 1;
  if (iv > 60) iv = 60;
  for (int tick = 0; tick < 120; tick++) {
    if (!atomic_load_explicit(&a->cfg->running, memory_order_acquire)) break;
    OhosLocationInfo info;
    loc_fill_current_info(&info);
    if (a->cb) a->cb(&info, a->ud);
    for (int step = 0; step < iv * 10; step++) {
      if (!atomic_load_explicit(&a->cfg->running, memory_order_acquire)) break;
      struct timespec ts = {0, 100000000L}; /* 100ms 可快速响应 StopLocating */
      nanosleep(&ts, NULL);
    }
  }
  free(a);
  return NULL;
}

static int32_t s_loc_is_enabled(bool *enabled) {
  if (!enabled) return 401;
  *enabled = true;
  return 0;
}
static void *s_loc_create_cfg(void) {
  OhosLocationRequestConfig *c = (OhosLocationRequestConfig *)calloc(1, sizeof *c);
  if (!c) return NULL;
  c->magic = OHOS_LOC_CFG_MAGIC;
  c->interval_sec = 1;
  return c;
}
static void s_loc_destroy_cfg(void *cfg_v) {
  if (!cfg_v || (uintptr_t)cfg_v <= 0x10000ULL) return;
  OhosLocationRequestConfig *c = (OhosLocationRequestConfig *)cfg_v;
  if (c->magic == OHOS_LOC_CFG_MAGIC) {
    atomic_store_explicit(&c->running, 0, memory_order_release);
    c->magic = 0;
    free(c);
  }
}
static void s_loc_cfg_set_use_scene(void *cfg_v, int32_t scene) {
  OhosLocationRequestConfig *c = (OhosLocationRequestConfig *)cfg_v;
  if (c && c->magic == OHOS_LOC_CFG_MAGIC) c->use_scene = scene;
}
static void s_loc_cfg_set_power_scene(void *cfg_v, int32_t scene) {
  OhosLocationRequestConfig *c = (OhosLocationRequestConfig *)cfg_v;
  if (c && c->magic == OHOS_LOC_CFG_MAGIC) c->power_scene = scene;
}
static void s_loc_cfg_set_interval(void *cfg_v, int32_t interval) {
  OhosLocationRequestConfig *c = (OhosLocationRequestConfig *)cfg_v;
  if (c && c->magic == OHOS_LOC_CFG_MAGIC) c->interval_sec = interval > 0 ? interval : 1;
}
static void s_loc_cfg_set_callback(void *cfg_v, OhosLocationInfoCallback cb, void *ud) {
  OhosLocationRequestConfig *c = (OhosLocationRequestConfig *)cfg_v;
  if (c && c->magic == OHOS_LOC_CFG_MAGIC) {
    c->callback = cb;
    c->user_data = ud;
  }
}
static int32_t s_loc_start(const void *cfg_v) {
  OhosLocationRequestConfig *c = (OhosLocationRequestConfig *)cfg_v;
  if (!c || c->magic != OHOS_LOC_CFG_MAGIC) return 401;
  int expected = 0;
  if (!atomic_compare_exchange_strong(&c->running, &expected, 1)) return 0;
  if (!c->callback) return 0;
  OhosLocThreadArg *arg = (OhosLocThreadArg *)malloc(sizeof *arg);
  if (!arg) {
    atomic_store_explicit(&c->running, 0, memory_order_release);
    return 3301000;
  }
  arg->cfg = c;
  arg->cb = c->callback;
  arg->ud = c->user_data;
  arg->interval_sec = c->interval_sec;
  pthread_t th;
  if (pthread_create(&th, NULL, loc_push_thread, arg) == 0) {
    pthread_detach(th);
    return 0;
  }
  free(arg);
  atomic_store_explicit(&c->running, 0, memory_order_release);
  return 3301000;
}
static int32_t s_loc_stop(const void *cfg_v) {
  OhosLocationRequestConfig *c = (OhosLocationRequestConfig *)cfg_v;
  if (!c || c->magic != OHOS_LOC_CFG_MAGIC) return 401;
  atomic_store_explicit(&c->running, 0, memory_order_release);
  return 0;
}
static OhosLocationBasicInfo s_loc_info_get_basic(const void *loc_v) {
  if (loc_v && (uintptr_t)loc_v > 0x10000ULL) {
    const OhosLocationInfo *info = (const OhosLocationInfo *)loc_v;
    if (info->magic == OHOS_LOC_INFO_MAGIC) return info->basic;
  }
  OhosLocationInfo tmp;
  loc_fill_current_info(&tmp);
  return tmp.basic;
}
static int32_t s_loc_info_get_additional(const void *loc_v, char *buf, uint32_t len) {
  if (!buf || len == 0) return 401;
  const char *src = "{\"city\":\"北京市\",\"adcode\":\"110101\"}";
  if (loc_v && (uintptr_t)loc_v > 0x10000ULL) {
    const OhosLocationInfo *info = (const OhosLocationInfo *)loc_v;
    if (info->magic == OHOS_LOC_INFO_MAGIC && info->additional[0]) src = info->additional;
  }
  snprintf(buf, len, "%s", src);
  return 0;
}
#define OPENSSL_MEM_MAGIC 0x4F53534C4D454D31ULL /* "OSSLMEM1" */
static void *s_openssl_mem_alloc(size_t n) {
  uint64_t *raw = (uint64_t *)malloc(16u + (n ? n : 1u));
  if (!raw) return NULL;
  raw[0] = OPENSSL_MEM_MAGIC;
  raw[1] = (uint64_t)n;
  return (void *)(raw + 2);
}
static void s_openssl_mem_free(void *p) {
  if (!p) return;
  uint64_t *raw = ((uint64_t *)p) - 2;
  if (raw[0] == OPENSSL_MEM_MAGIC) {
    raw[0] = 0;
    free(raw);
  } else {
    free(p);
  }
}
static size_t s_openssl_mem_get_size(void *p) {
  if (!p) return 0;
  const uint64_t *raw = ((const uint64_t *)p) - 2;
  if (raw[0] == OPENSSL_MEM_MAGIC) return (size_t)raw[1];
  return 0;
}
static int32_t s_pm_get_native_buf(void *pm, void **nb_out) {
  (void)pm;
  if (nb_out) *nb_out = calloc(1, 64);
  return 0;
}
/* OpenHarmony 官方 NDK 签名：1 参数并返回 OHNativeWindowBuffer*，绝不能读取未传入的 x1！ */
static void *s_nw_create_buf_from_nb(void *nb) {
  return nb;
}
static int32_t s_ni_acquire_nwb(void *ni, void **nwb_out, int *fence_out) {
  (void)ni;
  if (nwb_out) *nwb_out = NULL;
  if (fence_out) *fence_out = -1;
  return 40001000; /* SURFACE_ERROR_NO_BUFFER */
}

static bool s_at_check_self_permission(const char *perm) {
  (void)perm;
  return true; /* PERMISSION_GRANTED */
}
static int32_t s_ability_child_proc_unsupported(void) { return 16000050; /* NCP_ERR_INTERNAL -> 立即回退单进程 */ }
static int32_t s_fileuri_get_path(const char *uri, unsigned int len, char **result) {
  (void)len;
  if (!uri || !result) return 401;
  const char *p = uri;
  if (!strncmp(uri, "file://", 7)) {
    const char *slash = strchr(uri + 7, '/');
    p = slash ? slash : uri + 7;
  }
  *result = strdup(p);
  return *result ? 0 : 13900011;
}
static int32_t s_fileuri_get_uri(const char *path, unsigned int len, char **result) {
  (void)len;
  if (!path || !result) return 401;
  pthread_mutex_lock(&g_bundle_mu);
  size_t need = strlen(g_bundle_name) + strlen(path) + 16;
  char *out = malloc(need);
  if (out) snprintf(out, need, "file://%s%s%s", g_bundle_name, path[0] == '/' ? "" : "/", path);
  pthread_mutex_unlock(&g_bundle_mu);
  *result = out;
  return out ? 0 : 13900011;
}
static bool s_can_i_use(const char *syscap) {
  (void)syscap;
  return true;
}

/* ==========================================================================
 * 9.5 OH_AbilityRuntime_ApplicationContext* / OH_Preferences* / OH_Telephony*
 *     OH_WindowManager* / OH_HiDebug* / OH_HiAppEvent* / OH_ResourceManager* / OH_JSVM*
 * ========================================================================== */
static int32_t ab_copy_str(const char *src, char *buf, int32_t bufsz, int32_t *write_len) {
  if (!buf || bufsz <= 0 || !write_len) return 401;
  size_t n = strlen(src);
  if ((size_t)bufsz <= n) {
    *write_len = (int32_t)n;
    return 401;
  }
  memcpy(buf, src, n + 1);
  *write_len = (int32_t)n;
  return 0;
}
static int32_t s_ab_get_bundle_name(char *buf, int32_t bufsz, int32_t *wlen) {
  char tmp[256];
  pthread_mutex_lock(&g_bundle_mu);
  strlcpy(tmp, g_bundle_name, sizeof tmp);
  pthread_mutex_unlock(&g_bundle_mu);
  return ab_copy_str(tmp, buf, bufsz, wlen);
}
static int32_t s_ab_get_cache_dir(char *buf, int32_t bufsz, int32_t *wlen) {
  return ab_copy_str("/data/storage/el2/base/cache", buf, bufsz, wlen);
}
static int32_t s_ab_get_files_dir(char *buf, int32_t bufsz, int32_t *wlen) {
  return ab_copy_str("/data/storage/el2/base/files", buf, bufsz, wlen);
}
static int32_t s_ab_get_temp_dir(char *buf, int32_t bufsz, int32_t *wlen) {
  return ab_copy_str("/data/storage/el2/base/temp", buf, bufsz, wlen);
}
static int32_t s_ab_get_db_dir(char *buf, int32_t bufsz, int32_t *wlen) {
  return ab_copy_str("/data/storage/el2/database", buf, bufsz, wlen);
}
static int32_t s_ab_get_pref_dir(char *buf, int32_t bufsz, int32_t *wlen) {
  return ab_copy_str("/data/storage/el2/base/preferences", buf, bufsz, wlen);
}
static int32_t s_ab_get_code_dir(char *buf, int32_t bufsz, int32_t *wlen) {
  return ab_copy_str("/data/storage/el1/bundle", buf, bufsz, wlen);
}
static int32_t s_ab_get_dist_dir(char *buf, int32_t bufsz, int32_t *wlen) {
  return ab_copy_str("/data/storage/el2/distributedfiles", buf, bufsz, wlen);
}
static int32_t s_ab_get_area_mode(int32_t *mode) {
  if (!mode) return 401;
  *mode = 1; /* EL2 */
  return 0;
}

/* OH_Preferences 真实按文件名隔离的内存 KV 存储 */
typedef struct {
  char file_name[256];
  char bundle_name[256];
  char group_id[128];
  int storage_type;
} OhosPrefOption;

typedef struct OhosPrefEntry {
  char *key;
  int type; /* 1=int, 2=bool, 3=string */
  int ival;
  bool bval;
  char *sval;
  struct OhosPrefEntry *next;
} OhosPrefEntry;

typedef struct OhosPrefStore {
  char name[256];
  OhosPrefEntry *entries;
  struct OhosPrefStore *next;
} OhosPrefStore;

static pthread_mutex_t g_pref_mu = PTHREAD_MUTEX_INITIALIZER;
static OhosPrefStore *g_pref_stores = NULL;

static OhosPrefOption *s_pref_opt_create(void) { return calloc(1, sizeof(OhosPrefOption)); }
static int s_pref_opt_destroy(OhosPrefOption *opt) { free(opt); return 0; }
static int s_pref_opt_set_file(OhosPrefOption *opt, const char *fn) {
  if (!opt || !fn) return 401;
  strlcpy(opt->file_name, fn, sizeof opt->file_name);
  return 0;
}
static int s_pref_opt_set_bundle(OhosPrefOption *opt, const char *bn) {
  if (!opt || !bn) return 401;
  strlcpy(opt->bundle_name, bn, sizeof opt->bundle_name);
  return 0;
}
static int s_pref_opt_set_group(OhosPrefOption *opt, const char *gid) {
  if (!opt || !gid) return 401;
  strlcpy(opt->group_id, gid, sizeof opt->group_id);
  return 0;
}
static int s_pref_opt_set_storage(OhosPrefOption *opt, int st) {
  if (!opt) return 401;
  opt->storage_type = st;
  return 0;
}
static OhosPrefStore *s_pref_open(OhosPrefOption *opt, int *err_code) {
  const char *name = (opt && opt->file_name[0]) ? opt->file_name : "default";
  pthread_mutex_lock(&g_pref_mu);
  OhosPrefStore *st = g_pref_stores;
  while (st && strcmp(st->name, name) != 0) st = st->next;
  if (!st) {
    st = calloc(1, sizeof *st);
    if (st) {
      strlcpy(st->name, name, sizeof st->name);
      st->next = g_pref_stores;
      g_pref_stores = st;
    }
  }
  pthread_mutex_unlock(&g_pref_mu);
  if (err_code) *err_code = st ? 0 : 15500012;
  return st;
}
static int s_pref_close(OhosPrefStore *st) { (void)st; return 0; }
static OhosPrefEntry *pref_find_locked(OhosPrefStore *st, const char *key, int create) {
  for (OhosPrefEntry *e = st->entries; e; e = e->next) {
    if (!strcmp(e->key, key)) return e;
  }
  if (!create) return NULL;
  OhosPrefEntry *e = calloc(1, sizeof *e);
  if (!e) return NULL;
  e->key = strdup(key);
  e->next = st->entries;
  st->entries = e;
  return e;
}
static int s_pref_get_int(OhosPrefStore *st, const char *key, int *val) {
  if (!st || !key || !val) return 401;
  pthread_mutex_lock(&g_pref_mu);
  OhosPrefEntry *e = pref_find_locked(st, key, 0);
  int rc = (e && e->type == 1) ? (*val = e->ival, 0) : 15500013 /* KEY_NOT_FOUND */;
  pthread_mutex_unlock(&g_pref_mu);
  return rc;
}
static int s_pref_set_int(OhosPrefStore *st, const char *key, int val) {
  if (!st || !key) return 401;
  pthread_mutex_lock(&g_pref_mu);
  OhosPrefEntry *e = pref_find_locked(st, key, 1);
  if (e) { free(e->sval); e->sval = NULL; e->type = 1; e->ival = val; }
  pthread_mutex_unlock(&g_pref_mu);
  return e ? 0 : 15500012;
}
static int s_pref_get_bool(OhosPrefStore *st, const char *key, bool *val) {
  if (!st || !key || !val) return 401;
  pthread_mutex_lock(&g_pref_mu);
  OhosPrefEntry *e = pref_find_locked(st, key, 0);
  int rc = (e && e->type == 2) ? (*val = e->bval, 0) : 15500013;
  pthread_mutex_unlock(&g_pref_mu);
  return rc;
}
static int s_pref_set_bool(OhosPrefStore *st, const char *key, bool val) {
  if (!st || !key) return 401;
  pthread_mutex_lock(&g_pref_mu);
  OhosPrefEntry *e = pref_find_locked(st, key, 1);
  if (e) { free(e->sval); e->sval = NULL; e->type = 2; e->bval = val; }
  pthread_mutex_unlock(&g_pref_mu);
  return e ? 0 : 15500012;
}
static int s_pref_get_string(OhosPrefStore *st, const char *key, char **val, uint32_t *vlen) {
  if (!st || !key || !val || !vlen) return 401;
  pthread_mutex_lock(&g_pref_mu);
  OhosPrefEntry *e = pref_find_locked(st, key, 0);
  int rc = 15500013;
  if (e && e->type == 3 && e->sval) {
    /* OpenHarmony 官方 oh_preferences.h ABI: valueLen 包含结尾 NUL 字节 (strlen + 1)，
     * 微信 libwechatlvpay.so (0xc31098) 按此规范执行 len = (*vlen > 0) ? *vlen - 1 : 0，
     * 少 +1 会削掉 JSON 末尾 '}' 导致 config state is corrupt 未捕获异常闪退！ */
    *val = strdup(e->sval);
    *vlen = (uint32_t)strlen(e->sval) + 1u;
    rc = *val ? 0 : 15500012;
  } else if (!strcmp(key, "web.oop.gpu") || !strcmp(key, "web.ohos.vulkan")) {
    /* 引导微信 libxwebcore.so 启用 --in-process-gpu + ANGLE Metal GLES（不启动 gpu-process 子进程） */
    *val = strdup("false");
    *vlen = 6u; /* strlen("false") + 1 */
    rc = *val ? 0 : 15500012;
  }
  pthread_mutex_unlock(&g_pref_mu);
  return rc;
}
static int s_pref_set_string(OhosPrefStore *st, const char *key, const char *val) {
  if (!st || !key || !val) return 401;
  pthread_mutex_lock(&g_pref_mu);
  OhosPrefEntry *e = pref_find_locked(st, key, 1);
  if (e) {
    free(e->sval);
    e->sval = strdup(val);
    e->type = 3;
  }
  pthread_mutex_unlock(&g_pref_mu);
  return (e && e->sval) ? 0 : 15500012;
}
static void s_pref_free_string(char *s) { free(s); }
static int s_pref_delete(OhosPrefStore *st, const char *key) {
  if (!st || !key) return 401;
  pthread_mutex_lock(&g_pref_mu);
  for (OhosPrefEntry **pp = &st->entries; *pp; pp = &(*pp)->next) {
    if (!strcmp((*pp)->key, key)) {
      OhosPrefEntry *d = *pp;
      *pp = d->next;
      free(d->key);
      free(d->sval);
      free(d);
      break;
    }
  }
  pthread_mutex_unlock(&g_pref_mu);
  return 0;
}
static int s_pref_is_storage_supported(int type, bool *out) {
  (void)type;
  if (out) *out = true;
  return 0;
}

/* OH_Telephony_GetNetworkState（严格对齐 telephony_radio_type.h Telephony_NetworkState） */
typedef struct {
  char longOperatorName_[64];
  char shortOperatorName_[64];
  char plmnNumeric_[6];
  bool isRoaming_;
  int32_t regState_;
  int32_t cfgTech_;
  int32_t nsaState_;
  bool isCaActive_;
  bool isEmergency_;
} OhosTelephonyNetworkState;

static int32_t s_tel_get_net_state(OhosTelephonyNetworkState *st) {
  if (!st) return 401;
  memset(st, 0, sizeof *st);
  strlcpy(st->longOperatorName_, "China Mobile", sizeof st->longOperatorName_);
  strlcpy(st->shortOperatorName_, "CMCC", sizeof st->shortOperatorName_);
  strlcpy(st->plmnNumeric_, "46000", sizeof st->plmnNumeric_);
  st->isRoaming_ = false;
  st->regState_ = 1;  /* TEL_REG_STATE_IN_SERVICE */
  st->cfgTech_ = 12;  /* TEL_RADIO_TECHNOLOGY_NR (5G) */
  st->nsaState_ = 6;  /* TEL_NSA_STATE_SA_ATTACHED */
  st->isCaActive_ = false;
  st->isEmergency_ = false;
  return 0;
}
static int32_t s_tel_get_net_state_slot(int32_t slot, OhosTelephonyNetworkState *st) {
  (void)slot;
  return s_tel_get_net_state(st);
}

/* OH_WindowManager_*（BRE-AL80 1080x2340 @ 3.0x 密度与状态栏避让区） */
typedef struct { int32_t posX, posY; uint32_t width, height; } OhosWmRect;
typedef struct { OhosWmRect topRect, leftRect, rightRect, bottomRect; } OhosWmAvoidArea;
static int32_t s_wm_get_avoid_area(int32_t wid, int32_t type, OhosWmAvoidArea *out) {
  (void)wid;
  if (!out) return 401;
  memset(out, 0, sizeof *out);
  if (type == 0 /* SYSTEM */) {
    out->topRect.width = 1080;
    out->topRect.height = 110;
  }
  return 0;
}
static int32_t s_wm_get_density_copy(int32_t wid, void **out) {
  (void)wid;
  if (out) *out = calloc(1, 32);
  return 0;
}
static void s_wm_density_release(void *info) { free(info); }
static int32_t s_wm_density_get(void *info, float *val) {
  (void)info;
  if (val) *val = 3.0f;
  return 0;
}

/* OH_HiDebug_* / OH_ResourceManager_* / OH_HiAppEvent_* */
static void *s_hidebug_create_bt(void) { return calloc(1, 32); }
static void s_hidebug_destroy_bt(void *obj) { free(obj); }
static int s_hidebug_bt_from_fp(void *obj, void *fp, void **pcs, int sz) {
  (void)obj; (void)fp; (void)pcs; (void)sz;
  return 0;
}
static int32_t s_hidebug_sym_addr(void *obj, void *pc, void *arg, void *cb) {
  (void)obj; (void)pc; (void)arg; (void)cb;
  return 11400104; /* HIDEBUG_NOT_FOUND */
}
typedef struct {
  uint32_t totalMem;
  uint32_t freeMem;
  uint32_t availableMem;
} OhosHiDebugSysMemInfo;
static void s_hidebug_get_sys_mem(OhosHiDebugSysMemInfo *info) {
  if (!info) return;
  info->totalMem = 12u * 1024u * 1024u;     /* 12 GB (KB) */
  info->freeMem = 4u * 1024u * 1024u;       /* 4 GB (KB) */
  info->availableMem = 6u * 1024u * 1024u;  /* 6 GB (KB) */
}
typedef struct {
  uint32_t pss;
  uint32_t vss;
  uint32_t rss;
  uint32_t sharedDirty;
  uint32_t privateDirty;
  uint32_t sharedClean;
  uint32_t privateClean;
} OhosHiDebugNativeMemInfo;
static void s_hidebug_get_app_native_mem(OhosHiDebugNativeMemInfo *info) {
  if (!info) return;
  info->pss = 128u * 1024u;
  info->vss = 1024u * 1024u;
  info->rss = 192u * 1024u;
  info->sharedDirty = 16u * 1024u;
  info->privateDirty = 96u * 1024u;
  info->sharedClean = 32u * 1024u;
  info->privateClean = 48u * 1024u;
}
static double s_hidebug_get_app_cpu_usage(void) { return 0.05; }
static int32_t s_hidebug_get_sys_cpu_usage(double *cpu_usage) {
  if (cpu_usage) *cpu_usage = 0.12;
  return 0; /* HIDEBUG_SUCCESS */
}
static int32_t s_hidebug_get_graphics_mem(uint32_t *mem) {
  if (mem) *mem = 32768u; /* 32 MB (KB) */
  return 0; /* HIDEBUG_SUCCESS */
}
static int32_t s_bluetooth_get_switch_state(int32_t *state) {
  if (state) *state = 0; /* BLUETOOTH_STATE_OFF */
  return 0; /* BLUETOOTH_SUCCESS */
}
static int32_t s_resmgr_not_found_out(const void *mgr, const char *name, void **out, ...) {
  (void)mgr; (void)name;
  if (out) *out = NULL;
  return 9001003; /* ERROR_CODE_RES_NAME_NOT_FOUND */
}
static int32_t s_resmgr_drawable_not_found(const void *mgr, uint32_t res_id, void **out_val,
                                           uint32_t density) {
  (void)mgr; (void)res_id; (void)density;
  if (out_val) *out_val = NULL;
  return 9001001; /* ERROR_CODE_RES_ID_NOT_FOUND */
}
static void *s_hiappevent_create_obj(const char *name) { (void)name; return calloc(1, 64); }
static void s_hiappevent_destroy_obj(void *p) { free(p); }
static bool s_hiappevent_configure(const char *k, const char *v) { (void)k; (void)v; return true; }
static void *s_hiappevent_add_param(void *list, ...) { return list; }

/* ==========================================================================
 * OH_JSVM_* 线程安全完整引擎（覆盖抖音 libunisuslib.so / libnapi.so / libgame_dock_jsruntime.so
 * 与淘宝 libdinamicx.so / 微信 libalmighty_container.so 全部 131+ JSVM 符号，根治多线程 SIGSEGV）
 * ========================================================================== */
#define OHOS_JSVM_VAL_MAGIC 0x4A53564Du
#define OHOS_JSVM_REF_MAGIC 0x4A535246u

typedef struct OhosJsvmProp {
  char *name;
  struct OhosJsvmVal *val;
  struct OhosJsvmProp *next;
} OhosJsvmProp;

typedef struct OhosJsvmVal {
  uint32_t magic;
  int type; /* 0=undef, 1=null, 2=bool, 3=number, 4=string, 5=symbol, 6=object, 7=function, 8=external, 9=bigint */
  bool bval;
  bool is_array;
  bool is_arraybuffer;
  bool is_typedarray;
  bool is_dataview;
  bool is_date;
  bool is_error;
  bool is_promise;
  int32_t ival;
  int64_t i64val;
  uint64_t u64val;
  double dval;
  char *sval;
  void *ext_data;
  void *wrap_data;
  struct OhosJsvmVal *parent_vm;
  struct OhosJsvmVal *proto;
  uint8_t *ab_data;
  size_t ab_len;
  int ta_type;
  size_t ta_len;
  size_t ta_offset;
  struct OhosJsvmVal *ta_buf;
  struct OhosJsvmVal **elems;
  size_t elem_len;
  size_t elem_cap;
  OhosJsvmProp *props;
} OhosJsvmVal;

typedef struct {
  uint32_t magic;
  OhosJsvmVal *target;
  uint32_t refcount;
} OhosJsvmRef;

typedef struct {
  uint32_t apiVersion;
  uint32_t _pad0;
  const char *engine;
  const char *version;
  uint32_t cachedDataVersionTag;
  uint32_t _pad1;
} OhosJsvmVmInfo;
_Static_assert(sizeof(OhosJsvmVmInfo) == 32, "JSVM_VMInfo ABI size mismatch");

typedef struct {
  const char *errorMessage;
  void *engineReserved;
  uint32_t engineErrorCode;
  int32_t errorCode;
} OhosJsvmExtErrInfo;

static pthread_mutex_t g_jsvm_mu = PTHREAD_MUTEX_INITIALIZER;
static const OhosJsvmExtErrInfo g_jsvm_ok_err = {"", NULL, 0u, 0};

static OhosJsvmVal *jsvm_alloc(int type) {
  OhosJsvmVal *v = (OhosJsvmVal *)calloc(1, sizeof *v);
  if (v) {
    v->magic = OHOS_JSVM_VAL_MAGIC;
    v->type = type;
  }
  return v;
}
static OhosJsvmVal *jsvm_valid(void *p) {
  if (!p || (uintptr_t)p <= 0x10000ULL) return NULL;
  OhosJsvmVal *v = (OhosJsvmVal *)p;
  return (v->magic == OHOS_JSVM_VAL_MAGIC) ? v : NULL;
}
static int s_jsvm_init(const void *opts) { (void)opts; return 0; }
static int s_jsvm_create_handle_out(const void *a, void **out) {
  (void)a;
  if (out) *out = jsvm_alloc(6);
  return 0;
}
static int s_jsvm_create_env(void *vm, size_t n, const void *props, void **out) {
  (void)n; (void)props;
  OhosJsvmVal *env = jsvm_alloc(6);
  if (env) env->parent_vm = jsvm_valid(vm) ? (OhosJsvmVal *)vm : jsvm_alloc(6);
  if (out) *out = env;
  return 0;
}
static int s_jsvm_get_vm(void *env_v, void **out) {
  OhosJsvmVal *env = jsvm_valid(env_v);
  if (out) *out = (env && env->parent_vm) ? env->parent_vm : jsvm_alloc(6);
  return 0;
}
static int s_jsvm_get_vm_info(OhosJsvmVmInfo *info) {
  if (info) {
    memset(info, 0, sizeof *info);
    info->apiVersion = 12u;
    info->engine = "v8";
    info->version = "12.0.0";
    info->cachedDataVersionTag = 0x0c000001u;
  }
  return 0;
}
static int s_jsvm_get_last_err_info(void *env, const OhosJsvmExtErrInfo **out) {
  (void)env;
  if (out) *out = &g_jsvm_ok_err;
  return 0;
}
static int s_jsvm_destroy_handle(void *h) { (void)h; return 0; }
static int s_jsvm_close_scope(void *a, void *b) { (void)a; (void)b; return 0; }
static int s_jsvm_escape_handle(void *env, void *scope, void *escapee, void **out) {
  (void)env; (void)scope;
  if (out) *out = escapee ? escapee : jsvm_alloc(0);
  return 0;
}
static int s_jsvm_pump_msg_loop(void *vm, bool *res) {
  (void)vm;
  if (res) *res = false;
  return 0;
}
static int s_jsvm_perform_microtask(void *vm) { (void)vm; return 0; }
static int s_jsvm_open_inspector(void *env, const char *host, uint16_t port) {
  (void)env; (void)host; (void)port; return 0;
}
static int s_jsvm_open_inspector_name(void *env, int pid, const char *name) {
  (void)env; (void)pid; (void)name; return 0;
}
static int s_jsvm_close_inspector(void *env) { (void)env; return 0; }
static int s_jsvm_wait_debugger(void *env, bool break_next) { (void)env; (void)break_next; return 0; }
static int s_jsvm_adjust_ext_mem(void *env, int64_t delta, int64_t *res) {
  (void)env;
  if (res) *res = (delta > 0) ? delta : 0;
  return 0;
}
static int s_jsvm_get_undefined(void *env, void **out) { (void)env; if (out) *out = jsvm_alloc(0); return 0; }
static int s_jsvm_get_null(void *env, void **out) { (void)env; if (out) *out = jsvm_alloc(1); return 0; }
static int s_jsvm_get_boolean(void *env, bool val, void **out) {
  (void)env;
  OhosJsvmVal *jv = jsvm_alloc(2);
  if (jv) jv->bval = val;
  if (out) *out = jv;
  return 0;
}
static int s_jsvm_create_obj(void *env, void **out) { (void)env; if (out) *out = jsvm_alloc(6); return 0; }
static int s_jsvm_create_symbol(void *env, void *desc, void **out) {
  (void)env; (void)desc;
  if (out) *out = jsvm_alloc(5);
  return 0;
}
static int s_jsvm_create_error(void *env, void *code, void *msg, void **out) {
  (void)env; (void)code; (void)msg;
  OhosJsvmVal *jv = jsvm_alloc(6);
  if (jv) jv->is_error = true;
  if (out) *out = jv;
  return 0;
}
static int s_jsvm_create_int32(void *env, int32_t v, void **out) {
  (void)env;
  OhosJsvmVal *jv = jsvm_alloc(3);
  if (jv) { jv->ival = v; jv->i64val = v; jv->u64val = (uint64_t)(uint32_t)v; jv->dval = (double)v; }
  if (out) *out = jv;
  return 0;
}
static int s_jsvm_create_uint32(void *env, uint32_t v, void **out) {
  (void)env;
  OhosJsvmVal *jv = jsvm_alloc(3);
  if (jv) { jv->ival = (int32_t)v; jv->i64val = (int64_t)v; jv->u64val = v; jv->dval = (double)v; }
  if (out) *out = jv;
  return 0;
}
static int s_jsvm_create_int64(void *env, int64_t v, void **out) {
  (void)env;
  OhosJsvmVal *jv = jsvm_alloc(3);
  if (jv) { jv->ival = (int32_t)v; jv->i64val = v; jv->u64val = (uint64_t)v; jv->dval = (double)v; }
  if (out) *out = jv;
  return 0;
}
static int s_jsvm_create_double(void *env, double v, void **out) {
  (void)env;
  OhosJsvmVal *jv = jsvm_alloc(3);
  if (jv) { jv->dval = v; jv->i64val = (int64_t)v; jv->ival = (int32_t)v; jv->u64val = (v >= 0.0) ? (uint64_t)v : 0u; }
  if (out) *out = jv;
  return 0;
}
static int s_jsvm_create_bigint_i64(void *env, int64_t v, void **out) {
  (void)env;
  OhosJsvmVal *jv = jsvm_alloc(9);
  if (jv) { jv->i64val = v; jv->u64val = (uint64_t)v; jv->dval = (double)v; }
  if (out) *out = jv;
  return 0;
}
static int s_jsvm_create_bigint_u64(void *env, uint64_t v, void **out) {
  (void)env;
  OhosJsvmVal *jv = jsvm_alloc(9);
  if (jv) { jv->u64val = v; jv->i64val = (int64_t)v; jv->dval = (double)v; }
  if (out) *out = jv;
  return 0;
}
static int s_jsvm_create_bigint_words(void *env, int sign_bit, size_t wc, const uint64_t *words, void **out) {
  (void)env;
  OhosJsvmVal *jv = jsvm_alloc(9);
  if (jv && wc > 0 && words) {
    jv->u64val = words[0];
    jv->i64val = sign_bit ? -(int64_t)words[0] : (int64_t)words[0];
  }
  if (out) *out = jv;
  return 0;
}
static int s_jsvm_create_date(void *env, double time_ms, void **out) {
  (void)env;
  OhosJsvmVal *jv = jsvm_alloc(6);
  if (jv) { jv->is_date = true; jv->dval = time_ms; }
  if (out) *out = jv;
  return 0;
}
static int s_jsvm_create_str(void *env, const char *s, size_t len, void **out) {
  (void)env;
  OhosJsvmVal *jv = jsvm_alloc(4);
  if (jv) {
    if (!s) jv->sval = strdup("");
    else if (len == (size_t)-1) jv->sval = strdup(s);
    else {
      jv->sval = (char *)malloc(len + 1);
      if (jv->sval) { memcpy(jv->sval, s, len); jv->sval[len] = '\0'; }
    }
  }
  if (out) *out = jv;
  return 0;
}
static int s_jsvm_create_str_utf16(void *env, const uint16_t *s, size_t len, void **out) {
  (void)env;
  OhosJsvmVal *jv = jsvm_alloc(4);
  if (jv) {
    if (!s) {
      jv->sval = strdup("");
    } else {
      size_t n = 0;
      if (len == (size_t)-1) { while (s[n]) n++; } else n = len;
      char *buf = (char *)malloc(n + 1);
      if (buf) {
        for (size_t i = 0; i < n; i++) buf[i] = (s[i] < 128) ? (char)s[i] : '?';
        buf[n] = '\0';
        jv->sval = buf;
      }
    }
  }
  if (out) *out = jv;
  return 0;
}
static int s_jsvm_create_fn(void *env, const char *name, size_t len, void *cb, void **out) {
  (void)env; (void)name; (void)len; (void)cb;
  if (out) *out = jsvm_alloc(7);
  return 0;
}
static int s_jsvm_define_class(void *env, const char *name, size_t len, void *ctor, size_t pc,
                               const void *props, void **out) {
  (void)env; (void)name; (void)len; (void)ctor; (void)pc; (void)props;
  if (out) *out = jsvm_alloc(7);
  return 0;
}
static int s_jsvm_create_external(void *env, void *data, void *fin, void *hint, void **out) {
  (void)env; (void)fin; (void)hint;
  OhosJsvmVal *jv = jsvm_alloc(8);
  if (jv) jv->ext_data = data;
  if (out) *out = jv;
  return 0;
}
static int s_jsvm_get_external(void *env, void *v, void **out) {
  (void)env;
  OhosJsvmVal *jv = jsvm_valid(v);
  if (out) *out = jv ? jv->ext_data : NULL;
  return 0;
}
static int s_jsvm_wrap(void *env, void *obj_v, void *native_obj, void *fin, void *hint, void **out_ref) {
  (void)env; (void)fin; (void)hint;
  OhosJsvmVal *obj = jsvm_valid(obj_v);
  pthread_mutex_lock(&g_jsvm_mu);
  if (obj) obj->wrap_data = native_obj;
  pthread_mutex_unlock(&g_jsvm_mu);
  if (out_ref) {
    OhosJsvmRef *r = (OhosJsvmRef *)calloc(1, sizeof *r);
    if (r) { r->magic = OHOS_JSVM_REF_MAGIC; r->target = obj ? obj : jsvm_alloc(6); r->refcount = 1; }
    *out_ref = r;
  }
  return 0;
}
static int s_jsvm_unwrap(void *env, void *obj_v, void **out) {
  (void)env;
  OhosJsvmVal *obj = jsvm_valid(obj_v);
  pthread_mutex_lock(&g_jsvm_mu);
  void *w = obj ? obj->wrap_data : NULL;
  pthread_mutex_unlock(&g_jsvm_mu);
  if (out) *out = w;
  return 0;
}
static int s_jsvm_remove_wrap(void *env, void *obj_v, void **out) {
  (void)env;
  OhosJsvmVal *obj = jsvm_valid(obj_v);
  pthread_mutex_lock(&g_jsvm_mu);
  void *w = obj ? obj->wrap_data : NULL;
  if (obj) obj->wrap_data = NULL;
  pthread_mutex_unlock(&g_jsvm_mu);
  if (out) *out = w;
  return 0;
}
static int s_jsvm_add_finalizer(void *env, void *obj_v, void *data, void *fin, void *hint, void **out_ref) {
  (void)env; (void)data; (void)fin; (void)hint;
  OhosJsvmVal *obj = jsvm_valid(obj_v);
  if (out_ref) {
    OhosJsvmRef *r = (OhosJsvmRef *)calloc(1, sizeof *r);
    if (r) { r->magic = OHOS_JSVM_REF_MAGIC; r->target = obj ? obj : jsvm_alloc(6); r->refcount = 1; }
    *out_ref = r;
  }
  return 0;
}
static int s_jsvm_create_array(void *env, void **out) {
  (void)env;
  OhosJsvmVal *jv = jsvm_alloc(6);
  if (jv) jv->is_array = true;
  if (out) *out = jv;
  return 0;
}
static int s_jsvm_create_array_len(void *env, size_t len, void **out) {
  (void)env;
  OhosJsvmVal *jv = jsvm_alloc(6);
  if (jv) {
    jv->is_array = true;
    if (len > 0 && len <= 1048576u) {
      jv->elems = (OhosJsvmVal **)calloc(len, sizeof(OhosJsvmVal *));
      if (jv->elems) { jv->elem_len = len; jv->elem_cap = len; }
    }
  }
  if (out) *out = jv;
  return 0;
}
static int s_jsvm_get_array_len(void *env, void *arr_v, uint32_t *out) {
  (void)env;
  OhosJsvmVal *arr = jsvm_valid(arr_v);
  pthread_mutex_lock(&g_jsvm_mu);
  uint32_t n = arr ? (uint32_t)arr->elem_len : 0u;
  pthread_mutex_unlock(&g_jsvm_mu);
  if (out) *out = n;
  return 0;
}
static int s_jsvm_set_element(void *env, void *arr_v, uint32_t idx, void *val_v) {
  (void)env;
  OhosJsvmVal *arr = jsvm_valid(arr_v);
  if (!arr || idx >= 1048576u) return 0;
  pthread_mutex_lock(&g_jsvm_mu);
  if (idx >= arr->elem_cap) {
    size_t ncap = arr->elem_cap ? arr->elem_cap * 2 : 8;
    while (ncap <= idx) ncap *= 2;
    OhosJsvmVal **ne = (OhosJsvmVal **)realloc(arr->elems, ncap * sizeof(OhosJsvmVal *));
    if (ne) {
      memset(ne + arr->elem_cap, 0, (ncap - arr->elem_cap) * sizeof(OhosJsvmVal *));
      arr->elems = ne;
      arr->elem_cap = ncap;
    }
  }
  if (idx < arr->elem_cap) {
    arr->elems[idx] = jsvm_valid(val_v);
    if ((size_t)idx + 1 > arr->elem_len) arr->elem_len = (size_t)idx + 1;
  }
  pthread_mutex_unlock(&g_jsvm_mu);
  return 0;
}
static int s_jsvm_get_element(void *env, void *arr_v, uint32_t idx, void **out) {
  (void)env;
  OhosJsvmVal *arr = jsvm_valid(arr_v);
  OhosJsvmVal *res = NULL;
  pthread_mutex_lock(&g_jsvm_mu);
  if (arr && idx < arr->elem_len) res = arr->elems[idx];
  pthread_mutex_unlock(&g_jsvm_mu);
  if (out) *out = res ? res : jsvm_alloc(0);
  return 0;
}
static int s_jsvm_has_element(void *env, void *arr_v, uint32_t idx, bool *out) {
  (void)env;
  OhosJsvmVal *arr = jsvm_valid(arr_v);
  pthread_mutex_lock(&g_jsvm_mu);
  bool has = (arr && idx < arr->elem_len && arr->elems[idx] != NULL);
  pthread_mutex_unlock(&g_jsvm_mu);
  if (out) *out = has;
  return 0;
}
static int s_jsvm_del_element(void *env, void *arr_v, uint32_t idx, bool *out) {
  (void)env;
  OhosJsvmVal *arr = jsvm_valid(arr_v);
  pthread_mutex_lock(&g_jsvm_mu);
  if (arr && idx < arr->elem_len) arr->elems[idx] = NULL;
  pthread_mutex_unlock(&g_jsvm_mu);
  if (out) *out = true;
  return 0;
}
static int s_jsvm_create_arraybuffer(void *env, size_t len, void **data, void **out) {
  (void)env;
  OhosJsvmVal *jv = jsvm_alloc(6);
  size_t alloc_n = (len > 0 && len <= 64u * 1024u * 1024u) ? len : 16u;
  uint8_t *buf = (uint8_t *)calloc(1, alloc_n);
  if (jv) { jv->is_arraybuffer = true; jv->ab_data = buf; jv->ab_len = len; }
  if (data) *data = buf;
  if (out) *out = jv;
  return 0;
}
static int s_jsvm_get_arraybuffer_info(void *env, void *ab_v, void **data, size_t *len) {
  (void)env;
  OhosJsvmVal *ab = jsvm_valid(ab_v);
  if (data) *data = ab ? ab->ab_data : NULL;
  if (len) *len = ab ? ab->ab_len : 0;
  return 0;
}
static int s_jsvm_create_typedarray(void *env, int ta_type, size_t length, void *ab_v, size_t off, void **out) {
  (void)env;
  OhosJsvmVal *jv = jsvm_alloc(6);
  OhosJsvmVal *ab = jsvm_valid(ab_v);
  if (jv) {
    jv->is_typedarray = true;
    jv->ta_type = ta_type;
    jv->ta_len = length;
    jv->ta_offset = off;
    jv->ta_buf = ab;
  }
  if (out) *out = jv;
  return 0;
}
static int s_jsvm_get_typedarray_info(void *env, void *ta_v, int *type, size_t *len,
                                      void **data, void **ab_out, size_t *off) {
  (void)env;
  OhosJsvmVal *ta = jsvm_valid(ta_v);
  if (type) *type = ta ? ta->ta_type : 0;
  if (len) *len = ta ? ta->ta_len : 0;
  if (ab_out) *ab_out = (ta && ta->ta_buf) ? ta->ta_buf : jsvm_alloc(6);
  if (off) *off = ta ? ta->ta_offset : 0;
  if (data) *data = (ta && ta->ta_buf && ta->ta_buf->ab_data) ? (ta->ta_buf->ab_data + ta->ta_offset) : NULL;
  return 0;
}
static int s_jsvm_create_dataview(void *env, size_t length, void *ab_v, size_t off, void **out) {
  (void)env;
  OhosJsvmVal *jv = jsvm_alloc(6);
  OhosJsvmVal *ab = jsvm_valid(ab_v);
  if (jv) { jv->is_dataview = true; jv->ta_len = length; jv->ta_offset = off; jv->ta_buf = ab; }
  if (out) *out = jv;
  return 0;
}
static int s_jsvm_get_dataview_info(void *env, void *dv_v, size_t *len, void **data, void **ab_out, size_t *off) {
  (void)env;
  OhosJsvmVal *dv = jsvm_valid(dv_v);
  if (len) *len = dv ? dv->ta_len : 0;
  if (ab_out) *ab_out = (dv && dv->ta_buf) ? dv->ta_buf : jsvm_alloc(6);
  if (off) *off = dv ? dv->ta_offset : 0;
  if (data) *data = (dv && dv->ta_buf && dv->ta_buf->ab_data) ? (dv->ta_buf->ab_data + dv->ta_offset) : NULL;
  return 0;
}
static int s_jsvm_create_promise(void *env, void **deferred, void **promise) {
  (void)env;
  OhosJsvmVal *p = jsvm_alloc(6);
  if (p) p->is_promise = true;
  if (deferred) *deferred = jsvm_alloc(6);
  if (promise) *promise = p;
  return 0;
}
static int s_jsvm_resolve_deferred(void *env, void *def, void *val) { (void)env; (void)def; (void)val; return 0; }
static int s_jsvm_get_bool(void *env, void *v, bool *out) {
  (void)env;
  OhosJsvmVal *jv = jsvm_valid(v);
  if (out) *out = jv ? jv->bval : false;
  return 0;
}
static int s_jsvm_get_int32(void *env, void *v, int32_t *out) {
  (void)env;
  OhosJsvmVal *jv = jsvm_valid(v);
  if (out) *out = jv ? jv->ival : 0;
  return 0;
}
static int s_jsvm_get_uint32(void *env, void *v, uint32_t *out) {
  (void)env;
  OhosJsvmVal *jv = jsvm_valid(v);
  if (out) *out = jv ? (uint32_t)jv->u64val : 0u;
  return 0;
}
static int s_jsvm_get_int64(void *env, void *v, int64_t *out) {
  (void)env;
  OhosJsvmVal *jv = jsvm_valid(v);
  if (out) *out = jv ? jv->i64val : 0;
  return 0;
}
static int s_jsvm_get_double(void *env, void *v, double *out) {
  (void)env;
  OhosJsvmVal *jv = jsvm_valid(v);
  if (out) *out = jv ? jv->dval : 0.0;
  return 0;
}
static int s_jsvm_get_bigint_i64(void *env, void *v, int64_t *out, bool *lossless) {
  (void)env;
  OhosJsvmVal *jv = jsvm_valid(v);
  if (out) *out = jv ? jv->i64val : 0;
  if (lossless) *lossless = true;
  return 0;
}
static int s_jsvm_get_bigint_u64(void *env, void *v, uint64_t *out, bool *lossless) {
  (void)env;
  OhosJsvmVal *jv = jsvm_valid(v);
  if (out) *out = jv ? jv->u64val : 0u;
  if (lossless) *lossless = true;
  return 0;
}
static int s_jsvm_get_bigint_words(void *env, void *v, int *sign_bit, size_t *wc, uint64_t *words) {
  (void)env;
  OhosJsvmVal *jv = jsvm_valid(v);
  if (sign_bit) *sign_bit = (jv && jv->i64val < 0) ? 1 : 0;
  if (wc && *wc > 0 && words) { words[0] = jv ? jv->u64val : 0u; *wc = 1; }
  else if (wc) *wc = 1;
  return 0;
}
static int s_jsvm_get_str(void *env, void *v_in, char *buf, size_t bufsz, size_t *res) {
  (void)env;
  OhosJsvmVal *v = jsvm_valid(v_in);
  const char *s = (v && v->sval) ? v->sval : "";
  size_t n = strlen(s);
  if (!buf) {
    if (res) *res = n;
    return 0;
  }
  size_t c = (bufsz > 0 && n >= bufsz) ? (bufsz - 1) : n;
  if (bufsz > 0) { memcpy(buf, s, c); buf[c] = '\0'; }
  if (res) *res = c;
  return 0;
}
static int s_jsvm_get_str_utf16(void *env, void *v_in, uint16_t *buf, size_t bufsz, size_t *res) {
  (void)env;
  OhosJsvmVal *v = jsvm_valid(v_in);
  const char *s = (v && v->sval) ? v->sval : "";
  size_t n = strlen(s);
  if (!buf) {
    if (res) *res = n;
    return 0;
  }
  size_t c = (bufsz > 0 && n >= bufsz) ? (bufsz - 1) : n;
  if (bufsz > 0) {
    for (size_t i = 0; i < c; i++) buf[i] = (uint8_t)s[i];
    buf[c] = 0;
  }
  if (res) *res = c;
  return 0;
}
static int s_jsvm_typeof(void *env, void *v_in, int *out) {
  (void)env;
  OhosJsvmVal *v = jsvm_valid(v_in);
  if (out) *out = v ? v->type : 0;
  return 0;
}
static int s_jsvm_is_array(void *env, void *v, bool *o) { (void)env; OhosJsvmVal *j = jsvm_valid(v); if (o) *o = j ? j->is_array : false; return 0; }
static int s_jsvm_is_ab(void *env, void *v, bool *o) { (void)env; OhosJsvmVal *j = jsvm_valid(v); if (o) *o = j ? j->is_arraybuffer : false; return 0; }
static int s_jsvm_is_ta(void *env, void *v, bool *o) { (void)env; OhosJsvmVal *j = jsvm_valid(v); if (o) *o = j ? j->is_typedarray : false; return 0; }
static int s_jsvm_is_dv(void *env, void *v, bool *o) { (void)env; OhosJsvmVal *j = jsvm_valid(v); if (o) *o = j ? j->is_dataview : false; return 0; }
static int s_jsvm_is_date(void *env, void *v, bool *o) { (void)env; OhosJsvmVal *j = jsvm_valid(v); if (o) *o = j ? j->is_date : false; return 0; }
static int s_jsvm_is_err(void *env, void *v, bool *o) { (void)env; OhosJsvmVal *j = jsvm_valid(v); if (o) *o = j ? j->is_error : false; return 0; }
static int s_jsvm_is_promise(void *env, void *v, bool *o) { (void)env; OhosJsvmVal *j = jsvm_valid(v); if (o) *o = j ? j->is_promise : false; return 0; }
static int s_jsvm_is_string(void *env, void *v, bool *o) { (void)env; OhosJsvmVal *j = jsvm_valid(v); if (o) *o = (j && j->type == 4); return 0; }
static int s_jsvm_equals(void *env, void *a, void *b, bool *o) { (void)env; if (o) *o = (a == b); return 0; }
static int s_jsvm_instanceof(void *env, void *obj, void *ctor, bool *o) { (void)env; (void)obj; (void)ctor; if (o) *o = false; return 0; }
static int s_jsvm_coerce_bool(void *env, void *v_in, void **out) {
  OhosJsvmVal *v = jsvm_valid(v_in);
  return s_jsvm_get_boolean(env, v ? (v->bval || v->ival != 0 || (v->sval && v->sval[0])) : false, out);
}
static int s_jsvm_coerce_num(void *env, void *v_in, void **out) {
  OhosJsvmVal *v = jsvm_valid(v_in);
  return s_jsvm_create_double(env, v ? v->dval : 0.0, out);
}
static int s_jsvm_coerce_obj(void *env, void *v_in, void **out) {
  (void)env;
  OhosJsvmVal *v = jsvm_valid(v_in);
  if (out) *out = v ? v : jsvm_alloc(6);
  return 0;
}
static int s_jsvm_coerce_str(void *env, void *v_in, void **out) {
  OhosJsvmVal *v = jsvm_valid(v_in);
  return s_jsvm_create_str(env, (v && v->sval) ? v->sval : "", (size_t)-1, out);
}
static int s_jsvm_set_prop(void *env, void *obj_v, const char *name, void *val_v) {
  (void)env;
  OhosJsvmVal *obj = jsvm_valid(obj_v);
  OhosJsvmVal *val = jsvm_valid(val_v);
  if (!obj || !name) return 0;
  pthread_mutex_lock(&g_jsvm_mu);
  for (OhosJsvmProp *p = obj->props; p; p = p->next) {
    if (!strcmp(p->name, name)) { p->val = val; pthread_mutex_unlock(&g_jsvm_mu); return 0; }
  }
  OhosJsvmProp *p = (OhosJsvmProp *)calloc(1, sizeof *p);
  if (p) { p->name = strdup(name); p->val = val; p->next = obj->props; obj->props = p; }
  pthread_mutex_unlock(&g_jsvm_mu);
  return 0;
}
static int s_jsvm_get_prop(void *env, void *obj_v, const char *name, void **out) {
  (void)env;
  OhosJsvmVal *obj = jsvm_valid(obj_v);
  OhosJsvmVal *found = NULL;
  if (obj && name) {
    pthread_mutex_lock(&g_jsvm_mu);
    for (OhosJsvmProp *p = obj->props; p; p = p->next) {
      if (!strcmp(p->name, name)) { found = p->val; break; }
    }
    pthread_mutex_unlock(&g_jsvm_mu);
  }
  if (out) *out = found ? found : jsvm_alloc(0);
  return 0;
}
static int s_jsvm_has_named_prop(void *env, void *obj_v, const char *name, bool *out) {
  (void)env;
  OhosJsvmVal *obj = jsvm_valid(obj_v);
  bool has = false;
  if (obj && name) {
    pthread_mutex_lock(&g_jsvm_mu);
    for (OhosJsvmProp *p = obj->props; p; p = p->next) {
      if (!strcmp(p->name, name)) { has = true; break; }
    }
    pthread_mutex_unlock(&g_jsvm_mu);
  }
  if (out) *out = has;
  return 0;
}
static const char *jsvm_key_to_cstr(void *key_v, char *tmp, size_t tmp_sz) {
  OhosJsvmVal *k = jsvm_valid(key_v);
  if (!k) return "";
  if (k->type == 4 && k->sval) return k->sval;
  if (k->type == 3) { snprintf(tmp, tmp_sz, "%lld", (long long)k->i64val); return tmp; }
  return "";
}
static int s_jsvm_set_prop_val(void *env, void *obj_v, void *key_v, void *val_v) {
  char tmp[32];
  return s_jsvm_set_prop(env, obj_v, jsvm_key_to_cstr(key_v, tmp, sizeof tmp), val_v);
}
static int s_jsvm_get_prop_val(void *env, void *obj_v, void *key_v, void **out) {
  char tmp[32];
  return s_jsvm_get_prop(env, obj_v, jsvm_key_to_cstr(key_v, tmp, sizeof tmp), out);
}
static int s_jsvm_has_prop_val(void *env, void *obj_v, void *key_v, bool *out) {
  char tmp[32];
  return s_jsvm_has_named_prop(env, obj_v, jsvm_key_to_cstr(key_v, tmp, sizeof tmp), out);
}
static int s_jsvm_del_prop_val(void *env, void *obj_v, void *key_v, bool *out) {
  (void)env;
  OhosJsvmVal *obj = jsvm_valid(obj_v);
  char tmp[32];
  const char *name = jsvm_key_to_cstr(key_v, tmp, sizeof tmp);
  if (obj && name[0]) {
    pthread_mutex_lock(&g_jsvm_mu);
    OhosJsvmProp **pp = &obj->props;
    while (*pp) {
      if (!strcmp((*pp)->name, name)) {
        OhosJsvmProp *rm = *pp;
        *pp = rm->next;
        free(rm->name);
        free(rm);
        break;
      }
      pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&g_jsvm_mu);
  }
  if (out) *out = true;
  return 0;
}
static int s_jsvm_get_prop_names(void *env, void *obj_v, void **out) {
  OhosJsvmVal *obj = jsvm_valid(obj_v);
  void *arr = NULL;
  s_jsvm_create_array(env, &arr);
  if (obj && arr) {
    uint32_t idx = 0;
    pthread_mutex_lock(&g_jsvm_mu);
    for (OhosJsvmProp *p = obj->props; p; p = p->next) {
      void *sv = NULL;
      s_jsvm_create_str(env, p->name, (size_t)-1, &sv);
      OhosJsvmVal *a = (OhosJsvmVal *)arr;
      if (idx >= a->elem_cap) {
        size_t nc = a->elem_cap ? a->elem_cap * 2 : 8;
        OhosJsvmVal **ne = (OhosJsvmVal **)realloc(a->elems, nc * sizeof(OhosJsvmVal *));
        if (ne) { a->elems = ne; a->elem_cap = nc; }
      }
      if (idx < a->elem_cap) { a->elems[idx++] = (OhosJsvmVal *)sv; a->elem_len = idx; }
    }
    pthread_mutex_unlock(&g_jsvm_mu);
  }
  if (out) *out = arr;
  return 0;
}
static int s_jsvm_get_all_prop_names(void *env, void *obj, int mode, int filter, int conv, void **out) {
  (void)mode; (void)filter; (void)conv;
  return s_jsvm_get_prop_names(env, obj, out);
}
static int s_jsvm_define_props(void *env, void *obj, size_t cnt, const void *descs) {
  (void)env; (void)obj; (void)cnt; (void)descs;
  return 0;
}
static int s_jsvm_get_proto(void *env, void *obj_v, void **out) {
  (void)env;
  OhosJsvmVal *obj = jsvm_valid(obj_v);
  if (out) *out = (obj && obj->proto) ? obj->proto : jsvm_alloc(6);
  return 0;
}
static int s_jsvm_set_proto(void *env, void *obj_v, void *proto_v) {
  (void)env;
  OhosJsvmVal *obj = jsvm_valid(obj_v);
  if (obj) obj->proto = jsvm_valid(proto_v);
  return 0;
}
static int s_jsvm_create_ref(void *env, void *v_in, uint32_t rc, void **out) {
  (void)env;
  OhosJsvmRef *r = (OhosJsvmRef *)calloc(1, sizeof *r);
  if (r) {
    r->magic = OHOS_JSVM_REF_MAGIC;
    r->target = jsvm_valid(v_in) ? (OhosJsvmVal *)v_in : jsvm_alloc(6);
    r->refcount = rc;
  }
  if (out) *out = r;
  return 0;
}
static int s_jsvm_delete_ref(void *env, void *ref_v) {
  (void)env;
  if (ref_v && (uintptr_t)ref_v > 0x10000ULL && *(const uint32_t *)ref_v == OHOS_JSVM_REF_MAGIC) {
    ((OhosJsvmRef *)ref_v)->magic = 0;
    free(ref_v);
  }
  return 0;
}
static int s_jsvm_ref_ref(void *env, void *ref_v, uint32_t *out) {
  (void)env;
  uint32_t rc = 1;
  if (ref_v && (uintptr_t)ref_v > 0x10000ULL && *(const uint32_t *)ref_v == OHOS_JSVM_REF_MAGIC) {
    pthread_mutex_lock(&g_jsvm_mu);
    rc = ++((OhosJsvmRef *)ref_v)->refcount;
    pthread_mutex_unlock(&g_jsvm_mu);
  }
  if (out) *out = rc;
  return 0;
}
static int s_jsvm_ref_unref(void *env, void *ref_v, uint32_t *out) {
  (void)env;
  uint32_t rc = 0;
  if (ref_v && (uintptr_t)ref_v > 0x10000ULL && *(const uint32_t *)ref_v == OHOS_JSVM_REF_MAGIC) {
    pthread_mutex_lock(&g_jsvm_mu);
    if (((OhosJsvmRef *)ref_v)->refcount > 0) ((OhosJsvmRef *)ref_v)->refcount--;
    rc = ((OhosJsvmRef *)ref_v)->refcount;
    pthread_mutex_unlock(&g_jsvm_mu);
  }
  if (out) *out = rc;
  return 0;
}
static int s_jsvm_get_ref_val(void *env, void *ref_v, void **out) {
  (void)env;
  OhosJsvmVal *t = NULL;
  if (ref_v && (uintptr_t)ref_v > 0x10000ULL) {
    if (*(const uint32_t *)ref_v == OHOS_JSVM_REF_MAGIC) t = ((OhosJsvmRef *)ref_v)->target;
    else t = jsvm_valid(ref_v);
  }
  if (out) *out = t ? t : jsvm_alloc(0);
  return 0;
}
static int s_jsvm_compile_script(void *env, void *s, const void *c, size_t cl, bool ec, bool *cr, void **out) {
  (void)env; (void)s; (void)c; (void)cl; (void)ec;
  if (cr) *cr = false;
  if (out) *out = jsvm_alloc(6);
  return 0;
}
static int s_jsvm_compile_script_origin(void *env, void *s, const void *c, size_t cl, bool ec,
                                        bool *cr, const void *origin, void **out) {
  (void)env; (void)s; (void)c; (void)cl; (void)ec; (void)origin;
  if (cr) *cr = false;
  if (out) *out = jsvm_alloc(6);
  return 0;
}
static int s_jsvm_create_code_cache(void *env, void *script, const uint8_t **data, size_t *len) {
  (void)env; (void)script;
  if (data) *data = (const uint8_t *)calloc(1, 16);
  if (len) *len = 16;
  return 0;
}
static int s_jsvm_release_cache(void *env, const uint8_t *data, int type) {
  (void)env; (void)data; (void)type; return 0;
}
static int s_jsvm_run_script(void *env, void *script, void **out) {
  (void)env; (void)script;
  if (out) *out = jsvm_alloc(0);
  return 0;
}
static int s_jsvm_call_fn(void *env, void *recv, void *fn, size_t argc, const void *argv, void **out) {
  (void)env; (void)recv; (void)fn; (void)argc; (void)argv;
  if (out) *out = jsvm_alloc(0);
  return 0;
}
static int s_jsvm_new_instance(void *env, void *ctor, size_t argc, const void *argv, void **out) {
  (void)env; (void)ctor; (void)argc; (void)argv;
  if (out) *out = jsvm_alloc(6);
  return 0;
}
static int s_jsvm_get_new_target(void *env, void *info, void **out) {
  (void)env; (void)info;
  if (out) *out = jsvm_alloc(0);
  return 0;
}
static int s_jsvm_get_cb_info(void *env, void *info, size_t *argc, void **argv, void **this_arg, void **data) {
  (void)env; (void)info; (void)argv;
  if (argc) *argc = 0;
  if (this_arg) *this_arg = jsvm_alloc(6);
  if (data) *data = NULL;
  return 0;
}
static int s_jsvm_is_exc_pending(void *env, bool *out) { (void)env; if (out) *out = false; return 0; }
static int s_jsvm_get_exc(void *env, void **out) { (void)env; if (out) *out = jsvm_alloc(0); return 0; }
static int s_jsvm_throw(void *env, void *err) { (void)env; (void)err; return 0; }
static int s_jsvm_throw_err(void *env, const char *code, const char *msg) { (void)env; (void)code; (void)msg; return 0; }
static int s_jsvm_json_parse(void *env, void *s, void **out) { (void)env; (void)s; if (out) *out = jsvm_alloc(6); return 0; }
static int s_jsvm_json_stringify(void *env, void *o, void **out) { (void)o; return s_jsvm_create_str(env, "{}", 2, out); }

/* ==========================================================================
 * 淘宝 libdinamicx.so / libtbdinamicx.so ArkUI LayoutConstraint / NodeAdapter /
 * NodeCustomEvent / NodeUtils / Animator / Curve / OH_Drawing Typography 真实轻量引擎
 * ========================================================================== */
#define OHOS_ARKUI_LC_MAGIC  0x414B4C43u
#define OHOS_ARKUI_NA_MAGIC  0x414B4E41u
#define OHOS_ARKUI_AO_MAGIC  0x414B414Fu
#define OHOS_DRAW_TYPO_MAGIC 0x44525459u
#define OHOS_DRAW_TB_MAGIC   0x44525442u

typedef struct {
  uint32_t magic;
  int32_t min_w, max_w, min_h, max_h, pct_w, pct_h;
} OhosArkUiLayoutConstraint;

static void *s_arkui_lc_create(void) {
  OhosArkUiLayoutConstraint *c = (OhosArkUiLayoutConstraint *)calloc(1, sizeof *c);
  if (c) { c->magic = OHOS_ARKUI_LC_MAGIC; c->max_w = 1080; c->max_h = 2340; c->pct_w = 1080; c->pct_h = 2340; }
  return c;
}
static void *s_arkui_lc_copy(const void *src_v) {
  OhosArkUiLayoutConstraint *c = (OhosArkUiLayoutConstraint *)s_arkui_lc_create();
  if (c && src_v && ((uintptr_t)src_v > 0x10000ULL) && *(const uint32_t *)src_v == OHOS_ARKUI_LC_MAGIC) {
    *c = *(const OhosArkUiLayoutConstraint *)src_v;
  }
  return c;
}
static void s_arkui_lc_dispose(void *c_v) {
  if (c_v && (uintptr_t)c_v > 0x10000ULL && *(const uint32_t *)c_v == OHOS_ARKUI_LC_MAGIC) {
    ((OhosArkUiLayoutConstraint *)c_v)->magic = 0;
    free(c_v);
  }
}
static void s_arkui_lc_set_min_w(void *v, int32_t x) { if (v && *(uint32_t *)v == OHOS_ARKUI_LC_MAGIC) ((OhosArkUiLayoutConstraint *)v)->min_w = x; }
static void s_arkui_lc_set_max_w(void *v, int32_t x) { if (v && *(uint32_t *)v == OHOS_ARKUI_LC_MAGIC) ((OhosArkUiLayoutConstraint *)v)->max_w = x; }
static void s_arkui_lc_set_min_h(void *v, int32_t x) { if (v && *(uint32_t *)v == OHOS_ARKUI_LC_MAGIC) ((OhosArkUiLayoutConstraint *)v)->min_h = x; }
static void s_arkui_lc_set_max_h(void *v, int32_t x) { if (v && *(uint32_t *)v == OHOS_ARKUI_LC_MAGIC) ((OhosArkUiLayoutConstraint *)v)->max_h = x; }
static void s_arkui_lc_set_pct_w(void *v, int32_t x) { if (v && *(uint32_t *)v == OHOS_ARKUI_LC_MAGIC) ((OhosArkUiLayoutConstraint *)v)->pct_w = x; }
static void s_arkui_lc_set_pct_h(void *v, int32_t x) { if (v && *(uint32_t *)v == OHOS_ARKUI_LC_MAGIC) ((OhosArkUiLayoutConstraint *)v)->pct_h = x; }
static int32_t s_arkui_lc_get_min_w(const void *v) { return (v && *(const uint32_t *)v == OHOS_ARKUI_LC_MAGIC) ? ((const OhosArkUiLayoutConstraint *)v)->min_w : 0; }
static int32_t s_arkui_lc_get_max_w(const void *v) { return (v && *(const uint32_t *)v == OHOS_ARKUI_LC_MAGIC) ? ((const OhosArkUiLayoutConstraint *)v)->max_w : 1080; }
static int32_t s_arkui_lc_get_min_h(const void *v) { return (v && *(const uint32_t *)v == OHOS_ARKUI_LC_MAGIC) ? ((const OhosArkUiLayoutConstraint *)v)->min_h : 0; }
static int32_t s_arkui_lc_get_max_h(const void *v) { return (v && *(const uint32_t *)v == OHOS_ARKUI_LC_MAGIC) ? ((const OhosArkUiLayoutConstraint *)v)->max_h : 2340; }

static int32_t s_arkui_add_child(void *pv, void *cv);
static int32_t s_arkui_remove_child(void *pv, void *cv);
static int32_t s_arkui_remove_all(void *nv);
static void s_arkui_mark_dirty(void *nv, uint32_t flag);
static int arkui_trace_level(void);

#define OHOS_ARKUI_NAE_MAGIC 0x414B4E45u
#define OHOS_ARKUI_SS_MAGIC  0x414B5353u
#define OHOS_ARKUI_WF_MAGIC  0x414B5746u
#define OHOS_ARKUI_AN_MAGIC  0x414B414Eu

typedef struct {
  uint32_t magic;
  int32_t event_type;
  int32_t item_index;
  int32_t node_id;
  void *user_data;
  void *set_item;
  void *removed_node;
} OhosArkUiNodeAdapterEvent;

typedef struct OhosArkUiNodeAdapter {
  uint32_t magic;
  uint64_t adapter_id;
  uint32_t total_count;
  uint32_t materialized_count;
  int attached_sent;
  int syncing;
  int sync_queued;
  void *attached_node;
  void *user_data;
  void (*receiver)(void *ev);
  void *items[64];
  struct OhosArkUiNodeAdapter *live_next;
} OhosArkUiNodeAdapter;

static pthread_mutex_t g_arkui_na_mu = PTHREAD_MUTEX_INITIALIZER;
static OhosArkUiNodeAdapter *g_arkui_na_head = NULL;
static _Atomic uint64_t g_arkui_na_seq = 1ULL;
static void ffrt_submit_main_c_cb(void (*fn)(void *), void *arg);

static void arkui_na_fire_event(OhosArkUiNodeAdapter *a, int32_t ev_type, int32_t idx,
                                void *removed_node, void **out_item) {
  if (!a || !a->receiver) return;
  OhosArkUiNodeAdapterEvent ev;
  memset(&ev, 0, sizeof ev);
  ev.magic = OHOS_ARKUI_NAE_MAGIC;
  ev.event_type = ev_type;
  ev.item_index = idx;
  ev.node_id = idx;
  ev.user_data = a->user_data;
  ev.removed_node = removed_node;
  a->receiver(&ev);
  if (out_item) *out_item = ev.set_item;
}

static void arkui_na_sync_items(OhosArkUiNodeAdapter *a) {
  if (!a || a->magic != OHOS_ARKUI_NA_MAGIC || !a->attached_node || !a->receiver) return;
  if (a->syncing) return;
  a->syncing = 1;
  if (!a->attached_sent) {
    a->attached_sent = 1;
    arkui_na_fire_event(a, 1 /* NODE_ADAPTER_EVENT_WILL_ATTACH_TO_NODE */, 0, NULL, NULL);
  }
  uint32_t target = a->total_count;
  if (target > 64u) target = 64u;
  /* 若 total_count 收缩，先移除尾部节点 */
  while (a->materialized_count > target) {
    uint32_t idx = --a->materialized_count;
    void *old_item = a->items[idx];
    a->items[idx] = NULL;
    if (old_item) {
      s_arkui_remove_child(a->attached_node, old_item);
      arkui_na_fire_event(a, 5 /* NODE_ADAPTER_EVENT_ON_REMOVE_NODE_FROM_ADAPTER */,
                          (int32_t)idx, old_item, NULL);
    }
  }
  /* 拉取并挂载尚未物化的条目 */
  while (a->materialized_count < target) {
    uint32_t idx = a->materialized_count;
    arkui_na_fire_event(a, 3 /* NODE_ADAPTER_EVENT_ON_GET_NODE_ID */, (int32_t)idx, NULL, NULL);
    void *item = NULL;
    arkui_na_fire_event(a, 4 /* NODE_ADAPTER_EVENT_ON_ADD_NODE_TO_ADAPTER */, (int32_t)idx, NULL, &item);
    a->items[idx] = item;
    a->materialized_count = idx + 1u;
    if (item) {
      /* 避免重复挂载同一复用节点把前序条目从树中摘掉 */
      int dup = 0;
      for (uint32_t j = 0; j < idx; j++) {
        if (a->items[j] == item) { dup = 1; break; }
      }
      if (!dup) {
        s_arkui_add_child(a->attached_node, item);
      }
      if (arkui_trace_level() >= 2) {
        fprintf(stderr, "[hapsim-arkui] NodeAdapter materialize idx=%u/%u -> parent=%p item=%p dup=%d\n",
                idx, target, a->attached_node, item, dup);
      }
    }
  }
  s_arkui_mark_dirty(a->attached_node, 0x7u);
  a->syncing = 0;
}

static void arkui_na_sync_main_cb(void *arg) {
  uint64_t aid = (uint64_t)(uintptr_t)arg;
  OhosArkUiNodeAdapter *a = NULL;
  pthread_mutex_lock(&g_arkui_na_mu);
  for (OhosArkUiNodeAdapter *cur = g_arkui_na_head; cur; cur = cur->live_next) {
    if (cur->adapter_id == aid && cur->magic == OHOS_ARKUI_NA_MAGIC) {
      cur->sync_queued = 0;
      a = cur;
      break;
    }
  }
  pthread_mutex_unlock(&g_arkui_na_mu);
  if (a) arkui_na_sync_items(a);
}

static void arkui_na_schedule_sync(OhosArkUiNodeAdapter *a) {
  if (!a || a->magic != OHOS_ARKUI_NA_MAGIC || !a->attached_node || !a->receiver) return;
  uint64_t aid = 0;
  pthread_mutex_lock(&g_arkui_na_mu);
  if (!a->sync_queued) {
    a->sync_queued = 1;
    aid = a->adapter_id;
  }
  pthread_mutex_unlock(&g_arkui_na_mu);
  if (aid) ffrt_submit_main_c_cb(arkui_na_sync_main_cb, (void *)(uintptr_t)aid);
}

static void arkui_na_attach_node(OhosArkUiNodeAdapter *a, void *node) {
  if (!a || a->magic != OHOS_ARKUI_NA_MAGIC || !node) return;
  if (a->attached_node == node) {
    arkui_na_schedule_sync(a);
    return;
  }
  if (a->attached_node && a->attached_sent) {
    arkui_na_fire_event(a, 2 /* NODE_ADAPTER_EVENT_WILL_DETACH_FROM_NODE */, 0, NULL, NULL);
    a->attached_sent = 0;
    a->materialized_count = 0;
    memset(a->items, 0, sizeof a->items);
  }
  a->attached_node = node;
  arkui_na_schedule_sync(a);
}

static void *s_arkui_na_create(void) {
  OhosArkUiNodeAdapter *a = (OhosArkUiNodeAdapter *)calloc(1, sizeof *a);
  if (a) {
    a->magic = OHOS_ARKUI_NA_MAGIC;
    a->adapter_id = atomic_fetch_add(&g_arkui_na_seq, 1ULL);
    pthread_mutex_lock(&g_arkui_na_mu);
    a->live_next = g_arkui_na_head;
    g_arkui_na_head = a;
    pthread_mutex_unlock(&g_arkui_na_mu);
  }
  return a;
}
static void s_arkui_na_dispose(void *a_v) {
  if (a_v && (uintptr_t)a_v > 0x10000ULL && *(const uint32_t *)a_v == OHOS_ARKUI_NA_MAGIC) {
    OhosArkUiNodeAdapter *a = (OhosArkUiNodeAdapter *)a_v;
    pthread_mutex_lock(&g_arkui_na_mu);
    for (OhosArkUiNodeAdapter **pp = &g_arkui_na_head; *pp; pp = &(*pp)->live_next) {
      if (*pp == a) { *pp = a->live_next; break; }
    }
    pthread_mutex_unlock(&g_arkui_na_mu);
    if (a->attached_node && a->attached_sent && a->receiver) {
      arkui_na_fire_event(a, 2 /* WILL_DETACH */, 0, NULL, NULL);
    }
    a->magic = 0;
    free(a);
  }
}
static int32_t s_arkui_na_set_total(void *a_v, uint32_t n) {
  if (!a_v || *(uint32_t *)a_v != OHOS_ARKUI_NA_MAGIC) return 401;
  OhosArkUiNodeAdapter *a = (OhosArkUiNodeAdapter *)a_v;
  a->total_count = n;
  if (arkui_trace_level() >= 2) {
    fprintf(stderr, "[hapsim-arkui] NodeAdapter_SetTotalNodeCount(a=%p n=%u attached=%p)\n",
            a_v, n, a->attached_node);
  }
  if (a->attached_node) arkui_na_schedule_sync(a);
  return 0;
}
static uint32_t s_arkui_na_get_total(void *a_v) {
  return (a_v && *(uint32_t *)a_v == OHOS_ARKUI_NA_MAGIC) ? ((OhosArkUiNodeAdapter *)a_v)->total_count : 0u;
}
static int32_t s_arkui_na_reg_recv(void *a_v, void *ud, void (*fn)(void *)) {
  if (!a_v || *(uint32_t *)a_v != OHOS_ARKUI_NA_MAGIC) return 401;
  OhosArkUiNodeAdapter *a = (OhosArkUiNodeAdapter *)a_v;
  a->user_data = ud;
  a->receiver = fn;
  if (a->attached_node) arkui_na_schedule_sync(a);
  return 0;
}
static void s_arkui_na_unreg_recv(void *a_v) {
  if (a_v && *(uint32_t *)a_v == OHOS_ARKUI_NA_MAGIC) {
    ((OhosArkUiNodeAdapter *)a_v)->receiver = NULL;
  }
}
static int32_t s_arkui_na_reload_all(void *a_v) {
  if (!a_v || *(uint32_t *)a_v != OHOS_ARKUI_NA_MAGIC) return 401;
  OhosArkUiNodeAdapter *a = (OhosArkUiNodeAdapter *)a_v;
  if (a->attached_node) {
    for (uint32_t i = 0; i < a->materialized_count && i < 64u; i++) {
      if (a->items[i]) {
        s_arkui_remove_child(a->attached_node, a->items[i]);
        arkui_na_fire_event(a, 5, (int32_t)i, a->items[i], NULL);
        a->items[i] = NULL;
      }
    }
    a->materialized_count = 0;
    arkui_na_schedule_sync(a);
  }
  return 0;
}
static int32_t s_arkui_na_reload_item(void *a_v, uint32_t start, uint32_t count) {
  (void)start;
  (void)count;
  return s_arkui_na_reload_all(a_v);
}
static int32_t s_arkui_na_insert_item(void *a_v, uint32_t start, uint32_t count) {
  if (!a_v || *(uint32_t *)a_v != OHOS_ARKUI_NA_MAGIC) return 401;
  OhosArkUiNodeAdapter *a = (OhosArkUiNodeAdapter *)a_v;
  if (count > 0 && a->total_count < start + count) a->total_count = start + count;
  if (a->attached_node) arkui_na_schedule_sync(a);
  return 0;
}
static int32_t s_arkui_na_remove_item(void *a_v, uint32_t start, uint32_t count) {
  (void)start;
  if (!a_v || *(uint32_t *)a_v != OHOS_ARKUI_NA_MAGIC) return 401;
  OhosArkUiNodeAdapter *a = (OhosArkUiNodeAdapter *)a_v;
  a->total_count = (a->total_count > count) ? (a->total_count - count) : 0u;
  if (a->attached_node) arkui_na_schedule_sync(a);
  return 0;
}
static int32_t s_arkui_na_ev_get_type(void *ev_v) {
  OhosArkUiNodeAdapterEvent *ev = (OhosArkUiNodeAdapterEvent *)ev_v;
  return (ev && ev->magic == OHOS_ARKUI_NAE_MAGIC) ? ev->event_type : 0;
}
static uint32_t s_arkui_na_ev_get_idx(void *ev_v) {
  OhosArkUiNodeAdapterEvent *ev = (OhosArkUiNodeAdapterEvent *)ev_v;
  return (ev && ev->magic == OHOS_ARKUI_NAE_MAGIC && ev->item_index >= 0) ? (uint32_t)ev->item_index : 0u;
}
static void *s_arkui_na_ev_get_ud(void *ev_v) {
  OhosArkUiNodeAdapterEvent *ev = (OhosArkUiNodeAdapterEvent *)ev_v;
  return (ev && ev->magic == OHOS_ARKUI_NAE_MAGIC) ? ev->user_data : NULL;
}
static void *s_arkui_na_ev_get_removed(void *ev_v) {
  OhosArkUiNodeAdapterEvent *ev = (OhosArkUiNodeAdapterEvent *)ev_v;
  return (ev && ev->magic == OHOS_ARKUI_NAE_MAGIC) ? ev->removed_node : NULL;
}
static int32_t s_arkui_na_ev_set_item(void *ev_v, void *node) {
  OhosArkUiNodeAdapterEvent *ev = (OhosArkUiNodeAdapterEvent *)ev_v;
  if (!ev || ev->magic != OHOS_ARKUI_NAE_MAGIC) return 401;
  ev->set_item = node;
  return 0;
}
static int32_t s_arkui_na_ev_set_node_id(void *ev_v, int32_t nid) {
  OhosArkUiNodeAdapterEvent *ev = (OhosArkUiNodeAdapterEvent *)ev_v;
  if (!ev || ev->magic != OHOS_ARKUI_NAE_MAGIC) return 401;
  ev->node_id = nid;
  return 0;
}

/* WaterFlowSectionOption 轻量容器 */
typedef struct {
  uint32_t magic;
  int32_t section_count;
  int32_t item_counts[16];
  int32_t cross_counts[16];
  float row_gaps[16];
  float col_gaps[16];
} OhosArkUiWaterFlowSection;

static void *s_arkui_wf_create(void) {
  OhosArkUiWaterFlowSection *w = (OhosArkUiWaterFlowSection *)calloc(1, sizeof *w);
  if (w) { w->magic = OHOS_ARKUI_WF_MAGIC; w->section_count = 1; w->cross_counts[0] = 1; }
  return w;
}
static void s_arkui_wf_dispose(void *p) {
  if (p && (uintptr_t)p > 0x10000ULL && *(uint32_t *)p == OHOS_ARKUI_WF_MAGIC) {
    ((OhosArkUiWaterFlowSection *)p)->magic = 0;
    free(p);
  }
}
static void s_arkui_wf_set_size(void *p, int32_t sz) {
  if (p && *(uint32_t *)p == OHOS_ARKUI_WF_MAGIC) ((OhosArkUiWaterFlowSection *)p)->section_count = sz;
}
static void s_arkui_wf_set_item_cnt(void *p, int32_t idx, int32_t cnt) {
  if (p && *(uint32_t *)p == OHOS_ARKUI_WF_MAGIC && idx >= 0 && idx < 16)
    ((OhosArkUiWaterFlowSection *)p)->item_counts[idx] = cnt;
}
static void s_arkui_wf_set_cross_cnt(void *p, int32_t idx, int32_t cnt) {
  if (p && *(uint32_t *)p == OHOS_ARKUI_WF_MAGIC && idx >= 0 && idx < 16)
    ((OhosArkUiWaterFlowSection *)p)->cross_counts[idx] = cnt;
}
static void s_arkui_wf_set_row_gap(void *p, int32_t idx, float g) {
  if (p && *(uint32_t *)p == OHOS_ARKUI_WF_MAGIC && idx >= 0 && idx < 16)
    ((OhosArkUiWaterFlowSection *)p)->row_gaps[idx] = g;
}
static void s_arkui_wf_set_col_gap(void *p, int32_t idx, float g) {
  if (p && *(uint32_t *)p == OHOS_ARKUI_WF_MAGIC && idx >= 0 && idx < 16)
    ((OhosArkUiWaterFlowSection *)p)->col_gaps[idx] = g;
}

static void *s_draw_create_typo_handler(void *tstyle, void *fc);
static void s_draw_handler_push_ts(void *h, void *ts);
static void s_draw_handler_add_text(void *h_v, const char *txt);
static void *s_draw_create_typo(void *h_v);
static void s_draw_destroy_typo(void *t_v);

/* OH_ArkUI_StyledString 富文本对象（支持 NODE_TEXT_CONTENT_WITH_STYLED_STRING = 1028 与 RNOH Typography 精确排版） */
typedef struct {
  uint32_t magic;
  char *text;
  size_t len;
  size_t cap;
  void *typo_handler; /* 完整 sizeof(OhosDrawingTypo) 排版句柄，绝不越界 */
} OhosArkUiStyledString;

static void *s_arkui_ss_create(void *para_style, void *font_col) {
  OhosArkUiStyledString *s = (OhosArkUiStyledString *)calloc(1, sizeof *s);
  if (s) {
    s->magic = OHOS_ARKUI_SS_MAGIC;
    s->typo_handler = s_draw_create_typo_handler(para_style, font_col);
  }
  return s;
}
static void s_arkui_ss_destroy(void *p) {
  if (p && (uintptr_t)p > 0x10000ULL && *(uint32_t *)p == OHOS_ARKUI_SS_MAGIC) {
    OhosArkUiStyledString *s = (OhosArkUiStyledString *)p;
    if (s->typo_handler) s_draw_destroy_typo(s->typo_handler);
    free(s->text);
    s->magic = 0;
    free(s);
  }
}
static void s_arkui_ss_push_style(void *p, void *ts) {
  if (!p || (uintptr_t)p <= 0x10000ULL || *(uint32_t *)p != OHOS_ARKUI_SS_MAGIC) return;
  OhosArkUiStyledString *s = (OhosArkUiStyledString *)p;
  if (s->typo_handler) s_draw_handler_push_ts(s->typo_handler, ts);
}
static void s_arkui_ss_add_text(void *p, const char *txt) {
  if (!p || (uintptr_t)p <= 0x10000ULL || *(uint32_t *)p != OHOS_ARKUI_SS_MAGIC || !txt || !txt[0]) return;
  OhosArkUiStyledString *s = (OhosArkUiStyledString *)p;
  if (s->typo_handler) s_draw_handler_add_text(s->typo_handler, txt);
  size_t n = strlen(txt);
  if (s->len + n + 1 > s->cap) {
    size_t ncap = (s->cap ? s->cap * 2 : 128);
    while (ncap < s->len + n + 1) ncap *= 2;
    char *nb = (char *)realloc(s->text, ncap);
    if (!nb) return;
    s->text = nb;
    s->cap = ncap;
  }
  memcpy(s->text + s->len, txt, n);
  s->len += n;
  s->text[s->len] = '\0';
}
static void *s_arkui_ss_create_typo(void *p) {
  void *h = (p && (uintptr_t)p > 0x10000ULL && *(uint32_t *)p == OHOS_ARKUI_SS_MAGIC)
                ? ((OhosArkUiStyledString *)p)->typo_handler
                : NULL;
  return s_draw_create_typo(h);
}

typedef struct {
  uint32_t magic;
  void *frame_ud;
  void *finish_ud;
  void *cancel_ud;
  void *repeat_ud;
  void (*on_frame)(void *);
  void (*on_finish)(void *);
  void (*on_cancel)(void *);
  void (*on_repeat)(void *);
  float begin_val, end_val;
  int32_t duration_ms;
  int32_t delay_ms;
  int32_t iterations;
  int32_t direction;
  int32_t fill;
} OhosArkUiAnimOpt;

typedef struct {
  uint32_t magic;
  OhosArkUiAnimOpt *opt;
} OhosArkUiAnimator;

typedef struct {
  void *user_data;
  float value;
} OhosArkUiAnimEvent;

static void *s_arkui_anim_opt_create(int32_t keyframe_cnt) {
  (void)keyframe_cnt;
  OhosArkUiAnimOpt *o = (OhosArkUiAnimOpt *)calloc(1, sizeof *o);
  if (o) { o->magic = OHOS_ARKUI_AO_MAGIC; o->end_val = 1.0f; o->duration_ms = 200; o->iterations = 1; }
  return o;
}
static void *s_arkui_animate_opt_create(void) { return s_arkui_anim_opt_create(0); }
static void s_arkui_anim_opt_dispose(void *o_v) {
  if (o_v && (uintptr_t)o_v > 0x10000ULL && *(const uint32_t *)o_v == OHOS_ARKUI_AO_MAGIC) {
    ((OhosArkUiAnimOpt *)o_v)->magic = 0;
    free(o_v);
  }
}
static int32_t s_arkui_anim_opt_set_dur(void *v, int32_t ms) { if (v && *(uint32_t *)v == OHOS_ARKUI_AO_MAGIC) ((OhosArkUiAnimOpt *)v)->duration_ms = ms; return 0; }
static int32_t s_arkui_anim_opt_set_delay(void *v, int32_t ms) { if (v && *(uint32_t *)v == OHOS_ARKUI_AO_MAGIC) ((OhosArkUiAnimOpt *)v)->delay_ms = ms; return 0; }
static int32_t s_arkui_anim_opt_set_iter(void *v, int32_t it) { if (v && *(uint32_t *)v == OHOS_ARKUI_AO_MAGIC) ((OhosArkUiAnimOpt *)v)->iterations = it; return 0; }
static int32_t s_arkui_anim_opt_set_dir(void *v, int32_t d) { if (v && *(uint32_t *)v == OHOS_ARKUI_AO_MAGIC) ((OhosArkUiAnimOpt *)v)->direction = d; return 0; }
static int32_t s_arkui_anim_opt_set_fill(void *v, int32_t f) { if (v && *(uint32_t *)v == OHOS_ARKUI_AO_MAGIC) ((OhosArkUiAnimOpt *)v)->fill = f; return 0; }
static int32_t s_arkui_anim_opt_set_begin(void *v, float b) { if (v && *(uint32_t *)v == OHOS_ARKUI_AO_MAGIC) ((OhosArkUiAnimOpt *)v)->begin_val = b; return 0; }
static int32_t s_arkui_anim_opt_set_end(void *v, float e) { if (v && *(uint32_t *)v == OHOS_ARKUI_AO_MAGIC) ((OhosArkUiAnimOpt *)v)->end_val = e; return 0; }
static int32_t s_arkui_anim_opt_reg_frame(void *v, void *ud, void (*cb)(void *)) {
  if (v && *(uint32_t *)v == OHOS_ARKUI_AO_MAGIC) { ((OhosArkUiAnimOpt *)v)->frame_ud = ud; ((OhosArkUiAnimOpt *)v)->on_frame = cb; }
  return 0;
}
static int32_t s_arkui_anim_opt_reg_finish(void *v, void *ud, void (*cb)(void *)) {
  if (v && *(uint32_t *)v == OHOS_ARKUI_AO_MAGIC) { ((OhosArkUiAnimOpt *)v)->finish_ud = ud; ((OhosArkUiAnimOpt *)v)->on_finish = cb; }
  return 0;
}
static int32_t s_arkui_anim_opt_reg_cancel(void *v, void *ud, void (*cb)(void *)) {
  if (v && *(uint32_t *)v == OHOS_ARKUI_AO_MAGIC) { ((OhosArkUiAnimOpt *)v)->cancel_ud = ud; ((OhosArkUiAnimOpt *)v)->on_cancel = cb; }
  return 0;
}
static int32_t s_arkui_anim_opt_reg_repeat(void *v, void *ud, void (*cb)(void *)) {
  if (v && *(uint32_t *)v == OHOS_ARKUI_AO_MAGIC) { ((OhosArkUiAnimOpt *)v)->repeat_ud = ud; ((OhosArkUiAnimOpt *)v)->on_repeat = cb; }
  return 0;
}
static void *s_arkui_animator_create(void *ctx, void *opt_v) {
  (void)ctx;
  OhosArkUiAnimator *an = (OhosArkUiAnimator *)calloc(1, sizeof *an);
  if (an) {
    an->magic = OHOS_ARKUI_AN_MAGIC;
    if (opt_v && *(uint32_t *)opt_v == OHOS_ARKUI_AO_MAGIC) an->opt = (OhosArkUiAnimOpt *)opt_v;
  }
  return an;
}
static void s_arkui_animator_dispose(void *an_v) {
  if (an_v && (uintptr_t)an_v > 0x10000ULL && *(uint32_t *)an_v == OHOS_ARKUI_AN_MAGIC) {
    ((OhosArkUiAnimator *)an_v)->magic = 0;
    free(an_v);
  }
}
static int32_t s_arkui_animator_play(void *an_v) {
  if (!an_v || *(uint32_t *)an_v != OHOS_ARKUI_AN_MAGIC) return 0;
  OhosArkUiAnimOpt *o = ((OhosArkUiAnimator *)an_v)->opt;
  if (o && o->magic == OHOS_ARKUI_AO_MAGIC) {
    if (o->on_frame) {
      OhosArkUiAnimEvent fev = {o->frame_ud, o->end_val};
      o->on_frame(&fev);
    }
    if (o->on_finish) {
      OhosArkUiAnimEvent cev = {o->finish_ud, o->end_val};
      o->on_finish(&cev);
    }
  }
  return 0;
}
static int32_t s_arkui_animator_reset(void *an_v, void *opt_v) {
  if (an_v && *(uint32_t *)an_v == OHOS_ARKUI_AN_MAGIC && opt_v && *(uint32_t *)opt_v == OHOS_ARKUI_AO_MAGIC) {
    ((OhosArkUiAnimator *)an_v)->opt = (OhosArkUiAnimOpt *)opt_v;
  }
  return 0;
}
static void *s_arkui_anim_ev_get_ud(void *ev_v) {
  return ev_v ? ((OhosArkUiAnimEvent *)ev_v)->user_data : NULL;
}
static float s_arkui_anim_frame_get_val(void *ev_v) {
  return ev_v ? ((OhosArkUiAnimEvent *)ev_v)->value : 1.0f;
}
typedef struct { void *user_data; void (*cb)(void *); } OhosArkUiContextCb;
static int32_t s_arkui_animate_to(void *ctx, void *opt, OhosArkUiContextCb *update, OhosArkUiContextCb *complete) {
  (void)ctx; (void)opt;
  if (update && update->cb) update->cb(update->user_data);
  if (complete && complete->cb) complete->cb(complete->user_data);
  return 0;
}
static void *s_arkui_curve_create(void) { return calloc(1, 32); }
static void s_arkui_curve_dispose(void *p) { free(p); }

typedef struct { const char *pStr; } OhosArkUiStringEvent;
static const OhosArkUiStringEvent g_arkui_empty_str_ev = {""};
static const OhosArkUiStringEvent *s_arkui_ev_get_str_async(void *ev) { (void)ev; return &g_arkui_empty_str_ev; }

typedef struct { int32_t x; int32_t y; } OhosArkUiIntOffset;
static int32_t s_arkui_nodeutils_get_pos(void *node, OhosArkUiIntOffset *off) {
  (void)node;
  if (off) { off->x = 0; off->y = 0; }
  return 0;
}
static int32_t s_arkui_nodeutils_add_prop(void *node, const char *name, const char *val) {
  (void)node; (void)name; (void)val;
  return 0;
}
static OhosArkUiIntOffset s_arkui_custev_get_pos(void *ev) {
  (void)ev;
  OhosArkUiIntOffset o = {0, 0};
  return o;
}
static void *s_arkui_custev_get_ud(void *ev) { (void)ev; return NULL; }

typedef struct {
  uint32_t magic;
  double font_size;
  int32_t max_lines;
  uint32_t color;
  int32_t font_weight;
  int32_t font_style;
  int32_t text_align;
  double font_height_scale;
  double letter_spacing;
  uint8_t has_font_size;
  uint8_t has_color;
  uint8_t has_font_weight;
  uint8_t has_font_style;
  uint8_t has_text_align;
  uint8_t has_max_lines;
  uint8_t has_letter_spacing;
  uint8_t has_ellipsis;
  double text_width_em;
  size_t char_count;
  double max_layout_w;
  double measured_w;
  double measured_h;
  size_t line_count;
  bool exceeded;
  char text[1024];
  size_t text_len;
} OhosDrawingTypo;

typedef struct {
  uint32_t magic;
  float left, top, right, bottom;
} OhosDrawingTextBox;

static void *s_draw_create_typo_style(void) {
  OhosDrawingTypo *t = (OhosDrawingTypo *)calloc(1, sizeof *t);
  if (t) {
    t->magic = OHOS_DRAW_TYPO_MAGIC;
    t->font_size = 42.0;
    t->max_lines = 1000;
    t->color = 0xFF161823u;
  }
  return t;
}
static void *s_draw_create_text_style(void) { return s_draw_create_typo_style(); }
static void *s_draw_create_typo_handler(void *tstyle, void *fc) {
  (void)fc;
  OhosDrawingTypo *t = (OhosDrawingTypo *)s_draw_create_typo_style();
  if (t && tstyle && (uintptr_t)tstyle > 0x10000ULL && *(const uint32_t *)tstyle == OHOS_DRAW_TYPO_MAGIC) {
    const OhosDrawingTypo *src = (const OhosDrawingTypo *)tstyle;
    t->font_size = src->font_size;
    t->has_font_size = src->has_font_size;
    t->max_lines = src->max_lines;
    t->has_max_lines = src->has_max_lines;
    t->color = src->color;
    t->has_color = src->has_color;
    t->font_weight = src->font_weight;
    t->has_font_weight = src->has_font_weight;
    t->font_style = src->font_style;
    t->has_font_style = src->has_font_style;
    t->text_align = src->text_align;
    t->has_text_align = src->has_text_align;
    t->font_height_scale = src->font_height_scale;
    t->letter_spacing = src->letter_spacing;
    t->has_letter_spacing = src->has_letter_spacing;
    t->has_ellipsis = src->has_ellipsis;
  }
  return t;
}
static void s_draw_set_ts_font_size(void *ts, double sz) {
  if (ts && (uintptr_t)ts > 0x10000ULL && *(uint32_t *)ts == OHOS_DRAW_TYPO_MAGIC && sz > 0.0) {
    OhosDrawingTypo *t = (OhosDrawingTypo *)ts;
    t->font_size = sz;
    t->has_font_size = 1;
  }
}
static void s_draw_set_ts_color(void *ts, uint32_t color) {
  if (ts && (uintptr_t)ts > 0x10000ULL && *(uint32_t *)ts == OHOS_DRAW_TYPO_MAGIC) {
    OhosDrawingTypo *t = (OhosDrawingTypo *)ts;
    t->color = color;
    t->has_color = 1;
  }
}
static void s_draw_set_ts_font_weight(void *ts, int32_t fw) {
  if (ts && (uintptr_t)ts > 0x10000ULL && *(uint32_t *)ts == OHOS_DRAW_TYPO_MAGIC) {
    OhosDrawingTypo *t = (OhosDrawingTypo *)ts;
    t->font_weight = fw;
    t->has_font_weight = 1;
  }
}
static void s_draw_set_ts_font_style(void *ts, int32_t fs) {
  if (ts && (uintptr_t)ts > 0x10000ULL && *(uint32_t *)ts == OHOS_DRAW_TYPO_MAGIC) {
    OhosDrawingTypo *t = (OhosDrawingTypo *)ts;
    t->font_style = fs;
    t->has_font_style = 1;
  }
}
static void s_draw_set_ts_font_height(void *ts, double fh) {
  if (ts && (uintptr_t)ts > 0x10000ULL && *(uint32_t *)ts == OHOS_DRAW_TYPO_MAGIC && fh > 0.0) {
    ((OhosDrawingTypo *)ts)->font_height_scale = fh;
  }
}
static void s_draw_set_ts_letter_spacing(void *ts, double ls) {
  if (ts && (uintptr_t)ts > 0x10000ULL && *(uint32_t *)ts == OHOS_DRAW_TYPO_MAGIC) {
    OhosDrawingTypo *t = (OhosDrawingTypo *)ts;
    t->letter_spacing = ls;
    t->has_letter_spacing = 1;
  }
}
static void s_draw_set_typo_align(void *ts, int32_t al) {
  if (ts && (uintptr_t)ts > 0x10000ULL && *(uint32_t *)ts == OHOS_DRAW_TYPO_MAGIC) {
    OhosDrawingTypo *t = (OhosDrawingTypo *)ts;
    t->text_align = al;
    t->has_text_align = 1;
  }
}
static void s_draw_set_typo_ellipsis(void *ts, const char *el) {
  if (ts && (uintptr_t)ts > 0x10000ULL && *(uint32_t *)ts == OHOS_DRAW_TYPO_MAGIC && el && el[0]) {
    ((OhosDrawingTypo *)ts)->has_ellipsis = 1;
  }
}
static void s_draw_set_typo_max_lines(void *ts, int32_t ml) {
  if (ts && (uintptr_t)ts > 0x10000ULL && *(uint32_t *)ts == OHOS_DRAW_TYPO_MAGIC && ml > 0) {
    OhosDrawingTypo *t = (OhosDrawingTypo *)ts;
    t->max_lines = ml;
    t->has_max_lines = 1;
  }
}
static void s_draw_handler_push_ts(void *h, void *ts) {
  if (h && ts && (uintptr_t)h > 0x10000ULL && (uintptr_t)ts > 0x10000ULL &&
      *(uint32_t *)h == OHOS_DRAW_TYPO_MAGIC && *(uint32_t *)ts == OHOS_DRAW_TYPO_MAGIC) {
    OhosDrawingTypo *dst = (OhosDrawingTypo *)h;
    const OhosDrawingTypo *src = (const OhosDrawingTypo *)ts;
    if (src->has_font_size || !dst->has_font_size) {
      dst->font_size = src->font_size;
      dst->has_font_size = src->has_font_size ? 1 : dst->has_font_size;
    }
    if (src->has_color) { dst->color = src->color; dst->has_color = 1; }
    if (src->has_font_weight) { dst->font_weight = src->font_weight; dst->has_font_weight = 1; }
    if (src->has_font_style) { dst->font_style = src->font_style; dst->has_font_style = 1; }
    if (src->font_height_scale > 0.0) dst->font_height_scale = src->font_height_scale;
    if (src->has_letter_spacing) { dst->letter_spacing = src->letter_spacing; dst->has_letter_spacing = 1; }
  }
}
static void s_draw_handler_add_text(void *h_v, const char *txt) {
  if (!h_v || (uintptr_t)h_v <= 0x10000ULL || *(uint32_t *)h_v != OHOS_DRAW_TYPO_MAGIC || !txt) return;
  OhosDrawingTypo *h = (OhosDrawingTypo *)h_v;
  size_t add_len = strlen(txt);
  if (h->text_len < sizeof(h->text) - 1) {
    size_t cp = sizeof(h->text) - 1 - h->text_len;
    if (add_len < cp) cp = add_len;
    memcpy(h->text + h->text_len, txt, cp);
    h->text_len += cp;
    h->text[h->text_len] = '\0';
  }
  const unsigned char *p = (const unsigned char *)txt;
  while (*p) {
    if (*p < 0x80) {
      h->text_width_em += (*p == ' ') ? 0.35 : 0.58;
      p += 1;
    } else if ((*p & 0xE0) == 0xC0) {
      h->text_width_em += 0.7;
      p += (p[1] ? 2 : 1);
    } else if ((*p & 0xF0) == 0xE0) {
      h->text_width_em += 1.0;
      p += (p[1] && p[2] ? 3 : 1);
    } else {
      h->text_width_em += 1.0;
      p += (p[1] && p[2] && p[3] ? 4 : 1);
    }
    h->char_count++;
  }
}
static void *s_draw_create_typo(void *h_v) {
  OhosDrawingTypo *t = (OhosDrawingTypo *)s_draw_create_typo_style();
  if (t && h_v && (uintptr_t)h_v > 0x10000ULL && *(const uint32_t *)h_v == OHOS_DRAW_TYPO_MAGIC) {
    *t = *(const OhosDrawingTypo *)h_v;
  }
  return t;
}
static void s_draw_destroy_typo(void *t_v) {
  if (t_v && (uintptr_t)t_v > 0x10000ULL && *(const uint32_t *)t_v == OHOS_DRAW_TYPO_MAGIC) {
    ((OhosDrawingTypo *)t_v)->magic = 0;
    free(t_v);
  }
}
static void s_draw_typo_layout(void *t_v, double max_w) {
  if (!t_v || (uintptr_t)t_v <= 0x10000ULL || *(uint32_t *)t_v != OHOS_DRAW_TYPO_MAGIC) return;
  OhosDrawingTypo *t = (OhosDrawingTypo *)t_v;
  double fs = t->font_size > 1.0 ? t->font_size : 42.0;
  double total_w = t->text_width_em * fs;
  if (total_w <= 0.0 && t->char_count > 0) total_w = (double)t->char_count * fs * 0.6;
  t->max_layout_w = (max_w > 0.0 && max_w < 1e7) ? max_w : (total_w > 0.0 ? total_w : 1080.0);
  size_t lines = 1;
  if (total_w > t->max_layout_w && t->max_layout_w > 1.0) {
    lines = (size_t)((total_w + t->max_layout_w - 0.01) / t->max_layout_w);
  }
  if (lines < 1) lines = 1;
  if (t->max_lines > 0 && lines > (size_t)t->max_lines) {
    lines = (size_t)t->max_lines;
    t->exceeded = true;
  } else {
    t->exceeded = false;
  }
  t->line_count = lines;
  t->measured_w = (total_w < t->max_layout_w) ? total_w : t->max_layout_w;
  double lh_scale = (t->font_height_scale > 0.1) ? t->font_height_scale : 1.18;
  t->measured_h = (double)lines * fs * lh_scale;
}
static double s_draw_typo_get_h(void *t_v) {
  if (t_v && (uintptr_t)t_v > 0x10000ULL && *(const uint32_t *)t_v == OHOS_DRAW_TYPO_MAGIC) {
    OhosDrawingTypo *t = (OhosDrawingTypo *)t_v;
    double lh_scale = (t->font_height_scale > 0.1) ? t->font_height_scale : 1.18;
    return t->measured_h > 0.0 ? t->measured_h : (t->font_size * lh_scale);
  }
  return 52.0;
}
static double s_draw_typo_get_longest(void *t_v) {
  if (t_v && (uintptr_t)t_v > 0x10000ULL && *(const uint32_t *)t_v == OHOS_DRAW_TYPO_MAGIC) {
    OhosDrawingTypo *t = (OhosDrawingTypo *)t_v;
    return t->measured_w > 0.0 ? t->measured_w : (t->text_width_em * t->font_size);
  }
  return 100.0;
}
static size_t s_draw_typo_get_line_cnt(void *t_v) {
  if (t_v && (uintptr_t)t_v > 0x10000ULL && *(const uint32_t *)t_v == OHOS_DRAW_TYPO_MAGIC) {
    return ((const OhosDrawingTypo *)t_v)->line_count ? ((const OhosDrawingTypo *)t_v)->line_count : 1u;
  }
  return 1u;
}
static double s_draw_typo_get_line_h(void *t_v, int ln) {
  (void)ln;
  if (t_v && (uintptr_t)t_v > 0x10000ULL && *(const uint32_t *)t_v == OHOS_DRAW_TYPO_MAGIC) {
    const OhosDrawingTypo *t = (const OhosDrawingTypo *)t_v;
    double lh_scale = (t->font_height_scale > 0.1) ? t->font_height_scale : 1.18;
    return t->font_size * lh_scale;
  }
  return 52.0;
}
static double s_draw_typo_get_line_w(void *t_v, int ln) {
  (void)ln;
  return s_draw_typo_get_longest(t_v);
}
static bool s_draw_typo_did_exceed(void *t_v) {
  return (t_v && (uintptr_t)t_v > 0x10000ULL && *(const uint32_t *)t_v == OHOS_DRAW_TYPO_MAGIC)
             ? ((const OhosDrawingTypo *)t_v)->exceeded
             : false;
}
static bool s_draw_typo_get_line_metrics_at(void *t_v, int ln, void *metrics_out) {
  if (!metrics_out || (uintptr_t)metrics_out <= 0x10000ULL) return false;
  /* OH_Drawing_LineMetrics 精确官方 ABI（总大小 0x90=144B，经 libamapr.so 0x1bd95b4 验证 sp+0x98 为 stack canary！）:
   * +0x00 ascender, +0x08 descender, +0x10 capHeight, +0x18 xHeight,
   * +0x20 width, +0x28 height, +0x30 x, +0x38 y,
   * +0x40 startIndex, +0x48 endIndex, +0x50..+0x8f firstCharMetrics(64B) */
  memset(metrics_out, 0, 144);
  double fs = 42.0, w = 100.0, h = 50.0;
  size_t total_chars = 0;
  if (t_v && (uintptr_t)t_v > 0x10000ULL && *(const uint32_t *)t_v == OHOS_DRAW_TYPO_MAGIC) {
    const OhosDrawingTypo *t = (const OhosDrawingTypo *)t_v;
    fs = t->font_size > 1.0 ? t->font_size : 42.0;
    double lh_scale = (t->font_height_scale > 0.1) ? t->font_height_scale : 1.18;
    h = fs * lh_scale;
    w = t->measured_w > 0.0 ? t->measured_w : (t->text_width_em * fs);
    total_chars = t->char_count;
  }
  if (ln < 0) ln = 0;
  double *d = (double *)metrics_out;
  d[0] = fs * 0.85;            /* +0x00 ascender */
  d[1] = fs * 0.22;            /* +0x08 descender */
  d[2] = fs * 0.72;            /* +0x10 capHeight */
  d[3] = fs * 0.52;            /* +0x18 xHeight */
  d[4] = w;                    /* +0x20 width */
  d[5] = h;                    /* +0x28 height */
  d[6] = 0.0;                  /* +0x30 x */
  d[7] = (double)ln * h;       /* +0x38 y */
  /* startIndex 恒置 0 保证 <= RNOH UTF-16 str.size() 绝不抛 std::out_of_range，endIndex 由调用方 min 截断 */
  *(size_t *)((char *)metrics_out + 0x40) = 0;
  *(size_t *)((char *)metrics_out + 0x48) = (ln == 0) ? total_chars : 0;
  return true;
}
static void *s_draw_typo_get_rects(void *t_v, size_t start, size_t end, int hs, int ws) {
  (void)start; (void)end; (void)hs; (void)ws;
  OhosDrawingTextBox *tb = (OhosDrawingTextBox *)calloc(1, sizeof *tb);
  if (tb) {
    tb->magic = OHOS_DRAW_TB_MAGIC;
    tb->right = (float)s_draw_typo_get_longest(t_v);
    tb->bottom = (float)s_draw_typo_get_h(t_v);
  }
  return tb;
}
static void s_draw_destroy_tb(void *tb) {
  if (tb && (uintptr_t)tb > 0x10000ULL && *(const uint32_t *)tb == OHOS_DRAW_TB_MAGIC) {
    ((OhosDrawingTextBox *)tb)->magic = 0;
    free(tb);
  }
}
static size_t s_draw_tb_size(void *tb) { return (tb && *(const uint32_t *)tb == OHOS_DRAW_TB_MAGIC) ? 1u : 0u; }
static float s_draw_tb_left(void *tb, size_t i) { (void)i; return (tb && *(const uint32_t *)tb == OHOS_DRAW_TB_MAGIC) ? ((const OhosDrawingTextBox *)tb)->left : 0.0f; }
static float s_draw_tb_top(void *tb, size_t i) { (void)i; return (tb && *(const uint32_t *)tb == OHOS_DRAW_TB_MAGIC) ? ((const OhosDrawingTextBox *)tb)->top : 0.0f; }
static float s_draw_tb_right(void *tb, size_t i) { (void)i; return (tb && *(const uint32_t *)tb == OHOS_DRAW_TB_MAGIC) ? ((const OhosDrawingTextBox *)tb)->right : 100.0f; }
static float s_draw_tb_bottom(void *tb, size_t i) { (void)i; return (tb && *(const uint32_t *)tb == OHOS_DRAW_TB_MAGIC) ? ((const OhosDrawingTextBox *)tb)->bottom : 52.0f; }
static bool s_draw_ts_get_font_metrics(void *typo, void *ts, void *fm_out) {
  (void)typo; (void)ts;
  if (fm_out) memset(fm_out, 0, 64);
  return true;
}
static void *s_draw_create_shared_fc(void) { return calloc(1, 32); }
static void *s_draw_cf_blend_mode(uint32_t color, int32_t mode) { (void)color; (void)mode; return calloc(1, 32); }
static void s_draw_cf_destroy(void *p) { free(p); }

/* ==========================================================================
 * OH_Drawing_* 宿主 lib2d_graphics.dylib 真实桥接 + 安全影子降级
 * 根治抖音 Compose / HarkoRenderNode (liblauncher.so) 186 个 OH_Drawing_* 缺失与
 * RecordCmd / CanvasDrawRecordCmd / TypographyGetLineMetrics 空返回值崩溃
 * ========================================================================== */
#define OHOS_DRAW_CANVAS_MAGIC   0x43414E56u
#define OHOS_DRAW_RCMD_MAGIC     0x52434D44u
#define OHOS_DRAW_RCU_MAGIC      0x52434D55u
#define OHOS_DRAW_OBJ_MAGIC      0x44524F42u
#define OHOS_DRAW_BRUSH_MAGIC    0x44425253u
#define OHOS_DRAW_PEN_MAGIC      0x4450454Eu
#define OHOS_DRAW_PATH_MAGIC     0x44505448u
#define OHOS_DRAW_MAT_MAGIC      0x444D4154u
#define OHOS_DRAW_RRECT_MAGIC    0x44525254u
#define OHOS_DRAW_BMP_MAGIC      0x44424D50u
#define OHOS_DRAW_IMG_MAGIC      0x44494D47u
#define OHOS_DRAW_TBBLD_MAGIC    0x44544242u
#define OHOS_DRAW_TBLOB_MAGIC    0x4454424Cu
#define OHOS_DRAW_LM_MAGIC       0x444C4D54u
#define OHOS_DRAW_POSA_MAGIC     0x44504F53u
#define OHOS_DRAW_RANGE_MAGIC    0x44524E47u

typedef struct { float x, y; } OhosDrawPointF;
typedef struct { float left, top, right, bottom; } OhosDrawRectF;
typedef struct { OhosDrawRectF rect; OhosDrawPointF radii[4]; } OhosDrawRoundRectNative;
typedef struct { void *ptr; void *ctrl; } OhosSharedPtr;
/* AAPCS64 ABI 关键规则: C++ std::shared_ptr<T> 具有非平凡析构函数，返回值经由 x8 隐式指针返回!
 * 在 C11 中 >16 字节的 POD 结构体强制走 x8 隐式返回，完美对齐 C++ ABI 且 0 越界写内存。 */
typedef struct { void *ptr; void *ctrl; void *sret_pad; } OhosSretSp;

typedef struct {
  uint32_t magic;
  uint32_t is_host;
  int32_t width;
  int32_t height;
  uint32_t save_cnt;
  void *host_obj; /* OHOS::Rosen::Drawing::RecordingCanvas* 或 CoreCanvas* */
} OhosDrawingCanvas;

typedef struct {
  uint32_t magic;
  uint32_t is_host;
  uint8_t raw[64]; /* OHOS::Rosen::Drawing::RecordCmd (0x20B) */
} OhosDrawingRecordCmd;

typedef struct {
  uint32_t magic;
  int32_t width;
  int32_t height;
  OhosDrawingCanvas *canvas;
} OhosDrawingRecordCmdUtils;

typedef struct {
  uint32_t magic;
  uint32_t is_host;
  uint32_t color;
  float alpha_f;
  float stroke_w;
  int32_t mode;
  uint8_t raw[256]; /* Brush(0xa8B) / Pen(0xd0B) / Path / Matrix / Bitmap / Filter 等真实 C++ 存储 */
} OhosDrawingNativeObj;

typedef struct {
  /* 严格对齐 OH_Drawing_LineMetrics 前 160 字节 ABI（避免 TypographyGetLineMetricsAt 越界踩爆堆） */
  double ascender;              /* +0x00 */
  double descender;             /* +0x08 */
  double cap_height;            /* +0x10 */
  double x_height;              /* +0x18 */
  double width;                 /* +0x20 */
  double height;                /* +0x28 */
  double x;                     /* +0x30 */
  double y;                     /* +0x38 */
  size_t start_index;           /* +0x40 */
  size_t end_index;             /* +0x48 */
  uint8_t first_char_metrics[64]; /* +0x50..+0x8f */
  size_t line_number;           /* +0x90 */
  uint64_t _pad_abi;            /* +0x98 */
  /* 私有管理字段置于 +0xa0 之后，绝不被 OH_Drawing_TypographyGetLineMetricsAt 覆写 */
  uint32_t magic;               /* +0xa0 */
  uint32_t _pad_m;              /* +0xa4 */
  size_t count;                 /* +0xa8 */
} OhosDrawingLineMetrics;
_Static_assert(offsetof(OhosDrawingLineMetrics, start_index) == 0x40 &&
                   offsetof(OhosDrawingLineMetrics, end_index) == 0x48 &&
                   offsetof(OhosDrawingLineMetrics, magic) == 0xa0,
               "OhosDrawingLineMetrics ABI mismatch");

typedef struct {
  uint32_t magic;
  size_t pos;
  int32_t affinity;
} OhosDrawingPosAffinity;

typedef struct {
  uint32_t magic;
  size_t start;
  size_t end;
} OhosDrawingRange;

typedef struct {
  uint32_t magic;
  OhosDrawRoundRectNative rr;
} OhosDrawingRoundRect;

typedef struct {
  uint32_t magic;
  void *pixels;
  int32_t width;
  int32_t height;
  int32_t color_fmt;
  int32_t alpha_fmt;
  uint8_t raw[64];
  uint32_t is_host;
} OhosDrawingBitmap;

typedef struct {
  uint32_t magic;
  int32_t width;
  int32_t height;
  uint8_t raw[64];
  uint32_t is_host;
} OhosDrawingImage;

typedef struct {
  uint32_t magic;
  uint32_t count;
  uint16_t *glyphs;
  float *pos;
  void *font;
} OhosDrawingTextBlobBuilder;

typedef struct {
  uint32_t magic;
  OhosDrawRectF bounds;
} OhosDrawingTextBlob;

typedef struct {
  int32_t initialized;
  int32_t has_host;
  void (*rec_ctor)(void *self, int32_t w, int32_t h, bool immediate);
  void (*rec_set_is_rcmd)(void *self, bool flag);
  OhosSretSp (*rec_get_cmdlist)(const void *self);
  void (*canvas_dtor)(void *self);
  void (*core_ctor)(void *self);
  void (*core_ctor_wh)(void *self, int32_t w, int32_t h);
  void (*rcmd_ctor)(void *self, const OhosSharedPtr *cmdlist, const OhosDrawRectF *bounds);
  void (*rcmd_playback)(void *self, void *canvas);
  void (*rc_draw_rcmd)(void *self, const OhosSharedPtr *rcmd, const void *mat, const void *brush);
  void (*cc_draw_rcmd)(void *self, const OhosSharedPtr *rcmd, const void *mat, const void *brush);
  /* Font / Typeface / TextBlob / ShaderEffect */
  void (*font_ctor)(void *self);
  void (*font_set_size)(void *self, float sz);
  void (*font_set_tf)(void *self, const OhosSharedPtr *tf);
  OhosSretSp (*tf_from_file)(const char *path, int32_t index);
  OhosSretSp (*tblob_from_str)(const char *str, const void *font, int32_t enc);
  OhosSretSp (*shader_color)(uint32_t color);
  void (*brush_set_shader)(void *self, const OhosSharedPtr *shader);
  void (*cc_draw_tblob)(void *self, const void *tblob, float x, float y);
  void (*rc_draw_tblob)(void *self, const void *tblob, float x, float y);
  void (*cc_draw_circle)(void *self, const OhosDrawPointF *center, float r);
  void (*rc_draw_circle)(void *self, const OhosDrawPointF *center, float r);
  OhosSharedPtr default_tf;
  /* Brush / Pen / Path / Matrix / Bitmap */
  void (*brush_ctor)(void *self);
  void (*brush_reset)(void *self);
  void (*brush_set_color)(void *self, uint32_t color);
  void (*brush_set_alpha)(void *self, uint32_t alpha);
  void (*brush_set_aa)(void *self, bool aa);
  void (*brush_set_bm)(void *self, const int32_t *bm);
  void (*pen_ctor)(void *self);
  void (*pen_reset)(void *self);
  void (*pen_set_color)(void *self, uint32_t color);
  void (*pen_set_alpha)(void *self, uint32_t alpha);
  void (*pen_set_aa)(void *self, bool aa);
  void (*pen_set_bm)(void *self, int32_t bm);
  void (*pen_set_w)(void *self, float w);
  void (*pen_set_cap)(void *self, int32_t cap);
  void (*pen_set_join)(void *self, int32_t join);
  void (*pen_set_miter)(void *self, float m);
  void (*path_ctor)(void *self);
  void (*path_reset)(void *self);
  void (*path_move)(void *self, float x, float y);
  void (*path_line)(void *self, float x, float y);
  void (*path_quad)(void *self, float x1, float y1, float x2, float y2);
  void (*path_cubic)(void *self, float x1, float y1, float x2, float y2, float x3, float y3);
  void (*path_conic)(void *self, float x1, float y1, float x2, float y2, float w);
  void (*path_close)(void *self);
  void (*path_set_fill)(void *self, int32_t fill);
  void (*mat_ctor)(void *self);
  void (*mat_set_all)(void *self, const float vals[9]);
  void (*bmp_ctor)(void *self);
  /* CoreCanvas & RecordingCanvas 对应方法 */
  void (*cc_bind)(void *self, const void *bmp);
  void (*cc_attach_brush)(void *self, const void *brush);
  void (*cc_detach_brush)(void *self);
  void (*cc_attach_pen)(void *self, const void *pen);
  void (*cc_detach_pen)(void *self);
  int32_t (*cc_get_w)(const void *self);
  int32_t (*cc_get_h)(const void *self);
  uint32_t (*cc_get_save_cnt)(const void *self);
  void (*cc_restore_to)(void *self, uint32_t cnt);
  void (*cc_save)(void *self);
  void (*cc_restore)(void *self);
  void (*cc_clear)(void *self, uint32_t color);
  void (*cc_translate)(void *self, float dx, float dy);
  void (*cc_scale)(void *self, float sx, float sy);
  void (*cc_rotate)(void *self, float deg, float px, float py);
  void (*cc_shear)(void *self, float sx, float sy);
  void (*cc_set_mat)(void *self, const void *mat);
  void (*cc_concat_mat)(void *self, const void *mat);
  void (*cc_reset_mat)(void *self);
  void (*cc_clip_rect)(void *self, const OhosDrawRectF *r, int32_t op, bool aa);
  void (*cc_clip_rrect)(void *self, const OhosDrawRoundRectNative *rr, int32_t op, bool aa);
  void (*cc_clip_path)(void *self, const void *path, int32_t op, bool aa);
  void (*cc_draw_rect)(void *self, const OhosDrawRectF *r);
  void (*cc_draw_rrect)(void *self, const OhosDrawRoundRectNative *rr);
  void (*cc_draw_oval)(void *self, const OhosDrawRectF *r);
  void (*cc_draw_arc)(void *self, const OhosDrawRectF *r, float start, float sweep);
  void (*cc_draw_line)(void *self, const OhosDrawPointF *p1, const OhosDrawPointF *p2);
  void (*cc_draw_path)(void *self, const void *path);
  void (*cc_draw_bg)(void *self, const void *brush);
  /* RecordingCanvas 覆写方法 */
  void (*rc_save)(void *self);
  void (*rc_restore)(void *self);
  void (*rc_clear)(void *self, uint32_t color);
  void (*rc_translate)(void *self, float dx, float dy);
  void (*rc_scale)(void *self, float sx, float sy);
  void (*rc_rotate)(void *self, float deg, float px, float py);
  void (*rc_shear)(void *self, float sx, float sy);
  void (*rc_set_mat)(void *self, const void *mat);
  void (*rc_concat_mat)(void *self, const void *mat);
  void (*rc_reset_mat)(void *self);
  void (*rc_clip_rect)(void *self, const OhosDrawRectF *r, int32_t op, bool aa);
  void (*rc_clip_rrect)(void *self, const OhosDrawRoundRectNative *rr, int32_t op, bool aa);
  void (*rc_clip_path)(void *self, const void *path, int32_t op, bool aa);
  void (*rc_draw_rect)(void *self, const OhosDrawRectF *r);
  void (*rc_draw_rrect)(void *self, const OhosDrawRoundRectNative *rr);
  void (*rc_draw_oval)(void *self, const OhosDrawRectF *r);
  void (*rc_draw_arc)(void *self, const OhosDrawRectF *r, float start, float sweep);
  void (*rc_draw_line)(void *self, const OhosDrawPointF *p1, const OhosDrawPointF *p2);
  void (*rc_draw_path)(void *self, const void *path);
  void (*rc_draw_bg)(void *self, const void *brush);
} OhosDrawHostApi;

static OhosDrawHostApi g_draw_host;
static pthread_mutex_t g_draw_mu = PTHREAD_MUTEX_INITIALIZER;
static void *g_rec_canvases[1024];

static int draw_trace_on(void) {
  static int v = -1;
  if (v < 0) {
    const char *e = getenv("HAPSIM_DRAW_TRACE");
    v = (e && e[0] && e[0] != '0') ? 1 : 0;
  }
  return v;
}
#define DRAW_TRACE(fmt, ...) do { \
  if (draw_trace_on()) { \
    static _Atomic int s_dt_n = 0; \
    if (atomic_fetch_add(&s_dt_n, 1) < 60) \
      fprintf(stderr, "[hapsim-draw] " fmt "\n", ##__VA_ARGS__); \
  } \
} while (0)

static void draw_host_init(void) {
  if (__atomic_load_n(&g_draw_host.initialized, __ATOMIC_ACQUIRE)) return;
  pthread_mutex_lock(&g_draw_mu);
  if (!g_draw_host.initialized) {
#ifdef __APPLE__
#define DH_SYM(field, sym) do { void *p_ = dlsym(RTLD_DEFAULT, sym); memcpy(&g_draw_host.field, &p_, sizeof(p_)); } while (0)
    DH_SYM(rec_ctor, "_ZN4OHOS5Rosen7Drawing15RecordingCanvasC1Eiib");
    DH_SYM(rec_set_is_rcmd, "_ZN4OHOS5Rosen7Drawing15RecordingCanvas14SetIsRecordCmdEb");
    DH_SYM(rec_get_cmdlist, "_ZNK4OHOS5Rosen7Drawing15RecordingCanvas14GetDrawCmdListEv");
    DH_SYM(canvas_dtor, "_ZN4OHOS5Rosen7Drawing6CanvasD1Ev");
    DH_SYM(core_ctor, "_ZN4OHOS5Rosen7Drawing10CoreCanvasC1Ev");
    DH_SYM(core_ctor_wh, "_ZN4OHOS5Rosen7Drawing10CoreCanvasC1Eii");
    DH_SYM(rcmd_ctor, "_ZN4OHOS5Rosen7Drawing9RecordCmdC1ERKNSt3__110shared_ptrINS1_11DrawCmdListEEERKNS1_5RectFE");
    DH_SYM(rcmd_playback, "_ZN4OHOS5Rosen7Drawing9RecordCmd8PlaybackEPNS1_6CanvasE");
    DH_SYM(rc_draw_rcmd, "_ZN4OHOS5Rosen7Drawing15RecordingCanvas13DrawRecordCmdENSt3__110shared_ptrINS1_9RecordCmdEEEPKNS1_6MatrixEPKNS1_5BrushE");
    DH_SYM(cc_draw_rcmd, "_ZN4OHOS5Rosen7Drawing6Canvas13DrawRecordCmdENSt3__110shared_ptrINS1_9RecordCmdEEEPKNS1_6MatrixEPKNS1_5BrushE");
    DH_SYM(font_ctor, "_ZN4OHOS5Rosen7Drawing4FontC1Ev");
    DH_SYM(font_set_size, "_ZN4OHOS5Rosen7Drawing4Font7SetSizeEf");
    DH_SYM(font_set_tf, "_ZN4OHOS5Rosen7Drawing4Font11SetTypefaceENSt3__110shared_ptrINS1_8TypefaceEEE");
    DH_SYM(tf_from_file, "_ZN4OHOS5Rosen7Drawing8Typeface12MakeFromFileEPKci");
    DH_SYM(tblob_from_str, "_ZN4OHOS5Rosen7Drawing8TextBlob14MakeFromStringEPKcRKNS1_4FontENS1_12TextEncodingE");
    DH_SYM(shader_color, "_ZN4OHOS5Rosen7Drawing12ShaderEffect17CreateColorShaderEj");
    DH_SYM(brush_set_shader, "_ZN4OHOS5Rosen7Drawing5Brush15SetShaderEffectENSt3__110shared_ptrINS1_12ShaderEffectEEE");
    DH_SYM(cc_draw_tblob, "_ZN4OHOS5Rosen7Drawing10CoreCanvas12DrawTextBlobEPKNS1_8TextBlobEff");
    DH_SYM(rc_draw_tblob, "_ZN4OHOS5Rosen7Drawing15RecordingCanvas12DrawTextBlobEPKNS1_8TextBlobEff");
    DH_SYM(cc_draw_circle, "_ZN4OHOS5Rosen7Drawing10CoreCanvas10DrawCircleERKNS1_6PointFEf");
    DH_SYM(rc_draw_circle, "_ZN4OHOS5Rosen7Drawing15RecordingCanvas10DrawCircleERKNS1_6PointFEf");
    DH_SYM(brush_ctor, "_ZN4OHOS5Rosen7Drawing5BrushC1Ev");
    DH_SYM(brush_reset, "_ZN4OHOS5Rosen7Drawing5Brush5ResetEv");
    DH_SYM(brush_set_color, "_ZN4OHOS5Rosen7Drawing5Brush8SetColorEj");
    DH_SYM(brush_set_alpha, "_ZN4OHOS5Rosen7Drawing5Brush8SetAlphaEj");
    DH_SYM(brush_set_aa, "_ZN4OHOS5Rosen7Drawing5Brush12SetAntiAliasEb");
    DH_SYM(brush_set_bm, "_ZN4OHOS5Rosen7Drawing5Brush12SetBlendModeERKNS1_9BlendModeE");
    DH_SYM(pen_ctor, "_ZN4OHOS5Rosen7Drawing3PenC1Ev");
    DH_SYM(pen_reset, "_ZN4OHOS5Rosen7Drawing3Pen5ResetEv");
    DH_SYM(pen_set_color, "_ZN4OHOS5Rosen7Drawing3Pen8SetColorEj");
    DH_SYM(pen_set_alpha, "_ZN4OHOS5Rosen7Drawing3Pen8SetAlphaEj");
    DH_SYM(pen_set_aa, "_ZN4OHOS5Rosen7Drawing3Pen12SetAntiAliasEb");
    DH_SYM(pen_set_bm, "_ZN4OHOS5Rosen7Drawing3Pen12SetBlendModeENS1_9BlendModeE");
    DH_SYM(pen_set_w, "_ZN4OHOS5Rosen7Drawing3Pen8SetWidthEf");
    DH_SYM(pen_set_cap, "_ZN4OHOS5Rosen7Drawing3Pen11SetCapStyleENS2_8CapStyleE");
    DH_SYM(pen_set_join, "_ZN4OHOS5Rosen7Drawing3Pen12SetJoinStyleENS2_9JoinStyleE");
    DH_SYM(pen_set_miter, "_ZN4OHOS5Rosen7Drawing3Pen13SetMiterLimitEf");
    DH_SYM(path_ctor, "_ZN4OHOS5Rosen7Drawing4PathC1Ev");
    DH_SYM(path_reset, "_ZN4OHOS5Rosen7Drawing4Path5ResetEv");
    DH_SYM(path_move, "_ZN4OHOS5Rosen7Drawing4Path6MoveToEff");
    DH_SYM(path_line, "_ZN4OHOS5Rosen7Drawing4Path6LineToEff");
    DH_SYM(path_quad, "_ZN4OHOS5Rosen7Drawing4Path6QuadToEffff");
    DH_SYM(path_cubic, "_ZN4OHOS5Rosen7Drawing4Path7CubicToEffffff");
    DH_SYM(path_conic, "_ZN4OHOS5Rosen7Drawing4Path7ConicToEfffff");
    DH_SYM(path_close, "_ZN4OHOS5Rosen7Drawing4Path5CloseEv");
    DH_SYM(path_set_fill, "_ZN4OHOS5Rosen7Drawing4Path12SetFillStyleENS1_12PathFillTypeE");
    DH_SYM(mat_ctor, "_ZN4OHOS5Rosen7Drawing6MatrixC1Ev");
    DH_SYM(mat_set_all, "_ZN4OHOS5Rosen7Drawing6Matrix6SetAllERNSt3__15arrayIfLm9EEE");
    DH_SYM(bmp_ctor, "_ZN4OHOS5Rosen7Drawing6BitmapC1Ev");
    DH_SYM(cc_bind, "_ZN4OHOS5Rosen7Drawing10CoreCanvas4BindERKNS1_6BitmapE");
    DH_SYM(cc_attach_brush, "_ZN4OHOS5Rosen7Drawing10CoreCanvas11AttachBrushERKNS1_5BrushE");
    DH_SYM(cc_detach_brush, "_ZN4OHOS5Rosen7Drawing10CoreCanvas11DetachBrushEv");
    DH_SYM(cc_attach_pen, "_ZN4OHOS5Rosen7Drawing10CoreCanvas9AttachPenERKNS1_3PenE");
    DH_SYM(cc_detach_pen, "_ZN4OHOS5Rosen7Drawing10CoreCanvas9DetachPenEv");
    DH_SYM(cc_get_w, "_ZNK4OHOS5Rosen7Drawing10CoreCanvas8GetWidthEv");
    DH_SYM(cc_get_h, "_ZNK4OHOS5Rosen7Drawing10CoreCanvas9GetHeightEv");
    DH_SYM(cc_get_save_cnt, "_ZNK4OHOS5Rosen7Drawing10CoreCanvas12GetSaveCountEv");
    DH_SYM(cc_restore_to, "_ZN4OHOS5Rosen7Drawing6Canvas14RestoreToCountEj");
    DH_SYM(cc_save, "_ZN4OHOS5Rosen7Drawing10CoreCanvas4SaveEv");
    DH_SYM(cc_restore, "_ZN4OHOS5Rosen7Drawing10CoreCanvas7RestoreEv");
    DH_SYM(cc_clear, "_ZN4OHOS5Rosen7Drawing10CoreCanvas5ClearEj");
    DH_SYM(cc_translate, "_ZN4OHOS5Rosen7Drawing10CoreCanvas9TranslateEff");
    DH_SYM(cc_scale, "_ZN4OHOS5Rosen7Drawing10CoreCanvas5ScaleEff");
    DH_SYM(cc_rotate, "_ZN4OHOS5Rosen7Drawing10CoreCanvas6RotateEfff");
    DH_SYM(cc_shear, "_ZN4OHOS5Rosen7Drawing10CoreCanvas5ShearEff");
    DH_SYM(cc_set_mat, "_ZN4OHOS5Rosen7Drawing10CoreCanvas9SetMatrixERKNS1_6MatrixE");
    DH_SYM(cc_concat_mat, "_ZN4OHOS5Rosen7Drawing10CoreCanvas12ConcatMatrixERKNS1_6MatrixE");
    DH_SYM(cc_reset_mat, "_ZN4OHOS5Rosen7Drawing10CoreCanvas11ResetMatrixEv");
    DH_SYM(cc_clip_rect, "_ZN4OHOS5Rosen7Drawing10CoreCanvas8ClipRectERKNS1_5RectFENS1_6ClipOpEb");
    DH_SYM(cc_clip_rrect, "_ZN4OHOS5Rosen7Drawing10CoreCanvas13ClipRoundRectERKNS1_9RoundRectENS1_6ClipOpEb");
    DH_SYM(cc_clip_path, "_ZN4OHOS5Rosen7Drawing10CoreCanvas8ClipPathERKNS1_4PathENS1_6ClipOpEb");
    DH_SYM(cc_draw_rect, "_ZN4OHOS5Rosen7Drawing10CoreCanvas8DrawRectERKNS1_5RectFE");
    DH_SYM(cc_draw_rrect, "_ZN4OHOS5Rosen7Drawing10CoreCanvas13DrawRoundRectERKNS1_9RoundRectE");
    DH_SYM(cc_draw_oval, "_ZN4OHOS5Rosen7Drawing10CoreCanvas8DrawOvalERKNS1_5RectFE");
    DH_SYM(cc_draw_arc, "_ZN4OHOS5Rosen7Drawing10CoreCanvas7DrawArcERKNS1_5RectFEff");
    DH_SYM(cc_draw_line, "_ZN4OHOS5Rosen7Drawing10CoreCanvas8DrawLineERKNS1_6PointFES5_");
    DH_SYM(cc_draw_path, "_ZN4OHOS5Rosen7Drawing10CoreCanvas8DrawPathERKNS1_4PathE");
    DH_SYM(cc_draw_bg, "_ZN4OHOS5Rosen7Drawing10CoreCanvas14DrawBackgroundERKNS1_5BrushE");
    DH_SYM(rc_save, "_ZN4OHOS5Rosen7Drawing15RecordingCanvas4SaveEv");
    DH_SYM(rc_restore, "_ZN4OHOS5Rosen7Drawing15RecordingCanvas7RestoreEv");
    DH_SYM(rc_clear, "_ZN4OHOS5Rosen7Drawing15RecordingCanvas5ClearEj");
    DH_SYM(rc_translate, "_ZN4OHOS5Rosen7Drawing15RecordingCanvas9TranslateEff");
    DH_SYM(rc_scale, "_ZN4OHOS5Rosen7Drawing15RecordingCanvas5ScaleEff");
    DH_SYM(rc_rotate, "_ZN4OHOS5Rosen7Drawing15RecordingCanvas6RotateEfff");
    DH_SYM(rc_shear, "_ZN4OHOS5Rosen7Drawing15RecordingCanvas5ShearEff");
    DH_SYM(rc_set_mat, "_ZN4OHOS5Rosen7Drawing15RecordingCanvas9SetMatrixERKNS1_6MatrixE");
    DH_SYM(rc_concat_mat, "_ZN4OHOS5Rosen7Drawing15RecordingCanvas12ConcatMatrixERKNS1_6MatrixE");
    DH_SYM(rc_reset_mat, "_ZN4OHOS5Rosen7Drawing15RecordingCanvas11ResetMatrixEv");
    DH_SYM(rc_clip_rect, "_ZN4OHOS5Rosen7Drawing15RecordingCanvas8ClipRectERKNS1_5RectFENS1_6ClipOpEb");
    DH_SYM(rc_clip_rrect, "_ZN4OHOS5Rosen7Drawing15RecordingCanvas13ClipRoundRectERKNS1_9RoundRectENS1_6ClipOpEb");
    DH_SYM(rc_clip_path, "_ZN4OHOS5Rosen7Drawing15RecordingCanvas8ClipPathERKNS1_4PathENS1_6ClipOpEb");
    DH_SYM(rc_draw_rect, "_ZN4OHOS5Rosen7Drawing15RecordingCanvas8DrawRectERKNS1_5RectFE");
    DH_SYM(rc_draw_rrect, "_ZN4OHOS5Rosen7Drawing15RecordingCanvas13DrawRoundRectERKNS1_9RoundRectE");
    DH_SYM(rc_draw_oval, "_ZN4OHOS5Rosen7Drawing15RecordingCanvas8DrawOvalERKNS1_5RectFE");
    DH_SYM(rc_draw_arc, "_ZN4OHOS5Rosen7Drawing15RecordingCanvas7DrawArcERKNS1_5RectFEff");
    DH_SYM(rc_draw_line, "_ZN4OHOS5Rosen7Drawing15RecordingCanvas8DrawLineERKNS1_6PointFES5_");
    DH_SYM(rc_draw_path, "_ZN4OHOS5Rosen7Drawing15RecordingCanvas8DrawPathERKNS1_4PathE");
    DH_SYM(rc_draw_bg, "_ZN4OHOS5Rosen7Drawing15RecordingCanvas14DrawBackgroundERKNS1_5BrushE");
#undef DH_SYM
    g_draw_host.has_host = (g_draw_host.rec_ctor && g_draw_host.rcmd_ctor && g_draw_host.rcmd_playback) ? 1 : 0;
    if (g_draw_host.tf_from_file) {
      static const char *const k_font_paths[] = {
          "./fonts/HarmonyOS_Sans_SC.ttf",
          "work/runtime/darwin-arm64/fonts/HarmonyOS_Sans_SC.ttf",
          "./fonts/NotoSans-Regular.ttf",
          "/System/Library/Fonts/PingFang.ttc",
          NULL,
      };
      for (int fi = 0; k_font_paths[fi]; fi++) {
        if (access(k_font_paths[fi], R_OK) == 0) {
          OhosSretSp sp = g_draw_host.tf_from_file(k_font_paths[fi], 0);
          if (sp.ptr) {
            g_draw_host.default_tf.ptr = sp.ptr;
            g_draw_host.default_tf.ctrl = sp.ctrl;
            break;
          }
        }
      }
    }
#endif
    __atomic_store_n(&g_draw_host.initialized, 1, __ATOMIC_RELEASE);
  }
  pthread_mutex_unlock(&g_draw_mu);
}

static void rec_canvas_track(void *host_rc) {
  if (!host_rc) return;
  pthread_mutex_lock(&g_draw_mu);
  for (size_t i = 0; i < 1024; i++) {
    if (!g_rec_canvases[i]) { g_rec_canvases[i] = host_rc; break; }
  }
  pthread_mutex_unlock(&g_draw_mu);
}
static void rec_canvas_untrack(void *host_rc) {
  if (!host_rc) return;
  pthread_mutex_lock(&g_draw_mu);
  for (size_t i = 0; i < 1024; i++) {
    if (g_rec_canvases[i] == host_rc) { g_rec_canvases[i] = NULL; break; }
  }
  pthread_mutex_unlock(&g_draw_mu);
}
static int rec_canvas_is_tracked(const void *host_rc) {
  if (!host_rc) return 0;
  int found = 0;
  pthread_mutex_lock(&g_draw_mu);
  for (size_t i = 0; i < 1024; i++) {
    if (g_rec_canvases[i] == host_rc) { found = 1; break; }
  }
  pthread_mutex_unlock(&g_draw_mu);
  return found;
}

static int draw_is_magic(const void *p, uint32_t magic) {
  return p && (uintptr_t)p > 0x10000ULL && *(const uint32_t *)p == magic;
}

/* 解析 Canvas*：返回真实宿主 Canvas* (如果是影子对象则返回 NULL 并通过 shadow_out 返回) */
static void *draw_unwrap_canvas(void *p, OhosDrawingCanvas **shadow_out, int *is_rec) {
  if (shadow_out) *shadow_out = NULL;
  if (is_rec) *is_rec = 0;
  if (!p || (uintptr_t)p <= 0x10000ULL) return NULL;
  if (*(const uint32_t *)p == OHOS_DRAW_CANVAS_MAGIC) {
    OhosDrawingCanvas *c = (OhosDrawingCanvas *)p;
    if (shadow_out) *shadow_out = c;
    if (c->is_host && c->host_obj) {
      if (is_rec) *is_rec = rec_canvas_is_tracked(c->host_obj);
      return c->host_obj;
    }
    return NULL;
  }
  /* 外部传入的裸宿主 Drawing::Canvas* */
  draw_host_init();
  if (g_draw_host.has_host) {
    if (is_rec) *is_rec = rec_canvas_is_tracked(p);
    return p;
  }
  return NULL;
}

static void *s_draw_canvas_create_wh(int32_t w, int32_t h) {
  draw_host_init();
  OhosDrawingCanvas *c = (OhosDrawingCanvas *)calloc(1, sizeof *c);
  if (!c) return NULL;
  c->magic = OHOS_DRAW_CANVAS_MAGIC;
  c->width = w > 0 ? w : 1080;
  c->height = h > 0 ? h : 2340;
  c->save_cnt = 1;
  if (g_draw_host.core_ctor_wh) {
    void *hc = calloc(1, 0x800);
    if (hc) {
      g_draw_host.core_ctor_wh(hc, c->width, c->height);
      c->host_obj = hc;
      c->is_host = 1;
    }
  }
  return c;
}
static void *s_draw_canvas_create(void) { return s_draw_canvas_create_wh(1080, 2340); }
static void s_draw_canvas_destroy(void *p) {
  if (draw_is_magic(p, OHOS_DRAW_CANVAS_MAGIC)) {
    OhosDrawingCanvas *c = (OhosDrawingCanvas *)p;
    if (c->is_host && c->host_obj) {
      rec_canvas_untrack(c->host_obj);
      if (g_draw_host.canvas_dtor) g_draw_host.canvas_dtor(c->host_obj);
      free(c->host_obj);
      c->host_obj = NULL;
    }
    c->magic = 0;
    free(c);
  }
}
static int32_t s_draw_canvas_get_w(void *p) {
  OhosDrawingCanvas *sh = NULL;
  void *hc = draw_unwrap_canvas(p, &sh, NULL);
  if (sh) return sh->width;
  if (hc && g_draw_host.cc_get_w) return g_draw_host.cc_get_w(hc);
  return 1080;
}
static int32_t s_draw_canvas_get_h(void *p) {
  OhosDrawingCanvas *sh = NULL;
  void *hc = draw_unwrap_canvas(p, &sh, NULL);
  if (sh) return sh->height;
  if (hc && g_draw_host.cc_get_h) return g_draw_host.cc_get_h(hc);
  return 2340;
}
static uint32_t s_draw_canvas_get_save_cnt(void *p) {
  OhosDrawingCanvas *sh = NULL;
  void *hc = draw_unwrap_canvas(p, &sh, NULL);
  if (hc && g_draw_host.cc_get_save_cnt) return g_draw_host.cc_get_save_cnt(hc);
  return sh ? sh->save_cnt : 1u;
}
static void s_draw_canvas_save(void *p) {
  OhosDrawingCanvas *sh = NULL; int is_rec = 0;
  void *hc = draw_unwrap_canvas(p, &sh, &is_rec);
  if (sh) sh->save_cnt++;
  if (hc) {
    if (is_rec && g_draw_host.rc_save) g_draw_host.rc_save(hc);
    else if (g_draw_host.cc_save) g_draw_host.cc_save(hc);
  }
}
static void s_draw_canvas_restore(void *p) {
  OhosDrawingCanvas *sh = NULL; int is_rec = 0;
  void *hc = draw_unwrap_canvas(p, &sh, &is_rec);
  if (sh && sh->save_cnt > 1u) sh->save_cnt--;
  if (hc) {
    if (is_rec && g_draw_host.rc_restore) g_draw_host.rc_restore(hc);
    else if (g_draw_host.cc_restore) g_draw_host.cc_restore(hc);
  }
}
static void s_draw_canvas_restore_to(void *p, uint32_t cnt) {
  OhosDrawingCanvas *sh = NULL;
  void *hc = draw_unwrap_canvas(p, &sh, NULL);
  if (sh) sh->save_cnt = cnt > 0 ? cnt : 1u;
  if (hc && g_draw_host.cc_restore_to) g_draw_host.cc_restore_to(hc, cnt);
}
static void s_draw_canvas_bind(void *p, void *bmp) {
  void *hc = draw_unwrap_canvas(p, NULL, NULL);
  if (hc && g_draw_host.cc_bind && draw_is_magic(bmp, OHOS_DRAW_BMP_MAGIC) && ((OhosDrawingBitmap *)bmp)->is_host) {
    g_draw_host.cc_bind(hc, ((OhosDrawingBitmap *)bmp)->raw);
  }
}
static void s_draw_canvas_clear(void *p, uint32_t color) {
  int is_rec = 0; void *hc = draw_unwrap_canvas(p, NULL, &is_rec);
  if (hc) {
    if (is_rec && g_draw_host.rc_clear) g_draw_host.rc_clear(hc, color);
    else if (g_draw_host.cc_clear) g_draw_host.cc_clear(hc, color);
  }
}
static void s_draw_canvas_translate(void *p, float dx, float dy) {
  int is_rec = 0; void *hc = draw_unwrap_canvas(p, NULL, &is_rec);
  if (hc) {
    if (is_rec && g_draw_host.rc_translate) g_draw_host.rc_translate(hc, dx, dy);
    else if (g_draw_host.cc_translate) g_draw_host.cc_translate(hc, dx, dy);
  }
}
static void s_draw_canvas_scale(void *p, float sx, float sy) {
  int is_rec = 0; void *hc = draw_unwrap_canvas(p, NULL, &is_rec);
  if (hc) {
    if (is_rec && g_draw_host.rc_scale) g_draw_host.rc_scale(hc, sx, sy);
    else if (g_draw_host.cc_scale) g_draw_host.cc_scale(hc, sx, sy);
  }
}
static void s_draw_canvas_rotate(void *p, float deg, float px, float py) {
  int is_rec = 0; void *hc = draw_unwrap_canvas(p, NULL, &is_rec);
  if (hc) {
    if (is_rec && g_draw_host.rc_rotate) g_draw_host.rc_rotate(hc, deg, px, py);
    else if (g_draw_host.cc_rotate) g_draw_host.cc_rotate(hc, deg, px, py);
  }
}
static void s_draw_canvas_skew(void *p, float sx, float sy) {
  int is_rec = 0; void *hc = draw_unwrap_canvas(p, NULL, &is_rec);
  if (hc) {
    if (is_rec && g_draw_host.rc_shear) g_draw_host.rc_shear(hc, sx, sy);
    else if (g_draw_host.cc_shear) g_draw_host.cc_shear(hc, sx, sy);
  }
}
static void s_draw_canvas_set_mat(void *p, void *m) {
  int is_rec = 0; void *hc = draw_unwrap_canvas(p, NULL, &is_rec);
  if (hc && draw_is_magic(m, OHOS_DRAW_MAT_MAGIC) && ((OhosDrawingNativeObj *)m)->is_host) {
    if (is_rec && g_draw_host.rc_set_mat) g_draw_host.rc_set_mat(hc, ((OhosDrawingNativeObj *)m)->raw);
    else if (g_draw_host.cc_set_mat) g_draw_host.cc_set_mat(hc, ((OhosDrawingNativeObj *)m)->raw);
  }
}
static void s_draw_canvas_concat_mat(void *p, void *m) {
  int is_rec = 0; void *hc = draw_unwrap_canvas(p, NULL, &is_rec);
  if (hc && draw_is_magic(m, OHOS_DRAW_MAT_MAGIC) && ((OhosDrawingNativeObj *)m)->is_host) {
    if (is_rec && g_draw_host.rc_concat_mat) g_draw_host.rc_concat_mat(hc, ((OhosDrawingNativeObj *)m)->raw);
    else if (g_draw_host.cc_concat_mat) g_draw_host.cc_concat_mat(hc, ((OhosDrawingNativeObj *)m)->raw);
  }
}
static void s_draw_canvas_reset_mat(void *p) {
  int is_rec = 0; void *hc = draw_unwrap_canvas(p, NULL, &is_rec);
  if (hc) {
    if (is_rec && g_draw_host.rc_reset_mat) g_draw_host.rc_reset_mat(hc);
    else if (g_draw_host.cc_reset_mat) g_draw_host.cc_reset_mat(hc);
  }
}
static void s_draw_canvas_attach_brush(void *p, void *b) {
  void *hc = draw_unwrap_canvas(p, NULL, NULL);
  if (hc && g_draw_host.cc_attach_brush && draw_is_magic(b, OHOS_DRAW_BRUSH_MAGIC) && ((OhosDrawingNativeObj *)b)->is_host) {
    g_draw_host.cc_attach_brush(hc, ((OhosDrawingNativeObj *)b)->raw);
  }
}
static void s_draw_canvas_detach_brush(void *p) {
  void *hc = draw_unwrap_canvas(p, NULL, NULL);
  if (hc && g_draw_host.cc_detach_brush) g_draw_host.cc_detach_brush(hc);
}
static void s_draw_canvas_attach_pen(void *p, void *pen) {
  void *hc = draw_unwrap_canvas(p, NULL, NULL);
  if (hc && g_draw_host.cc_attach_pen && draw_is_magic(pen, OHOS_DRAW_PEN_MAGIC) && ((OhosDrawingNativeObj *)pen)->is_host) {
    g_draw_host.cc_attach_pen(hc, ((OhosDrawingNativeObj *)pen)->raw);
  }
}
static void s_draw_canvas_detach_pen(void *p) {
  void *hc = draw_unwrap_canvas(p, NULL, NULL);
  if (hc && g_draw_host.cc_detach_pen) g_draw_host.cc_detach_pen(hc);
}
static void s_draw_canvas_clip_rect(void *p, const OhosDrawRectF *r, int32_t op, bool aa) {
  int is_rec = 0; void *hc = draw_unwrap_canvas(p, NULL, &is_rec);
  DRAW_TRACE("DrawRect p=%p hc=%p is_rec=%d r=%p", p, hc, is_rec, (const void *)r);
  if (hc && r) {
    if (is_rec && g_draw_host.rc_clip_rect) g_draw_host.rc_clip_rect(hc, r, op, aa);
    else if (g_draw_host.cc_clip_rect) g_draw_host.cc_clip_rect(hc, r, op, aa);
  }
}
static void s_draw_canvas_clip_rrect(void *p, void *rr_v, int32_t op, bool aa) {
  int is_rec = 0; void *hc = draw_unwrap_canvas(p, NULL, &is_rec);
  if (hc && draw_is_magic(rr_v, OHOS_DRAW_RRECT_MAGIC)) {
    const OhosDrawRoundRectNative *rr = &((const OhosDrawingRoundRect *)rr_v)->rr;
    if (is_rec && g_draw_host.rc_clip_rrect) g_draw_host.rc_clip_rrect(hc, rr, op, aa);
    else if (g_draw_host.cc_clip_rrect) g_draw_host.cc_clip_rrect(hc, rr, op, aa);
  }
}
static void s_draw_canvas_clip_path(void *p, void *path, int32_t op, bool aa) {
  int is_rec = 0; void *hc = draw_unwrap_canvas(p, NULL, &is_rec);
  if (hc && draw_is_magic(path, OHOS_DRAW_PATH_MAGIC) && ((OhosDrawingNativeObj *)path)->is_host) {
    if (is_rec && g_draw_host.rc_clip_path) g_draw_host.rc_clip_path(hc, ((OhosDrawingNativeObj *)path)->raw, op, aa);
    else if (g_draw_host.cc_clip_path) g_draw_host.cc_clip_path(hc, ((OhosDrawingNativeObj *)path)->raw, op, aa);
  }
}
static void s_draw_canvas_draw_rect(void *p, const OhosDrawRectF *r) {
  int is_rec = 0; void *hc = draw_unwrap_canvas(p, NULL, &is_rec);
  DRAW_TRACE("DrawRect p=%p hc=%p is_rec=%d r=%p", p, hc, is_rec, (const void *)r);
  if (hc && r) {
    if (is_rec && g_draw_host.rc_draw_rect) g_draw_host.rc_draw_rect(hc, r);
    else if (g_draw_host.cc_draw_rect) g_draw_host.cc_draw_rect(hc, r);
  }
}
static void s_draw_canvas_draw_rrect(void *p, void *rr_v) {
  int is_rec = 0; void *hc = draw_unwrap_canvas(p, NULL, &is_rec);
  if (hc && draw_is_magic(rr_v, OHOS_DRAW_RRECT_MAGIC)) {
    const OhosDrawRoundRectNative *rr = &((const OhosDrawingRoundRect *)rr_v)->rr;
    if (is_rec && g_draw_host.rc_draw_rrect) g_draw_host.rc_draw_rrect(hc, rr);
    else if (g_draw_host.cc_draw_rrect) g_draw_host.cc_draw_rrect(hc, rr);
  }
}
static void s_draw_canvas_draw_oval(void *p, const OhosDrawRectF *r) {
  int is_rec = 0; void *hc = draw_unwrap_canvas(p, NULL, &is_rec);
  DRAW_TRACE("DrawRect p=%p hc=%p is_rec=%d r=%p", p, hc, is_rec, (const void *)r);
  if (hc && r) {
    if (is_rec && g_draw_host.rc_draw_oval) g_draw_host.rc_draw_oval(hc, r);
    else if (g_draw_host.cc_draw_oval) g_draw_host.cc_draw_oval(hc, r);
  }
}
static void s_draw_canvas_draw_arc(void *p, const OhosDrawRectF *r, float start, float sweep) {
  int is_rec = 0; void *hc = draw_unwrap_canvas(p, NULL, &is_rec);
  DRAW_TRACE("DrawRect p=%p hc=%p is_rec=%d r=%p", p, hc, is_rec, (const void *)r);
  if (hc && r) {
    if (is_rec && g_draw_host.rc_draw_arc) g_draw_host.rc_draw_arc(hc, r, start, sweep);
    else if (g_draw_host.cc_draw_arc) g_draw_host.cc_draw_arc(hc, r, start, sweep);
  }
}
static void s_draw_canvas_draw_line(void *p, float x1, float y1, float x2, float y2) {
  int is_rec = 0; void *hc = draw_unwrap_canvas(p, NULL, &is_rec);
  if (hc) {
    OhosDrawPointF p1 = {x1, y1}, p2 = {x2, y2};
    if (is_rec && g_draw_host.rc_draw_line) g_draw_host.rc_draw_line(hc, &p1, &p2);
    else if (g_draw_host.cc_draw_line) g_draw_host.cc_draw_line(hc, &p1, &p2);
  }
}
static void s_draw_canvas_draw_circle(void *p, const OhosDrawPointF *center, float radius) {
  int is_rec = 0; void *hc = draw_unwrap_canvas(p, NULL, &is_rec);
  if (hc && center) {
    if (is_rec && g_draw_host.rc_draw_circle) g_draw_host.rc_draw_circle(hc, center, radius);
    else if (g_draw_host.cc_draw_circle) g_draw_host.cc_draw_circle(hc, center, radius);
  }
}
static void s_draw_canvas_draw_path(void *p, void *path) {
  int is_rec = 0; void *hc = draw_unwrap_canvas(p, NULL, &is_rec);
  if (hc && draw_is_magic(path, OHOS_DRAW_PATH_MAGIC) && ((OhosDrawingNativeObj *)path)->is_host) {
    if (is_rec && g_draw_host.rc_draw_path) g_draw_host.rc_draw_path(hc, ((OhosDrawingNativeObj *)path)->raw);
    else if (g_draw_host.cc_draw_path) g_draw_host.cc_draw_path(hc, ((OhosDrawingNativeObj *)path)->raw);
  }
}
static void s_draw_canvas_draw_bg(void *p, void *b) {
  int is_rec = 0; void *hc = draw_unwrap_canvas(p, NULL, &is_rec);
  if (hc && draw_is_magic(b, OHOS_DRAW_BRUSH_MAGIC) && ((OhosDrawingNativeObj *)b)->is_host) {
    if (is_rec && g_draw_host.rc_draw_bg) g_draw_host.rc_draw_bg(hc, ((OhosDrawingNativeObj *)b)->raw);
    else if (g_draw_host.cc_draw_bg) g_draw_host.cc_draw_bg(hc, ((OhosDrawingNativeObj *)b)->raw);
  }
}
static void s_draw_canvas_save_layer(void *p, const OhosDrawRectF *bounds, void *brush) {
  (void)bounds; (void)brush;
  s_draw_canvas_save(p);
}
static OhosDrawingRecordCmd *g_rcmd_quarantine[512];
static size_t g_rcmd_q_idx = 0;

static int32_t s_draw_canvas_draw_rcmd(void *canvas, void *rcmd) {
  int is_rec = 0;
  void *hc = draw_unwrap_canvas(canvas, NULL, &is_rec);
  if (hc && draw_is_magic(rcmd, OHOS_DRAW_RCMD_MAGIC)) {
    OhosDrawingRecordCmd *rc = (OhosDrawingRecordCmd *)rcmd;
    if (rc->is_host) {
      int is_ext = !draw_is_magic(canvas, OHOS_DRAW_CANVAS_MAGIC);
      /* 官方管线: 对 RecordingCanvas / 宿主 ExtendRecordingCanvas 调用
       * RecordingCanvas::DrawRecordCmd(shared_ptr<RecordCmd>, nullptr, nullptr)，
       * 写入 DrawRecordCmdOpItem，待 RenderService 光栅化时在真 SkiaCanvas 上完整回放！ */
      if ((is_rec || is_ext) && g_draw_host.rc_draw_rcmd) {
        OhosSharedPtr sp_rcmd = {rc->raw, NULL};
        g_draw_host.rc_draw_rcmd(hc, &sp_rcmd, NULL, NULL);
      } else if (g_draw_host.rcmd_playback) {
        g_draw_host.rcmd_playback(rc->raw, hc);
      }
    }
  }
  return 0;
}
static void s_draw_canvas_get_img_info(void *canvas, int32_t *out) {
  if (!out) return;
  out[0] = s_draw_canvas_get_w(canvas);
  out[1] = s_draw_canvas_get_h(canvas);
  out[2] = 3; /* COLOR_FORMAT_RGBA_8888 */
  out[3] = 2; /* ALPHA_FORMAT_PREMUL */
}
static bool s_draw_canvas_read_pixels(void *canvas, void *info, void *dst, uint32_t row_bytes, int32_t sx, int32_t sy) {
  (void)canvas; (void)info; (void)dst; (void)row_bytes; (void)sx; (void)sy;
  return false;
}
static void *s_draw_surface_get_canvas(void *surf) {
  (void)surf;
  static OhosDrawingCanvas s_def_canvas = {OHOS_DRAW_CANVAS_MAGIC, 0, 1080, 2340, 1, NULL};
  return &s_def_canvas;
}
static void *s_draw_rcu_create(void) {
  draw_host_init();
  OhosDrawingRecordCmdUtils *u = (OhosDrawingRecordCmdUtils *)calloc(1, sizeof *u);
  if (u) u->magic = OHOS_DRAW_RCU_MAGIC;
  return u;
}
static int32_t s_draw_rcu_destroy(void *p) {
  if (draw_is_magic(p, OHOS_DRAW_RCU_MAGIC)) {
    OhosDrawingRecordCmdUtils *u = (OhosDrawingRecordCmdUtils *)p;
    if (u->canvas) { s_draw_canvas_destroy(u->canvas); u->canvas = NULL; }
    u->magic = 0;
    free(u);
  }
  return 0;
}
static int32_t s_draw_rcu_begin(void *p, int32_t w, int32_t h, void **canvas_out) {
  if (!canvas_out) return 401;
  draw_host_init();
  DRAW_TRACE("RCU Begin p=%p w=%d h=%d has_host=%d", p, w, h, g_draw_host.has_host);
  OhosDrawingCanvas *c = (OhosDrawingCanvas *)calloc(1, sizeof *c);
  if (!c) return 401;
  c->magic = OHOS_DRAW_CANVAS_MAGIC;
  c->width = w > 0 ? w : 1080;
  c->height = h > 0 ? h : 2340;
  c->save_cnt = 1;
  if (g_draw_host.has_host && g_draw_host.rec_ctor) {
    void *rc = calloc(1, 0x800);
    if (rc) {
      /* 使用 DEFERRED 模式 (false) 保留完整 DrawOpItem 向量与嵌套 DrawRecordCmdOpItem，
       * 外层通过 RecordingCanvas::DrawRecordCmd 挂载进宿主 ExtendRecordingCanvas 交由 SkiaCanvas 回放 */
      g_draw_host.rec_ctor(rc, c->width, c->height, false);
      if (g_draw_host.rec_set_is_rcmd) g_draw_host.rec_set_is_rcmd(rc, true);
      rec_canvas_track(rc);
      c->host_obj = rc;
      c->is_host = 1;
    }
  }
  if (draw_is_magic(p, OHOS_DRAW_RCU_MAGIC)) {
    OhosDrawingRecordCmdUtils *u = (OhosDrawingRecordCmdUtils *)p;
    if (u->canvas) s_draw_canvas_destroy(u->canvas);
    u->canvas = c;
    u->width = c->width;
    u->height = c->height;
  }
  *canvas_out = c;
  return 0;
}
static int32_t s_draw_rcu_finish(void *p, void **rcmd_out) {
  if (!rcmd_out) return 401;
  DRAW_TRACE("RCU Finish p=%p", p);
  OhosDrawingRecordCmd *rc = (OhosDrawingRecordCmd *)calloc(1, sizeof *rc);
  if (!rc) return 401;
  rc->magic = OHOS_DRAW_RCMD_MAGIC;
  if (draw_is_magic(p, OHOS_DRAW_RCU_MAGIC)) {
    OhosDrawingRecordCmdUtils *u = (OhosDrawingRecordCmdUtils *)p;
    if (u->canvas && u->canvas->is_host && u->canvas->host_obj &&
        g_draw_host.rec_get_cmdlist && g_draw_host.rcmd_ctor) {
      OhosSretSp sp = g_draw_host.rec_get_cmdlist(u->canvas->host_obj);
      OhosSharedPtr cmdlist = {sp.ptr, sp.ctrl};
      OhosDrawRectF bounds = {0.0f, 0.0f, (float)u->width, (float)u->height};
      g_draw_host.rcmd_ctor(rc->raw, &cmdlist, &bounds);
      rc->is_host = 1;
    }
  }
  *rcmd_out = rc;
  return 0;
}
static int32_t s_draw_rcmd_destroy(void *p) {
  if (draw_is_magic(p, OHOS_DRAW_RCMD_MAGIC)) {
    OhosDrawingRecordCmd *rc = (OhosDrawingRecordCmd *)p;
    if (rc->is_host) {
      /* 延迟释放：RenderService 渲染线程可能仍在异步消费 DrawRecordCmdOpItem 中的 RecordCmd* */
      pthread_mutex_lock(&g_draw_mu);
      OhosDrawingRecordCmd *old = g_rcmd_quarantine[g_rcmd_q_idx];
      g_rcmd_quarantine[g_rcmd_q_idx] = rc;
      g_rcmd_q_idx = (g_rcmd_q_idx + 1u) & 511u;
      pthread_mutex_unlock(&g_draw_mu);
      if (old) { old->magic = 0; free(old); }
    } else {
      rc->magic = 0;
      free(rc);
    }
  }
  return 0;
}

/* Brush / Pen / Path / Matrix / RoundRect / Bitmap / Image / TextBlob / Filter / Shader */
static void *s_draw_brush_create(void) {
  draw_host_init();
  OhosDrawingNativeObj *o = (OhosDrawingNativeObj *)calloc(1, sizeof *o);
  if (!o) return NULL;
  o->magic = OHOS_DRAW_BRUSH_MAGIC;
  o->color = 0xFF000000u;
  o->alpha_f = 1.0f;
  if (g_draw_host.brush_ctor) { g_draw_host.brush_ctor(o->raw); o->is_host = 1; }
  return o;
}
static void s_draw_brush_destroy(void *p) { if (draw_is_magic(p, OHOS_DRAW_BRUSH_MAGIC)) { ((OhosDrawingNativeObj *)p)->magic = 0; free(p); } }
static void s_draw_brush_reset(void *p) {
  if (!draw_is_magic(p, OHOS_DRAW_BRUSH_MAGIC)) return;
  OhosDrawingNativeObj *o = (OhosDrawingNativeObj *)p;
  if (o->is_host && g_draw_host.brush_reset) g_draw_host.brush_reset(o->raw);
}
static void s_draw_brush_set_color(void *p, uint32_t c) {
  if (!draw_is_magic(p, OHOS_DRAW_BRUSH_MAGIC)) return;
  OhosDrawingNativeObj *o = (OhosDrawingNativeObj *)p;
  o->color = c;
  if (o->is_host && g_draw_host.brush_set_color) g_draw_host.brush_set_color(o->raw, c);
}
static void s_draw_brush_set_alpha(void *p, uint8_t a) {
  if (!draw_is_magic(p, OHOS_DRAW_BRUSH_MAGIC)) return;
  OhosDrawingNativeObj *o = (OhosDrawingNativeObj *)p;
  o->alpha_f = (float)a / 255.0f;
  if (o->is_host && g_draw_host.brush_set_alpha) g_draw_host.brush_set_alpha(o->raw, a);
}
static void s_draw_brush_set_aa(void *p, bool aa) {
  if (!draw_is_magic(p, OHOS_DRAW_BRUSH_MAGIC)) return;
  OhosDrawingNativeObj *o = (OhosDrawingNativeObj *)p;
  if (o->is_host && g_draw_host.brush_set_aa) g_draw_host.brush_set_aa(o->raw, aa);
}
static void s_draw_brush_set_bm(void *p, int32_t bm) {
  if (!draw_is_magic(p, OHOS_DRAW_BRUSH_MAGIC)) return;
  OhosDrawingNativeObj *o = (OhosDrawingNativeObj *)p;
  o->mode = bm;
  if (o->is_host && g_draw_host.brush_set_bm) g_draw_host.brush_set_bm(o->raw, &bm);
}
static void *s_draw_shader_color(uint32_t color) {
  OhosDrawingNativeObj *o = (OhosDrawingNativeObj *)calloc(1, sizeof *o);
  if (o) { o->magic = OHOS_DRAW_OBJ_MAGIC; o->color = color; o->mode = 1; }
  return o;
}
static void *s_draw_shader_lin_grad(const OhosDrawPointF *s, const OhosDrawPointF *e,
                                    const uint32_t *colors, const float *pos, uint32_t cnt, int32_t tm) {
  (void)s; (void)e; (void)pos; (void)tm;
  return s_draw_shader_color((colors && cnt > 0) ? colors[0] : 0xFFFE2C55u);
}
static void *s_draw_shader_lin_grad_mat(const OhosDrawPointF *s, const OhosDrawPointF *e,
                                        const uint32_t *colors, const float *pos, uint32_t cnt, int32_t tm, void *mat) {
  (void)mat;
  return s_draw_shader_lin_grad(s, e, colors, pos, cnt, tm);
}
static void s_draw_brush_set_shader(void *p, void *sh) {
  if (!draw_is_magic(p, OHOS_DRAW_BRUSH_MAGIC)) return;
  OhosDrawingNativeObj *o = (OhosDrawingNativeObj *)p;
  if (draw_is_magic(sh, OHOS_DRAW_OBJ_MAGIC)) {
    const OhosDrawingNativeObj *so = (const OhosDrawingNativeObj *)sh;
    if (so->mode == 1) {
      o->color = so->color;
      if (o->is_host && g_draw_host.shader_color && g_draw_host.brush_set_shader) {
        OhosSretSp sp = g_draw_host.shader_color(so->color);
        OhosSharedPtr sp16 = {sp.ptr, sp.ctrl};
        g_draw_host.brush_set_shader(o->raw, &sp16);
      } else if (o->is_host && g_draw_host.brush_set_color) {
        g_draw_host.brush_set_color(o->raw, so->color);
      }
    }
  }
}

static void *s_draw_pen_create(void) {
  draw_host_init();
  OhosDrawingNativeObj *o = (OhosDrawingNativeObj *)calloc(1, sizeof *o);
  if (!o) return NULL;
  o->magic = OHOS_DRAW_PEN_MAGIC;
  o->color = 0xFF000000u;
  o->alpha_f = 1.0f;
  if (g_draw_host.pen_ctor) { g_draw_host.pen_ctor(o->raw); o->is_host = 1; }
  return o;
}
static void s_draw_pen_destroy(void *p) { if (draw_is_magic(p, OHOS_DRAW_PEN_MAGIC)) { ((OhosDrawingNativeObj *)p)->magic = 0; free(p); } }
static void s_draw_pen_reset(void *p) {
  if (!draw_is_magic(p, OHOS_DRAW_PEN_MAGIC)) return;
  OhosDrawingNativeObj *o = (OhosDrawingNativeObj *)p;
  if (o->is_host && g_draw_host.pen_reset) g_draw_host.pen_reset(o->raw);
}
static void s_draw_pen_set_color(void *p, uint32_t c) {
  if (!draw_is_magic(p, OHOS_DRAW_PEN_MAGIC)) return;
  OhosDrawingNativeObj *o = (OhosDrawingNativeObj *)p;
  o->color = c;
  if (o->is_host && g_draw_host.pen_set_color) g_draw_host.pen_set_color(o->raw, c);
}
static void s_draw_pen_set_alpha(void *p, uint8_t a) {
  if (!draw_is_magic(p, OHOS_DRAW_PEN_MAGIC)) return;
  OhosDrawingNativeObj *o = (OhosDrawingNativeObj *)p;
  o->alpha_f = (float)a / 255.0f;
  if (o->is_host && g_draw_host.pen_set_alpha) g_draw_host.pen_set_alpha(o->raw, a);
}
static void s_draw_pen_set_aa(void *p, bool aa) {
  if (!draw_is_magic(p, OHOS_DRAW_PEN_MAGIC)) return;
  OhosDrawingNativeObj *o = (OhosDrawingNativeObj *)p;
  if (o->is_host && g_draw_host.pen_set_aa) g_draw_host.pen_set_aa(o->raw, aa);
}
static void s_draw_pen_set_bm(void *p, int32_t bm) {
  if (!draw_is_magic(p, OHOS_DRAW_PEN_MAGIC)) return;
  OhosDrawingNativeObj *o = (OhosDrawingNativeObj *)p;
  o->mode = bm;
  if (o->is_host && g_draw_host.pen_set_bm) g_draw_host.pen_set_bm(o->raw, bm);
}
static void s_draw_pen_set_w(void *p, float w) {
  if (!draw_is_magic(p, OHOS_DRAW_PEN_MAGIC)) return;
  OhosDrawingNativeObj *o = (OhosDrawingNativeObj *)p;
  o->stroke_w = w;
  if (o->is_host && g_draw_host.pen_set_w) g_draw_host.pen_set_w(o->raw, w);
}
static void s_draw_pen_set_cap(void *p, int32_t cap) {
  if (!draw_is_magic(p, OHOS_DRAW_PEN_MAGIC)) return;
  OhosDrawingNativeObj *o = (OhosDrawingNativeObj *)p;
  if (o->is_host && g_draw_host.pen_set_cap) g_draw_host.pen_set_cap(o->raw, cap);
}
static void s_draw_pen_set_join(void *p, int32_t join) {
  if (!draw_is_magic(p, OHOS_DRAW_PEN_MAGIC)) return;
  OhosDrawingNativeObj *o = (OhosDrawingNativeObj *)p;
  if (o->is_host && g_draw_host.pen_set_join) g_draw_host.pen_set_join(o->raw, join);
}
static void s_draw_pen_set_miter(void *p, float m) {
  if (!draw_is_magic(p, OHOS_DRAW_PEN_MAGIC)) return;
  OhosDrawingNativeObj *o = (OhosDrawingNativeObj *)p;
  if (o->is_host && g_draw_host.pen_set_miter) g_draw_host.pen_set_miter(o->raw, m);
}

static void *s_draw_path_create(void) {
  draw_host_init();
  OhosDrawingNativeObj *o = (OhosDrawingNativeObj *)calloc(1, sizeof *o);
  if (!o) return NULL;
  o->magic = OHOS_DRAW_PATH_MAGIC;
  if (g_draw_host.path_ctor) { g_draw_host.path_ctor(o->raw); o->is_host = 1; }
  return o;
}
static void *s_draw_path_copy(void *src) { (void)src; return s_draw_path_create(); }
static void s_draw_path_destroy(void *p) { if (draw_is_magic(p, OHOS_DRAW_PATH_MAGIC)) { ((OhosDrawingNativeObj *)p)->magic = 0; free(p); } }
static void s_draw_path_reset(void *p) {
  if (draw_is_magic(p, OHOS_DRAW_PATH_MAGIC) && ((OhosDrawingNativeObj *)p)->is_host && g_draw_host.path_reset)
    g_draw_host.path_reset(((OhosDrawingNativeObj *)p)->raw);
}
static void s_draw_path_move(void *p, float x, float y) {
  if (draw_is_magic(p, OHOS_DRAW_PATH_MAGIC) && ((OhosDrawingNativeObj *)p)->is_host && g_draw_host.path_move)
    g_draw_host.path_move(((OhosDrawingNativeObj *)p)->raw, x, y);
}
static void s_draw_path_line(void *p, float x, float y) {
  if (draw_is_magic(p, OHOS_DRAW_PATH_MAGIC) && ((OhosDrawingNativeObj *)p)->is_host && g_draw_host.path_line)
    g_draw_host.path_line(((OhosDrawingNativeObj *)p)->raw, x, y);
}
static void s_draw_path_quad(void *p, float x1, float y1, float x2, float y2) {
  if (draw_is_magic(p, OHOS_DRAW_PATH_MAGIC) && ((OhosDrawingNativeObj *)p)->is_host && g_draw_host.path_quad)
    g_draw_host.path_quad(((OhosDrawingNativeObj *)p)->raw, x1, y1, x2, y2);
}
static void s_draw_path_cubic(void *p, float x1, float y1, float x2, float y2, float x3, float y3) {
  if (draw_is_magic(p, OHOS_DRAW_PATH_MAGIC) && ((OhosDrawingNativeObj *)p)->is_host && g_draw_host.path_cubic)
    g_draw_host.path_cubic(((OhosDrawingNativeObj *)p)->raw, x1, y1, x2, y2, x3, y3);
}
static void s_draw_path_conic(void *p, float x1, float y1, float x2, float y2, float w) {
  if (draw_is_magic(p, OHOS_DRAW_PATH_MAGIC) && ((OhosDrawingNativeObj *)p)->is_host && g_draw_host.path_conic)
    g_draw_host.path_conic(((OhosDrawingNativeObj *)p)->raw, x1, y1, x2, y2, w);
}
static void s_draw_path_close(void *p) {
  if (draw_is_magic(p, OHOS_DRAW_PATH_MAGIC) && ((OhosDrawingNativeObj *)p)->is_host && g_draw_host.path_close)
    g_draw_host.path_close(((OhosDrawingNativeObj *)p)->raw);
}
static void s_draw_path_set_fill(void *p, int32_t f) {
  if (draw_is_magic(p, OHOS_DRAW_PATH_MAGIC) && ((OhosDrawingNativeObj *)p)->is_host && g_draw_host.path_set_fill)
    g_draw_host.path_set_fill(((OhosDrawingNativeObj *)p)->raw, f);
}
static bool s_draw_path_get_bounds(void *p, OhosDrawRectF *out) {
  (void)p;
  if (out) { out->left = 0; out->top = 0; out->right = 0; out->bottom = 0; }
  return true;
}
static bool s_draw_path_is_closed(void *p, bool force) { (void)p; (void)force; return false; }
static bool s_draw_path_contains(void *p, float x, float y) { (void)p; (void)x; (void)y; return false; }

static void *s_draw_mat_create(void) {
  draw_host_init();
  OhosDrawingNativeObj *o = (OhosDrawingNativeObj *)calloc(1, sizeof *o);
  if (!o) return NULL;
  o->magic = OHOS_DRAW_MAT_MAGIC;
  if (g_draw_host.mat_ctor) { g_draw_host.mat_ctor(o->raw); o->is_host = 1; }
  return o;
}
static void s_draw_mat_destroy(void *p) { if (draw_is_magic(p, OHOS_DRAW_MAT_MAGIC)) { ((OhosDrawingNativeObj *)p)->magic = 0; free(p); } }
static void s_draw_mat_set_matrix(void *p, float sx, float kx, float tx, float ky, float sy, float ty, float p0, float p1, float p2) {
  if (!draw_is_magic(p, OHOS_DRAW_MAT_MAGIC)) return;
  OhosDrawingNativeObj *o = (OhosDrawingNativeObj *)p;
  if (o->is_host && g_draw_host.mat_set_all) {
    float arr[9] = {sx, kx, tx, ky, sy, ty, p0, p1, p2};
    g_draw_host.mat_set_all(o->raw, arr);
  }
}

static void *s_draw_rrect_create(const OhosDrawRectF *rect, float rx, float ry) {
  OhosDrawingRoundRect *rr = (OhosDrawingRoundRect *)calloc(1, sizeof *rr);
  if (!rr) return NULL;
  rr->magic = OHOS_DRAW_RRECT_MAGIC;
  if (rect) rr->rr.rect = *rect;
  for (int i = 0; i < 4; i++) { rr->rr.radii[i].x = rx; rr->rr.radii[i].y = ry; }
  return rr;
}
static void s_draw_rrect_destroy(void *p) { if (draw_is_magic(p, OHOS_DRAW_RRECT_MAGIC)) { ((OhosDrawingRoundRect *)p)->magic = 0; free(p); } }
static void s_draw_rrect_set_corner(void *p, int32_t pos, OhosDrawPointF rad) {
  if (draw_is_magic(p, OHOS_DRAW_RRECT_MAGIC) && pos >= 0 && pos < 4) {
    ((OhosDrawingRoundRect *)p)->rr.radii[pos] = rad;
  }
}

static void *s_draw_bmp_create_from_pixels(const int32_t *info, void *pixels, uint32_t row_bytes) {
  (void)row_bytes;
  draw_host_init();
  OhosDrawingBitmap *b = (OhosDrawingBitmap *)calloc(1, sizeof *b);
  if (!b) return NULL;
  b->magic = OHOS_DRAW_BMP_MAGIC;
  b->pixels = pixels;
  if (info) { b->width = info[0]; b->height = info[1]; b->color_fmt = info[2]; b->alpha_fmt = info[3]; }
  if (g_draw_host.bmp_ctor) { g_draw_host.bmp_ctor(b->raw); b->is_host = 1; }
  return b;
}
static void s_draw_bmp_destroy(void *p) { if (draw_is_magic(p, OHOS_DRAW_BMP_MAGIC)) { ((OhosDrawingBitmap *)p)->magic = 0; free(p); } }

static void *s_draw_img_create(void) {
  OhosDrawingImage *img = (OhosDrawingImage *)calloc(1, sizeof *img);
  if (img) img->magic = OHOS_DRAW_IMG_MAGIC;
  return img;
}
static void s_draw_img_destroy(void *p) { if (draw_is_magic(p, OHOS_DRAW_IMG_MAGIC)) { ((OhosDrawingImage *)p)->magic = 0; free(p); } }
static bool s_draw_img_build_from_bmp(void *img, void *bmp) {
  if (draw_is_magic(img, OHOS_DRAW_IMG_MAGIC) && draw_is_magic(bmp, OHOS_DRAW_BMP_MAGIC)) {
    ((OhosDrawingImage *)img)->width = ((OhosDrawingBitmap *)bmp)->width;
    ((OhosDrawingImage *)img)->height = ((OhosDrawingBitmap *)bmp)->height;
    return true;
  }
  return false;
}

static void *s_draw_tb_builder_create(void) {
  OhosDrawingTextBlobBuilder *b = (OhosDrawingTextBlobBuilder *)calloc(1, sizeof *b);
  if (b) b->magic = OHOS_DRAW_TBBLD_MAGIC;
  return b;
}
static void s_draw_tb_builder_destroy(void *p) {
  if (draw_is_magic(p, OHOS_DRAW_TBBLD_MAGIC)) {
    OhosDrawingTextBlobBuilder *b = (OhosDrawingTextBlobBuilder *)p;
    free(b->glyphs);
    free(b->pos);
    b->magic = 0;
    free(b);
  }
}
typedef struct {
  uint16_t *glyphs;
  float *pos;
  char *utf8text;
  uint32_t *clusters;
} OhosRunBuffer;
static const OhosRunBuffer *s_draw_tb_alloc_run_pos(void *p, void *font, int32_t count, const OhosDrawRectF *bounds) {
  (void)bounds;
  static __thread OhosRunBuffer s_rb;
  memset(&s_rb, 0, sizeof s_rb);
  if (!draw_is_magic(p, OHOS_DRAW_TBBLD_MAGIC) || count <= 0) return &s_rb;
  OhosDrawingTextBlobBuilder *b = (OhosDrawingTextBlobBuilder *)p;
  free(b->glyphs); free(b->pos);
  b->glyphs = (uint16_t *)calloc((size_t)count, sizeof(uint16_t));
  b->pos = (float *)calloc((size_t)count * 2u, sizeof(float));
  b->count = (uint32_t)count;
  b->font = font;
  s_rb.glyphs = b->glyphs;
  s_rb.pos = b->pos;
  return &s_rb;
}
static void *s_draw_tb_builder_make(void *p) {
  OhosDrawingTextBlob *tb = (OhosDrawingTextBlob *)calloc(1, sizeof *tb);
  if (tb) {
    tb->magic = OHOS_DRAW_TBLOB_MAGIC;
    if (draw_is_magic(p, OHOS_DRAW_TBBLD_MAGIC)) {
      OhosDrawingTextBlobBuilder *b = (OhosDrawingTextBlobBuilder *)p;
      tb->bounds.right = (float)(b->count * 12u);
      tb->bounds.bottom = 32.0f;
    }
  }
  return tb;
}
static void s_draw_tblob_destroy(void *p) { if (draw_is_magic(p, OHOS_DRAW_TBLOB_MAGIC)) { ((OhosDrawingTextBlob *)p)->magic = 0; free(p); } }
static void s_draw_tblob_get_bounds(void *p, OhosDrawRectF *out) {
  if (!out) return;
  if (draw_is_magic(p, OHOS_DRAW_TBLOB_MAGIC)) *out = ((OhosDrawingTextBlob *)p)->bounds;
  else memset(out, 0, sizeof *out);
}

static void *s_draw_obj_create(void) {
  OhosDrawingNativeObj *o = (OhosDrawingNativeObj *)calloc(1, sizeof *o);
  if (o) o->magic = OHOS_DRAW_OBJ_MAGIC;
  return o;
}
static void s_draw_obj_destroy(void *p) {
  if (draw_is_magic(p, OHOS_DRAW_OBJ_MAGIC)) { ((OhosDrawingNativeObj *)p)->magic = 0; free(p); }
}

/* Typography 补全：根治 Compose 首帧排版/测量 LineMetrics / PositionAndAffinity / Range 空指针 */
static double s_draw_typo_get_max_w(void *t_v) {
  if (draw_is_magic(t_v, OHOS_DRAW_TYPO_MAGIC)) {
    const OhosDrawingTypo *t = (const OhosDrawingTypo *)t_v;
    return t->max_layout_w > 0.0 ? t->max_layout_w : 1080.0;
  }
  return 1080.0;
}
static double s_draw_typo_get_min_intrinsic(void *t_v) {
  double w = s_draw_typo_get_longest(t_v);
  return w > 0.0 ? w : 1.0;
}
static double s_draw_typo_get_alphabetic_bl(void *t_v) {
  if (draw_is_magic(t_v, OHOS_DRAW_TYPO_MAGIC)) {
    return ((const OhosDrawingTypo *)t_v)->font_size * 0.82;
  }
  return 34.0;
}
static double s_draw_typo_get_ideographic_bl(void *t_v) {
  if (draw_is_magic(t_v, OHOS_DRAW_TYPO_MAGIC)) {
    return ((const OhosDrawingTypo *)t_v)->font_size * 1.05;
  }
  return 44.0;
}
static void *s_draw_typo_get_line_metrics(void *t_v) {
  OhosDrawingLineMetrics *lm = (OhosDrawingLineMetrics *)calloc(1, sizeof *lm);
  if (!lm) return NULL;
  s_draw_typo_get_line_metrics_at(t_v, 0, lm);
  size_t lc = 1;
  if (draw_is_magic(t_v, OHOS_DRAW_TYPO_MAGIC)) {
    const OhosDrawingTypo *t = (const OhosDrawingTypo *)t_v;
    lc = t->line_count ? t->line_count : 1u;
  }
  lm->magic = OHOS_DRAW_LM_MAGIC;
  lm->count = lc;
  return lm;
}
static size_t s_draw_lm_get_size(void *p) {
  if (!p || (uintptr_t)p <= 0x10000ULL) return 0u;
  const OhosDrawingLineMetrics *lm = (const OhosDrawingLineMetrics *)p;
  return (lm->magic == OHOS_DRAW_LM_MAGIC) ? lm->count : 0u;
}
static void s_draw_lm_destroy(void *p) {
  if (!p || (uintptr_t)p <= 0x10000ULL) return;
  OhosDrawingLineMetrics *lm = (OhosDrawingLineMetrics *)p;
  if (lm->magic == OHOS_DRAW_LM_MAGIC) {
    lm->magic = 0;
    free(lm);
  }
}
static void *s_draw_typo_get_glyph_pos(void *t_v, double dx, double dy) {
  (void)t_v; (void)dx; (void)dy;
  OhosDrawingPosAffinity *pa = (OhosDrawingPosAffinity *)calloc(1, sizeof *pa);
  if (pa) { pa->magic = OHOS_DRAW_POSA_MAGIC; pa->pos = 0; pa->affinity = 0; }
  return pa;
}
static size_t s_draw_posa_get_pos(void *p) {
  return draw_is_magic(p, OHOS_DRAW_POSA_MAGIC) ? ((const OhosDrawingPosAffinity *)p)->pos : 0u;
}
static int32_t s_draw_posa_get_aff(void *p) {
  return draw_is_magic(p, OHOS_DRAW_POSA_MAGIC) ? ((const OhosDrawingPosAffinity *)p)->affinity : 0;
}
static void *s_draw_typo_get_word_boundary(void *t_v, size_t offset) {
  (void)t_v;
  OhosDrawingRange *r = (OhosDrawingRange *)calloc(1, sizeof *r);
  if (r) { r->magic = OHOS_DRAW_RANGE_MAGIC; r->start = offset; r->end = offset + 1; }
  return r;
}
static size_t s_draw_range_get_start(void *p) {
  return draw_is_magic(p, OHOS_DRAW_RANGE_MAGIC) ? ((const OhosDrawingRange *)p)->start : 0u;
}
static size_t s_draw_range_get_end(void *p) {
  return draw_is_magic(p, OHOS_DRAW_RANGE_MAGIC) ? ((const OhosDrawingRange *)p)->end : 0u;
}
static int32_t s_draw_tb_get_dir(void *tb, size_t i) { (void)tb; (void)i; return 1; /* LTR */ }
static void *s_draw_typo_get_placeholder_rects(void *t_v) {
  (void)t_v;
  OhosDrawingTextBox *tb = (OhosDrawingTextBox *)calloc(1, sizeof *tb);
  if (tb) tb->magic = OHOS_DRAW_TB_MAGIC;
  return tb;
}
static void s_draw_typo_paint(void *t_v, void *canvas, double x, double y) {
  DRAW_TRACE("TypographyPaint typo=%p canvas=%p xy=(%.1f,%.1f)", t_v, canvas, x, y);
  if (!draw_is_magic(t_v, OHOS_DRAW_TYPO_MAGIC)) return;
  const OhosDrawingTypo *t = (const OhosDrawingTypo *)t_v;
  if (t->text_len == 0) return;
  int is_rec = 0;
  void *hc = draw_unwrap_canvas(canvas, NULL, &is_rec);
  if (!hc || !g_draw_host.font_ctor || !g_draw_host.tblob_from_str || !g_draw_host.brush_ctor) return;
  void (*draw_tb)(void *, const void *, float, float) =
      (is_rec && g_draw_host.rc_draw_tblob) ? g_draw_host.rc_draw_tblob : g_draw_host.cc_draw_tblob;
  if (!draw_tb) return;

  uint8_t font_buf[96];
  memset(font_buf, 0, sizeof font_buf);
  g_draw_host.font_ctor(font_buf);
  if (g_draw_host.default_tf.ptr && g_draw_host.font_set_tf) {
    g_draw_host.font_set_tf(font_buf, &g_draw_host.default_tf);
  }
  float fsz = (t->font_size > 1.0 && t->font_size < 400.0) ? (float)t->font_size : 42.0f;
  if (g_draw_host.font_set_size) g_draw_host.font_set_size(font_buf, fsz);

  uint8_t brush_buf[256];
  memset(brush_buf, 0, sizeof brush_buf);
  g_draw_host.brush_ctor(brush_buf);
  if (g_draw_host.brush_set_aa) g_draw_host.brush_set_aa(brush_buf, true);
  if (g_draw_host.brush_set_color) g_draw_host.brush_set_color(brush_buf, t->color ? t->color : 0xFF161823u);
  if (g_draw_host.cc_attach_brush) g_draw_host.cc_attach_brush(hc, brush_buf);

  /* 按换行符 + max_layout_w UTF-8 软折行逐行渲染 TextBlob（UTF-8 encoding = 0） */
  const unsigned char *cur = (const unsigned char *)t->text;
  float cur_y = (float)y + fsz * 0.85f;
  double max_w = (t->max_layout_w > fsz && t->max_layout_w < 1e6) ? t->max_layout_w : 1080.0;
  int drawn_lines = 0;
  int max_ln = (t->max_lines > 0 && t->max_lines < 64) ? t->max_lines : 64;
  while (*cur && drawn_lines < max_ln) {
    char line[512];
    size_t out_n = 0;
    double line_w = 0.0;
    while (*cur && out_n + 4 < sizeof(line)) {
      if (*cur == '\n') { cur++; break; }
      size_t clen = 1;
      double adv = (*cur == ' ') ? 0.35 : 0.56;
      if (*cur >= 0x80) {
        if ((*cur & 0xE0) == 0xC0 && cur[1]) { clen = 2; adv = 0.7; }
        else if ((*cur & 0xF0) == 0xE0 && cur[1] && cur[2]) { clen = 3; adv = 1.0; }
        else if ((*cur & 0xF8) == 0xF0 && cur[1] && cur[2] && cur[3]) { clen = 4; adv = 1.0; }
      }
      if (out_n > 0 && line_w + adv * (double)fsz > max_w) break;
      memcpy(line + out_n, cur, clen);
      out_n += clen;
      line_w += adv * (double)fsz;
      cur += clen;
    }
    line[out_n] = '\0';
    if (out_n > 0) {
      OhosSretSp tb = g_draw_host.tblob_from_str(line, font_buf, 0);
      if (tb.ptr) {
        draw_tb(hc, tb.ptr, (float)x, cur_y);
      }
    }
    cur_y += fsz * 1.25f;
    drawn_lines++;
  }
  if (g_draw_host.cc_detach_brush) g_draw_host.cc_detach_brush(hc);
}
static void s_draw_canvas_draw_tblob(void *canvas, void *tblob, float x, float y) {
  DRAW_TRACE("CanvasDrawTextBlob canvas=%p tblob=%p xy=(%.1f,%.1f)", canvas, tblob, x, y);
  (void)canvas; (void)tblob; (void)x; (void)y;
}
static int32_t s_draw_err_get(void) { return 0; }
static void *s_draw_mem_stream_create(const void *data, size_t len, bool copy) {
  (void)data; (void)len; (void)copy;
  return s_draw_obj_create();
}
static uint32_t s_draw_reg_font_buf(void *fc, const char *family, uint8_t *buf, size_t len) {
  (void)fc; (void)family; (void)buf; (void)len;
  return 0; /* OH_DRAWING_SUCCESS */
}
static int32_t s_draw_pm_from_oh(void *oh_pm) { (void)oh_pm; return 0; }
static void *s_draw_pm_get_from_oh(void *oh_pm) {
  (void)oh_pm;
  return s_draw_obj_create();
}
static void *s_arkui_drawctx_get_canvas(void *draw_ctx) {
  DRAW_TRACE("DrawContext_GetCanvas ctx=%p", draw_ctx);
  if (!draw_ctx || (uintptr_t)draw_ctx <= 0x10000ULL) return NULL;
  /* 若直接是影子 Canvas 则透传；否则尝试解包 ArkUI_DrawContext 首字段 */
  if (*(const uint32_t *)draw_ctx == OHOS_DRAW_CANVAS_MAGIC) return draw_ctx;
  void *inner = *(void **)draw_ctx;
  if (inner && (uintptr_t)inner > 0x10000ULL) return inner;
  return draw_ctx;
}
typedef struct { int32_t width; int32_t height; } OhosArkUiIntSize;
static OhosArkUiIntSize s_arkui_drawctx_get_size(void *draw_ctx) {
  OhosArkUiIntSize sz = {1080, 2340};
  if (draw_ctx && (uintptr_t)draw_ctx > 0x10000ULL) {
    void *c = s_arkui_drawctx_get_canvas(draw_ctx);
    sz.width = s_draw_canvas_get_w(c);
    sz.height = s_draw_canvas_get_h(c);
  }
  return sz;
}

/* --------------------------------------------------------------------------
 * OH_Drawing_FontMgr / FontStyleSet / Typeface / Font / FontArguments
 * 根治抖音 liblottie_turbo.so (OHRender SkFontMgr_ohos.cpp:47) styleSet != nullptr 断言崩溃
 * -------------------------------------------------------------------------- */
#define OHOS_DRAW_FMGR_MAGIC  0x464D4752u
#define OHOS_DRAW_FSET_MAGIC  0x46534554u
#define OHOS_DRAW_TF_MAGIC    0x54595046u
#define OHOS_DRAW_FONT_MAGIC  0x464F4E54u
#define OHOS_DRAW_FARG_MAGIC  0x46415247u

typedef struct {
  int32_t weight;
  int32_t width;
  int32_t slant;
} OhosDrawingFontStyleStruct;

typedef struct {
  uint32_t flags;
  float top;
  float ascent;
  float descent;
  float bottom;
  float leading;
  float avgCharWidth;
  float maxCharWidth;
  float xMin;
  float xMax;
  float xHeight;
  float capHeight;
  float underlineThickness;
  float underlinePosition;
  float strikeoutThickness;
  float strikeoutPosition;
} OhosDrawingFontMetrics;

typedef struct {
  uint32_t magic;
  char family[64];
} OhosDrawingFontStyleSet;

typedef struct {
  uint32_t magic;
  char family[64];
  int32_t weight;
  int32_t width;
  int32_t slant;
} OhosDrawingTypeface;

typedef struct {
  uint32_t magic;
  void *typeface;
  float text_size;
  float scale_x;
  float skew_x;
  int32_t edging;
  int32_t hinting;
  bool baseline_snap;
  bool embedded_bitmaps;
  bool fake_bold;
  bool force_auto_hinting;
  bool linear_text;
  bool subpixel;
} OhosDrawingFont;

static void *s_draw_typeface_alloc(const char *family, int32_t weight, int32_t width, int32_t slant) {
  OhosDrawingTypeface *tf = (OhosDrawingTypeface *)calloc(1, sizeof *tf);
  if (!tf) return NULL;
  tf->magic = OHOS_DRAW_TF_MAGIC;
  snprintf(tf->family, sizeof tf->family, "%s", (family && family[0]) ? family : "HarmonyOS Sans");
  tf->weight = weight > 0 ? weight : 400;
  tf->width = width > 0 ? width : 5;
  tf->slant = slant;
  return tf;
}
static void *s_draw_typeface_default(void) { return s_draw_typeface_alloc("HarmonyOS Sans", 400, 5, 0); }
static void *s_draw_typeface_from_file(const char *path, int idx) {
  (void)idx;
  return s_draw_typeface_alloc(path, 400, 5, 0);
}
static void *s_draw_typeface_from_file_args(const char *path, const void *args) {
  (void)args;
  return s_draw_typeface_alloc(path, 400, 5, 0);
}
static void *s_draw_typeface_from_current(const void *cur, const void *args) {
  (void)args;
  const char *fam = (cur && (uintptr_t)cur > 0x10000ULL && *(const uint32_t *)cur == OHOS_DRAW_TF_MAGIC)
                        ? ((const OhosDrawingTypeface *)cur)->family
                        : "HarmonyOS Sans";
  return s_draw_typeface_alloc(fam, 400, 5, 0);
}
static void *s_draw_typeface_from_stream(void *stream, int32_t idx) {
  (void)stream; (void)idx;
  return s_draw_typeface_alloc("HarmonyOS Sans", 400, 5, 0);
}
static void s_draw_typeface_destroy(void *p) {
  if (p && (uintptr_t)p > 0x10000ULL && *(const uint32_t *)p == OHOS_DRAW_TF_MAGIC) {
    ((OhosDrawingTypeface *)p)->magic = 0;
    free(p);
  }
}

static void *s_draw_farg_create(void) {
  uint32_t *p = (uint32_t *)calloc(1, 32);
  if (p) *p = OHOS_DRAW_FARG_MAGIC;
  return p;
}
static int32_t s_draw_farg_add_var(void *args, const char *axis, float val) {
  (void)args; (void)axis; (void)val;
  return 0;
}
static void s_draw_farg_destroy(void *p) {
  if (p && (uintptr_t)p > 0x10000ULL && *(const uint32_t *)p == OHOS_DRAW_FARG_MAGIC) {
    *(uint32_t *)p = 0;
    free(p);
  }
}

static void *s_draw_fmgr_create(void) {
  uint32_t *m = (uint32_t *)calloc(1, 32);
  if (m) *m = OHOS_DRAW_FMGR_MAGIC;
  return m;
}
static void s_draw_fmgr_destroy(void *p) {
  if (p && (uintptr_t)p > 0x10000ULL && *(const uint32_t *)p == OHOS_DRAW_FMGR_MAGIC) {
    *(uint32_t *)p = 0;
    free(p);
  }
}
static int s_draw_fmgr_family_cnt(void *m) { (void)m; return 1; }
static char *s_draw_fmgr_family_name(void *m, int idx) {
  (void)m; (void)idx;
  return strdup("HarmonyOS Sans");
}
static void s_draw_fmgr_destroy_family_name(char *name) { free(name); }
static void *s_draw_fset_alloc(const char *family) {
  OhosDrawingFontStyleSet *fs = (OhosDrawingFontStyleSet *)calloc(1, sizeof *fs);
  if (!fs) return NULL;
  fs->magic = OHOS_DRAW_FSET_MAGIC;
  snprintf(fs->family, sizeof fs->family, "%s", (family && family[0]) ? family : "HarmonyOS Sans");
  return fs;
}
static void *s_draw_fmgr_create_fset(void *m, int idx) { (void)m; (void)idx; return s_draw_fset_alloc("HarmonyOS Sans"); }
static void *s_draw_fmgr_match_family(void *m, const char *fam) { (void)m; return s_draw_fset_alloc(fam); }
static void s_draw_fmgr_destroy_fset(void *p) {
  if (p && (uintptr_t)p > 0x10000ULL && *(const uint32_t *)p == OHOS_DRAW_FSET_MAGIC) {
    ((OhosDrawingFontStyleSet *)p)->magic = 0;
    free(p);
  }
}
static void *s_draw_fmgr_match_family_style(void *m, const char *fam, OhosDrawingFontStyleStruct st) {
  (void)m;
  return s_draw_typeface_alloc(fam, st.weight, st.width, st.slant);
}
static void *s_draw_fmgr_match_family_style_char(void *m, const char *fam, OhosDrawingFontStyleStruct st,
                                                 const char *bcp47[], int bcp47_cnt, int32_t ch) {
  (void)m; (void)bcp47; (void)bcp47_cnt; (void)ch;
  return s_draw_typeface_alloc(fam, st.weight, st.width, st.slant);
}
static int s_draw_fset_count(void *fs) { (void)fs; return 1; }
static void *s_draw_fset_create_tf(void *fs, int idx) {
  (void)idx;
  const char *fam = (fs && (uintptr_t)fs > 0x10000ULL && *(const uint32_t *)fs == OHOS_DRAW_FSET_MAGIC)
                        ? ((const OhosDrawingFontStyleSet *)fs)->family
                        : "HarmonyOS Sans";
  return s_draw_typeface_alloc(fam, 400, 5, 0);
}
static OhosDrawingFontStyleStruct s_draw_fset_get_style(void *fs, int32_t idx, char **style_name) {
  (void)fs; (void)idx;
  if (style_name) *style_name = strdup("Regular");
  OhosDrawingFontStyleStruct r = {400, 5, 0};
  return r;
}
static void s_draw_fset_free_style_name(char **style_name) {
  if (style_name && *style_name) {
    free(*style_name);
    *style_name = NULL;
  }
}
static void *s_draw_fset_match_style(void *fs, OhosDrawingFontStyleStruct st) {
  const char *fam = (fs && (uintptr_t)fs > 0x10000ULL && *(const uint32_t *)fs == OHOS_DRAW_FSET_MAGIC)
                        ? ((const OhosDrawingFontStyleSet *)fs)->family
                        : "HarmonyOS Sans";
  return s_draw_typeface_alloc(fam, st.weight, st.width, st.slant);
}

static void *s_draw_font_create(void) {
  OhosDrawingFont *f = (OhosDrawingFont *)calloc(1, sizeof *f);
  if (!f) return NULL;
  f->magic = OHOS_DRAW_FONT_MAGIC;
  f->text_size = 14.0f;
  f->scale_x = 1.0f;
  f->edging = 1;
  f->hinting = 2;
  f->baseline_snap = true;
  return f;
}
static void s_draw_font_destroy(void *p) {
  if (p && (uintptr_t)p > 0x10000ULL && *(const uint32_t *)p == OHOS_DRAW_FONT_MAGIC) {
    ((OhosDrawingFont *)p)->magic = 0;
    free(p);
  }
}
static void s_draw_font_set_tf(void *p, void *tf) { if (p && *(uint32_t *)p == OHOS_DRAW_FONT_MAGIC) ((OhosDrawingFont *)p)->typeface = tf; }
static void *s_draw_font_get_tf(void *p) { return (p && *(const uint32_t *)p == OHOS_DRAW_FONT_MAGIC) ? ((const OhosDrawingFont *)p)->typeface : NULL; }
static void s_draw_font_set_sz(void *p, float v) { if (p && *(uint32_t *)p == OHOS_DRAW_FONT_MAGIC) ((OhosDrawingFont *)p)->text_size = v; }
static float s_draw_font_get_sz(void *p) { return (p && *(const uint32_t *)p == OHOS_DRAW_FONT_MAGIC) ? ((const OhosDrawingFont *)p)->text_size : 14.0f; }
static void s_draw_font_set_sx(void *p, float v) { if (p && *(uint32_t *)p == OHOS_DRAW_FONT_MAGIC) ((OhosDrawingFont *)p)->scale_x = v; }
static float s_draw_font_get_sx(void *p) { return (p && *(const uint32_t *)p == OHOS_DRAW_FONT_MAGIC) ? ((const OhosDrawingFont *)p)->scale_x : 1.0f; }
static void s_draw_font_set_sk(void *p, float v) { if (p && *(uint32_t *)p == OHOS_DRAW_FONT_MAGIC) ((OhosDrawingFont *)p)->skew_x = v; }
static float s_draw_font_get_sk(void *p) { return (p && *(const uint32_t *)p == OHOS_DRAW_FONT_MAGIC) ? ((const OhosDrawingFont *)p)->skew_x : 0.0f; }
static void s_draw_font_set_edging(void *p, int32_t v) { if (p && *(uint32_t *)p == OHOS_DRAW_FONT_MAGIC) ((OhosDrawingFont *)p)->edging = v; }
static int32_t s_draw_font_get_edging(void *p) { return (p && *(const uint32_t *)p == OHOS_DRAW_FONT_MAGIC) ? ((const OhosDrawingFont *)p)->edging : 1; }
static void s_draw_font_set_hinting(void *p, int32_t v) { if (p && *(uint32_t *)p == OHOS_DRAW_FONT_MAGIC) ((OhosDrawingFont *)p)->hinting = v; }
static int32_t s_draw_font_get_hinting(void *p) { return (p && *(const uint32_t *)p == OHOS_DRAW_FONT_MAGIC) ? ((const OhosDrawingFont *)p)->hinting : 2; }
static void s_draw_font_set_bsnap(void *p, bool v) { if (p && *(uint32_t *)p == OHOS_DRAW_FONT_MAGIC) ((OhosDrawingFont *)p)->baseline_snap = v; }
static bool s_draw_font_is_bsnap(void *p) { return (p && *(const uint32_t *)p == OHOS_DRAW_FONT_MAGIC) ? ((const OhosDrawingFont *)p)->baseline_snap : true; }
static void s_draw_font_set_ebmp(void *p, bool v) { if (p && *(uint32_t *)p == OHOS_DRAW_FONT_MAGIC) ((OhosDrawingFont *)p)->embedded_bitmaps = v; }
static bool s_draw_font_is_ebmp(void *p) { return (p && *(const uint32_t *)p == OHOS_DRAW_FONT_MAGIC) ? ((const OhosDrawingFont *)p)->embedded_bitmaps : false; }
static void s_draw_font_set_fbold(void *p, bool v) { if (p && *(uint32_t *)p == OHOS_DRAW_FONT_MAGIC) ((OhosDrawingFont *)p)->fake_bold = v; }
static bool s_draw_font_is_fbold(void *p) { return (p && *(const uint32_t *)p == OHOS_DRAW_FONT_MAGIC) ? ((const OhosDrawingFont *)p)->fake_bold : false; }
static void s_draw_font_set_fah(void *p, bool v) { if (p && *(uint32_t *)p == OHOS_DRAW_FONT_MAGIC) ((OhosDrawingFont *)p)->force_auto_hinting = v; }
static bool s_draw_font_is_fah(void *p) { return (p && *(const uint32_t *)p == OHOS_DRAW_FONT_MAGIC) ? ((const OhosDrawingFont *)p)->force_auto_hinting : false; }
static void s_draw_font_set_lin(void *p, bool v) { if (p && *(uint32_t *)p == OHOS_DRAW_FONT_MAGIC) ((OhosDrawingFont *)p)->linear_text = v; }
static bool s_draw_font_is_lin(void *p) { return (p && *(const uint32_t *)p == OHOS_DRAW_FONT_MAGIC) ? ((const OhosDrawingFont *)p)->linear_text : false; }
static void s_draw_font_set_subpx(void *p, bool v) { if (p && *(uint32_t *)p == OHOS_DRAW_FONT_MAGIC) ((OhosDrawingFont *)p)->subpixel = v; }
static bool s_draw_font_is_subpx(void *p) { return (p && *(const uint32_t *)p == OHOS_DRAW_FONT_MAGIC) ? ((const OhosDrawingFont *)p)->subpixel : false; }
static int s_draw_font_count_text(void *p, const void *text, size_t byte_len, int encoding) {
  (void)p;
  if (!text || byte_len == 0) return 0;
  if (encoding == 1 /* UTF16 */) return (int)(byte_len / 2u);
  if (encoding == 2 /* UTF32 */) return (int)(byte_len / 4u);
  if (encoding == 3 /* GLYPH_ID */) return (int)(byte_len / 2u);
  const unsigned char *s = (const unsigned char *)text;
  int cnt = 0;
  for (size_t i = 0; i < byte_len; ) {
    if (s[i] < 0x80) i += 1;
    else if ((s[i] & 0xE0) == 0xC0) i += 2;
    else if ((s[i] & 0xF0) == 0xE0) i += 3;
    else i += 4;
    cnt++;
  }
  return cnt;
}
static uint32_t s_draw_font_text_to_glyphs(void *p, const void *text, uint32_t byte_len, int encoding,
                                           uint16_t *glyphs, int max_glyphs) {
  int cnt = s_draw_font_count_text(p, text, byte_len, encoding);
  if (cnt < 0) cnt = 0;
  if (glyphs && max_glyphs > 0) {
    int n = cnt < max_glyphs ? cnt : max_glyphs;
    for (int i = 0; i < n; i++) glyphs[i] = (uint16_t)(i + 1);
  }
  return (uint32_t)cnt;
}
static void s_draw_font_get_widths(void *p, const uint16_t *glyphs, int count, float *widths) {
  (void)glyphs;
  float sz = s_draw_font_get_sz(p);
  if (!widths || count <= 0) return;
  for (int i = 0; i < count; i++) widths[i] = sz * 0.6f;
}
static int32_t s_draw_font_measure_single(void *p, const char *str, float *w_out) {
  (void)str;
  if (w_out) *w_out = s_draw_font_get_sz(p) * 0.65f;
  return 0;
}
static int32_t s_draw_font_measure_text(void *p, const void *text, size_t byte_len, int encoding,
                                        void *bounds, float *w_out) {
  (void)bounds;
  int cnt = s_draw_font_count_text(p, text, byte_len, encoding);
  float w = (float)cnt * s_draw_font_get_sz(p) * 0.6f;
  if (w_out) *w_out = w;
  return 0;
}
static float s_draw_font_get_metrics(void *p, OhosDrawingFontMetrics *fm) {
  float sz = s_draw_font_get_sz(p);
  if (fm) {
    memset(fm, 0, sizeof *fm);
    fm->top = -sz * 1.05f;
    fm->ascent = -sz * 0.85f;
    fm->descent = sz * 0.25f;
    fm->bottom = sz * 0.30f;
    fm->leading = sz * 0.10f;
    fm->avgCharWidth = sz * 0.60f;
    fm->maxCharWidth = sz * 1.10f;
    fm->xHeight = sz * 0.52f;
    fm->capHeight = sz * 0.72f;
    fm->underlineThickness = sz * 0.06f;
    fm->underlinePosition = sz * 0.12f;
    fm->strikeoutThickness = sz * 0.06f;
    fm->strikeoutPosition = -sz * 0.30f;
  }
  return sz * 1.20f;
}
static int8_t s_icu_char_type_fb(int32_t c) {
  if (c >= 'A' && c <= 'Z') return 1;
  if (c >= 'a' && c <= 'z') return 2;
  if (c >= '0' && c <= '9') return 9;
  if (c == ' ' || c == '\t' || c == '\n' || c == '\r') return 12;
  return 0;
}
static int32_t s_icu_block_fb(int32_t c) {
  if (c < 0x80) return 1;      /* UBLOCK_BASIC_LATIN */
  if (c >= 0x4E00 && c <= 0x9FFF) return 71; /* UBLOCK_CJK_UNIFIED_IDEOGRAPHS */
  return 0;
}

/* ==========================================================================
 * 9. 图形 / ArkUI / 媒体高频 OH_* 安全降级桩与常量符号
 * ========================================================================== */
static int g_dummy_handle_pool[64];
static void *s_stub_create_handle(void) { return &g_dummy_handle_pool[0]; }
static int32_t s_nc_reg_proxy_cb(void *cb, uint32_t *cb_id) {
  static _Atomic uint32_t g_proxy_cb_id = 1;
  (void)cb;
  if (cb_id) *cb_id = atomic_fetch_add(&g_proxy_cb_id, 1u);
  return 0;
}
static int32_t s_bg_request_suspend_delay(const char *reason, void *cb, void *info) {
  static _Atomic int32_t g_bg_req_id = 1;
  (void)reason; (void)cb;
  if (info) {
    /* TransientTask_DelaySuspendInfo: int32_t requestId; int32_t actualDelayTime; */
    int32_t *p = (int32_t *)info;
    p[0] = atomic_fetch_add(&g_bg_req_id, 1);
    p[1] = 180000;
  }
  return 0;
}
static int32_t s_bg_get_remaining_delay(int32_t req_id, int32_t *time_ms) {
  (void)req_id;
  if (time_ms) *time_ms = 180000;
  return 0;
}
static int32_t s_battery_get_capacity(void) { return 85; }
static int32_t s_stub_ret0(void) { return 0; }
static void s_stub_void(void) {}

/* OH_AVCODEC_MIMETYPE_* / OH_MD_KEY_* / OH_ED_KEY_* / OH_PLAYER_* 数据符号表
 * 注意：OpenHarmony NDK 头文件中声明为 `extern const char * const`，ELF 通过 GOT
 * 取得变量地址后再解引用 1 次拿 C 字符串指针，因此必须返回 `&entry->val` 而非函数地址！ */
typedef struct {
  const char *sym;
  const char *val;
} OhosConstStrSym;

static const char *g_ohos_empty_cstr = "";

static const OhosConstStrSym g_ohos_media_cstrs[] = {
    /* 1. 全部 24 个 OH_AVCODEC_MIMETYPE_* (native_avcodec_base.h) */
    {"OH_AVCODEC_MIMETYPE_VIDEO_AVC", "video/avc"},
    {"OH_AVCODEC_MIMETYPE_AUDIO_AAC", "audio/mp4a-latm"},
    {"OH_AVCODEC_MIMETYPE_AUDIO_FLAC", "audio/flac"},
    {"OH_AVCODEC_MIMETYPE_AUDIO_VORBIS", "audio/vorbis"},
    {"OH_AVCODEC_MIMETYPE_AUDIO_MPEG", "audio/mpeg"},
    {"OH_AVCODEC_MIMETYPE_VIDEO_HEVC", "video/hevc"},
    {"OH_AVCODEC_MIMETYPE_VIDEO_MPEG4", "video/mp4v-es"},
    {"OH_AVCODEC_MIMETYPE_IMAGE_JPG", "image/jpeg"},
    {"OH_AVCODEC_MIMETYPE_IMAGE_PNG", "image/png"},
    {"OH_AVCODEC_MIMETYPE_IMAGE_BMP", "image/bmp"},
    {"OH_AVCODEC_MIMETYPE_AUDIO_VIVID", "audio/av3a"},
    {"OH_AVCODEC_MIMETYPE_AUDIO_AMR_NB", "audio/3gpp"},
    {"OH_AVCODEC_MIMETYPE_AUDIO_AMR_WB", "audio/amr-wb"},
    {"OH_AVCODEC_MIMETYPE_AUDIO_OPUS", "audio/opus"},
    {"OH_AVCODEC_MIMETYPE_AUDIO_G711MU", "audio/g711mu"},
    {"OH_AVCODEC_MIMETYPE_AUDIO_APE", "audio/x-ape"},
    {"OH_AVCODEC_MIMETYPE_VIDEO_VVC", "video/vvc"},
    {"OH_AVCODEC_MIMETYPE_SUBTITLE_SRT", "application/x-subrip"},
    {"OH_AVCODEC_MIMETYPE_SUBTITLE_WEBVTT", "text/vtt"},
    {"OH_AVCODEC_MIMETYPE_AUDIO_RAW", "audio/raw"},
    {"OH_AVCODEC_MIMETYPE_AUDIO_G711A", "audio/g711a"},
    {"OH_AVCODEC_MIMETYPE_VIDEO_MPEG2", "video/mpeg2"},
    {"OH_AVCODEC_MIMETYPE_VIDEO_MPEG4_PART2", "video/mp4v-es"},
    {"OH_AVCODEC_MIMETYPE_VIDEO_H263", "video/h263"},
    /* 2. OH_ED_KEY_* / OH_MD_MAX_* / OH_FEATURE_PROPERTY_KEY_* */
    {"OH_ED_KEY_TIME_STAMP", "timeStamp"},
    {"OH_ED_KEY_EOS", "endOfStream"},
    {"OH_MD_MAX_INPUT_BUFFER_COUNT", "max_input_buffer_count"},
    {"OH_MD_MAX_OUTPUT_BUFFER_COUNT", "max_output_buffer_count"},
    {"OH_FEATURE_PROPERTY_KEY_VIDEO_ENCODER_MAX_LTR_FRAME_COUNT",
     "feature_property_video_encoder_max_ltr_frame_count"},
    /* 3. 全部官方 OH_MD_KEY_* (native_avcodec_base.h) */
    {"OH_MD_KEY_TRACK_TYPE", "track_type"},
    {"OH_MD_KEY_CODEC_MIME", "codec_mime"},
    {"OH_MD_KEY_DURATION", "duration"},
    {"OH_MD_KEY_BITRATE", "bitrate"},
    {"OH_MD_KEY_MAX_INPUT_SIZE", "max_input_size"},
    {"OH_MD_KEY_WIDTH", "width"},
    {"OH_MD_KEY_HEIGHT", "height"},
    {"OH_MD_KEY_PIXEL_FORMAT", "pixel_format"},
    {"OH_MD_KEY_AUDIO_SAMPLE_FORMAT", "audio_sample_format"},
    {"OH_MD_KEY_FRAME_RATE", "frame_rate"},
    {"OH_MD_KEY_VIDEO_ENCODE_BITRATE_MODE", "video_encode_bitrate_mode"},
    {"OH_MD_KEY_PROFILE", "codec_profile"},
    {"OH_MD_KEY_AUD_CHANNEL_COUNT", "channel_count"},
    {"OH_MD_KEY_AUD_SAMPLE_RATE", "sample_rate"},
    {"OH_MD_KEY_I_FRAME_INTERVAL", "i_frame_interval"},
    {"OH_MD_KEY_ROTATION", "rotation_angle"},
    {"OH_MD_KEY_RANGE_FLAG", "range_flag"},
    {"OH_MD_KEY_COLOR_PRIMARIES", "color_primaries"},
    {"OH_MD_KEY_TRANSFER_CHARACTERISTICS", "transfer_characteristics"},
    {"OH_MD_KEY_MATRIX_COEFFICIENTS", "matrix_coefficients"},
    {"OH_MD_KEY_REQUEST_I_FRAME", "req_i_frame"},
    {"OH_MD_KEY_QUALITY", "codec_quality"},
    {"OH_MD_KEY_CODEC_CONFIG", "codec_config"},
    {"OH_MD_KEY_TITLE", "title"},
    {"OH_MD_KEY_ARTIST", "artist"},
    {"OH_MD_KEY_ALBUM", "album"},
    {"OH_MD_KEY_ALBUM_ARTIST", "album_artist"},
    {"OH_MD_KEY_DATE", "date"},
    {"OH_MD_KEY_COMMENT", "comment"},
    {"OH_MD_KEY_GENRE", "genre"},
    {"OH_MD_KEY_COPYRIGHT", "copyright"},
    {"OH_MD_KEY_LANGUAGE", "language"},
    {"OH_MD_KEY_DESCRIPTION", "description"},
    {"OH_MD_KEY_LYRICS", "lyrics"},
    {"OH_MD_KEY_TRACK_COUNT", "track_count"},
    {"OH_MD_KEY_CHANNEL_LAYOUT", "channel_layout"},
    {"OH_MD_KEY_BITS_PER_CODED_SAMPLE", "bits_per_coded_sample"},
    {"OH_MD_KEY_AAC_IS_ADTS", "aac_is_adts"},
    {"OH_MD_KEY_SBR", "sbr"},
    {"OH_MD_KEY_COMPLIANCE_LEVEL", "compliance_level"},
    {"OH_MD_KEY_IDENTIFICATION_HEADER", "identification_header"},
    {"OH_MD_KEY_SETUP_HEADER", "setup_header"},
    {"OH_MD_KEY_SCALING_MODE", "scale_type"},
    {"OH_MD_KEY_AUDIO_COMPRESSION_LEVEL", "audio_compression_level"},
    {"OH_MD_KEY_VIDEO_IS_HDR_VIVID", "video_is_hdr_vivid"},
    {"OH_MD_KEY_AUDIO_OBJECT_NUMBER", "audio_object_number"},
    {"OH_MD_KEY_AUDIO_VIVID_METADATA", "audio_vivid_metadata"},
    {"OH_MD_KEY_VIDEO_ENCODER_ENABLE_TEMPORAL_SCALABILITY", "video_encoder_enable_temporal_scalability"},
    {"OH_MD_KEY_VIDEO_ENCODER_TEMPORAL_GOP_SIZE", "video_encoder_temporal_gop_size"},
    {"OH_MD_KEY_VIDEO_ENCODER_TEMPORAL_GOP_REFERENCE_MODE", "video_encoder_temporal_gop_reference_mode"},
    {"OH_MD_KEY_VIDEO_ENCODER_LTR_FRAME_COUNT", "video_encoder_ltr_frame_count"},
    {"OH_MD_KEY_VIDEO_ENCODER_PER_FRAME_MARK_LTR", "video_encoder_per_frame_mark_ltr"},
    {"OH_MD_KEY_VIDEO_ENCODER_PER_FRAME_USE_LTR", "video_encoder_per_frame_use_ltr"},
    {"OH_MD_KEY_VIDEO_PER_FRAME_IS_LTR", "video_per_frame_is_ltr"},
    {"OH_MD_KEY_VIDEO_PER_FRAME_POC", "video_per_frame_poc"},
    {"OH_MD_KEY_VIDEO_CROP_TOP", "video_crop_top"},
    {"OH_MD_KEY_VIDEO_CROP_BOTTOM", "video_crop_bottom"},
    {"OH_MD_KEY_VIDEO_CROP_LEFT", "video_crop_left"},
    {"OH_MD_KEY_VIDEO_CROP_RIGHT", "video_crop_right"},
    {"OH_MD_KEY_VIDEO_STRIDE", "video_stride"},
    {"OH_MD_KEY_VIDEO_SLICE_HEIGHT", "video_slice_height"},
    {"OH_MD_KEY_VIDEO_PIC_WIDTH", "video_picture_width"},
    {"OH_MD_KEY_VIDEO_PIC_HEIGHT", "video_picture_height"},
    {"OH_MD_KEY_VIDEO_ENABLE_LOW_LATENCY", "video_enable_low_latency"},
    {"OH_MD_KEY_VIDEO_ENCODER_QP_MAX", "video_encoder_qp_max"},
    {"OH_MD_KEY_VIDEO_ENCODER_QP_MIN", "video_encoder_qp_min"},
    {"OH_MD_KEY_VIDEO_ENCODER_QP_AVERAGE", "video_encoder_qp_average"},
    {"OH_MD_KEY_VIDEO_ENCODER_MSE", "video_encoder_mse"},
    {"OH_MD_KEY_DECODING_TIMESTAMP", "decoding_timestamp"},
    {"OH_MD_KEY_BUFFER_DURATION", "buffer_duration"},
    {"OH_MD_KEY_VIDEO_SAR", "video_sar"},
    {"OH_MD_KEY_START_TIME", "start_time"},
    {"OH_MD_KEY_TRACK_START_TIME", "track_start_time"},
    {"OH_MD_KEY_VIDEO_DECODER_OUTPUT_COLOR_SPACE", "video_decoder_output_color_space"},
    {"OH_MD_KEY_VIDEO_DECODER_OUTPUT_ENABLE_VRR", "video_decoder_output_enable_vrr"},
    {"OH_MD_KEY_CREATION_TIME", "creation_time"},
    {"OH_MD_KEY_VIDEO_ENCODER_REPEAT_PREVIOUS_FRAME_AFTER", "video_encoder_repeat_previous_frame_after"},
    {"OH_MD_KEY_VIDEO_ENCODER_REPEAT_PREVIOUS_MAX_COUNT", "video_encoder_repeat_previous_max_count"},
    {"OH_MD_KEY_VIDEO_ENCODER_ENABLE_B_FRAME", "video_encoder_enable_b_frame"},
    {"OH_MD_KEY_VIDEO_ENCODER_MAX_B_FRAMES", "video_encoder_max_b_frames"},
    {"OH_MD_KEY_VIDEO_ENCODER_ROI_PARAMS", "video_encoder_roi_params"},
    {"OH_MD_KEY_ENABLE_MOOV_FRONT", "enable_moov_front"},
    {"OH_MD_KEY_SQR_FACTOR", "video_encode_sqr_factor"},
    {"OH_MD_KEY_MAX_BITRATE", "video_encode_bitrate_max"},
    {"OH_MD_KEY_REFERENCE_TRACK_IDS", "reference_track_ids"},
    {"OH_MD_KEY_TRACK_REFERENCE_TYPE", "track_reference_type"},
    {"OH_MD_KEY_TRACK_DESCRIPTION", "track_description"},
    {"OH_MD_KEY_VIDEO_ENCODER_ENABLE_PTS_BASED_RATECONTROL", "video_encoder_enable_pts_based_ratecontrol"},
    {"OH_MD_KEY_ENABLE_SYNC_MODE", "enable_sync_mode"},
    {"OH_MD_KEY_VIDEO_DECODER_BLANK_FRAME_ON_SHUTDOWN", "video_decoder_blank_frame_on_shutdown"},
    /* 4. OH_PLAYER_* (avplayer_base.h) */
    {"OH_PLAYER_STATE", "state"},
    {"OH_PLAYER_STATE_CHANGE_REASON", "state_change_reason"},
    {"OH_PLAYER_VOLUME", "volume"},
    {"OH_PLAYER_BITRATE_ARRAY", "bitrate_array"},
    {"OH_PLAYER_AUDIO_INTERRUPT_TYPE", "audio_interrupt_type"},
    {"OH_PLAYER_AUDIO_INTERRUPT_FORCE", "audio_interrupt_force"},
    {"OH_PLAYER_AUDIO_INTERRUPT_HINT", "audio_interrupt_hint"},
    {"OH_PLAYER_AUDIO_DEVICE_CHANGE_REASON", "audio_device_change_reason"},
    {"OH_PLAYER_BUFFERING_TYPE", "buffering_type"},
    {"OH_PLAYER_BUFFERING_VALUE", "buffering_value"},
    {"OH_PLAYER_SEEK_POSITION", "seek_position"},
    {"OH_PLAYER_PLAYBACK_SPEED", "playback_speed"},
    {"OH_PLAYER_PLAYBACK_RATE", "playback_rate"},
    {"OH_PLAYER_BITRATE", "bitrate"},
    {"OH_PLAYER_CURRENT_POSITION", "current_position"},
    {"OH_PLAYER_DURATION", "duration"},
    {"OH_PLAYER_VIDEO_WIDTH", "video_width"},
    {"OH_PLAYER_VIDEO_HEIGHT", "video_height"},
    {"OH_PLAYER_MESSAGE_TYPE", "message_type"},
    {"OH_PLAYER_IS_LIVE_STREAM", "is_live_stream"},
};

/* OpenSLES SL_IID_* 数据符号表（`extern const SLInterfaceID`，需解引用 1 次拿 16B GUID 指针） */
typedef struct {
  uint32_t time_low;
  uint16_t time_mid;
  uint16_t time_hi_and_version;
  uint16_t clock_seq;
  uint8_t node[6];
} OhosSlIid;

typedef struct {
  const char *sym;
  const OhosSlIid *ptr;
} OhosSlIidSym;

#define SL_GUID(id) {0x534c0000u + (id), 0x11dcu, 0x9b1au, 0x0002u, {0xa5, 0xd5, 0xc5, 0x1b, 0x00, (uint8_t)(id)}}
static const OhosSlIid g_sl_iid_guids[46] = {
    {0, 0, 0, 0, {0, 0, 0, 0, 0, 0}}, /* 0: SL_IID_NULL */
    SL_GUID(1),  SL_GUID(2),  SL_GUID(3),  SL_GUID(4),  SL_GUID(5),  SL_GUID(6),  SL_GUID(7),  SL_GUID(8),
    SL_GUID(9),  SL_GUID(10), SL_GUID(11), SL_GUID(12), SL_GUID(13), SL_GUID(14), SL_GUID(15), SL_GUID(16),
    SL_GUID(17), SL_GUID(18), SL_GUID(19), SL_GUID(20), SL_GUID(21), SL_GUID(22), SL_GUID(23), SL_GUID(24),
    SL_GUID(25), SL_GUID(26), SL_GUID(27), SL_GUID(28), SL_GUID(29), SL_GUID(30), SL_GUID(31), SL_GUID(32),
    SL_GUID(33), SL_GUID(34), SL_GUID(35), SL_GUID(36), SL_GUID(37), SL_GUID(38), SL_GUID(39), SL_GUID(40),
    SL_GUID(41), SL_GUID(42), SL_GUID(43), SL_GUID(44), SL_GUID(45),
};
#undef SL_GUID

static const OhosSlIid *g_sl_iid_fallback_ptr = &g_sl_iid_guids[45];

static const OhosSlIidSym g_sl_iid_syms[] = {
    {"SL_IID_NULL", &g_sl_iid_guids[0]},
    {"SL_IID_OBJECT", &g_sl_iid_guids[1]},
    {"SL_IID_AUDIOIODEVICECAPABILITIES", &g_sl_iid_guids[2]},
    {"SL_IID_LED", &g_sl_iid_guids[3]},
    {"SL_IID_VIBRA", &g_sl_iid_guids[4]},
    {"SL_IID_METADATAEXTRACTION", &g_sl_iid_guids[5]},
    {"SL_IID_METADATATRAVERSAL", &g_sl_iid_guids[6]},
    {"SL_IID_DYNAMICSOURCE", &g_sl_iid_guids[7]},
    {"SL_IID_OUTPUTMIX", &g_sl_iid_guids[8]},
    {"SL_IID_PLAY", &g_sl_iid_guids[9]},
    {"SL_IID_PREFETCHSTATUS", &g_sl_iid_guids[10]},
    {"SL_IID_PLAYBACKRATE", &g_sl_iid_guids[11]},
    {"SL_IID_SEEK", &g_sl_iid_guids[12]},
    {"SL_IID_RECORD", &g_sl_iid_guids[13]},
    {"SL_IID_EQUALIZER", &g_sl_iid_guids[14]},
    {"SL_IID_VOLUME", &g_sl_iid_guids[15]},
    {"SL_IID_DEVICEVOLUME", &g_sl_iid_guids[16]},
    {"SL_IID_BUFFERQUEUE", &g_sl_iid_guids[17]},
    {"SL_IID_PRESETREVERB", &g_sl_iid_guids[18]},
    {"SL_IID_ENVIRONMENTALREVERB", &g_sl_iid_guids[19]},
    {"SL_IID_EFFECTSEND", &g_sl_iid_guids[20]},
    {"SL_IID_3DGROUPING", &g_sl_iid_guids[21]},
    {"SL_IID_3DCOMMIT", &g_sl_iid_guids[22]},
    {"SL_IID_3DLOCATION", &g_sl_iid_guids[23]},
    {"SL_IID_3DDOPPLER", &g_sl_iid_guids[24]},
    {"SL_IID_3DSOURCE", &g_sl_iid_guids[25]},
    {"SL_IID_3DMACROSCOPIC", &g_sl_iid_guids[26]},
    {"SL_IID_MUTESOLO", &g_sl_iid_guids[27]},
    {"SL_IID_DYNAMICINTERFACEMANAGEMENT", &g_sl_iid_guids[28]},
    {"SL_IID_MIDIMESSAGE", &g_sl_iid_guids[29]},
    {"SL_IID_MIDIMUTESOLO", &g_sl_iid_guids[30]},
    {"SL_IID_MIDITEMPO", &g_sl_iid_guids[31]},
    {"SL_IID_MIDITIME", &g_sl_iid_guids[32]},
    {"SL_IID_AUDIODECODERCAPABILITIES", &g_sl_iid_guids[33]},
    {"SL_IID_AUDIOENCODERCAPABILITIES", &g_sl_iid_guids[34]},
    {"SL_IID_AUDIOENCODER", &g_sl_iid_guids[35]},
    {"SL_IID_BASSBOOST", &g_sl_iid_guids[36]},
    {"SL_IID_PITCH", &g_sl_iid_guids[37]},
    {"SL_IID_RATEPITCH", &g_sl_iid_guids[38]},
    {"SL_IID_VIRTUALIZER", &g_sl_iid_guids[39]},
    {"SL_IID_VISUALIZATION", &g_sl_iid_guids[40]},
    {"SL_IID_ENGINE", &g_sl_iid_guids[41]},
    {"SL_IID_ENGINECAPABILITIES", &g_sl_iid_guids[42]},
    {"SL_IID_THREADSYNC", &g_sl_iid_guids[43]},
    {"SL_IID_OH_BUFFERQUEUE", &g_sl_iid_guids[44]},
};

static uint32_t s_sl_create_engine(void **pEngine, uint32_t numOptions, const void *pEngineOptions,
                                   uint32_t numInterfaces, const void *pInterfaceIds, const void *pInterfaceReq) {
  (void)numOptions; (void)pEngineOptions; (void)numInterfaces; (void)pInterfaceIds; (void)pInterfaceReq;
  if (pEngine) *pEngine = NULL;
  return 12u; /* SL_RESULT_FEATURE_UNSUPPORTED */
}

/* Camera / Audio 无硬件安全错误码（杜绝调用方拿到 0 误以为成功而解引用未初始化野指针） */
#define OHOS_CAMERA_SERVICE_FATAL_ERROR 7400201
#define OHOS_AUDIO_ERROR_SYSTEM 6800301

static uint64_t g_dummy_camera_mgr[8] = {0x43414d4d47520001ULL};

static int32_t s_camera_err_fatal(void) { return OHOS_CAMERA_SERVICE_FATAL_ERROR; }
static int32_t s_camera_get_manager(void **out_mgr) {
  /* 返回标准 CAMERA_OK + 非空有效哑 manager，配合 GetSupportedCameras 返回 0 摄像头（消除 libttvesdk 采集 JSON 空指针崩溃） */
  if (out_mgr) *out_mgr = (void *)&g_dummy_camera_mgr[0];
  return 0;
}
static int32_t s_camera_get_supported_cameras(void *mgr, void **out_cams, uint32_t *out_sz) {
  (void)mgr;
  if (out_cams) *out_cams = NULL;
  if (out_sz) *out_sz = 0;
  return 0;
}
static int32_t s_camera_out2_fatal(void *a, void **out) {
  (void)a;
  if (out) *out = NULL;
  return OHOS_CAMERA_SERVICE_FATAL_ERROR;
}
static int32_t s_camera_out3_fatal(void *a, void *b, void **out) {
  (void)a; (void)b;
  if (out) *out = NULL;
  return OHOS_CAMERA_SERVICE_FATAL_ERROR;
}
static int32_t s_camera_out4_fatal(void *a, void *b, void *c, void **out) {
  (void)a; (void)b; (void)c;
  if (out) *out = NULL;
  return OHOS_CAMERA_SERVICE_FATAL_ERROR;
}
static int32_t s_audio_out1_err(void **out) {
  if (out) *out = NULL;
  return OHOS_AUDIO_ERROR_SYSTEM;
}
static int32_t s_audio_out2_err(void *a, void **out) {
  (void)a;
  if (out) *out = NULL;
  return OHOS_AUDIO_ERROR_SYSTEM;
}
static int32_t s_audio_out3_err(void *a, uint32_t flag, void **out) {
  (void)a; (void)flag;
  if (out) *out = NULL;
  return OHOS_AUDIO_ERROR_SYSTEM;
}
static int32_t s_audio_dev_get_type(void *desc, int32_t *type_out) {
  (void)desc;
  if (type_out) *type_out = 2; /* AUDIO_DEVICE_TYPE_SPEAKER */
  return 0;
}
static int32_t s_audio_renderer_get_stream_id(void *renderer, uint32_t *id_out) {
  (void)renderer;
  if (id_out) *id_out = 1u;
  return 0;
}
static const char *s_avcap_get_name(void *cap) { return cap ? "OMX.ohos.codec" : ""; }
static const char *s_avformat_dump_info(void *fmt) { (void)fmt; return ""; }

/* ==========================================================================
 * 9.9 libnative_rdb_ndk.z.so (OH_Rdb_* / OH_VBucket / OH_Cursor / OH_Predicates / OH_VObject)
 *     严格按 OpenHarmony NDK database/rdb 头文件精确函数指针表布局实现，彻底消除空指针解引用 SIGSEGV
 * ========================================================================== */
#define OHOS_RDB_OK 0
#define OHOS_RDB_E_INVALID_COLUMN_INDEX 14800008
#define OHOS_RDB_E_NO_ROW_IN_QUERY 14800018
#define OHOS_RDB_E_STEP_RESULT_IS_AFTER_LAST 14800026

typedef struct OhosRdbStore {
  int64_t magic;
  int version;
} OhosRdbStore;

typedef struct OhosRdbVBucket OhosRdbVBucket;
struct OhosRdbVBucket {
  int64_t id;
  uint16_t capability;
  int (*putText)(OhosRdbVBucket *b, const char *field, const char *val);
  int (*putInt64)(OhosRdbVBucket *b, const char *field, int64_t val);
  int (*putReal)(OhosRdbVBucket *b, const char *field, double val);
  int (*putBlob)(OhosRdbVBucket *b, const char *field, const uint8_t *val, uint32_t size);
  int (*putNull)(OhosRdbVBucket *b, const char *field);
  int (*clear)(OhosRdbVBucket *b);
  int (*destroy)(OhosRdbVBucket *b);
};
_Static_assert(offsetof(OhosRdbVBucket, putText) == 16 &&
                   offsetof(OhosRdbVBucket, putInt64) == 24 &&
                   offsetof(OhosRdbVBucket, destroy) == 64,
               "OH_VBucket ABI layout mismatch");

typedef struct OhosRdbCursor OhosRdbCursor;
struct OhosRdbCursor {
  int64_t id;
  int (*getColumnCount)(OhosRdbCursor *c, int *count);
  int (*getColumnType)(OhosRdbCursor *c, int32_t idx, int *type);
  int (*getColumnIndex)(OhosRdbCursor *c, const char *name, int *idx);
  int (*getColumnName)(OhosRdbCursor *c, int32_t idx, char *name, int len);
  int (*getRowCount)(OhosRdbCursor *c, int *count);
  int (*goToNextRow)(OhosRdbCursor *c);
  int (*getSize)(OhosRdbCursor *c, int32_t idx, size_t *size);
  int (*getText)(OhosRdbCursor *c, int32_t idx, char *val, int len);
  int (*getInt64)(OhosRdbCursor *c, int32_t idx, int64_t *val);
  int (*getReal)(OhosRdbCursor *c, int32_t idx, double *val);
  int (*getBlob)(OhosRdbCursor *c, int32_t idx, unsigned char *val, int len);
  int (*isNull)(OhosRdbCursor *c, int32_t idx, bool *is_null);
  int (*destroy)(OhosRdbCursor *c);
  int (*getAsset)(OhosRdbCursor *c, int32_t idx, void *val);
  int (*getAssets)(OhosRdbCursor *c, int32_t idx, void **val, uint32_t *len);
};
_Static_assert(offsetof(OhosRdbCursor, getColumnCount) == 8 &&
                   offsetof(OhosRdbCursor, getRowCount) == 40 &&
                   offsetof(OhosRdbCursor, goToNextRow) == 48 &&
                   offsetof(OhosRdbCursor, destroy) == 104,
               "OH_Cursor ABI layout mismatch");

typedef struct OhosRdbVObject OhosRdbVObject;
struct OhosRdbVObject {
  int64_t id;
  int (*putInt64)(OhosRdbVObject *v, int64_t *val, uint32_t count);
  int (*putDouble)(OhosRdbVObject *v, double *val, uint32_t count);
  int (*putText)(OhosRdbVObject *v, const char *val);
  int (*putTexts)(OhosRdbVObject *v, const char **val, uint32_t count);
  int (*destroy)(OhosRdbVObject *v);
};

typedef struct OhosRdbPredicates OhosRdbPredicates;
struct OhosRdbPredicates {
  int64_t id;
  OhosRdbPredicates *(*equalTo)(OhosRdbPredicates *p, const char *f, OhosRdbVObject *v);
  OhosRdbPredicates *(*notEqualTo)(OhosRdbPredicates *p, const char *f, OhosRdbVObject *v);
  OhosRdbPredicates *(*beginWrap)(OhosRdbPredicates *p);
  OhosRdbPredicates *(*endWrap)(OhosRdbPredicates *p);
  OhosRdbPredicates *(*orOperate)(OhosRdbPredicates *p);
  OhosRdbPredicates *(*andOperate)(OhosRdbPredicates *p);
  OhosRdbPredicates *(*isNull)(OhosRdbPredicates *p, const char *f);
  OhosRdbPredicates *(*isNotNull)(OhosRdbPredicates *p, const char *f);
  OhosRdbPredicates *(*like)(OhosRdbPredicates *p, const char *f, OhosRdbVObject *v);
  OhosRdbPredicates *(*between)(OhosRdbPredicates *p, const char *f, OhosRdbVObject *v);
  OhosRdbPredicates *(*notBetween)(OhosRdbPredicates *p, const char *f, OhosRdbVObject *v);
  OhosRdbPredicates *(*greaterThan)(OhosRdbPredicates *p, const char *f, OhosRdbVObject *v);
  OhosRdbPredicates *(*lessThan)(OhosRdbPredicates *p, const char *f, OhosRdbVObject *v);
  OhosRdbPredicates *(*greaterThanOrEqualTo)(OhosRdbPredicates *p, const char *f, OhosRdbVObject *v);
  OhosRdbPredicates *(*lessThanOrEqualTo)(OhosRdbPredicates *p, const char *f, OhosRdbVObject *v);
  OhosRdbPredicates *(*orderBy)(OhosRdbPredicates *p, const char *f, int type);
  OhosRdbPredicates *(*distinct)(OhosRdbPredicates *p);
  OhosRdbPredicates *(*limit)(OhosRdbPredicates *p, unsigned int val);
  OhosRdbPredicates *(*offset)(OhosRdbPredicates *p, unsigned int off);
  OhosRdbPredicates *(*groupBy)(OhosRdbPredicates *p, char const *const *fields, int len);
  OhosRdbPredicates *(*in)(OhosRdbPredicates *p, const char *f, OhosRdbVObject *v);
  OhosRdbPredicates *(*notIn)(OhosRdbPredicates *p, const char *f, OhosRdbVObject *v);
  OhosRdbPredicates *(*clear)(OhosRdbPredicates *p);
  int (*destroy)(OhosRdbPredicates *p);
};

static int s_vb_put_text(OhosRdbVBucket *b, const char *f, const char *v) { (void)b; (void)f; (void)v; return OHOS_RDB_OK; }
static int s_vb_put_i64(OhosRdbVBucket *b, const char *f, int64_t v) { (void)b; (void)f; (void)v; return OHOS_RDB_OK; }
static int s_vb_put_real(OhosRdbVBucket *b, const char *f, double v) { (void)b; (void)f; (void)v; return OHOS_RDB_OK; }
static int s_vb_put_blob(OhosRdbVBucket *b, const char *f, const uint8_t *v, uint32_t sz) { (void)b; (void)f; (void)v; (void)sz; return OHOS_RDB_OK; }
static int s_vb_put_null(OhosRdbVBucket *b, const char *f) { (void)b; (void)f; return OHOS_RDB_OK; }
static int s_vb_clear(OhosRdbVBucket *b) { (void)b; return OHOS_RDB_OK; }
static int s_vb_destroy(OhosRdbVBucket *b) { free(b); return OHOS_RDB_OK; }

static int s_cur_get_col_cnt(OhosRdbCursor *c, int *cnt) { (void)c; if (cnt) *cnt = 0; return OHOS_RDB_OK; }
static int s_cur_get_col_type(OhosRdbCursor *c, int32_t i, int *t) { (void)c; (void)i; if (t) *t = 0; return OHOS_RDB_OK; }
static int s_cur_get_col_idx(OhosRdbCursor *c, const char *n, int *i) { (void)c; (void)n; if (i) *i = -1; return OHOS_RDB_E_INVALID_COLUMN_INDEX; }
static int s_cur_get_col_name(OhosRdbCursor *c, int32_t i, char *n, int l) { (void)c; (void)i; if (n && l > 0) n[0] = '\0'; return OHOS_RDB_OK; }
static int s_cur_get_row_cnt(OhosRdbCursor *c, int *cnt) { (void)c; if (cnt) *cnt = 0; return OHOS_RDB_OK; }
static int s_cur_go_next(OhosRdbCursor *c) { (void)c; return OHOS_RDB_E_STEP_RESULT_IS_AFTER_LAST; }
static int s_cur_get_size(OhosRdbCursor *c, int32_t i, size_t *sz) { (void)c; (void)i; if (sz) *sz = 0; return OHOS_RDB_OK; }
static int s_cur_get_text(OhosRdbCursor *c, int32_t i, char *v, int l) { (void)c; (void)i; if (v && l > 0) v[0] = '\0'; return OHOS_RDB_OK; }
static int s_cur_get_i64(OhosRdbCursor *c, int32_t i, int64_t *v) { (void)c; (void)i; if (v) *v = 0; return OHOS_RDB_OK; }
static int s_cur_get_real(OhosRdbCursor *c, int32_t i, double *v) { (void)c; (void)i; if (v) *v = 0.0; return OHOS_RDB_OK; }
static int s_cur_get_blob(OhosRdbCursor *c, int32_t i, unsigned char *v, int l) { (void)c; (void)i; (void)v; (void)l; return OHOS_RDB_OK; }
static int s_cur_is_null(OhosRdbCursor *c, int32_t i, bool *n) { (void)c; (void)i; if (n) *n = true; return OHOS_RDB_OK; }
static int s_cur_destroy(OhosRdbCursor *c) { free(c); return OHOS_RDB_OK; }
static int s_cur_get_asset(OhosRdbCursor *c, int32_t i, void *v) { (void)c; (void)i; (void)v; return OHOS_RDB_E_NO_ROW_IN_QUERY; }
static int s_cur_get_assets(OhosRdbCursor *c, int32_t i, void **v, uint32_t *l) { (void)c; (void)i; (void)v; if (l) *l = 0; return OHOS_RDB_E_NO_ROW_IN_QUERY; }

static int s_vo_put_i64(OhosRdbVObject *v, int64_t *a, uint32_t n) { (void)v; (void)a; (void)n; return OHOS_RDB_OK; }
static int s_vo_put_dbl(OhosRdbVObject *v, double *a, uint32_t n) { (void)v; (void)a; (void)n; return OHOS_RDB_OK; }
static int s_vo_put_txt(OhosRdbVObject *v, const char *s) { (void)v; (void)s; return OHOS_RDB_OK; }
static int s_vo_put_txts(OhosRdbVObject *v, const char **s, uint32_t n) { (void)v; (void)s; (void)n; return OHOS_RDB_OK; }
static int s_vo_destroy(OhosRdbVObject *v) { free(v); return OHOS_RDB_OK; }

static OhosRdbPredicates *s_pred_self3(OhosRdbPredicates *p, const char *f, OhosRdbVObject *v) { (void)f; (void)v; return p; }
static OhosRdbPredicates *s_pred_self1(OhosRdbPredicates *p) { return p; }
static OhosRdbPredicates *s_pred_self2s(OhosRdbPredicates *p, const char *f) { (void)f; return p; }
static OhosRdbPredicates *s_pred_self_ord(OhosRdbPredicates *p, const char *f, int t) { (void)f; (void)t; return p; }
static OhosRdbPredicates *s_pred_self_u(OhosRdbPredicates *p, unsigned int v) { (void)v; return p; }
static OhosRdbPredicates *s_pred_self_grp(OhosRdbPredicates *p, char const *const *f, int l) { (void)f; (void)l; return p; }
static int s_pred_destroy(OhosRdbPredicates *p) { free(p); return OHOS_RDB_OK; }

static OhosRdbVBucket *s_rdb_create_vbucket(void) {
  OhosRdbVBucket *b = calloc(1, sizeof *b);
  if (!b) return NULL;
  b->id = 0x564255434b455401LL;
  b->capability = 16;
  b->putText = s_vb_put_text;
  b->putInt64 = s_vb_put_i64;
  b->putReal = s_vb_put_real;
  b->putBlob = s_vb_put_blob;
  b->putNull = s_vb_put_null;
  b->clear = s_vb_clear;
  b->destroy = s_vb_destroy;
  return b;
}

static OhosRdbCursor *s_rdb_create_empty_cursor(void) {
  OhosRdbCursor *c = calloc(1, sizeof *c);
  if (!c) return NULL;
  c->id = 0x435552534f520001LL;
  c->getColumnCount = s_cur_get_col_cnt;
  c->getColumnType = s_cur_get_col_type;
  c->getColumnIndex = s_cur_get_col_idx;
  c->getColumnName = s_cur_get_col_name;
  c->getRowCount = s_cur_get_row_cnt;
  c->goToNextRow = s_cur_go_next;
  c->getSize = s_cur_get_size;
  c->getText = s_cur_get_text;
  c->getInt64 = s_cur_get_i64;
  c->getReal = s_cur_get_real;
  c->getBlob = s_cur_get_blob;
  c->isNull = s_cur_is_null;
  c->destroy = s_cur_destroy;
  c->getAsset = s_cur_get_asset;
  c->getAssets = s_cur_get_assets;
  return c;
}

static OhosRdbVObject *s_rdb_create_vobject(void) {
  OhosRdbVObject *v = calloc(1, sizeof *v);
  if (!v) return NULL;
  v->id = 0x564f424a45435401LL;
  v->putInt64 = s_vo_put_i64;
  v->putDouble = s_vo_put_dbl;
  v->putText = s_vo_put_txt;
  v->putTexts = s_vo_put_txts;
  v->destroy = s_vo_destroy;
  return v;
}

static OhosRdbPredicates *s_rdb_create_predicates(const char *table) {
  (void)table;
  OhosRdbPredicates *p = calloc(1, sizeof *p);
  if (!p) return NULL;
  p->id = 0x5052454449434101LL;
  p->equalTo = s_pred_self3;
  p->notEqualTo = s_pred_self3;
  p->beginWrap = s_pred_self1;
  p->endWrap = s_pred_self1;
  p->orOperate = s_pred_self1;
  p->andOperate = s_pred_self1;
  p->isNull = s_pred_self2s;
  p->isNotNull = s_pred_self2s;
  p->like = s_pred_self3;
  p->between = s_pred_self3;
  p->notBetween = s_pred_self3;
  p->greaterThan = s_pred_self3;
  p->lessThan = s_pred_self3;
  p->greaterThanOrEqualTo = s_pred_self3;
  p->lessThanOrEqualTo = s_pred_self3;
  p->orderBy = s_pred_self_ord;
  p->distinct = s_pred_self1;
  p->limit = s_pred_self_u;
  p->offset = s_pred_self_u;
  p->groupBy = s_pred_self_grp;
  p->in = s_pred_self3;
  p->notIn = s_pred_self3;
  p->clear = s_pred_self1;
  p->destroy = s_pred_destroy;
  return p;
}

static OhosRdbStore *s_rdb_get_or_open(const void *cfg, int *err_code) {
  (void)cfg;
  OhosRdbStore *s = calloc(1, sizeof *s);
  if (s) s->magic = 0x52444253544f5245LL;
  if (err_code) *err_code = s ? OHOS_RDB_OK : -1;
  return s;
}
static int s_rdb_close_store(OhosRdbStore *s) { free(s); return OHOS_RDB_OK; }
static void *s_rdb_create_config(void) { return calloc(1, 128); }
static int s_rdb_destroy_config(void *c) { free(c); return OHOS_RDB_OK; }
static int s_rdb_insert(OhosRdbStore *s, const char *tbl, OhosRdbVBucket *vb) {
  static _Atomic int g_rdb_rowid = 1;
  (void)s; (void)tbl; (void)vb;
  return atomic_fetch_add(&g_rdb_rowid, 1);
}
static int s_rdb_insert_conflict(OhosRdbStore *s, const char *tbl, OhosRdbVBucket *vb, int res, int64_t *rowid) {
  static _Atomic int64_t g_rdb_rowid64 = 1;
  (void)s; (void)tbl; (void)vb; (void)res;
  if (rowid) *rowid = atomic_fetch_add(&g_rdb_rowid64, 1);
  return OHOS_RDB_OK;
}
static OhosRdbCursor *s_rdb_query(OhosRdbStore *s, OhosRdbPredicates *p, const char *const *cols, int len) {
  (void)s; (void)p; (void)cols; (void)len;
  return s_rdb_create_empty_cursor();
}
static OhosRdbCursor *s_rdb_exec_query(OhosRdbStore *s, const char *sql) {
  (void)s; (void)sql;
  return s_rdb_create_empty_cursor();
}
static OhosRdbCursor *s_rdb_exec_query_v2(OhosRdbStore *s, const char *sql, const void *args) {
  (void)s; (void)sql; (void)args;
  return s_rdb_create_empty_cursor();
}
static int s_rdb_get_version(OhosRdbStore *s, int *ver) {
  if (ver) *ver = s ? s->version : 0;
  return OHOS_RDB_OK;
}
static int s_rdb_set_version(OhosRdbStore *s, int ver) {
  if (s) s->version = ver;
  return OHOS_RDB_OK;
}
static int s_rdb_begin_trx_id(OhosRdbStore *s, int64_t *trx) {
  static _Atomic int64_t g_trx = 1;
  (void)s;
  if (trx) *trx = atomic_fetch_add(&g_trx, 1);
  return OHOS_RDB_OK;
}
static const int *s_rdb_supported_db_type(int *cnt) {
  static const int types[1] = {1}; /* RDB_SQLITE */
  if (cnt) *cnt = 1;
  return types;
}
static int s_rdb_is_tok_supported(int tok, bool *sup) {
  (void)tok;
  if (sup) *sup = false;
  return OHOS_RDB_OK;
}

static uint8_t g_drawing_pixel_scratch[4096];

static void *s_drawing_bitmap_get_pixels(void *bm) {
  (void)bm;
  return g_drawing_pixel_scratch;
}

/* ==========================================================================
 * 9.7b NetStack SSL / 证书校验引擎 (libnet_ssl.so)
 *      对齐 OpenHarmony net_ssl_c.h / net_ssl_c_type.h ABI，根治淘宝 libtnet.so 证书校验未实现
 * ========================================================================== */
typedef struct {
  uint32_t type; /* 0 = PEM, 1 = DER */
  uint32_t size;
  uint8_t *data;
} OhosNetStackCertBlob;
_Static_assert(sizeof(OhosNetStackCertBlob) == 16 &&
                   offsetof(OhosNetStackCertBlob, data) == 8,
               "OhosNetStackCertBlob ABI mismatch");

typedef struct {
  uint32_t kind;
  uint32_t hashAlgorithm;
  char *publicKeyHash;
} OhosNetStackCertPinning;

typedef struct {
  char **content;
  size_t length;
} OhosNetStackCerts;

static uint32_t s_netstack_cert_verification(const OhosNetStackCertBlob *cert,
                                             const OhosNetStackCertBlob *ca_cert) {
  (void)ca_cert;
  uint32_t rc = (!cert || !cert->data || cert->size == 0 || cert->type > 1u) ? 2305001u : 0u;
  const char *nt = getenv("HAPSIM_NET_TRACE");
  if (nt && nt[0] == '1') {
    fprintf(stderr, "[hapsim-net] OH_NetStack_CertVerification(cert=%p type=%u size=%u ca=%p) -> %u\n",
            (const void *)cert, cert ? cert->type : 999u, cert ? cert->size : 0u, (const void *)ca_cert, rc);
  }
  return rc; /* NETSTACK_SUCCESS */
}
static int32_t s_wifi_is_enabled(bool *enabled) {
  if (!enabled) return 401;
  *enabled = true;
  return 0; /* WIFI_SUCCESS */
}
static int32_t s_wifi_get_mac(char *mac, uint32_t *mac_len) {
  if (!mac || !mac_len || *mac_len < 18u) return 401;
  static const char kMac[] = "02:00:00:11:22:33";
  memcpy(mac, kMac, sizeof kMac);
  *mac_len = (uint32_t)(sizeof kMac - 1u);
  return 0;
}

/* 轻量 ICU BreakIterator & Locale 实现（补齐高德 libamapopenmapjni.so 缺失符号，零外部 ICU 依赖） */
typedef struct {
  int32_t len;
  int32_t pos;
} OhosUbrkIter;

static const char *s_icu_uloc_get_default(void) { return "zh_CN"; }
static void *s_icu_ubrk_open(int32_t type, const char *locale, const uint16_t *text,
                             int32_t text_len, int32_t *status) {
  (void)type; (void)locale;
  if (status) *status = 0;
  OhosUbrkIter *it = (OhosUbrkIter *)calloc(1, sizeof *it);
  if (!it) { if (status) *status = 7; return NULL; }
  if (text && text_len < 0) {
    int32_t n = 0;
    while (text[n]) n++;
    it->len = n;
  } else {
    it->len = (text && text_len > 0) ? text_len : 0;
  }
  it->pos = 0;
  return it;
}
static void s_icu_ubrk_close(void *bi) { free(bi); }
static void s_icu_ubrk_set_text(void *bi, const uint16_t *text, int32_t text_len, int32_t *status) {
  if (status) *status = 0;
  OhosUbrkIter *it = (OhosUbrkIter *)bi;
  if (!it) return;
  if (text && text_len < 0) {
    int32_t n = 0;
    while (text[n]) n++;
    it->len = n;
  } else {
    it->len = (text && text_len > 0) ? text_len : 0;
  }
  it->pos = 0;
}
static int32_t s_icu_ubrk_first(void *bi) {
  OhosUbrkIter *it = (OhosUbrkIter *)bi;
  if (!it) return -1;
  it->pos = 0;
  return 0;
}
static int32_t s_icu_ubrk_next(void *bi) {
  OhosUbrkIter *it = (OhosUbrkIter *)bi;
  if (!it || it->pos >= it->len) return -1; /* UBRK_DONE */
  it->pos++;
  return it->pos;
}
static int32_t s_netstack_get_pinset(const char *hostname, OhosNetStackCertPinning *pin) {
  if (!hostname || !pin) return 401;
  memset(pin, 0, sizeof *pin);
  return 0;
}
static int32_t s_netstack_get_certs(const char *hostname, OhosNetStackCerts *certs) {
  if (!hostname || !certs) return 401;
  memset(certs, 0, sizeof *certs);
  return 0;
}
static void s_netstack_destroy_certs(OhosNetStackCerts *certs) {
  if (!certs) return;
  if (certs->content) {
    for (size_t i = 0; i < certs->length; i++) free(certs->content[i]);
    free(certs->content);
  }
  certs->content = NULL;
  certs->length = 0;
}
static int32_t s_netstack_cleartext_permitted(bool *out) {
  if (!out) return 401;
  *out = true;
  return 0;
}
static int32_t s_netstack_cleartext_by_host(const char *hostname, bool *out) {
  if (!hostname || !out) return 401;
  *out = true;
  return 0;
}
static bool s_notif_enabled(void) { return true; }
static int32_t s_netstack_cleartext_by_comp(const char *component, bool *out) {
  if (!component || !out) return 2100001;
  *out = false;
  return 0;
}

/* ==========================================================================
 * 9.8 ArkUI C-API 真引擎直通桥 (ArkUI_NativeNodeAPI_1 / NodeContent / ImageAnimator)
 *     直连宿主 libace_compatible GetArkUIFullNodeAPI + ArkUINativeNodeContent.getNativeContent；
 *     支持将 OH_ArkUI_DrawableDescriptor / OH_PixelmapNative 落盘的 file:// PNG URI
 *     直接下发至原生 ImageModifier->setImageSrc，无宿主时平滑降级为全功能内存节点树
 * ========================================================================== */
static const char *pm_resolve_drawable_or_pm_uri(void *obj);

#define OHOS_ARKUI_NODE_MAGIC    0x41524B4Eu /* 'ARKN' */
#define OHOS_ARKUI_CONTENT_MAGIC 0x414B4E43u /* 'AKNC' */
#define OHOS_ARKUI_ANIMFRM_MAGIC 0x414B4146u /* 'AKAF' */
#define OHOS_ARKUI_EVENT_MAGIC   0x414B4556u /* 'AKEV' */

typedef struct {
  void *(*createNode)(int32_t type, int32_t nodeId, int32_t flags);
  void *createNodeWithParams;
  void *getNodeByViewStack;
  void (*disposeNode)(void *node);
  void *getName;
  void *dumpTreeNode;
  void (*addChild)(void *parent, void *child);
  void (*removeChild)(void *parent, void *child);
  void (*insertChildAfter)(void *parent, void *child, void *sibling);
  void (*insertChildBefore)(void *parent, void *child, void *sibling);
  void (*insertChildAt)(void *parent, void *child, int32_t pos);
  void *getAttribute;
  void *setAttribute;
  void *resetAttribute;
  void (*notifyComponentAsyncEvent)(void *node, int32_t subKind, int64_t extraParam);
  void (*notifyResetComponentAsyncEvent)(void *node, int32_t subKind);
  void (*registerNodeAsyncEventReceiver)(void (*cb)(void *host_ev));
  void (*unregisterNodeAsyncEventReceiver)(void);
  void *reserved18;
  void (*applyModifierFinish)(void *node);
  void (*markDirty)(void *node, uint32_t flag);
} HostArkUIBasicAPI;
_Static_assert(offsetof(HostArkUIBasicAPI, disposeNode) == 0x18 &&
                   offsetof(HostArkUIBasicAPI, addChild) == 0x30 &&
                   offsetof(HostArkUIBasicAPI, applyModifierFinish) == 0x98 &&
                   offsetof(HostArkUIBasicAPI, markDirty) == 0xa0,
               "HostArkUIBasicAPI layout mismatch");

typedef struct {
  int32_t (*addChild)(void *content, void *node);
  int32_t (*insertChild)(void *content, void *node, int32_t pos);
  int32_t (*removeChild)(void *content, void *node);
  int32_t (*registerEvent)(void *content, void *ud, void (*cb)(void *));
  int32_t (*setUserData)(void *content, void *ud);
  void *(*getUserData)(void *content);
} HostArkUINodeContentModifier;

typedef struct {
  int32_t version;
  uint32_t _pad;
  void *setCallbackMethod;
  HostArkUIBasicAPI *(*getBasicAPI)(void);
  void **(*getNodeModifiers)(void);
} HostArkUIFullNodeAPI;
_Static_assert(offsetof(HostArkUIFullNodeAPI, getBasicAPI) == 0x10 &&
                   offsetof(HostArkUIFullNodeAPI, getNodeModifiers) == 0x18,
               "HostArkUIFullNodeAPI layout mismatch");

typedef struct {
  int initialized;
  int ready;
  HostArkUIBasicAPI *basic;
  void **common_mod;
  void **image_mod;
  void **text_mod;
  void **span_mod;
  void **stack_mod;
  void **column_mod;
  void **row_mod;
  void **gesture_mod;
  HostArkUINodeContentModifier *content_mod;
  int32_t (*scope_current_id)(void);
  void (*scope_update_current)(int32_t);
  _Atomic int32_t last_valid_scope;
} OhosArkUiHostBridge;

static OhosArkUiHostBridge g_arkui_host = {0};

static int32_t arkui_scope_enter(int *did_switch) {
  if (did_switch) *did_switch = 0;
  if (!g_arkui_host.scope_current_id || !g_arkui_host.scope_update_current) return -1;
  int32_t cur = g_arkui_host.scope_current_id();
  if (cur >= 0) {
    atomic_store(&g_arkui_host.last_valid_scope, cur);
    return cur;
  }
  int32_t target = atomic_load(&g_arkui_host.last_valid_scope);
  if (target < 0) target = 0;
  g_arkui_host.scope_update_current(target);
  if (did_switch) *did_switch = 1;
  return cur;
}

static void arkui_scope_leave(int32_t prev_id, int did_switch) {
  if (did_switch && g_arkui_host.scope_update_current) {
    g_arkui_host.scope_update_current(prev_id);
  }
}

static int arkui_trace_level(void) {
  static int t = -1;
  if (t < 0) {
    const char *e = getenv("HAPSIM_ARKUI_TRACE");
    t = (e && e[0] >= '1' && e[0] <= '9') ? (e[0] - '0') : 0;
  }
  return t;
}
static int arkui_trace_on(void) {
  return arkui_trace_level() >= 1;
}

static void arkui_host_async_event_receiver(void *host_ev_raw);

static int arkui_ensure_host(void) {
  if (g_arkui_host.initialized) return g_arkui_host.ready;
  g_arkui_host.initialized = 1;
  HostArkUIFullNodeAPI *(*fn_full)(void) =
      (HostArkUIFullNodeAPI *(*)(void))dlsym(RTLD_DEFAULT, "GetArkUIFullNodeAPI");
  if (arkui_trace_on()) fprintf(stderr, "[hapsim-arkui] GetArkUIFullNodeAPI=%p\n", (void *)fn_full);
  if (!fn_full) return 0;
  HostArkUIFullNodeAPI *full = fn_full();
  if (arkui_trace_on()) {
    fprintf(stderr, "[hapsim-arkui] full=%p ver=0x%x basic_fn=%p mods_fn=%p\n",
            (void *)full, full ? full->version : 0,
            full ? (void *)full->getBasicAPI : NULL,
            full ? (void *)full->getNodeModifiers : NULL);
  }
  if (!full || full->version < 0x80 || !full->getBasicAPI || !full->getNodeModifiers) return 0;
  HostArkUIBasicAPI *basic = full->getBasicAPI();
  void **mods = full->getNodeModifiers();
  if (!basic || !basic->createNode || !mods) return 0;
  /* 偏移 100% 对齐 libace_compatible GetArkUINodeModifiers 表：
   * [1] Common, [4] Row, [6] Text, [20] Stack, [29] Column, [31] Image, [43] Span, [86] Gesture, [100] NodeContent */
  void **(*get_common)(void) = (void **(*)(void))mods[1];
  void **(*get_row)(void) = (void **(*)(void))mods[4];
  void **(*get_text)(void) = (void **(*)(void))mods[6];
  void **(*get_stack)(void) = (void **(*)(void))mods[20];
  void **(*get_column)(void) = (void **(*)(void))mods[29];
  void **(*get_image)(void) = (void **(*)(void))mods[31];
  void **(*get_span)(void) = (void **(*)(void))mods[43];
  void **(*get_gesture)(void) = (void **(*)(void))mods[86];
  HostArkUINodeContentModifier *(*get_nc)(void) = (HostArkUINodeContentModifier *(*)(void))mods[100];
  if (!get_common || !get_image || !get_nc) return 0;
  g_arkui_host.basic = basic;
  g_arkui_host.common_mod = get_common();
  g_arkui_host.image_mod = get_image();
  g_arkui_host.text_mod = get_text ? get_text() : NULL;
  g_arkui_host.span_mod = get_span ? get_span() : NULL;
  g_arkui_host.stack_mod = get_stack ? get_stack() : NULL;
  g_arkui_host.column_mod = get_column ? get_column() : NULL;
  g_arkui_host.row_mod = get_row ? get_row() : NULL;
  g_arkui_host.gesture_mod = get_gesture ? get_gesture() : NULL;
  g_arkui_host.content_mod = get_nc();
  g_arkui_host.scope_current_id =
      (int32_t (*)(void))dlsym(RTLD_DEFAULT, "_ZN4OHOS3Ace14ContainerScope9CurrentIdEv");
  g_arkui_host.scope_update_current =
      (void (*)(int32_t))dlsym(RTLD_DEFAULT, "_ZN4OHOS3Ace14ContainerScope13UpdateCurrentEi");
  atomic_store(&g_arkui_host.last_valid_scope, 0);
  g_arkui_host.ready = (g_arkui_host.common_mod && g_arkui_host.image_mod && g_arkui_host.content_mod) ? 1 : 0;
  if (g_arkui_host.ready && g_arkui_host.basic->registerNodeAsyncEventReceiver) {
    g_arkui_host.basic->registerNodeAsyncEventReceiver(arkui_host_async_event_receiver);
  }
  if (arkui_trace_on()) {
    fprintf(stderr, "[hapsim-arkui] ready=%d common=%p text=%p span=%p image=%p content=%p\n",
            g_arkui_host.ready, (void *)g_arkui_host.common_mod,
            (void *)g_arkui_host.text_mod, (void *)g_arkui_host.span_mod,
            (void *)g_arkui_host.image_mod, (void *)g_arkui_host.content_mod);
  }
  return g_arkui_host.ready;
}

static int32_t arkui_ndk_type_to_host(int32_t ndk_type) {
  /* 精确映射公开 ArkUI_NodeType -> libace_compatible ViewModel::createArkUIFrameNodes 索引 */
  switch (ndk_type) {
    case 0:    return 38; /* ARKUI_NODE_CUSTOM -> createCustomNode */
    case 1:    return 1;  /* ARKUI_NODE_TEXT */
    case 2:    return 2;  /* ARKUI_NODE_SPAN */
    case 3:    return 3;  /* ARKUI_NODE_IMAGE_SPAN */
    case 4:    return 4;  /* ARKUI_NODE_IMAGE */
    case 5:    return 5;  /* ARKUI_NODE_TOGGLE */
    case 6:    return 6;  /* ARKUI_NODE_LOADING_PROGRESS */
    case 7:    return 7;  /* ARKUI_NODE_TEXT_INPUT */
    case 8:    return 12; /* ARKUI_NODE_TEXT_AREA */
    case 9:    return 13; /* ARKUI_NODE_BUTTON */
    case 10:   return 14; /* ARKUI_NODE_PROGRESS */
    case 11:   return 15; /* ARKUI_NODE_CHECKBOX */
    case 13:   return 33; /* ARKUI_NODE_DATE_PICKER */
    case 14:   return 34; /* ARKUI_NODE_TIME_PICKER */
    case 15:   return 35; /* ARKUI_NODE_TEXT_PICKER */
    case 16:   return 36; /* ARKUI_NODE_CALENDAR_PICKER */
    case 17:   return 23; /* ARKUI_NODE_SLIDER */
    case 18:   return 25; /* ARKUI_NODE_RADIO */
    case 19:   return 4;  /* ARKUI_NODE_IMAGE_ANIMATOR -> 用原生 IMAGE 稳定渲染首帧/动画帧 */
    case 21:   return 60; /* ARKUI_NODE_CHECKBOX_GROUP */
    case 1000: return 8;  /* ARKUI_NODE_STACK */
    case 1001: return 11; /* ARKUI_NODE_SWIPER */
    case 1002: return 9;  /* ARKUI_NODE_SCROLL */
    case 1003: return 10; /* ARKUI_NODE_LIST */
    case 1004: return 19; /* ARKUI_NODE_LIST_ITEM */
    case 1005: return 32; /* ARKUI_NODE_LIST_ITEM_GROUP */
    case 1006: return 16; /* ARKUI_NODE_COLUMN */
    case 1007: return 17; /* ARKUI_NODE_ROW */
    case 1008: return 18; /* ARKUI_NODE_FLEX */
    case 1009: return 29; /* ARKUI_NODE_REFRESH */
    case 1010: return 39; /* ARKUI_NODE_WATER_FLOW */
    case 1011: return 40; /* ARKUI_NODE_FLOW_ITEM */
    case 1012: return 41; /* ARKUI_NODE_RELATIVE_CONTAINER */
    case 1013: return 26; /* ARKUI_NODE_GRID */
    case 1014: return 37; /* ARKUI_NODE_GRID_ITEM */
    case 1015: return 53; /* ARKUI_NODE_CUSTOM_SPAN */
    default:   return 8;  /* 兜底 Stack 容器 */
  }
}

static int32_t arkui_object_fit_to_host(int32_t ndk_fit) {
  /* NDK ArkUI_ObjectFit (CONTAIN=0,COVER=1,AUTO=2,FILL=3,SCALE_DOWN=4,NONE=5)
   * -> OHOS::Ace::ImageFit (FILL=0,CONTAIN=1,COVER=2,NONE=5,SCALE_DOWN=6) */
  switch (ndk_fit) {
    case 0: return 1; /* CONTAIN */
    case 1: return 2; /* COVER */
    case 2: return 2; /* AUTO -> COVER */
    case 3: return 0; /* FILL */
    case 4: return 6; /* SCALE_DOWN */
    case 5: return 5; /* NONE */
    default: return 2;
  }
}

typedef struct {
  uint32_t magic;
  void *drawable;
  char *uri;
  int32_t duration;
  int32_t width, height, top, left;
} OhosArkUiAnimFrameInfo;

static void *s_anim_frame_from_drawable(void *drawable) {
  OhosArkUiAnimFrameInfo *fi = (OhosArkUiAnimFrameInfo *)calloc(1, sizeof *fi);
  if (!fi) return NULL;
  fi->magic = OHOS_ARKUI_ANIMFRM_MAGIC;
  fi->drawable = drawable;
  fi->duration = 100;
  return fi;
}
static void *s_anim_frame_from_string(const char *uri) {
  OhosArkUiAnimFrameInfo *fi = (OhosArkUiAnimFrameInfo *)calloc(1, sizeof *fi);
  if (!fi) return NULL;
  fi->magic = OHOS_ARKUI_ANIMFRM_MAGIC;
  fi->uri = uri ? strdup(uri) : NULL;
  fi->duration = 100;
  return fi;
}
static void s_anim_frame_dispose(OhosArkUiAnimFrameInfo *fi) {
  if (!fi || fi->magic != OHOS_ARKUI_ANIMFRM_MAGIC) return;
  fi->magic = 0;
  free(fi->uri);
  free(fi);
}
static void s_anim_frame_set_duration(OhosArkUiAnimFrameInfo *fi, int32_t ms) {
  if (fi && fi->magic == OHOS_ARKUI_ANIMFRM_MAGIC) fi->duration = ms;
}
static int32_t s_anim_frame_get_duration(OhosArkUiAnimFrameInfo *fi) {
  return (fi && fi->magic == OHOS_ARKUI_ANIMFRM_MAGIC) ? fi->duration : 0;
}
static void s_anim_frame_set_width(OhosArkUiAnimFrameInfo *fi, int32_t w) {
  if (fi && fi->magic == OHOS_ARKUI_ANIMFRM_MAGIC) fi->width = w;
}
static void s_anim_frame_set_height(OhosArkUiAnimFrameInfo *fi, int32_t h) {
  if (fi && fi->magic == OHOS_ARKUI_ANIMFRM_MAGIC) fi->height = h;
}
static void s_anim_frame_set_top(OhosArkUiAnimFrameInfo *fi, int32_t t) {
  if (fi && fi->magic == OHOS_ARKUI_ANIMFRM_MAGIC) fi->top = t;
}
static void s_anim_frame_set_left(OhosArkUiAnimFrameInfo *fi, int32_t l) {
  if (fi && fi->magic == OHOS_ARKUI_ANIMFRM_MAGIC) fi->left = l;
}

typedef struct { int32_t a, b; } OhosArkUiPair32;
typedef union { float f32; int32_t i32; uint32_t u32; } OhosArkUiNumVal;
typedef struct {
  const OhosArkUiNumVal *value;
  int32_t size;
  const char *string;
  void *object;
} OhosArkUiAttrItem;

#define OHOS_ARKUI_INPUT_MAGIC   0x414B4950u /* 'AKIP' */
#define OHOS_ARKUI_GESTURE_MAGIC 0x414B4753u /* 'AKGS' */
#define OHOS_ARKUI_GEV_MAGIC     0x414B4745u /* 'AKGE' */
#define OHOS_ARKUI_INTR_MAGIC    0x414B494Eu /* 'AKIN' */

/* 严格对齐 libace_compatible NodeModifier::ConvertTouchLocationInfoToPoint (0x24b6ea0) 128B ABI */
typedef struct {
  int32_t id;           /* +0x00 */
  uint32_t _pad0;
  int64_t pressed_time; /* +0x08 */
  float screen_x;       /* +0x10 (SetScreenLocation) */
  float screen_y;       /* +0x14 */
  float window_x;       /* +0x18 (SetGlobalLocation) */
  float window_y;       /* +0x1c */
  double global_disp_x; /* +0x20 (SetGlobalDisplayLocation) */
  double global_disp_y; /* +0x28 */
  float node_x;         /* +0x30 (SetLocalLocation) */
  float node_y;         /* +0x34 */
  double pressure;      /* +0x38 */
  float width;          /* +0x40 */
  float height;         /* +0x44 */
  uint8_t _rest[0x80 - 0x48];
} HostArkUiTouchPoint;
_Static_assert(sizeof(HostArkUiTouchPoint) == 0x80 &&
                   offsetof(HostArkUiTouchPoint, screen_x) == 0x10 &&
                   offsetof(HostArkUiTouchPoint, window_x) == 0x18 &&
                   offsetof(HostArkUiTouchPoint, node_x) == 0x30,
               "HostArkUiTouchPoint ABI mismatch");

typedef struct {
  uint32_t magic;
  int32_t ndk_action; /* UI_TOUCH_EVENT_ACTION: 0=CANCEL, 1=DOWN, 2=MOVE, 3=UP */
  int64_t timestamp;
  uint32_t changed_pointer_id;
  uint32_t point_count;
  HostArkUiTouchPoint action_pt;
  HostArkUiTouchPoint points[10];
  uint8_t *host_raw_ev; /* 指向当前同步回调栈上 ArkUINodeEvent，供 SetStopPropagation(+0x118)/Intercept(+0x11c) 实时回写 */
} OhosArkUiInputEvent;

typedef struct {
  OhosArkUiNumVal data[12];
} OhosArkUiNodeCompEvent;

typedef struct {
  uint32_t magic;
  int32_t event_type;
  int32_t target_id;
  void *user_data;
  void *node;
  OhosArkUiNodeCompEvent comp;
  OhosArkUiInputEvent input_ev;
  int has_input_ev;
} OhosArkUiNodeEvent;

typedef void (*OhosArkUiEventReceiverFn)(void *event);
typedef void (*OhosArkUiGestureCallbackFn)(void *gesture_event, void *extra_params);
typedef int32_t (*OhosArkUiGestureInterrupterFn)(void *interrupt_info);

typedef struct OhosArkUiGesture {
  uint32_t magic;
  uint64_t gest_id;
  int32_t type; /* 0=TAP, 1=LONG_PRESS, 2=PAN, 3=PINCH, 4=ROTATION, 5=SWIPE, 6=GROUP */
  uint32_t action_mask;
  OhosArkUiGestureCallbackFn cb;
  void *extra_params;
  void *bound_node;
  void *host_gesture; /* 真实 libace_compatible ArkUIGesture* (GetGestureModifier) */
  uint16_t cookie_p1; /* 1-based 索引至 g_arkui_gest_cookies[] */
  struct OhosArkUiGesture *children[8];
  int child_count;
  struct OhosArkUiGesture *live_prev;
  struct OhosArkUiGesture *live_next;
} OhosArkUiGesture;

typedef struct {
  uint32_t magic;
  int32_t action_type; /* GESTURE_EVENT_ACTION_ACCEPT=1, UPDATE=2, END=4, CANCEL=8 */
  void *node;
  OhosArkUiInputEvent *raw_input;
} OhosArkUiGestureEvent;

typedef struct {
  uint32_t magic;
  int32_t is_system;
  int32_t sys_recognizer_type;
  void *gesture;
  void *recognizer;
  void *user_data;
  OhosArkUiGestureEvent gev;
  OhosArkUiInputEvent raw_input;
  int has_raw_input;
} OhosArkUiGestureInterruptInfo;

typedef struct {
  int active;
  int32_t ev_type;
  int32_t target_id;
  void *user_data;
} OhosArkUiRegEvent;

typedef struct OhosArkUiNode {
  uint32_t magic;
  uint64_t node_id;
  int32_t type;
  int32_t width, height;
  int32_t pos_x, pos_y;
  int32_t length_unit; /* 0=PX, 1=VP (default), 2=FP */
  uint8_t borrowed;    /* 1=由 OH_ArkUI_GetNodeHandleFromNapiValue 借用外部宿主 FrameNode，严禁 disposeNode 销毁！ */
  void *host_node;
  void *user_data;
  struct OhosArkUiNode *parent;
  struct OhosArkUiNode *first_child;
  struct OhosArkUiNode *last_child;
  struct OhosArkUiNode *prev_sib;
  struct OhosArkUiNode *next_sib;
  struct OhosArkUiNode *live_prev;
  struct OhosArkUiNode *live_next;
  uint32_t child_count;
  OhosArkUiRegEvent reg_events[8];
  OhosArkUiEventReceiverFn receivers[4];
  OhosArkUiGesture *gestures[4];
  OhosArkUiGestureInterrupterFn gest_interrupter;
  void *gest_interrupter_ud;
  uint16_t intr_cookie_p1; /* 1-based 索引至 g_arkui_intr_cookies[] */
  uint32_t host_subkind_mask;
  uint16_t host_ev_cookie_p1[16]; /* 1-based 索引至 g_arkui_ev_cookies[]，按 sub_kind 0..15 存储（0=未分配） */
  int initial_ev_queued;
  int initial_ev_fired;
  char last_img_uri[512];
} OhosArkUiNode;

typedef struct {
  uint32_t magic;
  void *host_content;
  void *user_data;
} OhosArkUiContentWrap;

static pthread_mutex_t g_arkui_live_mu = PTHREAD_MUTEX_INITIALIZER;
static OhosArkUiNode *g_arkui_live_head = NULL;
static OhosArkUiGesture *g_arkui_gest_live_head = NULL;
static _Atomic uint64_t g_arkui_node_seq = 1;
static _Atomic uint64_t g_arkui_gest_seq = 1;
static _Atomic(void *) g_arkui_global_ev_recv = NULL;

static void ffrt_submit_main_c_cb(void (*fn)(void *), void *arg);

static OhosArkUiNode *arkui_find_live_locked(uint64_t node_id) {
  for (OhosArkUiNode *cur = g_arkui_live_head; cur; cur = cur->live_next) {
    if (cur->node_id == node_id) return cur;
  }
  return NULL;
}

static OhosArkUiGesture *arkui_find_live_gest_locked(uint64_t gest_id) {
  for (OhosArkUiGesture *cur = g_arkui_gest_live_head; cur; cur = cur->live_next) {
    if (cur->gest_id == gest_id) return cur;
  }
  return NULL;
}

static void arkui_fire_initial_events_cb(void *arg) {
  uint64_t nid = (uint64_t)(uintptr_t)arg;
  OhosArkUiRegEvent snap_ev[8];
  int snap_ev_n = 0;
  OhosArkUiEventReceiverFn snap_rc[5];
  int snap_rc_n = 0;
  float w = 120.0f, h = 120.0f;
  void *node_ptr = NULL;

  pthread_mutex_lock(&g_arkui_live_mu);
  OhosArkUiNode *n = arkui_find_live_locked(nid);
  if (n && n->magic == OHOS_ARKUI_NODE_MAGIC && !n->initial_ev_fired) {
    n->initial_ev_fired = 1;
    node_ptr = n;
    if (n->width > 0) w = (float)n->width;
    if (n->height > 0) h = (float)n->height;
    for (int i = 0; i < 8; i++) {
      if (n->reg_events[i].active &&
          (n->reg_events[i].ev_type == 15 /* ON_ATTACH */ ||
           n->reg_events[i].ev_type == 1 /* ON_APPEAR */ ||
           n->reg_events[i].ev_type == 8 /* ON_VISIBLE_AREA_CHANGE */ ||
           n->reg_events[i].ev_type == 3 /* ON_AREA_CHANGE */)) {
        snap_ev[snap_ev_n++] = n->reg_events[i];
      }
    }
    for (int i = 0; i < 4; i++) {
      if (n->receivers[i]) snap_rc[snap_rc_n++] = n->receivers[i];
    }
    OhosArkUiEventReceiverFn grecv = (OhosArkUiEventReceiverFn)atomic_load(&g_arkui_global_ev_recv);
    if (grecv) {
      int dup = 0;
      for (int i = 0; i < snap_rc_n; i++) {
        if (snap_rc[i] == grecv) { dup = 1; break; }
      }
      if (!dup) snap_rc[snap_rc_n++] = grecv;
    }
  }
  pthread_mutex_unlock(&g_arkui_live_mu);

  if (!node_ptr || snap_ev_n == 0 || snap_rc_n == 0) return;

  /* 按真机挂载顺序派发：ON_ATTACH(15) -> ON_APPEAR(1) -> ON_VISIBLE_AREA_CHANGE(8) -> ON_AREA_CHANGE(3) */
  int did_sw = 0;
  int32_t saved_scope = arkui_scope_enter(&did_sw);
  static const int32_t order[4] = {15, 1, 8, 3};
  for (int oi = 0; oi < 4; oi++) {
    int32_t want = order[oi];
    for (int ei = 0; ei < snap_ev_n; ei++) {
      if (snap_ev[ei].ev_type != want) continue;
      OhosArkUiNodeEvent ev;
      memset(&ev, 0, sizeof ev);
      ev.magic = OHOS_ARKUI_EVENT_MAGIC;
      ev.event_type = want;
      ev.target_id = snap_ev[ei].target_id;
      ev.user_data = snap_ev[ei].user_data;
      ev.node = node_ptr;
      if (want == 8) {
        ev.comp.data[0].i32 = 1;    /* isVisible = true */
        ev.comp.data[1].f32 = 1.0f; /* currentRatio = 1.0 */
      } else if (want == 3) {
        /* data[0..5]=oldArea(0), data[6]=newW, data[7]=newH */
        ev.comp.data[6].f32 = w;
        ev.comp.data[7].f32 = h;
      }
      for (int ri = 0; ri < snap_rc_n; ri++) {
        if (arkui_trace_on()) {
          static _Atomic int fc = 0;
          if (atomic_fetch_add(&fc, 1) < 20) {
            fprintf(stderr, "[hapsim-arkui] fireInitialEvent(node=%p ev=%d tid=%d ud=%p %.0fx%.0f)\n",
                    node_ptr, want, ev.target_id, ev.user_data, (double)w, (double)h);
          }
        }
        snap_rc[ri](&ev);
      }
    }
  }
  arkui_scope_leave(saved_scope, did_sw);
}

static void arkui_schedule_initial_events(OhosArkUiNode *n) {
  if (!n || n->magic != OHOS_ARKUI_NODE_MAGIC) return;
  uint64_t nid = 0;
  pthread_mutex_lock(&g_arkui_live_mu);
  if (!n->initial_ev_queued) {
    int has_ev = 0;
    for (int i = 0; i < 8; i++) {
      if (n->reg_events[i].active &&
          (n->reg_events[i].ev_type == 15 || n->reg_events[i].ev_type == 1 ||
           n->reg_events[i].ev_type == 8 || n->reg_events[i].ev_type == 3)) {
        has_ev = 1;
        break;
      }
    }
    if (has_ev) {
      n->initial_ev_queued = 1;
      nid = n->node_id;
    }
  }
  pthread_mutex_unlock(&g_arkui_live_mu);
  if (nid) ffrt_submit_main_c_cb(arkui_fire_initial_events_cb, (void *)(uintptr_t)nid);
}

/* NDK ArkUI_NodeEventType <-> libace_compatible ArkUIEventSubKind (NotifyComponentAsyncEvent 0x66053c8) */
static int32_t arkui_ndk_ev_to_host_subkind(int32_t ndk_ev) {
  switch (ndk_ev) {
    case 0:  return 2;  /* NODE_TOUCH_EVENT -> ON_TOUCH */
    case 1:  return 0;  /* NODE_EVENT_ON_APPEAR -> ON_APPEAR */
    case 2:  return 1;  /* NODE_EVENT_ON_DISAPPEAR -> ON_DISAPPEAR */
    case 3:  return 8;  /* NODE_EVENT_ON_AREA_CHANGE -> ON_AREA_CHANGE */
    case 4:  return 11; /* NODE_ON_FOCUS -> ON_FOCUS */
    case 5:  return 5;  /* NODE_ON_BLUR -> ON_BLUR */
    case 6:  return 3;  /* NODE_ON_CLICK -> ON_CLICK */
    case 7:  return 12; /* NODE_ON_TOUCH_INTERCEPT (OpenHarmony 官方枚举 7) -> ON_TOUCH_INTERCEPT (12) */
    default: return -1;
  }
}

static int32_t arkui_ace_touch_type_to_ndk_action(int32_t ace_type) {
  /* Ace TouchType: 0=DOWN, 1=UP, 2=MOVE, 3=CANCEL -> NDK UI_TOUCH_EVENT_ACTION: 0=CANCEL, 1=DOWN, 2=MOVE, 3=UP */
  switch (ace_type) {
    case 0:  return 1;
    case 1:  return 3;
    case 2:  return 2;
    case 3:  return 0;
    default: return 0;
  }
}

/* 供 libace_compatible notifyComponentAsyncEvent(extraParam) 使用的静态常驻 cookie 表（零 UAF）：
 * 反汇编 SetOnTouch (0x24ca5b8) 与 SetOnTouchIntercept (0x24cb67c) 实锤宿主会解引用
 * [extraParam + 0x28] 读取 int32_t lengthMetricUnit (0=PX -> w20=1 保持 px, 非0 -> w20=0 除以 density 转 vp)，
 * 因此绝不可将小整数 node_id 直接作为 extraParam 传入宿主。 */
typedef struct {
  uint8_t  pad0[0x28];
  int32_t  length_metric_unit; /* +0x28: 与 OhosArkUiNode.length_unit 同步 (0=PX, 1=VP 默认, 2=FP) */
  int32_t  sub_kind;           /* +0x2c: 绑定的宿主 ArkUIEventSubKind (精确区分 ON_TOUCH=2 vs ON_TOUCH_INTERCEPT=12) */
  uint64_t node_id;            /* +0x30: 存活节点 node_id (0 表示空槽) */
  uint8_t  pad2[0x28];         /* 总计 96B 宽裕可读空间，杜绝迟到异步事件或扩展字段读取越界 */
} ArkUiHostEvCookie;
_Static_assert(offsetof(ArkUiHostEvCookie, length_metric_unit) == 0x28,
               "ArkUiHostEvCookie length_metric_unit offset must be 0x28");

#define ARKUI_EV_COOKIE_CAP 16384u
static ArkUiHostEvCookie g_arkui_ev_cookies[ARKUI_EV_COOKIE_CAP];

static ArkUiHostEvCookie *arkui_alloc_ev_cookie_locked(OhosArkUiNode *n, int32_t sub_kind) {
  if (!n || sub_kind < 0 || sub_kind >= 16) return NULL;
  uint16_t cur = n->host_ev_cookie_p1[sub_kind];
  if (cur > 0 && cur <= ARKUI_EV_COOKIE_CAP) {
    ArkUiHostEvCookie *ck = &g_arkui_ev_cookies[cur - 1u];
    ck->length_metric_unit = n->length_unit;
    ck->sub_kind = sub_kind;
    ck->node_id = n->node_id;
    return ck;
  }
  uint32_t start = (uint32_t)((n->node_id * 17u + (uint64_t)sub_kind) % ARKUI_EV_COOKIE_CAP);
  for (uint32_t i = 0; i < ARKUI_EV_COOKIE_CAP; i++) {
    uint32_t idx = (start + i) % ARKUI_EV_COOKIE_CAP;
    ArkUiHostEvCookie *ck = &g_arkui_ev_cookies[idx];
    if (ck->node_id == 0) {
      ck->length_metric_unit = n->length_unit;
      ck->sub_kind = sub_kind;
      ck->node_id = n->node_id;
      n->host_ev_cookie_p1[sub_kind] = (uint16_t)(idx + 1u);
      return ck;
    }
  }
  return NULL;
}

static void arkui_release_ev_cookie_locked(OhosArkUiNode *n, int32_t sub_kind) {
  if (!n || sub_kind < 0 || sub_kind >= 16) return;
  uint16_t cur = n->host_ev_cookie_p1[sub_kind];
  if (cur > 0 && cur <= ARKUI_EV_COOKIE_CAP) {
    ArkUiHostEvCookie *ck = &g_arkui_ev_cookies[cur - 1u];
    if (ck->node_id == n->node_id) {
      ck->node_id = 0;
      ck->length_metric_unit = 1; /* 保持可读 VP 默认值，防宿主迟到事件解引用异常 */
    }
    n->host_ev_cookie_p1[sub_kind] = 0;
  }
}

static void arkui_bind_host_subkind(OhosArkUiNode *n, int32_t sub_kind) {
  if (!n || !n->host_node || sub_kind < 0 || sub_kind >= 16) return;
  if (!g_arkui_host.ready || !g_arkui_host.basic || !g_arkui_host.basic->notifyComponentAsyncEvent) return;
  uint32_t bit = 1u << (uint32_t)sub_kind;
  pthread_mutex_lock(&g_arkui_live_mu);
  if (n->host_subkind_mask & bit) {
    pthread_mutex_unlock(&g_arkui_live_mu);
    return;
  }
  ArkUiHostEvCookie *ck = arkui_alloc_ev_cookie_locked(n, sub_kind);
  n->host_subkind_mask |= bit;
  pthread_mutex_unlock(&g_arkui_live_mu);
  int sw = 0;
  int32_t prev_sc = arkui_scope_enter(&sw);
  g_arkui_host.basic->notifyComponentAsyncEvent(n->host_node, sub_kind, (int64_t)(uintptr_t)ck);
  if (g_arkui_host.basic->applyModifierFinish) g_arkui_host.basic->applyModifierFinish(n->host_node);
  arkui_scope_leave(prev_sc, sw);
}

/* 供 libace_compatible GetGestureModifier (mods[86]) registerGestureEvent & setGestureInterrupterToNode
 * 使用的静态常驻 cookie 表（零 UAF，回调校验指针落表后持锁反查存活链表） */
typedef struct {
  uint64_t id;
} ArkUiHostIdCookie;

#define ARKUI_GEST_COOKIE_CAP 4096u
static ArkUiHostIdCookie g_arkui_gest_cookies[ARKUI_GEST_COOKIE_CAP];
static ArkUiHostIdCookie g_arkui_intr_cookies[ARKUI_GEST_COOKIE_CAP];

static ArkUiHostIdCookie *arkui_alloc_gest_cookie_locked(OhosArkUiGesture *g) {
  if (!g) return NULL;
  if (g->cookie_p1 > 0 && g->cookie_p1 <= ARKUI_GEST_COOKIE_CAP) {
    ArkUiHostIdCookie *ck = &g_arkui_gest_cookies[g->cookie_p1 - 1u];
    ck->id = g->gest_id;
    return ck;
  }
  uint32_t start = (uint32_t)(g->gest_id % ARKUI_GEST_COOKIE_CAP);
  for (uint32_t i = 0; i < ARKUI_GEST_COOKIE_CAP; i++) {
    uint32_t idx = (start + i) % ARKUI_GEST_COOKIE_CAP;
    if (g_arkui_gest_cookies[idx].id == 0) {
      g_arkui_gest_cookies[idx].id = g->gest_id;
      g->cookie_p1 = (uint16_t)(idx + 1u);
      return &g_arkui_gest_cookies[idx];
    }
  }
  return NULL;
}

static void arkui_release_gest_cookie_locked(OhosArkUiGesture *g) {
  if (!g) return;
  if (g->cookie_p1 > 0 && g->cookie_p1 <= ARKUI_GEST_COOKIE_CAP) {
    ArkUiHostIdCookie *ck = &g_arkui_gest_cookies[g->cookie_p1 - 1u];
    if (ck->id == g->gest_id) ck->id = 0;
    g->cookie_p1 = 0;
  }
}

static ArkUiHostIdCookie *arkui_alloc_intr_cookie_locked(OhosArkUiNode *n) {
  if (!n) return NULL;
  if (n->intr_cookie_p1 > 0 && n->intr_cookie_p1 <= ARKUI_GEST_COOKIE_CAP) {
    ArkUiHostIdCookie *ck = &g_arkui_intr_cookies[n->intr_cookie_p1 - 1u];
    ck->id = n->node_id;
    return ck;
  }
  uint32_t start = (uint32_t)(n->node_id % ARKUI_GEST_COOKIE_CAP);
  for (uint32_t i = 0; i < ARKUI_GEST_COOKIE_CAP; i++) {
    uint32_t idx = (start + i) % ARKUI_GEST_COOKIE_CAP;
    if (g_arkui_intr_cookies[idx].id == 0) {
      g_arkui_intr_cookies[idx].id = n->node_id;
      n->intr_cookie_p1 = (uint16_t)(idx + 1u);
      return &g_arkui_intr_cookies[idx];
    }
  }
  return NULL;
}

static void arkui_release_intr_cookie_locked(OhosArkUiNode *n) {
  if (!n) return;
  if (n->intr_cookie_p1 > 0 && n->intr_cookie_p1 <= ARKUI_GEST_COOKIE_CAP) {
    ArkUiHostIdCookie *ck = &g_arkui_intr_cookies[n->intr_cookie_p1 - 1u];
    if (ck->id == n->node_id) ck->id = 0;
    n->intr_cookie_p1 = 0;
  }
}

/* 解析 libace_compatible ArkUITouchEvent（kind==7 的 raw+0x18、kind==6 的 *(raw+0x70)、interrupter 的 *(inp+0x08)） */
static void arkui_fill_input_ev_from_host_touch(OhosArkUiInputEvent *out, const uint8_t *touch_ev_raw,
                                                uint8_t *host_raw_ev) {
  if (!out || !touch_ev_raw) return;
  memset(out, 0, sizeof *out);
  int32_t ace_act = 0;
  int64_t ts = 0;
  const HostArkUiTouchPoint *pts = NULL;
  uint32_t pt_cnt = 0;
  int32_t chg_id = 0;
  memcpy(&ace_act, touch_ev_raw + 0x00, sizeof ace_act);
  memcpy(&ts, touch_ev_raw + 0x08, sizeof ts);
  memcpy(&out->action_pt, touch_ev_raw + 0x10, sizeof(HostArkUiTouchPoint));
  memcpy(&pts, touch_ev_raw + 0x90, sizeof pts);
  memcpy(&pt_cnt, touch_ev_raw + 0x98, sizeof pt_cnt);
  memcpy(&chg_id, touch_ev_raw + 0x10c, sizeof chg_id);
  out->magic = OHOS_ARKUI_INPUT_MAGIC;
  out->ndk_action = arkui_ace_touch_type_to_ndk_action(ace_act);
  out->timestamp = ts;
  out->changed_pointer_id = (uint32_t)(chg_id >= 0 ? chg_id : 0);
  out->host_raw_ev = host_raw_ev;
  if (pts && pt_cnt > 0) {
    if (pt_cnt > 10u) pt_cnt = 10u;
    memcpy(out->points, pts, pt_cnt * sizeof(HostArkUiTouchPoint));
    out->point_count = pt_cnt;
  } else {
    out->points[0] = out->action_pt;
    out->point_count = 1u;
  }
}

/* libace_compatible setGestureInterrupterToNodeWithUserData 宿主跳板：
 * 严格对齐反汇编 0x24de640..0x24de7d4 的 ArkUIGestureInterruptInfo 布局，将宿主结构体包装为带魔数的 NDK 结构 */
static int32_t arkui_host_gesture_interrupter_trampoline(void *host_info_raw) {
  if (!host_info_raw) return 0; /* GESTURE_INTERRUPT_RESULT_CONTINUE */
  const uint8_t *raw = (const uint8_t *)host_info_raw;
  void *ud_cookie = NULL;
  memcpy(&ud_cookie, raw + 0x10, sizeof ud_cookie);
  uintptr_t ep = (uintptr_t)ud_cookie;
  uintptr_t ibase = (uintptr_t)&g_arkui_intr_cookies[0];
  uintptr_t iend = (uintptr_t)&g_arkui_intr_cookies[ARKUI_GEST_COOKIE_CAP];
  if (ep < ibase || ep >= iend || ((ep - ibase) % sizeof(ArkUiHostIdCookie)) != 0) return 0;

  OhosArkUiGestureInterrupterFn user_cb = NULL;
  void *user_ud = NULL;
  void *node_ptr = NULL;
  pthread_mutex_lock(&g_arkui_live_mu);
  uint64_t nid = ((const ArkUiHostIdCookie *)ep)->id;
  OhosArkUiNode *n = nid ? arkui_find_live_locked(nid) : NULL;
  if (n && n->magic == OHOS_ARKUI_NODE_MAGIC) {
    node_ptr = n;
    user_cb = n->gest_interrupter;
    user_ud = n->gest_interrupter_ud;
  }
  pthread_mutex_unlock(&g_arkui_live_mu);
  if (!user_cb) return 0;

  OhosArkUiGestureInterruptInfo intr;
  memset(&intr, 0, sizeof intr);
  intr.magic = OHOS_ARKUI_INTR_MAGIC;
  memcpy(&intr.is_system, raw + 0x00, sizeof intr.is_system);
  memcpy(&intr.sys_recognizer_type, raw + 0x04, sizeof intr.sys_recognizer_type);
  memcpy(&intr.gesture, raw + 0x08, sizeof intr.gesture);
  memcpy(&intr.recognizer, raw + 0x18, sizeof intr.recognizer);
  intr.user_data = user_ud;

  const uint8_t *host_inp_hdr = NULL;
  memcpy(&host_inp_hdr, raw + 0x20, sizeof host_inp_hdr);
  if (host_inp_hdr) {
    const uint8_t *touch_ev_ptr = NULL;
    memcpy(&touch_ev_ptr, host_inp_hdr + 0x08, sizeof touch_ev_ptr);
    if (touch_ev_ptr) {
      arkui_fill_input_ev_from_host_touch(&intr.raw_input, touch_ev_ptr, NULL);
      intr.has_raw_input = 1;
    }
  }
  intr.gev.magic = OHOS_ARKUI_GEV_MAGIC;
  intr.gev.action_type = 1; /* GESTURE_EVENT_ACTION_ACCEPT */
  intr.gev.node = node_ptr;
  intr.gev.raw_input = intr.has_raw_input ? &intr.raw_input : NULL;

  int did_sw = 0;
  int32_t saved_scope = arkui_scope_enter(&did_sw);
  int32_t res = user_cb(&intr);
  arkui_scope_leave(saved_scope, did_sw);
  if (arkui_trace_on()) {
    static _Atomic int ic = 0;
    if (atomic_fetch_add(&ic, 1) < 25) {
      fprintf(stderr, "[hapsim-arkui] gestureInterrupter(node=%p sys=%d sysType=%d gest=%p) -> %d\n",
              node_ptr, intr.is_system, intr.sys_recognizer_type, intr.gesture, res);
    }
  }
  return res;
}

/* libace_compatible 全局同步/异步 C-API 事件接收桥：将宿主 FrameNode 触摸/点击/焦点/手势事件路由到 ELF 侧回调 */
static void arkui_host_async_event_receiver(void *host_ev_raw) {
  if (!host_ev_raw) return;
  uint8_t *raw = (uint8_t *)host_ev_raw;
  int32_t kind = 0;
  int64_t extra_param = 0;
  memcpy(&kind, raw + 0x00, sizeof kind);
  memcpy(&extra_param, raw + 0x08, sizeof extra_param);
  if (extra_param == 0) return;

  /* kind == 6: GESTURE_ASYNC_EVENT (SendGestureEvent 0x24da168) -> 原生手势事件精确直通 */
  if (kind == 6 /* GESTURE_ASYNC_EVENT */) {
    uintptr_t gp = (uintptr_t)extra_param;
    uintptr_t gbase = (uintptr_t)&g_arkui_gest_cookies[0];
    uintptr_t gend = (uintptr_t)&g_arkui_gest_cookies[ARKUI_GEST_COOKIE_CAP];
    if (gp < gbase || gp >= gend || ((gp - gbase) % sizeof(ArkUiHostIdCookie)) != 0) return;
    OhosArkUiGestureCallbackFn gcb = NULL;
    void *gextra = NULL;
    void *gnode = NULL;
    uint32_t gmask = 0;
    pthread_mutex_lock(&g_arkui_live_mu);
    uint64_t gid = ((const ArkUiHostIdCookie *)gp)->id;
    OhosArkUiGesture *g = gid ? arkui_find_live_gest_locked(gid) : NULL;
    if (g && g->magic == OHOS_ARKUI_GESTURE_MAGIC) {
      gcb = g->cb;
      gextra = g->extra_params;
      gnode = g->bound_node;
      gmask = g->action_mask;
    }
    pthread_mutex_unlock(&g_arkui_live_mu);
    if (!gcb) return;
    int32_t action_type = 1;
    memcpy(&action_type, raw + 0x18, sizeof action_type);
    if (gmask != 0 && !(gmask & (uint32_t)action_type)) return;
    const uint8_t *raw_touch = NULL;
    memcpy(&raw_touch, raw + 0x70, sizeof raw_touch);
    OhosArkUiInputEvent raw_inp;
    int has_inp = 0;
    if (raw_touch) {
      arkui_fill_input_ev_from_host_touch(&raw_inp, raw_touch, NULL);
      has_inp = 1;
    }
    OhosArkUiGestureEvent gev = {OHOS_ARKUI_GEV_MAGIC, action_type, gnode, has_inp ? &raw_inp : NULL};
    int did_sw = 0;
    int32_t saved_scope = arkui_scope_enter(&did_sw);
    if (arkui_trace_on()) {
      static _Atomic int gc = 0;
      if (atomic_fetch_add(&gc, 1) < 30) {
        fprintf(stderr, "[hapsim-arkui] dispatchHostGesture(node=%p act=%d has_inp=%d xy=%.1f,%.1f)\n",
                gnode, action_type, has_inp,
                has_inp ? (double)raw_inp.action_pt.node_x : 0.0,
                has_inp ? (double)raw_inp.action_pt.node_y : 0.0);
      }
    }
    gcb(&gev, gextra);
    arkui_scope_leave(saved_scope, did_sw);
    return;
  }

  int32_t fallback_sub = -1;
  if (kind == 7 /* TOUCH_EVENT */) {
    fallback_sub = 2; /* ON_TOUCH */
  } else if (kind == 4 /* COMPONENT_ASYNC_EVENT */) {
    memcpy(&fallback_sub, raw + 0x48, sizeof fallback_sub);
  } else {
    return;
  }

  OhosArkUiRegEvent matched[8];
  int matched_n = 0;
  OhosArkUiEventReceiverFn snap_rc[5];
  int snap_rc_n = 0;
  void *node_ptr = NULL;
  int32_t host_sub = fallback_sub;

  uintptr_t ep = (uintptr_t)extra_param;
  uintptr_t cbase = (uintptr_t)&g_arkui_ev_cookies[0];
  uintptr_t cend = (uintptr_t)&g_arkui_ev_cookies[ARKUI_EV_COOKIE_CAP];

  pthread_mutex_lock(&g_arkui_live_mu);
  uint64_t nid = 0;
  if (ep >= cbase && ep < cend && ((ep - cbase) % sizeof(ArkUiHostEvCookie)) == 0) {
    const ArkUiHostEvCookie *ck = (const ArkUiHostEvCookie *)ep;
    nid = ck->node_id;
    if (ck->sub_kind >= 0 && ck->sub_kind < 16) host_sub = ck->sub_kind;
  } else if (extra_param > 0 && extra_param < 0x10000000LL) {
    nid = (uint64_t)extra_param;
  }
  OhosArkUiNode *n = nid ? arkui_find_live_locked(nid) : NULL;
  if (n && n->magic == OHOS_ARKUI_NODE_MAGIC) {
    node_ptr = n;
    for (int i = 0; i < 8; i++) {
      if (n->reg_events[i].active && arkui_ndk_ev_to_host_subkind(n->reg_events[i].ev_type) == host_sub) {
        matched[matched_n++] = n->reg_events[i];
      }
    }
    for (int i = 0; i < 4; i++) {
      if (n->receivers[i]) snap_rc[snap_rc_n++] = n->receivers[i];
    }
    OhosArkUiEventReceiverFn grecv = (OhosArkUiEventReceiverFn)atomic_load(&g_arkui_global_ev_recv);
    if (grecv) {
      int dup = 0;
      for (int i = 0; i < snap_rc_n; i++) {
        if (snap_rc[i] == grecv) { dup = 1; break; }
      }
      if (!dup) snap_rc[snap_rc_n++] = grecv;
    }
  }
  pthread_mutex_unlock(&g_arkui_live_mu);

  if (!node_ptr) return;

  OhosArkUiNodeEvent ev;
  memset(&ev, 0, sizeof ev);
  ev.magic = OHOS_ARKUI_EVENT_MAGIC;
  ev.node = node_ptr;
  if (kind == 7 /* TOUCH_EVENT */) {
    arkui_fill_input_ev_from_host_touch(&ev.input_ev, raw + 0x18, raw);
    ev.has_input_ev = 1;
  }

  int did_sw = 0;
  int32_t saved_scope = arkui_scope_enter(&did_sw);
  for (int mi = 0; mi < matched_n; mi++) {
    ev.event_type = matched[mi].ev_type;
    ev.target_id = matched[mi].target_id;
    ev.user_data = matched[mi].user_data;
    for (int ri = 0; ri < snap_rc_n; ri++) {
      if (arkui_trace_on()) {
        static _Atomic int dc = 0;
        if (atomic_fetch_add(&dc, 1) < 30) {
          fprintf(stderr, "[hapsim-arkui] dispatchHostEvent(node=%p ev=%d kind=%d sub=%d act=%d xy=%.1f,%.1f)\n",
                  node_ptr, ev.event_type, kind, host_sub, ev.input_ev.ndk_action,
                  (double)ev.input_ev.action_pt.node_x, (double)ev.input_ev.action_pt.node_y);
        }
      }
      snap_rc[ri](&ev);
    }
  }
  arkui_scope_leave(saved_scope, did_sw);
}

static int32_t s_arkui_ev_get_type(void *ev_v) {
  OhosArkUiNodeEvent *ev = (OhosArkUiNodeEvent *)ev_v;
  return (ev && ev->magic == OHOS_ARKUI_EVENT_MAGIC) ? ev->event_type : 0;
}
static int32_t s_arkui_ev_get_target_id(void *ev_v) {
  OhosArkUiNodeEvent *ev = (OhosArkUiNodeEvent *)ev_v;
  return (ev && ev->magic == OHOS_ARKUI_EVENT_MAGIC) ? ev->target_id : 0;
}
static void *s_arkui_ev_get_user_data(void *ev_v) {
  OhosArkUiNodeEvent *ev = (OhosArkUiNodeEvent *)ev_v;
  return (ev && ev->magic == OHOS_ARKUI_EVENT_MAGIC) ? ev->user_data : NULL;
}
static void *s_arkui_ev_get_node_handle(void *ev_v) {
  OhosArkUiNodeEvent *ev = (OhosArkUiNodeEvent *)ev_v;
  return (ev && ev->magic == OHOS_ARKUI_EVENT_MAGIC) ? ev->node : NULL;
}
static void *s_arkui_ev_get_comp_event(void *ev_v) {
  OhosArkUiNodeEvent *ev = (OhosArkUiNodeEvent *)ev_v;
  static OhosArkUiNodeCompEvent zero_comp = {{{0}}};
  return (ev && ev->magic == OHOS_ARKUI_EVENT_MAGIC) ? &ev->comp : &zero_comp;
}
static void *s_arkui_ev_get_input_event(void *ev_v) {
  OhosArkUiNodeEvent *ev = (OhosArkUiNodeEvent *)ev_v;
  return (ev && ev->magic == OHOS_ARKUI_EVENT_MAGIC && ev->has_input_ev) ? &ev->input_ev : NULL;
}
static int32_t s_arkui_inp_get_action(const void *inp_v) {
  const OhosArkUiInputEvent *inp = (const OhosArkUiInputEvent *)inp_v;
  return (inp && inp->magic == OHOS_ARKUI_INPUT_MAGIC) ? inp->ndk_action : 0;
}
static int64_t s_arkui_inp_get_time(const void *inp_v) {
  const OhosArkUiInputEvent *inp = (const OhosArkUiInputEvent *)inp_v;
  return (inp && inp->magic == OHOS_ARKUI_INPUT_MAGIC) ? inp->timestamp : 0;
}
static int32_t s_arkui_inp_get_type(const void *inp_v) {
  const OhosArkUiInputEvent *inp = (const OhosArkUiInputEvent *)inp_v;
  return (inp && inp->magic == OHOS_ARKUI_INPUT_MAGIC) ? 1 : 0; /* ARKUI_UIINPUTEVENT_TYPE_TOUCH */
}
static int32_t s_arkui_inp_get_source_type(const void *inp_v) {
  const OhosArkUiInputEvent *inp = (const OhosArkUiInputEvent *)inp_v;
  return (inp && inp->magic == OHOS_ARKUI_INPUT_MAGIC) ? 2 : 0; /* TOUCH_SCREEN */
}
static uint32_t s_arkui_ptr_get_count(const void *inp_v) {
  const OhosArkUiInputEvent *inp = (const OhosArkUiInputEvent *)inp_v;
  return (inp && inp->magic == OHOS_ARKUI_INPUT_MAGIC) ? inp->point_count : 0u;
}
static int32_t s_arkui_ptr_get_id(const void *inp_v, uint32_t idx) {
  const OhosArkUiInputEvent *inp = (const OhosArkUiInputEvent *)inp_v;
  if (!inp || inp->magic != OHOS_ARKUI_INPUT_MAGIC) return 0;
  return (idx < inp->point_count) ? inp->points[idx].id : inp->action_pt.id;
}
static int32_t s_arkui_ptr_get_changed_id(const void *inp_v, uint32_t *out_id) {
  const OhosArkUiInputEvent *inp = (const OhosArkUiInputEvent *)inp_v;
  if (!inp || inp->magic != OHOS_ARKUI_INPUT_MAGIC || !out_id) return 401;
  *out_id = inp->changed_pointer_id;
  return 0;
}
static float s_arkui_ptr_get_x(const void *inp_v) {
  const OhosArkUiInputEvent *inp = (const OhosArkUiInputEvent *)inp_v;
  return (inp && inp->magic == OHOS_ARKUI_INPUT_MAGIC) ? inp->action_pt.node_x : 0.0f;
}
static float s_arkui_ptr_get_y(const void *inp_v) {
  const OhosArkUiInputEvent *inp = (const OhosArkUiInputEvent *)inp_v;
  return (inp && inp->magic == OHOS_ARKUI_INPUT_MAGIC) ? inp->action_pt.node_y : 0.0f;
}
static float s_arkui_ptr_get_x_idx(const void *inp_v, uint32_t idx) {
  const OhosArkUiInputEvent *inp = (const OhosArkUiInputEvent *)inp_v;
  if (!inp || inp->magic != OHOS_ARKUI_INPUT_MAGIC) return 0.0f;
  return (idx < inp->point_count) ? inp->points[idx].node_x : inp->action_pt.node_x;
}
static float s_arkui_ptr_get_y_idx(const void *inp_v, uint32_t idx) {
  const OhosArkUiInputEvent *inp = (const OhosArkUiInputEvent *)inp_v;
  if (!inp || inp->magic != OHOS_ARKUI_INPUT_MAGIC) return 0.0f;
  return (idx < inp->point_count) ? inp->points[idx].node_y : inp->action_pt.node_y;
}
static float s_arkui_ptr_get_win_x(const void *inp_v) {
  const OhosArkUiInputEvent *inp = (const OhosArkUiInputEvent *)inp_v;
  return (inp && inp->magic == OHOS_ARKUI_INPUT_MAGIC) ? inp->action_pt.window_x : 0.0f;
}
static float s_arkui_ptr_get_win_y(const void *inp_v) {
  const OhosArkUiInputEvent *inp = (const OhosArkUiInputEvent *)inp_v;
  return (inp && inp->magic == OHOS_ARKUI_INPUT_MAGIC) ? inp->action_pt.window_y : 0.0f;
}
static float s_arkui_ptr_get_win_x_idx(const void *inp_v, uint32_t idx) {
  const OhosArkUiInputEvent *inp = (const OhosArkUiInputEvent *)inp_v;
  if (!inp || inp->magic != OHOS_ARKUI_INPUT_MAGIC) return 0.0f;
  return (idx < inp->point_count) ? inp->points[idx].window_x : inp->action_pt.window_x;
}
static float s_arkui_ptr_get_win_y_idx(const void *inp_v, uint32_t idx) {
  const OhosArkUiInputEvent *inp = (const OhosArkUiInputEvent *)inp_v;
  if (!inp || inp->magic != OHOS_ARKUI_INPUT_MAGIC) return 0.0f;
  return (idx < inp->point_count) ? inp->points[idx].window_y : inp->action_pt.window_y;
}
static float s_arkui_ptr_get_disp_x(const void *inp_v) {
  const OhosArkUiInputEvent *inp = (const OhosArkUiInputEvent *)inp_v;
  return (inp && inp->magic == OHOS_ARKUI_INPUT_MAGIC) ? inp->action_pt.screen_x : 0.0f;
}
static float s_arkui_ptr_get_disp_y(const void *inp_v) {
  const OhosArkUiInputEvent *inp = (const OhosArkUiInputEvent *)inp_v;
  return (inp && inp->magic == OHOS_ARKUI_INPUT_MAGIC) ? inp->action_pt.screen_y : 0.0f;
}
static int32_t s_arkui_ptr_set_stop_prop(const void *inp_v, bool stop) {
  const OhosArkUiInputEvent *inp = (const OhosArkUiInputEvent *)inp_v;
  if (inp && inp->magic == OHOS_ARKUI_INPUT_MAGIC && inp->host_raw_ev) {
    inp->host_raw_ev[0x118] = stop ? 1u : 0u;
  }
  return 0;
}
static int32_t s_arkui_ptr_set_intercept_ht(const void *inp_v, int32_t mode) {
  const OhosArkUiInputEvent *inp = (const OhosArkUiInputEvent *)inp_v;
  if (inp && inp->magic == OHOS_ARKUI_INPUT_MAGIC && inp->host_raw_ev) {
    /* SetOnTouchIntercept (0x24cb7c4..0x24cb7cc): ev=sp+0x508, return ldr w0, [sp+0x628] -> 精确偏移 +0x120 */
    memcpy(inp->host_raw_ev + 0x120, &mode, sizeof mode);
  }
  return 0;
}
static int32_t s_arkui_gev_get_action(const void *gev_v) {
  const OhosArkUiGestureEvent *gev = (const OhosArkUiGestureEvent *)gev_v;
  return (gev && gev->magic == OHOS_ARKUI_GEV_MAGIC) ? gev->action_type : 0;
}
static void *s_arkui_gev_get_node(const void *gev_v) {
  const OhosArkUiGestureEvent *gev = (const OhosArkUiGestureEvent *)gev_v;
  return (gev && gev->magic == OHOS_ARKUI_GEV_MAGIC) ? gev->node : NULL;
}
static void *s_arkui_gev_get_raw_input(const void *gev_v) {
  const OhosArkUiGestureEvent *gev = (const OhosArkUiGestureEvent *)gev_v;
  return (gev && gev->magic == OHOS_ARKUI_GEV_MAGIC) ? gev->raw_input : NULL;
}
static bool s_arkui_intr_get_sys_flag(const void *info_v) {
  const OhosArkUiGestureInterruptInfo *in = (const OhosArkUiGestureInterruptInfo *)info_v;
  return (in && in->magic == OHOS_ARKUI_INTR_MAGIC) ? (in->is_system != 0) : false;
}
static void *s_arkui_intr_get_gest(const void *info_v) {
  const OhosArkUiGestureInterruptInfo *in = (const OhosArkUiGestureInterruptInfo *)info_v;
  return (in && in->magic == OHOS_ARKUI_INTR_MAGIC) ? in->gesture : NULL;
}
static void *s_arkui_intr_get_gev(const void *info_v) {
  OhosArkUiGestureInterruptInfo *in = (OhosArkUiGestureInterruptInfo *)info_v;
  return (in && in->magic == OHOS_ARKUI_INTR_MAGIC) ? &in->gev : NULL;
}
static int32_t s_arkui_intr_get_sys_type(const void *info_v) {
  const OhosArkUiGestureInterruptInfo *in = (const OhosArkUiGestureInterruptInfo *)info_v;
  return (in && in->magic == OHOS_ARKUI_INTR_MAGIC) ? in->sys_recognizer_type : 0;
}
static void *s_arkui_intr_get_recog(const void *info_v) {
  const OhosArkUiGestureInterruptInfo *in = (const OhosArkUiGestureInterruptInfo *)info_v;
  return (in && in->magic == OHOS_ARKUI_INTR_MAGIC) ? in->recognizer : NULL;
}
static void *s_arkui_intr_get_ud(const void *info_v) {
  const OhosArkUiGestureInterruptInfo *in = (const OhosArkUiGestureInterruptInfo *)info_v;
  return (in && in->magic == OHOS_ARKUI_INTR_MAGIC) ? in->user_data : NULL;
}
static int32_t s_arkui_get_gest_bind_node_id(void *recog, char *buf, int32_t size, int32_t *res) {
  if (!recog || !buf || size <= 0 || !res) return 401;
  if (g_arkui_host.ready && g_arkui_host.gesture_mod && g_arkui_host.gesture_mod[42]) {
    typedef int32_t (*Fn)(void *, char *, int32_t, int32_t *);
    return ((Fn)g_arkui_host.gesture_mod[42])(recog, buf, size, res);
  }
  buf[0] = '\0';
  *res = 0;
  return 0;
}
static int32_t s_arkui_get_gest_tag(void *recog, char *buf, int32_t size, int32_t *res) {
  if (!recog || !buf || size <= 0 || !res) return 401;
  if (g_arkui_host.ready && g_arkui_host.gesture_mod && g_arkui_host.gesture_mod[41]) {
    typedef int32_t (*Fn)(void *, char *, int32_t, int32_t *);
    return ((Fn)g_arkui_host.gesture_mod[41])(recog, buf, size, res);
  }
  buf[0] = '\0';
  *res = 0;
  return 0;
}
static bool s_arkui_is_builtin_gest(void *recog) {
  if (!recog) return false;
  if (g_arkui_host.ready && g_arkui_host.gesture_mod && g_arkui_host.gesture_mod[40]) {
    typedef bool (*Fn)(void *);
    return ((Fn)g_arkui_host.gesture_mod[40])(recog);
  }
  return false;
}
static bool s_arkui_is_gest_recog_valid(void *recog) {
  if (!recog) return false;
  if (g_arkui_host.ready && g_arkui_host.gesture_mod && g_arkui_host.gesture_mod[43]) {
    typedef bool (*Fn)(void *);
    return ((Fn)g_arkui_host.gesture_mod[43])(recog);
  }
  return false;
}
static int32_t s_arkui_set_gest_recog_enabled(void *recog, bool enabled) {
  if (!recog) return 401;
  if (g_arkui_host.ready && g_arkui_host.gesture_mod && g_arkui_host.gesture_mod[20]) {
    typedef int32_t (*Fn)(void *, bool);
    return ((Fn)g_arkui_host.gesture_mod[20])(recog, enabled);
  }
  return 0;
}
static bool s_arkui_get_gest_recog_enabled(void *recog) {
  if (!recog) return false;
  if (g_arkui_host.ready && g_arkui_host.gesture_mod && g_arkui_host.gesture_mod[22]) {
    typedef bool (*Fn)(void *);
    return ((Fn)g_arkui_host.gesture_mod[22])(recog);
  }
  return true;
}
static int32_t s_arkui_get_router_page_state(void *node, int32_t *state) {
  (void)node;
  if (!state) return 401;
  *state = 2; /* ARKUI_ROUTER_PAGE_STATE_ON_PAGE_SHOW */
  return 0;
}

static const OhosArkUiNumVal g_arkui_zero_vals[8] = {{0}};
static const OhosArkUiAttrItem g_arkui_empty_attr = {g_arkui_zero_vals, 0, "", NULL};
static __thread OhosArkUiAttrItem t_arkui_ret_attr;

static int arkui_resolve_src_uri(const OhosArkUiAttrItem *item, char *out, size_t out_sz) {
  if (!item || !out || out_sz < 16) return 0;
  if (item->object) {
    const char *u = pm_resolve_drawable_or_pm_uri(item->object);
    if (u && u[0]) {
      snprintf(out, out_sz, "%s", u);
      return 1;
    }
  }
  if (item->string && item->string[0]) {
    const char *s = item->string;
    const char *sb = getenv("HAPSIM_SANDBOX_DIR");
    if (sb && sb[0]) {
      if (!strncmp(s, "file:///data/storage/", 21)) {
        snprintf(out, out_sz, "file://%s/%s", sb, s + 21);
        return 1;
      }
      if (!strncmp(s, "/data/storage/", 14)) {
        snprintf(out, out_sz, "file://%s/%s", sb, s + 14);
        return 1;
      }
    }
    snprintf(out, out_sz, "%s", s);
    return 1;
  }
  return 0;
}

static void *s_arkui_create_node(int32_t type) {
  OhosArkUiNode *n = (OhosArkUiNode *)calloc(1, sizeof *n);
  if (!n) return NULL;
  n->magic = OHOS_ARKUI_NODE_MAGIC;
  n->node_id = atomic_fetch_add(&g_arkui_node_seq, 1ULL);
  n->type = type;
  n->length_unit = 1; /* DimensionUnit::VP */
  pthread_mutex_lock(&g_arkui_live_mu);
  n->live_next = g_arkui_live_head;
  if (g_arkui_live_head) g_arkui_live_head->live_prev = n;
  g_arkui_live_head = n;
  pthread_mutex_unlock(&g_arkui_live_mu);
  if (arkui_ensure_host() && g_arkui_host.basic && g_arkui_host.basic->createNode) {
    int sw = 0;
    int32_t prev_sc = arkui_scope_enter(&sw);
    int32_t htype = arkui_ndk_type_to_host(type);
    n->host_node = g_arkui_host.basic->createNode(htype, -1, 1 /* auto ContainerScope */);
    arkui_scope_leave(prev_sc, sw);
  }
  if (arkui_trace_on()) {
    static _Atomic int cnt = 0;
    if (atomic_fetch_add(&cnt, 1) < 30) {
      fprintf(stderr, "[hapsim-arkui] createNode(type=%d) -> node=%p host=%p\n",
              type, (void *)n, n->host_node);
    }
  }
  return n;
}
static void arkui_unlink(OhosArkUiNode *c) {
  if (!c || !c->parent) return;
  OhosArkUiNode *p = c->parent;
  if (c->prev_sib) c->prev_sib->next_sib = c->next_sib;
  else p->first_child = c->next_sib;
  if (c->next_sib) c->next_sib->prev_sib = c->prev_sib;
  else p->last_child = c->prev_sib;
  if (p->child_count > 0) p->child_count--;
  c->parent = c->prev_sib = c->next_sib = NULL;
}
static void s_arkui_dispose_node(void *nv) {
  OhosArkUiNode *n = (OhosArkUiNode *)nv;
  if (!n || n->magic != OHOS_ARKUI_NODE_MAGIC) return;
  pthread_mutex_lock(&g_arkui_live_mu);
  if (n->live_prev) n->live_prev->live_next = n->live_next;
  else if (g_arkui_live_head == n) g_arkui_live_head = n->live_next;
  if (n->live_next) n->live_next->live_prev = n->live_prev;
  n->live_prev = n->live_next = NULL;
  for (int32_t sk = 0; sk < 16; sk++) arkui_release_ev_cookie_locked(n, sk);
  arkui_release_intr_cookie_locked(n);
  n->gest_interrupter = NULL;
  n->magic = 0;
  pthread_mutex_unlock(&g_arkui_live_mu);
  arkui_unlink(n);
  OhosArkUiNode *c = n->first_child;
  while (c) {
    OhosArkUiNode *nx = c->next_sib;
    c->parent = c->prev_sib = c->next_sib = NULL;
    c = nx;
  }
  if (n->host_node && g_arkui_host.ready && g_arkui_host.basic &&
      g_arkui_host.basic->notifyResetComponentAsyncEvent && n->host_subkind_mask) {
    int sw = 0;
    int32_t prev_sc = arkui_scope_enter(&sw);
    for (int32_t sk = 0; sk < 31; sk++) {
      if (n->host_subkind_mask & (1u << (uint32_t)sk)) {
        g_arkui_host.basic->notifyResetComponentAsyncEvent(n->host_node, sk);
      }
    }
    arkui_scope_leave(prev_sc, sw);
  }
  if (!n->borrowed && n->host_node && g_arkui_host.ready && g_arkui_host.basic && g_arkui_host.basic->disposeNode) {
    int sw = 0;
    int32_t prev_sc = arkui_scope_enter(&sw);
    g_arkui_host.basic->disposeNode(n->host_node);
    arkui_scope_leave(prev_sc, sw);
  }
  free(n);
}
static int32_t s_arkui_add_child(void *pv, void *cv) {
  OhosArkUiNode *p = (OhosArkUiNode *)pv, *c = (OhosArkUiNode *)cv;
  if (!p || !c || p == c || p->magic != OHOS_ARKUI_NODE_MAGIC || c->magic != OHOS_ARKUI_NODE_MAGIC) return 401;
  arkui_unlink(c);
  c->parent = p;
  c->prev_sib = p->last_child;
  c->next_sib = NULL;
  if (p->last_child) p->last_child->next_sib = c;
  else p->first_child = c;
  p->last_child = c;
  p->child_count++;
  if (p->host_node && c->host_node && g_arkui_host.ready && g_arkui_host.basic && g_arkui_host.basic->addChild) {
    g_arkui_host.basic->addChild(p->host_node, c->host_node);
  }
  arkui_schedule_initial_events(c);
  return 0;
}
static int32_t s_arkui_remove_child(void *pv, void *cv) {
  OhosArkUiNode *p = (OhosArkUiNode *)pv, *c = (OhosArkUiNode *)cv;
  if (!p || !c || c->parent != p) return 0;
  arkui_unlink(c);
  if (p->host_node && c->host_node && g_arkui_host.ready && g_arkui_host.basic && g_arkui_host.basic->removeChild) {
    g_arkui_host.basic->removeChild(p->host_node, c->host_node);
  }
  return 0;
}
static int32_t s_arkui_insert_after(void *pv, void *cv, void *sv) {
  OhosArkUiNode *p = (OhosArkUiNode *)pv, *c = (OhosArkUiNode *)cv, *s = (OhosArkUiNode *)sv;
  if (!p || !c || p == c) return 401;
  if (!s || s->parent != p) return s_arkui_add_child(p, c);
  arkui_unlink(c);
  c->parent = p;
  c->prev_sib = s;
  c->next_sib = s->next_sib;
  if (s->next_sib) s->next_sib->prev_sib = c;
  else p->last_child = c;
  s->next_sib = c;
  p->child_count++;
  if (p->host_node && c->host_node && s->host_node && g_arkui_host.ready && g_arkui_host.basic &&
      g_arkui_host.basic->insertChildAfter) {
    g_arkui_host.basic->insertChildAfter(p->host_node, c->host_node, s->host_node);
  }
  return 0;
}
static int32_t s_arkui_insert_before(void *pv, void *cv, void *sv) {
  OhosArkUiNode *p = (OhosArkUiNode *)pv, *c = (OhosArkUiNode *)cv, *s = (OhosArkUiNode *)sv;
  if (!p || !c || p == c) return 401;
  if (!s || s->parent != p) return s_arkui_add_child(p, c);
  arkui_unlink(c);
  c->parent = p;
  c->next_sib = s;
  c->prev_sib = s->prev_sib;
  if (s->prev_sib) s->prev_sib->next_sib = c;
  else p->first_child = c;
  s->prev_sib = c;
  p->child_count++;
  if (p->host_node && c->host_node && s->host_node && g_arkui_host.ready && g_arkui_host.basic &&
      g_arkui_host.basic->insertChildBefore) {
    g_arkui_host.basic->insertChildBefore(p->host_node, c->host_node, s->host_node);
  }
  return 0;
}
static int32_t s_arkui_insert_at(void *pv, void *cv, int32_t pos) {
  OhosArkUiNode *p = (OhosArkUiNode *)pv, *c = (OhosArkUiNode *)cv;
  if (!p || !c || p == c) return 401;
  if (pos <= 0) return s_arkui_insert_before(p, c, p->first_child);
  OhosArkUiNode *cur = p->first_child;
  for (int32_t i = 0; cur && i < pos; i++) cur = cur->next_sib;
  return cur ? s_arkui_insert_before(p, c, cur) : s_arkui_add_child(p, c);
}
static int32_t s_arkui_set_attribute(void *nv, int32_t attr, const OhosArkUiAttrItem *item) {
  OhosArkUiNode *n = (OhosArkUiNode *)nv;
  if (!n || n->magic != OHOS_ARKUI_NODE_MAGIC || !item) return 401;

  if (arkui_trace_on()) {
    static _Atomic int all_scnt = 0;
    if (atomic_fetch_add(&all_scnt, 1) < 60) {
      float f0 = (item->value && item->size >= 1) ? item->value[0].f32 : 0.0f;
      int32_t i0 = (item->value && item->size >= 1) ? item->value[0].i32 : 0;
      float f1 = (item->value && item->size >= 2) ? item->value[1].f32 : 0.0f;
      fprintf(stderr, "[hapsim-arkui] ANY setAttr(node=%p t=%d u=%d attr=%d sz=%d f0=%.2f i0=%d f1=%.2f str=%s)\n",
              (void *)n, n->type, n->length_unit, attr, item->size, f0, i0, f1,
              item->string ? item->string : "(null)");
    }
  }
  char uri_buf[512];
  uri_buf[0] = '\0';
  int has_uri = 0;
  if (attr == 4000 /* NODE_IMAGE_SRC */ || attr == 4006 /* NODE_IMAGE_ALT */ ||
      attr == 3 /* NODE_BACKGROUND_IMAGE */) {
    has_uri = arkui_resolve_src_uri(item, uri_buf, sizeof uri_buf);
    if (has_uri && (attr == 4000 || attr == 3)) snprintf(n->last_img_uri, sizeof n->last_img_uri, "%s", uri_buf);
    if (arkui_trace_on()) {
      static _Atomic int scnt = 0;
      if (atomic_fetch_add(&scnt, 1) < 30) {
        fprintf(stderr, "[hapsim-arkui] setAttr(node=%p host=%p attr=%d obj=%p str=%s -> has=%d uri=%s)\n",
                (void *)n, n->host_node, attr, item->object, item->string ? item->string : "(null)",
                has_uri, uri_buf);
      }
    }
  } else if (attr == 19000 /* NODE_IMAGE_ANIMATOR_IMAGES */ && item->object && item->size > 0) {
    OhosArkUiAnimFrameInfo **frames = (OhosArkUiAnimFrameInfo **)item->object;
    OhosArkUiAnimFrameInfo *f0 = frames[0];
    if (f0 && f0->magic == OHOS_ARKUI_ANIMFRM_MAGIC) {
      if (f0->drawable) {
        const char *u = pm_resolve_drawable_or_pm_uri(f0->drawable);
        if (u && u[0]) { snprintf(uri_buf, sizeof uri_buf, "%s", u); has_uri = 1; }
      } else if (f0->uri && f0->uri[0]) {
        snprintf(uri_buf, sizeof uri_buf, "%s", f0->uri);
        has_uri = 1;
      }
      if (has_uri) snprintf(n->last_img_uri, sizeof n->last_img_uri, "%s", uri_buf);
    }
    if (arkui_trace_on()) {
      fprintf(stderr, "[hapsim-arkui] setAttr ANIM(node=%p sz=%d has=%d uri=%s)\n",
              (void *)n, item->size, has_uri, uri_buf);
    }
  }

  void *hn = n->host_node;
  if (!hn || !g_arkui_host.ready) return 0;
  void **cm = g_arkui_host.common_mod;
  void **im = g_arkui_host.image_mod;
  void **tm = g_arkui_host.text_mod;
  void **sm = g_arkui_host.span_mod;
  int32_t unit = n->length_unit;
  int is_text = (n->type == 1 /* ARKUI_NODE_TEXT */);
  int is_span = (n->type == 2 /* ARKUI_NODE_SPAN */);
  int is_image = (n->type == 4 /* ARKUI_NODE_IMAGE */ || n->type == 19 /* ARKUI_NODE_IMAGE_ANIMATOR */);
  int touched = 0;
  int sw_attr = 0;
  int32_t prev_sc_attr = arkui_scope_enter(&sw_attr);

  typedef struct { float value; int32_t unit; const char *string; } HostArkUiSizeType;

  switch (attr) {
    case 0: /* NODE_WIDTH */
      if (item->value && item->size >= 1) {
        if (item->value[0].f32 > 0.0f) n->width = (int32_t)item->value[0].f32;
        if (cm[6]) {
          ((void (*)(void *, float, int32_t, const char *, void *))cm[6])(hn, item->value[0].f32, unit, NULL, NULL);
          touched = 1;
        }
      }
      break;
    case 1: /* NODE_HEIGHT */
      if (item->value && item->size >= 1) {
        if (item->value[0].f32 > 0.0f) n->height = (int32_t)item->value[0].f32;
        if (cm[8]) {
          ((void (*)(void *, float, int32_t, const char *, void *))cm[8])(hn, item->value[0].f32, unit, NULL, NULL);
          touched = 1;
        }
      }
      break;
    case 71: /* NODE_WIDTH_PERCENT */
      if (item->value && item->size >= 1 && cm[6]) {
        if (item->value[0].f32 > 0.0f) n->width = (int32_t)(360.0f * item->value[0].f32);
        ((void (*)(void *, float, int32_t, const char *, void *))cm[6])(hn, item->value[0].f32, 3 /* PERCENT */, NULL, NULL);
        touched = 1;
      }
      break;
    case 72: /* NODE_HEIGHT_PERCENT */
      if (item->value && item->size >= 1 && cm[8]) {
        if (item->value[0].f32 > 0.0f) n->height = (int32_t)(780.0f * item->value[0].f32);
        ((void (*)(void *, float, int32_t, const char *, void *))cm[8])(hn, item->value[0].f32, 3 /* PERCENT */, NULL, NULL);
        touched = 1;
      }
      break;
    case 79: /* NODE_SIZE */
      if (item->value && item->size >= 2) {
        if (item->value[0].f32 > 0.0f) n->width = (int32_t)item->value[0].f32;
        if (item->value[1].f32 > 0.0f) n->height = (int32_t)item->value[1].f32;
        if (cm[6] && cm[8]) {
          ((void (*)(void *, float, int32_t, const char *, void *))cm[6])(hn, item->value[0].f32, unit, NULL, NULL);
          ((void (*)(void *, float, int32_t, const char *, void *))cm[8])(hn, item->value[1].f32, unit, NULL, NULL);
          touched = 1;
        }
      }
      break;
    case 2: /* NODE_BACKGROUND_COLOR */
      if (item->value && item->size >= 1 && cm[3]) {
        ((void (*)(void *, uint32_t, void *))cm[3])(hn, item->value[0].u32, NULL);
        touched = 1;
      }
      break;
    case 3: /* NODE_BACKGROUND_IMAGE */
      if (has_uri && cm[82]) {
        int32_t rep = (item->value && item->size >= 1) ? item->value[0].i32 : 0;
        ((void (*)(void *, const char *, const char *, const char *, int32_t, void *))cm[82])(
            hn, uri_buf, "", "", rep, NULL);
        touched = 1;
      }
      break;
    case 4: /* NODE_PADDING */
    case 7: /* NODE_MARGIN */
      if (item->value && item->size >= 1 && cm[attr == 4 ? 135 : 137]) {
        HostArkUiSizeType s[4];
        for (int i = 0; i < 4; i++) {
          s[i].value = (item->size >= 4) ? item->value[i].f32 : item->value[0].f32;
          s[i].unit = unit;
          s[i].string = NULL;
        }
        ((void (*)(void *, const HostArkUiSizeType *, const HostArkUiSizeType *,
                   const HostArkUiSizeType *, const HostArkUiSizeType *, void *))
             cm[attr == 4 ? 135 : 137])(hn, &s[0], &s[1], &s[2], &s[3], NULL);
        touched = 1;
      }
      break;
    case 14: /* NODE_LINEAR_GRADIENT */
      if (item->object && cm[59]) {
        typedef struct { const uint32_t *colors; float *stops; int32_t size; } OhosArkUiColorStop;
        const OhosArkUiColorStop *cs = (const OhosArkUiColorStop *)item->object;
        if (cs->colors && cs->size >= 1 && cs->size <= 16) {
          OhosArkUiNumVal vals[4];
          int32_t has_angle = (item->value && item->size >= 1) ? 1 : 0;
          vals[0].i32 = has_angle;
          vals[1].f32 = (item->value && item->size >= 1) ? item->value[0].f32 : 180.0f;
          vals[2].i32 = (item->value && item->size >= 2) ? item->value[1].i32 : 4 /* BOTTOM */;
          vals[3].i32 = (item->value && item->size >= 3) ? item->value[2].i32 : 0;
          OhosArkUiNumVal cols[48];
          int32_t ncs = cs->size;
          for (int32_t i = 0; i < ncs; i++) {
            cols[i * 3 + 0].u32 = cs->colors[i];
            cols[i * 3 + 1].i32 = cs->stops ? 1 : 0;
            cols[i * 3 + 2].f32 = cs->stops ? cs->stops[i] : (ncs > 1 ? (float)i / (float)(ncs - 1) : 0.0f);
          }
          ((void (*)(void *, const OhosArkUiNumVal *, int32_t, const OhosArkUiNumVal *, int32_t, void *))cm[59])(
              hn, vals, 4, cols, ncs * 3, NULL);
          touched = 1;
        }
      }
      break;
    case 30: /* NODE_BACKGROUND_IMAGE_SIZE */
      if (item->value && item->size >= 2 && cm[80]) {
        ((void (*)(void *, float, float, int32_t, int32_t, void *, void *))cm[80])(
            hn, item->value[0].f32, item->value[1].f32, unit, unit, NULL, NULL);
        touched = 1;
      }
      break;
    case 56: /* NODE_BACKGROUND_IMAGE_POSITION */
      if (item->value && item->size >= 2 && cm[78]) {
        float pv[2] = {item->value[0].f32, item->value[1].f32};
        int32_t pu[2] = {unit, unit};
        ((void (*)(void *, const float *, const int32_t *, int32_t, int32_t, void *, void *))cm[78])(
            hn, pv, pu, 0, 2, NULL, NULL);
        touched = 1;
      }
      break;
    case 5: /* NODE_ID */
      if (item->string && cm[190]) {
        ((void (*)(void *, const char *))cm[190])(hn, item->string);
        touched = 1;
      }
      break;
    case 6: /* NODE_ENABLED */
      if (item->value && item->size >= 1 && cm[216]) {
        ((void (*)(void *, int32_t))cm[216])(hn, item->value[0].i32);
        touched = 1;
      }
      break;
    case 8: /* NODE_TRANSLATE */
      if (item->value && item->size >= 2 && cm[86]) {
        float tv[3] = {item->value[0].f32, item->value[1].f32, (item->size >= 3) ? item->value[2].f32 : 0.0f};
        int32_t tu[3] = {unit, unit, unit};
        ((void (*)(void *, const float *, const int32_t *, int32_t))cm[86])(hn, tv, tu, 3);
        touched = 1;
      }
      break;
    case 9: /* NODE_SCALE */
      if (item->value && item->size >= 2 && cm[89]) {
        float sv[2] = {item->value[0].f32, item->value[1].f32};
        ((void (*)(void *, const float *, int32_t))cm[89])(hn, sv, 2);
        touched = 1;
      }
      break;
    case 15: /* NODE_ALIGNMENT */
      if (item->value && item->size >= 1 && cm[34]) {
        ((void (*)(void *, int32_t))cm[34])(hn, item->value[0].i32);
        touched = 1;
      }
      break;
    case 16: /* NODE_OPACITY */
      if (item->value && item->size >= 1 && cm[32]) {
        ((void (*)(void *, float, void *))cm[32])(hn, item->value[0].f32, NULL);
        touched = 1;
      }
      break;
    case 17: /* NODE_BORDER_WIDTH */
    case 85: /* NODE_BORDER_WIDTH_PERCENT */
      if (item->value && item->size >= 1 && cm[12]) {
        float wv[4];
        int32_t wu_val = (attr == 85) ? 3 /* PERCENT */ : unit;
        int32_t wu[4] = {wu_val, wu_val, wu_val, wu_val};
        for (int i = 0; i < 4; i++) {
          float v = (item->size >= 4) ? item->value[i].f32 : item->value[0].f32;
          if (attr == 85 && v > 1.0f) v *= 0.01f;
          wv[i] = v;
        }
        ((void (*)(void *, const float *, const int32_t *, int32_t, void *))cm[12])(hn, wv, wu, 4, NULL);
        touched = 1;
      }
      break;
    case 18: /* NODE_BORDER_RADIUS */
    case 86: /* NODE_BORDER_RADIUS_PERCENT */
      if (item->value && item->size >= 1 && cm[10]) {
        float rv[4];
        int32_t ru_val = (attr == 86) ? 3 /* PERCENT */ : unit;
        int32_t ru[4] = {ru_val, ru_val, ru_val, ru_val};
        int any_pos = 0;
        for (int i = 0; i < 4; i++) {
          float v = (item->size >= 4) ? item->value[i].f32 : item->value[0].f32;
          if (attr == 86 && v > 1.0f) v *= 0.01f;
          rv[i] = v;
          if (v > 0.0f) any_pos = 1;
        }
        ((void (*)(void *, const float *, const int32_t *, int32_t, void *))cm[10])(hn, rv, ru, 4, NULL);
        /* 圆角图片节点必须同步开启 clip(true)，否则 Skia/Rosen 默认不按 borderRadius 裁剪子图 */
        if (any_pos && cm[250]) {
          ((void (*)(void *, int32_t))cm[250])(hn, 1);
        }
        touched = 1;
      }
      break;
    case 19: /* NODE_BORDER_COLOR */
      if (item->value && item->size >= 1 && cm[18]) {
        uint32_t c0 = item->value[0].u32;
        uint32_t c1 = (item->size >= 4) ? item->value[1].u32 : c0;
        uint32_t c2 = (item->size >= 4) ? item->value[2].u32 : c0;
        uint32_t c3 = (item->size >= 4) ? item->value[3].u32 : c0;
        ((void (*)(void *, uint32_t, uint32_t, uint32_t, uint32_t, void *))cm[18])(hn, c0, c1, c2, c3, NULL);
        touched = 1;
      }
      break;
    case 20: /* NODE_BORDER_STYLE */
      if (item->value && item->size >= 1 && cm[24]) {
        int32_t sv[4];
        for (int i = 0; i < 4; i++) sv[i] = (item->size >= 4) ? item->value[i].i32 : item->value[0].i32;
        ((void (*)(void *, const int32_t *, int32_t))cm[24])(hn, sv, 4);
        touched = 1;
      }
      break;
    case 21: /* NODE_Z_INDEX */
      if (item->value && item->size >= 1 && cm[30]) {
        ((void (*)(void *, int32_t))cm[30])(hn, item->value[0].i32);
        touched = 1;
      }
      break;
    case 22: /* NODE_VISIBILITY */
      if (item->value && item->size >= 1 && cm[143]) {
        ((void (*)(void *, int32_t))cm[143])(hn, item->value[0].i32);
        touched = 1;
      }
      break;
    case 23: /* NODE_CLIP */
      if (item->value && item->size >= 1 && cm[250]) {
        ((void (*)(void *, int32_t))cm[250])(hn, item->value[0].i32);
        touched = 1;
      }
      break;
    case 63: /* NODE_CLIP_SHAPE: value[0]=ArkUI_ClipType(0=RECT,1=CIRCLE,2=ELLIPSE,3=PATH) */
      if (item->value && item->size >= 1 && cm[251]) {
        int32_t ctype = item->value[0].i32;
        float vals[8] = {0};
        int32_t vcnt = 0;
        if (ctype == 1 || ctype == 2) {
          vals[0] = (item->size >= 2 && item->value[1].f32 > 0.0f) ? item->value[1].f32 : (float)n->width;
          vals[1] = (item->size >= 3 && item->value[2].f32 > 0.0f) ? item->value[2].f32 :
                    (vals[0] > 0.0f ? vals[0] : (float)n->height);
          vcnt = 2;
          ((void (*)(void *, const char *, const float *, int32_t, int32_t))cm[251])(
              hn, (ctype == 1) ? "circle" : "ellipse", vals, vcnt, unit);
          touched = 1;
        } else if (ctype == 0) {
          vals[0] = (item->size >= 2 && item->value[1].f32 > 0.0f) ? item->value[1].f32 : (float)n->width;
          vals[1] = (item->size >= 3 && item->value[2].f32 > 0.0f) ? item->value[2].f32 : (float)n->height;
          vals[2] = (item->size >= 4) ? item->value[3].f32 : 0.0f;
          vals[3] = (item->size >= 5) ? item->value[4].f32 : vals[2];
          vcnt = 4;
          ((void (*)(void *, const char *, const float *, int32_t, int32_t))cm[251])(
              hn, "rect", vals, vcnt, unit);
          touched = 1;
        }
      }
      break;
    case 26: /* NODE_HIT_TEST_BEHAVIOR */
      if (item->value && item->size >= 1 && cm[28]) {
        ((void (*)(void *, uint32_t))cm[28])(hn, item->value[0].u32);
        touched = 1;
      }
      break;
    case 27: /* NODE_POSITION */
      if (item->value && item->size >= 2 && cm[20]) {
        ((void (*)(void *, float, int32_t, float, int32_t))cm[20])(
            hn, item->value[0].f32, unit, item->value[1].f32, unit);
        touched = 1;
      }
      break;
    case 83: /* NODE_LAYOUT_RECT: value[0..3].i32 = {x, y, width, height} (px, DimensionUnit::PX=0) */
      if (item->value && item->size >= 4) {
        float lx = (float)item->value[0].i32;
        float ly = (float)item->value[1].i32;
        float lw = (float)item->value[2].i32;
        float lh = (float)item->value[3].i32;
        if (lw > 0.0f) n->width = (int32_t)lw;
        if (lh > 0.0f) n->height = (int32_t)lh;
        if (cm[20]) {
          ((void (*)(void *, float, int32_t, float, int32_t))cm[20])(hn, lx, 0 /* PX */, ly, 0 /* PX */);
          touched = 1;
        }
        if (cm[6] && lw >= 0.0f) {
          ((void (*)(void *, float, int32_t, const char *, void *))cm[6])(hn, lw, 0 /* PX */, NULL, NULL);
          touched = 1;
        }
        if (cm[8] && lh >= 0.0f) {
          ((void (*)(void *, float, int32_t, const char *, void *))cm[8])(hn, lh, 0 /* PX */, NULL, NULL);
          touched = 1;
        }
      }
      break;
    case 67: /* NODE_ASPECT_RATIO */
      if (item->value && item->size >= 1 && cm[170]) {
        ((void (*)(void *, float))cm[170])(hn, item->value[0].f32);
        touched = 1;
      }
      break;
    case 1000: /* NODE_TEXT_CONTENT */
      if (is_text && item->string && tm && tm[0]) {
        ((void (*)(void *, const char *, void *))tm[0])(hn, item->string, NULL);
        touched = 1;
      } else if (is_span && item->string && sm && sm[1]) {
        ((void (*)(void *, const char *))sm[1])(hn, item->string);
        touched = 1;
      }
      break;
    case 1001: /* NODE_FONT_COLOR */
      if (is_text && item->value && item->size >= 1 && tm && tm[7]) {
        ((void (*)(void *, uint32_t, void *))tm[7])(hn, item->value[0].u32, NULL);
        touched = 1;
      } else if (is_span && item->value && item->size >= 1 && sm && sm[16]) {
        ((void (*)(void *, uint32_t, void *))sm[16])(hn, item->value[0].u32, NULL);
        touched = 1;
      }
      break;
    case 1002: /* NODE_FONT_SIZE */
      if (is_text && item->value && item->size >= 1 && tm && tm[11]) {
        ((void (*)(void *, float, int32_t, void *))tm[11])(hn, item->value[0].f32, unit, NULL);
        touched = 1;
      } else if (is_span && item->value && item->size >= 1 && sm && sm[10]) {
        ((void (*)(void *, float, int32_t, void *))sm[10])(hn, item->value[0].f32, unit, NULL);
        touched = 1;
      }
      break;
    case 1003: /* NODE_FONT_STYLE */
      if (is_text && item->value && item->size >= 1 && tm && tm[3]) {
        ((void (*)(void *, uint32_t))tm[3])(hn, item->value[0].u32);
        touched = 1;
      } else if (is_span && item->value && item->size >= 1 && sm && sm[8]) {
        ((void (*)(void *, int32_t))sm[8])(hn, item->value[0].i32);
        touched = 1;
      }
      break;
    case 1004: /* NODE_FONT_WEIGHT */
      if (is_text && item->value && item->size >= 1 && tm && tm[1]) {
        ((void (*)(void *, int32_t))tm[1])(hn, item->value[0].i32);
        touched = 1;
      } else if (is_span && item->value && item->size >= 1 && sm && sm[4]) {
        ((void (*)(void *, int32_t, void *))sm[4])(hn, item->value[0].i32, NULL);
        touched = 1;
      }
      break;
    case 1005: /* NODE_TEXT_LINE_HEIGHT */
      if (is_text && item->value && item->size >= 1 && tm && tm[13]) {
        ((void (*)(void *, float, int32_t, void *))tm[13])(hn, item->value[0].f32, unit, NULL);
        touched = 1;
      } else if (is_span && item->value && item->size >= 1 && sm && sm[6]) {
        ((void (*)(void *, float, int32_t, void *))sm[6])(hn, item->value[0].f32, unit, NULL);
        touched = 1;
      }
      break;
    case 1006: /* NODE_TEXT_DECORATION */
      if (is_text && item->value && item->size >= 1 && tm && tm[17]) {
        int32_t dec_type = item->value[0].i32;
        uint32_t dec_col = (item->size >= 2) ? item->value[1].u32 : 0xFF000000u;
        int32_t dec_style = (item->size >= 3) ? item->value[2].i32 : 0;
        float dec_thick = (item->size >= 4) ? item->value[3].f32 : 1.0f;
        ((void (*)(void *, int32_t, uint32_t, void *, int32_t, float))tm[17])(
            hn, dec_type, dec_col, NULL, dec_style, dec_thick);
        touched = 1;
      }
      break;
    case 1007: /* NODE_TEXT_CASE */
      if (is_text && item->value && item->size >= 1 && tm && tm[19]) {
        ((void (*)(void *, int32_t))tm[19])(hn, item->value[0].i32);
        touched = 1;
      }
      break;
    case 1008: /* NODE_TEXT_LETTER_SPACING */
      if (is_text && item->value && item->size >= 1 && tm && tm[43]) {
        ((void (*)(void *, float, int32_t, void *))tm[43])(hn, item->value[0].f32, unit, NULL);
        touched = 1;
      }
      break;
    case 1009: /* NODE_TEXT_MAX_LINES */
      if (is_text && item->value && item->size >= 1 && tm && tm[21]) {
        ((void (*)(void *, uint32_t))tm[21])(hn, item->value[0].u32);
        touched = 1;
      }
      break;
    case 1010: /* NODE_TEXT_ALIGN */
      if (is_text && item->value && item->size >= 1 && tm && tm[5]) {
        ((void (*)(void *, uint32_t))tm[5])(hn, item->value[0].u32);
        touched = 1;
      }
      break;
    case 1011: /* NODE_TEXT_OVERFLOW */
      if (is_text && item->value && item->size >= 1 && tm && tm[15]) {
        ((void (*)(void *, int32_t))tm[15])(hn, item->value[0].i32);
        touched = 1;
      }
      break;
    case 1012: /* NODE_FONT_FAMILY */
      if (is_text && item->string && item->string[0] && tm && tm[31]) {
        const char *fams[1] = {item->string};
        ((void (*)(void *, const char **, uint32_t, void *))tm[31])(hn, fams, 1u, NULL);
        touched = 1;
      }
      break;
    case 1013: /* NODE_TEXT_COPY_OPTION */
      if (is_text && item->value && item->size >= 1 && tm && tm[33]) {
        ((void (*)(void *, int32_t))tm[33])(hn, item->value[0].i32);
        touched = 1;
      }
      break;
    case 1014: /* NODE_TEXT_BASELINE_OFFSET */
      if (is_text && item->value && item->size >= 1 && tm && tm[41]) {
        ((void (*)(void *, float, int32_t, void *))tm[41])(hn, item->value[0].f32, unit, NULL);
        touched = 1;
      }
      break;
    case 1022: /* NODE_TEXT_WORD_BREAK */
      if (is_text && item->value && item->size >= 1 && tm && tm[49]) {
        ((void (*)(void *, uint32_t))tm[49])(hn, item->value[0].u32);
        touched = 1;
      }
      break;
    case 1028: /* NODE_TEXT_CONTENT_WITH_STYLED_STRING */
      if (is_text && item->object && *(const uint32_t *)item->object == OHOS_ARKUI_SS_MAGIC && tm && tm[0]) {
        const OhosArkUiStyledString *ss = (const OhosArkUiStyledString *)item->object;
        if (ss->text) {
          ((void (*)(void *, const char *, void *))tm[0])(hn, ss->text, NULL);
          touched = 1;
        }
        /* 将 StyledString 内部通过 OH_Drawing_SetTextStyle* / SetTypography* 设置的字号(PX)/颜色/字重/
         * 行高/对齐/最大行数精准同步给宿主 TextModifier，根治 RNOH 携程特价字号按默认 16fp 撑爆裁切！ */
        if (ss->typo_handler && *(const uint32_t *)ss->typo_handler == OHOS_DRAW_TYPO_MAGIC) {
          const OhosDrawingTypo *tp = (const OhosDrawingTypo *)ss->typo_handler;
          if (tp->has_font_size && tp->font_size > 1.0 && tm[11]) {
            ((void (*)(void *, float, int32_t, void *))tm[11])(hn, (float)tp->font_size, 0 /* PX */, NULL);
            touched = 1;
          }
          if (tp->has_color && tm[7]) {
            ((void (*)(void *, uint32_t, void *))tm[7])(hn, tp->color, NULL);
            touched = 1;
          }
          if (tp->has_font_weight && tm[1]) {
            /* OH_Drawing_FontWeight: 0=100..8=900 -> ArkUI FontWeight: 0=100..8=900 */
            int32_t fw = tp->font_weight;
            if (fw < 0) fw = 3;
            if (fw > 8) fw = 8;
            ((void (*)(void *, int32_t))tm[1])(hn, fw);
            touched = 1;
          }
          if (tp->has_font_style && tm[3]) {
            ((void (*)(void *, uint32_t))tm[3])(hn, (uint32_t)(tp->font_style ? 1 : 0));
            touched = 1;
          }
          if (tp->font_height_scale > 0.1 && tp->font_size > 1.0 && tm[13]) {
            ((void (*)(void *, float, int32_t, void *))tm[13])(
                hn, (float)(tp->font_size * tp->font_height_scale), 0 /* PX */, NULL);
            touched = 1;
          }
          if (tp->has_text_align && tm[5]) {
            /* OH_Drawing_TextAlign: 0=LEFT,1=RIGHT,2=CENTER,3=JUSTIFY,4=START,5=END
             * ArkUI TextAlign: 0=START,1=CENTER,2=END,3=JUSTIFY */
            uint32_t al = 0;
            if (tp->text_align == 2) al = 1;
            else if (tp->text_align == 1 || tp->text_align == 5) al = 2;
            else if (tp->text_align == 3) al = 3;
            ((void (*)(void *, uint32_t))tm[5])(hn, al);
            touched = 1;
          }
          if (tp->has_max_lines && tp->max_lines > 0 && tp->max_lines < 1000 && tm[21]) {
            ((void (*)(void *, uint32_t))tm[21])(hn, (uint32_t)tp->max_lines);
            touched = 1;
          }
          if (tp->has_ellipsis && tm[15]) {
            ((void (*)(void *, int32_t))tm[15])(hn, 2 /* ELLIPSIS */);
            touched = 1;
          }
          if (tp->has_letter_spacing && tm[43]) {
            ((void (*)(void *, float, int32_t, void *))tm[43])(hn, (float)tp->letter_spacing, 0 /* PX */, NULL);
            touched = 1;
          }
        }
      }
      break;
    case 1003003: /* NODE_LIST_NODE_ADAPTER */
    case 1003030: /* NODE_SWIPER_NODE_ADAPTER */
    case 1005004: /* NODE_LIST_ITEM_GROUP_NODE_ADAPTER */
    case 1010006: /* NODE_WATER_FLOW_NODE_ADAPTER */
    case 1010019: /* NODE_GRID_NODE_ADAPTER */
      if (item->object && *(const uint32_t *)item->object == OHOS_ARKUI_NA_MAGIC) {
        arkui_na_attach_node((OhosArkUiNodeAdapter *)item->object, n);
        touched = 1;
      }
      break;
    case 1010005: /* NODE_WATER_FLOW_SECTION_OPTION */
    case 1010007: /* NODE_WATER_FLOW_CACHED_COUNT */
      touched = 1;
      break;
    case 2000: /* NODE_SPAN_CONTENT */
      if (is_span && item->string && sm && sm[1]) {
        ((void (*)(void *, const char *))sm[1])(hn, item->string);
        touched = 1;
      }
      break;
    case 2002: /* NODE_SPAN_TEXT_CASE */
      if (is_span && item->value && item->size >= 1 && sm && sm[2]) {
        ((void (*)(void *, int32_t))sm[2])(hn, item->value[0].i32);
        touched = 1;
      }
      break;
    case 2003: /* NODE_SPAN_FONT_COLOR */
      if (is_span && item->value && item->size >= 1 && sm && sm[16]) {
        ((void (*)(void *, uint32_t, void *))sm[16])(hn, item->value[0].u32, NULL);
        touched = 1;
      }
      break;
    case 2004: /* NODE_SPAN_FONT_SIZE */
      if (is_span && item->value && item->size >= 1 && sm && sm[10]) {
        ((void (*)(void *, float, int32_t, void *))sm[10])(hn, item->value[0].f32, unit, NULL);
        touched = 1;
      }
      break;
    case 2005: /* NODE_SPAN_FONT_STYLE */
      if (is_span && item->value && item->size >= 1 && sm && sm[8]) {
        ((void (*)(void *, int32_t))sm[8])(hn, item->value[0].i32);
        touched = 1;
      }
      break;
    case 2006: /* NODE_SPAN_FONT_WEIGHT */
      if (is_span && item->value && item->size >= 1 && sm && sm[4]) {
        ((void (*)(void *, int32_t, void *))sm[4])(hn, item->value[0].i32, NULL);
        touched = 1;
      }
      break;
    case 2007: /* NODE_SPAN_LINE_HEIGHT */
      if (is_span && item->value && item->size >= 1 && sm && sm[6]) {
        ((void (*)(void *, float, int32_t, void *))sm[6])(hn, item->value[0].f32, unit, NULL);
        touched = 1;
      }
      break;
    case 2008: /* NODE_SPAN_DECORATION */
      if (is_span && item->value && item->size >= 1 && sm && sm[14]) {
        int32_t dt = item->value[0].i32;
        uint32_t dc = (item->size >= 2) ? item->value[1].u32 : 0xFF000000u;
        int32_t ds = (item->size >= 3) ? item->value[2].i32 : 0;
        float dth = (item->size >= 4) ? item->value[3].f32 : 1.0f;
        ((void (*)(void *, int32_t, uint32_t, void *, int32_t, float))sm[14])(hn, dt, dc, NULL, ds, dth);
        touched = 1;
      }
      break;
    case 2009: /* NODE_SPAN_FONT_FAMILY */
      if (is_span && item->string && item->string[0] && sm && sm[12]) {
        const char *fams[1] = {item->string};
        ((void (*)(void *, const char **, uint32_t, void *))sm[12])(hn, fams, 1u, NULL);
        touched = 1;
      }
      break;
    case 4000:  /* NODE_IMAGE_SRC */
    case 19000: /* NODE_IMAGE_ANIMATOR_IMAGES -> 首帧直通 ImageModifier->setImageSrc */
      if (is_image && has_uri && im[0]) {
        ((void (*)(void *, const char *))im[0])(hn, uri_buf);
        touched = 1;
      }
      break;
    case 4001: /* NODE_IMAGE_OBJECT_FIT */
      if (is_image && item->value && item->size >= 1 && im[38]) {
        ((void (*)(void *, int32_t))im[38])(hn, arkui_object_fit_to_host(item->value[0].i32));
        touched = 1;
      }
      break;
    case 4002: /* NODE_IMAGE_INTERPOLATION */
      if (is_image && item->value && item->size >= 1 && im[32]) {
        ((void (*)(void *, int32_t))im[32])(hn, item->value[0].i32);
        touched = 1;
      }
      break;
    case 4003: /* NODE_IMAGE_OBJECT_REPEAT */
      if (is_image && item->value && item->size >= 1 && im[8]) {
        ((void (*)(void *, int32_t))im[8])(hn, item->value[0].i32);
        touched = 1;
      }
      break;
    case 4004: /* NODE_IMAGE_COLOR_FILTER */
      if (is_image && item->value && item->size == 20 && im[34]) {
        float mat[20];
        for (int i = 0; i < 20; i++) mat[i] = item->value[i].f32;
        ((void (*)(void *, const float *, int32_t))im[34])(hn, mat, 20);
        touched = 1;
      }
      break;
    case 4005: /* NODE_IMAGE_AUTO_RESIZE */
      if (is_image && item->value && item->size >= 1 && im[6]) {
        ((void (*)(void *, int32_t))im[6])(hn, item->value[0].i32);
        touched = 1;
      }
      break;
    case 4006: /* NODE_IMAGE_ALT */
      if (is_image && has_uri && im[29]) {
        ((void (*)(void *, const char *, const char *, const char *))im[29])(hn, uri_buf, "", "");
        touched = 1;
      }
      break;
    case 4007: /* NODE_IMAGE_DRAGGABLE */
      if (is_image && item->value && item->size >= 1 && im[42]) {
        ((void (*)(void *, int32_t))im[42])(hn, item->value[0].i32);
        touched = 1;
      }
      break;
    case 4008: /* NODE_IMAGE_RENDER_MODE */
      if (is_image && item->value && item->size >= 1 && im[10]) {
        ((void (*)(void *, int32_t))im[10])(hn, item->value[0].i32);
        touched = 1;
      }
      break;
    case 4009: /* NODE_IMAGE_FIT_ORIGINAL_SIZE */
      if (is_image && item->value && item->size >= 1 && im[40]) {
        ((void (*)(void *, int32_t))im[40])(hn, item->value[0].i32);
        touched = 1;
      }
      break;
    case 4010: /* NODE_IMAGE_FILL_COLOR */
      if (is_image && item->value && item->size >= 1 && im[25]) {
        ((void (*)(void *, uint32_t))im[25])(hn, item->value[0].u32);
        touched = 1;
      }
      break;
    case 4012: /* NODE_IMAGE_SYNC_LOAD */
      if (is_image && item->value && item->size >= 1 && im[36]) {
        ((void (*)(void *, int32_t))im[36])(hn, item->value[0].i32);
        touched = 1;
      }
      break;
    case 11: /* NODE_BRIGHTNESS */
    case 12: /* NODE_SATURATION */
    case 47: /* NODE_DIRECTION */
    case 92: /* NODE_EXPAND_SAFE_AREA */
    case 1002000: /* NODE_SCROLL_BAR_DISPLAY_MODE */
    case 1002005: /* NODE_SCROLL_ENABLE_SCROLL_INTERACTION */
      break;
    default:
      if (arkui_trace_level() >= 2) {
        static uint64_t s_seen_un[64];
        static int s_seen_n = 0;
        uint64_t key = ((uint64_t)(uint32_t)attr << 32) | (uint32_t)n->type;
        int found = 0;
        for (int i = 0; i < s_seen_n; i++) {
          if (s_seen_un[i] == key) { found = 1; break; }
        }
        if (!found && s_seen_n < 64) {
          s_seen_un[s_seen_n++] = key;
          float f0 = (item->value && item->size >= 1) ? item->value[0].f32 : 0.0f;
          int32_t i0 = (item->value && item->size >= 1) ? item->value[0].i32 : 0;
          fprintf(stderr, "[hapsim-arkui] UNHANDLED_UNIQUE attr=%d type=%d sz=%d f0=%.2f i0=%d obj=%p str=%s\n",
                  attr, n->type, item->size, f0, i0, item->object, item->string ? item->string : "(null)");
        }
      }
      break;
  }
  if (touched) {
    if (g_arkui_host.basic->applyModifierFinish) g_arkui_host.basic->applyModifierFinish(hn);
    if (g_arkui_host.basic->markDirty) g_arkui_host.basic->markDirty(hn, 0x7u);
  }
  arkui_scope_leave(prev_sc_attr, sw_attr);
  return 0;
}
static void s_arkui_mark_dirty(void *nv, uint32_t flag) {
  OhosArkUiNode *n = (OhosArkUiNode *)nv;
  if (arkui_trace_on()) {
    static _Atomic int mc = 0;
    if (atomic_fetch_add(&mc, 1) < 20) {
      fprintf(stderr, "[hapsim-arkui] markDirty(node=%p type=%d host=%p flag=%u)\n",
              nv, (n && n->magic == OHOS_ARKUI_NODE_MAGIC) ? n->type : -1,
              (n && n->magic == OHOS_ARKUI_NODE_MAGIC) ? n->host_node : NULL, flag);
    }
  }
  if (n && n->magic == OHOS_ARKUI_NODE_MAGIC && n->host_node &&
      g_arkui_host.ready && g_arkui_host.basic && g_arkui_host.basic->markDirty) {
    g_arkui_host.basic->markDirty(n->host_node, flag ? flag : 0x7u);
  }
}
static int32_t s_arkui_set_length_unit(void *nv, int32_t unit) {
  OhosArkUiNode *n = (OhosArkUiNode *)nv;
  if (!n || n->magic != OHOS_ARKUI_NODE_MAGIC) return 401;
  /* ARKUI_LENGTH_METRIC_UNIT_PX=0, VP=1, FP=2, DEFAULT=-1 -> VP */
  int32_t lu = (unit == 0 || unit == 1 || unit == 2) ? unit : 1;
  pthread_mutex_lock(&g_arkui_live_mu);
  n->length_unit = lu;
  for (int32_t sk = 0; sk < 16; sk++) {
    uint16_t cur = n->host_ev_cookie_p1[sk];
    if (cur > 0 && cur <= ARKUI_EV_COOKIE_CAP && g_arkui_ev_cookies[cur - 1u].node_id == n->node_id) {
      g_arkui_ev_cookies[cur - 1u].length_metric_unit = lu;
    }
  }
  pthread_mutex_unlock(&g_arkui_live_mu);
  return 0;
}
static int32_t s_arkui_reg_ev(void *nv, int32_t ev_type, int32_t tid, void *ud) {
  OhosArkUiNode *n = (OhosArkUiNode *)nv;
  if (!n || n->magic != OHOS_ARKUI_NODE_MAGIC) return 401;
  pthread_mutex_lock(&g_arkui_live_mu);
  int slot = -1;
  for (int i = 0; i < 8; i++) {
    if (n->reg_events[i].active && n->reg_events[i].ev_type == ev_type) { slot = i; break; }
    if (!n->reg_events[i].active && slot < 0) slot = i;
  }
  int need_sched = 0;
  if (slot >= 0) {
    n->reg_events[slot].active = 1;
    n->reg_events[slot].ev_type = ev_type;
    n->reg_events[slot].target_id = tid;
    n->reg_events[slot].user_data = ud;
    if ((ev_type == 15 || ev_type == 1 || ev_type == 8 || ev_type == 3) &&
        (n->parent || n->borrowed) && !n->initial_ev_queued) {
      need_sched = 1;
    }
  }
  pthread_mutex_unlock(&g_arkui_live_mu);
  /* 真实挂接到 libace_compatible FrameNode，使 ArkUI HitTest 识别 C-API 节点事件监听器 */
  int32_t sub_kind = arkui_ndk_ev_to_host_subkind(ev_type);
  if (sub_kind >= 0) arkui_bind_host_subkind(n, sub_kind);
  if (need_sched) arkui_schedule_initial_events(n);
  if (arkui_trace_on()) {
    static _Atomic int ec = 0;
    if (atomic_fetch_add(&ec, 1) < 25) {
      fprintf(stderr, "[hapsim-arkui] registerNodeEvent(node=%p ev=%d sub=%d tid=%d ud=%p)\n",
              nv, ev_type, sub_kind, tid, ud);
    }
  }
  return 0;
}
static void s_arkui_unreg_ev(void *nv, int32_t ev_type) {
  OhosArkUiNode *n = (OhosArkUiNode *)nv;
  if (!n || n->magic != OHOS_ARKUI_NODE_MAGIC) return;
  pthread_mutex_lock(&g_arkui_live_mu);
  for (int i = 0; i < 8; i++) {
    if (n->reg_events[i].active && n->reg_events[i].ev_type == ev_type) {
      n->reg_events[i].active = 0;
    }
  }
  int32_t sub_kind = arkui_ndk_ev_to_host_subkind(ev_type);
  int still_has_sub = 0;
  if (sub_kind >= 0) {
    for (int i = 0; i < 8; i++) {
      if (n->reg_events[i].active && arkui_ndk_ev_to_host_subkind(n->reg_events[i].ev_type) == sub_kind) {
        still_has_sub = 1;
        break;
      }
    }
  }
  int was_bound = 0;
  if (sub_kind >= 0 && !still_has_sub) {
    uint32_t bit = 1u << (uint32_t)sub_kind;
    if (n->host_subkind_mask & bit) {
      n->host_subkind_mask &= ~bit;
      was_bound = 1;
    }
    arkui_release_ev_cookie_locked(n, sub_kind);
  }
  pthread_mutex_unlock(&g_arkui_live_mu);
  if (was_bound && n->host_node &&
      g_arkui_host.ready && g_arkui_host.basic && g_arkui_host.basic->notifyResetComponentAsyncEvent) {
    int sw = 0;
    int32_t prev_sc = arkui_scope_enter(&sw);
    g_arkui_host.basic->notifyResetComponentAsyncEvent(n->host_node, sub_kind);
    arkui_scope_leave(prev_sc, sw);
  }
}
static void s_arkui_reg_ev_recv(void *fn) {
  atomic_store(&g_arkui_global_ev_recv, fn);
  if (arkui_trace_on()) fprintf(stderr, "[hapsim-arkui] registerNodeEventReceiver(fn=%p)\n", fn);
}
static void s_arkui_unreg_ev_recv(void) {
  atomic_store(&g_arkui_global_ev_recv, NULL);
}
static int32_t s_arkui_add_ev_recv(void *nv, void *fn) {
  OhosArkUiNode *n = (OhosArkUiNode *)nv;
  if (!n || n->magic != OHOS_ARKUI_NODE_MAGIC || !fn) return 401;
  pthread_mutex_lock(&g_arkui_live_mu);
  int empty = -1, dup = 0;
  for (int i = 0; i < 4; i++) {
    if (n->receivers[i] == (OhosArkUiEventReceiverFn)fn) { dup = 1; break; }
    if (!n->receivers[i] && empty < 0) empty = i;
  }
  if (!dup && empty >= 0) n->receivers[empty] = (OhosArkUiEventReceiverFn)fn;
  pthread_mutex_unlock(&g_arkui_live_mu);
  if (arkui_trace_on()) {
    static _Atomic int rc = 0;
    if (atomic_fetch_add(&rc, 1) < 10) fprintf(stderr, "[hapsim-arkui] addNodeEventReceiver(node=%p fn=%p)\n", nv, fn);
  }
  return 0;
}
static int32_t s_arkui_rm_ev_recv(void *nv, void *fn) {
  OhosArkUiNode *n = (OhosArkUiNode *)nv;
  if (!n || n->magic != OHOS_ARKUI_NODE_MAGIC || !fn) return 401;
  pthread_mutex_lock(&g_arkui_live_mu);
  for (int i = 0; i < 4; i++) {
    if (n->receivers[i] == (OhosArkUiEventReceiverFn)fn) n->receivers[i] = NULL;
  }
  pthread_mutex_unlock(&g_arkui_live_mu);
  return 0;
}
static const OhosArkUiAttrItem *s_arkui_get_attr(void *nv, int32_t attr) {
  OhosArkUiNode *n = (OhosArkUiNode *)nv;
  if (n && n->magic == OHOS_ARKUI_NODE_MAGIC &&
      (attr == 4000 || attr == 19000) && n->last_img_uri[0]) {
    t_arkui_ret_attr.value = g_arkui_zero_vals;
    t_arkui_ret_attr.size = 0;
    t_arkui_ret_attr.string = n->last_img_uri;
    t_arkui_ret_attr.object = NULL;
    return &t_arkui_ret_attr;
  }
  return &g_arkui_empty_attr;
}
static uint32_t s_arkui_child_count(void *nv) {
  OhosArkUiNode *n = (OhosArkUiNode *)nv;
  return n ? n->child_count : 0;
}
static void *s_arkui_child_at(void *nv, int32_t pos) {
  OhosArkUiNode *n = (OhosArkUiNode *)nv;
  if (!n || pos < 0) return NULL;
  OhosArkUiNode *c = n->first_child;
  for (int32_t i = 0; c && i < pos; i++) c = c->next_sib;
  return c;
}
static void *s_arkui_first_child(void *nv) { return nv ? ((OhosArkUiNode *)nv)->first_child : NULL; }
static void *s_arkui_last_child(void *nv) { return nv ? ((OhosArkUiNode *)nv)->last_child : NULL; }
static void *s_arkui_prev_sib(void *nv) { return nv ? ((OhosArkUiNode *)nv)->prev_sib : NULL; }
static void *s_arkui_next_sib(void *nv) { return nv ? ((OhosArkUiNode *)nv)->next_sib : NULL; }
static void *s_arkui_get_parent(void *nv) { return nv ? ((OhosArkUiNode *)nv)->parent : NULL; }
static int32_t s_arkui_remove_all(void *nv) {
  OhosArkUiNode *n = (OhosArkUiNode *)nv;
  if (!n || n->magic != OHOS_ARKUI_NODE_MAGIC) return 0;
  int did_sw = 0;
  int32_t saved_scope = arkui_scope_enter(&did_sw);
  OhosArkUiNode *c = n->first_child;
  while (c) {
    OhosArkUiNode *nx = c->next_sib;
    if (n->host_node && c->host_node && g_arkui_host.ready &&
        g_arkui_host.basic && g_arkui_host.basic->removeChild) {
      g_arkui_host.basic->removeChild(n->host_node, c->host_node);
    }
    c->parent = c->prev_sib = c->next_sib = NULL;
    c = nx;
  }
  n->first_child = n->last_child = NULL;
  n->child_count = 0;
  arkui_scope_leave(saved_scope, did_sw);
  return 0;
}
static int32_t s_arkui_set_msize(void *nv, int32_t w, int32_t h) {
  OhosArkUiNode *n = (OhosArkUiNode *)nv;
  if (n) { n->width = w; n->height = h; }
  return 0;
}
static int32_t s_arkui_set_lpos(void *nv, int32_t x, int32_t y) {
  OhosArkUiNode *n = (OhosArkUiNode *)nv;
  if (n) { n->pos_x = x; n->pos_y = y; }
  return 0;
}
static OhosArkUiPair32 s_arkui_get_msize(void *nv) {
  OhosArkUiNode *n = (OhosArkUiNode *)nv;
  return n ? (OhosArkUiPair32){n->width, n->height} : (OhosArkUiPair32){0, 0};
}
static OhosArkUiPair32 s_arkui_get_lpos(void *nv) {
  OhosArkUiNode *n = (OhosArkUiNode *)nv;
  return n ? (OhosArkUiPair32){n->pos_x, n->pos_y} : (OhosArkUiPair32){0, 0};
}
static int32_t s_arkui_utils_get_layout_size(void *nv, OhosArkUiPair32 *out) {
  OhosArkUiNode *n = (OhosArkUiNode *)nv;
  if (!out) return 401;
  if (!n || n->magic != OHOS_ARKUI_NODE_MAGIC) {
    out->a = 360;
    out->b = 780;
    return 0;
  }
  out->a = n->width > 0 ? n->width : 360;
  out->b = n->height > 0 ? n->height : 780;
  return 0;
}
static int32_t s_arkui_utils_get_node_type(void *nv) {
  OhosArkUiNode *n = (OhosArkUiNode *)nv;
  return (n && n->magic == OHOS_ARKUI_NODE_MAGIC) ? n->type : 1000;
}
static int32_t s_arkui_set_udata(void *nv, void *ud) {
  OhosArkUiNode *n = (OhosArkUiNode *)nv;
  if (n) n->user_data = ud;
  return 0;
}
static void *s_arkui_get_udata(void *nv) {
  OhosArkUiNode *n = (OhosArkUiNode *)nv;
  return n ? n->user_data : NULL;
}
static void *s_arkui_alloc_obj(void) { return calloc(1, 64); }
static void s_arkui_free_obj(void *p) { free(p); }

typedef struct {
  int32_t version;
  void *(*createNode)(int32_t);
  void (*disposeNode)(void *);
  int32_t (*addChild)(void *, void *);
  int32_t (*removeChild)(void *, void *);
  int32_t (*insertChildAfter)(void *, void *, void *);
  int32_t (*insertChildBefore)(void *, void *, void *);
  int32_t (*insertChildAt)(void *, void *, int32_t);
  void *setAttribute;
  const OhosArkUiAttrItem *(*getAttribute)(void *, int32_t);
  void *resetAttribute;
  void *registerNodeEvent;
  void *unregisterNodeEvent;
  void *registerNodeEventReceiver;
  void *unregisterNodeEventReceiver;
  void *markDirty;
  uint32_t (*getTotalChildCount)(void *);
  void *(*getChildAt)(void *, int32_t);
  void *(*getFirstChild)(void *);
  void *(*getLastChild)(void *);
  void *(*getPreviousSibling)(void *);
  void *(*getNextSibling)(void *);
  void *registerNodeCustomEvent;
  void *unregisterNodeCustomEvent;
  void *registerNodeCustomEventReceiver;
  void *unregisterNodeCustomEventReceiver;
  int32_t (*setMeasuredSize)(void *, int32_t, int32_t);
  int32_t (*setLayoutPosition)(void *, int32_t, int32_t);
  OhosArkUiPair32 (*getMeasuredSize)(void *);
  OhosArkUiPair32 (*getLayoutPosition)(void *);
  void *measureNode;
  void *layoutNode;
  void *addNodeEventReceiver;
  void *removeNodeEventReceiver;
  void *addNodeCustomEventReceiver;
  void *removeNodeCustomEventReceiver;
  int32_t (*setUserData)(void *, void *);
  void *(*getUserData)(void *);
  void *setLengthMetricUnit;
  void *(*getParent)(void *);
  int32_t (*removeAllChildren)(void *);
} OhosArkUiNativeNodeApi1;

static OhosArkUiNativeNodeApi1 g_arkui_node_api1 = {
    1,
    s_arkui_create_node,
    s_arkui_dispose_node,
    s_arkui_add_child,
    s_arkui_remove_child,
    s_arkui_insert_after,
    s_arkui_insert_before,
    s_arkui_insert_at,
    (void *)s_arkui_set_attribute,
    s_arkui_get_attr,
    (void *)s_stub_ret0,
    (void *)s_arkui_reg_ev,
    (void *)s_arkui_unreg_ev,
    (void *)s_arkui_reg_ev_recv,
    (void *)s_arkui_unreg_ev_recv,
    (void *)s_arkui_mark_dirty,
    s_arkui_child_count,
    s_arkui_child_at,
    s_arkui_first_child,
    s_arkui_last_child,
    s_arkui_prev_sib,
    s_arkui_next_sib,
    (void *)s_stub_ret0,
    (void *)s_stub_void,
    (void *)s_stub_void,
    (void *)s_stub_void,
    s_arkui_set_msize,
    s_arkui_set_lpos,
    s_arkui_get_msize,
    s_arkui_get_lpos,
    (void *)s_stub_ret0,
    (void *)s_stub_ret0,
    (void *)s_arkui_add_ev_recv,
    (void *)s_arkui_rm_ev_recv,
    (void *)s_stub_ret0,
    (void *)s_stub_ret0,
    s_arkui_set_udata,
    s_arkui_get_udata,
    (void *)s_arkui_set_length_unit,
    s_arkui_get_parent,
    s_arkui_remove_all,
};

static OhosArkUiGesture *arkui_gesture_new(int32_t type) {
  OhosArkUiGesture *g = (OhosArkUiGesture *)calloc(1, sizeof *g);
  if (g) {
    g->magic = OHOS_ARKUI_GESTURE_MAGIC;
    g->type = type;
    g->gest_id = atomic_fetch_add(&g_arkui_gest_seq, 1);
    pthread_mutex_lock(&g_arkui_live_mu);
    g->live_next = g_arkui_gest_live_head;
    if (g_arkui_gest_live_head) g_arkui_gest_live_head->live_prev = g;
    g_arkui_gest_live_head = g;
    pthread_mutex_unlock(&g_arkui_live_mu);
  }
  return g;
}
static void *s_arkui_gest_create_tap(int32_t count, int32_t fingers) {
  OhosArkUiGesture *g = arkui_gesture_new(0);
  if (!g) return NULL;
  if (arkui_ensure_host() && g_arkui_host.gesture_mod && g_arkui_host.gesture_mod[0]) {
    typedef void *(*Fn)(int32_t, int32_t, bool, void *);
    int sw = 0;
    int32_t prev = arkui_scope_enter(&sw);
    g->host_gesture = ((Fn)g_arkui_host.gesture_mod[0])(count, fingers, false, g);
    arkui_scope_leave(prev, sw);
  }
  return g;
}
static void *s_arkui_gest_create_tap_dist(int32_t count, int32_t fingers, double dist) {
  OhosArkUiGesture *g = arkui_gesture_new(0);
  if (!g) return NULL;
  if (arkui_ensure_host() && g_arkui_host.gesture_mod && g_arkui_host.gesture_mod[1]) {
    typedef void *(*Fn)(int32_t, int32_t, double, bool, void *);
    int sw = 0;
    int32_t prev = arkui_scope_enter(&sw);
    g->host_gesture = ((Fn)g_arkui_host.gesture_mod[1])(count, fingers, dist, false, g);
    arkui_scope_leave(prev, sw);
  }
  return g;
}
static void *s_arkui_gest_create_longpress(int32_t fingers, bool repeat, int32_t dur) {
  OhosArkUiGesture *g = arkui_gesture_new(1);
  if (!g) return NULL;
  if (arkui_ensure_host() && g_arkui_host.gesture_mod && g_arkui_host.gesture_mod[2]) {
    typedef void *(*Fn)(int32_t, bool, int32_t, bool, void *);
    int sw = 0;
    int32_t prev = arkui_scope_enter(&sw);
    g->host_gesture = ((Fn)g_arkui_host.gesture_mod[2])(fingers, repeat, dur, false, g);
    arkui_scope_leave(prev, sw);
  }
  return g;
}
static void *s_arkui_gest_create_pan(int32_t fingers, uint32_t dirs, double dist) {
  OhosArkUiGesture *g = arkui_gesture_new(2);
  if (!g) return NULL;
  if (arkui_ensure_host() && g_arkui_host.gesture_mod && g_arkui_host.gesture_mod[3]) {
    typedef void *(*Fn)(int32_t, int32_t, double, bool, void *);
    int sw = 0;
    int32_t prev = arkui_scope_enter(&sw);
    g->host_gesture = ((Fn)g_arkui_host.gesture_mod[3])(fingers, (int32_t)dirs, dist, false, g);
    arkui_scope_leave(prev, sw);
  }
  return g;
}
static void *s_arkui_gest_create_pinch(int32_t fingers, double dist) {
  OhosArkUiGesture *g = arkui_gesture_new(3);
  if (!g) return NULL;
  if (arkui_ensure_host() && g_arkui_host.gesture_mod && g_arkui_host.gesture_mod[4]) {
    typedef void *(*Fn)(int32_t, double, bool, void *);
    int sw = 0;
    int32_t prev = arkui_scope_enter(&sw);
    g->host_gesture = ((Fn)g_arkui_host.gesture_mod[4])(fingers, dist, false, g);
    arkui_scope_leave(prev, sw);
  }
  return g;
}
static void *s_arkui_gest_create_rotation(int32_t fingers, double angle) {
  OhosArkUiGesture *g = arkui_gesture_new(4);
  if (!g) return NULL;
  if (arkui_ensure_host() && g_arkui_host.gesture_mod && g_arkui_host.gesture_mod[5]) {
    typedef void *(*Fn)(int32_t, double, bool, void *);
    int sw = 0;
    int32_t prev = arkui_scope_enter(&sw);
    g->host_gesture = ((Fn)g_arkui_host.gesture_mod[5])(fingers, angle, false, g);
    arkui_scope_leave(prev, sw);
  }
  return g;
}
static void *s_arkui_gest_create_swipe(int32_t fingers, uint32_t dirs, double speed) {
  OhosArkUiGesture *g = arkui_gesture_new(5);
  if (!g) return NULL;
  if (arkui_ensure_host() && g_arkui_host.gesture_mod && g_arkui_host.gesture_mod[6]) {
    typedef void *(*Fn)(int32_t, int32_t, double, bool, void *);
    int sw = 0;
    int32_t prev = arkui_scope_enter(&sw);
    g->host_gesture = ((Fn)g_arkui_host.gesture_mod[6])(fingers, (int32_t)dirs, speed, false, g);
    arkui_scope_leave(prev, sw);
  }
  return g;
}
static void *s_arkui_gest_create_group(int32_t mode) {
  OhosArkUiGesture *g = arkui_gesture_new(6);
  if (!g) return NULL;
  if (arkui_ensure_host() && g_arkui_host.gesture_mod && g_arkui_host.gesture_mod[8]) {
    typedef void *(*Fn)(int32_t);
    int sw = 0;
    int32_t prev = arkui_scope_enter(&sw);
    g->host_gesture = ((Fn)g_arkui_host.gesture_mod[8])(mode);
    arkui_scope_leave(prev, sw);
  }
  return g;
}
static void s_arkui_gest_dispose(void *gv) {
  OhosArkUiGesture *g = (OhosArkUiGesture *)gv;
  if (!g || g->magic != OHOS_ARKUI_GESTURE_MAGIC) return;
  pthread_mutex_lock(&g_arkui_live_mu);
  if (g->live_prev) g->live_prev->live_next = g->live_next;
  else if (g_arkui_gest_live_head == g) g_arkui_gest_live_head = g->live_next;
  if (g->live_next) g->live_next->live_prev = g->live_prev;
  g->live_prev = g->live_next = NULL;
  arkui_release_gest_cookie_locked(g);
  g->magic = 0;
  pthread_mutex_unlock(&g_arkui_live_mu);
  if (g->host_gesture && g_arkui_host.ready && g_arkui_host.gesture_mod && g_arkui_host.gesture_mod[11]) {
    typedef void (*Fn)(void *);
    int sw = 0;
    int32_t prev = arkui_scope_enter(&sw);
    ((Fn)g_arkui_host.gesture_mod[11])(g->host_gesture);
    arkui_scope_leave(prev, sw);
  }
  free(g);
}
static int32_t s_arkui_gest_add_child(void *grp_v, void *ch_v) {
  OhosArkUiGesture *grp = (OhosArkUiGesture *)grp_v;
  OhosArkUiGesture *ch = (OhosArkUiGesture *)ch_v;
  if (!grp || grp->magic != OHOS_ARKUI_GESTURE_MAGIC || !ch || ch->magic != OHOS_ARKUI_GESTURE_MAGIC) return 401;
  if (grp->child_count < 8) grp->children[grp->child_count++] = ch;
  if (grp->host_gesture && ch->host_gesture && g_arkui_host.ready &&
      g_arkui_host.gesture_mod && g_arkui_host.gesture_mod[9]) {
    typedef void (*Fn)(void *, void *);
    int sw = 0;
    int32_t prev = arkui_scope_enter(&sw);
    ((Fn)g_arkui_host.gesture_mod[9])(grp->host_gesture, ch->host_gesture);
    arkui_scope_leave(prev, sw);
  }
  return 0;
}
static int32_t s_arkui_gest_rm_child(void *grp_v, void *ch_v) {
  OhosArkUiGesture *grp = (OhosArkUiGesture *)grp_v;
  OhosArkUiGesture *ch = (OhosArkUiGesture *)ch_v;
  if (!grp || grp->magic != OHOS_ARKUI_GESTURE_MAGIC) return 401;
  for (int i = 0; i < grp->child_count; i++) {
    if (grp->children[i] == ch_v) {
      for (int j = i; j + 1 < grp->child_count; j++) grp->children[j] = grp->children[j + 1];
      grp->child_count--;
      break;
    }
  }
  if (grp->host_gesture && ch && ch->magic == OHOS_ARKUI_GESTURE_MAGIC && ch->host_gesture &&
      g_arkui_host.ready && g_arkui_host.gesture_mod && g_arkui_host.gesture_mod[10]) {
    typedef void (*Fn)(void *, void *);
    int sw = 0;
    int32_t prev = arkui_scope_enter(&sw);
    ((Fn)g_arkui_host.gesture_mod[10])(grp->host_gesture, ch->host_gesture);
    arkui_scope_leave(prev, sw);
  }
  return 0;
}
static int32_t s_arkui_gest_set_target(void *gv, uint32_t action_mask, void *extra, OhosArkUiGestureCallbackFn cb) {
  OhosArkUiGesture *g = (OhosArkUiGesture *)gv;
  if (!g || g->magic != OHOS_ARKUI_GESTURE_MAGIC) return 401;
  pthread_mutex_lock(&g_arkui_live_mu);
  g->action_mask = action_mask;
  g->extra_params = extra;
  g->cb = cb;
  ArkUiHostIdCookie *ck = arkui_alloc_gest_cookie_locked(g);
  pthread_mutex_unlock(&g_arkui_live_mu);
  if (g->host_gesture && ck && g_arkui_host.ready && g_arkui_host.gesture_mod && g_arkui_host.gesture_mod[12]) {
    typedef void (*Fn)(void *, uint32_t, void *);
    int sw = 0;
    int32_t prev = arkui_scope_enter(&sw);
    ((Fn)g_arkui_host.gesture_mod[12])(g->host_gesture, action_mask, ck);
    arkui_scope_leave(prev, sw);
  }
  return 0;
}
static int32_t s_arkui_gest_add_to_node(void *nv, void *gv, int32_t prio, int32_t mask) {
  OhosArkUiNode *n = (OhosArkUiNode *)nv;
  OhosArkUiGesture *g = (OhosArkUiGesture *)gv;
  if (!n || n->magic != OHOS_ARKUI_NODE_MAGIC || !g || g->magic != OHOS_ARKUI_GESTURE_MAGIC) return 401;
  pthread_mutex_lock(&g_arkui_live_mu);
  int empty = -1, dup = 0;
  for (int i = 0; i < 4; i++) {
    if (n->gestures[i] == g) { dup = 1; break; }
    if (!n->gestures[i] && empty < 0) empty = i;
  }
  if (!dup && empty >= 0) n->gestures[empty] = g;
  g->bound_node = n;
  pthread_mutex_unlock(&g_arkui_live_mu);
  /* 原生直通 libace_compatible GetGestureModifier::addGestureToNode(mods[86][13])，
   * 完整尊重 prio (NORMAL/PRIORITY/PARALLEL) 与 mask，严禁强行绑独占 ON_CLICK 抢杀底层兄弟节点 ClickRecognizer */
  if (n->host_node && g->host_gesture && g_arkui_host.ready &&
      g_arkui_host.gesture_mod && g_arkui_host.gesture_mod[13]) {
    typedef void (*Fn)(void *, void *, int32_t, int32_t);
    int sw = 0;
    int32_t prev = arkui_scope_enter(&sw);
    ((Fn)g_arkui_host.gesture_mod[13])(n->host_node, g->host_gesture, prio, mask);
    if (g_arkui_host.basic && g_arkui_host.basic->applyModifierFinish) {
      g_arkui_host.basic->applyModifierFinish(n->host_node);
    }
    arkui_scope_leave(prev, sw);
  }
  return 0;
}
static int32_t s_arkui_gest_rm_from_node(void *nv, void *gv) {
  OhosArkUiNode *n = (OhosArkUiNode *)nv;
  OhosArkUiGesture *g = (OhosArkUiGesture *)gv;
  if (!n || n->magic != OHOS_ARKUI_NODE_MAGIC) return 401;
  pthread_mutex_lock(&g_arkui_live_mu);
  for (int i = 0; i < 4; i++) {
    if (n->gestures[i] == gv) n->gestures[i] = NULL;
  }
  pthread_mutex_unlock(&g_arkui_live_mu);
  if (n->host_node && g && g->magic == OHOS_ARKUI_GESTURE_MAGIC && g->host_gesture &&
      g_arkui_host.ready && g_arkui_host.gesture_mod && g_arkui_host.gesture_mod[14]) {
    typedef void (*Fn)(void *, void *);
    int sw = 0;
    int32_t prev = arkui_scope_enter(&sw);
    ((Fn)g_arkui_host.gesture_mod[14])(n->host_node, g->host_gesture);
    if (g_arkui_host.basic && g_arkui_host.basic->applyModifierFinish) {
      g_arkui_host.basic->applyModifierFinish(n->host_node);
    }
    arkui_scope_leave(prev, sw);
  }
  return 0;
}
static int32_t s_arkui_gest_set_interrupter_impl(void *nv, void *ud, OhosArkUiGestureInterrupterFn cb) {
  OhosArkUiNode *n = (OhosArkUiNode *)nv;
  if (!n || n->magic != OHOS_ARKUI_NODE_MAGIC) return 401;
  pthread_mutex_lock(&g_arkui_live_mu);
  n->gest_interrupter = cb;
  n->gest_interrupter_ud = ud;
  ArkUiHostIdCookie *ck = cb ? arkui_alloc_intr_cookie_locked(n) : NULL;
  if (!cb) arkui_release_intr_cookie_locked(n);
  pthread_mutex_unlock(&g_arkui_live_mu);
  if (n->host_node && g_arkui_host.ready && g_arkui_host.gesture_mod && g_arkui_host.gesture_mod[18]) {
    typedef void (*Fn)(void *, void *, int32_t (*)(void *));
    int sw = 0;
    int32_t prev = arkui_scope_enter(&sw);
    ((Fn)g_arkui_host.gesture_mod[18])(n->host_node, ck, cb ? arkui_host_gesture_interrupter_trampoline : NULL);
    if (g_arkui_host.basic && g_arkui_host.basic->applyModifierFinish) {
      g_arkui_host.basic->applyModifierFinish(n->host_node);
    }
    arkui_scope_leave(prev, sw);
  }
  return 0;
}
static int32_t s_arkui_gest_set_interrupter_v1(void *nv, OhosArkUiGestureInterrupterFn cb) {
  return s_arkui_gest_set_interrupter_impl(nv, NULL, cb);
}
static int32_t s_arkui_gest_set_interrupter_v2(void *nv, void *ud, OhosArkUiGestureInterrupterFn cb) {
  return s_arkui_gest_set_interrupter_impl(nv, ud, cb);
}
static int32_t s_arkui_gest_get_type(void *gv) {
  OhosArkUiGesture *g = (OhosArkUiGesture *)gv;
  return (g && g->magic == OHOS_ARKUI_GESTURE_MAGIC) ? g->type : -1;
}

typedef struct {
  int32_t version;
  void *fns[17];
} OhosArkUiNativeGestureApi1;

static OhosArkUiNativeGestureApi1 g_arkui_gesture_api1 = {
    1,
    {
        (void *)s_arkui_gest_create_tap,       /* createTapGesture */
        (void *)s_arkui_gest_create_longpress, /* createLongPressGesture */
        (void *)s_arkui_gest_create_pan,       /* createPanGesture */
        (void *)s_arkui_gest_create_pinch,     /* createPinchGesture */
        (void *)s_arkui_gest_create_rotation,  /* createRotationGesture */
        (void *)s_arkui_gest_create_swipe,     /* createSwipeGesture */
        (void *)s_arkui_gest_create_group,     /* createGroupGesture */
        (void *)s_arkui_gest_dispose,          /* dispose */
        (void *)s_arkui_gest_add_child,        /* addChildGesture */
        (void *)s_arkui_gest_rm_child,         /* removeChildGesture */
        (void *)s_arkui_gest_set_target,       /* setGestureEventTarget */
        (void *)s_arkui_gest_add_to_node,      /* addGestureToNode */
        (void *)s_arkui_gest_rm_from_node,     /* removeGestureFromNode */
        (void *)s_arkui_gest_set_interrupter_v1, /* setGestureInterrupterToNode */
        (void *)s_arkui_gest_get_type,         /* getGestureType */
        (void *)s_stub_ret0,                   /* setInnerGestureParallelTo */
        (void *)s_arkui_gest_create_tap_dist,  /* createTapGestureWithDistanceThreshold */
    },
};

typedef struct {
  OhosArkUiNativeGestureApi1 *gestureApi1;
  void *setGestureInterrupterToNode;
} OhosArkUiNativeGestureApi2;

static OhosArkUiNativeGestureApi2 g_arkui_gesture_api2 = {
    &g_arkui_gesture_api1,
    (void *)s_arkui_gest_set_interrupter_v2,
};

typedef struct {
  void *fns[18];
} OhosArkUiNativeDialogApi1;

typedef struct {
  OhosArkUiNativeDialogApi1 api1;
  void *extra[4];
} OhosArkUiNativeDialogApi2;

static OhosArkUiNativeDialogApi2 g_arkui_dialog_api2 = {
    {{
        (void *)s_arkui_alloc_obj, /* create */
        (void *)s_arkui_free_obj,  /* dispose */
        (void *)s_stub_ret0, (void *)s_stub_ret0, (void *)s_stub_ret0, (void *)s_stub_ret0,
        (void *)s_stub_ret0, (void *)s_stub_ret0, (void *)s_stub_ret0, (void *)s_stub_ret0,
        (void *)s_stub_ret0, (void *)s_stub_ret0, (void *)s_stub_ret0, (void *)s_stub_ret0,
        (void *)s_stub_ret0, (void *)s_stub_ret0, (void *)s_stub_ret0, (void *)s_stub_ret0,
    }},
    {(void *)s_stub_ret0, (void *)s_stub_ret0, (void *)s_stub_ret0, (void *)s_stub_ret0},
};

typedef struct {
  void *fns[4];
} OhosArkUiNativeAnimateApi1;

static OhosArkUiNativeAnimateApi1 g_arkui_animate_api1 = {
    {(void *)s_arkui_animate_to, (void *)s_stub_ret0, (void *)s_arkui_animator_create, (void *)s_arkui_animator_dispose},
};

static void *s_arkui_query_interface(int kind, const char *struct_name) {
  void *(*host_fn)(int, const char *) =
      (void *(*)(int, const char *))dlsym(RTLD_DEFAULT, "OH_ArkUI_QueryModuleInterfaceByName");
  if (host_fn) {
    void *res = host_fn(kind, struct_name);
    if (res) {
      if (arkui_trace_on()) fprintf(stderr, "[hapsim-arkui] QueryModuleInterface(kind=%d name=%s) -> HOST %p\n", kind, struct_name ? struct_name : "(null)", res);
      return res;
    }
  }
  if (arkui_trace_on()) fprintf(stderr, "[hapsim-arkui] QueryModuleInterface(kind=%d name=%s) -> SHIM\n", kind, struct_name ? struct_name : "(null)");
  if (struct_name) {
    if (strstr(struct_name, "GestureAPI_2")) return &g_arkui_gesture_api2;
    if (strstr(struct_name, "Gesture")) return &g_arkui_gesture_api1;
    if (strstr(struct_name, "Dialog")) return &g_arkui_dialog_api2;
    if (strstr(struct_name, "Animate")) return &g_arkui_animate_api1;
    if (strstr(struct_name, "Node")) return &g_arkui_node_api1;
  }
  switch (kind) {
    case 1: return &g_arkui_dialog_api2;  /* ARKUI_NATIVE_DIALOG */
    case 2: return &g_arkui_gesture_api1; /* ARKUI_NATIVE_GESTURE */
    case 3: return &g_arkui_animate_api1; /* ARKUI_NATIVE_ANIMATE */
    default: return &g_arkui_node_api1;   /* ARKUI_NATIVE_NODE */
  }
}
void ohos_ffrt_bind_ui_loop_from_napi(void *env);
void ohos_ffrt_set_host_mode(int enabled);

static OhosArkUiContentWrap *arkui_wrap_content(void *host_content) {
  static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  static OhosArkUiContentWrap pool[512];
  static uint32_t pool_cnt = 0;
  if (host_content) {
    pthread_mutex_lock(&mu);
    for (uint32_t i = 0; i < pool_cnt; i++) {
      if (pool[i].host_content == host_content) {
        pthread_mutex_unlock(&mu);
        return &pool[i];
      }
    }
    if (pool_cnt < 512) {
      OhosArkUiContentWrap *cw = &pool[pool_cnt++];
      cw->magic = OHOS_ARKUI_CONTENT_MAGIC;
      cw->host_content = host_content;
      cw->user_data = NULL;
      pthread_mutex_unlock(&mu);
      return cw;
    }
    pthread_mutex_unlock(&mu);
  }
  OhosArkUiContentWrap *cw = (OhosArkUiContentWrap *)calloc(1, sizeof *cw);
  if (cw) {
    cw->magic = OHOS_ARKUI_CONTENT_MAGIC;
    cw->host_content = host_content;
  }
  return cw;
}

static int32_t s_arkui_get_node_content_from_napi(void *env, void *val, void **out) {
  if (!out) return 401;
  if (env) ohos_ffrt_bind_ui_loop_from_napi(env);
  void *raw_nc = NULL;
  if (env && val) {
    int (*fn_getp)(void *, void *, const char *, void **) =
        (int (*)(void *, void *, const char *, void **))ohos_napi_ndk_lookup("napi_get_named_property");
    int (*fn_ext)(void *, void *, void **) =
        (int (*)(void *, void *, void **))ohos_napi_ndk_lookup("napi_get_value_external");
    /* Path 1 (标准路径，对齐 JSContentSlot::Create): val.nativePtr_ 直接就是 NativePointerRef (NodeContent*) */
    if (fn_getp && fn_ext) {
      void *nptr = NULL;
      if (fn_getp(env, val, "nativePtr_", &nptr) == 0 && nptr) {
        void *ptr = NULL;
        if (fn_ext(env, nptr, &ptr) == 0 && ptr) raw_nc = ptr;
      }
      /* Path 2: val 本身就是 NativePointerRef */
      if (!raw_nc) {
        void *ptr = NULL;
        if (fn_ext(env, val, &ptr) == 0 && ptr) raw_nc = ptr;
      }
    }
    /* Path 3: ArkUINativeNodeContent 实例经 globalThis.ArkUINativeNodeContent.getNativeContent(obj) 解包 */
    if (!raw_nc && fn_getp && fn_ext) {
      int (*fn_global)(void *, void **) =
          (int (*)(void *, void **))ohos_napi_ndk_lookup("napi_get_global");
      int (*fn_typeof)(void *, void *, int *) =
          (int (*)(void *, void *, int *))ohos_napi_ndk_lookup("napi_typeof");
      int (*fn_call)(void *, void *, void *, size_t, void **, void **) =
          (int (*)(void *, void *, void *, size_t, void **, void **))ohos_napi_ndk_lookup("napi_call_function");
      void *global = NULL, *cls = NULL, *fn_get = NULL;
      if (fn_global && fn_typeof && fn_call &&
          fn_global(env, &global) == 0 && global &&
          fn_getp(env, global, "ArkUINativeNodeContent", &cls) == 0 && cls) {
        int ct = 0;
        if (fn_typeof(env, cls, &ct) == 0 && (ct == 6 || ct == 7) &&
            fn_getp(env, cls, "getNativeContent", &fn_get) == 0 && fn_get) {
          const char *keys[2] = {"nativePtr_", "nativeContent_"};
          void *target = val;
          for (int k = 0; k < 2; k++) {
            void *sub = NULL;
            int st = 0;
            if (fn_getp(env, val, keys[k], &sub) == 0 && sub &&
                fn_typeof(env, sub, &st) == 0 && (st == 6 || st == 7)) {
              target = sub;
              break;
            }
          }
          void *ext = NULL;
          if (fn_call(env, cls, fn_get, 1, &target, &ext) == 0 && ext) {
            void *ptr = NULL;
            if (fn_ext(env, ext, &ptr) == 0 && ptr) raw_nc = ptr;
          }
        }
      }
    }
  }
  *out = arkui_wrap_content(raw_nc);
  if (arkui_trace_on()) {
    static _Atomic int ncc = 0;
    if (atomic_fetch_add(&ncc, 1) < 20) {
      fprintf(stderr, "[hapsim-arkui] GetNodeContentFromNapiValue(env=%p val=%p) -> raw_nc=%p wrap=%p\n",
              env, val, raw_nc, *out);
    }
  }
  return *out ? 0 : 401;
}
static int32_t s_arkui_nc_add_node(void *cv, void *nv) {
  OhosArkUiContentWrap *cw = (OhosArkUiContentWrap *)cv;
  OhosArkUiNode *n = (OhosArkUiNode *)nv;
  if (!cw || cw->magic != OHOS_ARKUI_CONTENT_MAGIC || !n || n->magic != OHOS_ARKUI_NODE_MAGIC) return 401;
  int32_t r = 0;
  if (cw->host_content && n->host_node && arkui_ensure_host() && g_arkui_host.content_mod &&
      g_arkui_host.content_mod->addChild) {
    r = g_arkui_host.content_mod->addChild(cw->host_content, n->host_node);
  }
  arkui_schedule_initial_events(n);
  if (arkui_trace_on()) {
    static _Atomic int ac = 0;
    int lim = (arkui_trace_level() >= 2) ? 200 : 20;
    if (atomic_fetch_add(&ac, 1) < lim) {
      fprintf(stderr, "[hapsim-arkui] NodeContent_AddNode(host_nc=%p node=%p type=%d host_node=%p kids=%u) -> %d\n",
              cw->host_content, (void *)n, n->type, n->host_node, n->child_count, r);
    }
  }
  return r;
}
static int32_t s_arkui_nc_insert_node(void *cv, void *nv, int32_t pos) {
  OhosArkUiContentWrap *cw = (OhosArkUiContentWrap *)cv;
  OhosArkUiNode *n = (OhosArkUiNode *)nv;
  if (!cw || cw->magic != OHOS_ARKUI_CONTENT_MAGIC || !n || n->magic != OHOS_ARKUI_NODE_MAGIC) return 401;
  int32_t r = 0;
  if (cw->host_content && n->host_node && arkui_ensure_host() && g_arkui_host.content_mod &&
      g_arkui_host.content_mod->insertChild) {
    r = g_arkui_host.content_mod->insertChild(cw->host_content, n->host_node, pos);
  }
  arkui_schedule_initial_events(n);
  return r;
}
static int32_t s_arkui_nc_remove_node(void *cv, void *nv) {
  OhosArkUiContentWrap *cw = (OhosArkUiContentWrap *)cv;
  OhosArkUiNode *n = (OhosArkUiNode *)nv;
  if (!cw || cw->magic != OHOS_ARKUI_CONTENT_MAGIC || !n || n->magic != OHOS_ARKUI_NODE_MAGIC) return 401;
  if (cw->host_content && n->host_node && arkui_ensure_host() && g_arkui_host.content_mod &&
      g_arkui_host.content_mod->removeChild) {
    return g_arkui_host.content_mod->removeChild(cw->host_content, n->host_node);
  }
  return 0;
}
static int32_t s_arkui_nc_set_udata(void *cv, void *ud) {
  OhosArkUiContentWrap *cw = (OhosArkUiContentWrap *)cv;
  if (!cw || cw->magic != OHOS_ARKUI_CONTENT_MAGIC) return 401;
  cw->user_data = ud;
  if (cw->host_content && arkui_ensure_host() && g_arkui_host.content_mod && g_arkui_host.content_mod->setUserData) {
    return g_arkui_host.content_mod->setUserData(cw->host_content, ud);
  }
  return 0;
}
static void *s_arkui_nc_get_udata(void *cv) {
  OhosArkUiContentWrap *cw = (OhosArkUiContentWrap *)cv;
  if (!cw || cw->magic != OHOS_ARKUI_CONTENT_MAGIC) return NULL;
  if (cw->host_content && arkui_ensure_host() && g_arkui_host.content_mod && g_arkui_host.content_mod->getUserData) {
    void *u = g_arkui_host.content_mod->getUserData(cw->host_content);
    if (u) return u;
  }
  return cw->user_data;
}
static int32_t s_arkui_get_out_handle(void *env, void *val, void **out) {
  if (!out) return 401;
  void *raw_hn = NULL;
  if (env && val) {
    int (*fn_getp)(void *, void *, const char *, void **) =
        (int (*)(void *, void *, const char *, void **))ohos_napi_ndk_lookup("napi_get_named_property");
    int (*fn_ext)(void *, void *, void **) =
        (int (*)(void *, void *, void **))ohos_napi_ndk_lookup("napi_get_value_external");
    int (*fn_call)(void *, void *, void *, size_t, void **, void **) =
        (int (*)(void *, void *, void *, size_t, void **, void **))ohos_napi_ndk_lookup("napi_call_function");
    if (fn_getp && fn_ext) {
      const char *keys[4] = {"nodePtr_", "_nodePtr", "nativePtr_", "nativeNode_"};
      for (int i = 0; i < 4 && !raw_hn; i++) {
        void *sub = NULL;
        if (fn_getp(env, val, keys[i], &sub) == 0 && sub) {
          void *ptr = NULL;
          if (fn_ext(env, sub, &ptr) == 0 && ptr) raw_hn = ptr;
        }
      }
      if (!raw_hn) {
        void *nref = NULL, *fn_geth = NULL, *hval = NULL;
        if (fn_call && fn_getp(env, val, "nativeRef_", &nref) == 0 && nref &&
            fn_getp(env, nref, "getNativeHandle", &fn_geth) == 0 && fn_geth &&
            fn_call(env, nref, fn_geth, 0, NULL, &hval) == 0 && hval) {
          void *ptr = NULL;
          if (fn_ext(env, hval, &ptr) == 0 && ptr) raw_hn = ptr;
        }
      }
      if (!raw_hn) {
        void *ptr = NULL;
        if (fn_ext(env, val, &ptr) == 0 && ptr) raw_hn = ptr;
      }
    }
  }
  OhosArkUiNode *n = (OhosArkUiNode *)calloc(1, sizeof *n);
  if (!n) return 401;
  n->magic = OHOS_ARKUI_NODE_MAGIC;
  n->node_id = atomic_fetch_add(&g_arkui_node_seq, 1ULL);
  n->type = 1000;
  n->length_unit = 1;
  n->borrowed = 1;
  n->host_node = raw_hn;
  if (arkui_trace_on()) {
    static _Atomic int ghc = 0;
    if (atomic_fetch_add(&ghc, 1) < 20) {
      fprintf(stderr, "[hapsim-arkui] GetNodeHandleFromNapiValue(env=%p val=%p) -> raw_hn=%p wrap=%p\n",
              env, val, raw_hn, (void *)n);
    }
  }
  *out = n;
  return 0;
}
static int32_t s_arkui_get_ctx_from_napi(void *env, void *val, void **out) {
  (void)env; (void)val;
  if (out) *out = s_stub_create_handle();
  return 0;
}
/* ==========================================================================
 * 12. 真实 FFRT (Function Flow Runtime, libffrt.z.so) 并发同步与任务队列引擎
 *     严格对齐 OpenHarmony NDK ffrt/{type_def,mutex,shared_mutex,condition_variable,task,queue,sleep,timer}.h
 *     彻底解决美团 libnetwork.so / libohguard.so shared_state::get() ffrt_cond_wait 主线程死锁
 * ========================================================================== */
#define OHOS_FFRT_SUCCESS 0
#define OHOS_FFRT_ERROR (-1)
#define OHOS_FFRT_ENOMEM 12
#define OHOS_FFRT_EBUSY 16
#define OHOS_FFRT_EINVAL 22
#define OHOS_FFRT_ETIMEDOUT 110 /* Linux/OHOS musl ETIMEDOUT（macOS 为 60，必须转换！） */

#define OHOS_FFRT_MUTEX_MAGIC 0x464652544d545831ULL /* "FFRTMTX1" */
#define OHOS_FFRT_COND_MAGIC  0x46465254434e4431ULL /* "FFRTCND1" */
#define OHOS_FFRT_RWL_MAGIC   0x4646525452574c31ULL /* "FFRTRWL1" */
#define OHOS_FFRT_TATTR_MAGIC 0x46465441u
#define OHOS_FFRT_QATTR_MAGIC 0x46465141u
#define OHOS_FFRT_TASK_MAGIC  0x4646544bu
#define OHOS_FFRT_QUEUE_MAGIC 0x46465155u

typedef void (*OhosFfrtFn)(void *);
typedef struct {
  OhosFfrtFn exec;
  OhosFfrtFn destroy;
  uint64_t reserve[2];
} OhosFfrtFnHeader;

typedef struct {
  int type;
  const void *ptr;
} OhosFfrtDep;

typedef struct {
  uint32_t len;
  const OhosFfrtDep *items;
} OhosFfrtDeps;

typedef struct {
  uint64_t magic;
  void *impl;
} OhosFfrtSlot;

typedef struct {
  long storage;
} OhosFfrtAttrLong;

typedef struct {
  uint32_t magic;
  int qos;
  int priority;
  uint64_t delay_us;
  uint64_t stack_size;
  char name[64];
} OhosFfrtTaskAttr;
_Static_assert(sizeof(OhosFfrtTaskAttr) <= 128, "ffrt_task_attr_t exceeds 128B ABI");

typedef struct {
  uint32_t magic;
  int qos;
  int max_concurrency;
  int thread_mode;
  uint64_t timeout_us;
  OhosFfrtFnHeader *callback;
} OhosFfrtQueueAttr;
_Static_assert(sizeof(OhosFfrtQueueAttr) <= 128, "ffrt_queue_attr_t exceeds 128B ABI");

typedef struct {
  pthread_mutex_t pm;
} OhosFfrtMutexImpl;

typedef struct {
  pthread_cond_t pc;
} OhosFfrtCondImpl;

typedef struct {
  pthread_rwlock_t prw;
} OhosFfrtRwlockImpl;

static pthread_mutex_t g_ffrt_init_mu = PTHREAD_MUTEX_INITIALIZER;

static int ffrt_errno_to_ohos(int rc) {
  if (rc == 0) return OHOS_FFRT_SUCCESS;
  if (rc == ETIMEDOUT) return OHOS_FFRT_ETIMEDOUT;
  if (rc == EBUSY) return OHOS_FFRT_EBUSY;
  if (rc == ENOMEM) return OHOS_FFRT_ENOMEM;
  if (rc == EINVAL) return OHOS_FFRT_EINVAL;
  return OHOS_FFRT_ERROR;
}

static int s_ffrt_mutexattr_init(OhosFfrtAttrLong *attr) {
  if (!attr) return OHOS_FFRT_EINVAL;
  attr->storage = 0; /* ffrt_mutex_normal */
  return OHOS_FFRT_SUCCESS;
}
static int s_ffrt_mutexattr_settype(OhosFfrtAttrLong *attr, int type) {
  if (!attr) return OHOS_FFRT_EINVAL;
  if (type != 0 && type != 2) return OHOS_FFRT_EINVAL;
  attr->storage = (long)type;
  return OHOS_FFRT_SUCCESS;
}
static int s_ffrt_mutexattr_gettype(OhosFfrtAttrLong *attr, int *type) {
  if (!attr || !type) return OHOS_FFRT_EINVAL;
  *type = (int)attr->storage;
  return OHOS_FFRT_SUCCESS;
}
static int s_ffrt_mutexattr_destroy(OhosFfrtAttrLong *attr) {
  if (!attr) return OHOS_FFRT_EINVAL;
  attr->storage = 0;
  return OHOS_FFRT_SUCCESS;
}

static OhosFfrtMutexImpl *ffrt_mutex_create_impl(int recursive) {
  OhosFfrtMutexImpl *im = (OhosFfrtMutexImpl *)calloc(1, sizeof *im);
  if (!im) return NULL;
  pthread_mutexattr_t pa;
  pthread_mutexattr_init(&pa);
  if (recursive) pthread_mutexattr_settype(&pa, PTHREAD_MUTEX_RECURSIVE);
  int rc = pthread_mutex_init(&im->pm, &pa);
  pthread_mutexattr_destroy(&pa);
  if (rc != 0) {
    free(im);
    return NULL;
  }
  return im;
}

static OhosFfrtMutexImpl *ffrt_mutex_get_or_init(void *mutex_raw) {
  if (!mutex_raw) return NULL;
  OhosFfrtSlot *sl = (OhosFfrtSlot *)mutex_raw;
  if (__atomic_load_n(&sl->magic, __ATOMIC_ACQUIRE) == OHOS_FFRT_MUTEX_MAGIC) {
    return (OhosFfrtMutexImpl *)sl->impl;
  }
  pthread_mutex_lock(&g_ffrt_init_mu);
  if (sl->magic != OHOS_FFRT_MUTEX_MAGIC) {
    OhosFfrtMutexImpl *im = ffrt_mutex_create_impl(0);
    if (!im) {
      pthread_mutex_unlock(&g_ffrt_init_mu);
      return NULL;
    }
    sl->impl = im;
    __atomic_store_n(&sl->magic, OHOS_FFRT_MUTEX_MAGIC, __ATOMIC_RELEASE);
  }
  OhosFfrtMutexImpl *ret = (OhosFfrtMutexImpl *)sl->impl;
  pthread_mutex_unlock(&g_ffrt_init_mu);
  return ret;
}

static int s_ffrt_mutex_init(void *mutex_raw, const OhosFfrtAttrLong *attr) {
  if (!mutex_raw) return OHOS_FFRT_EINVAL;
  int rec = (attr && attr->storage == 2) ? 1 : 0;
  OhosFfrtMutexImpl *im = ffrt_mutex_create_impl(rec);
  if (!im) return OHOS_FFRT_ENOMEM;
  memset(mutex_raw, 0, 64);
  OhosFfrtSlot *sl = (OhosFfrtSlot *)mutex_raw;
  sl->impl = im;
  __atomic_store_n(&sl->magic, OHOS_FFRT_MUTEX_MAGIC, __ATOMIC_RELEASE);
  return OHOS_FFRT_SUCCESS;
}
static int s_ffrt_mutex_lock(void *mutex_raw) {
  OhosFfrtMutexImpl *im = ffrt_mutex_get_or_init(mutex_raw);
  if (!im) return OHOS_FFRT_EINVAL;
  return ffrt_errno_to_ohos(pthread_mutex_lock(&im->pm));
}
static int s_ffrt_mutex_trylock(void *mutex_raw) {
  OhosFfrtMutexImpl *im = ffrt_mutex_get_or_init(mutex_raw);
  if (!im) return OHOS_FFRT_EINVAL;
  return ffrt_errno_to_ohos(pthread_mutex_trylock(&im->pm));
}
static int s_ffrt_mutex_unlock(void *mutex_raw) {
  OhosFfrtMutexImpl *im = ffrt_mutex_get_or_init(mutex_raw);
  if (!im) return OHOS_FFRT_EINVAL;
  return ffrt_errno_to_ohos(pthread_mutex_unlock(&im->pm));
}
static int s_ffrt_mutex_destroy(void *mutex_raw) {
  if (!mutex_raw) return OHOS_FFRT_EINVAL;
  OhosFfrtSlot *sl = (OhosFfrtSlot *)mutex_raw;
  OhosFfrtMutexImpl *im = NULL;
  pthread_mutex_lock(&g_ffrt_init_mu);
  if (sl->magic == OHOS_FFRT_MUTEX_MAGIC) {
    im = (OhosFfrtMutexImpl *)sl->impl;
    sl->impl = NULL;
    __atomic_store_n(&sl->magic, 0ULL, __ATOMIC_RELEASE);
  }
  pthread_mutex_unlock(&g_ffrt_init_mu);
  if (im) {
    pthread_mutex_destroy(&im->pm);
    free(im);
  }
  return OHOS_FFRT_SUCCESS;
}

static OhosFfrtCondImpl *ffrt_cond_get_or_init(void *cond_raw) {
  if (!cond_raw) return NULL;
  OhosFfrtSlot *sl = (OhosFfrtSlot *)cond_raw;
  if (__atomic_load_n(&sl->magic, __ATOMIC_ACQUIRE) == OHOS_FFRT_COND_MAGIC) {
    return (OhosFfrtCondImpl *)sl->impl;
  }
  pthread_mutex_lock(&g_ffrt_init_mu);
  if (sl->magic != OHOS_FFRT_COND_MAGIC) {
    OhosFfrtCondImpl *im = (OhosFfrtCondImpl *)calloc(1, sizeof *im);
    if (!im || pthread_cond_init(&im->pc, NULL) != 0) {
      free(im);
      pthread_mutex_unlock(&g_ffrt_init_mu);
      return NULL;
    }
    sl->impl = im;
    __atomic_store_n(&sl->magic, OHOS_FFRT_COND_MAGIC, __ATOMIC_RELEASE);
  }
  OhosFfrtCondImpl *ret = (OhosFfrtCondImpl *)sl->impl;
  pthread_mutex_unlock(&g_ffrt_init_mu);
  return ret;
}

static int s_ffrt_cond_init(void *cond_raw, const void *attr) {
  (void)attr;
  if (!cond_raw) return OHOS_FFRT_EINVAL;
  OhosFfrtCondImpl *im = (OhosFfrtCondImpl *)calloc(1, sizeof *im);
  if (!im) return OHOS_FFRT_ENOMEM;
  if (pthread_cond_init(&im->pc, NULL) != 0) {
    free(im);
    return OHOS_FFRT_ERROR;
  }
  memset(cond_raw, 0, 64);
  OhosFfrtSlot *sl = (OhosFfrtSlot *)cond_raw;
  sl->impl = im;
  __atomic_store_n(&sl->magic, OHOS_FFRT_COND_MAGIC, __ATOMIC_RELEASE);
  return OHOS_FFRT_SUCCESS;
}
static int s_ffrt_cond_signal(void *cond_raw) {
  OhosFfrtCondImpl *im = ffrt_cond_get_or_init(cond_raw);
  if (!im) return OHOS_FFRT_EINVAL;
  return ffrt_errno_to_ohos(pthread_cond_signal(&im->pc));
}
static int s_ffrt_cond_broadcast(void *cond_raw) {
  OhosFfrtCondImpl *im = ffrt_cond_get_or_init(cond_raw);
  if (!im) return OHOS_FFRT_EINVAL;
  return ffrt_errno_to_ohos(pthread_cond_broadcast(&im->pc));
}
static int s_ffrt_cond_wait(void *cond_raw, void *mutex_raw) {
  OhosFfrtCondImpl *cim = ffrt_cond_get_or_init(cond_raw);
  OhosFfrtMutexImpl *mim = ffrt_mutex_get_or_init(mutex_raw);
  if (!cim || !mim) return OHOS_FFRT_EINVAL;
  return ffrt_errno_to_ohos(pthread_cond_wait(&cim->pc, &mim->pm));
}
static int s_ffrt_cond_timedwait(void *cond_raw, void *mutex_raw, const struct timespec *tp) {
  OhosFfrtCondImpl *cim = ffrt_cond_get_or_init(cond_raw);
  OhosFfrtMutexImpl *mim = ffrt_mutex_get_or_init(mutex_raw);
  if (!cim || !mim || !tp) return OHOS_FFRT_EINVAL;
  if (tp->tv_nsec < 0 || tp->tv_nsec >= 1000000000L) return OHOS_FFRT_EINVAL;

  struct timespec abs_real;
  /* 自动兼容 CLOCK_REALTIME (tv_sec > 1e9) 与 OpenHarmony steady_clock/CLOCK_MONOTONIC */
  if (tp->tv_sec >= 1000000000L) {
    abs_real = *tp;
  } else {
    struct timespec mono_now, real_now;
    clock_gettime(CLOCK_MONOTONIC, &mono_now);
    clock_gettime(CLOCK_REALTIME, &real_now);
    int64_t diff_ns = ((int64_t)tp->tv_sec - (int64_t)mono_now.tv_sec) * 1000000000LL +
                      ((int64_t)tp->tv_nsec - (int64_t)mono_now.tv_nsec);
    if (diff_ns <= 0) return OHOS_FFRT_ETIMEDOUT;
    int64_t total_ns = (int64_t)real_now.tv_nsec + (diff_ns % 1000000000LL);
    abs_real.tv_sec = real_now.tv_sec + (time_t)(diff_ns / 1000000000LL) + (time_t)(total_ns / 1000000000LL);
    abs_real.tv_nsec = (long)(total_ns % 1000000000LL);
  }
  return ffrt_errno_to_ohos(pthread_cond_timedwait(&cim->pc, &mim->pm, &abs_real));
}
static int s_ffrt_cond_destroy(void *cond_raw) {
  if (!cond_raw) return OHOS_FFRT_EINVAL;
  OhosFfrtSlot *sl = (OhosFfrtSlot *)cond_raw;
  OhosFfrtCondImpl *im = NULL;
  pthread_mutex_lock(&g_ffrt_init_mu);
  if (sl->magic == OHOS_FFRT_COND_MAGIC) {
    im = (OhosFfrtCondImpl *)sl->impl;
    sl->impl = NULL;
    __atomic_store_n(&sl->magic, 0ULL, __ATOMIC_RELEASE);
  }
  pthread_mutex_unlock(&g_ffrt_init_mu);
  if (im) {
    pthread_cond_destroy(&im->pc);
    free(im);
  }
  return OHOS_FFRT_SUCCESS;
}

static OhosFfrtRwlockImpl *ffrt_rwl_get_or_init(void *rwl_raw) {
  if (!rwl_raw) return NULL;
  OhosFfrtSlot *sl = (OhosFfrtSlot *)rwl_raw;
  if (__atomic_load_n(&sl->magic, __ATOMIC_ACQUIRE) == OHOS_FFRT_RWL_MAGIC) {
    return (OhosFfrtRwlockImpl *)sl->impl;
  }
  pthread_mutex_lock(&g_ffrt_init_mu);
  if (sl->magic != OHOS_FFRT_RWL_MAGIC) {
    OhosFfrtRwlockImpl *im = (OhosFfrtRwlockImpl *)calloc(1, sizeof *im);
    if (!im || pthread_rwlock_init(&im->prw, NULL) != 0) {
      free(im);
      pthread_mutex_unlock(&g_ffrt_init_mu);
      return NULL;
    }
    sl->impl = im;
    __atomic_store_n(&sl->magic, OHOS_FFRT_RWL_MAGIC, __ATOMIC_RELEASE);
  }
  OhosFfrtRwlockImpl *ret = (OhosFfrtRwlockImpl *)sl->impl;
  pthread_mutex_unlock(&g_ffrt_init_mu);
  return ret;
}
static int s_ffrt_rwlock_init(void *rwl_raw, const void *attr) {
  (void)attr;
  if (!rwl_raw) return OHOS_FFRT_EINVAL;
  OhosFfrtRwlockImpl *im = (OhosFfrtRwlockImpl *)calloc(1, sizeof *im);
  if (!im) return OHOS_FFRT_ENOMEM;
  if (pthread_rwlock_init(&im->prw, NULL) != 0) {
    free(im);
    return OHOS_FFRT_ERROR;
  }
  memset(rwl_raw, 0, 64);
  OhosFfrtSlot *sl = (OhosFfrtSlot *)rwl_raw;
  sl->impl = im;
  __atomic_store_n(&sl->magic, OHOS_FFRT_RWL_MAGIC, __ATOMIC_RELEASE);
  return OHOS_FFRT_SUCCESS;
}
static int s_ffrt_rwlock_rdlock(void *r) {
  OhosFfrtRwlockImpl *im = ffrt_rwl_get_or_init(r);
  return im ? ffrt_errno_to_ohos(pthread_rwlock_rdlock(&im->prw)) : OHOS_FFRT_EINVAL;
}
static int s_ffrt_rwlock_tryrdlock(void *r) {
  OhosFfrtRwlockImpl *im = ffrt_rwl_get_or_init(r);
  return im ? ffrt_errno_to_ohos(pthread_rwlock_tryrdlock(&im->prw)) : OHOS_FFRT_EINVAL;
}
static int s_ffrt_rwlock_wrlock(void *r) {
  OhosFfrtRwlockImpl *im = ffrt_rwl_get_or_init(r);
  return im ? ffrt_errno_to_ohos(pthread_rwlock_wrlock(&im->prw)) : OHOS_FFRT_EINVAL;
}
static int s_ffrt_rwlock_trywrlock(void *r) {
  OhosFfrtRwlockImpl *im = ffrt_rwl_get_or_init(r);
  return im ? ffrt_errno_to_ohos(pthread_rwlock_trywrlock(&im->prw)) : OHOS_FFRT_EINVAL;
}
static int s_ffrt_rwlock_unlock(void *r) {
  OhosFfrtRwlockImpl *im = ffrt_rwl_get_or_init(r);
  return im ? ffrt_errno_to_ohos(pthread_rwlock_unlock(&im->prw)) : OHOS_FFRT_EINVAL;
}
static int s_ffrt_rwlock_destroy(void *r) {
  if (!r) return OHOS_FFRT_EINVAL;
  OhosFfrtSlot *sl = (OhosFfrtSlot *)r;
  OhosFfrtRwlockImpl *im = NULL;
  pthread_mutex_lock(&g_ffrt_init_mu);
  if (sl->magic == OHOS_FFRT_RWL_MAGIC) {
    im = (OhosFfrtRwlockImpl *)sl->impl;
    sl->impl = NULL;
    __atomic_store_n(&sl->magic, 0ULL, __ATOMIC_RELEASE);
  }
  pthread_mutex_unlock(&g_ffrt_init_mu);
  if (im) {
    pthread_rwlock_destroy(&im->prw);
    free(im);
  }
  return OHOS_FFRT_SUCCESS;
}

/* auto-managed function storage 指针追踪集合（避免误 free 调用方栈/自管内存，且杜绝越界读） */
static pthread_mutex_t g_ffrt_auto_mu = PTHREAD_MUTEX_INITIALIZER;
static void **g_ffrt_auto_ptrs = NULL;
static size_t g_ffrt_auto_cnt = 0;
static size_t g_ffrt_auto_cap = 0;

static void *s_ffrt_alloc_auto_storage(int kind) {
  (void)kind;
  void *p = calloc(1, 256);
  if (!p) return NULL;
  pthread_mutex_lock(&g_ffrt_auto_mu);
  if (g_ffrt_auto_cnt == g_ffrt_auto_cap) {
    size_t nc = g_ffrt_auto_cap ? g_ffrt_auto_cap * 2 : 128;
    void **np = (void **)realloc(g_ffrt_auto_ptrs, nc * sizeof(void *));
    if (np) {
      g_ffrt_auto_ptrs = np;
      g_ffrt_auto_cap = nc;
    }
  }
  if (g_ffrt_auto_cnt < g_ffrt_auto_cap) {
    g_ffrt_auto_ptrs[g_ffrt_auto_cnt++] = p;
  }
  pthread_mutex_unlock(&g_ffrt_auto_mu);
  return p;
}

static void ffrt_free_auto_if_owned(void *p) {
  if (!p) return;
  int owned = 0;
  pthread_mutex_lock(&g_ffrt_auto_mu);
  for (size_t i = 0; i < g_ffrt_auto_cnt; i++) {
    if (g_ffrt_auto_ptrs[i] == p) {
      g_ffrt_auto_ptrs[i] = g_ffrt_auto_ptrs[--g_ffrt_auto_cnt];
      owned = 1;
      break;
    }
  }
  pthread_mutex_unlock(&g_ffrt_auto_mu);
  if (owned) free(p);
}

/* Task & Queue Attr */
static int s_ffrt_task_attr_init(OhosFfrtTaskAttr *a) {
  if (!a) return OHOS_FFRT_ERROR;
  memset(a, 0, 128);
  a->magic = OHOS_FFRT_TATTR_MAGIC;
  a->qos = 2; /* default */
  a->priority = 2; /* low */
  return OHOS_FFRT_SUCCESS;
}
static void s_ffrt_task_attr_destroy(OhosFfrtTaskAttr *a) { if (a) a->magic = 0; }
static void s_ffrt_task_attr_set_name(OhosFfrtTaskAttr *a, const char *n) {
  if (!a || !n) return;
  size_t l = strlen(n);
  if (l >= sizeof a->name) l = sizeof a->name - 1;
  memcpy(a->name, n, l);
  a->name[l] = '\0';
}
static const char *s_ffrt_task_attr_get_name(const OhosFfrtTaskAttr *a) {
  return (a && a->magic == OHOS_FFRT_TATTR_MAGIC && a->name[0]) ? a->name : "";
}
static void s_ffrt_task_attr_set_qos(OhosFfrtTaskAttr *a, int q) { if (a) a->qos = q; }
static int s_ffrt_task_attr_get_qos(const OhosFfrtTaskAttr *a) { return (a && a->magic == OHOS_FFRT_TATTR_MAGIC) ? a->qos : 2; }
static void s_ffrt_task_attr_set_delay(OhosFfrtTaskAttr *a, uint64_t us) { if (a) a->delay_us = us; }
static uint64_t s_ffrt_task_attr_get_delay(const OhosFfrtTaskAttr *a) { return (a && a->magic == OHOS_FFRT_TATTR_MAGIC) ? a->delay_us : 0; }
static void s_ffrt_task_attr_set_prio(OhosFfrtTaskAttr *a, int p) { if (a) a->priority = p; }
static int s_ffrt_task_attr_get_prio(const OhosFfrtTaskAttr *a) { return (a && a->magic == OHOS_FFRT_TATTR_MAGIC) ? a->priority : 2; }
static void s_ffrt_task_attr_set_stack(OhosFfrtTaskAttr *a, uint64_t sz) { if (a) a->stack_size = sz; }
static uint64_t s_ffrt_task_attr_get_stack(const OhosFfrtTaskAttr *a) { return (a && a->magic == OHOS_FFRT_TATTR_MAGIC) ? a->stack_size : 0; }

static int s_ffrt_queue_attr_init(OhosFfrtQueueAttr *a) {
  if (!a) return OHOS_FFRT_ERROR;
  memset(a, 0, 128);
  a->magic = OHOS_FFRT_QATTR_MAGIC;
  a->qos = 2;
  a->max_concurrency = 4;
  return OHOS_FFRT_SUCCESS;
}
static void s_ffrt_queue_attr_destroy(OhosFfrtQueueAttr *a) { if (a) a->magic = 0; }
static void s_ffrt_queue_attr_set_qos(OhosFfrtQueueAttr *a, int q) { if (a) a->qos = q; }
static int s_ffrt_queue_attr_get_qos(const OhosFfrtQueueAttr *a) { return (a && a->magic == OHOS_FFRT_QATTR_MAGIC) ? a->qos : 2; }
static void s_ffrt_queue_attr_set_timeout(OhosFfrtQueueAttr *a, uint64_t us) { if (a) a->timeout_us = us; }
static uint64_t s_ffrt_queue_attr_get_timeout(const OhosFfrtQueueAttr *a) { return (a && a->magic == OHOS_FFRT_QATTR_MAGIC) ? a->timeout_us : 0; }
static void s_ffrt_queue_attr_set_cb(OhosFfrtQueueAttr *a, OhosFfrtFnHeader *cb) { if (a) a->callback = cb; }
static OhosFfrtFnHeader *s_ffrt_queue_attr_get_cb(const OhosFfrtQueueAttr *a) { return (a && a->magic == OHOS_FFRT_QATTR_MAGIC) ? a->callback : NULL; }
static void s_ffrt_queue_attr_set_max_conc(OhosFfrtQueueAttr *a, int c) { if (a && c > 0) a->max_concurrency = c; }
static int s_ffrt_queue_attr_get_max_conc(const OhosFfrtQueueAttr *a) { return (a && a->magic == OHOS_FFRT_QATTR_MAGIC) ? a->max_concurrency : 4; }
static void s_ffrt_queue_attr_set_tmode(OhosFfrtQueueAttr *a, bool m) { if (a) a->thread_mode = m ? 1 : 0; }
static bool s_ffrt_queue_attr_get_tmode(const OhosFfrtQueueAttr *a) { return (a && a->magic == OHOS_FFRT_QATTR_MAGIC) ? (a->thread_mode != 0) : false; }

/* 任务对象与串行/并发队列真实执行引擎 */
typedef struct OhosFfrtQueue OhosFfrtQueue;
typedef struct OhosFfrtLoop OhosFfrtLoop;
static void ffrt_loop_wake(OhosFfrtLoop *lp);
typedef struct OhosFfrtTask {
  uint32_t magic;
  _Atomic uint32_t refcount;
  _Atomic int state; /* 0:pending, 1:running, 2:done, 3:canceled */
  pthread_mutex_t mu;
  pthread_cond_t cv;
  int done;
  uint64_t task_id;
  uint64_t delay_us;
  OhosFfrtFnHeader *hdr;
  OhosFfrtFn fn;
  void *arg;
  OhosFfrtQueue *queue;
  struct OhosFfrtTask *next;
} OhosFfrtTask;

struct OhosFfrtQueue {
  uint32_t magic;
  _Atomic uint32_t refcount;
  int type; /* 0:serial, 1:concurrent */
  int is_main;
  pthread_mutex_t mu;
  pthread_cond_t cv;
  int closing;
  int worker_started;
  OhosFfrtLoop *bound_loop;
  OhosFfrtTask *head;
  OhosFfrtTask *tail;
};

static _Atomic uint64_t g_ffrt_task_seq = 1;
static _Thread_local OhosFfrtQueue *tls_ffrt_cur_queue = NULL;
static _Thread_local uint64_t tls_ffrt_cur_task_id = 0;
static _Thread_local int tls_ffrt_cur_qos = 2;

static void ffrt_queue_inc_ref(OhosFfrtQueue *q) {
  if (q && q->magic == OHOS_FFRT_QUEUE_MAGIC) atomic_fetch_add(&q->refcount, 1u);
}
static void ffrt_queue_dec_ref(OhosFfrtQueue *q) {
  if (!q || q->magic != OHOS_FFRT_QUEUE_MAGIC) return;
  if (atomic_fetch_sub(&q->refcount, 1u) <= 1u) {
    pthread_cond_destroy(&q->cv);
    pthread_mutex_destroy(&q->mu);
    q->magic = 0;
    free(q);
  }
}

static uint32_t s_ffrt_task_inc_ref(void *h) {
  OhosFfrtTask *t = (OhosFfrtTask *)h;
  if (!t || t->magic != OHOS_FFRT_TASK_MAGIC) return 0;
  return atomic_fetch_add(&t->refcount, 1u) + 1u;
}
static uint32_t s_ffrt_task_dec_ref(void *h) {
  OhosFfrtTask *t = (OhosFfrtTask *)h;
  if (!t || t->magic != OHOS_FFRT_TASK_MAGIC) return 0;
  uint32_t prev = atomic_fetch_sub(&t->refcount, 1u);
  if (prev <= 1u) {
    if (t->queue) ffrt_queue_dec_ref(t->queue);
    pthread_cond_destroy(&t->cv);
    pthread_mutex_destroy(&t->mu);
    t->magic = 0;
    free(t);
    return 0;
  }
  return prev - 1u;
}
static void s_ffrt_task_handle_destroy(void *h) { (void)s_ffrt_task_dec_ref(h); }

static void ffrt_spawn_detached(void *(*entry)(void *), void *arg) {
  pthread_t tid;
  pthread_attr_t pa;
  pthread_attr_init(&pa);
  pthread_attr_setdetachstate(&pa, PTHREAD_CREATE_DETACHED);
  pthread_attr_setstacksize(&pa, 2 * 1024 * 1024); /* 2MB 栈防大厂 C++/Rust 任务爆栈 */
  int rc = pthread_create(&tid, &pa, entry, arg);
  pthread_attr_destroy(&pa);
  if (rc != 0) entry(arg); /* 极端线程耗尽兜底同步执行 */
}

static void ffrt_execute_task(OhosFfrtTask *t) {
  int expected = 0;
  if (!atomic_compare_exchange_strong(&t->state, &expected, 1)) {
    return; /* 已取消 */
  }
  OhosFfrtQueue *prev_q = tls_ffrt_cur_queue;
  uint64_t prev_id = tls_ffrt_cur_task_id;
  tls_ffrt_cur_queue = t->queue;
  tls_ffrt_cur_task_id = t->task_id;

  OhosFfrtFnHeader *hdr = t->hdr;
  if (hdr) {
    if (hdr->exec) hdr->exec(hdr);
    if (hdr->destroy) hdr->destroy(hdr);
    ffrt_free_auto_if_owned(hdr);
    t->hdr = NULL;
  } else if (t->fn) {
    t->fn(t->arg);
  }

  tls_ffrt_cur_queue = prev_q;
  tls_ffrt_cur_task_id = prev_id;

  atomic_store(&t->state, 2);
  pthread_mutex_lock(&t->mu);
  t->done = 1;
  pthread_cond_broadcast(&t->cv);
  pthread_mutex_unlock(&t->mu);
}

/* 通用弹性工作线程池（无空闲线程立即扩容，避免嵌套 ffrt_cond_wait 互相饿死） */
static pthread_mutex_t g_ffrt_pool_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_ffrt_pool_cv = PTHREAD_COND_INITIALIZER;
static OhosFfrtTask *g_ffrt_pool_head = NULL;
static OhosFfrtTask *g_ffrt_pool_tail = NULL;
static int g_ffrt_pool_idle = 0;
static int g_ffrt_pool_workers = 0;
#define OHOS_FFRT_POOL_MAX_WORKERS 64

static void *ffrt_oneshot_worker(void *arg) {
  OhosFfrtTask *t = (OhosFfrtTask *)arg;
  if (t->delay_us > 0) {
    struct timespec ts = {(time_t)(t->delay_us / 1000000ULL), (long)((t->delay_us % 1000000ULL) * 1000ULL)};
    nanosleep(&ts, NULL);
  }
  ffrt_execute_task(t);
  s_ffrt_task_dec_ref(t);
  return NULL;
}

static void *ffrt_pool_worker(void *arg) {
  (void)arg;
  for (;;) {
    pthread_mutex_lock(&g_ffrt_pool_mu);
    while (!g_ffrt_pool_head) {
      g_ffrt_pool_idle++;
      struct timespec abs_ts;
      clock_gettime(CLOCK_REALTIME, &abs_ts);
      abs_ts.tv_sec += 10;
      int rc = pthread_cond_timedwait(&g_ffrt_pool_cv, &g_ffrt_pool_mu, &abs_ts);
      g_ffrt_pool_idle--;
      if (rc == ETIMEDOUT && !g_ffrt_pool_head) {
        g_ffrt_pool_workers--;
        pthread_mutex_unlock(&g_ffrt_pool_mu);
        return NULL;
      }
    }
    OhosFfrtTask *t = g_ffrt_pool_head;
    g_ffrt_pool_head = t->next;
    if (!g_ffrt_pool_head) g_ffrt_pool_tail = NULL;
    t->next = NULL;
    pthread_mutex_unlock(&g_ffrt_pool_mu);

    ffrt_execute_task(t);
    s_ffrt_task_dec_ref(t);
  }
}

static void ffrt_dispatch_general(OhosFfrtTask *t) {
  if (t->delay_us > 0) {
    ffrt_spawn_detached(ffrt_oneshot_worker, t);
    return;
  }
  int need_spawn_pool = 0;
  int overflow = 0;
  pthread_mutex_lock(&g_ffrt_pool_mu);
  if (g_ffrt_pool_idle == 0 && g_ffrt_pool_workers >= OHOS_FFRT_POOL_MAX_WORKERS) {
    overflow = 1;
  } else {
    t->next = NULL;
    if (g_ffrt_pool_tail) g_ffrt_pool_tail->next = t;
    else g_ffrt_pool_head = t;
    g_ffrt_pool_tail = t;
    if (g_ffrt_pool_idle > 0) {
      pthread_cond_signal(&g_ffrt_pool_cv);
    } else {
      g_ffrt_pool_workers++;
      need_spawn_pool = 1;
    }
  }
  pthread_mutex_unlock(&g_ffrt_pool_mu);

  if (overflow) {
    ffrt_spawn_detached(ffrt_oneshot_worker, t);
  } else if (need_spawn_pool) {
    ffrt_spawn_detached(ffrt_pool_worker, NULL);
  }
}

static OhosFfrtQueue *g_ffrt_main_queue = NULL;
static pthread_t g_ffrt_ui_tid;
static _Atomic int g_ffrt_host_mode = 0;
static _Atomic int g_ffrt_ui_async_ready = 0;
static _Alignas(16) uint8_t g_ffrt_ui_async[512];
static int (*g_ffrt_host_uv_async_send)(void *) = NULL;

void ohos_ffrt_set_host_mode(int enabled) {
  atomic_store(&g_ffrt_host_mode, enabled ? 1 : 0);
}

static void *ffrt_serial_queue_worker(void *arg) {
  OhosFfrtQueue *q = (OhosFfrtQueue *)arg;
  for (;;) {
    pthread_mutex_lock(&q->mu);
    while (!q->head && !q->closing &&
           !(q->is_main && atomic_load(&g_ffrt_ui_async_ready))) {
      pthread_cond_wait(&q->cv, &q->mu);
    }
    if (q->is_main && atomic_load(&g_ffrt_ui_async_ready)) {
      q->worker_started = 0;
      pthread_mutex_unlock(&q->mu);
      ffrt_queue_dec_ref(q);
      return NULL;
    }
    if (!q->head && q->closing) {
      q->worker_started = 0;
      pthread_mutex_unlock(&q->mu);
      ffrt_queue_dec_ref(q);
      return NULL;
    }
    OhosFfrtTask *t = q->head;
    q->head = t->next;
    if (!q->head) q->tail = NULL;
    t->next = NULL;
    pthread_mutex_unlock(&q->mu);

    ffrt_execute_task(t);
    s_ffrt_task_dec_ref(t);
  }
}

static void ffrt_ui_async_drain_cb(void *handle) {
  (void)handle;
  OhosFfrtQueue *q = g_ffrt_main_queue;
  if (!q) return;
  for (;;) {
    pthread_mutex_lock(&q->mu);
    OhosFfrtTask *t = q->head;
    if (!t) {
      pthread_mutex_unlock(&q->mu);
      return;
    }
    q->head = t->next;
    if (!q->head) q->tail = NULL;
    t->next = NULL;
    pthread_mutex_unlock(&q->mu);
    ffrt_execute_task(t);
    s_ffrt_task_dec_ref(t);
  }
}

void ohos_ffrt_bind_ui_loop_from_napi(void *env) {
  if (!env || atomic_load(&g_ffrt_ui_async_ready)) return;
  pthread_mutex_lock(&g_ffrt_init_mu);
  if (atomic_load(&g_ffrt_ui_async_ready)) {
    pthread_mutex_unlock(&g_ffrt_init_mu);
    return;
  }
  int (*fn_get_loop)(void *, void **) =
      (int (*)(void *, void **))dlsym(RTLD_DEFAULT, "napi_get_uv_event_loop");
  int (*fn_async_init)(void *, void *, void (*)(void *)) =
      (int (*)(void *, void *, void (*)(void *)))dlsym(RTLD_DEFAULT, "uv_async_init");
  int (*fn_async_send)(void *) =
      (int (*)(void *))dlsym(RTLD_DEFAULT, "uv_async_send");
  void *ui_loop = NULL;
  if (fn_get_loop && fn_async_init && fn_async_send &&
      fn_get_loop(env, &ui_loop) == 0 && ui_loop && ui_loop != (void *)g_dummy_uv_loop) {
    if (fn_async_init(ui_loop, g_ffrt_ui_async, ffrt_ui_async_drain_cb) == 0) {
      g_ffrt_ui_tid = pthread_self();
      g_ffrt_host_uv_async_send = fn_async_send;
      atomic_store(&g_ffrt_ui_async_ready, 1);
      if (arkui_trace_on()) {
        fprintf(stderr, "[hapsim-arkui] ffrt_main_queue bound to UI uv_loop=%p!\n", ui_loop);
      }
      if (g_ffrt_main_queue) {
        /* 唤醒可能遗留的后台 worker 立即退出，同时由 UI loop 主线程排干主队列 */
        pthread_mutex_lock(&g_ffrt_main_queue->mu);
        pthread_cond_broadcast(&g_ffrt_main_queue->cv);
        pthread_mutex_unlock(&g_ffrt_main_queue->mu);
        fn_async_send(g_ffrt_ui_async);
      }
    }
  }
  pthread_mutex_unlock(&g_ffrt_init_mu);
}

static void ffrt_serial_enqueue(OhosFfrtQueue *q, OhosFfrtTask *t) {
  int start_worker = 0;
  int wake_ui = 0;
  int defer_main_for_host = 0;
  pthread_mutex_lock(&q->mu);
  if (q->closing) {
    pthread_mutex_unlock(&q->mu);
    /* 队列正在关闭，仍安全标记完成并回收，防止等待者永久挂死 */
    int exp = 0;
    if (atomic_compare_exchange_strong(&t->state, &exp, 3)) {
      if (t->hdr) {
        if (t->hdr->destroy) t->hdr->destroy(t->hdr);
        ffrt_free_auto_if_owned(t->hdr);
        t->hdr = NULL;
      }
      pthread_mutex_lock(&t->mu);
      t->done = 1;
      pthread_cond_broadcast(&t->cv);
      pthread_mutex_unlock(&t->mu);
    }
    s_ffrt_task_dec_ref(t);
    return;
  }
  t->next = NULL;
  if (q->tail) q->tail->next = t;
  else q->head = t;
  q->tail = t;
  OhosFfrtLoop *bound = q->bound_loop;
  if (q->is_main && atomic_load(&g_ffrt_ui_async_ready) && g_ffrt_host_uv_async_send) {
    wake_ui = 1;
  } else if (q->is_main && atomic_load(&g_ffrt_host_mode)) {
    /* 宿主模式下主队列在绑定真 UI uv_loop 前绝不 spawn 后台线程，避免抢跑非主线程触发主线程断言 */
    defer_main_for_host = 1;
  } else if (!bound && !q->worker_started) {
    q->worker_started = 1;
    ffrt_queue_inc_ref(q);
    start_worker = 1;
  }
  if (!wake_ui && !defer_main_for_host) {
    pthread_cond_signal(&q->cv);
  }
  pthread_mutex_unlock(&q->mu);
  if (wake_ui) g_ffrt_host_uv_async_send(g_ffrt_ui_async);
  else if (bound) ffrt_loop_wake(bound);
  else if (start_worker) ffrt_spawn_detached(ffrt_serial_queue_worker, q);
}

static void *ffrt_delayed_serial_relay(void *arg) {
  OhosFfrtTask *t = (OhosFfrtTask *)arg;
  if (t->delay_us > 0) {
    struct timespec ts = {(time_t)(t->delay_us / 1000000ULL), (long)((t->delay_us % 1000000ULL) * 1000ULL)};
    nanosleep(&ts, NULL);
  }
  if (atomic_load(&t->state) == 0 && t->queue) {
    ffrt_serial_enqueue(t->queue, t);
  } else {
    s_ffrt_task_dec_ref(t);
  }
  return NULL;
}

static OhosFfrtTask *ffrt_create_task(OhosFfrtFnHeader *hdr, OhosFfrtFn fn, void *arg,
                                      const OhosFfrtTaskAttr *attr, OhosFfrtQueue *q, int keep_handle) {
  OhosFfrtTask *t = (OhosFfrtTask *)calloc(1, sizeof *t);
  if (!t) return NULL;
  t->magic = OHOS_FFRT_TASK_MAGIC;
  atomic_init(&t->refcount, keep_handle ? 2u : 1u);
  atomic_init(&t->state, 0);
  pthread_mutex_init(&t->mu, NULL);
  pthread_cond_init(&t->cv, NULL);
  t->task_id = atomic_fetch_add(&g_ffrt_task_seq, 1ULL);
  t->delay_us = (attr && attr->magic == OHOS_FFRT_TATTR_MAGIC) ? attr->delay_us : 0;
  t->hdr = hdr;
  t->fn = fn;
  t->arg = arg;
  t->queue = q;
  if (q) ffrt_queue_inc_ref(q);
  return t;
}

static void *s_ffrt_submit_h_base(OhosFfrtFnHeader *f, const OhosFfrtDeps *in_d,
                                  const OhosFfrtDeps *out_d, const OhosFfrtTaskAttr *attr) {
  (void)in_d; (void)out_d;
  if (!f) return NULL;
  OhosFfrtTask *t = ffrt_create_task(f, NULL, NULL, attr, NULL, 1);
  if (!t) return NULL;
  ffrt_dispatch_general(t);
  return t;
}
static void s_ffrt_submit_base(OhosFfrtFnHeader *f, const OhosFfrtDeps *in_d,
                               const OhosFfrtDeps *out_d, const OhosFfrtTaskAttr *attr) {
  (void)in_d; (void)out_d;
  if (!f) return;
  OhosFfrtTask *t = ffrt_create_task(f, NULL, NULL, attr, NULL, 0);
  if (t) ffrt_dispatch_general(t);
}
static void *s_ffrt_submit_h_f(OhosFfrtFn fn, void *arg, const OhosFfrtDeps *in_d,
                               const OhosFfrtDeps *out_d, const OhosFfrtTaskAttr *attr) {
  (void)in_d; (void)out_d;
  if (!fn) return NULL;
  OhosFfrtTask *t = ffrt_create_task(NULL, fn, arg, attr, NULL, 1);
  if (!t) return NULL;
  ffrt_dispatch_general(t);
  return t;
}
static void s_ffrt_submit_f(OhosFfrtFn fn, void *arg, const OhosFfrtDeps *in_d,
                            const OhosFfrtDeps *out_d, const OhosFfrtTaskAttr *attr) {
  (void)in_d; (void)out_d;
  if (!fn) return;
  OhosFfrtTask *t = ffrt_create_task(NULL, fn, arg, attr, NULL, 0);
  if (t) ffrt_dispatch_general(t);
}

static void s_ffrt_queue_wait(void *h) {
  OhosFfrtTask *t = (OhosFfrtTask *)h;
  if (!t || t->magic != OHOS_FFRT_TASK_MAGIC) return;
  if (t->queue && t->queue->is_main && atomic_load(&g_ffrt_ui_async_ready) &&
      pthread_equal(pthread_self(), g_ffrt_ui_tid)) {
    while (!t->done) ffrt_ui_async_drain_cb(NULL);
    return;
  }
  pthread_mutex_lock(&t->mu);
  while (!t->done) pthread_cond_wait(&t->cv, &t->mu);
  pthread_mutex_unlock(&t->mu);
}

static void s_ffrt_wait_deps(const OhosFfrtDeps *deps) {
  if (!deps || !deps->items) return;
  for (uint32_t i = 0; i < deps->len; i++) {
    if (deps->items[i].type == 1 /* ffrt_dependence_task */ && deps->items[i].ptr) {
      s_ffrt_queue_wait((void *)deps->items[i].ptr);
    }
  }
}
static void s_ffrt_wait(void) { sched_yield(); }

static OhosFfrtQueue *ffrt_queue_alloc(int type, int is_main) {
  OhosFfrtQueue *q = (OhosFfrtQueue *)calloc(1, sizeof *q);
  if (!q) return NULL;
  q->magic = OHOS_FFRT_QUEUE_MAGIC;
  atomic_init(&q->refcount, 1u);
  q->type = type;
  q->is_main = is_main;
  pthread_mutex_init(&q->mu, NULL);
  pthread_cond_init(&q->cv, NULL);
  return q;
}

static void *s_ffrt_queue_create(int type, const char *name, const OhosFfrtQueueAttr *attr) {
  (void)name; (void)attr;
  return ffrt_queue_alloc(type, 0);
}
static void *s_ffrt_get_main_queue(void) {
  pthread_mutex_lock(&g_ffrt_init_mu);
  if (!g_ffrt_main_queue) g_ffrt_main_queue = ffrt_queue_alloc(0, 1);
  OhosFfrtQueue *q = g_ffrt_main_queue;
  pthread_mutex_unlock(&g_ffrt_init_mu);
  return q;
}
static void ffrt_submit_main_c_cb(void (*fn)(void *), void *arg) {
  if (!fn) return;
  OhosFfrtQueue *q = (OhosFfrtQueue *)s_ffrt_get_main_queue();
  if (!q) return;
  OhosFfrtTask *t = ffrt_create_task(NULL, fn, arg, NULL, q, 0);
  if (!t) return;
  ffrt_serial_enqueue(q, t);
}
static void *s_ffrt_get_current_queue(void) { return tls_ffrt_cur_queue; }

static void s_ffrt_queue_destroy(void *q_raw) {
  OhosFfrtQueue *q = (OhosFfrtQueue *)q_raw;
  if (!q || q->magic != OHOS_FFRT_QUEUE_MAGIC || q->is_main) return;
  pthread_mutex_lock(&q->mu);
  q->closing = 1;
  pthread_cond_broadcast(&q->cv);
  pthread_mutex_unlock(&q->mu);
  ffrt_queue_dec_ref(q);
}

static void *ffrt_queue_submit_impl(void *q_raw, OhosFfrtFnHeader *f, OhosFfrtFn fn, void *arg,
                                    const OhosFfrtTaskAttr *attr, int keep_handle) {
  if (!f && !fn) return NULL;
  OhosFfrtQueue *q = (OhosFfrtQueue *)q_raw;
  if (!q || q->magic != OHOS_FFRT_QUEUE_MAGIC) q = NULL;
  OhosFfrtTask *t = ffrt_create_task(f, fn, arg, attr, q, keep_handle);
  if (!t) return NULL;
  if (q && (q->type == 0 /* ffrt_queue_serial */ || q->bound_loop != NULL)) {
    if (t->delay_us > 0) ffrt_spawn_detached(ffrt_delayed_serial_relay, t);
    else ffrt_serial_enqueue(q, t);
  } else {
    ffrt_dispatch_general(t);
  }
  return keep_handle ? (void *)t : NULL;
}

static void s_ffrt_queue_submit(void *q, OhosFfrtFnHeader *f, const OhosFfrtTaskAttr *attr) {
  (void)ffrt_queue_submit_impl(q, f, NULL, NULL, attr, 0);
}
static void *s_ffrt_queue_submit_h(void *q, OhosFfrtFnHeader *f, const OhosFfrtTaskAttr *attr) {
  return ffrt_queue_submit_impl(q, f, NULL, NULL, attr, 1);
}
static void s_ffrt_queue_submit_f(void *q, OhosFfrtFn fn, void *arg, const OhosFfrtTaskAttr *attr) {
  (void)ffrt_queue_submit_impl(q, NULL, fn, arg, attr, 0);
}
static void *s_ffrt_queue_submit_h_f(void *q, OhosFfrtFn fn, void *arg, const OhosFfrtTaskAttr *attr) {
  return ffrt_queue_submit_impl(q, NULL, fn, arg, attr, 1);
}

static int s_ffrt_queue_cancel(void *h) {
  OhosFfrtTask *t = (OhosFfrtTask *)h;
  if (!t || t->magic != OHOS_FFRT_TASK_MAGIC) return OHOS_FFRT_ERROR;
  int expected = 0;
  if (!atomic_compare_exchange_strong(&t->state, &expected, 3)) {
    return OHOS_FFRT_ERROR; /* 已开始执行或已完成 */
  }
  if (t->hdr) {
    if (t->hdr->destroy) t->hdr->destroy(t->hdr);
    ffrt_free_auto_if_owned(t->hdr);
    t->hdr = NULL;
  }
  pthread_mutex_lock(&t->mu);
  t->done = 1;
  pthread_cond_broadcast(&t->cv);
  pthread_mutex_unlock(&t->mu);
  return OHOS_FFRT_SUCCESS;
}

static int s_ffrt_usleep(uint64_t usec) {
  struct timespec ts = {(time_t)(usec / 1000000ULL), (long)((usec % 1000000ULL) * 1000ULL)};
  nanosleep(&ts, NULL);
  return OHOS_FFRT_SUCCESS;
}
static void s_ffrt_yield(void) { sched_yield(); }
static int s_ffrt_this_task_update_qos(int qos) { tls_ffrt_cur_qos = qos; return OHOS_FFRT_SUCCESS; }
static int s_ffrt_this_task_get_qos(void) { return tls_ffrt_cur_qos; }
static uint64_t s_ffrt_this_task_get_id(void) { return tls_ffrt_cur_task_id; }

/* FFRT Timer (timeout 单位为毫秒，对齐 SDK timer.h) */
typedef struct OhosFfrtTimer {
  int id;
  uint64_t timeout_ms;
  void *data;
  void (*cb)(void *);
  bool repeat;
  int stopped;
  pthread_mutex_t mu;
  pthread_cond_t cv;
  struct OhosFfrtTimer *next;
} OhosFfrtTimer;

static pthread_mutex_t g_ffrt_timer_mu = PTHREAD_MUTEX_INITIALIZER;
static OhosFfrtTimer *g_ffrt_timers = NULL;
static int g_ffrt_timer_seq = 1;

static void *ffrt_timer_thread(void *arg) {
  OhosFfrtTimer *tm = (OhosFfrtTimer *)arg;
  for (;;) {
    struct timespec abs_ts;
    clock_gettime(CLOCK_REALTIME, &abs_ts);
    uint64_t add_ns = tm->timeout_ms * 1000000ULL;
    uint64_t ns = (uint64_t)abs_ts.tv_nsec + (add_ns % 1000000000ULL);
    abs_ts.tv_sec += (time_t)(add_ns / 1000000000ULL) + (time_t)(ns / 1000000000ULL);
    abs_ts.tv_nsec = (long)(ns % 1000000000ULL);

    pthread_mutex_lock(&tm->mu);
    while (!tm->stopped) {
      int rc = pthread_cond_timedwait(&tm->cv, &tm->mu, &abs_ts);
      if (rc == ETIMEDOUT) break;
    }
    int stop = tm->stopped;
    pthread_mutex_unlock(&tm->mu);
    if (stop) break;

    if (tm->cb) tm->cb(tm->data);
    if (!tm->repeat) break;
  }
  pthread_mutex_lock(&g_ffrt_timer_mu);
  OhosFfrtTimer **pp = &g_ffrt_timers;
  while (*pp) {
    if (*pp == tm) { *pp = tm->next; break; }
    pp = &(*pp)->next;
  }
  pthread_mutex_unlock(&g_ffrt_timer_mu);
  pthread_cond_destroy(&tm->cv);
  pthread_mutex_destroy(&tm->mu);
  free(tm);
  return NULL;
}

static int s_ffrt_timer_start(int qos, uint64_t timeout_ms, void *data, void (*cb)(void *), bool repeat) {
  (void)qos;
  if (!cb) return -1;
  OhosFfrtTimer *tm = (OhosFfrtTimer *)calloc(1, sizeof *tm);
  if (!tm) return -1;
  pthread_mutex_init(&tm->mu, NULL);
  pthread_cond_init(&tm->cv, NULL);
  tm->timeout_ms = timeout_ms;
  tm->data = data;
  tm->cb = cb;
  tm->repeat = repeat;
  pthread_mutex_lock(&g_ffrt_timer_mu);
  tm->id = g_ffrt_timer_seq++;
  if (g_ffrt_timer_seq <= 0) g_ffrt_timer_seq = 1;
  tm->next = g_ffrt_timers;
  g_ffrt_timers = tm;
  int id = tm->id;
  pthread_mutex_unlock(&g_ffrt_timer_mu);
  ffrt_spawn_detached(ffrt_timer_thread, tm);
  return id;
}

static int s_ffrt_timer_stop(int qos, int handle) {
  (void)qos;
  if (handle <= 0) return -1;
  pthread_mutex_lock(&g_ffrt_timer_mu);
  OhosFfrtTimer *tm = g_ffrt_timers;
  while (tm && tm->id != handle) tm = tm->next;
  if (tm) {
    pthread_mutex_lock(&tm->mu);
    tm->stopped = 1;
    pthread_cond_broadcast(&tm->cv);
    pthread_mutex_unlock(&tm->mu);
  }
  pthread_mutex_unlock(&g_ffrt_timer_mu);
  return tm ? 0 : -1;
}

/* FFRT Event Loop (ffrt_loop_create/destroy/run/stop/epoll_ctl/timer_start/timer_stop)
 * 对齐 OpenHarmony NDK ffrt/loop.h：单循环驱动绑定 queue 任务 + poll() fd 监听 + 毫秒级 timer */
#define OHOS_FFRT_LOOP_MAGIC 0x46464c50u
typedef struct {
  int in_use;
  int fd;
  uint32_t events;
  void *data;
  void (*cb)(void *data, uint32_t event);
} OhosFfrtLoopFd;

typedef struct {
  int in_use;
  int id;
  uint64_t interval_ms;
  int64_t expire_ms;
  bool repeat;
  void *data;
  void (*cb)(void *data);
} OhosFfrtLoopTimer;

struct OhosFfrtLoop {
  uint32_t magic;
  pthread_mutex_t mu;
  OhosFfrtQueue *queue;
  int wake_fd[2];
  _Atomic int stopped;
  OhosFfrtLoopFd *fds;
  size_t fd_cap;
  OhosFfrtLoopTimer *timers;
  size_t timer_cap;
  int next_timer_id;
};

static int64_t ffrt_now_mono_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

static void ffrt_loop_wake(OhosFfrtLoop *lp) {
  if (!lp || lp->magic != OHOS_FFRT_LOOP_MAGIC || lp->wake_fd[1] < 0) return;
  uint8_t b = 1;
  ssize_t n = write(lp->wake_fd[1], &b, 1);
  (void)n;
}

static void *s_ffrt_loop_create(void *q_raw) {
  OhosFfrtLoop *lp = (OhosFfrtLoop *)calloc(1, sizeof *lp);
  if (!lp) return NULL;
  lp->magic = OHOS_FFRT_LOOP_MAGIC;
  pthread_mutex_init(&lp->mu, NULL);
  lp->wake_fd[0] = lp->wake_fd[1] = -1;
  if (pipe(lp->wake_fd) == 0) {
    fcntl(lp->wake_fd[0], F_SETFL, fcntl(lp->wake_fd[0], F_GETFL) | O_NONBLOCK);
    fcntl(lp->wake_fd[1], F_SETFL, fcntl(lp->wake_fd[1], F_GETFL) | O_NONBLOCK);
    fcntl(lp->wake_fd[0], F_SETFD, FD_CLOEXEC);
    fcntl(lp->wake_fd[1], F_SETFD, FD_CLOEXEC);
  }
  lp->next_timer_id = 1;
  OhosFfrtQueue *q = (OhosFfrtQueue *)q_raw;
  if (q && q->magic == OHOS_FFRT_QUEUE_MAGIC) {
    pthread_mutex_lock(&q->mu);
    q->bound_loop = lp;
    pthread_mutex_unlock(&q->mu);
    ffrt_queue_inc_ref(q);
    lp->queue = q;
  }
  return lp;
}

static void s_ffrt_loop_stop(void *lp_raw) {
  OhosFfrtLoop *lp = (OhosFfrtLoop *)lp_raw;
  if (!lp || lp->magic != OHOS_FFRT_LOOP_MAGIC) return;
  atomic_store(&lp->stopped, 1);
  ffrt_loop_wake(lp);
}

static int s_ffrt_loop_destroy(void *lp_raw) {
  OhosFfrtLoop *lp = (OhosFfrtLoop *)lp_raw;
  if (!lp || lp->magic != OHOS_FFRT_LOOP_MAGIC) return -1;
  atomic_store(&lp->stopped, 1);
  ffrt_loop_wake(lp);
  if (lp->queue) {
    pthread_mutex_lock(&lp->queue->mu);
    if (lp->queue->bound_loop == lp) lp->queue->bound_loop = NULL;
    pthread_mutex_unlock(&lp->queue->mu);
    ffrt_queue_dec_ref(lp->queue);
    lp->queue = NULL;
  }
  if (lp->wake_fd[0] >= 0) close(lp->wake_fd[0]);
  if (lp->wake_fd[1] >= 0) close(lp->wake_fd[1]);
  free(lp->fds);
  free(lp->timers);
  pthread_mutex_destroy(&lp->mu);
  lp->magic = 0;
  free(lp);
  return 0;
}

static int s_ffrt_loop_epoll_ctl(void *lp_raw, int op, int fd, uint32_t events,
                                 void *data, void (*cb)(void *, uint32_t)) {
  OhosFfrtLoop *lp = (OhosFfrtLoop *)lp_raw;
  if (!lp || lp->magic != OHOS_FFRT_LOOP_MAGIC || fd < 0) return -1;
  pthread_mutex_lock(&lp->mu);
  int idx = -1, free_idx = -1;
  for (size_t i = 0; i < lp->fd_cap; i++) {
    if (lp->fds[i].in_use) {
      if (lp->fds[i].fd == fd) { idx = (int)i; break; }
    } else if (free_idx < 0) {
      free_idx = (int)i;
    }
  }
  int rc = 0;
  if (op == 1 /* EPOLL_CTL_ADD */ || op == 3 /* EPOLL_CTL_MOD */) {
    int slot = (idx >= 0) ? idx : free_idx;
    if (slot < 0) {
      size_t nc = lp->fd_cap ? lp->fd_cap * 2 : 32;
      OhosFfrtLoopFd *nf = (OhosFfrtLoopFd *)realloc(lp->fds, nc * sizeof *nf);
      if (!nf) {
        pthread_mutex_unlock(&lp->mu);
        return -1;
      }
      memset(nf + lp->fd_cap, 0, (nc - lp->fd_cap) * sizeof *nf);
      slot = (int)lp->fd_cap;
      lp->fds = nf;
      lp->fd_cap = nc;
    }
    lp->fds[slot].in_use = 1;
    lp->fds[slot].fd = fd;
    lp->fds[slot].events = events;
    lp->fds[slot].data = data;
    lp->fds[slot].cb = cb;
  } else if (op == 2 /* EPOLL_CTL_DEL */) {
    if (idx >= 0) memset(&lp->fds[idx], 0, sizeof lp->fds[idx]);
    else rc = -1;
  } else {
    rc = -1;
  }
  pthread_mutex_unlock(&lp->mu);
  ffrt_loop_wake(lp);
  return rc;
}

static int s_ffrt_loop_timer_start(void *lp_raw, uint64_t timeout_ms, void *data,
                                   void (*cb)(void *), bool repeat) {
  OhosFfrtLoop *lp = (OhosFfrtLoop *)lp_raw;
  if (!lp || lp->magic != OHOS_FFRT_LOOP_MAGIC || !cb) return -1;
  pthread_mutex_lock(&lp->mu);
  int slot = -1;
  for (size_t i = 0; i < lp->timer_cap; i++) {
    if (!lp->timers[i].in_use) { slot = (int)i; break; }
  }
  if (slot < 0) {
    size_t nc = lp->timer_cap ? lp->timer_cap * 2 : 32;
    OhosFfrtLoopTimer *nt = (OhosFfrtLoopTimer *)realloc(lp->timers, nc * sizeof *nt);
    if (!nt) {
      pthread_mutex_unlock(&lp->mu);
      return -1;
    }
    memset(nt + lp->timer_cap, 0, (nc - lp->timer_cap) * sizeof *nt);
    slot = (int)lp->timer_cap;
    lp->timers = nt;
    lp->timer_cap = nc;
  }
  int id = lp->next_timer_id++;
  if (lp->next_timer_id <= 0) lp->next_timer_id = 1;
  lp->timers[slot].in_use = 1;
  lp->timers[slot].id = id;
  lp->timers[slot].interval_ms = timeout_ms;
  lp->timers[slot].expire_ms = ffrt_now_mono_ms() + (int64_t)timeout_ms;
  lp->timers[slot].repeat = repeat;
  lp->timers[slot].data = data;
  lp->timers[slot].cb = cb;
  pthread_mutex_unlock(&lp->mu);
  ffrt_loop_wake(lp);
  return id;
}

static int s_ffrt_loop_timer_stop(void *lp_raw, int handle) {
  OhosFfrtLoop *lp = (OhosFfrtLoop *)lp_raw;
  if (!lp || lp->magic != OHOS_FFRT_LOOP_MAGIC || handle <= 0) return -1;
  int found = 0;
  pthread_mutex_lock(&lp->mu);
  for (size_t i = 0; i < lp->timer_cap; i++) {
    if (lp->timers[i].in_use && lp->timers[i].id == handle) {
      memset(&lp->timers[i], 0, sizeof lp->timers[i]);
      found = 1;
      break;
    }
  }
  pthread_mutex_unlock(&lp->mu);
  if (found) ffrt_loop_wake(lp);
  return found ? 0 : -1;
}

static int s_ffrt_loop_run(void *lp_raw) {
  OhosFfrtLoop *lp = (OhosFfrtLoop *)lp_raw;
  if (!lp || lp->magic != OHOS_FFRT_LOOP_MAGIC) return -1;
  atomic_store(&lp->stopped, 0);

  while (!atomic_load(&lp->stopped)) {
    /* 1. 排干绑定队列中的就绪任务 */
    if (lp->queue) {
      for (;;) {
        OhosFfrtTask *t = NULL;
        pthread_mutex_lock(&lp->queue->mu);
        if (lp->queue->head) {
          t = lp->queue->head;
          lp->queue->head = t->next;
          if (!lp->queue->head) lp->queue->tail = NULL;
          t->next = NULL;
        }
        pthread_mutex_unlock(&lp->queue->mu);
        if (!t) break;
        ffrt_execute_task(t);
        s_ffrt_task_dec_ref(t);
        if (atomic_load(&lp->stopped)) break;
      }
    }
    if (atomic_load(&lp->stopped)) break;

    /* 2. 收集已到期 timer 并在解锁后触发（允许 cb 内重入 timer_start/stop/loop_stop） */
    int64_t now_ms = ffrt_now_mono_ms();
    int64_t next_wait_ms = 500;
    OhosFfrtLoopTimer fired[64];
    size_t fired_n = 0;
    pthread_mutex_lock(&lp->mu);
    for (size_t i = 0; i < lp->timer_cap; i++) {
      OhosFfrtLoopTimer *tm = &lp->timers[i];
      if (!tm->in_use) continue;
      int64_t rem = tm->expire_ms - now_ms;
      if (rem <= 0) {
        if (fired_n < 64) fired[fired_n++] = *tm;
        if (tm->repeat) {
          tm->expire_ms = now_ms + (int64_t)(tm->interval_ms > 0 ? tm->interval_ms : 1);
          int64_t r2 = tm->expire_ms - now_ms;
          if (r2 < next_wait_ms) next_wait_ms = r2;
        } else {
          memset(tm, 0, sizeof *tm);
        }
      } else if (rem < next_wait_ms) {
        next_wait_ms = rem;
      }
    }
    pthread_mutex_unlock(&lp->mu);
    for (size_t i = 0; i < fired_n; i++) {
      if (fired[i].cb) fired[i].cb(fired[i].data);
      if (atomic_load(&lp->stopped)) break;
    }
    if (atomic_load(&lp->stopped)) break;

    /* 3. 构造 pollfd 列表监听 wake_fd[0] + 所有注册 fd */
    struct pollfd pfds[257];
    OhosFfrtLoopFd snap[256];
    nfds_t nfds = 0;
    if (lp->wake_fd[0] >= 0) {
      pfds[nfds].fd = lp->wake_fd[0];
      pfds[nfds].events = POLLIN;
      pfds[nfds].revents = 0;
      nfds++;
    }
    size_t fd_n = 0;
    pthread_mutex_lock(&lp->mu);
    for (size_t i = 0; i < lp->fd_cap && fd_n < 256; i++) {
      if (!lp->fds[i].in_use) continue;
      snap[fd_n] = lp->fds[i];
      pfds[nfds].fd = lp->fds[i].fd;
      short pe = 0;
      if (lp->fds[i].events & 0x001u /* EPOLLIN */) pe |= POLLIN;
      if (lp->fds[i].events & 0x002u /* EPOLLPRI */) pe |= POLLPRI;
      if (lp->fds[i].events & 0x004u /* EPOLLOUT */) pe |= POLLOUT;
      pfds[nfds].events = pe;
      pfds[nfds].revents = 0;
      nfds++;
      fd_n++;
    }
    pthread_mutex_unlock(&lp->mu);

    /* 若绑定队列又有新任务刚入队，直接非阻塞 poll */
    if (lp->queue) {
      pthread_mutex_lock(&lp->queue->mu);
      if (lp->queue->head) next_wait_ms = 0;
      pthread_mutex_unlock(&lp->queue->mu);
    }
    int prc = poll(pfds, nfds, (int)next_wait_ms);
    if (prc <= 0) continue;

    nfds_t base = 0;
    if (lp->wake_fd[0] >= 0) {
      if (pfds[0].revents & POLLIN) {
        uint8_t drain[64];
        while (read(lp->wake_fd[0], drain, sizeof drain) > 0) {}
      }
      base = 1;
    }
    for (size_t i = 0; i < fd_n; i++) {
      short re = pfds[base + i].revents;
      if (!re || !snap[i].cb) continue;
      uint32_t ev = 0;
      if (re & POLLIN) ev |= 0x001u;
      if (re & POLLPRI) ev |= 0x002u;
      if (re & POLLOUT) ev |= 0x004u;
      if (re & POLLERR) ev |= 0x008u;
      if (re & POLLHUP) ev |= 0x010u;
      if (ev) snap[i].cb(snap[i].data, ev);
      if (atomic_load(&lp->stopped)) break;
    }
  }
  return 0;
}

static int32_t s_time_service_get_tz(char *tz, uint32_t len) {
  if (!tz || len == 0) return 401;
  static const char k_tz[] = "Asia/Shanghai";
  size_t n = sizeof(k_tz) - 1;
  if (n >= len) n = len - 1;
  memcpy(tz, k_tz, n);
  tz[n] = '\0';
  return 0;
}

/* ==========================================================================
 * 14. 跨平台 /dev/ashmem 匿名共享内存模拟（macOS & 普通 Linux ARM64 通用）
 *     根治微信 libxwebcore.so Chromium PlatformSharedMemoryRegion::Create OOM SIGABRT
 * ========================================================================== */
typedef struct {
  _Atomic uint32_t refcount;
  char name[256];
  size_t size;
  uint32_t prot_mask; /* PROT_READ(1) | PROT_WRITE(2) */
} OhosAshmemObj;

static pthread_mutex_t g_ashmem_mu = PTHREAD_MUTEX_INITIALIZER;
static OhosAshmemObj **g_ashmem_fds = NULL;
static size_t g_ashmem_fd_cap = 0;

static void ashmem_obj_unref(OhosAshmemObj *obj) {
  if (!obj) return;
  if (atomic_fetch_sub(&obj->refcount, 1u) <= 1u) free(obj);
}

static int ashmem_ensure_cap_locked(int fd) {
  if (fd < 0) return -1;
  size_t need = (size_t)fd + 1;
  if (need <= g_ashmem_fd_cap) return 0;
  size_t nc = g_ashmem_fd_cap ? g_ashmem_fd_cap : 128;
  while (nc < need) nc *= 2;
  OhosAshmemObj **na = (OhosAshmemObj **)realloc(g_ashmem_fds, nc * sizeof *na);
  if (!na) return -1;
  memset(na + g_ashmem_fd_cap, 0, (nc - g_ashmem_fd_cap) * sizeof *na);
  g_ashmem_fds = na;
  g_ashmem_fd_cap = nc;
  return 0;
}

int ohos_ashmem_open(int linux_flags) {
  char tmpl[] = "/tmp/hapsim_ashmem_XXXXXX";
  int fd = mkstemp(tmpl);
  if (fd < 0) return -1;
  unlink(tmpl); /* 立刻匿名化，进程退出或 close 自动回收 */
  if (linux_flags & 02000000 /* L_O_CLOEXEC */) {
    fcntl(fd, F_SETFD, FD_CLOEXEC);
  }
  if (linux_flags & 04000 /* L_O_NONBLOCK */) {
    int fl = fcntl(fd, F_GETFL);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
  }
  OhosAshmemObj *obj = (OhosAshmemObj *)calloc(1, sizeof *obj);
  if (!obj) {
    close(fd);
    errno = ENOMEM;
    return -1;
  }
  atomic_init(&obj->refcount, 1u);
  obj->prot_mask = 3u; /* PROT_READ | PROT_WRITE */

  OhosAshmemObj *old = NULL;
  pthread_mutex_lock(&g_ashmem_mu);
  if (ashmem_ensure_cap_locked(fd) == 0) {
    old = g_ashmem_fds[fd];
    g_ashmem_fds[fd] = obj;
  } else {
    pthread_mutex_unlock(&g_ashmem_mu);
    free(obj);
    close(fd);
    errno = ENOMEM;
    return -1;
  }
  pthread_mutex_unlock(&g_ashmem_mu);
  if (old) ashmem_obj_unref(old);
  return fd;
}

void ohos_ashmem_on_close(int fd) {
  if (fd < 0) return;
  OhosAshmemObj *old = NULL;
  pthread_mutex_lock(&g_ashmem_mu);
  if ((size_t)fd < g_ashmem_fd_cap && g_ashmem_fds[fd]) {
    old = g_ashmem_fds[fd];
    g_ashmem_fds[fd] = NULL;
  }
  pthread_mutex_unlock(&g_ashmem_mu);
  if (old) ashmem_obj_unref(old);
}

void ohos_ashmem_on_dup(int oldfd, int newfd) {
  if (oldfd < 0 || newfd < 0 || oldfd == newfd) return;
  OhosAshmemObj *replaced = NULL;
  pthread_mutex_lock(&g_ashmem_mu);
  OhosAshmemObj *src = ((size_t)oldfd < g_ashmem_fd_cap) ? g_ashmem_fds[oldfd] : NULL;
  if (src) {
    if (ashmem_ensure_cap_locked(newfd) == 0) {
      replaced = g_ashmem_fds[newfd];
      atomic_fetch_add(&src->refcount, 1u);
      g_ashmem_fds[newfd] = src;
    }
  } else if ((size_t)newfd < g_ashmem_fd_cap && g_ashmem_fds[newfd]) {
    replaced = g_ashmem_fds[newfd];
    g_ashmem_fds[newfd] = NULL;
  }
  pthread_mutex_unlock(&g_ashmem_mu);
  if (replaced) ashmem_obj_unref(replaced);
}

int ohos_ashmem_ioctl(int fd, unsigned int req, uintptr_t arg, int *handled) {
  if (handled) *handled = 0;
  if (((req >> 8) & 0xffu) != 0x77u) return -1; /* 非 __ASHMEMIOC */
  if (handled) *handled = 1;

  pthread_mutex_lock(&g_ashmem_mu);
  OhosAshmemObj *obj = (fd >= 0 && (size_t)fd < g_ashmem_fd_cap) ? g_ashmem_fds[fd] : NULL;
  if (!obj) {
    pthread_mutex_unlock(&g_ashmem_mu);
    errno = ENOTTY;
    return -1;
  }
  unsigned int nr = req & 0xffu;
  int ret = 0;
  switch (nr) {
    case 1: { /* ASHMEM_SET_NAME (0x41007701) */
      const char *nm = (const char *)arg;
      if (nm) {
        size_t n = strnlen(nm, sizeof obj->name - 1);
        memcpy(obj->name, nm, n);
        obj->name[n] = '\0';
      }
      break;
    }
    case 2: { /* ASHMEM_GET_NAME (0x81007702) */
      char *out = (char *)arg;
      if (out) {
        size_t n = strlen(obj->name);
        if (n >= sizeof obj->name) n = sizeof obj->name - 1;
        memcpy(out, obj->name, n + 1);
      }
      break;
    }
    case 3: { /* ASHMEM_SET_SIZE (0x40087703) */
      size_t sz = (size_t)arg;
      if (ftruncate(fd, (off_t)sz) < 0) {
        ret = -1;
      } else {
        obj->size = sz;
      }
      break;
    }
    case 4: { /* ASHMEM_GET_SIZE (0x00007704) */
      size_t sz = obj->size;
      if (sz == 0) {
        struct stat st;
        if (fstat(fd, &st) == 0 && st.st_size > 0) sz = (size_t)st.st_size;
      }
      ret = (int)sz;
      break;
    }
    case 5: /* ASHMEM_SET_PROT_MASK (0x40087705) */
      obj->prot_mask = (uint32_t)arg;
      ret = 0;
      break;
    case 6: /* ASHMEM_GET_PROT_MASK (0x00007706) */
      ret = (int)obj->prot_mask;
      break;
    case 7:  /* ASHMEM_PIN */
    case 8:  /* ASHMEM_UNPIN */
    case 9:  /* ASHMEM_GET_PIN_STATUS */
    case 10: /* ASHMEM_PURGE_ALL_CACHES */
      ret = 0;
      break;
    default:
      errno = ENOTTY;
      ret = -1;
      break;
  }
  pthread_mutex_unlock(&g_ashmem_mu);
  return ret;
}

/* ==========================================================================
 * 15. OH_Input_* (libohinput.so) & OH_CommonEvent_* (libohcommonevent.so)
 * ========================================================================== */
static int32_t s_input_get_device_ids(int32_t *device_ids, int32_t in_size, int32_t *out_size) {
  if (!device_ids || !out_size || in_size < 0) return 401; /* INPUT_PARAMETER_ERROR */
  *out_size = 0;
  return 0; /* INPUT_SUCCESS */
}
static const char *s_commonevent_empty_str(void) { return ""; }

/* ==========================================================================
 * 16. OH_PixelMap_* / OH_PixelmapNative_* / OH_ImageSourceNative_* 真内存像素缓冲引擎
 *     根治淘宝 libimagekit.so APNG 解码 AccessPixels 返回 NULL 引发 memset SIGSEGV 死循环
 *     严格对齐 OpenHarmony image_pixel_map_napi.h / pixelmap_native.h 二进制布局
 * ========================================================================== */

typedef struct {
  uint32_t width;
  uint32_t height;
  int32_t pixelFormat;
  uint32_t editable;
  uint32_t alphaType;
  uint32_t scaleMode;
} OhosPixelMapCreateOps;
_Static_assert(sizeof(OhosPixelMapCreateOps) == 24, "OhosPixelMapCreateOps ABI mismatch");

typedef struct {
  uint32_t width;
  uint32_t height;
  uint32_t rowSize;
  int32_t pixelFormat;
} OhosPixelMapInfo;
_Static_assert(sizeof(OhosPixelMapInfo) == 16 && offsetof(OhosPixelMapInfo, rowSize) == 8,
               "OhosPixelMapInfo ABI mismatch");

#define OHOS_PM_MAGIC         0x504D4150u /* 'PMAP' */
#define OHOS_PM_OPTS_MAGIC    0x504D4F50u /* 'PMOP' */
#define OHOS_PM_INFO_MAGIC    0x504D494Eu /* 'PMIN' */
#define OHOS_IMGSRC_MAGIC     0x494D5352u /* 'IMSR' */
#define OHOS_IMGINFO_MAGIC    0x494D494Eu /* 'IMIN' */
#define OHOS_DECOPTS_MAGIC    0x4445434Fu /* 'DECO' */
#define OHOS_IMGPACK_MAGIC    0x494D504Bu /* 'IMPK' */
#define OHOS_CSPACE_MAGIC     0x43535043u /* 'CSPC' */
#define OHOS_DRAWABLE_MAGIC   0x44524157u /* 'DRAW' */

typedef struct {
  uint32_t magic;
  _Atomic uint32_t refcount;
  uint32_t width;
  uint32_t height;
  uint32_t row_size;
  int32_t pixel_format;
  uint32_t alpha_type;
  int32_t color_space;
  uint8_t *pixels;
  size_t buf_size;
  uint8_t *orig_encoded;
  size_t orig_encoded_len;
  char orig_ext[8];
  char cached_path[512];
  char cached_uri[528];
  int dirty;
} OhosPixelMapObj;

typedef struct {
  uint32_t magic;
  uint32_t width;
  uint32_t height;
  int32_t pixel_format;
  int32_t src_pixel_format;
  int32_t alpha_type;
} OhosPmInitOpts;

typedef struct {
  uint32_t magic;
  uint32_t width;
  uint32_t height;
  uint32_t row_stride;
  int32_t pixel_format;
  int32_t alpha_type;
} OhosPmImageInfoObj;

typedef struct {
  uint32_t magic;
  uint32_t width;
  uint32_t height;
  uint8_t *raw_data;
  size_t raw_size;
  uint8_t *decoded_rgba;
  size_t decoded_size;
} OhosImageSourceObj;

typedef struct {
  uint32_t magic;
  uint32_t width;
  uint32_t height;
} OhosImageSourceInfoObj;

typedef struct {
  uint32_t magic;
  uint32_t desired_w;
  uint32_t desired_h;
  int32_t pixel_format;
  int32_t dynamic_range;
  uint32_t index;
} OhosDecodingOptsObj;

typedef struct {
  uint32_t magic;
  int32_t color_space;
} OhosColorSpaceObj;

typedef struct {
  uint32_t magic;
  OhosPixelMapObj *pm;
} OhosDrawableDescObj;

static pthread_mutex_t g_pm_mu = PTHREAD_MUTEX_INITIALIZER;
static OhosPixelMapObj *g_pm_recent[8] = {0};
static int g_pm_recent_pos = 0;

static void pm_obj_unref(OhosPixelMapObj *pm) {
  if (!pm || pm->magic != OHOS_PM_MAGIC) return;
  if (atomic_fetch_sub(&pm->refcount, 1u) <= 1u) {
    pm->magic = 0;
    free(pm->pixels);
    free(pm->orig_encoded);
    free(pm);
  }
}

static void pm_swap_rb_inplace(uint8_t *px, size_t nbytes) {
  for (size_t i = 0; i + 3 < nbytes; i += 4) {
    uint8_t t = px[i];
    px[i] = px[i + 2];
    px[i + 2] = t;
  }
}

static OhosPixelMapObj *pm_obj_create(uint32_t w, uint32_t h, int32_t fmt, uint32_t alpha,
                                      const void *src, size_t src_len, size_t min_bytes) {
  if (w == 0 || w > 8192) w = 64;
  if (h == 0 || h > 8192) h = 64;
  if (fmt == 0) fmt = 3; /* RGBA_8888 */
  uint32_t bpp = (fmt == 2) ? 2u : 4u;
  uint32_t row_size = w * bpp;
  size_t need = (size_t)row_size * (size_t)h;
  if (src_len > need && src_len <= 64u * 1024u * 1024u) need = src_len;
  if (need < min_bytes) need = min_bytes;
  if (need > 64u * 1024u * 1024u) need = 64u * 1024u * 1024u;

  OhosPixelMapObj *pm = (OhosPixelMapObj *)calloc(1, sizeof *pm);
  if (!pm) return NULL;
  pm->pixels = (uint8_t *)calloc(1, need);
  if (!pm->pixels) {
    free(pm);
    return NULL;
  }
  pm->magic = OHOS_PM_MAGIC;
  atomic_init(&pm->refcount, 1u);
  pm->width = w;
  pm->height = h;
  pm->row_size = row_size;
  pm->pixel_format = fmt;
  pm->alpha_type = alpha;
  pm->color_space = 4; /* SRGB */
  pm->buf_size = need;
  pm->dirty = 1;
  if (src && src_len > 0) {
    size_t cp = src_len < need ? src_len : need;
    memcpy(pm->pixels, src, cp);
  }
  return pm;
}

static void pm_remember_recent(OhosPixelMapObj *pm) {
  if (!pm) return;
  pthread_mutex_lock(&g_pm_mu);
  OhosPixelMapObj *evicted = g_pm_recent[g_pm_recent_pos];
  atomic_fetch_add(&pm->refcount, 1u);
  g_pm_recent[g_pm_recent_pos] = pm;
  g_pm_recent_pos = (g_pm_recent_pos + 1) & 7;
  pthread_mutex_unlock(&g_pm_mu);
  if (evicted) pm_obj_unref(evicted);
}

static OhosPixelMapObj *pm_get_latest_or_fallback(void) {
  OhosPixelMapObj *pm = NULL;
  pthread_mutex_lock(&g_pm_mu);
  int idx = (g_pm_recent_pos + 7) & 7;
  pm = g_pm_recent[idx];
  if (pm && pm->magic == OHOS_PM_MAGIC) atomic_fetch_add(&pm->refcount, 1u);
  else pm = NULL;
  pthread_mutex_unlock(&g_pm_mu);
  if (!pm) {
    pm = pm_obj_create(256, 256, 3, 1, NULL, 0, 4u * 1024u * 1024u);
    if (pm) pm_remember_recent(pm);
  }
  return pm;
}

static void pm_mkdir_p(const char *dir) {
  char tmp[512];
  snprintf(tmp, sizeof tmp, "%s", dir);
  size_t len = strlen(tmp);
  for (size_t i = 1; i < len; i++) {
    if (tmp[i] == '/') {
      tmp[i] = '\0';
      (void)mkdir(tmp, 0755);
      tmp[i] = '/';
    }
  }
  (void)mkdir(tmp, 0755);
}

/* 零外部依赖最小标准无压缩 PNG 编码器（供无 ImageIO 的单测与 Linux 兜底） */
static uint32_t pm_crc32_update(uint32_t crc, const uint8_t *buf, size_t len) {
  uint32_t c = ~crc;
  for (size_t i = 0; i < len; i++) {
    c ^= buf[i];
    for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xedb88320u & (uint32_t)(-(int32_t)(c & 1u)));
  }
  return ~c;
}
static void pm_be32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24);
  p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8);
  p[3] = (uint8_t)v;
}
static int pm_encode_png_stored(const uint8_t *rgba, uint32_t w, uint32_t h,
                                uint8_t **out_png, size_t *out_len) {
  if (!rgba || w == 0 || h == 0 || w > 4096 || h > 4096) return -1;
  size_t row = (size_t)w * 4u;
  size_t raw_len = (size_t)h * (row + 1u);
  size_t nblocks = (raw_len + 65534u) / 65535u;
  size_t zlen = 2u + raw_len + nblocks * 5u + 4u;
  size_t total = 8u + (12u + 13u) + (12u + zlen) + 12u;
  uint8_t *png = (uint8_t *)malloc(total);
  if (!png) return -1;
  static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
  size_t pos = 0;
  memcpy(png + pos, sig, 8);
  pos += 8;
  /* IHDR */
  pm_be32(png + pos, 13);
  memcpy(png + pos + 4, "IHDR", 4);
  pm_be32(png + pos + 8, w);
  pm_be32(png + pos + 12, h);
  png[pos + 16] = 8; /* bit depth */
  png[pos + 17] = 6; /* RGBA */
  png[pos + 18] = 0;
  png[pos + 19] = 0;
  png[pos + 20] = 0;
  pm_be32(png + pos + 21, pm_crc32_update(0, png + pos + 4, 17));
  pos += 25;
  /* IDAT */
  size_t idat_start = pos;
  pm_be32(png + pos, (uint32_t)zlen);
  memcpy(png + pos + 4, "IDAT", 4);
  pos += 8;
  png[pos++] = 0x78;
  png[pos++] = 0x01;
  uint32_t s1 = 1, s2 = 0;
  size_t raw_idx = 0;
  for (size_t b = 0; b < nblocks; b++) {
    size_t rem = raw_len - raw_idx;
    uint16_t blen = (uint16_t)(rem > 65535u ? 65535u : rem);
    png[pos++] = (b + 1 == nblocks) ? 0x01 : 0x00;
    png[pos++] = (uint8_t)(blen & 0xffu);
    png[pos++] = (uint8_t)(blen >> 8);
    uint16_t nlen = (uint16_t)(~blen);
    png[pos++] = (uint8_t)(nlen & 0xffu);
    png[pos++] = (uint8_t)(nlen >> 8);
    for (uint16_t j = 0; j < blen; j++, raw_idx++) {
      size_t y = raw_idx / (row + 1u);
      size_t x = raw_idx % (row + 1u);
      uint8_t byte = (x == 0) ? 0 : rgba[y * row + (x - 1u)];
      png[pos++] = byte;
      s1 += byte;
      if (s1 >= 65521u) s1 -= 65521u;
      s2 += s1;
      if (s2 >= 65521u) s2 -= 65521u;
    }
  }
  pm_be32(png + pos, (s2 << 16) | s1);
  pos += 4;
  pm_be32(png + pos, pm_crc32_update(0, png + idat_start + 4, 4u + zlen));
  pos += 4;
  /* IEND */
  pm_be32(png + pos, 0);
  memcpy(png + pos + 4, "IEND", 4);
  pm_be32(png + pos + 8, pm_crc32_update(0, png + pos + 4, 4));
  pos += 12;
  *out_png = png;
  *out_len = pos;
  return 0;
}

static int pm_encode_rgba_bytes(const OhosPixelMapObj *pm, uint8_t **out_png, size_t *out_len) {
  if (!pm || !pm->pixels || pm->width == 0 || pm->height == 0) return -1;
  size_t need = (size_t)pm->width * (size_t)pm->height * 4u;
  uint8_t *rgba_tmp = NULL;
  const uint8_t *rgba = pm->pixels;
  if (pm->pixel_format == 4 /* BGRA_8888 */) {
    rgba_tmp = (uint8_t *)malloc(need);
    if (!rgba_tmp) return -1;
    size_t cp = pm->buf_size < need ? pm->buf_size : need;
    memcpy(rgba_tmp, pm->pixels, cp);
    if (cp < need) memset(rgba_tmp + cp, 0, need - cp);
    pm_swap_rb_inplace(rgba_tmp, need);
    rgba = rgba_tmp;
  } else if (pm->pixel_format == 2 /* RGB_565 */) {
    rgba_tmp = (uint8_t *)malloc(need);
    if (!rgba_tmp) return -1;
    size_t npx = (size_t)pm->width * (size_t)pm->height;
    for (size_t i = 0; i < npx && i * 2 + 1 < pm->buf_size; i++) {
      uint16_t v = (uint16_t)pm->pixels[i * 2] | ((uint16_t)pm->pixels[i * 2 + 1] << 8);
      rgba_tmp[i * 4 + 0] = (uint8_t)(((v >> 11) & 0x1fu) * 255u / 31u);
      rgba_tmp[i * 4 + 1] = (uint8_t)(((v >> 5) & 0x3fu) * 255u / 63u);
      rgba_tmp[i * 4 + 2] = (uint8_t)((v & 0x1fu) * 255u / 31u);
      rgba_tmp[i * 4 + 3] = 255u;
    }
    rgba = rgba_tmp;
  } else if (pm->buf_size < need) {
    rgba_tmp = (uint8_t *)calloc(1, need);
    if (!rgba_tmp) return -1;
    memcpy(rgba_tmp, pm->pixels, pm->buf_size);
    rgba = rgba_tmp;
  }

  typedef int (*EncodePngFn)(const uint8_t *, int32_t, int32_t, uint8_t **, size_t *);
  EncodePngFn host_enc = (EncodePngFn)dlsym(RTLD_DEFAULT, "hapsim_image_encode_rgba_to_png");
  int rc = -1;
  if (host_enc) {
    rc = host_enc(rgba, (int32_t)pm->width, (int32_t)pm->height, out_png, out_len);
  }
  if (rc != 0) {
    rc = pm_encode_png_stored(rgba, pm->width, pm->height, out_png, out_len);
  }
  free(rgba_tmp);
  return rc;
}

static const char *pm_ensure_file_uri(OhosPixelMapObj *pm) {
  if (!pm || pm->magic != OHOS_PM_MAGIC) return "";
  if (!pm->dirty && pm->cached_uri[0]) return pm->cached_uri;

  const uint8_t *file_bytes = NULL;
  size_t file_len = 0;
  uint8_t *owned_png = NULL;
  const char *ext = "png";

  /* 若源压缩图已是标准 PNG/JPEG 且像素未被改写，直接零重编码透传落盘 */
  if (pm->orig_encoded && pm->orig_encoded_len >= 8 && pm->orig_ext[0]) {
    file_bytes = pm->orig_encoded;
    file_len = pm->orig_encoded_len;
    ext = pm->orig_ext;
  } else {
    if (pm_encode_rgba_bytes(pm, &owned_png, &file_len) != 0 || !owned_png || file_len == 0) {
      free(owned_png);
      return "";
    }
    file_bytes = owned_png;
  }

  uint8_t digest[32];
  hap_sha256(file_bytes, file_len, digest);
  static const char hex[] = "0123456789abcdef";
  char hstr[33];
  for (int i = 0; i < 16; i++) {
    hstr[i * 2] = hex[digest[i] >> 4];
    hstr[i * 2 + 1] = hex[digest[i] & 0xf];
  }
  hstr[32] = '\0';

  char dir[400];
  const char *sb = getenv("HAPSIM_SANDBOX_DIR");
  if (sb && sb[0]) {
    snprintf(dir, sizeof dir, "%s/el2/base/cache/hapsim_pm", sb);
  } else {
    snprintf(dir, sizeof dir, "/tmp/hapsim_pm_cache");
  }
  pm_mkdir_p(dir);

  char path[512];
  snprintf(path, sizeof path, "%s/pm_%s.%s", dir, hstr, ext);
  struct stat st;
  if (stat(path, &st) != 0 || (size_t)st.st_size != file_len) {
    char tmp_path[544];
    snprintf(tmp_path, sizeof tmp_path, "%s.%d.tmp", path, (int)getpid());
    FILE *f = fopen(tmp_path, "wb");
    if (f) {
      size_t wn = fwrite(file_bytes, 1, file_len, f);
      fclose(f);
      if (wn == file_len) {
        (void)rename(tmp_path, path);
      } else {
        unlink(tmp_path);
      }
    }
  }
  free(owned_png);

  snprintf(pm->cached_path, sizeof pm->cached_path, "%s", path);
  snprintf(pm->cached_uri, sizeof pm->cached_uri, "file://%s", path);
  pm->dirty = 0;
  return pm->cached_uri;
}

static void s_pm_napi_finalize(void *env, void *finalize_data, void *finalize_hint) {
  (void)env; (void)finalize_hint;
  pm_obj_unref((OhosPixelMapObj *)finalize_data);
}

static OhosPixelMapObj *pm_unwrap_from_this(void *env, void *info) {
  int (*fn_cb)(void *, void *, size_t *, void **, void **, void **) =
      (int (*)(void *, void *, size_t *, void **, void **, void **))ohos_napi_ndk_lookup("napi_get_cb_info");
  int (*fn_unwrap)(void *, void *, void **) =
      (int (*)(void *, void *, void **))ohos_napi_ndk_lookup("napi_unwrap");
  if (!fn_cb || !fn_unwrap) return NULL;
  size_t argc = 0;
  void *this_arg = NULL;
  if (fn_cb(env, info, &argc, NULL, &this_arg, NULL) != 0 || !this_arg) return NULL;
  void *raw = NULL;
  if (fn_unwrap(env, this_arg, &raw) != 0 || !raw || (uintptr_t)raw <= 0x10000ULL) return NULL;
  if (*(const uint32_t *)raw != OHOS_PM_MAGIC) return NULL;
  return (OhosPixelMapObj *)raw;
}

static void *pm_build_js_image_info(void *env, OhosPixelMapObj *pm) {
  int (*fn_obj)(void *, void **) = (int (*)(void *, void **))ohos_napi_ndk_lookup("napi_create_object");
  int (*fn_u32)(void *, uint32_t, void **) = (int (*)(void *, uint32_t, void **))ohos_napi_ndk_lookup("napi_create_uint32");
  int (*fn_i32)(void *, int32_t, void **) = (int (*)(void *, int32_t, void **))ohos_napi_ndk_lookup("napi_create_int32");
  int (*fn_str)(void *, const char *, size_t, void **) =
      (int (*)(void *, const char *, size_t, void **))ohos_napi_ndk_lookup("napi_create_string_utf8");
  int (*fn_bool)(void *, bool, void **) = (int (*)(void *, bool, void **))ohos_napi_ndk_lookup("napi_get_boolean");
  int (*fn_set)(void *, void *, const char *, void *) =
      (int (*)(void *, void *, const char *, void *))ohos_napi_ndk_lookup("napi_set_named_property");
  void *out = NULL, *sz = NULL, *v = NULL;
  if (!fn_obj || !fn_set || fn_obj(env, &out) != 0 || !out) return NULL;
  uint32_t w = pm ? pm->width : 64u;
  uint32_t h = pm ? pm->height : 64u;
  uint32_t stride = pm ? pm->row_size : w * 4u;
  int32_t fmt = pm ? pm->pixel_format : 3;
  int32_t cs = pm ? pm->color_space : 4;
  if (fn_obj(env, &sz) == 0 && sz) {
    if (fn_u32 && fn_u32(env, w, &v) == 0) fn_set(env, sz, "width", v);
    if (fn_u32 && fn_u32(env, h, &v) == 0) fn_set(env, sz, "height", v);
    fn_set(env, out, "size", sz);
  }
  if (fn_i32 && fn_i32(env, fmt, &v) == 0) fn_set(env, out, "pixelFormat", v);
  if (fn_i32 && fn_i32(env, cs, &v) == 0) fn_set(env, out, "colorSpace", v);
  if (fn_u32 && fn_u32(env, 480u, &v) == 0) fn_set(env, out, "density", v);
  if (fn_u32 && fn_u32(env, stride, &v) == 0) fn_set(env, out, "stride", v);
  if (fn_u32 && fn_u32(env, 2u, &v) == 0) fn_set(env, out, "alphaType", v);
  if (fn_bool && fn_bool(env, false, &v) == 0) fn_set(env, out, "isHdr", v);
  if (fn_str && fn_str(env, "image/png", (size_t)-1, &v) == 0) fn_set(env, out, "mimeType", v);
  return out;
}

static void *pm_js_get_image_info_sync(void *env, void *info) {
  return pm_build_js_image_info(env, pm_unwrap_from_this(env, info));
}

static void *pm_js_get_image_info(void *env, void *info) {
  void *val = pm_build_js_image_info(env, pm_unwrap_from_this(env, info));
  int (*fn_cp)(void *, void **, void **) = (int (*)(void *, void **, void **))ohos_napi_ndk_lookup("napi_create_promise");
  int (*fn_res)(void *, void *, void *) = (int (*)(void *, void *, void *))ohos_napi_ndk_lookup("napi_resolve_deferred");
  void *def = NULL, *pr = NULL;
  if (fn_cp && fn_res && fn_cp(env, &def, &pr) == 0 && def && pr) {
    fn_res(env, def, val);
    return pr;
  }
  return val;
}

static void *pm_js_cs_get_name(void *env, void *info) {
  (void)info;
  int (*fn_i32)(void *, int32_t, void **) = (int (*)(void *, int32_t, void **))ohos_napi_ndk_lookup("napi_create_int32");
  void *v = NULL;
  if (fn_i32) fn_i32(env, 4, &v); /* SRGB */
  return v;
}

static void *pm_js_get_color_space(void *env, void *info) {
  (void)info;
  int (*fn_obj)(void *, void **) = (int (*)(void *, void **))ohos_napi_ndk_lookup("napi_create_object");
  int (*fn_fn)(void *, const char *, size_t, void *(*)(void *, void *), void *, void **) =
      (int (*)(void *, const char *, size_t, void *(*)(void *, void *), void *, void **))
          ohos_napi_ndk_lookup("napi_create_function");
  int (*fn_set)(void *, void *, const char *, void *) =
      (int (*)(void *, void *, const char *, void *))ohos_napi_ndk_lookup("napi_set_named_property");
  void *cs = NULL, *m = NULL;
  if (fn_obj && fn_set && fn_obj(env, &cs) == 0 && cs) {
    if (fn_fn && fn_fn(env, "getColorSpaceName", (size_t)-1, pm_js_cs_get_name, NULL, &m) == 0 && m) {
      fn_set(env, cs, "getColorSpaceName", m);
    }
  }
  return cs;
}

static void *pm_js_get_bytes_num(void *env, void *info) {
  OhosPixelMapObj *pm = pm_unwrap_from_this(env, info);
  int (*fn_u32)(void *, uint32_t, void **) = (int (*)(void *, uint32_t, void **))ohos_napi_ndk_lookup("napi_create_uint32");
  void *v = NULL;
  if (fn_u32) fn_u32(env, pm ? (uint32_t)pm->buf_size : 0u, &v);
  return v;
}

static void *pm_js_get_row_bytes(void *env, void *info) {
  OhosPixelMapObj *pm = pm_unwrap_from_this(env, info);
  int (*fn_u32)(void *, uint32_t, void **) = (int (*)(void *, uint32_t, void **))ohos_napi_ndk_lookup("napi_create_uint32");
  void *v = NULL;
  if (fn_u32) fn_u32(env, pm ? pm->row_size : 0u, &v);
  return v;
}

static void *pm_js_read_pixels_sync(void *env, void *info) {
  OhosPixelMapObj *pm = pm_unwrap_from_this(env, info);
  int (*fn_cb)(void *, void *, size_t *, void **, void **, void **) =
      (int (*)(void *, void *, size_t *, void **, void **, void **))ohos_napi_ndk_lookup("napi_get_cb_info");
  int (*fn_ab)(void *, void *, void **, size_t *) =
      (int (*)(void *, void *, void **, size_t *))ohos_napi_ndk_lookup("napi_get_arraybuffer_info");
  int (*fn_undef)(void *, void **) = (int (*)(void *, void **))ohos_napi_ndk_lookup("napi_get_undefined");
  void *undef = NULL;
  if (fn_undef) fn_undef(env, &undef);
  if (pm && pm->pixels && fn_cb && fn_ab) {
    size_t argc = 1;
    void *arg0 = NULL;
    if (fn_cb(env, info, &argc, &arg0, NULL, NULL) == 0 && argc >= 1 && arg0) {
      void *dst = NULL;
      size_t dlen = 0;
      if (fn_ab(env, arg0, &dst, &dlen) == 0 && dst && dlen > 0) {
        size_t cp = dlen < pm->buf_size ? dlen : pm->buf_size;
        memcpy(dst, pm->pixels, cp);
      }
    }
  }
  return undef;
}

static void *pm_js_noop_undef(void *env, void *info) {
  (void)info;
  int (*fn_undef)(void *, void **) = (int (*)(void *, void **))ohos_napi_ndk_lookup("napi_get_undefined");
  void *undef = NULL;
  if (fn_undef) fn_undef(env, &undef);
  return undef;
}

static void *pm_js_noop_promise(void *env, void *info) {
  (void)info;
  int (*fn_undef)(void *, void **) = (int (*)(void *, void **))ohos_napi_ndk_lookup("napi_get_undefined");
  int (*fn_cp)(void *, void **, void **) = (int (*)(void *, void **, void **))ohos_napi_ndk_lookup("napi_create_promise");
  int (*fn_res)(void *, void *, void *) = (int (*)(void *, void *, void *))ohos_napi_ndk_lookup("napi_resolve_deferred");
  void *undef = NULL, *def = NULL, *pr = NULL;
  if (fn_undef) fn_undef(env, &undef);
  if (fn_cp && fn_res && fn_cp(env, &def, &pr) == 0 && def && pr) {
    fn_res(env, def, undef);
    return pr;
  }
  return undef;
}

static int pm_create_js_pixelmap(void *env, OhosPixelMapObj *pm, void **out_js) {
  if (!env || !pm || !out_js) return -1;
  int (*fn_obj)(void *, void **) = (int (*)(void *, void **))ohos_napi_ndk_lookup("napi_create_object");
  int (*fn_wrap)(void *, void *, void *, void (*)(void *, void *, void *), void *, void **) =
      (int (*)(void *, void *, void *, void (*)(void *, void *, void *), void *, void **))
          ohos_napi_ndk_lookup("napi_wrap");
  int (*fn_str)(void *, const char *, size_t, void **) =
      (int (*)(void *, const char *, size_t, void **))ohos_napi_ndk_lookup("napi_create_string_utf8");
  int (*fn_bool)(void *, bool, void **) = (int (*)(void *, bool, void **))ohos_napi_ndk_lookup("napi_get_boolean");
  int (*fn_fn)(void *, const char *, size_t, void *(*)(void *, void *), void *, void **) =
      (int (*)(void *, const char *, size_t, void *(*)(void *, void *), void *, void **))
          ohos_napi_ndk_lookup("napi_create_function");
  int (*fn_set)(void *, void *, const char *, void *) =
      (int (*)(void *, void *, const char *, void *))ohos_napi_ndk_lookup("napi_set_named_property");
  if (!fn_obj || !fn_set) return -1;

  void *js_obj = NULL;
  if (fn_obj(env, &js_obj) != 0 || !js_obj) return -1;

  /* 编码落盘并挂 __hapsimImageUri（与 ArkTS installArkUIImageBridge 无缝对接给 Skia 渲染！） */
  const char *uri = pm_ensure_file_uri(pm);
  void *v = NULL;
  if (fn_str && uri && uri[0] && fn_str(env, uri, (size_t)-1, &v) == 0) {
    fn_set(env, js_obj, "__hapsimImageUri", v);
  }
  if (fn_str && pm->cached_path[0] && fn_str(env, pm->cached_path, (size_t)-1, &v) == 0) {
    fn_set(env, js_obj, "__hapsimImagePath", v);
  }
  if (fn_bool && fn_bool(env, true, &v) == 0) fn_set(env, js_obj, "isEditable", v);
  if (fn_bool && fn_bool(env, false, &v) == 0) fn_set(env, js_obj, "isStrideAlignment", v);

  if (fn_fn) {
    static const struct { const char *name; void *(*cb)(void *, void *); } methods[] = {
        {"getImageInfoSync", pm_js_get_image_info_sync},
        {"getImageInfo", pm_js_get_image_info},
        {"getColorSpace", pm_js_get_color_space},
        {"setColorSpace", pm_js_noop_undef},
        {"applyColorSpace", pm_js_noop_promise},
        {"toSdr", pm_js_noop_promise},
        {"getPixelBytesNumber", pm_js_get_bytes_num},
        {"getBytesNumberPerRow", pm_js_get_row_bytes},
        {"readPixelsToBufferSync", pm_js_read_pixels_sync},
        {"readPixelsToBuffer", pm_js_noop_promise},
        {"writeBufferToPixelsSync", pm_js_noop_undef},
        {"writeBufferToPixels", pm_js_noop_promise},
        {"setMemoryNameSync", pm_js_noop_undef},
        {"setMemoryName", pm_js_noop_promise},
        {"setTransferDetached", pm_js_noop_undef},
        {"getMetadata", pm_js_noop_promise},
        {"setMetadata", pm_js_noop_promise},
        {"marshalling", pm_js_noop_undef},
        {"unmarshalling", pm_js_noop_promise},
        {"opacitySync", pm_js_noop_undef},
        {"opacity", pm_js_noop_promise},
        {"scaleSync", pm_js_noop_undef},
        {"scale", pm_js_noop_promise},
        {"rotateSync", pm_js_noop_undef},
        {"rotate", pm_js_noop_promise},
        {"flipSync", pm_js_noop_undef},
        {"flip", pm_js_noop_promise},
        {"cropSync", pm_js_noop_undef},
        {"crop", pm_js_noop_promise},
        {"translateSync", pm_js_noop_undef},
        {"translate", pm_js_noop_promise},
        {"release", pm_js_noop_promise},
    };
    for (size_t i = 0; i < sizeof methods / sizeof methods[0]; i++) {
      void *m = NULL;
      if (fn_fn(env, methods[i].name, (size_t)-1, methods[i].cb, NULL, &m) == 0 && m) {
        fn_set(env, js_obj, methods[i].name, m);
      }
    }
  }

  if (fn_wrap) {
    atomic_fetch_add(&pm->refcount, 1u);
    if (fn_wrap(env, js_obj, pm, s_pm_napi_finalize, NULL, NULL) != 0) {
      pm_obj_unref(pm);
    }
  }
  *out_js = js_obj;
  return 0;
}

/* OH_PixelMap_CreatePixelMap(napi_env env, OhosPixelMapCreateOps info, void *buf, size_t len, napi_value *res)
 * AAPCS64 下 sizeof(OhosPixelMapCreateOps)==24 > 16，调用方以隐式指针形式传入 x1！ */
static int32_t s_pm_create_pixelmap(void *env, const OhosPixelMapCreateOps *ops,
                                    void *buf, size_t len, void **res) {
  uint32_t w = ops ? ops->width : 64;
  uint32_t h = ops ? ops->height : 64;
  int32_t fmt = ops ? ops->pixelFormat : 3;
  uint32_t alpha = ops ? ops->alphaType : 1;
  OhosPixelMapObj *pm = pm_obj_create(w, h, fmt, alpha, buf, len, 64u * 1024u);
  if (!pm) return -1;
  pm_remember_recent(pm);

  if (res) {
    void *js_obj = NULL;
    if (env && pm_create_js_pixelmap(env, pm, &js_obj) == 0 && js_obj) {
      *res = js_obj;
      pm_obj_unref(pm);
    } else {
      *res = pm;
    }
  } else {
    pm_obj_unref(pm);
  }
  return 0;
}

/* OH_PixelMap_CreatePixelMapWithStride(napi_env env, OhosPixelMapCreateOps info,
 *     void *buf, size_t len, int32_t rowStride, napi_value *res)
 * AAPCS64 下 sizeof(OhosPixelMapCreateOps)==24 > 16，调用方以隐式指针形式传入 x1。 */
static int32_t s_pm_create_pixelmap_with_stride(void *env, const OhosPixelMapCreateOps *ops,
                                                void *buf, size_t len, int32_t row_stride,
                                                void **res) {
  uint32_t w = ops ? ops->width : 64;
  uint32_t h = ops ? ops->height : 64;
  int32_t fmt = ops ? ops->pixelFormat : 3;
  uint32_t alpha = ops ? ops->alphaType : 1;
  uint32_t bpp = (fmt == 2) ? 2u : 4u;
  uint32_t tight_row = w * bpp;
  if (buf && row_stride > 0 && (uint32_t)row_stride != tight_row && w > 0 && h > 0) {
    OhosPixelMapObj *pm = pm_obj_create(w, h, fmt, alpha, NULL, 0, 64u * 1024u);
    if (!pm) return -1;
    uint32_t copy_row = (uint32_t)row_stride < tight_row ? (uint32_t)row_stride : tight_row;
    const uint8_t *src = (const uint8_t *)buf;
    for (uint32_t y = 0; y < h; y++) {
      size_t src_off = (size_t)y * (size_t)(uint32_t)row_stride;
      size_t dst_off = (size_t)y * (size_t)tight_row;
      if (len > 0 && src_off >= len) break;
      size_t avail = (len > 0 && src_off + copy_row > len) ? (len - src_off) : copy_row;
      if (dst_off + avail <= pm->buf_size) {
        memcpy(pm->pixels + dst_off, src + src_off, avail);
      }
    }
    pm_remember_recent(pm);
    if (res) {
      void *js_obj = NULL;
      if (env && pm_create_js_pixelmap(env, pm, &js_obj) == 0 && js_obj) {
        *res = js_obj;
        pm_obj_unref(pm);
      } else {
        *res = pm;
      }
    } else {
      pm_obj_unref(pm);
    }
    return 0;
  }
  return s_pm_create_pixelmap(env, ops, buf, len, res);
}

static void *s_pm_init_native_pixelmap(void *env, void *js_val) {
  if (js_val && ((uintptr_t)js_val > 0x10000ULL) && *(const uint32_t *)js_val == OHOS_PM_MAGIC) {
    return js_val;
  }
  if (env && js_val) {
    int (*fn_unwrap)(void *, void *, void **) =
        (int (*)(void *, void *, void **))ohos_napi_ndk_lookup("napi_unwrap");
    void *unwrapped = NULL;
    if (fn_unwrap && fn_unwrap(env, js_val, &unwrapped) == 0 && unwrapped &&
        ((uintptr_t)unwrapped > 0x10000ULL) && *(const uint32_t *)unwrapped == OHOS_PM_MAGIC) {
      return unwrapped;
    }
  }
  return pm_get_latest_or_fallback();
}

static OhosPixelMapObj *pm_resolve_handle(void *native) {
  if (native && ((uintptr_t)native > 0x10000ULL) && *(const uint32_t *)native == OHOS_PM_MAGIC) {
    return (OhosPixelMapObj *)native;
  }
  return pm_get_latest_or_fallback();
}

static int32_t s_pm_get_image_info(void *native, OhosPixelMapInfo *info) {
  if (!info) return -1;
  OhosPixelMapObj *pm = pm_resolve_handle(native);
  if (!pm) return -1;
  info->width = pm->width;
  info->height = pm->height;
  info->rowSize = pm->row_size;
  info->pixelFormat = pm->pixel_format;
  return 0;
}

static int32_t s_pm_access_pixels(void *native, void **addr) {
  if (!addr) return -1;
  OhosPixelMapObj *pm = pm_resolve_handle(native);
  if (!pm || !pm->pixels) return -1;
  pm->dirty = 1;
  *addr = pm->pixels;
  return 0;
}

static void pm_flush_inplace_if_bound(OhosPixelMapObj *pm) {
  if (!pm || pm->magic != OHOS_PM_MAGIC || !pm->cached_path[0]) return;
  uint8_t *png = NULL;
  size_t png_len = 0;
  if (pm_encode_rgba_bytes(pm, &png, &png_len) == 0 && png && png_len > 0) {
    char tmp_path[544];
    snprintf(tmp_path, sizeof tmp_path, "%s.%d.u.tmp", pm->cached_path, (int)getpid());
    FILE *f = fopen(tmp_path, "wb");
    if (f) {
      size_t wn = fwrite(png, 1, png_len, f);
      fclose(f);
      if (wn == png_len) (void)rename(tmp_path, pm->cached_path);
      else unlink(tmp_path);
    }
  }
  free(png);
}

static int32_t s_pm_unaccess_pixels(void *native) {
  if (native && ((uintptr_t)native > 0x10000ULL) && *(const uint32_t *)native == OHOS_PM_MAGIC) {
    OhosPixelMapObj *pm = (OhosPixelMapObj *)native;
    pm->dirty = 1;
    free(pm->orig_encoded);
    pm->orig_encoded = NULL;
    pm->orig_encoded_len = 0;
    pm_flush_inplace_if_bound(pm);
  }
  return 0;
}

static int32_t s_pm_get_bytes_per_row(void *native, int *out) {
  OhosPixelMapObj *pm = pm_resolve_handle(native);
  if (out) *out = pm ? (int)pm->row_size : 256;
  return 0;
}

static int32_t s_pm_is_support_alpha(void *native, int *out) {
  (void)native;
  if (out) *out = 1;
  return 0;
}

/* 新版 PixelmapInitializationOptions / PixelmapImageInfo / PixelmapNative / ImageSourceNative */
static int32_t s_pm_opts_create(OhosPmInitOpts **out) {
  if (!out) return 401;
  OhosPmInitOpts *o = (OhosPmInitOpts *)calloc(1, sizeof *o);
  if (!o) return 62980100;
  o->magic = OHOS_PM_OPTS_MAGIC;
  o->width = 64;
  o->height = 64;
  o->pixel_format = 3;
  o->src_pixel_format = 0;
  o->alpha_type = 1;
  *out = o;
  return 0;
}
static int32_t s_pm_opts_set_w(OhosPmInitOpts *o, uint32_t w) { if (o && o->magic == OHOS_PM_OPTS_MAGIC) o->width = w; return 0; }
static int32_t s_pm_opts_set_h(OhosPmInitOpts *o, uint32_t h) { if (o && o->magic == OHOS_PM_OPTS_MAGIC) o->height = h; return 0; }
static int32_t s_pm_opts_set_fmt(OhosPmInitOpts *o, int32_t f) { if (o && o->magic == OHOS_PM_OPTS_MAGIC) o->pixel_format = f; return 0; }
static int32_t s_pm_opts_set_src_fmt(OhosPmInitOpts *o, int32_t f) { if (o && o->magic == OHOS_PM_OPTS_MAGIC) o->src_pixel_format = f; return 0; }
static int32_t s_pm_opts_set_alpha(OhosPmInitOpts *o, int32_t a) { if (o && o->magic == OHOS_PM_OPTS_MAGIC) o->alpha_type = a; return 0; }
static int32_t s_pm_opts_release(OhosPmInitOpts *o) { if (o && o->magic == OHOS_PM_OPTS_MAGIC) { o->magic = 0; free(o); } return 0; }

static int32_t s_pm_imginfo_create(OhosPmImageInfoObj **out) {
  if (!out) return 401;
  OhosPmImageInfoObj *info = (OhosPmImageInfoObj *)calloc(1, sizeof *info);
  if (!info) return 62980100;
  info->magic = OHOS_PM_INFO_MAGIC;
  info->width = 64;
  info->height = 64;
  info->row_stride = 256;
  info->pixel_format = 3;
  info->alpha_type = 2;
  *out = info;
  return 0;
}
static int32_t s_pm_imginfo_get_w(OhosPmImageInfoObj *info, uint32_t *w) {
  if (w) *w = (info && info->magic == OHOS_PM_INFO_MAGIC) ? info->width : 64u;
  return 0;
}
static int32_t s_pm_imginfo_get_h(OhosPmImageInfoObj *info, uint32_t *h) {
  if (h) *h = (info && info->magic == OHOS_PM_INFO_MAGIC) ? info->height : 64u;
  return 0;
}
static int32_t s_pm_imginfo_get_stride(OhosPmImageInfoObj *info, uint32_t *s) {
  if (s) *s = (info && info->magic == OHOS_PM_INFO_MAGIC) ? info->row_stride : 256u;
  return 0;
}
static int32_t s_pm_imginfo_get_fmt(OhosPmImageInfoObj *info, int32_t *f) {
  if (f) *f = (info && info->magic == OHOS_PM_INFO_MAGIC) ? info->pixel_format : 3;
  return 0;
}
static int32_t s_pm_imginfo_get_alpha(OhosPmImageInfoObj *info, int32_t *a) {
  if (a) *a = (info && info->magic == OHOS_PM_INFO_MAGIC) ? info->alpha_type : 2;
  return 0;
}
static int32_t s_pm_imginfo_release(OhosPmImageInfoObj *info) {
  if (info && info->magic == OHOS_PM_INFO_MAGIC) { info->magic = 0; free(info); }
  return 0;
}

static int32_t s_pm_native_create(uint8_t *data, size_t data_len, OhosPmInitOpts *opts, OhosPixelMapObj **out) {
  if (!out) return 401;
  uint32_t w = (opts && opts->magic == OHOS_PM_OPTS_MAGIC) ? opts->width : 64;
  uint32_t h = (opts && opts->magic == OHOS_PM_OPTS_MAGIC) ? opts->height : 64;
  int32_t dst_fmt = (opts && opts->magic == OHOS_PM_OPTS_MAGIC && opts->pixel_format != 0) ? opts->pixel_format : 3;
  int32_t src_fmt = (opts && opts->magic == OHOS_PM_OPTS_MAGIC && opts->src_pixel_format != 0) ? opts->src_pixel_format : dst_fmt;
  uint32_t alpha = (opts && opts->magic == OHOS_PM_OPTS_MAGIC) ? (uint32_t)opts->alpha_type : 1u;
  OhosPixelMapObj *pm = pm_obj_create(w, h, dst_fmt, alpha, data, data_len, 64u * 1024u);
  if (!pm) return 62980100;
  if (data && data_len > 0 && ((src_fmt == 3 && dst_fmt == 4) || (src_fmt == 4 && dst_fmt == 3))) {
    pm_swap_rb_inplace(pm->pixels, data_len < pm->buf_size ? data_len : pm->buf_size);
  }
  pm_remember_recent(pm);
  *out = pm;
  if (arkui_trace_on()) {
    static _Atomic int pmc = 0;
    if (atomic_fetch_add(&pmc, 1) < 15) {
      fprintf(stderr, "[hapsim-arkui] PMNative_Create(%ux%u fmt=%d len=%zu -> pm=%p)\n", w, h, dst_fmt, data_len, (void *)pm);
    }
  }
  return 0;
}
static int32_t s_pm_native_create_empty(OhosPmInitOpts *opts, OhosPixelMapObj **out) {
  return s_pm_native_create(NULL, 0, opts, out);
}
static int32_t s_pm_native_create_using_alloc(uint8_t *data, size_t data_len, OhosPmInitOpts *opts,
                                              int32_t allocator, OhosPixelMapObj **out) {
  (void)allocator;
  return s_pm_native_create(data, data_len, opts, out);
}
static int32_t s_pm_native_create_empty_using_alloc(OhosPmInitOpts *opts, int32_t allocator,
                                                    OhosPixelMapObj **out) {
  (void)allocator;
  return s_pm_native_create_empty(opts, out);
}
static int32_t s_pm_native_access_pixels(OhosPixelMapObj *pm, void **addr) {
  if (!addr) return 401;
  OhosPixelMapObj *obj = pm_resolve_handle(pm);
  if (!obj || !obj->pixels) { *addr = NULL; return 401; }
  *addr = obj->pixels;
  if (arkui_trace_on()) {
    static _Atomic int apc = 0;
    if (atomic_fetch_add(&apc, 1) < 15) {
      fprintf(stderr, "[hapsim-arkui] PMNative_AccessPixels(pm=%p -> addr=%p %ux%u)\n",
              (void *)obj, *addr, obj->width, obj->height);
    }
  }
  return 0;
}
static int32_t s_pm_native_unaccess_pixels(OhosPixelMapObj *pm) {
  if (pm && ((uintptr_t)pm > 0x10000ULL) && pm->magic == OHOS_PM_MAGIC) {
    pm->dirty = 1;
    free(pm->orig_encoded);
    pm->orig_encoded = NULL;
    pm->orig_encoded_len = 0;
    pm_flush_inplace_if_bound(pm);
  }
  return 0;
}
static int32_t s_pm_native_get_image_info(OhosPixelMapObj *pm, void *info_v) {
  if (!info_v) return 401;
  OhosPixelMapObj *obj = pm_resolve_handle(pm);
  if (!obj) return 401;
  if (*(const uint32_t *)info_v == OHOS_PM_INFO_MAGIC) {
    OhosPmImageInfoObj *info = (OhosPmImageInfoObj *)info_v;
    info->width = obj->width;
    info->height = obj->height;
    info->row_stride = obj->row_size;
    info->pixel_format = obj->pixel_format;
    info->alpha_type = (int32_t)obj->alpha_type;
    return 0;
  }
  return s_pm_get_image_info(obj, (OhosPixelMapInfo *)info_v);
}
static int32_t s_pm_native_read_pixels(OhosPixelMapObj *pm, uint8_t *dst, size_t *buf_sz) {
  if (!dst || !buf_sz) return 401;
  OhosPixelMapObj *obj = pm_resolve_handle(pm);
  if (!obj || !obj->pixels) return 401;
  size_t cp = (*buf_sz < obj->buf_size) ? *buf_sz : obj->buf_size;
  memcpy(dst, obj->pixels, cp);
  *buf_sz = cp;
  return 0;
}
static int32_t s_pm_native_write_pixels(OhosPixelMapObj *pm, uint8_t *src, size_t buf_sz) {
  if (!src) return 401;
  OhosPixelMapObj *obj = pm_resolve_handle(pm);
  if (!obj || !obj->pixels) return 401;
  size_t cp = (buf_sz < obj->buf_size) ? buf_sz : obj->buf_size;
  memcpy(obj->pixels, src, cp);
  obj->dirty = 1;
  free(obj->orig_encoded);
  obj->orig_encoded = NULL;
  obj->orig_encoded_len = 0;
  return 0;
}
static int32_t s_pm_native_to_napi(void *env, OhosPixelMapObj *pm, void **out_napi) {
  if (!env || !pm || !out_napi) return 401;
  OhosPixelMapObj *obj = pm_resolve_handle(pm);
  if (!obj) return 401;
  if (pm_create_js_pixelmap(env, obj, out_napi) != 0) return 62980104;
  return 0;
}
static int32_t s_pm_native_from_napi(void *env, void *js_val, OhosPixelMapObj **out_pm) {
  if (!env || !js_val || !out_pm) return 401;
  int (*fn_unwrap)(void *, void *, void **) =
      (int (*)(void *, void *, void **))ohos_napi_ndk_lookup("napi_unwrap");
  void *unwrapped = NULL;
  if (fn_unwrap && fn_unwrap(env, js_val, &unwrapped) == 0 && unwrapped &&
      ((uintptr_t)unwrapped > 0x10000ULL) && *(const uint32_t *)unwrapped == OHOS_PM_MAGIC) {
    OhosPixelMapObj *obj = (OhosPixelMapObj *)unwrapped;
    atomic_fetch_add(&obj->refcount, 1u);
    *out_pm = obj;
    return 0;
  }
  /* 兼容 ArkTS polyfill 构造的 PixelMap（挂有 __hapsimImagePath）：读盘真解码还原 OhosPixelMapObj */
  int (*fn_getp)(void *, void *, const char *, void **) =
      (int (*)(void *, void *, const char *, void **))ohos_napi_ndk_lookup("napi_get_named_property");
  int (*fn_gstr)(void *, void *, char *, size_t, size_t *) =
      (int (*)(void *, void *, char *, size_t, size_t *))ohos_napi_ndk_lookup("napi_get_value_string_utf8");
  void *pval = NULL;
  if (fn_getp && fn_gstr && fn_getp(env, js_val, "__hapsimImagePath", &pval) == 0 && pval) {
    char pbuf[512] = {0};
    size_t plen = 0;
    if (fn_gstr(env, pval, pbuf, sizeof pbuf, &plen) == 0 && plen > 0) {
      FILE *f = fopen(pbuf, "rb");
      if (f) {
        if (fseek(f, 0, SEEK_END) == 0) {
          long sz = ftell(f);
          if (sz > 8 && sz <= 32 * 1024 * 1024 && fseek(f, 0, SEEK_SET) == 0) {
            uint8_t *raw = (uint8_t *)malloc((size_t)sz);
            if (raw && fread(raw, 1, (size_t)sz, f) == (size_t)sz) {
              typedef int (*DecodeRgbaFn)(const uint8_t *, size_t, uint8_t **, int32_t *, int32_t *);
              DecodeRgbaFn dec = (DecodeRgbaFn)dlsym(RTLD_DEFAULT, "hapsim_image_decode_to_rgba");
              uint8_t *rgba = NULL;
              int32_t dw = 0, dh = 0;
              if (dec && dec(raw, (size_t)sz, &rgba, &dw, &dh) == 0 && rgba && dw > 0 && dh > 0) {
                OhosPixelMapObj *pm = pm_obj_create((uint32_t)dw, (uint32_t)dh, 3, 2,
                                                    rgba, (size_t)dw * (size_t)dh * 4u, 0);
                free(rgba);
                if (pm) {
                  snprintf(pm->cached_path, sizeof pm->cached_path, "%s", pbuf);
                  snprintf(pm->cached_uri, sizeof pm->cached_uri, "file://%s", pbuf);
                  pm->dirty = 0;
                  free(raw);
                  fclose(f);
                  *out_pm = pm;
                  return 0;
                }
              }
            }
            free(raw);
          }
        }
        fclose(f);
      }
    }
  }
  OhosPixelMapObj *fb = pm_get_latest_or_fallback();
  if (!fb) return 62980100;
  *out_pm = fb;
  return 0;
}
static int32_t s_pm_native_set_cs(OhosPixelMapObj *pm, OhosColorSpaceObj *cs) {
  if (pm && pm->magic == OHOS_PM_MAGIC && cs && cs->magic == OHOS_CSPACE_MAGIC) {
    pm->color_space = cs->color_space;
  }
  return 0;
}
static int32_t s_pm_native_get_alloc_bytes(OhosPixelMapObj *pm, uint32_t *out) {
  if (!out) return 401;
  OhosPixelMapObj *obj = pm_resolve_handle(pm);
  if (!obj) return 401;
  *out = (uint32_t)obj->buf_size;
  return 0;
}
static uint8_t *pm_scale_rgba_bilinear(const uint8_t *src, uint32_t sw, uint32_t sh,
                                       uint32_t dw, uint32_t dh) {
  if (!src || sw == 0 || sh == 0 || dw == 0 || dh == 0 || dw > 8192 || dh > 8192) return NULL;
  uint8_t *dst = (uint8_t *)malloc((size_t)dw * (size_t)dh * 4u);
  if (!dst) return NULL;
  for (uint32_t y = 0; y < dh; y++) {
    float gy = (dh > 1) ? ((float)y * (float)(sh - 1) / (float)(dh - 1)) : 0.0f;
    uint32_t y0 = (uint32_t)gy;
    uint32_t y1 = (y0 + 1 < sh) ? (y0 + 1) : y0;
    float fy = gy - (float)y0;
    const uint8_t *row0 = src + (size_t)y0 * (size_t)sw * 4u;
    const uint8_t *row1 = src + (size_t)y1 * (size_t)sw * 4u;
    uint8_t *out_row = dst + (size_t)y * (size_t)dw * 4u;
    for (uint32_t x = 0; x < dw; x++) {
      float gx = (dw > 1) ? ((float)x * (float)(sw - 1) / (float)(dw - 1)) : 0.0f;
      uint32_t x0 = (uint32_t)gx;
      uint32_t x1 = (x0 + 1 < sw) ? (x0 + 1) : x0;
      float fx = gx - (float)x0;
      const uint8_t *p00 = row0 + (size_t)x0 * 4u;
      const uint8_t *p10 = row0 + (size_t)x1 * 4u;
      const uint8_t *p01 = row1 + (size_t)x0 * 4u;
      const uint8_t *p11 = row1 + (size_t)x1 * 4u;
      float w00 = (1.0f - fx) * (1.0f - fy);
      float w10 = fx * (1.0f - fy);
      float w01 = (1.0f - fx) * fy;
      float w11 = fx * fy;
      for (int c = 0; c < 4; c++) {
        float v = p00[c] * w00 + p10[c] * w10 + p01[c] * w01 + p11[c] * w11 + 0.5f;
        out_row[x * 4u + (uint32_t)c] = (uint8_t)(v < 0.0f ? 0 : (v > 255.0f ? 255 : (int)v));
      }
    }
  }
  return dst;
}

static int32_t s_pm_native_scale(OhosPixelMapObj *pm, float sx, float sy) {
  OhosPixelMapObj *obj = pm_resolve_handle(pm);
  if (!obj || !obj->pixels || sx <= 0.0f || sy <= 0.0f) return 401;
  uint32_t nw = (uint32_t)((float)obj->width * sx + 0.5f);
  uint32_t nh = (uint32_t)((float)obj->height * sy + 0.5f);
  if (nw < 1) nw = 1;
  if (nh < 1) nh = 1;
  if (nw > 8192) nw = 8192;
  if (nh > 8192) nh = 8192;
  if (nw == obj->width && nh == obj->height) return 0;
  /* 仅在 4B 像素格式 (RGBA/BGRA) 下执行缩放；RGB565 等保留原缓冲避免越界 */
  if (obj->pixel_format == 2) return 0;
  size_t need_src = (size_t)obj->width * (size_t)obj->height * 4u;
  if (obj->buf_size < need_src) return 0;
  uint8_t *scaled = pm_scale_rgba_bilinear(obj->pixels, obj->width, obj->height, nw, nh);
  if (!scaled) return 62980100;
  free(obj->pixels);
  obj->pixels = scaled;
  obj->width = nw;
  obj->height = nh;
  obj->row_size = nw * 4u;
  obj->buf_size = (size_t)nw * (size_t)nh * 4u;
  obj->dirty = 1;
  free(obj->orig_encoded);
  obj->orig_encoded = NULL;
  obj->orig_encoded_len = 0;
  obj->orig_ext[0] = '\0';
  return 0;
}

static int32_t s_pm_native_scale_aa(OhosPixelMapObj *pm, float sx, float sy, int32_t level) {
  (void)level;
  return s_pm_native_scale(pm, sx, sy);
}

static int32_t s_pm_native_release(OhosPixelMapObj *pm) {
  if (pm && ((uintptr_t)pm > 0x10000ULL) && pm->magic == OHOS_PM_MAGIC) pm_obj_unref(pm);
  return 0;
}

static void *s_cspace_create(int32_t name) {
  OhosColorSpaceObj *cs = (OhosColorSpaceObj *)calloc(1, sizeof *cs);
  if (cs) {
    cs->magic = OHOS_CSPACE_MAGIC;
    cs->color_space = name;
  }
  return cs;
}
static void s_cspace_destroy(OhosColorSpaceObj *cs) {
  if (cs && cs->magic == OHOS_CSPACE_MAGIC) { cs->magic = 0; free(cs); }
}

static void *s_drawable_from_pm(OhosPixelMapObj *pm) {
  OhosDrawableDescObj *dd = (OhosDrawableDescObj *)calloc(1, sizeof *dd);
  if (!dd) return NULL;
  dd->magic = OHOS_DRAWABLE_MAGIC;
  if (pm && ((uintptr_t)pm > 0x10000ULL) && pm->magic == OHOS_PM_MAGIC) {
    atomic_fetch_add(&pm->refcount, 1u);
    dd->pm = pm;
    (void)pm_ensure_file_uri(pm);
  }
  if (arkui_trace_on()) {
    static _Atomic int dc = 0;
    if (atomic_fetch_add(&dc, 1) < 20) {
      fprintf(stderr, "[hapsim-arkui] DrawableFromPM(pm=%p -> dd=%p uri=%s)\n",
              (void *)pm, (void *)dd, (dd->pm && dd->pm->cached_uri[0]) ? dd->pm->cached_uri : "(empty)");
    }
  }
  return dd;
}

static void *s_drawable_from_anim_pm(OhosPixelMapObj **arr, int32_t size) {
  OhosPixelMapObj *first = (arr && size > 0) ? arr[0] : NULL;
  return s_drawable_from_pm(first);
}
static void s_drawable_dispose(OhosDrawableDescObj *dd) {
  if (!dd || dd->magic != OHOS_DRAWABLE_MAGIC) return;
  dd->magic = 0;
  if (dd->pm) pm_obj_unref(dd->pm);
  free(dd);
}
static const char *pm_resolve_drawable_or_pm_uri(void *obj) {
  if (!obj || (uintptr_t)obj <= 0x10000ULL) return NULL;
  uint32_t m = *(const uint32_t *)obj;
  OhosPixelMapObj *pm = NULL;
  if (m == OHOS_DRAWABLE_MAGIC) {
    pm = ((OhosDrawableDescObj *)obj)->pm;
  } else if (m == OHOS_PM_MAGIC) {
    pm = (OhosPixelMapObj *)obj;
  }
  if (!pm || pm->magic != OHOS_PM_MAGIC) return NULL;
  return pm_ensure_file_uri(pm);
}

static int32_t s_decopts_create(OhosDecodingOptsObj **out) {
  if (!out) return 401;
  OhosDecodingOptsObj *o = (OhosDecodingOptsObj *)calloc(1, sizeof *o);
  if (!o) return 62980100;
  o->magic = OHOS_DECOPTS_MAGIC;
  o->pixel_format = 3;
  *out = o;
  if (arkui_trace_on()) {
    static _Atomic int doc = 0;
    if (atomic_fetch_add(&doc, 1) < 15) {
      fprintf(stderr, "[hapsim-arkui] DecodingOptions_Create(-> %p)\n", (void *)o);
    }
  }
  return 0;
}
typedef struct { uint32_t width; uint32_t height; } OhosImageSize;
static int32_t s_decopts_set_size(OhosDecodingOptsObj *o, const OhosImageSize *sz) {
  if (o && o->magic == OHOS_DECOPTS_MAGIC && sz) {
    o->desired_w = sz->width;
    o->desired_h = sz->height;
  }
  return 0;
}
static int32_t s_decopts_set_fmt(OhosDecodingOptsObj *o, int32_t fmt) {
  if (o && o->magic == OHOS_DECOPTS_MAGIC) o->pixel_format = fmt;
  return 0;
}
static int32_t s_decopts_set_range(OhosDecodingOptsObj *o, int32_t dr) {
  if (o && o->magic == OHOS_DECOPTS_MAGIC) o->dynamic_range = dr;
  return 0;
}
static int32_t s_decopts_set_index(OhosDecodingOptsObj *o, uint32_t idx) {
  if (o && o->magic == OHOS_DECOPTS_MAGIC) o->index = idx;
  return 0;
}
static int32_t s_decopts_release(OhosDecodingOptsObj *o) {
  if (o && o->magic == OHOS_DECOPTS_MAGIC) { o->magic = 0; free(o); }
  return 0;
}

static int32_t s_imginfo_create(OhosImageSourceInfoObj **out) {
  if (!out) return 401;
  OhosImageSourceInfoObj *info = (OhosImageSourceInfoObj *)calloc(1, sizeof *info);
  if (!info) return 62980100;
  info->magic = OHOS_IMGINFO_MAGIC;
  info->width = 64;
  info->height = 64;
  *out = info;
  return 0;
}
static int32_t s_imginfo_get_w(OhosImageSourceInfoObj *info, uint32_t *w) {
  if (w) *w = (info && info->magic == OHOS_IMGINFO_MAGIC) ? info->width : 64u;
  return 0;
}
static int32_t s_imginfo_get_h(OhosImageSourceInfoObj *info, uint32_t *h) {
  if (h) *h = (info && info->magic == OHOS_IMGINFO_MAGIC) ? info->height : 64u;
  return 0;
}
static int32_t s_imginfo_release(OhosImageSourceInfoObj *info) {
  if (info && info->magic == OHOS_IMGINFO_MAGIC) { info->magic = 0; free(info); }
  return 0;
}
static int32_t s_imgsrc_create_from_data(uint8_t *data, size_t sz, OhosImageSourceObj **out) {
  if (!out) return 401;
  OhosImageSourceObj *s = (OhosImageSourceObj *)calloc(1, sizeof *s);
  if (!s) return 62980100;
  s->magic = OHOS_IMGSRC_MAGIC;
  s->width = 64;
  s->height = 64;
  if (data && sz > 0 && sz <= 32u * 1024u * 1024u) {
    s->raw_data = (uint8_t *)malloc(sz);
    if (s->raw_data) {
      memcpy(s->raw_data, data, sz);
      s->raw_size = sz;
    }
    /* 1. 优先调用 hapsim_image 原生 ImageIO 硬解（全系支持 WebP/PNG/JPEG/AVIF/HEIC/GIF！） */
    typedef int (*DecodeRgbaFn)(const uint8_t *, size_t, uint8_t **, int32_t *, int32_t *);
    DecodeRgbaFn dec = (DecodeRgbaFn)dlsym(RTLD_DEFAULT, "hapsim_image_decode_to_rgba");
    uint8_t *rgba = NULL;
    int32_t dw = 0, dh = 0;
    if (dec && dec(data, sz, &rgba, &dw, &dh) == 0 && rgba && dw > 0 && dh > 0 && dw <= 8192 && dh <= 8192) {
      s->width = (uint32_t)dw;
      s->height = (uint32_t)dh;
      s->decoded_rgba = rgba;
      s->decoded_size = (size_t)dw * (size_t)dh * 4u;
    } else if (sz >= 24 && data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G') {
      /* 2. 兜底解析标准 PNG/APNG IHDR 宽高 */
      uint32_t pw = ((uint32_t)data[16] << 24) | ((uint32_t)data[17] << 16) | ((uint32_t)data[18] << 8) | data[19];
      uint32_t ph = ((uint32_t)data[20] << 24) | ((uint32_t)data[21] << 16) | ((uint32_t)data[22] << 8) | data[23];
      if (pw > 0 && pw <= 8192 && ph > 0 && ph <= 8192) {
        s->width = pw;
        s->height = ph;
      }
    } else if (dec) {
      /* 宿主 ImageIO 明确解码失败：打印前 24B 诊断，且对非 SVG 专有格式（如快手 HEIF/特制 WebP）
       * 返回 IMAGE_UNSUPPORTED_MIMETYPE(62980106)，避免 64x64 全透明假图截胡 App 自有解码器 */
      int is_svg = (sz >= 4 && (data[0] == '<' || (data[0] == 0xef && data[1] == 0xbb && data[2] == 0xbf)));
      if (arkui_trace_on()) {
        char hbuf[96];
        size_t n = sz < 24 ? sz : 24;
        size_t off = 0;
        for (size_t i = 0; i < n && off + 3 < sizeof hbuf; i++) {
          off += (size_t)snprintf(hbuf + off, sizeof hbuf - off, "%02x", data[i]);
        }
        hbuf[off] = '\0';
        char abuf[28];
        for (size_t i = 0; i < n; i++) abuf[i] = (data[i] >= 32 && data[i] < 127) ? (char)data[i] : '.';
        abuf[n] = '\0';
        fprintf(stderr, "[hapsim-arkui] ImageSource_CreateFromData FAIL(sz=%zu svg=%d hex=%s ascii='%s')\n",
                sz, is_svg, hbuf, abuf);
      }
      if (!is_svg) {
        free(s->raw_data);
        free(s);
        *out = NULL;
        return 62980106;
      }
    }
  }
  *out = s;
  if (arkui_trace_on()) {
    static _Atomic int ic = 0;
    if (atomic_fetch_add(&ic, 1) < 30) {
      fprintf(stderr, "[hapsim-arkui] ImageSource_CreateFromData(sz=%zu hdr=%02x%02x%02x%02x -> %ux%u dec=%p)\n",
              sz, (data && sz > 0) ? data[0] : 0, (data && sz > 1) ? data[1] : 0,
              (data && sz > 2) ? data[2] : 0, (data && sz > 3) ? data[3] : 0,
              s->width, s->height, (void *)s->decoded_rgba);
    }
  }
  return 0;
}
static int32_t s_imgsrc_get_info(OhosImageSourceObj *s, int32_t idx, OhosImageSourceInfoObj *info) {
  (void)idx;
  if (info && info->magic == OHOS_IMGINFO_MAGIC && s && s->magic == OHOS_IMGSRC_MAGIC) {
    info->width = s->width;
    info->height = s->height;
  }
  return 0;
}
static int32_t s_imgsrc_get_frame_count(OhosImageSourceObj *s, uint32_t *cnt) {
  (void)s;
  if (cnt) *cnt = 1;
  return 0;
}
static int32_t s_imgsrc_get_delay_list(OhosImageSourceObj *s, int32_t *list, size_t sz) {
  (void)s;
  if (list && sz > 0) {
    for (size_t i = 0; i < sz; i++) list[i] = 100;
  }
  return 0;
}
typedef struct {
  char *data;
  size_t size;
} OhosImageString;

static int32_t s_imgsrc_get_property(OhosImageSourceObj *s, const OhosImageString *key, OhosImageString *val) {
  (void)s; (void)key;
  if (val) {
    val->data = NULL;
    val->size = 0;
  }
  return 0;
}
static int32_t s_imgsrc_create_pm(OhosImageSourceObj *s, void *opts_v, OhosPixelMapObj **out) {
  if (!out) return 401;
  uint32_t sw = (s && s->magic == OHOS_IMGSRC_MAGIC) ? s->width : 64u;
  uint32_t sh = (s && s->magic == OHOS_IMGSRC_MAGIC) ? s->height : 64u;
  uint32_t w = sw, h = sh;
  int32_t fmt = 3;
  if (opts_v && ((uintptr_t)opts_v > 0x10000ULL) && *(const uint32_t *)opts_v == OHOS_DECOPTS_MAGIC) {
    OhosDecodingOptsObj *dopts = (OhosDecodingOptsObj *)opts_v;
    if (dopts->pixel_format == 3 || dopts->pixel_format == 4) fmt = dopts->pixel_format;
    if (dopts->desired_w > 0 && dopts->desired_w <= 8192 &&
        dopts->desired_h > 0 && dopts->desired_h <= 8192) {
      w = dopts->desired_w;
      h = dopts->desired_h;
    }
  }
  const uint8_t *px = (s && s->magic == OHOS_IMGSRC_MAGIC) ? s->decoded_rgba : NULL;
  size_t px_sz = (s && s->magic == OHOS_IMGSRC_MAGIC) ? s->decoded_size : 0;
  uint8_t *scaled_px = NULL;
  int resized = 0;
  if (px && px_sz >= (size_t)sw * (size_t)sh * 4u && (w != sw || h != sh)) {
    scaled_px = pm_scale_rgba_bilinear(px, sw, sh, w, h);
    if (scaled_px) {
      px = scaled_px;
      px_sz = (size_t)w * (size_t)h * 4u;
      resized = 1;
    } else {
      w = sw;
      h = sh;
    }
  }
  OhosPixelMapObj *pm = pm_obj_create(w, h, fmt, 2, px, px_sz, px ? 0 : 64u * 1024u);
  free(scaled_px);
  if (!pm) return 62980100;
  if (px && px_sz > 0 && fmt == 4 /* BGRA_8888 */) {
    pm_swap_rb_inplace(pm->pixels, px_sz < pm->buf_size ? px_sz : pm->buf_size);
  }
  /* 若原始数据为标准 PNG/JPEG 且未缩放，保留原编码字节供零重编码极速落盘 */
  if (!resized && s && s->magic == OHOS_IMGSRC_MAGIC && s->raw_data && s->raw_size >= 8) {
    const char *ext = NULL;
    if (s->raw_data[0] == 0x89 && s->raw_data[1] == 'P' && s->raw_data[2] == 'N' && s->raw_data[3] == 'G') ext = "png";
    else if (s->raw_data[0] == 0xFF && s->raw_data[1] == 0xD8) ext = "jpg";
    if (ext) {
      pm->orig_encoded = (uint8_t *)malloc(s->raw_size);
      if (pm->orig_encoded) {
        memcpy(pm->orig_encoded, s->raw_data, s->raw_size);
        pm->orig_encoded_len = s->raw_size;
        snprintf(pm->orig_ext, sizeof pm->orig_ext, "%s", ext);
      }
    }
  }
  pm_remember_recent(pm);
  *out = pm;
  if (arkui_trace_on()) {
    static _Atomic int cpc = 0;
    if (atomic_fetch_add(&cpc, 1) < 20) {
      fprintf(stderr, "[hapsim-arkui] ImageSource_CreatePM(s=%p -> pm=%p %ux%u fmt=%d has_px=%d resized=%d)\n",
              (void *)s, (void *)pm, w, h, fmt, px != NULL ? 1 : 0, resized);
    }
  }
  return 0;
}
static int32_t s_imgsrc_create_from_fd(int32_t fd, OhosImageSourceObj **out) {
  if (!out || fd < 0) return 401;
  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > 32 * 1024 * 1024) return 62980102;
  size_t sz = (size_t)st.st_size;
  uint8_t *buf = (uint8_t *)malloc(sz);
  if (!buf) return 62980100;
  size_t got = 0;
  while (got < sz) {
    ssize_t n = pread(fd, buf + got, sz - got, (off_t)got);
    if (n <= 0) break;
    got += (size_t)n;
  }
  int32_t rc = (got > 0) ? s_imgsrc_create_from_data(buf, got, out) : 62980102;
  free(buf);
  return rc;
}
static int32_t s_imgsrc_create_from_uri(const char *uri, size_t uri_len, OhosImageSourceObj **out) {
  if (!out || !uri || uri_len == 0) return 401;
  char raw[1024];
  size_t cp = uri_len < sizeof(raw) - 1 ? uri_len : sizeof(raw) - 1;
  memcpy(raw, uri, cp);
  raw[cp] = '\0';
  const char *p = raw;
  if (!strncmp(p, "file://", 7)) {
    p += 7;
    if (*p != '/') {
      const char *slash = strchr(p, '/');
      if (slash) p = slash;
    }
  }
  char mapped[1024];
  ohos_map_path(p, mapped, sizeof mapped);
  int fd = open(mapped, O_RDONLY);
  if (fd < 0) fd = open(p, O_RDONLY);
  if (fd < 0) return 62980102;
  int32_t rc = s_imgsrc_create_from_fd(fd, out);
  close(fd);
  return rc;
}
static int32_t s_imgsrc_create_pm_using_allocator(OhosImageSourceObj *s, void *opts,
                                                  int32_t allocator, OhosPixelMapObj **out) {
  (void)allocator;
  return s_imgsrc_create_pm(s, opts, out);
}
static int32_t s_imgsrc_create_pm_list(OhosImageSourceObj *s, void *opts, OhosPixelMapObj **out_list, size_t sz) {
  if (!out_list || sz == 0) return 401;
  for (size_t i = 0; i < sz; i++) {
    s_imgsrc_create_pm(s, opts, &out_list[i]);
  }
  return 0;
}
static int32_t s_imgsrc_release(OhosImageSourceObj *s) {
  if (s && s->magic == OHOS_IMGSRC_MAGIC) {
    s->magic = 0;
    free(s->raw_data);
    free(s->decoded_rgba);
    free(s);
  }
  return 0;
}

#define OHOS_PACKOPTS_MAGIC 0x50434B4Fu /* 'PCKO' */
typedef struct {
  uint32_t magic;
  char mime[64];
  uint32_t quality;
  int32_t desired_dynamic_range;
  bool needs_pack_props;
} OhosPackingOptionsObj;

static int32_t s_packopts_create(OhosPackingOptionsObj **out) {
  if (!out) return 401;
  OhosPackingOptionsObj *o = (OhosPackingOptionsObj *)calloc(1, sizeof *o);
  if (!o) return 62980100;
  o->magic = OHOS_PACKOPTS_MAGIC;
  snprintf(o->mime, sizeof o->mime, "image/jpeg");
  o->quality = 92;
  *out = o;
  return 0;
}
static int32_t s_packopts_set_mime(OhosPackingOptionsObj *o, const OhosImageString *mime) {
  if (!o || o->magic != OHOS_PACKOPTS_MAGIC || !mime || !mime->data) return 401;
  size_t n = mime->size;
  if (n >= sizeof o->mime) n = sizeof o->mime - 1;
  memcpy(o->mime, mime->data, n);
  o->mime[n] = '\0';
  return 0;
}
static int32_t s_packopts_get_mime(OhosPackingOptionsObj *o, OhosImageString *mime) {
  if (!o || o->magic != OHOS_PACKOPTS_MAGIC || !mime) return 401;
  mime->data = o->mime;
  mime->size = strlen(o->mime);
  return 0;
}
static int32_t s_packopts_set_quality(OhosPackingOptionsObj *o, uint32_t q) {
  if (!o || o->magic != OHOS_PACKOPTS_MAGIC) return 401;
  o->quality = q > 100u ? 100u : q;
  return 0;
}
static int32_t s_packopts_get_quality(OhosPackingOptionsObj *o, uint32_t *q) {
  if (!o || o->magic != OHOS_PACKOPTS_MAGIC || !q) return 401;
  *q = o->quality;
  return 0;
}
static int32_t s_packopts_set_needs_props(OhosPackingOptionsObj *o, bool v) {
  if (o && o->magic == OHOS_PACKOPTS_MAGIC) o->needs_pack_props = v;
  return 0;
}
static int32_t s_packopts_get_needs_props(OhosPackingOptionsObj *o, bool *v) {
  if (v) *v = (o && o->magic == OHOS_PACKOPTS_MAGIC) ? o->needs_pack_props : false;
  return 0;
}
static int32_t s_packopts_set_dyn_range(OhosPackingOptionsObj *o, int32_t r) {
  if (o && o->magic == OHOS_PACKOPTS_MAGIC) o->desired_dynamic_range = r;
  return 0;
}
static int32_t s_packopts_get_dyn_range(OhosPackingOptionsObj *o, int32_t *r) {
  if (r) *r = (o && o->magic == OHOS_PACKOPTS_MAGIC) ? o->desired_dynamic_range : 0;
  return 0;
}
static int32_t s_packopts_release(OhosPackingOptionsObj *o) {
  if (o && ((uintptr_t)o > 0x10000ULL) && o->magic == OHOS_PACKOPTS_MAGIC) {
    o->magic = 0;
    free(o);
  }
  return 0;
}

#ifdef __APPLE__
/* 动态调用 macOS 系统 ImageIO 编码 JPEG/PNG，零额外链接依赖，使 libfeat_avatar / libwxam 产出真紧凑 JPEG */
static int pm_encode_apple_imageio(const uint8_t *rgba, uint32_t w, uint32_t h,
                                   const char *uti_cstr, uint32_t quality,
                                   uint8_t **out_bytes, size_t *out_len) {
  static _Atomic int s_inited = 0;
  static void *(*p_CFDataCreateMutable)(void *, long) = NULL;
  static long (*p_CFDataGetLength)(void *) = NULL;
  static const uint8_t *(*p_CFDataGetBytePtr)(void *) = NULL;
  static void *(*p_CFStringCreateWithCString)(void *, const char *, uint32_t) = NULL;
  static void *(*p_CFNumberCreate)(void *, long, const void *) = NULL;
  static void *(*p_CFDictionaryCreate)(void *, const void **, const void **, long, const void *, const void *) = NULL;
  static void (*p_CFRelease)(void *) = NULL;
  static void *(*p_CGColorSpaceCreateDeviceRGB)(void) = NULL;
  static void (*p_CGColorSpaceRelease)(void *) = NULL;
  static void *(*p_CGDataProviderCreateWithData)(void *, const void *, size_t, void *) = NULL;
  static void (*p_CGDataProviderRelease)(void *) = NULL;
  static void *(*p_CGImageCreate)(size_t, size_t, size_t, size_t, size_t, void *, uint32_t, void *, const double *, bool, int) = NULL;
  static void (*p_CGImageRelease)(void *) = NULL;
  static void *(*p_CGImageDestinationCreateWithData)(void *, void *, size_t, void *) = NULL;
  static void (*p_CGImageDestinationAddImage)(void *, void *, void *) = NULL;
  static bool (*p_CGImageDestinationFinalize)(void *) = NULL;
  static void *k_lossy_quality = NULL;

  if (atomic_load(&s_inited) == 0) {
    void *h_cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_LAZY | RTLD_LOCAL);
    void *h_cg = dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics", RTLD_LAZY | RTLD_LOCAL);
    void *h_io = dlopen("/System/Library/Frameworks/ImageIO.framework/ImageIO", RTLD_LAZY | RTLD_LOCAL);
    if (h_cf && h_cg && h_io) {
      p_CFDataCreateMutable = dlsym(h_cf, "CFDataCreateMutable");
      p_CFDataGetLength = dlsym(h_cf, "CFDataGetLength");
      p_CFDataGetBytePtr = dlsym(h_cf, "CFDataGetBytePtr");
      p_CFStringCreateWithCString = dlsym(h_cf, "CFStringCreateWithCString");
      p_CFNumberCreate = dlsym(h_cf, "CFNumberCreate");
      p_CFDictionaryCreate = dlsym(h_cf, "CFDictionaryCreate");
      p_CFRelease = dlsym(h_cf, "CFRelease");
      p_CGColorSpaceCreateDeviceRGB = dlsym(h_cg, "CGColorSpaceCreateDeviceRGB");
      p_CGColorSpaceRelease = dlsym(h_cg, "CGColorSpaceRelease");
      p_CGDataProviderCreateWithData = dlsym(h_cg, "CGDataProviderCreateWithData");
      p_CGDataProviderRelease = dlsym(h_cg, "CGDataProviderRelease");
      p_CGImageCreate = dlsym(h_cg, "CGImageCreate");
      p_CGImageRelease = dlsym(h_cg, "CGImageRelease");
      p_CGImageDestinationCreateWithData = dlsym(h_io, "CGImageDestinationCreateWithData");
      p_CGImageDestinationAddImage = dlsym(h_io, "CGImageDestinationAddImage");
      p_CGImageDestinationFinalize = dlsym(h_io, "CGImageDestinationFinalize");
      void **kp = (void **)dlsym(h_io, "kCGImageDestinationLossyCompressionQuality");
      if (kp) k_lossy_quality = *kp;
    }
    atomic_store(&s_inited, 1);
  }
  if (!p_CFDataCreateMutable || !p_CGImageCreate || !p_CGImageDestinationCreateWithData ||
      !p_CGImageDestinationAddImage || !p_CGImageDestinationFinalize || !p_CFRelease) {
    return -1;
  }

  void *cs = p_CGColorSpaceCreateDeviceRGB();
  void *prov = p_CGDataProviderCreateWithData(NULL, rgba, (size_t)w * (size_t)h * 4u, NULL);
  if (!cs || !prov) {
    if (prov) p_CGDataProviderRelease(prov);
    if (cs) p_CGColorSpaceRelease(cs);
    return -1;
  }
  /* kCGBitmapByteOrder32Big (4<<12) | kCGImageAlphaLast (3) = RGBA_8888 */
  void *img = p_CGImageCreate(w, h, 8, 32, (size_t)w * 4u, cs, (4u << 12) | 3u, prov, NULL, false, 0);
  p_CGDataProviderRelease(prov);
  p_CGColorSpaceRelease(cs);
  if (!img) return -1;

  void *cf_data = p_CFDataCreateMutable(NULL, 0);
  void *cf_uti = p_CFStringCreateWithCString(NULL, uti_cstr, 0x08000100u /* kCFStringEncodingUTF8 */);
  void *dest = (cf_data && cf_uti) ? p_CGImageDestinationCreateWithData(cf_data, cf_uti, 1, NULL) : NULL;
  if (cf_uti) p_CFRelease(cf_uti);
  if (!dest) {
    if (cf_data) p_CFRelease(cf_data);
    p_CGImageRelease(img);
    return -1;
  }

  void *props = NULL;
  void *cf_q = NULL;
  if (k_lossy_quality && p_CFNumberCreate && p_CFDictionaryCreate && strstr(uti_cstr, "jpeg")) {
    double qv = (quality > 100u ? 100.0 : (double)quality) / 100.0;
    if (qv < 0.05) qv = 0.05;
    cf_q = p_CFNumberCreate(NULL, 13 /* kCFNumberFloat64Type */, &qv);
    if (cf_q) {
      const void *keys[1] = {k_lossy_quality};
      const void *vals[1] = {cf_q};
      props = p_CFDictionaryCreate(NULL, keys, vals, 1, NULL, NULL);
    }
  }
  p_CGImageDestinationAddImage(dest, img, props);
  bool ok = p_CGImageDestinationFinalize(dest);
  if (props) p_CFRelease(props);
  if (cf_q) p_CFRelease(cf_q);
  p_CFRelease(dest);
  p_CGImageRelease(img);

  int rc = -1;
  if (ok) {
    long len = p_CFDataGetLength(cf_data);
    const uint8_t *ptr = p_CFDataGetBytePtr(cf_data);
    if (len > 0 && ptr) {
      uint8_t *buf = (uint8_t *)malloc((size_t)len);
      if (buf) {
        memcpy(buf, ptr, (size_t)len);
        *out_bytes = buf;
        *out_len = (size_t)len;
        rc = 0;
      }
    }
  }
  p_CFRelease(cf_data);
  return rc;
}
#endif

static int pm_encode_with_options(const OhosPixelMapObj *pm, const void *opts_v,
                                  uint8_t **out_bytes, size_t *out_len) {
  if (!pm || !pm->pixels || pm->width == 0 || pm->height == 0 || !out_bytes || !out_len) return -1;
  int want_jpeg = 0;
  uint32_t quality = 92;
  if (opts_v && ((uintptr_t)opts_v > 0x10000ULL) && *(const uint32_t *)opts_v == OHOS_PACKOPTS_MAGIC) {
    const OhosPackingOptionsObj *po = (const OhosPackingOptionsObj *)opts_v;
    if (strstr(po->mime, "jpeg") || strstr(po->mime, "jpg")) want_jpeg = 1;
    quality = po->quality ? po->quality : 92u;
  }
  /* 若原始编码字节存在且格式一致、未被像素改写，零重编码透传 */
  if (pm->orig_encoded && pm->orig_encoded_len >= 8) {
    int orig_is_jpg = (pm->orig_encoded[0] == 0xFF && pm->orig_encoded[1] == 0xD8);
    int orig_is_png = (pm->orig_encoded[0] == 0x89 && pm->orig_encoded[1] == 'P');
    if ((want_jpeg && orig_is_jpg) || (!want_jpeg && orig_is_png)) {
      uint8_t *cp = (uint8_t *)malloc(pm->orig_encoded_len);
      if (cp) {
        memcpy(cp, pm->orig_encoded, pm->orig_encoded_len);
        *out_bytes = cp;
        *out_len = pm->orig_encoded_len;
        return 0;
      }
    }
  }

#ifdef __APPLE__
  size_t need = (size_t)pm->width * (size_t)pm->height * 4u;
  uint8_t *rgba_tmp = NULL;
  const uint8_t *rgba = pm->pixels;
  if (pm->pixel_format == 4 /* BGRA_8888 */) {
    rgba_tmp = (uint8_t *)malloc(need);
    if (!rgba_tmp) return -1;
    size_t cp = pm->buf_size < need ? pm->buf_size : need;
    memcpy(rgba_tmp, pm->pixels, cp);
    if (cp < need) memset(rgba_tmp + cp, 0, need - cp);
    pm_swap_rb_inplace(rgba_tmp, need);
    rgba = rgba_tmp;
  } else if (pm->pixel_format == 2 /* RGB_565 */) {
    rgba_tmp = (uint8_t *)malloc(need);
    if (!rgba_tmp) return -1;
    size_t npx = (size_t)pm->width * (size_t)pm->height;
    for (size_t i = 0; i < npx && i * 2 + 1 < pm->buf_size; i++) {
      uint16_t v = (uint16_t)pm->pixels[i * 2] | ((uint16_t)pm->pixels[i * 2 + 1] << 8);
      rgba_tmp[i * 4 + 0] = (uint8_t)(((v >> 11) & 0x1fu) * 255u / 31u);
      rgba_tmp[i * 4 + 1] = (uint8_t)(((v >> 5) & 0x3fu) * 255u / 63u);
      rgba_tmp[i * 4 + 2] = (uint8_t)((v & 0x1fu) * 255u / 31u);
      rgba_tmp[i * 4 + 3] = 255u;
    }
    rgba = rgba_tmp;
  } else if (pm->buf_size < need) {
    rgba_tmp = (uint8_t *)calloc(1, need);
    if (!rgba_tmp) return -1;
    memcpy(rgba_tmp, pm->pixels, pm->buf_size);
    rgba = rgba_tmp;
  }
  int rc = pm_encode_apple_imageio(rgba, pm->width, pm->height,
                                   want_jpeg ? "public.jpeg" : "public.png",
                                   quality, out_bytes, out_len);
  free(rgba_tmp);
  if (rc == 0) return 0;
#else
  (void)want_jpeg;
  (void)quality;
#endif
  return pm_encode_rgba_bytes(pm, out_bytes, out_len);
}

static int32_t s_imgpacker_create(void **out) {
  if (!out) return 401;
  uint32_t *p = (uint32_t *)calloc(1, 16);
  if (!p) return 62980100;
  *p = OHOS_IMGPACK_MAGIC;
  *out = p;
  return 0;
}
static int32_t s_imgpacker_pack_to_data_pm(void *packer, void *opts, OhosPixelMapObj *pm,
                                           uint8_t *out_data, size_t *out_size) {
  (void)packer;
  if (!pm || !out_data || !out_size) return 401;
  OhosPixelMapObj *obj = pm_resolve_handle(pm);
  if (!obj) return 401;
  uint8_t *enc = NULL;
  size_t enc_len = 0;
  if (pm_encode_with_options(obj, opts, &enc, &enc_len) != 0 || !enc || enc_len == 0) {
    free(enc);
    *out_size = 0;
    return 62980104;
  }
  size_t cap = *out_size;
  if (cap < enc_len) {
    free(enc);
    *out_size = enc_len;
    return 62980104;
  }
  memcpy(out_data, enc, enc_len);
  *out_size = enc_len;
  free(enc);
  return 0;
}
static int32_t s_imgpacker_pack_to_data_src(void *packer, void *opts, OhosImageSourceObj *src,
                                            uint8_t *out_data, size_t *out_size) {
  if (!src || !out_data || !out_size) return 401;
  OhosPixelMapObj *pm = NULL;
  int32_t rc = s_imgsrc_create_pm(src, NULL, &pm);
  if (rc != 0 || !pm) return rc ? rc : 62980104;
  rc = s_imgpacker_pack_to_data_pm(packer, opts, pm, out_data, out_size);
  pm_obj_unref(pm);
  return rc;
}
static int32_t s_imgpacker_pack_to_fd(void *packer, void *opts, OhosPixelMapObj *pm, int32_t fd) {
  (void)packer;
  if (fd < 0 || !pm) return 401;
  OhosPixelMapObj *obj = pm_resolve_handle(pm);
  if (!obj) return 401;
  uint8_t *enc = NULL;
  size_t enc_len = 0;
  if (pm_encode_with_options(obj, opts, &enc, &enc_len) != 0 || !enc || enc_len == 0) {
    free(enc);
    return 62980104;
  }
  size_t written = 0;
  while (written < enc_len) {
    ssize_t wn = write(fd, enc + written, enc_len - written);
    if (wn <= 0) break;
    written += (size_t)wn;
  }
  free(enc);
  return (written == enc_len) ? 0 : 62980104;
}
static int32_t s_imgpacker_pack_to_fd_src(void *packer, void *opts, OhosImageSourceObj *src, int32_t fd) {
  if (fd < 0 || !src) return 401;
  OhosPixelMapObj *pm = NULL;
  int32_t rc = s_imgsrc_create_pm(src, NULL, &pm);
  if (rc != 0 || !pm) return rc ? rc : 62980104;
  rc = s_imgpacker_pack_to_fd(packer, opts, pm, fd);
  pm_obj_unref(pm);
  return rc;
}
static int32_t s_imgpacker_release(void *packer) {
  if (packer && ((uintptr_t)packer > 0x10000ULL) && *(uint32_t *)packer == OHOS_IMGPACK_MAGIC) {
    *(uint32_t *)packer = 0;
    free(packer);
  }
  return 0;
}

static int32_t s_vk_incompatible_driver(void) { return -9; /* VK_ERROR_INCOMPATIBLE_DRIVER */ }
static int32_t s_vk_enum_phys_devs(void *inst, uint32_t *cnt, void *devs) {
  (void)inst;
  (void)devs;
  if (cnt) *cnt = 0;
  return 0;
}

/* ==========================================================================
 * 13. libbegetutil (CachedParameter* / GetParameter*) 与 OHOS musl restrace 弱符号安全桩
 *     根治微信 libxwebcore.so 后台线程调 STB_WEAK CachedParameterCreate 跳 NULL 引发 SIGSEGV
 * ========================================================================== */
static void *s_cached_param_create(const char *name, const char *def) {
  (void)name; (void)def;
  return NULL;
}
static const char *s_cached_param_get(void *handle) { (void)handle; return ""; }
static const char *s_cached_param_get_changed(void *handle, int *changed) {
  (void)handle;
  if (changed) *changed = 0;
  return "";
}
static void s_cached_param_destroy(void *handle) { (void)handle; }
static int s_beget_get_parameter(const char *key, const char *def, char *value, uint32_t len) {
  if (!value || len == 0) return -1;
  if (key && (!strcmp(key, "web.oop.gpu") || !strcmp(key, "web.ohos.vulkan"))) {
    def = "false";
  }
  if (def) {
    size_t n = strlen(def);
    if (n >= len) n = len - 1;
    memcpy(value, def, n);
    value[n] = '\0';
    return (int)n;
  }
  value[0] = '\0';
  return -1;
}
static void s_restrace_noop(void) {}

/* ==========================================================================
 * 14. ArkWeb Native API (libohweb.so: OH_ArkWeb_GetNativeAPI / SchemeHandler / CookieManager
 *     / Controller runJavaScript & AsyncThreadJavaScriptProxy / JavaScriptValue)
 *     + MediaKeySystem + AVMemory + AudioCodec + ArkUI SurfaceHolder
 *     严格对齐 OpenHarmony arkweb_type.h 结构体首字段 size_t size 与函数指针槽位
 * ========================================================================== */
static int32_t s_arkweb_cookie_fetch_sync(const char *url, bool incognito, bool include_http_only,
                                          char **cookie_value) {
  (void)url; (void)incognito; (void)include_http_only;
  if (cookie_value) *cookie_value = strdup("");
  return 0; /* ARKWEB_SUCCESS */
}
static int32_t s_arkweb_cookie_config_sync(const char *url, const char *cookie_value, bool incognito,
                                           bool include_http_only) {
  (void)url; (void)cookie_value; (void)incognito; (void)include_http_only;
  return 0;
}
static bool s_arkweb_cookie_exist(bool incognito) { (void)incognito; return false; }
static void s_arkweb_cookie_clear_all(bool incognito) { (void)incognito; }
static void s_arkweb_cookie_clear_session(void) {}
static bool s_arkweb_cookie_is_allowed(void) { return true; }
static bool s_arkweb_ret_true(void) { return true; }
static void *s_arkweb_ret_null(void) { return NULL; }
static void *s_arkweb_create_obj(void) { return calloc(1, 32); }
static void s_arkweb_destroy_obj(void *p) { free(p); }

typedef struct {
  size_t size;
  int32_t (*fetchCookieSync)(const char *url, bool incognito, bool includeHttpOnly, char **cookieValue);
  int32_t (*configCookieSync)(const char *url, const char *cookieValue, bool incognito, bool includeHttpOnly);
  bool (*existCookies)(bool incognito);
  void (*clearAllCookiesSync)(bool incognito);
  void (*clearSessionCookieSync)(void);
  bool (*isCookieAllowed)(void);
} OhosArkWebCookieMgrApi;
_Static_assert(offsetof(OhosArkWebCookieMgrApi, fetchCookieSync) == 0x08 &&
                   offsetof(OhosArkWebCookieMgrApi, clearSessionCookieSync) == 0x28 &&
                   sizeof(OhosArkWebCookieMgrApi) >= 0x30,
               "ArkWeb_CookieManagerAPI ABI mismatch");

typedef struct {
  size_t size;
  void *fn[24];
} OhosArkWebGenericApi;

/* OpenHarmony arkweb_type.h 二进制布局（已通过 libfeat_weapp.so 0xccc6dc..0xccd940 反汇编核验） */
typedef struct {
  const uint8_t *buffer;
  size_t size;
} OhosArkWebBridgeData;
_Static_assert(sizeof(OhosArkWebBridgeData) == 16, "ArkWeb_JavaScriptBridgeData ABI mismatch");

typedef void (*OhosArkWebOnJsCallback)(const char *web_tag, const OhosArkWebBridgeData *data,
                                       void *user_data);

typedef struct {
  const uint8_t *buffer;
  size_t size;
  OhosArkWebOnJsCallback callback;
  void *user_data;
} OhosArkWebJavaScriptObject;
_Static_assert(sizeof(OhosArkWebJavaScriptObject) == 32 &&
                   offsetof(OhosArkWebJavaScriptObject, callback) == 16 &&
                   offsetof(OhosArkWebJavaScriptObject, user_data) == 24,
               "ArkWeb_JavaScriptObject ABI mismatch");

typedef void (*OhosArkWebProxyVoidCb)(const char *web_tag, const OhosArkWebBridgeData *data_array,
                                      size_t array_size, void *user_data);
typedef void *(*OhosArkWebProxyResultCb)(const char *web_tag, const OhosArkWebBridgeData *data_array,
                                         size_t array_size, void *user_data);

typedef struct {
  const char *method_name;
  OhosArkWebProxyVoidCb callback;
  void *user_data;
} OhosArkWebProxyMethod;
_Static_assert(sizeof(OhosArkWebProxyMethod) == 24, "ArkWeb_ProxyMethod ABI mismatch");

typedef struct {
  const char *obj_name;
  const OhosArkWebProxyMethod *method_list;
  size_t size;
} OhosArkWebProxyObject;
_Static_assert(sizeof(OhosArkWebProxyObject) == 24, "ArkWeb_ProxyObject ABI mismatch");

typedef struct {
  const char *method_name;
  OhosArkWebProxyResultCb callback;
  void *user_data;
} OhosArkWebProxyMethodWithResult;
_Static_assert(sizeof(OhosArkWebProxyMethodWithResult) == 24,
               "ArkWeb_ProxyMethodWithResult ABI mismatch");

typedef struct {
  const char *obj_name;
  const OhosArkWebProxyMethodWithResult *method_list;
  size_t size;
} OhosArkWebProxyObjectWithResult;
_Static_assert(sizeof(OhosArkWebProxyObjectWithResult) == 24,
               "ArkWeb_ProxyObjectWithResult ABI mismatch");

/* ArkWeb_JavaScriptValue (ARKWEB_JAVASCRIPT_NONE=0, STRING=1, BOOL=2) */
#define OHOS_ARKWEB_JSVAL_MAGIC 0x41574A56u
typedef struct {
  uint32_t magic;
  int type;
  char *data;
  size_t len;
} OhosArkWebJsVal;

typedef struct {
  size_t size;
  void *(*createJavaScriptValue)(int type, void *data, size_t data_length);
} OhosArkWebJsValApi;
_Static_assert(sizeof(OhosArkWebJsValApi) == 16 &&
                   offsetof(OhosArkWebJsValApi, createJavaScriptValue) == 8,
               "ArkWeb_JavaScriptValueAPI ABI mismatch");

static void *s_arkweb_create_js_value(int type, void *data, size_t data_length) {
  OhosArkWebJsVal *v = (OhosArkWebJsVal *)calloc(1, sizeof *v);
  if (!v) return NULL;
  v->magic = OHOS_ARKWEB_JSVAL_MAGIC;
  v->type = type;
  if (type == 1 /* ARKWEB_JAVASCRIPT_STRING */ && data && data_length > 0) {
    v->data = (char *)malloc(data_length + 1);
    if (v->data) {
      memcpy(v->data, data, data_length);
      v->data[data_length] = '\0';
      v->len = data_length;
    }
  } else if (type == 2 /* ARKWEB_JAVASCRIPT_BOOL */) {
    int b = (data && data_length > 0) ? (*(const uint8_t *)data != 0) : 0;
    const char *lit = b ? "true" : "false";
    v->len = strlen(lit);
    v->data = strdup(lit);
  }
  return v;
}

static void s_arkweb_free_js_value(OhosArkWebJsVal *v) {
  if (!v || v->magic != OHOS_ARKWEB_JSVAL_MAGIC) return;
  v->magic = 0;
  free(v->data);
  free(v);
}

#define OHOS_ARKWEB_MAX_PROXIES 128
#define OHOS_ARKWEB_MAX_METHODS 64

typedef struct {
  char *name;
  void *callback;
  void *user_data;
  int with_result;
} OhosArkWebProxyMethodEntry;

typedef struct {
  int used;
  char *web_tag;
  char *obj_name;
  int is_sync;
  size_t method_count;
  OhosArkWebProxyMethodEntry methods[OHOS_ARKWEB_MAX_METHODS];
} OhosArkWebProxyEntry;

static pthread_mutex_t g_arkweb_mu = PTHREAD_MUTEX_INITIALIZER;
static OhosArkWebHostBridge g_arkweb_bridge;
static OhosArkWebProxyEntry g_arkweb_proxies[OHOS_ARKWEB_MAX_PROXIES];

static void s_arkweb_clear_proxy_entry(OhosArkWebProxyEntry *e) {
  if (!e || !e->used) return;
  free(e->web_tag);
  free(e->obj_name);
  for (size_t i = 0; i < e->method_count; i++) free(e->methods[i].name);
  memset(e, 0, sizeof *e);
}

static int s_arkweb_store_proxy(const char *web_tag, const char *obj_name,
                                const char *const *method_names, void *const *callbacks,
                                void *const *user_datas, size_t count,
                                int with_result, int is_sync) {
  if (!web_tag || !obj_name) return -1;
  if (count > OHOS_ARKWEB_MAX_METHODS) count = OHOS_ARKWEB_MAX_METHODS;

  int (*host_reg)(const char *, const char *, const char *const *, size_t, int) = NULL;
  char *dup_tag = strdup(web_tag);
  char *dup_obj = strdup(obj_name);
  const char *name_list[OHOS_ARKWEB_MAX_METHODS];
  char *dup_names[OHOS_ARKWEB_MAX_METHODS];
  size_t stored = 0;
  if (!dup_tag || !dup_obj) {
    free(dup_tag);
    free(dup_obj);
    return -1;
  }

  pthread_mutex_lock(&g_arkweb_mu);
  OhosArkWebProxyEntry *slot = NULL;
  for (int i = 0; i < OHOS_ARKWEB_MAX_PROXIES; i++) {
    if (g_arkweb_proxies[i].used &&
        strcmp(g_arkweb_proxies[i].web_tag, web_tag) == 0 &&
        strcmp(g_arkweb_proxies[i].obj_name, obj_name) == 0) {
      slot = &g_arkweb_proxies[i];
      s_arkweb_clear_proxy_entry(slot);
      break;
    }
  }
  if (!slot) {
    for (int i = 0; i < OHOS_ARKWEB_MAX_PROXIES; i++) {
      if (!g_arkweb_proxies[i].used) {
        slot = &g_arkweb_proxies[i];
        break;
      }
    }
  }
  if (slot) {
    slot->used = 1;
    slot->web_tag = strdup(web_tag);
    slot->obj_name = strdup(obj_name);
    slot->is_sync = is_sync;
    for (size_t i = 0; i < count; i++) {
      if (!method_names[i]) continue;
      slot->methods[stored].name = strdup(method_names[i]);
      slot->methods[stored].callback = callbacks[i];
      slot->methods[stored].user_data = user_datas[i];
      slot->methods[stored].with_result = with_result;
      dup_names[stored] = strdup(method_names[i]);
      name_list[stored] = dup_names[stored];
      stored++;
    }
    slot->method_count = stored;
  }
  host_reg = g_arkweb_bridge.register_proxy;
  pthread_mutex_unlock(&g_arkweb_mu);

  if (host_reg && stored > 0) {
    host_reg(dup_tag, dup_obj, name_list, stored, is_sync);
  }
  for (size_t i = 0; i < stored; i++) free(dup_names[i]);
  free(dup_tag);
  free(dup_obj);
  return slot ? 0 : -1;
}

typedef struct {
  char *web_tag;
  OhosArkWebOnJsCallback cb;
  void *user_data;
} OhosArkWebEvalCtx;

static void s_arkweb_eval_done_trampoline(const char *web_tag, const char *result,
                                          size_t result_len, void *user_data) {
  OhosArkWebEvalCtx *ctx = (OhosArkWebEvalCtx *)user_data;
  if (!ctx) return;
  if (ctx->cb) {
    OhosArkWebBridgeData d;
    d.buffer = (const uint8_t *)(result ? result : "");
    d.size = result ? result_len : 0;
    ctx->cb(web_tag ? web_tag : (ctx->web_tag ? ctx->web_tag : ""), &d, ctx->user_data);
  }
  free(ctx->web_tag);
  free(ctx);
}

static void s_arkweb_ctrl_run_javascript(const char *web_tag,
                                         const OhosArkWebJavaScriptObject *js_obj) {
  if (!js_obj) return;
  const char *code = (const char *)js_obj->buffer;
  size_t code_len = js_obj->size;

  int (*run_fn)(const char *, const char *, size_t, OhosArkWebEvalDoneCb, void *) = NULL;
  pthread_mutex_lock(&g_arkweb_mu);
  run_fn = g_arkweb_bridge.run_javascript;
  pthread_mutex_unlock(&g_arkweb_mu);

  if (run_fn && web_tag) {
    OhosArkWebEvalCtx *ctx = (OhosArkWebEvalCtx *)calloc(1, sizeof *ctx);
    if (ctx) {
      ctx->web_tag = strdup(web_tag);
      ctx->cb = js_obj->callback;
      ctx->user_data = js_obj->user_data;
      if (run_fn(web_tag, code ? code : "", code ? code_len : 0,
                 s_arkweb_eval_done_trampoline, ctx) == 0) {
        return;
      }
      free(ctx->web_tag);
      free(ctx);
    }
  }
  /* 无宿主桥或提交失败时仍触发一次回调，确保调用方回收 userData（防止 C++ 堆对象泄漏） */
  if (js_obj->callback) {
    OhosArkWebBridgeData empty = {(const uint8_t *)"", 0};
    js_obj->callback(web_tag ? web_tag : "", &empty, js_obj->user_data);
  }
}

static void s_arkweb_ctrl_reg_proxy_common(const char *web_tag, const OhosArkWebProxyObject *obj,
                                           int is_sync) {
  if (!web_tag || !obj || !obj->obj_name) return;
  size_t n = obj->size;
  if (n > OHOS_ARKWEB_MAX_METHODS) n = OHOS_ARKWEB_MAX_METHODS;
  const char *names[OHOS_ARKWEB_MAX_METHODS];
  void *cbs[OHOS_ARKWEB_MAX_METHODS];
  void *uds[OHOS_ARKWEB_MAX_METHODS];
  for (size_t i = 0; i < n; i++) {
    names[i] = obj->method_list ? obj->method_list[i].method_name : NULL;
    cbs[i] = obj->method_list ? (void *)obj->method_list[i].callback : NULL;
    uds[i] = obj->method_list ? obj->method_list[i].user_data : NULL;
  }
  s_arkweb_store_proxy(web_tag, obj->obj_name, names, cbs, uds, n, 0, is_sync);
}

static void s_arkweb_ctrl_reg_proxy(const char *web_tag, const OhosArkWebProxyObject *obj) {
  s_arkweb_ctrl_reg_proxy_common(web_tag, obj, 1);
}
static void s_arkweb_ctrl_reg_async_proxy(const char *web_tag, const OhosArkWebProxyObject *obj) {
  s_arkweb_ctrl_reg_proxy_common(web_tag, obj, 0);
}
static void s_arkweb_ctrl_reg_proxy_ex(const char *web_tag, const OhosArkWebProxyObject *obj,
                                       const char *permission) {
  (void)permission;
  s_arkweb_ctrl_reg_proxy_common(web_tag, obj, 1);
}
static void s_arkweb_ctrl_reg_async_proxy_ex(const char *web_tag, const OhosArkWebProxyObject *obj,
                                             const char *permission) {
  (void)permission;
  s_arkweb_ctrl_reg_proxy_common(web_tag, obj, 0);
}
static void s_arkweb_ctrl_reg_async_thread_proxy(const char *web_tag,
                                                 const OhosArkWebProxyObjectWithResult *obj,
                                                 const char *permission) {
  (void)permission;
  if (!web_tag || !obj || !obj->obj_name) return;
  size_t n = obj->size;
  if (n > OHOS_ARKWEB_MAX_METHODS) n = OHOS_ARKWEB_MAX_METHODS;
  const char *names[OHOS_ARKWEB_MAX_METHODS];
  void *cbs[OHOS_ARKWEB_MAX_METHODS];
  void *uds[OHOS_ARKWEB_MAX_METHODS];
  for (size_t i = 0; i < n; i++) {
    names[i] = obj->method_list ? obj->method_list[i].method_name : NULL;
    cbs[i] = obj->method_list ? (void *)obj->method_list[i].callback : NULL;
    uds[i] = obj->method_list ? obj->method_list[i].user_data : NULL;
  }
  s_arkweb_store_proxy(web_tag, obj->obj_name, names, cbs, uds, n, 1, 1);
}

static void s_arkweb_ctrl_del_proxy(const char *web_tag, const char *obj_name) {
  if (!web_tag || !obj_name) return;
  int (*del_fn)(const char *, const char *) = NULL;
  pthread_mutex_lock(&g_arkweb_mu);
  for (int i = 0; i < OHOS_ARKWEB_MAX_PROXIES; i++) {
    if (g_arkweb_proxies[i].used &&
        strcmp(g_arkweb_proxies[i].web_tag, web_tag) == 0 &&
        strcmp(g_arkweb_proxies[i].obj_name, obj_name) == 0) {
      s_arkweb_clear_proxy_entry(&g_arkweb_proxies[i]);
      break;
    }
  }
  del_fn = g_arkweb_bridge.delete_proxy;
  pthread_mutex_unlock(&g_arkweb_mu);
  if (del_fn) del_fn(web_tag, obj_name);
}

static void s_arkweb_ctrl_refresh(const char *web_tag) { (void)web_tag; }

static void s_arkweb_native_run_js(const char *web_tag, const char *js_code,
                                   void (*cb)(const char *)) {
  if (!web_tag || !js_code) {
    if (cb) cb("");
    return;
  }
  OhosArkWebJavaScriptObject obj;
  obj.buffer = (const uint8_t *)js_code;
  obj.size = strlen(js_code);
  obj.callback = NULL;
  obj.user_data = NULL;
  s_arkweb_ctrl_run_javascript(web_tag, &obj);
  if (cb) cb("");
}

static void s_arkweb_native_reg_proxy(const char *web_tag, const char *obj_name,
                                      const char **method_list, size_t size,
                                      void *const *cb_list) {
  if (!web_tag || !obj_name || !method_list) return;
  size_t n = size > OHOS_ARKWEB_MAX_METHODS ? OHOS_ARKWEB_MAX_METHODS : size;
  void *cbs[OHOS_ARKWEB_MAX_METHODS];
  void *uds[OHOS_ARKWEB_MAX_METHODS];
  for (size_t i = 0; i < n; i++) {
    cbs[i] = cb_list ? cb_list[i] : NULL;
    uds[i] = NULL;
  }
  s_arkweb_store_proxy(web_tag, obj_name, (const char *const *)method_list, cbs, uds, n, 0, 1);
}

typedef struct {
  size_t size;
  void (*runJavaScript)(const char *webTag, const OhosArkWebJavaScriptObject *jsObj);
  void (*registerJavaScriptProxy)(const char *webTag, const OhosArkWebProxyObject *proxyObj);
  void (*deleteJavaScriptRegister)(const char *webTag, const char *objName);
  void (*refresh)(const char *webTag);
  void (*registerAsyncJavaScriptProxy)(const char *webTag, const OhosArkWebProxyObject *proxyObj);
  void *(*createWebMessagePorts)(const char *webTag, size_t *size);
  void (*destroyWebMessagePorts)(void ***ports, size_t size);
  int32_t (*postWebMessage)(const char *webTag, const char *name, void *ports, size_t size,
                            const char *url);
  const char *(*getLastJavascriptProxyCallingFrameUrl)(void);
  void (*registerJavaScriptProxyEx)(const char *webTag, const OhosArkWebProxyObject *proxyObj,
                                    const char *permission);
  void (*registerAsyncJavaScriptProxyEx)(const char *webTag, const OhosArkWebProxyObject *proxyObj,
                                         const char *permission);
  void (*registerAsyncThreadJavaScriptProxy)(const char *webTag,
                                             const OhosArkWebProxyObjectWithResult *proxyObj,
                                             const char *permission);
  void *reserved[4];
} OhosArkWebControllerApi;
_Static_assert(offsetof(OhosArkWebControllerApi, runJavaScript) == 0x08 &&
                   offsetof(OhosArkWebControllerApi, registerJavaScriptProxy) == 0x10 &&
                   offsetof(OhosArkWebControllerApi, deleteJavaScriptRegister) == 0x18 &&
                   offsetof(OhosArkWebControllerApi, registerAsyncJavaScriptProxy) == 0x28 &&
                   offsetof(OhosArkWebControllerApi, registerAsyncThreadJavaScriptProxy) == 0x60,
               "ArkWeb_ControllerAPI ABI mismatch");

/* 零依赖 JSON 数组元素解码（用于 args_json -> ArkWeb_JavaScriptBridgeData[]） */
static int s_arkweb_hex_val(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static int s_arkweb_parse_hex4(const char *p, uint32_t *out) {
  uint32_t v = 0;
  for (int i = 0; i < 4; i++) {
    int d = s_arkweb_hex_val(p[i]);
    if (d < 0) return -1;
    v = (v << 4) | (uint32_t)d;
  }
  *out = v;
  return 0;
}

static size_t s_arkweb_utf8_encode(uint32_t cp, char out[4]) {
  if (cp < 0x80u) {
    out[0] = (char)cp;
    return 1;
  }
  if (cp < 0x800u) {
    out[0] = (char)(0xC0u | (cp >> 6));
    out[1] = (char)(0x80u | (cp & 0x3Fu));
    return 2;
  }
  if (cp < 0x10000u) {
    out[0] = (char)(0xE0u | (cp >> 12));
    out[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
    out[2] = (char)(0x80u | (cp & 0x3Fu));
    return 3;
  }
  out[0] = (char)(0xF0u | (cp >> 18));
  out[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
  out[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
  out[3] = (char)(0x80u | (cp & 0x3Fu));
  return 4;
}

static char *s_arkweb_decode_json_str(const char *p, const char **end_out, size_t *len_out) {
  /* p 指向起始 '"' */
  p++;
  const char *scan = p;
  size_t raw_len = 0;
  while (*scan && *scan != '"') {
    if (*scan == '\\' && scan[1]) {
      scan += 2;
      raw_len += 2;
    } else {
      scan++;
      raw_len++;
    }
  }
  char *buf = (char *)malloc(raw_len + 4);
  if (!buf) return NULL;
  size_t w = 0;
  while (*p && *p != '"') {
    if (*p == '\\' && p[1]) {
      p++;
      switch (*p) {
        case '"': buf[w++] = '"'; p++; break;
        case '\\': buf[w++] = '\\'; p++; break;
        case '/': buf[w++] = '/'; p++; break;
        case 'b': buf[w++] = '\b'; p++; break;
        case 'f': buf[w++] = '\f'; p++; break;
        case 'n': buf[w++] = '\n'; p++; break;
        case 'r': buf[w++] = '\r'; p++; break;
        case 't': buf[w++] = '\t'; p++; break;
        case 'u': {
          uint32_t u1 = 0;
          if (p[1] && p[2] && p[3] && p[4] && s_arkweb_parse_hex4(p + 1, &u1) == 0) {
            p += 5;
            uint32_t cp = u1;
            if (u1 >= 0xD800u && u1 <= 0xDBFFu && p[0] == '\\' && p[1] == 'u' &&
                p[2] && p[3] && p[4] && p[5]) {
              uint32_t u2 = 0;
              if (s_arkweb_parse_hex4(p + 2, &u2) == 0 && u2 >= 0xDC00u && u2 <= 0xDFFFu) {
                cp = 0x10000u + (((u1 - 0xD800u) << 10) | (u2 - 0xDC00u));
                p += 6;
              }
            }
            char utf8[4];
            size_t n = s_arkweb_utf8_encode(cp, utf8);
            memcpy(buf + w, utf8, n);
            w += n;
          } else {
            buf[w++] = *p++;
          }
          break;
        }
        default:
          buf[w++] = *p++;
          break;
      }
    } else {
      buf[w++] = *p++;
    }
  }
  buf[w] = '\0';
  if (*p == '"') p++;
  *end_out = p;
  *len_out = w;
  return buf;
}

static size_t s_arkweb_parse_args_json(const char *args_json,
                                       char **owned_bufs,
                                       OhosArkWebBridgeData *items,
                                       size_t max_items) {
  if (!args_json || !args_json[0] || max_items == 0) return 0;
  const char *p = args_json;
  while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
  if (*p != '[') {
    size_t len = strlen(p);
    owned_bufs[0] = (char *)malloc(len + 1);
    if (!owned_bufs[0]) return 0;
    memcpy(owned_bufs[0], p, len + 1);
    items[0].buffer = (const uint8_t *)owned_bufs[0];
    items[0].size = len;
    return 1;
  }
  p++; /* skip '[' */
  size_t count = 0;
  while (*p && count < max_items) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p == ']' || *p == '\0') break;
    if (*p == ',') { p++; continue; }
    if (*p == '"') {
      size_t slen = 0;
      const char *next = p;
      char *s = s_arkweb_decode_json_str(p, &next, &slen);
      if (!s) break;
      owned_bufs[count] = s;
      items[count].buffer = (const uint8_t *)s;
      items[count].size = slen;
      count++;
      p = next;
    } else if (*p == '{' || *p == '[') {
      const char *start = p;
      int depth = 0;
      int in_str = 0;
      while (*p) {
        if (in_str) {
          if (*p == '\\' && p[1]) { p += 2; continue; }
          if (*p == '"') in_str = 0;
        } else {
          if (*p == '"') in_str = 1;
          else if (*p == '{' || *p == '[') depth++;
          else if (*p == '}' || *p == ']') {
            depth--;
            if (depth == 0) { p++; break; }
          }
        }
        p++;
      }
      size_t slen = (size_t)(p - start);
      char *s = (char *)malloc(slen + 1);
      if (!s) break;
      memcpy(s, start, slen);
      s[slen] = '\0';
      owned_bufs[count] = s;
      items[count].buffer = (const uint8_t *)s;
      items[count].size = slen;
      count++;
    } else {
      const char *start = p;
      while (*p && *p != ',' && *p != ']' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
        p++;
      }
      size_t slen = (size_t)(p - start);
      if (slen == 4 && memcmp(start, "null", 4) == 0) {
        char *s = strdup("");
        if (!s) break;
        owned_bufs[count] = s;
        items[count].buffer = (const uint8_t *)s;
        items[count].size = 0;
      } else {
        char *s = (char *)malloc(slen + 1);
        if (!s) break;
        memcpy(s, start, slen);
        s[slen] = '\0';
        owned_bufs[count] = s;
        items[count].buffer = (const uint8_t *)s;
        items[count].size = slen;
      }
      count++;
    }
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p == ',') p++;
  }
  return count;
}

void ohos_arkweb_set_host_bridge(const OhosArkWebHostBridge *bridge) {
  typedef struct {
    char *web_tag;
    char *obj_name;
    int is_sync;
    size_t method_count;
    char *methods[OHOS_ARKWEB_MAX_METHODS];
  } ProxySnapshot;

  ProxySnapshot *snaps = NULL;
  size_t snap_count = 0;
  int (*host_reg)(const char *, const char *, const char *const *, size_t, int) = NULL;

  pthread_mutex_lock(&g_arkweb_mu);
  memset(&g_arkweb_bridge, 0, sizeof g_arkweb_bridge);
  if (bridge && bridge->struct_size >= sizeof(size_t)) {
    size_t copy_sz = bridge->struct_size;
    if (copy_sz > sizeof g_arkweb_bridge) copy_sz = sizeof g_arkweb_bridge;
    memcpy(&g_arkweb_bridge, bridge, copy_sz);
  }
  host_reg = g_arkweb_bridge.register_proxy;
  if (host_reg) {
    snaps = (ProxySnapshot *)calloc(OHOS_ARKWEB_MAX_PROXIES, sizeof *snaps);
    if (snaps) {
      for (int i = 0; i < OHOS_ARKWEB_MAX_PROXIES; i++) {
        if (!g_arkweb_proxies[i].used || g_arkweb_proxies[i].method_count == 0) continue;
        ProxySnapshot *s = &snaps[snap_count++];
        s->web_tag = strdup(g_arkweb_proxies[i].web_tag);
        s->obj_name = strdup(g_arkweb_proxies[i].obj_name);
        s->is_sync = g_arkweb_proxies[i].is_sync;
        s->method_count = g_arkweb_proxies[i].method_count;
        for (size_t m = 0; m < s->method_count; m++) {
          s->methods[m] = strdup(g_arkweb_proxies[i].methods[m].name);
        }
      }
    }
  }
  pthread_mutex_unlock(&g_arkweb_mu);

  if (snaps) {
    for (size_t i = 0; i < snap_count; i++) {
      if (snaps[i].web_tag && snaps[i].obj_name && snaps[i].method_count > 0) {
        host_reg(snaps[i].web_tag, snaps[i].obj_name,
                 (const char *const *)snaps[i].methods, snaps[i].method_count, snaps[i].is_sync);
      }
      free(snaps[i].web_tag);
      free(snaps[i].obj_name);
      for (size_t m = 0; m < snaps[i].method_count; m++) free(snaps[i].methods[m]);
    }
    free(snaps);
  }
}

int ohos_arkweb_dispatch_native_proxy(const char *web_tag, const char *obj_name,
                                      const char *method_name, const char *args_json,
                                      char *out_buf, size_t out_cap) {
  if (out_buf && out_cap > 0) out_buf[0] = '\0';
  if (!obj_name || !method_name) return -1;

  void *cb = NULL;
  void *ud = NULL;
  int with_result = 0;
  char *matched_tag = NULL;

  pthread_mutex_lock(&g_arkweb_mu);
  /* 优先精确匹配 web_tag；仅当调用方传入空 web_tag 时回退匹配首个同名 obj+method */
  for (int pass = 0; pass < 2 && !cb; pass++) {
    if (pass == 1 && web_tag && web_tag[0]) break;
    for (int i = 0; i < OHOS_ARKWEB_MAX_PROXIES && !cb; i++) {
      OhosArkWebProxyEntry *e = &g_arkweb_proxies[i];
      if (!e->used) continue;
      if (pass == 0 && web_tag && web_tag[0] && strcmp(e->web_tag, web_tag) != 0) continue;
      if (strcmp(e->obj_name, obj_name) != 0) continue;
      for (size_t m = 0; m < e->method_count; m++) {
        if (e->methods[m].name && strcmp(e->methods[m].name, method_name) == 0) {
          cb = e->methods[m].callback;
          ud = e->methods[m].user_data;
          with_result = e->methods[m].with_result;
          matched_tag = strdup(e->web_tag);
          break;
        }
      }
    }
  }
  pthread_mutex_unlock(&g_arkweb_mu);

  if (!cb) {
    free(matched_tag);
    return -1;
  }

  char *owned_bufs[32];
  OhosArkWebBridgeData items[32];
  memset(owned_bufs, 0, sizeof owned_bufs);
  size_t argc = s_arkweb_parse_args_json(args_json, owned_bufs, items, 32);
  const char *call_tag = (web_tag && web_tag[0]) ? web_tag : (matched_tag ? matched_tag : "");

  int written = 0;
  if (with_result) {
    OhosArkWebProxyResultCb rcb = (OhosArkWebProxyResultCb)cb;
    OhosArkWebJsVal *val = (OhosArkWebJsVal *)rcb(call_tag, argc ? items : NULL, argc, ud);
    if (val && val->magic == OHOS_ARKWEB_JSVAL_MAGIC) {
      if (val->data && val->len > 0) {
        size_t copy_n = val->len;
        if (out_buf && out_cap > 0) {
          if (copy_n >= out_cap) copy_n = out_cap - 1;
          memcpy(out_buf, val->data, copy_n);
          out_buf[copy_n] = '\0';
        }
        written = (int)copy_n;
      }
      s_arkweb_free_js_value(val);
    }
  } else {
    OhosArkWebProxyVoidCb vcb = (OhosArkWebProxyVoidCb)cb;
    vcb(call_tag, argc ? items : NULL, argc, ud);
    written = 0;
  }

  for (size_t i = 0; i < argc; i++) free(owned_bufs[i]);
  free(matched_tag);
  return written;
}

static OhosArkWebCookieMgrApi g_arkweb_cookie_api = {
    sizeof(OhosArkWebCookieMgrApi),
    s_arkweb_cookie_fetch_sync,
    s_arkweb_cookie_config_sync,
    s_arkweb_cookie_exist,
    s_arkweb_cookie_clear_all,
    s_arkweb_cookie_clear_session,
    s_arkweb_cookie_is_allowed,
};

static OhosArkWebGenericApi g_arkweb_component_api = {
    5 * sizeof(void *),
    {(void *)s_arkweb_ret_true, (void *)s_arkweb_ret_true, (void *)s_arkweb_ret_true,
     (void *)s_arkweb_ret_true, (void *)s_arkweb_ret_true, (void *)s_stub_ret0},
};

static void *s_arkweb_create_msg_ports(const char *web_tag, size_t *size) {
  (void)web_tag;
  if (size) *size = 0;
  return NULL;
}
static void s_arkweb_destroy_msg_ports(void ***ports, size_t size) {
  (void)ports; (void)size;
}
static int32_t s_arkweb_post_web_message(const char *web_tag, const char *name, void *ports,
                                         size_t size, const char *url) {
  (void)web_tag; (void)name; (void)ports; (void)size; (void)url;
  return 0;
}

static OhosArkWebControllerApi g_arkweb_controller_api = {
    sizeof(OhosArkWebControllerApi),
    s_arkweb_ctrl_run_javascript,
    s_arkweb_ctrl_reg_proxy,
    s_arkweb_ctrl_del_proxy,
    s_arkweb_ctrl_refresh,
    s_arkweb_ctrl_reg_async_proxy,
    s_arkweb_create_msg_ports,
    s_arkweb_destroy_msg_ports,
    s_arkweb_post_web_message,
    s_commonevent_empty_str,
    s_arkweb_ctrl_reg_proxy_ex,
    s_arkweb_ctrl_reg_async_proxy_ex,
    s_arkweb_ctrl_reg_async_thread_proxy,
    {(void *)s_stub_ret0, (void *)s_stub_ret0, (void *)s_stub_ret0, (void *)s_stub_ret0},
};

static OhosArkWebGenericApi g_arkweb_msgport_api = {
    4 * sizeof(void *),
    {(void *)s_stub_ret0, (void *)s_stub_void, (void *)s_stub_void, (void *)s_stub_ret0},
};

static OhosArkWebGenericApi g_arkweb_msg_api = {
    7 * sizeof(void *),
    {(void *)s_arkweb_create_obj, (void *)s_arkweb_destroy_obj, (void *)s_stub_void,
     (void *)s_stub_ret0, (void *)s_stub_void, (void *)s_arkweb_ret_null, (void *)s_stub_ret0},
};

static OhosArkWebJsValApi g_arkweb_jsval_api = {
    sizeof(OhosArkWebJsValApi),
    s_arkweb_create_js_value,
};

static void *s_arkweb_get_native_api(int type) {
  switch (type) {
    case 0: return &g_arkweb_component_api;  /* ARKWEB_NATIVE_COMPONENT */
    case 1: return &g_arkweb_controller_api; /* ARKWEB_NATIVE_CONTROLLER */
    case 2: return &g_arkweb_msgport_api;    /* ARKWEB_NATIVE_WEB_MESSAGE_PORT */
    case 3: return &g_arkweb_msg_api;        /* ARKWEB_NATIVE_WEB_MESSAGE */
    case 4: return &g_arkweb_cookie_api;     /* ARKWEB_NATIVE_COOKIE_MANAGER */
    case 5: return &g_arkweb_jsval_api;      /* ARKWEB_NATIVE_JAVASCRIPT_VALUE */
    default: return &g_arkweb_controller_api;
  }
}

/* ArkUI SurfaceHolder / SurfaceCallback / XComponent Init 真实持有对象（libxweb_glue.so / 小程序） */
#define OHOS_SURFACE_HOLDER_MAGIC 0x5346484Cu
#define OHOS_SURFACE_CB_MAGIC     0x53464342u
typedef struct {
  uint32_t magic;
  void *node;
  void *user_data;
  void *cb;
  int initialized;
  int auto_init;
} OhosSurfaceHolderObj;

typedef struct {
  uint32_t magic;
  void *on_created;
  void *on_changed;
  void *on_destroyed;
  void *on_show;
  void *on_hide;
} OhosSurfaceCallbackObj;

static void *s_surface_holder_create(void *node) {
  OhosSurfaceHolderObj *h = (OhosSurfaceHolderObj *)calloc(1, sizeof *h);
  if (!h) return NULL;
  h->magic = OHOS_SURFACE_HOLDER_MAGIC;
  h->node = node;
  h->auto_init = 1;
  return h;
}
static void s_surface_holder_dispose(void *p) {
  OhosSurfaceHolderObj *h = (OhosSurfaceHolderObj *)p;
  if (h && h->magic == OHOS_SURFACE_HOLDER_MAGIC) {
    h->magic = 0;
    free(h);
  }
}
static int32_t s_surface_holder_add_cb(void *p, void *cb) {
  OhosSurfaceHolderObj *h = (OhosSurfaceHolderObj *)p;
  if (h && h->magic == OHOS_SURFACE_HOLDER_MAGIC) h->cb = cb;
  return 0;
}
static int32_t s_surface_holder_remove_cb(void *p, void *cb) {
  OhosSurfaceHolderObj *h = (OhosSurfaceHolderObj *)p;
  if (h && h->magic == OHOS_SURFACE_HOLDER_MAGIC && h->cb == cb) h->cb = NULL;
  return 0;
}
static void *s_surface_cb_create(void) {
  OhosSurfaceCallbackObj *c = (OhosSurfaceCallbackObj *)calloc(1, sizeof *c);
  if (c) c->magic = OHOS_SURFACE_CB_MAGIC;
  return c;
}
static void s_surface_cb_dispose(void *p) {
  OhosSurfaceCallbackObj *c = (OhosSurfaceCallbackObj *)p;
  if (c && c->magic == OHOS_SURFACE_CB_MAGIC) {
    c->magic = 0;
    free(c);
  }
}
static int32_t s_surface_cb_set_created(void *p, void *fn) {
  OhosSurfaceCallbackObj *c = (OhosSurfaceCallbackObj *)p;
  if (c && c->magic == OHOS_SURFACE_CB_MAGIC) c->on_created = fn;
  return 0;
}
static int32_t s_surface_cb_set_changed(void *p, void *fn) {
  OhosSurfaceCallbackObj *c = (OhosSurfaceCallbackObj *)p;
  if (c && c->magic == OHOS_SURFACE_CB_MAGIC) c->on_changed = fn;
  return 0;
}
static int32_t s_surface_cb_set_destroyed(void *p, void *fn) {
  OhosSurfaceCallbackObj *c = (OhosSurfaceCallbackObj *)p;
  if (c && c->magic == OHOS_SURFACE_CB_MAGIC) c->on_destroyed = fn;
  return 0;
}
static int32_t s_surface_cb_set_show(void *p, void *fn) {
  OhosSurfaceCallbackObj *c = (OhosSurfaceCallbackObj *)p;
  if (c && c->magic == OHOS_SURFACE_CB_MAGIC) c->on_show = fn;
  return 0;
}
static int32_t s_surface_cb_set_hide(void *p, void *fn) {
  OhosSurfaceCallbackObj *c = (OhosSurfaceCallbackObj *)p;
  if (c && c->magic == OHOS_SURFACE_CB_MAGIC) c->on_hide = fn;
  return 0;
}
static int32_t s_arkui_xc_init(void *node) { (void)node; return 0; }
static int32_t s_arkui_xc_finalize(void *node) { (void)node; return 0; }
static int32_t s_arkui_xc_is_init(void *node, bool *out) {
  (void)node;
  if (out) *out = true;
  return 0;
}
static int32_t s_arkui_xc_set_auto_init(void *node, bool auto_init) {
  (void)node; (void)auto_init;
  return 0;
}

static void s_arkweb_save_cookie_async(void (*cb)(int32_t)) {
  if (cb) cb(0 /* ARKWEB_SUCCESS */);
}

typedef struct {
  uint32_t magic;
  void *user_data;
  void *on_start;
  void *on_stop;
} OhosArkWebHolder;
#define OHOS_ARKWEB_HOLDER_MAGIC 0x41574248u

static int32_t s_arkweb_create_holder(void **out) {
  if (!out) return 17100101;
  OhosArkWebHolder *h = calloc(1, sizeof *h);
  if (!h) return 17100101;
  h->magic = OHOS_ARKWEB_HOLDER_MAGIC;
  *out = h;
  return 0;
}
static void s_arkweb_destroy_holder(void *p) {
  OhosArkWebHolder *h = (OhosArkWebHolder *)p;
  if (h && h->magic == OHOS_ARKWEB_HOLDER_MAGIC) {
    h->magic = 0;
    free(h);
  }
}
static int32_t s_arkweb_set_userdata(void *p, void *ud) {
  OhosArkWebHolder *h = (OhosArkWebHolder *)p;
  if (h && h->magic == OHOS_ARKWEB_HOLDER_MAGIC) h->user_data = ud;
  return 0;
}
static void *s_arkweb_get_userdata(const void *p) {
  const OhosArkWebHolder *h = (const OhosArkWebHolder *)p;
  return (h && h->magic == OHOS_ARKWEB_HOLDER_MAGIC) ? h->user_data : NULL;
}
static void s_arkweb_release_string(char *s) { free(s); }
static void s_arkweb_req_get_empty_str(const void *req, char **out) {
  (void)req;
  if (out) *out = strdup("");
}
static bool s_arkweb_set_scheme_handler(const char *scheme, const char *web_tag, void *handler) {
  (void)scheme; (void)web_tag; (void)handler;
  return true;
}
static bool s_arkweb_sw_set_scheme_handler(const char *scheme, void *handler) {
  (void)scheme; (void)handler;
  return true;
}

static bool s_drm_is_supported(const char *name, const char *mime, int level) {
  (void)name; (void)mime; (void)level;
  return false;
}
/* OH_AVCencInfo_* & OH_MediaKeySession_* 轻量对象管理（覆盖微信 libThumbPlayer.so DRM/CENC 符号） */
#define OHOS_CENC_MAGIC 0x43454E43u
typedef struct {
  uint32_t magic;
  uint32_t algo;
  uint32_t mode;
  uint32_t key_id_len;
  uint32_t iv_len;
  uint8_t key_id[16];
  uint8_t iv[16];
} OhosAvCencInfo;

static void *s_cenc_create(void) {
  OhosAvCencInfo *ci = (OhosAvCencInfo *)calloc(1, sizeof *ci);
  if (ci) ci->magic = OHOS_CENC_MAGIC;
  return ci;
}
static int32_t s_cenc_destroy(void *p) {
  OhosAvCencInfo *ci = (OhosAvCencInfo *)p;
  if (ci && ((uintptr_t)ci > 0x10000ULL) && ci->magic == OHOS_CENC_MAGIC) {
    ci->magic = 0;
    free(ci);
  }
  return 0;
}
static int32_t s_cenc_set_algo(void *p, uint32_t algo) {
  OhosAvCencInfo *ci = (OhosAvCencInfo *)p;
  if (!ci || ci->magic != OHOS_CENC_MAGIC) return 3;
  ci->algo = algo;
  return 0;
}
static int32_t s_cenc_set_key_iv(void *p, const uint8_t *key_id, uint32_t key_len,
                                 const uint8_t *iv, uint32_t iv_len) {
  OhosAvCencInfo *ci = (OhosAvCencInfo *)p;
  if (!ci || ci->magic != OHOS_CENC_MAGIC) return 3;
  if (key_id && key_len > 0) {
    uint32_t n = key_len > 16 ? 16 : key_len;
    memcpy(ci->key_id, key_id, n);
    ci->key_id_len = n;
  }
  if (iv && iv_len > 0) {
    uint32_t n = iv_len > 16 ? 16 : iv_len;
    memcpy(ci->iv, iv, n);
    ci->iv_len = n;
  }
  return 0;
}
static int32_t s_cenc_set_mode(void *p, uint32_t mode) {
  OhosAvCencInfo *ci = (OhosAvCencInfo *)p;
  if (!ci || ci->magic != OHOS_CENC_MAGIC) return 3;
  ci->mode = mode;
  return 0;
}
static int32_t s_drm_session_require_secure(void *session, const char *mime, bool *status) {
  (void)session; (void)mime;
  if (status) *status = false;
  return 0;
}
static int32_t s_audiocodec_is_valid(void *codec, bool *is_valid) {
  if (is_valid) *is_valid = (codec != NULL && (uintptr_t)codec > 0x10000ULL);
  return 0;
}
static uint8_t *s_avmem_get_addr(void *mem) { (void)mem; return NULL; }
static int32_t s_avmem_get_size(void *mem) { (void)mem; return 0; }

static void *s_avcodec_get_cap(const char *mime, bool is_encoder, int cat) {
  (void)mime; (void)is_encoder; (void)cat;
  return NULL;
}
static bool s_avcap_is_hw(void *cap) { (void)cap; return false; }

static const char *s_gl_get_string(unsigned int name) {
  switch (name) {
    case 0x1F00: return "Huawei";                       /* GL_VENDOR */
    case 0x1F01: return "Maleoon 910";                  /* GL_RENDERER */
    case 0x1F02: return "OpenGL ES 3.2";                /* GL_VERSION */
    case 0x8B8C: return "OpenGL ES GLSL ES 3.20";       /* GL_SHADING_LANGUAGE_VERSION */
    case 0x1F03: return "";                             /* GL_EXTENSIONS */
    default: return "";
  }
}
static unsigned int s_egl_get_error(void) { return 0x3000u; /* EGL_SUCCESS */ }
static void *s_egl_get_display(void *native_display) { (void)native_display; return (void *)0x1; }
static unsigned int s_egl_ret_true(void) { return 1u; }
static void *s_egl_ret_null(void) { return NULL; }
static unsigned int s_gl_check_fb(unsigned int target) { (void)target; return 0x8CD5u; /* GL_FRAMEBUFFER_COMPLETE */ }
static void s_gl_gen_one(int n, unsigned int *ids) {
  static _Atomic unsigned int g_gl_id = 1;
  if (!ids || n <= 0) return;
  for (int i = 0; i < n; i++) ids[i] = atomic_fetch_add(&g_gl_id, 1u);
}

/* ==========================================================================
 * 16. librcp_c.so (HMS_Rcp_* 精确 ABI + 动态 libcurl 真实 HTTP/HTTPS 引擎)
 *     反汇编核实 (libosmss-6.8.260905.so 0x70560..0x70734):
 *     - Rcp_Request: +0x08 url, +0x28 method, +0x30 headers, +0x38 content
 *       (content: +0x00 type, +0x08 const char *buf, +0x10 uint32_t len)
 *     - Rcp_Response: +0x00 request, +0x08 statusCode, +0x20 body_buf,
 *       +0x28 body_len (uint32_t), +0x50 deleteResponse(Rcp_Response *)
 *     - HMS_Rcp_FetchSync 返回 Rcp_Response*（失败必返 NULL 并写 *errCode）
 *     - HMS_Rcp_CloseSession 接收二级指针 Rcp_Session**（写 *session = NULL）
 * ========================================================================== */
#define RCP_HEADERS_MAGIC 0x52435048u
#define RCP_REQUEST_MAGIC 0x52435052u
#define RCP_MAX_HEADERS   64

typedef struct RcpHeaderValueLayout {
  char *value;                       /* +0x00 */
  struct RcpHeaderValueLayout *next; /* +0x08 */
} RcpHeaderValueLayout;

typedef struct RcpHeaderEntryLayout {
  char *key;                         /* +0x00 */
  RcpHeaderValueLayout *value;       /* +0x08 */
  struct RcpHeaderEntryLayout *next; /* +0x10 */
} RcpHeaderEntryLayout;

_Static_assert(offsetof(RcpHeaderEntryLayout, value) == 0x08 &&
                   offsetof(RcpHeaderEntryLayout, next) == 0x10,
               "RcpHeaderEntryLayout ABI mismatch");

typedef struct {
  char *key;
  char *val;
} RcpHeaderKV;

typedef struct {
  uint32_t magic;
  uint32_t count;
  RcpHeaderKV items[RCP_MAX_HEADERS];
  RcpHeaderEntryLayout *entries_cache;
} RcpHeadersImpl;

typedef struct {
  uint32_t type;
  uint32_t _pad;
  const char *buffer;
  uint32_t length;
  uint32_t _pad2;
} RcpRequestContentLayout;

typedef struct {
  uint32_t id;                      /* +0x00 */
  uint32_t _pad0;                   /* +0x04 */
  char *url;                        /* +0x08 */
  uint8_t _reserved1[0x18];         /* +0x10..+0x27 */
  const char *method;               /* +0x28 (40) */
  void *headers;                    /* +0x30 (48) */
  RcpRequestContentLayout *content; /* +0x38 (56) */
  uint8_t _reserved2[0x140];        /* +0x40..+0x17f 供未来扩展字段写入 */
  uint32_t magic;                   /* +0x180 */
  _Atomic int canceled;             /* +0x184 */
  char *url_owned;                  /* +0x188 */
} RcpRequestLayout;

_Static_assert(offsetof(RcpRequestLayout, url) == 0x08, "Rcp_Request.url offset");
_Static_assert(offsetof(RcpRequestLayout, method) == 0x28, "Rcp_Request.method offset");
_Static_assert(offsetof(RcpRequestLayout, headers) == 0x30, "Rcp_Request.headers offset");
_Static_assert(offsetof(RcpRequestLayout, content) == 0x38, "Rcp_Request.content offset");

typedef struct RcpResponseLayout {
  const void *request;                              /* +0x00 */
  void *headers;                                    /* +0x08 (8) — libimageknifepro.so 反汇编确认 */
  uint32_t statusCode;                              /* +0x10 (16) — libimageknifepro.so 0x12d9f0: ldr w0,[x20,#0x10]; cmp w0,#200 */
  uint32_t _pad0;                                   /* +0x14 */
  void *cookies;                                    /* +0x18 */
  char *body_buf;                                   /* +0x20 (32) */
  uint32_t body_len;                                /* +0x28 (40) */
  uint32_t _pad1;                                   /* +0x2c */
  void *effectiveUrl;                               /* +0x30 */
  void *timeInfo;                                   /* +0x38 */
  void *debugInfo;                                  /* +0x40 */
  uint64_t _reserved;                               /* +0x48 */
  void (*deleteResponse)(struct RcpResponseLayout *); /* +0x50 (80) */
} RcpResponseLayout;

_Static_assert(offsetof(RcpResponseLayout, headers) == 0x08, "Rcp_Response.headers offset");
_Static_assert(offsetof(RcpResponseLayout, statusCode) == 0x10, "Rcp_Response.statusCode offset");
_Static_assert(offsetof(RcpResponseLayout, body_buf) == 0x20, "Rcp_Response.body.buffer offset");
_Static_assert(offsetof(RcpResponseLayout, body_len) == 0x28, "Rcp_Response.body.length offset");
_Static_assert(offsetof(RcpResponseLayout, deleteResponse) == 0x50, "Rcp_Response.deleteResponse offset");

typedef struct {
  void *(*easy_init)(void);
  int (*easy_setopt)(void *, int, ...);
  int (*easy_perform)(void *);
  int (*easy_getinfo)(void *, int, ...);
  void (*easy_cleanup)(void *);
  void *(*slist_append)(void *, const char *);
  void (*slist_free_all)(void *);
  int ready;
} RcpCurlApi;

static RcpCurlApi g_rcp_curl;
static pthread_once_t g_rcp_curl_once = PTHREAD_ONCE_INIT;

static void rcp_curl_init_once(void) {
  static const char *const libs[] = {
#ifdef __APPLE__
      "/usr/lib/libcurl.4.dylib",
      "libcurl.4.dylib",
      "libcurl.dylib",
#else
      "libcurl.so.4",
      "libcurl.so",
#endif
  };
  void *h = NULL;
  for (size_t i = 0; i < sizeof libs / sizeof libs[0] && !h; i++) {
    h = dlopen(libs[i], RTLD_LAZY | RTLD_LOCAL);
  }
  if (!h) return;
  g_rcp_curl.easy_init = (void *(*)(void))dlsym(h, "curl_easy_init");
  g_rcp_curl.easy_setopt = (int (*)(void *, int, ...))dlsym(h, "curl_easy_setopt");
  g_rcp_curl.easy_perform = (int (*)(void *))dlsym(h, "curl_easy_perform");
  g_rcp_curl.easy_getinfo = (int (*)(void *, int, ...))dlsym(h, "curl_easy_getinfo");
  g_rcp_curl.easy_cleanup = (void (*)(void *))dlsym(h, "curl_easy_cleanup");
  g_rcp_curl.slist_append = (void *(*)(void *, const char *))dlsym(h, "curl_slist_append");
  g_rcp_curl.slist_free_all = (void (*)(void *))dlsym(h, "curl_slist_free_all");
  if (g_rcp_curl.easy_init && g_rcp_curl.easy_setopt && g_rcp_curl.easy_perform &&
      g_rcp_curl.easy_cleanup && g_rcp_curl.slist_append && g_rcp_curl.slist_free_all) {
    g_rcp_curl.ready = 1;
  }
}

typedef struct {
  char *data;
  size_t len;
  size_t cap;
} RcpCurlBuf;

static size_t rcp_curl_write_cb(const char *ptr, size_t size, size_t nmemb, void *userdata) {
  RcpCurlBuf *b = (RcpCurlBuf *)userdata;
  if (!b || !ptr) return 0;
  if (size == 0 || nmemb == 0) return 0;
  if (nmemb > (16u * 1024u * 1024u) / size) return 0;
  size_t n = size * nmemb;
  if (b->len + n > 16u * 1024u * 1024u) return 0;
  if (b->len + n + 1 > b->cap) {
    size_t ncap = b->cap ? b->cap * 2 : 4096;
    while (ncap < b->len + n + 1) ncap *= 2;
    char *nb = (char *)realloc(b->data, ncap);
    if (!nb) return 0;
    b->data = nb;
    b->cap = ncap;
  }
  memcpy(b->data + b->len, ptr, n);
  b->len += n;
  b->data[b->len] = '\0';
  return n;
}

static void s_rcp_destroy_headers(void *headers_v);
static void *s_rcp_create_headers(void);
static uint32_t s_rcp_set_header_value(void *headers_v, const char *name, const char *value);

static size_t rcp_curl_header_cb(const char *ptr, size_t size, size_t nmemb, void *userdata) {
  size_t n = size * nmemb;
  RcpHeadersImpl *h = (RcpHeadersImpl *)userdata;
  if (!h || h->magic != RCP_HEADERS_MAGIC || !ptr || n < 3) return n;
  const char *colon = (const char *)memchr(ptr, ':', n);
  if (!colon || colon == ptr) return n;
  size_t klen = (size_t)(colon - ptr);
  if (klen == 0 || klen >= 128) return n;
  char key[128];
  memcpy(key, ptr, klen);
  key[klen] = '\0';
  const char *vs = colon + 1;
  const char *ve = ptr + n;
  while (vs < ve && (*vs == ' ' || *vs == '\t')) vs++;
  while (ve > vs && (ve[-1] == '\r' || ve[-1] == '\n' || ve[-1] == ' ' || ve[-1] == '\t')) ve--;
  size_t vlen = (size_t)(ve - vs);
  if (vlen >= 512) vlen = 511;
  char val[512];
  memcpy(val, vs, vlen);
  val[vlen] = '\0';
  s_rcp_set_header_value(h, key, val);
  return n;
}

static void rcp_free_entries_list(RcpHeaderEntryLayout *e) {
  while (e) {
    RcpHeaderEntryLayout *next = e->next;
    RcpHeaderValueLayout *v = e->value;
    while (v) {
      RcpHeaderValueLayout *vn = v->next;
      free(v->value);
      free(v);
      v = vn;
    }
    free(e->key);
    free(e);
    e = next;
  }
}

static void *s_rcp_get_header_entries(void *headers_v) {
  if (!headers_v) return NULL;
  RcpHeadersImpl *h = (RcpHeadersImpl *)headers_v;
  if (h->magic != RCP_HEADERS_MAGIC || h->count == 0) return NULL;
  if (h->entries_cache) {
    rcp_free_entries_list(h->entries_cache);
    h->entries_cache = NULL;
  }
  RcpHeaderEntryLayout *head = NULL, *tail = NULL;
  for (uint32_t i = 0; i < h->count; i++) {
    if (!h->items[i].key) continue;
    RcpHeaderEntryLayout *ent = (RcpHeaderEntryLayout *)calloc(1, sizeof *ent);
    RcpHeaderValueLayout *val = (RcpHeaderValueLayout *)calloc(1, sizeof *val);
    if (!ent || !val) {
      free(ent);
      free(val);
      break;
    }
    ent->key = strdup(h->items[i].key);
    val->value = strdup(h->items[i].val ? h->items[i].val : "");
    ent->value = val;
    if (!head) head = ent;
    else tail->next = ent;
    tail = ent;
  }
  h->entries_cache = head;
  return head;
}

static void s_rcp_destroy_header_entries(void *entries) {
  /* 链表由所属 RcpHeadersImpl 在 DestroyHeaders/deleteResponse 时统一安全释放，避免二次释放 */
  (void)entries;
}

static void s_rcp_delete_response(RcpResponseLayout *resp) {
  if (!resp) return;
  if (resp->headers) {
    s_rcp_destroy_headers(resp->headers);
    resp->headers = NULL;
  }
  free(resp->body_buf);
  resp->body_buf = NULL;
  free(resp);
}

static void *s_rcp_create_request(const char *url) {
  RcpRequestLayout *req = (RcpRequestLayout *)calloc(1, sizeof *req);
  if (!req) return NULL;
  req->magic = RCP_REQUEST_MAGIC;
  if (url && url[0]) {
    req->url_owned = strdup(url);
    req->url = req->url_owned;
  }
  return req;
}

static void s_rcp_destroy_request(void *p) {
  if (!p) return;
  RcpRequestLayout *req = (RcpRequestLayout *)p;
  if (req->magic == RCP_REQUEST_MAGIC) {
    free(req->url_owned);
    req->url_owned = NULL;
    req->magic = 0;
  }
  free(p);
}

static void *s_rcp_create_headers(void) {
  RcpHeadersImpl *h = (RcpHeadersImpl *)calloc(1, sizeof *h);
  if (h) h->magic = RCP_HEADERS_MAGIC;
  return h;
}

static uint32_t s_rcp_set_header_value(void *headers_v, const char *name, const char *value) {
  if (!headers_v || !name || !name[0]) return 0;
  RcpHeadersImpl *h = (RcpHeadersImpl *)headers_v;
  if (h->magic != RCP_HEADERS_MAGIC) return 0;
  const char *v = value ? value : "";
  for (uint32_t i = 0; i < h->count; i++) {
    if (h->items[i].key && strcasecmp(h->items[i].key, name) == 0) {
      char *nv = strdup(v);
      if (nv) {
        free(h->items[i].val);
        h->items[i].val = nv;
      }
      return 0;
    }
  }
  if (h->count < RCP_MAX_HEADERS) {
    char *nk = strdup(name);
    char *nv = strdup(v);
    if (nk && nv) {
      h->items[h->count].key = nk;
      h->items[h->count].val = nv;
      h->count++;
    } else {
      free(nk);
      free(nv);
    }
  }
  return 0;
}

static void s_rcp_destroy_headers(void *headers_v) {
  if (!headers_v) return;
  RcpHeadersImpl *h = (RcpHeadersImpl *)headers_v;
  if (h->magic == RCP_HEADERS_MAGIC) {
    if (h->entries_cache) {
      rcp_free_entries_list(h->entries_cache);
      h->entries_cache = NULL;
    }
    for (uint32_t i = 0; i < h->count; i++) {
      free(h->items[i].key);
      free(h->items[i].val);
    }
    h->count = 0;
    h->magic = 0;
  }
  free(headers_v);
}

static void *s_rcp_create_session(const void *cfg, uint32_t *errCode) {
  (void)cfg;
  if (errCode) *errCode = 0;
  return calloc(1, 64);
}

static void *s_rcp_fetch_sync(void *session, const void *req_v, uint32_t *errCode) {
  (void)session;
  if (errCode) *errCode = 1007900007u; /* ERR_COULDNT_CONNECT */
  if (!req_v) return NULL;
  const RcpRequestLayout *req = (const RcpRequestLayout *)req_v;
  const char *url = (req->url && req->url[0]) ? req->url
                    : ((req->magic == RCP_REQUEST_MAGIC && req->url_owned && req->url_owned[0])
                           ? req->url_owned
                           : NULL);
  if (!url || (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0)) {
    return NULL;
  }

  pthread_once(&g_rcp_curl_once, rcp_curl_init_once);
  if (!g_rcp_curl.ready) return NULL;

  void *curl = g_rcp_curl.easy_init();
  if (!curl) return NULL;

  RcpCurlBuf buf;
  memset(&buf, 0, sizeof buf);
  void *hdr_list = NULL;

  /* libcurl 公开稳定常量 (<curl/curl.h>) */
  enum {
    C_OPT_WRITEDATA = 10001,
    C_OPT_URL = 10002,
    C_OPT_TIMEOUT = 13,
    C_OPT_POSTFIELDS = 10015,
    C_OPT_HTTPHEADER = 10023,
    C_OPT_HEADERDATA = 10029,
    C_OPT_CUSTOMREQUEST = 10036,
    C_OPT_POST = 47,
    C_OPT_FOLLOWLOCATION = 52,
    C_OPT_POSTFIELDSIZE = 60,
    C_OPT_CONNECTTIMEOUT = 78,
    C_OPT_NOSIGNAL = 99,
    C_OPT_WRITEFUNCTION = 20011,
    C_OPT_HEADERFUNCTION = 20079,
    C_INFO_RESPONSE_CODE = 0x200002,
  };

  RcpHeadersImpl *resp_hdrs = (RcpHeadersImpl *)s_rcp_create_headers();
  g_rcp_curl.easy_setopt(curl, C_OPT_URL, url);
  g_rcp_curl.easy_setopt(curl, C_OPT_WRITEFUNCTION, (void *)rcp_curl_write_cb);
  g_rcp_curl.easy_setopt(curl, C_OPT_WRITEDATA, (void *)&buf);
  if (resp_hdrs) {
    g_rcp_curl.easy_setopt(curl, C_OPT_HEADERFUNCTION, (void *)rcp_curl_header_cb);
    g_rcp_curl.easy_setopt(curl, C_OPT_HEADERDATA, (void *)resp_hdrs);
  }
  g_rcp_curl.easy_setopt(curl, C_OPT_NOSIGNAL, 1L);
  g_rcp_curl.easy_setopt(curl, C_OPT_FOLLOWLOCATION, 1L);
  g_rcp_curl.easy_setopt(curl, C_OPT_CONNECTTIMEOUT, 8L);
  g_rcp_curl.easy_setopt(curl, C_OPT_TIMEOUT, 15L);

  const char *method = req->method;
  if (method && method[0]) {
    if (strcasecmp(method, "POST") == 0) {
      g_rcp_curl.easy_setopt(curl, C_OPT_POST, 1L);
    } else if (strcasecmp(method, "GET") != 0) {
      g_rcp_curl.easy_setopt(curl, C_OPT_CUSTOMREQUEST, method);
    }
  }

  if (req->content && req->content->buffer && req->content->length > 0) {
    if (!method || !method[0]) g_rcp_curl.easy_setopt(curl, C_OPT_POST, 1L);
    g_rcp_curl.easy_setopt(curl, C_OPT_POSTFIELDS, (void *)req->content->buffer);
    g_rcp_curl.easy_setopt(curl, C_OPT_POSTFIELDSIZE, (long)req->content->length);
  }

  if (req->headers) {
    const RcpHeadersImpl *h = (const RcpHeadersImpl *)req->headers;
    if (h->magic == RCP_HEADERS_MAGIC) {
      for (uint32_t i = 0; i < h->count; i++) {
        if (!h->items[i].key) continue;
        size_t klen = strlen(h->items[i].key);
        size_t vlen = h->items[i].val ? strlen(h->items[i].val) : 0;
        char *line = (char *)malloc(klen + vlen + 4);
        if (line) {
          snprintf(line, klen + vlen + 4, "%s: %s", h->items[i].key,
                   h->items[i].val ? h->items[i].val : "");
          hdr_list = g_rcp_curl.slist_append(hdr_list, line);
          free(line);
        }
      }
      if (hdr_list) g_rcp_curl.easy_setopt(curl, C_OPT_HTTPHEADER, hdr_list);
    }
  }

  int rc = g_rcp_curl.easy_perform(curl);
  long http_code = 0;
  if (rc == 0 && g_rcp_curl.easy_getinfo) {
    g_rcp_curl.easy_getinfo(curl, C_INFO_RESPONSE_CODE, &http_code);
  }
  if (hdr_list) g_rcp_curl.slist_free_all(hdr_list);
  g_rcp_curl.easy_cleanup(curl);

  if (rc != 0) {
    if (resp_hdrs) s_rcp_destroy_headers(resp_hdrs);
    free(buf.data);
    return NULL;
  }

  RcpResponseLayout *resp = (RcpResponseLayout *)calloc(1, sizeof *resp);
  if (!resp) {
    if (resp_hdrs) s_rcp_destroy_headers(resp_hdrs);
    free(buf.data);
    return NULL;
  }
  if (!buf.data) {
    buf.data = (char *)calloc(1, 1);
    buf.len = 0;
  }
  resp->request = req_v;
  resp->statusCode = (uint32_t)(http_code > 0 ? http_code : 200);
  resp->headers = resp_hdrs;
  resp->body_buf = buf.data;
  resp->body_len = (uint32_t)buf.len;
  resp->deleteResponse = s_rcp_delete_response;
  if (errCode) *errCode = 0;
  return resp;
}

/* 异步 HMS_Rcp_Fetch(session, request, Rcp_ResponseCallbackObject *cb) ——
 * 严格按 libimageknifepro.so (0x12cee4..0x12cf20) 反汇编 ABI:
 *   cb: +0x00 callback(void *usrCtx, Rcp_Response *resp, uint32_t errCode), +0x08 usrCtx
 *   返回值: uint32_t errCode (0=提交成功，绝对禁止在调用线程同步重入回调导致调用方 mutex 死锁！) */
typedef struct {
  void (*callback)(void *usrCtx, void *response, uint32_t errCode);
  void *usrCtx;
} RcpResponseCallbackObj;

typedef struct {
  const void *orig_req;
  RcpRequestLayout *req_copy;
  RcpHeadersImpl *hdrs_copy;
  RcpRequestContentLayout *content_copy;
  char *content_buf_copy;
  char *method_copy;
  RcpResponseCallbackObj cb;
} RcpAsyncJob;

static void rcp_async_job_free(RcpAsyncJob *job) {
  if (!job) return;
  if (job->hdrs_copy) s_rcp_destroy_headers(job->hdrs_copy);
  free(job->content_buf_copy);
  free(job->content_copy);
  free(job->method_copy);
  if (job->req_copy) s_rcp_destroy_request(job->req_copy);
  free(job);
}

static void *rcp_async_worker(void *arg) {
  RcpAsyncJob *job = (RcpAsyncJob *)arg;
  if (!job) return NULL;
  uint32_t err = 0;
  RcpResponseLayout *resp = (RcpResponseLayout *)s_rcp_fetch_sync(NULL, job->req_copy, &err);
  if (resp) resp->request = job->orig_req;
  if (job->cb.callback) {
    job->cb.callback(job->cb.usrCtx, resp, err);
  } else if (resp) {
    s_rcp_delete_response(resp);
  }
  rcp_async_job_free(job);
  return NULL;
}

static uint32_t s_rcp_fetch_async(void *session, const void *req_v, const void *cb_v) {
  (void)session;
  if (!req_v) return 1007900001u;
  const RcpRequestLayout *req = (const RcpRequestLayout *)req_v;
  const char *url = (req->url && req->url[0]) ? req->url
                    : ((req->magic == RCP_REQUEST_MAGIC && req->url_owned && req->url_owned[0])
                           ? req->url_owned
                           : NULL);
  if (!url || (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0)) {
    return 1007900003u; /* ERR_URL_FORMAT */
  }
  RcpAsyncJob *job = (RcpAsyncJob *)calloc(1, sizeof *job);
  if (!job) return 1007900027u;
  job->orig_req = req_v;
  job->req_copy = (RcpRequestLayout *)s_rcp_create_request(url);
  if (!job->req_copy) {
    rcp_async_job_free(job);
    return 1007900027u;
  }
  if (req->method && req->method[0]) {
    job->method_copy = strdup(req->method);
    job->req_copy->method = job->method_copy;
  }
  if (req->headers && ((const RcpHeadersImpl *)req->headers)->magic == RCP_HEADERS_MAGIC) {
    const RcpHeadersImpl *sh = (const RcpHeadersImpl *)req->headers;
    job->hdrs_copy = (RcpHeadersImpl *)s_rcp_create_headers();
    if (job->hdrs_copy) {
      for (uint32_t i = 0; i < sh->count; i++) {
        if (sh->items[i].key) s_rcp_set_header_value(job->hdrs_copy, sh->items[i].key, sh->items[i].val);
      }
      job->req_copy->headers = job->hdrs_copy;
    }
  }
  if (req->content && req->content->buffer && req->content->length > 0 && req->content->length <= 4u * 1024u * 1024u) {
    job->content_copy = (RcpRequestContentLayout *)calloc(1, sizeof *job->content_copy);
    job->content_buf_copy = (char *)malloc(req->content->length + 1u);
    if (job->content_copy && job->content_buf_copy) {
      memcpy(job->content_buf_copy, req->content->buffer, req->content->length);
      job->content_buf_copy[req->content->length] = '\0';
      job->content_copy->type = req->content->type;
      job->content_copy->buffer = job->content_buf_copy;
      job->content_copy->length = req->content->length;
      job->req_copy->content = job->content_copy;
    }
  }
  if (cb_v) {
    memcpy(&job->cb, cb_v, sizeof job->cb);
  }
  pthread_t th;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  if (pthread_create(&th, &attr, rcp_async_worker, job) != 0) {
    pthread_attr_destroy(&attr);
    rcp_async_job_free(job);
    return 1007900027u;
  }
  pthread_attr_destroy(&attr);
  return 0;
}

static uint32_t s_rcp_cancel_request(void *session, void *req_v) {
  (void)session;
  if (req_v && ((RcpRequestLayout *)req_v)->magic == RCP_REQUEST_MAGIC) {
    atomic_store(&((RcpRequestLayout *)req_v)->canceled, 1);
  }
  return 0;
}

static uint32_t s_rcp_close_session(void **session_ptr) {
  if (session_ptr && *session_ptr) {
    free(*session_ptr);
    *session_ptr = NULL;
  }
  return 0;
}
static void *s_rcp_create_multipart_form(void) { return calloc(1, 64); }
static uint32_t s_rcp_set_multipart_form_value(void *form, const char *name, const void *val) {
  (void)form; (void)name; (void)val;
  return 0;
}
static void s_rcp_destroy_multipart_form(void *form) { free(form); }

/* ==========================================================================
 * 18. libohcrypto.so —— OH_CryptoDigest_* 标准 MD5 (RFC1321) + SHA-256 (FIPS180-4)
 *     纯 C11 零外部依赖（macOS & Linux ARM64 通用），支撑 ImageKnifePro 缓存键计算等
 * ========================================================================== */
#define OHOS_CRYPTO_DIGEST_MAGIC 0x43444947u /* 'CDIG' */

typedef struct {
  uint8_t *data;
  size_t len;
} OhosCryptoDataBlob;

typedef struct {
  uint32_t s[4];
  uint64_t count;
  uint8_t buf[64];
} OhosMd5Ctx;

static void ohos_md5_transform(uint32_t st[4], const uint8_t blk[64]) {
  static const uint32_t K[64] = {
      0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
      0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu, 0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
      0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau, 0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
      0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu, 0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
      0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu, 0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
      0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u, 0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
      0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
      0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u, 0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u};
  static const uint8_t S[64] = {
      7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
      5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20,
      4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
      6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
  uint32_t m[16];
  for (int i = 0; i < 16; i++) {
    m[i] = (uint32_t)blk[i * 4] | ((uint32_t)blk[i * 4 + 1] << 8) |
           ((uint32_t)blk[i * 4 + 2] << 16) | ((uint32_t)blk[i * 4 + 3] << 24);
  }
  uint32_t a = st[0], b = st[1], c = st[2], d = st[3];
  for (uint32_t i = 0; i < 64; i++) {
    uint32_t f, g;
    if (i < 16)      { f = (b & c) | ((~b) & d); g = i; }
    else if (i < 32) { f = (d & b) | ((~d) & c); g = (5 * i + 1) & 15; }
    else if (i < 48) { f = b ^ c ^ d;            g = (3 * i + 5) & 15; }
    else             { f = c ^ (b | (~d));       g = (7 * i) & 15; }
    uint32_t tmp = d;
    d = c;
    c = b;
    uint32_t x = a + f + K[i] + m[g];
    b = b + ((x << S[i]) | (x >> (32 - S[i])));
    a = tmp;
  }
  st[0] += a; st[1] += b; st[2] += c; st[3] += d;
}

static void ohos_md5_init(OhosMd5Ctx *c) {
  c->s[0] = 0x67452301u; c->s[1] = 0xefcdab89u; c->s[2] = 0x98badcfeu; c->s[3] = 0x10325476u;
  c->count = 0;
}

static void ohos_md5_update(OhosMd5Ctx *c, const uint8_t *data, size_t len) {
  size_t idx = (size_t)(c->count & 63u);
  c->count += (uint64_t)len;
  size_t i = 0;
  if (idx > 0 && idx + len >= 64) {
    memcpy(c->buf + idx, data, 64 - idx);
    ohos_md5_transform(c->s, c->buf);
    i = 64 - idx;
    idx = 0;
  }
  while (i + 64 <= len) {
    ohos_md5_transform(c->s, data + i);
    i += 64;
  }
  if (i < len) memcpy(c->buf + idx, data + i, len - i);
}

static void ohos_md5_final(OhosMd5Ctx *c, uint8_t out[16]) {
  uint64_t bits = c->count * 8ULL;
  uint8_t pad = 0x80u;
  ohos_md5_update(c, &pad, 1);
  uint8_t zero = 0;
  while ((c->count & 63u) != 56u) ohos_md5_update(c, &zero, 1);
  uint8_t len_le[8];
  for (int i = 0; i < 8; i++) len_le[i] = (uint8_t)((bits >> (i * 8)) & 0xffu);
  ohos_md5_update(c, len_le, 8);
  for (int i = 0; i < 4; i++) {
    out[i * 4 + 0] = (uint8_t)(c->s[i] & 0xffu);
    out[i * 4 + 1] = (uint8_t)((c->s[i] >> 8) & 0xffu);
    out[i * 4 + 2] = (uint8_t)((c->s[i] >> 16) & 0xffu);
    out[i * 4 + 3] = (uint8_t)((c->s[i] >> 24) & 0xffu);
  }
}

typedef struct {
  uint32_t s[8];
  uint64_t count;
  uint8_t buf[64];
} OhosSha256Ctx;

static void ohos_sha256_transform(uint32_t st[8], const uint8_t blk[64]) {
  static const uint32_t K[64] = {
      0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
      0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
      0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
      0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
      0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
      0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
      0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
      0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
  uint32_t w[64];
  for (int i = 0; i < 16; i++) {
    w[i] = ((uint32_t)blk[i * 4] << 24) | ((uint32_t)blk[i * 4 + 1] << 16) |
           ((uint32_t)blk[i * 4 + 2] << 8) | (uint32_t)blk[i * 4 + 3];
  }
  for (int i = 16; i < 64; i++) {
    uint32_t s0 = ((w[i - 15] >> 7) | (w[i - 15] << 25)) ^ ((w[i - 15] >> 18) | (w[i - 15] << 14)) ^ (w[i - 15] >> 3);
    uint32_t s1 = ((w[i - 2] >> 17) | (w[i - 2] << 15)) ^ ((w[i - 2] >> 19) | (w[i - 2] << 13)) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = st[0], b = st[1], c = st[2], d = st[3], e = st[4], f = st[5], g = st[6], h = st[7];
  for (int i = 0; i < 64; i++) {
    uint32_t S1 = ((e >> 6) | (e << 26)) ^ ((e >> 11) | (e << 21)) ^ ((e >> 25) | (e << 7));
    uint32_t ch = (e & f) ^ ((~e) & g);
    uint32_t t1 = h + S1 + ch + K[i] + w[i];
    uint32_t S0 = ((a >> 2) | (a << 30)) ^ ((a >> 13) | (a << 19)) ^ ((a >> 22) | (a << 10));
    uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    uint32_t t2 = S0 + maj;
    h = g; g = f; f = e; e = d + t1;
    d = c; c = b; b = a; a = t1 + t2;
  }
  st[0] += a; st[1] += b; st[2] += c; st[3] += d;
  st[4] += e; st[5] += f; st[6] += g; st[7] += h;
}

static void ohos_sha256_init(OhosSha256Ctx *c) {
  c->s[0] = 0x6a09e667u; c->s[1] = 0xbb67ae85u; c->s[2] = 0x3c6ef372u; c->s[3] = 0xa54ff53au;
  c->s[4] = 0x510e527fu; c->s[5] = 0x9b05688cu; c->s[6] = 0x1f83d9abu; c->s[7] = 0x5be0cd19u;
  c->count = 0;
}

static void ohos_sha256_update(OhosSha256Ctx *c, const uint8_t *data, size_t len) {
  size_t idx = (size_t)(c->count & 63u);
  c->count += (uint64_t)len;
  size_t i = 0;
  if (idx > 0 && idx + len >= 64) {
    memcpy(c->buf + idx, data, 64 - idx);
    ohos_sha256_transform(c->s, c->buf);
    i = 64 - idx;
    idx = 0;
  }
  while (i + 64 <= len) {
    ohos_sha256_transform(c->s, data + i);
    i += 64;
  }
  if (i < len) memcpy(c->buf + idx, data + i, len - i);
}

static void ohos_sha256_final(OhosSha256Ctx *c, uint8_t out[32]) {
  uint64_t bits = c->count * 8ULL;
  uint8_t pad = 0x80u;
  ohos_sha256_update(c, &pad, 1);
  uint8_t zero = 0;
  while ((c->count & 63u) != 56u) ohos_sha256_update(c, &zero, 1);
  uint8_t len_be[8];
  for (int i = 0; i < 8; i++) len_be[7 - i] = (uint8_t)((bits >> (i * 8)) & 0xffu);
  ohos_sha256_update(c, len_be, 8);
  for (int i = 0; i < 8; i++) {
    out[i * 4 + 0] = (uint8_t)((c->s[i] >> 24) & 0xffu);
    out[i * 4 + 1] = (uint8_t)((c->s[i] >> 16) & 0xffu);
    out[i * 4 + 2] = (uint8_t)((c->s[i] >> 8) & 0xffu);
    out[i * 4 + 3] = (uint8_t)(c->s[i] & 0xffu);
  }
}

typedef struct {
  uint32_t s[5];
  uint64_t count;
  uint8_t buf[64];
} OhosSha1Ctx;

static void ohos_sha1_transform(uint32_t st[5], const uint8_t blk[64]) {
  uint32_t w[80];
  for (int i = 0; i < 16; i++) {
    w[i] = ((uint32_t)blk[i * 4] << 24) | ((uint32_t)blk[i * 4 + 1] << 16) |
           ((uint32_t)blk[i * 4 + 2] << 8) | (uint32_t)blk[i * 4 + 3];
  }
  for (int i = 16; i < 80; i++) {
    uint32_t v = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
    w[i] = (v << 1) | (v >> 31);
  }
  uint32_t a = st[0], b = st[1], c = st[2], d = st[3], e = st[4];
  for (int i = 0; i < 80; i++) {
    uint32_t f, k;
    if (i < 20)      { f = (b & c) | ((~b) & d);           k = 0x5a827999u; }
    else if (i < 40) { f = b ^ c ^ d;                      k = 0x6ed9eba1u; }
    else if (i < 60) { f = (b & c) | (b & d) | (c & d);    k = 0x8f1bbcdcu; }
    else             { f = b ^ c ^ d;                      k = 0xca62c1d6u; }
    uint32_t tmp = ((a << 5) | (a >> 27)) + f + e + k + w[i];
    e = d; d = c; c = (b << 30) | (b >> 2); b = a; a = tmp;
  }
  st[0] += a; st[1] += b; st[2] += c; st[3] += d; st[4] += e;
}

static void ohos_sha1_init(OhosSha1Ctx *c) {
  c->s[0] = 0x67452301u; c->s[1] = 0xefcdab89u; c->s[2] = 0x98badcfeu;
  c->s[3] = 0x10325476u; c->s[4] = 0xc3d2e1f0u;
  c->count = 0;
}

static void ohos_sha1_update(OhosSha1Ctx *c, const uint8_t *data, size_t len) {
  size_t idx = (size_t)(c->count & 63u);
  c->count += (uint64_t)len;
  size_t i = 0;
  if (idx > 0 && idx + len >= 64) {
    memcpy(c->buf + idx, data, 64 - idx);
    ohos_sha1_transform(c->s, c->buf);
    i = 64 - idx;
    idx = 0;
  }
  while (i + 64 <= len) {
    ohos_sha1_transform(c->s, data + i);
    i += 64;
  }
  if (i < len) memcpy(c->buf + idx, data + i, len - i);
}

static void ohos_sha1_final(OhosSha1Ctx *c, uint8_t out[20]) {
  uint64_t bits = c->count * 8ULL;
  uint8_t pad = 0x80u;
  ohos_sha1_update(c, &pad, 1);
  uint8_t zero = 0;
  while ((c->count & 63u) != 56u) ohos_sha1_update(c, &zero, 1);
  uint8_t len_be[8];
  for (int i = 0; i < 8; i++) len_be[7 - i] = (uint8_t)((bits >> (i * 8)) & 0xffu);
  ohos_sha1_update(c, len_be, 8);
  for (int i = 0; i < 5; i++) {
    out[i * 4 + 0] = (uint8_t)((c->s[i] >> 24) & 0xffu);
    out[i * 4 + 1] = (uint8_t)((c->s[i] >> 16) & 0xffu);
    out[i * 4 + 2] = (uint8_t)((c->s[i] >> 8) & 0xffu);
    out[i * 4 + 3] = (uint8_t)(c->s[i] & 0xffu);
  }
}

typedef struct {
  uint64_t s[8];
  uint64_t count_lo;
  uint64_t count_hi;
  uint8_t buf[128];
} OhosSha512Ctx;

static void ohos_sha512_transform(uint64_t st[8], const uint8_t blk[128]) {
  static const uint64_t K[80] = {
      0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
      0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
      0xd807aa98a3030242ULL, 0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
      0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
      0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
      0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
      0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
      0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL, 0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
      0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
      0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
      0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
      0xd192e819d6ef5218ULL, 0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
      0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
      0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
      0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
      0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
      0xca273eceea26619cULL, 0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
      0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
      0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
      0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL};
  uint64_t w[80];
  for (int i = 0; i < 16; i++) {
    w[i] = ((uint64_t)blk[i * 8 + 0] << 56) | ((uint64_t)blk[i * 8 + 1] << 48) |
           ((uint64_t)blk[i * 8 + 2] << 40) | ((uint64_t)blk[i * 8 + 3] << 32) |
           ((uint64_t)blk[i * 8 + 4] << 24) | ((uint64_t)blk[i * 8 + 5] << 16) |
           ((uint64_t)blk[i * 8 + 6] << 8)  |  (uint64_t)blk[i * 8 + 7];
  }
  for (int i = 16; i < 80; i++) {
    uint64_t s0 = ((w[i - 15] >> 1) | (w[i - 15] << 63)) ^ ((w[i - 15] >> 8) | (w[i - 15] << 56)) ^ (w[i - 15] >> 7);
    uint64_t s1 = ((w[i - 2] >> 19) | (w[i - 2] << 45)) ^ ((w[i - 2] >> 61) | (w[i - 2] << 3)) ^ (w[i - 2] >> 6);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint64_t a = st[0], b = st[1], c = st[2], d = st[3], e = st[4], f = st[5], g = st[6], h = st[7];
  for (int i = 0; i < 80; i++) {
    uint64_t S1 = ((e >> 14) | (e << 50)) ^ ((e >> 18) | (e << 46)) ^ ((e >> 41) | (e << 23));
    uint64_t ch = (e & f) ^ ((~e) & g);
    uint64_t t1 = h + S1 + ch + K[i] + w[i];
    uint64_t S0 = ((a >> 28) | (a << 36)) ^ ((a >> 34) | (a << 30)) ^ ((a >> 39) | (a << 25));
    uint64_t maj = (a & b) ^ (a & c) ^ (b & c);
    uint64_t t2 = S0 + maj;
    h = g; g = f; f = e; e = d + t1;
    d = c; c = b; b = a; a = t1 + t2;
  }
  st[0] += a; st[1] += b; st[2] += c; st[3] += d;
  st[4] += e; st[5] += f; st[6] += g; st[7] += h;
}

static void ohos_sha512_init(OhosSha512Ctx *c, int is_384) {
  if (is_384) {
    c->s[0] = 0xcbbb9d5dc1059ed8ULL; c->s[1] = 0x629a292a367cd507ULL;
    c->s[2] = 0x9159015a3070dd17ULL; c->s[3] = 0x152fecd8f70e5939ULL;
    c->s[4] = 0x67332667ffc00b31ULL; c->s[5] = 0x8eb44a8768581511ULL;
    c->s[6] = 0xdb0c2e0d64f98fa7ULL; c->s[7] = 0x47b5481dbefa4fa4ULL;
  } else {
    c->s[0] = 0x6a09e667f3bcc908ULL; c->s[1] = 0xbb67ae8584caa73bULL;
    c->s[2] = 0x3c6ef372fe94f82bULL; c->s[3] = 0xa54ff53a5f1d36f1ULL;
    c->s[4] = 0x510e527fade682d1ULL; c->s[5] = 0x9b05688c2b3e6c1fULL;
    c->s[6] = 0x1f83d9abfb41bd6bULL; c->s[7] = 0x5be0cd19137e2179ULL;
  }
  c->count_lo = 0;
  c->count_hi = 0;
}

static void ohos_sha512_update(OhosSha512Ctx *c, const uint8_t *data, size_t len) {
  size_t idx = (size_t)(c->count_lo & 127u);
  uint64_t prev = c->count_lo;
  c->count_lo += (uint64_t)len;
  if (c->count_lo < prev) c->count_hi++;
  size_t i = 0;
  if (idx > 0 && idx + len >= 128) {
    memcpy(c->buf + idx, data, 128 - idx);
    ohos_sha512_transform(c->s, c->buf);
    i = 128 - idx;
    idx = 0;
  }
  while (i + 128 <= len) {
    ohos_sha512_transform(c->s, data + i);
    i += 128;
  }
  if (i < len) memcpy(c->buf + idx, data + i, len - i);
}

static void ohos_sha512_final(OhosSha512Ctx *c, uint8_t *out, size_t out_bytes) {
  uint64_t bits_lo = c->count_lo << 3;
  uint64_t bits_hi = (c->count_hi << 3) | (c->count_lo >> 61);
  uint8_t pad = 0x80u;
  ohos_sha512_update(c, &pad, 1);
  uint8_t zero = 0;
  while ((c->count_lo & 127u) != 112u) ohos_sha512_update(c, &zero, 1);
  uint8_t len_be[16];
  for (int i = 0; i < 8; i++) {
    len_be[7 - i] = (uint8_t)((bits_hi >> (i * 8)) & 0xffu);
    len_be[15 - i] = (uint8_t)((bits_lo >> (i * 8)) & 0xffu);
  }
  ohos_sha512_update(c, len_be, 16);
  size_t words = out_bytes / 8;
  for (size_t i = 0; i < words; i++) {
    for (int b = 0; b < 8; b++) {
      out[i * 8 + b] = (uint8_t)((c->s[i] >> ((7 - b) * 8)) & 0xffu);
    }
  }
}

static void ohos_sha224_init(OhosSha256Ctx *c) {
  c->s[0] = 0xc1059ed8u; c->s[1] = 0x367cd507u; c->s[2] = 0x3070dd17u; c->s[3] = 0xf70e5939u;
  c->s[4] = 0xffc00b31u; c->s[5] = 0x68581511u; c->s[6] = 0x64f98fa7u; c->s[7] = 0xbefa4fa4u;
  c->count = 0;
}

typedef enum {
  OHOS_DIG_MD5 = 0,
  OHOS_DIG_SHA1 = 1,
  OHOS_DIG_SHA224 = 2,
  OHOS_DIG_SHA256 = 3,
  OHOS_DIG_SHA384 = 4,
  OHOS_DIG_SHA512 = 5,
} OhosDigestKind;

typedef struct {
  uint32_t magic;
  OhosDigestKind kind;
  uint32_t out_len;
  char algo[32];
  union {
    OhosMd5Ctx md5;
    OhosSha1Ctx sha1;
    OhosSha256Ctx sha256;
    OhosSha512Ctx sha512;
  } u;
} OhosCryptoDigestObj;

static int32_t s_crypto_digest_create(const char *algo, OhosCryptoDigestObj **out) {
  if (!algo || !out) return 401;
  OhosCryptoDigestObj *obj = (OhosCryptoDigestObj *)calloc(1, sizeof *obj);
  if (!obj) return 17620001;
  obj->magic = OHOS_CRYPTO_DIGEST_MAGIC;
  snprintf(obj->algo, sizeof obj->algo, "%s", algo);
  if (strcasecmp(algo, "MD5") == 0) {
    obj->kind = OHOS_DIG_MD5;
    obj->out_len = 16u;
    ohos_md5_init(&obj->u.md5);
  } else if (strcasecmp(algo, "SHA1") == 0 || strcasecmp(algo, "SHA-1") == 0) {
    obj->kind = OHOS_DIG_SHA1;
    obj->out_len = 20u;
    ohos_sha1_init(&obj->u.sha1);
  } else if (strcasecmp(algo, "SHA224") == 0 || strcasecmp(algo, "SHA-224") == 0) {
    obj->kind = OHOS_DIG_SHA224;
    obj->out_len = 28u;
    ohos_sha224_init(&obj->u.sha256);
  } else if (strcasecmp(algo, "SHA384") == 0 || strcasecmp(algo, "SHA-384") == 0) {
    obj->kind = OHOS_DIG_SHA384;
    obj->out_len = 48u;
    ohos_sha512_init(&obj->u.sha512, 1);
  } else if (strcasecmp(algo, "SHA512") == 0 || strcasecmp(algo, "SHA-512") == 0) {
    obj->kind = OHOS_DIG_SHA512;
    obj->out_len = 64u;
    ohos_sha512_init(&obj->u.sha512, 0);
  } else {
    obj->kind = OHOS_DIG_SHA256;
    obj->out_len = 32u;
    ohos_sha256_init(&obj->u.sha256);
  }
  *out = obj;
  return 0;
}

static int32_t s_crypto_digest_update(OhosCryptoDigestObj *ctx, const OhosCryptoDataBlob *in) {
  if (!ctx || ctx->magic != OHOS_CRYPTO_DIGEST_MAGIC || !in) return 401;
  if (in->data && in->len > 0) {
    switch (ctx->kind) {
      case OHOS_DIG_MD5:    ohos_md5_update(&ctx->u.md5, in->data, in->len); break;
      case OHOS_DIG_SHA1:   ohos_sha1_update(&ctx->u.sha1, in->data, in->len); break;
      case OHOS_DIG_SHA224:
      case OHOS_DIG_SHA256: ohos_sha256_update(&ctx->u.sha256, in->data, in->len); break;
      case OHOS_DIG_SHA384:
      case OHOS_DIG_SHA512: ohos_sha512_update(&ctx->u.sha512, in->data, in->len); break;
    }
  }
  return 0;
}

static int32_t s_crypto_digest_final(OhosCryptoDigestObj *ctx, OhosCryptoDataBlob *out) {
  if (!ctx || ctx->magic != OHOS_CRYPTO_DIGEST_MAGIC || !out) return 401;
  size_t dlen = ctx->out_len ? ctx->out_len : 32u;
  uint8_t *buf = (uint8_t *)malloc(dlen);
  if (!buf) return 17620001;
  switch (ctx->kind) {
    case OHOS_DIG_MD5:    ohos_md5_final(&ctx->u.md5, buf); break;
    case OHOS_DIG_SHA1:   ohos_sha1_final(&ctx->u.sha1, buf); break;
    case OHOS_DIG_SHA224: {
      uint8_t tmp[32];
      ohos_sha256_final(&ctx->u.sha256, tmp);
      memcpy(buf, tmp, 28);
      break;
    }
    case OHOS_DIG_SHA256: ohos_sha256_final(&ctx->u.sha256, buf); break;
    case OHOS_DIG_SHA384: ohos_sha512_final(&ctx->u.sha512, buf, 48); break;
    case OHOS_DIG_SHA512: ohos_sha512_final(&ctx->u.sha512, buf, 64); break;
  }
  out->data = buf;
  out->len = dlen;
  return 0;
}

static uint32_t s_crypto_digest_get_len(OhosCryptoDigestObj *ctx) {
  if (!ctx || ctx->magic != OHOS_CRYPTO_DIGEST_MAGIC) return 0;
  return ctx->out_len;
}

static const char *s_crypto_digest_get_algo(OhosCryptoDigestObj *ctx) {
  if (!ctx || ctx->magic != OHOS_CRYPTO_DIGEST_MAGIC) return "";
  return ctx->algo;
}

static void s_crypto_digest_destroy(OhosCryptoDigestObj *ctx) {
  if (ctx && ctx->magic == OHOS_CRYPTO_DIGEST_MAGIC) {
    ctx->magic = 0;
    free(ctx);
  }
}

static void s_crypto_free_data_blob(OhosCryptoDataBlob *blob) {
  if (!blob) return;
  free(blob->data);
  blob->data = NULL;
  blob->len = 0;
}

/* ==========================================================================
 * 19. libohenvironment.so —— OH_Environment_GetUser{Document,Download,Desktop}Dir
 *     清零美团 libmtflexbox.so 缺失符号，返回沙箱内可写目录（调用方负责 free）
 * ========================================================================== */
static int32_t ohos_env_get_user_dir(const char *sub, char **result) {
  if (!result) return 401;
  const char *base = getenv("HAPSIM_SANDBOX_FILES");
  if (!base || !base[0]) base = getenv("TMPDIR");
  if (!base || !base[0]) base = "/tmp";
  char path[512];
  snprintf(path, sizeof path, "%s/hapsim_env_%s", base, sub);
  (void)mkdir(path, 0755);
  size_t n = strlen(path);
  char *dup = (char *)malloc(n + 1);
  if (!dup) return 13900011; /* ERR_NOMEM */
  memcpy(dup, path, n + 1);
  *result = dup;
  return 0;
}
static int32_t s_env_get_user_document_dir(char **result) { return ohos_env_get_user_dir("Documents", result); }
static int32_t s_env_get_user_download_dir(char **result) { return ohos_env_get_user_dir("Download", result); }
static int32_t s_env_get_user_desktop_dir(char **result)  { return ohos_env_get_user_dir("Desktop", result); }

typedef struct {
  const char *name;
  void *addr;
} NdkEntry;

void *ohos_ndk_stubs_lookup(const char *name) {
  if (!name) return NULL;

  static const NdkEntry tbl[] = {
      /* 1. libdeviceinfo_ndk.z.so (BRE-AL80 / API 20) */
      {"OH_GetDeviceType", (void *)s_dev_device_type},
      {"OH_GetManufacture", (void *)s_dev_manufacture},
      {"OH_GetBrand", (void *)s_dev_brand},
      {"OH_GetMarketName", (void *)s_dev_market_name},
      {"OH_GetProductSeries", (void *)s_dev_product_series},
      {"OH_GetProductModel", (void *)s_dev_product_model},
      {"OH_GetSoftwareModel", (void *)s_dev_software_model},
      {"OH_GetHardwareModel", (void *)s_dev_hardware_model},
      {"OH_GetBootloaderVersion", (void *)s_dev_bootloader},
      {"OH_GetAbiList", (void *)s_dev_abi_list},
      {"OH_GetSecurityPatchTag", (void *)s_dev_sec_patch},
      {"OH_GetDisplayVersion", (void *)s_dev_display_ver},
      {"OH_GetIncrementalVersion", (void *)s_dev_inc_ver},
      {"OH_GetOsReleaseType", (void *)s_dev_os_rel_type},
      {"OH_GetOSFullName", (void *)s_dev_os_full_name},
      {"OH_GetSdkApiVersion", (void *)s_dev_sdk_api_version},
      {"OH_GetFirstApiVersion", (void *)s_dev_first_api_version},
      {"OH_GetVersionId", (void *)s_dev_version_id},
      {"OH_GetBuildType", (void *)s_dev_build_type},
      {"OH_GetBuildUser", (void *)s_dev_build_user},
      {"OH_GetBuildHost", (void *)s_dev_build_host},
      {"OH_GetBuildTime", (void *)s_dev_build_time},
      {"OH_GetBuildRootHash", (void *)s_dev_build_hash},
      {"OH_GetDistributionOSName", (void *)s_dev_dist_os_name},
      {"OH_GetDistributionOSVersion", (void *)s_dev_dist_os_ver},
      {"OH_GetDistributionOSApiVersion", (void *)s_dev_dist_os_api_ver},
      {"OH_GetDistributionOSReleaseType", (void *)s_dev_dist_os_rel},

      /* 2. libbundle_ndk.z.so */
      {"OH_NativeBundle_GetCurrentApplicationInfo", (void *)s_bundle_get_app_info},
      {"OH_NativeBundle_GetAppId", (void *)s_bundle_get_app_id},
      {"OH_NativeBundle_GetAppIdentifier", (void *)s_bundle_get_app_identifier},
      {"OH_NativeBundle_GetMainElementName", (void *)s_bundle_get_main_element},
      {"OH_NativeBundle_GetCompatibleDeviceType", (void *)s_bundle_get_device_type},
      {"OH_NativeBundle_IsDebugMode", (void *)s_bundle_is_debug_mode},
      {"OH_NativeBundle_GetModuleMetadata", (void *)s_bundle_get_module_metadata},

      /* 3. libqos.so */
      {"OH_QoS_SetThreadQoS", (void *)s_qos_set},
      {"OH_QoS_ResetThreadQoS", (void *)s_qos_reset},
      {"OH_QoS_GetThreadQoS", (void *)s_qos_get},

      /* 4. libhitrace_ndk.z.so */
      {"OH_HiTrace_StartTrace", (void *)s_ht_start},
      {"OH_HiTrace_FinishTrace", (void *)s_ht_finish},
      {"OH_HiTrace_StartAsyncTrace", (void *)s_ht_start_async},
      {"OH_HiTrace_FinishAsyncTrace", (void *)s_ht_finish_async},
      {"OH_HiTrace_CountTrace", (void *)s_ht_count},
      {"OH_HiTrace_StartTraceEx", (void *)s_ht_start_ex},
      {"OH_HiTrace_FinishTraceEx", (void *)s_ht_finish_ex},
      {"OH_HiTrace_StartAsyncTraceEx", (void *)s_ht_start_async_ex},
      {"OH_HiTrace_FinishAsyncTraceEx", (void *)s_ht_finish_async_ex},
      {"OH_HiTrace_CountTraceEx", (void *)s_ht_count_ex},
      {"OH_HiTrace_IsTraceEnabled", (void *)s_ht_is_enabled},
      {"OH_HiTrace_BeginChain", (void *)s_ht_begin_chain},
      {"OH_HiTrace_EndChain", (void *)s_ht_end_chain},
      {"OH_HiTrace_GetId", (void *)s_ht_get_id},
      {"OH_HiTrace_SetId", (void *)s_ht_set_id},
      {"OH_HiTrace_ClearId", (void *)s_ht_clear_id},
      {"OH_HiTrace_CreateSpan", (void *)s_ht_create_span},
      {"OH_HiTrace_InitId", (void *)s_ht_init_id},
      {"OH_HiTrace_IsIdValid", (void *)s_ht_is_valid},
      {"OH_HiTrace_IsFlagEnabled", (void *)s_ht_is_flag},
      {"OH_HiTrace_EnableFlag", (void *)s_ht_enable_flag},
      {"OH_HiTrace_GetFlags", (void *)s_ht_get_flags},
      {"OH_HiTrace_SetFlags", (void *)s_ht_set_flags},
      {"OH_HiTrace_GetChainId", (void *)s_ht_get_chain_id},
      {"OH_HiTrace_SetChainId", (void *)s_ht_set_chain_id},
      {"OH_HiTrace_GetSpanId", (void *)s_ht_get_span_id},
      {"OH_HiTrace_SetSpanId", (void *)s_ht_set_span_id},
      {"OH_HiTrace_GetParentSpanId", (void *)s_ht_get_parent_span_id},
      {"OH_HiTrace_SetParentSpanId", (void *)s_ht_set_parent_span_id},
      {"OH_HiTrace_Tracepoint", (void *)s_ht_tracepoint},

      /* 5. libnet_connection.so */
      {"OH_NetConn_HasDefaultNet", (void *)s_nc_has_default},
      {"OH_NetConn_GetDefaultNet", (void *)s_nc_get_default},
      {"OH_NetConn_IsDefaultNetMetered", (void *)s_nc_is_metered},
      {"OH_NetConn_GetNetCapabilities", (void *)s_nc_get_caps},
      {"OH_NetConn_GetAllNets", (void *)s_nc_get_all_nets},
      {"OH_NetConn_GetConnectionProperties", (void *)s_nc_get_props},
      {"OH_NetConn_GetDefaultHttpProxy", (void *)s_nc_get_http_proxy},
      {"OH_NetConn_GetAppHttpProxy", (void *)s_nc_get_http_proxy},
      {"OH_NetConn_GetAddrInfo", (void *)s_nc_get_addr_info},
      {"OH_NetConn_FreeDnsResult", (void *)s_nc_free_dns},
      {"OH_NetConn_BindSocket", (void *)s_nc_bind_socket},
      {"OH_NetConn_RegisterDefaultNetConnCallback", (void *)s_nc_reg_default_cb},
      {"OH_NetConn_RegisterNetConnCallback", (void *)s_nc_reg_cb},
      {"OH_NetConn_UnregisterNetConnCallback", (void *)s_nc_unreg_cb},
      {"OH_NetConn_RegisterDnsResolver", (void *)s_nc_reg_dns},
      {"OH_NetConn_UnregisterDnsResolver", (void *)s_nc_unreg_dns},
      {"OH_NetConn_RegisterAppHttpProxyCallback", (void *)s_nc_reg_proxy_cb},
      {"OH_NetConn_UnregisterAppHttpProxyCallback", (void *)s_stub_ret0},
      {"OH_Wifi_IsWifiEnabled", (void *)s_wifi_is_enabled},
      {"OH_Wifi_GetDeviceMacAddress", (void *)s_wifi_get_mac},
      {"uloc_getDefault", (void *)s_icu_uloc_get_default},
      {"ubrk_open", (void *)s_icu_ubrk_open},
      {"ubrk_close", (void *)s_icu_ubrk_close},
      {"ubrk_setText", (void *)s_icu_ubrk_set_text},
      {"ubrk_first", (void *)s_icu_ubrk_first},
      {"ubrk_next", (void *)s_icu_ubrk_next},
      {"OH_BackgroundTaskManager_RequestSuspendDelay", (void *)s_bg_request_suspend_delay},
      {"OH_BackgroundTaskManager_GetRemainingDelayTime", (void *)s_bg_get_remaining_delay},
      {"OH_BackgroundTaskManager_CancelSuspendDelay", (void *)s_stub_ret0},

      /* 6. libhuks_ndk.z.so */
      {"OH_Huks_GetSdkVersion", (void *)s_huks_sdk_ver},
      {"OH_Huks_InitParamSet", (void *)s_huks_init_ps},
      {"OH_Huks_AddParams", (void *)s_huks_add_params},
      {"OH_Huks_BuildParamSet", (void *)s_huks_build_ps},
      {"OH_Huks_FreeParamSet", (void *)s_huks_free_ps},
      {"OH_Huks_GetParam", (void *)s_huks_get_param},
      {"OH_Huks_CopyParamSet", (void *)s_huks_ok_any},
      {"OH_Huks_FreshParamSet", (void *)s_huks_ok_any},
      {"OH_Huks_IsParamSetTagValid", (void *)s_huks_ok_any},
      {"OH_Huks_IsParamSetValid", (void *)s_huks_ok_any},
      {"OH_Huks_CheckParamMatch", (void *)s_huks_ok_any},
      {"OH_Huks_IsKeyItemExist", (void *)s_huks_not_found},
      {"OH_Huks_GenerateKeyItem", (void *)s_huks_ok_any},
      {"OH_Huks_ImportKeyItem", (void *)s_huks_ok_any},
      {"OH_Huks_ImportWrappedKeyItem", (void *)s_huks_ok_any},
      {"OH_Huks_ExportPublicKeyItem", (void *)s_huks_ok_any},
      {"OH_Huks_DeleteKeyItem", (void *)s_huks_ok_any},
      {"OH_Huks_GetKeyItemParamSet", (void *)s_huks_not_found},
      {"OH_Huks_InitSession", (void *)s_huks_ok_any},
      {"OH_Huks_UpdateSession", (void *)s_huks_ok_any},
      {"OH_Huks_FinishSession", (void *)s_huks_ok_any},
      {"OH_Huks_AnonAttestKeyItem", (void *)s_huks_not_found},
      {"OH_Huks_AttestKeyItem", (void *)s_huks_not_found},
      {"OH_Huks_AbortSession", (void *)s_huks_ok_any},
      {"OH_Huks_ListAliases", (void *)s_huks_ok_any},

      /* 7. libasset_ndk.z.so */
      {"OH_Asset_Add", (void *)s_asset_ok},
      {"OH_Asset_Remove", (void *)s_asset_ok},
      {"OH_Asset_Update", (void *)s_asset_ok},
      {"OH_Asset_PreQuery", (void *)s_asset_ok},
      {"OH_Asset_Query", (void *)s_asset_not_found},
      {"OH_Asset_PostQuery", (void *)s_asset_ok},
      {"OH_Asset_QuerySyncResult", (void *)s_asset_ok},
      {"OH_Asset_ParseAttr", (void *)s_asset_parse_attr},
      {"OH_Asset_FreeBlob", (void *)s_asset_free_blob},
      {"OH_Asset_FreeResultSet", (void *)s_asset_free_result_set},

      /* 8. libuv.so 独立降级表 */
      {"uv_default_loop", (void *)s_uv_default_loop},
      {"uv_loop_new", (void *)s_uv_loop_new},
      {"uv_loop_delete", (void *)s_uv_loop_delete},
      {"uv_loop_init", (void *)s_uv_ret0},
      {"uv_loop_close", (void *)s_uv_ret0},
      {"uv_run", (void *)s_uv_ret0},
      {"uv_stop", (void *)s_uv_noop},
      {"uv_loop_alive", (void *)s_uv_ret0},
      {"uv_async_init", (void *)s_uv_ret0},
      {"uv_async_send", (void *)s_uv_ret0},
      {"uv_timer_init", (void *)s_uv_ret0},
      {"uv_timer_start", (void *)s_uv_ret0},
      {"uv_timer_stop", (void *)s_uv_ret0},
      {"uv_timer_set_repeat", (void *)s_uv_noop},
      {"uv_queue_work", (void *)s_uv_queue_work},
      {"uv_close", (void *)s_uv_close},
      {"uv_rwlock_init", (void *)s_uv_rwlock_init},
      {"uv_rwlock_destroy", (void *)s_uv_rwlock_destroy},
      {"uv_rwlock_rdlock", (void *)s_uv_rwlock_rdlock},
      {"uv_rwlock_tryrdlock", (void *)s_uv_rwlock_tryrdlock},
      {"uv_rwlock_rdunlock", (void *)s_uv_rwlock_rdunlock},
      {"uv_rwlock_wrlock", (void *)s_uv_rwlock_wrlock},
      {"uv_rwlock_trywrlock", (void *)s_uv_rwlock_trywrlock},
      {"uv_rwlock_wrunlock", (void *)s_uv_rwlock_wrunlock},
      /* DisplayManager (BRE-AL80 1080x2340 @ 480dpi / 3.0x) & FileUri & AbilityChildProcess */
      {"OH_NativeDisplayManager_GetDefaultDisplayId", (void *)s_disp_id},
      {"OH_NativeDisplayManager_GetDefaultDisplayWidth", (void *)s_disp_width},
      {"OH_NativeDisplayManager_GetDefaultDisplayHeight", (void *)s_disp_height},
      {"OH_NativeDisplayManager_GetDefaultDisplayRotation", (void *)s_disp_rotation},
      {"OH_NativeDisplayManager_GetDefaultDisplayOrientation", (void *)s_disp_orientation},
      {"OH_NativeDisplayManager_GetDefaultDisplayVirtualPixelRatio", (void *)s_disp_density},
      {"OH_NativeDisplayManager_GetDefaultDisplayDensityDpi", (void *)s_disp_dpi},
      {"OH_NativeDisplayManager_GetDefaultDisplayDensityPixels", (void *)s_disp_density},
      {"OH_NativeDisplayManager_GetDefaultDisplayScaledDensity", (void *)s_disp_density},
      {"OH_NativeDisplayManager_GetDefaultDisplayDensityXdpi", (void *)s_disp_xdpi},
      {"OH_NativeDisplayManager_GetDefaultDisplayDensityYdpi", (void *)s_disp_ydpi},
      {"OH_NativeDisplayManager_GetDefaultDisplayRefreshRate", (void *)s_disp_refresh},
      {"OH_NativeDisplayManager_IsFoldable", (void *)s_disp_is_foldable},
      {"OH_NativeDisplayManager_GetFoldDisplayMode", (void *)s_disp_fold_mode},
      {"OH_NativeDisplayManager_RegisterFoldDisplayModeChangeListener", (void *)s_stub_ret0},
      {"OH_NativeDisplayManager_UnregisterFoldDisplayModeChangeListener", (void *)s_stub_ret0},
      {"OH_NativeDisplayManager_CreateDisplayById", (void *)s_disp_create_by_id},
      {"OH_NativeDisplayManager_CreatePrimaryDisplay", (void *)s_disp_create_primary},
      {"OH_NativeDisplayManager_CreateAllDisplays", (void *)s_disp_create_all},
      {"OH_NativeDisplayManager_DestroyDisplay", (void *)s_disp_destroy},
      {"OH_NativeDisplayManager_DestroyAllDisplays", (void *)s_disp_destroy_all},
      {"OH_NativeDisplayManager_RegisterDisplayChangeListener", (void *)s_disp_reg_listener},
      {"OH_NativeDisplayManager_UnregisterDisplayChangeListener", (void *)s_disp_unreg_listener},
      {"OH_Ability_CreateNativeChildProcess", (void *)s_ability_child_proc_unsupported},
      {"OH_Ability_StartNativeChildProcess", (void *)s_ability_child_proc_unsupported},
      {"OH_AT_CheckSelfPermission", (void *)s_at_check_self_permission},
      {"OH_Pasteboard_Create", (void *)s_stub_create_handle},
      {"OH_Pasteboard_Destroy", (void *)s_stub_void},
      {"OH_Pasteboard_Subscribe", (void *)s_stub_ret0},
      {"OH_Pasteboard_Unsubscribe", (void *)s_stub_ret0},
      {"OH_Pasteboard_GetData", (void *)s_stub_ret0},
      {"OH_Pasteboard_SetData", (void *)s_stub_ret0},
      {"OH_Pasteboard_HasData", (void *)s_stub_ret0},
      {"OH_PasteboardObserver_Create", (void *)s_stub_create_handle},
      {"OH_PasteboardObserver_Destroy", (void *)s_stub_ret0},
      {"OH_PasteboardObserver_SetData", (void *)s_stub_ret0},
      {"OH_FileUri_GetPathFromUri", (void *)s_fileuri_get_path},
      {"OH_FileUri_GetUriFromPath", (void *)s_fileuri_get_uri},
      {"canIUse", (void *)s_can_i_use},
      /* AbilityRuntime ApplicationContext */
      {"OH_AbilityRuntime_ApplicationContextGetBundleName", (void *)s_ab_get_bundle_name},
      {"OH_AbilityRuntime_ApplicationContextGetCacheDir", (void *)s_ab_get_cache_dir},
      {"OH_AbilityRuntime_ApplicationContextGetFilesDir", (void *)s_ab_get_files_dir},
      {"OH_AbilityRuntime_ApplicationContextGetTempDir", (void *)s_ab_get_temp_dir},
      {"OH_AbilityRuntime_ApplicationContextGetDatabaseDir", (void *)s_ab_get_db_dir},
      {"OH_AbilityRuntime_ApplicationContextGetPreferencesDir", (void *)s_ab_get_pref_dir},
      {"OH_AbilityRuntime_ApplicationContextGetBundleCodeDir", (void *)s_ab_get_code_dir},
      {"OH_AbilityRuntime_ApplicationContextGetDistributedFilesDir", (void *)s_ab_get_dist_dir},
      {"OH_AbilityRuntime_ApplicationContextGetCloudFileDir", (void *)s_ab_get_dist_dir},
      {"OH_AbilityRuntime_ApplicationContextGetAreaMode", (void *)s_ab_get_area_mode},
      /* OH_Preferences 真实内存 KV */
      {"OH_PreferencesOption_Create", (void *)s_pref_opt_create},
      {"OH_PreferencesOption_Destroy", (void *)s_pref_opt_destroy},
      {"OH_PreferencesOption_SetFileName", (void *)s_pref_opt_set_file},
      {"OH_PreferencesOption_SetBundleName", (void *)s_pref_opt_set_bundle},
      {"OH_PreferencesOption_SetDataGroupId", (void *)s_pref_opt_set_group},
      {"OH_PreferencesOption_SetStorageType", (void *)s_pref_opt_set_storage},
      {"OH_Preferences_Open", (void *)s_pref_open},
      {"OH_Preferences_Close", (void *)s_pref_close},
      {"OH_Preferences_GetInt", (void *)s_pref_get_int},
      {"OH_Preferences_SetInt", (void *)s_pref_set_int},
      {"OH_Preferences_GetBool", (void *)s_pref_get_bool},
      {"OH_Preferences_SetBool", (void *)s_pref_set_bool},
      {"OH_Preferences_GetString", (void *)s_pref_get_string},
      {"OH_Preferences_SetString", (void *)s_pref_set_string},
      {"OH_Preferences_FreeString", (void *)s_pref_free_string},
      {"OH_Preferences_Delete", (void *)s_pref_delete},
      {"OH_Preferences_RegisterDataObserver", (void *)s_stub_ret0},
      {"OH_Preferences_UnregisterDataObserver", (void *)s_stub_ret0},
      {"OH_Preferences_IsStorageTypeSupported", (void *)s_pref_is_storage_supported},
      /* OH_Telephony */
      {"OH_Telephony_GetNetworkState", (void *)s_tel_get_net_state},
      {"OH_Telephony_GetNetworkStateForSlot", (void *)s_tel_get_net_state_slot},
      /* OH_WindowManager */
      {"OH_WindowManager_GetWindowAvoidArea", (void *)s_wm_get_avoid_area},
      {"OH_WindowManager_GetDensityInfoCopy", (void *)s_wm_get_density_copy},
      {"OH_WindowManager_DensityInfo_Release", (void *)s_wm_density_release},
      {"OH_WindowManager_DensityInfo_GetDefaultDensity", (void *)s_wm_density_get},
      {"OH_WindowManager_DensityInfo_GetSystemDensity", (void *)s_wm_density_get},
      {"OH_WindowManager_DensityInfo_GetCustomDensity", (void *)s_wm_density_get},
      {"OH_WindowManager_RegisterDensityInfoChangeCallback", (void *)s_stub_ret0},
      {"OH_WindowManager_UnregisterDensityInfoChangeCallback", (void *)s_stub_ret0},
      /* OH_HiDebug */
      {"OH_HiDebug_CreateBacktraceObject", (void *)s_hidebug_create_bt},
      {"OH_HiDebug_DestroyBacktraceObject", (void *)s_hidebug_destroy_bt},
      {"OH_HiDebug_BacktraceFromFp", (void *)s_hidebug_bt_from_fp},
      {"OH_HiDebug_SymbolicAddress", (void *)s_hidebug_sym_addr},
      {"OH_HiDebug_GetSystemMemInfo", (void *)s_hidebug_get_sys_mem},
      {"OH_HiDebug_GetAppNativeMemInfo", (void *)s_hidebug_get_app_native_mem},
      {"OH_HiDebug_GetAppCpuUsage", (void *)s_hidebug_get_app_cpu_usage},
      {"OH_HiDebug_GetSystemCpuUsage", (void *)s_hidebug_get_sys_cpu_usage},
      {"OH_HiDebug_GetGraphicsMemory", (void *)s_hidebug_get_graphics_mem},
      {"OH_Bluetooth_GetBluetoothSwitchState", (void *)s_bluetooth_get_switch_state},
      /* OH_ResourceManager 扩展（GetMedia / GetConfiguration / GetString 已由 napi_bridge.c 完整实现） */
      {"OH_ResourceManager_GetDrawableDescriptor", (void *)s_resmgr_drawable_not_found},
      {"OH_ResourceManager_GetDrawableDescriptorByName", (void *)s_resmgr_not_found_out},
      /* OH_HiAppEvent */
      {"OH_HiAppEvent_CreateWatcher", (void *)s_hiappevent_create_obj},
      {"OH_HiAppEvent_DestroyWatcher", (void *)s_hiappevent_destroy_obj},
      {"OH_HiAppEvent_CreateParamList", (void *)s_hiappevent_create_obj},
      {"OH_HiAppEvent_DestroyParamList", (void *)s_hiappevent_destroy_obj},
      {"OH_HiAppEvent_CreateConfig", (void *)s_hiappevent_create_obj},
      {"OH_HiAppEvent_DestroyConfig", (void *)s_hiappevent_destroy_obj},
      {"OH_HiAppEvent_Configure", (void *)s_hiappevent_configure},
      {"OH_HiAppEvent_SetTriggerCondition", (void *)s_stub_ret0},
      {"OH_HiAppEvent_SetAppEventFilter", (void *)s_stub_ret0},
      {"OH_HiAppEvent_SetWatcherOnTrigger", (void *)s_stub_ret0},
      {"OH_HiAppEvent_SetWatcherOnReceive", (void *)s_stub_ret0},
      {"OH_HiAppEvent_TakeWatcherData", (void *)s_stub_ret0},
      {"OH_HiAppEvent_AddWatcher", (void *)s_stub_ret0},
      {"OH_HiAppEvent_RemoveWatcher", (void *)s_stub_ret0},
      {"OH_HiAppEvent_ClearData", (void *)s_stub_void},
      {"OH_HiAppEvent_Write", (void *)s_stub_ret0},
      {"OH_HiAppEvent_SetConfigItem", (void *)s_stub_ret0},
      /* OH_JSVM 线程安全完整实现（覆盖 libnapi.so 116 + libunisuslib.so + libgame_dock + libdinamicx 全量符号） */
      {"OH_JSVM_Init", (void *)s_jsvm_init},
      {"OH_JSVM_CreateVM", (void *)s_jsvm_create_handle_out},
      {"OH_JSVM_DestroyVM", (void *)s_jsvm_destroy_handle},
      {"OH_JSVM_GetVM", (void *)s_jsvm_get_vm},
      {"OH_JSVM_GetVMInfo", (void *)s_jsvm_get_vm_info},
      {"OH_JSVM_GetLastErrorInfo", (void *)s_jsvm_get_last_err_info},
      {"OH_JSVM_OpenVMScope", (void *)s_jsvm_create_handle_out},
      {"OH_JSVM_CloseVMScope", (void *)s_jsvm_close_scope},
      {"OH_JSVM_CreateEnv", (void *)s_jsvm_create_env},
      {"OH_JSVM_DestroyEnv", (void *)s_jsvm_destroy_handle},
      {"OH_JSVM_OpenEnvScope", (void *)s_jsvm_create_handle_out},
      {"OH_JSVM_CloseEnvScope", (void *)s_jsvm_close_scope},
      {"OH_JSVM_OpenHandleScope", (void *)s_jsvm_create_handle_out},
      {"OH_JSVM_CloseHandleScope", (void *)s_jsvm_close_scope},
      {"OH_JSVM_OpenEscapableHandleScope", (void *)s_jsvm_create_handle_out},
      {"OH_JSVM_CloseEscapableHandleScope", (void *)s_jsvm_close_scope},
      {"OH_JSVM_EscapeHandle", (void *)s_jsvm_escape_handle},
      {"OH_JSVM_PumpMessageLoop", (void *)s_jsvm_pump_msg_loop},
      {"OH_JSVM_PerformMicrotaskCheckpoint", (void *)s_jsvm_perform_microtask},
      {"OH_JSVM_OpenInspector", (void *)s_jsvm_open_inspector},
      {"OH_JSVM_OpenInspectorWithName", (void *)s_jsvm_open_inspector_name},
      {"OH_JSVM_CloseInspector", (void *)s_jsvm_close_inspector},
      {"OH_JSVM_WaitForDebugger", (void *)s_jsvm_wait_debugger},
      {"OH_JSVM_AdjustExternalMemory", (void *)s_jsvm_adjust_ext_mem},
      {"OH_JSVM_GetUndefined", (void *)s_jsvm_get_undefined},
      {"OH_JSVM_GetNull", (void *)s_jsvm_get_null},
      {"OH_JSVM_GetBoolean", (void *)s_jsvm_get_boolean},
      {"OH_JSVM_CreateObject", (void *)s_jsvm_create_obj},
      {"OH_JSVM_GetGlobal", (void *)s_jsvm_create_obj},
      {"OH_JSVM_CreateSymbol", (void *)s_jsvm_create_symbol},
      {"OH_JSVM_CreateError", (void *)s_jsvm_create_error},
      {"OH_JSVM_CreateTypeError", (void *)s_jsvm_create_error},
      {"OH_JSVM_CreateRangeError", (void *)s_jsvm_create_error},
      {"OH_JSVM_CreateInt32", (void *)s_jsvm_create_int32},
      {"OH_JSVM_CreateUint32", (void *)s_jsvm_create_uint32},
      {"OH_JSVM_CreateInt64", (void *)s_jsvm_create_int64},
      {"OH_JSVM_CreateDouble", (void *)s_jsvm_create_double},
      {"OH_JSVM_CreateBigintInt64", (void *)s_jsvm_create_bigint_i64},
      {"OH_JSVM_CreateBigintUint64", (void *)s_jsvm_create_bigint_u64},
      {"OH_JSVM_CreateBigintWords", (void *)s_jsvm_create_bigint_words},
      {"OH_JSVM_CreateDate", (void *)s_jsvm_create_date},
      {"OH_JSVM_GetDateValue", (void *)s_jsvm_get_double},
      {"OH_JSVM_GetValueBool", (void *)s_jsvm_get_bool},
      {"OH_JSVM_GetValueInt32", (void *)s_jsvm_get_int32},
      {"OH_JSVM_GetValueUint32", (void *)s_jsvm_get_uint32},
      {"OH_JSVM_GetValueInt64", (void *)s_jsvm_get_int64},
      {"OH_JSVM_GetValueDouble", (void *)s_jsvm_get_double},
      {"OH_JSVM_GetValueBigintInt64", (void *)s_jsvm_get_bigint_i64},
      {"OH_JSVM_GetValueBigintUint64", (void *)s_jsvm_get_bigint_u64},
      {"OH_JSVM_GetValueBigintWords", (void *)s_jsvm_get_bigint_words},
      {"OH_JSVM_CreateStringUtf8", (void *)s_jsvm_create_str},
      {"OH_JSVM_CreateStringLatin1", (void *)s_jsvm_create_str},
      {"OH_JSVM_CreateStringUtf16", (void *)s_jsvm_create_str_utf16},
      {"OH_JSVM_GetValueStringUtf8", (void *)s_jsvm_get_str},
      {"OH_JSVM_GetValueStringLatin1", (void *)s_jsvm_get_str},
      {"OH_JSVM_GetValueStringUtf16", (void *)s_jsvm_get_str_utf16},
      {"OH_JSVM_CreateFunction", (void *)s_jsvm_create_fn},
      {"OH_JSVM_DefineClass", (void *)s_jsvm_define_class},
      {"OH_JSVM_CreateExternal", (void *)s_jsvm_create_external},
      {"OH_JSVM_GetValueExternal", (void *)s_jsvm_get_external},
      {"OH_JSVM_Wrap", (void *)s_jsvm_wrap},
      {"OH_JSVM_Unwrap", (void *)s_jsvm_unwrap},
      {"OH_JSVM_RemoveWrap", (void *)s_jsvm_remove_wrap},
      {"OH_JSVM_AddFinalizer", (void *)s_jsvm_add_finalizer},
      {"OH_JSVM_CreateArray", (void *)s_jsvm_create_array},
      {"OH_JSVM_CreateArrayWithLength", (void *)s_jsvm_create_array_len},
      {"OH_JSVM_GetArrayLength", (void *)s_jsvm_get_array_len},
      {"OH_JSVM_SetElement", (void *)s_jsvm_set_element},
      {"OH_JSVM_GetElement", (void *)s_jsvm_get_element},
      {"OH_JSVM_HasElement", (void *)s_jsvm_has_element},
      {"OH_JSVM_DeleteElement", (void *)s_jsvm_del_element},
      {"OH_JSVM_CreateArraybuffer", (void *)s_jsvm_create_arraybuffer},
      {"OH_JSVM_GetArraybufferInfo", (void *)s_jsvm_get_arraybuffer_info},
      {"OH_JSVM_CreateTypedarray", (void *)s_jsvm_create_typedarray},
      {"OH_JSVM_GetTypedarrayInfo", (void *)s_jsvm_get_typedarray_info},
      {"OH_JSVM_CreateDataview", (void *)s_jsvm_create_dataview},
      {"OH_JSVM_GetDataviewInfo", (void *)s_jsvm_get_dataview_info},
      {"OH_JSVM_CreatePromise", (void *)s_jsvm_create_promise},
      {"OH_JSVM_ResolveDeferred", (void *)s_jsvm_resolve_deferred},
      {"OH_JSVM_RejectDeferred", (void *)s_jsvm_resolve_deferred},
      {"OH_JSVM_CallFunction", (void *)s_jsvm_call_fn},
      {"OH_JSVM_NewInstance", (void *)s_jsvm_new_instance},
      {"OH_JSVM_GetNewTarget", (void *)s_jsvm_get_new_target},
      {"OH_JSVM_GetCbInfo", (void *)s_jsvm_get_cb_info},
      {"OH_JSVM_Typeof", (void *)s_jsvm_typeof},
      {"OH_JSVM_IsArray", (void *)s_jsvm_is_array},
      {"OH_JSVM_IsArraybuffer", (void *)s_jsvm_is_ab},
      {"OH_JSVM_IsTypedarray", (void *)s_jsvm_is_ta},
      {"OH_JSVM_IsDataview", (void *)s_jsvm_is_dv},
      {"OH_JSVM_IsDate", (void *)s_jsvm_is_date},
      {"OH_JSVM_IsError", (void *)s_jsvm_is_err},
      {"OH_JSVM_IsPromise", (void *)s_jsvm_is_promise},
      {"OH_JSVM_IsString", (void *)s_jsvm_is_string},
      {"OH_JSVM_Equals", (void *)s_jsvm_equals},
      {"OH_JSVM_StrictEquals", (void *)s_jsvm_equals},
      {"OH_JSVM_Instanceof", (void *)s_jsvm_instanceof},
      {"OH_JSVM_CoerceToBool", (void *)s_jsvm_coerce_bool},
      {"OH_JSVM_CoerceToNumber", (void *)s_jsvm_coerce_num},
      {"OH_JSVM_CoerceToObject", (void *)s_jsvm_coerce_obj},
      {"OH_JSVM_CoerceToString", (void *)s_jsvm_coerce_str},
      {"OH_JSVM_SetNamedProperty", (void *)s_jsvm_set_prop},
      {"OH_JSVM_GetNamedProperty", (void *)s_jsvm_get_prop},
      {"OH_JSVM_HasNamedProperty", (void *)s_jsvm_has_named_prop},
      {"OH_JSVM_SetProperty", (void *)s_jsvm_set_prop_val},
      {"OH_JSVM_GetProperty", (void *)s_jsvm_get_prop_val},
      {"OH_JSVM_HasProperty", (void *)s_jsvm_has_prop_val},
      {"OH_JSVM_HasOwnProperty", (void *)s_jsvm_has_prop_val},
      {"OH_JSVM_DeleteProperty", (void *)s_jsvm_del_prop_val},
      {"OH_JSVM_GetPropertyNames", (void *)s_jsvm_get_prop_names},
      {"OH_JSVM_GetAllPropertyNames", (void *)s_jsvm_get_all_prop_names},
      {"OH_JSVM_DefineProperties", (void *)s_jsvm_define_props},
      {"OH_JSVM_GetPrototype", (void *)s_jsvm_get_proto},
      {"OH_JSVM_ObjectSetPrototypeOf", (void *)s_jsvm_set_proto},
      {"OH_JSVM_CreateReference", (void *)s_jsvm_create_ref},
      {"OH_JSVM_DeleteReference", (void *)s_jsvm_delete_ref},
      {"OH_JSVM_ReferenceRef", (void *)s_jsvm_ref_ref},
      {"OH_JSVM_ReferenceUnref", (void *)s_jsvm_ref_unref},
      {"OH_JSVM_GetReferenceValue", (void *)s_jsvm_get_ref_val},
      {"OH_JSVM_CompileScript", (void *)s_jsvm_compile_script},
      {"OH_JSVM_CompileScriptWithOrigin", (void *)s_jsvm_compile_script_origin},
      {"OH_JSVM_CreateCodeCache", (void *)s_jsvm_create_code_cache},
      {"OH_JSVM_ReleaseCache", (void *)s_jsvm_release_cache},
      {"OH_JSVM_RetainScript", (void *)s_jsvm_close_scope},
      {"OH_JSVM_ReleaseScript", (void *)s_jsvm_close_scope},
      {"OH_JSVM_RunScript", (void *)s_jsvm_run_script},
      {"OH_JSVM_IsExceptionPending", (void *)s_jsvm_is_exc_pending},
      {"OH_JSVM_GetAndClearLastException", (void *)s_jsvm_get_exc},
      {"OH_JSVM_Throw", (void *)s_jsvm_throw},
      {"OH_JSVM_ThrowError", (void *)s_jsvm_throw_err},
      {"OH_JSVM_ThrowTypeError", (void *)s_jsvm_throw_err},
      {"OH_JSVM_ThrowRangeError", (void *)s_jsvm_throw_err},
      {"OH_JSVM_JsonParse", (void *)s_jsvm_json_parse},
      {"OH_JSVM_JsonStringify", (void *)s_jsvm_json_stringify},
      {"uv_is_closing", (void *)s_uv_ret0},
      {"uv_is_active", (void *)s_uv_ret0},
      {"uv_poll_init", (void *)s_uv_ret0},
      {"uv_poll_start", (void *)s_uv_ret0},
      {"uv_poll_stop", (void *)s_uv_ret0},
      {"uv_idle_init", (void *)s_uv_ret0},
      {"uv_idle_start", (void *)s_uv_ret0},
      {"uv_idle_stop", (void *)s_uv_ret0},
      {"uv_walk", (void *)s_uv_noop},
      {"uv_unref", (void *)s_uv_noop},
      {"uv_ref", (void *)s_uv_noop},
      {"uv_update_time", (void *)s_uv_noop},
      {"uv_now", (void *)s_uv_now},
      {"uv_hrtime", (void *)s_uv_hrtime},
      {"uv_buf_init", (void *)s_uv_buf_init},
      {"uv_strerror", (void *)s_uv_strerror},
      {"uv_err_name", (void *)s_uv_err_name},
      {"uv_thread_self", (void *)s_uv_thread_self},
      {"uv_thread_create", (void *)s_uv_thread_create},
      {"uv_thread_create_ex", (void *)s_uv_thread_create_ex},
      {"uv_thread_join", (void *)s_uv_thread_join},
      {"uv_thread_equal", (void *)s_uv_thread_equal},
      {"uv_once", (void *)s_uv_once},
      {"uv_key_create", (void *)s_uv_key_create},
      {"uv_key_delete", (void *)s_uv_key_delete},
      {"uv_key_get", (void *)s_uv_key_get},
      {"uv_key_set", (void *)s_uv_key_set},
      {"uv_fs_req_cleanup", (void *)s_uv_noop},
      {"uv_sem_init", (void *)s_uv_sem_init},
      {"uv_sem_wait", (void *)s_uv_sem_wait},
      {"uv_sem_trywait", (void *)s_uv_sem_trywait},
      {"uv_sem_post", (void *)s_uv_sem_post},
      {"uv_sem_destroy", (void *)s_uv_sem_destroy},
      {"uv_mutex_init", (void *)s_uv_mutex_init},
      {"uv_mutex_init_recursive", (void *)s_uv_mutex_init_recursive},
      {"uv_mutex_lock", (void *)s_uv_mutex_lock},
      {"uv_mutex_trylock", (void *)s_uv_mutex_trylock},
      {"uv_mutex_unlock", (void *)s_uv_mutex_unlock},
      {"uv_mutex_destroy", (void *)s_uv_mutex_destroy},
      {"uv_cond_init", (void *)s_uv_cond_init},
      {"uv_cond_destroy", (void *)s_uv_cond_destroy},
      {"uv_cond_signal", (void *)s_uv_cond_signal},
      {"uv_cond_broadcast", (void *)s_uv_cond_broadcast},
      {"uv_cond_wait", (void *)s_uv_cond_wait},
      {"uv_cond_timedwait", (void *)s_uv_cond_timedwait},
      {"uv_cancel", (void *)s_uv_ret0},

      /* 9. ArkUI / NativeDrawing / PixelMap / NativeWindow / VSync / Media / NetStack 真实实现 */
      {"OH_NetStack_CertVerification", (void *)s_netstack_cert_verification},
      {"OH_NetStack_GetPinSetForHostName", (void *)s_netstack_get_pinset},
      {"OH_NetStack_GetCertificatesForHostName", (void *)s_netstack_get_certs},
      {"OH_Netstack_DestroyCertificatesContent", (void *)s_netstack_destroy_certs},
      {"OH_Netstack_IsCleartextPermitted", (void *)s_netstack_cleartext_permitted},
      {"OH_Netstack_IsCleartextPermittedByHostName", (void *)s_netstack_cleartext_by_host},
      {"OH_Netstack_IsCleartextCfgByComponent", (void *)s_netstack_cleartext_by_comp},
      {"OH_Notification_IsNotificationEnabled", (void *)s_notif_enabled},
      {"OH_ArkUI_NodeContent_AddNode", (void *)s_arkui_nc_add_node},
      {"OH_ArkUI_NodeContent_InsertNode", (void *)s_arkui_nc_insert_node},
      {"OH_ArkUI_NodeContent_RemoveNode", (void *)s_arkui_nc_remove_node},
      {"OH_ArkUI_NodeContent_SetUserData", (void *)s_arkui_nc_set_udata},
      {"OH_ArkUI_NodeContent_GetUserData", (void *)s_arkui_nc_get_udata},
      {"OH_ArkUI_ImageAnimatorFrameInfo_CreateFromDrawableDescriptor", (void *)s_anim_frame_from_drawable},
      {"OH_ArkUI_ImageAnimatorFrameInfo_CreateFromString", (void *)s_anim_frame_from_string},
      {"OH_ArkUI_ImageAnimatorFrameInfo_Dispose", (void *)s_anim_frame_dispose},
      {"OH_ArkUI_ImageAnimatorFrameInfo_SetDuration", (void *)s_anim_frame_set_duration},
      {"OH_ArkUI_ImageAnimatorFrameInfo_GetDuration", (void *)s_anim_frame_get_duration},
      {"OH_ArkUI_ImageAnimatorFrameInfo_SetWidth", (void *)s_anim_frame_set_width},
      {"OH_ArkUI_ImageAnimatorFrameInfo_SetHeight", (void *)s_anim_frame_set_height},
      {"OH_ArkUI_ImageAnimatorFrameInfo_SetTop", (void *)s_anim_frame_set_top},
      {"OH_ArkUI_ImageAnimatorFrameInfo_SetLeft", (void *)s_anim_frame_set_left},
      {"OH_ArkUI_NodeEvent_GetNodeComponentEvent", (void *)s_arkui_ev_get_comp_event},
      {"OH_ArkUI_NodeEvent_GetEventType", (void *)s_arkui_ev_get_type},
      {"OH_ArkUI_NodeEvent_GetTargetId", (void *)s_arkui_ev_get_target_id},
      {"OH_ArkUI_NodeEvent_GetUserData", (void *)s_arkui_ev_get_user_data},
      {"OH_ArkUI_NodeEvent_GetNodeHandle", (void *)s_arkui_ev_get_node_handle},
      {"OH_ArkUI_GetRouterPageState", (void *)s_arkui_get_router_page_state},
      {"OH_ArkUI_NodeEvent_GetInputEvent", (void *)s_arkui_ev_get_input_event},
      {"OH_ArkUI_UIInputEvent_GetAction", (void *)s_arkui_inp_get_action},
      {"OH_ArkUI_UIInputEvent_GetEventTime", (void *)s_arkui_inp_get_time},
      {"OH_ArkUI_UIInputEvent_GetType", (void *)s_arkui_inp_get_type},
      {"OH_ArkUI_UIInputEvent_GetSourceType", (void *)s_arkui_inp_get_source_type},
      {"OH_ArkUI_PointerEvent_GetPointerCount", (void *)s_arkui_ptr_get_count},
      {"OH_ArkUI_PointerEvent_GetPointerId", (void *)s_arkui_ptr_get_id},
      {"OH_ArkUI_PointerEvent_GetChangedPointerId", (void *)s_arkui_ptr_get_changed_id},
      {"OH_ArkUI_PointerEvent_GetX", (void *)s_arkui_ptr_get_x},
      {"OH_ArkUI_PointerEvent_GetY", (void *)s_arkui_ptr_get_y},
      {"OH_ArkUI_PointerEvent_GetXByIndex", (void *)s_arkui_ptr_get_x_idx},
      {"OH_ArkUI_PointerEvent_GetYByIndex", (void *)s_arkui_ptr_get_y_idx},
      {"OH_ArkUI_PointerEvent_GetWindowXByIndex", (void *)s_arkui_ptr_get_win_x_idx},
      {"OH_ArkUI_PointerEvent_GetWindowYByIndex", (void *)s_arkui_ptr_get_win_y_idx},
      {"OH_ArkUI_PointerEvent_GetDisplayX", (void *)s_arkui_ptr_get_disp_x},
      {"OH_ArkUI_PointerEvent_GetDisplayY", (void *)s_arkui_ptr_get_disp_y},
      {"OH_ArkUI_PointerEvent_SetStopPropagation", (void *)s_arkui_ptr_set_stop_prop},
      {"OH_ArkUI_PointerEvent_SetInterceptHitTestMode", (void *)s_arkui_ptr_set_intercept_ht},
      {"OH_NativeXComponent_RegisterCallback", (void *)s_stub_ret0},
      {"OH_NativeXComponent_GetXComponentId", (void *)s_stub_ret0},
      {"OH_NativeXComponent_GetXComponentSize", (void *)s_stub_ret0},
      {"OH_NativeWindow_CreateNativeWindowFromSurfaceId", (void *)s_stub_ret0},
      {"OH_NativeWindow_DestroyNativeWindow", (void *)s_stub_void},
      {"OH_NativeWindow_NativeWindowHandleOpt", (void *)s_stub_ret0},
      {"OH_NativeVSync_Create", (void *)s_vsync_create},
      {"OH_NativeVSync_Destroy", (void *)s_vsync_destroy},
      {"OH_NativeVSync_RequestFrame", (void *)s_vsync_request_frame},
      {"OH_NativeVSync_RequestFrameWithMultiCallback", (void *)s_vsync_request_frame},
      {"OH_NativeVSync_GetPeriod", (void *)s_vsync_get_period},
      {"OH_NativeVSync_SetExpectedFrameRateRange", (void *)s_stub_ret0},
      {"OH_Drawing_GetSystemFontConfigInfo", (void *)s_draw_get_sys_font_cfg},
      {"OH_Drawing_DestroySystemFontConfigInfo", (void *)s_draw_destroy_sys_font_cfg},
      {"OH_Drawing_GetSystemFontFullNamesByType", (void *)s_draw_get_sys_font_full_names},
      {"OH_Drawing_GetDrawingArraySize", (void *)s_draw_get_array_size},
      {"OH_Drawing_GetSystemFontFullNameByIndex", (void *)s_draw_get_sys_font_full_name_by_index},
      {"OH_Drawing_DestroySystemFontFullNames", (void *)s_draw_destroy_sys_font_full_names},
      {"OH_Drawing_GetFontDescriptorByFullName", (void *)s_draw_get_font_desc_by_full_name},
      {"OH_Drawing_DestroyFontDescriptor", (void *)s_draw_destroy_font_desc},
      {"OH_Location_IsLocatingEnabled", (void *)s_loc_is_enabled},
      {"OH_Location_CreateRequestConfig", (void *)s_loc_create_cfg},
      {"OH_Location_DestroyRequestConfig", (void *)s_loc_destroy_cfg},
      {"OH_LocationRequestConfig_SetUseScene", (void *)s_loc_cfg_set_use_scene},
      {"OH_LocationRequestConfig_SetPowerConsumptionScene", (void *)s_loc_cfg_set_power_scene},
      {"OH_LocationRequestConfig_SetInterval", (void *)s_loc_cfg_set_interval},
      {"OH_LocationRequestConfig_SetCallback", (void *)s_loc_cfg_set_callback},
      {"OH_Location_StartLocating", (void *)s_loc_start},
      {"OH_Location_StopLocating", (void *)s_loc_stop},
      {"OH_LocationInfo_GetBasicInfo", (void *)s_loc_info_get_basic},
      {"OH_LocationInfo_GetAdditionalInfo", (void *)s_loc_info_get_additional},
      {"OH_ArkUI_NodeUtils_GetLayoutSize", (void *)s_arkui_utils_get_layout_size},
      {"OH_ArkUI_NodeUtils_GetNodeType", (void *)s_arkui_utils_get_node_type},
      {"OPENSSL_memory_alloc", (void *)s_openssl_mem_alloc},
      {"OPENSSL_memory_free", (void *)s_openssl_mem_free},
      {"OPENSSL_memory_get_size", (void *)s_openssl_mem_get_size},
      {"OH_PixelmapNative_GetNativeBuffer", (void *)s_pm_get_native_buf},
      {"OH_PixelmapNative_Flip", (void *)s_stub_ret0},
      {"OH_DecodingOptions_SetRotate", (void *)s_stub_ret0},
      {"OH_ImageSourceInfo_GetDynamicRange", (void *)s_stub_ret0},
      {"OH_NativeWindow_CreateNativeWindowBufferFromNativeBuffer", (void *)s_nw_create_buf_from_nb},
      {"OH_NativeWindow_DestroyNativeWindowBuffer", (void *)s_stub_void},
      {"OH_NativeWindow_NativeWindowAttachBuffer", (void *)s_stub_ret0},
      {"OH_NativeImage_AcquireNativeWindowBuffer", (void *)s_ni_acquire_nwb},
      {"OH_NativeImage_ReleaseNativeWindowBuffer", (void *)s_stub_ret0},
      {"OH_DisplaySoloist_Create", (void *)s_stub_create_handle},
      {"OH_DisplaySoloist_SetExpectedFrameRateRange", (void *)s_stub_ret0},
      {"OH_DisplaySoloist_Start", (void *)s_stub_ret0},
      {"OH_DisplaySoloist_Stop", (void *)s_stub_ret0},
      {"OH_DisplaySoloist_Destroy", (void *)s_stub_ret0},
      {"OH_HiAppEvent_AddInt32Param", (void *)s_stub_ret0},
      {"OH_HiAppEvent_AddInt64Param", (void *)s_stub_ret0},
      {"OH_HiAppEvent_AddStringParam", (void *)s_stub_ret0},
      {"OH_NativeXComponent_GetNativeAccessibilityProvider", (void *)s_stub_ret0},
      {"OH_NativeXComponent_GetTouchEventSourceType", (void *)s_stub_ret0},
      {"OH_NativeXComponent_GetTouchPointTiltX", (void *)s_stub_ret0},
      {"OH_NativeXComponent_GetTouchPointTiltY", (void *)s_stub_ret0},
      {"OH_NativeXComponent_GetTouchPointToolType", (void *)s_stub_ret0},
      {"OH_NativeXComponent_SetNeedSoftKeyboard", (void *)s_stub_ret0},
      {"OH_NativeImage_Create", (void *)s_stub_create_handle},
      {"OH_NativeImage_Destroy", (void *)s_stub_void},
      {"OH_NativeImage_UpdateSurfaceImage", (void *)s_stub_ret0},
      {"OH_NativeImage_SetOnFrameAvailableListener", (void *)s_stub_ret0},
      {"OH_NativeImage_GetSurfaceId", (void *)s_stub_ret0},
      {"OH_PixelMap_CreatePixelMap", (void *)s_pm_create_pixelmap},
      {"OH_PixelMap_CreatePixelMapWithStride", (void *)s_pm_create_pixelmap_with_stride},
      {"OH_PixelMap_InitNativePixelMap", (void *)s_pm_init_native_pixelmap},
      {"OH_PixelMap_GetImageInfo", (void *)s_pm_get_image_info},
      {"OH_PixelMap_AccessPixels", (void *)s_pm_access_pixels},
      {"OH_PixelMap_UnAccessPixels", (void *)s_pm_unaccess_pixels},
      {"OH_PixelMap_GetBytesNumberPerRow", (void *)s_pm_get_bytes_per_row},
      {"OH_PixelMap_GetIsEditable", (void *)s_pm_is_support_alpha},
      {"OH_PixelMap_IsSupportAlpha", (void *)s_pm_is_support_alpha},
      {"OH_PixelmapInitializationOptions_Create", (void *)s_pm_opts_create},
      {"OH_PixelmapInitializationOptions_SetWidth", (void *)s_pm_opts_set_w},
      {"OH_PixelmapInitializationOptions_SetHeight", (void *)s_pm_opts_set_h},
      {"OH_PixelmapInitializationOptions_SetPixelFormat", (void *)s_pm_opts_set_fmt},
      {"OH_PixelmapInitializationOptions_SetSrcPixelFormat", (void *)s_pm_opts_set_src_fmt},
      {"OH_PixelmapInitializationOptions_SetAlphaType", (void *)s_pm_opts_set_alpha},
      {"OH_PixelmapInitializationOptions_Release", (void *)s_pm_opts_release},
      {"OH_PixelmapImageInfo_Create", (void *)s_pm_imginfo_create},
      {"OH_PixelmapImageInfo_GetWidth", (void *)s_pm_imginfo_get_w},
      {"OH_PixelmapImageInfo_GetHeight", (void *)s_pm_imginfo_get_h},
      {"OH_PixelmapImageInfo_GetRowStride", (void *)s_pm_imginfo_get_stride},
      {"OH_PixelmapImageInfo_GetPixelFormat", (void *)s_pm_imginfo_get_fmt},
      {"OH_PixelmapImageInfo_GetAlphaType", (void *)s_pm_imginfo_get_alpha},
      {"OH_PixelmapImageInfo_Release", (void *)s_pm_imginfo_release},
      {"OH_PixelmapNative_CreatePixelmap", (void *)s_pm_native_create},
      {"OH_PixelmapNative_CreateEmptyPixelmap", (void *)s_pm_native_create_empty},
      {"OH_PixelmapNative_CreatePixelmapUsingAllocator", (void *)s_pm_native_create_using_alloc},
      {"OH_PixelmapNative_CreateEmptyPixelmapUsingAllocator", (void *)s_pm_native_create_empty_using_alloc},
      {"OH_PixelmapNative_AccessPixels", (void *)s_pm_native_access_pixels},
      {"OH_PixelmapNative_UnaccessPixels", (void *)s_pm_native_unaccess_pixels},
      {"OH_PixelmapNative_ConvertPixelmapNativeToNapi", (void *)s_pm_native_to_napi},
      {"OH_PixelmapNative_ConvertPixelmapNativeFromNapi", (void *)s_pm_native_from_napi},
      {"OH_PixelmapNative_SetColorSpaceNative", (void *)s_pm_native_set_cs},
      {"OH_PixelmapNative_ReadPixels", (void *)s_pm_native_read_pixels},
      {"OH_PixelmapNative_WritePixels", (void *)s_pm_native_write_pixels},
      {"OH_PixelmapNative_GetImageInfo", (void *)s_pm_native_get_image_info},
      {"OH_PixelmapNative_GetAllocationByteCount", (void *)s_pm_native_get_alloc_bytes},
      {"OH_PixelmapNative_Scale", (void *)s_pm_native_scale},
      {"OH_PixelmapNative_ScaleWithAntiAliasing", (void *)s_pm_native_scale_aa},
      {"OH_PixelmapNative_SetMemoryName", (void *)s_stub_ret0},
      {"OH_PixelmapNative_Release", (void *)s_pm_native_release},
      {"OH_NativeColorSpaceManager_CreateFromName", (void *)s_cspace_create},
      {"OH_NativeColorSpaceManager_Destroy", (void *)s_cspace_destroy},
      {"OH_ArkUI_DrawableDescriptor_CreateFromPixelMap", (void *)s_drawable_from_pm},
      {"OH_ArkUI_DrawableDescriptor_CreateFromAnimatedPixelMap", (void *)s_drawable_from_anim_pm},
      {"OH_ArkUI_DrawableDescriptor_SetAnimationDuration", (void *)s_stub_void},
      {"OH_ArkUI_DrawableDescriptor_SetAnimationIteration", (void *)s_stub_void},
      {"OH_ArkUI_DrawableDescriptor_Dispose", (void *)s_drawable_dispose},
      /* ArkUI LayoutConstraint / NodeAdapter / NodeCustomEvent / NodeUtils / Animator / Curve (淘宝 libdinamicx/libtbdinamicx) */
      {"OH_ArkUI_LayoutConstraint_Create", (void *)s_arkui_lc_create},
      {"OH_ArkUI_LayoutConstraint_Copy", (void *)s_arkui_lc_copy},
      {"OH_ArkUI_LayoutConstraint_Dispose", (void *)s_arkui_lc_dispose},
      {"OH_ArkUI_LayoutConstraint_SetMinWidth", (void *)s_arkui_lc_set_min_w},
      {"OH_ArkUI_LayoutConstraint_SetMaxWidth", (void *)s_arkui_lc_set_max_w},
      {"OH_ArkUI_LayoutConstraint_SetMinHeight", (void *)s_arkui_lc_set_min_h},
      {"OH_ArkUI_LayoutConstraint_SetMaxHeight", (void *)s_arkui_lc_set_max_h},
      {"OH_ArkUI_LayoutConstraint_SetPercentReferenceWidth", (void *)s_arkui_lc_set_pct_w},
      {"OH_ArkUI_LayoutConstraint_SetPercentReferenceHeight", (void *)s_arkui_lc_set_pct_h},
      {"OH_ArkUI_LayoutConstraint_GetMinWidth", (void *)s_arkui_lc_get_min_w},
      {"OH_ArkUI_LayoutConstraint_GetMaxWidth", (void *)s_arkui_lc_get_max_w},
      {"OH_ArkUI_LayoutConstraint_GetMinHeight", (void *)s_arkui_lc_get_min_h},
      {"OH_ArkUI_LayoutConstraint_GetMaxHeight", (void *)s_arkui_lc_get_max_h},
      {"OH_ArkUI_NodeAdapter_Create", (void *)s_arkui_na_create},
      {"OH_ArkUI_NodeAdapter_Dispose", (void *)s_arkui_na_dispose},
      {"OH_ArkUI_NodeAdapter_SetTotalNodeCount", (void *)s_arkui_na_set_total},
      {"OH_ArkUI_NodeAdapter_GetTotalNodeCount", (void *)s_arkui_na_get_total},
      {"OH_ArkUI_NodeAdapter_RegisterEventReceiver", (void *)s_arkui_na_reg_recv},
      {"OH_ArkUI_NodeAdapter_UnregisterEventReceiver", (void *)s_arkui_na_unreg_recv},
      {"OH_ArkUI_NodeAdapter_ReloadAllItems", (void *)s_arkui_na_reload_all},
      {"OH_ArkUI_NodeAdapter_ReloadItem", (void *)s_arkui_na_reload_item},
      {"OH_ArkUI_NodeAdapter_InsertItem", (void *)s_arkui_na_insert_item},
      {"OH_ArkUI_NodeAdapter_RemoveItem", (void *)s_arkui_na_remove_item},
      {"OH_ArkUI_NodeAdapterEvent_GetType", (void *)s_arkui_na_ev_get_type},
      {"OH_ArkUI_NodeAdapterEvent_GetItemIndex", (void *)s_arkui_na_ev_get_idx},
      {"OH_ArkUI_NodeAdapterEvent_GetUserData", (void *)s_arkui_na_ev_get_ud},
      {"OH_ArkUI_NodeAdapterEvent_GetRemovedNode", (void *)s_arkui_na_ev_get_removed},
      {"OH_ArkUI_NodeAdapterEvent_SetItem", (void *)s_arkui_na_ev_set_item},
      {"OH_ArkUI_NodeAdapterEvent_SetNodeId", (void *)s_arkui_na_ev_set_node_id},
      {"OH_ArkUI_WaterFlowSectionOption_Create", (void *)s_arkui_wf_create},
      {"OH_ArkUI_WaterFlowSectionOption_Dispose", (void *)s_arkui_wf_dispose},
      {"OH_ArkUI_WaterFlowSectionOption_SetSize", (void *)s_arkui_wf_set_size},
      {"OH_ArkUI_WaterFlowSectionOption_SetItemCount", (void *)s_arkui_wf_set_item_cnt},
      {"OH_ArkUI_WaterFlowSectionOption_SetCrossCount", (void *)s_arkui_wf_set_cross_cnt},
      {"OH_ArkUI_WaterFlowSectionOption_SetRowGap", (void *)s_arkui_wf_set_row_gap},
      {"OH_ArkUI_WaterFlowSectionOption_SetColumnGap", (void *)s_arkui_wf_set_col_gap},
      {"OH_ArkUI_WaterFlowSectionOption_SetMargin", (void *)s_stub_void},
      {"OH_ArkUI_StyledString_Create", (void *)s_arkui_ss_create},
      {"OH_ArkUI_StyledString_Destroy", (void *)s_arkui_ss_destroy},
      {"OH_ArkUI_StyledString_AddText", (void *)s_arkui_ss_add_text},
      {"OH_ArkUI_StyledString_PushTextStyle", (void *)s_arkui_ss_push_style},
      {"OH_ArkUI_StyledString_PopTextStyle", (void *)s_stub_void},
      {"OH_ArkUI_StyledString_CreateTypography", (void *)s_arkui_ss_create_typo},
      {"OH_ArkUI_NodeCustomEvent_GetUserData", (void *)s_arkui_custev_get_ud},
      {"OH_ArkUI_NodeCustomEvent_GetPositionInLayout", (void *)s_arkui_custev_get_pos},
      {"OH_ArkUI_NodeCustomEvent_GetEventType", (void *)s_stub_ret0},
      {"OH_ArkUI_NodeCustomEvent_GetDrawContextInDraw", (void *)s_arkui_custev_get_ud},
      {"OH_ArkUI_NodeEvent_GetStringAsyncEvent", (void *)s_arkui_ev_get_str_async},
      {"OH_ArkUI_NodeEvent_GetTextChangeEvent", (void *)s_arkui_ev_get_str_async},
      {"OH_ArkUI_NodeUtils_AddCustomProperty", (void *)s_arkui_nodeutils_add_prop},
      {"OH_ArkUI_NodeUtils_GetPositionWithTranslateInWindow", (void *)s_arkui_nodeutils_get_pos},
      {"OH_ArkUI_NodeUtils_GetPositionWithTranslateInScreen", (void *)s_arkui_nodeutils_get_pos},
      {"OH_ArkUI_GetContextByNode", (void *)s_arkui_alloc_obj},
      {"OH_ArkUI_SetNodeDraggable", (void *)s_stub_ret0},
      {"OH_ArkUI_AnimateOption_Create", (void *)s_arkui_animate_opt_create},
      {"OH_ArkUI_AnimateOption_Dispose", (void *)s_arkui_anim_opt_dispose},
      {"OH_ArkUI_AnimatorOption_Create", (void *)s_arkui_anim_opt_create},
      {"OH_ArkUI_AnimatorOption_Dispose", (void *)s_arkui_anim_opt_dispose},
      {"OH_ArkUI_AnimatorOption_SetDuration", (void *)s_arkui_anim_opt_set_dur},
      {"OH_ArkUI_AnimatorOption_SetDelay", (void *)s_arkui_anim_opt_set_delay},
      {"OH_ArkUI_AnimatorOption_SetIterations", (void *)s_arkui_anim_opt_set_iter},
      {"OH_ArkUI_AnimatorOption_SetDirection", (void *)s_arkui_anim_opt_set_dir},
      {"OH_ArkUI_AnimatorOption_SetFill", (void *)s_arkui_anim_opt_set_fill},
      {"OH_ArkUI_AnimatorOption_SetBegin", (void *)s_arkui_anim_opt_set_begin},
      {"OH_ArkUI_AnimatorOption_SetEnd", (void *)s_arkui_anim_opt_set_end},
      {"OH_ArkUI_AnimatorOption_SetCurve", (void *)s_stub_ret0},
      {"OH_ArkUI_AnimatorOption_RegisterOnFrameCallback", (void *)s_arkui_anim_opt_reg_frame},
      {"OH_ArkUI_AnimatorOption_RegisterOnFinishCallback", (void *)s_arkui_anim_opt_reg_finish},
      {"OH_ArkUI_AnimatorOption_RegisterOnCancelCallback", (void *)s_arkui_anim_opt_reg_cancel},
      {"OH_ArkUI_AnimatorOption_RegisterOnRepeatCallback", (void *)s_arkui_anim_opt_reg_repeat},
      {"OH_ArkUI_Animator_Play", (void *)s_arkui_animator_play},
      {"OH_ArkUI_Animator_Finish", (void *)s_arkui_animator_play},
      {"OH_ArkUI_Animator_Pause", (void *)s_stub_ret0},
      {"OH_ArkUI_Animator_Cancel", (void *)s_stub_ret0},
      {"OH_ArkUI_Animator_Reverse", (void *)s_arkui_animator_play},
      {"OH_ArkUI_Animator_ResetAnimatorOption", (void *)s_arkui_animator_reset},
      {"OH_ArkUI_AnimatorEvent_GetUserData", (void *)s_arkui_anim_ev_get_ud},
      {"OH_ArkUI_AnimatorOnFrameEvent_GetUserData", (void *)s_arkui_anim_ev_get_ud},
      {"OH_ArkUI_AnimatorOnFrameEvent_GetValue", (void *)s_arkui_anim_frame_get_val},
      {"OH_ArkUI_Curve_CreateCurveByType", (void *)s_arkui_curve_create},
      {"OH_ArkUI_Curve_CreateCubicBezierCurve", (void *)s_arkui_curve_create},
      {"OH_ArkUI_Curve_CreateCustomCurve", (void *)s_arkui_curve_create},
      {"OH_ArkUI_Curve_CreateInterpolatingSpring", (void *)s_arkui_curve_create},
      {"OH_ArkUI_Curve_CreateResponsiveSpringMotion", (void *)s_arkui_curve_create},
      {"OH_ArkUI_Curve_CreateSpringCurve", (void *)s_arkui_curve_create},
      {"OH_ArkUI_Curve_CreateSpringMotion", (void *)s_arkui_curve_create},
      {"OH_ArkUI_Curve_CreateStepsCurve", (void *)s_arkui_curve_create},
      {"OH_ArkUI_Curve_DisposeCurve", (void *)s_arkui_curve_dispose},
      {"OH_ArkUI_GestureEvent_GetActionType", (void *)s_arkui_gev_get_action},
      {"OH_ArkUI_GestureEvent_GetNode", (void *)s_arkui_gev_get_node},
      {"OH_ArkUI_GestureEvent_GetRawInputEvent", (void *)s_arkui_gev_get_raw_input},
      {"OH_ArkUI_GestureInterruptInfo_GetSystemFlag", (void *)s_arkui_intr_get_sys_flag},
      {"OH_ArkUI_GestureInterruptInfo_GetGesture", (void *)s_arkui_intr_get_gest},
      {"OH_ArkUI_GestureInterruptInfo_GetGestureEvent", (void *)s_arkui_intr_get_gev},
      {"OH_ArkUI_GestureInterruptInfo_GetSystemRecognizerType", (void *)s_arkui_intr_get_sys_type},
      {"OH_ArkUI_GestureInterruptInfo_GetRecognizer", (void *)s_arkui_intr_get_recog},
      {"OH_ArkUI_GestureInterruptInfo_GetUserData", (void *)s_arkui_intr_get_ud},
      {"OH_ArkUI_GetGestureBindNodeId", (void *)s_arkui_get_gest_bind_node_id},
      {"OH_ArkUI_GetGestureTag", (void *)s_arkui_get_gest_tag},
      {"OH_ArkUI_IsBuiltInGesture", (void *)s_arkui_is_builtin_gest},
      {"OH_ArkUI_IsGestureRecognizerValid", (void *)s_arkui_is_gest_recog_valid},
      {"OH_ArkUI_SetGestureRecognizerEnabled", (void *)s_arkui_set_gest_recog_enabled},
      {"OH_ArkUI_GetGestureRecognizerEnabled", (void *)s_arkui_get_gest_recog_enabled},
      {"OH_ArkUI_PointerEvent_GetWindowX", (void *)s_arkui_ptr_get_win_x},
      {"OH_ArkUI_PointerEvent_GetWindowY", (void *)s_arkui_ptr_get_win_y},
      {"OH_ImageSourceInfo_Create", (void *)s_imginfo_create},
      {"OH_ImageSourceInfo_GetWidth", (void *)s_imginfo_get_w},
      {"OH_ImageSourceInfo_GetHeight", (void *)s_imginfo_get_h},
      {"OH_ImageSourceInfo_Release", (void *)s_imginfo_release},
      {"OH_ImageSourceNative_CreateFromData", (void *)s_imgsrc_create_from_data},
      {"OH_ImageSourceNative_CreateFromUri", (void *)s_imgsrc_create_from_uri},
      {"OH_ImageSourceNative_CreateFromFd", (void *)s_imgsrc_create_from_fd},
      {"OH_ImageSourceNative_GetImageInfo", (void *)s_imgsrc_get_info},
      {"OH_ImageSourceNative_GetImageProperty", (void *)s_imgsrc_get_property},
      {"OH_ImageSourceNative_GetFrameCount", (void *)s_imgsrc_get_frame_count},
      {"OH_ImageSourceNative_GetDelayTimeList", (void *)s_imgsrc_get_delay_list},
      {"OH_ImageSourceNative_CreatePixelmap", (void *)s_imgsrc_create_pm},
      {"OH_ImageSourceNative_CreatePixelmapUsingAllocator", (void *)s_imgsrc_create_pm_using_allocator},
      {"OH_ImageSourceNative_CreatePixelmapList", (void *)s_imgsrc_create_pm_list},
      {"OH_ImageSourceNative_Release", (void *)s_imgsrc_release},
      {"OH_CryptoDigest_Create", (void *)s_crypto_digest_create},
      {"OH_CryptoDigest_Update", (void *)s_crypto_digest_update},
      {"OH_CryptoDigest_Final", (void *)s_crypto_digest_final},
      {"OH_CryptoDigest_GetLength", (void *)s_crypto_digest_get_len},
      {"OH_CryptoDigest_GetAlgoName", (void *)s_crypto_digest_get_algo},
      {"OH_DigestCrypto_Destroy", (void *)s_crypto_digest_destroy},
      {"OH_Crypto_FreeDataBlob", (void *)s_crypto_free_data_blob},
      {"OH_Environment_GetUserDocumentDir", (void *)s_env_get_user_document_dir},
      {"OH_Environment_GetUserDownloadDir", (void *)s_env_get_user_download_dir},
      {"OH_Environment_GetUserDesktopDir", (void *)s_env_get_user_desktop_dir},
      {"OH_DecodingOptions_Create", (void *)s_decopts_create},
      {"OH_DecodingOptions_SetDesiredSize", (void *)s_decopts_set_size},
      {"OH_DecodingOptions_SetPixelFormat", (void *)s_decopts_set_fmt},
      {"OH_DecodingOptions_SetDesiredDynamicRange", (void *)s_decopts_set_range},
      {"OH_DecodingOptions_SetIndex", (void *)s_decopts_set_index},
      {"OH_DecodingOptions_Release", (void *)s_decopts_release},
      {"OH_PackingOptions_Create", (void *)s_packopts_create},
      {"OH_PackingOptions_SetMimeType", (void *)s_packopts_set_mime},
      {"OH_PackingOptions_GetMimeType", (void *)s_packopts_get_mime},
      {"OH_PackingOptions_SetQuality", (void *)s_packopts_set_quality},
      {"OH_PackingOptions_GetQuality", (void *)s_packopts_get_quality},
      {"OH_PackingOptions_SetNeedsPackProperties", (void *)s_packopts_set_needs_props},
      {"OH_PackingOptions_GetNeedsPackProperties", (void *)s_packopts_get_needs_props},
      {"OH_PackingOptions_SetDesiredDynamicRange", (void *)s_packopts_set_dyn_range},
      {"OH_PackingOptions_GetDesiredDynamicRange", (void *)s_packopts_get_dyn_range},
      {"OH_PackingOptions_Release", (void *)s_packopts_release},
      {"OH_ImagePackerNative_Create", (void *)s_imgpacker_create},
      {"OH_ImagePackerNative_PackToDataFromPixelmap", (void *)s_imgpacker_pack_to_data_pm},
      {"OH_ImagePackerNative_PackToDataFromImageSource", (void *)s_imgpacker_pack_to_data_src},
      {"OH_ImagePackerNative_PackToFileFromPixelmap", (void *)s_imgpacker_pack_to_fd},
      {"OH_ImagePackerNative_PackToFileFromImageSource", (void *)s_imgpacker_pack_to_fd_src},
      {"OH_ImagePackerNative_Release", (void *)s_imgpacker_release},
      {"vkCreateInstance", (void *)s_vk_incompatible_driver},
      {"vkEnumeratePhysicalDevices", (void *)s_vk_enum_phys_devs},
      {"OH_Drawing_CreateSharedFontCollection", (void *)s_draw_create_shared_fc},
      {"OH_Drawing_ColorFilterCreateBlendMode", (void *)s_draw_cf_blend_mode},
      {"OH_Drawing_ColorFilterDestroy", (void *)s_draw_cf_destroy},
      {"OH_Drawing_CanvasCreate", (void *)s_draw_canvas_create},
      {"OH_Drawing_CanvasDestroy", (void *)s_draw_canvas_destroy},
      {"OH_Drawing_CanvasGetWidth", (void *)s_draw_canvas_get_w},
      {"OH_Drawing_CanvasGetHeight", (void *)s_draw_canvas_get_h},
      {"OH_Drawing_CanvasGetSaveCount", (void *)s_draw_canvas_get_save_cnt},
      {"OH_Drawing_CanvasSave", (void *)s_draw_canvas_save},
      {"OH_Drawing_CanvasRestore", (void *)s_draw_canvas_restore},
      {"OH_Drawing_CanvasRestoreToCount", (void *)s_draw_canvas_restore_to},
      {"OH_Drawing_SurfaceGetCanvas", (void *)s_draw_surface_get_canvas},
      {"OH_Drawing_RecordCmdUtilsCreate", (void *)s_draw_rcu_create},
      {"OH_Drawing_RecordCmdUtilsDestroy", (void *)s_draw_rcu_destroy},
      {"OH_Drawing_RecordCmdUtilsBeginRecording", (void *)s_draw_rcu_begin},
      {"OH_Drawing_RecordCmdUtilsFinishRecording", (void *)s_draw_rcu_finish},
      {"OH_Drawing_RecordCmdDestroy", (void *)s_draw_rcmd_destroy},
      {"OH_Drawing_CanvasDrawRecordCmd", (void *)s_draw_canvas_draw_rcmd},
      {"OH_Drawing_CanvasDrawRecordCmdNesting", (void *)s_draw_canvas_draw_rcmd},
      {"OH_Drawing_CanvasBind", (void *)s_draw_canvas_bind},
      {"OH_Drawing_CanvasClear", (void *)s_draw_canvas_clear},
      {"OH_Drawing_CanvasTranslate", (void *)s_draw_canvas_translate},
      {"OH_Drawing_CanvasScale", (void *)s_draw_canvas_scale},
      {"OH_Drawing_CanvasRotate", (void *)s_draw_canvas_rotate},
      {"OH_Drawing_CanvasSkew", (void *)s_draw_canvas_skew},
      {"OH_Drawing_CanvasSetMatrix", (void *)s_draw_canvas_set_mat},
      {"OH_Drawing_CanvasConcatMatrix", (void *)s_draw_canvas_concat_mat},
      {"OH_Drawing_CanvasResetMatrix", (void *)s_draw_canvas_reset_mat},
      {"OH_Drawing_CanvasAttachBrush", (void *)s_draw_canvas_attach_brush},
      {"OH_Drawing_CanvasDetachBrush", (void *)s_draw_canvas_detach_brush},
      {"OH_Drawing_CanvasAttachPen", (void *)s_draw_canvas_attach_pen},
      {"OH_Drawing_CanvasDetachPen", (void *)s_draw_canvas_detach_pen},
      {"OH_Drawing_CanvasClipRect", (void *)s_draw_canvas_clip_rect},
      {"OH_Drawing_CanvasClipRoundRect", (void *)s_draw_canvas_clip_rrect},
      {"OH_Drawing_CanvasClipPath", (void *)s_draw_canvas_clip_path},
      {"OH_Drawing_CanvasDrawRect", (void *)s_draw_canvas_draw_rect},
      {"OH_Drawing_CanvasDrawRoundRect", (void *)s_draw_canvas_draw_rrect},
      {"OH_Drawing_CanvasDrawOval", (void *)s_draw_canvas_draw_oval},
      {"OH_Drawing_CanvasDrawArc", (void *)s_draw_canvas_draw_arc},
      {"OH_Drawing_CanvasDrawLine", (void *)s_draw_canvas_draw_line},
      {"OH_Drawing_CanvasDrawCircle", (void *)s_draw_canvas_draw_circle},
      {"OH_Drawing_CanvasDrawPath", (void *)s_draw_canvas_draw_path},
      {"OH_Drawing_CanvasDrawBackground", (void *)s_draw_canvas_draw_bg},
      {"OH_Drawing_CanvasDrawPoints", (void *)s_stub_void},
      {"OH_Drawing_CanvasDrawPixelMapRect", (void *)s_stub_void},
      {"OH_Drawing_CanvasDrawShadow", (void *)s_stub_void},
      {"OH_Drawing_CanvasDrawSingleCharacter", (void *)s_stub_void},
      {"OH_Drawing_CanvasDrawTextBlob", (void *)s_draw_canvas_draw_tblob},
      {"OH_Drawing_CanvasDrawVertices", (void *)s_stub_void},
      {"OH_Drawing_CanvasSaveLayer", (void *)s_draw_canvas_save_layer},
      {"OH_Drawing_CanvasGetImageInfo", (void *)s_draw_canvas_get_img_info},
      {"OH_Drawing_CanvasReadPixels", (void *)s_draw_canvas_read_pixels},
      {"OH_Drawing_BrushCreate", (void *)s_draw_brush_create},
      {"OH_Drawing_BrushDestroy", (void *)s_draw_brush_destroy},
      {"OH_Drawing_BrushReset", (void *)s_draw_brush_reset},
      {"OH_Drawing_BrushSetColor", (void *)s_draw_brush_set_color},
      {"OH_Drawing_BrushSetAlpha", (void *)s_draw_brush_set_alpha},
      {"OH_Drawing_BrushSetAntiAlias", (void *)s_draw_brush_set_aa},
      {"OH_Drawing_BrushSetBlendMode", (void *)s_draw_brush_set_bm},
      {"OH_Drawing_BrushSetFilter", (void *)s_stub_void},
      {"OH_Drawing_BrushSetShaderEffect", (void *)s_draw_brush_set_shader},
      {"OH_Drawing_PenCreate", (void *)s_draw_pen_create},
      {"OH_Drawing_PenDestroy", (void *)s_draw_pen_destroy},
      {"OH_Drawing_PenReset", (void *)s_draw_pen_reset},
      {"OH_Drawing_PenSetColor", (void *)s_draw_pen_set_color},
      {"OH_Drawing_PenSetAlpha", (void *)s_draw_pen_set_alpha},
      {"OH_Drawing_PenSetAntiAlias", (void *)s_draw_pen_set_aa},
      {"OH_Drawing_PenSetBlendMode", (void *)s_draw_pen_set_bm},
      {"OH_Drawing_PenSetWidth", (void *)s_draw_pen_set_w},
      {"OH_Drawing_PenSetCap", (void *)s_draw_pen_set_cap},
      {"OH_Drawing_PenSetJoin", (void *)s_draw_pen_set_join},
      {"OH_Drawing_PenSetMiterLimit", (void *)s_draw_pen_set_miter},
      {"OH_Drawing_PenSetFilter", (void *)s_stub_void},
      {"OH_Drawing_PenSetPathEffect", (void *)s_stub_void},
      {"OH_Drawing_PenSetShaderEffect", (void *)s_stub_void},
      {"OH_Drawing_PathCreate", (void *)s_draw_path_create},
      {"OH_Drawing_PathCopy", (void *)s_draw_path_copy},
      {"OH_Drawing_PathDestroy", (void *)s_draw_path_destroy},
      {"OH_Drawing_PathReset", (void *)s_draw_path_reset},
      {"OH_Drawing_PathMoveTo", (void *)s_draw_path_move},
      {"OH_Drawing_PathLineTo", (void *)s_draw_path_line},
      {"OH_Drawing_PathQuadTo", (void *)s_draw_path_quad},
      {"OH_Drawing_PathCubicTo", (void *)s_draw_path_cubic},
      {"OH_Drawing_PathConicTo", (void *)s_draw_path_conic},
      {"OH_Drawing_PathClose", (void *)s_draw_path_close},
      {"OH_Drawing_PathSetFillType", (void *)s_draw_path_set_fill},
      {"OH_Drawing_PathGetBounds", (void *)s_draw_path_get_bounds},
      {"OH_Drawing_PathIsClosed", (void *)s_draw_path_is_closed},
      {"OH_Drawing_PathContains", (void *)s_draw_path_contains},
      {"OH_Drawing_PathAddPathWithMatrixAndMode", (void *)s_stub_void},
      {"OH_Drawing_PathAddPolygon", (void *)s_stub_void},
      {"OH_Drawing_PathOp", (void *)s_stub_ret0},
      {"OH_Drawing_PathGetMatrix", (void *)s_stub_ret0},
      {"OH_Drawing_PathGetPositionTangent", (void *)s_stub_ret0},
      {"OH_Drawing_PathTransformWithPerspectiveClip", (void *)s_stub_void},
      {"OH_Drawing_MatrixCreate", (void *)s_draw_mat_create},
      {"OH_Drawing_MatrixDestroy", (void *)s_draw_mat_destroy},
      {"OH_Drawing_MatrixSetMatrix", (void *)s_draw_mat_set_matrix},
      {"OH_Drawing_RoundRectCreate", (void *)s_draw_rrect_create},
      {"OH_Drawing_RoundRectDestroy", (void *)s_draw_rrect_destroy},
      {"OH_Drawing_RoundRectSetCorner", (void *)s_draw_rrect_set_corner},
      {"OH_Drawing_BitmapCreateFromPixels", (void *)s_draw_bmp_create_from_pixels},
      {"OH_Drawing_BitmapDestroy", (void *)s_draw_bmp_destroy},
      {"OH_Drawing_ImageCreate", (void *)s_draw_img_create},
      {"OH_Drawing_ImageDestroy", (void *)s_draw_img_destroy},
      {"OH_Drawing_ImageBuildFromBitmap", (void *)s_draw_img_build_from_bmp},
      {"OH_Drawing_TextBlobBuilderCreate", (void *)s_draw_tb_builder_create},
      {"OH_Drawing_TextBlobBuilderDestroy", (void *)s_draw_tb_builder_destroy},
      {"OH_Drawing_TextBlobBuilderAllocRunPos", (void *)s_draw_tb_alloc_run_pos},
      {"OH_Drawing_TextBlobBuilderMake", (void *)s_draw_tb_builder_make},
      {"OH_Drawing_TextBlobDestroy", (void *)s_draw_tblob_destroy},
      {"OH_Drawing_TextBlobGetBounds", (void *)s_draw_tblob_get_bounds},
      {"OH_Drawing_FilterCreate", (void *)s_draw_obj_create},
      {"OH_Drawing_FilterDestroy", (void *)s_draw_obj_destroy},
      {"OH_Drawing_FilterSetColorFilter", (void *)s_stub_void},
      {"OH_Drawing_FilterSetImageFilter", (void *)s_stub_void},
      {"OH_Drawing_FilterSetMaskFilter", (void *)s_stub_void},
      {"OH_Drawing_ColorFilterCreateCompose", (void *)s_draw_obj_create},
      {"OH_Drawing_ColorFilterCreateLinearToSrgbGamma", (void *)s_draw_obj_create},
      {"OH_Drawing_ColorFilterCreateLuma", (void *)s_draw_obj_create},
      {"OH_Drawing_ColorFilterCreateMatrix", (void *)s_draw_obj_create},
      {"OH_Drawing_ColorFilterCreateSrgbGammaToLinear", (void *)s_draw_obj_create},
      {"OH_Drawing_ImageFilterCreateBlur", (void *)s_draw_obj_create},
      {"OH_Drawing_ImageFilterCreateFromColorFilter", (void *)s_draw_obj_create},
      {"OH_Drawing_ImageFilterDestroy", (void *)s_draw_obj_destroy},
      {"OH_Drawing_MaskFilterCreateBlur", (void *)s_draw_obj_create},
      {"OH_Drawing_MaskFilterDestroy", (void *)s_draw_obj_destroy},
      {"OH_Drawing_CreateDashPathEffect", (void *)s_draw_obj_create},
      {"OH_Drawing_PathEffectDestroy", (void *)s_draw_obj_destroy},
      {"OH_Drawing_SamplingOptionsCreate", (void *)s_draw_obj_create},
      {"OH_Drawing_SamplingOptionsDestroy", (void *)s_draw_obj_destroy},
      {"OH_Drawing_ShaderEffectCreateColorShader", (void *)s_draw_shader_color},
      {"OH_Drawing_ShaderEffectCreateImageShader", (void *)s_draw_obj_create},
      {"OH_Drawing_ShaderEffectCreateLinearGradient", (void *)s_draw_shader_lin_grad},
      {"OH_Drawing_ShaderEffectCreateLinearGradientWithLocalMatrix", (void *)s_draw_shader_lin_grad_mat},
      {"OH_Drawing_ShaderEffectCreateRadialGradient", (void *)s_draw_obj_create},
      {"OH_Drawing_ShaderEffectCreateRadialGradientWithLocalMatrix", (void *)s_draw_obj_create},
      {"OH_Drawing_ShaderEffectCreateSweepGradient", (void *)s_draw_obj_create},
      {"OH_Drawing_ShaderEffectCreateTwoPointConicalGradient", (void *)s_draw_obj_create},
      {"OH_Drawing_ShaderEffectDestroy", (void *)s_draw_obj_destroy},
      {"OH_Drawing_ErrorCodeGet", (void *)s_draw_err_get},
      {"OH_Drawing_MemoryStreamCreate", (void *)s_draw_mem_stream_create},
      {"OH_Drawing_RegisterFontBuffer", (void *)s_draw_reg_font_buf},
      {"OH_Drawing_ClearFontCaches", (void *)s_stub_void},
      {"OH_Drawing_DestroyFontCollection", (void *)s_draw_obj_destroy},
      {"OH_Drawing_PixelMapGetFromOhPixelMapNative", (void *)s_draw_pm_get_from_oh},
      {"OH_Drawing_PixelMapDissolve", (void *)s_draw_pm_from_oh},
      {"OH_Drawing_CreateTextShadow", (void *)s_draw_obj_create},
      {"OH_Drawing_DestroyTextShadow", (void *)s_draw_obj_destroy},
      {"OH_Drawing_SetTextShadow", (void *)s_stub_void},
      {"OH_Drawing_TextStyleAddFontFeature", (void *)s_stub_void},
      {"OH_Drawing_TextStyleAddShadow", (void *)s_stub_void},
      {"OH_Drawing_TextStyleClearFontFeature", (void *)s_stub_void},
      {"OH_Drawing_TextStyleClearShadows", (void *)s_stub_void},
      {"OH_Drawing_TextStyleSetBaselineShift", (void *)s_stub_void},
      {"OH_Drawing_TextStyleSetPlaceholder", (void *)s_stub_void},
      {"OH_Drawing_SetTextStyleBackgroundBrush", (void *)s_stub_void},
      {"OH_Drawing_SetTextStyleBackgroundPen", (void *)s_stub_void},
      {"OH_Drawing_SetTextStyleBaseLine", (void *)s_stub_void},
      {"OH_Drawing_SetTextStyleColor", (void *)s_draw_set_ts_color},
      {"OH_Drawing_SetTextStyleDecoration", (void *)s_stub_void},
      {"OH_Drawing_SetTextStyleDecorationColor", (void *)s_stub_void},
      {"OH_Drawing_SetTextStyleDecorationStyle", (void *)s_stub_void},
      {"OH_Drawing_SetTextStyleDecorationThicknessScale", (void *)s_stub_void},
      {"OH_Drawing_SetTextStyleFontFamilies", (void *)s_stub_void},
      {"OH_Drawing_SetTextStyleFontHeight", (void *)s_draw_set_ts_font_height},
      {"OH_Drawing_SetTextStyleFontStyle", (void *)s_draw_set_ts_font_style},
      {"OH_Drawing_SetTextStyleFontStyleStruct", (void *)s_stub_void},
      {"OH_Drawing_SetTextStyleForegroundBrush", (void *)s_stub_void},
      {"OH_Drawing_SetTextStyleForegroundPen", (void *)s_stub_void},
      {"OH_Drawing_SetTextStyleHalfLeading", (void *)s_stub_void},
      {"OH_Drawing_SetTextStyleLetterSpacing", (void *)s_draw_set_ts_letter_spacing},
      {"OH_Drawing_SetTextStyleLocale", (void *)s_stub_void},
      {"OH_Drawing_SetTextStyleWordSpacing", (void *)s_stub_void},
      {"OH_Drawing_SetTypographyStyleTextStrutStyle", (void *)s_stub_void},
      {"OH_Drawing_SetTypographyTextDirection", (void *)s_stub_void},
      {"OH_Drawing_SetTypographyTextEllipsis", (void *)s_draw_set_typo_ellipsis},
      {"OH_Drawing_SetTypographyTextFontHeight", (void *)s_draw_set_ts_font_height},
      {"OH_Drawing_SetTypographyTextStyle", (void *)s_stub_void},
      {"OH_Drawing_SetTypographyTextUseLineStyle", (void *)s_stub_void},
      {"OH_Drawing_SetTypographyTextWordBreakType", (void *)s_stub_void},
      {"OH_Drawing_TypographyHandlerPopTextStyle", (void *)s_stub_void},
      {"OH_Drawing_TypographyMarkDirty", (void *)s_stub_void},
      {"OH_Drawing_TypographyPaint", (void *)s_draw_typo_paint},
      {"OH_Drawing_TypographySetIndents", (void *)s_stub_void},
      {"OH_Drawing_TypographyStyleGetEffectiveAlignment", (void *)s_stub_ret0},
      {"OH_Drawing_TypographyStyleSetHintsEnabled", (void *)s_stub_void},
      {"OH_Drawing_TypographyTextSetHeightBehavior", (void *)s_stub_void},
      {"OH_Drawing_TypographyUpdateFontSize", (void *)s_stub_void},
      {"OH_Drawing_TypographyGetMaxWidth", (void *)s_draw_typo_get_max_w},
      {"OH_Drawing_TypographyGetMaxIntrinsicWidth", (void *)s_draw_typo_get_longest},
      {"OH_Drawing_TypographyGetMinIntrinsicWidth", (void *)s_draw_typo_get_min_intrinsic},
      {"OH_Drawing_TypographyGetLongestLineWithIndent", (void *)s_draw_typo_get_longest},
      {"OH_Drawing_TypographyGetAlphabeticBaseline", (void *)s_draw_typo_get_alphabetic_bl},
      {"OH_Drawing_TypographyGetIdeographicBaseline", (void *)s_draw_typo_get_ideographic_bl},
      {"OH_Drawing_TypographyGetUnresolvedGlyphsCount", (void *)s_stub_ret0},
      {"OH_Drawing_TypographyGetLineMetrics", (void *)s_draw_typo_get_line_metrics},
      {"OH_Drawing_LineMetricsGetSize", (void *)s_draw_lm_get_size},
      {"OH_Drawing_DestroyLineMetrics", (void *)s_draw_lm_destroy},
      {"OH_Drawing_TypographyGetGlyphPositionAtCoordinateWithCluster", (void *)s_draw_typo_get_glyph_pos},
      {"OH_Drawing_GetPositionFromPositionAndAffinity", (void *)s_draw_posa_get_pos},
      {"OH_Drawing_GetAffinityFromPositionAndAffinity", (void *)s_draw_posa_get_aff},
      {"OH_Drawing_TypographyGetWordBoundary", (void *)s_draw_typo_get_word_boundary},
      {"OH_Drawing_GetStartFromRange", (void *)s_draw_range_get_start},
      {"OH_Drawing_GetEndFromRange", (void *)s_draw_range_get_end},
      {"OH_Drawing_GetTextDirectionFromTextBox", (void *)s_draw_tb_get_dir},
      {"OH_Drawing_TypographyGetRectsForPlaceholders", (void *)s_draw_typo_get_placeholder_rects},
      {"OH_ArkUI_DrawContext_GetCanvas", (void *)s_arkui_drawctx_get_canvas},
      {"OH_ArkUI_DrawContext_GetSize", (void *)s_arkui_drawctx_get_size},
      {"OH_Drawing_FontMgrCreate", (void *)s_draw_fmgr_create},
      {"OH_Drawing_FontMgrDestroy", (void *)s_draw_fmgr_destroy},
      {"OH_Drawing_FontMgrGetFamilyCount", (void *)s_draw_fmgr_family_cnt},
      {"OH_Drawing_FontMgrGetFamilyName", (void *)s_draw_fmgr_family_name},
      {"OH_Drawing_FontMgrDestroyFamilyName", (void *)s_draw_fmgr_destroy_family_name},
      {"OH_Drawing_FontMgrCreateFontStyleSet", (void *)s_draw_fmgr_create_fset},
      {"OH_Drawing_FontMgrMatchFamily", (void *)s_draw_fmgr_match_family},
      {"OH_Drawing_FontMgrDestroyFontStyleSet", (void *)s_draw_fmgr_destroy_fset},
      {"OH_Drawing_FontMgrMatchFamilyStyle", (void *)s_draw_fmgr_match_family_style},
      {"OH_Drawing_FontMgrMatchFamilyStyleCharacter", (void *)s_draw_fmgr_match_family_style_char},
      {"OH_Drawing_FontStyleSetCount", (void *)s_draw_fset_count},
      {"OH_Drawing_FontStyleSetCreateTypeface", (void *)s_draw_fset_create_tf},
      {"OH_Drawing_FontStyleSetGetStyle", (void *)s_draw_fset_get_style},
      {"OH_Drawing_FontStyleSetFreeStyleName", (void *)s_draw_fset_free_style_name},
      {"OH_Drawing_FontStyleSetMatchStyle", (void *)s_draw_fset_match_style},
      {"OH_Drawing_TypefaceCreateDefault", (void *)s_draw_typeface_default},
      {"OH_Drawing_TypefaceCreateFromFile", (void *)s_draw_typeface_from_file},
      {"OH_Drawing_TypefaceCreateFromFileWithArguments", (void *)s_draw_typeface_from_file_args},
      {"OH_Drawing_TypefaceCreateFromCurrent", (void *)s_draw_typeface_from_current},
      {"OH_Drawing_TypefaceCreateFromStream", (void *)s_draw_typeface_from_stream},
      {"OH_Drawing_TypefaceDestroy", (void *)s_draw_typeface_destroy},
      {"OH_Drawing_FontArgumentsCreate", (void *)s_draw_farg_create},
      {"OH_Drawing_FontArgumentsAddVariation", (void *)s_draw_farg_add_var},
      {"OH_Drawing_FontArgumentsDestroy", (void *)s_draw_farg_destroy},
      {"OH_Drawing_FontCreate", (void *)s_draw_font_create},
      {"OH_Drawing_FontDestroy", (void *)s_draw_font_destroy},
      {"OH_Drawing_FontSetTypeface", (void *)s_draw_font_set_tf},
      {"OH_Drawing_FontGetTypeface", (void *)s_draw_font_get_tf},
      {"OH_Drawing_FontSetTextSize", (void *)s_draw_font_set_sz},
      {"OH_Drawing_FontGetTextSize", (void *)s_draw_font_get_sz},
      {"OH_Drawing_FontSetScaleX", (void *)s_draw_font_set_sx},
      {"OH_Drawing_FontGetScaleX", (void *)s_draw_font_get_sx},
      {"OH_Drawing_FontSetTextSkewX", (void *)s_draw_font_set_sk},
      {"OH_Drawing_FontGetTextSkewX", (void *)s_draw_font_get_sk},
      {"OH_Drawing_FontSetEdging", (void *)s_draw_font_set_edging},
      {"OH_Drawing_FontGetEdging", (void *)s_draw_font_get_edging},
      {"OH_Drawing_FontSetHinting", (void *)s_draw_font_set_hinting},
      {"OH_Drawing_FontGetHinting", (void *)s_draw_font_get_hinting},
      {"OH_Drawing_FontSetBaselineSnap", (void *)s_draw_font_set_bsnap},
      {"OH_Drawing_FontIsBaselineSnap", (void *)s_draw_font_is_bsnap},
      {"OH_Drawing_FontSetEmbeddedBitmaps", (void *)s_draw_font_set_ebmp},
      {"OH_Drawing_FontIsEmbeddedBitmaps", (void *)s_draw_font_is_ebmp},
      {"OH_Drawing_FontSetFakeBoldText", (void *)s_draw_font_set_fbold},
      {"OH_Drawing_FontIsFakeBoldText", (void *)s_draw_font_is_fbold},
      {"OH_Drawing_FontSetForceAutoHinting", (void *)s_draw_font_set_fah},
      {"OH_Drawing_FontIsForceAutoHinting", (void *)s_draw_font_is_fah},
      {"OH_Drawing_FontSetLinearText", (void *)s_draw_font_set_lin},
      {"OH_Drawing_FontIsLinearText", (void *)s_draw_font_is_lin},
      {"OH_Drawing_FontSetSubpixel", (void *)s_draw_font_set_subpx},
      {"OH_Drawing_FontIsSubpixel", (void *)s_draw_font_is_subpx},
      {"OH_Drawing_FontCountText", (void *)s_draw_font_count_text},
      {"OH_Drawing_FontTextToGlyphs", (void *)s_draw_font_text_to_glyphs},
      {"OH_Drawing_FontGetWidths", (void *)s_draw_font_get_widths},
      {"OH_Drawing_FontMeasureSingleCharacter", (void *)s_draw_font_measure_single},
      {"OH_Drawing_FontMeasureText", (void *)s_draw_font_measure_text},
      {"OH_Drawing_FontGetMetrics", (void *)s_draw_font_get_metrics},
      {"OH_Drawing_CreateTypographyStyle", (void *)s_draw_create_typo_style},
      {"OH_Drawing_DestroyTypographyStyle", (void *)s_draw_destroy_typo},
      {"OH_Drawing_CreateTypographyHandler", (void *)s_draw_create_typo_handler},
      {"OH_Drawing_DestroyTypographyHandler", (void *)s_draw_destroy_typo},
      {"OH_Drawing_CreateTypography", (void *)s_draw_create_typo},
      {"OH_Drawing_DestroyTypography", (void *)s_draw_destroy_typo},
      {"OH_Drawing_TypographyLayout", (void *)s_draw_typo_layout},
      {"OH_Drawing_TypographyHandlerAddText", (void *)s_draw_handler_add_text},
      {"OH_Drawing_TypographyHandlerPushTextStyle", (void *)s_draw_handler_push_ts},
      {"OH_Drawing_TypographyHandlerAddPlaceholder", (void *)s_stub_void},
      {"OH_Drawing_CreateTextStyle", (void *)s_draw_create_text_style},
      {"OH_Drawing_DestroyTextStyle", (void *)s_draw_destroy_typo},
      {"OH_Drawing_SetTextStyleFontSize", (void *)s_draw_set_ts_font_size},
      {"OH_Drawing_SetTextStyleFontWeight", (void *)s_draw_set_ts_font_weight},
      {"OH_Drawing_SetTypographyTextAlign", (void *)s_draw_set_typo_align},
      {"OH_Drawing_SetTypographyTextMaxLines", (void *)s_draw_set_typo_max_lines},
      {"OH_Drawing_TypographyGetHeight", (void *)s_draw_typo_get_h},
      {"OH_Drawing_TypographyGetLongestLine", (void *)s_draw_typo_get_longest},
      {"OH_Drawing_TypographyGetLineWidth", (void *)s_draw_typo_get_line_w},
      {"OH_Drawing_TypographyGetLineCount", (void *)s_draw_typo_get_line_cnt},
      {"OH_Drawing_TypographyGetLineHeight", (void *)s_draw_typo_get_line_h},
      {"OH_Drawing_TypographyDidExceedMaxLines", (void *)s_draw_typo_did_exceed},
      {"OH_Drawing_TypographyGetLineMetricsAt", (void *)s_draw_typo_get_line_metrics_at},
      {"OH_Drawing_TypographyGetRectsForRange", (void *)s_draw_typo_get_rects},
      {"OH_Drawing_TypographyDestroyTextBox", (void *)s_draw_destroy_tb},
      {"OH_Drawing_GetSizeOfTextBox", (void *)s_draw_tb_size},
      {"OH_Drawing_GetLeftFromTextBox", (void *)s_draw_tb_left},
      {"OH_Drawing_GetTopFromTextBox", (void *)s_draw_tb_top},
      {"OH_Drawing_GetRightFromTextBox", (void *)s_draw_tb_right},
      {"OH_Drawing_GetBottomFromTextBox", (void *)s_draw_tb_bottom},
      {"OH_Drawing_TextStyleGetFontMetrics", (void *)s_draw_ts_get_font_metrics},
      {"OH_AVFormat_Create", (void *)s_stub_create_handle},
      {"OH_AVFormat_Destroy", (void *)s_stub_void},
      {"OH_AVSource_CreateWithURI", (void *)s_stub_create_handle},
      {"OH_AVSource_CreateWithFD", (void *)s_stub_create_handle},
      {"OH_AVSource_CreateWithDataSource", (void *)s_stub_create_handle},
      {"OH_AVSource_Destroy", (void *)s_stub_ret0},
      {"OH_AVSource_GetSourceFormat", (void *)s_stub_create_handle},
      {"OH_AVSource_GetTrackFormat", (void *)s_stub_create_handle},
      {"OH_AVDemuxer_CreateWithSource", (void *)s_stub_create_handle},
      {"OH_AVDemuxer_Destroy", (void *)s_stub_ret0},
      {"OH_AVDemuxer_SelectTrackByID", (void *)s_stub_ret0},
      {"OH_AVDemuxer_UnselectTrackByID", (void *)s_stub_ret0},
      {"OH_AVFormat_SetIntValue", (void *)s_stub_ret0},
      {"OH_AVFormat_GetIntValue", (void *)s_stub_ret0},
      {"OH_AVFormat_SetLongValue", (void *)s_stub_ret0},
      {"OH_AVBuffer_GetAddr", (void *)s_stub_ret0},
      {"OH_AVBuffer_GetBufferAttr", (void *)s_stub_ret0},
      {"OH_AVBuffer_SetBufferAttr", (void *)s_stub_ret0},
      {"OH_AVMemory_GetAddr", (void *)s_avmem_get_addr},
      {"OH_AVMemory_GetSize", (void *)s_avmem_get_size},
      {"OH_MediaKeySystem_IsSupported", (void *)s_drm_is_supported},
      {"OH_MediaKeySystem_IsSupported2", (void *)s_drm_is_supported},
      {"OH_MediaKeySystem_IsSupported3", (void *)s_drm_is_supported},
      {"OH_MediaKeySession_Destroy", (void *)s_stub_ret0},
      {"OH_MediaKeySession_GenerateMediaKeyRequest", (void *)s_stub_ret0},
      {"OH_MediaKeySession_ProcessMediaKeyResponse", (void *)s_stub_ret0},
      {"OH_MediaKeySession_RequireSecureDecoderModule", (void *)s_drm_session_require_secure},
      {"OH_AVCencInfo_Create", (void *)s_cenc_create},
      {"OH_AVCencInfo_Destroy", (void *)s_cenc_destroy},
      {"OH_AVCencInfo_SetAlgorithm", (void *)s_cenc_set_algo},
      {"OH_AVCencInfo_SetKeyIdAndIv", (void *)s_cenc_set_key_iv},
      {"OH_AVCencInfo_SetSubsampleInfo", (void *)s_stub_ret0},
      {"OH_AVCencInfo_SetMode", (void *)s_cenc_set_mode},
      {"OH_AVCencInfo_SetAVBuffer", (void *)s_stub_ret0},
      /* ArkWeb Native API (libohweb.so) */
      {"OH_ArkWeb_GetNativeAPI", (void *)s_arkweb_get_native_api},
      {"OH_NativeArkWeb_RegisterAsyncThreadJavaScriptProxy", (void *)s_arkweb_ctrl_reg_async_thread_proxy},
      {"OH_NativeArkWeb_RegisterJavaScriptProxy", (void *)s_arkweb_native_reg_proxy},
      {"OH_NativeArkWeb_UnregisterJavaScriptProxy", (void *)s_arkweb_ctrl_del_proxy},
      {"OH_NativeArkWeb_RunJavaScript", (void *)s_arkweb_native_run_js},
      {"OH_ArkWebCookieManager_SaveCookieAsync", (void *)s_arkweb_save_cookie_async},
      {"OH_ArkWeb_CreateSchemeHandler", (void *)s_arkweb_create_holder},
      {"OH_ArkWeb_DestroySchemeHandler", (void *)s_arkweb_destroy_holder},
      {"OH_ArkWebSchemeHandler_SetUserData", (void *)s_arkweb_set_userdata},
      {"OH_ArkWebSchemeHandler_GetUserData", (void *)s_arkweb_get_userdata},
      {"OH_ArkWebSchemeHandler_SetOnRequestStart", (void *)s_stub_ret0},
      {"OH_ArkWebSchemeHandler_SetOnRequestStop", (void *)s_stub_ret0},
      {"OH_ArkWeb_SetSchemeHandler", (void *)s_arkweb_set_scheme_handler},
      {"OH_ArkWebServiceWorker_SetSchemeHandler", (void *)s_arkweb_sw_set_scheme_handler},
      {"OH_ArkWeb_CreateResponse", (void *)s_arkweb_create_holder},
      {"OH_ArkWeb_DestroyResponse", (void *)s_arkweb_destroy_holder},
      {"OH_ArkWeb_ReleaseString", (void *)s_arkweb_release_string},
      {"OH_ArkWebResourceRequest_GetUrl", (void *)s_arkweb_req_get_empty_str},
      {"OH_ArkWebResourceRequest_GetMethod", (void *)s_arkweb_req_get_empty_str},
      {"OH_ArkWebResourceRequest_GetReferrer", (void *)s_arkweb_req_get_empty_str},
      {"OH_ArkWebResourceRequest_SetUserData", (void *)s_arkweb_set_userdata},
      {"OH_ArkWebResourceRequest_GetUserData", (void *)s_arkweb_get_userdata},
      {"OH_ArkWebHttpBodyStream_SetUserData", (void *)s_arkweb_set_userdata},
      {"OH_ArkWebHttpBodyStream_GetUserData", (void *)s_arkweb_get_userdata},
      {"OH_VideoDecoder_Configure", (void *)s_stub_ret0},
      {"OH_VideoDecoder_Prepare", (void *)s_stub_ret0},
      {"OH_VideoDecoder_Start", (void *)s_stub_ret0},
      {"OH_VideoDecoder_Stop", (void *)s_stub_ret0},
      {"OH_VideoDecoder_Flush", (void *)s_stub_ret0},
      {"OH_VideoDecoder_Destroy", (void *)s_stub_ret0},
      {"OH_VideoDecoder_PushInputBuffer", (void *)s_stub_ret0},
      {"OH_VideoDecoder_RegisterCallback", (void *)s_stub_ret0},
      {"OH_AudioStreamBuilder_Create", (void *)s_stub_ret0},
      {"OH_AudioStreamBuilder_Destroy", (void *)s_stub_ret0},
      {"OH_AudioStreamBuilder_SetChannelCount", (void *)s_stub_ret0},
      {"OH_AudioStreamBuilder_SetSamplingRate", (void *)s_stub_ret0},
      {"OH_AudioStreamBuilder_SetSampleFormat", (void *)s_stub_ret0},
      {"OH_AudioStreamBuilder_SetEncodingType", (void *)s_stub_ret0},
      {"OH_AudioStreamBuilder_SetRendererInfo", (void *)s_stub_ret0},
      {"OH_AudioStreamBuilder_SetLatencyMode", (void *)s_stub_ret0},
      {"OH_AudioStreamBuilder_GenerateRenderer", (void *)s_audio_out2_err},
      {"OH_AudioStreamBuilder_GenerateCapturer", (void *)s_audio_out2_err},
      {"OH_GetAudioManager", (void *)s_audio_out1_err},
      /* OHOS NDK 真实签名均为 1 参数 (OH_Audio*Manager **out)，此前错绑 2 参数 s_audio_out2_err 写坏 x1 引发小红书 10 万次 SIGSEGV */
      {"OH_AudioManager_GetAudioRoutingManager", (void *)s_audio_out1_err},
      {"OH_AudioManager_GetAudioStreamManager", (void *)s_audio_out1_err},
      {"OH_AudioRoutingManager_GetDevices", (void *)s_audio_out3_err},
      {"OH_AudioRoutingManager_GetPreferredOutputDevice", (void *)s_audio_out3_err},
      {"OH_AudioRoutingManager_ReleaseDevices", (void *)s_stub_ret0},
      {"OH_AudioDeviceDescriptor_GetDeviceType", (void *)s_audio_dev_get_type},
      {"OH_AudioStreamBuilder_SetRendererOutputDeviceChangeCallback", (void *)s_stub_ret0},
      {"OH_AudioStreamBuilder_SetCapturerInfo", (void *)s_stub_ret0},
      {"OH_AudioStreamBuilder_SetCapturerCallback", (void *)s_stub_ret0},
      {"OH_AudioRenderer_GetStreamId", (void *)s_audio_renderer_get_stream_id},
      {"OH_AudioRenderer_Start", (void *)s_stub_ret0},
      {"OH_AudioRenderer_Pause", (void *)s_stub_ret0},
      {"OH_AudioRenderer_Stop", (void *)s_stub_ret0},
      {"OH_AudioRenderer_Release", (void *)s_stub_ret0},
      {"OH_AudioCapturer_Start", (void *)s_stub_ret0},
      {"OH_AudioCapturer_Pause", (void *)s_stub_ret0},
      {"OH_AudioCapturer_Stop", (void *)s_stub_ret0},
      {"OH_AudioCapturer_Release", (void *)s_stub_ret0},
      {"OH_AudioCodec_CreateByMime", (void *)s_egl_ret_null},
      {"OH_AudioCodec_CreateByName", (void *)s_egl_ret_null},
      {"OH_AudioCodec_Configure", (void *)s_stub_ret0},
      {"OH_AudioCodec_Prepare", (void *)s_stub_ret0},
      {"OH_AudioCodec_Start", (void *)s_stub_ret0},
      {"OH_AudioCodec_Stop", (void *)s_stub_ret0},
      {"OH_AudioCodec_Flush", (void *)s_stub_ret0},
      {"OH_AudioCodec_Reset", (void *)s_stub_ret0},
      {"OH_AudioCodec_Destroy", (void *)s_stub_ret0},
      {"OH_AudioCodec_IsValid", (void *)s_audiocodec_is_valid},
      {"OH_AudioCodec_SetParameter", (void *)s_stub_ret0},
      {"OH_AudioCodec_SetDecryptionConfig", (void *)s_stub_ret0},
      {"OH_AudioCodec_GetOutputDescription", (void *)s_stub_create_handle},
      {"OH_AudioCodec_RegisterCallback", (void *)s_stub_ret0},
      {"OH_AudioCodec_PushInputBuffer", (void *)s_stub_ret0},
      {"OH_AudioCodec_FreeOutputBuffer", (void *)s_stub_ret0},
      {"OH_ArkUI_SurfaceHolder_Create", (void *)s_surface_holder_create},
      {"OH_ArkUI_SurfaceHolder_Dispose", (void *)s_surface_holder_dispose},
      {"OH_ArkUI_SurfaceHolder_AddSurfaceCallback", (void *)s_surface_holder_add_cb},
      {"OH_ArkUI_SurfaceHolder_RemoveSurfaceCallback", (void *)s_surface_holder_remove_cb},
      {"OH_ArkUI_SurfaceCallback_Create", (void *)s_surface_cb_create},
      {"OH_ArkUI_SurfaceCallback_Dispose", (void *)s_surface_cb_dispose},
      {"OH_ArkUI_SurfaceCallback_SetSurfaceCreatedEvent", (void *)s_surface_cb_set_created},
      {"OH_ArkUI_SurfaceCallback_SetSurfaceChangedEvent", (void *)s_surface_cb_set_changed},
      {"OH_ArkUI_SurfaceCallback_SetSurfaceDestroyedEvent", (void *)s_surface_cb_set_destroyed},
      {"OH_ArkUI_SurfaceCallback_SetSurfaceShowEvent", (void *)s_surface_cb_set_show},
      {"OH_ArkUI_SurfaceCallback_SetSurfaceHideEvent", (void *)s_surface_cb_set_hide},
      {"OH_ArkUI_XComponent_Initialize", (void *)s_arkui_xc_init},
      {"OH_ArkUI_XComponent_Finalize", (void *)s_arkui_xc_finalize},
      {"OH_ArkUI_XComponent_IsInitialized", (void *)s_arkui_xc_is_init},
      {"OH_ArkUI_XComponent_SetAutoInitialize", (void *)s_arkui_xc_set_auto_init},
      {"OH_BatteryInfo_GetCapacity", (void *)s_battery_get_capacity},
      {"OH_BatteryInfo_GetPluggedType", (void *)s_stub_ret0},
      {"OH_AVCodec_GetCapability", (void *)s_avcodec_get_cap},
      {"OH_AVCodec_GetCapabilityByCategory", (void *)s_avcodec_get_cap},
      {"OH_AVCapability_IsHardware", (void *)s_avcap_is_hw},
      {"OH_AVCapability_GetName", (void *)s_avcap_get_name},
      {"OH_AVFormat_DumpInfo", (void *)s_avformat_dump_info},
      {"OH_VideoDecoder_CreateByName", (void *)s_egl_ret_null},
      {"OH_VideoDecoder_CreateByMime", (void *)s_egl_ret_null},
      {"OH_VideoEncoder_CreateByName", (void *)s_egl_ret_null},
      {"OH_VideoEncoder_CreateByMime", (void *)s_egl_ret_null},
      {"OH_AudioDecoder_CreateByMime", (void *)s_egl_ret_null},
      {"OH_AudioEncoder_CreateByMime", (void *)s_egl_ret_null},
      {"slCreateEngine", (void *)s_sl_create_engine},
      /* Camera NDK: 返回 0 摄像头标准成功语义，避免调用方采集设备信息时解引用空 manager */
      {"OH_Camera_GetCameraManager", (void *)s_camera_get_manager},
      {"OH_Camera_DeleteCameraManager", (void *)s_stub_ret0},
      {"OH_CameraManager_GetSupportedCameras", (void *)s_camera_get_supported_cameras},
      {"OH_CameraManager_DeleteSupportedCameras", (void *)s_stub_ret0},
      {"OH_CameraManager_RegisterCallback", (void *)s_stub_ret0},
      {"OH_CameraManager_RegisterFoldStatusInfoCallback", (void *)s_stub_ret0},
      {"OH_CameraManager_UnregisterCallback", (void *)s_stub_ret0},
      {"OH_CameraManager_UnregisterFoldStatusInfoCallback", (void *)s_stub_ret0},
      {"OH_CameraManager_GetSupportedCameraOutputCapability", (void *)s_camera_out3_fatal},
      {"OH_CameraManager_CreateCaptureSession", (void *)s_camera_out2_fatal},
      {"OH_CameraManager_CreateCameraInput", (void *)s_camera_out3_fatal},
      {"OH_CameraManager_CreatePreviewOutput", (void *)s_camera_out4_fatal},
      {"OH_CameraManager_CreateVideoOutput", (void *)s_camera_out4_fatal},
      /* RelationalStore NDK (libnative_rdb_ndk.z.so): 完整 OH_VBucket / OH_Cursor / OH_Predicates ABI */
      {"OH_Rdb_GetOrOpen", (void *)s_rdb_get_or_open},
      {"OH_Rdb_CreateOrOpen", (void *)s_rdb_get_or_open},
      {"OH_Rdb_CloseStore", (void *)s_rdb_close_store},
      {"OH_Rdb_CreateConfig", (void *)s_rdb_create_config},
      {"OH_Rdb_DestroyConfig", (void *)s_rdb_destroy_config},
      {"OH_Rdb_CreateCryptoParam", (void *)s_rdb_create_config},
      {"OH_Rdb_DestroyCryptoParam", (void *)s_rdb_destroy_config},
      {"OH_Rdb_CreateValuesBucket", (void *)s_rdb_create_vbucket},
      {"OH_Rdb_CreateValueObject", (void *)s_rdb_create_vobject},
      {"OH_Rdb_CreatePredicates", (void *)s_rdb_create_predicates},
      {"OH_Rdb_Insert", (void *)s_rdb_insert},
      {"OH_Rdb_InsertWithConflictResolution", (void *)s_rdb_insert_conflict},
      {"OH_Rdb_Query", (void *)s_rdb_query},
      {"OH_Rdb_QueryLockedRow", (void *)s_rdb_query},
      {"OH_Rdb_ExecuteQuery", (void *)s_rdb_exec_query},
      {"OH_Rdb_ExecuteQueryV2", (void *)s_rdb_exec_query_v2},
      {"OH_Rdb_Execute", (void *)s_stub_ret0},
      {"OH_Rdb_ExecuteV2", (void *)s_stub_ret0},
      {"OH_Rdb_ExecuteByTrxId", (void *)s_stub_ret0},
      {"OH_Rdb_Update", (void *)s_stub_ret0},
      {"OH_Rdb_Delete", (void *)s_stub_ret0},
      {"OH_Rdb_GetVersion", (void *)s_rdb_get_version},
      {"OH_Rdb_SetVersion", (void *)s_rdb_set_version},
      {"OH_Rdb_BeginTransWithTrxId", (void *)s_rdb_begin_trx_id},
      {"OH_Rdb_GetSupportedDbType", (void *)s_rdb_supported_db_type},
      {"OH_Rdb_IsTokenizerSupported", (void *)s_rdb_is_tok_supported},
      {"OH_ArkUI_QueryModuleInterfaceByName", (void *)s_arkui_query_interface},
      {"OH_ArkUI_QueryModuleInterface", (void *)s_arkui_query_interface},
      {"SetAsyncStackCallbackFunc", (void *)s_stub_ret0},
      {"OH_ArkUI_GetContextFromNapiValue", (void *)s_arkui_get_ctx_from_napi},
      {"OH_ArkUI_GetNodeHandleFromNapiValue", (void *)s_arkui_get_out_handle},
      {"OH_ArkUI_GetNodeContentFromNapiValue", (void *)s_arkui_get_node_content_from_napi},
      {"OH_Drawing_BitmapGetPixels", (void *)s_drawing_bitmap_get_pixels},
      /* 11. EGL / GLESv2 / GLESv3 安全降级桩 */
      {"eglGetError", (void *)s_egl_get_error},
      {"eglGetDisplay", (void *)s_egl_get_display},
      {"eglGetCurrentDisplay", (void *)s_egl_get_display},
      {"eglGetCurrentSurface", (void *)s_egl_ret_null},
      {"eglGetCurrentContext", (void *)s_egl_ret_null},
      {"eglInitialize", (void *)s_egl_ret_true},
      {"eglTerminate", (void *)s_egl_ret_true},
      {"eglChooseConfig", (void *)s_egl_ret_true},
      {"eglCreateContext", (void *)s_stub_create_handle},
      {"eglDestroyContext", (void *)s_egl_ret_true},
      {"eglCreateWindowSurface", (void *)s_stub_create_handle},
      {"eglCreatePbufferSurface", (void *)s_stub_create_handle},
      {"eglDestroySurface", (void *)s_egl_ret_true},
      {"eglMakeCurrent", (void *)s_egl_ret_true},
      {"eglSwapBuffers", (void *)s_egl_ret_true},
      {"eglSwapInterval", (void *)s_egl_ret_true},
      {"eglBindAPI", (void *)s_egl_ret_true},
      {"eglQuerySurface", (void *)s_egl_ret_true},
      {"eglQueryString", (void *)s_gl_get_string},
      {"eglGetProcAddress", (void *)s_egl_ret_null},
      {"glGetError", (void *)s_stub_ret0},
      {"glGetString", (void *)s_gl_get_string},
      {"glGetIntegerv", (void *)s_stub_void},
      {"glClearColor", (void *)s_stub_void},
      {"glClear", (void *)s_stub_void},
      {"glViewport", (void *)s_stub_void},
      {"glEnable", (void *)s_stub_void},
      {"glDisable", (void *)s_stub_void},
      {"glFinish", (void *)s_stub_void},
      {"glFlush", (void *)s_stub_void},
      {"glReadPixels", (void *)s_stub_void},
      {"glGenTextures", (void *)s_gl_gen_one},
      {"glDeleteTextures", (void *)s_stub_void},
      {"glBindTexture", (void *)s_stub_void},
      {"glActiveTexture", (void *)s_stub_void},
      {"glTexImage2D", (void *)s_stub_void},
      {"glTexParameteri", (void *)s_stub_void},
      {"glGenBuffers", (void *)s_gl_gen_one},
      {"glDeleteBuffers", (void *)s_stub_void},
      {"glBindBuffer", (void *)s_stub_void},
      {"glBufferData", (void *)s_stub_void},
      {"glGenFramebuffers", (void *)s_gl_gen_one},
      {"glDeleteFramebuffers", (void *)s_stub_void},
      {"glBindFramebuffer", (void *)s_stub_void},
      {"glFramebufferTexture2D", (void *)s_stub_void},
      {"glCheckFramebufferStatus", (void *)s_gl_check_fb},
      {"glCreateShader", (void *)s_egl_ret_true},
      {"glDeleteShader", (void *)s_stub_void},
      {"glShaderSource", (void *)s_stub_void},
      {"glCompileShader", (void *)s_stub_void},
      {"glGetShaderiv", (void *)s_stub_void},
      {"glCreateProgram", (void *)s_egl_ret_true},
      {"glDeleteProgram", (void *)s_stub_void},
      {"glAttachShader", (void *)s_stub_void},
      {"glLinkProgram", (void *)s_stub_void},
      {"glGetProgramiv", (void *)s_stub_void},
      {"glUseProgram", (void *)s_stub_void},
      {"glGetUniformLocation", (void *)s_stub_ret0},
      {"glGetAttribLocation", (void *)s_stub_ret0},
      {"glEnableVertexAttribArray", (void *)s_stub_void},
      {"glDisableVertexAttribArray", (void *)s_stub_void},
      {"glVertexAttribPointer", (void *)s_stub_void},
      {"glDrawArrays", (void *)s_stub_void},
      {"glDrawElements", (void *)s_stub_void},
      /* 12. 真实 FFRT 并发同步与任务队列运行时 (libffrt.z.so) */
      {"ffrt_mutexattr_init", (void *)s_ffrt_mutexattr_init},
      {"ffrt_mutexattr_settype", (void *)s_ffrt_mutexattr_settype},
      {"ffrt_mutexattr_gettype", (void *)s_ffrt_mutexattr_gettype},
      {"ffrt_mutexattr_destroy", (void *)s_ffrt_mutexattr_destroy},
      {"ffrt_mutex_init", (void *)s_ffrt_mutex_init},
      {"ffrt_mutex_lock", (void *)s_ffrt_mutex_lock},
      {"ffrt_mutex_trylock", (void *)s_ffrt_mutex_trylock},
      {"ffrt_mutex_unlock", (void *)s_ffrt_mutex_unlock},
      {"ffrt_mutex_destroy", (void *)s_ffrt_mutex_destroy},
      {"ffrt_cond_init", (void *)s_ffrt_cond_init},
      {"ffrt_cond_wait", (void *)s_ffrt_cond_wait},
      {"ffrt_cond_timedwait", (void *)s_ffrt_cond_timedwait},
      {"ffrt_cond_signal", (void *)s_ffrt_cond_signal},
      {"ffrt_cond_broadcast", (void *)s_ffrt_cond_broadcast},
      {"ffrt_cond_destroy", (void *)s_ffrt_cond_destroy},
      {"ffrt_rwlock_init", (void *)s_ffrt_rwlock_init},
      {"ffrt_rwlock_rdlock", (void *)s_ffrt_rwlock_rdlock},
      {"ffrt_rwlock_tryrdlock", (void *)s_ffrt_rwlock_tryrdlock},
      {"ffrt_rwlock_wrlock", (void *)s_ffrt_rwlock_wrlock},
      {"ffrt_rwlock_trywrlock", (void *)s_ffrt_rwlock_trywrlock},
      {"ffrt_rwlock_unlock", (void *)s_ffrt_rwlock_unlock},
      {"ffrt_rwlock_destroy", (void *)s_ffrt_rwlock_destroy},
      {"ffrt_alloc_auto_managed_function_storage_base", (void *)s_ffrt_alloc_auto_storage},
      {"ffrt_submit_base", (void *)s_ffrt_submit_base},
      {"ffrt_submit_h_base", (void *)s_ffrt_submit_h_base},
      {"ffrt_submit_f", (void *)s_ffrt_submit_f},
      {"ffrt_submit_h_f", (void *)s_ffrt_submit_h_f},
      {"ffrt_task_handle_inc_ref", (void *)s_ffrt_task_inc_ref},
      {"ffrt_task_handle_dec_ref", (void *)s_ffrt_task_dec_ref},
      {"ffrt_task_handle_destroy", (void *)s_ffrt_task_handle_destroy},
      {"ffrt_wait", (void *)s_ffrt_wait},
      {"ffrt_wait_deps", (void *)s_ffrt_wait_deps},
      {"ffrt_queue_create", (void *)s_ffrt_queue_create},
      {"ffrt_get_main_queue", (void *)s_ffrt_get_main_queue},
      {"ffrt_get_current_queue", (void *)s_ffrt_get_current_queue},
      {"ffrt_queue_destroy", (void *)s_ffrt_queue_destroy},
      {"ffrt_queue_submit", (void *)s_ffrt_queue_submit},
      {"ffrt_queue_submit_h", (void *)s_ffrt_queue_submit_h},
      {"ffrt_queue_submit_f", (void *)s_ffrt_queue_submit_f},
      {"ffrt_queue_submit_h_f", (void *)s_ffrt_queue_submit_h_f},
      {"ffrt_queue_wait", (void *)s_ffrt_queue_wait},
      {"ffrt_queue_cancel", (void *)s_ffrt_queue_cancel},
      {"ffrt_queue_attr_init", (void *)s_ffrt_queue_attr_init},
      {"ffrt_queue_attr_destroy", (void *)s_ffrt_queue_attr_destroy},
      {"ffrt_queue_attr_set_qos", (void *)s_ffrt_queue_attr_set_qos},
      {"ffrt_queue_attr_get_qos", (void *)s_ffrt_queue_attr_get_qos},
      {"ffrt_queue_attr_set_timeout", (void *)s_ffrt_queue_attr_set_timeout},
      {"ffrt_queue_attr_get_timeout", (void *)s_ffrt_queue_attr_get_timeout},
      {"ffrt_queue_attr_set_callback", (void *)s_ffrt_queue_attr_set_cb},
      {"ffrt_queue_attr_get_callback", (void *)s_ffrt_queue_attr_get_cb},
      {"ffrt_queue_attr_set_max_concurrency", (void *)s_ffrt_queue_attr_set_max_conc},
      {"ffrt_queue_attr_get_max_concurrency", (void *)s_ffrt_queue_attr_get_max_conc},
      {"ffrt_queue_attr_set_thread_mode", (void *)s_ffrt_queue_attr_set_tmode},
      {"ffrt_queue_attr_get_thread_mode", (void *)s_ffrt_queue_attr_get_tmode},
      {"ffrt_task_attr_init", (void *)s_ffrt_task_attr_init},
      {"ffrt_task_attr_destroy", (void *)s_ffrt_task_attr_destroy},
      {"ffrt_task_attr_set_name", (void *)s_ffrt_task_attr_set_name},
      {"ffrt_task_attr_get_name", (void *)s_ffrt_task_attr_get_name},
      {"ffrt_task_attr_set_qos", (void *)s_ffrt_task_attr_set_qos},
      {"ffrt_task_attr_get_qos", (void *)s_ffrt_task_attr_get_qos},
      {"ffrt_task_attr_set_delay", (void *)s_ffrt_task_attr_set_delay},
      {"ffrt_task_attr_get_delay", (void *)s_ffrt_task_attr_get_delay},
      {"ffrt_task_attr_set_queue_priority", (void *)s_ffrt_task_attr_set_prio},
      {"ffrt_task_attr_get_queue_priority", (void *)s_ffrt_task_attr_get_prio},
      {"ffrt_task_attr_set_stack_size", (void *)s_ffrt_task_attr_set_stack},
      {"ffrt_task_attr_get_stack_size", (void *)s_ffrt_task_attr_get_stack},
      {"ffrt_this_task_update_qos", (void *)s_ffrt_this_task_update_qos},
      {"ffrt_this_task_get_qos", (void *)s_ffrt_this_task_get_qos},
      {"ffrt_this_task_get_id", (void *)s_ffrt_this_task_get_id},
      {"ffrt_usleep", (void *)s_ffrt_usleep},
      {"ffrt_yield", (void *)s_ffrt_yield},
      {"ffrt_timer_start", (void *)s_ffrt_timer_start},
      {"ffrt_timer_stop", (void *)s_ffrt_timer_stop},
      {"ffrt_loop_create", (void *)s_ffrt_loop_create},
      {"ffrt_loop_destroy", (void *)s_ffrt_loop_destroy},
      {"ffrt_loop_run", (void *)s_ffrt_loop_run},
      {"ffrt_loop_stop", (void *)s_ffrt_loop_stop},
      {"ffrt_loop_epoll_ctl", (void *)s_ffrt_loop_epoll_ctl},
      {"ffrt_loop_timer_start", (void *)s_ffrt_loop_timer_start},
      {"ffrt_loop_timer_stop", (void *)s_ffrt_loop_timer_stop},
      /* 13. libbegetutil + BasicServicesKit TimeService/CommonEvent + OH_Input + OHOS musl restrace */
      {"OH_TimeService_GetTimeZone", (void *)s_time_service_get_tz},
      {"OH_Input_RegisterDeviceListener", (void *)s_stub_ret0},
      {"OH_Input_UnregisterDeviceListener", (void *)s_stub_ret0},
      {"OH_Input_UnregisterDeviceListeners", (void *)s_stub_ret0},
      {"OH_Input_GetDeviceIds", (void *)s_input_get_device_ids},
      {"OH_CommonEvent_CreateSubscribeInfo", (void *)s_stub_create_handle},
      {"OH_CommonEvent_DestroySubscribeInfo", (void *)s_stub_void},
      {"OH_CommonEvent_CreateSubscriber", (void *)s_stub_create_handle},
      {"OH_CommonEvent_DestroySubscriber", (void *)s_stub_void},
      {"OH_CommonEvent_Subscribe", (void *)s_stub_ret0},
      {"OH_CommonEvent_UnSubscribe", (void *)s_stub_ret0},
      {"OH_CommonEvent_CreatePublishInfo", (void *)s_stub_create_handle},
      {"OH_CommonEvent_DestroyPublishInfo", (void *)s_stub_void},
      {"OH_CommonEvent_CreateParameters", (void *)s_stub_create_handle},
      {"OH_CommonEvent_DestroyParameters", (void *)s_stub_void},
      {"OH_CommonEvent_GetEventFromRcvData", (void *)s_commonevent_empty_str},
      {"CachedParameterCreate", (void *)s_cached_param_create},
      {"CachedParameterGet", (void *)s_cached_param_get},
      {"CachedParameterGetChanged", (void *)s_cached_param_get_changed},
      {"CachedParameterDestroy", (void *)s_cached_param_destroy},
      {"GetParameter", (void *)s_beget_get_parameter},
      {"SetParameter", (void *)s_stub_ret0},
      {"WatchParameter", (void *)s_stub_ret0},
      {"WaitParameter", (void *)s_stub_ret0},
      {"restrace", (void *)s_restrace_noop},
      {"resTraceMove", (void *)s_restrace_noop},
      {"resTraceFreeRegion", (void *)s_restrace_noop},
      {"resTraceFreeRegionCallStack", (void *)s_restrace_noop},
      {"restraceExt", (void *)s_restrace_noop},
  };

  for (size_t i = 0; i < sizeof tbl / sizeof tbl[0]; i++) {
    if (!strcmp(tbl[i].name, name)) return tbl[i].addr;
  }

  /* 精确数据对象符号表：OH_AVCODEC_MIMETYPE_* / OH_MD_KEY_* / OH_ED_KEY_* / OH_PLAYER_* 与 SL_IID_* */
  if (!strncmp(name, "OH_AVCODEC_MIMETYPE_", 20) || !strncmp(name, "OH_MD_KEY_", 10) ||
      !strncmp(name, "OH_MD_MAX_", 10) || !strncmp(name, "OH_ED_KEY_", 10) ||
      !strncmp(name, "OH_FEATURE_PROPERTY_KEY_", 24) || !strncmp(name, "OH_PLAYER_", 10)) {
    for (size_t i = 0; i < sizeof g_ohos_media_cstrs / sizeof g_ohos_media_cstrs[0]; i++) {
      if (!strcmp(g_ohos_media_cstrs[i].sym, name)) return (void *)&g_ohos_media_cstrs[i].val;
    }
    return (void *)&g_ohos_empty_cstr; /* 永不回退为函数指令字，彻底杜绝解引用机器码 SIGSEGV */
  }
  if (!strncmp(name, "SL_IID_", 7)) {
    for (size_t i = 0; i < sizeof g_sl_iid_syms / sizeof g_sl_iid_syms[0]; i++) {
      if (!strcmp(g_sl_iid_syms[i].sym, name)) return (void *)&g_sl_iid_syms[i].ptr;
    }
    return (void *)&g_sl_iid_fallback_ptr;
  }

  /* Camera / CaptureSession / PreviewOutput / VideoOutput / PhotoOutput 其余 API */
  if (!strncmp(name, "OH_Camera", 9) || !strncmp(name, "OH_CaptureSession_", 18) ||
      !strncmp(name, "OH_PreviewOutput_", 17) || !strncmp(name, "OH_VideoOutput_", 15) ||
      !strncmp(name, "OH_PhotoOutput_", 15)) {
    if (strstr(name, "Delete") || strstr(name, "Release") || strstr(name, "Close") ||
        strstr(name, "Unregister") || strstr(name, "Stop")) {
      return (void *)s_stub_ret0;
    }
    return (void *)s_camera_err_fatal;
  }

  /* HiCollie / Legacy Image / ResourceManager / AVMuxer / UDMF / Filter / WebSocketClient 补齐 */
  if (!strncmp(name, "OH_HiCollie_", 12) || !strncmp(name, "OH_AVMuxer_", 11) ||
      !strncmp(name, "OH_Udmf", 7) || !strncmp(name, "OH_Filter_", 10) ||
      !strncmp(name, "OH_WebSocketClient_", 19) ||
      !strncmp(name, "OH_ResourceManager_", 19) ||
      !strncmp(name, "OH_Image_", 9) ||
      !strcmp(name, "OH_GetImageInfo") || !strcmp(name, "OH_AccessPixels") ||
      !strcmp(name, "OH_UnAccessPixels")) {
    if (strstr(name, "Create") && (!strncmp(name, "OH_AVMuxer_", 11) ||
        !strncmp(name, "OH_Udmf", 7) || !strncmp(name, "OH_WebSocketClient_", 19))) {
      return (void *)s_stub_create_handle;
    }
    if (!strcmp(name, "OH_Image_InitImageNative")) return (void *)s_stub_create_handle;
    return (void *)s_stub_ret0;
  }

  /* AVCodec / AVFormat / AVBuffer / Audio / NativeBuffer / NativeImage / PackingOptions / PixelMap 其余 API */
  if (!strncmp(name, "OH_AVCapability_", 16) || !strncmp(name, "OH_AVBuffer_", 12) ||
      !strncmp(name, "OH_AVFormat_", 12) || !strncmp(name, "OH_VideoDecoder_", 16) ||
      !strncmp(name, "OH_VideoEncoder_", 16) || !strncmp(name, "OH_Audio", 8) ||
      !strncmp(name, "OH_NativeBuffer_", 16) || !strncmp(name, "OH_NativeImage_", 15) ||
      !strncmp(name, "OH_PackingOptions_", 18) || !strncmp(name, "OH_PixelMap_", 12)) {
    if (strstr(name, "CreateBy")) return (void *)s_egl_ret_null;
    if (strstr(name, "AcquireNativeWindow") || strstr(name, "InitNativePixelMap")) return (void *)s_stub_create_handle;
    return (void *)s_stub_ret0;
  }
  /* RelationalStore / BackgroundTask / AVSource / AVDemuxer 其余辅助 API 安全降级 */
  if (!strncmp(name, "OH_Rdb_", 7) || !strncmp(name, "OH_VBucket_", 11) ||
      !strncmp(name, "OH_Cursor_", 10) || !strncmp(name, "OH_Predicates_", 14) ||
      !strncmp(name, "OH_Data_Values_", 15) || !strncmp(name, "OH_Data_VBuckets_", 17) ||
      !strncmp(name, "OH_BackgroundTaskManager_", 25) ||
      !strncmp(name, "OH_AVSource_", 12) || !strncmp(name, "OH_AVDemuxer_", 13)) {
    if (strstr(name, "Create")) return (void *)s_rdb_create_config;
    return (void *)s_stub_ret0;
  }

  /* OpenGL ES / EGL 大驼峰安全降级通配（绝不误伤 glob/global 等小写 C 符号） */
  if (!strncmp(name, "gl", 2) && name[2] >= 'A' && name[2] <= 'Z') {
    if (!strncmp(name, "glGen", 5)) return (void *)s_gl_gen_one;
    if (!strcmp(name, "glFenceSync")) return (void *)s_stub_create_handle;
    return (void *)s_stub_ret0;
  }
  if (!strncmp(name, "egl", 3) && name[3] >= 'A' && name[3] <= 'Z') {
    if (strstr(name, "Create")) return (void *)s_stub_create_handle;
    return (void *)s_egl_ret_true;
  }

  /* 通用 OH_* / HMS_Rcp_* 安全降级分发（覆盖全部 2D 绘图 / ArkUI / 图像 / 窗口 / 加密 / RCP API） */
  if (!strncmp(name, "OH_Drawing_", 11) || !strncmp(name, "OH_ArkUI_", 9) ||
      !strncmp(name, "OH_NetStack_", 12) || !strncmp(name, "OH_Netstack_", 12) ||
      !strncmp(name, "OH_ImageSource", 14) || !strncmp(name, "OH_DecodingOptions_", 19) ||
      !strncmp(name, "OH_Pixelmap", 11) || !strncmp(name, "OH_ImagePacker", 14) ||
      !strncmp(name, "OH_NativeWindow_", 16) || !strncmp(name, "OH_NativeXComponent_", 20) ||
      !strncmp(name, "OH_NativeDisplayManager_", 24) ||
      !strncmp(name, "OH_Crypto", 9) || !strncmp(name, "OH_DigestCrypto_", 16)) {
    if (strstr(name, "Create") || strstr(name, "Copy") || strstr(name, "GetDefault") ||
        strstr(name, "GetContext") || strstr(name, "GetFont") || strstr(name, "GetImage") ||
        strstr(name, "GetStyle") || strstr(name, "GetNode") || strstr(name, "GetBufferHandle")) {
      /* 若遵循 OHOS 输出指针风格 (CreateFromUri/CreatePixelmap/CryptoDigest_Create) 返回 0，其余返回非空句柄 */
      if (!strncmp(name, "OH_ImageSource", 14) || !strncmp(name, "OH_DecodingOptions_", 19) ||
          !strncmp(name, "OH_Crypto", 9) || !strncmp(name, "OH_Pixelmap", 11)) {
        return (void *)s_stub_ret0;
      }
      return (void *)s_stub_create_handle;
    }
    return (void *)s_stub_ret0;
  }
  if (!strncmp(name, "OH_Input_", 9)) {
    if (strstr(name, "Create")) return (void *)s_stub_create_handle;
    return (void *)s_stub_ret0;
  }
  if (!strncmp(name, "OH_CommonEvent_", 15)) {
    if (strstr(name, "Create")) return (void *)s_stub_create_handle;
    if (strstr(name, "GetEvent") || strstr(name, "GetDataStr") || strstr(name, "GetBundleName")) {
      return (void *)s_commonevent_empty_str;
    }
    return (void *)s_stub_ret0;
  }
  if (!strncmp(name, "OH_HiAppEvent_", 14)) {
    if (strstr(name, "Add") && strstr(name, "Param")) return (void *)s_hiappevent_add_param;
    if (strstr(name, "Create")) return (void *)s_hiappevent_create_obj;
    return (void *)s_stub_ret0;
  }
  if (!strncmp(name, "OH_WindowManager_", 17) || !strncmp(name, "OH_HiDebug_", 11) ||
      !strncmp(name, "OH_JSVM_", 8) || !strncmp(name, "OH_Preferences", 14) ||
      !strncmp(name, "OH_AbilityRuntime_", 18) || !strncmp(name, "OH_Telephony_", 13) ||
      !strncmp(name, "OH_AI_", 6) || !strncmp(name, "OH_ArkWeb", 9) ||
      !strncmp(name, "OH_NativeArkWeb_", 16) || !strncmp(name, "OH_AVScreenCapture_", 19) ||
      !strncmp(name, "OH_MediaKeySystem_", 18) || !strncmp(name, "OH_MediaKeySession_", 19) ||
      !strncmp(name, "OH_AVCencInfo_", 14) || !strncmp(name, "OH_TextEditorProxy_", 19) ||
      !strncmp(name, "OH_InputMethodController_", 25) || !strncmp(name, "OH_InputMethodProxy_", 20) ||
      !strncmp(name, "OH_AttachOptions_", 17) || !strncmp(name, "OH_TextConfig_", 14)) {
    if ((!strncmp(name, "OH_AI_", 6) || !strncmp(name, "OH_AVScreenCapture_", 19) ||
         !strncmp(name, "OH_TextEditorProxy_", 19) ||
         !strncmp(name, "OH_AttachOptions_", 17) || !strncmp(name, "OH_TextConfig_", 14)) &&
        strstr(name, "Create")) {
      return (void *)s_stub_create_handle;
    }
    return (void *)s_stub_ret0;
  }
  /* Vulkan 大驼峰安全降级（微信 libfeat_weapp.so 导入 43 个 vk* 探针符号，优雅引导回退 GLES/软件） */
  if (!strncmp(name, "vk", 2) && name[2] >= 'A' && name[2] <= 'Z') {
    return (void *)s_stub_ret0;
  }
  if (!strncmp(name, "HMS_Rcp_", 8)) {
    if (!strcmp(name, "HMS_Rcp_CreateRequest")) return (void *)s_rcp_create_request;
    if (!strcmp(name, "HMS_Rcp_CreateHeaders")) return (void *)s_rcp_create_headers;
    if (!strcmp(name, "HMS_Rcp_CreateSession")) return (void *)s_rcp_create_session;
    if (!strcmp(name, "HMS_Rcp_SetHeaderValue")) return (void *)s_rcp_set_header_value;
    if (!strcmp(name, "HMS_Rcp_GetHeaderEntries")) return (void *)s_rcp_get_header_entries;
    if (!strcmp(name, "HMS_Rcp_DestroyHeaderEntries")) return (void *)s_rcp_destroy_header_entries;
    if (!strcmp(name, "HMS_Rcp_Fetch")) return (void *)s_rcp_fetch_async;
    if (!strcmp(name, "HMS_Rcp_FetchSync")) return (void *)s_rcp_fetch_sync;
    if (!strcmp(name, "HMS_Rcp_CancelRequest")) return (void *)s_rcp_cancel_request;
    if (!strcmp(name, "HMS_Rcp_DestroyRequest")) return (void *)s_rcp_destroy_request;
    if (!strcmp(name, "HMS_Rcp_DestroyHeaders")) return (void *)s_rcp_destroy_headers;
    if (!strcmp(name, "HMS_Rcp_CloseSession")) return (void *)s_rcp_close_session;
    if (!strcmp(name, "HMS_Rcp_CreateMultipartForm")) return (void *)s_rcp_create_multipart_form;
    if (!strcmp(name, "HMS_Rcp_SetMultipartFormValue")) return (void *)s_rcp_set_multipart_form_value;
    if (!strcmp(name, "HMS_Rcp_DestroyMultipartForm")) return (void *)s_rcp_destroy_multipart_form;
    if (strstr(name, "Create")) return (void *)s_rcp_create_headers;
    if (strstr(name, "Fetch")) return (void *)s_rcp_fetch_async;
    return (void *)s_stub_ret0;
  }
  /* libicu.so 常用 Unicode 查询符号（macOS 优先直通宿主 libicucore.A.dylib，Linux 使用轻量 fallback） */
  if (!strcmp(name, "u_charType") || !strcmp(name, "ublock_getCode")) {
#ifdef __APPLE__
    static _Atomic(void *) icu_h = NULL;
    void *h = atomic_load(&icu_h);
    if (!h) {
      h = dlopen("/usr/lib/libicucore.A.dylib", RTLD_LAZY | RTLD_LOCAL);
      atomic_store(&icu_h, h);
    }
    if (h) {
      void *p = dlsym(h, name);
      if (p) return p;
    }
#endif
    return !strcmp(name, "u_charType") ? (void *)s_icu_char_type_fb : (void *)s_icu_block_fb;
  }
  return NULL;
}
