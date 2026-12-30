#!/usr/bin/env python3
"""Control channel server aligned with apksim (`--control PORT|auto`, `--control-unix PATH`).

Protocol:
  - Line-oriented text commands over TCP loopback (127.0.0.1) and/or Unix domain socket.
  - Rejects HTTP request lines (GET/POST/PUT/HEAD/OPTIONS) to prevent browser CSRF attacks.
  - Optional write leases (`claim`, `claim use ID`, `claim release`, `claim --force`).
  - Commands: ping, info, shot, tree, nodes, viewtree, tap, tap-text, swipe, drag, wheel,
    text, type, key, back, home, logs, events, launch, appearance, rotate, device, resize,
    settle, stats, window, record, claim, quit.
"""

from __future__ import annotations

import json
import os
import secrets
import shlex
import socket
import threading
import time
from pathlib import Path
from typing import Any, Callable, Dict, Optional, Tuple


HTTP_METHODS = ("GET ", "POST ", "PUT ", "DELETE ", "HEAD ", "OPTIONS ", "PATCH ", "CONNECT ")
READ_ONLY_CMDS = {"ping", "info", "shot", "tree", "nodes", "viewtree", "logs", "events", "stats", "settle"}


class ControlServer:
    """Multi-client threaded control server (TCP + optional Unix socket)."""

    def __init__(
        self,
        dispatcher: Callable[[str, str], str],
        tcp_port: Optional[int] = None,
        bind_addr: str = "127.0.0.1",
        unix_path: Optional[str] = None,
    ):
        self._dispatcher = dispatcher
        self.bind_addr = bind_addr
        self.requested_port = tcp_port
        self.port: Optional[int] = None
        self.unix_path = unix_path
        self._tcp_sock: Optional[socket.socket] = None
        self._unix_sock: Optional[socket.socket] = None
        self._stop = threading.Event()
        self._threads: list[threading.Thread] = []

        # Write lease state (aligned with apksim)
        self._lease_lock = threading.Lock()
        self._lease_id: Optional[str] = None
        self._lease_last_used: float = 0.0
        self._lease_ttl_sec: float = 600.0

    def start(self) -> Tuple[Optional[int], Optional[str]]:
        if self.requested_port is not None:
            s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            s.bind((self.bind_addr, self.requested_port))
            s.listen(16)
            s.settimeout(0.5)
            self._tcp_sock = s
            self.port = s.getsockname()[1]
            t = threading.Thread(target=self._accept_loop, args=(s,), name="hapsim-ctl-tcp", daemon=True)
            t.start()
            self._threads.append(t)

        if self.unix_path:
            up = Path(self.unix_path).expanduser().resolve()
            up.parent.mkdir(parents=True, exist_ok=True)
            if up.exists():
                up.unlink()
            us = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            us.bind(str(up))
            us.listen(16)
            us.settimeout(0.5)
            self._unix_sock = us
            self.unix_path = str(up)
            t = threading.Thread(target=self._accept_loop, args=(us,), name="hapsim-ctl-unix", daemon=True)
            t.start()
            self._threads.append(t)

        return (self.port, self.unix_path)

    def _accept_loop(self, srv: socket.socket) -> None:
        while not self._stop.is_set():
            try:
                conn, _ = srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            t = threading.Thread(target=self._handle_client, args=(conn,), daemon=True)
            t.start()

    def _check_lease(self, verb: str, conn_lease: Optional[str]) -> Optional[str]:
        if verb in READ_ONLY_CMDS or verb == "claim":
            return None
        with self._lease_lock:
            if self._lease_id is None:
                return None
            if (time.monotonic() - self._lease_last_used) > self._lease_ttl_sec:
                self._lease_id = None
                return None
            if conn_lease == self._lease_id:
                self._lease_last_used = time.monotonic()
                return None
            return "error: write lease held by another client"

    def _handle_claim(self, arg: str, conn_state: Dict[str, Optional[str]]) -> str:
        parts = arg.split()
        with self._lease_lock:
            now = time.monotonic()
            if self._lease_id and (now - self._lease_last_used) > self._lease_ttl_sec:
                self._lease_id = None

            if not parts:
                if self._lease_id and conn_state["lease"] != self._lease_id:
                    return "error: write lease held by another client"
                lid = self._lease_id or secrets.token_hex(8)
                self._lease_id = lid
                self._lease_last_used = now
                conn_state["lease"] = lid
                return f"ok {lid}"

            sub = parts[0]
            if sub == "status":
                return f"leased {self._lease_id}" if self._lease_id else "free"
            if sub == "--force":
                lid = secrets.token_hex(8)
                self._lease_id = lid
                self._lease_last_used = now
                conn_state["lease"] = lid
                return f"ok {lid}"
            if sub == "use" and len(parts) == 2:
                if self._lease_id and parts[1] == self._lease_id:
                    conn_state["lease"] = parts[1]
                    self._lease_last_used = now
                    return "ok"
                return "error: invalid write lease"
            if sub == "release":
                if not self._lease_id or conn_state["lease"] == self._lease_id:
                    self._lease_id = None
                    conn_state["lease"] = None
                    return "ok"
                return "error: write lease held by another client"
            return "error: usage: claim [--force|status|use ID|release]"

    def _handle_client(self, conn: socket.socket) -> None:
        conn_state: Dict[str, Optional[str]] = {"lease": None}
        try:
            conn.settimeout(30.0)
            fh = conn.makefile("rwb", buffering=0)
            while not self._stop.is_set():
                try:
                    raw = fh.readline()
                except socket.timeout:
                    continue
                if not raw:
                    break
                line = raw.decode("utf-8", errors="replace").strip()
                if not line:
                    continue
                if line.startswith(HTTP_METHODS):
                    fh.write(b"error: HTTP requests are refused on the control port\n")
                    break
                parts = line.split(None, 1)
                verb = parts[0].lower()
                arg = parts[1] if len(parts) > 1 else ""

                if verb == "claim":
                    reply = self._handle_claim(arg, conn_state)
                else:
                    deny = self._check_lease(verb, conn_state["lease"])
                    if deny:
                        reply = deny
                    else:
                        try:
                            reply = self._dispatcher(verb, arg)
                        except Exception as e:
                            reply = f"error: {e}"
                # Control channel is strictly single-line per reply
                safe_reply = reply.replace("\r", " ").replace("\n", "; ")
                fh.write((safe_reply + "\n").encode("utf-8"))
                if verb == "quit" and not reply.startswith("error:"):
                    break
        except OSError:
            pass
        finally:
            try:
                conn.close()
            except OSError:
                pass

    def stop(self) -> None:
        self._stop.set()
        for s in (self._tcp_sock, self._unix_sock):
            if s is not None:
                try:
                    s.close()
                except OSError:
                    pass
        if self.unix_path:
            try:
                os.unlink(self.unix_path)
            except OSError:
                pass
