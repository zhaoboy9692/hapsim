// hapsim_nav_route.mm - HarmonyOS API 12+ Navigation 系统路由表 (routerMap) 桥接引擎
//
// 背景：
//   开源 OpenHarmony 运行时 libace_compatible.dylib 中 Container::navigationRoute_ (偏移 +328)
//   恒为 nullptr，导致所有使用 HarmonyOS API 12+ 系统路由表 (module.json "routerMap": "$profile:...")
//   与 Navigation/HMRouter 的商业 App（如拼多多 152 条 hm_router_map.json）在 pushPath 时
//   全部触发 `js_navigation_stack.cpp(975) navigation route is invalid -> create empty node` 呈现白屏。
//
// 原理（零 __TEXT 代码页修改，纯合规 C++ 堆对象）：
//   1. 自动从 HAPSIM_ROUTER_MAP_JSON 或从 HAPSIM_RAWFILE_ROOT / HAPSIM_APP_LIB_DIRS 反推
//      各解包模块的 module.json ("routerMap": "$profile:<name>") 并加载
//      resources/base/profile/<name>.json（支持多模块聚合）。
//   2. 构造与 libace_compatible.dylib 二进制 ABI 100% 对齐的 NG::NavigationRoute 实现对象
//      （含 virtual Referenced 基类偏移 [-72] 与永不自毁的 FakeRefCounter，以及实锤的
//      vtable[6] GetRouteItem(+48)、vtable[7] HasLoaded(+56)、vtable[8] LoadPage(+64)）。
//   3. 当 JSNavigationStack::LoadDestination(name) 调用 LoadPage(name) 时，按路由项的
//      ohmurl / pageSourceFile 调用进程内真 napi_load_module_with_info 加载页面模块，触发页面
//      顶层 `NavigationBuilderRegister(name, wrapBuilder(...))` 注册 Builder，返回 0 交给
//      ExecuteBuilderByConfig 渲染出完整真实 NavDestination UI。

#import <Foundation/Foundation.h>

#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <atomic>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace {

// ============================================================================
// 1. OHOS::Ace::NG::RouteItem 二进制精确布局（由 RouteItem::~RouteItem 实锤）
// ============================================================================
struct OhosNgRouteItem {
  std::optional<std::string> name;            // +0
  std::optional<std::string> bundleName;      // +32
  std::optional<std::string> moduleName;      // +64
  std::optional<std::string> buildFunction;   // +96
  std::optional<std::string> pageSourceFile;  // +128
  std::map<std::string, std::string> data;    // +160
};

static_assert(offsetof(OhosNgRouteItem, name) == 0, "RouteItem.name offset mismatch");
static_assert(offsetof(OhosNgRouteItem, bundleName) == 32, "RouteItem.bundleName offset mismatch");
static_assert(offsetof(OhosNgRouteItem, moduleName) == 64, "RouteItem.moduleName offset mismatch");
static_assert(offsetof(OhosNgRouteItem, buildFunction) == 96, "RouteItem.buildFunction offset mismatch");
static_assert(offsetof(OhosNgRouteItem, pageSourceFile) == 128, "RouteItem.pageSourceFile offset mismatch");
static_assert(offsetof(OhosNgRouteItem, data) == 160, "RouteItem.data offset mismatch");
static_assert(sizeof(OhosNgRouteItem) == 184, "RouteItem sizeof mismatch");

// 非平凡拷贝结构，使 Apple Clang 按 ARM64 C++ ABI 通过隐藏 sret (x8) 接 RefPtr<Container> 返回值
struct AceRefPtrRaw {
  void *ptr;
  AceRefPtrRaw() : ptr(nullptr) {}
  AceRefPtrRaw(const AceRefPtrRaw &o) : ptr(o.ptr) {}
  ~AceRefPtrRaw() {}
};

// ============================================================================
// 2. 路由表数据模型与 JSON 加载器（自动扫描 module.json -> profile/*.json）
// ============================================================================
struct RouteEntry {
  std::string name;
  std::string bundle_name;
  std::string module_name;
  std::string page_source_file;
  std::string build_function;
  std::string ohmurl;
  std::map<std::string, std::string> data;
};

static pthread_mutex_t g_route_mu = PTHREAD_MUTEX_INITIALIZER;
static bool g_routes_loaded = false;
static std::map<std::string, RouteEntry> g_routes;
static std::set<std::string> g_loaded_routes;
static void *g_main_napi_env = nullptr;

static std::string ns_to_std(id obj) {
  if (!obj || obj == [NSNull null]) return "";
  if ([obj isKindOfClass:[NSString class]]) {
    const char *s = [(NSString *)obj UTF8String];
    return s ? std::string(s) : "";
  }
  if ([obj isKindOfClass:[NSNumber class]]) {
    const char *s = [[(NSNumber *)obj stringValue] UTF8String];
    return s ? std::string(s) : "";
  }
  if ([obj isKindOfClass:[NSDictionary class]] || [obj isKindOfClass:[NSArray class]]) {
    NSData *d = [NSJSONSerialization dataWithJSONObject:obj options:0 error:nil];
    if (d && d.length > 0) {
      return std::string(static_cast<const char *>(d.bytes), d.length);
    }
  }
  return "";
}

static size_t parse_router_map_file(const std::string &json_path,
                                    const std::string &fallback_bundle,
                                    const std::string &fallback_module) {
  @autoreleasepool {
    NSString *nsPath = [NSString stringWithUTF8String:json_path.c_str()];
    if (!nsPath) return 0;
    NSData *data = [NSData dataWithContentsOfFile:nsPath];
    if (!data || data.length == 0) return 0;
    id root = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    if (![root isKindOfClass:[NSDictionary class]]) return 0;
    id arr = [(NSDictionary *)root objectForKey:@"routerMap"];
    if (![arr isKindOfClass:[NSArray class]]) return 0;

    size_t added = 0;
    for (id item in (NSArray *)arr) {
      if (![item isKindOfClass:[NSDictionary class]]) continue;
      NSDictionary *dict = (NSDictionary *)item;
      RouteEntry e;
      e.name = ns_to_std(dict[@"name"]);
      if (e.name.empty()) continue;
      e.bundle_name = ns_to_std(dict[@"bundleName"]);
      if (e.bundle_name.empty()) e.bundle_name = fallback_bundle;
      e.module_name = ns_to_std(dict[@"moduleName"]);
      if (e.module_name.empty()) e.module_name = fallback_module;
      e.page_source_file = ns_to_std(dict[@"pageSourceFile"]);
      e.build_function = ns_to_std(dict[@"buildFunction"]);
      e.ohmurl = ns_to_std(dict[@"ohmurl"]);

      id custom = dict[@"data"];
      if (![custom isKindOfClass:[NSDictionary class]]) custom = dict[@"customData"];
      if ([custom isKindOfClass:[NSDictionary class]]) {
        NSDictionary *cd = (NSDictionary *)custom;
        for (id k in cd) {
          std::string ks = ns_to_std(k);
          if (!ks.empty()) e.data[ks] = ns_to_std(cd[k]);
        }
      }
      g_routes[e.name] = e;
      added++;
    }
    return added;
  }
}

static void scan_module_dir_for_router_map(const std::string &mod_dir) {
  if (mod_dir.empty()) return;
  std::string mj_path = mod_dir + "/module.json";
  struct stat st;
  if (stat(mj_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return;

  @autoreleasepool {
    NSString *nsPath = [NSString stringWithUTF8String:mj_path.c_str()];
    NSData *data = nsPath ? [NSData dataWithContentsOfFile:nsPath] : nil;
    if (!data) return;
    id root = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    if (![root isKindOfClass:[NSDictionary class]]) return;

    NSDictionary *app = [(NSDictionary *)root objectForKey:@"app"];
    NSDictionary *mod = [(NSDictionary *)root objectForKey:@"module"];
    std::string bundle = [app isKindOfClass:[NSDictionary class]] ? ns_to_std(app[@"bundleName"]) : "";
    std::string mname = [mod isKindOfClass:[NSDictionary class]] ? ns_to_std(mod[@"name"]) : "entry";
    std::string rmap = [mod isKindOfClass:[NSDictionary class]] ? ns_to_std(mod[@"routerMap"]) : "";
    if (rmap.empty()) return;

    const std::string prefix = "$profile:";
    std::string prof_name = (rmap.rfind(prefix, 0) == 0) ? rmap.substr(prefix.size()) : rmap;
    if (prof_name.empty()) return;
    std::string prof_json = mod_dir + "/resources/base/profile/" + prof_name + ".json";
    size_t n = parse_router_map_file(prof_json, bundle, mname);
    if (n > 0) {
      fprintf(stderr, "[hapsim-nav] loaded %zu routes from %s (module=%s)\n", n, prof_json.c_str(), mname.c_str());
    }
  }
}

static void ensure_routes_loaded_locked() {
  if (g_routes_loaded) return;
  g_routes_loaded = true;

  const char *env_bundle = getenv("HAPSIM_BUNDLE_NAME");
  const char *env_mod = getenv("HAPSIM_MODULE_NAME");
  std::string fb_bundle = env_bundle ? env_bundle : "";
  std::string fb_mod = (env_mod && env_mod[0]) ? env_mod : "entry";

  // 1. 优先读取显式传入的路由表路径（冒号分隔）
  const char *env_rm = getenv("HAPSIM_ROUTER_MAP_JSON");
  if (env_rm && env_rm[0]) {
    std::string s(env_rm);
    size_t pos = 0;
    while (pos <= s.size()) {
      size_t col = s.find(':', pos);
      std::string p = (col == std::string::npos) ? s.substr(pos) : s.substr(pos, col - pos);
      if (!p.empty()) {
        size_t n = parse_router_map_file(p, fb_bundle, fb_mod);
        if (n > 0) fprintf(stderr, "[hapsim-nav] loaded %zu routes from env %s\n", n, p.c_str());
      }
      if (col == std::string::npos) break;
      pos = col + 1;
    }
  }

  // 2. 自动从 HAPSIM_RAWFILE_ROOT 反推 entry 模块目录
  std::set<std::string> mod_dirs;
  const char *raw_root = getenv("HAPSIM_RAWFILE_ROOT");
  if (raw_root && raw_root[0]) {
    std::string r(raw_root);
    while (r.size() > 1 && r.back() == '/') r.pop_back();
    size_t idx = r.rfind("/resources/rawfile");
    if (idx != std::string::npos) {
      mod_dirs.insert(r.substr(0, idx));
    }
  }

  // 3. 自动从 HAPSIM_APP_LIB_DIRS 反推全部 entry + HSP 模块目录
  const char *lib_dirs = getenv("HAPSIM_APP_LIB_DIRS");
  if (lib_dirs && lib_dirs[0]) {
    std::string s(lib_dirs);
    size_t pos = 0;
    while (pos <= s.size()) {
      size_t col = s.find(':', pos);
      std::string d = (col == std::string::npos) ? s.substr(pos) : s.substr(pos, col - pos);
      size_t idx = d.find("/libs/arm64-v8a");
      if (idx != std::string::npos) {
        mod_dirs.insert(d.substr(0, idx));
      }
      if (col == std::string::npos) break;
      pos = col + 1;
    }
  }

  for (const auto &md : mod_dirs) {
    scan_module_dir_for_router_map(md);
  }
}

// ============================================================================
// 3. 构造与 libace_compatible.dylib 完全对齐的 NG::NavigationRoute 单例对象
// ============================================================================
struct FakeRefCounter {
  void **vptr;
  std::atomic<int64_t> count{1000000};
};

static void fake_rc_inc(FakeRefCounter *self) {
  if (self) self->count.fetch_add(1, std::memory_order_relaxed);
}
static int32_t fake_rc_dec(FakeRefCounter *self) {
  if (self) self->count.fetch_sub(1, std::memory_order_relaxed);
  return 1;  // 常驻单例：永不归零、绝不被 RefPtr 释放
}
static bool fake_rc_try_inc(FakeRefCounter *self) {
  if (self) self->count.fetch_add(1, std::memory_order_relaxed);
  return true;
}
static int32_t fake_rc_count(FakeRefCounter *self) {
  return self ? static_cast<int32_t>(self->count.load(std::memory_order_relaxed)) : 1;
}

static void *g_fake_rc_vtable[8] = {
    reinterpret_cast<void *>(&fake_rc_inc),
    reinterpret_cast<void *>(&fake_rc_dec),
    reinterpret_cast<void *>(&fake_rc_try_inc),
    reinterpret_cast<void *>(&fake_rc_count),
    reinterpret_cast<void *>(&fake_rc_count),
    nullptr,
    nullptr,
    nullptr,
};

static FakeRefCounter g_fake_ref_counter = {g_fake_rc_vtable, {1000000}};

// OpenHarmony 6.0-Release Referenced 内存布局（反汇编 JSNavigationStack::LoadDestination 0x2a25020..0x2a25034 实锤）：
//   +0x00: vptr
//   +0x08: usingCount_ (atomic<int32_t>, ldaddal [x8 + 0x8])
//   +0x10: lastCaller_ (void*, stlr [x8 + 0x10])
//   +0x18: refCounter_ (RefCounter*, ldr x0, [x8 + 0x18])
struct FakeReferencedSubobj {
  void *unused_vptr;            // +0x00
  int32_t using_count;          // +0x08
  uint32_t pad0;                // +0x0c
  void *last_caller;            // +0x10
  FakeRefCounter *ref_counter;  // +0x18
};
static_assert(offsetof(FakeReferencedSubobj, ref_counter) == 0x18,
              "OHOS 6.0 Referenced::refCounter_ offset must be +0x18");

struct HapsimNavRouteObj {
  void **vptr;                      // +0
  uint64_t reserved[2];             // +8..+23
  FakeReferencedSubobj ref_subobj;  // +24 (ref_counter at +48)
};

static void nav_noop_void(void *) {}
static int32_t nav_ret_zero(void *) { return 0; }

static bool nav_get_route_item(void * /*self*/, const std::string &name, OhosNgRouteItem &info) {
  pthread_mutex_lock(&g_route_mu);
  ensure_routes_loaded_locked();
  auto it = g_routes.find(name);
  if (it == g_routes.end()) {
    pthread_mutex_unlock(&g_route_mu);
    return false;
  }
  const RouteEntry &e = it->second;
  info.name = e.name;
  info.bundleName = e.bundle_name;
  info.moduleName = e.module_name;
  info.buildFunction = e.build_function;
  info.pageSourceFile = e.page_source_file;
  info.data = e.data;
  pthread_mutex_unlock(&g_route_mu);
  return true;
}

static bool nav_is_item_exists(void * /*self*/, const std::string &name) {
  pthread_mutex_lock(&g_route_mu);
  ensure_routes_loaded_locked();
  bool exists = (g_routes.find(name) != g_routes.end());
  pthread_mutex_unlock(&g_route_mu);
  return exists;
}

static bool nav_has_loaded(void * /*self*/, const std::string &name) {
  pthread_mutex_lock(&g_route_mu);
  bool loaded = (g_loaded_routes.find(name) != g_loaded_routes.end());
  pthread_mutex_unlock(&g_route_mu);
  return loaded;
}

static std::string strip_ets_ext(const std::string &p) {
  static const char *kExts[] = {".ets", ".ts", ".js"};
  for (const char *ext : kExts) {
    size_t el = strlen(ext);
    if (p.size() > el && p.compare(p.size() - el, el, ext) == 0) {
      return p.substr(0, p.size() - el);
    }
  }
  return p;
}

static int32_t nav_load_page(void * /*self*/, const std::string &name) {
  RouteEntry entry;
  {
    pthread_mutex_lock(&g_route_mu);
    ensure_routes_loaded_locked();
    if (g_loaded_routes.find(name) != g_loaded_routes.end()) {
      pthread_mutex_unlock(&g_route_mu);
      return 0;
    }
    auto it = g_routes.find(name);
    if (it == g_routes.end()) {
      pthread_mutex_unlock(&g_route_mu);
      fprintf(stderr, "[hapsim-nav] LoadPage('%s'): not in routerMap (%zu entries)\n", name.c_str(), g_routes.size());
      return -1;
    }
    entry = it->second;
    pthread_mutex_unlock(&g_route_mu);
  }

  void *env = g_main_napi_env;
  if (!env) {
    fprintf(stderr, "[hapsim-nav] LoadPage('%s'): main napi_env not ready yet\n", name.c_str());
    return -1;
  }

  typedef int (*LoadWithInfoFn)(void *, const char *, const char *, void **);
  typedef int (*IsExcPendingFn)(void *, bool *);
  typedef int (*GetClearExcFn)(void *, void **);
  static LoadWithInfoFn s_load_with_info =
      reinterpret_cast<LoadWithInfoFn>(dlsym(RTLD_DEFAULT, "napi_load_module_with_info"));
  static IsExcPendingFn s_is_exc =
      reinterpret_cast<IsExcPendingFn>(dlsym(RTLD_DEFAULT, "napi_is_exception_pending"));
  static GetClearExcFn s_clear_exc =
      reinterpret_cast<GetClearExcFn>(dlsym(RTLD_DEFAULT, "napi_get_and_clear_last_exception"));

  if (!s_load_with_info) {
    fprintf(stderr, "[hapsim-nav] LoadPage('%s'): napi_load_module_with_info missing\n", name.c_str());
    return -1;
  }

  std::string mod_info;
  if (!entry.bundle_name.empty() && !entry.module_name.empty()) {
    mod_info = entry.bundle_name + "/" + entry.module_name;
  } else if (!entry.module_name.empty()) {
    mod_info = entry.module_name;
  }

  // 构造候选加载路径：优先 ohmurl，再试 moduleName/pageSourceFile、@normalized 变体
  std::vector<std::string> candidates;
  if (!entry.ohmurl.empty()) candidates.push_back(entry.ohmurl);
  if (!entry.page_source_file.empty()) {
    std::string noext = strip_ets_ext(entry.page_source_file);
    if (!entry.module_name.empty()) {
      candidates.push_back("@normalized:N&&&" + entry.module_name + "/" + noext + "&");
      candidates.push_back(entry.module_name + "/" + noext);
    }
    // 兼容 src/main/ets/pages/Foo -> ets/pages/Foo
    size_t ets_pos = noext.find("ets/");
    if (ets_pos != std::string::npos) {
      std::string rel = noext.substr(ets_pos);
      candidates.push_back(rel);
      if (!mod_info.empty()) candidates.push_back(mod_info + "/" + rel);
    }
  }

  int rc = -1;
  std::string loaded_path;
  for (const auto &cand : candidates) {
    void *res = nullptr;
    rc = s_load_with_info(env, cand.c_str(), mod_info.c_str(), &res);
    bool pending = false;
    if (s_is_exc && s_is_exc(env, &pending) == 0 && pending) {
      void *exc = nullptr;
      if (s_clear_exc) s_clear_exc(env, &exc);
      if (rc == 0 && res == nullptr) rc = -1;
    }
    if (rc == 0) {
      loaded_path = cand;
      break;
    }
  }

  fprintf(stderr, "[hapsim-nav] LoadPage('%s') -> rc=%d path='%s' modInfo='%s' builder='%s'\n",
          name.c_str(), rc, loaded_path.c_str(), mod_info.c_str(), entry.build_function.c_str());

  if (rc == 0) {
    pthread_mutex_lock(&g_route_mu);
    g_loaded_routes.insert(name);
    pthread_mutex_unlock(&g_route_mu);
  }
  return rc;
}

// 伪 vtable：vptr 指向 g_nav_vtable_raw[12]
//   vptr[-72] = g_nav_vtable_raw[3] = vbase offset to ref_subobj
//   vptr[0..1] = dtor (no-op)
//   vptr[2] (+16) = InitRouteMap
//   vptr[3] (+24) = LoadPageFromHapModule -> nav_load_page
//   vptr[4] (+32) = IsNavigationItemExits -> nav_is_item_exists
//   vptr[5] (+40) = GetRouteItemFromBundle -> nav_get_route_item
//   vptr[6] (+48) = GetRouteItem (实锤 1d7c204)
//   vptr[7] (+56) = HasLoaded    (实锤 209d850)
//   vptr[8] (+64) = LoadPage     (实锤 209d868)
static void *g_nav_vtable_raw[28] = {
    nullptr,
    nullptr,
    nullptr,
    reinterpret_cast<void *>(static_cast<uintptr_t>(offsetof(HapsimNavRouteObj, ref_subobj))),  // [-72]
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    // --- vptr points here (index 12) ---
    reinterpret_cast<void *>(&nav_noop_void),       // [0] +0  ~NavigationRoute
    reinterpret_cast<void *>(&nav_noop_void),       // [1] +8  ~NavigationRoute deleting
    reinterpret_cast<void *>(&nav_noop_void),       // [2] +16 InitRouteMap
    reinterpret_cast<void *>(&nav_load_page),       // [3] +24 LoadPageFromHapModule
    reinterpret_cast<void *>(&nav_is_item_exists),  // [4] +32 IsNavigationItemExits
    reinterpret_cast<void *>(&nav_get_route_item),  // [5] +40 GetRouteItemFromBundle
    reinterpret_cast<void *>(&nav_get_route_item),  // [6] +48 GetRouteItem (verified)
    reinterpret_cast<void *>(&nav_has_loaded),      // [7] +56 HasLoaded (verified)
    reinterpret_cast<void *>(&nav_load_page),       // [8] +64 LoadPage (verified)
    reinterpret_cast<void *>(&nav_ret_zero),        // [9] +72 fallback
    reinterpret_cast<void *>(&nav_ret_zero),        // [10] +80 fallback
    reinterpret_cast<void *>(&nav_ret_zero),        // [11] +88 fallback
    reinterpret_cast<void *>(&nav_ret_zero),        // [12] +96 fallback
    reinterpret_cast<void *>(&nav_ret_zero),        // [13] +104 fallback
    nullptr,
    nullptr,
};

static HapsimNavRouteObj g_hapsim_nav_route = {
    &g_nav_vtable_raw[12],
    {0, 0},
    {nullptr, 0, 0, nullptr, &g_fake_ref_counter},
};

static std::atomic<bool> g_nav_installed{false};

static void install_into_container_ptr(void *container) {
  if (!container) return;
  void **slot = reinterpret_cast<void **>(static_cast<uint8_t *>(container) + 328);
  if (*slot == nullptr) {
    *slot = &g_hapsim_nav_route;
    g_nav_installed.store(true, std::memory_order_release);
    pthread_mutex_lock(&g_route_mu);
    ensure_routes_loaded_locked();
    size_t n = g_routes.size();
    pthread_mutex_unlock(&g_route_mu);
    fprintf(stderr, "[hapsim-nav] installed HapsimNavigationRoute into Container=%p (+328), routes=%zu\n",
            container, n);
  } else if (*slot == &g_hapsim_nav_route) {
    g_nav_installed.store(true, std::memory_order_release);
  }
}

}  // namespace

extern "C" void hapsim_nav_set_main_env(void *env) {
  if (env && !g_main_napi_env) {
    g_main_napi_env = env;
  }
}

extern "C" void hapsim_ensure_nav_route_installed(void) {
  typedef AceRefPtrRaw (*CurrentSafelyFn)(void);
  typedef AceRefPtrRaw (*GetContainerFn)(int32_t);
  static CurrentSafelyFn s_cur =
      reinterpret_cast<CurrentSafelyFn>(dlsym(RTLD_DEFAULT, "_ZN4OHOS3Ace9Container13CurrentSafelyEv"));
  static GetContainerFn s_get =
      reinterpret_cast<GetContainerFn>(dlsym(RTLD_DEFAULT, "_ZN4OHOS3Ace9Container12GetContainerEi"));

  if (s_cur) {
    AceRefPtrRaw c = s_cur();
    if (c.ptr) install_into_container_ptr(c.ptr);
  }
  if (s_get) {
    static const int32_t kIds[] = {0, 1, 100000, 100001};
    for (int32_t id : kIds) {
      AceRefPtrRaw c = s_get(id);
      if (c.ptr) install_into_container_ptr(c.ptr);
    }
  }
}

extern "C" void hapsim_try_install_nav_route_fast(void) {
  if (g_nav_installed.load(std::memory_order_acquire)) return;
  static thread_local int t_in_try = 0;
  if (t_in_try > 0) return;
  t_in_try++;
  hapsim_ensure_nav_route_installed();
  t_in_try--;
}

// ============================================================================
// 5. HarmonyOS API 12+ appStartup ($profile:startup_config) 配置读取接口
// ============================================================================
static void append_startup_file(const std::string &path,
                                const std::string &fallback_bundle,
                                const std::string &fallback_mod,
                                NSMutableArray *out_tasks,
                                NSMutableArray *out_preload,
                                NSMutableString *out_config_entry) {
  struct stat st;
  if (path.empty() || stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return;

  NSString *nsPath = [NSString stringWithUTF8String:path.c_str()];
  NSData *data = nsPath ? [NSData dataWithContentsOfFile:nsPath] : nil;
  if (!data) return;
  id root = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
  if (![root isKindOfClass:[NSDictionary class]]) return;
  NSDictionary *dict = (NSDictionary *)root;

  NSString *fbBundle = [NSString stringWithUTF8String:fallback_bundle.c_str()];
  NSString *fbMod = [NSString stringWithUTF8String:fallback_mod.c_str()];

  if (out_config_entry.length == 0) {
    id ce = dict[@"configEntry"];
    if ([ce isKindOfClass:[NSString class]] && [(NSString *)ce length] > 0) {
      [out_config_entry setString:(NSString *)ce];
    }
  }

  auto copy_tasks = [&](id arrObj, NSMutableArray *dest) {
    if (![arrObj isKindOfClass:[NSArray class]]) return;
    for (id item in (NSArray *)arrObj) {
      if (![item isKindOfClass:[NSDictionary class]]) continue;
      NSMutableDictionary *m = [(NSDictionary *)item mutableCopy];
      if (!m[@"moduleName"] && fbMod.length > 0) m[@"moduleName"] = fbMod;
      if (!m[@"bundleName"] && fbBundle.length > 0) m[@"bundleName"] = fbBundle;
      [dest addObject:m];
    }
  };
  copy_tasks(dict[@"startupTasks"], out_tasks);
  copy_tasks(dict[@"appPreloadHintStartupTasks"], out_preload);
}

extern "C" char *hapsim_copy_app_startup_config_json(void) {
  @autoreleasepool {
    const char *env_bundle = getenv("HAPSIM_BUNDLE_NAME");
    const char *env_mod = getenv("HAPSIM_MODULE_NAME");
    std::string fb_bundle = env_bundle ? env_bundle : "";
    std::string fb_mod = (env_mod && env_mod[0]) ? env_mod : "entry";

    NSMutableArray *tasks = [NSMutableArray array];
    NSMutableArray *preloads = [NSMutableArray array];
    NSMutableString *config_entry = [NSMutableString string];
    std::set<std::string> visited_files;

    // 1. 优先读取显式传入的 HAPSIM_APP_STARTUP_JSON（冒号分隔）
    const char *env_st = getenv("HAPSIM_APP_STARTUP_JSON");
    if (env_st && env_st[0]) {
      std::string s(env_st);
      size_t pos = 0;
      while (pos <= s.size()) {
        size_t col = s.find(':', pos);
        std::string p = (col == std::string::npos) ? s.substr(pos) : s.substr(pos, col - pos);
        if (!p.empty() && visited_files.insert(p).second) {
          // 若路径位于 <mod_dir>/resources/base/profile/...，顺手解析该模块的 module.json 拿真实 moduleName
          std::string mod_name = fb_mod;
          std::string bun_name = fb_bundle;
          size_t rpos = p.rfind("/resources/base/profile/");
          if (rpos != std::string::npos) {
            std::string mj_path = p.substr(0, rpos) + "/module.json";
            NSData *mjd = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:mj_path.c_str()]];
            id mjr = mjd ? [NSJSONSerialization JSONObjectWithData:mjd options:0 error:nil] : nil;
            if ([mjr isKindOfClass:[NSDictionary class]]) {
              NSDictionary *app = [(NSDictionary *)mjr objectForKey:@"app"];
              NSDictionary *mod = [(NSDictionary *)mjr objectForKey:@"module"];
              std::string b = [app isKindOfClass:[NSDictionary class]] ? ns_to_std(app[@"bundleName"]) : "";
              std::string m = [mod isKindOfClass:[NSDictionary class]] ? ns_to_std(mod[@"name"]) : "";
              if (!b.empty()) bun_name = b;
              if (!m.empty()) mod_name = m;
            }
          }
          append_startup_file(p, bun_name, mod_name, tasks, preloads, config_entry);
        }
        if (col == std::string::npos) break;
        pos = col + 1;
      }
    }

    // 2. 自动从 HAPSIM_RAWFILE_ROOT 与 HAPSIM_APP_LIB_DIRS 反推模块目录读取 module.json -> appStartup
    std::set<std::string> mod_dirs;
    const char *raw_root = getenv("HAPSIM_RAWFILE_ROOT");
    if (raw_root && raw_root[0]) {
      std::string r(raw_root);
      while (r.size() > 1 && r.back() == '/') r.pop_back();
      size_t idx = r.rfind("/resources/rawfile");
      if (idx != std::string::npos) mod_dirs.insert(r.substr(0, idx));
    }
    const char *lib_dirs = getenv("HAPSIM_APP_LIB_DIRS");
    if (lib_dirs && lib_dirs[0]) {
      std::string s(lib_dirs);
      size_t pos = 0;
      while (pos <= s.size()) {
        size_t col = s.find(':', pos);
        std::string d = (col == std::string::npos) ? s.substr(pos) : s.substr(pos, col - pos);
        size_t idx = d.find("/libs/arm64-v8a");
        if (idx != std::string::npos) mod_dirs.insert(d.substr(0, idx));
        if (col == std::string::npos) break;
        pos = col + 1;
      }
    }

    for (const auto &md : mod_dirs) {
      std::string mj_path = md + "/module.json";
      struct stat st;
      if (stat(mj_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
      NSData *mjd = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:mj_path.c_str()]];
      id mjr = mjd ? [NSJSONSerialization JSONObjectWithData:mjd options:0 error:nil] : nil;
      if (![mjr isKindOfClass:[NSDictionary class]]) continue;
      NSDictionary *app = [(NSDictionary *)mjr objectForKey:@"app"];
      NSDictionary *mod = [(NSDictionary *)mjr objectForKey:@"module"];
      std::string b = [app isKindOfClass:[NSDictionary class]] ? ns_to_std(app[@"bundleName"]) : fb_bundle;
      std::string m = [mod isKindOfClass:[NSDictionary class]] ? ns_to_std(mod[@"name"]) : fb_mod;
      std::string as = [mod isKindOfClass:[NSDictionary class]] ? ns_to_std(mod[@"appStartup"]) : "";
      if (as.empty()) continue;
      const std::string prefix = "$profile:";
      std::string pname = (as.rfind(prefix, 0) == 0) ? as.substr(prefix.size()) : as;
      if (pname.empty()) continue;
      std::string pf = md + "/resources/base/profile/" + pname + ".json";
      if (visited_files.insert(pf).second) {
        append_startup_file(pf, b, m, tasks, preloads, config_entry);
      }
    }

    if (tasks.count == 0 && preloads.count == 0 && config_entry.length == 0) {
      return strdup("");
    }

    NSDictionary *out = @{
      @"bundleName": [NSString stringWithUTF8String:fb_bundle.c_str()] ?: @"",
      @"moduleName": [NSString stringWithUTF8String:fb_mod.c_str()] ?: @"",
      @"configEntry": config_entry,
      @"startupTasks": tasks,
      @"appPreloadHintStartupTasks": preloads,
    };
    NSData *jsonData = [NSJSONSerialization dataWithJSONObject:out options:0 error:nil];
    if (!jsonData) return strdup("");
    NSString *jsonStr = [[NSString alloc] initWithData:jsonData encoding:NSUTF8StringEncoding];
    const char *utf8 = jsonStr ? [jsonStr UTF8String] : "";
    fprintf(stderr, "[hapsim-nav] getAppStartupConfig: tasks=%lu preloads=%lu configEntry='%s'\n",
            (unsigned long)tasks.count, (unsigned long)preloads.count, [config_entry UTF8String]);
    return strdup(utf8 ? utf8 : "");
  }
}
