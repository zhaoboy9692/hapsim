#!/usr/bin/env python3
"""Virtual HarmonyOS Stage-model application sandbox and instance discovery store.

Maps HarmonyOS sandbox paths:
  /data/storage/el1/base       -> work/data/<bundle>/<slot>/el1/base
  /data/storage/el1/database   -> work/data/<bundle>/<slot>/el1/database
  /data/storage/el2/base       -> work/data/<bundle>/<slot>/el2/base
  /data/storage/el2/database   -> work/data/<bundle>/<slot>/el2/database
  /data/storage/el2/distributedfiles -> work/data/<bundle>/<slot>/el2/distributedfiles
  /data/storage/el1/bundle     -> work/unpacked/<bundle>

Instance discovery (aligned with apksim):
  work/tmp/<pid>/control.port
  work/tmp/<pid>/control.sock  (when unix socket enabled)
  work/tmp/<pid>/launch.info
"""

from __future__ import annotations

import fcntl
import os
import shutil
from pathlib import Path
from typing import Dict, Optional


def default_root() -> Path:
    return Path(__file__).resolve().parent.parent


def default_state_dir(root: Optional[Path] = None) -> Path:
    env = os.environ.get("HAPSIM_HOME")
    if env:
        return Path(env).expanduser().resolve()
    base = root or default_root()
    return base / "work"


class AppSandbox:
    """Manages persistent data slot locking, HarmonyOS EL1/EL2 directories,
    and per-instance runtime discovery files."""

    EL_SUBDIRS = [
        "el1/base/files",
        "el1/base/cache",
        "el1/base/temp",
        "el1/base/preferences",
        "el1/base/haps",
        "el1/database",
        "el2/base/files",
        "el2/base/cache",
        "el2/base/temp",
        "el2/base/preferences",
        "el2/base/database",
        "el2/base/haps",
        "el2/preferences",
        "el2/database",
        "el2/distributedfiles",
        "device/sdcard",
    ]

    def __init__(
        self,
        bundle_name: str,
        state_dir: Optional[Path] = None,
        slot: Optional[str] = None,
        fresh: bool = False,
        unpacked_dir: Optional[Path] = None,
    ):
        self.bundle_name = bundle_name or "unknown.bundle"
        self.state_dir = (state_dir or default_state_dir()).resolve()
        self.data_root = self.state_dir / "data" / self.bundle_name
        self.tmp_dir = self.state_dir / "tmp" / str(os.getpid())
        self.screenshots_dir = self.state_dir / "screenshots"
        self.unpacked_dir = unpacked_dir
        self._lock_fh = None
        self.slot = self._acquire_slot(slot, fresh=fresh)
        self.slot_dir = self.data_root / self.slot
        self._init_tree()

    def _acquire_slot(self, requested: Optional[str], fresh: bool) -> str:
        self.data_root.mkdir(parents=True, exist_ok=True)
        candidates = [requested] if requested else ["default"] + [f"instance-{i}" for i in range(1, 64)]
        for name in candidates:
            sdir = self.data_root / name
            sdir.mkdir(parents=True, exist_ok=True)
            lock_path = sdir / ".lock"
            fh = open(lock_path, "a+")
            try:
                fcntl.lockf(fh, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except OSError:
                fh.close()
                if requested:
                    raise RuntimeError(f"Data slot '{requested}' is already in use by another hapsim instance")
                continue
            if fresh:
                for child in list(sdir.iterdir()):
                    if child.name == ".lock":
                        continue
                    if child.is_dir() and not child.is_symlink():
                        shutil.rmtree(child)
                    else:
                        child.unlink(missing_ok=True)
            self._lock_fh = fh
            return name
        raise RuntimeError(f"Could not acquire a free data slot for {self.bundle_name}")

    def _init_tree(self) -> None:
        for rel in self.EL_SUBDIRS:
            (self.slot_dir / rel).mkdir(parents=True, exist_ok=True)
        self.tmp_dir.mkdir(parents=True, exist_ok=True)
        self.screenshots_dir.mkdir(parents=True, exist_ok=True)

        bundle_link = self.slot_dir / "el1" / "bundle"
        if self.unpacked_dir and self.unpacked_dir.exists():
            if bundle_link.is_symlink() or bundle_link.exists():
                if bundle_link.is_symlink():
                    bundle_link.unlink()
                elif bundle_link.is_dir():
                    shutil.rmtree(bundle_link)
            try:
                bundle_link.symlink_to(self.unpacked_dir)
            except OSError:
                pass

    def map_ohos_path(self, virtual_path: str) -> Path:
        """Translate a HarmonyOS sandbox path like /data/storage/el2/base/files/a.txt to host Path."""
        norm = os.path.normpath(virtual_path)
        prefixes = {
            "/data/storage/el1/bundle": self.unpacked_dir or (self.slot_dir / "el1" / "bundle"),
            "/data/storage/el1": self.slot_dir / "el1",
            "/data/storage/el2": self.slot_dir / "el2",
            f"/data/app/el1/bundle/public/{self.bundle_name}": self.unpacked_dir or (self.slot_dir / "el1" / "bundle"),
            f"/data/app/el2/100/base/{self.bundle_name}": self.slot_dir / "el2" / "base",
        }
        for pfx, host_base in prefixes.items():
            if norm == pfx:
                return host_base
            if norm.startswith(pfx + "/"):
                rel = norm[len(pfx) + 1 :]
                resolved = (host_base / rel).resolve()
                return resolved
        return (self.slot_dir / "el2" / "base" / "files" / norm.lstrip("/")).resolve()

    def publish_instance(
        self,
        control_port: Optional[int],
        control_unix: Optional[str],
        meta: Dict[str, str],
    ) -> None:
        self.tmp_dir.mkdir(parents=True, exist_ok=True)
        if control_port is not None:
            (self.tmp_dir / "control.port").write_text(f"{control_port}\n", "utf-8")
        if control_unix:
            (self.tmp_dir / "control.sock").write_text(f"{control_unix}\n", "utf-8")
        lines = [f"{k}={v}" for k, v in meta.items()]
        (self.tmp_dir / "launch.info").write_text("\n".join(lines) + "\n", "utf-8")

    def cleanup(self) -> None:
        try:
            if self.tmp_dir.exists():
                shutil.rmtree(self.tmp_dir, ignore_errors=True)
        finally:
            if self._lock_fh is not None:
                try:
                    fcntl.lockf(self._lock_fh, fcntl.LOCK_UN)
                    self._lock_fh.close()
                except OSError:
                    pass
                self._lock_fh = None
