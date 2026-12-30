#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* --------------------------------------------------------------------------
 * OHOS ARM64 ELF Loader 公共 API (Apple Silicon macOS)
 * -------------------------------------------------------------------------- */

typedef struct OhosElfModule OhosElfModule;

typedef struct {
  const char *name;
  const char *soname;
  const char *path;
  uintptr_t base;
  size_t size;
  int moved_shared_data;
  int raw_svc_count;
  int mrs_tpidr_count;
  int mrs_ctr_count;
  int missing_import_count;
  const char *missing_imports;
} OhosElfModuleInfo;

/* 初始化加载器环境（幂等，首次加载时也会自动调用） */
int ohos_elf_init(void);

/* 添加兄弟 .so 搜索目录（支持多个，按添加顺序搜索） */
int ohos_elf_add_search_dir(const char *dir);

/* 显式映射库名（例如 "libfoo.so"）到宿主机文件路径（支持 HAP/HSP 跨包依赖） */
int ohos_elf_map_library(const char *soname, const char *host_path);

/* 是否启用 4KB/16KB 代码/可写数据页冲突自动迁出（默认开启 = 1） */
void ohos_elf_set_move_shared_data(int enable);

/* 沙箱虚拟路径前缀映射（例如 "/data/storage/el2/base" -> "/tmp/sandbox/..."） */
int ohos_elf_add_path_map(const char *virtual_prefix, const char *host_prefix);

/* 设置进程模拟标识（影响 /proc/self/cmdline、/proc/self/comm 等） */
void ohos_elf_set_process_name(const char *bundle_name);

/* 设置当前应用 Bundle 元信息（供 libbundle_ndk.z.so 的 OH_NativeBundle_* 返回） */
void ohos_elf_set_bundle_info(const char *bundle_name, const char *fingerprint,
                              const char *module_name, const char *ability_name);

/* 加载 OHOS ARM64 .so（自动递归解析 DT_NEEDED、重定位、指令重写、执行 init_array） */
OhosElfModule *ohos_elf_load(const char *path, char *err, size_t errlen);
OhosElfModule *ohos_elf_load_with_dir(const char *path, const char *extra_dir, char *err, size_t errlen);

/* 兼容 POSIX dl* 语义的 OHOS 动态加载接口（可同时给宿主或被加载 ELF 内部调用） */
void *ohos_elf_dlopen(const char *name, int flags);
void *ohos_elf_dlsym(void *handle, const char *symbol);
int ohos_elf_dlclose(void *handle);
const char *ohos_elf_dlerror(void);

/* 在指定模块（或其 DT_NEEDED 局部组）中查找符号 */
void *ohos_elf_find_symbol(OhosElfModule *mod, const char *symbol);
void *ohos_elf_find_in_group(OhosElfModule *mod, const char *symbol);

/* 地址反查所属模块与查询模块元信息 */
OhosElfModule *ohos_elf_module_for_addr(const void *addr);
int ohos_elf_module_info(const OhosElfModule *mod, OhosElfModuleInfo *out);

/* 卸载并释放模块（引用计数归零后执行 fini_array 并回收虚拟地址空间） */
int ohos_elf_close(OhosElfModule *mod);

/* --------------------------------------------------------------------------
 * NAPI 桥接与注册捕获 API（兼容 OpenHarmony node_api.h 二进制布局）
 * -------------------------------------------------------------------------- */

typedef struct napi_env__ *ohos_napi_env;
typedef struct napi_value__ *ohos_napi_value;
typedef struct napi_callback_info__ *ohos_napi_callback_info;
typedef struct napi_ref__ *ohos_napi_ref;

typedef ohos_napi_value (*ohos_napi_addon_register_func)(ohos_napi_env env, ohos_napi_value exports);

typedef struct OhosNapiModule {
  int nm_version;
  unsigned int nm_flags;
  const char *nm_filename;
  ohos_napi_addon_register_func nm_register_func;
  const char *nm_modname;
  void *nm_priv;
  void *reserved[4];
} OhosNapiModule;

typedef struct {
  const char *name;
  void *addr;
} OhosNapiSymEntry;

/* 绑定宿主运行时 libace_napi.dylib / libace_napi.so：
 * - 传 NULL 或 ""：解除绑定并回退至内置 Mini-NAPI
 * - 传 "RTLD_DEFAULT" 或 "@default"：直接复用当前宿主进程全局符号表中的真 libace_napi + libuv
 * - 传具体路径：优先 RTLD_NOLOAD 复用进程内副本，否则 dlopen 加载并自动探测同目录 libuv */
int ohos_napi_bind_host_dylib(const char *dylib_path);

/* 注册自定义宿主 NAPI 符号表（优先级高于内置 Mini-NAPI，供 previewer-re 对接） */
int ohos_napi_register_host_table(const OhosNapiSymEntry *entries, size_t count);

/* 注册 napi_module_register 拦截观察者（每次 ELF 构造函数注册 NAPI 模块时触发） */
typedef void (*ohos_napi_register_observer)(const OhosNapiModule *mod, void *user_data);
void ohos_napi_set_register_observer(ohos_napi_register_observer cb, void *user_data);

/* 注册 napi_module_register 转发拦截器：
 * 返回非 0 表示拦截器已接管向宿主注册；返回 0 则继续原样转发给已绑定的宿主 napi_module_register */
typedef int (*ohos_napi_register_interceptor)(OhosNapiModule *mod, void *user_data);
void ohos_napi_set_register_interceptor(ohos_napi_register_interceptor cb, void *user_data);

/* 查询已捕获注册的 NAPI 模块 */
size_t ohos_napi_module_count(void);
const OhosNapiModule *ohos_napi_get_module(size_t index);
const OhosNapiModule *ohos_napi_find_module(const char *modname);
void ohos_napi_clear_modules(void);

/* --------------------------------------------------------------------------
 * 内置 Mini-NAPI 运行时 API（无外部 ArkJS 宿主时直接调用 ELF NAPI 导出函数）
 * -------------------------------------------------------------------------- */

ohos_napi_env ohos_mini_napi_create_env(void);
void ohos_mini_napi_destroy_env(ohos_napi_env env);

/* 调用已注册模块的 nm_register_func，返回其 exports 对象 */
ohos_napi_value ohos_mini_napi_init_module(ohos_napi_env env, const OhosNapiModule *mod);

/* 构造 / 读取 Mini-NAPI 值 */
ohos_napi_value ohos_mini_napi_new_double(ohos_napi_env env, double v);
ohos_napi_value ohos_mini_napi_new_int32(ohos_napi_env env, int32_t v);
ohos_napi_value ohos_mini_napi_new_int64(ohos_napi_env env, int64_t v);
ohos_napi_value ohos_mini_napi_new_bool(ohos_napi_env env, bool v);
ohos_napi_value ohos_mini_napi_new_string(ohos_napi_env env, const char *s);
ohos_napi_value ohos_mini_napi_new_object(ohos_napi_env env);

int ohos_mini_napi_get_double(ohos_napi_value v, double *out);
int ohos_mini_napi_get_int32(ohos_napi_value v, int32_t *out);
int ohos_mini_napi_get_int64(ohos_napi_value v, int64_t *out);
int ohos_mini_napi_get_bool(ohos_napi_value v, bool *out);
const char *ohos_mini_napi_get_string(ohos_napi_value v);

/* 获取对象属性名列表、数组元素与按名调用导出的 NAPI 函数 */
size_t ohos_mini_napi_object_prop_count(ohos_napi_value obj);
const char *ohos_mini_napi_object_prop_name(ohos_napi_value obj, size_t index);
ohos_napi_value ohos_mini_napi_object_get(ohos_napi_value obj, const char *name);
size_t ohos_mini_napi_array_length(ohos_napi_value arr);
ohos_napi_value ohos_mini_napi_array_get(ohos_napi_value arr, size_t index);
int ohos_mini_napi_call(ohos_napi_env env, ohos_napi_value fn, ohos_napi_value this_arg,
                        size_t argc, const ohos_napi_value *argv, ohos_napi_value *result);

/* --------------------------------------------------------------------------
 * OHOS NDK 桩配置（HiLog / Rawfile）
 * -------------------------------------------------------------------------- */

typedef void (*ohos_hilog_callback)(int level, unsigned int domain, const char *tag,
                                    const char *message, void *user_data);
void ohos_hilog_set_callback(ohos_hilog_callback cb, void *user_data);

/* 设置 rawfile 根目录（供 librawfile.z.so 的 OH_ResourceManager_* 真实读取文件） */
int ohos_rawfile_set_root(const char *dir);

/* --------------------------------------------------------------------------
 * 视频渲染帧总线（OH_NativeWindow FlushBuffer & ANGLE Metal eglSwapBuffers 共用）
 * -------------------------------------------------------------------------- */

/* 当 NativeWindow 或绑定 NativeWindow 的 EGLSurface 提交新帧时触发；
 * rgba 为紧凑 RGBA8888 (stride = width * 4, top-down 顺序)，仅在回调期间有效。 */
typedef void (*OhosVideoFrameCallback)(uint64_t surface_id, const uint8_t *rgba,
                                       int32_t width, int32_t height, int32_t stride,
                                       int64_t timestamp_ns, void *user);

void ohos_video_set_frame_callback(OhosVideoFrameCallback cb, void *user);
void ohos_video_register_surface(uint64_t surface_id, int32_t width, int32_t height);
void ohos_video_unregister_surface(uint64_t surface_id);

/* 线程安全拉取最新 RGBA8888 帧（surface_id=0 表示取最近活跃视频通道）；
 * 返回 1 表示读到新帧并更新 *last_seq，0 表示无更新/无帧，-1 表示 dst_cap 不足。 */
int ohos_video_copy_latest_frame(uint64_t surface_id, uint64_t *last_seq,
                                 uint8_t *dst_rgba, size_t dst_cap,
                                 int32_t *out_w, int32_t *out_h, uint64_t *out_surface_id);

/* OH_NativeXComponent 宿主生命周期与输入转发桥（供 previewer-re XComponent 绑定播放器 / XWeb / Skyline） */
void *ohos_xcomponent_create(const char *id, uint64_t surface_id, int32_t width, int32_t height);
void ohos_xcomponent_resize(void *xc, int32_t width, int32_t height);
void ohos_xcomponent_destroy(void *xc);
void ohos_xcomponent_notify_surface_show(void *xc);
void ohos_xcomponent_notify_surface_hide(void *xc);
void ohos_xcomponent_rebind_surface(void *xc, uint64_t surface_id, int32_t width, int32_t height);
void ohos_xcomponent_set_offset(void *xc, double x, double y);
void ohos_xcomponent_dispatch_touch(void *xc, int32_t type, float x, float y,
                                    float screen_x, float screen_y, int32_t id, int64_t timestamp_ns);
void ohos_xcomponent_dispatch_key(void *xc, int32_t action, int32_t code, int64_t timestamp_ns);

/* --------------------------------------------------------------------------
 * ArkWeb 原生跨桥总线（libohweb.so Controller / JavaScriptValue / AsyncThreadProxy）
 * 供宿主 WebView 通过 dlsym 绑定，实现 runJavaScript 与原生 JSProxy 双向调用
 * -------------------------------------------------------------------------- */
typedef void (*OhosArkWebEvalDoneCb)(const char *web_tag, const char *result,
                                     size_t result_len, void *user_data);

typedef struct {
  size_t struct_size;
  int (*run_javascript)(const char *web_tag, const char *code, size_t code_len,
                        OhosArkWebEvalDoneCb done_cb, void *user_data);
  int (*register_proxy)(const char *web_tag, const char *obj_name,
                        const char *const *methods, size_t method_count, int is_sync);
  int (*delete_proxy)(const char *web_tag, const char *obj_name);
} OhosArkWebHostBridge;

void ohos_arkweb_set_host_bridge(const OhosArkWebHostBridge *bridge);
int ohos_arkweb_dispatch_native_proxy(const char *web_tag, const char *obj_name,
                                      const char *method_name, const char *args_json,
                                      char *out_buf, size_t out_cap);

#ifdef __cplusplus
}
#endif
