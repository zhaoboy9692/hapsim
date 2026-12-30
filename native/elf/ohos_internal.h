#pragma once

#include "ohos_elf.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#ifndef __APPLE__
static inline size_t ohos_strlcpy(char *dst, const char *src, size_t size) {
  size_t len = strlen(src);
  if (size) {
    size_t c = len < size - 1 ? len : size - 1;
    memcpy(dst, src, c);
    dst[c] = '\0';
  }
  return len;
}
#define strlcpy ohos_strlcpy
#endif

/* --------------------------------------------------------------------------
 * 内部数据结构与跨文件接口
 * -------------------------------------------------------------------------- */

typedef struct {
  uint32_t name;
  uint8_t info;
  uint8_t other;
  uint16_t shndx;
  uint64_t value;
  uint64_t size;
} Elf64Sym;

typedef struct {
  uint64_t offset;
  uint64_t info;
  int64_t addend;
} Elf64Rela;

typedef struct {
  uint32_t type;
  uint32_t flags;
  uint64_t offset;
  uint64_t vaddr;
  uint64_t paddr;
  uint64_t filesz;
  uint64_t memsz;
  uint64_t align;
} Elf64Phdr;

typedef struct OhosTlsDesc OhosTlsDesc;

struct OhosElfModule {
  struct OhosElfModule *next;
  char name[128];
  char soname[128];
  char *path;
  char *dir;
  uint64_t file_dev;
  uint64_t file_ino;

  uintptr_t base;
  size_t size;
  size_t map_total; /* 含尾部 TP 页 */
  int refcount;

  const Elf64Sym *symtab;
  const char *strtab;
  const uint32_t *gnu_hash;
  const uint32_t *sysv_hash;
  const uint64_t *dynamic;
  Elf64Phdr *phdr_copy;
  int phnum;

  uint64_t init_va;
  uint64_t init_array_va;
  size_t init_array_sz;
  uint64_t fini_va;
  uint64_t fini_array_va;
  size_t fini_array_sz;

  /* PT_TLS */
  const void *tls_image;
  size_t tls_filesz;
  size_t tls_memsz;
  pthread_key_t tls_key;
  int tls_key_ready;
  OhosTlsDesc *tls_descs;

  /* ARM64 TP 页与指令重写统计 */
  uintptr_t tp;
  int raw_svc_mode;
  int raw_svc_count;
  int mrs_tpidr_count;
  int mrs_ctr_count;

  /* macOS 16KB 页代码/数据冲突迁出与 Shadow-RX 镜像 */
  uintptr_t moved_lo;
  uintptr_t moved_hi;
  uintptr_t moved_by;
  int symbols_moved;
  uintptr_t shadow_src_lo;
  uintptr_t shadow_src_hi;
  uintptr_t shadow_rx;

  /* 重定位期与生命周期标志 */
  int is_global;
  int is_symbolic;
  int nodelete;
  int relocated;
  struct OhosElfModule **scope;
  int scope_count;
  int local_scope_count;
  struct OhosElfModule **interpose_scope;
  int interpose_count;
  uint8_t *called;
  uint32_t called_count;

  /* 缺失符号统计 */
  int missing_count;
  int missing_cut;
  char missing_names[512];
  char **missing_seen;
  int missing_cap;

  /* 依赖引用（便于 close 时解引用） */
  struct OhosElfModule **deps;
  int dep_count;
};

/* elf_loader.c 内部导出 */
extern uintptr_t g_ohos_arena_lo;
extern uintptr_t g_ohos_arena_hi;

OhosElfModule *ohos_elf_modules_head(void);
OhosElfModule *ohos_elf_find_loaded_by_name(const char *name);
void *ohos_elf_find_global(const char *name);
void *ohos_elf_find_next(const void *caller, const char *name);
int ohos_elf_is_system_lib(const char *basename);
uint64_t ohos_elf_stack_guard(void);
void *ohos_elf_missing_stub(const char *name);
void *ohos_elf_missing_object_stub(const char *name);
void *ohos_elf_dlopen_impl(const char *file, int mode, const char *ns, const void *caller, const void *ext);
void *ohos_elf_dlsym_impl(void *handle, const char *symbol, const void *caller);

/* ARM64 TLSDESC 汇编解析器 */
void ohos_tlsdesc_resolver(void);
void *ohos_tls_descriptor_alloc(OhosElfModule *m, uint64_t offset);

/* raw_rewrite.c 内部导出 */
int ohos_raw_ready(void);
uintptr_t ohos_raw_thread_pointer(void);
void ohos_raw_count(const uint8_t *code, size_t size, int *calls, int *reads, int *ctrs);
void ohos_raw_patch_ctr_el0(uint8_t *code, size_t size);
void ohos_raw_patch_tp_simple(OhosElfModule *m, uint8_t *code, size_t size);
size_t ohos_raw_thunks_size(int calls, int reads);
int ohos_raw_patch_full(uint8_t *code, size_t size, uint32_t **thunks);
long ohos_linux_syscall(long nr, long a0, long a1, long a2, long a3, long a4, long a5);

/* musl_shim.c 内部导出 */
typedef struct {
  char *stack;
  char *gr_top;
  char *vr_top;
  int gr_offs;
  int vr_offs;
} OhosVaList;

void *ohos_musl_lookup(const char *name);
int ohos_errno_to_linux(int host_errno);
int ohos_errno_to_host(int linux_errno);
void ohos_set_errno(int host_errno);
int *ohos_errno_location(void);
void ohos_errno_restore(int host_err, int linux_err);
int ohos_musl_format(char *out, size_t cap, const char *fmt, OhosVaList *v, int ohos_hilog_privacy);
long ohos_gettid(void);
void ohos_stat_to_linux(const struct stat *host, void *linux_stat_128);
int ohos_map_path(const char *in, char *out, size_t outsz);
int ohos_try_open_virtual_proc(const char *path, int flags);
ssize_t ohos_try_readlink_virtual_proc(const char *path, char *buf, size_t bufsz);
int ohos_is_virtual_proc_path(const char *path);

/* musl_events.c 内部导出 */
void *ohos_events_lookup(const char *name);
ssize_t ohos_events_read(int fd, void *buf, size_t n);
ssize_t ohos_events_write(int fd, const void *buf, size_t n);
int ohos_events_close(int fd);
int ohos_events_duplicated(int fd, int copy);
long ohos_futex(uint32_t *uaddr, int op, uint32_t val, const struct timespec *timeout);

/* napi_bridge.c / ohos_media_gl.c / ohos_vdec_vt.c / ohos_ndk_stubs.c / musl_net.c 内部导出 */
void *ohos_napi_ndk_lookup(const char *name);
size_t ohos_napi_dedup_property_descriptors(const void *in_props, size_t count, void *out_props);
void *ohos_media_gl_lookup(const char *name);
void *ohos_vdec_lookup(const char *name);
void *ohos_ndk_stubs_lookup(const char *name);
void ohos_media_submit_rgba_to_window(void *native_window, const uint8_t *rgba,
                                      int32_t width, int32_t height, int64_t ts_ns);
void *ohos_media_alloc_native_buffer(int32_t width, int32_t height, int32_t format, uint64_t usage);
void ohos_media_release_native_buffer(void *nb);
void *ohos_media_native_buffer_data(void *nb, size_t *out_cap);
int ohos_ashmem_open(int linux_flags);
void ohos_ashmem_on_close(int fd);
void ohos_ashmem_on_dup(int oldfd, int newfd);
int ohos_ashmem_ioctl(int fd, unsigned int req, uintptr_t arg, int *handled);
void ohos_hilog_emit(int level, unsigned int domain, const char *tag, const char *msg);
#ifdef __APPLE__
void *ohos_net_lookup(const char *name);
int ohos_net_getaddrinfo(const char *node, const char *service, const void *hints, void **res);
void ohos_net_freeaddrinfo(void *res);
#endif
