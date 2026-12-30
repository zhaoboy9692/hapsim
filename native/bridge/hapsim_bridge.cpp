// hapsim_bridge.cpp - OpenHarmony 独立运行时 macOS ARM64 桥接层 (libhapsim_bridge.dylib)
//
// 核心能力：
// 1. 通过 Mach-O __DATA,__interpose 拦截 fopen / dlopen，把 HAP/HSP 内的真实
//    未修改 OHOS ARM64 ELF .so 交给 libhapsim_elf.dylib (ohos_elf_load) 加载，
//    并通过 ohos_napi_bind_host_dylib("RTLD_DEFAULT") 将全部 NAPI / uv 符号
//    零损直通给进程内真实的 libace_napi.dylib。
// 2. 修复商业 Release HAP 无 $debugLine 导致运行时 `inspector` 返回空树的问题：
//    拦截 PreviewerWindow::GetWindowObject() 与 AceAbility::GetJSONTree()，在
//    UIContentImpl::GetJSONTree() 返回无 $children 的空树时，安全给当前页所有
//    FrameNode 原地写入 3 字节 SSO 短串 "r:1" 后重取，100% 保留官方 JSON 格式且
//    零 __TEXT 代码页修改。
// 3. 透明重定向独立 Polyfill 字节码（`-hsp <dir>` -> `<dir>/hapsim_polyfill.abc`）。
// 4. 导出 macOS ImageIO 原生 JPEG -> BGRA / PNG 工具函数，供宿主零子进程调用。

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "../elf/ohos_elf.h"

// ============================================================================
// 1. Mach-O __DATA,__interpose 宏定义
// ============================================================================
#define HAPSIM_INTERPOSE(replacement, replacee)                                  \
  __attribute__((used)) static struct {                                          \
    const void *rep;                                                             \
    const void *orig;                                                            \
  } _hapsim_interpose_##replacement __attribute__((section("__DATA,__interpose"))) = { \
      (const void *)(replacement), (const void *)(replacee)                      \
  }

// ============================================================================
// 2. 日志与全局配置
// ============================================================================
static int g_verbose = 0;

static void bridge_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void bridge_log(const char *fmt, ...) {
  if (!g_verbose) return;
  va_list ap;
  va_start(ap, fmt);
  fprintf(stderr, "[hapsim-bridge] ");
  vfprintf(stderr, fmt, ap);
  fprintf(stderr, "\n");
  va_end(ap);
}

static void bridge_err(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void bridge_err(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  fprintf(stderr, "[hapsim-bridge][ERR] ");
  vfprintf(stderr, fmt, ap);
  fprintf(stderr, "\n");
  va_end(ap);
}

static void ensure_dir_recursive(const std::string &path) {
  if (path.empty()) return;
  std::string cur;
  size_t pos = 0;
  if (path[0] == '/') {
    cur = "/";
    pos = 1;
  }
  while (pos <= path.size()) {
    size_t slash = path.find('/', pos);
    std::string part = (slash == std::string::npos) ? path.substr(pos) : path.substr(pos, slash - pos);
    if (!part.empty()) {
      if (cur.size() > 1 || (cur.size() == 1 && cur[0] != '/')) cur += "/";
      cur += part;
      mkdir(cur.c_str(), 0755);
    }
    if (slash == std::string::npos) break;
    pos = slash + 1;
  }
}

// ============================================================================
// 3. libhapsim_elf.dylib 动态函数表与透明 ELF .so 直通状态
// ============================================================================
struct ElfApi {
  void *handle = nullptr;
  int (*elf_init)(void) = nullptr;
  int (*elf_add_search_dir)(const char *) = nullptr;
  int (*elf_add_path_map)(const char *, const char *) = nullptr;
  void (*elf_set_process_name)(const char *) = nullptr;
  void (*elf_set_bundle_info)(const char *, const char *, const char *, const char *) = nullptr;
  int (*rawfile_set_root)(const char *) = nullptr;
  OhosElfModule *(*elf_load)(const char *, char *, size_t) = nullptr;
  void *(*elf_dlsym)(OhosElfModule *, const char *) = nullptr;
  OhosElfModule *(*elf_module_for_addr)(const void *) = nullptr;
  int (*elf_module_info)(const OhosElfModule *, OhosElfModuleInfo *) = nullptr;
  int (*napi_bind_host_dylib)(const char *) = nullptr;
  void (*napi_set_register_interceptor)(ohos_napi_register_interceptor, void *) = nullptr;
};

static ElfApi g_elf;
static pthread_mutex_t g_elf_mu = PTHREAD_MUTEX_INITIALIZER;
static bool g_elf_initialized = false;
static bool g_elf_available = false;
static constexpr size_t kMaxAppLibDirs = 128;
static char g_app_lib_dirs[kMaxAppLibDirs][1024];
static size_t g_app_lib_dir_count = 0;
static void (*g_host_napi_module_register)(OhosNapiModule *) = nullptr;

// 已注册给真宿主 libace_napi.dylib 的模块表（POD 去重 + 缓存回查，防止 DT_NEEDED / AKI 重复注册冲突）
static constexpr size_t kMaxRegMods = 512;
struct RegisteredNapiRec {
  char modname[128];
  ohos_napi_addon_register_func reg_fn;
  OhosNapiModule mod_copy;
};
static RegisteredNapiRec g_reg_mods[kMaxRegMods];
static size_t g_reg_mod_count = 0;
static pthread_mutex_t g_reg_mu = PTHREAD_MUTEX_INITIALIZER;

static bool is_modname_registered(const char *modname, ohos_napi_addon_register_func *out_fn = nullptr) {
  if (!modname || !modname[0]) return false;
  pthread_mutex_lock(&g_reg_mu);
  for (size_t i = 0; i < g_reg_mod_count; i++) {
    if (strcmp(g_reg_mods[i].modname, modname) == 0) {
      if (out_fn) *out_fn = g_reg_mods[i].reg_fn;
      pthread_mutex_unlock(&g_reg_mu);
      return true;
    }
  }
  pthread_mutex_unlock(&g_reg_mu);
  return false;
}

static void record_modname_registered(const char *modname, const OhosNapiModule *mod) {
  if (!modname || !modname[0] || !mod) return;
  pthread_mutex_lock(&g_reg_mu);
  for (size_t i = 0; i < g_reg_mod_count; i++) {
    if (strcmp(g_reg_mods[i].modname, modname) == 0) {
      pthread_mutex_unlock(&g_reg_mu);
      return;
    }
  }
  if (g_reg_mod_count < kMaxRegMods) {
    strlcpy(g_reg_mods[g_reg_mod_count].modname, modname, sizeof(g_reg_mods[0].modname));
    g_reg_mods[g_reg_mod_count].reg_fn = mod->nm_register_func;
    g_reg_mods[g_reg_mod_count].mod_copy = *mod;
    g_reg_mod_count++;
  }
  pthread_mutex_unlock(&g_reg_mu);
}

static bool find_registered_by_owner(OhosElfModule *owner, OhosNapiModule *out_mod) {
  if (!owner || !out_mod || !g_elf.elf_module_for_addr) return false;
  pthread_mutex_lock(&g_reg_mu);
  for (size_t i = 0; i < g_reg_mod_count; i++) {
    if (g_reg_mods[i].reg_fn &&
        g_elf.elf_module_for_addr((const void *)g_reg_mods[i].reg_fn) == owner) {
      *out_mod = g_reg_mods[i].mod_copy;
      pthread_mutex_unlock(&g_reg_mu);
      return true;
    }
  }
  pthread_mutex_unlock(&g_reg_mu);
  return false;
}

// 线程局部递归保护与当前 dlopen 批次记录（禁止给 DT_NEEDED 子库乱挂主库别名！）
static thread_local int t_bypass_interpose = 0;
static thread_local bool t_in_elf_dlopen = false;
static thread_local char t_requested_modname[256] = {0};
static constexpr size_t kMaxBatchRegs = 64;
static thread_local OhosNapiModule t_batch_regs[kMaxBatchRegs];
static thread_local size_t t_batch_reg_count = 0;

static int on_elf_napi_register(OhosNapiModule *mod, void * /*user*/) {
  if (!mod) return 0;
  const char *modname = mod->nm_modname ? mod->nm_modname : "(null)";

  // 关键 1：清空 nm_filename，使 NativeModuleManager::FindNativeModuleByCache 后续对该
  // DT_NEEDED / 合包预注册模块无条件命中缓存，避免二次 dlopen 与 AKI 重复 NapiDefineProperty 冲突！
  if (mod->nm_filename && mod->nm_filename[0] != '\0') {
    mod->nm_filename = "";
  }

  // 记录到当前 dlopen 批次（供 ohos_elf_load 返回后精准判断主库别名）
  if (t_in_elf_dlopen && t_batch_reg_count < kMaxBatchRegs) {
    t_batch_regs[t_batch_reg_count++] = *mod;
  }

  // 关键 2：按 modname 去重；仅当正在加载其他主库（t_in_elf_dlopen && req != modname）时，
  // 跳过前序 DT_NEEDED 子库重复注册，避免把子库顶到链表尾或触发 AKI 重复定义；
  // 但若宿主正在显式调用本库 napi_onLoad（!t_in_elf_dlopen）或正在按磁盘探测加载本模块自身（req == modname），
  // 必须放行让 NativeModuleManager::Register 将其置于链表尾（修复微信 libaff_feat_udr.so 缺 ZIDL_* 报错）。
  ohos_napi_addon_register_func prev_fn = nullptr;
  if (mod->nm_modname && is_modname_registered(mod->nm_modname, &prev_fn)) {
    bool is_dt_needed_dup = t_in_elf_dlopen && t_requested_modname[0] != '\0' &&
                            strcmp(t_requested_modname, mod->nm_modname) != 0;
    if (is_dt_needed_dup) {
      fprintf(stderr,
              "[hapsim-bridge] ELF napi_module_register SKIP duplicate: modname='%s' reg_fn=%p (already=%p, req='%s')\n",
              modname, (void *)mod->nm_register_func, (void *)prev_fn, t_requested_modname);
      return 1;  // 拦截 DT_NEEDED 子库重复注册
    }
    fprintf(stderr,
            "[hapsim-bridge] ELF napi_module_register re-register at tail: modname='%s' reg_fn=%p (in_dlopen=%d req='%s')\n",
            modname, (void *)mod->nm_register_func, t_in_elf_dlopen ? 1 : 0, t_requested_modname);
  }

  fprintf(stderr,
          "[hapsim-bridge] ELF napi_module_register: modname='%s' version=%d flags=0x%x reg_fn=%p (in_dlopen=%d req='%s')\n",
          modname, mod->nm_version, mod->nm_flags, (void *)mod->nm_register_func,
          t_in_elf_dlopen ? 1 : 0, t_requested_modname);

  if (mod->nm_modname) {
    record_modname_registered(mod->nm_modname, mod);
  }
  // 返回 0 让 libhapsim_elf 直接调用真宿主 napi_module_register(mod)（不乱给 DT_NEEDED 子库加主库别名！）
  return 0;
}

static void add_search_dir_if_exists(const std::string &dir) {
  struct stat st;
  if (stat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return;
  for (size_t i = 0; i < g_app_lib_dir_count; i++) {
    if (strcmp(g_app_lib_dirs[i], dir.c_str()) == 0) return;
  }
  if (g_app_lib_dir_count < kMaxAppLibDirs) {
    strlcpy(g_app_lib_dirs[g_app_lib_dir_count], dir.c_str(), sizeof(g_app_lib_dirs[0]));
    g_app_lib_dir_count++;
  }
  if (g_elf.elf_add_search_dir) {
    g_elf.elf_add_search_dir(dir.c_str());
  }
  bridge_log("added ELF search dir: %s", dir.c_str());
}

static void scan_lib_dirs_from_env() {
  const char *env_dirs = getenv("HAPSIM_APP_LIB_DIRS");
  if (!env_dirs || !env_dirs[0]) return;

  std::string s(env_dirs);
  size_t start = 0;
  while (start <= s.size()) {
    size_t colon = s.find(':', start);
    std::string dir = (colon == std::string::npos) ? s.substr(start) : s.substr(start, colon - start);
    while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
    if (!dir.empty()) {
      add_search_dir_if_exists(dir);
      // 自动纳入仓颉及常见二级子目录
      add_search_dir_if_exists(dir + "/ohos");
      add_search_dir_if_exists(dir + "/runtime");
      add_search_dir_if_exists(dir + "/cangjie");
    }
    if (colon == std::string::npos) break;
    start = colon + 1;
  }
}

static std::string resolve_default_elf_lib_path() {
  const char *env_p = getenv("HAPSIM_ELF_LIB");
  if (env_p && env_p[0]) return std::string(env_p);

  // 通过本 dylib 路径反推 <repo>/native/elf/build/libhapsim_elf.dylib
  Dl_info info;
  if (dladdr((const void *)&resolve_default_elf_lib_path, &info) && info.dli_fname) {
    std::string self(info.dli_fname);
    size_t pos = self.rfind("/native/bridge/");
    if (pos != std::string::npos) {
      std::string cand = self.substr(0, pos) + "/native/elf/build/libhapsim_elf.dylib";
      if (access(cand.c_str(), R_OK) == 0) return cand;
    }
  }
  const char *root = getenv("HAPSIM_ROOT");
  if (root && root[0]) {
    std::string cand = std::string(root) + "/native/elf/build/libhapsim_elf.dylib";
    if (access(cand.c_str(), R_OK) == 0) return cand;
  }
  const char *fallback = "native/elf/build/libhapsim_elf.dylib";
  if (access(fallback, R_OK) == 0) return std::string(fallback);
  return "";
}

extern "C" void hapsim_video_attach_elf_handle(void *elf_handle);
extern "C" void hapsim_webview_attach_elf_handle(void *elf_handle);

static bool init_elf_bridge_locked() {
  if (g_elf_initialized) return g_elf_available;
  g_elf_initialized = true;

  std::string elf_lib_path = resolve_default_elf_lib_path();
  if (elf_lib_path.empty()) {
    bridge_log("HAPSIM_ELF_LIB not found; ELF .so passthrough disabled");
    return false;
  }

  t_bypass_interpose++;
  void *h = dlopen(elf_lib_path.c_str(), RTLD_NOW | RTLD_LOCAL);
  t_bypass_interpose--;
  if (!h) {
    bridge_err("failed to dlopen libhapsim_elf.dylib (%s): %s", elf_lib_path.c_str(), dlerror());
    return false;
  }

  g_elf.handle = h;
  g_elf.elf_init = (int (*)(void))dlsym(h, "ohos_elf_init");
  g_elf.elf_add_search_dir = (int (*)(const char *))dlsym(h, "ohos_elf_add_search_dir");
  g_elf.elf_add_path_map = (int (*)(const char *, const char *))dlsym(h, "ohos_elf_add_path_map");
  g_elf.elf_set_process_name = (void (*)(const char *))dlsym(h, "ohos_elf_set_process_name");
  g_elf.elf_set_bundle_info =
      (void (*)(const char *, const char *, const char *, const char *))dlsym(h, "ohos_elf_set_bundle_info");
  g_elf.rawfile_set_root = (int (*)(const char *))dlsym(h, "ohos_rawfile_set_root");
  g_elf.elf_load = (OhosElfModule *(*)(const char *, char *, size_t))dlsym(h, "ohos_elf_load");
  g_elf.elf_dlsym = (void *(*)(OhosElfModule *, const char *))dlsym(h, "ohos_elf_dlsym");
  g_elf.elf_module_for_addr = (OhosElfModule *(*)(const void *))dlsym(h, "ohos_elf_module_for_addr");
  g_elf.elf_module_info = (int (*)(const OhosElfModule *, OhosElfModuleInfo *))dlsym(h, "ohos_elf_module_info");
  g_elf.napi_bind_host_dylib = (int (*)(const char *))dlsym(h, "ohos_napi_bind_host_dylib");
  g_elf.napi_set_register_interceptor =
      (void (*)(ohos_napi_register_interceptor, void *))dlsym(h, "ohos_napi_set_register_interceptor");

  if (!g_elf.elf_init || !g_elf.elf_load || !g_elf.napi_bind_host_dylib) {
    bridge_err("libhapsim_elf.dylib missing required symbols");
    return false;
  }

  g_elf.elf_init();

  // 缓存进程内真 libace_napi.dylib 的 napi_module_register
  g_host_napi_module_register = (void (*)(OhosNapiModule *))dlsym(RTLD_DEFAULT, "napi_module_register");

  // 绑定真实进程内 libace_napi.dylib 与 libuv.dylib（RTLD_DEFAULT 复用当前已加载实例）
  t_bypass_interpose++;
  int bind_rc = g_elf.napi_bind_host_dylib("RTLD_DEFAULT");
  if (bind_rc != 0) {
    bind_rc = g_elf.napi_bind_host_dylib("libace_napi.dylib");
  }
  t_bypass_interpose--;

  if (g_elf.napi_set_register_interceptor) {
    g_elf.napi_set_register_interceptor(on_elf_napi_register, nullptr);
  }

  // 配置包名 / 模块名 / Ability 信息
  const char *bundle = getenv("HAPSIM_BUNDLE_NAME");
  const char *mod = getenv("HAPSIM_MODULE_NAME");
  const char *ability = getenv("HAPSIM_ABILITY_NAME");
  if (bundle && bundle[0]) {
    if (g_elf.elf_set_process_name) g_elf.elf_set_process_name(bundle);
    if (g_elf.elf_set_bundle_info) {
      g_elf.elf_set_bundle_info(bundle, "HAPSIM_FINGERPRINT_0001",
                                (mod && mod[0]) ? mod : "entry",
                                (ability && ability[0]) ? ability : "EntryAbility");
    }
  }

  // 配置沙箱路径映射
  const char *sandbox = getenv("HAPSIM_SANDBOX_DIR");
  if (sandbox && sandbox[0] && g_elf.elf_add_path_map) {
    std::string sb(sandbox);
    while (sb.size() > 1 && sb.back() == '/') sb.pop_back();
    std::string el1 = sb + "/el1";
    std::string el2 = sb + "/el2";
    ensure_dir_recursive(el1 + "/base/files");
    ensure_dir_recursive(el1 + "/base/cache");
    ensure_dir_recursive(el1 + "/base/preferences");
    ensure_dir_recursive(el1 + "/base/database");
    ensure_dir_recursive(el2 + "/base/files");
    ensure_dir_recursive(el2 + "/base/cache");
    ensure_dir_recursive(el2 + "/base/preferences");
    ensure_dir_recursive(el2 + "/base/database");
    std::string entry_mod_name = (mod && mod[0]) ? std::string(mod) : std::string("entry");
    auto ensure_mod_sandbox = [&](const std::string &m) {
      if (m.empty()) return;
      ensure_dir_recursive(el1 + "/base/haps/" + m + "/files");
      ensure_dir_recursive(el1 + "/base/haps/" + m + "/cache");
      ensure_dir_recursive(el1 + "/base/haps/" + m + "/preferences");
      ensure_dir_recursive(el1 + "/base/haps/" + m + "/database");
      ensure_dir_recursive(el1 + "/database/" + m + "/rdb");
      ensure_dir_recursive(el2 + "/base/haps/" + m + "/files");
      ensure_dir_recursive(el2 + "/base/haps/" + m + "/cache");
      ensure_dir_recursive(el2 + "/base/haps/" + m + "/preferences");
      ensure_dir_recursive(el2 + "/base/haps/" + m + "/database");
      ensure_dir_recursive(el2 + "/database/" + m + "/rdb");
    };
    ensure_mod_sandbox(entry_mod_name);
    const char *all_mods = getenv("HAPSIM_ALL_MODULES");
    if (all_mods && all_mods[0]) {
      std::string am(all_mods);
      size_t pos = 0;
      while (pos <= am.size()) {
        size_t col = am.find(':', pos);
        std::string item = (col == std::string::npos) ? am.substr(pos) : am.substr(pos, col - pos);
        ensure_mod_sandbox(item);
        if (col == std::string::npos) break;
        pos = col + 1;
      }
    }
    g_elf.elf_add_path_map("/data/storage/el1", el1.c_str());
    g_elf.elf_add_path_map("/data/storage/el2", el2.c_str());
    if (bundle && bundle[0]) {
      std::string bundle_virt = std::string("/data/app/el1/bundle/public/") + bundle;
      std::string bundle_host = el1 + "/bundle";
      ensure_dir_recursive(bundle_host);
      g_elf.elf_add_path_map(bundle_virt.c_str(), bundle_host.c_str());
    }
  }

  // 配置 rawfile 根目录
  const char *rawfile = getenv("HAPSIM_RAWFILE_ROOT");
  if (rawfile && rawfile[0] && g_elf.rawfile_set_root) {
    g_elf.rawfile_set_root(rawfile);
  }

  // 扫描并注册全部 .so 搜索目录
  scan_lib_dirs_from_env();

  // 自动挂载 libhapsim_elf.dylib 视频帧总线（OH_NativeWindow & ANGLE Metal -> XComponent）
  hapsim_video_attach_elf_handle(h);
  // 自动挂载 libhapsim_elf.dylib ArkWeb 原生控制总线（OH_ArkWeb_GetNativeAPI -> WKWebView）
  hapsim_webview_attach_elf_handle(h);

  g_elf_available = true;
  fprintf(stderr,
          "[hapsim-bridge] initialized: elf=%s bind_rc=%d host_reg=%p dirs=%zu\n",
          elf_lib_path.c_str(), bind_rc, (void *)g_host_napi_module_register, g_app_lib_dir_count);
  return true;
}

static bool ensure_elf_bridge() {
  if (g_elf_initialized) return g_elf_available;
  pthread_mutex_lock(&g_elf_mu);
  bool ok = init_elf_bridge_locked();
  pthread_mutex_unlock(&g_elf_mu);
  return ok;
}

static bool find_app_elf_so_for_probe(const char *probe_path, std::string &out_so_path, std::string &out_modname);

static std::string normalize_lib_stem(const char *name) {
  if (!name) return "";
  std::string s(name);
  if (s.rfind("lib", 0) == 0 && s.size() > 3) s = s.substr(3);
  if (s.size() > 3 && s.compare(s.size() - 3, 3, ".so") == 0) s = s.substr(0, s.size() - 3);
  for (char &c : s) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return s;
}

extern "C" void *hapsim_bridge_find_or_load_elf_napi_reg(const char *library_name) {
  if (!library_name || !library_name[0]) return nullptr;
  std::string want = normalize_lib_stem(library_name);
  if (want.empty()) return nullptr;

  auto search_registered = [&]() -> void * {
    pthread_mutex_lock(&g_reg_mu);
    void *found = nullptr;
    for (size_t i = 0; i < g_reg_mod_count; i++) {
      if (!g_reg_mods[i].reg_fn) continue;
      if (strcasecmp(g_reg_mods[i].modname, library_name) == 0 ||
          normalize_lib_stem(g_reg_mods[i].modname) == want) {
        found = reinterpret_cast<void *>(g_reg_mods[i].reg_fn);
        break;
      }
    }
    pthread_mutex_unlock(&g_reg_mu);
    return found;
  };

  if (void *fn = search_registered()) return fn;

  // 若该 libraryname 尚未被 import 加载，按标准 module 探针路径自动加载对应 ELF .so
  if (!ensure_elf_bridge() || !g_elf.elf_load) return nullptr;
  std::string probe = std::string("./module/lib") + want + ".dylib";
  std::string so_path, modname;
  if (!find_app_elf_so_for_probe(probe.c_str(), so_path, modname)) return nullptr;

  char errbuf[512] = {0};
  t_in_elf_dlopen = true;
  t_batch_reg_count = 0;
  strlcpy(t_requested_modname, modname.c_str(), sizeof(t_requested_modname));
  OhosElfModule *mod = g_elf.elf_load(so_path.c_str(), errbuf, sizeof(errbuf));
  t_in_elf_dlopen = false;
  if (!mod) {
    bridge_err("hapsim_bridge_find_or_load_elf_napi_reg: failed to load '%s': %s",
               so_path.c_str(), errbuf);
    return nullptr;
  }
  if (void *fn = search_registered()) return fn;
  OhosNapiModule owned_mod;
  if (find_registered_by_owner(mod, &owned_mod) && owned_mod.nm_register_func) {
    return reinterpret_cast<void *>(owned_mod.nm_register_func);
  }
  return nullptr;
}

// 从 NativeModuleManager 传入的 dylib 探测路径（如 "./module/libh3aoi.dylib" 或
// "./module/libh3aoi_napi.dylib"）解析出模块名，并在 HAPSIM_APP_LIB_DIRS 中查找真 ELF .so。
static bool find_app_elf_so_for_probe(const char *probe_path, std::string &out_so_path, std::string &out_modname) {
  if (!probe_path || !probe_path[0]) return false;

  // 仅拦截 .dylib 探测（且该路径不能是系统或 SDK 已真实存在的 Mach-O dylib）
  size_t plen = strlen(probe_path);
  if (plen < 7 || strcmp(probe_path + plen - 6, ".dylib") != 0) return false;
  if (strstr(probe_path, "/module/") == nullptr && strncmp(probe_path, "module/", 7) != 0) return false;
  if (access(probe_path, R_OK) == 0) return false;  // SDK 原生 dylib 存在 -> 放行原厂

  if (!ensure_elf_bridge() || g_app_lib_dir_count == 0) return false;

  const char *slash = strrchr(probe_path, '/');
  const char *base = slash ? slash + 1 : probe_path;
  std::string stem(base, strlen(base) - 6);  // 去掉 ".dylib"

  // 处理 requireNapi('lib<X>.so') 时 NativeModuleManager 把 '.' 当路径分隔符构造出的
  // `./module/lib<X>/libso.dylib` / `./module/lib<X>/libso_napi.dylib`（如淘宝 libtbnano_compose.so）
  bool dotted_so_probe = false;
  std::string dotted_dir;
  if ((stem == "libso" || stem == "libso_napi") && slash != nullptr) {
    const char *mod_marker = strstr(probe_path, "/module/");
    const char *dir_start = nullptr;
    if (mod_marker) {
      dir_start = mod_marker + 8;
    } else if (strncmp(probe_path, "module/", 7) == 0) {
      dir_start = probe_path + 7;
    }
    if (dir_start && slash > dir_start) {
      std::string sub(dir_start, static_cast<size_t>(slash - dir_start));
      if (!sub.empty() && sub.find('/') == std::string::npos) {
        dotted_so_probe = true;
        dotted_dir = sub;
      }
    }
  }

  // 构造候选模块名列表：原样、去掉前导 lib、去掉尾部 _napi
  std::vector<std::string> stems;
  auto push_unique = [&](const std::string &v) {
    if (v.empty()) return;
    for (const auto &x : stems) {
      if (x == v) return;
    }
    stems.push_back(v);
  };

  if (dotted_so_probe) {
    push_unique(dotted_dir);
    if (dotted_dir.rfind("lib", 0) == 0 && dotted_dir.size() > 3) {
      push_unique(dotted_dir.substr(3));
    }
  } else {
    std::string stripped = stem;
    if (stripped.rfind("lib", 0) == 0 && stripped.size() > 3) {
      stripped = stripped.substr(3);
    }
    // 兼容裸 .so 名（如 "libtbnano_compose.so" -> probe "./module/liblibtbnano_compose.so.dylib"）
    if (stripped.size() > 3 && stripped.compare(stripped.size() - 3, 3, ".so") == 0) {
      std::string noso = stripped.substr(0, stripped.size() - 3);
      if (noso.rfind("lib", 0) == 0 && noso.size() > 3) {
        push_unique(noso.substr(3));
      }
      push_unique(noso);
    }
    push_unique(stripped);
    if (stripped.size() > 5 && stripped.compare(stripped.size() - 5, 5, "_napi") == 0) {
      push_unique(stripped.substr(0, stripped.size() - 5));
    }
    push_unique(stem);
  }

  // 在所有搜索目录按优先级查找对应 .so（含不区分大小写兜底，兼容 NativeModuleManager 全小写化）
  for (const auto &name : stems) {
    std::vector<std::string> filenames;
    if (name.rfind("lib", 0) == 0) {
      filenames.push_back(name + ".so");
    } else {
      filenames.push_back("lib" + name + ".so");
      filenames.push_back(name + ".so");
      filenames.push_back("lib" + name + "_napi.so");
    }
    for (size_t di = 0; di < g_app_lib_dir_count; di++) {
      for (const auto &fn : filenames) {
        std::string cand = std::string(g_app_lib_dirs[di]) + "/" + fn;
        struct stat st;
        if (stat(cand.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
          out_so_path = cand;
          out_modname = dotted_so_probe ? (dotted_dir + ".so") : name;
          return true;
        }
      }
    }
    for (size_t di = 0; di < g_app_lib_dir_count; di++) {
      DIR *dp = opendir(g_app_lib_dirs[di]);
      if (!dp) continue;
      struct dirent *ent = nullptr;
      while ((ent = readdir(dp)) != nullptr) {
        if (ent->d_name[0] == '.') continue;
        for (const auto &fn : filenames) {
          if (strcasecmp(ent->d_name, fn.c_str()) == 0) {
            std::string cand = std::string(g_app_lib_dirs[di]) + "/" + ent->d_name;
            struct stat st;
            if (stat(cand.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
              closedir(dp);
              out_so_path = cand;
              out_modname = dotted_so_probe ? (dotted_dir + ".so") : name;
              return true;
            }
          }
        }
      }
      closedir(dp);
    }
  }
  return false;
}

// ============================================================================
// 4. fopen / dlopen / dlsym / dlclose Interpose
// ============================================================================

// 不透明伪 LIBHANDLE 表：让 NativeModuleManager 后续的 dlsym(lib, "napi_onLoad") /
// dlsym(lib, "NAPI_<mod>_GetABCCode") 等查询透明路由到 ohos_elf_dlsym(mod, sym)。
static constexpr size_t kMaxElfHandles = 512;
static constexpr uint64_t kElfHandleMagic = 0x48415053454C4631ULL;
struct HapsimElfHandle {
  uint64_t magic;
  OhosElfModule *mod;
  char modname[128];
};
static HapsimElfHandle g_elf_handles[kMaxElfHandles];
static size_t g_elf_handle_count = 0;
static pthread_mutex_t g_elf_handle_mu = PTHREAD_MUTEX_INITIALIZER;

static void *register_elf_handle(OhosElfModule *mod, const char *modname) {
  if (!mod) return nullptr;
  pthread_mutex_lock(&g_elf_handle_mu);
  for (size_t i = 0; i < g_elf_handle_count; i++) {
    if (g_elf_handles[i].mod == mod) {
      void *ret = (void *)&g_elf_handles[i];
      pthread_mutex_unlock(&g_elf_handle_mu);
      return ret;
    }
  }
  if (g_elf_handle_count < kMaxElfHandles) {
    HapsimElfHandle *h = &g_elf_handles[g_elf_handle_count++];
    h->magic = kElfHandleMagic;
    h->mod = mod;
    strlcpy(h->modname, modname ? modname : "", sizeof(h->modname));
    pthread_mutex_unlock(&g_elf_handle_mu);
    return (void *)h;
  }
  pthread_mutex_unlock(&g_elf_handle_mu);
  return nullptr;
}

static HapsimElfHandle *lookup_elf_handle(void *handle) {
  uintptr_t addr = (uintptr_t)handle;
  uintptr_t lo = (uintptr_t)&g_elf_handles[0];
  uintptr_t hi = (uintptr_t)&g_elf_handles[kMaxElfHandles];
  if (addr < lo || addr >= hi) return nullptr;
  if (((addr - lo) % sizeof(HapsimElfHandle)) != 0) return nullptr;
  HapsimElfHandle *h = (HapsimElfHandle *)handle;
  return (h->magic == kElfHandleMagic && h->mod != nullptr) ? h : nullptr;
}

// 屏蔽已知在桌面 Previewer 运行时中存在残缺的原生系统模块 dylib：
// - module/data/libpreferences.dylib: getPreferencesSync 恒返回 undefined
// - module/net/libhttp.dylib: CA 证书路径写死鸿蒙 /etc/security/certificates，macOS 必报 2300077
// - module/data/librdb.dylib: 仅 71KB 残缺空壳
// 屏蔽后 ArkCompiler NativeModuleManager 自动回落至 globalThis.requireNapi / hapsim_polyfill.js
// （由 hapsim_net / hapsim_storage 驱动真联网与真持久化）。
// 可通过环境变量 HAPSIM_MASK_SYSTEM_DYLIBS 覆写（冒号分隔子串；设为空串可关闭）。
static bool should_mask_broken_sdk_dylib(const char *path) {
  if (!path || !path[0]) return false;
  if (strstr(path, "/module/") == nullptr && strncmp(path, "module/", 7) != 0) return false;
  const char *env_mask = getenv("HAPSIM_MASK_SYSTEM_DYLIBS");
  const char *spec = env_mask ? env_mask : "module/data/libpreferences.dylib:module/net/libhttp.dylib:module/data/librdb.dylib";
  if (!spec[0]) return false;

  const char *p = spec;
  while (*p) {
    const char *colon = strchr(p, ':');
    size_t len = colon ? (size_t)(colon - p) : strlen(p);
    if (len > 0 && len < 256) {
      char pat[256];
      memcpy(pat, p, len);
      pat[len] = '\0';
      if (strstr(path, pat) != nullptr) {
        return true;
      }
    }
    if (!colon) break;
    p = colon + 1;
  }
  return false;
}

extern "C" void hapsim_nav_set_main_env(void *env);
extern "C" void hapsim_ensure_nav_route_installed(void);
extern "C" void hapsim_try_install_nav_route_fast(void);
extern "C" int uv_fs_access(void *loop, void *req, const char *path, int mode, void *cb);
typedef void (*UvHandleCb)(void *handle);
extern "C" int uv_async_init(void *loop, void *async, UvHandleCb cb);
extern "C" int uv_timer_start(void *handle, UvHandleCb cb, uint64_t timeout, uint64_t repeat);
extern "C" void uv_close(void *handle, UvHandleCb close_cb);

namespace OHOS {
namespace Ace {
class ContainerScope {
 public:
  static int32_t CurrentId();
  static int32_t RecentActiveId();
  static int32_t DefaultId();
  static void UpdateCurrent(int32_t id);
};
}  // namespace Ace
}  // namespace OHOS

// 将运行时对 `-hsp <dir>/apiMock/*.abc` 的探测与读取透明重定向至纯自研 `<dir>/hapsim_polyfill.abc`，
// 同时兜底 `../resources/...` 至 `$HAPSIM_RUNTIME_DIR/resources/...`（支持运行时目录独立搬移）
static bool resolve_standalone_polyfill_redirect(const char *path, std::string &out) {
  if (!path || !path[0]) return false;
  if (strncmp(path, "../resources/", 13) == 0 || strcmp(path, "../resources") == 0) {
    t_bypass_interpose++;
    bool orig_ok = (access(path, R_OK) == 0);
    t_bypass_interpose--;
    if (!orig_ok) {
      const char *rt = getenv("HAPSIM_RUNTIME_DIR");
      if (rt && rt[0]) {
        std::string cand = std::string(rt) + (path + 2);  // strip ".."
        t_bypass_interpose++;
        bool cand_ok = (access(cand.c_str(), R_OK) == 0);
        t_bypass_interpose--;
        if (cand_ok) {
          out = cand;
          return true;
        }
      }
    }
    return false;
  }
  const char *marker = strstr(path, "/apiMock/");
  if (!marker) return false;
  size_t len = strlen(path);
  if (len < 4 || strcmp(path + len - 4, ".abc") != 0) return false;

  std::string dir(path, (size_t)(marker - path));
  std::string cand = dir + "/hapsim_polyfill.abc";
  t_bypass_interpose++;
  bool ok = (access(cand.c_str(), R_OK) == 0);
  t_bypass_interpose--;
  if (ok) {
    out = cand;
    return true;
  }
  const char *env_abc = getenv("HAPSIM_POLYFILL_ABC");
  if (env_abc && env_abc[0]) {
    t_bypass_interpose++;
    ok = (access(env_abc, R_OK) == 0);
    t_bypass_interpose--;
    if (ok) {
      out = env_abc;
      return true;
    }
  }
  return false;
}

static bool resolve_ohos_sandbox_path(const char *path, std::string &out) {
  if (!path || !path[0]) return false;
  // 0) /resources/rawfile/... 或 resources/rawfile/...（ArkUI FileImageLoader / RosenFontLoader 直接传 $rawfile 相对根路径）
  const char *rf_sub = nullptr;
  if (strncmp(path, "/resources/rawfile/", 19) == 0) {
    rf_sub = path + 18;  // 保留前导 '/'
  } else if (strncmp(path, "resources/rawfile/", 18) == 0) {
    rf_sub = path + 17;  // 保留前导 '/'
  }
  if (rf_sub) {
    const char *raw_root = getenv("HAPSIM_RAWFILE_ROOT");
    if (raw_root && raw_root[0]) {
      std::string rr(raw_root);
      while (rr.size() > 1 && rr.back() == '/') rr.pop_back();
      struct stat st;
      t_bypass_interpose++;
      std::string c1 = rr + rf_sub;
      if (stat(c1.c_str(), &st) == 0) {
        t_bypass_interpose--;
        out = c1;
        return true;
      }
      const std::string suffix = "/resources/rawfile";
      if (rr.size() > suffix.size() &&
          rr.compare(rr.size() - suffix.size(), suffix.size(), suffix) == 0) {
        std::string entry_root = rr.substr(0, rr.size() - suffix.size());
        size_t sl = entry_root.rfind('/');
        std::string app_root = (sl != std::string::npos) ? entry_root.substr(0, sl) : "";
        const char *all_mods = getenv("HAPSIM_ALL_MODULES");
        if (!app_root.empty() && all_mods && all_mods[0]) {
          std::string am(all_mods);
          size_t pos = 0;
          while (pos <= am.size()) {
            size_t col = am.find(':', pos);
            std::string m = (col == std::string::npos) ? am.substr(pos) : am.substr(pos, col - pos);
            if (!m.empty()) {
              std::string c_hsp = app_root + "/" + m + "/resources/rawfile" + rf_sub;
              if (stat(c_hsp.c_str(), &st) == 0) {
                t_bypass_interpose--;
                out = c_hsp;
                return true;
              }
            }
            if (col == std::string::npos) break;
            pos = col + 1;
          }
        }
      }
      t_bypass_interpose--;
    }
    return false;
  }

  // 快速过滤：99.9% 的宿主机路径不涉及 OHOS 沙箱虚拟路径
  const char *ds = strstr(path, "/data/storage/el");
  const char *da = (!ds && strncmp(path, "/data/app/el1/bundle/public/", 28) == 0) ? path : nullptr;
  if (!ds && !da) {
    // 兼容 FileUriHelper::GetRealPath("file://<bundleName><hostAbsPath>") 仅剥离 "file://"
    // 后遗留的 "<bundleName>/Users/..."（或完整 "file://<bundleName>/Users/..." / "file:///Users/..."）
    // 典型场景：微信头像/聊天图片 file://com.tencent.wechat/Users/.../.idea/previewer/el2/base/haps/entry/files/...
    const char *p = path;
    bool had_file_scheme = (strncmp(p, "file://", 7) == 0);
    if (had_file_scheme) p += 7;
    if (had_file_scheme && p[0] == '/') {
      out = p;
      return true;
    }
    if (p[0] != '/' && p[0] != '\0') {
      const char *sl = strchr(p, '/');
      if (sl && sl > p) {
        size_t auth_len = static_cast<size_t>(sl - p);
        const char *rest = sl;  // 以 '/' 开头
        bool match = false;
        const char *sb_env2 = getenv("HAPSIM_SANDBOX_DIR");
        if (sb_env2 && sb_env2[0]) {
          std::string sb2(sb_env2);
          while (sb2.size() > 1 && sb2.back() == '/') sb2.pop_back();
          if (strncmp(rest, sb2.c_str(), sb2.size()) == 0 &&
              (rest[sb2.size()] == '/' || rest[sb2.size()] == '\0')) {
            match = true;
          }
        }
        if (!match) {
          bool has_dot = (memchr(p, '.', auth_len) != nullptr);
          bool not_rel = !(auth_len == 1 && p[0] == '.') && !(auth_len == 2 && p[0] == '.' && p[1] == '.');
          if ((had_file_scheme || (has_dot && not_rel)) &&
              (strncmp(rest, "/Users/", 7) == 0 || strncmp(rest, "/tmp/", 5) == 0 ||
               strncmp(rest, "/var/", 5) == 0 || strncmp(rest, "/private/", 9) == 0 ||
               strncmp(rest, "/home/", 6) == 0 || strncmp(rest, "/opt/", 5) == 0 ||
               strncmp(rest, "/Volumes/", 9) == 0)) {
            match = true;
          }
        }
        if (match) {
          out = rest;
          return true;
        }
      }
    }
    return false;
  }

  const char *sb_env = getenv("HAPSIM_SANDBOX_DIR");
  if (!sb_env || !sb_env[0]) return false;
  std::string sb(sb_env);
  while (sb.size() > 1 && sb.back() == '/') sb.pop_back();

  if (ds) {
    // 允许以下合法前缀形态：
    // 1. "/data/storage/el1..." / "/data/storage/el2..."
    // 2. "<bundle>/data/storage/el1..." / "/<bundle>/data/storage/el1..." (FileUriHelper::GetRealPath 裁掉 file:// 后)
    // 3. "file://<bundle>/data/storage/el1..." 或 "file:///data/storage/el1..."
    // 排除已经映射后的宿主机绝对路径（如 /Users/.../el2/... 不会含 /data/storage/el，但防嵌套）
    if (ds != path) {
      std::string prefix(path, static_cast<size_t>(ds - path));
      if (prefix.rfind("file://", 0) == 0) {
        prefix = prefix.substr(7);
      }
      if (!prefix.empty() && prefix[0] == '/') {
        prefix = prefix.substr(1);
      }
      // 合法 prefix 只能为空或单个 bundleName（不含 '/'）
      if (prefix.find('/') != std::string::npos) {
        return false;
      }
    }

    if (strncmp(ds, "/data/storage/el1/bundle", 24) == 0 && (ds[24] == '\0' || ds[24] == '/')) {
      const char *bsub = ds + 24;  // "" 或 "/<mod>/..." 或 "/resources/resfile/..."
      const char *raw_root = getenv("HAPSIM_RAWFILE_ROOT");
      if (raw_root && raw_root[0]) {
        std::string rr(raw_root);
        while (rr.size() > 1 && rr.back() == '/') rr.pop_back();
        const std::string suffix = "/resources/rawfile";
        if (rr.size() > suffix.size() &&
            rr.compare(rr.size() - suffix.size(), suffix.size(), suffix) == 0) {
          std::string entry_root = rr.substr(0, rr.size() - suffix.size());
          size_t sl = entry_root.rfind('/');
          std::string app_root = (sl != std::string::npos) ? entry_root.substr(0, sl) : "";
          struct stat st;
          t_bypass_interpose++;
          // 1) /data/storage/el1/bundle/<module>/... -> <app_root>/<module>/...
          if (!app_root.empty() && bsub[0] == '/') {
            std::string cand_mod = app_root + bsub;
            if (stat(cand_mod.c_str(), &st) == 0) {
              t_bypass_interpose--;
              out = cand_mod;
              return true;
            }
          }
          // 2) /data/storage/el1/bundle/resources/... -> <entry_root>/resources/...
          std::string cand_entry = entry_root + bsub;
          if (stat(cand_entry.c_str(), &st) == 0) {
            t_bypass_interpose--;
            out = cand_entry;
            return true;
          }
          // 3) 若 entry 不含该 resfile，则按 HAPSIM_ALL_MODULES 探测 HSP 模块目录
          if (!app_root.empty() && bsub[0] == '/') {
            const char *all_mods = getenv("HAPSIM_ALL_MODULES");
            if (all_mods && all_mods[0]) {
              std::string am(all_mods);
              size_t pos = 0;
              while (pos <= am.size()) {
                size_t col = am.find(':', pos);
                std::string m = (col == std::string::npos) ? am.substr(pos) : am.substr(pos, col - pos);
                if (!m.empty()) {
                  std::string cand_hsp = app_root + "/" + m + bsub;
                  if (stat(cand_hsp.c_str(), &st) == 0) {
                    t_bypass_interpose--;
                    out = cand_hsp;
                    return true;
                  }
                }
                if (col == std::string::npos) break;
                pos = col + 1;
              }
            }
          }
          t_bypass_interpose--;
        }
      }
    }

    const char *el_kind = nullptr;
    const char *sub = nullptr;
    if (strncmp(ds, "/data/storage/el1", 17) == 0 && (ds[17] == '\0' || ds[17] == '/')) {
      el_kind = "/el1";
      sub = ds + 17;
    } else if (strncmp(ds, "/data/storage/el2", 17) == 0 && (ds[17] == '\0' || ds[17] == '/')) {
      el_kind = "/el2";
      sub = ds + 17;
    } else {
      return false;
    }

    std::string c1 = sb + el_kind + sub;
    std::string c2 = sb + "/.idea/previewer" + el_kind + sub;
    struct stat st;
    t_bypass_interpose++;
    bool has1 = (stat(c1.c_str(), &st) == 0);
    bool has2 = (!has1 && stat(c2.c_str(), &st) == 0);
    t_bypass_interpose--;
    out = has2 ? c2 : c1;
    return true;
  }

  if (da) {
    // /data/app/el1/bundle/public/<bundle>[/sub...]
    const char *rest = path + 28;
    const char *sl = strchr(rest, '/');
    std::string sub = sl ? std::string(sl) : std::string();
    out = sb + "/el1/bundle" + sub;
    return true;
  }

  return false;
}

static FILE *hapsim_fopen(const char *path, const char *mode) {
  if (t_bypass_interpose > 0) {
    return fopen(path, mode);
  }
  std::string poly_path;
  if (resolve_standalone_polyfill_redirect(path, poly_path)) {
    bridge_log("fopen redirect standalone polyfill: '%s' -> '%s'", path, poly_path.c_str());
    return fopen(poly_path.c_str(), mode);
  }
  t_bypass_interpose++;
  hapsim_try_install_nav_route_fast();
  t_bypass_interpose--;
  if (should_mask_broken_sdk_dylib(path)) {
    bridge_log("fopen mask broken runtime dylib: '%s' -> ENOENT (fallback to JS polyfill)", path);
    errno = ENOENT;
    return nullptr;
  }
  std::string so_path, modname;
  t_bypass_interpose++;
  bool found = find_app_elf_so_for_probe(path, so_path, modname);
  t_bypass_interpose--;
  if (found) {
    bridge_log("fopen intercept: '%s' -> matched ELF '%s' (mod='%s')", path, so_path.c_str(), modname.c_str());
    return fopen("/dev/null", "rb");
  }
  std::string sb_path;
  if (resolve_ohos_sandbox_path(path, sb_path)) {
    bridge_log("fopen redirect sandbox: '%s' -> '%s'", path, sb_path.c_str());
    return fopen(sb_path.c_str(), mode);
  }
  return fopen(path, mode);
}

static int hapsim_open(const char *path, int oflag, ...) {
  mode_t mode = 0;
  bool has_mode = ((oflag & O_CREAT) != 0);
  if (has_mode) {
    va_list ap;
    va_start(ap, oflag);
    mode = (mode_t)va_arg(ap, int);
    va_end(ap);
  }
  if (t_bypass_interpose == 0) {
    std::string poly_path;
    if (resolve_standalone_polyfill_redirect(path, poly_path)) {
      bridge_log("open redirect standalone polyfill: '%s' -> '%s'", path, poly_path.c_str());
      return has_mode ? open(poly_path.c_str(), oflag, mode) : open(poly_path.c_str(), oflag);
    }
    std::string sb_path;
    if (resolve_ohos_sandbox_path(path, sb_path)) {
      bridge_log("open redirect sandbox: '%s' -> '%s'", path, sb_path.c_str());
      return has_mode ? open(sb_path.c_str(), oflag, mode) : open(sb_path.c_str(), oflag);
    }
  }
  return has_mode ? open(path, oflag, mode) : open(path, oflag);
}

static int hapsim_access(const char *path, int mode) {
  if (t_bypass_interpose == 0) {
    std::string poly_path;
    if (resolve_standalone_polyfill_redirect(path, poly_path)) {
      bridge_log("access redirect standalone polyfill: '%s' -> '%s'", path, poly_path.c_str());
      return access(poly_path.c_str(), mode);
    }
    std::string sb_path;
    if (resolve_ohos_sandbox_path(path, sb_path)) {
      bridge_log("access redirect sandbox: '%s' -> '%s'", path, sb_path.c_str());
      return access(sb_path.c_str(), mode);
    }
  }
  return access(path, mode);
}

static int hapsim_stat(const char *path, struct stat *st) {
  if (t_bypass_interpose == 0) {
    std::string poly_path;
    if (resolve_standalone_polyfill_redirect(path, poly_path)) {
      bridge_log("stat redirect standalone polyfill: '%s' -> '%s'", path, poly_path.c_str());
      return stat(poly_path.c_str(), st);
    }
    std::string sb_path;
    if (resolve_ohos_sandbox_path(path, sb_path)) {
      bridge_log("stat redirect sandbox: '%s' -> '%s'", path, sb_path.c_str());
      return stat(sb_path.c_str(), st);
    }
  }
  return stat(path, st);
}

static char *hapsim_realpath(const char *path, char *resolved_path) {
  if (t_bypass_interpose == 0) {
    std::string sb_path;
    if (resolve_ohos_sandbox_path(path, sb_path)) {
      bridge_log("realpath redirect sandbox: '%s' -> '%s'", path, sb_path.c_str());
      char *res = realpath(sb_path.c_str(), resolved_path);
      if (!res) {
        bridge_log("realpath NULL after redirect: orig='%s' mapped='%s' errno=%d",
                   path ? path : "(null)", sb_path.c_str(), errno);
      }
      return res;
    }
  }
  char *res = realpath(path, resolved_path);
  if (!res && t_bypass_interpose == 0 && path && path[0]) {
    bridge_log("realpath NULL: path='%s' errno=%d", path, errno);
  }
  return res;
}

static pthread_mutex_t g_uv_cb_mu = PTHREAD_MUTEX_INITIALIZER;
static std::unordered_map<void *, UvHandleCb> g_uv_async_cbs;
static std::unordered_map<void *, UvHandleCb> g_uv_timer_cbs;

static int32_t ensure_valid_container_scope(int32_t &prev_out) {
  prev_out = OHOS::Ace::ContainerScope::CurrentId();
  if (prev_out >= 0) return -1;
  int32_t active = OHOS::Ace::ContainerScope::RecentActiveId();
  if (active < 0) active = OHOS::Ace::ContainerScope::DefaultId();
  if (active >= 0) {
    OHOS::Ace::ContainerScope::UpdateCurrent(active);
    return active;
  }
  return -1;
}

static void hapsim_uv_async_trampoline(void *handle) {
  UvHandleCb orig = nullptr;
  pthread_mutex_lock(&g_uv_cb_mu);
  auto it = g_uv_async_cbs.find(handle);
  if (it != g_uv_async_cbs.end()) orig = it->second;
  pthread_mutex_unlock(&g_uv_cb_mu);
  if (!orig) return;
  int32_t prev = -2;
  int32_t applied = ensure_valid_container_scope(prev);
  orig(handle);
  if (applied >= 0) {
    OHOS::Ace::ContainerScope::UpdateCurrent(prev);
  }
}

static void hapsim_uv_timer_trampoline(void *handle) {
  UvHandleCb orig = nullptr;
  pthread_mutex_lock(&g_uv_cb_mu);
  auto it = g_uv_timer_cbs.find(handle);
  if (it != g_uv_timer_cbs.end()) orig = it->second;
  pthread_mutex_unlock(&g_uv_cb_mu);
  if (!orig) return;
  int32_t prev = -2;
  int32_t applied = ensure_valid_container_scope(prev);
  orig(handle);
  if (applied >= 0) {
    OHOS::Ace::ContainerScope::UpdateCurrent(prev);
  }
}

static int hapsim_uv_async_init(void *loop, void *async, UvHandleCb cb) {
  if (!cb || !async) {
    return uv_async_init(loop, async, cb);
  }
  pthread_mutex_lock(&g_uv_cb_mu);
  g_uv_async_cbs[async] = cb;
  pthread_mutex_unlock(&g_uv_cb_mu);
  int rc = uv_async_init(loop, async, hapsim_uv_async_trampoline);
  if (rc != 0) {
    pthread_mutex_lock(&g_uv_cb_mu);
    g_uv_async_cbs.erase(async);
    pthread_mutex_unlock(&g_uv_cb_mu);
  }
  return rc;
}

static int hapsim_uv_timer_start(void *handle, UvHandleCb cb, uint64_t timeout, uint64_t repeat) {
  if (!cb || !handle) {
    return uv_timer_start(handle, cb, timeout, repeat);
  }
  pthread_mutex_lock(&g_uv_cb_mu);
  g_uv_timer_cbs[handle] = cb;
  pthread_mutex_unlock(&g_uv_cb_mu);
  int rc = uv_timer_start(handle, hapsim_uv_timer_trampoline, timeout, repeat);
  if (rc != 0) {
    pthread_mutex_lock(&g_uv_cb_mu);
    g_uv_timer_cbs.erase(handle);
    pthread_mutex_unlock(&g_uv_cb_mu);
  }
  return rc;
}

static void hapsim_uv_close(void *handle, UvHandleCb close_cb) {
  if (handle) {
    pthread_mutex_lock(&g_uv_cb_mu);
    g_uv_async_cbs.erase(handle);
    g_uv_timer_cbs.erase(handle);
    pthread_mutex_unlock(&g_uv_cb_mu);
  }
  uv_close(handle, close_cb);
}

static int hapsim_uv_fs_access(void *loop, void *req, const char *path, int mode, void *cb) {
  if (t_bypass_interpose == 0) {
    std::string poly_path;
    if (resolve_standalone_polyfill_redirect(path, poly_path)) {
      bridge_log("uv_fs_access redirect standalone polyfill: '%s' -> '%s'", path, poly_path.c_str());
      return uv_fs_access(loop, req, poly_path.c_str(), mode, cb);
    }
    std::string sb_path;
    if (resolve_ohos_sandbox_path(path, sb_path)) {
      bridge_log("uv_fs_access redirect sandbox: '%s' -> '%s'", path, sb_path.c_str());
      return uv_fs_access(loop, req, sb_path.c_str(), mode, cb);
    }
  }
  return uv_fs_access(loop, req, path, mode, cb);
}

static void *hapsim_dlopen(const char *path, int mode) {
  if (t_bypass_interpose > 0 || !path) {
    return dlopen(path, mode);
  }
  t_bypass_interpose++;
  hapsim_try_install_nav_route_fast();
  t_bypass_interpose--;
  if (should_mask_broken_sdk_dylib(path)) {
    bridge_log("dlopen mask broken SDK dylib: '%s' -> NULL (fallback to JS polyfill)", path);
    return nullptr;
  }
  std::string so_path, modname;
  t_bypass_interpose++;
  bool found = find_app_elf_so_for_probe(path, so_path, modname);
  t_bypass_interpose--;
  if (!found) {
    return dlopen(path, mode);
  }

  fprintf(stderr, "[hapsim-bridge] dlopen intercept: '%s' -> loading OHOS ARM64 ELF '%s'\n",
          path, so_path.c_str());

  char errbuf[512] = {0};
  bool prev_in = t_in_elf_dlopen;
  char prev_req[256];
  memcpy(prev_req, t_requested_modname, sizeof(prev_req));
  size_t prev_batch_cnt = t_batch_reg_count;

  t_in_elf_dlopen = true;
  t_batch_reg_count = 0;
  strlcpy(t_requested_modname, modname.c_str(), sizeof(t_requested_modname));
  t_bypass_interpose++;
  OhosElfModule *mod = g_elf.elf_load(so_path.c_str(), errbuf, sizeof(errbuf));
  t_bypass_interpose--;

  // 检查主库是否导出 HarmonyOS NEXT 懒注册入口 `napi_onLoad`（如微信 libaff_biz.so / libaff_biz_native.so）。
  // 若有 `napi_onLoad`，绝不提前猜测别名，交由 NativeModuleManager::Napi_onLoadCallback 经 hapsim_dlsym 调用！
  void *onload_sym = (mod && g_elf.elf_dlsym) ? g_elf.elf_dlsym(mod, "napi_onLoad") : nullptr;
  if (onload_sym) {
    fprintf(stderr, "[hapsim-bridge] ELF exports napi_onLoad=%p for mod='%s' (deferring to Napi_onLoadCallback)\n",
            onload_sym, modname.c_str());
  }

  // 仅在非 napi_onLoad 模块且未注册精确匹配 modname 时，从明确归属主库 mod 自身（elf_module_for_addr == mod）
  // 的注册项中补注册请求名别名——绝不用 DT_NEEDED 子库顶替主库！
  bool has_own_napi_reg = false;
  if (mod && !onload_sym && g_host_napi_module_register && !is_modname_registered(modname.c_str())) {
    bool saw_exact = false;
    int primary_idx = -1;
    for (size_t i = 0; i < t_batch_reg_count; i++) {
      const OhosNapiModule &rec = t_batch_regs[i];
      if (rec.nm_modname && strcmp(rec.nm_modname, modname.c_str()) == 0) {
        saw_exact = true;
        break;
      }
      if (rec.nm_register_func && g_elf.elf_module_for_addr &&
          g_elf.elf_module_for_addr((const void *)rec.nm_register_func) == mod) {
        primary_idx = (int)i;
      }
    }
    OhosNapiModule chosen_copy;
    bool have_chosen = false;
    if (!saw_exact && primary_idx >= 0) {
      chosen_copy = t_batch_regs[primary_idx];
      have_chosen = true;
    } else if (!saw_exact && t_batch_reg_count == 0 && find_registered_by_owner(mod, &chosen_copy)) {
      // 命中前序 DT_NEEDED 已加载缓存的 ELF（不重跑 .init_array），按归属回查补齐请求名别名
      have_chosen = true;
    }
    if (have_chosen) {
      has_own_napi_reg = true;
      OhosNapiModule *alias = (OhosNapiModule *)calloc(1, sizeof(OhosNapiModule));
      if (alias) {
        *alias = chosen_copy;
        alias->nm_modname = strdup(modname.c_str());
        alias->nm_filename = "";
        record_modname_registered(modname.c_str(), alias);
        fprintf(stderr, "[hapsim-bridge] registering primary NAPI alias '%s' -> '%s' (owned=1)\n",
                modname.c_str(),
                chosen_copy.nm_modname ? chosen_copy.nm_modname : "(null)");
        g_host_napi_module_register(alias);
      }
    }
  }

  size_t loaded_batch_regs = t_batch_reg_count;
  t_in_elf_dlopen = prev_in;
  memcpy(t_requested_modname, prev_req, sizeof(prev_req));
  t_batch_reg_count = prev_batch_cnt;

  if (!mod) {
    bridge_err("ohos_elf_load('%s') FAILED: %s", so_path.c_str(), errbuf);
    return nullptr;
  }

  // 防张冠李戴死递归守卫（学习强国 libzlib.so 劫持 @ohos.zlib -> 污染 resourceManager 缓存 ->
  // arkui.advanced.Dialog 585 层死递归炸栈根治）：
  // 若被拦截的 App ELF 既无 napi_onLoad、也未通过 .init_array 注册任何 NAPI 模块、也未注册匹配 modname
  // 且无 NAPI_<mod>_GetABCCode/GetJSCode 符号，说明它只是同名纯 C 依赖库（非 NAPI 模块）。
  // 此时必须返回 nullptr，避免 NativeModuleManager 把上一个 lastNativeModule_ 误绑到当前 modname！
  bool mod_provides_napi = (onload_sym != nullptr) || has_own_napi_reg ||
                           (loaded_batch_regs > 0) || is_modname_registered(modname.c_str());
  if (!mod_provides_napi && g_elf.elf_dlsym) {
    std::string abc_sym = "NAPI_" + modname + "_GetABCCode";
    std::string js_sym = "NAPI_" + modname + "_GetJSCode";
    if (g_elf.elf_dlsym(mod, abc_sym.c_str()) || g_elf.elf_dlsym(mod, js_sym.c_str())) {
      mod_provides_napi = true;
    }
  }
  if (!mod_provides_napi) {
    fprintf(stderr,
            "[hapsim-bridge] ELF '%s' is non-NAPI C library for probe '%s' (mod='%s') -> returning NULL\n",
            so_path.c_str(), path, modname.c_str());
    return nullptr;
  }

  if (g_elf.elf_module_info) {
    OhosElfModuleInfo info;
    memset(&info, 0, sizeof(info));
    if (g_elf.elf_module_info(mod, &info) == 0) {
      fprintf(stderr,
              "[hapsim-bridge] ELF loaded OK: %s base=0x%lx size=%zu svc=%d tpidr=%d missing=%d%s%s\n",
              so_path.c_str(), (unsigned long)info.base, info.size,
              info.raw_svc_count, info.mrs_tpidr_count, info.missing_import_count,
              (info.missing_imports && info.missing_imports[0]) ? " [" : "",
              (info.missing_imports && info.missing_imports[0]) ? info.missing_imports : "");
    }
  }

  // 返回绑定该 OhosElfModule 的伪 LIBHANDLE，使 NativeModuleManager 后续的 dlsym(lib, "napi_onLoad")
  // 及 NAPI_<mod>_GetABCCode 查询无缝直通 ohos_elf_dlsym！
  void *elf_handle = register_elf_handle(mod, modname.c_str());
  if (elf_handle) return elf_handle;

  t_bypass_interpose++;
  void *ret = dlopen(nullptr, RTLD_LAZY);
  t_bypass_interpose--;
  return ret;
}

static void *hapsim_dlsym(void *handle, const char *symbol) {
  if (t_bypass_interpose > 0 || !symbol) {
    return dlsym(handle, symbol);
  }
  HapsimElfHandle *eh = lookup_elf_handle(handle);
  if (eh) {
    void *sym = g_elf.elf_dlsym ? g_elf.elf_dlsym(eh->mod, symbol) : nullptr;
    if (sym) {
      fprintf(stderr, "[hapsim-bridge] dlsym(ELF '%s', '%s') -> %p\n", eh->modname, symbol, sym);
    } else {
      bridge_log("dlsym(ELF '%s', '%s') -> NULL", eh->modname, symbol);
    }
    return sym;
  }
  return dlsym(handle, symbol);
}

static int hapsim_dlclose(void *handle) {
  if (t_bypass_interpose > 0) {
    return dlclose(handle);
  }
  if (lookup_elf_handle(handle) != nullptr) {
    return 0;  // ELF 模块常驻进程，不传伪句柄给系统 dlclose
  }
  return dlclose(handle);
}

HAPSIM_INTERPOSE(hapsim_fopen, fopen);
HAPSIM_INTERPOSE(hapsim_open, open);
HAPSIM_INTERPOSE(hapsim_access, access);
HAPSIM_INTERPOSE(hapsim_stat, stat);
HAPSIM_INTERPOSE(hapsim_realpath, realpath);
HAPSIM_INTERPOSE(hapsim_uv_fs_access, uv_fs_access);
HAPSIM_INTERPOSE(hapsim_uv_async_init, uv_async_init);
HAPSIM_INTERPOSE(hapsim_uv_timer_start, uv_timer_start);
HAPSIM_INTERPOSE(hapsim_uv_close, uv_close);
HAPSIM_INTERPOSE(hapsim_dlopen, dlopen);
HAPSIM_INTERPOSE(hapsim_dlsym, dlsym);
HAPSIM_INTERPOSE(hapsim_dlclose, dlclose);

// ============================================================================
// 5. Release 包无 $debugLine 的 Inspector 树自动修复
// ============================================================================
// 外部符号声明（由开源 OpenHarmony libpreviewer_window.dylib & libace_compatible.dylib 导出）
namespace OHOS {
namespace Previewer {
class PreviewerWindow {
 public:
  void *GetWindowObject();
};
}  // namespace Previewer
namespace Ace {
namespace Platform {
class AceAbility {
 public:
  std::string GetJSONTree();
};
}  // namespace Platform
}  // namespace Ace
}  // namespace OHOS

// UINode/FrameNode/StageManager 布局常量（支持运行时动态识别 OpenHarmony 6.0+ 符号与槽位）：
// - PipelineContext::GetStageManager(): 直接调用公开导出符号 _ZN4OHOS3Ace2NG15PipelineContext15GetStageManagerEv
// - FrameNode::TypeId(): 直接调用公开导出符号 _ZN4OHOS3Ace2NG9FrameNode6TypeIdEv
// - StageManager::stageNode_: *(void**)((char*)stageMgr + 56) -> FrameNode*
// - UINode::GetChildren(bool): OHOS 6.0 vtable slot 20 (+0xa0), 旧版 slot 19 (+0x98), 自动探测
// - UINode::tag_: std::string at offset +88 (+0x58)
// - UINode::debugLine_: std::string at offset +464 (+0x1d0)
static constexpr size_t kOffsetStageMgrNode = 56;
static constexpr size_t kOffsetUINodeTag = 88;
static constexpr size_t kOffsetUINodeDebugLine = 464;
static size_t g_vtable_slot_uinode_get_children = 20;  // +0xa0 (OpenHarmony 6.0)
static size_t g_vtable_slot_window_get_uicontent = 149;  // +0x4a8 (OpenHarmony 6.0)
static uint64_t g_frame_node_type_id = 0x6b340551db342c32ULL;
static pthread_once_t g_ace_abi_once = PTHREAD_ONCE_INIT;

static void detect_ace_inspector_abi_impl() {
  // 1) FrameNode::TypeId(): 优先调公开符号，否则用与 libc++ 同源的 std::hash<std::string> 计算
  using TypeIdFn = uint64_t (*)(void);
  auto fn_type_id = (TypeIdFn)dlsym(RTLD_DEFAULT, "_ZN4OHOS3Ace2NG9FrameNode6TypeIdEv");
  if (fn_type_id) {
    uint64_t tid = fn_type_id();
    if (tid != 0) g_frame_node_type_id = tid;
  } else {
    g_frame_node_type_id = static_cast<uint64_t>(std::hash<std::string>{}(std::string("FrameNode")));
  }

  // 2) 通过 PipelineContext::GetStageManager() 入口指令 `add x0, x0, #imm` 判别 UINode vtable 布局
  void *sym_stage_mgr = dlsym(RTLD_DEFAULT, "_ZN4OHOS3Ace2NG15PipelineContext15GetStageManagerEv");
  if (sym_stage_mgr) {
    uint32_t insn0 = *(const uint32_t *)sym_stage_mgr;
    if ((insn0 & 0xFFC003FFu) == 0x91000000u) {
      uint32_t imm = (insn0 >> 10) & 0xFFFu;
      // OpenHarmony 6.0-Release: PipelineContext::stageManager_ = +0xf78 (3960), UINode::GetChildren = slot 20 (+0xa0)
      // Legacy API 20 snapshot:  PipelineContext::stageManager_ = +0xf68 (3944), UINode::GetChildren = slot 19 (+0x98)
      g_vtable_slot_uinode_get_children = (imm >= 0xf70u) ? 20 : 19;
    }
  }

  // 3) 扫描 JsAppImpl::GetJSONTree() 识别 `window->GetUIContent()` vtable 槽位 (`ldr x8, [x8, #imm]`)
  void *sym_jsapp_json = dlsym(RTLD_DEFAULT, "_ZN9JsAppImpl11GetJSONTreeEv");
  if (sym_jsapp_json) {
    const uint32_t *code = (const uint32_t *)sym_jsapp_json;
    for (int i = 0; i < 24; i++) {
      uint32_t insn = code[i];
      if ((insn & 0xFFC003FFu) == 0xF9400108u) {  // ldr x8, [x8, #uimm*8]
        size_t off = (size_t)((insn >> 10) & 0xFFFu) * 8u;
        if (off >= 0x300u && off <= 0x800u) {
          g_vtable_slot_window_get_uicontent = off / 8u;
          break;
        }
      }
    }
  }

  fprintf(stderr,
          "[hapsim-bridge] detected ArkUI ABI: Window::GetUIContent=slot %zu UINode::GetChildren=slot %zu FrameNode::TypeId=0x%llx\n",
          g_vtable_slot_window_get_uicontent, g_vtable_slot_uinode_get_children,
          (unsigned long long)g_frame_node_type_id);
}

static inline void ensure_ace_inspector_abi_detected() {
  pthread_once(&g_ace_abi_once, detect_ace_inspector_abi_impl);
}

struct LibcppListNode {
  LibcppListNode *prev;
  LibcppListNode *next;
  void *value;  // RefPtr<UINode> raw pointer
};

static bool is_release_inspector_fix_enabled() {
  const char *v = getenv("HAPSIM_FIX_RELEASE_INSPECTOR");
  if (!v || !v[0]) return true;  // 默认开启
  return strcmp(v, "0") != 0 && strcmp(v, "false") != 0;
}

static bool is_arkui_frame_node(void *ui_node, uintptr_t stage_frame_vptr) {
  if (!ui_node) return false;
  uintptr_t vtbl1 = *(uintptr_t *)ui_node;
  if (!vtbl1) return false;
  // 1) O(1) 精确匹配：stage_node 自身为 NG::FrameNode，其主 vptr 覆盖全部标准 FrameNode 实例
  if (stage_frame_vptr && vtbl1 == stage_frame_vptr) return true;
  // 2) 对 FrameNode 派生子类（NavDestinationGroupNode / CustomFrameNode 等）：
  //    通过 AceType::DynamicCast<FrameNode> 校验 TypeId；同时兼容不含虚基表偏移的子类
  int64_t off1 = *(const int64_t *)(vtbl1 - 80);
  if (off1 >= -65536 && off1 <= 65536) {
    char *sub = (char *)ui_node + off1;
    uintptr_t vtbl2 = *(uintptr_t *)sub;
    if (vtbl2) {
      int64_t off2 = *(const int64_t *)(vtbl2 - 64);
      if (off2 >= -65536 && off2 <= 65536) {
        char *ace_type = sub + off2;
        uintptr_t vtbl3 = *(uintptr_t *)ace_type;
        if (vtbl3) {
          using CastFn = void *(*)(void *, uint64_t);
          CastFn cast_fn = *(CastFn *)(vtbl3 + 16);
          if (cast_fn && cast_fn(ace_type, g_frame_node_type_id) != nullptr) {
            return true;
          }
        }
      }
    }
  }
  return false;
}

static const char *read_libcpp_string_cstr(const void *str_addr, size_t *out_len) {
  const uint8_t *raw = (const uint8_t *)str_addr;
  int8_t last = (int8_t)raw[23];
  if (last < 0) {
    // long string: [0..7]=ptr, [8..15]=size
    const char *ptr = *(const char *const *)raw;
    size_t sz = *(const size_t *)(raw + 8);
    if (out_len) *out_len = sz;
    return ptr ? ptr : "";
  } else {
    // short string (SSO): [0..22]=data, [23]=size
    if (out_len) *out_len = (size_t)(uint8_t)last;
    return (const char *)raw;
  }
}

static bool patch_uinode_debugline_recursive(void *ui_node, uintptr_t stage_frame_vptr,
                                             int depth, int &visited, int &patched) {
  if (!ui_node || depth > 128 || visited >= 8192) return false;
  visited++;

  // 读取节点 tag
  size_t tag_len = 0;
  const char *tag = read_libcpp_string_cstr((const char *)ui_node + kOffsetUINodeTag, &tag_len);
  bool is_container_skip =
      (tag_len == 5 && memcmp(tag, "stage", 5) == 0) ||
      (tag_len == 4 && memcmp(tag, "page", 4) == 0) ||
      (tag_len == 4 && memcmp(tag, "root", 4) == 0) ||
      (tag_len == 6 && memcmp(tag, "JsView", 6) == 0);

  if (!is_container_skip && is_arkui_frame_node(ui_node, stage_frame_vptr)) {
    uint8_t *dl_raw = (uint8_t *)ui_node + kOffsetUINodeDebugLine;
    // 仅当 debugLine_ 为空 SSO 字符串时原地写入 "r:1" (len=3)，零堆分配且析构安全
    if (dl_raw[23] == 0 && dl_raw[0] == 0) {
      dl_raw[0] = 'r';
      dl_raw[1] = ':';
      dl_raw[2] = '1';
      dl_raw[3] = '\0';
      __atomic_store_n(&dl_raw[23], (uint8_t)3, __ATOMIC_RELEASE);
      patched++;
    }
  }

  // 遍历 children: UINode::GetChildren(false) (动态探测 vtable 槽位)
  void **vtbl = *(void ***)ui_node;
  if (!vtbl) return true;
  using GetChildrenFn = const LibcppListNode *(*)(void *, bool);
  GetChildrenFn get_children = (GetChildrenFn)vtbl[g_vtable_slot_uinode_get_children];
  if (!get_children) return true;

  const LibcppListNode *sentinel = get_children(ui_node, false);
  if (!sentinel) return true;

  const LibcppListNode *cur = sentinel->next;
  int guard = 0;
  while (cur && cur != sentinel && guard < 4096) {
    guard++;
    if (cur->value) {
      patch_uinode_debugline_recursive(cur->value, stage_frame_vptr, depth + 1, visited, patched);
    }
    cur = cur->next;
  }
  return true;
}

static int patch_current_page_release_debug_lines() {
  using IntFn = int (*)(void);
  using SetIntFn = void (*)(int);
  using GetCtxPtrFn = void *(*)(void);

  static IntFn fn_current_id = (IntFn)dlsym(RTLD_DEFAULT, "_ZN4OHOS3Ace14ContainerScope9CurrentIdEv");
  static IntFn fn_recent_id = (IntFn)dlsym(RTLD_DEFAULT, "_ZN4OHOS3Ace14ContainerScope14RecentActiveIdEv");
  static IntFn fn_singleton_id = (IntFn)dlsym(RTLD_DEFAULT, "_ZN4OHOS3Ace14ContainerScope11SingletonIdEv");
  static SetIntFn fn_update_id = (SetIntFn)dlsym(RTLD_DEFAULT, "_ZN4OHOS3Ace14ContainerScope13UpdateCurrentEi");
  static GetCtxPtrFn fn_get_ctx =
      (GetCtxPtrFn)dlsym(RTLD_DEFAULT, "_ZN4OHOS3Ace2NG15PipelineContext26GetCurrentContextPtrSafelyEv");

  if (!fn_get_ctx) {
    bridge_err("PipelineContext::GetCurrentContextPtrSafely not found");
    return 0;
  }

  int saved_id = fn_current_id ? fn_current_id() : -1;
  void *ctx = fn_get_ctx();

  int cand_ids[4] = {
      fn_recent_id ? fn_recent_id() : -1,
      fn_singleton_id ? fn_singleton_id() : -1,
      0,
      100000,
  };
  for (int i = 0; !ctx && i < 4; i++) {
    if (cand_ids[i] >= 0 && fn_update_id) {
      fn_update_id(cand_ids[i]);
      ctx = fn_get_ctx();
    }
  }

  int patched = 0;
  if (ctx) {
    ensure_ace_inspector_abi_detected();
    using GetStageMgrFn = void **(*)(void *);
    static GetStageMgrFn fn_get_stage_mgr =
        (GetStageMgrFn)dlsym(RTLD_DEFAULT, "_ZN4OHOS3Ace2NG15PipelineContext15GetStageManagerEv");
    void **stage_mgr_ref = fn_get_stage_mgr ? fn_get_stage_mgr(ctx) : (void **)((char *)ctx + 3960);
    void *stage_mgr = stage_mgr_ref ? *stage_mgr_ref : nullptr;
    void *stage_node = stage_mgr ? *(void **)((char *)stage_mgr + kOffsetStageMgrNode) : nullptr;
    if (stage_node) {
      int visited = 0;
      uintptr_t stage_frame_vptr = *(uintptr_t *)stage_node;
      patch_uinode_debugline_recursive(stage_node, stage_frame_vptr, 0, visited, patched);
      fprintf(stderr,
              "[hapsim-bridge] Release Inspector fix: visited=%d patched_debugLine=%d\n",
              visited, patched);
    } else {
      fprintf(stderr,
              "[hapsim-bridge] Release Inspector fix: ctx=%p stage_mgr_ref=%p stage_mgr=%p stage_node=%p\n",
              ctx, (void *)stage_mgr_ref, stage_mgr, stage_node);
    }
  } else {
    fprintf(stderr, "[hapsim-bridge] Release Inspector fix: PipelineContext unavailable (saved_id=%d)\n", saved_id);
  }

  if (fn_update_id && saved_id >= 0) {
    fn_update_id(saved_id);
  }
  return patched;
}

// ----------------------------------------------------------------------------
// UIContentImpl::GetJSONTree() 堆对象 vtable 接管（-d Simulator 模式）
// ----------------------------------------------------------------------------
using UIContentGetJSONTreeFn = std::string (*)(void *);

static pthread_mutex_t g_vtbl_mu = PTHREAD_MUTEX_INITIALIZER;
static void **g_orig_uicontent_vtbl = nullptr;
// OpenHarmony 6.0-Release UIContentImpl vtable 实测 161 槽 (1288B)，留足 256 槽防截断
static void *g_cloned_uicontent_vtbl_buf[256] = {nullptr};  // [0..1] = offset-to-top + RTTI, [2..] = methods
static UIContentGetJSONTreeFn g_orig_uicontent_get_json_tree = nullptr;

static std::string hapsim_uicontent_get_json_tree(void *self) {
  if (!g_orig_uicontent_get_json_tree) return "";
  std::string res = g_orig_uicontent_get_json_tree(self);
  if (!is_release_inspector_fix_enabled()) return res;

  // 若返回空树（缺少 "$children"），尝试为所有 Release FrameNode 补 debugLine 后重取
  if (res.find("\"$children\"") == std::string::npos) {
    int patched = patch_current_page_release_debug_lines();
    if (patched > 0) {
      res = g_orig_uicontent_get_json_tree(self);
    }
  }
  return res;
}

static void maybe_hook_uicontent_vtable(void *ui_content) {
  if (!ui_content || !is_release_inspector_fix_enabled()) return;

  pthread_mutex_lock(&g_vtbl_mu);
  void **cur_vtbl = *(void ***)ui_content;
  if (!cur_vtbl || cur_vtbl == &g_cloned_uicontent_vtbl_buf[2]) {
    pthread_mutex_unlock(&g_vtbl_mu);
    return;
  }

  if (!g_orig_uicontent_get_json_tree) {
    void *sym = dlsym(RTLD_DEFAULT, "_ZN4OHOS3Ace13UIContentImpl11GetJSONTreeEv");
    if (!sym) {
      pthread_mutex_unlock(&g_vtbl_mu);
      return;
    }

    int target_slot = -1;
    for (int i = 0; i < 80; i++) {
      if (cur_vtbl[i] == sym) {
        target_slot = i;
        break;
      }
    }
    if (target_slot < 0) {
      bridge_log("UIContentImpl::GetJSONTree slot not found in vtable %p", (void *)cur_vtbl);
      pthread_mutex_unlock(&g_vtbl_mu);
      return;
    }

    // 拷贝 [-2 .. +197]（200 槽 = 1600B > 实测 161 槽，保留 offset-to-top 和 RTTI typeinfo 指针）
    memcpy(g_cloned_uicontent_vtbl_buf, cur_vtbl - 2, 200 * sizeof(void *));
    g_orig_uicontent_vtbl = cur_vtbl;
    g_orig_uicontent_get_json_tree = (UIContentGetJSONTreeFn)sym;
    g_cloned_uicontent_vtbl_buf[2 + target_slot] = (void *)&hapsim_uicontent_get_json_tree;
    fprintf(stderr,
            "[hapsim-bridge] hooked UIContentImpl::GetJSONTree via heap vptr (slot=%d orig=%p)\n",
            target_slot, sym);
  }

  if (cur_vtbl == g_orig_uicontent_vtbl) {
    *(void ***)ui_content = &g_cloned_uicontent_vtbl_buf[2];
  }
  pthread_mutex_unlock(&g_vtbl_mu);
}

extern "C" void hapsim_video_hook_window_vtable(void *win);

// 拦截 PreviewerWindow::GetWindowObject()，在拿到 Rosen::Window* 时顺手挂上 UIContentImpl 与 WindowImpl 输入 vtable hook
// 并为 AceContainer (+328) 安装 HapsimNavigationRoute 以支持 API 12+ 系统路由表 (routerMap)
static void *hapsim_get_window_object(OHOS::Previewer::PreviewerWindow *self) {
  void *win = self->GetWindowObject();
  if (win) {
    hapsim_video_hook_window_vtable(win);
  }
  if (win && is_release_inspector_fix_enabled()) {
    ensure_ace_inspector_abi_detected();
    void **win_vtbl = *(void ***)win;
    if (win_vtbl) {
      using GetUIContentFn = void *(*)(void *);
      GetUIContentFn get_ui_content = (GetUIContentFn)win_vtbl[g_vtable_slot_window_get_uicontent];
      if (get_ui_content) {
        void *ui_content = get_ui_content(win);
        if (ui_content) {
          maybe_hook_uicontent_vtable(ui_content);
        }
      }
    }
  }
  hapsim_ensure_nav_route_installed();
  return win;
}

// 同时拦截非 -d 模式的 AceAbility::GetJSONTree()
static std::string hapsim_ace_ability_get_json_tree(OHOS::Ace::Platform::AceAbility *self) {
  std::string res = self->GetJSONTree();
  if (!is_release_inspector_fix_enabled()) return res;
  if (res.find("\"$children\"") == std::string::npos) {
    int patched = patch_current_page_release_debug_lines();
    if (patched > 0) {
      res = self->GetJSONTree();
    }
  }
  return res;
}

// 使用外部 C 符号名挂接 C++ 成员函数 interpose（避免 C++ 成员函数指针强转警告）
extern "C" {
extern void _ZN4OHOS9Previewer15PreviewerWindow15GetWindowObjectEv(void);
extern void _ZN4OHOS3Ace8Platform10AceAbility11GetJSONTreeEv(void);
extern void _ZN4OHOS3Ide12StageContext15GetModuleBufferERKNSt3__112basic_stringIcNS2_11char_traitsIcEENS2_9allocatorIcEEEE(void);
}
HAPSIM_INTERPOSE(hapsim_get_window_object, _ZN4OHOS9Previewer15PreviewerWindow15GetWindowObjectEv);
HAPSIM_INTERPOSE(hapsim_ace_ability_get_json_tree, _ZN4OHOS3Ace8Platform10AceAbility11GetJSONTreeEv);

// 拦截 OHOS::Ide::StageContext::GetModuleBuffer：
// OpenHarmony 6.0 StageContext.h 中 localBundleName 固定为 "bundle"；
// - 当 bundleName == "bundle" 时，原厂走 StageContext.cpp:170-180 (GetLocalModuleBuffer -> GetCloudModuleBuffer)，
//   全程安全且不会进入第 188 行，直接放行原厂实现即可加载全部本地 HSP （多 HSP 模块）。
// - 当 bundleName != "bundle" 时，原厂走第 181-190 行，在 GetSystemModuleBuffer() 返回 nullptr 时
//   未判空直接解引用 buf->size() 触发 SIGSEGV。此处安全串联 GetLocalModuleBuffer(若匹配本包) ->
//   GetCloudModuleBuffer -> GetSystemModuleBuffer，并在 nullptr 时干净返回，彻底根治崩溃。
namespace OHOS {
namespace Ide {
class StageContext {
 public:
  std::vector<uint8_t> *GetModuleBuffer(const std::string &inputPath);
  std::vector<uint8_t> *GetLocalModuleBuffer(const std::string &moduleName);
  std::vector<uint8_t> *GetCloudModuleBuffer(const std::string &moduleName);
  std::vector<uint8_t> *GetSystemModuleBuffer(const std::string &inputPath, const std::string &moduleName);
};
}  // namespace Ide
}  // namespace OHOS

static std::vector<uint8_t> *hapsim_stage_context_get_module_buffer(
    OHOS::Ide::StageContext *self, const std::string &input_path) {
  if (!self) return nullptr;
  size_t slash = input_path.rfind('/');
  if (slash != std::string::npos && slash > 0 && slash + 1 < input_path.size()) {
    std::string bundle = input_path.substr(0, slash);
    std::string mod = input_path.substr(slash + 1);
    // StageContext::localBundleName 固定为 "bundle"，放行原厂安全分支加载本地 HSP
    if (bundle == "bundle") {
      return self->GetModuleBuffer(input_path);
    }
    const char *local_bundle = getenv("HAPSIM_BUNDLE_NAME");
    if (local_bundle && local_bundle[0] && bundle == local_bundle) {
      std::vector<uint8_t> *local_buf = self->GetLocalModuleBuffer(mod);
      if (local_buf) return local_buf;
    }
    std::vector<uint8_t> *cloud = self->GetCloudModuleBuffer(mod);
    if (cloud) return cloud;
    std::vector<uint8_t> *sys = self->GetSystemModuleBuffer(input_path, mod);
    if (!sys) {
      fprintf(stderr,
              "[hapsim-bridge] StageContext::GetModuleBuffer safe-null for missing external/system HSP: %s\n",
              input_path.c_str());
    }
    return sys;
  }
  return self->GetModuleBuffer(input_path);
}
HAPSIM_INTERPOSE(hapsim_stage_context_get_module_buffer,
                 _ZN4OHOS3Ide12StageContext15GetModuleBufferERKNSt3__112basic_stringIcNS2_11char_traitsIcEENS2_9allocatorIcEEEE);

// 拦截 panda::JSNApi::SetpkgContextInfoList：
// OpenHarmony StageContext::SetPkgContextInfo 仅将 entry 模块名放入 pkgContextInfoMap，
// 当跨 HSP 模块（多 HSP 模块）内部发起动态 import() 时，
// ArkCompiler ModulePathHelper::GetPkgContextInfoListElements 按当前 HSP 模块名查表会扑空。
// 拦截后自动把合并好的 pkgContextInfo 同步复制给所有已发现的 HSP 模块名！
namespace panda {
namespace ecmascript {
class EcmaVM;
}
class JSNApi {
 public:
  static void SetpkgContextInfoList(
      ecmascript::EcmaVM *vm,
      const std::map<std::string, std::vector<std::vector<std::string>>> &list);
};
}  // namespace panda

static void hapsim_set_pkg_context_info_list(
    panda::ecmascript::EcmaVM *vm,
    const std::map<std::string, std::vector<std::vector<std::string>>> &list) {
  if (list.empty()) {
    panda::JSNApi::SetpkgContextInfoList(vm, list);
    return;
  }

  std::map<std::string, std::vector<std::vector<std::string>>> expanded = list;
  const auto &base_entries = list.begin()->second;
  std::set<std::string> hsp_mods;

  // 1. 自动从 entries 内提取全部 "moduleName" 紧后的非空模块名（兼容未传环境变量的宿主）
  for (const auto &row : base_entries) {
    for (size_t i = 0; i + 1 < row.size(); i++) {
      if (row[i] == "moduleName" && !row[i + 1].empty()) {
        hsp_mods.insert(row[i + 1]);
      }
    }
  }

  // 2. 合并环境变量 HAPSIM_ALL_MODULES（冒号分隔全部模块名）
  const char *env_mods = getenv("HAPSIM_ALL_MODULES");
  if (env_mods && env_mods[0]) {
    std::string s(env_mods);
    size_t pos = 0;
    while (pos <= s.size()) {
      size_t col = s.find(':', pos);
      std::string m = (col == std::string::npos) ? s.substr(pos) : s.substr(pos, col - pos);
      if (!m.empty()) hsp_mods.insert(m);
      if (col == std::string::npos) break;
      pos = col + 1;
    }
  }

  size_t added = 0;
  for (const auto &m : hsp_mods) {
    if (expanded.find(m) == expanded.end()) {
      expanded[m] = base_entries;
      added++;
    }
  }
  if (added > 0) {
    fprintf(stderr,
            "[hapsim-bridge] SetpkgContextInfoList: mirrored %zu merged pkg entries to +%zu HSP modules (total=%zu)\n",
            base_entries.size(), added, expanded.size());
  }
  panda::JSNApi::SetpkgContextInfoList(vm, expanded);
}

HAPSIM_INTERPOSE(hapsim_set_pkg_context_info_list, panda::JSNApi::SetpkgContextInfoList);

// ============================================================================
// 6. 内置宿主 NAPI 模块 `hapsim_loader`（供 polyfills @ohos:worker 等加载 App 内 modules.abc）
// ============================================================================
using NapiStatus = int;
using NapiEnv = void *;
using NapiValue = void *;
using NapiCbInfo = void *;

struct HostNapiPropDesc {
  const char *utf8name;
  NapiValue name;
  NapiValue (*method)(NapiEnv, NapiCbInfo);
  NapiValue (*getter)(NapiEnv, NapiCbInfo);
  NapiValue (*setter)(NapiEnv, NapiCbInfo);
  NapiValue value;
  uint32_t attributes;
  void *data;
};

static NapiStatus (*g_napi_get_cb_info)(NapiEnv, NapiCbInfo, size_t *, NapiValue *, NapiValue *, void **) = nullptr;
static NapiStatus (*g_napi_get_value_string_utf8)(NapiEnv, NapiValue, char *, size_t, size_t *) = nullptr;
static NapiStatus (*g_napi_create_string_utf8)(NapiEnv, const char *, size_t, NapiValue *) = nullptr;
static NapiStatus (*g_napi_typeof)(NapiEnv, NapiValue, int *) = nullptr;
static NapiStatus (*g_napi_define_properties)(NapiEnv, NapiValue, size_t, const HostNapiPropDesc *) = nullptr;
static NapiStatus (*g_napi_get_undefined)(NapiEnv, NapiValue *) = nullptr;
static NapiStatus (*g_napi_load_module)(NapiEnv, const char *, NapiValue *) = nullptr;
static NapiStatus (*g_napi_load_module_with_info)(NapiEnv, const char *, const char *, NapiValue *) = nullptr;
static NapiStatus (*g_napi_throw_error)(NapiEnv, const char *, const char *) = nullptr;
static bool g_hapsim_loader_registered = false;

static bool resolve_host_napi_loader_apis() {
  if (g_napi_define_properties && (g_napi_load_module_with_info || g_napi_load_module)) return true;
  g_napi_get_cb_info = (decltype(g_napi_get_cb_info))dlsym(RTLD_DEFAULT, "napi_get_cb_info");
  g_napi_get_value_string_utf8 = (decltype(g_napi_get_value_string_utf8))dlsym(RTLD_DEFAULT, "napi_get_value_string_utf8");
  g_napi_create_string_utf8 = (decltype(g_napi_create_string_utf8))dlsym(RTLD_DEFAULT, "napi_create_string_utf8");
  g_napi_typeof = (decltype(g_napi_typeof))dlsym(RTLD_DEFAULT, "napi_typeof");
  g_napi_define_properties = (decltype(g_napi_define_properties))dlsym(RTLD_DEFAULT, "napi_define_properties");
  g_napi_get_undefined = (decltype(g_napi_get_undefined))dlsym(RTLD_DEFAULT, "napi_get_undefined");
  g_napi_load_module = (decltype(g_napi_load_module))dlsym(RTLD_DEFAULT, "napi_load_module");
  g_napi_load_module_with_info = (decltype(g_napi_load_module_with_info))dlsym(RTLD_DEFAULT, "napi_load_module_with_info");
  g_napi_throw_error = (decltype(g_napi_throw_error))dlsym(RTLD_DEFAULT, "napi_throw_error");
  return g_napi_define_properties != nullptr && (g_napi_load_module_with_info != nullptr || g_napi_load_module != nullptr);
}

static bool extract_js_utf8(NapiEnv env, NapiValue val, std::string &out) {
  if (!val || !g_napi_typeof || !g_napi_get_value_string_utf8) return false;
  int vtype = -1;
  if (g_napi_typeof(env, val, &vtype) != 0 || vtype != 4 /* napi_string */) return false;
  size_t len = 0;
  if (g_napi_get_value_string_utf8(env, val, nullptr, 0, &len) != 0) return false;
  out.resize(len + 1);
  size_t copied = 0;
  if (g_napi_get_value_string_utf8(env, val, &out[0], len + 1, &copied) != 0) return false;
  out.resize(copied);
  return true;
}

static NapiValue hapsim_loader_load_abc_module(NapiEnv env, NapiCbInfo info) {
  NapiValue undef = nullptr;
  if (g_napi_get_undefined) g_napi_get_undefined(env, &undef);
  if (!resolve_host_napi_loader_apis() || !g_napi_get_cb_info) return undef;

  size_t argc = 2;
  NapiValue argv[2] = {nullptr, nullptr};
  if (g_napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != 0 || argc < 1) {
    if (g_napi_throw_error) g_napi_throw_error(env, "EINVAL", "loadAbcModule(path, moduleInfo?) requires path");
    return undef;
  }

  std::string path, mod_info;
  if (!extract_js_utf8(env, argv[0], path) || path.empty()) {
    if (g_napi_throw_error) g_napi_throw_error(env, "EINVAL", "loadAbcModule: path must be non-empty string");
    return undef;
  }
  bool has_info = (argc >= 2 && extract_js_utf8(env, argv[1], mod_info) && !mod_info.empty());

  NapiValue res = nullptr;
  NapiStatus st = -1;
  if (has_info && g_napi_load_module_with_info) {
    fprintf(stderr, "[hapsim-bridge] hapsim_loader.loadAbcModule(path='%s', moduleInfo='%s')\n",
            path.c_str(), mod_info.c_str());
    st = g_napi_load_module_with_info(env, path.c_str(), mod_info.c_str(), &res);
  } else if (g_napi_load_module) {
    fprintf(stderr, "[hapsim-bridge] hapsim_loader.loadAbcModule(path='%s')\n", path.c_str());
    st = g_napi_load_module(env, path.c_str(), &res);
  }
  if (st != 0) {
    fprintf(stderr, "[hapsim-bridge] hapsim_loader.loadAbcModule failed: status=%d path='%s' info='%s'\n",
            st, path.c_str(), mod_info.c_str());
    return undef;
  }
  return res ? res : undef;
}

static NapiValue hapsim_loader_ensure_nav_route(NapiEnv env, NapiCbInfo /*info*/) {
  hapsim_nav_set_main_env(env);
  hapsim_ensure_nav_route_installed();
  NapiValue undef = nullptr;
  if (g_napi_get_undefined) g_napi_get_undefined(env, &undef);
  return undef;
}

extern "C" char *hapsim_copy_app_startup_config_json(void);

static NapiValue hapsim_loader_get_app_startup_config(NapiEnv env, NapiCbInfo /*info*/) {
  NapiValue undef = nullptr;
  if (g_napi_get_undefined) g_napi_get_undefined(env, &undef);
  if (!resolve_host_napi_loader_apis() || !g_napi_create_string_utf8) return undef;
  char *json_str = hapsim_copy_app_startup_config_json();
  NapiValue out = undef;
  const char *s = json_str ? json_str : "";
  g_napi_create_string_utf8(env, s, strlen(s), &out);
  free(json_str);
  return out;
}

static NapiValue hapsim_loader_init(NapiEnv env, NapiValue exports) {
  hapsim_nav_set_main_env(env);
  hapsim_ensure_nav_route_installed();
  if (!resolve_host_napi_loader_apis()) return exports;
  HostNapiPropDesc props[] = {
      {"loadAbcModule", nullptr, hapsim_loader_load_abc_module, nullptr, nullptr, nullptr, 0, nullptr},
      {"loadModule", nullptr, hapsim_loader_load_abc_module, nullptr, nullptr, nullptr, 0, nullptr},
      {"ensureNavigationRoute", nullptr, hapsim_loader_ensure_nav_route, nullptr, nullptr, nullptr, 0, nullptr},
      {"getAppStartupConfig", nullptr, hapsim_loader_get_app_startup_config, nullptr, nullptr, nullptr, 0, nullptr},
  };
  g_napi_define_properties(env, exports, 4, props);
  return exports;
}

static OhosNapiModule g_hapsim_loader_sys_mod = {
    1, 0, "", (ohos_napi_addon_register_func)hapsim_loader_init, "hapsim_loader", nullptr, {nullptr, nullptr, nullptr, nullptr}
};
static OhosNapiModule g_hapsim_loader_app_mod = {
    1, 0, "", (ohos_napi_addon_register_func)hapsim_loader_init, "default/hapsim_loader", nullptr, {nullptr, nullptr, nullptr, nullptr}
};

static void register_builtin_hapsim_loader() {
  if (g_hapsim_loader_registered) return;
  if (!g_host_napi_module_register) {
    g_host_napi_module_register = (void (*)(OhosNapiModule *))dlsym(RTLD_DEFAULT, "napi_module_register");
  }
  if (!g_host_napi_module_register) return;
  resolve_host_napi_loader_apis();
  g_hapsim_loader_registered = true;
  g_host_napi_module_register(&g_hapsim_loader_sys_mod);
  g_host_napi_module_register(&g_hapsim_loader_app_mod);
  fprintf(stderr, "[hapsim-bridge] registered builtin NAPI module 'hapsim_loader' (with_info=%p)\n",
          (void *)g_napi_load_module_with_info);
}

extern "C" void hapsim_register_net_and_storage_modules(void);
extern "C" void hapsim_register_video_module(void);
extern "C" void hapsim_register_webview_module(void);
extern "C" void hapsim_register_media_crypto_modules(void);
extern "C" void hapsim_register_concurrency_module(void);

// ============================================================================
// 6b. ICU 数据目录自动初始化与防覆写保护（根治 TextInput 光标停在索引 0 & 分词/断行）
// ============================================================================
// OpenHarmony 6.0 `libhmicuuc.dylib` 默认搜索真机路径 `/system/usr/ohos_icu`，
// 在 macOS 上缺失导致 `ubrk_open_72(UBRK_WORD)` 报 `U_MISSING_RESOURCE_ERROR(2)`，
// 进而使 `TxtParagraph::IsIndexInEmoji` 把末尾光标误判为 Emoji 并归零到索引 0。
extern "C" void u_setDataDirectory_72(const char *directory);

static std::string g_icu_data_dir;

static bool dir_has_icudt(const std::string &dir) {
  if (dir.empty()) return false;
  struct stat st;
  std::string p72 = dir + "/icudt72l.dat";
  if (stat(p72.c_str(), &st) == 0 && S_ISREG(st.st_mode)) return true;
  DIR *dp = opendir(dir.c_str());
  if (!dp) return false;
  bool found = false;
  while (struct dirent *ent = readdir(dp)) {
    if (strncmp(ent->d_name, "icudt", 5) == 0) {
      size_t len = strlen(ent->d_name);
      if (len > 4 && strcmp(ent->d_name + len - 4, ".dat") == 0) {
        found = true;
        break;
      }
    }
  }
  closedir(dp);
  return found;
}

static std::string parent_dir_of(const char *path) {
  if (!path || !path[0]) return "";
  std::string s(path);
  size_t slash = s.find_last_of('/');
  if (slash == std::string::npos || slash == 0) return "";
  return s.substr(0, slash);
}

static void hapsim_u_setDataDirectory_72(const char *directory) {
  if (directory && directory[0] && dir_has_icudt(directory)) {
    g_icu_data_dir = directory;
    u_setDataDirectory_72(directory);
    return;
  }
  if (!g_icu_data_dir.empty()) {
    bridge_log("ignored invalid u_setDataDirectory_72('%s'), keeping '%s'",
               directory ? directory : "(null)", g_icu_data_dir.c_str());
    u_setDataDirectory_72(g_icu_data_dir.c_str());
    return;
  }
  u_setDataDirectory_72(directory);
}
HAPSIM_INTERPOSE(hapsim_u_setDataDirectory_72, u_setDataDirectory_72);

static void init_icu_data_directory(void) {
  std::vector<std::string> candidates;
  const char *env_icu = getenv("ICU_DATA");
  if (env_icu && env_icu[0]) candidates.emplace_back(env_icu);

  // 1) 通过 dladdr 精准定位进程已加载的 libhmicuuc.dylib 所在目录（不受 Previewer_adhoc 拷贝路径影响）
  Dl_info dli;
  memset(&dli, 0, sizeof(dli));
  if (dladdr(reinterpret_cast<const void *>(&u_setDataDirectory_72), &dli) && dli.dli_fname) {
    std::string d = parent_dir_of(dli.dli_fname);
    if (!d.empty()) candidates.push_back(d);
  }
  // 2) DYLD_LIBRARY_PATH 中逐个候选目录
  const char *dyld_lp = getenv("DYLD_LIBRARY_PATH");
  if (dyld_lp && dyld_lp[0]) {
    const char *p = dyld_lp;
    while (*p) {
      const char *colon = strchr(p, ':');
      std::string d = colon ? std::string(p, static_cast<size_t>(colon - p)) : std::string(p);
      if (!d.empty()) candidates.push_back(d);
      if (!colon) break;
      p = colon + 1;
    }
  }
  // 3) 可执行文件所在目录兜底
  char exe_buf[4096];
  uint32_t exe_sz = sizeof(exe_buf);
  if (_NSGetExecutablePath(exe_buf, &exe_sz) == 0) {
    char real_buf[PATH_MAX];
    const char *resolved = realpath(exe_buf, real_buf) ? real_buf : exe_buf;
    std::string d = parent_dir_of(resolved);
    if (!d.empty()) candidates.push_back(d);
  }

  for (const auto &dir : candidates) {
    if (dir_has_icudt(dir)) {
      g_icu_data_dir = dir;
      // 仅设置 OpenHarmony libhmicuuc 内部数据目录，禁止 setenv("ICU_DATA", ...)，
      // 避免污染 macOS 系统 libicucore.A.dylib / WebKit.framework 子进程！
      u_setDataDirectory_72(g_icu_data_dir.c_str());
      fprintf(stderr, "[hapsim-bridge] initialized ICU data dir: %s\n", g_icu_data_dir.c_str());
      return;
    }
  }
  fprintf(stderr, "[hapsim-bridge][WARN] icudt72l.dat not found in runtime search dirs\n");
}

static void *parent_exit_watchdog_thread(void *arg) {
  pid_t init_ppid = static_cast<pid_t>(reinterpret_cast<intptr_t>(arg));
  if (init_ppid <= 1) return nullptr;
  int kq = kqueue();
  if (kq >= 0) {
    struct kevent kev;
    EV_SET(&kev, static_cast<uintptr_t>(init_ppid), EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, nullptr);
    if (kevent(kq, &kev, 1, nullptr, 0, nullptr) == 0) {
      struct kevent out;
      if (kevent(kq, nullptr, 0, &out, 1, nullptr) > 0) {
        fprintf(stderr, "[hapsim-bridge] parent pid=%d exited; terminating previewer to prevent orphan\n",
                static_cast<int>(init_ppid));
        _exit(0);
      }
    }
    close(kq);
  }
  while (getppid() == init_ppid) {
    usleep(500000);
  }
  fprintf(stderr, "[hapsim-bridge] parent pid=%d gone (now %d); terminating previewer\n",
          static_cast<int>(init_ppid), static_cast<int>(getppid()));
  _exit(0);
}

static void start_parent_exit_watchdog(void) {
  const char *no_wd = getenv("HAPSIM_NO_PARENT_WATCHDOG");
  if (no_wd && strcmp(no_wd, "1") == 0) return;
  pid_t ppid = getppid();
  const char *env_ppid = getenv("HAPSIM_PARENT_PID");
  if (env_ppid && env_ppid[0]) {
    long parsed = strtol(env_ppid, nullptr, 10);
    if (parsed > 1) ppid = static_cast<pid_t>(parsed);
  }
  if (ppid <= 1) return;
  pthread_t tid;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  pthread_create(&tid, &attr, parent_exit_watchdog_thread,
                 reinterpret_cast<void *>(static_cast<intptr_t>(ppid)));
  pthread_attr_destroy(&attr);
}

// ============================================================================
// 7. 构造器
// ============================================================================
__attribute__((constructor)) static void hapsim_bridge_ctor(void) {
  const char *v = getenv("HAPSIM_BRIDGE_LOG");
  if (v && v[0] && strcmp(v, "0") != 0) g_verbose = 1;

  // 防止宿主异常退出时 Previewer 子进程变孤儿占 100% CPU 或死持 MMKV 文件锁
  start_parent_exit_watchdog();

  // 在任何 JS/ArkUI/Typography 对象初始化前配置 ICU 72 数据目录
  init_icu_data_directory();

  // 注册内置宿主模块 hapsim_loader / hapsim_net / hapsim_storage / hapsim_video / hapsim_webview / hapsim_image / hapsim_crypto / hapsim_concurrency
  register_builtin_hapsim_loader();
  hapsim_register_net_and_storage_modules();
  hapsim_register_video_module();
  hapsim_register_webview_module();
  hapsim_register_media_crypto_modules();
  hapsim_register_concurrency_module();

  // 若配置了 HAPSIM_APP_LIB_DIRS，则在加载期提前初始化 ELF 桥接与 NAPI 绑定
  const char *dirs = getenv("HAPSIM_APP_LIB_DIRS");
  if (dirs && dirs[0]) {
    ensure_elf_bridge();
  }
}
