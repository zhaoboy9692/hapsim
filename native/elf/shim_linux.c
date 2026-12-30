#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "ohos_internal.h"

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <locale.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

/* --------------------------------------------------------------------------
 * Linux ARM64 平台适配层 (musl ARM64 -> glibc ARM64 / Linux Kernel)
 *
 * Linux ARM64 与 OHOS musl ARM64 共用：
 * - 相同的 Linux 内核 syscall ABI（裸 svc #0 直接原生透传）
 * - 相同的 AAPCS64 变参 ABI（va_list / 128-bit long double 无需跳板）
 * - 相同的 errno 编号、struct stat、fcntl/open 标志、epoll/eventfd/futex
 *
 * 重点桥接差异：
 * 1. pthread_mutex_t (musl 40B vs glibc aarch64 48B)、pthread_attr_t (56B vs 64B)、
 *    pthread_cond_t / pthread_rwlock_t / sem_t 采用指针装箱避免越界踩栈；
 * 2. musl pthread_mutexattr_t / pthread_condattr_t 为 4 字节 unsigned；
 * 3. OHOS musl CRT 符号：__stack_chk_guard / __at_fini / set_fatal_message /
 *    __register_frame_info / __deregister_frame_info / stdin / stdout / stderr；
 * 4. 沙箱路径映射、libboundscheck.so、dlopen/dlsym/dladdr/dl_iterate_phdr。
 * -------------------------------------------------------------------------- */

int ohos_errno_to_linux(int host_errno) { return host_errno; }
int ohos_errno_to_host(int linux_errno) { return linux_errno; }
void ohos_set_errno(int host_errno) { errno = host_errno; }
int *ohos_errno_location(void) { return __errno_location(); }
void ohos_errno_restore(int host_err, int linux_err) { (void)linux_err; errno = host_err; }
long ohos_gettid(void) { return syscall(SYS_gettid); }

/* --------------------------------------------------------------------------
 * 沙箱路径前缀重映射（/proc/self/ 在 Linux 上可直接走内核或按需拦截）
 * -------------------------------------------------------------------------- */
#define MAX_PATH_MAPS 32
typedef struct {
  char virt[256];
  char host[768];
  size_t vlen;
} PathMap;

static PathMap g_path_maps[MAX_PATH_MAPS];
static int g_path_map_count = 0;
static pthread_mutex_t g_path_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_proc_name[128] = "com.hapsim.app";

void ohos_elf_set_process_name(const char *bundle_name) {
  if (!bundle_name || !bundle_name[0]) return;
  pthread_mutex_lock(&g_path_mu);
  strlcpy(g_proc_name, bundle_name, sizeof g_proc_name);
  pthread_mutex_unlock(&g_path_mu);
}

int ohos_elf_add_path_map(const char *virtual_prefix, const char *host_prefix) {
  if (!virtual_prefix || !host_prefix || !virtual_prefix[0] || !host_prefix[0]) return -1;
  pthread_mutex_lock(&g_path_mu);
  for (int i = 0; i < g_path_map_count; i++) {
    if (strcmp(g_path_maps[i].virt, virtual_prefix) == 0) {
      strlcpy(g_path_maps[i].host, host_prefix, sizeof g_path_maps[i].host);
      pthread_mutex_unlock(&g_path_mu);
      return 0;
    }
  }
  if (g_path_map_count >= MAX_PATH_MAPS) {
    pthread_mutex_unlock(&g_path_mu);
    return -1;
  }
  PathMap *pm = &g_path_maps[g_path_map_count++];
  strlcpy(pm->virt, virtual_prefix, sizeof pm->virt);
  strlcpy(pm->host, host_prefix, sizeof pm->host);
  pm->vlen = strlen(pm->virt);
  pthread_mutex_unlock(&g_path_mu);
  return 0;
}

static void mkdir_p_host(const char *path) {
  if (!path || !path[0]) return;
  char tmp[1024];
  size_t n = strlcpy(tmp, path, sizeof tmp);
  if (n == 0 || n >= sizeof tmp) return;
  while (n > 1 && tmp[n - 1] == '/') tmp[--n] = '\0';
  for (char *p = tmp + 1; *p; p++) {
    if (*p == '/') {
      *p = '\0';
      (void)mkdir(tmp, 0755);
      *p = '/';
    }
  }
  (void)mkdir(tmp, 0755);
}

static const char *ensure_sandbox_root(void) {
  static char g_sb_root[768];
  static pthread_mutex_t g_sb_mu = PTHREAD_MUTEX_INITIALIZER;
  const char *env = getenv("HAPSIM_SANDBOX_DIR");
  if (env && env[0]) {
    pthread_mutex_lock(&g_sb_mu);
    if (strcmp(g_sb_root, env) != 0) {
      strlcpy(g_sb_root, env, sizeof g_sb_root);
      mkdir_p_host(g_sb_root);
    }
    pthread_mutex_unlock(&g_sb_mu);
    return g_sb_root;
  }
  pthread_mutex_lock(&g_sb_mu);
  if (!g_sb_root[0]) {
    snprintf(g_sb_root, sizeof g_sb_root, "/tmp/hapsim_sandbox_%u", (unsigned)getuid());
    mkdir_p_host(g_sb_root);
  }
  pthread_mutex_unlock(&g_sb_mu);
  return g_sb_root;
}

static int is_standard_sandbox_base(const char *p) {
  return !strcmp(p, "/data") || !strcmp(p, "/data/app") ||
         !strcmp(p, "/data/storage") ||
         !strcmp(p, "/data/storage/el1") || !strcmp(p, "/data/storage/el2") ||
         !strcmp(p, "/data/storage/el1/base") || !strcmp(p, "/data/storage/el2/base") ||
         !strcmp(p, "/data/storage/el1/bundle") ||
         !strcmp(p, "/data/storage/el2/base/files") ||
         !strcmp(p, "/data/storage/el2/base/cache") ||
         !strcmp(p, "/data/storage/el2/base/cache/web") ||
         !strcmp(p, "/data/storage/el2/base/temp") ||
         !strcmp(p, "/data/storage/el2/base/preferences") ||
         !strcmp(p, "/data/storage/el2/database") ||
         !strcmp(p, "/data/storage/el1/base/files") ||
         !strcmp(p, "/data/storage/el1/base/cache");
}

static void resolve_hap_fallback(char *out, size_t outsz) {
  if (!out || !out[0]) return;
  size_t olen = strlen(out);
  if (olen < 5) return;
  const char *ext = out + olen - 4;
  if (strcmp(ext, ".hap") != 0 && strcmp(ext, ".hsp") != 0) return;
  if (access(out, F_OK) == 0) return;
  const char *unp = strstr(out, "/unpacked/");
  if (unp) {
    const char *after = unp + 10;
    char alt[1024];
    int n = snprintf(alt, sizeof alt, "%.*s/apps/%s", (int)(unp - out), out, after);
    if (n > 0 && (size_t)n < sizeof alt && access(alt, F_OK) == 0) {
      strlcpy(out, alt, outsz);
      return;
    }
    const char *first_slash = strchr(after, '/');
    const char *last_slash = strrchr(after, '/');
    if (first_slash && last_slash && last_slash > first_slash) {
      n = snprintf(alt, sizeof alt, "%.*s/apps/%.*s/%s",
                   (int)(unp - out), out,
                   (int)(first_slash - after), after,
                   last_slash + 1);
      if (n > 0 && (size_t)n < sizeof alt && access(alt, F_OK) == 0) {
        strlcpy(out, alt, outsz);
        return;
      }
    }
  }
  const char *fname = strrchr(out, '/');
  fname = fname ? (fname + 1) : out;
  if (fname[0] && g_proc_name[0]) {
    char alt[1024];
    const char *wt = strstr(out, "/work/tmp/");
    if (wt) {
      int n = snprintf(alt, sizeof alt, "%.*s/work/apps/%s/%s",
                       (int)(wt - out), out, g_proc_name, fname);
      if (n > 0 && (size_t)n < sizeof alt && access(alt, F_OK) == 0) {
        strlcpy(out, alt, outsz);
        return;
      }
    }
    const char *root = getenv("HAPSIM_ROOT");
    if (root && root[0]) {
      int n = snprintf(alt, sizeof alt, "%s/work/apps/%s/%s", root, g_proc_name, fname);
      if (n > 0 && (size_t)n < sizeof alt && access(alt, F_OK) == 0) {
        strlcpy(out, alt, outsz);
        return;
      }
    }
  }
}

int ohos_map_path(const char *in, char *out, size_t outsz) {
  if (!in || !out || !outsz) return 0;
  char norm[1024];
  size_t inlen = strlcpy(norm, in, sizeof norm);
  if (inlen >= sizeof norm) inlen = sizeof norm - 1;
  while (inlen > 1 && norm[inlen - 1] == '/') norm[--inlen] = '\0';
  char rewritten[1024];
  if (!strncmp(norm, "/data/app/el1/bundle/public/", 28)) {
    const char *after_pub = norm + 28;
    const char *slash = strchr(after_pub, '/');
    int rn = slash ? snprintf(rewritten, sizeof rewritten, "/data/storage/el1/bundle%s", slash)
                   : snprintf(rewritten, sizeof rewritten, "/data/storage/el1/bundle");
    if (rn > 0 && (size_t)rn < sizeof rewritten) {
      strlcpy(norm, rewritten, sizeof norm);
      inlen = (size_t)rn;
    }
  }
  in = norm;
  /* Linux 容器/宿主下将鸿蒙 CA 路径映射至标准系统 CA 根证书 */
  if (!strcmp(in, "/etc/security/cacerts.pem") ||
      !strcmp(in, "/etc/security/certificates/cacerts.pem") ||
      !strcmp(in, "/system/etc/security/certificates/cacerts.pem")) {
    strlcpy(out, "/etc/ssl/certs/ca-certificates.crt", outsz);
    return 1;
  }
  static const char *const ca_dirs[] = {
      "/system/etc/security/certificates",
      "/etc/security/certificates",
      "/system/etc/security/cacerts",
      NULL,
  };
  for (int i = 0; ca_dirs[i]; i++) {
    size_t dl = strlen(ca_dirs[i]);
    if (!strncmp(in, ca_dirs[i], dl) && (in[dl] == '\0' || in[dl] == '/')) {
      snprintf(out, outsz, "/etc/ssl/certs%s", in + dl);
      return 1;
    }
  }
  if (!strcmp(in, "/system/etc/group") && access("/etc/group", R_OK) == 0) {
    strlcpy(out, "/etc/group", outsz);
    return 1;
  }
  if (!strcmp(in, "/system/etc/openssl.cnf") && access("/etc/ssl/openssl.cnf", R_OK) == 0) {
    strlcpy(out, "/etc/ssl/openssl.cnf", outsz);
    return 1;
  }
  if (!strcmp(in, "/system/etc/dcm_server_url.conf") ||
      !strcmp(in, "/system/etc/PCID.sc") ||
      !strcmp(in, "/preload/etc/param/meta.para") ||
      !strcmp(in, "/mnt/hmdfs") || !strncmp(in, "/mnt/hmdfs/", 11)) {
    static char lroot[128];
    static int lready = 0;
    if (!lready) {
      snprintf(lroot, sizeof lroot, "/tmp/hapsim_ohos_sys_%u", (unsigned)getuid());
      char p[512];
      snprintf(p, sizeof p, "%s/mnt/hmdfs/100/non_account/cloud_merge_view/data", lroot);
      mkdir_p_host(p);
      snprintf(p, sizeof p, "%s/mnt/hmdfs/100/account", lroot);
      mkdir_p_host(p);
      snprintf(p, sizeof p, "%s/mnt/hmdfs/100/cloud", lroot);
      mkdir_p_host(p);
      snprintf(p, sizeof p, "%s/preload/etc/param", lroot);
      mkdir_p_host(p);
      snprintf(p, sizeof p, "%s/system/etc", lroot);
      mkdir_p_host(p);
      const char *fnames[3] = {"/preload/etc/param/meta.para", "/system/etc/dcm_server_url.conf", "/system/etc/PCID.sc"};
      for (int k = 0; k < 3; k++) {
        snprintf(p, sizeof p, "%s%s", lroot, fnames[k]);
        if (access(p, F_OK) != 0) {
          FILE *fp = fopen(p, "wb");
          if (fp) { fputs("ohos=1\n", fp); fclose(fp); }
        }
      }
      lready = 1;
    }
    snprintf(out, outsz, "%s%s", lroot, in);
    return 1;
  }
  pthread_mutex_lock(&g_path_mu);
  int best = -1;
  size_t best_len = 0;
  int is_ancestor = 0;
  for (int i = 0; i < g_path_map_count; i++) {
    const PathMap *pm = &g_path_maps[i];
    if (!strncmp(in, pm->virt, pm->vlen) && (in[pm->vlen] == '/' || in[pm->vlen] == '\0')) {
      if (pm->vlen > best_len) {
        best = i;
        best_len = pm->vlen;
      }
    } else if (inlen < pm->vlen && !strncmp(pm->virt, in, inlen) && pm->virt[inlen] == '/') {
      is_ancestor = 1;
    }
  }
  if (best >= 0) {
    snprintf(out, outsz, "%s%s", g_path_maps[best].host, in + g_path_maps[best].vlen);
    pthread_mutex_unlock(&g_path_mu);
    resolve_hap_fallback(out, outsz);
    if (is_standard_sandbox_base(in)) mkdir_p_host(out);
    return 1;
  }
  pthread_mutex_unlock(&g_path_mu);
  if (is_ancestor || !strcmp(in, "/data") || !strncmp(in, "/data/", 6)) {
    const char *sb = ensure_sandbox_root();
    if (!strcmp(in, "/data") || !strcmp(in, "/data/storage") || !strcmp(in, "/data/app") ||
        (is_ancestor && strncmp(in, "/data/", 6) != 0)) {
      snprintf(out, outsz, "%s", sb);
    } else if (!strncmp(in, "/data/storage/", 14)) {
      snprintf(out, outsz, "%s/%s", sb, in + 14);
    } else {
      snprintf(out, outsz, "%s/%s", sb, in + 1);
    }
    if (is_standard_sandbox_base(in) || is_ancestor) mkdir_p_host(out);
    return 1;
  }
  strlcpy(out, in, outsz);
  return 0;
}

int ohos_is_virtual_proc_path(const char *path) { (void)path; return 0; }
int ohos_try_open_virtual_proc(const char *path, int flags) { (void)path; (void)flags; return -2; }
ssize_t ohos_try_readlink_virtual_proc(const char *path, char *buf, size_t bufsz) {
  (void)path; (void)buf; (void)bufsz;
  return -2;
}
void ohos_stat_to_linux(const struct stat *host, void *out) { memcpy(out, host, sizeof *host); }

/* --------------------------------------------------------------------------
 * musl -> glibc aarch64 pthread 指针装箱（防止 musl 40B mutex 写爆 glibc 48B）
 * -------------------------------------------------------------------------- */
typedef struct { _Atomic(void *) host; } HostShell;
static inline HostShell *shell_of(void *obj) { return (HostShell *)(((uintptr_t)obj + 7u) & ~(uintptr_t)7u); }
static inline int is_unboxed(void *p) { return (uintptr_t)p < 0x100000u; }

static pthread_mutex_t *ensure_mutex(void *m) {
  HostShell *s = shell_of(m);
  void *h = atomic_load(&s->host);
  if (!is_unboxed(h)) return (pthread_mutex_t *)h;
  pthread_mutex_t *n = malloc(sizeof *n);
  pthread_mutexattr_t a;
  pthread_mutexattr_init(&a);
  int kind = (*(int *)m) & 3;
  pthread_mutexattr_settype(&a, kind == 1 ? PTHREAD_MUTEX_RECURSIVE : kind == 2 ? PTHREAD_MUTEX_ERRORCHECK : PTHREAD_MUTEX_NORMAL);
  pthread_mutex_init(n, &a);
  pthread_mutexattr_destroy(&a);
  if (atomic_compare_exchange_strong(&s->host, &h, n)) return n;
  pthread_mutex_destroy(n);
  free(n);
  return (pthread_mutex_t *)atomic_load(&s->host);
}

static int s_mutexattr_init(uint32_t *a) { *a = 0; return 0; }
static int s_mutexattr_destroy(uint32_t *a) { (void)a; return 0; }
static int s_mutexattr_settype(uint32_t *a, int t) { *a = (*a & ~3u) | ((uint32_t)t & 3u); return 0; }
static int s_mutexattr_gettype(const uint32_t *a, int *t) { *t = (int)(*a & 3u); return 0; }
static int s_mutexattr_setpshared(uint32_t *a, int p) { (void)a; (void)p; return 0; }
static int s_mutexattr_setprotocol(uint32_t *a, int p) { (void)a; (void)p; return 0; }

static int s_mutex_init(void *m, const uint32_t *attr) {
  pthread_mutex_t *n = malloc(sizeof *n);
  pthread_mutexattr_t a;
  pthread_mutexattr_init(&a);
  int t = attr ? (int)(*attr & 3u) : 0;
  pthread_mutexattr_settype(&a, t == 1 ? PTHREAD_MUTEX_RECURSIVE : t == 2 ? PTHREAD_MUTEX_ERRORCHECK : PTHREAD_MUTEX_NORMAL);
  int r = pthread_mutex_init(n, &a);
  pthread_mutexattr_destroy(&a);
  atomic_store(&shell_of(m)->host, n);
  return r;
}
static int s_mutex_destroy(void *m) {
  void *h = atomic_exchange(&shell_of(m)->host, NULL);
  if (!is_unboxed(h)) {
    pthread_mutex_destroy((pthread_mutex_t *)h);
    free(h);
  }
  return 0;
}
static int s_mutex_lock(void *m) { return pthread_mutex_lock(ensure_mutex(m)); }
static int s_mutex_trylock(void *m) { return pthread_mutex_trylock(ensure_mutex(m)); }
static int s_mutex_unlock(void *m) { return pthread_mutex_unlock(ensure_mutex(m)); }

static pthread_cond_t *ensure_cond(void *c) {
  HostShell *s = shell_of(c);
  void *h = atomic_load(&s->host);
  if (!is_unboxed(h)) return (pthread_cond_t *)h;
  pthread_cond_t *n = malloc(sizeof *n);
  pthread_cond_init(n, NULL);
  if (atomic_compare_exchange_strong(&s->host, &h, n)) return n;
  pthread_cond_destroy(n);
  free(n);
  return (pthread_cond_t *)atomic_load(&s->host);
}
static int s_condattr_init(uint32_t *a) { *a = 0; return 0; }
static int s_condattr_destroy(uint32_t *a) { (void)a; return 0; }
static int s_condattr_setclock(uint32_t *a, int clk) { *a = (uint32_t)clk; return 0; }
static int s_condattr_getclock(const uint32_t *a, int *clk) { *clk = (int)*a; return 0; }
static int s_cond_init(void *c, const uint32_t *attr) {
  pthread_cond_t *n = malloc(sizeof *n);
  pthread_condattr_t ha;
  pthread_condattr_init(&ha);
  if (attr) pthread_condattr_setclock(&ha, (clockid_t)*attr);
  int r = pthread_cond_init(n, &ha);
  pthread_condattr_destroy(&ha);
  atomic_store(&shell_of(c)->host, n);
  return r;
}
static int s_cond_destroy(void *c) {
  void *h = atomic_exchange(&shell_of(c)->host, NULL);
  if (!is_unboxed(h)) {
    pthread_cond_destroy((pthread_cond_t *)h);
    free(h);
  }
  return 0;
}
static int s_cond_signal(void *c) { return pthread_cond_signal(ensure_cond(c)); }
static int s_cond_broadcast(void *c) { return pthread_cond_broadcast(ensure_cond(c)); }
static int s_cond_wait(void *c, void *m) { return pthread_cond_wait(ensure_cond(c), ensure_mutex(m)); }
static int s_cond_timedwait(void *c, void *m, const struct timespec *t) {
  return pthread_cond_timedwait(ensure_cond(c), ensure_mutex(m), t);
}
static int s_cond_clockwait(void *c, void *m, clockid_t clk, const struct timespec *t) {
  return pthread_cond_clockwait(ensure_cond(c), ensure_mutex(m), clk, t);
}

static pthread_rwlock_t *ensure_rwlock(void *l) {
  HostShell *s = shell_of(l);
  void *h = atomic_load(&s->host);
  if (!is_unboxed(h)) return (pthread_rwlock_t *)h;
  pthread_rwlock_t *n = malloc(sizeof *n);
  pthread_rwlock_init(n, NULL);
  if (atomic_compare_exchange_strong(&s->host, &h, n)) return n;
  pthread_rwlock_destroy(n);
  free(n);
  return (pthread_rwlock_t *)atomic_load(&s->host);
}
static int s_rwlock_init(void *l, const void *a) { (void)a; atomic_store(&shell_of(l)->host, NULL); return 0; }
static int s_rwlock_destroy(void *l) {
  void *h = atomic_exchange(&shell_of(l)->host, NULL);
  if (!is_unboxed(h)) {
    pthread_rwlock_destroy((pthread_rwlock_t *)h);
    free(h);
  }
  return 0;
}
static int s_rwlock_rdlock(void *l) { return pthread_rwlock_rdlock(ensure_rwlock(l)); }
static int s_rwlock_wrlock(void *l) { return pthread_rwlock_wrlock(ensure_rwlock(l)); }
static int s_rwlock_tryrdlock(void *l) { return pthread_rwlock_tryrdlock(ensure_rwlock(l)); }
static int s_rwlock_trywrlock(void *l) { return pthread_rwlock_trywrlock(ensure_rwlock(l)); }
static int s_rwlock_unlock(void *l) { return pthread_rwlock_unlock(ensure_rwlock(l)); }

typedef struct { uint32_t attr[2]; } MuslRwlockAttr;
_Static_assert(sizeof(MuslRwlockAttr) == 8, "musl pthread_rwlockattr_t must be 8 bytes");
static int s_rwlockattr_init(void *a) {
  if (!a) return EINVAL;
  memset(a, 0, sizeof(MuslRwlockAttr));
  return 0;
}
static int s_rwlockattr_destroy(void *a) { (void)a; return 0; }
static int s_rwlockattr_setpshared(void *a, int pshared) {
  if (!a || (pshared != 0 && pshared != 1)) return EINVAL;
  ((MuslRwlockAttr *)a)->attr[0] = (uint32_t)pshared;
  return 0;
}
static int s_rwlockattr_getpshared(const void *a, int *pshared) {
  if (!a || !pshared) return EINVAL;
  *pshared = (int)((const MuslRwlockAttr *)a)->attr[0];
  return 0;
}
static int s_rwlockattr_setkind_np(void *a, int pref) {
  if (!a) return EINVAL;
  ((MuslRwlockAttr *)a)->attr[1] = (uint32_t)pref;
  return 0;
}
static int s_rwlockattr_getkind_np(const void *a, int *pref) {
  if (!a || !pref) return EINVAL;
  *pref = (int)((const MuslRwlockAttr *)a)->attr[1];
  return 0;
}

typedef struct {
  int detach;
  size_t stack;
  void *base;
  size_t guard;
} MuslAttr;
static int s_attr_init(MuslAttr *a) { memset(a, 0, sizeof *a); a->guard = 4096; return 0; }
static int s_attr_destroy(MuslAttr *a) { (void)a; return 0; }
static int s_attr_setdetachstate(MuslAttr *a, int d) { a->detach = d; return 0; }
static int s_attr_getdetachstate(const MuslAttr *a, int *d) { *d = a->detach; return 0; }
static int s_attr_setstacksize(MuslAttr *a, size_t s) { a->stack = s; return 0; }
static int s_attr_getstacksize(const MuslAttr *a, size_t *s) { *s = a->stack ? a->stack : (1u << 20); return 0; }
static int s_attr_setguardsize(MuslAttr *a, size_t s) { a->guard = s; return 0; }
static int s_attr_getguardsize(const MuslAttr *a, size_t *s) { *s = a->guard; return 0; }
static int s_pthread_create(pthread_t *t, const MuslAttr *a, void *(*fn)(void *), void *arg) {
  pthread_attr_t ha;
  pthread_attr_init(&ha);
  if (a && a->stack) pthread_attr_setstacksize(&ha, a->stack);
  if (a && a->detach) pthread_attr_setdetachstate(&ha, PTHREAD_CREATE_DETACHED);
  int r = pthread_create(t, &ha, fn, arg);
  pthread_attr_destroy(&ha);
  return r;
}
static int s_pthread_once(_Atomic int *once, void (*fn)(void)) {
  int expect = 0;
  if (atomic_compare_exchange_strong(once, &expect, 1)) {
    fn();
    atomic_store(once, 2);
    return 0;
  }
  while (atomic_load(once) != 2) sched_yield();
  return 0;
}

/* sem_t boxing (musl align 4 vs glibc aarch64 align 8) */
static sem_t *ensure_sem(void *obj) {
  HostShell *s = shell_of(obj);
  void *h = atomic_load(&s->host);
  if (!is_unboxed(h)) return (sem_t *)h;
  sem_t *n = malloc(sizeof *n);
  sem_init(n, 0, 0);
  if (atomic_compare_exchange_strong(&s->host, &h, n)) return n;
  sem_destroy(n);
  free(n);
  return (sem_t *)atomic_load(&s->host);
}
static int s_sem_init(void *obj, int pshared, unsigned val) {
  sem_t *n = malloc(sizeof *n);
  if (sem_init(n, pshared, val) != 0) {
    free(n);
    return -1;
  }
  atomic_store(&shell_of(obj)->host, n);
  return 0;
}
static int s_sem_destroy(void *obj) {
  void *h = atomic_exchange(&shell_of(obj)->host, NULL);
  if (!is_unboxed(h)) {
    sem_destroy((sem_t *)h);
    free(h);
  }
  return 0;
}
static int s_sem_wait(void *obj) { return sem_wait(ensure_sem(obj)); }
static int s_sem_trywait(void *obj) { return sem_trywait(ensure_sem(obj)); }
static int s_sem_timedwait(void *obj, const struct timespec *t) { return sem_timedwait(ensure_sem(obj), t); }
static int s_sem_post(void *obj) { return sem_post(ensure_sem(obj)); }
static int s_sem_getvalue(void *obj, int *v) { return sem_getvalue(ensure_sem(obj), v); }

static size_t s_strlcpy_fn(char *dst, const char *src, size_t size) {
  size_t len = strlen(src);
  if (size) {
    size_t c = len < size - 1 ? len : size - 1;
    memcpy(dst, src, c);
    dst[c] = '\0';
  }
  return len;
}
static size_t s_strlcat_fn(char *dst, const char *src, size_t size) {
  size_t dlen = strnlen(dst, size);
  return dlen == size ? size + strlen(src) : dlen + s_strlcpy_fn(dst + dlen, src, size - dlen);
}
typedef struct OhosPtcb {
  void (*f)(void *);
  void *x;
  struct OhosPtcb *next;
} OhosPtcb;
static __thread OhosPtcb *t_ptcb_head = NULL;
static void s_pthread_cleanup_push(OhosPtcb *cb, void (*f)(void *), void *x) {
  if (!cb) return;
  cb->f = f;
  cb->x = x;
  cb->next = t_ptcb_head;
  t_ptcb_head = cb;
}
static void s_pthread_cleanup_pop(OhosPtcb *cb, int run) {
  if (!cb) return;
  t_ptcb_head = cb->next;
  if (run && cb->f) cb->f(cb->x);
}

static char *s_strrchr_chk(const char *s, int c, size_t sl) { (void)sl; return s ? (char *)strrchr(s, c) : NULL; }
static char *s_strchr_chk(const char *s, int c, size_t sl) { (void)sl; return s ? (char *)strchr(s, c) : NULL; }
static size_t s_fread_chk(void *ptr, size_t sz, size_t nm, FILE *fp, size_t bl) { (void)bl; return fread(ptr, sz, nm, fp); }
static size_t s_fwrite_chk(const void *ptr, size_t sz, size_t nm, FILE *fp, size_t bl) { (void)bl; return fwrite(ptr, sz, nm, fp); }
static DIR *s_opendir(const char *p) {
  char mapped[1024];
  ohos_map_path(p, mapped, sizeof mapped);
  return opendir(mapped);
}
static int s_access(const char *p, int mode) {
  char mapped[1024];
  ohos_map_path(p, mapped, sizeof mapped);
  return access(mapped, mode);
}
static int s_stat(const char *p, struct stat *st) {
  char mapped[1024];
  ohos_map_path(p, mapped, sizeof mapped);
  return stat(mapped, st);
}
static int s_lstat(const char *p, struct stat *st) {
  char mapped[1024];
  ohos_map_path(p, mapped, sizeof mapped);
  return lstat(mapped, st);
}
static int s_mkdir(const char *p, mode_t mode) {
  char mapped[1024];
  if (ohos_map_path(p, mapped, sizeof mapped)) {
    char par[1024];
    strlcpy(par, mapped, sizeof par);
    char *slash = strrchr(par, '/');
    if (slash && slash > par) { *slash = '\0'; mkdir_p_host(par); }
  }
  return mkdir(mapped, mode);
}
static int s_mkdirat(int dirfd, const char *p, mode_t mode) {
  char mapped[1024];
  if (ohos_map_path(p, mapped, sizeof mapped) && (dirfd == AT_FDCWD || mapped[0] == '/')) {
    char par[1024];
    strlcpy(par, mapped, sizeof par);
    char *slash = strrchr(par, '/');
    if (slash && slash > par) { *slash = '\0'; mkdir_p_host(par); }
  }
  return mkdirat(dirfd, mapped, mode);
}

static int s_open(const char *p, int flags, int mode);
static int s_openat(int dirfd, const char *p, int flags, int mode);
static int s_open_chk(const char *path, int flags, mode_t mode) { return s_open(path, flags, (int)mode); }
static int s_open_2(const char *path, int flags) { return s_open(path, flags, 0644); }
static int s_openat_chk(int dirfd, const char *path, int flags, mode_t mode) { return s_openat(dirfd, path, flags, (int)mode); }
static int s_openat_2(int dirfd, const char *path, int flags) { return s_openat(dirfd, path, flags, 0644); }

static int s_pthread_gettid_np(pthread_t t) {
  if (pthread_equal(t, pthread_self())) return (int)syscall(SYS_gettid);
  clockid_t clk = 0;
  return pthread_getcpuclockid(t, &clk) == 0 ? (int)~(clk >> 3) : -1;
}
static uint64_t g_musl_libc_globals[64];
static uint64_t s_fdsan_create_owner_tag(int type, uint64_t tag) { return ((uint64_t)(unsigned)type << 56) | (tag & 0x00ffffffffffffffULL); }
static void s_fdsan_exchange_owner_tag(int fd, uint64_t expected, uint64_t new_tag) { (void)fd; (void)expected; (void)new_tag; }
static int s_fdsan_close_with_tag(int fd, uint64_t tag) { (void)tag; return close(fd); }
static uint64_t s_fdsan_get_owner_tag(int fd) { (void)fd; return 0; }
static _Atomic int g_fdsan_err_level = 0;
static int s_fdsan_set_error_level(int new_level) { return atomic_exchange(&g_fdsan_err_level, new_level); }
static int s_fdsan_get_error_level(void) { return atomic_load(&g_fdsan_err_level); }
static void s_dlns_init(void *ns, const char *name) {
  if (ns && name) s_strlcpy_fn((char *)ns, name, 256);
}
static int s_dlns_create(void *ns, const char *lib_path) {
  (void)ns;
  if (lib_path && lib_path[0]) ohos_elf_add_search_dir(lib_path);
  return 0;
}
static int s_dlns_get(const char *name, void *ns) {
  if (ns && name) s_strlcpy_fn((char *)ns, name, 256);
  return 0;
}
static void *s_dlopen_ns(void *ns, const char *libname, int flags) {
  (void)ns;
  return ohos_elf_dlopen(libname, flags);
}

/* --------------------------------------------------------------------------
 * CRT / 栈保护 / libboundscheck / 沙箱路径 / dl*
 * -------------------------------------------------------------------------- */
static uint64_t g_exported_stack_guard = 0;
static FILE *g_exported_stdin = NULL;
static FILE *g_exported_stdout = NULL;
static FILE *g_exported_stderr = NULL;

static void s_stack_chk_fail(void) {
  fprintf(stderr, "[hapsim-elf] stack smashing detected\n");
  abort();
}
static void s_set_fatal_message(const char *msg) {
  fprintf(stderr, "[hapsim-elf] fatal: %s\n", msg ? msg : "(null)");
}
static int s_add_special_signal_handler(int sig, const void *act_v) {
  (void)sig; (void)act_v;
  return 0;
}
static int s_remove_special_signal_handler(int sig, void *fn) {
  (void)sig; (void)fn;
  return 0;
}
static void s_remove_all_special_handler(int sig) { (void)sig; }
static int s_cxa_atexit(void (*fn)(void *), void *arg, void *dso) { (void)fn; (void)arg; (void)dso; return 0; }
static void s_cxa_finalize(void *dso) { (void)dso; }
static int s_cxa_thread_atexit_impl(void (*fn)(void *), void *arg, void *dso) { (void)fn; (void)arg; (void)dso; return 0; }
static void s_at_fini(void *p) { (void)p; }
static void s_register_frame_info(void *a, void *b) { (void)a; (void)b; }
static void s_deregister_frame_info(void *a) { (void)a; }

static int s_open(const char *p, int flags, int mode) {
  if (p && strcmp(p, "/dev/ashmem") == 0) return ohos_ashmem_open(flags);
  mode_t dmode = 0;
  if (flags & (O_CREAT | O_TMPFILE)) {
    dmode = ((mode & ~07777) != 0 || (mode & 0777) == 0) ? (mode_t)0644 : (mode_t)(mode & 07777);
  }
  char mapped[1024];
  ohos_map_path(p, mapped, sizeof mapped);
  return open(mapped, flags, dmode);
}
static int s_openat(int dirfd, const char *p, int flags, int mode) {
  if (p && strcmp(p, "/dev/ashmem") == 0) return ohos_ashmem_open(flags);
  mode_t dmode = 0;
  if (flags & (O_CREAT | O_TMPFILE)) {
    dmode = ((mode & ~07777) != 0 || (mode & 0777) == 0) ? (mode_t)0644 : (mode_t)(mode & 07777);
  }
  char mapped[1024];
  ohos_map_path(p, mapped, sizeof mapped);
  return openat(dirfd, mapped, flags, dmode);
}
static int s_creat(const char *p, mode_t mode) {
  return s_open(p, O_CREAT | O_WRONLY | O_TRUNC, mode);
}
static int s_close_ashmem(int fd) {
  ohos_ashmem_on_close(fd);
  return close(fd);
}
static int s_dup_ashmem(int fd) {
  int r = dup(fd);
  if (r >= 0) ohos_ashmem_on_dup(fd, r);
  return r;
}
static int s_dup2_ashmem(int oldfd, int newfd) {
  if (oldfd != newfd && fcntl(oldfd, F_GETFD) >= 0) ohos_ashmem_on_close(newfd);
  int r = dup2(oldfd, newfd);
  if (r >= 0) ohos_ashmem_on_dup(oldfd, r);
  return r;
}
static int s_dup3_ashmem(int oldfd, int newfd, int flags) {
  if (oldfd != newfd && fcntl(oldfd, F_GETFD) >= 0) ohos_ashmem_on_close(newfd);
  int r = dup3(oldfd, newfd, flags);
  if (r >= 0) ohos_ashmem_on_dup(oldfd, r);
  return r;
}
static int s_fcntl_ashmem(int fd, int cmd, ...) {
  va_list ap;
  va_start(ap, cmd);
  long arg = va_arg(ap, long);
  va_end(ap);
  int r = fcntl(fd, cmd, arg);
  if (r >= 0 && (cmd == F_DUPFD || cmd == F_DUPFD_CLOEXEC)) ohos_ashmem_on_dup(fd, r);
  return r;
}
static int s_ioctl_ashmem(int fd, unsigned long req, ...) {
  va_list ap;
  va_start(ap, req);
  uintptr_t arg = va_arg(ap, uintptr_t);
  va_end(ap);
  int handled = 0;
  int ar = ohos_ashmem_ioctl(fd, (unsigned int)req, arg, &handled);
  if (handled) return ar;
  return ioctl(fd, req, (void *)arg);
}
static FILE *s_fopen(const char *p, const char *mode) {
  char mapped[1024];
  ohos_map_path(p, mapped, sizeof mapped);
  return fopen(mapped, mode);
}
static int s_fclose(FILE *f) {
  if (f == stdin || f == stdout || f == stderr) return fflush(f);
  return fclose(f);
}

/* libboundscheck.so */
static int s_memcpy_s(void *d, size_t dm, const void *s, size_t c) {
  if (!d || !s || c > dm) return EINVAL;
  memcpy(d, s, c);
  return 0;
}
static int s_memmove_s(void *d, size_t dm, const void *s, size_t c) {
  if (!d || !s || c > dm) return EINVAL;
  memmove(d, s, c);
  return 0;
}
static int s_memset_s(void *d, size_t dm, int ch, size_t c) {
  if (!d || c > dm) return EINVAL;
  memset(d, ch, c);
  return 0;
}
static _Atomic uint32_t g_short_link_seq = 0;
static const char *ohos_shorten_sandbox_path(const char *s, char *buf, size_t cap) {
  if (__builtin_expect(!s || s[0] != '/', 1)) return s;
  size_t len = strlen(s);
  if (__builtin_expect(len < 120, 1)) return s;
  const char *mark = strstr(s, "/.idea/previewer/el2/");
  const char *el = "el2";
  if (!mark) {
    mark = strstr(s, "/.idea/previewer/el1/");
    el = "el1";
  }
  if (!mark) return s;
  const char *rest = mark + 21;
  int n = snprintf(buf, cap, "/data/storage/%s/%s", el, rest);
  if (n > 0 && (size_t)n < 118 && (size_t)n < cap) {
    char back[1024];
    if (ohos_map_path(buf, back, sizeof back) && strcmp(back, s) == 0) {
      return buf;
    }
  }
  char dir[64];
  snprintf(dir, sizeof dir, "/tmp/hp_%u_%u", (unsigned)getuid(), (unsigned)getpid());
  (void)mkdir(dir, 0700);
  uint32_t seq = atomic_fetch_add(&g_short_link_seq, 1u) % 512u;
  int ln = snprintf(buf, cap, "%s/f%u", dir, seq);
  if (ln > 0 && (size_t)ln < cap) {
    (void)unlink(buf);
    if (symlink(s, buf) == 0) return buf;
  }
  return s;
}
static char *s_strcpy(char *d, const char *s) {
  if (__builtin_expect(s && s[0] == '/', 0)) {
    char short_p[128];
    const char *eff = ohos_shorten_sandbox_path(s, short_p, sizeof short_p);
    return strcpy(d, eff);
  }
  return strcpy(d, s);
}
static int s_vsnprintf(char *b, size_t n, const char *fmt, va_list ap) {
  if (__builtin_expect(fmt && strstr(fmt, "%{") != NULL, 0)) {
    char clean[1024];
    size_t j = 0;
    for (size_t i = 0; fmt[i] && j + 1 < sizeof clean; ) {
      if (fmt[i] == '%' && fmt[i + 1] == '{') {
        if (strncmp(fmt + i + 1, "{public}", 8) == 0) {
          clean[j++] = '%';
          i += 9;
          continue;
        }
        if (strncmp(fmt + i + 1, "{private}", 9) == 0) {
          clean[j++] = '%';
          i += 10;
          continue;
        }
      }
      clean[j++] = fmt[i++];
    }
    clean[j] = '\0';
    return vsnprintf(b, n, clean, ap);
  }
  return vsnprintf(b, n, fmt, ap);
}
static int s_strcpy_s(char *d, size_t dm, const char *s) {
  if (!d || !s || !dm) return EINVAL;
  size_t len = strlen(s);
  if (len >= dm) { d[0] = '\0'; return ERANGE; }
  memcpy(d, s, len + 1);
  return 0;
}
static int s_strncpy_s(char *d, size_t dm, const char *s, size_t c) {
  if (!d || !s || !dm) return EINVAL;
  size_t len = strnlen(s, c);
  if (len >= dm) { d[0] = '\0'; return ERANGE; }
  memcpy(d, s, len);
  d[len] = '\0';
  return 0;
}
static int s_snprintf_s(char *d, size_t dm, size_t cnt, const char *fmt, ...) {
  if (!d || !dm) return -1;
  size_t lim = (cnt + 1 < dm) ? cnt + 1 : dm;
  va_list ap;
  va_start(ap, fmt);
  int r = vsnprintf(d, lim, fmt, ap);
  va_end(ap);
  return r;
}
static int s_sprintf_s(char *d, size_t dm, const char *fmt, ...) {
  if (!d || !dm) return -1;
  va_list ap;
  va_start(ap, fmt);
  int r = vsnprintf(d, dm, fmt, ap);
  va_end(ap);
  return (r < 0 || (size_t)r >= dm) ? -1 : r;
}

static int s_dladdr(const void *addr, Dl_info *info) {
  OhosElfModule *m = ohos_elf_module_for_addr(addr);
  if (!m) return dladdr(addr, info);
  info->dli_fname = m->path ? m->path : m->name;
  info->dli_fbase = (void *)m->base;
  info->dli_sname = NULL;
  info->dli_saddr = NULL;
  return 1;
}

static pthread_once_t g_dl_iter_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t g_dl_iter_mu;
static void init_dl_iter_mutex(void) {
  pthread_mutexattr_t attr;
  pthread_mutexattr_init(&attr);
  pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
  pthread_mutex_init(&g_dl_iter_mu, &attr);
  pthread_mutexattr_destroy(&attr);
}

static int s_dl_iterate_phdr(int (*cb)(struct dl_phdr_info *, size_t, void *), void *data) {
  if (!cb) return 0;
  pthread_once(&g_dl_iter_once, init_dl_iter_mutex);
  pthread_mutex_lock(&g_dl_iter_mu);
  int r = 0;
  for (OhosElfModule *m = ohos_elf_modules_head(); m; m = m->next) {
    if (!m->phdr_copy || m->phnum <= 0) continue;
    struct dl_phdr_info info;
    memset(&info, 0, sizeof info);
    info.dlpi_addr = (Elf64_Addr)m->base;
    info.dlpi_name = m->name;
    info.dlpi_phdr = (const Elf64_Phdr *)m->phdr_copy;
    info.dlpi_phnum = (Elf64_Half)m->phnum;
    r = cb(&info, sizeof info, data);
    if (r) break;
  }
  pthread_mutex_unlock(&g_dl_iter_mu);
  return r;
}

static void *s_dlvsym(void *h, const char *s, const char *v) { (void)v; return ohos_elf_dlsym(h, s); }

typedef struct {
  const char *name;
  void *addr;
} SymEntry;

void *ohos_musl_lookup(const char *name) {
  if (!name) return NULL;
  if (!g_exported_stack_guard) g_exported_stack_guard = ohos_elf_stack_guard();
  g_exported_stdin = stdin;
  g_exported_stdout = stdout;
  g_exported_stderr = stderr;

  static const SymEntry tbl[] = {
      {"__errno_location", (void *)ohos_errno_location},
      {"__errno", (void *)ohos_errno_location},
      {"__stack_chk_guard", &g_exported_stack_guard},
      {"__stack_chk_fail", (void *)s_stack_chk_fail},
      {"set_fatal_message", (void *)s_set_fatal_message},
      {"add_special_signal_handler", (void *)s_add_special_signal_handler},
      {"add_special_handler_at_last", (void *)s_add_special_signal_handler},
      {"remove_special_signal_handler", (void *)s_remove_special_signal_handler},
      {"remove_all_special_handler", (void *)s_remove_all_special_handler},
      {"clear_special_signal_handler", (void *)s_remove_all_special_handler},
      {"__at_fini", (void *)s_at_fini},
      {"__register_frame_info", (void *)s_register_frame_info},
      {"__deregister_frame_info", (void *)s_deregister_frame_info},
      {"__cxa_atexit", (void *)s_cxa_atexit},
      {"__cxa_finalize", (void *)s_cxa_finalize},
      {"__cxa_thread_atexit_impl", (void *)s_cxa_thread_atexit_impl},
      {"stdin", &g_exported_stdin},
      {"stdout", &g_exported_stdout},
      {"stderr", &g_exported_stderr},
      {"open", (void *)s_open},
      {"open64", (void *)s_open},
      {"creat", (void *)s_creat},
      {"creat64", (void *)s_creat},
      {"openat", (void *)s_openat},
      {"openat64", (void *)s_openat},
      {"close", (void *)s_close_ashmem},
      {"dup", (void *)s_dup_ashmem},
      {"dup2", (void *)s_dup2_ashmem},
      {"dup3", (void *)s_dup3_ashmem},
      {"fcntl", (void *)s_fcntl_ashmem},
      {"ioctl", (void *)s_ioctl_ashmem},
      {"fopen", (void *)s_fopen},
      {"fclose", (void *)s_fclose},
      {"opendir", (void *)s_opendir},
      {"access", (void *)s_access},
      {"stat", (void *)s_stat},
      {"stat64", (void *)s_stat},
      {"lstat", (void *)s_lstat},
      {"lstat64", (void *)s_lstat},
      {"mkdir", (void *)s_mkdir},
      {"mkdirat", (void *)s_mkdirat},
      {"gettid", (void *)ohos_gettid},
      {"getproctid", (void *)ohos_gettid},
      {"getprocpid", (void *)getpid},
      {"pthread_mutexattr_init", (void *)s_mutexattr_init},
      {"pthread_mutexattr_destroy", (void *)s_mutexattr_destroy},
      {"pthread_mutexattr_settype", (void *)s_mutexattr_settype},
      {"pthread_mutexattr_gettype", (void *)s_mutexattr_gettype},
      {"pthread_mutexattr_setpshared", (void *)s_mutexattr_setpshared},
      {"pthread_mutexattr_setprotocol", (void *)s_mutexattr_setprotocol},
      {"pthread_mutex_init", (void *)s_mutex_init},
      {"pthread_mutex_destroy", (void *)s_mutex_destroy},
      {"pthread_mutex_lock", (void *)s_mutex_lock},
      {"pthread_mutex_trylock", (void *)s_mutex_trylock},
      {"pthread_mutex_unlock", (void *)s_mutex_unlock},
      {"pthread_condattr_init", (void *)s_condattr_init},
      {"pthread_condattr_destroy", (void *)s_condattr_destroy},
      {"pthread_condattr_setclock", (void *)s_condattr_setclock},
      {"pthread_condattr_getclock", (void *)s_condattr_getclock},
      {"pthread_cond_init", (void *)s_cond_init},
      {"pthread_cond_destroy", (void *)s_cond_destroy},
      {"pthread_cond_signal", (void *)s_cond_signal},
      {"pthread_cond_broadcast", (void *)s_cond_broadcast},
      {"pthread_cond_wait", (void *)s_cond_wait},
      {"pthread_cond_timedwait", (void *)s_cond_timedwait},
      {"pthread_cond_clockwait", (void *)s_cond_clockwait},
      {"pthread_rwlock_init", (void *)s_rwlock_init},
      {"pthread_rwlock_destroy", (void *)s_rwlock_destroy},
      {"pthread_rwlock_rdlock", (void *)s_rwlock_rdlock},
      {"pthread_rwlock_wrlock", (void *)s_rwlock_wrlock},
      {"pthread_rwlock_tryrdlock", (void *)s_rwlock_tryrdlock},
      {"pthread_rwlock_trywrlock", (void *)s_rwlock_trywrlock},
      {"pthread_rwlock_unlock", (void *)s_rwlock_unlock},
      {"pthread_rwlockattr_init", (void *)s_rwlockattr_init},
      {"pthread_rwlockattr_destroy", (void *)s_rwlockattr_destroy},
      {"pthread_rwlockattr_setpshared", (void *)s_rwlockattr_setpshared},
      {"pthread_rwlockattr_getpshared", (void *)s_rwlockattr_getpshared},
      {"pthread_rwlockattr_setkind_np", (void *)s_rwlockattr_setkind_np},
      {"pthread_rwlockattr_getkind_np", (void *)s_rwlockattr_getkind_np},
      {"pthread_attr_init", (void *)s_attr_init},
      {"pthread_attr_destroy", (void *)s_attr_destroy},
      {"pthread_attr_setdetachstate", (void *)s_attr_setdetachstate},
      {"pthread_attr_getdetachstate", (void *)s_attr_getdetachstate},
      {"pthread_attr_setstacksize", (void *)s_attr_setstacksize},
      {"pthread_attr_getstacksize", (void *)s_attr_getstacksize},
      {"pthread_attr_setguardsize", (void *)s_attr_setguardsize},
      {"pthread_attr_getguardsize", (void *)s_attr_getguardsize},
      {"pthread_create", (void *)s_pthread_create},
      {"pthread_once", (void *)s_pthread_once},
      {"pthread_gettid_np", (void *)s_pthread_gettid_np},
      {"_pthread_cleanup_push", (void *)s_pthread_cleanup_push},
      {"_pthread_cleanup_pop", (void *)s_pthread_cleanup_pop},
      {"__strrchr_chk", (void *)s_strrchr_chk},
      {"__strchr_chk", (void *)s_strchr_chk},
      {"__fread_chk", (void *)s_fread_chk},
      {"__fwrite_chk", (void *)s_fwrite_chk},
      {"__open_chk", (void *)s_open_chk},
      {"__open_2", (void *)s_open_2},
      {"__openat_chk", (void *)s_openat_chk},
      {"__openat_2", (void *)s_openat_2},
      {"sem_init", (void *)s_sem_init},
      {"sem_destroy", (void *)s_sem_destroy},
      {"sem_wait", (void *)s_sem_wait},
      {"sem_trywait", (void *)s_sem_trywait},
      {"sem_timedwait", (void *)s_sem_timedwait},
      {"sem_post", (void *)s_sem_post},
      {"sem_getvalue", (void *)s_sem_getvalue},
      {"strlcpy", (void *)s_strlcpy_fn},
      {"strlcat", (void *)s_strlcat_fn},
      {"__musl_libc_globals", g_musl_libc_globals},
      {"fdsan_create_owner_tag", (void *)s_fdsan_create_owner_tag},
      {"fdsan_exchange_owner_tag", (void *)s_fdsan_exchange_owner_tag},
      {"fdsan_close_with_tag", (void *)s_fdsan_close_with_tag},
      {"fdsan_get_owner_tag", (void *)s_fdsan_get_owner_tag},
      {"fdsan_set_error_level", (void *)s_fdsan_set_error_level},
      {"fdsan_get_error_level", (void *)s_fdsan_get_error_level},
      {"dlns_init", (void *)s_dlns_init},
      {"dlns_create", (void *)s_dlns_create},
      {"dlns_create2", (void *)s_dlns_create},
      {"dlns_get", (void *)s_dlns_get},
      {"dlopen_ns", (void *)s_dlopen_ns},
      {"memcpy_s", (void *)s_memcpy_s},
      {"memmove_s", (void *)s_memmove_s},
      {"memset_s", (void *)s_memset_s},
      {"strcpy", (void *)s_strcpy},
      {"vsnprintf", (void *)s_vsnprintf},
      {"strcpy_s", (void *)s_strcpy_s},
      {"strncpy_s", (void *)s_strncpy_s},
      {"snprintf_s", (void *)s_snprintf_s},
      {"sprintf_s", (void *)s_sprintf_s},
      {"dlopen", (void *)ohos_elf_dlopen},
      {"dlopen_impl", (void *)ohos_elf_dlopen_impl},
      {"dlsym", (void *)ohos_elf_dlsym},
      {"dlsym_impl", (void *)ohos_elf_dlsym_impl},
      {"dlvsym", (void *)s_dlvsym},
      {"dlclose", (void *)ohos_elf_dlclose},
      {"dlerror", (void *)ohos_elf_dlerror},
      {"dladdr", (void *)s_dladdr},
      {"dl_iterate_phdr", (void *)s_dl_iterate_phdr},
  };

  for (size_t i = 0; i < sizeof tbl / sizeof tbl[0]; i++) {
    if (!strcmp(tbl[i].name, name)) return tbl[i].addr;
  }

  /* glibc 中 sigsetjmp 为宏展开至 __sigsetjmp（必须直接返回真函数地址，绝不用 C 包装破坏栈帧） */
  if (!strcmp(name, "sigsetjmp")) {
    void *sj = dlsym(RTLD_DEFAULT, "__sigsetjmp");
    if (sj) return sj;
  }
  if (!strcmp(name, "setjmp")) {
    void *sj = dlsym(RTLD_DEFAULT, "_setjmp");
    if (sj) return sj;
  }
  if (!strcmp(name, "longjmp")) {
    void *lj = dlsym(RTLD_DEFAULT, "longjmp");
    if (!lj) lj = dlsym(RTLD_DEFAULT, "_longjmp");
    if (lj) return lj;
  }
  if (!strcmp(name, "siglongjmp")) {
    void *slj = dlsym(RTLD_DEFAULT, "siglongjmp");
    if (slj) return slj;
  }

  /* Linux ARM64 同内核同 AAPCS64 ABI，剩余 libc/libm/libz 函数从宿主动态库查找 */
  void *p = dlsym(RTLD_DEFAULT, name);
  if (p) return p;

  /* 兜底 GCC --as-needed 裁掉 libm / libz 的情况（RK3588 真机 cos/sin/acos/lroundl 与 zlib） */
  static _Atomic(void *) libm_handle = NULL;
  void *mh = atomic_load(&libm_handle);
  if (!mh) {
    mh = dlopen("libm.so.6", RTLD_NOW | RTLD_LOCAL);
    if (mh) atomic_store(&libm_handle, mh);
  }
  if (mh) {
    p = dlsym(mh, name);
    if (p) return p;
  }

  static _Atomic(void *) libz_handle = NULL;
  void *zh = atomic_load(&libz_handle);
  if (!zh) {
    zh = dlopen("libz.so.1", RTLD_NOW | RTLD_LOCAL);
    if (zh) atomic_store(&libz_handle, zh);
  }
  if (zh) {
    p = dlsym(zh, name);
    if (p) return p;
  }

  static _Atomic(void *) libpt_handle = NULL;
  void *ph = atomic_load(&libpt_handle);
  if (!ph) {
    ph = dlopen("libpthread.so.0", RTLD_NOW | RTLD_LOCAL);
    if (ph) atomic_store(&libpt_handle, ph);
  }
  return ph ? dlsym(ph, name) : NULL;
}
