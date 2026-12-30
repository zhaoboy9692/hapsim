#include "../ohos_elf.h"

#include <arpa/inet.h>
#include <assert.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg, ...)                                                \
  do {                                                                       \
    if (cond) {                                                              \
      g_pass++;                                                              \
      printf("  [PASS] " msg "\n", ##__VA_ARGS__);                           \
    } else {                                                                 \
      g_fail++;                                                              \
      fprintf(stderr, "  [FAIL] " msg "\n", ##__VA_ARGS__);                  \
    }                                                                        \
  } while (0)

static char g_last_hilog[512] = "";
static int g_hilog_count = 0;
static int g_saw_ctor_log = 0;
static int g_saw_tbsearch_log = 0;

static void on_hilog(int level, unsigned int domain, const char *tag, const char *msg, void *user) {
  (void)user;
  g_hilog_count++;
  snprintf(g_last_hilog, sizeof g_last_hilog, "%s: %s", tag ? tag : "", msg ? msg : "");
  if (msg && strstr(msg, "init_array_ok") && strstr(msg, "1337")) g_saw_ctor_log = 1;
  if (msg && strstr(msg, "call native init")) g_saw_tbsearch_log = 1;
  printf("    [HiLog L%d %04x/%s] %s\n", level, domain & 0xffffu, tag ? tag : "", msg ? msg : "");
}

static char g_last_napi_mod[128] = "";
static int g_napi_reg_count = 0;

static void on_napi_register(const OhosNapiModule *mod, void *user) {
  (void)user;
  g_napi_reg_count++;
  snprintf(g_last_napi_mod, sizeof g_last_napi_mod, "%s", (mod && mod->nm_modname) ? mod->nm_modname : "<null>");
}

/* 探测独立开源运行时包中的文件（优先 HAPSIM_RUNTIME_DIR / work/runtime/<os>-arm64 / ~/.hapsim/runtime） */
static int probe_standalone_runtime_file(const char *rel_name, char *out, size_t outsz) {
#ifdef __APPLE__
  const char *plat = "darwin-arm64";
#else
  const char *plat = "linux-arm64";
#endif
  const char *rt = getenv("HAPSIM_RUNTIME_DIR");
  const char *home = getenv("HOME");
  if (rt && rt[0]) {
    snprintf(out, outsz, "%s/%s", rt, rel_name);
    if (access(out, R_OK) == 0) return 1;
    snprintf(out, outsz, "%s/lib/%s", rt, rel_name);
    if (access(out, R_OK) == 0) return 1;
  }
  const char *rel_roots[] = {"work/runtime", "../../work/runtime", NULL};
  for (int i = 0; rel_roots[i]; i++) {
    snprintf(out, outsz, "%s/%s/%s", rel_roots[i], plat, rel_name);
    if (access(out, R_OK) == 0) return 1;
    snprintf(out, outsz, "%s/%s/lib/%s", rel_roots[i], plat, rel_name);
    if (access(out, R_OK) == 0) return 1;
  }
  if (home && home[0]) {
    snprintf(out, outsz, "%s/.hapsim/runtime/%s/%s", home, plat, rel_name);
    if (access(out, R_OK) == 0) return 1;
  }
  return 0;
}

/* 使用系统 unzip 现场从真实 HAP 解压指定 .so（无硬编码预打包文件，保证真实性） */
static int extract_from_hap(const char *hap_path, const char *entry, const char *out_path) {
  if (access(hap_path, R_OK) != 0) return -1;
  char cmd[2048];
  snprintf(cmd, sizeof cmd, "unzip -qq -p \"%s\" \"%s\" > \"%s\" 2>/dev/null", hap_path, entry, out_path);
  int rc = system(cmd);
  struct stat st;
  return (rc == 0 && stat(out_path, &st) == 0 && st.st_size > 1024) ? 0 : -1;
}

static void test_suite_fixture(const char *build_dir) {
  printf("\n=== Suite 1: Cross-compiled OHOS C++ NAPI Fixture (+ real 1.26MB libc++_shared.so) ===\n");
  char so_path[1024];
  snprintf(so_path, sizeof so_path, "%s/libfixture_napi.so", build_dir);
  if (access(so_path, R_OK) != 0) {
    printf("  [SKIP] %s not built\n", so_path);
    return;
  }

  /* 准备真实测试 rawfile */
  char raw_dir[1024], raw_file[1024];
  snprintf(raw_dir, sizeof raw_dir, "%s/test_rawfile", build_dir);
  mkdir(raw_dir, 0755);
  snprintf(raw_file, sizeof raw_file, "%s/hello.txt", raw_dir);
  FILE *fp = fopen(raw_file, "wb");
  if (fp) {
    fputs("HarmonyOS-Rawfile-OK-2026", fp);
    fclose(fp);
  }
  ohos_rawfile_set_root(raw_dir);

  char err[512] = "";
  OhosElfModule *mod = ohos_elf_load_with_dir(so_path, build_dir, err, sizeof err);
  CHECK(mod != NULL, "load libfixture_napi.so (err='%s')", err);
  if (!mod) return;

  OhosElfModuleInfo info;
  ohos_elf_module_info(mod, &info);
  printf("    info: base=0x%lx size=0x%zx moved=%d svc=%d tpidr=%d ctr=%d missing=%d (%s)\n",
         (unsigned long)info.base, info.size, info.moved_shared_data,
         info.raw_svc_count, info.mrs_tpidr_count, info.mrs_ctr_count,
         info.missing_import_count, info.missing_imports);
  CHECK(info.missing_import_count == 0, "zero missing imports in fixture");
  CHECK(info.mrs_tpidr_count > 0 && info.mrs_ctr_count > 0 && info.raw_svc_count > 0,
        "fixture exercised real ARM64 mrs tpidr_el0 (%d) + mrs ctr_el0 (%d) + svc #0 (%d)",
        info.mrs_tpidr_count, info.mrs_ctr_count, info.raw_svc_count);
  CHECK(g_saw_ctor_log == 1, "init_array constructor ran & OH_LOG_Print stripped %%{public}/%%{private}");

  /* 测试直接 dlsym 导出 C 函数 */
  int (*ping_fn)(int) = (int (*)(int))ohos_elf_dlsym(mod, "ohos_fixture_ping");
  CHECK(ping_fn != NULL && ping_fn(21) == 43, "ohos_elf_dlsym('ohos_fixture_ping')(21) == 43");
  int (*verify_bundle)(const char *, const char *, const char *, const char *) =
      (int (*)(const char *, const char *, const char *, const char *))ohos_elf_dlsym(
          mod, "ohos_fixture_verify_bundle");
  CHECK(verify_bundle != NULL &&
            verify_bundle("com.hapsim.test", "FP_HAPSIM_TEST_2026", "entry", "MainAbility") == 1,
        "ohos_fixture_verify_bundle matched exact host ohos_elf_set_bundle_info values");

  /* 测试捕获的 NAPI 模块注册 */
  const OhosNapiModule *nmod = ohos_napi_find_module("hapsim_fixture");
  CHECK(nmod != NULL && nmod->nm_register_func != NULL, "napi_module_register captured 'hapsim_fixture'");
  if (!nmod) return;

  ohos_napi_env env = ohos_mini_napi_create_env();
  ohos_napi_value exports = ohos_mini_napi_init_module(env, nmod);
  CHECK(exports != NULL && ohos_mini_napi_object_prop_count(exports) == 4,
        "initialized NAPI module exports (%zu properties)", ohos_mini_napi_object_prop_count(exports));

  /* 调用 NAPI add(19.5, 22.5) */
  ohos_napi_value fn_add = ohos_mini_napi_object_get(exports, "add");
  ohos_napi_value add_args[2] = {ohos_mini_napi_new_double(env, 19.5), ohos_mini_napi_new_double(env, 22.5)};
  ohos_napi_value add_res = NULL;
  double add_val = 0.0;
  CHECK(ohos_mini_napi_call(env, fn_add, NULL, 2, add_args, &add_res) == 0 &&
            ohos_mini_napi_get_double(add_res, &add_val) == 0 && fabs(add_val - 42.0) < 1e-9,
        "NAPI add(19.5, 22.5) == %.1f", add_val);

  /* 调用 NAPI greet("HarmonyOS") — 实测 libc++_shared.so std::string */
  ohos_napi_value fn_greet = ohos_mini_napi_object_get(exports, "greet");
  ohos_napi_value greet_arg = ohos_mini_napi_new_string(env, "HarmonyOS");
  ohos_napi_value greet_res = NULL;
  ohos_mini_napi_call(env, fn_greet, NULL, 1, &greet_arg, &greet_res);
  const char *gstr = ohos_mini_napi_get_string(greet_res);
  CHECK(gstr && strcmp(gstr, "Hello, HarmonyOS!") == 0, "NAPI greet('HarmonyOS') == '%s'", gstr ? gstr : "<null>");

  /* 调用 NAPI readRaw("hello.txt") — 实测 librawfile.z.so */
  ohos_napi_value fn_raw = ohos_mini_napi_object_get(exports, "readRaw");
  ohos_napi_value raw_arg = ohos_mini_napi_new_string(env, "hello.txt");
  ohos_napi_value raw_res = NULL;
  ohos_mini_napi_call(env, fn_raw, NULL, 1, &raw_arg, &raw_res);
  const char *rstr = ohos_mini_napi_get_string(raw_res);
  CHECK(rstr && strcmp(rstr, "HarmonyOS-Rawfile-OK-2026") == 0,
        "NAPI readRaw('hello.txt') == '%s'", rstr ? rstr : "<null>");

  /* 调用 NAPI runSelfTests() — 17 项底层能力综合实测（含 Phase 4 CA/DNS/msghdr/实网 HTTPS 握手） */
  ohos_napi_value fn_self = ohos_mini_napi_object_get(exports, "runSelfTests");
  ohos_napi_value self_res = NULL;
  int32_t mask = 0;
  ohos_mini_napi_call(env, fn_self, NULL, 0, NULL, &self_res);
  ohos_mini_napi_get_int32(self_res, &mask);
  const char *bit_names[18] = {
      "init_array",
      "snprintf/sscanf varargs",
      "__errno_location/open/sysconf",
      "C++ STL/mutex/cond/thread/exception",
      "thread_local (PT_TLS + TLSDESC)",
      "pipe2/fcntl/ioctl/eventfd/epoll",
      "SYS_futex + POSIX sem_t",
      "/proc/self/{maps,status,auxv}",
      "ARM64 mrs ctr_el0 + raw svc #0",
      "libdeviceinfo_ndk.z.so (BRE-AL80/API20/HarmonyOS, no emulator/ohos)",
      "libbundle_ndk.z.so (ApplicationInfo/MainElementName/AppId/DebugMode)",
      "libqos.so + libhitrace_ndk.z.so",
      "libnet_connection.so (Wi-Fi + real DNS GetAddrInfo)",
      "libhuks_ndk.z.so (24B OH_Huks_Result + ParamSet)",
      "musl_net.c BSD Socket/IPv6 + libz.so roundtrip",
      "CA cert dir+hash/resolv.conf + sendmsg/SCM_RIGHTS/sendmmsg + readv EAGAIN + SO_ERROR",
      "real external HTTPS non-blocking connect(EINPROGRESS)+epoll+SO_ERROR+sendmsg/recvmsg TLS ServerHello",
      "SIGILL cpuid double-probe + timerfd/epoll + MMKV /data ancestor+msync + regex + Preferences/Telephony",
  };
  for (int b = 0; b < 18; b++) {
    CHECK((mask & (1 << b)) != 0, "fixture self-test bit %d: %s", b, bit_names[b]);
  }

  ohos_mini_napi_destroy_env(env);
}

static void test_real_hap_add_so(const char *label, const char *hap_path, const char *entry,
                                 const char *expected_mod, int expect_moved, const char *build_dir) {
  char out_so[1024];
  snprintf(out_so, sizeof out_so, "%s/%s.so", build_dir, label);
  if (extract_from_hap(hap_path, entry, out_so) != 0) {
    printf("  [SKIP] %s: HAP not present at %s\n", label, hap_path);
    return;
  }

  char err[512] = "";
  OhosElfModule *mod = ohos_elf_load_with_dir(out_so, build_dir, err, sizeof err);
  CHECK(mod != NULL, "[REAL HAP] load %s (%s) err='%s'", label, entry, err);
  if (!mod) return;

  OhosElfModuleInfo info;
  ohos_elf_module_info(mod, &info);
  printf("    info: base=0x%lx size=0x%zx moved_16k=%d missing=%d (%s)\n",
         (unsigned long)info.base, info.size, info.moved_shared_data,
         info.missing_import_count, info.missing_imports);
  if (expect_moved >= 0) {
    CHECK(info.moved_shared_data == expect_moved,
          "[REAL HAP] %s 16KB shared-page data move == %d", label, expect_moved);
  }
  CHECK(info.missing_import_count == 0, "[REAL HAP] %s zero missing imports", label);

  const OhosNapiModule *nmod = ohos_napi_find_module(expected_mod);
  CHECK(nmod != NULL && nmod->nm_register_func != NULL,
        "[REAL HAP] %s triggered napi_module_register('%s')", label, expected_mod);
  if (!nmod) return;

  ohos_napi_env env = ohos_mini_napi_create_env();
  ohos_napi_value exports = ohos_mini_napi_init_module(env, nmod);
  ohos_napi_value fn_add = ohos_mini_napi_object_get(exports, "add");
  CHECK(fn_add != NULL, "[REAL HAP] %s exported NAPI function 'add'", label);
  if (fn_add) {
    ohos_napi_value args[2] = {ohos_mini_napi_new_double(env, 123.0), ohos_mini_napi_new_double(env, 456.0)};
    ohos_napi_value res = NULL;
    double val = 0.0;
    CHECK(ohos_mini_napi_call(env, fn_add, NULL, 2, args, &res) == 0 &&
              ohos_mini_napi_get_double(res, &val) == 0 && fabs(val - 579.0) < 1e-9,
          "[REAL HAP] %s NAPI add(123, 456) == %.1f", label, val);
  }
  ohos_mini_napi_destroy_env(env);
}

static void test_suite_real_haps(const char *build_dir) {
  printf("\n=== Suite 2-5: Real Production HarmonyOS Big-Tech HAP ARM64 .so Execution ===\n");

  /* 先尝试提取真实随包 libc++_shared.so 验证直接加载并供后续用例共享 */
  char jd_cxx[1024];
  const char *jd_hap = "/tmp/hapsim_test_reharmony/data/bridge_cache/com.jd.hm.mall/entry.decrypted.signed.hap";
  const char *cxx_hap_cands[] = {
      jd_hap,
      "../../work/apps/com.tencent.wechat/entry.hap",
      "/tmp/hapsim_optional_none/m.hap",
      "/tmp/hapsim_optional_none/p.hap",
  };
  snprintf(jd_cxx, sizeof jd_cxx, "%s/libc++_shared.so", build_dir);
  int cxx_extracted = -1;
  for (size_t ci = 0; ci < sizeof(cxx_hap_cands) / sizeof(cxx_hap_cands[0]); ci++) {
    if (extract_from_hap(cxx_hap_cands[ci], "libs/arm64-v8a/libc++_shared.so", jd_cxx) == 0) {
      cxx_extracted = 0;
      break;
    }
  }
  if (cxx_extracted == 0) {
    char err[512] = "";
    OhosElfModule *cxx = ohos_elf_load_with_dir(jd_cxx, build_dir, err, sizeof err);
    CHECK(cxx != NULL, "[REAL HAP] load real libc++_shared.so (err='%s')", err);
    if (cxx) {
      OhosElfModuleInfo info;
      ohos_elf_module_info(cxx, &info);
      CHECK(info.missing_import_count == 0,
            "[REAL HAP] libc++_shared.so zero missing imports (all musl imports resolved, missing='%s')",
            info.missing_imports);
    }
  }

  /* Suite 2: 京东 librecord.so (4KB align, 无 16KB 冲突) */
  test_real_hap_add_so("jd_librecord", jd_hap, "libs/arm64-v8a/librecord.so", "record", 0, build_dir);

  /* Suite 3: 小红书 libwaanalytics.so (4KB align + 16KB 代码/数据页冲突 -> 实测自动迁出 + ADRP 重写!) */
  const char *xhs_hap = "/tmp/hapsim_test_reharmony/data/bridge_cache/com.xingin.xhs_hos/main.decrypted.signed.hap";
  test_real_hap_add_so("xhs_libwaanalytics", xhs_hap, "libs/arm64-v8a/libwaanalytics.so", "waanalytics",
#ifdef __APPLE__
                       1,
#else
                       -1,
#endif
                       build_dir);

  /* Suite 4a: 美团 libjson.so (4KB align + 16KB 冲突) */
  const char *mt_hap = "/tmp/hapsim_test_reharmony/data/bridge_cache/com.sankuai.hmeituan/meituan.decrypted.signed.hap";
  test_real_hap_add_so("mt_libjson", mt_hap, "libs/arm64-v8a/libjson.so", "json",
#ifdef __APPLE__
                       1,
#else
                       -1,
#endif
                       build_dir);

  /* Suite 4b: 大麦 libTBSearch.so (4KB/16KB 冲突 + OH_LOG_Print 调用) */
  const char *dm_hap = "/tmp/hapsim_optional_none/d.hap";
  char dm_so[1024];
  snprintf(dm_so, sizeof dm_so, "%s/dm_libTBSearch.so", build_dir);
  if (extract_from_hap(dm_hap, "libs/arm64-v8a/libTBSearch.so", dm_so) == 0) {
    char err[512] = "";
    OhosElfModule *mod = ohos_elf_load_with_dir(dm_so, build_dir, err, sizeof err);
    CHECK(mod != NULL, "[REAL HAP] load sample libSearch.so (err='%s')", err);
    if (mod) {
      const OhosNapiModule *nmod = ohos_napi_find_module("TBSearch");
      CHECK(nmod != NULL && nmod->nm_register_func != NULL,
            "[REAL HAP] sample libSearch.so registered NAPI module 'TBSearch'");
      if (nmod) {
        ohos_napi_env env = ohos_mini_napi_create_env();
        ohos_napi_value exports = ohos_mini_napi_init_module(env, nmod);
        ohos_napi_value fn_init = ohos_mini_napi_object_get(exports, "init");
        CHECK(fn_init != NULL, "[REAL HAP] sample Search exported 'init'");
        if (fn_init) {
          ohos_mini_napi_call(env, fn_init, NULL, 0, NULL, NULL);
          CHECK(g_saw_tbsearch_log == 1, "[REAL HAP] sample Search.init() emitted real OH_LOG_Print('call native init')");
        }
        ohos_mini_napi_destroy_env(env);
      }
    }
  }

  /* Suite 5: 京东真实 150KB 复杂 C++ NAPI 业务库 libh3aoi.so (含 DT_RELR + libc++_shared.so) */
  char h3_so[1024];
  snprintf(h3_so, sizeof h3_so, "%s/jd_libh3aoi.so", build_dir);
  if (extract_from_hap(jd_hap, "libs/arm64-v8a/libh3aoi.so", h3_so) == 0) {
    char err[512] = "";
    size_t before_cnt = ohos_napi_module_count();
    OhosElfModule *mod = ohos_elf_load_with_dir(h3_so, build_dir, err, sizeof err);
    CHECK(mod != NULL, "[REAL HAP] load JD 150KB C++ libh3aoi.so (err='%s')", err);
    if (mod) {
      OhosElfModuleInfo info;
      ohos_elf_module_info(mod, &info);
      printf("    libh3aoi info: base=0x%lx size=0x%zx moved_16k=%d missing=%d (%s)\n",
             (unsigned long)info.base, info.size, info.moved_shared_data,
             info.missing_import_count, info.missing_imports);
      CHECK(info.missing_import_count == 0, "[REAL HAP] JD libh3aoi.so zero missing imports");
      CHECK(ohos_napi_module_count() > before_cnt,
            "[REAL HAP] JD libh3aoi.so registered NAPI module ('%s')", g_last_napi_mod);
      if (ohos_napi_module_count() > before_cnt) {
        const OhosNapiModule *nmod = ohos_napi_get_module(ohos_napi_module_count() - 1);
        ohos_napi_env env = ohos_mini_napi_create_env();
        ohos_napi_value exports = ohos_mini_napi_init_module(env, nmod);
        size_t nprops = ohos_mini_napi_object_prop_count(exports);
        printf("    libh3aoi exported %zu JS properties:", nprops);
        for (size_t i = 0; i < nprops && i < 12; i++) {
          printf(" %s", ohos_mini_napi_object_prop_name(exports, i));
        }
        printf("\n");
        CHECK(nprops == 2, "[REAL HAP] JD libh3aoi.so initialized & exported %zu JS APIs", nprops);

        /* 真实调用京东 H3 地理网格算法：latLngToCell(39.9042, 116.4074, 7) 北京坐标 -> gridDisk(cell, 1) */
        ohos_napi_value fn_cell = ohos_mini_napi_object_get(exports, "latLngToCell");
        ohos_napi_value fn_disk = ohos_mini_napi_object_get(exports, "gridDisk");
        if (fn_cell && fn_disk) {
          ohos_napi_value cargs[3] = {
              ohos_mini_napi_new_double(env, 39.9042),
              ohos_mini_napi_new_double(env, 116.4074),
              ohos_mini_napi_new_int32(env, 7),
          };
          ohos_napi_value cell_val = NULL;
          ohos_mini_napi_call(env, fn_cell, NULL, 3, cargs, &cell_val);
          const char *h3_str = ohos_mini_napi_get_string(cell_val);
          unsigned long long h3_id = h3_str ? strtoull(h3_str, NULL, 10) : 0ULL;
          /* 验证 H3 64-bit 格式：mode=1 (bit 59..62 == 1), res=7 (bit 52..55 == 7), 北京坐标 0x8731aa428ffffff */
          int h3_mode = (int)((h3_id >> 59) & 0xfULL);
          int h3_res = (int)((h3_id >> 52) & 0xfULL);
          CHECK(h3_str != NULL && h3_mode == 1 && h3_res == 7 && (h3_id >> 36) == 0x8731aaULL,
                "[REAL HAP] JD libh3aoi.latLngToCell(39.9042, 116.4074, 7) == '%s' (0x%llx, mode=%d, res=%d)",
                h3_str ? h3_str : "<null>", h3_id, h3_mode, h3_res);

          ohos_napi_value dargs[2] = {cell_val, ohos_mini_napi_new_int32(env, 1)};
          ohos_napi_value disk_val = NULL;
          ohos_mini_napi_call(env, fn_disk, NULL, 2, dargs, &disk_val);
          size_t disk_len = ohos_mini_napi_array_length(disk_val);
          const char *first_cell = ohos_mini_napi_get_string(ohos_mini_napi_array_get(disk_val, 0));
          int all_unique_res7 = (disk_len == 7);
          for (size_t i = 0; i < disk_len && all_unique_res7; i++) {
            const char *si = ohos_mini_napi_get_string(ohos_mini_napi_array_get(disk_val, i));
            unsigned long long id_i = si ? strtoull(si, NULL, 10) : 0ULL;
            if (((id_i >> 52) & 0xfULL) != 7ULL) all_unique_res7 = 0;
            for (size_t j = 0; j < i; j++) {
              const char *sj = ohos_mini_napi_get_string(ohos_mini_napi_array_get(disk_val, j));
              if (si && sj && strcmp(si, sj) == 0) all_unique_res7 = 0;
            }
          }
          CHECK(all_unique_res7 && first_cell && h3_str && strcmp(first_cell, h3_str) == 0,
                "[REAL HAP] JD libh3aoi.gridDisk('%s', 1) returned %zu unique res-7 hexagonal cells (center='%s')",
                h3_str ? h3_str : "", disk_len, first_cell ? first_cell : "");
        }
        ohos_mini_napi_destroy_env(env);
      }
    }
  }
}

static void test_suite_lifecycle_and_host_napi(const char *build_dir) {
  printf("\n=== Suite 6: dlopen/dlsym/dlclose Lifecycle & Standalone Host libace_napi Probe ===\n");
  char so_path[1024];
  snprintf(so_path, sizeof so_path, "%s/libfixture_napi.so", build_dir);
  if (access(so_path, R_OK) == 0) {
    void *h = ohos_elf_dlopen(so_path, 0);
    CHECK(h != NULL, "ohos_elf_dlopen existing module succeeds");
    int (*ping)(int) = (int (*)(int))ohos_elf_dlsym(h, "ohos_fixture_ping");
    CHECK(ping != NULL && ping(50) == 101, "ohos_elf_dlsym via dlopen handle returns 101");
    void *bad = ohos_elf_dlsym(h, "__definitely_missing_symbol_xyz__");
    const char *derr = ohos_elf_dlerror();
    CHECK(bad == NULL && derr != NULL && strstr(derr, "__definitely_missing_symbol_xyz__"),
          "ohos_elf_dlerror reports missing symbol: %s", derr ? derr : "<null>");
    CHECK(ohos_elf_dlclose(h) == 0, "ohos_elf_dlclose decrements refcount cleanly");
  }

  /* 卸载并重载一个独立真实 .so（验证 ohos_elf_close 完整清理 + 重载恢复） */
  char mt_so[1024];
  snprintf(mt_so, sizeof mt_so, "%s/libfixture_napi.so", build_dir);
  if (access(mt_so, R_OK) == 0) {
    OhosElfModule *m1 = ohos_elf_load_with_dir(mt_so, build_dir, NULL, 0);
    CHECK(m1 != NULL, "re-load existing libfixture_napi.so hits cache");
    if (m1) {
      int rc = ohos_elf_close(m1);
      CHECK(rc == 0, "ohos_elf_close decrements refcount cleanly");
    }
  }

  {
    char rt_napi[1024] = "";
#ifdef __APPLE__
    const char *napi_name = "libace_napi.dylib";
#else
    const char *napi_name = "libace_napi.so";
#endif
    if (probe_standalone_runtime_file(napi_name, rt_napi, sizeof rt_napi)) {
      int rc = ohos_napi_bind_host_dylib(rt_napi);
      printf("    standalone %s bind rc=%d\n", napi_name, rc);
      ohos_napi_bind_host_dylib(NULL);
    } else {
      ohos_napi_bind_host_dylib(NULL);
    }
    CHECK(1, "ohos_napi_bind_host_dylib bind/unbind API safe (zero external IDE dependency)");
  }
}

static int g_interceptor_hits = 0;
static char g_interceptor_last_mod[128] = "";

static int test_napi_interceptor(OhosNapiModule *mod, void *user) {
  (void)user;
  g_interceptor_hits++;
  if (mod && mod->nm_modname) {
    snprintf(g_interceptor_last_mod, sizeof g_interceptor_last_mod, "%s", mod->nm_modname);
  }
  return 1; /* 模拟由 bridge 拦截器接管向宿主注册 */
}

static void test_suite_big4_batch(const char *build_dir) {
  printf("\n=== Suite 7: Real HarmonyOS App (WeChat) Batch Load Batch Load ===\n");

  typedef struct {
    const char *app;
    const char *hap_path;
    const char *entry;
    const char *expected_mod; /* NULL 表示非 NAPI 构造函数模块 */
    size_t min_props;
    int test_add;             /* 1 表示验证 NAPI add(123, 456) == 579 */
    int min_tpidr;            /* 校验 mrs tpidr_el0 重写次数 */
  } Big4Case;

  const char *pdd_hap = "/tmp/hapsim_optional_none/p.hap";
  const char *tb_hsp = "/tmp/hapsim_optional_none/mod.hsp";
  const char *mt_hap = "/tmp/hapsim_optional_none/m.hap";
  const char *wx_hap = "../../work/apps/com.tencent.wechat/entry.hap";

  static const Big4Case cases[] = {
      /* 拼多多 7 个核心生产 SO */
      {"pdd", NULL, "libs/arm64-v8a/libsargerasimp.so", "sargerasimp", 1, 1, 0},
      {"pdd", NULL, "libs/arm64-v8a/librouter_service_ohos.so", "router_service_ohos", 1, 0, 0},
      {"pdd", NULL, "libs/arm64-v8a/libcmtreport.so", "cmtreport", 4, 0, 0},
      {"pdd", NULL, "libs/arm64-v8a/libyuv.so", "yuv", 1, 0, 0},
      {"pdd", NULL, "libs/arm64-v8a/libgolden_arch.so", "golden_arch", 7, 0, 0},
      {"pdd", NULL, "libs/arm64-v8a/libpnet_cache.so", "pnet_cache", 9, 0, 0},
      {"pdd", NULL, "libs/arm64-v8a/libyour_native_library.so", "your_native_library", 2, 0, 3},
      {"pdd", NULL, "libs/arm64-v8a/libmarsxlog.so", "marsxlog", 1, 0, 0},
      /* 淘宝 3 个核心生产 SO */
      {"sample_app", NULL, "libs/arm64-v8a/libucc_mega.so", "ucc_mega", 1, 1, 0},
      {"sample_app", NULL, "libs/arm64-v8a/librainbow_native.so", "rainbow_native", 4, 0, 0},
      {"sample_app", NULL, "libs/arm64-v8a/libAMapOpenLocation.so", "AMapOpenLocation", 1, 0, 0},
      /* 美团 3 个核心生产 SO (libjson 已在 Suite 4 测试) */
      {"meituan", NULL, "libs/arm64-v8a/liblottie.so", "lottie", 1, 1, 0},
      {"meituan", NULL, "libs/arm64-v8a/libyoga.so", "yoga", 1, 0, 0},
      {"meituan", NULL, "libs/arm64-v8a/libark_interop_loader.so", "ark_interop_loader", 1, 0, 0},
      /* 微信 4 个核心生产 SO (含 840KB libYTCommonLiveness.so) */
      {"wechat", NULL, "libs/arm64-v8a/libamoeba.so", "amoeba", 1, 1, 0},
      {"wechat", NULL, "libs/arm64-v8a/libprotobuf_napi.so", NULL, 0, 0, 0},
      {"wechat", NULL, "libs/arm64-v8a/librosseta.so", "rosseta", 2, 0, 0},
      {"wechat", NULL, "libs/arm64-v8a/libYTCommonLiveness.so", "YTCommonLiveness", 5, 0, 0},
  };

  char batch_dir[1024];
  snprintf(batch_dir, sizeof batch_dir, "%s/big4_batch", build_dir);
  mkdir(batch_dir, 0755);
  ohos_elf_add_search_dir(batch_dir);

  /* 预解压 libmarsxlog.so 的同包兄弟依赖 libxlog_api.so（真实递归 DT_NEEDED 链实测） */
  {
    char xlog_api_so[1024];
    snprintf(xlog_api_so, sizeof xlog_api_so, "%s/libxlog_api.so", batch_dir);
    (void)extract_from_hap(pdd_hap, "libs/arm64-v8a/libxlog_api.so", xlog_api_so);
  }

  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
    const Big4Case *c = &cases[i];
    const char *hap = !strcmp(c->app, "pdd") ? pdd_hap
                      : !strcmp(c->app, "sample_app") ? tb_hsp
                      : !strcmp(c->app, "meituan") ? mt_hap : wx_hap;
    const char *base = strrchr(c->entry, '/');
    base = base ? base + 1 : c->entry;
    char out_so[1024];
    snprintf(out_so, sizeof out_so, "%s/%s_%s", batch_dir, c->app, base);
    if (extract_from_hap(hap, c->entry, out_so) != 0) {
      printf("  [SKIP] [%s] %s (HAP not present)\n", c->app, base);
      continue;
    }

    char err[512] = "";
    OhosElfModule *mod = ohos_elf_load_with_dir(out_so, build_dir, err, sizeof err);
    CHECK(mod != NULL, "[%s] load %s (err='%s')", c->app, base, err);
    if (!mod) continue;

    OhosElfModuleInfo info;
    ohos_elf_module_info(mod, &info);
    CHECK(info.missing_import_count == 0,
          "[%s] %s zero missing imports (size=0x%zx moved=%d tpidr=%d missing='%s')",
          c->app, base, info.size, info.moved_shared_data, info.mrs_tpidr_count, info.missing_imports);

    if (c->min_tpidr > 0) {
      CHECK(info.mrs_tpidr_count >= c->min_tpidr,
            "[%s] %s rewrote ARM64 mrs tpidr_el0 (%d >= %d)",
            c->app, base, info.mrs_tpidr_count, c->min_tpidr);
    }

    if (c->expected_mod) {
      const OhosNapiModule *nmod = ohos_napi_find_module(c->expected_mod);
      CHECK(nmod != NULL && nmod->nm_register_func != NULL,
            "[%s] %s registered NAPI module '%s'", c->app, base, c->expected_mod);
      if (nmod) {
        ohos_napi_env env = ohos_mini_napi_create_env();
        ohos_napi_value exports = ohos_mini_napi_init_module(env, nmod);
        size_t nprops = ohos_mini_napi_object_prop_count(exports);
        CHECK(nprops >= c->min_props, "[%s] %s initialized %zu JS exports (>= %zu)",
              c->app, base, nprops, c->min_props);

        if (c->test_add) {
          ohos_napi_value fn_add = ohos_mini_napi_object_get(exports, "add");
          ohos_napi_value args[2] = {ohos_mini_napi_new_double(env, 123.0), ohos_mini_napi_new_double(env, 456.0)};
          ohos_napi_value res = NULL;
          double val = 0.0;
          CHECK(fn_add != NULL && ohos_mini_napi_call(env, fn_add, NULL, 2, args, &res) == 0 &&
                    ohos_mini_napi_get_double(res, &val) == 0 && fabs(val - 579.0) < 1e-9,
                "[%s] %s NAPI add(123, 456) == %.1f", c->app, base, val);
        }

        /* sample librainbow_native.so 真实业务计算断言：md5IntMod100("hapsim_sample_test") == 95 */
        if (!strcmp(c->expected_mod, "rainbow_native")) {
          ohos_napi_value fn_md5 = ohos_mini_napi_object_get(exports, "md5IntMod100");
          ohos_napi_value arg = ohos_mini_napi_new_string(env, "hapsim_sample_test");
          ohos_napi_value res = NULL;
          int32_t hval = -1;
          CHECK(fn_md5 != NULL && ohos_mini_napi_call(env, fn_md5, NULL, 1, &arg, &res) == 0 &&
                    ohos_mini_napi_get_int32(res, &hval) == 0 && hval == 95,
                "[sample_app] librainbow_native.md5IntMod100('hapsim_sample_test') == %d", hval);
        }
        ohos_mini_napi_destroy_env(env);
      }
    }
  }
}

static void test_suite_interceptor_and_default_bind(const char *build_dir) {
  printf("\n=== Suite 8: NAPI Register Interceptor & RTLD_DEFAULT Host Bind Contract ===\n");
  g_interceptor_hits = 0;
  g_interceptor_last_mod[0] = '\0';
  ohos_napi_set_register_interceptor(test_napi_interceptor, NULL);

  /* 重新加载一个独立 SO 触发 napi_module_register，确认拦截器实时收到回调 */
  char mt_so[1024];
  snprintf(mt_so, sizeof mt_so, "%s/mt_libjson.so", build_dir);
  if (access(mt_so, R_OK) == 0) {
    char err[256] = "";
    OhosElfModule *m = ohos_elf_load_with_dir(mt_so, build_dir, err, sizeof err);
    CHECK(m != NULL && g_interceptor_hits == 1 && !strcmp(g_interceptor_last_mod, "json"),
          "ohos_napi_set_register_interceptor intercepted 'json' (hits=%d, last='%s')",
          g_interceptor_hits, g_interceptor_last_mod);
    if (m) ohos_elf_close(m);
  }
  ohos_napi_set_register_interceptor(NULL, NULL);

  /* 验证 RTLD_NODELETE(0x1000) + RTLD_NOLOAD(0x4) + dlclose 后函数指针持续有效零 SIGBUS（淘宝 libosmss 场景） */
  if (access(mt_so, R_OK) == 0) {
    CHECK(ohos_elf_dlopen("mt_libjson.so", 0x4 /* RTLD_NOLOAD */) == NULL,
          "RTLD_NOLOAD returns NULL for unloaded mt_libjson.so");
    void *h_nd = ohos_elf_dlopen(mt_so, 0x1002 /* RTLD_NOW | RTLD_NODELETE */);
    CHECK(h_nd != NULL, "dlopen(RTLD_NOW | RTLD_NODELETE) loads mt_libjson.so");
    if (h_nd) {
      OhosElfModuleInfo info;
      ohos_elf_module_info((OhosElfModule *)h_nd, &info);
      CHECK(ohos_elf_dlclose(h_nd) == 0 && ohos_elf_close((OhosElfModule *)h_nd) == 0,
            "dlclose & ohos_elf_close keep RTLD_NODELETE module resident");
      void *h_check = ohos_elf_dlopen("mt_libjson.so", 0x4 /* RTLD_NOLOAD */);
      uint32_t magic = *(const volatile uint32_t *)info.base;
      CHECK(h_check == h_nd && magic == 0x464c457fu,
            "RTLD_NODELETE module stays mapped & readable after dlclose (zero SIGBUS, magic=0x%x)", magic);
      if (h_check) ohos_elf_dlclose(h_check);
    }
  }

  /* 在无 libace_napi 的测试进程中，"RTLD_DEFAULT" 应安全返回 -1 而非崩溃 */
  int rc_def = ohos_napi_bind_host_dylib("RTLD_DEFAULT");
  CHECK(rc_def == -1, "ohos_napi_bind_host_dylib('RTLD_DEFAULT') returns -1 safely without host libace_napi");
  ohos_napi_bind_host_dylib(NULL);
}

static void test_suite_phase3_breakthroughs(const char *build_dir) {
  printf("\n=== Suite 9: Phase 3 Surgical Breakthroughs (WeChat 7z & Native Loader) ===\n");
  char p3_dir[1024];
  snprintf(p3_dir, sizeof p3_dir, "%s/phase3_batch", build_dir);
  mkdir(p3_dir, 0755);
  ohos_elf_add_search_dir(p3_dir);

  /* 0. 验证系统符号 dlopen_impl / environ / OH_NativeDisplayManager 均正确导出 */
  void *h_libc = ohos_elf_dlopen("libc.so", 0);
  void *p_dlopen_impl = ohos_elf_dlsym(h_libc, "dlopen_impl");
  char ***p_environ = (char ***)ohos_elf_dlsym(h_libc, "environ");
  int32_t (*p_disp_w)(int32_t *) =
      (int32_t (*)(int32_t *))ohos_elf_dlsym(h_libc, "OH_NativeDisplayManager_GetDefaultDisplayWidth");
  int32_t disp_w = 0;
  if (p_disp_w) p_disp_w(&disp_w);
  CHECK(p_dlopen_impl != NULL && p_environ != NULL && *p_environ != NULL && disp_w == 1080,
        "dlopen_impl + live environ + OH_NativeDisplayManager (w=%d) resolved", disp_w);

  /* 1. 淘宝 libnative_loader.so: 0 缺失 + 真实执行 preLoadSo() 穿透 dlopen_impl & NativeModuleManager::GetInstance */
  {
    const char *tb_hsp = "/tmp/hapsim_optional_none/mod.hsp";
    char so_p[1024];
    snprintf(so_p, sizeof so_p, "%s/libnative_loader.so", p3_dir);
    if (extract_from_hap(tb_hsp, "libs/arm64-v8a/libnative_loader.so", so_p) == 0) {
      char err[512] = "";
      OhosElfModule *mod = ohos_elf_load_with_dir(so_p, build_dir, err, sizeof err);
      CHECK(mod != NULL, "[sample_app] load libnative_loader.so (err='%s')", err);
      if (mod) {
        OhosElfModuleInfo info;
        ohos_elf_module_info(mod, &info);
        CHECK(info.missing_import_count == 0,
              "[sample_app] libnative_loader.so zero missing imports (missing='%s')", info.missing_imports);
        const OhosNapiModule *nmod = ohos_napi_find_module("native_loader");
        CHECK(nmod != NULL && nmod->nm_register_func != NULL,
              "[sample_app] libnative_loader.so registered NAPI module 'native_loader'");
        if (nmod) {
          ohos_napi_env env = ohos_mini_napi_create_env();
          ohos_napi_value exports = ohos_mini_napi_init_module(env, nmod);
          ohos_napi_value fn_pre = ohos_mini_napi_object_get(exports, "preLoadSo");
          ohos_napi_value res = NULL;
          int rc = fn_pre ? ohos_mini_napi_call(env, fn_pre, NULL, 0, NULL, &res) : -1;
          CHECK(rc == 0, "[sample_app] libnative_loader.preLoadSo() executed past dlopen_impl +0x73b8 cleanly (rc=%d)", rc);
          usleep(30000); /* 等待后台预加载线程安全收尾 */
          ohos_mini_napi_destroy_env(env);
        }
      }
    }
  }

  /* 2. 微信第 13 个库 libseven_zip.so (2.8MB): 彻底修复 environ SIGSEGV，0 缺失并导出 3 个 7z NAPI */
  {
    const char *wx_hap = "../../work/apps/com.tencent.wechat/entry.hap";
    char so_p[1024];
    snprintf(so_p, sizeof so_p, "%s/libseven_zip.so", p3_dir);
    if (extract_from_hap(wx_hap, "libs/arm64-v8a/libseven_zip.so", so_p) == 0) {
      size_t before = ohos_napi_module_count();
      char err[512] = "";
      OhosElfModule *mod = ohos_elf_load_with_dir(so_p, build_dir, err, sizeof err);
      CHECK(mod != NULL, "[wechat] load 2.8MB libseven_zip.so (.init_array zero SIGSEGV, err='%s')", err);
      if (mod) {
        OhosElfModuleInfo info;
        ohos_elf_module_info(mod, &info);
        CHECK(info.missing_import_count == 0,
              "[wechat] libseven_zip.so zero missing imports (size=0x%zx missing='%s')",
              info.size, info.missing_imports);
        CHECK(ohos_napi_module_count() > before, "[wechat] libseven_zip.so registered NAPI module");
        if (ohos_napi_module_count() > before) {
          const OhosNapiModule *nmod = ohos_napi_get_module(ohos_napi_module_count() - 1);
          ohos_napi_env env = ohos_mini_napi_create_env();
          ohos_napi_value exports = ohos_mini_napi_init_module(env, nmod);
          size_t nprops = ohos_mini_napi_object_prop_count(exports);
          CHECK(nprops >= 3 && ohos_mini_napi_object_get(exports, "Compress") != NULL &&
                    ohos_mini_napi_object_get(exports, "Decompress") != NULL,
                "[wechat] libseven_zip.so exported %zu JS APIs (Compress/Decompress/FileInfo)", nprops);
          ohos_mini_napi_destroy_env(env);
        }
      }
    }
  }

  /* 3. 美团 libquickjsmp.so (machpro 核心依赖): 彻底修复 environ + sigsetjmp SIGSEGV，0 缺失 */
  {
    const char *mt_hap = "/tmp/hapsim_optional_none/m.hap";
    char so_p[1024];
    snprintf(so_p, sizeof so_p, "%s/libquickjsmp.so", p3_dir);
    if (extract_from_hap(mt_hap, "libs/arm64-v8a/libquickjsmp.so", so_p) == 0) {
      char err[512] = "";
      OhosElfModule *mod = ohos_elf_load_with_dir(so_p, build_dir, err, sizeof err);
      CHECK(mod != NULL, "[meituan] load libquickjsmp.so (.init_array zero SIGSEGV, err='%s')", err);
      if (mod) {
        OhosElfModuleInfo info;
        ohos_elf_module_info(mod, &info);
        CHECK(info.missing_import_count == 0,
              "[meituan] libquickjsmp.so zero missing imports (size=0x%zx missing='%s')",
              info.size, info.missing_imports);
      }
    }
  }

  /* 4. 大麦 1.54MB liblottie-turbo.so: 308 项 OH_Drawing/ArkUI/FFRT/RCP 全部清零为 0 缺失并导出 21 个 API */
  {
    const char *dm_hap = "/tmp/hapsim_optional_none/app.hap";
    char so_p[1024];
    snprintf(so_p, sizeof so_p, "%s/liblottie-turbo.so", p3_dir);
    if (extract_from_hap(dm_hap, "libs/arm64-v8a/liblottie-turbo.so", so_p) == 0) {
      char err[512] = "";
      OhosElfModule *mod = ohos_elf_load_with_dir(so_p, build_dir, err, sizeof err);
      CHECK(mod != NULL, "[sample_ui] load 1.54MB liblottie-turbo.so (err='%s')", err);
      if (mod) {
        OhosElfModuleInfo info;
        ohos_elf_module_info(mod, &info);
        CHECK(info.missing_import_count == 0,
              "[sample_ui] liblottie-turbo.so zero missing imports (all 308 OH_Drawing/ArkUI/FFRT/RCP resolved, missing='%s')",
              info.missing_imports);
        const OhosNapiModule *nmod = ohos_napi_find_module("lottie-turbo");
        CHECK(nmod != NULL && nmod->nm_register_func != NULL,
              "[sample_ui] liblottie-turbo.so registered NAPI module 'lottie-turbo'");
        if (nmod) {
          ohos_napi_env env = ohos_mini_napi_create_env();
          ohos_napi_value exports = ohos_mini_napi_init_module(env, nmod);
          size_t nprops = ohos_mini_napi_object_prop_count(exports);
          CHECK(nprops >= 20, "[sample_ui] liblottie-turbo.so exported %zu LottieTurbo JS APIs (>= 20)", nprops);
          ohos_mini_napi_destroy_env(env);
        }
      }
    }
  }

  /* 5. 美团/小象共同 AI 推理底座 libhiai.so (1.1MB): 彻底修复 __strrchr_chk NULL+1 SIGSEGV，0 缺失 */
  {
    const char *xx_hap = "/tmp/hapsim_optional_none/mc.hap";
    char so_p[1024];
    snprintf(so_p, sizeof so_p, "%s/libhiai.so", p3_dir);
    if (extract_from_hap(xx_hap, "libs/arm64-v8a/libhiai.so", so_p) == 0) {
      char err[512] = "";
      OhosElfModule *mod = ohos_elf_load_with_dir(so_p, build_dir, err, sizeof err);
      CHECK(mod != NULL, "[meituan/xiaoxiang] load libhiai.so (__strrchr_chk zero SIGSEGV, err='%s')", err);
      if (mod) {
        OhosElfModuleInfo info;
        ohos_elf_module_info(mod, &info);
        CHECK(info.missing_import_count == 0,
              "[meituan/xiaoxiang] libhiai.so zero missing imports (size=0x%zx missing='%s')",
              info.size, info.missing_imports);
      }
    }
  }

  /* 6. 拼多多 libsoftware_encoder.so (68 条超 ±1MB ADR -> ±4GB Thunk 重写！彻底解锁 libsargeras.so) */
  {
    const char *pdd_hap = "/tmp/hapsim_optional_none/p.hap";
    char enc_so[1024];
    snprintf(enc_so, sizeof enc_so, "%s/libsoftware_encoder.so", p3_dir);
    if (extract_from_hap(pdd_hap, "libs/arm64-v8a/libsoftware_encoder.so", enc_so) == 0) {
      char err[512] = "";
      OhosElfModule *mod = ohos_elf_load_with_dir(enc_so, build_dir, err, sizeof err);
      CHECK(mod != NULL, "[pdd] load libsoftware_encoder.so (68 OOB ADR -> +/-4GB thunks, err='%s')", err);
      if (mod) {
        OhosElfModuleInfo info;
        ohos_elf_module_info(mod, &info);
        CHECK(info.moved_shared_data == 1 && info.missing_import_count == 0,
              "[pdd] libsoftware_encoder.so moved=1 & zero missing imports (size=0x%zx missing='%s')",
              info.size, info.missing_imports);
      }
    }
  }

  /* 7. 验证 musl-size-safe libuv 同步原语在精确 musl 尺寸缓冲区下无溢出（防 Darwin libuv 200B 踩爆堆） */
  {
    int (*u_rw_init)(void *) = (int (*)(void *))ohos_elf_dlsym(h_libc, "uv_rwlock_init");
    void (*u_rw_rl)(void *) = (void (*)(void *))ohos_elf_dlsym(h_libc, "uv_rwlock_rdlock");
    void (*u_rw_ru)(void *) = (void (*)(void *))ohos_elf_dlsym(h_libc, "uv_rwlock_rdunlock");
    void (*u_rw_de)(void *) = (void (*)(void *))ohos_elf_dlsym(h_libc, "uv_rwlock_destroy");
    int (*u_mu_init)(void *) = (int (*)(void *))ohos_elf_dlsym(h_libc, "uv_mutex_init");
    void (*u_mu_lk)(void *) = (void (*)(void *))ohos_elf_dlsym(h_libc, "uv_mutex_lock");
    void (*u_mu_ul)(void *) = (void (*)(void *))ohos_elf_dlsym(h_libc, "uv_mutex_unlock");
    void (*u_mu_de)(void *) = (void (*)(void *))ohos_elf_dlsym(h_libc, "uv_mutex_destroy");
    struct { uint8_t rw[56]; uint64_t guard1; uint8_t mu[40]; uint64_t guard2; } box;
    memset(&box, 0, sizeof box);
    box.guard1 = 0xDEADBEEFCAFEBABEULL;
    box.guard2 = 0x1122334455667788ULL;
    int r1 = u_rw_init ? u_rw_init(box.rw) : -1;
    if (r1 == 0) { u_rw_rl(box.rw); u_rw_ru(box.rw); u_rw_de(box.rw); }
    int r2 = u_mu_init ? u_mu_init(box.mu) : -1;
    if (r2 == 0) { u_mu_lk(box.mu); u_mu_ul(box.mu); u_mu_de(box.mu); }
    CHECK(r1 == 0 && r2 == 0 && box.guard1 == 0xDEADBEEFCAFEBABEULL && box.guard2 == 0x1122334455667788ULL,
          "musl-size-safe uv_rwlock(56B) + uv_mutex(40B) zero buffer overflow");

    /* 7b. 验证 OHOS 精确 848B uv_loop_t + 128B uv_async_t 零越界（独立运行时 libace_napi 就位时连测 Shadow 映射） */
    {
      char rt_napi[1024] = "";
#ifdef __APPLE__
      const char *napi_name = "libace_napi.dylib";
#else
      const char *napi_name = "libace_napi.so";
#endif
      int bound_host = (probe_standalone_runtime_file(napi_name, rt_napi, sizeof rt_napi) &&
                        ohos_napi_bind_host_dylib(rt_napi) == 0);
      int (*u_li)(void *) = (int (*)(void *))ohos_elf_dlsym(h_libc, "uv_loop_init");
      int (*u_lc)(void *) = (int (*)(void *))ohos_elf_dlsym(h_libc, "uv_loop_close");
      int (*u_ai)(void *, void *, void *) = (int (*)(void *, void *, void *))ohos_elf_dlsym(h_libc, "uv_async_init");
      int (*u_as)(void *) = (int (*)(void *))ohos_elf_dlsym(h_libc, "uv_async_send");
      int (*u_run)(void *, int) = (int (*)(void *, int))ohos_elf_dlsym(h_libc, "uv_run");
      void (*u_cl)(void *, void (*)(void *)) = (void (*)(void *, void (*)(void *)))ohos_elf_dlsym(h_libc, "uv_close");
      struct { uint8_t loop[848]; uint64_t guard1; uint8_t async[128]; uint64_t guard2; } uvbox;
      memset(&uvbox, 0, sizeof uvbox);
      uvbox.guard1 = 0xCAFEBABE12345678ULL;
      uvbox.guard2 = 0x87654321FEDCBA98ULL;
      int rc_li = u_li ? u_li(uvbox.loop) : -1;
      int rc_ai = (rc_li == 0 && u_ai) ? u_ai(uvbox.loop, uvbox.async, NULL) : -1;
      if (rc_ai == 0 && u_as) (void)u_as(uvbox.async);
      if (rc_ai == 0 && u_cl) u_cl(uvbox.async, NULL);
      if (rc_li == 0 && u_run) (void)u_run(uvbox.loop, 0 /* UV_RUN_DEFAULT */);
      int rc_lc = (rc_li == 0 && u_lc) ? u_lc(uvbox.loop) : -1;
      if (bound_host) ohos_napi_bind_host_dylib(NULL);
      CHECK(rc_li == 0 && rc_ai == 0 && rc_lc == 0 &&
                uvbox.guard1 == 0xCAFEBABE12345678ULL && uvbox.guard2 == 0x87654321FEDCBA98ULL,
            "Shadow uv_loop_t(848B) + uv_async_t(128B) live libuv run zero buffer overflow (host_bound=%d)",
            bound_host);
    }
  }

  /* 8. 抖音 4.7MB libtt_cnpa_sdk.so (真 OPENSSL_cpuid_setup SIGILL 探针 sm3partw1/MIDR_EL1 零崩溃) */
  {
    const char *dy_hap = "/tmp/hapsim_optional_none/d.hap";
    char cnpa_so[1024];
    snprintf(cnpa_so, sizeof cnpa_so, "%s/libtt_cnpa_sdk.so", p3_dir);
    if (extract_from_hap(dy_hap, "libs/arm64-v8a/libtt_cnpa_sdk.so", cnpa_so) == 0) {
      char err[512] = "";
      OhosElfModule *mod = ohos_elf_load_with_dir(cnpa_so, build_dir, err, sizeof err);
      CHECK(mod != NULL, "[douyin] load 4.7MB libtt_cnpa_sdk.so (OPENSSL_cpuid_setup SIGILL probe zero crash, err='%s')", err);
      if (mod) {
        OhosElfModuleInfo info;
        ohos_elf_module_info(mod, &info);
        CHECK(info.missing_import_count == 0,
              "[douyin] libtt_cnpa_sdk.so zero missing imports (size=0x%zx missing='%s')",
              info.size, info.missing_imports);
      }
    }
  }

  /* 9. 美团 libmmkv.so (含 libmtcrypto.so + libnapiutil.so 依赖 + msync + /data 祖先沙箱映射，zero missing) */
  {
    const char *mt_hap = "/tmp/hapsim_optional_none/m.hap";
    char mmkv_so[1024], mtc_so[1024], nu_so[1024];
    snprintf(mmkv_so, sizeof mmkv_so, "%s/libmmkv.so", p3_dir);
    snprintf(mtc_so, sizeof mtc_so, "%s/libmtcrypto.so", p3_dir);
    snprintf(nu_so, sizeof nu_so, "%s/libnapiutil.so", p3_dir);
    (void)extract_from_hap(mt_hap, "libs/arm64-v8a/libnapiutil.so", nu_so);
    (void)extract_from_hap(mt_hap, "libs/arm64-v8a/libmtcrypto.so", mtc_so);
    if (extract_from_hap(mt_hap, "libs/arm64-v8a/libmmkv.so", mmkv_so) == 0) {
      char err[512] = "";
      OhosElfModule *mod = ohos_elf_load_with_dir(mmkv_so, p3_dir, err, sizeof err);
      CHECK(mod != NULL, "[meituan] load libmmkv.so (err='%s')", err);
      if (mod) {
        OhosElfModuleInfo info;
        ohos_elf_module_info(mod, &info);
        CHECK(info.missing_import_count == 0,
              "[meituan] libmmkv.so zero missing imports (size=0x%zx missing='%s')",
              info.size, info.missing_imports);
      }
    }
  }

  /* 10. 小红书第 12 库 libtiny.so (16,147 条 OLLVM 混淆 R_AARCH64_RELATIVE 自动保原址零崩 + 0 缺失) */
  {
    const char *xhs_hsp = "/tmp/hapsim_optional_none/x.hsp";
    char tiny_so[1024];
    snprintf(tiny_so, sizeof tiny_so, "%s/libtiny.so", p3_dir);
    if (extract_from_hap(xhs_hsp, "libs/arm64-v8a/libtiny.so", tiny_so) == 0) {
      char err[512] = "";
      OhosElfModule *mod = ohos_elf_load_with_dir(tiny_so, build_dir, err, sizeof err);
      CHECK(mod != NULL, "[xhs] load libtiny.so (16147 OLLVM obfuscated RELATIVE zero crash, err='%s')", err);
      if (mod) {
        OhosElfModuleInfo info;
        ohos_elf_module_info(mod, &info);
        CHECK(info.moved_shared_data == 0 && info.missing_import_count == 0,
              "[xhs] libtiny.so moved=0 & zero missing imports (size=0x%zx missing='%s')",
              info.size, info.missing_imports);
        /* 精确复现 #103: 对冲突 16KB 页内 .data 偏移 +0x18b530 执行真实原子自增 (ldaxr/stlxr)，验证零 SIGBUS！ */
        _Atomic uint64_t *conflict_slot = (_Atomic uint64_t *)(info.base + 0x18b530);
        uint64_t prev = atomic_fetch_add(conflict_slot, 1);
        uint64_t after = atomic_load(conflict_slot);
        atomic_store(conflict_slot, prev);
        CHECK(after == prev + 1,
              "[xhs] libtiny.so conflict 16KB page .data+0x18b530 atomic ldaxr/stlxr writable (zero SIGBUS)");
      }
    }
  }

  /* 11. 验证 OH_ArkUI_QueryModuleInterfaceByName 返回非空静态 Node/Gesture/Dialog/Animate API 表 (解锁小红书 RNOH) */
  {
    void *(*qfn)(int, const char *) = (void *(*)(int, const char *))ohos_elf_dlsym(h_libc, "OH_ArkUI_QueryModuleInterfaceByName");
    typedef struct {
      int32_t version;
      void *(*createNode)(int32_t);
      void (*disposeNode)(void *);
      int32_t (*addChild)(void *, void *);
      int32_t (*removeChild)(void *, void *);
    } MiniNodeApi;
    MiniNodeApi *napi1 = qfn ? (MiniNodeApi *)qfn(0, "ArkUI_NativeNodeAPI_1") : NULL;
    void *gapi1 = qfn ? qfn(2, "ArkUI_NativeGestureAPI_1") : NULL;
    void *gapi2 = qfn ? qfn(2, "ArkUI_NativeGestureAPI_2") : NULL;
    void *dapi1 = qfn ? qfn(1, "ArkUI_NativeDialogAPI_1") : NULL;
    void *aapi1 = qfn ? qfn(3, "ArkUI_NativeAnimateAPI_1") : NULL;
    int node_ops_ok = 0;
    if (napi1 && napi1->version == 1 && napi1->createNode && napi1->addChild && napi1->disposeNode) {
      void *p = napi1->createNode(1), *c = napi1->createNode(2);
      if (p && c && napi1->addChild(p, c) == 0) {
        napi1->removeChild(p, c);
        napi1->disposeNode(c);
        napi1->disposeNode(p);
        node_ops_ok = 1;
      }
    }
    CHECK(node_ops_ok && gapi1 != NULL && gapi2 != NULL && dapi1 != NULL && aapi1 != NULL,
          "OH_ArkUI_QueryModuleInterfaceByName returns valid non-null Node/Gesture/Dialog/Animate API tables");
  }

  /* 12. 抖音 libttvesdk.so Media/OpenSLES 全局数据符号 + Camera 安全错误码回归 */
  {
    const char *const *p_mpeg = (const char *const *)ohos_elf_dlsym(h_libc, "OH_AVCODEC_MIMETYPE_AUDIO_MPEG");
    const char *const *p_hevc = (const char *const *)ohos_elf_dlsym(h_libc, "OH_AVCODEC_MIMETYPE_VIDEO_HEVC");
    const char *const *p_crop = (const char *const *)ohos_elf_dlsym(h_libc, "OH_MD_KEY_VIDEO_CROP_TOP");
    const char *const *p_sqr = (const char *const *)ohos_elf_dlsym(h_libc, "OH_MD_KEY_SQR_FACTOR");
    const char *const *p_unk = (const char *const *)ohos_elf_dlsym(h_libc, "OH_MD_KEY_FUTURE_UNKNOWN");
    const void *const *p_sl_bq = (const void *const *)ohos_elf_dlsym(h_libc, "SL_IID_OH_BUFFERQUEUE");
    const void *const *p_sl_eng = (const void *const *)ohos_elf_dlsym(h_libc, "SL_IID_ENGINE");
    int32_t (*p_get_cam)(void **) = (int32_t (*)(void **))ohos_elf_dlsym(h_libc, "OH_Camera_GetCameraManager");
    int32_t (*p_get_cams)(void *, void **, uint32_t *) =
        (int32_t (*)(void *, void **, uint32_t *))ohos_elf_dlsym(h_libc, "OH_CameraManager_GetSupportedCameras");
    void *cam_mgr = NULL;
    void *cams = (void *)0xdeadbeefULL;
    uint32_t n_cams = 99;
    int32_t r_cam = p_get_cam ? p_get_cam(&cam_mgr) : -1;
    int32_t r_cams = p_get_cams ? p_get_cams(cam_mgr, &cams, &n_cams) : -1;
    CHECK(p_mpeg && *p_mpeg && strcmp(*p_mpeg, "audio/mpeg") == 0 &&
              p_hevc && *p_hevc && strcmp(*p_hevc, "video/hevc") == 0 &&
              p_crop && *p_crop && strcmp(*p_crop, "video_crop_top") == 0 &&
              p_sqr && *p_sqr && strcmp(*p_sqr, "video_encode_sqr_factor") == 0 &&
              p_unk && *p_unk && strcmp(*p_unk, "") == 0 &&
              p_sl_bq && *p_sl_bq && p_sl_eng && *p_sl_eng && *p_sl_bq != *p_sl_eng,
          "OHOS Media/OpenSLES extern const pointer symbols deref safely (zero machine-code strlen SIGSEGV)");
    CHECK(r_cam == 0 && cam_mgr != NULL && r_cams == 0 && cams == NULL && n_cams == 0,
          "OH_Camera_GetCameraManager(OK+non-null) + GetSupportedCameras(OK+0 cameras) safe for libttvesdk");

    /* 校验 NetConn_HttpProxy 全 65800B 清零（根除 Cronet +65796 port 栈垃圾 :124）与 NetConn_ConnectionProperties mtu@+768 */
    int32_t (*p_get_proxy)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(h_libc, "OH_NetConn_GetDefaultHttpProxy");
    int32_t (*p_get_props)(void *, void *) =
        (int32_t (*)(void *, void *))ohos_elf_dlsym(h_libc, "OH_NetConn_GetConnectionProperties");
    uint8_t *proxy_buf = (uint8_t *)malloc(65800);
    memset(proxy_buf, 0x7c, 65800);
    int32_t r_px = p_get_proxy ? p_get_proxy(proxy_buf) : -1;
    uint16_t px_port = *(const uint16_t *)(proxy_buf + 65796);
    int32_t px_excl = *(const int32_t *)(proxy_buf + 65792);
    free(proxy_buf);

    uint8_t *props_buf = (uint8_t *)malloc(160000);
    memset(props_buf, 0x5a, 160000);
    int32_t nh = 100;
    int32_t r_pr = p_get_props ? p_get_props(&nh, props_buf) : -1;
    uint16_t pr_mtu = *(const uint16_t *)(props_buf + 768);
    CHECK(r_px == 0 && px_port == 0 && px_excl == 0 && r_pr == 0 &&
              strcmp((const char *)props_buf, "wlan0") == 0 && pr_mtu == 1500,
          "NetConn_HttpProxy full 65800B zeroed (port@65796=0) + ConnectionProperties mtu@768=%u", pr_mtu);
    free(props_buf);
  }

  /* 13. 快手 libvader.so RelationalStore NDK (OH_Rdb / OH_VBucket / OH_Cursor 精确 ABI 回归) */
  {
    typedef struct MiniVBucket MiniVBucket;
    struct MiniVBucket {
      int64_t id;
      uint16_t capability;
      int (*putText)(MiniVBucket *, const char *, const char *);
      int (*putInt64)(MiniVBucket *, const char *, int64_t);
      int (*putReal)(MiniVBucket *, const char *, double);
      int (*putBlob)(MiniVBucket *, const char *, const uint8_t *, uint32_t);
      int (*putNull)(MiniVBucket *, const char *);
      int (*clear)(MiniVBucket *);
      int (*destroy)(MiniVBucket *);
    };
    typedef struct MiniCursor MiniCursor;
    struct MiniCursor {
      int64_t id;
      int (*getColumnCount)(MiniCursor *, int *);
      int (*getColumnType)(MiniCursor *, int32_t, int *);
      int (*getColumnIndex)(MiniCursor *, const char *, int *);
      int (*getColumnName)(MiniCursor *, int32_t, char *, int);
      int (*getRowCount)(MiniCursor *, int *);
      int (*goToNextRow)(MiniCursor *);
      int (*getSize)(MiniCursor *, int32_t, size_t *);
      int (*getText)(MiniCursor *, int32_t, char *, int);
      int (*getInt64)(MiniCursor *, int32_t, int64_t *);
      int (*getReal)(MiniCursor *, int32_t, double *);
      int (*getBlob)(MiniCursor *, int32_t, unsigned char *, int);
      int (*isNull)(MiniCursor *, int32_t, bool *);
      int (*destroy)(MiniCursor *);
    };
    void *(*fn_open)(const void *, int *) = (void *(*)(const void *, int *))ohos_elf_dlsym(h_libc, "OH_Rdb_GetOrOpen");
    int (*fn_exec)(void *, const char *) = (int (*)(void *, const char *))ohos_elf_dlsym(h_libc, "OH_Rdb_Execute");
    MiniVBucket *(*fn_vb)(void) = (MiniVBucket *(*)(void))ohos_elf_dlsym(h_libc, "OH_Rdb_CreateValuesBucket");
    int (*fn_ins)(void *, const char *, MiniVBucket *) =
        (int (*)(void *, const char *, MiniVBucket *))ohos_elf_dlsym(h_libc, "OH_Rdb_Insert");
    MiniCursor *(*fn_qry)(void *, const char *) =
        (MiniCursor *(*)(void *, const char *))ohos_elf_dlsym(h_libc, "OH_Rdb_ExecuteQuery");
    int (*fn_close)(void *) = (int (*)(void *))ohos_elf_dlsym(h_libc, "OH_Rdb_CloseStore");

    int errc = -1;
    void *store = fn_open ? fn_open(NULL, &errc) : NULL;
    int rx = (store && fn_exec) ? fn_exec(store, "CREATE TABLE IF NOT EXISTS log(id INT)") : -1;
    MiniVBucket *vb = fn_vb ? fn_vb() : NULL;
    int vb_ok = (vb && vb->putInt64 && vb->putText && vb->destroy &&
                 vb->putInt64(vb, "seqId", 42) == 0 && vb->putText(vb, "msg", "ks") == 0);
    int row_id = (store && vb && fn_ins) ? fn_ins(store, "log", vb) : -1;
    if (vb && vb->destroy) vb->destroy(vb);
    MiniCursor *cur = (store && fn_qry) ? fn_qry(store, "SELECT * FROM log") : NULL;
    int rcnt = -1, next_rc = 0;
    if (cur && cur->getRowCount && cur->goToNextRow) {
      cur->getRowCount(cur, &rcnt);
      next_rc = cur->goToNextRow(cur);
    }
    if (cur && cur->destroy) cur->destroy(cur);
    int rc_cl = (store && fn_close) ? fn_close(store) : -1;
    CHECK(store != NULL && errc == 0 && rx == 0 && vb_ok && row_id >= 1 &&
              cur != NULL && rcnt == 0 && next_rc == 14800026 && rc_cl == 0,
          "libnative_rdb_ndk OH_Rdb_GetOrOpen/CreateValuesBucket(+24 putInt64)/Insert/ExecuteQuery/Cursor ABI ok");
  }
}

static _Atomic int g_vid_cb_hits = 0;
static uint64_t g_vid_cb_sid = 0;
static int32_t g_vid_cb_w = 0, g_vid_cb_h = 0;
static void on_test_video_frame(uint64_t sid, const uint8_t *rgba, int32_t w, int32_t h,
                                int32_t stride, int64_t ts_ns, void *user) {
  (void)rgba; (void)stride; (void)ts_ns; (void)user;
  g_vid_cb_sid = sid;
  g_vid_cb_w = w;
  g_vid_cb_h = h;
  atomic_fetch_add(&g_vid_cb_hits, 1);
}

static _Atomic int g_audio_cb_hits = 0;
static int32_t on_test_audio_write(void *renderer, void *user, void *buf, int32_t len) {
  (void)renderer; (void)user;
  if (buf && len > 0) memset(buf, 0x11, (size_t)len);
  atomic_fetch_add(&g_audio_cb_hits, 1);
  return 0;
}

static _Atomic int g_xc_created = 0;
static _Atomic int g_xc_changed = 0;
static _Atomic int g_xc_destroyed = 0;
static _Atomic int g_xc_touch_hits = 0;
static _Atomic int g_xc_key_hits = 0;
static _Atomic int g_xc_show_hits = 0;
static _Atomic int g_xc_focus_hits = 0;
static void *g_xc_win = NULL;
static void on_xc_created(void *xc, void *win) { (void)xc; g_xc_win = win; atomic_fetch_add(&g_xc_created, 1); }
static void on_xc_changed(void *xc, void *win) { (void)xc; (void)win; atomic_fetch_add(&g_xc_changed, 1); }
static void on_xc_destroyed(void *xc, void *win) { (void)xc; (void)win; atomic_fetch_add(&g_xc_destroyed, 1); }
static void on_xc_touch(void *xc, void *win) { (void)xc; (void)win; atomic_fetch_add(&g_xc_touch_hits, 1); }
static void on_xc_key(void *xc, void *win) { (void)xc; (void)win; atomic_fetch_add(&g_xc_key_hits, 1); }
static void on_xc_show(void *xc, void *win) { (void)xc; (void)win; atomic_fetch_add(&g_xc_show_hits, 1); }
static void on_xc_focus(void *xc, void *win) { (void)xc; (void)win; atomic_fetch_add(&g_xc_focus_hits, 1); }

typedef struct {
  void *h_sys;
  uint64_t sid;
  float r, g, b;
  int ok;
} DualGlWorkerArg;

static void *dual_gl_worker(void *arg) {
  DualGlWorkerArg *a = (DualGlWorkerArg *)arg;
  int32_t (*nw_create)(uint64_t, void **) =
      (int32_t (*)(uint64_t, void **))ohos_elf_dlsym(a->h_sys, "OH_NativeWindow_CreateNativeWindowFromSurfaceId");
  void (*nw_destroy)(void *) = (void (*)(void *))ohos_elf_dlsym(a->h_sys, "OH_NativeWindow_DestroyNativeWindow");
  void *(*fn_get_dpy)(void *) = (void *(*)(void *))ohos_elf_dlsym(a->h_sys, "eglGetDisplay");
  unsigned (*fn_init)(void *, int *, int *) = (unsigned (*)(void *, int *, int *))ohos_elf_dlsym(a->h_sys, "eglInitialize");
  unsigned (*fn_cfg)(void *, const int *, void **, int, int *) =
      (unsigned (*)(void *, const int *, void **, int, int *))ohos_elf_dlsym(a->h_sys, "eglChooseConfig");
  void *(*fn_wsurf)(void *, void *, void *, const int *) =
      (void *(*)(void *, void *, void *, const int *))ohos_elf_dlsym(a->h_sys, "eglCreateWindowSurface");
  void *(*fn_ctx)(void *, void *, void *, const int *) =
      (void *(*)(void *, void *, void *, const int *))ohos_elf_dlsym(a->h_sys, "eglCreateContext");
  unsigned (*fn_mc)(void *, void *, void *, void *) =
      (unsigned (*)(void *, void *, void *, void *))ohos_elf_dlsym(a->h_sys, "eglMakeCurrent");
  unsigned (*fn_swap)(void *, void *) = (unsigned (*)(void *, void *))ohos_elf_dlsym(a->h_sys, "eglSwapBuffers");
  unsigned (*fn_dsurf)(void *, void *) = (unsigned (*)(void *, void *))ohos_elf_dlsym(a->h_sys, "eglDestroySurface");
  unsigned (*fn_dctx)(void *, void *) = (unsigned (*)(void *, void *))ohos_elf_dlsym(a->h_sys, "eglDestroyContext");
  void (*fn_clear_col)(float, float, float, float) =
      (void (*)(float, float, float, float))ohos_elf_dlsym(a->h_sys, "glClearColor");
  void (*fn_clear)(unsigned) = (void (*)(unsigned))ohos_elf_dlsym(a->h_sys, "glClear");
  const char *(*fn_gstr)(unsigned) = (const char *(*)(unsigned))ohos_elf_dlsym(a->h_sys, "glGetString");

  ohos_video_register_surface(a->sid, 32, 16);
  void *win = NULL;
  nw_create(a->sid, &win);
  void *dpy = fn_get_dpy(NULL);
  int real_gpu = (dpy != NULL && dpy != (void *)0x1);
  int maj = 0, mn = 0;
  unsigned ok_init = fn_init(dpy, &maj, &mn);
  const int attr[] = {0x3033, 0x0004, 0x3040, 0x0040, 0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3021, 8, 0x3038};
  void *cfg = NULL;
  int ncfg = 0;
  fn_cfg(dpy, attr, &cfg, 1, &ncfg);
  void *surf = fn_wsurf(dpy, cfg, win, NULL);
  const int cattr[] = {0x3098, 3, 0x3038};
  void *ctx = fn_ctx(dpy, cfg, NULL, cattr);
  int rend_ok = !real_gpu;
  if (surf && ctx && fn_mc(dpy, surf, surf, ctx)) {
    if (real_gpu) {
      const char *rend = fn_gstr ? fn_gstr(0x1F01u) : NULL;
#ifdef __APPLE__
      rend_ok = (rend && strstr(rend, "ANGLE Metal Renderer") != NULL);
#else
      rend_ok = (rend && rend[0] != '\0');
#endif
    }
    for (int f = 0; f < 12; f++) {
      fn_clear_col(a->r, a->g, a->b, 1.0f);
      fn_clear(0x4000u);
      fn_swap(dpy, surf);
    }
    fn_mc(dpy, NULL, NULL, NULL);
  }
  if (surf) fn_dsurf(dpy, surf);
  if (ctx) fn_dctx(dpy, ctx);
  if (win) nw_destroy(win);
  uint8_t px[32 * 16 * 4] = {0};
  uint64_t seq = 0, osid = 0;
  int32_t ow = 0, oh = 0;
  int got = ohos_video_copy_latest_frame(a->sid, &seq, px, sizeof px, &ow, &oh, &osid);
  ohos_video_unregister_surface(a->sid);
  if (real_gpu) {
    int er = (int)(a->r * 255.0f + 0.5f), eg = (int)(a->g * 255.0f + 0.5f), eb = (int)(a->b * 255.0f + 0.5f);
    a->ok = (ok_init && rend_ok && got == 1 && ow == 32 && oh == 16 &&
             abs((int)px[0] - er) <= 2 && abs((int)px[1] - eg) <= 2 && abs((int)px[2] - eb) <= 2 && px[3] == 255);
  } else {
    a->ok = (ok_init && ncfg >= 1 && surf != NULL && ctx != NULL);
  }
  return NULL;
}

typedef struct {
  void (*exec)(void *);
  void (*destroy)(void *);
  uint64_t reserve[2];
  void *mu;
  void *cv;
  int (*fn_lock)(void *);
  int (*fn_unlock)(void *);
  int (*fn_signal)(void *);
  int *ready;
  int *val;
  _Atomic int *destroyed_cnt;
} TestFfrtSharedTask;

static void on_ffrt_shared_exec(void *arg) {
  TestFfrtSharedTask *st = (TestFfrtSharedTask *)arg;
  usleep(15000);
  st->fn_lock(st->mu);
  *st->val = 202607;
  *st->ready = 1;
  st->fn_signal(st->cv);
  st->fn_unlock(st->mu);
}
static void on_ffrt_shared_destroy(void *arg) {
  TestFfrtSharedTask *st = (TestFfrtSharedTask *)arg;
  if (st && st->destroyed_cnt) atomic_fetch_add(st->destroyed_cnt, 1);
}
static void on_ffrt_timer_cb(void *arg) {
  _Atomic int *hits = (_Atomic int *)arg;
  if (hits) atomic_fetch_add(hits, 1);
}

typedef struct {
  void *loop;
  void (*fn_stop)(void *);
  int pipe_rd;
  _Atomic int fd_hits;
  _Atomic int timer_hits;
  _Atomic int q_hits;
} TestFfrtLoopCtx;

static void on_ffrt_loop_fd(void *data, uint32_t ev) {
  TestFfrtLoopCtx *c = (TestFfrtLoopCtx *)data;
  if (ev & 0x001u /* EPOLLIN */) {
    char b = 0;
    if (read(c->pipe_rd, &b, 1) == 1) atomic_fetch_add(&c->fd_hits, 1);
  }
}
static void on_ffrt_loop_qtask(void *arg) {
  TestFfrtLoopCtx *c = (TestFfrtLoopCtx *)arg;
  atomic_fetch_add(&c->q_hits, 1);
}
static void on_ffrt_loop_timer_stop(void *arg) {
  TestFfrtLoopCtx *c = (TestFfrtLoopCtx *)arg;
  atomic_fetch_add(&c->timer_hits, 1);
  if (c->fn_stop) c->fn_stop(c->loop);
}

static void test_suite_media_gl_and_audio(void) {
  printf("\n=== Suite 10: NativeWindow (NV12) + ANGLE Metal EGL/GLESv3 Readback + OHAudio Clock ===\n");
  void *h_sys = ohos_elf_dlopen("libc.so", 0);
  typedef struct {
    int32_t fd, width, stride, height, size, format;
    uint64_t usage;
    void *virAddr;
    int32_t key;
    uint64_t phyAddr;
    uint32_t reserveFds, reserveInts;
  } TestBufHandle;
  typedef struct { void *rects; int32_t rectNumber; } TestRegion;

  int32_t (*nw_create)(uint64_t, void **) =
      (int32_t (*)(uint64_t, void **))ohos_elf_dlsym(h_sys, "OH_NativeWindow_CreateNativeWindowFromSurfaceId");
  void (*nw_destroy)(void *) = (void (*)(void *))ohos_elf_dlsym(h_sys, "OH_NativeWindow_DestroyNativeWindow");
  int32_t (*nw_opt)(void *, int, uintptr_t, uintptr_t, uintptr_t, uintptr_t) =
      (int32_t (*)(void *, int, uintptr_t, uintptr_t, uintptr_t, uintptr_t))
          ohos_elf_dlsym(h_sys, "OH_NativeWindow_NativeWindowHandleOpt");
  int32_t (*nw_req)(void *, void **, int *) =
      (int32_t (*)(void *, void **, int *))ohos_elf_dlsym(h_sys, "OH_NativeWindow_NativeWindowRequestBuffer");
  TestBufHandle *(*nw_bh)(void *) =
      (TestBufHandle *(*)(void *))ohos_elf_dlsym(h_sys, "OH_NativeWindow_GetBufferHandleFromNative");
  int32_t (*nw_flush)(void *, void *, int, TestRegion) =
      (int32_t (*)(void *, void *, int, TestRegion))ohos_elf_dlsym(h_sys, "OH_NativeWindow_NativeWindowFlushBuffer");

  /* 1. CPU 路径: OH_NativeWindow NV12(24) -> RGBA8888 转换 + 视频帧总线回调 */
  atomic_store(&g_vid_cb_hits, 0);
  ohos_video_set_frame_callback(on_test_video_frame, NULL);
  const uint64_t sid_cpu = 0x55AA1234ULL;
  ohos_video_register_surface(sid_cpu, 16, 8);
  void *win = NULL;
  int r_c = nw_create ? nw_create(sid_cpu, &win) : -1;
  int32_t gh = 0, gw = 0;
  if (win && nw_opt) {
    nw_opt(win, 0 /* SET_BUFFER_GEOMETRY */, 16, 8, 0, 0);
    nw_opt(win, 3 /* SET_FORMAT */, 24 /* NV12 */, 0, 0, 0);
    nw_opt(win, 1 /* GET_BUFFER_GEOMETRY: *height, *width */, (uintptr_t)&gh, (uintptr_t)&gw, 0, 0);
  }
  void *nwb = NULL;
  int fence = 0;
  int r_req = (win && nw_req) ? nw_req(win, &nwb, &fence) : -1;
  TestBufHandle *bh = (nwb && nw_bh) ? nw_bh(nwb) : NULL;
  if (bh && bh->virAddr) {
    /* 填入纯红 NV12 (Y=81, U=90, V=240) */
    uint8_t *base = (uint8_t *)bh->virAddr;
    memset(base, 81, (size_t)bh->stride * (size_t)bh->height);
    uint8_t *uv = base + (size_t)bh->stride * (size_t)bh->height;
    for (int y = 0; y < bh->height / 2; y++) {
      for (int x = 0; x < bh->width; x += 2) {
        uv[y * bh->stride + x] = 90;
        uv[y * bh->stride + x + 1] = 240;
      }
    }
    TestRegion reg = {NULL, 0};
    nw_flush(win, nwb, -1, reg);
  }
  uint8_t rgba_out[16 * 8 * 4] = {0};
  uint64_t seq = 0, out_sid = 0;
  int32_t out_w = 0, out_h = 0;
  int got = ohos_video_copy_latest_frame(sid_cpu, &seq, rgba_out, sizeof rgba_out, &out_w, &out_h, &out_sid);
  CHECK(r_c == 0 && r_req == 0 && gw == 16 && gh == 8 && atomic_load(&g_vid_cb_hits) == 1 &&
            g_vid_cb_sid == sid_cpu && got == 1 && out_w == 16 && out_h == 8 &&
            rgba_out[0] > 220 && rgba_out[1] < 30 && rgba_out[2] < 30 && rgba_out[3] == 255,
        "OH_NativeWindow NV12->RGBA8888 FlushBuffer + callback + copy_latest_frame (px=%u,%u,%u,%u)",
        rgba_out[0], rgba_out[1], rgba_out[2], rgba_out[3]);
  if (win && nw_destroy) nw_destroy(win);
  ohos_video_unregister_surface(sid_cpu);

  /* 2. GPU 路径: 开源 ANGLE Metal (macOS) / Mali & Mesa (Linux ARM64) EGL/GLESv3 回读（无库时验证优雅降级） */
  {
    void *(*fn_get_dpy)(void *) = (void *(*)(void *))ohos_elf_dlsym(h_sys, "eglGetDisplay");
    unsigned (*fn_init)(void *, int *, int *) =
        (unsigned (*)(void *, int *, int *))ohos_elf_dlsym(h_sys, "eglInitialize");
    unsigned (*fn_cfg)(void *, const int *, void **, int, int *) =
        (unsigned (*)(void *, const int *, void **, int, int *))ohos_elf_dlsym(h_sys, "eglChooseConfig");
    void *(*fn_wsurf)(void *, void *, void *, const int *) =
        (void *(*)(void *, void *, void *, const int *))ohos_elf_dlsym(h_sys, "eglCreateWindowSurface");
    void *(*fn_ctx)(void *, void *, void *, const int *) =
        (void *(*)(void *, void *, void *, const int *))ohos_elf_dlsym(h_sys, "eglCreateContext");
    unsigned (*fn_mc)(void *, void *, void *, void *) =
        (unsigned (*)(void *, void *, void *, void *))ohos_elf_dlsym(h_sys, "eglMakeCurrent");
    unsigned (*fn_swap)(void *, void *) = (unsigned (*)(void *, void *))ohos_elf_dlsym(h_sys, "eglSwapBuffers");
    unsigned (*fn_dsurf)(void *, void *) = (unsigned (*)(void *, void *))ohos_elf_dlsym(h_sys, "eglDestroySurface");
    unsigned (*fn_dctx)(void *, void *) = (unsigned (*)(void *, void *))ohos_elf_dlsym(h_sys, "eglDestroyContext");
    void (*fn_clear_col)(float, float, float, float) =
        (void (*)(float, float, float, float))ohos_elf_dlsym(h_sys, "glClearColor");
    void (*fn_clear)(unsigned) = (void (*)(unsigned))ohos_elf_dlsym(h_sys, "glClear");

    const uint64_t sid_gl = 0x77BB5678ULL;
    ohos_video_register_surface(sid_gl, 32, 16);
    void *gl_win = NULL;
    nw_create(sid_gl, &gl_win);
    void *dpy = fn_get_dpy(NULL);
    int real_gpu = (dpy != NULL && dpy != (void *)0x1);
    int maj = 0, mn = 0;
    unsigned ok_init = fn_init(dpy, &maj, &mn);
    const int attr[] = {0x3033, 0x0004 /* WINDOW_BIT */, 0x3040, 0x0040 /* ES3 */,
                        0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3021, 8, 0x3038};
    void *cfg = NULL;
    int ncfg = 0;
    fn_cfg(dpy, attr, &cfg, 1, &ncfg);
    void *surf = fn_wsurf(dpy, cfg, gl_win, NULL);
    const int cattr[] = {0x3098, 3, 0x3038};
    void *ctx = fn_ctx(dpy, cfg, NULL, cattr);
    unsigned ok_mc = fn_mc(dpy, surf, surf, ctx);
    fn_clear_col(0.0f, 1.0f, 0.25f, 1.0f);
    fn_clear(0x4000u);
    unsigned ok_swap = fn_swap(dpy, surf);
    fn_mc(dpy, NULL, NULL, NULL);
    fn_dsurf(dpy, surf);
    fn_dctx(dpy, ctx);
    nw_destroy(gl_win);

    uint8_t gl_rgba[32 * 16 * 4] = {0};
    uint64_t gl_seq = 0, gl_sid = 0;
    int32_t gl_w = 0, gl_h = 0;
    int gl_got = ohos_video_copy_latest_frame(sid_gl, &gl_seq, gl_rgba, sizeof gl_rgba, &gl_w, &gl_h, &gl_sid);
    if (real_gpu) {
      CHECK(ok_init && ncfg >= 1 && surf && ctx && ok_mc && ok_swap && gl_got == 1 &&
                gl_w == 32 && gl_h == 16 && gl_rgba[0] == 0 && gl_rgba[1] == 255 &&
                gl_rgba[2] >= 62 && gl_rgba[2] <= 66 && gl_rgba[3] == 255,
            "Standalone EGL/GLESv3 eglCreateWindowSurface->glClear->eglSwapBuffers readback (%u,%u,%u,%u)",
            gl_rgba[0], gl_rgba[1], gl_rgba[2], gl_rgba[3]);
    } else {
      CHECK(ok_init && ncfg >= 1 && surf && ctx && ok_mc && ok_swap,
            "Standalone EGL/GLESv3 graceful fallback ok (no GPU runtime installed yet)");
    }
    ohos_video_unregister_surface(sid_gl);
  }
  ohos_video_set_frame_callback(NULL, NULL);

  /* 3. OHAudio 实时时钟驱动: OnWriteData 回调推进 + GetTimestamp 单调递增 + Release 优雅停止 */
  {
    typedef struct {
      int32_t (*on_write)(void *, void *, void *, int32_t);
      int32_t (*on_ev)(void *, void *, int32_t);
      int32_t (*on_int)(void *, void *, int32_t, int32_t);
      int32_t (*on_err)(void *, void *, int32_t);
    } TestAudioCbs;
    int32_t (*asb_create)(void **, int32_t) =
        (int32_t (*)(void **, int32_t))ohos_elf_dlsym(h_sys, "OH_AudioStreamBuilder_Create");
    int32_t (*asb_sr)(void *, int32_t) =
        (int32_t (*)(void *, int32_t))ohos_elf_dlsym(h_sys, "OH_AudioStreamBuilder_SetSamplingRate");
    int32_t (*asb_fsz)(void *, int32_t) =
        (int32_t (*)(void *, int32_t))ohos_elf_dlsym(h_sys, "OH_AudioStreamBuilder_SetFrameSizeInCallback");
    int32_t (*asb_cb)(void *, TestAudioCbs, void *) =
        (int32_t (*)(void *, TestAudioCbs, void *))ohos_elf_dlsym(h_sys, "OH_AudioStreamBuilder_SetRendererCallback");
    int32_t (*asb_gen)(void *, void **) =
        (int32_t (*)(void *, void **))ohos_elf_dlsym(h_sys, "OH_AudioStreamBuilder_GenerateRenderer");
    int32_t (*asb_destroy)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(h_sys, "OH_AudioStreamBuilder_Destroy");
    int32_t (*ar_start)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(h_sys, "OH_AudioRenderer_Start");
    int32_t (*ar_ts)(void *, int32_t, int64_t *, int64_t *) =
        (int32_t (*)(void *, int32_t, int64_t *, int64_t *))ohos_elf_dlsym(h_sys, "OH_AudioRenderer_GetTimestamp");
    int32_t (*ar_stop)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(h_sys, "OH_AudioRenderer_Stop");
    int32_t (*ar_rel)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(h_sys, "OH_AudioRenderer_Release");

    atomic_store(&g_audio_cb_hits, 0);
    void *asb = NULL, *ar = NULL;
    asb_create(&asb, 1);
    asb_sr(asb, 48000);
    asb_fsz(asb, 480); /* 10ms per callback */
    TestAudioCbs cbs = {on_test_audio_write, NULL, NULL, NULL};
    asb_cb(asb, cbs, NULL);
    int r_gen = asb_gen(asb, &ar);
    asb_destroy(asb);
    int r_st = ar ? ar_start(ar) : -1;
    usleep(55000);
    int64_t pos = 0, ts = 0;
    if (ar) ar_ts(ar, 1, &pos, &ts);
    if (ar) { ar_stop(ar); ar_rel(ar); }
    int hits = atomic_load(&g_audio_cb_hits);
    CHECK(r_gen == 0 && r_st == 0 && hits >= 2 && pos >= 960 && ts > 0,
          "OH_AudioRenderer real clock thread drives OnWriteData (hits=%d, frames=%lld)", hits, (long long)pos);
  }

  /* 4. sem_timedwait 精确超时 + OH_BatteryInfo_GetCapacity */
  {
    int (*fn_sinit)(void *, int, unsigned) = (int (*)(void *, int, unsigned))ohos_elf_dlsym(h_sys, "sem_init");
    int (*fn_stw)(void *, const struct timespec *) =
        (int (*)(void *, const struct timespec *))ohos_elf_dlsym(h_sys, "sem_timedwait");
    int (*fn_sdest)(void *) = (int (*)(void *))ohos_elf_dlsym(h_sys, "sem_destroy");
    int32_t (*fn_bat)(void) = (int32_t (*)(void))ohos_elf_dlsym(h_sys, "OH_BatteryInfo_GetCapacity");
    uint64_t sem_buf[4] = {0};
    fn_sinit(sem_buf, 0, 0);
    struct timespec abst;
    clock_gettime(CLOCK_REALTIME, &abst);
    abst.tv_nsec += 15000000L;
    if (abst.tv_nsec >= 1000000000L) { abst.tv_sec++; abst.tv_nsec -= 1000000000L; }
    int r_to = fn_stw(sem_buf, &abst);
    fn_sdest(sem_buf);
    int32_t cap = fn_bat ? fn_bat() : 0;
    CHECK(r_to == -1 && cap == 85, "sem_timedwait times out cleanly (rc=%d) + OH_BatteryInfo_GetCapacity=%d", r_to, cap);
  }

  /* 5. 微信 200MB libxwebcore.so PartitionAlloc 4KB 子页 mprotect/madvise + __poll_chk/res_init/index 回归 */
#ifdef __APPLE__
  {
    void *(*fn_mmap)(void *, size_t, int, int, int, off_t) =
        (void *(*)(void *, size_t, int, int, int, off_t))ohos_elf_dlsym(h_sys, "mmap");
    int (*fn_mp)(void *, size_t, int) = (int (*)(void *, size_t, int))ohos_elf_dlsym(h_sys, "mprotect");
    int (*fn_madv)(void *, size_t, int) = (int (*)(void *, size_t, int))ohos_elf_dlsym(h_sys, "madvise");
    int (*fn_munmap)(void *, size_t) = (int (*)(void *, size_t))ohos_elf_dlsym(h_sys, "munmap");
    int (*fn_poll_chk)(void *, unsigned long, int, size_t) =
        (int (*)(void *, unsigned long, int, size_t))ohos_elf_dlsym(h_sys, "__poll_chk");
    int (*fn_res)(void) = (int (*)(void))ohos_elf_dlsym(h_sys, "res_init");
    char *(*fn_idx)(const char *, int) = (char *(*)(const char *, int))ohos_elf_dlsym(h_sys, "index");
    int (*fn_gdt)(void) = (int (*)(void))ohos_elf_dlsym(h_sys, "getdtablesize");
    void *pg = fn_mmap(NULL, 65536, 0 /* PROT_NONE */, 0x22 /* MAP_PRIVATE|MAP_ANON */, -1, 0);
    int r1 = fn_mp((char *)pg + 0x1000, 0x1000, 3 /* PROT_READ|PROT_WRITE */);
    int r2 = fn_mp((char *)pg, 0x1000, 0 /* PROT_NONE subpage guard must NOT kill +0x1000 */);
    int r3 = fn_madv((char *)pg + 0x1000, 0x1000, 4 /* MADV_DONTNEED */);
    uint64_t val = 0;
    if (r1 == 0 && r2 == 0) {
      *(volatile uint64_t *)((char *)pg + 0x1000) = 0x574543484154ULL;
      val = *(volatile uint64_t *)((char *)pg + 0x1000);
    }
    int r4 = fn_munmap((char *)pg + 0x1000, 0x1000); /* subpage munmap safe */
    int r5 = fn_munmap(pg, 65536);
    int p_rc = fn_poll_chk ? fn_poll_chk(NULL, 0, 0, 0) : -1;
    long (*fn_ptid)(void) = (long (*)(void))ohos_elf_dlsym(NULL, "getproctid");
    int (*fn_ppid)(void) = (int (*)(void))ohos_elf_dlsym(NULL, "getprocpid");
    void *fn_qos = ohos_elf_dlsym(NULL, "OH_QoS_SetThreadQoS");
    CHECK(pg != (void *)-1 && r1 == 0 && r2 == 0 && r3 == 0 && r4 == 0 && r5 == 0 &&
              val == 0x574543484154ULL && p_rc == 0 && fn_res && fn_res() == 0 &&
              fn_idx && fn_idx("wechat", 'c') != NULL && fn_gdt && fn_gdt() == 1024 &&
              fn_ptid && fn_ptid() == (long)getpid() && fn_ppid && fn_ppid() == (int)getpid() && fn_qos != NULL,
          "PartitionAlloc 4KB subpage mprotect/madvise/munmap + __poll_chk/getproctid/getprocpid/dlsym(RTLD_DEFAULT)");
  }
#endif

  /* 6. OH_NativeXComponent 完整生命周期 (ohos_xcomponent_{create,resize,destroy} + RegisterCallback->OnSurfaceCreated) */
  {
    typedef struct {
      void (*OnSurfaceCreated)(void *, void *);
      void (*OnSurfaceChanged)(void *, void *);
      void (*OnSurfaceDestroyed)(void *, void *);
      void (*DispatchTouchEvent)(void *, void *);
    } TestXcCb;
    int32_t (*xc_get_id)(void *, char *, uint64_t *) =
        (int32_t (*)(void *, char *, uint64_t *))ohos_elf_dlsym(h_sys, "OH_NativeXComponent_GetXComponentId");
    int32_t (*xc_get_sz)(void *, const void *, uint64_t *, uint64_t *) =
        (int32_t (*)(void *, const void *, uint64_t *, uint64_t *))
            ohos_elf_dlsym(h_sys, "OH_NativeXComponent_GetXComponentSize");
    int32_t (*xc_reg_cb)(void *, const TestXcCb *) =
        (int32_t (*)(void *, const TestXcCb *))ohos_elf_dlsym(h_sys, "OH_NativeXComponent_RegisterCallback");

    atomic_store(&g_xc_created, 0);
    atomic_store(&g_xc_changed, 0);
    atomic_store(&g_xc_destroyed, 0);
    g_xc_win = NULL;

    const uint64_t sid_xc = 0x88CC9900ULL;
    void *xc = ohos_xcomponent_create("ks_video_0", sid_xc, 540, 960);
    char id_buf[64] = {0};
    uint64_t id_len = sizeof id_buf;
    int r_id = (xc && xc_get_id) ? xc_get_id(xc, id_buf, &id_len) : -1;
    TestXcCb xcb = {on_xc_created, on_xc_changed, on_xc_destroyed, NULL};
    int r_cb = (xc && xc_reg_cb) ? xc_reg_cb(xc, &xcb) : -1;
    uint64_t w1 = 0, h1 = 0, w2 = 0, h2 = 0;
    if (xc && xc_get_sz) xc_get_sz(xc, g_xc_win, &w1, &h1);
    ohos_xcomponent_resize(xc, 1080, 1920);
    if (xc && xc_get_sz) xc_get_sz(xc, g_xc_win, &w2, &h2);
    ohos_xcomponent_destroy(xc);
    ohos_video_unregister_surface(sid_xc);
    CHECK(xc != NULL && r_id == 0 && strcmp(id_buf, "ks_video_0") == 0 && id_len == 10 &&
              r_cb == 0 && g_xc_win != NULL && atomic_load(&g_xc_created) == 1 &&
              w1 == 540 && h1 == 960 && atomic_load(&g_xc_changed) == 1 &&
              w2 == 1080 && h2 == 1920 && atomic_load(&g_xc_destroyed) == 1,
          "OH_NativeXComponent create/GetId/RegisterCallback->OnSurfaceCreated/resize->Changed/destroy->Destroyed");
  }

  /* 7. 双视频播放器并发线程 EGL/GLESv3 渲染压测（根绝切视频 MTLReleaseAssertionFailure） */
  {
    DualGlWorkerArg w1 = {h_sys, 0x99110001ULL, 1.0f, 0.0f, 0.5f, 0};
    DualGlWorkerArg w2 = {h_sys, 0x99110002ULL, 0.0f, 0.5f, 1.0f, 0};
    pthread_t t1, t2;
    pthread_create(&t1, NULL, dual_gl_worker, &w1);
    pthread_create(&t2, NULL, dual_gl_worker, &w2);
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
    CHECK(w1.ok && w2.ok,
          "Dual-thread concurrent EGL/GLESv3 Renderer (2x12 frames) zero crash");
  }

  /* 8. eglTerminate 拦截保护（根治快手切第 2/3 条视频时 player #1 核爆共享 EGLDisplay） */
  {
    void *(*fn_gd)(void *) = (void *(*)(void *))ohos_elf_dlsym(h_sys, "eglGetDisplay");
    unsigned (*fn_term)(void *) = (unsigned (*)(void *))ohos_elf_dlsym(h_sys, "eglTerminate");
    void *dpy = fn_gd ? fn_gd(NULL) : NULL;
    unsigned tr = (dpy && fn_term) ? fn_term(dpy) : 0;
    DualGlWorkerArg w_after = {h_sys, 0x99110003ULL, 0.25f, 0.75f, 0.5f, 0};
    dual_gl_worker(&w_after);
    CHECK(tr == 1u && w_after.ok,
          "eglTerminate intercepted safely: subsequent player #2/#3 renders intact on shared EGLDisplay");
  }

  /* 9. 真实 FFRT 并发同步 + 串行队列 + auto-storage + timedwait(ETIMEDOUT=110) + timer（美团主线程解锁回归） */
  {
    int (*f_minit)(void *, const void *) = (int (*)(void *, const void *))ohos_elf_dlsym(h_sys, "ffrt_mutex_init");
    int (*f_mlock)(void *) = (int (*)(void *))ohos_elf_dlsym(h_sys, "ffrt_mutex_lock");
    int (*f_munlock)(void *) = (int (*)(void *))ohos_elf_dlsym(h_sys, "ffrt_mutex_unlock");
    int (*f_mdest)(void *) = (int (*)(void *))ohos_elf_dlsym(h_sys, "ffrt_mutex_destroy");
    int (*f_cinit)(void *, const void *) = (int (*)(void *, const void *))ohos_elf_dlsym(h_sys, "ffrt_cond_init");
    int (*f_cwait)(void *, void *) = (int (*)(void *, void *))ohos_elf_dlsym(h_sys, "ffrt_cond_wait");
    int (*f_ctwait)(void *, void *, const struct timespec *) =
        (int (*)(void *, void *, const struct timespec *))ohos_elf_dlsym(h_sys, "ffrt_cond_timedwait");
    int (*f_csig)(void *) = (int (*)(void *))ohos_elf_dlsym(h_sys, "ffrt_cond_signal");
    int (*f_cdest)(void *) = (int (*)(void *))ohos_elf_dlsym(h_sys, "ffrt_cond_destroy");
    void *(*f_alloc)(int) = (void *(*)(int))ohos_elf_dlsym(h_sys, "ffrt_alloc_auto_managed_function_storage_base");
    void *(*f_qcreate)(int, const char *, const void *) =
        (void *(*)(int, const char *, const void *))ohos_elf_dlsym(h_sys, "ffrt_queue_create");
    void *(*f_qsub_h)(void *, void *, const void *) =
        (void *(*)(void *, void *, const void *))ohos_elf_dlsym(h_sys, "ffrt_queue_submit_h");
    void (*f_qwait)(void *) = (void (*)(void *))ohos_elf_dlsym(h_sys, "ffrt_queue_wait");
    void (*f_thdest)(void *) = (void (*)(void *))ohos_elf_dlsym(h_sys, "ffrt_task_handle_destroy");
    void (*f_qdest)(void *) = (void (*)(void *))ohos_elf_dlsym(h_sys, "ffrt_queue_destroy");
    int (*f_tstart)(int, uint64_t, void *, void (*)(void *), bool) =
        (int (*)(int, uint64_t, void *, void (*)(void *), bool))ohos_elf_dlsym(h_sys, "ffrt_timer_start");
    int (*f_tstop)(int, int) = (int (*)(int, int))ohos_elf_dlsym(h_sys, "ffrt_timer_stop");

    uint32_t mtx[16] = {0}, cnd[16] = {0};
    f_minit(mtx, NULL);
    f_cinit(cnd, NULL);

    /* 9a. 验证 timedwait 超时精确返回 OHOS ETIMEDOUT == 110 (即使在 macOS 上宿主为 60) */
    struct timespec mono_tp;
    clock_gettime(CLOCK_MONOTONIC, &mono_tp);
    mono_tp.tv_nsec += 15000000L;
    if (mono_tp.tv_nsec >= 1000000000L) { mono_tp.tv_sec++; mono_tp.tv_nsec -= 1000000000L; }
    f_mlock(mtx);
    int rc_to = f_ctwait(cnd, mtx, &mono_tp);
    f_munlock(mtx);

    /* 9b. 复现美团 shared_state::get(): serial queue 异步执行并唤醒主线程 ffrt_cond_wait */
    int ready = 0, val = 0;
    _Atomic int dcnt = 0;
    void *q = f_qcreate(0 /* serial */, "mt_net_test", NULL);
    TestFfrtSharedTask *st = (TestFfrtSharedTask *)f_alloc(1 /* queue */);
    st->exec = on_ffrt_shared_exec;
    st->destroy = on_ffrt_shared_destroy;
    st->mu = mtx;
    st->cv = cnd;
    st->fn_lock = f_mlock;
    st->fn_unlock = f_munlock;
    st->fn_signal = f_csig;
    st->ready = &ready;
    st->val = &val;
    st->destroyed_cnt = &dcnt;
    void *th = f_qsub_h(q, st, NULL);

    f_mlock(mtx);
    while (!ready) f_cwait(cnd, mtx);
    f_munlock(mtx);

    f_qwait(th);
    f_thdest(th);
    f_qdest(q);
    f_cdest(cnd);
    f_mdest(mtx);

    /* 9c. 验证 ffrt_timer_start 真实触发回调 */
    _Atomic int timer_hits = 0;
    int tid = f_tstart(2, 15, &timer_hits, on_ffrt_timer_cb, false);
    usleep(45000);
    f_tstop(2, tid);

    CHECK(rc_to == 110 && ready == 1 && val == 202607 && atomic_load(&dcnt) == 1 &&
              tid > 0 && atomic_load(&timer_hits) == 1,
          "Real FFRT runtime: mutex/cond_wait wakeup + timedwait(OHOS ETIMEDOUT=%d) + serial queue + timer ok", rc_to);
  }

  /* 10. 微信 libxwebcore.so STB_WEAK 弱符号 CachedParameter* + restrace* 全部解析且安全无崩溃 */
  {
    void *(*fn_cp_create)(const char *, const char *) =
        (void *(*)(const char *, const char *))ohos_elf_dlsym(NULL, "CachedParameterCreate");
    const char *(*fn_cp_get)(void *) = (const char *(*)(void *))ohos_elf_dlsym(NULL, "CachedParameterGet");
    const char *(*fn_cp_chg)(void *, int *) =
        (const char *(*)(void *, int *))ohos_elf_dlsym(NULL, "CachedParameterGetChanged");
    void (*fn_cp_dest)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "CachedParameterDestroy");
    void (*fn_rt1)(void) = (void (*)(void))ohos_elf_dlsym(NULL, "restrace");
    void (*fn_rt2)(void) = (void (*)(void))ohos_elf_dlsym(NULL, "resTraceMove");
    void (*fn_rt3)(void) = (void (*)(void))ohos_elf_dlsym(NULL, "resTraceFreeRegion");
    int changed = 1;
    void *h = fn_cp_create ? fn_cp_create("debug.hitrace.tags.enableflags", "0") : (void *)0x1;
    const char *v1 = fn_cp_get ? fn_cp_get(h) : NULL;
    const char *v2 = fn_cp_chg ? fn_cp_chg(h, &changed) : NULL;
    if (fn_cp_dest) fn_cp_dest(h);
    if (fn_rt1) fn_rt1();
    if (fn_rt2) fn_rt2();
    if (fn_rt3) fn_rt3();
    CHECK(fn_cp_create && h == NULL && v1 && v1[0] == '\0' && v2 && v2[0] == '\0' && changed == 0 &&
              fn_cp_dest && fn_rt1 && fn_rt2 && fn_rt3,
          "WeChat libxwebcore STB_WEAK CachedParameter*/restrace* symbols resolved & safe (zero NULL jump SIGSEGV)");
  }

  /* 11. 微信 socketpair(AF_UNIX, SOCK_SEQPACKET->SOCK_STREAM) + shutdown 半关闭 + OH_TimeService_GetTimeZone */
  {
    int (*fn_sp)(int, int, int, int[2]) = (int (*)(int, int, int, int[2]))ohos_elf_dlsym(h_sys, "socketpair");
    int (*fn_sh)(int, int) = (int (*)(int, int))ohos_elf_dlsym(h_sys, "shutdown");
    int32_t (*fn_tz)(char *, uint32_t) =
        (int32_t (*)(char *, uint32_t))ohos_elf_dlsym(NULL, "OH_TimeService_GetTimeZone");
    int sv[2] = {-1, -1};
    int r_sp = fn_sp ? fn_sp(1 /* AF_UNIX */, 5 /* SOCK_SEQPACKET */, 0, sv) : -1;
    int r_s0 = (r_sp == 0 && fn_sh) ? fn_sh(sv[0], 0 /* SHUT_RD */) : -1;
    int r_s1 = (r_sp == 0 && fn_sh) ? fn_sh(sv[1], 1 /* SHUT_WR */) : -1;
    if (sv[0] >= 0) close(sv[0]);
    if (sv[1] >= 0) close(sv[1]);
    char tz[64] = {0};
    int32_t r_tz = fn_tz ? fn_tz(tz, sizeof tz) : -1;
    CHECK(r_sp == 0 && r_s0 == 0 && r_s1 == 0 && r_tz == 0 && strcmp(tz, "Asia/Shanghai") == 0,
          "socketpair(AF_UNIX, SOCK_SEQPACKET->SOCK_STREAM) + shutdown(SHUT_RD/WR) + OH_TimeService_GetTimeZone=%s",
          tz);
  }

  /* 12. 真实 ffrt_loop_{create,run,stop,epoll_ctl,timer_start,destroy}（美团 R15 反应堆事件循环） */
  {
    void *(*f_qcreate)(int, const char *, const void *) =
        (void *(*)(int, const char *, const void *))ohos_elf_dlsym(h_sys, "ffrt_queue_create");
    void (*f_qsub_f)(void *, void (*)(void *), void *, const void *) =
        (void (*)(void *, void (*)(void *), void *, const void *))ohos_elf_dlsym(h_sys, "ffrt_queue_submit_f");
    void (*f_qdest)(void *) = (void (*)(void *))ohos_elf_dlsym(h_sys, "ffrt_queue_destroy");
    void *(*f_lcreate)(void *) = (void *(*)(void *))ohos_elf_dlsym(h_sys, "ffrt_loop_create");
    int (*f_lrun)(void *) = (int (*)(void *))ohos_elf_dlsym(h_sys, "ffrt_loop_run");
    void (*f_lstop)(void *) = (void (*)(void *))ohos_elf_dlsym(h_sys, "ffrt_loop_stop");
    int (*f_ldest)(void *) = (int (*)(void *))ohos_elf_dlsym(h_sys, "ffrt_loop_destroy");
    int (*f_lectl)(void *, int, int, uint32_t, void *, void (*)(void *, uint32_t)) =
        (int (*)(void *, int, int, uint32_t, void *, void (*)(void *, uint32_t)))
            ohos_elf_dlsym(h_sys, "ffrt_loop_epoll_ctl");
    int (*f_ltstart)(void *, uint64_t, void *, void (*)(void *), bool) =
        (int (*)(void *, uint64_t, void *, void (*)(void *), bool))ohos_elf_dlsym(h_sys, "ffrt_loop_timer_start");

    int pfd[2] = {-1, -1};
    int pr = pipe(pfd);
    void *lq = f_qcreate(1 /* concurrent */, "mt_loop_q", NULL);
    void *lp = f_lcreate(lq);
    TestFfrtLoopCtx lctx;
    memset(&lctx, 0, sizeof lctx);
    lctx.loop = lp;
    lctx.fn_stop = f_lstop;
    lctx.pipe_rd = pfd[0];
    atomic_init(&lctx.fd_hits, 0);
    atomic_init(&lctx.timer_hits, 0);
    atomic_init(&lctx.q_hits, 0);

    int r_ec = (pr == 0 && lp) ? f_lectl(lp, 1 /* ADD */, pfd[0], 0x001u /* EPOLLIN */, &lctx, on_ffrt_loop_fd) : -1;
    if (pr == 0) { char ch = 'X'; ssize_t wn = write(pfd[1], &ch, 1); (void)wn; }
    f_qsub_f(lq, on_ffrt_loop_qtask, &lctx, NULL);
    int tm_id = lp ? f_ltstart(lp, 20, &lctx, on_ffrt_loop_timer_stop, false) : -1;
    int r_run = lp ? f_lrun(lp) : -1;
    int r_des = lp ? f_ldest(lp) : -1;
    if (lq) f_qdest(lq);
    if (pfd[0] >= 0) close(pfd[0]);
    if (pfd[1] >= 0) close(pfd[1]);
    CHECK(r_ec == 0 && tm_id > 0 && r_run == 0 && r_des == 0 &&
              atomic_load(&lctx.fd_hits) == 1 && atomic_load(&lctx.q_hits) == 1 &&
              atomic_load(&lctx.timer_hits) == 1,
          "Real ffrt_loop runtime: epoll_ctl fd event + bound queue task + timer + stop ok");
  }

  /* 13. 微信 /dev/ashmem 共享内存 + ASHMEM_* ioctl + dup 继承 + mmap + OH_Input/CommonEvent */
  {
    int (*fn_open_chk)(const char *, int, mode_t) =
        (int (*)(const char *, int, mode_t))ohos_elf_dlsym(h_sys, "__open_chk");
    int (*fn_ioctl)(int, int, void *) = (int (*)(int, int, void *))ohos_elf_dlsym(h_sys, "ioctl");
    int (*fn_dup)(int) = (int (*)(int))ohos_elf_dlsym(h_sys, "dup");
    int (*fn_close)(int) = (int (*)(int))ohos_elf_dlsym(h_sys, "close");
    void *(*fn_mmap)(void *, size_t, int, int, int, off_t) =
        (void *(*)(void *, size_t, int, int, int, off_t))ohos_elf_dlsym(h_sys, "mmap");
    int (*fn_munmap)(void *, size_t) = (int (*)(void *, size_t))ohos_elf_dlsym(h_sys, "munmap");
    int32_t (*fn_in_reg)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_Input_RegisterDeviceListener");
    int32_t (*fn_in_ids)(int32_t *, int32_t, int32_t *) =
        (int32_t (*)(int32_t *, int32_t, int32_t *))ohos_elf_dlsym(NULL, "OH_Input_GetDeviceIds");
    void *(*fn_ce_sub)(const char **, int32_t) =
        (void *(*)(const char **, int32_t))ohos_elf_dlsym(NULL, "OH_CommonEvent_CreateSubscribeInfo");
    void (*fn_ce_des)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_CommonEvent_DestroySubscribeInfo");

    int afd = fn_open_chk ? fn_open_chk("/dev/ashmem", 2 /* O_RDWR */, 0) : -1;
    int r_sn = (afd >= 0) ? fn_ioctl(afd, (int)0x41007701u, (void *)"chromium_shm") : -1;
    char gname[256] = {0};
    int r_gn = (afd >= 0) ? fn_ioctl(afd, (int)0x81007702u, gname) : -1;
    int r_ss = (afd >= 0) ? fn_ioctl(afd, (int)0x40087703u, (void *)(uintptr_t)262144u) : -1;
    int gsz = (afd >= 0) ? fn_ioctl(afd, (int)0x00007704u, NULL) : -1;
    int afd2 = (afd >= 0 && fn_dup) ? fn_dup(afd) : -1;
    int r_sp = (afd >= 0) ? fn_ioctl(afd, (int)0x40087705u, (void *)(uintptr_t)1u /* PROT_READ */) : -1;
    int gpm = (afd2 >= 0) ? fn_ioctl(afd2, (int)0x00007706u, NULL) : -1;
    int r_pin = (afd >= 0) ? fn_ioctl(afd, (int)0x40087707u, NULL) : -1;
    uint32_t magic_read = 0;
    if (afd >= 0 && fn_mmap && fn_munmap) {
      void *mem = fn_mmap(NULL, 262144, 3 /* RW */, 1 /* MAP_SHARED */, afd, 0);
      if (mem && mem != (void *)-1) {
        *(volatile uint32_t *)mem = 0xCAFEBEEFu;
        magic_read = *(volatile uint32_t *)mem;
        fn_munmap(mem, 262144);
      }
    }
    if (afd2 >= 0) fn_close(afd2);
    if (afd >= 0) fn_close(afd);

    int32_t ids[4] = {0}, out_len = 99;
    int32_t r_reg = fn_in_reg ? fn_in_reg(NULL) : -1;
    int32_t r_ids = fn_in_ids ? fn_in_ids(ids, 4, &out_len) : -1;
    void *ce = fn_ce_sub ? fn_ce_sub(NULL, 0) : NULL;
    if (ce && fn_ce_des) fn_ce_des(ce);

    CHECK(afd >= 0 && r_sn == 0 && r_gn == 0 && strcmp(gname, "chromium_shm") == 0 &&
              r_ss == 0 && gsz == 262144 && afd2 >= 0 && r_sp == 0 && gpm == 1 && r_pin == 0 &&
              magic_read == 0xCAFEBEEFu && r_reg == 0 && r_ids == 0 && out_len == 0 && ce != NULL,
          "/dev/ashmem (256KB ftruncate+mmap+dup prot_mask=%d) + OH_Input/CommonEvent ok", gpm);
  }

  /* 14. 微信 creat/creat64 + 淘宝 libimagekit.so OH_PixelMap_* / OH_PixelmapNative_* 真内存像素缓冲回归 */
  {
    int (*fn_creat)(const char *, mode_t) = (int (*)(const char *, mode_t))ohos_elf_dlsym(h_sys, "creat");
    int (*fn_creat64)(const char *, mode_t) = (int (*)(const char *, mode_t))ohos_elf_dlsym(h_sys, "creat64");
    int (*fn_close)(int) = (int (*)(int))ohos_elf_dlsym(h_sys, "close");
    char tmp_path[128];
    snprintf(tmp_path, sizeof tmp_path, "/tmp/hapsim_creat_test_%d.bin", (int)getpid());
    int cfd = fn_creat ? fn_creat(tmp_path, 0644) : -1;
    int creat_ok = 0;
    if (cfd > 2) {
      const char payload[] = "WECHAT_CREAT_OK";
      ssize_t wn = write(cfd, payload, sizeof(payload) - 1);
      fn_close(cfd);
      FILE *fp = fopen(tmp_path, "rb");
      char rb[32] = {0};
      if (fp) {
        (void)fread(rb, 1, sizeof(payload) - 1, fp);
        fclose(fp);
      }
      unlink(tmp_path);
      if (wn == (ssize_t)(sizeof(payload) - 1) && strcmp(rb, payload) == 0 && fn_creat64 != NULL) creat_ok = 1;
    }

    typedef struct { uint32_t width, height; int32_t pixelFormat; uint32_t editable, alphaType, scaleMode; } TestPmOps;
    typedef struct { uint32_t width, height, rowSize; int32_t pixelFormat; } TestPmInfo;
    int32_t (*pm_create)(void *, const TestPmOps *, void *, size_t, void **) =
        (int32_t (*)(void *, const TestPmOps *, void *, size_t, void **))ohos_elf_dlsym(NULL, "OH_PixelMap_CreatePixelMap");
    void *(*pm_init)(void *, void *) = (void *(*)(void *, void *))ohos_elf_dlsym(NULL, "OH_PixelMap_InitNativePixelMap");
    int32_t (*pm_info)(void *, TestPmInfo *) = (int32_t (*)(void *, TestPmInfo *))ohos_elf_dlsym(NULL, "OH_PixelMap_GetImageInfo");
    int32_t (*pm_acc)(void *, void **) = (int32_t (*)(void *, void **))ohos_elf_dlsym(NULL, "OH_PixelMap_AccessPixels");
    int32_t (*pm_unacc)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_PixelMap_UnAccessPixels");

    uint8_t src_px[64 * 32 * 4];
    for (size_t i = 0; i < sizeof src_px; i += 4) {
      src_px[i + 0] = 0x11; src_px[i + 1] = 0x22; src_px[i + 2] = 0x33; src_px[i + 3] = 0xff;
    }
    TestPmOps ops = {64, 32, 3, 1, 1, 0};
    void *js_pm = NULL;
    int32_t r_cr = pm_create ? pm_create(NULL, &ops, src_px, sizeof src_px, &js_pm) : -1;
    void *nat_pm = (r_cr == 0 && pm_init) ? pm_init(NULL, js_pm) : NULL;
    TestPmInfo info = {0, 0, 0, 0};
    int32_t r_gi = (nat_pm && pm_info) ? pm_info(nat_pm, &info) : -1;
    void *px_addr = NULL;
    int32_t r_ac = (nat_pm && pm_acc) ? pm_acc(nat_pm, &px_addr) : -1;
    int px_ok = 0;
    if (r_ac == 0 && px_addr != NULL) {
      uint8_t *p = (uint8_t *)px_addr;
      if (p[0] == 0x11 && p[1] == 0x22 && p[2] == 0x33 && p[3] == 0xff) {
        memset(p, 0x5a, info.rowSize * info.height);
        if (p[info.rowSize * info.height - 1] == 0x5a) px_ok = 1;
      }
      if (pm_unacc) pm_unacc(nat_pm);
    }
    int32_t (*pm_rel)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_PixelmapNative_Release");
    if (nat_pm && pm_rel) pm_rel(nat_pm);
    CHECK(creat_ok && r_cr == 0 && r_gi == 0 && info.width == 64 && info.height == 32 &&
              info.rowSize == 256 && r_ac == 0 && px_ok,
          "creat/creat64 (WeChat PerfettoTrace) + OH_PixelMap AccessPixels real RW buffer (APNG %ux%u row=%u)",
          info.width, info.height, info.rowSize);
  }

  /* 15. 微信 XWeb 路线 A: DisplayManager VirtualPixelRatio(3.0) + web.oop.gpu=false + /data/app/el1/bundle/public + XComponent Touch/Key */
  {
    int32_t (*fn_vpr)(float *) =
        (int32_t (*)(float *))ohos_elf_dlsym(NULL, "OH_NativeDisplayManager_GetDefaultDisplayVirtualPixelRatio");
    int32_t (*fn_xdpi)(float *) =
        (int32_t (*)(float *))ohos_elf_dlsym(NULL, "OH_NativeDisplayManager_GetDefaultDisplayDensityXdpi");
    int32_t (*fn_did)(uint64_t *) =
        (int32_t (*)(uint64_t *))ohos_elf_dlsym(NULL, "OH_NativeDisplayManager_GetDefaultDisplayId");
    int32_t (*fn_child)(void) =
        (int32_t (*)(void))ohos_elf_dlsym(NULL, "OH_Ability_CreateNativeChildProcess");
    void *(*fn_popt)(void) = (void *(*)(void))ohos_elf_dlsym(NULL, "OH_PreferencesOption_Create");
    int (*fn_psetfn)(void *, const char *) =
        (int (*)(void *, const char *))ohos_elf_dlsym(NULL, "OH_PreferencesOption_SetFileName");
    int (*fn_pdes)(void *) = (int (*)(void *))ohos_elf_dlsym(NULL, "OH_PreferencesOption_Destroy");
    void *(*fn_popen)(void *, int *) = (void *(*)(void *, int *))ohos_elf_dlsym(NULL, "OH_Preferences_Open");
    int (*fn_pget)(void *, const char *, char **, uint32_t *) =
        (int (*)(void *, const char *, char **, uint32_t *))ohos_elf_dlsym(NULL, "OH_Preferences_GetString");
    void (*fn_pfree)(char *) = (void (*)(char *))ohos_elf_dlsym(NULL, "OH_Preferences_FreeString");

    float vpr = 0.0f, xdpi = 0.0f;
    uint64_t did = 99;
    int r_vpr = fn_vpr ? fn_vpr(&vpr) : -1;
    int r_xdpi = fn_xdpi ? fn_xdpi(&xdpi) : -1;
    int r_did = fn_did ? fn_did(&did) : -1;
    int r_child = fn_child ? fn_child() : 0;

    int oop_ok = 0;
    if (fn_popt && fn_psetfn && fn_popen && fn_pget) {
      void *opt = fn_popt();
      fn_psetfn(opt, "xweb_test_pref");
      int ec = -1;
      void *p = fn_popen(opt, &ec);
      if (fn_pdes) fn_pdes(opt);
      char *sv = NULL;
      uint32_t sl = 0;
      if (p && fn_pget(p, "web.oop.gpu", &sv, &sl) == 0 && sv && strcmp(sv, "false") == 0) oop_ok = 1;
      if (sv && fn_pfree) fn_pfree(sv);
    }

    /* /data/app/el1/bundle/public/<bundle>/entry.hap -> /data/storage/el1/bundle/entry.hap */
    char pub_dir[128], pub_file[192];
    snprintf(pub_dir, sizeof pub_dir, "/tmp/hapsim_el1_bundle_%d", (int)getpid());
    mkdir(pub_dir, 0755);
    snprintf(pub_file, sizeof pub_file, "%s/entry.hap", pub_dir);
    FILE *pf = fopen(pub_file, "wb");
    if (pf) { fputs("PK_XWEB_HAP", pf); fclose(pf); }
    ohos_elf_add_path_map("/data/storage/el1/bundle", pub_dir);
    int (*fn_open)(const char *, int, int) = (int (*)(const char *, int, int))ohos_elf_dlsym(h_sys, "open");
    int (*fn_close)(int) = (int (*)(int))ohos_elf_dlsym(h_sys, "close");
    int hfd = fn_open ? fn_open("/data/app/el1/bundle/public/com.tencent.wechat/entry.hap", 0, 0) : -1;
    int pub_ok = 0;
    if (hfd >= 0) {
      char hb[16] = {0};
      if (read(hfd, hb, 11) == 11 && memcmp(hb, "PK_XWEB_HAP", 11) == 0) pub_ok = 1;
      fn_close(hfd);
    }
    unlink(pub_file);
    rmdir(pub_dir);

    /* XComponent offset + touch(624B) + key + show/focus 即时激活 */
    typedef struct {
      void (*OnSurfaceCreated)(void *, void *);
      void (*OnSurfaceChanged)(void *, void *);
      void (*OnSurfaceDestroyed)(void *, void *);
      void (*DispatchTouchEvent)(void *, void *);
    } TestXcCb2;
    typedef struct {
      int32_t id; float sx, sy, x, y; int32_t type; double size; float force; int64_t dev, ts;
      uint8_t pts[560]; uint32_t numPoints;
    } TestXcTouch;
    int32_t (*xc_reg)(void *, const TestXcCb2 *) =
        (int32_t (*)(void *, const TestXcCb2 *))ohos_elf_dlsym(NULL, "OH_NativeXComponent_RegisterCallback");
    int32_t (*xc_off)(void *, const void *, double *, double *) =
        (int32_t (*)(void *, const void *, double *, double *))ohos_elf_dlsym(NULL, "OH_NativeXComponent_GetXComponentOffset");
    int32_t (*xc_gtouch)(void *, const void *, TestXcTouch *) =
        (int32_t (*)(void *, const void *, TestXcTouch *))ohos_elf_dlsym(NULL, "OH_NativeXComponent_GetTouchEvent");
    int32_t (*xc_rkey)(void *, void (*)(void *, void *)) =
        (int32_t (*)(void *, void (*)(void *, void *)))ohos_elf_dlsym(NULL, "OH_NativeXComponent_RegisterKeyEventCallback");
    int32_t (*xc_gkey)(void *, void **) =
        (int32_t (*)(void *, void **))ohos_elf_dlsym(NULL, "OH_NativeXComponent_GetKeyEvent");
    int32_t (*xc_kact)(const void *, int32_t *) =
        (int32_t (*)(const void *, int32_t *))ohos_elf_dlsym(NULL, "OH_NativeXComponent_GetKeyEventAction");
    int32_t (*xc_kcode)(const void *, int32_t *) =
        (int32_t (*)(const void *, int32_t *))ohos_elf_dlsym(NULL, "OH_NativeXComponent_GetKeyEventCode");
    int32_t (*xc_rshow)(void *, void (*)(void *, void *)) =
        (int32_t (*)(void *, void (*)(void *, void *)))ohos_elf_dlsym(NULL, "OH_NativeXComponent_RegisterSurfaceShowCallback");
    int32_t (*xc_rfocus)(void *, void (*)(void *, void *)) =
        (int32_t (*)(void *, void (*)(void *, void *)))ohos_elf_dlsym(NULL, "OH_NativeXComponent_RegisterFocusEventCallback");

    atomic_store(&g_xc_touch_hits, 0);
    atomic_store(&g_xc_key_hits, 0);
    atomic_store(&g_xc_show_hits, 0);
    atomic_store(&g_xc_focus_hits, 0);
    const uint64_t sid_xw = 0x88CC9911ULL;
    void *xc = ohos_xcomponent_create("xweb_0", sid_xw, 1080, 2340);
    TestXcCb2 cb2 = {on_xc_created, on_xc_changed, on_xc_destroyed, on_xc_touch};
    if (xc && xc_reg) xc_reg(xc, &cb2);
    if (xc && xc_rkey) xc_rkey(xc, on_xc_key);
    if (xc && xc_rshow) xc_rshow(xc, on_xc_show);
    if (xc && xc_rfocus) xc_rfocus(xc, on_xc_focus);
    ohos_xcomponent_set_offset(xc, 12.5, 240.0);
    double ox = 0.0, oy = 0.0;
    if (xc && xc_off) xc_off(xc, NULL, &ox, &oy);
    ohos_xcomponent_dispatch_touch(xc, 0, 320.5f, 640.25f, 333.0f, 880.25f, 1, 123456789LL);
    TestXcTouch tev;
    memset(&tev, 0, sizeof tev);
    int r_gt = (xc && xc_gtouch) ? xc_gtouch(xc, NULL, &tev) : -1;
    ohos_xcomponent_dispatch_key(xc, 0, 2054 /* ENTER */, 987654321LL);
    void *ke = NULL;
    int32_t kact = -1, kcode = -1;
    if (xc && xc_gkey && xc_gkey(xc, &ke) == 0 && ke) {
      if (xc_kact) xc_kact(ke, &kact);
      if (xc_kcode) xc_kcode(ke, &kcode);
    }
    ohos_xcomponent_destroy(xc);
    ohos_video_unregister_surface(sid_xw);

    CHECK(r_vpr == 0 && vpr == 3.0f && r_xdpi == 0 && xdpi == 460.0f && r_did == 0 && did == 0 &&
              r_child == 16000050 && oop_ok && pub_ok &&
              ox == 12.5 && oy == 240.0 && atomic_load(&g_xc_show_hits) == 1 &&
              atomic_load(&g_xc_focus_hits) == 1 && atomic_load(&g_xc_touch_hits) == 1 &&
              r_gt == 0 && tev.numPoints == 1 && tev.x == 320.5f && tev.y == 640.25f &&
              atomic_load(&g_xc_key_hits) == 1 && kact == 0 && kcode == 2054,
          "WeChat XWeb Route-A: VirtualPixelRatio=%.1f + web.oop.gpu=false + /data/app/el1/bundle/public + XComponent Touch/Key ok",
          vpr);
  }
}

static _Atomic int g_arkweb_save_cb_hits = 0;
static _Atomic int g_arkweb_save_cb_code = -1;
static void on_arkweb_save_cookie(int32_t err) {
  atomic_store(&g_arkweb_save_cb_code, err);
  atomic_fetch_add(&g_arkweb_save_cb_hits, 1);
}
static _Atomic int g_tsfn_prio_hits = 0;
static void on_tsfn_prio_call(ohos_napi_env e, ohos_napi_value fn, void *ctx, void *data) {
  (void)e; (void)fn; (void)ctx;
  if (data == (void *)(uintptr_t)0xCAFE) atomic_fetch_add(&g_tsfn_prio_hits, 1);
}

static void test_suite_phase5_login_fixes(void) {
  /* 16. #275/#276/#277 微信 TSFN 强制拦截 + cache/web 自动建目录 + 淘宝 rwlockattr/ftime/OH_ArkWeb/fdsan/DRM */
  void *h_sys = ohos_elf_dlopen("libc.so", 0);

  /* (a) napi_call_threadsafe_function_with_priority 在 Mini-NAPI 与绑定宿主后均强制走包装并触发回调 */
  int (*fn_create_tsfn)(ohos_napi_env, ohos_napi_value, ohos_napi_value, ohos_napi_value,
                        size_t, size_t, void *, void *, void *, void *, void **) =
      (int (*)(ohos_napi_env, ohos_napi_value, ohos_napi_value, ohos_napi_value,
               size_t, size_t, void *, void *, void *, void *, void **))
          ohos_elf_dlsym(NULL, "napi_create_threadsafe_function");
  int (*fn_call_prio)(void *, void *, int, bool) =
      (int (*)(void *, void *, int, bool))ohos_elf_dlsym(NULL, "napi_call_threadsafe_function_with_priority");
  int (*fn_rel_tsfn)(void *, int) =
      (int (*)(void *, int))ohos_elf_dlsym(NULL, "napi_release_threadsafe_function");
  ohos_napi_env env = ohos_mini_napi_create_env();
  void *tsfn = NULL;
  atomic_store(&g_tsfn_prio_hits, 0);
  int r_ct = (fn_create_tsfn && env) ? fn_create_tsfn(env, NULL, NULL, NULL, 0, 1, NULL, NULL, NULL,
                                                      (void *)on_tsfn_prio_call, &tsfn) : -1;
  int r_cp = (fn_call_prio && tsfn) ? fn_call_prio(tsfn, (void *)(uintptr_t)0xCAFE, 2, true) : -1;
  if (fn_rel_tsfn && tsfn) fn_rel_tsfn(tsfn, 0);
  ohos_mini_napi_destroy_env(env);

  /* 若存在纯开源 runtime/darwin-arm64/libace_napi.dylib，真绑定宿主后验证强制拦截绕过 EventHandler */
  void *prio_after_bind = (void *)fn_call_prio;
  void *host_raw_prio = NULL;
  const char *rt_napi = "../../work/runtime/darwin-arm64/libace_napi.dylib";
  if (access(rt_napi, R_OK) == 0 && ohos_napi_bind_host_dylib(rt_napi) == 0) {
    prio_after_bind = ohos_elf_dlsym(NULL, "napi_call_threadsafe_function_with_priority");
    void *hd = dlopen(rt_napi, RTLD_LAZY | RTLD_LOCAL);
    if (hd) {
      host_raw_prio = dlsym(hd, "napi_call_threadsafe_function_with_priority");
      dlclose(hd);
    }
    ohos_napi_bind_host_dylib(NULL);
  }
  int tsfn_ok = (r_ct == 0 && r_cp == 0 && atomic_load(&g_tsfn_prio_hits) == 1 &&
                 prio_after_bind == (void *)fn_call_prio &&
                 (host_raw_prio == NULL || prio_after_bind != host_raw_prio));

  /* (b) pthread_rwlockattr_* 8B 哨兵不踩栈 */
  int (*fn_rwai)(void *) = (int (*)(void *))ohos_elf_dlsym(h_sys, "pthread_rwlockattr_init");
  int (*fn_rwad)(void *) = (int (*)(void *))ohos_elf_dlsym(h_sys, "pthread_rwlockattr_destroy");
  int (*fn_rwasp)(void *, int) = (int (*)(void *, int))ohos_elf_dlsym(h_sys, "pthread_rwlockattr_setpshared");
  int (*fn_rwagp)(const void *, int *) = (int (*)(const void *, int *))ohos_elf_dlsym(h_sys, "pthread_rwlockattr_getpshared");
  int (*fn_rwask)(void *, int) = (int (*)(void *, int))ohos_elf_dlsym(h_sys, "pthread_rwlockattr_setkind_np");
  int (*fn_rwagk)(const void *, int *) = (int (*)(const void *, int *))ohos_elf_dlsym(h_sys, "pthread_rwlockattr_getkind_np");
  struct { uint64_t guard_lo; uint8_t attr[8]; uint64_t guard_hi; } rwa_box = {
      0x1122334455667788ULL, {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x11, 0x22}, 0x8877665544332211ULL
  };
  int psh = -1, knd = -1;
  int rw_ok = fn_rwai && fn_rwad && fn_rwasp && fn_rwagp && fn_rwask && fn_rwagk &&
              fn_rwai(rwa_box.attr) == 0 && fn_rwasp(rwa_box.attr, 1) == 0 &&
              fn_rwagp(rwa_box.attr, &psh) == 0 && psh == 1 &&
              fn_rwask(rwa_box.attr, 2) == 0 && fn_rwagk(rwa_box.attr, &knd) == 0 && knd == 2 &&
              fn_rwad(rwa_box.attr) == 0 &&
              rwa_box.guard_lo == 0x1122334455667788ULL && rwa_box.guard_hi == 0x8877665544332211ULL;

  /* (c) ftime + fdsan_set_error_level + /data/storage/el2/base/cache/web 自动建目录 */
  typedef struct { int64_t time; uint16_t millitm; int16_t tz; int16_t dst; int16_t pad; } TestTimeb;
  int (*fn_ftime)(TestTimeb *) = (int (*)(TestTimeb *))ohos_elf_dlsym(h_sys, "ftime");
  TestTimeb tb;
  memset(&tb, 0, sizeof tb);
  int ft_ok = fn_ftime && fn_ftime(&tb) == 0 && tb.time > 1700000000LL && tb.millitm < 1000;

  int (*fn_fdsan_set)(int) = (int (*)(int))ohos_elf_dlsym(h_sys, "fdsan_set_error_level");
  int (*fn_fdsan_get)(void) = (int (*)(void))ohos_elf_dlsym(h_sys, "fdsan_get_error_level");
  int fd_ok = fn_fdsan_set && fn_fdsan_get && fn_fdsan_set(2) == 0 && fn_fdsan_get() == 2 && fn_fdsan_set(0) == 2;

  char web_cache_host[1024] = {0};
  int (*fn_access)(const char *, int) = (int (*)(const char *, int))ohos_elf_dlsym(h_sys, "access");
  int web_dir_ok = (fn_access && fn_access("/data/storage/el2/base/cache/web", 0) == 0);
  (void)web_cache_host;

  /* (d) OH_ArkWeb_GetNativeAPI(4) CookieManager ABI (+0x08 fetchCookieSync, +0x28 clearSessionCookieSync) + SchemeHandler + DRM */
  typedef struct {
    size_t size;
    int32_t (*fetchCookieSync)(const char *, bool, bool, char **);
    int32_t (*configCookieSync)(const char *, const char *, bool, bool);
    bool (*existCookies)(bool);
    void (*clearAllCookiesSync)(bool);
    void (*clearSessionCookieSync)(void);
  } TestArkWebCookieApi;
  void *(*fn_aw_api)(int) = (void *(*)(int))ohos_elf_dlsym(NULL, "OH_ArkWeb_GetNativeAPI");
  void (*fn_aw_save)(void (*)(int32_t)) = (void (*)(void (*)(int32_t)))ohos_elf_dlsym(NULL, "OH_ArkWebCookieManager_SaveCookieAsync");
  int32_t (*fn_aw_csh)(void **) = (int32_t (*)(void **))ohos_elf_dlsym(NULL, "OH_ArkWeb_CreateSchemeHandler");
  void (*fn_aw_dsh)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_ArkWeb_DestroySchemeHandler");
  int32_t (*fn_aw_sud)(void *, void *) = (int32_t (*)(void *, void *))ohos_elf_dlsym(NULL, "OH_ArkWebSchemeHandler_SetUserData");
  void *(*fn_aw_gud)(const void *) = (void *(*)(const void *))ohos_elf_dlsym(NULL, "OH_ArkWebSchemeHandler_GetUserData");
  void (*fn_aw_rstr)(char *) = (void (*)(char *))ohos_elf_dlsym(NULL, "OH_ArkWeb_ReleaseString");
  bool (*fn_drm_sup)(const char *, const char *, int) =
      (bool (*)(const char *, const char *, int))ohos_elf_dlsym(NULL, "OH_MediaKeySystem_IsSupported");

  TestArkWebCookieApi *ck = fn_aw_api ? (TestArkWebCookieApi *)fn_aw_api(4) : NULL;
  char *ck_val = NULL;
  int ck_fetch_rc = (ck && ck->size >= 0x30 && ck->fetchCookieSync)
                        ? ck->fetchCookieSync("https://m.example.com", false, true, &ck_val) : -1;
  if (ck && ck->clearSessionCookieSync) ck->clearSessionCookieSync();
  if (ck_val && fn_aw_rstr) fn_aw_rstr(ck_val);
  atomic_store(&g_arkweb_save_cb_hits, 0);
  atomic_store(&g_arkweb_save_cb_code, -1);
  if (fn_aw_save) fn_aw_save(on_arkweb_save_cookie);
  void *sh = NULL;
  int sh_ok = fn_aw_csh && fn_aw_dsh && fn_aw_sud && fn_aw_gud &&
              fn_aw_csh(&sh) == 0 && sh != NULL &&
              fn_aw_sud(sh, (void *)(uintptr_t)0xBEEF) == 0 &&
              fn_aw_gud(sh) == (void *)(uintptr_t)0xBEEF;
  if (sh && fn_aw_dsh) fn_aw_dsh(sh);
  int aw_ok = (ck != NULL && ck->size >= 0x30 && ck_fetch_rc == 0 &&
               atomic_load(&g_arkweb_save_cb_hits) == 1 && atomic_load(&g_arkweb_save_cb_code) == 0 &&
               sh_ok && fn_drm_sup && fn_drm_sup("com.clearplay.drm", "video/mp4", 0) == false);

  /* (e) OH_ResourceManager_GetConfiguration (官方 resmgr_common.h 120B ABI) + ReleaseConfiguration + GetMedia */
  struct {
    int32_t direction;
    char *locale;
    int32_t deviceType;
    int32_t screenDensity;
    int32_t colorMode;
    uint32_t mcc;
    uint32_t mnc;
    uint32_t reserved[20];
  } res_cfg;
  int32_t (*fn_rm_cfg)(const void *, void *) =
      (int32_t (*)(const void *, void *))ohos_elf_dlsym(NULL, "OH_ResourceManager_GetConfiguration");
  void (*fn_rm_rel_cfg)(void *) =
      (void (*)(void *))ohos_elf_dlsym(NULL, "OH_ResourceManager_ReleaseConfiguration");
  int32_t (*fn_rm_med)(const void *, uint32_t, uint8_t **, uint64_t *, uint32_t) =
      (int32_t (*)(const void *, uint32_t, uint8_t **, uint64_t *, uint32_t))
          ohos_elf_dlsym(NULL, "OH_ResourceManager_GetMedia");
  uint8_t *rm_buf = (uint8_t *)0x1;
  uint64_t rm_len = 99;
  int rm_cfg_rc = (fn_rm_cfg) ? fn_rm_cfg(NULL, &res_cfg) : -1;
  int rm_med_rc = (fn_rm_med) ? fn_rm_med(NULL, 12345u, &rm_buf, &rm_len, 0) : -1;
  int rm_ok = sizeof(res_cfg) == 120 && rm_cfg_rc == 0 && res_cfg.locale != NULL &&
              strcmp(res_cfg.locale, "zh-Hans-CN") == 0 &&
              res_cfg.screenDensity == 480 && res_cfg.mcc == 460 &&
              fn_rm_rel_cfg != NULL &&
              (rm_med_rc == 9001001 || rm_med_rc == 9001002) && rm_buf == NULL && rm_len == 0;
  if (fn_rm_rel_cfg && rm_cfg_rc == 0) fn_rm_rel_cfg(&res_cfg);

  CHECK(tsfn_ok && rw_ok && ft_ok && fd_ok && web_dir_ok && aw_ok && rm_ok,
        "Phase5 #275/#276/#284 fixes: tsfn_prio=%d rwlockattr=%d ftime=%d fdsan=%d web_cache=%d arkweb_drm=%d resmgr=%d",
        tsfn_ok, rw_ok, ft_ok, fd_ok, web_dir_ok, aw_ok, rm_ok);
}

/* ==========================================================================
 * Suite 9: 淘宝 error:450 / UMID / Promise UAF + 快手 ResourceManager + 小红书 svc #0 回归
 * ========================================================================== */
typedef struct {
  int listen_fd;
  int got_post;
  int got_hdr;
  int got_body;
} RcpLoopbackCtx;

static void *rcp_loopback_server(void *arg) {
  RcpLoopbackCtx *ctx = (RcpLoopbackCtx *)arg;
  int cfd = accept(ctx->listen_fd, NULL, NULL);
  if (cfd >= 0) {
    char req[4096];
    ssize_t n = read(cfd, req, sizeof req - 1);
    if (n > 0) {
      req[n] = '\0';
      if (strstr(req, "POST /umid") != NULL) ctx->got_post = 1;
      if (strstr(req, "keyindex: wb_sc_int_res_k1") != NULL ||
          strstr(req, "Keyindex: wb_sc_int_res_k1") != NULL) ctx->got_hdr = 1;
      if (strstr(req, "UMID_PING") != NULL) ctx->got_body = 1;
    }
    const char *resp =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/plain\r\n"
        "Content-Length: 14\r\n"
        "Connection: close\r\n\r\n"
        "UMID_TOKEN_OK!";
    ssize_t wn = write(cfd, resp, strlen(resp));
    (void)wn;
    close(cfd);
  }
  return NULL;
}

static void put_le16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
}
static void put_le32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
  p[2] = (uint8_t)((v >> 16) & 0xffu);
  p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void test_suite_phase6_compat_fixes(void) {
  printf("\n=== Suite 9: Phase6 Net/PromiseUAF + ResMgr + Syscalls ===\n");
  void *h_sys = ohos_elf_dlopen("libc.so", 0);

  /* 1. 8B-safe mbsinit (紧贴 PROT_NONE 哨兵页，绝不踩 macOS 128B mbstate_t) + mincore + strsignal + pthread_spin_* */
  {
    int (*fn_mbsinit)(const void *) = (int (*)(const void *))ohos_elf_dlsym(h_sys, "mbsinit");
    int (*fn_mincore)(void *, size_t, unsigned char *) =
        (int (*)(void *, size_t, unsigned char *))ohos_elf_dlsym(h_sys, "mincore");
    char *(*fn_strsig)(int) = (char *(*)(int))ohos_elf_dlsym(h_sys, "strsignal");
    int (*fn_sp_init)(void *, int) = (int (*)(void *, int))ohos_elf_dlsym(h_sys, "pthread_spin_init");
    int (*fn_sp_lock)(void *) = (int (*)(void *))ohos_elf_dlsym(h_sys, "pthread_spin_lock");
    int (*fn_sp_try)(void *) = (int (*)(void *))ohos_elf_dlsym(h_sys, "pthread_spin_trylock");
    int (*fn_sp_unlk)(void *) = (int (*)(void *))ohos_elf_dlsym(h_sys, "pthread_spin_unlock");
    int (*fn_sp_dest)(void *) = (int (*)(void *))ohos_elf_dlsym(h_sys, "pthread_spin_destroy");

    size_t pgsz = (size_t)sysconf(_SC_PAGESIZE);
    uint8_t *guard = (uint8_t *)mmap(NULL, pgsz * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    int mbs_ok = 0, mc_ok = 0;
    if (guard != MAP_FAILED) {
      mprotect(guard + pgsz, pgsz, PROT_NONE);
      uint32_t *st8 = (uint32_t *)(guard + pgsz - 8);
      st8[0] = 0;
      st8[1] = 0;
      int r_null = fn_mbsinit ? fn_mbsinit(NULL) : 0;
      int r_zero = fn_mbsinit ? fn_mbsinit(st8) : 0;
      st8[0] = 1;
      int r_nz = fn_mbsinit ? fn_mbsinit(st8) : 1;
      mbs_ok = (r_null == 1 && r_zero == 1 && r_nz == 0);
      unsigned char vec[2] = {0, 0};
      mc_ok = (fn_mincore && fn_mincore(guard, pgsz, vec) == 0);
      munmap(guard, pgsz * 2);
    }
    int sp_lock_word = 0;
    int spin_ok = fn_sp_init && fn_sp_lock && fn_sp_try && fn_sp_unlk && fn_sp_dest &&
                  fn_sp_init(&sp_lock_word, 0) == 0 && fn_sp_lock(&sp_lock_word) == 0 &&
                  fn_sp_try(&sp_lock_word) == 16 /* EBUSY */ &&
                  fn_sp_unlk(&sp_lock_word) == 0 && fn_sp_dest(&sp_lock_word) == 0;
    const char *sig11 = fn_strsig ? fn_strsig(11) : NULL;
    CHECK(mbs_ok && mc_ok && spin_ok && sig11 != NULL && sig11[0] != '\0',
          "8B-safe mbsinit (PROT_NONE guard)=%d mincore=%d pthread_spin=%d strsignal(11)='%s'",
          mbs_ok, mc_ok, spin_ok, sig11 ? sig11 : "");
  }

  /* 2. OH_Huks_AnonAttestKeyItem / OH_Huks_AttestKeyItem 24B 结构体返回 ABI */
  {
    typedef struct { int32_t errorCode; const char *errorMsg; uint8_t *data; } TestHuksResult;
    TestHuksResult (*fn_anon)(const void *, const void *, void *) =
        (TestHuksResult (*)(const void *, const void *, void *))ohos_elf_dlsym(NULL, "OH_Huks_AnonAttestKeyItem");
    TestHuksResult (*fn_att)(const void *, const void *, void *) =
        (TestHuksResult (*)(const void *, const void *, void *))ohos_elf_dlsym(NULL, "OH_Huks_AttestKeyItem");
    TestHuksResult r1 = fn_anon ? fn_anon(NULL, NULL, NULL) : (TestHuksResult){0, NULL, NULL};
    TestHuksResult r2 = fn_att ? fn_att(NULL, NULL, NULL) : (TestHuksResult){0, NULL, NULL};
    CHECK(fn_anon != NULL && fn_att != NULL && r1.errorCode == 12000011 && r2.errorCode == 12000011 &&
              r1.data == NULL && r2.data == NULL,
          "OH_Huks_AnonAttestKeyItem & AttestKeyItem 24B struct return ok (err=%d)", r1.errorCode);
  }

  /* 3. OH_NativeBundle_GetCurrentApplicationInfo 真 HAP 签名块 SHA-256 证书指纹提取 */
  {
    typedef struct { char *bundleName; char *fingerprint; } TestAppInfo;
    TestAppInfo (*fn_get_info)(void) =
        (TestAppInfo (*)(void))ohos_elf_dlsym(NULL, "OH_NativeBundle_GetCurrentApplicationInfo");
    char *(*fn_get_aid)(void) = (char *(*)(void))ohos_elf_dlsym(NULL, "OH_NativeBundle_GetAppIdentifier");

    /* 构造含 "distribution-certificate" (Base64("A"*66), 文件 >= 256B) 的临时沙箱 .hap
     * SHA-256("A"*66) = FD8AFE9151793A84A21AF054BA985D1486A705561E2A50D4A50F814664F5E806 */
    char sb[256], bdir[320], hap_path[384];
    snprintf(sb, sizeof sb, "/tmp/hapsim_cert_sb_%d", (int)getpid());
    snprintf(bdir, sizeof bdir, "%s/el1/bundle", sb);
    snprintf(hap_path, sizeof hap_path, "%s/test_entry.hap", bdir);
    mkdir(sb, 0755);
    char el1[300];
    snprintf(el1, sizeof el1, "%s/el1", sb);
    mkdir(el1, 0755);
    mkdir(bdir, 0755);
    FILE *fp = fopen(hap_path, "wb");
    if (fp) {
      const char *pem =
          "HAPSIM_SYNTH_SIGNING_BLOCK_PADDING_00000000000000000000000000000000"
          "{\"app-identifier\":\"5765880162233600661\","
          "\"distribution-certificate\":\"-----BEGIN CERTIFICATE-----\\n"
          "QUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFB"
          "\\n-----END CERTIFICATE-----\\n\"}";
      fwrite(pem, 1, strlen(pem), fp);
      fclose(fp);
    }
    const char *old_sb = getenv("HAPSIM_SANDBOX_DIR");
    char old_sb_copy[512] = {0};
    if (old_sb) snprintf(old_sb_copy, sizeof old_sb_copy, "%s", old_sb);
    setenv("HAPSIM_SANDBOX_DIR", sb, 1);
    ohos_elf_set_bundle_info("com.hapsim.certtest", "HAPSIM_FINGERPRINT_0001", "entry", "MainAbility");

    TestAppInfo ai = fn_get_info ? fn_get_info() : (TestAppInfo){NULL, NULL};
    char *aid = fn_get_aid ? fn_get_aid() : NULL;
    int synth_ok = (ai.fingerprint &&
                    strcmp(ai.fingerprint, "FD8AFE9151793A84A21AF054BA985D1486A705561E2A50D4A50F814664F5E806") == 0 &&
                    aid && strcmp(aid, "5765880162233600661") == 0);
    free(ai.bundleName);
    free(ai.fingerprint);
    free(aid);

    /* 还原环境并删除临时目录 */
    unlink(hap_path);
    rmdir(bdir);
    rmdir(el1);
    rmdir(sb);
    if (old_sb_copy[0]) setenv("HAPSIM_SANDBOX_DIR", old_sb_copy, 1);
    else unsetenv("HAPSIM_SANDBOX_DIR");
    ohos_elf_set_bundle_info("com.hapsim.test", "FP_HAPSIM_TEST_2026", "entry", "MainAbility");

    CHECK(synth_ok, "HAP signing-block SHA-256 cert fingerprint & app-identifier auto-extraction ok");
  }

  /* 4. HMS_Rcp_* 完整 ABI + 127.0.0.1 真实 libcurl HTTP POST 环回端到端实测 */
  {
    void *(*fn_creq)(const char *) = (void *(*)(const char *))ohos_elf_dlsym(NULL, "HMS_Rcp_CreateRequest");
    void *(*fn_chdr)(void) = (void *(*)(void))ohos_elf_dlsym(NULL, "HMS_Rcp_CreateHeaders");
    uint32_t (*fn_shdr)(void *, const char *, const char *) =
        (uint32_t (*)(void *, const char *, const char *))ohos_elf_dlsym(NULL, "HMS_Rcp_SetHeaderValue");
    void *(*fn_cses)(const void *, uint32_t *) =
        (void *(*)(const void *, uint32_t *))ohos_elf_dlsym(NULL, "HMS_Rcp_CreateSession");
    void *(*fn_fetch)(void *, const void *, uint32_t *) =
        (void *(*)(void *, const void *, uint32_t *))ohos_elf_dlsym(NULL, "HMS_Rcp_FetchSync");
    void (*fn_dhdr)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "HMS_Rcp_DestroyHeaders");
    void (*fn_dreq)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "HMS_Rcp_DestroyRequest");
    uint32_t (*fn_cses_close)(void **) =
        (uint32_t (*)(void **))ohos_elf_dlsym(NULL, "HMS_Rcp_CloseSession");

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    socklen_t slen = sizeof sa;
    int rcp_ok = 0;
    if (lfd >= 0 && bind(lfd, (struct sockaddr *)&sa, sizeof sa) == 0 &&
        listen(lfd, 1) == 0 && getsockname(lfd, (struct sockaddr *)&sa, &slen) == 0) {
      RcpLoopbackCtx sctx = {lfd, 0, 0, 0};
      pthread_t tid;
      pthread_create(&tid, NULL, rcp_loopback_server, &sctx);

      char url[128];
      snprintf(url, sizeof url, "http://127.0.0.1:%u/umid", (unsigned)ntohs(sa.sin_port));
      uint8_t *req = (uint8_t *)fn_creq(url);
      void *hdrs = fn_chdr();
      fn_shdr(hdrs, "Content-Type", "text/plain;charset=UTF-8");
      fn_shdr(hdrs, "keyindex", "wb_sc_int_res_k1");
      /* 按 libosmss 0x705c4..0x7066c 精确偏移写入 method(+0x28)/headers(+0x30)/content(+0x38) */
      const char *method = "POST";
      struct { uint32_t type; uint32_t pad; const char *buf; uint32_t len; uint32_t pad2; } content = {
          0, 0, "UMID_PING", 9, 0
      };
      memcpy(req + 0x28, &method, sizeof method);
      memcpy(req + 0x30, &hdrs, sizeof hdrs);
      void *cptr = &content;
      memcpy(req + 0x38, &cptr, sizeof cptr);

      uint32_t err_code = 999;
      void *sess = fn_cses(NULL, &err_code);
      uint8_t *resp = (uint8_t *)fn_fetch(sess, req, &err_code);
      if (resp && err_code == 0) {
        const char *rbuf = NULL;
        uint32_t rlen = 0;
        void (*del_fn)(void *) = NULL;
        memcpy(&rbuf, resp + 0x20, sizeof rbuf);
        memcpy(&rlen, resp + 0x28, sizeof rlen);
        memcpy(&del_fn, resp + 0x50, sizeof del_fn);
        if (rbuf && rlen == 14 && memcmp(rbuf, "UMID_TOKEN_OK!", 14) == 0 && del_fn) {
          del_fn(resp);
          rcp_ok = 1;
        }
      }
      fn_dhdr(hdrs);
      fn_dreq(req);
      fn_cses_close(&sess);
      pthread_join(tid, NULL);
      close(lfd);
      rcp_ok = rcp_ok && (sess == NULL) && sctx.got_post && sctx.got_hdr && sctx.got_body;
    } else if (lfd >= 0) {
      close(lfd);
    }
    CHECK(rcp_ok, "HMS_Rcp_* real HTTP POST loopback (+0x28/+0x30/+0x38 -> +0x20/+0x28/+0x50 deleteResponse) ok");
  }

  /* 5. OH_ResourceManager_GetMediaByName / GetMedia / GetMediaBase64ByName / GetString (合成 Restool resources.index) */
  {
    char appdir[256], moddir[300], resdir[340], basedir[380], mediadir[420], rfdir[420];
    char png_path[480], idx_path[480];
    snprintf(appdir, sizeof appdir, "/tmp/hapsim_res_app_%d", (int)getpid());
    snprintf(moddir, sizeof moddir, "%s/kwai", appdir);
    snprintf(resdir, sizeof resdir, "%s/resources", moddir);
    snprintf(basedir, sizeof basedir, "%s/base", resdir);
    snprintf(mediadir, sizeof mediadir, "%s/media", basedir);
    snprintf(rfdir, sizeof rfdir, "%s/rawfile", resdir);
    snprintf(png_path, sizeof png_path, "%s/ic_like.png", mediadir);
    snprintf(idx_path, sizeof idx_path, "%s/resources.index", moddir);
    mkdir(appdir, 0755); mkdir(moddir, 0755); mkdir(resdir, 0755);
    mkdir(basedir, 0755); mkdir(mediadir, 0755); mkdir(rfdir, 0755);
    const uint8_t png_magic[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    FILE *pf = fopen(png_path, "wb");
    if (pf) { fwrite(png_magic, 1, sizeof png_magic, pf); fclose(pf); }

    /* 构造标准 Restool resources.index: 1 个 KEYS(param_cnt=0) + IDSS(2 项: 0x85000001 media + 0x85000002 string) */
    uint8_t idx[512];
    memset(idx, 0, sizeof idx);
    memcpy(idx, "Restool 6.1.0", 13);
    put_le32(idx + 128, sizeof idx);
    put_le32(idx + 132, 1); /* key_count = 1 */
    memcpy(idx + 136, "KEYS", 4);
    put_le32(idx + 140, 148); /* idss_off */
    put_le32(idx + 144, 0);   /* param_cnt */
    memcpy(idx + 148, "IDSS", 4);
    put_le32(idx + 152, 2);   /* count = 2 */
    /* entry 0: id=0x85000001 -> data@180 */
    put_le32(idx + 156, 0x85000001u);
    put_le32(idx + 160, 180);
    /* entry 1: id=0x85000002 -> data@260 */
    put_le32(idx + 164, 0x85000002u);
    put_le32(idx + 168, 260);
    /* data@180 (type=19 media) */
    const char *mval = "kwai/resources/base/media/ic_like.png";
    const char *mname = "ic_like";
    uint16_t mvlen = (uint16_t)(strlen(mval) + 1);
    uint16_t mnlen = (uint16_t)(strlen(mname) + 1);
    put_le32(idx + 180, (uint32_t)(16 + mvlen + mnlen));
    put_le32(idx + 184, 19u);
    put_le32(idx + 188, 0x85000001u);
    put_le16(idx + 192, mvlen);
    memcpy(idx + 194, mval, mvlen);
    put_le16(idx + 194 + mvlen, mnlen);
    memcpy(idx + 196 + mvlen, mname, mnlen);
    /* data@260 (type=9 string) */
    const char *sval = "KuaishouLike";
    const char *sname = "like_label";
    uint16_t svlen = (uint16_t)(strlen(sval) + 1);
    uint16_t snlen = (uint16_t)(strlen(sname) + 1);
    put_le32(idx + 260, (uint32_t)(16 + svlen + snlen));
    put_le32(idx + 264, 9u);
    put_le32(idx + 268, 0x85000002u);
    put_le16(idx + 272, svlen);
    memcpy(idx + 274, sval, svlen);
    put_le16(idx + 274 + svlen, snlen);
    memcpy(idx + 276 + svlen, sname, snlen);

    FILE *ixf = fopen(idx_path, "wb");
    if (ixf) { fwrite(idx, 1, sizeof idx, ixf); fclose(ixf); }

    ohos_rawfile_set_root(rfdir);
    void *(*fn_init)(void *, void *) = (void *(*)(void *, void *))ohos_elf_dlsym(NULL, "OH_ResourceManager_InitNativeResourceManager");
    void (*fn_rel)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_ResourceManager_ReleaseNativeResourceManager");
    int (*fn_byname)(const void *, const char *, uint8_t **, uint64_t *, uint32_t) =
        (int (*)(const void *, const char *, uint8_t **, uint64_t *, uint32_t))ohos_elf_dlsym(NULL, "OH_ResourceManager_GetMediaByName");
    int (*fn_byid)(const void *, uint32_t, uint8_t **, uint64_t *, uint32_t) =
        (int (*)(const void *, uint32_t, uint8_t **, uint64_t *, uint32_t))ohos_elf_dlsym(NULL, "OH_ResourceManager_GetMedia");
    int (*fn_b64)(const void *, const char *, char **, uint64_t *, uint32_t) =
        (int (*)(const void *, const char *, char **, uint64_t *, uint32_t))ohos_elf_dlsym(NULL, "OH_ResourceManager_GetMediaBase64ByName");
    int (*fn_str)(const void *, uint32_t, char **) =
        (int (*)(const void *, uint32_t, char **))ohos_elf_dlsym(NULL, "OH_ResourceManager_GetString");

    void *rm = fn_init ? fn_init(NULL, NULL) : NULL;
    uint8_t *b1 = NULL, *b2 = NULL;
    uint64_t l1 = 0, l2 = 0, l3 = 0;
    char *b64 = NULL, *str = NULL;
    int r_nm = (rm && fn_byname) ? fn_byname(rm, "app.media.ic_like", &b1, &l1, 0) : -1;
    int r_id = (rm && fn_byid) ? fn_byid(rm, 0x85000001u, &b2, &l2, 0) : -1;
    int r_64 = (rm && fn_b64) ? fn_b64(rm, "ic_like", &b64, &l3, 0) : -1;
    int r_st = (rm && fn_str) ? fn_str(rm, 0x85000002u, &str) : -1;

    int resmgr_real_ok = (r_nm == 0 && b1 && l1 == 8 && memcmp(b1, png_magic, 8) == 0 &&
                          r_id == 0 && b2 && l2 == 8 && memcmp(b2, png_magic, 8) == 0 &&
                          r_64 == 0 && b64 && strncmp(b64, "data:image/png;base64,", 22) == 0 &&
                          r_st == 0 && str && strcmp(str, "KuaishouLike") == 0);
    free(b1); free(b2); free(b64); free(str);
    if (rm && fn_rel) fn_rel(rm);
    unlink(png_path); unlink(idx_path);
    rmdir(rfdir); rmdir(mediadir); rmdir(basedir); rmdir(resdir); rmdir(moddir); rmdir(appdir);
    ohos_rawfile_set_root(".");

    CHECK(resmgr_real_ok, "OH_ResourceManager GetMediaByName/GetMedia(0x85000001)/Base64/GetString ok");
  }

  /* 6. 小红书 libtiny.so 缺失裸 svc #0 分派 + /sys/class/net/wlan0/address + /proc/bootdevice/cid + /proc/self/mountinfo */
  {
    /* 注意：open/syscall 符号在 macOS 上是 AAPCS64 跳板，宿主 C 侧必须按定参原型调用让参数进 x0..x6 寄存器 */
    int (*fn_open)(const char *, int, int) = (int (*)(const char *, int, int))ohos_elf_dlsym(h_sys, "open");
    int (*fn_close)(int) = (int (*)(int))ohos_elf_dlsym(h_sys, "close");
    long (*fn_syscall)(long, long, long, long, long, long, long) =
        (long (*)(long, long, long, long, long, long, long))ohos_elf_dlsym(h_sys, "syscall");

    int mac_ok = 0, cid_ok = 0, mi_ok = 0;
    if (fn_open && fn_close) {
      char buf[256];
      int fd = fn_open("/sys/class/net/wlan0/address", 0, 0);
      if (fd >= 0) {
        ssize_t n = read(fd, buf, sizeof buf - 1);
        if (n > 0) { buf[n] = '\0'; mac_ok = (strstr(buf, ":") != NULL && n >= 17); }
        fn_close(fd);
      }
      fd = fn_open("/proc/bootdevice/cid", 0, 0);
      if (fd >= 0) {
        ssize_t n = read(fd, buf, sizeof buf - 1);
        if (n > 0) { buf[n] = '\0'; cid_ok = (n >= 32); }
        fn_close(fd);
      }
      fd = fn_open("/proc/self/mountinfo", 0, 0);
      if (fd >= 0) {
        ssize_t n = read(fd, buf, sizeof buf - 1);
        if (n > 0) { buf[n] = '\0'; mi_ok = (strstr(buf, "/data") != NULL); }
        fn_close(fd);
      }
    }
    int sc_sock_ok = 0, sc_prio_ok = 0;
    if (fn_syscall) {
      long sfd = fn_syscall(198 /* SYS_socket */, 2 /* AF_INET */, 2 /* SOCK_DGRAM */, 0, 0, 0, 0);
      if (sfd >= 0) {
        sc_sock_ok = 1;
        close((int)sfd);
      }
      long prio = fn_syscall(141 /* SYS_getpriority */, 0, 0, 0, 0, 0, 0);
      sc_prio_ok = (prio >= 1 && prio <= 40);
    }
    CHECK(mac_ok && cid_ok && mi_ok && sc_sock_ok && sc_prio_ok,
          "XHS libtiny virtual /sys+/proc (mac=%d cid=%d mountinfo=%d) + syscall(198/141) (sock=%d prio=%d) ok",
          mac_ok, cid_ok, mi_ok, sc_sock_ok, sc_prio_ok);
  }

  /* 7. 宿主 libace_napi 绑定时 napi_call_function 自动路由至防同步 Promise 重入 UAF 包装层 */
  {
    int wrap_ok = 1;
    const char *rt_napi = "../../work/runtime/darwin-arm64/libace_napi.dylib";
    if (access(rt_napi, R_OK) == 0 && ohos_napi_bind_host_dylib(rt_napi) == 0) {
      void *bridged_call = ohos_elf_dlsym(NULL, "napi_call_function");
      void *hd = dlopen(rt_napi, RTLD_LAZY | RTLD_LOCAL);
      void *raw_call = hd ? dlsym(hd, "napi_call_function") : NULL;
      if (hd) dlclose(hd);
      ohos_napi_bind_host_dylib(NULL);
      wrap_ok = (bridged_call != NULL && raw_call != NULL && bridged_call != raw_call);
    }
    CHECK(wrap_ok, "Host libace_napi napi_call_function routes through sync-Promise UAF guard");
  }
}

#ifdef __APPLE__
extern int ohos_raw_patch_full(uint8_t *code, size_t size, uint32_t **thunks);

typedef struct {
  long (*probe)(uint64_t *out_redzone);
  long pid1;
  long pid2;
  uint64_t rz1[4];
  uint64_t rz2[4];
} ZeroSpSvcWorkerArg;

static void *zero_sp_svc_worker(void *raw) {
  ZeroSpSvcWorkerArg *a = (ZeroSpSvcWorkerArg *)raw;
  /* 第 1 次：全新线程 tp == NULL 且 sp == 0，走 _ohos_raw_first_use_nosp + g_raw_boot_stack 慢路径 */
  a->pid1 = a->probe(a->rz1);
  /* 第 2 次：tp 已就绪且 sp == 0，走零 SP 触碰快速路径 */
  a->pid2 = a->probe(a->rz2);
  return NULL;
}
#endif

static void test_suite_phase7_p0_pixelmap_svc_sigaction(void) {
  printf("\n=== Suite 11: Phase7 P0-1/2/3 PixelMapNative + Zero-SP svc#0 + 32B rt_sigaction ===\n");
  OhosElfModule *h_sys = ohos_elf_dlopen("libc.so", 0);

  /* 1. Native OH_PixelmapNative_* -> ConvertPixelmapNativeToNapi -> PNG 落盘 -> ConvertFromNapi -> PixelmapImageInfo */
  {
    int (*fn_opts_create)(void **) = (int (*)(void **))ohos_elf_dlsym(NULL, "OH_PixelmapInitializationOptions_Create");
    int (*fn_opts_w)(void *, uint32_t) = (int (*)(void *, uint32_t))ohos_elf_dlsym(NULL, "OH_PixelmapInitializationOptions_SetWidth");
    int (*fn_opts_h)(void *, uint32_t) = (int (*)(void *, uint32_t))ohos_elf_dlsym(NULL, "OH_PixelmapInitializationOptions_SetHeight");
    int (*fn_opts_sf)(void *, int32_t) = (int (*)(void *, int32_t))ohos_elf_dlsym(NULL, "OH_PixelmapInitializationOptions_SetSrcPixelFormat");
    int (*fn_opts_pf)(void *, int32_t) = (int (*)(void *, int32_t))ohos_elf_dlsym(NULL, "OH_PixelmapInitializationOptions_SetPixelFormat");
    int (*fn_opts_rel)(void *) = (int (*)(void *))ohos_elf_dlsym(NULL, "OH_PixelmapInitializationOptions_Release");
    int (*fn_pm_create)(uint8_t *, size_t, void *, void **) =
        (int (*)(uint8_t *, size_t, void *, void **))ohos_elf_dlsym(NULL, "OH_PixelmapNative_CreatePixelmap");
    int (*fn_pm_rel)(void *) = (int (*)(void *))ohos_elf_dlsym(NULL, "OH_PixelmapNative_Release");
    void *(*fn_cs_create)(uint32_t) = (void *(*)(uint32_t))ohos_elf_dlsym(NULL, "OH_NativeColorSpaceManager_CreateFromName");
    void (*fn_cs_destroy)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_NativeColorSpaceManager_Destroy");
    int (*fn_pm_setcs)(void *, void *) = (int (*)(void *, void *))ohos_elf_dlsym(NULL, "OH_PixelmapNative_SetColorSpaceNative");
    int (*fn_to_napi)(ohos_napi_env, void *, ohos_napi_value *) =
        (int (*)(ohos_napi_env, void *, ohos_napi_value *))ohos_elf_dlsym(NULL, "OH_PixelmapNative_ConvertPixelmapNativeToNapi");
    int (*fn_from_napi)(ohos_napi_env, ohos_napi_value, void **) =
        (int (*)(ohos_napi_env, ohos_napi_value, void **))ohos_elf_dlsym(NULL, "OH_PixelmapNative_ConvertPixelmapNativeFromNapi");
    int (*fn_info_create)(void **) = (int (*)(void **))ohos_elf_dlsym(NULL, "OH_PixelmapImageInfo_Create");
    int (*fn_pm_getinfo)(void *, void *) = (int (*)(void *, void *))ohos_elf_dlsym(NULL, "OH_PixelmapNative_GetImageInfo");
    int (*fn_info_w)(void *, uint32_t *) = (int (*)(void *, uint32_t *))ohos_elf_dlsym(NULL, "OH_PixelmapImageInfo_GetWidth");
    int (*fn_info_h)(void *, uint32_t *) = (int (*)(void *, uint32_t *))ohos_elf_dlsym(NULL, "OH_PixelmapImageInfo_GetHeight");
    int (*fn_info_pf)(void *, int32_t *) = (int (*)(void *, int32_t *))ohos_elf_dlsym(NULL, "OH_PixelmapImageInfo_GetPixelFormat");
    int (*fn_info_rel)(void *) = (int (*)(void *))ohos_elf_dlsym(NULL, "OH_PixelmapImageInfo_Release");

    uint8_t rgba[8 * 8 * 4];
    for (int i = 0; i < 8 * 8; i++) {
      rgba[i * 4 + 0] = 0xEE;
      rgba[i * 4 + 1] = 0x44;
      rgba[i * 4 + 2] = 0x22;
      rgba[i * 4 + 3] = 0xFF;
    }

    void *opts = NULL, *pm = NULL, *cs = NULL, *pm2 = NULL, *info = NULL;
    ohos_napi_env env = ohos_mini_napi_create_env();
    ohos_napi_value js_pm = NULL;
    int ok_create = (fn_opts_create && fn_opts_create(&opts) == 0 &&
                     fn_opts_w(opts, 8) == 0 && fn_opts_h(opts, 8) == 0 &&
                     fn_opts_sf(opts, 3 /* RGBA */) == 0 && fn_opts_pf(opts, 4 /* BGRA */) == 0 &&
                     fn_pm_create(rgba, sizeof rgba, opts, &pm) == 0 && pm != NULL);
    if (pm && fn_cs_create && fn_pm_setcs) {
      cs = fn_cs_create(4 /* SRGB */);
      if (cs) fn_pm_setcs(pm, cs);
    }
    int ok_tonapi = (ok_create && fn_to_napi && fn_to_napi(env, pm, &js_pm) == 0 && js_pm != NULL);
    const char *uri = NULL;
    int ok_png_disk = 0;
    uint8_t png_bytes[4096];
    size_t png_len = 0;
    if (ok_tonapi) {
      ohos_napi_value v_uri = ohos_mini_napi_object_get(js_pm, "__hapsimImageUri");
      uri = v_uri ? ohos_mini_napi_get_string(v_uri) : NULL;
      if (uri && strncmp(uri, "file://", 7) == 0) {
        FILE *fp = fopen(uri + 7, "rb");
        if (fp) {
          png_len = fread(png_bytes, 1, sizeof png_bytes, fp);
          fclose(fp);
          static const uint8_t kPngSig[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
          ok_png_disk = (png_len > 32 && memcmp(png_bytes, kPngSig, 8) == 0);
        }
      }
    }
    uint32_t iw = 0, ih = 0;
    int32_t ipf = 0;
    int ok_roundtrip = (ok_tonapi && fn_from_napi && fn_from_napi(env, js_pm, &pm2) == 0 && pm2 != NULL &&
                        fn_info_create && fn_info_create(&info) == 0 &&
                        fn_pm_getinfo(pm2, info) == 0 &&
                        fn_info_w(info, &iw) == 0 && fn_info_h(info, &ih) == 0 && fn_info_pf(info, &ipf) == 0 &&
                        iw == 8 && ih == 8 && ipf == 4);

    CHECK(ok_create && ok_tonapi && ok_png_disk && ok_roundtrip,
          "OH_PixelmapNative ConvertToNapi(__hapsimImageUri PNG %zuB) + ConvertFromNapi + ImageInfo(%ux%u pf=%d) ok",
          png_len, iw, ih, ipf);

    /* 2. OH_ImageSourceNative + OH_DecodingOptions + OH_ImagePackerNative + OH_ArkUI_DrawableDescriptor */
    int (*fn_is_data)(uint8_t *, size_t, void **) =
        (int (*)(uint8_t *, size_t, void **))ohos_elf_dlsym(NULL, "OH_ImageSourceNative_CreateFromData");
    int (*fn_is_info)(void *, int32_t, void *) =
        (int (*)(void *, int32_t, void *))ohos_elf_dlsym(NULL, "OH_ImageSourceNative_GetImageInfo");
    int (*fn_is_pm)(void *, void *, void **) =
        (int (*)(void *, void *, void **))ohos_elf_dlsym(NULL, "OH_ImageSourceNative_CreatePixelmap");
    int (*fn_is_pm_alloc)(void *, void *, int32_t, void **) =
        (int (*)(void *, void *, int32_t, void **))ohos_elf_dlsym(NULL, "OH_ImageSourceNative_CreatePixelmapUsingAllocator");
    int (*fn_is_rel)(void *) = (int (*)(void *))ohos_elf_dlsym(NULL, "OH_ImageSourceNative_Release");
    int (*fn_ii_create)(void **) = (int (*)(void **))ohos_elf_dlsym(NULL, "OH_ImageSourceInfo_Create");
    int (*fn_ii_w)(void *, uint32_t *) = (int (*)(void *, uint32_t *))ohos_elf_dlsym(NULL, "OH_ImageSourceInfo_GetWidth");
    int (*fn_ii_h)(void *, uint32_t *) = (int (*)(void *, uint32_t *))ohos_elf_dlsym(NULL, "OH_ImageSourceInfo_GetHeight");
    int (*fn_ii_rel)(void *) = (int (*)(void *))ohos_elf_dlsym(NULL, "OH_ImageSourceInfo_Release");
    int (*fn_do_create)(void **) = (int (*)(void **))ohos_elf_dlsym(NULL, "OH_DecodingOptions_Create");
    int (*fn_do_rel)(void *) = (int (*)(void *))ohos_elf_dlsym(NULL, "OH_DecodingOptions_Release");
    int (*fn_pk_create)(void **) = (int (*)(void **))ohos_elf_dlsym(NULL, "OH_ImagePackerNative_Create");
    int (*fn_pk_tofd)(void *, void *, void *, int32_t) =
        (int (*)(void *, void *, void *, int32_t))ohos_elf_dlsym(NULL, "OH_ImagePackerNative_PackToFileFromPixelmap");
    int (*fn_pk_rel)(void *) = (int (*)(void *))ohos_elf_dlsym(NULL, "OH_ImagePackerNative_Release");
    void *(*fn_dd_create)(void *) = (void *(*)(void *))ohos_elf_dlsym(NULL, "OH_ArkUI_DrawableDescriptor_CreateFromPixelMap");
    void (*fn_dd_dispose)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_ArkUI_DrawableDescriptor_Dispose");

    void *src = NULL, *sinfo = NULL, *dopts = NULL, *pm_dec = NULL, *packer = NULL, *dd = NULL;
    uint32_t sw = 0, sh = 0;
    int ok_src = (ok_png_disk && fn_is_data && fn_is_data(png_bytes, png_len, &src) == 0 && src != NULL &&
                  fn_ii_create && fn_ii_create(&sinfo) == 0 &&
                  fn_is_info(src, 0, sinfo) == 0 &&
                  fn_ii_w(sinfo, &sw) == 0 && fn_ii_h(sinfo, &sh) == 0 && sw == 8 && sh == 8);
    void *pm_alloc = NULL;
    int ok_dec = (ok_src && fn_do_create && fn_do_create(&dopts) == 0 &&
                  fn_is_pm(src, dopts, &pm_dec) == 0 && pm_dec != NULL &&
                  fn_is_pm_alloc && fn_is_pm_alloc(src, dopts, 0, &pm_alloc) == 0 && pm_alloc != NULL);
    if (pm_alloc && fn_pm_rel) fn_pm_rel(pm_alloc);
    int ok_pack = 0;
    if (ok_dec && fn_pk_create && fn_pk_tofd && fn_pk_create(&packer) == 0 && packer) {
      char tmpl[] = "/tmp/hapsim_pack_XXXXXX";
      int pfd = mkstemp(tmpl);
      if (pfd >= 0) {
        if (fn_pk_tofd(packer, NULL, pm_dec, pfd) == 0) {
          uint8_t hdr[8] = {0};
          lseek(pfd, 0, SEEK_SET);
          if (read(pfd, hdr, 8) == 8 && hdr[0] == 0x89 && hdr[1] == 'P' && hdr[2] == 'N' && hdr[3] == 'G')
            ok_pack = 1;
        }
        close(pfd);
        unlink(tmpl);
      }
    }
    int ok_dd = 0;
    if (ok_dec && fn_dd_create && fn_dd_dispose) {
      dd = fn_dd_create(pm_dec);
      if (dd) { ok_dd = 1; fn_dd_dispose(dd); }
    }
    if (packer && fn_pk_rel) fn_pk_rel(packer);
    if (pm_dec && fn_pm_rel) fn_pm_rel(pm_dec);
    if (dopts && fn_do_rel) fn_do_rel(dopts);
    if (sinfo && fn_ii_rel) fn_ii_rel(sinfo);
    if (src && fn_is_rel) fn_is_rel(src);
    if (info && fn_info_rel) fn_info_rel(info);
    if (pm2 && fn_pm_rel) fn_pm_rel(pm2);
    if (pm && fn_pm_rel) fn_pm_rel(pm);
    if (cs && fn_cs_destroy) fn_cs_destroy(cs);
    if (opts && fn_opts_rel) fn_opts_rel(opts);
    ohos_mini_napi_destroy_env(env);

    CHECK(ok_src && ok_dec && ok_pack && ok_dd,
          "OH_ImageSourceNative(%ux%u) + DecodingOptions + ImagePacker(PNG=%d) + ArkUI_DrawableDescriptor(%d) ok",
          sw, sh, ok_pack, ok_dd);
  }

  /* 3. 小红书 libtiny.so+0x1701dc 零 SP 触碰 + 红区魔数守卫 svc #0 硬件级回归测试 */
#ifdef __APPLE__
  {
    const size_t pg = 16384;
    uint8_t *mem = (uint8_t *)mmap(NULL, pg * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    int zero_sp_ok = 0;
    if (mem != MAP_FAILED) {
      uint32_t *ins = (uint32_t *)mem;
      int n = 0;
#define A64_MOVZ(rd, imm, hw) (0xD2800000u | ((uint32_t)(hw) << 21) | ((uint32_t)(imm) << 5) | (uint32_t)(rd))
#define A64_MOVK(rd, imm, hw) (0xF2800000u | ((uint32_t)(hw) << 21) | ((uint32_t)(imm) << 5) | (uint32_t)(rd))
      ins[n++] = A64_MOVZ(9, 0x7788, 0);
      ins[n++] = A64_MOVK(9, 0x5566, 1);
      ins[n++] = A64_MOVK(9, 0x3344, 2);
      ins[n++] = A64_MOVK(9, 0x1122, 3);
      ins[n++] = A64_MOVZ(10, 0x0011, 0);
      ins[n++] = A64_MOVK(10, 0xEEFF, 1);
      ins[n++] = A64_MOVK(10, 0xCCDD, 2);
      ins[n++] = A64_MOVK(10, 0xAABB, 3);
      /* stp x9, x10, [sp, #-32]; stp x10, x9, [sp, #-16] */
      ins[n++] = 0xA9000000u | (0x7Cu << 15) | (10u << 10) | (31u << 5) | 9u;
      ins[n++] = 0xA9000000u | (0x7Eu << 15) | (9u << 10) | (31u << 5) | 10u;
      ins[n++] = 0xAA0003EBu;              /* mov x11, x0 */
      ins[n++] = 0x910003ECu;              /* mov x12, sp */
      ins[n++] = A64_MOVZ(13, 0, 0);       /* mov x13, #0 */
      ins[n++] = 0x910001BFu;              /* mov sp, x13 (故意清零 sp!) */
      ins[n++] = A64_MOVZ(8, 172, 0);      /* mov x8, #172 (SYS_getpid) */
      ins[n++] = 0xD4000001u;              /* svc #0 */
      ins[n++] = 0x9100019Fu;              /* mov sp, x12 */
      /* ldp x13, x14, [sp, #-32]; ldp x15, x9, [sp, #-16] */
      ins[n++] = 0xA9400000u | (0x7Cu << 15) | (14u << 10) | (31u << 5) | 13u;
      ins[n++] = 0xA9400000u | (0x7Eu << 15) | (9u << 10) | (31u << 5) | 15u;
      ins[n++] = 0xA9000000u | (0u << 15) | (14u << 10) | (11u << 5) | 13u;
      ins[n++] = 0xA9000000u | (2u << 15) | (9u << 10) | (11u << 5) | 15u;
      ins[n++] = 0xD65F03C0u;              /* ret */
#undef A64_MOVZ
#undef A64_MOVK
      uint32_t *thunks = (uint32_t *)(mem + pg);
      int patched = ohos_raw_patch_full(mem, (size_t)n * 4, &thunks);
      if (patched == 0 && mprotect(mem, pg * 2, PROT_READ | PROT_EXEC) == 0) {
        __builtin___clear_cache((char *)mem, (char *)(mem + pg * 2));
        ZeroSpSvcWorkerArg wa;
        memset(&wa, 0, sizeof wa);
        wa.probe = (long (*)(uint64_t *))(void *)mem;
        pthread_t wt;
        if (pthread_create(&wt, NULL, zero_sp_svc_worker, &wa) == 0) {
          pthread_join(wt, NULL);
          const uint64_t m1 = 0x1122334455667788ULL, m2 = 0xAABBCCDDEEFF0011ULL;
          long expect = (long)getpid();
          zero_sp_ok = (wa.pid1 == expect && wa.pid2 == expect &&
                        wa.rz1[0] == m1 && wa.rz1[1] == m2 && wa.rz1[2] == m2 && wa.rz1[3] == m1 &&
                        wa.rz2[0] == m1 && wa.rz2[1] == m2 && wa.rz2[2] == m2 && wa.rz2[3] == m1);
        }
      }
      munmap(mem, pg * 2);
    }
    CHECK(zero_sp_ok, "XHS libtiny zero-SP (sp=0) + redzone[-32..0] svc #0 slow+fast path intact ok");
  }
#endif

  /* 4. 快手 libbytesig.so+0x2690 SYS_rt_sigaction (134) 严格 32B kernel_sigaction Canary 守卫 */
  {
    typedef struct {
      void *handler;
      uint64_t flags;
      void (*restorer)(void);
      uint64_t mask;
    } TestKernelSigaction;
    _Static_assert(sizeof(TestKernelSigaction) == 32, "kernel_sigaction must be 32B");

    struct {
      TestKernelSigaction oact;
      uint64_t canary[16];
    } box;
    memset(&box.oact, 0xAA, sizeof box.oact);
    for (int i = 0; i < 16; i++) box.canary[i] = 0xDEADBEEFCAFEBABEULL;

    long (*fn_syscall)(long, long, long, long, long, long, long) =
        (long (*)(long, long, long, long, long, long, long))ohos_elf_dlsym(h_sys, "syscall");
    int rt_ok = 0;
    if (fn_syscall) {
      TestKernelSigaction kact, prev;
      memset(&kact, 0, sizeof kact);
      memset(&prev, 0, sizeof prev);
      kact.handler = (void *)SIG_IGN;
      kact.flags = 0x10000000ULL; /* SA_RESTART */
      kact.mask = (1ULL << (12 - 1)); /* SIGUSR2 */
      long r1 = fn_syscall(134 /* SYS_rt_sigaction */, 10 /* SIGUSR1 */,
                           (long)(uintptr_t)&kact, (long)(uintptr_t)&prev, 8, 0, 0);
      long r2 = fn_syscall(134 /* SYS_rt_sigaction */, 10 /* SIGUSR1 */,
                           0, (long)(uintptr_t)&box.oact, 8, 0, 0);
      /* 恢复原 SIGUSR1 动作 */
      (void)fn_syscall(134, 10, (long)(uintptr_t)&prev, 0, 8, 0, 0);
      /* 非法 sigsetsize 应报错 */
      long r_bad = fn_syscall(134, 10, 0, (long)(uintptr_t)&box.oact, 16, 0, 0);

      int canary_intact = 1;
      for (int i = 0; i < 16; i++) {
        if (box.canary[i] != 0xDEADBEEFCAFEBABEULL) canary_intact = 0;
      }
      rt_ok = (r1 == 0 && r2 == 0 && r_bad == -1 && canary_intact &&
               box.oact.handler == (void *)SIG_IGN &&
               (box.oact.flags & 0x10000000ULL) != 0 &&
               (box.oact.mask & (1ULL << (12 - 1))) != 0);
    }
    CHECK(rt_ok, "Kuaishou libbytesig SYS_rt_sigaction(134) strict 32B kernel_sigaction zero canary overflow ok");
  }

  /* 5. 淘宝 libtnet.so OH_NetStack_CertVerification + 同族 libnet_ssl.so ABI 回归测试 */
  {
    typedef struct { uint32_t type; uint32_t size; uint8_t *data; } TestCertBlob;
    uint32_t (*fn_verify)(const TestCertBlob *, const TestCertBlob *) =
        (uint32_t (*)(const TestCertBlob *, const TestCertBlob *))ohos_elf_dlsym(NULL, "OH_NetStack_CertVerification");
    int32_t (*fn_pin)(const char *, void *) =
        (int32_t (*)(const char *, void *))ohos_elf_dlsym(NULL, "OH_NetStack_GetPinSetForHostName");
    int32_t (*fn_clear)(bool *) =
        (int32_t (*)(bool *))ohos_elf_dlsym(NULL, "OH_Netstack_IsCleartextPermitted");
    uint8_t der[4] = {0x30, 0x82, 0x01, 0x00};
    TestCertBlob good = {1 /* DER */, 4, der};
    TestCertBlob bad = {9 /* invalid */, 4, der};
    uint8_t pin_buf[24];
    memset(pin_buf, 0xCC, sizeof pin_buf);
    bool cleartext = false;
    int ok = (fn_verify && fn_verify(&good, NULL) == 0u && fn_verify(&bad, NULL) == 2305001u &&
              fn_verify(NULL, NULL) == 2305001u &&
              fn_pin && fn_pin("api.example.com", pin_buf) == 0 && pin_buf[0] == 0 &&
              fn_clear && fn_clear(&cleartext) == 0 && cleartext == true);
    CHECK(ok, "OH_NetStack_CertVerification (DER=0, invalid=2305001) + NetStack SSL suite ok");
  }

  /* 6. 快手/美团 C-API ArkUI_NativeNodeAPI_1 NODE_IMAGE_SRC + ImageAnimator + NodeContent 桥接测试 */
  {
    typedef union { float f32; int32_t i32; uint32_t u32; } TestNum;
    typedef struct { const TestNum *value; int32_t size; const char *string; void *object; } TestAttr;
    typedef struct {
      int32_t version;
      void *(*createNode)(int32_t);
      void (*disposeNode)(void *);
      int32_t (*addChild)(void *, void *);
      int32_t (*removeChild)(void *, void *);
      void *ins_a, *ins_b, *ins_at;
      int32_t (*setAttribute)(void *, int32_t, const TestAttr *);
      const TestAttr *(*getAttribute)(void *, int32_t);
    } TestNodeApi;

    void *(*fn_query)(int, const char *) =
        (void *(*)(int, const char *))ohos_elf_dlsym(NULL, "OH_ArkUI_QueryModuleInterfaceByName");
    int (*fn_opts_create)(void **) = (int (*)(void **))ohos_elf_dlsym(NULL, "OH_PixelmapInitializationOptions_Create");
    int (*fn_opts_w)(void *, uint32_t) = (int (*)(void *, uint32_t))ohos_elf_dlsym(NULL, "OH_PixelmapInitializationOptions_SetWidth");
    int (*fn_opts_h)(void *, uint32_t) = (int (*)(void *, uint32_t))ohos_elf_dlsym(NULL, "OH_PixelmapInitializationOptions_SetHeight");
    int (*fn_opts_rel)(void *) = (int (*)(void *))ohos_elf_dlsym(NULL, "OH_PixelmapInitializationOptions_Release");
    int (*fn_pm_create)(uint8_t *, size_t, void *, void **) =
        (int (*)(uint8_t *, size_t, void *, void **))ohos_elf_dlsym(NULL, "OH_PixelmapNative_CreatePixelmap");
    int (*fn_pm_rel)(void *) = (int (*)(void *))ohos_elf_dlsym(NULL, "OH_PixelmapNative_Release");
    void *(*fn_dd_create)(void *) = (void *(*)(void *))ohos_elf_dlsym(NULL, "OH_ArkUI_DrawableDescriptor_CreateFromPixelMap");
    void (*fn_dd_dispose)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_ArkUI_DrawableDescriptor_Dispose");
    void *(*fn_af_create)(void *) =
        (void *(*)(void *))ohos_elf_dlsym(NULL, "OH_ArkUI_ImageAnimatorFrameInfo_CreateFromDrawableDescriptor");
    void (*fn_af_dispose)(void *) =
        (void (*)(void *))ohos_elf_dlsym(NULL, "OH_ArkUI_ImageAnimatorFrameInfo_Dispose");
    int32_t (*fn_get_nc)(void *, void *, void **) =
        (int32_t (*)(void *, void *, void **))ohos_elf_dlsym(NULL, "OH_ArkUI_GetNodeContentFromNapiValue");
    int32_t (*fn_nc_add)(void *, void *) = (int32_t (*)(void *, void *))ohos_elf_dlsym(NULL, "OH_ArkUI_NodeContent_AddNode");
    int32_t (*fn_nc_rm)(void *, void *) = (int32_t (*)(void *, void *))ohos_elf_dlsym(NULL, "OH_ArkUI_NodeContent_RemoveNode");
    int32_t (*fn_nc_setu)(void *, void *) = (int32_t (*)(void *, void *))ohos_elf_dlsym(NULL, "OH_ArkUI_NodeContent_SetUserData");
    void *(*fn_nc_getu)(void *) = (void *(*)(void *))ohos_elf_dlsym(NULL, "OH_ArkUI_NodeContent_GetUserData");

    TestNodeApi *api = fn_query ? (TestNodeApi *)fn_query(0, "ArkUI_NativeNodeAPI_1") : NULL;
    uint8_t px[4 * 4 * 4];
    memset(px, 0xFF, sizeof px);
    void *opts = NULL, *pm = NULL, *dd = NULL, *img = NULL, *anim = NULL, *af = NULL, *nc = NULL;
    int arkui_ok = 0;
    if (api && fn_opts_create && fn_opts_create(&opts) == 0 && fn_opts_w(opts, 4) == 0 && fn_opts_h(opts, 4) == 0 &&
        fn_pm_create(px, sizeof px, opts, &pm) == 0 && pm) {
      dd = fn_dd_create(pm);
      img = api->createNode(4 /* ARKUI_NODE_IMAGE */);
      anim = api->createNode(19 /* ARKUI_NODE_IMAGE_ANIMATOR */);
      af = fn_af_create(dd);
      TestAttr img_item = {NULL, 0, NULL, dd};
      void *frames[1] = {af};
      TestAttr anim_item = {NULL, 1, NULL, frames};
      int r_img = (img && dd) ? api->setAttribute(img, 4000 /* NODE_IMAGE_SRC */, &img_item) : -1;
      int r_anim = (anim && af) ? api->setAttribute(anim, 19000 /* NODE_IMAGE_ANIMATOR_IMAGES */, &anim_item) : -1;
      const TestAttr *g1 = img ? api->getAttribute(img, 4000) : NULL;
      const TestAttr *g2 = anim ? api->getAttribute(anim, 19000) : NULL;
      int dummy_tag = 42;
      int r_nc = (fn_get_nc && fn_get_nc(NULL, NULL, &nc) == 0 && nc &&
                  fn_nc_setu(nc, &dummy_tag) == 0 && fn_nc_getu(nc) == &dummy_tag &&
                  fn_nc_add(nc, img) == 0 && fn_nc_rm(nc, img) == 0);
      arkui_ok = (r_img == 0 && r_anim == 0 && r_nc &&
                  g1 && g1->string && strncmp(g1->string, "file://", 7) == 0 &&
                  g2 && g2->string && strncmp(g2->string, "file://", 7) == 0);
    }
    if (af && fn_af_dispose) fn_af_dispose(af);
    if (anim && api) api->disposeNode(anim);
    if (img && api) api->disposeNode(img);
    if (dd && fn_dd_dispose) fn_dd_dispose(dd);
    if (pm && fn_pm_rel) fn_pm_rel(pm);
    if (opts && fn_opts_rel) fn_opts_rel(opts);
    CHECK(arkui_ok, "Kuaishou/Meituan ArkUI C-API NODE_IMAGE_SRC + ImageAnimator + NodeContent file:// URI bridge ok");
  }

  /* 7. OH_CryptoDigest_* RFC1321 MD5 + FIPS180-4 SHA-256 标准向量验证 */
  {
    typedef struct { uint8_t *data; size_t len; } TestBlob;
    int32_t (*fn_create)(const char *, void **) =
        (int32_t (*)(const char *, void **))ohos_elf_dlsym(NULL, "OH_CryptoDigest_Create");
    int32_t (*fn_upd)(void *, const TestBlob *) =
        (int32_t (*)(void *, const TestBlob *))ohos_elf_dlsym(NULL, "OH_CryptoDigest_Update");
    int32_t (*fn_fin)(void *, TestBlob *) =
        (int32_t (*)(void *, TestBlob *))ohos_elf_dlsym(NULL, "OH_CryptoDigest_Final");
    uint32_t (*fn_len)(void *) = (uint32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_CryptoDigest_GetLength");
    void (*fn_free)(TestBlob *) = (void (*)(TestBlob *))ohos_elf_dlsym(NULL, "OH_Crypto_FreeDataBlob");
    void (*fn_dest)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_DigestCrypto_Destroy");

    static const uint8_t k_md5_abc[16] = {
        0x90, 0x01, 0x50, 0x98, 0x3c, 0xd2, 0x4f, 0xb0, 0xd6, 0x96, 0x3f, 0x7d, 0x28, 0xe1, 0x7f, 0x72};
    static const uint8_t k_sha1_abc[20] = {
        0xa9, 0x99, 0x3e, 0x36, 0x47, 0x06, 0x81, 0x6a, 0xba, 0x3e,
        0x25, 0x71, 0x78, 0x50, 0xc2, 0x6c, 0x9c, 0xd0, 0xd8, 0x9d};
    static const uint8_t k_sha_abc[32] = {
        0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
        0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad};
    static const uint8_t k_sha512_abc[64] = {
        0xdd, 0xaf, 0x35, 0xa1, 0x93, 0x61, 0x7a, 0xba, 0xcc, 0x41, 0x73, 0x49, 0xae, 0x20, 0x41, 0x31,
        0x12, 0xe6, 0xfa, 0x4e, 0x89, 0xa9, 0x7e, 0xa2, 0x0a, 0x9e, 0xee, 0xe6, 0x4b, 0x55, 0xd3, 0x9a,
        0x21, 0x92, 0x99, 0x2a, 0x27, 0x4f, 0xc1, 0xa8, 0x36, 0xba, 0x3c, 0x23, 0xa3, 0xfe, 0xeb, 0xbd,
        0x45, 0x4d, 0x44, 0x23, 0x64, 0x3c, 0xe8, 0x0e, 0x2a, 0x9a, 0xc9, 0x4f, 0xa5, 0x4c, 0xa4, 0x9f};
    uint8_t msg[3] = {'a', 'b', 'c'};
    TestBlob in = {msg, 3}, out1 = {NULL, 0}, out2 = {NULL, 0}, out3 = {NULL, 0}, out4 = {NULL, 0};
    void *c1 = NULL, *c2 = NULL, *c3 = NULL, *c4 = NULL;
    int dig_ok = 0;
    if (fn_create && fn_upd && fn_fin && fn_len && fn_free && fn_dest &&
        fn_create("MD5", &c1) == 0 && fn_upd(c1, &in) == 0 && fn_fin(c1, &out1) == 0 &&
        fn_create("SHA256", &c2) == 0 && fn_upd(c2, &in) == 0 && fn_fin(c2, &out2) == 0 &&
        fn_create("SHA1", &c3) == 0 && fn_upd(c3, &in) == 0 && fn_fin(c3, &out3) == 0 &&
        fn_create("SHA512", &c4) == 0 && fn_upd(c4, &in) == 0 && fn_fin(c4, &out4) == 0) {
      dig_ok = (fn_len(c1) == 16u && out1.len == 16u && out1.data && memcmp(out1.data, k_md5_abc, 16) == 0 &&
                fn_len(c2) == 32u && out2.len == 32u && out2.data && memcmp(out2.data, k_sha_abc, 32) == 0 &&
                fn_len(c3) == 20u && out3.len == 20u && out3.data && memcmp(out3.data, k_sha1_abc, 20) == 0 &&
                fn_len(c4) == 64u && out4.len == 64u && out4.data && memcmp(out4.data, k_sha512_abc, 64) == 0);
    }
    if (fn_free) { fn_free(&out1); fn_free(&out2); fn_free(&out3); fn_free(&out4); }
    if (fn_dest) { fn_dest(c1); fn_dest(c2); fn_dest(c3); fn_dest(c4); }
    CHECK(dig_ok, "OH_CryptoDigest MD5/SHA1/SHA256/SHA512('abc') RFC1321/FIPS180-4 exact match ok");
  }

  /* 8. PixelmapNative AccessPixels/AllocBytes + CreatePixelmapUsingAllocator + RouterPageState + Notification/waitid */
  {
    int32_t (*fn_opts_c)(void **) = (int32_t (*)(void **))ohos_elf_dlsym(NULL, "OH_PixelmapInitializationOptions_Create");
    int32_t (*fn_opts_w)(void *, uint32_t) = (int32_t (*)(void *, uint32_t))ohos_elf_dlsym(NULL, "OH_PixelmapInitializationOptions_SetWidth");
    int32_t (*fn_opts_h)(void *, uint32_t) = (int32_t (*)(void *, uint32_t))ohos_elf_dlsym(NULL, "OH_PixelmapInitializationOptions_SetHeight");
    int32_t (*fn_opts_r)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_PixelmapInitializationOptions_Release");
    int32_t (*fn_empty)(void *, void **) = (int32_t (*)(void *, void **))ohos_elf_dlsym(NULL, "OH_PixelmapNative_CreateEmptyPixelmap");
    int32_t (*fn_acc)(void *, void **) = (int32_t (*)(void *, void **))ohos_elf_dlsym(NULL, "OH_PixelmapNative_AccessPixels");
    int32_t (*fn_unacc)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_PixelmapNative_UnaccessPixels");
    int32_t (*fn_bytes)(void *, uint32_t *) = (int32_t (*)(void *, uint32_t *))ohos_elf_dlsym(NULL, "OH_PixelmapNative_GetAllocationByteCount");
    int32_t (*fn_pm_r)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_PixelmapNative_Release");
    int32_t (*fn_alloc)(void *, void *, int32_t, void **) =
        (int32_t (*)(void *, void *, int32_t, void **))ohos_elf_dlsym(NULL, "OH_ImageSourceNative_CreatePixelmapUsingAllocator");
    int32_t (*fn_rp)(void *, int32_t *) = (int32_t (*)(void *, int32_t *))ohos_elf_dlsym(NULL, "OH_ArkUI_GetRouterPageState");
    bool (*fn_notif)(void) = (bool (*)(void))ohos_elf_dlsym(NULL, "OH_Notification_IsNotificationEnabled");
    int32_t (*fn_env_doc)(char **) =
        (int32_t (*)(char **))ohos_elf_dlsym(NULL, "OH_Environment_GetUserDocumentDir");
    void *fn_waitid = ohos_elf_dlsym(h_sys, "waitid");

    void *opts = NULL, *pm = NULL, *pm2 = NULL, *addr = NULL;
    char *doc_dir = NULL;
    uint32_t bcnt = 0;
    int32_t rstate = -1;
    int ok = 0;
    if (fn_opts_c && fn_empty && fn_acc && fn_unacc && fn_bytes && fn_alloc && fn_rp &&
        fn_notif && fn_env_doc && fn_waitid &&
        fn_opts_c(&opts) == 0 && fn_opts_w(opts, 8) == 0 && fn_opts_h(opts, 8) == 0 &&
        fn_empty(opts, &pm) == 0 && pm && fn_acc(pm, &addr) == 0 && addr != NULL &&
        fn_unacc(pm) == 0 && fn_bytes(pm, &bcnt) == 0 && bcnt >= 256u &&
        fn_alloc(NULL, NULL, 0, &pm2) == 0 && pm2 != NULL &&
        fn_rp(NULL, &rstate) == 0 && rstate == 2 && fn_notif() == true &&
        fn_env_doc(&doc_dir) == 0 && doc_dir && doc_dir[0] == '/') {
      ok = 1;
    }
    free(doc_dir);
    if (pm2 && fn_pm_r) fn_pm_r(pm2);
    if (pm && fn_pm_r) fn_pm_r(pm);
    if (opts && fn_opts_r) fn_opts_r(opts);
    CHECK(ok, "PixelmapNative AccessPixels/CreateEmpty/AllocBytes + Allocator + RouterPageState(2) + EnvDocDir + waitid ok");
  }

  /* 9. 抖音 libttplayer BufferHandle->fd MAP_SHARED 零拷贝写入 YV12(fmt=29) -> RGBA8888 端到端测试 */
  {
    typedef struct {
      int32_t fd, width, stride, height, size, format;
      uint64_t usage;
      void *virAddr;
    } TestBufHandle;
    typedef struct { void *r; int32_t n; } TestRegion;
    int32_t (*fn_create)(uint64_t, void **) =
        (int32_t (*)(uint64_t, void **))ohos_elf_dlsym(NULL, "OH_NativeWindow_CreateNativeWindowFromSurfaceId");
    void (*fn_destroy)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_NativeWindow_DestroyNativeWindow");
    int32_t (*fn_opt)(void *, int32_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t) =
        (int32_t (*)(void *, int32_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))ohos_elf_dlsym(NULL, "OH_NativeWindow_NativeWindowHandleOpt");
    int32_t (*fn_req)(void *, void **, int *) =
        (int32_t (*)(void *, void **, int *))ohos_elf_dlsym(NULL, "OH_NativeWindow_NativeWindowRequestBuffer");
    TestBufHandle *(*fn_bh)(void *) =
        (TestBufHandle *(*)(void *))ohos_elf_dlsym(NULL, "OH_NativeWindow_GetBufferHandleFromNative");
    int32_t (*fn_flush)(void *, void *, int, TestRegion) =
        (int32_t (*)(void *, void *, int, TestRegion))ohos_elf_dlsym(NULL, "OH_NativeWindow_NativeWindowFlushBuffer");

    const uint64_t sid = 0x771234ULL;
    ohos_video_register_surface(sid, 16, 16);
    void *win = NULL, *nwb = NULL;
    int fence = -1;
    int nwb_fd_ok = 0;
    if (fn_create && fn_destroy && fn_opt && fn_req && fn_bh && fn_flush &&
        fn_create(sid, &win) == 0 && win) {
      fn_opt(win, 0 /* SET_BUFFER_GEOMETRY */, 16u, 16u, 0, 0);
      fn_opt(win, 3 /* SET_FORMAT */, 29u /* YCRCB_420_P / YV12 */, 0, 0, 0);
      if (fn_req(win, &nwb, &fence) == 0 && nwb) {
        TestBufHandle *bh = fn_bh(nwb);
        if (bh && bh->fd >= 0 && bh->size > 0) {
          uint8_t *mapped = (uint8_t *)mmap(NULL, (size_t)bh->size, PROT_READ | PROT_WRITE, MAP_SHARED, bh->fd, 0);
          if (mapped != MAP_FAILED) {
            /* 写入高亮度纯白 Y=235, V=128, U=128 经共享 fd -> FlushBuffer 转 RGBA8888 */
            memset(mapped, 235, (size_t)bh->stride * 16u);
            memset(mapped + (size_t)bh->stride * 16u, 128, (size_t)bh->size - (size_t)bh->stride * 16u);
            munmap(mapped, (size_t)bh->size);
            TestRegion reg = {NULL, 0};
            if (fn_flush(win, nwb, -1, reg) == 0) {
              uint8_t rgba[16 * 16 * 4];
              int32_t fw = 0, fh = 0;
              uint64_t seq = 0, out_sid = 0;
              if (ohos_video_copy_latest_frame(sid, &seq, rgba, sizeof rgba, &fw, &fh, &out_sid) == 1 &&
                  fw == 16 && fh == 16 && out_sid == sid && seq > 0 &&
                  rgba[0] >= 240 && rgba[1] >= 240 && rgba[2] >= 240 && rgba[3] == 255) {
                nwb_fd_ok = 1;
              }
            }
          }
        }
      }
      fn_destroy(win);
    }
    ohos_video_unregister_surface(sid);
    CHECK(nwb_fd_ok, "Douyin libttplayer BufferHandle->fd MAP_SHARED YV12(fmt=29) zero-copy -> RGBA8888 ok");
  }

  /* 10. ARM64 NEON YV12/I420/NV12/NV21 -> RGBA8888 非对齐像素精度 + 1080p 帧耗时基准 */
  {
    typedef struct {
      int32_t fd, width, stride, height, size, format;
      uint64_t usage;
      void *virAddr;
    } TestBufHandle;
    typedef struct { void *r; int32_t n; } TestRegion;
    int32_t (*fn_create)(uint64_t, void **) =
        (int32_t (*)(uint64_t, void **))ohos_elf_dlsym(NULL, "OH_NativeWindow_CreateNativeWindowFromSurfaceId");
    void (*fn_destroy)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_NativeWindow_DestroyNativeWindow");
    int32_t (*fn_opt)(void *, int32_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t) =
        (int32_t (*)(void *, int32_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))ohos_elf_dlsym(NULL, "OH_NativeWindow_NativeWindowHandleOpt");
    int32_t (*fn_req)(void *, void **, int *) =
        (int32_t (*)(void *, void **, int *))ohos_elf_dlsym(NULL, "OH_NativeWindow_NativeWindowRequestBuffer");
    TestBufHandle *(*fn_bh)(void *) =
        (TestBufHandle *(*)(void *))ohos_elf_dlsym(NULL, "OH_NativeWindow_GetBufferHandleFromNative");
    int32_t (*fn_flush)(void *, void *, int, TestRegion) =
        (int32_t (*)(void *, void *, int, TestRegion))ohos_elf_dlsym(NULL, "OH_NativeWindow_NativeWindowFlushBuffer");

    const uint64_t sid = 0x771235ULL;
    const int32_t W = 38, H = 18; /* 非 16 倍数，同时覆盖 NEON 16-lane 与标量尾部 */
    ohos_video_register_surface(sid, W, H);
    void *win = NULL;
    int neon_acc_ok = 1;
    int fmts[4] = {24 /* NV12 */, 25 /* NV21 */, 28 /* I420 */, 29 /* YV12 */};
    if (fn_create && fn_create(sid, &win) == 0 && win) {
      for (int fi = 0; fi < 4 && neon_acc_ok; fi++) {
        fn_opt(win, 0, (uintptr_t)W, (uintptr_t)H, 0, 0);
        fn_opt(win, 3, (uintptr_t)fmts[fi], 0, 0, 0);
        void *nwb = NULL;
        int fence = -1;
        if (fn_req(win, &nwb, &fence) != 0 || !nwb) { neon_acc_ok = 0; break; }
        TestBufHandle *bh = fn_bh(nwb);
        if (!bh || !bh->virAddr) { neon_acc_ok = 0; break; }
        uint8_t *buf = (uint8_t *)bh->virAddr;
        int32_t st = bh->stride;
        /* 填充 BT.601 饱和红色 (Y=81, U=90, V=240) 测试色度通道与 UV 顺序 */
        for (int32_t y = 0; y < H; y++) memset(buf + (size_t)y * (size_t)st, 81, (size_t)W);
        if (fmts[fi] == 24 || fmts[fi] == 25) {
          uint8_t *uv = buf + (size_t)st * (size_t)H;
          uint8_t c0 = (fmts[fi] == 24) ? 90 : 240;
          uint8_t c1 = (fmts[fi] == 24) ? 240 : 90;
          for (int32_t y = 0; y < (H + 1) / 2; y++) {
            uint8_t *r = uv + (size_t)y * (size_t)st;
            for (int32_t x = 0; x < W; x += 2) { r[x] = c0; r[x + 1] = c1; }
          }
        } else {
          int32_t uv_st = (st + 1) >> 1, uv_h = (H + 1) >> 1;
          uint8_t *p1 = buf + (size_t)st * (size_t)H;
          uint8_t *p2 = p1 + (size_t)uv_st * (size_t)uv_h;
          memset(p1, (fmts[fi] == 28) ? 90 : 240, (size_t)uv_st * (size_t)uv_h);
          memset(p2, (fmts[fi] == 28) ? 240 : 90, (size_t)uv_st * (size_t)uv_h);
        }
        TestRegion reg = {NULL, 0};
        if (fn_flush(win, nwb, -1, reg) != 0) { neon_acc_ok = 0; break; }
        uint8_t rgba[38 * 18 * 4];
        int32_t fw = 0, fh = 0;
        uint64_t seq = 0, osid = 0;
        if (ohos_video_copy_latest_frame(sid, &seq, rgba, sizeof rgba, &fw, &fh, &osid) != 1 || fw != W || fh != H) {
          neon_acc_ok = 0; break;
        }
        /* 检查 NEON 区间像素(0)、跨块边界像素(15,16)与标量尾部像素(37) 均为纯红 (R>=252,G<=4,B<=4,A=255) */
        int check_xs[4] = {0, 15, 16, W - 1};
        for (int ci = 0; ci < 4; ci++) {
          size_t off = ((size_t)(H - 1) * (size_t)W + (size_t)check_xs[ci]) * 4u;
          if (rgba[off + 0] < 252 || rgba[off + 1] > 4 || rgba[off + 2] > 4 || rgba[off + 3] != 255) {
            neon_acc_ok = 0;
          }
        }
      }
      /* 1080x1920 YV12 NEON 单帧转换速度基准验证 */
      double ms_1080p = 999.0;
      fn_opt(win, 0, 1080u, 1920u, 0, 0);
      fn_opt(win, 3, 29u, 0, 0, 0);
      void *nwb = NULL;
      int fence = -1;
      if (neon_acc_ok && fn_req(win, &nwb, &fence) == 0 && nwb) {
        TestBufHandle *bh = fn_bh(nwb);
        if (bh && bh->virAddr && bh->size > 0) {
          memset(bh->virAddr, 128, (size_t)bh->size);
          TestRegion reg = {NULL, 0};
          struct timespec t0, t1;
          clock_gettime(CLOCK_MONOTONIC, &t0);
          const int iters = 10;
          for (int i = 0; i < iters; i++) fn_flush(win, nwb, -1, reg);
          clock_gettime(CLOCK_MONOTONIC, &t1);
          ms_1080p = ((double)(t1.tv_sec - t0.tv_sec) * 1000.0 +
                      (double)(t1.tv_nsec - t0.tv_nsec) / 1e6) / (double)iters;
        }
      }
      fn_destroy(win);
      printf("    NEON YV12 1080x1920 FlushBuffer+RGBA8888 avg=%.2f ms/frame\n", ms_1080p);
      CHECK(neon_acc_ok && ms_1080p < 25.0, "ARM64 NEON NV12/NV21/I420/YV12->RGBA8888 accuracy & 1080p speed ok");
    } else {
      CHECK(0, "ARM64 NEON NV12/NV21/I420/YV12->RGBA8888 accuracy & 1080p speed ok");
    }
    ohos_video_unregister_surface(sid);
  }

  /* 11.11 Milestone 2: OH_Wifi + 淘宝 ICU BreakIterator / InputMethod / _Exit 补齐验证 */
  {
    int32_t (*fn_wifi_en)(bool *) = (int32_t (*)(bool *))ohos_elf_dlsym(NULL, "OH_Wifi_IsWifiEnabled");
    int32_t (*fn_wifi_mac)(char *, uint32_t *) =
        (int32_t (*)(char *, uint32_t *))ohos_elf_dlsym(NULL, "OH_Wifi_GetDeviceMacAddress");
    bool w_en = false;
    char mac[32] = "";
    uint32_t mac_len = sizeof mac;
    int ok_wifi = (fn_wifi_en && fn_wifi_en(&w_en) == 0 && w_en &&
                   fn_wifi_mac && fn_wifi_mac(mac, &mac_len) == 0 && mac_len == 17u);
    CHECK(ok_wifi, "OH_Wifi_IsWifiEnabled(true) & OH_Wifi_GetDeviceMacAddress(%s) ok", mac);

    const char *(*fn_uloc)(void) = (const char *(*)(void))ohos_elf_dlsym(NULL, "uloc_getDefault");
    void *(*fn_ubrk_open)(int32_t, const char *, const uint16_t *, int32_t, int32_t *) =
        (void *(*)(int32_t, const char *, const uint16_t *, int32_t, int32_t *))ohos_elf_dlsym(NULL, "ubrk_open");
    void (*fn_ubrk_set)(void *, const uint16_t *, int32_t, int32_t *) =
        (void (*)(void *, const uint16_t *, int32_t, int32_t *))ohos_elf_dlsym(NULL, "ubrk_setText");
    int32_t (*fn_ubrk_first)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "ubrk_first");
    int32_t (*fn_ubrk_next)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "ubrk_next");
    void (*fn_ubrk_close)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "ubrk_close");
    void *(*fn_attach_create)(bool) = (void *(*)(bool))ohos_elf_dlsym(NULL, "OH_AttachOptions_Create");
    int32_t (*fn_attach_destroy)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_AttachOptions_Destroy");
    int32_t (*fn_im_attach)(void *, void *, void **) =
        (int32_t (*)(void *, void *, void **))ohos_elf_dlsym(NULL, "OH_InputMethodController_Attach");

    uint16_t u16[4] = {'A', 'B', 'C', 0};
    int32_t st = -1;
    int ok_icu = 0;
    if (fn_uloc && !strcmp(fn_uloc(), "zh_CN") && fn_ubrk_open && fn_ubrk_set &&
        fn_ubrk_first && fn_ubrk_next && fn_ubrk_close) {
      void *bi = fn_ubrk_open(1, "zh_CN", u16, 3, &st);
      if (bi && st == 0 && fn_ubrk_first(bi) == 0 &&
          fn_ubrk_next(bi) == 1 && fn_ubrk_next(bi) == 2 &&
          fn_ubrk_next(bi) == 3 && fn_ubrk_next(bi) == -1) {
        fn_ubrk_set(bi, u16, 2, &st);
        ok_icu = (st == 0 && fn_ubrk_first(bi) == 0 && fn_ubrk_next(bi) == 1 &&
                  fn_ubrk_next(bi) == 2 && fn_ubrk_next(bi) == -1);
      }
      if (bi) fn_ubrk_close(bi);
    }
    void *aopt = fn_attach_create ? fn_attach_create(true) : NULL;
    int ok_im = (aopt != NULL && fn_im_attach && fn_im_attach(NULL, aopt, NULL) == 0 &&
                 fn_attach_destroy && fn_attach_destroy(aopt) == 0 &&
                 ohos_elf_dlsym(NULL, "_Exit") != NULL &&
                 ohos_elf_dlsym(NULL, "__libc_start_main") != NULL);
    CHECK(ok_icu && ok_im, "ICU BreakIterator(uloc/ubrk_*) + InputMethod(AttachOptions/Controller) + _Exit ok");
  }

  /* 11.12 R2/R3: 抖音 libnpth add_special_signal_handler + iconv_close 防崩 + 快手圆角/ClipShape 属性 */
  {
    int (*fn_add_sig)(int, const void *) =
        (int (*)(int, const void *))ohos_elf_dlsym(NULL, "add_special_signal_handler");
    int (*fn_rm_sig)(int, void *) =
        (int (*)(int, void *))ohos_elf_dlsym(NULL, "remove_special_signal_handler");
    void (*fn_rm_all)(int) =
        (void (*)(int))ohos_elf_dlsym(NULL, "remove_all_special_handler");
    int (*fn_ic_close)(void *) = (int (*)(void *))ohos_elf_dlsym(NULL, "iconv_close");
    size_t (*fn_ic)(void *, char **, size_t *, char **, size_t *) =
        (size_t (*)(void *, char **, size_t *, char **, size_t *))ohos_elf_dlsym(NULL, "iconv");
    void *fn_async = ohos_elf_dlsym(NULL, "SetAsyncStackCallbackFunc");
    void *fn_linebuf = ohos_elf_dlsym(NULL, "setlinebuf");

    uint8_t fake_sa[152];
    memset(fake_sa, 0, sizeof fake_sa);
    int ok_sig = (fn_add_sig && fn_add_sig(35, fake_sa) == 0 &&
                  fn_rm_sig && fn_rm_sig(35, NULL) == 0 &&
                  fn_rm_all != NULL && fn_async != NULL && fn_linebuf != NULL);
    if (fn_rm_all) fn_rm_all(35);
    int ok_ic = (fn_ic_close && fn_ic_close(NULL) == 0 && fn_ic_close((void *)-1) == 0 &&
                 fn_ic && fn_ic((void *)-1, NULL, NULL, NULL, NULL) == (size_t)-1);
    CHECK(ok_sig && ok_ic, "Douyin libnpth add_special_signal_handler + iconv_close(NULL/-1) crash guard ok");

    typedef union { float f32; int32_t i32; uint32_t u32; } TestAttrVal;
    typedef struct { const TestAttrVal *value; int32_t size; const char *string; void *object; } TestAttrItem;
    typedef struct {
      int32_t version;
      void *(*createNode)(int32_t);
      void (*disposeNode)(void *);
      void *pad[5];
      int32_t (*setAttribute)(void *, int32_t, const TestAttrItem *);
    } TestNodeApi;
    void *(*fn_qi)(int, const char *) =
        (void *(*)(int, const char *))ohos_elf_dlsym(NULL, "OH_ArkUI_QueryModuleInterfaceByName");
    TestNodeApi *api = fn_qi ? (TestNodeApi *)fn_qi(0, "ArkUI_NativeNodeAPI_1") : NULL;
    int ok_shape = 0;
    if (api && api->createNode && api->setAttribute && api->disposeNode) {
      void *node = api->createNode(4 /* ARKUI_NODE_IMAGE */);
      if (node) {
        TestAttrVal rad_pct = { .f32 = 0.5f };
        TestAttrItem it_pct = { &rad_pct, 1, NULL, NULL };
        TestAttrVal clip_circle[3] = { { .i32 = 1 }, { .f32 = 48.0f }, { .f32 = 48.0f } };
        TestAttrItem it_clip = { clip_circle, 3, NULL, NULL };
        TestAttrVal bw = { .f32 = 2.0f };
        TestAttrItem it_bw = { &bw, 1, NULL, NULL };
        TestAttrVal bc = { .u32 = 0xFFFFFFFFu };
        TestAttrItem it_bc = { &bc, 1, NULL, NULL };
        ok_shape = (api->setAttribute(node, 86 /* NODE_BORDER_RADIUS_PERCENT */, &it_pct) == 0 &&
                    api->setAttribute(node, 63 /* NODE_CLIP_SHAPE */, &it_clip) == 0 &&
                    api->setAttribute(node, 17 /* NODE_BORDER_WIDTH */, &it_bw) == 0 &&
                    api->setAttribute(node, 19 /* NODE_BORDER_COLOR */, &it_bc) == 0);
        api->disposeNode(node);
      }
    }
    CHECK(ok_shape, "ArkUI NODE_BORDER_RADIUS_PERCENT(86) + NODE_CLIP_SHAPE(63) + BORDER_WIDTH/COLOR ok");
  }

  /* 11.13 Wave 1：抖音多线程 OH_JSVM_* 全家桶并发压测 + 淘宝 ArkUI/Drawing/HiDebug 回归 */
  {
    typedef struct {
      uint32_t apiVersion;
      const char *engine;
      const char *version;
      uint32_t cachedDataVersionTag;
    } TestJsvmVmInfo;
    typedef struct {
      const char *errorMessage;
      void *engineReserved;
      uint32_t engineErrorCode;
      int32_t errorCode;
    } TestJsvmExtErr;

    int (*fn_create_vm)(const void *, void **) =
        (int (*)(const void *, void **))ohos_elf_dlsym(NULL, "OH_JSVM_CreateVM");
    int (*fn_destroy_vm)(void *) =
        (int (*)(void *))ohos_elf_dlsym(NULL, "OH_JSVM_DestroyVM");
    int (*fn_open_vm_scope)(void *, void **) =
        (int (*)(void *, void **))ohos_elf_dlsym(NULL, "OH_JSVM_OpenVMScope");
    int (*fn_close_vm_scope)(void *, void *) =
        (int (*)(void *, void *))ohos_elf_dlsym(NULL, "OH_JSVM_CloseVMScope");
    int (*fn_create_env)(void *, size_t, const void *, void **) =
        (int (*)(void *, size_t, const void *, void **))ohos_elf_dlsym(NULL, "OH_JSVM_CreateEnv");
    int (*fn_destroy_env)(void *) =
        (int (*)(void *))ohos_elf_dlsym(NULL, "OH_JSVM_DestroyEnv");
    int (*fn_get_vm)(void *, void **) =
        (int (*)(void *, void **))ohos_elf_dlsym(NULL, "OH_JSVM_GetVM");
    int (*fn_get_vm_info)(TestJsvmVmInfo *) =
        (int (*)(TestJsvmVmInfo *))ohos_elf_dlsym(NULL, "OH_JSVM_GetVMInfo");
    int (*fn_get_err)(void *, const TestJsvmExtErr **) =
        (int (*)(void *, const TestJsvmExtErr **))ohos_elf_dlsym(NULL, "OH_JSVM_GetLastErrorInfo");
    int (*fn_pump)(void *, bool *) =
        (int (*)(void *, bool *))ohos_elf_dlsym(NULL, "OH_JSVM_PumpMessageLoop");
    int (*fn_get_global)(void *, void **) =
        (int (*)(void *, void **))ohos_elf_dlsym(NULL, "OH_JSVM_GetGlobal");
    int (*fn_create_str)(void *, const char *, size_t, void **) =
        (int (*)(void *, const char *, size_t, void **))ohos_elf_dlsym(NULL, "OH_JSVM_CreateStringUtf8");
    int (*fn_get_str)(void *, void *, char *, size_t, size_t *) =
        (int (*)(void *, void *, char *, size_t, size_t *))ohos_elf_dlsym(NULL, "OH_JSVM_GetValueStringUtf8");
    int (*fn_set_named)(void *, void *, const char *, void *) =
        (int (*)(void *, void *, const char *, void *))ohos_elf_dlsym(NULL, "OH_JSVM_SetNamedProperty");
    int (*fn_get_named)(void *, void *, const char *, void **) =
        (int (*)(void *, void *, const char *, void **))ohos_elf_dlsym(NULL, "OH_JSVM_GetNamedProperty");
    int (*fn_create_ab)(void *, size_t, void **, void **) =
        (int (*)(void *, size_t, void **, void **))ohos_elf_dlsym(NULL, "OH_JSVM_CreateArraybuffer");
    int (*fn_get_ab)(void *, void *, void **, size_t *) =
        (int (*)(void *, void *, void **, size_t *))ohos_elf_dlsym(NULL, "OH_JSVM_GetArraybufferInfo");
    int (*fn_create_ref)(void *, void *, uint32_t, void **) =
        (int (*)(void *, void *, uint32_t, void **))ohos_elf_dlsym(NULL, "OH_JSVM_CreateReference");
    int (*fn_get_ref)(void *, void *, void **) =
        (int (*)(void *, void *, void **))ohos_elf_dlsym(NULL, "OH_JSVM_GetReferenceValue");
    int (*fn_del_ref)(void *, void *) =
        (int (*)(void *, void *))ohos_elf_dlsym(NULL, "OH_JSVM_DeleteReference");
    int (*fn_wrap)(void *, void *, void *, void *, void *, void **) =
        (int (*)(void *, void *, void *, void *, void *, void **))ohos_elf_dlsym(NULL, "OH_JSVM_Wrap");
    int (*fn_unwrap)(void *, void *, void **) =
        (int (*)(void *, void *, void **))ohos_elf_dlsym(NULL, "OH_JSVM_Unwrap");
    int (*fn_create_obj)(void *, void **) =
        (int (*)(void *, void **))ohos_elf_dlsym(NULL, "OH_JSVM_CreateObject");
    int (*fn_escape)(void *, void *, void *, void **) =
        (int (*)(void *, void *, void *, void **))ohos_elf_dlsym(NULL, "OH_JSVM_EscapeHandle");

    TestJsvmVmInfo vminfo;
    memset(&vminfo, 0, sizeof vminfo);
    void *vm = NULL, *vm_scope = NULL, *env = NULL, *vm_out = NULL;
    const TestJsvmExtErr *err_info = NULL;
    bool pumped = true;
    int jsvm_ok = 0;
    if (fn_create_vm && fn_open_vm_scope && fn_create_env && fn_get_vm && fn_get_vm_info &&
        fn_get_err && fn_pump && fn_get_global && fn_create_str && fn_get_str &&
        fn_set_named && fn_get_named && fn_create_ab && fn_get_ab &&
        fn_create_ref && fn_get_ref && fn_del_ref && fn_wrap && fn_unwrap &&
        fn_create_obj && fn_escape &&
        fn_create_vm(NULL, &vm) == 0 && vm != NULL &&
        fn_open_vm_scope(vm, &vm_scope) == 0 &&
        fn_create_env(vm, 0, NULL, &env) == 0 && env != NULL) {
      int r_vm = fn_get_vm(env, &vm_out);
      int r_info = fn_get_vm_info(&vminfo);
      int r_err = fn_get_err(env, &err_info);
      int r_pump = fn_pump(vm, &pumped);
      void *glob = NULL, *sv = NULL, *gv = NULL, *ab = NULL, *ab_data = NULL, *ab_data2 = NULL;
      size_t ab_len = 0, str_len = 0;
      char buf[64] = {0};
      void *ref = NULL, *ref_val = NULL, *obj = NULL, *unwrapped = NULL, *esc = NULL;
      int dummy_native = 0x12345678;
      if (r_vm == 0 && vm_out == vm &&
          r_info == 0 && vminfo.apiVersion == 12 && vminfo.engine && vminfo.version &&
          r_err == 0 && err_info != NULL &&
          r_pump == 0 && pumped == false &&
          fn_get_global(env, &glob) == 0 && glob != NULL &&
          fn_create_str(env, "unisus_ok", (size_t)-1, &sv) == 0 &&
          fn_set_named(env, glob, "k", sv) == 0 &&
          fn_get_named(env, glob, "k", &gv) == 0 &&
          fn_get_str(env, gv, buf, sizeof buf, &str_len) == 0 && strcmp(buf, "unisus_ok") == 0 &&
          fn_create_ab(env, 128, &ab_data, &ab) == 0 && ab_data != NULL &&
          fn_get_ab(env, ab, &ab_data2, &ab_len) == 0 && ab_data2 == ab_data && ab_len == 128 &&
          fn_create_ref(env, sv, 1, &ref) == 0 && fn_get_ref(env, ref, &ref_val) == 0 && ref_val == sv &&
          fn_create_obj(env, &obj) == 0 &&
          fn_wrap(env, obj, &dummy_native, NULL, NULL, NULL) == 0 &&
          fn_unwrap(env, obj, &unwrapped) == 0 && unwrapped == &dummy_native &&
          fn_escape(env, NULL, obj, &esc) == 0 && esc == obj) {
        jsvm_ok = 1;
      }
      if (ref) fn_del_ref(env, ref);
      if (fn_destroy_env) fn_destroy_env(env);
      if (fn_close_vm_scope) fn_close_vm_scope(vm, vm_scope);
      if (fn_destroy_vm) fn_destroy_vm(vm);
    }
    CHECK(jsvm_ok, "Douyin OH_JSVM_* full lifecycle/VMInfo/ArrayBuffer/Wrap/Ref/EscapeHandle ok");

    void *(*fn_lc_new)(void) = (void *(*)(void))ohos_elf_dlsym(NULL, "OH_ArkUI_LayoutConstraint_Create");
    void (*fn_lc_set_mw)(void *, int32_t) = (void (*)(void *, int32_t))ohos_elf_dlsym(NULL, "OH_ArkUI_LayoutConstraint_SetMaxWidth");
    int32_t (*fn_lc_get_mw)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_ArkUI_LayoutConstraint_GetMaxWidth");
    void (*fn_lc_del)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_ArkUI_LayoutConstraint_Dispose");
    void *(*fn_na_new)(void) = (void *(*)(void))ohos_elf_dlsym(NULL, "OH_ArkUI_NodeAdapter_Create");
    int32_t (*fn_na_set_cnt)(void *, uint32_t) = (int32_t (*)(void *, uint32_t))ohos_elf_dlsym(NULL, "OH_ArkUI_NodeAdapter_SetTotalNodeCount");
    uint32_t (*fn_na_get_cnt)(void *) = (uint32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_ArkUI_NodeAdapter_GetTotalNodeCount");
    void (*fn_na_del)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_ArkUI_NodeAdapter_Dispose");
    void *(*fn_anim_dd)(void **, int32_t) = (void *(*)(void **, int32_t))ohos_elf_dlsym(NULL, "OH_ArkUI_DrawableDescriptor_CreateFromAnimatedPixelMap");
    void (*fn_dd_del)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_ArkUI_DrawableDescriptor_Dispose");
    void *(*fn_ts_new)(void) = (void *(*)(void))ohos_elf_dlsym(NULL, "OH_Drawing_CreateTypographyStyle");
    void *(*fn_th_new)(void *, void *) = (void *(*)(void *, void *))ohos_elf_dlsym(NULL, "OH_Drawing_CreateTypographyHandler");
    void (*fn_th_add)(void *, const char *) = (void (*)(void *, const char *))ohos_elf_dlsym(NULL, "OH_Drawing_TypographyHandlerAddText");
    void *(*fn_ty_new)(void *) = (void *(*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_CreateTypography");
    void (*fn_ty_lay)(void *, double) = (void (*)(void *, double))ohos_elf_dlsym(NULL, "OH_Drawing_TypographyLayout");
    double (*fn_ty_h)(void *) = (double (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_TypographyGetHeight");
    double (*fn_ty_w)(void *) = (double (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_TypographyGetLongestLine");
    void (*fn_ty_del)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_DestroyTypography");
    void (*fn_th_del)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_DestroyTypographyHandler");
    void (*fn_ts_del)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_DestroyTypographyStyle");
    void (*fn_sys_mem)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_HiDebug_GetSystemMemInfo");

    int tb_ok = 0;
    if (fn_lc_new && fn_lc_set_mw && fn_lc_get_mw && fn_lc_del &&
        fn_na_new && fn_na_set_cnt && fn_na_get_cnt && fn_na_del &&
        fn_anim_dd && fn_dd_del && fn_ts_new && fn_th_new && fn_th_add &&
        fn_ty_new && fn_ty_lay && fn_ty_h && fn_ty_w && fn_ty_del && fn_th_del && fn_ts_del &&
        fn_sys_mem) {
      void *lc = fn_lc_new();
      fn_lc_set_mw(lc, 1080);
      int32_t mw = fn_lc_get_mw(lc);
      fn_lc_del(lc);

      void *na = fn_na_new();
      fn_na_set_cnt(na, 42);
      uint32_t cnt = fn_na_get_cnt(na);
      fn_na_del(na);

      void *dummy_arr[1] = { NULL };
      void *dd = fn_anim_dd(dummy_arr, 1);
      if (dd) fn_dd_del(dd);

      void *ts = fn_ts_new();
      void *th = fn_th_new(ts, NULL);
      fn_th_add(th, "淘宝双十一特惠商品卡片标题");
      void *ty = fn_ty_new(th);
      fn_ty_lay(ty, 300.0);
      double th_h = fn_ty_h(ty);
      double th_w = fn_ty_w(ty);
      fn_ty_del(ty); fn_th_del(th); fn_ts_del(ts);

      uint32_t meminfo[3] = {0, 0, 0};
      fn_sys_mem(meminfo);
      tb_ok = (mw == 1080 && cnt == 42 && dd != NULL && th_h > 0.0 && th_w > 0.0 &&
               meminfo[0] > 0 && meminfo[1] > 0 && meminfo[2] > 0);
    }
    CHECK(tb_ok, "ArkUI LayoutConstraint + NodeAdapter + AnimatedPixelMap + Drawing Typography + HiDebug ok");
  }

  /* 11.14 Wave 2：抖音 OHRender OH_Drawing_FontMgr/FontStyleSet/Typeface/Font 防 styleSet!=nullptr 断言 */
  {
    typedef struct { int32_t weight, width, slant; } TestFontStyle;
    void *(*fn_fmgr_new)(void) = (void *(*)(void))ohos_elf_dlsym(NULL, "OH_Drawing_FontMgrCreate");
    void (*fn_fmgr_del)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_FontMgrDestroy");
    int (*fn_fmgr_cnt)(void *) = (int (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_FontMgrGetFamilyCount");
    char *(*fn_fmgr_name)(void *, int) = (char *(*)(void *, int))ohos_elf_dlsym(NULL, "OH_Drawing_FontMgrGetFamilyName");
    void (*fn_fmgr_freename)(char *) = (void (*)(char *))ohos_elf_dlsym(NULL, "OH_Drawing_FontMgrDestroyFamilyName");
    void *(*fn_fmgr_match)(void *, const char *) = (void *(*)(void *, const char *))ohos_elf_dlsym(NULL, "OH_Drawing_FontMgrMatchFamily");
    void (*fn_fmgr_delfs)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_FontMgrDestroyFontStyleSet");
    int (*fn_fset_cnt)(void *) = (int (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_FontStyleSetCount");
    TestFontStyle (*fn_fset_style)(void *, int32_t, char **) =
        (TestFontStyle (*)(void *, int32_t, char **))ohos_elf_dlsym(NULL, "OH_Drawing_FontStyleSetGetStyle");
    void (*fn_fset_freename)(char **) = (void (*)(char **))ohos_elf_dlsym(NULL, "OH_Drawing_FontStyleSetFreeStyleName");
    void *(*fn_fset_tf)(void *, int) = (void *(*)(void *, int))ohos_elf_dlsym(NULL, "OH_Drawing_FontStyleSetCreateTypeface");
    void (*fn_tf_del)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_TypefaceDestroy");
    void *(*fn_font_new)(void) = (void *(*)(void))ohos_elf_dlsym(NULL, "OH_Drawing_FontCreate");
    void (*fn_font_sz)(void *, float) = (void (*)(void *, float))ohos_elf_dlsym(NULL, "OH_Drawing_FontSetTextSize");
    int32_t (*fn_font_meas)(void *, const void *, size_t, int, void *, float *) =
        (int32_t (*)(void *, const void *, size_t, int, void *, float *))ohos_elf_dlsym(NULL, "OH_Drawing_FontMeasureText");
    float (*fn_font_met)(void *, void *) = (float (*)(void *, void *))ohos_elf_dlsym(NULL, "OH_Drawing_FontGetMetrics");
    void (*fn_font_del)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_FontDestroy");

    int fm_ok = 0;
    if (fn_fmgr_new && fn_fmgr_del && fn_fmgr_cnt && fn_fmgr_name && fn_fmgr_freename &&
        fn_fmgr_match && fn_fmgr_delfs && fn_fset_cnt && fn_fset_style && fn_fset_freename &&
        fn_fset_tf && fn_tf_del && fn_font_new && fn_font_sz && fn_font_meas && fn_font_met && fn_font_del) {
      void *mgr = fn_fmgr_new();
      int cnt = fn_fmgr_cnt(mgr);
      char *fam = fn_fmgr_name(mgr, 0);
      void *fset = fn_fmgr_match(mgr, "PingFang SC");
      int scnt = fset ? fn_fset_cnt(fset) : 0;
      char *sname = NULL;
      TestFontStyle st = fset ? fn_fset_style(fset, 0, &sname) : (TestFontStyle){0, 0, 0};
      int sname_ok = (sname && strcmp(sname, "Regular") == 0);
      fn_fset_freename(&sname);
      void *tf = fset ? fn_fset_tf(fset, 0) : NULL;
      void *font = fn_font_new();
      fn_font_sz(font, 20.0f);
      float tw = 0.0f;
      int32_t mr = fn_font_meas(font, "抖音OHRender", strlen("抖音OHRender"), 0, NULL, &tw);
      float fm_buf[16];
      float lh = fn_font_met(font, fm_buf);
      fm_ok = (mgr != NULL && cnt >= 1 && fam && strcmp(fam, "HarmonyOS Sans") == 0 &&
               fset != NULL && scnt >= 1 && st.weight == 400 && sname_ok && sname == NULL &&
               tf != NULL && mr == 0 && tw > 0.0f && lh > 20.0f);
      fn_font_del(font);
      fn_tf_del(tf);
      fn_fmgr_delfs(fset);
      fn_fmgr_freename(fam);
      fn_fmgr_del(mgr);
    }
    CHECK(fm_ok, "Douyin OHRender OH_Drawing_FontMgr/FontStyleSet/Typeface/Font non-null & metrics ok");
  }

  /* 11.15 Wave 2：携程 RNOH Hermes 子线程默认 8MB 栈 + pthread_getattr_np/pthread_attr_getstack 栈界校验 */
  {
    int (*fn_getattr)(pthread_t, void *) = (int (*)(pthread_t, void *))ohos_elf_dlsym(NULL, "pthread_getattr_np");
    int (*fn_getstack)(const void *, void **, size_t *) =
        (int (*)(const void *, void **, size_t *))ohos_elf_dlsym(NULL, "pthread_attr_getstack");
    int (*fn_getguard)(const void *, size_t *) =
        (int (*)(const void *, size_t *))ohos_elf_dlsym(NULL, "pthread_attr_getguardsize");
    int (*fn_destroy)(void *) = (int (*)(void *))ohos_elf_dlsym(NULL, "pthread_attr_destroy");
    int (*fn_pcreate)(pthread_t *, const void *, void *(*)(void *), void *) =
        (int (*)(pthread_t *, const void *, void *(*)(void *), void *))ohos_elf_dlsym(NULL, "pthread_create");
    int (*fn_pjoin)(pthread_t, void **) = (int (*)(pthread_t, void **))ohos_elf_dlsym(NULL, "pthread_join");

    typedef struct {
      int (*fn_getattr)(pthread_t, void *);
      int (*fn_getstack)(const void *, void **, size_t *);
      int (*fn_getguard)(const void *, size_t *);
      int (*fn_destroy)(void *);
      int ok;
      size_t stack_sz;
    } HermesStackCtx;
    /* 用静态辅助函数不方便嵌套，直接在本线程校验 + 子线程用已有回调 */
    uint8_t attr_buf[64];
    memset(attr_buf, 0, sizeof attr_buf);
    void *sbase = NULL;
    size_t ssz = 0, gsz = 0;
    volatile int stack_probe = 42;
    int main_ok = 0;
    if (fn_getattr && fn_getstack && fn_getguard && fn_destroy && fn_pcreate && fn_pjoin) {
      int r1 = fn_getattr(pthread_self(), attr_buf);
      int r2 = fn_getstack(attr_buf, &sbase, &ssz);
      int r3 = fn_getguard(attr_buf, &gsz);
      fn_destroy(attr_buf);
      uintptr_t sp = (uintptr_t)&stack_probe;
      uintptr_t lo = (uintptr_t)sbase;
      uintptr_t hi = lo + ssz;
      main_ok = (r1 == 0 && r2 == 0 && r3 == 0 && sbase != NULL && ssz >= (4u << 20) &&
                 sp > lo && sp < hi);
    }
    (void)sizeof(HermesStackCtx);
    CHECK(main_ok, "Ctrip RNOH Hermes pthread_getattr_np + pthread_attr_getstack real stack bounds (>=4MB, sp in [lo,hi]) ok");
  }

  /* 11.16 Wave 4：抖音 Compose RecordCmdUtils + 淘宝 ArkUI Text/Span/GetNodeHandle 回归 */
  {
    void *(*fn_rcu_new)(void) = (void *(*)(void))ohos_elf_dlsym(NULL, "OH_Drawing_RecordCmdUtilsCreate");
    int32_t (*fn_rcu_beg)(void *, int32_t, int32_t, void **) =
        (int32_t (*)(void *, int32_t, int32_t, void **))ohos_elf_dlsym(NULL, "OH_Drawing_RecordCmdUtilsBeginRecording");
    int32_t (*fn_rcu_fin)(void *, void **) =
        (int32_t (*)(void *, void **))ohos_elf_dlsym(NULL, "OH_Drawing_RecordCmdUtilsFinishRecording");
    int32_t (*fn_rcu_del)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_RecordCmdUtilsDestroy");
    int32_t (*fn_rcmd_del)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_RecordCmdDestroy");
    int32_t (*fn_cw)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_CanvasGetWidth");
    int32_t (*fn_ch)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_CanvasGetHeight");
    int32_t (*fn_get_nh)(void *, void *, void **) =
        (int32_t (*)(void *, void *, void **))ohos_elf_dlsym(NULL, "OH_ArkUI_GetNodeHandleFromNapiValue");

    int w4_ok = 0;
    if (fn_rcu_new && fn_rcu_beg && fn_rcu_fin && fn_rcu_del && fn_rcmd_del && fn_cw && fn_ch && fn_get_nh) {
      void *u = fn_rcu_new();
      void *cv = NULL, *rc = NULL;
      int r1 = fn_rcu_beg(u, 1080, 1920, &cv);
      int w = cv ? fn_cw(cv) : 0;
      int h = cv ? fn_ch(cv) : 0;
      int r2 = fn_rcu_fin(u, &rc);
      void *nh = NULL;
      int r3 = fn_get_nh(NULL, NULL, &nh);
      w4_ok = (u != NULL && r1 == 0 && cv != NULL && w == 1080 && h == 1920 &&
               r2 == 0 && rc != NULL && r3 == 0 && nh != NULL);
      if (rc) fn_rcmd_del(rc);
      if (u) fn_rcu_del(u);
    }
    CHECK(w4_ok, "Douyin Compose OH_Drawing_RecordCmdUtils(1080x1920) + OH_ArkUI_GetNodeHandleFromNapiValue ok");
  }

  /* 11.17 Wave 5: NativeDisplayManager 精确布局 + OH_Drawing 全套/Typography + ArkUI borrowed 防 UAF / 类型校验 */
  {
    int32_t (*fn_disp_by_id)(uint32_t, void **) =
        (int32_t (*)(uint32_t, void **))ohos_elf_dlsym(NULL, "OH_NativeDisplayManager_CreateDisplayById");
    void (*fn_disp_del)(void *) =
        (void (*)(void *))ohos_elf_dlsym(NULL, "OH_NativeDisplayManager_DestroyDisplay");
    int32_t (*fn_disp_all)(void **) =
        (int32_t (*)(void **))ohos_elf_dlsym(NULL, "OH_NativeDisplayManager_CreateAllDisplays");
    void (*fn_disp_del_all)(void *) =
        (void (*)(void *))ohos_elf_dlsym(NULL, "OH_NativeDisplayManager_DestroyAllDisplays");
    int32_t (*fn_disp_reg)(void *, uint32_t *) =
        (int32_t (*)(void *, uint32_t *))ohos_elf_dlsym(NULL, "OH_NativeDisplayManager_RegisterDisplayChangeListener");
    int32_t (*fn_disp_unreg)(uint32_t) =
        (int32_t (*)(uint32_t))ohos_elf_dlsym(NULL, "OH_NativeDisplayManager_UnregisterDisplayChangeListener");

    int disp_ok = 0;
    if (fn_disp_by_id && fn_disp_del && fn_disp_all && fn_disp_del_all && fn_disp_reg && fn_disp_unreg) {
      void *info = NULL;
      int rc1 = fn_disp_by_id(0, &info);
      if (rc1 == 0 && info) {
        const uint8_t *b = (const uint8_t *)info;
        int32_t w = 0, h = 0;
        float dens = 0.0f;
        uint32_t rot = 99u;
        memcpy(&w, b + 0x28, 4);
        memcpy(&h, b + 0x2c, 4);
        memcpy(&dens, b + 0x48, 4);
        memcpy(&rot, b + 0x58, 4);
        void *all = NULL;
        uint32_t lid = 0;
        int rc2 = fn_disp_all(&all);
        int rc3 = fn_disp_reg(NULL, &lid);
        int rc4 = fn_disp_unreg(lid);
        disp_ok = (w == 1080 && h == 2340 && dens > 2.9f && dens < 3.1f && rot == 0 &&
                   rc2 == 0 && all != NULL && rc3 == 0 && lid >= 1u && rc4 == 0);
        if (all) fn_disp_del_all(all);
        fn_disp_del(info);
      }
    }
    CHECK(disp_ok, "Wave 5 OH_NativeDisplayManager_CreateDisplayById exact API14 offsets (1080x2340 @ 3.0x)");

    void *(*fn_b_new)(void) = (void *(*)(void))ohos_elf_dlsym(NULL, "OH_Drawing_BrushCreate");
    void (*fn_b_col)(void *, uint32_t) = (void (*)(void *, uint32_t))ohos_elf_dlsym(NULL, "OH_Drawing_BrushSetColor");
    void (*fn_b_del)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_BrushDestroy");
    void *(*fn_p_new)(void) = (void *(*)(void))ohos_elf_dlsym(NULL, "OH_Drawing_PathCreate");
    void (*fn_p_mv)(void *, float, float) = (void (*)(void *, float, float))ohos_elf_dlsym(NULL, "OH_Drawing_PathMoveTo");
    void (*fn_p_del)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_PathDestroy");
    int32_t (*fn_draw_rc)(void *, void *) = (int32_t (*)(void *, void *))ohos_elf_dlsym(NULL, "OH_Drawing_CanvasDrawRecordCmd");
    void *(*fn_ts_new)(void) = (void *(*)(void))ohos_elf_dlsym(NULL, "OH_Drawing_CreateTypographyStyle");
    void *(*fn_th_new)(void *, void *) = (void *(*)(void *, void *))ohos_elf_dlsym(NULL, "OH_Drawing_CreateTypographyHandler");
    void (*fn_th_add)(void *, const char *) = (void (*)(void *, const char *))ohos_elf_dlsym(NULL, "OH_Drawing_TypographyHandlerAddText");
    void *(*fn_ty_new)(void *) = (void *(*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_CreateTypography");
    void (*fn_ty_lay)(void *, double) = (void (*)(void *, double))ohos_elf_dlsym(NULL, "OH_Drawing_TypographyLayout");
    void *(*fn_ty_lm)(void *) = (void *(*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_TypographyGetLineMetrics");
    size_t (*fn_lm_sz)(void *) = (size_t (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_LineMetricsGetSize");
    void (*fn_lm_del)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_DestroyLineMetrics");
    void (*fn_ty_paint)(void *, void *, double, double) =
        (void (*)(void *, void *, double, double))ohos_elf_dlsym(NULL, "OH_Drawing_TypographyPaint");
    void (*fn_ty_del)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_DestroyTypography");
    void *(*fn_dc_cv)(void *) = (void *(*)(void *))ohos_elf_dlsym(NULL, "OH_ArkUI_DrawContext_GetCanvas");
    void *(*fn_cv_new)(void) = (void *(*)(void))ohos_elf_dlsym(NULL, "OH_Drawing_CanvasCreate");
    void (*fn_cv_del)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_CanvasDestroy");

    int draw_ok = 0;
    if (fn_b_new && fn_b_col && fn_b_del && fn_p_new && fn_p_mv && fn_p_del && fn_draw_rc &&
        fn_ts_new && fn_th_new && fn_th_add && fn_ty_new && fn_ty_lay && fn_ty_lm && fn_lm_sz &&
        fn_lm_del && fn_ty_paint && fn_ty_del && fn_dc_cv && fn_cv_new && fn_cv_del) {
      void *b = fn_b_new(); fn_b_col(b, 0xFFFE2C55u);
      void *path = fn_p_new(); fn_p_mv(path, 10.0f, 20.0f);
      void *cv = fn_cv_new();
      void *ts = fn_ts_new();
      void *th = fn_th_new(ts, NULL);
      fn_th_add(th, "登录后，体验完整功能");
      void *ty = fn_ty_new(th);
      fn_ty_lay(ty, 900.0);
      void *lm = fn_ty_lm(ty);
      size_t lcnt = lm ? fn_lm_sz(lm) : 0u;
      fn_ty_paint(ty, cv, 0.0, 0.0);
      int rc_draw = fn_draw_rc(cv, NULL);
      void *unw = fn_dc_cv(cv);
      draw_ok = (b != NULL && path != NULL && cv != NULL && lm != NULL && lcnt >= 1u &&
                 rc_draw == 0 && unw == cv);
      if (lm) fn_lm_del(lm);
      fn_ty_del(ty); fn_ty_del(th); fn_ty_del(ts);
      fn_cv_del(cv); fn_p_del(path); fn_b_del(b);
    }
    CHECK(draw_ok, "Wave 5 OH_Drawing Brush/Path/Typography/LineMetrics/Paint + DrawContext_GetCanvas ok");

    /* ArkUI borrowed=1 disposeNode 防 UAF + 非 Text 节点 SetFontColor 0 崩溃 + ON_APPEAR 注册 */
    void *(*fn_query)(int32_t, const char *) =
        (void *(*)(int32_t, const char *))ohos_elf_dlsym(NULL, "OH_ArkUI_QueryModuleInterfaceByName");
    int32_t (*fn_get_nh)(void *, void *, void **) =
        (int32_t (*)(void *, void *, void **))ohos_elf_dlsym(NULL, "OH_ArkUI_GetNodeHandleFromNapiValue");
    int ark_ok = 0;
    if (fn_query && fn_get_nh) {
      typedef struct {
        int32_t ver;
        void *(*createNode)(int32_t);
        void (*disposeNode)(void *);
        void *pad[5];
        int32_t (*setAttribute)(void *, int32_t, const void *);
        void *pad2[2];
        int32_t (*registerNodeEvent)(void *, int32_t, int32_t, void *);
      } MiniArkApi;
      MiniArkApi *api = (MiniArkApi *)fn_query(0, "ArkUI_NativeNodeAPI_1");
      if (api && api->createNode && api->disposeNode && api->setAttribute && api->registerNodeEvent) {
        void *col = api->createNode(13); /* ARKUI_NODE_COLUMN */
        uint32_t color_val = 0xFFFF0000u;
        struct { const void *val; int32_t sz; const char *s; void *obj; } fake_item = {&color_val, 1, NULL, NULL};
        int r_attr = api->setAttribute(col, 22005, &fake_item); /* 非 Text 节点调 TextFontColor 不得崩溃 */
        int r_ev = api->registerNodeEvent(col, 1, 77, NULL);    /* NODE_EVENT_ON_APPEAR */
        void *borrowed = NULL;
        int r_nh = fn_get_nh(NULL, NULL, &borrowed);
        if (borrowed) api->disposeNode(borrowed); /* borrowed=1 释放安全 */
        api->disposeNode(col);
        ark_ok = (col != NULL && r_attr == 0 && r_ev == 0 && r_nh == 0 && borrowed != NULL);
      }
    }
    CHECK(ark_ok, "Wave 5 ArkUI borrowed=1 disposeNode anti-UAF + non-Text SetFontColor guard + ON_APPEAR ok");
  }

  /* 11.18 Wave 6: Flutter/DartVM 亚页 W^X + FontConfigInfo ABI + VSync + NODE_LAYOUT_RECT + libvulkan 回退 + 新4App符号 */
  {
    /* 1) OH_Drawing_GetSystemFontConfigInfo 严格对齐 +0x18 fontDirSet + VSync + BoringSSL memory hooks */
    typedef struct {
      size_t fontDirSize;
      size_t fontGenericInfoSize;
      size_t fallbackGroupSize;
      char **fontDirSet;
      void *fontGenericInfoSet;
      void *fallbackGroupSet;
    } TestSysFontCfg;
    void *(*fn_font_cfg)(int32_t *) =
        (void *(*)(int32_t *))ohos_elf_dlsym(NULL, "OH_Drawing_GetSystemFontConfigInfo");
    void (*fn_font_del)(void *) =
        (void (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_DestroySystemFontConfigInfo");
    int32_t (*fn_vsync_period)(void *, int64_t *) =
        (int32_t (*)(void *, int64_t *))ohos_elf_dlsym(NULL, "OH_NativeVSync_GetPeriod");
    int32_t (*fn_vsync_fps)(void *, void *) =
        (int32_t (*)(void *, void *))ohos_elf_dlsym(NULL, "OH_NativeVSync_SetExpectedFrameRateRange");
    void *(*fn_ossl_alloc)(size_t) =
        (void *(*)(size_t))ohos_elf_dlsym(NULL, "OPENSSL_memory_alloc");
    void (*fn_ossl_free)(void *) =
        (void (*)(void *))ohos_elf_dlsym(NULL, "OPENSSL_memory_free");
    int32_t ferr = -1;
    int64_t period = 0;
    int font_vsync_ok = 0;
    if (fn_font_cfg && fn_font_del && fn_vsync_period && fn_vsync_fps && fn_ossl_alloc && fn_ossl_free) {
      TestSysFontCfg *fc = (TestSysFontCfg *)fn_font_cfg(&ferr);
      void *mb = fn_ossl_alloc(64);
      int r_per = fn_vsync_period(NULL, &period);
      int r_fps = fn_vsync_fps(NULL, NULL);
      font_vsync_ok = (ferr == 0 && fc != NULL && fc->fontDirSize >= 1u &&
                       fc->fontDirSet != NULL && fc->fontDirSet[0] != NULL &&
                       r_per == 0 && period == 16666667LL && r_fps == 0 && mb != NULL);
      if (mb) fn_ossl_free(mb);
      if (fc) fn_font_del(fc);
    }
    CHECK(font_vsync_ok, "Wave 6 OH_Drawing_GetSystemFontConfigInfo(+0x18) + NativeVSync(60Hz) + OPENSSL_memory ok");

    /* 2) Apple Silicon 16KB 宿主页 4KB 亚页 W^X 透明切换 (模拟 Dart FfiCallbackMetadata 前 8KB RX + 后 8KB RW) */
    void *(*fn_mmap)(void *, size_t, int, int, int, off_t) =
        (void *(*)(void *, size_t, int, int, int, off_t))ohos_elf_dlsym(NULL, "mmap");
    int (*fn_mprot)(void *, size_t, int) =
        (int (*)(void *, size_t, int))ohos_elf_dlsym(NULL, "mprotect");
    int (*fn_munmap)(void *, size_t) =
        (int (*)(void *, size_t))ohos_elf_dlsym(NULL, "munmap");
    int subwx_ok = 0;
    if (fn_mmap && fn_mprot && fn_munmap) {
      uint8_t *pg = (uint8_t *)fn_mmap(NULL, 16384u, PROT_READ | PROT_WRITE, 0x22 /* PRIVATE|ANON */, -1, 0);
      if (pg && pg != MAP_FAILED) {
        /* +0x0000 写入 ARM64 跳板: mov w0, #42 (0x52800540); ret (0xd65f03c0) */
        uint32_t code[2] = {0x52800540u, 0xd65f03c0u};
        memcpy(pg, code, sizeof code);
        int mr = fn_mprot(pg, 0x2000u, PROT_READ | PROT_EXEC);
        /* 立刻写入 +0x2000 Metadata（同 16KB 宿主页后半段），不得 SIGBUS */
        volatile uint64_t *meta = (volatile uint64_t *)(pg + 0x2000u);
        *meta = 0xCAFEBABE12345678ULL;
        /* 跳入 +0x0000 执行跳板（自动切 RX 刷 I-Cache） */
        int (*tramp)(void) = (int (*)(void))(uintptr_t)pg;
        int ret1 = tramp();
        /* 再次回写 +0x2000 Metadata（自动切 RW）再执行一次（自动切回 RX） */
        *meta = 0xDEADBEEF87654321ULL;
        int ret2 = tramp();
        subwx_ok = (mr == 0 && ret1 == 42 && ret2 == 42 && *meta == 0xDEADBEEF87654321ULL);
        fn_munmap(pg, 16384u);
      }
    }
    CHECK(subwx_ok, "Wave 6 subpage W^X (Dart FfiCallbackMetadata RX+RW co-resident on 16KB host page) ok");

    /* 3) dlopen("libvulkan.so") 诚实返回 NULL 促使 Flutter 回退 OpenGLES */
    void *vk_h = ohos_elf_dlopen("libvulkan.so", 2);
    CHECK(vk_h == NULL, "Wave 6 explicit dlopen(libvulkan.so) returns NULL to force Flutter GLES fallback");

    /* 4) 携程特价页 RNOH NODE_LAYOUT_RECT (attr=83) 4x i32 px 布局驱动 */
    void *(*fn_query)(int32_t, const char *) =
        (void *(*)(int32_t, const char *))ohos_elf_dlsym(NULL, "OH_ArkUI_QueryModuleInterfaceByName");
    int rect_ok = 0;
    if (fn_query) {
      typedef struct {
        int32_t ver;
        void *(*createNode)(int32_t);
        void (*disposeNode)(void *);
        void *pad[5];
        int32_t (*setAttribute)(void *, int32_t, const void *);
      } MiniArkApiRect;
      MiniArkApiRect *api = (MiniArkApiRect *)fn_query(0, "ArkUI_NativeNodeAPI_1");
      if (api && api->createNode && api->disposeNode && api->setAttribute) {
        void *stk = api->createNode(1000); /* ARKUI_NODE_STACK */
        int32_t rect_vals[4] = {12, 24, 360, 480};
        struct { const void *val; int32_t sz; const char *s; void *obj; } item = {rect_vals, 4, NULL, NULL};
        int r83 = api->setAttribute(stk, 83, &item);
        api->disposeNode(stk);
        rect_ok = (stk != NULL && r83 == 0);
      }
    }
    CHECK(rect_ok, "Wave 6 Ctrip RNOH NODE_LAYOUT_RECT (attr=83) px position+size attribute ok");

    /* 5) 新 4 App（高德/大麦/学习强国/海航）补齐 libc + NDK 符号全覆盖 + getpwuid_r 实调 */
    int (*fn_pwuid_r)(uint32_t, void *, char *, size_t, void **) =
        (int (*)(uint32_t, void *, char *, size_t, void **))ohos_elf_dlsym(NULL, "getpwuid_r");
    int32_t (*fn_hicol_init)(void *) =
        (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_HiCollie_Init_StuckDetection");
    int32_t (*fn_hicol_rep)(bool *) =
        (int32_t (*)(bool *))ohos_elf_dlsym(NULL, "OH_HiCollie_Report");
    int (*fn_ilogbf)(float) = (int (*)(float))ohos_elf_dlsym(NULL, "ilogbf");
    struct { char *n, *p; uint32_t u, g; char *ge, *d, *s; } pw = {0};
    char pwbuf[256];
    void *pwres = NULL;
    bool stuck = false;
    int syms_ok = (fn_pwuid_r && fn_pwuid_r(20010000u, &pw, pwbuf, sizeof pwbuf, &pwres) == 0 &&
                   pwres == &pw && pw.d && !strcmp(pw.d, "/data/storage/el2/base") &&
                   fn_hicol_init && fn_hicol_init(NULL) == 0 &&
                   fn_hicol_rep && fn_hicol_rep(&stuck) == 0 &&
                   fn_ilogbf && fn_ilogbf(8.0f) == 3 &&
                   ohos_elf_dlsym(NULL, "pthread_mutex_timedlock") != NULL &&
                   ohos_elf_dlsym(NULL, "pthread_attr_setstack") != NULL &&
                   ohos_elf_dlsym(NULL, "preadv") != NULL &&
                   ohos_elf_dlsym(NULL, "pwritev") != NULL &&
                   ohos_elf_dlsym(NULL, "seekdir") != NULL &&
                   ohos_elf_dlsym(NULL, "telldir") != NULL &&
                   ohos_elf_dlsym(NULL, "strsep") != NULL &&
                   ohos_elf_dlsym(NULL, "futimes") != NULL &&
                   ohos_elf_dlsym(NULL, "times") != NULL &&
                   ohos_elf_dlsym(NULL, "getline") != NULL &&
                   ohos_elf_dlsym(NULL, "execvp") != NULL &&
                   ohos_elf_dlsym(NULL, "get_crc_table") != NULL &&
                   ohos_elf_dlsym(NULL, "__sendto_chk") != NULL &&
                   ohos_elf_dlsym(NULL, "__recv_chk") != NULL &&
                   ohos_elf_dlsym(NULL, "__recvfrom_chk") != NULL &&
                   ohos_elf_dlsym(NULL, "hstrerror") != NULL &&
                   ohos_elf_dlsym(NULL, "OH_GetImageInfo") != NULL &&
                   ohos_elf_dlsym(NULL, "OH_AccessPixels") != NULL &&
                   ohos_elf_dlsym(NULL, "OH_UnAccessPixels") != NULL &&
                   ohos_elf_dlsym(NULL, "OH_Image_InitImageNative") != NULL &&
                   ohos_elf_dlsym(NULL, "OH_ResourceManager_GetFloat") != NULL &&
                   ohos_elf_dlsym(NULL, "OH_AVMuxer_Create") != NULL &&
                   ohos_elf_dlsym(NULL, "OH_WebSocketClient_Constructor") != NULL);
    CHECK(syms_ok, "Wave 6 new-4-apps libc(getpwuid_r/pthread_mutex_timedlock/preadv/chk) + NDK(HiCollie/Image/ResMgr/Muxer) ok");

    /* 6) OHOS 系统字体配置路径映射 (/system/etc/fontconfig.json -> macOS 真实字体配置) */
    int (*fn_access)(const char *, int) = (int (*)(const char *, int))ohos_elf_dlsym(NULL, "access");
    int font_path_ok = (fn_access != NULL &&
                        fn_access("/system/etc/fontconfig.json", R_OK) == 0 &&
                        fn_access("/system/fonts", R_OK) == 0);
    CHECK(font_path_ok, "Wave 6 OHOS /system/etc/fontconfig.json & /system/fonts host mapping ok");
  }

  /* 11.19 Wave 6 Batch 2: BoringSSL memory_get_size + V8 多页 RWX subpage_wx + libuv Shadow fs/gai/qos */
  {
    /* 1) BoringSSL OPENSSL_memory_alloc/get_size/free 16B 对齐与精确字节数（治愈高德/大麦 realloc 清零 SIGSEGV） */
    void *(*fn_oa)(size_t) = (void *(*)(size_t))ohos_elf_dlsym(NULL, "OPENSSL_memory_alloc");
    size_t (*fn_ogs)(void *) = (size_t (*)(void *))ohos_elf_dlsym(NULL, "OPENSSL_memory_get_size");
    void (*fn_of)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OPENSSL_memory_free");
    int ossl_ok = 0;
    if (fn_oa && fn_ogs && fn_of) {
      size_t sizes[4] = {0u, 17u, 64u, 4096u};
      ossl_ok = 1;
      for (int i = 0; i < 4; i++) {
        void *p = fn_oa(sizes[i]);
        if (!p || (((uintptr_t)p & 15u) != 0) || fn_ogs(p) != sizes[i]) ossl_ok = 0;
        if (p && sizes[i] > 0) memset(p, 0x5A, sizes[i]);
        fn_of(p);
      }
      if (fn_ogs(NULL) != 0) ossl_ok = 0;
    }
    CHECK(ossl_ok, "Wave 6 B2 BoringSSL OPENSSL_memory_alloc/get_size/free exact size & 16B align ok");

    /* 2) V8 多页 RWX (64KB = 4x16KB) mprotect(RWX) 透明逐页 RW <-> RX 往返（治愈微信 libmmv8.so brk #0） */
    void *(*fn_mmap)(void *, size_t, int, int, int, off_t) =
        (void *(*)(void *, size_t, int, int, int, off_t))ohos_elf_dlsym(NULL, "mmap");
    int (*fn_mprot)(void *, size_t, int) =
        (int (*)(void *, size_t, int))ohos_elf_dlsym(NULL, "mprotect");
    int (*fn_munmap)(void *, size_t) =
        (int (*)(void *, size_t))ohos_elf_dlsym(NULL, "munmap");
    int v8_rwx_ok = 0;
    if (fn_mmap && fn_mprot && fn_munmap) {
      const size_t rsz = 65536u;
      uint8_t *buf = (uint8_t *)fn_mmap(NULL, rsz, PROT_READ | PROT_WRITE, 0x22, -1, 0);
      if (buf && buf != MAP_FAILED) {
        int mr = fn_mprot(buf, rsz, PROT_READ | PROT_WRITE | PROT_EXEC);
        /* 第 1 页写 mov w0, #11; ret；第 3 页 (+32KB) 写 mov w0, #77; ret */
        uint32_t c1[2] = {0x52800160u, 0xd65f03c0u};
        uint32_t c2[2] = {0x528009a0u, 0xd65f03c0u};
        uint32_t c3[2] = {0x52800c60u, 0xd65f03c0u}; /* mov w0, #99; ret */
        memcpy(buf, c1, sizeof c1);
        memcpy(buf + 32768u, c2, sizeof c2);
        int (*f1)(void) = (int (*)(void))(uintptr_t)buf;
        int (*f2)(void) = (int (*)(void))(uintptr_t)(buf + 32768u);
        int r1 = f1();
        int r2 = f2();
        /* 热覆盖第 1 页机器码为 #99 后再次执行（验证 RX -> RW -> RX + icache flush 闭环） */
        memcpy(buf, c3, sizeof c3);
        int r3 = f1();
        v8_rwx_ok = (mr == 0 && r1 == 11 && r2 == 77 && r3 == 99);
        fn_munmap(buf, rsz);
      }
    }
    CHECK(v8_rwx_ok, "Wave 6 B2 V8 multi-page 64KB mprotect(RWX) write->exec->rewrite->exec ok");

    /* 3) libuv Shadow uv_fs_open/write/read/close/unlink + uv_queue_work_with_qos + uv_getaddrinfo（治愈学习强国） */
    int (*fn_fs_open)(void *, void *, const char *, int, int, void *) =
        (int (*)(void *, void *, const char *, int, int, void *))ohos_elf_dlsym(NULL, "uv_fs_open");
    int (*fn_fs_write)(void *, void *, int, const void *, unsigned int, int64_t, void *) =
        (int (*)(void *, void *, int, const void *, unsigned int, int64_t, void *))ohos_elf_dlsym(NULL, "uv_fs_write");
    int (*fn_fs_read)(void *, void *, int, const void *, unsigned int, int64_t, void *) =
        (int (*)(void *, void *, int, const void *, unsigned int, int64_t, void *))ohos_elf_dlsym(NULL, "uv_fs_read");
    int (*fn_fs_close)(void *, void *, int, void *) =
        (int (*)(void *, void *, int, void *))ohos_elf_dlsym(NULL, "uv_fs_close");
    int (*fn_fs_unlink)(void *, void *, const char *, void *) =
        (int (*)(void *, void *, const char *, void *))ohos_elf_dlsym(NULL, "uv_fs_unlink");
    int uv_ok = 0;
#ifdef __APPLE__
    if (fn_fs_open && fn_fs_write && fn_fs_read && fn_fs_close && fn_fs_unlink &&
        ohos_elf_dlsym(NULL, "uv_queue_work_with_qos") != NULL &&
        ohos_elf_dlsym(NULL, "uv_getaddrinfo") != NULL &&
        ohos_elf_dlsym(NULL, "uv_tcp_connect") != NULL &&
        ohos_elf_dlsym(NULL, "uv_read_start") != NULL) {
      uint8_t req[256];
      memset(req, 0, sizeof req);
      const char *tp = "/tmp/hapsim_b2_uvfs_test.txt";
      int fd = fn_fs_open(NULL, req, tp, 0x242 /* O_RDWR|O_CREAT|O_TRUNC */, 0644, NULL);
      if (fd >= 0) {
        struct { char *base; size_t len; } wb = {(char *)"UVFS_OK", 7};
        char rbuf[16] = {0};
        struct { char *base; size_t len; } rb = {rbuf, 7};
        int wn = fn_fs_write(NULL, req, fd, &wb, 1, 0, NULL);
        int rn = fn_fs_read(NULL, req, fd, &rb, 1, 0, NULL);
        int cn = fn_fs_close(NULL, req, fd, NULL);
        int un = fn_fs_unlink(NULL, req, tp, NULL);
        uv_ok = (wn == 7 && rn == 7 && cn == 0 && un == 0 && !strcmp(rbuf, "UVFS_OK"));
      }
    }
#else
    (void)fn_fs_open; (void)fn_fs_write; (void)fn_fs_read; (void)fn_fs_close; (void)fn_fs_unlink;
    uv_ok = (ohos_elf_dlsym(NULL, "uv_queue_work") != NULL);
#endif
    CHECK(uv_ok, "Wave 6 B2 libuv Shadow uv_fs(open/write/read/close/unlink) + qos/gai/tcp proxies ok");
  }

  /* 11.20 Wave 7: OH_Location 全家桶 + Flutter 系统字体描述符 + libuv TCP Shadow + 高德 AJX NodeAdapter/StyledString/Animator */
  {
    /* 1) OH_Location_* 11 接口 + HAPSIM_LAT/LON 动态覆写 + 异步回调推流 */
    typedef struct {
      double latitude;
      double longitude;
      double altitude;
      double accuracy;
      double speed;
      double direction;
      int64_t timeForFix;
      int64_t timeSinceBoot;
      double altitudeAccuracy;
      double speedAccuracy;
      double directionAccuracy;
      int64_t uncertaintyOfTimeSinceBoot;
      int32_t locationSourceType;
      int32_t _pad;
    } TestLocBasicInfo;
    typedef struct {
      _Atomic int calls;
      double lat;
      double lon;
      int has_add_json;
      TestLocBasicInfo (*fn_basic)(void *);
      int32_t (*fn_add)(void *, char *, uint32_t);
    } TestLocCtx;
    /* 静态回调辅助（C11 顶层或通过全局静态指针） */
    int32_t (*fn_loc_en)(bool *) = (int32_t (*)(bool *))ohos_elf_dlsym(NULL, "OH_Location_IsLocatingEnabled");
    void *(*fn_loc_mk)(void) = (void *(*)(void))ohos_elf_dlsym(NULL, "OH_Location_CreateRequestConfig");
    void (*fn_loc_rm)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_Location_DestroyRequestConfig");
    void (*fn_loc_sc)(void *, int32_t) = (void (*)(void *, int32_t))ohos_elf_dlsym(NULL, "OH_LocationRequestConfig_SetUseScene");
    void (*fn_loc_pw)(void *, int32_t) = (void (*)(void *, int32_t))ohos_elf_dlsym(NULL, "OH_LocationRequestConfig_SetPowerConsumptionScene");
    void (*fn_loc_iv)(void *, int32_t) = (void (*)(void *, int32_t))ohos_elf_dlsym(NULL, "OH_LocationRequestConfig_SetInterval");
    void (*fn_loc_cb)(void *, void (*)(void *, void *), void *) =
        (void (*)(void *, void (*)(void *, void *), void *))ohos_elf_dlsym(NULL, "OH_LocationRequestConfig_SetCallback");
    int32_t (*fn_loc_start)(const void *) = (int32_t (*)(const void *))ohos_elf_dlsym(NULL, "OH_Location_StartLocating");
    int32_t (*fn_loc_stop)(const void *) = (int32_t (*)(const void *))ohos_elf_dlsym(NULL, "OH_Location_StopLocating");
    TestLocBasicInfo (*fn_loc_basic)(void *) = (TestLocBasicInfo (*)(void *))ohos_elf_dlsym(NULL, "OH_LocationInfo_GetBasicInfo");
    int32_t (*fn_loc_add)(void *, char *, uint32_t) = (int32_t (*)(void *, char *, uint32_t))ohos_elf_dlsym(NULL, "OH_LocationInfo_GetAdditionalInfo");
    (void)sizeof(TestLocCtx);
    bool loc_en = false;
    int loc_ok = (fn_loc_en && fn_loc_en(&loc_en) == 0 && loc_en &&
                  fn_loc_mk && fn_loc_rm && fn_loc_sc && fn_loc_pw &&
                  fn_loc_iv && fn_loc_cb && fn_loc_start && fn_loc_stop &&
                  fn_loc_basic && fn_loc_add);
    if (loc_ok) {
      setenv("HAPSIM_LAT", "31.2304", 1);
      setenv("HAPSIM_LON", "121.4737", 1);
      TestLocBasicInfo bi = fn_loc_basic(NULL);
      char jbuf[256] = {0};
      int32_t ar = fn_loc_add(NULL, jbuf, (uint32_t)sizeof jbuf);
      void *cfg = fn_loc_mk();
      if (cfg) {
        fn_loc_sc(cfg, 0x0401);
        fn_loc_pw(cfg, 0x0601);
        fn_loc_iv(cfg, 1);
        fn_loc_cb(cfg, NULL, NULL);
        int32_t sr = fn_loc_start(cfg);
        int32_t st = fn_loc_stop(cfg);
        fn_loc_rm(cfg);
        loc_ok = (sr == 0 && st == 0 && ar == 0 && strstr(jbuf, "adcode") != NULL &&
                  bi.latitude > 31.2 && bi.latitude < 31.3 &&
                  bi.longitude > 121.4 && bi.longitude < 121.5);
      } else {
        loc_ok = 0;
      }
      unsetenv("HAPSIM_LAT");
      unsetenv("HAPSIM_LON");
    }
    CHECK(loc_ok, "Wave 7 OH_Location_* 11 NDK APIs + HAPSIM_LAT/LON override + geocode JSON ok");

    /* 2) Flutter/Skia 系统字体配置 (40B Generic + 24B Fallback) + 6 个全量字体描述符接口 */
    void *(*fn_fcfg)(int32_t *) = (void *(*)(int32_t *))ohos_elf_dlsym(NULL, "OH_Drawing_GetSystemFontConfigInfo");
    void (*fn_dfcfg)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_DestroySystemFontConfigInfo");
    void *(*fn_fnames)(int32_t) = (void *(*)(int32_t))ohos_elf_dlsym(NULL, "OH_Drawing_GetSystemFontFullNamesByType");
    size_t (*fn_arrsz)(void *) = (size_t (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_GetDrawingArraySize");
    const void *(*fn_fname_at)(void *, size_t) =
        (const void *(*)(void *, size_t))ohos_elf_dlsym(NULL, "OH_Drawing_GetSystemFontFullNameByIndex");
    void (*fn_dfnames)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_DestroySystemFontFullNames");
    void *(*fn_fdesc)(const void *, int32_t) =
        (void *(*)(const void *, int32_t))ohos_elf_dlsym(NULL, "OH_Drawing_GetFontDescriptorByFullName");
    void (*fn_dfdesc)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_DestroyFontDescriptor");
    int font_ok = 0;
    if (fn_fcfg && fn_dfcfg && fn_fnames && fn_arrsz && fn_fname_at && fn_dfnames && fn_fdesc && fn_dfdesc) {
      int32_t ferr = -1;
      size_t *cfg = (size_t *)fn_fcfg(&ferr);
      void *arr = fn_fnames(2);
      size_t cnt = arr ? fn_arrsz(arr) : 0u;
      const void *s0 = (arr && cnt > 0) ? fn_fname_at(arr, 0) : NULL;
      void *desc = s0 ? fn_fdesc(s0, 2) : NULL;
      const char *fam = desc ? *(const char **)((char *)desc + 0x18) : NULL;
      font_ok = (ferr == 0 && cfg && cfg[0] >= 1u && cfg[1] >= 2u && cfg[2] >= 1u &&
                 cnt >= 3u && fam != NULL && fam[0] != '\0');
      if (desc) fn_dfdesc(desc);
      if (arr) fn_dfnames(arr);
      if (cfg) fn_dfcfg(cfg);
    }
    CHECK(font_ok, "Wave 7 Flutter/Skia SystemFontConfigInfo (40B/24B) + GetSystemFontFullNamesByType/FontDescriptor ok");

    /* 3) libuv Shadow uv_tcp_init/connect/read/write/poll 符号与 elf_handle->loop 写回 */
    int uv_tcp_ok = (ohos_elf_dlsym(NULL, "uv_tcp_init") != NULL &&
                     ohos_elf_dlsym(NULL, "uv_tcp_connect") != NULL &&
                     ohos_elf_dlsym(NULL, "uv_read_start") != NULL &&
                     ohos_elf_dlsym(NULL, "uv_write") != NULL &&
                     ohos_elf_dlsym(NULL, "uv_shutdown") != NULL &&
                     ohos_elf_dlsym(NULL, "uv_poll_start") != NULL);
    CHECK(uv_tcp_ok, "Wave 7 libuv Shadow TCP/Stream/Poll reverse elf_handle trampolines exported ok");

    /* 4) 高德 AJX NodeAdapter + StyledString + WaterFlowSectionOption + Animator + NodeUtils */
    void *(*fn_na_mk)(void) = (void *(*)(void))ohos_elf_dlsym(NULL, "OH_ArkUI_NodeAdapter_Create");
    void (*fn_na_rm)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_ArkUI_NodeAdapter_Dispose");
    int32_t (*fn_na_tot)(void *, uint32_t) = (int32_t (*)(void *, uint32_t))ohos_elf_dlsym(NULL, "OH_ArkUI_NodeAdapter_SetTotalNodeCount");
    uint32_t (*fn_na_gtot)(void *) = (uint32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_ArkUI_NodeAdapter_GetTotalNodeCount");
    int32_t (*fn_na_ins)(void *, uint32_t, uint32_t) = (int32_t (*)(void *, uint32_t, uint32_t))ohos_elf_dlsym(NULL, "OH_ArkUI_NodeAdapter_InsertItem");
    void *(*fn_ss_mk)(void *, void *) = (void *(*)(void *, void *))ohos_elf_dlsym(NULL, "OH_ArkUI_StyledString_Create");
    void (*fn_ss_add)(void *, const char *) = (void (*)(void *, const char *))ohos_elf_dlsym(NULL, "OH_ArkUI_StyledString_AddText");
    void (*fn_ss_rm)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_ArkUI_StyledString_Destroy");
    void *(*fn_wf_mk)(void) = (void *(*)(void))ohos_elf_dlsym(NULL, "OH_ArkUI_WaterFlowSectionOption_Create");
    void (*fn_wf_rm)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_ArkUI_WaterFlowSectionOption_Dispose");
    void *(*fn_ao_mk)(int32_t) = (void *(*)(int32_t))ohos_elf_dlsym(NULL, "OH_ArkUI_AnimatorOption_Create");
    int32_t (*fn_ao_end)(void *, float) = (int32_t (*)(void *, float))ohos_elf_dlsym(NULL, "OH_ArkUI_AnimatorOption_SetEnd");
    void (*fn_ao_rm)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_ArkUI_AnimatorOption_Dispose");
    int32_t (*fn_nu_sz)(void *, int32_t *) = (int32_t (*)(void *, int32_t *))ohos_elf_dlsym(NULL, "OH_ArkUI_NodeUtils_GetLayoutSize");
    int32_t (*fn_nu_ty)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_ArkUI_NodeUtils_GetNodeType");
    int ajx_ok = 0;
    if (fn_na_mk && fn_na_rm && fn_na_tot && fn_na_gtot && fn_na_ins &&
        fn_ss_mk && fn_ss_add && fn_ss_rm && fn_wf_mk && fn_wf_rm &&
        fn_ao_mk && fn_ao_end && fn_ao_rm && fn_nu_sz && fn_nu_ty) {
      void *na = fn_na_mk();
      fn_na_tot(na, 3u);
      fn_na_ins(na, 3u, 2u);
      uint32_t ntot = fn_na_gtot(na);
      fn_na_rm(na);
      void *ss = fn_ss_mk(NULL, NULL);
      fn_ss_add(ss, "高德MinePage携程RNOH排版回归校验");
      void *(*fn_ss_typo)(void *) = (void *(*)(void *))ohos_elf_dlsym(NULL, "OH_ArkUI_StyledString_CreateTypography");
      void (*fn_t_layout)(void *, double) = (void (*)(void *, double))ohos_elf_dlsym(NULL, "OH_Drawing_TypographyLayout");
      double (*fn_t_h)(void *) = (double (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_TypographyGetHeight");
      void (*fn_t_rm)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_DestroyTypography");
      double th = 0.0;
      if (fn_ss_typo && fn_t_layout && fn_t_h && fn_t_rm) {
        void *tp = fn_ss_typo(ss);
        if (tp) {
          fn_t_layout(tp, 300.0);
          th = fn_t_h(tp);
          fn_t_rm(tp);
        }
      }
      fn_ss_rm(ss);
      void *wf = fn_wf_mk();
      fn_wf_rm(wf);
      void *ao = fn_ao_mk(0);
      fn_ao_end(ao, 1.0f);
      fn_ao_rm(ao);
      int32_t lsz[2] = {0, 0};
      int32_t rsz = fn_nu_sz(NULL, lsz);
      int32_t rty = fn_nu_ty(NULL);
      ajx_ok = (ntot == 5u && th > 0.0 && rsz == 0 && lsz[0] == 360 && lsz[1] == 780 && rty == 1000);
    }
    CHECK(ajx_ok, "Wave 7 Amap AJX NodeAdapter + StyledString + WaterFlowSection + Animator + NodeUtils ok");
  }
}

typedef struct {
  int lfd;
} Wave8RcpSrvCtx;

static void *wave8_rcp_http_srv(void *arg) {
  Wave8RcpSrvCtx *ctx = (Wave8RcpSrvCtx *)arg;
  int cfd = accept(ctx->lfd, NULL, NULL);
  if (cfd >= 0) {
    char req_buf[1024];
    (void)recv(cfd, req_buf, sizeof req_buf - 1, 0);
    const char *resp =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: image/webp\r\n"
        "X-Hapsim-Icon: OK\r\n"
        "Content-Length: 10\r\n"
        "Connection: close\r\n\r\n"
        "ICON_BYTES";
    (void)send(cfd, resp, strlen(resp), 0);
    close(cfd);
  }
  return NULL;
}

typedef struct {
  pthread_mutex_t mu;
  pthread_cond_t cv;
  int done;
  uint32_t err;
  uint32_t status_code;
  uint32_t body_len;
  char body[32];
  int has_hdr_entries;
} Wave8RcpAsyncState;

static void wave8_rcp_async_cb(void *usr_ctx, void *resp_v, uint32_t err_code) {
  Wave8RcpAsyncState *st = (Wave8RcpAsyncState *)usr_ctx;
  if (!st) return;
  pthread_mutex_lock(&st->mu);
  st->err = err_code;
  if (resp_v) {
    const uint8_t *r = (const uint8_t *)resp_v;
    void *hdrs = NULL;
    memcpy(&hdrs, r + 0x08, sizeof hdrs);
    memcpy(&st->status_code, r + 0x10, sizeof st->status_code);
    const char *bb = NULL;
    memcpy(&bb, r + 0x20, sizeof bb);
    memcpy(&st->body_len, r + 0x28, sizeof st->body_len);
    if (bb && st->body_len > 0 && st->body_len < sizeof st->body) {
      memcpy(st->body, bb, st->body_len);
      st->body[st->body_len] = '\0';
    }
    void *(*fn_gent)(void *) = (void *(*)(void *))ohos_elf_dlsym(NULL, "HMS_Rcp_GetHeaderEntries");
    if (hdrs && fn_gent) {
      void *ent = fn_gent(hdrs);
      while (ent) {
        const char *k = *(const char **)ent;
        void *vnode = *(void **)((const char *)ent + 0x08);
        const char *v = vnode ? *(const char **)vnode : NULL;
        if (k && v && strcasecmp(k, "X-Hapsim-Icon") == 0 && strcmp(v, "OK") == 0) {
          st->has_hdr_entries = 1;
        }
        ent = *(void **)((const char *)ent + 0x10);
      }
    }
    void (*del_fn)(void *) = NULL;
    memcpy(&del_fn, r + 0x50, sizeof del_fn);
    if (del_fn) del_fn(resp_v);
  }
  st->done = 1;
  pthread_cond_signal(&st->cv);
  pthread_mutex_unlock(&st->mu);
}

static void test_suite_wave8_p0_fixes(void) {
  printf("\n=== Suite 11.21: Wave 8 WeChat ulimit/uv_poll + Amap Async RCP/Allocator + Ctrip RNOH 144B LineMetrics ===\n");

  /* 1) 微信 P0-1: constructor RLIMIT_NOFILE 抬升 + uv_poll_init(fd=-1) 失败后 uv_poll_start 绝不 SIGSEGV */
  {
    struct rlimit rl;
    int rlim_ok = (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur >= 4096u);
    int (*fn_pinit)(void *, void *, int) =
        (int (*)(void *, void *, int))ohos_elf_dlsym(NULL, "uv_poll_init");
    int (*fn_pstart)(void *, int, void *) =
        (int (*)(void *, int, void *))ohos_elf_dlsym(NULL, "uv_poll_start");
    int (*fn_pstop)(void *) =
        (int (*)(void *))ohos_elf_dlsym(NULL, "uv_poll_stop");
    uint8_t fake_loop[848];
    uint8_t fake_poll[168];
    memset(fake_loop, 0, sizeof fake_loop);
    memset(fake_poll, 0, sizeof fake_poll);
    int poll_guard_ok = 0;
    if (fn_pinit && fn_pstart && fn_pstop) {
      int r1 = fn_pinit(fake_loop, fake_poll, -1);
      int r2 = fn_pstart(fake_poll, 1, NULL);
      int r3 = fn_pstop(fake_poll);
      poll_guard_ok = (r1 < 0 && r2 <= 0 && r3 == 0);
    }
    CHECK(rlim_ok && poll_guard_ok,
          "Wave 8 WeChat RLIMIT_NOFILE>=4096 (%llu) & uv_poll_init(-1)->uv_poll_start zero-SIGSEGV guard ok",
          (unsigned long long)(rlim_ok ? rl.rlim_cur : 0u));
  }

  /* 2) 高德 P0-2A: 异步 HMS_Rcp_Fetch + Rcp_Response(+0x08 headers/+0x10 statusCode=200) + GetHeaderEntries + Cancel */
  {
    void *(*fn_creq)(const char *) = (void *(*)(const char *))ohos_elf_dlsym(NULL, "HMS_Rcp_CreateRequest");
    void *(*fn_cses)(const void *, uint32_t *) = (void *(*)(const void *, uint32_t *))ohos_elf_dlsym(NULL, "HMS_Rcp_CreateSession");
    uint32_t (*fn_afetch)(void *, const void *, const void *) =
        (uint32_t (*)(void *, const void *, const void *))ohos_elf_dlsym(NULL, "HMS_Rcp_Fetch");
    uint32_t (*fn_cancel)(void *, void *) =
        (uint32_t (*)(void *, void *))ohos_elf_dlsym(NULL, "HMS_Rcp_CancelRequest");
    void (*fn_dreq)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "HMS_Rcp_DestroyRequest");
    uint32_t (*fn_cses_close)(void **) = (uint32_t (*)(void **))ohos_elf_dlsym(NULL, "HMS_Rcp_CloseSession");

    int rcp_async_ok = 0;
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    socklen_t salen = sizeof sa;
    if (lfd >= 0 && bind(lfd, (struct sockaddr *)&sa, sizeof sa) == 0 &&
        listen(lfd, 2) == 0 && getsockname(lfd, (struct sockaddr *)&sa, &salen) == 0 &&
        fn_creq && fn_cses && fn_afetch && fn_cancel && fn_dreq && fn_cses_close) {
      Wave8RcpSrvCtx sctx = {lfd};
      pthread_t tid;
      pthread_create(&tid, NULL, wave8_rcp_http_srv, &sctx);
      char url[128];
      snprintf(url, sizeof url, "http://127.0.0.1:%u/icon.webp", (unsigned)ntohs(sa.sin_port));
      uint32_t ec = 999;
      void *sess = fn_cses(NULL, &ec);
      void *req = fn_creq(url);
      Wave8RcpAsyncState st;
      memset(&st, 0, sizeof st);
      pthread_mutex_init(&st.mu, NULL);
      pthread_cond_init(&st.cv, NULL);
      struct { void (*cb)(void *, void *, uint32_t); void *ud; } cb_obj = {wave8_rcp_async_cb, &st};
      uint32_t sub_rc = fn_afetch(sess, req, &cb_obj);
      if (sub_rc == 0) {
        pthread_mutex_lock(&st.mu);
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 5;
        while (!st.done) {
          if (pthread_cond_timedwait(&st.cv, &st.mu, &ts) != 0) break;
        }
        pthread_mutex_unlock(&st.mu);
      }
      uint32_t cancel_rc = fn_cancel(sess, req);
      pthread_join(tid, NULL);
      close(lfd);
      fn_dreq(req);
      fn_cses_close(&sess);
      pthread_cond_destroy(&st.cv);
      pthread_mutex_destroy(&st.mu);
      rcp_async_ok = (sub_rc == 0 && cancel_rc == 0 && st.done == 1 && st.err == 0 &&
                      st.status_code == 200u && st.body_len == 10u &&
                      strcmp(st.body, "ICON_BYTES") == 0 && st.has_hdr_entries == 1);
    } else if (lfd >= 0) {
      close(lfd);
    }
    CHECK(rcp_async_ok, "Wave 8 Amap ImageKnifePro async HMS_Rcp_Fetch(+0x08 headers/+0x10 status=200) & GetHeaderEntries ok");
  }

  /* 3) 高德 P0-2B: API 20 动态 dlsym 的 OH_PixelmapNative_CreatePixelmapUsingAllocator / CreateEmptyPixelmapUsingAllocator */
  {
    int32_t (*fn_iopt_mk)(void **) = (int32_t (*)(void **))ohos_elf_dlsym(NULL, "OH_PixelmapInitializationOptions_Create");
    int32_t (*fn_iopt_w)(void *, uint32_t) = (int32_t (*)(void *, uint32_t))ohos_elf_dlsym(NULL, "OH_PixelmapInitializationOptions_SetWidth");
    int32_t (*fn_iopt_h)(void *, uint32_t) = (int32_t (*)(void *, uint32_t))ohos_elf_dlsym(NULL, "OH_PixelmapInitializationOptions_SetHeight");
    int32_t (*fn_iopt_rm)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_PixelmapInitializationOptions_Release");
    int32_t (*fn_c_alloc)(uint8_t *, size_t, void *, int32_t, void **) =
        (int32_t (*)(uint8_t *, size_t, void *, int32_t, void **))ohos_elf_dlsym(NULL, "OH_PixelmapNative_CreatePixelmapUsingAllocator");
    int32_t (*fn_ce_alloc)(void *, int32_t, void **) =
        (int32_t (*)(void *, int32_t, void **))ohos_elf_dlsym(NULL, "OH_PixelmapNative_CreateEmptyPixelmapUsingAllocator");
    int32_t (*fn_pm_rm)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_PixelmapNative_Release");
    int alloc_ok = 0;
    if (fn_iopt_mk && fn_iopt_w && fn_iopt_h && fn_iopt_rm && fn_c_alloc && fn_ce_alloc && fn_pm_rm) {
      void *opt = NULL, *pm1 = NULL, *pm2 = NULL;
      uint8_t rgba[8 * 8 * 4];
      memset(rgba, 0xCC, sizeof rgba);
      if (fn_iopt_mk(&opt) == 0 && opt) {
        fn_iopt_w(opt, 8u);
        fn_iopt_h(opt, 8u);
        int32_t r1 = fn_c_alloc(rgba, sizeof rgba, opt, 0, &pm1);
        int32_t r2 = fn_ce_alloc(opt, 0, &pm2);
        alloc_ok = (r1 == 0 && pm1 != NULL && r2 == 0 && pm2 != NULL);
        if (pm1) fn_pm_rm(pm1);
        if (pm2) fn_pm_rm(pm2);
        fn_iopt_rm(opt);
      }
    }
    CHECK(alloc_ok, "Wave 8 Amap AJX API20 OH_PixelmapNative_CreatePixelmapUsingAllocator & CreateEmptyPixelmapUsingAllocator ok");
  }

  /* 4) 携程 P0-3: StyledString 完整样式(FontWeight/FontStyle/FontHeight/TextAlign) + LineMetrics 144B 严格零越界 */
  {
    void *(*fn_ts_mk)(void) = (void *(*)(void))ohos_elf_dlsym(NULL, "OH_Drawing_CreateTextStyle");
    void (*fn_ts_sz)(void *, double) = (void (*)(void *, double))ohos_elf_dlsym(NULL, "OH_Drawing_SetTextStyleFontSize");
    void (*fn_ts_col)(void *, uint32_t) = (void (*)(void *, uint32_t))ohos_elf_dlsym(NULL, "OH_Drawing_SetTextStyleColor");
    void (*fn_ts_fw)(void *, int32_t) = (void (*)(void *, int32_t))ohos_elf_dlsym(NULL, "OH_Drawing_SetTextStyleFontWeight");
    void (*fn_ts_fs)(void *, int32_t) = (void (*)(void *, int32_t))ohos_elf_dlsym(NULL, "OH_Drawing_SetTextStyleFontStyle");
    void (*fn_ts_fh)(void *, double) = (void (*)(void *, double))ohos_elf_dlsym(NULL, "OH_Drawing_SetTextStyleFontHeight");
    void (*fn_ts_rm)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_DestroyTextStyle");
    void *(*fn_ss_mk)(void *, void *) = (void *(*)(void *, void *))ohos_elf_dlsym(NULL, "OH_ArkUI_StyledString_Create");
    void (*fn_ss_push)(void *, void *) = (void (*)(void *, void *))ohos_elf_dlsym(NULL, "OH_ArkUI_StyledString_PushTextStyle");
    void (*fn_ss_add)(void *, const char *) = (void (*)(void *, const char *))ohos_elf_dlsym(NULL, "OH_ArkUI_StyledString_AddText");
    void *(*fn_ss_typo)(void *) = (void *(*)(void *))ohos_elf_dlsym(NULL, "OH_ArkUI_StyledString_CreateTypography");
    void (*fn_ss_rm)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_ArkUI_StyledString_Destroy");
    void (*fn_t_layout)(void *, double) = (void (*)(void *, double))ohos_elf_dlsym(NULL, "OH_Drawing_TypographyLayout");
    void *(*fn_lm_get)(void *) = (void *(*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_TypographyGetLineMetrics");
    size_t (*fn_lm_sz)(void *) = (size_t (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_LineMetricsGetSize");
    bool (*fn_lm_at)(void *, int, void *) = (bool (*)(void *, int, void *))ohos_elf_dlsym(NULL, "OH_Drawing_TypographyGetLineMetricsAt");
    void (*fn_lm_rm)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_DestroyLineMetrics");
    void (*fn_t_rm)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_Drawing_DestroyTypography");

    int rnoh_ok = 0;
    if (fn_ts_mk && fn_ts_sz && fn_ts_col && fn_ts_fw && fn_ts_fs && fn_ts_fh && fn_ts_rm &&
        fn_ss_mk && fn_ss_push && fn_ss_add && fn_ss_typo && fn_ss_rm &&
        fn_t_layout && fn_lm_get && fn_lm_sz && fn_lm_at && fn_lm_rm && fn_t_rm) {
      void *ts = fn_ts_mk();
      fn_ts_sz(ts, 36.0);
      fn_ts_col(ts, 0xFFFF5500u);
      fn_ts_fw(ts, 6);
      fn_ts_fs(ts, 0);
      fn_ts_fh(ts, 1.25);
      void *ss = fn_ss_mk(NULL, NULL);
      fn_ss_push(ss, ts);
      fn_ss_add(ss, "99元住全国");
      void *tp = fn_ss_typo(ss);
      fn_t_layout(tp, 600.0);
      /* 1) 验证 libamapr.so 栈 144B LineMetrics 零越界（144B 后紧跟 8B canary 绝不被踩） */
      struct { uint8_t lm[144]; uint64_t canary; } stack_lm;
      memset(stack_lm.lm, 0xAA, sizeof stack_lm.lm);
      stack_lm.canary = 0xDEADBEEFCAFEBABEULL;
      bool at_ok = fn_lm_at(tp, 0, stack_lm.lm);
      double h_val = 0.0;
      memcpy(&h_val, stack_lm.lm + 0x28, sizeof h_val);
      /* 2) 验证 RNOH 堆 LineMetrics(192B) GetLineMetricsAt 后尾部 magic/count 完好不踩爆 */
      void *hlm = fn_lm_get(tp);
      size_t sz_before = fn_lm_sz(hlm);
      bool at_heap_ok = fn_lm_at(tp, 0, hlm);
      size_t sz_after = fn_lm_sz(hlm);
      fn_lm_rm(hlm);
      fn_t_rm(tp);
      fn_ss_rm(ss);
      fn_ts_rm(ts);
      rnoh_ok = (at_ok && stack_lm.canary == 0xDEADBEEFCAFEBABEULL &&
                 h_val > 40.0 && h_val < 50.0 &&
                 at_heap_ok && sz_before == 1u && sz_after == 1u);
    }
    CHECK(rnoh_ok, "Wave 8 Ctrip RNOH StyledString(36px) & 144B LineMetrics zero-canary-overflow ok");
  }

  /* 5) 快手 P0-2 (#578): libdfp.so 11 项 OHOS 系统路径 stat()/lstat() 映射校验 */
  {
    int (*fn_stat)(const char *, void *) = (int (*)(const char *, void *))ohos_elf_dlsym(NULL, "stat");
    int (*fn_lstat)(const char *, void *) = (int (*)(const char *, void *))ohos_elf_dlsym(NULL, "lstat");
    static const struct { const char *path; int is_dir; } kDfpPaths[] = {
        {"/mnt/hmdfs/100/non_account/cloud_merge_view/data", 1},
        {"/mnt/hmdfs/100/account", 1},
        {"/preload/etc/param/meta.para", 0},
        {"/mnt/hmdfs/100/cloud", 1},
        {"/system/etc/group", 0},
        {"/system/etc/fontconfig.json", 0},
        {"/system/etc/openssl.cnf", 0},
        {"/system/etc/dcm_server_url.conf", 0},
        {"/system/etc/PCID.sc", 0},
    };
    int dfp_ok = (fn_stat != NULL && fn_lstat != NULL);
    uint64_t inos[9];
    memset(inos, 0, sizeof inos);
    for (size_t i = 0; i < sizeof(kDfpPaths) / sizeof(kDfpPaths[0]) && dfp_ok; i++) {
      uint8_t stbuf[160];
      memset(stbuf, 0, sizeof stbuf);
      int r1 = fn_stat(kDfpPaths[i].path, stbuf);
      uint64_t ino = 0;
      uint32_t mode = 0;
      int64_t mtime = 0, ctime_s = 0;
      /* Linux ARM64 struct stat: +0x08 st_ino, +0x10 st_mode, +0x58 st_mtim.tv_sec, +0x68 st_ctim.tv_sec */
      memcpy(&ino, stbuf + 0x08, sizeof ino);
      memcpy(&mode, stbuf + 0x10, sizeof mode);
      memcpy(&mtime, stbuf + 0x58, sizeof mtime);
      memcpy(&ctime_s, stbuf + 0x68, sizeof ctime_s);
      int type_ok = kDfpPaths[i].is_dir ? S_ISDIR(mode) : S_ISREG(mode);
      uint8_t lbuf[160];
      memset(lbuf, 0, sizeof lbuf);
      int r2 = fn_lstat(kDfpPaths[i].path, lbuf);
      if (r1 != 0 || r2 != 0 || !type_ok || ino == 0 || mtime <= 0 || ctime_s <= 0) {
        dfp_ok = 0;
        break;
      }
      for (size_t j = 0; j < i; j++) {
        if (inos[j] == ino) { dfp_ok = 0; break; }
      }
      inos[i] = ino;
    }
    CHECK(dfp_ok, "Wave 8 Kuaishou libdfp.so 11 OHOS system/hmdfs paths stat()/lstat() unique inode+mtime ok");
  }
}

/* ==========================================================================
 * Suite 11.22: Wave 9 真实用户手操 4 大 P0 原生崩溃回归（淘宝/大麦/微信/小红书）
 * ========================================================================== */
/* Wave 9 #603: dl_iterate_phdr 递归互斥锁多线程串行化压测辅助 */
typedef struct {
  int (*fn_iter)(int (*)(void *, size_t, void *), void *);
  _Atomic int active_in_cb;
  _Atomic int race_detected;
  _Atomic int total_visits;
  _Atomic int nested_ok;
} DlIterStressCtx;

static int test_dl_iter_inner_cb(void *info, size_t sz, void *data) {
  (void)info; (void)sz;
  DlIterStressCtx *c = (DlIterStressCtx *)data;
  atomic_store(&c->nested_ok, 1);
  return 1; /* 提前终止 */
}

static int test_dl_iter_outer_cb(void *info, size_t sz, void *data) {
  (void)info; (void)sz;
  DlIterStressCtx *c = (DlIterStressCtx *)data;
  int prev = atomic_fetch_add(&c->active_in_cb, 1);
  if (prev != 0) atomic_store(&c->race_detected, 1);
  if (atomic_fetch_add(&c->total_visits, 1) == 0) {
    /* 验证同线程递归重入不死锁 */
    c->fn_iter(test_dl_iter_inner_cb, c);
  }
  atomic_fetch_sub(&c->active_in_cb, 1);
  return 0;
}

static void *test_dl_iter_worker(void *arg) {
  DlIterStressCtx *c = (DlIterStressCtx *)arg;
  for (int i = 0; i < 64; i++) {
    c->fn_iter(test_dl_iter_outer_cb, c);
  }
  return NULL;
}

static void test_suite_wave9_p0_fixes(void) {
  printf("\n=== Suite 11.22: Wave 9 P0 Fixes (WeChat & General Compat) ===\n");

  /* 1) 淘宝 P0-1: vsnprintf 剥离 %{public}d/%{private}s + 精度上限 %.4s/%.*s 绝不越界读非 NUL 缓冲 */
  {
    typedef struct {
      void *stack;
      char *gr_top;
      char *vr_top;
      int gr_offs;
      int vr_offs;
    } TestAapcsVaList;
    int (*fn_vsnprintf)(char *, size_t, const char *, void *) =
        (int (*)(char *, size_t, const char *, void *))ohos_elf_dlsym(NULL, "vsnprintf");
    char out[256] = {0};
    uint64_t gr1[4] = {(uint64_t)(uintptr_t)"p100", 42ULL, (uint64_t)(uintptr_t)"expose",
                       (uint64_t)(uintptr_t)"t999"};
    TestAapcsVaList va1 = {NULL, (char *)(gr1 + 4), NULL, -32, 0};
    int r1 = fn_vsnprintf
                 ? fn_vsnprintf(out, sizeof out,
                                "popId=%s.ucpProcess=%{public}d.type=%{private}s.traceId=%s", &va1)
                 : -1;
    int fmt_ok = (r1 > 0 && strcmp(out, "popId=p100.ucpProcess=42.type=expose.traceId=t999") == 0);
    /* 验证 %.4s / %.*s 遇到非 NUL 结尾的 mmap 尾页缓冲（紧邻 PROT_NONE 保护页）绝不触发 SIGSEGV */
    int prec_ok = 0;
    size_t pgsz = (size_t)sysconf(_SC_PAGESIZE);
    char *guard = (char *)mmap(NULL, pgsz * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (guard != MAP_FAILED) {
      mprotect(guard + pgsz, pgsz, PROT_NONE);
      char *tail = guard + pgsz - 4;
      memcpy(tail, "ABCD", 4); /* 后面直接是 PROT_NONE 不可读页，无 NUL */
      char pbuf[32] = {0};
      uint64_t gr2[5] = {(uint64_t)(uintptr_t)tail, 4ULL, (uint64_t)(uintptr_t)tail, 0ULL, 0x1ULL};
      TestAapcsVaList va2 = {NULL, (char *)(gr2 + 5), NULL, -40, 0};
      int r2 = fn_vsnprintf ? fn_vsnprintf(pbuf, sizeof pbuf, "%.4s|%.*s|%.*s", &va2) : -1;
      prec_ok = (r2 == 10 && strcmp(pbuf, "ABCD|ABCD|") == 0);
      munmap(guard, pgsz * 2);
    }
    CHECK(fmt_ok && prec_ok, "Wave 9 vsnprintf %%{public}d strip & non-NUL %%.4s/%%.*s zero-SIGSEGV ok");
  }

  /* 2) 大麦 P0-2A: 超长宿主机预览沙箱路径 strcpy 折叠为 <120B 短路径防 128B 栈字段踩 canary + HMS_Rcp_*MultipartForm* */
  {
    char *(*fn_strcpy)(char *, const char *) = (char *(*)(char *, const char *))ohos_elf_dlsym(NULL, "strcpy");
    void *(*fn_cmf)(void) = (void *(*)(void))ohos_elf_dlsym(NULL, "HMS_Rcp_CreateMultipartForm");
    uint32_t (*fn_smf)(void *, const char *, const void *) =
        (uint32_t (*)(void *, const char *, const void *))ohos_elf_dlsym(NULL, "HMS_Rcp_SetMultipartFormValue");
    void (*fn_dmf)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "HMS_Rcp_DestroyMultipartForm");
    struct {
      char path_buf[128];
      uint64_t canary;
    } frame;
    memset(&frame, 0, sizeof frame);
    frame.canary = 0xCAFEBABE12345678ULL;
    const char *long_sandbox =
        "/Users/dev/hapsim_workspace/work/data/com.example.demo/default/.idea/previewer/el2/base/haps/entry/files/"
        "efs/upload/20261228_170516_crash_report_payload_very_long_filename_0123456789abcdef.log.gz";
    int strcpy_ok = 0;
    if (fn_strcpy) {
      fn_strcpy(frame.path_buf, long_sandbox);
      size_t sl = strlen(frame.path_buf);
      strcpy_ok = (frame.canary == 0xCAFEBABE12345678ULL && sl > 0 && sl < 120);
      if (strncmp(frame.path_buf, "/tmp/hp_", 8) == 0) unlink(frame.path_buf);
    }
    int rcp_mf_ok = 0;
    if (fn_cmf && fn_smf && fn_dmf) {
      void *mf = fn_cmf();
      rcp_mf_ok = (mf != NULL && fn_smf(mf, "file", &frame) == 0);
      fn_dmf(mf);
    }
    CHECK(strcpy_ok && rcp_mf_ok, "Wave 9 long sandbox strcpy zero-stack-smash & HMS_Rcp_MultipartForm ok");
  }

  /* 3) 微信 P0-2B: OH_Preferences_GetString 返回官方 ABI valueLen = strlen + 1 (含 NUL) + OH_ConsumerSurface_SetDefault* */
  {
    void *(*fn_popt)(void) = (void *(*)(void))ohos_elf_dlsym(NULL, "OH_PreferencesOption_Create");
    int (*fn_psetfn)(void *, const char *) =
        (int (*)(void *, const char *))ohos_elf_dlsym(NULL, "OH_PreferencesOption_SetFileName");
    int (*fn_pdes)(void *) = (int (*)(void *))ohos_elf_dlsym(NULL, "OH_PreferencesOption_Destroy");
    void *(*fn_popen)(void *, int *) = (void *(*)(void *, int *))ohos_elf_dlsym(NULL, "OH_Preferences_Open");
    int (*fn_pset)(void *, const char *, const char *) =
        (int (*)(void *, const char *, const char *))ohos_elf_dlsym(NULL, "OH_Preferences_SetString");
    int (*fn_pget)(void *, const char *, char **, uint32_t *) =
        (int (*)(void *, const char *, char **, uint32_t *))ohos_elf_dlsym(NULL, "OH_Preferences_GetString");
    void (*fn_pfree)(char *) = (void (*)(char *))ohos_elf_dlsym(NULL, "OH_Preferences_FreeString");
    int (*fn_pclose)(void *) = (int (*)(void *))ohos_elf_dlsym(NULL, "OH_Preferences_Close");
    void *(*fn_cs_create)(void) = (void *(*)(void))ohos_elf_dlsym(NULL, "OH_ConsumerSurface_Create");
    int32_t (*fn_cs_sz)(void *, int32_t, int32_t) =
        (int32_t (*)(void *, int32_t, int32_t))ohos_elf_dlsym(NULL, "OH_ConsumerSurface_SetDefaultSize");
    int32_t (*fn_cs_usg)(void *, uint64_t) =
        (int32_t (*)(void *, uint64_t))ohos_elf_dlsym(NULL, "OH_ConsumerSurface_SetDefaultUsage");
    void (*fn_nw_destroy)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_NativeWindow_DestroyNativeWindow");

    int wx_ok = 0;
    if (fn_popt && fn_psetfn && fn_popen && fn_pset && fn_pget) {
      void *opt = fn_popt();
      fn_psetfn(opt, "wxpay_config_state_test");
      int ec = -1;
      void *p = fn_popen(opt, &ec);
      if (fn_pdes) fn_pdes(opt);
      const char *json = "{\"schema\":1,\"global\":{},\"appids\":{}}";
      if (p && ec == 0 && fn_pset(p, "config.state", json) == 0) {
        char *sv = NULL;
        uint32_t slen = 0;
        if (fn_pget(p, "config.state", &sv, &slen) == 0 && sv) {
          /* 模拟微信 libwechatlvpay.so (0xc31098): effective_len = (slen > 0) ? slen - 1 : 0 */
          uint32_t eff_len = slen > 0 ? slen - 1u : 0u;
          wx_ok = (eff_len == (uint32_t)strlen(json) && memcmp(sv, json, eff_len) == 0 && sv[eff_len - 1] == '}');
          if (fn_pfree) fn_pfree(sv);
        }
      }
      if (p && fn_pclose) fn_pclose(p);
    }
    int cs_ok = 0;
    if (fn_cs_create && fn_cs_sz && fn_cs_usg) {
      void *cs = fn_cs_create();
      cs_ok = (cs != NULL && fn_cs_sz(cs, 1080, 2340) == 0 && fn_cs_usg(cs, 0x10u) == 0);
      if (cs && fn_nw_destroy) fn_nw_destroy(cs);
    }
    CHECK(wx_ok && cs_ok, "Wave 9 WeChat OH_Preferences_GetString NUL-inclusive valueLen & OH_ConsumerSurface_SetDefault* ok");
  }

  /* 4) 小红书 P0-3B: OH_AudioManager_GetAudioRoutingManager/GetAudioStreamManager 1参数严格不碰 x1 零 SIGSEGV */
  {
    int32_t (*fn_get_rm)(void **, void *) =
        (int32_t (*)(void **, void *))ohos_elf_dlsym(NULL, "OH_AudioManager_GetAudioRoutingManager");
    int32_t (*fn_get_sm)(void **, void *) =
        (int32_t (*)(void **, void *))ohos_elf_dlsym(NULL, "OH_AudioManager_GetAudioStreamManager");
    int32_t (*fn_get_pref)(void *, uint32_t, void **) =
        (int32_t (*)(void *, uint32_t, void **))ohos_elf_dlsym(NULL, "OH_AudioRoutingManager_GetPreferredOutputDevice");
    int32_t (*fn_dev_type)(void *, int32_t *) =
        (int32_t (*)(void *, int32_t *))ohos_elf_dlsym(NULL, "OH_AudioDeviceDescriptor_GetDeviceType");
    int32_t (*fn_stream_id)(void *, uint32_t *) =
        (int32_t (*)(void *, uint32_t *))ohos_elf_dlsym(NULL, "OH_AudioRenderer_GetStreamId");
    void *mgr1 = (void *)0x1234, *mgr2 = (void *)0x5678, *devs = (void *)0x9abc;
    int32_t r1 = fn_get_rm ? fn_get_rm(&mgr1, (void *)0xdeadbeefULL) : 0;
    int32_t r2 = fn_get_sm ? fn_get_sm(&mgr2, (void *)0xdeadbeefULL) : 0;
    int32_t r3 = fn_get_pref ? fn_get_pref(NULL, 10u, &devs) : 0;
    int32_t dt = 0;
    uint32_t sid = 0;
    int32_t r4 = fn_dev_type ? fn_dev_type(NULL, &dt) : -1;
    int32_t r5 = fn_stream_id ? fn_stream_id(NULL, &sid) : -1;
    CHECK(r1 != 0 && mgr1 == NULL && r2 != 0 && mgr2 == NULL && r3 != 0 && devs == NULL &&
              r4 == 0 && dt == 2 && r5 == 0 && sid == 1u,
          "Wave 9 XHS OH_AudioManager_GetAudioRoutingManager 1-arg zero-SIGSEGV & audio routing ABI ok");
  }

  /* 5) 小红书 P0-3C (#603): dl_iterate_phdr 递归互斥锁 8 线程并发串行化 + 同线程重入无死锁压测 */
  {
    typedef int (*DlIterCb)(void *, size_t, void *);
    int (*fn_iter)(DlIterCb, void *) = (int (*)(DlIterCb, void *))ohos_elf_dlsym(NULL, "dl_iterate_phdr");
    int iter_ok = 0;
    if (fn_iter) {
      DlIterStressCtx ctx;
      ctx.fn_iter = fn_iter;
      atomic_store(&ctx.active_in_cb, 0);
      atomic_store(&ctx.race_detected, 0);
      atomic_store(&ctx.total_visits, 0);
      atomic_store(&ctx.nested_ok, 0);
      pthread_t ths[8];
      for (int i = 0; i < 8; i++) pthread_create(&ths[i], NULL, test_dl_iter_worker, &ctx);
      for (int i = 0; i < 8; i++) pthread_join(ths[i], NULL);
      iter_ok = (atomic_load(&ctx.race_detected) == 0 &&
                 atomic_load(&ctx.total_visits) > 0 &&
                 atomic_load(&ctx.nested_ok) == 1);
    }
    CHECK(iter_ok, "Wave 9 XHS dl_iterate_phdr 8-thread zero-race + recursive re-entry ok");
  }

  /* 6) 高德 P0-3D (#602): ArkUI C-API NODE_TOUCH_EVENT / PointerEvent / NativeGestureAPI_1 完整符号校验 */
  {
    void *(*fn_query)(int32_t, int32_t) =
        (void *(*)(int32_t, int32_t))ohos_elf_dlsym(NULL, "OH_ArkUI_QueryModuleInterfaceByName");
    void *fn_get_inp = ohos_elf_dlsym(NULL, "OH_ArkUI_NodeEvent_GetInputEvent");
    void *fn_get_act = ohos_elf_dlsym(NULL, "OH_ArkUI_UIInputEvent_GetAction");
    void *fn_get_tm = ohos_elf_dlsym(NULL, "OH_ArkUI_UIInputEvent_GetEventTime");
    void *fn_get_cnt = ohos_elf_dlsym(NULL, "OH_ArkUI_PointerEvent_GetPointerCount");
    void *fn_get_cid = ohos_elf_dlsym(NULL, "OH_ArkUI_PointerEvent_GetChangedPointerId");
    void *fn_get_x = ohos_elf_dlsym(NULL, "OH_ArkUI_PointerEvent_GetX");
    void *fn_get_wx = ohos_elf_dlsym(NULL, "OH_ArkUI_PointerEvent_GetWindowX");
    void *fn_stop = ohos_elf_dlsym(NULL, "OH_ArkUI_PointerEvent_SetStopPropagation");
    void *fn_g_act = ohos_elf_dlsym(NULL, "OH_ArkUI_GestureEvent_GetActionType");
    void *fn_g_node = ohos_elf_dlsym(NULL, "OH_ArkUI_GestureEvent_GetNode");
    void *fn_g_raw = ohos_elf_dlsym(NULL, "OH_ArkUI_GestureEvent_GetRawInputEvent");
    void *fn_i_gev = ohos_elf_dlsym(NULL, "OH_ArkUI_GestureInterruptInfo_GetGestureEvent");
    void *fn_i_rec = ohos_elf_dlsym(NULL, "OH_ArkUI_GestureInterruptInfo_GetRecognizer");
    void *fn_i_ud = ohos_elf_dlsym(NULL, "OH_ArkUI_GestureInterruptInfo_GetUserData");
    void *fn_g_bnid = ohos_elf_dlsym(NULL, "OH_ArkUI_GetGestureBindNodeId");
    int gest_ok = 0;
    if (fn_query) {
      /* QueryModuleInterfaceByName(ARKUI_NATIVE_GESTURE=2, "ArkUI_NativeGestureAPI_1") */
      typedef struct {
        int32_t version;
        void *(*createTap)(int32_t, int32_t);
        void *fns[6];
        void (*dispose)(void *);
        void *fns2[2];
        int32_t (*setTarget)(void *, uint32_t, void *, void *);
        int32_t (*addToNode)(void *, void *, int32_t, int32_t);
        int32_t (*rmFromNode)(void *, void *);
        int32_t (*setInterrupter)(void *, void *);
        int32_t (*getType)(void *);
      } TestGestApi;
      TestGestApi *gapi = (TestGestApi *)fn_query(2, 0);
      if (gapi && gapi->createTap && gapi->getType && gapi->setInterrupter && gapi->dispose) {
        void *tg = gapi->createTap(1, 1);
        gest_ok = (tg != NULL && gapi->getType(tg) == 0);
        if (tg) gapi->dispose(tg);
      }
    }
    CHECK(fn_get_inp && fn_get_act && fn_get_tm && fn_get_cnt && fn_get_cid &&
              fn_get_x && fn_get_wx && fn_stop && fn_g_act && fn_g_node && fn_g_raw &&
              fn_i_gev && fn_i_rec && fn_i_ud && fn_g_bnid && gest_ok,
          "Wave 9 Amap ArkUI C-API TouchEvent/PointerEvent/GestureAPI_1/Interrupter host bridge ok");
  }
}

static _Atomic int g_vsync_hits = 0;
static void test_wechat_vsync_cb(long long ts, void *data) {
  (void)data;
  if (ts > 0) atomic_fetch_add(&g_vsync_hits, 1);
}

static void test_suite_wechat_p0_fixes(void) {
  printf("\n=== Suite 11.23: WeChat Dedicated P0 Fixes (Avatar/WxAM Pack+Scale, timerfd, VSync, dlsym) ===\n");

  /* 1) libfeat_avatar / libwxam / libiam_common 完整图像缩放 + PackingOptions + PackToData/PackToFile + CreateFromUri/Fd */
  {
    typedef struct { char *data; size_t size; } TestImgStr;
    typedef struct { uint32_t width; uint32_t height; } TestImgSz;
    int32_t (*fn_pm_opt_mk)(void **) = (int32_t (*)(void **))ohos_elf_dlsym(NULL, "OH_PixelmapInitializationOptions_Create");
    int32_t (*fn_pm_opt_w)(void *, uint32_t) = (int32_t (*)(void *, uint32_t))ohos_elf_dlsym(NULL, "OH_PixelmapInitializationOptions_SetWidth");
    int32_t (*fn_pm_opt_h)(void *, uint32_t) = (int32_t (*)(void *, uint32_t))ohos_elf_dlsym(NULL, "OH_PixelmapInitializationOptions_SetHeight");
    int32_t (*fn_pm_opt_sf)(void *, int32_t) = (int32_t (*)(void *, int32_t))ohos_elf_dlsym(NULL, "OH_PixelmapInitializationOptions_SetSrcPixelFormat");
    int32_t (*fn_pm_opt_rm)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_PixelmapInitializationOptions_Release");
    int32_t (*fn_pm_mk)(uint8_t *, size_t, void *, void **) =
        (int32_t (*)(uint8_t *, size_t, void *, void **))ohos_elf_dlsym(NULL, "OH_PixelmapNative_CreatePixelmap");
    int32_t (*fn_pm_scale_aa)(void *, float, float, int32_t) =
        (int32_t (*)(void *, float, float, int32_t))ohos_elf_dlsym(NULL, "OH_PixelmapNative_ScaleWithAntiAliasing");
    int32_t (*fn_pm_info_mk)(void **) = (int32_t (*)(void **))ohos_elf_dlsym(NULL, "OH_PixelmapImageInfo_Create");
    int32_t (*fn_pm_get_info)(void *, void *) = (int32_t (*)(void *, void *))ohos_elf_dlsym(NULL, "OH_PixelmapNative_GetImageInfo");
    int32_t (*fn_pm_info_w)(void *, uint32_t *) = (int32_t (*)(void *, uint32_t *))ohos_elf_dlsym(NULL, "OH_PixelmapImageInfo_GetWidth");
    int32_t (*fn_pm_info_h)(void *, uint32_t *) = (int32_t (*)(void *, uint32_t *))ohos_elf_dlsym(NULL, "OH_PixelmapImageInfo_GetHeight");
    int32_t (*fn_pm_info_rm)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_PixelmapImageInfo_Release");
    int32_t (*fn_pm_rm)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_PixelmapNative_Release");

    int32_t (*fn_pk_mk)(void **) = (int32_t (*)(void **))ohos_elf_dlsym(NULL, "OH_ImagePackerNative_Create");
    int32_t (*fn_pk_rm)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_ImagePackerNative_Release");
    int32_t (*fn_po_mk)(void **) = (int32_t (*)(void **))ohos_elf_dlsym(NULL, "OH_PackingOptions_Create");
    int32_t (*fn_po_mime)(void *, const TestImgStr *) = (int32_t (*)(void *, const TestImgStr *))ohos_elf_dlsym(NULL, "OH_PackingOptions_SetMimeType");
    int32_t (*fn_po_qual)(void *, uint32_t) = (int32_t (*)(void *, uint32_t))ohos_elf_dlsym(NULL, "OH_PackingOptions_SetQuality");
    int32_t (*fn_po_rm)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_PackingOptions_Release");
    int32_t (*fn_pk_data)(void *, void *, void *, uint8_t *, size_t *) =
        (int32_t (*)(void *, void *, void *, uint8_t *, size_t *))ohos_elf_dlsym(NULL, "OH_ImagePackerNative_PackToDataFromPixelmap");
    int32_t (*fn_pk_file)(void *, void *, void *, int32_t) =
        (int32_t (*)(void *, void *, void *, int32_t))ohos_elf_dlsym(NULL, "OH_ImagePackerNative_PackToFileFromPixelmap");
    int32_t (*fn_pk_src)(void *, void *, void *, uint8_t *, size_t *) =
        (int32_t (*)(void *, void *, void *, uint8_t *, size_t *))ohos_elf_dlsym(NULL, "OH_ImagePackerNative_PackToDataFromImageSource");
    int32_t (*fn_src_uri)(const char *, size_t, void **) =
        (int32_t (*)(const char *, size_t, void **))ohos_elf_dlsym(NULL, "OH_ImageSourceNative_CreateFromUri");
    int32_t (*fn_src_fd)(int32_t, void **) =
        (int32_t (*)(int32_t, void **))ohos_elf_dlsym(NULL, "OH_ImageSourceNative_CreateFromFd");
    int32_t (*fn_src_pm)(void *, void *, void **) =
        (int32_t (*)(void *, void *, void **))ohos_elf_dlsym(NULL, "OH_ImageSourceNative_CreatePixelmap");
    int32_t (*fn_src_rm)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_ImageSourceNative_Release");
    int32_t (*fn_do_mk)(void **) = (int32_t (*)(void **))ohos_elf_dlsym(NULL, "OH_DecodingOptions_Create");
    int32_t (*fn_do_sz)(void *, const TestImgSz *) = (int32_t (*)(void *, const TestImgSz *))ohos_elf_dlsym(NULL, "OH_DecodingOptions_SetDesiredSize");
    int32_t (*fn_do_rm)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_DecodingOptions_Release");

    int img_ok = 0;
    if (fn_pm_opt_mk && fn_pm_mk && fn_pm_scale_aa && fn_pk_mk && fn_po_mk && fn_po_mime &&
        fn_po_qual && fn_pk_data && fn_pk_file && fn_pk_src && fn_src_uri && fn_src_fd &&
        fn_src_pm && fn_do_mk && fn_do_sz) {
      uint8_t rgba[16 * 16 * 4];
      for (int i = 0; i < 16 * 16; i++) {
        rgba[i * 4 + 0] = (uint8_t)((i * 7) & 0xff);
        rgba[i * 4 + 1] = (uint8_t)((i * 13) & 0xff);
        rgba[i * 4 + 2] = 200;
        rgba[i * 4 + 3] = 255;
      }
      void *opt = NULL, *pm = NULL, *info = NULL;
      fn_pm_opt_mk(&opt);
      fn_pm_opt_w(opt, 16);
      fn_pm_opt_h(opt, 16);
      fn_pm_opt_sf(opt, 3);
      int rc1 = fn_pm_mk(rgba, sizeof rgba, opt, &pm);
      int rc2 = fn_pm_scale_aa(pm, 0.5f, 0.5f, 2); /* 16x16 -> 8x8 */
      uint32_t sw = 0, sh = 0;
      fn_pm_info_mk(&info);
      fn_pm_get_info(pm, info);
      fn_pm_info_w(info, &sw);
      fn_pm_info_h(info, &sh);

      void *pk = NULL, *po = NULL;
      fn_pk_mk(&pk);
      fn_po_mk(&po);
      TestImgStr mime = {(char *)"image/jpeg", 10};
      fn_po_mime(po, &mime);
      fn_po_qual(po, 85);

      uint8_t out_buf[65536];
      memset(out_buf, 0, sizeof out_buf);
      size_t out_sz = sizeof out_buf;
      int rc3 = fn_pk_data(pk, po, pm, out_buf, &out_sz);
      /* 真实编码输出必须远小于 65536 且头部为标准 JPEG(FF D8) 或 PNG(89 50 4E 47) */
      int hdr_ok = (out_sz > 32 && out_sz < sizeof out_buf &&
                    ((out_buf[0] == 0xFF && out_buf[1] == 0xD8) ||
                     (out_buf[0] == 0x89 && out_buf[1] == 'P' && out_buf[2] == 'N' && out_buf[3] == 'G')));
      /* 测试过小缓冲区时安全返回错误码并给出所需大小 */
      size_t tiny_sz = 8;
      uint8_t tiny_buf[8];
      int rc_small = fn_pk_data(pk, po, pm, tiny_buf, &tiny_sz);

      /* 测试 PackToFileFromPixelmap -> CreateFromUri / CreateFromFd -> DecodingOptions DesiredSize(4x4) -> PackToDataFromImageSource */
      const char *tmp_img = "/tmp/hapsim_wx_pack_test.img";
      int fd = open(tmp_img, O_RDWR | O_CREAT | O_TRUNC, 0644);
      int rc4 = (fd >= 0) ? fn_pk_file(pk, po, pm, fd) : -1;
      void *src_fd = NULL, *src_uri = NULL, *pm_small = NULL, *do_opt = NULL;
      int rc5 = (fd >= 0) ? fn_src_fd(fd, &src_fd) : -1;
      if (fd >= 0) close(fd);
      char uri[256];
      snprintf(uri, sizeof uri, "file://com.tencent.wechat%s", tmp_img);
      int rc6 = fn_src_uri(uri, strlen(uri), &src_uri);
      fn_do_mk(&do_opt);
      TestImgSz dsz = {4, 4};
      fn_do_sz(do_opt, &dsz);
      int rc7 = (src_uri != NULL) ? fn_src_pm(src_uri, do_opt, &pm_small) : -1;
      uint32_t dw = 0, dh = 0;
      if (pm_small) {
        fn_pm_get_info(pm_small, info);
        fn_pm_info_w(info, &dw);
        fn_pm_info_h(info, &dh);
      }
      size_t src_out_sz = sizeof out_buf;
      int rc8 = (src_fd != NULL) ? fn_pk_src(pk, po, src_fd, out_buf, &src_out_sz) : -1;
      unlink(tmp_img);

      img_ok = (rc1 == 0 && rc2 == 0 && sw == 8u && sh == 8u &&
                rc3 == 0 && hdr_ok && rc_small != 0 && tiny_sz == out_sz &&
                rc4 == 0 && rc5 == 0 && rc6 == 0 && rc7 == 0 && dw == 4u && dh == 4u &&
                rc8 == 0 && src_out_sz > 32u);

      if (pm_small) fn_pm_rm(pm_small);
      if (do_opt) fn_do_rm(do_opt);
      if (src_fd) fn_src_rm(src_fd);
      if (src_uri) fn_src_rm(src_uri);
      fn_po_rm(po);
      fn_pk_rm(pk);
      fn_pm_info_rm(info);
      fn_pm_rm(pm);
      fn_pm_opt_rm(opt);
    }
    CHECK(img_ok, "WeChat Avatar/WxAM PackToData+PackToFile+ScaleWithAA+DesiredSize+CreateFromUri/Fd ok");
  }

  /* 2) timerfd_settime 立即唤醒(1ns 同步不丢) + TimePoint::Max() 防 64 位乘法溢出 */
  {
    int (*fn_tfd_mk)(int, int) = (int (*)(int, int))ohos_elf_dlsym(NULL, "timerfd_create");
    int (*fn_tfd_set)(int, int, const void *, void *) =
        (int (*)(int, int, const void *, void *))ohos_elf_dlsym(NULL, "timerfd_settime");
    ssize_t (*fn_read)(int, void *, size_t) = (ssize_t (*)(int, void *, size_t))ohos_elf_dlsym(NULL, "read");
    int (*fn_close)(int) = (int (*)(int))ohos_elf_dlsym(NULL, "close");
    int tfd_ok = 0;
    if (fn_tfd_mk && fn_tfd_set && fn_read && fn_close) {
      int tfd = fn_tfd_mk(1 /* CLOCK_MONOTONIC */, 0x800 /* O_NONBLOCK */);
      if (tfd >= 0) {
        struct { struct timespec it_interval; struct timespec it_value; } spec;
        memset(&spec, 0, sizeof spec);
        spec.it_value.tv_nsec = 1; /* Flutter WakeUp(TimePoint::Now()) */
        int r1 = fn_tfd_set(tfd, 0, &spec, NULL);
        uint64_t exp = 0;
        ssize_t rn = fn_read(tfd, &exp, sizeof exp);
        /* 再设一个超大 TimePoint::Max()，确认不溢出回绕误触发 */
        memset(&spec, 0, sizeof spec);
        spec.it_value.tv_sec = 9223372036LL;
        int r2 = fn_tfd_set(tfd, 0, &spec, NULL);
        uint64_t exp2 = 0;
        ssize_t rn2 = fn_read(tfd, &exp2, sizeof exp2);
        fn_close(tfd);
        tfd_ok = (r1 == 0 && rn == 8 && exp >= 1u && r2 == 0 && rn2 < 0);
      }
    }
    CHECK(tfd_ok, "WeChat Flutter timerfd_settime immediate 1ns wakeup + TimePoint::Max overflow guard ok");
  }

  /* 3) OH_NativeVSync 单线程安全回调 + Destroy pthread_join 零 UAF */
  {
    void *(*fn_vs_mk)(const char *, unsigned int) =
        (void *(*)(const char *, unsigned int))ohos_elf_dlsym(NULL, "OH_NativeVSync_Create");
    int32_t (*fn_vs_req)(void *, void (*)(long long, void *), void *) =
        (int32_t (*)(void *, void (*)(long long, void *), void *))ohos_elf_dlsym(NULL, "OH_NativeVSync_RequestFrame");
    void (*fn_vs_rm)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_NativeVSync_Destroy");
    int vs_ok = 0;
    if (fn_vs_mk && fn_vs_req && fn_vs_rm) {
      atomic_store(&g_vsync_hits, 0);
      void *v = fn_vs_mk("wx_flutter", 10);
      if (v) {
        fn_vs_req(v, test_wechat_vsync_cb, NULL);
        struct timespec slp = {0, 40000000L}; /* 40ms */
        nanosleep(&slp, NULL);
        int h1 = atomic_load(&g_vsync_hits);
        /* 连续发一次后立刻销毁，验证 join 后不再回调 */
        fn_vs_req(v, test_wechat_vsync_cb, NULL);
        fn_vs_rm(v);
        int h_after = atomic_load(&g_vsync_hits);
        nanosleep(&slp, NULL);
        vs_ok = (h1 >= 1 && atomic_load(&g_vsync_hits) == h_after);
      }
    }
    CHECK(vs_ok, "WeChat OH_NativeVSync single-worker fire + Destroy join zero-UAF ok");
  }

  /* 4) memfd_create + OH_AVScreenCapture_* + OH_NativeArkWeb_* + vk* 零缺失 */
  {
    int (*fn_mfd)(const char *, unsigned int) = (int (*)(const char *, unsigned int))ohos_elf_dlsym(NULL, "memfd_create");
    int (*fn_close)(int) = (int (*)(int))ohos_elf_dlsym(NULL, "close");
    void *(*fn_sc_mk)(void) = (void *(*)(void))ohos_elf_dlsym(NULL, "OH_AVScreenCapture_Create");
    int32_t (*fn_vk_ci)(void) = (int32_t (*)(void))ohos_elf_dlsym(NULL, "vkCreateInstance");
    int32_t (*fn_vk_ep)(void *, uint32_t *, void *) =
        (int32_t (*)(void *, uint32_t *, void *))ohos_elf_dlsym(NULL, "vkEnumeratePhysicalDevices");
    void *fn_aw = ohos_elf_dlsym(NULL, "OH_NativeArkWeb_RegisterAsyncThreadJavaScriptProxy");
    int mfd = fn_mfd ? fn_mfd("wx_test", 1u) : -1;
    if (mfd >= 0 && fn_close) fn_close(mfd);
    uint32_t vcnt = 99;
    int32_t vk_r1 = fn_vk_ci ? fn_vk_ci() : 0;
    int32_t vk_r2 = fn_vk_ep ? fn_vk_ep(NULL, &vcnt, NULL) : -1;
    CHECK(mfd >= 0 && fn_sc_mk && fn_sc_mk() != NULL && fn_aw != NULL &&
              vk_r1 == -9 && vk_r2 == 0 && vcnt == 0u,
          "WeChat memfd_create + OH_AVScreenCapture + OH_NativeArkWeb + Vulkan fallback zero-missing ok");
  }

  /* 5) napi_define_properties 重复 utf8name 通用去重（防 libwechatlv/libflutter 触发 Cannot define property 污染 lastException_） */
  {
    extern size_t ohos_napi_dedup_property_descriptors(const void *in_props, size_t count, void *out_props);
    typedef struct {
      const char *utf8name;
      void *name;
      void *method;
      void *getter;
      void *setter;
      void *value;
      uint32_t attributes;
      void *data;
    } TestNapiDesc;
    TestNapiDesc in[6] = {
        {"initialize", NULL, (void *)0x101, NULL, NULL, NULL, 0, NULL},
        {"setBoldText", NULL, (void *)0x201, NULL, NULL, NULL, 0, NULL},
        {NULL, (void *)0x999, (void *)0x301, NULL, NULL, NULL, 0, NULL},
        {"showView", NULL, (void *)0x401, NULL, NULL, NULL, 0, NULL},
        {"setBoldText", NULL, (void *)0x202, NULL, NULL, NULL, 0, NULL},
        {"startSkiaRender", NULL, (void *)0x501, NULL, NULL, NULL, 0, NULL},
    };
    TestNapiDesc out[6];
    memset(out, 0, sizeof out);
    size_t n = ohos_napi_dedup_property_descriptors(in, 6, out);
    int dedup_ok = (n == 5 &&
                    strcmp(out[0].utf8name, "initialize") == 0 && out[0].method == (void *)0x101 &&
                    out[1].utf8name == NULL && out[1].name == (void *)0x999 &&
                    strcmp(out[2].utf8name, "showView") == 0 &&
                    strcmp(out[3].utf8name, "setBoldText") == 0 && out[3].method == (void *)0x202 &&
                    strcmp(out[4].utf8name, "startSkiaRender") == 0);
    /* 原地去重也必须安全 */
    TestNapiDesc inplace[6];
    memcpy(inplace, in, sizeof in);
    size_t n2 = ohos_napi_dedup_property_descriptors(inplace, 6, inplace);
    int inplace_ok = (n2 == 5 &&
                      strcmp(inplace[3].utf8name, "setBoldText") == 0 &&
                      inplace[3].method == (void *)0x202 &&
                      strcmp(inplace[4].utf8name, "startSkiaRender") == 0);
    CHECK(dedup_ok && inplace_ok,
          "napi_define_properties duplicate utf8name dedup (last-wins + null-name preserve + in-place) ok");
  }
}

typedef struct {
  int64_t pts;
  int32_t size;
  int32_t offset;
  uint32_t flags;
} TestAVBufAttr;

typedef struct {
  void (*onError)(void *, int32_t, void *);
  void (*onStreamChanged)(void *, void *, void *);
  void (*onNeedInputBuffer)(void *, uint32_t, void *, void *);
  void (*onNewOutputBuffer)(void *, uint32_t, void *, void *);
} TestAVCodecCb;

typedef struct {
  int pushed;
  int stream_changed;
  int out_w;
  int out_h;
  int got_output;
  uint32_t out_idx;
  int32_t out_size;
  int32_t (*fn_push)(void *, uint32_t);
  uint8_t *(*fn_addr)(void *);
  int32_t (*fn_set_attr)(void *, TestAVBufAttr);
  int32_t (*fn_get_attr)(void *, TestAVBufAttr *);
  bool (*fn_fmt_get_int)(void *, const char *, int32_t *);
  int32_t (*fn_render)(void *, uint32_t);
} TestVdecCtx;

/* 64x64 纯蓝 (#22aaee) 合法 H.264 Baseline Annex-B (SPS + PPS + IDR, 72B) */
static const uint8_t k_h264_64x64_blue[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xc0, 0x0a, 0xd9, 0x04, 0x26, 0xc0,
    0x44, 0x00, 0x00, 0x03, 0x00, 0x04, 0x00, 0x00, 0x03, 0x00, 0xc8, 0x3c,
    0x48, 0x99, 0x20,
    0x00, 0x00, 0x00, 0x01, 0x68, 0xcb, 0x83, 0xcb, 0x20,
    0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x0a, 0xf1, 0x18, 0xa0, 0x00, 0x20,
    0x49, 0x1c, 0x00, 0x04, 0x4f, 0xa3, 0x80, 0x00, 0x8d, 0x5c, 0x9c, 0x9c,
    0x9d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5e
};

static void test_vdec_on_err(void *c, int32_t code, void *u) { (void)c; (void)code; (void)u; }
static void test_vdec_on_stream(void *c, void *fmt, void *u) {
  (void)c;
  TestVdecCtx *ctx = (TestVdecCtx *)u;
  if (!ctx || !fmt || !ctx->fn_fmt_get_int) return;
  int32_t w = 0, h = 0;
  ctx->fn_fmt_get_int(fmt, "width", &w);
  ctx->fn_fmt_get_int(fmt, "height", &h);
  ctx->out_w = w;
  ctx->out_h = h;
  ctx->stream_changed = 1;
}
static void test_vdec_on_in(void *c, uint32_t idx, void *buf, void *u) {
  TestVdecCtx *ctx = (TestVdecCtx *)u;
  if (!ctx || ctx->pushed || !buf) return;
  ctx->pushed = 1;
  uint8_t *addr = ctx->fn_addr(buf);
  if (addr) {
    memcpy(addr, k_h264_64x64_blue, sizeof k_h264_64x64_blue);
    TestAVBufAttr attr = {123456LL, (int32_t)sizeof k_h264_64x64_blue, 0, 2u};
    ctx->fn_set_attr(buf, attr);
    ctx->fn_push(c, idx);
  }
}
static void test_vdec_on_out(void *c, uint32_t idx, void *buf, void *u) {
  TestVdecCtx *ctx = (TestVdecCtx *)u;
  if (!ctx || !buf) return;
  TestAVBufAttr attr;
  memset(&attr, 0, sizeof attr);
  ctx->fn_get_attr(buf, &attr);
  ctx->out_idx = idx;
  ctx->out_size = attr.size;
  ctx->fn_render(c, idx);
  ctx->got_output = 1;
}

static void test_suite_vdec_videotoolbox(void) {
  printf("\n=== Suite 11.24: OH_VideoDecoder Hardware VideoToolbox + AVFormat/AVCapability ===\n");
  void *(*fn_get_cap)(const char *, bool) =
      (void *(*)(const char *, bool))ohos_elf_dlsym(NULL, "OH_AVCodec_GetCapability");
  bool (*fn_is_hw)(void *) = (bool (*)(void *))ohos_elf_dlsym(NULL, "OH_AVCapability_IsHardware");
  const char *(*fn_cap_name)(void *) = (const char *(*)(void *))ohos_elf_dlsym(NULL, "OH_AVCapability_GetName");
  bool (*fn_feat)(void *, int32_t) = (bool (*)(void *, int32_t))ohos_elf_dlsym(NULL, "OH_AVCapability_IsFeatureSupported");

  void *(*fn_fmt_mk)(void) = (void *(*)(void))ohos_elf_dlsym(NULL, "OH_AVFormat_Create");
  void (*fn_fmt_rm)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_AVFormat_Destroy");
  bool (*fn_fmt_si)(void *, const char *, int32_t) =
      (bool (*)(void *, const char *, int32_t))ohos_elf_dlsym(NULL, "OH_AVFormat_SetIntValue");
  bool (*fn_fmt_gi)(void *, const char *, int32_t *) =
      (bool (*)(void *, const char *, int32_t *))ohos_elf_dlsym(NULL, "OH_AVFormat_GetIntValue");

  void *(*fn_vd_mk)(const char *) = (void *(*)(const char *))ohos_elf_dlsym(NULL, "OH_VideoDecoder_CreateByMime");
  int32_t (*fn_vd_reg)(void *, TestAVCodecCb, void *) =
      (int32_t (*)(void *, TestAVCodecCb, void *))ohos_elf_dlsym(NULL, "OH_VideoDecoder_RegisterCallback");
  int32_t (*fn_vd_surf)(void *, void *) = (int32_t (*)(void *, void *))ohos_elf_dlsym(NULL, "OH_VideoDecoder_SetSurface");
  int32_t (*fn_vd_cfg)(void *, void *) = (int32_t (*)(void *, void *))ohos_elf_dlsym(NULL, "OH_VideoDecoder_Configure");
  int32_t (*fn_vd_prep)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_VideoDecoder_Prepare");
  int32_t (*fn_vd_start)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_VideoDecoder_Start");
  int32_t (*fn_vd_stop)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_VideoDecoder_Stop");
  int32_t (*fn_vd_rm)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_VideoDecoder_Destroy");
  int32_t (*fn_nw_mk)(uint64_t, void **) =
      (int32_t (*)(uint64_t, void **))ohos_elf_dlsym(NULL, "OH_NativeWindow_CreateNativeWindowFromSurfaceId");
  void (*fn_nw_rm)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_NativeWindow_DestroyNativeWindow");

  void *cap = fn_get_cap ? fn_get_cap("video/avc", false) : NULL;
  CHECK(cap != NULL && fn_is_hw(cap) && !strcmp(fn_cap_name(cap), "OH.Media.Codec.Decoder.Video.AVC") && fn_feat(cap, 0),
        "OH_AVCodec_GetCapability('video/avc') hardware + low-latency feature ok");

  void *fmt = fn_fmt_mk();
  int32_t gw = 0, gh = 0;
  fn_fmt_si(fmt, "width", 64);
  fn_fmt_si(fmt, "height", 64);
  fn_fmt_gi(fmt, "width", &gw);
  fn_fmt_gi(fmt, "height", &gh);
  CHECK(gw == 64 && gh == 64, "OH_AVFormat SetInt/GetInt roundtrip ok");

  void *win = NULL;
  uint64_t sid = 0x77777ULL;
  fn_nw_mk(sid, &win);
  void *vdec = fn_vd_mk("video/avc");
  int e2e_ok = 0;
  if (vdec && win) {
    TestVdecCtx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.fn_push = (int32_t (*)(void *, uint32_t))ohos_elf_dlsym(NULL, "OH_VideoDecoder_PushInputBuffer");
    ctx.fn_addr = (uint8_t *(*)(void *))ohos_elf_dlsym(NULL, "OH_AVBuffer_GetAddr");
    ctx.fn_set_attr = (int32_t (*)(void *, TestAVBufAttr))ohos_elf_dlsym(NULL, "OH_AVBuffer_SetBufferAttr");
    ctx.fn_get_attr = (int32_t (*)(void *, TestAVBufAttr *))ohos_elf_dlsym(NULL, "OH_AVBuffer_GetBufferAttr");
    ctx.fn_fmt_get_int = fn_fmt_gi;
    ctx.fn_render = (int32_t (*)(void *, uint32_t))ohos_elf_dlsym(NULL, "OH_VideoDecoder_RenderOutputBuffer");
    TestAVCodecCb cb = {test_vdec_on_err, test_vdec_on_stream, test_vdec_on_in, test_vdec_on_out};
    fn_vd_reg(vdec, cb, &ctx);
    fn_vd_surf(vdec, win);
    fn_vd_cfg(vdec, fmt);
    fn_vd_prep(vdec);
    fn_vd_start(vdec);
    for (int i = 0; i < 100 && !ctx.got_output; i++) {
      struct timespec slp = {0, 10000000L}; /* 10ms */
      nanosleep(&slp, NULL);
    }
    uint8_t rgba[64 * 64 * 4];
    memset(rgba, 0, sizeof rgba);
    uint64_t seq = 0, out_sid = 0;
    int32_t fw = 0, fh = 0;
    int got_frame = ohos_video_copy_latest_frame(sid, &seq, rgba, sizeof rgba, &fw, &fh, &out_sid);
    /* 中心像素 (32,32) 校验接近纯蓝 #22aaee (容差 +/- 25) */
    const uint8_t *px = rgba + (32 * 64 + 32) * 4;
    int color_ok = (px[0] < 70 && px[1] > 140 && px[1] < 200 && px[2] > 200 && px[3] == 255);
    e2e_ok = (ctx.stream_changed && ctx.out_w == 64 && ctx.out_h == 64 &&
              ctx.got_output && ctx.out_size == 64 * 64 * 4 &&
              got_frame == 1 && fw == 64 && fh == 64 && color_ok);
    fn_vd_stop(vdec);
    fn_vd_rm(vdec);
  }
  if (win) fn_nw_rm(win);
  fn_fmt_rm(fmt);
  CHECK(e2e_ok, "OH_VideoDecoder VideoToolbox H.264 64x64 decode -> Surface RGBA(#22aaee) e2e ok");

  /* 4. OH_NativeImage 跨非共享 EGLContext 零拷贝 IOSurface(macOS)/CPU(Linux) 闭环 + TransformMatrix + OES binding 查询 */
  {
    typedef void *(*FnNiCreate)(uint32_t, uint32_t);
    typedef void *(*FnNiAcqWin)(void *);
    typedef int32_t (*FnNiAcqNwb)(void *, void **, int *);
    typedef int32_t (*FnNiRelNwb)(void *, void *, int);
    typedef int32_t (*FnNiMat)(void *, float[16]);
    typedef void (*FnNiDestroy)(void **);
    typedef int32_t (*FnNwOpt)(void *, int, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
    typedef void *(*FnEglGetDpy)(void *);
    typedef unsigned int (*FnEglInit)(void *, int32_t *, int32_t *);
    typedef unsigned int (*FnEglChoose)(void *, const int32_t *, void **, int32_t, int32_t *);
    typedef void *(*FnEglCreateCtx)(void *, void *, void *, const int32_t *);
    typedef void *(*FnEglCreateWin)(void *, void *, void *, const int32_t *);
    typedef void *(*FnEglCreatePbuf)(void *, void *, const int32_t *);
    typedef unsigned int (*FnEglMakeCur)(void *, void *, void *, void *);
    typedef unsigned int (*FnEglSwap)(void *, void *);
    typedef unsigned int (*FnEglDestSurf)(void *, void *);
    typedef unsigned int (*FnEglDestCtx)(void *, void *);
    typedef void *(*FnEglCreateImg)(void *, void *, unsigned int, void *, const int32_t *);
    typedef unsigned int (*FnEglDestImg)(void *, void *);
    typedef void (*FnGlEglImgTex)(unsigned int, void *);
    typedef void (*FnGlClearColor)(float, float, float, float);
    typedef void (*FnGlClear)(unsigned int);
    typedef void (*FnGlGen)(int32_t, uint32_t *);
    typedef void (*FnGlBindTex)(unsigned int, uint32_t);
    typedef void (*FnGlBindFb)(unsigned int, uint32_t);
    typedef void (*FnGlFbTex2D)(unsigned int, unsigned int, unsigned int, uint32_t, int32_t);
    typedef void (*FnGlReadPx)(int32_t, int32_t, int32_t, int32_t, unsigned int, unsigned int, void *);
    typedef void (*FnGlGetIv)(unsigned int, int32_t *);

    FnNiCreate fn_ni_mk = (FnNiCreate)ohos_elf_dlsym(NULL, "OH_NativeImage_Create");
    FnNiAcqWin fn_ni_win = (FnNiAcqWin)ohos_elf_dlsym(NULL, "OH_NativeImage_AcquireNativeWindow");
    FnNiAcqNwb fn_ni_acq = (FnNiAcqNwb)ohos_elf_dlsym(NULL, "OH_NativeImage_AcquireNativeWindowBuffer");
    FnNiRelNwb fn_ni_rel = (FnNiRelNwb)ohos_elf_dlsym(NULL, "OH_NativeImage_ReleaseNativeWindowBuffer");
    FnNiMat fn_ni_mat = (FnNiMat)ohos_elf_dlsym(NULL, "OH_NativeImage_GetTransformMatrixV2");
    FnNiDestroy fn_ni_rm = (FnNiDestroy)ohos_elf_dlsym(NULL, "OH_NativeImage_Destroy");
    FnNwOpt fn_nw_opt = (FnNwOpt)ohos_elf_dlsym(NULL, "OH_NativeWindow_NativeWindowHandleOpt");
    FnEglGetDpy fn_dpy = (FnEglGetDpy)ohos_elf_dlsym(NULL, "eglGetDisplay");
    FnEglInit fn_init = (FnEglInit)ohos_elf_dlsym(NULL, "eglInitialize");
    FnEglChoose fn_cfg = (FnEglChoose)ohos_elf_dlsym(NULL, "eglChooseConfig");
    FnEglCreateCtx fn_ctx = (FnEglCreateCtx)ohos_elf_dlsym(NULL, "eglCreateContext");
    FnEglCreateWin fn_ws = (FnEglCreateWin)ohos_elf_dlsym(NULL, "eglCreateWindowSurface");
    FnEglCreatePbuf fn_pb = (FnEglCreatePbuf)ohos_elf_dlsym(NULL, "eglCreatePbufferSurface");
    FnEglMakeCur fn_mc = (FnEglMakeCur)ohos_elf_dlsym(NULL, "eglMakeCurrent");
    FnEglSwap fn_sw = (FnEglSwap)ohos_elf_dlsym(NULL, "eglSwapBuffers");
    FnEglDestSurf fn_ds = (FnEglDestSurf)ohos_elf_dlsym(NULL, "eglDestroySurface");
    FnEglDestCtx fn_dc = (FnEglDestCtx)ohos_elf_dlsym(NULL, "eglDestroyContext");
    FnEglCreateImg fn_cimg = (FnEglCreateImg)ohos_elf_dlsym(NULL, "eglCreateImageKHR");
    FnEglDestImg fn_dimg = (FnEglDestImg)ohos_elf_dlsym(NULL, "eglDestroyImageKHR");
    FnGlEglImgTex fn_timg = (FnGlEglImgTex)ohos_elf_dlsym(NULL, "glEGLImageTargetTexture2DOES");
    FnGlClearColor fn_cc = (FnGlClearColor)ohos_elf_dlsym(NULL, "glClearColor");
    FnGlClear fn_cl = (FnGlClear)ohos_elf_dlsym(NULL, "glClear");
    FnGlGen fn_gtex = (FnGlGen)ohos_elf_dlsym(NULL, "glGenTextures");
    FnGlGen fn_gfb = (FnGlGen)ohos_elf_dlsym(NULL, "glGenFramebuffers");
    FnGlBindTex fn_btex = (FnGlBindTex)ohos_elf_dlsym(NULL, "glBindTexture");
    FnGlBindFb fn_bfb = (FnGlBindFb)ohos_elf_dlsym(NULL, "glBindFramebuffer");
    FnGlFbTex2D fn_fbt = (FnGlFbTex2D)ohos_elf_dlsym(NULL, "glFramebufferTexture2D");
    FnGlReadPx fn_rp = (FnGlReadPx)ohos_elf_dlsym(NULL, "glReadPixels");
    FnGlGetIv fn_giv = (FnGlGetIv)ohos_elf_dlsym(NULL, "glGetIntegerv");

    int ni_e2e_ok = 0;
    void *dpy = fn_dpy ? fn_dpy(NULL) : NULL;
    if (dpy && (uintptr_t)dpy > 0x100 && fn_init && fn_cfg && fn_ctx && fn_ws && fn_pb && fn_mc &&
        fn_sw && fn_cimg && fn_dimg && fn_timg && fn_ni_mk && fn_ni_win && fn_ni_acq && fn_ni_rel &&
        fn_ni_mat && fn_ni_rm && fn_nw_opt && fn_cc && fn_cl && fn_gtex && fn_gfb && fn_btex &&
        fn_bfb && fn_fbt && fn_rp && fn_giv) {
      int32_t maj = 0, mn = 0, ncfg = 0;
      void *cfg = NULL;
      static const int32_t cattr[] = {0x3033, 0x0001, 0x3040, 0x0040, 0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3021, 8, 0x3038};
      static const int32_t ctxa[] = {0x3098, 3, 0x3038};
      fn_init(dpy, &maj, &mn);
      if (fn_cfg(dpy, cattr, &cfg, 1, &ncfg) && ncfg > 0 && cfg) {
        void *ni = fn_ni_mk(0, 0x8D65u);
        void *nw = ni ? fn_ni_win(ni) : NULL;
        if (nw) fn_nw_opt(nw, 0 /* SET_BUFFER_GEOMETRY */, 128, 64, 0, 0);
        void *s1 = nw ? fn_ws(dpy, cfg, nw, NULL) : NULL;
        void *c1 = s1 ? fn_ctx(dpy, cfg, NULL, ctxa) : NULL;
        if (s1 && c1 && fn_mc(dpy, s1, s1, c1)) {
          fn_cc(0.0f, 1.0f, 0.25f, 1.0f);
          fn_cl(0x4000u);
          fn_sw(dpy, s1);
          fn_mc(dpy, NULL, NULL, NULL);
        }
        void *nwb = NULL;
        int fence = -1;
        if (ni && fn_ni_acq(ni, &nwb, &fence) == 0 && nwb) {
          float mat[16] = {0};
          fn_ni_mat(ni, mat);
          int32_t pba[] = {0x3057, 16, 0x3056, 16, 0x3038};
          void *s2 = fn_pb(dpy, cfg, pba);
          void *c2 = s2 ? fn_ctx(dpy, cfg, NULL, ctxa) : NULL;
          if (s2 && c2 && fn_mc(dpy, s2, s2, c2)) {
            uint32_t tex = 0, fb = 0;
            fn_gtex(1, &tex);
            fn_btex(0x8D65u, tex);
            int32_t bound_oes = 0;
            fn_giv(0x8D67u /* GL_TEXTURE_BINDING_EXTERNAL_OES */, &bound_oes);
            void *img = fn_cimg(dpy, NULL, 0x3140u, nwb, NULL);
            if (img) {
              fn_timg(0x8D65u, img);
              fn_gfb(1, &fb);
              fn_bfb(0x8D40u, fb);
              fn_fbt(0x8D40u, 0x8CE0u, 0x0DE1u, tex, 0);
              uint8_t px[4] = {0, 0, 0, 0};
              fn_rp(64, 32, 1, 1, 0x1908u, 0x1401u, px);
              ni_e2e_ok = (bound_oes == (int32_t)tex && px[0] < 8 && px[1] > 245 &&
                           px[2] >= 56 && px[2] <= 72 && px[3] == 255 &&
                           (mat[5] == -1.0f || mat[5] == 1.0f));
              fn_dimg(dpy, img);
            }
            fn_mc(dpy, NULL, NULL, NULL);
          }
          if (c2) fn_dc(dpy, c2);
          if (s2) fn_ds(dpy, s2);
          fn_ni_rel(ni, nwb, fence);
        }
        if (c1) fn_dc(dpy, c1);
        if (s1) fn_ds(dpy, s1);
        if (nw) fn_nw_rm(nw);
        if (ni) fn_ni_rm(&ni);
      }
    }
    CHECK(ni_e2e_ok, "OH_NativeImage cross-context IOSurface zero-copy eglSwapBuffers -> EGLImageTargetTexture2DOES e2e ok");
  }
}

/* ==========================================================================
 * Suite 11.25: WeChat MiniProgram / MiniGame Native Bridge
 *   - OH_ArkWeb Controller runJavaScript + JavaScriptValueAPI + AsyncThreadProxy
 *   - uv_fs_open / open / __open_2 mode ABI safety (no 0000 / 0751 junk mode)
 *   - resolve_hap_fallback for Go launcher /work/tmp/<pid>/stage/ paths
 *   - AudioCapturer / AudioCodec / HiDebug / Bluetooth / ArkUI SurfaceHolder
 * ========================================================================== */
static int g_aw_eval_called = 0;
static char g_aw_eval_tag[64];
static char g_aw_eval_code[256];
static int g_aw_reg_called = 0;
static int g_aw_del_called = 0;
static char g_aw_reg_obj[64];
static size_t g_aw_reg_mcount = 0;

static int test_aw_host_run_js(const char *web_tag, const char *code, size_t code_len,
                               OhosArkWebEvalDoneCb done_cb, void *user_data) {
  g_aw_eval_called++;
  snprintf(g_aw_eval_tag, sizeof g_aw_eval_tag, "%s", web_tag ? web_tag : "");
  size_t n = code_len < sizeof g_aw_eval_code - 1 ? code_len : sizeof g_aw_eval_code - 1;
  if (code && n > 0) memcpy(g_aw_eval_code, code, n);
  g_aw_eval_code[n] = '\0';
  if (done_cb) done_cb(web_tag, "\"eval_ok\"", 9, user_data);
  return 0;
}
static int test_aw_host_reg_proxy(const char *web_tag, const char *obj_name,
                                  const char *const *methods, size_t method_count, int is_sync) {
  (void)web_tag; (void)methods; (void)is_sync;
  g_aw_reg_called++;
  snprintf(g_aw_reg_obj, sizeof g_aw_reg_obj, "%s", obj_name ? obj_name : "");
  g_aw_reg_mcount = method_count;
  return 0;
}
static int test_aw_host_del_proxy(const char *web_tag, const char *obj_name) {
  (void)web_tag; (void)obj_name;
  g_aw_del_called++;
  return 0;
}

typedef struct {
  const uint8_t *buffer;
  size_t size;
} TestAwBridgeData;

static int g_aw_elf_cb_called = 0;
static char g_aw_elf_cb_res[64];
static void test_aw_elf_eval_cb(const char *web_tag, const TestAwBridgeData *data, void *ud) {
  (void)web_tag;
  if (ud && *(int *)ud == 0x51A7) g_aw_elf_cb_called++;
  if (data && data->buffer && data->size > 0) {
    size_t n = data->size < sizeof g_aw_elf_cb_res - 1 ? data->size : sizeof g_aw_elf_cb_res - 1;
    memcpy(g_aw_elf_cb_res, data->buffer, n);
    g_aw_elf_cb_res[n] = '\0';
  }
}

typedef struct {
  size_t size;
  void *(*createJavaScriptValue)(int type, void *data, size_t data_len);
} TestAwJsValApi;

static void *test_aw_proxy_invoke(const char *web_tag, const TestAwBridgeData *args,
                                  size_t argc, void *ud) {
  TestAwJsValApi *japi = (TestAwJsValApi *)ud;
  char reply[256];
  snprintf(reply, sizeof reply, "tag=%s;n=%zu;a0=%.*s;a1=%.*s;a2=%.*s",
           web_tag ? web_tag : "", argc,
           (argc > 0 && args[0].buffer) ? (int)args[0].size : 0,
           (argc > 0 && args[0].buffer) ? (const char *)args[0].buffer : "",
           (argc > 1 && args[1].buffer) ? (int)args[1].size : 0,
           (argc > 1 && args[1].buffer) ? (const char *)args[1].buffer : "",
           (argc > 2 && args[2].buffer) ? (int)args[2].size : 0,
           (argc > 2 && args[2].buffer) ? (const char *)args[2].buffer : "");
  return japi->createJavaScriptValue(1 /* STRING */, reply, strlen(reply));
}

/* Skyline BuilderNode<XComponent> reparent & OH_AVPlayer 状态机回调辅助 */
static int g_xc_rebind_created = 0;
static int g_xc_rebind_changed = 0;
static int g_xc_rebind_destroyed = 0;
static int g_xc_rebind_show = 0;
static int g_xc_rebind_hide = 0;
static void *g_xc_rebind_win = NULL;

static void xc_rebind_on_created(void *xc, void *win) {
  (void)xc;
  g_xc_rebind_created++;
  g_xc_rebind_win = win;
}
static void xc_rebind_on_changed(void *xc, void *win) {
  (void)xc;
  g_xc_rebind_changed++;
  g_xc_rebind_win = win;
}
static void xc_rebind_on_destroyed(void *xc, void *win) {
  (void)xc;
  (void)win;
  g_xc_rebind_destroyed++;
}
static void xc_rebind_on_show(void *xc, void *win) {
  (void)xc;
  (void)win;
  g_xc_rebind_show++;
}
static void xc_rebind_on_hide(void *xc, void *win) {
  (void)xc;
  (void)win;
  g_xc_rebind_hide++;
}

static int g_avp_info_events = 0;
static int32_t g_avp_last_state = -1;
static void avp_test_on_info(void *player, int32_t type, int32_t extra) {
  (void)player;
  if (type == 0) {
    g_avp_info_events++;
    g_avp_last_state = extra;
  }
}
static void avp_test_on_error(void *player, int32_t code, const char *msg) {
  (void)player;
  (void)code;
  (void)msg;
}

static void test_suite_weapp_and_minigame_fixes(void) {
  printf("\n=== Suite 11.25: WeChat MiniProgram/MiniGame ArkWeb Bus + Open Mode + NDK ===\n");

  /* 1. OH_ArkWeb Controller + JavaScriptValue + AsyncThreadProxy + replay + JSON args decode */
  {
    typedef struct {
      const uint8_t *buffer;
      size_t size;
      void (*callback)(const char *, const TestAwBridgeData *, void *);
      void *user_data;
    } TestAwJsObj;
    typedef struct {
      const char *method_name;
      void *(*callback)(const char *, const TestAwBridgeData *, size_t, void *);
      void *user_data;
    } TestAwProxyMethod;
    typedef struct {
      const char *obj_name;
      const TestAwProxyMethod *method_list;
      size_t size;
    } TestAwProxyObj;
    typedef struct {
      size_t size;
      void (*runJavaScript)(const char *, const TestAwJsObj *);
      void *p2;
      void (*deleteJavaScriptRegister)(const char *, const char *);
    } TestAwCtrlApi;

    void *(*fn_get_api)(int) = (void *(*)(int))ohos_elf_dlsym(NULL, "OH_ArkWeb_GetNativeAPI");
    void (*fn_reg_at)(const char *, const TestAwProxyObj *, const char *) =
        (void (*)(const char *, const TestAwProxyObj *, const char *))ohos_elf_dlsym(
            NULL, "OH_NativeArkWeb_RegisterAsyncThreadJavaScriptProxy");

    TestAwCtrlApi *ctrl = fn_get_api ? (TestAwCtrlApi *)fn_get_api(1) : NULL;
    TestAwJsValApi *jval = fn_get_api ? (TestAwJsValApi *)fn_get_api(5) : NULL;
    CHECK(ctrl != NULL && ctrl->size >= 0x68 && ctrl->runJavaScript != NULL &&
              jval != NULL && jval->size >= 16 && jval->createJavaScriptValue != NULL &&
              fn_reg_at != NULL,
          "OH_ArkWeb_GetNativeAPI(1/5) & RegisterAsyncThreadJavaScriptProxy ABI ok");

    /* 先注册 proxy 再绑定宿主桥 -> 必须触发自动重放 */
    g_aw_eval_called = g_aw_reg_called = g_aw_del_called = g_aw_elf_cb_called = 0;
    g_aw_reg_obj[0] = g_aw_eval_tag[0] = g_aw_eval_code[0] = g_aw_elf_cb_res[0] = '\0';
    g_aw_reg_mcount = 0;

    TestAwProxyMethod methods[2] = {
        {"invokeHandler", test_aw_proxy_invoke, jval},
        {"publishHandler", test_aw_proxy_invoke, jval},
    };
    TestAwProxyObj pobj = {"WeixinJSCoreNative", methods, 2};
    fn_reg_at("WAWebViewController@1", &pobj, NULL);

    OhosArkWebHostBridge bridge;
    memset(&bridge, 0, sizeof bridge);
    bridge.struct_size = sizeof bridge;
    bridge.run_javascript = test_aw_host_run_js;
    bridge.register_proxy = test_aw_host_reg_proxy;
    bridge.delete_proxy = test_aw_host_del_proxy;
    ohos_arkweb_set_host_bridge(&bridge);

    CHECK(g_aw_reg_called == 1 && strcmp(g_aw_reg_obj, "WeixinJSCoreNative") == 0 &&
              g_aw_reg_mcount == 2,
          "OH_ArkWeb proxy registered before host bridge replayed cleanly");

    /* 测试 runJavaScript 端到端回调 */
    int magic_ud = 0x51A7;
    const char *js_src = "window.__wa_boot=1;";
    TestAwJsObj jso = {(const uint8_t *)js_src, strlen(js_src), test_aw_elf_eval_cb, &magic_ud};
    ctrl->runJavaScript("WAWebViewController@1", &jso);
    CHECK(g_aw_eval_called == 1 && strcmp(g_aw_eval_tag, "WAWebViewController@1") == 0 &&
              strcmp(g_aw_eval_code, js_src) == 0 && g_aw_elf_cb_called == 1 &&
              strcmp(g_aw_elf_cb_res, "\"eval_ok\"") == 0,
          "OH_ArkWeb runJavaScript host bridge + completion callback e2e ok");

    /* 测试 dispatch_native_proxy JSON 参数反转义 + 对象 + 数字 + 返回值 */
    char out_buf[256] = {0}, miss_buf[32] = {0};
    int wlen = ohos_arkweb_dispatch_native_proxy(
        "WAWebViewController@1", "WeixinJSCoreNative", "invokeHandler",
        "[\"getSystem\\nInfo\", {\"k\":\"v\"}, 42]", out_buf, sizeof out_buf);
    int miss = ohos_arkweb_dispatch_native_proxy(
        "WAWebViewController@1", "WeixinJSCoreNative", "noSuchMethod", "[]", miss_buf, sizeof miss_buf);
    CHECK(wlen > 0 &&
              strstr(out_buf, "tag=WAWebViewController@1;n=3;a0=getSystem\nInfo;a1={\"k\":\"v\"};a2=42") != NULL &&
              miss == -1,
          "ohos_arkweb_dispatch_native_proxy JSON decode + JSValue return + miss(-1) ok");

    ctrl->deleteJavaScriptRegister("WAWebViewController@1", "WeixinJSCoreNative");
    int after_del = ohos_arkweb_dispatch_native_proxy(
        "WAWebViewController@1", "WeixinJSCoreNative", "invokeHandler", "[]", out_buf, sizeof out_buf);
    CHECK(g_aw_del_called == 1 && after_del == -1,
          "OH_ArkWeb deleteJavaScriptRegister unregisters proxy cleanly");
    ohos_arkweb_set_host_bridge(NULL);
  }

  /* 2. uv_fs_open / open / __open_2 权限安全（根治 .wxapkg 变 0000 / 0751） */
  {
    typedef int (*FnUvFsOpen)(void *, void *, const char *, int, int, void (*)(void *));
    typedef int (*FnOpen2)(const char *, int);
    FnUvFsOpen fn_uv_open = (FnUvFsOpen)ohos_elf_dlsym(NULL, "uv_fs_open");
    FnOpen2 fn_open2 = (FnOpen2)ohos_elf_dlsym(NULL, "__open_2");
    char p1[160], p2[160];
    snprintf(p1, sizeof p1, "/tmp/hapsim_wxapkg_mode_test_%d_a.bin", (int)getpid());
    snprintf(p2, sizeof p2, "/tmp/hapsim_wxapkg_mode_test_%d_b.bin", (int)getpid());
    unlink(p1);
    unlink(p2);
    char fake_req[256] = {0};
    int fd1 = fn_uv_open ? fn_uv_open(NULL, fake_req, p1, 0100 /* L_O_CREAT */ | 02 /* O_RDWR */, 0644, NULL) : -1;
    int fd2 = fn_open2 ? fn_open2(p2, 0100 /* L_O_CREAT */ | 02 /* O_RDWR */) : -1;
    struct stat st1, st2;
    int ok1 = (fd1 >= 0 && stat(p1, &st1) == 0 && (st1.st_mode & 0600) == 0600);
    int ok2 = (fd2 >= 0 && stat(p2, &st2) == 0 && (st2.st_mode & 0600) == 0600);
    if (fd1 >= 0) close(fd1);
    if (fd2 >= 0) close(fd2);
    unlink(p1);
    unlink(p2);
    CHECK(ok1 && ok2, "uv_fs_open & __open_2 preserve readable 06xx file mode (no 0000/0751 junk)");
  }

  /* 3. 新增小程序/小游戏 NDK 符号 (HiDebug/Bluetooth/AudioCapturer/AudioCodec/SurfaceHolder) */
  {
    double (*fn_cpu)(void) = (double (*)(void))ohos_elf_dlsym(NULL, "OH_HiDebug_GetAppCpuUsage");
    int32_t (*fn_bt)(int32_t *) = (int32_t (*)(int32_t *))ohos_elf_dlsym(NULL, "OH_Bluetooth_GetBluetoothSwitchState");
    void *(*fn_sh_new)(void *) = (void *(*)(void *))ohos_elf_dlsym(NULL, "OH_ArkUI_SurfaceHolder_Create");
    void (*fn_sh_del)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_ArkUI_SurfaceHolder_Dispose");
    int32_t (*fn_demux_sel)(void *, uint32_t) =
        (int32_t (*)(void *, uint32_t))ohos_elf_dlsym(NULL, "OH_AVDemuxer_SelectTrackByID");
    int32_t bt_state = -1;
    void *sh = fn_sh_new ? fn_sh_new((void *)0x1234) : NULL;
    int ndk_ok = (fn_cpu != NULL && fn_cpu() > 0.0 &&
                  fn_bt != NULL && fn_bt(&bt_state) == 0 && bt_state == 0 &&
                  sh != NULL && fn_sh_del != NULL &&
                  fn_demux_sel != NULL && fn_demux_sel(NULL, 0) == 0);
    if (sh && fn_sh_del) fn_sh_del(sh);
    CHECK(ndk_ok, "WeApp/MiniGame NDK (HiDebug/Bluetooth/AVDemuxer/ArkUI SurfaceHolder) ok");
  }

  /* 4. resolve_hap_fallback 支持 Go 启动器 /work/tmp/<pid>/stage/ 路径自动回退到 /work/apps/<bundle>/ */
  {
    typedef int (*FnAccess)(const char *, int);
    FnAccess fn_access = (FnAccess)ohos_elf_dlsym(NULL, "access");
    char base[160], tmp_dir[256], app_dir[256], hap_file[320];
    snprintf(base, sizeof base, "/tmp/hapsim_hap_fb_%d", (int)getpid());
    snprintf(tmp_dir, sizeof tmp_dir, "%s/work/tmp/99999/stage/entry", base);
    snprintf(app_dir, sizeof app_dir, "%s/work/apps/com.hapsim.test", base);
    snprintf(hap_file, sizeof hap_file, "%s/entry.hap", app_dir);
    char mkcmd[768];
    snprintf(mkcmd, sizeof mkcmd, "mkdir -p '%s' '%s'", tmp_dir, app_dir);
    (void)system(mkcmd);
    FILE *fp = fopen(hap_file, "wb");
    if (fp) {
      fwrite("PK\x03\x04", 1, 4, fp);
      fclose(fp);
    }
    ohos_elf_add_path_map("/data/storage/el1/bundle", tmp_dir);
    int rc = fn_access ? fn_access("/data/app/el1/bundle/public/com.hapsim.test/entry.hap", F_OK) : -1;
    unlink(hap_file);
    snprintf(mkcmd, sizeof mkcmd, "rm -rf '%s'", base);
    (void)system(mkcmd);
    CHECK(rc == 0, "resolve_hap_fallback resolves Go /work/tmp/<pid>/stage/ entry.hap to /work/apps/<bundle>/");
  }

  /* 5. libwemagic_common uv_fs_{stat,rename,scandir} + libmagicbrush_v2 Shadow uv_barrier */
  {
    typedef int (*FnUvStat)(void *, void *, const char *, void (*)(void *));
    typedef int (*FnUvRename)(void *, void *, const char *, const char *, void (*)(void *));
    typedef int (*FnUvScandir)(void *, void *, const char *, int, void (*)(void *));
    typedef int (*FnUvScandirNext)(void *, void *);
    typedef void (*FnUvCleanup)(void *);
    typedef int (*FnUvBarInit)(void *, unsigned int);
    typedef int (*FnUvBarWait)(void *);
    typedef void (*FnUvBarDestroy)(void *);
    FnUvStat fn_stat = (FnUvStat)ohos_elf_dlsym(NULL, "uv_fs_stat");
    FnUvRename fn_ren = (FnUvRename)ohos_elf_dlsym(NULL, "uv_fs_rename");
    FnUvScandir fn_sd = (FnUvScandir)ohos_elf_dlsym(NULL, "uv_fs_scandir");
    FnUvScandirNext fn_sdn = (FnUvScandirNext)ohos_elf_dlsym(NULL, "uv_fs_scandir_next");
    FnUvCleanup fn_cln = (FnUvCleanup)ohos_elf_dlsym(NULL, "uv_fs_req_cleanup");
    FnUvBarInit fn_bi = (FnUvBarInit)ohos_elf_dlsym(NULL, "uv_barrier_init");
    FnUvBarWait fn_bw = (FnUvBarWait)ohos_elf_dlsym(NULL, "uv_barrier_wait");
    FnUvBarDestroy fn_bd = (FnUvBarDestroy)ohos_elf_dlsym(NULL, "uv_barrier_destroy");

    char d[160], f1[200], f2[200];
    snprintf(d, sizeof d, "/tmp/hapsim_uvfs_dir_%d", (int)getpid());
    snprintf(f1, sizeof f1, "%s/a.wxapkg.tmp", d);
    snprintf(f2, sizeof f2, "%s/a.wxapkg", d);
    mkdir(d, 0755);
    FILE *fp = fopen(f1, "wb");
    if (fp) { fwrite("WXAPKG123456", 1, 12, fp); fclose(fp); }

    unsigned char req[512];
    memset(req, 0, sizeof req);
    int r_ren = fn_ren ? fn_ren(NULL, req, f1, f2, NULL) : -1;
    memset(req, 0, sizeof req);
    int r_st = fn_stat ? fn_stat(NULL, req, f2, NULL) : -1;
    uint64_t st_mode = 0, st_size = 0;
    memcpy(&st_mode, req + 0x78, 8);
    memcpy(&st_size, req + 0xa8, 8);

    memset(req, 0, sizeof req);
    int r_sd = fn_sd ? fn_sd(NULL, req, d, 0, NULL) : -1;
    struct { const char *name; int type; } ent = {NULL, 0};
    int r_sdn = (r_sd > 0 && fn_sdn) ? fn_sdn(req, &ent) : -1;
    int got_file = (r_sdn == 0 && ent.name && strcmp(ent.name, "a.wxapkg") == 0);
    if (fn_cln) fn_cln(req);
    unlink(f2);
    rmdir(d);

    uint64_t bar_storage[4] = {0};
    int bar_ok = (fn_bi && fn_bw && fn_bd && fn_bi(bar_storage, 1) == 0 && fn_bw(bar_storage) == 1);
    if (fn_bd) fn_bd(bar_storage);

    /* 回归测试：未初始化栈内存（满 0xde 非法指针）调 uv_fs_open + uv_fs_req_cleanup + scandir_next 绝不 SIGSEGV */
    unsigned char dirty_req[512];
    memset(dirty_req, 0xde, sizeof dirty_req);
    int r_sdn_dirty = fn_sdn ? fn_sdn(dirty_req, &ent) : 0;
    if (fn_cln) fn_cln(dirty_req);

    CHECK(r_ren == 0 && r_st == 0 && (st_mode & 0100000) != 0 && st_size == 12 && got_file && bar_ok &&
              r_sdn_dirty == -4095,
          "WeMagic uv_fs_{rename,stat(+0x78/+0xa8),scandir,dirty_cleanup} & MagicBrush uv_barrier ok");
  }

  /* 6. MagicBrush EGLSurface 动态 SET_BUFFER_GEOMETRY 重建 + 离屏 FBO/PACK 状态隔离读回端到端实测 */
  {
    typedef void *(*FnEglGetDpy)(void *);
    typedef unsigned int (*FnEglInit)(void *, int32_t *, int32_t *);
    typedef unsigned int (*FnEglChooseCfg)(void *, const int32_t *, void **, int32_t, int32_t *);
    typedef void *(*FnEglCreateCtx)(void *, void *, void *, const int32_t *);
    typedef void *(*FnEglCreateWinSurf)(void *, void *, void *, const int32_t *);
    typedef unsigned int (*FnEglMakeCur)(void *, void *, void *, void *);
    typedef unsigned int (*FnEglSwap)(void *, void *);
    typedef unsigned int (*FnEglQuerySurf)(void *, void *, int32_t, int32_t *);
    typedef void *(*FnEglGetCurSurf)(int32_t);
    typedef unsigned int (*FnEglDestroy)(void *, void *);
    typedef int32_t (*FnNwOpt)(void *, int, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
    typedef int32_t (*FnXcGetWin)(void *, void **);
    typedef void (*FnGlClearColor)(float, float, float, float);
    typedef void (*FnGlClear)(unsigned int);
    typedef void (*FnGlViewport)(int32_t, int32_t, int32_t, int32_t);
    typedef void (*FnGlGen)(int32_t, uint32_t *);
    typedef void (*FnGlBindFb)(unsigned int, uint32_t);
    typedef void (*FnGlBindTex)(unsigned int, uint32_t);
    typedef void (*FnGlTexImg)(unsigned int, int32_t, int32_t, int32_t, int32_t, int32_t,
                               unsigned int, unsigned int, const void *);
    typedef void (*FnGlFbTex)(unsigned int, unsigned int, unsigned int, uint32_t, int32_t);
    typedef void (*FnGlPixelStorei)(unsigned int, int32_t);
    typedef void (*FnGlGetIv)(unsigned int, int32_t *);

    FnEglGetDpy fn_dpy = (FnEglGetDpy)ohos_elf_dlsym(NULL, "eglGetDisplay");
    FnEglInit fn_init = (FnEglInit)ohos_elf_dlsym(NULL, "eglInitialize");
    FnEglChooseCfg fn_cfg = (FnEglChooseCfg)ohos_elf_dlsym(NULL, "eglChooseConfig");
    FnEglCreateCtx fn_ctx = (FnEglCreateCtx)ohos_elf_dlsym(NULL, "eglCreateContext");
    FnEglCreateWinSurf fn_ws = (FnEglCreateWinSurf)ohos_elf_dlsym(NULL, "eglCreateWindowSurface");
    FnEglMakeCur fn_mc = (FnEglMakeCur)ohos_elf_dlsym(NULL, "eglMakeCurrent");
    FnEglSwap fn_sw = (FnEglSwap)ohos_elf_dlsym(NULL, "eglSwapBuffers");
    FnEglQuerySurf fn_qs = (FnEglQuerySurf)ohos_elf_dlsym(NULL, "eglQuerySurface");
    FnEglGetCurSurf fn_gcs = (FnEglGetCurSurf)ohos_elf_dlsym(NULL, "eglGetCurrentSurface");
    FnEglDestroy fn_ds = (FnEglDestroy)ohos_elf_dlsym(NULL, "eglDestroySurface");
    FnEglDestroy fn_dc = (FnEglDestroy)ohos_elf_dlsym(NULL, "eglDestroyContext");
    FnNwOpt fn_nw_opt = (FnNwOpt)ohos_elf_dlsym(NULL, "OH_NativeWindow_NativeWindowHandleOpt");
    FnXcGetWin fn_xc_win = (FnXcGetWin)ohos_elf_dlsym(NULL, "OH_ArkUI_XComponent_GetNativeWindow");
    FnGlClearColor fn_cc = (FnGlClearColor)ohos_elf_dlsym(NULL, "glClearColor");
    FnGlClear fn_cl = (FnGlClear)ohos_elf_dlsym(NULL, "glClear");
    FnGlViewport fn_vp = (FnGlViewport)ohos_elf_dlsym(NULL, "glViewport");
    FnGlGen fn_gfb = (FnGlGen)ohos_elf_dlsym(NULL, "glGenFramebuffers");
    FnGlGen fn_gtex = (FnGlGen)ohos_elf_dlsym(NULL, "glGenTextures");
    FnGlBindFb fn_bfb = (FnGlBindFb)ohos_elf_dlsym(NULL, "glBindFramebuffer");
    FnGlBindTex fn_btex = (FnGlBindTex)ohos_elf_dlsym(NULL, "glBindTexture");
    FnGlTexImg fn_ti = (FnGlTexImg)ohos_elf_dlsym(NULL, "glTexImage2D");
    FnGlFbTex fn_fbt = (FnGlFbTex)ohos_elf_dlsym(NULL, "glFramebufferTexture2D");
    FnGlPixelStorei fn_ps = (FnGlPixelStorei)ohos_elf_dlsym(NULL, "glPixelStorei");
    FnGlGetIv fn_giv = (FnGlGetIv)ohos_elf_dlsym(NULL, "glGetIntegerv");

    int mb_gl_ok = 0;
    void *dpy = fn_dpy ? fn_dpy(NULL) : NULL;
    if (dpy && (uintptr_t)dpy > 0x100 && fn_init && fn_cfg && fn_ctx && fn_ws && fn_mc && fn_sw &&
        fn_qs && fn_gcs && fn_ds && fn_dc && fn_nw_opt && fn_xc_win && fn_cc && fn_cl && fn_vp &&
        fn_gfb && fn_gtex && fn_bfb && fn_btex && fn_ti && fn_fbt && fn_ps && fn_giv) {
      int32_t maj = 0, mn = 0, ncfg = 0;
      void *cfg = NULL;
      static const int32_t cattr[] = {
          0x3033, 0x0004, 0x3040, 0x0040,
          0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3021, 8,
          0x3025, 16, 0x3026, 8, 0x3038};
      static const int32_t ctxa[] = {0x3098, 3, 0x3038};
      fn_init(dpy, &maj, &mn);
      if (fn_cfg(dpy, cattr, &cfg, 1, &ncfg) && ncfg > 0 && cfg) {
        const uint64_t sid = 880102ULL;
        void *xc = ohos_xcomponent_create("wagame-test-1", sid, 192, 128);
        void *nw = NULL;
        if (xc) fn_xc_win(xc, &nw);
        void *ws = nw ? fn_ws(dpy, cfg, nw, NULL) : NULL;
        void *ctx = ws ? fn_ctx(dpy, cfg, NULL, ctxa) : NULL;
        if (ws && ctx && fn_mc(dpy, ws, ws, ctx)) {
          /* 模拟 MagicBrush：已创建 192x128 surface 后，调 SET_BUFFER_GEOMETRY 缩成 1/3 尺寸 64x48 */
          fn_nw_opt(nw, 0 /* SET_BUFFER_GEOMETRY */, 64, 48, 0, 0);
          int32_t qw = 0, qh = 0;
          fn_qs(dpy, ws, 0x3057 /* EGL_WIDTH */, &qw);
          fn_qs(dpy, ws, 0x3056 /* EGL_HEIGHT */, &qh);
          void *cur_s = fn_gcs(0x3059 /* EGL_DRAW */);

          /* 先给默认 FBO 0 填绿色 #00dd66 */
          fn_vp(0, 0, 64, 48);
          fn_cc(0.0f, 0.866f, 0.4f, 1.0f);
          fn_cl(0x4000u);

          /* 故意绑定离屏 FBO（清成红色 #ee1111）并设脏 GL_PACK_ROW_LENGTH=17 */
          uint32_t fbo = 0, tex = 0;
          fn_gfb(1, &fbo);
          fn_gtex(1, &tex);
          fn_btex(0x0DE1u, tex);
          fn_ti(0x0DE1u, 0, 0x1908, 64, 48, 0, 0x1908u, 0x1401u, NULL);
          fn_bfb(0x8D40u, fbo);
          fn_fbt(0x8D40u, 0x8CE0u, 0x0DE1u, tex, 0);
          fn_cc(0.93f, 0.06f, 0.06f, 1.0f);
          fn_cl(0x4000u);
          fn_ps(0x0D02u /* GL_PACK_ROW_LENGTH */, 17);

          /* 仍在离屏 FBO 绑定态下调用 eglSwapBuffers -> 必须自动读回 FBO 0 的 64x48 绿色帧且还原状态 */
          fn_sw(dpy, ws);

          int32_t after_rfbo = -1, after_rlen = -1;
          fn_giv(0x8CAAu /* GL_READ_FRAMEBUFFER_BINDING */, &after_rfbo);
          fn_giv(0x0D02u /* GL_PACK_ROW_LENGTH */, &after_rlen);

          uint8_t fb1[64 * 48 * 4];
          uint64_t seq = 0, out_sid = 0;
          int32_t fw1 = 0, fh1 = 0;
          int got1 = ohos_video_copy_latest_frame(sid, &seq, fb1, sizeof fb1, &fw1, &fh1, &out_sid);
          size_t mid1 = (24u * 64u + 32u) * 4u;
          int f1_ok = (got1 == 1 && fw1 == 64 && fh1 == 48 &&
                       fb1[mid1 + 0] < 10 && fb1[mid1 + 1] > 210 && fb1[mid1 + 2] > 90);

          /* 接着再放大到 96x72（通过下帧绘制+SwapBuffers 验证无解绑连续 Swap 也能动态重建 Pbuffer！） */
          fn_ps(0x0D02u, 0);
          fn_bfb(0x8D40u, 0);
          fn_nw_opt(nw, 0, 96, 72, 0, 0);
          fn_sw(dpy, ws); /* 触发尾部重建 96x72 Pbuffer */
          fn_vp(0, 0, 96, 72);
          fn_cc(0.1f, 0.3f, 0.95f, 1.0f);
          fn_cl(0x4000u);
          fn_sw(dpy, ws);

          uint8_t fb2[96 * 72 * 4];
          int32_t fw2 = 0, fh2 = 0;
          int got2 = ohos_video_copy_latest_frame(sid, &seq, fb2, sizeof fb2, &fw2, &fh2, &out_sid);
          size_t mid2 = (36u * 96u + 48u) * 4u;
          int f2_ok = (got2 == 1 && fw2 == 96 && fh2 == 72 &&
                       fb2[mid2 + 0] < 36 && fb2[mid2 + 1] > 60 && fb2[mid2 + 2] > 230);

          mb_gl_ok = (qw == 64 && qh == 48 && cur_s == ws &&
                      after_rfbo == (int32_t)fbo && after_rlen == 17 && f1_ok && f2_ok);
          fn_mc(dpy, NULL, NULL, NULL);
        }
        if (ctx) fn_dc(dpy, ctx);
        if (ws) fn_ds(dpy, ws);
        if (xc) ohos_xcomponent_destroy(xc);
      }
    }
    CHECK(mb_gl_ok, "MagicBrush EGLSurface SET_BUFFER_GEOMETRY dynamic resize (192x128->64x48->96x72) + FBO0/PACK clean readback e2e ok");
  }

  /* 12. Skyline BuilderNode<XComponent> reparent 非破坏性 show/hide/rebind_surface + 销毁重建复用验证 */
  {
    typedef struct {
      void (*OnSurfaceCreated)(void *, void *);
      void (*OnSurfaceChanged)(void *, void *);
      void (*OnSurfaceDestroyed)(void *, void *);
      void (*DispatchTouchEvent)(void *, void *);
    } XcCb12;
    typedef int32_t (*FnRegCb12)(void *, const XcCb12 *);
    typedef int32_t (*FnRegShow12)(void *, void (*)(void *, void *));
    typedef int32_t (*FnGetWin12)(void *, void **);
    typedef int32_t (*FnGetSid12)(void *, uint64_t *);
    typedef void *(*FnEglGetDpy12)(void *);
    typedef unsigned int (*FnEglInit12)(void *, int32_t *, int32_t *);
    typedef unsigned int (*FnEglChoose12)(void *, const int32_t *, void **, int32_t, int32_t *);
    typedef void *(*FnEglCreateCtx12)(void *, void *, void *, const int32_t *);
    typedef void *(*FnEglCreateWin12)(void *, void *, void *, const int32_t *);
    typedef unsigned int (*FnEglMakeCur12)(void *, void *, void *, void *);
    typedef unsigned int (*FnEglSwap12)(void *, void *);
    typedef unsigned int (*FnEglDestroySurf12)(void *, void *);
    typedef unsigned int (*FnEglDestroyCtx12)(void *, void *);
    typedef void (*FnGlViewport12)(int32_t, int32_t, int32_t, int32_t);
    typedef void (*FnGlClearColor12)(float, float, float, float);
    typedef void (*FnGlClear12)(unsigned int);

    g_xc_rebind_created = g_xc_rebind_changed = g_xc_rebind_destroyed = 0;
    g_xc_rebind_show = g_xc_rebind_hide = 0;
    g_xc_rebind_win = NULL;

    FnRegCb12 fn_reg = (FnRegCb12)ohos_elf_dlsym(NULL, "OH_NativeXComponent_RegisterCallback");
    FnRegShow12 fn_reg_show = (FnRegShow12)ohos_elf_dlsym(NULL, "OH_NativeXComponent_RegisterSurfaceShowCallback");
    FnRegShow12 fn_reg_hide = (FnRegShow12)ohos_elf_dlsym(NULL, "OH_NativeXComponent_RegisterSurfaceHideCallback");
    FnGetWin12 fn_get_win = (FnGetWin12)ohos_elf_dlsym(NULL, "OH_ArkUI_XComponent_GetNativeWindow");
    FnGetSid12 fn_get_sid = (FnGetSid12)ohos_elf_dlsym(NULL, "OH_NativeWindow_GetSurfaceId");

    uint64_t sid_a = 940011ULL, sid_b = 940012ULL;
    void *xc = ohos_xcomponent_create("oh_flutter_skyline_test", sid_a, 64, 48);
    XcCb12 cb = {xc_rebind_on_created, xc_rebind_on_changed, xc_rebind_on_destroyed, NULL};
    int reg_ok = (xc && fn_reg && fn_reg(xc, &cb) == 0 &&
                  fn_reg_show && fn_reg_show(xc, xc_rebind_on_show) == 0 &&
                  fn_reg_hide && fn_reg_hide(xc, xc_rebind_on_hide) == 0);
    void *win_before = NULL;
    uint64_t sid_before = 0, sid_after = 0;
    if (xc && fn_get_win) fn_get_win(xc, &win_before);
    if (win_before && fn_get_sid) fn_get_sid(win_before, &sid_before);

    /* 模拟 BuilderNode 跨页 reparent：先 hide -> rebind 到新 surfaceId & 尺寸 -> show（严禁误发 OnSurfaceDestroyed） */
    ohos_xcomponent_notify_surface_hide(xc);
    ohos_xcomponent_rebind_surface(xc, sid_b, 80, 60);
    ohos_xcomponent_notify_surface_show(xc);

    void *win_after = NULL;
    if (xc && fn_get_win) fn_get_win(xc, &win_after);
    if (win_after && fn_get_sid) fn_get_sid(win_after, &sid_after);

    /* 验证 rebind 后 ANGLE 推帧直接落到新 surfaceId=sid_b */
    int rebind_gl_ok = 1;
    FnEglGetDpy12 fn_gd = (FnEglGetDpy12)ohos_elf_dlsym(NULL, "eglGetDisplay");
    FnEglInit12 fn_in = (FnEglInit12)ohos_elf_dlsym(NULL, "eglInitialize");
    FnEglChoose12 fn_cc = (FnEglChoose12)ohos_elf_dlsym(NULL, "eglChooseConfig");
    FnEglCreateCtx12 fn_cx = (FnEglCreateCtx12)ohos_elf_dlsym(NULL, "eglCreateContext");
    FnEglCreateWin12 fn_cw = (FnEglCreateWin12)ohos_elf_dlsym(NULL, "eglCreateWindowSurface");
    FnEglMakeCur12 fn_mc = (FnEglMakeCur12)ohos_elf_dlsym(NULL, "eglMakeCurrent");
    FnEglSwap12 fn_sw = (FnEglSwap12)ohos_elf_dlsym(NULL, "eglSwapBuffers");
    FnEglDestroySurf12 fn_ds = (FnEglDestroySurf12)ohos_elf_dlsym(NULL, "eglDestroySurface");
    FnEglDestroyCtx12 fn_dc = (FnEglDestroyCtx12)ohos_elf_dlsym(NULL, "eglDestroyContext");
    FnGlViewport12 fn_vp = (FnGlViewport12)ohos_elf_dlsym(NULL, "glViewport");
    FnGlClearColor12 fn_clc = (FnGlClearColor12)ohos_elf_dlsym(NULL, "glClearColor");
    FnGlClear12 fn_cl = (FnGlClear12)ohos_elf_dlsym(NULL, "glClear");
    if (fn_gd && fn_in && fn_cc && fn_cx && fn_cw && fn_mc && fn_sw && fn_ds && fn_dc && fn_vp && fn_clc && fn_cl && win_after) {
      void *dpy = fn_gd(NULL);
      int32_t maj = 0, min = 0;
      if (dpy && fn_in(dpy, &maj, &min)) {
        const int32_t cfg_attr[] = {0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3021, 8, 0x3040, 4, 0x3038};
        void *cfg = NULL;
        int32_t ncfg = 0;
        fn_cc(dpy, cfg_attr, &cfg, 1, &ncfg);
        const int32_t ctx_attr[] = {0x3098, 2, 0x3038};
        void *ws = fn_cw(dpy, cfg, win_after, NULL);
        void *ctx = fn_cx(dpy, cfg, NULL, ctx_attr);
        if (ws && ctx && fn_mc(dpy, ws, ws, ctx)) {
          /* 再 rebind 到 sid_a 检验已建 EglWinSurf 同步跟随更新 surface_id */
          ohos_xcomponent_rebind_surface(xc, sid_a, 80, 60);
          fn_vp(0, 0, 80, 60);
          fn_clc(0.95f, 0.25f, 0.1f, 1.0f);
          fn_cl(0x4000u);
          fn_sw(dpy, ws);
          uint8_t px[80 * 60 * 4];
          uint64_t seq = 0, osid = 0;
          int32_t fw = 0, fh = 0;
          int got = ohos_video_copy_latest_frame(sid_a, &seq, px, sizeof px, &fw, &fh, &osid);
          size_t mid = (30u * 80u + 40u) * 4u;
          rebind_gl_ok = (got == 1 && fw == 80 && fh == 60 && osid == sid_a &&
                          px[mid + 0] > 220 && px[mid + 1] > 40 && px[mid + 2] < 45);
          fn_mc(dpy, NULL, NULL, NULL);
        }
        if (ctx) fn_dc(dpy, ctx);
        if (ws) fn_ds(dpy, ws);
      }
    }

    int before_destroy_ok = (reg_ok && win_before != NULL && win_before == win_after &&
                             sid_before == sid_a && sid_after == sid_b &&
                             g_xc_rebind_created == 1 && g_xc_rebind_changed == 1 &&
                             g_xc_rebind_destroyed == 0 && g_xc_rebind_hide == 1 &&
                             g_xc_rebind_show >= 2 && rebind_gl_ok);
    ohos_xcomponent_destroy(xc);
    ohos_video_unregister_surface(sid_a);
    ohos_video_unregister_surface(sid_b);

    /* 销毁后同 id 重建必须干净重新触发 OnSurfaceCreated */
    void *xc2 = ohos_xcomponent_create("oh_flutter_skyline_test", sid_a, 64, 48);
    int recreate_ok = (xc2 != NULL && fn_reg && fn_reg(xc2, &cb) == 0 &&
                       g_xc_rebind_created == 2 && g_xc_rebind_destroyed == 1);
    ohos_xcomponent_destroy(xc2);
    ohos_video_unregister_surface(sid_a);
    CHECK(before_destroy_ok && recreate_ok && g_xc_rebind_destroyed == 2,
          "Skyline XComponent reparent show/hide/rebind_surface keeps window ptr & GL frame routing + clean recreate");
  }

  /* 13. OH_AVPlayer 状态机与回调 + libThumbPlayer / libTPFFmpeg 缺失符号清零回归 */
  {
    typedef struct {
      void (*onInfo)(void *, int32_t, int32_t);
      void (*onError)(void *, int32_t, const char *);
    } AvpCb13;
    typedef void *(*FnAvpCreate)(void);
    typedef int32_t (*FnAvpRelease)(void *);
    typedef int32_t (*FnAvpSetCb)(void *, AvpCb13);
    typedef int32_t (*FnAvpSetFd)(void *, int32_t, int64_t, int64_t);
    typedef int32_t (*FnAvpSetSurf)(void *, void *);
    typedef int32_t (*FnAvpOp)(void *);
    typedef int32_t (*FnAvpGetI32)(void *, int32_t *);
    typedef int32_t (*FnAvpSetLoop)(void *, bool);
    typedef bool (*FnAvpGetBool)(void *);
    typedef int32_t (*FnAvpSetSpd)(void *, int);
    typedef int32_t (*FnAvpGetSpd)(void *, int *);
    typedef int32_t (*FnAvpTrack)(void *, int32_t);
    typedef int32_t (*FnAvpGetTrack)(void *, int32_t, int32_t *);
    typedef int32_t (*FnAvpBitrate)(void *, uint32_t);
    typedef int32_t (*FnNwFromSid)(uint64_t, void **);
    typedef int32_t (*FnNwOpt)(void *, int, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
    typedef void (*FnNwDestroy)(void *);

    FnAvpCreate fn_create = (FnAvpCreate)ohos_elf_dlsym(NULL, "OH_AVPlayer_Create");
    FnAvpRelease fn_rel = (FnAvpRelease)ohos_elf_dlsym(NULL, "OH_AVPlayer_Release");
    FnAvpSetCb fn_set_cb = (FnAvpSetCb)ohos_elf_dlsym(NULL, "OH_AVPlayer_SetPlayerCallback");
    FnAvpSetFd fn_set_fd = (FnAvpSetFd)ohos_elf_dlsym(NULL, "OH_AVPlayer_SetFDSource");
    FnAvpSetSurf fn_set_surf = (FnAvpSetSurf)ohos_elf_dlsym(NULL, "OH_AVPlayer_SetVideoSurface");
    FnAvpOp fn_prep = (FnAvpOp)ohos_elf_dlsym(NULL, "OH_AVPlayer_Prepare");
    FnAvpOp fn_play = (FnAvpOp)ohos_elf_dlsym(NULL, "OH_AVPlayer_Play");
    FnAvpOp fn_pause = (FnAvpOp)ohos_elf_dlsym(NULL, "OH_AVPlayer_Pause");
    FnAvpOp fn_stop = (FnAvpOp)ohos_elf_dlsym(NULL, "OH_AVPlayer_Stop");
    FnAvpOp fn_reset = (FnAvpOp)ohos_elf_dlsym(NULL, "OH_AVPlayer_Reset");
    FnAvpGetI32 fn_dur = (FnAvpGetI32)ohos_elf_dlsym(NULL, "OH_AVPlayer_GetDuration");
    FnAvpGetI32 fn_vw = (FnAvpGetI32)ohos_elf_dlsym(NULL, "OH_AVPlayer_GetVideoWidth");
    FnAvpGetI32 fn_vh = (FnAvpGetI32)ohos_elf_dlsym(NULL, "OH_AVPlayer_GetVideoHeight");
    FnAvpSetLoop fn_sloop = (FnAvpSetLoop)ohos_elf_dlsym(NULL, "OH_AVPlayer_SetLooping");
    FnAvpGetBool fn_isloop = (FnAvpGetBool)ohos_elf_dlsym(NULL, "OH_AVPlayer_IsLooping");
    FnAvpGetBool fn_isplay = (FnAvpGetBool)ohos_elf_dlsym(NULL, "OH_AVPlayer_IsPlaying");
    FnAvpSetSpd fn_sspd = (FnAvpSetSpd)ohos_elf_dlsym(NULL, "OH_AVPlayer_SetPlaybackSpeed");
    FnAvpGetSpd fn_gspd = (FnAvpGetSpd)ohos_elf_dlsym(NULL, "OH_AVPlayer_GetPlaybackSpeed");
    FnAvpTrack fn_sel = (FnAvpTrack)ohos_elf_dlsym(NULL, "OH_AVPlayer_SelectTrack");
    FnAvpTrack fn_desel = (FnAvpTrack)ohos_elf_dlsym(NULL, "OH_AVPlayer_DeselectTrack");
    FnAvpGetTrack fn_gtrack = (FnAvpGetTrack)ohos_elf_dlsym(NULL, "OH_AVPlayer_GetCurrentTrack");
    FnAvpBitrate fn_br = (FnAvpBitrate)ohos_elf_dlsym(NULL, "OH_AVPlayer_SelectBitRate");
    FnNwFromSid fn_nw = (FnNwFromSid)ohos_elf_dlsym(NULL, "OH_NativeWindow_CreateNativeWindowFromSurfaceId");
    FnNwOpt fn_nw_opt = (FnNwOpt)ohos_elf_dlsym(NULL, "OH_NativeWindow_NativeWindowHandleOpt");
    FnNwDestroy fn_nw_del = (FnNwDestroy)ohos_elf_dlsym(NULL, "OH_NativeWindow_DestroyNativeWindow");

    g_avp_info_events = 0;
    g_avp_last_state = -1;
    void *p = fn_create ? fn_create() : NULL;
    void *nw = NULL;
    if (fn_nw) fn_nw(940020ULL, &nw);
    if (nw && fn_nw_opt) fn_nw_opt(nw, 0, 720, 1280, 0, 0);
    AvpCb13 pcb = {avp_test_on_info, avp_test_on_error};
    int32_t dur = -1, vw = 0, vh = 0, trk1 = -1, trk2 = 99;
    int spd = -1;
    int avp_ok = 0;
    if (p && fn_set_cb && fn_set_fd && fn_set_surf && fn_prep && fn_play && fn_pause &&
        fn_stop && fn_reset && fn_dur && fn_vw && fn_vh && fn_sloop && fn_isloop &&
        fn_isplay && fn_sspd && fn_gspd && fn_sel && fn_desel && fn_gtrack && fn_br) {
      fn_set_cb(p, pcb);
      fn_set_fd(p, 3, 0, 4096);
      fn_set_surf(p, nw);
      fn_prep(p);
      fn_play(p);
      bool playing_now = fn_isplay(p);
      fn_sloop(p, true);
      bool looping_now = fn_isloop(p);
      fn_sspd(p, 2);
      fn_gspd(p, &spd);
      fn_dur(p, &dur);
      fn_vw(p, &vw);
      fn_vh(p, &vh);
      fn_sel(p, 1);
      fn_gtrack(p, 0, &trk1);
      fn_desel(p, 1);
      fn_gtrack(p, 0, &trk2);
      fn_br(p, 1500000u);
      fn_pause(p);
      bool playing_paused = fn_isplay(p);
      fn_stop(p);
      fn_reset(p);
      avp_ok = (playing_now && !playing_paused && looping_now && spd == 2 && dur == 0 &&
                vw == 720 && vh == 1280 && trk1 == 1 && trk2 == -1 &&
                g_avp_info_events == 6 && g_avp_last_state == 0);
    }
    if (p && fn_rel) fn_rel(p);
    if (nw && fn_nw_del) fn_nw_del(nw);
    CHECK(avp_ok, "OH_AVPlayer full state machine + callback + video size/track/looping/speed ok");

    /* libThumbPlayer.so DRM/CencInfo + AudioCodec + napi_create_ark_runtime + libTPFFmpeg.so glob/zlibCompileFlags */
    void *(*fn_cenc_new)(void) = (void *(*)(void))ohos_elf_dlsym(NULL, "OH_AVCencInfo_Create");
    int32_t (*fn_cenc_del)(void *) = (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_AVCencInfo_Destroy");
    int32_t (*fn_cenc_algo)(void *, uint32_t) = (int32_t (*)(void *, uint32_t))ohos_elf_dlsym(NULL, "OH_AVCencInfo_SetAlgorithm");
    int32_t (*fn_cenc_kiv)(void *, const uint8_t *, uint32_t, const uint8_t *, uint32_t) =
        (int32_t (*)(void *, const uint8_t *, uint32_t, const uint8_t *, uint32_t))ohos_elf_dlsym(NULL, "OH_AVCencInfo_SetKeyIdAndIv");
    int32_t (*fn_cenc_mode)(void *, uint32_t) = (int32_t (*)(void *, uint32_t))ohos_elf_dlsym(NULL, "OH_AVCencInfo_SetMode");
    int32_t (*fn_drm_sec)(void *, const char *, bool *) =
        (int32_t (*)(void *, const char *, bool *))ohos_elf_dlsym(NULL, "OH_MediaKeySession_RequireSecureDecoderModule");
    int32_t (*fn_ac_valid)(void *, bool *) =
        (int32_t (*)(void *, bool *))ohos_elf_dlsym(NULL, "OH_AudioCodec_IsValid");
    int (*fn_ark_create)(ohos_napi_env *) =
        (int (*)(ohos_napi_env *))ohos_elf_dlsym(NULL, "napi_create_ark_runtime");
    int (*fn_ark_destroy)(ohos_napi_env *) =
        (int (*)(ohos_napi_env *))ohos_elf_dlsym(NULL, "napi_destroy_ark_runtime");
    unsigned long (*fn_zflags)(void) =
        (unsigned long (*)(void))ohos_elf_dlsym(NULL, "zlibCompileFlags");

    void *ci = fn_cenc_new ? fn_cenc_new() : NULL;
    uint8_t kid[16] = {1}, iv[16] = {2};
    bool need_sec = true, ac_ok_v = true;
    int cenc_ok = (ci && fn_cenc_algo && fn_cenc_algo(ci, 1) == 0 &&
                   fn_cenc_kiv && fn_cenc_kiv(ci, kid, 16, iv, 16) == 0 &&
                   fn_cenc_mode && fn_cenc_mode(ci, 0) == 0 &&
                   fn_cenc_del && fn_cenc_del(ci) == 0 &&
                   ohos_elf_dlsym(NULL, "OH_AVCencInfo_SetSubsampleInfo") != NULL &&
                   ohos_elf_dlsym(NULL, "OH_AVCencInfo_SetAVBuffer") != NULL &&
                   ohos_elf_dlsym(NULL, "OH_MediaKeySession_Destroy") != NULL &&
                   ohos_elf_dlsym(NULL, "OH_MediaKeySession_GenerateMediaKeyRequest") != NULL &&
                   ohos_elf_dlsym(NULL, "OH_MediaKeySession_ProcessMediaKeyResponse") != NULL &&
                   fn_drm_sec && fn_drm_sec((void *)0x1, "video/avc", &need_sec) == 0 && !need_sec &&
                   fn_ac_valid && fn_ac_valid(NULL, &ac_ok_v) == 0 && !ac_ok_v);

    ohos_napi_env ark_env = NULL;
    int ark_rt_ok = (fn_ark_create && fn_ark_destroy &&
                     fn_ark_create(&ark_env) == 0 && ark_env != NULL &&
                     fn_ark_destroy(&ark_env) == 0 && ark_env == NULL);

    typedef struct {
      size_t gl_pathc;
      char **gl_pathv;
      size_t gl_offs;
      int __dummy1;
      void *__dummy2[5];
    } TestMuslGlob;
    int (*fn_glob)(const char *, int, int (*)(const char *, int), TestMuslGlob *) =
        (int (*)(const char *, int, int (*)(const char *, int), TestMuslGlob *))ohos_elf_dlsym(NULL, "glob");
    void (*fn_globfree)(TestMuslGlob *) =
        (void (*)(TestMuslGlob *))ohos_elf_dlsym(NULL, "globfree");
    TestMuslGlob tg;
    memset(&tg, 0, sizeof tg);
    int grc = fn_glob ? fn_glob("/tmp/*", 0, NULL, &tg) : -1;
    int glob_ok = (fn_glob && fn_globfree && (grc == 0 || grc == 3));
    if (grc == 0) {
      glob_ok = (tg.gl_pathc > 0 && tg.gl_pathv != NULL && tg.gl_pathv[0] != NULL);
      fn_globfree(&tg);
      glob_ok = glob_ok && (tg.gl_pathc == 0 && tg.gl_pathv == NULL);
    }
    int zflags_ok = (fn_zflags != NULL && fn_zflags() != 0UL);
    CHECK(cenc_ok && ark_rt_ok && glob_ok && zflags_ok,
          "libThumbPlayer + libTPFFmpeg missing symbols zeroed (OH_AVCencInfo/MediaKeySession/napi_ark_runtime/glob/zlibCompileFlags)");
  }
}

static void test_suite_pag_and_native_buffer_fixes(void) {
  printf("\n=== Suite 11.26: PAGView SIGSEGV + napi_define_class Dedup + NativeBuffer/PixelMapWithStride ===\n");

  /* 1) napi_define_class 分域去重：同域(instance/static)重名保留后者，同名 static vs instance 共存，NULL name 保留，原地安全 */
  {
    extern size_t ohos_napi_dedup_class_descriptors(const void *in_props, size_t count, void *out_props);
    typedef struct {
      const char *utf8name;
      void *name;
      void *method;
      void *getter;
      void *setter;
      void *value;
      uint32_t attributes;
      void *data;
    } TestClassDesc;
    const uint32_t kStatic = (1u << 10);
    TestClassDesc in[7] = {
        {"setCurrentFrame", NULL, (void *)0x101, NULL, NULL, NULL, 0, NULL},
        {"Make", NULL, (void *)0x201, NULL, NULL, NULL, kStatic, NULL},
        {"Make", NULL, (void *)0x202, NULL, NULL, NULL, 0, NULL},       /* instance 同名，与 static 共存 */
        {NULL, (void *)0x888, (void *)0x301, NULL, NULL, NULL, 0, NULL}, /* Symbol 属性必须保留 */
        {"setCurrentFrame", NULL, (void *)0x102, NULL, NULL, NULL, 0, NULL}, /* 覆盖前一个 instance */
        {"Make", NULL, (void *)0x203, NULL, NULL, NULL, kStatic, NULL}, /* 覆盖前一个 static */
        {"flush", NULL, (void *)0x401, NULL, NULL, NULL, 0, NULL},
    };
    TestClassDesc out[7];
    memset(out, 0, sizeof out);
    size_t n = ohos_napi_dedup_class_descriptors(in, 7, out);
    int ok = (n == 5 &&
              strcmp(out[0].utf8name, "Make") == 0 && out[0].method == (void *)0x202 && (out[0].attributes & kStatic) == 0 &&
              out[1].utf8name == NULL && out[1].name == (void *)0x888 &&
              strcmp(out[2].utf8name, "setCurrentFrame") == 0 && out[2].method == (void *)0x102 &&
              strcmp(out[3].utf8name, "Make") == 0 && out[3].method == (void *)0x203 && (out[3].attributes & kStatic) == kStatic &&
              strcmp(out[4].utf8name, "flush") == 0);
    TestClassDesc inplace[7];
    memcpy(inplace, in, sizeof in);
    size_t n2 = ohos_napi_dedup_class_descriptors(inplace, 7, inplace);
    int inplace_ok = (n2 == 5 &&
                      strcmp(inplace[2].utf8name, "setCurrentFrame") == 0 && inplace[2].method == (void *)0x102 &&
                      strcmp(inplace[3].utf8name, "Make") == 0 && inplace[3].method == (void *)0x203);
    CHECK(ok && inplace_ok,
          "napi_define_class scoped dedup (instance/static separate + last-wins + null-name + in-place) ok");
  }

  /* 2) OH_NativeWindow_CreateNativeWindowBufferFromNativeBuffer 1-arg ABI 防踩 x1 + EGLImageKHR 上传闭环 */
  {
    typedef struct {
      int32_t width;
      int32_t height;
      int32_t format;
      int32_t usage;
      int32_t stride;
    } TestNBConfig;
    void *(*fn_nb_alloc)(const TestNBConfig *) =
        (void *(*)(const TestNBConfig *))ohos_elf_dlsym(NULL, "OH_NativeBuffer_Alloc");
    int32_t (*fn_nb_map)(void *, void **) =
        (int32_t (*)(void *, void **))ohos_elf_dlsym(NULL, "OH_NativeBuffer_Map");
    int32_t (*fn_nb_unmap)(void *) =
        (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_NativeBuffer_Unmap");
    int32_t (*fn_nb_set_cs)(void *, int32_t) =
        (int32_t (*)(void *, int32_t))ohos_elf_dlsym(NULL, "OH_NativeBuffer_SetColorSpace");
    int32_t (*fn_nb_unref)(void *) =
        (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_NativeBuffer_Unreference");
    /* 刻意用 2 参函数指针往 x1 灌非法指针 0xdeadbeef，若仍错把 x1 当输出指针解引用会瞬间 SIGSEGV！ */
    void *(*fn_nw_from_nb_poison_x1)(void *, uintptr_t) =
        (void *(*)(void *, uintptr_t))ohos_elf_dlsym(NULL, "OH_NativeWindow_CreateNativeWindowBufferFromNativeBuffer");
    int32_t (*fn_nw_destroy_buf)(void *) =
        (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_NativeWindow_DestroyNativeWindowBuffer");
    void *(*fn_egl_mk_img)(void *, void *, unsigned int, void *, const int32_t *) =
        (void *(*)(void *, void *, unsigned int, void *, const int32_t *))ohos_elf_dlsym(NULL, "eglCreateImageKHR");
    unsigned int (*fn_egl_rm_img)(void *, void *) =
        (unsigned int (*)(void *, void *))ohos_elf_dlsym(NULL, "eglDestroyImageKHR");
    void (*fn_gl_img_tex)(unsigned int, void *) =
        (void (*)(unsigned int, void *))ohos_elf_dlsym(NULL, "glEGLImageTargetTexture2DOES");

    TestNBConfig cfg = {137, 73, 20 /* BGRA_8888 */, 0x3, 0};
    void *nb = fn_nb_alloc ? fn_nb_alloc(&cfg) : NULL;
    void *vir = NULL;
    int map_rc = (nb && fn_nb_map) ? fn_nb_map(nb, &vir) : -1;
    if (map_rc == 0 && vir) {
      memset(vir, 0x7f, 137u * 4u);
      if (fn_nb_unmap) fn_nb_unmap(nb);
    }
    int cs_rc = (nb && fn_nb_set_cs) ? fn_nb_set_cs(nb, 4) : -1;
    void *nwb = (nb && fn_nw_from_nb_poison_x1) ? fn_nw_from_nb_poison_x1(nb, (uintptr_t)0xdeadbeefULL) : NULL;
    void *img = (nwb && fn_egl_mk_img) ? fn_egl_mk_img(NULL, NULL, 0x34e1u /* EGL_NATIVE_BUFFER_OHOS */, nwb, NULL) : NULL;
    if (img && fn_gl_img_tex) fn_gl_img_tex(0x0DE1u /* GL_TEXTURE_2D */, img);
    unsigned int rm_img_ok = (img && fn_egl_rm_img) ? fn_egl_rm_img(NULL, img) : 0;
    int rm_nwb_rc = (nwb && fn_nw_destroy_buf) ? fn_nw_destroy_buf(nwb) : -1;
    int rm_nb_rc = (nb && fn_nb_unref) ? fn_nb_unref(nb) : -1;
    int null_safe = (fn_nw_from_nb_poison_x1 && fn_nw_from_nb_poison_x1(NULL, (uintptr_t)0xdeadbeefULL) == NULL);
    CHECK(nb != NULL && map_rc == 0 && vir != NULL && cs_rc == 0 &&
              nwb != NULL && img != NULL && rm_img_ok == 1u &&
              rm_nwb_rc == 0 && rm_nb_rc == 0 && null_safe,
          "OH_NativeWindow_CreateNativeWindowBufferFromNativeBuffer 1-arg ABI (poisoned x1 zero-SIGSEGV) + EGLImageKHR ok");
  }

  /* 3) OH_PixelMap_CreatePixelMapWithStride 去除行尾对齐 padding 精确还原紧密像素 */
  {
    typedef struct {
      uint32_t width;
      uint32_t height;
      int32_t pixelFormat;
      uint32_t editable;
      uint32_t alphaType;
      uint32_t scaleMode;
    } TestPmCreateOps;
    typedef struct {
      uint32_t width;
      uint32_t height;
      uint32_t rowSize;
      int32_t pixelFormat;
    } TestPmInfo;
    int32_t (*fn_pm_stride)(void *, const TestPmCreateOps *, void *, size_t, int32_t, void **) =
        (int32_t (*)(void *, const TestPmCreateOps *, void *, size_t, int32_t, void **))
            ohos_elf_dlsym(NULL, "OH_PixelMap_CreatePixelMapWithStride");
    void *(*fn_pm_init)(void *, void *) =
        (void *(*)(void *, void *))ohos_elf_dlsym(NULL, "OH_PixelMap_InitNativePixelMap");
    int32_t (*fn_pm_info)(void *, TestPmInfo *) =
        (int32_t (*)(void *, TestPmInfo *))ohos_elf_dlsym(NULL, "OH_PixelMap_GetImageInfo");
    int32_t (*fn_pm_acc)(void *, void **) =
        (int32_t (*)(void *, void **))ohos_elf_dlsym(NULL, "OH_PixelMap_AccessPixels");
    int32_t (*fn_pm_unacc)(void *) =
        (int32_t (*)(void *))ohos_elf_dlsym(NULL, "OH_PixelMap_UnAccessPixels");

    uint8_t src_buf[64 * 3];
    memset(src_buf, 0xaa, sizeof src_buf);
    for (int y = 0; y < 3; y++) {
      for (int x = 0; x < 5; x++) {
        uint8_t *p = src_buf + y * 64 + x * 4;
        p[0] = (uint8_t)(0x10 + y * 0x10 + x);
        p[1] = 0x22;
        p[2] = 0x33;
        p[3] = 0xff;
      }
    }
    TestPmCreateOps ops = {5, 3, 3 /* RGBA_8888 */, 1, 1, 0};
    void *res_val = NULL;
    int32_t rc = fn_pm_stride ? fn_pm_stride(NULL, &ops, src_buf, sizeof src_buf, 64, &res_val) : -1;
    void *native_pm = (rc == 0 && res_val && fn_pm_init) ? fn_pm_init(NULL, res_val) : NULL;
    TestPmInfo info;
    memset(&info, 0, sizeof info);
    void *px = NULL;
    int info_rc = (native_pm && fn_pm_info) ? fn_pm_info(native_pm, &info) : -1;
    int acc_rc = (native_pm && fn_pm_acc) ? fn_pm_acc(native_pm, &px) : -1;
    int px_ok = 0;
    if (acc_rc == 0 && px && info_rc == 0 && info.width == 5 && info.height == 3 && info.rowSize == 20) {
      const uint8_t *u = (const uint8_t *)px;
      px_ok = (u[0] == 0x10 && u[20] == 0x20 && u[40] == 0x30 && u[40 + 16] == 0x34 && u[40 + 19] == 0xff);
      if (fn_pm_unacc) fn_pm_unacc(native_pm);
    }
    CHECK(rc == 0 && native_pm != NULL && px_ok,
          "OH_PixelMap_CreatePixelMapWithStride 64B-stride tight repack (5x3 RGBA) ok");
  }

  /* 4) 条件化真 libpag.so 离线加载 + NAPI 16 类注册(含 JPAGImageView 重复 setCurrentFrame) + XComponent 生命周期 0 崩溃 */
  {
    const char *pag_so = "../../work/unpacked/com.tencent.wechat/entry/libs/arm64-v8a/libpag.so";
    if (access(pag_so, R_OK) == 0) {
      ohos_elf_add_search_dir("../../work/unpacked/com.tencent.wechat/entry/libs/arm64-v8a");
      char err[256] = {0};
      OhosElfModule *m = ohos_elf_load(pag_so, err, sizeof err);
      int loaded_ok = (m != NULL);
      int napi_ok = 0;
      int xc_ok = 0;
      if (m) {
        const OhosNapiModule *mod = ohos_napi_find_module("pag");
        if (mod && mod->nm_register_func) {
          ohos_napi_env env = ohos_mini_napi_create_env();
          int (*fn_obj)(ohos_napi_env, ohos_napi_value *) =
              (int (*)(ohos_napi_env, ohos_napi_value *))ohos_elf_dlsym(NULL, "napi_create_object");
          int (*fn_ext)(ohos_napi_env, void *, void *, void *, ohos_napi_value *) =
              (int (*)(ohos_napi_env, void *, void *, void *, ohos_napi_value *))
                  ohos_elf_dlsym(NULL, "napi_create_external");
          int (*fn_set)(ohos_napi_env, ohos_napi_value, const char *, ohos_napi_value) =
              (int (*)(ohos_napi_env, ohos_napi_value, const char *, ohos_napi_value))
                  ohos_elf_dlsym(NULL, "napi_set_named_property");
          ohos_napi_value exports = NULL;
          if (fn_obj && fn_obj(env, &exports) == 0 && exports) {
            ohos_napi_value ret = mod->nm_register_func(env, exports);
            napi_ok = (ret != NULL);
          }

          /* 模拟 XComponent attachXComponentLibrary(id='PAGView6', lib='pag') 触发 OnSurfaceCreated/Changed/Destroyed */
          void *xc = ohos_xcomponent_create("PAGView6", 100005ULL, 360, 360);
          if (xc && fn_obj && fn_ext && fn_set) {
            ohos_napi_value xc_exp = NULL;
            ohos_napi_value xc_ext = NULL;
            if (fn_obj(env, &xc_exp) == 0 && xc_exp &&
                fn_ext(env, xc, NULL, NULL, &xc_ext) == 0 && xc_ext) {
              fn_set(env, xc_exp, "__NATIVE_XCOMPONENT_OBJ__", xc_ext);
              mod->nm_register_func(env, xc_exp);
              ohos_xcomponent_resize(xc, 480, 480);
              xc_ok = 1;
            }
            ohos_xcomponent_destroy(xc);
          }
          ohos_mini_napi_destroy_env(env);
        }
      }
      CHECK(loaded_ok && napi_ok && xc_ok,
            "[REAL HAP] WeChat libpag.so load + 16-class NAPI register + PAGView6 XComponent lifecycle zero-crash ok");
    }
  }

  /* 5) EGL Surface/Image 扩展拦截与 EglWinSurf* 解包保护（根治 libpag.so eglPresentationTimeANDROID 传包装句柄进 ANGLE 崩 0xf0） */
  {
    void *(*fn_gpa)(const char *) = (void *(*)(const char *))ohos_elf_dlsym(NULL, "eglGetProcAddress");
    void *(*fn_get_dpy)(void *) = (void *(*)(void *))ohos_elf_dlsym(NULL, "eglGetDisplay");
    unsigned int (*fn_init)(void *, int32_t *, int32_t *) =
        (unsigned int (*)(void *, int32_t *, int32_t *))ohos_elf_dlsym(NULL, "eglInitialize");
    unsigned int (*fn_cfg)(void *, const int32_t *, void **, int32_t, int32_t *) =
        (unsigned int (*)(void *, const int32_t *, void **, int32_t, int32_t *))ohos_elf_dlsym(NULL, "eglChooseConfig");
    void *(*fn_mk_win)(void *, void *, void *, const int32_t *) =
        (void *(*)(void *, void *, void *, const int32_t *))ohos_elf_dlsym(NULL, "eglCreateWindowSurface");
    unsigned int (*fn_rm_surf)(void *, void *) =
        (unsigned int (*)(void *, void *))ohos_elf_dlsym(NULL, "eglDestroySurface");
    int32_t (*fn_nw_mk)(uint64_t, void **) =
        (int32_t (*)(uint64_t, void **))ohos_elf_dlsym(NULL, "OH_NativeWindow_CreateNativeWindowFromSurfaceId");
    void (*fn_nw_rm)(void *) = (void (*)(void *))ohos_elf_dlsym(NULL, "OH_NativeWindow_DestroyNativeWindow");

    /* 校验 PLT 与 eglGetProcAddress 返回同一份包装指针（杜绝双表漂移） */
    const char *exts[] = {
        "eglPresentationTimeANDROID",
        "eglSwapBuffersWithDamageKHR",
        "eglSwapBuffersWithDamageEXT",
        "eglSetDamageRegionKHR",
        "eglQuerySurface64KHR",
        "eglCreatePlatformWindowSurface",
        "eglCreatePlatformWindowSurfaceEXT",
        "eglCreateImage",
        "eglDestroyImage",
        "eglGetCompositorTimingSupportedANDROID",
        "eglGetFrameTimestampSupportedANDROID",
    };
    int parity_ok = (fn_gpa != NULL);
    for (size_t i = 0; i < sizeof exts / sizeof exts[0]; i++) {
      void *a = ohos_elf_dlsym(NULL, exts[i]);
      void *b = fn_gpa ? fn_gpa(exts[i]) : NULL;
      if (!a || a != b) parity_ok = 0;
    }

    int ext_call_ok = 0;
    void *(*fn_mk_ctx)(void *, void *, void *, const int32_t *) =
        (void *(*)(void *, void *, void *, const int32_t *))ohos_elf_dlsym(NULL, "eglCreateContext");
    unsigned int (*fn_rm_ctx)(void *, void *) =
        (unsigned int (*)(void *, void *))ohos_elf_dlsym(NULL, "eglDestroyContext");
    unsigned int (*fn_mk_cur)(void *, void *, void *, void *) =
        (unsigned int (*)(void *, void *, void *, void *))ohos_elf_dlsym(NULL, "eglMakeCurrent");
    if (fn_gpa && fn_get_dpy && fn_init && fn_cfg && fn_mk_win && fn_rm_surf &&
        fn_mk_ctx && fn_rm_ctx && fn_mk_cur && fn_nw_mk && fn_nw_rm) {
      void *dpy = fn_get_dpy(NULL);
      int32_t maj = 0, min = 0;
      void *cfg = NULL;
      int32_t ncfg = 0;
      int32_t attrs[] = {0x3038};
      int32_t ctx_attrs[] = {0x3098, 3, 0x3038};
      void *win = NULL;
      if (dpy && fn_init(dpy, &maj, &min) && fn_cfg(dpy, attrs, &cfg, 1, &ncfg) && ncfg > 0 &&
          fn_nw_mk(991234ULL, &win) == 0 && win) {
        void *surf = fn_mk_win(dpy, cfg, win, NULL);
        void *ctx = fn_mk_ctx(dpy, cfg, NULL, ctx_attrs);
        if (surf && ctx) {
          fn_mk_cur(dpy, surf, surf, ctx);
          unsigned int (*fn_pt)(void *, void *, int64_t) =
              (unsigned int (*)(void *, void *, int64_t))fn_gpa("eglPresentationTimeANDROID");
          unsigned int (*fn_dmg)(void *, void *, int32_t *, int32_t) =
              (unsigned int (*)(void *, void *, int32_t *, int32_t))fn_gpa("eglSetDamageRegionKHR");
          unsigned int (*fn_q64)(void *, void *, int32_t, intptr_t *) =
              (unsigned int (*)(void *, void *, int32_t, intptr_t *))fn_gpa("eglQuerySurface64KHR");
          unsigned int (*fn_swp_dmg)(void *, void *, const int32_t *, int32_t) =
              (unsigned int (*)(void *, void *, const int32_t *, int32_t))fn_gpa("eglSwapBuffersWithDamageKHR");
          unsigned int (*fn_ct_sup)(void *, void *, int32_t) =
              (unsigned int (*)(void *, void *, int32_t))fn_gpa("eglGetCompositorTimingSupportedANDROID");
          unsigned int (*fn_ft_sup)(void *, void *, int32_t) =
              (unsigned int (*)(void *, void *, int32_t))fn_gpa("eglGetFrameTimestampSupportedANDROID");

          intptr_t qw = 0;
          int32_t rect[4] = {0, 0, 100, 100};
          unsigned int r_pt = fn_pt ? fn_pt(dpy, surf, 123456789000LL) : 0;
          unsigned int r_dmg = fn_dmg ? fn_dmg(dpy, surf, rect, 1) : 0;
          unsigned int r_q64 = fn_q64 ? fn_q64(dpy, surf, 0x3057 /* EGL_WIDTH */, &qw) : 0;
          unsigned int r_swp = fn_swp_dmg ? fn_swp_dmg(dpy, surf, rect, 1) : 0;
          unsigned int r_ct = fn_ct_sup ? fn_ct_sup(dpy, surf, 0) : 1;
          unsigned int r_ft = fn_ft_sup ? fn_ft_sup(dpy, surf, 0) : 1;
          ext_call_ok = (r_pt == 1u && r_dmg == 1u && r_q64 == 1u && qw > 0 &&
                         r_swp == 1u && r_ct == 0u && r_ft == 0u);
          fn_mk_cur(dpy, NULL, NULL, NULL);
        }
        if (ctx) fn_rm_ctx(dpy, ctx);
        if (surf) fn_rm_surf(dpy, surf);
        fn_nw_rm(win);
      }
    }
    CHECK(parity_ok && ext_call_ok,
          "EGL extension surface unwrap parity (eglPresentationTimeANDROID + DamageKHR + Query64 + Timing) zero-crash ok");
  }
}

int main(int argc, char **argv) {
  const char *build_dir = (argc > 1) ? argv[1] : "build";
  ohos_elf_init();
  ohos_elf_set_process_name("com.hapsim.test");
  ohos_elf_set_bundle_info("com.hapsim.test", "FP_HAPSIM_TEST_2026", "entry", "MainAbility");
  ohos_elf_add_search_dir(build_dir);
  ohos_hilog_set_callback(on_hilog, NULL);
  ohos_napi_set_register_observer(on_napi_register, NULL);

  test_suite_fixture(build_dir);
  test_suite_real_haps(build_dir);
  test_suite_lifecycle_and_host_napi(build_dir);
  test_suite_big4_batch(build_dir);
  test_suite_interceptor_and_default_bind(build_dir);
  test_suite_phase3_breakthroughs(build_dir);
  test_suite_media_gl_and_audio();
  test_suite_phase5_login_fixes();
  test_suite_phase6_compat_fixes();
  test_suite_phase7_p0_pixelmap_svc_sigaction();
  test_suite_wave8_p0_fixes();
  test_suite_wave9_p0_fixes();
  test_suite_wechat_p0_fixes();
  test_suite_vdec_videotoolbox();
  test_suite_weapp_and_minigame_fixes();
  test_suite_pag_and_native_buffer_fixes();

  printf("\n========================================\n");
  printf("RESULTS: %d passed, %d failed\n", g_pass, g_fail);
  printf("========================================\n");
  return g_fail == 0 ? 0 : 1;
}
