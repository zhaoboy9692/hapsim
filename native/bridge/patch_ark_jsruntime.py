#!/usr/bin/env python3
"""
patch_ark_jsruntime.py - 在本地构建目录生成补丁版 libark_jsruntime.dylib（零改动原运行时包）。

包含三项通用架构级微补丁（均由符号表与指令模式动态定位，0 硬编码版本偏移）：

1. 防 `LazyExecuteModule` `SIGABRT`（7 处）：
   开源 OpenHarmony 运行时 libark_jsruntime.dylib 在执行真实商用 HarmonyOS 应用
   （如拼多多 com.xunmeng.pinduoduo.hos）的共享模块（Sendable / shared-module）循环依赖时，
   `SourceTextModule::PreModuleInstantiation` 会报错返回，随后全部 7 处 `bl LazyExecuteModule`
   调用点紧跟 `cbz w1, <ok_label>`；当 `LazyExecuteModule` 返回失败（w1 != 0）时，会进入
   `LOG_ECMA(FATAL) << "LazyExecuteModule failed"` 并调用 `_abort()` 强杀进程。
   补丁将这 7 处 `cbz w1, +imm` 原地替换为等价无条件跳转 `b +imm`，交由正常 JS 异常链处理。

2. 修复 `ModuleValueAccessor::GetNativeOrCjsExports` 懒加载 `.so` 具名导入绕过 `EvaluateNativeModule`：
   当商业应用开启 `autoLazyImport` 并使用具名静态导入 `import { X } from 'libfoo.so'`（如快手
   `libpb_log.so`、小红书 `libTrackerNative.so`/`libentry.so`、抖音 `libdouyin_kmp.so`）时，
   `GetModuleValueFromIndexBinding` 仅对目标模块调用 `SourceTextModule::Evaluate` 而未调用
   `EvaluateNativeModule`，随即进入 `GetNativeOrCjsExports` 读取 `GetModuleValue(0)` 得到
   `Hole` 并直接报错 `Load native module failed, so is @normalized:Y&&&libxxx.so&`（全程未触达
   `LoadNativeModuleImpl` 与 `libhapsim_bridge.dylib`）。
   补丁在 `GetNativeOrCjsExports` 的 `IsJSObject` 失败分支（原独占 372B 日志路径）原地写入
   14 条 ARM64 指令：若 `status != EVALUATED(6)`，提取 `ModuleTypes` 并补调
   `SourceTextModule::EvaluateNativeModule(thread, moduleHandle, type)`，成功后重新加载
   `[x22]`（GC 安全）跳回 `GetModuleValue(0)` 返回真实 NAPI exports；若仍失败则走原返回路径
   （且因 `status == 6` 守卫在数学上严格杜绝死循环）。

3. 修复 `PathHelper::GetStrippedModuleName` 与 `PathHelper::GetInternalModulePrefix` 对裸 `.so` 名触发 `FATAL/abort`（全库仅此 2 处 `Unknown format` 引用）：
   当商业应用（如淘宝 `libtbnano_compose.so`）在 `_GLOBAL::func_main_0` 无模块上下文中动态加载
   裸 `.so` 名时，字符串不含 `:` 分隔符，上述两处均会触发 `LOG_ECMA(FATAL) << "Unknown format "`
   并调用 `_abort()` 强杀进程。补丁将 `GetStrippedModuleName` 的 `b.ne <fatal>` 替换为 `nop`（令其落入
   `mov x8, #-1 -> start = 0` 原样返回裸串），并将 `GetInternalModulePrefix` 的 `b.ne <fatal>; mov x8, #-1`
   替换为 `nop; mov x8, #1`（令其无崩溃返回干净空串 `""`）。

运行时只需设置 `DYLD_LIBRARY_PATH=<repo>/native/bridge/build` 即可优先加载本地补丁副本。
"""

from __future__ import annotations

import argparse
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path
from typing import Dict, List, Tuple

REPO_ROOT = Path(__file__).resolve().parent.parent.parent


def default_runtime_ark() -> Path:
    env_dir = os.environ.get("HAPSIM_RUNTIME_DIR", "").strip()
    if env_dir:
        return Path(env_dir) / "libark_jsruntime.dylib"
    return REPO_ROOT / "work/runtime/darwin-arm64/libark_jsruntime.dylib"


def load_text_symbols(dylib: Path) -> Dict[str, int]:
    out = subprocess.check_output(["nm", "-n", str(dylib)], text=True)
    syms: Dict[str, int] = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[1].lower() == "t":
            syms[parts[2]] = int(parts[0], 16)
    return syms


def find_unique_symbol(syms: Dict[str, int], required_substrings: Tuple[str, ...], dylib: Path) -> int:
    matches = [(addr, name) for name, addr in syms.items() if all(s in name for s in required_substrings)]
    if len(matches) != 1:
        raise RuntimeError(
            f"Expected exactly 1 text symbol matching {required_substrings} in {dylib}, found {len(matches)}: {matches}"
        )
    return matches[0][0]


def find_text_section(dylib: Path) -> Tuple[int, int, int]:
    out = subprocess.check_output(["otool", "-l", str(dylib)], text=True)
    lines = out.splitlines()
    for i, line in enumerate(lines):
        if "sectname __text" in line and i + 6 < len(lines) and "segname __TEXT" in lines[i + 1]:
            addr = size = offset = None
            for j in range(i + 2, min(i + 12, len(lines))):
                s = lines[j].strip()
                if s.startswith("addr "):
                    addr = int(s.split()[1], 16)
                elif s.startswith("size "):
                    size = int(s.split()[1], 16)
                elif s.startswith("offset "):
                    offset = int(s.split()[1])
            if addr is not None and size is not None and offset is not None:
                return addr, size, offset
    raise RuntimeError(f"Could not locate __TEXT,__text section in {dylib}")


def scan_call_sites(data: bytes, text_addr: int, text_size: int, text_off: int, sym_addr: int) -> List[int]:
    """返回所有 `bl <sym_addr>` 的虚拟地址列表。"""
    hits: List[int] = []
    for rel in range(0, text_size, 4):
        insn = struct.unpack_from("<I", data, text_off + rel)[0]
        if (insn & 0xFC000000) == 0x94000000:
            imm26 = insn & 0x03FFFFFF
            if imm26 & 0x02000000:
                imm26 -= 0x04000000
            pc = text_addr + rel
            if pc + imm26 * 4 == sym_addr:
                hits.append(pc)
    return hits


def decode_cbz_w1_imm19(insn: int) -> int:
    """校验指令为 `cbz w1, <imm>`，返回有符号指令偏移 imm19（单位：4 字节指令）。"""
    if (insn & 0xFF00001F) != 0x34000001:
        raise RuntimeError(f"Unexpected instruction after bl LazyExecuteModule: 0x{insn:08x} (expected cbz w1)")
    imm19 = (insn >> 5) & 0x7FFFF
    if imm19 & 0x40000:
        imm19 -= 0x80000
    if imm19 <= 1 or imm19 > 64:
        raise RuntimeError(f"Unexpected cbz w1 branch distance: {imm19} instructions")
    return imm19


def encode_b_imm26(imm_insns: int) -> int:
    return 0x14000000 | (imm_insns & 0x03FFFFFF)


def encode_bl_imm26(imm_insns: int) -> int:
    return 0x94000000 | (imm_insns & 0x03FFFFFF)


def encode_cbz_x(rt: int, imm_insns: int) -> int:
    return 0xB4000000 | ((imm_insns & 0x7FFFF) << 5) | (rt & 0x1F)


def encode_cbz_w(rt: int, imm_insns: int) -> int:
    return 0x34000000 | ((imm_insns & 0x7FFFF) << 5) | (rt & 0x1F)


def encode_b_cond(cond: int, imm_insns: int) -> int:
    return 0x54000000 | ((imm_insns & 0x7FFFF) << 5) | (cond & 0xF)


def locate_native_exports_patch_site(
    data: bytes,
    text_addr: int,
    text_off: int,
    get_exports_addr: int,
    get_mod_val_addr: int,
    eval_native_addr: int,
) -> Tuple[int, List[int]]:
    """
    在 ModuleValueAccessor::GetNativeOrCjsExports 内部动态定位：
      - retry_pc: `mov x1, x20; mov w2, #0; mov w3, #0; bl SourceTextModule::GetModuleValue` 起点
      - patch_pc: `b.lo <ret_pc>` 紧后的失败日志分支入口（原 0x5a7b34）
      - ret_pc:   `b.lo <ret_pc>` 的目标（返回路径，原 0x5a7e78）
    并返回待写入 patch_pc 处的 14 条 ARM64 指令。
    """
    bl_pc = None
    for off in range(0, 0x120, 4):
        pc = get_exports_addr + off
        insn = struct.unpack_from("<I", data, text_off + (pc - text_addr))[0]
        if (insn & 0xFC000000) == 0x94000000:
            imm26 = insn & 0x03FFFFFF
            if imm26 & 0x02000000:
                imm26 -= 0x04000000
            if pc + imm26 * 4 == get_mod_val_addr:
                bl_pc = pc
                break
    if bl_pc is None:
        raise RuntimeError(
            f"Could not locate `bl GetModuleValue` inside GetNativeOrCjsExports (0x{get_exports_addr:x})"
        )

    retry_pc = bl_pc - 12  # mov x1, x20; mov w2, #0; mov w3, #0; bl GetModuleValue
    if struct.unpack_from("<I", data, text_off + (retry_pc - text_addr))[0] != 0xAA1403E1:
        raise RuntimeError(f"Unexpected instruction at retry anchor 0x{retry_pc:x} (expected mov x1, x20)")

    # 在 bl GetModuleValue 之后查找 IsJSObject 检查的 `b.lo <ret_pc>` (cond == 3)
    patch_pc = None
    ret_pc = None
    for off in range(4, 0x50, 4):
        pc = bl_pc + off
        insn = struct.unpack_from("<I", data, text_off + (pc - text_addr))[0]
        if (insn & 0xFF00001F) == 0x54000003:  # b.lo <imm19>
            imm19 = (insn >> 5) & 0x7FFFF
            if imm19 & 0x40000:
                imm19 -= 0x80000
            ret_pc = pc + imm19 * 4
            patch_pc = pc + 4
            break
    if patch_pc is None or ret_pc is None:
        raise RuntimeError(f"Could not locate `b.lo <ret>` after bl GetModuleValue at 0x{bl_pc:x}")

    # 校验前置 `b.ne patch_pc` 确实跳到 patch_pc，确认没有隐藏跳入点
    bne_insn = struct.unpack_from("<I", data, text_off + (bl_pc + 20 - text_addr))[0]
    if (bne_insn & 0xFF00001F) != 0x54000001:
        raise RuntimeError(f"Unexpected non-heap-object branch at 0x{bl_pc + 20:x}: 0x{bne_insn:08x}")
    bne_imm19 = (bne_insn >> 5) & 0x7FFFF
    if bne_imm19 & 0x40000:
        bne_imm19 -= 0x80000
    if (bl_pc + 20) + bne_imm19 * 4 != patch_pc:
        raise RuntimeError("Non-heap-object branch target does not match patch_pc")

    # 构造 14 条 ARM64 指令（56 字节，远小于原 372B WARN 日志分支）：
    #   [0]  cbz  x22, +13          ; -> [13] fail (b ret_pc)
    #   [1]  ldr  x8, [x22]         ; x8 = SourceTextModule*
    #   [2]  ldr  w9, [x8, #0xa0]   ; bitfield: status[2:0], ModuleTypes[6:3]
    #   [3]  and  w10, w9, #0x7     ; w10 = status
    #   [4]  cmp  w10, #0x6         ; status == EVALUATED (6)?
    #   [5]  b.eq +8                ; 已评估则绝不重试 -> [13] fail
    #   [6]  ubfx w2, w9, #3, #4    ; w2 = ModuleTypes
    #   [7]  mov  x0, x20           ; x0 = JSThread*
    #   [8]  mov  x1, x22           ; x1 = JSHandle<SourceTextModule>
    #   [9]  bl   EvaluateNativeModule
    #   [10] cbz  w0, +3            ; 加载失败 -> [13] fail
    #   [11] ldr  x0, [x22]         ; GC 安全重读 SourceTextModule*
    #   [12] b    retry_pc          ; 重跑 GetModuleValue(0) 返回真 NAPI exports
    #   [13] b    ret_pc            ; 原样返回
    bl_eval_pc = patch_pc + 9 * 4
    b_retry_pc = patch_pc + 12 * 4
    b_ret_pc = patch_pc + 13 * 4

    insns = [
        encode_cbz_x(22, 13),                                    # cbz  x22, +13
        0xF94002C8,                                              # ldr  x8, [x22]
        0xB940A109,                                              # ldr  w9, [x8, #0xa0]
        0x1200092A,                                              # and  w10, w9, #0x7
        0x7100195F,                                              # cmp  w10, #0x6
        encode_b_cond(0, 8),                                     # b.eq +8
        0x53031922,                                              # ubfx w2, w9, #3, #4
        0xAA1403E0,                                              # mov  x0, x20
        0xAA1603E1,                                              # mov  x1, x22
        encode_bl_imm26((eval_native_addr - bl_eval_pc) // 4),   # bl   EvaluateNativeModule
        encode_cbz_w(0, 3),                                      # cbz  w0, +3
        0xF94002C0,                                              # ldr  x0, [x22]
        encode_b_imm26((retry_pc - b_retry_pc) // 4),            # b    retry_pc
        encode_b_imm26((ret_pc - b_ret_pc) // 4),                # b    ret_pc
    ]
    return patch_pc, insns


def locate_path_helper_fatal_site(
    data: bytes,
    text_addr: int,
    text_off: int,
    fn_addr: int,
    fn_label: str,
) -> Tuple[int, int]:
    """
    在 PathHelper::GetStrippedModuleName / GetInternalModulePrefix 内动态定位：
      `cmp w8, #0x6; ccmp x9, #0, #4, ls; b.ne <fatal_abort>; mov x8, #-1`
    返回 (bne_pc, orig_bne_insn)。
    """
    for off in range(0, 0x100, 4):
        pc = fn_addr + off
        o = text_off + (pc - text_addr)
        i0, i1, i2, i3 = struct.unpack_from("<4I", data, o)
        # cmp w8, #6 (0x7100191f), ccmp (0xfa409924), b.ne (0x54....01), mov x8, #-1 (0x92800008)
        if i0 == 0x7100191F and (i2 & 0xFF00001F) == 0x54000001 and i3 == 0x92800008:
            return pc + 8, i2
    raise RuntimeError(f"Could not locate FATAL b.ne site inside {fn_label} (0x{fn_addr:x})")


def patch_dylib(src: Path, dst: Path) -> int:
    if not src.is_file():
        raise FileNotFoundError(f"Source libark_jsruntime.dylib not found: {src}")
    if src.resolve() == dst.resolve():
        raise ValueError("Refusing to patch SDK libark_jsruntime.dylib in-place")

    syms = load_text_symbols(src)
    lazy_addr = find_unique_symbol(syms, ("JSPandaFileExecutor", "LazyExecuteModule"), src)
    get_exports_addr = find_unique_symbol(syms, ("ModuleValueAccessor", "GetNativeOrCjsExports"), src)
    get_mod_val_addr = find_unique_symbol(syms, ("SourceTextModule", "GetModuleValue", "Eib"), src)
    eval_native_addr = find_unique_symbol(syms, ("SourceTextModule", "EvaluateNativeModule"), src)
    stripped_fn_addr = find_unique_symbol(syms, ("PathHelper", "GetStrippedModuleName"), src)
    prefix_fn_addr = find_unique_symbol(syms, ("PathHelper", "GetInternalModulePrefix"), src)

    text_addr, text_size, text_off = find_text_section(src)
    buf = bytearray(src.read_bytes())

    # Patch 1: 7x LazyExecuteModule FATAL/abort bypass
    sites = scan_call_sites(buf, text_addr, text_size, text_off, lazy_addr)
    if not sites:
        raise RuntimeError(f"No `bl LazyExecuteModule` (0x{lazy_addr:x}) call sites found in {src}")

    patched = 0
    for bl_pc in sites:
        cbz_pc = bl_pc + 4
        cbz_off = text_off + (cbz_pc - text_addr)
        insn = struct.unpack_from("<I", buf, cbz_off)[0]
        imm19 = decode_cbz_w1_imm19(insn)
        b_insn = encode_b_imm26(imm19)
        struct.pack_into("<I", buf, cbz_off, b_insn)
        patched += 1
        print(
            f"[patch_ark_jsruntime] 0x{cbz_pc:x}: cbz w1, +0x{imm19 * 4:x} (0x{insn:08x})"
            f" -> b +0x{imm19 * 4:x} (0x{b_insn:08x})"
        )

    # Patch 2: GetNativeOrCjsExports lazy EvaluateNativeModule fallback
    ne_patch_pc, ne_insns = locate_native_exports_patch_site(
        buf, text_addr, text_off, get_exports_addr, get_mod_val_addr, eval_native_addr
    )
    ne_off = text_off + (ne_patch_pc - text_addr)
    for i, insn in enumerate(ne_insns):
        struct.pack_into("<I", buf, ne_off + i * 4, insn)
    print(
        f"[patch_ark_jsruntime] 0x{ne_patch_pc:x}: installed {len(ne_insns)}-insn lazy EvaluateNativeModule"
        f" fallback (-> 0x{eval_native_addr:x})"
    )

    # Patch 3: GetStrippedModuleName bare .so FATAL/abort bypass -> nop (returns bare string intact)
    sn_pc, sn_orig = locate_path_helper_fatal_site(buf, text_addr, text_off, stripped_fn_addr, "GetStrippedModuleName")
    struct.pack_into("<I", buf, text_off + (sn_pc - text_addr), 0xD503201F)
    print(f"[patch_ark_jsruntime] 0x{sn_pc:x}: GetStrippedModuleName b.ne fatal (0x{sn_orig:08x}) -> nop (0xd503201f)")

    # Patch 4: GetInternalModulePrefix bare .so FATAL/abort bypass -> nop; mov x8, #1 (returns empty prefix "")
    pf_pc, pf_orig = locate_path_helper_fatal_site(buf, text_addr, text_off, prefix_fn_addr, "GetInternalModulePrefix")
    struct.pack_into("<2I", buf, text_off + (pf_pc - text_addr), 0xD503201F, 0xD2800028)
    print(
        f"[patch_ark_jsruntime] 0x{pf_pc:x}: GetInternalModulePrefix b.ne fatal (0x{pf_orig:08x})"
        f" -> nop; mov x8, #1 (0xd503201f, 0xd2800028)"
    )

    dst.parent.mkdir(parents=True, exist_ok=True)
    tmp = dst.with_suffix(".dylib.tmp")
    tmp.write_bytes(buf)
    tmp.chmod(0o755)
    shutil.move(str(tmp), str(dst))
    subprocess.check_call(["codesign", "--force", "--sign", "-", str(dst)])
    print(
        f"[patch_ark_jsruntime] OK: patched {patched} LazyExecute + 1 GetNativeOrCjsExports"
        f" + 2 PathHelper(Unknown format) -> {dst}"
    )
    return patched


def verify_dylib(src: Path, dst: Path) -> None:
    if not dst.is_file():
        raise FileNotFoundError(f"Patched dylib missing: {dst}")
    syms = load_text_symbols(src)
    lazy_addr = find_unique_symbol(syms, ("JSPandaFileExecutor", "LazyExecuteModule"), src)
    get_exports_addr = find_unique_symbol(syms, ("ModuleValueAccessor", "GetNativeOrCjsExports"), src)
    get_mod_val_addr = find_unique_symbol(syms, ("SourceTextModule", "GetModuleValue", "Eib"), src)
    eval_native_addr = find_unique_symbol(syms, ("SourceTextModule", "EvaluateNativeModule"), src)
    stripped_fn_addr = find_unique_symbol(syms, ("PathHelper", "GetStrippedModuleName"), src)
    prefix_fn_addr = find_unique_symbol(syms, ("PathHelper", "GetInternalModulePrefix"), src)

    text_addr, text_size, text_off = find_text_section(src)
    src_data = src.read_bytes()
    dst_data = dst.read_bytes()
    sites = scan_call_sites(src_data, text_addr, text_size, text_off, lazy_addr)
    if not sites:
        raise RuntimeError("No LazyExecuteModule call sites found in source")

    for bl_pc in sites:
        cbz_off = text_off + (bl_pc + 4 - text_addr)
        src_insn = struct.unpack_from("<I", src_data, cbz_off)[0]
        dst_insn = struct.unpack_from("<I", dst_data, cbz_off)[0]
        expected = encode_b_imm26(decode_cbz_w1_imm19(src_insn))
        if dst_insn != expected:
            raise RuntimeError(
                f"Patch verification failed at 0x{bl_pc + 4:x}: got 0x{dst_insn:08x}, expected 0x{expected:08x}"
            )

    ne_patch_pc, ne_insns = locate_native_exports_patch_site(
        src_data, text_addr, text_off, get_exports_addr, get_mod_val_addr, eval_native_addr
    )
    ne_off = text_off + (ne_patch_pc - text_addr)
    for i, exp in enumerate(ne_insns):
        got = struct.unpack_from("<I", dst_data, ne_off + i * 4)[0]
        if got != exp:
            raise RuntimeError(
                f"GetNativeOrCjsExports patch mismatch at +0x{i * 4:x}: got 0x{got:08x}, expected 0x{exp:08x}"
            )

    sn_pc, _ = locate_path_helper_fatal_site(src_data, text_addr, text_off, stripped_fn_addr, "GetStrippedModuleName")
    got_sn = struct.unpack_from("<I", dst_data, text_off + (sn_pc - text_addr))[0]
    if got_sn != 0xD503201F:
        raise RuntimeError(f"GetStrippedModuleName patch mismatch at 0x{sn_pc:x}: got 0x{got_sn:08x}, expected nop")

    pf_pc, _ = locate_path_helper_fatal_site(src_data, text_addr, text_off, prefix_fn_addr, "GetInternalModulePrefix")
    got_pf0, got_pf1 = struct.unpack_from("<2I", dst_data, text_off + (pf_pc - text_addr))
    if (got_pf0, got_pf1) != (0xD503201F, 0xD2800028):
        raise RuntimeError(
            f"GetInternalModulePrefix patch mismatch at 0x{pf_pc:x}: got (0x{got_pf0:08x}, 0x{got_pf1:08x})"
        )

    subprocess.check_call(["codesign", "-v", str(dst)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    print(
        f"[patch_ark_jsruntime] VERIFIED: {len(sites)}/{len(sites)} LazyExecuteModule + 1/1 GetNativeOrCjsExports"
        f" + 2/2 PathHelper sites patched + signed ({dst})"
    )


def main() -> int:
    ap = argparse.ArgumentParser(description="Create local patched libark_jsruntime.dylib from standalone runtime")
    ap.add_argument("--src", type=Path, default=None, help="Source standalone runtime libark_jsruntime.dylib")
    ap.add_argument("--dst", type=Path, required=True, help="Output local patched libark_jsruntime.dylib")
    ap.add_argument("--verify", action="store_true", help="Verify existing patched dylib against source")
    args = ap.parse_args()
    src = args.src if args.src is not None else default_runtime_ark()

    if args.verify:
        verify_dylib(src, args.dst)
    else:
        patch_dylib(src, args.dst)
    return 0


if __name__ == "__main__":
    sys.exit(main())
