#!/usr/bin/env python3
"""Drive running hapsim instances and manage sandbox data slots (aligned with apksim ctl.py).

Usage:
  hapsim ctl list                         List running instances with control ports
  hapsim ctl PORT CMD [ARG...]            Send command(s) directly to TCP PORT
  hapsim ctl --unix PATH CMD [ARG...]     Send command(s) to Unix domain socket PATH
  hapsim ctl @SEL CMD [ARG...]            Target running instance matching PID/port/bundle
  hapsim ctl CMD [ARG...]                 Target the sole running instance
  hapsim ctl [@SEL|PORT] CMD ';' CMD ...  Run multiple commands ('wait MS' sleeps)
  hapsim ctl apps                         List bundles with persistent sandbox data
  hapsim ctl container BUNDLE             Print data slot directories for BUNDLE
  hapsim ctl erase BUNDLE                 Erase a bundle's sandbox data (refused while locked)
"""

from __future__ import annotations

import fcntl
import glob
import os
import shutil
import socket
import sys
import time
from pathlib import Path
from typing import List, Optional, Tuple

from .sandbox import default_state_dir


def list_instances(state_dir: Optional[Path] = None) -> List[Tuple[int, int, str, str, str, str]]:
    """Return [(pid, port, bundle, device, owner, unix_sock), ...]."""
    state = state_dir or default_state_dir()
    found = []
    tmp_root = state / "tmp"
    if not tmp_root.is_dir():
        return []
    for entry in sorted(tmp_root.iterdir()):
        if not entry.is_dir() or not entry.name.isdigit():
            continue
        pid = int(entry.name)
        try:
            os.kill(pid, 0)
        except OSError:
            continue
        port_f = entry / "control.port"
        sock_f = entry / "control.sock"
        if not port_f.is_file() and not sock_f.is_file():
            continue
        port = int(port_f.read_text("utf-8").strip()) if port_f.is_file() else 0
        usock = sock_f.read_text("utf-8").strip() if sock_f.is_file() else ""
        info_f = entry / "launch.info"
        bundle, device, owner = "?", "phone", ""
        if info_f.is_file():
            kv = dict(line.split("=", 1) for line in info_f.read_text("utf-8").splitlines() if "=" in line)
            bundle = kv.get("bundle") or os.path.basename(kv.get("hap", "?"))
            device = kv.get("device", "phone")
            owner = kv.get("owner", "")
        found.append((pid, port, bundle, device, owner, usock))
    return sorted(found)


def _in_use(slot_dir: Path) -> bool:
    lock_file = slot_dir / ".lock"
    if not lock_file.exists():
        return False
    try:
        with open(lock_file, "a") as f:
            fcntl.lockf(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
            fcntl.lockf(f, fcntl.LOCK_UN)
        return False
    except OSError:
        return True


def _data_command(argv: List[str], state_dir: Path) -> int:
    data_root = state_dir / "data"
    cmd = argv[0]
    if cmd == "apps":
        if data_root.is_dir():
            for pkg in sorted(p.name for p in data_root.iterdir() if p.is_dir()):
                slots = sorted(s.name for s in (data_root / pkg).iterdir() if s.is_dir())
                print(f"{pkg:48} {', '.join(slots)}")
        return 0
    if len(argv) < 2:
        print(f"usage: hapsim ctl {cmd} BUNDLE", file=sys.stderr)
        return 2
    pkg_dir = data_root / argv[1]
    if not pkg_dir.is_dir():
        print(f"no data for {argv[1]}", file=sys.stderr)
        return 1
    slots = sorted(s for s in pkg_dir.iterdir() if s.is_dir())
    if cmd == "container":
        for s in slots:
            print(str(s))
        return 0
    busy = [str(s) for s in slots if _in_use(s)]
    if busy:
        print(f"in use by a running instance: {', '.join(busy)}; quit it first", file=sys.stderr)
        return 1
    shutil.rmtree(pkg_dir)
    print(f"erased {pkg_dir}")
    return 0


def send_commands(
    cmds: List[str],
    port: Optional[int] = None,
    unix_path: Optional[str] = None,
    host: str = "127.0.0.1",
    lease_id: Optional[str] = None,
    timeout: float = 30.0,
) -> List[Tuple[str, str]]:
    if unix_path:
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.settimeout(timeout)
        s.connect(unix_path)
    elif port is not None:
        s = socket.create_connection((host, port), timeout=5.0)
        s.settimeout(timeout)
    else:
        raise ValueError("Either port or unix_path must be specified")

    results: List[Tuple[str, str]] = []
    try:
        fh = s.makefile("rw", encoding="utf-8", newline="\n")
        if lease_id:
            fh.write(f"claim use {lease_id}\n")
            fh.flush()
            rep = fh.readline().strip()
            if rep != "ok":
                raise RuntimeError(rep or "control connection closed")
        for cmd in cmds:
            words = cmd.split()
            if words[:1] == ["wait"] and len(words) >= 2 and words[1].isdigit():
                time.sleep(int(words[1]) / 1000.0)
                continue
            fh.write(cmd + "\n")
            fh.flush()
            rep = fh.readline().strip()
            results.append((cmd, rep))
    finally:
        s.close()
    return results


def _redact_cmd(cmd: str) -> str:
    parts = cmd.strip().split(None, 1)
    if not parts:
        return cmd
    if parts[0].lower() in ("text", "type") and len(parts) > 1:
        return f"{parts[0]} ({len(parts[1])} chars)"
    return cmd


def main(argv: Optional[List[str]] = None) -> int:
    args = list(sys.argv[1:] if argv is None else argv)
    if not args or args[0] in ("-h", "--help"):
        print(__doc__.strip())
        return 0

    state = default_state_dir()
    if args[0] in ("apps", "container", "erase"):
        return _data_command(args, state)

    live = list_instances(state)
    if args[0] == "list":
        for pid, port, bundle, device, owner, usock in live:
            ep = f"port {port:<6}" if port else f"unix:{usock}"
            print(f"{pid:>7}  {ep}  {device:<9} {bundle}" + (f"  [{owner}]" if owner else ""))
        return 0

    port: Optional[int] = None
    unix_path: Optional[str] = None

    if args[0] == "--unix":
        if len(args) < 3:
            print("usage: hapsim ctl --unix PATH CMD [ARG...]", file=sys.stderr)
            return 2
        unix_path, args = args[1], args[2:]
    elif args[0].isdigit():
        port, args = int(args[0]), args[1:]
    else:
        sel = None
        if args[0].startswith("@"):
            sel, args = args[0][1:], args[1:]
        matched = [
            i for i in live
            if sel is None or sel in (str(i[0]), str(i[1])) or sel in i[2]
        ]
        if len(matched) != 1:
            print(f"{len(matched)} instances match; use `hapsim ctl list` and pass PORT or @PID", file=sys.stderr)
            return 2
        port = matched[0][1] or None
        unix_path = matched[0][5] if not port else None

    lease_id: Optional[str] = None
    if args[:1] == ["--lease"]:
        if len(args) < 3:
            print("usage: hapsim ctl [PORT|@SEL] --lease ID CMD", file=sys.stderr)
            return 2
        lease_id, args = args[1], args[2:]

    if not args:
        print("error: missing control command", file=sys.stderr)
        return 2

    cmds = [c.strip() for c in " ".join(args).split(";") if c.strip()]
    try:
        replies = send_commands(cmds, port=port, unix_path=unix_path, lease_id=lease_id)
    except Exception as e:
        print(f"error: {e}", file=sys.stderr)
        return 1

    rc = 0
    for cmd, rep in replies:
        print(rep if len(replies) == 1 else f"{_redact_cmd(cmd)} -> {rep}")
        if rep.startswith("error:"):
            rc = 1
    return rc


if __name__ == "__main__":
    raise SystemExit(main())
