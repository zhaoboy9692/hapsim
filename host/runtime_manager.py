#!/usr/bin/env python3
"""Standalone OpenHarmony runtime locator & `./hapsim runtime` CLI.

Discovers self-contained open-source runtime bundles (`work/runtime/<os>-arm64/`,
`~/.hapsim/runtime/<os>-arm64/`, or `$HAPSIM_RUNTIME_DIR`) and standalone build
tools (`work/tools/es2abc`, `restool`, `zig`) with zero IDE/SDK hardcoding.

Pure Python 3 stdlib only.
"""

from __future__ import annotations

import argparse
import json
import os
import platform
import shutil
import sys
from pathlib import Path
from typing import Any, Dict, List, Optional


def repo_root() -> Path:
    return Path(__file__).resolve().parent.parent


def platform_tag() -> str:
    sys_name = platform.system().lower()
    if sys_name == "darwin":
        os_part = "darwin"
    elif sys_name == "linux":
        os_part = "linux"
    else:
        os_part = sys_name or "unknown"
    mach = platform.machine().lower()
    if mach in ("arm64", "aarch64"):
        arch_part = "arm64"
    elif mach in ("x86_64", "amd64"):
        arch_part = "x86_64"
    else:
        arch_part = mach or "unknown"
    return f"{os_part}-{arch_part}"


def runtime_search_paths(root: Optional[Path] = None) -> List[Path]:
    """Ordered search list for self-contained hapsim runtime bundles."""
    base = (root or repo_root()).resolve()
    tag = platform_tag()
    paths: List[Path] = []
    env_rt = os.environ.get("HAPSIM_RUNTIME_DIR")
    if env_rt:
        paths.append(Path(env_rt).expanduser().resolve())
    paths.append(base / "work" / "runtime" / tag)
    paths.append(Path.home() / ".hapsim" / "runtime" / tag)
    # Deduplicate while preserving order
    seen = set()
    uniq: List[Path] = []
    for p in paths:
        key = str(p)
        if key not in seen:
            seen.add(key)
            uniq.append(p)
    return uniq


def find_runtime_dir(root: Optional[Path] = None) -> Optional[Path]:
    """Return the first existing non-empty standalone runtime directory, or None."""
    for cand in runtime_search_paths(root):
        if cand.is_dir():
            try:
                if any(cand.iterdir()):
                    return cand
            except OSError:
                continue
    return None


def _runtime_subdirs(rt_dir: Optional[Path]) -> List[Path]:
    if rt_dir is None:
        return []
    dirs: List[Path] = []
    for sub in ("bin", "lib", "common/bin", ""):
        d = (rt_dir / sub) if sub else rt_dir
        if d.is_dir() and d not in dirs:
            dirs.append(d)
    return dirs


def find_engine_bin_dir(root: Optional[Path] = None) -> Optional[Path]:
    """Locate the directory containing the standalone ArkUI engine binary
    (`hapsim-engine` or `Previewer`)."""
    env_dir = os.environ.get("HAPSIM_PREVIEWER_BIN_DIR") or os.environ.get("HAPSIM_ENGINE_BIN_DIR")
    if env_dir:
        p = Path(env_dir).expanduser().resolve()
        if any((p / name).is_file() for name in ("hapsim-engine", "Previewer")):
            return p

    base = (root or repo_root()).resolve()
    rt_dir = find_runtime_dir(base)
    for d in _runtime_subdirs(rt_dir):
        if any((d / name).is_file() for name in ("hapsim-engine", "Previewer")):
            return d

    # Also check locally built standalone engine under runtime/hapsim_engine/build
    local_engine = base / "runtime" / "hapsim_engine" / "build"
    if local_engine.is_dir() and any((local_engine / name).is_file() for name in ("hapsim-engine", "Previewer")):
        return local_engine
    return None


def find_engine_lib_dirs(root: Optional[Path] = None) -> List[Path]:
    """Return library search directories inside the standalone runtime bundle."""
    base = (root or repo_root()).resolve()
    rt_dir = find_runtime_dir(base)
    dirs: List[Path] = []
    for d in _runtime_subdirs(rt_dir):
        if d not in dirs:
            dirs.append(d)
    env_bin = os.environ.get("HAPSIM_PREVIEWER_BIN_DIR") or os.environ.get("HAPSIM_ENGINE_BIN_DIR")
    if env_bin:
        p = Path(env_bin).expanduser().resolve()
        if p.is_dir() and p not in dirs:
            dirs.append(p)
    return dirs


def find_tool(name: str, root: Optional[Path] = None) -> Optional[Path]:
    """Locate a standalone build/packaging tool (`es2abc`, `restool`, `zig`, etc.)."""
    base = (root or repo_root()).resolve()
    env_key = f"HAPSIM_{name.upper().replace('-', '_')}"
    env_val = os.environ.get(env_key)
    if env_val:
        p = Path(env_val).expanduser().resolve()
        if p.is_file() and os.access(p, os.X_OK):
            return p

    cands: List[Path] = [
        base / "work" / "tools" / name,
        base / "work" / "tools" / "bin" / name,
        Path.home() / ".hapsim" / "tools" / name,
    ]
    rt_dir = find_runtime_dir(base)
    if rt_dir is not None:
        cands.extend([
            rt_dir / "tools" / name,
            rt_dir / "bin" / name,
            rt_dir / name,
        ])
    for c in cands:
        if c.is_file() and os.access(c, os.X_OK):
            return c

    which_p = shutil.which(name)
    if which_p:
        return Path(which_p)
    return None


def _find_first_file(dirs: List[Path], names: List[str]) -> Optional[Path]:
    for d in dirs:
        for n in names:
            p = d / n
            if p.is_file():
                return p
    return None


def _find_first_glob(dirs: List[Path], pattern: str) -> Optional[Path]:
    for d in dirs:
        if not d.is_dir():
            continue
        matches = sorted(d.glob(pattern))
        for m in matches:
            if m.is_file():
                return m
    return None


def _file_info(path: Optional[Path]) -> Dict[str, Any]:
    if path is None or not path.is_file():
        return {"present": False, "path": None, "bytes": 0}
    try:
        sz = path.stat().st_size
    except OSError:
        sz = 0
    return {"present": True, "path": str(path), "bytes": sz}


def inspect_runtime_status(root: Optional[Path] = None) -> Dict[str, Any]:
    """Inspect all components required for standalone, zero-IDE/zero-SDK operation."""
    base = (root or repo_root()).resolve()
    tag = platform_tag()
    is_mac = sys.platform == "darwin"
    lib_ext = ".dylib" if is_mac else ".so"

    search_paths = runtime_search_paths(base)
    rt_dir = find_runtime_dir(base)
    expected_rt = base / "work" / "runtime" / tag
    rt_dirs = find_engine_lib_dirs(base)
    if rt_dir is not None:
        for extra in (rt_dir / "data", rt_dir / "share", rt_dir / "fonts"):
            if extra.is_dir() and extra not in rt_dirs:
                rt_dirs.append(extra)

    # 1. Core ArkUI / ArkJS engine binaries & libraries
    engine_bin_dir = find_engine_bin_dir(base)
    engine_bin = _find_first_file(
        [engine_bin_dir] if engine_bin_dir else rt_dirs,
        ["hapsim-engine", "Previewer"],
    )
    bridge_build = base / "native" / "bridge" / "build"
    core_libs = {
        "engine_binary": _file_info(engine_bin),
        "libark_jsruntime": _file_info(_find_first_file(rt_dirs + ([bridge_build] if bridge_build.is_dir() else []), [f"libark_jsruntime{lib_ext}"])),
        "libace_compatible": _file_info(_find_first_file(rt_dirs, [f"libace_compatible{lib_ext}"])),
        "libability_simulator": _file_info(_find_first_file(rt_dirs, [f"libability_simulator{lib_ext}"])),
        "libace_napi": _file_info(_find_first_file(rt_dirs, [f"libace_napi{lib_ext}"])),
    }
    engine_ok = core_libs["engine_binary"]["present"] and (
        core_libs["libark_jsruntime"]["present"] or core_libs["libace_compatible"]["present"]
    )

    # 2. Graphics (ANGLE Metal on macOS; Mali / Mesa EGL on Linux ARM64)
    gfx_dirs = list(rt_dirs)
    if not is_mac:
        for sys_gfx in (
            Path("/usr/lib/aarch64-linux-gnu/mali"),
            Path("/usr/lib/aarch64-linux-gnu"),
            Path("/usr/lib64"),
        ):
            if sys_gfx.is_dir() and sys_gfx not in gfx_dirs:
                gfx_dirs.append(sys_gfx)
    egl_lib = _find_first_file(gfx_dirs, [f"libEGL{lib_ext}", "libEGL.so.1"])
    gles_lib = _find_first_file(gfx_dirs, [f"libGLESv2{lib_ext}", "libGLESv2.so.2"])
    gfx_backend = "angle-metal" if is_mac else (
        "mali-egl" if (egl_lib and "mali" in str(egl_lib)) else "mesa-egl"
    )
    graphics = {
        "ok": egl_lib is not None and gles_lib is not None,
        "backend": gfx_backend,
        "libEGL": _file_info(egl_lib),
        "libGLESv2": _file_info(gles_lib),
    }

    # 3. ICU data & open-source CJK fonts
    icu_file = _find_first_glob(rt_dirs, "icudt*.dat")
    fonts_dir: Optional[Path] = None
    font_count = 0
    if rt_dir is not None:
        for cand_f in (rt_dir / "fonts", rt_dir / "share" / "fonts"):
            if cand_f.is_dir():
                fonts_dir = cand_f
                font_count = sum(
                    1 for f in cand_f.rglob("*")
                    if f.is_file() and f.suffix.lower() in (".ttf", ".otf", ".ttc")
                )
                break
    fontconfig = _find_first_glob(rt_dirs, "fontconfig*.json")
    i18n_fonts = {
        "ok": icu_file is not None and font_count > 0,
        "icu_data": _file_info(icu_file),
        "fonts_dir": str(fonts_dir) if fonts_dir else None,
        "font_files": font_count,
        "fontconfig": _file_info(fontconfig),
    }

    # 4. Standalone Polyfills (zero proprietary mock .abc)
    pf_dir_env = os.environ.get("HAPSIM_POLYFILL_DIR")
    pf_dir = Path(pf_dir_env).expanduser().resolve() if pf_dir_env else (base / "polyfills")
    pf_abc = pf_dir / "build" / "hapsim_polyfill.abc"
    pf_mock = pf_dir / "mock-config.json"
    pf_modules = 0
    pf_standalone = True
    if pf_mock.is_file():
        try:
            raw_mock = pf_mock.read_text("utf-8", errors="replace")
            if "jsMockHmos" in raw_mock:
                pf_standalone = False
            parsed = json.loads(raw_mock)
            if isinstance(parsed, dict):
                pf_modules = len(parsed)
        except Exception:
            pf_standalone = False
    polyfills = {
        "ok": pf_abc.is_file() and pf_mock.is_file() and pf_modules > 0 and pf_standalone,
        "abc": _file_info(pf_abc),
        "mock_config": _file_info(pf_mock),
        "module_count": pf_modules,
        "standalone": pf_standalone,
    }

    # 5. Native host modules (Window / ELF Loader / Bridge / Linux native)
    if is_mac:
        win_lib = base / "native" / "window" / "libhapsim_window.dylib"
        elf_lib = _find_first_file(
            [base / "native" / "elf", base / "native" / "elf" / "build"],
            ["libhapsim_elf.dylib"],
        )
        bridge_lib = _find_first_file(
            [base / "native" / "bridge", base / "native" / "bridge" / "build"],
            ["libhapsim_bridge.dylib"],
        )
    else:
        win_lib = base / "linux" / "native" / "build" / "libhapsim_display_linux.so"
        elf_lib = _find_first_file(
            [base / "native" / "elf", base / "native" / "elf" / "build"],
            ["libhapsim_elf.so"],
        )
        bridge_lib = _find_first_file(
            [base / "linux" / "native" / "build"],
            ["libhapsim_engine_linux.so"],
        )
    native_host = {
        "ok": win_lib.is_file() and elf_lib is not None,
        "display_lib": _file_info(win_lib),
        "elf_lib": _file_info(elf_lib),
        "bridge_or_engine_lib": _file_info(bridge_lib),
    }

    # 6. Standalone developer/build tools
    tools = {
        "es2abc": _file_info(find_tool("es2abc", base)),
        "restool": _file_info(find_tool("restool", base)),
        "zig": _file_info(find_tool("zig", base)),
    }

    missing: List[str] = []
    if not engine_ok:
        missing.append("ArkUI/ArkJS engine binary & core libs (work/runtime/<os>-arm64/)")
    if not graphics["ok"]:
        missing.append(f"Open-source EGL/GLESv2 ({gfx_backend})")
    if not i18n_fonts["ok"]:
        missing.append("ICU icudt72l.dat & open-source CJK fonts")
    if not polyfills["ok"]:
        missing.append("Standalone polyfills/build/hapsim_polyfill.abc")
    if not native_host["ok"]:
        missing.append("Native host libs (run `./hapsim build`)")

    return {
        "ok": True,
        "platform": tag,
        "ready": len(missing) == 0,
        "runtime_dir": str(rt_dir) if rt_dir else None,
        "expected_runtime_dir": str(expected_rt),
        "search_order": [str(p) for p in search_paths],
        "engine_bin_dir": str(engine_bin_dir) if engine_bin_dir else None,
        "components": {
            "engine": {"ok": engine_ok, **core_libs},
            "graphics": graphics,
            "i18n_fonts": i18n_fonts,
            "polyfills": polyfills,
            "native_host": native_host,
            "tools": tools,
        },
        "missing": missing,
    }


def _fmt_size(n: int) -> str:
    if n >= 1024 * 1024:
        return f"{n / (1024 * 1024):.1f} MB"
    if n >= 1024:
        return f"{n / 1024:.1f} KB"
    return f"{n} B"


def print_runtime_status(st: Dict[str, Any]) -> None:
    print(f"hapsim standalone runtime status ({st['platform']})")
    print(f"  runtime_dir : {st['runtime_dir'] or '(not installed)'}")
    print(f"  expected    : {st['expected_runtime_dir']}")
    print(f"  search_order: {' -> '.join(st['search_order'])}")
    print(f"  overall     : {'READY' if st['ready'] else 'INCOMPLETE'}")
    print("")

    comps = st["components"]

    def mark(ok: bool) -> str:
        return "[OK]  " if ok else "[MISS]"

    eng = comps["engine"]
    print(f"{mark(eng['ok'])} 1. OpenHarmony ArkUI / ArkJS Engine")
    for k in ("engine_binary", "libark_jsruntime", "libace_compatible", "libability_simulator", "libace_napi"):
        item = eng[k]
        if item["present"]:
            print(f"         - {k:22s}: {item['path']} ({_fmt_size(item['bytes'])})")
        else:
            print(f"         - {k:22s}: missing")

    gfx = comps["graphics"]
    print(f"{mark(gfx['ok'])} 2. Graphics EGL/GLESv2 ({gfx['backend']})")
    for k in ("libEGL", "libGLESv2"):
        item = gfx[k]
        print(f"         - {k:22s}: {item['path']} ({_fmt_size(item['bytes'])})" if item["present"] else f"         - {k:22s}: missing")

    i18n = comps["i18n_fonts"]
    print(f"{mark(i18n['ok'])} 3. ICU & Open-Source CJK Fonts")
    icu = i18n["icu_data"]
    print(f"         - {'icu_data':22s}: {icu['path']} ({_fmt_size(icu['bytes'])})" if icu["present"] else f"         - {'icu_data':22s}: missing")
    print(f"         - {'fonts':22s}: {i18n['fonts_dir'] or 'missing'} ({i18n['font_files']} font files)")
    fc = i18n["fontconfig"]
    print(f"         - {'fontconfig':22s}: {fc['path']}" if fc["present"] else f"         - {'fontconfig':22s}: missing")

    pf = comps["polyfills"]
    print(f"{mark(pf['ok'])} 4. Standalone Polyfills (zero proprietary mock .abc)")
    abc = pf["abc"]
    print(
        f"         - {'hapsim_polyfill.abc':22s}: {abc['path']} ({_fmt_size(abc['bytes'])})"
        if abc["present"] else f"         - {'hapsim_polyfill.abc':22s}: missing"
    )
    print(f"         - {'mock-config.json':22s}: {pf['module_count']} modules (standalone={pf['standalone']})")

    nh = comps["native_host"]
    print(f"{mark(nh['ok'])} 5. Native Host Components")
    for k in ("display_lib", "elf_lib", "bridge_or_engine_lib"):
        item = nh[k]
        print(f"         - {k:22s}: {item['path']} ({_fmt_size(item['bytes'])})" if item["present"] else f"         - {k:22s}: missing")

    tl = comps["tools"]
    print("  [INFO] 6. Standalone Build Tools (optional at runtime)")
    for k in ("es2abc", "restool", "zig"):
        item = tl[k]
        print(f"         - {k:22s}: {item['path']}" if item["present"] else f"         - {k:22s}: not installed")

    if st["missing"]:
        print("\nNext steps to complete standalone runtime:")
        for m in st["missing"]:
            print(f"  * {m}")
        print("  -> Build/install open-source runtime bundle into work/runtime/<os>-arm64/ or set HAPSIM_RUNTIME_DIR.")


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(prog="hapsim runtime", description="Inspect standalone hapsim runtime bundles")
    sub = ap.add_subparsers(dest="action")
    p_st = sub.add_parser("status", help="Inspect standalone runtime bundle & native component status")
    p_st.add_argument("--json", action="store_true", help="Emit machine-readable JSON")
    sub.add_parser("path", help="Print resolved runtime directory path")

    ns = ap.parse_args(argv)
    action = ns.action or "status"
    if action == "path":
        rt = find_runtime_dir()
        if rt is None:
            print(str(repo_root() / "work" / "runtime" / platform_tag()))
            return 1
        print(str(rt))
        return 0

    st = inspect_runtime_status()
    if getattr(ns, "json", False):
        print(json.dumps(st, indent=2, ensure_ascii=False))
    else:
        print_runtime_status(st)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
