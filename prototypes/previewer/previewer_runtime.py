#!/usr/bin/env python3
"""
PreviewerRuntime - 正式的 OpenHarmony 独立运行时 + libhapsim_bridge.dylib Python 驱动封装。

可直接被 `host/runtime_iface.py` 的 `PreviewerEngineAdapter` 包装接入 `./hapsim`，
也可独立运行真实 Stage .hap / 多 .hsp 包并完成：
  - 自动解包（支持单 .hap、多 .hap/.hsp 列表、目录或已解包目录）
  - 智能识别 Normalized OhmUrl vs 旧式 OhmUrl（避免误写 pkgContextInfo.json）
  - 自动注入 compileMode="esmodule"、生成多 HSP loader.json、合并 polyfills/mock-config.json
  - 自动收集全模块 libs/arm64-v8a（含 ohos/runtime 子目录）并经 libhapsim_bridge.dylib
    将未修改的真实 OHOS ARM64 ELF .so 透明接入进程内真 libace_napi.dylib
  - 自动修复无 $debugLine 商业 Release HAP 的 inspector 控件树
  - 纯 Python stdlib LocalSocket + CDP Debugger 放行 + WebSocket 40B 帧头解析
  - 零解码直出 JPEG 字节流（适配 native/window hapsim_win_present_jpeg）+ ImageIO 毫秒级 BGRA/PNG 解码
"""

from __future__ import annotations

import base64
import collections
import ctypes
import hashlib
import json
import os
import shutil
import socket
import struct
import subprocess
import tempfile
import threading
import time
import zipfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable, Deque, Dict, List, Optional, Sequence, Tuple, Union

REPO_ROOT = Path(__file__).resolve().parent.parent.parent


def resolve_runtime_dir() -> Path:
    env_dir = os.environ.get("HAPSIM_RUNTIME_DIR", "").strip()
    if env_dir:
        return Path(env_dir).expanduser().resolve()
    return REPO_ROOT / "work/runtime/darwin-arm64"


def resolve_tool_path(tool_name: str) -> Path:
    env_val = os.environ.get(f"HAPSIM_{tool_name.upper()}", "").strip()
    if env_val:
        return Path(env_val).expanduser().resolve()
    cand = REPO_ROOT / "work/tools" / tool_name
    if cand.is_file():
        return cand
    rt_cand = resolve_runtime_dir() / "tools" / tool_name
    if rt_cand.is_file():
        return rt_cand
    return cand


RUNTIME_BIN_DIR = resolve_runtime_dir()

DEFAULT_BRIDGE_DYLIB = REPO_ROOT / "native/bridge/build/libhapsim_bridge.dylib"
DEFAULT_IMG_DYLIB = REPO_ROOT / "native/bridge/build/libhapsim_img.dylib"
DEFAULT_PREVIEWER_ADHOC = REPO_ROOT / "native/bridge/build/Previewer_adhoc"
DEFAULT_ARK_JSRUNTIME = REPO_ROOT / "native/bridge/build/libark_jsruntime.dylib"
DEFAULT_ELF_DYLIB = REPO_ROOT / "native/elf/build/libhapsim_elf.dylib"
DEFAULT_POLYFILL_DIR = REPO_ROOT / "polyfills"


# ----------------------------------------------------------------------------
# 1. 超轻量 ImageIO JPEG -> BGRA / PNG 解码器（零子进程、零 SDK 依赖）
# ----------------------------------------------------------------------------

class _ImageDecoder:
    def __init__(self, img_dylib: Path = DEFAULT_IMG_DYLIB):
        self._lib: Optional[ctypes.CDLL] = None
        if img_dylib.is_file():
            try:
                lib = ctypes.CDLL(str(img_dylib))
                lib.hapsim_decode_image_to_bgra.argtypes = [
                    ctypes.c_char_p,
                    ctypes.c_size_t,
                    ctypes.c_void_p,
                    ctypes.c_size_t,
                    ctypes.POINTER(ctypes.c_int),
                    ctypes.POINTER(ctypes.c_int),
                    ctypes.POINTER(ctypes.c_size_t),
                ]
                lib.hapsim_decode_image_to_bgra.restype = ctypes.c_int
                lib.hapsim_save_jpeg_as_png.argtypes = [
                    ctypes.c_char_p,
                    ctypes.c_size_t,
                    ctypes.c_char_p,
                ]
                lib.hapsim_save_jpeg_as_png.restype = ctypes.c_int
                self._lib = lib
            except OSError:
                self._lib = None

    def decode_to_bgra(self, jpeg_bytes: bytes) -> Tuple[bytes, int, int]:
        if not self._lib:
            raise RuntimeError("libhapsim_img.dylib not available; run `make -C native/bridge`")
        w = ctypes.c_int(0)
        h = ctypes.c_int(0)
        needed = ctypes.c_size_t(0)
        rc = self._lib.hapsim_decode_image_to_bgra(
            jpeg_bytes, len(jpeg_bytes), None, 0, ctypes.byref(w), ctypes.byref(h), ctypes.byref(needed)
        )
        if rc not in (0, 1) or needed.value == 0:
            raise RuntimeError(f"hapsim_decode_image_to_bgra probe failed (rc={rc})")
        buf = ctypes.create_string_buffer(needed.value)
        rc = self._lib.hapsim_decode_image_to_bgra(
            jpeg_bytes, len(jpeg_bytes), buf, needed.value, ctypes.byref(w), ctypes.byref(h), ctypes.byref(needed)
        )
        if rc != 0:
            raise RuntimeError(f"hapsim_decode_image_to_bgra failed (rc={rc})")
        return buf.raw, w.value, h.value

    def save_as_png(self, jpeg_bytes: bytes, png_path: Union[str, Path]) -> None:
        png_path = Path(png_path)
        png_path.parent.mkdir(parents=True, exist_ok=True)
        if self._lib:
            rc = self._lib.hapsim_save_jpeg_as_png(
                jpeg_bytes, len(jpeg_bytes), str(png_path).encode("utf-8")
            )
            if rc == 0:
                return
        # Fallback: sips
        tmp_jpg = png_path.with_suffix(".tmp.jpg")
        tmp_jpg.write_bytes(jpeg_bytes)
        try:
            subprocess.check_call(
                ["sips", "-s", "format", "png", str(tmp_jpg), "--out", str(png_path)],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
        finally:
            tmp_jpg.unlink(missing_ok=True)


# ----------------------------------------------------------------------------
# 2. 纯 Python stdlib RFC6455 WebSocket 客户端
# ----------------------------------------------------------------------------

class _SimpleWSClient:
    def __init__(self, host: str, port: int, path: str = "/", subprotocol: Optional[str] = None, timeout: float = 5.0):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.sock.settimeout(timeout)
        key = base64.b64encode(os.urandom(16)).decode()
        lines = [
            f"GET {path} HTTP/1.1",
            f"Host: {host}:{port}",
            "Upgrade: websocket",
            "Connection: Upgrade",
            f"Sec-WebSocket-Key: {key}",
            "Sec-WebSocket-Version: 13",
        ]
        if subprotocol:
            lines.append(f"Sec-WebSocket-Protocol: {subprotocol}")
        self.sock.sendall(("\r\n".join(lines) + "\r\n\r\n").encode("ascii"))
        buf = b""
        while b"\r\n\r\n" not in buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise ConnectionError("WebSocket closed during handshake")
            buf += chunk
        hdr, rest = buf.split(b"\r\n\r\n", 1)
        if b"101" not in hdr.split(b"\r\n", 1)[0]:
            raise ConnectionError(f"WebSocket handshake failed: {hdr.decode(errors='replace')}")
        self._buf = bytearray(rest)

    def _recv_exact(self, n: int) -> bytes:
        while len(self._buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise EOFError("WebSocket EOF")
            self._buf.extend(chunk)
        out = bytes(self._buf[:n])
        del self._buf[:n]
        return out

    def send_text(self, text: str) -> None:
        data = text.encode("utf-8")
        mask = os.urandom(4)
        hdr = bytearray([0x81])
        n = len(data)
        if n < 126:
            hdr.append(0x80 | n)
        elif n < 65536:
            hdr.append(0x80 | 126)
            hdr.extend(struct.pack("!H", n))
        else:
            hdr.append(0x80 | 127)
            hdr.extend(struct.pack("!Q", n))
        hdr.extend(mask)
        masked = bytes(b ^ mask[i & 3] for i, b in enumerate(data))
        self.sock.sendall(bytes(hdr) + masked)

    def _send_pong(self, payload: bytes) -> None:
        mask = os.urandom(4)
        hdr = bytearray([0x8A, 0x80 | len(payload)]) + bytearray(mask)
        masked = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))
        self.sock.sendall(bytes(hdr) + masked)

    def recv_frame(self) -> Tuple[int, bytes]:
        chunks: List[bytes] = []
        first_op: Optional[int] = None
        while True:
            b1, b2 = self._recv_exact(2)
            fin = (b1 >> 7) & 1
            op = b1 & 0x0F
            masked = (b2 >> 7) & 1
            ln = b2 & 0x7F
            if ln == 126:
                ln = struct.unpack("!H", self._recv_exact(2))[0]
            elif ln == 127:
                ln = struct.unpack("!Q", self._recv_exact(8))[0]
            mask = self._recv_exact(4) if masked else b""
            payload = self._recv_exact(ln)
            if masked:
                payload = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))
            if op == 9:  # ping
                self._send_pong(payload)
                continue
            if op == 10:  # pong
                continue
            if op == 8:  # close
                return 8, payload
            if first_op is None:
                first_op = op
            chunks.append(payload)
            if fin:
                return first_op, b"".join(chunks)

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass


# ----------------------------------------------------------------------------
# 3. LocalSocket Server (Previewer IPC 控制通道)
# ----------------------------------------------------------------------------

class _LocalSocketServer:
    def __init__(self, sock_name: str):
        self.sock_name = sock_name
        self.sock_path = f"/tmp/{sock_name}_commandPipe"
        if os.path.exists(self.sock_path):
            try:
                os.unlink(self.sock_path)
            except OSError:
                pass
        self._srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self._srv.bind(self.sock_path)
        self._srv.listen(2)
        self._srv.settimeout(0.5)
        self._conn: Optional[socket.socket] = None
        self._connected = threading.Event()
        self._stop = threading.Event()
        self._send_lock = threading.Lock()
        self._msg_cv = threading.Condition()
        self.messages: List[Dict[str, Any]] = []
        self._thread = threading.Thread(target=self._run, daemon=True)
        self._thread.start()

    def _run(self) -> None:
        while not self._stop.is_set() and self._conn is None:
            try:
                conn, _ = self._srv.accept()
                conn.settimeout(0.5)
                self._conn = conn
                self._connected.set()
            except socket.timeout:
                continue
            except OSError:
                return
        buf = b""
        while not self._stop.is_set() and self._conn is not None:
            try:
                chunk = self._conn.recv(65536)
                if not chunk:
                    break
                buf += chunk
                while b"\x00" in buf:
                    raw, buf = buf.split(b"\x00", 1)
                    if not raw:
                        continue
                    try:
                        msg = json.loads(raw.decode("utf-8", errors="replace"))
                    except json.JSONDecodeError:
                        msg = {"_raw": raw.decode("utf-8", errors="replace")}
                    with self._msg_cv:
                        self.messages.append(msg)
                        self._msg_cv.notify_all()
            except socket.timeout:
                continue
            except OSError:
                break

    def wait_connected(self, timeout: float = 15.0) -> bool:
        return self._connected.wait(timeout=timeout)

    def send(self, command: str, cmd_type: str = "action", args: Optional[Dict[str, Any]] = None) -> None:
        if not self._conn:
            raise RuntimeError("LocalSocket not connected")
        payload: Dict[str, Any] = {
            "version": "1.0.1",
            "command": command,
            "type": cmd_type,
        }
        if args is not None:
            payload["args"] = args
        data = json.dumps(payload, separators=(",", ":")).encode("utf-8") + b"\x00"
        with self._send_lock:
            self._conn.sendall(data)

    def send_and_wait_reply(
        self,
        command: str,
        cmd_type: str = "action",
        args: Optional[Dict[str, Any]] = None,
        timeout: float = 5.0,
    ) -> Optional[Dict[str, Any]]:
        with self._msg_cv:
            start_idx = len(self.messages)
        self.send(command, cmd_type=cmd_type, args=args)
        deadline = time.time() + timeout
        with self._msg_cv:
            while time.time() < deadline:
                for m in self.messages[start_idx:]:
                    if m.get("command") == command:
                        return m
                rem = deadline - time.time()
                if rem <= 0:
                    break
                self._msg_cv.wait(timeout=min(0.2, rem))
        return None

    def close(self) -> None:
        self._stop.set()
        for s in (self._conn, self._srv):
            if s:
                try:
                    s.close()
                except OSError:
                    pass
        try:
            if os.path.exists(self.sock_path):
                os.unlink(self.sock_path)
        except OSError:
            pass


# ----------------------------------------------------------------------------
# 4. 解包与 Stage 工程布局准备（单 HAP / 多 HSP / 智能 OhmUrl 识别）
# ----------------------------------------------------------------------------

@dataclass
class PreparedModule:
    name: str
    module_type: str  # entry | shared | feature
    bundle_name: str
    version_name: str
    unpacked_dir: Path
    module_json: Dict[str, Any]
    main_ability: str = ""
    ability_src_entry: str = ""
    lib_dirs: List[Path] = field(default_factory=list)


@dataclass
class PreparedStageProject:
    root_dir: Path
    entry: PreparedModule
    modules: Dict[str, PreparedModule]
    loader_json: Path
    abp_rel_abc: str
    ability_name: str
    initial_page: str
    app_lib_dirs: List[Path]
    rawfile_dir: Optional[Path]
    uses_normalized_ohmurl: bool
    sandbox_dir: Path


def _pick_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def _detect_normalized_ohmurl(abc_path: Path, bundle_name: str) -> bool:
    if not abc_path.is_file():
        return False
    try:
        data = abc_path.read_bytes()
        if b"@normalized:" in data:
            return True
        if bundle_name and (bundle_name + "&").encode("utf-8") in data:
            return True
        return False
    except OSError:
        return False


def _ability_src_to_abp(src_entry: str) -> str:
    """将 module.json 中的 ability.srcEntry（如 './ets/entryability/EntryAbility.ets'）转为 -abp 的 .abc 相对路径。"""
    p = (src_entry or "./ets/entryability/EntryAbility.ets").strip()
    if p.startswith("./"):
        p = p[2:]
    elif p.startswith("/"):
        p = p[1:]
    for ext in (".ets", ".ts", ".js"):
        if p.endswith(ext):
            p = p[: -len(ext)] + ".abc"
            break
    if not p.endswith(".abc"):
        p += ".abc"
    return p


def _collect_lib_dirs(mod_dir: Path) -> List[Path]:
    dirs: List[Path] = []
    arm64 = mod_dir / "libs/arm64-v8a"
    if arm64.is_dir():
        dirs.append(arm64)
        for sub in ("ohos", "runtime", "cangjie"):
            cand = arm64 / sub
            if cand.is_dir():
                dirs.append(cand)
    return dirs


def _normalize_inputs(app_inputs: Union[str, Path, Sequence[Union[str, Path]]]) -> List[Path]:
    if isinstance(app_inputs, (str, Path)):
        raw_list = [Path(app_inputs)]
    else:
        raw_list = [Path(x) for x in app_inputs]

    resolved: List[Path] = []
    for p in raw_list:
        p = p.resolve()
        if p.is_file() and p.suffix.lower() in (".hap", ".hsp"):
            resolved.append(p)
        elif p.is_dir():
            if (p / "module.json").is_file():
                resolved.append(p)
            else:
                # 收集目录下的所有 .hap / .hsp
                pkgs = sorted(
                    x for x in p.iterdir()
                    if x.is_file() and x.suffix.lower() in (".hap", ".hsp")
                )
                if pkgs:
                    resolved.extend(pkgs)
                else:
                    raise FileNotFoundError(f"No module.json or .hap/.hsp found in directory: {p}")
        else:
            raise FileNotFoundError(f"Invalid app input path: {p}")
    if not resolved:
        raise ValueError("No app inputs provided")
    return resolved


def prepare_stage_project(
    app_inputs: Union[str, Path, Sequence[Union[str, Path]]],
    work_dir: Path,
    ability_override: Optional[str] = None,
    sandbox_dir: Optional[Path] = None,
    polyfill_dir: Optional[Path] = None,
) -> PreparedStageProject:
    """将单 .hap / 多 .hap+.hsp / 已解包目录整理为 OpenHarmony 独立运行时 `-d` 可直接运行的 Stage 目录。"""
    inputs = _normalize_inputs(app_inputs)
    work_dir = work_dir.resolve()
    work_dir.mkdir(parents=True, exist_ok=True)
    mods_root = work_dir / "modules"
    mods_root.mkdir(parents=True, exist_ok=True)

    prepared: Dict[str, PreparedModule] = {}
    source_pkgs: Dict[str, Path] = {}

    for idx, inp in enumerate(inputs):
        if inp.is_dir() and (inp / "module.json").is_file():
            mj = json.loads((inp / "module.json").read_text(encoding="utf-8"))
            mname = mj.get("module", {}).get("name") or f"mod{idx}"
            target_dir = mods_root / mname
            if target_dir.exists():
                shutil.rmtree(target_dir)
            shutil.copytree(inp, target_dir)
        else:
            # 解包 .hap / .hsp
            with zipfile.ZipFile(inp, "r") as zf:
                mj = json.loads(zf.read("module.json").decode("utf-8"))
                mname = mj.get("module", {}).get("name") or inp.stem
                target_dir = mods_root / mname
                if target_dir.exists():
                    shutil.rmtree(target_dir)
                target_dir.mkdir(parents=True, exist_ok=True)
                zf.extractall(target_dir)
            source_pkgs[mname] = inp.resolve()

        mod_cfg = mj.get("module", {})
        app_cfg = mj.get("app", {})
        # 确保 compileMode="esmodule" 存在（Previewer 加载 Stage modules.abc 必需）
        if mod_cfg.get("compileMode") != "esmodule":
            mod_cfg["compileMode"] = "esmodule"
            (target_dir / "module.json").write_text(json.dumps(mj, indent=2, ensure_ascii=False), encoding="utf-8")

        mtype = mod_cfg.get("type", "entry")
        bname = app_cfg.get("bundleName", "com.hapsim.app")
        vname = app_cfg.get("versionName", "1.0.0")
        main_el = mod_cfg.get("mainElement", "")
        abilities = mod_cfg.get("abilities", []) or []

        chosen_ab = None
        if ability_override:
            for ab in abilities:
                if ab.get("name") == ability_override:
                    chosen_ab = ab
                    break
        if chosen_ab is None and main_el:
            for ab in abilities:
                if ab.get("name") == main_el:
                    chosen_ab = ab
                    break
        if chosen_ab is None and abilities:
            chosen_ab = abilities[0]

        ab_name = chosen_ab.get("name", main_el or "EntryAbility") if chosen_ab else (main_el or "EntryAbility")
        ab_src = chosen_ab.get("srcEntry", "./ets/entryability/EntryAbility.ets") if chosen_ab else ""

        prepared[mname] = PreparedModule(
            name=mname,
            module_type=mtype,
            bundle_name=bname,
            version_name=vname,
            unpacked_dir=target_dir,
            module_json=mj,
            main_ability=ab_name,
            ability_src_entry=ab_src,
            lib_dirs=_collect_lib_dirs(target_dir),
        )

    # 选择主 entry 模块
    entry_mod: Optional[PreparedModule] = None
    for m in prepared.values():
        if m.module_type == "entry":
            entry_mod = m
            break
    if entry_mod is None:
        entry_mod = next(iter(prepared.values()))

    # 智能判断是否为 Normalized OhmUrl（绝不给旧式 OhmUrl 误写 pkgContextInfo.json！）
    entry_abc = entry_mod.unpacked_dir / "ets/modules.abc"
    uses_norm = _detect_normalized_ohmurl(entry_abc, entry_mod.bundle_name)
    pkg_ctx_path = entry_mod.unpacked_dir / "pkgContextInfo.json"
    if uses_norm:
        existing_pkg: Dict[str, Any] = {}
        if pkg_ctx_path.is_file():
            try:
                existing_pkg = json.loads(pkg_ctx_path.read_text(encoding="utf-8"))
            except Exception:
                existing_pkg = {}

        # 合并所有 HSP 模块自带的 pkgContextInfo.json（多 HSP 模块）：
        # 不覆盖 entry 已有条目；对 HSP 内原 moduleName 为空的非 .so HAR 条目，自动补全所属 HSP moduleName
        # 使其跨包动态 import() 精确路由到 <hsp>/ets/modules.abc。
        for m in prepared.values():
            if m is entry_mod:
                continue
            hsp_pkg_path = m.unpacked_dir / "pkgContextInfo.json"
            if hsp_pkg_path.is_file():
                try:
                    hsp_pkg = json.loads(hsp_pkg_path.read_text(encoding="utf-8"))
                    if isinstance(hsp_pkg, dict):
                        for k, v in hsp_pkg.items():
                            if k in existing_pkg or not isinstance(v, dict):
                                continue
                            merged_entry = dict(v)
                            if not merged_entry.get("isSO", False) and not merged_entry.get("moduleName"):
                                merged_entry["moduleName"] = m.name
                            existing_pkg[k] = merged_entry
                except Exception:
                    pass

        for m in prepared.values():
            if m.name not in existing_pkg:
                existing_pkg[m.name] = {
                    "packageName": m.name,
                    "bundleName": m.bundle_name,
                    "moduleName": m.name,
                    "version": m.version_name if m.module_type == "shared" else "",
                    "entryPath": "src/main/",
                    "isSO": False,
                    "dependencyAlias": "",
                }
        pkg_ctx_path.write_text(json.dumps(existing_pkg, indent=2, ensure_ascii=False), encoding="utf-8")

    # 收集多 HSP 映射，并为每个模块生成 StageContext::GetHspAceModuleBuild 必需的
    # `.preview/config/buildConfig.json`（解锁淘宝 2 模块、小红书 18 模块等跨 HSP modules.abc 加载）
    module_path_map: Dict[str, str] = {}
    hsp_resources_map: Dict[str, str] = {}
    hsp_name_ohm_map: Dict[str, str] = {}
    for m in prepared.values():
        module_path_map[m.name] = str(m.unpacked_dir)
        bc_dir = m.unpacked_dir / ".preview/config"
        bc_dir.mkdir(parents=True, exist_ok=True)
        bc_data = {
            "aceModuleBuild": str(m.unpacked_dir / "ets"),
            "aceModuleRoot": str(m.unpacked_dir),
            "appResource": str(m.unpacked_dir / "resources.index"),
        }
        (bc_dir / "buildConfig.json").write_text(json.dumps(bc_data, indent=2, ensure_ascii=False), encoding="utf-8")
        if m.module_type == "shared":
            # StageContext::GetLocalModuleInfo 对 hspResourcesMap 值执行 find_last_of("ResourceTable.txt")
            # 后回退 16 字节剥离 17 字节文件名，再直接拼接 "resources.index" 与 "module.json"；
            # 因此值必须以 "/ResourceTable.txt" 结尾！
            hsp_resources_map[m.name] = str(m.unpacked_dir / "ResourceTable.txt")
            if uses_norm:
                # StageContext::GetHspActualName 解析 N&<moduleName>& 之间的模块名
                hsp_name_ohm_map[m.name] = f"@normalized:N&{m.name}&{m.bundle_name}&{m.name}/Index&{m.version_name}"
            else:
                hsp_name_ohm_map[m.name] = f"@bundle:{m.bundle_name}/{m.name}/ets/Index"

    # 若存在 polyfills/mock-config.json，合并到 entry/mock-config.json
    pf_dir = polyfill_dir or (Path(os.environ["HAPSIM_POLYFILL_DIR"]) if os.environ.get("HAPSIM_POLYFILL_DIR") else DEFAULT_POLYFILL_DIR)
    mock_cfg_path = entry_mod.unpacked_dir / "mock-config.json"
    merged_mock: Dict[str, Any] = {}
    if mock_cfg_path.is_file():
        try:
            merged_mock.update(json.loads(mock_cfg_path.read_text(encoding="utf-8")))
        except Exception:
            pass
    if pf_dir and (pf_dir / "mock-config.json").is_file():
        try:
            pf_mock = json.loads((pf_dir / "mock-config.json").read_text(encoding="utf-8"))
            if isinstance(pf_mock, dict):
                merged_mock.update(pf_mock)
        except Exception:
            pass
    if merged_mock:
        mock_cfg_path.write_text(json.dumps(merged_mock, indent=2, ensure_ascii=False), encoding="utf-8")

    # 生成 loader.json（StageContext::GetModulePathMap / ParseHspResourcesMap 读取）
    loader_json = entry_mod.unpacked_dir / "loader.json"
    loader_data = {
        "modulePathMap": module_path_map,
        "compileMode": "esmodule",
        "projectRootPath": str(work_dir),
        "nodeModulesPath": str(entry_mod.unpacked_dir),
        "moduleName": entry_mod.name,
        "harNameOhmMap": {},
        "hspNameOhmMap": hsp_name_ohm_map,
        "hspResourcesMap": hsp_resources_map,
        "packageManagerType": "ohpm",
    }
    loader_json.write_text(json.dumps(loader_data, indent=2, ensure_ascii=False), encoding="utf-8")

    # 收集全模块 .so 搜索目录（entry 优先，再其他模块）
    app_lib_dirs: List[Path] = []
    for d in entry_mod.lib_dirs:
        if d not in app_lib_dirs:
            app_lib_dirs.append(d)
    for m in prepared.values():
        if m is entry_mod:
            continue
        for d in m.lib_dirs:
            if d not in app_lib_dirs:
                app_lib_dirs.append(d)

    rawfile_cand = entry_mod.unpacked_dir / "resources/rawfile"
    rawfile_dir = rawfile_cand if rawfile_cand.is_dir() else None

    # 解析首页名（供 -url 必填校验，真 Stage 启动仍以 -abp/-abn 为准）
    initial_page = "pages/Index"
    for cand_mp in [
        entry_mod.unpacked_dir / "resources/base/profile/main_pages.json",
        entry_mod.unpacked_dir / "ets/main_pages.json",
    ]:
        if cand_mp.is_file():
            try:
                mp = json.loads(cand_mp.read_text(encoding="utf-8"))
                srcs = mp.get("src", [])
                if isinstance(srcs, list) and srcs:
                    initial_page = str(srcs[0])
                    break
            except Exception:
                pass

    sb = (sandbox_dir or (work_dir / "sandbox")).resolve()
    sb.mkdir(parents=True, exist_ok=True)

    # 为每个输入 .hap/.hsp 在 <sandbox>/el1/bundle/（及 .idea/previewer/el1/bundle/）建软链，
    # 使 /data/storage/el1/bundle/<mod>.{hap,hsp} 与 /data/app/el1/bundle/public/<bundle>/<mod>.{hap,hsp}
    # 经 realpath() 直接命中原始 ZIP 包（解锁微信 libxwebcore.so ICU / ArkWeb / RuntimeExtractor 读包内 rawfile/pak）
    if source_pkgs:
        for bundle_dir in (sb / "el1/bundle", sb / ".idea/previewer/el1/bundle"):
            bundle_dir.mkdir(parents=True, exist_ok=True)
            for mname, src_pkg in source_pkgs.items():
                if not src_pkg.is_file():
                    continue
                ext = src_pkg.suffix.lower() if src_pkg.suffix else (
                    ".hsp" if prepared[mname].module_type == "shared" else ".hap"
                )
                link_names = {f"{mname}{ext}", src_pkg.name}
                for lname in link_names:
                    dst_link = bundle_dir / lname
                    try:
                        if dst_link.is_symlink() or dst_link.exists():
                            dst_link.unlink()
                        os.symlink(str(src_pkg), str(dst_link))
                    except OSError:
                        pass

    return PreparedStageProject(
        root_dir=work_dir,
        entry=entry_mod,
        modules=prepared,
        loader_json=loader_json,
        abp_rel_abc=_ability_src_to_abp(entry_mod.ability_src_entry),
        ability_name=ability_override or entry_mod.main_ability,
        initial_page=initial_page,
        app_lib_dirs=app_lib_dirs,
        rawfile_dir=rawfile_dir,
        uses_normalized_ohmurl=uses_norm,
        sandbox_dir=sb,
    )


# ----------------------------------------------------------------------------
# 5. Inspector 工具函数（兼容 "x,y,w,h" 与 "[x1,y1],[x2,y2]" 两种格式）
# ----------------------------------------------------------------------------

def parse_rect_bounds(rect_str: str) -> Optional[Tuple[float, float, float, float]]:
    """解析 $rect 为 (x1, y1, x2, y2)。"""
    if not rect_str:
        return None
    s = rect_str.strip()
    if "[" in s:
        cleaned = s.replace("[", "").replace("]", "")
        parts = [p.strip() for p in cleaned.split(",") if p.strip()]
        if len(parts) == 4:
            x1, y1, x2, y2 = map(float, parts)
            return (x1, y1, x2, y2)
        return None
    parts = [p.strip() for p in s.split(",") if p.strip()]
    if len(parts) == 4:
        x, y, w, h = map(float, parts)
        return (x, y, x + w, y + h)
    return None


def parse_rect_center(rect_str: str) -> Optional[Tuple[float, float]]:
    b = parse_rect_bounds(rect_str)
    if not b:
        return None
    return ((b[0] + b[2]) / 2.0, (b[1] + b[3]) / 2.0)


def find_inspector_nodes(
    tree: Any,
    *,
    node_id: Optional[str] = None,
    node_type: Optional[str] = None,
    text_contains: Optional[str] = None,
) -> List[Dict[str, Any]]:
    hits: List[Dict[str, Any]] = []

    def walk(node: Any) -> None:
        if isinstance(node, dict):
            attrs = node.get("$attrs", {}) or {}
            t = node.get("$type", "")
            ok = True
            if node_id is not None and attrs.get("id") != node_id:
                ok = False
            if node_type is not None and t != node_type:
                ok = False
            if text_contains is not None:
                txt = str(
                    attrs.get("content", "")
                    or attrs.get("text", "")
                    or attrs.get("label", "")
                    or attrs.get("value", "")
                    or attrs.get("accessibilityText", "")
                )
                if text_contains not in txt:
                    ok = False
            if ok and (node_id is not None or node_type is not None or text_contains is not None):
                hits.append(node)
            for ch in node.get("$children", []) or []:
                walk(ch)
        elif isinstance(node, list):
            for ch in node:
                walk(ch)

    walk(tree)
    return hits


# ----------------------------------------------------------------------------
# 6. 主引擎封装：PreviewerRuntime
# ----------------------------------------------------------------------------

_KEY_CODE_MAP: Dict[str, int] = {
    "BACK": 2,
    "ESCAPE": 2070,
    "ESC": 2070,
    "ENTER": 2054,
    "RETURN": 2054,
    "DEL": 2055,
    "BACKSPACE": 2055,
    "TAB": 2049,
    "SPACE": 2050,
    "UP": 2012,
    "DOWN": 2013,
    "LEFT": 2014,
    "RIGHT": 2015,
    "HOME": 1,
}


class PreviewerRuntime:
    """OpenHarmony 独立运行时 + libhapsim_bridge.dylib 的高层托管运行时。"""

    def __init__(
        self,
        work_dir: Optional[Union[str, Path]] = None,
        bridge_lib: Optional[Union[str, Path]] = None,
        previewer_bin: Optional[Union[str, Path]] = None,
        elf_lib: Optional[Union[str, Path]] = None,
        polyfill_dir: Optional[Union[str, Path]] = None,
    ):
        self._own_tmpdir: Optional[tempfile.TemporaryDirectory] = None
        if work_dir is None:
            self._own_tmpdir = tempfile.TemporaryDirectory(prefix="hapsim_prev_")
            self.work_dir = Path(self._own_tmpdir.name)
        else:
            self.work_dir = Path(work_dir).resolve()
            self.work_dir.mkdir(parents=True, exist_ok=True)

        self.bridge_lib = Path(bridge_lib) if bridge_lib else DEFAULT_BRIDGE_DYLIB
        self.previewer_bin = Path(previewer_bin) if previewer_bin else DEFAULT_PREVIEWER_ADHOC
        self.elf_lib = Path(elf_lib) if elf_lib else DEFAULT_ELF_DYLIB
        self.polyfill_dir = Path(polyfill_dir) if polyfill_dir else DEFAULT_POLYFILL_DIR
        self._decoder = _ImageDecoder()

        self.project: Optional[PreparedStageProject] = None
        self._proc: Optional[subprocess.Popen] = None
        self._ipc: Optional[_LocalSocketServer] = None
        self._stop_ev = threading.Event()
        self._first_frame_ev = threading.Event()
        self._logs: Deque[str] = collections.deque(maxlen=4000)
        self._log_lock = threading.Lock()
        self._frame_lock = threading.Lock()
        self._latest_jpeg: Optional[bytes] = None
        self._latest_size: Tuple[int, int] = (0, 0)
        self._frame_count: int = 0
        self._on_jpeg_frame: Optional[Callable[[bytes, int, int], None]] = None
        self._on_bgra_frame: Optional[Callable[[bytes, int, int], None]] = None
        self._threads: List[threading.Thread] = []
        self._lws_port: int = 0
        self._dbg_port: int = 0
        self._width: int = 360
        self._height: int = 780
        self._dpi: int = 320
        self._started: bool = False

    def _append_log(self, line: str) -> None:
        with self._log_lock:
            self._logs.append(line)

    def start(
        self,
        app_inputs: Union[str, Path, Sequence[Union[str, Path]]],
        width: int = 360,
        height: int = 780,
        dpi: int = 320,
        compress_width: Optional[int] = None,
        compress_height: Optional[int] = None,
        ability: Optional[str] = None,
        sandbox_dir: Optional[Union[str, Path]] = None,
        color_mode: str = "light",
        on_jpeg_frame: Optional[Callable[[bytes, int, int], None]] = None,
        on_bgra_frame: Optional[Callable[[bytes, int, int], None]] = None,
        fix_release_inspector: bool = True,
        use_polyfills: bool = True,
        use_patched_ark: bool = True,
        bridge_verbose: bool = False,
        extra_env: Optional[Dict[str, str]] = None,
        timeout: float = 25.0,
    ) -> PreparedStageProject:
        if self._started:
            self.stop()

        if not self.previewer_bin.is_file() or not self.bridge_lib.is_file():
            raise FileNotFoundError(
                f"Bridge artifacts missing ({self.previewer_bin}, {self.bridge_lib}); run `make -C native/bridge`"
            )

        self._stop_ev.clear()
        self._first_frame_ev.clear()
        self._frame_count = 0
        self._latest_jpeg = None
        self._on_jpeg_frame = on_jpeg_frame
        self._on_bgra_frame = on_bgra_frame
        self._width = int(width)
        self._height = int(height)
        self._dpi = int(dpi)
        cw = int(compress_width) if compress_width else self._width
        ch = int(compress_height) if compress_height else self._height

        proj = prepare_stage_project(
            app_inputs=app_inputs,
            work_dir=self.work_dir / "stage_proj",
            ability_override=ability,
            sandbox_dir=Path(sandbox_dir) if sandbox_dir else None,
            polyfill_dir=self.polyfill_dir if self.polyfill_dir.is_dir() else None,
        )
        self.project = proj

        # 构造 100% 独立零外部依赖的 Polyfill 目录（含纯自研 hapsim_polyfill.abc）
        runtime_bin_dir = resolve_runtime_dir()
        hsp_path = self.work_dir / "standalone_polyfill"
        hsp_path.mkdir(parents=True, exist_ok=True)
        polyfill_abc_path: Optional[Path] = None
        if use_polyfills and (self.polyfill_dir / "build_polyfill.py").is_file():
            try:
                import importlib.util
                spec = importlib.util.spec_from_file_location(
                    "hapsim_build_polyfill", str(self.polyfill_dir / "build_polyfill.py")
                )
                if spec and spec.loader:
                    mod = importlib.util.module_from_spec(spec)
                    spec.loader.exec_module(mod)
                    if hasattr(mod, "prepare_standalone_polyfill_dir"):
                        hsp_path = Path(mod.prepare_standalone_polyfill_dir(
                            hsp_path,
                            app_dir=proj.entry.unpacked_dir,
                            width=self._width,
                            height=self._height,
                            density=self._dpi,
                        ))
                        cand_abc = hsp_path / "hapsim_polyfill.abc"
                        if cand_abc.is_file():
                            polyfill_abc_path = cand_abc
                        self._append_log(f"[driver] mounted standalone polyfill dir: {hsp_path}")
            except Exception as e:
                self._append_log(f"[driver] standalone polyfill setup warning: {e}")
        if use_polyfills and polyfill_abc_path is None:
            prebuilt_abc = self.polyfill_dir / "build/hapsim_polyfill.abc"
            if prebuilt_abc.is_file():
                dst_abc = hsp_path / "hapsim_polyfill.abc"
                shutil.copy2(prebuilt_abc, dst_abc)
                polyfill_abc_path = dst_abc

        self._lws_port = _pick_free_port()
        self._dbg_port = _pick_free_port()
        sock_name = f"hapsim_{os.getpid()}_{int(time.time() * 1000) % 100000}"

        self._ipc = _LocalSocketServer(sock_name)

        ets_dir = proj.entry.unpacked_dir / "ets"
        # 生成含 `.idea/previewer` 的配置文件传入 `-f`，让 JsAppImpl::SetSimulatorCommonParams
        # 正确设置 Options.previewPath，从而让 C++ AbilityContext/AbilityStageContext 的
        # filesDir/cacheDir/preferencesDir/databaseDir 全部指向真实可写沙箱目录！
        idea_preview_dir = proj.sandbox_dir / ".idea/previewer"
        idea_preview_dir.mkdir(parents=True, exist_ok=True)
        # 预建全部模块在 Previewer 沙箱根与 EL1/EL2 下的标准目录，消除抖音 aweme.db / haps/entry ENOENT
        for base_root in (idea_preview_dir, proj.sandbox_dir):
            for el in ("el1", "el2"):
                for sub in ("base/files", "base/cache", "base/preferences", "base/database"):
                    (base_root / el / sub).mkdir(parents=True, exist_ok=True)
                for mname in proj.modules.keys():
                    for sub in ("files", "cache", "preferences", "database"):
                        (base_root / el / "base/haps" / mname / sub).mkdir(parents=True, exist_ok=True)
                    (base_root / el / "database" / mname / "rdb").mkdir(parents=True, exist_ok=True)
        preview_cfg_file = idea_preview_dir / "config.json"
        if not preview_cfg_file.exists():
            preview_cfg_file.write_text("{}", encoding="utf-8")

        cmd = [
            str(self.previewer_bin),
            "-j", str(ets_dir),
            "-arp", str(proj.entry.unpacked_dir),
            "-f", str(preview_cfg_file),
            "-s", sock_name,
            "-or", str(self._width), str(self._height),
            "-cr", str(cw), str(ch),
            "-n", proj.entry.name,
            "-device", "phone",
            "-shape", "rect",
            "-sd", str(self._dpi),
            "-av", "ACE_2_0",
            "-pm", "Stage",
            "-url", proj.initial_page,
            "-pages", "main_pages",
            "-cm", "dark" if color_mode == "dark" else "light",
            "-o", "portrait",
            "-l", "zh_CN",
            "-sm", "dynamic",
            "-refresh", "full",
            "-lws", str(self._lws_port),
            "-hsp", str(hsp_path),
            "-ljPath", str(proj.loader_json),
            "-d",
            "-p", str(self._dbg_port),
            "-abp", proj.abp_rel_abc,
            "-abn", proj.ability_name,
        ]

        env = os.environ.copy()
        env["HAPSIM_RUNTIME_DIR"] = str(runtime_bin_dir)
        if polyfill_abc_path is not None:
            env["HAPSIM_POLYFILL_ABC"] = str(polyfill_abc_path)
        env["DYLD_INSERT_LIBRARIES"] = str(self.bridge_lib.resolve())
        dyld_parts: List[str] = []
        if use_patched_ark:
            ark_dir = self.bridge_lib.resolve().parent
            if (ark_dir / "libark_jsruntime.dylib").is_file():
                dyld_parts.append(str(ark_dir))
                self._append_log(f"[driver] enabled patched libark_jsruntime via DYLD_LIBRARY_PATH={ark_dir}")
        dyld_parts.append(str(runtime_bin_dir))
        prev_dyld = env.get("DYLD_LIBRARY_PATH", "")
        if prev_dyld:
            dyld_parts.append(prev_dyld)
        env["DYLD_LIBRARY_PATH"] = ":".join(dyld_parts)
        env["HAPSIM_ELF_LIB"] = str(self.elf_lib.resolve())
        env["HAPSIM_BUNDLE_NAME"] = proj.entry.bundle_name
        env["HAPSIM_MODULE_NAME"] = proj.entry.name
        env["HAPSIM_ABILITY_NAME"] = proj.ability_name
        env["HAPSIM_SANDBOX_DIR"] = str(proj.sandbox_dir)
        env["HAPSIM_FIX_RELEASE_INSPECTOR"] = "1" if fix_release_inspector else "0"
        if len(proj.modules) > 1:
            env["HAPSIM_ALL_MODULES"] = ":".join(proj.modules.keys())
        # 自动收集全部 HAP/HSP 模块的 routerMap 与 appStartup 配置文件
        router_maps: List[str] = []
        app_startups: List[str] = []
        for m in proj.modules.values():
            mod_obj = m.module_json.get("module") or {}
            rm = mod_obj.get("routerMap")
            if isinstance(rm, str) and rm:
                pname = rm[len("$profile:"):] if rm.startswith("$profile:") else rm
                pf = m.unpacked_dir / "resources/base/profile" / f"{pname}.json"
                if pf.is_file():
                    router_maps.append(str(pf))
            ast = mod_obj.get("appStartup")
            if isinstance(ast, str) and ast:
                pname = ast[len("$profile:"):] if ast.startswith("$profile:") else ast
                pf = m.unpacked_dir / "resources/base/profile" / f"{pname}.json"
                if pf.is_file():
                    app_startups.append(str(pf))
        if router_maps:
            env["HAPSIM_ROUTER_MAP_JSON"] = ":".join(router_maps)
        if app_startups:
            env["HAPSIM_APP_STARTUP_JSON"] = ":".join(app_startups)
        if bridge_verbose:
            env["HAPSIM_BRIDGE_LOG"] = "1"
        if proj.app_lib_dirs:
            env["HAPSIM_APP_LIB_DIRS"] = ":".join(str(d) for d in proj.app_lib_dirs)
        if proj.rawfile_dir:
            env["HAPSIM_RAWFILE_ROOT"] = str(proj.rawfile_dir)
        if extra_env:
            env.update(extra_env)

        self._append_log(f"[driver] launch: {' '.join(cmd)}")
        self._append_log(
            f"[driver] bundle={proj.entry.bundle_name} module={proj.entry.name} "
            f"ability={proj.ability_name} abp={proj.abp_rel_abc} "
            f"normOhm={proj.uses_normalized_ohmurl} libDirs={len(proj.app_lib_dirs)}"
        )

        self._proc = subprocess.Popen(
            cmd,
            cwd=str(runtime_bin_dir),
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            bufsize=0,
        )
        self._started = True

        # 独立线程持续 drain stdout，避免 >64KB ArkCompiler 日志阻塞子进程
        t_log = threading.Thread(target=self._drain_stdout, daemon=True)
        t_cdp = threading.Thread(target=self._cdp_resume_loop, daemon=True)
        t_ws = threading.Thread(target=self._frame_ws_loop, daemon=True)
        self._threads = [t_log, t_cdp, t_ws]
        for t in self._threads:
            t.start()

        if not self._ipc.wait_connected(timeout=min(timeout, 15.0)):
            rc = self._proc.poll()
            tail = "\n".join(self.get_logs(40))
            raise TimeoutError(f"Previewer LocalSocket did not connect (rc={rc}). Tail logs:\n{tail}")

        if not self.wait_first_frame(timeout=timeout):
            rc = self._proc.poll()
            tail = "\n".join(self.get_logs(40))
            self._append_log(f"[driver] WARNING: first frame timeout (rc={rc}); continuing for diagnostics")

        return proj

    def _drain_stdout(self) -> None:
        if not self._proc or not self._proc.stdout:
            return
        try:
            for raw in iter(self._proc.stdout.readline, b""):
                if not raw:
                    break
                line = raw.decode("utf-8", errors="replace").rstrip("\r\n")
                self._append_log(line)
        except OSError:
            pass

    def _cdp_resume_loop(self) -> None:
        """连接 ArkCompiler CDP 调试端口并自动放行 Wait for debugger 暂停。"""
        deadline = time.time() + 20.0
        ws: Optional[_SimpleWSClient] = None
        while not self._stop_ev.is_set() and time.time() < deadline:
            if self._proc and self._proc.poll() is not None:
                return
            try:
                ws = _SimpleWSClient("127.0.0.1", self._dbg_port, "/", timeout=2.0)
                break
            except OSError:
                time.sleep(0.1)
        if ws is None:
            return
        try:
            ws.sock.settimeout(0.5)
            ws.send_text(json.dumps({"id": 1, "method": "Runtime.enable"}))
            ws.send_text(json.dumps({"id": 2, "method": "Debugger.enable"}))
            # 核弹级提速（4.5x–10x）：立即开启 skipAllPauses 并在放行后执行 Debugger.disable，
            # 彻底注销 JSPtHooks::LoadModule 逐脚本 Break-on-start 暂停并切回原生非调试高速解释器
            # （实测淘宝首屏 11.5s -> 2.54s，paused=0, scriptParsed=0）！
            ws.send_text(json.dumps({"id": 3, "method": "Debugger.setSkipAllPauses", "params": {"skip": True}}))
            ws.send_text(json.dumps({"id": 4, "method": "Runtime.runIfWaitingForDebugger"}))
            ws.send_text(json.dumps({"id": 5, "method": "Debugger.disable"}))
            req_id = 6
            while not self._stop_ev.is_set():
                if self._proc and self._proc.poll() is not None:
                    break
                try:
                    op, payload = ws.recv_frame()
                except socket.timeout:
                    continue
                except (EOFError, OSError):
                    break
                if op == 8:
                    break
                if op == 1:
                    txt = payload.decode("utf-8", errors="replace")
                    if "Debugger.paused" in txt:
                        ws.send_text(json.dumps({"id": req_id, "method": "Debugger.resume"}))
                        req_id += 1
        finally:
            ws.close()

    def _frame_ws_loop(self) -> None:
        """连接 Previewer Render WebSocket，解析 40B 帧头 + JPEG 并回调上层。"""
        deadline = time.time() + 20.0
        ws: Optional[_SimpleWSClient] = None
        while not self._stop_ev.is_set() and time.time() < deadline:
            if self._proc and self._proc.poll() is not None:
                return
            try:
                ws = _SimpleWSClient("127.0.0.1", self._lws_port, "/", subprotocol="ws", timeout=2.0)
                break
            except OSError:
                time.sleep(0.1)
        if ws is None:
            return
        try:
            ws.sock.settimeout(0.5)
            while not self._stop_ev.is_set():
                if self._proc and self._proc.poll() is not None:
                    break
                try:
                    op, payload = ws.recv_frame()
                except socket.timeout:
                    continue
                except (EOFError, OSError):
                    break
                if op == 8:
                    break
                if op == 2 and len(payload) > 40:
                    magic, _ow, _oh, cw, ch = struct.unpack(">IIIII", payload[:20])
                    if magic == 0x12345678:
                        jpg = payload[40:]
                        with self._frame_lock:
                            self._latest_jpeg = jpg
                            self._latest_size = (cw, ch)
                            self._frame_count += 1
                        self._first_frame_ev.set()
                        if self._on_jpeg_frame:
                            try:
                                self._on_jpeg_frame(jpg, cw, ch)
                            except Exception:
                                pass
                        if self._on_bgra_frame:
                            try:
                                bgra, dw, dh = self._decoder.decode_to_bgra(jpg)
                                self._on_bgra_frame(bgra, dw, dh)
                            except Exception:
                                pass
        finally:
            ws.close()

    def wait_first_frame(self, timeout: float = 20.0) -> bool:
        return self._first_frame_ev.wait(timeout=timeout)

    def wait_frame_advance(self, prev_count: int, timeout: float = 5.0) -> bool:
        deadline = time.time() + timeout
        while time.time() < deadline:
            if self.frame_count > prev_count:
                return True
            time.sleep(0.05)
        return False

    @property
    def frame_count(self) -> int:
        with self._frame_lock:
            return self._frame_count

    def is_running(self) -> bool:
        return self._proc is not None and self._proc.poll() is None

    def get_latest_jpeg(self) -> Tuple[Optional[bytes], int, int]:
        with self._frame_lock:
            return self._latest_jpeg, self._latest_size[0], self._latest_size[1]

    def get_latest_bgra(self) -> Tuple[Optional[bytes], int, int]:
        jpg, _, _ = self.get_latest_jpeg()
        if not jpg:
            return None, 0, 0
        return self._decoder.decode_to_bgra(jpg)

    def save_screenshot_png(self, png_path: Union[str, Path]) -> bool:
        jpg, _, _ = self.get_latest_jpeg()
        if not jpg:
            return False
        self._decoder.save_as_png(jpg, png_path)
        return True

    # ---- 输入与控制接口 ----

    def touch(self, action: str, x: float, y: float) -> None:
        if not self._ipc:
            raise RuntimeError("PreviewerRuntime not started")
        act = action.lower().strip()
        cmd_map = {
            "down": "MousePress",
            "press": "MousePress",
            "move": "MouseMove",
            "up": "MouseRelease",
            "release": "MouseRelease",
            "cancel": "MouseRelease",
        }
        cmd = cmd_map.get(act)
        if not cmd:
            raise ValueError(f"Unsupported touch action: {action}")
        self._ipc.send(cmd, "action", {"x": float(x), "y": float(y)})

    def tap(self, x: float, y: float, hold_ms: int = 40) -> None:
        self.touch("down", x, y)
        if hold_ms > 0:
            time.sleep(hold_ms / 1000.0)
        self.touch("up", x, y)

    def swipe(
        self,
        x1: float,
        y1: float,
        x2: float,
        y2: float,
        duration_ms: int = 250,
        steps: int = 12,
    ) -> None:
        steps = max(2, int(steps))
        dt = max(0.005, (duration_ms / 1000.0) / steps)
        self.touch("down", x1, y1)
        for i in range(1, steps):
            frac = i / float(steps)
            self.touch("move", x1 + (x2 - x1) * frac, y1 + (y2 - y1) * frac)
            time.sleep(dt)
        self.touch("up", x2, y2)

    def key(self, name_or_code: Union[str, int], pressed: bool = True) -> None:
        if not self._ipc:
            raise RuntimeError("PreviewerRuntime not started")
        if isinstance(name_or_code, int):
            code = name_or_code
        else:
            up = str(name_or_code).upper().strip()
            if up in ("BACK",):
                self.back()
                return
            code = _KEY_CODE_MAP.get(up, int(up) if up.isdigit() else 2054)
        self._ipc.send("KeyPress", "action", {"isInputMethod": False, "keyCode": code, "pressed": pressed})

    def back(self) -> None:
        if not self._ipc:
            raise RuntimeError("PreviewerRuntime not started")
        self._ipc.send("BackClicked", "action", {})

    def set_color_mode(self, mode: str) -> Optional[Dict[str, Any]]:
        if not self._ipc:
            raise RuntimeError("PreviewerRuntime not started")
        val = "dark" if str(mode).lower().strip() == "dark" else "light"
        return self._ipc.send_and_wait_reply("ColorMode", "set", {"ColorMode": val}, timeout=3.0)

    def set_resolution(self, width: int, height: int, dpi: Optional[int] = None) -> Optional[Dict[str, Any]]:
        if not self._ipc:
            raise RuntimeError("PreviewerRuntime not started")
        self._width = int(width)
        self._height = int(height)
        args: Dict[str, Any] = {
            "originWidth": self._width,
            "originHeight": self._height,
            "width": self._width,
            "height": self._height,
        }
        if dpi is not None:
            self._dpi = int(dpi)
            args["dpi"] = self._dpi
        return self._ipc.send_and_wait_reply("ResolutionSwitch", "action", args, timeout=3.0)

    def get_inspector_tree(self, timeout: float = 5.0) -> Optional[Dict[str, Any]]:
        if not self._ipc:
            raise RuntimeError("PreviewerRuntime not started")
        resp = self._ipc.send_and_wait_reply("inspector", "action", {}, timeout=timeout)
        if not resp:
            return None
        res = resp.get("result")
        if isinstance(res, dict):
            return res
        if isinstance(res, str) and res.strip():
            try:
                return json.loads(res)
            except json.JSONDecodeError:
                return {"_raw": res}
        return resp

    def get_logs(self, limit: int = 200) -> List[str]:
        with self._log_lock:
            items = list(self._logs)
        return items[-limit:] if limit > 0 else items

    def get_stats(self) -> Dict[str, Any]:
        jpg, w, h = self.get_latest_jpeg()
        return {
            "running": self.is_running(),
            "frameCount": self.frame_count,
            "frameSize": [w, h],
            "jpegBytes": len(jpg) if jpg else 0,
            "bundle": self.project.entry.bundle_name if self.project else "",
            "ability": self.project.ability_name if self.project else "",
            "libDirs": [str(d) for d in self.project.app_lib_dirs] if self.project else [],
        }

    def stop(self) -> None:
        self._stop_ev.set()
        if self._ipc:
            try:
                self._ipc.send("exit", "action", {})
            except Exception:
                pass
        if self._proc:
            try:
                self._proc.wait(timeout=2.0)
            except subprocess.TimeoutExpired:
                self._proc.terminate()
                try:
                    self._proc.wait(timeout=2.0)
                except subprocess.TimeoutExpired:
                    self._proc.kill()
            self._proc = None
        if self._ipc:
            self._ipc.close()
            self._ipc = None
        self._started = False

    def close(self) -> None:
        self.stop()
        if self._own_tmpdir:
            self._own_tmpdir.cleanup()
            self._own_tmpdir = None

    def __enter__(self) -> "PreviewerRuntime":
        return self

    def __exit__(self, *args: Any) -> None:
        self.close()


# 别名方便调用方导入
PreviewerSession = PreviewerRuntime
