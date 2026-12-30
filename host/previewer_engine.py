#!/usr/bin/env python3
"""Production RuntimeEngine adapter driving the standalone OpenHarmony ArkUI runtime
+ libhapsim_bridge.dylib (macOS ARM64) with real-time WebSocket JPEG->IOSurface frame
delivery, LocalSocket input injection, CDP auto-resume, multi-HSP loader.json generation,
and ArkUI Inspector -> UiNode conversion.

Pure Python 3 stdlib only. Zero IDE/SDK hardcoding.
"""

from __future__ import annotations

import atexit
import base64
import collections
import json
import os
import re
import shutil
import signal
import socket
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path
from typing import Any, Callable, Deque, Dict, List, Optional, Set, Tuple

from .hap_parser import AppBundle, HapModuleInfo, extract_bundle
from .runtime_iface import DeviceProfile, ElfLoaderBridge, RuntimeEngine, UiNode
from .runtime_manager import (
    find_engine_bin_dir,
    find_engine_lib_dirs,
    find_runtime_dir,
    platform_tag,
)
from .sandbox import AppSandbox, default_root

OHOS_KEYCODES: Dict[str, int] = {
    "BACK": 2,
    "ESC": 2,
    "ESCAPE": 2,
    "HOME": 1,
    "DPAD_UP": 2012,
    "UP": 2012,
    "DPAD_DOWN": 2013,
    "DOWN": 2013,
    "DPAD_LEFT": 2014,
    "LEFT": 2014,
    "DPAD_RIGHT": 2015,
    "RIGHT": 2015,
    "TAB": 2049,
    "SPACE": 2050,
    "ENTER": 2054,
    "RETURN": 2054,
    # Verified empirically on OpenHarmony ArkUI TextInput (libace_compatible.dylib):
    # 2071 = HandleOnDelete(backward=true) deletes LEFT of caret (Backspace),
    # 2055 = HandleOnDelete(backward=false) deletes RIGHT of caret (Forward Delete).
    "DEL": 2071,
    "BACKSPACE": 2071,
    "BKSP": 2071,
    "FORWARD_DEL": 2055,
    "DELETE": 2055,
    "FWD_DEL": 2055,
    "PAGE_UP": 2068,
    "PAGE_DOWN": 2069,
    "MOVE_HOME": 2081,
    "MOVE_END": 2082,
    **{str(d): 2000 + d for d in range(10)},
    **{chr(ord("A") + i): 2017 + i for i in range(26)},
}

# Verified 1-to-1 ASCII -> (OHOS KeyCode, need_shift) table calibrated directly against
# OpenHarmony ArkUI libace_compatible.dylib EventDispatcher::HandleTextKeyEvent().
# Every printable ASCII char (0x20..0x7E) maps cleanly without touching isInputMethod=True
# (which crashes in Stage Simulator -d mode because AceAbility* is NULL).
_ASCII_TO_OHOS_KEY: Dict[str, Tuple[int, bool]] = {
    **{str(d): (2000 + d, False) for d in range(10)},
    **{chr(ord("a") + i): (2017 + i, False) for i in range(26)},
    **{chr(ord("A") + i): (2017 + i, True) for i in range(26)},
    " ": (2050, False),
    "\t": (2049, False),
    "\n": (2054, False),
    "\r": (2054, False),
    ",": (2043, False), "<": (2043, True),
    ".": (2044, False), ">": (2044, True),
    "`": (2056, False), "~": (2056, True),
    "-": (2057, False), "_": (2057, True),
    "=": (2058, False), "+": (2058, True),
    "[": (2059, False), "{": (2059, True),
    "]": (2060, False), "}": (2060, True),
    "\\": (2061, False), "|": (2061, True),
    ";": (2062, False), ":": (2062, True),
    "'": (2063, False), "\"": (2063, True),
    "/": (2064, False), "?": (2064, True),
    ")": (2000, True),
    "!": (2001, True),
    "@": (2002, True),
    "#": (2003, True),
    "$": (2004, True),
    "%": (2005, True),
    "^": (2006, True),
    "&": (2007, True),
    "*": (2008, True),
    "(": (2009, True),
}

_OHOS_KEY_ALT_LEFT = 2045
_OHOS_KEY_SHIFT_LEFT = 2047
_OHOS_KEY_CTRL_LEFT = 2072
_OHOS_KEY_META_LEFT = 2076
_OHOS_KEY_V = 2038

_MOD_SHIFT = 1
_MOD_ALT = 2
_MOD_CTRL = 4
_MOD_META = 8

CLICKABLE_ROLES = {
    "Button", "Toggle", "Checkbox", "Radio", "TabContent", "TabBar",
    "ListItem", "GridItem", "MenuItem", "Hyperlink", "Slider", "Switch",
    "Select", "StepperItem", "Counter", "Rating", "Navigation",
}
FIELD_ROLES = {"TextInput", "TextArea", "Search", "RichEditor"}


def find_runtime_previewer_bin_dir(root: Optional[Path] = None) -> Optional[Path]:
    """Locate standalone OpenHarmony ArkUI engine binary directory via
    HAPSIM_RUNTIME_DIR / work/runtime/<os>-arm64/ / ~/.hapsim/runtime/<os>-arm64/."""
    return find_engine_bin_dir(root)


# Backward-compatible alias (strictly standalone, zero IDE/SDK paths)
find_sdk_previewer_bin_dir = find_runtime_previewer_bin_dir


def find_bridge_dylib(root: Path) -> Optional[Path]:
    env_p = os.environ.get("HAPSIM_BRIDGE_DYLIB")
    if env_p:
        p = Path(env_p).expanduser().resolve()
        if p.is_file():
            return p
    cands = [
        root / "native" / "bridge" / "libhapsim_bridge.dylib",
        root / "native" / "bridge" / "build" / "libhapsim_bridge.dylib",
    ]
    rt_dir = find_runtime_dir(root)
    if rt_dir is not None:
        cands.extend([
            rt_dir / "lib" / "libhapsim_bridge.dylib",
            rt_dir / "bin" / "libhapsim_bridge.dylib",
            rt_dir / "libhapsim_bridge.dylib",
        ])
    for c in cands:
        if c.is_file():
            return c
    return None


def ensure_adhoc_previewer(root: Path, runtime_bin_dir: Path, state_dir: Path) -> Path:
    """Return a local executable ArkUI engine binary matched strictly to `runtime_bin_dir`.

    Uses `hapsim-engine` directly if present; otherwise creates/caches an ad-hoc signed copy
    of `runtime_bin_dir/Previewer` under `state_dir/runtime/` with rpath pointing at
    `runtime_bin_dir` so DYLD_INSERT_LIBRARIES works cleanly with matching ABI libraries.
    """
    standalone = runtime_bin_dir / "hapsim-engine"
    if standalone.is_file() and os.access(standalone, os.X_OK):
        return standalone

    src = runtime_bin_dir / "Previewer"
    if not src.is_file():
        raise FileNotFoundError(f"Engine binary not found in {runtime_bin_dir}")

    # Cache key based on source path + size + mtime to avoid ABI mismatch across runtime bundles
    try:
        st = src.stat()
        tag = f"{st.st_size}_{int(st.st_mtime)}"
    except OSError:
        tag = "0"
    dst = state_dir / "runtime" / f"Previewer_adhoc_{tag}"
    if dst.is_file() and os.access(dst, os.X_OK):
        return dst

    dst.parent.mkdir(parents=True, exist_ok=True)
    tmp = dst.with_suffix(".tmp")
    shutil.copy2(src, tmp)
    os.chmod(tmp, 0o755)
    subprocess.run(
        ["install_name_tool", "-add_rpath", str(runtime_bin_dir), str(tmp)],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    subprocess.run(
        ["codesign", "--force", "--sign", "-", str(tmp)],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        check=True,
    )
    os.replace(tmp, dst)
    return dst


def _build_minimal_standalone_polyfill_dir(root: Path, target_dir: Path) -> Optional[Path]:
    """Create a minimal zero-external-SDK polyfill directory containing only our
    standalone `hapsim_polyfill.abc` and `mock-config.json`."""
    pf_dir_env = os.environ.get("HAPSIM_POLYFILL_DIR")
    pf_dir = Path(pf_dir_env).expanduser().resolve() if pf_dir_env else (root / "polyfills")
    pf_abc = pf_dir / "build" / "hapsim_polyfill.abc"
    if not pf_abc.is_file():
        return None
    api_mock = target_dir / "apiMock"
    api_mock.mkdir(parents=True, exist_ok=True)
    dst_abc = api_mock / "hapsim_polyfill.abc"
    try:
        if dst_abc.is_symlink() or dst_abc.exists():
            dst_abc.unlink(missing_ok=True)
        dst_abc.symlink_to(pf_abc)
    except OSError:
        shutil.copy2(pf_abc, dst_abc)
    pf_mock = pf_dir / "mock-config.json"
    if pf_mock.is_file():
        shutil.copy2(pf_mock, target_dir / "mock-config.json")
    return target_dir


def _find_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


# ---------------------------------------------------------------- Previewer IPC Transports

class _CommandPipeServer:
    """Hosts /tmp/<socket_name>_commandPipe using NUL-delimited JSON."""

    def __init__(self, socket_name: str):
        self.socket_name = socket_name
        self.pipe_path = f"/tmp/{socket_name}_commandPipe"
        if os.path.exists(self.pipe_path):
            try:
                os.unlink(self.pipe_path)
            except OSError:
                pass
        self._srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self._srv.bind(self.pipe_path)
        self._srv.listen(4)
        self._srv.settimeout(0.4)
        self._conn: Optional[socket.socket] = None
        self._send_lock = threading.Lock()
        self.connected = threading.Event()
        self._messages: List[Dict[str, Any]] = []
        self._cond = threading.Condition()
        self._stop = False
        self._thread = threading.Thread(target=self._run, name="hapsim-previewer-pipe", daemon=True)
        self._thread.start()

    def _run(self) -> None:
        buf = bytearray()
        while not self._stop:
            if self._conn is None:
                try:
                    c, _ = self._srv.accept()
                    c.settimeout(0.2)
                    self._conn = c
                    self.connected.set()
                except socket.timeout:
                    continue
                except OSError:
                    break
            else:
                try:
                    chunk = self._conn.recv(65536)
                    if not chunk:
                        self._conn.close()
                        self._conn = None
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
                        with self._cond:
                            self._messages.append(obj)
                            if len(self._messages) > 512:
                                del self._messages[:256]
                            self._cond.notify_all()
                except socket.timeout:
                    continue
                except OSError:
                    break

    def send(
        self,
        command: str,
        cmd_type: str = "action",
        args: Optional[Dict[str, Any]] = None,
        wait_reply: bool = True,
        timeout: float = 5.0,
    ) -> Optional[Dict[str, Any]]:
        if not self.connected.wait(timeout=10.0):
            return None
        payload: Dict[str, Any] = {"version": "1.0.1", "command": command, "type": cmd_type}
        if args is not None:
            payload["args"] = args
        wire = json.dumps(payload, separators=(",", ":")).encode("utf-8") + b"\x00"

        with self._cond:
            start_idx = len(self._messages)
        with self._send_lock:
            conn = self._conn
            if conn is None:
                return None
            try:
                conn.sendall(wire)
            except OSError:
                return None

        if not wait_reply:
            return None
        deadline = time.monotonic() + timeout
        with self._cond:
            while time.monotonic() < deadline:
                for m in self._messages[start_idx:]:
                    if m.get("command") == command:
                        return m
                rem = deadline - time.monotonic()
                if rem > 0:
                    self._cond.wait(timeout=min(rem, 0.15))
        return None

    def close(self) -> None:
        self._stop = True
        for s in (self._conn, self._srv):
            if s is not None:
                try:
                    s.close()
                except OSError:
                    pass
        if os.path.exists(self.pipe_path):
            try:
                os.unlink(self.pipe_path)
            except OSError:
                pass


class _WsFrameClient:
    """RFC6455 client for Previewer's VirtualScreen WebSocket (magic 0x12345678 + JPEG)."""

    def __init__(self, port: int, on_frame: Optional[Callable[[Dict[str, Any], bytes], None]] = None):
        self.port = port
        self._on_frame = on_frame
        self._stop = False
        self._sock: Optional[socket.socket] = None
        self._cond = threading.Condition()
        self.frame_count = 0
        self.last_meta: Optional[Dict[str, Any]] = None
        self.last_jpeg: bytes = b""
        self._thread = threading.Thread(target=self._run, name="hapsim-previewer-ws", daemon=True)
        self._thread.start()

    def _connect(self) -> Optional[socket.socket]:
        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        s.settimeout(1.5)
        try:
            s.connect(("127.0.0.1", self.port))
        except OSError:
            s.close()
            return None
        key = base64.b64encode(os.urandom(16)).decode("ascii")
        req = (
            f"GET / HTTP/1.1\r\n"
            f"Host: 127.0.0.1:{self.port}\r\n"
            f"Upgrade: websocket\r\n"
            f"Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\n"
            f"Sec-WebSocket-Version: 13\r\n"
            f"Sec-WebSocket-Protocol: ws\r\n\r\n"
        ).encode("ascii")
        try:
            s.sendall(req)
            resp = b""
            while b"\r\n\r\n" not in resp:
                chunk = s.recv(4096)
                if not chunk:
                    s.close()
                    return None
                resp += chunk
            if b"101 " not in resp.split(b"\r\n", 1)[0]:
                s.close()
                return None
            s.settimeout(0.4)
            return s
        except OSError:
            s.close()
            return None

    def _recv_exact(self, s: socket.socket, n: int) -> Optional[bytes]:
        buf = bytearray()
        while len(buf) < n and not self._stop:
            try:
                chunk = s.recv(n - len(buf))
                if not chunk:
                    return None
                buf.extend(chunk)
            except socket.timeout:
                continue
            except OSError:
                return None
        return bytes(buf) if len(buf) == n else None

    def _run(self) -> None:
        while not self._stop:
            if self._sock is None:
                self._sock = self._connect()
                if self._sock is None:
                    time.sleep(0.1)
                    continue
            hdr = self._recv_exact(self._sock, 2)
            if hdr is None:
                try:
                    self._sock.close()
                except OSError:
                    pass
                self._sock = None
                continue
            b0, b1 = hdr[0], hdr[1]
            opcode = b0 & 0x0F
            masked = (b1 & 0x80) != 0
            length = b1 & 0x7F
            if length == 126:
                ext = self._recv_exact(self._sock, 2)
                if ext is None:
                    continue
                length = struct.unpack(">H", ext)[0]
            elif length == 127:
                ext = self._recv_exact(self._sock, 8)
                if ext is None:
                    continue
                length = struct.unpack(">Q", ext)[0]
            mask = self._recv_exact(self._sock, 4) if masked else None
            payload = self._recv_exact(self._sock, length)
            if payload is None:
                continue
            if mask:
                payload = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
            if opcode == 0x8:
                self._sock.close()
                self._sock = None
                continue
            if opcode == 0x9:
                try:
                    self._sock.sendall(b"\x8a\x00")
                except OSError:
                    pass
                continue
            if opcode in (0x2, 0x0) and len(payload) > 40:
                magic, ow, oh, cw, ch = struct.unpack_from(">IIIII", payload, 0)
                if magic == 0x12345678:
                    jpg = payload[40:]
                    meta = {
                        "origin_w": ow,
                        "origin_h": oh,
                        "compress_w": cw,
                        "compress_h": ch,
                        "bytes": len(jpg),
                    }
                    with self._cond:
                        self.frame_count += 1
                        self.last_meta = meta
                        self.last_jpeg = jpg
                        self._cond.notify_all()
                    if self._on_frame is not None:
                        try:
                            self._on_frame(meta, jpg)
                        except Exception:
                            pass

    def wait_frame(self, min_count: int = 1, timeout: float = 15.0) -> bool:
        deadline = time.monotonic() + timeout
        with self._cond:
            while self.frame_count < min_count and time.monotonic() < deadline and not self._stop:
                rem = deadline - time.monotonic()
                if rem > 0:
                    self._cond.wait(timeout=min(rem, 0.2))
            return self.frame_count >= min_count

    def close(self) -> None:
        self._stop = True
        with self._cond:
            self._cond.notify_all()
        if self._sock is not None:
            try:
                self._sock.close()
            except OSError:
                pass


def _make_ws_frame(opcode: int, payload: bytes) -> bytes:
    mask = os.urandom(4)
    n = len(payload)
    hdr = bytearray([0x80 | (opcode & 0x0F)])
    if n < 126:
        hdr.append(0x80 | n)
    elif n < 65536:
        hdr.append(0x80 | 126)
        hdr.extend(struct.pack(">H", n))
    else:
        hdr.append(0x80 | 127)
        hdr.extend(struct.pack(">Q", n))
    hdr.extend(mask)
    return bytes(hdr) + bytes(b ^ mask[i % 4] for i, b in enumerate(payload))


def _make_ws_text_frame(text: str) -> bytes:
    return _make_ws_frame(0x1, text.encode("utf-8"))


def _ws_recv_exact(s: socket.socket, n: int, stop_event: threading.Event) -> Optional[bytes]:
    buf = bytearray()
    while len(buf) < n and not stop_event.is_set():
        try:
            chunk = s.recv(n - len(buf))
            if not chunk:
                return None
            buf.extend(chunk)
        except socket.timeout:
            continue
        except OSError:
            return None
    return bytes(buf) if len(buf) == n else None


def _cdp_auto_resume(port: int, stop_event: threading.Event, on_log: Callable[[str], None]) -> None:
    """Connect to ArkCompiler CDP port, release `Wait for debugger for previewer`,
    and keep the session alive until shutdown so late/Sendable Debugger.paused events
    are always resumed and closing CDP prematurely never stalls ArkCompiler."""
    deadline = time.monotonic() + 20.0
    while time.monotonic() < deadline and not stop_event.is_set():
        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        s.settimeout(1.5)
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
                # Release `Wait for debugger for previewer`, skip all per-module "Break on start"
                # pauses, and immediately disable Debugger hooks so ArkCompiler switches back to
                # the fast non-debug interpreter (4x-24x faster commercial app cold start).
                for msg in (
                    '{"id":1,"method":"Runtime.enable"}',
                    '{"id":2,"method":"Debugger.enable"}',
                    '{"id":3,"method":"Debugger.setSkipAllPauses","params":{"skip":true}}',
                    '{"id":4,"method":"Runtime.runIfWaitingForDebugger"}',
                    '{"id":5,"method":"Debugger.disable"}',
                ):
                    s.sendall(_make_ws_text_frame(msg))
                on_log(f"CDP attached on 127.0.0.1:{port} -> setSkipAllPauses + runIfWaitingForDebugger + Debugger.disable")
                s.settimeout(0.5)
                req_id = 6
                try:
                    while not stop_event.is_set():
                        try:
                            hdr = s.recv(2)
                            if not hdr:
                                break
                            if len(hdr) < 2:
                                rest = _ws_recv_exact(s, 2 - len(hdr), stop_event)
                                if rest is None:
                                    break
                                hdr += rest
                        except socket.timeout:
                            continue
                        except OSError:
                            break
                        b0, b1 = hdr[0], hdr[1]
                        opcode = b0 & 0x0F
                        masked = (b1 & 0x80) != 0
                        length = b1 & 0x7F
                        if length == 126:
                            ext = _ws_recv_exact(s, 2, stop_event)
                            if ext is None:
                                break
                            length = struct.unpack(">H", ext)[0]
                        elif length == 127:
                            ext = _ws_recv_exact(s, 8, stop_event)
                            if ext is None:
                                break
                            length = struct.unpack(">Q", ext)[0]
                        mask_key = _ws_recv_exact(s, 4, stop_event) if masked else b""
                        if masked and not mask_key:
                            break
                        payload = _ws_recv_exact(s, length, stop_event) if length > 0 else b""
                        if length > 0 and payload is None:
                            break
                        if masked and payload:
                            payload = bytes(b ^ mask_key[i % 4] for i, b in enumerate(payload))
                        if opcode == 0x8:  # Close
                            break
                        if opcode == 0x9:  # Ping -> Pong
                            s.sendall(_make_ws_frame(0xA, payload or b""))
                            continue
                        if opcode == 0x1 and payload:
                            if b"Debugger.paused" in payload:
                                s.sendall(_make_ws_text_frame(f'{{"id":{req_id},"method":"Debugger.resume"}}'))
                                req_id += 1
                                on_log(f"CDP resumed Debugger.paused (id={req_id - 1})")
                finally:
                    try:
                        s.close()
                    except OSError:
                        pass
                return
            s.close()
        except OSError:
            s.close()
            time.sleep(0.1)


# ---------------------------------------------------------------- ArkUI Inspector -> UiNode conversion

def _parse_arkui_rect(rect_str: str) -> Tuple[int, int, int, int]:
    """Convert ArkUI $rect ('x,y,w,h' or '[x1,y1],[x2,y2]') to (l, t, r, b) int pixels."""
    if not rect_str:
        return (0, 0, 0, 0)
    nums = [float(x) for x in re.findall(r"-?\d+(?:\.\d+)?", rect_str)]
    if len(nums) < 4:
        return (0, 0, 0, 0)
    if "[" in rect_str:
        l, t, r, b = nums[0], nums[1], nums[2], nums[3]
    else:
        l, t, r, b = nums[0], nums[1], nums[0] + nums[2], nums[1] + nums[3]
    return (int(round(l)), int(round(t)), int(round(r)), int(round(b)))


def arkui_inspector_to_uinodes(raw_tree: Any, viewport_wh: Tuple[int, int]) -> List[UiNode]:
    counter = [0]

    def convert(obj: Dict[str, Any]) -> UiNode:
        idx = counter[0]
        counter[0] += 1
        role = str(obj.get("$type") or obj.get("type") or "Component")
        attrs = obj.get("$attrs") or {}
        if not isinstance(attrs, dict):
            attrs = {}
        bounds = _parse_arkui_rect(str(obj.get("$rect") or attrs.get("rect") or ""))
        if bounds == (0, 0, 0, 0) and idx == 0:
            bounds = (0, 0, viewport_wh[0], viewport_wh[1])

        res_id = str(attrs.get("id") or "")
        text = ""
        for k in ("content", "label", "text", "value"):
            v = attrs.get(k)
            if v is not None and str(v) != "":
                text = str(v)
                break
        hint = str(attrs.get("placeholder") or "")
        desc = str(attrs.get("accessibilityText") or attrs.get("accessibilityDescription") or "")

        vis_val = str(attrs.get("visibility") or "").lower()
        visible = vis_val not in ("visibility.none", "visibility.hidden", "none", "hidden")
        enabled = str(attrs.get("enabled", "true")).lower() != "false"
        clickable = (
            role in CLICKABLE_ROLES
            or str(attrs.get("clickable", "")).lower() == "true"
            or bool(attrs.get("onClick"))
        )
        is_field = role in FIELD_ROLES
        focused = str(attrs.get("focused", "")).lower() == "true"

        nid = f"p{obj.get('$ID', idx)}"
        children_raw = obj.get("$children") or obj.get("children") or []
        children = [convert(ch) for ch in children_raw if isinstance(ch, dict)]
        return UiNode(
            id=nid,
            role=role,
            bounds=bounds,
            text=text,
            desc=desc,
            hint=hint,
            res_id=res_id,
            clickable=clickable,
            field=is_field,
            focused=focused,
            enabled=enabled,
            visible=visible,
            children=children,
        )

    if isinstance(raw_tree, str):
        try:
            raw_tree = json.loads(raw_tree)
        except json.JSONDecodeError:
            return []
    if isinstance(raw_tree, dict):
        return [convert(raw_tree)]
    if isinstance(raw_tree, list):
        return [convert(x) for x in raw_tree if isinstance(x, dict)]
    return []


# ---------------------------------------------------------------- PreviewerRuntimeEngine

class PreviewerRuntimeEngine(RuntimeEngine):
    """Standalone OpenHarmony ArkUI runtime + libhapsim_bridge.dylib engine."""

    engine_name = "arkui-runtime"

    def __init__(self, elf_bridge: Optional[ElfLoaderBridge] = None):
        self.root = default_root()
        self.elf_bridge = elf_bridge or ElfLoaderBridge(self.root)
        self.runtime_dir = find_runtime_dir(self.root)
        self.runtime_bin_dir = find_runtime_previewer_bin_dir(self.root)
        self.bridge_dylib = find_bridge_dylib(self.root)

        self.bundle: Optional[AppBundle] = None
        self.sandbox: Optional[AppSandbox] = None
        self.device = DeviceProfile("phone", 360, 780, 1.5, 320, "phone")
        self.appearance = "light"
        self.active_ability = "EntryAbility"
        self.run_mode = "simulator"

        self._proc: Optional[subprocess.Popen] = None
        self._pipe: Optional[_CommandPipeServer] = None
        self._ws: Optional[_WsFrameClient] = None
        self._stop_ev = threading.Event()
        self._stop_lock = threading.Lock()
        self._frame_sink: Optional[Callable[[bytes, int, int], None]] = None

        self._logs: Deque[str] = collections.deque(maxlen=2000)
        self._events: Deque[Dict[str, Any]] = collections.deque(maxlen=256)
        self._ev_seq = 0
        self._started_at = time.time()
        self._dirty = False
        self._last_ui_nodes: List[UiNode] = []
        self._last_inspector_raw_len = 0
        self._unpacked_entry_dir: Optional[Path] = None
        self._patched_ark_path: str = ""
        self.webview_sock_path: Optional[str] = None
        self.stream_logs: bool = os.environ.get("HAPSIM_QUIET") != "1"
        self.raw_logs: bool = os.environ.get("HAPSIM_RAW_LOGS") == "1"

    def set_frame_sink(self, sink: Optional[Callable[[bytes, int, int], None]]) -> None:
        """Register callback invoked on every live JPEG frame received from Previewer WS."""
        self._frame_sink = sink
        # Immediately replay latest frame if Previewer already delivered one before sink attached
        if sink is not None and self._ws and self._ws.last_jpeg and self._ws.last_meta:
            m = self._ws.last_meta
            sink(self._ws.last_jpeg, int(m["compress_w"]), int(m["compress_h"]))

    @staticmethod
    def _is_noisy_rs_log(msg: str) -> bool:
        return (
            "D C01406/OHOS::RS:" in msg
            or "RSRenderNode::apply modifiers" in msg
            or "apply legacy property failed" in msg
            or "RSRenderNodeDrawableAdapter::OnGenerate" in msg
            or "D C01408/Text: findParagraph" in msg
        )

    def _log(self, msg: str) -> None:
        ts = time.strftime("%H:%M:%S")
        line = f"[{ts}] [previewer] {msg}"
        self._logs.append(line)
        if self.stream_logs and (self.raw_logs or not self._is_noisy_rs_log(msg)):
            try:
                sys.stderr.write(line + "\n")
                sys.stderr.flush()
            except OSError:
                pass

    def _emit_event(self, kind: str, detail: str) -> None:
        self._ev_seq += 1
        self._events.append({
            "seq": self._ev_seq,
            "timeMs": int(time.time() * 1000),
            "kind": kind,
            "detail": detail,
        })

    def _prepare_workspace(self, bundle: AppBundle, sandbox: AppSandbox) -> Tuple[Path, Path, str, str, str, List[Path]]:
        """Unpack HAP/HSPs, ensure compileMode=esmodule, build loader.json & pkgContextInfo.json,
        and return (entry_dir, loader_json_path, ability_name, ability_path_abc, initial_page, native_lib_dirs)."""
        entry_mod = bundle.get_entry()
        if entry_mod is None:
            raise RuntimeError("Bundle has no entry module")

        # If input is an unpacked directory, mirror into a lightweight symlinked staging dir
        # under sandbox.tmp_dir so we NEVER write any files into the caller's source directory.
        if len(bundle.modules) == 1 and entry_mod.source_kind == "unpacked_dir":
            src_entry = Path(entry_mod.source_path).resolve()
            work_root = sandbox.tmp_dir / "stage"
            entry_dir = work_root / entry_mod.module_name
            entry_dir.mkdir(parents=True, exist_ok=True)
            for item in src_entry.iterdir():
                dst_item = entry_dir / item.name
                if dst_item.exists() or dst_item.is_symlink():
                    continue
                if item.name == "module.json":
                    shutil.copy2(item, dst_item)
                else:
                    dst_item.symlink_to(item)
            all_mod_dirs = {entry_mod.module_name: entry_dir}
        else:
            work_root = sandbox.state_dir / "unpacked" / bundle.bundle_name
            extract_bundle(bundle, work_root, overwrite=False)
            entry_dir = work_root / entry_mod.module_name
            all_mod_dirs = {mname: (work_root / mname) for mname in bundle.load_order}

        # Ensure module.json has compileMode=esmodule (only edit our staged/unpacked copy)
        mj_path = entry_dir / "module.json"
        if mj_path.is_file() and not mj_path.is_symlink():
            try:
                mj = json.loads(mj_path.read_text("utf-8", errors="replace"))
                mod_obj = mj.get("module", {})
                if mod_obj.get("compileMode") != "esmodule":
                    mod_obj["compileMode"] = "esmodule"
                    mj["module"] = mod_obj
                    mj_path.write_text(json.dumps(mj, indent=2, ensure_ascii=False), "utf-8")
            except Exception:
                pass

        # Resolve ability name & normalized .abc path (-abp MUST end with .abc)
        ab_name = self.active_ability or entry_mod.main_element or "EntryAbility"
        ab_src = ""
        for ab in entry_mod.abilities:
            if ab.name == ab_name:
                ab_src = ab.src_entry
                break
        if not ab_src and entry_mod.abilities:
            ab_name = entry_mod.abilities[0].name
            ab_src = entry_mod.abilities[0].src_entry
        ab_path = (ab_src or f"ets/entryability/{ab_name}.ets").lstrip("./")
        ab_path = re.sub(r"\.(ets|ts|js)$", ".abc", ab_path, flags=re.IGNORECASE)
        if not ab_path.endswith(".abc"):
            ab_path += ".abc"

        initial_page = entry_mod.pages[0] if entry_mod.pages else "pages/Index"

        # Write <m_dir>/.preview/config/buildConfig.json for EVERY module so StageContext's
        # GetHspAceModuleBuild() resolves multi-HSP modules (multi-HSP apps).
        for mname in bundle.load_order:
            mdir = all_mod_dirs[mname]
            bc_path = mdir / ".preview" / "config" / "buildConfig.json"
            if not bc_path.is_file():
                try:
                    bc_path.parent.mkdir(parents=True, exist_ok=True)
                    bc_obj = {
                        "aceModuleBuild": str(mdir / "ets"),
                        "aceModuleRoot": str(mdir),
                        "appResource": str(mdir / "resources.index"),
                    }
                    bc_path.write_text(json.dumps(bc_obj, indent=2, ensure_ascii=False), "utf-8")
                except OSError:
                    pass

        # Detect whether entry ets/modules.abc uses Normalized OhmUrl
        # (`<bundleName>&<pkg>/<entryPath>ets/...&<ver>`) before generating loader.json
        # and pkgContextInfo.json so both hspNameOhmMap and pkgContextInfo stay aligned.
        abc_file = entry_dir / "ets" / "modules.abc"
        norm_match = None
        if abc_file.is_file():
            try:
                raw_abc = abc_file.read_bytes()
                pat = re.escape((bundle.bundle_name + "&").encode("utf-8")) + rb"([^/\x00&]+)/([^&\x00]*?)ets/[^&\x00;]+&([0-9A-Za-z._-]*)"
                norm_match = re.search(pat, raw_abc)
            except OSError:
                norm_match = None
        uses_norm = (
            norm_match is not None
            or (entry_dir / "pkgContextInfo.json").is_file()
            or any((all_mod_dirs[m] / "pkgContextInfo.json").is_file() for m in bundle.load_order)
        )

        # Generate/refresh loader.json (multi-HSP support); never overwrite a symlinked source file
        loader_json = entry_dir / "loader.json"
        if not loader_json.is_symlink():
            module_path_map: Dict[str, str] = {}
            hsp_res_map: Dict[str, str] = {}
            hsp_ohm_map: Dict[str, str] = {}
            for mname in bundle.load_order:
                m = bundle.modules[mname]
                mdir = all_mod_dirs[mname]
                module_path_map[mname] = str(mdir)
                if m.module_type == "shared":
                    # StageContext::GetLocalModuleInfo calls find_last_of("ResourceTable.txt")
                    # and strips the 16-byte filename before appending "resources.index"/"module.json".
                    hsp_res_map[mname] = str(mdir / "ResourceTable.txt")
                    if uses_norm:
                        m_ver = m.version_name or bundle.version_name or ""
                        hsp_ohm_map[mname] = f"@normalized:N&{mname}&{bundle.bundle_name}&{mname}/Index&{m_ver}"
                    else:
                        hsp_ohm_map[mname] = f"@bundle:{bundle.bundle_name}/{mname}/Index"
            loader_obj = {
                "modulePathMap": module_path_map,
                "hspResourcesMap": hsp_res_map,
                "hspNameOhmMap": hsp_ohm_map,
                "harNameOhmMap": {},
                "projectRootPath": str(work_root if work_root.exists() else entry_dir),
                "moduleName": entry_mod.module_name,
                "compileMode": "esmodule",
                "packageManagerType": "ohpm",
                "compileEntry": [],
                "otherCompileFiles": [],
                "dynamicImportLibInfo": {},
                "routerMap": {},
                "anBuildOutPut": str(entry_dir / "ets"),
                "anBuildMode": "type",
                "patchConfig": {"modeName": "hotReload"},
            }
            loader_json.write_text(json.dumps(loader_obj, indent=2, ensure_ascii=False), "utf-8")

        # Only generate pkgContextInfo.json if the .abc actually uses Normalized OhmUrl.
        # Extract exact entryPath & version from modules.abc so empty-version (`&`) and
        # versioned (`&1.0.0`) HAPs both match!
        pkg_ctx = entry_dir / "pkgContextInfo.json"
        if not pkg_ctx.is_file() and norm_match is not None:
            det_pkg = norm_match.group(1).decode("utf-8", "replace")
            det_entry_path = norm_match.group(2).decode("utf-8", "replace")
            det_ver = norm_match.group(3).decode("utf-8", "replace")
            pkg_info: Dict[str, Any] = {}
            for mname in bundle.load_order:
                m = bundle.modules[mname]
                pname = det_pkg if mname == entry_mod.module_name else (m.package_name or m.module_name)
                pkg_info[pname] = {
                    "packageName": pname,
                    "bundleName": bundle.bundle_name,
                    "moduleName": m.module_name,
                    "version": det_ver,
                    "entryPath": det_entry_path,
                    "isSO": False,
                    "dependencyAlias": "",
                }
            pkg_ctx.write_text(json.dumps(pkg_info, indent=2, ensure_ascii=False), "utf-8")

        # Merge HSP pkgContextInfo.json files into entry's pkgContextInfo.json so cross-HSP
        # dynamic imports (e.g. cross-HSP dynamic imports)
        # translate to normalized OhmUrls pointing at the owning HSP's modules.abc.
        if len(bundle.load_order) > 1 and pkg_ctx.is_file() and not pkg_ctx.is_symlink():
            try:
                merged_pkg: Dict[str, Any] = json.loads(pkg_ctx.read_text("utf-8", errors="replace"))
                if isinstance(merged_pkg, dict):
                    added = 0
                    for mname in bundle.load_order:
                        if mname == entry_mod.module_name:
                            continue
                        hsp_pkg_path = all_mod_dirs[mname] / "pkgContextInfo.json"
                        if not hsp_pkg_path.is_file():
                            continue
                        try:
                            hsp_pkg = json.loads(hsp_pkg_path.read_text("utf-8", errors="replace"))
                        except Exception:
                            continue
                        if not isinstance(hsp_pkg, dict):
                            continue
                        for k, v in hsp_pkg.items():
                            if k in merged_pkg or not isinstance(v, dict):
                                continue
                            item = dict(v)
                            if not item.get("moduleName") and not item.get("isSO"):
                                item["moduleName"] = mname
                            merged_pkg[k] = item
                            added += 1
                    if added > 0:
                        pkg_ctx.write_text(json.dumps(merged_pkg, indent=2, ensure_ascii=False), "utf-8")
                        self._log(f"Merged {added} HSP pkgContextInfo entries into {pkg_ctx.name} (total={len(merged_pkg)})")
            except Exception as e:
                self._log(f"HSP pkgContextInfo merge skipped: {e}")

        # Merge polyfills/mock-config.json into entry/mock-config.json so StageContext's
        # ParseMockJsonFile registers all 100 @ohos/@hms/@kit polyfill modules (e.g. WeChat/Douyin/Kuaishou).
        if os.environ.get("HAPSIM_NO_POLYFILL") != "1":
            pf_dir_env = os.environ.get("HAPSIM_POLYFILL_DIR")
            pf_dir = Path(pf_dir_env) if pf_dir_env else (Path(__file__).resolve().parent.parent / "polyfills")
            pf_mock_path = pf_dir / "mock-config.json"
            if pf_mock_path.is_file():
                mock_cfg_path = entry_dir / "mock-config.json"
                merged_mock: Dict[str, Any] = {}
                if mock_cfg_path.is_file():
                    try:
                        existing = json.loads(mock_cfg_path.read_text("utf-8", errors="replace"))
                        if isinstance(existing, dict):
                            merged_mock.update(existing)
                    except Exception:
                        pass
                try:
                    pf_mock = json.loads(pf_mock_path.read_text("utf-8", errors="replace"))
                    if isinstance(pf_mock, dict):
                        merged_mock.update(pf_mock)
                    if merged_mock:
                        if mock_cfg_path.is_symlink():
                            mock_cfg_path.unlink()
                        mock_cfg_path.write_text(json.dumps(merged_mock, indent=2, ensure_ascii=False), "utf-8")
                        self._log(f"Merged polyfill mock-config.json -> {mock_cfg_path} ({len(merged_mock)} modules)")
                except Exception as e:
                    self._log(f"Polyfill mock-config.json merge skipped: {e}")

        # Symlink original .hap/.hsp packages into <sandbox>/el1/bundle/ AND
        # <sandbox>/.idea/previewer/el1/bundle/ under both <module>.{hap,hsp} and original filename
        # so realpath("/data/storage/el1/bundle/entry.hap") hits the real ZIP (e.g. WeChat libxwebcore ICU).
        for bundle_dir in (sandbox.slot_dir / "el1" / "bundle", sandbox.slot_dir / ".idea" / "previewer" / "el1" / "bundle"):
            bundle_dir.mkdir(parents=True, exist_ok=True)
            for mname in bundle.load_order:
                m = bundle.modules[mname]
                if m.source_kind not in ("hap", "hsp"):
                    continue
                src_pkg = Path(m.source_path).resolve()
                if not src_pkg.is_file():
                    continue
                ext = src_pkg.suffix.lower() if src_pkg.suffix else (".hsp" if m.module_type == "shared" else ".hap")
                for lname in {f"{mname}{ext}", src_pkg.name}:
                    dst_link = bundle_dir / lname
                    try:
                        if dst_link.is_symlink() or dst_link.exists():
                            if dst_link.is_symlink() and dst_link.resolve() == src_pkg:
                                continue
                            dst_link.unlink(missing_ok=True)
                        dst_link.symlink_to(src_pkg)
                    except OSError:
                        pass

        # Collect all native arm64-v8a search dirs (including Cangjie ohos/ and runtime/)
        # plus per-module routerMap and appStartup JSON profiles for libhapsim_bridge.dylib.
        lib_dirs: List[Path] = []
        router_maps: List[str] = []
        app_startups: List[str] = []
        for mname in bundle.load_order:
            mdir = all_mod_dirs[mname]
            for rel_d in bundle.modules[mname].native_lib_dirs:
                cand = mdir / rel_d
                if cand.is_dir() and cand not in lib_dirs:
                    lib_dirs.append(cand)
            for default_sub in ("libs/arm64-v8a", "libs/arm64-v8a/ohos", "libs/arm64-v8a/runtime"):
                cand = mdir / default_sub
                if cand.is_dir() and cand not in lib_dirs:
                    lib_dirs.append(cand)
            mj_file = mdir / "module.json"
            if mj_file.is_file():
                try:
                    mj_data = json.loads(mj_file.read_text("utf-8", errors="replace"))
                    mod_obj = mj_data.get("module") or {}
                    rm = mod_obj.get("routerMap")
                    if isinstance(rm, str) and rm:
                        pname = rm[len("$profile:"):] if rm.startswith("$profile:") else rm
                        pf = mdir / "resources" / "base" / "profile" / f"{pname}.json"
                        if pf.is_file() and str(pf) not in router_maps:
                            router_maps.append(str(pf))
                    ast = mod_obj.get("appStartup")
                    if isinstance(ast, str) and ast:
                        pname = ast[len("$profile:"):] if ast.startswith("$profile:") else ast
                        pf = mdir / "resources" / "base" / "profile" / f"{pname}.json"
                        if pf.is_file() and str(pf) not in app_startups:
                            app_startups.append(str(pf))
                except Exception:
                    pass

        self._router_maps = router_maps
        self._app_startups = app_startups
        self._unpacked_entry_dir = entry_dir
        return (entry_dir, loader_json, ab_name, ab_path, initial_page, lib_dirs)

    def start(
        self,
        bundle: AppBundle,
        sandbox: AppSandbox,
        device: DeviceProfile,
        ability: Optional[str] = None,
    ) -> None:
        if sys.platform != "darwin":
            raise RuntimeError("macOS ArkUI runtime engine requires macOS ARM64; use --engine builtin on Linux")
        if self.runtime_bin_dir is None:
            raise RuntimeError(
                f"Standalone OpenHarmony ArkUI runtime not found for {platform_tag()} "
                f"(checked HAPSIM_RUNTIME_DIR, work/runtime/{platform_tag()}/, ~/.hapsim/runtime/{platform_tag()}/). "
                "Run './hapsim runtime status' for setup details."
            )
        if not bundle.all_plaintext:
            raise RuntimeError(
                f"Bundle {bundle.bundle_name} contains CodeProtect-encrypted modules ({bundle.encryption_summary}); "
                "decrypt first or inspect with --engine builtin"
            )

        self.bundle = bundle
        self.sandbox = sandbox
        self.device = device
        self.active_ability = ability or bundle.main_ability or "EntryAbility"
        self._stop_ev.clear()

        entry_dir, loader_json, ab_name, ab_path, initial_page, lib_dirs = self._prepare_workspace(bundle, sandbox)
        self.active_ability = ab_name
        ets_dir = entry_dir / "ets"
        if not (ets_dir / "modules.abc").is_file():
            raise RuntimeError(f"Unpacked entry module lacks ets/modules.abc: {ets_dir}")

        previewer_bin = ensure_adhoc_previewer(self.root, self.runtime_bin_dir, sandbox.state_dir)
        self.bridge_dylib = find_bridge_dylib(self.root)

        ws_port = _find_free_port()
        dbg_port = _find_free_port()
        sock_name = f"hapsim_{os.getpid()}_{int(time.time() * 1000) % 100000}"

        self._pipe = _CommandPipeServer(sock_name)
        self._ws = _WsFrameClient(ws_port, on_frame=self._on_ws_frame)

        pages_name = "main_pages"
        entry_mod = bundle.get_entry()
        if entry_mod and entry_mod.pages_ref.startswith("$profile:"):
            pages_name = entry_mod.pages_ref.split(":", 1)[1]

        dev_type = device.device_type if device.device_type in ("phone", "tablet", "wearable", "tv", "car", "2in1") else "phone"
        orig_w, orig_h = device.orig_width, device.orig_height
        cr_w, cr_h = device.width, device.height

        # Build standalone self-contained polyfill directory (zero external SDK fallback)
        hsp_dir: Optional[Path] = None
        if os.environ.get("HAPSIM_NO_POLYFILL") != "1":
            overlay_dir = sandbox.tmp_dir / "standalone_polyfill"
            try:
                poly_script = self.root / "polyfills" / "build_polyfill.py"
                if poly_script.is_file():
                    import polyfills.build_polyfill as bp_mod

                    prep_fn = getattr(bp_mod, "prepare_standalone_polyfill_dir", None) or getattr(
                        bp_mod, "prepare_hsp_overlay", None
                    )
                    if prep_fn is not None:
                        hsp_dir = Path(
                            prep_fn(
                                overlay_dir, app_dir=entry_dir, width=orig_w, height=orig_h, density=device.density_dpi
                            )
                        )
                        self._log(f"Prepared standalone polyfill dir -> {hsp_dir}")
            except Exception as e:
                self._log(f"Standalone polyfill helper skipped ({e}); building minimal local polyfill dir")
            if hsp_dir is None:
                hsp_dir = _build_minimal_standalone_polyfill_dir(self.root, overlay_dir)
                if hsp_dir is not None:
                    self._log(f"Prepared minimal standalone polyfill dir -> {hsp_dir}")

        # Previewer's CommandParser::IsAppNameValid rejects non-ASCII characters (e.g. "美团")
        # for `-n`; keep the Mac window title localized while passing an ASCII module/app token to `-n`.
        raw_n = (entry_mod.module_name if entry_mod and entry_mod.module_name else bundle.bundle_name) or "HapSim"
        safe_app_name = re.sub(r"[^A-Za-z0-9_.-]", "_", raw_n)[:64] or "HapSim"

        # Create <sandbox>/.idea/previewer/config.json and pass `-f` so JsAppImpl::SetSimulatorCommonParams
        # sets a valid writable `Options.previewPath` (populating C++ AbilityContext filesDir/cacheDir).
        idea_preview_dir = sandbox.slot_dir / ".idea" / "previewer"
        idea_preview_dir.mkdir(parents=True, exist_ok=True)
        preview_cfg_file = idea_preview_dir / "config.json"
        if not preview_cfg_file.is_file():
            preview_cfg_file.write_text("{}", encoding="utf-8")

        cmd = [
            str(previewer_bin),
            "-j", str(ets_dir),
            "-arp", str(entry_dir),
            "-f", str(preview_cfg_file),
            "-s", sock_name,
            "-or", str(orig_w), str(orig_h),
            "-cr", str(cr_w), str(cr_h),
            "-n", safe_app_name,
            "-device", dev_type,
            "-shape", "rect",
            "-sd", str(device.density_dpi),
            "-av", "ACE_2_0",
            "-pm", "Stage",
            "-url", initial_page,
            "-pages", pages_name,
            "-cm", self.appearance,
            "-o", device.orientation,
            "-l", "zh_CN",
            "-sm", "dynamic",
            "-refresh", "full",
            "-lws", str(ws_port),
            "-ljPath", str(loader_json),
            "-d",
            "-p", str(dbg_port),
            "-abp", ab_path,
            "-abn", ab_name,
        ]
        if hsp_dir is not None:
            cmd += ["-hsp", str(hsp_dir)]

        env = os.environ.copy()
        if self.bridge_dylib is not None:
            bridge_real = self.bridge_dylib.resolve()
            prev_dyld = env.get("DYLD_INSERT_LIBRARIES", "")
            env["DYLD_INSERT_LIBRARIES"] = (
                f"{bridge_real}:{prev_dyld}" if prev_dyld else str(bridge_real)
            )
            ark_dir = bridge_real.parent
        else:
            ark_dir = (self.root / "native" / "bridge" / "build").resolve()

        # Prepend DYLD_LIBRARY_PATH with local patched libark_jsruntime.dylib ONLY when its
        # ABI/size matches the active runtime bundle (avoiding cross-version SIGSEGV),
        # followed by standalone runtime lib/bin dirs (open-source ANGLE, ArkUI, etc.).
        dyld_parts: List[str] = []
        patched_ark = ark_dir / "libark_jsruntime.dylib"
        runtime_ark = self.runtime_bin_dir / "libark_jsruntime.dylib"
        use_local_ark = False
        if os.environ.get("HAPSIM_NO_PATCHED_ARK") != "1" and patched_ark.is_file():
            if not runtime_ark.is_file():
                use_local_ark = True
            else:
                try:
                    # Same-origin ad-hoc re-signed patch differs slightly in CMS signature size (~100KB),
                    # whereas cross-version binaries differ by megabytes (>2MB).
                    use_local_ark = abs(patched_ark.stat().st_size - runtime_ark.stat().st_size) <= 512 * 1024
                except OSError:
                    use_local_ark = False
        if use_local_ark:
            dyld_parts.append(str(ark_dir))
            self._patched_ark_path = str(patched_ark)
            self._log(f"Enabled matching local libark_jsruntime via DYLD_LIBRARY_PATH={ark_dir}")
        else:
            self._patched_ark_path = ""
            if patched_ark.is_file() and runtime_ark.is_file():
                self._log(
                    f"Skipping mismatched local libark_jsruntime ({patched_ark.stat().st_size}B != "
                    f"runtime {runtime_ark.stat().st_size}B); using standalone runtime dylib"
                )
        for rt_lib_dir in find_engine_lib_dirs(self.root):
            s = str(rt_lib_dir)
            if s not in dyld_parts:
                dyld_parts.append(s)
        if dyld_parts:
            prev_lib_path = env.get("DYLD_LIBRARY_PATH", "")
            joined_dyld = ":".join(dyld_parts)
            env["DYLD_LIBRARY_PATH"] = f"{joined_dyld}:{prev_lib_path}" if prev_lib_path else joined_dyld
        if self.runtime_dir is not None:
            env.setdefault("HAPSIM_RUNTIME_DIR", str(self.runtime_dir))
        elif self.runtime_bin_dir is not None:
            env.setdefault("HAPSIM_RUNTIME_DIR", str(self.runtime_bin_dir.parent))
        if lib_dirs:
            joined = ":".join(str(d) for d in lib_dirs)
            env["HAPSIM_APP_LIB_DIRS"] = joined
            env["HAPSIM_LIB_DIRS"] = joined
            env["HAPSIM_NATIVE_LIB_DIR"] = str(lib_dirs[0])
        if self.elf_bridge.lib_path.is_file():
            env["HAPSIM_ELF_LIB"] = str(self.elf_bridge.lib_path)
            env["HAPSIM_ELF_DYLIB"] = str(self.elf_bridge.lib_path)
        env["HAPSIM_BUNDLE_NAME"] = bundle.bundle_name
        env["HAPSIM_MODULE_NAME"] = entry_mod.module_name if entry_mod else "entry"
        env["HAPSIM_ABILITY_NAME"] = ab_name
        env["HAPSIM_SANDBOX_ROOT"] = str(sandbox.slot_dir)
        env["HAPSIM_SANDBOX_DIR"] = str(sandbox.slot_dir)
        env.setdefault("HAPSIM_FIX_RELEASE_INSPECTOR", "1")
        if len(bundle.load_order) > 1:
            env["HAPSIM_ALL_MODULES"] = ":".join(bundle.load_order)
        if getattr(self, "_router_maps", None):
            env["HAPSIM_ROUTER_MAP_JSON"] = ":".join(self._router_maps)
        if getattr(self, "_app_startups", None):
            env["HAPSIM_APP_STARTUP_JSON"] = ":".join(self._app_startups)
        rawfile_dir = entry_dir / "resources" / "rawfile"
        if rawfile_dir.is_dir():
            env["HAPSIM_RAWFILE_ROOT"] = str(rawfile_dir)
        poly_dir = self.root / "polyfills"
        if poly_dir.is_dir():
            env["HAPSIM_POLYFILL_DIR"] = str(poly_dir)
        # Prefer the per-app patched standalone hapsim_polyfill.abc produced by
        # prepare_standalone_polyfill_dir (contains 32KB injected module.json + viewport slot).
        poly_abc: Optional[Path] = None
        if hsp_dir is not None:
            for cand_abc in (hsp_dir / "hapsim_polyfill.abc", hsp_dir / "apiMock" / "hapsim_polyfill.abc"):
                if cand_abc.is_file():
                    poly_abc = cand_abc
                    break
        if poly_abc is None:
            cand_build = poly_dir / "build" / "hapsim_polyfill.abc"
            if cand_build.is_file():
                poly_abc = cand_build
        if poly_abc is not None:
            env["HAPSIM_POLYFILL_ABC"] = str(poly_abc)
        if self.webview_sock_path:
            env["HAPSIM_WEBVIEW_SOCK"] = str(self.webview_sock_path)
        env["HAPSIM_PARENT_PID"] = str(os.getpid())

        self._log(
            f"Launching Previewer ({previewer_bin.name}) bundle={bundle.bundle_name} "
            f"ability={ab_name} ({ab_path}) bridge={self.bridge_dylib.name if self.bridge_dylib else 'none'} "
            f"lib_dirs={len(lib_dirs)}"
        )

        self._proc = subprocess.Popen(
            cmd,
            cwd=str(self.runtime_bin_dir),
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            encoding="utf-8",
            errors="replace",
            bufsize=1,
            start_new_session=True,
        )
        _register_active_previewer(self._proc)

        threading.Thread(
            target=self._pump_stdout, name="hapsim-previewer-log", daemon=True
        ).start()
        threading.Thread(
            target=_cdp_auto_resume, args=(dbg_port, self._stop_ev, self._log),
            name="hapsim-previewer-cdp", daemon=True,
        ).start()

        self._emit_event("ability", f"{bundle.bundle_name}/{ab_name}")

        # Wait for first rendered frame (default 35s to cover commercial apps cold-loading 60+ ELFs)
        first_frame_timeout = float(os.environ.get("HAPSIM_FIRST_FRAME_TIMEOUT", "35.0"))
        deadline = time.monotonic() + first_frame_timeout
        while time.monotonic() < deadline and not self._stop_ev.is_set():
            if self._ws.wait_frame(min_count=1, timeout=0.25):
                self._log(f"First ArkUI frame received: {self._ws.last_meta}")
                return
            if self._proc.poll() is not None:
                tail = " | ".join(list(self._logs)[-10:])
                raise RuntimeError(f"Previewer exited early (rc={self._proc.returncode}): {tail}")

        if self._stop_ev.is_set():
            self._log("Startup interrupted by stop signal; aborting wait for first frame")
            return
        self._log("WARNING: Timed out waiting for first Previewer frame; continuing in live mode")

    def _pump_stdout(self) -> None:
        if not self._proc or not self._proc.stdout:
            return
        try:
            for raw in self._proc.stdout:
                line = raw.rstrip()
                if line:
                    self._log(line)
        except Exception as e:
            self._log(f"stdout pump ended: {e}")

    def _on_ws_frame(self, meta: Dict[str, Any], jpg: bytes) -> None:
        self._dirty = False
        if self._frame_sink is not None:
            self._frame_sink(jpg, int(meta["compress_w"]), int(meta["compress_h"]))

    def render_frame(self) -> Tuple[bytearray | bytes, int, int]:
        # Previewer pushes JPEG frames directly via set_frame_sink -> DisplayBackend.present_jpeg.
        # Return empty buffer to signal no software BGRA redraw is needed.
        return (b"", self.device.width, self.device.height)

    def get_latest_jpeg(self) -> bytes:
        return self._ws.last_jpeg if self._ws else b""

    def _to_previewer_xy(self, x: float, y: float) -> Tuple[float, float]:
        """Map host viewport/compressed pixels (-cr) to Previewer physical pixels (-or)."""
        sx = self.device.orig_width / max(1, self.device.width)
        sy = self.device.orig_height / max(1, self.device.height)
        return (float(x) * sx, float(y) * sy)

    def dispatch_touch(
        self,
        action: str,
        x: float,
        y: float,
        pointer_id: int = 0,
        wait_reply: Optional[bool] = None,
    ) -> None:
        if not self._pipe:
            self._log(f"WARNING: drop touch {action}({x:.1f},{y:.1f}) — command pipe not connected")
            return
        cmd_map = {"down": "MousePress", "move": "MouseMove", "up": "MouseRelease"}
        cmd = cmd_map.get(action)
        if not cmd:
            return
        px, py = self._to_previewer_xy(x, y)
        wait = (action in ("down", "up")) if wait_reply is None else bool(wait_reply)
        if action in ("down", "up"):
            self._log(
                f"input {cmd} dev=({x:.1f},{y:.1f}) -> previewer=({px:.1f},{py:.1f}) "
                f"[vp={self.device.width}x{self.device.height} or={self.device.orig_width}x{self.device.orig_height}]"
            )
        self._pipe.send(cmd, "action", {"x": px, "y": py}, wait_reply=wait, timeout=2.0)
        if action == "up":
            self._emit_event("tap", f"({int(round(px))},{int(round(py))})")

    def dispatch_wheel(self, x: float, y: float, delta_y: float) -> None:
        if not self._pipe or delta_y == 0.0:
            return
        # Emulate a smooth, properly-timed vertical flick whose displacement (>52% height)
        # and release velocity cleanly cross ArkUI Swiper's page-flip threshold (e.g. Douyin /
        # Kuaishou full-screen vertical video feeds) as well as Scroll/List views.
        h = float(max(200, self.device.height))
        sign = 1.0 if delta_y > 0 else -1.0
        mag = min(h * 0.62, max(h * 0.54, abs(delta_y) * h * 0.28))
        dy = sign * mag
        if sign < 0:
            y1 = min(h * 0.80, max(h * 0.66, y))
        else:
            y1 = max(h * 0.20, min(h * 0.34, y))
        y2 = max(h * 0.12, min(h * 0.88, y1 + dy))
        px, py1 = self._to_previewer_xy(x, y1)
        _, py2 = self._to_previewer_xy(x, y2)
        self._pipe.send("MousePress", "action", {"x": px, "y": py1}, wait_reply=False)
        steps = 10
        for i in range(1, steps + 1):
            t = i / float(steps)
            yy = py1 + (py2 - py1) * t
            time.sleep(0.015)
            self._pipe.send("MouseMove", "action", {"x": px, "y": yy}, wait_reply=False)
        time.sleep(0.008)
        self._pipe.send("MouseRelease", "action", {"x": px, "y": py2}, wait_reply=False)

    def _send_key_pair(
        self,
        code: int,
        pressed: List[int],
        key_string: str = "",
        wait_reply: bool = False,
    ) -> None:
        if not self._pipe or code < 2000 or code > 2119:
            return
        # Note: KeyPressCommand::IsKeyArgsValid() rejects an empty pressedCodes array, so both
        # KEY_DOWN (0) and KEY_UP (1) MUST carry the non-empty pressedCodes list.
        pc = [c for c in pressed if 2000 <= c <= 2119] or [code]
        for act in (0, 1):
            self._pipe.send(
                "KeyPress",
                "action",
                {
                    "isInputMethod": False,
                    "keyCode": code,
                    "keyAction": act,
                    "pressedCodes": pc,
                    "keyString": key_string,
                },
                wait_reply=wait_reply,
                timeout=2.0,
            )

    def _paste_via_clipboard(self, text: str) -> None:
        """Paste arbitrary Unicode (e.g. CJK) into focused ArkUI TextInput via macOS clipboard
        + Meta+V (2076 + 2038), preserving and restoring the user's previous clipboard contents."""
        if not text or not self._pipe:
            return
        if sys.platform != "darwin":
            return
        prev: Optional[bytes] = None
        try:
            res = subprocess.run(["pbpaste"], capture_output=True, timeout=1.0)
            if res.returncode == 0:
                prev = res.stdout
        except Exception:
            prev = None
        try:
            subprocess.run(["pbcopy"], input=text.encode("utf-8"), check=True, timeout=1.0)
            self._send_key_pair(_OHOS_KEY_V, [_OHOS_KEY_META_LEFT, _OHOS_KEY_V], "v", wait_reply=True)
            # Give Previewer UI thread a brief window to read NSPasteboard before restoring
            time.sleep(0.08)
        except Exception as e:
            self._log(f"clipboard paste fallback failed: {e}")
        finally:
            if prev is not None:
                try:
                    subprocess.run(["pbcopy"], input=prev, check=False, timeout=1.0)
                except Exception:
                    pass

    def dispatch_key(self, key_name: str, modifiers: int = 0, wait_reply: bool = False) -> None:
        if not self._pipe:
            return
        raw = key_name.strip()
        if not raw:
            return
        kn = raw.upper()
        mods = int(modifiers)

        # Support chord syntax like "CMD+V", "META+A", "CTRL+C", "SHIFT+LEFT"
        if "+" in kn and len(kn) > 1:
            parts = [p.strip() for p in kn.split("+") if p.strip()]
            kn = parts[-1]
            for p in parts[:-1]:
                if p in ("SHIFT",):
                    mods |= _MOD_SHIFT
                elif p in ("ALT", "OPT", "OPTION"):
                    mods |= _MOD_ALT
                elif p in ("CTRL", "CONTROL"):
                    mods |= _MOD_CTRL
                elif p in ("CMD", "COMMAND", "META", "SUPER"):
                    mods |= _MOD_META

        if kn in ("BACK", "ESC", "ESCAPE", "2") and mods == 0:
            self.dispatch_back()
            return
        if kn == "PASTE":
            self._send_key_pair(_OHOS_KEY_V, [_OHOS_KEY_META_LEFT, _OHOS_KEY_V], "v", wait_reply=wait_reply)
            self._emit_event("key", "PASTE")
            return

        code = int(kn) if kn.isdigit() else OHOS_KEYCODES.get(kn, 0)
        if code <= 0 and len(raw) == 1 and mods == 0:
            self.dispatch_text(raw)
            return
        if code <= 0:
            self._log(f"Unknown key ignored: {key_name!r}")
            return

        pressed: List[int] = []
        if mods & _MOD_SHIFT:
            pressed.append(_OHOS_KEY_SHIFT_LEFT)
        if mods & _MOD_ALT:
            pressed.append(_OHOS_KEY_ALT_LEFT)
        if mods & _MOD_CTRL:
            # ArkUI on macOS binds TextInput shortcuts (A/C/V/X/Z) to META; keep CTRL for non-edit or map if needed
            pressed.append(_OHOS_KEY_CTRL_LEFT)
        if mods & _MOD_META:
            pressed.append(_OHOS_KEY_META_LEFT)
        pressed.append(code)

        self._send_key_pair(code, pressed, raw, wait_reply=wait_reply)
        self._emit_event("key", f"{kn}(m={mods})" if mods else kn)

    def dispatch_text(self, text: str) -> None:
        if not self._pipe or not text:
            return
        # IMPORTANT: In Previewer -d (Stage Simulator) mode, JsAppImpl::DispatchInputMethodEvent
        # dereferences a NULL AceAbility* (SIGSEGV). Always use isInputMethod=False KeyEvent for
        # ASCII characters and safe NSPasteboard + Meta+V for non-ASCII (CJK/Unicode) runs.
        non_ascii_buf: List[str] = []

        def _flush_non_ascii() -> None:
            if non_ascii_buf:
                self._paste_via_clipboard("".join(non_ascii_buf))
                non_ascii_buf.clear()

        for ch in text:
            spec = _ASCII_TO_OHOS_KEY.get(ch)
            if spec is not None:
                _flush_non_ascii()
                code, shift = spec
                pressed = [_OHOS_KEY_SHIFT_LEFT, code] if shift else [code]
                self._send_key_pair(code, pressed, ch, wait_reply=False)
            elif ord(ch) >= 0x80:
                non_ascii_buf.append(ch)
        _flush_non_ascii()
        self._emit_event("text", f"len={len(text)}")

    def dispatch_back(self) -> bool:
        if not self._pipe:
            return False
        self._pipe.send("BackClicked", "action", {}, wait_reply=True, timeout=2.0)
        self._emit_event("back", "BackClicked")
        return True

    def launch_ability(self, ability_name: str) -> bool:
        self.active_ability = ability_name
        self._log(f"launch_ability requested: {ability_name}")
        return True

    def set_appearance(self, mode: str) -> str:
        m = mode.lower().strip()
        if m == "toggle":
            self.appearance = "dark" if self.appearance == "light" else "light"
        elif m in ("light", "dark"):
            self.appearance = m
        if self._pipe:
            self._pipe.send("ColorMode", "set", {"ColorMode": self.appearance}, wait_reply=True, timeout=2.0)
        self._emit_event("appearance", self.appearance)
        return self.appearance

    def resize(self, device: DeviceProfile) -> None:
        old_orient = self.device.orientation
        self.device = device
        if not self._pipe:
            return
        if device.orientation != old_orient:
            self._pipe.send("Orientation", "set", {"Orientation": device.orientation}, wait_reply=True, timeout=2.0)
        else:
            self._pipe.send(
                "ResolutionSwitch",
                "action",
                {
                    "originWidth": device.width,
                    "originHeight": device.height,
                    "width": device.width,
                    "height": device.height,
                    "screenDensity": device.density_dpi,
                },
                wait_reply=False,
            )

    def get_ui_tree(self) -> List[UiNode]:
        if not self._pipe or not self._ws or self._ws.frame_count <= 0:
            return self._last_ui_nodes
        if self._proc is not None and self._proc.poll() is not None:
            return self._last_ui_nodes
        rep = self._pipe.send("inspector", "action", {}, wait_reply=True, timeout=4.0)
        if not rep:
            return self._last_ui_nodes
        res = rep.get("result")
        if res is None:
            return self._last_ui_nodes
        raw_str = res if isinstance(res, str) else json.dumps(res)
        self._last_inspector_raw_len = len(raw_str)
        nodes = arkui_inspector_to_uinodes(res, (self.device.orig_width, self.device.orig_height))
        if nodes and (self.device.orig_width != self.device.width or self.device.orig_height != self.device.height):
            sx = self.device.width / max(1, self.device.orig_width)
            sy = self.device.height / max(1, self.device.orig_height)

            def _scale_tree(n: UiNode) -> None:
                l, t, r, b = n.bounds
                n.bounds = (int(round(l * sx)), int(round(t * sy)), int(round(r * sx)), int(round(b * sy)))
                for c in n.children:
                    _scale_tree(c)

            for root_n in nodes:
                _scale_tree(root_n)
        if nodes:
            self._last_ui_nodes = nodes
        return self._last_ui_nodes

    def get_logs(self, limit: int = 100) -> List[str]:
        items = list(self._logs)
        return items[-limit:] if limit > 0 else items

    def clear_logs(self) -> None:
        self._logs.clear()

    def get_events(self, since: int = 0) -> Tuple[List[Dict[str, Any]], int]:
        evs = [e for e in self._events if e["seq"] > since]
        return evs, self._ev_seq

    def get_state_summary(self) -> Dict[str, Any]:
        return {
            "engine": self.engine_name,
            "ability": self.active_ability,
            "appearance": self.appearance,
            "previewerPid": self._proc.pid if self._proc else 0,
            "previewerFrames": self._ws.frame_count if self._ws else 0,
            "bridgeDylib": str(self.bridge_dylib) if self.bridge_dylib else "",
            "patchedArkRuntime": self._patched_ark_path,
            "inspectorRawLen": self._last_inspector_raw_len,
            "uptimeMs": int((time.time() - self._started_at) * 1000),
            "elfLoader": self.elf_bridge.status_dict(),
        }

    def is_dirty(self) -> bool:
        return self._dirty

    def request_stop(self) -> None:
        """Signal-safe non-blocking hint to interrupt startup waits immediately."""
        self._stop_ev.set()

    def stop(self, fast: bool = False) -> None:
        self._stop_ev.set()
        with self._stop_lock:
            proc = self._proc
            self._proc = None
            pipe = self._pipe
            self._pipe = None
            ws = self._ws
            self._ws = None

        if proc is not None:
            _reap_previewer_proc(proc, pipe=pipe, fast=fast)
            _unregister_active_previewer(proc)
        if ws is not None:
            try:
                ws.close()
            except Exception:
                pass
        if pipe is not None:
            try:
                pipe.close()
            except Exception:
                pass


# ---------------------------------------------------------------- Child process group cleanup

_ACTIVE_PROCS_LOCK = threading.Lock()
_ACTIVE_PREVIEWER_PROCS: Set[subprocess.Popen] = set()


def _register_active_previewer(proc: subprocess.Popen) -> None:
    with _ACTIVE_PROCS_LOCK:
        _ACTIVE_PREVIEWER_PROCS.add(proc)


def _unregister_active_previewer(proc: subprocess.Popen) -> None:
    with _ACTIVE_PROCS_LOCK:
        _ACTIVE_PREVIEWER_PROCS.discard(proc)


def _signal_proc_group(proc: subprocess.Popen, sig: int) -> None:
    """Deliver signal to the child's own process group (when started with start_new_session=True),
    falling back to signaling the direct PID."""
    pid = proc.pid
    if pid and hasattr(os, "killpg"):
        try:
            os.killpg(pid, sig)
            return
        except ProcessLookupError:
            return
        except OSError:
            pass
    try:
        if sig == signal.SIGKILL:
            proc.kill()
        else:
            proc.terminate()
    except OSError:
        pass


def _reap_previewer_proc(
    proc: subprocess.Popen,
    pipe: Optional[_CommandPipeServer] = None,
    fast: bool = False,
) -> None:
    """Reliably stop Previewer and its entire process group within a bounded deadline so
    SIGTERM / --exit-after-first-frame / errors never leave ppid=1 orphan Previewer_adhoc."""
    if pipe is not None and proc.poll() is None:
        try:
            pipe.send("exit", "action", wait_reply=False)
        except Exception:
            pass
        exit_wait = 0.25 if fast else 0.6
        try:
            proc.wait(timeout=exit_wait)
        except subprocess.TimeoutExpired:
            pass

    if proc.poll() is None:
        _signal_proc_group(proc, signal.SIGTERM)
        term_wait = 0.35 if fast else 0.6
        try:
            proc.wait(timeout=term_wait)
        except subprocess.TimeoutExpired:
            pass

    if proc.poll() is None:
        _signal_proc_group(proc, signal.SIGKILL)
        try:
            proc.wait(timeout=1.0)
        except subprocess.TimeoutExpired:
            pass

    if proc.stdout is not None:
        try:
            proc.stdout.close()
        except Exception:
            pass


def _cleanup_active_previewers_atexit() -> None:
    with _ACTIVE_PROCS_LOCK:
        procs = list(_ACTIVE_PREVIEWER_PROCS)
        _ACTIVE_PREVIEWER_PROCS.clear()
    for proc in procs:
        if proc.poll() is None:
            _reap_previewer_proc(proc, pipe=None, fast=True)


atexit.register(_cleanup_active_previewers_atexit)
