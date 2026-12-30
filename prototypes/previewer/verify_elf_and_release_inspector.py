#!/usr/bin/env python3
"""
端到端验证：
1. 构建纯 Release（零 .debugLine() 注解）Stage HAP，内嵌 3 个真实未修改 OHOS ARM64 ELF .so：
   - 京东真包 libh3aoi.so (+ 1.26MB libc++_shared.so)
   - 小红书真包 libwaanalytics.so (4KB/16KB 页冲突自动迁出)
   - 交叉编译 C++17 libfixture_napi.so (raw svc #0 / mrs / TLS / C++ STL / rawfile / HiLog)
2. 对比实测：
   - HAPSIM_FIX_RELEASE_INSPECTOR=0 时，Release HAP 的 inspector 返回空树（无 $children）
   - HAPSIM_FIX_RELEASE_INSPECTOR=1 时，libhapsim_bridge.dylib 自动修复 Release Inspector，
     返回完整控件树，且所有真 ELF .so 在真实开源 ArkUI 进程内运行并把计算结果渲染到屏幕上，
     再通过修复后的 Inspector 树自动定位按钮坐标并点击验证 Clicks: 0 -> 1。
"""

from __future__ import annotations

import json
import os
import shutil
import struct
import subprocess
import sys
import time
import zipfile
import zlib
from pathlib import Path

from previewer_runtime import (
    PreviewerRuntime,
    find_inspector_nodes,
    parse_rect_center,
)

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
ES2ABC = Path(os.environ.get("HAPSIM_ES2ABC", str(REPO_ROOT / "work/tools/es2abc")))
RESTOOL = Path(os.environ.get("HAPSIM_RESTOOL", str(REPO_ROOT / "work/tools/restool")))
ELF_BUILD = REPO_ROOT / "native/elf/build"

WORK_ROOT = Path(__file__).resolve().parent / "elf_release_stage"
SRC = WORK_ROOT / "src"
DIST = WORK_ROOT / "dist"
TMP = WORK_ROOT / ".build_tmp"
HAP_PATH = DIST / "elf_release_stage.hap"

BUNDLE_NAME = "com.hapsim.elfdemo"
MODULE_NAME = "entry"


def make_png(width: int, height: int, rgba: tuple[int, int, int, int]) -> bytes:
    def chunk(tag: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(tag + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)

    raw = b"".join(b"\x00" + bytes(rgba) * width for _ in range(height))
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", ihdr)
        + chunk(b"IDAT", zlib.compress(raw))
        + chunk(b"IEND", b"")
    )


def build_elf_release_hap() -> Path:
    if SRC.exists():
        shutil.rmtree(SRC)
    if DIST.exists():
        shutil.rmtree(DIST)
    if TMP.exists():
        shutil.rmtree(TMP)

    for d in [
        SRC / "resources/base/element",
        SRC / "resources/base/media",
        SRC / "resources/base/profile",
        SRC / "resources/rawfile",
        SRC / "ets/entryability",
        SRC / "ets/pages",
    ]:
        d.mkdir(parents=True, exist_ok=True)

    (SRC / "resources/base/element/string.json").write_text(json.dumps({
        "string": [
            {"name": "app_name", "value": "HapSim ELF Release"},
            {"name": "module_desc", "value": "Real OHOS ELF + Release Inspector test"},
            {"name": "EntryAbility_desc", "value": "EntryAbility"},
            {"name": "EntryAbility_label", "value": "HapSimELF"},
        ]
    }, indent=2))
    (SRC / "resources/base/element/color.json").write_text(json.dumps({
        "color": [{"name": "start_window_background", "value": "#0B1120"}]
    }, indent=2))
    (SRC / "resources/base/profile/main_pages.json").write_text(json.dumps({
        "src": ["pages/Index"]
    }, indent=2))
    (SRC / "resources/base/media/app_icon.png").write_bytes(make_png(64, 64, (14, 165, 233, 255)))
    (SRC / "resources/base/media/startIcon.png").write_bytes(make_png(64, 64, (14, 165, 233, 255)))
    (SRC / "resources/rawfile/hello.txt").write_text("HarmonyOS-Rawfile-OK-2026")

    module_json = {
        "app": {
            "bundleName": BUNDLE_NAME,
            "vendor": "hapsim",
            "versionCode": 1000000,
            "versionName": "1.0.0",
            "icon": "$media:app_icon",
            "label": "$string:app_name",
            "minAPIVersion": 12,
            "targetAPIVersion": 20,
            "apiReleaseType": "Release",
            "compileSdkVersion": "6.0.0.47",
            "compileSdkType": "OpenHarmony",
            "bundleType": "app",
            "debug": False,
        },
        "module": {
            "name": MODULE_NAME,
            "type": "entry",
            "compileMode": "esmodule",
            "description": "$string:module_desc",
            "mainElement": "EntryAbility",
            "deviceTypes": ["phone", "tablet", "default"],
            "deliveryWithInstall": True,
            "installationFree": False,
            "pages": "$profile:main_pages",
            "virtualMachine": "ark13.0.1.0",
            "abilities": [{
                "name": "EntryAbility",
                "srcEntry": "./ets/entryability/EntryAbility.ets",
                "description": "$string:EntryAbility_desc",
                "icon": "$media:app_icon",
                "label": "$string:EntryAbility_label",
                "startWindowIcon": "$media:startIcon",
                "startWindowBackground": "$color:start_window_background",
                "exported": True,
                "skills": [{"entities": ["entity.system.home"], "actions": ["action.system.home"]}],
            }],
        },
    }
    (SRC / "module.json").write_text(json.dumps(module_json, indent=2))

    (SRC / "ets/entryability/EntryAbility.js").write_text("""\
import UIAbility from '@ohos:app.ability.UIAbility';
export default class EntryAbility extends UIAbility {
  onCreate() {
    console.info('[HapSimELF] EntryAbility.onCreate (Release mode, no debugLine)');
  }
  onWindowStageCreate(windowStage) {
    windowStage.loadContent('pages/Index', (err) => {
      if (err && err.code) {
        console.error('[HapSimELF] loadContent err: ' + JSON.stringify(err));
      } else {
        console.info('[HapSimELF] loadContent pages/Index OK');
      }
    });
  }
}
""")

    # 关键：全程 ZERO .debugLine(...) 注解！完全还原商业 Release HAP！
    (SRC / "ets/pages/Index.js").write_text("""\
if (!("finalizeConstruction" in ViewPU.prototype)) {
  Reflect.set(ViewPU.prototype, "finalizeConstruction", () => {});
}

function runRealElfTests() {
  const out = {
    jd: "JD:SKIP",
    xhs: "XHS:SKIP",
    fx: "FX:SKIP",
    loader: "LOADER:SKIP",
  };
  try {
    const ld = globalThis.requireNapi('hapsim_loader', false);
    if (ld && typeof ld.loadAbcModule === 'function' && typeof ld.loadModule === 'function') {
      out.loader = 'LOADER:OK';
    } else {
      out.loader = 'LOADER:FAIL';
    }
  } catch (e) {
    out.loader = 'LOADER:ERR:' + String(e);
  }
  try {
    const h3 = globalThis.requireNapi('h3aoi', true);
    if (h3 && typeof h3.latLngToCell === 'function') {
      const cell = h3.latLngToCell(39.9042, 116.4074, 7);
      const disk = (typeof h3.gridDisk === 'function') ? h3.gridDisk(cell, 1) : [];
      out.jd = 'JD h3aoi: cell=' + String(cell) + ' disk=' + (Array.isArray(disk) ? disk.length : -1);
    } else {
      out.jd = 'JD h3aoi: LOAD_FAIL';
    }
  } catch (e) {
    out.jd = 'JD ERR:' + String(e);
  }
  try {
    const wa = globalThis.requireNapi('waanalytics', true);
    if (wa && typeof wa.add === 'function') {
      out.xhs = 'XHS waanalytics: add(123,456)=' + wa.add(123, 456);
    } else {
      out.xhs = 'XHS waanalytics: LOAD_FAIL';
    }
  } catch (e) {
    out.xhs = 'XHS ERR:' + String(e);
  }
  try {
    const fx = globalThis.requireNapi('fixture_napi', true);
    if (fx && typeof fx.add === 'function') {
      const sum = fx.add(19.5, 22.5);
      const gr = fx.greet('HarmonyOS');
      const raw = fx.readRaw('hello.txt');
      const mask = fx.runSelfTests();
      out.fx = 'ELF fixture: ' + sum + ' | ' + gr + ' | ' + raw + ' | mask=0x' + mask.toString(16);
    } else {
      out.fx = 'ELF fixture: LOAD_FAIL';
    }
  } catch (e) {
    out.fx = 'FX ERR:' + String(e);
  }
  console.info('[HapSimELF] RESULTS: ' + JSON.stringify(out));
  return out;
}

class Index extends ViewPU {
  constructor(parent, params, __localStorage, elmtId = -1, paramsLambda = undefined, extraInfo) {
    super(parent, __localStorage, elmtId, extraInfo);
    if (typeof paramsLambda === "function") this.paramsGenerator_ = paramsLambda;
    const res = runRealElfTests();
    this.__count = new ObservedPropertySimplePU(0, this, "count");
    this.__jdRes = new ObservedPropertySimplePU(res.jd, this, "jdRes");
    this.__xhsRes = new ObservedPropertySimplePU(res.xhs, this, "xhsRes");
    this.__fxRes = new ObservedPropertySimplePU(res.fx, this, "fxRes");
    this.setInitiallyProvidedValue(params);
    this.finalizeConstruction();
  }
  setInitiallyProvidedValue(params) {}
  updateStateVars(params) {}
  purgeVariableDependenciesOnElmtId(rmElmtId) {
    this.__count.purgeDependencyOnElmtId(rmElmtId);
    this.__jdRes.purgeDependencyOnElmtId(rmElmtId);
    this.__xhsRes.purgeDependencyOnElmtId(rmElmtId);
    this.__fxRes.purgeDependencyOnElmtId(rmElmtId);
  }
  aboutToBeDeleted() {
    this.__count.aboutToBeDeleted();
    this.__jdRes.aboutToBeDeleted();
    this.__xhsRes.aboutToBeDeleted();
    this.__fxRes.aboutToBeDeleted();
    SubscriberManager.Get().delete(this.id__());
    this.aboutToBeDeletedInternal();
  }
  get count() { return this.__count.get(); }
  set count(v) { this.__count.set(v); }
  get jdRes() { return this.__jdRes.get(); }
  set jdRes(v) { this.__jdRes.set(v); }
  get xhsRes() { return this.__xhsRes.get(); }
  set xhsRes(v) { this.__xhsRes.set(v); }
  get fxRes() { return this.__fxRes.get(); }
  set fxRes(v) { this.__fxRes.set(v); }

  initialRender() {
    this.observeComponentCreation2((elmtId, isInitialRender) => {
      Column.create();
      Column.width('100%');
      Column.height('100%');
      Column.backgroundColor('#0B1120');
      Column.justifyContent(FlexAlign.Center);
      Column.alignItems(HorizontalAlign.Center);
      Column.padding(16);
      Column.id('root_column');
    }, Column);

    this.observeComponentCreation2((elmtId, isInitialRender) => {
      Text.create('HAPSIM Real OHOS ELF + Release');
      Text.fontSize(17);
      Text.fontWeight(FontWeight.Bold);
      Text.fontColor('#38BDF8');
      Text.margin({ bottom: 14 });
      Text.id('title_text');
    }, Text);
    Text.pop();

    this.observeComponentCreation2((elmtId, isInitialRender) => {
      Text.create(this.jdRes);
      Text.fontSize(11);
      Text.fontColor('#FACC15');
      Text.margin({ bottom: 8 });
      Text.id('jd_result');
    }, Text);
    Text.pop();

    this.observeComponentCreation2((elmtId, isInitialRender) => {
      Text.create(this.xhsRes);
      Text.fontSize(12);
      Text.fontColor('#FB7185');
      Text.margin({ bottom: 8 });
      Text.id('xhs_result');
    }, Text);
    Text.pop();

    this.observeComponentCreation2((elmtId, isInitialRender) => {
      Text.create(this.fxRes);
      Text.fontSize(10);
      Text.fontColor('#4ADE80');
      Text.margin({ bottom: 16 });
      Text.id('fx_result');
    }, Text);
    Text.pop();

    this.observeComponentCreation2((elmtId, isInitialRender) => {
      Text.create('Clicks: ' + this.count);
      Text.fontSize(22);
      Text.fontWeight(FontWeight.Bold);
      Text.fontColor('#F8FAFC');
      Text.margin({ bottom: 16 });
      Text.id('counter_text');
    }, Text);
    Text.pop();

    this.observeComponentCreation2((elmtId, isInitialRender) => {
      Button.createWithLabel('Tap Release UI');
      Button.width(170);
      Button.height(48);
      Button.fontSize(15);
      Button.fontColor('#FFFFFF');
      Button.backgroundColor('#2563EB');
      Button.borderRadius(10);
      Button.id('tap_button');
      Button.onClick(() => {
        this.count = this.count + 1;
        console.info('[HapSimELF] Button clicked! count=' + this.count);
      });
    }, Button);
    Button.pop();

    Column.pop();
  }
  rerender() { this.updateDirtyElements(); }
}

loadDocument(new Index(undefined, {}, undefined, -1, () => {}, { page: "entry/src/main/ets/pages/Index.ets", line: 1, col: 1 }));
""")

    DIST.mkdir(parents=True)
    TMP.mkdir(parents=True)
    (DIST / "ets").mkdir(parents=True)
    (DIST / "libs/arm64-v8a").mkdir(parents=True)

    # 1. restool
    res_out = TMP / "res_out"
    res_out.mkdir(parents=True)
    subprocess.check_call([
        str(RESTOOL), "-i", str(SRC), "-j", str(SRC / "module.json"),
        "-p", BUNDLE_NAME, "-o", str(res_out), "-r", str(res_out / "ResourceTable.txt"), "-f",
    ], stdout=subprocess.DEVNULL)
    shutil.copy2(res_out / "resources.index", DIST / "resources.index")
    shutil.copy2(res_out / "module.json", DIST / "module.json")
    shutil.copytree(SRC / "resources", DIST / "resources", dirs_exist_ok=True)

    # 2. es2abc
    files_info = TMP / "filesInfo.txt"
    files_info.write_text("\n".join([
        f"{SRC / 'ets/entryability/EntryAbility.js'};{BUNDLE_NAME}&{MODULE_NAME}/src/main/ets/entryability/EntryAbility&;esm;entry/src/main/ets/entryability/EntryAbility.ets;{MODULE_NAME}",
        f"{SRC / 'ets/pages/Index.js'};{BUNDLE_NAME}&{MODULE_NAME}/src/main/ets/pages/Index&;esm;entry/src/main/ets/pages/Index.ets;{MODULE_NAME}",
    ]) + "\n")
    subprocess.check_call([
        str(ES2ABC), f"@{files_info}", "--merge-abc", "--module",
        "--target-api-version=12", f"--output={DIST / 'ets/modules.abc'}",
    ])

    # 3. 打包真实未修改的 OHOS ARM64 ELF .so（全自包含，纯开源 zig 交叉编译 fixture + 真包提取）
    lib_dir = DIST / "libs/arm64-v8a"

    # 从真包提取 OHOS libc++_shared.so（零外部 SDK 依赖）
    extracted_libcxx = False
    for cand_pkg in sorted((REPO_ROOT / "work/apps").rglob("*.h*p")):
        try:
            with zipfile.ZipFile(cand_pkg, "r") as zf:
                if "libs/arm64-v8a/libc++_shared.so" in zf.namelist():
                    (lib_dir / "libc++_shared.so").write_bytes(zf.read("libs/arm64-v8a/libc++_shared.so"))
                    extracted_libcxx = True
                    break
        except Exception:
            continue
    assert extracted_libcxx, "Failed to extract libc++_shared.so from work/apps/*.hap"

    # 从京东真实 HAP 提取 libh3aoi.so（只读）
    jd_candidates = [
        REPO_ROOT / "work/apps/com.jd.hm.mall/entry.hap",
        Path("/tmp/hapsim_test_reharmony/data/bridge_cache/com.jd.hm.mall/entry.decrypted.signed.hap"),
    ]
    extracted_h3 = False
    for jd_hap in jd_candidates:
        if jd_hap.is_file():
            with zipfile.ZipFile(jd_hap, "r") as zf:
                if "libs/arm64-v8a/libh3aoi.so" in zf.namelist():
                    (lib_dir / "libh3aoi.so").write_bytes(zf.read("libs/arm64-v8a/libh3aoi.so"))
                    extracted_h3 = True
                    break
    assert extracted_h3, "Failed to extract real JD libh3aoi.so"

    # 从小红书真实 HSP 提取 libwaanalytics.so（只读）
    xhs_hsp = REPO_ROOT / "work/apps/com.xingin.xhs_hos/main.hsp"
    with zipfile.ZipFile(xhs_hsp, "r") as zf:
        (lib_dir / "libwaanalytics.so").write_bytes(zf.read("libs/arm64-v8a/libwaanalytics.so"))

    # 使用 native/elf 纯开源 zig c++ (-target aarch64-linux-musl) 产物 libfixture_napi.so
    fixture_so = ELF_BUILD / "libfixture_napi.so"
    if not fixture_so.is_file():
        subprocess.check_call(["make", "-C", str(REPO_ROOT / "native/elf"), "build/libfixture_napi.so"])
    shutil.copy2(fixture_so, lib_dir / "libfixture_napi.so")

    # 4. 打包成标准 .hap
    with zipfile.ZipFile(HAP_PATH, "w", zipfile.ZIP_DEFLATED) as zf:
        for f in sorted(DIST.rglob("*")):
            if f.is_file() and f != HAP_PATH:
                zf.write(f, f.relative_to(DIST))
    print(f"[build] built Release ELF HAP: {HAP_PATH} ({HAP_PATH.stat().st_size} bytes)")
    return HAP_PATH


def main() -> int:
    hap = build_elf_release_hap()
    art_dir = Path("/tmp/hapsim-artifacts")

    # ---- 对照测试：关闭 Release Inspector 修复，确认无 debugLine 时原生返回空树 ----
    print("\n=== Step 1: Control run (HAPSIM_FIX_RELEASE_INSPECTOR=0) ===")
    with PreviewerRuntime() as rt_off:
        rt_off.start(hap, fix_release_inspector=False, timeout=20.0)
        time.sleep(0.6)
        tree_off = rt_off.get_inspector_tree(timeout=5.0)
        has_children_off = isinstance(tree_off, dict) and bool(tree_off.get("$children"))
        print(f"  [control] fix=0 -> has_$children={has_children_off}, keys={list(tree_off.keys()) if isinstance(tree_off, dict) else type(tree_off)}")
        assert not has_children_off, f"Expected empty Release tree when fix=0, got: {str(tree_off)[:300]}"

    # ---- 主测：开启 Release Inspector 修复 + 3 个真实 OHOS ELF .so 端到端直通 ArkUI ----
    print("\n=== Step 2: Full E2E (Real OHOS ARM64 ELF .so -> ArkUI + Release Inspector Fix) ===")
    with PreviewerRuntime() as rt:
        rt.start(hap, fix_release_inspector=True, bridge_verbose=True, timeout=20.0)
        time.sleep(0.8)

        # 验证 ImageIO 毫秒级 BGRA 解码
        t0 = time.perf_counter()
        bgra, bw, bh = rt.get_latest_bgra()
        dt_ms = (time.perf_counter() - t0) * 1000.0
        assert bgra is not None and len(bgra) == bw * bh * 4 and bw == 360 and bh == 780, \
            f"Bad BGRA frame: {bw}x{bh} bytes={len(bgra) if bgra else 0}"
        print(f"  [frame] first frame {bw}x{bh}, ImageIO JPEG->BGRA in {dt_ms:.2f} ms ({len(bgra)} bytes)")

        before_png = art_dir / "elf_arkui_release_before.png"
        rt.save_screenshot_png(before_png)
        print(f"  [screenshot] saved {before_png}")

        # 1. 拉取修复后的 Release Inspector 树
        tree = rt.get_inspector_tree(timeout=5.0)
        tree_str = json.dumps(tree, ensure_ascii=False)
        print(f"  [inspector] fixed Release tree len={len(tree_str)} bytes")
        assert isinstance(tree, dict) and bool(tree.get("$children")), \
            f"Release Inspector fix failed! tree={tree_str[:400]}"

        # 2. 从 ArkUI 真实渲染节点断言 3 个真实 OHOS ARM64 ELF .so 的计算结果！
        jd_nodes = find_inspector_nodes(tree, node_id="jd_result")
        xhs_nodes = find_inspector_nodes(tree, node_id="xhs_result")
        fx_nodes = find_inspector_nodes(tree, node_id="fx_result")
        cnt_nodes = find_inspector_nodes(tree, node_id="counter_text")
        btn_nodes = find_inspector_nodes(tree, node_id="tap_button")

        jd_txt = jd_nodes[0]["$attrs"]["content"] if jd_nodes else ""
        xhs_txt = xhs_nodes[0]["$attrs"]["content"] if xhs_nodes else ""
        fx_txt = fx_nodes[0]["$attrs"]["content"] if fx_nodes else ""
        cnt_before = cnt_nodes[0]["$attrs"]["content"] if cnt_nodes else ""

        print(f"  [ELF->ArkUI] jd_result  = {jd_txt}")
        print(f"  [ELF->ArkUI] xhs_result = {xhs_txt}")
        print(f"  [ELF->ArkUI] fx_result  = {fx_txt}")
        print(f"  [UI->Tree]   counter    = {cnt_before}")

        assert "disk=7" in jd_txt and "cell=608859666989973503" in jd_txt, \
            f"JD libh3aoi.so failed: {jd_txt}"
        assert "add(123,456)=579" in xhs_txt, f"XHS libwaanalytics.so failed: {xhs_txt}"
        assert "42" in fx_txt and "Hello, HarmonyOS!" in fx_txt and "HarmonyOS-Rawfile-OK-2026" in fx_txt and "mask=0x" in fx_txt, \
            f"Fixture libfixture_napi.so failed: {fx_txt}"
        mask_val = int(fx_txt.split("mask=0x", 1)[1].split()[0], 16)
        assert (mask_val & 0x1FF) == 0x1FF, f"Fixture core 9 bits failed: mask=0x{mask_val:x}"
        assert cnt_before == "Clicks: 0", f"Unexpected initial counter: {cnt_before}"
        assert btn_nodes, "tap_button not found in Release Inspector tree"

        # 3. 用修复后的 Release Inspector 坐标自动点击按钮
        rect = btn_nodes[0].get("$rect", "")
        center = parse_rect_center(rect)
        assert center is not None, f"Could not parse button rect: {rect}"
        prev_frames = rt.frame_count
        print(f"  [input] tapping tap_button rect='{rect}' center={center} (prev_frames={prev_frames})")
        rt.tap(center[0], center[1])
        advanced = rt.wait_frame_advance(prev_frames, timeout=5.0)
        time.sleep(0.5)

        tree_after = rt.get_inspector_tree(timeout=5.0)
        cnt_after_nodes = find_inspector_nodes(tree_after, node_id="counter_text")
        cnt_after = cnt_after_nodes[0]["$attrs"]["content"] if cnt_after_nodes else ""
        print(f"  [after tap] frames {prev_frames} -> {rt.frame_count} (advanced={advanced}), counter='{cnt_after}'")

        after_png = art_dir / "elf_arkui_release_after.png"
        rt.save_screenshot_png(after_png)
        print(f"  [screenshot] saved {after_png}")

        assert cnt_after == "Clicks: 1", f"Expected 'Clicks: 1' after tap, got '{cnt_after}'"

        # 打印关键 bridge 日志佐证
        bridge_lines = [l for l in rt.get_logs(500) if "hapsim-bridge" in l or "HapSimELF" in l]
        assert any('"loader":"LOADER:OK"' in l for l in bridge_lines), \
            "Built-in hapsim_loader NAPI module check failed in ArkTS!"
        print("  [bridge] built-in hapsim_loader (loadAbcModule/loadModule) verified OK")
        print("\n--- Key Bridge & ArkTS Logs ---")
        for l in bridge_lines[-25:]:
            print(" ", l)

    print("\nALL E2E CHECKS PASSED!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
