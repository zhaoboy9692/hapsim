#!/usr/bin/env bash
# Read-only inspector & extractor for HarmonyOS L1-Core ARM64 runtime (37 libs, 22.90 MB)
# from a local ext4 system.img (e.g. /path/to/ohos/system.img).
#
# SAFETY: Strictly READ-ONLY on system.img (`debugfs` without -w). NEVER modifies reharmony!
#
# Usage:
#   bash linux/extract-ohos-runtime.sh --manifest [out.json]
#   bash linux/extract-ohos-runtime.sh --extract <out_dir> [--minimal-with-shim]
#   bash linux/extract-ohos-runtime.sh --pack <out.tar.gz> [--minimal-with-shim]
#   Optional: --img /path/to/system.img
set -euo pipefail

DEFAULT_IMG="/path/to/ohos/system.img"
IMG="${HAPSIM_OHOS_SYSTEM_IMG:-${DEFAULT_IMG}}"
MODE="manifest"
OUT_TARGET=""
MINIMAL_SHIM=0

while [ $# -gt 0 ]; do
  case "$1" in
    --img)                IMG="$2"; shift 2 ;;
    --manifest)           MODE="manifest"; if [ $# -gt 1 ] && [[ "$2" != --* ]]; then OUT_TARGET="$2"; shift 2; else shift; fi ;;
    --extract)            MODE="extract"; OUT_TARGET="$2"; shift 2 ;;
    --pack)               MODE="pack"; OUT_TARGET="$2"; shift 2 ;;
    --minimal-with-shim)  MINIMAL_SHIM=1; shift ;;
    -h|--help)
      sed -n '2,12p' "$0"
      exit 0 ;;
    *)
      echo "Unknown option: $1" >&2; exit 2 ;;
  esac
done

DEBUGFS=""
for cand in debugfs /opt/homebrew/opt/e2fsprogs/sbin/debugfs /usr/local/opt/e2fsprogs/sbin/debugfs /sbin/debugfs /usr/sbin/debugfs; do
  if command -v "${cand}" >/dev/null 2>&1 || [ -x "${cand}" ]; then
    DEBUGFS="${cand}"
    break
  fi
done

if [ -z "${DEBUGFS}" ]; then
  echo "error: e2fsprogs debugfs not found (macOS: brew install e2fsprogs; Linux: apt install e2fsprogs)" >&2
  exit 1
fi

if [ ! -f "${IMG}" ]; then
  echo "error: system.img not found at ${IMG}" >&2
  exit 1
fi

python3 - "${DEBUGFS}" "${IMG}" "${MODE}" "${OUT_TARGET}" "${MINIMAL_SHIM}" <<'PY'
import hashlib, json, os, re, subprocess, sys, tarfile, tempfile

debugfs, img, mode, out_target, minimal_shim = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4], int(sys.argv[5])

# Canonical API 20 L1-Core 37-library closure (libark_jsruntime.so + libace_napi.z.so)
# Format: (soname, preferred_image_paths, category)
L1_CORE_LIBS = [
    # Core ArkJS + NAPI engine (4)
    ("libark_jsruntime.so",         ["/system/lib64/platformsdk/libark_jsruntime.so"],         "core_engine"),
    ("libace_napi.z.so",            ["/system/lib64/platformsdk/libace_napi.z.so"],            "core_engine"),
    ("libace_container_scope.z.so", ["/system/lib64/platformsdk/libace_container_scope.z.so"], "core_engine"),
    ("libeventhandler.z.so",        ["/system/lib64/chipset-sdk-sp/libeventhandler.z.so",
                                     "/system/lib64/platformsdk/libeventhandler.z.so"],        "core_engine"),
    # Base C/C++/ICU/Runtime libs (14)
    ("libc.so",                     ["/system/lib/ld-musl-aarch64.so.1"],                      "icu_base"),
    ("libc++.so",                   ["/system/lib64/chipset-sdk-sp/libc++.so",
                                     "/system/lib64/libc++_shared.so"],                        "icu_base"),
    ("libhmicui18n.z.so",           ["/system/lib64/platformsdk/libhmicui18n.z.so"],           "icu_base"),
    ("libhmicuuc.z.so",             ["/system/lib64/platformsdk/libhmicuuc.z.so"],             "icu_base"),
    ("libuv.so",                    ["/system/lib64/platformsdk/libuv.so"],                    "icu_base"),
    ("libsec_shared.z.so",          ["/system/lib64/chipset-sdk-sp/libsec_shared.z.so"],       "icu_base"),
    ("libshared_libz.z.so",         ["/system/lib64/chipset-sdk-sp/libshared_libz.z.so"],      "icu_base"),
    ("libcjson.z.so",               ["/system/lib64/chipset-sdk-sp/libcjson.z.so"],            "icu_base"),
    ("liblzma.z.so",                ["/system/lib64/chipset-sdk-sp/liblzma.z.so"],             "icu_base"),
    ("libpcre2.z.so",               ["/system/lib64/chipset-sdk/libpcre2.z.so"],               "icu_base"),
    ("libclang_rt.ubsan_minimal.so",["/system/lib64/chipset-sdk/libclang_rt.ubsan_minimal.so"],"icu_base"),
    ("libutils.z.so",               ["/system/lib64/chipset-sdk-sp/libutils.z.so"],            "icu_base"),
    ("libunwinder.z.so",            ["/system/lib64/chipset-sdk-sp/libunwinder.z.so"],         "icu_base"),
    ("libbacktrace_local.so",       ["/system/lib64/chipset-sdk-sp/libbacktrace_local.so"],    "icu_base"),
    # System DFX/IPC/Param/CodeSign libs replaceable by libhapsim_ohos_l1_shim.so (19)
    ("libbegetutil.z.so",           ["/system/lib64/chipset-sdk-sp/libbegetutil.z.so"],        "replaceable_by_shim"),
    ("libhilog.so",                 ["/system/lib64/chipset-sdk-sp/libhilog.so"],              "replaceable_by_shim"),
    ("libhilog_encode.so",          ["/system/lib64/chipset-sdk-sp/libhilog_encode.so"],       "replaceable_by_shim"),
    ("libhisysevent.z.so",          ["/system/lib64/chipset-sdk-sp/libhisysevent.z.so"],       "replaceable_by_shim"),
    ("libhitrace_meter.so",         ["/system/lib64/chipset-sdk-sp/libhitrace_meter.so"],      "replaceable_by_shim"),
    ("libhitracechain.so",          ["/system/lib64/chipset-sdk-sp/libhitracechain.so"],       "replaceable_by_shim"),
    ("libjit_code_sign.z.so",       ["/system/lib64/libjit_code_sign.z.so"],                   "replaceable_by_shim"),
    ("libucollection_client.z.so",  ["/system/lib64/chipset-sdk-sp/libucollection_client.z.so"],"replaceable_by_shim"),
    ("libipc_single.z.so",          ["/system/lib64/chipset-sdk-sp/libipc_single.z.so"],       "replaceable_by_shim"),
    ("libipc_common.z.so",          ["/system/lib64/chipset-sdk-sp/libipc_common.z.so"],       "replaceable_by_shim"),
    ("libsamgr_proxy.z.so",         ["/system/lib64/chipset-sdk-sp/libsamgr_proxy.z.so"],      "replaceable_by_shim"),
    ("libselinux.z.so",             ["/system/lib64/chipset-sdk/libselinux.z.so"],             "replaceable_by_shim"),
    ("libqos.z.so",                 ["/system/lib64/libqos.z.so"],                             "replaceable_by_shim"),
    ("libressched_client.z.so",     ["/system/lib64/chipset-sdk-sp/libressched_client.z.so"],  "replaceable_by_shim"),
    ("libffrt.so",                  ["/system/lib64/ndk/libffrt.so"],                          "replaceable_by_shim"),
    ("libfaultloggerd.z.so",        ["/system/lib64/chipset-sdk-sp/libfaultloggerd.z.so"],     "replaceable_by_shim"),
    ("libdfx_procinfo.z.so",        ["/system/lib64/chipset-sdk-sp/libdfx_procinfo.z.so"],     "replaceable_by_shim"),
    ("libdfx_signalhandler.z.so",   ["/system/lib64/chipset-sdk/libdfx_signalhandler.z.so"],   "replaceable_by_shim"),
    ("libconfigpolicy_util.z.so",   ["/system/lib64/chipset-sdk-sp/libconfigpolicy_util.z.so"],"replaceable_by_shim"),
]

# Batch stat all candidate paths in one read-only debugfs invocation
all_cands = []
for _, paths, _ in L1_CORE_LIBS:
    all_cands.extend(paths)
cmd = "\n".join(f"stat {p}" for p in all_cands) + "\n"
proc = subprocess.run([debugfs, "-f", "/dev/stdin", img], input=cmd, capture_output=True, text=True)

# Parse per-command outputs by splitting on "debugfs:" prompt or "Inode:" blocks
# Safer: run batched ls -l on the 6 unique parent directories (ultra-fast <0.15s)
parent_dirs = sorted(set(os.path.dirname(p) for p in all_cands))
dir_map = {}
for d in parent_dirs:
    r = subprocess.run([debugfs, "-R", f"ls -l {d}", img], capture_output=True, text=True)
    for ln in r.stdout.splitlines():
        parts = ln.split()
        if len(parts) >= 8 and parts[-1] not in (".", ".."):
            dir_map[f"{d}/{parts[-1]}"] = {
                "mode": parts[1],
                "size": int(parts[5]) if parts[5].isdigit() else 0,
            }

resolved = []
missing = []
for soname, paths, cat in L1_CORE_LIBS:
    if minimal_shim and cat == "replaceable_by_shim":
        continue
    hit = None
    for p in paths:
        if p in dir_map and dir_map[p]["mode"].startswith("100"):
            hit = (p, dir_map[p]["size"])
            break
    if hit:
        resolved.append({
            "soname": soname,
            "image_path": hit[0],
            "size_bytes": hit[1],
            "category": cat,
        })
    else:
        missing.append({"soname": soname, "candidates": paths, "category": cat})

manifest = {
    "schema": "hapsim-ohos-l1-core-v1",
    "source_image": os.path.abspath(img),
    "minimal_with_shim": bool(minimal_shim),
    "total_libs": len(resolved),
    "missing_count": len(missing),
    "total_bytes": sum(x["size_bytes"] for x in resolved),
    "total_mb": round(sum(x["size_bytes"] for x in resolved) / (1024 * 1024), 2),
    "libraries": resolved,
    "missing": missing,
}

if mode == "manifest":
    out_json = json.dumps(manifest, indent=2)
    if out_target:
        os.makedirs(os.path.dirname(os.path.abspath(out_target)), exist_ok=True)
        with open(out_target, "w") as f:
            f.write(out_json + "\n")
        print(f"[PASS] Wrote L1-Core manifest ({manifest['total_libs']} libs, {manifest['total_mb']} MB, missing={manifest['missing_count']}) -> {out_target}")
    else:
        print(out_json)
    sys.exit(0 if manifest["missing_count"] == 0 else 1)

def do_extract(dst_dir):
    os.makedirs(dst_dir, exist_ok=True)
    cmds = []
    for item in resolved:
        out_f = os.path.join(dst_dir, item["soname"])
        cmds.append(f"dump {item['image_path']} {out_f}")
    subprocess.run([debugfs, "-f", "/dev/stdin", img], input="\n".join(cmds) + "\n", capture_output=True, text=True, check=True)
    # Also create ld-musl-aarch64.so.1 alias if libc.so extracted
    libc_f = os.path.join(dst_dir, "libc.so")
    musl_link = os.path.join(dst_dir, "ld-musl-aarch64.so.1")
    if os.path.isfile(libc_f) and not os.path.exists(musl_link):
        os.symlink("libc.so", musl_link)
    for item in resolved:
        fp = os.path.join(dst_dir, item["soname"])
        assert os.path.isfile(fp) and os.path.getsize(fp) == item["size_bytes"], f"Extraction mismatch: {fp}"
        h = hashlib.sha256()
        with open(fp, "rb") as f:
            for chunk in iter(lambda: f.read(65536), b""):
                h.update(chunk)
        item["sha256"] = h.hexdigest()
    with open(os.path.join(dst_dir, "l1-core-manifest.json"), "w") as f:
        json.dump(manifest, f, indent=2)
    return manifest

if mode == "extract":
    if not out_target:
        print("error: --extract requires <out_dir>", file=sys.stderr)
        sys.exit(2)
    do_extract(out_target)
    print(f"[PASS] Extracted {manifest['total_libs']} L1-Core libs ({manifest['total_mb']} MB) -> {out_target}")
elif mode == "pack":
    if not out_target:
        print("error: --pack requires <out.tar.gz>", file=sys.stderr)
        sys.exit(2)
    with tempfile.TemporaryDirectory(prefix="hapsim-l1-pack-") as td:
        do_extract(td)
        os.makedirs(os.path.dirname(os.path.abspath(out_target)), exist_ok=True)
        with tarfile.open(out_target, "w:gz") as tf:
            for fn in sorted(os.listdir(td)):
                tf.add(os.path.join(td, fn), arcname=f"l1-core/{fn}")
    print(f"[PASS] Packed {manifest['total_libs']} L1-Core libs -> {out_target} ({os.path.getsize(out_target)/(1024*1024):.2f} MB gz)")
PY
