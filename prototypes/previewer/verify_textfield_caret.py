#!/usr/bin/env python3
"""verify_textfield_caret.py — 端到端回归验证 TextInput 光标位置与 ICU 72 自动初始化

验证：
  1. 在显式清除 `ICU_DATA` 环境变量的情况下拉起独立 Stage HAP（含绿色光标 `#00CC00` 的受控 TextInput）；
  2. 断言 `libhapsim_bridge.dylib` 构造器自动定位 `libhmicuuc.dylib` 同目录 `icudt72l.dat` 并打印
     `[hapsim-bridge] initialized ICU data dir:`；
  3. 点击输入框获焦，测量空框初始绿色光标列坐标 x0；
  4. 逐字发送 OHOS 键盘事件输入 `Hello123`，断言：
     - `onChange` 收到 `"Hello123"`；
     - 绿色视觉光标像素坐标 x1 较 x0 明显右移（x1 > x0 + 80px），绝不停留在索引 0；
  5. `pbcopy` + `Meta+V (2076+2038)` 粘贴 `"World"`，断言：
     - `onChange` 收到 `"Hello123World"`；
     - 绿色视觉光标像素坐标 x2 继续右移（x2 > x1 + 60px）；
  6. 发送 `Backspace (2071)`，断言：
     - `onChange` 收到 `"Hello123Worl"`；
     - 绿色视觉光标像素坐标 x3 精确左移至 `x1 < x3 < x2`。
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import zipfile
from pathlib import Path

from PIL import Image

from previewer_runtime import PreviewerRuntime

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
ES2ABC = Path(os.environ.get("HAPSIM_ES2ABC", str(REPO_ROOT / "work/tools/es2abc")))
RESTOOL = Path(os.environ.get("HAPSIM_RESTOOL", str(REPO_ROOT / "work/tools/restool")))
ARTIFACTS_DIR = Path("/tmp/hapsim-artifacts")

# OpenHarmony KeyCode 映射（与 host/previewer_engine.py 对齐）
KEY_SHIFT = 2047
KEY_META = 2076
KEY_BACKSPACE = 2071
KEY_MAP = {
    'H': (2024, True), 'e': (2021, False), 'l': (2028, False), 'o': (2031, False),
    '1': (2001, False), '2': (2002, False), '3': (2003, False),
    'V': (2038, False),
}


def build_caret_test_hap(work_dir: Path) -> Path:
    src = work_dir / "src"
    dist = work_dir / "dist"
    (src / "ets/entryability").mkdir(parents=True)
    (src / "ets/pages").mkdir(parents=True)
    (src / "resources/base/element").mkdir(parents=True)
    (src / "resources/base/media").mkdir(parents=True)
    (src / "resources/base/profile").mkdir(parents=True)
    (dist / "ets").mkdir(parents=True)

    Image.new("RGBA", (64, 64), (0, 204, 0, 255)).save(src / "resources/base/media/icon.png")
    (src / "resources/base/element/string.json").write_text(json.dumps({
        "string": [
            {"name": "module_desc", "value": "caret test"},
            {"name": "EntryAbility_desc", "value": "caret test"},
            {"name": "EntryAbility_label", "value": "CaretTest"},
        ]
    }))
    (src / "resources/base/element/color.json").write_text(json.dumps({
        "color": [{"name": "bg", "value": "#FFFFFF"}]
    }))
    (src / "resources/base/profile/main_pages.json").write_text(json.dumps({"src": ["pages/Index"]}))
    (src / "module.json").write_text(json.dumps({
        "app": {
            "bundleName": "com.hapsim.carettest",
            "vendor": "hapsim",
            "versionCode": 1000000,
            "versionName": "1.0.0",
            "icon": "$media:icon",
            "label": "$string:EntryAbility_label",
            "minAPIVersion": 12,
            "targetAPIVersion": 12,
            "apiReleaseType": "Release",
        },
        "module": {
            "name": "entry",
            "type": "entry",
            "description": "$string:module_desc",
            "mainElement": "EntryAbility",
            "deviceTypes": ["phone"],
            "deliveryWithInstall": True,
            "installationFree": False,
            "pages": "$profile:main_pages",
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

    (src / "ets/entryability/EntryAbility.js").write_text(
        "import UIAbility from '@ohos:app.ability.UIAbility';\n"
        "export default class EntryAbility extends UIAbility {\n"
        "  onWindowStageCreate(windowStage) {\n"
        "    windowStage.loadContent('pages/Index', () => {});\n"
        "  }\n"
        "}\n"
    )

    # 构造受控 TextInput（高度复现微信账号框模式：TextInput({ text: this.val }).onChange(...) + 醒目绿色光标）
    (src / "ets/pages/Index.js").write_text("""\
if (!("finalizeConstruction" in ViewPU.prototype)) {
  Reflect.set(ViewPU.prototype, "finalizeConstruction", () => {});
}

class Index extends ViewPU {
  constructor(parent, params, __ls, elmtId = -1, paramsLambda = undefined, extraInfo) {
    super(parent, __ls, elmtId, extraInfo);
    this.__val = new ObservedPropertySimplePU('', this, 'val');
    if (typeof paramsLambda === 'function') this.paramsGenerator_ = paramsLambda;
    this.finalizeConstruction();
  }
  get val() { return this.__val.get(); }
  set val(v) { this.__val.set(v); }
  setInitiallyProvidedValue() {}
  updateStateVars() {}
  purgeVariableDependenciesOnElmtId(rm) { this.__val.purgeDependencyOnElmtId(rm); }
  aboutToBeDeleted() { SubscriberManager.Get().delete(this.id__()); this.aboutToBeDeletedInternal(); }
  initialRender() {
    this.observeComponentCreation2((elmtId, isInitialRender) => {
      Column.create();
      Column.width('100%');
      Column.height('100%');
      Column.backgroundColor('#FFFFFF');
      Column.padding({ top: 120, left: 24, right: 24 });
    }, Column);
    this.observeComponentCreation2((elmtId, isInitialRender) => {
      TextInput.create({ placeholder: 'Type here', text: this.val });
      TextInput.width('100%');
      TextInput.height(64);
      TextInput.fontSize(26);
      TextInput.fontColor('#111111');
      TextInput.caretColor('#00CC00');
      TextInput.backgroundColor('#F8FAFC');
      TextInput.onChange((v) => {
        this.val = v;
        console.info('[CARET_VAL] ' + JSON.stringify(v));
      });
    }, TextInput);
    TextInput.pop();
    Column.pop();
  }
  rerender() { this.updateDirtyElements(); }
}

loadDocument(new Index(undefined, {}, undefined, -1, () => {}, { page: 'entry/src/main/ets/pages/Index.ets', line: 1, col: 1 }));
""")

    tmp_res = work_dir / "res_out"
    tmp_res.mkdir(parents=True, exist_ok=True)
    subprocess.check_call([
        str(RESTOOL), "-i", str(src), "-j", str(src / "module.json"),
        "-p", "com.hapsim.carettest", "-o", str(tmp_res),
        "-r", str(tmp_res / "ResourceTable.txt"), "-f",
    ], stdout=subprocess.DEVNULL)
    shutil.copy2(tmp_res / "resources.index", dist / "resources.index")
    shutil.copy2(tmp_res / "module.json", dist / "module.json")
    shutil.copytree(src / "resources", dist / "resources", dirs_exist_ok=True)

    finfo = work_dir / "filesInfo.txt"
    finfo.write_text("\n".join([
        f"{src / 'ets/entryability/EntryAbility.js'};com.hapsim.carettest&entry/src/main/ets/entryability/EntryAbility&;esm;entry/src/main/ets/entryability/EntryAbility.ets;entry",
        f"{src / 'ets/pages/Index.js'};com.hapsim.carettest&entry/src/main/ets/pages/Index&;esm;entry/src/main/ets/pages/Index.ets;entry",
    ]) + "\n")
    subprocess.check_call([
        str(ES2ABC), f"@{finfo}", "--module", "--merge-abc",
        "--target-api-version=12", f"--output={dist / 'ets/modules.abc'}",
    ], stdout=subprocess.DEVNULL)

    hap_path = dist / "caret_test.hap"
    with zipfile.ZipFile(hap_path, "w", zipfile.ZIP_DEFLATED) as zf:
        for f in sorted(dist.rglob("*")):
            if f.is_file() and f != hap_path:
                zf.write(f, f.relative_to(dist))
    return hap_path


def send_key(rt: PreviewerRuntime, key_code: int, pressed: list[int]) -> None:
    assert rt._ipc is not None
    for action in (0, 1):
        rt._ipc.send("KeyPress", "action", {
            "isInputMethod": False,
            "keyCode": key_code,
            "keyAction": action,
            "pressedCodes": pressed,
        })
        time.sleep(0.015)


def measure_green_caret_x(rt: PreviewerRuntime, save_name: str | None = None) -> tuple[int, int]:
    """采样最多 12 帧捕获闪烁亮态绿色光标，返回 (min_x, max_x)。"""
    import io
    best_xs: list[int] = []
    best_im: Image.Image | None = None
    for _ in range(12):
        time.sleep(0.09)
        frame, _, _ = rt.get_latest_jpeg()
        if not frame:
            continue
        im = Image.open(io.BytesIO(frame)).convert("RGB")
        W, H = im.size
        px = im.load()
        xs = []
        # TextInput 位于 top 120vp = 360px ~ 560px (3x @ 1080x2340 => 14%~27% 高度)
        for y in range(int(H * 0.14), int(H * 0.27)):
            for x in range(int(W * 0.05), int(W * 0.95)):
                r, g, b = px[x, y]
                if g > 150 and r < 80 and b < 80:
                    xs.append(x)
        if len(xs) > len(best_xs):
            best_xs = xs
            best_im = im
        if len(best_xs) >= 120:
            break
    if save_name and best_im is not None and ARTIFACTS_DIR.is_dir():
        best_im.save(ARTIFACTS_DIR / save_name)
    return (min(best_xs), max(best_xs)) if best_xs else (-1, -1)


def main() -> int:
    # 显式清除 ICU_DATA，确保不依赖外部环境也能全自动定位 icudt72l.dat
    os.environ.pop("ICU_DATA", None)
    with tempfile.TemporaryDirectory(prefix="hapsim_caret_e2e_") as td:
        work = Path(td)
        hap = build_caret_test_hap(work / "build")
        with PreviewerRuntime(work_dir=work / "rt") as rt:
            rt.start(hap, width=1080, height=2340, dpi=480, compress_width=1080, compress_height=2340, timeout=20.0)
            time.sleep(0.6)

            # 1) 验证 bridge 自动初始化了 ICU 数据目录
            logs = rt.get_logs(20000)
            icu_logs = [l for l in logs if "initialized ICU data dir:" in l]
            assert icu_logs, f"Missing '[hapsim-bridge] initialized ICU data dir:' in logs! total={len(logs)}"
            print(f"[PASS] ICU auto-init log: {icu_logs[0].strip()}")

            # 2) 点击 TextInput 获焦 (center x=540, y=456 in 1080x2340)
            rt.tap(540, 456)
            time.sleep(0.25)
            x0 = measure_green_caret_x(rt)
            print(f"[INFO] empty focused caret_x={x0}")
            assert x0[0] > 0, f"Empty focused caret not visible: {x0}"

            # 3) 键盘输入 Hello123
            for ch in "Hello123":
                kc, shift = KEY_MAP[ch]
                pressed = [KEY_SHIFT, kc] if shift else [kc]
                send_key(rt, kc, pressed)
            time.sleep(0.25)
            x1 = measure_green_caret_x(rt, "caret_e2e_1_type.png")
            logs = rt.get_logs(500)
            print(f"[INFO] after type 'Hello123': caret_x={x1}")
            assert any('[CARET_VAL] "Hello123"' in l for l in logs), f"onChange did not receive Hello123; logs={[l for l in logs if 'CARET_VAL' in l]}"
            assert x1[0] > x0[0] + 150, f"Caret stuck at index 0 after typing! x0={x0} x1={x1}"

            # 4) 剪贴板 Cmd+V 粘贴 World
            subprocess.run(["pbcopy"], input=b"World", check=True)
            send_key(rt, KEY_MAP['V'][0], [KEY_META, KEY_MAP['V'][0]])
            time.sleep(0.25)
            x2 = measure_green_caret_x(rt, "caret_e2e_2_paste.png")
            logs = rt.get_logs(500)
            print(f"[INFO] after Cmd+V 'World': caret_x={x2}")
            assert any('[CARET_VAL] "Hello123World"' in l for l in logs), f"onChange did not receive Hello123World; logs={[l for l in logs if 'CARET_VAL' in l]}"
            assert x2[0] > x1[0] + 100, f"Caret did not advance after paste! x1={x1} x2={x2}"

            # 5) Backspace 删除末尾 'd'
            send_key(rt, KEY_BACKSPACE, [KEY_BACKSPACE])
            time.sleep(0.25)
            x3 = measure_green_caret_x(rt, "caret_e2e_3_bs.png")
            logs = rt.get_logs(500)
            print(f"[INFO] after Backspace: caret_x={x3}")
            assert any('[CARET_VAL] "Hello123Worl"' in l for l in logs), f"onChange did not receive Hello123Worl; logs={[l for l in logs if 'CARET_VAL' in l]}"
            assert x1[0] < x3[0] < x2[0], f"Caret did not step back cleanly on Backspace! x1={x1} x3={x3} x2={x2}"

            print(f"[PASS] verify_textfield_caret ALL PASSED: empty={x0} type={x1} paste={x2} bs={x3}")
            return 0


if __name__ == "__main__":
    sys.exit(main())
