#!/usr/bin/env python3
"""
实测拉起真实商业 HarmonyOS HAP：
  1. Tier 0.5: 华为计算器 (work/apps/com.huawei.hmos.calculator/Calculator.hap)
     - 挂载 polyfills + libhapsim_bridge.dylib (Release Inspector 修复)
     - 抓首帧截图，拉取商业 Release 包完整 ArkUI 控件树，自动定位按键并点击计算，保存交互后截图
  2. Tier 1: 拼多多 (work/apps/com.xunmeng.pinduoduo.hos/entry.hap)
     - 挂载 63 个真 OHOS ARM64 ELF .so 目录 + polyfills + libhapsim_bridge.dylib
     - 记录生命周期、已拦截加载的真 ELF .so、首帧/Inspector 与缺失符号诊断日志
"""

from __future__ import annotations

import json
import sys
import time
from pathlib import Path

from previewer_runtime import (
    PreviewerRuntime,
    find_inspector_nodes,
    parse_rect_bounds,
    parse_rect_center,
)

REPO_ROOT = Path(str(Path(__file__).resolve().parents[2]))
ART_DIR = Path("/tmp/hapsim-artifacts")


def collect_texts_and_buttons(tree: dict) -> list[dict]:
    items = []

    def walk(node):
        if isinstance(node, dict):
            attrs = node.get("$attrs", {}) or {}
            t = node.get("$type", "")
            rect = node.get("$rect", "")
            txt = str(
                attrs.get("content", "")
                or attrs.get("text", "")
                or attrs.get("label", "")
                or attrs.get("value", "")
                or attrs.get("accessibilityText", "")
            )
            nid = str(attrs.get("id", ""))
            if txt or nid or t in ("Button", "Text", "Image"):
                items.append({"type": t, "id": nid, "text": txt, "rect": rect})
            for ch in node.get("$children", []) or []:
                walk(ch)
        elif isinstance(node, list):
            for ch in node:
                walk(ch)

    walk(tree)
    return items


def test_calculator() -> dict:
    hap = REPO_ROOT / "work/apps/com.huawei.hmos.calculator/Calculator.hap"
    print(f"\n================ Tier 0.5: Huawei Calculator ({hap.name}) ================")
    res = {"app": "com.huawei.hmos.calculator", "ok": False}

    with PreviewerRuntime() as rt:
        # 华为真机 3x 分辨率：逻辑 1080x2340，输出压缩 412x892，dpi=480 (3x)
        rt.start(
            hap,
            width=1080,
            height=2340,
            compress_width=412,
            compress_height=892,
            dpi=480,
            fix_release_inspector=True,
            use_polyfills=True,
            timeout=25.0,
        )
        time.sleep(1.5)
        jpg, fw, fh = rt.get_latest_jpeg()
        res["frameCount"] = rt.frame_count
        res["frameSize"] = [fw, fh]
        res["jpegBytes"] = len(jpg) if jpg else 0
        print(f"  [frame] frames={rt.frame_count} size={fw}x{fh} jpeg={res['jpegBytes']}B")

        if jpg:
            p1 = ART_DIR / "real_calculator_first_frame.png"
            rt.save_screenshot_png(p1)
            res["before_png"] = str(p1)
            print(f"  [screenshot] {p1}")

        # 测试商业 Release HAP 的 Inspector 修复！
        tree = rt.get_inspector_tree(timeout=6.0)
        tree_str = json.dumps(tree, ensure_ascii=False) if tree else ""
        has_children = isinstance(tree, dict) and bool(tree.get("$children"))
        res["inspectorBytes"] = len(tree_str)
        res["inspectorHasChildren"] = has_children
        print(f"  [inspector] has_$children={has_children} len={len(tree_str)}B")

        if has_children:
            items = collect_texts_and_buttons(tree)
            res["nodeCount"] = len(items)
            print(f"  [inspector] collected {len(items)} UI nodes; sample:")
            for it in items[:25]:
                print(f"    {it['type']:12s} id={it['id']:22s} text={it['text']!r:16s} rect={it['rect']}")

            # 找数字 7、8 或其他按键尝试点击计算（注意坐标是逻辑像素还是压缩像素？Inspector $rect 是原始像素 1080x2340！）
            # 实测按键点击：找到带有文本 '7', '8', '9', '+' 或按钮
            def find_btn_center(label_cands: list[str]) -> tuple[float, float] | None:
                for it in items:
                    if it["text"] in label_cands or it["id"] in label_cands:
                        c = parse_rect_center(it["rect"])
                        if c and c[0] > 0 and c[1] > 0:
                            return c
                return None

            # 通过修复后的 Release Inspector 树精确定位按键并计算 7 × 6 = 42
            c7 = find_btn_center(["7", "keyCode_7"])
            cmul = find_btn_center(["乘", "×", "keyCode_14"])
            c6 = find_btn_center(["6", "keyCode_6"])
            ceq = find_btn_center(["等于", "=", "＝", "keyCode_18", "keyCode_19", "keyCode_20"])
            if not ceq:
                for it in items:
                    if "等" in it["text"] or "equal" in it["id"].lower() or it["id"] == "keyCode_18":
                        ceq = parse_rect_center(it["rect"])
                        break
            print(f"  [buttons] 7={c7}, x={cmul}, 6={c6}, =={ceq}")

            tapped = []
            prev_f = rt.frame_count
            for name, pt in [("7", c7), ("×", cmul), ("6", c6), ("=", ceq)]:
                if pt:
                    rt.tap(pt[0], pt[1], hold_ms=50)
                    tapped.append((name, pt))
                    time.sleep(0.3)
            time.sleep(0.8)
            res["tapped"] = tapped
            res["framesAfterTap"] = rt.frame_count
            print(f"  [after tap] tapped={len(tapped)} frames {prev_f} -> {rt.frame_count}")

            tree2 = rt.get_inspector_tree(timeout=5.0)
            exp_text = ""
            if isinstance(tree2, dict) and tree2.get("$children"):
                items2 = collect_texts_and_buttons(tree2)
                for it in items2:
                    if it["id"] == "id_global_exp":
                        exp_text = it["text"]
                        break
                texts2 = [it["text"] for it in items2 if it["text"]]
                res["expressionText"] = exp_text
                res["textsAfterTap"] = texts2[:20]
                print(f"  [after tap] id_global_exp={exp_text!r}, visible texts: {texts2[:20]}")

            p2 = ART_DIR / "real_calculator_after_tap.png"
            rt.save_screenshot_png(p2)
            res["after_png"] = str(p2)
            print(f"  [screenshot] {p2}")

        exp_val = res.get("expressionText", "")
        res["ok"] = bool(jpg and has_children and (exp_val == "42" or ("7" in exp_val and "6" in exp_val)))
        bridge_logs = [l for l in rt.get_logs(400) if any(k in l for k in ["hapsim-bridge", "hapsim-polyfill", "ERROR", "Error", "TypeError"])]
        print("  --- Key Logs (tail 15) ---")
        for l in bridge_logs[-15:]:
            print("   ", l[:220])
    return res


def test_pinduoduo() -> dict:
    hap = REPO_ROOT / "work/apps/com.xunmeng.pinduoduo.hos/entry.hap"
    print(f"\n================ Tier 1: Pinduoduo ({hap}) ================")
    res = {"app": "com.xunmeng.pinduoduo.hos", "ok": False}

    with PreviewerRuntime() as rt:
        try:
            rt.start(
                hap,
                width=1080,
                height=2340,
                compress_width=412,
                compress_height=892,
                dpi=480,
                fix_release_inspector=True,
                use_polyfills=True,
                bridge_verbose=True,
                timeout=18.0,
            )
        except Exception as e:
            res["start_error"] = str(e)
            print(f"  [start_error] {e}")

        time.sleep(3.0)
        jpg, fw, fh = rt.get_latest_jpeg()
        res["running"] = rt.is_running()
        res["frameCount"] = rt.frame_count
        res["frameSize"] = [fw, fh]
        res["jpegBytes"] = len(jpg) if jpg else 0
        print(f"  [status] running={res['running']} frames={res['frameCount']} size={fw}x{fh} jpeg={res['jpegBytes']}B")

        if jpg:
            p1 = ART_DIR / "real_pdd_first_frame.png"
            rt.save_screenshot_png(p1)
            res["png"] = str(p1)
            print(f"  [screenshot] {p1}")

        if rt.is_running():
            try:
                tree = rt.get_inspector_tree(timeout=5.0)
                tree_str = json.dumps(tree, ensure_ascii=False) if tree else ""
                res["inspectorBytes"] = len(tree_str)
                res["inspectorHasChildren"] = isinstance(tree, dict) and bool(tree.get("$children"))
                print(f"  [inspector] has_$children={res['inspectorHasChildren']} len={len(tree_str)}B")
            except Exception as e:
                print(f"  [inspector err] {e}")

        all_logs = rt.get_logs(1500)
        elf_logs = [l for l in all_logs if "hapsim-bridge" in l or "ohos_elf" in l or "ELF " in l]
        missing_logs = [l for l in all_logs if "[MISSING]" in l or "Cannot find module" in l or "TypeError" in l or "ReferenceError" in l or "Error" in l or "FATAL" in l or "Signal" in l]
        js_logs = [l for l in all_logs if "JSAPP" in l or "Ability" in l or "LoadNativeModule" in l]

        print(f"\n  --- ELF Bridge Logs ({len(elf_logs)}) ---")
        for l in elf_logs[:35]:
            print("   ", l[:240])
        print(f"\n  --- JS / Ability / NativeModule Logs (tail 25 of {len(js_logs)}) ---")
        for l in js_logs[-25:]:
            print("   ", l[:240])
        print(f"\n  --- Errors / Missing APIs (tail 30 of {len(missing_logs)}) ---")
        for l in missing_logs[-30:]:
            print("   ", l[:240])

        res["elfLogCount"] = len(elf_logs)
        res["ok"] = bool(jpg)
    return res


def main() -> int:
    which = sys.argv[1] if len(sys.argv) > 1 else "all"
    out = {}
    if which in ("all", "calc"):
        out["calculator"] = test_calculator()
    if which in ("all", "pdd"):
        out["pinduoduo"] = test_pinduoduo()
    print("\n================ SUMMARY ================")
    print(json.dumps(out, indent=2, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
