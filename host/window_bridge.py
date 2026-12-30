#!/usr/bin/env python3
"""Cross-platform DisplayBackend abstraction for hapsim.

- macOS ARM64: MacNativeDisplayBackend -> native/window/libhapsim_window.dylib
  (Cocoa + 3-IOSurface ring + 120fps CADisplayLink + ImageIO PNG + H.264 recording,
   supporting both interactive Mac windows and headless offscreen mode).
- Linux ARM64 (RK3588, cloud ARM64, Docker linux/arm64) & portable fallback:
  HeadlessDisplayBackend -> pure-stdlib thread-safe BGRA framebuffer + lossless PNG
  encoder + optional mmap/SHM frame export (ready for linux/ Web stream & X11/Wayland).
"""

from __future__ import annotations

import abc
import collections
import ctypes
import os
import struct
import subprocess
import sys
import threading
import time
import zlib
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Deque, Dict, Optional, Tuple


# Event type constants (must match native/window/hapsim_window.h)
EV_NONE = 0
EV_TOUCH_DOWN = 1
EV_TOUCH_UP = 2
EV_TOUCH_MOVE = 3
EV_WHEEL = 4
EV_BACK = 5
EV_HOME = 6
EV_CLOSE = 7
EV_CHAR = 8
EV_KEY = 9
EV_COMMAND = 10
EV_TOUCH2_DOWN = 11
EV_TOUCH2_MOVE = 12
EV_TOUCH2_UP = 13
EV_RESIZE = 14

# Key modifier bitmask (must match HAPSIM_MOD_* in native/window/hapsim_window.h)
MOD_SHIFT = 1
MOD_ALT = 2
MOD_CTRL = 4
MOD_META = 8

# Window modes
WIN_FRONT = 0
WIN_NOFOCUS = 1
WIN_BACKGROUND = 2
WIN_MINIMIZED = 3
WIN_HIDDEN = 4

WINDOW_MODE_NAMES = {
    "front": WIN_FRONT,
    "nofocus": WIN_NOFOCUS,
    "background": WIN_BACKGROUND,
    "minimized": WIN_MINIMIZED,
    "hidden": WIN_HIDDEN,
}

# Menu command tags
CMD_SCREENSHOT = 1
CMD_RECORD_TOGGLE = 2
CMD_ROTATE_LEFT = 3
CMD_ROTATE_RIGHT = 4
CMD_APPEARANCE = 5
CMD_DEVICE_PHONE = 6
CMD_DEVICE_FOLDABLE = 7
CMD_DEVICE_TABLET = 8
CMD_HOME = 9
CMD_BACK = 10


@dataclass
class WindowEvent:
    type: int
    x: float
    y: float
    v: float
    nanos: int


class DisplayBackend(abc.ABC):
    """Platform-independent display & input sink implemented by macOS Cocoa/IOSurface,
    Linux headless/SHM/Web-stream, and optional X11/Wayland backends."""

    backend_name: str = "abstract"
    width: int = 0
    height: int = 0
    scale: float = 1.5
    headless: bool = True

    @abc.abstractmethod
    def present_bgra(self, bgra: bytes | bytearray | memoryview, width: int, height: int, stride: int = 0) -> int:
        ...

    def present_jpeg(self, jpeg_bytes: bytes | bytearray | memoryview) -> int:
        return -1

    def present_iosurface_id(self, surface_id: int) -> int:
        return -1

    def set_shm_out(self, path: Optional[str | Path]) -> int:
        return -1

    @abc.abstractmethod
    def save_png(self, path: str | Path) -> int:
        ...

    @abc.abstractmethod
    def copy_bgra(self) -> Tuple[bytes, int, int]:
        ...

    def record_start(self, path: str | Path) -> int:
        return -1

    def record_stop(self) -> int:
        return -1

    @abc.abstractmethod
    def post_event(self, ev_type: int, x: float = 0.0, y: float = 0.0, v: float = 0.0) -> int:
        ...

    @abc.abstractmethod
    def poll_event(self) -> Optional[WindowEvent]:
        ...

    @abc.abstractmethod
    def wait_event(self, seen_seq: int, timeout_ms: int = 50) -> int:
        ...

    @abc.abstractmethod
    def event_seq(self) -> int:
        ...

    def pump_events(self, timeout_ms: int = 8) -> None:
        pass

    def run_loop(self) -> None:
        pass

    def stop(self) -> None:
        pass

    @abc.abstractmethod
    def resize(self, width: int, height: int, scale: float = 0.0) -> int:
        ...

    def set_title(self, title: str, subtitle: str = "") -> None:
        pass

    def set_mode(self, mode: str) -> None:
        pass

    def set_float(self, enabled: bool) -> None:
        pass

    def set_system_bars(self, status_px: int, nav_px: int, dark_status: bool, dark_nav: bool) -> None:
        pass

    def set_cursor(self, x: float, y: float, pressed: bool, hide: bool = False) -> None:
        pass

    def get_view_size(self) -> Tuple[float, float]:
        sc = self.scale if self.scale > 0.1 else 1.0
        return (float(self.width) / sc, float(self.height) / sc)

    def map_view_point(self, vx: float, vy: float, vw: float, vh: float) -> Tuple[float, float]:
        if vw <= 0.5 or vh <= 0.5 or self.width <= 0 or self.height <= 0:
            return (vx * self.scale, vy * self.scale)
        dx = max(0.0, min(float(self.width - 1), (vx / vw) * self.width))
        dy = max(0.0, min(float(self.height - 1), (vy / vh) * self.height))
        return (dx, dy)

    def inject_view_mouse(self, ev_type: int, vx: float, vy: float) -> int:
        vw, vh = self.get_view_size()
        dx, dy = self.map_view_point(vx, vy, vw, vh)
        return self.post_event(ev_type, dx, dy, 0.0)

    # Native WKWebView overlay methods (implemented on macOS Cocoa backend; no-op elsewhere)
    def supports_webview(self) -> bool:
        return False

    def webview_set_callback(self, cb: Optional[Any]) -> None:
        pass

    def webview_create(self, web_id: int, x: float, y: float, w: float, h: float, user_agent: str = "") -> int:
        return -1

    def webview_set_frame(
        self, web_id: int, x: float, y: float, w: float, h: float, orig_w: float = 0.0, orig_h: float = 0.0
    ) -> int:
        return -1

    def webview_set_visible(self, web_id: int, visible: bool) -> int:
        return -1

    def webview_set_user_agent(self, web_id: int, user_agent: str) -> int:
        return -1

    def webview_load_url(self, web_id: int, url: str, headers_json: str = "") -> int:
        return -1

    def webview_load_data(
        self, web_id: int, data: str, mime_type: str = "text/html", encoding: str = "utf-8", base_url: str = "about:blank"
    ) -> int:
        return -1

    def webview_eval_js(self, web_id: int, script: str, req_id: int = 0) -> int:
        return -1

    def webview_set_cookie(self, url: str, cookie_str: str) -> int:
        return -1

    def webview_register_proxy(self, web_id: int, obj_name: str, methods_json: str = "[]") -> int:
        return -1

    def webview_reply_js_bridge(self, web_id: int, call_id: int, result_json: str = "null") -> int:
        return -1

    def webview_navigate(self, web_id: int, action: str) -> int:
        return -1

    def webview_destroy(self, web_id: int) -> int:
        return -1

    @abc.abstractmethod
    def get_stats(self) -> Dict[str, Any]:
        ...

    @abc.abstractmethod
    def close(self) -> None:
        ...


# ---------------------------------------------------------------- Pure-stdlib PNG encoder (for Linux/portable backend)

def _png_chunk(tag: bytes, payload: bytes) -> bytes:
    crc = zlib.crc32(tag)
    crc = zlib.crc32(payload, crc) & 0xFFFFFFFF
    return struct.pack(">I", len(payload)) + tag + payload + struct.pack(">I", crc)


def encode_bgra_to_png(bgra: bytes, width: int, height: int) -> bytes:
    """Lossless RGBA PNG encoder from BGRA pixel buffer using Python stdlib only."""
    row_len = width * 4
    # Convert BGRA -> RGBA and prepend PNG filter byte 0 per scanline
    raw = bytearray((row_len + 1) * height)
    dst_pos = 0
    for y in range(height):
        raw[dst_pos] = 0
        dst_pos += 1
        src_off = y * row_len
        row = bgra[src_off : src_off + row_len]
        # Swap B and R in slice assignments (fast C-level slice copy in CPython)
        out_row = bytearray(row)
        out_row[0::4] = row[2::4]
        out_row[2::4] = row[0::4]
        raw[dst_pos : dst_pos + row_len] = out_row
        dst_pos += row_len

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    idat = zlib.compress(bytes(raw), level=6)
    return b"\x89PNG\r\n\x1a\n" + _png_chunk(b"IHDR", ihdr) + _png_chunk(b"IDAT", idat) + _png_chunk(b"IEND", b"")


# ---------------------------------------------------------------- Portable / Linux ARM64 Headless & SHM Backend

class HeadlessDisplayBackend(DisplayBackend):
    """Cross-platform headless BGRA framebuffer backend (Linux ARM64 / CI / RK3588 / macOS fallback).

    Optionally mirrors every presented frame to a shared memory / file path (`shm_file`)
    with a 32-byte header: magic 'HFB1', version(u32), seq(u64), width(u32), height(u32),
    stride(u32), format(u32='BGRA') followed by raw BGRA pixels, enabling external Linux
    Web streamers or X11/Wayland viewers to read frames without touching the host loop.
    """

    backend_name = "headless-portable"

    def __init__(
        self,
        width: int,
        height: int,
        scale: float = 1.5,
        shm_file: Optional[str | Path] = None,
        **_ignored: Any,
    ):
        self.width = int(width)
        self.height = int(height)
        self.scale = float(scale)
        self.headless = True
        self._fb_lock = threading.Lock()
        self._bgra = bytes(self.width * self.height * 4)
        self._frames = 0
        self._shm_file = Path(shm_file).expanduser().resolve() if shm_file else None
        self._q_lock = threading.Lock()
        self._q_cond = threading.Condition(self._q_lock)
        self._queue: Deque[WindowEvent] = collections.deque(maxlen=4096)
        self._q_seq = 0
        self._q_dropped = 0
        self._closed = False

    def present_bgra(self, bgra: bytes | bytearray | memoryview, width: int, height: int, stride: int = 0) -> int:
        row = width * 4
        stride = stride or row
        if stride < row or width <= 0 or height <= 0:
            return -1
        raw = bytes(bgra)
        if stride == row:
            packed = raw[: row * height]
        else:
            out = bytearray(row * height)
            for y in range(height):
                out[y * row : (y + 1) * row] = raw[y * stride : y * stride + row]
            packed = bytes(out)

        with self._fb_lock:
            self.width = width
            self.height = height
            self._bgra = packed
            self._frames += 1
            seq = self._frames
            shm_path = self._shm_file

        if shm_path is not None:
            try:
                shm_path.parent.mkdir(parents=True, exist_ok=True)
                hdr = struct.pack("<4sIQIIII", b"HFB1", 1, seq, width, height, row, 0x42475241)
                tmp = shm_path.with_suffix(".tmp")
                with open(tmp, "wb") as f:
                    f.write(hdr)
                    f.write(packed)
                os.replace(tmp, shm_path)
            except OSError:
                pass
        return 0

    def set_shm_out(self, path: Optional[str | Path]) -> int:
        with self._fb_lock:
            self._shm_file = Path(path).expanduser().resolve() if path else None
        return 0

    def present_jpeg(self, jpeg_bytes: bytes | bytearray | memoryview) -> int:
        """Decode JPEG/PNG into BGRA (using macOS sips or optional Pillow) and present."""
        raw = bytes(jpeg_bytes)
        if not raw:
            return -1
        # Fast path: optional Pillow if installed on Linux
        try:
            import io
            from PIL import Image  # type: ignore

            im = Image.open(io.BytesIO(raw)).convert("RGBA")
            w, h = im.size
            rgba = im.tobytes()
            bgra = bytearray(rgba)
            bgra[0::4] = rgba[2::4]
            bgra[2::4] = rgba[0::4]
            return self.present_bgra(bgra, w, h, w * 4)
        except ImportError:
            pass
        # macOS fallback via built-in sips -> BMP
        if sys.platform == "darwin":
            import tempfile

            tmp_in = Path(tempfile.mktemp(prefix="hapsim-jpg-", suffix=".jpg"))
            tmp_bmp = tmp_in.with_suffix(".bmp")
            try:
                tmp_in.write_bytes(raw)
                subprocess.run(
                    ["sips", "-s", "format", "bmp", str(tmp_in), "--out", str(tmp_bmp)],
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                    check=True,
                )
                bmp = tmp_bmp.read_bytes()
                data_off = struct.unpack_from("<I", bmp, 10)[0]
                w, h_raw = struct.unpack_from("<ii", bmp, 18)
                bpp = struct.unpack_from("<H", bmp, 28)[0]
                top_down = h_raw < 0
                h = abs(h_raw)
                src_stride = ((w * (bpp // 8) + 3) // 4) * 4
                out = bytearray(w * h * 4)
                for y in range(h):
                    sy = y if top_down else (h - 1 - y)
                    row = bmp[data_off + sy * src_stride : data_off + (sy + 1) * src_stride]
                    if bpp == 32:
                        out[y * w * 4 : (y + 1) * w * 4] = row[: w * 4]
                    elif bpp == 24:
                        dst_off = y * w * 4
                        for x in range(w):
                            out[dst_off + x * 4 : dst_off + x * 4 + 3] = row[x * 3 : x * 3 + 3]
                            out[dst_off + x * 4 + 3] = 255
                return self.present_bgra(out, w, h, w * 4)
            except Exception:
                return -2
            finally:
                tmp_in.unlink(missing_ok=True)
                tmp_bmp.unlink(missing_ok=True)
        return -3

    def save_png(self, path: str | Path) -> int:
        with self._fb_lock:
            w, h, buf = self.width, self.height, self._bgra
        if w <= 0 or h <= 0 or len(buf) < w * h * 4:
            return -2
        p = Path(path).expanduser().resolve()
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(encode_bgra_to_png(buf, w, h))
        return 0

    def copy_bgra(self) -> Tuple[bytes, int, int]:
        with self._fb_lock:
            return (self._bgra, self.width, self.height)

    def post_event(self, ev_type: int, x: float = 0.0, y: float = 0.0, v: float = 0.0) -> int:
        with self._q_cond:
            if len(self._queue) >= 4096:
                self._q_dropped += 1
            else:
                self._queue.append(WindowEvent(int(ev_type), float(x), float(y), float(v), time.monotonic_ns()))
            self._q_seq += 1
            self._q_cond.notify_all()
        return 0

    def poll_event(self) -> Optional[WindowEvent]:
        with self._q_lock:
            return self._queue.popleft() if self._queue else None

    def wait_event(self, seen_seq: int, timeout_ms: int = 50) -> int:
        with self._q_cond:
            if self._q_seq == seen_seq and timeout_ms > 0:
                self._q_cond.wait(timeout=timeout_ms / 1000.0)
            return self._q_seq

    def event_seq(self) -> int:
        with self._q_lock:
            return self._q_seq

    def resize(self, width: int, height: int, scale: float = 0.0) -> int:
        if width <= 0 or height <= 0:
            return -1
        with self._fb_lock:
            self.width = int(width)
            self.height = int(height)
            if scale > 0.1:
                self.scale = float(scale)
            self._bgra = bytes(self.width * self.height * 4)
        return 0

    def get_stats(self) -> Dict[str, Any]:
        with self._fb_lock:
            w, h, sc, fr = self.width, self.height, self.scale, self._frames
        with self._q_lock:
            dr = self._q_dropped
        return {
            "backend": self.backend_name,
            "width": w,
            "height": h,
            "scale": round(sc, 3),
            "headless": True,
            "visible": False,
            "floating": False,
            "recording": False,
            "framesPresented": fr,
            "vsyncCount": 0,
            "queueDropped": dr,
            "iosurfaceId": 0,
            "shmFile": str(self._shm_file) if self._shm_file else "",
        }

    def close(self) -> None:
        self._closed = True


# ---------------------------------------------------------------- macOS ARM64 Cocoa + IOSurface Native Backend

class _CHapsimEvent(ctypes.Structure):
    _fields_ = [
        ("type", ctypes.c_int32),
        ("x", ctypes.c_float),
        ("y", ctypes.c_float),
        ("v", ctypes.c_float),
        ("nanos", ctypes.c_uint64),
    ]


class _CHapsimWindowConfig(ctypes.Structure):
    _fields_ = [
        ("width", ctypes.c_int32),
        ("height", ctypes.c_int32),
        ("scale", ctypes.c_float),
        ("headless", ctypes.c_int32),
        ("window_mode", ctypes.c_int32),
        ("float_on_top", ctypes.c_int32),
        ("status_bar_px", ctypes.c_int32),
        ("nav_bar_px", ctypes.c_int32),
        ("title", ctypes.c_char_p),
        ("subtitle", ctypes.c_char_p),
    ]


class _CHapsimWindowStats(ctypes.Structure):
    _fields_ = [
        ("width", ctypes.c_int32),
        ("height", ctypes.c_int32),
        ("scale", ctypes.c_float),
        ("headless", ctypes.c_int32),
        ("visible", ctypes.c_int32),
        ("floating", ctypes.c_int32),
        ("recording", ctypes.c_int32),
        ("frames_presented", ctypes.c_uint64),
        ("vsync_count", ctypes.c_uint64),
        ("queue_dropped", ctypes.c_uint64),
        ("current_iosurface_id", ctypes.c_uint32),
    ]


def find_or_build_window_lib(auto_build: bool = True) -> Path:
    root = Path(__file__).resolve().parent.parent
    win_dir = root / "native" / "window"
    dylib = win_dir / "libhapsim_window.dylib"
    if not dylib.is_file() and auto_build and sys.platform == "darwin":
        subprocess.run(["make", "-C", str(win_dir)], check=True)
    if not dylib.is_file():
        raise FileNotFoundError(f"Missing {dylib}; run `make -C native/window` on macOS")
    return dylib


class MacNativeDisplayBackend(DisplayBackend):
    """macOS ARM64 native Cocoa + 3-IOSurface ring backend wrapping libhapsim_window.dylib."""

    backend_name = "macos-cocoa-iosurface"

    def __init__(
        self,
        width: int,
        height: int,
        scale: float = 1.5,
        headless: bool = True,
        window_mode: str = "front",
        float_on_top: bool = False,
        status_bar_px: int = 36,
        nav_bar_px: int = 24,
        title: str = "hapsim",
        subtitle: str = "",
        shm_file: Optional[str | Path] = None,
        dylib_path: Optional[Path] = None,
    ):
        lib_path = dylib_path or find_or_build_window_lib(auto_build=True)
        self._lib = ctypes.CDLL(str(lib_path))
        self._bind_signatures()
        self._closed = False
        self._wv_cb_ref: Optional[Any] = None
        self._shm_file = Path(shm_file).expanduser().resolve() if shm_file else None

        cfg = _CHapsimWindowConfig(
            width=int(width),
            height=int(height),
            scale=float(scale),
            headless=1 if headless else 0,
            window_mode=WINDOW_MODE_NAMES.get(window_mode, WIN_FRONT),
            float_on_top=1 if float_on_top else 0,
            status_bar_px=int(status_bar_px),
            nav_bar_px=int(nav_bar_px),
            title=title.encode("utf-8"),
            subtitle=subtitle.encode("utf-8") if subtitle else None,
        )
        rc = self._lib.hapsim_win_create(ctypes.byref(cfg))
        if rc != 0:
            raise RuntimeError(f"hapsim_win_create failed with rc={rc}")
        self.width = int(width)
        self.height = int(height)
        self.scale = float(scale)
        self.headless = bool(headless)
        if self._shm_file is not None:
            self.set_shm_out(self._shm_file)

    def _bind_signatures(self) -> None:
        L = self._lib
        L.hapsim_win_abi_version.restype = ctypes.c_int
        L.hapsim_win_create.argtypes = [ctypes.POINTER(_CHapsimWindowConfig)]
        L.hapsim_win_create.restype = ctypes.c_int
        L.hapsim_win_destroy.argtypes = []
        L.hapsim_win_destroy.restype = None
        L.hapsim_win_run_loop.argtypes = []
        L.hapsim_win_pump_events.argtypes = [ctypes.c_int32]
        L.hapsim_win_stop.argtypes = []
        L.hapsim_win_present_bgra.argtypes = [ctypes.c_void_p, ctypes.c_int32, ctypes.c_int32, ctypes.c_int32]
        L.hapsim_win_present_bgra.restype = ctypes.c_int
        if hasattr(L, "hapsim_win_present_jpeg"):
            L.hapsim_win_present_jpeg.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
            L.hapsim_win_present_jpeg.restype = ctypes.c_int
        if hasattr(L, "hapsim_win_set_shm_out"):
            L.hapsim_win_set_shm_out.argtypes = [ctypes.c_char_p]
            L.hapsim_win_set_shm_out.restype = ctypes.c_int
        L.hapsim_win_present_iosurface_id.argtypes = [ctypes.c_uint32]
        L.hapsim_win_present_iosurface_id.restype = ctypes.c_int
        L.hapsim_win_attach_shm.argtypes = [ctypes.c_char_p, ctypes.c_int32, ctypes.c_int32]
        L.hapsim_win_attach_shm.restype = ctypes.c_int
        L.hapsim_win_present_shm.argtypes = []
        L.hapsim_win_present_shm.restype = ctypes.c_int
        L.hapsim_win_detach_shm.argtypes = []
        L.hapsim_win_save_png.argtypes = [ctypes.c_char_p]
        L.hapsim_win_save_png.restype = ctypes.c_int
        L.hapsim_win_copy_bgra.argtypes = [
            ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_int32), ctypes.POINTER(ctypes.c_int32)
        ]
        L.hapsim_win_copy_bgra.restype = ctypes.c_int
        L.hapsim_win_record_start.argtypes = [ctypes.c_char_p]
        L.hapsim_win_record_start.restype = ctypes.c_int
        L.hapsim_win_record_stop.argtypes = []
        L.hapsim_win_record_stop.restype = ctypes.c_int64
        L.hapsim_win_post_event.argtypes = [ctypes.c_int32, ctypes.c_float, ctypes.c_float, ctypes.c_float]
        L.hapsim_win_post_event.restype = ctypes.c_int
        L.hapsim_win_poll_event.argtypes = [ctypes.POINTER(_CHapsimEvent)]
        L.hapsim_win_poll_event.restype = ctypes.c_int
        L.hapsim_win_wait_event.argtypes = [ctypes.c_uint64, ctypes.c_int32]
        L.hapsim_win_wait_event.restype = ctypes.c_uint64
        L.hapsim_win_event_seq.argtypes = []
        L.hapsim_win_event_seq.restype = ctypes.c_uint64
        L.hapsim_win_resize.argtypes = [ctypes.c_int32, ctypes.c_int32, ctypes.c_float]
        L.hapsim_win_resize.restype = ctypes.c_int
        L.hapsim_win_set_title.argtypes = [ctypes.c_char_p, ctypes.c_char_p]
        L.hapsim_win_set_mode.argtypes = [ctypes.c_int32]
        L.hapsim_win_set_float.argtypes = [ctypes.c_int32]
        L.hapsim_win_set_system_bars.argtypes = [ctypes.c_int32, ctypes.c_int32, ctypes.c_int32, ctypes.c_int32]
        L.hapsim_win_set_cursor.argtypes = [ctypes.c_float, ctypes.c_float, ctypes.c_int32, ctypes.c_int32]
        L.hapsim_win_get_stats.argtypes = [ctypes.POINTER(_CHapsimWindowStats)]
        if hasattr(L, "hapsim_win_get_view_size"):
            L.hapsim_win_get_view_size.argtypes = [ctypes.POINTER(ctypes.c_float), ctypes.POINTER(ctypes.c_float)]
            L.hapsim_win_get_view_size.restype = ctypes.c_int
        if hasattr(L, "hapsim_win_map_view_point"):
            L.hapsim_win_map_view_point.argtypes = [
                ctypes.c_float, ctypes.c_float, ctypes.c_float, ctypes.c_float,
                ctypes.POINTER(ctypes.c_float), ctypes.POINTER(ctypes.c_float),
            ]
            L.hapsim_win_map_view_point.restype = ctypes.c_int
        if hasattr(L, "hapsim_win_inject_view_mouse"):
            L.hapsim_win_inject_view_mouse.argtypes = [ctypes.c_int32, ctypes.c_float, ctypes.c_float]
            L.hapsim_win_inject_view_mouse.restype = ctypes.c_int
        if hasattr(L, "hapsim_win_webview_create"):
            self._wv_cb_type = ctypes.CFUNCTYPE(None, ctypes.c_int32, ctypes.c_char_p, ctypes.c_void_p)
            L.hapsim_win_webview_set_callback.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
            L.hapsim_win_webview_set_callback.restype = None
            L.hapsim_win_webview_create.argtypes = [
                ctypes.c_int32, ctypes.c_float, ctypes.c_float, ctypes.c_float, ctypes.c_float, ctypes.c_char_p
            ]
            L.hapsim_win_webview_create.restype = ctypes.c_int
            L.hapsim_win_webview_set_frame.argtypes = [
                ctypes.c_int32, ctypes.c_float, ctypes.c_float, ctypes.c_float, ctypes.c_float,
                ctypes.c_float, ctypes.c_float,
            ]
            L.hapsim_win_webview_set_frame.restype = ctypes.c_int
            L.hapsim_win_webview_set_visible.argtypes = [ctypes.c_int32, ctypes.c_int32]
            L.hapsim_win_webview_set_visible.restype = ctypes.c_int
            L.hapsim_win_webview_set_user_agent.argtypes = [ctypes.c_int32, ctypes.c_char_p]
            L.hapsim_win_webview_set_user_agent.restype = ctypes.c_int
            L.hapsim_win_webview_load_url.argtypes = [ctypes.c_int32, ctypes.c_char_p, ctypes.c_char_p]
            L.hapsim_win_webview_load_url.restype = ctypes.c_int
            L.hapsim_win_webview_load_data.argtypes = [
                ctypes.c_int32, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p
            ]
            L.hapsim_win_webview_load_data.restype = ctypes.c_int
            L.hapsim_win_webview_eval_js.argtypes = [ctypes.c_int32, ctypes.c_char_p, ctypes.c_int64]
            L.hapsim_win_webview_eval_js.restype = ctypes.c_int
            L.hapsim_win_webview_set_cookie.argtypes = [ctypes.c_char_p, ctypes.c_char_p]
            L.hapsim_win_webview_set_cookie.restype = ctypes.c_int
            L.hapsim_win_webview_register_proxy.argtypes = [ctypes.c_int32, ctypes.c_char_p, ctypes.c_char_p]
            L.hapsim_win_webview_register_proxy.restype = ctypes.c_int
            L.hapsim_win_webview_reply_js_bridge.argtypes = [ctypes.c_int32, ctypes.c_int64, ctypes.c_char_p]
            L.hapsim_win_webview_reply_js_bridge.restype = ctypes.c_int
            L.hapsim_win_webview_navigate.argtypes = [ctypes.c_int32, ctypes.c_char_p]
            L.hapsim_win_webview_navigate.restype = ctypes.c_int
            L.hapsim_win_webview_destroy.argtypes = [ctypes.c_int32]
            L.hapsim_win_webview_destroy.restype = ctypes.c_int

    def present_bgra(self, bgra: bytes | bytearray | memoryview, width: int, height: int, stride: int = 0) -> int:
        if isinstance(bgra, bytearray):
            arr = (ctypes.c_uint8 * len(bgra)).from_buffer(bgra)
            ptr = ctypes.cast(arr, ctypes.c_void_p)
        elif isinstance(bgra, bytes):
            ptr = ctypes.cast(ctypes.c_char_p(bgra), ctypes.c_void_p)
        else:
            raw = bytes(bgra)
            ptr = ctypes.cast(ctypes.c_char_p(raw), ctypes.c_void_p)
        rc = self._lib.hapsim_win_present_bgra(ptr, int(width), int(height), int(stride or width * 4))
        if rc == 0:
            self.width, self.height = width, height
        return rc

    def present_jpeg(self, jpeg_bytes: bytes | bytearray | memoryview) -> int:
        if not hasattr(self._lib, "hapsim_win_present_jpeg"):
            return -1
        raw = bytes(jpeg_bytes)
        if not raw:
            return -1
        ptr = ctypes.cast(ctypes.c_char_p(raw), ctypes.c_void_p)
        rc = int(self._lib.hapsim_win_present_jpeg(ptr, len(raw)))
        if rc == 0:
            st = self.get_stats()
            if st["width"] > 0 and st["height"] > 0:
                self.width, self.height = st["width"], st["height"]
        return rc

    def set_shm_out(self, path: Optional[str | Path]) -> int:
        if not hasattr(self._lib, "hapsim_win_set_shm_out"):
            return -1
        if path is None:
            self._shm_file = None
            return int(self._lib.hapsim_win_set_shm_out(None))
        p = Path(path).expanduser().resolve()
        p.parent.mkdir(parents=True, exist_ok=True)
        self._shm_file = p
        return int(self._lib.hapsim_win_set_shm_out(str(p).encode("utf-8")))

    def present_iosurface_id(self, surface_id: int) -> int:
        return self._lib.hapsim_win_present_iosurface_id(ctypes.c_uint32(surface_id))

    def save_png(self, path: str | Path) -> int:
        p = Path(path).expanduser().resolve()
        p.parent.mkdir(parents=True, exist_ok=True)
        return self._lib.hapsim_win_save_png(str(p).encode("utf-8"))

    def copy_bgra(self) -> Tuple[bytes, int, int]:
        st = self.get_stats()
        w, h = st["width"], st["height"]
        if w <= 0 or h <= 0:
            return (b"", 0, 0)
        buf = (ctypes.c_uint8 * (w * h * 4))()
        ow = ctypes.c_int32(0)
        oh = ctypes.c_int32(0)
        n = self._lib.hapsim_win_copy_bgra(buf, len(buf), ctypes.byref(ow), ctypes.byref(oh))
        if n <= 0:
            return (b"", 0, 0)
        return (bytes(buf[:n]), ow.value, oh.value)

    def record_start(self, path: str | Path) -> int:
        p = Path(path).expanduser().resolve()
        p.parent.mkdir(parents=True, exist_ok=True)
        return self._lib.hapsim_win_record_start(str(p).encode("utf-8"))

    def record_stop(self) -> int:
        return int(self._lib.hapsim_win_record_stop())

    def post_event(self, ev_type: int, x: float = 0.0, y: float = 0.0, v: float = 0.0) -> int:
        return self._lib.hapsim_win_post_event(int(ev_type), float(x), float(y), float(v))

    def poll_event(self) -> Optional[WindowEvent]:
        ev = _CHapsimEvent()
        if self._lib.hapsim_win_poll_event(ctypes.byref(ev)) == 1:
            return WindowEvent(ev.type, ev.x, ev.y, ev.v, ev.nanos)
        return None

    def wait_event(self, seen_seq: int, timeout_ms: int = 50) -> int:
        return int(self._lib.hapsim_win_wait_event(ctypes.c_uint64(seen_seq), int(timeout_ms)))

    def event_seq(self) -> int:
        return int(self._lib.hapsim_win_event_seq())

    def pump_events(self, timeout_ms: int = 8) -> None:
        if not self.headless:
            self._lib.hapsim_win_pump_events(int(timeout_ms))

    def run_loop(self) -> None:
        if not self.headless:
            self._lib.hapsim_win_run_loop()

    def stop(self) -> None:
        if not self.headless:
            self._lib.hapsim_win_stop()

    def resize(self, width: int, height: int, scale: float = 0.0) -> int:
        rc = self._lib.hapsim_win_resize(int(width), int(height), float(scale))
        if rc == 0:
            self.width, self.height = width, height
            if scale > 0.1:
                self.scale = scale
        return rc

    def set_title(self, title: str, subtitle: str = "") -> None:
        self._lib.hapsim_win_set_title(
            title.encode("utf-8") if title else None,
            subtitle.encode("utf-8") if subtitle else None,
        )

    def set_mode(self, mode: str) -> None:
        self._lib.hapsim_win_set_mode(WINDOW_MODE_NAMES.get(mode, WIN_FRONT))

    def set_float(self, enabled: bool) -> None:
        self._lib.hapsim_win_set_float(1 if enabled else 0)

    def set_system_bars(self, status_px: int, nav_px: int, dark_status: bool, dark_nav: bool) -> None:
        self._lib.hapsim_win_set_system_bars(
            int(status_px), int(nav_px), 1 if dark_status else 0, 1 if dark_nav else 0
        )

    def set_cursor(self, x: float, y: float, pressed: bool, hide: bool = False) -> None:
        self._lib.hapsim_win_set_cursor(float(x), float(y), 1 if pressed else 0, 1 if hide else 0)

    def get_view_size(self) -> Tuple[float, float]:
        if hasattr(self._lib, "hapsim_win_get_view_size"):
            vw = ctypes.c_float(0.0)
            vh = ctypes.c_float(0.0)
            if self._lib.hapsim_win_get_view_size(ctypes.byref(vw), ctypes.byref(vh)) == 0:
                return (float(vw.value), float(vh.value))
        return super().get_view_size()

    def map_view_point(self, vx: float, vy: float, vw: float, vh: float) -> Tuple[float, float]:
        if hasattr(self._lib, "hapsim_win_map_view_point"):
            dx = ctypes.c_float(0.0)
            dy = ctypes.c_float(0.0)
            if self._lib.hapsim_win_map_view_point(
                float(vx), float(vy), float(vw), float(vh), ctypes.byref(dx), ctypes.byref(dy)
            ) == 0:
                return (float(dx.value), float(dy.value))
        return super().map_view_point(vx, vy, vw, vh)

    def inject_view_mouse(self, ev_type: int, vx: float, vy: float) -> int:
        if hasattr(self._lib, "hapsim_win_inject_view_mouse"):
            return int(self._lib.hapsim_win_inject_view_mouse(int(ev_type), float(vx), float(vy)))
        return super().inject_view_mouse(ev_type, vx, vy)

    def supports_webview(self) -> bool:
        return hasattr(self._lib, "hapsim_win_webview_create")

    def webview_set_callback(self, cb: Optional[Any]) -> None:
        if not self.supports_webview():
            return
        if cb is None:
            self._lib.hapsim_win_webview_set_callback(None, None)
            self._wv_cb_ref = None
            return

        def _trampoline(web_id: int, raw_json: bytes, _ud: Any) -> None:
            try:
                cb(int(web_id), raw_json.decode("utf-8", errors="replace") if raw_json else "{}")
            except Exception:
                pass

        c_cb = self._wv_cb_type(_trampoline)
        self._wv_cb_ref = c_cb
        self._lib.hapsim_win_webview_set_callback(ctypes.cast(c_cb, ctypes.c_void_p), None)

    def webview_create(self, web_id: int, x: float, y: float, w: float, h: float, user_agent: str = "") -> int:
        if not self.supports_webview():
            return -1
        ua_b = user_agent.encode("utf-8") if user_agent else None
        return int(self._lib.hapsim_win_webview_create(int(web_id), float(x), float(y), float(w), float(h), ua_b))

    def webview_set_frame(
        self, web_id: int, x: float, y: float, w: float, h: float, orig_w: float = 0.0, orig_h: float = 0.0
    ) -> int:
        if not self.supports_webview():
            return -1
        return int(
            self._lib.hapsim_win_webview_set_frame(
                int(web_id), float(x), float(y), float(w), float(h), float(orig_w), float(orig_h)
            )
        )

    def webview_set_visible(self, web_id: int, visible: bool) -> int:
        if not self.supports_webview():
            return -1
        return int(self._lib.hapsim_win_webview_set_visible(int(web_id), 1 if visible else 0))

    def webview_set_user_agent(self, web_id: int, user_agent: str) -> int:
        if not self.supports_webview():
            return -1
        return int(self._lib.hapsim_win_webview_set_user_agent(int(web_id), user_agent.encode("utf-8")))

    def webview_load_url(self, web_id: int, url: str, headers_json: str = "") -> int:
        if not self.supports_webview():
            return -1
        hb = headers_json.encode("utf-8") if headers_json else None
        return int(self._lib.hapsim_win_webview_load_url(int(web_id), url.encode("utf-8"), hb))

    def webview_load_data(
        self, web_id: int, data: str, mime_type: str = "text/html", encoding: str = "utf-8", base_url: str = "about:blank"
    ) -> int:
        if not self.supports_webview():
            return -1
        return int(
            self._lib.hapsim_win_webview_load_data(
                int(web_id),
                data.encode("utf-8"),
                mime_type.encode("utf-8"),
                encoding.encode("utf-8"),
                base_url.encode("utf-8"),
            )
        )

    def webview_eval_js(self, web_id: int, script: str, req_id: int = 0) -> int:
        if not self.supports_webview():
            return -1
        return int(self._lib.hapsim_win_webview_eval_js(int(web_id), script.encode("utf-8"), int(req_id)))

    def webview_set_cookie(self, url: str, cookie_str: str) -> int:
        if not self.supports_webview():
            return -1
        return int(self._lib.hapsim_win_webview_set_cookie(url.encode("utf-8"), cookie_str.encode("utf-8")))

    def webview_register_proxy(self, web_id: int, obj_name: str, methods_json: str = "[]") -> int:
        if not self.supports_webview():
            return -1
        return int(
            self._lib.hapsim_win_webview_register_proxy(
                int(web_id), obj_name.encode("utf-8"), methods_json.encode("utf-8")
            )
        )

    def webview_reply_js_bridge(self, web_id: int, call_id: int, result_json: str = "null") -> int:
        if not self.supports_webview():
            return -1
        return int(
            self._lib.hapsim_win_webview_reply_js_bridge(int(web_id), int(call_id), result_json.encode("utf-8"))
        )

    def webview_navigate(self, web_id: int, action: str) -> int:
        if not self.supports_webview():
            return -1
        return int(self._lib.hapsim_win_webview_navigate(int(web_id), action.encode("utf-8")))

    def webview_destroy(self, web_id: int) -> int:
        if not self.supports_webview():
            return -1
        return int(self._lib.hapsim_win_webview_destroy(int(web_id)))

    def get_stats(self) -> Dict[str, Any]:
        st = _CHapsimWindowStats()
        self._lib.hapsim_win_get_stats(ctypes.byref(st))
        return {
            "backend": self.backend_name,
            "width": st.width,
            "height": st.height,
            "scale": round(st.scale, 3),
            "headless": bool(st.headless),
            "visible": bool(st.visible),
            "floating": bool(st.floating),
            "recording": bool(st.recording),
            "framesPresented": st.frames_presented,
            "vsyncCount": st.vsync_count,
            "queueDropped": st.queue_dropped,
            "iosurfaceId": st.current_iosurface_id,
        }

    def close(self) -> None:
        if not self._closed:
            self._closed = True
            self._lib.hapsim_win_destroy()


# Backwards-compatible alias
NativeWindow = MacNativeDisplayBackend


def create_display_backend(
    width: int,
    height: int,
    scale: float = 1.5,
    headless: bool = False,
    backend: str = "auto",
    window_mode: str = "front",
    float_on_top: bool = False,
    status_bar_px: int = 36,
    nav_bar_px: int = 24,
    title: str = "hapsim",
    subtitle: str = "",
    shm_file: Optional[str | Path] = None,
) -> DisplayBackend:
    """Factory that selects the optimal DisplayBackend for the current platform."""
    choice = backend.lower()
    if choice == "auto":
        if sys.platform == "darwin":
            choice = "cocoa"
        else:
            choice = "headless"

    if choice in ("cocoa", "macos"):
        if sys.platform != "darwin":
            raise RuntimeError("Cocoa/IOSurface display backend is macOS-only; use --display headless on Linux")
        return MacNativeDisplayBackend(
            width=width,
            height=height,
            scale=scale,
            headless=headless,
            window_mode=window_mode,
            float_on_top=float_on_top,
            status_bar_px=status_bar_px,
            nav_bar_px=nav_bar_px,
            title=title,
            subtitle=subtitle,
            shm_file=shm_file,
        )
    if choice == "linux-native":
        root = Path(__file__).resolve().parent.parent
        cands = [
            root / "linux" / "native" / "build" / "libhapsim_linux_display.so",
            root / "linux" / "native" / "libhapsim_linux_display.so",
        ]
        so_path = next((p for p in cands if p.is_file()), None)
        if so_path is None:
            raise FileNotFoundError(f"Missing libhapsim_linux_display.so in {[str(p) for p in cands]}; build linux/native first")
        return MacNativeDisplayBackend(
            width=width,
            height=height,
            scale=scale,
            headless=headless,
            window_mode=window_mode,
            float_on_top=float_on_top,
            status_bar_px=status_bar_px,
            nav_bar_px=nav_bar_px,
            title=title,
            subtitle=subtitle,
            dylib_path=so_path,
        )
    if choice in ("headless", "portable", "shm"):
        return HeadlessDisplayBackend(
            width=width,
            height=height,
            scale=scale,
            shm_file=shm_file,
        )
    raise ValueError(f"Unknown display backend: {backend!r} (expected auto|cocoa|headless|shm|linux-native)")
