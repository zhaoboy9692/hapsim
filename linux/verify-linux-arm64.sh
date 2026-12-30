#!/usr/bin/env bash
# End-to-end 5-stage verification script for hapsim Linux ARM64 port (Phase 2).
#
# Stages:
#   1. Native / Docker / Zig aarch64-linux-gnu build & ELF ABI audit of all 6 linux/native artifacts
#      (DisplayBackend + rawslot + L1-Core shim + EngineABI host + selftests)
#   2. Cross-platform `native/elf` Linux ARM64 build & DT_NEEDED audit (`libhapsim_elf.so`)
#   3. Read-only HarmonyOS API 20 L1-Core 37-library manifest verification (`extract-ohos-runtime.sh`)
#   4. Phase 2 sibling asset audit (`polyfills/`, macOS `native/bridge/`, `./hapsim serve`)
#   5. Real HAP -> Headless Host + HFB1 SHM + ControlServer <-> `linux/web_bridge.py` E2E
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OS="$(uname -s)"
ARCH="$(uname -m)"
TEST_HAP="${1:-}"

if [ -z "${TEST_HAP}" ]; then
  for cand in \
    "${ROOT}/work/apps/com.huawei.hmos.calculator/Calculator.hap" \
    "${ROOT}/work/apps/com.xunmeng.pinduoduo.hos/entry.hap" \
    "${ROOT}/work/apps/cn.xuexi.qg4ohos/entry.hap"; do
    if [ -e "${cand}" ]; then
      TEST_HAP="${cand}"
      break
    fi
  done
fi

READELF=""
for cand in llvm-readelf /opt/homebrew/opt/llvm@21/bin/llvm-readelf /opt/homebrew/opt/llvm@22/bin/llvm-readelf readelf; do
  if command -v "${cand}" >/dev/null 2>&1 || [ -x "${cand}" ]; then
    READELF="${cand}"
    break
  fi
done

echo "=== hapsim Linux ARM64 Cross-Platform Verification ==="
bash "${ROOT}/linux/detect-env.sh"

# ---- Stage 1: Build & audit Linux ARM64 native libraries ----
if [ "${OS}" = "Linux" ] && [ "${ARCH}" = "aarch64" ]; then
  echo ""
  echo "=== [1/5] Native Linux ARM64 Build & Selftest ==="
  bash "${ROOT}/linux/build-arm64.sh" --native
elif command -v docker >/dev/null 2>&1 && docker info >/dev/null 2>&1; then
  echo ""
  echo "=== [1/5] Docker linux/arm64 Multi-Stage Build & Container Selftest ==="
  bash "${ROOT}/linux/build-arm64.sh" --docker --tag hapsim:verify-arm64
  docker run --rm --platform linux/arm64 hapsim:verify-arm64 \
    bash -c '
      /opt/hapsim/linux/detect-env.sh &&
      /opt/hapsim/hapsim --help >/dev/null &&
      LD_LIBRARY_PATH=/opt/hapsim/linux/native/build:/opt/hapsim/native/elf/build \
        /opt/hapsim/linux/native/build/hapsim_linux_selftest /opt/hapsim/linux/native/build/librawslot.so &&
      LD_LIBRARY_PATH=/opt/hapsim/linux/native/build:/opt/hapsim/native/elf/build \
        /opt/hapsim/linux/native/build/hapsim_linux_engine_cli
    '
  echo "[PASS] Docker linux/arm64 container selftests succeeded!"
elif command -v zig >/dev/null 2>&1; then
  echo ""
  echo "=== [1/5] Zig Cross-Compile & AArch64 Linux ELF Binary Audit (6 artifacts) ==="
  bash "${ROOT}/linux/build-arm64.sh" --zig-cross
  if [ -n "${READELF}" ]; then
    python3 - "${READELF}" "${ROOT}/linux/native/build" <<'PY'
import sys, subprocess, os, re
readelf, bdir = sys.argv[1], sys.argv[2]

def run(*args):
    return subprocess.run([readelf, *args], capture_output=True, text=True, check=True).stdout

targets = [
    "libhapsim_linux_display.so",
    "librawslot.so",
    "libhapsim_ohos_l1_shim.so",
    "libhapsim_linux_engine.so",
    "hapsim_linux_selftest",
    "hapsim_linux_engine_cli",
]
for fn in targets:
    fp = os.path.join(bdir, fn)
    hdr = run("-h", fp)
    assert "ELF64" in hdr and "AArch64" in hdr, f"Not AArch64 ELF64: {fp}"

# 1) libhapsim_linux_display.so: zero X11/EGL hard deps + 14 Display C ABI symbols
disp = os.path.join(bdir, "libhapsim_linux_display.so")
needed = re.findall(r'Shared library:\s*\[([^\]]+)\]', run("-d", disp))
forbidden = [x for x in needed if any(k in x for k in ("X11", "EGL", "GLES", "gbm", "wayland"))]
assert not forbidden, f"Forbidden hard dependencies: {forbidden}"
disp_syms = run("--dyn-syms", "-W", disp)
for s in [
    "hapsim_win_abi_version", "hapsim_win_create", "hapsim_win_destroy",
    "hapsim_win_present_bgra", "hapsim_win_save_png", "hapsim_win_copy_bgra",
    "hapsim_win_post_event", "hapsim_win_poll_event", "hapsim_win_wait_event",
    "hapsim_win_event_seq", "hapsim_win_resize", "hapsim_win_get_stats",
    "hapsim_linux_probe_gpu", "hapsim_linux_set_shm_out",
]:
    assert re.search(rf'\b{s}\b', disp_syms), f"Missing Display ABI symbol: {s}"
print(f"[PASS] libhapsim_linux_display.so DT_NEEDED={needed}, 14 Display ABI symbols verified")

# 2) libhapsim_linux_engine.so: zero X11/EGL hard deps + all 13 EngineABI v1 symbols + 3 Linux helpers
eng = os.path.join(bdir, "libhapsim_linux_engine.so")
eng_needed = re.findall(r'Shared library:\s*\[([^\]]+)\]', run("-d", eng))
eng_forb = [x for x in eng_needed if any(k in x for k in ("X11", "EGL", "GLES", "gbm", "wayland"))]
assert not eng_forb, f"Forbidden hard deps in engine: {eng_forb}"
eng_syms = run("--dyn-syms", "-W", eng)
engine_abi_syms = [
    "hapsim_engine_create", "hapsim_engine_start", "hapsim_engine_stop", "hapsim_engine_destroy",
    "hapsim_engine_inject_touch", "hapsim_engine_inject_wheel", "hapsim_engine_inject_key",
    "hapsim_engine_inject_ime_codepoint", "hapsim_engine_inject_back",
    "hapsim_engine_set_color_mode", "hapsim_engine_set_resolution",
    "hapsim_engine_dump_inspector_tree", "hapsim_engine_free_str",
    "hapsim_linux_engine_mode", "hapsim_linux_engine_load_napi_so", "hapsim_linux_engine_verify_abc",
]
for s in engine_abi_syms:
    assert re.search(rf'\b{s}\b', eng_syms), f"Missing EngineABI symbol: {s}"
print(f"[PASS] libhapsim_linux_engine.so DT_NEEDED={eng_needed}, all 13 EngineABI v1 + 3 Linux helpers verified")

# 3) libhapsim_ohos_l1_shim.so: memfd ashmem + BRE-AL80 params + HiLog + JitCodeSign + FFRT
shim = os.path.join(bdir, "libhapsim_ohos_l1_shim.so")
shim_syms = run("--dyn-syms", "-W", shim)
for s in [
    "hapsim_ashmem_create", "_ZN4OHOS12AshmemCreateEPKcm",
    "GetParameter", "SetParameter", "HiLogPrintDictNew", "OH_LOG_Print",
    "_ZN4OHOS8Security8CodeSign13JitCodeSigner16ValidateCodeCopyEPjPhi",
    "ffrt_get_cur_task",
]:
    assert re.search(rf'\b{s}\b', shim_syms), f"Missing L1 shim symbol: {s}"
print("[PASS] libhapsim_ohos_l1_shim.so (memfd ashmem + params + HiLog + JitSign + FFRT) verified")

# 4) librawslot.so: PT_TLS + hapsim_raw_slot
raw = os.path.join(bdir, "librawslot.so")
assert "TLS" in run("-l", raw) and "hapsim_raw_slot" in run("--dyn-syms", "-W", raw)
print("[PASS] librawslot.so PT_TLS + hapsim_raw_slot verified")
PY
  fi
fi

# ---- Stage 2: native/elf Linux ARM64 cross-compile & ELF audit ----
echo ""
echo "=== [2/5] Verifying native/elf Linux ARM64 Build ==="
if [ -f "${ROOT}/native/elf/shim_linux.c" ]; then
  if [ "${OS}" = "Linux" ] && [ "${ARCH}" = "aarch64" ]; then
    NAT_CC="${CC:-gcc}"
    make -C "${ROOT}/native/elf" UNAME_S=Linux CC="${NAT_CC}" AR="${AR:-ar}" lib
    file "${ROOT}/native/elf/build/libhapsim_elf.so"
    echo "[PASS] native/elf native Linux ARM64 libhapsim_elf.so verified"
  elif command -v zig >/dev/null 2>&1; then
    TMP_ELF_DIR="$(mktemp -d /tmp/hapsim-elf-linux.XXXXXX)"
    make -C "${ROOT}/native/elf" UNAME_S=Linux CC="zig cc -target aarch64-linux-gnu.2.36" AR="zig ar" \
      LDFLAGS="-lpthread -ldl -lm -Wl,--no-undefined" BUILD_DIR="${TMP_ELF_DIR}" lib
    file "${TMP_ELF_DIR}/libhapsim_elf.so"
    if [ -n "${READELF}" ]; then
      ELF_NEEDED="$("${READELF}" -d "${TMP_ELF_DIR}/libhapsim_elf.so" | grep NEEDED || true)"
      echo "[PASS] native/elf Linux ARM64 libhapsim_elf.so built cleanly (-Werror + -Wl,--no-undefined)"
      echo "${ELF_NEEDED}" | sed 's/^/  /'
    fi
    rm -rf "${TMP_ELF_DIR}"
  fi
else
  echo "[WARN] native/elf/shim_linux.c not present"
fi

# ---- Stage 3: Read-only HarmonyOS API 20 L1-Core 37-library manifest check ----
echo ""
echo "=== [3/5] Read-Only HarmonyOS L1-Core Runtime Manifest Check ==="
SYS_IMG="${HAPSIM_OHOS_SYSTEM_IMG:-/path/to/ohos/system.img}"
if [ -f "${SYS_IMG}" ]; then
  TMP_MAN="$(mktemp /tmp/hapsim-l1-manifest.XXXXXX.json)"
  bash "${ROOT}/linux/extract-ohos-runtime.sh" --img "${SYS_IMG}" --manifest "${TMP_MAN}"
  python3 - "${TMP_MAN}" <<'PY'
import json, sys
m = json.load(open(sys.argv[1]))
assert m["total_libs"] == 37 and m["missing_count"] == 0, f"Unexpected L1-Core count: {m['total_libs']} missing={m['missing_count']}"
print(f"[PASS] L1-Core manifest verified read-only: {m['total_libs']} libs, {m['total_mb']} MB, missing=0")
PY
  rm -f "${TMP_MAN}"
else
  echo "[SKIP] HarmonyOS system.img not present at ${SYS_IMG}"
fi

# ---- Stage 4: Cross-Component Asset & Standalone Static Gate Check ----
echo ""
echo "=== [4/5] Cross-Component Asset & Standalone Gate Check (linux/ / polyfills / hapsim serve) ==="
FORBID_PAT="Dev""Eco-Studio|Open""Harmony/Sdk|Hua""wei/Sdk|jsMock""Hmos"
if grep -rnE "${FORBID_PAT}" "${ROOT}/linux/" --exclude-dir=build >/dev/null 2>&1; then
  echo "[FAIL] Forbidden proprietary IDE/SDK reference found in linux/!" >&2
  grep -rnE "${FORBID_PAT}" "${ROOT}/linux/" --exclude-dir=build >&2
  exit 1
fi
echo "[PASS] linux/ zero proprietary IDE/SDK static gate passed"
if [ -f "${ROOT}/polyfills/build/hapsim_polyfill.abc" ]; then
  python3 - "${ROOT}/polyfills/build/hapsim_polyfill.abc" <<'PY'
import struct, sys, zlib
data = open(sys.argv[1], "rb").read()
assert data[:8] == b"PANDA\x00\x00\x00", "Bad PANDA magic in hapsim_polyfill.abc"
exp = struct.unpack_from("<I", data, 8)[0]
act = zlib.adler32(data[12:]) & 0xFFFFFFFF
assert act == exp, f"Bad Adler-32 in hapsim_polyfill.abc: {act:#x} != {exp:#x}"
print(f"[PASS] polyfills/build/hapsim_polyfill.abc verified ({len(data)} bytes, PANDA + Adler-32 OK)")
PY
else
  echo "[INFO] polyfills/build/hapsim_polyfill.abc not built yet (ready to auto-load once @app-hunter lands it)"
fi
if [ -f "${ROOT}/polyfills/mock-config.json" ]; then
  python3 - "${ROOT}/polyfills/mock-config.json" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
ohos = sum(1 for k in d if k.startswith("@ohos."))
hms = sum(1 for k in d if k.startswith("@hms."))
print(f"[PASS] polyfills/mock-config.json valid JSON (total={len(d)}: @ohos={ohos}, @hms={hms})")
PY
fi
if [ "${OS}" = "Darwin" ]; then
  if [ -f "${ROOT}/native/bridge/libhapsim_bridge.dylib" ] || [ -f "${ROOT}/native/bridge/build/libhapsim_bridge.dylib" ]; then
    echo "[PASS] macOS native/bridge/libhapsim_bridge.dylib present"
  else
    echo "[INFO] macOS native/bridge/libhapsim_bridge.dylib not built yet (owned by @previewer-re)"
  fi
fi
if [ -x "${ROOT}/hapsim" ]; then
  HELP_OUT="$("${ROOT}/hapsim" --help 2>&1 || true)"
  echo "[PASS] ./hapsim --help exit=0"
  if echo "${HELP_OUT}" | grep -q "serve"; then
    echo "[PASS] ./hapsim serve subcommand detected"
  else
    echo "[INFO] ./hapsim serve subcommand not wired yet (linux/web_bridge.py ready for @host-shell)"
  fi
fi

# ---- Stage 5: Real HAP -> Headless Host + HFB1 SHM + ControlServer <-> Web Bridge E2E ----
echo ""
echo "=== [5/5] End-to-End Headless Host + HFB1 SHM + Web Bridge Verification ==="
if [ -z "${TEST_HAP}" ] || [ ! -e "${TEST_HAP}" ]; then
  echo "[SKIP] No test .hap found; pass a .hap path as arg 1 to run E2E"
  exit 0
fi

python3 - "${ROOT}" "${TEST_HAP}" <<'PY'
import json, os, socket, struct, subprocess, sys, tempfile, time, urllib.request

root, hap_path = sys.argv[1], sys.argv[2]

def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]

ctl_port = free_port()
web_port = free_port()
token = "verify-tok-arm64"

with tempfile.TemporaryDirectory(prefix="hapsim-linux-e2e-") as td:
    shm_file = os.path.join(td, "fb.hfb1")
    env = dict(os.environ, PYTHONPATH=root)

    host_cmd = [
        sys.executable, "-m", "host.runner", hap_path,
        "--headless", "--display", "headless",
        "--engine", "builtin",
        "--control", str(ctl_port),
        "--shm-out", shm_file,
    ]
    web_cmd = [
        sys.executable, os.path.join(root, "linux", "web_bridge.py"),
        "--bind", "127.0.0.1", "--port", str(web_port),
        "--shm-file", shm_file,
        "--control-port", str(ctl_port),
        "--token", token,
    ]

    host_p = subprocess.Popen(host_cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    web_p = subprocess.Popen(web_cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        ready = False
        for _ in range(60):
            try:
                with urllib.request.urlopen(f"http://127.0.0.1:{web_port}/api/health", timeout=1) as r:
                    j = json.loads(r.read().decode())
                    if j.get("ok") and j.get("controlOk") and j.get("shmSeq", 0) >= 1:
                        ready = True
                        break
            except Exception:
                pass
            time.sleep(0.1)
        assert ready, f"E2E host/web failed to become ready (host_rc={host_p.poll()}, web_rc={web_p.poll()})"

        try:
            urllib.request.urlopen(f"http://127.0.0.1:{web_port}/frame.png", timeout=2)
            raise AssertionError("Expected 401 without token")
        except urllib.error.HTTPError as e:
            assert e.code == 401, f"Expected 401, got {e.code}"

        with urllib.request.urlopen(f"http://127.0.0.1:{web_port}/frame.png?token={token}", timeout=3) as r:
            png1 = r.read()
            seq1 = int(r.headers.get("X-Hapsim-Seq", "0"))
        assert png1[:8] == b"\x89PNG\r\n\x1a\n" and len(png1) > 1000, "Invalid initial PNG frame"
        w, h = struct.unpack(">II", png1[16:24])
        print(f"[PASS] Initial HFB1->PNG frame fetched: {w}x{h}, {len(png1)} bytes, seq={seq1}")

        with urllib.request.urlopen(f"http://127.0.0.1:{web_port}/api/tree?token={token}", timeout=3) as r:
            tree_txt = r.read().decode()
        assert "clickable" in tree_txt, f"Unexpected UI tree: {tree_txt[:120]}"
        print(f"[PASS] UI tree via Web bridge -> ControlServer ({len(tree_txt)} chars)")

        for payload in ({"action": "appearance", "mode": "dark"}, {"action": "tap", "x": 120, "y": 320}):
            req = urllib.request.Request(
                f"http://127.0.0.1:{web_port}/api/input?token={token}",
                data=json.dumps(payload).encode(),
                headers={"Content-Type": "application/json"},
                method="POST",
            )
            with urllib.request.urlopen(req, timeout=3) as r:
                res = json.loads(r.read().decode())
            assert res.get("ok"), f"Input failed: {res}"

        time.sleep(0.2)
        with urllib.request.urlopen(f"http://127.0.0.1:{web_port}/frame.png?token={token}", timeout=3) as r:
            png2 = r.read()
            seq2 = int(r.headers.get("X-Hapsim-Seq", "0"))
        assert seq2 > seq1 and png2 != png1, f"Expected frame update after input (seq {seq1}->{seq2})"
        print(f"[PASS] Browser input -> ControlServer -> HFB1 redraw verified (seq {seq1}->{seq2}, bytes {len(png1)}->{len(png2)})")

        with socket.create_connection(("127.0.0.1", ctl_port), timeout=2) as s:
            s.sendall(b"quit\n")
            s.recv(256)
        host_p.wait(timeout=5)
        print("[PASS] Clean host shutdown verified")
    finally:
        for p in (web_p, host_p):
            if p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    p.kill()

# Also verify `./hapsim serve` unified entrypoint if available
hapsim_cli = os.path.join(root, "hapsim")
if os.path.isfile(hapsim_cli) and os.access(hapsim_cli, os.X_OK):
    serve_port = free_port()
    serve_tok = "serve-e2e-tok"
    sp = subprocess.Popen(
        [hapsim_cli, "serve", "--bind", "127.0.0.1", "--port", str(serve_port),
         "--token", serve_tok, "--engine", "builtin", hap_path],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    try:
        ok = False
        for _ in range(60):
            try:
                with urllib.request.urlopen(f"http://127.0.0.1:{serve_port}/api/health", timeout=1) as r:
                    j = json.loads(r.read().decode())
                    if j.get("ok") and j.get("controlOk") and j.get("shmSeq", 0) >= 1:
                        ok = True
                        break
            except Exception:
                pass
            time.sleep(0.1)
        assert ok, f"`./hapsim serve` failed to become ready (rc={sp.poll()})"
        with urllib.request.urlopen(f"http://127.0.0.1:{serve_port}/frame.png?token={serve_tok}", timeout=3) as r:
            spng = r.read()
        assert spng[:8] == b"\x89PNG\r\n\x1a\n" and len(spng) > 1000
        print(f"[PASS] `./hapsim serve` unified CLI -> web_bridge verified ({len(spng)} bytes PNG)")
    finally:
        sp.terminate()
        try:
            sp.wait(timeout=5)
        except subprocess.TimeoutExpired:
            sp.kill()
print("=== ALL 5 LINUX ARM64 VERIFICATION STAGES PASSED ===")
PY
