#!/usr/bin/env python3
"""`hapsim serve` — Browser live preview & interactive touch/key bridge (cross-platform:
works on both Apple Silicon macOS and Linux ARM64 by reusing linux/web_bridge.py).

Usage:
  hapsim serve [--port 8080] [--bind 127.0.0.1] [--token TOKEN] [--allow-insecure-remote]
               [--device phone] [--engine auto|previewer|builtin] [--appearance light|dark]
               APP.hap | /dir/of/haps
"""

from __future__ import annotations

import argparse
import os
import signal
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import List, Optional

from .ctl import send_commands
from .sandbox import default_root


def _free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(prog="hapsim serve", description="Serve a live interactive browser preview of a HAP")
    ap.add_argument("target", help="Path to .hap, .hsp, .app, or directory of modules")
    ap.add_argument("--bind", default="127.0.0.1", help="HTTP bind address (default 127.0.0.1)")
    ap.add_argument("--port", type=int, default=8080, help="HTTP listen port (0 = ephemeral)")
    ap.add_argument("--token", default="", help="Optional auth token (required if binding non-loopback)")
    ap.add_argument("--allow-insecure-remote", action="store_true", help="Allow non-loopback bind without token")
    ap.add_argument("--device", default="phone", help="Device profile")
    ap.add_argument("--engine", default="auto", choices=["auto", "previewer", "builtin"], help="Runtime engine")
    ap.add_argument("--appearance", default="light", choices=["light", "dark"])
    ap.add_argument("--ability", help="Override entry Ability name")
    ap.add_argument("--fresh", action="store_true", help="Reset sandbox data slot")
    args = ap.parse_args(argv)

    root = default_root()
    bridge_script = root / "linux" / "web_bridge.py"
    if not bridge_script.is_file():
        print(f"error: missing {bridge_script}", file=sys.stderr)
        return 2

    ctl_port = _free_port()
    tmp_dir = Path(tempfile.mkdtemp(prefix="hapsim-serve-"))
    shm_path = tmp_dir / "frame.hfb1"

    host_cmd = [
        sys.executable, "-m", "host.runner",
        "--headless",
        "--control", str(ctl_port),
        "--shm-out", str(shm_path),
        "--device", args.device,
        "--engine", args.engine,
        "--appearance", args.appearance,
    ]
    if args.ability:
        host_cmd += ["--ability", args.ability]
    if args.fresh:
        host_cmd.append("--fresh")
    host_cmd.append(args.target)

    stop = False

    def _on_sig(_s, _f):
        nonlocal stop
        stop = True

    signal.signal(signal.SIGINT, _on_sig)
    signal.signal(signal.SIGTERM, _on_sig)

    host_proc = subprocess.Popen(host_cmd, cwd=str(root))
    web_proc: Optional[subprocess.Popen] = None

    try:
        # Wait for host control port (cover commercial HAP cold loading 60+ ELFs)
        deadline = time.monotonic() + 45.0
        ready = False
        while time.monotonic() < deadline and not stop:
            if host_proc.poll() is not None:
                print(f"[hapsim serve] host exited early with code {host_proc.returncode}", file=sys.stderr)
                return host_proc.returncode or 1
            try:
                if send_commands(["ping"], port=ctl_port, timeout=1.0)[0][1] == "pong":
                    ready = True
                    break
            except Exception:
                time.sleep(0.1)
        if stop:
            return 0
        if not ready:
            print("[hapsim serve] timed out waiting for host control port", file=sys.stderr)
            return 1

        web_cmd = [
            sys.executable, str(bridge_script),
            "--bind", args.bind,
            "--port", str(args.port),
            "--control-port", str(ctl_port),
            "--shm-file", str(shm_path),
        ]
        if args.token:
            web_cmd += ["--token", args.token]
        if args.allow_insecure_remote:
            web_cmd.append("--allow-insecure-remote")

        web_proc = subprocess.Popen(web_cmd, cwd=str(root))

        while not stop:
            if web_proc.poll() is not None or host_proc.poll() is not None:
                break
            time.sleep(0.2)
    finally:
        if web_proc is not None and web_proc.poll() is None:
            web_proc.terminate()
            try:
                web_proc.wait(timeout=2.0)
            except subprocess.TimeoutExpired:
                web_proc.kill()
                try:
                    web_proc.wait(timeout=1.0)
                except subprocess.TimeoutExpired:
                    pass
        if host_proc.poll() is None:
            try:
                send_commands(["quit"], port=ctl_port, timeout=1.0)
            except Exception:
                pass
            try:
                host_proc.wait(timeout=2.0)
            except subprocess.TimeoutExpired:
                host_proc.terminate()
                try:
                    host_proc.wait(timeout=2.0)
                except subprocess.TimeoutExpired:
                    host_proc.kill()
                    try:
                        host_proc.wait(timeout=1.0)
                    except subprocess.TimeoutExpired:
                        pass
        try:
            shm_path.unlink(missing_ok=True)
            tmp_dir.rmdir()
        except OSError:
            pass
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
