#!/usr/bin/env python3
"""
Build a minimal ArkUI Stage HAP/unpacked stage bundle using standalone open-source
tools (`work/tools/restool` + `work/tools/es2abc`), with zero IDE / hvigor / network dependencies.

Output layout under prototypes/previewer/hello_stage/dist/:
  - module.json              (compiled by restool with resolved resource IDs)
  - resources.index          (compiled by restool)
  - resources/base/profile/main_pages.json
  - ets/modules.abc          (compiled by es2abc --merge-abc --module)
  - ets/sourceMaps.map       (empty map)
  - mock-config.json         (custom mock override demo)
  - hello_stage.hap          (zipped standard .hap package)
"""

import json
import os
import shutil
import struct
import subprocess
import sys
import zipfile
import zlib
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
ES2ABC = Path(os.environ.get("HAPSIM_ES2ABC", str(REPO_ROOT / "work/tools/es2abc")))
RESTOOL = Path(os.environ.get("HAPSIM_RESTOOL", str(REPO_ROOT / "work/tools/restool")))

ROOT = Path(__file__).resolve().parent / "hello_stage"
SRC = ROOT / "src"
DIST = ROOT / "dist"
TMP = ROOT / ".build_tmp"

BUNDLE_NAME = "com.hapsim.hello"
MODULE_NAME = "entry"


def make_png(width: int, height: int, rgba: tuple[int, int, int, int]) -> bytes:
    """Create a valid minimal RGBA PNG without external libraries."""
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


def write_sources() -> None:
    if SRC.exists():
        shutil.rmtree(SRC)
    (SRC / "resources/base/element").mkdir(parents=True)
    (SRC / "resources/base/media").mkdir(parents=True)
    (SRC / "resources/base/profile").mkdir(parents=True)
    (SRC / "ets/entryability").mkdir(parents=True)
    (SRC / "ets/pages").mkdir(parents=True)
    (SRC / "mock").mkdir(parents=True)

    # 1. Resources for restool
    (SRC / "resources/base/element/string.json").write_text(json.dumps({
        "string": [
            {"name": "app_name", "value": "HapSim Hello"},
            {"name": "module_desc", "value": "HapSim minimal stage test"},
            {"name": "EntryAbility_desc", "value": "EntryAbility"},
            {"name": "EntryAbility_label", "value": "HapSim"},
        ]
    }, indent=2))
    (SRC / "resources/base/element/color.json").write_text(json.dumps({
        "color": [
            {"name": "start_window_background", "value": "#FFFFFF"},
        ]
    }, indent=2))
    (SRC / "resources/base/profile/main_pages.json").write_text(json.dumps({
        "src": ["pages/Index"]
    }, indent=2))
    (SRC / "resources/base/media/app_icon.png").write_bytes(make_png(64, 64, (24, 119, 242, 255)))
    (SRC / "resources/base/media/startIcon.png").write_bytes(make_png(64, 64, (24, 119, 242, 255)))

    # 2. Source module.json (Stage model)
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
            "debug": True,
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
            "abilities": [
                {
                    "name": "EntryAbility",
                    "srcEntry": "./ets/entryability/EntryAbility.ets",
                    "description": "$string:EntryAbility_desc",
                    "icon": "$media:app_icon",
                    "label": "$string:EntryAbility_label",
                    "startWindowIcon": "$media:startIcon",
                    "startWindowBackground": "$color:start_window_background",
                    "exported": True,
                    "skills": [
                        {
                            "entities": ["entity.system.home"],
                            "actions": ["action.system.home"],
                        }
                    ],
                }
            ],
        },
    }
    (SRC / "module.json").write_text(json.dumps(module_json, indent=2))

    # 3. EntryAbility.js (compiled from ArkTS UIAbility)
    entry_ability_js = """\
import UIAbility from '@ohos:app.ability.UIAbility';

export default class EntryAbility extends UIAbility {
  onCreate(want, launchParam) {
    console.info('[HapSim] EntryAbility.onCreate');
  }
  onWindowStageCreate(windowStage) {
    console.info('[HapSim] EntryAbility.onWindowStageCreate -> loadContent pages/Index');
    windowStage.loadContent('pages/Index', (err) => {
      if (err && err.code) {
        console.error('[HapSim] loadContent failed: ' + JSON.stringify(err));
        return;
      }
      console.info('[HapSim] loadContent pages/Index succeeded');
    });
  }
  onForeground() {
    console.info('[HapSim] EntryAbility.onForeground');
  }
}
"""
    (SRC / "ets/entryability/EntryAbility.js").write_text(entry_ability_js)

    # 4. Index.js (ArkUI Declarative ViewPU page with interactive state & NAPI probe)
    index_js = """\
if (!("finalizeConstruction" in ViewPU.prototype)) {
  Reflect.set(ViewPU.prototype, "finalizeConstruction", () => {});
}

function probeNativeModule() {
  let parts = [];
  try {
    if (typeof globalThis.requireNapi === 'function') {
      const m = globalThis.requireNapi('hapsim_native', true);
      if (m && typeof m.add === 'function') {
        parts.push('Pre=' + m.add(19, 23) + '(' + (m.tag || '') + ')');
      } else {
        parts.push('Pre=NONE');
      }
      const m2 = globalThis.requireNapi('hapsim_lazy', true);
      if (m2 && typeof m2.mul === 'function') {
        parts.push('Lazy=' + m2.mul(6, 7) + '(' + (m2.tag || '') + ')');
      } else {
        parts.push('Lazy=NONE');
      }
    }
  } catch (e) {
    return 'NAPI_ERR:' + String(e);
  }
  return parts.length ? parts.join(' | ') : 'NAPI_NONE';
}

class Index extends ViewPU {
  constructor(parent, params, __localStorage, elmtId = -1, paramsLambda = undefined, extraInfo) {
    super(parent, __localStorage, elmtId, extraInfo);
    if (typeof paramsLambda === "function") {
      this.paramsGenerator_ = paramsLambda;
    }
    this.__count = new ObservedPropertySimplePU(0, this, "count");
    this.__nativeStatus = new ObservedPropertySimplePU(probeNativeModule(), this, "nativeStatus");
    this.setInitiallyProvidedValue(params);
    this.finalizeConstruction();
  }
  setInitiallyProvidedValue(params) {
    if (params && params.count !== undefined) {
      this.count = params.count;
    }
  }
  updateStateVars(params) {}
  purgeVariableDependenciesOnElmtId(rmElmtId) {
    this.__count.purgeDependencyOnElmtId(rmElmtId);
    this.__nativeStatus.purgeDependencyOnElmtId(rmElmtId);
  }
  aboutToBeDeleted() {
    this.__count.aboutToBeDeleted();
    this.__nativeStatus.aboutToBeDeleted();
    SubscriberManager.Get().delete(this.id__());
    this.aboutToBeDeletedInternal();
  }
  get count() {
    return this.__count.get();
  }
  set count(newValue) {
    this.__count.set(newValue);
  }
  get nativeStatus() {
    return this.__nativeStatus.get();
  }
  set nativeStatus(newValue) {
    this.__nativeStatus.set(newValue);
  }
  initialRender() {
    this.observeComponentCreation2((elmtId, isInitialRender) => {
      Column.create();
      Column.debugLine('entry/src/main/ets/pages/Index.ets(35:5)');
      Column.width('100%');
      Column.height('100%');
      Column.backgroundColor('#0F172A');
      Column.justifyContent(FlexAlign.Center);
      Column.alignItems(HorizontalAlign.Center);
      Column.id('root_column');
    }, Column);

    this.observeComponentCreation2((elmtId, isInitialRender) => {
      Text.create('HAPSIM ArkUI');
      Text.debugLine('entry/src/main/ets/pages/Index.ets(42:7)');
      Text.fontSize(20);
      Text.fontWeight(FontWeight.Bold);
      Text.fontColor('#38BDF8');
      Text.margin({ bottom: 12 });
      Text.id('title_text');
    }, Text);
    Text.pop();

    this.observeComponentCreation2((elmtId, isInitialRender) => {
      Text.create('Clicks: ' + this.count);
      Text.debugLine('entry/src/main/ets/pages/Index.ets(49:7)');
      Text.fontSize(24);
      Text.fontWeight(FontWeight.Bold);
      Text.fontColor('#F8FAFC');
      Text.margin({ bottom: 10 });
      Text.id('counter_text');
    }, Text);
    Text.pop();

    this.observeComponentCreation2((elmtId, isInitialRender) => {
      Text.create(this.nativeStatus);
      Text.debugLine('entry/src/main/ets/pages/Index.ets(56:7)');
      Text.fontSize(11);
      Text.fontColor('#A3E635');
      Text.margin({ bottom: 20 });
      Text.id('native_text');
    }, Text);
    Text.pop();

    this.observeComponentCreation2((elmtId, isInitialRender) => {
      Button.createWithLabel('Tap Me');
      Button.debugLine('entry/src/main/ets/pages/Index.ets(63:7)');
      Button.width(140);
      Button.height(48);
      Button.fontSize(16);
      Button.fontColor('#FFFFFF');
      Button.backgroundColor('#2563EB');
      Button.borderRadius(10);
      Button.id('tap_button');
      Button.onClick(() => {
        this.count = this.count + 1;
        console.info('[HapSim] Button clicked! count=' + this.count);
        try {
          if (typeof globalThis.getInspectorByKey === 'function') {
            console.info('[HapSim] BTN_BY_KEY=' + globalThis.getInspectorByKey('tap_button'));
            console.info('[HapSim] CNT_BY_KEY=' + globalThis.getInspectorByKey('counter_text'));
          }
          if (typeof globalThis.getInspectorTree === 'function') {
            const tree = globalThis.getInspectorTree();
            console.info('[HapSim] INSPECTOR_TREE=' + JSON.stringify(tree));
          }
        } catch (e) {
          console.info('[HapSim] inspector err: ' + String(e));
        }
      });
    }, Button);
    Button.pop();

    Column.pop();
  }
  rerender() {
    this.updateDirtyElements();
  }
}

loadDocument(new Index(undefined, {}, undefined, -1, () => {}, { page: "entry/src/main/ets/pages/Index.ets", line: 1, col: 1 }));
"""
    (SRC / "ets/pages/Index.js").write_text(index_js)


def build() -> None:
    write_sources()

    if DIST.exists():
        shutil.rmtree(DIST)
    if TMP.exists():
        shutil.rmtree(TMP)
    DIST.mkdir(parents=True)
    TMP.mkdir(parents=True)
    (DIST / "ets").mkdir(parents=True)
    (DIST / "resources/base/profile").mkdir(parents=True)

    # Step 1: Compile resources.index + compiled module.json using restool
    res_out = TMP / "res_out"
    res_out.mkdir(parents=True)
    res_cmd = [
        str(RESTOOL),
        "-i", str(SRC),
        "-j", str(SRC / "module.json"),
        "-p", BUNDLE_NAME,
        "-o", str(res_out),
        "-r", str(res_out / "ResourceTable.txt"),
        "-f",
    ]
    print("[build] running restool:", " ".join(res_cmd))
    subprocess.check_call(res_cmd)

    shutil.copy2(res_out / "resources.index", DIST / "resources.index")
    shutil.copy2(res_out / "module.json", DIST / "module.json")
    shutil.copy2(SRC / "resources/base/profile/main_pages.json", DIST / "resources/base/profile/main_pages.json")
    shutil.copytree(SRC / "resources", DIST / "resources", dirs_exist_ok=True)

    # Step 2: Compile EntryAbility.js & Index.js into merged ets/modules.abc using es2abc
    # Normalized OhmUrl recordName format used by ArkCompiler API 12+ Simulator:
    #   <bundleName>&<packageName>/src/main/<relPathWithoutExt>&
    files_info = TMP / "filesInfo.txt"
    files_info.write_text("\n".join([
        f"{SRC / 'ets/entryability/EntryAbility.js'};{BUNDLE_NAME}&{MODULE_NAME}/src/main/ets/entryability/EntryAbility&;esm;entry/src/main/ets/entryability/EntryAbility.ets;{MODULE_NAME}",
        f"{SRC / 'ets/pages/Index.js'};{BUNDLE_NAME}&{MODULE_NAME}/src/main/ets/pages/Index&;esm;entry/src/main/ets/pages/Index.ets;{MODULE_NAME}",
    ]) + "\n")

    abc_out = DIST / "ets/modules.abc"
    es2abc_cmd = [
        str(ES2ABC),
        f"@{files_info}",
        "--merge-abc",
        "--module",
        "--target-api-version=12",
        f"--output={abc_out}",
    ]
    print("[build] running es2abc:", " ".join(es2abc_cmd))
    subprocess.check_call(es2abc_cmd)
    print(f"[build] generated {abc_out} ({abc_out.stat().st_size} bytes)")
    (DIST / "ets/sourceMaps.map").write_text("{}")

    # Step 3: Write loader.json & pkgContextInfo.json for StageContext
    pkg_ctx = {
        MODULE_NAME: {
            "packageName": MODULE_NAME,
            "bundleName": BUNDLE_NAME,
            "moduleName": MODULE_NAME,
            "version": "",
            "entryPath": "src/main/",
            "isSO": False,
            "dependencyAlias": "",
        }
    }
    (DIST / "pkgContextInfo.json").write_text(json.dumps(pkg_ctx, indent=2))
    (DIST / "loader.json").write_text(json.dumps({
        "modulePathMap": {MODULE_NAME: str(DIST)},
        "compileMode": "esmodule",
        "projectRootPath": str(ROOT),
        "nodeModulesPath": str(DIST),
        "moduleName": MODULE_NAME,
        "harNameOhmMap": {},
        "hspNameOhmMap": {},
        "hspResourcesMap": {},
        "packageManagerType": "ohpm",
    }, indent=2))
    # Also copy resources/base/profile/main_pages.json to ets/main_pages.json for AceAbility asset lookup
    shutil.copy2(SRC / "resources/base/profile/main_pages.json", DIST / "ets/main_pages.json")
    # Write a minimal valid mock-config.json (demonstrating StageContext::ParseMockJsonFile format)
    (DIST / "mock-config.json").write_text(json.dumps({
        "@ohos.hapsim.mockDemo": {
            "source": "mock/HapsimMockDemo.mock.ets"
        }
    }, indent=2))

    # Step 4: Pack a standard .hap zip as well
    hap_path = DIST / "hello_stage.hap"
    with zipfile.ZipFile(hap_path, "w", zipfile.ZIP_DEFLATED) as z:
        for rel in ["module.json", "resources.index", "pkgContextInfo.json", "ets/modules.abc"]:
            z.write(DIST / rel, rel)
        for f in (DIST / "resources").rglob("*"):
            if f.is_file():
                z.write(f, f.relative_to(DIST))
    print(f"[build] packed {hap_path} ({hap_path.stat().st_size} bytes)")


if __name__ == "__main__":
    build()
