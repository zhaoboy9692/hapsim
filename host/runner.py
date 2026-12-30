#!/usr/bin/env python3
"""Single-process hapsim host runner.

Coordinates:
  1. HAP/HSP/.app parsing & optional workspace extraction
  2. Virtual HarmonyOS EL1/EL2 sandbox & data slot locking
  3. RuntimeEngine initialization (builtin host shell / Previewer adapter / ELF bridge)
  4. DisplayBackend (macOS Cocoa+IOSurface window or cross-platform headless/SHM)
  5. ControlServer (TCP + Unix socket) & interactive main event loop
"""

from __future__ import annotations

import argparse
import atexit
import json
import os
import shlex
import signal
import sys
import threading
import time
from pathlib import Path
from typing import Any, Dict, List, Optional

from .control_server import ControlServer
from .hap_parser import AppBundle, extract_bundle, parse_bundle
from .runtime_iface import (
    DeviceProfile,
    RuntimeEngine,
    create_runtime_engine,
    flatten_ui_nodes,
    format_nodes_line,
    format_tree_indented,
    resolve_device_profile,
)
from .sandbox import AppSandbox, default_state_dir
from .webview_ipc import WebViewIpcServer
from .window_bridge import (
    CMD_APPEARANCE,
    CMD_BACK,
    CMD_DEVICE_FOLDABLE,
    CMD_DEVICE_PHONE,
    CMD_DEVICE_TABLET,
    CMD_HOME,
    CMD_RECORD_TOGGLE,
    CMD_ROTATE_LEFT,
    CMD_ROTATE_RIGHT,
    CMD_SCREENSHOT,
    DisplayBackend,
    EV_BACK,
    EV_CHAR,
    EV_CLOSE,
    EV_COMMAND,
    EV_HOME,
    EV_KEY,
    EV_RESIZE,
    EV_TOUCH_DOWN,
    EV_TOUCH_MOVE,
    EV_TOUCH_UP,
    EV_WHEEL,
    MOD_META,
    create_display_backend,
)


class HapsimHost:
    """In-process simulator host tying engine, display backend, sandbox, and control server."""

    def __init__(
        self,
        target: str,
        device_spec: str = "phone",
        headless: bool = False,
        display_backend: str = "auto",
        window_mode: str = "front",
        float_on_top: bool = False,
        appearance: str = "light",
        control_port: Optional[int] = None,
        control_bind: str = "127.0.0.1",
        control_unix: Optional[str] = None,
        engine_name: str = "auto",
        ability: Optional[str] = None,
        slot: Optional[str] = None,
        fresh: bool = False,
        unpack: bool = False,
        first_shot: Optional[str] = None,
        exit_after_first_frame: bool = False,
        owner: str = "",
        shm_out: Optional[str] = None,
        quiet: bool = False,
        raw_logs: bool = False,
    ):
        self.target = target
        self.device = resolve_device_profile(device_spec)
        self.headless = headless or (sys.platform != "darwin" and display_backend in ("auto", "headless"))
        self.display_choice = display_backend
        self.window_mode = window_mode
        self.float_on_top = float_on_top
        self.initial_appearance = appearance
        self.control_port_req = control_port
        self.control_bind = control_bind
        self.control_unix_req = control_unix
        self.engine_choice = engine_name
        self.requested_ability = ability
        self.slot = slot
        self.fresh = fresh
        self.unpack = unpack
        self.first_shot = first_shot
        self.exit_after_first_frame = exit_after_first_frame
        self.owner = owner or os.environ.get("HAPSIM_OWNER", "Local")
        self.shm_out = shm_out
        self.quiet = quiet or (os.environ.get("HAPSIM_QUIET") == "1")
        self.raw_logs = raw_logs or (os.environ.get("HAPSIM_RAW_LOGS") == "1")

        self.state_dir = default_state_dir()
        self.bundle: Optional[AppBundle] = None
        self.sandbox: Optional[AppSandbox] = None
        self.engine: Optional[RuntimeEngine] = None
        self.display: Optional[DisplayBackend] = None
        self.control: Optional[ControlServer] = None
        self.webview_ipc: Optional[WebViewIpcServer] = None

        self._lock = threading.RLock()
        self._quit_event = threading.Event()
        self._shutdown_lock = threading.Lock()
        self._shutdown_done = False
        self._sig_exit = False
        self._signals_installed = False
        self._frames_presented = 0
        self._last_frame_ts = 0.0
        self._recording_path: Optional[str] = None

    def install_signal_handlers(self) -> None:
        """Install SIGINT/SIGTERM/SIGHUP handlers BEFORE start() so signals received during
        35s cold startup still unwind cleanly and never leave ppid=1 Previewer orphans."""
        if self._signals_installed:
            return
        self._signals_installed = True
        atexit.register(self.shutdown)

        def _on_sig(_signum, _frame):
            self._sig_exit = True
            self._quit_event.set()
            eng = self.engine
            if eng is not None and hasattr(eng, "request_stop"):
                try:
                    eng.request_stop()  # type: ignore[attr-defined]
                except Exception:
                    pass
            disp = self.display
            if disp is not None:
                try:
                    disp.post_event(EV_CLOSE)
                except Exception:
                    pass

        for sig_name in ("SIGINT", "SIGTERM", "SIGHUP"):
            sig = getattr(signal, sig_name, None)
            if sig is not None:
                try:
                    signal.signal(sig, _on_sig)
                except (ValueError, OSError):
                    pass

    def start(self) -> None:
        t0 = time.monotonic()
        self.bundle = parse_bundle(self.target)

        unpacked_dir: Optional[Path] = None
        if self.unpack:
            unpacked_dir = extract_bundle(self.bundle, self.state_dir / "unpacked" / self.bundle.bundle_name)

        self.sandbox = AppSandbox(
            bundle_name=self.bundle.bundle_name,
            state_dir=self.state_dir,
            slot=self.slot,
            fresh=self.fresh,
            unpacked_dir=unpacked_dir,
        )

        self.engine = create_runtime_engine(self.engine_choice, bundle=self.bundle)
        if hasattr(self.engine, "stream_logs"):
            self.engine.stream_logs = not self.quiet  # type: ignore[attr-defined]
        if hasattr(self.engine, "raw_logs"):
            self.engine.raw_logs = self.raw_logs  # type: ignore[attr-defined]
        if self.initial_appearance in ("dark", "light"):
            # Pre-seed appearance before Previewer launches so initial -cm matches
            if hasattr(self.engine, "appearance"):
                self.engine.appearance = self.initial_appearance  # type: ignore[attr-defined]

        title = f"{self.bundle.app_label} — hapsim ({self.device.name})"
        fake_bars = os.environ.get("HAPSIM_FAKE_BARS") == "1"
        self.display = create_display_backend(
            width=self.device.width,
            height=self.device.height,
            scale=self.device.scale,
            headless=self.headless,
            backend=self.display_choice,
            window_mode=self.window_mode,
            float_on_top=self.float_on_top,
            status_bar_px=36 if fake_bars else 0,
            nav_bar_px=24 if fake_bars else 0,
            title=title,
            subtitle=self.owner,
            shm_file=self.shm_out,
        )

        # Attach live JPEG frame sink BEFORE engine.start() so Previewer's very first frame
        # immediately decodes via ImageIO into the Cocoa IOSurface ring and HFB1 SHM!
        def _on_live_jpeg(jpg_bytes: bytes, w: int, h: int) -> None:
            if not self.display:
                return
            rc = self.display.present_jpeg(jpg_bytes)
            if rc == 0:
                self._frames_presented += 1
                self._last_frame_ts = time.monotonic()
                dw, dh = self.display.width, self.display.height
                if dw > 0 and dh > 0 and (dw != self.device.width or dh != self.device.height):
                    ratio = dw / max(1, self.device.width)
                    self.device.width = dw
                    self.device.height = dh
                    self.device.scale = round(self.device.scale * ratio, 3)
                    self.device.orientation = "landscape" if dw > dh else "portrait"
                    if (dw > dh) != (self.device.orig_width > self.device.orig_height):
                        self.device.orig_width, self.device.orig_height = self.device.orig_height, self.device.orig_width

        self.engine.set_frame_sink(_on_live_jpeg)
        if self.display.supports_webview() and (
            not self.headless or os.environ.get("HAPSIM_FORCE_HOST_WEBVIEW") == "1"
        ):
            wv_sock = self.sandbox.tmp_dir / "webview.sock"
            self.webview_ipc = WebViewIpcServer(wv_sock, self.display, quiet=self.quiet)
            self.webview_ipc.start()
            if hasattr(self.engine, "webview_sock_path"):
                self.engine.webview_sock_path = str(wv_sock)  # type: ignore[attr-defined]
        self.engine.start(self.bundle, self.sandbox, self.device, ability=self.requested_ability)
        if self._quit_event.is_set():
            return
        if self.initial_appearance in ("dark", "light") and self.engine.engine_name == "builtin-host-shell":
            self.engine.set_appearance(self.initial_appearance)

        self._sync_system_bars()

        # Present initial software BGRA frame if engine renders synchronously (BuiltinHostEngine)
        self._present_if_dirty(force=True)
        first_ms = int((time.monotonic() - t0) * 1000)

        if self.first_shot:
            rc = self.display.save_png(self.first_shot)
            print(f"[hapsim] first-frame screenshot -> {self.first_shot} (rc={rc})", file=sys.stderr, flush=True)

        # Start control channel if requested
        if self.control_port_req is not None or self.control_unix_req:
            self.control = ControlServer(
                dispatcher=self.handle_command,
                tcp_port=self.control_port_req,
                bind_addr=self.control_bind,
                unix_path=self.control_unix_req,
            )
            port, upath = self.control.start()
            self.sandbox.publish_instance(
                control_port=port,
                control_unix=upath,
                meta={
                    "bundle": self.bundle.bundle_name,
                    "label": self.bundle.app_label,
                    "hap": self.bundle.input_path,
                    "device": self.device.name,
                    "owner": self.owner,
                    "engine": self.engine.engine_name,
                    "display": self.display.backend_name,
                    "headless": "1" if self.headless else "0",
                    "slot": self.sandbox.slot,
                },
            )
            ctl_desc = f"127.0.0.1:{port}" if port else ""
            if upath:
                ctl_desc = (ctl_desc + " " if ctl_desc else "") + f"unix:{upath}"
            print(f"[hapsim] control listening on {ctl_desc}", file=sys.stderr, flush=True)

        print(
            f"[hapsim] first frame in {first_ms} ms | {self.bundle.bundle_name} "
            f"({self.device.width}x{self.device.height}, {self.display.backend_name}, "
            f"headless={self.headless})",
            file=sys.stderr,
            flush=True,
        )

    def _sync_system_bars(self) -> None:
        if not self.display or not self.engine:
            return
        if os.environ.get("HAPSIM_FAKE_BARS") == "1":
            st = self.engine.get_state_summary()
            dark_icons = st.get("appearance") == "light"
            self.display.set_system_bars(36, 24, False, dark_icons)
        else:
            self.display.set_system_bars(0, 0, False, False)

    def _present_if_dirty(self, force: bool = False) -> bool:
        with self._lock:
            if not self.engine or not self.display:
                return False
            if not force and not self.engine.is_dirty():
                return False
            bgra, w, h = self.engine.render_frame()
            if not bgra:
                return False
            rc = self.display.present_bgra(bgra, w, h, w * 4)
            if rc == 0:
                self._frames_presented += 1
                self._last_frame_ts = time.monotonic()
                return True
            return False

    def _process_window_events(self) -> None:
        if not self.display or not self.engine:
            return
        pending_chars: List[str] = []

        def _flush_chars() -> None:
            if pending_chars and self.engine:
                self.engine.dispatch_text("".join(pending_chars))
                pending_chars.clear()

        while True:
            ev = self.display.poll_event()
            if ev is None:
                break
            with self._lock:
                t = ev.type
                if t == EV_CHAR:
                    cp = int(ev.v)
                    if 0 < cp < 0x110000:
                        pending_chars.append(chr(cp))
                    continue
                _flush_chars()
                if t == EV_CLOSE:
                    self._quit_event.set()
                    return
                elif t == EV_TOUCH_DOWN:
                    self._last_touch_down_ts = time.monotonic()
                    self._touch_down_xy = (ev.x, ev.y)
                    self._touch_moved_since_down = False
                    if not self.quiet:
                        print(
                            f"[hapsim:input] mouse down dev=({ev.x:.1f},{ev.y:.1f}) "
                            f"screen={self.device.width}x{self.device.height}",
                            file=sys.stderr, flush=True,
                        )
                    if self.engine.engine_name in ("arkui-runtime", "deveco-previewer"):
                        self.engine.dispatch_touch("down", ev.x, ev.y, int(ev.v), wait_reply=False)  # type: ignore[call-arg]
                    else:
                        self.engine.dispatch_touch("down", ev.x, ev.y, int(ev.v))
                elif t == EV_TOUCH_MOVE:
                    dx0, dy0 = getattr(self, "_touch_down_xy", (ev.x, ev.y))
                    if ((ev.x - dx0) ** 2 + (ev.y - dy0) ** 2) > 64.0:
                        self._touch_moved_since_down = True
                    if self.engine.engine_name in ("arkui-runtime", "deveco-previewer"):
                        self.engine.dispatch_touch("move", ev.x, ev.y, int(ev.v), wait_reply=False)  # type: ignore[call-arg]
                    else:
                        self.engine.dispatch_touch("move", ev.x, ev.y, int(ev.v))
                elif t == EV_TOUCH_UP:
                    dt = time.monotonic() - getattr(self, "_last_touch_down_ts", 0.0)
                    is_drag = getattr(self, "_touch_moved_since_down", False)
                    if self.engine.engine_name in ("arkui-runtime", "deveco-previewer"):
                        if not is_drag and 0.0 <= dt < 0.035:
                            time.sleep(0.035 - dt)
                            dt = time.monotonic() - getattr(self, "_last_touch_down_ts", 0.0)
                        if not self.quiet:
                            print(
                                f"[hapsim:input] mouse up   dev=({ev.x:.1f},{ev.y:.1f}) "
                                f"dt={int(dt * 1000)}ms kind={'drag' if is_drag else 'tap'}",
                                file=sys.stderr, flush=True,
                            )
                        self.engine.dispatch_touch("up", ev.x, ev.y, int(ev.v), wait_reply=False)  # type: ignore[call-arg]
                    else:
                        self.engine.dispatch_touch("up", ev.x, ev.y, int(ev.v))
                elif t == EV_WHEEL:
                    if not self.quiet:
                        print(f"[hapsim:input] wheel dev=({ev.x:.1f},{ev.y:.1f}) delta={ev.v:.2f}", file=sys.stderr, flush=True)
                    self.engine.dispatch_wheel(ev.x, ev.y, ev.v)
                elif t == EV_BACK:
                    if not self.quiet:
                        print("[hapsim:input] back", file=sys.stderr, flush=True)
                    self.engine.dispatch_back()
                elif t == EV_HOME:
                    if not self.quiet:
                        print("[hapsim:input] home", file=sys.stderr, flush=True)
                    self.engine.launch_ability(self.bundle.main_ability or "EntryAbility")
                elif t == EV_KEY:
                    kcode = int(ev.v)
                    mods = int(ev.x)
                    if not self.quiet:
                        print(f"[hapsim:input] key code={kcode} mods=0x{mods:x}", file=sys.stderr, flush=True)
                    if self.engine.engine_name == "builtin-host-shell" and kcode == 2038 and (mods & MOD_META):
                        if sys.platform == "darwin":
                            try:
                                import subprocess
                                pasted = subprocess.run(["pbpaste"], capture_output=True, timeout=1.0).stdout.decode("utf-8", "replace")
                                if pasted:
                                    self.engine.dispatch_text(pasted)
                            except Exception:
                                pass
                    else:
                        self.engine.dispatch_key(str(kcode), mods)
                elif t == EV_RESIZE:
                    nw = max(180, int(round(ev.x)))
                    nh = max(180, int(round(ev.y)))
                    if nw != self.device.width or nh != self.device.height:
                        self.device = DeviceProfile(
                            self.device.name, nw, nh, self.device.scale, self.device.density_dpi,
                            self.device.device_type, "landscape" if nw > nh else "portrait",
                        )
                        self.engine.resize(self.device)
                elif t == EV_COMMAND:
                    self._handle_menu_command(int(round(ev.x)))
        if pending_chars:
            with self._lock:
                _flush_chars()

    def _handle_menu_command(self, tag: int) -> None:
        if tag == CMD_SCREENSHOT and self.sandbox and self.display:
            out = self.sandbox.screenshots_dir / f"shot-{int(time.time())}.png"
            self.display.save_png(out)
            print(f"[hapsim] saved screenshot: {out}", file=sys.stderr, flush=True)
        elif tag == CMD_RECORD_TOGGLE and self.sandbox and self.display:
            if self._recording_path:
                dur = self.display.record_stop()
                print(f"[hapsim] stopped recording ({dur} ms): {self._recording_path}", file=sys.stderr, flush=True)
                self._recording_path = None
            else:
                out = self.sandbox.screenshots_dir / f"rec-{int(time.time())}.mp4"
                if self.display.record_start(out) == 0:
                    self._recording_path = str(out)
                    print(f"[hapsim] recording to: {out}", file=sys.stderr, flush=True)
        elif tag == CMD_APPEARANCE:
            self.handle_command("appearance", "toggle")
        elif tag == CMD_ROTATE_LEFT:
            self.handle_command("rotate", "left")
        elif tag == CMD_ROTATE_RIGHT:
            self.handle_command("rotate", "right")
        elif tag == CMD_DEVICE_PHONE:
            self.handle_command("device", "phone")
        elif tag == CMD_DEVICE_FOLDABLE:
            self.handle_command("device", "foldable")
        elif tag == CMD_DEVICE_TABLET:
            self.handle_command("device", "tablet")
        elif tag == CMD_HOME:
            self.handle_command("home", "")
        elif tag == CMD_BACK:
            self.handle_command("back", "")

    def run_forever(self) -> int:
        self.install_signal_handlers()
        try:
            if self.exit_after_first_frame or self._quit_event.is_set():
                return 0
            seen_seq = self.display.event_seq() if self.display else 0
            while not self._quit_event.is_set():
                if self.display and not self.headless:
                    self.display.pump_events(8)
                    self._process_window_events()
                    self._present_if_dirty()
                else:
                    if self.display:
                        seen_seq = self.display.wait_event(seen_seq, 50)
                    else:
                        time.sleep(0.05)
                    self._process_window_events()
                    self._present_if_dirty()
        finally:
            self.shutdown()
        return 0

    def shutdown(self) -> None:
        with self._shutdown_lock:
            if self._shutdown_done:
                return
            self._shutdown_done = True

        ctrl, self.control = self.control, None
        wv, self.webview_ipc = self.webview_ipc, None
        eng, self.engine = self.engine, None
        disp, self.display = self.display, None
        sb, self.sandbox = self.sandbox, None

        if ctrl is not None:
            try:
                ctrl.stop()
            except Exception:
                pass
        if wv is not None:
            try:
                wv.stop()
            except Exception:
                pass
        if eng is not None:
            try:
                if self._sig_exit:
                    try:
                        eng.stop(fast=True)  # type: ignore[call-arg]
                    except TypeError:
                        eng.stop()
                else:
                    eng.stop()
            except Exception:
                pass
        if disp is not None:
            try:
                disp.close()
            except Exception:
                pass
        if sb is not None:
            try:
                sb.cleanup()
            except Exception:
                pass

    # ------------------------------------------------------------ Control Command Handler

    def _wait_next_frame(self, prev_count: int, timeout_sec: float = 0.35) -> None:
        deadline = time.monotonic() + timeout_sec
        while self._frames_presented <= prev_count and time.monotonic() < deadline:
            time.sleep(0.02)

    def handle_command(self, verb: str, arg: str) -> str:
        assert self.bundle is not None and self.engine is not None and self.display is not None and self.sandbox is not None
        if verb == "ping":
            return "pong"

        if verb == "info":
            st = self.engine.get_state_summary()
            win_st = self.display.get_stats()
            payload = {
                "bundleName": self.bundle.bundle_name,
                "appLabel": self.bundle.app_label,
                "versionName": self.bundle.version_name,
                "versionCode": self.bundle.version_code,
                "entryModule": self.bundle.entry_module,
                "mainAbility": self.bundle.main_ability,
                "activeAbility": st.get("ability"),
                "activeTab": st.get("tab"),
                "engine": st.get("engine"),
                "displayBackend": win_st.get("backend"),
                "headless": self.headless,
                "device": self.device.name,
                "width": self.device.width,
                "height": self.device.height,
                "scale": self.device.scale,
                "orientation": self.device.orientation,
                "appearance": st.get("appearance"),
                "pid": os.getpid(),
                "slot": self.sandbox.slot,
                "frames": self._frames_presented,
                "allPlaintext": self.bundle.all_plaintext,
                "encryption": self.bundle.encryption_summary,
                "modulesCount": len(self.bundle.modules),
                "soCount": self.bundle.total_so_count,
                "elfLoader": st.get("elfLoader"),
                "bridgeDylib": st.get("bridgeDylib", ""),
                "patchedArkRuntime": st.get("patchedArkRuntime", ""),
                "previewerFrames": st.get("previewerFrames", 0),
                "inspectorRawLen": st.get("inspectorRawLen", 0),
            }
            return json.dumps(payload, ensure_ascii=False)

        if verb == "shot":
            out_path = arg.strip()
            if not out_path:
                out_path = str(self.sandbox.screenshots_dir / f"shot-{int(time.time() * 1000)}.png")
            self._present_if_dirty()
            rc = self.display.save_png(out_path)
            if rc != 0:
                return f"error: save_png failed (rc={rc})"
            return f"ok {Path(out_path).expanduser().resolve()} {self.display.width}x{self.display.height}"

        if verb in ("nodes",):
            with self._lock:
                roots = self.engine.get_ui_tree()
            return format_nodes_line(roots)

        if verb in ("tree", "viewtree"):
            with self._lock:
                roots = self.engine.get_ui_tree()
            if arg.strip().lower() in ("json", "--json"):
                return json.dumps([r.to_dict() for r in roots], ensure_ascii=False)
            return format_tree_indented(roots)

        if verb == "tap":
            parts = arg.split()
            if len(parts) < 2:
                return "error: usage: tap X Y"
            x, y = float(parts[0]), float(parts[1])
            before = self._frames_presented
            with self._lock:
                self.display.set_cursor(x, y, True, False)
                self.engine.dispatch_touch("down", x, y, 0)
                if self.engine.engine_name != "builtin-host-shell":
                    time.sleep(0.06)
                self.engine.dispatch_touch("up", x, y, 0)
                self.display.set_cursor(x, y, False, False)
            self._present_if_dirty()
            if self.engine.engine_name != "builtin-host-shell":
                self._wait_next_frame(before, timeout_sec=0.35)
            return f"ok {int(round(x))},{int(round(y))}"

        if verb == "tap-text":
            needle = arg.strip().strip('"').strip("'").lower()
            if not needle:
                return "error: usage: tap-text TEXT"
            before = self._frames_presented
            with self._lock:
                nodes = flatten_ui_nodes(self.engine.get_ui_tree())
                # Exact match first, then substring
                target_node = next(
                    (n for n in nodes if (n.text or n.desc or n.hint).lower() == needle),
                    None,
                )
                if target_node is None:
                    target_node = next(
                        (n for n in nodes if needle in (n.text or n.desc or n.hint).lower()),
                        None,
                    )
                if target_node is None:
                    return f"not found: {arg.strip()}"
                cx, cy = target_node.center()
                self.display.set_cursor(cx, cy, True, False)
                self.engine.dispatch_touch("down", cx, cy, 0)
                if self.engine.engine_name != "builtin-host-shell":
                    time.sleep(0.06)
                self.engine.dispatch_touch("up", cx, cy, 0)
                self.display.set_cursor(cx, cy, False, False)
            self._present_if_dirty()
            if self.engine.engine_name != "builtin-host-shell":
                self._wait_next_frame(before, timeout_sec=0.35)
            return f"tapped {cx},{cy}"

        if verb in ("swipe", "drag"):
            parts = arg.split()
            if len(parts) < 4:
                return f"error: usage: {verb} X1 Y1 X2 Y2 [MS]"
            x1, y1, x2, y2 = map(float, parts[:4])
            dur_ms = max(60, min(3000, int(parts[4]))) if len(parts) >= 5 else 240
            steps = max(6, min(24, dur_ms // 16))
            step_sec = (dur_ms / 1000.0) / float(steps)
            before = self._frames_presented
            is_prev = self.engine.engine_name in ("arkui-runtime", "deveco-previewer")
            with self._lock:
                if is_prev:
                    self.engine.dispatch_touch("down", x1, y1, 0, wait_reply=False)  # type: ignore[call-arg]
                else:
                    self.engine.dispatch_touch("down", x1, y1, 0)
                for i in range(1, steps + 1):
                    t = i / float(steps)
                    if is_prev:
                        time.sleep(step_sec)
                        self.engine.dispatch_touch("move", x1 + (x2 - x1) * t, y1 + (y2 - y1) * t, 0, wait_reply=False)  # type: ignore[call-arg]
                    else:
                        self.engine.dispatch_touch("move", x1 + (x2 - x1) * t, y1 + (y2 - y1) * t, 0)
                if is_prev:
                    time.sleep(0.012)
                    self.engine.dispatch_touch("up", x2, y2, 0, wait_reply=False)  # type: ignore[call-arg]
                else:
                    self.engine.dispatch_touch("up", x2, y2, 0)
            self._present_if_dirty()
            if is_prev:
                self._wait_next_frame(before, timeout_sec=0.45)
            return "ok"

        if verb == "wheel":
            parts = arg.split()
            if len(parts) < 3:
                return "error: usage: wheel X Y DELTA"
            x, y, dy = float(parts[0]), float(parts[1]), float(parts[2])
            with self._lock:
                self.engine.dispatch_wheel(x, y, dy)
            self._present_if_dirty()
            return "ok"

        if verb in ("text", "type"):
            if not arg:
                return f"error: usage: {verb} TEXT"
            with self._lock:
                self.engine.dispatch_text(arg)
            self._present_if_dirty()
            return f"ok {len(arg)} chars"

        if verb == "key":
            parts = arg.split()
            if not parts:
                return "error: usage: key NAME [COUNT] [MODS]"
            kname = parts[0]
            count = int(parts[1]) if len(parts) >= 2 and parts[1].isdigit() else 1
            mods = int(parts[2], 0) if len(parts) >= 3 else 0
            with self._lock:
                for _ in range(max(1, min(count, 100))):
                    self.engine.dispatch_key(kname, mods)
            self._present_if_dirty()
            return "ok"

        if verb == "back":
            with self._lock:
                consumed = self.engine.dispatch_back()
            self._present_if_dirty()
            return "ok" if consumed else "ok root"

        if verb == "home":
            with self._lock:
                self.engine.launch_ability(self.bundle.main_ability or "EntryAbility")
            self._present_if_dirty()
            return "ok"

        if verb == "launch":
            ab = arg.strip() or (self.bundle.main_ability or "EntryAbility")
            with self._lock:
                self.engine.launch_ability(ab)
            self._present_if_dirty()
            return f"ok {ab}"

        if verb == "logs":
            a = arg.strip()
            if a == "clear":
                with self._lock:
                    self.engine.clear_logs()
                return "ok"
            limit = int(a) if a.isdigit() else 50
            with self._lock:
                lines = self.engine.get_logs(limit=limit)
            return " | ".join(lines) if lines else "(no logs)"

        if verb == "events":
            since = int(arg.strip()) if arg.strip().isdigit() else 0
            with self._lock:
                evs, head = self.engine.get_events(since=since)
            return json.dumps({"next": head, "events": evs}, ensure_ascii=False)

        if verb == "appearance":
            mode = arg.strip() or "toggle"
            with self._lock:
                new_m = self.engine.set_appearance(mode)
                self._sync_system_bars()
            self._present_if_dirty()
            return f"ok {new_m}"

        if verb == "rotate":
            d = arg.strip().lower() or "right"
            with self._lock:
                if d in ("portrait", "landscape"):
                    target_o = d
                else:
                    target_o = "landscape" if self.device.orientation == "portrait" else "portrait"
                self.device = self.device.rotated(target_o)
                self.display.resize(self.device.width, self.device.height, self.device.scale)
                self.engine.resize(self.device)
            self._present_if_dirty(force=True)
            return f"ok {self.device.orientation} {self.device.width}x{self.device.height}"

        if verb in ("device", "resize"):
            spec = arg.strip()
            if not spec:
                return f"{self.device.name} {self.device.width}x{self.device.height}@{self.device.scale}"
            with self._lock:
                self.device = resolve_device_profile(spec)
                self.display.resize(self.device.width, self.device.height, self.device.scale)
                self.engine.resize(self.device)
            self._present_if_dirty(force=True)
            return f"ok {self.device.name} {self.device.width}x{self.device.height}"

        if verb == "settle":
            t0 = time.monotonic()
            self._present_if_dirty()
            elapsed = int((time.monotonic() - t0) * 1000)
            return f"settled {elapsed}ms"

        if verb == "stats":
            ws = self.display.get_stats()
            ws["pid"] = os.getpid()
            ws["slot"] = self.sandbox.slot
            return json.dumps(ws, ensure_ascii=False)

        if verb == "window":
            parts = arg.split()
            if not parts:
                ws = self.display.get_stats()
                return (
                    f"{'headless' if ws['headless'] else ('visible' if ws['visible'] else 'hidden')} "
                    f"{ws['width']}x{ws['height']}@{ws['scale']}"
                )
            sub = parts[0].lower()
            if sub in ("front", "show", "nofocus", "background", "minimize", "minimized", "hide", "hidden"):
                m = {"show": "front", "minimize": "minimized", "hide": "hidden"}.get(sub, sub)
                self.display.set_mode(m)
                return f"ok {m}"
            if sub == "float" and len(parts) >= 2:
                en = parts[1].lower() in ("on", "1", "true")
                self.display.set_float(en)
                return f"ok float={'on' if en else 'off'}"
            if sub == "size":
                vw, vh = self.display.get_view_size()
                return f"{vw:.1f}x{vh:.1f} -> {self.display.width}x{self.display.height}"
            if sub == "view-click" and len(parts) >= 3:
                vx, vy = float(parts[1]), float(parts[2])
                vw, vh = self.display.get_view_size()
                dx, dy = self.display.map_view_point(vx, vy, vw, vh)
                before = self._frames_presented
                self.display.inject_view_mouse(EV_TOUCH_DOWN, vx, vy)
                time.sleep(0.08)
                self.display.inject_view_mouse(EV_TOUCH_UP, vx, vy)
                if self.engine.engine_name != "builtin-host-shell":
                    self._wait_next_frame(before, timeout_sec=0.55)
                return f"ok view=({vx:.1f},{vy:.1f}) dev=({dx:.1f},{dy:.1f})"
            if sub == "view-drag" and len(parts) >= 5:
                vx1, vy1, vx2, vy2 = map(float, parts[1:5])
                dur_ms = max(80, min(2000, int(parts[5]))) if len(parts) >= 6 else 240
                steps = max(6, min(24, dur_ms // 16))
                step_sec = (dur_ms / 1000.0) / float(steps)
                vw, vh = self.display.get_view_size()
                dx1, dy1 = self.display.map_view_point(vx1, vy1, vw, vh)
                dx2, dy2 = self.display.map_view_point(vx2, vy2, vw, vh)
                before = self._frames_presented
                self.display.inject_view_mouse(EV_TOUCH_DOWN, vx1, vy1)
                for i in range(1, steps + 1):
                    t = i / float(steps)
                    time.sleep(step_sec)
                    self.display.inject_view_mouse(EV_TOUCH_MOVE, vx1 + (vx2 - vx1) * t, vy1 + (vy2 - vy1) * t)
                time.sleep(0.015)
                self.display.inject_view_mouse(EV_TOUCH_UP, vx2, vy2)
                if self.engine.engine_name != "builtin-host-shell":
                    self._wait_next_frame(before, timeout_sec=0.55)
                return f"ok view=({vx1:.1f},{vy1:.1f})->({vx2:.1f},{vy2:.1f}) dev=({dx1:.1f},{dy1:.1f})->({dx2:.1f},{dy2:.1f})"
            if sub == "view-key" and len(parts) >= 2:
                kcode = int(parts[1])
                mods = int(parts[2], 0) if len(parts) >= 3 else 0
                before = self._frames_presented
                self.display.post_event(EV_KEY, float(mods), 0.0, float(kcode))
                if self.engine.engine_name != "builtin-host-shell":
                    self._wait_next_frame(before, timeout_sec=0.35)
                return f"ok key={kcode} mods={mods}"
            if sub == "view-char" and len(parts) >= 2:
                raw_txt = arg.split(None, 1)[1]
                before = self._frames_presented
                for ch in raw_txt:
                    self.display.post_event(EV_CHAR, 0.0, 0.0, float(ord(ch)))
                if self.engine.engine_name != "builtin-host-shell":
                    self._wait_next_frame(before, timeout_sec=0.45)
                return f"ok chars={len(raw_txt)}"
            return "error: usage: window [front|nofocus|background|minimize|hide|float on|off|size|view-click VX VY|view-key CODE [MODS]|view-char TEXT]"

        if verb == "webview":
            if not self.webview_ipc:
                if not self.display.supports_webview():
                    return "error: native WKWebView overlay unavailable on this display backend"
                wv_sock = self.sandbox.tmp_dir / "webview.sock"
                self.webview_ipc = WebViewIpcServer(wv_sock, self.display, quiet=self.quiet)
                self.webview_ipc.start()
            if not arg.strip():
                return json.dumps({"ok": True, "sock": str(self.webview_ipc.sock_path)})
            try:
                cmd_obj = json.loads(arg)
                if not isinstance(cmd_obj, dict):
                    return "error: webview expects a JSON object"
                res = self.webview_ipc.dispatch_command(cmd_obj)
                return json.dumps(res, ensure_ascii=False)
            except Exception as e:
                return f"error: webview command failed: {e}"

        if verb == "record":
            parts = arg.split(None, 1)
            if not parts:
                return f"recording {self._recording_path}" if self._recording_path else "idle"
            sub = parts[0].lower()
            if sub == "start":
                out = parts[1].strip() if len(parts) > 1 else str(self.sandbox.screenshots_dir / f"rec-{int(time.time())}.mp4")
                rc = self.display.record_start(out)
                if rc != 0:
                    return f"error: record_start failed (rc={rc})"
                self._recording_path = out
                return f"ok {out}"
            if sub == "stop":
                dur = self.display.record_stop()
                self._recording_path = None
                return f"ok {dur}ms" if dur >= 0 else "error: not recording"
            return "error: usage: record [start FILE|stop]"

        if verb == "quit":
            self._quit_event.set()
            self.display.post_event(EV_CLOSE)
            return "ok"

        return f"error: unknown command '{verb}'"


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(prog="hapsim", description="Run HarmonyOS .hap/.hsp in a single native host process")
    ap.add_argument("target", help="Path to .hap, .hsp, .app, or directory of modules")
    ap.add_argument("--device", default="phone", help="Device profile: phone|mate70|pura70|foldable|tablet|WxH[@scale]")
    ap.add_argument("--headless", action="store_true", help="Run offscreen with no GUI window (default on Linux)")
    ap.add_argument("--display", default="auto", choices=["auto", "cocoa", "headless", "shm", "linux-native"], help="Display backend")
    ap.add_argument("--window", default="front", choices=["front", "nofocus", "background", "minimized", "hidden"])
    ap.add_argument("--float-on-top", action="store_true", help="Keep Mac window floating above other apps")
    ap.add_argument("--appearance", default="light", choices=["light", "dark"])
    ap.add_argument("--control", metavar="PORT|auto", help="Enable TCP control channel on PORT or 'auto'")
    ap.add_argument("--control-bind", default="127.0.0.1", help="Bind address for TCP control server")
    ap.add_argument("--control-unix", metavar="PATH", help="Enable Unix domain socket control channel at PATH")
    ap.add_argument("--engine", default="auto", choices=["auto", "builtin", "previewer"], help="Runtime engine")
    ap.add_argument("--ability", help="Override entry Ability name")
    ap.add_argument("--slot", help="Persistent data slot name (default: auto)")
    ap.add_argument("--fresh", action="store_true", help="Erase data slot before launch")
    ap.add_argument("--unpack", action="store_true", help="Unpack modules into work/unpacked/<bundle>")
    ap.add_argument("--shot", metavar="FILE.png", help="Save first-frame screenshot to FILE.png")
    ap.add_argument("--exit-after-first-frame", action="store_true", help="Exit right after presenting first frame")
    ap.add_argument("--shm-out", metavar="PATH", help="Mirror BGRA framebuffer to file/SHM path for external viewers")
    ap.add_argument("--quiet", action="store_true", help="Suppress live engine/input terminal logs (default: stream all logs to stderr)")
    ap.add_argument("--raw-logs", action="store_true", help="Print every raw line including high-frequency RenderService debug spam")
    args = ap.parse_args(argv)

    ctl_port: Optional[int] = None
    if args.control is not None:
        ctl_port = 0 if args.control.lower() == "auto" else int(args.control)

    host = HapsimHost(
        target=args.target,
        device_spec=args.device,
        headless=args.headless,
        display_backend=args.display,
        window_mode=args.window,
        float_on_top=args.float_on_top,
        appearance=args.appearance,
        control_port=ctl_port,
        control_bind=args.control_bind,
        control_unix=args.control_unix,
        engine_name=args.engine,
        ability=args.ability,
        slot=args.slot,
        fresh=args.fresh,
        unpack=args.unpack,
        first_shot=args.shot,
        exit_after_first_frame=args.exit_after_first_frame,
        shm_out=args.shm_out,
        quiet=args.quiet,
        raw_logs=args.raw_logs,
    )
    host.install_signal_handlers()
    try:
        host.start()
        return host.run_forever()
    finally:
        host.shutdown()


if __name__ == "__main__":
    raise SystemExit(main())
