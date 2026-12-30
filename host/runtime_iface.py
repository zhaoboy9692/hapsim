#!/usr/bin/env python3
"""RuntimeEngine plugin interface, ELF Loader bridge, Previewer adapter skeleton,
and BuiltinHostEngine (real interactive software-rasterized HarmonyOS host shell).

Designed so `previewer-re` (standalone OpenHarmony ArkUI engine), `elf-musl-core`
(ARM64 OHOS ELF loader), and `linux-arm64` (Linux ARM64 runtime) plug cleanly
into the same cross-platform host loop without touching CLI/control/MCP layers.
"""

from __future__ import annotations

import abc
import collections
import ctypes
import os
import re
import sys
import time
from dataclasses import dataclass, field as dc_field
from pathlib import Path
from typing import Any, Deque, Dict, List, Optional, Tuple

from .hap_parser import AppBundle
from .sandbox import AppSandbox


# ---------------------------------------------------------------- Device profiles

@dataclass
class DeviceProfile:
    name: str
    width: int          # Rendered/compressed viewport width (e.g. 412)
    height: int         # Rendered/compressed viewport height (e.g. 892)
    scale: float        # Device pixels per window point on macOS
    density_dpi: int    # Screen density DPI (160=1x, 320=2x, 480=3x)
    device_type: str = "phone"  # phone | foldable | tablet | desktop
    orientation: str = "portrait"
    orig_width: int = 0         # Physical display width (-or); defaults to width when 0
    orig_height: int = 0        # Physical display height (-or); defaults to height when 0

    def __post_init__(self) -> None:
        if self.orig_width <= 0:
            self.orig_width = self.width
        if self.orig_height <= 0:
            self.orig_height = self.height

    def rotated(self, orientation: str) -> "DeviceProfile":
        if orientation == self.orientation:
            return self
        return DeviceProfile(
            name=self.name,
            width=self.height,
            height=self.width,
            scale=self.scale,
            density_dpi=self.density_dpi,
            device_type=self.device_type,
            orientation=orientation,
            orig_width=self.orig_height,
            orig_height=self.orig_width,
        )


DEVICE_PRESETS: Dict[str, DeviceProfile] = {
    # phone: 1080x2340 @480dpi (360x780 vp true phone layout) compressed to 412x892 for crisp fast streaming
    "phone": DeviceProfile("phone", 412, 892, 1.25, 480, "phone", "portrait", 1080, 2340),
    "mate70": DeviceProfile("mate70", 420, 910, 1.25, 480, "phone", "portrait", 1216, 2688),
    "pura70": DeviceProfile("pura70", 420, 914, 1.25, 480, "phone", "portrait", 1256, 2760),
    "foldable": DeviceProfile("foldable", 720, 800, 1.5, 420, "foldable", "portrait", 2240, 2496),
    "tablet": DeviceProfile("tablet", 960, 640, 1.5, 320, "tablet", "landscape", 1920, 1280),
}


def resolve_device_profile(spec: str) -> DeviceProfile:
    low = (spec or "phone").strip().lower()
    if low in DEVICE_PRESETS:
        p = DEVICE_PRESETS[low]
        return DeviceProfile(
            p.name, p.width, p.height, p.scale, p.density_dpi,
            p.device_type, p.orientation, p.orig_width, p.orig_height,
        )
    m = re.match(r"^(\d+)x(\d+)(?:@([0-9.]+))?$", low)
    if m:
        w, h = int(m.group(1)), int(m.group(2))
        sc = float(m.group(3)) if m.group(3) else 1.5
        orient = "landscape" if w > h else "portrait"
        return DeviceProfile(
            f"{w}x{h}", max(160, w), max(160, h), max(0.5, sc),
            int(round(sc * 160)), "phone", orient, max(160, w), max(160, h),
        )
    raise ValueError(f"Unknown device preset: {spec!r} (expected phone|mate70|pura70|foldable|tablet|WxH[@scale])")


# ---------------------------------------------------------------- UI Tree & Logs

@dataclass
class UiNode:
    id: str
    role: str
    bounds: Tuple[int, int, int, int]  # (left, top, right, bottom) in device pixels
    text: str = ""
    desc: str = ""
    hint: str = ""
    res_id: str = ""
    clickable: bool = False
    field: bool = False
    focused: bool = False
    selected: bool = False
    enabled: bool = True
    visible: bool = True
    children: List["UiNode"] = dc_field(default_factory=list)

    def center(self) -> Tuple[int, int]:
        l, t, r, b = self.bounds
        return ((l + r) // 2, (t + b) // 2)

    def contains(self, x: float, y: float) -> bool:
        l, t, r, b = self.bounds
        return l <= x <= r and t <= y <= b

    def to_dict(self) -> Dict[str, Any]:
        return {
            "id": self.id,
            "role": self.role,
            "bounds": list(self.bounds),
            "text": self.text,
            "desc": self.desc,
            "hint": self.hint,
            "resId": self.res_id,
            "clickable": self.clickable,
            "field": self.field,
            "focused": self.focused,
            "selected": self.selected,
            "enabled": self.enabled,
            "visible": self.visible,
            "children": [c.to_dict() for c in self.children],
        }


def _quote_attr(s: str) -> str:
    return s.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n").replace("\r", "\\r")


def flatten_ui_nodes(roots: List[UiNode]) -> List[UiNode]:
    out: List[UiNode] = []

    def walk(n: UiNode) -> None:
        if not n.visible:
            return
        out.append(n)
        for c in n.children:
            walk(c)

    for r in roots:
        walk(r)
    return out


def format_nodes_line(roots: List[UiNode]) -> str:
    """Format UI tree in apksim-compatible `nodes` single-line syntax."""
    parts: List[str] = []
    for n in flatten_ui_nodes(roots):
        if not (n.text or n.desc or n.hint or n.clickable or n.field):
            continue
        l, t, r, b = n.bounds
        flags = []
        if n.field:
            flags.append("field")
        if n.clickable:
            flags.append("clickable")
        attrs = []
        if n.text:
            attrs.append(f'text="{_quote_attr(n.text)}"')
        if n.hint:
            attrs.append(f'hint="{_quote_attr(n.hint)}"')
        if n.desc:
            attrs.append(f'desc="{_quote_attr(n.desc)}"')
        if n.res_id:
            attrs.append(f'id="{_quote_attr(n.res_id)}"')
        if n.role:
            attrs.append(f'role="{_quote_attr(n.role)}"')
        seg = f"[{l},{t},{r},{b}]"
        if flags:
            seg += " " + " ".join(flags)
        if attrs:
            seg += " " + " ".join(attrs)
        parts.append(seg)
    return "; ".join(parts)


def format_tree_indented(roots: List[UiNode]) -> str:
    lines: List[str] = []

    def walk(n: UiNode, depth: int) -> None:
        l, t, r, b = n.bounds
        flags = [k for k, v in (("clickable", n.clickable), ("field", n.field), ("focused", n.focused), ("selected", n.selected)) if v]
        label = n.text or n.desc or n.hint
        seg = f"{'  ' * depth}{n.id} {n.role}"
        if n.res_id:
            seg += f" #{n.res_id}"
        if label:
            seg += f' "{label}"'
        seg += f" [{l},{t},{r},{b}]"
        if flags:
            seg += " " + ",".join(flags)
        lines.append(seg)
        for c in n.children:
            walk(c, depth + 1)

    for root in roots:
        walk(root, 0)
    return "\n".join(lines)


# ---------------------------------------------------------------- ELF Loader Bridge (elf-musl-core contract)

class ElfLoaderBridge:
    """Bridge to native/elf/libhapsim_elf.{dylib,so} (or libohos_elf.{dylib,so}) matching native/elf/ohos_elf.h."""

    def __init__(self, root: Optional[Path] = None):
        base = root or Path(__file__).resolve().parent.parent
        ext = "dylib" if sys.platform == "darwin" else "so"
        candidates = [
            base / "native" / "elf" / "build" / f"libhapsim_elf.{ext}",
            base / "native" / "elf" / f"libhapsim_elf.{ext}",
            base / "native" / "elf" / f"libohos_elf.{ext}",
            base / "native" / "elf" / "build" / f"libohos_elf.{ext}",
        ]
        self.lib_path = next((c for c in candidates if c.is_file()), candidates[0])
        self._lib: Optional[ctypes.CDLL] = None
        self.available = False
        self.error: str = ""
        if self.lib_path.is_file():
            try:
                self._lib = ctypes.CDLL(str(self.lib_path))
                self.available = hasattr(self._lib, "ohos_elf_load")
                if self.available:
                    self._bind()
                else:
                    self.error = "library loaded but missing symbol ohos_elf_load"
            except OSError as e:
                self.error = str(e)
        else:
            self.error = f"not built yet ({self.lib_path.name})"

    def _bind(self) -> None:
        assert self._lib is not None
        L = self._lib
        for fn, args, res in [
            ("ohos_elf_init", [], ctypes.c_int),
            ("ohos_elf_add_search_dir", [ctypes.c_char_p], ctypes.c_int),
            ("ohos_elf_add_path_map", [ctypes.c_char_p, ctypes.c_char_p], ctypes.c_int),
            ("ohos_elf_set_process_name", [ctypes.c_char_p], None),
        ]:
            if hasattr(L, fn):
                f = getattr(L, fn)
                f.argtypes = args
                f.restype = res

    def configure_for_sandbox(self, bundle: AppBundle, sandbox: AppSandbox) -> None:
        if not self.available or self._lib is None:
            return
        L = self._lib
        if hasattr(L, "ohos_elf_init"):
            L.ohos_elf_init()
        if hasattr(L, "ohos_elf_set_process_name"):
            L.ohos_elf_set_process_name(bundle.bundle_name.encode("utf-8"))
        if hasattr(L, "ohos_elf_add_path_map"):
            L.ohos_elf_add_path_map(b"/data/storage/el1", str(sandbox.slot_dir / "el1").encode("utf-8"))
            L.ohos_elf_add_path_map(b"/data/storage/el2", str(sandbox.slot_dir / "el2").encode("utf-8"))
        if sandbox.unpacked_dir and hasattr(L, "ohos_elf_add_search_dir"):
            for mname in bundle.load_order:
                for rel_dir in bundle.modules[mname].native_lib_dirs:
                    cand = sandbox.unpacked_dir / mname / rel_dir
                    if cand.is_dir():
                        L.ohos_elf_add_search_dir(str(cand).encode("utf-8"))

    def status_dict(self) -> Dict[str, Any]:
        return {
            "available": self.available,
            "path": str(self.lib_path),
            "detail": "ready" if self.available else self.error,
        }


# ---------------------------------------------------------------- RuntimeEngine ABC

class RuntimeEngine(abc.ABC):
    """Cross-platform ArkUI/HarmonyOS runtime engine plugin interface."""

    engine_name: str = "abstract"

    @abc.abstractmethod
    def start(self, bundle: AppBundle, sandbox: AppSandbox, device: DeviceProfile, ability: Optional[str] = None) -> None:
        ...

    @abc.abstractmethod
    def render_frame(self) -> Tuple[bytearray | bytes, int, int]:
        """Render current screen into a tightly packed 32-bit BGRA buffer."""
        ...

    @abc.abstractmethod
    def dispatch_touch(self, action: str, x: float, y: float, pointer_id: int = 0) -> None:
        """action in {'down', 'move', 'up', 'cancel'}."""
        ...

    @abc.abstractmethod
    def dispatch_wheel(self, x: float, y: float, delta_y: float) -> None:
        ...

    @abc.abstractmethod
    def dispatch_key(self, key_name: str, modifiers: int = 0) -> None:
        ...

    @abc.abstractmethod
    def dispatch_text(self, text: str) -> None:
        ...

    @abc.abstractmethod
    def dispatch_back(self) -> bool:
        """Returns True if consumed internally, False if root back reached."""
        ...

    @abc.abstractmethod
    def launch_ability(self, ability_name: str) -> bool:
        ...

    @abc.abstractmethod
    def set_appearance(self, mode: str) -> str:
        ...

    @abc.abstractmethod
    def resize(self, device: DeviceProfile) -> None:
        ...

    @abc.abstractmethod
    def get_ui_tree(self) -> List[UiNode]:
        ...

    @abc.abstractmethod
    def get_logs(self, limit: int = 100) -> List[str]:
        ...

    @abc.abstractmethod
    def clear_logs(self) -> None:
        ...

    @abc.abstractmethod
    def get_events(self, since: int = 0) -> Tuple[List[Dict[str, Any]], int]:
        ...

    @abc.abstractmethod
    def get_state_summary(self) -> Dict[str, Any]:
        ...

    @abc.abstractmethod
    def is_dirty(self) -> bool:
        ...

    def set_frame_sink(self, sink: Optional[Any]) -> None:
        """Optional callback(jpeg_bytes, width, height) for engines that stream JPEG frames asynchronously."""
        pass

    @abc.abstractmethod
    def stop(self) -> None:
        ...


# ---------------------------------------------------------------- Compact 5x7 Bitmap Font (zero external font deps)

_FONT_5X7: Dict[str, Tuple[str, ...]] = {
    " ": ("00000", "00000", "00000", "00000", "00000", "00000", "00000"),
    "!": ("00100", "00100", "00100", "00100", "00100", "00000", "00100"),
    '"': ("01010", "01010", "00000", "00000", "00000", "00000", "00000"),
    "#": ("01010", "11111", "01010", "01010", "11111", "01010", "00000"),
    "$": ("00100", "01111", "10100", "01110", "00101", "11110", "00100"),
    "%": ("11001", "11010", "00100", "01000", "10110", "00011", "00000"),
    "&": ("01100", "10010", "10100", "01000", "10101", "10010", "01101"),
    "'": ("00100", "00100", "00000", "00000", "00000", "00000", "00000"),
    "(": ("00010", "00100", "01000", "01000", "01000", "00100", "00010"),
    ")": ("01000", "00100", "00010", "00010", "00010", "00100", "01000"),
    "*": ("00000", "01010", "00100", "11111", "00100", "01010", "00000"),
    "+": ("00000", "00100", "00100", "11111", "00100", "00100", "00000"),
    ",": ("00000", "00000", "00000", "00000", "00100", "00100", "01000"),
    "-": ("00000", "00000", "00000", "11111", "00000", "00000", "00000"),
    ".": ("00000", "00000", "00000", "00000", "00000", "01100", "01100"),
    "/": ("00001", "00010", "00100", "00100", "01000", "10000", "00000"),
    "0": ("01110", "10001", "10011", "10101", "11001", "10001", "01110"),
    "1": ("00100", "01100", "00100", "00100", "00100", "00100", "01110"),
    "2": ("01110", "10001", "00001", "00110", "01000", "10000", "11111"),
    "3": ("11110", "00001", "00001", "01110", "00001", "00001", "11110"),
    "4": ("00010", "00110", "01010", "10010", "11111", "00010", "00010"),
    "5": ("11111", "10000", "11110", "00001", "00001", "10001", "01110"),
    "6": ("01110", "10000", "11110", "10001", "10001", "10001", "01110"),
    "7": ("11111", "00001", "00010", "00100", "01000", "01000", "01000"),
    "8": ("01110", "10001", "10001", "01110", "10001", "10001", "01110"),
    "9": ("01110", "10001", "10001", "01111", "00001", "00001", "01110"),
    ":": ("00000", "00100", "00100", "00000", "00100", "00100", "00000"),
    ";": ("00000", "00100", "00100", "00000", "00100", "00100", "01000"),
    "<": ("00010", "00100", "01000", "10000", "01000", "00100", "00010"),
    "=": ("00000", "00000", "11111", "00000", "11111", "00000", "00000"),
    ">": ("01000", "00100", "00010", "00001", "00010", "00100", "01000"),
    "?": ("01110", "10001", "00010", "00100", "00100", "00000", "00100"),
    "@": ("01110", "10001", "10111", "10101", "10110", "10000", "01110"),
    "A": ("01110", "10001", "10001", "11111", "10001", "10001", "10001"),
    "B": ("11110", "10001", "10001", "11110", "10001", "10001", "11110"),
    "C": ("01110", "10001", "10000", "10000", "10000", "10001", "01110"),
    "D": ("11100", "10010", "10001", "10001", "10001", "10010", "11100"),
    "E": ("11111", "10000", "10000", "11110", "10000", "10000", "11111"),
    "F": ("11111", "10000", "10000", "11110", "10000", "10000", "10000"),
    "G": ("01110", "10001", "10000", "10111", "10001", "10001", "01110"),
    "H": ("10001", "10001", "10001", "11111", "10001", "10001", "10001"),
    "I": ("01110", "00100", "00100", "00100", "00100", "00100", "01110"),
    "J": ("00111", "00010", "00010", "00010", "10010", "10010", "01100"),
    "K": ("10001", "10010", "10100", "11000", "10100", "10010", "10001"),
    "L": ("10000", "10000", "10000", "10000", "10000", "10000", "11111"),
    "M": ("10001", "11011", "10101", "10101", "10001", "10001", "10001"),
    "N": ("10001", "11001", "10101", "10011", "10001", "10001", "10001"),
    "O": ("01110", "10001", "10001", "10001", "10001", "10001", "01110"),
    "P": ("11110", "10001", "10001", "11110", "10000", "10000", "10000"),
    "Q": ("01110", "10001", "10001", "10001", "10101", "10010", "01101"),
    "R": ("11110", "10001", "10001", "11110", "10100", "10010", "10001"),
    "S": ("01111", "10000", "10000", "01110", "00001", "00001", "11110"),
    "T": ("11111", "00100", "00100", "00100", "00100", "00100", "00100"),
    "U": ("10001", "10001", "10001", "10001", "10001", "10001", "01110"),
    "V": ("10001", "10001", "10001", "10001", "10001", "01010", "00100"),
    "W": ("10001", "10001", "10001", "10101", "10101", "11011", "10001"),
    "X": ("10001", "10001", "01010", "00100", "01010", "10001", "10001"),
    "Y": ("10001", "10001", "01010", "00100", "00100", "00100", "00100"),
    "Z": ("11111", "00001", "00010", "00100", "01000", "10000", "11111"),
    "[": ("01110", "01000", "01000", "01000", "01000", "01000", "01110"),
    "\\": ("10000", "01000", "00100", "00100", "00010", "00001", "00000"),
    "]": ("01110", "00010", "00010", "00010", "00010", "00010", "01110"),
    "_": ("00000", "00000", "00000", "00000", "00000", "00000", "11111"),
    "a": ("00000", "00000", "01110", "00001", "01111", "10001", "01111"),
    "b": ("10000", "10000", "11110", "10001", "10001", "10001", "11110"),
    "c": ("00000", "00000", "01110", "10000", "10000", "10001", "01110"),
    "d": ("00001", "00001", "01111", "10001", "10001", "10001", "01111"),
    "e": ("00000", "00000", "01110", "10001", "11111", "10000", "01110"),
    "f": ("00110", "01001", "01000", "11100", "01000", "01000", "01000"),
    "g": ("00000", "01111", "10001", "10001", "01111", "00001", "01110"),
    "h": ("10000", "10000", "11110", "10001", "10001", "10001", "10001"),
    "i": ("00100", "00000", "01100", "00100", "00100", "00100", "01110"),
    "j": ("00010", "00000", "00110", "00010", "00010", "10010", "01100"),
    "k": ("10000", "10000", "10010", "10100", "11000", "10100", "10010"),
    "l": ("01100", "00100", "00100", "00100", "00100", "00100", "01110"),
    "m": ("00000", "00000", "11010", "10101", "10101", "10001", "10001"),
    "n": ("00000", "00000", "11110", "10001", "10001", "10001", "10001"),
    "o": ("00000", "00000", "01110", "10001", "10001", "10001", "01110"),
    "p": ("00000", "00000", "11110", "10001", "11110", "10000", "10000"),
    "q": ("00000", "00000", "01111", "10001", "01111", "00001", "00001"),
    "r": ("00000", "00000", "10110", "11001", "10000", "10000", "10000"),
    "s": ("00000", "00000", "01111", "10000", "01110", "00001", "11110"),
    "t": ("01000", "01000", "11100", "01000", "01000", "01001", "00110"),
    "u": ("00000", "00000", "10001", "10001", "10001", "10011", "01101"),
    "v": ("00000", "00000", "10001", "10001", "10001", "01010", "00100"),
    "w": ("00000", "00000", "10001", "10001", "10101", "10101", "01010"),
    "x": ("00000", "00000", "10001", "01010", "00100", "01010", "10001"),
    "y": ("00000", "00000", "10001", "10001", "01111", "00001", "01110"),
    "z": ("00000", "00000", "11111", "00010", "00100", "01000", "11111"),
    "|": ("00100", "00100", "00100", "00100", "00100", "00100", "00100"),
    "~": ("00000", "01000", "10101", "00010", "00000", "00000", "00000"),
}


class _BgraCanvas:
    """Fast pure-Python BGRA software rasterizer using slice broadcasts."""

    def __init__(self, w: int, h: int, bg_bgra: Tuple[int, int, int, int]):
        self.w = w
        self.h = h
        px = bytes(bg_bgra)
        self.buf = bytearray(px * (w * h))

    def fill_rect(self, x: int, y: int, rw: int, rh: int, bgra: Tuple[int, int, int, int]) -> None:
        x0 = max(0, int(x))
        y0 = max(0, int(y))
        x1 = min(self.w, int(x + rw))
        y1 = min(self.h, int(y + rh))
        if x1 <= x0 or y1 <= y0:
            return
        span = bytes(bgra) * (x1 - x0)
        stride = self.w * 4
        b = self.buf
        for yy in range(y0, y1):
            off = yy * stride + x0 * 4
            b[off : off + (x1 - x0) * 4] = span

    def stroke_rect(self, x: int, y: int, rw: int, rh: int, bgra: Tuple[int, int, int, int], t: int = 1) -> None:
        self.fill_rect(x, y, rw, t, bgra)
        self.fill_rect(x, y + rh - t, rw, t, bgra)
        self.fill_rect(x, y, t, rh, bgra)
        self.fill_rect(x + rw - t, y, t, rh, bgra)

    def draw_text(self, x: int, y: int, text: str, bgra: Tuple[int, int, int, int], scale: int = 2, max_w: int = 0) -> None:
        cx = int(x)
        cy = int(y)
        step = 6 * scale
        px_block = bytes(bgra) * scale
        stride = self.w * 4
        buf = self.buf
        for ch in text:
            if max_w > 0 and (cx + 5 * scale) > (x + max_w):
                break
            glyph = _FONT_5X7.get(ch)
            if glyph is None:
                # Non-ASCII fallback: compact filled outline box representing CJK glyph
                if ord(ch) > 127:
                    self.stroke_rect(cx, cy + scale, 5 * scale, 5 * scale, bgra, max(1, scale // 2))
                cx += step
                continue
            for gy, row in enumerate(glyph):
                py0 = cy + gy * scale
                if py0 >= self.h or py0 + scale <= 0:
                    continue
                for gx, bit in enumerate(row):
                    if bit != "1":
                        continue
                    px0 = cx + gx * scale
                    if px0 < 0 or px0 + scale > self.w:
                        continue
                    for dy in range(scale):
                        yy = py0 + dy
                        if 0 <= yy < self.h:
                            off = yy * stride + px0 * 4
                            buf[off : off + 4 * scale] = px_block
            cx += step


# ---------------------------------------------------------------- BuiltinHostEngine (Interactive Shell Engine)

class BuiltinHostEngine(RuntimeEngine):
    """Interactive HarmonyOS app shell engine for end-to-end verification before/alongside
    the standalone OpenHarmony ArkUI runtime (macOS / Linux ARM64).

    Renders real parsed HAP metadata (bundle, modules, HSP graph, abilities, native .so,
    encryption status), supports live touch/tap/swipe/scroll/text/key/back/theme/rotation,
    publishes accurate UI node trees, and records logs & event feeds.
    """

    engine_name = "builtin-host-shell"

    def __init__(self, elf_bridge: Optional[ElfLoaderBridge] = None):
        self.elf_bridge = elf_bridge or ElfLoaderBridge()
        self.bundle: Optional[AppBundle] = None
        self.sandbox: Optional[AppSandbox] = None
        self.device = resolve_device_profile("phone")
        self.appearance = "light"  # light | dark
        self.active_tab = "overview"  # overview | modules | libs | console
        self.tab_history: List[str] = []
        self.active_ability = ""
        self.search_text = ""
        self.search_focused = False
        self.scroll_y = 0
        self.tap_count = 0
        self.last_touch: Optional[Tuple[int, int]] = None
        self._drag_start: Optional[Tuple[float, float]] = None
        self._drag_last_y: float = 0.0
        self._dirty = True
        self._logs: Deque[str] = collections.deque(maxlen=2000)
        self._events: Deque[Dict[str, Any]] = collections.deque(maxlen=256)
        self._ev_seq = 0
        self._ui_roots: List[UiNode] = []
        self._started_at = time.time()

    def _log(self, msg: str) -> None:
        ts = time.strftime("%H:%M:%S")
        self._logs.append(f"[{ts}] [hapsim] {msg}")

    def _emit_event(self, kind: str, detail: str) -> None:
        self._ev_seq += 1
        self._events.append({
            "seq": self._ev_seq,
            "timeMs": int(time.time() * 1000),
            "kind": kind,
            "detail": detail,
        })

    def start(self, bundle: AppBundle, sandbox: AppSandbox, device: DeviceProfile, ability: Optional[str] = None) -> None:
        self.bundle = bundle
        self.sandbox = sandbox
        self.device = device
        self.active_ability = ability or bundle.main_ability or "EntryAbility"
        self.active_tab = "overview"
        self.tab_history = []
        self._dirty = True
        self._log(
            f"Launched {bundle.bundle_name} ({bundle.app_label} v{bundle.version_name}) "
            f"ability={self.active_ability} modules={len(bundle.modules)} so={bundle.total_so_count}"
        )
        self._log(f"Sandbox EL2 base: {sandbox.slot_dir / 'el2' / 'base'}")
        self.elf_bridge.configure_for_sandbox(bundle, sandbox)
        elf_st = self.elf_bridge.status_dict()
        self._log(f"ELF loader bridge: {elf_st['detail']}")
        self._emit_event("ability", f"{bundle.bundle_name}/{self.active_ability}")
        self._rebuild_ui_tree()

    def _palette(self) -> Dict[str, Tuple[int, int, int, int]]:
        # Colors in (B, G, R, A) order!
        if self.appearance == "dark":
            return {
                "bg": (28, 24, 22, 255),
                "card": (44, 39, 36, 255),
                "card_border": (72, 66, 62, 255),
                "header": (64, 42, 24, 255),
                "accent": (246, 130, 59, 255),     # HarmonyOS blue (RGB 59,130,246)
                "accent_soft": (90, 56, 36, 255),
                "ok": (94, 197, 34, 255),          # Green
                "warn": (11, 158, 245, 255),       # Amber
                "text": (244, 242, 240, 255),
                "muted": (170, 165, 160, 255),
                "input_bg": (56, 51, 48, 255),
                "tab_bg": (34, 30, 28, 255),
                "ripple": (245, 180, 90, 255),
            }
        return {
            "bg": (248, 245, 242, 255),
            "card": (255, 255, 255, 255),
            "card_border": (228, 222, 218, 255),
            "header": (240, 118, 22, 255),         # HarmonyOS Blue header
            "accent": (235, 105, 10, 255),
            "accent_soft": (250, 234, 220, 255),
            "ok": (74, 163, 22, 255),
            "warn": (20, 128, 230, 255),
            "text": (36, 32, 28, 255),
            "muted": (124, 116, 110, 255),
            "input_bg": (244, 241, 238, 255),
            "tab_bg": (252, 250, 248, 255),
            "ripple": (240, 140, 40, 255),
        }

    def _rebuild_ui_tree(self) -> None:
        w, h = self.device.width, self.device.height
        b = self.bundle
        pad = 16
        hdr_h = 112
        tab_h = 68
        input_y = hdr_h + 14
        input_h = 44

        root = UiNode("n0", "StageRoot", (0, 0, w, h), desc=b.bundle_name if b else "hapsim")

        # Header
        header_title = f"{b.bundle_name} ({b.version_name})" if b else "hapsim"
        root.children.append(
            UiNode("n_hdr", "Header", (0, 0, w, hdr_h), text=header_title, res_id="header")
        )
        # Theme toggle button in header
        btn_w = 96
        theme_label = "Light" if self.appearance == "dark" else "Dark"
        root.children.append(
            UiNode(
                "n_theme",
                "Button",
                (w - pad - btn_w, 48, w - pad, 86),
                text=theme_label,
                res_id="btn_theme",
                clickable=True,
            )
        )

        # Interactive Search / Command TextField
        root.children.append(
            UiNode(
                "n_input",
                "TextInput",
                (pad, input_y, w - pad, input_y + input_h),
                text=self.search_text,
                hint="Filter or type text...",
                res_id="input_filter",
                clickable=True,
                field=True,
                focused=self.search_focused,
            )
        )

        # Content list area
        body_top = input_y + input_h + 14
        body_bot = h - tab_h - 10
        y = body_top - self.scroll_y
        idx = 1

        def add_card(nid: str, title: str, subtitle: str, clickable: bool = True, res_id: str = "") -> None:
            nonlocal y, idx
            ch = 74
            if y + ch > body_top and y < body_bot:
                card = UiNode(
                    nid,
                    "Card",
                    (pad, max(body_top, y), w - pad, min(body_bot, y + ch)),
                    text=title,
                    desc=subtitle,
                    res_id=res_id or nid,
                    clickable=clickable,
                )
                root.children.append(card)
            y += ch + 10
            idx += 1

        if b:
            if self.active_tab == "overview":
                enc_txt = "PLAINTEXT (RUNNABLE)" if b.all_plaintext else "CODEPROTECT ENCRYPTED"
                add_card("n_ov_bundle", f"Ability: {self.active_ability}", f"Entry: {b.entry_module} | {enc_txt}", True, "card_ability")
                add_card(
                    "n_ov_stats",
                    f"Modules: {len(b.modules)}  Native .so: {b.total_so_count}",
                    f"Frameworks: {', '.join(b.frameworks_detected) or 'ArkUI'}",
                    True,
                    "card_stats",
                )
                add_card(
                    "n_ov_tap",
                    f"Interactive Counter: {self.tap_count}",
                    "Tap here to verify input -> state -> redraw",
                    True,
                    "btn_counter",
                )
                add_card(
                    "n_ov_elf",
                    f"ELF Loader: {'READY' if self.elf_bridge.available else 'STANDBY'}",
                    f"Device: {self.device.name} {w}x{h} {self.appearance}",
                    False,
                    "card_elf",
                )
            elif self.active_tab == "modules":
                q = self.search_text.lower().strip()
                for mname in b.load_order:
                    m = b.modules[mname]
                    if q and q not in mname.lower() and q not in m.module_type.lower():
                        continue
                    add_card(
                        f"n_mod_{mname}",
                        f"[{m.module_type}] {mname}",
                        f"abc={m.encryption.status} ({m.encryption.abc_num_classes} cls) so={len(m.native_libs)}",
                        True,
                        f"mod_{mname}",
                    )
            elif self.active_tab == "libs":
                q = self.search_text.lower().strip()
                shown = 0
                for mname in b.load_order:
                    for lib in b.modules[mname].native_libs:
                        if q and q not in lib.name.lower():
                            continue
                        add_card(
                            f"n_so_{shown}",
                            lib.name,
                            f"{mname} | {lib.abi} | {lib.size // 1024} KB",
                            False,
                            f"so_{lib.name}",
                        )
                        shown += 1
                        if shown >= 40:
                            break
                    if shown >= 40:
                        break
            elif self.active_tab == "console":
                for i, line in enumerate(list(self._logs)[-20:]):
                    add_card(f"n_log_{i}", line[:48], line[48:110], False, f"log_{i}")

        # Bottom Tab Bar
        tabs = [
            ("overview", "Overview"),
            ("modules", "Modules"),
            ("libs", "Libs"),
            ("console", "Logs"),
        ]
        tw = w // len(tabs)
        for i, (tkey, tlabel) in enumerate(tabs):
            x0 = i * tw
            x1 = w if i == len(tabs) - 1 else (i + 1) * tw
            root.children.append(
                UiNode(
                    f"n_tab_{tkey}",
                    "Tab",
                    (x0, h - tab_h, x1, h),
                    text=tlabel,
                    res_id=f"tab_{tkey}",
                    clickable=True,
                    selected=(self.active_tab == tkey),
                )
            )

        self._ui_roots = [root]

    def render_frame(self) -> Tuple[bytearray, int, int]:
        self._rebuild_ui_tree()
        w, h = self.device.width, self.device.height
        pal = self._palette()
        c = _BgraCanvas(w, h, pal["bg"])

        pad = 16
        hdr_h = 112
        tab_h = 68

        # Header bar
        c.fill_rect(0, 0, w, hdr_h, pal["header"])
        b = self.bundle
        title_txt = (b.bundle_name if b else "hapsim")[:28]
        sub_txt = f"v{b.version_name} | {self.active_ability}" if b else "HarmonyOS Host"
        c.draw_text(pad, 44, title_txt, (255, 255, 255, 255), scale=2, max_w=w - 132)
        c.draw_text(pad, 74, sub_txt[:36], (235, 235, 235, 255), scale=1, max_w=w - 132)

        # Draw nodes from UI tree
        root = self._ui_roots[0]
        for node in root.children:
            l, t, r, bot = node.bounds
            nw, nh = r - l, bot - t
            if node.role == "Button" and node.res_id == "btn_theme":
                c.fill_rect(l, t, nw, nh, (255, 255, 255, 255) if self.appearance == "light" else (80, 74, 70, 255))
                c.draw_text(l + 14, t + 12, node.text, pal["accent"] if self.appearance == "light" else pal["text"], scale=2, max_w=nw - 16)
            elif node.role == "TextInput":
                c.fill_rect(l, t, nw, nh, pal["input_bg"])
                border = pal["accent"] if node.focused else pal["card_border"]
                c.stroke_rect(l, t, nw, nh, border, 2 if node.focused else 1)
                shown = node.text + ("_" if node.focused else "") if node.text or node.focused else node.hint
                col = pal["text"] if (node.text or node.focused) else pal["muted"]
                c.draw_text(l + 12, t + 14, shown[:40], col, scale=2, max_w=nw - 20)
            elif node.role == "Card":
                c.fill_rect(l, t, nw, nh, pal["card"])
                c.stroke_rect(l, t, nw, nh, pal["card_border"], 1)
                c.fill_rect(l, t, 5, nh, pal["accent"] if node.clickable else pal["ok"])
                c.draw_text(l + 14, t + 14, node.text[:38], pal["text"], scale=2, max_w=nw - 24)
                if node.desc:
                    c.draw_text(l + 14, t + 44, node.desc[:58], pal["muted"], scale=1, max_w=nw - 24)
            elif node.role == "Tab":
                c.fill_rect(l, t, nw, nh, pal["accent_soft"] if node.selected else pal["tab_bg"])
                c.fill_rect(l, t, nw, 2, pal["accent"] if node.selected else pal["card_border"])
                col = pal["accent"] if node.selected else pal["muted"]
                c.draw_text(l + 12, t + 22, node.text, col, scale=2, max_w=nw - 12)

        # Last touch indicator dot
        if self.last_touch is not None:
            tx, ty = self.last_touch
            c.fill_rect(tx - 6, ty - 6, 12, 12, pal["ripple"])

        self._dirty = False
        return (c.buf, w, h)

    def _hit_node(self, x: float, y: float) -> Optional[UiNode]:
        if not self._ui_roots:
            self._rebuild_ui_tree()
        # Reverse order so topmost interactive widget matches first
        for n in reversed(self._ui_roots[0].children):
            if (n.clickable or n.field) and n.contains(x, y):
                return n
        return None

    def dispatch_touch(self, action: str, x: float, y: float, pointer_id: int = 0) -> None:
        ix, iy = int(round(x)), int(round(y))
        if action == "down":
            self._drag_start = (x, y)
            self._drag_last_y = y
            self.last_touch = (ix, iy)
            self._dirty = True
            return
        if action == "move":
            if self._drag_start is not None:
                dy = self._drag_last_y - y
                self._drag_last_y = y
                if abs(dy) >= 1.0:
                    self.scroll_y = max(0, int(self.scroll_y + dy))
                    self._dirty = True
            self.last_touch = (ix, iy)
            return
        if action == "up":
            is_tap = True
            if self._drag_start is not None:
                dist = abs(x - self._drag_start[0]) + abs(y - self._drag_start[1])
                if dist > 20.0:
                    is_tap = False
            self._drag_start = None
            self.last_touch = (ix, iy)
            if is_tap:
                self._handle_tap(x, y)
            else:
                self._log(f"Swipe scroll -> scroll_y={self.scroll_y}")
            self._dirty = True

    def _handle_tap(self, x: float, y: float) -> None:
        hit = self._hit_node(x, y)
        if hit is None:
            self.search_focused = False
            self._log(f"Tap ({int(x)},{int(y)}) on background")
            return
        self.search_focused = hit.field
        if hit.res_id == "btn_theme":
            self.set_appearance("toggle")
        elif hit.res_id == "btn_counter":
            self.tap_count += 1
            self._log(f"Counter tapped -> {self.tap_count}")
            self._emit_event("tap", f"btn_counter count={self.tap_count}")
        elif hit.res_id.startswith("tab_"):
            new_tab = hit.res_id[4:]
            if new_tab != self.active_tab:
                self.tab_history.append(self.active_tab)
                self.active_tab = new_tab
                self.scroll_y = 0
                self._log(f"Switched tab -> {new_tab}")
                self._emit_event("tab", new_tab)
        elif hit.field:
            self._log("Focused TextInput")
            self._emit_event("focus", hit.res_id)
        else:
            self._log(f"Tapped {hit.res_id}: {hit.text}")
            self._emit_event("tap", hit.res_id)
        self._rebuild_ui_tree()

    def dispatch_wheel(self, x: float, y: float, delta_y: float) -> None:
        self.scroll_y = max(0, int(self.scroll_y - delta_y * 28))
        self._dirty = True

    def dispatch_key(self, key_name: str, modifiers: int = 0) -> None:
        kn = key_name.upper()
        if kn in ("BACK", "ESCAPE", "ESC", "2"):
            self.dispatch_back()
            return
        if kn in ("DEL", "BACKSPACE", "BKSP", "2055", "2071"):
            if self.search_text:
                self.search_text = self.search_text[:-1]
                self._dirty = True
                self._rebuild_ui_tree()
        elif kn in ("ENTER", "RETURN", "2054"):
            self._log(f"Key ENTER (input={self.search_text!r})")
            self._emit_event("key", "ENTER")
        else:
            self._log(f"Key {kn} mods=0x{modifiers:x}")
            self._emit_event("key", kn)
        self._dirty = True

    def dispatch_text(self, text: str) -> None:
        self.search_focused = True
        self.search_text += text
        self._log(f"Text input (+{len(text)} chars)")
        self._emit_event("text", f"len={len(self.search_text)}")
        self._dirty = True
        self._rebuild_ui_tree()

    def dispatch_back(self) -> bool:
        if self.search_focused:
            self.search_focused = False
            self._dirty = True
            self._log("Back dismissed TextInput focus")
            return True
        if self.tab_history:
            prev = self.tab_history.pop()
            self.active_tab = prev
            self.scroll_y = 0
            self._dirty = True
            self._log(f"Back -> tab {prev}")
            self._emit_event("back", f"tab={prev}")
            self._rebuild_ui_tree()
            return True
        self._log("Back at root screen")
        self._emit_event("back", "root")
        return False

    def launch_ability(self, ability_name: str) -> bool:
        self.active_ability = ability_name
        self.active_tab = "overview"
        self._dirty = True
        self._log(f"Switched ability -> {ability_name}")
        self._emit_event("ability", ability_name)
        self._rebuild_ui_tree()
        return True

    def set_appearance(self, mode: str) -> str:
        m = mode.lower().strip()
        if m == "toggle":
            self.appearance = "dark" if self.appearance == "light" else "light"
        elif m in ("light", "dark"):
            self.appearance = m
        self._dirty = True
        self._log(f"Appearance -> {self.appearance}")
        self._emit_event("appearance", self.appearance)
        return self.appearance

    def resize(self, device: DeviceProfile) -> None:
        self.device = device
        self._dirty = True
        self._rebuild_ui_tree()

    def get_ui_tree(self) -> List[UiNode]:
        self._rebuild_ui_tree()
        return self._ui_roots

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
            "tab": self.active_tab,
            "appearance": self.appearance,
            "tapCount": self.tap_count,
            "searchText": self.search_text,
            "uptimeMs": int((time.time() - self._started_at) * 1000),
            "elfLoader": self.elf_bridge.status_dict(),
        }

    def is_dirty(self) -> bool:
        return self._dirty

    def stop(self) -> None:
        self._log("BuiltinHostEngine stopped")


# ---------------------------------------------------------------- PreviewerEngineAdapter (skeleton for previewer-re)

class PreviewerEngineAdapter(BuiltinHostEngine):
    """Plugin adapter skeleton prepared to bridge the standalone OpenHarmony ArkUI runtime
    (`work/runtime/<os>-arm64/` / `runtime/hapsim_engine`) via C ABI / WebSocket IPC.

    Falls back cleanly to BuiltinHostEngine when the standalone runtime bundle is not yet
    installed, while reporting exact probe status in `info` and logs.
    """

    engine_name = "previewer-adapter"

    def __init__(self, elf_bridge: Optional[ElfLoaderBridge] = None):
        super().__init__(elf_bridge=elf_bridge)
        self.runtime_engine_bin = self._find_previewer_bin()
        self.prototype_dir = Path(__file__).resolve().parent.parent / "prototypes" / "previewer"

    @staticmethod
    def _find_previewer_bin() -> Optional[Path]:
        from .runtime_manager import find_engine_bin_dir

        d = find_engine_bin_dir()
        if d is None:
            return None
        for name in ("hapsim-engine", "Previewer"):
            p = d / name
            if p.is_file():
                return p
        return None

    def start(self, bundle: AppBundle, sandbox: AppSandbox, device: DeviceProfile, ability: Optional[str] = None) -> None:
        super().start(bundle, sandbox, device, ability)
        self._log(
            f"Standalone runtime probe: binary={self.runtime_engine_bin or 'none'}, "
            f"prototype_dir={'present' if self.prototype_dir.exists() else 'pending'}; "
            "using host shell rendering until standalone runtime bundle is installed"
        )


def create_runtime_engine(engine_choice: str = "auto", bundle: Optional[AppBundle] = None) -> RuntimeEngine:
    elf = ElfLoaderBridge()
    c = (engine_choice or "auto").lower()
    if c == "builtin":
        return BuiltinHostEngine(elf_bridge=elf)
    if c in ("previewer", "auto"):
        from .previewer_engine import PreviewerRuntimeEngine, find_runtime_previewer_bin_dir

        has_runtime = sys.platform == "darwin" and find_runtime_previewer_bin_dir() is not None
        if c == "previewer":
            return PreviewerRuntimeEngine(elf_bridge=elf)
        # auto: use standalone ArkUI runtime on macOS ARM64 when runtime bundle is present and bundle is plaintext
        if has_runtime and (bundle is None or bundle.all_plaintext):
            return PreviewerRuntimeEngine(elf_bridge=elf)
    return BuiltinHostEngine(elf_bridge=elf)
