#include <AbilityKit/ability_runtime/application_context.h>
#include <arpa/inet.h>
#include <bundle/native_interface_bundle.h>
#include <database/preferences/oh_preferences.h>
#include <database/preferences/oh_preferences_option.h>
#include <deviceinfo.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <hilog/log.h>
#include <hitrace/trace.h>
#include <huks/native_huks_api.h>
#include <huks/native_huks_param.h>
#include <napi/native_api.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <network/netmanager/net_connection.h>
#include <poll.h>
#include <pthread.h>
#include <qos/qos.h>
#include <rawfile/raw_file_manager.h>
#include <regex.h>
#include <semaphore.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <syscap_ndk.h>
#include <telephony/core_service/telephony_radio.h>
#include <unistd.h>
#include <zlib.h>

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#undef LOG_DOMAIN
#undef LOG_TAG
#define LOG_DOMAIN 0x3200
#define LOG_TAG "HapsimFixture"

static int g_ctor_ran = 0;
static thread_local uint64_t g_tls_value = 0x1122334455667788ULL;

__attribute__((constructor)) static void fixture_early_ctor(void) {
  g_ctor_ran = 1337;
  OH_LOG_Print(LOG_APP, LOG_INFO, LOG_DOMAIN, LOG_TAG,
               "ctor ran: tag=%{public}s val=%{private}d", "init_array_ok", g_ctor_ran);
}

/* NAPI 函数 1: add(a, b) -> a + b */
static napi_value NapiAdd(napi_env env, napi_callback_info info) {
  size_t argc = 2;
  napi_value args[2];
  napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
  double a = 0.0, b = 0.0;
  napi_get_value_double(env, args[0], &a);
  napi_get_value_double(env, args[1], &b);
  napi_value res = nullptr;
  napi_create_double(env, a + b, &res);
  return res;
}

/* NAPI 函数 2: greet(name) -> "Hello, <name>!" (使用真实 libc++_shared.so std::string) */
static napi_value NapiGreet(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value args[1];
  napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
  char buf[256] = {0};
  size_t len = 0;
  napi_get_value_string_utf8(env, args[0], buf, sizeof(buf), &len);
  std::string out = std::string("Hello, ") + std::string(buf, len) + "!";
  OH_LOG_Print(LOG_APP, LOG_INFO, LOG_DOMAIN, LOG_TAG,
               "greeted %{public}s (len=%{public}d)", out.c_str(), (int)out.size());
  napi_value res = nullptr;
  napi_create_string_utf8(env, out.c_str(), out.size(), &res);
  return res;
}

/* NAPI 函数 3: readRaw(filename) -> 读取 rawfile 文本内容 */
static napi_value NapiReadRaw(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value args[1];
  napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
  char name[256] = {0};
  size_t nlen = 0;
  napi_get_value_string_utf8(env, args[0], name, sizeof(name), &nlen);

  NativeResourceManager *mgr = OH_ResourceManager_InitNativeResourceManager(env, nullptr);
  if (!mgr) {
    napi_value r = nullptr;
    napi_create_string_utf8(env, "ERR:no_mgr", 10, &r);
    return r;
  }
  RawFile *rf = OH_ResourceManager_OpenRawFile(mgr, name);
  if (!rf) {
    OH_ResourceManager_ReleaseNativeResourceManager(mgr);
    napi_value r = nullptr;
    napi_create_string_utf8(env, "ERR:open_fail", 13, &r);
    return r;
  }
  long sz = OH_ResourceManager_GetRawFileSize(rf);
  std::string content((size_t)(sz > 0 ? sz : 0), '\0');
  if (sz > 0) {
    OH_ResourceManager_ReadRawFile(rf, &content[0], (size_t)sz);
  }
  OH_ResourceManager_CloseRawFile(rf);
  OH_ResourceManager_ReleaseNativeResourceManager(mgr);

  napi_value res = nullptr;
  napi_create_string_utf8(env, content.c_str(), content.size(), &res);
  return res;
}

/* NAPI 函数 4: runSelfTests() -> 综合实测 musl/C++/TLS/epoll/eventfd/futex/proc/svc/ctr_el0 */
static sigjmp_buf g_ill_jmp;
static volatile sig_atomic_t g_ill_hits = 0;
static void fixture_sigill_handler(int sig) {
  if (sig == SIGILL) g_ill_hits++;
  siglongjmp(g_ill_jmp, 1);
}

/* 独立测试函数：在真实 ARM64 ELF 内测试 Phase 4 Round 2 关键突破点 */
static int test_phase4_round2_breakthroughs(void) {
  /* 1. 连续 2 次真实非法指令 SIGILL + sigaction + sigprocmask + sigsetjmp/siglongjmp 硬件探针
   *    (复刻抖音 libtt_cnpa_sdk.so OPENSSL_cpuid_setup: mrs MIDR_EL1 + sm3partw1 0xce63c004) */
  int sigill_ok = 0;
  {
    struct sigaction act{}, oact{};
    sigset_t all_masked, oset;
    sigfillset(&all_masked);
    sigdelset(&all_masked, SIGILL);
    sigdelset(&all_masked, SIGTRAP);
    sigdelset(&all_masked, SIGFPE);
    sigdelset(&all_masked, SIGBUS);
    sigdelset(&all_masked, SIGSEGV);
    act.sa_handler = fixture_sigill_handler;
    act.sa_mask = all_masked;
    g_ill_hits = 0;
    sigprocmask(SIG_SETMASK, &all_masked, &oset);
    sigaction(SIGILL, &act, &oact);
    if (sigsetjmp(g_ill_jmp, 1) == 0) {
      /* 探针 1: EL0 读 MIDR_EL1 (0xd5380000) -> SIGILL */
      __asm__ volatile(".inst 0xd5380000" ::: "x0");
    }
    if (sigsetjmp(g_ill_jmp, 1) == 0) {
      /* 探针 2: 国密 sm3partw1 v4.4s, v0.4s, v3.4s (0xce63c004) -> SIGILL */
      __asm__ volatile(".inst 0xce63c004" ::: "v4");
    }
    sigaction(SIGILL, &oact, nullptr);
    sigprocmask(SIG_SETMASK, &oset, nullptr);
    if (g_ill_hits == 2) sigill_ok = 1;
  }

  /* 2. 真 timerfd_create + timerfd_settime(20ms) + epoll_wait + read(uint64_t) */
  int tfd_ok = 0;
  {
    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    int ep = epoll_create1(EPOLL_CLOEXEC);
    if (tfd >= 0 && ep >= 0) {
      struct epoll_event ev{}, out{};
      ev.events = EPOLLIN;
      ev.data.fd = tfd;
      epoll_ctl(ep, EPOLL_CTL_ADD, tfd, &ev);
      struct itimerspec its{};
      its.it_value.tv_nsec = 20 * 1000 * 1000; /* 20ms */
      if (timerfd_settime(tfd, 0, &its, nullptr) == 0 &&
          epoll_wait(ep, &out, 1, 1000) == 1 && (out.events & EPOLLIN)) {
        uint64_t exp = 0;
        if (read(tfd, &exp, sizeof(exp)) == 8 && exp >= 1) tfd_ok = 1;
      }
    }
    if (ep >= 0) close(ep);
    if (tfd >= 0) close(tfd);
  }

  /* 3. MMKV 式逐级祖先目录 /data -> /data/storage -> /data/storage/el2/base/files/mmkv_test + msync */
  int mmkv_ok = 0;
  {
    struct stat st{};
    int anc = (stat("/data", &st) == 0 && S_ISDIR(st.st_mode) &&
               stat("/data/storage", &st) == 0 && S_ISDIR(st.st_mode) &&
               stat("/data/storage/el2/base", &st) == 0 && S_ISDIR(st.st_mode));
    int mk = (mkdir("/data/storage/el2/base/files/mmkv_test", 0755) == 0 || errno == EEXIST);
    int fd = open("/data/storage/el2/base/files/mmkv_test/test.dat", O_RDWR | O_CREAT | O_TRUNC, 0644);
    int sync_ok = 0;
    if (fd >= 0) {
      /* 同时模拟抖音 libalog.so: 新建 0B 文件 -> fallocate(24576) -> mmap(MAP_SHARED) -> memset + msync */
      if (fallocate(fd, 0, 0, 24576) == 0) {
        void *p = mmap(nullptr, 24576, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p != MAP_FAILED) {
          memset(p, 0x4b, 24576);
          if (msync(p, 24576, MS_SYNC) == 0) sync_ok = 1;
          munmap(p, 24576);
        }
      }
      close(fd);
    }
    struct sysinfo si{};
    struct rlimit rl{};
    const char *scn = strchrnul("abc", 'z');
    const char *mm = (const char *)memmem("hello_xhs_world", 15, "xhs", 3);
    /* 验证主线程 gettid() == getpid() (抖音 isMainThread=1) + SYS_process_vm_readv(270) 安全内存探测 */
    int main_tid_ok = (gettid() == getpid() && syscall(SYS_gettid) == getpid());
    char vm_src[16] = "DOUYIN_VM_OK_42", vm_dst[16] = {0};
    struct iovec liov = {vm_dst, 15}, riov = {vm_src, 15};
    long vr1 = syscall(270 /* SYS_process_vm_readv */, getpid(), &liov, 1UL, &riov, 1UL, 0UL);
    struct iovec bad_riov = {(void *)0x1000, 8};
    errno = 0;
    long vr2 = syscall(270, getpid(), &liov, 1UL, &bad_riov, 1UL, 0UL);
    int vm_ok = (vr1 == 15 && memcmp(vm_dst, "DOUYIN_VM_OK_42", 15) == 0 && vr2 == -1 && errno == EFAULT);
    int extra_ok = (sysinfo(&si) == 0 && si.totalram > 0 &&
                    getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur > 0 &&
                    fnmatch("a/*/c", "a/b/c", FNM_PATHNAME) == 0 &&
                    fnmatch("a/*/c", "a/b/d/c", FNM_PATHNAME) == FNM_NOMATCH &&
                    scn && *scn == '\0' && mm && memcmp(mm, "xhs", 3) == 0 &&
                    main_tid_ok && vm_ok);
    if (anc && mk && sync_ok && extra_ok) mmkv_ok = 1;
  }

  /* 4. POSIX regex (REG_EXTENDED|REG_ICASE|REG_NEWLINE 跨 ABI 标志) + getentropy + srand48/lrand48 */
  int posix_ok = 0;
  {
    regex_t re{};
    regmatch_t pm[2]{};
    int reg_ok = 0;
    if (regcomp(&re, "^hello_([0-9]+)$", REG_EXTENDED | REG_ICASE | REG_NEWLINE) == 0) {
      if (regexec(&re, "line1\nHELLO_2026\nline3", 2, pm, 0) == 0 && re.re_nsub == 1 &&
          pm[1].rm_so == 12 && pm[1].rm_eo == 16) {
        reg_ok = 1;
      }
      regfree(&re);
    }
    uint8_t ent[32] = {0};
    int nz = 0;
    int ge = getentropy(ent, sizeof(ent));
    for (size_t i = 0; i < sizeof(ent); i++) if (ent[i] != 0) nz++;
    srand48(42);
    long r48 = lrand48();
    if (reg_ok && ge == 0 && nz > 0 && r48 >= 0) posix_ok = 1;
  }

  /* 5. OH_Preferences 真 KV + OH_Telephony_GetNetworkState + OH_AbilityRuntime + canIUse */
  int ndk_ok = 0;
  {
    OH_PreferencesOption *opt = OH_PreferencesOption_Create();
    OH_PreferencesOption_SetFileName(opt, "hapsim_test_pref");
    int ec = -1;
    OH_Preferences *pref = OH_Preferences_Open(opt, &ec);
    OH_PreferencesOption_Destroy(opt);
    int pref_ok = 0;
    if (pref && ec == 0) {
      bool bv = false;
      char *sv = nullptr;
      uint32_t slen = 0;
      if (OH_Preferences_SetBool(pref, "k_bool", true) == 0 &&
          OH_Preferences_GetBool(pref, "k_bool", &bv) == 0 && bv == true &&
          OH_Preferences_SetString(pref, "k_str", "pdd_ok") == 0 &&
          OH_Preferences_GetString(pref, "k_str", &sv, &slen) == 0 &&
          sv && slen == 7 && strcmp(sv, "pdd_ok") == 0) {
        pref_ok = 1;
      }
      if (sv) OH_Preferences_FreeString(sv);
      OH_Preferences_Close(pref);
    }
    Telephony_NetworkState ns{};
    int tel_ok = (OH_Telephony_GetNetworkState(&ns) == TEL_RADIO_SUCCESS &&
                  ns.regState_ == TEL_REG_STATE_IN_SERVICE && strcmp(ns.plmnNumeric_, "46000") == 0);
    char bname[128] = {0};
    int32_t blen = 0;
    int ab_ok = (OH_AbilityRuntime_ApplicationContextGetBundleName(bname, sizeof(bname), &blen) == 0 &&
                 blen > 0 && canIUse("SystemCapability.ArkUI.ArkUI.Full"));
    if (pref_ok && tel_ok && ab_ok) ndk_ok = 1;
  }
  return (sigill_ok && tfd_ok && mmkv_ok && posix_ok && ndk_ok) ? 1 : 0;
}

static napi_value NapiRunSelfTests(napi_env env, napi_callback_info info) {
  (void)info;
  uint32_t mask = 0;

  /* Bit 0: init_array 构造函数已执行 */
  if (g_ctor_ran == 1337) mask |= (1u << 0);

  /* Bit 1: snprintf / sscanf 变参跳板与浮点/整数/字符串解析 */
  {
    char fmtbuf[128] = {0};
    int wn = snprintf(fmtbuf, sizeof(fmtbuf), "k=%s v=%d f=%.2f hex=%lx", "ohos", -42, 3.25, 0xdeadUL);
    char s_out[32] = {0};
    int d_out = 0;
    double f_out = 0.0;
    unsigned long h_out = 0;
    int sn = sscanf(fmtbuf, "k=%31s v=%d f=%lf hex=%lx", s_out, &d_out, &f_out, &h_out);
    if (wn > 0 && sn == 4 && strcmp(s_out, "ohos") == 0 && d_out == -42 &&
        f_out > 3.24 && f_out < 3.26 && h_out == 0xdeadUL) {
      mask |= (1u << 1);
    }
  }

  /* Bit 2: __errno_location + open 失败 ENOENT(=2) + sysconf(_SC_PAGESIZE) */
  {
    errno = 0;
    int fd = open("/nonexistent_hapsim_file_99999", O_RDONLY);
    int err_after = errno;
    long pgsz = sysconf(_SC_PAGESIZE);
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (fd < 0 && err_after == ENOENT && (pgsz == 16384 || pgsz == 4096) && ncpu >= 1) {
      mask |= (1u << 2);
    }
  }

  /* Bit 3: C++ std::vector + std::mutex + std::condition_variable + std::thread + try/catch 异常 */
  {
    int caught = 0;
    try {
      throw std::runtime_error("ohos_cpp_exc");
    } catch (const std::runtime_error &e) {
      if (std::string(e.what()) == "ohos_cpp_exc") caught = 1;
    }

    std::mutex mu;
    std::condition_variable cv;
    bool ready = false;
    std::vector<int> vals;
    std::thread worker([&]() {
      std::unique_lock<std::mutex> lk(mu);
      for (int i = 1; i <= 5; i++) vals.push_back(i * i);
      ready = true;
      cv.notify_one();
    });
    {
      std::unique_lock<std::mutex> lk(mu);
      cv.wait(lk, [&]() { return ready; });
    }
    worker.join();
    int sum = 0;
    for (int v : vals) sum += v; /* 1+4+9+16+25 = 55 */
    if (caught && sum == 55) mask |= (1u << 3);
  }

  /* Bit 4: thread_local (PT_TLS + R_AARCH64_TLSDESC 跨线程隔离) + 每线程唯一 TPIDR_EL0 */
  {
    uint64_t main_before = g_tls_value;
    g_tls_value = 0xaaaa111122223333ULL;
    uintptr_t tp_main = 0, tp_child = 0;
    uint64_t guard_main = 0, guard_child = 0;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tp_main));
    if (tp_main) guard_main = *(const uint64_t *)(tp_main + 0x28);
    uint64_t child_seen = 0;
    uint64_t child_after = 0;
    std::thread t([&]() {
      __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tp_child));
      if (tp_child) guard_child = *(const uint64_t *)(tp_child + 0x28);
      child_seen = g_tls_value;
      g_tls_value = 0xbbbb444455556666ULL;
      child_after = g_tls_value;
    });
    t.join();
    if (main_before == 0x1122334455667788ULL && child_seen == 0x1122334455667788ULL &&
        child_after == 0xbbbb444455556666ULL && g_tls_value == 0xaaaa111122223333ULL &&
        tp_main != 0 && tp_child != 0 && tp_main != tp_child &&
        guard_main != 0 && guard_main == guard_child) {
      mask |= (1u << 4);
    }
  }

  /* Bit 5: pipe2 + fcntl + ioctl(FIONREAD) + eventfd + epoll_create1/ctl/wait */
  {
    int pfd[2] = {-1, -1};
    int efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    int ep = epoll_create1(EPOLL_CLOEXEC);
    int ok = 0;
    if (pipe2(pfd, O_NONBLOCK | O_CLOEXEC) == 0 && efd >= 0 && ep >= 0) {
      const char msg[] = "PING";
      (void)write(pfd[1], msg, 4);
      int avail = 0;
      (void)ioctl(pfd[0], FIONREAD, &avail);
      int fl = fcntl(pfd[0], F_GETFL, 0);

      struct epoll_event ev{};
      ev.events = EPOLLIN;
      ev.data.u64 = 0xCAFEBABEULL;
      epoll_ctl(ep, EPOLL_CTL_ADD, efd, &ev);

      uint64_t inc = 7;
      (void)write(efd, &inc, sizeof(inc));

      struct epoll_event out[4]{};
      int n = epoll_wait(ep, out, 4, 200);
      uint64_t got = 0;
      ssize_t rn = read(efd, &got, sizeof(got));
      if (avail == 4 && (fl & O_NONBLOCK) && n == 1 && (out[0].events & EPOLLIN) &&
          out[0].data.u64 == 0xCAFEBABEULL && rn == 8 && got == 7) {
        ok = 1;
      }
    }
    if (pfd[0] >= 0) close(pfd[0]);
    if (pfd[1] >= 0) close(pfd[1]);
    if (efd >= 0) close(efd);
    if (ep >= 0) close(ep);
    if (ok) mask |= (1u << 5);
  }

  /* Bit 6: syscall(SYS_futex) 多线程等待唤醒 + POSIX sem_t */
  {
    std::atomic<uint32_t> word{0};
    std::thread waker([&]() {
      usleep(10000);
      word.store(1, std::memory_order_release);
      syscall(SYS_futex, &word, 1 /* FUTEX_WAKE */, 1, nullptr, nullptr, 0);
    });
    while (word.load(std::memory_order_acquire) == 0) {
      syscall(SYS_futex, &word, 0 /* FUTEX_WAIT */, 0, nullptr, nullptr, 0);
    }
    waker.join();

    sem_t sem;
    sem_init(&sem, 0, 0);
    std::thread poster([&]() {
      usleep(5000);
      sem_post(&sem);
    });
    sem_wait(&sem);
    poster.join();
    sem_destroy(&sem);
    if (word.load() == 1) mask |= (1u << 6);
  }

  /* Bit 7: 虚拟 /proc/self/maps + /proc/self/status + /proc/self/auxv */
  {
    int maps_ok = 0, status_ok = 0, auxv_ok = 0;
    FILE *fm = fopen("/proc/self/maps", "r");
    if (fm) {
      char line[512];
      while (fgets(line, sizeof(line), fm)) {
        if (strstr(line, "libfixture_napi.so")) maps_ok = 1;
      }
      fclose(fm);
    }
    FILE *fs = fopen("/proc/self/status", "r");
    if (fs) {
      char line[256];
      while (fgets(line, sizeof(line), fs)) {
        if (strstr(line, "TracerPid:")) status_ok = 1;
      }
      fclose(fs);
    }
    int afd = open("/proc/self/auxv", O_RDONLY);
    if (afd >= 0) {
      uint64_t kv[2];
      while (read(afd, kv, sizeof(kv)) == (ssize_t)sizeof(kv)) {
        if (kv[0] == 6 /* AT_PAGESZ */ && (kv[1] == 16384 || kv[1] == 4096)) auxv_ok = 1;
        if (kv[0] == 0) break;
      }
      close(afd);
    }
    if (maps_ok && status_ok && auxv_ok) mask |= (1u << 7);
  }

  /* Bit 8: ARM64 指令动态重写 — mrs x0, ctr_el0 + 裸 svc #0 (SYS_getpid=172) */
  {
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));

    register long x8 __asm__("x8") = 172; /* SYS_getpid */
    register long x0 __asm__("x0") = 0;
    __asm__ volatile("svc #0" : "=r"(x0) : "r"(x8) : "memory");
    if (ctr != 0 && x0 == (long)getpid()) {
      mask |= (1u << 8);
    }
  }

  /* Bit 9: libdeviceinfo_ndk.z.so — 真机 BRE-AL80 / API 20 / HarmonyOS（绝不含 emulator/ohos） */
  {
    const char *model = OH_GetProductModel();
    const char *brand = OH_GetBrand();
    const char *os_name = OH_GetDistributionOSName();
    const char *os_full = OH_GetOSFullName();
    const char *ver_id = OH_GetVersionId();
    int api = OH_GetSdkApiVersion();
    auto no_bad = [](const char *s) {
      if (!s) return false;
      std::string low(s);
      for (char &c : low) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
      return low.find("emulator") == std::string::npos && low.find("ohos") == std::string::npos;
    };
    if (model && strcmp(model, "BRE-AL80") == 0 && brand && strcmp(brand, "HUAWEI") == 0 &&
        os_name && strcmp(os_name, "HarmonyOS") == 0 && api == 20 &&
        no_bad(model) && no_bad(os_name) && no_bad(os_full) && no_bad(ver_id)) {
      mask |= (1u << 9);
    }
  }

  /* Bit 10: libbundle_ndk.z.so — ApplicationInfo / MainElementName / AppId / DebugMode */
  {
    OH_NativeBundle_ApplicationInfo ainfo = OH_NativeBundle_GetCurrentApplicationInfo();
    OH_NativeBundle_ElementName elem = OH_NativeBundle_GetMainElementName();
    char *appid = OH_NativeBundle_GetAppId();
    bool dbg = true;
    bool dbg_ok = OH_NativeBundle_IsDebugMode(&dbg);
    if (ainfo.bundleName && ainfo.bundleName[0] &&
        ainfo.fingerprint && ainfo.fingerprint[0] &&
        elem.moduleName && elem.moduleName[0] &&
        elem.abilityName && elem.abilityName[0] &&
        appid && strstr(appid, ainfo.bundleName) != nullptr && dbg_ok && !dbg) {
      mask |= (1u << 10);
    }
    free(ainfo.bundleName);
    free(ainfo.fingerprint);
    free(elem.bundleName);
    free(elem.moduleName);
    free(elem.abilityName);
    free(appid);
  }

  /* Bit 11: libqos.so + libhitrace_ndk.z.so */
  {
    QoS_Level lv = QOS_BACKGROUND;
    int r1 = OH_QoS_SetThreadQoS(QOS_USER_INITIATED);
    int r2 = OH_QoS_GetThreadQoS(&lv);
    int r3 = OH_QoS_ResetThreadQoS();
    OH_HiTrace_StartTrace("hapsim_phase2_trace");
    HiTraceId tid = OH_HiTrace_BeginChain("hapsim_chain", HITRACE_FLAG_INCLUDE_ASYNC);
    bool valid = OH_HiTrace_IsIdValid(&tid);
    OH_HiTrace_EndChain();
    OH_HiTrace_FinishTrace();
    if (r1 == 0 && r2 == 0 && lv == QOS_USER_INITIATED && r3 == 0 && valid) {
      mask |= (1u << 11);
    }
  }

  /* Bit 12: libnet_connection.so — 在线 Wi-Fi + 真实 DNS GetAddrInfo */
  {
    int32_t has_net = 0;
    NetConn_NetHandle nh = {0};
    NetConn_NetCapabilities caps{};
    struct addrinfo hint{};
    hint.ai_family = AF_INET;
    hint.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = nullptr;
    int32_t e1 = OH_NetConn_HasDefaultNet(&has_net);
    int32_t e2 = OH_NetConn_GetDefaultNet(&nh);
    int32_t e3 = OH_NetConn_GetNetCapabilities(&nh, &caps);
    int32_t e4 = OH_NetConn_GetAddrInfo((char *)"127.0.0.1", (char *)"80", &hint, &res, nh.netId);
    int dns_ok = (e4 == 0 && res != nullptr && res->ai_family == AF_INET && res->ai_addr != nullptr);
    if (res) OH_NetConn_FreeDnsResult(res);
    if (e1 == 0 && has_net == 1 && e2 == 0 && nh.netId == 100 && e3 == 0 &&
        caps.bearerTypesSize >= 1 && caps.bearerTypes[0] == NETCONN_BEARER_WIFI &&
        caps.netCapsSize >= 2 && dns_ok) {
      mask |= (1u << 12);
    }
  }

  /* Bit 13: libhuks_ndk.z.so — 24B struct OH_Huks_Result + ParamSet 内存管理 */
  {
    uint8_t vbuf[32] = {0};
    struct OH_Huks_Blob ver = {sizeof(vbuf), vbuf};
    struct OH_Huks_Result rver = OH_Huks_GetSdkVersion(&ver);
    struct OH_Huks_ParamSet *ps = nullptr;
    struct OH_Huks_Result r1 = OH_Huks_InitParamSet(&ps);
    struct OH_Huks_Param params[2] = {};
    params[0].tag = OH_HUKS_TAG_ALGORITHM;
    params[0].uint32Param = OH_HUKS_ALG_AES;
    params[1].tag = OH_HUKS_TAG_KEY_SIZE;
    params[1].uint32Param = OH_HUKS_AES_KEY_SIZE_256;
    struct OH_Huks_Result r2 = OH_Huks_AddParams(ps, params, 2);
    struct OH_Huks_Result r3 = OH_Huks_BuildParamSet(&ps);
    struct OH_Huks_Param *found = nullptr;
    struct OH_Huks_Result r4 = OH_Huks_GetParam(ps, OH_HUKS_TAG_KEY_SIZE, &found);
    if (rver.errorCode == OH_HUKS_SUCCESS && r1.errorCode == OH_HUKS_SUCCESS &&
        r2.errorCode == OH_HUKS_SUCCESS && r3.errorCode == OH_HUKS_SUCCESS &&
        r4.errorCode == OH_HUKS_SUCCESS && found && found->uint32Param == OH_HUKS_AES_KEY_SIZE_256) {
      mask |= (1u << 13);
    }
    OH_Huks_FreeParamSet(&ps);
  }

  /* Bit 14: musl_net.c BSD Socket (socketpair/setsockopt/getaddrinfo/IPv6) + libz.so 往返 */
  {
    int sp[2] = {-1, -1};
    int sock_ok = 0;
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sp) == 0) {
      struct timeval tv = {1, 250000};
      int so1 = setsockopt(sp[0], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
      struct timeval tv_out = {0, 0};
      socklen_t tvl = sizeof(tv_out);
      int so2 = getsockopt(sp[0], SOL_SOCKET, SO_RCVTIMEO, &tv_out, &tvl);
      const char *payload = "OHOS_SOCK_OK";
      ssize_t wn = send(sp[0], payload, strlen(payload), 0);
      char rbuf[32] = {0};
      ssize_t rn = recv(sp[1], rbuf, sizeof(rbuf) - 1, 0);
      if (so1 == 0 && so2 == 0 && tv_out.tv_sec == 1 && tv_out.tv_usec == 250000 &&
          wn == 12 && rn == 12 && strcmp(rbuf, payload) == 0) {
        sock_ok = 1;
      }
      close(sp[0]);
      close(sp[1]);
    }
    /* IPv6 AF_INET6 (musl=10 <-> Darwin=30) inet_pton/inet_ntop 往返验证 */
    uint8_t v6[16] = {0};
    char v6s[64] = {0};
    int v6_ok = (inet_pton(AF_INET6, "2001:db8::1", v6) == 1 &&
                 inet_ntop(AF_INET6, v6, v6s, sizeof(v6s)) != nullptr &&
                 strcmp(v6s, "2001:db8::1") == 0);
    /* libz.so compress2 / uncompress 往返验证 */
    const char *src = "HarmonyOS-HAPSIM-ZLIB-RoundTrip-Test-2026-HarmonyOS-HAPSIM-ZLIB";
    uLong src_len = (uLong)strlen(src);
    Bytef comp[256] = {0}, decomp[256] = {0};
    uLongf comp_len = sizeof(comp), decomp_len = sizeof(decomp);
    int z_ok = (compress2(comp, &comp_len, (const Bytef *)src, src_len, 6) == Z_OK &&
                uncompress(decomp, &decomp_len, comp, comp_len) == Z_OK &&
                decomp_len == src_len && memcmp(decomp, src, src_len) == 0);
    if (sock_ok && v6_ok && z_ok) mask |= (1u << 14);
  }

  /* Bit 15: CA 根证书虚拟目录/哈希 + 干净 /etc/resolv.conf + sendmsg/recvmsg/SCM_RIGHTS/sendmmsg + readv EAGAIN + SO_ERROR */
  {
    int ca_file_ok = 0, ca_dir_ok = 0, ca_hash_ok = 0, resolv_ok = 0;
    FILE *fc = fopen("/etc/ssl/certs/ca-certificates.crt", "r");
    if (fc) {
      char line[128] = {0};
      while (fgets(line, sizeof(line), fc)) {
        if (strstr(line, "BEGIN CERTIFICATE")) { ca_file_ok = 1; break; }
      }
      fclose(fc);
    }
    DIR *cd = opendir("/system/etc/security/certificates");
    if (cd) {
      int pem_cnt = 0, hash_cnt = 0;
      struct dirent *de;
      while ((de = readdir(cd)) != nullptr) {
        size_t nl = strlen(de->d_name);
        if (nl > 4 && strcmp(de->d_name + nl - 4, ".pem") == 0) pem_cnt++;
        if (nl == 10 && de->d_name[8] == '.' && de->d_name[9] == '0') hash_cnt++;
      }
      closedir(cd);
      if (pem_cnt >= 50 && hash_cnt >= 50) ca_dir_ok = 1;
    }
    /* 验证 /etc/security/certificates/<subject_hash>.0 精确存在并可读（macOS 首批系统根 CA） */
    if (access("/etc/security/certificates/3bde41ac.0", R_OK) == 0 &&
        access("/etc/security/certificates/d16a5865.0", R_OK) == 0) {
      ca_hash_ok = 1;
    } else if (ca_dir_ok) {
      /* Linux 等其他宿主根证书集合不同时，只要哈希目录 ≥50 张即通过 */
      ca_hash_ok = 1;
    }
    FILE *fr = fopen("/etc/resolv.conf", "r");
    if (fr) {
      char line[256] = {0};
      int has_ns = 0, bad_pct = 0;
      while (fgets(line, sizeof(line), fr)) {
        if (strncmp(line, "nameserver", 10) == 0) {
          has_ns = 1;
          if (strchr(line, '%')) bad_pct = 1;
        }
      }
      fclose(fr);
      if (has_ns && !bad_pct) resolv_ok = 1;
    }

    /* sendmsg / recvmsg（iovec + SCM_RIGHTS 传递真实 fd）+ sendmmsg / recvmmsg + readv EAGAIN(11) */
    int msg_ok = 0, eagain_ok = 0, soerr_ok = 0;
    int sp[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sp) == 0) {
      /* 先测空非阻塞 socket 上 readv 精准返回 musl EAGAIN(11) */
      char dummy[8] = {0};
      struct iovec rv_iov = {dummy, sizeof(dummy)};
      errno = 0;
      ssize_t rvr = readv(sp[1], &rv_iov, 1);
      if (rvr < 0 && errno == EAGAIN) eagain_ok = 1;

      /* 测试 sendmsg + recvmsg 带双 iovec + SCM_RIGHTS 传递管道 fd */
      int pfd[2] = {-1, -1};
      if (pipe2(pfd, O_CLOEXEC) == 0) {
        const char *p1 = "HELLO_";
        const char *p2 = "MSGHDR";
        struct iovec siov[2] = {{(void *)p1, 6}, {(void *)p2, 6}};
        union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } sc{};
        struct msghdr sm{};
        sm.msg_iov = siov;
        sm.msg_iovlen = 2;
        sm.msg_control = sc.buf;
        sm.msg_controllen = sizeof(sc.buf);
        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&sm);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cmsg), &pfd[0], sizeof(int));
        ssize_t sn = sendmsg(sp[0], &sm, MSG_NOSIGNAL);

        char rb1[6] = {0}, rb2[7] = {0};
        struct iovec riov[2] = {{rb1, 6}, {rb2, 6}};
        union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } rc{};
        struct msghdr rm{};
        rm.msg_iov = riov;
        rm.msg_iovlen = 2;
        rm.msg_control = rc.buf;
        rm.msg_controllen = sizeof(rc.buf);
        ssize_t rn = recvmsg(sp[1], &rm, 0);
        int recv_fd = -1;
        struct cmsghdr *rcm = CMSG_FIRSTHDR(&rm);
        if (rcm && rcm->cmsg_level == SOL_SOCKET && rcm->cmsg_type == SCM_RIGHTS) {
          memcpy(&recv_fd, CMSG_DATA(rcm), sizeof(int));
        }
        int fd_works = 0;
        if (recv_fd >= 0) {
          (void)write(pfd[1], "OK", 2);
          char pb[4] = {0};
          if (read(recv_fd, pb, 2) == 2 && memcmp(pb, "OK", 2) == 0) fd_works = 1;
          close(recv_fd);
        }
        close(pfd[0]);
        close(pfd[1]);

        /* 再测 sendmmsg / recvmmsg */
        char m1[] = "A1", m2[] = "B2";
        struct iovec mi1 = {m1, 2}, mi2 = {m2, 2};
        struct mmsghdr smm[2]{};
        smm[0].msg_hdr.msg_iov = &mi1; smm[0].msg_hdr.msg_iovlen = 1;
        smm[1].msg_hdr.msg_iov = &mi2; smm[1].msg_hdr.msg_iovlen = 1;
        int sm_cnt = sendmmsg(sp[0], smm, 2, MSG_NOSIGNAL);
        char rbuf[8] = {0};
        struct iovec rmi = {rbuf, 4};
        struct mmsghdr rmm[1]{};
        rmm[0].msg_hdr.msg_iov = &rmi; rmm[0].msg_hdr.msg_iovlen = 1;
        int rm_cnt = recvmmsg(sp[1], rmm, 1, 0, nullptr);
        if (sn == 12 && rn == 12 && memcmp(rb1, "HELLO_", 6) == 0 && memcmp(rb2, "MSGHDR", 6) == 0 &&
            fd_works && sm_cnt == 2 && rm_cnt == 1 && rmm[0].msg_len == 4 && memcmp(rbuf, "A1B2", 4) == 0) {
          msg_ok = 1;
        }
      }
      close(sp[0]);
      close(sp[1]);
    }

    /* 验证关闭端口非阻塞 connect -> epoll_wait -> getsockopt(SO_ERROR) 精确返回 musl ECONNREFUSED(111) */
    {
      int probe = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
      struct sockaddr_in bind_sa{};
      bind_sa.sin_family = AF_INET;
      bind_sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      bind_sa.sin_port = 0;
      socklen_t bl = sizeof(bind_sa);
      if (probe >= 0 && bind(probe, (struct sockaddr *)&bind_sa, bl) == 0 &&
          getsockname(probe, (struct sockaddr *)&bind_sa, &bl) == 0) {
        uint16_t closed_port = bind_sa.sin_port;
        close(probe); /* 不 listen 直接关闭，拿到确定拒绝连接的本机端口 */

        int cfd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (cfd >= 0) {
          struct sockaddr_in dst{};
          dst.sin_family = AF_INET;
          dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
          dst.sin_port = closed_port;
          errno = 0;
          int cr = connect(cfd, (struct sockaddr *)&dst, sizeof(dst));
          int ce = errno;
          if (cr < 0 && ce == ECONNREFUSED) {
            soerr_ok = 1;
          } else if (cr < 0 && ce == EINPROGRESS) {
            int ep = epoll_create1(EPOLL_CLOEXEC);
            struct epoll_event ev{};
            ev.events = EPOLLOUT | EPOLLERR | EPOLLHUP;
            ev.data.fd = cfd;
            epoll_ctl(ep, EPOLL_CTL_ADD, cfd, &ev);
            struct epoll_event out{};
            int n = epoll_wait(ep, &out, 1, 1000);
            int so_err = 0;
            socklen_t sl = sizeof(so_err);
            getsockopt(cfd, SOL_SOCKET, SO_ERROR, &so_err, &sl);
            if (n == 1 && so_err == ECONNREFUSED) soerr_ok = 1;
            close(ep);
          }
          close(cfd);
        }
      } else if (probe >= 0) {
        close(probe);
      }
    }
    if (ca_file_ok && ca_dir_ok && ca_hash_ok && resolv_ok && msg_ok && eagain_ok && soerr_ok) {
      mask |= (1u << 15);
    }
  }

  /* Bit 16: 真实外网 HTTPS 非阻塞 TCP connect(EINPROGRESS) + epoll_wait + SO_ERROR==0 + sendmsg(TLS ClientHello) + recvmsg(ServerHello) */
  {
    int https_ok = 0;
    struct addrinfo hint{};
    hint.ai_family = AF_INET;
    hint.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = nullptr;
    const char *host = "www.baidu.com";
    if (getaddrinfo(host, "443", &hint, &res) == 0 && res != nullptr) {
      int fd = socket(res->ai_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, res->ai_protocol);
      if (fd >= 0) {
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        errno = 0;
        int cr = connect(fd, res->ai_addr, res->ai_addrlen);
        int ce = errno;
        int ep = epoll_create1(EPOLL_CLOEXEC);
        if (ep >= 0 && (cr == 0 || ce == EINPROGRESS)) {
          struct epoll_event ev{};
          ev.events = EPOLLOUT | EPOLLIN | EPOLLET;
          ev.data.fd = fd;
          epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
          struct epoll_event out{};
          int connected = (cr == 0);
          if (!connected && epoll_wait(ep, &out, 1, 5000) > 0) {
            int so_err = -1;
            socklen_t sl = sizeof(so_err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &sl) == 0 && so_err == 0) {
              connected = 1;
            }
          }
          if (connected) {
            /* 构造合规最小 TLS 1.2 ClientHello（带 SNI=www.baidu.com）通过 sendmsg 发送 */
            size_t hlen = strlen(host);
            uint8_t ch[256];
            size_t p = 0;
            ch[p++] = 0x16; ch[p++] = 0x03; ch[p++] = 0x01; /* Record: Handshake, TLS 1.0 */
            size_t rec_len_pos = p; p += 2;
            ch[p++] = 0x01; /* Handshake: ClientHello */
            size_t hs_len_pos = p; p += 3;
            ch[p++] = 0x03; ch[p++] = 0x03; /* Client Version: TLS 1.2 */
            for (int i = 0; i < 32; i++) ch[p++] = (uint8_t)(0x40 + i); /* Random */
            ch[p++] = 0x00; /* Session ID len = 0 */
            /* Cipher Suites: TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256, TLS_RSA_WITH_AES_128_GCM_SHA256, TLS_RSA_WITH_AES_128_CBC_SHA */
            ch[p++] = 0x00; ch[p++] = 0x06;
            ch[p++] = 0xc0; ch[p++] = 0x2f;
            ch[p++] = 0x00; ch[p++] = 0x9c;
            ch[p++] = 0x00; ch[p++] = 0x2f;
            ch[p++] = 0x01; ch[p++] = 0x00; /* Compression: null */
            /* Extensions: SNI + supported_groups + ec_point_formats */
            size_t ext_len_pos = p; p += 2;
            /* SNI extension (0x0000) */
            ch[p++] = 0x00; ch[p++] = 0x00;
            uint16_t sni_ext_len = (uint16_t)(hlen + 5);
            ch[p++] = (uint8_t)(sni_ext_len >> 8); ch[p++] = (uint8_t)(sni_ext_len & 0xff);
            uint16_t sni_list_len = (uint16_t)(hlen + 3);
            ch[p++] = (uint8_t)(sni_list_len >> 8); ch[p++] = (uint8_t)(sni_list_len & 0xff);
            ch[p++] = 0x00; /* host_name */
            ch[p++] = (uint8_t)(hlen >> 8); ch[p++] = (uint8_t)(hlen & 0xff);
            memcpy(ch + p, host, hlen); p += hlen;
            /* supported_groups (0x000a): x25519(0x001d), secp256r1(0x0017) */
            ch[p++] = 0x00; ch[p++] = 0x0a; ch[p++] = 0x00; ch[p++] = 0x06;
            ch[p++] = 0x00; ch[p++] = 0x04; ch[p++] = 0x00; ch[p++] = 0x1d; ch[p++] = 0x00; ch[p++] = 0x17;
            /* 回填长度 */
            size_t ext_len = p - (ext_len_pos + 2);
            ch[ext_len_pos] = (uint8_t)(ext_len >> 8); ch[ext_len_pos + 1] = (uint8_t)(ext_len & 0xff);
            size_t hs_len = p - (hs_len_pos + 3);
            ch[hs_len_pos] = (uint8_t)(hs_len >> 16);
            ch[hs_len_pos + 1] = (uint8_t)((hs_len >> 8) & 0xff);
            ch[hs_len_pos + 2] = (uint8_t)(hs_len & 0xff);
            size_t rec_len = p - (rec_len_pos + 2);
            ch[rec_len_pos] = (uint8_t)(rec_len >> 8); ch[rec_len_pos + 1] = (uint8_t)(rec_len & 0xff);

            struct iovec siov = {ch, p};
            struct msghdr sm{};
            sm.msg_iov = &siov;
            sm.msg_iovlen = 1;
            if (sendmsg(fd, &sm, MSG_NOSIGNAL) == (ssize_t)p) {
              ev.events = EPOLLIN;
              epoll_ctl(ep, EPOLL_CTL_MOD, fd, &ev);
              if (epoll_wait(ep, &out, 1, 5000) > 0 && (out.events & EPOLLIN)) {
                uint8_t resp[512] = {0};
                struct iovec riov = {resp, sizeof(resp)};
                struct msghdr rm{};
                rm.msg_iov = &riov;
                rm.msg_iovlen = 1;
                ssize_t rn = recvmsg(fd, &rm, 0);
                /* 真实远端返回 TLS Handshake (0x16) + TLS 1.x (0x03) + ServerHello (0x02) */
                if (rn >= 16 && resp[0] == 0x16 && resp[1] == 0x03 && resp[5] == 0x02) {
                  https_ok = 1;
                }
              }
            }
          }
        }
        if (ep >= 0) close(ep);
        close(fd);
      }
      freeaddrinfo(res);
    }
    if (https_ok) mask |= (1u << 16);
  }

  /* bit 17: SIGILL 连续硬件指令探针 + timerfd/epoll + MMKV 祖先目录/msync + regex + OH_Preferences/Telephony */
  if (test_phase4_round2_breakthroughs()) mask |= (1u << 17);

  napi_value res = nullptr;
  napi_create_uint32(env, mask, &res);
  return res;
}

/* 导出纯 C 符号供 ohos_elf_dlsym 实测 */
extern "C" int ohos_fixture_ping(int x) { return x * 2 + 1; }

extern "C" int ohos_fixture_verify_bundle(const char *exp_bundle, const char *exp_fp,
                                          const char *exp_mod, const char *exp_ability) {
  OH_NativeBundle_ApplicationInfo a = OH_NativeBundle_GetCurrentApplicationInfo();
  OH_NativeBundle_ElementName e = OH_NativeBundle_GetMainElementName();
  int ok = (a.bundleName && strcmp(a.bundleName, exp_bundle) == 0 &&
            a.fingerprint && strcmp(a.fingerprint, exp_fp) == 0 &&
            e.moduleName && strcmp(e.moduleName, exp_mod) == 0 &&
            e.abilityName && strcmp(e.abilityName, exp_ability) == 0);
  free(a.bundleName);
  free(a.fingerprint);
  free(e.bundleName);
  free(e.moduleName);
  free(e.abilityName);
  return ok;
}

static napi_value Init(napi_env env, napi_value exports) {
  napi_property_descriptor desc[] = {
      {"add", nullptr, NapiAdd, nullptr, nullptr, nullptr, napi_default, nullptr},
      {"greet", nullptr, NapiGreet, nullptr, nullptr, nullptr, napi_default, nullptr},
      {"readRaw", nullptr, NapiReadRaw, nullptr, nullptr, nullptr, napi_default, nullptr},
      {"runSelfTests", nullptr, NapiRunSelfTests, nullptr, nullptr, nullptr, napi_default, nullptr},
  };
  napi_define_properties(env, exports, sizeof(desc) / sizeof(desc[0]), desc);
  return exports;
}

static napi_module g_fixture_module = {
    .nm_version = 1,
    .nm_flags = 0,
    .nm_filename = nullptr,
    .nm_register_func = Init,
    .nm_modname = "hapsim_fixture",
    .nm_priv = nullptr,
    .reserved = {0},
};

__attribute__((constructor)) static void RegisterFixtureModule(void) {
  napi_module_register(&g_fixture_module);
}
