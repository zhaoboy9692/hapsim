/*
 * hapsim NAPI Bridge PoC (macOS ARM64 DYLD_INSERT_LIBRARIES)
 *
 * Proves two transparent hooks into OpenHarmony runtime's libace_napi.dylib so
 * ArkTS code (`import xxx from 'libfoo.so'` or `requireNapi('foo', true)`)
 * executes native functions supplied by an external loader (elf-musl-core):
 *
 *   Mechanism A (Zero-Hook Cache Pre-Registration):
 *     In __attribute__((constructor)), invoke host libace_napi.dylib's exported
 *     `napi_module_register()` with `nm_filename = ""` (empty string) and
 *     `nm_modname = "hapsim_native"`.
 *     Because NativeModuleManager::FindNativeModuleByCache checks:
 *       (cur->fileName[0] == '\0' || strcmp(cur->fileName, candidate) == 0)
 *     any subsequent ArkTS requireNapi('hapsim_native', true) hits the cache
 *     unconditionally without touching disk!
 *
 *   Mechanism B (On-Demand DYLD Interpose of dlopen + fopen):
 *     NativeModuleManager::LoadModuleLibrary calls CheckModuleExist(path)
 *     [which calls fopen(path, "rb")] and then dlopen(path, RTLD_LAZY).
 *     By interposing `_fopen` and `_dlopen` via Mach-O __DATA,__interpose,
 *     on-demand imports like `requireNapi('hapsim_lazy', true)` are caught
 *     when `./module/libhapsim_lazy.dylib` is probed, triggering lazy
 *     registration (in production: calling elf-musl-core's `ohos_elf_dlopen()`
 *     on `<hap>/libs/arm64-v8a/lib<name>.so`)!
 */

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Minimal OpenHarmony NAPI ABI declarations (binary-compatible with libace_napi.dylib) */
typedef struct napi_env__* napi_env;
typedef struct napi_value__* napi_value;
typedef struct napi_callback_info__* napi_callback_info;

typedef enum {
    napi_ok = 0,
} napi_status;

typedef napi_value (*napi_callback)(napi_env env, napi_callback_info info);

typedef struct {
    const char* utf8name;
    napi_value name;
    napi_callback method;
    napi_callback getter;
    napi_callback setter;
    napi_value value;
    uint32_t attributes;
    void* data;
} napi_property_descriptor;

typedef napi_value (*napi_addon_register_func)(napi_env env, napi_value exports);

typedef struct napi_module {
    int nm_version;
    unsigned int nm_flags;
    const char* nm_filename;
    napi_addon_register_func nm_register_func;
    const char* nm_modname;
    void* nm_priv;
    void* reserved[4];
} napi_module;

/* Resolved dynamically from host libace_napi.dylib (RTLD_DEFAULT) */
typedef void (*fn_napi_module_register)(napi_module* mod);
typedef napi_status (*fn_napi_get_cb_info)(napi_env, napi_callback_info, size_t*, napi_value*, napi_value*, void**);
typedef napi_status (*fn_napi_get_value_int32)(napi_env, napi_value, int32_t*);
typedef napi_status (*fn_napi_create_int32)(napi_env, int32_t, napi_value*);
typedef napi_status (*fn_napi_create_string_utf8)(napi_env, const char*, size_t, napi_value*);
typedef napi_status (*fn_napi_define_properties)(napi_env, napi_value, size_t, const napi_property_descriptor*);

static fn_napi_module_register   p_napi_module_register   = NULL;
static fn_napi_get_cb_info       p_napi_get_cb_info       = NULL;
static fn_napi_get_value_int32   p_napi_get_value_int32   = NULL;
static fn_napi_create_int32      p_napi_create_int32      = NULL;
static fn_napi_create_string_utf8 p_napi_create_string_utf8 = NULL;
static fn_napi_define_properties p_napi_define_properties = NULL;

static int resolve_host_napi(void) {
    if (p_napi_module_register) return 1;
    p_napi_module_register    = (fn_napi_module_register)dlsym(RTLD_DEFAULT, "napi_module_register");
    p_napi_get_cb_info        = (fn_napi_get_cb_info)dlsym(RTLD_DEFAULT, "napi_get_cb_info");
    p_napi_get_value_int32    = (fn_napi_get_value_int32)dlsym(RTLD_DEFAULT, "napi_get_value_int32");
    p_napi_create_int32       = (fn_napi_create_int32)dlsym(RTLD_DEFAULT, "napi_create_int32");
    p_napi_create_string_utf8 = (fn_napi_create_string_utf8)dlsym(RTLD_DEFAULT, "napi_create_string_utf8");
    p_napi_define_properties  = (fn_napi_define_properties)dlsym(RTLD_DEFAULT, "napi_define_properties");
    return p_napi_module_register != NULL && p_napi_define_properties != NULL;
}

static napi_value js_add(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value argv[2] = {NULL, NULL};
    int32_t a = 0, b = 0;
    if (p_napi_get_cb_info(env, info, &argc, argv, NULL, NULL) == napi_ok && argc >= 2) {
        p_napi_get_value_int32(env, argv[0], &a);
        p_napi_get_value_int32(env, argv[1], &b);
    }
    napi_value res = NULL;
    p_napi_create_int32(env, a + b, &res);
    fprintf(stderr, "[hapsim-napi-poc] js_add(%d, %d) -> %d\n", a, b, a + b);
    return res;
}

static napi_value js_mul(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value argv[2] = {NULL, NULL};
    int32_t a = 0, b = 0;
    if (p_napi_get_cb_info(env, info, &argc, argv, NULL, NULL) == napi_ok && argc >= 2) {
        p_napi_get_value_int32(env, argv[0], &a);
        p_napi_get_value_int32(env, argv[1], &b);
    }
    napi_value res = NULL;
    p_napi_create_int32(env, a * b, &res);
    fprintf(stderr, "[hapsim-napi-poc] js_mul(%d, %d) -> %d\n", a, b, a * b);
    return res;
}

static napi_value init_preloaded_module(napi_env env, napi_value exports) {
    napi_value tag_val = NULL;
    p_napi_create_string_utf8(env, "cache_hit", 9, &tag_val);
    napi_property_descriptor desc[] = {
        {"add", NULL, js_add, NULL, NULL, NULL, 0, NULL},
        {"tag", NULL, NULL, NULL, NULL, tag_val, 0, NULL},
    };
    p_napi_define_properties(env, exports, 2, desc);
    fprintf(stderr, "[hapsim-napi-poc] init_preloaded_module('hapsim_native') invoked!\n");
    return exports;
}

static napi_value init_lazy_module(napi_env env, napi_value exports) {
    napi_value tag_val = NULL;
    p_napi_create_string_utf8(env, "interpose_lazy", 14, &tag_val);
    napi_property_descriptor desc[] = {
        {"mul", NULL, js_mul, NULL, NULL, NULL, 0, NULL},
        {"tag", NULL, NULL, NULL, NULL, tag_val, 0, NULL},
    };
    p_napi_define_properties(env, exports, 2, desc);
    fprintf(stderr, "[hapsim-napi-poc] init_lazy_module('hapsim_lazy') invoked!\n");
    return exports;
}

static napi_module g_preloaded_mod = {
    .nm_version = 1,
    .nm_flags = 0,
    .nm_filename = "",
    .nm_register_func = init_preloaded_module,
    /*
     * When ArkTS calls requireNapi('hapsim_native', true) [isAppModule=1],
     * NativeModuleManager::LoadNativeModule looks up cache key "default/hapsim_native".
     */
    .nm_modname = "default/hapsim_native",
    .nm_priv = NULL,
    .reserved = {NULL, NULL, NULL, NULL},
};

static napi_module g_lazy_mod = {
    .nm_version = 1,
    .nm_flags = 0,
    .nm_filename = "",
    .nm_register_func = init_lazy_module,
    .nm_modname = "hapsim_lazy",
    .nm_priv = NULL,
    .reserved = {NULL, NULL, NULL, NULL},
};

/* Mechanism A: pre-register during dylib constructor */
__attribute__((constructor))
static void hapsim_napi_poc_init(void) {
    if (resolve_host_napi()) {
        fprintf(stderr, "[hapsim-napi-poc] constructor: pre-registering 'hapsim_native' into host NativeModuleManager\n");
        p_napi_module_register(&g_preloaded_mod);
    } else {
        fprintf(stderr, "[hapsim-napi-poc] constructor: libace_napi not yet loaded, will register on demand\n");
    }
}

/* Mechanism B: Mach-O __DATA,__interpose for fopen() & dlopen() */
static int g_lazy_registered = 0;

static FILE* my_fopen(const char* path, const char* mode) {
    if (path && strstr(path, "libhapsim_lazy.dylib") != NULL) {
        fprintf(stderr, "[hapsim-napi-poc] INTERPOSED fopen('%s') -> pretending file exists for lazy ELF load!\n", path);
        /* Return a valid FILE* so CheckModuleExist() returns true and proceeds to dlopen() */
        return fopen("/dev/null", "rb");
    }
    return fopen(path, mode);
}

static void* my_dlopen(const char* path, int mode) {
    if (path && strstr(path, "libhapsim_lazy.dylib") != NULL) {
        fprintf(stderr, "[hapsim-napi-poc] INTERPOSED dlopen('%s') -> registering lazy NAPI module on demand!\n", path);
        if (!g_lazy_registered && resolve_host_napi()) {
            /*
             * NOTE: In production hapsim, this calls elf-musl-core:
             *   ohos_elf_dlopen("<hap_dir>/libs/arm64-v8a/lib<name>.so")
             * whose .init_array triggers napi_module_register() -> host libace_napi!
             */
            p_napi_module_register(&g_lazy_mod);
            g_lazy_registered = 1;
        }
        /* Return non-null fake handle (RTLD_MAIN_ONLY or self) so FindNativeModuleByDisk sees success */
        return dlopen(NULL, RTLD_LAZY);
    }
    return dlopen(path, mode);
}

typedef struct {
    const void* replacement;
    const void* replacee;
} dyld_interpose_tuple_t;

__attribute__((used, section("__DATA,__interpose")))
static const dyld_interpose_tuple_t g_interposes[] = {
    {(const void*)my_fopen,  (const void*)fopen},
    {(const void*)my_dlopen, (const void*)dlopen},
};
