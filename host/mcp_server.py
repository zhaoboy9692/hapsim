#!/usr/bin/env python3
"""hapsim MCP Server (stdio newline-delimited JSON-RPC 2.0, stdlib only).

Aligned with apksim's scripts/mcp.py:
  - Supports protocol revisions 2026-07-28 (`server/discover`) and handshake revisions
    2025-11-25 / 2025-06-18 (`initialize`, `notifications/initialized`, `ping`).
  - Launches and drives hapsim instances through their `--control` TCP channel.
  - Enforces `--apps` path allowlist, `--out` write boundary, and `--max` instance cap.
"""

from __future__ import annotations

import argparse
import atexit
import base64
import json
import os
import re
import signal
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any, Dict, List, Optional

from .ctl import send_commands
from .sandbox import default_root, default_state_dir


MODERN_PROTO = "2026-07-28"
LEGACY_PROTOS = ["2025-11-25", "2025-06-18"]
SERVER_INFO = {"name": "hapsim", "title": "hapsim", "version": "0.1.0"}


def _log(*args: Any) -> None:
    print("[hapsim-mcp]", *args, file=sys.stderr, flush=True)


TOOLS_SCHEMA: List[Dict[str, Any]] = [
    {
        "name": "launch",
        "description": "Launch a HarmonyOS .hap/.hsp/.app or folder of HAP/HSPs in hapsim.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "hap": {"type": "string", "description": "Path to .hap, .hsp, .app, or directory (must be under --apps)."},
                "device": {"type": "string", "description": "Device preset: phone|mate70|pura70|foldable|tablet|WxH"},
                "engine": {"type": "string", "enum": ["auto", "previewer", "builtin"], "description": "Runtime engine"},
                "appearance": {"type": "string", "enum": ["light", "dark"]},
                "window": {"type": "boolean", "description": "Open native Mac window (requires --window on server)."},
                "fresh": {"type": "boolean", "default": True},
            },
            "required": ["hap"],
        },
    },
    {
        "name": "instances",
        "description": "List running hapsim instances managed by this MCP session.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "quit",
        "description": "Stop a running hapsim instance.",
        "inputSchema": {
            "type": "object",
            "properties": {"instance": {"type": "string"}},
        },
    },
    {
        "name": "tap",
        "description": "Tap coordinates (x, y) or visible element matching text.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "instance": {"type": "string"},
                "x": {"type": "number"},
                "y": {"type": "number"},
                "text": {"type": "string"},
            },
        },
    },
    {
        "name": "type",
        "description": "Type text into the focused input field.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "instance": {"type": "string"},
                "text": {"type": "string"},
            },
            "required": ["text"],
        },
    },
    {
        "name": "key",
        "description": "Send a hardware/system key event (ENTER, DEL, BACK, TAB, DPAD_*).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "instance": {"type": "string"},
                "name": {"type": "string"},
                "count": {"type": "integer", "default": 1},
            },
            "required": ["name"],
        },
    },
    {
        "name": "swipe",
        "description": "Swipe from (x1, y1) to (x2, y2).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "instance": {"type": "string"},
                "x1": {"type": "number"},
                "y1": {"type": "number"},
                "x2": {"type": "number"},
                "y2": {"type": "number"},
                "ms": {"type": "integer", "default": 240},
            },
            "required": ["x1", "y1", "x2", "y2"],
        },
    },
    {
        "name": "back",
        "description": "Press Back in the running instance.",
        "inputSchema": {
            "type": "object",
            "properties": {"instance": {"type": "string"}},
        },
    },
    {
        "name": "nodes",
        "description": "Return interactive UI nodes on screen.",
        "inputSchema": {
            "type": "object",
            "properties": {"instance": {"type": "string"}},
        },
    },
    {
        "name": "inspect",
        "description": "Return full indented or JSON UI tree and app info.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "instance": {"type": "string"},
                "format": {"type": "string", "enum": ["tree", "json"], "default": "tree"},
            },
        },
    },
    {
        "name": "screenshot",
        "description": "Capture the current screen as a PNG image (and optionally save under --out).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "instance": {"type": "string"},
                "save": {"type": "string", "description": "Optional filename under --out (e.g. home.png)."},
            },
        },
    },
    {
        "name": "logs",
        "description": "Read recent runtime logs from the instance.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "instance": {"type": "string"},
                "lines": {"type": "integer", "default": 50},
            },
        },
    },
    {
        "name": "device",
        "description": "Change device setting (appearance, rotate, device).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "instance": {"type": "string"},
                "setting": {"type": "string", "enum": ["appearance", "rotate", "device", "home"]},
                "value": {"type": "string"},
            },
            "required": ["setting"],
        },
    },
]


class _ManagedInstance:
    def __init__(self, inst_id: str, proc: subprocess.Popen, port: int, hap: str):
        self.id = inst_id
        self.proc = proc
        self.port = port
        self.hap = hap


class HapsimMcpServer:
    def __init__(self, apps_dirs: List[Path], out_dir: Path, max_instances: int = 2, allow_window: bool = False):
        self.apps_dirs = [p.expanduser().resolve() for p in apps_dirs]
        self.out_dir = out_dir.expanduser().resolve()
        self.out_dir.mkdir(parents=True, exist_ok=True)
        self.max_instances = max(1, max_instances)
        self.allow_window = allow_window
        self.root = default_root()
        self.instances: Dict[str, _ManagedInstance] = {}
        self._seq = 0
        atexit.register(self.cleanup_all)

    def cleanup_all(self) -> None:
        insts = list(self.instances.values())
        self.instances.clear()
        for inst in insts:
            if inst.proc.poll() is None:
                try:
                    send_commands(["quit"], port=inst.port, timeout=1.0)
                except Exception:
                    pass
        for inst in insts:
            if inst.proc.poll() is None:
                try:
                    inst.proc.wait(timeout=1.5)
                except subprocess.TimeoutExpired:
                    inst.proc.terminate()
                    try:
                        inst.proc.wait(timeout=1.5)
                    except subprocess.TimeoutExpired:
                        inst.proc.kill()
                        try:
                            inst.proc.wait(timeout=1.0)
                        except subprocess.TimeoutExpired:
                            pass

    def _validate_hap_path(self, raw: str) -> Path:
        p = Path(raw).expanduser().resolve()
        if not p.exists():
            raise ValueError(f"HAP target not found: {raw}")
        if self.apps_dirs:
            ok = any(p == d or str(p).startswith(str(d) + os.sep) for d in self.apps_dirs)
            if not ok:
                raise ValueError(f"Path outside --apps allowlist: {p}")
        return p

    def _pick_instance(self, inst_id: Optional[str]) -> _ManagedInstance:
        # Prune dead instances
        for k in list(self.instances.keys()):
            if self.instances[k].proc.poll() is not None:
                del self.instances[k]
        if inst_id:
            if inst_id not in self.instances:
                raise ValueError(f"Unknown instance: {inst_id}")
            return self.instances[inst_id]
        if len(self.instances) == 1:
            return next(iter(self.instances.values()))
        if not self.instances:
            raise ValueError("No running instance; call `launch` first")
        raise ValueError(f"Multiple instances running ({', '.join(self.instances)}); specify `instance`")

    @staticmethod
    def _pick_free_port() -> int:
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
            s.bind(("127.0.0.1", 0))
            return s.getsockname()[1]

    def _ctl(self, inst: _ManagedInstance, cmd: str) -> str:
        res = send_commands([cmd], port=inst.port, timeout=20.0)
        return res[0][1] if res else ""

    def call_tool(self, name: str, args: Dict[str, Any]) -> Dict[str, Any]:
        try:
            if name == "instances":
                rows = []
                for k, inst in list(self.instances.items()):
                    alive = inst.proc.poll() is None
                    rows.append(f"{k}: port={inst.port} alive={alive} hap={os.path.basename(inst.hap)}")
                txt = "\n".join(rows) if rows else "no running instances"
                return {"content": [{"type": "text", "text": txt}]}

            if name == "launch":
                if len(self.instances) >= self.max_instances:
                    raise ValueError(f"Instance limit reached (--max {self.max_instances}); quit one first")
                hap = self._validate_hap_path(str(args["hap"]))
                port = self._pick_free_port()
                self._seq += 1
                inst_id = f"h{self._seq}"
                cmd = [
                    sys.executable, "-m", "host.runner",
                    "--quiet",
                    "--control", str(port),
                    "--slot", f"mcp-{inst_id}",
                ]
                if not (args.get("window") and self.allow_window):
                    cmd.append("--headless")
                if args.get("fresh", True):
                    cmd.append("--fresh")
                if args.get("device"):
                    cmd += ["--device", str(args["device"])]
                if args.get("engine") in ("auto", "previewer", "builtin"):
                    cmd += ["--engine", str(args["engine"])]
                if args.get("appearance") in ("light", "dark"):
                    cmd += ["--appearance", str(args["appearance"])]
                cmd.append(str(hap))

                proc = subprocess.Popen(
                    cmd,
                    cwd=str(self.root),
                    stdin=subprocess.DEVNULL,
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.PIPE,
                )
                # Wait for control port ready (cover commercial HAP cold loading 60+ ELFs)
                deadline = time.monotonic() + 45.0
                ready = False
                while time.monotonic() < deadline:
                    if proc.poll() is not None:
                        err = proc.stderr.read().decode("utf-8", "replace") if proc.stderr else ""
                        raise RuntimeError(f"hapsim exited early ({proc.returncode}): {err[-400:]}")
                    try:
                        if send_commands(["ping"], port=port, timeout=1.0)[0][1] == "pong":
                            ready = True
                            break
                    except Exception:
                        time.sleep(0.1)
                if not ready:
                    proc.terminate()
                    try:
                        proc.wait(timeout=2.0)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        try:
                            proc.wait(timeout=1.0)
                        except subprocess.TimeoutExpired:
                            pass
                    raise RuntimeError("Timed out waiting for hapsim control port")

                inst = _ManagedInstance(inst_id, proc, port, str(hap))
                self.instances[inst_id] = inst
                info = self._ctl(inst, "info")
                nodes = self._ctl(inst, "nodes")
                return {"content": [{"type": "text", "text": f"launched {inst_id}\ninfo: {info}\nnodes: {nodes}"}]}

            if name == "quit":
                inst = self._pick_instance(args.get("instance"))
                rep = self._ctl(inst, "quit")
                inst.proc.wait(timeout=5.0)
                self.instances.pop(inst.id, None)
                return {"content": [{"type": "text", "text": f"quit {inst.id}: {rep}"}]}

            inst = self._pick_instance(args.get("instance"))

            if name == "tap":
                if "text" in args and args["text"]:
                    rep = self._ctl(inst, f"tap-text {args['text']}")
                elif "x" in args and "y" in args:
                    rep = self._ctl(inst, f"tap {args['x']} {args['y']}")
                else:
                    raise ValueError("Provide `text` or both `x` and `y`")
                nodes = self._ctl(inst, "nodes")
                return {"content": [{"type": "text", "text": f"{rep}\n{nodes}"}]}

            if name == "type":
                rep = self._ctl(inst, f"text {args['text']}")
                return {"content": [{"type": "text", "text": rep}]}

            if name == "key":
                cnt = int(args.get("count", 1))
                rep = self._ctl(inst, f"key {args['name']} {cnt}")
                return {"content": [{"type": "text", "text": rep}]}

            if name == "swipe":
                rep = self._ctl(inst, f"swipe {args['x1']} {args['y1']} {args['x2']} {args['y2']} {int(args.get('ms', 240))}")
                return {"content": [{"type": "text", "text": rep}]}

            if name == "back":
                rep = self._ctl(inst, "back")
                return {"content": [{"type": "text", "text": rep}]}

            if name == "nodes":
                rep = self._ctl(inst, "nodes")
                return {"content": [{"type": "text", "text": rep}]}

            if name == "inspect":
                fmt = args.get("format", "tree")
                rep = self._ctl(inst, "tree json" if fmt == "json" else "tree")
                return {"content": [{"type": "text", "text": rep}]}

            if name == "logs":
                rep = self._ctl(inst, f"logs {int(args.get('lines', 50))}")
                return {"content": [{"type": "text", "text": rep}]}

            if name == "device":
                setting = str(args["setting"])
                val = str(args.get("value", "")).strip()
                cmd = f"{setting} {val}".strip()
                rep = self._ctl(inst, cmd)
                return {"content": [{"type": "text", "text": rep}]}

            if name == "screenshot":
                save = args.get("save")
                if save:
                    if not re.match(r"^[A-Za-z0-9._-]+$", str(save)):
                        raise ValueError("Invalid filename for `save`")
                    out_p = self.out_dir / str(save)
                else:
                    fd, tmp_name = tempfile.mkstemp(prefix="hapsim-mcp-", suffix=".png", dir=str(self.out_dir))
                    os.close(fd)
                    out_p = Path(tmp_name)
                rep = self._ctl(inst, f"shot {out_p}")
                if rep.startswith("error:"):
                    raise RuntimeError(rep)
                raw = out_p.read_bytes()
                if not save:
                    out_p.unlink(missing_ok=True)
                return {
                    "content": [
                        {"type": "text", "text": rep},
                        {"type": "image", "data": base64.b64encode(raw).decode("ascii"), "mimeType": "image/png"},
                    ]
                }

            raise ValueError(f"Unknown tool: {name}")
        except Exception as e:
            return {"content": [{"type": "text", "text": f"error: {e}"}], "isError": True}

    def handle_rpc(self, msg: Dict[str, Any]) -> Optional[Dict[str, Any]]:
        req_id = msg.get("id")
        method = msg.get("method", "")
        params = msg.get("params") or {}

        # Notifications have no id
        if req_id is None:
            return None

        if method == "initialize":
            req_ver = params.get("protocolVersion", LEGACY_PROTOS[0])
            ver = req_ver if req_ver in LEGACY_PROTOS else LEGACY_PROTOS[0]
            return {
                "jsonrpc": "2.0",
                "id": req_id,
                "result": {
                    "protocolVersion": ver,
                    "capabilities": {"tools": {}},
                    "serverInfo": SERVER_INFO,
                },
            }

        if method == "server/discover":
            return {
                "jsonrpc": "2.0",
                "id": req_id,
                "result": {
                    "protocolVersion": MODERN_PROTO,
                    "serverInfo": SERVER_INFO,
                    "capabilities": {"tools": {}},
                },
            }

        if method == "ping":
            return {"jsonrpc": "2.0", "id": req_id, "result": {}}

        if method == "tools/list":
            return {"jsonrpc": "2.0", "id": req_id, "result": {"tools": TOOLS_SCHEMA}}

        if method == "tools/call":
            tname = params.get("name", "")
            targs = params.get("arguments") or {}
            return {"jsonrpc": "2.0", "id": req_id, "result": self.call_tool(tname, targs)}

        return {
            "jsonrpc": "2.0",
            "id": req_id,
            "error": {"code": -32601, "message": f"Method not found: {method}"},
        }

    def serve_stdio(self) -> int:
        for line in sys.stdin:
            line = line.strip()
            if not line:
                continue
            try:
                msg = json.loads(line)
            except json.JSONDecodeError as e:
                resp = {"jsonrpc": "2.0", "id": None, "error": {"code": -32700, "message": str(e)}}
                sys.stdout.write(json.dumps(resp) + "\n")
                sys.stdout.flush()
                continue
            resp = self.handle_rpc(msg)
            if resp is not None:
                sys.stdout.write(json.dumps(resp, ensure_ascii=False) + "\n")
                sys.stdout.flush()
        return 0


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(prog="hapsim mcp", description="hapsim MCP stdio server")
    ap.add_argument("--apps", action="append", default=[], help="Allowed directory containing HAP/HSP apps")
    ap.add_argument("--out", default=str(default_state_dir() / "mcp-out"), help="Output folder for screenshots")
    ap.add_argument("--max", type=int, default=2, dest="max_instances", help="Max concurrent instances")
    ap.add_argument("--window", action="store_true", help="Allow launching visible Mac windows")
    args = ap.parse_args(argv)

    srv = HapsimMcpServer(
        apps_dirs=[Path(d) for d in args.apps],
        out_dir=Path(args.out),
        max_instances=args.max_instances,
        allow_window=args.window,
    )

    def _on_sig(_s, _f):
        srv.cleanup_all()
        raise SystemExit(0)

    for sig_name in ("SIGINT", "SIGTERM"):
        sig = getattr(signal, sig_name, None)
        if sig is not None:
            try:
                signal.signal(sig, _on_sig)
            except (ValueError, OSError):
                pass

    try:
        return srv.serve_stdio()
    finally:
        srv.cleanup_all()


if __name__ == "__main__":
    raise SystemExit(main())
