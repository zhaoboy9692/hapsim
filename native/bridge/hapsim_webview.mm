// hapsim_webview.mm - 原生 macOS WKWebView 双向桥接与离屏合成引擎 (内置 NAPI `hapsim_webview`)
//
// 双模式自动无缝切换：
// 1. GUI 原生浮层模式（当宿主通过环境变量 `HAPSIM_WEBVIEW_SOCK` 提供双向 JSON-Lines Unix Socket）：
//    - 严格按宿主协议收发 JSON-Lines (`create`/`setFrame`/`setVisible`/`loadUrl`/`loadHtml`/
//      `evalJs`/`setCookie`/`setUserAgent`/`registerJsProxy`/`jsProxyResult`/`nav`/`destroy`),
//      并接收 `loadIntercept`/`pageBegin`/`pageEnd`/`progress`/`title`/`error`/`evalResult`/`jsProxy`；
//    - 复用 hapsim_video 的 ViewStackProcessor -> RSNode + GetTotalMatrix 自动像素级追踪
//      ArkUI Web 占位节点的真实物理屏幕矩形 `[x, y, w, h]` 并自动推送 `setFrame` 给宿主原生浮层。
// 2. Headless / 独立进程内离屏 WKWebView 模式（当 `HAPSIM_WEBVIEW_SOCK` 未设置时自动激活）：
//    - 利用 Previewer 主线程每 1ms 调用 glfwPollEvents() 泵 NSRunLoop 的天然优势，
//      在离屏无边框 NSWindow 中托管真 macOS WebKit.framework `WKWebView`；
//    - 通过 `takeSnapshotWithConfiguration:` 抓取 RGBA8888 真网页帧并经 `hapsim_video_submit_frame`
//      原位合成到绑定的 ArkUI RSNode；
//    - 通过 `hapsim_video_set_pointer_observer` 接收点击与连续拖拽（穿透跨域 iframe 滑块验证），
//      保证 `--headless` 自动化与 `serve` 浏览器同样能看到并操作真实网页！

#import <Cocoa/Cocoa.h>
#import <WebKit/WebKit.h>

#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "../elf/ohos_elf.h"

extern "C" {
typedef void (*HapsimVideoRectObserver)(uint64_t surface_id, float x, float y, float w, float h);
typedef void (*HapsimVideoDrawObserver)(uint64_t surface_id, float x, float y, float w, float h, int64_t now_ns);
typedef void (*HapsimVideoOccludeObserver)(uint64_t surface_id, int64_t now_ns);
typedef bool (*HapsimVideoPointerObserver)(uint64_t surface_id, int32_t type, float local_x,
                                           float local_y, float screen_x, float screen_y);
void hapsim_video_set_rect_observer(HapsimVideoRectObserver cb);
void hapsim_video_set_draw_observer(HapsimVideoDrawObserver cb);
void hapsim_video_set_occlude_observer(HapsimVideoOccludeObserver cb);
int64_t hapsim_video_get_last_rs_activity_ns(void);
void hapsim_video_request_surface_refresh(uint64_t surface_id);
int hapsim_video_is_surface_occluded(uint64_t surface_id);
void hapsim_video_set_pointer_observer(HapsimVideoPointerObserver cb);
uint64_t hapsim_video_alloc_surface_id_c(void);
uint64_t hapsim_video_bind_current_frame_node(uint64_t surface_id, int32_t init_w, int32_t init_h);
void hapsim_video_unbind_surface(uint64_t surface_id);
int hapsim_video_submit_frame(uint64_t surface_id, const uint8_t *rgba,
                              int32_t width, int32_t height, int32_t stride,
                              int64_t timestamp_ns);
void hapsim_nav_set_main_env(void *env);
void hapsim_ensure_nav_route_installed(void);
}

// ============================================================================
// 1. NAPI 动态绑定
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

enum { napi_ok = 0 };
enum {
  napi_undefined = 0,
  napi_null = 1,
  napi_boolean = 2,
  napi_number = 3,
  napi_string = 4,
  napi_object = 6,
  napi_function = 7,
};
enum { napi_tsfn_nonblocking = 0, napi_tsfn_blocking = 1 };
enum { napi_tsfn_release = 0 };

struct WvNapiPropDesc {
  const char *utf8name;
  napi_value name;
  napi_callback method;
  napi_callback getter;
  napi_callback setter;
  napi_value value;
  uint32_t attributes;
  void *data;
};

struct WvNapiApi {
  bool ready = false;
  void (*module_register)(OhosNapiModule *) = nullptr;
  napi_status (*define_properties)(napi_env, napi_value, size_t, const WvNapiPropDesc *) = nullptr;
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

static WvNapiApi g_wn;

template <typename T>
static bool wv_load_sym(T &out, const char *name) {
  out = reinterpret_cast<T>(dlsym(RTLD_DEFAULT, name));
  return out != nullptr;
}

static bool ensure_wv_napi() {
  if (g_wn.ready) return true;
  bool ok = true;
  ok &= wv_load_sym(g_wn.module_register, "napi_module_register");
  ok &= wv_load_sym(g_wn.define_properties, "napi_define_properties");
  ok &= wv_load_sym(g_wn.get_cb_info, "napi_get_cb_info");
  ok &= wv_load_sym(g_wn.typeof_fn, "napi_typeof");
  ok &= wv_load_sym(g_wn.get_undefined, "napi_get_undefined");
  ok &= wv_load_sym(g_wn.get_null, "napi_get_null");
  ok &= wv_load_sym(g_wn.get_boolean, "napi_get_boolean");
  ok &= wv_load_sym(g_wn.get_value_bool, "napi_get_value_bool");
  ok &= wv_load_sym(g_wn.get_value_int32, "napi_get_value_int32");
  ok &= wv_load_sym(g_wn.get_value_double, "napi_get_value_double");
  ok &= wv_load_sym(g_wn.get_value_string_utf8, "napi_get_value_string_utf8");
  ok &= wv_load_sym(g_wn.create_string_utf8, "napi_create_string_utf8");
  ok &= wv_load_sym(g_wn.create_int32, "napi_create_int32");
  ok &= wv_load_sym(g_wn.create_double, "napi_create_double");
  ok &= wv_load_sym(g_wn.create_object, "napi_create_object");
  ok &= wv_load_sym(g_wn.create_array_with_length, "napi_create_array_with_length");
  ok &= wv_load_sym(g_wn.set_named_property, "napi_set_named_property");
  ok &= wv_load_sym(g_wn.get_named_property, "napi_get_named_property");
  ok &= wv_load_sym(g_wn.get_property_names, "napi_get_property_names");
  ok &= wv_load_sym(g_wn.get_array_length, "napi_get_array_length");
  ok &= wv_load_sym(g_wn.get_element, "napi_get_element");
  ok &= wv_load_sym(g_wn.set_element, "napi_set_element");
  ok &= wv_load_sym(g_wn.get_property, "napi_get_property");
  ok &= wv_load_sym(g_wn.create_reference, "napi_create_reference");
  ok &= wv_load_sym(g_wn.delete_reference, "napi_delete_reference");
  ok &= wv_load_sym(g_wn.get_reference_value, "napi_get_reference_value");
  ok &= wv_load_sym(g_wn.call_function, "napi_call_function");
  ok &= wv_load_sym(g_wn.create_promise, "napi_create_promise");
  ok &= wv_load_sym(g_wn.resolve_deferred, "napi_resolve_deferred");
  ok &= wv_load_sym(g_wn.reject_deferred, "napi_reject_deferred");
  ok &= wv_load_sym(g_wn.create_threadsafe_function, "napi_create_threadsafe_function");
  ok &= wv_load_sym(g_wn.call_threadsafe_function, "napi_call_threadsafe_function");
  ok &= wv_load_sym(g_wn.release_threadsafe_function, "napi_release_threadsafe_function");
  g_wn.ready = ok;
  return ok;
}

static bool wv_to_str(napi_env env, napi_value val, std::string &out) {
  if (!val) return false;
  int t = napi_undefined;
  if (g_wn.typeof_fn(env, val, &t) != napi_ok || t != napi_string) return false;
  size_t len = 0;
  if (g_wn.get_value_string_utf8(env, val, nullptr, 0, &len) != napi_ok) return false;
  out.resize(len);
  size_t copied = 0;
  if (len > 0) {
    if (g_wn.get_value_string_utf8(env, val, &out[0], len + 1, &copied) != napi_ok) return false;
    out.resize(copied);
  }
  return true;
}

static napi_value wv_mk_str(napi_env env, const std::string &s) {
  napi_value v = nullptr;
  g_wn.create_string_utf8(env, s.data(), s.size(), &v);
  return v;
}

static bool wv_opt_prop(napi_env env, napi_value obj, const char *k, napi_value &out) {
  out = nullptr;
  if (g_wn.get_named_property(env, obj, k, &out) != napi_ok || !out) return false;
  int t = napi_undefined;
  if (g_wn.typeof_fn(env, out, &t) != napi_ok) return false;
  return (t != napi_undefined && t != napi_null);
}

static int64_t wv_monotonic_ns() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
}

static NSString *to_nsstr(const std::string &s) {
  return [[NSString alloc] initWithBytes:s.data() length:s.size() encoding:NSUTF8StringEncoding] ?: @"";
}

static std::string from_nsstr(NSString *s) {
  if (!s) return "";
  const char *p = [s UTF8String];
  return p ? std::string(p) : std::string();
}

static napi_value objc_json_to_napi(napi_env env, id obj) {
  napi_value undef = nullptr, null_val = nullptr;
  g_wn.get_undefined(env, &undef);
  g_wn.get_null(env, &null_val);
  if (!obj || obj == [NSNull null]) return null_val;
  if ([obj isKindOfClass:[NSString class]]) {
    return wv_mk_str(env, from_nsstr((NSString *)obj));
  }
  if ([obj isKindOfClass:[NSNumber class]]) {
    NSNumber *num = (NSNumber *)obj;
    if (CFGetTypeID((__bridge CFTypeRef)num) == CFBooleanGetTypeID()) {
      napi_value b = nullptr;
      g_wn.get_boolean(env, [num boolValue], &b);
      return b;
    }
    napi_value d = nullptr;
    g_wn.create_double(env, [num doubleValue], &d);
    return d;
  }
  if ([obj isKindOfClass:[NSArray class]]) {
    NSArray *arr = (NSArray *)obj;
    napi_value out = nullptr;
    g_wn.create_array_with_length(env, arr.count, &out);
    for (NSUInteger i = 0; i < arr.count; i++) {
      g_wn.set_element(env, out, static_cast<uint32_t>(i), objc_json_to_napi(env, arr[i]));
    }
    return out;
  }
  if ([obj isKindOfClass:[NSDictionary class]]) {
    NSDictionary *dict = (NSDictionary *)obj;
    napi_value out = nullptr;
    g_wn.create_object(env, &out);
    for (id k in dict) {
      if (![k isKindOfClass:[NSString class]]) continue;
      std::string ks = from_nsstr((NSString *)k);
      g_wn.set_named_property(env, out, ks.c_str(), objc_json_to_napi(env, dict[k]));
    }
    return out;
  }
  return wv_mk_str(env, from_nsstr([obj description]));
}

}  // namespace

// ============================================================================
// 2. 离屏 WKWebView 代理与状态管理
// ============================================================================
struct WebViewInstance;
static void deliver_wv_event(const std::shared_ptr<WebViewInstance> &inst,
                             const std::string &event_type, NSDictionary *payload);
static void capture_offscreen_snapshot(std::shared_ptr<WebViewInstance> inst);

@interface HapsimOffscreenWebDelegate : NSObject <WKNavigationDelegate, WKUIDelegate, WKScriptMessageHandler>
@property (nonatomic, assign) int32_t webId;
@property (nonatomic, assign) BOOL snapshotInFlight;
@property (nonatomic, assign) int pendingSnapshots;
@property (nonatomic, strong) NSTimer *pollTimer;
@end

// 跨桥 C ABI：对接 libhapsim_elf.dylib 的 OH_ArkWeb_GetNativeAPI / OH_NativeArkWeb_RegisterAsyncThreadJavaScriptProxy
// OhosArkWebEvalDoneCb / OhosArkWebHostBridge 定义在 ../elf/ohos_elf.h
typedef void (*OhosArkWebSetHostBridgeFn)(const OhosArkWebHostBridge *bridge);
typedef int (*OhosArkWebDispatchNativeProxyFn)(const char *web_tag, const char *obj_name,
                                               const char *method_name, const char *args_json,
                                               char *out_buf, size_t out_cap);

static OhosArkWebDispatchNativeProxyFn g_elf_arkweb_dispatch_proxy = nullptr;

struct EvalPending {
  napi_threadsafe_function tsfn = nullptr;
  napi_ref cb_ref = nullptr;
  napi_deferred deferred = nullptr;
  std::string script_preview;
  // Native C++ ArkWeb callback (used when invoked via OH_ArkWeb_GetNativeAPI->runJavaScript)
  OhosArkWebEvalDoneCb native_cb = nullptr;
  void *native_ud = nullptr;
  std::string native_web_tag;
};

struct PendingNativeProxy {
  std::string obj_name;
  std::vector<std::string> methods;
  bool is_sync = true;
};

struct PendingNativeEval {
  std::string code;
  OhosArkWebEvalDoneCb done_cb = nullptr;
  void *user_data = nullptr;
};

struct EvalDeliverData {
  bool ok = false;
  std::string result;
  std::string error;
  napi_ref cb_ref = nullptr;
  napi_deferred deferred = nullptr;
};

struct WvEventDeliverData {
  std::string event_type;
  std::string json_payload;
};

struct WebViewInstance {
  int32_t web_id = 0;
  uint64_t surface_id = 0;
  uint64_t rs_node_id = 0;
  float x = 0.0f;
  float y = 0.0f;
  float w = 1080.0f;
  float h = 2100.0f;
  float dpr = 3.0f;
  bool visible = true;        // JS 侧逻辑可见性（create/setVisible）
  bool ipc_visible = false;   // 实际已同步给宿主 GUI WKWebView 浮层的可见状态
  bool hidden_by_overlay = false; // 因上层 ArkUI 弹窗/半透明蒙层自动退避隐藏
  bool rs_ever_drawn = false; // 绑定的 RSNode 是否已在主窗口渲染树真实绘制过
  bool in_viewport = false;   // 最近一次 RSNode 绘制矩形是否落入当前屏幕视口
  bool destroyed = false;
  bool has_synced_frame = false;
  int64_t last_rs_draw_ns = 0;
  int settle_refresh_count = 0;
  int64_t last_settle_refresh_ns = 0;
  std::string current_url;
  std::string current_ua;
  std::string web_tag;
  std::unordered_set<std::string> native_proxy_objs;

  pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  napi_threadsafe_function event_tsfn = nullptr;

  // 模式 B (Headless 离屏 WKWebView) 对象（仅在主线程访问）
  NSWindow *offscreen_win = nil;
  WKWebView *wk_view = nil;
  HapsimOffscreenWebDelegate *delegate = nil;

  ~WebViewInstance() {
    pthread_mutex_destroy(&mu);
  }
};

struct SyncPromptPending {
  int32_t web_id = 0;
  void (^completion)(NSString *) = nil;
};

static pthread_mutex_t g_wv_mu = PTHREAD_MUTEX_INITIALIZER;
static std::unordered_map<int32_t, std::shared_ptr<WebViewInstance>> g_wv_by_id;
static std::unordered_map<uint64_t, int32_t> g_wv_by_surface;
static std::unordered_map<std::string, int32_t> g_wv_by_tag;
static std::unordered_map<std::string, std::vector<PendingNativeProxy>> g_pending_native_proxies;
static std::unordered_map<std::string, std::vector<PendingNativeProxy>> g_registered_native_proxies;
static std::unordered_map<std::string, std::vector<PendingNativeEval>> g_pending_native_evals;
static std::unordered_map<int32_t, EvalPending> g_eval_pending;
static std::unordered_map<int32_t, SyncPromptPending> g_sync_prompt_pending;  // 主线程专用
static std::unordered_map<std::string, std::string> g_cookie_cache;
static std::atomic<int32_t> g_next_web_id{1};
static std::atomic<int32_t> g_next_eval_req_id{1};
static std::atomic<int32_t> g_next_proxy_call_id{1};

// 模式 A (Host Unix Socket) 状态
static pthread_mutex_t g_ipc_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_ipc_fd = -1;
static bool g_ipc_attempted = false;
static bool g_ipc_mode = false;
static bool g_ipc_reader_started = false;
static bool g_vis_watchdog_started = false;
static std::string g_ipc_sock_path;

static std::shared_ptr<WebViewInstance> find_wv(int32_t web_id) {
  pthread_mutex_lock(&g_wv_mu);
  auto it = g_wv_by_id.find(web_id);
  std::shared_ptr<WebViewInstance> res = (it != g_wv_by_id.end()) ? it->second : nullptr;
  pthread_mutex_unlock(&g_wv_mu);
  return res;
}

static std::shared_ptr<WebViewInstance> find_wv_by_surface(uint64_t sid) {
  pthread_mutex_lock(&g_wv_mu);
  auto sit = g_wv_by_surface.find(sid);
  std::shared_ptr<WebViewInstance> res;
  if (sit != g_wv_by_surface.end()) {
    auto it = g_wv_by_id.find(sit->second);
    if (it != g_wv_by_id.end()) res = it->second;
  }
  pthread_mutex_unlock(&g_wv_mu);
  return res;
}

static std::shared_ptr<WebViewInstance> find_wv_by_tag(const std::string &tag) {
  if (tag.empty()) return nullptr;
  pthread_mutex_lock(&g_wv_mu);
  auto tit = g_wv_by_tag.find(tag);
  std::shared_ptr<WebViewInstance> res;
  if (tit != g_wv_by_tag.end()) {
    auto it = g_wv_by_id.find(tit->second);
    if (it != g_wv_by_id.end()) res = it->second;
  }
  pthread_mutex_unlock(&g_wv_mu);
  return res;
}

static void eval_deliver_on_js_thread(napi_env env, napi_value /*js_cb*/, void * /*ctx*/, void *data) {
  auto *res = static_cast<EvalDeliverData *>(data);
  if (!res) return;
  if (!env) {
    delete res;
    return;
  }
  napi_value undef = nullptr, null_val = nullptr;
  g_wn.get_undefined(env, &undef);
  g_wn.get_null(env, &null_val);

  napi_value err_val = null_val;
  if (!res->ok) {
    g_wn.create_object(env, &err_val);
    napi_value vc = nullptr;
    g_wn.create_int32(env, -1, &vc);
    g_wn.set_named_property(env, err_val, "code", vc);
    g_wn.set_named_property(env, err_val, "message", wv_mk_str(env, res->error));
  }
  napi_value ok_val = wv_mk_str(env, res->result);

  if (res->cb_ref) {
    napi_value fn = nullptr;
    if (g_wn.get_reference_value(env, res->cb_ref, &fn) == napi_ok && fn) {
      napi_value args[2] = {err_val, ok_val};
      napi_value ignored = nullptr;
      g_wn.call_function(env, undef, fn, 2, args, &ignored);
    }
    g_wn.delete_reference(env, res->cb_ref);
  } else if (res->deferred) {
    if (res->ok) g_wn.resolve_deferred(env, res->deferred, ok_val);
    else g_wn.reject_deferred(env, res->deferred, err_val);
  }
  delete res;
}

static void settle_eval_req(int32_t req_id, bool ok, const std::string &result, const std::string &error) {
  EvalPending pend;
  bool found = false;
  pthread_mutex_lock(&g_wv_mu);
  auto it = g_eval_pending.find(req_id);
  if (it != g_eval_pending.end()) {
    pend = it->second;
    g_eval_pending.erase(it);
    found = true;
  }
  pthread_mutex_unlock(&g_wv_mu);
  if (!found) return;
  if (!ok) {
    fprintf(stderr, "[hapsim-webview] evalJs failed reqId=%d err='%s' js='%s'\n",
            req_id, error.c_str(), pend.script_preview.c_str());
  }
  if (pend.native_cb) {
    auto cb = pend.native_cb;
    void *ud = pend.native_ud;
    std::string tag = std::move(pend.native_web_tag);
    std::string res_copy = ok ? result : "";
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
      cb(tag.c_str(), res_copy.data(), res_copy.size(), ud);
    });
    return;
  }
  if (!pend.tsfn) return;
  auto *d = new EvalDeliverData{ok, result, error, pend.cb_ref, pend.deferred};
  g_wn.call_threadsafe_function(pend.tsfn, d, napi_tsfn_blocking);
  g_wn.release_threadsafe_function(pend.tsfn, napi_tsfn_release);
}

static void wv_event_deliver_on_js_thread(napi_env env, napi_value js_cb, void * /*ctx*/, void *data) {
  auto *ev = static_cast<WvEventDeliverData *>(data);
  if (!ev) return;
  if (!env || !js_cb) {
    delete ev;
    return;
  }
  @autoreleasepool {
    napi_value undef = nullptr;
    g_wn.get_undefined(env, &undef);
    napi_value payload = nullptr;
    NSData *jdata = [NSData dataWithBytes:ev->json_payload.data() length:ev->json_payload.size()];
    id parsed = jdata ? [NSJSONSerialization JSONObjectWithData:jdata options:0 error:nil] : nil;
    if (parsed) {
      payload = objc_json_to_napi(env, parsed);
    } else {
      g_wn.create_object(env, &payload);
    }
    napi_value args[2] = {wv_mk_str(env, ev->event_type), payload};
    napi_value ignored = nullptr;
    g_wn.call_function(env, undef, js_cb, 2, args, &ignored);
  }
  delete ev;
}

static void deliver_wv_event(const std::shared_ptr<WebViewInstance> &inst,
                             const std::string &event_type, NSDictionary *payload) {
  if (!inst) return;
  napi_threadsafe_function tsfn = nullptr;
  pthread_mutex_lock(&inst->mu);
  tsfn = inst->event_tsfn;
  pthread_mutex_unlock(&inst->mu);
  if (!tsfn) return;

  @autoreleasepool {
    NSData *jdata = payload ? [NSJSONSerialization dataWithJSONObject:payload options:0 error:nil] : nil;
    std::string json_str = jdata ? std::string(static_cast<const char *>(jdata.bytes), jdata.length) : "{}";
    auto *d = new WvEventDeliverData{event_type, std::move(json_str)};
    if (g_wn.call_threadsafe_function(tsfn, d, napi_tsfn_nonblocking) != napi_ok) {
      delete d;
    }
  }
}

// ============================================================================
// 3. 模式 A: 双向 JSON-Lines Unix Socket (`HAPSIM_WEBVIEW_SOCK`)
// ============================================================================
static void get_previewer_orig_viewport(float &out_w, float &out_h, float &out_dpr) {
  out_w = 1080.0f;
  out_h = 2340.0f;
  out_dpr = 3.0f;
  using GetInstFn = void *(*)();
  using GetIntFn = int32_t (*)(const void *);
  static auto fn_inst = reinterpret_cast<GetInstFn>(dlsym(RTLD_DEFAULT, "_ZN13CommandParser11GetInstanceEv"));
  static auto fn_ow = reinterpret_cast<GetIntFn>(dlsym(RTLD_DEFAULT, "_ZNK13CommandParser25GetOrignalResolutionWidthEv"));
  static auto fn_oh = reinterpret_cast<GetIntFn>(dlsym(RTLD_DEFAULT, "_ZNK13CommandParser26GetOrignalResolutionHeightEv"));
  if (fn_inst && fn_ow && fn_oh) {
    void *cp = fn_inst();
    if (cp) {
      int32_t ow = fn_ow(cp);
      int32_t oh = fn_oh(cp);
      if (ow >= 200 && oh >= 200) {
        out_w = static_cast<float>(ow);
        out_h = static_cast<float>(oh);
        out_dpr = (ow >= 900) ? 3.0f : ((ow >= 600) ? 2.0f : 1.0f);
      }
    }
  }
}

// ---- 同步 Cookie IPC 等待表（用于 getCookie 双向回读与 setCookie 写入屏障）----
struct CookiePending {
  pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
  bool done = false;
  bool ok = false;
  std::string cookie;
};

static pthread_mutex_t g_cookie_ipc_mu = PTHREAD_MUTEX_INITIALIZER;
static std::unordered_map<int32_t, std::shared_ptr<CookiePending>> g_cookie_pending;
static std::atomic<int32_t> g_next_cookie_req_id{1};

static void settle_cookie_req(int32_t req_id, bool ok, const std::string &cookie) {
  std::shared_ptr<CookiePending> p;
  pthread_mutex_lock(&g_cookie_ipc_mu);
  auto it = g_cookie_pending.find(req_id);
  if (it != g_cookie_pending.end()) {
    p = it->second;
    g_cookie_pending.erase(it);
  }
  pthread_mutex_unlock(&g_cookie_ipc_mu);
  if (!p) return;
  pthread_mutex_lock(&p->mu);
  p->ok = ok;
  p->cookie = cookie;
  p->done = true;
  pthread_cond_signal(&p->cv);
  pthread_mutex_unlock(&p->mu);
}

static bool wait_cookie_req(const std::shared_ptr<CookiePending> &p, int timeout_ms, std::string &out_cookie) {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  ts.tv_sec += timeout_ms / 1000;
  ts.tv_nsec += static_cast<long>(timeout_ms % 1000) * 1000000L;
  if (ts.tv_nsec >= 1000000000L) {
    ts.tv_sec += 1;
    ts.tv_nsec -= 1000000000L;
  }
  pthread_mutex_lock(&p->mu);
  while (!p->done) {
    if (pthread_cond_timedwait(&p->cv, &p->mu, &ts) == ETIMEDOUT) break;
  }
  bool done = p->done;
  bool ok = p->ok;
  out_cookie = p->cookie;
  pthread_mutex_unlock(&p->mu);
  return done && ok;
}

static bool send_ipc_json(NSDictionary *dict);
static bool dispatch_native_proxy_if_matched(const std::shared_ptr<WebViewInstance> &inst,
                                             NSDictionary *ev, bool via_ipc) {
  if (!inst || !ev || !g_elf_arkweb_dispatch_proxy) return false;
  NSString *objNs = [ev[@"object"] isKindOfClass:[NSString class]] ? ev[@"object"] :
                    ([ev[@"proxy"] isKindOfClass:[NSString class]] ? ev[@"proxy"] : nil);
  NSString *methNs = [ev[@"method"] isKindOfClass:[NSString class]] ? ev[@"method"] : nil;
  if (!objNs.length || !methNs.length) return false;

  std::string obj_s = from_nsstr(objNs);
  std::string meth_s = from_nsstr(methNs);
  std::string tag_s;
  bool is_native = false;
  pthread_mutex_lock(&inst->mu);
  if (inst->native_proxy_objs.count(obj_s) > 0) {
    is_native = true;
    tag_s = inst->web_tag;
  }
  pthread_mutex_unlock(&inst->mu);
  if (!is_native || tag_s.empty()) return false;

  int32_t web_id = inst->web_id;
  int32_t call_id = [ev[@"callId"] respondsToSelector:@selector(intValue)] ? [ev[@"callId"] intValue] : 0;
  std::string args_json = "[]";
  id argsObj = ev[@"args"];
  if (argsObj && [NSJSONSerialization isValidJSONObject:argsObj]) {
    NSData *ad = [NSJSONSerialization dataWithJSONObject:argsObj options:0 error:nil];
    if (ad && ad.length > 0) {
      args_json.assign(static_cast<const char *>(ad.bytes), ad.length);
    }
  }

  // Dispatch on background queue so C++ native proxy handlers (e.g. WeixinJSCoreNative.invokeHandler)
  // never deadlock the IPC reader thread or AppKit main thread if they trigger re-entrant evalJs!
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    std::vector<char> out_buf(512 * 1024, 0);
    int n = g_elf_arkweb_dispatch_proxy(tag_s.c_str(), obj_s.c_str(), meth_s.c_str(),
                                        args_json.c_str(), out_buf.data(), out_buf.size());
    std::string res_json;
    if (n > 0) {
      size_t rlen = static_cast<size_t>(n);
      if (rlen >= out_buf.size()) rlen = out_buf.size() - 1;
      std::string raw(out_buf.data(), rlen);
      // ArkWeb_JavaScriptValue returns raw UTF-8 bytes for ARKWEB_JAVASCRIPT_STRING and
      // literal "true"/"false" for ARKWEB_JAVASCRIPT_BOOL. Because the WKWebView sync-proxy
      // wrapper parses the prompt result via JSON.parse(raw), JSON-quote non-boolean strings
      // so JSON-formatted string payloads (e.g. '{"errMsg":"..."}') remain JS strings!
      if (raw == "true" || raw == "false") {
        res_json = raw;
      } else {
        @autoreleasepool {
          NSString *nsRaw = to_nsstr(raw);
          NSData *jd = [NSJSONSerialization dataWithJSONObject:@[nsRaw ?: @""] options:0 error:nil];
          if (jd && jd.length >= 2) {
            res_json.assign(static_cast<const char *>(jd.bytes) + 1, jd.length - 2);
          } else {
            res_json = "\"\"";
          }
        }
      }
    }
    static std::atomic<int> s_native_proxy_log_cnt{0};
    int lcnt = s_native_proxy_log_cnt.fetch_add(1, std::memory_order_relaxed);
    if (lcnt < 25) {
      fprintf(stderr, "[hapsim-webview] nativeProxy %s.%s(tag=%s) -> n=%d outLen=%zu\n",
              obj_s.c_str(), meth_s.c_str(), tag_s.c_str(), n, res_json.size());
    }
    if (via_ipc) {
      if (call_id > 0) {
        send_ipc_json(@{@"cmd": @"jsBridgeResult", @"id": @(web_id), @"callId": @(call_id),
                        @"result": to_nsstr(res_json)});
      }
    } else if (call_id > 0) {
      dispatch_async(dispatch_get_main_queue(), ^{
        auto it = g_sync_prompt_pending.find(call_id);
        if (it != g_sync_prompt_pending.end()) {
          auto cb = it->second.completion;
          g_sync_prompt_pending.erase(it);
          if (cb) cb(to_nsstr(res_json));
        }
      });
    }
  });
  return true;
}

static void handle_ipc_incoming_line(const std::string &line) {
  if (line.empty()) return;
  @autoreleasepool {
    NSData *jdata = [NSData dataWithBytes:line.data() length:line.size()];
    id obj = [NSJSONSerialization JSONObjectWithData:jdata options:0 error:nil];
    if (![obj isKindOfClass:[NSDictionary class]]) return;
    NSDictionary *dict = (NSDictionary *)obj;
    NSString *type = [dict[@"event"] isKindOfClass:[NSString class]] ? dict[@"event"] :
                     ([dict[@"type"] isKindOfClass:[NSString class]] ? dict[@"type"] : nil);
    if (!type.length) return;
    std::string type_s = from_nsstr(type);
    if (type_s == "jsProxy") type_s = "jsBridge";
    int32_t web_id = [dict[@"webId"] respondsToSelector:@selector(intValue)] ? [dict[@"webId"] intValue] :
                     ([dict[@"id"] respondsToSelector:@selector(intValue)] ? [dict[@"id"] intValue] : 0);

    if (type_s == "evalResult") {
      int32_t req_id = [dict[@"reqId"] respondsToSelector:@selector(intValue)] ? [dict[@"reqId"] intValue] : 0;
      NSString *err = [dict[@"error"] isKindOfClass:[NSString class]] ? dict[@"error"] : nil;
      id resObj = dict[@"result"];
      std::string res_s;
      if ([resObj isKindOfClass:[NSString class]]) res_s = from_nsstr((NSString *)resObj);
      else if (resObj && resObj != [NSNull null]) res_s = from_nsstr([resObj description]);
      settle_eval_req(req_id, !err || err.length == 0, res_s, from_nsstr(err));
      return;
    }

    if (type_s == "cookieResult" || type_s == "cookieSetResult") {
      int32_t req_id = [dict[@"reqId"] respondsToSelector:@selector(intValue)] ? [dict[@"reqId"] intValue] : 0;
      bool ok = dict[@"ok"] ? [dict[@"ok"] boolValue] : true;
      NSString *ck = [dict[@"cookie"] isKindOfClass:[NSString class]] ? dict[@"cookie"] : @"";
      settle_cookie_req(req_id, ok, from_nsstr(ck));
      return;
    }

    auto inst = find_wv(web_id);
    if (!inst) return;
    if (type_s == "pageBegin" || type_s == "pageEnd") {
      if ([dict[@"url"] isKindOfClass:[NSString class]]) {
        pthread_mutex_lock(&inst->mu);
        inst->current_url = from_nsstr(dict[@"url"]);
        pthread_mutex_unlock(&inst->mu);
      }
    }
    NSMutableDictionary *norm = [dict mutableCopy];
    if (type_s == "jsBridge") {
      if (!norm[@"proxy"] && norm[@"object"]) norm[@"proxy"] = norm[@"object"];
      if (!norm[@"object"] && norm[@"proxy"]) norm[@"object"] = norm[@"proxy"];
      if (dispatch_native_proxy_if_matched(inst, norm, true)) {
        return;
      }
    } else if (type_s == "error") {
      if (!norm[@"message"] && norm[@"desc"]) norm[@"message"] = norm[@"desc"];
    }
    deliver_wv_event(inst, type_s, norm);
  }
}

static void *ipc_reader_thread(void * /*arg*/) {
  std::string buf;
  char chunk[4096];
  while (true) {
    int fd = -1;
    pthread_mutex_lock(&g_ipc_mu);
    fd = g_ipc_fd;
    pthread_mutex_unlock(&g_ipc_mu);
    if (fd < 0) break;

    ssize_t n = recv(fd, chunk, sizeof(chunk), 0);
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      pthread_mutex_lock(&g_ipc_mu);
      if (g_ipc_fd == fd) {
        close(g_ipc_fd);
        g_ipc_fd = -1;
      }
      g_ipc_reader_started = false;
      pthread_mutex_unlock(&g_ipc_mu);
      break;
    }
    buf.append(chunk, static_cast<size_t>(n));
    size_t nl = 0;
    while ((nl = buf.find('\n')) != std::string::npos) {
      std::string line = buf.substr(0, nl);
      if (!line.empty() && line.back() == '\r') line.pop_back();
      buf.erase(0, nl + 1);
      handle_ipc_incoming_line(line);
    }
  }
  return nullptr;
}

static bool ensure_ipc_connected() {
  pthread_mutex_lock(&g_ipc_mu);
  if (g_ipc_fd >= 0) {
    pthread_mutex_unlock(&g_ipc_mu);
    return true;
  }
  if (!g_ipc_attempted) {
    g_ipc_attempted = true;
    const char *sp = getenv("HAPSIM_WEBVIEW_SOCK");
    if (sp && sp[0]) {
      g_ipc_sock_path = sp;
    }
  }
  if (g_ipc_sock_path.empty()) {
    g_ipc_mode = false;
    pthread_mutex_unlock(&g_ipc_mu);
    return false;
  }

  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) {
    pthread_mutex_unlock(&g_ipc_mu);
    return false;
  }
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  strlcpy(addr.sun_path, g_ipc_sock_path.c_str(), sizeof(addr.sun_path));
  if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
    close(fd);
    fprintf(stderr, "[hapsim-webview] HAPSIM_WEBVIEW_SOCK connect failed (%s): %s; falling back to offscreen WKWebView\n",
            g_ipc_sock_path.c_str(), strerror(errno));
    g_ipc_mode = false;
    pthread_mutex_unlock(&g_ipc_mu);
    return false;
  }
  g_ipc_fd = fd;
  g_ipc_mode = true;
  if (!g_ipc_reader_started) {
    g_ipc_reader_started = true;
    pthread_t tid;
    if (pthread_create(&tid, nullptr, ipc_reader_thread, nullptr) == 0) {
      pthread_detach(tid);
    } else {
      g_ipc_reader_started = false;
    }
  }
  fprintf(stderr, "[hapsim-webview] connected to host WKWebView IPC: %s\n", g_ipc_sock_path.c_str());
  pthread_mutex_unlock(&g_ipc_mu);
  return true;
}

static bool send_ipc_json(NSDictionary *dict) {
  if (!dict || !ensure_ipc_connected()) return false;
  @autoreleasepool {
    NSData *jdata = [NSJSONSerialization dataWithJSONObject:dict options:0 error:nil];
    if (!jdata) return false;
    std::string line(static_cast<const char *>(jdata.bytes), jdata.length);
    line.push_back('\n');

    pthread_mutex_lock(&g_ipc_mu);
    int fd = g_ipc_fd;
    bool ok = false;
    if (fd >= 0) {
      size_t off = 0;
      ok = true;
      while (off < line.size()) {
        ssize_t n = send(fd, line.data() + off, line.size() - off, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
          ok = false;
          close(g_ipc_fd);
          g_ipc_fd = -1;
          break;
        }
        off += static_cast<size_t>(n);
      }
    }
    pthread_mutex_unlock(&g_ipc_mu);
    return ok;
  }
}

// ============================================================================
// 4. 模式 B: 进程内离屏 WKWebView（Headless 截图与交互全真渲染）
// ============================================================================
@implementation HapsimOffscreenWebDelegate

- (void)scheduleBurstSnapshots:(int)count {
  if (count > self.pendingSnapshots) self.pendingSnapshots = count;
  auto inst = find_wv(self.webId);
  if (inst && !inst->destroyed) {
    capture_offscreen_snapshot(inst);
  }
}

- (void)onPollTick:(NSTimer *)timer {
  (void)timer;
  auto inst = find_wv(self.webId);
  if (!inst || inst->destroyed) {
    [self.pollTimer invalidate];
    self.pollTimer = nil;
    return;
  }
  if (self.pendingSnapshots > 0 || (inst->wk_view && inst->wk_view.isLoading)) {
    if (self.pendingSnapshots > 0) self.pendingSnapshots--;
    capture_offscreen_snapshot(inst);
  }
}

- (void)webView:(WKWebView *)webView
    decidePolicyForNavigationAction:(WKNavigationAction *)navigationAction
                    decisionHandler:(void (^)(WKNavigationActionPolicy))decisionHandler {
  (void)webView;
  NSString *url = navigationAction.request.URL.absoluteString ?: @"";
  auto inst = find_wv(self.webId);
  if (inst) {
    deliver_wv_event(inst, "loadIntercept", @{@"id": @(self.webId), @"url": url});
  }
  decisionHandler(WKNavigationActionPolicyAllow);
}

- (void)webView:(WKWebView *)webView didStartProvisionalNavigation:(WKNavigation *)navigation {
  (void)navigation;
  NSString *url = webView.URL.absoluteString ?: @"";
  auto inst = find_wv(self.webId);
  if (inst) {
    pthread_mutex_lock(&inst->mu);
    inst->current_url = from_nsstr(url);
    pthread_mutex_unlock(&inst->mu);
    deliver_wv_event(inst, "progress", @{@"id": @(self.webId), @"webId": @(self.webId), @"progress": @(15)});
  }
  [self scheduleBurstSnapshots:3];
}

- (void)webView:(WKWebView *)webView didCommitNavigation:(WKNavigation *)navigation {
  (void)navigation;
  NSString *url = webView.URL.absoluteString ?: @"";
  auto inst = find_wv(self.webId);
  if (inst) {
    pthread_mutex_lock(&inst->mu);
    inst->current_url = from_nsstr(url);
    pthread_mutex_unlock(&inst->mu);
    // 与 Chromium/ArkWeb 规范一致：在主文档提交、新 window 与 WKUserScript 就绪后再发 pageBegin，
    // 防止页面 onPageBegin 注入的 wrapJS (如微信 window.__wx) 落入旧 about:blank 文档被随后销毁。
    deliver_wv_event(inst, "pageBegin", @{
      @"id": @(self.webId),
      @"webId": @(self.webId),
      @"url": url,
      @"canGoBack": @(webView.canGoBack),
      @"canGoForward": @(webView.canGoForward),
    });
    deliver_wv_event(inst, "progress", @{@"id": @(self.webId), @"webId": @(self.webId), @"progress": @(35)});
  }
  [self scheduleBurstSnapshots:4];
}

- (void)webView:(WKWebView *)webView didFinishNavigation:(WKNavigation *)navigation {
  (void)navigation;
  NSString *url = webView.URL.absoluteString ?: @"";
  NSString *title = webView.title ?: @"";
  auto inst = find_wv(self.webId);
  if (inst) {
    pthread_mutex_lock(&inst->mu);
    inst->current_url = from_nsstr(url);
    pthread_mutex_unlock(&inst->mu);
    deliver_wv_event(inst, "title", @{@"id": @(self.webId), @"webId": @(self.webId), @"title": title});
    deliver_wv_event(inst, "progress", @{@"id": @(self.webId), @"webId": @(self.webId), @"progress": @(100)});
    deliver_wv_event(inst, "pageEnd", @{
      @"id": @(self.webId),
      @"webId": @(self.webId),
      @"url": url,
      @"title": title,
      @"canGoBack": @(webView.canGoBack),
      @"canGoForward": @(webView.canGoForward),
    });
  }
  [self scheduleBurstSnapshots:6];
}

- (void)webView:(WKWebView *)webView didFailNavigation:(WKNavigation *)navigation withError:(NSError *)error {
  (void)navigation;
  if (error.code == NSURLErrorCancelled) return;
  auto inst = find_wv(self.webId);
  if (inst) {
    NSString *msg = error.localizedDescription ?: @"Navigation failed";
    deliver_wv_event(inst, "error", @{
      @"id": @(self.webId),
      @"webId": @(self.webId),
      @"code": @(error.code),
      @"message": msg,
      @"desc": msg,
      @"url": webView.URL.absoluteString ?: @""
    });
  }
}

- (void)webView:(WKWebView *)webView didFailProvisionalNavigation:(WKNavigation *)navigation withError:(NSError *)error {
  (void)navigation;
  if (error.code == NSURLErrorCancelled) return;
  auto inst = find_wv(self.webId);
  if (inst) {
    NSString *msg = error.localizedDescription ?: @"Provisional navigation failed";
    deliver_wv_event(inst, "error", @{
      @"id": @(self.webId),
      @"webId": @(self.webId),
      @"code": @(error.code),
      @"message": msg,
      @"desc": msg,
      @"url": webView.URL.absoluteString ?: @""
    });
  }
}

- (WKWebView *)webView:(WKWebView *)webView
    createWebViewWithConfiguration:(WKWebViewConfiguration *)configuration
               forNavigationAction:(WKNavigationAction *)navigationAction
                    windowFeatures:(WKWindowFeatures *)windowFeatures {
  (void)configuration;
  (void)windowFeatures;
  if (!navigationAction.targetFrame.isMainFrame && navigationAction.request) {
    [webView loadRequest:navigationAction.request];
  }
  return nil;
}

- (void)userContentController:(WKUserContentController *)userContentController
      didReceiveScriptMessage:(WKScriptMessage *)message {
  (void)userContentController;
  auto inst = find_wv(self.webId);
  if (!inst || ![message.body isKindOfClass:[NSDictionary class]]) return;
  NSDictionary *body = (NSDictionary *)message.body;
  NSMutableDictionary *ev = [body mutableCopy];
  ev[@"id"] = @(self.webId);
  ev[@"webId"] = @(self.webId);
  if (!ev[@"proxy"] && ev[@"object"]) ev[@"proxy"] = ev[@"object"];
  if (!ev[@"object"] && ev[@"proxy"]) ev[@"object"] = ev[@"proxy"];
  if (!ev[@"callId"]) ev[@"callId"] = @(g_next_proxy_call_id.fetch_add(1));
  if (dispatch_native_proxy_if_matched(inst, ev, false)) return;
  deliver_wv_event(inst, "jsBridge", ev);
}

- (void)webView:(WKWebView *)webView
    runJavaScriptTextInputPanelWithPrompt:(NSString *)prompt
                              defaultText:(NSString *)defaultText
                         initiatedByFrame:(WKFrameInfo *)frame
                        completionHandler:(void (^)(NSString *_Nullable))completionHandler {
  (void)webView;
  (void)frame;
  NSString *json = nil;
  if ([prompt hasPrefix:@"__hapsim_sync_proxy__:"]) {
    json = [prompt substringFromIndex:22];
  } else if ([prompt hasPrefix:@"__hapsim_proxy__:"]) {
    json = [prompt substringFromIndex:17];
  }
  if (json) {
    NSData *jd = [json dataUsingEncoding:NSUTF8StringEncoding];
    id obj = jd ? [NSJSONSerialization JSONObjectWithData:jd options:0 error:nil] : nil;
    auto inst = find_wv(self.webId);
    if (inst && !inst->destroyed && [obj isKindOfClass:[NSDictionary class]]) {
      int32_t call_id = g_next_proxy_call_id.fetch_add(1, std::memory_order_relaxed);
      NSMutableDictionary *ev = [(NSDictionary *)obj mutableCopy];
      ev[@"id"] = @(self.webId);
      ev[@"webId"] = @(self.webId);
      if (!ev[@"proxy"] && ev[@"object"]) ev[@"proxy"] = ev[@"object"];
      if (!ev[@"object"] && ev[@"proxy"]) ev[@"object"] = ev[@"proxy"];
      ev[@"callId"] = @(call_id);
      ev[@"sync"] = @YES;

      // 挂起 WebKit 子进程 JS 执行直到 ArkTS replyJsBridge 回填（主线程 RunLoop 0 阻塞）；
      // 2.5s 超时兜底防止未注册回调导致 WebContent 挂死
      g_sync_prompt_pending[call_id] = SyncPromptPending{self.webId, [completionHandler copy]};
      dispatch_after(dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(2.5 * NSEC_PER_SEC)),
                     dispatch_get_main_queue(), ^{
                       auto it = g_sync_prompt_pending.find(call_id);
                       if (it != g_sync_prompt_pending.end()) {
                         auto cb = it->second.completion;
                         g_sync_prompt_pending.erase(it);
                         if (cb) cb(@"");
                       }
                     });
      if (dispatch_native_proxy_if_matched(inst, ev, false)) return;
      deliver_wv_event(inst, "jsBridge", ev);
      return;
    }
    completionHandler(@"");
    return;
  }
  completionHandler(defaultText ?: @"");
}

@end

static void run_on_main_sync_or_async(bool sync_if_main, dispatch_block_t block) {
  if ([NSThread isMainThread]) {
    block();
  } else if (sync_if_main) {
    dispatch_sync(dispatch_get_main_queue(), block);
  } else {
    dispatch_async(dispatch_get_main_queue(), block);
  }
}

static void capture_offscreen_snapshot(std::shared_ptr<WebViewInstance> inst) {
  if (!inst || inst->destroyed || !inst->wk_view || !inst->delegate || inst->surface_id == 0) return;
  if (inst->delegate.snapshotInFlight) return;
  NSRect b = inst->wk_view.bounds;
  if (b.size.width < 4.0 || b.size.height < 4.0) return;

  inst->delegate.snapshotInFlight = YES;
  WKSnapshotConfiguration *cfg = [[WKSnapshotConfiguration alloc] init];
  cfg.rect = b;
  // 按 2x 清晰度抓取（既高清又控制 CPU 拷贝耗时在 ~2ms）
  CGFloat snapW = fmin(1080.0, fmax(120.0, b.size.width * 2.0));
  cfg.snapshotWidth = @(snapW);

  uint64_t sid = inst->surface_id;
  HapsimOffscreenWebDelegate *del = inst->delegate;
  std::shared_ptr<WebViewInstance> inst_keep = inst;
  [inst->wk_view takeSnapshotWithConfiguration:cfg completionHandler:^(NSImage *img, NSError *err) {
    del.snapshotInFlight = NO;
    if (err || !img || inst_keep->destroyed) return;
    CGImageRef cg = [img CGImageForProposedRect:NULL context:nil hints:nil];
    if (!cg) return;
    size_t w = CGImageGetWidth(cg);
    size_t h = CGImageGetHeight(cg);
    if (w < 2 || h < 2 || w > 4096 || h > 4096) return;
    std::vector<uint8_t> rgba(w * h * 4, 255);
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(rgba.data(), w, h, 8, w * 4, cs,
                                             kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    if (ctx) {
      CGContextDrawImage(ctx, CGRectMake(0, 0, static_cast<CGFloat>(w), static_cast<CGFloat>(h)), cg);
      CGContextRelease(ctx);
      hapsim_video_submit_frame(sid, rgba.data(), static_cast<int32_t>(w), static_cast<int32_t>(h),
                                static_cast<int32_t>(w * 4), wv_monotonic_ns());
    }
    CGColorSpaceRelease(cs);
  }];
}

static NSURL *parse_webview_nsurl(NSString *uStr) {
  if (!uStr.length) return nil;
  NSURL *u = [NSURL URLWithString:uStr];
  if (u) return u;
  NSString *enc = [uStr stringByAddingPercentEncodingWithAllowedCharacters:[NSCharacterSet URLFragmentAllowedCharacterSet]];
  return enc ? [NSURL URLWithString:enc] : nil;
}

static void load_offscreen_wkwebview_url(WKWebView *wv, const std::string &url, NSDictionary *hdrs) {
  if (!wv || url.empty()) return;
  NSURL *nsu = parse_webview_nsurl(to_nsstr(url));
  if (!nsu) return;
  if (nsu.isFileURL && nsu.path.length > 0) {
    // Strip ?query/#fragment before walking up to sandbox root so allowingReadAccessToURL
    // is always a clean directory file URL (macOS WebKit rejects or mishandles query strings on accessDir).
    NSURL *pureFile = [NSURL fileURLWithPath:nsu.path isDirectory:NO];
    NSURL *accessDir = [pureFile URLByDeletingLastPathComponent];
    for (int up = 0; up < 5 && accessDir; up++) {
      NSString *last = accessDir.lastPathComponent;
      if ([last isEqualToString:@"files"] || [last isEqualToString:@"el2"] ||
          [last isEqualToString:@"el1"] || [last isEqualToString:@"previewer"]) {
        break;
      }
      NSURL *parent = [accessDir URLByDeletingLastPathComponent];
      if (!parent || [parent.path isEqualToString:@"/"]) break;
      accessDir = parent;
    }
    [wv loadFileURL:nsu allowingReadAccessToURL:(accessDir ?: [pureFile URLByDeletingLastPathComponent])];
    return;
  }
  NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:nsu];
  for (NSString *k in hdrs) [req setValue:hdrs[k] forHTTPHeaderField:k];
  [wv loadRequest:req];
}

static void ensure_offscreen_wkwebview(std::shared_ptr<WebViewInstance> inst) {
  run_on_main_sync_or_async(false, ^{
    if (!inst || inst->destroyed || inst->wk_view != nil) return;
    [NSApplication sharedApplication];
    CGFloat ptW = fmax(120.0, static_cast<CGFloat>(inst->w / fmaxf(1.0f, inst->dpr)));
    CGFloat ptH = fmax(120.0, static_cast<CGFloat>(inst->h / fmaxf(1.0f, inst->dpr)));
    NSRect rect = NSMakeRect(-16000.0, -16000.0, ptW, ptH);
    NSWindow *win = [[NSWindow alloc] initWithContentRect:rect
                                                styleMask:NSWindowStyleMaskBorderless
                                                  backing:NSBackingStoreBuffered
                                                    defer:NO];
    [win setOpaque:YES];
    [win setAlphaValue:1.0];
    [win setReleasedWhenClosed:NO];

    WKWebViewConfiguration *cfg = [[WKWebViewConfiguration alloc] init];
    cfg.mediaTypesRequiringUserActionForPlayback = WKAudiovisualMediaTypeNone;
    @try {
      [cfg.preferences setValue:@YES forKey:@"allowFileAccessFromFileURLs"];
      [cfg setValue:@YES forKey:@"allowUniversalAccessFromFileURLs"];
    } @catch (NSException *ex) {
      (void)ex;
    }
    HapsimOffscreenWebDelegate *del = [[HapsimOffscreenWebDelegate alloc] init];
    del.webId = inst->web_id;
    [cfg.userContentController addScriptMessageHandler:del name:@"hapsimProxy"];
    static NSString *const kOffscreenTouchBootJs =
        @"(function(){"
         "try{"
         "  var __shadowMap=(typeof WeakMap==='function')?new WeakMap():null;"
         "  if(__shadowMap&&typeof Element==='function'&&Element.prototype&&typeof Element.prototype.attachShadow==='function'){"
         "    var __origAS=Element.prototype.attachShadow;"
         "    Element.prototype.attachShadow=function(init){"
         "      var sr=__origAS.call(this,init);"
         "      try{if(sr)__shadowMap.set(this,sr);}catch(_){}"
         "      return sr;"
         "    };"
         "  }"
         "  if(!('ontouchstart' in window)){window.ontouchstart=null;}"
         "  if(!('ontouchmove' in window)){window.ontouchmove=null;}"
         "  if(!('ontouchend' in window)){window.ontouchend=null;}"
         "  function resolveDeepTarget(baseEl,cx,cy,ev){"
         "    var cur=null;"
         "    if(ev&&typeof ev.composedPath==='function'){try{var cp=ev.composedPath();if(cp&&cp.length>0&&(cp[0].nodeType===1||cp[0].nodeType===3))cur=cp[0];}catch(_){}}"
         "    if(!cur)cur=baseEl||document.body;"
         "    for(var d=0;d<24&&cur&&cur.nodeType===1;d++){"
         "      var sr=cur.shadowRoot||(__shadowMap?__shadowMap.get(cur):null);"
         "      if(!sr||typeof sr.elementFromPoint!=='function')break;"
         "      var inner=null;try{inner=sr.elementFromPoint(cx,cy);}catch(_){inner=null;}"
         "      if(!inner||inner===cur)break;cur=inner;"
         "    }"
         "    return cur||baseEl||document.body;"
         "  }"
         "  function mkList(a){var r=a?a.slice():[];r.item=function(i){return(i>=0&&i<r.length)?r[i]:null;};return r;}"
         "  function fireTouch(type,target,e,active){"
         "    var cx=e.clientX||0,cy=e.clientY||0,px=cx+(window.scrollX||0),py=cy+(window.scrollY||0);"
         "    var t={identifier:1,target:target,clientX:cx,clientY:cy,pageX:px,pageY:py,screenX:cx,screenY:cy,radiusX:12,radiusY:12,rotationAngle:0,force:active?1:0};"
         "    var al=active?mkList([t]):mkList([]),cl=mkList([t]);"
         "    var ev=new Event(type,{bubbles:true,cancelable:(type!=='touchcancel'),composed:true});"
         "    try{Object.defineProperty(ev,'touches',{value:al});Object.defineProperty(ev,'targetTouches',{value:al});Object.defineProperty(ev,'changedTouches',{value:cl});Object.defineProperty(ev,'clientX',{value:cx});Object.defineProperty(ev,'clientY',{value:cy});Object.defineProperty(ev,'pageX',{value:px});Object.defineProperty(ev,'pageY',{value:py});}catch(_){}"
         "    target.dispatchEvent(ev);return !!ev.defaultPrevented;"
         "  }"
         "  window.__hapsimResolveDeepTarget=resolveDeepTarget;window.__hapsimFireTouch=fireTouch;"
         "  var __td=false,__tt=null,__lx=0,__ly=0;"
         "  window.addEventListener('mousedown',function(e){if(!e.isTrusted||e.button!==0)return;__td=true;__lx=e.clientX;__ly=e.clientY;__tt=resolveDeepTarget(e.target||document.body,e.clientX,e.clientY,e);try{fireTouch('touchstart',__tt,e,true);}catch(_){}},true);"
         "  window.addEventListener('mousemove',function(e){if(!__td||!__tt||!e.isTrusted)return;if(e.clientX===__lx&&e.clientY===__ly)return;__lx=e.clientX;__ly=e.clientY;try{fireTouch('touchmove',__tt,e,true);}catch(_){}},true);"
         "  window.addEventListener('mouseup',function(e){if(!__td||!__tt||!e.isTrusted)return;var lt=__tt;__td=false;__tt=null;try{fireTouch('touchend',lt,e,false);}catch(_){}},true);"
         "}catch(_){}"
         "})();";
    WKUserScript *touchBoot = [[WKUserScript alloc] initWithSource:kOffscreenTouchBootJs
                                                     injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                                                  forMainFrameOnly:NO];
    [cfg.userContentController addUserScript:touchBoot];

    WKWebView *wv = [[WKWebView alloc] initWithFrame:NSMakeRect(0, 0, ptW, ptH) configuration:cfg];
    wv.navigationDelegate = del;
    wv.UIDelegate = del;
    if (!inst->current_ua.empty()) {
      wv.customUserAgent = to_nsstr(inst->current_ua);
    }
    [win setContentView:wv];
    [win orderBack:nil];

    inst->offscreen_win = win;
    inst->wk_view = wv;
    inst->delegate = del;
    del.pollTimer = [NSTimer scheduledTimerWithTimeInterval:0.12
                                                     target:del
                                                   selector:@selector(onPollTick:)
                                                   userInfo:nil
                                                    repeats:YES];
    fprintf(stderr, "[hapsim-webview] offscreen WKWebView[%d] ready (%.0fx%.0fpt, dpr=%.1f)\n",
            inst->web_id, ptW, ptH, inst->dpr);

    if (!inst->current_url.empty()) {
      load_offscreen_wkwebview_url(wv, inst->current_url, nil);
    }
  });
}

static void resize_offscreen_wkwebview(std::shared_ptr<WebViewInstance> inst) {
  run_on_main_sync_or_async(false, ^{
    if (!inst || inst->destroyed || !inst->offscreen_win || !inst->wk_view) return;
    CGFloat ptW = fmax(120.0, static_cast<CGFloat>(inst->w / fmaxf(1.0f, inst->dpr)));
    CGFloat ptH = fmax(120.0, static_cast<CGFloat>(inst->h / fmaxf(1.0f, inst->dpr)));
    [inst->offscreen_win setFrame:NSMakeRect(-16000.0, -16000.0, ptW, ptH) display:NO];
    [inst->wk_view setFrame:NSMakeRect(0, 0, ptW, ptH)];
    [inst->delegate scheduleBurstSnapshots:3];
  });
}

static NSString *build_proxy_inject_js(const std::string &obj_name, const std::vector<std::string> &methods) {
  NSString *obj = to_nsstr(obj_name);
  NSString *escaped_obj = [obj stringByReplacingOccurrencesOfString:@"\\" withString:@"\\\\"];
  escaped_obj = [escaped_obj stringByReplacingOccurrencesOfString:@"\"" withString:@"\\\""];
  NSMutableString *js = [NSMutableString stringWithFormat:@"(function(){var n=\"%@\";var o=window[n]||{};", escaped_obj];
  for (const auto &m : methods) {
    NSString *ms = [to_nsstr(m) stringByReplacingOccurrencesOfString:@"\\" withString:@"\\\\"];
    ms = [ms stringByReplacingOccurrencesOfString:@"\"" withString:@"\\\""];
    // 使用 window.prompt("__hapsim_sync_proxy__:...") 实现 100% 同步返回（直接返回 string/boolean/object 而非 Promise），
    // 兼容微信 wxjs.js 同步调用 _getDgtVerifyRandomStr() / _isDgtVerifyEnabled() 等鉴权接口。
    [js appendFormat:
            @"o[\"%@\"]=function(){var a=Array.prototype.slice.call(arguments);"
             "try{var raw=window.prompt(\"__hapsim_sync_proxy__:\"+JSON.stringify({object:n,method:\"%@\",args:a}));"
             "if(typeof window.__hapsimOnProxyInvoke===\"function\"){try{window.__hapsimOnProxyInvoke(n,\"%@\",a);}catch(_){}}"
             "if(raw===null||raw===undefined||raw===\"\")return undefined;"
             "try{return JSON.parse(raw);}catch(_e){return raw;}"
             "}catch(e){return undefined;}};",
            ms, ms, ms];
  }
  [js appendString:@"window[n]=o;})();"];
  return js;
}

// ============================================================================
// 5. RenderService 矩形观察者 & 离屏触摸透传观察者
// ============================================================================
static void on_video_surface_occluded(uint64_t surface_id, int64_t /*now_ns*/) {
  auto inst = find_wv_by_surface(surface_id);
  if (!inst || inst->destroyed) return;
  bool should_hide = false;
  pthread_mutex_lock(&inst->mu);
  if (inst->ipc_visible) {
    inst->ipc_visible = false;
    inst->hidden_by_overlay = true;
    should_hide = true;
  }
  pthread_mutex_unlock(&inst->mu);
  if (should_hide && ensure_ipc_connected()) {
    fprintf(stderr, "[hapsim-webview] auto-hide overlay-occluded webId=%d\n", inst->web_id);
    send_ipc_json(@{@"cmd": @"setVisible", @"id": @(inst->web_id), @"visible": @NO});
  }
}

static void *wv_visibility_watchdog_thread(void * /*arg*/) {
  // 轻量守卫线程：
  // 1) 当主窗口 RenderService 持续渲染新帧但某已显影 WebView 的 RSNode
  //    连续 >220ms 未出现在活跃渲染树（如被压栈/切 Tab/隐藏）或被遮挡，自动隐藏该 WKWebView 浮层；
  // 2) 当曾因上层半透明弹窗/蒙层退避隐藏的 WebView，在弹窗瞬间关闭后（仅重绘 1 帧即静止）
  //    经过 >=45ms 未再出现遮挡且未 stale，自动恢复其可见状态！
  while (true) {
    usleep(50000);  // 50ms
    if (!g_ipc_mode) continue;
    int64_t rs_now = hapsim_video_get_last_rs_activity_ns();
    if (rs_now <= 0) continue;

    std::vector<int32_t> to_hide;
    std::vector<int32_t> to_show;
    std::vector<uint64_t> to_settle_refresh;
    float ow = 1080.0f, oh = 2340.0f, odpr = 3.0f;
    get_previewer_orig_viewport(ow, oh, odpr);
    int64_t now_mono = wv_monotonic_ns();
    pthread_mutex_lock(&g_wv_mu);
    for (const auto &kv : g_wv_by_id) {
      const auto &inst = kv.second;
      if (!inst || inst->destroyed) continue;
      bool occluded = (hapsim_video_is_surface_occluded(inst->surface_id) != 0);
      pthread_mutex_lock(&inst->mu);
      bool stale = (inst->rs_ever_drawn && inst->last_rs_draw_ns > 0 &&
                    rs_now > inst->last_rs_draw_ns + 220000000LL);
      if (inst->ipc_visible && (stale || occluded)) {
        inst->ipc_visible = false;
        if (occluded) inst->hidden_by_overlay = true;
        to_hide.push_back(inst->web_id);
      } else if (!inst->ipc_visible && inst->hidden_by_overlay &&
                 inst->visible && inst->rs_ever_drawn && inst->in_viewport &&
                 !stale && !occluded) {
        inst->ipc_visible = true;
        inst->hidden_by_overlay = false;
        to_show.push_back(inst->web_id);
      } else if (inst->ipc_visible && inst->rs_ever_drawn && !stale && !occluded &&
                 inst->w >= ow * 0.80f &&
                 (fabsf(inst->x) > 8.0f || inst->y > oh * 0.45f) &&
                 inst->last_rs_draw_ns > 0 &&
                 (now_mono - inst->last_rs_draw_ns) >= 100000000LL &&
                 inst->settle_refresh_count < 3 &&
                 (inst->last_settle_refresh_ns == 0 ||
                  (now_mono - inst->last_settle_refresh_ns) >= 150000000LL)) {
        // 动画尾帧半路卡位自愈：全宽 WebView 若在导航推入/弹出动画尾声静止在明显偏移位置
        // (如 x=1038 / 519 / -16 或 y=1810)，主动轻推一次官方 RS 事务刷新吐出最终静止坐标。
        inst->settle_refresh_count++;
        inst->last_settle_refresh_ns = now_mono;
        if (inst->surface_id != 0) to_settle_refresh.push_back(inst->surface_id);
      }
      pthread_mutex_unlock(&inst->mu);
    }
    pthread_mutex_unlock(&g_wv_mu);

    for (uint64_t sid : to_settle_refresh) {
      hapsim_video_request_surface_refresh(sid);
    }

    for (int32_t wid : to_hide) {
      fprintf(stderr, "[hapsim-webview] auto-hide stale/occluded webId=%d\n", wid);
      send_ipc_json(@{@"cmd": @"setVisible", @"id": @(wid), @"visible": @NO});
    }
    for (int32_t wid : to_show) {
      fprintf(stderr, "[hapsim-webview] auto-restore after overlay webId=%d -> 1\n", wid);
      send_ipc_json(@{@"cmd": @"setVisible", @"id": @(wid), @"visible": @YES});
    }
  }
  return nullptr;
}

static void on_video_surface_drawn(uint64_t surface_id, float x, float y, float w, float h, int64_t now_ns) {
  auto inst = find_wv_by_surface(surface_id);
  if (!inst || inst->destroyed) return;

  float ow = 1080.0f, oh = 2340.0f, odpr = 3.0f;
  get_previewer_orig_viewport(ow, oh, odpr);
  // Require at least 16px visible intersection inside the viewport so an offscreen
  // page sliding out by a few pixels never flickers visible or steals clicks.
  float vx0 = fmaxf(0.0f, x);
  float vy0 = fmaxf(0.0f, y);
  float vx1 = fminf(ow, x + w);
  float vy1 = fminf(oh, y + h);
  float vw = vx1 - vx0;
  float vh = vy1 - vy0;
  bool in_vp = (w >= 4.0f && h >= 4.0f && vw >= 16.0f && vh >= 16.0f);

  bool occluded = (hapsim_video_is_surface_occluded(surface_id) != 0);
  bool rect_changed = false;
  bool rect_settled = false;
  bool vis_changed = false;
  bool want_vis = false;
  pthread_mutex_lock(&inst->mu);
  float prev_x = inst->x;
  float prev_y = inst->y;
  bool had_frame = inst->has_synced_frame;
  inst->rs_ever_drawn = true;
  inst->in_viewport = in_vp;
  inst->last_rs_draw_ns = now_ns;
  if (!inst->has_synced_frame ||
      fabsf(inst->x - x) > 1.0f || fabsf(inst->y - y) > 1.0f ||
      fabsf(inst->w - w) > 1.0f || fabsf(inst->h - h) > 1.0f) {
    inst->x = x;
    inst->y = y;
    inst->w = w;
    inst->h = h;
    inst->has_synced_frame = true;
    rect_changed = true;
    if (fabsf(x) <= 8.0f && y <= oh * 0.45f) {
      if (had_frame && (fabsf(prev_x) > 8.0f || prev_y > oh * 0.45f)) {
        rect_settled = true;
      }
      inst->settle_refresh_count = 0;
    }
  }
  want_vis = inst->visible && in_vp && !occluded;
  if (want_vis) {
    inst->hidden_by_overlay = false;
  } else if (occluded) {
    inst->hidden_by_overlay = true;
  }
  if (want_vis != inst->ipc_visible) {
    inst->ipc_visible = want_vis;
    vis_changed = true;
  }
  pthread_mutex_unlock(&inst->mu);

  // When a visible WebView occupies >= 50% of the viewport, immediately auto-hide any
  // older WebView whose visible area is >= 85% covered by this newly drawn WebView so
  // stacked Mini Program / modal WKWebViews never overlap and intercept clicks.
  std::vector<int32_t> covered_ids;
  if (want_vis && (vw * vh) >= (ow * oh * 0.50f)) {
    pthread_mutex_lock(&g_wv_mu);
    for (const auto &kv : g_wv_by_id) {
      const auto &other = kv.second;
      if (!other || other.get() == inst.get() || other->destroyed) continue;
      pthread_mutex_lock(&other->mu);
      if (other->ipc_visible && other->last_rs_draw_ns < now_ns) {
        float ox0 = fmaxf(0.0f, other->x);
        float oy0 = fmaxf(0.0f, other->y);
        float ox1 = fminf(ow, other->x + other->w);
        float oy1 = fminf(oh, other->y + other->h);
        float oarea = (ox1 > ox0 && oy1 > oy0) ? ((ox1 - ox0) * (oy1 - oy0)) : 0.0f;
        float ix0 = fmaxf(vx0, ox0);
        float iy0 = fmaxf(vy0, oy0);
        float ix1 = fminf(vx1, ox1);
        float iy1 = fminf(vy1, oy1);
        if (oarea > 1.0f && ix1 > ix0 && iy1 > iy0) {
          float inter = (ix1 - ix0) * (iy1 - iy0);
          if ((inter / oarea) >= 0.85f) {
            other->ipc_visible = false;
            covered_ids.push_back(other->web_id);
          }
        }
      }
      pthread_mutex_unlock(&other->mu);
    }
    pthread_mutex_unlock(&g_wv_mu);
  }

  if (ensure_ipc_connected()) {
    for (int32_t cid : covered_ids) {
      fprintf(stderr, "[hapsim-webview] auto-hide covered webId=%d (by webId=%d)\n", cid, inst->web_id);
      send_ipc_json(@{@"cmd": @"setVisible", @"id": @(cid), @"visible": @NO});
    }
    if (rect_changed) {
      if (rect_settled) {
        fprintf(stderr, "[hapsim-webview] frame-settled webId=%d (rect=%.0f,%.0f %.0fx%.0f)\n",
                inst->web_id, x, y, w, h);
      }
      send_ipc_json(@{
        @"cmd": @"setFrame",
        @"id": @(inst->web_id),
        @"x": @(lroundf(x)),
        @"y": @(lroundf(y)),
        @"w": @(lroundf(w)),
        @"h": @(lroundf(h)),
        @"origW": @(lroundf(ow)),
        @"origH": @(lroundf(oh)),
      });
    }
    if (vis_changed) {
      fprintf(stderr, "[hapsim-webview] auto-visibility webId=%d -> %d (rect=%.0f,%.0f %.0fx%.0f occluded=%d)\n",
              inst->web_id, want_vis ? 1 : 0, x, y, w, h, occluded ? 1 : 0);
      send_ipc_json(@{@"cmd": @"setVisible", @"id": @(inst->web_id), @"visible": @(want_vis)});
    }
  } else if (rect_changed) {
    resize_offscreen_wkwebview(inst);
  }
}

static void on_video_surface_rect_changed(uint64_t /*surface_id*/, float /*x*/, float /*y*/, float /*w*/, float /*h*/) {
  // 统一由 on_video_surface_drawn 同时处理矩形变化与活跃帧显隐，避免重复发 IPC
}

static bool on_video_surface_pointer(uint64_t surface_id, int32_t type, float local_x,
                                     float local_y, float /*screen_x*/, float /*screen_y*/) {
  // GUI 宿主浮层模式由原生 HapsimView 上的 WKWebView 直接吃鼠标，不重复转发
  if (g_ipc_mode) return false;
  auto inst = find_wv_by_surface(surface_id);
  if (!inst || inst->destroyed || !inst->visible) return false;

  float dpr = fmaxf(1.0f, inst->dpr);
  CGFloat wx = static_cast<CGFloat>(local_x / dpr);
  CGFloat wy = static_cast<CGFloat>(local_y / dpr);

  run_on_main_sync_or_async(false, ^{
    if (!inst->offscreen_win || !inst->wk_view) return;
    CGFloat vh = inst->wk_view.bounds.size.height;
    NSPoint winPt = NSMakePoint(wx, vh - wy);
    NSTimeInterval ts = [[NSProcessInfo processInfo] systemUptime];
    NSEventType et = NSEventTypeLeftMouseDown;
    float pressure = 1.0f;
    if (type == 0) {
      et = NSEventTypeLeftMouseDown;
      pressure = 1.0f;
    } else if (type == 2) {
      et = NSEventTypeLeftMouseDragged;
      pressure = 1.0f;
    } else {
      et = NSEventTypeLeftMouseUp;
      pressure = 0.0f;
    }
    NSEvent *ev = [NSEvent mouseEventWithType:et
                                     location:winPt
                                modifierFlags:0
                                    timestamp:ts
                                 windowNumber:inst->offscreen_win.windowNumber
                                      context:nil
                                  eventNumber:0
                                   clickCount:1
                                     pressure:pressure];
    if (ev) [inst->offscreen_win sendEvent:ev];
    if (inst->delegate) [inst->delegate scheduleBurstSnapshots:(type == 1 ? 5 : 2)];
  });
  return true;
}

// ============================================================================
// 6. 内置 NAPI `hapsim_webview` 方法实现
// ============================================================================
static napi_value napi_wv_create(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  g_wn.get_cb_info(env, info, &argc, argv, nullptr, nullptr);

  auto inst = std::make_shared<WebViewInstance>();
  inst->web_id = g_next_web_id.fetch_add(1, std::memory_order_relaxed);
  inst->surface_id = hapsim_video_alloc_surface_id_c();
  get_previewer_orig_viewport(inst->w, inst->h, inst->dpr);

  if (argc >= 1 && argv[0]) {
    int t = napi_undefined;
    if (g_wn.typeof_fn(env, argv[0], &t) == napi_ok && t == napi_object) {
      napi_value v = nullptr;
      if (wv_opt_prop(env, argv[0], "url", v)) wv_to_str(env, v, inst->current_url);
      if (wv_opt_prop(env, argv[0], "ua", v)) wv_to_str(env, v, inst->current_ua);
      double d = 0.0;
      if (wv_opt_prop(env, argv[0], "x", v) && g_wn.get_value_double(env, v, &d) == napi_ok) inst->x = static_cast<float>(d);
      if (wv_opt_prop(env, argv[0], "y", v) && g_wn.get_value_double(env, v, &d) == napi_ok) inst->y = static_cast<float>(d);
      if (wv_opt_prop(env, argv[0], "w", v) && g_wn.get_value_double(env, v, &d) == napi_ok && d > 1.0) inst->w = static_cast<float>(d);
      if (wv_opt_prop(env, argv[0], "h", v) && g_wn.get_value_double(env, v, &d) == napi_ok && d > 1.0) inst->h = static_cast<float>(d);
      if (wv_opt_prop(env, argv[0], "dpr", v) && g_wn.get_value_double(env, v, &d) == napi_ok && d >= 1.0) inst->dpr = static_cast<float>(d);
      bool vis = true;
      if (wv_opt_prop(env, argv[0], "visible", v) && g_wn.get_value_bool(env, v, &vis) == napi_ok) inst->visible = vis;
    }
  }

  pthread_mutex_lock(&g_wv_mu);
  g_wv_by_id[inst->web_id] = inst;
  g_wv_by_surface[inst->surface_id] = inst->web_id;
  pthread_mutex_unlock(&g_wv_mu);

  if (ensure_ipc_connected()) {
    pthread_mutex_lock(&g_ipc_mu);
    if (!g_vis_watchdog_started) {
      g_vis_watchdog_started = true;
      pthread_t wtid;
      if (pthread_create(&wtid, nullptr, wv_visibility_watchdog_thread, nullptr) == 0) {
        pthread_detach(wtid);
      } else {
        g_vis_watchdog_started = false;
      }
    }
    pthread_mutex_unlock(&g_ipc_mu);

    float ow = 1080.0f, oh = 2340.0f, odpr = 3.0f;
    get_previewer_orig_viewport(ow, oh, odpr);
    // GUI 模式始终以 visible:false 静默创建原生 WKWebView 浮层，待绑定的 ArkUI RSNode
    // 真实进入主窗口活跃渲染树且位于视口内时由 on_video_surface_drawn 自动 setVisible:true，
    // 彻底杜绝拼多多等 App 离屏 BuilderNode 预热空白 Web 盖白整屏！
    inst->ipc_visible = false;
    send_ipc_json(@{
      @"cmd": @"create",
      @"id": @(inst->web_id),
      @"x": @(lroundf(inst->x)),
      @"y": @(lroundf(inst->y)),
      @"w": @(lroundf(inst->w)),
      @"h": @(lroundf(inst->h)),
      @"origW": @(lroundf(ow)),
      @"origH": @(lroundf(oh)),
      @"visible": @NO,
      @"ua": to_nsstr(inst->current_ua),
    });
    if (!inst->current_url.empty()) {
      send_ipc_json(@{@"cmd": @"loadUrl", @"id": @(inst->web_id), @"url": to_nsstr(inst->current_url)});
    }
  } else {
    ensure_offscreen_wkwebview(inst);
  }

  napi_value ret = nullptr;
  g_wn.create_int32(env, inst->web_id, &ret);
  return ret;
}

static napi_value napi_wv_bind_current_node(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  g_wn.get_cb_info(env, info, &argc, argv, nullptr, nullptr);
  int32_t web_id = 0;
  if (argc >= 1 && argv[0]) g_wn.get_value_int32(env, argv[0], &web_id);
  auto inst = find_wv(web_id);

  uint64_t rs_id = 0;
  uint64_t sid = 0;
  if (inst && !inst->destroyed) {
    sid = inst->surface_id;
    rs_id = hapsim_video_bind_current_frame_node(sid, static_cast<int32_t>(lroundf(inst->w)),
                                                 static_cast<int32_t>(lroundf(inst->h)));
    inst->rs_node_id = rs_id;
  }

  napi_value ret = nullptr, vb = nullptr, vid = nullptr;
  g_wn.create_object(env, &ret);
  g_wn.get_boolean(env, rs_id != 0, &vb);
  g_wn.create_int32(env, web_id, &vid);
  g_wn.set_named_property(env, ret, "ok", vb);
  g_wn.set_named_property(env, ret, "webId", vid);
  g_wn.set_named_property(env, ret, "surfaceId", wv_mk_str(env, std::to_string(sid)));
  g_wn.set_named_property(env, ret, "rsNodeId", wv_mk_str(env, std::to_string(rs_id)));
  return ret;
}

static napi_value napi_wv_set_event_cb(napi_env env, napi_callback_info info) {
  napi_value vf = nullptr, vt = nullptr;
  g_wn.get_boolean(env, false, &vf);
  g_wn.get_boolean(env, true, &vt);

  size_t argc = 2;
  napi_value argv[2] = {nullptr, nullptr};
  if (g_wn.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 2) return vf;
  int32_t web_id = 0;
  if (g_wn.get_value_int32(env, argv[0], &web_id) != napi_ok) return vf;
  auto inst = find_wv(web_id);
  if (!inst) return vf;

  int ct = napi_undefined;
  g_wn.typeof_fn(env, argv[1], &ct);
  napi_threadsafe_function new_tsfn = nullptr;
  if (ct == napi_function) {
    napi_value rname = wv_mk_str(env, "hapsim_webview.event");
    if (g_wn.create_threadsafe_function(env, argv[1], nullptr, rname, 0, 1, nullptr, nullptr, nullptr,
                                        wv_event_deliver_on_js_thread, &new_tsfn) != napi_ok) {
      return vf;
    }
  }
  napi_threadsafe_function old_tsfn = nullptr;
  pthread_mutex_lock(&inst->mu);
  old_tsfn = inst->event_tsfn;
  inst->event_tsfn = new_tsfn;
  pthread_mutex_unlock(&inst->mu);
  if (old_tsfn) g_wn.release_threadsafe_function(old_tsfn, napi_tsfn_release);
  return vt;
}

static napi_value napi_wv_load_url(napi_env env, napi_callback_info info) {
  napi_value vf = nullptr, vt = nullptr;
  g_wn.get_boolean(env, false, &vf);
  g_wn.get_boolean(env, true, &vt);

  size_t argc = 3;
  napi_value argv[3] = {nullptr, nullptr, nullptr};
  if (g_wn.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 2) return vf;
  int32_t web_id = 0;
  std::string url;
  if (g_wn.get_value_int32(env, argv[0], &web_id) != napi_ok || !wv_to_str(env, argv[1], url)) return vf;
  auto inst = find_wv(web_id);
  if (!inst || inst->destroyed) return vf;

  NSMutableDictionary *headers = [NSMutableDictionary dictionary];
  if (argc >= 3 && argv[2]) {
    int ht = napi_undefined;
    if (g_wn.typeof_fn(env, argv[2], &ht) == napi_ok && ht == napi_object) {
      napi_value keys = nullptr;
      uint32_t klen = 0;
      if (g_wn.get_property_names(env, argv[2], &keys) == napi_ok &&
          g_wn.get_array_length(env, keys, &klen) == napi_ok) {
        for (uint32_t i = 0; i < klen; i++) {
          napi_value k = nullptr, hv = nullptr;
          std::string ks, vs;
          if (g_wn.get_element(env, keys, i, &k) == napi_ok &&
              g_wn.get_property(env, argv[2], k, &hv) == napi_ok &&
              wv_to_str(env, k, ks) && wv_to_str(env, hv, vs)) {
            headers[to_nsstr(ks)] = to_nsstr(vs);
          }
        }
      }
    }
  }

  pthread_mutex_lock(&inst->mu);
  inst->current_url = url;
  pthread_mutex_unlock(&inst->mu);

  if (ensure_ipc_connected()) {
    send_ipc_json(@{@"cmd": @"loadUrl", @"id": @(web_id), @"url": to_nsstr(url), @"headers": headers});
  } else {
    ensure_offscreen_wkwebview(inst);
    NSDictionary *hdrs_copy = [headers copy];
    run_on_main_sync_or_async(false, ^{
      if (!inst->wk_view) return;
      load_offscreen_wkwebview_url(inst->wk_view, url, hdrs_copy);
    });
  }
  return vt;
}

static napi_value napi_wv_load_data(napi_env env, napi_callback_info info) {
  napi_value vf = nullptr, vt = nullptr;
  g_wn.get_boolean(env, false, &vf);
  g_wn.get_boolean(env, true, &vt);

  size_t argc = 5;
  napi_value argv[5] = {nullptr};
  if (g_wn.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 2) return vf;
  int32_t web_id = 0;
  std::string html, mime = "text/html", enc = "utf-8", base_url = "https://localhost/";
  if (g_wn.get_value_int32(env, argv[0], &web_id) != napi_ok || !wv_to_str(env, argv[1], html)) return vf;
  if (argc >= 3 && argv[2]) wv_to_str(env, argv[2], mime);
  if (argc >= 4 && argv[3]) wv_to_str(env, argv[3], enc);
  if (argc >= 5 && argv[4]) {
    std::string b;
    if (wv_to_str(env, argv[4], b) && !b.empty()) base_url = b;
  }
  auto inst = find_wv(web_id);
  if (!inst || inst->destroyed) return vf;
  (void)mime;
  (void)enc;

  if (ensure_ipc_connected()) {
    send_ipc_json(@{@"cmd": @"loadHtml", @"id": @(web_id), @"html": to_nsstr(html), @"baseUrl": to_nsstr(base_url)});
  } else {
    ensure_offscreen_wkwebview(inst);
    run_on_main_sync_or_async(false, ^{
      if (!inst->wk_view) return;
      [inst->wk_view loadHTMLString:to_nsstr(html) baseURL:[NSURL URLWithString:to_nsstr(base_url)]];
    });
  }
  return vt;
}

static napi_value napi_wv_set_frame(napi_env env, napi_callback_info info) {
  napi_value vf = nullptr, vt = nullptr;
  g_wn.get_boolean(env, false, &vf);
  g_wn.get_boolean(env, true, &vt);

  size_t argc = 6;
  napi_value argv[6] = {nullptr};
  if (g_wn.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 5) return vf;
  int32_t web_id = 0;
  double x = 0, y = 0, w = 0, h = 0;
  if (g_wn.get_value_int32(env, argv[0], &web_id) != napi_ok) return vf;
  g_wn.get_value_double(env, argv[1], &x);
  g_wn.get_value_double(env, argv[2], &y);
  g_wn.get_value_double(env, argv[3], &w);
  g_wn.get_value_double(env, argv[4], &h);
  bool has_vis = false, vis = true;
  if (argc >= 6 && argv[5] && g_wn.get_value_bool(env, argv[5], &vis) == napi_ok) has_vis = true;

  auto inst = find_wv(web_id);
  if (!inst || inst->destroyed) return vf;
  pthread_mutex_lock(&inst->mu);
  inst->x = static_cast<float>(x);
  inst->y = static_cast<float>(y);
  if (w > 1.0) inst->w = static_cast<float>(w);
  if (h > 1.0) inst->h = static_cast<float>(h);
  if (has_vis) inst->visible = vis;
  pthread_mutex_unlock(&inst->mu);

  if (ensure_ipc_connected()) {
    float ow = 1080.0f, oh = 2340.0f, odpr = 3.0f;
    get_previewer_orig_viewport(ow, oh, odpr);
    send_ipc_json(@{@"cmd": @"setFrame", @"id": @(web_id), @"x": @(lround(x)), @"y": @(lround(y)),
                    @"w": @(lround(w)), @"h": @(lround(h)), @"origW": @(lroundf(ow)), @"origH": @(lroundf(oh))});
    if (has_vis) send_ipc_json(@{@"cmd": @"setVisible", @"id": @(web_id), @"visible": @(vis)});
  } else {
    resize_offscreen_wkwebview(inst);
  }
  return vt;
}

static napi_value napi_wv_set_visible(napi_env env, napi_callback_info info) {
  napi_value vf = nullptr, vt = nullptr;
  g_wn.get_boolean(env, false, &vf);
  g_wn.get_boolean(env, true, &vt);

  size_t argc = 2;
  napi_value argv[2] = {nullptr, nullptr};
  if (g_wn.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 2) return vf;
  int32_t web_id = 0;
  bool vis = true;
  if (g_wn.get_value_int32(env, argv[0], &web_id) != napi_ok) return vf;
  g_wn.get_value_bool(env, argv[1], &vis);
  auto inst = find_wv(web_id);
  if (!inst || inst->destroyed) return vf;
  bool send_now = false;
  bool target_vis = false;
  bool send_frame_first = false;
  float fx = 0.0f, fy = 0.0f, fw = 0.0f, fh = 0.0f;
  bool had_synced_frame = false;
  bool occluded = (inst->surface_id != 0 && hapsim_video_is_surface_occluded(inst->surface_id) != 0);
  pthread_mutex_lock(&inst->mu);
  inst->visible = vis;
  // 隐藏立即生效；显示仅当未遮挡且绑定 RSNode 已真实绘制并处于视口内（或未绑定 RSNode 的显式测试场景）才推送给宿主
  target_vis = vis && !occluded && (inst->rs_node_id == 0 || (inst->rs_ever_drawn && inst->in_viewport));
  if (vis && occluded) {
    inst->hidden_by_overlay = true;
  } else if (target_vis) {
    inst->hidden_by_overlay = false;
  }
  fx = inst->x;
  fy = inst->y;
  fw = inst->w;
  fh = inst->h;
  had_synced_frame = inst->has_synced_frame;
  if (target_vis != inst->ipc_visible) {
    inst->ipc_visible = target_vis;
    send_now = true;
    if (target_vis && fw >= 4.0f && fh >= 4.0f) {
      inst->has_synced_frame = true;
      send_frame_first = true;
    }
  }
  pthread_mutex_unlock(&inst->mu);

  float ow = 1080.0f, oh = 2340.0f, odpr = 3.0f;
  get_previewer_orig_viewport(ow, oh, odpr);

  // 若新显影 WebView 占据 >=50% 视口，同步自动隐藏被其覆盖 >=85% 的旧可见 WebView，
  // 与 on_video_surface_drawn 保持一致，避免多层 WKWebView 叠加残留。
  std::vector<int32_t> covered_ids;
  if (send_now && target_vis) {
    float vx0 = fmaxf(0.0f, fx);
    float vy0 = fmaxf(0.0f, fy);
    float vx1 = fminf(ow, fx + fw);
    float vy1 = fminf(oh, fy + fh);
    float vw = vx1 - vx0;
    float vh = vy1 - vy0;
    if (vw > 0.0f && vh > 0.0f && (vw * vh) >= (ow * oh * 0.50f)) {
      pthread_mutex_lock(&g_wv_mu);
      for (const auto &kv : g_wv_by_id) {
        const auto &other = kv.second;
        if (!other || other.get() == inst.get() || other->destroyed) continue;
        pthread_mutex_lock(&other->mu);
        if (other->ipc_visible) {
          float ox0 = fmaxf(0.0f, other->x);
          float oy0 = fmaxf(0.0f, other->y);
          float ox1 = fminf(ow, other->x + other->w);
          float oy1 = fminf(oh, other->y + other->h);
          float oarea = (ox1 > ox0 && oy1 > oy0) ? ((ox1 - ox0) * (oy1 - oy0)) : 0.0f;
          float ix0 = fmaxf(vx0, ox0);
          float iy0 = fmaxf(vy0, oy0);
          float ix1 = fminf(vx1, ox1);
          float iy1 = fminf(vy1, oy1);
          if (oarea > 1.0f && ix1 > ix0 && iy1 > iy0 && (((ix1 - ix0) * (iy1 - iy0)) / oarea) >= 0.85f) {
            other->ipc_visible = false;
            covered_ids.push_back(other->web_id);
          }
        }
        pthread_mutex_unlock(&other->mu);
      }
      pthread_mutex_unlock(&g_wv_mu);
    }
  }

  if (send_now && ensure_ipc_connected()) {
    for (int32_t cid : covered_ids) {
      fprintf(stderr, "[hapsim-webview] auto-hide covered webId=%d (by webId=%d)\n", cid, web_id);
      send_ipc_json(@{@"cmd": @"setVisible", @"id": @(cid), @"visible": @NO});
    }
    // 显影前始终同步补发一次最新 setFrame，彻底消除与 RS 线程并发导致的宿主 box.hasFrame==NO 死锁
    if (send_frame_first) {
      send_ipc_json(@{
        @"cmd": @"setFrame",
        @"id": @(web_id),
        @"x": @(lroundf(fx)),
        @"y": @(lroundf(fy)),
        @"w": @(lroundf(fw)),
        @"h": @(lroundf(fh)),
        @"origW": @(lroundf(ow)),
        @"origH": @(lroundf(oh)),
      });
    }
    fprintf(stderr, "[hapsim-webview] setVisible webId=%d -> %d (rect=%.0f,%.0f %.0fx%.0f hasFrame=%d occluded=%d)\n",
            web_id, target_vis ? 1 : 0, fx, fy, fw, fh, had_synced_frame ? 1 : 0, occluded ? 1 : 0);
    send_ipc_json(@{@"cmd": @"setVisible", @"id": @(web_id), @"visible": @(target_vis)});
  }
  return vt;
}

static napi_value napi_wv_set_user_agent(napi_env env, napi_callback_info info) {
  napi_value vf = nullptr, vt = nullptr;
  g_wn.get_boolean(env, false, &vf);
  g_wn.get_boolean(env, true, &vt);

  size_t argc = 2;
  napi_value argv[2] = {nullptr, nullptr};
  if (g_wn.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 2) return vf;
  int32_t web_id = 0;
  std::string ua;
  if (g_wn.get_value_int32(env, argv[0], &web_id) != napi_ok || !wv_to_str(env, argv[1], ua)) return vf;
  auto inst = find_wv(web_id);
  if (!inst || inst->destroyed) return vf;
  pthread_mutex_lock(&inst->mu);
  inst->current_ua = ua;
  pthread_mutex_unlock(&inst->mu);

  if (ensure_ipc_connected()) {
    send_ipc_json(@{@"cmd": @"setUserAgent", @"id": @(web_id), @"ua": to_nsstr(ua)});
  } else {
    run_on_main_sync_or_async(false, ^{
      if (inst->wk_view) inst->wk_view.customUserAgent = to_nsstr(ua);
    });
  }
  return vt;
}

static napi_value napi_wv_set_cookie(napi_env env, napi_callback_info info) {
  napi_value vf = nullptr, vt = nullptr;
  g_wn.get_boolean(env, false, &vf);
  g_wn.get_boolean(env, true, &vt);

  size_t argc = 2;
  napi_value argv[2] = {nullptr, nullptr};
  if (g_wn.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 2) return vf;
  std::string url, cookie;
  if (!wv_to_str(env, argv[0], url) || !wv_to_str(env, argv[1], cookie)) return vf;

  pthread_mutex_lock(&g_wv_mu);
  g_cookie_cache[url] = cookie;
  pthread_mutex_unlock(&g_wv_mu);

  if (ensure_ipc_connected()) {
    int32_t req_id = g_next_cookie_req_id.fetch_add(1, std::memory_order_relaxed);
    auto pending = std::make_shared<CookiePending>();
    pthread_mutex_lock(&g_cookie_ipc_mu);
    g_cookie_pending[req_id] = pending;
    pthread_mutex_unlock(&g_cookie_ipc_mu);

    send_ipc_json(@{@"cmd": @"setCookie", @"op": @"setCookie", @"reqId": @(req_id),
                    @"url": to_nsstr(url), @"cookie": to_nsstr(cookie)});
    // Synchronous write barrier (up to 500ms) so subsequent loadUrl always sees committed cookies.
    std::string ignored;
    wait_cookie_req(pending, 500, ignored);
    pthread_mutex_lock(&g_cookie_ipc_mu);
    g_cookie_pending.erase(req_id);
    pthread_mutex_unlock(&g_cookie_ipc_mu);
  } else {
    auto remaining = std::make_shared<std::atomic<int>>(0);
    auto do_set = ^{
      NSURL *nsu = [NSURL URLWithString:to_nsstr(url)];
      if (!nsu) return;
      NSArray<NSHTTPCookie *> *cks = [NSHTTPCookie cookiesWithResponseHeaderFields:@{@"Set-Cookie": to_nsstr(cookie)}
                                                                            forURL:nsu];
      if (!cks.count) return;
      WKHTTPCookieStore *store = [[WKWebsiteDataStore defaultDataStore] httpCookieStore];
      remaining->store(static_cast<int>(cks.count), std::memory_order_release);
      for (NSHTTPCookie *ck in cks) {
        [store setCookie:ck completionHandler:^{
          remaining->fetch_sub(1, std::memory_order_acq_rel);
        }];
      }
    };
    if ([NSThread isMainThread]) {
      do_set();
      int spins = 0;
      while (remaining->load(std::memory_order_acquire) > 0 && spins++ < 100) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, true);
      }
    } else {
      dispatch_sync(dispatch_get_main_queue(), do_set);
      int spins = 0;
      while (remaining->load(std::memory_order_acquire) > 0 && spins++ < 100) {
        usleep(5000);
      }
    }
  }
  return vt;
}

static napi_value napi_wv_get_cookie(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  g_wn.get_cb_info(env, info, &argc, argv, nullptr, nullptr);
  std::string url;
  if (argc >= 1 && argv[0]) wv_to_str(env, argv[0], url);

  std::string val;
  if (ensure_ipc_connected() && !url.empty()) {
    int32_t req_id = g_next_cookie_req_id.fetch_add(1, std::memory_order_relaxed);
    auto pending = std::make_shared<CookiePending>();
    pthread_mutex_lock(&g_cookie_ipc_mu);
    g_cookie_pending[req_id] = pending;
    pthread_mutex_unlock(&g_cookie_ipc_mu);

    send_ipc_json(@{@"cmd": @"getCookie", @"op": @"getCookie", @"reqId": @(req_id), @"url": to_nsstr(url)});
    std::string live_ck;
    bool got = wait_cookie_req(pending, 800, live_ck);
    pthread_mutex_lock(&g_cookie_ipc_mu);
    g_cookie_pending.erase(req_id);
    pthread_mutex_unlock(&g_cookie_ipc_mu);
    if (got && !live_ck.empty()) {
      pthread_mutex_lock(&g_wv_mu);
      g_cookie_cache[url] = live_ck;
      pthread_mutex_unlock(&g_wv_mu);
      return wv_mk_str(env, live_ck);
    }
  } else if (!url.empty()) {
    // Offscreen WKWebView mode: synchronously read matching cookies from WKHTTPCookieStore.
    auto fetched = std::make_shared<std::atomic<bool>>(false);
    auto res_str = std::make_shared<std::string>();
    NSString *nsUrl = to_nsstr(url);
    auto do_get = ^{
      NSURL *nsu = [NSURL URLWithString:nsUrl];
      NSString *host = nsu.host.lowercaseString ?: @"";
      NSString *path = nsu.path.length ? nsu.path : @"/";
      WKHTTPCookieStore *store = [[WKWebsiteDataStore defaultDataStore] httpCookieStore];
      [store getAllCookies:^(NSArray<NSHTTPCookie *> *cookies) {
        NSMutableArray<NSString *> *parts = [NSMutableArray array];
        for (NSHTTPCookie *c in cookies) {
          NSString *dom = c.domain.lowercaseString ?: @"";
          BOOL hostOk = NO;
          if ([dom hasPrefix:@"."]) {
            NSString *bare = [dom substringFromIndex:1];
            hostOk = [host isEqualToString:bare] || [host hasSuffix:dom];
          } else {
            hostOk = [host isEqualToString:dom];
          }
          if (!hostOk) continue;
          if (c.path.length && ![path hasPrefix:c.path]) continue;
          [parts addObject:[NSString stringWithFormat:@"%@=%@", c.name, c.value]];
        }
        NSString *joined = [parts componentsJoinedByString:@"; "];
        *res_str = from_nsstr(joined);
        fetched->store(true, std::memory_order_release);
      }];
    };
    if ([NSThread isMainThread]) {
      do_get();
      int spins = 0;
      while (!fetched->load(std::memory_order_acquire) && spins++ < 100) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, true);
      }
    } else {
      dispatch_async(dispatch_get_main_queue(), do_get);
      int spins = 0;
      while (!fetched->load(std::memory_order_acquire) && spins++ < 100) {
        usleep(5000);
      }
    }
    if (fetched->load(std::memory_order_acquire) && !res_str->empty()) {
      val = *res_str;
      pthread_mutex_lock(&g_wv_mu);
      g_cookie_cache[url] = val;
      pthread_mutex_unlock(&g_wv_mu);
      return wv_mk_str(env, val);
    }
  }

  pthread_mutex_lock(&g_wv_mu);
  auto it = g_cookie_cache.find(url);
  if (it != g_cookie_cache.end()) val = it->second;
  pthread_mutex_unlock(&g_wv_mu);
  return wv_mk_str(env, val);
}

static napi_value napi_wv_reply_load_intercept(napi_env env, napi_callback_info info) {
  napi_value vf = nullptr, vt = nullptr;
  g_wn.get_boolean(env, false, &vf);
  g_wn.get_boolean(env, true, &vt);

  size_t argc = 3;
  napi_value argv[3] = {nullptr, nullptr, nullptr};
  if (g_wn.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 2) return vf;
  int32_t web_id = 0;
  int32_t req_id = 0;
  bool block = false;
  g_wn.get_value_int32(env, argv[0], &web_id);
  if (argc >= 3) {
    g_wn.get_value_int32(env, argv[1], &req_id);
    g_wn.get_value_bool(env, argv[2], &block);
  } else {
    g_wn.get_value_bool(env, argv[1], &block);
  }
  if (ensure_ipc_connected()) {
    send_ipc_json(@{@"cmd": @"replyLoadIntercept", @"op": @"replyLoadIntercept",
                    @"id": @(web_id), @"webId": @(web_id),
                    @"reqId": @(req_id), @"block": @(block)});
  }
  return vt;
}

static napi_value napi_wv_register_proxy(napi_env env, napi_callback_info info) {
  napi_value vf = nullptr, vt = nullptr;
  g_wn.get_boolean(env, false, &vf);
  g_wn.get_boolean(env, true, &vt);

  size_t argc = 3;
  napi_value argv[3] = {nullptr, nullptr, nullptr};
  if (g_wn.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 3) return vf;
  int32_t web_id = 0;
  std::string obj_name;
  if (g_wn.get_value_int32(env, argv[0], &web_id) != napi_ok || !wv_to_str(env, argv[1], obj_name)) return vf;
  auto inst = find_wv(web_id);
  if (!inst || inst->destroyed) return vf;

  std::vector<std::string> methods;
  NSMutableArray *nsMethods = [NSMutableArray array];
  uint32_t mlen = 0;
  if (g_wn.get_array_length(env, argv[2], &mlen) == napi_ok) {
    for (uint32_t i = 0; i < mlen && i < 256; i++) {
      napi_value el = nullptr;
      std::string ms;
      if (g_wn.get_element(env, argv[2], i, &el) == napi_ok && wv_to_str(env, el, ms) && !ms.empty()) {
        methods.push_back(ms);
        [nsMethods addObject:to_nsstr(ms)];
      }
    }
  }

  if (ensure_ipc_connected()) {
    send_ipc_json(@{@"cmd": @"registerJsProxy", @"id": @(web_id), @"object": to_nsstr(obj_name), @"methods": nsMethods});
  } else {
    ensure_offscreen_wkwebview(inst);
    NSString *js = build_proxy_inject_js(obj_name, methods);
    run_on_main_sync_or_async(false, ^{
      if (!inst->wk_view) return;
      WKUserScript *us = [[WKUserScript alloc] initWithSource:js
                                                injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                                             forMainFrameOnly:NO];
      [inst->wk_view.configuration.userContentController addUserScript:us];
      [inst->wk_view evaluateJavaScript:js completionHandler:nil];
    });
  }
  return vt;
}

static napi_value napi_wv_reply_js_bridge(napi_env env, napi_callback_info info) {
  napi_value vf = nullptr, vt = nullptr;
  g_wn.get_boolean(env, false, &vf);
  g_wn.get_boolean(env, true, &vt);

  size_t argc = 3;
  napi_value argv[3] = {nullptr, nullptr, nullptr};
  if (g_wn.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 3) return vf;
  int32_t web_id = 0, call_id = 0;
  std::string result_json;
  if (g_wn.get_value_int32(env, argv[0], &web_id) != napi_ok ||
      g_wn.get_value_int32(env, argv[1], &call_id) != napi_ok ||
      !wv_to_str(env, argv[2], result_json)) return vf;
  if (ensure_ipc_connected()) {
    send_ipc_json(@{@"cmd": @"jsBridgeResult", @"id": @(web_id), @"callId": @(call_id),
                    @"result": to_nsstr(result_json)});
  } else {
    std::string res_copy = result_json;
    run_on_main_sync_or_async(false, ^{
      auto it = g_sync_prompt_pending.find(call_id);
      if (it != g_sync_prompt_pending.end()) {
        auto cb = it->second.completion;
        g_sync_prompt_pending.erase(it);
        if (cb) cb(to_nsstr(res_copy));
      }
    });
  }
  return vt;
}

static napi_value napi_wv_navigate(napi_env env, napi_callback_info info) {
  napi_value vf = nullptr, vt = nullptr;
  g_wn.get_boolean(env, false, &vf);
  g_wn.get_boolean(env, true, &vt);

  size_t argc = 2;
  napi_value argv[2] = {nullptr, nullptr};
  if (g_wn.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 2) return vf;
  int32_t web_id = 0;
  std::string action;
  if (g_wn.get_value_int32(env, argv[0], &web_id) != napi_ok || !wv_to_str(env, argv[1], action)) return vf;
  auto inst = find_wv(web_id);
  if (!inst || inst->destroyed) return vf;

  if (ensure_ipc_connected()) {
    send_ipc_json(@{@"cmd": @"nav", @"id": @(web_id), @"action": to_nsstr(action)});
  } else {
    run_on_main_sync_or_async(false, ^{
      if (!inst->wk_view) return;
      if (action == "back") [inst->wk_view goBack];
      else if (action == "forward") [inst->wk_view goForward];
      else if (action == "reload") [inst->wk_view reload];
      else if (action == "stop") [inst->wk_view stopLoading];
    });
  }
  return vt;
}

static napi_value napi_wv_eval_js(napi_env env, napi_callback_info info) {
  napi_value undef = nullptr;
  g_wn.get_undefined(env, &undef);

  size_t argc = 3;
  napi_value argv[3] = {nullptr, nullptr, nullptr};
  if (g_wn.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 2) return undef;
  int32_t web_id = 0;
  std::string script;
  g_wn.get_value_int32(env, argv[0], &web_id);
  wv_to_str(env, argv[1], script);

  napi_ref cb_ref = nullptr;
  napi_deferred deferred = nullptr;
  napi_value promise_out = undef;
  if (argc >= 3 && argv[2]) {
    int ct = napi_undefined;
    if (g_wn.typeof_fn(env, argv[2], &ct) == napi_ok && ct == napi_function) {
      g_wn.create_reference(env, argv[2], 1, &cb_ref);
    }
  }
  if (!cb_ref) {
    if (g_wn.create_promise(env, &deferred, &promise_out) != napi_ok) return undef;
  }

  auto inst = find_wv(web_id);
  if (!inst || inst->destroyed) {
    if (cb_ref) {
      napi_value fn = nullptr, err = wv_mk_str(env, "Invalid webId");
      if (g_wn.get_reference_value(env, cb_ref, &fn) == napi_ok && fn) {
        napi_value args[2] = {err, undef};
        napi_value ign = nullptr;
        g_wn.call_function(env, undef, fn, 2, args, &ign);
      }
      g_wn.delete_reference(env, cb_ref);
      return undef;
    }
    if (deferred) g_wn.reject_deferred(env, deferred, wv_mk_str(env, "Invalid webId"));
    return promise_out;
  }

  napi_threadsafe_function tsfn = nullptr;
  napi_value rname = wv_mk_str(env, "hapsim_webview.evalJs");
  if (g_wn.create_threadsafe_function(env, nullptr, nullptr, rname, 0, 1, nullptr, nullptr, nullptr,
                                      eval_deliver_on_js_thread, &tsfn) != napi_ok || !tsfn) {
    return cb_ref ? undef : promise_out;
  }

  // OpenHarmony WebviewController.runJavaScript 允许前导 "javascript:" URL 协议前缀；
  // macOS WKWebView evaluateJavaScript: 会将其当成 JS label 导致声明语句（var/let/const/function）报语法异常。
  {
    size_t pos = 0;
    while (pos < script.size() &&
           (script[pos] == ' ' || script[pos] == '\t' || script[pos] == '\r' || script[pos] == '\n')) {
      pos++;
    }
    if (script.size() - pos >= 11 && strncasecmp(script.c_str() + pos, "javascript:", 11) == 0) {
      script.erase(0, pos + 11);
    }
  }
  std::string preview;
  preview.reserve(std::min<size_t>(script.size(), 180));
  for (size_t i = 0; i < script.size() && preview.size() < 180; i++) {
    char c = script[i];
    preview.push_back((c == '\n' || c == '\r' || c == '\t') ? ' ' : c);
  }

  int32_t req_id = g_next_eval_req_id.fetch_add(1, std::memory_order_relaxed);
  pthread_mutex_lock(&g_wv_mu);
  g_eval_pending[req_id] = EvalPending{tsfn, cb_ref, deferred, std::move(preview), nullptr, nullptr, ""};
  pthread_mutex_unlock(&g_wv_mu);

  if (ensure_ipc_connected()) {
    send_ipc_json(@{@"cmd": @"evalJs", @"id": @(web_id), @"reqId": @(req_id), @"js": to_nsstr(script)});
  } else {
    ensure_offscreen_wkwebview(inst);
    run_on_main_sync_or_async(false, ^{
      if (!inst->wk_view) {
        settle_eval_req(req_id, false, "", "Offscreen WKWebView unavailable");
        return;
      }
      [inst->wk_view evaluateJavaScript:to_nsstr(script) completionHandler:^(id res, NSError *err) {
        BOOL isUnsupported = (err != nil && [err.domain isEqualToString:WKErrorDomain] &&
                              err.code == WKErrorJavaScriptResultTypeIsUnsupported);
        if (err && !isUnsupported) {
          settle_eval_req(req_id, false, "", from_nsstr(err.localizedDescription));
        } else if (isUnsupported || !res || res == [NSNull null]) {
          settle_eval_req(req_id, true, "null", "");
        } else if ([res isKindOfClass:[NSString class]]) {
          settle_eval_req(req_id, true, from_nsstr((NSString *)res), "");
        } else {
          settle_eval_req(req_id, true, from_nsstr([res description]), "");
        }
        if (inst->delegate) [inst->delegate scheduleBurstSnapshots:2];
      }];
    });
  }
  return cb_ref ? undef : promise_out;
}

static napi_value napi_wv_destroy(napi_env env, napi_callback_info info) {
  napi_value vf = nullptr, vt = nullptr;
  g_wn.get_boolean(env, false, &vf);
  g_wn.get_boolean(env, true, &vt);

  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  if (g_wn.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1) return vf;
  int32_t web_id = 0;
  if (g_wn.get_value_int32(env, argv[0], &web_id) != napi_ok) return vf;

  std::shared_ptr<WebViewInstance> inst;
  pthread_mutex_lock(&g_wv_mu);
  auto it = g_wv_by_id.find(web_id);
  if (it != g_wv_by_id.end()) {
    inst = it->second;
    g_wv_by_id.erase(it);
    g_wv_by_surface.erase(inst->surface_id);
  }
  pthread_mutex_unlock(&g_wv_mu);
  if (!inst) return vf;

  inst->destroyed = true;
  if (!inst->web_tag.empty()) {
    pthread_mutex_lock(&g_wv_mu);
    auto tit = g_wv_by_tag.find(inst->web_tag);
    if (tit != g_wv_by_tag.end() && tit->second == web_id) {
      g_wv_by_tag.erase(tit);
    }
    pthread_mutex_unlock(&g_wv_mu);
  }
  if (inst->surface_id != 0) {
    hapsim_video_unbind_surface(inst->surface_id);
  }
  napi_threadsafe_function old_tsfn = nullptr;
  pthread_mutex_lock(&inst->mu);
  old_tsfn = inst->event_tsfn;
  inst->event_tsfn = nullptr;
  pthread_mutex_unlock(&inst->mu);
  if (old_tsfn) g_wn.release_threadsafe_function(old_tsfn, napi_tsfn_release);

  if (ensure_ipc_connected()) {
    send_ipc_json(@{@"cmd": @"destroy", @"id": @(web_id)});
  } else {
    int32_t dead_id = web_id;
    run_on_main_sync_or_async(false, ^{
      // 释放该 WebView 上所有挂起的同步 JSBridge prompt，防止销毁期回调悬空
      for (auto pit = g_sync_prompt_pending.begin(); pit != g_sync_prompt_pending.end(); ) {
        if (pit->second.web_id == dead_id) {
          auto cb = pit->second.completion;
          pit = g_sync_prompt_pending.erase(pit);
          if (cb) cb(@"");
        } else {
          ++pit;
        }
      }
      if (inst->delegate) {
        [inst->delegate.pollTimer invalidate];
        inst->delegate.pollTimer = nil;
      }
      if (inst->wk_view) {
        [inst->wk_view stopLoading];
        [inst->wk_view.configuration.userContentController removeScriptMessageHandlerForName:@"hapsimProxy"];
        inst->wk_view.navigationDelegate = nil;
        inst->wk_view.UIDelegate = nil;
        inst->wk_view = nil;
      }
      if (inst->offscreen_win) {
        [inst->offscreen_win close];
        inst->offscreen_win = nil;
      }
      inst->delegate = nil;
    });
  }
  return vt;
}

static void dispatch_register_proxy_to_inst(const std::shared_ptr<WebViewInstance> &inst,
                                            const std::string &obj_name,
                                            const std::vector<std::string> &methods) {
  if (!inst || inst->destroyed || obj_name.empty()) return;
  if (ensure_ipc_connected()) {
    @autoreleasepool {
      NSMutableArray *nsMethods = [NSMutableArray arrayWithCapacity:methods.size()];
      for (const auto &m : methods) [nsMethods addObject:to_nsstr(m)];
      send_ipc_json(@{@"cmd": @"registerJsProxy", @"id": @(inst->web_id),
                      @"object": to_nsstr(obj_name), @"methods": nsMethods});
    }
  } else {
    ensure_offscreen_wkwebview(inst);
    NSString *js = build_proxy_inject_js(obj_name, methods);
    run_on_main_sync_or_async(false, ^{
      if (!inst->wk_view) return;
      WKUserScript *us = [[WKUserScript alloc] initWithSource:js
                                                injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                                             forMainFrameOnly:NO];
      [inst->wk_view.configuration.userContentController addUserScript:us];
      [inst->wk_view evaluateJavaScript:js completionHandler:nil];
    });
  }
}

static int dispatch_native_eval_to_inst(const std::shared_ptr<WebViewInstance> &inst,
                                        const std::string &web_tag,
                                        const std::string &code,
                                        OhosArkWebEvalDoneCb done_cb,
                                        void *user_data) {
  if (!inst || inst->destroyed) return -1;
  std::string script = code;
  size_t pos = 0;
  while (pos < script.size() &&
         (script[pos] == ' ' || script[pos] == '\t' || script[pos] == '\r' || script[pos] == '\n')) {
    pos++;
  }
  if (script.size() - pos >= 11 && strncasecmp(script.c_str() + pos, "javascript:", 11) == 0) {
    script.erase(0, pos + 11);
  }
  std::string preview;
  preview.reserve(std::min<size_t>(script.size(), 160));
  for (size_t i = 0; i < script.size() && preview.size() < 160; i++) {
    char c = script[i];
    preview.push_back((c == '\n' || c == '\r' || c == '\t') ? ' ' : c);
  }

  int32_t req_id = g_next_eval_req_id.fetch_add(1, std::memory_order_relaxed);
  pthread_mutex_lock(&g_wv_mu);
  EvalPending pend;
  pend.script_preview = std::move(preview);
  pend.native_cb = done_cb;
  pend.native_ud = user_data;
  pend.native_web_tag = web_tag;
  g_eval_pending[req_id] = std::move(pend);
  pthread_mutex_unlock(&g_wv_mu);

  if (script.size() > 4000) {
    fprintf(stderr, "[hapsim-webview] native runJavaScript webTag='%s' webId=%d len=%zu reqId=%d\n",
            web_tag.c_str(), inst->web_id, script.size(), req_id);
  }

  if (ensure_ipc_connected()) {
    send_ipc_json(@{@"cmd": @"evalJs", @"id": @(inst->web_id), @"reqId": @(req_id), @"js": to_nsstr(script)});
  } else {
    ensure_offscreen_wkwebview(inst);
    std::string script_copy = std::move(script);
    run_on_main_sync_or_async(false, ^{
      if (!inst->wk_view) {
        settle_eval_req(req_id, false, "", "Offscreen WKWebView unavailable");
        return;
      }
      [inst->wk_view evaluateJavaScript:to_nsstr(script_copy) completionHandler:^(id res, NSError *err) {
        BOOL isUnsupported = (err != nil && [err.domain isEqualToString:WKErrorDomain] &&
                              err.code == WKErrorJavaScriptResultTypeIsUnsupported);
        if (err && !isUnsupported) {
          settle_eval_req(req_id, false, "", from_nsstr(err.localizedDescription));
        } else if (isUnsupported || !res || res == [NSNull null]) {
          settle_eval_req(req_id, true, "null", "");
        } else if ([res isKindOfClass:[NSString class]]) {
          settle_eval_req(req_id, true, from_nsstr((NSString *)res), "");
        } else {
          settle_eval_req(req_id, true, from_nsstr([res description]), "");
        }
        if (inst->delegate) [inst->delegate scheduleBurstSnapshots:2];
      }];
    });
  }
  return 0;
}

static int arkweb_host_run_javascript(const char *web_tag, const char *code, size_t code_len,
                                      OhosArkWebEvalDoneCb done_cb, void *user_data) {
  if (!web_tag || !web_tag[0] || !code) return -1;
  std::string tag(web_tag);
  std::string script(code, code_len);
  auto inst = find_wv_by_tag(tag);
  if (!inst || inst->destroyed) {
    // Queue until WebviewController._attachWebId binds webTag -> webId
    pthread_mutex_lock(&g_wv_mu);
    auto tit = g_wv_by_tag.find(tag);
    if (tit != g_wv_by_tag.end()) {
      auto it = g_wv_by_id.find(tit->second);
      if (it != g_wv_by_id.end()) inst = it->second;
    }
    if (!inst || inst->destroyed) {
      g_pending_native_evals[tag].push_back(PendingNativeEval{std::move(script), done_cb, user_data});
      pthread_mutex_unlock(&g_wv_mu);
      fprintf(stderr, "[hapsim-webview] queued native runJavaScript for unbound webTag='%s' len=%zu\n",
              tag.c_str(), code_len);
      return 0;
    }
    pthread_mutex_unlock(&g_wv_mu);
  }
  return dispatch_native_eval_to_inst(inst, tag, script, done_cb, user_data);
}

static int arkweb_host_register_proxy(const char *web_tag, const char *obj_name,
                                      const char *const *methods, size_t method_count, int is_sync) {
  if (!web_tag || !web_tag[0] || !obj_name || !obj_name[0]) return -1;
  std::string tag(web_tag);
  std::string obj(obj_name);
  std::vector<std::string> mlist;
  mlist.reserve(method_count);
  for (size_t i = 0; i < method_count && methods; i++) {
    if (methods[i] && methods[i][0]) mlist.emplace_back(methods[i]);
  }
  fprintf(stderr, "[hapsim-webview] native registerProxy webTag='%s' obj='%s' methods=%zu sync=%d\n",
          tag.c_str(), obj.c_str(), mlist.size(), is_sync);

  // Record active native proxy definition per webTag so re-binding a webTag to a newly
  // created WebView instance automatically replays all live native proxies.
  {
    pthread_mutex_lock(&g_wv_mu);
    auto &vec = g_registered_native_proxies[tag];
    bool updated = false;
    for (auto &it : vec) {
      if (it.obj_name == obj) {
        it.methods = mlist;
        it.is_sync = (is_sync != 0);
        updated = true;
        break;
      }
    }
    if (!updated) {
      vec.push_back(PendingNativeProxy{obj, mlist, is_sync != 0});
    }
    pthread_mutex_unlock(&g_wv_mu);
  }

  auto inst = find_wv_by_tag(tag);
  if (!inst || inst->destroyed) {
    pthread_mutex_lock(&g_wv_mu);
    auto tit = g_wv_by_tag.find(tag);
    if (tit != g_wv_by_tag.end()) {
      auto it = g_wv_by_id.find(tit->second);
      if (it != g_wv_by_id.end()) inst = it->second;
    }
    if (!inst || inst->destroyed) {
      g_pending_native_proxies[tag].push_back(PendingNativeProxy{obj, mlist, is_sync != 0});
      pthread_mutex_unlock(&g_wv_mu);
      return 0;
    }
    pthread_mutex_unlock(&g_wv_mu);
  }
  pthread_mutex_lock(&inst->mu);
  inst->native_proxy_objs.insert(obj);
  pthread_mutex_unlock(&inst->mu);
  dispatch_register_proxy_to_inst(inst, obj, mlist);
  return 0;
}

static int arkweb_host_delete_proxy(const char *web_tag, const char *obj_name) {
  if (!web_tag || !web_tag[0] || !obj_name || !obj_name[0]) return -1;
  {
    pthread_mutex_lock(&g_wv_mu);
    auto it = g_registered_native_proxies.find(web_tag);
    if (it != g_registered_native_proxies.end()) {
      auto &vec = it->second;
      for (auto vit = vec.begin(); vit != vec.end(); ) {
        if (vit->obj_name == obj_name) vit = vec.erase(vit);
        else ++vit;
      }
      if (vec.empty()) g_registered_native_proxies.erase(it);
    }
    pthread_mutex_unlock(&g_wv_mu);
  }
  auto inst = find_wv_by_tag(web_tag);
  if (inst) {
    pthread_mutex_lock(&inst->mu);
    inst->native_proxy_objs.erase(obj_name);
    pthread_mutex_unlock(&inst->mu);
  }
  return 0;
}

extern "C" void hapsim_webview_attach_elf_handle(void *elf_handle) {
  if (!elf_handle) return;
  auto set_bridge = reinterpret_cast<OhosArkWebSetHostBridgeFn>(
      dlsym(elf_handle, "ohos_arkweb_set_host_bridge"));
  auto dispatch_proxy = reinterpret_cast<OhosArkWebDispatchNativeProxyFn>(
      dlsym(elf_handle, "ohos_arkweb_dispatch_native_proxy"));
  g_elf_arkweb_dispatch_proxy = dispatch_proxy;
  if (set_bridge) {
    static const OhosArkWebHostBridge kBridge = {
        sizeof(OhosArkWebHostBridge),
        arkweb_host_run_javascript,
        arkweb_host_register_proxy,
        arkweb_host_delete_proxy,
    };
    set_bridge(&kBridge);
    fprintf(stderr, "[hapsim-webview] attached to libhapsim_elf ArkWeb bus (set_bridge=%p dispatch_proxy=%p)\n",
            reinterpret_cast<void *>(set_bridge), reinterpret_cast<void *>(dispatch_proxy));
  }
}

static napi_value napi_wv_bind_web_tag(napi_env env, napi_callback_info info) {
  napi_value vf = nullptr, vt = nullptr;
  g_wn.get_boolean(env, false, &vf);
  g_wn.get_boolean(env, true, &vt);

  size_t argc = 2;
  napi_value argv[2] = {nullptr, nullptr};
  if (g_wn.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 2) return vf;
  int32_t web_id = 0;
  std::string tag;
  if (g_wn.get_value_int32(env, argv[0], &web_id) != napi_ok || !wv_to_str(env, argv[1], tag) || tag.empty()) {
    return vf;
  }
  auto inst = find_wv(web_id);
  if (!inst || inst->destroyed) return vf;

  std::vector<PendingNativeProxy> pending_proxies;
  std::vector<PendingNativeEval> pending_evals;
  pthread_mutex_lock(&g_wv_mu);
  if (!inst->web_tag.empty() && inst->web_tag != tag) {
    auto old_it = g_wv_by_tag.find(inst->web_tag);
    if (old_it != g_wv_by_tag.end() && old_it->second == web_id) {
      g_wv_by_tag.erase(old_it);
    }
  }
  pthread_mutex_lock(&inst->mu);
  inst->web_tag = tag;
  pthread_mutex_unlock(&inst->mu);
  g_wv_by_tag[tag] = web_id;

  auto pit = g_pending_native_proxies.find(tag);
  if (pit != g_pending_native_proxies.end()) {
    pending_proxies = std::move(pit->second);
    g_pending_native_proxies.erase(pit);
  }
  auto rit = g_registered_native_proxies.find(tag);
  if (rit != g_registered_native_proxies.end()) {
    for (const auto &rp : rit->second) {
      bool exists = false;
      for (const auto &pp : pending_proxies) {
        if (pp.obj_name == rp.obj_name) {
          exists = true;
          break;
        }
      }
      if (!exists) pending_proxies.push_back(rp);
    }
  }
  auto eit = g_pending_native_evals.find(tag);
  if (eit != g_pending_native_evals.end()) {
    pending_evals = std::move(eit->second);
    g_pending_native_evals.erase(eit);
  }
  pthread_mutex_unlock(&g_wv_mu);

  fprintf(stderr, "[hapsim-webview] bound webTag='%s' <-> webId=%d (flushing proxies=%zu evals=%zu)\n",
          tag.c_str(), web_id, pending_proxies.size(), pending_evals.size());

  for (const auto &p : pending_proxies) {
    pthread_mutex_lock(&inst->mu);
    inst->native_proxy_objs.insert(p.obj_name);
    pthread_mutex_unlock(&inst->mu);
    dispatch_register_proxy_to_inst(inst, p.obj_name, p.methods);
  }
  for (const auto &e : pending_evals) {
    dispatch_native_eval_to_inst(inst, tag, e.code, e.done_cb, e.user_data);
  }
  return vt;
}

static napi_value napi_wv_get_info(napi_env env, napi_callback_info /*info*/) {
  napi_value obj = nullptr, vb = nullptr, vc = nullptr;
  g_wn.create_object(env, &obj);
  bool ipc = ensure_ipc_connected();
  pthread_mutex_lock(&g_wv_mu);
  int32_t cnt = static_cast<int32_t>(g_wv_by_id.size());
  pthread_mutex_unlock(&g_wv_mu);
  g_wn.set_named_property(env, obj, "mode", wv_mk_str(env, ipc ? "host-ipc" : "offscreen-wkwebview"));
  g_wn.get_boolean(env, ipc, &vb);
  g_wn.create_int32(env, cnt, &vc);
  g_wn.set_named_property(env, obj, "sockConnected", vb);
  g_wn.set_named_property(env, obj, "activeCount", vc);
  return obj;
}

static ohos_napi_value hapsim_webview_init(ohos_napi_env env_ptr, ohos_napi_value exports_ptr) {
  napi_env env = reinterpret_cast<napi_env>(env_ptr);
  napi_value exports = reinterpret_cast<napi_value>(exports_ptr);
  hapsim_nav_set_main_env(env);
  hapsim_ensure_nav_route_installed();
  if (!ensure_wv_napi()) return exports_ptr;

  WvNapiPropDesc descs[] = {
      {"create", nullptr, napi_wv_create, nullptr, nullptr, nullptr, 0, nullptr},
      {"bindCurrentNode", nullptr, napi_wv_bind_current_node, nullptr, nullptr, nullptr, 0, nullptr},
      {"bindWebTag", nullptr, napi_wv_bind_web_tag, nullptr, nullptr, nullptr, 0, nullptr},
      {"setEventCallback", nullptr, napi_wv_set_event_cb, nullptr, nullptr, nullptr, 0, nullptr},
      {"loadUrl", nullptr, napi_wv_load_url, nullptr, nullptr, nullptr, 0, nullptr},
      {"loadData", nullptr, napi_wv_load_data, nullptr, nullptr, nullptr, 0, nullptr},
      {"setFrame", nullptr, napi_wv_set_frame, nullptr, nullptr, nullptr, 0, nullptr},
      {"setVisible", nullptr, napi_wv_set_visible, nullptr, nullptr, nullptr, 0, nullptr},
      {"setUserAgent", nullptr, napi_wv_set_user_agent, nullptr, nullptr, nullptr, 0, nullptr},
      {"setCookie", nullptr, napi_wv_set_cookie, nullptr, nullptr, nullptr, 0, nullptr},
      {"getCookie", nullptr, napi_wv_get_cookie, nullptr, nullptr, nullptr, 0, nullptr},
      {"registerProxy", nullptr, napi_wv_register_proxy, nullptr, nullptr, nullptr, 0, nullptr},
      {"replyJsBridge", nullptr, napi_wv_reply_js_bridge, nullptr, nullptr, nullptr, 0, nullptr},
      {"replyLoadIntercept", nullptr, napi_wv_reply_load_intercept, nullptr, nullptr, nullptr, 0, nullptr},
      {"navigate", nullptr, napi_wv_navigate, nullptr, nullptr, nullptr, 0, nullptr},
      {"evalJs", nullptr, napi_wv_eval_js, nullptr, nullptr, nullptr, 0, nullptr},
      {"destroy", nullptr, napi_wv_destroy, nullptr, nullptr, nullptr, 0, nullptr},
      {"getInfo", nullptr, napi_wv_get_info, nullptr, nullptr, nullptr, 0, nullptr},
  };
  g_wn.define_properties(env, exports, sizeof(descs) / sizeof(descs[0]), descs);
  return exports_ptr;
}

static OhosNapiModule g_hapsim_wv_mod = {
    1, 0, "", hapsim_webview_init, "hapsim_webview", nullptr, {nullptr, nullptr, nullptr, nullptr}};
static OhosNapiModule g_hapsim_wv_mod_def = {
    1, 0, "", hapsim_webview_init, "default/hapsim_webview", nullptr, {nullptr, nullptr, nullptr, nullptr}};

extern "C" void hapsim_register_webview_module(void) {
  if (!ensure_wv_napi() || !g_wn.module_register) return;
  hapsim_video_set_rect_observer(on_video_surface_rect_changed);
  hapsim_video_set_draw_observer(on_video_surface_drawn);
  hapsim_video_set_occlude_observer(on_video_surface_occluded);
  hapsim_video_set_pointer_observer(on_video_surface_pointer);
  g_wn.module_register(&g_hapsim_wv_mod);
  g_wn.module_register(&g_hapsim_wv_mod_def);
  fprintf(stderr, "[hapsim-bridge] registered built-in NAPI module: hapsim_webview\n");
}
