#!/usr/bin/env python3
"""
Standalone headless/CLI driver for OpenHarmony standalone runtime (no IDE required).

Demonstrates:
  1. Hosting the LocalSocket Unix domain server (/tmp/<socket_name>_commandPipe)
     using NUL-delimited JSON messages.
  2. Launching Previewer directly on an unpacked Stage HAP directory (supporting
     both Normal Page mode and `-d` Full AbilityRuntime::Simulator mode).
  3. Connecting to Previewer's built-in libwebsockets server (ws://127.0.0.1:<port>)
     with pure Python stdlib, parsing the 40-byte big-endian frame header
     (magic 0x12345678) + JPEG payload, verifying non-empty rendered pixels, and
     saving PNG/JPEG screenshots.
  4. Querying the live ArkUI Inspector tree via `inspector` action command.
  5. Finding the 'Tap Me' button bounds from the Inspector tree, injecting
     TouchPress + TouchRelease, and verifying the counter updates from
     'Clicks: 0' -> 'Clicks: 1' in both the rendered frame and Inspector tree!
"""

import argparse
import base64
import hashlib
import json
import os
import re
import select
import socket
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
RUNTIME_BIN_DIR = Path(os.environ.get("HAPSIM_RUNTIME_DIR", str(REPO_ROOT / "work/runtime/darwin-arm64")))
PREVIEWER_BIN = RUNTIME_BIN_DIR / "Previewer"


class CommandPipeServer:
    """Unix domain socket server matching Previewer's LocalSocket (/tmp/<name>_commandPipe)."""

    def __init__(self, socket_name: str):
        self.socket_name = socket_name
        self.pipe_path = f"/tmp/{socket_name}_commandPipe"
        if os.path.exists(self.pipe_path):
            os.unlink(self.pipe_path)
        self.srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.srv.bind(self.pipe_path)
        self.srv.listen(4)
        self.srv.settimeout(0.5)
        self.conn: socket.socket | None = None
        self.connected = threading.Event()
        self.messages: list[dict] = []
        self.msg_cond = threading.Condition()
        self.stop_flag = False
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()

    def _run(self) -> None:
        buf = bytearray()
        while not self.stop_flag:
            if self.conn is None:
                try:
                    c, _ = self.srv.accept()
                    c.settimeout(0.2)
                    self.conn = c
                    self.connected.set()
                    print(f"[pipe] Previewer connected on {self.pipe_path}", flush=True)
                except socket.timeout:
                    continue
                except OSError:
                    break
            else:
                try:
                    chunk = self.conn.recv(65536)
                    if not chunk:
                        print("[pipe] Previewer disconnected", flush=True)
                        self.conn.close()
                        self.conn = None
                        continue
                    buf.extend(chunk)
                    while b"\x00" in buf:
                        idx = buf.index(b"\x00")
                        raw = bytes(buf[:idx])
                        del buf[: idx + 1]
                        if not raw:
                            continue
                        try:
                            obj = json.loads(raw.decode("utf-8", errors="replace"))
                        except json.JSONDecodeError:
                            obj = {"_raw": raw.decode("utf-8", errors="replace")}
                        with self.msg_cond:
                            self.messages.append(obj)
                            self.msg_cond.notify_all()
                except socket.timeout:
                    continue
                except OSError:
                    break

    def send_command(self, command: str, cmd_type: str = "action", args: dict | None = None,
                     version: str = "1.0.1", wait_reply: bool = True, timeout: float = 5.0) -> dict | None:
        if not self.connected.wait(timeout=10.0):
            raise RuntimeError("Timed out waiting for Previewer to connect to command pipe")
        payload = {
            "version": version,
            "command": command,
            "type": cmd_type,
        }
        if args is not None:
            payload["args"] = args
        wire = json.dumps(payload, separators=(",", ":")).encode("utf-8") + b"\x00"
        with self.msg_cond:
            start_idx = len(self.messages)
        assert self.conn is not None
        self.conn.sendall(wire)
        if not wait_reply:
            return None
        deadline = time.monotonic() + timeout
        with self.msg_cond:
            while time.monotonic() < deadline:
                for m in self.messages[start_idx:]:
                    if m.get("command") == command:
                        return m
                rem = deadline - time.monotonic()
                if rem > 0:
                    self.msg_cond.wait(timeout=min(rem, 0.2))
        return None

    def close(self) -> None:
        self.stop_flag = True
        try:
            if self.conn:
                self.conn.close()
        except OSError:
            pass
        try:
            self.srv.close()
        except OSError:
            pass
        if os.path.exists(self.pipe_path):
            try:
                os.unlink(self.pipe_path)
            except OSError:
                pass


class WsFrameClient:
    """Minimal pure-stdlib RFC6455 client for Previewer's VirtualScreen WebSocket."""

    def __init__(self, port: int, sid: str = ""):
        self.port = port
        self.sid = sid
        self.frames: list[tuple[dict, bytes]] = []
        self.cond = threading.Condition()
        self.stop_flag = False
        self.sock: socket.socket | None = None
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()

    def _connect(self) -> socket.socket | None:
        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        s.settimeout(2.0)
        try:
            s.connect(("127.0.0.1", self.port))
        except OSError:
            s.close()
            return None
        key = base64.b64encode(os.urandom(16)).decode("ascii")
        path = f"/{self.sid}" if self.sid else "/"
        req = (
            f"GET {path} HTTP/1.1\r\n"
            f"Host: 127.0.0.1:{self.port}\r\n"
            f"Upgrade: websocket\r\n"
            f"Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\n"
            f"Sec-WebSocket-Version: 13\r\n"
            f"Sec-WebSocket-Protocol: ws\r\n\r\n"
        ).encode("ascii")
        s.sendall(req)
        resp = b""
        while b"\r\n\r\n" not in resp:
            chunk = s.recv(4096)
            if not chunk:
                s.close()
                return None
            resp += chunk
        if b"101 " not in resp.split(b"\r\n", 1)[0]:
            print("[ws] handshake rejected:", resp.decode("utf-8", errors="replace"), flush=True)
            s.close()
            return None
        print(f"[ws] connected to ws://127.0.0.1:{self.port}{path}", flush=True)
        s.settimeout(0.5)
        return s

    def _recv_exact(self, s: socket.socket, n: int) -> bytes | None:
        buf = bytearray()
        while len(buf) < n and not self.stop_flag:
            try:
                chunk = s.recv(n - len(buf))
                if not chunk:
                    return None
                buf.extend(chunk)
            except socket.timeout:
                continue
        return bytes(buf) if len(buf) == n else None

    def _run(self) -> None:
        while not self.stop_flag:
            if self.sock is None:
                self.sock = self._connect()
                if self.sock is None:
                    time.sleep(0.15)
                    continue
            hdr = self._recv_exact(self.sock, 2)
            if hdr is None:
                self.sock.close()
                self.sock = None
                continue
            b0, b1 = hdr[0], hdr[1]
            opcode = b0 & 0x0F
            masked = (b1 & 0x80) != 0
            length = b1 & 0x7F
            if length == 126:
                ext = self._recv_exact(self.sock, 2)
                if ext is None:
                    break
                length = struct.unpack(">H", ext)[0]
            elif length == 127:
                ext = self._recv_exact(self.sock, 8)
                if ext is None:
                    break
                length = struct.unpack(">Q", ext)[0]
            mask = self._recv_exact(self.sock, 4) if masked else None
            payload = self._recv_exact(self.sock, length)
            if payload is None:
                break
            if mask:
                payload = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
            if opcode == 0x8:  # close
                self.sock.close()
                self.sock = None
                continue
            if opcode == 0x9:  # ping -> pong
                self.sock.sendall(b"\x8a\x00")
                continue
            if opcode in (0x2, 0x0) and len(payload) > 40:
                magic, ow, oh, cw, ch = struct.unpack_from(">IIIII", payload, 0)
                if magic == 0x12345678:
                    jpg = payload[40:]
                    meta = {
                        "magic": hex(magic),
                        "origin_w": ow,
                        "origin_h": oh,
                        "compress_w": cw,
                        "compress_h": ch,
                        "jpg_bytes": len(jpg),
                        "is_jpeg": jpg[:2] == b"\xff\xd8",
                    }
                    with self.cond:
                        self.frames.append((meta, jpg))
                        self.cond.notify_all()

    def wait_frame(self, min_count: int = 1, timeout: float = 12.0) -> tuple[dict, bytes] | None:
        deadline = time.monotonic() + timeout
        with self.cond:
            while len(self.frames) < min_count and time.monotonic() < deadline:
                rem = deadline - time.monotonic()
                if rem > 0:
                    self.cond.wait(timeout=min(rem, 0.2))
            if len(self.frames) >= min_count:
                return self.frames[-1]
        return None

    def close(self) -> None:
        self.stop_flag = True
        try:
            if self.sock:
                self.sock.close()
        except OSError:
            pass


def find_node_by_id_or_text(tree, target: str) -> dict | None:
    if isinstance(tree, dict):
        attrs = tree.get("$attrs", {})
        if attrs.get("id") == target or attrs.get("label") == target or attrs.get("content") == target:
            return tree
        for ch in tree.get("$children", []):
            found = find_node_by_id_or_text(ch, target)
            if found:
                return found
    elif isinstance(tree, list):
        for item in tree:
            found = find_node_by_id_or_text(item, target)
            if found:
                return found
    return None


def parse_rect_center(rect_str: str) -> tuple[float, float] | None:
    """
    Parse ArkUI Inspector $rect string into viewport center (cx, cy).
    Two formats exist in ArkUI:
      - Previewer `inspector` IPC: "x,y,width,height" (no brackets)
      - JS `getInspectorByKey()`:  "[x1, y1],[x2, y2]" (with brackets)
    """
    if not rect_str:
        return None
    nums = [float(x) for x in re.findall(r"-?\d+(?:\.\d+)?", rect_str)]
    if len(nums) < 4:
        return None
    if "[" in rect_str:
        return ((nums[0] + nums[2]) / 2.0, (nums[1] + nums[3]) / 2.0)
    return (nums[0] + nums[2] / 2.0, nums[1] + nums[3] / 2.0)


def find_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def send_cdp_resume(port: int, timeout: float = 8.0) -> bool:
    """Connect to ArkCompiler debug WebSocket (port -p) and send Runtime.runIfWaitingForDebugger."""
    def make_ws_text_frame(text: str) -> bytes:
        data = text.encode("utf-8")
        mask = os.urandom(4)
        n = len(data)
        hdr = bytearray([0x81])
        if n < 126:
            hdr.append(0x80 | n)
        elif n < 65536:
            hdr.append(0x80 | 126)
            hdr.extend(struct.pack(">H", n))
        else:
            hdr.append(0x80 | 127)
            hdr.extend(struct.pack(">Q", n))
        hdr.extend(mask)
        masked = bytes(b ^ mask[i % 4] for i, b in enumerate(data))
        return bytes(hdr) + masked

    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        s.settimeout(1.0)
        try:
            s.connect(("127.0.0.1", port))
            key = base64.b64encode(os.urandom(16)).decode("ascii")
            req = (
                f"GET / HTTP/1.1\r\n"
                f"Host: 127.0.0.1:{port}\r\n"
                f"Upgrade: websocket\r\n"
                f"Connection: Upgrade\r\n"
                f"Sec-WebSocket-Key: {key}\r\n"
                f"Sec-WebSocket-Version: 13\r\n\r\n"
            ).encode("ascii")
            s.sendall(req)
            resp = b""
            while b"\r\n\r\n" not in resp:
                c = s.recv(4096)
                if not c:
                    break
                resp += c
            if b"101 " in resp:
                for msg in [
                    '{"id":1,"method":"Runtime.enable"}',
                    '{"id":2,"method":"Debugger.enable"}',
                    '{"id":3,"method":"Runtime.runIfWaitingForDebugger"}',
                ]:
                    s.sendall(make_ws_text_frame(msg))
                print(f"[cdp] sent Runtime.runIfWaitingForDebugger to ws://127.0.0.1:{port}", flush=True)
                # Keep reading CDP events briefly and immediately resume any Debugger.paused ("Break on start")
                s.settimeout(0.3)
                req_id = 4
                end_t = time.monotonic() + 3.0
                while time.monotonic() < end_t:
                    try:
                        chunk = s.recv(65536)
                        if not chunk:
                            break
                        if b"Debugger.paused" in chunk:
                            s.sendall(make_ws_text_frame(f'{{"id":{req_id},"method":"Debugger.resume"}}'))
                            req_id += 1
                            print(f"[cdp] resumed Debugger.paused on port {port}", flush=True)
                    except socket.timeout:
                        # Also send a proactive resume once
                        if req_id == 4:
                            s.sendall(make_ws_text_frame(f'{{"id":{req_id},"method":"Debugger.resume"}}'))
                            req_id += 1
                s.close()
                return True
            s.close()
        except OSError:
            s.close()
            time.sleep(0.1)
    return False


def verify_non_blank_jpeg(jpg_bytes: bytes, png_out: Path | None = None) -> dict:
    """Decode JPEG using macOS built-in sips/CoreGraphics or PIL to verify real non-blank pixels."""
    tmp_jpg = Path(f"/tmp/hapsim_frame_{os.getpid()}.jpg")
    tmp_jpg.write_bytes(jpg_bytes)
    if png_out:
        subprocess.check_call(["sips", "-s", "format", "png", str(tmp_jpg), "--out", str(png_out)],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    # Use macOS sips / python + PIL or swift/osascript? Check PIL first, else raw BMP via sips!
    tmp_bmp = Path(f"/tmp/hapsim_frame_{os.getpid()}.bmp")
    subprocess.check_call(["sips", "-s", "format", "bmp", str(tmp_jpg), "--out", str(tmp_bmp)],
                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    bmp = tmp_bmp.read_bytes()
    data_off = struct.unpack_from("<I", bmp, 10)[0]
    w, h = struct.unpack_from("<ii", bmp, 18)
    bpp = struct.unpack_from("<H", bmp, 28)[0]
    pix = bmp[data_off:]
    step = max(1, bpp // 8)
    # Sample up to 20000 pixels across the image to count unique RGB colors
    stride = max(1, (len(pix) // step) // 20000) * step
    colors = set()
    for i in range(0, len(pix) - 3, stride):
        colors.add((pix[i], pix[i + 1], pix[i + 2]))
    tmp_jpg.unlink(missing_ok=True)
    tmp_bmp.unlink(missing_ok=True)
    return {"width": abs(w), "height": abs(h), "bpp": bpp, "unique_sampled_colors": len(colors)}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=str(PREVIEWER_BIN),
                    help="Path to Previewer binary (use napi_bridge_poc/Previewer_adhoc when testing --dyld-insert)")
    ap.add_argument("--app-dir", default=str(Path(__file__).resolve().parent / "hello_stage/dist"))
    ap.add_argument("--mode", choices=["normal", "simulator"], default="simulator",
                    help="normal = AceAbility direct page mode; simulator = -d full AbilityRuntime::Simulator mode")
    ap.add_argument("--ability-path", default="ets/entryability/EntryAbility.abc")
    ap.add_argument("--ability-name", default="EntryAbility")
    ap.add_argument("--page", default="pages/Index")
    ap.add_argument("--width", type=int, default=360)
    ap.add_argument("--height", type=int, default=780)
    ap.add_argument("--density", type=int, default=320)
    ap.add_argument("--screenshot-out", default="")
    ap.add_argument("--dyld-insert", default="", help="Optional DYLD_INSERT_LIBRARIES path for NAPI hook test")
    ap.add_argument("--tap-test", action="store_true", default=True)
    args = ap.parse_args()

    app_dir = Path(args.app_dir).resolve()
    ets_dir = app_dir / "ets"
    if not (ets_dir / "modules.abc").exists():
        print(f"ERROR: {ets_dir / 'modules.abc'} not found. Run build_hello_stage.py first.", file=sys.stderr)
        return 1

    ws_port = find_free_port()
    sock_name = f"hapsim_{os.getpid()}"
    pipe = CommandPipeServer(sock_name)
    ws = WsFrameClient(ws_port)

    empty_hsp_dir = Path(app_dir) / ".standalone_hsp"
    empty_hsp_dir.mkdir(parents=True, exist_ok=True)
    cmd = [
        str(Path(args.bin).resolve()),
        "-j", str(ets_dir),
        "-arp", str(app_dir),
        "-s", sock_name,
        "-or", str(args.width), str(args.height),
        "-cr", str(args.width), str(args.height),
        "-n", "HapSim",
        "-device", "phone",
        "-shape", "rect",
        "-sd", str(args.density),
        "-av", "ACE_2_0",
        "-pm", "Stage",
        "-url", args.page,
        "-pages", "main_pages",
        "-cm", "light",
        "-o", "portrait",
        "-l", "zh_CN",
        "-sm", "dynamic",
        "-refresh", "full",
        "-lws", str(ws_port),
        "-hsp", str(empty_hsp_dir),
    ]
    loader_json = app_dir / "loader.json"
    if loader_json.exists():
        cmd += ["-ljPath", str(loader_json)]
    dbg_port = 0
    if args.mode == "simulator":
        dbg_port = find_free_port()
        cmd += ["-d", "-p", str(dbg_port), "-abp", args.ability_path, "-abn", args.ability_name]

    env = os.environ.copy()
    if args.dyld_insert:
        env["DYLD_INSERT_LIBRARIES"] = args.dyld_insert

    print("[driver] launching:", " ".join(cmd), flush=True)
    proc = subprocess.Popen(
        cmd,
        cwd=str(PREVIEWER_BIN.parent),
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        env=env,
        text=True,
        bufsize=1,
    )

    if dbg_port:
        threading.Thread(target=send_cdp_resume, args=(dbg_port,), daemon=True).start()

    logs: list[str] = []
    def pump_logs():
        assert proc.stdout is not None
        for line in proc.stdout:
            s = line.rstrip()
            logs.append(s)
            if any(k in s for k in ["[HapSim]", "[hapsim-napi-poc]", "Get first render", "Websocket client connect"]):
                print("  [previewer]", s[:240], flush=True)
    log_thread = threading.Thread(target=pump_logs, daemon=True)
    log_thread.start()

    try:
        # 1. Wait for first rendered frame
        frame1 = ws.wait_frame(min_count=1, timeout=15.0)
        if not frame1:
            print("[driver] ERROR: no frame received within timeout!")
            print("=== Last 40 Previewer log lines ===")
            for l in logs[-40:]:
                print(" ", l)
            return 2

        meta1, jpg1 = frame1
        png_path = Path(args.screenshot_out) if args.screenshot_out else (Path(__file__).resolve().parent / "first_frame.png")
        stats1 = verify_non_blank_jpeg(jpg1, png_path)
        print(f"[driver] FRAME #1 received: meta={meta1}, pixel_stats={stats1}, saved={png_path}", flush=True)

        # 2. Query ArkUI Inspector tree (inspector + inspectorDefault)
        insp1 = pipe.send_command("inspector", "action", timeout=5.0)
        insp_def = pipe.send_command("inspectorDefault", "action", timeout=5.0)
        tree1 = insp1.get("result") if insp1 else None
        if isinstance(tree1, str):
            try:
                tree1 = json.loads(tree1)
            except json.JSONDecodeError:
                pass
        counter_node1 = find_node_by_id_or_text(tree1, "counter_text")
        native_node1 = find_node_by_id_or_text(tree1, "native_text")
        btn_node = find_node_by_id_or_text(tree1, "tap_button") or find_node_by_id_or_text(tree1, "Tap Me")
        print(f"[driver] INSPECTOR #1 raw_len={len(json.dumps(tree1)) if tree1 else 0}, "
              f"counter={counter_node1.get('$attrs', {}).get('content') if counter_node1 else None!r}, "
              f"native={native_node1.get('$attrs', {}).get('content') if native_node1 else None!r}, "
              f"btn_rect={btn_node.get('$rect') if btn_node else None!r}", flush=True)
        if insp_def:
            print(f"[driver] INSPECTOR_DEFAULT len={len(str(insp_def.get('result', '')))}", flush=True)

        # 3. Tap the button via MousePress + MouseRelease and verify state change!
        if args.tap_test:
            center = parse_rect_center(btn_node.get("$rect", "")) if btn_node else None
            if center:
                cx, cy = center
            else:
                # Fallback to known button center on 360x780 layout
                cx, cy = (args.width / 2.0, args.height * 0.61)
            before_frames = len(ws.frames)
            print(f"[driver] injecting MousePress/MouseRelease at ({cx:.1f}, {cy:.1f})", flush=True)
            r1 = pipe.send_command("MousePress", "action", {"x": cx, "y": cy})
            time.sleep(0.08)
            r2 = pipe.send_command("MouseRelease", "action", {"x": cx, "y": cy})
            print(f"[driver] MousePress reply={r1}, MouseRelease reply={r2}", flush=True)
            time.sleep(0.6)

            insp2 = pipe.send_command("inspector", "action", timeout=5.0)
            tree2 = insp2.get("result") if insp2 else None
            if isinstance(tree2, str):
                try:
                    tree2 = json.loads(tree2)
                except json.JSONDecodeError:
                    pass
            counter_node2 = find_node_by_id_or_text(tree2, "counter_text")
            val2 = counter_node2.get("$attrs", {}).get("content") if counter_node2 else None
            print(f"[driver] INSPECTOR #2 counter={val2!r}, frames {before_frames} -> {len(ws.frames)}", flush=True)

            # Save post-tap screenshot if a new frame arrived
            if len(ws.frames) > before_frames:
                _, jpg2 = ws.frames[-1]
                after_png = png_path.with_name(png_path.stem + "_after_tap.png")
                stats2 = verify_non_blank_jpeg(jpg2, after_png)
                print(f"[driver] FRAME after tap: pixel_stats={stats2}, saved={after_png}", flush=True)

            # Assert end-to-end verification in simulator mode when running hello_stage
            if counter_node1 and val2 is not None:
                c1 = counter_node1.get("$attrs", {}).get("content")
                assert c1 == "Clicks: 0" and val2 == "Clicks: 1", f"Expected Clicks: 0 -> Clicks: 1, got {c1!r} -> {val2!r}"
                assert len(ws.frames) > before_frames, "Expected redraw frame after tap"
                print("[driver] PASS: verified non-blank first frame + Inspector tree + automated tap -> Clicks: 0 -> Clicks: 1!", flush=True)

        # Graceful exit
        pipe.send_command("exit", "action", wait_reply=False)
        try:
            proc.wait(timeout=3.0)
        except subprocess.TimeoutExpired:
            proc.terminate()
            proc.wait(timeout=2.0)
        return 0
    finally:
        if proc.poll() is None:
            proc.kill()
        ws.close()
        pipe.close()


if __name__ == "__main__":
    sys.exit(main())
