#include "ohos_internal.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#ifdef __APPLE__
#include <libkern/OSCacheControl.h>
#include <signal.h>
#include <sys/ucontext.h>
#else
#include <sys/random.h>
#endif
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

/* 抬升进程 RLIMIT_NOFILE 软上限：macOS 默认 ulimit -n 仅 256，微信/大厂 App 启动瞬间加载
 * 数十个 .so 并打开 WCDB/MMKV/xlog/socket 会触发 EMFILE，导致 libflutter timerfd_create(-1)
 * 进而引发首帧前崩溃；在库加载构造阶段自动安全抬升至 65536（按上限逐档回退），零侵入且跨平台。 */
__attribute__((constructor))
static void ohos_elf_raise_nofile_limit(void) {
  struct rlimit rl;
  if (getrlimit(RLIMIT_NOFILE, &rl) != 0) return;
  const rlim_t targets[] = {65536u, 16384u, 10240u, 4096u};
  for (size_t i = 0; i < sizeof(targets) / sizeof(targets[0]); i++) {
    rlim_t want = targets[i];
    if (rl.rlim_max != RLIM_INFINITY && want > rl.rlim_max) want = rl.rlim_max;
    if (rl.rlim_cur >= want) return;
    struct rlimit nr = rl;
    nr.rlim_cur = want;
    if (setrlimit(RLIMIT_NOFILE, &nr) == 0) return;
  }
}

/* ELF64 / AArch64 常量 */
#define PT_LOAD 1u
#define PT_DYNAMIC 2u
#define PT_TLS 7u
#define PT_GNU_EH_FRAME 0x6474e550u
#define PT_GNU_RELRO 0x6474e552u

#define DT_NULL 0
#define DT_NEEDED 1
#define DT_PLTRELSZ 2
#define DT_PLTGOT 3
#define DT_HASH 4
#define DT_STRTAB 5
#define DT_SYMTAB 6
#define DT_RELA 7
#define DT_RELASZ 8
#define DT_INIT 12
#define DT_FINI 13
#define DT_SONAME 14
#define DT_JMPREL 23
#define DT_INIT_ARRAY 25
#define DT_FINI_ARRAY 26
#define DT_INIT_ARRAYSZ 27
#define DT_FINI_ARRAYSZ 28
#define DT_PREINIT_ARRAY 32
#define DT_RELRSZ 35
#define DT_RELR 36
#define DT_ANDROID_RELA 0x60000011ULL
#define DT_ANDROID_RELASZ 0x60000012ULL
#define DT_ANDROID_RELR 0x6fffe000ULL
#define DT_ANDROID_RELRSZ 0x6fffe001ULL
#define DT_GNU_HASH 0x6ffffef5ULL
#define DT_TLSDESC_PLT 0x6ffffef6ULL
#define DT_TLSDESC_GOT 0x6ffffef7ULL
#define DT_VERSYM 0x6ffffff0ULL
#define DT_FLAGS_1 0x6ffffffbULL
#define DT_VERDEF 0x6ffffffcULL
#define DT_VERNEED 0x6ffffffeULL

#define EM_AARCH64 183
#define R_AARCH64_NONE 0u
#define R_AARCH64_ABS64 257u
#define R_AARCH64_GLOB_DAT 1025u
#define R_AARCH64_JUMP_SLOT 1026u
#define R_AARCH64_RELATIVE 1027u
#define R_AARCH64_TLS_DTPMOD64 1028u
#define R_AARCH64_TLS_DTPREL64 1029u
#define R_AARCH64_TLS_TPREL64 1030u
#define R_AARCH64_TLSDESC 1031u
#define R_AARCH64_IRELATIVE 1032u

#ifdef __APPLE__
static inline size_t host_page_size(void) { return 16384u; }
static inline void ohos_flush_icache(void *start, size_t len) { sys_icache_invalidate(start, len); }
#else
static inline size_t host_page_size(void) {
  long p = sysconf(_SC_PAGESIZE);
  return p > 0 ? (size_t)p : 4096u;
}
static inline void ohos_flush_icache(void *start, size_t len) {
  __builtin___clear_cache((char *)start, (char *)start + len);
}
#endif

#if !defined(PTHREAD_RECURSIVE_MUTEX_INITIALIZER) && defined(PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP)
#define PTHREAD_RECURSIVE_MUTEX_INITIALIZER PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP
#endif

#define ARENA_SIZE (1ULL << 33) /* 8 GB 连续虚拟地址空间 */
#define GROUP_MAX 256
#define MAX_SEARCH_DIRS 32
#define MAX_LIB_MAPS 128

uintptr_t g_ohos_arena_lo = 0;
uintptr_t g_ohos_arena_hi = 0;
static uintptr_t g_arena_next = 0;

static OhosElfModule *g_modules = NULL;
static OhosElfModule *g_loading = NULL;
static pthread_mutex_t g_load_lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;

static char g_search_dirs[MAX_SEARCH_DIRS][1024];
static int g_search_dir_count = 0;

typedef struct {
  char soname[128];
  char host_path[1024];
} LibMap;
static LibMap g_lib_maps[MAX_LIB_MAPS];
static int g_lib_map_count = 0;

/* 默认开启 4KB/16KB 页代码与可写数据冲突自动迁出（实测 19.4% 鸿蒙大厂 .so 存在此冲突） */
static int g_move_shared_data = 1;
static uint64_t g_stack_guard = 0;

struct OhosTlsDesc {
  OhosElfModule *module;
  uint64_t offset;
  struct OhosTlsDesc *next;
};

typedef struct {
  uint64_t *where;
  uintptr_t resolver;
} PendingIrel;

static __thread char g_dl_err[512];
static __thread int g_dl_has_err = 0;

static void *dl_set_err(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(g_dl_err, sizeof g_dl_err, fmt, ap);
  va_end(ap);
  g_dl_has_err = 1;
  return NULL;
}

static inline uintptr_t at_addr(const OhosElfModule *m, uintptr_t a) {
  return (m->moved_by && a >= m->moved_lo && a < m->moved_hi) ? a + m->moved_by : a;
}

uint64_t ohos_elf_stack_guard(void) {
  if (!g_stack_guard) {
#ifdef __APPLE__
    arc4random_buf(&g_stack_guard, sizeof g_stack_guard);
#else
    if (getrandom(&g_stack_guard, sizeof g_stack_guard, 0) != (ssize_t)sizeof g_stack_guard) {
      g_stack_guard = 0x595a484f48530a00ULL ^ ((uint64_t)(uintptr_t)&g_stack_guard << 12);
    }
#endif
    /* 保证低字节为 0，增强经典字符串溢出检测并保证非零 */
    g_stack_guard = (g_stack_guard & ~0xffULL) | 0x0000000000000a00ULL;
    if (!g_stack_guard) g_stack_guard = 0x595a484f48530a00ULL;
  }
  return g_stack_guard;
}

int ohos_elf_init(void) {
  pthread_mutex_lock(&g_load_lock);
  ohos_elf_stack_guard();
  if (!g_ohos_arena_lo) {
    void *p = mmap(NULL, ARENA_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) {
      pthread_mutex_unlock(&g_load_lock);
      return -1;
    }
    g_ohos_arena_lo = (uintptr_t)p;
    g_ohos_arena_hi = g_ohos_arena_lo + ARENA_SIZE;
    g_arena_next = g_ohos_arena_lo;
  }
  pthread_mutex_unlock(&g_load_lock);
  return 0;
}

int ohos_elf_add_search_dir(const char *dir) {
  if (!dir || !dir[0]) return -1;
  pthread_mutex_lock(&g_load_lock);
  for (int i = 0; i < g_search_dir_count; i++) {
    if (!strcmp(g_search_dirs[i], dir)) {
      pthread_mutex_unlock(&g_load_lock);
      return 0;
    }
  }
  if (g_search_dir_count >= MAX_SEARCH_DIRS) {
    pthread_mutex_unlock(&g_load_lock);
    return -1;
  }
  strlcpy(g_search_dirs[g_search_dir_count++], dir, sizeof g_search_dirs[0]);
  pthread_mutex_unlock(&g_load_lock);
  return 0;
}

int ohos_elf_map_library(const char *soname, const char *host_path) {
  if (!soname || !soname[0] || !host_path || !host_path[0]) return -1;
  pthread_mutex_lock(&g_load_lock);
  for (int i = 0; i < g_lib_map_count; i++) {
    if (!strcmp(g_lib_maps[i].soname, soname)) {
      strlcpy(g_lib_maps[i].host_path, host_path, sizeof g_lib_maps[i].host_path);
      pthread_mutex_unlock(&g_load_lock);
      return 0;
    }
  }
  if (g_lib_map_count >= MAX_LIB_MAPS) {
    pthread_mutex_unlock(&g_load_lock);
    return -1;
  }
  strlcpy(g_lib_maps[g_lib_map_count].soname, soname, sizeof g_lib_maps[0].soname);
  strlcpy(g_lib_maps[g_lib_map_count].host_path, host_path, sizeof g_lib_maps[0].host_path);
  g_lib_map_count++;
  pthread_mutex_unlock(&g_load_lock);
  return 0;
}

void ohos_elf_set_move_shared_data(int enable) {
  g_move_shared_data = enable ? 1 : 0;
}

OhosElfModule *ohos_elf_modules_head(void) { return g_modules; }

/* --------------------------------------------------------------------------
 * OHOS 系统库清单（无需从 HAP 磁盘加载 .so，符号由 musl/NAPI/NDK shim 接管）
 * 注意：libc++_shared.so 不在此列，它作为真实 ARM64 ELF 从 HAP 或 SDK 递归加载！
 * -------------------------------------------------------------------------- */
int ohos_elf_is_system_lib(const char *basename) {
  static const char *const sys_libs[] = {
      /* 基础 C / POSIX / zlib / 安全库 */
      "libc.so",
      "libm.so",
      "libdl.so",
      "libpthread.so",
      "librt.so",
      "libz.so",
      "libboundscheck.so",
      "libsec_shared.z.so",
      "libicu.so",
      /* 核心 ArkTS / NAPI / UV / JSVM / FFRT / 仓颉系统底座 */
      "libace_napi.z.so",
      "libace_ndk.z.so",
      "libuv.so",
      "libjsvm.so",
      "libffrt.z.so",
      "libqos.so",
      "libark_interop.z.so",
      "libark_jsruntime.so",
      "libcj_frontend_ohos.z.so",
      "libcj_device_info_ffi.z.so",
      "libohos.hilog.so",
      "libohos.base.so",
      "libohos.labels.so",
      "libohos.ffi.so",
      /* 日志 / 调试 / 设备 / Bundle / Ability / Rawfile */
      "libhilog_ndk.z.so",
      "libhilog.so",
      "libhitrace_ndk.z.so",
      "libhiappevent_ndk.z.so",
      "libohhidebug.so",
      "libohhicollie.so",
      "libdeviceinfo_ndk.z.so",
      "libbundle_ndk.z.so",
      "librawfile.z.so",
      "libohresmgr.so",
      "libability_runtime.so",
      "libability_access_control.so",
      "libchild_process.so",
      "libipc_capi.so",
      "libtransient_task.so",
      "libtime_service_ndk.so",
      /* 网络 / 通信 / 安全 / 存储 */
      "libnet_connection.so",
      "libnet_ssl.so",
      "libnet_websocket.so",
      "librcp_c.so",
      "libwifi_ndk.so",
      "libbluetooth_ndk.so",
      "libtelephony_radio.so",
      "libtelephony_data.so",
      "liblocation_ndk.so",
      "libohcrypto.so",
      "libhuks_ndk.z.so",
      "libasset_ndk.z.so",
      "libnative_drm.so",
      "libohfileuri.so",
      "libohfileio.so",
      "libohenvironment.so",
      "libohpreferences.so",
      "libnative_rdb_ndk.z.so",
      "libudmf.so",
      "libpasteboard.so",
      /* 图形 / 窗口 / 显示 / 图像 / Web */
      "libEGL.so",
      "libGLESv2.so",
      "libGLESv3.so",
      "libvulkan.so",
      "libnative_window.so",
      "libnative_window_manager.so",
      "libnative_buffer.so",
      "libnative_image.so",
      "libnative_drawing.so",
      "libnative_vsync.so",
      "libnative_display_manager.so",
      "libnative_display_soloist.so",
      "libnative_color_space_manager.so",
      "libnative_effect.so",
      "libpixelmap.so",
      "libpixelmap_ndk.z.so",
      "libimage_source.so",
      "libimage_source_ndk.z.so",
      "libimage_packer.so",
      "libimage_packer_ndk.z.so",
      "libimage_receiver.so",
      "libimage_receiver_ndk.z.so",
      "libimage_ndk.z.so",
      "libimage_effect.so",
      "libimage_processing.so",
      "libimage_common.so",
      "libohimage.so",
      "libpicture.so",
      "libohweb.so",
      /* 音视频 / 相机 / 传感器 / 输入 / 通知 / 系统服务 */
      "libnative_media_core.so",
      "libnative_media_codecbase.so",
      "libnative_media_acodec.so",
      "libnative_media_adec.so",
      "libnative_media_aenc.so",
      "libnative_media_vdec.so",
      "libnative_media_venc.so",
      "libnative_media_avdemuxer.so",
      "libnative_media_avmuxer.so",
      "libnative_media_avsource.so",
      "libnative_media_avcencinfo.so",
      "libnative_avscreen_capture.so",
      "libavplayer.so",
      "libmedia_asset_manager.so",
      "libvideo_processing.so",
      "libohaudio.so",
      "libohavsession.so",
      "libOpenSLES.so",
      "libohcamera.so",
      "libohsensor.so",
      "libohvibrator.z.so",
      "libohbattery_info.so",
      "libohinput.so",
      "libohinputmethod.so",
      "libohnotification.so",
      "libohcommonevent.so",
      "libohprint.so",
      /* AI / 扩展系统 NDK (OpenHarmony NDK 完整覆盖) */
      "libmindspore_lite_ndk.so",
      "libneural_network_core.so",
      "libneural_network_runtime.so",
      "libnet_http.so",
      "libability_base_want.so",
      "libavimage_generator.so",
      "libavmetadata_extractor.so",
      "libavrecorder.so",
      "libavtranscoder.so",
      "libbackground_process_manager.z.so",
      "libddk_base.z.so",
      "libdevicemanager_ndk.so",
      "libhid.z.so",
      "liblowpower_avsink.so",
      "libnative_fence.so",
      "libohdlp_permission.so",
      "libohfileshare.so",
      "libohscan.so",
      "libos_account_ndk.so",
      "libpurgeable_memory_ndk.z.so",
      "libscsi.z.so",
      "libteec.so",
      "libusb_ndk.z.so",
      "libusb_serial_ndk.z.so",
      "libGLv4.so",
      NULL,
  };
  for (int i = 0; sys_libs[i]; i++) {
    if (!strcmp(basename, sys_libs[i])) return 1;
  }
  return 0;
}

/* --------------------------------------------------------------------------
 * 未实现符号的 ARM64 汇编命名桩表（避免跳转到 NULL 崩溃，清晰记录调用名）
 * -------------------------------------------------------------------------- */
enum { MAX_STUBS = 1024 };
typedef struct {
  const char *name;
  _Atomic int calls;
} MissingStub;

static MissingStub g_stubs[MAX_STUBS + 1];
static int g_stub_count = 0;
static pthread_mutex_t g_stub_lock = PTHREAD_MUTEX_INITIALIZER;

__attribute__((used)) uint64_t ohos_stub_hit(int idx) {
  MissingStub *s = &g_stubs[idx <= MAX_STUBS ? idx : MAX_STUBS];
  int c = atomic_fetch_add(&s->calls, 1);
  if (c < 10) {
    fprintf(stderr, "[hapsim-elf] warning: ELF called unimplemented symbol: %s%s\n",
            s->name ? s->name : "<overflow-stub>", c == 9 ? " (further suppressed)" : "");
  }
  ohos_set_errno(ENOSYS);
  return 0;
}

extern char ohos_stub_table[];
#define OHOS_STUB_STR_(x) #x
#define OHOS_STUB_STR(x) OHOS_STUB_STR_(x)
#define OHOS_STUB_TOTAL 1025
#define OHOS_STUB_SIZE 8

#ifdef __APPLE__
#define OHOS_ASM_SYM(x) "_" #x
#define OHOS_ASM_FUNC(x) ""
#else
#define OHOS_ASM_SYM(x) #x
#define OHOS_ASM_FUNC(x) ".type " #x ", %function\n"
#endif

__asm__(
    ".text\n"
    ".p2align 2\n"
    OHOS_ASM_SYM(ohos_stub_common) ":\n"
    "  stp x29, x30, [sp, #-16]!\n"
    "  mov x29, sp\n"
    "  mov x0, x16\n"
    "  bl " OHOS_ASM_SYM(ohos_stub_hit) "\n"
    "  mov x1, #0\n"
    "  movi v0.2d, #0\n"
    "  movi v1.2d, #0\n"
    "  ldp x29, x30, [sp], #16\n"
    "  ret\n"
    ".p2align 2\n"
    ".globl " OHOS_ASM_SYM(ohos_stub_table) "\n"
    OHOS_ASM_SYM(ohos_stub_table) ":\n"
    ".set i, 0\n"
    ".rept " OHOS_STUB_STR(OHOS_STUB_TOTAL) "\n"
    "  mov x16, #i\n"
    "  b " OHOS_ASM_SYM(ohos_stub_common) "\n"
    ".set i, i + 1\n"
    ".endr\n");

void *ohos_elf_missing_stub(const char *name) {
  pthread_mutex_lock(&g_stub_lock);
  for (int i = 0; i < g_stub_count; i++) {
    if (!strcmp(g_stubs[i].name, name)) {
      pthread_mutex_unlock(&g_stub_lock);
      return ohos_stub_table + OHOS_STUB_SIZE * i;
    }
  }
  if (g_stub_count < MAX_STUBS) {
    char *copy = strdup(name);
    if (copy) {
      int idx = g_stub_count++;
      g_stubs[idx].name = copy;
      atomic_init(&g_stubs[idx].calls, 0);
      pthread_mutex_unlock(&g_stub_lock);
      return ohos_stub_table + OHOS_STUB_SIZE * idx;
    }
  }
  pthread_mutex_unlock(&g_stub_lock);
  return ohos_stub_table + OHOS_STUB_SIZE * MAX_STUBS;
}

/* 缺失数据对象符号 (STT_OBJECT/STT_COMMON) 专用清零数据槽，杜绝解引用 ARM64 指令字崩溃 */
enum { MAX_OBJ_STUBS = 256 };
static char g_obj_stub_storage[MAX_OBJ_STUBS + 1][256];
static const char *g_obj_stub_names[MAX_OBJ_STUBS];
static int g_obj_stub_count = 0;

void *ohos_elf_missing_object_stub(const char *name) {
  pthread_mutex_lock(&g_stub_lock);
  for (int i = 0; i < g_obj_stub_count; i++) {
    if (!strcmp(g_obj_stub_names[i], name)) {
      pthread_mutex_unlock(&g_stub_lock);
      return g_obj_stub_storage[i];
    }
  }
  if (g_obj_stub_count < MAX_OBJ_STUBS) {
    char *copy = strdup(name);
    if (copy) {
      int idx = g_obj_stub_count++;
      g_obj_stub_names[idx] = copy;
      memset(g_obj_stub_storage[idx], 0, sizeof g_obj_stub_storage[idx]);
      pthread_mutex_unlock(&g_stub_lock);
      return g_obj_stub_storage[idx];
    }
  }
  pthread_mutex_unlock(&g_stub_lock);
  return g_obj_stub_storage[MAX_OBJ_STUBS];
}

/* --------------------------------------------------------------------------
 * ELF 符号哈希查找 (DT_GNU_HASH / DT_HASH)
 * -------------------------------------------------------------------------- */
static uint32_t gnu_hash_str(const char *s) {
  uint32_t h = 5381;
  for (; *s; s++) h = h * 33u + (uint8_t)*s;
  return h;
}

static uint32_t sysv_hash_str(const char *s) {
  uint32_t h = 0;
  for (; *s; s++) {
    h = (h << 4) + (uint8_t)*s;
    uint32_t g = h & 0xf0000000u;
    if (g) h ^= g >> 24;
    h &= ~g;
  }
  return h;
}

static const Elf64Sym *find_sym_in_mod(const OhosElfModule *m, const char *name) {
  if (!m || !m->symtab || !m->strtab) return NULL;
  if (m->gnu_hash) {
    const uint32_t *h = m->gnu_hash;
    uint32_t nbuckets = h[0], symoff = h[1], bloom_size = h[2], bloom_shift = h[3];
    const uint64_t *bloom = (const uint64_t *)(h + 4);
    const uint32_t *buckets = (const uint32_t *)(bloom + bloom_size);
    const uint32_t *chain = buckets + nbuckets;
    uint32_t hash = gnu_hash_str(name);
    uint64_t word = bloom[(hash / 64u) % bloom_size];
    uint64_t mask = (1ULL << (hash % 64u)) | (1ULL << ((hash >> bloom_shift) % 64u));
    if ((word & mask) != mask) return NULL;
    uint32_t i = buckets[hash % nbuckets];
    if (i < symoff) return NULL;
    for (;; i++) {
      uint32_t c = chain[i - symoff];
      if ((c | 1u) == (hash | 1u)) {
        const Elf64Sym *s = &m->symtab[i];
        if (s->shndx != 0 && !strcmp(m->strtab + s->name, name)) return s;
      }
      if (c & 1u) return NULL;
    }
  }
  if (m->sysv_hash) {
    const uint32_t *h = m->sysv_hash;
    uint32_t nbucket = h[0];
    const uint32_t *bucket = h + 2;
    const uint32_t *chain = bucket + nbucket;
    for (uint32_t i = bucket[sysv_hash_str(name) % nbucket]; i; i = chain[i]) {
      const Elf64Sym *s = &m->symtab[i];
      if (s->shndx != 0 && !strcmp(m->strtab + s->name, name)) return s;
    }
  }
  return NULL;
}

static uintptr_t sym_addr(const OhosElfModule *m, const Elf64Sym *s) {
  return m->symbols_moved ? (m->base + s->value) : at_addr(m, m->base + s->value);
}

void *ohos_elf_find_symbol(OhosElfModule *mod, const char *symbol) {
  if (!mod || !symbol) return NULL;
  const Elf64Sym *s = find_sym_in_mod(mod, symbol);
  return s ? (void *)sym_addr(mod, s) : NULL;
}

static OhosElfModule *loaded_by_name_locked(const char *name) {
  OhosElfModule *by_name = NULL, *by_soname = NULL;
  for (OhosElfModule *m = g_modules; m; m = m->next) {
    if (!strcmp(m->name, name)) by_name = m;
    if (m->soname[0] && !strcmp(m->soname, name)) by_soname = m;
  }
  return by_name ? by_name : by_soname;
}

OhosElfModule *ohos_elf_find_loaded_by_name(const char *name) {
  pthread_mutex_lock(&g_load_lock);
  OhosElfModule *m = loaded_by_name_locked(name);
  pthread_mutex_unlock(&g_load_lock);
  return m;
}

static OhosElfModule *loaded_by_file_locked(const char *path) {
  struct stat st;
  int has_st = (stat(path, &st) == 0);
  for (OhosElfModule *m = g_modules; m; m = m->next) {
    if (has_st && m->file_dev == (uint64_t)st.st_dev && m->file_ino == (uint64_t)st.st_ino) return m;
    if (m->path && !strcmp(m->path, path)) return m;
  }
  return NULL;
}

static OhosElfModule *needed_by_locked(const char *dep_name) {
  OhosElfModule *d = loaded_by_name_locked(dep_name);
  if (d) return d;
  for (OhosElfModule *l = g_loading; l; l = l->next) {
    if (!strcmp(l->name, dep_name) || (l->soname[0] && !strcmp(l->soname, dep_name))) return l;
  }
  return NULL;
}

static int build_local_group_locked(OhosElfModule *root, OhosElfModule **group, int max) {
  int n = 0;
  if (!root || max <= 0) return 0;
  group[n++] = root;
  for (int i = 0; i < n; i++) {
    OhosElfModule *g = group[i];
    if (!g->dynamic || !g->strtab) continue;
    for (const uint64_t *e = g->dynamic; e[0] != DT_NULL; e += 2) {
      if (e[0] != DT_NEEDED) continue;
      OhosElfModule *dep = needed_by_locked(g->strtab + e[1]);
      if (!dep) continue;
      int seen = 0;
      for (int j = 0; j < n && !seen; j++) seen = (group[j] == dep);
      if (!seen && n < max) group[n++] = dep;
    }
  }
  return n;
}

void *ohos_elf_find_in_group(OhosElfModule *mod, const char *symbol) {
  if (!mod || !symbol) return NULL;
  pthread_mutex_lock(&g_load_lock);
  OhosElfModule *group[GROUP_MAX];
  int n = build_local_group_locked(mod, group, GROUP_MAX);
  void *p = NULL;
  for (int i = 0; i < n && !p; i++) p = ohos_elf_find_symbol(group[i], symbol);
  pthread_mutex_unlock(&g_load_lock);
  return p;
}

void *ohos_elf_find_global(const char *name) {
  if (!name) return NULL;
  pthread_mutex_lock(&g_load_lock);
  void *p = NULL;
  for (OhosElfModule *m = g_modules; m && !p; m = m->next) p = ohos_elf_find_symbol(m, name);
  pthread_mutex_unlock(&g_load_lock);
  return p;
}

OhosElfModule *ohos_elf_module_for_addr(const void *addr) {
  uintptr_t a = (uintptr_t)addr;
  pthread_mutex_lock(&g_load_lock);
  OhosElfModule *found = NULL;
  for (OhosElfModule *m = g_modules; m; m = m->next) {
    if (a >= m->base && a < m->base + m->size) {
      found = m;
      break;
    }
  }
  pthread_mutex_unlock(&g_load_lock);
  return found;
}

void *ohos_elf_find_next(const void *caller, const char *name) {
  pthread_mutex_lock(&g_load_lock);
  void *p = NULL;
  OhosElfModule *self = NULL;
  uintptr_t a = (uintptr_t)caller;
  for (OhosElfModule *m = g_modules; m; m = m->next) {
    if (a >= m->base && a < m->base + m->size) {
      self = m;
      break;
    }
  }
  if (self) {
    OhosElfModule *group[GROUP_MAX];
    for (OhosElfModule *m = g_modules; m && m != self; m = m->next) {
      void *q = ohos_elf_find_symbol(m, name);
      if (!q) continue;
      int n = build_local_group_locked(m, group, GROUP_MAX);
      int needs_caller = 0;
      for (int j = 1; j < n && !needs_caller; j++) needs_caller = (group[j] == self);
      if (!needs_caller) p = q;
    }
    if (!p) {
      int n = build_local_group_locked(self, group, GROUP_MAX);
      for (int i = 1; i < n && !p; i++) p = ohos_elf_find_symbol(group[i], name);
    }
  }
  pthread_mutex_unlock(&g_load_lock);
  return p;
}

int ohos_elf_module_info(const OhosElfModule *mod, OhosElfModuleInfo *out) {
  if (!mod || !out) return -1;
  out->name = mod->name;
  out->soname = mod->soname;
  out->path = mod->path;
  out->base = mod->base;
  out->size = mod->size;
  out->moved_shared_data = mod->moved_by != 0;
  out->raw_svc_count = mod->raw_svc_count;
  out->mrs_tpidr_count = mod->mrs_tpidr_count;
  out->mrs_ctr_count = mod->mrs_ctr_count;
  out->missing_import_count = mod->missing_count;
  out->missing_imports = mod->missing_names;
  return 0;
}

/* --------------------------------------------------------------------------
 * 代码段枚举与 4KB/16KB 页冲突迁出 (plan_data_move + ADRP/ADR/LDR + .eh_frame)
 * -------------------------------------------------------------------------- */
static int next_code_range(const uint8_t *file, size_t file_size, const Elf64Phdr *ph, int phnum,
                           int *idx, uint64_t *from, uint64_t *to) {
  uint64_t shoff = *(const uint64_t *)(file + 40);
  int shnum = *(const uint16_t *)(file + 60);
  if (!shoff || *(const uint16_t *)(file + 58) != 64 || shoff + (uint64_t)shnum * 64 > file_size) shnum = 0;
  for (; *idx < shnum; (*idx)++) {
    const uint8_t *s = file + shoff + (uint64_t)(*idx) * 64;
    uint32_t sh_type = *(const uint32_t *)(s + 4);
    uint64_t sh_flags = *(const uint64_t *)(s + 8);
    uint64_t sh_addr = *(const uint64_t *)(s + 16);
    uint64_t sh_size = *(const uint64_t *)(s + 32);
    if (sh_type != 1 /* SHT_PROGBITS */ || !(sh_flags & 4 /* SHF_EXECINSTR */) || !sh_addr || !sh_size) continue;
    *from = sh_addr;
    *to = sh_addr + sh_size;
    (*idx)++;
    return 1;
  }
  if (*idx == shnum) {
    int any = 0;
    for (int k = 0; k < shnum && !any; k++) {
      const uint8_t *s = file + shoff + (uint64_t)k * 64;
      any = (*(const uint32_t *)(s + 4) == 1 && (*(const uint64_t *)(s + 8) & 4) &&
             *(const uint64_t *)(s + 16) && *(const uint64_t *)(s + 32));
    }
    if (any) return 0;
  }
  for (; *idx - shnum < phnum; (*idx)++) {
    const Elf64Phdr *p = &ph[*idx - shnum];
    if (p->type != PT_LOAD || !(p->flags & 1)) continue;
    *from = p->vaddr;
    *to = p->vaddr + p->filesz;
    (*idx)++;
    return 1;
  }
  return 0;
}

static const uint8_t *in_file_range(const uint8_t *file, size_t file_size, const Elf64Phdr *ph, int phnum,
                                    uint64_t from, uint64_t to) {
  for (int i = 0; i < phnum; i++) {
    if (ph[i].type != PT_LOAD || from < ph[i].vaddr || to > ph[i].vaddr + ph[i].filesz) continue;
    uint64_t off = ph[i].offset + (from - ph[i].vaddr);
    return off + (to - from) <= file_size ? file + off : NULL;
  }
  return NULL;
}

static int code_page_conflict(const Elf64Phdr *ph, int phnum, size_t page, uint64_t *lo) {
  uint64_t rl = 0, rh = 0;
  int found = 0;
  for (int i = 0; i < phnum; i++) {
    if (ph[i].type == PT_GNU_RELRO) {
      rl = ph[i].vaddr;
      rh = ph[i].vaddr + ph[i].memsz;
    }
  }
  for (int i = 0; i < phnum; i++) {
    if (ph[i].type != PT_LOAD || !(ph[i].flags & 1)) continue;
    uint64_t from = ph[i].vaddr & ~(uint64_t)(page - 1);
    uint64_t to = (ph[i].vaddr + ph[i].memsz + page - 1) & ~(uint64_t)(page - 1);
    for (int j = 0; j < phnum; j++) {
      if (ph[j].type != PT_LOAD || !(ph[j].flags & 2)) continue;
      uint64_t ws = ph[j].vaddr > from ? ph[j].vaddr : from;
      uint64_t we = ph[j].vaddr + ph[j].memsz < to ? ph[j].vaddr + ph[j].memsz : to;
      if (ws >= we) continue;
      uint64_t bad = we;
      if (rh <= rl || ws < rl) bad = ws;
      else if (we > rh) bad = ws > rh ? ws : rh;
      if (bad < we && (!found || bad < *lo)) {
        *lo = bad;
        found = 1;
      }
    }
  }
  return found;
}

static int plan_data_move(const Elf64Phdr *ph, int phnum, size_t page, uint64_t span,
                          uint64_t *lo, uint64_t *hi, uint64_t *by) {
  uint64_t c = 0;
  if (!code_page_conflict(ph, phnum, page, &c)) return 0;
  *lo = c & ~(uint64_t)0xfffULL;
  *hi = 0;
  for (int i = 0; i < phnum; i++) {
    if (ph[i].type != PT_LOAD) continue;
    uint64_t end = ph[i].vaddr + ph[i].memsz;
    if (end <= *lo) continue;
    if (ph[i].flags & 1) return -1;
    if (end > *hi) *hi = end;
  }
  *by = span - (*lo & ~(uint64_t)(page - 1));
  return 1;
}

static inline int64_t sign_ext(uint64_t v, int bits) {
  return (int64_t)(v << (64 - bits)) >> (64 - bits);
}

static int count_oob_moved_refs(const uint8_t *file, size_t file_size, const Elf64Phdr *ph, int phnum,
                                uint64_t move_lo, uint64_t move_hi, uint64_t move_by) {
  int cnt = 0;
  uint64_t from = 0, to = 0;
  for (int idx = 0; next_code_range(file, file_size, ph, phnum, &idx, &from, &to);) {
    const uint8_t *code = in_file_range(file, file_size, ph, phnum, from, to);
    if (!code) continue;
    uint64_t start = (from + 3u) & ~(uint64_t)3u;
    for (uint64_t va = start; va + 4 <= to; va += 4) {
      uint32_t i = *(const uint32_t *)(code + (va - from));
      if ((i & 0x9f000000u) == 0x10000000u || (i & 0x3b000000u) == 0x18000000u) {
        int is_adr = ((i & 0x9f000000u) == 0x10000000u);
        int64_t imm = is_adr ? sign_ext(((i >> 29) & 3u) | ((uint64_t)((i >> 5) & 0x7ffffu) << 2), 21)
                             : sign_ext((i >> 5) & 0x7ffffu, 19) * 4;
        uint64_t target = va + (uint64_t)imm;
        if (target < move_lo || target >= move_hi) continue;
        int64_t v = imm + (int64_t)move_by;
        if (v < -(1 << 20) || v >= (1 << 20)) cnt++;
      }
    }
  }
  return cnt;
}

static int emit_b_insn(uintptr_t from_pc, uintptr_t to_pc, uint32_t *out) {
  int64_t diff = (int64_t)(to_pc - from_pc);
  if ((diff & 3) != 0 || diff < -(1LL << 27) || diff >= (1LL << 27)) return -1;
  *out = 0x14000000u | (((uint32_t)(diff >> 2)) & 0x03ffffffu);
  return 0;
}

static int emit_adrp_insn(uintptr_t pc, uintptr_t target, uint32_t rd, uint32_t *out) {
  int64_t pdiff = (int64_t)((target & ~(uintptr_t)0xfffu) - (pc & ~(uintptr_t)0xfffu)) >> 12;
  if (pdiff != sign_ext((uint64_t)pdiff, 21)) return -1;
  *out = 0x90000000u | ((uint32_t)(pdiff & 3) << 29) | ((uint32_t)((pdiff >> 2) & 0x7ffff) << 5) | (rd & 31u);
  return 0;
}

/* 对超 ±1MB 的 ADR / LDR literal 生成 ±4GB 可执行 Thunk（零寄存器/标志位/栈污染） */
static int emit_moved_oob_thunk(uintptr_t orig_pc, uint32_t orig_insn, uintptr_t new_target,
                                uint32_t **cur, uint32_t *end) {
  int is_adr = ((orig_insn & 0x9f000000u) == 0x10000000u);
  uint32_t rd = orig_insn & 31u;
  uint32_t lo12 = (uint32_t)(new_target & 0xfffu);
  uint32_t *t = *cur;
  uintptr_t thunk_pc = (uintptr_t)t;
  uint32_t b_to_thunk = 0;
  if (emit_b_insn(orig_pc, thunk_pc, &b_to_thunk) != 0) return -1;

  if (is_adr) {
    if (t + 3 > end) return -1;
    if (emit_adrp_insn(thunk_pc, new_target, rd, &t[0]) != 0) return -1;
    t[1] = 0x91000000u | (lo12 << 10) | (rd << 5) | rd; /* add Xd, Xd, #lo12 */
    if (emit_b_insn((uintptr_t)&t[2], orig_pc + 4, &t[2]) != 0) return -1;
    *cur = t + 3;
  } else {
    int is_simd = ((orig_insn >> 26) & 1u) != 0;
    uint32_t opc = (orig_insn >> 30) & 3u;
    if (!is_simd && rd != 31u && opc <= 2u) {
      if (t + 4 > end) return -1;
      if (emit_adrp_insn(thunk_pc, new_target, rd, &t[0]) != 0) return -1;
      t[1] = 0x91000000u | (lo12 << 10) | (rd << 5) | rd; /* add Xd, Xd, #lo12 */
      /* ldr Wt / ldr Xt / ldrsw Xt, [Xd] */
      uint32_t ldr_op = (opc == 0u) ? 0xb9400000u : (opc == 1u ? 0xf9400000u : 0xb9800000u);
      t[2] = ldr_op | (rd << 5) | rd;
      if (emit_b_insn((uintptr_t)&t[3], orig_pc + 4, &t[3]) != 0) return -1;
      *cur = t + 4;
    } else if (is_simd && opc <= 2u) {
      if (t + 6 > end) return -1;
      t[0] = 0xf81f0ff0u; /* str x16, [sp, #-16]! */
      if (emit_adrp_insn((uintptr_t)&t[1], new_target, 16u, &t[1]) != 0) return -1;
      t[2] = 0x91000000u | (lo12 << 10) | (16u << 5) | 16u; /* add x16, x16, #lo12 */
      /* ldr St / Dt / Qt, [x16] */
      uint32_t ldr_op = (opc == 0u) ? 0xbd400000u : (opc == 1u ? 0xfd400000u : 0x3dc00000u);
      t[3] = ldr_op | (16u << 5) | rd;
      t[4] = 0xf84107f0u; /* ldr x16, [sp], #16 */
      if (emit_b_insn((uintptr_t)&t[5], orig_pc + 4, &t[5]) != 0) return -1;
      *cur = t + 6;
    } else {
      return -1;
    }
  }
  *(uint32_t *)orig_pc = b_to_thunk;
  return 0;
}

static long patch_moved_range(const OhosElfModule *m, uint64_t from, uint64_t to,
                              uint32_t **thunk_cur, uint32_t *thunk_end, uint64_t *bad_at) {
  long patched = 0;
  int64_t pages = (int64_t)(m->moved_by >> 12);
  for (uint64_t va = (from + 3u) & ~(uint64_t)3u; va + 4 <= to; va += 4) {
    uint32_t *insn = (uint32_t *)(m->base + va);
    uint32_t i = *insn;
    uintptr_t pc = m->base + va;
    if ((i & 0x9f000000u) == 0x90000000u) { /* ADRP */
      int64_t imm = sign_ext(((i >> 29) & 3u) | ((uint64_t)((i >> 5) & 0x7ffffu) << 2), 21);
      uintptr_t target = (pc & ~(uintptr_t)0xfffu) + (uintptr_t)(imm << 12);
      if (target < m->moved_lo || target >= m->moved_hi) continue;
      int64_t v = imm + pages;
      if (v != sign_ext((uint64_t)v, 21)) {
        *bad_at = va;
        return -1;
      }
      *insn = (i & 0x9f00001fu) | ((uint32_t)(v & 3) << 29) | ((uint32_t)((v >> 2) & 0x7ffff) << 5);
      patched++;
    } else if ((i & 0x9f000000u) == 0x10000000u || (i & 0x3b000000u) == 0x18000000u) { /* ADR / LDR literal */
      int is_adr = ((i & 0x9f000000u) == 0x10000000u);
      int64_t imm = is_adr ? sign_ext(((i >> 29) & 3u) | ((uint64_t)((i >> 5) & 0x7ffffu) << 2), 21)
                           : sign_ext((i >> 5) & 0x7ffffu, 19) * 4;
      uintptr_t target = pc + (uintptr_t)imm;
      if (target < m->moved_lo || target >= m->moved_hi) continue;
      int64_t v = imm + (int64_t)m->moved_by;
      if (v < -(1 << 20) || v >= (1 << 20)) {
        if (!thunk_cur || !*thunk_cur ||
            emit_moved_oob_thunk(pc, i, target + m->moved_by, thunk_cur, thunk_end) != 0) {
          *bad_at = va;
          return -1;
        }
        patched++;
        continue;
      }
      if (is_adr) *insn = (i & 0x9f00001fu) | ((uint32_t)(v & 3) << 29) | ((uint32_t)((v >> 2) & 0x7ffff) << 5);
      else *insn = (i & 0xff00001fu) | ((uint32_t)((v >> 2) & 0x7ffff) << 5);
      patched++;
    }
  }
  return patched;
}

static long patch_moved_refs(const OhosElfModule *m, const uint8_t *file, size_t file_size,
                             const Elf64Phdr *ph, int phnum,
                             uint32_t **thunk_cur, uint32_t *thunk_end, uint64_t *bad_at) {
  long total = 0;
  uint64_t from = 0, to = 0;
  for (int i = 0; next_code_range(file, file_size, ph, phnum, &i, &from, &to);) {
    long r = patch_moved_range(m, from, to, thunk_cur, thunk_end, bad_at);
    if (r < 0) return -1;
    total += r;
  }
  return total;
}

static uint64_t read_uleb128(const uint8_t **pp) {
  const uint8_t *p = *pp;
  uint64_t r = 0;
  int s = 0;
  uint8_t b;
  do {
    b = *p++;
    if (s < 64) r |= (uint64_t)(b & 0x7fu) << s;
    s += 7;
  } while (b & 0x80u);
  *pp = p;
  return r;
}

static uint64_t read_sleb128(const uint8_t **pp) {
  const uint8_t *p = *pp;
  uint64_t r = 0;
  int s = 0;
  uint8_t b;
  do {
    b = *p++;
    r |= (uint64_t)(b & 0x7fu) << s;
    s += 7;
  } while (b & 0x80u);
  if (s < 64 && (b & 0x40u)) r |= -(1ULL << s);
  *pp = p;
  return r;
}

static int eh_patch_ptr(const OhosElfModule *m, uint8_t enc, uint8_t *p, uint64_t fa, int do_write) {
  if (enc == 0xff) return 0;
  int sz = 0;
  int64_t v = 0;
  switch (enc & 0x0f) {
    case 0x00: case 0x04: case 0x0c: sz = 8; memcpy(&v, p, 8); break;
    case 0x03: { uint32_t u; memcpy(&u, p, 4); v = u; sz = 4; break; }
    case 0x0b: { int32_t s; memcpy(&s, p, 4); v = s; sz = 4; break; }
    case 0x02: { uint16_t u; memcpy(&u, p, 2); v = u; sz = 2; break; }
    case 0x0a: { int16_t s; memcpy(&s, p, 2); v = s; sz = 2; break; }
    case 0x01: case 0x09: {
      const uint8_t *q = p;
      v = (enc & 0x0f) == 0x01 ? (int64_t)read_uleb128(&q) : (int64_t)read_sleb128(&q);
      sz = (int)(q - p);
      break;
    }
    default: return -1;
  }
  if (!do_write || (enc & 0x70) != 0x10) return sz;
  uint64_t target = fa + (uint64_t)v;
  uint64_t lo = m->moved_lo - m->base, hi = m->moved_hi - m->base;
  if (target < lo || target >= hi) return sz;
  int64_t nv = v + (int64_t)m->moved_by;
  switch (enc & 0x0f) {
    case 0x00: case 0x04: case 0x0c: memcpy(p, &nv, 8); return sz;
    case 0x0b: if (nv != (int32_t)nv) return -1; { int32_t s = (int32_t)nv; memcpy(p, &s, 4); } return sz;
    case 0x03: if (nv < 0 || nv > 0xffffffffLL) return -1; { uint32_t u = (uint32_t)nv; memcpy(p, &u, 4); } return sz;
    default: return -1;
  }
}

static int find_eh_frame(const OhosElfModule *m, const uint8_t *file, size_t file_size,
                         const Elf64Phdr *ph, int phnum, uint64_t *start, uint64_t *end) {
  uint64_t shoff = *(const uint64_t *)(file + 40);
  uint16_t shentsize = *(const uint16_t *)(file + 58), shnum = *(const uint16_t *)(file + 60);
  uint16_t shstrndx = *(const uint16_t *)(file + 62);
  if (shoff && shentsize == 64 && shoff + (uint64_t)shnum * 64 <= file_size && shstrndx < shnum) {
    const uint8_t *strs = file + shoff + (uint64_t)shstrndx * 64;
    uint64_t stroff = *(const uint64_t *)(strs + 24), strsize = *(const uint64_t *)(strs + 32);
    for (int i = 0; i < shnum && stroff + strsize <= file_size; i++) {
      const uint8_t *s = file + shoff + (uint64_t)i * 64;
      uint32_t name = *(const uint32_t *)s;
      if (name + 10 > strsize || memcmp(file + stroff + name, ".eh_frame", 10)) continue;
      *start = *(const uint64_t *)(s + 16);
      *end = *start + *(const uint64_t *)(s + 32);
      return *start != 0;
    }
    return 0;
  }
  for (int i = 0; i < phnum; i++) {
    if (ph[i].type != PT_GNU_EH_FRAME) continue;
    const uint8_t *hdr = (const uint8_t *)(m->base + ph[i].vaddr);
    if (hdr[0] != 1 || hdr[1] != 0x1b) return 0;
    int32_t rel = 0;
    memcpy(&rel, hdr + 4, 4);
    *start = ph[i].vaddr + 4 + (int64_t)rel;
    for (int j = 0; j < phnum; j++) {
      if (ph[j].type == PT_LOAD && *start >= ph[j].vaddr && *start < ph[j].vaddr + ph[j].filesz) {
        *end = ph[j].vaddr + ph[j].filesz;
        return 1;
      }
    }
  }
  return 0;
}

static int move_eh_frame(const OhosElfModule *m, const uint8_t *file, size_t file_size,
                         const Elf64Phdr *ph, int phnum) {
  uint64_t start = 0, end = 0;
  uint64_t lo = m->moved_lo - m->base, hi = m->moved_hi - m->base;
  if (!find_eh_frame(m, file, file_size, ph, phnum, &start, &end)) return 0;
  if (start < hi && end > lo) return -1;
  uint64_t pos = start;
  while (pos + 4 <= end) {
    uint8_t *rec = (uint8_t *)(m->base + pos);
    uint64_t len = *(uint32_t *)rec, hdr = 4;
    if (len == 0) break;
    if (len == 0xffffffffu) {
      len = *(uint64_t *)(rec + 4);
      hdr = 12;
    }
    uint64_t next = pos + hdr + len;
    if (next > end) break;
    uint8_t *body = rec + hdr;
    uint32_t id = *(uint32_t *)body;
    if (id == 0) { /* CIE */
      const uint8_t *q = body + 4;
      uint8_t version = *q++;
      const char *aug = (const char *)q;
      q += strlen(aug) + 1;
      if (aug[0] == 'e' && aug[1] == 'h') q += 8;
      read_uleb128(&q);
      read_sleb128(&q);
      if (version == 1) q++;
      else read_uleb128(&q);
      if (aug[0] == 'z') {
        read_uleb128(&q);
        for (const char *a = aug + 1; *a; a++) {
          if (*a == 'R' || *a == 'L') q++;
          else if (*a == 'P') {
            uint8_t enc = *q++;
            int n = eh_patch_ptr(m, enc, (uint8_t *)q, (uint64_t)((uintptr_t)q - m->base), 1);
            if (n < 0) return -1;
            q += n;
          } else if (*a != 'S' && *a != 'B') break;
        }
      }
    }
    pos = next;
  }
  return 0;
}

static uint32_t count_dynsyms(const OhosElfModule *m) {
  if (m->sysv_hash) return m->sysv_hash[1];
  if (!m->gnu_hash) return 0;
  const uint32_t *h = m->gnu_hash;
  uint32_t nbuckets = h[0], symoff = h[1];
  const uint32_t *buckets = (const uint32_t *)((const uint64_t *)(h + 4) + h[2]);
  const uint32_t *chain = buckets + nbuckets;
  uint32_t last = 0;
  for (uint32_t i = 0; i < nbuckets; i++) {
    if (buckets[i] > last) last = buckets[i];
  }
  if (last < symoff) return symoff;
  while (!(chain[last - symoff] & 1u)) last++;
  return last + 1;
}

static void move_dynamic_and_syms(OhosElfModule *m, uint64_t *d) {
  uint64_t lo = m->moved_lo - m->base, hi = m->moved_hi - m->base;
  for (uint64_t *e = d; e[0] != DT_NULL; e += 2) {
    switch (e[0]) {
      case DT_PLTGOT: case DT_HASH: case DT_STRTAB: case DT_SYMTAB: case DT_RELA:
      case DT_INIT: case DT_FINI: case DT_JMPREL: case DT_INIT_ARRAY: case DT_FINI_ARRAY:
      case DT_PREINIT_ARRAY: case DT_RELR: case DT_GNU_HASH: case DT_ANDROID_RELA:
      case DT_ANDROID_RELR: case DT_TLSDESC_PLT: case DT_TLSDESC_GOT:
      case DT_VERSYM: case DT_VERDEF: case DT_VERNEED:
        if (e[1] >= lo && e[1] < hi) e[1] += m->moved_by;
        break;
    }
  }
  if (m->symtab) {
    uint32_t n = count_dynsyms(m);
    Elf64Sym *syms = (Elf64Sym *)(uintptr_t)m->symtab;
    for (uint32_t i = 1; i < n; i++) {
      Elf64Sym *s = &syms[i];
      if (s->shndx == 0 || s->shndx == 0xfff1 /* SHN_ABS */ || (s->info & 0xf) == 6 /* STT_TLS */) continue;
      if (s->value >= lo && s->value < hi) s->value += m->moved_by;
    }
    m->symbols_moved = 1;
  }
}

#ifdef __APPLE__
/* --------------------------------------------------------------------------
 * Apple Silicon cache flush patch (__aarch64_sync_cache_range / __clear_cache)
 * -------------------------------------------------------------------------- */
static void host_clear_cache(void *start, void *end) {
  if (end > start) ohos_flush_icache(start, (size_t)((const char *)end - (const char *)start));
}

static void patch_clear_cache_at(uintptr_t addr) {
  uint32_t *ins = (uint32_t *)addr;
  ins[0] = 0x58000050u; /* ldr x16, .+8 */
  ins[1] = 0xd61f0200u; /* br  x16 */
  uint64_t target = (uint64_t)(uintptr_t)&host_clear_cache;
  memcpy(ins + 2, &target, sizeof target);
}

static void patch_clear_cache_exports(OhosElfModule *m) {
  const Elf64Sym *s1 = find_sym_in_mod(m, "__aarch64_sync_cache_range");
  const Elf64Sym *s2 = find_sym_in_mod(m, "__clear_cache");
  uintptr_t a1 = s1 ? sym_addr(m, s1) : 0;
  uintptr_t a2 = s2 ? sym_addr(m, s2) : 0;
  if (a1) patch_clear_cache_at(a1);
  if (a2 && (!a1 || a2 + 16 <= a1 || a1 + 16 <= a2)) patch_clear_cache_at(a2);
}
#endif

/* --------------------------------------------------------------------------
 * 导入符号解析与重定位应用（支持父-子双向依赖的标准 ld.so 整树作用域）
 * -------------------------------------------------------------------------- */
static void build_import_scope_locked(OhosElfModule *self, OhosElfModule *root) {
  if (!root) root = self;
  OhosElfModule *self_grp[GROUP_MAX];
  int sn = build_local_group_locked(self, self_grp, GROUP_MAX);
  OhosElfModule *root_grp[GROUP_MAX];
  int rn = (root != self) ? build_local_group_locked(root, root_grp, GROUP_MAX) : 0;
  int globals = 0;
  for (OhosElfModule *m = g_modules; m; m = m->next) globals += m->is_global;
  self->scope_count = 0;
  self->scope = malloc((size_t)(sn + rn + globals) * sizeof(OhosElfModule *));
  if (!self->scope) return;
  int cnt = 0;
  /* 1. 优先搜索 self 自身的直接与传递 DT_NEEDED 依赖树（对齐 OHOS musl/bionic 局部作用域，
   *    彻底杜绝高德 libboringssl.so -> libboringcrypto.so 的 OPENSSL_sk_value 被先加载的 libgaea.so/libopenssl.so 串台劫持！） */
  for (int i = 0; i < sn; i++) self->scope[cnt++] = self_grp[i];
  /* 2. 再搜索同次加载树 root 下的其余兄弟模块（支持父-子双向依赖如 libkmp_export <-> libkmp_stdlib） */
  for (int i = 0; i < rn; i++) {
    int dup = 0;
    for (int j = 0; j < cnt; j++) {
      if (self->scope[j] == root_grp[i]) { dup = 1; break; }
    }
    if (!dup) self->scope[cnt++] = root_grp[i];
  }
  self->local_scope_count = cnt;
  /* 3. 最后搜索全局 RTLD_GLOBAL 模块（按加载先后顺序） */
  if (globals > 0) {
    OhosElfModule **gbuf = malloc((size_t)globals * sizeof(OhosElfModule *));
    if (gbuf) {
      int gidx = globals;
      for (OhosElfModule *m = g_modules; m; m = m->next) {
        if (m->is_global) gbuf[--gidx] = m;
      }
      for (int i = 0; i < globals; i++) {
        int dup = 0;
        for (int j = 0; j < cnt; j++) {
          if (self->scope[j] == gbuf[i]) { dup = 1; break; }
        }
        if (!dup) self->scope[cnt++] = gbuf[i];
      }
      free(gbuf);
    }
  }
  self->scope_count = cnt;

  /* 4. 构造同树符号介入列表 interpose_scope：按 root BFS 顺序收录排在 self 之前的同树模块，
   *    实现标准 System V ELF Symbol Interposition（解决微信 libfeat_weapp.so 树内
   *    libfeat_jsapi.so 与 libiam_feat_weapp_agent_runtime.so 共享唯一 WABaseManagerSingleton 单例）。 */
  self->interpose_count = 0;
  self->interpose_scope = NULL;
  if (rn > 1 && !self->is_symbolic) {
    int self_pos = -1;
    for (int i = 0; i < rn; i++) {
      if (root_grp[i] == self) { self_pos = i; break; }
    }
    if (self_pos > 0) {
      self->interpose_scope = malloc((size_t)self_pos * sizeof(OhosElfModule *));
      if (self->interpose_scope) {
        for (int i = 0; i < self_pos; i++) self->interpose_scope[i] = root_grp[i];
        self->interpose_count = self_pos;
      }
    }
  }
}

static void note_plt_calls(OhosElfModule *m, const Elf64Rela *plt, size_t n) {
  uint32_t max_sym = 0;
  for (size_t i = 0; i < n; i++) {
    if ((uint32_t)plt[i].info == R_AARCH64_JUMP_SLOT) {
      uint32_t si = (uint32_t)(plt[i].info >> 32);
      if (si >= max_sym) max_sym = si + 1;
    }
  }
  if (!max_sym) return;
  m->called = calloc(max_sym, 1);
  if (!m->called) return;
  m->called_count = max_sym;
  for (size_t i = 0; i < n; i++) {
    if ((uint32_t)plt[i].info == R_AARCH64_JUMP_SLOT) m->called[plt[i].info >> 32] = 1;
  }
}

static void *import_from_mod(const OhosElfModule *m, const char *name, int is_call) {
  const Elf64Sym *s = find_sym_in_mod(m, name);
  if (!s) return NULL;
  int stype = s->info & 0xf;
  if (is_call && (stype == 1 /* STT_OBJECT */ || stype == 5 /* STT_COMMON */ || stype == 6 /* STT_TLS */)) {
    return NULL;
  }
  return (void *)sym_addr(m, s);
}

static void record_missing(OhosElfModule *self, const char *name) {
  for (int i = 0; i < self->missing_count; i++) {
    if (!strcmp(self->missing_seen[i], name)) return;
  }
  if (self->missing_count >= self->missing_cap) {
    int ncap = self->missing_cap ? self->missing_cap * 2 : 16;
    char **grown = realloc(self->missing_seen, (size_t)ncap * sizeof(char *));
    if (!grown) return;
    self->missing_seen = grown;
    self->missing_cap = ncap;
  }
  self->missing_seen[self->missing_count++] = strdup(name);
  size_t used = strlen(self->missing_names), len = strlen(name);
  if (!self->missing_cut && used + len + 3 < sizeof self->missing_names) {
    snprintf(self->missing_names + used, sizeof self->missing_names - used, "%s%s", used ? ", " : "", name);
  } else {
    self->missing_cut = 1;
  }
}

static int is_cxx_rtti_sym(const char *name) {
  if (!name || name[0] != '_' || name[1] != 'Z') return 0;
  /* Itanium C++ ABI 跨 .so __dynamic_cast / std::any_cast / catch 依赖 _ZTI / _ZTS 全进程唯一 */
  return (!strncmp(name, "_ZTI", 4) || !strncmp(name, "_ZTS", 4));
}

/* 全进程唯一 canonical C++ RTTI 注册表（g_load_lock 保护）：
 * 防止多层依赖（如 libAemonPlayerNapi -> libAemonPlayer -> libhodor -> libaegon）
 * 因各模块 scope 顺序不同把 _ZTI 与 _ZTS 绑定到不同模块，导致 type_info->__type_name != GOT[_ZTS]。 */
#define RTTI_CANON_BUCKETS 4096u
typedef struct RttiCanonEntry {
  char *name;
  void *addr;
  OhosElfModule *owner;
  struct RttiCanonEntry *next;
} RttiCanonEntry;
static RttiCanonEntry *g_rtti_canon[RTTI_CANON_BUCKETS];

static uint32_t rtti_canon_hash(const char *s) {
  uint32_t h = 2166136261u;
  for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
    h ^= (uint32_t)*p;
    h *= 16777619u;
  }
  return h & (RTTI_CANON_BUCKETS - 1u);
}

static void *rtti_canon_find(const char *name) {
  uint32_t b = rtti_canon_hash(name);
  for (RttiCanonEntry *e = g_rtti_canon[b]; e; e = e->next) {
    if (!strcmp(e->name, name)) return e->addr;
  }
  return NULL;
}

static void *rtti_canon_get_or_set(const char *name, void *addr, OhosElfModule *owner) {
  uint32_t b = rtti_canon_hash(name);
  for (RttiCanonEntry *e = g_rtti_canon[b]; e; e = e->next) {
    if (!strcmp(e->name, name)) return e->addr;
  }
  RttiCanonEntry *e = (RttiCanonEntry *)malloc(sizeof *e);
  if (e) {
    e->name = strdup(name);
    if (!e->name) {
      free(e);
    } else {
      e->addr = addr;
      e->owner = owner;
      e->next = g_rtti_canon[b];
      g_rtti_canon[b] = e;
    }
  }
  return addr;
}

static void rtti_canon_purge_owner(OhosElfModule *owner) {
  if (!owner) return;
  for (uint32_t i = 0; i < RTTI_CANON_BUCKETS; i++) {
    RttiCanonEntry **pp = &g_rtti_canon[i];
    while (*pp) {
      RttiCanonEntry *e = *pp;
      if (e->owner == owner) {
        *pp = e->next;
        free(e->name);
        free(e);
      } else {
        pp = &e->next;
      }
    }
  }
}

static void *resolve_symbol(OhosElfModule *self, const Elf64Sym *sym) {
  if (!sym) return NULL;
  const char *name = self->strtab + sym->name;
  size_t index = (size_t)(sym - self->symtab);
  int bind = (sym->info >> 4);
  int vis = (sym->other & 3);
  int is_call = ((sym->info & 0xf) == 2 /* STT_FUNC */) || (index < self->called_count && self->called[index]);
  int is_weak = (bind == 2 /* STB_WEAK */);
  int is_rtti = is_cxx_rtti_sym(name);

  if (sym->shndx != 0) {
    /* 公开 C++ RTTI (_ZTI/_ZTS) 走全进程唯一 canonical 表（先定义者胜出），
     * 保证任意深度依赖树下 _ZTI 与 _ZTS 与 type_info->__type_name 指针恒等一致。 */
    if (bind != 0 /* 非 STB_LOCAL */ && vis == 0 /* STV_DEFAULT */ && is_rtti) {
      return rtti_canon_get_or_set(name, (void *)sym_addr(self, sym), self);
    }
    /* 标准 ELF Symbol Interposition（非 DF_SYMBOLIC、非 STB_LOCAL、STV_DEFAULT）：
     * 若同次加载树中排在 self 之前的兄弟库已定义同一公开符号，先定义者胜出（排除模块入口 napi_onLoad/JNI_OnLoad）。 */
    if (bind != 0 && vis == 0 && !self->is_symbolic && self->interpose_count > 0 &&
        strcmp(name, "napi_onLoad") != 0 && strcmp(name, "JNI_OnLoad") != 0) {
      for (int i = 0; i < self->interpose_count; i++) {
        void *ip = import_from_mod(self->interpose_scope[i], name, is_call);
        if (ip) return ip;
      }
    }
    return (void *)sym_addr(self, sym);
  }

  if (is_rtti) {
    void *cp = rtti_canon_find(name);
    if (cp) return cp;
  }

  /* 1. BFS 第 1 层：优先搜索本模块的直接 DT_NEEDED 依赖（self->deps），
   *    对应真实 musl ld.so BFS 第 1 层中的包内直接依赖库（如 libboringssl -> libboringcrypto）。 */
  for (int i = 0; i < self->dep_count; i++) {
    void *p = import_from_mod(self->deps[i], name, is_call);
    if (p) {
      if (is_rtti) return rtti_canon_get_or_set(name, p, self->deps[i]);
      return p;
    }
  }

  /* 2. BFS 第 1 层（系统直接 DT_NEEDED）：系统 NAPI/NDK 与 musl/libz/libm 宿主兼容层。
   *    与真实 OHOS musl ld.so 一致，显式直接依赖的系统库 (libc/libz/libm/libuv/libace_napi)
   *    位于 BFS 第 1 层，优先级高于第 2+ 层传递依赖及 RTLD_GLOBAL，彻底杜绝淘宝
   *    libimagekit.so (直接依赖 libz.so) 被第 2 层传递依赖 libxnet_next -> libtnet.so
   *    静态编入的私有 zlib (inflate/inflateEnd) 劫持导致 free_list_checksum_botch！ */
  void *p = ohos_napi_ndk_lookup(name);
  if (p) return p;

  p = ohos_musl_lookup(name);
  if (p) return p;

  /* 3. BFS 第 2+ 层（传递 DT_NEEDED、同加载树兄弟）与其余 RTLD_GLOBAL 已加载业务模块 */
  for (int i = 0; i < self->scope_count; i++) {
    p = import_from_mod(self->scope[i], name, is_call);
    if (p) {
      if (is_rtti) return rtti_canon_get_or_set(name, p, self->scope[i]);
      return p;
    }
  }

  /* 4. 强符号兜底搜索其他已加载模块 */
  if (!is_weak) {
    for (OhosElfModule *m = g_modules; m; m = m->next) {
      p = import_from_mod(m, name, is_call);
      if (p) {
        if (is_rtti) return rtti_canon_get_or_set(name, p, m);
        return p;
      }
    }
  }

  if (is_weak) return NULL;

  record_missing(self, name);
  int stype = sym->info & 0xf;
  if (stype == 1 /* STT_OBJECT */ || stype == 5 /* STT_COMMON */) {
    return ohos_elf_missing_object_stub(name);
  }
  return ohos_elf_missing_stub(name);
}

static void apply_one_rela(OhosElfModule *m, const Elf64Rela *r, PendingIrel **irels,
                           size_t *irel_cnt, size_t *irel_cap) {
  uint32_t type = (uint32_t)r->info;
  uint32_t symi = (uint32_t)(r->info >> 32);
  uint64_t *where = (uint64_t *)at_addr(m, m->base + r->offset);
  const Elf64Sym *sym = symi ? &m->symtab[symi] : NULL;

  switch (type) {
    case R_AARCH64_NONE:
      break;
    case R_AARCH64_RELATIVE:
      *where = at_addr(m, m->base + (uint64_t)r->addend);
      break;
    case R_AARCH64_ABS64:
    case R_AARCH64_GLOB_DAT:
    case R_AARCH64_JUMP_SLOT: {
      void *t = resolve_symbol(m, sym);
      *where = t ? (uint64_t)(uintptr_t)t + (uint64_t)r->addend : 0;
      break;
    }
    case R_AARCH64_TLSDESC: {
      uint64_t off = (sym && sym->shndx ? sym->value : 0) + (uint64_t)r->addend;
      where[0] = (uint64_t)(uintptr_t)ohos_tlsdesc_resolver;
      where[1] = (uint64_t)(uintptr_t)ohos_tls_descriptor_alloc(m, off);
      break;
    }
    case R_AARCH64_TLS_DTPMOD64:
      *where = (uint64_t)(uintptr_t)m;
      break;
    case R_AARCH64_TLS_DTPREL64:
      *where = (sym && sym->shndx ? sym->value : 0) + (uint64_t)r->addend;
      break;
    case R_AARCH64_TLS_TPREL64: {
      /* 静态 TLS 偏移（位于模块只读/每线程 TP 页后 0x80 起，留出栈守卫槽 +0x28） */
      uint64_t off = (sym && sym->shndx ? sym->value : 0) + (uint64_t)r->addend;
      *where = 0x80ULL + off;
      break;
    }
    case R_AARCH64_IRELATIVE: {
      if (*irel_cnt >= *irel_cap) {
        size_t ncap = *irel_cap ? (*irel_cap) * 2 : 8;
        PendingIrel *grown = realloc(*irels, ncap * sizeof(PendingIrel));
        if (grown) {
          *irels = grown;
          *irel_cap = ncap;
        }
      }
      if (*irel_cnt < *irel_cap) {
        (*irels)[(*irel_cnt)++] = (PendingIrel){where, m->base + (uintptr_t)r->addend};
      }
      break;
    }
    default:
      fprintf(stderr, "[hapsim-elf] %s: unsupported AArch64 relocation type %u\n", m->name, type);
      break;
  }
}

static void apply_android_rela(OhosElfModule *m, const uint8_t *p, size_t size,
                               PendingIrel **irels, size_t *irel_cnt, size_t *irel_cap) {
  if (size < 4 || memcmp(p, "APS2", 4)) {
    fprintf(stderr, "[hapsim-elf] %s: invalid APS2 packed relocation table\n", m->name);
    return;
  }
  p += 4;
  uint64_t count = read_sleb128(&p);
  uint64_t offset = read_sleb128(&p);
  uint64_t info = 0;
  int64_t addend = 0;
  uint64_t done = 0;
  while (done < count) {
    uint64_t group = read_sleb128(&p);
    uint64_t flags = read_sleb128(&p);
    uint64_t group_delta = (flags & 2u) ? read_sleb128(&p) : 0;
    if (flags & 1u) info = read_sleb128(&p);
    if ((flags & 8u) && (flags & 4u)) addend += (int64_t)read_sleb128(&p);
    if (!(flags & 8u)) addend = 0;
    for (uint64_t i = 0; i < group; i++) {
      offset += (flags & 2u) ? group_delta : read_sleb128(&p);
      if (!(flags & 1u)) info = read_sleb128(&p);
      if ((flags & 8u) && !(flags & 4u)) addend += (int64_t)read_sleb128(&p);
      Elf64Rela r = {offset, info, addend};
      apply_one_rela(m, &r, irels, irel_cnt, irel_cap);
    }
    done += group;
  }
}

static void apply_relr(OhosElfModule *m, const uint64_t *r, size_t bytes) {
  uintptr_t where = 0;
  for (size_t i = 0; i < bytes / 8; i++) {
    uint64_t e = r[i];
    if (!(e & 1ULL)) {
      where = m->base + e;
      uint64_t *w = (uint64_t *)at_addr(m, where);
      *w = at_addr(m, *w + m->base);
      where += 8;
    } else {
      for (int j = 0; (e >>= 1); j++) {
        if (e & 1ULL) {
          uint64_t *w = (uint64_t *)at_addr(m, where + 8 * (uintptr_t)j);
          *w = at_addr(m, *w + m->base);
        }
      }
      where += 63 * 8;
    }
  }
}

/* --------------------------------------------------------------------------
 * 依赖路径搜索：映射表 -> 当前库同目录 -> extra_dir -> 全局搜索目录 -> 开源运行时包 libc++_shared.so 兜底
 * -------------------------------------------------------------------------- */
static int probe_dir_with_cangjie(const char *dir, const char *dep_name, char *out, size_t outsz) {
  if (!dir || !dir[0]) return 0;
  static const char *const subdirs[] = {"", "/ohos", "/runtime", NULL};
  for (int i = 0; subdirs[i]; i++) {
    int n = snprintf(out, outsz, "%s%s/%s", dir, subdirs[i], dep_name);
    if (n > 0 && (size_t)n < outsz && access(out, R_OK) == 0) return 1;
  }
  return 0;
}

static int locate_dependency_locked(const char *dep_name, const char *mod_dir,
                                    const char *extra_dir, char *out, size_t outsz) {
  for (int i = 0; i < g_lib_map_count; i++) {
    if (!strcmp(g_lib_maps[i].soname, dep_name) && access(g_lib_maps[i].host_path, R_OK) == 0) {
      strlcpy(out, g_lib_maps[i].host_path, outsz);
      return 1;
    }
  }
  if (probe_dir_with_cangjie(mod_dir, dep_name, out, outsz)) return 1;
  if (probe_dir_with_cangjie(extra_dir, dep_name, out, outsz)) return 1;
  for (int i = 0; i < g_search_dir_count; i++) {
    if (probe_dir_with_cangjie(g_search_dirs[i], dep_name, out, outsz)) return 1;
  }
  /* 开源自包含运行时包内 OHOS libc++_shared.so 兜底（HAPSIM_RUNTIME_DIR / work/runtime/<os>-arm64） */
  if (!strcmp(dep_name, "libc++_shared.so")) {
    const char *rt = getenv("HAPSIM_RUNTIME_DIR");
    const char *home = getenv("HOME");
#ifdef __APPLE__
    const char *plat = "darwin-arm64";
#else
    const char *plat = "linux-arm64";
#endif
    const char *sub_rel[] = {"ohos-libs/libc++_shared.so", "libc++_shared.so", NULL};
    char cand[1024];
    if (rt && rt[0]) {
      for (int j = 0; sub_rel[j]; j++) {
        int n = snprintf(cand, sizeof cand, "%s/%s", rt, sub_rel[j]);
        if (n > 0 && (size_t)n < sizeof cand && access(cand, R_OK) == 0) { strlcpy(out, cand, outsz); return 1; }
      }
    }
    const char *rel_roots[] = {"work/runtime", "../../work/runtime", NULL};
    for (int i = 0; rel_roots[i]; i++) {
      for (int j = 0; sub_rel[j]; j++) {
        int n = snprintf(cand, sizeof cand, "%s/%s/%s", rel_roots[i], plat, sub_rel[j]);
        if (n > 0 && (size_t)n < sizeof cand && access(cand, R_OK) == 0) { strlcpy(out, cand, outsz); return 1; }
      }
    }
    if (home && home[0]) {
      for (int j = 0; sub_rel[j]; j++) {
        int n = snprintf(cand, sizeof cand, "%s/.hapsim/runtime/%s/%s", home, plat, sub_rel[j]);
        if (n > 0 && (size_t)n < sizeof cand && access(cand, R_OK) == 0) { strlcpy(out, cand, outsz); return 1; }
      }
    }
  }
  return 0;
}

/* --------------------------------------------------------------------------
 * 内存与模块清理辅助
 * -------------------------------------------------------------------------- */
static void release_arena_range(uintptr_t base, size_t map_total) {
  mmap((void *)base, map_total, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
  if (g_arena_next == base + map_total) g_arena_next = base;
}

static void free_module_struct(OhosElfModule *m) {
  if (!m) return;
  for (int i = 0; i < m->missing_count; i++) free(m->missing_seen[i]);
  free(m->missing_seen);
  OhosTlsDesc *td = m->tls_descs;
  while (td) {
    OhosTlsDesc *nx = td->next;
    free(td);
    td = nx;
  }
  if (m->tls_key_ready) pthread_key_delete(m->tls_key);
  free(m->deps);
  free(m->phdr_copy);
  free(m->path);
  free(m->dir);
  free(m);
}

static int map_tp_page(OhosElfModule *m) {
  size_t page = host_page_size();
  if (mprotect((void *)m->tp, page, PROT_READ | PROT_WRITE)) return -1;
  memset((void *)m->tp, 0, page);
  /* TPIDR_EL0 + 0x28 (index 5) 写入栈溢出保护 canary */
  ((uint64_t *)m->tp)[5] = ohos_elf_stack_guard();
  return mprotect((void *)m->tp, page, PROT_READ);
}

static int make_anonymous_copy(uintptr_t from, size_t len) {
  void *copy = malloc(len);
  if (!copy) return -1;
  memcpy(copy, (void *)from, len);
  int failed = (mmap((void *)from, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED);
  if (!failed) memcpy((void *)from, copy, len);
  free(copy);
  return failed ? -1 : 0;
}

#ifdef __APPLE__
/* --------------------------------------------------------------------------
 * Apple Silicon 16KB 页 W^X 冲突页 Shadow-RX 代码镜像引擎
 * 当 4KB 对齐的 OLLVM 加固 ELF（如小红书 libtiny.so）含大量越界 R_AARCH64_RELATIVE
 * 无法搬移 RW 段时：保持冲突 16KB 页原址 RW（全部 .data/.got/.bss 100% 原址零偏移、
 * ldaxr/stlxr 原子写零异常），同时在模块末尾构建独立 RX 镜像页 + 静态重写外部 B/BL
 * 热路径 + 链式 SIGBUS/SIGSEGV 取指重定向兜底（覆盖跨页 fall-through 与间接 BR/BLR）。
 * -------------------------------------------------------------------------- */
typedef struct {
  _Atomic uintptr_t src_lo;
  _Atomic uintptr_t src_hi;
  _Atomic uintptr_t dst_rx;
} ShadowExecSlot;

#define MAX_SHADOW_EXECS 64
static ShadowExecSlot g_shadow_execs[MAX_SHADOW_EXECS];
static struct sigaction g_prev_sigbus;
static struct sigaction g_prev_sigsegv;
static pthread_once_t g_shadow_sig_once = PTHREAD_ONCE_INIT;

static void ohos_shadow_exec_sig_handler(int sig, siginfo_t *si, void *ucv) {
  if (si && ucv) {
    ucontext_t *uc = (ucontext_t *)ucv;
    uintptr_t pc = (uintptr_t)uc->uc_mcontext->__ss.__pc;
    if ((uintptr_t)si->si_addr == pc) {
      for (int i = 0; i < MAX_SHADOW_EXECS; i++) {
        uintptr_t lo = atomic_load_explicit(&g_shadow_execs[i].src_lo, memory_order_acquire);
        if (!lo) continue;
        uintptr_t hi = atomic_load_explicit(&g_shadow_execs[i].src_hi, memory_order_relaxed);
        if (pc >= lo && pc < hi) {
          uintptr_t dst = atomic_load_explicit(&g_shadow_execs[i].dst_rx, memory_order_relaxed);
          uc->uc_mcontext->__ss.__pc = (uint64_t)(dst + (pc - lo));
          return;
        }
      }
    }
  }
  const struct sigaction *prev = (sig == SIGBUS) ? &g_prev_sigbus : &g_prev_sigsegv;
  if ((prev->sa_flags & SA_SIGINFO) && prev->sa_sigaction &&
      prev->sa_sigaction != ohos_shadow_exec_sig_handler) {
    prev->sa_sigaction(sig, si, ucv);
    return;
  }
  if (!(prev->sa_flags & SA_SIGINFO) && prev->sa_handler &&
      prev->sa_handler != SIG_DFL && prev->sa_handler != SIG_IGN) {
    prev->sa_handler(sig);
    return;
  }
  signal(sig, SIG_DFL);
  raise(sig);
}

static void install_shadow_sig_handlers(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_sigaction = ohos_shadow_exec_sig_handler;
  sa.sa_flags = SA_SIGINFO;
  sigaction(SIGBUS, &sa, &g_prev_sigbus);
  sigaction(SIGSEGV, &sa, &g_prev_sigsegv);
}

static void register_shadow_exec(uintptr_t src_lo, uintptr_t src_hi, uintptr_t dst_rx) {
  pthread_once(&g_shadow_sig_once, install_shadow_sig_handlers);
  for (int i = 0; i < MAX_SHADOW_EXECS; i++) {
    uintptr_t zero = 0;
    if (atomic_compare_exchange_strong(&g_shadow_execs[i].src_lo, &zero, 1)) {
      atomic_store_explicit(&g_shadow_execs[i].src_hi, src_hi, memory_order_relaxed);
      atomic_store_explicit(&g_shadow_execs[i].dst_rx, dst_rx, memory_order_relaxed);
      atomic_store_explicit(&g_shadow_execs[i].src_lo, src_lo, memory_order_release);
      return;
    }
  }
}

static void unregister_shadow_exec(uintptr_t src_lo) {
  if (!src_lo) return;
  for (int i = 0; i < MAX_SHADOW_EXECS; i++) {
    if (atomic_load_explicit(&g_shadow_execs[i].src_lo, memory_order_acquire) == src_lo) {
      atomic_store_explicit(&g_shadow_execs[i].src_lo, 0, memory_order_release);
      return;
    }
  }
}

static int find_conflict_exec_page(const Elf64Phdr *ph, int phnum, size_t page,
                                   uint64_t *src_page_va, uint64_t *code_end_va) {
  for (int i = 0; i < phnum; i++) {
    if (ph[i].type != PT_LOAD || !(ph[i].flags & 1)) continue;
    uint64_t ex_end = ph[i].vaddr + ph[i].memsz;
    uint64_t last_pg = (ex_end - 1) & ~(uint64_t)(page - 1);
    uint64_t pg_end = last_pg + page;
    for (int j = 0; j < phnum; j++) {
      if (ph[j].type != PT_LOAD || !(ph[j].flags & 2)) continue;
      if (ph[j].vaddr < pg_end && ph[j].vaddr + ph[j].memsz > last_pg) {
        if (last_pg < ph[i].vaddr) return 0; /* 代码起始于同一页时暂不镜像 */
        *src_page_va = last_pg;
        *code_end_va = (ex_end + 3u) & ~(uint64_t)3u;
        if (*code_end_va > pg_end) *code_end_va = pg_end;
        return 1;
      }
    }
  }
  return 0;
}

static int build_shadow_exec_mirror(OhosElfModule *m, const uint8_t *file, size_t file_size,
                                    const Elf64Phdr *ph, int phnum,
                                    uint64_t src_page_va, uint64_t code_end_va,
                                    size_t shadow_at, size_t page) {
  size_t csz = (size_t)(code_end_va - src_page_va);
  uintptr_t src_base = m->base + src_page_va;
  uintptr_t dst_base = m->base + shadow_at;
  memcpy((void *)dst_base, (const void *)src_base, csz);

  uint32_t *tramp = (uint32_t *)(dst_base + ((csz + 3u) & ~3u));
  uint32_t *tramp_end = (uint32_t *)(dst_base + page);

  /* 1. 重定位镜像页内部的全部 PC 相对指令 */
  for (size_t off = 0; off + 4 <= csz; off += 4) {
    uint32_t *insn = (uint32_t *)(dst_base + off);
    uint32_t i = *insn;
    uintptr_t orig_pc = src_base + off;
    uintptr_t new_pc = dst_base + off;

    if ((i & 0x9f000000u) == 0x90000000u) { /* ADRP */
      int64_t imm = sign_ext(((i >> 29) & 3u) | ((uint64_t)((i >> 5) & 0x7ffffu) << 2), 21);
      uintptr_t tgt = (orig_pc & ~(uintptr_t)0xfffu) + (uintptr_t)(imm << 12);
      if (emit_adrp_insn(new_pc, tgt, i & 0x1fu, insn) != 0) return -1;
    } else if ((i & 0x7c000000u) == 0x14000000u) { /* B / BL */
      int64_t disp = sign_ext(i & 0x03ffffffu, 26) * 4;
      uintptr_t tgt = orig_pc + (uintptr_t)disp;
      if (tgt >= src_base && tgt < src_base + csz) continue;
      int64_t ndiff = (int64_t)tgt - (int64_t)new_pc;
      if ((ndiff & 3) || ndiff < -(1LL << 27) || ndiff >= (1LL << 27)) return -1;
      *insn = (i & 0xfc000000u) | ((uint32_t)(ndiff >> 2) & 0x03ffffffu);
    } else if ((i & 0xff000010u) == 0x54000000u || (i & 0x7e000000u) == 0x34000000u) { /* B.cond / CBZ / CBNZ */
      int64_t disp = sign_ext((i >> 5) & 0x7ffffu, 19) * 4;
      uintptr_t tgt = orig_pc + (uintptr_t)disp;
      if (tgt >= src_base && tgt < src_base + csz) continue;
      int64_t ndiff = (int64_t)tgt - (int64_t)new_pc;
      if (ndiff < -(1LL << 20) || ndiff >= (1LL << 20)) {
        if (tramp >= tramp_end) return -1;
        if (emit_b_insn((uintptr_t)tramp, tgt, tramp) != 0) return -1;
        ndiff = (int64_t)(uintptr_t)tramp - (int64_t)new_pc;
        tramp++;
      }
      *insn = (i & 0xff00001fu) | (((uint32_t)(ndiff >> 2) & 0x7ffffu) << 5);
    } else if ((i & 0x7e000000u) == 0x36000000u) { /* TBZ / TBNZ */
      int64_t disp = sign_ext((i >> 5) & 0x3fffu, 14) * 4;
      uintptr_t tgt = orig_pc + (uintptr_t)disp;
      if (tgt >= src_base && tgt < src_base + csz) continue;
      int64_t ndiff = (int64_t)tgt - (int64_t)new_pc;
      if (ndiff < -(1LL << 15) || ndiff >= (1LL << 15)) {
        if (tramp >= tramp_end) return -1;
        if (emit_b_insn((uintptr_t)tramp, tgt, tramp) != 0) return -1;
        ndiff = (int64_t)(uintptr_t)tramp - (int64_t)new_pc;
        tramp++;
      }
      *insn = (i & 0xfff8001fu) | (((uint32_t)(ndiff >> 2) & 0x3fffu) << 5);
    } else if ((i & 0x9f000000u) == 0x10000000u || (i & 0x3b000000u) == 0x18000000u) { /* ADR / LDR literal */
      int is_adr = ((i & 0x9f000000u) == 0x10000000u);
      int64_t disp = is_adr ? sign_ext(((i >> 29) & 3u) | ((uint64_t)((i >> 5) & 0x7ffffu) << 2), 21)
                            : sign_ext((i >> 5) & 0x7ffffu, 19) * 4;
      uintptr_t tgt = orig_pc + (uintptr_t)disp;
      if (tgt >= src_base && tgt < src_base + csz) continue;
      int64_t ndiff = (int64_t)tgt - (int64_t)new_pc;
      if (ndiff < -(1LL << 20) || ndiff >= (1LL << 20)) {
        if (emit_moved_oob_thunk(new_pc, i, tgt, &tramp, tramp_end) != 0) return -1;
      } else if (is_adr) {
        *insn = (i & 0x9f00001fu) | ((uint32_t)(ndiff & 3) << 29) | ((uint32_t)((ndiff >> 2) & 0x7ffffu) << 5);
      } else {
        *insn = (i & 0xff00001fu) | (((uint32_t)(ndiff >> 2) & 0x7ffffu) << 5);
      }
    }
  }

  /* 2. 静态重写全部外部代码页的直接 B / BL（如全部 .plt 调用）直达镜像页，热路径零异常 */
  uint64_t from = 0, to = 0;
  for (int idx = 0; next_code_range(file, file_size, ph, phnum, &idx, &from, &to);) {
    for (uint64_t va = (from + 3u) & ~(uint64_t)3u; va + 4 <= to; va += 4) {
      if (va >= src_page_va && va < code_end_va) continue;
      uint32_t *insn = (uint32_t *)(m->base + va);
      uint32_t i = *insn;
      if ((i & 0x7c000000u) != 0x14000000u) continue;
      int64_t disp = sign_ext(i & 0x03ffffffu, 26) * 4;
      uint64_t tgt_va = va + (uint64_t)disp;
      if (tgt_va >= src_page_va && tgt_va < code_end_va) {
        int64_t ndiff = (int64_t)(shadow_at + (tgt_va - src_page_va)) - (int64_t)va;
        if ((ndiff & 3) || ndiff < -(1LL << 27) || ndiff >= (1LL << 27)) return -1;
        *insn = (i & 0xfc000000u) | ((uint32_t)(ndiff >> 2) & 0x03ffffffu);
      }
    }
  }

  ohos_flush_icache((void *)dst_base, page);
  if (mprotect((void *)dst_base, page, PROT_READ | PROT_EXEC) != 0) return -1;

  m->shadow_src_lo = src_base;
  m->shadow_src_hi = src_base + csz;
  m->shadow_rx = dst_base;
  register_shadow_exec(m->shadow_src_lo, m->shadow_src_hi, m->shadow_rx);
  return 0;
}
#endif /* __APPLE__ */

static int has_obfuscated_relative_relocs(const uint8_t *file, size_t file_size,
                                          const Elf64Phdr *ph, int phnum,
                                          const Elf64Phdr *dyn_ph, uint64_t max_va) {
  if (!dyn_ph || dyn_ph->offset + dyn_ph->filesz > file_size) return 0;
  const uint64_t *d = (const uint64_t *)(file + dyn_ph->offset);
  size_t dcnt = (size_t)(dyn_ph->filesz / 16);
  uint64_t rela_va = 0, rela_sz = 0;
  for (size_t i = 0; i < dcnt && d[i * 2] != DT_NULL; i++) {
    if (d[i * 2] == DT_RELA) rela_va = d[i * 2 + 1];
    else if (d[i * 2] == DT_RELASZ) rela_sz = d[i * 2 + 1];
  }
  if (!rela_va || !rela_sz) return 0;
  const Elf64Rela *rr = (const Elf64Rela *)in_file_range(file, file_size, ph, phnum, rela_va, rela_va + rela_sz);
  if (!rr) return 0;
  size_t n = (size_t)(rela_sz / sizeof(Elf64Rela));
  int oob = 0;
  for (size_t i = 0; i < n; i++) {
    if ((uint32_t)rr[i].info == R_AARCH64_RELATIVE) {
      uint64_t a = (uint64_t)rr[i].addend;
      if (a >= max_va) {
        if (++oob >= 8) return 1;
      }
    }
  }
  return 0;
}

/* --------------------------------------------------------------------------
 * 核心加载实现：标准 ld.so 三阶段加载
 *   Phase 1 (map_tree_locked): 递归映射整棵 DT_NEEDED 树并全数挂入 g_modules
 *                              （支持父-子双向依赖如快手 KMP libkmp_export <-> libkmp_stdlib）
 *   Phase 2: 统一对全树重定位 -> 指令重写/Shadow-RX/mprotect(RX) -> IRELATIVE -> RELRO
 *   Phase 3: 按拓扑后序（子依赖先、父库后）执行 DT_INIT / DT_INIT_ARRAY（100% 支持嵌套 dlopen）
 * -------------------------------------------------------------------------- */
typedef struct {
  OhosElfModule *m;
  uint8_t *file;
  size_t file_size;
  const Elf64Phdr *ph;
  int phnum;
  const Elf64Phdr *relro_ph;
  uint64_t *dynamic;
  uint64_t rela, relasz, jmprel, pltsz, relr, relrsz, arela, arelasz;
  size_t page, total;
  size_t move_thunks_at, move_thunks_sz;
  size_t thunks_at;
  int svc_cnt, mrs_tp_cnt, mrs_ctr_cnt;
#ifdef __APPLE__
  uint64_t shadow_src_va, shadow_end_va;
  size_t shadow_rx_at;
  int need_shadow_rx;
#endif
  PendingIrel *irels;
  size_t irel_cnt, irel_cap;
} PendingLoad;

typedef struct {
  PendingLoad *items;
  int count;
  int cap;
} LoadBatch;

static int batch_contains(const LoadBatch *b, const OhosElfModule *m) {
  for (int i = 0; i < b->count; i++) {
    if (b->items[i].m == m) return 1;
  }
  return 0;
}

static void unlink_from_g_modules(OhosElfModule *target) {
  for (OhosElfModule **pp = &g_modules; *pp; pp = &(*pp)->next) {
    if (*pp == target) {
      *pp = target->next;
      return;
    }
  }
}

static void rollback_batch_locked(LoadBatch *b) {
  /* 先恢复对批次外既有模块的 refcount 增量 */
  for (int i = 0; i < b->count; i++) {
    OhosElfModule *m = b->items[i].m;
    for (int j = 0; j < m->dep_count; j++) {
      OhosElfModule *dep = m->deps[j];
      if (dep && !batch_contains(b, dep) && dep->refcount > 0) dep->refcount--;
    }
  }
  /* 再逆序卸载批次内全部新映射模块 */
  for (int i = b->count; i-- > 0;) {
    PendingLoad *pl = &b->items[i];
    OhosElfModule *m = pl->m;
    free(pl->irels);
    if (pl->file) munmap(pl->file, pl->file_size);
    unlink_from_g_modules(m);
    uintptr_t base = m->base;
    size_t map_total = m->map_total;
#ifdef __APPLE__
    unregister_shadow_exec(m->shadow_src_lo);
#endif
    free(m->deps);
    m->deps = NULL;
    m->dep_count = 0;
    free_module_struct(m);
    release_arena_range(base, map_total);
  }
  free(b->items);
  b->items = NULL;
  b->count = b->cap = 0;
}

static OhosElfModule *map_tree_locked(const char *path, const char *extra_dir,
                                      LoadBatch *batch, char *err, size_t errlen) {
  OhosElfModule *existing = loaded_by_file_locked(path);
  if (existing) {
    existing->refcount++;
    return existing;
  }

  const char *base_name = strrchr(path, '/');
  base_name = base_name ? base_name + 1 : path;

  int fd = open(path, O_RDONLY);
  if (fd < 0) {
    if (err && errlen) snprintf(err, errlen, "%s: open failed (%s)", path, strerror(errno));
    return NULL;
  }
  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size < 64) {
    close(fd);
    if (err && errlen) snprintf(err, errlen, "%s: invalid file size", base_name);
    return NULL;
  }
  uint8_t *file = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
  close(fd);
  if (file == MAP_FAILED) {
    if (err && errlen) snprintf(err, errlen, "%s: mmap file failed", base_name);
    return NULL;
  }
  if (memcmp(file, "\177ELF", 4) != 0 || file[4] != 2 || *(const uint16_t *)(file + 18) != EM_AARCH64) {
    munmap(file, (size_t)st.st_size);
    if (err && errlen) snprintf(err, errlen, "%s: not an AArch64 ELF64 binary", base_name);
    return NULL;
  }

  uint64_t phoff = *(const uint64_t *)(file + 32);
  int phnum = *(const uint16_t *)(file + 56);
  if (phoff + (uint64_t)phnum * sizeof(Elf64Phdr) > (uint64_t)st.st_size) {
    munmap(file, (size_t)st.st_size);
    if (err && errlen) snprintf(err, errlen, "%s: truncated program headers", base_name);
    return NULL;
  }
  const Elf64Phdr *ph = (const Elf64Phdr *)(file + phoff);

  uint64_t max_va = 0;
  const Elf64Phdr *dyn_ph = NULL;
  const Elf64Phdr *relro_ph = NULL;
  for (int i = 0; i < phnum; i++) {
    if (ph[i].type == PT_LOAD && ph[i].vaddr + ph[i].memsz > max_va) {
      max_va = ph[i].vaddr + ph[i].memsz;
    } else if (ph[i].type == PT_DYNAMIC) {
      dyn_ph = &ph[i];
    } else if (ph[i].type == PT_GNU_RELRO) {
      relro_ph = &ph[i];
    }
  }
  if (!max_va || !dyn_ph) {
    munmap(file, (size_t)st.st_size);
    if (err && errlen) snprintf(err, errlen, "%s: missing PT_LOAD or PT_DYNAMIC", base_name);
    return NULL;
  }

  size_t page = host_page_size();
  size_t span = (size_t)((max_va + page - 1) & ~(uint64_t)(page - 1));
  size_t total = span;

  uint64_t move_lo = 0, move_hi = 0, move_by = 0;
  int obf_rel = has_obfuscated_relative_relocs(file, (size_t)st.st_size, ph, phnum, dyn_ph, max_va);
#ifdef __APPLE__
  int move_plan = obf_rel ? 0 : plan_data_move(ph, phnum, page, span, &move_lo, &move_hi, &move_by);
  uint64_t shadow_src_va = 0, shadow_end_va = 0;
  int need_shadow_rx = (obf_rel && find_conflict_exec_page(ph, phnum, page, &shadow_src_va, &shadow_end_va));
#else
  int move_plan = (!obf_rel && page > 4096u) ? plan_data_move(ph, phnum, page, span, &move_lo, &move_hi, &move_by) : 0;
#endif
  if (move_plan && !g_move_shared_data) {
    munmap(file, (size_t)st.st_size);
    if (err && errlen) {
      snprintf(err, errlen,
               "%s: 4KB-aligned writable data at 0x%llx shares a 16KB page with code; enable move_shared_data",
               base_name, (unsigned long long)move_lo);
    }
    return NULL;
  }
  if (move_plan < 0) {
    munmap(file, (size_t)st.st_size);
    if (err && errlen) {
      snprintf(err, errlen, "%s: code segment follows conflicting writable data at 0x%llx",
               base_name, (unsigned long long)move_lo);
    }
    return NULL;
  }
  if (move_plan > 0) {
    total = (size_t)((move_hi + move_by + page - 1) & ~(uint64_t)(page - 1));
  }

  size_t move_thunks_at = total;
  size_t move_thunks_sz = 0;
  if (move_by) {
    int move_oob = count_oob_moved_refs(file, (size_t)st.st_size, ph, phnum, move_lo, move_hi, move_by);
    if (move_oob > 0) {
      move_thunks_sz = ((size_t)move_oob * 24u + page - 1) & ~(page - 1);
      total += move_thunks_sz;
    }
  }

  int svc_cnt = 0, mrs_tp_cnt = 0, mrs_ctr_cnt = 0;
  {
    uint64_t from = 0, to = 0;
    for (int i = 0; next_code_range(file, (size_t)st.st_size, ph, phnum, &i, &from, &to);) {
      const uint8_t *code = in_file_range(file, (size_t)st.st_size, ph, phnum, from, to);
      if (code) ohos_raw_count(code, (size_t)(to - from), &svc_cnt, &mrs_tp_cnt, &mrs_ctr_cnt);
    }
  }
  size_t thunks_at = total;
#ifdef __APPLE__
  size_t raw_thunks_est = (ohos_raw_thunks_size(svc_cnt, mrs_tp_cnt) + page - 1) & ~(page - 1);
  int need_raw_thunks = 0;
  if (svc_cnt > 0) {
    need_raw_thunks = 1;
  } else if (mrs_tp_cnt > 0 && ohos_raw_ready() && total + raw_thunks_est < (120u << 20)) {
    /* 启用每线程私有 TPIDR_EL0（彻底根治 mimalloc _mi_is_main_thread / Rust tokio 多线程共享 m->tp 竞态） */
    need_raw_thunks = 1;
  }
#else
  int need_raw_thunks = 0;
#endif
  if (need_raw_thunks) {
    if (!ohos_raw_ready()) {
      munmap(file, (size_t)st.st_size);
      if (err && errlen) snprintf(err, errlen, "%s: contains %d raw svc #0 but Darwin TLS slot unavailable", base_name, svc_cnt);
      return NULL;
    }
    size_t tsz = ohos_raw_thunks_size(svc_cnt, mrs_tp_cnt);
    total += (tsz + page - 1) & ~(page - 1);
  }
#ifdef __APPLE__
  size_t shadow_rx_at = total;
  if (need_shadow_rx) total += page;
#endif

  size_t map_total = total + page;
  uintptr_t base = g_arena_next;
  if (map_total > g_ohos_arena_hi - base) {
    munmap(file, (size_t)st.st_size);
    if (err && errlen) snprintf(err, errlen, "%s: out of ELF arena address space", base_name);
    return NULL;
  }
  g_arena_next = base + map_total;

  if (mprotect((void *)base, total, PROT_READ | PROT_WRITE) != 0) {
    munmap(file, (size_t)st.st_size);
    release_arena_range(base, map_total);
    if (err && errlen) snprintf(err, errlen, "%s: mprotect RW failed (%s)", base_name, strerror(errno));
    return NULL;
  }

  for (int i = 0; i < phnum; i++) {
    if (ph[i].type != PT_LOAD) continue;
    if (ph[i].filesz > 0) {
      if (ph[i].offset + ph[i].filesz > (uint64_t)st.st_size) {
        munmap(file, (size_t)st.st_size);
        release_arena_range(base, map_total);
        if (err && errlen) snprintf(err, errlen, "%s: truncated PT_LOAD segment %d", base_name, i);
        return NULL;
      }
      memcpy((void *)(base + ph[i].vaddr), file + ph[i].offset, (size_t)ph[i].filesz);
    }
  }

  OhosElfModule *m = calloc(1, sizeof *m);
  if (!m) {
    munmap(file, (size_t)st.st_size);
    release_arena_range(base, map_total);
    return NULL;
  }
  strlcpy(m->name, base_name, sizeof m->name);
  m->path = strdup(path);
  m->dir = (base_name > path) ? strndup(path, (size_t)(base_name - path - 1)) : strdup(".");
  m->file_dev = (uint64_t)st.st_dev;
  m->file_ino = (uint64_t)st.st_ino;
  m->base = base;
  m->size = total;
  m->map_total = map_total;
  m->refcount = 1;
  m->tp = base + total;
  m->raw_svc_mode = need_raw_thunks;
  m->raw_svc_count = svc_cnt;
  m->mrs_tpidr_count = mrs_tp_cnt;
  m->mrs_ctr_count = mrs_ctr_cnt;

  if (move_by) {
    m->moved_lo = base + move_lo;
    m->moved_hi = base + move_hi;
    m->moved_by = move_by;
    for (int i = 0; i < phnum; i++) {
      if (ph[i].type != PT_LOAD) continue;
      uint64_t s = ph[i].vaddr > move_lo ? ph[i].vaddr : move_lo;
      uint64_t e = ph[i].vaddr + ph[i].filesz < move_hi ? ph[i].vaddr + ph[i].filesz : move_hi;
      if (s < e) {
        memcpy((void *)(base + s + move_by), file + ph[i].offset + (s - ph[i].vaddr), (size_t)(e - s));
      }
    }
    uint64_t bad_at = 0;
    uint32_t *mt_cur = move_thunks_sz ? (uint32_t *)(base + move_thunks_at) : NULL;
    uint32_t *mt_end = move_thunks_sz ? (uint32_t *)(base + move_thunks_at + move_thunks_sz) : NULL;
    if (patch_moved_refs(m, file, (size_t)st.st_size, ph, phnum, &mt_cur, mt_end, &bad_at) < 0) {
      munmap(file, (size_t)st.st_size);
      free_module_struct(m);
      release_arena_range(base, map_total);
      if (err && errlen) snprintf(err, errlen, "%s: move_shared_data out of reach at 0x%llx", base_name, (unsigned long long)bad_at);
      return NULL;
    }
    if (move_eh_frame(m, file, (size_t)st.st_size, ph, phnum) < 0) {
      munmap(file, (size_t)st.st_size);
      free_module_struct(m);
      release_arena_range(base, map_total);
      if (err && errlen) snprintf(err, errlen, "%s: move_shared_data failed patching .eh_frame", base_name);
      return NULL;
    }
  }

  if (map_tp_page(m) != 0) {
    munmap(file, (size_t)st.st_size);
    free_module_struct(m);
    release_arena_range(base, map_total);
    if (err && errlen) snprintf(err, errlen, "%s: failed to map TP page", base_name);
    return NULL;
  }

  m->phdr_copy = malloc(sizeof(Elf64Phdr) * (size_t)phnum * 2);
  memcpy(m->phdr_copy, ph, sizeof(Elf64Phdr) * (size_t)phnum);
  m->phnum = phnum;
  if (move_by) {
    int n = phnum;
    for (int i = 0; i < phnum; i++) {
      Elf64Phdr *p = &m->phdr_copy[i];
      if (p->vaddr >= move_lo && p->vaddr < move_hi) {
        p->vaddr += move_by;
        p->paddr += move_by;
      } else if (p->type == PT_LOAD && p->vaddr < move_lo && p->vaddr + p->memsz > move_lo) {
        uint64_t head = move_lo - p->vaddr;
        Elf64Phdr tail = *p;
        tail.vaddr = tail.paddr = move_lo + move_by;
        tail.offset += head;
        tail.memsz -= head;
        tail.filesz = p->filesz > head ? p->filesz - head : 0;
        p->memsz = head;
        if (p->filesz > head) p->filesz = head;
        m->phdr_copy[n++] = tail;
      }
    }
    m->phnum = n;
  }

  uint64_t *d = (uint64_t *)at_addr(m, base + dyn_ph->vaddr);
  m->dynamic = d;
  uint64_t rela = 0, relasz = 0, jmprel = 0, pltsz = 0, relr = 0, relrsz = 0;
  uint64_t arela = 0, arelasz = 0, soname_off = 0;
  int has_soname = 0;
  for (const uint64_t *e = d; e[0] != DT_NULL; e += 2) {
    switch (e[0]) {
      case DT_STRTAB: m->strtab = (const char *)at_addr(m, base + e[1]); break;
      case DT_SYMTAB: m->symtab = (const Elf64Sym *)at_addr(m, base + e[1]); break;
      case DT_HASH: m->sysv_hash = (const uint32_t *)at_addr(m, base + e[1]); break;
      case DT_GNU_HASH: m->gnu_hash = (const uint32_t *)at_addr(m, base + e[1]); break;
      case DT_SONAME: soname_off = e[1]; has_soname = 1; break;
      case DT_RELA: rela = e[1]; break;
      case DT_RELASZ: relasz = e[1]; break;
      case DT_JMPREL: jmprel = e[1]; break;
      case DT_PLTRELSZ: pltsz = e[1]; break;
      case DT_RELR: case DT_ANDROID_RELR: relr = e[1]; break;
      case DT_RELRSZ: case DT_ANDROID_RELRSZ: relrsz = e[1]; break;
      case DT_ANDROID_RELA: arela = e[1]; break;
      case DT_ANDROID_RELASZ: arelasz = e[1]; break;
      case 16 /* DT_SYMBOLIC */:
        m->is_symbolic = 1;
        break;
      case 30 /* DT_FLAGS */:
        if (e[1] & 2u /* DF_SYMBOLIC */) m->is_symbolic = 1;
        break;
      case DT_FLAGS_1:
        m->is_global = (e[1] & 2u /* DF_1_GLOBAL */) != 0;
        if (e[1] & 8u /* DF_1_NODELETE */) m->nodelete = 1;
        break;
      case DT_INIT: m->init_va = e[1]; break;
      case DT_INIT_ARRAY: m->init_array_va = e[1]; break;
      case DT_INIT_ARRAYSZ: m->init_array_sz = (size_t)e[1]; break;
      case DT_FINI: m->fini_va = e[1]; break;
      case DT_FINI_ARRAY: m->fini_array_va = e[1]; break;
      case DT_FINI_ARRAYSZ: m->fini_array_sz = (size_t)e[1]; break;
    }
  }
  if (has_soname && m->strtab && m->strtab[soname_off]) {
    strlcpy(m->soname, m->strtab + soname_off, sizeof m->soname);
  }
  for (int i = 0; i < phnum; i++) {
    if (ph[i].type == PT_TLS) {
      m->tls_image = (const void *)at_addr(m, base + ph[i].vaddr);
      m->tls_filesz = (size_t)ph[i].filesz;
      m->tls_memsz = (size_t)ph[i].memsz;
    }
  }

  /* 立即挂入 g_modules 使树中所有子库/兄弟库均能相互发现导出符号（防环 + 双向依赖） */
  m->next = g_modules;
  g_modules = m;

  PendingLoad pl;
  memset(&pl, 0, sizeof pl);
  pl.m = m;
  pl.file = file;
  pl.file_size = (size_t)st.st_size;
  pl.ph = ph;
  pl.phnum = phnum;
  pl.relro_ph = relro_ph;
  pl.dynamic = d;
  pl.rela = rela;
  pl.relasz = relasz;
  pl.jmprel = jmprel;
  pl.pltsz = pltsz;
  pl.relr = relr;
  pl.relrsz = relrsz;
  pl.arela = arela;
  pl.arelasz = arelasz;
  pl.page = page;
  pl.total = total;
  pl.move_thunks_at = move_thunks_at;
  pl.move_thunks_sz = move_thunks_sz;
  pl.thunks_at = thunks_at;
  pl.svc_cnt = svc_cnt;
  pl.mrs_tp_cnt = mrs_tp_cnt;
  pl.mrs_ctr_cnt = mrs_ctr_cnt;
#ifdef __APPLE__
  pl.shadow_src_va = shadow_src_va;
  pl.shadow_end_va = shadow_end_va;
  pl.shadow_rx_at = shadow_rx_at;
  pl.need_shadow_rx = need_shadow_rx;
#endif

  /* 先递归映射全部 DT_NEEDED 子库，完成后再将本模块压入 batch（天然保证 batch 为拓扑后序！） */
  for (const uint64_t *e = d; e[0] != DT_NULL; e += 2) {
    if (e[0] != DT_NEEDED || !m->strtab) continue;
    const char *dep = m->strtab + e[1];
    if (!strcmp(dep, m->name) || (m->soname[0] && !strcmp(dep, m->soname))) continue;
    if (ohos_elf_is_system_lib(dep)) continue;
    OhosElfModule *dep_mod = needed_by_locked(dep);
    if (!dep_mod) {
      char dep_path[1200];
      if (!locate_dependency_locked(dep, m->dir, extra_dir, dep_path, sizeof dep_path)) {
        if (err && errlen) snprintf(err, errlen, "%s: missing DT_NEEDED dependency %s", base_name, dep);
        /* 把自身加入 batch 以便外层 rollback_batch_locked 统一释放 */
        goto push_and_fail;
      }
      dep_mod = map_tree_locked(dep_path, extra_dir, batch, err, errlen);
      if (!dep_mod) goto push_and_fail;
    } else {
      dep_mod->refcount++;
    }
    OhosElfModule **grown = realloc(m->deps, (size_t)(m->dep_count + 1) * sizeof(OhosElfModule *));
    if (grown) {
      m->deps = grown;
      m->deps[m->dep_count++] = dep_mod;
    }
  }

  if (batch->count >= batch->cap) {
    int ncap = batch->cap ? batch->cap * 2 : 16;
    PendingLoad *grown = realloc(batch->items, (size_t)ncap * sizeof *grown);
    if (!grown) {
      if (err && errlen) snprintf(err, errlen, "%s: OOM growing load batch", base_name);
      unlink_from_g_modules(m);
      munmap(file, (size_t)st.st_size);
      free_module_struct(m);
      release_arena_range(base, map_total);
      return NULL;
    }
    batch->items = grown;
    batch->cap = ncap;
  }
  batch->items[batch->count++] = pl;
  return m;

push_and_fail:
  if (batch->count >= batch->cap) {
    int ncap = batch->cap ? batch->cap * 2 : 16;
    PendingLoad *grown = realloc(batch->items, (size_t)ncap * sizeof *grown);
    if (grown) { batch->items = grown; batch->cap = ncap; }
  }
  if (batch->count < batch->cap) batch->items[batch->count++] = pl;
  else {
    unlink_from_g_modules(m);
    munmap(file, (size_t)st.st_size);
    free_module_struct(m);
    release_arena_range(base, map_total);
  }
  return NULL;
}

static OhosElfModule *load_locked(const char *path, const char *extra_dir, char *err, size_t errlen) {
  if (ohos_elf_init() != 0) {
    if (err && errlen) snprintf(err, errlen, "cannot reserve 8GB ELF arena");
    return NULL;
  }
  OhosElfModule *existing = loaded_by_file_locked(path);
  if (existing) {
    existing->refcount++;
    return existing;
  }

  /* Phase 1: 递归映射整棵 DT_NEEDED 树并全部挂入 g_modules */
  LoadBatch batch = {0};
  OhosElfModule *root = map_tree_locked(path, extra_dir, &batch, err, errlen);
  if (!root) {
    rollback_batch_locked(&batch);
    return NULL;
  }

  /* Phase 2a: 全树统一重定位（此时父库与全部子库/兄弟库彼此 100% 可见！） */
  for (int bi = 0; bi < batch.count; bi++) {
    PendingLoad *pl = &batch.items[bi];
    OhosElfModule *m = pl->m;
    uintptr_t base = m->base;
    build_import_scope_locked(m, root);
    if (pl->jmprel && pl->pltsz) {
      note_plt_calls(m, (const Elf64Rela *)at_addr(m, base + pl->jmprel), pl->pltsz / sizeof(Elf64Rela));
    }
    if (pl->relr && pl->relrsz) {
      apply_relr(m, (const uint64_t *)at_addr(m, base + pl->relr), (size_t)pl->relrsz);
    }
    if (pl->arela && pl->arelasz) {
      apply_android_rela(m, (const uint8_t *)at_addr(m, base + pl->arela), (size_t)pl->arelasz,
                         &pl->irels, &pl->irel_cnt, &pl->irel_cap);
    }
    if (pl->rela && pl->relasz) {
      const Elf64Rela *rr = (const Elf64Rela *)at_addr(m, base + pl->rela);
      for (size_t i = 0; i < pl->relasz / sizeof(Elf64Rela); i++) {
        apply_one_rela(m, &rr[i], &pl->irels, &pl->irel_cnt, &pl->irel_cap);
      }
    }
    if (pl->jmprel && pl->pltsz) {
      const Elf64Rela *jr = (const Elf64Rela *)at_addr(m, base + pl->jmprel);
      for (size_t i = 0; i < pl->pltsz / sizeof(Elf64Rela); i++) {
        apply_one_rela(m, &jr[i], &pl->irels, &pl->irel_cnt, &pl->irel_cap);
      }
    }
    free(m->scope);
    free(m->interpose_scope);
    free(m->called);
    m->scope = NULL;
    m->scope_count = 0;
    m->interpose_scope = NULL;
    m->interpose_count = 0;
    m->scope_count = 0;
    m->called = NULL;
    m->called_count = 0;
  }

  /* Phase 2b: 更新迁出后的 DT_DYNAMIC/SYMTAB、执行指令重写 / Shadow-RX 并标记代码段 RX */
  for (int bi = 0; bi < batch.count; bi++) {
    PendingLoad *pl = &batch.items[bi];
    OhosElfModule *m = pl->m;
    uintptr_t base = m->base;
    size_t page = pl->page;
    const Elf64Phdr *ph = pl->ph;
    int phnum = pl->phnum;

    if (m->moved_by) move_dynamic_and_syms(m, pl->dynamic);

#ifdef __APPLE__
    if (pl->mrs_ctr_cnt > 0) {
      uint64_t from = 0, to = 0;
      for (int i = 0; next_code_range(pl->file, pl->file_size, ph, phnum, &i, &from, &to);) {
        if (in_file_range(pl->file, pl->file_size, ph, phnum, from, to)) {
          ohos_raw_patch_ctr_el0((uint8_t *)(base + from), (size_t)(to - from));
        }
      }
    }
    patch_clear_cache_exports(m);
#endif

    if (pl->move_thunks_sz > 0) {
      ohos_flush_icache((void *)(base + pl->move_thunks_at), pl->move_thunks_sz);
      if (mprotect((void *)(base + pl->move_thunks_at), pl->move_thunks_sz, PROT_READ | PROT_EXEC) != 0) {
        if (err && errlen) snprintf(err, errlen, "%s: failed marking move_shared_data thunks RX", m->name);
        rollback_batch_locked(&batch);
        return NULL;
      }
    }

    size_t raw_thunks_bytes = 0;
    if (m->raw_svc_mode) {
      uint32_t *thunks = (uint32_t *)(base + pl->thunks_at);
      uint64_t from = 0, to = 0;
      int patch_err = 0;
      for (int i = 0; !patch_err && next_code_range(pl->file, pl->file_size, ph, phnum, &i, &from, &to);) {
        if (in_file_range(pl->file, pl->file_size, ph, phnum, from, to)) {
          patch_err = ohos_raw_patch_full((uint8_t *)(base + from), (size_t)(to - from), &thunks);
        }
      }
      raw_thunks_bytes = (ohos_raw_thunks_size(pl->svc_cnt, pl->mrs_tp_cnt) + page - 1) & ~(page - 1);
      if (patch_err) {
        if (err && errlen) snprintf(err, errlen, "%s: failed patching svc/tpidr thunks", m->name);
        rollback_batch_locked(&batch);
        return NULL;
      }
    }

    if (!m->raw_svc_mode) {
      for (int i = 0; i < phnum; i++) {
        if (ph[i].type == PT_LOAD && (ph[i].flags & 1)) {
          ohos_raw_patch_tp_simple(m, (uint8_t *)(base + ph[i].vaddr), (size_t)ph[i].filesz);
        }
      }
    }

#ifdef __APPLE__
    if (pl->need_shadow_rx) {
      if (build_shadow_exec_mirror(m, pl->file, pl->file_size, ph, phnum,
                                   pl->shadow_src_va, pl->shadow_end_va, pl->shadow_rx_at, page) != 0) {
        if (err && errlen) snprintf(err, errlen, "%s: failed building shadow RX conflict mirror", m->name);
        rollback_batch_locked(&batch);
        return NULL;
      }
      /* 若 raw_thunks 内有返回原冲突页的 B 指令，重定向到 shadow_rx 镜像页保持零异常热路径 */
      if (m->raw_svc_mode && raw_thunks_bytes > 0) {
        uint32_t *tp_ins = (uint32_t *)(base + pl->thunks_at);
        size_t nw = raw_thunks_bytes / 4;
        for (size_t wi = 0; wi < nw; wi++) {
          uint32_t ins = tp_ins[wi];
          if ((ins & 0xfc000000u) != 0x14000000u) continue;
          int64_t disp = sign_ext(ins & 0x03ffffffu, 26) * 4;
          uintptr_t cur_pc = (uintptr_t)&tp_ins[wi];
          uintptr_t tgt = cur_pc + (uintptr_t)disp;
          if (tgt >= m->shadow_src_lo && tgt < m->shadow_src_hi) {
            uintptr_t ntgt = m->shadow_rx + (tgt - m->shadow_src_lo);
            int64_t ndiff = (int64_t)ntgt - (int64_t)cur_pc;
            if (!(ndiff & 3) && ndiff >= -(1LL << 27) && ndiff < (1LL << 27)) {
              tp_ins[wi] = 0x14000000u | ((uint32_t)(ndiff >> 2) & 0x03ffffffu);
            }
          }
        }
      }
    }
#endif

    if (m->raw_svc_mode && raw_thunks_bytes > 0) {
      ohos_flush_icache((void *)(base + pl->thunks_at), raw_thunks_bytes);
      if (mprotect((void *)(base + pl->thunks_at), raw_thunks_bytes, PROT_READ | PROT_EXEC) != 0) {
        if (err && errlen) snprintf(err, errlen, "%s: failed marking svc/tpidr thunks RX", m->name);
        rollback_batch_locked(&batch);
        return NULL;
      }
    }

    for (int i = 0; i < phnum; i++) {
      if (ph[i].type != PT_LOAD || !(ph[i].flags & 1)) continue;
      uintptr_t from = (base + ph[i].vaddr) & ~(page - 1);
      uintptr_t to = (base + ph[i].vaddr + ph[i].memsz + page - 1) & ~(page - 1);
#ifdef __APPLE__
      if (m->shadow_rx && m->shadow_src_lo >= from && m->shadow_src_lo < to) {
        to = m->shadow_src_lo;
      }
      if (to <= from) continue;
#endif
      ohos_flush_icache((void *)from, to - from);
      int prot = PROT_READ | PROT_EXEC;
#ifndef __APPLE__
      for (int j = 0; j < phnum; j++) {
        if (ph[j].type != PT_LOAD || !(ph[j].flags & 2)) continue;
        uintptr_t ws = base + ph[j].vaddr, we = ws + ph[j].memsz;
        if (ws < to && we > from && !m->moved_by) prot |= PROT_WRITE;
      }
#endif
      if (mprotect((void *)from, to - from, prot) != 0) {
        if (make_anonymous_copy(from, to - from) != 0 ||
            mprotect((void *)from, to - from, prot) != 0) {
          if (err && errlen) snprintf(err, errlen, "%s: failed to mark RX", m->name);
          rollback_batch_locked(&batch);
          return NULL;
        }
      }
    }
  }

  /* Phase 2c: 全树代码页均已 RX，安全执行延迟 R_AARCH64_IRELATIVE 与应用 PT_GNU_RELRO 并释放文件映射 */
  for (int bi = 0; bi < batch.count; bi++) {
    PendingLoad *pl = &batch.items[bi];
    OhosElfModule *m = pl->m;
    uintptr_t base = m->base;
    size_t page = pl->page;
    for (size_t i = 0; i < pl->irel_cnt; i++) {
      uint64_t val = ((uint64_t (*)(void))pl->irels[i].resolver)();
      *pl->irels[i].where = val;
    }
    free(pl->irels);
    m->relocated = 1;
    pl->irels = NULL;

    if (pl->relro_ph && pl->relro_ph->memsz > 0) {
      uintptr_t r_start = at_addr(m, base + pl->relro_ph->vaddr);
      uintptr_t r_end = at_addr(m, base + pl->relro_ph->vaddr + pl->relro_ph->memsz - 1) + 1;
      uintptr_t p_lo = (r_start + page - 1) & ~(page - 1);
      uintptr_t p_hi = r_end & ~(page - 1);
      for (uintptr_t p = p_lo; p < p_hi; p += page) {
        int overlaps_exec = 0;
        for (int i = 0; i < pl->phnum; i++) {
          if (pl->ph[i].type != PT_LOAD || !(pl->ph[i].flags & 1)) continue;
          uintptr_t e_lo = (base + pl->ph[i].vaddr) & ~(page - 1);
          uintptr_t e_hi = (base + pl->ph[i].vaddr + pl->ph[i].memsz + page - 1) & ~(page - 1);
          if (p >= e_lo && p < e_hi) { overlaps_exec = 1; break; }
        }
        if (!overlaps_exec) mprotect((void *)p, page, PROT_READ);
      }
    }
    munmap(pl->file, pl->file_size);
    pl->file = NULL;
  }

  /* Phase 3: 复制拓扑后序列表并释放 batch，然后逐一执行 DT_INIT / DT_INIT_ARRAY（完全可重入） */
  int init_count = batch.count;
  OhosElfModule **init_list = malloc((size_t)init_count * sizeof *init_list);
  for (int i = 0; i < init_count; i++) init_list[i] = batch.items[i].m;
  free(batch.items);

  for (int i = 0; i < init_count; i++) {
    OhosElfModule *m = init_list[i];
    if (m->init_va) {
      ((void (*)(int, char **, char **))(m->base + m->init_va))(0, NULL, NULL);
    }
    if (m->init_array_va && m->init_array_sz) {
      void (**fns)(int, char **, char **) = (void (**)(int, char **, char **))at_addr(m, m->base + m->init_array_va);
      size_t n = m->init_array_sz / sizeof(void *);
      for (size_t k = 0; k < n; k++) {
        uintptr_t fn = (uintptr_t)fns[k];
        if (fn && fn != (uintptr_t)-1) fns[k](0, NULL, NULL);
      }
    }
  }
  free(init_list);

  return root;
}

OhosElfModule *ohos_elf_load_with_dir(const char *path, const char *extra_dir, char *err, size_t errlen) {
  if (!path || !path[0]) {
    if (err && errlen) snprintf(err, errlen, "empty path");
    return NULL;
  }
  pthread_mutex_lock(&g_load_lock);
  OhosElfModule *m = load_locked(path, extra_dir, err, errlen);
  pthread_mutex_unlock(&g_load_lock);
  return m;
}

OhosElfModule *ohos_elf_load(const char *path, char *err, size_t errlen) {
  return ohos_elf_load_with_dir(path, NULL, err, errlen);
}

int ohos_elf_close(OhosElfModule *mod) {
  if (!mod) return -1;
  pthread_mutex_lock(&g_load_lock);
  /* 确认仍在链表中 */
  OhosElfModule **pp = &g_modules;
  while (*pp && *pp != mod) pp = &(*pp)->next;
  if (!*pp) {
    pthread_mutex_unlock(&g_load_lock);
    return -1;
  }
  if (mod->nodelete) {
    if (mod->refcount > 1) mod->refcount--;
    pthread_mutex_unlock(&g_load_lock);
    return 0;
  }
  if (--mod->refcount > 0) {
    pthread_mutex_unlock(&g_load_lock);
    return 0;
  }
  *pp = mod->next;

  /* 逆序执行 DT_FINI_ARRAY 与 DT_FINI */
  if (mod->fini_array_va && mod->fini_array_sz) {
    void (**fns)(void) = (void (**)(void))at_addr(mod, mod->base + mod->fini_array_va);
    size_t n = mod->fini_array_sz / sizeof(void *);
    for (size_t i = n; i-- > 0;) {
      uintptr_t fn = (uintptr_t)fns[i];
      if (fn && fn != (uintptr_t)-1) fns[i]();
    }
  }
  if (mod->fini_va) {
    ((void (*)(void))(mod->base + mod->fini_va))();
  }

  OhosElfModule **deps = mod->deps;
  int dep_count = mod->dep_count;
  mod->deps = NULL;
  mod->dep_count = 0;

  uintptr_t base = mod->base;
  size_t map_total = mod->map_total;
  rtti_canon_purge_owner(mod);
#ifdef __APPLE__
  unregister_shadow_exec(mod->shadow_src_lo);
#endif
  free_module_struct(mod);
  release_arena_range(base, map_total);

  for (int i = 0; i < dep_count; i++) {
    ohos_elf_close(deps[i]);
  }
  free(deps);

  pthread_mutex_unlock(&g_load_lock);
  return 0;
}

/* --------------------------------------------------------------------------
 * POSIX 兼容 dlopen / dlsym / dlclose / dlerror 接口
 * -------------------------------------------------------------------------- */
static char g_all_libs_sentinel;
static char g_sys_lib_sentinel;
#define OHOS_RTLD_NOLOAD 0x0004
#define OHOS_RTLD_GLOBAL 0x0100
#define OHOS_RTLD_NODELETE 0x1000
#define DARWIN_RTLD_NODELETE 0x0080 /* musl 未使用 0x80，同时兼容 macOS 调用方 */
#define OHOS_RTLD_NEXT ((void *)-1L)

void *ohos_elf_dlopen(const char *name, int flags) {
  if (!name) return &g_all_libs_sentinel;
  const char *base = strrchr(name, '/');
  base = base ? base + 1 : name;

  pthread_mutex_lock(&g_load_lock);
  OhosElfModule *m = (base == name) ? loaded_by_name_locked(base) : loaded_by_file_locked(name);
  if (!m && base != name) m = loaded_by_name_locked(base);
  if (m) {
    m->refcount++;
    if (flags & OHOS_RTLD_GLOBAL) m->is_global = 1;
    if (flags & (OHOS_RTLD_NODELETE | DARWIN_RTLD_NODELETE)) m->nodelete = 1;
    pthread_mutex_unlock(&g_load_lock);
    return m;
  }

  if (!strcmp(base, "libvulkan.so") || !strncmp(base, "libvulkan.so.", 13)) {
    /* 宿主无原生 OHOS Vulkan 实现：显式 dlopen("libvulkan.so") 诚实返回 NULL 促使引擎回退 GLES，
     * 同时保留 DT_NEEDED 中 libvulkan.so 走 ohos_elf_is_system_lib 避免 libxwebcore.so 加载失败 */
    pthread_mutex_unlock(&g_load_lock);
    return dl_set_err("dlopen failed: library \"%s\" not available on host", name);
  }

  if (ohos_elf_is_system_lib(base)) {
    pthread_mutex_unlock(&g_load_lock);
    return &g_sys_lib_sentinel;
  }

  if (flags & OHOS_RTLD_NOLOAD) {
    pthread_mutex_unlock(&g_load_lock);
    return dl_set_err("dlopen failed: library \"%s\" not loaded (RTLD_NOLOAD)", name);
  }

  char resolved[1200];
  int found = 0;
  if (base != name && access(name, R_OK) == 0) {
    strlcpy(resolved, name, sizeof resolved);
    found = 1;
  } else {
    OhosElfModule *caller = ohos_elf_module_for_addr(__builtin_return_address(0));
    found = locate_dependency_locked(base, caller ? caller->dir : NULL, NULL, resolved, sizeof resolved);
  }

  if (!found) {
    pthread_mutex_unlock(&g_load_lock);
    return dl_set_err("dlopen failed: library \"%s\" not found", name);
  }

  char err[400] = "";
  m = load_locked(resolved, NULL, err, sizeof err);
  if (m) {
    if (flags & OHOS_RTLD_GLOBAL) m->is_global = 1;
    if (flags & (OHOS_RTLD_NODELETE | DARWIN_RTLD_NODELETE)) m->nodelete = 1;
  }
  pthread_mutex_unlock(&g_load_lock);
  if (!m) return dl_set_err("dlopen failed: %s", err);
  return m;
}

static int is_module_local_napi_entry(const char *symbol) {
  if (!symbol) return 0;
  if (!strcmp(symbol, "napi_onLoad")) return 1;
  if (!strncmp(symbol, "NAPI_", 5)) {
    size_t n = strlen(symbol);
    if (n > 16 && (!strcmp(symbol + n - 11, "_GetABCCode") || !strcmp(symbol + n - 10, "_GetJSCode"))) {
      return 1;
    }
  }
  return 0;
}

void *ohos_elf_dlsym(void *handle, const char *symbol) {
  if (!symbol || !symbol[0]) return dl_set_err("dlsym failed: empty symbol");
  const void *caller = __builtin_return_address(0);
  void *p = NULL;
  if (handle == OHOS_RTLD_NEXT) {
    p = ohos_elf_find_next(caller, symbol);
    if (!p) p = ohos_napi_ndk_lookup(symbol);
    if (!p) p = ohos_musl_lookup(symbol);
  } else if (handle == &g_sys_lib_sentinel) {
    p = ohos_napi_ndk_lookup(symbol);
    if (!p) p = ohos_musl_lookup(symbol);
    if (!p) p = ohos_elf_find_global(symbol);
  } else if (!handle || handle == &g_all_libs_sentinel) {
    p = ohos_elf_find_global(symbol);
    if (!p) p = ohos_napi_ndk_lookup(symbol);
    if (!p) p = ohos_musl_lookup(symbol);
  } else if (is_module_local_napi_entry(symbol)) {
    /* HarmonyOS 模块级懒注册入口（napi_onLoad / NAPI_*_Get{ABC,JS}Code）严禁穿透 DT_NEEDED，
     * 否则 libfeat_entry.so 等自身无 napi_onLoad 的库会误触发依赖库 libaff_feat_udr.so 的 napi_onLoad。 */
    p = ohos_elf_find_symbol((OhosElfModule *)handle, symbol);
  } else {
    p = ohos_elf_find_in_group((OhosElfModule *)handle, symbol);
    if (!p) p = ohos_napi_ndk_lookup(symbol);
    if (!p) p = ohos_musl_lookup(symbol);
  }
  return p ? p : dl_set_err("undefined symbol: %s", symbol);
}

void *ohos_elf_dlopen_impl(const char *file, int mode, const char *ns, const void *caller, const void *ext) {
  (void)ns;
  (void)caller;
  (void)ext;
  return ohos_elf_dlopen(file, mode);
}

void *ohos_elf_dlsym_impl(void *handle, const char *symbol, const void *caller) {
  (void)caller;
  return ohos_elf_dlsym(handle, symbol);
}

int ohos_elf_dlclose(void *handle) {
  if (!handle || handle == &g_all_libs_sentinel || handle == &g_sys_lib_sentinel) return 0;
  /* 与真实 OpenHarmony musl (ld-musl-aarch64.so.1) 对齐：dlclose 仅递减引用计数(下限1)、
   * 绝不 munmap 已加载 ELF（同时严格遵守 RTLD_NODELETE / DF_1_NODELETE），彻底杜绝商业 App
   * dlopen -> dlsym -> dlclose 后继续调用函数指针触发 SIGBUS Translation fault！ */
  OhosElfModule *mod = (OhosElfModule *)handle;
  pthread_mutex_lock(&g_load_lock);
  for (OhosElfModule *m = g_modules; m; m = m->next) {
    if (m == mod) {
      if (mod->refcount > 1) mod->refcount--;
      pthread_mutex_unlock(&g_load_lock);
      return 0;
    }
  }
  pthread_mutex_unlock(&g_load_lock);
  return -1;
}

const char *ohos_elf_dlerror(void) {
  if (!g_dl_has_err) return NULL;
  g_dl_has_err = 0;
  return g_dl_err;
}

/* --------------------------------------------------------------------------
 * 动态 TLS (R_AARCH64_TLSDESC) —— 每线程独立 TLS 块，完全保存通用与 SIMD 寄存器
 * -------------------------------------------------------------------------- */
void *ohos_tls_descriptor_alloc(OhosElfModule *m, uint64_t offset) {
  OhosTlsDesc *d = calloc(1, sizeof *d);
  d->module = m;
  d->offset = offset;
  d->next = m->tls_descs;
  m->tls_descs = d;
  return d;
}

static char *tls_block_for_thread(OhosElfModule *m) {
  int saved_errno = errno;
  if (!__atomic_load_n(&m->tls_key_ready, __ATOMIC_ACQUIRE)) {
    pthread_mutex_lock(&g_load_lock);
    if (!__atomic_load_n(&m->tls_key_ready, __ATOMIC_RELAXED)) {
      pthread_key_create(&m->tls_key, free);
      __atomic_store_n(&m->tls_key_ready, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_load_lock);
  }
  char *b = (char *)pthread_getspecific(m->tls_key);
  if (!b) {
    size_t sz = m->tls_memsz ? m->tls_memsz : 16;
    b = (char *)calloc(1, sz);
    if (m->tls_filesz && m->tls_image) memcpy(b, m->tls_image, m->tls_filesz);
    pthread_setspecific(m->tls_key, b);
  }
  errno = saved_errno;
  return b;
}

__attribute__((visibility("hidden"), used)) int64_t ohos_tlsdesc_resolve_c(OhosTlsDesc *d) {
  uintptr_t block = (uintptr_t)tls_block_for_thread(d->module) + d->offset;
  uintptr_t tp = d->module->raw_svc_mode ? ohos_raw_thread_pointer() : d->module->tp;
  return (int64_t)(block - tp);
}

#define OHOS_TLS_Q(op)                                                                                  \
  "  " op " q0, q1, [sp, #0]\n  " op " q2, q3, [sp, #32]\n  " op " q4, q5, [sp, #64]\n  " op            \
  " q6, q7, [sp, #96]\n"                                                                                \
  "  " op " q8, q9, [sp, #128]\n  " op " q10, q11, [sp, #160]\n  " op " q12, q13, [sp, #192]\n  " op    \
  " q14, q15, [sp, #224]\n"                                                                             \
  "  " op " q16, q17, [sp, #256]\n  " op " q18, q19, [sp, #288]\n  " op " q20, q21, [sp, #320]\n  " op  \
  " q22, q23, [sp, #352]\n"                                                                             \
  "  " op " q24, q25, [sp, #384]\n  " op " q26, q27, [sp, #416]\n  " op " q28, q29, [sp, #448]\n  " op  \
  " q30, q31, [sp, #480]\n"

__asm__(
    ".text\n"
    ".globl " OHOS_ASM_SYM(ohos_tlsdesc_resolver) "\n"
    OHOS_ASM_FUNC(ohos_tlsdesc_resolver)
    ".p2align 2\n"
    OHOS_ASM_SYM(ohos_tlsdesc_resolver) ":\n"
    "  stp x29, x30, [sp, #-16]!\n"
    "  mov x29, sp\n"
    "  stp x1, x2, [sp, #-16]!\n"
    "  stp x3, x4, [sp, #-16]!\n"
    "  stp x5, x6, [sp, #-16]!\n"
    "  stp x7, x8, [sp, #-16]!\n"
    "  stp x9, x10, [sp, #-16]!\n"
    "  stp x11, x12, [sp, #-16]!\n"
    "  stp x13, x14, [sp, #-16]!\n"
    "  stp x15, x16, [sp, #-16]!\n"
    "  stp x17, x18, [sp, #-16]!\n"
    "  mrs x9, nzcv\n"
    "  str x9, [sp, #-16]!\n"
    "  sub sp, sp, #512\n"
    OHOS_TLS_Q("stp")
    "  ldr x0, [x0, #8]\n"
    "  bl " OHOS_ASM_SYM(ohos_tlsdesc_resolve_c) "\n"
    OHOS_TLS_Q("ldp")
    "  add sp, sp, #512\n"
    "  ldr x9, [sp], #16\n"
    "  msr nzcv, x9\n"
    "  ldp x17, x18, [sp], #16\n"
    "  ldp x15, x16, [sp], #16\n"
    "  ldp x13, x14, [sp], #16\n"
    "  ldp x11, x12, [sp], #16\n"
    "  ldp x9, x10, [sp], #16\n"
    "  ldp x7, x8, [sp], #16\n"
    "  ldp x5, x6, [sp], #16\n"
    "  ldp x3, x4, [sp], #16\n"
    "  ldp x1, x2, [sp], #16\n"
    "  ldp x29, x30, [sp], #16\n"
    "  ret\n");
