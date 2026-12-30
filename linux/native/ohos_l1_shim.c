/*
 * ohos_l1_shim.c — User-space Linux ARM64 shim for OHOS L1-Core runtime
 * (libark_jsruntime.so + libace_napi.z.so).
 *
 * Replaces kernel/daemon-bound OHOS system libraries identified in docs/linux-arm64-port.md:
 *   1. /dev/ashmem (libutils.z.so)      -> Linux memfd_create(2) + ftruncate + F_ADD_SEALS
 *   2. /dev/__parameters__ (begetutil)  -> In-memory KV store seeded with BRE-AL80 real device props
 *   3. /dev/unix/socket/hilogInput      -> Direct stderr / registered log callback
 *   4. /dev/xpm & libjit_code_sign.z.so -> Safe no-op success stubs
 *   5. libffrt.so / libqos.z.so / libucollection_client / HiSysEvent / HiTrace -> Safe stubs
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif
#ifndef MFD_ALLOW_SEALING
#define MFD_ALLOW_SEALING 0x0002U
#endif
#ifndef F_ADD_SEALS
#define F_ADD_SEALS 1033
#endif
#ifndef F_SEAL_WRITE
#define F_SEAL_WRITE 0x0008
#endif

/* ---------------- 1. Ashmem -> Linux memfd_create(2) ---------------- */

int hapsim_ashmem_create(const char *name, size_t size) {
    const char *label = (name && name[0]) ? name : "ohos_ashmem";
    int fd = (int)syscall(SYS_memfd_create, label, MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) {
        fd = (int)syscall(SYS_memfd_create, label, MFD_CLOEXEC);
    }
    if (fd < 0) return -1;
    if (size > 0 && ftruncate(fd, (off_t)size) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

int hapsim_ashmem_size(int fd) {
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0) return -1;
    return (int)st.st_size;
}

int hapsim_ashmem_set_prot(int fd, int prot) {
    if (fd < 0) return -1;
    if ((prot & PROT_WRITE) == 0) {
        (void)fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE);
    }
    return 0;
}

/* C++ mangled aliases exported by OHOS libutils.z.so */
int _ZN4OHOS12AshmemCreateEPKcm(const char *name, size_t size) {
    return hapsim_ashmem_create(name, size);
}
int _ZN4OHOS13AshmemGetSizeEi(int fd) {
    return hapsim_ashmem_size(fd);
}
int _ZN4OHOS13AshmemSetProtEii(int fd, int prot) {
    return hapsim_ashmem_set_prot(fd, prot);
}

/* ---------------- 2. OHOS System Parameters (in-memory KV store) ---------------- */

#define MAX_PARAMS 128

typedef struct {
    char key[96];
    char val[128];
} ParamEntry;

static pthread_mutex_t g_param_lock = PTHREAD_MUTEX_INITIALIZER;
static ParamEntry g_params[MAX_PARAMS];
static size_t g_param_count = 0;
static int g_params_seeded = 0;

static void seed_default_params_locked(void) {
    if (g_params_seeded) return;
    g_params_seeded = 1;
    static const struct { const char *k; const char *v; } defaults[] = {
        { "const.product.devicetype",       "phone" },
        { "const.product.brand",            "HUAWEI" },
        { "const.product.manufacturer",     "HUAWEI" },
        { "const.product.model",            "BRE-AL80" },
        { "const.product.name",             "BRE-AL80" },
        { "const.product.cpu.abilist",      "arm64-v8a" },
        { "const.product.software.version", "OpenHarmony 6.0.0.47" },
        { "const.ohos.apiversion",          "20" },
        { "const.ohos.releasetype",         "Release" },
        { "const.product.dfx.fans.stage",   "0" },
        { "persist.ark.properties",         "-1" },
        { "persist.ace.debug.enabled",      "0" },
        { "persist.ace.trace.enabled",      "0" },
        { "debug.graphic.overdraw",         "false" },
        { "ohos.boot.sn",                   "HAPSIMARM640001" },
    };
    size_t n = sizeof(defaults) / sizeof(defaults[0]);
    for (size_t i = 0; i < n && g_param_count < MAX_PARAMS; i++) {
        snprintf(g_params[g_param_count].key, sizeof(g_params[g_param_count].key), "%s", defaults[i].k);
        snprintf(g_params[g_param_count].val, sizeof(g_params[g_param_count].val), "%s", defaults[i].v);
        g_param_count++;
    }
}

int hapsim_ohos_param_set(const char *key, const char *value) {
    if (!key || !value) return -1;
    pthread_mutex_lock(&g_param_lock);
    seed_default_params_locked();
    for (size_t i = 0; i < g_param_count; i++) {
        if (strcmp(g_params[i].key, key) == 0) {
            snprintf(g_params[i].val, sizeof(g_params[i].val), "%s", value);
            pthread_mutex_unlock(&g_param_lock);
            return 0;
        }
    }
    if (g_param_count < MAX_PARAMS) {
        snprintf(g_params[g_param_count].key, sizeof(g_params[g_param_count].key), "%s", key);
        snprintf(g_params[g_param_count].val, sizeof(g_params[g_param_count].val), "%s", value);
        g_param_count++;
        pthread_mutex_unlock(&g_param_lock);
        return 0;
    }
    pthread_mutex_unlock(&g_param_lock);
    return -2;
}

int hapsim_ohos_param_get(const char *key, const char *def, char *value, unsigned int len) {
    if (!key || !value || len == 0) return -1;
    pthread_mutex_lock(&g_param_lock);
    seed_default_params_locked();
    for (size_t i = 0; i < g_param_count; i++) {
        if (strcmp(g_params[i].key, key) == 0) {
            size_t n = strlen(g_params[i].val);
            if (n >= len) n = len - 1;
            memcpy(value, g_params[i].val, n);
            value[n] = '\0';
            pthread_mutex_unlock(&g_param_lock);
            return (int)n;
        }
    }
    pthread_mutex_unlock(&g_param_lock);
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

/* Standard OHOS libbegetutil.z.so C entry points */
int GetParameter(const char *key, const char *def, char *value, unsigned int len) {
    return hapsim_ohos_param_get(key, def, value, len);
}
int SetParameter(const char *key, const char *value) {
    return hapsim_ohos_param_set(key, value);
}
int WatchParameter(const char *keyprefix, void (*callback)(const char *, const char *, void *), void *context) {
    (void)keyprefix; (void)callback; (void)context;
    return 0;
}
int RemoveParameterWatcher(const char *keyprefix, void (*callback)(const char *, const char *, void *), void *context) {
    (void)keyprefix; (void)callback; (void)context;
    return 0;
}

/* ---------------- 3. HiLog / HiTrace / HiSysEvent ---------------- */

typedef void (*hapsim_l1_log_cb)(int level, unsigned int domain, const char *tag, const char *msg);
static hapsim_l1_log_cb g_log_cb = NULL;

void hapsim_ohos_set_log_callback(hapsim_l1_log_cb cb) {
    g_log_cb = cb;
}

static void emit_log(int level, unsigned int domain, const char *tag, const char *fmt, va_list ap) {
    char buf[1024];
    vsnprintf(buf, sizeof(buf), fmt ? fmt : "", ap);
    if (g_log_cb) {
        g_log_cb(level, domain, tag ? tag : "OHOS", buf);
    } else if (getenv("HAPSIM_L1_LOG_VERBOSE")) {
        fprintf(stderr, "[ohos-l1/%x/%s] %s\n", domain, tag ? tag : "OHOS", buf);
    }
}

bool HiLogIsLoggable(unsigned int domain, const char *tag, int level) {
    (void)domain; (void)tag;
    return level >= 4; /* INFO+ */
}

int HiLogPrint(int type, int level, unsigned int domain, const char *tag, const char *fmt, ...) {
    (void)type;
    va_list ap;
    va_start(ap, fmt);
    emit_log(level, domain, tag, fmt, ap);
    va_end(ap);
    return 0;
}

int HiLogPrintDictNew(int type, int level, unsigned int domain, const char *tag,
                      unsigned int uuid, unsigned int fmt_offset, const char *fmt, ...) {
    (void)type; (void)uuid; (void)fmt_offset;
    va_list ap;
    va_start(ap, fmt);
    emit_log(level, domain, tag, fmt, ap);
    va_end(ap);
    return 0;
}

int OH_LOG_Print(int type, int level, unsigned int domain, const char *tag, const char *fmt, ...) {
    (void)type;
    va_list ap;
    va_start(ap, fmt);
    emit_log(level, domain, tag, fmt, ap);
    va_end(ap);
    return 0;
}

/* ---------------- 4. JitCodeSign / FFRT / QOS / UCollection safe stubs ---------------- */

int _ZN4OHOS8Security8CodeSign13JitCodeSigner16ValidateCodeCopyEPjPhi(void *self, uint32_t *ins, uint8_t *dst, int size) {
    (void)self;
    if (ins && dst && size > 0) {
        memcpy(dst, ins, (size_t)size);
    }
    return 0;
}

void _ZN4OHOS8Security8CodeSign13JitCodeSigner8FlushLogEv(void *self) {
    (void)self;
}

void _ZN4OHOS8Security8CodeSign10PACSignCtxD1Ev(void *self) {
    (void)self;
}

void *ffrt_get_cur_task(void) { return NULL; }
int ffrt_task_get_tid(void *task) { (void)task; return (int)syscall(SYS_gettid); }
uint64_t ffrt_this_task_get_id(void) { return 0; }
uint64_t ffrt_get_cur_cached_task_id(void) { return 0; }
int ffrt_get_current_coroutine_stack(void **addr, size_t *size) {
    if (addr) *addr = NULL;
    if (size) *size = 0;
    return -1;
}

int _ZN4OHOS3QOS20SetQosForOtherThreadENS0_8QosLevelEi(int level, int tid) {
    (void)level; (void)tid;
    return 0;
}
int _ZN4OHOS3QOS22ResetQosForOtherThreadEi(int tid) {
    (void)tid;
    return 0;
}
