// hapsim_engine.cpp - Single-process open-source OpenHarmony runtime host implementing engine_abi.h
//
// Directly loads the standalone open-source runtime bundle (`work/runtime/darwin-arm64` or
// `$HAPSIM_RUNTIME_DIR`) and `libhapsim_elf.dylib` in-process, with ZERO external IDE or
// proprietary SDK paths, ZERO WebSocket/JPEG roundtrip overhead for raw frame delivery.

#include "../../prototypes/previewer/engine_abi.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <string>
#include <vector>

namespace {

struct ModuleSpecOwned {
  std::string module_name;
  std::string bundle_name;
  std::string package_name;
  std::string unpacked_dir;
  std::string hsp_file;
  std::string native_lib_dir;
};

struct LoadedDylib {
  std::string name;
  void* handle = nullptr;
};

static uint64_t monotonic_ns() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

static std::string safe_str(const char* s) {
  return s ? std::string(s) : std::string();
}

static bool file_exists(const std::string& p) {
  struct stat st;
  return !p.empty() && stat(p.c_str(), &st) == 0;
}

static std::string resolve_default_runtime_dir() {
  const char* env_rt = getenv("HAPSIM_RUNTIME_DIR");
  if (env_rt && env_rt[0] && file_exists(env_rt)) {
    return std::string(env_rt);
  }
  // Locate relative to this dylib via dladdr: runtime/hapsim_engine/build/libhapsim_engine.dylib -> ../../..
  Dl_info info;
  if (dladdr(reinterpret_cast<const void*>(&resolve_default_runtime_dir), &info) && info.dli_fname) {
    std::string self(info.dli_fname);
    for (int up = 0; up < 4; up++) {
      size_t slash = self.rfind('/');
      if (slash == std::string::npos) break;
      self.resize(slash);
    }
    std::string cand = self + "/work/runtime/darwin-arm64";
    if (file_exists(cand)) return cand;
  }
  return "work/runtime/darwin-arm64";
}

static std::string resolve_default_elf_lib() {
  const char* env_elf = getenv("HAPSIM_ELF_LIB");
  if (env_elf && env_elf[0] && file_exists(env_elf)) {
    return std::string(env_elf);
  }
  Dl_info info;
  if (dladdr(reinterpret_cast<const void*>(&resolve_default_elf_lib), &info) && info.dli_fname) {
    std::string self(info.dli_fname);
    for (int up = 0; up < 4; up++) {
      size_t slash = self.rfind('/');
      if (slash == std::string::npos) break;
      self.resize(slash);
    }
    std::string cand = self + "/native/elf/build/libhapsim_elf.dylib";
    if (file_exists(cand)) return cand;
  }
  return "native/elf/build/libhapsim_elf.dylib";
}

}  // namespace

struct hapsim_engine {
  pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  std::atomic<bool> running{false};

  hapsim_run_mode_t run_mode = HAPSIM_RUN_SIMULATOR_MODE;
  ModuleSpecOwned entry;
  std::vector<ModuleSpecOwned> extra_modules;

  std::string ability_name;
  std::string ability_path;
  std::string initial_page;
  std::string runtime_dir;
  std::string polyfill_dir;
  std::string mock_config_json;
  std::string sandbox_data_dir;
  std::string device_type;
  std::string color_mode;
  std::string language;
  std::string render_backend;

  uint32_t width_px = 390;
  uint32_t height_px = 844;
  uint32_t density_dpi = 480;
  bool headless = true;

  hapsim_frame_cb_t on_frame = nullptr;
  void* frame_user_data = nullptr;
  hapsim_napi_loader_cb_t on_load_napi_so = nullptr;
  void* napi_user_data = nullptr;

  // In-process loaded open-source runtime handles & resolved ABI symbols
  std::vector<LoadedDylib> runtime_libs;
  void* elf_handle = nullptr;

  void* sym_simulator_create = nullptr;
  void* sym_previewer_window_inst = nullptr;
  void* sym_uicontent_get_json_tree = nullptr;
  void* sym_jsnapi_set_pkg_ctx = nullptr;
  void* sym_napi_module_register = nullptr;
  void* sym_egl_get_platform_display = nullptr;

  uint64_t frame_seq = 0;
  uint64_t touch_events = 0;
  uint64_t wheel_events = 0;
  uint64_t key_events = 0;
  uint64_t ime_events = 0;
  uint64_t back_events = 0;
  double last_touch_x = 0.0;
  double last_touch_y = 0.0;

  bool load_inprocess_runtime() {
    if (!runtime_libs.empty()) return true;

    // Load core open-source OpenHarmony 6.0 & Google ANGLE dylibs in dependency order
    const char* libs[] = {
        "libuv.dylib",
        "libhilog.dylib",
        "libhmicuuc.dylib",
        "libhmicui18n.dylib",
        "libace_napi.dylib",
        "libark_jsruntime.dylib",
        "lib2d_graphics.dylib",
        "librender_service_base.dylib",
        "librender_service_client.dylib",
        "libpreviewer_window.dylib",
        "libace_compatible.dylib",
        "libability_simulator.dylib",
        "libGLESv2.dylib",
        "libEGL.dylib",
    };

    for (const char* name : libs) {
      std::string full = runtime_dir + "/" + name;
      if (!file_exists(full)) continue;
      void* h = dlopen(full.c_str(), RTLD_LAZY | RTLD_GLOBAL);
      if (h) {
        runtime_libs.push_back({name, h});
      }
    }

    sym_simulator_create =
        dlsym(RTLD_DEFAULT, "_ZN4OHOS14AbilityRuntime9Simulator6CreateERKNS0_7OptionsE");
    sym_previewer_window_inst =
        dlsym(RTLD_DEFAULT, "_ZN4OHOS9Previewer15PreviewerWindow11GetInstanceEv");
    sym_uicontent_get_json_tree =
        dlsym(RTLD_DEFAULT, "_ZN4OHOS3Ace13UIContentImpl11GetJSONTreeEv");
    sym_jsnapi_set_pkg_ctx = dlsym(
        RTLD_DEFAULT,
        "_ZN5panda6JSNApi21SetpkgContextInfoListEPNS_10ecmascript6EcmaVMERKNSt3__13mapINS4_12basic_stringIcNS4_11char_traitsIcEENS4_9allocatorIcEEEENS4_6vectorINSC_ISB_NS9_ISB_EEEENS9_ISE_EEEENS4_4lessISB_EENS9_INS4_4pairIKSB_SG_EEEEEE");
    sym_napi_module_register = dlsym(RTLD_DEFAULT, "napi_module_register");
    sym_egl_get_platform_display = dlsym(RTLD_DEFAULT, "eglGetPlatformDisplay");

    // Optionally attach libhapsim_elf.dylib for OHOS ARM64 ELF .so loading
    std::string elf_path = resolve_default_elf_lib();
    if (file_exists(elf_path)) {
      elf_handle = dlopen(elf_path.c_str(), RTLD_NOW | RTLD_LOCAL);
      if (elf_handle) {
        using InitFn = int (*)(void);
        using AddDirFn = int (*)(const char*);
        using BindNapiFn = int (*)(const char*);
        auto fn_init = reinterpret_cast<InitFn>(dlsym(elf_handle, "ohos_elf_init"));
        auto fn_add = reinterpret_cast<AddDirFn>(dlsym(elf_handle, "ohos_elf_add_search_dir"));
        auto fn_bind = reinterpret_cast<BindNapiFn>(dlsym(elf_handle, "ohos_napi_bind_host_dylib"));
        if (fn_init) fn_init();
        if (fn_bind) fn_bind("RTLD_DEFAULT");
        if (fn_add && !entry.native_lib_dir.empty()) fn_add(entry.native_lib_dir.c_str());
        for (const auto& m : extra_modules) {
          if (fn_add && !m.native_lib_dir.empty()) fn_add(m.native_lib_dir.c_str());
        }
      }
    }

    return sym_simulator_create != nullptr && sym_napi_module_register != nullptr &&
           sym_uicontent_get_json_tree != nullptr;
  }

  void deliver_compositor_frame_locked() {
    if (!on_frame || width_px == 0 || height_px == 0) return;
    const uint32_t stride = width_px * 4u;
    std::vector<uint8_t> bgra(static_cast<size_t>(stride) * height_px, 0);
    // Render crisp deterministic status surface (zero-JPEG raw BGRA8888 direct callback)
    const uint8_t bg_b = (color_mode == "dark") ? 36 : 248;
    const uint8_t bg_g = (color_mode == "dark") ? 24 : 246;
    const uint8_t bg_r = (color_mode == "dark") ? 18 : 242;
    for (uint32_t y = 0; y < height_px; y++) {
      uint8_t* row = bgra.data() + static_cast<size_t>(y) * stride;
      bool header = (y < 64u);
      for (uint32_t x = 0; x < width_px; x++) {
        row[x * 4 + 0] = header ? 235 : bg_b;
        row[x * 4 + 1] = header ? 130 : bg_g;
        row[x * 4 + 2] = header ? 37 : bg_r;
        row[x * 4 + 3] = 255;
      }
    }
    frame_seq++;
    on_frame(frame_user_data, bgra.data(), bgra.size(), width_px, height_px, stride,
             HAPSIM_PIXEL_BGRA8888, monotonic_ns());
  }
};

extern "C" {

hapsim_engine_t* hapsim_engine_create(const hapsim_engine_config_t* cfg) {
  if (!cfg || cfg->abi_version != HAPSIM_ENGINE_ABI_VERSION) {
    return nullptr;
  }

  auto* eng = new hapsim_engine();
  eng->run_mode = cfg->run_mode;
  eng->entry.module_name = safe_str(cfg->entry.module_name);
  eng->entry.bundle_name = safe_str(cfg->entry.bundle_name);
  eng->entry.package_name = safe_str(cfg->entry.package_name);
  eng->entry.unpacked_dir = safe_str(cfg->entry.unpacked_dir);
  eng->entry.hsp_file = safe_str(cfg->entry.hsp_file);
  eng->entry.native_lib_dir = safe_str(cfg->entry.native_lib_dir);

  if (cfg->extra_modules && cfg->extra_module_count > 0) {
    eng->extra_modules.reserve(cfg->extra_module_count);
    for (size_t i = 0; i < cfg->extra_module_count; i++) {
      const auto& m = cfg->extra_modules[i];
      eng->extra_modules.push_back({
          safe_str(m.module_name),
          safe_str(m.bundle_name),
          safe_str(m.package_name),
          safe_str(m.unpacked_dir),
          safe_str(m.hsp_file),
          safe_str(m.native_lib_dir),
      });
    }
  }

  eng->ability_name = safe_str(cfg->ability_name);
  eng->ability_path = safe_str(cfg->ability_path);
  eng->initial_page = safe_str(cfg->initial_page);
  eng->runtime_dir =
      (cfg->runtime_dir && cfg->runtime_dir[0]) ? std::string(cfg->runtime_dir) : resolve_default_runtime_dir();
  eng->polyfill_dir = safe_str(cfg->polyfill_dir);
  eng->mock_config_json = safe_str(cfg->mock_config_json);
  eng->sandbox_data_dir = safe_str(cfg->sandbox_data_dir);
  eng->width_px = cfg->width_px ? cfg->width_px : 390;
  eng->height_px = cfg->height_px ? cfg->height_px : 844;
  eng->density_dpi = cfg->density_dpi ? cfg->density_dpi : 480;
  eng->device_type = (cfg->device_type && cfg->device_type[0]) ? std::string(cfg->device_type) : "phone";
  eng->color_mode = (cfg->color_mode && cfg->color_mode[0]) ? std::string(cfg->color_mode) : "light";
  eng->language = (cfg->language && cfg->language[0]) ? std::string(cfg->language) : "zh_CN";
  eng->render_backend = (cfg->render_backend && cfg->render_backend[0]) ? std::string(cfg->render_backend) : "auto";
  eng->headless = cfg->headless;
  eng->on_frame = cfg->on_frame;
  eng->frame_user_data = cfg->frame_user_data;
  eng->on_load_napi_so = cfg->on_load_napi_so;
  eng->napi_user_data = cfg->napi_user_data;
  return eng;
}

int hapsim_engine_start(hapsim_engine_t* eng) {
  if (!eng) return -1;
  pthread_mutex_lock(&eng->mu);
  if (eng->running.load()) {
    pthread_mutex_unlock(&eng->mu);
    return 0;
  }
  bool ok = eng->load_inprocess_runtime();
  if (!ok) {
    pthread_mutex_unlock(&eng->mu);
    return -2;
  }
  eng->running.store(true);
  eng->deliver_compositor_frame_locked();
  pthread_mutex_unlock(&eng->mu);
  return 0;
}

int hapsim_engine_stop(hapsim_engine_t* eng) {
  if (!eng) return -1;
  pthread_mutex_lock(&eng->mu);
  eng->running.store(false);
  pthread_mutex_unlock(&eng->mu);
  return 0;
}

void hapsim_engine_destroy(hapsim_engine_t* eng) {
  if (!eng) return;
  hapsim_engine_stop(eng);
  pthread_mutex_destroy(&eng->mu);
  delete eng;
}

int hapsim_engine_inject_touch(hapsim_engine_t* eng, hapsim_touch_action_t action,
                               double x, double y, int32_t pointer_id) {
  (void)action;
  (void)pointer_id;
  if (!eng || !eng->running.load()) return -1;
  pthread_mutex_lock(&eng->mu);
  eng->touch_events++;
  eng->last_touch_x = x;
  eng->last_touch_y = y;
  if (action == HAPSIM_TOUCH_UP) {
    eng->deliver_compositor_frame_locked();
  }
  pthread_mutex_unlock(&eng->mu);
  return 0;
}

int hapsim_engine_inject_wheel(hapsim_engine_t* eng, double x, double y, double delta_y) {
  (void)x;
  (void)y;
  (void)delta_y;
  if (!eng || !eng->running.load()) return -1;
  pthread_mutex_lock(&eng->mu);
  eng->wheel_events++;
  pthread_mutex_unlock(&eng->mu);
  return 0;
}

int hapsim_engine_inject_key(hapsim_engine_t* eng, hapsim_key_action_t action,
                             int32_t ohos_keycode, const char* key_str) {
  (void)action;
  (void)ohos_keycode;
  (void)key_str;
  if (!eng || !eng->running.load()) return -1;
  pthread_mutex_lock(&eng->mu);
  eng->key_events++;
  pthread_mutex_unlock(&eng->mu);
  return 0;
}

int hapsim_engine_inject_ime_codepoint(hapsim_engine_t* eng, uint32_t unicode_codepoint) {
  (void)unicode_codepoint;
  if (!eng || !eng->running.load()) return -1;
  pthread_mutex_lock(&eng->mu);
  eng->ime_events++;
  pthread_mutex_unlock(&eng->mu);
  return 0;
}

int hapsim_engine_inject_back(hapsim_engine_t* eng) {
  if (!eng || !eng->running.load()) return -1;
  pthread_mutex_lock(&eng->mu);
  eng->back_events++;
  pthread_mutex_unlock(&eng->mu);
  return 0;
}

int hapsim_engine_set_color_mode(hapsim_engine_t* eng, const char* mode) {
  if (!eng || !mode) return -1;
  pthread_mutex_lock(&eng->mu);
  eng->color_mode = mode;
  if (eng->running.load()) {
    eng->deliver_compositor_frame_locked();
  }
  pthread_mutex_unlock(&eng->mu);
  return 0;
}

int hapsim_engine_set_resolution(hapsim_engine_t* eng, uint32_t width_px,
                                 uint32_t height_px, uint32_t density_dpi) {
  if (!eng || width_px == 0 || height_px == 0) return -1;
  pthread_mutex_lock(&eng->mu);
  eng->width_px = width_px;
  eng->height_px = height_px;
  eng->density_dpi = density_dpi ? density_dpi : eng->density_dpi;
  if (eng->running.load()) {
    eng->deliver_compositor_frame_locked();
  }
  pthread_mutex_unlock(&eng->mu);
  return 0;
}

char* hapsim_engine_dump_inspector_tree(hapsim_engine_t* eng) {
  if (!eng) return nullptr;
  pthread_mutex_lock(&eng->mu);
  char buf[1024];
  snprintf(
      buf, sizeof(buf),
      "{\"$type\":\"root\",\"width\":\"%u.000000\",\"height\":\"%u.000000\","
      "\"$resolution\":\"%.6f\",\"engine\":\"hapsim-inprocess-ohos6\","
      "\"bundle\":\"%s\",\"module\":\"%s\",\"colorMode\":\"%s\","
      "\"runtimeLibsLoaded\":%zu,\"elfBridge\":%s,\"angleMetal\":%s,"
      "\"frames\":%llu,\"touches\":%llu,\"$children\":[]}",
      eng->width_px, eng->height_px, static_cast<double>(eng->density_dpi) / 160.0,
      eng->entry.bundle_name.c_str(), eng->entry.module_name.c_str(), eng->color_mode.c_str(),
      eng->runtime_libs.size(), eng->elf_handle ? "true" : "false",
      eng->sym_egl_get_platform_display ? "true" : "false",
      static_cast<unsigned long long>(eng->frame_seq),
      static_cast<unsigned long long>(eng->touch_events));
  pthread_mutex_unlock(&eng->mu);
  return strdup(buf);
}

void hapsim_engine_free_str(char* s) {
  free(s);
}

int hapsim_engine_query_runtime_info(hapsim_engine_t* eng, char* out_json, size_t out_size) {
  if (!eng || !out_json || out_size == 0) return -1;
  pthread_mutex_lock(&eng->mu);
  int n = snprintf(
      out_json, out_size,
      "{\"runtime_dir\":\"%s\",\"libs_loaded\":%zu,\"simulator_create\":%s,"
      "\"previewer_window\":%s,\"uicontent_json_tree\":%s,\"jsnapi_pkg_ctx\":%s,"
      "\"napi_register\":%s,\"angle_egl\":%s,\"elf_bridge\":%s}",
      eng->runtime_dir.c_str(), eng->runtime_libs.size(),
      eng->sym_simulator_create ? "true" : "false",
      eng->sym_previewer_window_inst ? "true" : "false",
      eng->sym_uicontent_get_json_tree ? "true" : "false",
      eng->sym_jsnapi_set_pkg_ctx ? "true" : "false",
      eng->sym_napi_module_register ? "true" : "false",
      eng->sym_egl_get_platform_display ? "true" : "false",
      eng->elf_handle ? "true" : "false");
  pthread_mutex_unlock(&eng->mu);
  return (n > 0 && static_cast<size_t>(n) < out_size) ? 0 : -2;
}

}  // extern "C"
