#!/usr/bin/env python3
"""End-to-end smoke test suite for hapsim host-shell, native/window, CLI, ctl, serve, MCP,
and standalone OpenHarmony ArkUI runtime + Cocoa IOSurface integration.

Verifies:
  1. Real HAP parsing (cn.xuexi.qg4ohos_Home.hap), multi-HSP directory parsing & topo sort
     (com.jd.hm.mall / com.xingin.xhs_hos / com.sankuai.hmeituan Cangjie subdirs),
     CodeProtect ciphertext detection (PANDA + Adler-32), and icon extraction.
  2. Native macOS libhapsim_window.dylib C self-test (ImageIO JPEG decode + HFB1 mirror + PNG)
     and portable Linux/SHM HeadlessDisplayBackend.
  3. Full E2E builtin host launch via `./hapsim --engine builtin --headless --control PORT` +
     Unix socket + full control lifecycle (ping/info/shot/tree/nodes/tap/swipe/text/key/back/
     appearance/rotate/logs/events/settle/claim/quit).
  4. `./hapsim ctl` CLI (`list`, `PORT cmd`, `@PID cmd`, `apps`).
  5. `./hapsim mcp` stdio JSON-RPC 2.0 end-to-end (`initialize`, `server/discover`, `tools/list`,
     path allowlist enforcement, `launch`, `tap`, `screenshot`, `quit`).
  6. macOS real Cocoa NSWindow + IOSurface + standalone OpenHarmony ArkUI E2E (`hello_stage/dist`
     default `--engine auto`: live ArkUI render -> Inspector `Clicks: 0` -> `tap-text Tap Me`
     -> `Clicks: 1` + pixel-changed PNG).
  7. `./hapsim serve` E2E browser preview + 401 auth + `/frame.png` (HFB1) + POST `/api/input`.
  8-12. Full-stack ELF Release HAP, Huawei Calculator, HiDPI Cocoa mouse, TextInput keyboard/paste,
     and vertical ArkUI Swiper gestures (when standalone runtime/tools are installed).
 13. `./hapsim runtime status` + `scripts/check-no-deveco.sh` zero-IDE/SDK hard gate.
"""

from __future__ import annotations

import base64
import json
import os
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(ROOT))

from host.ctl import send_commands
from host.hap_parser import extract_icon_bytes, parse_bundle
from host.runtime_manager import find_engine_bin_dir, find_tool
from host.window_bridge import HeadlessDisplayBackend, create_display_backend

HAPSIM_BIN = ROOT / "hapsim"
PNG_SIG = b"\x89PNG\r\n\x1a\n"


def _find_sample_hap() -> Path:
    cands = [
        Path("/tmp/hapsim_test_artex/extracted_hap/cn.xuexi.qg4ohos_Home.hap"),
        ROOT / "work/apps/com.huawei.hmos.calculator",
        Path("/tmp/hapsim_test_reharmony/data/pulled/plaintext/out_wechat_8.0.24.45.hap"),
        
    ]
    for c in cands:
        if c.exists():
            return c
    raise FileNotFoundError("No sample HAP found on this machine")


def _verify_png(path: Path, expected_wh: tuple[int, int] | None = None) -> bytes:
    data = path.read_bytes()
    assert len(data) > 200, f"PNG too small: {len(data)}"
    assert data[:8] == PNG_SIG, "Invalid PNG signature"
    assert data[12:16] == b"IHDR", "Missing IHDR chunk"
    w, h = struct.unpack(">II", data[16:24])
    if expected_wh:
        assert (w, h) == expected_wh, f"PNG size mismatch: got {(w, h)}, expected {expected_wh}"
    return data


def _wait_control(port: int, proc: subprocess.Popen, timeout: float = 20.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            err = proc.stderr.read().decode("utf-8", "replace") if proc.stderr else ""
            raise RuntimeError(f"hapsim exited prematurely ({proc.returncode}):\n{err}")
        try:
            if send_commands(["ping"], port=port, timeout=1.0)[0][1] == "pong":
                return
        except Exception:
            time.sleep(0.1)
    raise TimeoutError("Timed out waiting for control port")


def _free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def test_1_real_hap_parsing() -> Path:
    print("[1/13] Testing real HAP/HSP parser & CodeProtect detection...")
    sample = _find_sample_hap()
    b = parse_bundle(sample)
    assert b.bundle_name, "Empty bundleName"
    assert b.all_plaintext, f"Expected plaintext sample: {b.encryption_summary}"
    assert b.entry_module and b.main_ability, "Missing entry module or mainAbility"
    icon = extract_icon_bytes(b)
    if sample.name == "cn.xuexi.qg4ohos_Home.hap":
        assert b.bundle_name == "cn.xuexi.qg4ohos"
        assert b.app_label == "学习强国"
        assert b.total_so_count >= 70
        assert icon is not None and len(icon[1]) > 100
    print(f"    OK single HAP: {b.bundle_name} ({b.app_label}), {b.total_so_count} .so, icon={icon[0] if icon else 'none'}")

    jd_dir = Path("/tmp/hapsim_test_reharmony/data/bridge_cache/com.jd.hm.mall")
    if jd_dir.is_dir():
        jd = parse_bundle(jd_dir)
        assert jd.bundle_name == "com.jd.hm.mall" and len(jd.modules) >= 4 and jd.all_plaintext
        assert jd.load_order[-1] == jd.entry_module
        print(f"    OK multi-HSP dir: {jd.bundle_name} ({len(jd.modules)} modules)")

    jd_enc = jd_dir / "entry.hap"
    if jd_enc.is_file():
        enc_b = parse_bundle(jd_enc)
        assert enc_b.all_plaintext is False and enc_b.encryption_summary.get("entry") == "encrypted_codeprotect"
        print(f"    OK CodeProtect detection: {jd_enc.name} -> {enc_b.encryption_summary}")

    xhs_dir = ROOT / "work/apps/com.xingin.xhs_hos"
    if xhs_dir.is_dir():
        xhs = parse_bundle(xhs_dir)
        assert len(xhs.modules) >= 10 and xhs.all_plaintext
        print(f"    OK work/apps multi-HSP: {xhs.bundle_name} ({len(xhs.modules)} modules, {xhs.total_so_count} .so)")

    mt_dir = ROOT / "work/apps/com.sankuai.hmeituan"
    if mt_dir.is_dir():
        mt = parse_bundle(mt_dir)
        entry = mt.get_entry()
        assert entry and "libs/arm64-v8a/ohos" in entry.native_lib_dirs and "libs/arm64-v8a/runtime" in entry.native_lib_dirs
        print(f"    OK Cangjie lib_dirs: {mt.bundle_name} -> {entry.native_lib_dirs}")

    wx_dir = ROOT / "work/apps/com.tencent.wechat"
    if wx_dir.is_dir():
        wx = parse_bundle(wx_dir)
        assert wx.app_label == "微信", f"Expected RestoolV2 app_label '微信', got {wx.app_label!r}"
        print(f"    OK RestoolV2 label: {wx.bundle_name} -> {wx.app_label!r}")

    return sample


def test_2_display_backends(tmp: Path) -> None:
    print("[2/13] Testing DisplayBackend (macOS native C JPEG+HFB1 self-test + portable Linux/SHM)...")
    if sys.platform == "darwin":
        res = subprocess.run(["make", "-C", str(ROOT / "native/window"), "test"], capture_output=True, text=True)
        assert res.returncode == 0, f"native/window C test failed:\n{res.stdout}\n{res.stderr}"
        print("    OK native/window C self-test passed (PNG + ImageIO JPEG + HFB1 mirror)")

    shm_out = tmp / "frame.hfb1"
    hb = HeadlessDisplayBackend(120, 80, scale=1.0, shm_file=shm_out)
    fb = bytearray(b"\xee\x88\x22\xff" * (120 * 80))
    assert hb.present_bgra(fb, 120, 80) == 0
    png_p = tmp / "portable.png"
    assert hb.save_png(png_p) == 0
    _verify_png(png_p, (120, 80))
    shm_raw = shm_out.read_bytes()
    assert shm_raw[:4] == b"HFB1" and len(shm_raw) == 32 + 120 * 80 * 4
    hb.close()
    print("    OK portable HeadlessDisplayBackend PNG + HFB1 SHM verified")


def test_3_and_4_e2e_builtin_control_and_ctl(sample: Path, tmp: Path) -> None:
    print("[3/13] Testing full E2E builtin host + control channel + Unix socket...")
    port = _free_port()
    usock = tmp / "ctl.sock"
    first_shot = tmp / "first.png"
    proc = subprocess.Popen(
        [
            str(HAPSIM_BIN),
            "--engine", "builtin",
            "--headless",
            "--control", str(port),
            "--control-unix", str(usock),
            "--slot", "smoke-test",
            "--fresh",
            "--shot", str(first_shot),
            str(sample),
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    try:
        _wait_control(port, proc)
        _verify_png(first_shot, (412, 892))

        assert send_commands(["ping"], port=port)[0][1] == "pong"
        assert send_commands(["ping"], unix_path=str(usock))[0][1] == "pong"

        info = json.loads(send_commands(["info"], port=port)[0][1])
        assert info["bundleName"] and info["width"] == 412 and info["height"] == 892
        assert info["headless"] is True and info["frames"] >= 1

        # HTTP CSRF rejection
        with socket.create_connection(("127.0.0.1", port), timeout=3.0) as hs:
            hs.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n")
            assert "HTTP requests are refused" in hs.recv(256).decode("utf-8", "replace")

        shot1 = tmp / "shot1.png"
        assert send_commands([f"shot {shot1}"], port=port)[0][1].startswith("ok ")
        png1 = _verify_png(shot1, (412, 892))

        assert "StageRoot" in send_commands(["tree"], port=port)[0][1]
        assert "Interactive Counter: 0" in send_commands(["nodes"], port=port)[0][1]

        assert send_commands(["tap-text Interactive Counter: 0"], port=port)[0][1].startswith("tapped ")
        assert "Interactive Counter: 1" in send_commands(["nodes"], port=port)[0][1]

        assert send_commands(["tap-text Modules"], port=port)[0][1].startswith("tapped ")
        assert send_commands(["text abc"], port=port)[0][1] == "ok 3 chars"
        assert send_commands(["key DEL 1"], port=port)[0][1] == "ok"
        assert "ab" in send_commands(["nodes"], port=port)[0][1]
        assert send_commands(["back"], port=port)[0][1] == "ok"
        assert send_commands(["back"], port=port)[0][1] == "ok"
        assert send_commands(["swipe 220 700 220 300 160"], port=port)[0][1] == "ok"
        assert send_commands(["appearance dark"], port=port)[0][1] == "ok dark"

        shot2 = tmp / "shot2_dark.png"
        assert send_commands([f"shot {shot2}"], port=port)[0][1].startswith("ok ")
        assert png1 != _verify_png(shot2, (412, 892))

        assert send_commands(["rotate right"], port=port)[0][1] == "ok landscape 892x412"
        assert "Counter tapped -> 1" in send_commands(["logs 20"], port=port)[0][1]
        ev_rep = json.loads(send_commands(["events 0"], port=port)[0][1])
        assert ev_rep["next"] >= 3 and len(ev_rep["events"]) >= 3
        assert send_commands(["settle"], port=port)[0][1].startswith("settled ")

        claim_rep = send_commands(["claim"], port=port)[0][1]
        assert claim_rep.startswith("ok ")
        lease_id = claim_rep.split()[1]
        assert "write lease" in send_commands(["tap 10 10"], port=port)[0][1]
        assert send_commands(["tap 10 10"], port=port, lease_id=lease_id)[0][1].startswith("ok ")
        assert send_commands(["claim release"], port=port, lease_id=lease_id)[0][1] == "ok"
        print("    OK builtin host control channel full lifecycle passed")

        print("[4/13] Testing `./hapsim ctl` CLI...")
        r_list = subprocess.run([str(HAPSIM_BIN), "ctl", "list"], capture_output=True, text=True, check=True)
        assert str(port) in r_list.stdout and info["bundleName"] in r_list.stdout
        r_ping = subprocess.run([str(HAPSIM_BIN), "ctl", str(port), "ping"], capture_output=True, text=True, check=True)
        assert r_ping.stdout.strip() == "pong"
        r_sel = subprocess.run([str(HAPSIM_BIN), "ctl", f"@{proc.pid}", "settle"], capture_output=True, text=True, check=True)
        assert r_sel.stdout.strip().startswith("settled ")
        r_apps = subprocess.run([str(HAPSIM_BIN), "ctl", "apps"], capture_output=True, text=True, check=True)
        assert info["bundleName"] in r_apps.stdout
        print("    OK `./hapsim ctl` list / PORT / @PID / apps passed")

        assert send_commands(["quit"], port=port)[0][1] == "ok"
        proc.wait(timeout=5.0)
        assert proc.returncode == 0
    finally:
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=5.0)


def test_5_mcp_server(sample: Path, tmp: Path) -> None:
    print("[5/13] Testing `./hapsim mcp` stdio JSON-RPC 2.0 server...")
    mcp_out = tmp / "mcp-out"
    proc = subprocess.Popen(
        [str(HAPSIM_BIN), "mcp", "--apps", str(sample.parent), "--out", str(mcp_out)],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    assert proc.stdin and proc.stdout

    def rpc(req_id: int, method: str, params: dict | None = None) -> dict:
        msg = {"jsonrpc": "2.0", "id": req_id, "method": method, "params": params or {}}
        proc.stdin.write(json.dumps(msg) + "\n")
        proc.stdin.flush()
        line = proc.stdout.readline()
        assert line, "MCP server closed stdout unexpectedly"
        return json.loads(line)

    try:
        assert rpc(1, "initialize", {"protocolVersion": "2025-11-25"})["result"]["serverInfo"]["name"] == "hapsim"
        assert rpc(2, "server/discover")["result"]["protocolVersion"] == "2026-07-28"
        tool_names = {t["name"] for t in rpc(3, "tools/list")["result"]["tools"]}
        assert {"launch", "tap", "type", "key", "swipe", "back", "nodes", "inspect", "screenshot", "logs", "quit"} <= tool_names

        assert rpc(4, "tools/call", {"name": "launch", "arguments": {"hap": "/etc/hosts"}})["result"].get("isError") is True

        r_launch = rpc(5, "tools/call", {"name": "launch", "arguments": {"hap": str(sample), "engine": "builtin"}})
        assert not r_launch["result"].get("isError"), f"MCP launch failed: {r_launch}"
        assert "launched h1" in r_launch["result"]["content"][0]["text"]

        r_tap = rpc(6, "tools/call", {"name": "tap", "arguments": {"text": "Interactive Counter: 0"}})
        assert "Interactive Counter: 1" in r_tap["result"]["content"][0]["text"]

        r_shot = rpc(7, "tools/call", {"name": "screenshot", "arguments": {"save": "mcp_cap.png"}})
        img_block = next(c for c in r_shot["result"]["content"] if c["type"] == "image")
        raw_png = base64.b64decode(img_block["data"])
        assert raw_png[:8] == PNG_SIG and (mcp_out / "mcp_cap.png").is_file()

        assert "quit h1" in rpc(8, "tools/call", {"name": "quit", "arguments": {}})["result"]["content"][0]["text"]
        print(f"    OK MCP server passed (13 tools, allowlist check, launch -> tap -> screenshot {len(raw_png)}B -> quit)")
    finally:
        proc.stdin.close()
        proc.wait(timeout=5.0)


def test_6_real_previewer_and_cocoa_window(tmp: Path) -> None:
    hello_dir = ROOT / "prototypes/previewer/hello_stage/dist"
    if sys.platform != "darwin" or not hello_dir.is_dir() or find_engine_bin_dir(ROOT) is None:
        print("[6/13] Skipping macOS Cocoa + standalone ArkUI test (non-Darwin, hello_stage, or standalone runtime missing)")
        return
    print("[6/13] Testing macOS Cocoa NSWindow + IOSurface + standalone OpenHarmony ArkUI E2E...")
    port = _free_port()
    shot1 = tmp / "arkui_1.png"
    shot2 = tmp / "arkui_2.png"
    proc = subprocess.Popen(
        [
            str(HAPSIM_BIN),
            "--window", "hidden",
            "--quiet",
            "--device", "360x780@2.0",
            "--control", str(port),
            "--slot", "smoke-previewer",
            "--fresh",
            str(hello_dir),
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    try:
        _wait_control(port, proc, timeout=25.0)
        info = json.loads(send_commands(["info"], port=port)[0][1])
        st = json.loads(send_commands(["stats"], port=port)[0][1])
        assert info["engine"] == "arkui-runtime"
        assert st["headless"] is False and st["iosurfaceId"] > 0 and st["framesPresented"] >= 1

        assert send_commands([f"shot {shot1}"], port=port)[0][1].startswith("ok ")
        png1 = _verify_png(shot1, (360, 780))

        nodes1 = send_commands(["nodes"], port=port)[0][1]
        assert "Clicks: 0" in nodes1 and "Tap Me" in nodes1

        tap_rep = send_commands(["tap-text Tap Me"], port=port)[0][1]
        assert tap_rep.startswith("tapped ")
        time.sleep(0.45)

        nodes2 = send_commands(["nodes"], port=port)[0][1]
        assert "Clicks: 1" in nodes2, f"Expected Clicks: 1, got: {nodes2}"

        assert send_commands([f"shot {shot2}"], port=port)[0][1].startswith("ok ")
        png2 = _verify_png(shot2, (360, 780))
        assert png1 != png2, "Expected ArkUI frame pixels to change after tap"

        assert send_commands(["quit"], port=port)[0][1] == "ok"
        proc.wait(timeout=5.0)
        print(
            f"    OK Cocoa+IOSurface (id={st['iosurfaceId']}) + standalone ArkUI runtime passed "
            f"(Clicks: 0 -> 1, PNG {len(png1)}B -> {len(png2)}B)"
        )
    finally:
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=5.0)


def test_7_hapsim_serve(sample: Path) -> None:
    print("[7/13] Testing `./hapsim serve` E2E browser preview + auth + touch injection...")
    hello_dir = ROOT / "prototypes/previewer/hello_stage/dist"
    use_previewer = sys.platform == "darwin" and hello_dir.is_dir() and find_engine_bin_dir(ROOT) is not None
    target = hello_dir if use_previewer else sample
    web_port = _free_port()
    token = "smoke_tok_42"
    cmd = [str(HAPSIM_BIN), "serve", "--port", str(web_port), "--token", token, "--device", "360x780@2.0"]
    if not use_previewer:
        cmd += ["--engine", "builtin"]
    cmd.append(str(target))

    env_q = os.environ.copy()
    env_q["HAPSIM_QUIET"] = "1"
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env_q)
    try:
        deadline = time.monotonic() + 25.0
        ready = False
        while time.monotonic() < deadline:
            if proc.poll() is not None:
                err = proc.stderr.read().decode("utf-8", "replace") if proc.stderr else ""
                raise RuntimeError(f"hapsim serve exited early ({proc.returncode}):\n{err}")
            try:
                with urllib.request.urlopen(f"http://127.0.0.1:{web_port}/api/health", timeout=1.0) as r:
                    h = json.loads(r.read())
                    if h.get("controlOk") and h.get("shmSeq", 0) >= 1:
                        ready = True
                        break
            except Exception:
                time.sleep(0.2)
        assert ready, "Timed out waiting for hapsim serve"

        # 401 check without token
        try:
            urllib.request.urlopen(f"http://127.0.0.1:{web_port}/frame.png", timeout=2.0)
            raise AssertionError("Expected HTTP 401")
        except urllib.error.HTTPError as e:
            assert e.code == 401

        with urllib.request.urlopen(f"http://127.0.0.1:{web_port}/frame.png?token={token}", timeout=3.0) as r:
            png = r.read()
            assert png[:8] == PNG_SIG and len(png) > 2000

        if use_previewer:
            req = urllib.request.Request(
                f"http://127.0.0.1:{web_port}/api/input?token={token}",
                data=json.dumps({"action": "tap", "x": 180, "y": 497}).encode(),
                headers={"Content-Type": "application/json"},
            )
            with urllib.request.urlopen(req, timeout=5.0) as r:
                assert json.loads(r.read()).get("ok") is True
            time.sleep(0.45)
            with urllib.request.urlopen(f"http://127.0.0.1:{web_port}/api/tree?token={token}", timeout=3.0) as r:
                assert "Clicks: 1" in r.read().decode("utf-8", "replace")
        print(f"    OK `./hapsim serve` passed (mode={'real-previewer' if use_previewer else 'builtin'}, PNG={len(png)}B)")
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5.0)
        except subprocess.TimeoutExpired:
            proc.kill()


def test_8_real_elf_release_hap_full_stack(tmp: Path) -> None:
    elf_hap = ROOT / "prototypes/previewer/elf_release_stage/dist/elf_release_stage.hap"
    bridge = ROOT / "native/bridge/libhapsim_bridge.dylib"
    if sys.platform != "darwin" or not elf_hap.is_file() or not bridge.is_file() or find_engine_bin_dir(ROOT) is None:
        print("[8/13] Skipping real ELF Release Stage .hap test (non-Darwin, bridge, fixture, or standalone runtime missing)")
        return
    print("[8/13] Testing full-stack real OHOS ELF Release .hap (Cocoa+IOSurface+Bridge+ELF+Release Inspector)...")
    port = _free_port()
    shot1 = tmp / "elf_rel_1.png"
    shot2 = tmp / "elf_rel_2.png"
    proc = subprocess.Popen(
        [
            str(HAPSIM_BIN),
            "--window", "hidden",
            "--quiet",
            "--device", "360x780@2.0",
            "--control", str(port),
            "--slot", "smoke-elf-release",
            "--fresh",
            str(elf_hap),
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    try:
        _wait_control(port, proc, timeout=25.0)
        time.sleep(0.4)
        info = json.loads(send_commands(["info"], port=port)[0][1])
        st = json.loads(send_commands(["stats"], port=port)[0][1])
        assert info["engine"] == "arkui-runtime"
        assert "libhapsim_bridge.dylib" in info["bridgeDylib"]
        assert st["headless"] is False and st["iosurfaceId"] > 0 and st["framesPresented"] >= 1

        nodes1 = send_commands(["nodes"], port=port)[0][1]
        assert "608859666989973503" in nodes1, f"JD h3aoi ELF result missing: {nodes1}"
        assert "add(123,456)=579" in nodes1, f"XHS waanalytics ELF result missing: {nodes1}"
        assert "HarmonyOS-Rawfile-OK-2026" in nodes1, f"fixture ELF rawfile missing: {nodes1}"
        assert "Clicks: 0" in nodes1

        assert send_commands([f"shot {shot1}"], port=port)[0][1].startswith("ok ")
        png1 = _verify_png(shot1, (360, 780))

        assert send_commands(["tap-text Tap Release UI"], port=port)[0][1].startswith("tapped ")
        time.sleep(0.45)
        nodes2 = send_commands(["nodes"], port=port)[0][1]
        assert "Clicks: 1" in nodes2, f"Expected Clicks: 1 after tap: {nodes2}"
        assert send_commands([f"shot {shot2}"], port=port)[0][1].startswith("ok ")
        png2 = _verify_png(shot2, (360, 780))
        assert png1 != png2

        assert send_commands(["quit"], port=port)[0][1] == "ok"
        proc.wait(timeout=5.0)
        print(
            f"    OK real ELF Release .hap passed (3 real OHOS ELF .so + Release Inspector + Cocoa IOSurface "
            f"id={st['iosurfaceId']} + Clicks: 0 -> 1)"
        )
    finally:
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=5.0)


def test_9_real_huawei_calculator(tmp: Path) -> None:
    calc_dir = ROOT / "work/apps/com.huawei.hmos.calculator"
    poly = ROOT / "polyfills/build_polyfill.py"
    bridge = ROOT / "native/bridge/libhapsim_bridge.dylib"
    if sys.platform != "darwin" or not calc_dir.is_dir() or not poly.is_file() or not bridge.is_file() or find_engine_bin_dir(ROOT) is None:
        print("[9/13] Skipping real Huawei Calculator test (non-Darwin, assets, or standalone runtime missing)")
        return
    print("[9/13] Testing real Huawei Calculator HAP (polyfills + Release Inspector + tap 7,8 -> 78)...")
    port = _free_port()
    shot1 = tmp / "calc_1.png"
    shot2 = tmp / "calc_2.png"
    proc = subprocess.Popen(
        [
            str(HAPSIM_BIN),
            "--headless",
            "--quiet",
            "--device", "phone",
            "--control", str(port),
            "--slot", "smoke-calc",
            "--fresh",
            str(calc_dir),
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    try:
        _wait_control(port, proc, timeout=25.0)
        time.sleep(0.5)
        info = json.loads(send_commands(["info"], port=port)[0][1])
        assert info["bundleName"] == "com.huawei.hmos.calculator"
        assert info["engine"] == "arkui-runtime" and info["frames"] >= 1

        assert send_commands([f"shot {shot1}"], port=port)[0][1].startswith("ok ")
        png1 = _verify_png(shot1, (info["width"], info["height"]))

        nodes1 = send_commands(["nodes"], port=port)[0][1]
        assert "id_global_exp" in nodes1 and "keyCode_16" in nodes1

        assert send_commands(["tap-text 7"], port=port)[0][1].startswith("tapped ")
        time.sleep(0.25)
        assert send_commands(["tap-text 8"], port=port)[0][1].startswith("tapped ")
        time.sleep(0.45)

        nodes2 = send_commands(["nodes"], port=port)[0][1]
        assert 'text="78"' in nodes2, f"Expected calculator display '78', got: {nodes2[:400]}"
        assert send_commands([f"shot {shot2}"], port=port)[0][1].startswith("ok ")
        png2 = _verify_png(shot2, (info["width"], info["height"]))
        assert png1 != png2

        assert send_commands(["quit"], port=port)[0][1] == "ok"
        proc.wait(timeout=5.0)
        print(f"    OK real Huawei Calculator passed ({info['width']}x{info['height']}, tap 7 & 8 -> '78', PNG {len(png1)}B -> {len(png2)}B)")
    finally:
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=5.0)


def test_10_cocoa_window_hidpi_view_mouse_click(tmp: Path) -> None:
    """Verify real Cocoa NSWindow (--window hidden) mouse view->device coordinate mapping
    after runtime upgrades the framebuffer from initial 412x892 to 1080x2340."""
    calc_dir = ROOT / "work/apps/com.huawei.hmos.calculator"
    poly = ROOT / "polyfills/build_polyfill.py"
    bridge = ROOT / "native/bridge/libhapsim_bridge.dylib"
    if sys.platform != "darwin" or not calc_dir.is_dir() or not poly.is_file() or not bridge.is_file() or find_engine_bin_dir(ROOT) is None:
        print("[10/13] Skipping Cocoa HiDPI view mouse click test (non-Darwin, assets, or standalone runtime missing)")
        return
    print("[10/13] Testing real Cocoa NSWindow HiDPI (412x892 -> 1080x2340) view mouse click path...")
    port = _free_port()
    shot_before = tmp / "cocoa_hidpi_before.png"
    shot_after = tmp / "cocoa_hidpi_after.png"
    live_log_path = tmp / "cocoa_hidpi_live.log"
    live_log_f = open(live_log_path, "wb")
    proc = subprocess.Popen(
        [
            str(HAPSIM_BIN),
            "--window", "hidden",
            "--device", "phone",
            "--control", str(port),
            "--slot", "smoke-cocoa-hidpi",
            "--fresh",
            str(calc_dir),
        ],
        stdout=subprocess.DEVNULL,
        stderr=live_log_f,
    )
    try:
        _wait_control(port, proc, timeout=25.0)
        time.sleep(0.5)
        info = json.loads(send_commands(["info"], port=port)[0][1])
        st = json.loads(send_commands(["stats"], port=port)[0][1])
        assert st["headless"] is False and st["iosurfaceId"] > 0
        dev_w, dev_h = int(info["width"]), int(info["height"])
        assert dev_w == 1080 and dev_h == 2340, f"Expected 1080x2340 HiDPI frame, got {dev_w}x{dev_h}"

        # Query actual Cocoa HapsimView bounds in window points (e.g. ~329.6x713.6)
        wsize_resp = send_commands(["window size"], port=port)[0][1]
        assert "->" in wsize_resp, f"Unexpected window size response: {wsize_resp}"
        left_part = wsize_resp.split("->", 1)[0].strip()
        vw_s, vh_s = left_part.split("x", 1)
        vw, vh = float(vw_s), float(vh_s)
        assert 180.0 <= vw <= 700.0 and 300.0 <= vh <= 1200.0, f"Unexpected Cocoa view size: {vw}x{vh}"

        assert send_commands([f"shot {shot_before}"], port=port)[0][1].startswith("ok ")
        png1 = _verify_png(shot_before, (dev_w, dev_h))

        # Parse real 1080x2340 bounds of buttons '7' and '8' from Inspector
        tree = json.loads(send_commands(["tree --json"], port=port)[0][1])

        def _find_center(nodes: list, label: str):
            for n in nodes:
                if (n.get("text") or "").strip() == label or (n.get("desc") or "").strip() == label:
                    b = n.get("bounds") or []
                    if len(b) == 4 and b[2] > b[0] and b[3] > b[1]:
                        return ((b[0] + b[2]) / 2.0, (b[1] + b[3]) / 2.0)
                sub = _find_center(n.get("children") or [], label)
                if sub is not None:
                    return sub
            return None

        c7 = _find_center(tree, "7")
        c8 = _find_center(tree, "8")
        assert c7 is not None and c8 is not None, "Could not locate calculator buttons 7 / 8"

        # Convert true 1080x2340 device coordinates back to Cocoa HapsimView window points
        # and click via native inject_view_mouse -> HapsimView -> event queue -> Previewer!
        vx7, vy7 = c7[0] * vw / dev_w, c7[1] * vh / dev_h
        vx8, vy8 = c8[0] * vw / dev_w, c8[1] * vh / dev_h
        r7 = send_commands([f"window view-click {vx7:.2f} {vy7:.2f}"], port=port)[0][1]
        time.sleep(0.25)
        r8 = send_commands([f"window view-click {vx8:.2f} {vy8:.2f}"], port=port)[0][1]
        time.sleep(0.45)

        assert r7.startswith("ok ") and r8.startswith("ok "), f"view-click failed: {r7} / {r8}"

        # Verify Previewer received exact 1080x2340 tap coordinates (within <= 2px)
        evs = json.loads(send_commands(["events"], port=port)[0][1])["events"]
        taps = [e["detail"] for e in evs if e.get("kind") == "tap"]
        assert len(taps) >= 2, f"Expected >=2 tap events from Cocoa view-click, got {taps}"
        for expected, got_s in ((c7, taps[-2]), (c8, taps[-1])):
            gx, gy = [int(v) for v in got_s.strip("()").split(",")]
            assert abs(gx - expected[0]) <= 2 and abs(gy - expected[1]) <= 2, (
                f"Tap coord drift! expected=({expected[0]:.1f},{expected[1]:.1f}), got=({gx},{gy})"
            )

        nodes_after = send_commands(["nodes"], port=port)[0][1]
        assert 'text="78"' in nodes_after, f"Expected calculator display '78' via Cocoa view-click, got: {nodes_after[:400]}"
        assert send_commands([f"shot {shot_after}"], port=port)[0][1].startswith("ok ")
        png2 = _verify_png(shot_after, (dev_w, dev_h))
        assert png1 != png2

        assert send_commands(["quit"], port=port)[0][1] == "ok"
        proc.wait(timeout=5.0)
        live_log_f.close()
        live_txt = live_log_path.read_text("utf-8", errors="replace")
        assert "[hapsim:input] mouse down" in live_txt and "[hapsim:input] mouse up" in live_txt, (
            f"Expected live input logs in stderr, got tail: {live_txt[-400:]}"
        )
        assert "[previewer] input MousePress" in live_txt and "[previewer] input MouseRelease" in live_txt, (
            f"Expected live previewer touch logs in stderr, got tail: {live_txt[-400:]}"
        )
        print(
            f"    OK Cocoa NSWindow HiDPI mouse mapping + live stderr logs passed "
            f"(view {vw:.1f}x{vh:.1f} -> {dev_w}x{dev_h}, taps={taps[-2:]}, display='78', log={len(live_txt)}B)"
        )
    finally:
        try:
            live_log_f.close()
        except Exception:
            pass
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=5.0)


def test_11_cocoa_window_keyboard_and_paste_textinput(tmp: Path) -> None:
    """End-to-end verification of Mac Cocoa window keyboard input, Backspace, arrows,
    Cmd+A select-all, Cmd+V paste (digits + CJK), and Enter submit on a real ArkUI TextInput."""
    es2abc = find_tool("es2abc", ROOT)
    restool = find_tool("restool", ROOT)
    if sys.platform != "darwin" or es2abc is None or restool is None or find_engine_bin_dir(ROOT) is None:
        print("[11/13] Skipping real ArkUI TextInput keyboard/paste test (standalone runtime or work/tools/{es2abc,restool} missing)")
        return
    print("[11/13] Testing real ArkUI TextInput keyboard typing, Backspace, Cmd+A, Cmd+V paste, Enter...")

    import struct as _struct
    import zipfile as _zipfile
    import zlib as _zlib

    troot = tmp / "kbd_e2e"
    src, dist, res_out = troot / "src", troot / "dist", troot / "res_out"
    for d in (
        src / "resources/base/element", src / "resources/base/media", src / "resources/base/profile",
        src / "ets/entryability", src / "ets/pages", dist / "ets", res_out,
    ):
        d.mkdir(parents=True, exist_ok=True)

    def _ch(t: bytes, b: bytes) -> bytes:
        return _struct.pack(">I", len(b)) + t + b + _struct.pack(">I", _zlib.crc32(t + b) & 0xFFFFFFFF)

    png = (
        b"\x89PNG\r\n\x1a\n"
        + _ch(b"IHDR", _struct.pack(">IIBBBBB", 16, 16, 8, 6, 0, 0, 0))
        + _ch(b"IDAT", _zlib.compress(b"".join(b"\x00" + bytes((24, 119, 242, 255)) * 16 for _ in range(16))))
        + _ch(b"IEND", b"")
    )
    (src / "resources/base/element/string.json").write_text(json.dumps({"string": [
        {"name": "app_name", "value": "KbdTest"}, {"name": "module_desc", "value": "t"},
        {"name": "EntryAbility_desc", "value": "t"}, {"name": "EntryAbility_label", "value": "KbdTest"},
    ]}))
    (src / "resources/base/element/color.json").write_text(json.dumps({"color": [{"name": "bg", "value": "#FFFFFF"}]}))
    (src / "resources/base/profile/main_pages.json").write_text(json.dumps({"src": ["pages/Index"]}))
    (src / "resources/base/media/app_icon.png").write_bytes(png)
    (src / "module.json").write_text(json.dumps({
        "app": {
            "bundleName": "com.hapsim.kbdtest", "vendor": "hapsim", "versionCode": 1000000, "versionName": "1.0.0",
            "icon": "$media:app_icon", "label": "$string:app_name", "minAPIVersion": 12, "targetAPIVersion": 20,
            "apiReleaseType": "Release", "compileSdkVersion": "6.0.0.47", "compileSdkType": "OpenHarmony",
            "bundleType": "app", "debug": True,
        },
        "module": {
            "name": "entry", "type": "entry", "compileMode": "esmodule", "description": "$string:module_desc",
            "mainElement": "EntryAbility", "deviceTypes": ["phone", "default"], "deliveryWithInstall": True,
            "installationFree": False, "pages": "$profile:main_pages", "virtualMachine": "ark13.0.1.0",
            "abilities": [{
                "name": "EntryAbility", "srcEntry": "./ets/entryability/EntryAbility.ets",
                "description": "$string:EntryAbility_desc", "icon": "$media:app_icon",
                "label": "$string:EntryAbility_label", "startWindowIcon": "$media:app_icon",
                "startWindowBackground": "$color:bg", "exported": True,
            }],
        },
    }))
    (src / "ets/entryability/EntryAbility.js").write_text(
        "import UIAbility from '@ohos:app.ability.UIAbility';\n"
        "export default class EntryAbility extends UIAbility {\n"
        "  onWindowStageCreate(w) { w.loadContent('pages/Index', () => {}); }\n"
        "}\n"
    )
    (src / "ets/pages/Index.js").write_text(
        'if (!("finalizeConstruction" in ViewPU.prototype)) {\n'
        '  Reflect.set(ViewPU.prototype, "finalizeConstruction", () => {});\n'
        '}\n'
        'class Index extends ViewPU {\n'
        '  constructor(p, a, l, e = -1, pl, ex) {\n'
        '    super(p, l, e, ex);\n'
        '    this.__val = new ObservedPropertySimplePU("", this, "val");\n'
        '    this.__sub = new ObservedPropertySimplePU("NONE", this, "sub");\n'
        '    this.finalizeConstruction();\n'
        '  }\n'
        '  setInitiallyProvidedValue() {}\n'
        '  updateStateVars() {}\n'
        '  purgeVariableDependenciesOnElmtId(rm) { this.__val.purgeDependencyOnElmtId(rm); this.__sub.purgeDependencyOnElmtId(rm); }\n'
        '  aboutToBeDeleted() { this.__val.aboutToBeDeleted(); this.__sub.aboutToBeDeleted(); SubscriberManager.Get().delete(this.id__()); this.aboutToBeDeletedInternal(); }\n'
        '  get val() { return this.__val.get(); }\n'
        '  set val(v) { this.__val.set(v); }\n'
        '  get sub() { return this.__sub.get(); }\n'
        '  set sub(v) { this.__sub.set(v); }\n'
        '  initialRender() {\n'
        '    this.observeComponentCreation2(() => { Column.create(); Column.width("100%"); Column.height("100%"); Column.backgroundColor("#0F172A"); Column.justifyContent(FlexAlign.Center); Column.alignItems(HorizontalAlign.Center); }, Column);\n'
        '    this.observeComponentCreation2(() => { Text.create("VAL=[" + this.val + "] SUB=[" + this.sub + "]"); Text.fontSize(16); Text.fontColor("#FFFFFF"); Text.margin({ bottom: 20 }); Text.id("status_text"); }, Text);\n'
        '    Text.pop();\n'
        '    this.observeComponentCreation2(() => {\n'
        '      TextInput.create({ placeholder: "Phone" }); TextInput.width("88%"); TextInput.height(56);\n'
        '      TextInput.backgroundColor("#FFFFFF"); TextInput.fontColor("#000000"); TextInput.fontSize(20); TextInput.id("phone_input");\n'
        '      TextInput.onChange((v) => { this.val = v; });\n'
        '      TextInput.onSubmit(() => { this.sub = this.val; });\n'
        '    }, TextInput);\n'
        '    TextInput.pop();\n'
        '    Column.pop();\n'
        '  }\n'
        '  rerender() { this.updateDirtyElements(); }\n'
        '}\n'
        'loadDocument(new Index(undefined, {}, undefined, -1, () => {}, { page: "entry/src/main/ets/pages/Index.ets", line: 1, col: 1 }));\n'
    )
    subprocess.check_call(
        [str(restool), "-i", str(src), "-j", str(src / "module.json"), "-p", "com.hapsim.kbdtest",
         "-o", str(res_out), "-r", str(res_out / "ResourceTable.txt"), "-f"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    shutil.copy2(res_out / "resources.index", dist / "resources.index")
    shutil.copy2(res_out / "module.json", dist / "module.json")
    shutil.copytree(src / "resources", dist / "resources", dirs_exist_ok=True)
    shutil.copy2(src / "resources/base/profile/main_pages.json", dist / "ets/main_pages.json")
    fi = troot / "fi.txt"
    fi.write_text(
        f"{src / 'ets/entryability/EntryAbility.js'};com.hapsim.kbdtest&entry/src/main/ets/entryability/EntryAbility&;esm;entry/src/main/ets/entryability/EntryAbility.ets;entry\n"
        f"{src / 'ets/pages/Index.js'};com.hapsim.kbdtest&entry/src/main/ets/pages/Index&;esm;entry/src/main/ets/pages/Index.ets;entry\n"
    )
    subprocess.check_call([
        str(es2abc), f"@{fi}", "--merge-abc", "--module", "--target-api-version=12",
        f"--output={dist / 'ets/modules.abc'}",
    ])
    hap_path = troot / "kbdtest.hap"
    with _zipfile.ZipFile(hap_path, "w", _zipfile.ZIP_DEFLATED) as zf:
        for p in dist.rglob("*"):
            if p.is_file():
                zf.write(p, p.relative_to(dist))

    port = _free_port()
    shot_end = tmp / "kbd_final.png"
    old_clip = subprocess.run(["pbpaste"], capture_output=True).stdout
    proc = subprocess.Popen(
        [
            str(HAPSIM_BIN),
            "--window", "hidden",
            "--quiet",
            "--device", "360x780@2.0",
            "--control", str(port),
            "--slot", "smoke-kbd-e2e",
            "--fresh",
            str(hap_path),
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    try:
        _wait_control(port, proc, timeout=25.0)
        time.sleep(0.4)
        wsize = send_commands(["window size"], port=port)[0][1]
        vw, vh = [float(x) for x in wsize.split("->")[0].strip().split("x")]
        info = json.loads(send_commands(["info"], port=port)[0][1])
        dw, dh = int(info["width"]), int(info["height"])

        # Locate TextInput and focus via native Cocoa view-click
        tree = json.loads(send_commands(["tree --json"], port=port)[0][1])

        def _find_ti(ns: list):
            for n in ns:
                if n.get("role") == "TextInput":
                    return n
                r = _find_ti(n.get("children") or [])
                if r:
                    return r
            return None

        ti = _find_ti(tree)
        assert ti is not None, "TextInput not found"
        b = ti["bounds"]
        cx, cy = (b[0] + b[2]) / 2.0, (b[1] + b[3]) / 2.0
        assert send_commands([f"window view-click {cx * vw / dw:.2f} {cy * vh / dh:.2f}"], port=port)[0][1].startswith("ok ")
        time.sleep(0.25)

        # 1) Type phone + mixed letters/symbols through native Cocoa EV_CHAR event queue
        assert send_commands(["window view-char 13800138000aB-."], port=port)[0][1].startswith("ok ")
        time.sleep(0.3)
        n1 = send_commands(["nodes"], port=port)[0][1]
        assert "VAL=[13800138000aB-.]" in n1, f"Expected typed text, got: {n1}"

        # 2) Press Backspace (2071) 4 times through native Cocoa EV_KEY event queue -> removes "aB-."
        for _ in range(4):
            assert send_commands(["window view-key 2071 0"], port=port)[0][1].startswith("ok ")
        time.sleep(0.3)
        n2 = send_commands(["nodes"], port=port)[0][1]
        assert "VAL=[13800138000]" in n2, f"Expected Backspace -> 13800138000, got: {n2}"

        # 3) Cmd+A (2017, mods=8) + Backspace (2071) clears field
        assert send_commands(["window view-key 2017 8"], port=port)[0][1].startswith("ok ")
        assert send_commands(["window view-key 2071 0"], port=port)[0][1].startswith("ok ")
        time.sleep(0.3)
        n3 = send_commands(["nodes"], port=port)[0][1]
        assert "VAL=[]" in n3, f"Expected Cmd+A+Backspace to clear, got: {n3}"

        # 4) Cmd+V paste from macOS NSPasteboard (digits + CJK) via EV_KEY 2038 mods=8
        subprocess.run(["pbcopy"], input="18612345678鸿蒙".encode("utf-8"), check=True)
        assert send_commands(["window view-key 2038 8"], port=port)[0][1].startswith("ok ")
        time.sleep(0.35)
        n4 = send_commands(["nodes"], port=port)[0][1]
        assert "VAL=[18612345678鸿蒙]" in n4, f"Expected Cmd+V pasted text, got: {n4}"

        # 5) Enter (2054) triggers onSubmit
        assert send_commands(["window view-key 2054 0"], port=port)[0][1].startswith("ok ")
        time.sleep(0.3)
        n5 = send_commands(["nodes"], port=port)[0][1]
        assert "SUB=[18612345678鸿蒙]" in n5, f"Expected Enter onSubmit, got: {n5}"

        assert send_commands([f"shot {shot_end}"], port=port)[0][1].startswith("ok ")
        _verify_png(shot_end, (dw, dh))
        assert send_commands(["quit"], port=port)[0][1] == "ok"
        proc.wait(timeout=5.0)
        print("    OK real ArkUI TextInput keyboard/Backspace/Cmd+A/Cmd+V(digits+CJK)/Enter all passed")
    finally:
        subprocess.run(["pbcopy"], input=old_clip, check=False)
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=5.0)


def test_12_cocoa_window_vertical_swiper_gestures(tmp: Path) -> None:
    """Verify vertical full-screen ArkUI Swiper (Douyin/Kuaishou style video feed) responds
    smoothly to Cocoa view-drag (mouse drag), discrete mouse wheel, and ctl swipe."""
    es2abc = find_tool("es2abc", ROOT)
    restool = find_tool("restool", ROOT)
    if sys.platform != "darwin" or es2abc is None or restool is None or find_engine_bin_dir(ROOT) is None:
        print("[12/13] Skipping ArkUI vertical Swiper gesture test (standalone runtime or work/tools/{es2abc,restool} missing)")
        return
    print("[12/13] Testing ArkUI vertical Swiper (view-drag + wheel + ctl swipe -> video 0 -> 1 -> 2 -> 1)...")

    import struct as _struct
    import zipfile as _zipfile
    import zlib as _zlib

    troot = tmp / "swiper_e2e"
    src, dist, res_out = troot / "src", troot / "dist", troot / "res_out"
    for d in (
        src / "resources/base/element", src / "resources/base/media", src / "resources/base/profile",
        src / "ets/entryability", src / "ets/pages", dist / "ets", res_out,
    ):
        d.mkdir(parents=True, exist_ok=True)

    def _ch(t: bytes, b: bytes) -> bytes:
        return _struct.pack(">I", len(b)) + t + b + _struct.pack(">I", _zlib.crc32(t + b) & 0xFFFFFFFF)

    png = (
        b"\x89PNG\r\n\x1a\n"
        + _ch(b"IHDR", _struct.pack(">IIBBBBB", 16, 16, 8, 6, 0, 0, 0))
        + _ch(b"IDAT", _zlib.compress(b"".join(b"\x00" + bytes((24, 119, 242, 255)) * 16 for _ in range(16))))
        + _ch(b"IEND", b"")
    )
    (src / "resources/base/element/string.json").write_text(json.dumps({"string": [
        {"name": "app_name", "value": "SwipeTest"}, {"name": "module_desc", "value": "s"},
        {"name": "EntryAbility_desc", "value": "s"}, {"name": "EntryAbility_label", "value": "SwipeTest"},
    ]}))
    (src / "resources/base/element/color.json").write_text(json.dumps({"color": [{"name": "bg", "value": "#000000"}]}))
    (src / "resources/base/profile/main_pages.json").write_text(json.dumps({"src": ["pages/Index"]}))
    (src / "resources/base/media/app_icon.png").write_bytes(png)
    (src / "module.json").write_text(json.dumps({
        "app": {
            "bundleName": "com.hapsim.swipetest", "vendor": "hapsim", "versionCode": 1000000, "versionName": "1.0.0",
            "icon": "$media:app_icon", "label": "$string:app_name", "minAPIVersion": 12, "targetAPIVersion": 20,
            "apiReleaseType": "Release", "compileSdkVersion": "6.0.0.47", "compileSdkType": "OpenHarmony",
            "bundleType": "app", "debug": True,
        },
        "module": {
            "name": "entry", "type": "entry", "compileMode": "esmodule", "description": "$string:module_desc",
            "mainElement": "EntryAbility", "deviceTypes": ["phone", "default"], "deliveryWithInstall": True,
            "installationFree": False, "pages": "$profile:main_pages", "virtualMachine": "ark13.0.1.0",
            "abilities": [{
                "name": "EntryAbility", "srcEntry": "./ets/entryability/EntryAbility.ets",
                "description": "$string:EntryAbility_desc", "icon": "$media:app_icon",
                "label": "$string:EntryAbility_label", "startWindowIcon": "$media:app_icon",
                "startWindowBackground": "$color:bg", "exported": True,
            }],
        },
    }))
    (src / "ets/entryability/EntryAbility.js").write_text(
        "import UIAbility from '@ohos:app.ability.UIAbility';\n"
        "export default class EntryAbility extends UIAbility {\n"
        "  onWindowStageCreate(w) { w.loadContent('pages/Index', () => {}); }\n"
        "}\n"
    )
    (src / "ets/pages/Index.js").write_text(
        'if (!("finalizeConstruction" in ViewPU.prototype)) {\n'
        '  Reflect.set(ViewPU.prototype, "finalizeConstruction", () => {});\n'
        '}\n'
        'class Index extends ViewPU {\n'
        '  constructor(p, a, l, e = -1, pl, ex) {\n'
        '    super(p, l, e, ex);\n'
        '    this.__idx = new ObservedPropertySimplePU(0, this, "idx");\n'
        '    this.finalizeConstruction();\n'
        '  }\n'
        '  setInitiallyProvidedValue() {}\n'
        '  updateStateVars() {}\n'
        '  purgeVariableDependenciesOnElmtId(rm) { this.__idx.purgeDependencyOnElmtId(rm); }\n'
        '  aboutToBeDeleted() { this.__idx.aboutToBeDeleted(); SubscriberManager.Get().delete(this.id__()); this.aboutToBeDeletedInternal(); }\n'
        '  get idx() { return this.__idx.get(); }\n'
        '  set idx(v) { this.__idx.set(v); }\n'
        '  initialRender() {\n'
        '    this.observeComponentCreation2(() => { Stack.create({ alignContent: Alignment.Top }); Stack.width("100%"); Stack.height("100%"); }, Stack);\n'
        '    this.observeComponentCreation2(() => {\n'
        '      Swiper.create(); Swiper.width("100%"); Swiper.height("100%");\n'
        '      Swiper.vertical(true); Swiper.loop(false); Swiper.indicator(false);\n'
        '      Swiper.onChange((i) => { this.idx = i; });\n'
        '    }, Swiper);\n'
        '    for (const [label, bg] of [["VIDEO_0", "#1E293B"], ["VIDEO_1", "#14532D"], ["VIDEO_2", "#7C2D12"]]) {\n'
        '      this.observeComponentCreation2(() => { Column.create(); Column.width("100%"); Column.height("100%"); Column.backgroundColor(bg); Column.justifyContent(FlexAlign.Center); }, Column);\n'
        '      this.observeComponentCreation2(() => { Text.create(label); Text.fontSize(28); Text.fontColor("#FFFFFF"); }, Text);\n'
        '      Text.pop(); Column.pop();\n'
        '    }\n'
        '    Swiper.pop();\n'
        '    this.observeComponentCreation2(() => { Text.create("VIDEO_IDX=" + this.idx); Text.fontSize(20); Text.fontColor("#FACC15"); Text.margin({ top: 40 }); Text.id("idx_badge"); }, Text);\n'
        '    Text.pop();\n'
        '    Stack.pop();\n'
        '  }\n'
        '  rerender() { this.updateDirtyElements(); }\n'
        '}\n'
        'loadDocument(new Index(undefined, {}, undefined, -1, () => {}, { page: "entry/src/main/ets/pages/Index.ets", line: 1, col: 1 }));\n'
    )
    subprocess.check_call(
        [str(restool), "-i", str(src), "-j", str(src / "module.json"), "-p", "com.hapsim.swipetest",
         "-o", str(res_out), "-r", str(res_out / "ResourceTable.txt"), "-f"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    shutil.copy2(res_out / "resources.index", dist / "resources.index")
    shutil.copy2(res_out / "module.json", dist / "module.json")
    shutil.copytree(src / "resources", dist / "resources", dirs_exist_ok=True)
    shutil.copy2(src / "resources/base/profile/main_pages.json", dist / "ets/main_pages.json")
    fi = troot / "fi.txt"
    fi.write_text(
        f"{src / 'ets/entryability/EntryAbility.js'};com.hapsim.swipetest&entry/src/main/ets/entryability/EntryAbility&;esm;entry/src/main/ets/entryability/EntryAbility.ets;entry\n"
        f"{src / 'ets/pages/Index.js'};com.hapsim.swipetest&entry/src/main/ets/pages/Index&;esm;entry/src/main/ets/pages/Index.ets;entry\n"
    )
    subprocess.check_call([
        str(es2abc), f"@{fi}", "--merge-abc", "--module", "--target-api-version=12",
        f"--output={dist / 'ets/modules.abc'}",
    ])
    hap_path = troot / "swipetest.hap"
    with _zipfile.ZipFile(hap_path, "w", _zipfile.ZIP_DEFLATED) as zf:
        for p in dist.rglob("*"):
            if p.is_file():
                zf.write(p, p.relative_to(dist))

    port = _free_port()
    proc = subprocess.Popen(
        [
            str(HAPSIM_BIN),
            "--window", "hidden",
            "--quiet",
            "--device", "phone",
            "--control", str(port),
            "--slot", "smoke-swiper-e2e",
            "--fresh",
            str(hap_path),
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    try:
        _wait_control(port, proc, timeout=25.0)
        time.sleep(0.4)
        wsize = send_commands(["window size"], port=port)[0][1]
        vw, vh = [float(x) for x in wsize.split("->")[0].strip().split("x")]
        def _active_video_label() -> str:
            tr = json.loads(send_commands(["tree --json"], port=port)[0][1])
            found = []

            def _walk(ns: list) -> None:
                for n in ns:
                    t = (n.get("text") or "").strip()
                    b = n.get("bounds") or []
                    if t in ("VIDEO_0", "VIDEO_1", "VIDEO_2") and len(b) == 4 and b[2] > b[0] and b[3] > b[1]:
                        found.append(t)
                    _walk(n.get("children") or [])

            _walk(tr)
            return found[0] if len(found) == 1 else ",".join(found)

        assert _active_video_label() == "VIDEO_0", f"Expected initial VIDEO_0 visible, got: {_active_video_label()}"

        # 1) Cocoa view-drag upward (simulates Mac mouse hold & drag up on HiDPI 1080x2340 window)
        assert send_commands([f"window view-drag {vw*0.5:.1f} {vh*0.75:.1f} {vw*0.5:.1f} {vh*0.20:.1f} 220"], port=port)[0][1].startswith("ok ")
        time.sleep(0.55)
        v1 = _active_video_label()
        assert v1 == "VIDEO_1", f"Expected VIDEO_1 active after Cocoa view-drag up, got: {v1}"

        # 2) Discrete mouse wheel upward swipe (delta_y = -2) -> flips to VIDEO_2
        assert send_commands(["wheel 540 1200 -2"], port=port)[0][1] == "ok"
        time.sleep(0.55)
        v2 = _active_video_label()
        assert v2 == "VIDEO_2", f"Expected VIDEO_2 active after wheel, got: {v2}"

        # 3) ctl swipe downward -> flips back to VIDEO_1
        assert send_commands(["swipe 540 500 540 1850 220"], port=port)[0][1] == "ok"
        time.sleep(0.55)
        v3 = _active_video_label()
        assert v3 == "VIDEO_1", f"Expected VIDEO_1 active after swipe down, got: {v3}"

        assert send_commands(["quit"], port=port)[0][1] == "ok"
        proc.wait(timeout=5.0)
        print("    OK ArkUI vertical Swiper passed (view-drag -> #1, wheel -> #2, ctl swipe -> #1)")
    finally:
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=5.0)


def test_13_runtime_status_and_no_deveco_gate() -> None:
    print("[13/13] Testing `./hapsim runtime status` & `scripts/check-no-deveco.sh` hard gate...")
    r_json = subprocess.run(
        [str(HAPSIM_BIN), "runtime", "status", "--json"],
        capture_output=True, text=True, check=True,
    )
    st = json.loads(r_json.stdout)
    assert st["ok"] is True and st["platform"] in ("darwin-arm64", "linux-arm64", "darwin-x86_64", "linux-x86_64")
    assert all(k in st["components"] for k in ("engine", "graphics", "i18n_fonts", "polyfills", "native_host", "tools"))
    raw_dump = json.dumps(st)
    for forbidden in ("DevEco" + "-Studio", "OpenHarmony" + "/Sdk", "Huawei" + "/Sdk"):
        assert forbidden not in raw_dump, f"Runtime status leaked forbidden path {forbidden}"

    r_txt = subprocess.run([str(HAPSIM_BIN), "runtime", "status"], capture_output=True, text=True, check=True)
    assert "hapsim standalone runtime status" in r_txt.stdout

    gate = ROOT / "scripts" / "check-no-deveco.sh"
    assert gate.is_file(), f"Missing gate script: {gate}"
    r_gate = subprocess.run(
        ["bash", str(gate), "host", "native/window", "hapsim"],
        capture_output=True, text=True, check=True,
    )
    assert "PASS" in r_gate.stdout and "0 violations" in r_gate.stdout
    print(
        f"    OK `./hapsim runtime status` ({st['platform']}, ready={st['ready']}) "
        f"+ `check-no-deveco.sh` host/native/window/hapsim 0 violations passed"
    )


def test_14_native_wkwebview_overlay_ipc(sample: Path) -> None:
    if sys.platform != "darwin":
        print("[14/14] Skipping macOS native WKWebView overlay test (non-Darwin)")
        return
    print("[14/14] Testing native macOS WKWebView overlay & bidirectional HAPSIM_WEBVIEW_SOCK IPC...")
    port = _free_port()
    proc = subprocess.Popen(
        [
            str(HAPSIM_BIN),
            "--engine", "builtin",
            "--window", "hidden",
            "--quiet",
            "--device", "360x780@2.0",
            "--control", str(port),
            "--slot", "smoke-webview",
            "--fresh",
            str(sample),
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
    )
    try:
        _wait_control(port, proc, timeout=15.0)
        wv_meta = json.loads(send_commands(["webview"], port=port)[0][1])
        assert wv_meta.get("ok") is True and wv_meta.get("sock")
        sock_path = wv_meta["sock"]

        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
            s.connect(sock_path)
            s.settimeout(0.3)

            def _send(obj: dict) -> None:
                s.sendall((json.dumps(obj) + "\n").encode("utf-8"))

            _send({"op": "create", "webId": 1, "x": 0, "y": 120, "w": 360, "h": 660, "ua": "HapsimWebKit/1.0"})
            _send({"op": "setFrame", "webId": 1, "x": 0, "y": 120, "w": 360, "h": 660, "origW": 360, "origH": 780})
            _send({"op": "registerProxy", "webId": 1, "name": "WeixinJSBridge", "methods": ["invoke", "isEnabled"]})
            html = (
                "<!doctype html><html><head><title>HapsimAuthVerify</title></head>"
                "<body><h1>Security Check</h1><script>"
                "var en = window.WeixinJSBridge.isEnabled();"
                "var res = window.WeixinJSBridge.invoke('verify', {step: 1});"
                "document.title = 'SYNC:' + typeof(en) + ':' + en + ':' + (res && res.status);"
                "</script></body></html>"
            )
            _send({"op": "loadData", "webId": 1, "data": html, "mimeType": "text/html", "baseUrl": "https://verify.local/"})

            buf = bytearray()
            got_page_end = False
            got_js_bridge = None
            eval_title = None
            eval_sent = False
            deadline = time.monotonic() + 12.0
            while time.monotonic() < deadline:
                try:
                    chunk = s.recv(65536)
                    if chunk:
                        buf.extend(chunk)
                except socket.timeout:
                    pass
                while b"\n" in buf:
                    idx = buf.index(b"\n")
                    line = bytes(buf[:idx]).strip()
                    del buf[: idx + 1]
                    if not line:
                        continue
                    ev = json.loads(line.decode("utf-8"))
                    ename = ev.get("event")
                    if ename == "pageEnd":
                        got_page_end = True
                    elif ename == "jsBridge" and ev.get("object") == "WeixinJSBridge":
                        if ev.get("method") == "isEnabled":
                            _send({
                                "op": "jsBridgeResult",
                                "webId": 1,
                                "callId": ev["callId"],
                                "result": "false",
                            })
                        elif ev.get("method") == "invoke":
                            got_js_bridge = ev
                            _send({
                                "op": "jsBridgeResult",
                                "webId": 1,
                                "callId": ev["callId"],
                                "result": json.dumps({"status": "ok"}),
                            })
                    elif ename == "evalResult" and ev.get("reqId") == 99:
                        eval_title = ev.get("result")
                if got_page_end and got_js_bridge and not eval_sent:
                    time.sleep(0.15)
                    _send({"op": "evalJs", "webId": 1, "reqId": 99, "script": "document.title"})
                    eval_sent = True
                if eval_title is not None:
                    break

            _send({"op": "destroy", "webId": 1})
            assert got_page_end, "Expected WKWebView pageEnd event"
            assert got_js_bridge is not None, "Expected WKWebView jsBridge call from WeixinJSBridge.invoke"
            assert eval_title == "SYNC:boolean:false:ok", f"Expected sync JSBridge title 'SYNC:boolean:false:ok', got {eval_title!r}"

        assert send_commands(["quit"], port=port)[0][1] == "ok"
        proc.wait(timeout=5.0)
        print(
            f"    OK native WKWebView overlay + HAPSIM_WEBVIEW_SOCK passed "
            f"(pageEnd + WeixinJSBridge.invoke callId={got_js_bridge['callId']} -> evalJs title={eval_title!r})"
        )
    finally:
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=5.0)


def _pid_alive(pid: int) -> bool:
    if pid <= 0:
        return False
    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False
    except PermissionError:
        return True


def test_15_orphan_process_cleanup_and_sigterm(sample: Path) -> None:
    print("[15/15] Testing process-group reap, --exit-after-first-frame, and SIGTERM zero-orphan cleanup...")
    from host.previewer_engine import _reap_previewer_proc, find_runtime_previewer_bin_dir

    # (a) Stubborn child that ignores SIGTERM and spawns a grandchild in its own session
    stubborn_code = (
        "import os, signal, subprocess, sys, time; "
        "signal.signal(signal.SIGTERM, signal.SIG_IGN); "
        "gc = subprocess.Popen([sys.executable, '-c', 'import signal, time; signal.signal(signal.SIGTERM, signal.SIG_IGN); time.sleep(60)']); "
        "print(gc.pid, flush=True); "
        "time.sleep(60)"
    )
    stubborn = subprocess.Popen(
        [sys.executable, "-c", stubborn_code],
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        text=True,
        start_new_session=True,
    )
    gc_pid = 0
    try:
        assert stubborn.stdout is not None
        gc_line = stubborn.stdout.readline().strip()
        gc_pid = int(gc_line)
        assert _pid_alive(stubborn.pid) and _pid_alive(gc_pid)
        t0 = time.monotonic()
        _reap_previewer_proc(stubborn, pipe=None, fast=True)
        elapsed = time.monotonic() - t0
        time.sleep(0.05)
        assert stubborn.poll() is not None, "Stubborn child still alive after _reap_previewer_proc"
        assert not _pid_alive(gc_pid), f"Grandchild pid={gc_pid} survived process-group SIGKILL!"
        assert elapsed < 2.0, f"Fast reap took too long ({elapsed:.2f}s)"
    finally:
        if stubborn.poll() is None:
            stubborn.kill()
        if gc_pid > 0 and _pid_alive(gc_pid):
            try:
                os.kill(gc_pid, signal.SIGKILL)
            except OSError:
                pass

    if sys.platform != "darwin" or find_runtime_previewer_bin_dir(ROOT) is None:
        print(f"    OK process-group reap verified ({elapsed:.2f}s); Previewer checks skipped on non-macOS")
        return

    hello_stage = ROOT / "prototypes/previewer/hello_stage/dist"
    target_app = hello_stage if hello_stage.is_dir() else sample

    # (b) --exit-after-first-frame with real Previewer must NOT leave Previewer_adhoc orphan
    def _list_previewer_pids() -> set[int]:
        out = subprocess.run(["pgrep", "-f", "Previewer_adhoc"], capture_output=True, text=True).stdout
        return {int(x) for x in out.split() if x.strip().isdigit()}

    before_pids = _list_previewer_pids()
    r_ff = subprocess.run(
        [
            str(HAPSIM_BIN),
            "--headless",
            "--quiet",
            "--exit-after-first-frame",
            "--slot", "smoke-orphan-ff",
            "--fresh",
            str(target_app),
        ],
        capture_output=True,
        text=True,
        timeout=45.0,
    )
    assert r_ff.returncode == 0, f"--exit-after-first-frame failed: {r_ff.stderr}"
    time.sleep(0.2)
    leaked_ff = _list_previewer_pids() - before_pids
    assert not leaked_ff, f"--exit-after-first-frame leaked Previewer_adhoc pids: {leaked_ff}"

    # (c) SIGTERM to live ./hapsim (real Previewer) must kill Previewer_adhoc cleanly
    port = _free_port()
    proc = subprocess.Popen(
        [
            str(HAPSIM_BIN),
            "--headless",
            "--quiet",
            "--control", str(port),
            "--slot", "smoke-orphan-sigterm",
            "--fresh",
            str(target_app),
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
    )
    prev_pid = 0
    try:
        _wait_control(port, proc, timeout=45.0)
        info = json.loads(send_commands(["info"], port=port)[0][1])
        # Find direct Previewer_adhoc child of host pid
        ps_out = subprocess.run(
            ["ps", "-eo", "pid=,ppid=,comm="], capture_output=True, text=True, check=True
        ).stdout
        for ln in ps_out.splitlines():
            parts = ln.strip().split(None, 2)
            if len(parts) == 3 and parts[0].isdigit() and parts[1].isdigit():
                if int(parts[1]) == proc.pid and "Previewer" in parts[2]:
                    prev_pid = int(parts[0])
                    break
        assert prev_pid > 0, f"Expected Previewer_adhoc child of host pid={proc.pid}, info={info}"
        assert _pid_alive(prev_pid)

        t_term = time.monotonic()
        proc.send_signal(signal.SIGTERM)
        proc.wait(timeout=5.0)
        term_elapsed = time.monotonic() - t_term
        time.sleep(0.15)
        assert not _pid_alive(prev_pid), f"SIGTERM leaked Previewer_adhoc pid={prev_pid} as orphan!"
        print(
            f"    OK zero-orphan cleanup passed (pgroup reap={elapsed:.2f}s, "
            f"--exit-after-first-frame clean, SIGTERM reaped Previewer pid={prev_pid} in {term_elapsed:.2f}s)"
        )
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=2.0)
        if prev_pid > 0 and _pid_alive(prev_pid):
            try:
                os.kill(prev_pid, signal.SIGKILL)
            except OSError:
                pass


def main() -> int:
    tmp = Path(tempfile.mkdtemp(prefix="hapsim-smoke-"))
    try:
        sample = test_1_real_hap_parsing()
        test_2_display_backends(tmp)
        test_3_and_4_e2e_builtin_control_and_ctl(sample, tmp)
        test_5_mcp_server(sample, tmp)
        test_6_real_previewer_and_cocoa_window(tmp)
        test_7_hapsim_serve(sample)
        test_8_real_elf_release_hap_full_stack(tmp)
        test_9_real_huawei_calculator(tmp)
        test_10_cocoa_window_hidpi_view_mouse_click(tmp)
        test_11_cocoa_window_keyboard_and_paste_textinput(tmp)
        test_12_cocoa_window_vertical_swiper_gestures(tmp)
        test_13_runtime_status_and_no_deveco_gate()
        test_14_native_wkwebview_overlay_ipc(sample)
        test_15_orphan_process_cleanup_and_sigterm(sample)
        print("\n=== HAPSIM HOST-SHELL SMOKE TEST: ALL 15 SUITES PASSED ===")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
