// hapsim_net.mm - 原生 macOS NSURLSession 真联网引擎 (hapsim_net) & 沙箱持久化存储 (hapsim_storage)
//
// 通过 napi_module_register 向进程内真 libace_napi.dylib 注册两个内置宿主模块：
//   1. `hapsim_net` (`default/hapsim_net`):
//      - request(opts, cb?): 非阻塞真 HTTP/HTTPS（NSURLSession + 系统全套根证书 + HTTP/2/3 +
//        gzip/deflate/br + 重定向控制 + Set-Cookie + 毫秒级 timing），支持回调与 Promise。
//      - resolveHost(hostname, cb?): 后台并发真 DNS (getaddrinfo)，返回 IP 字符串数组。
//      - getNetworkInfo(): 同步探测宿主机真实非回环 IPv4 与 /etc/resolv.conf DNS 服务器。
//   2. `hapsim_storage` (`default/hapsim_storage`):
//      - readFileSync(relPath): string | null (读 HAPSIM_SANDBOX_DIR/el2/preferences/<relPath>)
//      - writeFileSync(relPath, content): boolean (tmp+rename 原子持久化写盘)
//      - deleteFileSync(relPath): boolean
//      - listFilesSync(): string[]
//      - readRawFileSync(relPath): ArrayBuffer | null (读 HAPSIM_RAWFILE_ROOT/<relPath>)

#import <Foundation/Foundation.h>
#import <Network/Network.h>
#import <Security/Security.h>

#include <arpa/inet.h>
#include <crt_externs.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include <atomic>
#include <cmath>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../elf/ohos_elf.h"

// OpenHarmony 6.0 libglobal_resmgr_mac.dylib 原生资源管理器符号（用于全模块 HAP+HSP resources.index 真解析）
extern "C" {
void *ohos_res_create_manager(bool isCreateDefault)
    asm("__ZN4OHOS6Global8Resource21CreateResourceManagerEb");
void *ohos_res_create_config(void)
    asm("__ZN4OHOS6Global8Resource15CreateResConfigEv");
int ohos_res_cfg_set_locale(void *cfg, const char *lang, const char *script, const char *region)
    asm("__ZN4OHOS6Global8Resource13ResConfigImpl13SetLocaleInfoEPKcS4_S4_");
void ohos_res_cfg_set_density(void *cfg, float density)
    asm("__ZN4OHOS6Global8Resource13ResConfigImpl16SetScreenDensityEf");
int ohos_res_update_config(void *rm, void *cfg, bool isTheme)
    asm("__ZN4OHOS6Global8Resource19ResourceManagerImpl15UpdateResConfigERNS1_9ResConfigEb");
bool ohos_res_add_resource(void *rm, const char *path, const uint32_t &selectedTypes, bool forceReload)
    asm("__ZN4OHOS6Global8Resource19ResourceManagerImpl11AddResourceEPKcRKjb");
int ohos_res_get_string_by_id(void *rm, uint32_t id, std::string &out)
    asm("__ZN4OHOS6Global8Resource19ResourceManagerImpl13GetStringByIdEjRNSt3__112basic_stringIcNS3_11char_traitsIcEENS3_9allocatorIcEEEE");
int ohos_res_get_string_by_name(void *rm, const char *name, std::string &out)
    asm("__ZN4OHOS6Global8Resource19ResourceManagerImpl15GetStringByNameEPKcRNSt3__112basic_stringIcNS5_11char_traitsIcEENS5_9allocatorIcEEEE");
int ohos_res_get_strarray_by_id(void *rm, uint32_t id, std::vector<std::string> &out)
    asm("__ZN4OHOS6Global8Resource19ResourceManagerImpl18GetStringArrayByIdEjRNSt3__16vectorINS3_12basic_stringIcNS3_11char_traitsIcEENS3_9allocatorIcEEEENS8_ISA_EEEE");
int ohos_res_get_strarray_by_name(void *rm, const char *name, std::vector<std::string> &out)
    asm("__ZN4OHOS6Global8Resource19ResourceManagerImpl20GetStringArrayByNameEPKcRNSt3__16vectorINS5_12basic_stringIcNS5_11char_traitsIcEENS5_9allocatorIcEEEENSA_ISC_EEEE");
int ohos_res_get_plural_by_id(void *rm, uint32_t id, int num, std::string &out)
    asm("__ZN4OHOS6Global8Resource19ResourceManagerImpl19GetPluralStringByIdEjiRNSt3__112basic_stringIcNS3_11char_traitsIcEENS3_9allocatorIcEEEE");
int ohos_res_get_plural_by_name(void *rm, const char *name, int num, std::string &out)
    asm("__ZN4OHOS6Global8Resource19ResourceManagerImpl21GetPluralStringByNameEPKciRNSt3__112basic_stringIcNS5_11char_traitsIcEENS5_9allocatorIcEEEE");
int ohos_res_get_media_by_id(void *rm, uint32_t id, std::string &out, uint32_t density)
    asm("__ZN4OHOS6Global8Resource19ResourceManagerImpl12GetMediaByIdEjRNSt3__112basic_stringIcNS3_11char_traitsIcEENS3_9allocatorIcEEEEj");
int ohos_res_get_media_by_name(void *rm, const char *name, std::string &out, uint32_t density)
    asm("__ZN4OHOS6Global8Resource19ResourceManagerImpl14GetMediaByNameEPKcRNSt3__112basic_stringIcNS5_11char_traitsIcEENS5_9allocatorIcEEEEj");
int ohos_res_get_media_data_by_id(void *rm, uint32_t id, size_t &len, std::unique_ptr<uint8_t[]> &out, uint32_t density)
    asm("__ZN4OHOS6Global8Resource19ResourceManagerImpl16GetMediaDataByIdEjRmRNSt3__110unique_ptrIA_hNS4_14default_deleteIS6_EEEEj");
int ohos_res_get_media_data_by_name(void *rm, const char *name, size_t &len, std::unique_ptr<uint8_t[]> &out, uint32_t density)
    asm("__ZN4OHOS6Global8Resource19ResourceManagerImpl18GetMediaDataByNameEPKcRmRNSt3__110unique_ptrIA_hNS6_14default_deleteIS8_EEEEj");
int ohos_res_get_color_by_id(void *rm, uint32_t id, uint32_t &out)
    asm("__ZN4OHOS6Global8Resource19ResourceManagerImpl12GetColorByIdEjRj");
int ohos_res_get_color_by_name(void *rm, const char *name, uint32_t &out)
    asm("__ZN4OHOS6Global8Resource19ResourceManagerImpl14GetColorByNameEPKcRj");
int ohos_res_get_bool_by_id(void *rm, uint32_t id, bool &out)
    asm("__ZN4OHOS6Global8Resource19ResourceManagerImpl14GetBooleanByIdEjRb");
int ohos_res_get_bool_by_name(void *rm, const char *name, bool &out)
    asm("__ZN4OHOS6Global8Resource19ResourceManagerImpl16GetBooleanByNameEPKcRb");
int ohos_res_get_int_by_id(void *rm, uint32_t id, int &out)
    asm("__ZN4OHOS6Global8Resource19ResourceManagerImpl14GetIntegerByIdEjRi");
int ohos_res_get_int_by_name(void *rm, const char *name, int &out)
    asm("__ZN4OHOS6Global8Resource19ResourceManagerImpl16GetIntegerByNameEPKcRi");
int ohos_res_get_float_by_id(void *rm, uint32_t id, float &out)
    asm("__ZN4OHOS6Global8Resource19ResourceManagerImpl12GetFloatByIdEjRf");
int ohos_res_get_float_by_name(void *rm, const char *name, float &out)
    asm("__ZN4OHOS6Global8Resource19ResourceManagerImpl14GetFloatByNameEPKcRf");
}

// ============================================================================
// 1. 标准 Node-API / OHOS NAPI 动态符号表（直通进程内真 libace_napi.dylib）
// ============================================================================
namespace {

typedef void *napi_env;
typedef void *napi_value;
typedef void *napi_callback_info;
typedef void *napi_ref;
typedef void *napi_deferred;
typedef void *napi_threadsafe_function;
typedef int napi_status;
typedef napi_value (*napi_callback)(napi_env, napi_callback_info);
typedef void (*napi_finalize)(napi_env, void *, void *);
typedef void (*napi_threadsafe_function_call_js)(napi_env, napi_value, void *, void *);

enum {
  napi_ok = 0,
};

enum {
  napi_undefined = 0,
  napi_null = 1,
  napi_boolean = 2,
  napi_number = 3,
  napi_string = 4,
  napi_symbol = 5,
  napi_object = 6,
  napi_function = 7,
  napi_external = 8,
  napi_bigint = 9,
};

enum {
  napi_tsfn_nonblocking = 0,
  napi_tsfn_blocking = 1,
};

enum {
  napi_tsfn_release = 0,
  napi_tsfn_abort = 1,
};

struct napi_property_descriptor {
  const char *utf8name;
  napi_value name;
  napi_callback method;
  napi_callback getter;
  napi_callback setter;
  napi_value value;
  uint32_t attributes;
  void *data;
};

struct NapiHostApi {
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
  napi_status (*create_array_with_length)(napi_env, size_t, napi_value *) = nullptr;
  napi_status (*set_named_property)(napi_env, napi_value, const char *, napi_value) = nullptr;
  napi_status (*get_named_property)(napi_env, napi_value, const char *, napi_value *) = nullptr;
  napi_status (*get_property_names)(napi_env, napi_value, napi_value *) = nullptr;
  napi_status (*get_array_length)(napi_env, napi_value, uint32_t *) = nullptr;
  napi_status (*get_element)(napi_env, napi_value, uint32_t, napi_value *) = nullptr;
  napi_status (*set_element)(napi_env, napi_value, uint32_t, napi_value) = nullptr;
  napi_status (*get_property)(napi_env, napi_value, napi_value, napi_value *) = nullptr;
  napi_status (*is_arraybuffer)(napi_env, napi_value, bool *) = nullptr;
  napi_status (*get_arraybuffer_info)(napi_env, napi_value, void **, size_t *) = nullptr;
  napi_status (*create_arraybuffer)(napi_env, size_t, void **, napi_value *) = nullptr;
  napi_status (*is_typedarray)(napi_env, napi_value, bool *) = nullptr;
  napi_status (*get_typedarray_info)(napi_env, napi_value, int *, size_t *, void **, napi_value *, size_t *) = nullptr;
  napi_status (*create_reference)(napi_env, napi_value, uint32_t, napi_ref *) = nullptr;
  napi_status (*delete_reference)(napi_env, napi_ref) = nullptr;
  napi_status (*get_reference_value)(napi_env, napi_ref, napi_value *) = nullptr;
  napi_status (*call_function)(napi_env, napi_value, napi_value, size_t, const napi_value *, napi_value *) = nullptr;
  napi_status (*create_promise)(napi_env, napi_deferred *, napi_value *) = nullptr;
  napi_status (*resolve_deferred)(napi_env, napi_deferred, napi_value) = nullptr;
  napi_status (*reject_deferred)(napi_env, napi_deferred, napi_value) = nullptr;
  napi_status (*create_threadsafe_function)(napi_env, napi_value, napi_value, napi_value, size_t, size_t, void *,
                                            napi_finalize, void *, napi_threadsafe_function_call_js,
                                            napi_threadsafe_function *) = nullptr;
  napi_status (*call_threadsafe_function)(napi_threadsafe_function, void *, int) = nullptr;
  napi_status (*release_threadsafe_function)(napi_threadsafe_function, int) = nullptr;
};

static NapiHostApi g_napi;

template <typename T>
static bool load_sym(T &out, const char *name) {
  out = reinterpret_cast<T>(dlsym(RTLD_DEFAULT, name));
  return out != nullptr;
}

static bool ensure_napi_api() {
  if (g_napi.ready) return true;
  bool ok = true;
  ok &= load_sym(g_napi.module_register, "napi_module_register");
  ok &= load_sym(g_napi.define_properties, "napi_define_properties");
  ok &= load_sym(g_napi.get_cb_info, "napi_get_cb_info");
  ok &= load_sym(g_napi.typeof_fn, "napi_typeof");
  ok &= load_sym(g_napi.get_undefined, "napi_get_undefined");
  ok &= load_sym(g_napi.get_null, "napi_get_null");
  ok &= load_sym(g_napi.get_boolean, "napi_get_boolean");
  ok &= load_sym(g_napi.get_value_bool, "napi_get_value_bool");
  ok &= load_sym(g_napi.get_value_int32, "napi_get_value_int32");
  ok &= load_sym(g_napi.get_value_double, "napi_get_value_double");
  ok &= load_sym(g_napi.get_value_string_utf8, "napi_get_value_string_utf8");
  ok &= load_sym(g_napi.create_string_utf8, "napi_create_string_utf8");
  ok &= load_sym(g_napi.create_int32, "napi_create_int32");
  ok &= load_sym(g_napi.create_double, "napi_create_double");
  ok &= load_sym(g_napi.create_object, "napi_create_object");
  ok &= load_sym(g_napi.create_array_with_length, "napi_create_array_with_length");
  ok &= load_sym(g_napi.set_named_property, "napi_set_named_property");
  ok &= load_sym(g_napi.get_named_property, "napi_get_named_property");
  ok &= load_sym(g_napi.get_property_names, "napi_get_property_names");
  ok &= load_sym(g_napi.get_array_length, "napi_get_array_length");
  ok &= load_sym(g_napi.get_element, "napi_get_element");
  ok &= load_sym(g_napi.set_element, "napi_set_element");
  ok &= load_sym(g_napi.get_property, "napi_get_property");
  ok &= load_sym(g_napi.is_arraybuffer, "napi_is_arraybuffer");
  ok &= load_sym(g_napi.get_arraybuffer_info, "napi_get_arraybuffer_info");
  ok &= load_sym(g_napi.create_arraybuffer, "napi_create_arraybuffer");
  ok &= load_sym(g_napi.is_typedarray, "napi_is_typedarray");
  ok &= load_sym(g_napi.get_typedarray_info, "napi_get_typedarray_info");
  ok &= load_sym(g_napi.create_reference, "napi_create_reference");
  ok &= load_sym(g_napi.delete_reference, "napi_delete_reference");
  ok &= load_sym(g_napi.get_reference_value, "napi_get_reference_value");
  ok &= load_sym(g_napi.call_function, "napi_call_function");
  ok &= load_sym(g_napi.create_promise, "napi_create_promise");
  ok &= load_sym(g_napi.resolve_deferred, "napi_resolve_deferred");
  ok &= load_sym(g_napi.reject_deferred, "napi_reject_deferred");
  ok &= load_sym(g_napi.create_threadsafe_function, "napi_create_threadsafe_function");
  ok &= load_sym(g_napi.call_threadsafe_function, "napi_call_threadsafe_function");
  ok &= load_sym(g_napi.release_threadsafe_function, "napi_release_threadsafe_function");
  g_napi.ready = ok;
  return ok;
}

static bool js_to_string(napi_env env, napi_value val, std::string &out) {
  if (!val) return false;
  int t = napi_undefined;
  if (g_napi.typeof_fn(env, val, &t) != napi_ok || t != napi_string) return false;
  size_t len = 0;
  if (g_napi.get_value_string_utf8(env, val, nullptr, 0, &len) != napi_ok) return false;
  out.resize(len);
  size_t copied = 0;
  if (len > 0) {
    if (g_napi.get_value_string_utf8(env, val, &out[0], len + 1, &copied) != napi_ok) return false;
    out.resize(copied);
  }
  return true;
}

static napi_value make_js_string(napi_env env, const std::string &s) {
  napi_value v = nullptr;
  g_napi.create_string_utf8(env, s.data(), s.size(), &v);
  return v;
}

static napi_value make_js_error_obj(napi_env env, int32_t code, const std::string &msg) {
  napi_value obj = nullptr;
  g_napi.create_object(env, &obj);
  napi_value v_code = nullptr;
  g_napi.create_int32(env, code, &v_code);
  g_napi.set_named_property(env, obj, "code", v_code);
  g_napi.set_named_property(env, obj, "message", make_js_string(env, msg));
  return obj;
}

static bool extract_body_bytes(napi_env env, napi_value val, std::string &out) {
  if (!val) return false;
  int t = napi_undefined;
  if (g_napi.typeof_fn(env, val, &t) != napi_ok) return false;
  if (t == napi_undefined || t == napi_null) return false;
  if (t == napi_string) {
    return js_to_string(env, val, out);
  }
  bool is_ab = false;
  if (g_napi.is_arraybuffer(env, val, &is_ab) == napi_ok && is_ab) {
    void *data = nullptr;
    size_t len = 0;
    if (g_napi.get_arraybuffer_info(env, val, &data, &len) == napi_ok) {
      if (data && len > 0) out.assign(static_cast<const char *>(data), len);
      else out.clear();
      return true;
    }
    return false;
  }
  bool is_ta = false;
  if (g_napi.is_typedarray(env, val, &is_ta) == napi_ok && is_ta) {
    int ta_type = 0;
    size_t elem_len = 0;
    void *data = nullptr;
    napi_value ab = nullptr;
    size_t byte_off = 0;
    if (g_napi.get_typedarray_info(env, val, &ta_type, &elem_len, &data, &ab, &byte_off) == napi_ok) {
      size_t elem_sz = 1;
      switch (ta_type) {
        case 0: case 1: case 2: elem_sz = 1; break;  // int8/uint8/uint8clamped
        case 3: case 4: elem_sz = 2; break;          // int16/uint16
        case 5: case 6: case 7: elem_sz = 4; break;  // int32/uint32/float32
        case 8: case 9: case 10: elem_sz = 8; break; // float64/bigint64/biguint64
        default: elem_sz = 1; break;
      }
      size_t total = elem_len * elem_sz;
      if (data && total > 0) out.assign(static_cast<const char *>(data), total);
      else out.clear();
      return true;
    }
  }
  return false;
}

static bool get_opt_prop(napi_env env, napi_value obj, const char *key, napi_value &out) {
  out = nullptr;
  if (g_napi.get_named_property(env, obj, key, &out) != napi_ok || !out) return false;
  int t = napi_undefined;
  if (g_napi.typeof_fn(env, out, &t) != napi_ok) return false;
  return (t != napi_undefined && t != napi_null);
}

static std::string to_lower_ascii(const std::string &s) {
  std::string out = s;
  for (char &c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

static int32_t map_nsurl_error_to_ohos(NSError *err, bool too_many_redirects) {
  if (too_many_redirects) return 2300047;
  if (!err) return 2300999;
  if (![err.domain isEqualToString:NSURLErrorDomain]) return 2300999;
  switch (err.code) {
    case NSURLErrorBadURL:
    case NSURLErrorUnsupportedURL:
      return 2300003;
    case NSURLErrorCannotFindHost:
    case NSURLErrorDNSLookupFailed:
      return 2300006;
    case NSURLErrorCannotConnectToHost:
    case NSURLErrorNetworkConnectionLost:
    case NSURLErrorNotConnectedToInternet:
    case NSURLErrorDataNotAllowed:
      return 2300007;
    case NSURLErrorTimedOut:
      return 2300028;
    case NSURLErrorHTTPTooManyRedirects:
    case NSURLErrorRedirectToNonExistentLocation:
      return 2300047;
    case NSURLErrorSecureConnectionFailed:
    case NSURLErrorServerCertificateHasBadDate:
    case NSURLErrorServerCertificateUntrusted:
    case NSURLErrorServerCertificateHasUnknownRoot:
    case NSURLErrorServerCertificateNotYetValid:
    case NSURLErrorClientCertificateRejected:
    case NSURLErrorClientCertificateRequired:
      return 2300060;
    case NSURLErrorCancelled:
      return 2300042;
    default:
      return 2300999;
  }
}

static double date_diff_ms(NSDate *start, NSDate *end) {
  if (!start || !end) return 0.0;
  double d = [end timeIntervalSinceDate:start] * 1000.0;
  return d >= 0.0 ? d : 0.0;
}

}  // namespace

// ============================================================================
// 2. NSURLSession 单次请求 Delegate（重定向 / SSL / 精确 Timing）
// ============================================================================
struct HttpTiming {
  double dns_ms = 0.0;
  double connect_ms = 0.0;
  double tls_ms = 0.0;
  double first_byte_ms = 0.0;
  double total_ms = 0.0;
};

struct HttpRequestResult {
  bool ok = false;
  int32_t err_code = 0;
  std::string err_msg;
  int32_t status_code = 0;
  std::vector<std::pair<std::string, std::string>> headers;
  std::vector<std::string> set_cookies;
  std::string body;
  std::string effective_url;
  HttpTiming timing;

  // JS 回调或 Promise 上下文
  napi_ref cb_ref = nullptr;
  napi_deferred deferred = nullptr;
};

@interface HapsimNetTaskState : NSObject
@property (nonatomic, assign) BOOL followRedirects;
@property (nonatomic, assign) NSInteger maxRedirects;
@property (nonatomic, assign) NSInteger redirectCount;
@property (nonatomic, assign) BOOL tooManyRedirects;
@property (nonatomic, assign) HttpTiming timing;
@end

@implementation HapsimNetTaskState
@end

@interface HapsimNetSharedDelegate : NSObject <NSURLSessionTaskDelegate> {
  pthread_mutex_t _mu;
  NSMutableDictionary<NSNumber *, HapsimNetTaskState *> *_states;
}
@property (nonatomic, assign) BOOL insecureSkipVerify;
- (void)registerState:(HapsimNetTaskState *)state forTaskId:(NSUInteger)taskId;
- (HapsimNetTaskState *)stateForTaskId:(NSUInteger)taskId;
- (HapsimNetTaskState *)takeStateForTaskId:(NSUInteger)taskId;
@end

@implementation HapsimNetSharedDelegate

- (instancetype)init {
  self = [super init];
  if (self) {
    pthread_mutex_init(&_mu, nullptr);
    _states = [[NSMutableDictionary alloc] init];
  }
  return self;
}

- (void)dealloc {
  pthread_mutex_destroy(&_mu);
}

- (void)registerState:(HapsimNetTaskState *)state forTaskId:(NSUInteger)taskId {
  if (!state) return;
  pthread_mutex_lock(&_mu);
  _states[@(taskId)] = state;
  pthread_mutex_unlock(&_mu);
}

- (HapsimNetTaskState *)stateForTaskId:(NSUInteger)taskId {
  pthread_mutex_lock(&_mu);
  HapsimNetTaskState *st = _states[@(taskId)];
  pthread_mutex_unlock(&_mu);
  return st;
}

- (HapsimNetTaskState *)takeStateForTaskId:(NSUInteger)taskId {
  pthread_mutex_lock(&_mu);
  NSNumber *key = @(taskId);
  HapsimNetTaskState *st = _states[key];
  if (st) [_states removeObjectForKey:key];
  pthread_mutex_unlock(&_mu);
  return st;
}

- (void)URLSession:(NSURLSession *)session
                          task:(NSURLSessionTask *)task
    willPerformHTTPRedirection:(NSHTTPURLResponse *)response
                    newRequest:(NSURLRequest *)request
             completionHandler:(void (^)(NSURLRequest *_Nullable))completionHandler {
  (void)session;
  (void)response;
  HapsimNetTaskState *st = [self stateForTaskId:task.taskIdentifier];
  if (!st || !st.followRedirects) {
    completionHandler(nil);
    return;
  }
  if (st.redirectCount >= st.maxRedirects) {
    st.tooManyRedirects = YES;
    completionHandler(nil);
    return;
  }
  st.redirectCount += 1;
  completionHandler(request);
}

- (void)URLSession:(NSURLSession *)session
          didReceiveChallenge:(NSURLAuthenticationChallenge *)challenge
            completionHandler:(void (^)(NSURLSessionAuthChallengeDisposition, NSURLCredential *_Nullable))completionHandler {
  (void)session;
  if (self.insecureSkipVerify &&
      [challenge.protectionSpace.authenticationMethod isEqualToString:NSURLAuthenticationMethodServerTrust] &&
      challenge.protectionSpace.serverTrust != nullptr) {
    NSURLCredential *cred = [NSURLCredential credentialForTrust:challenge.protectionSpace.serverTrust];
    completionHandler(NSURLSessionAuthChallengeUseCredential, cred);
    return;
  }
  completionHandler(NSURLSessionAuthChallengePerformDefaultHandling, nil);
}

- (void)URLSession:(NSURLSession *)session
                      task:(NSURLSessionTask *)task
    didFinishCollectingMetrics:(NSURLSessionTaskMetrics *)metrics {
  (void)session;
  HapsimNetTaskState *st = [self stateForTaskId:task.taskIdentifier];
  if (!st) return;
  HttpTiming t;
  t.total_ms = metrics.taskInterval.duration * 1000.0;
  NSURLSessionTaskTransactionMetrics *tx = metrics.transactionMetrics.lastObject;
  if (tx) {
    t.dns_ms = date_diff_ms(tx.domainLookupStartDate, tx.domainLookupEndDate);
    t.connect_ms = date_diff_ms(tx.connectStartDate, tx.connectEndDate);
    t.tls_ms = date_diff_ms(tx.secureConnectionStartDate, tx.secureConnectionEndDate);
    t.first_byte_ms = date_diff_ms(tx.requestStartDate, tx.responseStartDate);
  }
  st.timing = t;
}

@end

static void get_shared_http_session(bool insecure,
                                    NSURLSession *__strong *out_session,
                                    HapsimNetSharedDelegate *__strong *out_delegate) {
  static dispatch_once_t onceToken;
  static NSURLSession *s_strict_session = nil;
  static HapsimNetSharedDelegate *s_strict_delegate = nil;
  static NSURLSession *s_insecure_session = nil;
  static HapsimNetSharedDelegate *s_insecure_delegate = nil;
  dispatch_once(&onceToken, ^{
    NSOperationQueue *opQueue = [[NSOperationQueue alloc] init];
    opQueue.maxConcurrentOperationCount = 4;
    opQueue.name = @"hapsim.net.session";

    auto make_cfg = []() -> NSURLSessionConfiguration * {
      NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
      cfg.HTTPShouldSetCookies = NO;
      cfg.HTTPCookieAcceptPolicy = NSHTTPCookieAcceptPolicyNever;
      cfg.URLCache = nil;
      cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
      cfg.HTTPMaximumConnectionsPerHost = 12;
      cfg.timeoutIntervalForRequest = 30.0;
      cfg.timeoutIntervalForResource = 120.0;
      return cfg;
    };

    s_strict_delegate = [[HapsimNetSharedDelegate alloc] init];
    s_strict_delegate.insecureSkipVerify = NO;
    s_strict_session = [NSURLSession sessionWithConfiguration:make_cfg()
                                                     delegate:s_strict_delegate
                                                delegateQueue:opQueue];

    s_insecure_delegate = [[HapsimNetSharedDelegate alloc] init];
    s_insecure_delegate.insecureSkipVerify = YES;
    s_insecure_session = [NSURLSession sessionWithConfiguration:make_cfg()
                                                       delegate:s_insecure_delegate
                                                  delegateQueue:opQueue];
  });
  if (insecure) {
    *out_session = s_insecure_session;
    *out_delegate = s_insecure_delegate;
  } else {
    *out_session = s_strict_session;
    *out_delegate = s_strict_delegate;
  }
}

// ============================================================================
// 3. `hapsim_net` NAPI 方法实现
// ============================================================================
namespace {

static void http_deliver_on_js_thread(napi_env env, napi_value /*js_cb*/, void * /*ctx*/, void *data) {
  HttpRequestResult *res = static_cast<HttpRequestResult *>(data);
  if (!res) return;

  if (!env) {
    delete res;
    return;
  }

  napi_value undef = nullptr;
  napi_value null_val = nullptr;
  g_napi.get_undefined(env, &undef);
  g_napi.get_null(env, &null_val);

  napi_value err_val = null_val;
  napi_value resp_val = undef;

  if (!res->ok) {
    err_val = make_js_error_obj(env, res->err_code, res->err_msg);
  } else {
    g_napi.create_object(env, &resp_val);

    napi_value v_status = nullptr;
    g_napi.create_int32(env, res->status_code, &v_status);
    g_napi.set_named_property(env, resp_val, "statusCode", v_status);

    // headers (lowercase key -> value)
    napi_value v_headers = nullptr;
    g_napi.create_object(env, &v_headers);
    for (const auto &kv : res->headers) {
      g_napi.set_named_property(env, v_headers, kv.first.c_str(), make_js_string(env, kv.second));
    }
    g_napi.set_named_property(env, resp_val, "headers", v_headers);

    // setCookies: string[]
    napi_value v_cookies = nullptr;
    g_napi.create_array_with_length(env, res->set_cookies.size(), &v_cookies);
    for (size_t i = 0; i < res->set_cookies.size(); i++) {
      g_napi.set_element(env, v_cookies, static_cast<uint32_t>(i), make_js_string(env, res->set_cookies[i]));
    }
    g_napi.set_named_property(env, resp_val, "setCookies", v_cookies);

    // body: ArrayBuffer
    void *ab_ptr = nullptr;
    napi_value v_body = nullptr;
    if (g_napi.create_arraybuffer(env, res->body.size(), &ab_ptr, &v_body) == napi_ok) {
      if (ab_ptr && !res->body.empty()) {
        memcpy(ab_ptr, res->body.data(), res->body.size());
      }
      g_napi.set_named_property(env, resp_val, "body", v_body);
    }

    g_napi.set_named_property(env, resp_val, "effectiveUrl", make_js_string(env, res->effective_url));

    napi_value v_timing = nullptr;
    g_napi.create_object(env, &v_timing);
    auto set_num = [&](const char *k, double d) {
      napi_value nv = nullptr;
      g_napi.create_double(env, d, &nv);
      g_napi.set_named_property(env, v_timing, k, nv);
    };
    set_num("dnsMs", res->timing.dns_ms);
    set_num("connectMs", res->timing.connect_ms);
    set_num("tlsMs", res->timing.tls_ms);
    set_num("firstByteMs", res->timing.first_byte_ms);
    set_num("totalMs", res->timing.total_ms);
    g_napi.set_named_property(env, resp_val, "timing", v_timing);
  }

  if (res->cb_ref) {
    napi_value cb_fn = nullptr;
    if (g_napi.get_reference_value(env, res->cb_ref, &cb_fn) == napi_ok && cb_fn) {
      napi_value args[2] = {err_val, resp_val};
      napi_value ignored = nullptr;
      g_napi.call_function(env, undef, cb_fn, 2, args, &ignored);
    }
    g_napi.delete_reference(env, res->cb_ref);
  } else if (res->deferred) {
    if (res->ok) {
      g_napi.resolve_deferred(env, res->deferred, resp_val);
    } else {
      g_napi.reject_deferred(env, res->deferred, err_val);
    }
  }

  delete res;
}

static napi_value napi_net_request(napi_env env, napi_callback_info info) {
  napi_value undef = nullptr;
  g_napi.get_undefined(env, &undef);

  size_t argc = 2;
  napi_value argv[2] = {nullptr, nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1) {
    return undef;
  }

  // 解析回调或创建 Promise
  napi_ref cb_ref = nullptr;
  napi_deferred deferred = nullptr;
  napi_value promise_out = undef;

  if (argc >= 2 && argv[1]) {
    int t = napi_undefined;
    if (g_napi.typeof_fn(env, argv[1], &t) == napi_ok && t == napi_function) {
      g_napi.create_reference(env, argv[1], 1, &cb_ref);
    }
  }
  if (!cb_ref) {
    if (g_napi.create_promise(env, &deferred, &promise_out) != napi_ok) {
      return undef;
    }
  }

  auto fail_immediately = [&](int32_t code, const std::string &msg) -> napi_value {
    napi_value err = make_js_error_obj(env, code, msg);
    if (cb_ref) {
      napi_value cb_fn = nullptr;
      if (g_napi.get_reference_value(env, cb_ref, &cb_fn) == napi_ok && cb_fn) {
        napi_value args[2] = {err, undef};
        napi_value ignored = nullptr;
        g_napi.call_function(env, undef, cb_fn, 2, args, &ignored);
      }
      g_napi.delete_reference(env, cb_ref);
      return undef;
    }
    if (deferred) g_napi.reject_deferred(env, deferred, err);
    return promise_out;
  };

  // 解析 opts
  std::string url_str;
  std::string method_str = "GET";
  std::vector<std::pair<std::string, std::string>> req_headers;
  std::string req_body;
  bool has_body = false;
  double timeout_ms = 30000.0;
  bool follow_redirects = true;
  int32_t max_redirects = 10;
  bool insecure_skip_verify = false;

  int opt_type = napi_undefined;
  g_napi.typeof_fn(env, argv[0], &opt_type);
  if (opt_type == napi_string) {
    js_to_string(env, argv[0], url_str);
  } else if (opt_type == napi_object) {
    napi_value v = nullptr;
    if (get_opt_prop(env, argv[0], "url", v)) js_to_string(env, v, url_str);
    if (get_opt_prop(env, argv[0], "method", v)) {
      std::string m;
      if (js_to_string(env, v, m) && !m.empty()) {
        for (char &c : m) {
          if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        }
        method_str = m;
      }
    }
    if (get_opt_prop(env, argv[0], "timeoutMs", v)) {
      double d = 0.0;
      if (g_napi.get_value_double(env, v, &d) == napi_ok && d > 0.0) timeout_ms = d;
    } else if (get_opt_prop(env, argv[0], "connectTimeoutMs", v)) {
      double d = 0.0;
      if (g_napi.get_value_double(env, v, &d) == napi_ok && d > 0.0) timeout_ms = d;
    }
    if (get_opt_prop(env, argv[0], "followRedirects", v)) {
      bool b = true;
      if (g_napi.get_value_bool(env, v, &b) == napi_ok) follow_redirects = b;
    }
    if (get_opt_prop(env, argv[0], "maxRedirects", v)) {
      int32_t mr = 10;
      if (g_napi.get_value_int32(env, v, &mr) == napi_ok && mr >= 0) max_redirects = mr;
    }
    if (get_opt_prop(env, argv[0], "insecureSkipVerify", v)) {
      bool b = false;
      if (g_napi.get_value_bool(env, v, &b) == napi_ok) insecure_skip_verify = b;
    }
    if (get_opt_prop(env, argv[0], "headers", v)) {
      int ht = napi_undefined;
      if (g_napi.typeof_fn(env, v, &ht) == napi_ok && ht == napi_object) {
        napi_value keys = nullptr;
        uint32_t klen = 0;
        if (g_napi.get_property_names(env, v, &keys) == napi_ok &&
            g_napi.get_array_length(env, keys, &klen) == napi_ok) {
          for (uint32_t i = 0; i < klen; i++) {
            napi_value k = nullptr;
            napi_value hv = nullptr;
            if (g_napi.get_element(env, keys, i, &k) != napi_ok || !k) continue;
            if (g_napi.get_property(env, v, k, &hv) != napi_ok || !hv) continue;
            std::string ks, vs;
            if (!js_to_string(env, k, ks) || ks.empty()) continue;
            int hvt = napi_undefined;
            g_napi.typeof_fn(env, hv, &hvt);
            if (hvt == napi_string) {
              js_to_string(env, hv, vs);
            } else if (hvt == napi_number) {
              double num = 0.0;
              if (g_napi.get_value_double(env, hv, &num) == napi_ok) {
                char buf[64];
                snprintf(buf, sizeof(buf), "%.15g", num);
                vs = buf;
              }
            } else if (hvt == napi_boolean) {
              bool b = false;
              if (g_napi.get_value_bool(env, hv, &b) == napi_ok) vs = b ? "true" : "false";
            } else {
              continue;
            }
            req_headers.emplace_back(ks, vs);
          }
        }
      }
    }
    if (get_opt_prop(env, argv[0], "body", v)) {
      has_body = extract_body_bytes(env, v, req_body);
    }
  }

  if (url_str.empty()) {
    return fail_immediately(2300003, "Empty request URL");
  }

  @autoreleasepool {
    NSString *nsUrlStr = [[NSString alloc] initWithBytes:url_str.data()
                                                  length:url_str.size()
                                                encoding:NSUTF8StringEncoding];
    NSURL *nsUrl = nsUrlStr ? [NSURL URLWithString:nsUrlStr] : nil;
    if (!nsUrl || !nsUrl.scheme) {
      return fail_immediately(2300003, "Invalid URL: " + url_str);
    }

    napi_threadsafe_function tsfn = nullptr;
    napi_value res_name = make_js_string(env, "hapsim_net.request");
    if (g_napi.create_threadsafe_function(env, nullptr, nullptr, res_name, 0, 1, nullptr, nullptr, nullptr,
                                          http_deliver_on_js_thread, &tsfn) != napi_ok ||
        !tsfn) {
      return fail_immediately(2300999, "Failed to create napi_threadsafe_function");
    }

    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:nsUrl];
    req.HTTPMethod = [[NSString alloc] initWithBytes:method_str.data()
                                              length:method_str.size()
                                            encoding:NSUTF8StringEncoding];
    req.timeoutInterval = timeout_ms / 1000.0;
    req.cachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
    req.HTTPShouldHandleCookies = NO;

    for (const auto &kv : req_headers) {
      NSString *hk = [[NSString alloc] initWithBytes:kv.first.data()
                                              length:kv.first.size()
                                            encoding:NSUTF8StringEncoding];
      NSString *hv = [[NSString alloc] initWithBytes:kv.second.data()
                                              length:kv.second.size()
                                            encoding:NSUTF8StringEncoding];
      if (hk && hv) {
        [req setValue:hv forHTTPHeaderField:hk];
      }
    }
    if (has_body && !req_body.empty()) {
      req.HTTPBody = [NSData dataWithBytes:req_body.data() length:req_body.size()];
    }

    NSURLSession *session = nil;
    HapsimNetSharedDelegate *delegate = nil;
    get_shared_http_session(insecure_skip_verify, &session, &delegate);

    HapsimNetTaskState *taskState = [[HapsimNetTaskState alloc] init];
    taskState.followRedirects = follow_redirects ? YES : NO;
    taskState.maxRedirects = max_redirects;

    auto *result_ptr = new HttpRequestResult();
    result_ptr->cb_ref = cb_ref;
    result_ptr->deferred = deferred;
    result_ptr->effective_url = url_str;

    __block NSUInteger capturedTaskId = 0;
    NSURLSessionDataTask *task = [session
        dataTaskWithRequest:req
          completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
            @autoreleasepool {
              HapsimNetTaskState *st = [delegate takeStateForTaskId:capturedTaskId];
              if (!st) st = taskState;
              result_ptr->timing = st.timing;
              if (error || st.tooManyRedirects) {
                result_ptr->ok = false;
                result_ptr->err_code = map_nsurl_error_to_ohos(error, st.tooManyRedirects);
                if (st.tooManyRedirects) {
                  result_ptr->err_msg = "Maximum number of redirects exceeded";
                } else if (error && error.localizedDescription) {
                  result_ptr->err_msg = [error.localizedDescription UTF8String];
                } else {
                  result_ptr->err_msg = "HTTP request failed";
                }
              } else if ([response isKindOfClass:[NSHTTPURLResponse class]]) {
                NSHTTPURLResponse *httpResp = (NSHTTPURLResponse *)response;
                result_ptr->ok = true;
                result_ptr->status_code = static_cast<int32_t>(httpResp.statusCode);
                if (httpResp.URL && httpResp.URL.absoluteString) {
                  result_ptr->effective_url = [httpResp.URL.absoluteString UTF8String];
                }
                NSDictionary *allHdrs = httpResp.allHeaderFields;
                for (id key in allHdrs) {
                  if (![key isKindOfClass:[NSString class]]) continue;
                  id val = allHdrs[key];
                  NSString *valStr = [val isKindOfClass:[NSString class]] ? (NSString *)val : [val description];
                  if (!valStr) continue;
                  std::string lk = to_lower_ascii([(NSString *)key UTF8String]);
                  result_ptr->headers.emplace_back(lk, [valStr UTF8String]);
                }
                // 完整解析多条 Set-Cookie（正确处理 Expires 中的逗号）
                if (httpResp.URL && allHdrs.count > 0) {
                  NSArray<NSHTTPCookie *> *cookies = [NSHTTPCookie cookiesWithResponseHeaderFields:allHdrs
                                                                                            forURL:httpResp.URL];
                  for (NSHTTPCookie *ck in cookies) {
                    NSMutableString *line = [NSMutableString stringWithFormat:@"%@=%@", ck.name, ck.value];
                    if (ck.path.length > 0) [line appendFormat:@"; Path=%@", ck.path];
                    if (ck.domain.length > 0) [line appendFormat:@"; Domain=%@", ck.domain];
                    if (ck.isSecure) [line appendString:@"; Secure"];
                    if (ck.isHTTPOnly) [line appendString:@"; HttpOnly"];
                    result_ptr->set_cookies.emplace_back([line UTF8String]);
                  }
                }
                if (data && data.length > 0) {
                  result_ptr->body.assign(static_cast<const char *>(data.bytes), data.length);
                }
              } else {
                result_ptr->ok = true;
                result_ptr->status_code = 200;
                if (data && data.length > 0) {
                  result_ptr->body.assign(static_cast<const char *>(data.bytes), data.length);
                }
              }

              g_napi.call_threadsafe_function(tsfn, result_ptr, napi_tsfn_blocking);
              g_napi.release_threadsafe_function(tsfn, napi_tsfn_release);
            }
          }];
    capturedTaskId = task.taskIdentifier;
    [delegate registerState:taskState forTaskId:capturedTaskId];
    [task resume];
  }

  return cb_ref ? undef : promise_out;
}

// ---- resolveHost(hostname, cb?) ----
struct DnsResult {
  bool ok = false;
  int32_t err_code = 0;
  std::string err_msg;
  std::vector<std::string> ips;
  napi_ref cb_ref = nullptr;
  napi_deferred deferred = nullptr;
};

static void dns_deliver_on_js_thread(napi_env env, napi_value /*js_cb*/, void * /*ctx*/, void *data) {
  DnsResult *res = static_cast<DnsResult *>(data);
  if (!res) return;
  if (!env) {
    delete res;
    return;
  }

  napi_value undef = nullptr;
  napi_value null_val = nullptr;
  g_napi.get_undefined(env, &undef);
  g_napi.get_null(env, &null_val);

  napi_value err_val = null_val;
  napi_value out_val = undef;
  if (!res->ok) {
    err_val = make_js_error_obj(env, res->err_code, res->err_msg);
  } else {
    g_napi.create_array_with_length(env, res->ips.size(), &out_val);
    for (size_t i = 0; i < res->ips.size(); i++) {
      g_napi.set_element(env, out_val, static_cast<uint32_t>(i), make_js_string(env, res->ips[i]));
    }
  }

  if (res->cb_ref) {
    napi_value cb_fn = nullptr;
    if (g_napi.get_reference_value(env, res->cb_ref, &cb_fn) == napi_ok && cb_fn) {
      napi_value args[2] = {err_val, out_val};
      napi_value ignored = nullptr;
      g_napi.call_function(env, undef, cb_fn, 2, args, &ignored);
    }
    g_napi.delete_reference(env, res->cb_ref);
  } else if (res->deferred) {
    if (res->ok) g_napi.resolve_deferred(env, res->deferred, out_val);
    else g_napi.reject_deferred(env, res->deferred, err_val);
  }
  delete res;
}

static napi_value napi_net_resolve_host(napi_env env, napi_callback_info info) {
  napi_value undef = nullptr;
  g_napi.get_undefined(env, &undef);

  size_t argc = 2;
  napi_value argv[2] = {nullptr, nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1) {
    return undef;
  }

  std::string host;
  js_to_string(env, argv[0], host);

  napi_ref cb_ref = nullptr;
  napi_deferred deferred = nullptr;
  napi_value promise_out = undef;
  if (argc >= 2 && argv[1]) {
    int t = napi_undefined;
    if (g_napi.typeof_fn(env, argv[1], &t) == napi_ok && t == napi_function) {
      g_napi.create_reference(env, argv[1], 1, &cb_ref);
    }
  }
  if (!cb_ref) {
    if (g_napi.create_promise(env, &deferred, &promise_out) != napi_ok) return undef;
  }

  napi_threadsafe_function tsfn = nullptr;
  napi_value res_name = make_js_string(env, "hapsim_net.resolveHost");
  if (g_napi.create_threadsafe_function(env, nullptr, nullptr, res_name, 0, 1, nullptr, nullptr, nullptr,
                                        dns_deliver_on_js_thread, &tsfn) != napi_ok ||
      !tsfn) {
    return cb_ref ? undef : promise_out;
  }

  auto *res = new DnsResult();
  res->cb_ref = cb_ref;
  res->deferred = deferred;

  dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
    if (host.empty()) {
      res->ok = false;
      res->err_code = 2300006;
      res->err_msg = "Empty hostname";
    } else {
      struct addrinfo hints;
      memset(&hints, 0, sizeof(hints));
      hints.ai_family = AF_UNSPEC;
      hints.ai_socktype = SOCK_STREAM;
      struct addrinfo *ai_list = nullptr;
      int rc = getaddrinfo(host.c_str(), nullptr, &hints, &ai_list);
      if (rc != 0 || !ai_list) {
        res->ok = false;
        res->err_code = 2300006;
        res->err_msg = gai_strerror(rc);
      } else {
        res->ok = true;
        for (struct addrinfo *p = ai_list; p != nullptr; p = p->ai_next) {
          char ipbuf[INET6_ADDRSTRLEN] = {0};
          void *addr = nullptr;
          if (p->ai_family == AF_INET) {
            addr = &(reinterpret_cast<struct sockaddr_in *>(p->ai_addr)->sin_addr);
          } else if (p->ai_family == AF_INET6) {
            addr = &(reinterpret_cast<struct sockaddr_in6 *>(p->ai_addr)->sin6_addr);
          }
          if (addr && inet_ntop(p->ai_family, addr, ipbuf, sizeof(ipbuf))) {
            std::string ips(ipbuf);
            bool dup = false;
            for (const auto &x : res->ips) {
              if (x == ips) { dup = true; break; }
            }
            if (!dup) res->ips.push_back(ips);
          }
        }
        freeaddrinfo(ai_list);
      }
    }
    g_napi.call_threadsafe_function(tsfn, res, napi_tsfn_blocking);
    g_napi.release_threadsafe_function(tsfn, napi_tsfn_release);
  });

  return cb_ref ? undef : promise_out;
}

// ---- getNetworkInfo() ----
static napi_value napi_net_get_network_info(napi_env env, napi_callback_info /*info*/) {
  std::string best_ip;
  std::string best_iface = "en0";

  struct ifaddrs *ifaddr = nullptr;
  if (getifaddrs(&ifaddr) == 0 && ifaddr) {
    for (struct ifaddrs *ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
      if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
      if (!(ifa->ifa_flags & IFF_UP) || (ifa->ifa_flags & IFF_LOOPBACK)) continue;
      char ipbuf[INET_ADDRSTRLEN] = {0};
      struct sockaddr_in *sin = reinterpret_cast<struct sockaddr_in *>(ifa->ifa_addr);
      if (!inet_ntop(AF_INET, &sin->sin_addr, ipbuf, sizeof(ipbuf))) continue;
      std::string ip(ipbuf);
      std::string name(ifa->ifa_name ? ifa->ifa_name : "");
      if (best_ip.empty() || name == "en0") {
        best_ip = ip;
        best_iface = name;
        if (name == "en0") break;
      }
    }
    freeifaddrs(ifaddr);
  }
  if (best_ip.empty()) best_ip = "192.168.1.100";

  std::vector<std::string> dns_v4;
  std::vector<std::string> dns_v6;
  FILE *fp = fopen("/etc/resolv.conf", "r");
  if (fp) {
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
      if (strncmp(line, "nameserver", 10) == 0 && (line[10] == ' ' || line[10] == '\t')) {
        char *p = line + 10;
        while (*p == ' ' || *p == '\t') p++;
        char *e = p;
        while (*e && *e != ' ' && *e != '\t' && *e != '\r' && *e != '\n') e++;
        if (e > p) {
          std::string addr(p, static_cast<size_t>(e - p));
          if (addr.find(':') == std::string::npos) dns_v4.push_back(addr);
          else dns_v6.push_back(addr);
        }
      }
    }
    fclose(fp);
  }
  std::vector<std::string> dns_list = dns_v4;
  for (const auto &v6 : dns_v6) dns_list.push_back(v6);
  if (dns_list.empty()) {
    dns_list.push_back("223.5.5.5");
    dns_list.push_back("114.114.114.114");
  }

  napi_value obj = nullptr;
  g_napi.create_object(env, &obj);
  napi_value v_conn = nullptr;
  g_napi.get_boolean(env, true, &v_conn);
  g_napi.set_named_property(env, obj, "connected", v_conn);
  g_napi.set_named_property(env, obj, "ip", make_js_string(env, best_ip));
  g_napi.set_named_property(env, obj, "interfaceName", make_js_string(env, best_iface));

  napi_value v_dns = nullptr;
  g_napi.create_array_with_length(env, dns_list.size(), &v_dns);
  for (size_t i = 0; i < dns_list.size(); i++) {
    g_napi.set_element(env, v_dns, static_cast<uint32_t>(i), make_js_string(env, dns_list[i]));
  }
  g_napi.set_named_property(env, obj, "dns", v_dns);
  return obj;
}

// ============================================================================
// 3.5 原生 TCP / TLS Socket 引擎（Network.framework nw_connection_t，驱动 @ohos.net.socket）
// ============================================================================
struct SocketAddrInfo {
  std::string local_addr = "0.0.0.0";
  int32_t local_port = 0;
  std::string remote_addr;
  int32_t remote_port = 0;
  int32_t family = 1;  // OHOS NetAddress.family: 1=IPv4, 2=IPv6
};

struct SocketEventMsg {
  std::string event;  // "connect" | "message" | "close" | "error"
  std::string data;
  SocketAddrInfo addr;
  int32_t err_code = 0;
  std::string err_msg;
  napi_ref cb_ref = nullptr;  // 若非空，从 tsfn 生命周期读取；空则取 context 中保存的 event_cb_ref
};

struct SocketOpResult {
  bool ok = false;
  int32_t err_code = 0;
  std::string err_msg;
  bool has_addr = false;
  SocketAddrInfo addr;
  napi_ref cb_ref = nullptr;
  napi_deferred deferred = nullptr;
};

struct HapsimSocket {
  int32_t id = 0;
  bool is_tls = false;
  pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  bool is_bound = true;
  bool is_connected = false;
  bool is_closed = false;
  bool connect_settled = false;
  bool close_emitted = false;
  bool recv_started = false;
  SocketAddrInfo addr;

  nw_connection_t conn = nil;
  dispatch_queue_t queue = nil;

  // 持久事件回调（on('connect'|'message'|'close'|'error')）
  napi_threadsafe_function event_tsfn = nullptr;
  napi_ref event_cb_ref = nullptr;

  // 待决 connect 完成回调/Promise
  napi_threadsafe_function connect_tsfn = nullptr;
  napi_ref connect_cb_ref = nullptr;
  napi_deferred connect_deferred = nullptr;

  ~HapsimSocket() {
    pthread_mutex_destroy(&mu);
  }
};

static pthread_mutex_t g_sock_mu = PTHREAD_MUTEX_INITIALIZER;
static std::unordered_map<int32_t, std::shared_ptr<HapsimSocket>> g_sockets;
static std::atomic<int32_t> g_next_sock_id{1};

static napi_value make_addr_info_obj(napi_env env, const SocketAddrInfo &a) {
  napi_value obj = nullptr;
  g_napi.create_object(env, &obj);
  g_napi.set_named_property(env, obj, "localAddress", make_js_string(env, a.local_addr));
  napi_value v_lp = nullptr, v_rp = nullptr, v_fam = nullptr;
  g_napi.create_int32(env, a.local_port, &v_lp);
  g_napi.create_int32(env, a.remote_port, &v_rp);
  g_napi.create_int32(env, a.family, &v_fam);
  g_napi.set_named_property(env, obj, "localPort", v_lp);
  g_napi.set_named_property(env, obj, "remoteAddress", make_js_string(env, a.remote_addr));
  g_napi.set_named_property(env, obj, "remotePort", v_rp);
  g_napi.set_named_property(env, obj, "family", v_fam);
  return obj;
}

static bool is_ip_literal(const std::string &host) {
  struct in_addr v4;
  struct in6_addr v6;
  return inet_pton(AF_INET, host.c_str(), &v4) == 1 ||
         inet_pton(AF_INET6, host.c_str(), &v6) == 1;
}

static void extract_endpoint_addr(nw_endpoint_t ep, std::string &out_ip, int32_t &out_port, int32_t &out_family) {
  if (!ep) return;
  nw_endpoint_type_t et = nw_endpoint_get_type(ep);
  if (et == nw_endpoint_type_address) {
    const struct sockaddr *sa = nw_endpoint_get_address(ep);
    if (sa) {
      char buf[INET6_ADDRSTRLEN] = {0};
      if (sa->sa_family == AF_INET) {
        const auto *s4 = reinterpret_cast<const struct sockaddr_in *>(sa);
        if (inet_ntop(AF_INET, &s4->sin_addr, buf, sizeof(buf))) out_ip = buf;
        out_port = ntohs(s4->sin_port);
        out_family = 1;
        return;
      } else if (sa->sa_family == AF_INET6) {
        const auto *s6 = reinterpret_cast<const struct sockaddr_in6 *>(sa);
        if (inet_ntop(AF_INET6, &s6->sin6_addr, buf, sizeof(buf))) out_ip = buf;
        out_port = ntohs(s6->sin6_port);
        out_family = 2;
        return;
      }
    }
  }
  const char *h = nw_endpoint_get_hostname(ep);
  if (h && h[0]) out_ip = h;
  uint16_t p = nw_endpoint_get_port(ep);
  if (p > 0) out_port = static_cast<int32_t>(p);
}

static void refresh_socket_addresses_locked(const std::shared_ptr<HapsimSocket> &sock) {
  if (!sock || !sock->conn) return;
  nw_path_t path = nw_connection_copy_current_path(sock->conn);
  if (!path) return;
  nw_endpoint_t local_ep = nw_path_copy_effective_local_endpoint(path);
  nw_endpoint_t remote_ep = nw_path_copy_effective_remote_endpoint(path);
  int32_t fam = sock->addr.family;
  if (local_ep) {
    extract_endpoint_addr(local_ep, sock->addr.local_addr, sock->addr.local_port, fam);
  }
  if (remote_ep) {
    extract_endpoint_addr(remote_ep, sock->addr.remote_addr, sock->addr.remote_port, sock->addr.family);
  }
}

static void socket_op_deliver_on_js_thread(napi_env env, napi_value /*js_cb*/, void * /*ctx*/, void *data) {
  auto *res = static_cast<SocketOpResult *>(data);
  if (!res) return;
  if (!env) {
    delete res;
    return;
  }
  napi_value undef = nullptr, null_val = nullptr;
  g_napi.get_undefined(env, &undef);
  g_napi.get_null(env, &null_val);

  napi_value err_val = res->ok ? null_val : make_js_error_obj(env, res->err_code, res->err_msg);
  napi_value ok_val = (res->ok && res->has_addr) ? make_addr_info_obj(env, res->addr) : undef;

  if (res->cb_ref) {
    napi_value cb_fn = nullptr;
    if (g_napi.get_reference_value(env, res->cb_ref, &cb_fn) == napi_ok && cb_fn) {
      napi_value args[2] = {err_val, ok_val};
      napi_value ignored = nullptr;
      g_napi.call_function(env, undef, cb_fn, 2, args, &ignored);
    }
    g_napi.delete_reference(env, res->cb_ref);
  } else if (res->deferred) {
    if (res->ok) g_napi.resolve_deferred(env, res->deferred, ok_val);
    else g_napi.reject_deferred(env, res->deferred, err_val);
  }
  delete res;
}

static void socket_event_deliver_on_js_thread(napi_env env, napi_value js_cb, void * /*ctx*/, void *data) {
  auto *msg = static_cast<SocketEventMsg *>(data);
  if (!msg) return;
  if (!env || !js_cb) {
    delete msg;
    return;
  }
  napi_value undef = nullptr;
  g_napi.get_undefined(env, &undef);

  napi_value payload = nullptr;
  if (msg->event == "message") {
    g_napi.create_object(env, &payload);
    void *ab_ptr = nullptr;
    napi_value v_ab = nullptr;
    if (g_napi.create_arraybuffer(env, msg->data.size(), &ab_ptr, &v_ab) == napi_ok) {
      if (ab_ptr && !msg->data.empty()) memcpy(ab_ptr, msg->data.data(), msg->data.size());
      g_napi.set_named_property(env, payload, "data", v_ab);
    }
    g_napi.set_named_property(env, payload, "remoteAddress", make_js_string(env, msg->addr.remote_addr));
    napi_value v_rp = nullptr, v_fam = nullptr, v_sz = nullptr;
    g_napi.create_int32(env, msg->addr.remote_port, &v_rp);
    g_napi.create_int32(env, msg->addr.family, &v_fam);
    g_napi.create_int32(env, static_cast<int32_t>(msg->data.size()), &v_sz);
    g_napi.set_named_property(env, payload, "remotePort", v_rp);
    g_napi.set_named_property(env, payload, "family", v_fam);
    g_napi.set_named_property(env, payload, "size", v_sz);
  } else if (msg->event == "connect") {
    payload = make_addr_info_obj(env, msg->addr);
  } else if (msg->event == "error") {
    payload = make_js_error_obj(env, msg->err_code, msg->err_msg);
  } else {
    g_napi.create_object(env, &payload);
  }

  napi_value args[2] = {make_js_string(env, msg->event), payload};
  napi_value ignored = nullptr;
  g_napi.call_function(env, undef, js_cb, 2, args, &ignored);
  delete msg;
}

static void emit_socket_event(const std::shared_ptr<HapsimSocket> &sock, SocketEventMsg *msg) {
  if (!sock || !msg) {
    delete msg;
    return;
  }
  napi_threadsafe_function tsfn = nullptr;
  pthread_mutex_lock(&sock->mu);
  tsfn = sock->event_tsfn;
  pthread_mutex_unlock(&sock->mu);
  if (!tsfn) {
    delete msg;
    return;
  }
  if (g_napi.call_threadsafe_function(tsfn, msg, napi_tsfn_nonblocking) != napi_ok) {
    delete msg;
  }
}

static void settle_socket_connect(const std::shared_ptr<HapsimSocket> &sock, bool ok,
                                  int32_t err_code, const std::string &err_msg) {
  napi_threadsafe_function tsfn = nullptr;
  napi_ref cb_ref = nullptr;
  napi_deferred deferred = nullptr;
  SocketAddrInfo addr_copy;

  pthread_mutex_lock(&sock->mu);
  if (sock->connect_settled) {
    pthread_mutex_unlock(&sock->mu);
    return;
  }
  sock->connect_settled = true;
  tsfn = sock->connect_tsfn;
  cb_ref = sock->connect_cb_ref;
  deferred = sock->connect_deferred;
  sock->connect_tsfn = nullptr;
  sock->connect_cb_ref = nullptr;
  sock->connect_deferred = nullptr;
  addr_copy = sock->addr;
  pthread_mutex_unlock(&sock->mu);

  if (tsfn) {
    auto *res = new SocketOpResult();
    res->ok = ok;
    res->err_code = err_code;
    res->err_msg = err_msg;
    res->has_addr = ok;
    res->addr = addr_copy;
    res->cb_ref = cb_ref;
    res->deferred = deferred;
    g_napi.call_threadsafe_function(tsfn, res, napi_tsfn_blocking);
    g_napi.release_threadsafe_function(tsfn, napi_tsfn_release);
  }
}

static void emit_socket_close_once(const std::shared_ptr<HapsimSocket> &sock) {
  bool should_emit = false;
  pthread_mutex_lock(&sock->mu);
  sock->is_connected = false;
  sock->is_closed = true;
  if (!sock->close_emitted) {
    sock->close_emitted = true;
    should_emit = true;
  }
  pthread_mutex_unlock(&sock->mu);
  if (should_emit) {
    auto *ev = new SocketEventMsg();
    ev->event = "close";
    emit_socket_event(sock, ev);
  }
}

static int32_t map_nw_error_to_ohos(nw_error_t err) {
  if (!err) return 2301099;
  nw_error_domain_t dom = nw_error_get_error_domain(err);
  int code = nw_error_get_error_code(err);
  if (dom == nw_error_domain_dns) return 2300006;
  if (dom == nw_error_domain_tls) return 2300060;
  if (dom == nw_error_domain_posix) {
    if (code == ETIMEDOUT) return 2300028;
    if (code == ECONNREFUSED) return 2301111;
    if (code == ECONNRESET || code == EPIPE) return 2301104;
    if (code > 0) return 2301000 + code;
  }
  return 2301099;
}

static void schedule_socket_receive(std::shared_ptr<HapsimSocket> sock) {
  nw_connection_t conn = nil;
  pthread_mutex_lock(&sock->mu);
  if (sock->is_closed || !sock->conn) {
    pthread_mutex_unlock(&sock->mu);
    return;
  }
  conn = sock->conn;
  pthread_mutex_unlock(&sock->mu);

  nw_connection_receive(conn, 1, 65536,
      ^(dispatch_data_t content, nw_content_context_t /*context*/, bool is_complete, nw_error_t error) {
        if (content != nil) {
          std::string chunk;
          size_t total = dispatch_data_get_size(content);
          chunk.reserve(total);
          std::string *chunk_ptr = &chunk;
          dispatch_data_apply(content, ^bool(dispatch_data_t /*region*/, size_t /*offset*/,
                                             const void *buf, size_t sz) {
            if (buf && sz > 0) chunk_ptr->append(static_cast<const char *>(buf), sz);
            return true;
          });
          if (!chunk.empty()) {
            auto *ev = new SocketEventMsg();
            ev->event = "message";
            ev->data = std::move(chunk);
            pthread_mutex_lock(&sock->mu);
            ev->addr = sock->addr;
            pthread_mutex_unlock(&sock->mu);
            emit_socket_event(sock, ev);
          }
        }
        if (error != nil) {
          int32_t ec = map_nw_error_to_ohos(error);
          auto *ev = new SocketEventMsg();
          ev->event = "error";
          ev->err_code = ec;
          ev->err_msg = "Socket receive failed";
          emit_socket_event(sock, ev);
          emit_socket_close_once(sock);
          return;
        }
        if (is_complete) {
          emit_socket_close_once(sock);
          return;
        }
        schedule_socket_receive(sock);
      });
}

static std::shared_ptr<HapsimSocket> lookup_socket(int32_t sock_id) {
  pthread_mutex_lock(&g_sock_mu);
  auto it = g_sockets.find(sock_id);
  std::shared_ptr<HapsimSocket> res = (it != g_sockets.end()) ? it->second : nullptr;
  pthread_mutex_unlock(&g_sock_mu);
  return res;
}

static napi_value napi_net_socket_create(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr);
  bool is_tls = false;
  if (argc >= 1 && argv[0]) {
    g_napi.get_value_bool(env, argv[0], &is_tls);
  }
  auto sock = std::make_shared<HapsimSocket>();
  sock->id = g_next_sock_id.fetch_add(1, std::memory_order_relaxed);
  sock->is_tls = is_tls;
  char qname[64];
  snprintf(qname, sizeof(qname), "hapsim.socket.%d", sock->id);
  sock->queue = dispatch_queue_create(qname, DISPATCH_QUEUE_SERIAL);

  pthread_mutex_lock(&g_sock_mu);
  g_sockets[sock->id] = sock;
  pthread_mutex_unlock(&g_sock_mu);

  napi_value v_id = nullptr;
  g_napi.create_int32(env, sock->id, &v_id);
  return v_id;
}

static napi_value napi_net_socket_set_event_cb(napi_env env, napi_callback_info info) {
  napi_value false_val = nullptr, true_val = nullptr;
  g_napi.get_boolean(env, false, &false_val);
  g_napi.get_boolean(env, true, &true_val);

  size_t argc = 2;
  napi_value argv[2] = {nullptr, nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 2) {
    return false_val;
  }
  int32_t sock_id = 0;
  if (g_napi.get_value_int32(env, argv[0], &sock_id) != napi_ok) return false_val;
  auto sock = lookup_socket(sock_id);
  if (!sock) return false_val;

  int cb_type = napi_undefined;
  g_napi.typeof_fn(env, argv[1], &cb_type);

  napi_threadsafe_function new_tsfn = nullptr;
  if (cb_type == napi_function) {
    napi_value rname = make_js_string(env, "hapsim_net.socketEvent");
    if (g_napi.create_threadsafe_function(env, argv[1], nullptr, rname, 0, 1, nullptr, nullptr, nullptr,
                                          socket_event_deliver_on_js_thread, &new_tsfn) != napi_ok) {
      return false_val;
    }
  }

  napi_threadsafe_function old_tsfn = nullptr;
  pthread_mutex_lock(&sock->mu);
  old_tsfn = sock->event_tsfn;
  sock->event_tsfn = new_tsfn;
  pthread_mutex_unlock(&sock->mu);

  if (old_tsfn) {
    g_napi.release_threadsafe_function(old_tsfn, napi_tsfn_release);
  }
  return true_val;
}

static napi_value napi_net_socket_connect(napi_env env, napi_callback_info info) {
  napi_value undef = nullptr;
  g_napi.get_undefined(env, &undef);

  size_t argc = 3;
  napi_value argv[3] = {nullptr, nullptr, nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 2) {
    return undef;
  }

  int32_t sock_id = 0;
  g_napi.get_value_int32(env, argv[0], &sock_id);

  napi_ref cb_ref = nullptr;
  napi_deferred deferred = nullptr;
  napi_value promise_out = undef;
  if (argc >= 3 && argv[2]) {
    int t = napi_undefined;
    if (g_napi.typeof_fn(env, argv[2], &t) == napi_ok && t == napi_function) {
      g_napi.create_reference(env, argv[2], 1, &cb_ref);
    }
  }
  if (!cb_ref) {
    if (g_napi.create_promise(env, &deferred, &promise_out) != napi_ok) return undef;
  }

  auto fail_now = [&](int32_t code, const std::string &msg) -> napi_value {
    napi_value err = make_js_error_obj(env, code, msg);
    if (cb_ref) {
      napi_value fn = nullptr;
      if (g_napi.get_reference_value(env, cb_ref, &fn) == napi_ok && fn) {
        napi_value args[2] = {err, undef};
        napi_value ignored = nullptr;
        g_napi.call_function(env, undef, fn, 2, args, &ignored);
      }
      g_napi.delete_reference(env, cb_ref);
      return undef;
    }
    if (deferred) g_napi.reject_deferred(env, deferred, err);
    return promise_out;
  };

  auto sock = lookup_socket(sock_id);
  if (!sock) return fail_now(2301009, "Invalid socket id");

  std::string host;
  int32_t port = 0;
  bool use_tls = sock->is_tls;
  double timeout_ms = 10000.0;
  bool insecure_skip_verify = false;
  std::string sni;
  std::vector<std::string> alpn;

  int ot = napi_undefined;
  if (g_napi.typeof_fn(env, argv[1], &ot) == napi_ok && ot == napi_object) {
    napi_value v = nullptr;
    if (get_opt_prop(env, argv[1], "host", v)) js_to_string(env, v, host);
    else if (get_opt_prop(env, argv[1], "address", v)) js_to_string(env, v, host);
    if (get_opt_prop(env, argv[1], "port", v)) g_napi.get_value_int32(env, v, &port);
    if (get_opt_prop(env, argv[1], "tls", v)) g_napi.get_value_bool(env, v, &use_tls);
    if (get_opt_prop(env, argv[1], "timeoutMs", v)) {
      double d = 0.0;
      if (g_napi.get_value_double(env, v, &d) == napi_ok && d > 0.0) timeout_ms = d;
    } else if (get_opt_prop(env, argv[1], "timeout", v)) {
      double d = 0.0;
      if (g_napi.get_value_double(env, v, &d) == napi_ok && d > 0.0) timeout_ms = d;
    }
    if (get_opt_prop(env, argv[1], "insecureSkipVerify", v)) {
      g_napi.get_value_bool(env, v, &insecure_skip_verify);
    } else if (get_opt_prop(env, argv[1], "skipRemoteValidation", v)) {
      g_napi.get_value_bool(env, v, &insecure_skip_verify);
    }
    if (get_opt_prop(env, argv[1], "sni", v)) js_to_string(env, v, sni);
    if (get_opt_prop(env, argv[1], "alpn", v)) {
      uint32_t alen = 0;
      if (g_napi.get_array_length(env, v, &alen) == napi_ok) {
        for (uint32_t i = 0; i < alen && i < 16; i++) {
          napi_value el = nullptr;
          std::string s;
          if (g_napi.get_element(env, v, i, &el) == napi_ok && js_to_string(env, el, s) && !s.empty()) {
            alpn.push_back(s);
          }
        }
      }
    }
  }

  if (host.empty() || port <= 0 || port > 65535) {
    return fail_now(2301022, "Invalid socket host or port");
  }

  const char *env_insec = getenv("HAPSIM_TLS_INSECURE");
  if (env_insec && env_insec[0] && strcmp(env_insec, "0") != 0) {
    insecure_skip_verify = true;
  }

  napi_threadsafe_function tsfn = nullptr;
  napi_value rname = make_js_string(env, "hapsim_net.socketConnect");
  if (g_napi.create_threadsafe_function(env, nullptr, nullptr, rname, 0, 1, nullptr, nullptr, nullptr,
                                        socket_op_deliver_on_js_thread, &tsfn) != napi_ok || !tsfn) {
    return fail_now(2301099, "Failed to create connect tsfn");
  }

  char port_buf[16];
  snprintf(port_buf, sizeof(port_buf), "%d", port);

  nw_endpoint_t endpoint = nw_endpoint_create_host(host.c_str(), port_buf);
  if (!endpoint) {
    g_napi.release_threadsafe_function(tsfn, napi_tsfn_release);
    return fail_now(2301022, "nw_endpoint_create_host failed");
  }

  uint32_t timeout_sec = static_cast<uint32_t>((timeout_ms + 999.0) / 1000.0);
  if (timeout_sec < 1) timeout_sec = 1;

  nw_parameters_configure_protocol_block_t configure_tcp = ^(nw_protocol_options_t tcp_opts) {
    nw_tcp_options_set_no_delay(tcp_opts, true);
    nw_tcp_options_set_enable_keepalive(tcp_opts, true);
    nw_tcp_options_set_connection_timeout(tcp_opts, timeout_sec);
  };

  nw_parameters_t params = nil;
  if (use_tls) {
    std::string server_name = !sni.empty() ? sni : (!is_ip_literal(host) ? host : "");
    std::vector<std::string> alpn_copy = alpn;
    dispatch_queue_t verify_q = sock->queue;
    nw_parameters_configure_protocol_block_t configure_tls = ^(nw_protocol_options_t tls_opts) {
      sec_protocol_options_t sec_opts = nw_tls_copy_sec_protocol_options(tls_opts);
      if (!server_name.empty()) {
        sec_protocol_options_set_tls_server_name(sec_opts, server_name.c_str());
      }
      for (const auto &proto : alpn_copy) {
        sec_protocol_options_add_tls_application_protocol(sec_opts, proto.c_str());
      }
      if (insecure_skip_verify) {
        sec_protocol_options_set_verify_block(
            sec_opts,
            ^(sec_protocol_metadata_t /*meta*/, sec_trust_t /*trust*/,
              sec_protocol_verify_complete_t complete) {
              complete(true);
            },
            verify_q);
      }
    };
    params = nw_parameters_create_secure_tcp(configure_tls, configure_tcp);
  } else {
    params = nw_parameters_create_secure_tcp(NW_PARAMETERS_DISABLE_PROTOCOL, configure_tcp);
  }

  nw_connection_t conn = nw_connection_create(endpoint, params);
  if (!conn) {
    g_napi.release_threadsafe_function(tsfn, napi_tsfn_release);
    return fail_now(2301099, "nw_connection_create failed");
  }

  nw_connection_t prev_conn = nil;
  pthread_mutex_lock(&sock->mu);
  prev_conn = sock->conn;
  sock->conn = conn;
  sock->is_tls = use_tls;
  sock->is_connected = false;
  sock->is_closed = false;
  sock->connect_settled = false;
  sock->close_emitted = false;
  sock->recv_started = false;
  sock->addr.remote_addr = host;
  sock->addr.remote_port = port;
  sock->addr.family = (host.find(':') != std::string::npos) ? 2 : 1;
  sock->connect_tsfn = tsfn;
  sock->connect_cb_ref = cb_ref;
  sock->connect_deferred = deferred;
  pthread_mutex_unlock(&sock->mu);

  if (prev_conn) {
    nw_connection_cancel(prev_conn);
  }

  fprintf(stderr, "[hapsim-net] socket[%d] connecting %s://%s:%d (timeout=%.0fms skipVerify=%d)\n",
          sock->id, use_tls ? "tls" : "tcp", host.c_str(), port, timeout_ms,
          insecure_skip_verify ? 1 : 0);

  nw_connection_set_queue(conn, sock->queue);
  nw_connection_set_state_changed_handler(conn, ^(nw_connection_state_t state, nw_error_t error) {
    if (state == nw_connection_state_ready) {
      SocketAddrInfo addr_copy;
      bool start_recv = false;
      pthread_mutex_lock(&sock->mu);
      if (sock->conn == conn && !sock->is_closed) {
        sock->is_connected = true;
        refresh_socket_addresses_locked(sock);
        addr_copy = sock->addr;
        if (!sock->recv_started) {
          sock->recv_started = true;
          start_recv = true;
        }
      }
      pthread_mutex_unlock(&sock->mu);

      fprintf(stderr, "[hapsim-net] socket[%d] CONNECTED %s:%d -> %s:%d\n",
              sock->id, addr_copy.local_addr.c_str(), addr_copy.local_port,
              addr_copy.remote_addr.c_str(), addr_copy.remote_port);

      settle_socket_connect(sock, true, 0, "");
      auto *ev = new SocketEventMsg();
      ev->event = "connect";
      ev->addr = addr_copy;
      emit_socket_event(sock, ev);
      if (start_recv) {
        schedule_socket_receive(sock);
      }
    } else if (state == nw_connection_state_waiting || state == nw_connection_state_failed) {
      int32_t ec = map_nw_error_to_ohos(error);
      std::string emsg = (state == nw_connection_state_waiting)
                             ? "Socket waiting / unreachable"
                             : "Socket connection failed";
      if (state == nw_connection_state_failed) {
        fprintf(stderr, "[hapsim-net] socket[%d] FAILED code=%d\n", sock->id, ec);
        settle_socket_connect(sock, false, ec, emsg);
        auto *ev = new SocketEventMsg();
        ev->event = "error";
        ev->err_code = ec;
        ev->err_msg = emsg;
        emit_socket_event(sock, ev);
        emit_socket_close_once(sock);
      }
    } else if (state == nw_connection_state_cancelled) {
      settle_socket_connect(sock, false, 2300042, "Socket connection cancelled");
      emit_socket_close_once(sock);
    }
  });

  nw_connection_start(conn);

  // 超时兜底（覆盖 nw_connection_state_waiting 无响应场景）
  dispatch_time_t when = dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(timeout_ms * 1000000.0));
  dispatch_after(when, sock->queue, ^{
    bool need_timeout = false;
    pthread_mutex_lock(&sock->mu);
    if (sock->conn == conn && !sock->connect_settled && !sock->is_connected && !sock->is_closed) {
      need_timeout = true;
    }
    pthread_mutex_unlock(&sock->mu);
    if (need_timeout) {
      fprintf(stderr, "[hapsim-net] socket[%d] connect TIMEOUT after %.0fms\n", sock->id, timeout_ms);
      settle_socket_connect(sock, false, 2300028, "Socket connect timed out");
      nw_connection_cancel(conn);
    }
  });

  return cb_ref ? undef : promise_out;
}

static napi_value napi_net_socket_send(napi_env env, napi_callback_info info) {
  napi_value undef = nullptr;
  g_napi.get_undefined(env, &undef);

  size_t argc = 3;
  napi_value argv[3] = {nullptr, nullptr, nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 2) {
    return undef;
  }
  int32_t sock_id = 0;
  g_napi.get_value_int32(env, argv[0], &sock_id);

  napi_ref cb_ref = nullptr;
  napi_deferred deferred = nullptr;
  napi_value promise_out = undef;
  if (argc >= 3 && argv[2]) {
    int t = napi_undefined;
    if (g_napi.typeof_fn(env, argv[2], &t) == napi_ok && t == napi_function) {
      g_napi.create_reference(env, argv[2], 1, &cb_ref);
    }
  }
  if (!cb_ref) {
    if (g_napi.create_promise(env, &deferred, &promise_out) != napi_ok) return undef;
  }

  auto fail_now = [&](int32_t code, const std::string &msg) -> napi_value {
    napi_value err = make_js_error_obj(env, code, msg);
    if (cb_ref) {
      napi_value fn = nullptr;
      if (g_napi.get_reference_value(env, cb_ref, &fn) == napi_ok && fn) {
        napi_value args[2] = {err, undef};
        napi_value ignored = nullptr;
        g_napi.call_function(env, undef, fn, 2, args, &ignored);
      }
      g_napi.delete_reference(env, cb_ref);
      return undef;
    }
    if (deferred) g_napi.reject_deferred(env, deferred, err);
    return promise_out;
  };

  auto sock = lookup_socket(sock_id);
  if (!sock) return fail_now(2301009, "Invalid socket id");

  std::string payload;
  if (!extract_body_bytes(env, argv[1], payload)) {
    return fail_now(2301022, "Invalid socket send data");
  }

  nw_connection_t conn = nil;
  pthread_mutex_lock(&sock->mu);
  if (!sock->is_closed && sock->conn) conn = sock->conn;
  pthread_mutex_unlock(&sock->mu);
  if (!conn) return fail_now(2301107, "Socket is not connected");

  napi_threadsafe_function tsfn = nullptr;
  napi_value rname = make_js_string(env, "hapsim_net.socketSend");
  if (g_napi.create_threadsafe_function(env, nullptr, nullptr, rname, 0, 1, nullptr, nullptr, nullptr,
                                        socket_op_deliver_on_js_thread, &tsfn) != napi_ok || !tsfn) {
    return fail_now(2301099, "Failed to create send tsfn");
  }

  dispatch_data_t ddata = payload.empty()
      ? dispatch_data_empty
      : dispatch_data_create(payload.data(), payload.size(), sock->queue, DISPATCH_DATA_DESTRUCTOR_DEFAULT);

  nw_connection_send(conn, ddata, NW_CONNECTION_DEFAULT_MESSAGE_CONTEXT, true,
      ^(nw_error_t error) {
        auto *res = new SocketOpResult();
        res->cb_ref = cb_ref;
        res->deferred = deferred;
        if (error != nil) {
          res->ok = false;
          res->err_code = map_nw_error_to_ohos(error);
          res->err_msg = "Socket send failed";
        } else {
          res->ok = true;
        }
        g_napi.call_threadsafe_function(tsfn, res, napi_tsfn_blocking);
        g_napi.release_threadsafe_function(tsfn, napi_tsfn_release);
      });

  return cb_ref ? undef : promise_out;
}

static napi_value napi_net_socket_close(napi_env env, napi_callback_info info) {
  napi_value undef = nullptr;
  g_napi.get_undefined(env, &undef);

  size_t argc = 2;
  napi_value argv[2] = {nullptr, nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1) {
    return undef;
  }
  int32_t sock_id = 0;
  g_napi.get_value_int32(env, argv[0], &sock_id);

  napi_ref cb_ref = nullptr;
  napi_deferred deferred = nullptr;
  napi_value promise_out = undef;
  if (argc >= 2 && argv[1]) {
    int t = napi_undefined;
    if (g_napi.typeof_fn(env, argv[1], &t) == napi_ok && t == napi_function) {
      g_napi.create_reference(env, argv[1], 1, &cb_ref);
    }
  }
  if (!cb_ref) {
    g_napi.create_promise(env, &deferred, &promise_out);
  }

  std::shared_ptr<HapsimSocket> sock;
  pthread_mutex_lock(&g_sock_mu);
  auto it = g_sockets.find(sock_id);
  if (it != g_sockets.end()) {
    sock = it->second;
    g_sockets.erase(it);
  }
  pthread_mutex_unlock(&g_sock_mu);

  if (sock) {
    nw_connection_t conn = nil;
    napi_threadsafe_function ev_tsfn = nullptr;
    pthread_mutex_lock(&sock->mu);
    conn = sock->conn;
    sock->conn = nil;
    sock->is_connected = false;
    sock->is_closed = true;
    pthread_mutex_unlock(&sock->mu);
    if (conn) nw_connection_cancel(conn);
    emit_socket_close_once(sock);

    pthread_mutex_lock(&sock->mu);
    ev_tsfn = sock->event_tsfn;
    sock->event_tsfn = nullptr;
    pthread_mutex_unlock(&sock->mu);
    if (ev_tsfn) {
      g_napi.release_threadsafe_function(ev_tsfn, napi_tsfn_release);
    }
  }

  if (cb_ref) {
    napi_value fn = nullptr, null_val = nullptr;
    g_napi.get_null(env, &null_val);
    if (g_napi.get_reference_value(env, cb_ref, &fn) == napi_ok && fn) {
      napi_value args[2] = {null_val, undef};
      napi_value ignored = nullptr;
      g_napi.call_function(env, undef, fn, 2, args, &ignored);
    }
    g_napi.delete_reference(env, cb_ref);
    return undef;
  }
  if (deferred) g_napi.resolve_deferred(env, deferred, undef);
  return promise_out;
}

static napi_value napi_net_socket_get_state(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr);
  int32_t sock_id = 0;
  if (argc >= 1 && argv[0]) g_napi.get_value_int32(env, argv[0], &sock_id);
  auto sock = lookup_socket(sock_id);

  bool is_bound = false, is_conn = false, is_close = true;
  if (sock) {
    pthread_mutex_lock(&sock->mu);
    is_bound = sock->is_bound;
    is_conn = sock->is_connected;
    is_close = sock->is_closed;
    pthread_mutex_unlock(&sock->mu);
  }
  napi_value obj = nullptr, vb = nullptr, vc = nullptr, vcl = nullptr;
  g_napi.create_object(env, &obj);
  g_napi.get_boolean(env, is_bound, &vb);
  g_napi.get_boolean(env, is_conn, &vc);
  g_napi.get_boolean(env, is_close, &vcl);
  g_napi.set_named_property(env, obj, "isBound", vb);
  g_napi.set_named_property(env, obj, "isConnected", vc);
  g_napi.set_named_property(env, obj, "isClose", vcl);
  return obj;
}

static napi_value napi_net_socket_get_addresses(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr);
  int32_t sock_id = 0;
  if (argc >= 1 && argv[0]) g_napi.get_value_int32(env, argv[0], &sock_id);
  auto sock = lookup_socket(sock_id);
  SocketAddrInfo addr;
  if (sock) {
    pthread_mutex_lock(&sock->mu);
    addr = sock->addr;
    pthread_mutex_unlock(&sock->mu);
  }
  return make_addr_info_obj(env, addr);
}

extern "C" void hapsim_nav_set_main_env(void *env);
extern "C" void hapsim_ensure_nav_route_installed(void);

static ohos_napi_value hapsim_net_init(ohos_napi_env env_ptr, ohos_napi_value exports_ptr) {
  napi_env env = reinterpret_cast<napi_env>(env_ptr);
  napi_value exports = reinterpret_cast<napi_value>(exports_ptr);
  hapsim_nav_set_main_env(env);
  hapsim_ensure_nav_route_installed();
  if (!ensure_napi_api()) return exports_ptr;

  napi_property_descriptor descs[] = {
      {"request", nullptr, napi_net_request, nullptr, nullptr, nullptr, 0, nullptr},
      {"resolveHost", nullptr, napi_net_resolve_host, nullptr, nullptr, nullptr, 0, nullptr},
      {"getNetworkInfo", nullptr, napi_net_get_network_info, nullptr, nullptr, nullptr, 0, nullptr},
      {"socketCreate", nullptr, napi_net_socket_create, nullptr, nullptr, nullptr, 0, nullptr},
      {"socketSetEventCallback", nullptr, napi_net_socket_set_event_cb, nullptr, nullptr, nullptr, 0, nullptr},
      {"socketConnect", nullptr, napi_net_socket_connect, nullptr, nullptr, nullptr, 0, nullptr},
      {"socketSend", nullptr, napi_net_socket_send, nullptr, nullptr, nullptr, 0, nullptr},
      {"socketClose", nullptr, napi_net_socket_close, nullptr, nullptr, nullptr, 0, nullptr},
      {"socketGetState", nullptr, napi_net_socket_get_state, nullptr, nullptr, nullptr, 0, nullptr},
      {"socketGetAddresses", nullptr, napi_net_socket_get_addresses, nullptr, nullptr, nullptr, 0, nullptr},
  };
  g_napi.define_properties(env, exports, sizeof(descs) / sizeof(descs[0]), descs);
  return exports_ptr;
}

// ============================================================================
// 4. `hapsim_storage` NAPI 方法实现（preferences 原子持久化 + rawfile 读取）
// ============================================================================
static void mkdirs_p(const std::string &dir) {
  if (dir.empty()) return;
  std::string cur;
  size_t pos = 0;
  if (dir[0] == '/') {
    cur = "/";
    pos = 1;
  }
  while (pos <= dir.size()) {
    size_t sl = dir.find('/', pos);
    std::string part = (sl == std::string::npos) ? dir.substr(pos) : dir.substr(pos, sl - pos);
    if (!part.empty()) {
      if (cur.size() > 1 || (cur.size() == 1 && cur[0] != '/')) cur += "/";
      cur += part;
      mkdir(cur.c_str(), 0755);
    }
    if (sl == std::string::npos) break;
    pos = sl + 1;
  }
}

static std::string get_prefs_root() {
  const char *sb = getenv("HAPSIM_SANDBOX_DIR");
  std::string base = (sb && sb[0]) ? std::string(sb) : "/tmp/hapsim_sandbox";
  while (base.size() > 1 && base.back() == '/') base.pop_back();
  std::string dir = base + "/el2/preferences";
  mkdirs_p(dir);
  return dir;
}

static bool sanitize_rel_path(const std::string &rel, std::string &out) {
  if (rel.empty()) return false;
  std::vector<std::string> parts;
  size_t i = 0;
  while (i < rel.size()) {
    while (i < rel.size() && rel[i] == '/') i++;
    if (i >= rel.size()) break;
    size_t j = rel.find('/', i);
    std::string seg = (j == std::string::npos) ? rel.substr(i) : rel.substr(i, j - i);
    if (seg == "..") return false;  // 禁止目录穿越
    if (!seg.empty() && seg != ".") parts.push_back(seg);
    if (j == std::string::npos) break;
    i = j + 1;
  }
  if (parts.empty()) return false;
  out.clear();
  for (size_t k = 0; k < parts.size(); k++) {
    if (k > 0) out += "/";
    out += parts[k];
  }
  return true;
}

static napi_value napi_storage_read_file_sync(napi_env env, napi_callback_info info) {
  napi_value null_val = nullptr;
  g_napi.get_null(env, &null_val);

  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1) {
    return null_val;
  }
  std::string rel, clean;
  if (!js_to_string(env, argv[0], rel) || !sanitize_rel_path(rel, clean)) return null_val;

  std::string full = get_prefs_root() + "/" + clean;
  FILE *fp = fopen(full.c_str(), "rb");
  if (!fp) return null_val;
  fseek(fp, 0, SEEK_END);
  long sz = ftell(fp);
  fseek(fp, 0, SEEK_SET);
  if (sz < 0 || sz > 64 * 1024 * 1024) {
    fclose(fp);
    return null_val;
  }
  std::string content(static_cast<size_t>(sz), '\0');
  if (sz > 0) {
    size_t nr = fread(&content[0], 1, static_cast<size_t>(sz), fp);
    content.resize(nr);
  }
  fclose(fp);
  return make_js_string(env, content);
}

static napi_value napi_storage_write_file_sync(napi_env env, napi_callback_info info) {
  napi_value false_val = nullptr;
  napi_value true_val = nullptr;
  g_napi.get_boolean(env, false, &false_val);
  g_napi.get_boolean(env, true, &true_val);

  size_t argc = 2;
  napi_value argv[2] = {nullptr, nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 2) {
    return false_val;
  }
  std::string rel, clean, content;
  if (!js_to_string(env, argv[0], rel) || !sanitize_rel_path(rel, clean)) return false_val;
  if (!js_to_string(env, argv[1], content)) {
    if (!extract_body_bytes(env, argv[1], content)) return false_val;
  }

  std::string full = get_prefs_root() + "/" + clean;
  size_t slash = full.rfind('/');
  if (slash != std::string::npos) {
    mkdirs_p(full.substr(0, slash));
  }

  static std::atomic<uint64_t> s_seq{0};
  char tmp_suffix[64];
  snprintf(tmp_suffix, sizeof(tmp_suffix), ".tmp.%d.%llu", static_cast<int>(getpid()),
           static_cast<unsigned long long>(s_seq.fetch_add(1)));
  std::string tmp_path = full + tmp_suffix;

  FILE *fp = fopen(tmp_path.c_str(), "wb");
  if (!fp) return false_val;
  bool ok = true;
  if (!content.empty()) {
    ok = (fwrite(content.data(), 1, content.size(), fp) == content.size());
  }
  if (fflush(fp) != 0) ok = false;
  if (fclose(fp) != 0) ok = false;
  if (!ok) {
    unlink(tmp_path.c_str());
    return false_val;
  }
  if (rename(tmp_path.c_str(), full.c_str()) != 0) {
    unlink(tmp_path.c_str());
    return false_val;
  }
  return true_val;
}

static napi_value napi_storage_delete_file_sync(napi_env env, napi_callback_info info) {
  napi_value false_val = nullptr;
  napi_value true_val = nullptr;
  g_napi.get_boolean(env, false, &false_val);
  g_napi.get_boolean(env, true, &true_val);

  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1) {
    return false_val;
  }
  std::string rel, clean;
  if (!js_to_string(env, argv[0], rel) || !sanitize_rel_path(rel, clean)) return false_val;
  std::string full = get_prefs_root() + "/" + clean;
  return (unlink(full.c_str()) == 0 || errno == ENOENT) ? true_val : false_val;
}

static napi_value napi_storage_list_files_sync(napi_env env, napi_callback_info /*info*/) {
  std::vector<std::string> names;
  std::string root = get_prefs_root();
  DIR *d = opendir(root.c_str());
  if (d) {
    struct dirent *ent = nullptr;
    while ((ent = readdir(d)) != nullptr) {
      if (ent->d_name[0] == '.') continue;
      if (strstr(ent->d_name, ".tmp.") != nullptr) continue;
      names.emplace_back(ent->d_name);
    }
    closedir(d);
  }
  napi_value arr = nullptr;
  g_napi.create_array_with_length(env, names.size(), &arr);
  for (size_t i = 0; i < names.size(); i++) {
    g_napi.set_element(env, arr, static_cast<uint32_t>(i), make_js_string(env, names[i]));
  }
  return arr;
}

static pthread_mutex_t g_resmgr_mu = PTHREAD_MUTEX_INITIALIZER;
static void *g_app_resmgr = nullptr;
static bool g_app_resmgr_init_done = false;
static std::vector<std::string> g_app_module_dirs;
static void collect_app_module_dirs(std::vector<std::string> &out);

static napi_value napi_storage_read_rawfile_sync(napi_env env, napi_callback_info info) {
  napi_value null_val = nullptr;
  g_napi.get_null(env, &null_val);

  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1) {
    return null_val;
  }
  std::string rel, clean;
  if (!js_to_string(env, argv[0], rel) || !sanitize_rel_path(rel, clean)) return null_val;

  FILE *fp = nullptr;
  const char *raw_root = getenv("HAPSIM_RAWFILE_ROOT");
  if (raw_root && raw_root[0]) {
    std::string root(raw_root);
    while (root.size() > 1 && root.back() == '/') root.pop_back();
    std::string full = root + "/" + clean;
    fp = fopen(full.c_str(), "rb");
  }
  // 若主模块未命中（或主模块本身无 rawfile 目录），遍历全模块目录（-arp / loader.json / HSP）
  if (!fp) {
    std::vector<std::string> mods;
    pthread_mutex_lock(&g_resmgr_mu);
    if (!g_app_resmgr_init_done) {
      collect_app_module_dirs(mods);
    } else {
      mods = g_app_module_dirs;
    }
    pthread_mutex_unlock(&g_resmgr_mu);
    for (const auto &md : mods) {
      std::string cand = md + "/resources/rawfile/" + clean;
      fp = fopen(cand.c_str(), "rb");
      if (fp) break;
    }
  }
  if (!fp) return null_val;
  fseek(fp, 0, SEEK_END);
  long sz = ftell(fp);
  fseek(fp, 0, SEEK_SET);
  if (sz < 0 || sz > 64 * 1024 * 1024) {
    fclose(fp);
    return null_val;
  }
  void *ab_ptr = nullptr;
  napi_value v_ab = nullptr;
  if (g_napi.create_arraybuffer(env, static_cast<size_t>(sz), &ab_ptr, &v_ab) != napi_ok || !v_ab) {
    fclose(fp);
    return null_val;
  }
  if (sz > 0 && ab_ptr) {
    size_t nr = fread(ab_ptr, 1, static_cast<size_t>(sz), fp);
    if (nr != static_cast<size_t>(sz)) {
      fclose(fp);
      return null_val;
    }
  }
  fclose(fp);
  return v_ab;
}

static bool map_ohos_sandbox_path(const std::string &virt, std::string &out_host) {
  if (virt.empty()) return false;
  const char *sb = getenv("HAPSIM_SANDBOX_DIR");
  std::string base = (sb && sb[0]) ? std::string(sb) : "/tmp/hapsim_sandbox";
  while (base.size() > 1 && base.back() == '/') base.pop_back();

  auto clean_sub = [](const std::string &sub, std::string &cleaned) -> bool {
    std::vector<std::string> parts;
    size_t i = 0;
    while (i < sub.size()) {
      while (i < sub.size() && sub[i] == '/') i++;
      if (i >= sub.size()) break;
      size_t j = sub.find('/', i);
      std::string seg = (j == std::string::npos) ? sub.substr(i) : sub.substr(i, j - i);
      if (seg == "..") return false;
      if (!seg.empty() && seg != ".") parts.push_back(seg);
      if (j == std::string::npos) break;
      i = j + 1;
    }
    cleaned.clear();
    for (size_t k = 0; k < parts.size(); k++) {
      cleaned += "/";
      cleaned += parts[k];
    }
    return true;
  };

  std::string sub;
  if (virt == "/data/storage/el1" || virt.rfind("/data/storage/el1/", 0) == 0) {
    if (!clean_sub(virt.substr(17), sub)) return false;
    out_host = base + "/el1" + sub;
    return true;
  }
  if (virt == "/data/storage/el2" || virt.rfind("/data/storage/el2/", 0) == 0) {
    if (!clean_sub(virt.substr(17), sub)) return false;
    out_host = base + "/el2" + sub;
    return true;
  }
  if (virt.rfind("/data/app/el1/bundle/public/", 0) == 0) {
    std::string rest = virt.substr(28);  // <bundle>[/...]
    size_t sl = rest.find('/');
    std::string tail = (sl == std::string::npos) ? "" : rest.substr(sl);
    if (!clean_sub(tail, sub)) return false;
    out_host = base + "/el1/bundle" + sub;
    return true;
  }
  // 已解析到当前沙箱内的宿主机真实路径（如 AbilityContext filesDir/cacheDir/preferencesDir）
  if (virt == base || virt.rfind(base + "/", 0) == 0) {
    if (!clean_sub(virt.substr(base.size()), sub)) return false;
    out_host = base + sub;
    return true;
  }
  return false;
}

static napi_value napi_storage_fs_mkdir_sync(napi_env env, napi_callback_info info) {
  napi_value vf = nullptr, vt = nullptr;
  g_napi.get_boolean(env, false, &vf);
  g_napi.get_boolean(env, true, &vt);
  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1) return vf;
  std::string p, host;
  if (!js_to_string(env, argv[0], p) || !map_ohos_sandbox_path(p, host)) return vf;
  mkdirs_p(host);
  struct stat st;
  return (stat(host.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) ? vt : vf;
}

static napi_value napi_storage_fs_write_bytes_sync(napi_env env, napi_callback_info info) {
  napi_value vf = nullptr, vt = nullptr;
  g_napi.get_boolean(env, false, &vf);
  g_napi.get_boolean(env, true, &vt);
  size_t argc = 3;
  napi_value argv[3] = {nullptr, nullptr, nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 2) return vf;
  std::string p, host, bytes;
  if (!js_to_string(env, argv[0], p) || !map_ohos_sandbox_path(p, host)) return vf;
  if (!extract_body_bytes(env, argv[1], bytes)) return vf;
  bool append = false;
  if (argc >= 3 && argv[2]) g_napi.get_value_bool(env, argv[2], &append);

  size_t sl = host.rfind('/');
  if (sl != std::string::npos) mkdirs_p(host.substr(0, sl));
  FILE *fp = fopen(host.c_str(), append ? "ab" : "wb");
  if (!fp) return vf;
  bool ok = bytes.empty() || (fwrite(bytes.data(), 1, bytes.size(), fp) == bytes.size());
  if (fclose(fp) != 0) ok = false;
  return ok ? vt : vf;
}

static napi_value napi_storage_fs_read_bytes_sync(napi_env env, napi_callback_info info) {
  napi_value null_val = nullptr;
  g_napi.get_null(env, &null_val);
  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1) return null_val;
  std::string p, host;
  if (!js_to_string(env, argv[0], p) || !map_ohos_sandbox_path(p, host)) return null_val;
  FILE *fp = fopen(host.c_str(), "rb");
  if (!fp) return null_val;
  fseek(fp, 0, SEEK_END);
  long sz = ftell(fp);
  fseek(fp, 0, SEEK_SET);
  if (sz < 0 || sz > 64 * 1024 * 1024) {
    fclose(fp);
    return null_val;
  }
  void *ab_ptr = nullptr;
  napi_value v_ab = nullptr;
  if (g_napi.create_arraybuffer(env, static_cast<size_t>(sz), &ab_ptr, &v_ab) != napi_ok || !v_ab) {
    fclose(fp);
    return null_val;
  }
  if (sz > 0 && ab_ptr) {
    size_t nr = fread(ab_ptr, 1, static_cast<size_t>(sz), fp);
    if (nr != static_cast<size_t>(sz)) {
      fclose(fp);
      return null_val;
    }
  }
  fclose(fp);
  return v_ab;
}

static napi_value napi_storage_fs_rename_sync(napi_env env, napi_callback_info info) {
  napi_value vf = nullptr, vt = nullptr;
  g_napi.get_boolean(env, false, &vf);
  g_napi.get_boolean(env, true, &vt);
  size_t argc = 2;
  napi_value argv[2] = {nullptr, nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 2) return vf;
  std::string src_p, dst_p, src_host, dst_host;
  if (!js_to_string(env, argv[0], src_p) || !js_to_string(env, argv[1], dst_p)) return vf;
  if (!map_ohos_sandbox_path(src_p, src_host) || !map_ohos_sandbox_path(dst_p, dst_host)) return vf;
  if (src_host == dst_host) return vt;
  size_t sl = dst_host.rfind('/');
  if (sl != std::string::npos) mkdirs_p(dst_host.substr(0, sl));
  return (rename(src_host.c_str(), dst_host.c_str()) == 0) ? vt : vf;
}

static napi_value napi_storage_fs_stat_sync(napi_env env, napi_callback_info info) {
  napi_value null_val = nullptr;
  g_napi.get_null(env, &null_val);
  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1) return null_val;
  std::string p, host;
  if (!js_to_string(env, argv[0], p) || !map_ohos_sandbox_path(p, host)) return null_val;
  struct stat st;
  if (stat(host.c_str(), &st) != 0) return null_val;

  napi_value obj = nullptr, v_sz = nullptr, v_mt = nullptr, v_at = nullptr, v_ct = nullptr;
  napi_value v_is_f = nullptr, v_is_d = nullptr, v_mode = nullptr;
  g_napi.create_object(env, &obj);
  g_napi.create_double(env, static_cast<double>(st.st_size), &v_sz);
  g_napi.create_double(env, static_cast<double>(st.st_mtime), &v_mt);
  g_napi.create_double(env, static_cast<double>(st.st_atime), &v_at);
  g_napi.create_double(env, static_cast<double>(st.st_ctime), &v_ct);
  g_napi.create_int32(env, static_cast<int32_t>(st.st_mode), &v_mode);
  g_napi.get_boolean(env, S_ISREG(st.st_mode), &v_is_f);
  g_napi.get_boolean(env, S_ISDIR(st.st_mode), &v_is_d);
  g_napi.set_named_property(env, obj, "size", v_sz);
  g_napi.set_named_property(env, obj, "mtime", v_mt);
  g_napi.set_named_property(env, obj, "atime", v_at);
  g_napi.set_named_property(env, obj, "ctime", v_ct);
  g_napi.set_named_property(env, obj, "mode", v_mode);
  g_napi.set_named_property(env, obj, "isFile", v_is_f);
  g_napi.set_named_property(env, obj, "isDirectory", v_is_d);
  return obj;
}

static napi_value napi_storage_fs_unlink_sync(napi_env env, napi_callback_info info) {
  napi_value vf = nullptr, vt = nullptr;
  g_napi.get_boolean(env, false, &vf);
  g_napi.get_boolean(env, true, &vt);
  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1) return vf;
  std::string p, host;
  if (!js_to_string(env, argv[0], p) || !map_ohos_sandbox_path(p, host)) return vf;
  struct stat st;
  if (lstat(host.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
    return (rmdir(host.c_str()) == 0) ? vt : vf;
  }
  return (unlink(host.c_str()) == 0 || errno == ENOENT) ? vt : vf;
}

static napi_value napi_storage_fs_list_dir_sync(napi_env env, napi_callback_info info) {
  std::vector<std::string> names;
  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) == napi_ok && argc >= 1) {
    std::string p, host;
    if (js_to_string(env, argv[0], p) && map_ohos_sandbox_path(p, host)) {
      DIR *d = opendir(host.c_str());
      if (d) {
        struct dirent *ent = nullptr;
        while ((ent = readdir(d)) != nullptr) {
          if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
          names.emplace_back(ent->d_name);
        }
        closedir(d);
      }
    }
  }
  napi_value arr = nullptr;
  g_napi.create_array_with_length(env, names.size(), &arr);
  for (size_t i = 0; i < names.size(); i++) {
    g_napi.set_element(env, arr, static_cast<uint32_t>(i), make_js_string(env, names[i]));
  }
  return arr;
}

// ============================================================================
// 8. 全模块原生 ResourceManager 索引解析 (HAP + 全部同级 HSP resources.index)
// ============================================================================
static void collect_app_module_dirs(std::vector<std::string> &out) {
  std::set<std::string> seen;
  auto try_add = [&](const std::string &dir) {
    if (dir.empty()) return;
    std::string d = dir;
    while (d.size() > 1 && d.back() == '/') d.pop_back();
    struct stat st;
    if (stat(d.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return;
    if (seen.insert(d).second) out.push_back(d);
  };

  auto scan_siblings = [&](const std::string &mod_dir) {
    size_t sl = mod_dir.rfind('/');
    if (sl == std::string::npos || sl == 0) return;
    std::string app_root = mod_dir.substr(0, sl);
    const char *all_mods = getenv("HAPSIM_ALL_MODULES");
    if (all_mods && all_mods[0]) {
      std::string am(all_mods);
      size_t cur = 0;
      while (cur <= am.size()) {
        size_t col = am.find(':', cur);
        std::string m = (col == std::string::npos) ? am.substr(cur) : am.substr(cur, col - cur);
        if (!m.empty()) try_add(app_root + "/" + m);
        if (col == std::string::npos) break;
        cur = col + 1;
      }
    }
    DIR *dp = opendir(app_root.c_str());
    if (dp) {
      struct dirent *ent = nullptr;
      while ((ent = readdir(dp)) != nullptr) {
        if (ent->d_name[0] == '.') continue;
        std::string cand = app_root + "/" + ent->d_name;
        struct stat st;
        if (stat((cand + "/resources.index").c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
          try_add(cand);
        }
      }
      closedir(dp);
    }
  };

  // 1) 从 Previewer 进程 argv 读取 -arp <entry_dir> 与 -ljPath <loader.json>（最权威，不依赖 rawfile 是否存在）
  std::string arp_dir;
  std::string lj_path;
  int *pargc = _NSGetArgc();
  char ***pargv = _NSGetArgv();
  if (pargc && pargv && *pargv) {
    int ac = *pargc;
    char **av = *pargv;
    for (int i = 1; i + 1 < ac; i++) {
      if (!av[i] || !av[i + 1]) continue;
      if (strcmp(av[i], "-arp") == 0) arp_dir = av[i + 1];
      else if (strcmp(av[i], "-ljPath") == 0) lj_path = av[i + 1];
    }
  }
  if (!arp_dir.empty()) {
    try_add(arp_dir);
    if (lj_path.empty()) lj_path = arp_dir + "/loader.json";
  }
  if (!lj_path.empty()) {
    @autoreleasepool {
      NSData *data = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:lj_path.c_str()]];
      if (data) {
        id obj = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
        if ([obj isKindOfClass:[NSDictionary class]]) {
          id mpm = [(NSDictionary *)obj objectForKey:@"modulePathMap"];
          if ([mpm isKindOfClass:[NSDictionary class]]) {
            for (id val in [(NSDictionary *)mpm allValues]) {
              if ([val isKindOfClass:[NSString class]]) {
                try_add([(NSString *)val UTF8String]);
              }
            }
          }
        }
      }
    }
  }
  if (!arp_dir.empty()) scan_siblings(arp_dir);

  // 2) 兼容 HAPSIM_RAWFILE_ROOT 环境变量推导
  const char *raw_root = getenv("HAPSIM_RAWFILE_ROOT");
  if (raw_root && raw_root[0]) {
    std::string r(raw_root);
    while (r.size() > 1 && r.back() == '/') r.pop_back();
    size_t pos = r.rfind("/resources/rawfile");
    if (pos != std::string::npos && pos > 0) {
      std::string entry_mod = r.substr(0, pos);
      try_add(entry_mod);
      scan_siblings(entry_mod);
    }
  }

  // 3) 兼容 HAPSIM_APP_LIB_DIRS (<mod>/libs/arm64-v8a[...]) 兜底
  const char *lib_dirs = getenv("HAPSIM_APP_LIB_DIRS");
  if (lib_dirs && lib_dirs[0]) {
    std::string ld(lib_dirs);
    size_t cur = 0;
    while (cur <= ld.size()) {
      size_t col = ld.find(':', cur);
      std::string d = (col == std::string::npos) ? ld.substr(cur) : ld.substr(cur, col - cur);
      size_t p = d.find("/libs/");
      if (p != std::string::npos && p > 0) {
        try_add(d.substr(0, p));
      }
      if (col == std::string::npos) break;
      cur = col + 1;
    }
  }
}

static void *ensure_app_resmgr_locked() {
  if (g_app_resmgr_init_done) return g_app_resmgr;
  g_app_resmgr_init_done = true;

  g_app_module_dirs.clear();
  collect_app_module_dirs(g_app_module_dirs);
  if (g_app_module_dirs.empty()) return nullptr;

  void *rm = ohos_res_create_manager(false);
  if (!rm) return nullptr;
  void *cfg = ohos_res_create_config();
  if (cfg) {
    ohos_res_cfg_set_locale(cfg, "zh", "Hans", "CN");
    ohos_res_cfg_set_density(cfg, 3.0f);
    ohos_res_update_config(rm, cfg, false);
  }

  uint32_t all_types = 0xFFFFFFFFU;
  int loaded = 0;
  for (const auto &mod_dir : g_app_module_dirs) {
    std::string idx = mod_dir + "/resources.index";
    struct stat st;
    if (stat(idx.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
      if (ohos_res_add_resource(rm, idx.c_str(), all_types, false)) {
        loaded++;
      }
    }
  }
  g_app_resmgr = rm;
  fprintf(stderr, "[hapsim-storage] native ResourceManager ready: loaded %d module resources.index\n", loaded);
  return g_app_resmgr;
}

static std::string normalize_res_name(const std::string &raw) {
  if (raw.empty()) return "";
  // 剥离 "app.string.foo" / "sys.media.bar" / "[mod].string.baz" 前缀，保留最终资源键名
  size_t last_dot = raw.rfind('.');
  if (last_dot != std::string::npos && last_dot + 1 < raw.size()) {
    std::string head = raw.substr(0, last_dot);
    if (head.find("app.") == 0 || head.find("sys.") == 0 || head.find("].") != std::string::npos) {
      return raw.substr(last_dot + 1);
    }
  }
  return raw;
}

static void extract_res_query(napi_env env, napi_value arg,
                              bool &has_id, uint32_t &out_id,
                              bool &has_name, std::string &out_name) {
  has_id = false;
  out_id = 0;
  has_name = false;
  out_name.clear();
  if (!arg) return;

  int t = napi_undefined;
  if (g_napi.typeof_fn(env, arg, &t) != napi_ok) return;
  if (t == napi_number) {
    double d = 0.0;
    if (g_napi.get_value_double(env, arg, &d) == napi_ok && std::isfinite(d)) {
      // 无符号 32 位转换：支持快手 0x85xxxxxx (负 int32) 及所有高 bit 包资源 ID
      uint32_t u = static_cast<uint32_t>(static_cast<int64_t>(d));
      if (u != 0 && u != 0xFFFFFFFFU) {
        has_id = true;
        out_id = u;
      }
    }
    return;
  }
  if (t == napi_string) {
    std::string s;
    if (js_to_string(env, arg, s) && !s.empty()) {
      out_name = normalize_res_name(s);
      has_name = !out_name.empty();
    }
    return;
  }
  if (t == napi_object) {
    napi_value vid = nullptr;
    if (g_napi.get_named_property(env, arg, "id", &vid) == napi_ok && vid) {
      int it = napi_undefined;
      double d = 0.0;
      if (g_napi.typeof_fn(env, vid, &it) == napi_ok && it == napi_number &&
          g_napi.get_value_double(env, vid, &d) == napi_ok && std::isfinite(d)) {
        uint32_t u = static_cast<uint32_t>(static_cast<int64_t>(d));
        if (u != 0 && u != 0xFFFFFFFFU) {
          has_id = true;
          out_id = u;
        }
      }
    }
    napi_value vparams = nullptr;
    if (g_napi.get_named_property(env, arg, "params", &vparams) == napi_ok && vparams) {
      uint32_t plen = 0;
      if (g_napi.get_array_length(env, vparams, &plen) == napi_ok && plen > 0) {
        napi_value p0 = nullptr;
        std::string s;
        if (g_napi.get_element(env, vparams, 0, &p0) == napi_ok && js_to_string(env, p0, s) && !s.empty()) {
          out_name = normalize_res_name(s);
          has_name = !out_name.empty();
        }
      }
    }
  }
}

static napi_value napi_storage_res_get_string_sync(napi_env env, napi_callback_info info) {
  napi_value null_val = nullptr;
  g_napi.get_null(env, &null_val);
  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1) return null_val;

  bool has_id = false, has_name = false;
  uint32_t rid = 0;
  std::string rname;
  extract_res_query(env, argv[0], has_id, rid, has_name, rname);
  if (!has_id && !has_name) return null_val;

  std::string val;
  bool ok = false;
  pthread_mutex_lock(&g_resmgr_mu);
  void *rm = ensure_app_resmgr_locked();
  if (rm) {
    if (has_id && ohos_res_get_string_by_id(rm, rid, val) == 0) ok = true;
    if (!ok && has_name && ohos_res_get_string_by_name(rm, rname.c_str(), val) == 0) ok = true;
  }
  pthread_mutex_unlock(&g_resmgr_mu);
  return ok ? make_js_string(env, val) : null_val;
}

static napi_value napi_storage_res_get_strarray_sync(napi_env env, napi_callback_info info) {
  napi_value null_val = nullptr;
  g_napi.get_null(env, &null_val);
  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1) return null_val;

  bool has_id = false, has_name = false;
  uint32_t rid = 0;
  std::string rname;
  extract_res_query(env, argv[0], has_id, rid, has_name, rname);
  if (!has_id && !has_name) return null_val;

  std::vector<std::string> vals;
  bool ok = false;
  pthread_mutex_lock(&g_resmgr_mu);
  void *rm = ensure_app_resmgr_locked();
  if (rm) {
    if (has_id && ohos_res_get_strarray_by_id(rm, rid, vals) == 0) ok = true;
    if (!ok && has_name && ohos_res_get_strarray_by_name(rm, rname.c_str(), vals) == 0) ok = true;
  }
  pthread_mutex_unlock(&g_resmgr_mu);
  if (!ok) return null_val;

  napi_value arr = nullptr;
  g_napi.create_array_with_length(env, vals.size(), &arr);
  for (size_t i = 0; i < vals.size(); i++) {
    g_napi.set_element(env, arr, static_cast<uint32_t>(i), make_js_string(env, vals[i]));
  }
  return arr;
}

static napi_value napi_storage_res_get_plural_sync(napi_env env, napi_callback_info info) {
  napi_value null_val = nullptr;
  g_napi.get_null(env, &null_val);
  size_t argc = 2;
  napi_value argv[2] = {nullptr, nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 2) return null_val;

  bool has_id = false, has_name = false;
  uint32_t rid = 0;
  std::string rname;
  extract_res_query(env, argv[0], has_id, rid, has_name, rname);
  int32_t num = 0;
  if (g_napi.get_value_int32(env, argv[1], &num) != napi_ok) return null_val;
  if (!has_id && !has_name) return null_val;

  std::string val;
  bool ok = false;
  pthread_mutex_lock(&g_resmgr_mu);
  void *rm = ensure_app_resmgr_locked();
  if (rm) {
    if (has_id && ohos_res_get_plural_by_id(rm, rid, num, val) == 0) ok = true;
    if (!ok && has_name && ohos_res_get_plural_by_name(rm, rname.c_str(), num, val) == 0) ok = true;
  }
  pthread_mutex_unlock(&g_resmgr_mu);
  return ok ? make_js_string(env, val) : null_val;
}

static bool read_file_bytes_limited(const std::string &path, std::vector<uint8_t> &out) {
  FILE *fp = fopen(path.c_str(), "rb");
  if (!fp) return false;
  fseek(fp, 0, SEEK_END);
  long sz = ftell(fp);
  fseek(fp, 0, SEEK_SET);
  if (sz < 0 || sz > 64 * 1024 * 1024) {
    fclose(fp);
    return false;
  }
  out.resize(static_cast<size_t>(sz));
  bool ok = (sz == 0) || (fread(out.data(), 1, static_cast<size_t>(sz), fp) == static_cast<size_t>(sz));
  fclose(fp);
  return ok;
}

static napi_value napi_storage_res_get_media_bytes_sync(napi_env env, napi_callback_info info) {
  napi_value null_val = nullptr;
  g_napi.get_null(env, &null_val);
  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1) return null_val;

  bool has_id = false, has_name = false;
  uint32_t rid = 0;
  std::string rname;
  extract_res_query(env, argv[0], has_id, rid, has_name, rname);
  if (!has_id && !has_name) return null_val;

  std::vector<uint8_t> bytes;
  bool ok = false;
  pthread_mutex_lock(&g_resmgr_mu);
  void *rm = ensure_app_resmgr_locked();
  if (rm) {
    size_t len = 0;
    std::unique_ptr<uint8_t[]> buf;
    if (has_id && ohos_res_get_media_data_by_id(rm, rid, len, buf, 0) == 0 && buf && len > 0) {
      bytes.assign(buf.get(), buf.get() + len);
      ok = true;
    }
    if (!ok && has_name && ohos_res_get_media_data_by_name(rm, rname.c_str(), len, buf, 0) == 0 && buf && len > 0) {
      bytes.assign(buf.get(), buf.get() + len);
      ok = true;
    }
    if (!ok) {
      std::string mpath;
      if (has_id && ohos_res_get_media_by_id(rm, rid, mpath, 0) == 0 && !mpath.empty()) {
        ok = read_file_bytes_limited(mpath, bytes);
      }
      if (!ok && has_name && ohos_res_get_media_by_name(rm, rname.c_str(), mpath, 0) == 0 && !mpath.empty()) {
        ok = read_file_bytes_limited(mpath, bytes);
      }
    }
    if (!ok && has_name) {
      static const char *kExts[] = {".png", ".jpg", ".jpeg", ".webp", ".svg", ".gif", ""};
      for (const auto &md : g_app_module_dirs) {
        for (const char *ext : kExts) {
          std::string cand = md + "/resources/base/media/" + rname + ext;
          if (read_file_bytes_limited(cand, bytes)) {
            ok = true;
            break;
          }
        }
        if (ok) break;
      }
    }
  }
  pthread_mutex_unlock(&g_resmgr_mu);
  if (!ok) return null_val;

  void *ab_ptr = nullptr;
  napi_value v_ab = nullptr;
  if (g_napi.create_arraybuffer(env, bytes.size(), &ab_ptr, &v_ab) != napi_ok) return null_val;
  if (!bytes.empty() && ab_ptr) memcpy(ab_ptr, bytes.data(), bytes.size());
  return v_ab;
}

static napi_value napi_storage_res_get_color_sync(napi_env env, napi_callback_info info) {
  napi_value null_val = nullptr;
  g_napi.get_null(env, &null_val);
  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1) return null_val;

  bool has_id = false, has_name = false;
  uint32_t rid = 0, cval = 0;
  std::string rname;
  extract_res_query(env, argv[0], has_id, rid, has_name, rname);
  if (!has_id && !has_name) return null_val;

  bool ok = false;
  pthread_mutex_lock(&g_resmgr_mu);
  void *rm = ensure_app_resmgr_locked();
  if (rm) {
    if (has_id && ohos_res_get_color_by_id(rm, rid, cval) == 0) ok = true;
    if (!ok && has_name && ohos_res_get_color_by_name(rm, rname.c_str(), cval) == 0) ok = true;
  }
  pthread_mutex_unlock(&g_resmgr_mu);
  if (!ok) return null_val;
  napi_value out = nullptr;
  g_napi.create_double(env, static_cast<double>(cval), &out);
  return out;
}

static napi_value napi_storage_res_get_number_sync(napi_env env, napi_callback_info info) {
  napi_value null_val = nullptr;
  g_napi.get_null(env, &null_val);
  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1) return null_val;

  bool has_id = false, has_name = false;
  uint32_t rid = 0;
  std::string rname;
  extract_res_query(env, argv[0], has_id, rid, has_name, rname);
  if (!has_id && !has_name) return null_val;

  double result = 0.0;
  bool ok = false;
  pthread_mutex_lock(&g_resmgr_mu);
  void *rm = ensure_app_resmgr_locked();
  if (rm) {
    int ival = 0;
    float fval = 0.0f;
    if (has_id && ohos_res_get_int_by_id(rm, rid, ival) == 0) { result = ival; ok = true; }
    else if (has_id && ohos_res_get_float_by_id(rm, rid, fval) == 0) { result = fval; ok = true; }
    else if (has_name && ohos_res_get_int_by_name(rm, rname.c_str(), ival) == 0) { result = ival; ok = true; }
    else if (has_name && ohos_res_get_float_by_name(rm, rname.c_str(), fval) == 0) { result = fval; ok = true; }
  }
  pthread_mutex_unlock(&g_resmgr_mu);
  if (!ok) return null_val;
  napi_value out = nullptr;
  g_napi.create_double(env, result, &out);
  return out;
}

static napi_value napi_storage_res_get_boolean_sync(napi_env env, napi_callback_info info) {
  napi_value null_val = nullptr;
  g_napi.get_null(env, &null_val);
  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1) return null_val;

  bool has_id = false, has_name = false, bval = false;
  uint32_t rid = 0;
  std::string rname;
  extract_res_query(env, argv[0], has_id, rid, has_name, rname);
  if (!has_id && !has_name) return null_val;

  bool ok = false;
  pthread_mutex_lock(&g_resmgr_mu);
  void *rm = ensure_app_resmgr_locked();
  if (rm) {
    if (has_id && ohos_res_get_bool_by_id(rm, rid, bval) == 0) ok = true;
    if (!ok && has_name && ohos_res_get_bool_by_name(rm, rname.c_str(), bval) == 0) ok = true;
  }
  pthread_mutex_unlock(&g_resmgr_mu);
  if (!ok) return null_val;
  napi_value out = nullptr;
  g_napi.get_boolean(env, bval, &out);
  return out;
}

static napi_value napi_storage_list_rawfiles_sync(napi_env env, napi_callback_info info) {
  std::string rel;
  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) == napi_ok && argc >= 1 && argv[0]) {
    js_to_string(env, argv[0], rel);
  }
  while (!rel.empty() && rel.front() == '/') rel.erase(rel.begin());
  while (!rel.empty() && rel.back() == '/') rel.pop_back();

  std::set<std::string> names;
  if (rel.find("..") == std::string::npos) {
    pthread_mutex_lock(&g_resmgr_mu);
    ensure_app_resmgr_locked();
    std::vector<std::string> mods = g_app_module_dirs;
    pthread_mutex_unlock(&g_resmgr_mu);
    for (const auto &md : mods) {
      std::string dir = md + "/resources/rawfile";
      if (!rel.empty()) dir += "/" + rel;
      DIR *dp = opendir(dir.c_str());
      if (!dp) continue;
      struct dirent *ent = nullptr;
      while ((ent = readdir(dp)) != nullptr) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        names.insert(ent->d_name);
      }
      closedir(dp);
    }
  }
  napi_value arr = nullptr;
  g_napi.create_array_with_length(env, names.size(), &arr);
  uint32_t i = 0;
  for (const auto &n : names) {
    g_napi.set_element(env, arr, i++, make_js_string(env, n));
  }
  return arr;
}

static uint16_t rd_le16(const uint8_t *p) {
  return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

static uint32_t rd_le32(const uint8_t *p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

static void wr_le16(std::vector<uint8_t> &buf, uint16_t v) {
  buf.push_back(static_cast<uint8_t>(v & 0xFF));
  buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}

static void wr_le32(std::vector<uint8_t> &buf, uint32_t v) {
  buf.push_back(static_cast<uint8_t>(v & 0xFF));
  buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
  buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
  buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}

static bool sanitize_zip_entry_path(const std::string &raw, std::string &clean) {
  std::vector<std::string> parts;
  size_t i = 0;
  while (i < raw.size()) {
    while (i < raw.size() && (raw[i] == '/' || raw[i] == '\\')) i++;
    if (i >= raw.size()) break;
    size_t j = i;
    while (j < raw.size() && raw[j] != '/' && raw[j] != '\\') j++;
    std::string seg = raw.substr(i, j - i);
    if (seg == "..") return false;
    if (!seg.empty() && seg != ".") parts.push_back(seg);
    i = j;
  }
  clean.clear();
  for (size_t k = 0; k < parts.size(); k++) {
    if (k > 0) clean += "/";
    clean += parts[k];
  }
  return !clean.empty();
}

static bool resolve_sandbox_or_host_zip_path(const std::string &raw, std::string &out_host) {
  if (raw.empty()) return false;
  std::string p = raw;
  if (p.rfind("file://", 0) == 0) p = p.substr(7);
  if (map_ohos_sandbox_path(p, out_host)) {
    struct stat st;
    if (stat(out_host.c_str(), &st) == 0) return true;
    // 兼容 .idea/previewer/el{1,2} 路径
    const char *sb = getenv("HAPSIM_SANDBOX_DIR");
    std::string base = (sb && sb[0]) ? std::string(sb) : "/tmp/hapsim_sandbox";
    while (base.size() > 1 && base.back() == '/') base.pop_back();
    if (p.rfind("/data/storage/el1/", 0) == 0 || p.rfind("/data/storage/el2/", 0) == 0) {
      std::string alt = base + "/.idea/previewer/" + p.substr(14);
      if (stat(alt.c_str(), &st) == 0) {
        out_host = alt;
        return true;
      }
    }
    return true;
  }
  // 允许已在当前沙箱或 /tmp 下的真实路径（拒绝 .. 穿越）
  if (p.find("..") != std::string::npos) return false;
  if (p[0] == '/') {
    out_host = p;
    return true;
  }
  return false;
}

static napi_value napi_storage_unzip_file_sync(napi_env env, napi_callback_info info) {
  napi_value obj = nullptr;
  g_napi.create_object(env, &obj);
  auto finish = [&](bool ok, int32_t files, const char *err) {
    napi_value vok = nullptr, vfiles = nullptr;
    g_napi.get_boolean(env, ok, &vok);
    g_napi.create_int32(env, files, &vfiles);
    g_napi.set_named_property(env, obj, "ok", vok);
    g_napi.set_named_property(env, obj, "files", vfiles);
    if (err && err[0]) g_napi.set_named_property(env, obj, "error", make_js_string(env, err));
    return obj;
  };

  size_t argc = 2;
  napi_value argv[2] = {nullptr, nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 2) {
    return finish(false, 0, "missing src/dst");
  }
  std::string src_raw, dst_raw, src_host, dst_host;
  if (!js_to_string(env, argv[0], src_raw) || !js_to_string(env, argv[1], dst_raw)) {
    return finish(false, 0, "invalid path args");
  }
  if (!resolve_sandbox_or_host_zip_path(src_raw, src_host) ||
      !resolve_sandbox_or_host_zip_path(dst_raw, dst_host)) {
    return finish(false, 0, "unsafe or unmapped path");
  }

  std::vector<uint8_t> zbuf;
  if (!read_file_bytes_limited(src_host, zbuf) || zbuf.size() < 22) {
    return finish(false, 0, "failed to read zip file");
  }

  // 从末尾向前查找 EOCD (0x06054b50)
  size_t max_back = std::min<size_t>(zbuf.size(), 65557);
  size_t eocd_pos = std::string::npos;
  for (size_t off = 22; off <= max_back; off++) {
    size_t pos = zbuf.size() - off;
    if (rd_le32(zbuf.data() + pos) == 0x06054b50U) {
      eocd_pos = pos;
      break;
    }
  }
  if (eocd_pos == std::string::npos) return finish(false, 0, "zip EOCD not found");

  uint16_t num_entries = rd_le16(zbuf.data() + eocd_pos + 10);
  uint32_t cd_size = rd_le32(zbuf.data() + eocd_pos + 12);
  uint32_t cd_off = rd_le32(zbuf.data() + eocd_pos + 16);
  if (static_cast<size_t>(cd_off) + static_cast<size_t>(cd_size) > zbuf.size()) {
    return finish(false, 0, "corrupt zip central directory");
  }

  mkdirs_p(dst_host);
  size_t cur = cd_off;
  int32_t extracted = 0;

  for (uint16_t idx = 0; idx < num_entries; idx++) {
    if (cur + 46 > zbuf.size() || rd_le32(zbuf.data() + cur) != 0x02014b50U) break;
    uint16_t method = rd_le16(zbuf.data() + cur + 10);
    uint32_t comp_sz = rd_le32(zbuf.data() + cur + 20);
    uint32_t uncomp_sz = rd_le32(zbuf.data() + cur + 24);
    uint16_t name_len = rd_le16(zbuf.data() + cur + 28);
    uint16_t extra_len = rd_le16(zbuf.data() + cur + 30);
    uint16_t comm_len = rd_le16(zbuf.data() + cur + 32);
    uint32_t lfh_off = rd_le32(zbuf.data() + cur + 42);
    if (cur + 46 + name_len + extra_len + comm_len > zbuf.size()) break;

    std::string raw_name(reinterpret_cast<const char *>(zbuf.data() + cur + 46), name_len);
    cur += 46 + name_len + extra_len + comm_len;

    bool is_dir = (!raw_name.empty() && (raw_name.back() == '/' || raw_name.back() == '\\'));
    std::string clean_rel;
    if (!sanitize_zip_entry_path(raw_name, clean_rel)) continue;
    std::string full_out = dst_host + "/" + clean_rel;

    if (is_dir) {
      mkdirs_p(full_out);
      continue;
    }
    if (static_cast<size_t>(lfh_off) + 30 > zbuf.size() ||
        rd_le32(zbuf.data() + lfh_off) != 0x04034b50U) {
      continue;
    }
    uint16_t l_name_len = rd_le16(zbuf.data() + lfh_off + 26);
    uint16_t l_extra_len = rd_le16(zbuf.data() + lfh_off + 28);
    size_t data_off = static_cast<size_t>(lfh_off) + 30 + l_name_len + l_extra_len;
    if (data_off + comp_sz > zbuf.size() || uncomp_sz > 64 * 1024 * 1024) continue;

    size_t sl = full_out.rfind('/');
    if (sl != std::string::npos) mkdirs_p(full_out.substr(0, sl));

    std::vector<uint8_t> out_bytes;
    if (method == 0) {
      if (comp_sz > 0) {
        out_bytes.assign(zbuf.data() + data_off, zbuf.data() + data_off + comp_sz);
      }
    } else if (method == 8) {
      if (comp_sz > 0) {
        // Streaming chunked raw DEFLATE inflate: handles 0-byte deflated entries (e.g. RFC 1951
        // 2-byte empty stream 0x03 0x00 where uncomp_sz == 0 would otherwise pass next_out=NULL
        // and fail with Z_STREAM_ERROR) as well as archives with uncomp_sz == 0 / data descriptors.
        static constexpr size_t kMaxEntryOut = 64 * 1024 * 1024;
        z_stream zs;
        memset(&zs, 0, sizeof(zs));
        zs.next_in = const_cast<Bytef *>(reinterpret_cast<const Bytef *>(zbuf.data() + data_off));
        zs.avail_in = static_cast<uInt>(comp_sz);
        if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) continue;
        uint8_t chunk[16384];
        int rc = Z_OK;
        bool ok_inflate = true;
        if (uncomp_sz > 0 && uncomp_sz <= kMaxEntryOut) {
          out_bytes.reserve(uncomp_sz);
        }
        while (rc != Z_STREAM_END) {
          zs.next_out = chunk;
          zs.avail_out = static_cast<uInt>(sizeof(chunk));
          rc = inflate(&zs, Z_NO_FLUSH);
          size_t have = sizeof(chunk) - zs.avail_out;
          if (have > 0) {
            if (out_bytes.size() + have > kMaxEntryOut) {
              ok_inflate = false;
              break;
            }
            out_bytes.insert(out_bytes.end(), chunk, chunk + have);
          }
          if (rc == Z_STREAM_END) break;
          if (rc != Z_OK) {
            // Z_BUF_ERROR after all input consumed with 0 remaining output on empty stream
            if (rc == Z_BUF_ERROR && zs.avail_in == 0 && uncomp_sz == 0 && out_bytes.empty()) {
              break;
            }
            ok_inflate = false;
            break;
          }
        }
        inflateEnd(&zs);
        if (!ok_inflate) continue;
      }
    } else {
      continue;
    }

    FILE *fp = fopen(full_out.c_str(), "wb");
    if (!fp) continue;
    bool w_ok = out_bytes.empty() || (fwrite(out_bytes.data(), 1, out_bytes.size(), fp) == out_bytes.size());
    fclose(fp);
    if (w_ok) extracted++;
  }
  return finish(true, extracted, nullptr);
}

static void collect_files_for_zip(const std::string &root, const std::string &rel,
                                  std::vector<std::pair<std::string, std::string>> &out) {
  std::string full = rel.empty() ? root : (root + "/" + rel);
  struct stat st;
  if (stat(full.c_str(), &st) != 0) return;
  if (S_ISREG(st.st_mode)) {
    std::string name = rel;
    if (name.empty()) {
      size_t sl = root.rfind('/');
      name = (sl == std::string::npos) ? root : root.substr(sl + 1);
    }
    out.emplace_back(full, name);
    return;
  }
  if (S_ISDIR(st.st_mode)) {
    DIR *dp = opendir(full.c_str());
    if (!dp) return;
    struct dirent *ent = nullptr;
    while ((ent = readdir(dp)) != nullptr) {
      if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
      std::string next_rel = rel.empty() ? std::string(ent->d_name) : (rel + "/" + ent->d_name);
      collect_files_for_zip(root, next_rel, out);
    }
    closedir(dp);
  }
}

static napi_value napi_storage_zip_file_sync(napi_env env, napi_callback_info info) {
  napi_value vf = nullptr, vt = nullptr;
  g_napi.get_boolean(env, false, &vf);
  g_napi.get_boolean(env, true, &vt);

  size_t argc = 2;
  napi_value argv[2] = {nullptr, nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 2) return vf;
  std::string src_raw, dst_raw, src_host, dst_host;
  if (!js_to_string(env, argv[0], src_raw) || !js_to_string(env, argv[1], dst_raw)) return vf;
  if (!resolve_sandbox_or_host_zip_path(src_raw, src_host) ||
      !resolve_sandbox_or_host_zip_path(dst_raw, dst_host)) {
    return vf;
  }

  std::vector<std::pair<std::string, std::string>> items;
  collect_files_for_zip(src_host, "", items);
  if (items.empty()) return vf;

  std::vector<uint8_t> out;
  struct CdEntry {
    std::string name;
    uint32_t crc;
    uint32_t comp_sz;
    uint32_t uncomp_sz;
    uint32_t lfh_off;
    uint16_t method;
  };
  std::vector<CdEntry> cd;

  for (const auto &it : items) {
    std::vector<uint8_t> raw;
    if (!read_file_bytes_limited(it.first, raw)) continue;
    uint32_t crc = static_cast<uint32_t>(crc32(0L, raw.data(), static_cast<uInt>(raw.size())));

    std::vector<uint8_t> comp(compressBound(raw.size()) + 16, 0);
    uint16_t method = 8;
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    bool deflated = false;
    if (!raw.empty() && deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK) {
      zs.next_in = reinterpret_cast<Bytef *>(raw.data());
      zs.avail_in = static_cast<uInt>(raw.size());
      zs.next_out = reinterpret_cast<Bytef *>(comp.data());
      zs.avail_out = static_cast<uInt>(comp.size());
      if (deflate(&zs, Z_FINISH) == Z_STREAM_END) {
        comp.resize(zs.total_out);
        deflated = true;
      }
      deflateEnd(&zs);
    }
    if (!deflated) {
      method = 0;
      comp = raw;
    }

    uint32_t lfh_off = static_cast<uint32_t>(out.size());
    wr_le32(out, 0x04034b50U);
    wr_le16(out, 20);
    wr_le16(out, 0);
    wr_le16(out, method);
    wr_le16(out, 0);
    wr_le16(out, 0);
    wr_le32(out, crc);
    wr_le32(out, static_cast<uint32_t>(comp.size()));
    wr_le32(out, static_cast<uint32_t>(raw.size()));
    wr_le16(out, static_cast<uint16_t>(it.second.size()));
    wr_le16(out, 0);
    out.insert(out.end(), it.second.begin(), it.second.end());
    out.insert(out.end(), comp.begin(), comp.end());

    cd.push_back({it.second, crc, static_cast<uint32_t>(comp.size()),
                  static_cast<uint32_t>(raw.size()), lfh_off, method});
  }

  uint32_t cd_off = static_cast<uint32_t>(out.size());
  for (const auto &e : cd) {
    wr_le32(out, 0x02014b50U);
    wr_le16(out, 20);
    wr_le16(out, 20);
    wr_le16(out, 0);
    wr_le16(out, e.method);
    wr_le16(out, 0);
    wr_le16(out, 0);
    wr_le32(out, e.crc);
    wr_le32(out, e.comp_sz);
    wr_le32(out, e.uncomp_sz);
    wr_le16(out, static_cast<uint16_t>(e.name.size()));
    wr_le16(out, 0);
    wr_le16(out, 0);
    wr_le16(out, 0);
    wr_le16(out, 0);
    wr_le32(out, 0);
    wr_le32(out, e.lfh_off);
    out.insert(out.end(), e.name.begin(), e.name.end());
  }
  uint32_t cd_sz = static_cast<uint32_t>(out.size()) - cd_off;
  wr_le32(out, 0x06054b50U);
  wr_le16(out, 0);
  wr_le16(out, 0);
  wr_le16(out, static_cast<uint16_t>(cd.size()));
  wr_le16(out, static_cast<uint16_t>(cd.size()));
  wr_le32(out, cd_sz);
  wr_le32(out, cd_off);
  wr_le16(out, 0);

  size_t sl = dst_host.rfind('/');
  if (sl != std::string::npos) mkdirs_p(dst_host.substr(0, sl));
  FILE *fp = fopen(dst_host.c_str(), "wb");
  if (!fp) return vf;
  bool ok = fwrite(out.data(), 1, out.size(), fp) == out.size();
  fclose(fp);
  return ok ? vt : vf;
}

// 只读环境变量查询（严格限定 HAPSIM_* 前缀白名单，杜绝向 App 暴露宿主机敏感环境变量）
static napi_value napi_storage_get_env(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1 || !argv[0]) {
    return make_js_string(env, "");
  }
  std::string key;
  if (!js_to_string(env, argv[0], key)) return make_js_string(env, "");
  if (key.size() <= 7 || key.size() > 128 || key.compare(0, 7, "HAPSIM_") != 0) {
    return make_js_string(env, "");
  }
  for (char c : key) {
    if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) {
      return make_js_string(env, "");
    }
  }
  const char *val = getenv(key.c_str());
  return make_js_string(env, val ? val : "");
}

// 通用 App 生命周期退出/重启支持（仅供 ApplicationContext.restartApp / killAllProcesses / terminateSelf）
// code == 75 表示 App 请求原地重启，code == 0 表示正常退出；延迟 150ms 让 JS Promise/MMKV 刷盘后再 _exit。
static std::atomic<bool> g_exit_scheduled{false};
static napi_value napi_storage_exit_process(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  int32_t code = 0;
  if (g_napi.get_cb_info(env, info, &argc, argv, nullptr, nullptr) == napi_ok && argc >= 1 && argv[0]) {
    int32_t v = 0;
    if (g_napi.get_value_int32(env, argv[0], &v) == napi_ok) {
      code = (v == 75) ? 75 : 0;
    }
  }
  napi_value vt = nullptr;
  g_napi.get_boolean(env, true, &vt);
  bool expected = false;
  if (g_exit_scheduled.compare_exchange_strong(expected, true)) {
    fprintf(stderr, "[hapsim-bridge] app requested process exit (code=%d)\n", code);
    fflush(stderr);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(150 * NSEC_PER_MSEC)),
                   dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                     fflush(nullptr);
                     _exit(code);
                   });
  }
  return vt;
}

static ohos_napi_value hapsim_storage_init(ohos_napi_env env_ptr, ohos_napi_value exports_ptr) {
  napi_env env = reinterpret_cast<napi_env>(env_ptr);
  napi_value exports = reinterpret_cast<napi_value>(exports_ptr);
  hapsim_nav_set_main_env(env);
  hapsim_ensure_nav_route_installed();
  if (!ensure_napi_api()) return exports_ptr;

  napi_property_descriptor descs[] = {
      {"readFileSync", nullptr, napi_storage_read_file_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"writeFileSync", nullptr, napi_storage_write_file_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"deleteFileSync", nullptr, napi_storage_delete_file_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"listFilesSync", nullptr, napi_storage_list_files_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"readRawFileSync", nullptr, napi_storage_read_rawfile_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"listRawFilesSync", nullptr, napi_storage_list_rawfiles_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"fsMkdirSync", nullptr, napi_storage_fs_mkdir_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"fsWriteBytesSync", nullptr, napi_storage_fs_write_bytes_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"fsReadBytesSync", nullptr, napi_storage_fs_read_bytes_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"fsStatSync", nullptr, napi_storage_fs_stat_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"fsUnlinkSync", nullptr, napi_storage_fs_unlink_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"fsRenameSync", nullptr, napi_storage_fs_rename_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"fsListDirSync", nullptr, napi_storage_fs_list_dir_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"resGetStringSync", nullptr, napi_storage_res_get_string_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"resGetStringArraySync", nullptr, napi_storage_res_get_strarray_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"resGetPluralStringSync", nullptr, napi_storage_res_get_plural_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"resGetMediaBytesSync", nullptr, napi_storage_res_get_media_bytes_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"resGetColorSync", nullptr, napi_storage_res_get_color_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"resGetNumberSync", nullptr, napi_storage_res_get_number_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"resGetBooleanSync", nullptr, napi_storage_res_get_boolean_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"unzipFileSync", nullptr, napi_storage_unzip_file_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"zipFileSync", nullptr, napi_storage_zip_file_sync, nullptr, nullptr, nullptr, 0, nullptr},
      {"getEnv", nullptr, napi_storage_get_env, nullptr, nullptr, nullptr, 0, nullptr},
      {"exitProcess", nullptr, napi_storage_exit_process, nullptr, nullptr, nullptr, 0, nullptr},
  };
  g_napi.define_properties(env, exports, sizeof(descs) / sizeof(descs[0]), descs);
  return exports_ptr;
}

static OhosNapiModule g_hapsim_net_mod = {
    1, 0, "", hapsim_net_init, "hapsim_net", nullptr, {nullptr, nullptr, nullptr, nullptr}};
static OhosNapiModule g_hapsim_net_mod_def = {
    1, 0, "", hapsim_net_init, "default/hapsim_net", nullptr, {nullptr, nullptr, nullptr, nullptr}};

static OhosNapiModule g_hapsim_storage_mod = {
    1, 0, "", hapsim_storage_init, "hapsim_storage", nullptr, {nullptr, nullptr, nullptr, nullptr}};
static OhosNapiModule g_hapsim_storage_mod_def = {
    1, 0, "", hapsim_storage_init, "default/hapsim_storage", nullptr, {nullptr, nullptr, nullptr, nullptr}};

}  // namespace

// ============================================================================
// 9. 公开 C 导出（供 libhapsim_elf.dylib 实现 OH_ResourceManager_GetMedia* / GetString*）
// ============================================================================
extern "C" __attribute__((visibility("default")))
int hapsim_res_get_media_by_name(const char *name, uint8_t **out_data, size_t *out_len) {
  if (!name || !name[0] || !out_data || !out_len) return -1;
  std::string rname = normalize_res_name(name);
  if (rname.empty()) return -1;

  std::vector<uint8_t> bytes;
  bool ok = false;
  pthread_mutex_lock(&g_resmgr_mu);
  void *rm = ensure_app_resmgr_locked();
  if (rm) {
    size_t len = 0;
    std::unique_ptr<uint8_t[]> buf;
    if (ohos_res_get_media_data_by_name(rm, rname.c_str(), len, buf, 0) == 0 && buf && len > 0) {
      bytes.assign(buf.get(), buf.get() + len);
      ok = true;
    }
    if (!ok) {
      std::string mpath;
      if (ohos_res_get_media_by_name(rm, rname.c_str(), mpath, 0) == 0 && !mpath.empty()) {
        ok = read_file_bytes_limited(mpath, bytes);
      }
    }
    if (!ok) {
      static const char *kExts[] = {".png", ".jpg", ".jpeg", ".webp", ".svg", ".gif", ""};
      for (const auto &md : g_app_module_dirs) {
        for (const char *ext : kExts) {
          std::string cand = md + "/resources/base/media/" + rname + ext;
          if (read_file_bytes_limited(cand, bytes)) {
            ok = true;
            break;
          }
        }
        if (ok) break;
      }
    }
  }
  pthread_mutex_unlock(&g_resmgr_mu);
  if (!ok || bytes.empty()) return -1;

  auto *copy = static_cast<uint8_t *>(malloc(bytes.size()));
  if (!copy) return -1;
  memcpy(copy, bytes.data(), bytes.size());
  *out_data = copy;
  *out_len = bytes.size();
  return 0;
}

extern "C" __attribute__((visibility("default")))
int hapsim_res_get_media_by_id(uint32_t res_id, uint8_t **out_data, size_t *out_len) {
  if (res_id == 0 || res_id == 0xFFFFFFFFU || !out_data || !out_len) return -1;
  std::vector<uint8_t> bytes;
  bool ok = false;
  pthread_mutex_lock(&g_resmgr_mu);
  void *rm = ensure_app_resmgr_locked();
  if (rm) {
    size_t len = 0;
    std::unique_ptr<uint8_t[]> buf;
    if (ohos_res_get_media_data_by_id(rm, res_id, len, buf, 0) == 0 && buf && len > 0) {
      bytes.assign(buf.get(), buf.get() + len);
      ok = true;
    }
    if (!ok) {
      std::string mpath;
      if (ohos_res_get_media_by_id(rm, res_id, mpath, 0) == 0 && !mpath.empty()) {
        ok = read_file_bytes_limited(mpath, bytes);
      }
    }
  }
  pthread_mutex_unlock(&g_resmgr_mu);
  if (!ok || bytes.empty()) return -1;

  auto *copy = static_cast<uint8_t *>(malloc(bytes.size()));
  if (!copy) return -1;
  memcpy(copy, bytes.data(), bytes.size());
  *out_data = copy;
  *out_len = bytes.size();
  return 0;
}

extern "C" __attribute__((visibility("default")))
int hapsim_res_get_string_by_name(const char *name, char **out_str) {
  if (!name || !name[0] || !out_str) return -1;
  std::string rname = normalize_res_name(name);
  if (rname.empty()) return -1;
  std::string val;
  bool ok = false;
  pthread_mutex_lock(&g_resmgr_mu);
  void *rm = ensure_app_resmgr_locked();
  if (rm && ohos_res_get_string_by_name(rm, rname.c_str(), val) == 0) ok = true;
  pthread_mutex_unlock(&g_resmgr_mu);
  if (!ok) return -1;
  char *copy = strdup(val.c_str());
  if (!copy) return -1;
  *out_str = copy;
  return 0;
}

extern "C" __attribute__((visibility("default")))
int hapsim_res_get_string_by_id(uint32_t res_id, char **out_str) {
  if (res_id == 0 || res_id == 0xFFFFFFFFU || !out_str) return -1;
  std::string val;
  bool ok = false;
  pthread_mutex_lock(&g_resmgr_mu);
  void *rm = ensure_app_resmgr_locked();
  if (rm && ohos_res_get_string_by_id(rm, res_id, val) == 0) ok = true;
  pthread_mutex_unlock(&g_resmgr_mu);
  if (!ok) return -1;
  char *copy = strdup(val.c_str());
  if (!copy) return -1;
  *out_str = copy;
  return 0;
}

extern "C" void hapsim_register_net_and_storage_modules(void) {
  if (!ensure_napi_api() || !g_napi.module_register) return;
  g_napi.module_register(&g_hapsim_net_mod);
  g_napi.module_register(&g_hapsim_net_mod_def);
  g_napi.module_register(&g_hapsim_storage_mod);
  g_napi.module_register(&g_hapsim_storage_mod_def);
  fprintf(stderr, "[hapsim-bridge] registered built-in NAPI modules: hapsim_net, hapsim_storage\n");
}
