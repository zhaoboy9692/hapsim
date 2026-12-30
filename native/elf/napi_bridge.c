#include "ohos_internal.h"

extern void ohos_ffrt_set_host_mode(int enabled);
extern void ohos_ffrt_bind_ui_loop_from_napi(void *env);

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <netinet/in.h>
#endif

/* --------------------------------------------------------------------------
 * OpenHarmony NAPI 二进制兼容类型定义（与 sysroot js_native_api_types.h 一致）
 * -------------------------------------------------------------------------- */
typedef enum {
  NAPI_OK = 0,
  NAPI_INVALID_ARG = 1,
  NAPI_OBJECT_EXPECTED = 2,
  NAPI_STRING_EXPECTED = 3,
  NAPI_NAME_EXPECTED = 4,
  NAPI_FUNCTION_EXPECTED = 5,
  NAPI_NUMBER_EXPECTED = 6,
  NAPI_BOOLEAN_EXPECTED = 7,
  NAPI_ARRAY_EXPECTED = 8,
  NAPI_GENERIC_FAILURE = 9,
  NAPI_PENDING_EXCEPTION = 10,
} NapiStatus;

typedef enum {
  NAPI_T_UNDEFINED = 0,
  NAPI_T_NULL = 1,
  NAPI_T_BOOLEAN = 2,
  NAPI_T_NUMBER = 3,
  NAPI_T_STRING = 4,
  NAPI_T_SYMBOL = 5,
  NAPI_T_OBJECT = 6,
  NAPI_T_FUNCTION = 7,
  NAPI_T_EXTERNAL = 8,
  NAPI_T_BIGINT = 9,
} NapiValueType;

typedef ohos_napi_value (*NapiCallback)(ohos_napi_env env, ohos_napi_callback_info info);
typedef void (*NapiFinalize)(ohos_napi_env env, void *finalize_data, void *finalize_hint);

typedef struct {
  const char *utf8name;
  ohos_napi_value name;
  NapiCallback method;
  NapiCallback getter;
  NapiCallback setter;
  ohos_napi_value value;
  uint32_t attributes;
  void *data;
} NapiPropertyDescriptor;

typedef struct {
  const char *error_message;
  void *engine_reserved;
  uint32_t engine_error_code;
  NapiStatus error_code;
} NapiExtendedErrorInfo;

/* --------------------------------------------------------------------------
 * 1. NAPI 注册捕获与宿主 libace_napi.dylib / 自定义表桥接
 * -------------------------------------------------------------------------- */
#define MAX_NAPI_MODULES 128
#define MAX_HOST_TABLE 512

static OhosNapiModule g_napi_mods[MAX_NAPI_MODULES];
static size_t g_napi_mod_count = 0;
static pthread_mutex_t g_napi_mu = PTHREAD_MUTEX_INITIALIZER;

static ohos_napi_register_observer g_reg_observer = NULL;
static void *g_reg_observer_user = NULL;

static ohos_napi_register_interceptor g_reg_interceptor = NULL;
static void *g_reg_interceptor_user = NULL;

static void *g_host_napi_dylib = NULL;
static int g_host_napi_is_default = 0;
static void *g_host_uv_dylib = NULL;
static void (*g_host_napi_module_register)(OhosNapiModule *) = NULL;

static OhosNapiSymEntry g_custom_table[MAX_HOST_TABLE];
static size_t g_custom_table_count = 0;

int ohos_napi_bind_host_dylib(const char *dylib_path) {
  pthread_mutex_lock(&g_napi_mu);
  if (g_host_napi_dylib && !g_host_napi_is_default) {
    dlclose(g_host_napi_dylib);
  }
  if (g_host_uv_dylib) {
    dlclose(g_host_uv_dylib);
  }
  g_host_napi_dylib = NULL;
  g_host_napi_is_default = 0;
  g_host_uv_dylib = NULL;
  g_host_napi_module_register = NULL;
  ohos_ffrt_set_host_mode(0);

  if (!dylib_path || !dylib_path[0]) {
    pthread_mutex_unlock(&g_napi_mu);
    return 0;
  }

  /* "RTLD_DEFAULT" / "@default" 模式：直接复用宿主进程全局符号空间（如 Previewer_adhoc 内已加载的 libace_napi + libuv） */
  if (!strcmp(dylib_path, "RTLD_DEFAULT") || !strcmp(dylib_path, "@default")) {
    void (*reg)(OhosNapiModule *) = (void (*)(OhosNapiModule *))dlsym(RTLD_DEFAULT, "napi_module_register");
    if (!reg) {
      pthread_mutex_unlock(&g_napi_mu);
      return -1;
    }
    g_host_napi_dylib = RTLD_DEFAULT;
    g_host_napi_is_default = 1;
    g_host_napi_module_register = reg;
    ohos_ffrt_set_host_mode(1);
    pthread_mutex_unlock(&g_napi_mu);
    return 0;
  }

  /* 具体路径模式：优先 RTLD_NOLOAD 复用进程内副本，避免二次加载静态单实例冲突 */
  void *h = dlopen(dylib_path, RTLD_LAZY | RTLD_NOLOAD);
  if (!h) h = dlopen(dylib_path, RTLD_LAZY | RTLD_LOCAL);
  if (!h) {
    pthread_mutex_unlock(&g_napi_mu);
    return -1;
  }
  g_host_napi_dylib = h;
  g_host_napi_module_register = (void (*)(OhosNapiModule *))dlsym(h, "napi_module_register");
  ohos_ffrt_set_host_mode(1);

  /* 同目录自动探测 libuv.dylib / libuv.so */
  const char *slash = strrchr(dylib_path, '/');
  if (slash) {
    char uv_path[1200];
#ifdef __APPLE__
    snprintf(uv_path, sizeof uv_path, "%.*s/libuv.dylib", (int)(slash - dylib_path), dylib_path);
#else
    snprintf(uv_path, sizeof uv_path, "%.*s/libuv.so", (int)(slash - dylib_path), dylib_path);
#endif
    void *uh = dlopen(uv_path, RTLD_LAZY | RTLD_NOLOAD);
    if (!uh) uh = dlopen(uv_path, RTLD_LAZY | RTLD_LOCAL);
    g_host_uv_dylib = uh;
  }

  pthread_mutex_unlock(&g_napi_mu);
  return 0;
}

int ohos_napi_register_host_table(const OhosNapiSymEntry *entries, size_t count) {
  pthread_mutex_lock(&g_napi_mu);
  if (!entries || count == 0) {
    g_custom_table_count = 0;
    pthread_mutex_unlock(&g_napi_mu);
    return 0;
  }
  if (count > MAX_HOST_TABLE) count = MAX_HOST_TABLE;
  memcpy(g_custom_table, entries, count * sizeof(OhosNapiSymEntry));
  g_custom_table_count = count;
  pthread_mutex_unlock(&g_napi_mu);
  return 0;
}

void ohos_napi_set_register_observer(ohos_napi_register_observer cb, void *user_data) {
  pthread_mutex_lock(&g_napi_mu);
  g_reg_observer = cb;
  g_reg_observer_user = user_data;
  pthread_mutex_unlock(&g_napi_mu);
}

void ohos_napi_set_register_interceptor(ohos_napi_register_interceptor cb, void *user_data) {
  pthread_mutex_lock(&g_napi_mu);
  g_reg_interceptor = cb;
  g_reg_interceptor_user = user_data;
  pthread_mutex_unlock(&g_napi_mu);
}

size_t ohos_napi_module_count(void) {
  pthread_mutex_lock(&g_napi_mu);
  size_t c = g_napi_mod_count;
  pthread_mutex_unlock(&g_napi_mu);
  return c;
}

const OhosNapiModule *ohos_napi_get_module(size_t index) {
  pthread_mutex_lock(&g_napi_mu);
  const OhosNapiModule *m = index < g_napi_mod_count ? &g_napi_mods[index] : NULL;
  pthread_mutex_unlock(&g_napi_mu);
  return m;
}

const OhosNapiModule *ohos_napi_find_module(const char *modname) {
  if (!modname) return NULL;
  pthread_mutex_lock(&g_napi_mu);
  const OhosNapiModule *found = NULL;
  for (size_t i = g_napi_mod_count; i-- > 0;) {
    if (g_napi_mods[i].nm_modname && !strcmp(g_napi_mods[i].nm_modname, modname)) {
      found = &g_napi_mods[i];
      break;
    }
  }
  pthread_mutex_unlock(&g_napi_mu);
  return found;
}

void ohos_napi_clear_modules(void) {
  pthread_mutex_lock(&g_napi_mu);
  g_napi_mod_count = 0;
  pthread_mutex_unlock(&g_napi_mu);
}

static void bridge_napi_module_register(OhosNapiModule *mod) {
  if (!mod) return;
  pthread_mutex_lock(&g_napi_mu);
  OhosNapiModule copy = *mod;
  if (g_napi_mod_count < MAX_NAPI_MODULES) {
    g_napi_mods[g_napi_mod_count++] = copy;
  }
  ohos_napi_register_observer obs = g_reg_observer;
  void *obs_user = g_reg_observer_user;
  ohos_napi_register_interceptor inter = g_reg_interceptor;
  void *inter_user = g_reg_interceptor_user;
  void (*host_reg)(OhosNapiModule *) = g_host_napi_module_register;
  pthread_mutex_unlock(&g_napi_mu);

  if (obs) obs(&copy, obs_user);
  int handled = inter ? inter(mod, inter_user) : 0;
  if (!handled && host_reg) host_reg(mod);
}

/* --------------------------------------------------------------------------
 * 2. 内置 Mini-NAPI 运行时（在无外部 ArkJS 宿主时直接驱动真实 NAPI 模块执行）
 * -------------------------------------------------------------------------- */
typedef struct MiniProp {
  char *name;
  ohos_napi_value value;
  struct MiniProp *next;
} MiniProp;

struct napi_value__ {
  NapiValueType type;
  bool bool_val;
  double num_val;
  int64_t i64_val;
  char *str_val;
  size_t str_len;
  /* function */
  NapiCallback fn_cb;
  void *fn_data;
  /* object / array / external / arraybuffer */
  MiniProp *props;
  ohos_napi_value *elems;
  size_t elem_count;
  size_t elem_cap;
  int is_array;
  void *ext_data;
  NapiFinalize ext_finalize;
  void *ext_hint;
  void *wrapped;
  void *ab_data;
  size_t ab_len;
  int ab_external;
  int is_arraybuffer;
  int is_typedarray;
  int typedarray_type;
  size_t ta_byte_offset;
  size_t ta_length;
  struct napi_value__ *ta_buffer;
  int is_promise;
  int is_date;
  double date_val;
  uint64_t u64_val;
  /* 统一挂到 env 链表，销毁 env 时回收 */
  struct napi_value__ *env_next;
};

struct napi_ref__ {
  ohos_napi_value val;
  uint32_t refcount;
};

struct napi_callback_info__ {
  ohos_napi_value this_arg;
  size_t argc;
  const ohos_napi_value *argv;
  void *data;
};

struct napi_env__ {
  struct napi_value__ *all_vals;
  struct napi_value__ *v_undefined;
  struct napi_value__ *v_null;
  struct napi_value__ *v_true;
  struct napi_value__ *v_false;
  struct napi_value__ *v_global;
  struct napi_value__ *pending_exc;
  void *instance_data;
  NapiExtendedErrorInfo last_err;
};

static struct napi_value__ *mini_alloc_val(ohos_napi_env env, NapiValueType type) {
  struct napi_value__ *v = calloc(1, sizeof *v);
  if (!v) return NULL;
  v->type = type;
  if (env) {
    v->env_next = env->all_vals;
    env->all_vals = v;
  }
  return v;
}

ohos_napi_env ohos_mini_napi_create_env(void) {
  struct napi_env__ *e = calloc(1, sizeof *e);
  if (!e) return NULL;
  e->v_undefined = mini_alloc_val(e, NAPI_T_UNDEFINED);
  e->v_null = mini_alloc_val(e, NAPI_T_NULL);
  e->v_true = mini_alloc_val(e, NAPI_T_BOOLEAN);
  e->v_true->bool_val = true;
  e->v_false = mini_alloc_val(e, NAPI_T_BOOLEAN);
  e->v_false->bool_val = false;
  e->v_global = mini_alloc_val(e, NAPI_T_OBJECT);
  return e;
}

void ohos_mini_napi_destroy_env(ohos_napi_env env) {
  if (!env) return;
  struct napi_value__ *v = env->all_vals;
  while (v) {
    struct napi_value__ *nx = v->env_next;
    MiniProp *p = v->props;
    while (p) {
      MiniProp *pn = p->next;
      free(p->name);
      free(p);
      p = pn;
    }
    free(v->str_val);
    free(v->elems);
    if (v->is_arraybuffer && v->ab_data && !v->ab_external) free(v->ab_data);
    free(v);
    v = nx;
  }
  free(env);
}

/* OHOS NAPI ArkRuntime 独立环境创建/销毁（覆盖微信 libThumbPlayer.so 等原生扩展；宿主有实现时优先透传宿主） */
#define MAX_ARK_RUNTIME_ENVS 64
static ohos_napi_env g_ark_runtime_envs[MAX_ARK_RUNTIME_ENVS];
static pthread_mutex_t g_ark_rt_mu = PTHREAD_MUTEX_INITIALIZER;

static NapiStatus m_create_ark_runtime(ohos_napi_env *env_out) {
  if (!env_out) return NAPI_INVALID_ARG;
  ohos_napi_env e = ohos_mini_napi_create_env();
  if (!e) return NAPI_GENERIC_FAILURE;
  pthread_mutex_lock(&g_ark_rt_mu);
  for (int i = 0; i < MAX_ARK_RUNTIME_ENVS; i++) {
    if (!g_ark_runtime_envs[i]) {
      g_ark_runtime_envs[i] = e;
      break;
    }
  }
  pthread_mutex_unlock(&g_ark_rt_mu);
  *env_out = e;
  return NAPI_OK;
}

static NapiStatus m_destroy_ark_runtime(ohos_napi_env *env_ptr) {
  if (!env_ptr || !*env_ptr) return NAPI_OK;
  ohos_napi_env target = *env_ptr;
  int owned = 0;
  pthread_mutex_lock(&g_ark_rt_mu);
  for (int i = 0; i < MAX_ARK_RUNTIME_ENVS; i++) {
    if (g_ark_runtime_envs[i] == target) {
      g_ark_runtime_envs[i] = NULL;
      owned = 1;
      break;
    }
  }
  pthread_mutex_unlock(&g_ark_rt_mu);
  if (owned) ohos_mini_napi_destroy_env(target);
  *env_ptr = NULL;
  return NAPI_OK;
}

static void mini_obj_set(ohos_napi_value obj, const char *name, ohos_napi_value val) {
  if (!obj || !name) return;
  for (MiniProp *p = obj->props; p; p = p->next) {
    if (!strcmp(p->name, name)) {
      p->value = val;
      return;
    }
  }
  MiniProp *np = calloc(1, sizeof *np);
  np->name = strdup(name);
  np->value = val;
  np->next = obj->props;
  obj->props = np;
}

ohos_napi_value ohos_mini_napi_object_get(ohos_napi_value obj, const char *name) {
  if (!obj || !name) return NULL;
  for (MiniProp *p = obj->props; p; p = p->next) {
    if (!strcmp(p->name, name)) return p->value;
  }
  return NULL;
}

size_t ohos_mini_napi_object_prop_count(ohos_napi_value obj) {
  size_t c = 0;
  for (MiniProp *p = obj ? obj->props : NULL; p; p = p->next) c++;
  return c;
}

const char *ohos_mini_napi_object_prop_name(ohos_napi_value obj, size_t index) {
  size_t i = 0;
  for (MiniProp *p = obj ? obj->props : NULL; p; p = p->next, i++) {
    if (i == index) return p->name;
  }
  return NULL;
}

size_t ohos_mini_napi_array_length(ohos_napi_value arr) {
  return (arr && arr->is_array) ? arr->elem_count : 0;
}

ohos_napi_value ohos_mini_napi_array_get(ohos_napi_value arr, size_t index) {
  return (arr && arr->is_array && index < arr->elem_count) ? arr->elems[index] : NULL;
}

ohos_napi_value ohos_mini_napi_new_double(ohos_napi_env env, double v) {
  struct napi_value__ *r = mini_alloc_val(env, NAPI_T_NUMBER);
  r->num_val = v;
  r->i64_val = (int64_t)v;
  return r;
}
ohos_napi_value ohos_mini_napi_new_int32(ohos_napi_env env, int32_t v) {
  struct napi_value__ *r = mini_alloc_val(env, NAPI_T_NUMBER);
  r->num_val = (double)v;
  r->i64_val = v;
  return r;
}
ohos_napi_value ohos_mini_napi_new_int64(ohos_napi_env env, int64_t v) {
  struct napi_value__ *r = mini_alloc_val(env, NAPI_T_NUMBER);
  r->num_val = (double)v;
  r->i64_val = v;
  return r;
}
ohos_napi_value ohos_mini_napi_new_bool(ohos_napi_env env, bool v) {
  return v ? env->v_true : env->v_false;
}
ohos_napi_value ohos_mini_napi_new_string(ohos_napi_env env, const char *s) {
  struct napi_value__ *r = mini_alloc_val(env, NAPI_T_STRING);
  if (!s) s = "";
  r->str_len = strlen(s);
  r->str_val = strdup(s);
  return r;
}
ohos_napi_value ohos_mini_napi_new_object(ohos_napi_env env) {
  return mini_alloc_val(env, NAPI_T_OBJECT);
}

int ohos_mini_napi_get_double(ohos_napi_value v, double *out) {
  if (!v || !out || v->type != NAPI_T_NUMBER) return -1;
  *out = v->num_val;
  return 0;
}
int ohos_mini_napi_get_int32(ohos_napi_value v, int32_t *out) {
  if (!v || !out || v->type != NAPI_T_NUMBER) return -1;
  *out = (int32_t)v->num_val;
  return 0;
}
int ohos_mini_napi_get_int64(ohos_napi_value v, int64_t *out) {
  if (!v || !out || v->type != NAPI_T_NUMBER) return -1;
  *out = v->i64_val;
  return 0;
}
int ohos_mini_napi_get_bool(ohos_napi_value v, bool *out) {
  if (!v || !out || v->type != NAPI_T_BOOLEAN) return -1;
  *out = v->bool_val;
  return 0;
}
const char *ohos_mini_napi_get_string(ohos_napi_value v) {
  if (!v || v->type != NAPI_T_STRING) return NULL;
  return v->str_val ? v->str_val : "";
}

ohos_napi_value ohos_mini_napi_init_module(ohos_napi_env env, const OhosNapiModule *mod) {
  if (!env || !mod || !mod->nm_register_func) return NULL;
  ohos_napi_value exports = ohos_mini_napi_new_object(env);
  ohos_napi_value ret = mod->nm_register_func(env, exports);
  return ret ? ret : exports;
}

int ohos_mini_napi_call(ohos_napi_env env, ohos_napi_value fn, ohos_napi_value this_arg,
                        size_t argc, const ohos_napi_value *argv, ohos_napi_value *result) {
  if (!env || !fn || fn->type != NAPI_T_FUNCTION || !fn->fn_cb) return -1;
  struct napi_callback_info__ info = {
      .this_arg = this_arg ? this_arg : env->v_undefined,
      .argc = argc,
      .argv = argv,
      .data = fn->fn_data,
  };
  ohos_napi_value r = fn->fn_cb(env, &info);
  if (result) *result = r ? r : env->v_undefined;
  return 0;
}

/* --- Mini-NAPI 标准 C API 实现 --- */
static NapiStatus m_get_undefined(ohos_napi_env e, ohos_napi_value *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  *r = e->v_undefined;
  return NAPI_OK;
}
static NapiStatus m_get_null(ohos_napi_env e, ohos_napi_value *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  *r = e->v_null;
  return NAPI_OK;
}
static NapiStatus m_get_global(ohos_napi_env e, ohos_napi_value *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  *r = e->v_global;
  return NAPI_OK;
}
static NapiStatus m_get_boolean(ohos_napi_env e, bool v, ohos_napi_value *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  *r = v ? e->v_true : e->v_false;
  return NAPI_OK;
}
static NapiStatus m_typeof(ohos_napi_env e, ohos_napi_value v, NapiValueType *r) {
  (void)e;
  if (!r) return NAPI_INVALID_ARG;
  *r = v ? v->type : NAPI_T_UNDEFINED;
  return NAPI_OK;
}
static NapiStatus m_create_double(ohos_napi_env e, double v, ohos_napi_value *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  *r = ohos_mini_napi_new_double(e, v);
  return NAPI_OK;
}
static NapiStatus m_create_int32(ohos_napi_env e, int32_t v, ohos_napi_value *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  *r = ohos_mini_napi_new_int32(e, v);
  return NAPI_OK;
}
static NapiStatus m_create_uint32(ohos_napi_env e, uint32_t v, ohos_napi_value *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  *r = ohos_mini_napi_new_int64(e, (int64_t)v);
  return NAPI_OK;
}
static NapiStatus m_create_int64(ohos_napi_env e, int64_t v, ohos_napi_value *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  *r = ohos_mini_napi_new_int64(e, v);
  return NAPI_OK;
}
static NapiStatus m_create_bigint_int64(ohos_napi_env e, int64_t v, ohos_napi_value *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  struct napi_value__ *x = mini_alloc_val(e, NAPI_T_BIGINT);
  x->i64_val = v;
  x->num_val = (double)v;
  *r = x;
  return NAPI_OK;
}
static NapiStatus m_create_string_utf8(ohos_napi_env e, const char *s, size_t len, ohos_napi_value *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  struct napi_value__ *v = mini_alloc_val(e, NAPI_T_STRING);
  if (!s) s = "";
  size_t actual = (len == (size_t)-1) ? strlen(s) : len;
  v->str_val = malloc(actual + 1);
  memcpy(v->str_val, s, actual);
  v->str_val[actual] = '\0';
  v->str_len = actual;
  *r = v;
  return NAPI_OK;
}
static NapiStatus m_create_object(ohos_napi_env e, ohos_napi_value *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  *r = mini_alloc_val(e, NAPI_T_OBJECT);
  return NAPI_OK;
}
static NapiStatus m_create_array_with_length(ohos_napi_env e, size_t len, ohos_napi_value *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  struct napi_value__ *a = mini_alloc_val(e, NAPI_T_OBJECT);
  a->is_array = 1;
  a->elem_count = len;
  a->elem_cap = len > 4 ? len : 4;
  a->elems = calloc(a->elem_cap, sizeof(ohos_napi_value));
  for (size_t i = 0; i < len; i++) a->elems[i] = e->v_undefined;
  *r = a;
  return NAPI_OK;
}
static NapiStatus m_create_array(ohos_napi_env e, ohos_napi_value *r) {
  return m_create_array_with_length(e, 0, r);
}
static NapiStatus m_create_function(ohos_napi_env e, const char *name, size_t len,
                                    NapiCallback cb, void *data, ohos_napi_value *r) {
  (void)name; (void)len;
  if (!e || !cb || !r) return NAPI_INVALID_ARG;
  struct napi_value__ *fn = mini_alloc_val(e, NAPI_T_FUNCTION);
  fn->fn_cb = cb;
  fn->fn_data = data;
  *r = fn;
  return NAPI_OK;
}
static NapiStatus m_create_external(ohos_napi_env e, void *data, NapiFinalize cb, void *hint, ohos_napi_value *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  struct napi_value__ *x = mini_alloc_val(e, NAPI_T_EXTERNAL);
  x->ext_data = data;
  x->ext_finalize = cb;
  x->ext_hint = hint;
  *r = x;
  return NAPI_OK;
}
static NapiStatus m_create_arraybuffer(ohos_napi_env e, size_t len, void **data, ohos_napi_value *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  struct napi_value__ *ab = mini_alloc_val(e, NAPI_T_OBJECT);
  ab->is_arraybuffer = 1;
  ab->ab_len = len;
  ab->ab_data = calloc(1, len ? len : 1);
  if (data) *data = ab->ab_data;
  *r = ab;
  return NAPI_OK;
}
static NapiStatus m_create_error(ohos_napi_env e, ohos_napi_value code, ohos_napi_value msg, ohos_napi_value *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  ohos_napi_value o = mini_alloc_val(e, NAPI_T_OBJECT);
  if (code) mini_obj_set(o, "code", code);
  if (msg) mini_obj_set(o, "message", msg);
  *r = o;
  return NAPI_OK;
}

static NapiStatus m_get_value_double(ohos_napi_env e, ohos_napi_value v, double *r) {
  (void)e;
  if (!v || !r) return NAPI_INVALID_ARG;
  if (v->type != NAPI_T_NUMBER) return NAPI_NUMBER_EXPECTED;
  *r = v->num_val;
  return NAPI_OK;
}
static NapiStatus m_get_value_int32(ohos_napi_env e, ohos_napi_value v, int32_t *r) {
  (void)e;
  if (!v || !r) return NAPI_INVALID_ARG;
  if (v->type != NAPI_T_NUMBER) return NAPI_NUMBER_EXPECTED;
  *r = (int32_t)v->num_val;
  return NAPI_OK;
}
static NapiStatus m_get_value_uint32(ohos_napi_env e, ohos_napi_value v, uint32_t *r) {
  (void)e;
  if (!v || !r) return NAPI_INVALID_ARG;
  if (v->type != NAPI_T_NUMBER) return NAPI_NUMBER_EXPECTED;
  *r = (uint32_t)v->num_val;
  return NAPI_OK;
}
static NapiStatus m_get_value_int64(ohos_napi_env e, ohos_napi_value v, int64_t *r) {
  (void)e;
  if (!v || !r) return NAPI_INVALID_ARG;
  if (v->type != NAPI_T_NUMBER && v->type != NAPI_T_BIGINT) return NAPI_NUMBER_EXPECTED;
  *r = v->i64_val;
  return NAPI_OK;
}
static NapiStatus m_get_value_bool(ohos_napi_env e, ohos_napi_value v, bool *r) {
  (void)e;
  if (!v || !r) return NAPI_INVALID_ARG;
  if (v->type != NAPI_T_BOOLEAN) return NAPI_BOOLEAN_EXPECTED;
  *r = v->bool_val;
  return NAPI_OK;
}
static NapiStatus m_get_value_string_utf8(ohos_napi_env e, ohos_napi_value v, char *buf, size_t bufsize, size_t *res) {
  (void)e;
  if (!v || v->type != NAPI_T_STRING) return NAPI_STRING_EXPECTED;
  const char *s = v->str_val ? v->str_val : "";
  size_t len = v->str_len;
  if (!buf) {
    if (res) *res = len;
    return NAPI_OK;
  }
  size_t cp = (bufsize > 0) ? (len < bufsize - 1 ? len : bufsize - 1) : 0;
  if (cp) memcpy(buf, s, cp);
  if (bufsize > 0) buf[cp] = '\0';
  if (res) *res = cp;
  return NAPI_OK;
}
static NapiStatus m_get_value_external(ohos_napi_env e, ohos_napi_value v, void **r) {
  (void)e;
  if (!v || !r || v->type != NAPI_T_EXTERNAL) return NAPI_INVALID_ARG;
  *r = v->ext_data;
  return NAPI_OK;
}
static NapiStatus m_get_arraybuffer_info(ohos_napi_env e, ohos_napi_value v, void **data, size_t *len) {
  (void)e;
  if (!v || !v->is_arraybuffer) return NAPI_INVALID_ARG;
  if (data) *data = v->ab_data;
  if (len) *len = v->ab_len;
  return NAPI_OK;
}
static NapiStatus m_is_array(ohos_napi_env e, ohos_napi_value v, bool *r) {
  (void)e;
  if (!r) return NAPI_INVALID_ARG;
  *r = (v && v->is_array) != 0;
  return NAPI_OK;
}
static NapiStatus m_is_arraybuffer(ohos_napi_env e, ohos_napi_value v, bool *r) {
  (void)e;
  if (!r) return NAPI_INVALID_ARG;
  *r = (v && v->is_arraybuffer) != 0;
  return NAPI_OK;
}
static NapiStatus m_get_array_length(ohos_napi_env e, ohos_napi_value v, uint32_t *r) {
  (void)e;
  if (!v || !v->is_array || !r) return NAPI_ARRAY_EXPECTED;
  *r = (uint32_t)v->elem_count;
  return NAPI_OK;
}
static NapiStatus m_get_element(ohos_napi_env e, ohos_napi_value v, uint32_t idx, ohos_napi_value *r) {
  if (!e || !v || !r) return NAPI_INVALID_ARG;
  *r = (v->is_array && idx < v->elem_count && v->elems[idx]) ? v->elems[idx] : e->v_undefined;
  return NAPI_OK;
}
static NapiStatus m_set_element(ohos_napi_env e, ohos_napi_value v, uint32_t idx, ohos_napi_value val) {
  if (!e || !v || !v->is_array) return NAPI_ARRAY_EXPECTED;
  if (idx >= v->elem_cap) {
    size_t ncap = v->elem_cap ? v->elem_cap : 4;
    while (ncap <= idx) ncap *= 2;
    ohos_napi_value *grown = realloc(v->elems, ncap * sizeof(ohos_napi_value));
    if (!grown) return NAPI_GENERIC_FAILURE;
    for (size_t i = v->elem_cap; i < ncap; i++) grown[i] = e->v_undefined;
    v->elems = grown;
    v->elem_cap = ncap;
  }
  v->elems[idx] = val;
  if (idx + 1 > v->elem_count) v->elem_count = idx + 1;
  return NAPI_OK;
}

static NapiStatus m_get_cb_info(ohos_napi_env e, ohos_napi_callback_info info, size_t *argc,
                                ohos_napi_value *argv, ohos_napi_value *this_arg, void **data) {
  if (!e || !info) return NAPI_INVALID_ARG;
  if (argc) {
    size_t want = *argc;
    size_t have = info->argc;
    if (argv) {
      size_t n = want < have ? want : have;
      for (size_t i = 0; i < n; i++) argv[i] = info->argv[i];
      for (size_t i = n; i < want; i++) argv[i] = e->v_undefined;
    }
    *argc = have;
  }
  if (this_arg) *this_arg = info->this_arg ? info->this_arg : e->v_undefined;
  if (data) *data = info->data;
  return NAPI_OK;
}

static NapiStatus m_define_properties(ohos_napi_env e, ohos_napi_value obj, size_t count,
                                      const NapiPropertyDescriptor *props) {
  if (!e || !obj || (count && !props)) return NAPI_INVALID_ARG;
  for (size_t i = 0; i < count; i++) {
    const char *key = props[i].utf8name;
    if (!key && props[i].name && props[i].name->type == NAPI_T_STRING) key = props[i].name->str_val;
    if (!key) continue;
    if (props[i].method) {
      ohos_napi_value fn = NULL;
      m_create_function(e, key, (size_t)-1, props[i].method, props[i].data, &fn);
      mini_obj_set(obj, key, fn);
    } else if (props[i].value) {
      mini_obj_set(obj, key, props[i].value);
    } else {
      mini_obj_set(obj, key, e->v_undefined);
    }
  }
  return NAPI_OK;
}

static NapiStatus m_set_named_property(ohos_napi_env e, ohos_napi_value obj, const char *name, ohos_napi_value val) {
  (void)e;
  if (!obj || !name) return NAPI_INVALID_ARG;
  mini_obj_set(obj, name, val);
  return NAPI_OK;
}
static NapiStatus m_get_named_property(ohos_napi_env e, ohos_napi_value obj, const char *name, ohos_napi_value *r) {
  if (!e || !obj || !name || !r) return NAPI_INVALID_ARG;
  ohos_napi_value v = ohos_mini_napi_object_get(obj, name);
  *r = v ? v : e->v_undefined;
  return NAPI_OK;
}
static NapiStatus m_has_named_property(ohos_napi_env e, ohos_napi_value obj, const char *name, bool *r) {
  (void)e;
  if (!obj || !name || !r) return NAPI_INVALID_ARG;
  *r = ohos_mini_napi_object_get(obj, name) != NULL;
  return NAPI_OK;
}
static NapiStatus m_set_property(ohos_napi_env e, ohos_napi_value obj, ohos_napi_value key, ohos_napi_value val) {
  if (!key || key->type != NAPI_T_STRING) return NAPI_NAME_EXPECTED;
  return m_set_named_property(e, obj, key->str_val, val);
}
static NapiStatus m_get_property(ohos_napi_env e, ohos_napi_value obj, ohos_napi_value key, ohos_napi_value *r) {
  if (!key || key->type != NAPI_T_STRING) return NAPI_NAME_EXPECTED;
  return m_get_named_property(e, obj, key->str_val, r);
}
static NapiStatus m_call_function(ohos_napi_env e, ohos_napi_value recv, ohos_napi_value func,
                                  size_t argc, const ohos_napi_value *argv, ohos_napi_value *res) {
  return ohos_mini_napi_call(e, func, recv, argc, argv, res) == 0 ? NAPI_OK : NAPI_FUNCTION_EXPECTED;
}
size_t ohos_napi_dedup_class_descriptors(const void *in_props, size_t count, void *out_props);

static NapiStatus m_define_class(ohos_napi_env e, const char *name, size_t len, NapiCallback ctor, void *data,
                                 size_t prop_cnt, const NapiPropertyDescriptor *props, ohos_napi_value *res) {
  ohos_napi_value cls = NULL;
  m_create_function(e, name, len, ctor, data, &cls);
  if (prop_cnt && props) {
    if (prop_cnt > 1 && prop_cnt <= 4096) {
      NapiPropertyDescriptor *dedup = (NapiPropertyDescriptor *)malloc(prop_cnt * sizeof *dedup);
      if (dedup) {
        size_t n = ohos_napi_dedup_class_descriptors(props, prop_cnt, dedup);
        m_define_properties(e, cls, n, dedup);
        free(dedup);
      } else {
        m_define_properties(e, cls, prop_cnt, props);
      }
    } else {
      m_define_properties(e, cls, prop_cnt, props);
    }
  }
  if (res) *res = cls;
  return NAPI_OK;
}
static NapiStatus m_wrap(ohos_napi_env e, ohos_napi_value js_obj, void *native_obj, NapiFinalize fin,
                         void *hint, ohos_napi_ref *result) {
  (void)e;
  if (!js_obj) return NAPI_INVALID_ARG;
  js_obj->wrapped = native_obj;
  js_obj->ext_finalize = fin;
  js_obj->ext_hint = hint;
  if (result) {
    struct napi_ref__ *ref = calloc(1, sizeof *ref);
    ref->val = js_obj;
    ref->refcount = 1;
    *result = ref;
  }
  return NAPI_OK;
}
static NapiStatus m_unwrap(ohos_napi_env e, ohos_napi_value js_obj, void **result) {
  (void)e;
  if (!js_obj || !result) return NAPI_INVALID_ARG;
  *result = js_obj->wrapped;
  return NAPI_OK;
}
static NapiStatus m_remove_wrap(ohos_napi_env e, ohos_napi_value js_obj, void **result) {
  (void)e;
  if (!js_obj) return NAPI_INVALID_ARG;
  if (result) *result = js_obj->wrapped;
  js_obj->wrapped = NULL;
  return NAPI_OK;
}
static NapiStatus m_create_reference(ohos_napi_env e, ohos_napi_value v, uint32_t init_ref, ohos_napi_ref *res) {
  (void)e;
  if (!res) return NAPI_INVALID_ARG;
  struct napi_ref__ *r = calloc(1, sizeof *r);
  r->val = v;
  r->refcount = init_ref;
  *res = r;
  return NAPI_OK;
}
static NapiStatus m_delete_reference(ohos_napi_env e, ohos_napi_ref ref) {
  (void)e;
  free(ref);
  return NAPI_OK;
}
static NapiStatus m_get_reference_value(ohos_napi_env e, ohos_napi_ref ref, ohos_napi_value *res) {
  if (!e || !res) return NAPI_INVALID_ARG;
  *res = (ref && ref->val) ? ref->val : e->v_undefined;
  return NAPI_OK;
}
static NapiStatus m_ref_ref(ohos_napi_env e, ohos_napi_ref ref, uint32_t *res) {
  (void)e;
  if (!ref) return NAPI_INVALID_ARG;
  ref->refcount++;
  if (res) *res = ref->refcount;
  return NAPI_OK;
}
static NapiStatus m_ref_unref(ohos_napi_env e, ohos_napi_ref ref, uint32_t *res) {
  (void)e;
  if (!ref) return NAPI_INVALID_ARG;
  if (ref->refcount > 0) ref->refcount--;
  if (res) *res = ref->refcount;
  return NAPI_OK;
}
static NapiStatus m_scope_open(ohos_napi_env e, void **scope) { (void)e; if (scope) *scope = (void *)1; return NAPI_OK; }
static NapiStatus m_scope_close(ohos_napi_env e, void *scope) { (void)e; (void)scope; return NAPI_OK; }
static NapiStatus m_escape_handle(ohos_napi_env e, void *scope, ohos_napi_value v, ohos_napi_value *r) {
  (void)e; (void)scope;
  if (r) *r = v;
  return NAPI_OK;
}
static NapiStatus m_throw(ohos_napi_env e, ohos_napi_value err) {
  if (!e) return NAPI_INVALID_ARG;
  e->pending_exc = err;
  return NAPI_OK;
}
static NapiStatus m_throw_error(ohos_napi_env e, const char *code, const char *msg) {
  if (!e) return NAPI_INVALID_ARG;
  ohos_napi_value vc = code ? ohos_mini_napi_new_string(e, code) : NULL;
  ohos_napi_value vm = msg ? ohos_mini_napi_new_string(e, msg) : NULL;
  ohos_napi_value err = NULL;
  m_create_error(e, vc, vm, &err);
  e->pending_exc = err;
  return NAPI_OK;
}
static NapiStatus m_is_exception_pending(ohos_napi_env e, bool *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  *r = e->pending_exc != NULL;
  return NAPI_OK;
}
static NapiStatus m_get_and_clear_last_exception(ohos_napi_env e, ohos_napi_value *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  *r = e->pending_exc ? e->pending_exc : e->v_undefined;
  e->pending_exc = NULL;
  return NAPI_OK;
}
static NapiStatus m_get_last_error_info(ohos_napi_env e, const NapiExtendedErrorInfo **r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  *r = &e->last_err;
  return NAPI_OK;
}
static NapiStatus m_coerce_to_bool(ohos_napi_env e, ohos_napi_value v, ohos_napi_value *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  bool b = false;
  if (v) {
    if (v->type == NAPI_T_BOOLEAN) b = v->bool_val;
    else if (v->type == NAPI_T_NUMBER) b = (v->num_val != 0.0 && !isnan(v->num_val));
    else if (v->type == NAPI_T_STRING) b = (v->str_len > 0);
    else if (v->type == NAPI_T_OBJECT || v->type == NAPI_T_FUNCTION) b = true;
  }
  *r = b ? e->v_true : e->v_false;
  return NAPI_OK;
}
static NapiStatus m_strict_equals(ohos_napi_env e, ohos_napi_value a, ohos_napi_value b, bool *r) {
  (void)e;
  if (!r) return NAPI_INVALID_ARG;
  if (a == b) { *r = true; return NAPI_OK; }
  if (!a || !b || a->type != b->type) { *r = false; return NAPI_OK; }
  if (a->type == NAPI_T_NUMBER) *r = (a->num_val == b->num_val);
  else if (a->type == NAPI_T_STRING) *r = (a->str_len == b->str_len && !memcmp(a->str_val, b->str_val, a->str_len));
  else if (a->type == NAPI_T_BOOLEAN) *r = (a->bool_val == b->bool_val);
  else *r = false;
  return NAPI_OK;
}
static NapiStatus m_set_instance_data(ohos_napi_env e, void *data, NapiFinalize fin, void *hint) {
  (void)fin; (void)hint;
  if (!e) return NAPI_INVALID_ARG;
  e->instance_data = data;
  return NAPI_OK;
}
static NapiStatus m_get_instance_data(ohos_napi_env e, void **data) {
  if (!e || !data) return NAPI_INVALID_ARG;
  *data = e->instance_data;
  return NAPI_OK;
}

/* --- 扩展 Mini-NAPI（TypedArray / BigInt / Promise / TSFN / AsyncWork / Cleanup / OHOS 扩展） --- */
static size_t typedarray_elem_size(int ta_type) {
  switch (ta_type) {
    case 0: case 1: case 2: return 1;       /* int8 / uint8 / uint8_clamped */
    case 3: case 4: return 2;               /* int16 / uint16 */
    case 5: case 6: case 7: return 4;       /* int32 / uint32 / float32 */
    case 8: case 9: case 10: return 8;      /* float64 / bigint64 / biguint64 */
    default: return 1;
  }
}
static NapiStatus m_create_external_arraybuffer(ohos_napi_env e, void *ext_data, size_t len,
                                                NapiFinalize cb, void *hint, ohos_napi_value *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  struct napi_value__ *ab = mini_alloc_val(e, NAPI_T_OBJECT);
  ab->is_arraybuffer = 1;
  ab->ab_external = 1;
  ab->ab_data = ext_data;
  ab->ab_len = len;
  ab->ext_finalize = cb;
  ab->ext_hint = hint;
  *r = ab;
  return NAPI_OK;
}
static NapiStatus m_detach_arraybuffer(ohos_napi_env e, ohos_napi_value v) {
  (void)e;
  if (!v || !v->is_arraybuffer) return NAPI_INVALID_ARG;
  if (!v->ab_external) free(v->ab_data);
  v->ab_data = NULL;
  v->ab_len = 0;
  return NAPI_OK;
}
static NapiStatus m_is_detached_arraybuffer(ohos_napi_env e, ohos_napi_value v, bool *r) {
  (void)e;
  if (!r) return NAPI_INVALID_ARG;
  *r = (v && v->is_arraybuffer && v->ab_data == NULL);
  return NAPI_OK;
}
static NapiStatus m_create_typedarray(ohos_napi_env e, int type, size_t length,
                                      ohos_napi_value ab, size_t byte_offset, ohos_napi_value *r) {
  if (!e || !ab || !ab->is_arraybuffer || !r) return NAPI_INVALID_ARG;
  struct napi_value__ *ta = mini_alloc_val(e, NAPI_T_OBJECT);
  ta->is_typedarray = 1;
  ta->typedarray_type = type;
  ta->ta_length = length;
  ta->ta_byte_offset = byte_offset;
  ta->ta_buffer = ab;
  *r = ta;
  return NAPI_OK;
}
static NapiStatus m_is_typedarray(ohos_napi_env e, ohos_napi_value v, bool *r) {
  (void)e;
  if (!r) return NAPI_INVALID_ARG;
  *r = (v && v->is_typedarray) != 0;
  return NAPI_OK;
}
static NapiStatus m_get_typedarray_info(ohos_napi_env e, ohos_napi_value v, int *type, size_t *length,
                                        void **data, ohos_napi_value *ab, size_t *byte_offset) {
  (void)e;
  if (!v || !v->is_typedarray) return NAPI_INVALID_ARG;
  if (type) *type = v->typedarray_type;
  if (length) *length = v->ta_length;
  if (data) *data = (v->ta_buffer && v->ta_buffer->ab_data)
                        ? ((uint8_t *)v->ta_buffer->ab_data + v->ta_byte_offset)
                        : NULL;
  if (ab) *ab = v->ta_buffer;
  if (byte_offset) *byte_offset = v->ta_byte_offset;
  return NAPI_OK;
}
static NapiStatus m_create_buffer(ohos_napi_env e, size_t len, void **data, ohos_napi_value *r) {
  ohos_napi_value ab = NULL;
  NapiStatus st = m_create_arraybuffer(e, len, data, &ab);
  if (st != NAPI_OK) return st;
  return m_create_typedarray(e, 1 /* uint8 */, len, ab, 0, r);
}
static NapiStatus m_create_buffer_copy(ohos_napi_env e, size_t len, const void *src,
                                       void **result_data, ohos_napi_value *r) {
  void *dst = NULL;
  NapiStatus st = m_create_buffer(e, len, &dst, r);
  if (st == NAPI_OK && dst && src && len) memcpy(dst, src, len);
  if (result_data) *result_data = dst;
  return st;
}
static NapiStatus m_create_external_buffer(ohos_napi_env e, size_t len, void *data,
                                           NapiFinalize cb, void *hint, ohos_napi_value *r) {
  ohos_napi_value ab = NULL;
  NapiStatus st = m_create_external_arraybuffer(e, data, len, cb, hint, &ab);
  if (st != NAPI_OK) return st;
  return m_create_typedarray(e, 1, len, ab, 0, r);
}
static NapiStatus m_is_buffer(ohos_napi_env e, ohos_napi_value v, bool *r) {
  (void)e;
  if (!r) return NAPI_INVALID_ARG;
  *r = (v && (v->is_typedarray || v->is_arraybuffer)) != 0;
  return NAPI_OK;
}
static NapiStatus m_get_buffer_info(ohos_napi_env e, ohos_napi_value v, void **data, size_t *len) {
  (void)e;
  if (!v) return NAPI_INVALID_ARG;
  if (v->is_typedarray && v->ta_buffer) {
    if (data) *data = v->ta_buffer->ab_data ? ((uint8_t *)v->ta_buffer->ab_data + v->ta_byte_offset) : NULL;
    if (len) *len = v->ta_length * typedarray_elem_size(v->typedarray_type);
    return NAPI_OK;
  }
  if (v->is_arraybuffer) {
    if (data) *data = v->ab_data;
    if (len) *len = v->ab_len;
    return NAPI_OK;
  }
  return NAPI_INVALID_ARG;
}
static NapiStatus m_create_dataview(ohos_napi_env e, size_t len, ohos_napi_value ab,
                                    size_t offset, ohos_napi_value *r) {
  return m_create_typedarray(e, 1, len, ab, offset, r);
}
static NapiStatus m_is_dataview(ohos_napi_env e, ohos_napi_value v, bool *r) {
  return m_is_typedarray(e, v, r);
}
static NapiStatus m_get_dataview_info(ohos_napi_env e, ohos_napi_value v, size_t *len,
                                      void **data, ohos_napi_value *ab, size_t *offset) {
  return m_get_typedarray_info(e, v, NULL, len, data, ab, offset);
}
static NapiStatus m_create_bigint_uint64(ohos_napi_env e, uint64_t v, ohos_napi_value *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  struct napi_value__ *x = mini_alloc_val(e, NAPI_T_BIGINT);
  x->u64_val = v;
  x->i64_val = (int64_t)v;
  x->num_val = (double)v;
  *r = x;
  return NAPI_OK;
}
static NapiStatus m_get_value_bigint_int64(ohos_napi_env e, ohos_napi_value v, int64_t *r, bool *lossless) {
  (void)e;
  if (!v || !r || (v->type != NAPI_T_BIGINT && v->type != NAPI_T_NUMBER)) return NAPI_INVALID_ARG;
  *r = v->i64_val;
  if (lossless) *lossless = true;
  return NAPI_OK;
}
static NapiStatus m_get_value_bigint_uint64(ohos_napi_env e, ohos_napi_value v, uint64_t *r, bool *lossless) {
  (void)e;
  if (!v || !r || (v->type != NAPI_T_BIGINT && v->type != NAPI_T_NUMBER)) return NAPI_INVALID_ARG;
  *r = v->u64_val ? v->u64_val : (uint64_t)v->i64_val;
  if (lossless) *lossless = true;
  return NAPI_OK;
}
static NapiStatus m_create_bigint_words(ohos_napi_env e, int sign_bit, size_t wc,
                                        const uint64_t *words, ohos_napi_value *r) {
  uint64_t w0 = (wc > 0 && words) ? words[0] : 0;
  return sign_bit ? m_create_bigint_int64(e, -(int64_t)w0, r) : m_create_bigint_uint64(e, w0, r);
}
static NapiStatus m_get_value_bigint_words(ohos_napi_env e, ohos_napi_value v, int *sign_bit,
                                           size_t *wc, uint64_t *words) {
  (void)e;
  if (!v || !wc) return NAPI_INVALID_ARG;
  if (sign_bit) *sign_bit = (v->i64_val < 0) ? 1 : 0;
  if (words && *wc > 0) words[0] = v->u64_val ? v->u64_val : (uint64_t)(v->i64_val < 0 ? -v->i64_val : v->i64_val);
  *wc = 1;
  return NAPI_OK;
}

typedef struct MiniDeferred {
  ohos_napi_value promise;
  ohos_napi_value settled_val;
  int state; /* 0=pending, 1=resolved, 2=rejected */
} MiniDeferred;

static NapiStatus m_create_promise(ohos_napi_env e, void **deferred_out, ohos_napi_value *promise_out) {
  if (!e || !deferred_out || !promise_out) return NAPI_INVALID_ARG;
  struct napi_value__ *p = mini_alloc_val(e, NAPI_T_OBJECT);
  p->is_promise = 1;
  MiniDeferred *d = calloc(1, sizeof *d);
  d->promise = p;
  *deferred_out = d;
  *promise_out = p;
  return NAPI_OK;
}
static NapiStatus m_resolve_deferred(ohos_napi_env e, void *deferred, ohos_napi_value val) {
  (void)e;
  MiniDeferred *d = (MiniDeferred *)deferred;
  if (!d) return NAPI_INVALID_ARG;
  d->settled_val = val;
  d->state = 1;
  free(d);
  return NAPI_OK;
}
static NapiStatus m_reject_deferred(ohos_napi_env e, void *deferred, ohos_napi_value val) {
  (void)e;
  MiniDeferred *d = (MiniDeferred *)deferred;
  if (!d) return NAPI_INVALID_ARG;
  d->settled_val = val;
  d->state = 2;
  free(d);
  return NAPI_OK;
}
static NapiStatus m_is_promise(ohos_napi_env e, ohos_napi_value v, bool *r) {
  (void)e;
  if (!r) return NAPI_INVALID_ARG;
  *r = (v && v->is_promise) != 0;
  return NAPI_OK;
}

typedef void (*MiniTsfnCallJs)(ohos_napi_env env, ohos_napi_value js_cb, void *context, void *data);
typedef struct MiniTsfn {
  ohos_napi_env env;
  ohos_napi_value js_func;
  void *context;
  MiniTsfnCallJs call_js_cb;
  NapiFinalize finalize_cb;
  void *finalize_data;
  int refcount;
} MiniTsfn;

static NapiStatus m_create_tsfn(ohos_napi_env e, ohos_napi_value func, ohos_napi_value async_res,
                                ohos_napi_value async_name, size_t max_q, size_t init_threads,
                                void *fin_data, NapiFinalize fin_cb, void *ctx,
                                MiniTsfnCallJs call_js, void **result) {
  (void)async_res; (void)async_name; (void)max_q;
  if (!result) return NAPI_INVALID_ARG;
  MiniTsfn *t = calloc(1, sizeof *t);
  t->env = e;
  t->js_func = func;
  t->context = ctx;
  t->call_js_cb = call_js;
  t->finalize_cb = fin_cb;
  t->finalize_data = fin_data;
  t->refcount = (int)(init_threads ? init_threads : 1);
  *result = t;
  return NAPI_OK;
}
static NapiStatus m_get_tsfn_ctx(void *tsfn, void **ctx) {
  MiniTsfn *t = (MiniTsfn *)tsfn;
  if (!t || !ctx) return NAPI_INVALID_ARG;
  *ctx = t->context;
  return NAPI_OK;
}
static NapiStatus m_call_tsfn(void *tsfn, void *data, int mode) {
  (void)mode;
  MiniTsfn *t = (MiniTsfn *)tsfn;
  if (!t) return NAPI_INVALID_ARG;
  if (t->call_js_cb) t->call_js_cb(t->env, t->js_func, t->context, data);
  return NAPI_OK;
}
static NapiStatus host_napi_create_tsfn_unbounded(ohos_napi_env e, ohos_napi_value func,
                                                  ohos_napi_value async_res, ohos_napi_value async_name,
                                                  size_t max_q, size_t init_threads, void *fin_data,
                                                  NapiFinalize fin_cb, void *ctx, MiniTsfnCallJs call_js,
                                                  void **result) {
  pthread_mutex_lock(&g_napi_mu);
  void *hd = g_host_napi_dylib;
  int is_def = g_host_napi_is_default;
  pthread_mutex_unlock(&g_napi_mu);
  if (hd || is_def) {
    typedef NapiStatus (*CreateTsfnFn)(ohos_napi_env, ohos_napi_value, ohos_napi_value, ohos_napi_value,
                                       size_t, size_t, void *, NapiFinalize, void *, MiniTsfnCallJs, void **);
    CreateTsfnFn fn = (CreateTsfnFn)dlsym(is_def ? RTLD_DEFAULT : hd, "napi_create_threadsafe_function");
    if (fn) {
      /* 真实 OHOS 上 with_priority 走 EventHandler 不受小 max_queue_size (如 15) 限制；
       * 放宽有界小队列为无界 (0)，根绝 napi_call_threadsafe_function:15 is full 丢任务导致 future.get() 死锁！ */
      size_t eff_q = (max_q > 0 && max_q < 1024u) ? 0u : max_q;
      return fn(e, func, async_res, async_name, eff_q, init_threads, fin_data, fin_cb, ctx, call_js, result);
    }
  }
  return m_create_tsfn(e, func, async_res, async_name, max_q, init_threads, fin_data, fin_cb, ctx, call_js, result);
}

static NapiStatus m_call_tsfn_priority(void *tsfn, void *data, int priority, bool is_tail) {
  (void)priority;
  (void)is_tail;
  /* 若已绑定宿主 libace_napi，优先直通宿主 napi_call_threadsafe_function */
  pthread_mutex_lock(&g_napi_mu);
  void *hd = g_host_napi_dylib;
  int is_def = g_host_napi_is_default;
  pthread_mutex_unlock(&g_napi_mu);
  if (hd || is_def) {
    NapiStatus (*fn)(void *, void *, int) =
        (NapiStatus (*)(void *, void *, int))dlsym(is_def ? RTLD_DEFAULT : hd, "napi_call_threadsafe_function");
    if (fn) {
      NapiStatus rc = fn(tsfn, data, 0 /* napi_tsfn_nonblocking */);
      if (rc == 15 /* napi_queue_full */) {
#ifdef __APPLE__
        if (!pthread_main_np()) {
          rc = fn(tsfn, data, 1 /* napi_tsfn_blocking */);
        }
#else
        rc = fn(tsfn, data, 1 /* napi_tsfn_blocking */);
#endif
      }
      return rc;
    }
  }
  return m_call_tsfn(tsfn, data, 0);
}
typedef struct { uint64_t lower, upper; } MiniTypeTag;
typedef struct { void *obj; MiniTypeTag tag; } MiniTagEntry;
#define MINI_TAG_MAX 128
static MiniTagEntry g_mini_tags[MINI_TAG_MAX];
static int g_mini_tag_cnt = 0;
static NapiStatus m_type_tag_object(ohos_napi_env env, ohos_napi_value obj, const MiniTypeTag *tag) {
  (void)env;
  if (!obj || !tag) return NAPI_INVALID_ARG;
  pthread_mutex_lock(&g_napi_mu);
  for (int i = 0; i < g_mini_tag_cnt; i++) {
    if (g_mini_tags[i].obj == obj) { g_mini_tags[i].tag = *tag; pthread_mutex_unlock(&g_napi_mu); return NAPI_OK; }
  }
  if (g_mini_tag_cnt < MINI_TAG_MAX) {
    g_mini_tags[g_mini_tag_cnt++] = (MiniTagEntry){obj, *tag};
  }
  pthread_mutex_unlock(&g_napi_mu);
  return NAPI_OK;
}
static NapiStatus m_check_object_type_tag(ohos_napi_env env, ohos_napi_value obj, const MiniTypeTag *tag, bool *result) {
  (void)env;
  if (!result) return NAPI_INVALID_ARG;
  *result = false;
  if (!obj || !tag) return NAPI_OK;
  pthread_mutex_lock(&g_napi_mu);
  for (int i = 0; i < g_mini_tag_cnt; i++) {
    if (g_mini_tags[i].obj == obj &&
        g_mini_tags[i].tag.lower == tag->lower && g_mini_tags[i].tag.upper == tag->upper) {
      *result = true;
      break;
    }
  }
  pthread_mutex_unlock(&g_napi_mu);
  return NAPI_OK;
}
static NapiStatus m_acquire_tsfn(void *tsfn) {
  MiniTsfn *t = (MiniTsfn *)tsfn;
  if (!t) return NAPI_INVALID_ARG;
  t->refcount++;
  return NAPI_OK;
}
static NapiStatus m_release_tsfn(void *tsfn, int mode) {
  (void)mode;
  MiniTsfn *t = (MiniTsfn *)tsfn;
  if (!t) return NAPI_INVALID_ARG;
  if (--t->refcount <= 0) {
    if (t->finalize_cb) t->finalize_cb(t->env, t->finalize_data, t->context);
    free(t);
  }
  return NAPI_OK;
}
static NapiStatus m_ref_tsfn(ohos_napi_env e, void *tsfn) { (void)e; (void)tsfn; return NAPI_OK; }
static NapiStatus m_unref_tsfn(ohos_napi_env e, void *tsfn) { (void)e; (void)tsfn; return NAPI_OK; }

typedef void (*MiniAsyncExec)(ohos_napi_env env, void *data);
typedef void (*MiniAsyncComplete)(ohos_napi_env env, NapiStatus status, void *data);
typedef struct MiniAsyncWork {
  ohos_napi_env env;
  MiniAsyncExec exec;
  MiniAsyncComplete complete;
  void *data;
} MiniAsyncWork;

static NapiStatus m_create_async_work(ohos_napi_env e, ohos_napi_value res, ohos_napi_value name,
                                      MiniAsyncExec exec, MiniAsyncComplete complete, void *data, void **out) {
  (void)res; (void)name;
  if (!out) return NAPI_INVALID_ARG;
  MiniAsyncWork *w = calloc(1, sizeof *w);
  w->env = e;
  w->exec = exec;
  w->complete = complete;
  w->data = data;
  *out = w;
  return NAPI_OK;
}
static NapiStatus m_delete_async_work(ohos_napi_env e, void *work) { (void)e; free(work); return NAPI_OK; }
static NapiStatus m_queue_async_work(ohos_napi_env e, void *work) {
  MiniAsyncWork *w = (MiniAsyncWork *)work;
  if (!w) return NAPI_INVALID_ARG;
  if (w->exec) w->exec(e, w->data);
  if (w->complete) w->complete(e, NAPI_OK, w->data);
  return NAPI_OK;
}
static NapiStatus m_queue_async_work_qos(ohos_napi_env e, void *work, int qos) {
  (void)qos;
  return m_queue_async_work(e, work);
}
static NapiStatus m_cancel_async_work(ohos_napi_env e, void *work) { (void)e; (void)work; return NAPI_OK; }

static NapiStatus m_add_env_cleanup_hook(ohos_napi_env e, void (*fn)(void *), void *arg) {
  (void)e; (void)fn; (void)arg;
  return NAPI_OK;
}
static NapiStatus m_remove_env_cleanup_hook(ohos_napi_env e, void (*fn)(void *), void *arg) {
  (void)e; (void)fn; (void)arg;
  return NAPI_OK;
}
static NapiStatus m_get_uv_event_loop(ohos_napi_env e, void **loop) {
  (void)e;
  if (!loop) return NAPI_INVALID_ARG;
  void *(*def_loop)(void) = (void *(*)(void))ohos_ndk_stubs_lookup("uv_default_loop");
  *loop = def_loop ? def_loop() : NULL;
  return NAPI_OK;
}
static NapiStatus m_load_module(ohos_napi_env e, const char *path, ohos_napi_value *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  (void)path;
  *r = ohos_mini_napi_new_object(e);
  return NAPI_OK;
}
static NapiStatus m_load_module_with_info(ohos_napi_env e, const char *path, const char *info, ohos_napi_value *r) {
  (void)info;
  return m_load_module(e, path, r);
}
static NapiStatus m_serialize(ohos_napi_env e, ohos_napi_value obj, ohos_napi_value xfer, void **res) {
  (void)e; (void)xfer;
  if (!res) return NAPI_INVALID_ARG;
  *res = (void *)obj;
  return NAPI_OK;
}
static NapiStatus m_deserialize(ohos_napi_env e, void *data, ohos_napi_value *res) {
  if (!e || !res) return NAPI_INVALID_ARG;
  *res = data ? (ohos_napi_value)data : e->v_undefined;
  return NAPI_OK;
}
static NapiStatus m_delete_serialization_data(ohos_napi_env e, void *data) { (void)e; (void)data; return NAPI_OK; }
static NapiStatus m_has_property(ohos_napi_env e, ohos_napi_value obj, ohos_napi_value key, bool *r) {
  if (!key || key->type != NAPI_T_STRING) { if (r) *r = false; return NAPI_OK; }
  return m_has_named_property(e, obj, key->str_val, r);
}
static NapiStatus m_delete_property(ohos_napi_env e, ohos_napi_value obj, ohos_napi_value key, bool *r) {
  (void)e; (void)obj; (void)key;
  if (r) *r = true;
  return NAPI_OK;
}
static NapiStatus m_get_property_names(ohos_napi_env e, ohos_napi_value obj, ohos_napi_value *r) {
  if (!e || !obj || !r) return NAPI_INVALID_ARG;
  size_t n = ohos_mini_napi_object_prop_count(obj);
  ohos_napi_value arr = NULL;
  m_create_array_with_length(e, n, &arr);
  for (size_t i = 0; i < n; i++) {
    m_set_element(e, arr, (uint32_t)i, ohos_mini_napi_new_string(e, ohos_mini_napi_object_prop_name(obj, i)));
  }
  *r = arr;
  return NAPI_OK;
}
static NapiStatus m_has_element(ohos_napi_env e, ohos_napi_value arr, uint32_t idx, bool *r) {
  (void)e;
  if (!r) return NAPI_INVALID_ARG;
  *r = (arr && arr->is_array && idx < arr->elem_count);
  return NAPI_OK;
}
static NapiStatus m_delete_element(ohos_napi_env e, ohos_napi_value arr, uint32_t idx, bool *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  if (arr && arr->is_array && idx < arr->elem_count) arr->elems[idx] = e->v_undefined;
  *r = true;
  return NAPI_OK;
}
static NapiStatus m_new_instance(ohos_napi_env e, ohos_napi_value ctor, size_t argc,
                                 const ohos_napi_value *argv, ohos_napi_value *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  ohos_napi_value inst = ohos_mini_napi_new_object(e);
  if (ctor && ctor->type == NAPI_T_FUNCTION && ctor->fn_cb) {
    ohos_napi_value ret = NULL;
    ohos_mini_napi_call(e, ctor, inst, argc, argv, &ret);
    *r = (ret && ret->type == NAPI_T_OBJECT) ? ret : inst;
  } else {
    *r = inst;
  }
  return NAPI_OK;
}
static NapiStatus m_instanceof(ohos_napi_env e, ohos_napi_value obj, ohos_napi_value ctor, bool *r) {
  (void)e; (void)obj; (void)ctor;
  if (r) *r = false;
  return NAPI_OK;
}
static NapiStatus m_is_error(ohos_napi_env e, ohos_napi_value v, bool *r) {
  (void)e;
  if (!r) return NAPI_INVALID_ARG;
  *r = (v && v->type == NAPI_T_OBJECT && ohos_mini_napi_object_get(v, "message") != NULL);
  return NAPI_OK;
}
static NapiStatus m_create_date(ohos_napi_env e, double time_ms, ohos_napi_value *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  struct napi_value__ *d = mini_alloc_val(e, NAPI_T_OBJECT);
  d->is_date = 1;
  d->date_val = time_ms;
  *r = d;
  return NAPI_OK;
}
static NapiStatus m_is_date(ohos_napi_env e, ohos_napi_value v, bool *r) {
  (void)e;
  if (!r) return NAPI_INVALID_ARG;
  *r = (v && v->is_date) != 0;
  return NAPI_OK;
}
static NapiStatus m_get_date_value(ohos_napi_env e, ohos_napi_value v, double *r) {
  (void)e;
  if (!v || !v->is_date || !r) return NAPI_INVALID_ARG;
  *r = v->date_val;
  return NAPI_OK;
}
static NapiStatus m_coerce_to_number(ohos_napi_env e, ohos_napi_value v, ohos_napi_value *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  double d = 0.0;
  if (v) {
    if (v->type == NAPI_T_NUMBER) d = v->num_val;
    else if (v->type == NAPI_T_BOOLEAN) d = v->bool_val ? 1.0 : 0.0;
    else if (v->type == NAPI_T_STRING && v->str_val) d = strtod(v->str_val, NULL);
  }
  *r = ohos_mini_napi_new_double(e, d);
  return NAPI_OK;
}
static NapiStatus m_coerce_to_string(ohos_napi_env e, ohos_napi_value v, ohos_napi_value *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  if (!v || v->type == NAPI_T_UNDEFINED) { *r = ohos_mini_napi_new_string(e, "undefined"); return NAPI_OK; }
  if (v->type == NAPI_T_STRING) { *r = v; return NAPI_OK; }
  if (v->type == NAPI_T_NULL) { *r = ohos_mini_napi_new_string(e, "null"); return NAPI_OK; }
  if (v->type == NAPI_T_BOOLEAN) { *r = ohos_mini_napi_new_string(e, v->bool_val ? "true" : "false"); return NAPI_OK; }
  if (v->type == NAPI_T_NUMBER) {
    char b[64];
    snprintf(b, sizeof b, "%g", v->num_val);
    *r = ohos_mini_napi_new_string(e, b);
    return NAPI_OK;
  }
  *r = ohos_mini_napi_new_string(e, "[object Object]");
  return NAPI_OK;
}
static NapiStatus m_coerce_to_object(ohos_napi_env e, ohos_napi_value v, ohos_napi_value *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  *r = (v && v->type == NAPI_T_OBJECT) ? v : ohos_mini_napi_new_object(e);
  return NAPI_OK;
}
static NapiStatus m_get_prototype(ohos_napi_env e, ohos_napi_value obj, ohos_napi_value *r) {
  (void)obj;
  if (!e || !r) return NAPI_INVALID_ARG;
  *r = e->v_null;
  return NAPI_OK;
}
static NapiStatus m_get_version(ohos_napi_env e, uint32_t *r) {
  (void)e;
  if (!r) return NAPI_INVALID_ARG;
  *r = 8;
  return NAPI_OK;
}
static NapiStatus m_create_string_utf16(ohos_napi_env e, const uint16_t *s, size_t len, ohos_napi_value *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  size_t n = 0;
  if (s) {
    if (len == (size_t)-1) { while (s[n]) n++; }
    else n = len;
  }
  char *buf = malloc(n + 1);
  for (size_t i = 0; i < n; i++) buf[i] = (s[i] < 128) ? (char)s[i] : '?';
  buf[n] = '\0';
  NapiStatus st = m_create_string_utf8(e, buf, n, r);
  free(buf);
  return st;
}
static NapiStatus m_get_value_string_utf16(ohos_napi_env e, ohos_napi_value v, uint16_t *buf, size_t sz, size_t *res) {
  (void)e;
  if (!v || v->type != NAPI_T_STRING) return NAPI_STRING_EXPECTED;
  size_t len = v->str_len;
  if (!buf) { if (res) *res = len; return NAPI_OK; }
  size_t cp = (sz > 0) ? (len < sz - 1 ? len : sz - 1) : 0;
  for (size_t i = 0; i < cp; i++) buf[i] = (uint8_t)v->str_val[i];
  if (sz > 0) buf[cp] = 0;
  if (res) *res = cp;
  return NAPI_OK;
}
static NapiStatus m_create_symbol(ohos_napi_env e, ohos_napi_value desc, ohos_napi_value *r) {
  (void)desc;
  if (!e || !r) return NAPI_INVALID_ARG;
  *r = mini_alloc_val(e, NAPI_T_SYMBOL);
  return NAPI_OK;
}
static NapiStatus m_add_finalizer(ohos_napi_env e, ohos_napi_value obj, void *data, NapiFinalize cb,
                                  void *hint, ohos_napi_ref *ref) {
  return m_wrap(e, obj, data, cb, hint, ref);
}
static NapiStatus m_adjust_external_memory(ohos_napi_env e, int64_t change, int64_t *res) {
  (void)e;
  if (res) *res = change;
  return NAPI_OK;
}
static NapiStatus m_noop_ok(ohos_napi_env e) { (void)e; return NAPI_OK; }
static NapiStatus m_get_new_target(ohos_napi_env e, ohos_napi_callback_info info, ohos_napi_value *r) {
  (void)info;
  if (!e || !r) return NAPI_INVALID_ARG;
  *r = e->v_undefined;
  return NAPI_OK;
}
static NapiStatus m_is_sendable(ohos_napi_env e, ohos_napi_value v, bool *r) {
  (void)e; (void)v;
  if (!r) return NAPI_INVALID_ARG;
  *r = true;
  return NAPI_OK;
}
static NapiStatus m_create_sendable_obj(ohos_napi_env e, size_t cnt,
                                        const NapiPropertyDescriptor *props, ohos_napi_value *r) {
  if (!e || !r) return NAPI_INVALID_ARG;
  ohos_napi_value obj = ohos_mini_napi_new_object(e);
  if (cnt && props) m_define_properties(e, obj, cnt, props);
  *r = obj;
  return NAPI_OK;
}
static NapiStatus m_create_obj_with_named_props(ohos_napi_env e, ohos_napi_value *r, size_t cnt,
                                                const char **keys, const ohos_napi_value *vals) {
  if (!e || !r) return NAPI_INVALID_ARG;
  ohos_napi_value obj = ohos_mini_napi_new_object(e);
  for (size_t i = 0; i < cnt && keys && vals; i++) {
    if (keys[i]) mini_obj_set(obj, keys[i], vals[i] ? vals[i] : e->v_undefined);
  }
  *r = obj;
  return NAPI_OK;
}
static NapiStatus m_define_sendable_class(ohos_napi_env e, const char *name, size_t len, NapiCallback ctor,
                                          void *data, size_t cnt, const NapiPropertyDescriptor *props,
                                          ohos_napi_value parent, ohos_napi_value *r) {
  (void)parent;
  return m_define_class(e, name, len, ctor, data, cnt, props, r);
}
static NapiStatus m_create_strong_sendable_ref(ohos_napi_env e, ohos_napi_value v, ohos_napi_ref *r) {
  return m_create_reference(e, v, 1, r);
}
static NapiStatus m_map_get_size(ohos_napi_env e, ohos_napi_value map, uint32_t *r) {
  (void)e;
  if (!r) return NAPI_INVALID_ARG;
  *r = (uint32_t)ohos_mini_napi_object_prop_count(map);
  return NAPI_OK;
}
static NapiStatus m_map_clear(ohos_napi_env e, ohos_napi_value map) {
  (void)e;
  if (!map) return NAPI_INVALID_ARG;
  MiniProp *p = map->props;
  while (p) { MiniProp *nx = p->next; free(p->name); free(p); p = nx; }
  map->props = NULL;
  return NAPI_OK;
}
static NapiStatus m_map_get_values(ohos_napi_env e, ohos_napi_value map, ohos_napi_value *r) {
  if (!e || !map || !r) return NAPI_INVALID_ARG;
  size_t n = ohos_mini_napi_object_prop_count(map);
  ohos_napi_value arr = NULL;
  m_create_array_with_length(e, n, &arr);
  size_t i = 0;
  for (MiniProp *p = map->props; p; p = p->next, i++) {
    m_set_element(e, arr, (uint32_t)i, p->value ? p->value : e->v_undefined);
  }
  *r = arr;
  return NAPI_OK;
}
static uint64_t g_nmm_dummy_singleton[32];
static void *s_nmm_get_instance_fallback(void) { return g_nmm_dummy_singleton; }

static void m_fatal_error(const char *loc, size_t llen, const char *msg, size_t mlen) {
  (void)llen; (void)mlen;
  fprintf(stderr, "[hapsim-napi] fatal(%s): %s\n", loc ? loc : "?", msg ? msg : "?");
}

/* --------------------------------------------------------------------------
 * 3. HiLog (libhilog_ndk.z.so) —— 支持鸿蒙 %{public} / %{private} 格式化与回调
 * -------------------------------------------------------------------------- */
typedef void (*OhosUserLogCallback)(int type, int level, unsigned int domain,
                                    const char *tag, const char *msg);
static ohos_hilog_callback g_hilog_cb = NULL;
static void *g_hilog_cb_user = NULL;
static OhosUserLogCallback g_hilog_user_cb = NULL;
static int g_hilog_min_level = 3; /* LOG_DEBUG */
static __thread int t_in_hilog_user_cb = 0;
static pthread_mutex_t g_hilog_mu = PTHREAD_MUTEX_INITIALIZER;

void ohos_hilog_set_callback(ohos_hilog_callback cb, void *user_data) {
  pthread_mutex_lock(&g_hilog_mu);
  g_hilog_cb = cb;
  g_hilog_cb_user = user_data;
  pthread_mutex_unlock(&g_hilog_mu);
}

static void s_hilog_set_callback(OhosUserLogCallback cb) {
  pthread_mutex_lock(&g_hilog_mu);
  g_hilog_user_cb = cb;
  pthread_mutex_unlock(&g_hilog_mu);
}

static void s_hilog_set_min_level(int level) {
  pthread_mutex_lock(&g_hilog_mu);
  g_hilog_min_level = level;
  pthread_mutex_unlock(&g_hilog_mu);
}

void ohos_hilog_emit(int level, unsigned int domain, const char *tag, const char *msg) {
  pthread_mutex_lock(&g_hilog_mu);
  ohos_hilog_callback cb = g_hilog_cb;
  void *user = g_hilog_cb_user;
  OhosUserLogCallback user_cb = g_hilog_user_cb;
  int min_lv = g_hilog_min_level;
  pthread_mutex_unlock(&g_hilog_mu);

  if (!tag) tag = "OHOS";
  if (!msg) msg = "";
  if (level >= min_lv) {
    if (cb) {
      cb(level, domain, tag, msg, user);
    } else {
      char lv = (level >= 3 && level <= 7) ? "???DIWEF"[level] : 'I';
      fprintf(stderr, "[HiLog %c/%04x/%s] %s\n", lv, domain & 0xffffu, tag, msg);
    }
    if (user_cb && !t_in_hilog_user_cb) {
      t_in_hilog_user_cb = 1;
      user_cb(0 /* LOG_APP */, level, domain, tag, msg);
      t_in_hilog_user_cb = 0;
    }
  }
}

#ifdef __APPLE__
__attribute__((used)) int ohos_impl_hilog_print(int type, int level, unsigned int domain,
                                                const char *tag, const char *fmt, OhosVaList *v) {
  (void)type;
  char buf[2048];
  ohos_musl_format(buf, sizeof buf, fmt, v, 1);
  ohos_hilog_emit(level, domain, tag, buf);
  return 0;
}

/* OH_LOG_Print 有 5 个固定参数 (x0..x4)，可变参数从 x5 开始 */
__asm__(
    ".text\n"
    ".p2align 2\n"
    "_ohos_hilog_print_thunk:\n"
    "  sub sp, sp, #288\n"
    "  stp x29, x30, [sp, #256]\n"
    "  add x29, sp, #256\n"
    "  stp x0, x1, [sp, #0]\n"
    "  stp x2, x3, [sp, #16]\n"
    "  stp x4, x5, [sp, #32]\n"
    "  stp x6, x7, [sp, #48]\n"
    "  stp q0, q1, [sp, #64]\n"
    "  stp q2, q3, [sp, #96]\n"
    "  stp q4, q5, [sp, #128]\n"
    "  stp q6, q7, [sp, #160]\n"
    "  add x9, sp, #288\n"
    "  str x9, [sp, #192]\n"
    "  add x9, sp, #64\n"
    "  str x9, [sp, #200]\n"
    "  add x9, sp, #192\n"
    "  str x9, [sp, #208]\n"
    "  mov w9, #-24\n"
    "  str w9, [sp, #216]\n"
    "  mov w9, #-128\n"
    "  str w9, [sp, #220]\n"
    "  add x5, sp, #192\n"
    "  bl _ohos_impl_hilog_print\n"
    "  ldp x29, x30, [sp, #256]\n"
    "  add sp, sp, #288\n"
    "  ret\n");
extern void ohos_hilog_print_thunk(void);

static int s_hilog_vprint(int type, int level, unsigned int domain, const char *tag,
                          const char *fmt, OhosVaList *v) {
  OhosVaList copy = *v;
  return ohos_impl_hilog_print(type, level, domain, tag, fmt, &copy);
}
#else
static void strip_hilog_privacy(const char *fmt, char *out, size_t outsz) {
  size_t j = 0;
  for (size_t i = 0; fmt && fmt[i] && j + 1 < outsz;) {
    if (fmt[i] == '%' && fmt[i + 1] == '{') {
      const char *cl = strchr(fmt + i + 1, '}');
      if (cl && (cl - (fmt + i + 1)) <= 16) {
        out[j++] = '%';
        i = (size_t)(cl - fmt) + 1;
        continue;
      }
    }
    out[j++] = fmt[i++];
  }
  out[j] = '\0';
}

static int s_hilog_vprint(int type, int level, unsigned int domain, const char *tag,
                          const char *fmt, va_list ap) {
  (void)type;
  char clean[512], buf[2048];
  strip_hilog_privacy(fmt, clean, sizeof clean);
  vsnprintf(buf, sizeof buf, clean, ap);
  ohos_hilog_emit(level, domain, tag, buf);
  return 0;
}

static int s_hilog_print(int type, int level, unsigned int domain, const char *tag,
                         const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  int r = s_hilog_vprint(type, level, domain, tag, fmt, ap);
  va_end(ap);
  return r;
}
#endif

static int s_hilog_print_msg(int type, int level, unsigned int domain, const char *tag, const char *msg) {
  (void)type;
  ohos_hilog_emit(level, domain, tag, msg);
  return 0;
}
static int s_hilog_print_msg_len(int type, int level, unsigned int domain, const char *tag,
                                 size_t tag_len, const char *msg, size_t msg_len) {
  (void)type; (void)tag_len; (void)msg_len;
  ohos_hilog_emit(level, domain, tag, msg);
  return 0;
}
static bool s_hilog_is_loggable(unsigned int domain, const char *tag, int level) {
  (void)domain; (void)tag; (void)level;
  return true;
}

/* --------------------------------------------------------------------------
 * 4. Rawfile & NativeResourceManager (librawfile.z.so / libohresmgr.so)
 *    真实宿主机目录映射 + 跨模块 resources.index 二进制解析（支持 GetMedia /
 *    GetMediaByName / GetMediaBase64* / GetString* / GetConfiguration）
 * -------------------------------------------------------------------------- */
static char g_rawfile_root[1024] = ".";
static pthread_mutex_t g_rawfile_mu = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
  uint32_t res_id;
  uint32_t res_type;
  char *name;
  char *value;
  char *app_root;
} ResIndexItem;

static ResIndexItem *g_res_items = NULL;
static size_t g_res_item_count = 0;
static size_t g_res_item_cap = 0;
static char g_res_mod_dirs[32][1024];
static size_t g_res_mod_count = 0;
static int g_res_index_loaded = 0;

static void res_index_reset_locked(void) {
  for (size_t i = 0; i < g_res_item_count; i++) {
    free(g_res_items[i].name);
    free(g_res_items[i].value);
    free(g_res_items[i].app_root);
  }
  free(g_res_items);
  g_res_items = NULL;
  g_res_item_count = 0;
  g_res_item_cap = 0;
  g_res_mod_count = 0;
  g_res_index_loaded = 0;
}

int ohos_rawfile_set_root(const char *dir) {
  if (!dir || !dir[0]) return -1;
  pthread_mutex_lock(&g_rawfile_mu);
  snprintf(g_rawfile_root, sizeof g_rawfile_root, "%s", dir);
  res_index_reset_locked();
  pthread_mutex_unlock(&g_rawfile_mu);
  return 0;
}

static uint32_t res_rd32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t res_rd16(const uint8_t *p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static void res_add_mod_dir_locked(const char *dir) {
  if (!dir || !dir[0] || g_res_mod_count >= 32) return;
  char clean[1024];
  snprintf(clean, sizeof clean, "%s", dir);
  size_t len = strlen(clean);
  while (len > 1 && clean[len - 1] == '/') clean[--len] = '\0';
  for (size_t i = 0; i < g_res_mod_count; i++) {
    if (!strcmp(g_res_mod_dirs[i], clean)) return;
  }
  struct stat st;
  if (stat(clean, &st) != 0 || !S_ISDIR(st.st_mode)) return;
  snprintf(g_res_mod_dirs[g_res_mod_count++], 1024, "%s", clean);
}

static void res_add_siblings_locked(const char *app_root) {
  if (!app_root || !app_root[0]) return;
  DIR *d = opendir(app_root);
  if (!d) return;
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL) {
    if (ent->d_name[0] == '.') continue;
    char sub[1024], probe[1152];
    snprintf(sub, sizeof sub, "%s/%s", app_root, ent->d_name);
    snprintf(probe, sizeof probe, "%s/resources.index", sub);
    struct stat st;
    if (stat(probe, &st) == 0) {
      res_add_mod_dir_locked(sub);
    } else {
      snprintf(probe, sizeof probe, "%s/resources", sub);
      if (stat(probe, &st) == 0 && S_ISDIR(st.st_mode)) {
        res_add_mod_dir_locked(sub);
      }
    }
  }
  closedir(d);
}

static void res_append_item_locked(uint32_t res_id, uint32_t res_type,
                                   const char *name, size_t name_len,
                                   const char *val, size_t val_len,
                                   const char *app_root) {
  if (g_res_item_count >= g_res_item_cap) {
    size_t ncap = g_res_item_cap ? g_res_item_cap * 2 : 1024;
    ResIndexItem *ni = (ResIndexItem *)realloc(g_res_items, ncap * sizeof *ni);
    if (!ni) return;
    g_res_items = ni;
    g_res_item_cap = ncap;
  }
  while (name_len > 0 && name[name_len - 1] == '\0') name_len--;
  while (val_len > 0 && val[val_len - 1] == '\0') val_len--;
  if (name_len == 0 && val_len == 0) return;
  char *nc = (char *)malloc(name_len + 1);
  char *vc = (char *)malloc(val_len + 1);
  char *ac = strdup(app_root ? app_root : ".");
  if (!nc || !vc || !ac) {
    free(nc);
    free(vc);
    free(ac);
    return;
  }
  memcpy(nc, name, name_len);
  nc[name_len] = '\0';
  memcpy(vc, val, val_len);
  vc[val_len] = '\0';
  g_res_items[g_res_item_count].res_id = res_id;
  g_res_items[g_res_item_count].res_type = res_type;
  g_res_items[g_res_item_count].name = nc;
  g_res_items[g_res_item_count].value = vc;
  g_res_items[g_res_item_count].app_root = ac;
  g_res_item_count++;
}

static void res_parse_index_file_locked(const char *mod_dir) {
  char idx_path[1152];
  snprintf(idx_path, sizeof idx_path, "%s/resources.index", mod_dir);
  int fd = open(idx_path, O_RDONLY);
  if (fd < 0) return;
  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size < 140 || st.st_size > 64 * 1024 * 1024) {
    close(fd);
    return;
  }
  size_t sz = (size_t)st.st_size;
  uint8_t *buf = (uint8_t *)malloc(sz);
  if (!buf) {
    close(fd);
    return;
  }
  size_t got = 0;
  while (got < sz) {
    ssize_t n = read(fd, buf + got, sz - got);
    if (n <= 0) break;
    got += (size_t)n;
  }
  close(fd);
  if (got < 140) {
    free(buf);
    return;
  }

  /* 推导 app_root (mod_dir 的父目录) */
  char app_root[1024];
  snprintf(app_root, sizeof app_root, "%s", mod_dir);
  char *sl = strrchr(app_root, '/');
  if (sl && sl != app_root) *sl = '\0';

  uint32_t key_count = res_rd32(buf + 132);
  if (key_count > 1024) key_count = 1024;
  size_t pos = 136;
  for (uint32_t k = 0; k < key_count && pos + 12 <= got; k++) {
    if (memcmp(buf + pos, "KEYS", 4) != 0) break;
    uint32_t idss_off = res_rd32(buf + pos + 4);
    uint32_t param_cnt = res_rd32(buf + pos + 8);
    /* 跳过 dark 模式 key_param (type==6 && val==0)，优先保留默认/light 媒体资源 */
    int is_dark = 0;
    for (uint32_t p = 0; p < param_cnt && pos + 12 + (size_t)(p + 1) * 8 <= got; p++) {
      uint32_t pt = res_rd32(buf + pos + 12 + (size_t)p * 8);
      uint32_t pv = res_rd32(buf + pos + 12 + (size_t)p * 8 + 4);
      if (pt == 6 && pv == 0) is_dark = 1;
    }
    pos += 12 + (size_t)param_cnt * 8;
    if (is_dark || idss_off + 8 > got) continue;
    if (memcmp(buf + idss_off, "IDSS", 4) != 0) continue;
    uint32_t id_cnt = res_rd32(buf + idss_off + 4);
    for (uint32_t i = 0; i < id_cnt; i++) {
      size_t eoff = (size_t)idss_off + 8 + (size_t)i * 8;
      if (eoff + 8 > got) break;
      uint32_t rid = res_rd32(buf + eoff);
      uint32_t doff = res_rd32(buf + eoff + 4);
      if (doff + 16 > got) continue;
      uint32_t rtype = res_rd32(buf + doff + 4);
      /* 索引媒体 (11/19) 与字符串 (9) 资源 */
      if (rtype != 19 && rtype != 11 && rtype != 9) continue;
      uint16_t vlen = res_rd16(buf + doff + 12);
      if ((size_t)doff + 14 + vlen + 2 > got) continue;
      uint16_t nlen = res_rd16(buf + doff + 14 + vlen);
      if ((size_t)doff + 16 + vlen + nlen > got) continue;
      res_append_item_locked(rid, rtype,
                             (const char *)(buf + doff + 16 + vlen), nlen,
                             (const char *)(buf + doff + 14), vlen,
                             app_root);
    }
  }
  free(buf);
}

static void res_discover_from_rawfile_root_locked(const char *rf_root) {
  if (!rf_root || !rf_root[0]) return;
  char tmp[1024];
  snprintf(tmp, sizeof tmp, "%s", rf_root);
  size_t len = strlen(tmp);
  while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';
  /* 支持 <app>/<mod>/resources/rawfile 或 <mod>/resources 或 <mod> */
  char *tail = strstr(tmp, "/resources/rawfile");
  if (tail && tail[18] == '\0') {
    *tail = '\0';
  } else {
    tail = strstr(tmp, "/resources");
    if (tail && tail[10] == '\0') *tail = '\0';
  }
  res_add_mod_dir_locked(tmp);
  char *sl = strrchr(tmp, '/');
  if (sl && sl != tmp) {
    *sl = '\0';
    res_add_siblings_locked(tmp);
  }
}

static void res_ensure_index_locked(const char *mgr_root) {
  if (g_res_index_loaded) return;
  g_res_index_loaded = 1;
  res_discover_from_rawfile_root_locked(mgr_root);
  res_discover_from_rawfile_root_locked(g_rawfile_root);
  const char *env_rf = getenv("HAPSIM_RAWFILE_ROOT");
  if (env_rf && env_rf[0]) res_discover_from_rawfile_root_locked(env_rf);
  const char *env_libs = getenv("HAPSIM_APP_LIB_DIRS");
  if (env_libs && env_libs[0]) {
    char *dup = strdup(env_libs);
    if (dup) {
      char *saveptr = NULL;
      for (char *tok = strtok_r(dup, ":", &saveptr); tok; tok = strtok_r(NULL, ":", &saveptr)) {
        char mod[1024];
        snprintf(mod, sizeof mod, "%s", tok);
        char *lp = strstr(mod, "/libs/");
        if (lp) *lp = '\0';
        res_add_mod_dir_locked(mod);
        char *sl = strrchr(mod, '/');
        if (sl && sl != mod) {
          *sl = '\0';
          res_add_siblings_locked(mod);
        }
      }
      free(dup);
    }
  }
  for (size_t i = 0; i < g_res_mod_count; i++) {
    res_parse_index_file_locked(g_res_mod_dirs[i]);
  }
}

static int res_read_file_alloc(const char *path, uint8_t **out_buf, uint64_t *out_len) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) return -1;
  struct stat st;
  if (fstat(fd, &st) != 0 || S_ISDIR(st.st_mode) || st.st_size <= 0 || st.st_size > 32 * 1024 * 1024) {
    close(fd);
    return -1;
  }
  size_t sz = (size_t)st.st_size;
  uint8_t *buf = (uint8_t *)malloc(sz);
  if (!buf) {
    close(fd);
    return -1;
  }
  size_t got = 0;
  while (got < sz) {
    ssize_t n = read(fd, buf + got, sz - got);
    if (n <= 0) break;
    got += (size_t)n;
  }
  close(fd);
  if (got == 0) {
    free(buf);
    return -1;
  }
  *out_buf = buf;
  *out_len = (uint64_t)got;
  return 0;
}

static int res_find_media_file_by_stem_locked(const char *stem, char *out_path, size_t out_sz) {
  static const char *const exts[] = {"png", "webp", "jpg", "jpeg", "svg", "gif", "avif"};
  static const char *const quals[] = {"base", "zh_CN", "xxhdpi", "xhdpi", "xxxhdpi", "hdpi", "dark"};
  for (size_t m = 0; m < g_res_mod_count; m++) {
    for (size_t q = 0; q < sizeof quals / sizeof quals[0]; q++) {
      for (size_t e = 0; e < sizeof exts / sizeof exts[0]; e++) {
        snprintf(out_path, out_sz, "%s/resources/%s/media/%s.%s",
                 g_res_mod_dirs[m], quals[q], stem, exts[e]);
        struct stat st;
        if (stat(out_path, &st) == 0 && S_ISREG(st.st_mode)) return 0;
      }
      snprintf(out_path, out_sz, "%s/resources/%s/media/%s",
               g_res_mod_dirs[m], quals[q], stem);
      struct stat st;
      if (stat(out_path, &st) == 0 && S_ISREG(st.st_mode)) return 0;
    }
  }
  return -1;
}

static const char *res_strip_media_prefix(const char *name) {
  if (!name) return "";
  if (!strncmp(name, "app.media.", 10)) return name + 10;
  if (!strncmp(name, "sys.media.", 10)) return name + 10;
  if (!strncmp(name, "$media:", 7)) return name + 7;
  return name;
}

static int s_rm_get_media_by_name(const void *mgr_v, const char *resName,
                                  uint8_t **resultValue, uint64_t *resultLen, uint32_t density) {
  (void)density;
  if (!resName || !resName[0] || !resultValue || !resultLen) return 401;
  *resultValue = NULL;
  *resultLen = 0;
  const char *stem = res_strip_media_prefix(resName);
  /* 0. 若运行在 Previewer 宿主内，优先直连 hapsim_net 导出的全模块原生 libglobal_resmgr */
  {
    typedef int (*HostMediaByNameFn)(const char *, uint8_t **, size_t *);
    HostMediaByNameFn host_fn = (HostMediaByNameFn)dlsym(RTLD_DEFAULT, "hapsim_res_get_media_by_name");
    if (host_fn) {
      uint8_t *hbuf = NULL;
      size_t hlen = 0;
      if (host_fn(stem, &hbuf, &hlen) == 0 && hbuf && hlen > 0) {
        *resultValue = hbuf;
        *resultLen = (uint64_t)hlen;
        return 0;
      }
      free(hbuf);
    }
  }
  const char *mgr_root = mgr_v ? (const char *)mgr_v : g_rawfile_root;
  char found[1280] = {0};

  pthread_mutex_lock(&g_rawfile_mu);
  res_ensure_index_locked(mgr_root);
  /* 1. 优先查 resources.index 索引表 */
  for (size_t i = 0; i < g_res_item_count; i++) {
    if ((g_res_items[i].res_type == 19 || g_res_items[i].res_type == 11) &&
        !strcmp(g_res_items[i].name, stem) && g_res_items[i].value[0]) {
      snprintf(found, sizeof found, "%s/%s", g_res_items[i].app_root, g_res_items[i].value);
      struct stat st;
      if (stat(found, &st) == 0 && S_ISREG(st.st_mode)) break;
      found[0] = '\0';
    }
  }
  /* 2. 兜底扫描全部模块 resources/<qual>/media/<stem>.* */
  if (!found[0]) {
    if (res_find_media_file_by_stem_locked(stem, found, sizeof found) != 0) {
      found[0] = '\0';
    }
  }
  pthread_mutex_unlock(&g_rawfile_mu);

  if (!found[0]) return 9001004; /* ERROR_CODE_RES_NOT_FOUND_BY_NAME */
  if (res_read_file_alloc(found, resultValue, resultLen) != 0) return 9001004;
  return 0;
}

static int s_rm_get_media(const void *mgr_v, uint32_t resId,
                          uint8_t **resultValue, uint64_t *resultLen, uint32_t density) {
  (void)density;
  if (!resultValue || !resultLen) return 401;
  *resultValue = NULL;
  *resultLen = 0;
  {
    typedef int (*HostMediaByIdFn)(uint32_t, uint8_t **, size_t *);
    HostMediaByIdFn host_fn = (HostMediaByIdFn)dlsym(RTLD_DEFAULT, "hapsim_res_get_media_by_id");
    if (host_fn) {
      uint8_t *hbuf = NULL;
      size_t hlen = 0;
      if (host_fn(resId, &hbuf, &hlen) == 0 && hbuf && hlen > 0) {
        *resultValue = hbuf;
        *resultLen = (uint64_t)hlen;
        return 0;
      }
      free(hbuf);
    }
  }
  const char *mgr_root = mgr_v ? (const char *)mgr_v : g_rawfile_root;
  char found[1280] = {0};

  pthread_mutex_lock(&g_rawfile_mu);
  res_ensure_index_locked(mgr_root);
  for (size_t i = 0; i < g_res_item_count; i++) {
    if (g_res_items[i].res_id == resId && g_res_items[i].value[0]) {
      snprintf(found, sizeof found, "%s/%s", g_res_items[i].app_root, g_res_items[i].value);
      struct stat st;
      if (stat(found, &st) == 0 && S_ISREG(st.st_mode)) break;
      found[0] = '\0';
    }
  }
  pthread_mutex_unlock(&g_rawfile_mu);

  if (!found[0]) return 9001002; /* ERROR_CODE_RES_NOT_FOUND_BY_ID */
  if (res_read_file_alloc(found, resultValue, resultLen) != 0) return 9001002;
  return 0;
}

static char *res_encode_base64_data_uri(const uint8_t *data, size_t len, uint64_t *out_len) {
  static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  const char *mime = "image/png";
  if (len >= 4 && data[0] == 'R' && data[1] == 'I' && data[2] == 'F' && data[3] == 'F') mime = "image/webp";
  else if (len >= 2 && data[0] == 0xFF && data[1] == 0xD8) mime = "image/jpeg";
  else if (len >= 4 && data[0] == 'G' && data[1] == 'I' && data[2] == 'F') mime = "image/gif";
  else if (len >= 4 && data[0] == '<') mime = "image/svg+xml";

  char prefix[64];
  int plen = snprintf(prefix, sizeof prefix, "data:%s;base64,", mime);
  size_t b64_len = ((len + 2) / 3) * 4;
  char *out = (char *)malloc((size_t)plen + b64_len + 1);
  if (!out) return NULL;
  memcpy(out, prefix, (size_t)plen);
  size_t j = (size_t)plen;
  for (size_t i = 0; i < len; i += 3) {
    uint32_t v = ((uint32_t)data[i] << 16) |
                 ((i + 1 < len ? (uint32_t)data[i + 1] : 0u) << 8) |
                 (i + 2 < len ? (uint32_t)data[i + 2] : 0u);
    out[j++] = b64[(v >> 18) & 63u];
    out[j++] = b64[(v >> 12) & 63u];
    out[j++] = (i + 1 < len) ? b64[(v >> 6) & 63u] : '=';
    out[j++] = (i + 2 < len) ? b64[v & 63u] : '=';
  }
  out[j] = '\0';
  if (out_len) *out_len = (uint64_t)j;
  return out;
}

static int s_rm_get_media_base64_by_name(const void *mgr_v, const char *resName,
                                         char **resultValue, uint64_t *resultLen, uint32_t density) {
  if (!resultValue || !resultLen) return 401;
  uint8_t *raw = NULL;
  uint64_t raw_len = 0;
  int rc = s_rm_get_media_by_name(mgr_v, resName, &raw, &raw_len, density);
  if (rc != 0) return rc;
  char *b64 = res_encode_base64_data_uri(raw, (size_t)raw_len, resultLen);
  free(raw);
  if (!b64) return 9001100;
  *resultValue = b64;
  return 0;
}

static int s_rm_get_media_base64(const void *mgr_v, uint32_t resId,
                                 char **resultValue, uint64_t *resultLen, uint32_t density) {
  if (!resultValue || !resultLen) return 401;
  uint8_t *raw = NULL;
  uint64_t raw_len = 0;
  int rc = s_rm_get_media(mgr_v, resId, &raw, &raw_len, density);
  if (rc != 0) return rc;
  char *b64 = res_encode_base64_data_uri(raw, (size_t)raw_len, resultLen);
  free(raw);
  if (!b64) return 9001100;
  *resultValue = b64;
  return 0;
}

static int s_rm_get_string(const void *mgr_v, uint32_t resId, char **resultValue) {
  if (!resultValue) return 401;
  {
    typedef int (*HostStrByIdFn)(uint32_t, char **);
    HostStrByIdFn host_fn = (HostStrByIdFn)dlsym(RTLD_DEFAULT, "hapsim_res_get_string_by_id");
    if (host_fn) {
      char *hs = NULL;
      if (host_fn(resId, &hs) == 0 && hs) {
        *resultValue = hs;
        return 0;
      }
      free(hs);
    }
  }
  const char *mgr_root = mgr_v ? (const char *)mgr_v : g_rawfile_root;
  char *val = NULL;
  pthread_mutex_lock(&g_rawfile_mu);
  res_ensure_index_locked(mgr_root);
  for (size_t i = 0; i < g_res_item_count; i++) {
    if (g_res_items[i].res_id == resId && g_res_items[i].res_type == 9) {
      val = strdup(g_res_items[i].value);
      break;
    }
  }
  pthread_mutex_unlock(&g_rawfile_mu);
  if (!val) return 9001002;
  *resultValue = val;
  return 0;
}

static int s_rm_get_string_by_name(const void *mgr_v, const char *resName, char **resultValue) {
  if (!resName || !resName[0] || !resultValue) return 401;
  const char *stem = resName;
  if (!strncmp(stem, "app.string.", 11)) stem += 11;
  else if (!strncmp(stem, "sys.string.", 11)) stem += 11;
  {
    typedef int (*HostStrByNameFn)(const char *, char **);
    HostStrByNameFn host_fn = (HostStrByNameFn)dlsym(RTLD_DEFAULT, "hapsim_res_get_string_by_name");
    if (host_fn) {
      char *hs = NULL;
      if (host_fn(stem, &hs) == 0 && hs) {
        *resultValue = hs;
        return 0;
      }
      free(hs);
    }
  }
  const char *mgr_root = mgr_v ? (const char *)mgr_v : g_rawfile_root;
  char *val = NULL;
  pthread_mutex_lock(&g_rawfile_mu);
  res_ensure_index_locked(mgr_root);
  for (size_t i = 0; i < g_res_item_count; i++) {
    if (g_res_items[i].res_type == 9 && !strcmp(g_res_items[i].name, stem)) {
      val = strdup(g_res_items[i].value);
      break;
    }
  }
  pthread_mutex_unlock(&g_rawfile_mu);
  if (!val) return 9001004;
  *resultValue = val;
  return 0;
}

typedef struct {
  int32_t direction;
  char *locale;
  int32_t deviceType;
  int32_t screenDensity;
  int32_t colorMode;
  uint32_t mcc;
  uint32_t mnc;
  uint32_t reserved[20];
} OhosResMgrConfig;

_Static_assert(sizeof(OhosResMgrConfig) == 120 &&
                   offsetof(OhosResMgrConfig, locale) == 8 &&
                   offsetof(OhosResMgrConfig, screenDensity) == 20,
               "ResourceManager_Configuration ABI mismatch (resmgr_common.h)");

static int s_rm_get_configuration(const void *mgr_v, OhosResMgrConfig *cfg) {
  (void)mgr_v;
  if (!cfg) return 401;
  memset(cfg, 0, sizeof *cfg);
  cfg->direction = 0;       /* DIRECTION_VERTICAL */
  cfg->locale = strdup("zh-Hans-CN");
  cfg->deviceType = 0;      /* DEVICE_TYPE_PHONE */
  cfg->screenDensity = 480; /* SCREEN_XXLDPI */
  cfg->colorMode = 1;       /* COLOR_MODE_LIGHT */
  cfg->mcc = 460;
  cfg->mnc = 0;
  return 0;
}

static void s_rm_release_configuration(OhosResMgrConfig *cfg) {
  if (!cfg) return;
  free(cfg->locale);
  cfg->locale = NULL;
}

typedef struct { char root[1024]; } NativeResMgr;
typedef struct {
  int fd;
  int64_t size;
  int64_t pos;
} OhosRawFile;

typedef struct {
  char **names;
  int count;
} OhosRawDir;

typedef struct {
  int fd;
  long start;
  long length;
} OhosRawFileDesc;

typedef struct {
  int fd;
  int64_t start;
  int64_t length;
} OhosRawFileDesc64;

static NativeResMgr *s_rm_init(ohos_napi_env env, ohos_napi_value jsResMgr) {
  (void)env; (void)jsResMgr;
  NativeResMgr *m = calloc(1, sizeof *m);
  if (!m) return NULL;
  pthread_mutex_lock(&g_rawfile_mu);
  strlcpy(m->root, g_rawfile_root, sizeof m->root);
  pthread_mutex_unlock(&g_rawfile_mu);
  return m;
}
static void s_rm_release(NativeResMgr *m) { free(m); }

static OhosRawFile *s_rm_open_rawfile(const NativeResMgr *m, const char *filename) {
  if (!filename || !filename[0]) return NULL;
  char full[1280];
  const char *root = m ? m->root : g_rawfile_root;
  snprintf(full, sizeof full, "%s/%s", root, filename);
  int fd = open(full, O_RDONLY);
  if (fd < 0) {
    /* 跨模块兜底扫描兄弟模块的 resources/rawfile/<filename> */
    pthread_mutex_lock(&g_rawfile_mu);
    res_ensure_index_locked(root);
    for (size_t i = 0; i < g_res_mod_count && fd < 0; i++) {
      snprintf(full, sizeof full, "%s/resources/rawfile/%s", g_res_mod_dirs[i], filename);
      fd = open(full, O_RDONLY);
    }
    pthread_mutex_unlock(&g_rawfile_mu);
  }
  if (fd < 0) return NULL;
  struct stat st;
  if (fstat(fd, &st) != 0 || S_ISDIR(st.st_mode)) {
    close(fd);
    return NULL;
  }
  OhosRawFile *rf = calloc(1, sizeof *rf);
  rf->fd = fd;
  rf->size = (int64_t)st.st_size;
  rf->pos = 0;
  return rf;
}
static void s_rm_close_rawfile(OhosRawFile *rf) {
  if (!rf) return;
  if (rf->fd >= 0) close(rf->fd);
  free(rf);
}
static int64_t s_rm_read_rawfile64(const OhosRawFile *rf_c, void *buf, int64_t length) {
  OhosRawFile *rf = (OhosRawFile *)rf_c;
  if (!rf || !buf || length <= 0) return 0;
  ssize_t n = pread(rf->fd, buf, (size_t)length, (off_t)rf->pos);
  if (n > 0) rf->pos += n;
  return n > 0 ? (int64_t)n : 0;
}
static int s_rm_read_rawfile(const OhosRawFile *rf, void *buf, size_t length) {
  return (int)s_rm_read_rawfile64(rf, buf, (int64_t)length);
}
static int s_rm_seek_rawfile64(const OhosRawFile *rf_c, int64_t offset, int whence) {
  OhosRawFile *rf = (OhosRawFile *)rf_c;
  if (!rf) return -1;
  int64_t npos = rf->pos;
  if (whence == SEEK_SET) npos = offset;
  else if (whence == SEEK_CUR) npos = rf->pos + offset;
  else if (whence == SEEK_END) npos = rf->size + offset;
  else return -1;
  if (npos < 0 || npos > rf->size) return -1;
  rf->pos = npos;
  return 0;
}
static int s_rm_seek_rawfile(const OhosRawFile *rf, long offset, int whence) {
  return s_rm_seek_rawfile64(rf, (int64_t)offset, whence);
}
static int64_t s_rm_get_size64(OhosRawFile *rf) { return rf ? rf->size : 0; }
static long s_rm_get_size(OhosRawFile *rf) { return rf ? (long)rf->size : 0; }
static int64_t s_rm_get_rem64(const OhosRawFile *rf) { return rf ? (rf->size - rf->pos) : 0; }
static long s_rm_get_rem(const OhosRawFile *rf) { return rf ? (long)(rf->size - rf->pos) : 0; }
static int64_t s_rm_get_offset64(const OhosRawFile *rf) { return rf ? rf->pos : 0; }
static long s_rm_get_offset(const OhosRawFile *rf) { return rf ? (long)rf->pos : 0; }
static bool s_rm_get_fd(const OhosRawFile *rf, OhosRawFileDesc *desc) {
  if (!rf || !desc) return false;
  desc->fd = dup(rf->fd);
  desc->start = 0;
  desc->length = (long)rf->size;
  return desc->fd >= 0;
}
static bool s_rm_release_fd(const OhosRawFileDesc *desc) {
  if (!desc || desc->fd < 0) return false;
  return close(desc->fd) == 0;
}
static bool s_rm_get_fd64(const OhosRawFile *rf, OhosRawFileDesc64 *desc) {
  if (!rf || !desc) return false;
  desc->fd = dup(rf->fd);
  desc->start = 0;
  desc->length = rf->size;
  return desc->fd >= 0;
}
static bool s_rm_release_fd64(const OhosRawFileDesc64 *desc) {
  if (!desc || desc->fd < 0) return false;
  return close(desc->fd) == 0;
}
static bool s_rm_is_rawdir(const NativeResMgr *m, const char *path) {
  char full[1280];
  snprintf(full, sizeof full, "%s/%s", m ? m->root : g_rawfile_root, path ? path : "");
  struct stat st;
  return stat(full, &st) == 0 && S_ISDIR(st.st_mode);
}
static OhosRawDir *s_rm_open_rawdir(const NativeResMgr *m, const char *dirName) {
  char full[1280];
  snprintf(full, sizeof full, "%s/%s", m ? m->root : g_rawfile_root, dirName ? dirName : "");
  DIR *d = opendir(full);
  if (!d) return NULL;
  OhosRawDir *rd = calloc(1, sizeof *rd);
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL) {
    if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
    char **grown = realloc(rd->names, (size_t)(rd->count + 1) * sizeof(char *));
    if (!grown) break;
    rd->names = grown;
    rd->names[rd->count++] = strdup(ent->d_name);
  }
  closedir(d);
  return rd;
}
static int s_rm_get_count(OhosRawDir *rd) { return rd ? rd->count : 0; }
static const char *s_rm_get_name(OhosRawDir *rd, int idx) {
  return (rd && idx >= 0 && idx < rd->count) ? rd->names[idx] : NULL;
}
static bool s_rm_add_resource(const NativeResMgr *m, const char *path) {
  (void)m; (void)path;
  return true;
}

static void s_rm_close_rawdir(OhosRawDir *rd) {
  if (!rd) return;
  for (int i = 0; i < rd->count; i++) free(rd->names[i]);
  free(rd->names);
  free(rd);
}

/* --------------------------------------------------------------------------
 * 4.5 macOS libuv.dylib 跨 ABI 尺寸安全代理层 (Shadow uv_loop_t / uv_poll/tcp/pipe/udp)
 *     OHOS ARM64: uv_loop_t=848B vs macOS libuv.dylib=1072B (+224B 堆/栈写爆!)
 *     OHOS ARM64: uv_poll=160/168, uv_tcp=248/264, uv_pipe=264/280, uv_udp=216/224
 *     uv_async(128)/uv_timer(152)/uv_idle(120>=96)/uv_prepare(120)/uv_check(120)/uv_work(128)
 *     尺寸均安全，直接将第 1 参数 loop 映射为真实宿主 host_loop 零损执行真 libuv 事件循环！
 * -------------------------------------------------------------------------- */
#ifdef __APPLE__
typedef struct UvLoopMapNode {
  void *elf_loop;
  void *host_loop;
  int pending_works;
  struct UvLoopMapNode *next;
} UvLoopMapNode;

typedef struct UvHandleMapNode {
  void *elf_handle;
  void *host_handle;
  int inited;
  void (*elf_close_cb)(void *);
  void (*elf_alloc_cb)(void *, size_t, void *);
  void (*elf_read_cb)(void *, ssize_t, const void *);
  void (*elf_poll_cb)(void *, int, int);
  struct UvHandleMapNode *next;
} UvHandleMapNode;

typedef struct ShadowUvWork {
  void *host_req;
  void *elf_req;
  void *elf_loop;
  void (*work_cb)(void *);
  void (*after_cb)(void *, int);
  struct ShadowUvWork *next;
} ShadowUvWork;

static pthread_mutex_t g_uv_map_mu = PTHREAD_MUTEX_INITIALIZER;
static UvLoopMapNode *g_uv_loop_map = NULL;
static UvHandleMapNode *g_uv_handle_map = NULL;
static ShadowUvWork *g_uv_work_map = NULL;

static void *uv_host_sym(const char *sym) {
  pthread_mutex_lock(&g_napi_mu);
  void *huv = g_host_uv_dylib;
  int is_def = g_host_napi_is_default;
  pthread_mutex_unlock(&g_napi_mu);
  if (huv) return dlsym(huv, sym);
  if (is_def) return dlsym(RTLD_DEFAULT, sym);
  return NULL;
}

static void *uv_resolve_loop(void *elf_loop) {
  if (!elf_loop) return NULL;
  pthread_mutex_lock(&g_uv_map_mu);
  for (UvLoopMapNode *n = g_uv_loop_map; n; n = n->next) {
    if (n->elf_loop == elf_loop) {
      void *hl = n->host_loop;
      /* 同步 offset 0 的 loop->data，保持 ELF 侧直接写 loop->data 对宿主可见 */
      *(void **)hl = *(void **)elf_loop;
      pthread_mutex_unlock(&g_uv_map_mu);
      return hl;
    }
  }
  pthread_mutex_unlock(&g_uv_map_mu);
  return elf_loop;
}

static void *uv_resolve_handle(void *elf_h) {
  if (!elf_h) return NULL;
  pthread_mutex_lock(&g_uv_map_mu);
  for (UvHandleMapNode *n = g_uv_handle_map; n; n = n->next) {
    if (n->elf_handle == elf_h) {
      void *hh = n->host_handle;
      *(void **)hh = *(void **)elf_h;
      pthread_mutex_unlock(&g_uv_map_mu);
      return hh;
    }
  }
  pthread_mutex_unlock(&g_uv_map_mu);
  return elf_h;
}

static void uv_register_shadow_handle(void *elf_h, void *hh) {
  if (!elf_h || !hh) return;
  pthread_mutex_lock(&g_uv_map_mu);
  for (UvHandleMapNode *n = g_uv_handle_map; n; n = n->next) {
    if (n->elf_handle == elf_h) {
      /* 不直接 free 旧 host_handle，防止多线程下正在执行的回调 UAF */
      n->host_handle = hh;
      n->inited = 1;
      n->elf_close_cb = NULL;
      n->elf_alloc_cb = NULL;
      n->elf_read_cb = NULL;
      n->elf_poll_cb = NULL;
      pthread_mutex_unlock(&g_uv_map_mu);
      return;
    }
  }
  UvHandleMapNode *node = calloc(1, sizeof *node);
  if (node) {
    node->elf_handle = elf_h;
    node->host_handle = hh;
    node->inited = 1;
    node->next = g_uv_handle_map;
    g_uv_handle_map = node;
  }
  pthread_mutex_unlock(&g_uv_map_mu);
}

static int w_uv_loop_init(void *elf_loop) {
  if (!elf_loop) return -22;
  int (*fn)(void *) = (int (*)(void *))uv_host_sym("uv_loop_init");
  if (!fn) {
    int (*fb)(void *) = (int (*)(void *))ohos_ndk_stubs_lookup("uv_loop_init");
    return fb ? fb(elf_loop) : 0;
  }
  size_t (*sz_fn)(void) = (size_t (*)(void))uv_host_sym("uv_loop_size");
  size_t hsz = sz_fn ? sz_fn() : 2048;
  if (hsz < 2048) hsz = 2048;
  void *hl = calloc(1, hsz);
  if (!hl) return -12;
  /* 仅清零安全范围（不超出 OHOS 848B uv_loop_t），彻底防止踩爆相邻对象 */
  memset(elf_loop, 0, 848);
  int r = fn(hl);
  if (r != 0) {
    free(hl);
    return r;
  }
  pthread_mutex_lock(&g_uv_map_mu);
  for (UvLoopMapNode *n = g_uv_loop_map; n; n = n->next) {
    if (n->elf_loop == elf_loop) {
      free(n->host_loop);
      n->host_loop = hl;
      pthread_mutex_unlock(&g_uv_map_mu);
      return 0;
    }
  }
  UvLoopMapNode *node = calloc(1, sizeof *node);
  if (node) {
    node->elf_loop = elf_loop;
    node->host_loop = hl;
    node->next = g_uv_loop_map;
    g_uv_loop_map = node;
  }
  pthread_mutex_unlock(&g_uv_map_mu);
  return 0;
}

static int w_uv_loop_close(void *elf_loop) {
  if (!elf_loop) return -22;
  int (*fn)(void *) = (int (*)(void *))uv_host_sym("uv_loop_close");
  if (!fn) return 0;
  pthread_mutex_lock(&g_uv_map_mu);
  for (UvLoopMapNode *n = g_uv_loop_map; n; n = n->next) {
    if (n->elf_loop == elf_loop && n->pending_works > 0) {
      pthread_mutex_unlock(&g_uv_map_mu);
      return -16; /* UV_EBUSY：仍有活跃 uv_queue_work 任务，严禁销毁 wq_mutex */
    }
  }
  pthread_mutex_unlock(&g_uv_map_mu);
  void *hl = uv_resolve_loop(elf_loop);
  int r = fn(hl);
  if (r == 0 && hl != elf_loop) {
    pthread_mutex_lock(&g_uv_map_mu);
    for (UvLoopMapNode **pp = &g_uv_loop_map; *pp; pp = &(*pp)->next) {
      if ((*pp)->elf_loop == elf_loop) {
        UvLoopMapNode *dead = *pp;
        *pp = dead->next;
        free(dead->host_loop);
        free(dead);
        break;
      }
    }
    pthread_mutex_unlock(&g_uv_map_mu);
  }
  return r;
}

static void w_uv_loop_delete(void *elf_loop) {
  if (!elf_loop) return;
  void (*fn)(void *) = (void (*)(void *))uv_host_sym("uv_loop_delete");
  if (!fn) {
    void (*fb)(void *) = (void (*)(void *))ohos_ndk_stubs_lookup("uv_loop_delete");
    if (fb) fb(elf_loop);
    return;
  }
  void *hl = uv_resolve_loop(elf_loop);
  if (hl != elf_loop) {
    (void)w_uv_loop_close(elf_loop);
    free(elf_loop);
    return;
  }
  fn(hl);
}

static int w_uv_run(void *loop, int mode) {
  int (*fn)(void *, int) = (int (*)(void *, int))uv_host_sym("uv_run");
  return fn ? fn(uv_resolve_loop(loop), mode) : 0;
}
static void w_uv_stop(void *loop) {
  void (*fn)(void *) = (void (*)(void *))uv_host_sym("uv_stop");
  if (fn) fn(uv_resolve_loop(loop));
}
static int w_uv_loop_alive(const void *loop) {
  int (*fn)(const void *) = (int (*)(const void *))uv_host_sym("uv_loop_alive");
  return fn ? fn(uv_resolve_loop((void *)loop)) : 0;
}
static uint64_t w_uv_now(const void *loop) {
  uint64_t (*fn)(const void *) = (uint64_t (*)(const void *))uv_host_sym("uv_now");
  if (fn) return fn(uv_resolve_loop((void *)loop));
  uint64_t (*fb)(const void *) = (uint64_t (*)(const void *))ohos_ndk_stubs_lookup("uv_now");
  return fb ? fb(loop) : 0;
}
static void w_uv_update_time(void *loop) {
  void (*fn)(void *) = (void (*)(void *))uv_host_sym("uv_update_time");
  if (fn) fn(uv_resolve_loop(loop));
}
static int w_uv_backend_fd(const void *loop) {
  int (*fn)(const void *) = (int (*)(const void *))uv_host_sym("uv_backend_fd");
  return fn ? fn(uv_resolve_loop((void *)loop)) : -1;
}
static int w_uv_backend_timeout(const void *loop) {
  int (*fn)(const void *) = (int (*)(const void *))uv_host_sym("uv_backend_timeout");
  return fn ? fn(uv_resolve_loop((void *)loop)) : 0;
}
static void w_uv_walk(void *loop, void *cb, void *arg) {
  void (*fn)(void *, void *, void *) = (void (*)(void *, void *, void *))uv_host_sym("uv_walk");
  if (fn) fn(uv_resolve_loop(loop), cb, arg);
}
static void w_uv_loop_set_data(void *loop, void *data) {
  if (!loop) return;
  *(void **)loop = data;
  void *hl = uv_resolve_loop(loop);
  if (hl != loop) *(void **)hl = data;
}
static void *w_uv_loop_get_data(const void *loop) {
  return loop ? *(void *const *)loop : NULL;
}
static int w_uv_async_init(void *loop, void *async, void *cb) {
  int (*fn)(void *, void *, void *) = (int (*)(void *, void *, void *))uv_host_sym("uv_async_init");
  return fn ? fn(uv_resolve_loop(loop), async, cb) : 0;
}
static int w_uv_timer_init(void *loop, void *handle) {
  int (*fn)(void *, void *) = (int (*)(void *, void *))uv_host_sym("uv_timer_init");
  return fn ? fn(uv_resolve_loop(loop), handle) : 0;
}
static int w_uv_idle_init(void *loop, void *handle) {
  int (*fn)(void *, void *) = (int (*)(void *, void *))uv_host_sym("uv_idle_init");
  return fn ? fn(uv_resolve_loop(loop), handle) : 0;
}
static int w_uv_prepare_init(void *loop, void *handle) {
  int (*fn)(void *, void *) = (int (*)(void *, void *))uv_host_sym("uv_prepare_init");
  return fn ? fn(uv_resolve_loop(loop), handle) : 0;
}
static int w_uv_check_init(void *loop, void *handle) {
  int (*fn)(void *, void *) = (int (*)(void *, void *))uv_host_sym("uv_check_init");
  return fn ? fn(uv_resolve_loop(loop), handle) : 0;
}
static int w_uv_signal_init(void *loop, void *handle) {
  int (*fn)(void *, void *) = (int (*)(void *, void *))uv_host_sym("uv_signal_init");
  return fn ? fn(uv_resolve_loop(loop), handle) : 0;
}
static void uv_shadow_work_cb(void *host_req) {
  ShadowUvWork *sw = host_req ? *(ShadowUvWork **)host_req : NULL;
  if (!sw) return;
  if (sw->work_cb) sw->work_cb(sw->elf_req);
}

static void uv_shadow_after_work_cb(void *host_req, int status) {
  ShadowUvWork *sw = host_req ? *(ShadowUvWork **)host_req : NULL;
  if (!sw) return;
  pthread_mutex_lock(&g_uv_map_mu);
  for (ShadowUvWork **pp = &g_uv_work_map; *pp; pp = &(*pp)->next) {
    if (*pp == sw) {
      *pp = sw->next;
      break;
    }
  }
  for (UvLoopMapNode *n = g_uv_loop_map; n; n = n->next) {
    if (n->elf_loop == sw->elf_loop && n->pending_works > 0) {
      n->pending_works--;
      break;
    }
  }
  pthread_mutex_unlock(&g_uv_map_mu);
  void *elf_req = sw->elf_req;
  void (*after_cb)(void *, int) = sw->after_cb;
  free(sw->host_req);
  free(sw);
  if (after_cb) after_cb(elf_req, status);
}

static int w_uv_queue_work(void *loop, void *req, void *work_cb, void *after_cb) {
  int (*fn)(void *, void *, void *, void *) =
      (int (*)(void *, void *, void *, void *))uv_host_sym("uv_queue_work");
  if (!fn) {
    int (*fb)(void *, void *, void *, void *) =
        (int (*)(void *, void *, void *, void *))ohos_ndk_stubs_lookup("uv_queue_work");
    return fb ? fb(loop, req, work_cb, after_cb) : 0;
  }
  if (!loop || !req) return -22;
  void *hl = uv_resolve_loop(loop);
  void *hreq = calloc(1, 512);
  ShadowUvWork *sw = (ShadowUvWork *)calloc(1, sizeof *sw);
  if (!hreq || !sw) {
    free(hreq);
    free(sw);
    return -12;
  }
  sw->host_req = hreq;
  sw->elf_req = req;
  sw->elf_loop = loop;
  sw->work_cb = (void (*)(void *))work_cb;
  sw->after_cb = (void (*)(void *, int))after_cb;
  *(void **)hreq = sw;

  pthread_mutex_lock(&g_uv_map_mu);
  sw->next = g_uv_work_map;
  g_uv_work_map = sw;
  for (UvLoopMapNode *n = g_uv_loop_map; n; n = n->next) {
    if (n->elf_loop == loop) {
      n->pending_works++;
      break;
    }
  }
  pthread_mutex_unlock(&g_uv_map_mu);

  int rc = fn(hl, hreq, (void *)uv_shadow_work_cb, (void *)uv_shadow_after_work_cb);
  if (rc != 0) {
    pthread_mutex_lock(&g_uv_map_mu);
    for (ShadowUvWork **pp = &g_uv_work_map; *pp; pp = &(*pp)->next) {
      if (*pp == sw) {
        *pp = sw->next;
        break;
      }
    }
    for (UvLoopMapNode *n = g_uv_loop_map; n; n = n->next) {
      if (n->elf_loop == loop && n->pending_works > 0) {
        n->pending_works--;
        break;
      }
    }
    pthread_mutex_unlock(&g_uv_map_mu);
    free(hreq);
    free(sw);
  }
  return rc;
}

static int w_uv_queue_work_with_qos(void *loop, void *req, void *work_cb, void *after_cb, int qos) {
  (void)qos;
  return w_uv_queue_work(loop, req, work_cb, after_cb);
}
static int w_uv_queue_work_ordered(void *loop, void *req, void *work_cb, void *after_cb) {
  return w_uv_queue_work(loop, req, work_cb, after_cb);
}
static int w_uv_queue_work_internal(void *loop, void *req, void *work_cb, void *after_cb,
                                    const char *name) {
  (void)name;
  return w_uv_queue_work(loop, req, work_cb, after_cb);
}
static int w_uv_queue_work_with_qos_internal(void *loop, void *req, void *work_cb, void *after_cb,
                                             int qos, const char *name) {
  (void)qos;
  (void)name;
  return w_uv_queue_work(loop, req, work_cb, after_cb);
}

/* Linux sockaddr -> Darwin sockaddr（兼容 uv_tcp_connect/bind / uv_udp_bind/send） */
static const struct sockaddr *uv_linux_sa_to_darwin(const void *lsa, struct sockaddr_storage *dst) {
  if (!lsa) return NULL;
  memset(dst, 0, sizeof *dst);
  uint16_t fam = 0;
  memcpy(&fam, lsa, 2);
  if (fam == 2 /* Linux AF_INET */) {
    struct sockaddr_in *in = (struct sockaddr_in *)dst;
    in->sin_len = sizeof(struct sockaddr_in);
    in->sin_family = AF_INET;
    memcpy((char *)in + 2, (const char *)lsa + 2, sizeof(struct sockaddr_in) - 2);
    return (const struct sockaddr *)dst;
  }
  if (fam == 10 /* Linux AF_INET6 */) {
    struct sockaddr_in6 *in6 = (struct sockaddr_in6 *)dst;
    in6->sin6_len = sizeof(struct sockaddr_in6);
    in6->sin6_family = AF_INET6;
    memcpy((char *)in6 + 2, (const char *)lsa + 2, sizeof(struct sockaddr_in6) - 2);
    return (const struct sockaddr *)dst;
  }
  /* 已是 Darwin 格式（例如来自宿主 uv_ip4_addr/uv_ip6_addr）直接透传 */
  return (const struct sockaddr *)lsa;
}

static int uv_trace_on(void) {
  static int t = -1;
  if (t < 0) {
    const char *e = getenv("HAPSIM_UV_TRACE");
    t = (e && e[0] == '1') ? 1 : 0;
  }
  return t;
}

/* uv_getaddrinfo / uv_freeaddrinfo：走 musl_net Linux-ABI getaddrinfo + Shadow uv_work 投递 */
typedef struct {
  void *elf_req;
  void (*cb)(void *, int, void *);
  char *node;
  char *service;
  int has_hints;
  uint8_t hints_raw[64];
  void *res_ai;
  int status;
} ShadowUvGai;

static void uv_shadow_gai_work(void *dummy_req) {
  ShadowUvGai *g = dummy_req ? *(ShadowUvGai **)dummy_req : NULL;
  if (!g) return;
  int (*gai_fn)(const char *, const char *, const void *, void **) =
      (int (*)(const char *, const char *, const void *, void **))ohos_musl_lookup("getaddrinfo");
  if (!gai_fn) {
    g->status = -3008; /* UV_ENOENT */
    return;
  }
  int rc = gai_fn(g->node, g->service, g->has_hints ? g->hints_raw : NULL, &g->res_ai);
  g->status = (rc == 0) ? 0 : -3008;
}

static void uv_shadow_gai_after(void *dummy_req, int status) {
  ShadowUvGai *g = dummy_req ? *(ShadowUvGai **)dummy_req : NULL;
  free(dummy_req);
  if (!g) return;
  void *elf_req = g->elf_req;
  void (*cb)(void *, int, void *) = g->cb;
  void *res = g->res_ai;
  int st = (status != 0) ? status : g->status;
  if (uv_trace_on()) {
    fprintf(stderr, "[hapsim-uv] gai_cb(node=%s svc=%s status=%d res=%p)\n",
            g->node ? g->node : "(null)", g->service ? g->service : "(null)", st, res);
  }
  free(g->node);
  free(g->service);
  free(g);
  if (cb) cb(elf_req, st, res);
}

static int w_uv_getaddrinfo(void *loop, void *req, void (*cb)(void *, int, void *),
                            const char *node, const char *service, const void *hints) {
  if (!loop || !req || (!node && !service)) return -22;
  int (*gai_fn)(const char *, const char *, const void *, void **) =
      (int (*)(const char *, const char *, const void *, void **))ohos_musl_lookup("getaddrinfo");
  if (!cb) {
    /* 同步模式：将 res 写入 uv_getaddrinfo_t->addrinfo（offset 0x70） */
    void *res = NULL;
    int rc = gai_fn ? gai_fn(node, service, hints, &res) : -1;
    if (rc == 0) *(void **)((char *)req + 0x70) = res;
    return rc == 0 ? 0 : -3008;
  }
  ShadowUvGai *g = (ShadowUvGai *)calloc(1, sizeof *g);
  void **dummy_req = (void **)calloc(1, 16);
  if (!g || !dummy_req) {
    free(g);
    free(dummy_req);
    return -12;
  }
  g->elf_req = req;
  g->cb = cb;
  g->node = node ? strdup(node) : NULL;
  g->service = service ? strdup(service) : NULL;
  if (hints) {
    memcpy(g->hints_raw, hints, 48);
    g->has_hints = 1;
  }
  *dummy_req = g;
  int rc = w_uv_queue_work(loop, dummy_req, (void *)uv_shadow_gai_work, (void *)uv_shadow_gai_after);
  if (rc != 0) {
    free(g->node);
    free(g->service);
    free(g);
    free(dummy_req);
  }
  return rc;
}

static void w_uv_freeaddrinfo(void *ai) {
  if (!ai) return;
  void (*fai_fn)(void *) = (void (*)(void *))ohos_musl_lookup("freeaddrinfo");
  if (fai_fn) fai_fn(ai);
}

/* uv_fs_* 异步/同步代理：经 ohos_map_path + musl syscall 执行，避免全 0 elf_loop 进宿主 worker 崩
 * 覆盖 libwemagic_common.so / 微信小程序&小游戏完整文件系统操作与 uv_stat_t 精准布局 */
typedef struct {
  int64_t tv_sec;
  int64_t tv_nsec;
} OhosUvTimespec;

typedef struct {
  uint64_t st_dev;
  uint64_t st_mode;
  uint64_t st_nlink;
  uint64_t st_uid;
  uint64_t st_gid;
  uint64_t st_rdev;
  uint64_t st_ino;
  uint64_t st_size;
  uint64_t st_blksize;
  uint64_t st_blocks;
  uint64_t st_flags;
  uint64_t st_gen;
  OhosUvTimespec st_atim;
  OhosUvTimespec st_mtim;
  OhosUvTimespec st_ctim;
  OhosUvTimespec st_birthtim;
} OhosUvStat;
_Static_assert(offsetof(OhosUvStat, st_mode) == 0x08 &&
                   offsetof(OhosUvStat, st_size) == 0x38 &&
                   offsetof(OhosUvStat, st_atim) == 0x60 &&
                   offsetof(OhosUvStat, st_mtim) == 0x70 &&
                   offsetof(OhosUvStat, st_ctim) == 0x80 &&
                   sizeof(OhosUvStat) == 160,
               "uv_stat_t ABI mismatch");

#define OHOS_UV_SCANDIR_MAGIC 0x55565344u
typedef struct {
  const char *name;
  int type;
} OhosUvDirent;

typedef struct OhosUvScandirBuf {
  uint32_t magic;
  void *elf_req;
  size_t count;
  size_t pos;
  char **names;
  int *types;
  struct OhosUvScandirBuf *next;
} OhosUvScandirBuf;

static pthread_mutex_t g_uv_scandir_mu = PTHREAD_MUTEX_INITIALIZER;
static OhosUvScandirBuf *g_uv_scandir_head = NULL;

static void ohos_uv_scandir_free_buf(OhosUvScandirBuf *sb) {
  if (!sb) return;
  sb->magic = 0;
  for (size_t i = 0; i < sb->count; i++) free(sb->names[i]);
  free(sb->names);
  free(sb->types);
  free(sb);
}

static void ohos_uv_scandir_register(void *elf_req, OhosUvScandirBuf *sb) {
  if (!elf_req || !sb) return;
  OhosUvScandirBuf *old = NULL;
  pthread_mutex_lock(&g_uv_scandir_mu);
  OhosUvScandirBuf **pp = &g_uv_scandir_head;
  while (*pp) {
    if ((*pp)->elf_req == elf_req) {
      old = *pp;
      *pp = old->next;
      break;
    }
    pp = &(*pp)->next;
  }
  sb->elf_req = elf_req;
  sb->next = g_uv_scandir_head;
  g_uv_scandir_head = sb;
  pthread_mutex_unlock(&g_uv_scandir_mu);
  if (old) ohos_uv_scandir_free_buf(old);
}

static OhosUvScandirBuf *ohos_uv_scandir_find_locked(const void *elf_req) {
  for (OhosUvScandirBuf *p = g_uv_scandir_head; p; p = p->next) {
    if (p->elf_req == elf_req && p->magic == OHOS_UV_SCANDIR_MAGIC) return p;
  }
  return NULL;
}

static OhosUvScandirBuf *ohos_uv_scandir_take(void *elf_req) {
  if (!elf_req) return NULL;
  OhosUvScandirBuf *found = NULL;
  pthread_mutex_lock(&g_uv_scandir_mu);
  OhosUvScandirBuf **pp = &g_uv_scandir_head;
  while (*pp) {
    if ((*pp)->elf_req == elf_req) {
      found = *pp;
      *pp = found->next;
      found->next = NULL;
      break;
    }
    pp = &(*pp)->next;
  }
  pthread_mutex_unlock(&g_uv_scandir_mu);
  return found;
}

static void ohos_fill_uv_stat(const struct stat *st, OhosUvStat *out) {
  memset(out, 0, sizeof *out);
  out->st_dev = (uint64_t)st->st_dev;
  out->st_mode = (uint64_t)st->st_mode;
  out->st_nlink = (uint64_t)st->st_nlink;
  out->st_uid = (uint64_t)st->st_uid;
  out->st_gid = (uint64_t)st->st_gid;
  out->st_rdev = (uint64_t)st->st_rdev;
  out->st_ino = (uint64_t)st->st_ino;
  out->st_size = (uint64_t)st->st_size;
  out->st_blksize = (uint64_t)st->st_blksize;
  out->st_blocks = (uint64_t)st->st_blocks;
#ifdef __APPLE__
  out->st_flags = (uint64_t)st->st_flags;
  out->st_gen = (uint64_t)st->st_gen;
  out->st_atim.tv_sec = (int64_t)st->st_atimespec.tv_sec;
  out->st_atim.tv_nsec = (int64_t)st->st_atimespec.tv_nsec;
  out->st_mtim.tv_sec = (int64_t)st->st_mtimespec.tv_sec;
  out->st_mtim.tv_nsec = (int64_t)st->st_mtimespec.tv_nsec;
  out->st_ctim.tv_sec = (int64_t)st->st_ctimespec.tv_sec;
  out->st_ctim.tv_nsec = (int64_t)st->st_ctimespec.tv_nsec;
  out->st_birthtim.tv_sec = (int64_t)st->st_birthtimespec.tv_sec;
  out->st_birthtim.tv_nsec = (int64_t)st->st_birthtimespec.tv_nsec;
#else
  out->st_atim.tv_sec = (int64_t)st->st_atim.tv_sec;
  out->st_atim.tv_nsec = (int64_t)st->st_atim.tv_nsec;
  out->st_mtim.tv_sec = (int64_t)st->st_mtim.tv_sec;
  out->st_mtim.tv_nsec = (int64_t)st->st_mtim.tv_nsec;
  out->st_ctim.tv_sec = (int64_t)st->st_ctim.tv_sec;
  out->st_ctim.tv_nsec = (int64_t)st->st_ctim.tv_nsec;
  out->st_birthtim = out->st_ctim;
#endif
}

typedef struct {
  void *elf_req;
  void (*cb)(void *);
  int op; /* 1=open, 2=read, 3=write, 4=close, 5=unlink, 6=mkdir,
           * 7=stat, 8=lstat, 9=fstat, 10=access, 11=rmdir, 12=rename,
           * 13=ftruncate, 14=fchmod, 15=copyfile, 16=scandir */
  char *path;
  char *path2;
  int flags;
  int mode;
  int fd;
  int64_t offset;
  struct { char *base; size_t len; } bufs[8];
  unsigned int nbufs;
  ssize_t result;
} ShadowUvFs;

static void uv_fs_exec_op(ShadowUvFs *f) {
  ssize_t res = -22;
  if (f->op == 1) { /* open */
    /* s_open 按固定 3 参接收 (path, flags, mode)；macOS ARM64 下严禁强转为 variadic(...)
     * 否则 mode 会被压栈而 s_open 从随机 x2 寄存器读到垃圾权限（如 0000 / 0751） */
    int (*open_fn)(const char *, int, int) = (int (*)(const char *, int, int))ohos_musl_lookup("open");
    int mode = f->mode;
    if ((f->flags & 0100 /* L_O_CREAT */) && ((mode & ~07777) != 0 || (mode & 0777) == 0)) {
      mode = 0644;
    }
    int fd = open_fn ? open_fn(f->path ? f->path : "", f->flags, mode) : -1;
    res = (fd >= 0) ? (ssize_t)fd : -(ssize_t)(errno ? errno : 2);
  } else if (f->op == 2) { /* read */
    ssize_t total = 0;
    int64_t off = f->offset;
    for (unsigned int i = 0; i < f->nbufs; i++) {
      if (!f->bufs[i].base || !f->bufs[i].len) continue;
      ssize_t n = (off >= 0) ? pread(f->fd, f->bufs[i].base, f->bufs[i].len, (off_t)off)
                             : read(f->fd, f->bufs[i].base, f->bufs[i].len);
      if (n < 0) {
        if (total == 0) total = -(ssize_t)(errno ? errno : 5);
        break;
      }
      total += n;
      if (off >= 0) off += n;
      if ((size_t)n < f->bufs[i].len) break;
    }
    res = total;
  } else if (f->op == 3) { /* write */
    ssize_t total = 0;
    int64_t off = f->offset;
    for (unsigned int i = 0; i < f->nbufs; i++) {
      if (!f->bufs[i].base || !f->bufs[i].len) continue;
      ssize_t n = (off >= 0) ? pwrite(f->fd, f->bufs[i].base, f->bufs[i].len, (off_t)off)
                             : write(f->fd, f->bufs[i].base, f->bufs[i].len);
      if (n < 0) {
        if (total == 0) total = -(ssize_t)(errno ? errno : 5);
        break;
      }
      total += n;
      if (off >= 0) off += n;
    }
    res = total;
  } else if (f->op == 4) { /* close */
    int rc = close(f->fd);
    res = (rc == 0) ? 0 : -(ssize_t)(errno ? errno : 9);
  } else if (f->op == 5) { /* unlink */
    int (*ul_fn)(const char *) = (int (*)(const char *))ohos_musl_lookup("unlink");
    int rc = ul_fn ? ul_fn(f->path ? f->path : "") : -1;
    res = (rc == 0) ? 0 : -(ssize_t)(errno ? errno : 2);
  } else if (f->op == 6) { /* mkdir */
    int (*mk_fn)(const char *, mode_t) = (int (*)(const char *, mode_t))ohos_musl_lookup("mkdir");
    int rc = mk_fn ? mk_fn(f->path ? f->path : "", (mode_t)f->mode) : -1;
    res = (rc == 0) ? 0 : -(ssize_t)(errno ? errno : 2);
  } else if (f->op == 7 || f->op == 8 || f->op == 9) { /* stat / lstat / fstat */
    struct stat st;
    int rc = -1;
    if (f->op == 9) {
      rc = fstat(f->fd, &st);
    } else {
      char mapped[1024];
      ohos_map_path(f->path ? f->path : "", mapped, sizeof mapped);
      rc = (f->op == 8) ? lstat(mapped, &st) : stat(mapped, &st);
    }
    if (rc == 0) {
      if (f->elf_req) {
        OhosUvStat ust;
        ohos_fill_uv_stat(&st, &ust);
        memcpy((char *)f->elf_req + 0x70, &ust, sizeof ust);
      }
      res = 0;
    } else {
      res = -(ssize_t)(errno ? errno : 2);
    }
  } else if (f->op == 10) { /* access */
    char mapped[1024];
    ohos_map_path(f->path ? f->path : "", mapped, sizeof mapped);
    int rc = access(mapped, f->mode);
    res = (rc == 0) ? 0 : -(ssize_t)(errno ? errno : 2);
  } else if (f->op == 11) { /* rmdir */
    char mapped[1024];
    ohos_map_path(f->path ? f->path : "", mapped, sizeof mapped);
    int rc = rmdir(mapped);
    res = (rc == 0) ? 0 : -(ssize_t)(errno ? errno : 2);
  } else if (f->op == 12) { /* rename */
    char m1[1024], m2[1024];
    ohos_map_path(f->path ? f->path : "", m1, sizeof m1);
    ohos_map_path(f->path2 ? f->path2 : "", m2, sizeof m2);
    int rc = rename(m1, m2);
    res = (rc == 0) ? 0 : -(ssize_t)(errno ? errno : 2);
  } else if (f->op == 13) { /* ftruncate */
    int rc = ftruncate(f->fd, (off_t)f->offset);
    res = (rc == 0) ? 0 : -(ssize_t)(errno ? errno : 5);
  } else if (f->op == 14) { /* fchmod */
    int m = ((f->mode & ~07777) != 0 || (f->mode & 0777) == 0) ? 0644 : (f->mode & 07777);
    int rc = fchmod(f->fd, (mode_t)m);
    res = (rc == 0) ? 0 : -(ssize_t)(errno ? errno : 1);
  } else if (f->op == 15) { /* copyfile */
    char m1[1024], m2[1024];
    ohos_map_path(f->path ? f->path : "", m1, sizeof m1);
    ohos_map_path(f->path2 ? f->path2 : "", m2, sizeof m2);
    int sfd = open(m1, O_RDONLY);
    if (sfd < 0) {
      res = -(ssize_t)(errno ? errno : 2);
    } else {
      int oflags = O_WRONLY | O_CREAT | O_TRUNC;
      if (f->flags & 1 /* UV_FS_COPYFILE_EXCL */) oflags |= O_EXCL;
      int dfd = open(m2, oflags, 0644);
      if (dfd < 0) {
        res = -(ssize_t)(errno ? errno : 2);
      } else {
        uint8_t buf[16384];
        ssize_t n;
        int fail_err = 0;
        while ((n = read(sfd, buf, sizeof buf)) > 0) {
          ssize_t off = 0;
          while (off < n) {
            ssize_t w = write(dfd, buf + off, (size_t)(n - off));
            if (w <= 0) { fail_err = errno ? errno : 5; break; }
            off += w;
          }
          if (fail_err) break;
        }
        if (n < 0 && !fail_err) fail_err = errno ? errno : 5;
        close(dfd);
        res = fail_err ? -(ssize_t)fail_err : 0;
      }
      close(sfd);
    }
  } else if (f->op == 16) { /* scandir */
    char mapped[1024];
    ohos_map_path(f->path ? f->path : "", mapped, sizeof mapped);
    DIR *dir = opendir(mapped);
    if (!dir) {
      res = -(ssize_t)(errno ? errno : 2);
    } else {
      OhosUvScandirBuf *sb = (OhosUvScandirBuf *)calloc(1, sizeof *sb);
      size_t cap = 32;
      if (sb) {
        sb->magic = OHOS_UV_SCANDIR_MAGIC;
        sb->names = (char **)calloc(cap, sizeof(char *));
        sb->types = (int *)calloc(cap, sizeof(int));
      }
      struct dirent *de;
      while (sb && sb->names && sb->types && (de = readdir(dir)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (sb->count >= cap) {
          size_t ncap = cap * 2;
          char **nn = (char **)realloc(sb->names, ncap * sizeof(char *));
          int *nt = (int *)realloc(sb->types, ncap * sizeof(int));
          if (!nn || !nt) break;
          sb->names = nn;
          sb->types = nt;
          cap = ncap;
        }
        int utype = 0; /* UV_DIRENT_UNKNOWN */
        if (de->d_type == DT_REG) utype = 1;
        else if (de->d_type == DT_DIR) utype = 2;
        else if (de->d_type == DT_LNK) utype = 3;
        else if (de->d_type == DT_FIFO) utype = 4;
        else if (de->d_type == DT_SOCK) utype = 5;
        else if (de->d_type == DT_CHR) utype = 6;
        else if (de->d_type == DT_BLK) utype = 7;
        sb->names[sb->count] = strdup(de->d_name);
        sb->types[sb->count] = utype;
        sb->count++;
      }
      closedir(dir);
      if (f->elf_req && sb) {
        ohos_uv_scandir_register(f->elf_req, sb);
        *(void **)((char *)f->elf_req + 0x60) = sb;
      } else if (sb) {
        ohos_uv_scandir_free_buf(sb);
        sb = NULL;
      }
      res = sb ? (ssize_t)sb->count : -12;
    }
  }
  f->result = res;
  if (f->elf_req) {
    *(ssize_t *)((char *)f->elf_req + 0x58) = res;
  }
}

static void uv_shadow_fs_work(void *dummy_req) {
  ShadowUvFs *f = dummy_req ? *(ShadowUvFs **)dummy_req : NULL;
  if (f) uv_fs_exec_op(f);
}

static void uv_shadow_fs_after(void *dummy_req, int status) {
  (void)status;
  ShadowUvFs *f = dummy_req ? *(ShadowUvFs **)dummy_req : NULL;
  free(dummy_req);
  if (!f) return;
  void *elf_req = f->elf_req;
  void (*cb)(void *) = f->cb;
  free(f->path);
  free(f->path2);
  free(f);
  if (cb) cb(elf_req);
}

static int uv_fs_dispatch(void *loop, ShadowUvFs *f) {
  if (!f->cb || !loop) {
    uv_fs_exec_op(f);
    ssize_t res = f->result;
    free(f->path);
    free(f->path2);
    free(f);
    return (int)res;
  }
  void **dummy_req = (void **)calloc(1, 16);
  if (!dummy_req) {
    free(f->path);
    free(f->path2);
    free(f);
    return -12;
  }
  *dummy_req = f;
  int rc = w_uv_queue_work(loop, dummy_req, (void *)uv_shadow_fs_work, (void *)uv_shadow_fs_after);
  if (rc != 0) {
    free(f->path);
    free(f->path2);
    free(f);
    free(dummy_req);
  }
  return rc;
}

static int w_uv_fs_open(void *loop, void *req, const char *path, int flags, int mode, void (*cb)(void *)) {
  if (!req || !path) return -22;
  ShadowUvFs *f = (ShadowUvFs *)calloc(1, sizeof *f);
  if (!f) return -12;
  f->elf_req = req; f->cb = cb; f->op = 1; f->path = strdup(path); f->flags = flags; f->mode = mode;
  return uv_fs_dispatch(loop, f);
}
static int w_uv_fs_read(void *loop, void *req, int fd, const void *bufs, unsigned int nbufs,
                        int64_t offset, void (*cb)(void *)) {
  if (!req) return -22;
  ShadowUvFs *f = (ShadowUvFs *)calloc(1, sizeof *f);
  if (!f) return -12;
  f->elf_req = req; f->cb = cb; f->op = 2; f->fd = fd; f->offset = offset;
  f->nbufs = nbufs < 8 ? nbufs : 8;
  if (bufs && f->nbufs > 0) memcpy(f->bufs, bufs, f->nbufs * sizeof(f->bufs[0]));
  return uv_fs_dispatch(loop, f);
}
static int w_uv_fs_write(void *loop, void *req, int fd, const void *bufs, unsigned int nbufs,
                         int64_t offset, void (*cb)(void *)) {
  if (!req) return -22;
  ShadowUvFs *f = (ShadowUvFs *)calloc(1, sizeof *f);
  if (!f) return -12;
  f->elf_req = req; f->cb = cb; f->op = 3; f->fd = fd; f->offset = offset;
  f->nbufs = nbufs < 8 ? nbufs : 8;
  if (bufs && f->nbufs > 0) memcpy(f->bufs, bufs, f->nbufs * sizeof(f->bufs[0]));
  return uv_fs_dispatch(loop, f);
}
static int w_uv_fs_close(void *loop, void *req, int fd, void (*cb)(void *)) {
  if (!req) return -22;
  ShadowUvFs *f = (ShadowUvFs *)calloc(1, sizeof *f);
  if (!f) return -12;
  f->elf_req = req; f->cb = cb; f->op = 4; f->fd = fd;
  return uv_fs_dispatch(loop, f);
}
static int w_uv_fs_unlink(void *loop, void *req, const char *path, void (*cb)(void *)) {
  if (!req || !path) return -22;
  ShadowUvFs *f = (ShadowUvFs *)calloc(1, sizeof *f);
  if (!f) return -12;
  f->elf_req = req; f->cb = cb; f->op = 5; f->path = strdup(path);
  return uv_fs_dispatch(loop, f);
}
static int w_uv_fs_mkdir(void *loop, void *req, const char *path, int mode, void (*cb)(void *)) {
  if (!req || !path) return -22;
  ShadowUvFs *f = (ShadowUvFs *)calloc(1, sizeof *f);
  if (!f) return -12;
  f->elf_req = req; f->cb = cb; f->op = 6; f->path = strdup(path); f->mode = mode;
  return uv_fs_dispatch(loop, f);
}
static int w_uv_fs_stat(void *loop, void *req, const char *path, void (*cb)(void *)) {
  if (!req || !path) return -22;
  ShadowUvFs *f = (ShadowUvFs *)calloc(1, sizeof *f);
  if (!f) return -12;
  f->elf_req = req; f->cb = cb; f->op = 7; f->path = strdup(path);
  return uv_fs_dispatch(loop, f);
}
static int w_uv_fs_lstat(void *loop, void *req, const char *path, void (*cb)(void *)) {
  if (!req || !path) return -22;
  ShadowUvFs *f = (ShadowUvFs *)calloc(1, sizeof *f);
  if (!f) return -12;
  f->elf_req = req; f->cb = cb; f->op = 8; f->path = strdup(path);
  return uv_fs_dispatch(loop, f);
}
static int w_uv_fs_fstat(void *loop, void *req, int fd, void (*cb)(void *)) {
  if (!req) return -22;
  ShadowUvFs *f = (ShadowUvFs *)calloc(1, sizeof *f);
  if (!f) return -12;
  f->elf_req = req; f->cb = cb; f->op = 9; f->fd = fd;
  return uv_fs_dispatch(loop, f);
}
static int w_uv_fs_access(void *loop, void *req, const char *path, int mode, void (*cb)(void *)) {
  if (!req || !path) return -22;
  ShadowUvFs *f = (ShadowUvFs *)calloc(1, sizeof *f);
  if (!f) return -12;
  f->elf_req = req; f->cb = cb; f->op = 10; f->path = strdup(path); f->mode = mode;
  return uv_fs_dispatch(loop, f);
}
static int w_uv_fs_rmdir(void *loop, void *req, const char *path, void (*cb)(void *)) {
  if (!req || !path) return -22;
  ShadowUvFs *f = (ShadowUvFs *)calloc(1, sizeof *f);
  if (!f) return -12;
  f->elf_req = req; f->cb = cb; f->op = 11; f->path = strdup(path);
  return uv_fs_dispatch(loop, f);
}
static int w_uv_fs_rename(void *loop, void *req, const char *path, const char *new_path, void (*cb)(void *)) {
  if (!req || !path || !new_path) return -22;
  ShadowUvFs *f = (ShadowUvFs *)calloc(1, sizeof *f);
  if (!f) return -12;
  f->elf_req = req; f->cb = cb; f->op = 12; f->path = strdup(path); f->path2 = strdup(new_path);
  return uv_fs_dispatch(loop, f);
}
static int w_uv_fs_ftruncate(void *loop, void *req, int fd, int64_t offset, void (*cb)(void *)) {
  if (!req) return -22;
  ShadowUvFs *f = (ShadowUvFs *)calloc(1, sizeof *f);
  if (!f) return -12;
  f->elf_req = req; f->cb = cb; f->op = 13; f->fd = fd; f->offset = offset;
  return uv_fs_dispatch(loop, f);
}
static int w_uv_fs_fchmod(void *loop, void *req, int fd, int mode, void (*cb)(void *)) {
  if (!req) return -22;
  ShadowUvFs *f = (ShadowUvFs *)calloc(1, sizeof *f);
  if (!f) return -12;
  f->elf_req = req; f->cb = cb; f->op = 14; f->fd = fd; f->mode = mode;
  return uv_fs_dispatch(loop, f);
}
static int w_uv_fs_copyfile(void *loop, void *req, const char *path, const char *new_path,
                            int flags, void (*cb)(void *)) {
  if (!req || !path || !new_path) return -22;
  ShadowUvFs *f = (ShadowUvFs *)calloc(1, sizeof *f);
  if (!f) return -12;
  f->elf_req = req; f->cb = cb; f->op = 15; f->path = strdup(path); f->path2 = strdup(new_path);
  f->flags = flags;
  return uv_fs_dispatch(loop, f);
}
static int w_uv_fs_scandir(void *loop, void *req, const char *path, int flags, void (*cb)(void *)) {
  if (!req || !path) return -22;
  ShadowUvFs *f = (ShadowUvFs *)calloc(1, sizeof *f);
  if (!f) return -12;
  f->elf_req = req; f->cb = cb; f->op = 16; f->path = strdup(path); f->flags = flags;
  return uv_fs_dispatch(loop, f);
}
static int w_uv_fs_scandir_next(void *req, OhosUvDirent *ent) {
  if (!req || !ent) return -22;
  pthread_mutex_lock(&g_uv_scandir_mu);
  OhosUvScandirBuf *sb = ohos_uv_scandir_find_locked(req);
  if (!sb || sb->pos >= sb->count) {
    pthread_mutex_unlock(&g_uv_scandir_mu);
    ent->name = NULL;
    ent->type = 0;
    return -4095; /* UV_EOF */
  }
  ent->name = sb->names[sb->pos];
  ent->type = sb->types[sb->pos];
  sb->pos++;
  pthread_mutex_unlock(&g_uv_scandir_mu);
  return 0;
}
static void *w_uv_fs_get_statbuf(void *req) {
  return req ? ((char *)req + 0x70) : NULL;
}
static ssize_t w_uv_fs_get_result(const void *req) {
  return req ? *(const ssize_t *)((const char *)req + 0x58) : -22;
}
static void w_uv_fs_req_cleanup(void *req) {
  if (!req) return;
  /* 仅通过侧表回收由 uv_fs_scandir 注册的缓冲区，绝不直接解引用未初始化的栈内存 req+0x60 */
  OhosUvScandirBuf *sb = ohos_uv_scandir_take(req);
  if (sb) {
    ohos_uv_scandir_free_buf(sb);
    *(void **)((char *)req + 0x60) = NULL;
  }
}

/* Shadow uv_barrier_t：避免 macOS 与 Linux ARM64 pthread_barrier_t 结构体大小不一致导致小游戏渲染线程越界/死锁 */
typedef struct ShadowUvBarrier {
  void *elf_barrier;
  pthread_mutex_t mu;
  pthread_cond_t cv;
  unsigned int threshold;
  unsigned int arrived;
  unsigned int generation;
  struct ShadowUvBarrier *next;
} ShadowUvBarrier;

static pthread_mutex_t g_uv_barrier_mu = PTHREAD_MUTEX_INITIALIZER;
static ShadowUvBarrier *g_uv_barriers = NULL;

static int w_uv_barrier_init(void *barrier, unsigned int count) {
  if (!barrier || count == 0) return -22;
  ShadowUvBarrier *b = (ShadowUvBarrier *)calloc(1, sizeof *b);
  if (!b) return -12;
  b->elf_barrier = barrier;
  pthread_mutex_init(&b->mu, NULL);
  pthread_cond_init(&b->cv, NULL);
  b->threshold = count;
  pthread_mutex_lock(&g_uv_barrier_mu);
  /* 覆盖同地址遗留项 */
  for (ShadowUvBarrier **pp = &g_uv_barriers; *pp; ) {
    if ((*pp)->elf_barrier == barrier) {
      ShadowUvBarrier *old = *pp;
      *pp = old->next;
      pthread_cond_destroy(&old->cv);
      pthread_mutex_destroy(&old->mu);
      free(old);
    } else {
      pp = &(*pp)->next;
    }
  }
  b->next = g_uv_barriers;
  g_uv_barriers = b;
  pthread_mutex_unlock(&g_uv_barrier_mu);
  return 0;
}

static int w_uv_barrier_wait(void *barrier) {
  if (!barrier) return 0;
  pthread_mutex_lock(&g_uv_barrier_mu);
  ShadowUvBarrier *b = NULL;
  for (ShadowUvBarrier *cur = g_uv_barriers; cur; cur = cur->next) {
    if (cur->elf_barrier == barrier) { b = cur; break; }
  }
  pthread_mutex_unlock(&g_uv_barrier_mu);
  if (!b) return 0;
  pthread_mutex_lock(&b->mu);
  unsigned int gen = b->generation;
  b->arrived++;
  int is_serial = 0;
  if (b->arrived >= b->threshold) {
    b->arrived = 0;
    b->generation++;
    is_serial = 1;
    pthread_cond_broadcast(&b->cv);
  } else {
    while (b->generation == gen) {
      pthread_cond_wait(&b->cv, &b->mu);
    }
  }
  pthread_mutex_unlock(&b->mu);
  return is_serial;
}

static void w_uv_barrier_destroy(void *barrier) {
  if (!barrier) return;
  ShadowUvBarrier *found = NULL;
  pthread_mutex_lock(&g_uv_barrier_mu);
  for (ShadowUvBarrier **pp = &g_uv_barriers; *pp; pp = &(*pp)->next) {
    if ((*pp)->elf_barrier == barrier) {
      found = *pp;
      *pp = found->next;
      break;
    }
  }
  pthread_mutex_unlock(&g_uv_barrier_mu);
  if (found) {
    pthread_cond_destroy(&found->cv);
    pthread_mutex_destroy(&found->mu);
    free(found);
  }
}

static int w_uv_timer_again(void *handle) {
  int (*fn)(void *) = (int (*)(void *))uv_host_sym("uv_timer_again");
  return fn ? fn(handle) : 0;
}
static int w_uv_prepare_start(void *handle, void *cb) {
  int (*fn)(void *, void *) = (int (*)(void *, void *))uv_host_sym("uv_prepare_start");
  return fn ? fn(handle, cb) : 0;
}
static int w_uv_has_ref(const void *handle) {
  int (*fn)(const void *) = (int (*)(const void *))uv_host_sym("uv_has_ref");
  return fn ? fn(handle) : 0;
}
static const char *w_uv_handle_type_name(int type) {
  (void)type;
  return "handle";
}
static int w_uv_translate_sys_error(int sys_errno) {
  return sys_errno > 0 ? -sys_errno : sys_errno;
}

/* uv_tcp/stream/udp Shadow Handle 映射包装 + 反向 elf_handle 回调代理（治愈学习强国 libmobius LWP 超时） */
typedef struct {
  void *host_req;
  void *elf_req;
  void *elf_handle;
  void (*elf_cb)(void *, int);
} ShadowUvReqCb;

static void uv_shadow_req_cb_trampoline(void *host_req, int status) {
  ShadowUvReqCb *sr = host_req ? *(ShadowUvReqCb **)host_req : NULL;
  if (!sr) return;
  void *elf_req = sr->elf_req;
  void *elf_handle = sr->elf_handle;
  void (*cb)(void *, int) = sr->elf_cb;
  if (uv_trace_on()) {
    fprintf(stderr, "[hapsim-uv] req_cb(elf_req=%p elf_h=%p status=%d)\n", elf_req, elf_handle, status);
  }
  /* uv_connect_t / uv_write_t / uv_shutdown_t 的 handle 字段均位于 offset 0x48（8B data + 8B type + 48B reserved + 8B cb） */
  if (elf_req && elf_handle) {
    *(void **)((char *)elf_req + 0x48) = elf_handle;
  }
  free(sr->host_req);
  free(sr);
  if (cb) cb(elf_req, status);
}

static void uv_shadow_alloc_trampoline(void *host_h, size_t suggested, void *buf) {
  void *elf_h = host_h;
  void (*cb)(void *, size_t, void *) = NULL;
  pthread_mutex_lock(&g_uv_map_mu);
  for (UvHandleMapNode *n = g_uv_handle_map; n; n = n->next) {
    if (n->host_handle == host_h) {
      elf_h = n->elf_handle;
      cb = n->elf_alloc_cb;
      break;
    }
  }
  pthread_mutex_unlock(&g_uv_map_mu);
  if (cb) cb(elf_h, suggested, buf);
}

static void uv_shadow_read_trampoline(void *host_h, ssize_t nread, const void *buf) {
  void *elf_h = host_h;
  void (*cb)(void *, ssize_t, const void *) = NULL;
  pthread_mutex_lock(&g_uv_map_mu);
  for (UvHandleMapNode *n = g_uv_handle_map; n; n = n->next) {
    if (n->host_handle == host_h) {
      elf_h = n->elf_handle;
      cb = n->elf_read_cb;
      break;
    }
  }
  pthread_mutex_unlock(&g_uv_map_mu);
  if (uv_trace_on()) {
    fprintf(stderr, "[hapsim-uv] read_cb(elf_h=%p nread=%zd)\n", elf_h, nread);
  }
  if (cb) cb(elf_h, nread, buf);
}

static void uv_shadow_poll_trampoline(void *host_h, int status, int events) {
  void *elf_h = host_h;
  void (*cb)(void *, int, int) = NULL;
  pthread_mutex_lock(&g_uv_map_mu);
  for (UvHandleMapNode *n = g_uv_handle_map; n; n = n->next) {
    if (n->host_handle == host_h) {
      elf_h = n->elf_handle;
      cb = n->elf_poll_cb;
      break;
    }
  }
  pthread_mutex_unlock(&g_uv_map_mu);
  if (cb) cb(elf_h, status, events);
}

static int w_uv_tcp_connect(void *req, void *handle, const void *addr, void *cb) {
  int (*fn)(void *, void *, const struct sockaddr *, void *) =
      (int (*)(void *, void *, const struct sockaddr *, void *))uv_host_sym("uv_tcp_connect");
  if (!fn) return -38;
  struct sockaddr_storage ss;
  const struct sockaddr *dsa = uv_linux_sa_to_darwin(addr, &ss);
  if (uv_trace_on() && dsa) {
    int fam = dsa->sa_family;
    int port = (fam == AF_INET) ? ntohs(((const struct sockaddr_in *)dsa)->sin_port)
             : (fam == AF_INET6) ? ntohs(((const struct sockaddr_in6 *)dsa)->sin6_port) : -1;
    fprintf(stderr, "[hapsim-uv] tcp_connect(req=%p h=%p fam=%d port=%d)\n", req, handle, fam, port);
  }
  void *hh = uv_resolve_handle(handle);
  if (hh == handle || !cb) return fn(req, hh, dsa, cb);
  void *hreq = calloc(1, 256);
  ShadowUvReqCb *sr = (ShadowUvReqCb *)calloc(1, sizeof *sr);
  if (!hreq || !sr) { free(hreq); free(sr); return -12; }
  sr->host_req = hreq; sr->elf_req = req; sr->elf_handle = handle;
  sr->elf_cb = (void (*)(void *, int))cb;
  *(void **)hreq = sr;
  if (req) *(void **)((char *)req + 0x48) = handle;
  int rc = fn(hreq, hh, dsa, (void *)uv_shadow_req_cb_trampoline);
  if (rc != 0) { free(hreq); free(sr); }
  return rc;
}
static int w_uv_tcp_bind(void *handle, const void *addr, unsigned int flags) {
  int (*fn)(void *, const struct sockaddr *, unsigned int) =
      (int (*)(void *, const struct sockaddr *, unsigned int))uv_host_sym("uv_tcp_bind");
  if (!fn) return -38;
  struct sockaddr_storage ss;
  return fn(uv_resolve_handle(handle), uv_linux_sa_to_darwin(addr, &ss), flags);
}
static int w_uv_tcp_nodelay(void *handle, int enable) {
  int (*fn)(void *, int) = (int (*)(void *, int))uv_host_sym("uv_tcp_nodelay");
  return fn ? fn(uv_resolve_handle(handle), enable) : 0;
}
static int w_uv_tcp_keepalive(void *handle, int enable, unsigned int delay) {
  int (*fn)(void *, int, unsigned int) = (int (*)(void *, int, unsigned int))uv_host_sym("uv_tcp_keepalive");
  return fn ? fn(uv_resolve_handle(handle), enable, delay) : 0;
}
static int w_uv_read_start(void *stream, void *alloc_cb, void *read_cb) {
  int (*fn)(void *, void *, void *) = (int (*)(void *, void *, void *))uv_host_sym("uv_read_start");
  if (!fn) return 0;
  pthread_mutex_lock(&g_uv_map_mu);
  for (UvHandleMapNode *n = g_uv_handle_map; n; n = n->next) {
    if (n->elf_handle == stream) {
      void *hh = n->host_handle;
      *(void **)hh = *(void **)stream;
      n->elf_alloc_cb = (void (*)(void *, size_t, void *))alloc_cb;
      n->elf_read_cb = (void (*)(void *, ssize_t, const void *))read_cb;
      pthread_mutex_unlock(&g_uv_map_mu);
      return fn(hh, alloc_cb ? (void *)uv_shadow_alloc_trampoline : NULL,
                read_cb ? (void *)uv_shadow_read_trampoline : NULL);
    }
  }
  pthread_mutex_unlock(&g_uv_map_mu);
  return fn(stream, alloc_cb, read_cb);
}
static int w_uv_read_stop(void *stream) {
  int (*fn)(void *) = (int (*)(void *))uv_host_sym("uv_read_stop");
  return fn ? fn(uv_resolve_handle(stream)) : 0;
}
static int w_uv_write(void *req, void *handle, const void *bufs, unsigned int nbufs, void *cb) {
  int (*fn)(void *, void *, const void *, unsigned int, void *) =
      (int (*)(void *, void *, const void *, unsigned int, void *))uv_host_sym("uv_write");
  if (!fn) return 0;
  void *hh = uv_resolve_handle(handle);
  if (hh == handle || !cb) return fn(req, hh, bufs, nbufs, cb);
  void *hreq = calloc(1, 256);
  ShadowUvReqCb *sr = (ShadowUvReqCb *)calloc(1, sizeof *sr);
  if (!hreq || !sr) { free(hreq); free(sr); return -12; }
  sr->host_req = hreq; sr->elf_req = req; sr->elf_handle = handle;
  sr->elf_cb = (void (*)(void *, int))cb;
  *(void **)hreq = sr;
  if (req) *(void **)((char *)req + 0x48) = handle;
  int rc = fn(hreq, hh, bufs, nbufs, (void *)uv_shadow_req_cb_trampoline);
  if (rc != 0) { free(hreq); free(sr); }
  return rc;
}
static int w_uv_shutdown(void *req, void *handle, void *cb) {
  int (*fn)(void *, void *, void *) = (int (*)(void *, void *, void *))uv_host_sym("uv_shutdown");
  if (!fn) return 0;
  void *hh = uv_resolve_handle(handle);
  if (hh == handle || !cb) return fn(req, hh, cb);
  void *hreq = calloc(1, 256);
  ShadowUvReqCb *sr = (ShadowUvReqCb *)calloc(1, sizeof *sr);
  if (!hreq || !sr) { free(hreq); free(sr); return -12; }
  sr->host_req = hreq; sr->elf_req = req; sr->elf_handle = handle;
  sr->elf_cb = (void (*)(void *, int))cb;
  *(void **)hreq = sr;
  if (req) *(void **)((char *)req + 0x48) = handle;
  int rc = fn(hreq, hh, (void *)uv_shadow_req_cb_trampoline);
  if (rc != 0) { free(hreq); free(sr); }
  return rc;
}
static int w_uv_listen(void *stream, int backlog, void *cb) {
  int (*fn)(void *, int, void *) = (int (*)(void *, int, void *))uv_host_sym("uv_listen");
  return fn ? fn(uv_resolve_handle(stream), backlog, cb) : 0;
}
static int w_uv_accept(void *server, void *client) {
  int (*fn)(void *, void *) = (int (*)(void *, void *))uv_host_sym("uv_accept");
  return fn ? fn(uv_resolve_handle(server), uv_resolve_handle(client)) : -1;
}
static int w_uv_udp_bind(void *handle, const void *addr, unsigned int flags) {
  int (*fn)(void *, const struct sockaddr *, unsigned int) =
      (int (*)(void *, const struct sockaddr *, unsigned int))uv_host_sym("uv_udp_bind");
  if (!fn) return -38;
  struct sockaddr_storage ss;
  return fn(uv_resolve_handle(handle), uv_linux_sa_to_darwin(addr, &ss), flags);
}
static int w_uv_udp_send(void *req, void *handle, const void *bufs, unsigned int nbufs,
                         const void *addr, void *cb) {
  int (*fn)(void *, void *, const void *, unsigned int, const struct sockaddr *, void *) =
      (int (*)(void *, void *, const void *, unsigned int, const struct sockaddr *, void *))
          uv_host_sym("uv_udp_send");
  if (!fn) return -38;
  struct sockaddr_storage ss;
  return fn(req, uv_resolve_handle(handle), bufs, nbufs,
            addr ? uv_linux_sa_to_darwin(addr, &ss) : NULL, cb);
}
static int w_uv_udp_recv_start(void *handle, void *alloc_cb, void *recv_cb) {
  int (*fn)(void *, void *, void *) = (int (*)(void *, void *, void *))uv_host_sym("uv_udp_recv_start");
  return fn ? fn(uv_resolve_handle(handle), alloc_cb, recv_cb) : 0;
}
static int w_uv_udp_recv_stop(void *handle) {
  int (*fn)(void *) = (int (*)(void *))uv_host_sym("uv_udp_recv_stop");
  return fn ? fn(uv_resolve_handle(handle)) : 0;
}

static int w_uv_cancel(void *req) {
  int (*fn)(void *) = (int (*)(void *))uv_host_sym("uv_cancel");
  if (!fn) return -16;
  void *target = req;
  pthread_mutex_lock(&g_uv_map_mu);
  for (ShadowUvWork *sw = g_uv_work_map; sw; sw = sw->next) {
    if (sw->elf_req == req) {
      target = sw->host_req;
      break;
    }
  }
  pthread_mutex_unlock(&g_uv_map_mu);
  return fn(target);
}
static int w_uv_poll_init(void *loop, void *handle, int fd) {
  if (!loop || !handle || fd < 0) return -9; /* UV_EBADF */
  int (*fn)(void *, void *, int) = (int (*)(void *, void *, int))uv_host_sym("uv_poll_init");
  if (!fn) return 0;
  void *hl = uv_resolve_loop(loop);
  if (!hl) return -22;
  void *hh = calloc(1, 512);
  if (!hh) return -12;
  *(void **)hh = *(void **)handle;
  int rc = fn(hl, hh, fd);
  if (rc != 0) {
    /* 严禁将初始化失败(hh->loop==NULL)的句柄留在映射表中，否则 libflutter 不查返回值直接调 uv_poll_start 必 SIGSEGV */
    free(hh);
    return rc;
  }
  uv_register_shadow_handle(handle, hh);
  *(void **)((char *)handle + 0x08) = loop;
  *(int *)((char *)handle + 0x10) = 8; /* UV_POLL */
  return 0;
}
static int w_uv_poll_init_socket(void *loop, void *handle, int sock) {
  if (!loop || !handle || sock < 0) return -9;
  int (*fn)(void *, void *, int) = (int (*)(void *, void *, int))uv_host_sym("uv_poll_init_socket");
  if (!fn) return 0;
  void *hl = uv_resolve_loop(loop);
  if (!hl) return -22;
  void *hh = calloc(1, 512);
  if (!hh) return -12;
  *(void **)hh = *(void **)handle;
  int rc = fn(hl, hh, sock);
  if (rc != 0) {
    free(hh);
    return rc;
  }
  uv_register_shadow_handle(handle, hh);
  *(void **)((char *)handle + 0x08) = loop;
  *(int *)((char *)handle + 0x10) = 8; /* UV_POLL */
  return 0;
}
static int w_uv_poll_start(void *handle, int events, void *cb) {
  if (!handle) return -22;
  int (*fn)(void *, int, void *) = (int (*)(void *, int, void *))uv_host_sym("uv_poll_start");
  if (!fn) return 0;
  pthread_mutex_lock(&g_uv_map_mu);
  for (UvHandleMapNode *n = g_uv_handle_map; n; n = n->next) {
    if (n->elf_handle == handle && n->inited && n->host_handle) {
      void *hh = n->host_handle;
      *(void **)hh = *(void **)handle;
      n->elf_poll_cb = (void (*)(void *, int, int))cb;
      pthread_mutex_unlock(&g_uv_map_mu);
      return fn(hh, events, cb ? (void *)uv_shadow_poll_trampoline : NULL);
    }
  }
  pthread_mutex_unlock(&g_uv_map_mu);
  /* 未成功初始化的 poll 句柄绝不可裸透传给宿主 uv_poll_start（避免 hh->loop==NULL 触发 SIGSEGV） */
  return -22;
}
static int w_uv_poll_stop(void *handle) {
  if (!handle) return 0;
  int (*fn)(void *) = (int (*)(void *))uv_host_sym("uv_poll_stop");
  if (!fn) return 0;
  pthread_mutex_lock(&g_uv_map_mu);
  for (UvHandleMapNode *n = g_uv_handle_map; n; n = n->next) {
    if (n->elf_handle == handle && n->inited && n->host_handle) {
      void *hh = n->host_handle;
      pthread_mutex_unlock(&g_uv_map_mu);
      return fn(hh);
    }
  }
  pthread_mutex_unlock(&g_uv_map_mu);
  return 0;
}
static int w_uv_tcp_init(void *loop, void *handle) {
  if (!loop || !handle) return -22;
  int (*fn)(void *, void *) = (int (*)(void *, void *))uv_host_sym("uv_tcp_init");
  if (!fn) return 0;
  void *hl = uv_resolve_loop(loop);
  if (!hl) return -22;
  void *hh = calloc(1, 512);
  if (!hh) return -12;
  *(void **)hh = *(void **)handle;
  int rc = fn(hl, hh);
  if (rc != 0) {
    free(hh);
    return rc;
  }
  uv_register_shadow_handle(handle, hh);
  /* 同步写回 OHOS uv_handle_t.loop (+0x08) 与 type (+0x10, UV_TCP=12)，防止 ELF 侧直读 handle->loop 为空 */
  *(void **)((char *)handle + 0x08) = loop;
  *(int *)((char *)handle + 0x10) = 12;
  return 0;
}
static int w_uv_pipe_init(void *loop, void *handle, int ipc) {
  if (!loop || !handle) return -22;
  int (*fn)(void *, void *, int) = (int (*)(void *, void *, int))uv_host_sym("uv_pipe_init");
  if (!fn) return 0;
  void *hl = uv_resolve_loop(loop);
  if (!hl) return -22;
  void *hh = calloc(1, 512);
  if (!hh) return -12;
  *(void **)hh = *(void **)handle;
  int rc = fn(hl, hh, ipc);
  if (rc != 0) {
    free(hh);
    return rc;
  }
  uv_register_shadow_handle(handle, hh);
  *(void **)((char *)handle + 0x08) = loop;
  *(int *)((char *)handle + 0x10) = 7; /* UV_NAMED_PIPE */
  return 0;
}
static int w_uv_udp_init(void *loop, void *handle) {
  if (!loop || !handle) return -22;
  int (*fn)(void *, void *) = (int (*)(void *, void *))uv_host_sym("uv_udp_init");
  if (!fn) return 0;
  void *hl = uv_resolve_loop(loop);
  if (!hl) return -22;
  void *hh = calloc(1, 512);
  if (!hh) return -12;
  *(void **)hh = *(void **)handle;
  int rc = fn(hl, hh);
  if (rc != 0) {
    free(hh);
    return rc;
  }
  uv_register_shadow_handle(handle, hh);
  *(void **)((char *)handle + 0x08) = loop;
  *(int *)((char *)handle + 0x10) = 15; /* UV_UDP */
  return 0;
}
static void uv_shadow_close_trampoline(void *host_h) {
  void *elf_h = NULL;
  void (*cb)(void *) = NULL;
  pthread_mutex_lock(&g_uv_map_mu);
  for (UvHandleMapNode **pp = &g_uv_handle_map; *pp; pp = &(*pp)->next) {
    if ((*pp)->host_handle == host_h) {
      UvHandleMapNode *dead = *pp;
      *pp = dead->next;
      elf_h = dead->elf_handle;
      cb = dead->elf_close_cb;
      free(dead);
      break;
    }
  }
  pthread_mutex_unlock(&g_uv_map_mu);
  free(host_h);
  if (cb) cb(elf_h ? elf_h : host_h);
}
static void w_uv_close(void *handle, void (*close_cb)(void *)) {
  void (*fn)(void *, void (*)(void *)) = (void (*)(void *, void (*)(void *)))uv_host_sym("uv_close");
  if (!fn) {
    if (close_cb) close_cb(handle);
    return;
  }
  pthread_mutex_lock(&g_uv_map_mu);
  for (UvHandleMapNode *n = g_uv_handle_map; n; n = n->next) {
    if (n->elf_handle == handle) {
      void *hh = n->host_handle;
      n->elf_close_cb = close_cb;
      pthread_mutex_unlock(&g_uv_map_mu);
      fn(hh, uv_shadow_close_trampoline);
      return;
    }
  }
  pthread_mutex_unlock(&g_uv_map_mu);
  fn(handle, close_cb);
}
static void w_uv_ref(void *h) { void (*fn)(void *) = (void (*)(void *))uv_host_sym("uv_ref"); if (fn) fn(uv_resolve_handle(h)); }
static void w_uv_unref(void *h) { void (*fn)(void *) = (void (*)(void *))uv_host_sym("uv_unref"); if (fn) fn(uv_resolve_handle(h)); }
static int w_uv_is_active(const void *h) { int (*fn)(const void *) = (int (*)(const void *))uv_host_sym("uv_is_active"); return fn ? fn(uv_resolve_handle((void *)h)) : 0; }
static int w_uv_is_closing(const void *h) { int (*fn)(const void *) = (int (*)(const void *))uv_host_sym("uv_is_closing"); return fn ? fn(uv_resolve_handle((void *)h)) : 0; }
static void *w_uv_handle_get_loop(const void *h) {
  void *(*fn)(const void *) = (void *(*)(const void *))uv_host_sym("uv_handle_get_loop");
  if (!fn) return NULL;
  void *hl = fn(uv_resolve_handle((void *)h));
  pthread_mutex_lock(&g_uv_map_mu);
  for (UvLoopMapNode *n = g_uv_loop_map; n; n = n->next) {
    if (n->host_loop == hl) {
      void *el = n->elf_loop;
      pthread_mutex_unlock(&g_uv_map_mu);
      return el;
    }
  }
  pthread_mutex_unlock(&g_uv_map_mu);
  return hl;
}

static void *lookup_apple_safe_uv(const char *name) {
  static const struct { const char *name; void *fn; } uv_wrap[] = {
      {"uv_loop_init", (void *)w_uv_loop_init},
      {"uv_loop_close", (void *)w_uv_loop_close},
      {"uv_loop_delete", (void *)w_uv_loop_delete},
      {"uv_run", (void *)w_uv_run},
      {"uv_stop", (void *)w_uv_stop},
      {"uv_loop_alive", (void *)w_uv_loop_alive},
      {"uv_now", (void *)w_uv_now},
      {"uv_update_time", (void *)w_uv_update_time},
      {"uv_backend_fd", (void *)w_uv_backend_fd},
      {"uv_backend_timeout", (void *)w_uv_backend_timeout},
      {"uv_walk", (void *)w_uv_walk},
      {"uv_loop_set_data", (void *)w_uv_loop_set_data},
      {"uv_loop_get_data", (void *)w_uv_loop_get_data},
      {"uv_async_init", (void *)w_uv_async_init},
      {"uv_timer_init", (void *)w_uv_timer_init},
      {"uv_idle_init", (void *)w_uv_idle_init},
      {"uv_prepare_init", (void *)w_uv_prepare_init},
      {"uv_check_init", (void *)w_uv_check_init},
      {"uv_signal_init", (void *)w_uv_signal_init},
      {"uv_queue_work", (void *)w_uv_queue_work},
      {"uv_queue_work_with_qos", (void *)w_uv_queue_work_with_qos},
      {"uv_queue_work_ordered", (void *)w_uv_queue_work_ordered},
      {"uv_queue_work_internal", (void *)w_uv_queue_work_internal},
      {"uv_queue_work_with_qos_internal", (void *)w_uv_queue_work_with_qos_internal},
      {"uv_getaddrinfo", (void *)w_uv_getaddrinfo},
      {"uv_freeaddrinfo", (void *)w_uv_freeaddrinfo},
      {"uv_fs_open", (void *)w_uv_fs_open},
      {"uv_fs_read", (void *)w_uv_fs_read},
      {"uv_fs_write", (void *)w_uv_fs_write},
      {"uv_fs_close", (void *)w_uv_fs_close},
      {"uv_fs_unlink", (void *)w_uv_fs_unlink},
      {"uv_fs_mkdir", (void *)w_uv_fs_mkdir},
      {"uv_fs_stat", (void *)w_uv_fs_stat},
      {"uv_fs_lstat", (void *)w_uv_fs_lstat},
      {"uv_fs_fstat", (void *)w_uv_fs_fstat},
      {"uv_fs_access", (void *)w_uv_fs_access},
      {"uv_fs_rmdir", (void *)w_uv_fs_rmdir},
      {"uv_fs_rename", (void *)w_uv_fs_rename},
      {"uv_fs_ftruncate", (void *)w_uv_fs_ftruncate},
      {"uv_fs_fchmod", (void *)w_uv_fs_fchmod},
      {"uv_fs_copyfile", (void *)w_uv_fs_copyfile},
      {"uv_fs_scandir", (void *)w_uv_fs_scandir},
      {"uv_fs_scandir_next", (void *)w_uv_fs_scandir_next},
      {"uv_fs_get_statbuf", (void *)w_uv_fs_get_statbuf},
      {"uv_fs_get_result", (void *)w_uv_fs_get_result},
      {"uv_fs_req_cleanup", (void *)w_uv_fs_req_cleanup},
      {"uv_barrier_init", (void *)w_uv_barrier_init},
      {"uv_barrier_wait", (void *)w_uv_barrier_wait},
      {"uv_barrier_destroy", (void *)w_uv_barrier_destroy},
      {"uv_timer_again", (void *)w_uv_timer_again},
      {"uv_prepare_start", (void *)w_uv_prepare_start},
      {"uv_has_ref", (void *)w_uv_has_ref},
      {"uv_handle_type_name", (void *)w_uv_handle_type_name},
      {"uv_translate_sys_error", (void *)w_uv_translate_sys_error},
      {"uv_tcp_connect", (void *)w_uv_tcp_connect},
      {"uv_tcp_bind", (void *)w_uv_tcp_bind},
      {"uv_tcp_nodelay", (void *)w_uv_tcp_nodelay},
      {"uv_tcp_keepalive", (void *)w_uv_tcp_keepalive},
      {"uv_read_start", (void *)w_uv_read_start},
      {"uv_read_stop", (void *)w_uv_read_stop},
      {"uv_write", (void *)w_uv_write},
      {"uv_shutdown", (void *)w_uv_shutdown},
      {"uv_listen", (void *)w_uv_listen},
      {"uv_accept", (void *)w_uv_accept},
      {"uv_udp_bind", (void *)w_uv_udp_bind},
      {"uv_udp_send", (void *)w_uv_udp_send},
      {"uv_udp_recv_start", (void *)w_uv_udp_recv_start},
      {"uv_udp_recv_stop", (void *)w_uv_udp_recv_stop},
      {"uv_cancel", (void *)w_uv_cancel},
      {"uv_poll_init", (void *)w_uv_poll_init},
      {"uv_poll_init_socket", (void *)w_uv_poll_init_socket},
      {"uv_poll_start", (void *)w_uv_poll_start},
      {"uv_poll_stop", (void *)w_uv_poll_stop},
      {"uv_tcp_init", (void *)w_uv_tcp_init},
      {"uv_pipe_init", (void *)w_uv_pipe_init},
      {"uv_udp_init", (void *)w_uv_udp_init},
      {"uv_close", (void *)w_uv_close},
      {"uv_ref", (void *)w_uv_ref},
      {"uv_unref", (void *)w_uv_unref},
      {"uv_is_active", (void *)w_uv_is_active},
      {"uv_is_closing", (void *)w_uv_is_closing},
      {"uv_handle_get_loop", (void *)w_uv_handle_get_loop},
  };
  for (size_t i = 0; i < sizeof uv_wrap / sizeof uv_wrap[0]; i++) {
    if (!strcmp(uv_wrap[i].name, name)) return uv_wrap[i].fn;
  }
  return NULL;
}
#endif /* __APPLE__ */

/* --------------------------------------------------------------------------
 * 5. 宿主 NAPI Promise 同步微任务重入防 UAF 保护
 *
 * 背景：OpenHarmony ArkJS `FunctionRef::CallForNapi` 返回前会立刻冲刷微任务队列
 * (`ExecutePromisePendingJob`)。当宿主 mock API（如 Previewer `@ohos.zlib.decompressFile`）
 * 同步返回已 settled 的 Promise 时，guest C++ 代码（如淘宝 `libpie_dynamic.so`
 * `callPlatformFunctionInMainThread`）在 `napi_call_function(env, promise, thenFn, 1, &cb, NULL)`
 * 尚未返回之前就会被同步重入调用 `cb` 并在 `cb` 内 `delete` 堆上下文，导致紧随其后的
 * `return *ctx` 触发 UAF SIGSEGV 死循环锁死主线程。
 *
 * 解决：仅当 `recv` 为 Promise 且传入 JS 回调函数时为回调套一层轻量代理；
 *   - 真异步 Promise 触发时重入深度为 0，零延迟原样同步透传；
 *   - 若在 `promise.then/catch` 调用栈内同步重入（深度 > 0），将回调通过宿主 libuv
 *     0ms timer 延迟至当前 C++ 帧安全返回后的下一事件循环 tick 执行，同时返回链式 Promise
 *     保真完整 `.then().then()` 语义。
 * -------------------------------------------------------------------------- */
typedef struct {
  void *env;
  void *cb_ref;
  int refcnt;
} PromiseProxyCtx;

typedef struct {
  void *env;
  PromiseProxyCtx *pctx;
  void *this_ref;
  void **arg_refs;
  size_t argc;
  void *deferred;
} DeferredPromiseJob;

static _Thread_local int g_promise_call_depth = 0;

static void *napi_host_sym_raw(const char *sym) {
  pthread_mutex_lock(&g_napi_mu);
  void *hd = g_host_napi_dylib;
  int is_def = g_host_napi_is_default;
  pthread_mutex_unlock(&g_napi_mu);
  if (is_def) return dlsym(RTLD_DEFAULT, sym);
  if (hd) return dlsym(hd, sym);
  return NULL;
}

static void *uv_host_sym_any(const char *sym) {
  pthread_mutex_lock(&g_napi_mu);
  void *huv = g_host_uv_dylib;
  int is_def = g_host_napi_is_default;
  pthread_mutex_unlock(&g_napi_mu);
  if (huv) return dlsym(huv, sym);
  if (is_def) return dlsym(RTLD_DEFAULT, sym);
  return NULL;
}

static void promise_proxy_release(void *env, PromiseProxyCtx *pctx) {
  if (!pctx) return;
  if (--pctx->refcnt > 0) return;
  if (pctx->cb_ref) {
    int (*del_ref)(void *, void *) = (int (*)(void *, void *))napi_host_sym_raw("napi_delete_reference");
    if (del_ref && env) del_ref(env, pctx->cb_ref);
    pctx->cb_ref = NULL;
  }
  free(pctx);
}

static void promise_proxy_finalize(void *env, void *finalize_data, void *finalize_hint) {
  (void)finalize_hint;
  promise_proxy_release(env, (PromiseProxyCtx *)finalize_data);
}

static void deferred_timer_close_cb(void *handle) {
  free(handle);
}

static void deferred_promise_timer_cb(void *handle) {
  DeferredPromiseJob *job = handle ? *(DeferredPromiseJob **)handle : NULL;
  void (*uv_close_fn)(void *, void (*)(void *)) =
      (void (*)(void *, void (*)(void *)))uv_host_sym_any("uv_close");
  if (uv_close_fn && handle) {
    uv_close_fn(handle, deferred_timer_close_cb);
  } else {
    free(handle);
  }
  if (!job) return;

  void *env = job->env;
  int (*open_scope)(void *, void **) = (int (*)(void *, void **))napi_host_sym_raw("napi_open_handle_scope");
  int (*close_scope)(void *, void *) = (int (*)(void *, void *))napi_host_sym_raw("napi_close_handle_scope");
  int (*get_ref)(void *, void *, void **) = (int (*)(void *, void *, void **))napi_host_sym_raw("napi_get_reference_value");
  int (*del_ref)(void *, void *) = (int (*)(void *, void *))napi_host_sym_raw("napi_delete_reference");
  int (*get_undef)(void *, void **) = (int (*)(void *, void **))napi_host_sym_raw("napi_get_undefined");
  int (*call_fn)(void *, void *, void *, size_t, const void *, void **) =
      (int (*)(void *, void *, void *, size_t, const void *, void **))napi_host_sym_raw("napi_call_function");
  int (*is_exc)(void *, bool *) = (int (*)(void *, bool *))napi_host_sym_raw("napi_is_exception_pending");
  int (*get_exc)(void *, void **) = (int (*)(void *, void **))napi_host_sym_raw("napi_get_and_clear_last_exception");
  int (*resolve_def)(void *, void *, void *) = (int (*)(void *, void *, void *))napi_host_sym_raw("napi_resolve_deferred");
  int (*reject_def)(void *, void *, void *) = (int (*)(void *, void *, void *))napi_host_sym_raw("napi_reject_deferred");

  void *scope = NULL;
  if (open_scope) (void)open_scope(env, &scope);

  void *orig_fn = NULL;
  void *this_val = NULL;
  void *undef_val = NULL;
  if (get_undef) (void)get_undef(env, &undef_val);
  if (get_ref && job->pctx && job->pctx->cb_ref) {
    (void)get_ref(env, job->pctx->cb_ref, &orig_fn);
  }
  if (get_ref && job->this_ref) {
    (void)get_ref(env, job->this_ref, &this_val);
  }
  if (!this_val) this_val = undef_val;

  void *stack_args[8];
  void **args = (job->argc <= 8) ? stack_args : (void **)calloc(job->argc, sizeof(void *));
  if (args) {
    for (size_t i = 0; i < job->argc; i++) {
      args[i] = undef_val;
      if (get_ref && job->arg_refs && job->arg_refs[i]) {
        (void)get_ref(env, job->arg_refs[i], &args[i]);
      }
    }
  }

  void *ret_val = undef_val;
  if (orig_fn && call_fn) {
    int st = call_fn(env, this_val, orig_fn, job->argc, args, &ret_val);
    bool pending = false;
    if (is_exc) (void)is_exc(env, &pending);
    if (pending || st == NAPI_PENDING_EXCEPTION) {
      void *exc = undef_val;
      if (get_exc) (void)get_exc(env, &exc);
      if (job->deferred && reject_def) (void)reject_def(env, job->deferred, exc ? exc : undef_val);
    } else if (job->deferred && resolve_def) {
      (void)resolve_def(env, job->deferred, ret_val ? ret_val : undef_val);
    }
  } else if (job->deferred && resolve_def) {
    (void)resolve_def(env, job->deferred, undef_val);
  }

  if (args && args != stack_args) free(args);
  if (del_ref) {
    if (job->this_ref) (void)del_ref(env, job->this_ref);
    if (job->arg_refs) {
      for (size_t i = 0; i < job->argc; i++) {
        if (job->arg_refs[i]) (void)del_ref(env, job->arg_refs[i]);
      }
    }
  }
  free(job->arg_refs);
  promise_proxy_release(env, job->pctx);
  if (close_scope && scope) (void)close_scope(env, scope);
  free(job);
}

static void *promise_cb_defer_proxy(void *env, void *info) {
  int (*get_cb_info)(void *, void *, size_t *, void **, void **, void **) =
      (int (*)(void *, void *, size_t *, void **, void **, void **))napi_host_sym_raw("napi_get_cb_info");
  int (*get_ref)(void *, void *, void **) = (int (*)(void *, void *, void **))napi_host_sym_raw("napi_get_reference_value");
  int (*get_undef)(void *, void **) = (int (*)(void *, void **))napi_host_sym_raw("napi_get_undefined");
  int (*call_fn)(void *, void *, void *, size_t, const void *, void **) =
      (int (*)(void *, void *, void *, size_t, const void *, void **))napi_host_sym_raw("napi_call_function");

  void *undef_val = NULL;
  if (get_undef) (void)get_undef(env, &undef_val);
  if (!get_cb_info || !get_ref || !call_fn) return undef_val;

  size_t argc = 8;
  void *stack_argv[8];
  void *this_arg = NULL;
  void *data = NULL;
  if (get_cb_info(env, info, &argc, stack_argv, &this_arg, &data) != 0 || !data) {
    return undef_val;
  }
  void **argv = stack_argv;
  if (argc > 8) {
    argv = (void **)calloc(argc, sizeof(void *));
    if (!argv) return undef_val;
    if (get_cb_info(env, info, &argc, argv, &this_arg, &data) != 0) {
      free(argv);
      return undef_val;
    }
  }
  PromiseProxyCtx *pctx = (PromiseProxyCtx *)data;

  /* 正常异步 Promise（不在 promise.then/catch 同步调用栈内）：零延迟直通原始回调 */
  if (g_promise_call_depth <= 0) {
    void *orig_fn = NULL;
    void *ret = undef_val;
    if (pctx->cb_ref && get_ref(env, pctx->cb_ref, &orig_fn) == 0 && orig_fn) {
      (void)call_fn(env, this_arg ? this_arg : undef_val, orig_fn, argc, argv, &ret);
    }
    if (argv != stack_argv) free(argv);
    return ret ? ret : undef_val;
  }

  /* 同步重入路径：延迟至下一宿主 libuv tick，防止调用方 C++ 帧未返回即被回调 delete 导致 UAF */
  int (*get_uv_loop)(void *, void **) = (int (*)(void *, void **))napi_host_sym_raw("napi_get_uv_event_loop");
  int (*create_ref)(void *, void *, uint32_t, void **) =
      (int (*)(void *, void *, uint32_t, void **))napi_host_sym_raw("napi_create_reference");
  int (*create_promise)(void *, void **, void **) =
      (int (*)(void *, void **, void **))napi_host_sym_raw("napi_create_promise");
  int (*uv_timer_init_fn)(void *, void *) = (int (*)(void *, void *))uv_host_sym_any("uv_timer_init");
  int (*uv_timer_start_fn)(void *, void (*)(void *), uint64_t, uint64_t) =
      (int (*)(void *, void (*)(void *), uint64_t, uint64_t))uv_host_sym_any("uv_timer_start");

  void *uv_loop = NULL;
  if (get_uv_loop && create_ref && uv_timer_init_fn && uv_timer_start_fn &&
      get_uv_loop(env, &uv_loop) == 0 && uv_loop) {
    void *timer = calloc(1, 512);
    DeferredPromiseJob *job = (DeferredPromiseJob *)calloc(1, sizeof *job);
    if (timer && job) {
      job->env = env;
      job->pctx = pctx;
      pctx->refcnt++;
      if (this_arg) (void)create_ref(env, this_arg, 1, &job->this_ref);
      if (argc > 0) {
        job->arg_refs = (void **)calloc(argc, sizeof(void *));
        if (job->arg_refs) {
          job->argc = argc;
          for (size_t i = 0; i < argc; i++) {
            if (argv[i]) (void)create_ref(env, argv[i], 1, &job->arg_refs[i]);
          }
        }
      }
      void *out_promise = undef_val;
      if (create_promise) {
        void *def = NULL, *pr = NULL;
        if (create_promise(env, &def, &pr) == 0 && def && pr) {
          job->deferred = def;
          out_promise = pr;
        }
      }
      if (uv_timer_init_fn(uv_loop, timer) == 0) {
        *(void **)timer = job;
        if (uv_timer_start_fn(timer, deferred_promise_timer_cb, 0, 0) == 0) {
          if (argv != stack_argv) free(argv);
          return out_promise;
        }
      }
      /* timer 启动失败时安全清理 */
      int (*del_ref)(void *, void *) = (int (*)(void *, void *))napi_host_sym_raw("napi_delete_reference");
      if (del_ref) {
        if (job->this_ref) (void)del_ref(env, job->this_ref);
        if (job->arg_refs) {
          for (size_t i = 0; i < job->argc; i++) {
            if (job->arg_refs[i]) (void)del_ref(env, job->arg_refs[i]);
          }
        }
      }
      free(job->arg_refs);
      promise_proxy_release(env, pctx);
      free(job);
      free(timer);
    } else {
      free(job);
      free(timer);
    }
  }

  /* 无法投递宿主 libuv 时的兜底同步执行 */
  void *orig_fn = NULL;
  void *ret = undef_val;
  if (pctx->cb_ref && get_ref(env, pctx->cb_ref, &orig_fn) == 0 && orig_fn) {
    (void)call_fn(env, this_arg ? this_arg : undef_val, orig_fn, argc, argv, &ret);
  }
  if (argv != stack_argv) free(argv);
  return ret ? ret : undef_val;
}

#ifdef __APPLE__
/* 校验 ArkJS HandleScope 槽指针：
 * - require_heap=1：要求槽内值为合法 HeapObject（用于 String / Function / Object），且 hclass 可读有效；
 * - require_heap=0：允许合法原始值（非 0 的 undefined/null/bool/number）或合法 HeapObject，拒绝 0/悬空槽。 */
static int ark_napi_value_slot_ok(const void *val, int require_heap) {
  if (!val || (uintptr_t)val < 0x100000000ULL) return 0;
  uint64_t tagged = 0;
  vm_size_t out_sz = 0;
  if (vm_read_overwrite(mach_task_self(), (vm_address_t)val, sizeof tagged,
                        (vm_address_t)&tagged, &out_sz) != KERN_SUCCESS ||
      out_sz != sizeof tagged) {
    return 0;
  }
  if (tagged == 0) return 0;
  if ((tagged & 0xFFFF000000000006ULL) != 0) {
    return require_heap ? 0 : 1;
  }
  if (tagged < 0x100000000ULL) return 0;
  uint64_t hc_raw = 0;
  out_sz = 0;
  if (vm_read_overwrite(mach_task_self(), (vm_address_t)tagged, sizeof hc_raw,
                        (vm_address_t)&hc_raw, &out_sz) != KERN_SUCCESS ||
      out_sz != sizeof hc_raw) {
    return 0;
  }
  uint64_t hc = hc_raw & 0x0000FFFFFFFFFFFFULL;
  if (hc < 0x100000000ULL) return 0;
  return 1;
}
#endif

static int host_napi_call_function_safe(void *env, void *recv, void *func, size_t argc,
                                        const void *argv_v, void **res) {
  int (*real_call)(void *, void *, void *, size_t, const void *, void **) =
      (int (*)(void *, void *, void *, size_t, const void *, void **))napi_host_sym_raw("napi_call_function");
  if (!real_call) return NAPI_GENERIC_FAILURE;
#ifdef __APPLE__
  if (!env || !ark_napi_value_slot_ok(func, 1)) return NAPI_FUNCTION_EXPECTED;
  if (recv && !ark_napi_value_slot_ok(recv, 0)) return NAPI_INVALID_ARG;
  if (argc > 0 && argv_v) {
    const void *const *av = (const void *const *)argv_v;
    for (size_t i = 0; i < argc && i < 32; i++) {
      if (av[i] && !ark_napi_value_slot_ok(av[i], 0)) return NAPI_INVALID_ARG;
    }
  }
#endif

  int (*is_promise_fn)(void *, void *, bool *) =
      (int (*)(void *, void *, bool *))napi_host_sym_raw("napi_is_promise");
  bool is_p = false;
  if (env && recv && argc >= 1 && argc <= 2 && argv_v && is_promise_fn &&
      is_promise_fn(env, recv, &is_p) == 0 && is_p) {
    int (*typeof_fn)(void *, void *, int *) = (int (*)(void *, void *, int *))napi_host_sym_raw("napi_typeof");
    int (*create_ref)(void *, void *, uint32_t, void **) =
        (int (*)(void *, void *, uint32_t, void **))napi_host_sym_raw("napi_create_reference");
    int (*create_fn)(void *, const char *, size_t, void *(*)(void *, void *), void *, void **) =
        (int (*)(void *, const char *, size_t, void *(*)(void *, void *), void *, void **))
            napi_host_sym_raw("napi_create_function");
    int (*add_fin)(void *, void *, void *, void (*)(void *, void *, void *), void *, void **) =
        (int (*)(void *, void *, void *, void (*)(void *, void *, void *), void *, void **))
            napi_host_sym_raw("napi_add_finalizer");

    if (typeof_fn && create_ref && create_fn) {
      const void *const *in_argv = (const void *const *)argv_v;
      void *wrapped[2] = {NULL, NULL};
      int any_wrapped = 0;
      for (size_t i = 0; i < argc; i++) {
        wrapped[i] = (void *)in_argv[i];
        int vt = -1;
        if (in_argv[i] && typeof_fn(env, (void *)in_argv[i], &vt) == 0 && vt == NAPI_T_FUNCTION) {
          PromiseProxyCtx *pctx = (PromiseProxyCtx *)calloc(1, sizeof *pctx);
          if (pctx) {
            pctx->env = env;
            pctx->refcnt = 1;
            if (create_ref(env, (void *)in_argv[i], 1, &pctx->cb_ref) == 0 && pctx->cb_ref) {
              void *pfn = NULL;
              if (create_fn(env, NULL, 0, promise_cb_defer_proxy, pctx, &pfn) == 0 && pfn) {
                if (add_fin) {
                  (void)add_fin(env, pfn, pctx, promise_proxy_finalize, NULL, NULL);
                }
                wrapped[i] = pfn;
                any_wrapped = 1;
              } else {
                promise_proxy_release(env, pctx);
              }
            } else {
              free(pctx);
            }
          }
        }
      }
      if (any_wrapped) {
        g_promise_call_depth++;
        int st = real_call(env, recv, func, argc, wrapped, res);
        g_promise_call_depth--;
        return st;
      }
    }
  }
  return real_call(env, recv, func, argc, argv_v, res);
}

static NapiCallback g_flutter_orig_native_init = NULL;

static ohos_napi_value flutter_native_init_hook(ohos_napi_env env, ohos_napi_callback_info info) {
  int (*fn_cb_info)(void *, void *, size_t *, void **, void **, void **) =
      (int (*)(void *, void *, size_t *, void **, void **, void **))napi_host_sym_raw("napi_get_cb_info");
  int (*fn_is_arr)(void *, void *, bool *) =
      (int (*)(void *, void *, bool *))napi_host_sym_raw("napi_is_array");
  int (*fn_arr_len)(void *, void *, uint32_t *) =
      (int (*)(void *, void *, uint32_t *))napi_host_sym_raw("napi_get_array_length");
  int (*fn_get_elem)(void *, void *, uint32_t, void **) =
      (int (*)(void *, void *, uint32_t, void **))napi_host_sym_raw("napi_get_element");
  int (*fn_set_elem)(void *, void *, uint32_t, void *) =
      (int (*)(void *, void *, uint32_t, void *))napi_host_sym_raw("napi_set_element");
  int (*fn_get_str)(void *, void *, char *, size_t, size_t *) =
      (int (*)(void *, void *, char *, size_t, size_t *))napi_host_sym_raw("napi_get_value_string_utf8");
  int (*fn_mk_str)(void *, const char *, size_t, void **) =
      (int (*)(void *, const char *, size_t, void **))napi_host_sym_raw("napi_create_string_utf8");

  if (fn_cb_info && fn_is_arr && fn_arr_len && fn_get_elem && fn_set_elem && fn_get_str && fn_mk_str) {
    size_t argc = 8;
    void *argv[8] = {0};
    if (fn_cb_info(env, info, &argc, argv, NULL, NULL) == 0 && argc >= 2 && argv[1]) {
      bool is_arr = false;
      if (fn_is_arr(env, argv[1], &is_arr) == 0 && is_arr) {
        uint32_t len = 0;
        if (fn_arr_len(env, argv[1], &len) == 0) {
          static const char kDisableImpeller[] = "--enable-impeller=false";
          void *flag_val = NULL;
          if (fn_mk_str(env, kDisableImpeller, sizeof(kDisableImpeller) - 1, &flag_val) == 0 && flag_val) {
            int replaced = 0;
            for (uint32_t i = 0; i < len && i < 256; i++) {
              void *elem = NULL;
              if (fn_get_elem(env, argv[1], i, &elem) == 0 && elem) {
                char sbuf[128] = "";
                size_t slen = 0;
                if (fn_get_str(env, elem, sbuf, sizeof sbuf, &slen) == 0 &&
                    !strncmp(sbuf, "--enable-impeller", 17)) {
                  fn_set_elem(env, argv[1], i, flag_val);
                  replaced = 1;
                }
              }
            }
            if (!replaced) {
              fn_set_elem(env, argv[1], len, flag_val);
            }
          }
        }
      }
    }
  }
  NapiCallback orig = g_flutter_orig_native_init;
  return orig ? orig(env, info) : NULL;
}

static NapiCallback g_osmss_orig_docmd = NULL;

static ohos_napi_value osmss_docmd_hook(ohos_napi_env env, ohos_napi_callback_info info) {
  NapiCallback orig = g_osmss_orig_docmd;
  ohos_napi_value ret = orig ? orig(env, info) : NULL;
  /* 阿里无线保镖 libosmss-6.6.* 的部分子命令（如 cmd=22301）在失败路径上未初始化栈上 napi_value
   * 即直接返回（残留高 32 位为 0、低 32 位落于 0x1..0xFFFFFFFF 不可映射 __PAGEZERO 区的垃圾值），
   * 会导致宿主 ArkNativeFunctionCallBack<true> 解引用 [x21] 瞬间 SIGSEGV。
   * 在 macOS 64-bit 进程中合法指针必 >= 0x100000000ULL，拦截非法低地址并安全返回 undefined。 */
#ifdef __APPLE__
  if ((uintptr_t)ret != 0 && (uintptr_t)ret < 0x100000000ULL) {
    void *undef = NULL;
    int (*fn_undef)(void *, void **) =
        (int (*)(void *, void **))napi_host_sym_raw("napi_get_undefined");
    if (fn_undef && fn_undef(env, &undef) == 0 && undef) return (ohos_napi_value)undef;
    return NULL;
  }
#endif
  return ret;
}

size_t ohos_napi_dedup_property_descriptors(const void *in_props, size_t count, void *out_props) {
  if (!in_props || !out_props || count == 0) return 0;
  const NapiPropertyDescriptor *src = (const NapiPropertyDescriptor *)in_props;
  NapiPropertyDescriptor *dst = (NapiPropertyDescriptor *)out_props;
  size_t w = 0;
  for (size_t i = 0; i < count; i++) {
    int shadowed = 0;
    if (src[i].utf8name) {
      for (size_t j = i + 1; j < count; j++) {
        if (src[j].utf8name && !strcmp(src[i].utf8name, src[j].utf8name)) {
          shadowed = 1;
          break;
        }
      }
    }
    if (!shadowed) {
      dst[w++] = src[i];
    }
  }
  return w;
}

/* OpenHarmony / Node-API napi_static 属性位 (1 << 10) */
#define OHOS_NAPI_PROP_STATIC (1u << 10)

size_t ohos_napi_dedup_class_descriptors(const void *in_props, size_t count, void *out_props) {
  if (!in_props || !out_props || count == 0) return 0;
  const NapiPropertyDescriptor *src = (const NapiPropertyDescriptor *)in_props;
  NapiPropertyDescriptor *dst = (NapiPropertyDescriptor *)out_props;
  size_t w = 0;
  for (size_t i = 0; i < count; i++) {
    int shadowed = 0;
    if (src[i].utf8name) {
      uint32_t is_static_i = src[i].attributes & OHOS_NAPI_PROP_STATIC;
      for (size_t j = i + 1; j < count; j++) {
        if (src[j].utf8name &&
            (src[j].attributes & OHOS_NAPI_PROP_STATIC) == is_static_i &&
            !strcmp(src[i].utf8name, src[j].utf8name)) {
          shadowed = 1;
          break;
        }
      }
    }
    if (!shadowed) {
      dst[w++] = src[i];
    }
  }
  return w;
}

static int host_napi_define_class_safe(void *env, const char *utf8name, size_t length,
                                       NapiCallback constructor, void *data,
                                       size_t property_count, const void *properties,
                                       void **result) {
  if (env) ohos_ffrt_bind_ui_loop_from_napi(env);
  int (*real_fn)(void *, const char *, size_t, NapiCallback, void *, size_t, const void *, void **) =
      (int (*)(void *, const char *, size_t, NapiCallback, void *, size_t, const void *, void **))
          napi_host_sym_raw("napi_define_class");
  if (!real_fn) return 0;
  /* 通用去重：部分 OHOS 商业 .so（如 libpag.so 的 JPAGImageView 重复声明 setCurrentFrame）
   * 在同一 napi_define_class 属性表中对同一作用域（同为 static 或同为 prototype 实例属性）
   * 重复声明同名不可配置属性，宿主 libace_napi 会抛 TypeError("Cannot define property") 并留下
   * pending exception；按 (utf8name, attributes & napi_static) 分域保留最后一次定义，零副作用。 */
  if (properties && property_count > 1 && property_count <= 4096) {
    const NapiPropertyDescriptor *pd = (const NapiPropertyDescriptor *)properties;
    int has_dup = 0;
    for (size_t i = 0; i < property_count && !has_dup; i++) {
      if (!pd[i].utf8name) continue;
      uint32_t is_static_i = pd[i].attributes & OHOS_NAPI_PROP_STATIC;
      for (size_t j = i + 1; j < property_count; j++) {
        if (pd[j].utf8name &&
            (pd[j].attributes & OHOS_NAPI_PROP_STATIC) == is_static_i &&
            !strcmp(pd[i].utf8name, pd[j].utf8name)) {
          has_dup = 1;
          break;
        }
      }
    }
    if (has_dup) {
      NapiPropertyDescriptor *dedup =
          (NapiPropertyDescriptor *)malloc(property_count * sizeof *dedup);
      if (dedup) {
        size_t out_cnt = ohos_napi_dedup_class_descriptors(pd, property_count, dedup);
        int rc = real_fn(env, utf8name, length, constructor, data, out_cnt, dedup, result);
        free(dedup);
        return rc;
      }
    }
  }
  return real_fn(env, utf8name, length, constructor, data, property_count, properties, result);
}

static int host_napi_define_properties_bind_ui(void *env, void *obj, size_t count, const void *props) {
  if (env) ohos_ffrt_bind_ui_loop_from_napi(env);
  int (*real_fn)(void *, void *, size_t, const void *) =
      (int (*)(void *, void *, size_t, const void *))napi_host_sym_raw("napi_define_properties");
  if (!real_fn) return 0;
  /* 1) 通用去重：部分 OHOS 商业 .so（如 libwechatlv.so 重复 setBoldText、libflutter.so 重复
   *    nativeSetFontWeightScaleFactor）会在同一 napi_define_properties 数组中重复声明同名属性，
   *    宿主 libace_napi 对默认不可配置属性重定义会抛 TypeError("Cannot define property") 并写入
   *    env->lastException_，导致后续 RegisterSkiaRenderExports 等调用因 napi_pending_exception 全部失败。
   *    按 JS/OpenHarmony 语义保留同名属性最后一次定义，零副作用且完全通用；
   * 2) OpenHarmony libflutter.so：强制向 nativeInit args 注入 --enable-impeller=false 回退 GLES Skia；
   * 3) 阿里无线保镖 libosmss*：对 doCommand 返回值做 64-bit 合法指针护栏，防未初始化 napi_value 炸崩大麦/学习强国。 */
  if (props && count >= 1 && count <= 4096) {
    const NapiPropertyDescriptor *pd = (const NapiPropertyDescriptor *)props;
    int init_idx = -1;
    int is_flutter = 0;
    int docmd_idx = -1;
    int has_dup = 0;
    OhosElfModule *caller_mod = ohos_elf_module_for_addr(__builtin_return_address(0));
    int is_osmss = caller_mod && (strstr(caller_mod->soname, "osmss") || strstr(caller_mod->name, "osmss"));
    for (size_t i = 0; i < count; i++) {
      if (!pd[i].utf8name) continue;
      if (is_osmss && pd[i].method && !strcmp(pd[i].utf8name, "doCommand")) docmd_idx = (int)i;
      if (!strcmp(pd[i].utf8name, "nativeInit") && pd[i].method) init_idx = (int)i;
      if (!strcmp(pd[i].utf8name, "nativeAttach") ||
          !strcmp(pd[i].utf8name, "nativeRunBundleAndSnapshotFromLibrary")) {
        is_flutter = 1;
      }
      if (!has_dup) {
        for (size_t j = i + 1; j < count; j++) {
          if (pd[j].utf8name && !strcmp(pd[i].utf8name, pd[j].utf8name)) {
            has_dup = 1;
            break;
          }
        }
      }
    }
    if (has_dup || (is_flutter && init_idx >= 0) || docmd_idx >= 0) {
      NapiPropertyDescriptor *patched = (NapiPropertyDescriptor *)malloc(count * sizeof *patched);
      if (patched) {
        memcpy(patched, pd, count * sizeof *patched);
        if (is_flutter && init_idx >= 0) {
          g_flutter_orig_native_init = patched[init_idx].method;
          patched[init_idx].method = flutter_native_init_hook;
        }
        if (docmd_idx >= 0) {
          g_osmss_orig_docmd = patched[docmd_idx].method;
          patched[docmd_idx].method = osmss_docmd_hook;
        }
        size_t out_count = has_dup ? ohos_napi_dedup_property_descriptors(patched, count, patched) : count;
        int rc = real_fn(env, obj, out_count, patched);
        free(patched);
        return rc;
      }
    }
  }
  return real_fn(env, obj, count, props);
}

static int host_napi_get_value_string_utf8_safe(void *env, void *val, char *buf,
                                                size_t bufsize, size_t *result) {
  int (*real_fn)(void *, void *, char *, size_t, size_t *) =
      (int (*)(void *, void *, char *, size_t, size_t *))napi_host_sym_raw("napi_get_value_string_utf8");
  if (!real_fn) return NAPI_GENERIC_FAILURE;
  if (!env || !val) {
    if (buf && bufsize > 0) buf[0] = '\0';
    if (result) *result = 0;
    return NAPI_INVALID_ARG;
  }
#ifdef __APPLE__
  if (!ark_napi_value_slot_ok(val, 1)) {
    if (buf && bufsize > 0) buf[0] = '\0';
    if (result) *result = 0;
    return NAPI_STRING_EXPECTED;
  }
#endif
  return real_fn(env, val, buf, bufsize, result);
}

static int host_napi_typeof_safe(void *env, void *val, int *result) {
  int (*real_fn)(void *, void *, int *) =
      (int (*)(void *, void *, int *))napi_host_sym_raw("napi_typeof");
  if (!real_fn) return NAPI_GENERIC_FAILURE;
  if (!env || !val || !result) return NAPI_INVALID_ARG;
#ifdef __APPLE__
  if (!ark_napi_value_slot_ok(val, 0)) {
    *result = NAPI_T_UNDEFINED;
    return NAPI_INVALID_ARG;
  }
#endif
  return real_fn(env, val, result);
}

static int host_napi_get_named_property_safe(void *env, void *obj, const char *utf8name, void **res) {
  int (*real_fn)(void *, void *, const char *, void **) =
      (int (*)(void *, void *, const char *, void **))napi_host_sym_raw("napi_get_named_property");
  if (!real_fn) return NAPI_GENERIC_FAILURE;
  if (!env || !obj || !utf8name || !res) return NAPI_INVALID_ARG;
#ifdef __APPLE__
  if (!ark_napi_value_slot_ok(obj, 1)) {
    *res = NULL;
    return NAPI_OBJECT_EXPECTED;
  }
#endif
  return real_fn(env, obj, utf8name, res);
}

static int host_napi_get_uv_event_loop_bind_ui(void *env, void **loop) {
  int (*real_fn)(void *, void **) =
      (int (*)(void *, void **))napi_host_sym_raw("napi_get_uv_event_loop");
  int st = real_fn ? real_fn(env, loop) : 1;
  if (st == 0 && env) ohos_ffrt_bind_ui_loop_from_napi(env);
  return st;
}

/* --------------------------------------------------------------------------
 * 6. NAPI + OHOS NDK 统一查找入口
 * -------------------------------------------------------------------------- */
typedef struct {
  const char *name;
  void *addr;
} NdkSym;

void *ohos_napi_ndk_lookup(const char *name) {
  if (!name) return NULL;

  /* napi_module_register 始终经过桥接器捕获，同时支持拦截器与向真宿主转发 */
  if (!strcmp(name, "napi_module_register")) return (void *)bridge_napi_module_register;

  /* 1. 优先查询自定义宿主表（previewer-re 注入） */
  pthread_mutex_lock(&g_napi_mu);
  for (size_t i = 0; i < g_custom_table_count; i++) {
    if (g_custom_table[i].name && !strcmp(g_custom_table[i].name, name)) {
      void *addr = g_custom_table[i].addr;
      pthread_mutex_unlock(&g_napi_mu);
      return addr;
    }
  }
  /* 2. 若已绑定宿主 libace_napi / libuv，对全部 napi_* / node_api_* / uv_* 符号零损直通 */
  void *host_dylib = g_host_napi_dylib;
  int is_default = g_host_napi_is_default;
  void *host_uv = g_host_uv_dylib;
  pthread_mutex_unlock(&g_napi_mu);

  if ((host_dylib || is_default) && (!strncmp(name, "napi_", 5) || !strncmp(name, "node_api_", 9))) {
    /* Previewer 宿主 libace_napi 的 napi_call_threadsafe_function_with_priority 强依赖 EventHandler，
     * 单进程 Previewer 环境下必报 "EventHandler feature is not supported" (error 9) 并吞掉所有回调；
     * 强制走 m_call_tsfn_priority 转发至宿主标准 napi_call_threadsafe_function，且放宽小有界队列防 15 is full 丢任务！ */
    if (!strcmp(name, "napi_create_threadsafe_function")) {
      return (void *)host_napi_create_tsfn_unbounded;
    }
    if (!strcmp(name, "napi_call_threadsafe_function_with_priority")) {
      return (void *)m_call_tsfn_priority;
    }
    if (!strcmp(name, "napi_call_function")) {
      return (void *)host_napi_call_function_safe;
    }
    if (!strcmp(name, "napi_define_properties")) {
      return (void *)host_napi_define_properties_bind_ui;
    }
    if (!strcmp(name, "napi_define_class")) {
      return (void *)host_napi_define_class_safe;
    }
    if (!strcmp(name, "napi_get_uv_event_loop")) {
      return (void *)host_napi_get_uv_event_loop_bind_ui;
    }
    if (!strcmp(name, "napi_get_value_string_utf8")) {
      return (void *)host_napi_get_value_string_utf8_safe;
    }
    if (!strcmp(name, "napi_typeof")) {
      return (void *)host_napi_typeof_safe;
    }
    if (!strcmp(name, "napi_get_named_property")) {
      return (void *)host_napi_get_named_property_safe;
    }
    void *hp = dlsym(is_default ? RTLD_DEFAULT : host_dylib, name);
    if (hp) return hp;
  }
  /* 淘宝 libnative_loader.so 等通过 dlsym(libace_napi, "_ZN19NativeModuleManager11GetInstanceEv") 获取宿主单例 */
  if (!strcmp(name, "_ZN19NativeModuleManager11GetInstanceEv")) {
    if (host_dylib || is_default) {
      void *hp = dlsym(is_default ? RTLD_DEFAULT : host_dylib, name);
      if (hp) return hp;
    }
    return (void *)s_nmm_get_instance_fallback;
  }
  if (!strncmp(name, "uv_", 3)) {
#ifdef __APPLE__
    /* macOS libuv.dylib 的同步原语结构体尺寸远大于 musl (rwlock 200B vs 56B, mutex 64B vs 40B, once 16B vs 4B)，
     * 绝不能透传给宿主 libuv.dylib 踩爆 ELF 堆/栈，必须强制走 musl-size-safe 装箱实现！ */
    if (!strcmp(name, "uv_once") || !strncmp(name, "uv_mutex_", 9) ||
        !strncmp(name, "uv_rwlock_", 10) || !strncmp(name, "uv_cond_", 8) ||
        !strncmp(name, "uv_sem_", 7) || !strncmp(name, "uv_key_", 7) ||
        !strncmp(name, "uv_thread_", 10)) {
      void *sp = ohos_ndk_stubs_lookup(name);
      if (sp) return sp;
    }
    /* macOS libuv.dylib 的 uv_loop_t (1072B vs OHOS 848B) 与 uv_poll/tcp/pipe/udp 均大于 OHOS，
     * 经 Shadow 映射表桥接至宿主真实 libuv 事件循环，既 100% 跑真事件循环又绝不踩爆内存！ */
    void *wp = lookup_apple_safe_uv(name);
    if (wp) return wp;
#endif
    if (host_uv) {
      void *up = dlsym(host_uv, name);
      if (up) return up;
    } else if (is_default) {
      void *up = dlsym(RTLD_DEFAULT, name);
      if (up) return up;
    }
  }

  /* 3. 内置 Mini-NAPI 与 OHOS NDK 符号表 */
  static const NdkSym tbl[] = {
      /* NAPI 核心 */
      {"napi_get_undefined", (void *)m_get_undefined},
      {"napi_get_null", (void *)m_get_null},
      {"napi_get_global", (void *)m_get_global},
      {"napi_get_boolean", (void *)m_get_boolean},
      {"napi_typeof", (void *)m_typeof},
      {"napi_create_double", (void *)m_create_double},
      {"napi_create_int32", (void *)m_create_int32},
      {"napi_create_uint32", (void *)m_create_uint32},
      {"napi_create_int64", (void *)m_create_int64},
      {"napi_create_bigint_int64", (void *)m_create_bigint_int64},
      {"napi_create_string_utf8", (void *)m_create_string_utf8},
      {"napi_create_object", (void *)m_create_object},
      {"napi_create_object_with_properties", (void *)m_create_object},
      {"napi_create_array", (void *)m_create_array},
      {"napi_create_array_with_length", (void *)m_create_array_with_length},
      {"napi_create_function", (void *)m_create_function},
      {"napi_create_external", (void *)m_create_external},
      {"napi_create_arraybuffer", (void *)m_create_arraybuffer},
      {"napi_create_error", (void *)m_create_error},
      {"napi_create_type_error", (void *)m_create_error},
      {"napi_create_range_error", (void *)m_create_error},
      {"napi_get_value_double", (void *)m_get_value_double},
      {"napi_get_value_int32", (void *)m_get_value_int32},
      {"napi_get_value_uint32", (void *)m_get_value_uint32},
      {"napi_get_value_int64", (void *)m_get_value_int64},
      {"napi_get_value_bool", (void *)m_get_value_bool},
      {"napi_get_value_string_utf8", (void *)m_get_value_string_utf8},
      {"napi_get_value_external", (void *)m_get_value_external},
      {"napi_get_arraybuffer_info", (void *)m_get_arraybuffer_info},
      {"napi_is_array", (void *)m_is_array},
      {"napi_is_arraybuffer", (void *)m_is_arraybuffer},
      {"napi_get_array_length", (void *)m_get_array_length},
      {"napi_get_element", (void *)m_get_element},
      {"napi_set_element", (void *)m_set_element},
      {"napi_get_cb_info", (void *)m_get_cb_info},
      {"napi_define_properties", (void *)m_define_properties},
      {"napi_set_named_property", (void *)m_set_named_property},
      {"napi_get_named_property", (void *)m_get_named_property},
      {"napi_has_named_property", (void *)m_has_named_property},
      {"napi_set_property", (void *)m_set_property},
      {"napi_get_property", (void *)m_get_property},
      {"napi_call_function", (void *)m_call_function},
      {"napi_define_class", (void *)m_define_class},
      {"napi_wrap", (void *)m_wrap},
      {"napi_unwrap", (void *)m_unwrap},
      {"napi_remove_wrap", (void *)m_remove_wrap},
      {"napi_create_reference", (void *)m_create_reference},
      {"napi_delete_reference", (void *)m_delete_reference},
      {"napi_get_reference_value", (void *)m_get_reference_value},
      {"napi_reference_ref", (void *)m_ref_ref},
      {"napi_reference_unref", (void *)m_ref_unref},
      {"napi_open_handle_scope", (void *)m_scope_open},
      {"napi_close_handle_scope", (void *)m_scope_close},
      {"napi_open_escapable_handle_scope", (void *)m_scope_open},
      {"napi_close_escapable_handle_scope", (void *)m_scope_close},
      {"napi_escape_handle", (void *)m_escape_handle},
      {"napi_throw", (void *)m_throw},
      {"napi_throw_error", (void *)m_throw_error},
      {"napi_throw_type_error", (void *)m_throw_error},
      {"napi_throw_range_error", (void *)m_throw_error},
      {"napi_is_exception_pending", (void *)m_is_exception_pending},
      {"napi_get_and_clear_last_exception", (void *)m_get_and_clear_last_exception},
      {"napi_get_last_error_info", (void *)m_get_last_error_info},
      {"napi_coerce_to_bool", (void *)m_coerce_to_bool},
      {"napi_strict_equals", (void *)m_strict_equals},
      {"napi_set_instance_data", (void *)m_set_instance_data},
      {"napi_get_instance_data", (void *)m_get_instance_data},
      /* NAPI 扩展：TypedArray / Buffer / BigInt / Promise / TSFN / AsyncWork / OHOS */
      {"napi_create_external_arraybuffer", (void *)m_create_external_arraybuffer},
      {"napi_detach_arraybuffer", (void *)m_detach_arraybuffer},
      {"napi_is_detached_arraybuffer", (void *)m_is_detached_arraybuffer},
      {"napi_create_typedarray", (void *)m_create_typedarray},
      {"napi_is_typedarray", (void *)m_is_typedarray},
      {"napi_get_typedarray_info", (void *)m_get_typedarray_info},
      {"napi_create_buffer", (void *)m_create_buffer},
      {"napi_create_buffer_copy", (void *)m_create_buffer_copy},
      {"napi_create_external_buffer", (void *)m_create_external_buffer},
      {"napi_is_buffer", (void *)m_is_buffer},
      {"napi_get_buffer_info", (void *)m_get_buffer_info},
      {"napi_create_dataview", (void *)m_create_dataview},
      {"napi_is_dataview", (void *)m_is_dataview},
      {"napi_get_dataview_info", (void *)m_get_dataview_info},
      {"napi_create_bigint_uint64", (void *)m_create_bigint_uint64},
      {"napi_get_value_bigint_int64", (void *)m_get_value_bigint_int64},
      {"napi_get_value_bigint_uint64", (void *)m_get_value_bigint_uint64},
      {"napi_create_bigint_words", (void *)m_create_bigint_words},
      {"napi_get_value_bigint_words", (void *)m_get_value_bigint_words},
      {"napi_create_promise", (void *)m_create_promise},
      {"napi_resolve_deferred", (void *)m_resolve_deferred},
      {"napi_reject_deferred", (void *)m_reject_deferred},
      {"napi_is_promise", (void *)m_is_promise},
      {"napi_create_threadsafe_function", (void *)m_create_tsfn},
      {"napi_get_threadsafe_function_context", (void *)m_get_tsfn_ctx},
      {"napi_call_threadsafe_function", (void *)m_call_tsfn},
      {"napi_call_threadsafe_function_with_priority", (void *)m_call_tsfn_priority},
      {"napi_type_tag_object", (void *)m_type_tag_object},
      {"napi_check_object_type_tag", (void *)m_check_object_type_tag},
      {"napi_acquire_threadsafe_function", (void *)m_acquire_tsfn},
      {"napi_release_threadsafe_function", (void *)m_release_tsfn},
      {"napi_ref_threadsafe_function", (void *)m_ref_tsfn},
      {"napi_unref_threadsafe_function", (void *)m_unref_tsfn},
      {"napi_create_async_work", (void *)m_create_async_work},
      {"napi_delete_async_work", (void *)m_delete_async_work},
      {"napi_queue_async_work", (void *)m_queue_async_work},
      {"napi_queue_async_work_with_qos", (void *)m_queue_async_work_qos},
      {"napi_cancel_async_work", (void *)m_cancel_async_work},
      {"napi_add_env_cleanup_hook", (void *)m_add_env_cleanup_hook},
      {"napi_remove_env_cleanup_hook", (void *)m_remove_env_cleanup_hook},
      {"napi_get_uv_event_loop", (void *)m_get_uv_event_loop},
      {"napi_load_module", (void *)m_load_module},
      {"napi_load_module_with_info", (void *)m_load_module_with_info},
      {"napi_serialize", (void *)m_serialize},
      {"napi_deserialize", (void *)m_deserialize},
      {"napi_delete_serialization_data", (void *)m_delete_serialization_data},
      {"napi_has_property", (void *)m_has_property},
      {"napi_has_own_property", (void *)m_has_property},
      {"napi_delete_property", (void *)m_delete_property},
      {"napi_get_property_names", (void *)m_get_property_names},
      {"napi_get_all_property_names", (void *)m_get_property_names},
      {"napi_has_element", (void *)m_has_element},
      {"napi_delete_element", (void *)m_delete_element},
      {"napi_new_instance", (void *)m_new_instance},
      {"napi_instanceof", (void *)m_instanceof},
      {"napi_is_error", (void *)m_is_error},
      {"napi_create_date", (void *)m_create_date},
      {"napi_is_date", (void *)m_is_date},
      {"napi_get_date_value", (void *)m_get_date_value},
      {"napi_coerce_to_number", (void *)m_coerce_to_number},
      {"napi_coerce_to_string", (void *)m_coerce_to_string},
      {"napi_coerce_to_object", (void *)m_coerce_to_object},
      {"napi_get_prototype", (void *)m_get_prototype},
      {"napi_get_version", (void *)m_get_version},
      {"napi_create_string_utf16", (void *)m_create_string_utf16},
      {"napi_get_value_string_utf16", (void *)m_get_value_string_utf16},
      {"napi_create_string_latin1", (void *)m_create_string_utf8},
      {"napi_get_value_string_latin1", (void *)m_get_value_string_utf8},
      {"napi_create_symbol", (void *)m_create_symbol},
      {"napi_add_finalizer", (void *)m_add_finalizer},
      {"napi_adjust_external_memory", (void *)m_adjust_external_memory},
      {"napi_object_freeze", (void *)m_noop_ok},
      {"napi_object_seal", (void *)m_noop_ok},
      {"napi_open_callback_scope", (void *)m_scope_open},
      {"napi_close_callback_scope", (void *)m_scope_close},
      {"napi_get_new_target", (void *)m_get_new_target},
      {"napi_is_sendable", (void *)m_is_sendable},
      {"napi_create_sendable_object_with_properties", (void *)m_create_sendable_obj},
      {"napi_create_object_with_named_properties", (void *)m_create_obj_with_named_props},
      {"napi_define_sendable_class", (void *)m_define_sendable_class},
      {"napi_create_strong_sendable_reference", (void *)m_create_strong_sendable_ref},
      {"napi_delete_strong_sendable_reference", (void *)m_delete_reference},
      {"napi_get_strong_sendable_reference_value", (void *)m_get_reference_value},
      {"napi_map_clear", (void *)m_map_clear},
      {"napi_map_delete_property", (void *)m_delete_property},
      {"napi_map_get_entries", (void *)m_get_property_names},
      {"napi_map_get_keys", (void *)m_get_property_names},
      {"napi_map_get_values", (void *)m_map_get_values},
      {"napi_map_get_named_property", (void *)m_get_named_property},
      {"napi_map_get_property", (void *)m_get_property},
      {"napi_map_get_size", (void *)m_map_get_size},
      {"napi_map_has_named_property", (void *)m_has_named_property},
      {"napi_map_has_property", (void *)m_has_property},
      {"napi_map_set_named_property", (void *)m_set_named_property},
      {"napi_map_set_property", (void *)m_set_property},
      {"napi_fatal_error", (void *)m_fatal_error},
      {"napi_fatal_exception", (void *)m_noop_ok},
      {"napi_create_ark_runtime", (void *)m_create_ark_runtime},
      {"napi_destroy_ark_runtime", (void *)m_destroy_ark_runtime},
      /* HiLog (libhilog_ndk.z.so) */
#ifdef __APPLE__
      {"OH_LOG_Print", (void *)ohos_hilog_print_thunk},
#else
      {"OH_LOG_Print", (void *)s_hilog_print},
#endif
      {"OH_LOG_VPrint", (void *)s_hilog_vprint},
      {"OH_LOG_PrintMsg", (void *)s_hilog_print_msg},
      {"OH_LOG_PrintMsgByLen", (void *)s_hilog_print_msg_len},
      {"OH_LOG_IsLoggable", (void *)s_hilog_is_loggable},
      {"OH_LOG_SetCallback", (void *)s_hilog_set_callback},
      {"OH_LOG_SetMinLogLevel", (void *)s_hilog_set_min_level},
      /* Rawfile (librawfile.z.so) */
      {"OH_ResourceManager_InitNativeResourceManager", (void *)s_rm_init},
      {"OH_ResourceManager_ReleaseNativeResourceManager", (void *)s_rm_release},
      {"OH_ResourceManager_OpenRawFile", (void *)s_rm_open_rawfile},
      {"OH_ResourceManager_OpenRawFile64", (void *)s_rm_open_rawfile},
      {"OH_ResourceManager_CloseRawFile", (void *)s_rm_close_rawfile},
      {"OH_ResourceManager_CloseRawFile64", (void *)s_rm_close_rawfile},
      {"OH_ResourceManager_ReadRawFile", (void *)s_rm_read_rawfile},
      {"OH_ResourceManager_ReadRawFile64", (void *)s_rm_read_rawfile64},
      {"OH_ResourceManager_SeekRawFile", (void *)s_rm_seek_rawfile},
      {"OH_ResourceManager_SeekRawFile64", (void *)s_rm_seek_rawfile64},
      {"OH_ResourceManager_GetRawFileSize", (void *)s_rm_get_size},
      {"OH_ResourceManager_GetRawFileSize64", (void *)s_rm_get_size64},
      {"OH_ResourceManager_GetRawFileRemainingLength", (void *)s_rm_get_rem},
      {"OH_ResourceManager_GetRawFileRemainingLength64", (void *)s_rm_get_rem64},
      {"OH_ResourceManager_GetRawFileOffset", (void *)s_rm_get_offset},
      {"OH_ResourceManager_GetRawFileOffset64", (void *)s_rm_get_offset64},
      {"OH_ResourceManager_GetRawFileDescriptor", (void *)s_rm_get_fd},
      {"OH_ResourceManager_GetRawFileDescriptorData", (void *)s_rm_get_fd},
      {"OH_ResourceManager_ReleaseRawFileDescriptor", (void *)s_rm_release_fd},
      {"OH_ResourceManager_ReleaseRawFileDescriptorData", (void *)s_rm_release_fd},
      {"OH_ResourceManager_GetRawFileDescriptor64", (void *)s_rm_get_fd64},
      {"OH_ResourceManager_ReleaseRawFileDescriptor64", (void *)s_rm_release_fd64},
      {"OH_ResourceManager_IsRawDir", (void *)s_rm_is_rawdir},
      {"OH_ResourceManager_OpenRawDir", (void *)s_rm_open_rawdir},
      {"OH_ResourceManager_GetRawFileCount", (void *)s_rm_get_count},
      {"OH_ResourceManager_GetRawFileName", (void *)s_rm_get_name},
      {"OH_ResourceManager_CloseRawDir", (void *)s_rm_close_rawdir},
      {"OH_ResourceManager_AddResource", (void *)s_rm_add_resource},
      /* ResourceManager 媒体 / 字符串 / 配置 (libohresmgr.so) */
      {"OH_ResourceManager_GetMedia", (void *)s_rm_get_media},
      {"OH_ResourceManager_GetMediaData", (void *)s_rm_get_media},
      {"OH_ResourceManager_GetMediaByName", (void *)s_rm_get_media_by_name},
      {"OH_ResourceManager_GetMediaDataByName", (void *)s_rm_get_media_by_name},
      {"OH_ResourceManager_GetMediaBase64", (void *)s_rm_get_media_base64},
      {"OH_ResourceManager_GetMediaBase64ByName", (void *)s_rm_get_media_base64_by_name},
      {"OH_ResourceManager_GetString", (void *)s_rm_get_string},
      {"OH_ResourceManager_GetStringByName", (void *)s_rm_get_string_by_name},
      {"OH_ResourceManager_GetConfiguration", (void *)s_rm_get_configuration},
      {"OH_ResourceManager_ReleaseConfiguration", (void *)s_rm_release_configuration},
  };

  for (size_t i = 0; i < sizeof tbl / sizeof tbl[0]; i++) {
    if (!strcmp(tbl[i].name, name)) return tbl[i].addr;
  }
  void *mp = ohos_media_gl_lookup(name);
  if (mp) return mp;
  void *vp = ohos_vdec_lookup(name);
  if (vp) return vp;
  return ohos_ndk_stubs_lookup(name);
}
