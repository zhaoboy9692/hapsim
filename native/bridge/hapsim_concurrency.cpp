// hapsim_concurrency.cpp — True multi-threaded OS worker pool & EcmaVM/JSC concurrency runtime.
//
// Exposes built-in NAPI module `hapsim_concurrency` (`requireNapi('hapsim_concurrency')`):
//   - getInfo() -> { ready, threads, activeTasks, completedTasks, activeWorkers, engine }
//   - runTask(fnSource, argsJson, opts?) -> Promise<{ ok, resultJson?, error?, threadId, durationMs }>
//   - runAbcModule(abcPath, entryPoint?) -> Promise<{ ok, error?, threadId, durationMs }>
//   - createWorker(scriptSource, onMessage, onError?) -> number (workerId)
//   - postWorkerMessage(workerId, msgJson) -> boolean
//   - terminateWorker(workerId) -> boolean
//
// Each OS pthread owns an isolated JavaScriptCore JSContextGroupRef + JSGlobalContextRef for
// true multi-core parallel JS execution without blocking the ArkUI/ArkTS main thread, and also
// supports isolated Ark `EcmaVM` execution (`JSNApi::CreateEcmaVM` / `ExecuteModuleBuffer`) for
// .abc modules with full exception isolation and safe fallback.

#include <JavaScriptCore/JavaScriptCore.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "../elf/ohos_elf.h"

namespace {

// ============================================================================
// 1. Minimal NAPI dynamic bindings (matches hapsim_webview.mm / hapsim_net.mm)
// ============================================================================
typedef void *napi_env;
typedef void *napi_value;
typedef void *napi_callback_info;
typedef void *napi_deferred;
typedef void *napi_threadsafe_function;
typedef int napi_status;
typedef napi_value (*napi_callback)(napi_env, napi_callback_info);
typedef void (*napi_finalize)(napi_env, void *, void *);
typedef void (*napi_threadsafe_function_call_js)(napi_env, napi_value, void *, void *);

enum { napi_ok = 0 };
enum { napi_tsfn_nonblocking = 0, napi_tsfn_blocking = 1 };
enum { napi_tsfn_release = 0 };

struct ConcNapiPropDesc {
  const char *utf8name;
  napi_value name;
  napi_callback method;
  napi_callback getter;
  napi_callback setter;
  napi_value value;
  uint32_t attributes;
  void *data;
};

struct ConcNapiApi {
  bool ready = false;
  void (*module_register)(OhosNapiModule *) = nullptr;
  napi_status (*define_properties)(napi_env, napi_value, size_t, const ConcNapiPropDesc *) = nullptr;
  napi_status (*get_cb_info)(napi_env, napi_callback_info, size_t *, napi_value *, napi_value *, void **) = nullptr;
  napi_status (*get_undefined)(napi_env, napi_value *) = nullptr;
  napi_status (*get_boolean)(napi_env, bool, napi_value *) = nullptr;
  napi_status (*get_value_int32)(napi_env, napi_value, int32_t *) = nullptr;
  napi_status (*get_value_double)(napi_env, napi_value, double *) = nullptr;
  napi_status (*get_value_string_utf8)(napi_env, napi_value, char *, size_t, size_t *) = nullptr;
  napi_status (*create_string_utf8)(napi_env, const char *, size_t, napi_value *) = nullptr;
  napi_status (*create_int32)(napi_env, int32_t, napi_value *) = nullptr;
  napi_status (*create_double)(napi_env, double, napi_value *) = nullptr;
  napi_status (*create_object)(napi_env, napi_value *) = nullptr;
  napi_status (*set_named_property)(napi_env, napi_value, const char *, napi_value) = nullptr;
  napi_status (*get_named_property)(napi_env, napi_value, const char *, napi_value *) = nullptr;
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

static ConcNapiApi g_cn;

template <typename T>
static bool load_cn_sym(T &out, const char *name) {
  out = reinterpret_cast<T>(dlsym(RTLD_DEFAULT, name));
  return out != nullptr;
}

static bool ensure_cn_napi() {
  if (g_cn.ready) return true;
  bool ok = true;
  ok &= load_cn_sym(g_cn.module_register, "napi_module_register");
  ok &= load_cn_sym(g_cn.define_properties, "napi_define_properties");
  ok &= load_cn_sym(g_cn.get_cb_info, "napi_get_cb_info");
  ok &= load_cn_sym(g_cn.get_undefined, "napi_get_undefined");
  ok &= load_cn_sym(g_cn.get_boolean, "napi_get_boolean");
  ok &= load_cn_sym(g_cn.get_value_int32, "napi_get_value_int32");
  ok &= load_cn_sym(g_cn.get_value_double, "napi_get_value_double");
  ok &= load_cn_sym(g_cn.get_value_string_utf8, "napi_get_value_string_utf8");
  ok &= load_cn_sym(g_cn.create_string_utf8, "napi_create_string_utf8");
  ok &= load_cn_sym(g_cn.create_int32, "napi_create_int32");
  ok &= load_cn_sym(g_cn.create_double, "napi_create_double");
  ok &= load_cn_sym(g_cn.create_object, "napi_create_object");
  ok &= load_cn_sym(g_cn.set_named_property, "napi_set_named_property");
  ok &= load_cn_sym(g_cn.get_named_property, "napi_get_named_property");
  ok &= load_cn_sym(g_cn.call_function, "napi_call_function");
  ok &= load_cn_sym(g_cn.create_promise, "napi_create_promise");
  ok &= load_cn_sym(g_cn.resolve_deferred, "napi_resolve_deferred");
  ok &= load_cn_sym(g_cn.reject_deferred, "napi_reject_deferred");
  ok &= load_cn_sym(g_cn.create_threadsafe_function, "napi_create_threadsafe_function");
  ok &= load_cn_sym(g_cn.call_threadsafe_function, "napi_call_threadsafe_function");
  ok &= load_cn_sym(g_cn.release_threadsafe_function, "napi_release_threadsafe_function");
  g_cn.ready = ok;
  return ok;
}

static napi_value mk_str(napi_env env, const std::string &s) {
  napi_value v = nullptr;
  g_cn.create_string_utf8(env, s.c_str(), s.size(), &v);
  return v;
}

static bool to_str(napi_env env, napi_value v, std::string &out) {
  if (!v) return false;
  size_t len = 0;
  if (g_cn.get_value_string_utf8(env, v, nullptr, 0, &len) != napi_ok) return false;
  out.resize(len);
  if (len > 0) {
    size_t got = 0;
    if (g_cn.get_value_string_utf8(env, v, &out[0], len + 1, &got) != napi_ok) return false;
    out.resize(got);
  }
  return true;
}

static inline double now_ms() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<double>(ts.tv_sec) * 1000.0 + static_cast<double>(ts.tv_nsec) / 1e6;
}

// ============================================================================
// 2. Ark EcmaVM dynamic symbols for isolated .abc module execution
// ============================================================================
struct ArkVmApi {
  bool probed = false;
  bool available = false;
  void (*options_ctor)(void *) = nullptr;
  void *(*create_ecma_vm)(const void *) = nullptr;
  void (*destroy_jsvm)(void *) = nullptr;
  bool (*exec_module_buf)(void *, const uint8_t *, int32_t, const std::string &, bool) = nullptr;
  void (*exec_pending_job)(const void *) = nullptr;
  bool (*has_exception)(const void *) = nullptr;
};

static ArkVmApi g_ark;
static std::mutex g_ark_mu;

static bool ensure_ark_vm_api() {
  std::lock_guard<std::mutex> lk(g_ark_mu);
  if (g_ark.probed) return g_ark.available;
  g_ark.probed = true;
  g_ark.options_ctor = reinterpret_cast<void (*)(void *)>(
      dlsym(RTLD_DEFAULT, "_ZN5panda10ecmascript16JSRuntimeOptionsC1Ev"));
  g_ark.create_ecma_vm = reinterpret_cast<void *(*)(const void *)>(
      dlsym(RTLD_DEFAULT, "_ZN5panda6JSNApi12CreateEcmaVMERKNS_10ecmascript16JSRuntimeOptionsE"));
  g_ark.destroy_jsvm = reinterpret_cast<void (*)(void *)>(
      dlsym(RTLD_DEFAULT, "_ZN5panda6JSNApi11DestroyJSVMEPNS_10ecmascript6EcmaVME"));
  g_ark.exec_module_buf = reinterpret_cast<bool (*)(void *, const uint8_t *, int32_t, const std::string &, bool)>(
      dlsym(RTLD_DEFAULT, "_ZN5panda6JSNApi19ExecuteModuleBufferEPNS_10ecmascript6EcmaVMEPKhiRKNSt3__112basic_stringIcNS6_11char_traitsIcEENS6_9allocatorIcEEEEb"));
  g_ark.exec_pending_job = reinterpret_cast<void (*)(const void *)>(
      dlsym(RTLD_DEFAULT, "_ZN5panda6JSNApi17ExecutePendingJobEPKNS_10ecmascript6EcmaVME"));
  g_ark.has_exception = reinterpret_cast<bool (*)(const void *)>(
      dlsym(RTLD_DEFAULT, "_ZN5panda6JSNApi19HasPendingExceptionEPKNS_10ecmascript6EcmaVME"));
  g_ark.available = (g_ark.options_ctor && g_ark.create_ecma_vm && g_ark.destroy_jsvm && g_ark.exec_module_buf);
  return g_ark.available;
}

// ============================================================================
// 3. JavaScriptCore helpers (per-OS-thread isolated JSContextGroup + JSGlobalContext)
// ============================================================================
static std::string jsc_str_to_utf8(JSStringRef s) {
  if (!s) return {};
  size_t max_len = JSStringGetMaximumUTF8CStringSize(s);
  if (max_len == 0) return {};
  std::string out(max_len, '\0');
  size_t written = JSStringGetUTF8CString(s, &out[0], max_len);
  if (written > 0 && out[written - 1] == '\0') written--;
  out.resize(written);
  return out;
}

static std::string jsc_val_to_utf8(JSContextRef ctx, JSValueRef val) {
  if (!val) return {};
  JSValueRef exc = nullptr;
  JSStringRef s = JSValueToStringCopy(ctx, val, &exc);
  if (!s) return {};
  std::string res = jsc_str_to_utf8(s);
  JSStringRelease(s);
  return res;
}

static JSValueRef jsc_console_log(JSContextRef ctx, JSObjectRef /*fn*/, JSObjectRef /*thisObj*/,
                                  size_t argc, const JSValueRef argv[], JSValueRef * /*exc*/) {
  std::string line;
  for (size_t i = 0; i < argc; i++) {
    if (i > 0) line.push_back(' ');
    line += jsc_val_to_utf8(ctx, argv[i]);
  }
  fprintf(stderr, "[hapsim-worker-js] %s\n", line.c_str());
  return JSValueMakeUndefined(ctx);
}

static void install_jsc_base_env(JSGlobalContextRef ctx) {
  JSObjectRef global = JSContextGetGlobalObject(ctx);
  JSStringRef console_k = JSStringCreateWithUTF8CString("console");
  JSObjectRef console_obj = JSObjectMake(ctx, nullptr, nullptr);
  JSStringRef log_k = JSStringCreateWithUTF8CString("log");
  JSStringRef warn_k = JSStringCreateWithUTF8CString("warn");
  JSStringRef err_k = JSStringCreateWithUTF8CString("error");
  JSObjectRef log_fn = JSObjectMakeFunctionWithCallback(ctx, log_k, jsc_console_log);
  JSObjectSetProperty(ctx, console_obj, log_k, log_fn, kJSPropertyAttributeNone, nullptr);
  JSObjectSetProperty(ctx, console_obj, warn_k, log_fn, kJSPropertyAttributeNone, nullptr);
  JSObjectSetProperty(ctx, console_obj, err_k, log_fn, kJSPropertyAttributeNone, nullptr);
  JSObjectSetProperty(ctx, global, console_k, console_obj, kJSPropertyAttributeNone, nullptr);
  JSStringRelease(console_k);
  JSStringRelease(log_k);
  JSStringRelease(warn_k);
  JSStringRelease(err_k);
}

// ============================================================================
// 4. Thread Pool (4..8 real OS pthreads for `runTask` & `runAbcModule`)
// ============================================================================
enum class PoolJobKind { JsTask, AbcModule };

struct PoolJob {
  PoolJobKind kind = PoolJobKind::JsTask;
  std::string fn_or_path;
  std::string args_or_entry;
  int32_t timeout_ms = 10000;
  napi_deferred deferred = nullptr;
  napi_threadsafe_function tsfn = nullptr;
};

struct PoolResult {
  napi_deferred deferred = nullptr;
  napi_threadsafe_function tsfn = nullptr;
  bool ok = false;
  std::string result_json;
  std::string error;
  int32_t thread_id = 0;
  double duration_ms = 0.0;
};

static std::mutex g_pool_mu;
static std::condition_variable g_pool_cv;
static std::deque<std::unique_ptr<PoolJob>> g_pool_queue;
static std::vector<std::thread> g_pool_threads;
static bool g_pool_started = false;
static bool g_pool_stop = false;
static int32_t g_pool_size = 0;
static std::atomic<int32_t> g_active_tasks{0};
static std::atomic<int64_t> g_completed_tasks{0};
static std::atomic<int32_t> g_active_workers{0};

static void deliver_pool_result_on_main(napi_env env, napi_value /*js_cb*/, void * /*ctx*/, void *data) {
  auto *res = static_cast<PoolResult *>(data);
  if (!res) return;
  if (env && res->deferred) {
    napi_value obj = nullptr;
    g_cn.create_object(env, &obj);
    napi_value vok = nullptr, vtid = nullptr, vdur = nullptr;
    g_cn.get_boolean(env, res->ok, &vok);
    g_cn.create_int32(env, res->thread_id, &vtid);
    g_cn.create_double(env, res->duration_ms, &vdur);
    g_cn.set_named_property(env, obj, "ok", vok);
    g_cn.set_named_property(env, obj, "threadId", vtid);
    g_cn.set_named_property(env, obj, "durationMs", vdur);
    if (res->ok) {
      g_cn.set_named_property(env, obj, "resultJson", mk_str(env, res->result_json));
    } else {
      g_cn.set_named_property(env, obj, "error", mk_str(env, res->error));
    }
    g_cn.resolve_deferred(env, res->deferred, obj);
  }
  if (res->tsfn) {
    g_cn.release_threadsafe_function(res->tsfn, napi_tsfn_release);
  }
  delete res;
}

static bool execute_js_task_in_jsc(JSGlobalContextRef ctx, const std::string &fn_source,
                                   const std::string &args_json, std::string &out_result_json,
                                   std::string &out_error) {
  // Set __hapsim_fn_src and __hapsim_args_json on global safely without string escaping pitfalls.
  JSObjectRef global = JSContextGetGlobalObject(ctx);
  JSStringRef k_src = JSStringCreateWithUTF8CString("__hapsim_fn_src");
  JSStringRef k_args = JSStringCreateWithUTF8CString("__hapsim_args_json");
  JSStringRef v_src = JSStringCreateWithUTF8CString(fn_source.c_str());
  JSStringRef v_args = JSStringCreateWithUTF8CString(args_json.empty() ? "[]" : args_json.c_str());

  JSObjectSetProperty(ctx, global, k_src, JSValueMakeString(ctx, v_src), kJSPropertyAttributeNone, nullptr);
  JSObjectSetProperty(ctx, global, k_args, JSValueMakeString(ctx, v_args), kJSPropertyAttributeNone, nullptr);
  JSStringRelease(k_src);
  JSStringRelease(k_args);
  JSStringRelease(v_src);
  JSStringRelease(v_args);

  static const char *kHarness = R"JS(
(function() {
  var src = String(globalThis.__hapsim_fn_src || '').trim();
  var argsRaw = String(globalThis.__hapsim_args_json || '[]');
  var args = [];
  try {
    var parsed = JSON.parse(argsRaw);
    args = Array.isArray(parsed) ? parsed : [parsed];
  } catch (e) {
    args = [];
  }
  var fn = null;
  try {
    fn = (0, eval)('(' + src + ')');
  } catch (e1) {
    try {
      fn = new Function('return (' + src + ')')();
    } catch (e2) {
      fn = new Function('args', src);
      var r0 = fn(args);
      return JSON.stringify(r0 === undefined ? null : r0);
    }
  }
  if (typeof fn !== 'function') {
    return JSON.stringify(fn === undefined ? null : fn);
  }
  var r = fn.apply(undefined, args);
  if (r && typeof r.then === 'function') {
    globalThis.__hapsim_async_done = false;
    globalThis.__hapsim_async_ok = false;
    globalThis.__hapsim_async_val = 'null';
    globalThis.__hapsim_async_err = '';
    r.then(
      function(v) {
        globalThis.__hapsim_async_ok = true;
        globalThis.__hapsim_async_val = JSON.stringify(v === undefined ? null : v);
        globalThis.__hapsim_async_done = true;
      },
      function(err) {
        globalThis.__hapsim_async_ok = false;
        globalThis.__hapsim_async_err = String(err && err.stack ? err.stack : err);
        globalThis.__hapsim_async_done = true;
      }
    );
    return '__HAPSIM_PENDING_PROMISE__';
  }
  return JSON.stringify(r === undefined ? null : r);
})()
)JS";

  JSStringRef script = JSStringCreateWithUTF8CString(kHarness);
  JSValueRef exc = nullptr;
  JSValueRef ret = JSEvaluateScript(ctx, script, nullptr, nullptr, 1, &exc);
  JSStringRelease(script);

  if (exc) {
    out_error = jsc_val_to_utf8(ctx, exc);
    return false;
  }
  std::string s = jsc_val_to_utf8(ctx, ret);
  if (s == "__HAPSIM_PENDING_PROMISE__") {
    // Microtasks in JSC drain on JSEvaluateScript completion; check settled flags.
    JSStringRef k_done = JSStringCreateWithUTF8CString("__hapsim_async_done");
    JSStringRef k_ok = JSStringCreateWithUTF8CString("__hapsim_async_ok");
    JSStringRef k_val = JSStringCreateWithUTF8CString("__hapsim_async_val");
    JSStringRef k_err = JSStringCreateWithUTF8CString("__hapsim_async_err");
    bool done = JSValueToBoolean(ctx, JSObjectGetProperty(ctx, global, k_done, nullptr));
    bool ok = JSValueToBoolean(ctx, JSObjectGetProperty(ctx, global, k_ok, nullptr));
    std::string val = jsc_val_to_utf8(ctx, JSObjectGetProperty(ctx, global, k_val, nullptr));
    std::string err = jsc_val_to_utf8(ctx, JSObjectGetProperty(ctx, global, k_err, nullptr));
    JSStringRelease(k_done);
    JSStringRelease(k_ok);
    JSStringRelease(k_val);
    JSStringRelease(k_err);
    if (!done) {
      out_error = "async task did not settle synchronously in worker microtask queue";
      return false;
    }
    if (!ok) {
      out_error = err.empty() ? "promise rejected" : err;
      return false;
    }
    out_result_json = val;
    return true;
  }
  out_result_json = s.empty() ? "null" : s;
  return true;
}

static bool execute_abc_in_ark_vm(const std::string &abc_path, const std::string &entry_point,
                                  std::string &out_error) {
  if (!ensure_ark_vm_api()) {
    out_error = "libark_jsruntime EcmaVM worker symbols unavailable";
    return false;
  }
  int fd = open(abc_path.c_str(), O_RDONLY);
  if (fd < 0) {
    out_error = std::string("open abc failed: ") + strerror(errno);
    return false;
  }
  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > 128 * 1024 * 1024) {
    close(fd);
    out_error = "invalid abc file size";
    return false;
  }
  std::vector<uint8_t> buf(static_cast<size_t>(st.st_size));
  ssize_t nr = read(fd, buf.data(), buf.size());
  close(fd);
  if (nr != st.st_size) {
    out_error = "short read on abc file";
    return false;
  }

  // Verified by disassembly of JSNApi::CreateJSVM: sizeof(JSRuntimeOptions) == 0x4a8.
  // Allocate a generous 2048-byte zero-initialized aligned buffer and construct via JSRuntimeOptionsC1Ev.
  alignas(16) uint8_t opt_storage[2048];
  memset(opt_storage, 0, sizeof(opt_storage));
  g_ark.options_ctor(opt_storage);

  void *vm = g_ark.create_ecma_vm(opt_storage);
  if (!vm) {
    out_error = "JSNApi::CreateEcmaVM returned null";
    return false;
  }
  std::string ep = entry_point.empty() ? abc_path : entry_point;
  bool ok = g_ark.exec_module_buf(vm, buf.data(), static_cast<int32_t>(buf.size()), ep, false);
  if (ok && g_ark.exec_pending_job) {
    g_ark.exec_pending_job(vm);
  }
  if (g_ark.has_exception && g_ark.has_exception(vm)) {
    ok = false;
    out_error = "uncaught ArkJS exception in worker EcmaVM";
  } else if (!ok) {
    out_error = "JSNApi::ExecuteModuleBuffer returned false";
  }
  g_ark.destroy_jsvm(vm);
  return ok;
}

static void pool_worker_main(int32_t worker_idx) {
  char tname[32];
  snprintf(tname, sizeof(tname), "hapsim-pool-%d", worker_idx);
  pthread_setname_np(tname);

  JSContextGroupRef group = JSContextGroupCreate();
  JSGlobalContextRef ctx = JSGlobalContextCreateInGroup(group, nullptr);
  install_jsc_base_env(ctx);

  while (true) {
    std::unique_ptr<PoolJob> job;
    {
      std::unique_lock<std::mutex> lk(g_pool_mu);
      g_pool_cv.wait(lk, [] { return g_pool_stop || !g_pool_queue.empty(); });
      if (g_pool_stop && g_pool_queue.empty()) break;
      job = std::move(g_pool_queue.front());
      g_pool_queue.pop_front();
    }

    g_active_tasks.fetch_add(1, std::memory_order_relaxed);
    double t0 = now_ms();
    auto *res = new PoolResult();
    res->deferred = job->deferred;
    res->tsfn = job->tsfn;
    res->thread_id = worker_idx;

    if (job->kind == PoolJobKind::JsTask) {
      res->ok = execute_js_task_in_jsc(ctx, job->fn_or_path, job->args_or_entry,
                                       res->result_json, res->error);
    } else {
      res->ok = execute_abc_in_ark_vm(job->fn_or_path, job->args_or_entry, res->error);
      if (res->ok) res->result_json = "true";
    }

    res->duration_ms = now_ms() - t0;
    g_active_tasks.fetch_sub(1, std::memory_order_relaxed);
    g_completed_tasks.fetch_add(1, std::memory_order_relaxed);

    if (res->tsfn) {
      g_cn.call_threadsafe_function(res->tsfn, res, napi_tsfn_blocking);
    } else {
      delete res;
    }
  }

  JSGlobalContextRelease(ctx);
  JSContextGroupRelease(group);
}

static void ensure_pool_started() {
  std::lock_guard<std::mutex> lk(g_pool_mu);
  if (g_pool_started) return;
  long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
  int32_t n = static_cast<int32_t>(std::max<long>(4, std::min<long>(8, ncpu > 0 ? ncpu : 4)));
  if (const char *e = getenv("HAPSIM_CONCURRENCY_THREADS")) {
    int v = atoi(e);
    if (v >= 2 && v <= 16) n = v;
  }
  g_pool_size = n;
  g_pool_started = true;
  g_pool_threads.reserve(static_cast<size_t>(n));
  for (int32_t i = 0; i < n; i++) {
    g_pool_threads.emplace_back(pool_worker_main, i + 1);
    g_pool_threads.back().detach();
  }
}

// ============================================================================
// 5. Dedicated OS ThreadWorker Registry (`createWorker` / `postWorkerMessage` / `terminateWorker`)
// ============================================================================
struct WorkerEventPayload {
  bool is_error = false;
  std::string text;
};

struct DedicatedWorker {
  int32_t id = 0;
  std::string script_source;
  napi_threadsafe_function tsfn_msg = nullptr;
  napi_threadsafe_function tsfn_err = nullptr;
  std::mutex mu;
  std::condition_variable cv;
  std::deque<std::string> inbox;
  bool terminated = false;
};

static std::mutex g_workers_mu;
static std::unordered_map<int32_t, std::shared_ptr<DedicatedWorker>> g_workers;
static std::atomic<int32_t> g_next_worker_id{1};

static void deliver_worker_cb_on_main(napi_env env, napi_value js_cb, void * /*ctx*/, void *data) {
  auto *ev = static_cast<WorkerEventPayload *>(data);
  if (!ev) return;
  if (env && js_cb) {
    napi_value undef = nullptr;
    g_cn.get_undefined(env, &undef);
    napi_value arg = mk_str(env, ev->text);
    g_cn.call_function(env, undef, js_cb, 1, &arg, nullptr);
  }
  delete ev;
}

static thread_local DedicatedWorker *tl_current_worker = nullptr;

static JSValueRef jsc_worker_post_message(JSContextRef ctx, JSObjectRef /*fn*/, JSObjectRef /*thisObj*/,
                                          size_t argc, const JSValueRef argv[], JSValueRef * /*exc*/) {
  DedicatedWorker *w = tl_current_worker;
  if (!w || !w->tsfn_msg || argc < 1) return JSValueMakeUndefined(ctx);
  JSValueRef exc = nullptr;
  JSStringRef jstr = JSValueCreateJSONString(ctx, argv[0], 0, &exc);
  std::string payload = jstr ? jsc_str_to_utf8(jstr) : "null";
  if (jstr) JSStringRelease(jstr);

  auto *ev = new WorkerEventPayload();
  ev->is_error = false;
  ev->text = std::move(payload);
  g_cn.call_threadsafe_function(w->tsfn_msg, ev, napi_tsfn_nonblocking);
  return JSValueMakeUndefined(ctx);
}

static JSValueRef jsc_worker_close(JSContextRef ctx, JSObjectRef /*fn*/, JSObjectRef /*thisObj*/,
                                   size_t /*argc*/, const JSValueRef[] /*argv*/, JSValueRef * /*exc*/) {
  DedicatedWorker *w = tl_current_worker;
  if (w) {
    std::lock_guard<std::mutex> lk(w->mu);
    w->terminated = true;
    w->cv.notify_all();
  }
  return JSValueMakeUndefined(ctx);
}

static void dedicated_worker_main(std::shared_ptr<DedicatedWorker> w) {
  char tname[32];
  snprintf(tname, sizeof(tname), "hapsim-wrk-%d", w->id);
  pthread_setname_np(tname);
  g_active_workers.fetch_add(1, std::memory_order_relaxed);
  tl_current_worker = w.get();

  JSContextGroupRef group = JSContextGroupCreate();
  JSGlobalContextRef ctx = JSGlobalContextCreateInGroup(group, nullptr);
  install_jsc_base_env(ctx);

  // Install `workerPort` & `self` compatible with OpenHarmony `@ohos.worker`
  JSObjectRef global = JSContextGetGlobalObject(ctx);
  JSObjectRef port = JSObjectMake(ctx, nullptr, nullptr);
  JSStringRef k_post = JSStringCreateWithUTF8CString("postMessage");
  JSStringRef k_close = JSStringCreateWithUTF8CString("close");
  JSStringRef k_wp = JSStringCreateWithUTF8CString("workerPort");
  JSStringRef k_self = JSStringCreateWithUTF8CString("self");
  JSObjectRef fn_post = JSObjectMakeFunctionWithCallback(ctx, k_post, jsc_worker_post_message);
  JSObjectRef fn_close = JSObjectMakeFunctionWithCallback(ctx, k_close, jsc_worker_close);
  JSObjectSetProperty(ctx, port, k_post, fn_post, kJSPropertyAttributeNone, nullptr);
  JSObjectSetProperty(ctx, port, k_close, fn_close, kJSPropertyAttributeNone, nullptr);
  JSObjectSetProperty(ctx, global, k_wp, port, kJSPropertyAttributeNone, nullptr);
  JSObjectSetProperty(ctx, global, k_post, fn_post, kJSPropertyAttributeNone, nullptr);
  JSObjectSetProperty(ctx, global, k_close, fn_close, kJSPropertyAttributeNone, nullptr);
  JSObjectSetProperty(ctx, global, k_self, global, kJSPropertyAttributeNone, nullptr);
  JSStringRelease(k_post);
  JSStringRelease(k_close);
  JSStringRelease(k_wp);
  JSStringRelease(k_self);

  // Evaluate worker boot script
  if (!w->script_source.empty()) {
    JSStringRef s = JSStringCreateWithUTF8CString(w->script_source.c_str());
    JSValueRef exc = nullptr;
    JSEvaluateScript(ctx, s, nullptr, nullptr, 1, &exc);
    JSStringRelease(s);
    if (exc && w->tsfn_err) {
      auto *ev = new WorkerEventPayload();
      ev->is_error = true;
      ev->text = jsc_val_to_utf8(ctx, exc);
      g_cn.call_threadsafe_function(w->tsfn_err, ev, napi_tsfn_nonblocking);
    }
  }

  static const char *kDispatchMsg = R"JS(
(function() {
  var raw = String(globalThis.__hapsim_wmsg || 'null');
  var data = null;
  try { data = JSON.parse(raw); } catch (e) { data = raw; }
  var ev = { data: data };
  if (globalThis.workerPort && typeof globalThis.workerPort.onmessage === 'function') {
    globalThis.workerPort.onmessage(ev);
  } else if (typeof globalThis.onmessage === 'function') {
    globalThis.onmessage(ev);
  }
})()
)JS";
  JSStringRef dispatch_script = JSStringCreateWithUTF8CString(kDispatchMsg);
  JSStringRef k_wmsg = JSStringCreateWithUTF8CString("__hapsim_wmsg");

  while (true) {
    std::string msg;
    {
      std::unique_lock<std::mutex> lk(w->mu);
      w->cv.wait(lk, [&] { return w->terminated || !w->inbox.empty(); });
      if (w->terminated && w->inbox.empty()) break;
      msg = std::move(w->inbox.front());
      w->inbox.pop_front();
    }
    JSStringRef ms = JSStringCreateWithUTF8CString(msg.c_str());
    JSObjectSetProperty(ctx, global, k_wmsg, JSValueMakeString(ctx, ms), kJSPropertyAttributeNone, nullptr);
    JSStringRelease(ms);
    JSValueRef exc = nullptr;
    JSEvaluateScript(ctx, dispatch_script, nullptr, nullptr, 1, &exc);
    if (exc && w->tsfn_err) {
      auto *ev = new WorkerEventPayload();
      ev->is_error = true;
      ev->text = jsc_val_to_utf8(ctx, exc);
      g_cn.call_threadsafe_function(w->tsfn_err, ev, napi_tsfn_nonblocking);
    }
  }

  JSStringRelease(dispatch_script);
  JSStringRelease(k_wmsg);
  JSGlobalContextRelease(ctx);
  JSContextGroupRelease(group);
  tl_current_worker = nullptr;

  if (w->tsfn_msg) g_cn.release_threadsafe_function(w->tsfn_msg, napi_tsfn_release);
  if (w->tsfn_err) g_cn.release_threadsafe_function(w->tsfn_err, napi_tsfn_release);
  g_active_workers.fetch_sub(1, std::memory_order_relaxed);
}

// ============================================================================
// 6. NAPI Exports
// ============================================================================
static napi_value napi_conc_get_info(napi_env env, napi_callback_info /*info*/) {
  ensure_pool_started();
  napi_value obj = nullptr;
  g_cn.create_object(env, &obj);
  napi_value vready = nullptr, vthreads = nullptr, vact = nullptr, vcomp = nullptr, vwrk = nullptr, vark = nullptr;
  g_cn.get_boolean(env, true, &vready);
  g_cn.create_int32(env, g_pool_size, &vthreads);
  g_cn.create_int32(env, g_active_tasks.load(std::memory_order_relaxed), &vact);
  g_cn.create_double(env, static_cast<double>(g_completed_tasks.load(std::memory_order_relaxed)), &vcomp);
  g_cn.create_int32(env, g_active_workers.load(std::memory_order_relaxed), &vwrk);
  g_cn.get_boolean(env, ensure_ark_vm_api(), &vark);
  g_cn.set_named_property(env, obj, "ready", vready);
  g_cn.set_named_property(env, obj, "threads", vthreads);
  g_cn.set_named_property(env, obj, "activeTasks", vact);
  g_cn.set_named_property(env, obj, "completedTasks", vcomp);
  g_cn.set_named_property(env, obj, "activeWorkers", vwrk);
  g_cn.set_named_property(env, obj, "arkVmSupported", vark);
  g_cn.set_named_property(env, obj, "engine", mk_str(env, "os-pthread-jsc+arkvm"));
  return obj;
}

static napi_value enqueue_pool_job(napi_env env, PoolJobKind kind, const std::string &a,
                                   const std::string &b, int32_t timeout_ms) {
  ensure_pool_started();
  napi_deferred def = nullptr;
  napi_value promise = nullptr;
  if (g_cn.create_promise(env, &def, &promise) != napi_ok || !def || !promise) {
    napi_value undef = nullptr;
    g_cn.get_undefined(env, &undef);
    return undef;
  }

  napi_threadsafe_function tsfn = nullptr;
  napi_value rname = mk_str(env, "hapsim_concurrency.pool");
  if (g_cn.create_threadsafe_function(env, nullptr, nullptr, rname, 0, 1, nullptr, nullptr,
                                      nullptr, deliver_pool_result_on_main, &tsfn) != napi_ok ||
      !tsfn) {
    napi_value obj = nullptr, vf = nullptr;
    g_cn.create_object(env, &obj);
    g_cn.get_boolean(env, false, &vf);
    g_cn.set_named_property(env, obj, "ok", vf);
    g_cn.set_named_property(env, obj, "error", mk_str(env, "create_threadsafe_function failed"));
    g_cn.resolve_deferred(env, def, obj);
    return promise;
  }

  auto job = std::make_unique<PoolJob>();
  job->kind = kind;
  job->fn_or_path = a;
  job->args_or_entry = b;
  job->timeout_ms = timeout_ms;
  job->deferred = def;
  job->tsfn = tsfn;
  {
    std::lock_guard<std::mutex> lk(g_pool_mu);
    g_pool_queue.push_back(std::move(job));
  }
  g_pool_cv.notify_one();
  return promise;
}

static napi_value napi_conc_run_task(napi_env env, napi_callback_info info) {
  size_t argc = 3;
  napi_value argv[3] = {nullptr, nullptr, nullptr};
  g_cn.get_cb_info(env, info, &argc, argv, nullptr, nullptr);
  std::string fn_src, args_json = "[]";
  if (argc >= 1 && argv[0]) to_str(env, argv[0], fn_src);
  if (argc >= 2 && argv[1]) to_str(env, argv[1], args_json);
  int32_t timeout_ms = 10000;
  if (argc >= 3 && argv[2]) {
    napi_value tv = nullptr;
    if (g_cn.get_named_property(env, argv[2], "timeoutMs", &tv) == napi_ok && tv) {
      int32_t t = 0;
      if (g_cn.get_value_int32(env, tv, &t) == napi_ok && t >= 50) timeout_ms = t;
    }
  }
  return enqueue_pool_job(env, PoolJobKind::JsTask, fn_src, args_json, timeout_ms);
}

static napi_value napi_conc_run_abc(napi_env env, napi_callback_info info) {
  size_t argc = 2;
  napi_value argv[2] = {nullptr, nullptr};
  g_cn.get_cb_info(env, info, &argc, argv, nullptr, nullptr);
  std::string abc_path, entry_point;
  if (argc >= 1 && argv[0]) to_str(env, argv[0], abc_path);
  if (argc >= 2 && argv[1]) to_str(env, argv[1], entry_point);
  return enqueue_pool_job(env, PoolJobKind::AbcModule, abc_path, entry_point, 10000);
}

static napi_value napi_conc_create_worker(napi_env env, napi_callback_info info) {
  size_t argc = 3;
  napi_value argv[3] = {nullptr, nullptr, nullptr};
  g_cn.get_cb_info(env, info, &argc, argv, nullptr, nullptr);
  napi_value zero = nullptr;
  g_cn.create_int32(env, 0, &zero);
  if (argc < 2 || !argv[0] || !argv[1]) return zero;

  std::string script_src;
  if (!to_str(env, argv[0], script_src)) return zero;

  auto w = std::make_shared<DedicatedWorker>();
  w->id = g_next_worker_id.fetch_add(1, std::memory_order_relaxed);
  w->script_source = std::move(script_src);

  napi_value rname = mk_str(env, "hapsim_concurrency.worker.msg");
  if (g_cn.create_threadsafe_function(env, argv[1], nullptr, rname, 0, 1, nullptr, nullptr,
                                      nullptr, deliver_worker_cb_on_main, &w->tsfn_msg) != napi_ok) {
    return zero;
  }
  if (argc >= 3 && argv[2]) {
    napi_value ename = mk_str(env, "hapsim_concurrency.worker.err");
    g_cn.create_threadsafe_function(env, argv[2], nullptr, ename, 0, 1, nullptr, nullptr,
                                    nullptr, deliver_worker_cb_on_main, &w->tsfn_err);
  }

  {
    std::lock_guard<std::mutex> lk(g_workers_mu);
    g_workers[w->id] = w;
  }
  std::thread(dedicated_worker_main, w).detach();

  napi_value wid = nullptr;
  g_cn.create_int32(env, w->id, &wid);
  return wid;
}

static napi_value napi_conc_post_worker(napi_env env, napi_callback_info info) {
  napi_value vf = nullptr, vt = nullptr;
  g_cn.get_boolean(env, false, &vf);
  g_cn.get_boolean(env, true, &vt);
  size_t argc = 2;
  napi_value argv[2] = {nullptr, nullptr};
  if (g_cn.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 2) return vf;
  int32_t wid = 0;
  std::string msg;
  if (g_cn.get_value_int32(env, argv[0], &wid) != napi_ok || !to_str(env, argv[1], msg)) return vf;

  std::shared_ptr<DedicatedWorker> w;
  {
    std::lock_guard<std::mutex> lk(g_workers_mu);
    auto it = g_workers.find(wid);
    if (it != g_workers.end()) w = it->second;
  }
  if (!w) return vf;
  {
    std::lock_guard<std::mutex> lk(w->mu);
    if (w->terminated) return vf;
    w->inbox.push_back(std::move(msg));
  }
  w->cv.notify_one();
  return vt;
}

static napi_value napi_conc_terminate_worker(napi_env env, napi_callback_info info) {
  napi_value vf = nullptr, vt = nullptr;
  g_cn.get_boolean(env, false, &vf);
  g_cn.get_boolean(env, true, &vt);
  size_t argc = 1;
  napi_value argv[1] = {nullptr};
  if (g_cn.get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1) return vf;
  int32_t wid = 0;
  if (g_cn.get_value_int32(env, argv[0], &wid) != napi_ok) return vf;

  std::shared_ptr<DedicatedWorker> w;
  {
    std::lock_guard<std::mutex> lk(g_workers_mu);
    auto it = g_workers.find(wid);
    if (it != g_workers.end()) {
      w = it->second;
      g_workers.erase(it);
    }
  }
  if (!w) return vf;
  {
    std::lock_guard<std::mutex> lk(w->mu);
    w->terminated = true;
  }
  w->cv.notify_all();
  return vt;
}

static ohos_napi_value hapsim_concurrency_init(ohos_napi_env env_ptr, ohos_napi_value exports_ptr) {
  if (!ensure_cn_napi()) return exports_ptr;
  napi_env env = reinterpret_cast<napi_env>(env_ptr);
  napi_value exports = reinterpret_cast<napi_value>(exports_ptr);

  ConcNapiPropDesc descs[] = {
      {"getInfo", nullptr, napi_conc_get_info, nullptr, nullptr, nullptr, 0, nullptr},
      {"runTask", nullptr, napi_conc_run_task, nullptr, nullptr, nullptr, 0, nullptr},
      {"runAbcModule", nullptr, napi_conc_run_abc, nullptr, nullptr, nullptr, 0, nullptr},
      {"createWorker", nullptr, napi_conc_create_worker, nullptr, nullptr, nullptr, 0, nullptr},
      {"postWorkerMessage", nullptr, napi_conc_post_worker, nullptr, nullptr, nullptr, 0, nullptr},
      {"terminateWorker", nullptr, napi_conc_terminate_worker, nullptr, nullptr, nullptr, 0, nullptr},
  };
  g_cn.define_properties(env, exports, sizeof(descs) / sizeof(descs[0]), descs);
  return exports_ptr;
}

static OhosNapiModule g_hapsim_conc_mod = {
    1, 0, "", hapsim_concurrency_init, "hapsim_concurrency", nullptr, {nullptr, nullptr, nullptr, nullptr}};
static OhosNapiModule g_hapsim_conc_mod_def = {
    1, 0, "", hapsim_concurrency_init, "default/hapsim_concurrency", nullptr, {nullptr, nullptr, nullptr, nullptr}};

}  // namespace

extern "C" void hapsim_register_concurrency_module(void) {
  if (!ensure_cn_napi() || !g_cn.module_register) return;
  g_cn.module_register(&g_hapsim_conc_mod);
  g_cn.module_register(&g_hapsim_conc_mod_def);
  fprintf(stderr, "[hapsim-bridge] registered built-in NAPI module: hapsim_concurrency (OS multi-thread pool)\n");
}
