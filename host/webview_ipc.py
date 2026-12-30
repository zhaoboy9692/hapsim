#!/usr/bin/env python3
"""Bidirectional NDJSON Unix Domain Socket IPC server for native macOS WKWebView overlays.

Connects `native/bridge/` (`hapsim_webview`) running inside the ArkUI engine subprocess
to the real macOS `WKWebView` subviews hosted inside `HapsimView` (`libhapsim_window.dylib`).

Protocol (one UTF-8 JSON object per newline, aligned with #278 & #279):
  Bridge -> Host:
    {"op":"create", "webId":1, "x":0, "y":240, "w":1080, "h":2100, "ua":"...", "url":"...", "visible":true}
    {"op":"setFrame", "webId":1, "x":0, "y":240, "w":1080, "h":2100, "origW":1080, "origH":2340, "visible":true}
    {"op":"setVisible", "webId":1, "visible":true}
    {"op":"setUserAgent", "webId":1, "ua":"..."}
    {"op":"loadUrl", "webId":1, "url":"https://...", "headers":{...}}
    {"op":"loadData", "webId":1, "data":"<html>...", "mimeType":"text/html", "encoding":"utf-8", "baseUrl":"..."}
    {"op":"evalJs", "webId":1, "reqId":42, "script":"document.title"}
    {"op":"setCookie", "url":"https://...", "cookie":"k=v; Path=/"}
    {"op":"registerProxy", "webId":1, "name":"WeixinJSBridge", "methods":["invoke","call"]}
    {"op":"jsBridgeResult", "webId":1, "callId":7, "result":"{...}"}
    {"op":"navigate", "webId":1, "action":"back|forward|reload|stop"}
    {"op":"destroy", "webId":1}
  Host -> Bridge:
    {"event":"pageBegin|pageEnd|progress|title|error|loadIntercept|evalResult|jsBridge", "webId":1, ...}

Pure Python 3 stdlib only.
"""

from __future__ import annotations

import json
import os
import socket
import sys
import threading
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional

from .window_bridge import DisplayBackend


class WebViewIpcServer:
    """Hosts `HAPSIM_WEBVIEW_SOCK` and forwards commands/events to DisplayBackend WKWebView."""

    def __init__(
        self,
        sock_path: Path,
        display: DisplayBackend,
        *,
        quiet: bool = False,
        on_event: Optional[Callable[[Dict[str, Any]], None]] = None,
    ):
        self.sock_path = Path(sock_path)
        self.display = display
        self.quiet = quiet
        self._on_event = on_event

        self._srv: Optional[socket.socket] = None
        self._clients_lock = threading.Lock()
        self._clients: List[socket.socket] = []
        self._stop = False
        self._accept_thread: Optional[threading.Thread] = None

    def start(self) -> Path:
        self.sock_path.parent.mkdir(parents=True, exist_ok=True)
        if self.sock_path.exists():
            try:
                self.sock_path.unlink()
            except OSError:
                pass
        self._srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self._srv.bind(str(self.sock_path))
        self._srv.listen(8)
        self._srv.settimeout(0.4)

        self.display.webview_set_callback(self._handle_native_event)
        self._accept_thread = threading.Thread(
            target=self._accept_loop, name="hapsim-webview-ipc", daemon=True
        )
        self._accept_thread.start()
        return self.sock_path

    def _log(self, msg: str) -> None:
        if not self.quiet:
            try:
                sys.stderr.write(f"[hapsim:webview] {msg}\n")
                sys.stderr.flush()
            except OSError:
                pass

    def _handle_native_event(self, web_id: int, event_json: str) -> None:
        try:
            obj = json.loads(event_json)
        except Exception:
            obj = {"event": "raw", "webId": web_id, "raw": event_json}
        ev_name = obj.get("event") or obj.get("type") or ""
        if ev_name:
            obj.setdefault("event", ev_name)
            obj.setdefault("type", ev_name)
        obj.setdefault("webId", web_id)
        obj.setdefault("id", web_id)
        if ev_name in ("pageBegin", "pageEnd", "error", "jsBridge", "evalResult"):
            if ev_name == "evalResult":
                res_s = str(obj.get("result") if obj.get("error") is None else f"ERR:{obj.get('error')}")[:100]
                detail = f"reqId={obj.get('reqId')} -> {res_s!r}"
            elif ev_name == "jsBridge":
                detail = f"{obj.get('object')}.{obj.get('method')} callId={obj.get('callId')} sync={obj.get('sync', False)}"
            else:
                detail = obj.get("url") or obj.get("message") or ""
            self._log(f"event {ev_name} webId={web_id} {detail}")
        if self._on_event is not None:
            try:
                self._on_event(obj)
            except Exception:
                pass
        wire = (json.dumps(obj, separators=(",", ":"), ensure_ascii=False) + "\n").encode("utf-8")
        dead: List[socket.socket] = []
        with self._clients_lock:
            for c in list(self._clients):
                try:
                    c.sendall(wire)
                except OSError:
                    dead.append(c)
            for c in dead:
                if c in self._clients:
                    self._clients.remove(c)
                try:
                    c.close()
                except OSError:
                    pass

    def _accept_loop(self) -> None:
        while not self._stop and self._srv is not None:
            try:
                conn, _ = self._srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            conn.settimeout(0.5)
            with self._clients_lock:
                self._clients.append(conn)
            threading.Thread(
                target=self._client_loop, args=(conn,), name="hapsim-webview-client", daemon=True
            ).start()

    def _client_loop(self, conn: socket.socket) -> None:
        buf = bytearray()
        try:
            while not self._stop:
                try:
                    chunk = conn.recv(65536)
                except socket.timeout:
                    continue
                except OSError:
                    break
                if not chunk:
                    break
                buf.extend(chunk)
                while b"\n" in buf:
                    idx = buf.index(b"\n")
                    line = bytes(buf[:idx]).strip()
                    del buf[: idx + 1]
                    if not line:
                        continue
                    try:
                        msg = json.loads(line.decode("utf-8", errors="replace"))
                        if isinstance(msg, dict):
                            self.dispatch_command(msg)
                    except Exception as e:
                        self._log(f"malformed command ignored: {e}")
        finally:
            with self._clients_lock:
                if conn in self._clients:
                    self._clients.remove(conn)
            try:
                conn.close()
            except OSError:
                pass

    def dispatch_command(self, msg: Dict[str, Any]) -> Dict[str, Any]:
        """Execute one NDJSON command dict against the native DisplayBackend WKWebView."""
        op = str(msg.get("op") or msg.get("cmd") or "").strip()
        web_id = int(msg.get("webId") or msg.get("id") or 1)
        rc = -1

        if op == "create":
            x = float(msg.get("x", 0.0))
            y = float(msg.get("y", 0.0))
            w = float(msg.get("w", self.display.width or 1080))
            h = float(msg.get("h", self.display.height or 2340))
            ua = str(msg.get("ua") or msg.get("userAgent") or "")
            self._log(f"create webId={web_id} rect=({x:.0f},{y:.0f},{w:.0f},{h:.0f})")
            rc = self.display.webview_create(web_id, x, y, w, h, ua)
            if "visible" in msg and not msg.get("visible", True):
                self.display.webview_set_visible(web_id, False)
            if msg.get("url"):
                headers = msg.get("headers")
                hdr_json = json.dumps(headers, ensure_ascii=False) if isinstance(headers, dict) else ""
                self.display.webview_load_url(web_id, str(msg["url"]), hdr_json)
        elif op == "setFrame":
            x = float(msg.get("x", 0.0))
            y = float(msg.get("y", 0.0))
            w = float(msg.get("w", 0.0))
            h = float(msg.get("h", 0.0))
            ow = float(msg.get("origW", 0.0))
            oh = float(msg.get("origH", 0.0))
            prev = getattr(self, "_last_frames", None)
            if prev is None:
                prev = {}
                self._last_frames = prev
            cur_t = (round(x), round(y), round(w), round(h), round(ow), round(oh))
            if prev.get(web_id) != cur_t:
                prev[web_id] = cur_t
                self._log(f"setFrame webId={web_id} rect=({cur_t[0]},{cur_t[1]},{cur_t[2]},{cur_t[3]}) orig={cur_t[4]}x{cur_t[5]}")
            rc = self.display.webview_set_frame(web_id, x, y, w, h, ow, oh)
            if "visible" in msg:
                self.display.webview_set_visible(web_id, bool(msg["visible"]))
        elif op == "setVisible":
            vis = bool(msg.get("visible", True))
            self._log(f"setVisible webId={web_id} visible={vis}")
            rc = self.display.webview_set_visible(web_id, vis)
        elif op == "setUserAgent":
            rc = self.display.webview_set_user_agent(web_id, str(msg.get("ua") or msg.get("userAgent") or ""))
        elif op == "loadUrl":
            url = str(msg.get("url") or "")
            headers = msg.get("headers")
            hdr_json = json.dumps(headers, ensure_ascii=False) if isinstance(headers, dict) else (str(headers) if headers else "")
            self._log(f"loadUrl webId={web_id} url={url[:160]}")
            rc = self.display.webview_load_url(web_id, url, hdr_json)
        elif op in ("loadData", "loadHtml"):
            data = str(msg.get("data") if "data" in msg else msg.get("html") or "")
            mime = str(msg.get("mimeType") or "text/html")
            enc = str(msg.get("encoding") or "utf-8")
            base_url = str(msg.get("baseUrl") or "about:blank")
            self._log(f"loadData webId={web_id} bytes={len(data)} base={base_url[:80]}")
            rc = self.display.webview_load_data(web_id, data, mime, enc, base_url)
        elif op == "evalJs":
            script = str(msg.get("script") if "script" in msg else msg.get("js") or "")
            req_id = int(msg.get("reqId") or 0)
            rc = self.display.webview_eval_js(web_id, script, req_id)
        elif op == "setCookie":
            url = str(msg.get("url") or "")
            cookie = str(msg.get("cookie") or "")
            rc = self.display.webview_set_cookie(url, cookie)
        elif op in ("registerProxy", "registerJsProxy"):
            name = str(msg.get("name") or msg.get("object") or "")
            methods = msg.get("methods") or []
            meth_json = json.dumps(methods, ensure_ascii=False) if not isinstance(methods, str) else methods
            self._log(f"registerProxy webId={web_id} name={name} methods={methods}")
            rc = self.display.webview_register_proxy(web_id, name, meth_json)
        elif op in ("jsBridgeResult", "jsProxyResult", "replyJsBridge"):
            call_id = int(msg.get("callId") or 0)
            res = msg.get("result")
            res_json = res if isinstance(res, str) else json.dumps(res, ensure_ascii=False)
            rc = self.display.webview_reply_js_bridge(web_id, call_id, res_json)
        elif op in ("navigate", "nav"):
            action = str(msg.get("action") or "reload")
            self._log(f"navigate webId={web_id} action={action}")
            rc = self.display.webview_navigate(web_id, action)
        elif op == "destroy":
            self._log(f"destroy webId={web_id}")
            rc = self.display.webview_destroy(web_id)
        else:
            return {"ok": False, "error": f"unknown webview op: {op!r}"}

        return {"ok": rc == 0, "op": op, "webId": web_id, "rc": rc}

    def stop(self) -> None:
        self._stop = True
        try:
            self.display.webview_set_callback(None)
        except Exception:
            pass
        with self._clients_lock:
            for c in list(self._clients):
                try:
                    c.close()
                except OSError:
                    pass
            self._clients.clear()
        if self._srv is not None:
            try:
                self._srv.close()
            except OSError:
                pass
            self._srv = None
        if self.sock_path.exists():
            try:
                self.sock_path.unlink()
            except OSError:
                pass
