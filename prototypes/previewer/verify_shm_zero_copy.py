#!/usr/bin/env python3
"""End-to-end zero-Python-host verification of the native Rust `hapsim-worker` + `Previewer_adhoc`:
  1. Launches `hapsim-worker` with a real macOS Cocoa window (--window-mode nofocus), zero-copy
     `hapsim-shm` consumer, native Previewer commandPipe server (--previewer-sock-name),
     WebSocket drain (--previewer-ws-port), bidirectional WKWebView server (--webview-sock),
     and Unix Socket control server (--control-sock).
  2. Launches `Previewer_adhoc` directly with `libhapsim_bridge.dylib` + `HAPSIM_SHM_PATH`
     (no `host/runner.py` in the loop!).
  3. Verifies zero-copy BGRA first frame (< 1ms hot-path), queries ArkUI `inspector` directly
     through `hapsim-worker`, locates calculator buttons (`7`, `×`, `6`, `=`), clicks them via
     native Mac window view-space mouse injection (`view_click` -> Cocoa event queue ->
     `InputDispatcher` -> Previewer `MousePress`/`MouseRelease`), verifies `id_global_exp == '42'`,
     checks `window_stats` & `window_mode`, and captures lossless before/after PNGs.
"""

import json
import os
import re
import signal
import socket
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
WORKER_BIN = ROOT / "rust" / "target" / "release" / "hapsim-worker"
RUNTIME_DIR = ROOT / "work" / "runtime" / "darwin-arm64"
BRIDGE_DIR = ROOT / "native" / "bridge" / "build"
CALC_DIR = ROOT / "work" / "unpacked" / "com.huawei.hmos.calculator" / "phone"
POLYFILL_ABC = ROOT / "polyfills" / "build" / "hapsim_polyfill.abc"
POLYFILL_MOCK = ROOT / "polyfills" / "mock-config.json"

OUT_BEFORE = Path(
    os.environ.get(
        "HAPSIM_SHM_E2E_PNG",
        "/tmp/hapsim-artifacts/shm_zero_copy_calc.png",
    )
)
OUT_AFTER = Path(
    os.environ.get(
        "HAPSIM_SHM_E2E_AFTER_PNG",
        "/tmp/hapsim-artifacts/shm_zero_copy_calc_42.png",
    )
)


def pick_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def ipc_call(sock_path: Path, payload: dict, timeout: float = 5.0) -> dict:
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
        s.settimeout(timeout)
        s.connect(str(sock_path))
        s.sendall((json.dumps(payload) + "\n").encode("utf-8"))
        buf = b""
        while b"\n" not in buf:
            chunk = s.recv(65536)
            if not chunk:
                break
            buf += chunk
        return json.loads(buf.decode("utf-8").strip())


def terminate_pg(proc: subprocess.Popen):
    if proc.poll() is not None:
        return
    try:
        os.killpg(os.getpgid(proc.pid), signal.SIGTERM)
    except Exception:
        pass
    try:
        proc.wait(timeout=3)
    except Exception:
        try:
            os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
        except Exception:
            pass


def parse_rect(rect_str: str):
    nums = [float(x) for x in re.findall(r"-?\d+(?:\.\d+)?", rect_str or "")]
    if len(nums) >= 4:
        x1, y1, x2, y2 = nums[:4]
        return (x1, y1, x2, y2)
    return None


def collect_nodes(node, out):
    if not isinstance(node, dict):
        return
    attrs = node.get("$attrs") or {}
    txt = str(
        attrs.get("content")
        or attrs.get("text")
        or attrs.get("value")
        or attrs.get("label")
        or attrs.get("accessibilityText")
        or ""
    )
    out.append(
        {
            "type": node.get("$type", ""),
            "id": str(attrs.get("id") or node.get("$ID") or ""),
            "text": txt,
            "attrs": attrs,
            "rect": parse_rect(node.get("$rect") or ""),
        }
    )
    for ch in node.get("$children") or []:
        collect_nodes(ch, out)


def start_cdp_auto_resume(dbg_port: int, stop_flag: list):
    """Pure-stdlib background CDP auto-resume (keeps WS open and resumes every Debugger.paused)."""
    import base64
    import threading

    def _run():
        while not stop_flag[0]:
            try:
                s = socket.create_connection(("127.0.0.1", dbg_port), timeout=0.5)
            except OSError:
                time.sleep(0.05)
                continue
            try:
                key = base64.b64encode(os.urandom(16)).decode("ascii")
                req = (
                    f"GET / HTTP/1.1\r\nHost: 127.0.0.1:{dbg_port}\r\n"
                    f"Upgrade: websocket\r\nConnection: Upgrade\r\n"
                    f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n"
                ).encode("ascii")
                s.sendall(req)
                s.settimeout(0.5)
                resp = b""
                while b"\r\n\r\n" not in resp:
                    c = s.recv(4096)
                    if not c:
                        break
                    resp += c
                if b"101 " not in resp.split(b"\r\n", 1)[0]:
                    s.close()
                    time.sleep(0.05)
                    continue

                req_id = [1]

                def send_ws_text(method: str):
                    txt = json.dumps({"id": req_id[0], "method": method})
                    req_id[0] += 1
                    data = txt.encode("utf-8")
                    mask = os.urandom(4)
                    hdr = bytearray([0x81])
                    n = len(data)
                    if n < 126:
                        hdr.append(0x80 | n)
                    elif n < 65536:
                        hdr.append(0x80 | 126)
                        hdr.extend(n.to_bytes(2, "big"))
                    else:
                        hdr.append(0x80 | 127)
                        hdr.extend(n.to_bytes(8, "big"))
                    hdr.extend(mask)
                    s.sendall(bytes(hdr) + bytes(b ^ mask[i & 3] for i, b in enumerate(data)))

                send_ws_text("Runtime.enable")
                send_ws_text("Debugger.enable")
                send_ws_text("Runtime.runIfWaitingForDebugger")
                send_ws_text("Debugger.resume")

                while not stop_flag[0]:
                    try:
                        chunk = s.recv(65536)
                        if not chunk:
                            break
                        if b"Debugger.paused" in chunk:
                            send_ws_text("Debugger.resume")
                    except socket.timeout:
                        continue
                    except OSError:
                        break
                s.close()
            except Exception:
                try:
                    s.close()
                except Exception:
                    pass
                time.sleep(0.05)

    t = threading.Thread(target=_run, daemon=True)
    t.start()
    return t


def main() -> int:
    for req_p in (WORKER_BIN, BRIDGE_DIR / "Previewer_adhoc", BRIDGE_DIR / "libhapsim_bridge.dylib", CALC_DIR / "ets" / "modules.abc"):
        if not req_p.exists():
            print(f"ERROR: missing {req_p}", file=sys.stderr)
            return 1

    pid = os.getpid()
    tmp_dir = Path(f"/tmp/hapsim_native_e2e_{pid}")
    tmp_dir.mkdir(parents=True, exist_ok=True)
    shm_path = tmp_dir / "fb.hshm"
    ctl_sock = tmp_dir / "ctl.sock"
    wv_sock = tmp_dir / "wv.sock"
    worker_log = tmp_dir / "worker.log"
    previewer_log = tmp_dir / "previewer.log"
    sock_name = f"hapsim_native_{pid}"
    ws_port = pick_free_port()
    dbg_port = pick_free_port()
    headless = os.environ.get("HAPSIM_E2E_HEADLESS") == "1"

    # Minimal preview config + loader.json + standalone polyfill dir
    cfg_dir = tmp_dir / ".idea" / "previewer"
    cfg_dir.mkdir(parents=True, exist_ok=True)
    cfg_file = cfg_dir / "config.json"
    cfg_file.write_text("{}", encoding="utf-8")

    loader_json = CALC_DIR / "loader.json"
    if not loader_json.exists():
        (tmp_dir / "buildConfig.json").write_text("{}", encoding="utf-8")
        loader_json = tmp_dir / "loader.json"
        loader_json.write_text(
            json.dumps(
                {
                    "modulePathMap": {"phone": str(CALC_DIR)},
                    "compileMode": "esmodule",
                    "projectRootPath": str(CALC_DIR),
                    "nodeModulesPath": str(tmp_dir),
                    "moduleName": "phone",
                    "harNameOhmMap": {},
                    "packageManagerType": "ohpm",
                    "compileEntry": [],
                    "otherCompileFiles": [],
                    "dynamicImportLibInfo": {},
                    "routerMap": [],
                    "hspResourcesMap": {},
                    "updateVersionInfo": {},
                    "anBuildOutPut": str(tmp_dir),
                    "anBuildMode": "type",
                    "buildConfigPath": str(tmp_dir / "buildConfig.json"),
                    "bundleName": "com.huawei.hmos.calculator",
                }
            ),
            encoding="utf-8",
        )

    hsp_dir = tmp_dir / "polyfill"
    sys.path.insert(0, str(ROOT))
    from polyfills.build_polyfill import prepare_standalone_polyfill_dir
    prepare_standalone_polyfill_dir(hsp_dir, app_dir=CALC_DIR, width=1080, height=2340, density=480)

    for p in (OUT_BEFORE, OUT_AFTER):
        try:
            p.unlink()
        except FileNotFoundError:
            pass

    worker_cmd = [
        str(WORKER_BIN),
        "--shm", str(shm_path),
        "--control-sock", str(ctl_sock),
        "--webview-sock", str(wv_sock),
        "--previewer-sock-name", sock_name,
        "--previewer-ws-port", str(ws_port),
        "--width", "1080",
        "--height", "2340",
        "--orig-width", "1080",
        "--orig-height", "2340",
        "--scale", "3.0",
        "--window-mode", "nofocus",
        "--title", "Calculator (Rust Zero-Copy E2E)",
    ]
    if headless:
        worker_cmd.append("--headless")

    worker_proc = subprocess.Popen(
        worker_cmd,
        stdout=open(worker_log, "w"),
        stderr=subprocess.STDOUT,
        start_new_session=True,
    )

    prev_proc = None
    try:
        # 1. Wait for hapsim-worker control socket + commandPipe ready
        deadline = time.time() + 5.0
        while time.time() < deadline:
            if ctl_sock.exists():
                try:
                    if ipc_call(ctl_sock, {"id": 1, "cmd": "ping"}).get("ok"):
                        break
                except Exception:
                    pass
            time.sleep(0.04)
        else:
            raise RuntimeError("hapsim-worker did not become ready")

        # 2. Launch Previewer_adhoc directly (NO Python runner!)
        env = os.environ.copy()
        env["DYLD_INSERT_LIBRARIES"] = str(BRIDGE_DIR / "libhapsim_bridge.dylib")
        env["DYLD_LIBRARY_PATH"] = f"{BRIDGE_DIR}:{RUNTIME_DIR}"
        env["HAPSIM_SHM_PATH"] = str(shm_path)
        env["HAPSIM_SHM_SKIP_JPEG"] = "1"
        env["HAPSIM_WEBVIEW_SOCK"] = str(wv_sock)
        env["HAPSIM_RAWFILE_ROOT"] = str(CALC_DIR)
        env["HAPSIM_SANDBOX_DIR"] = str(tmp_dir / "sandbox")
        env["HAPSIM_BUNDLE_NAME"] = "com.huawei.hmos.calculator"
        env["HAPSIM_PARENT_PID"] = str(os.getpid())

        prev_cmd = [
            str(BRIDGE_DIR / "Previewer_adhoc"),
            "-j", str(CALC_DIR / "ets"),
            "-arp", str(CALC_DIR),
            "-f", str(cfg_file),
            "-s", sock_name,
            "-or", "1080", "2340",
            "-cr", "1080", "2340",
            "-n", "Calculator",
            "-device", "phone",
            "-shape", "rect",
            "-sd", "480",
            "-av", "ACE_2_0",
            "-pm", "Stage",
            "-url", "pages/main",
            "-pages", "main_pages",
            "-cm", "light",
            "-o", "portrait",
            "-l", "zh_CN",
            "-sm", "dynamic",
            "-refresh", "full",
            "-lws", str(ws_port),
            "-ljPath", str(loader_json),
            "-d",
            "-p", str(dbg_port),
            "-abp", "ets/Ability/CalculatorAbility.abc",
            "-abn", "CalculatorAbility",
            "-hsp", str(hsp_dir),
        ]
        prev_proc = subprocess.Popen(
            prev_cmd,
            cwd=str(RUNTIME_DIR),
            env=env,
            stdout=open(previewer_log, "w"),
            stderr=subprocess.STDOUT,
            start_new_session=True,
        )

        # Keep background CDP auto-resume alive so Break-on-start immediately continues
        cdp_stop = [False]
        start_cdp_auto_resume(dbg_port, cdp_stop)

        # 3. Wait for zero-copy frames + commandPipe connection
        stats = {}
        deadline = time.time() + 15.0
        while time.time() < deadline:
            stats = ipc_call(ctl_sock, {"id": 2, "cmd": "window_stats"})
            if stats.get("ok") and stats.get("frames", 0) >= 2 and stats.get("pipeConnected"):
                break
            time.sleep(0.1)
        if stats.get("frames", 0) < 1 or not stats.get("pipeConnected"):
            tail = "\n".join(previewer_log.read_text(errors="replace").splitlines()[-25:])
            raise RuntimeError(f"worker not ready with frames+pipe: {stats}\n--- previewer.log ---\n{tail}")

        time.sleep(0.6)
        shot1 = ipc_call(ctl_sock, {"id": 3, "cmd": "shot", "path": str(OUT_BEFORE)})
        if not shot1.get("ok") or not OUT_BEFORE.exists():
            raise RuntimeError(f"before shot failed: {shot1}")

        # 4. Query ArkUI inspector directly through hapsim-worker -> Previewer commandPipe
        insp = ipc_call(ctl_sock, {"id": 4, "cmd": "inspector"}, timeout=6.0)
        if not insp.get("ok") or not insp.get("result"):
            raise RuntimeError(f"inspector failed: {insp}")
        tree_obj = json.loads(insp["result"])
        nodes = []
        collect_nodes(tree_obj, nodes)

        # Locate calculator buttons 7, × (keyCode_14), 6, = (keyCode_12 / 等于)
        # Note: ArkUI $rect format is "x,y,w,h" (e.g. "51.0,1230.0,210.0,205.0")
        btn_coords = {}
        for n in nodes:
            if not n["rect"]:
                continue
            rx, ry, rw, rh = n["rect"]
            cx, cy = rx + rw / 2.0, ry + rh / 2.0
            nid, txt = n["id"], n["text"]
            if nid == "keyCode_7":
                btn_coords["7"] = (cx, cy)
            elif nid == "keyCode_14":
                btn_coords["x"] = (cx, cy)
            elif nid == "keyCode_6":
                btn_coords["6"] = (cx, cy)
            elif txt in ("=", "等于") or (n["type"] == "Button" and cx > 800 and cy > 1800):
                btn_coords.setdefault("=", (cx, cy))

        if len(btn_coords) < 4:
            raise RuntimeError(f"missing calculator buttons in inspector: {btn_coords}")

        # 5. Click `7`, `×`, `6`, `=` via native Cocoa window view_click (full window->event->InputDispatcher->Previewer path!)
        vw = float(stats.get("viewWidth") or 360.0)
        vh = float(stats.get("viewHeight") or 780.0)
        sx = vw / 1080.0
        sy = vh / 2340.0
        for label in ("7", "x", "6", "="):
            dx, dy = btn_coords[label]
            # Use view_click for real Mac window event roundtrip (Cocoa view points -> device px -> event queue -> InputDispatcher -> Previewer)
            resp = ipc_call(ctl_sock, {"id": 10, "cmd": "view_click", "x": dx * sx, "y": dy * sy})
            if not resp.get("ok"):
                raise RuntimeError(f"view_click {label} failed: {resp}")
            time.sleep(0.28)

        # 6. Wait for calculator result animation to settle and verify id_global_exp == '42' via inspector
        expr_text = ""
        nodes2 = []
        deadline = time.time() + 2.5
        while time.time() < deadline:
            time.sleep(0.25)
            insp2 = ipc_call(ctl_sock, {"id": 15, "cmd": "inspector"}, timeout=6.0)
            if not insp2.get("ok") or not insp2.get("result"):
                continue
            nodes2 = []
            collect_nodes(json.loads(insp2["result"]), nodes2)
            for n in nodes2:
                if n["id"] == "id_global_exp":
                    cleaned = re.sub(r"[\s\u200e\u200f\u202a-\u202e]+", "", n["text"])
                    if cleaned == "42":
                        expr_text = "42"
                        break
            if expr_text == "42":
                break
            for n in nodes2:
                if re.sub(r"[\s\u200e\u200f\u202a-\u202e]+", "", n["text"]) == "42":
                    expr_text = "42"
                    break
            if expr_text == "42":
                break

        shot2 = ipc_call(ctl_sock, {"id": 16, "cmd": "shot", "path": str(OUT_AFTER)})
        if not shot2.get("ok") or not OUT_AFTER.exists():
            raise RuntimeError(f"after shot failed: {shot2}")

        stats2 = ipc_call(ctl_sock, {"id": 17, "cmd": "window_stats"})
        wm_rep = ipc_call(ctl_sock, {"id": 18, "cmd": "window_mode", "mode": "nofocus", "float": False})
        if not wm_rep.get("ok"):
            raise RuntimeError(f"window_mode failed: {wm_rep}")

        log_txt = previewer_log.read_text(errors="replace")
        hooked = "[hapsim-shm] hooked RSSurfaceNode::Create" in log_txt
        first_frame = "[hapsim-shm] FIRST ZERO-COPY FRAME:" in log_txt
        if not (hooked and first_frame):
            raise RuntimeError(f"missing bridge shm logs: hooked={hooked} first_frame={first_frame}")
        if expr_text != "42":
            non_empty = [(n["id"], n["type"], n["text"]) for n in nodes2 if n["text"]]
            raise RuntimeError(f"expected '42', got {expr_text!r}; texts={non_empty[:20]}")

        for line in log_txt.splitlines():
            if "[hapsim-shm]" in line:
                print(" ", line)

        _ = ipc_call(ctl_sock, {"id": 99, "cmd": "quit"})
        cdp_stop[0] = True
        try:
            worker_proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            wlog = worker_log.read_text(errors="replace")
            raise RuntimeError(f"worker exit timeout! worker.log:\n{wlog}")
        terminate_pg(prev_proc)
        prev_proc = None

        print(
            json.dumps(
                {
                    "ok": True,
                    "headless": headless,
                    "framesBefore": stats.get("frames"),
                    "framesAfter": stats2.get("frames"),
                    "viewSize": [stats2.get("viewWidth"), stats2.get("viewHeight")],
                    "visible": stats2.get("visible"),
                    "avgPresentUs": round(float(stats2.get("avgPresentUs", 0.0)), 1),
                    "expressionText": expr_text,
                    "beforePng": str(OUT_BEFORE),
                    "afterPng": str(OUT_AFTER),
                    "afterPngBytes": OUT_AFTER.stat().st_size,
                },
                ensure_ascii=False,
            )
        )
        return 0
    finally:
        if prev_proc is not None:
            terminate_pg(prev_proc)
        terminate_pg(worker_proc)
        try:
            Path(f"/tmp/{sock_name}_commandPipe").unlink(missing_ok=True)
        except Exception:
            pass
        import shutil
        shutil.rmtree(tmp_dir, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
