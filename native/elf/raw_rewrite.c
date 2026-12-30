#include "ohos_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
/* --------------------------------------------------------------------------
 * 每线程私有 TLS 块与独立 Syscall 栈（macOS ARM64 下用于含裸 svc #0 的 OHOS .so）
 * -------------------------------------------------------------------------- */
typedef struct {
  uint64_t below[16]; /* 负偏移槽 */
  uint64_t slot[32];  /* tp 指向此处: slot[5] = +0x28 stack_guard */
  uint64_t x[16];     /* +256: x0..x15 */
  uint64_t x19, x30, nzcv, sp, stack, back; /* +384..+424 */
  uint64_t in_call, pad;                    /* +432 */
  __uint128_t q[32];                        /* +448 */
} RawThreadBlock;

#define RAW_TP_OFFSET 128
_Static_assert(offsetof(RawThreadBlock, slot) == RAW_TP_OFFSET &&
                   offsetof(RawThreadBlock, x) - RAW_TP_OFFSET == 256 &&
                   offsetof(RawThreadBlock, x19) - RAW_TP_OFFSET == 384 &&
                   offsetof(RawThreadBlock, stack) - RAW_TP_OFFSET == 416 &&
                   offsetof(RawThreadBlock, back) - RAW_TP_OFFSET == 424 &&
                   offsetof(RawThreadBlock, in_call) - RAW_TP_OFFSET == 432 &&
                   offsetof(RawThreadBlock, q) - RAW_TP_OFFSET == 448,
               "RawThreadBlock assembly offsets mismatch");

enum { RAW_GUARD_SZ = 16384, RAW_STACK_SZ = 128 * 1024 };

static pthread_key_t g_raw_key;
static pthread_once_t g_raw_once = PTHREAD_ONCE_INIT;
static int g_raw_usable = 0;
static unsigned g_tp_slot = 0;

static inline uintptr_t darwin_host_tp(void) {
  uintptr_t t;
  __asm__("mrs %0, tpidrro_el0" : "=r"(t));
  return t & ~(uintptr_t)7;
}

static void raw_block_free(void *tp) {
  if (!tp) return;
  char *base = (char *)tp - RAW_TP_OFFSET + sizeof(RawThreadBlock) - RAW_STACK_SZ - RAW_GUARD_SZ;
  munmap(base, RAW_STACK_SZ + RAW_GUARD_SZ);
}

static void raw_init_once(void) {
  if (pthread_key_create(&g_raw_key, raw_block_free) != 0) return;
  static char probe;
  if (g_raw_key >= 4096 || pthread_setspecific(g_raw_key, &probe) != 0) return;
  g_tp_slot = (unsigned)g_raw_key;
  g_raw_usable = (((void **)darwin_host_tp())[g_raw_key] == &probe);
  pthread_setspecific(g_raw_key, NULL);
}

int ohos_raw_ready(void) {
  pthread_once(&g_raw_once, raw_init_once);
  return g_raw_usable;
}

__attribute__((visibility("hidden"), used)) uintptr_t ohos_raw_thread_pointer(void) {
  void *tp = pthread_getspecific(g_raw_key);
  if (tp) return (uintptr_t)tp;
  int saved = errno;
  char *p = (char *)mmap(NULL, RAW_GUARD_SZ + RAW_STACK_SZ, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANON, -1, 0);
  if (p == MAP_FAILED) abort();
  mprotect(p, RAW_GUARD_SZ, PROT_NONE);
  RawThreadBlock *b = (RawThreadBlock *)(p + RAW_GUARD_SZ + RAW_STACK_SZ - sizeof(RawThreadBlock));
  tp = b->slot;
  if (pthread_setspecific(g_raw_key, tp) != 0) abort();
  b->slot[5] = ohos_elf_stack_guard();
  b->stack = (uint64_t)(uintptr_t)b & ~15ULL;
  errno = saved;
  return (uintptr_t)tp;
}

#define RAW_SAVE_Q(op, base)                                                                            \
  "  " op " q0, q1, [" base ", #0]\n  " op " q2, q3, [" base ", #32]\n  " op " q4, q5, [" base          \
  ", #64]\n  " op " q6, q7, [" base ", #96]\n"                                                          \
  "  " op " q8, q9, [" base ", #128]\n  " op " q10, q11, [" base ", #160]\n  " op " q12, q13, [" base   \
  ", #192]\n  " op " q14, q15, [" base ", #224]\n"                                                      \
  "  " op " q16, q17, [" base ", #256]\n  " op " q18, q19, [" base ", #288]\n  " op " q20, q21, [" base \
  ", #320]\n  " op " q22, q23, [" base ", #352]\n"                                                      \
  "  " op " q24, q25, [" base ", #384]\n  " op " q26, q27, [" base ", #416]\n  " op " q28, q29, [" base \
  ", #448]\n  " op " q30, q31, [" base ", #480]\n"

__attribute__((visibility("hidden"), used, aligned(16))) static uint8_t g_raw_boot_stack[16384];

extern void ohos_raw_first_use_nosp(void);
__asm__(
    ".text\n"
    ".globl _ohos_raw_first_use_nosp\n"
    ".p2align 2\n"
    "_ohos_raw_first_use_nosp:\n"
    "  mov x17, sp\n"
    "  tbnz x17, #0, Lraw_use_boot\n"
    "  tbnz x17, #1, Lraw_use_boot\n"
    "  tbnz x17, #2, Lraw_use_boot\n"
    "  tbnz x17, #3, Lraw_use_boot\n"
    "  lsr x17, x17, #20\n"
    "  cbz x17, Lraw_use_boot\n"
    "  mov x17, sp\n"
    "  sub sp, sp, #272\n"
    "  str x17, [sp]\n"
    "  b Lraw_save_and_init\n"
    "Lraw_use_boot:\n"
    "  adrp x17, _g_raw_boot_stack@PAGE\n"
    "  add x17, x17, _g_raw_boot_stack@PAGEOFF\n"
    "  add x17, x17, #4, lsl #12\n"
    "  sub x17, x17, #16\n"
    "  str x0, [x17, #8]\n"
    "  mov x0, sp\n"
    "  str x0, [x17, #0]\n"
    "  ldr x0, [x17, #8]\n"
    "  mov sp, x17\n"
    "Lraw_save_and_init:\n"
    "  stp x29, x30, [sp, #-176]!\n"
    "  mov x29, sp\n"
    "  stp x0, x1, [sp, #16]\n"
    "  stp x2, x3, [sp, #32]\n"
    "  stp x4, x5, [sp, #48]\n"
    "  stp x6, x7, [sp, #64]\n"
    "  stp x8, x9, [sp, #80]\n"
    "  stp x10, x11, [sp, #96]\n"
    "  stp x12, x13, [sp, #112]\n"
    "  stp x14, x15, [sp, #128]\n"
    "  mrs x9, nzcv\n"
    "  stp x16, x9, [sp, #144]\n"
    "  sub sp, sp, #512\n"
    RAW_SAVE_Q("stp", "sp")
    "  bl _ohos_raw_thread_pointer\n"
    RAW_SAVE_Q("ldp", "sp")
    "  add sp, sp, #512\n"
    "  ldp x16, x9, [sp, #144]\n"
    "  msr nzcv, x9\n"
    "  ldp x14, x15, [sp, #128]\n"
    "  ldp x12, x13, [sp, #112]\n"
    "  ldp x10, x11, [sp, #96]\n"
    "  ldp x8, x9, [sp, #80]\n"
    "  ldp x6, x7, [sp, #64]\n"
    "  ldp x4, x5, [sp, #48]\n"
    "  ldp x2, x3, [sp, #32]\n"
    "  ldp x0, x1, [sp, #16]\n"
    "  ldp x29, x30, [sp], #176\n"
    "  ldr x17, [sp]\n"
    "  mov sp, x17\n"
    "  br x16\n");

extern void ohos_raw_first_use(void);
__asm__(
    ".text\n"
    ".globl _ohos_raw_first_use\n"
    ".p2align 2\n"
    "_ohos_raw_first_use:\n"
    "  stp x29, x30, [sp, #-176]!\n"
    "  mov x29, sp\n"
    "  stp x0, x1, [sp, #16]\n"
    "  stp x2, x3, [sp, #32]\n"
    "  stp x4, x5, [sp, #48]\n"
    "  stp x6, x7, [sp, #64]\n"
    "  stp x8, x9, [sp, #80]\n"
    "  stp x10, x11, [sp, #96]\n"
    "  stp x12, x13, [sp, #112]\n"
    "  stp x14, x15, [sp, #128]\n"
    "  mrs x9, nzcv\n"
    "  stp x16, x17, [sp, #144]\n"
    "  str x9, [sp, #160]\n"
    "  sub sp, sp, #512\n"
    RAW_SAVE_Q("stp", "sp")
    "  bl _ohos_raw_thread_pointer\n"
    RAW_SAVE_Q("ldp", "sp")
    "  add sp, sp, #512\n"
    "  ldr x9, [sp, #160]\n"
    "  msr nzcv, x9\n"
    "  ldp x16, x17, [sp, #144]\n"
    "  ldp x14, x15, [sp, #128]\n"
    "  ldp x12, x13, [sp, #112]\n"
    "  ldp x10, x11, [sp, #96]\n"
    "  ldp x8, x9, [sp, #80]\n"
    "  ldp x6, x7, [sp, #64]\n"
    "  ldp x4, x5, [sp, #48]\n"
    "  ldp x2, x3, [sp, #32]\n"
    "  ldp x0, x1, [sp, #16]\n"
    "  ldp x29, x30, [sp], #176\n"
    "  ret\n");

extern void ohos_raw_enter(void);
__asm__(
    ".text\n"
    ".p2align 2\n"
    "_ohos_raw_enter:\n"
    "  stp x0, x1, [x16, #256]\n"
    "  stp x2, x3, [x16, #272]\n"
    "  stp x4, x5, [x16, #288]\n"
    "  stp x6, x7, [x16, #304]\n"
    "  stp x8, x9, [x16, #320]\n"
    "  stp x10, x11, [x16, #336]\n"
    "  stp x12, x13, [x16, #352]\n"
    "  stp x14, x15, [x16, #368]\n"
    "  stp x19, x30, [x16, #384]\n"
    "  mrs x17, nzcv\n"
    "  mov x0, sp\n"
    "  stp x17, x0, [x16, #400]\n"
    "  add x17, x16, #448\n"
    RAW_SAVE_Q("stp", "x17")
    "  mov x19, x16\n"
    "  ldr x0, [x16, #416]\n"
    "  mov sp, x0\n"
    "  mov x0, x16\n"
    "  bl _ohos_raw_syscall_trampoline\n"
    "  mov x16, x19\n"
    "  add x17, x16, #448\n"
    RAW_SAVE_Q("ldp", "x17")
    "  ldp x17, x0, [x16, #400]\n"
    "  msr nzcv, x17\n"
    "  mov sp, x0\n"
    "  ldp x19, x30, [x16, #384]\n"
    "  ldp x14, x15, [x16, #368]\n"
    "  ldp x12, x13, [x16, #352]\n"
    "  ldp x10, x11, [x16, #336]\n"
    "  ldp x8, x9, [x16, #320]\n"
    "  ldp x6, x7, [x16, #304]\n"
    "  ldp x4, x5, [x16, #288]\n"
    "  ldp x2, x3, [x16, #272]\n"
    "  ldp x0, x1, [x16, #256]\n"
    "  ldr x17, [x16, #424]\n"
    "  br x17\n");

__attribute__((visibility("hidden"), used)) void ohos_raw_syscall_trampoline(uint64_t *tp) {
  uint64_t *x = tp + 256 / 8;
  int linux_saved = *ohos_errno_location();
  int host_saved = errno;
  tp[432 / 8] = 1;
  x[0] = (uint64_t)ohos_linux_syscall((long)x[8], (long)x[0], (long)x[1], (long)x[2],
                                      (long)x[3], (long)x[4], (long)x[5]);
  tp[432 / 8] = 0;
  ohos_errno_restore(host_saved, linux_saved);
}

/* --------------------------------------------------------------------------
 * 指令扫描与重写引擎（跨平台共用扫描与 simple TP 重写；macOS 额外提供 svc/ctr 重写）
 * -------------------------------------------------------------------------- */
#else
int ohos_raw_ready(void) { return 0; }
uintptr_t ohos_raw_thread_pointer(void) { return 0; }
#endif /* __APPLE__ */

enum { RAW_SVC_THUNK_WORDS = 20, RAW_TP_THUNK_WORDS = 12 };

static inline int is_svc0(uint32_t i) { return i == 0xd4000001u; }
static inline int is_mrs_tpidr(uint32_t i) { return (i & 0xffffffe0u) == 0xd53bd040u; }
static inline int is_mrs_ctr(uint32_t i) { return (i & 0xffffffe0u) == 0xd53b0020u; }

void ohos_raw_count(const uint8_t *code, size_t size, int *calls, int *reads, int *ctrs) {
  const uint32_t *c = (const uint32_t *)code;
  size_t n = size / 4;
  for (size_t i = 0; i < n; i++) {
    if (is_svc0(c[i])) (*calls)++;
    else if (is_mrs_tpidr(c[i])) (*reads)++;
    else if (is_mrs_ctr(c[i])) (*ctrs)++;
  }
}

void ohos_raw_patch_ctr_el0(uint8_t *code, size_t size) {
  /* mrs xN, ctr_el0 -> mov xN, #0x0004000400040004 (64B I/D cache line, 无 IDC/DIC) */
  uint32_t *c = (uint32_t *)code;
  size_t n = size / 4;
  for (size_t i = 0; i < n; i++) {
    if (is_mrs_ctr(c[i])) c[i] = 0xb20e83e0u | (c[i] & 0x1fu);
  }
}

void ohos_raw_patch_tp_simple(OhosElfModule *m, uint8_t *code, size_t size) {
  /* mrs xN, tpidr_el0 -> adrp xN, module->tp */
  uint32_t *c = (uint32_t *)code;
  size_t n = size / 4;
  for (size_t i = 0; i < n; i++) {
    if (!is_mrs_tpidr(c[i])) continue;
    int64_t pages = (int64_t)(m->tp >> 12) - (int64_t)((uintptr_t)&c[i] >> 12);
    c[i] = 0x90000000u | ((uint32_t)(pages & 3) << 29) |
           ((uint32_t)((pages >> 2) & 0x7ffff) << 5) | (c[i] & 0x1fu);
  }
}

size_t ohos_raw_thunks_size(int calls, int reads) {
  return ((size_t)calls * RAW_SVC_THUNK_WORDS + (size_t)reads * RAW_TP_THUNK_WORDS) * 4;
}

#ifdef __APPLE__
static inline uint32_t emit_b(const uint32_t *from, const uint32_t *to) {
  return 0x14000000u | ((uint32_t)(to - from) & 0x03ffffffu);
}

static inline uint32_t emit_ldr_lit(int reg, int dist_words) {
  return 0x58000000u | (((uint32_t)dist_words & 0x7ffffu) << 5) | (uint32_t)reg;
}

static inline uint32_t emit_cbz(int reg, int dist_words) {
  return 0xb4000000u | (((uint32_t)dist_words & 0x7ffffu) << 5) | (uint32_t)reg;
}

static inline uint32_t emit_adr(int reg, int64_t byte_off) {
  uint32_t imm = (uint32_t)byte_off;
  return 0x10000000u | ((imm & 3u) << 29) | (((imm >> 2) & 0x7ffffu) << 5) | (uint32_t)reg;
}

static uint32_t *emit_load_block(uint32_t *t, int reg) {
  *t++ = 0xd53bd060u | (uint32_t)reg;                              /* mrs xN, tpidrro_el0 */
  *t++ = 0x927df000u | ((uint32_t)reg << 5) | (uint32_t)reg;       /* and xN, xN, #~7 */
  *t++ = 0xf9400000u | (g_tp_slot << 10) | ((uint32_t)reg << 5) | (uint32_t)reg; /* ldr xN, [xN, #slot*8] */
  return t;
}

static uint32_t *emit_slow_init(uint32_t *t, const uint32_t *retry, const uint32_t *lit) {
  *t++ = 0xf81f0ffeu; /* str x30, [sp, #-16]! */
  *t = emit_ldr_lit(30, (int)(lit - t));
  t++;
  *t++ = 0xd63f03c0u; /* blr x30 */
  *t++ = 0xf84107feu; /* ldr x30, [sp], #16 */
  *t = emit_b(t, retry);
  t++;
  return t;
}

int ohos_raw_patch_full(uint8_t *code, size_t size, uint32_t **thunks) {
  uint32_t *c = (uint32_t *)code;
  size_t n = size / 4;
  for (size_t i = 0; i < n; i++) {
    int svc = is_svc0(c[i]);
    if (!svc && !is_mrs_tpidr(c[i])) continue;
    if (!svc && ((c[i] & 0x1fu) == 31u)) {
      c[i] = 0xd503201fu; /* mrs xzr, tpidr_el0 -> nop */
      continue;
    }
    uint32_t *t = *thunks;
    uint32_t *end = t + (svc ? RAW_SVC_THUNK_WORDS : RAW_TP_THUNK_WORDS);
    uint32_t *next = &c[i + 1];
    if ((end - &c[i]) >= (1 << 25) || (&c[i] - t) >= (1 << 25)) return -1;

    uint64_t first_addr = (uint64_t)(uintptr_t)&ohos_raw_first_use;
    if (!svc) {
      int reg = (int)(c[i] & 0x1fu);
      uint32_t *retry = t;
      t = emit_load_block(t, reg);
      *t++ = emit_cbz(reg, 2);
      *t = emit_b(t, next);
      t++;
      t = emit_slow_init(t, retry, end - 2);
      memcpy(end - 2, &first_addr, 8);
    } else {
      /* 零 SP 触碰 svc #0 跳板：完全不压 guest sp、不破坏 [sp, #-0x20] 红区，
       * 兼容加固库（如小红书 libtiny.so）执行 mov sp, x0 (sp=0/非法值) + svc #0 反逆向！ */
      uint32_t *retry = t;
      t = emit_load_block(t, 16);                                       /* t[0..2] */
      *t++ = emit_cbz(16, 6);                                           /* t[3] -> t[9] slow_init */
      *t++ = 0x10000091u;                                               /* t[4]: adr x17, .+16 (t[8]) */
      *t++ = 0xf9000000u | ((424u / 8u) << 10) | (16u << 5) | 17u;      /* t[5]: str x17, [x16, #424] */
      *t = emit_ldr_lit(17, (int)((end - 4) - t));                      /* t[6]: ldr x17, .Lenter */
      t++;
      *t++ = 0xd61f0220u;                                               /* t[7]: br x17 */
      *t = emit_b(t, next);                                             /* t[8]: b next */
      t++;
      *t = emit_adr(16, (int64_t)((const uint8_t *)retry - (const uint8_t *)t)); /* t[9]: adr x16, retry */
      t++;
      *t = emit_ldr_lit(17, (int)((end - 2) - t));                      /* t[10]: ldr x17, .Lfirst_nosp */
      t++;
      *t++ = 0xd61f0220u;                                               /* t[11]: br x17 */
      uint64_t enter_addr = (uint64_t)(uintptr_t)&ohos_raw_enter;
      uint64_t first_nosp_addr = (uint64_t)(uintptr_t)&ohos_raw_first_use_nosp;
      memcpy(end - 4, &enter_addr, 8);
      memcpy(end - 2, &first_nosp_addr, 8);
    }
    c[i] = emit_b(&c[i], *thunks);
    *thunks = end;
  }
  return 0;
}

/* --------------------------------------------------------------------------
 * ARM64 Linux 系统调用分发器（供裸 svc #0 与 musl syscall() 共用）
 * 返回值 >= 0 为结果，负值为 -linux_errno
 * -------------------------------------------------------------------------- */
static inline long neg_errno(void) { return -(long)ohos_errno_to_linux(errno); }

typedef struct {
  const char *name;
  int nargs;
  int returns_long;
} SysEntry;

static const SysEntry g_syscalls[] = {
    [19] = {"eventfd", 2, 0},
    [20] = {"epoll_create1", 1, 0},
    [21] = {"epoll_ctl", 4, 0},
    [22] = {"epoll_pwait", 5, 0},
    [23] = {"dup", 1, 0},
    [24] = {"dup3", 3, 0},
    [25] = {"fcntl", 3, 0},
    [29] = {"ioctl", 3, 0},
    [34] = {"mkdirat", 3, 0},
    [35] = {"unlinkat", 3, 0},
    [48] = {"faccessat", 3, 0},
    [56] = {"openat", 4, 0},
    [57] = {"close", 1, 0},
    [59] = {"pipe2", 2, 0},
    [62] = {"lseek", 3, 1},
    [63] = {"read", 3, 1},
    [64] = {"write", 3, 1},
    [67] = {"pread", 4, 1},
    [68] = {"pwrite", 4, 1},
    [78] = {"readlinkat", 4, 1},
    [79] = {"fstatat", 4, 0},
    [80] = {"fstat", 2, 0},
    [85] = {"timerfd_create", 2, 0},
    [86] = {"timerfd_settime", 4, 0},
    [87] = {"timerfd_gettime", 2, 0},
    [101] = {"nanosleep", 2, 0},
    [113] = {"clock_gettime", 2, 0},
    [114] = {"clock_getres", 2, 0},
    [124] = {"sched_yield", 0, 0},
    [129] = {"kill", 2, 0},
    [132] = {"sigaltstack", 2, 0},
    [140] = {"setpriority", 3, 0},
    [160] = {"uname", 1, 0},
    [167] = {"prctl", 5, 0},
    [169] = {"gettimeofday", 2, 0},
    [172] = {"getpid", 0, 0},
    [173] = {"getppid", 0, 0},
    [174] = {"getuid", 0, 0},
    [175] = {"geteuid", 0, 0},
    [176] = {"getgid", 0, 0},
    [177] = {"getegid", 0, 0},
    [178] = {"gettid", 0, 1},
    [198] = {"socket", 3, 0},
    [200] = {"bind", 3, 0},
    [201] = {"listen", 2, 0},
    [202] = {"accept", 3, 0},
    [203] = {"connect", 3, 0},
    [204] = {"getsockname", 3, 0},
    [205] = {"getpeername", 3, 0},
    [206] = {"sendto", 6, 1},
    [207] = {"recvfrom", 6, 1},
    [208] = {"setsockopt", 5, 0},
    [209] = {"getsockopt", 5, 0},
    [210] = {"shutdown", 2, 0},
    [215] = {"munmap", 2, 0},
    [222] = {"mmap", 6, 1},
    [226] = {"mprotect", 3, 0},
    [232] = {"mincore", 3, 0},
    [233] = {"madvise", 3, 0},
    [242] = {"accept4", 4, 0},
    [260] = {"wait4", 4, 0},
    [270] = {"process_vm_readv", 6, 1},
    [271] = {"process_vm_writev", 6, 1},
    [278] = {"getrandom", 3, 1},
};

long ohos_linux_syscall(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  switch (nr) {
    case 98: /* SYS_futex */
      return ohos_futex((uint32_t *)a0, (int)a1, (uint32_t)a2, (const struct timespec *)a3);
    case 17: { /* SYS_getcwd */
      if (!getcwd((char *)a0, (size_t)a1)) return neg_errno();
      return (long)strlen((char *)a0) + 1;
    }
    case 96: /* SYS_set_tid_address */
      return ohos_gettid();
    case 99: /* SYS_set_robust_list */
      return 0;
    case 134: { /* SYS_rt_sigaction: 严格 32B Linux kernel_sigaction，防踩穿栈 canary */
      typedef struct {
        void *handler;
        uint64_t flags;
        void (*restorer)(void);
        uint64_t mask;
      } LinuxKernelSigaction;
      typedef struct {
        void *handler;
        uint64_t sa_mask[16];
        int sa_flags;
        int _pad;
        void (*sa_restorer)(void);
      } MuslSigactionCompat;
      _Static_assert(sizeof(LinuxKernelSigaction) == 32, "Linux aarch64 kernel_sigaction size");
      _Static_assert(sizeof(MuslSigactionCompat) == 152, "musl aarch64 sigaction size");
      int sig = (int)a0;
      const LinuxKernelSigaction *kact = (const LinuxKernelSigaction *)(uintptr_t)a1;
      LinuxKernelSigaction *koact = (LinuxKernelSigaction *)(uintptr_t)a2;
      size_t sigsetsize = (size_t)a3;
      if (sigsetsize != 8) return -22; /* -EINVAL */
      void *fn = ohos_musl_lookup("sigaction");
      if (!fn) return -38;
      MuslSigactionCompat mact, moact;
      memset(&mact, 0, sizeof mact);
      memset(&moact, 0, sizeof moact);
      if (kact) {
        mact.handler = kact->handler;
        mact.sa_mask[0] = kact->mask;
        mact.sa_flags = (int)kact->flags;
        mact.sa_restorer = kact->restorer;
      }
      int r = ((int (*)(int, const void *, void *))fn)(
          sig, kact ? (const void *)&mact : NULL, koact ? (void *)&moact : NULL);
      if (r != 0) return neg_errno();
      if (koact) {
        koact->handler = moact.handler;
        koact->flags = (uint64_t)(uint32_t)moact.sa_flags;
        koact->restorer = moact.sa_restorer;
        koact->mask = moact.sa_mask[0];
      }
      return 0;
    }
    case 135: /* SYS_rt_sigprocmask */
      return 0;
    case 141: { /* SYS_getpriority: Linux 内核返回 20 - nice (1..40) */
      errno = 0;
      int prio = getpriority((int)a0, (id_t)a1);
      if (prio == -1 && errno != 0) return neg_errno();
      return (long)(20 - prio);
    }
    case 178: /* SYS_gettid */
      return ohos_gettid();
    case 172: /* SYS_getpid */
      return (long)getpid();
    case 173: /* SYS_getppid */
      return (long)getppid();
    default:
      break;
  }

  size_t count = sizeof g_syscalls / sizeof g_syscalls[0];
  if (nr >= 0 && (size_t)nr < count && g_syscalls[nr].name) {
    void *fn = ohos_musl_lookup(g_syscalls[nr].name);
    if (fn) {
      int na = g_syscalls[nr].nargs;
      long r = ((long (*)(long, long, long, long, long, long))fn)(
          na > 0 ? a0 : 0, na > 1 ? a1 : 0, na > 2 ? a2 : 0,
          na > 3 ? a3 : 0, na > 4 ? a4 : 0, na > 5 ? a5 : 0);
      if (!g_syscalls[nr].returns_long) r = (int)r;
      if (r == -1 && nr != 222) return neg_errno();
      if (nr == 222 && (void *)r == MAP_FAILED) return neg_errno();
      return r;
    }
  }
  return -38; /* -ENOSYS */
}
#else
int ohos_raw_patch_full(uint8_t *code, size_t size, uint32_t **thunks) {
  (void)code; (void)size; (void)thunks;
  return -1;
}
long ohos_linux_syscall(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  return syscall(nr, a0, a1, a2, a3, a4, a5);
}
#endif /* __APPLE__ */
