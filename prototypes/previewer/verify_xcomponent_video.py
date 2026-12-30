#!/usr/bin/env python3
"""
verify_xcomponent_video.py - 端到端验证 RenderService CPU Skia 原位 XComponent 真视频渲染引擎：
  1. ArkUI Stage 页面使用全屏垂直 Swiper（2 条视频卡片），每条为 Stack { XComponent占位底层; 顶层点赞/标题 UI }；
  2. 通过内置 NAPI 模块 `hapsim_video` 分配 surfaceId 并调用 `bindCurrentNode(surfaceId)` 绑定真实 RSNodeId；
  3. 验证视频帧绘制与 z-order：
     - 第 1 条视频提交高对比度三段色块 + 滚动白条（绿/青/橙），验证视频在底层真实渲染（不再是黑底）；
     - 验证顶层鲜红点赞按钮 (`#E11D48`) 100% 叠在视频上方（绝不被视频盖住）；
  4. 验证无触控自动高帧率刷新：
     - 后台定时器持续调用 `submitTestPattern` 推动白条水平滚动，验证不发任何触控事件时 Previewer 自动推新帧且像素真实变化；
  5. 验证 Swiper 垂直滑动无缝切视频：
     - 上滑切换至第 2 条视频（紫/黄/品红 + 蓝色关注按钮），验证视频画面与顶层 UI 全部无缝切换！
"""

from __future__ import annotations

import json
import os
import struct
import subprocess
import sys
import tempfile
import time
import zipfile
import zlib
from pathlib import Path
from typing import Tuple

from previewer_runtime import PreviewerRuntime

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
ES2ABC = Path(os.environ.get("HAPSIM_ES2ABC", str(REPO_ROOT / "work/tools/es2abc")))
RESTOOL = Path(os.environ.get("HAPSIM_RESTOOL", str(REPO_ROOT / "work/tools/restool")))


def make_png(w: int, h: int, rgba: Tuple[int, int, int, int]) -> bytes:
    def chunk(tag: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(tag + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)

    raw = b"".join(b"\x00" + bytes(rgba) * w for _ in range(h))
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")


def avg_rgb_rect(bgra: bytes, w: int, h: int, rx: int, ry: int, rw: int, rh: int) -> Tuple[float, float, float]:
    sr = sg = sb = 0
    cnt = 0
    x0 = max(0, min(w - 1, rx))
    y0 = max(0, min(h - 1, ry))
    x1 = max(x0 + 1, min(w, rx + rw))
    y1 = max(y0 + 1, min(h, ry + rh))
    for y in range(y0, y1):
        row_off = y * w * 4
        for x in range(x0, x1):
            off = row_off + x * 4
            sb += bgra[off + 0]
            sg += bgra[off + 1]
            sr += bgra[off + 2]
            cnt += 1
    if cnt == 0:
        return (0.0, 0.0, 0.0)
    return (sr / cnt, sg / cnt, sb / cnt)


def rgb_dist(a: Tuple[float, float, float], b: Tuple[float, float, float]) -> float:
    return ((a[0] - b[0]) ** 2 + (a[1] - b[1]) ** 2 + (a[2] - b[2]) ** 2) ** 0.5


def build_video_test_hap(work_dir: Path) -> Path:
    src = work_dir / "src"
    dist = work_dir / "dist"
    tmp = work_dir / "tmp"
    for d in [
        src / "resources/base/element",
        src / "resources/base/media",
        src / "resources/base/profile",
        src / "ets/entryability",
        src / "ets/pages",
        dist / "ets",
        tmp / "res_out",
    ]:
        d.mkdir(parents=True, exist_ok=True)

    (src / "resources/base/element/string.json").write_text(json.dumps({
        "string": [
            {"name": "app_name", "value": "XCompVideoTest"},
            {"name": "module_desc", "value": "test"},
            {"name": "EntryAbility_desc", "value": "test"},
            {"name": "EntryAbility_label", "value": "XCompVideoTest"},
        ]
    }))
    (src / "resources/base/element/color.json").write_text(json.dumps({
        "color": [{"name": "bg", "value": "#000000"}]
    }))
    (src / "resources/base/profile/main_pages.json").write_text(json.dumps({"src": ["pages/Index"]}))
    (src / "resources/base/media/icon.png").write_bytes(make_png(32, 32, (225, 29, 72, 255)))

    (src / "module.json").write_text(json.dumps({
        "app": {
            "bundleName": "com.hapsim.videotest",
            "vendor": "hapsim",
            "versionCode": 1,
            "versionName": "1.0.0",
            "icon": "$media:icon",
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
            "name": "entry",
            "type": "entry",
            "compileMode": "esmodule",
            "description": "$string:module_desc",
            "mainElement": "EntryAbility",
            "deviceTypes": ["phone"],
            "deliveryWithInstall": True,
            "installationFree": False,
            "pages": "$profile:main_pages",
            "virtualMachine": "ark13.0.1.0",
            "abilities": [{
                "name": "EntryAbility",
                "srcEntry": "./ets/entryability/EntryAbility.ets",
                "description": "$string:EntryAbility_desc",
                "icon": "$media:icon",
                "label": "$string:EntryAbility_label",
                "startWindowIcon": "$media:icon",
                "startWindowBackground": "$color:bg",
                "exported": True,
            }],
        },
    }))

    (src / "ets/entryability/EntryAbility.js").write_text("""\
import UIAbility from '@ohos:app.ability.UIAbility';
export default class EntryAbility extends UIAbility {
  onWindowStageCreate(ws) {
    ws.loadContent('pages/Index', () => {});
  }
}
""")

    # 全屏垂直 Swiper + 2 条短视频卡片，每条为 Stack { 视频底层占位(黑底+bindCurrentNode); 顶层按钮与标题 }
    (src / "ets/pages/Index.js").write_text("""\
if (!("finalizeConstruction" in ViewPU.prototype)) {
  Reflect.set(ViewPU.prototype, "finalizeConstruction", () => {});
}

const gVideo = globalThis.requireNapi('hapsim_video', false);
const gSurfaces = [];
let gTick = 0;

class Index extends ViewPU {
  constructor(parent, params, __localStorage, elmtId = -1, paramsLambda = undefined, extraInfo = undefined) {
    super(parent, __localStorage, elmtId, extraInfo);
    this.finalizeConstruction();
  }

  aboutToAppear() {
    setInterval(() => {
      gTick++;
      if (gTick === 1 || gTick === 4 || gTick === 8) {
        const st = gVideo.getStats();
        console.log('HAPSIM_VIDEO_STATS=' + JSON.stringify(st));
      }
    }, 250);
  }

  renderCard(variant, btnId, btnText, btnColor, titleText) {
    this.observeComponentCreation2((elmtId, isInitialRender) => {
      Stack.create({ alignContent: Alignment.TopStart });
      Stack.width('100%');
      Stack.height('100%');
    }, Stack);

    // 底层视频表面节点（模拟 XComponent，带纯黑背景测试视频画在黑底之上、顶层 UI 之下！）
    this.observeComponentCreation2((elmtId, isInitialRender) => {
      Stack.create();
      Stack.width('100%');
      Stack.height('100%');
      Stack.backgroundColor('#000000');
      if (isInitialRender && gVideo) {
        const sid = gVideo.allocSurfaceId();
        const res = gVideo.bindCurrentNode(sid, 360, 780);
        gVideo.setAspectMode(sid, 'cover');
        gVideo.submitTestPattern(sid, 360, 780, 0, variant);
        gVideo.startBgTestStream(sid, 360, 780, variant, 25, 90);
        gSurfaces.push({ sid, variant });
        console.log('HAPSIM_VIDEO_BOUND=' + JSON.stringify({ variant, res }));
      }
    }, Stack);
    Stack.pop();

    // 顶层覆盖 UI（兄弟节点，必须清晰叠在视频画面正上方！）
    this.observeComponentCreation2((elmtId, isInitialRender) => {
      Column.create({ space: 12 });
      Column.width('100%');
      Column.height('100%');
      Column.justifyContent(FlexAlign.End);
      Column.alignItems(HorizontalAlign.Center);
      Column.padding({ bottom: 48, left: 20, right: 20 });
    }, Column);

    this.observeComponentCreation2((elmtId, isInitialRender) => {
      Button.createWithLabel(btnText);
      Button.id(btnId);
      Button.width(180);
      Button.height(64);
      Button.backgroundColor(btnColor);
      Button.fontColor('#FFFFFF');
      Button.fontSize(22);
    }, Button);
    Button.pop();

    this.observeComponentCreation2((elmtId, isInitialRender) => {
      Text.create(titleText);
      Text.fontSize(20);
      Text.fontColor('#FFFFFF');
      Text.backgroundColor('#AA111827');
      Text.padding({ left: 16, right: 16, top: 8, bottom: 8 });
      Text.borderRadius(8);
    }, Text);
    Text.pop();

    Column.pop();
    Stack.pop();
  }

  initialRender() {
    this.observeComponentCreation2((elmtId, isInitialRender) => {
      Swiper.create();
      Swiper.id('video_swiper');
      Swiper.width('100%');
      Swiper.height('100%');
      Swiper.vertical(true);
      Swiper.loop(false);
      Swiper.indicator(false);
    }, Swiper);

    this.renderCard(0, 'btn_like', 'LIKE #1', '#E11D48', 'VIDEO #1 (Green/Cyan/Orange)');
    this.renderCard(1, 'btn_follow', 'FOLLOW #2', '#2563EB', 'VIDEO #2 (Purple/Yellow/Pink)');

    Swiper.pop();
  }

  setInitiallyProvidedValue() {}
  updateStateVars() {}
  purgeVariableDependenciesOnElmtId() {}
  aboutToBeDeleted() {
    SubscriberManager.Get().delete(this.id__());
    this.aboutToBeDeletedInternal();
  }

  rerender() {
    this.updateDirtyElements();
  }
}

loadDocument(new Index(undefined, {}, undefined, -1, () => {}, { page: 'entry/src/main/ets/pages/Index.ets', line: 1, col: 1 }));
""")

    subprocess.run(
        [
            str(RESTOOL),
            "-i", str(src),
            "-j", str(src / "module.json"),
            "-p", "com.hapsim.videotest",
            "-o", str(tmp / "res_out"),
            "-r", str(tmp / "res_out/ResourceTable.txt"),
            "-f",
        ],
        check=True,
        stdout=subprocess.DEVNULL,
    )
    import shutil
    shutil.copy2(tmp / "res_out/resources.index", dist / "resources.index")
    shutil.copy2(tmp / "res_out/module.json", dist / "module.json")
    shutil.copytree(src / "resources", dist / "resources", dirs_exist_ok=True)

    files_info = tmp / "filesInfo.txt"
    files_info.write_text("\n".join([
        f"{src / 'ets/entryability/EntryAbility.js'};com.hapsim.videotest&entry/src/main/ets/entryability/EntryAbility&;esm;entry/src/main/ets/entryability/EntryAbility.ets;entry",
        f"{src / 'ets/pages/Index.js'};com.hapsim.videotest&entry/src/main/ets/pages/Index&;esm;entry/src/main/ets/pages/Index.ets;entry",
    ]) + "\n")
    subprocess.run(
        [
            str(ES2ABC), f"@{files_info}", "--merge-abc", "--module",
            "--target-api-version=12", f"--output={dist / 'ets/modules.abc'}",
        ],
        check=True,
    )

    hap_path = work_dir / "video_test.hap"
    with zipfile.ZipFile(hap_path, "w", zipfile.ZIP_DEFLATED) as zf:
        for p in sorted(dist.rglob("*")):
            if p.is_file() and p != hap_path:
                zf.write(p, p.relative_to(dist).as_posix())
    return hap_path


def main() -> int:
    save_dir = Path(os.environ.get("HAPSIM_VIDEO_SHOT_DIR", "")) if os.environ.get("HAPSIM_VIDEO_SHOT_DIR") else None
    with tempfile.TemporaryDirectory(prefix="hapsim_video_verify_") as td:
        tmp = Path(td)
        hap = build_video_test_hap(tmp / "build")
        rt = PreviewerRuntime(work_dir=tmp / "rt")
        t0 = time.time()
        try:
            rt.start(hap, width=360, height=780, dpi=320, use_polyfills=False, timeout=20.0)

            # 等视频首帧绘制并自动推进若干动态帧（无任何触控事件）
            time.sleep(0.9)
            f_early = rt.frame_count
            bgra1, w1, h1 = rt.get_latest_bgra()
            assert bgra1 is not None, "no frame 1 received"
            if save_dir:
                save_dir.mkdir(parents=True, exist_ok=True)
                rt.save_screenshot_png(save_dir / "video_card1.png")

            # 再等待 0.8s（仍不发送任何触控！验证 RSRTRefreshCallback 自动推动 30/60fps 持续刷屏）
            time.sleep(0.8)
            f_later = rt.frame_count
            bgra2, w2, h2 = rt.get_latest_bgra()
            assert bgra2 is not None, "no frame 2 received"
            assert (w1, h1) == (360, 780) and (w2, h2) == (360, 780), f"unexpected size {(w1, h1)}"

            # 校验 1：视频第 1 帧三段颜色（绿 / 青 / 橙）真实出现在底层（远离白条和底部按钮区域采样）
            # 在上/中/下三段多点取中位色，躲开移动的白色竖条
            def sample_band(bgra: bytes, y: int) -> Tuple[float, float, float]:
                pts = [avg_rgb_rect(bgra, 360, 780, x, y, 24, 24) for x in (20, 120, 220, 300)]
                # 按亮度排序取非白条的样本（白条 R+G+B ~ 750）
                pts.sort(key=lambda c: c[0] + c[1] + c[2])
                return pts[1]

            top1 = sample_band(bgra1, 80)
            mid1 = sample_band(bgra1, 275)
            bot1 = sample_band(bgra1, 700)
            # 校验 2：顶层鲜红 LIKE 按钮（位于底部偏上正中，先通过 Inspector 精确查坐标）
            tree1 = rt.get_inspector_tree(timeout=5.0)
            from previewer_runtime import find_inspector_nodes, parse_rect_center
            like_nodes = find_inspector_nodes(tree1, node_id="btn_like")
            assert like_nodes, "btn_like not found in inspector"
            lc = parse_rect_center(like_nodes[0].get("$rect") or like_nodes[0].get("$attrs", {}).get("$rect", ""))
            assert lc, f"invalid rect: {like_nodes[0]}"
            like_rgb = avg_rgb_rect(bgra1, 360, 780, int(lc[0]) - 25, int(lc[1]) - 10, 50, 20)

            # 校验 3：确认无触控期间帧计数增长且动态白条导致画面像素真实变化
            diff_bytes = sum(1 for a, b in zip(bgra1[::16], bgra2[::16]) if abs(a - b) > 25)

            print(
                f"[card1] frames={f_early}->{f_later} diff_samples={diff_bytes} "
                f"top={tuple(round(v,1) for v in top1)} mid={tuple(round(v,1) for v in mid1)} "
                f"bot={tuple(round(v,1) for v in bot1)} like_btn@{tuple(round(v,1) for v in lc)}="
                f"{tuple(round(v,1) for v in like_rgb)}"
            )

            assert f_later > f_early, f"expected auto-refresh frames to grow without touch ({f_early} -> {f_later})"
            assert diff_bytes > 200, f"expected animated scanline pixels to change ({diff_bytes})"
            assert rgb_dist(top1, (32, 210, 72)) < 45, f"card1 top green mismatch: {top1}"
            assert rgb_dist(mid1, (24, 156, 245)) < 45, f"card1 mid cyan mismatch: {mid1}"
            assert rgb_dist(bot1, (245, 140, 28)) < 45, f"card1 bot orange mismatch: {bot1}"
            # LIKE 按钮叠加在视频上方，必须是鲜红 (225, 29, 72)，绝不是橙色视频像素！
            assert like_rgb[0] > 180 and like_rgb[1] < 115 and like_rgb[2] < 130 and (like_rgb[0] - like_rgb[2]) > 80, (
                f"LIKE button should overlay on top of video in red, got {like_rgb}"
            )

            # 校验 4：垂直上滑 Swiper 切换到第 2 条视频（紫 / 黄 / 品红 + 蓝色 FOLLOW 按钮）
            rt.swipe(180, 620, 180, 120, duration_ms=220, steps=10)
            time.sleep(0.8)
            bgra3, _, _ = rt.get_latest_bgra()
            assert bgra3 is not None, "no frame 3 received"
            if save_dir:
                rt.save_screenshot_png(save_dir / "video_card2.png")

            top2 = sample_band(bgra3, 80)
            mid2 = sample_band(bgra3, 275)
            bot2 = sample_band(bgra3, 700)
            tree2 = rt.get_inspector_tree(timeout=5.0)
            fol_nodes = find_inspector_nodes(tree2, node_id="btn_follow")
            assert fol_nodes, "btn_follow not found after swiper vertical swipe"
            fc = parse_rect_center(fol_nodes[0].get("$rect") or fol_nodes[0].get("$attrs", {}).get("$rect", ""))
            assert fc, f"invalid follow rect: {fol_nodes[0]}"
            fol_rgb = avg_rgb_rect(bgra3, 360, 780, int(fc[0]) - 25, int(fc[1]) - 10, 50, 20)

            print(
                f"[card2] frames={rt.frame_count} "
                f"top={tuple(round(v,1) for v in top2)} mid={tuple(round(v,1) for v in mid2)} "
                f"bot={tuple(round(v,1) for v in bot2)} follow_btn@{tuple(round(v,1) for v in fc)}="
                f"{tuple(round(v,1) for v in fol_rgb)}"
            )

            assert rgb_dist(top2, (165, 48, 240)) < 45, f"card2 top purple mismatch: {top2}"
            assert rgb_dist(mid2, (245, 215, 30)) < 45, f"card2 mid yellow mismatch: {mid2}"
            assert rgb_dist(bot2, (235, 42, 148)) < 45, f"card2 bot pink mismatch: {bot2}"
            assert fol_rgb[2] > 180 and fol_rgb[0] < 100, (
                f"FOLLOW button should overlay on top of video2 in blue, got {fol_rgb}"
            )

            logs = rt.get_logs(1000)
            for line in logs:
                if "HAPSIM_VIDEO_" in line or "[hapsim-video]" in line:
                    print("  LOG:", line)

            print(f"[PASS] verify_xcomponent_video ALL CHECKS PASSED in {time.time() - t0:.2f}s!")
            return 0
        except Exception:
            print("=== FAILURE LOG TAIL ===")
            for line in rt.get_logs(80):
                print(" ", line)
            raise
        finally:
            rt.stop()


if __name__ == "__main__":
    sys.exit(main())
