#!/usr/bin/env python3
"""Linux ARM64 headless frame-stream & browser touch bridge for hapsim (aligned with `apksim serve`).

Reads frames from hapsim's HFB1 shared framebuffer file (`--shm-out`) or falls back to
the host ControlServer (`shot`), streams live frames to any browser (pure-stdlib zero-dep
PNG / optional MJPEG), and injects browser pointer/drag/wheel/keyboard/control actions
back into `host/control_server.py` (TCP or Unix domain socket).

Examples:
  # 1. Start hapsim host headless with HFB1 SHM output & control channel:
  python3 -m host.runner app.hap --headless --control 7400 --shm-out /tmp/hapsim.hfb1

  # 2. Start the browser preview & touch bridge:
  python3 linux/web_bridge.py --port 8080 --control-port 7400 --shm-file /tmp/hapsim.hfb1

  # Security: binding non-loopback (0.0.0.0) requires `--token` or `--allow-insecure-remote`.
"""

from __future__ import annotations

import argparse
import json
import os
import secrets
import socket
import struct
import sys
import tempfile
import threading
import time
import urllib.parse
import zlib
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any, Dict, Optional, Tuple

HFB1_MAGIC = b"HFB1"
HFB1_HDR_FMT = "<4sIQIIII"
HFB1_HDR_SIZE = struct.calcsize(HFB1_HDR_FMT)
assert HFB1_HDR_SIZE == 32


# ---------------------------------------------------------------- Pure-stdlib PNG encoder

def _png_chunk(tag: bytes, payload: bytes) -> bytes:
    crc = zlib.crc32(tag)
    crc = zlib.crc32(payload, crc) & 0xFFFFFFFF
    return struct.pack(">I", len(payload)) + tag + payload + struct.pack(">I", crc)


def bgra_to_png(bgra: bytes, width: int, height: int, stride: int = 0) -> bytes:
    row_bytes = width * 4
    stride = stride or row_bytes
    raw = bytearray((row_bytes + 1) * height)
    dst = 0
    for y in range(height):
        raw[dst] = 0
        dst += 1
        src_off = y * stride
        row = bgra[src_off : src_off + row_bytes]
        rgba = bytearray(row)
        rgba[0::4] = row[2::4]
        rgba[2::4] = row[0::4]
        raw[dst : dst + row_bytes] = rgba
        dst += row_bytes
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    idat = zlib.compress(bytes(raw), level=3)
    return b"\x89PNG\r\n\x1a\n" + _png_chunk(b"IHDR", ihdr) + _png_chunk(b"IDAT", idat) + _png_chunk(b"IEND", b"")


# ---------------------------------------------------------------- HFB1 Shared Framebuffer Reader

class Hfb1Reader:
    """Reads atomic HFB1 BGRA frames written by host/window_bridge.py or libhapsim_linux_display.so."""

    def __init__(self, shm_path: Optional[str]):
        self.path = Path(shm_path).expanduser().resolve() if shm_path else None
        self._lock = threading.Lock()
        self._cached_seq: int = -1
        self._cached_png: bytes = b""
        self._cached_meta: Dict[str, Any] = {"seq": 0, "width": 0, "height": 0, "format": "BGRA"}

    def read_latest_png(self) -> Tuple[Optional[bytes], Dict[str, Any]]:
        if self.path is None or not self.path.is_file():
            return (None, self._cached_meta)
        try:
            data = self.path.read_bytes()
        except OSError:
            return (None, self._cached_meta)
        if len(data) < HFB1_HDR_SIZE:
            return (None, self._cached_meta)
        magic, ver, seq, w, h, stride, fmt = struct.unpack_from(HFB1_HDR_FMT, data, 0)
        if magic != HFB1_MAGIC or ver != 1 or w == 0 or h == 0 or stride < w * 4:
            return (None, self._cached_meta)
        need = HFB1_HDR_SIZE + stride * h
        if len(data) < need:
            return (None, self._cached_meta)

        with self._lock:
            if seq == self._cached_seq and self._cached_png:
                return (self._cached_png, dict(self._cached_meta))
            px = data[HFB1_HDR_SIZE : HFB1_HDR_SIZE + stride * h]
            png = bgra_to_png(px, w, h, stride)
            self._cached_seq = int(seq)
            self._cached_png = png
            self._cached_meta = {
                "seq": int(seq),
                "width": int(w),
                "height": int(h),
                "stride": int(stride),
                "format": "BGRA" if fmt == 0x42475241 else hex(fmt),
                "source": "hfb1-shm",
            }
            return (png, dict(self._cached_meta))

    def current_seq(self) -> int:
        if self.path is None or not self.path.is_file():
            return self._cached_seq
        try:
            with open(self.path, "rb") as f:
                hdr = f.read(HFB1_HDR_SIZE)
            if len(hdr) == HFB1_HDR_SIZE:
                magic, ver, seq, *_ = struct.unpack(HFB1_HDR_FMT, hdr)
                if magic == HFB1_MAGIC and ver == 1:
                    return int(seq)
        except OSError:
            pass
        return self._cached_seq


# ---------------------------------------------------------------- Control Channel Client

class ControlClient:
    """Thread-safe line-protocol client for host/control_server.py (TCP or Unix socket)."""

    def __init__(self, host: str = "127.0.0.1", port: Optional[int] = None, unix_path: Optional[str] = None):
        self.host = host
        self.port = port
        self.unix_path = unix_path
        self._lock = threading.Lock()

    def send(self, command: str, timeout: float = 5.0) -> str:
        line = command.replace("\r", " ").replace("\n", " ").strip()
        if not line:
            return "error: empty command"
        with self._lock:
            sock: Optional[socket.socket] = None
            try:
                if self.unix_path:
                    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                    sock.settimeout(timeout)
                    sock.connect(self.unix_path)
                elif self.port:
                    sock = socket.create_connection((self.host, self.port), timeout=timeout)
                    sock.settimeout(timeout)
                else:
                    return "error: control channel not configured"
                sock.sendall((line + "\n").encode("utf-8"))
                chunks = []
                while True:
                    b = sock.recv(4096)
                    if not b:
                        break
                    chunks.append(b)
                    if b"\n" in b:
                        break
                return b"".join(chunks).decode("utf-8", errors="replace").splitlines()[0] if chunks else ""
            except OSError as e:
                return f"error: control connect failed: {e}"
            finally:
                if sock is not None:
                    try:
                        sock.close()
                    except OSError:
                        pass


# ---------------------------------------------------------------- Self-contained HTML/JS UI

_HTML_PAGE = r"""<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8" />
<meta name="viewport" content="width=device-width,initial-scale=1" />
<title>hapsim — Linux ARM64 Live Preview</title>
<style>
  :root { --bg:#0f172a; --panel:#1e293b; --border:#334155; --text:#f1f5f9; --muted:#94a3b8; --accent:#38bdf8; }
  * { box-sizing:border-box; }
  body { margin:0; font-family:ui-sans-serif,system-ui,-apple-system,sans-serif; background:var(--bg); color:var(--text); }
  .layout { display:flex; gap:18px; padding:16px; min-height:100vh; align-items:flex-start; justify-content:center; flex-wrap:wrap; }
  .stage { background:#020617; border:2px solid var(--border); border-radius:20px; padding:10px; box-shadow:0 20px 50px rgba(0,0,0,.45); }
  #screen { display:block; max-height:86vh; max-width:92vw; border-radius:12px; cursor:crosshair; user-select:none; -webkit-user-drag:none; background:#111827; }
  .panel { width:340px; max-width:95vw; background:var(--panel); border:1px solid var(--border); border-radius:14px; padding:14px; display:flex; flex-direction:column; gap:12px; }
  h1 { font-size:15px; margin:0; display:flex; justify-content:space-between; align-items:center; }
  .badge { font-size:11px; padding:2px 8px; border-radius:999px; background:#0ea5e922; color:var(--accent); border:1px solid #0ea5e955; }
  .row { display:flex; gap:8px; flex-wrap:wrap; }
  button { background:#334155; color:var(--text); border:1px solid #475569; border-radius:8px; padding:7px 10px; font-size:12px; cursor:pointer; flex:1; }
  button:hover { background:#475569; border-color:var(--accent); }
  input[type=text] { flex:1; background:#0f172a; color:var(--text); border:1px solid var(--border); border-radius:8px; padding:7px 10px; font-size:12px; }
  pre { margin:0; background:#0f172a; border:1px solid var(--border); border-radius:8px; padding:8px; font-size:11px; max-height:220px; overflow:auto; color:#cbd5e1; white-space:pre-wrap; word-break:break-all; }
  .meta { font-size:12px; color:var(--muted); display:grid; grid-template-columns:1fr 1fr; gap:4px; }
</style>
</head>
<body>
<div class="layout">
  <div class="stage">
    <img id="screen" alt="hapsim framebuffer" draggable="false" />
  </div>
  <div class="panel">
    <h1><span>hapsim Linux ARM64</span><span id="status" class="badge">connecting</span></h1>
    <div class="meta">
      <div>Frame: <b id="m-seq">0</b></div>
      <div>Size: <b id="m-size">-</b></div>
      <div>FPS: <b id="m-fps">0</b></div>
      <div>Latency: <b id="m-lat">-</b></div>
    </div>
    <div class="row">
      <button onclick="sendAction({action:'back'})">Back</button>
      <button onclick="sendAction({action:'home'})">Home</button>
      <button onclick="sendAction({action:'rotate'})">Rotate</button>
      <button onclick="toggleTheme()">Theme</button>
    </div>
    <div class="row">
      <input id="txt" type="text" placeholder="Type text and press Enter..." onkeydown="if(event.key==='Enter')sendText()" />
      <button style="flex:0 0 auto" onclick="sendText()">Send</button>
    </div>
    <div class="row">
      <button onclick="refreshTree()">UI Tree</button>
      <button onclick="refreshLogs()">Logs</button>
      <button onclick="downloadShot()">PNG</button>
    </div>
    <pre id="out">Ready. Click or drag on screen to inject touch/swipe.</pre>
  </div>
</div>
<script>
const TOKEN = new URLSearchParams(location.search).get('token') || '';
const img = document.getElementById('screen');
const out = document.getElementById('out');
let lastSeq = -1, devW = 450, devH = 960, dark = false, frames = 0, fpsTs = performance.now();
let downPt = null;

function apiUrl(p) {
  return TOKEN ? p + (p.includes('?') ? '&' : '?') + 'token=' + encodeURIComponent(TOKEN) : p;
}

async function sendAction(body) {
  const t0 = performance.now();
  const res = await fetch(apiUrl('/api/input'), {
    method: 'POST', headers: {'Content-Type':'application/json'}, body: JSON.stringify(body)
  });
  const j = await res.json();
  document.getElementById('m-lat').textContent = Math.round(performance.now() - t0) + 'ms';
  if (!j.ok) out.textContent = JSON.stringify(j, null, 2);
  pollFrame(true);
}

function sendText() {
  const el = document.getElementById('txt');
  if (!el.value) return;
  sendAction({action:'text', text:el.value});
  el.value = '';
}
function toggleTheme() { dark = !dark; sendAction({action:'appearance', mode: dark ? 'dark' : 'light'}); }

function toDevCoords(ev) {
  const r = img.getBoundingClientRect();
  const x = Math.round((ev.clientX - r.left) * devW / Math.max(1, r.width));
  const y = Math.round((ev.clientY - r.top) * devH / Math.max(1, r.height));
  return { x: Math.max(0, Math.min(devW - 1, x)), y: Math.max(0, Math.min(devH - 1, y)) };
}

img.addEventListener('pointerdown', (ev) => { downPt = toDevCoords(ev); });
img.addEventListener('pointerup', (ev) => {
  if (!downPt) return;
  const up = toDevCoords(ev);
  const dist = Math.hypot(up.x - downPt.x, up.y - downPt.y);
  if (dist < 10) sendAction({action:'tap', x: up.x, y: up.y});
  else sendAction({action:'swipe', x1: downPt.x, y1: downPt.y, x2: up.x, y2: up.y, durationMs: 220});
  downPt = null;
});
img.addEventListener('wheel', (ev) => {
  ev.preventDefault();
  const pt = toDevCoords(ev);
  sendAction({action:'wheel', x: pt.x, y: pt.y, deltaY: Math.round(ev.deltaY)});
}, {passive:false});

async function refreshTree() {
  const r = await fetch(apiUrl('/api/tree'));
  out.textContent = await r.text();
}
async function refreshLogs() {
  const r = await fetch(apiUrl('/api/logs'));
  out.textContent = await r.text();
}
function downloadShot() { window.open(apiUrl('/frame.png?dl=1'), '_blank'); }

let inflight = false;
async function pollFrame(force=false) {
  if (inflight) return;
  inflight = true;
  try {
    const r = await fetch(apiUrl('/api/frame_seq'));
    const m = await r.json();
    document.getElementById('status').textContent = m.controlOk ? 'live' : 'shm-only';
    if (m.width) { devW = m.width; devH = m.height; document.getElementById('m-size').textContent = devW + 'x' + devH; }
    if (force || m.seq !== lastSeq || lastSeq < 0) {
      lastSeq = m.seq;
      document.getElementById('m-seq').textContent = String(m.seq);
      const fr = await fetch(apiUrl('/frame.png?seq=' + m.seq + '&t=' + Date.now()));
      if (fr.ok) {
        const blob = await fr.blob();
        const url = URL.createObjectURL(blob);
        const old = img.src;
        img.src = url;
        if (old && old.startsWith('blob:')) URL.revokeObjectURL(old);
        frames++;
      }
    }
    const now = performance.now();
    if (now - fpsTs >= 1000) {
      document.getElementById('m-fps').textContent = String(frames);
      frames = 0; fpsTs = now;
    }
  } catch (e) {
    document.getElementById('status').textContent = 'offline';
  } finally {
    inflight = false;
  }
}
setInterval(() => pollFrame(false), 66);
pollFrame(true);
</script>
</body>
</html>
"""


# ---------------------------------------------------------------- HTTP Server Bridge

class BridgeState:
    def __init__(self, reader: Hfb1Reader, control: ControlClient, token: str = ""):
        self.reader = reader
        self.control = control
        self.token = token
        self.started_at = time.time()
        self._fallback_shot_dir = Path(tempfile.mkdtemp(prefix="hapsim-webshot-"))
        self._shot_seq = 0
        self._shot_lock = threading.Lock()

    def get_frame_png(self) -> Tuple[Optional[bytes], Dict[str, Any]]:
        png, meta = self.reader.read_latest_png()
        if png is not None:
            return (png, meta)
        # Fallback: request PNG via control channel `shot`
        with self._shot_lock:
            out = self._fallback_shot_dir / "latest.png"
            rep = self.control.send(f"shot {out}")
            if not rep.startswith("error:") and out.is_file():
                data = out.read_bytes()
                self._shot_seq += 1
                w, h = 0, 0
                if len(data) >= 24 and data[:8] == b"\x89PNG\r\n\x1a\n":
                    w, h = struct.unpack(">II", data[16:24])
                return (data, {"seq": self._shot_seq, "width": w, "height": h, "source": "control-shot"})
        return (None, meta)


def make_handler(state: BridgeState):
    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt: str, *args: Any) -> None:
            pass

        def _send_bytes(self, status: int, content_type: str, body: bytes, extra_headers: Optional[Dict[str, str]] = None) -> None:
            self.send_response(status)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            if extra_headers:
                for k, v in extra_headers.items():
                    self.send_header(k, v)
            self.end_headers()
            self.wfile.write(body)

        def _send_json(self, status: int, obj: Dict[str, Any]) -> None:
            self._send_bytes(status, "application/json; charset=utf-8", json.dumps(obj, ensure_ascii=False).encode("utf-8"))

        def _check_auth(self, parsed: urllib.parse.ParseResult) -> bool:
            if not state.token:
                return True
            qs = urllib.parse.parse_qs(parsed.query)
            tok = (qs.get("token") or [""])[0]
            auth = self.headers.get("Authorization", "")
            if auth.startswith("Bearer "):
                tok = auth[7:].strip()
            return secrets.compare_digest(tok, state.token)

        def do_GET(self) -> None:
            parsed = urllib.parse.urlparse(self.path)
            path = parsed.path

            if path == "/api/health":
                pong = state.control.send("ping")
                self._send_json(200, {
                    "ok": True,
                    "uptimeSec": round(time.time() - state.started_at, 2),
                    "shmPath": str(state.reader.path) if state.reader.path else "",
                    "shmSeq": state.reader.current_seq(),
                    "controlOk": pong == "pong",
                    "controlReply": pong,
                })
                return

            if not self._check_auth(parsed):
                self._send_json(HTTPStatus.UNAUTHORIZED, {"ok": False, "error": "unauthorized"})
                return

            if path in ("/", "/index.html"):
                self._send_bytes(200, "text/html; charset=utf-8", _HTML_PAGE.encode("utf-8"))
                return

            if path == "/api/frame_seq":
                _, meta = state.reader.read_latest_png()
                pong = state.control.send("ping")
                meta["controlOk"] = (pong == "pong")
                self._send_json(200, meta)
                return

            if path == "/frame.png":
                png, meta = state.get_frame_png()
                if png is None:
                    self._send_json(503, {"ok": False, "error": "no frame available yet"})
                    return
                self._send_bytes(200, "image/png", png, {"X-Hapsim-Seq": str(meta.get("seq", 0))})
                return

            if path == "/api/info":
                rep = state.control.send("info")
                self._send_json(200, {"ok": not rep.startswith("error:"), "raw": rep})
                return

            if path == "/api/tree":
                rep = state.control.send("nodes")
                self._send_bytes(200, "text/plain; charset=utf-8", (rep + "\n").encode("utf-8"))
                return

            if path == "/api/logs":
                rep = state.control.send("logs 50")
                self._send_bytes(200, "text/plain; charset=utf-8", (rep + "\n").encode("utf-8"))
                return

            self._send_json(404, {"ok": False, "error": f"not found: {path}"})

        def do_POST(self) -> None:
            parsed = urllib.parse.urlparse(self.path)
            if not self._check_auth(parsed):
                self._send_json(HTTPStatus.UNAUTHORIZED, {"ok": False, "error": "unauthorized"})
                return
            if parsed.path != "/api/input":
                self._send_json(404, {"ok": False, "error": "not found"})
                return

            length = int(self.headers.get("Content-Length", "0"))
            if length <= 0 or length > 65536:
                self._send_json(400, {"ok": False, "error": "invalid body length"})
                return
            try:
                body = json.loads(self.rfile.read(length).decode("utf-8"))
            except Exception as e:
                self._send_json(400, {"ok": False, "error": f"bad json: {e}"})
                return

            cmd = _translate_input_action(body)
            if cmd is None:
                self._send_json(400, {"ok": False, "error": f"unsupported action: {body.get('action')}"})
                return
            reply = state.control.send(cmd)
            self._send_json(200, {"ok": not reply.startswith("error:"), "cmd": cmd, "reply": reply})

    return Handler


def _translate_input_action(body: Dict[str, Any]) -> Optional[str]:
    act = str(body.get("action", "")).lower().strip()
    if act == "tap":
        return f"tap {int(body['x'])} {int(body['y'])}"
    if act == "swipe":
        dur = int(body.get("durationMs", 250))
        return f"swipe {int(body['x1'])} {int(body['y1'])} {int(body['x2'])} {int(body['y2'])} {dur}"
    if act == "wheel":
        return f"wheel {int(body.get('x', 0))} {int(body.get('y', 0))} {int(body.get('deltaY', 0))}"
    if act == "text":
        txt = str(body.get("text", "")).replace("\n", " ").replace("\r", " ")
        return f"text {txt}"
    if act == "key":
        return f"key {str(body.get('key', '')).strip()}"
    if act == "back":
        return "back"
    if act == "home":
        return "home"
    if act == "rotate":
        orient = str(body.get("orientation", "")).strip().lower()
        return f"rotate {orient}" if orient in ("portrait", "landscape") else "rotate"
    if act == "appearance":
        mode = str(body.get("mode", "dark")).strip().lower()
        return f"appearance {'dark' if mode == 'dark' else 'light'}"
    if act == "device":
        return f"device {str(body.get('profile', 'phone')).strip()}"
    return None


def main(argv: Optional[list[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="hapsim Linux ARM64 Web preview & touch injection bridge")
    ap.add_argument("--bind", default="127.0.0.1", help="Bind address (default 127.0.0.1)")
    ap.add_argument("--port", type=int, default=8080, help="HTTP listen port (0 = ephemeral)")
    ap.add_argument("--shm-file", default=os.environ.get("HAPSIM_SHM_OUT", ""), help="HFB1 shared framebuffer file path")
    ap.add_argument("--control-host", default="127.0.0.1", help="hapsim ControlServer TCP host")
    ap.add_argument("--control-port", type=int, default=None, help="hapsim ControlServer TCP port")
    ap.add_argument("--control-unix", default=None, help="hapsim ControlServer Unix socket path")
    ap.add_argument("--token", default=os.environ.get("HAPSIM_WEB_TOKEN", ""), help="Auth token (required for non-loopback bind)")
    ap.add_argument("--allow-insecure-remote", action="store_true", help="Allow non-loopback bind without token")
    args = ap.parse_args(argv)

    if args.bind not in ("127.0.0.1", "localhost", "::1") and not args.token and not args.allow_insecure_remote:
        print("error: non-loopback --bind requires --token (or --allow-insecure-remote)", file=sys.stderr)
        return 2

    reader = Hfb1Reader(args.shm_file or None)
    control = ControlClient(host=args.control_host, port=args.control_port, unix_path=args.control_unix)
    state = BridgeState(reader, control, token=args.token)

    srv = ThreadingHTTPServer((args.bind, args.port), make_handler(state))
    actual_port = srv.server_address[1]
    print(f"[hapsim-web] listening on http://{args.bind}:{actual_port}/ "
          f"(shm={args.shm_file or 'control-shot'}, control={args.control_unix or args.control_port})",
          file=sys.stderr, flush=True)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        srv.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
