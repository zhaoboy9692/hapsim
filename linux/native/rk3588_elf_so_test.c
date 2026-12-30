/*
 * rk3588_elf_so_test.c — Native Linux ARM64 (4KB page) real commercial OHOS .so
 * loader verification program.
 *
 * Links against native/elf/build/libhapsim_elf.so on a real Linux ARM64 machine
 * (e.g. RK3588 Ubuntu 22.04) and executes unmodified production HarmonyOS ARM64
 * libraries (JD libc++_shared.so, librecord.so, libh3aoi.so; Xiaohongshu
 * libwaanalytics.so; Meituan libjson.so; plus optional batch directory scan for
 * HarmonyOS ARM64 .so files).
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "../../native/elf/ohos_elf.h"

#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, fmt, ...) do { \
    if (cond) { g_pass++; printf("  [PASS] " fmt "\n", ##__VA_ARGS__); } \
    else { g_fail++; fprintf(stderr, "  [FAIL] " fmt "\n", ##__VA_ARGS__); } \
} while (0)

static int file_exists(const char *p) {
    struct stat st;
    return p && stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

static int test_add_module(const char *label, const char *so_path, const char *modname, double a, double b) {
    char err[256] = {0};
    OhosElfModule *m = ohos_elf_load(so_path, err, sizeof(err));
    CHECK(m != NULL, "%s load (%s): err='%s'", label, so_path, err);
    if (!m) return -1;

    OhosElfModuleInfo info;
    memset(&info, 0, sizeof(info));
    ohos_elf_module_info(m, &info);
    CHECK(info.missing_import_count == 0, "%s 0 missing imports (moved=%d, raw_svc=%d)",
          label, info.moved_shared_data, info.raw_svc_count);

    const OhosNapiModule *nm = ohos_napi_find_module(modname);
    CHECK(nm != NULL, "%s registered NAPI module '%s'", label, modname);
    if (!nm) return -1;

    ohos_napi_env env = ohos_mini_napi_create_env();
    ohos_napi_value exports = ohos_mini_napi_init_module(env, nm);
    ohos_napi_value fn = ohos_mini_napi_object_get(exports, "add");
    CHECK(fn != NULL, "%s exports.add found", label);
    if (fn) {
        ohos_napi_value args[2] = {
            ohos_mini_napi_new_double(env, a),
            ohos_mini_napi_new_double(env, b),
        };
        ohos_napi_value res = NULL;
        int rc = ohos_mini_napi_call(env, fn, exports, 2, args, &res);
        double out = 0.0;
        if (rc == 0 && res) ohos_mini_napi_get_double(res, &out);
        CHECK(rc == 0 && fabs(out - (a + b)) < 1e-6, "%s add(%.2f, %.2f) == %.2f (got %.2f)",
              label, a, b, a + b, out);
    }
    ohos_mini_napi_destroy_env(env);
    return 0;
}

static void test_h3aoi(const char *so_path) {
    char err[256] = {0};
    OhosElfModule *m = ohos_elf_load(so_path, err, sizeof(err));
    CHECK(m != NULL, "JD libh3aoi.so load: err='%s'", err);
    if (!m) return;

    OhosElfModuleInfo info;
    memset(&info, 0, sizeof(info));
    ohos_elf_module_info(m, &info);
    CHECK(info.missing_import_count == 0, "JD libh3aoi.so 0 missing imports (moved=%d, page=%ld)",
          info.moved_shared_data, sysconf(_SC_PAGESIZE));

    const OhosNapiModule *nm = ohos_napi_find_module("h3aoi");
    CHECK(nm != NULL, "JD libh3aoi.so registered NAPI module 'h3aoi'");
    if (!nm) return;

    ohos_napi_env env = ohos_mini_napi_create_env();
    ohos_napi_value exports = ohos_mini_napi_init_module(env, nm);
    ohos_napi_value fn = ohos_mini_napi_object_get(exports, "latLngToCell");
    CHECK(fn != NULL, "JD libh3aoi.so exports.latLngToCell found");
    if (fn) {
        /* Beijing (39.9042, 116.4074, res=7) -> 608859666989973503 (0x8731aa428ffffff) */
        ohos_napi_value args_bj[3] = {
            ohos_mini_napi_new_double(env, 39.9042),
            ohos_mini_napi_new_double(env, 116.4074),
            ohos_mini_napi_new_int32(env, 7),
        };
        ohos_napi_value r_bj = NULL;
        int rc = ohos_mini_napi_call(env, fn, exports, 3, args_bj, &r_bj);
        const char *s_bj = (rc == 0 && r_bj) ? ohos_mini_napi_get_string(r_bj) : NULL;
        CHECK(s_bj && strcmp(s_bj, "608859666989973503") == 0,
              "JD libh3aoi.so Beijing res-7 == 608859666989973503 (got '%s')", s_bj ? s_bj : "<null>");

        /* Shanghai (31.2304, 121.4737, res=8) -> 613344512443416575 (0x88309959d1fffff) */
        ohos_napi_value args_sh[3] = {
            ohos_mini_napi_new_double(env, 31.2304),
            ohos_mini_napi_new_double(env, 121.4737),
            ohos_mini_napi_new_int32(env, 8),
        };
        ohos_napi_value r_sh = NULL;
        rc = ohos_mini_napi_call(env, fn, exports, 3, args_sh, &r_sh);
        const char *s_sh = (rc == 0 && r_sh) ? ohos_mini_napi_get_string(r_sh) : NULL;
        CHECK(s_sh && strcmp(s_sh, "613344512443416575") == 0,
              "JD libh3aoi.so Shanghai res-8 == 613344512443416575 (got '%s')", s_sh ? s_sh : "<null>");
    }
    ohos_mini_napi_destroy_env(env);
}

static void batch_load_dir(const char *label, const char *dir_path) {
    ohos_elf_add_search_dir(dir_path);
    DIR *d = opendir(dir_path);
    if (!d) return;
    int total = 0, loaded = 0, zero_miss = 0, moved_cnt = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        size_t n = strlen(de->d_name);
        if (n <= 3 || strcmp(de->d_name + n - 3, ".so") != 0) continue;
        char full[512];
        snprintf(full, sizeof(full), "%s/%s", dir_path, de->d_name);
        total++;
        char err[256] = {0};
        OhosElfModule *m = ohos_elf_load(full, err, sizeof(err));
        if (m) {
            loaded++;
            OhosElfModuleInfo info;
            memset(&info, 0, sizeof(info));
            ohos_elf_module_info(m, &info);
            if (info.missing_import_count == 0) zero_miss++;
            if (info.moved_shared_data) moved_cnt++;
        } else {
            fprintf(stderr, "    [batch-fail] %s: %s\n", de->d_name, err);
        }
    }
    closedir(d);
    CHECK(total > 0 && loaded == total,
          "%s batch load: %d/%d loaded (zero_missing=%d, moved_pages=%d on %ldB Linux page)",
          label, loaded, total, zero_miss, moved_cnt, sysconf(_SC_PAGESIZE));
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <samples_dir> [batch_so_dir]\n", argv[0]);
        return 2;
    }
    const char *dir = argv[1];
    printf("=== RK3588 / Linux ARM64 Native OHOS ELF Loader Real-App Test ===\n");
    printf("Host page_size=%ld bytes\n", sysconf(_SC_PAGESIZE));

    ohos_elf_init();
    ohos_elf_add_search_dir(dir);
    ohos_elf_set_process_name("com.hapsim.linux.rk3588");

    char p[512];
    snprintf(p, sizeof(p), "%s/libc++_shared.so", dir);
    if (file_exists(p)) {
        char err[256] = {0};
        OhosElfModule *cxx = ohos_elf_load(p, err, sizeof(err));
        CHECK(cxx != NULL, "JD libc++_shared.so load: err='%s'", err);
        if (cxx) {
            OhosElfModuleInfo info;
            memset(&info, 0, sizeof(info));
            ohos_elf_module_info(cxx, &info);
            CHECK(info.missing_import_count == 0 && info.moved_shared_data == 0,
                  "JD libc++_shared.so 0 missing + zero-copy 4KB mmap (moved=%d)", info.moved_shared_data);
        }
    }

    snprintf(p, sizeof(p), "%s/librecord.so", dir);
    if (file_exists(p)) test_add_module("JD librecord.so", p, "record", 123.0, 456.0);

    snprintf(p, sizeof(p), "%s/libwaanalytics.so", dir);
    if (file_exists(p)) test_add_module("XHS libwaanalytics.so", p, "waanalytics", 9876.5, 1234.25);

    snprintf(p, sizeof(p), "%s/libjson.so", dir);
    if (file_exists(p)) test_add_module("Meituan libjson.so", p, "json", 123.0, 456.0);

    snprintf(p, sizeof(p), "%s/libh3aoi.so", dir);
    if (file_exists(p)) test_h3aoi(p);

    if (argc >= 3 && argv[2][0]) {
        batch_load_dir("PDD full-HAP .so", argv[2]);
    }

    printf("=== Linux ARM64 Real-App ELF Summary: %d passed, %d failed ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
