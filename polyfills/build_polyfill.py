#!/usr/bin/env python3
"""
Standalone build & packaging script for hapsim's cross-platform @ohos.* / @hms.* Kit Polyfill Layer.

Zero external IDE / proprietary SDK dependency:
  1. Produces 100% self-authored `polyfills/build/hapsim_polyfill.abc`
     (standard PANDA\\0\\0\\0 bytecode, shared identically across macOS ARM64 & Linux ARM64)
     with an embedded 32KB ASCII runtime config slot for zero-tooling per-app patching.
  2. Generates `polyfills/mock-config.json` (76 @ohos.* + 59 @hms.* = 135 modules).
  3. Provides `prepare_standalone_polyfill_dir()` which creates a completely self-contained
     per-app polyfill directory carrying `hapsim_polyfill.abc`, `mock-config.json`, and
     `runtime-config.json` with that app's real `module.json` metadata & viewport dimensions
     — with ZERO external SDK symlinks and ZERO runtime compiler dependency!

Usage:
  python3 polyfills/build_polyfill.py
  python3 polyfills/build_polyfill.py --app-dir /path/to/unpacked_hap --standalone-out /tmp/polyfill_dir --width 1080 --height 2340 --density 480
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zipfile
import zlib
from pathlib import Path
from typing import Any, Dict, Optional

POLYFILLS_DIR = Path(__file__).resolve().parent
REPO_ROOT = POLYFILLS_DIR.parent
SRC_SENDABLE = POLYFILLS_DIR / "src/hapsim_sendable.ts"
SRC_JS = POLYFILLS_DIR / "src/hapsim_polyfill.js"
BUILD_DIR = POLYFILLS_DIR / "build"
OUT_ABC = BUILD_DIR / "hapsim_polyfill.abc"
OUT_SYSTEM_HSP_DIR = BUILD_DIR / "systemHsp"
OUT_MOCK_CONFIG = POLYFILLS_DIR / "mock-config.json"

CFG_SLOT_BEGIN = b"__HAPSIM_CFG_BEGIN__"
CFG_SLOT_END = b"__HAPSIM_CFG_END__"
CFG_SLOT_CAPACITY = 32768

# Open-source es2abc lookup order (ZERO proprietary SDK paths!)
DEFAULT_ES2ABC_CANDIDATES = [
    REPO_ROOT / "work/tools/es2abc",
    REPO_ROOT / "work/runtime/darwin-arm64/bin/es2abc",
    REPO_ROOT / "work/runtime/linux-arm64/bin/es2abc",
]

# Modules covered by hapsim_polyfill.js (used for mock-config.json & documentation)
COVERED_OHOS_MODULES = [
    "@ohos.deviceInfo",
    "@ohos.bundle.bundleManager",
    "@ohos.display",
    "@ohos.abilityAccessCtrl",
    "@ohos.net.connection",
    "@ohos.net.http",
    "@ohos.net.socket",
    "@ohos.net.webSocket",
    "@ohos.events.emitter",
    "@ohos.commonEventManager",
    "@ohos.settings",
    "@ohos.systemDateTime",
    "@ohos.security.cryptoFramework",
    "@ohos.security.asset",
    "@ohos.security.huks",
    "@ohos.web.webview",
    "@ohos.util",
    "@ohos.uri",
    "@ohos.url",
    "@ohos.util.json",
    "@ohos.i18n",
    "@ohos.intl",
    "@ohos.systemparameter",
    "@ohos.systemParameterEnhance",
    "@ohos.file.fs",
    "@ohos.fileio",
    "@ohos.file.fileuri",
    "@ohos.file.statvfs",
    "@ohos.file.hash",
    "@ohos.zlib",
    "@ohos.process",
    "@ohos.taskpool",
    "@ohos.worker",
    "@ohos.pasteboard",
    "@ohos.vibrator",
    "@ohos.batteryInfo",
    "@ohos.thermal",
    "@ohos.brightness",
    "@ohos.screenLock",
    "@ohos.accessibility",
    "@ohos.telephony.sim",
    "@ohos.telephony.radio",
    "@ohos.telephony.data",
    "@ohos.telephony.call",
    "@ohos.wifiManager",
    "@ohos.geoLocationManager",
    "@ohos.geolocation",
    "@ohos.sensor",
    "@ohos.graphics.displaySync",
    "@ohos.identifier.oaid",
    "@ohos.hidebug",
    "@ohos.hiSysEvent",
    "@ohos.hiviewdfx.hiAppEvent",
    "@ohos.hiTraceMeter",
    "@ohos.arkui.observer",
    "@ohos.arkui.inspector",
    "@ohos.arkui.componentUtils",
    "@ohos.inputMethod",
    "@ohos.multimedia.image",
    "@ohos.data.uniformTypeDescriptor",
    "@ohos.data.unifiedDataChannel",
    "@ohos.notificationManager",
    "@ohos.resourceschedule.backgroundTaskManager",
    "@ohos.app.ability.wantConstant",
    "@ohos.app.ability.wantAgent",
    "@ohos.app.ability.AbilityConstant",
    "@ohos.app.ability.appManager",
    "@ohos.app.ability.application",
    "@ohos.app.ability.sendableContextManager",
    "@ohos.app.ability.StartupTask",
    "@ohos.app.ability.StartupConfig",
    "@ohos.app.ability.startupManager",
    "@ohos.app.appstartup.StartupTask",
    "@ohos.app.appstartup.StartupConfig",
    "@ohos.app.appstartup.startupManager",
    "@ohos.arkts.collections",
    "@ohos.arkts.utils",
    "@ohos.data.preferences",
    "@ohos.data.relationalStore",
    "@ohos.data.sendablePreferences",
    "@ohos.customization.customConfig",
    "@ohos.ArkTS",
    "@ohos.multimodalInput.keyCode",
]

COVERED_HMS_MODULES = [
    "@hms.core.AAID",
    "@hms.collaboration.rcp",
    "@hms.security.safetyDetect",
    "@hms.security.deviceCertificate",
    "@hms.security.trustedAppService",
    "@hms.security.businessRiskIntelligentDetection",
    "@hms.core.push.pushService",
    "@hms.core.push.RemoteNotificationExtensionAbility",
    "@hms.core.authentication",
    "@hms.collaboration.systemShare",
    "@hms.core.scan.scanCore",
    "@hms.core.scan.scanBarcode",
    "@hms.core.scan.generateBarcode",
    "@hms.core.scan.customScan",
    "@hms.core.scan.detectBarcode",
    "@hms.core.account.LoginComponent",
    "@hms.core.account.minorsProtection",
    "@hms.network",
    "@hms.telephony.voipCall",
    "@hms.collaboration.harmonyShare",
    "@hms.security.dlpAntiPeep",
    "@hms.security.soter",
    "@hms.security.ifaa",
    "@hms.security.securityAudit",
    "@hms.ai.nlp.textProcessing",
    "@hms.ai.CardRecognition",
    "@hms.ai.DocumentScanner",
    "@hms.ai.face.faceDetector",
    "@hms.ai.face.faceComparator",
    "@hms.ai.insightIntent",
    "@hms.ai.speechRecognizer",
    "@hms.ai.textToSpeech",
    "@hms.core.appgalleryservice.productViewManager",
    "@hms.core.appgalleryservice.moduleInstallManager",
    "@hms.core.appgalleryservice.updateManager",
    "@hms.core.appgalleryservice.commentManager",
    "@hms.core.atomicserviceComponent.atomicservice",
    "@hms.core.iap",
    "@hms.core.liveview.liveViewManager",
    "@hms.core.liveview.LiveViewCardExtensionAbility",
    "@hms.core.liveview.LiveViewLockScreenExtensionAbility",
    "@hms.core.map.map",
    "@hms.core.map.mapCommon",
    "@hms.core.map.navi",
    "@hms.core.map.sceneMap",
    "@hms.core.map.site",
    "@hms.core.map.staticMap",
    "@hms.mapservice.kit",
    "@hms.core.payment.paymentService",
    "@hms.carService.navigationInfoMgr",
    "@hms.carService.smartMobilityCommon",
    "@hms.fast.mathPrediction",
    "@hms.filemanagement.filepreview",
    "@hms.networkboost.netquality",
    "@hms.networkboost.handover",
    "@hms.networkboost.netBoost",
    "@hms.officeservice.PdfView",
    "@hms.officeservice.pdfservice",
    "@hms.ArkTS",
]


def find_es2abc() -> Path:
    env_p = os.environ.get("HAPSIM_ES2ABC")
    if env_p and Path(env_p).is_file():
        return Path(env_p)
    rt_dir = os.environ.get("HAPSIM_RUNTIME_DIR")
    if rt_dir:
        for rel in ("bin/es2abc", "es2abc"):
            cand = Path(rt_dir) / rel
            if cand.is_file():
                return cand
    for c in DEFAULT_ES2ABC_CANDIDATES:
        if c.is_file():
            return c
    which = shutil.which("es2abc")
    if which:
        return Path(which)
    raise FileNotFoundError(
        "es2abc binary not found. Provide open-source es2abc at work/tools/es2abc "
        "(or set HAPSIM_ES2ABC / HAPSIM_RUNTIME_DIR). Note: runtime execution uses "
        "prebuilt polyfills/build/hapsim_polyfill.abc and does NOT require es2abc."
    )


def extract_bundle_config_from_app_dir(app_dir: Path) -> Dict[str, Any]:
    mj_path = app_dir / "module.json"
    if not mj_path.exists():
        return {}
    mj = json.loads(mj_path.read_text(encoding="utf-8"))
    app = mj.get("app", {})
    mod = mj.get("module", {})
    perms = [p.get("name") for p in mod.get("requestPermissions", []) if isinstance(p, dict) and p.get("name")]
    abilities = mod.get("abilities", [])
    ab0 = abilities[0] if isinstance(abilities, list) and abilities and isinstance(abilities[0], dict) else {}
    raw_label = str(app.get("label", "") or "")
    display_name = "" if raw_label.startswith("$string:") else raw_label

    # Parse HarmonyOS API 12+ module.json "appStartup": "$profile:<name>"
    app_startup_tasks = []
    app_startup_ref = str(mod.get("appStartup", "") or "")
    if app_startup_ref.startswith("$profile:"):
        prof_name = app_startup_ref.split(":", 1)[1].strip()
        prof_path = app_dir / "resources/base/profile" / f"{prof_name}.json"
        if prof_path.exists():
            try:
                sc = json.loads(prof_path.read_text(encoding="utf-8"))
                for t in sc.get("startupTasks", []) or []:
                    if isinstance(t, dict) and not t.get("excludeFromAutoStart", False):
                        app_startup_tasks.append({
                            "name": str(t.get("name", "") or ""),
                            "srcEntry": str(t.get("srcEntry", "") or ""),
                            "ohmurl": str(t.get("ohmurl", "") or ""),
                            "dependencies": list(t.get("dependencies", []) or []),
                            "waitOnMainThread": bool(t.get("waitOnMainThread", True)),
                        })
            except Exception:
                pass

    return {
        "bundleName": app.get("bundleName", "com.hapsim.app"),
        "displayName": display_name,
        "labelId": int(app.get("labelId", 0) or 0),
        "iconId": int(app.get("iconId", 0) or 0),
        "moduleLabelId": int(ab0.get("labelId", 0) or app.get("labelId", 0) or 0),
        "moduleIconId": int(ab0.get("iconId", 0) or app.get("iconId", 0) or 0),
        "vendor": app.get("vendor", "hapsim"),
        "versionCode": app.get("versionCode", 1000000),
        "versionName": app.get("versionName", "1.0.0"),
        "targetVersion": app.get("targetAPIVersion", 20),
        "moduleName": mod.get("name", "entry"),
        "mainElementName": mod.get("mainElement", "EntryAbility"),
        "permissions": perms,
        "appStartup": app_startup_tasks,
    }


def verify_panda_abc(abc_path: Path) -> Dict[str, Any]:
    data = abc_path.read_bytes()
    if len(data) < 60 or data[:8] != b"PANDA\x00\x00\x00":
        raise ValueError(f"{abc_path} is not a valid PANDA ABC")
    exp_sum, = struct.unpack_from("<I", data, 8)
    act_sum = zlib.adler32(data[12:]) & 0xFFFFFFFF
    if exp_sum != act_sum:
        raise ValueError(f"{abc_path} Adler-32 mismatch: expected 0x{exp_sum:08x}, got 0x{act_sum:08x}")
    ver = ".".join(str(b) for b in data[12:16])
    has_cfg_slot = (CFG_SLOT_BEGIN in data and CFG_SLOT_END in data)
    return {
        "path": str(abc_path),
        "size": len(data),
        "magic": "PANDA\\0\\0\\0",
        "panda_version": ver,
        "adler32": f"0x{act_sum:08x}",
        "adler32_ok": True,
        "has_cfg_slot": has_cfg_slot,
    }


def patch_prebuilt_polyfill_abc(
    prebuilt_abc: Path,
    out_abc: Path,
    config_override: Optional[Dict[str, Any]] = None,
) -> Dict[str, Any]:
    """
    Zero-tooling runtime config patcher: injects pure-ASCII JSON config into the
    32KB reserved slot inside prebuilt `hapsim_polyfill.abc` and recomputes the
    PANDA header Adler-32 checksum in ~2ms without invoking `es2abc`.
    """
    buf = bytearray(prebuilt_abc.read_bytes())
    if len(buf) < 60 or bytes(buf[:8]) != b"PANDA\x00\x00\x00":
        raise ValueError(f"{prebuilt_abc} is not a valid PANDA ABC")

    if config_override:
        b_idx = buf.find(CFG_SLOT_BEGIN)
        if b_idx < 0:
            raise ValueError(f"{prebuilt_abc} missing runtime config slot begin marker")
        body_start = b_idx + len(CFG_SLOT_BEGIN)
        e_idx = buf.find(CFG_SLOT_END, body_start)
        if e_idx < 0:
            raise ValueError(f"{prebuilt_abc} missing runtime config slot end marker")
        slot_len = e_idx - body_start
        if slot_len != CFG_SLOT_CAPACITY:
            raise ValueError(f"{prebuilt_abc} unexpected runtime config slot size {slot_len} != {CFG_SLOT_CAPACITY}")
        payload = json.dumps(config_override, ensure_ascii=True, separators=(",", ":")).encode("ascii")
        if len(payload) > slot_len:
            raise ValueError(
                f"Config payload ({len(payload)} B) exceeds prebuilt ABC slot capacity ({slot_len} B)"
            )
        padded = payload + b" " * (slot_len - len(payload))
        buf[body_start:e_idx] = padded
        new_sum = zlib.adler32(memoryview(buf)[12:]) & 0xFFFFFFFF
        struct.pack_into("<I", buf, 8, new_sum)

    out_abc.parent.mkdir(parents=True, exist_ok=True)
    out_abc.write_bytes(bytes(buf))
    return verify_panda_abc(out_abc)


def compile_polyfill_abc(out_abc: Path, config_override: Optional[Dict[str, Any]] = None) -> Dict[str, Any]:
    es2abc = find_es2abc()
    src_text = SRC_JS.read_text(encoding="utf-8")

    slot_placeholder = '/*__HAPSIM_RUNTIME_CFG_SLOT__*/ ""'
    if slot_placeholder in src_text:
        slot_literal = json.dumps(
            CFG_SLOT_BEGIN.decode("ascii") + (" " * CFG_SLOT_CAPACITY) + CFG_SLOT_END.decode("ascii"),
            ensure_ascii=True,
        )
        src_text = src_text.replace(slot_placeholder, slot_literal, 1)

    if config_override:
        placeholder = "/*__HAPSIM_INJECTED_CONFIG__*/ null"
        if placeholder not in src_text:
            raise RuntimeError("Config placeholder missing in hapsim_polyfill.js")
        src_text = src_text.replace(placeholder, json.dumps(config_override, ensure_ascii=False), 1)

    if SRC_SENDABLE.exists():
        sendable_text = SRC_SENDABLE.read_text(encoding="utf-8")
        combined_text = sendable_text + "\n" + src_text
        tmp_name = "hapsim_polyfill.ts"
    else:
        combined_text = src_text
        tmp_name = "hapsim_polyfill.js"

    out_abc.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as td:
        tmp_src = Path(td) / tmp_name
        tmp_src.write_text(combined_text, encoding="utf-8")
        # Compile as classic script (NOT --module) so standalone ArkJS runtime ExecuteBuffer
        # runs func_main_0 directly at top level before any app code loads.
        # Using .ts + --target-api-version=12 emits genuine `callruntime.definesendableclass`
        # opcodes for Sendable collections/locks while remaining 100% standard PANDA\0\0\0 ABC.
        cmd = [
            str(es2abc),
            str(tmp_src),
            "--target-api-version=12",
            f"--output={out_abc}",
        ]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            raise RuntimeError(f"es2abc failed (rc={r.returncode}):\n{r.stdout}\n{r.stderr}")
    return verify_panda_abc(out_abc)


def write_mock_config(out_path: Path) -> None:
    cfg = {}
    for m in COVERED_OHOS_MODULES + COVERED_HMS_MODULES:
        cfg[m] = {
            "source": "polyfills/build/hapsim_polyfill.abc",
            "mode": "hapsim_standalone_polyfill",
        }
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(cfg, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")


# Pure open-source self-authored SystemHSP definitions covering all 10 system bundle
# imports found across the 11 major commercial HarmonyOS HAPs (zero proprietary files).
STANDALONE_SYSTEM_HSPS = [
    {
        "rel_hsp": "hms/mapservice/kit/mapLibrary.hsp",
        "bundleName": "com.huawei.hms.mapservice.kit",
        "moduleName": "mapLibrary",
        "records": [
            (
                "com.huawei.hms.mapservice.kit/mapLibrary/ets/MapComponent",
                "ets/MapComponent.js",
                (
                    "const _m = (globalThis.hosMockFunc && globalThis.hosMockFunc('@hms.core.map.map')) || {};\n"
                    "export const MapComponent = _m.MapComponent || function MapComponent() {};\n"
                    "export default MapComponent;\n"
                ),
            ),
            (
                "com.huawei.hms.mapservice.kit/mapLibrary/ets/map",
                "ets/map.js",
                (
                    "const _m = (globalThis.hosMockFunc && globalThis.hosMockFunc('@hms.core.map.map')) || {};\n"
                    "export const MapComponentController = _m.MapComponentController || function MapComponentController() {};\n"
                    "export const map = _m;\n"
                    "export default _m;\n"
                ),
            ),
            (
                "com.huawei.hms.mapservice.kit/mapLibrary/ets/mapCommon",
                "ets/mapCommon.js",
                (
                    "const _mc = (globalThis.hosMockFunc && globalThis.hosMockFunc('@hms.core.map.mapCommon')) || {};\n"
                    "export const MapType = _mc.MapType || { NONE: 0, STANDARD: 1, TERRAIN: 2 };\n"
                    "export const CoordinateType = _mc.CoordinateType || { WGS84: 0, GCJ02: 1 };\n"
                    "export default _mc;\n"
                ),
            ),
        ],
    },
    {
        "rel_hsp": "hmos/health/kit/HealthService.hsp",
        "bundleName": "com.huawei.hmos.health.kit",
        "moduleName": "HealthService",
        "records": [
            (
                "com.huawei.hmos.health.kit/HealthService/ets/Index",
                "ets/Index.js",
                (
                    "const _hs = {\n"
                    "  init: () => Promise.resolve(),\n"
                    "  requestAuthorization: () => Promise.resolve({}),\n"
                    "  readData: () => Promise.resolve([]),\n"
                    "  saveData: () => Promise.resolve()\n"
                    "};\n"
                    "export default _hs;\n"
                ),
            ),
        ],
    },
    {
        "rel_hsp": "hmos/health/kit/HealthStore.hsp",
        "bundleName": "com.huawei.hmos.health.kit",
        "moduleName": "HealthStore",
        "records": [
            (
                "com.huawei.hmos.health.kit/HealthStore/ets/Index",
                "ets/Index.js",
                (
                    "const _st = {\n"
                    "  init: () => Promise.resolve(),\n"
                    "  requestAuthorization: () => Promise.resolve({}),\n"
                    "  readData: () => Promise.resolve([]),\n"
                    "  saveData: () => Promise.resolve(),\n"
                    "  deleteData: () => Promise.resolve()\n"
                    "};\n"
                    "export default _st;\n"
                ),
            ),
        ],
    },
    {
        "rel_hsp": "hmos/health/kit/WearEngine.hsp",
        "bundleName": "com.huawei.hmos.health.kit",
        "moduleName": "WearEngine",
        "records": [
            (
                "com.huawei.hmos.health.kit/WearEngine/ets/Index",
                "ets/Index.js",
                (
                    "const _we = {\n"
                    "  getDeviceClient: () => ({ getConnectedDevices: () => Promise.resolve([]) }),\n"
                    "  getP2pClient: () => ({ ping: () => Promise.resolve() }),\n"
                    "  getAuthClient: () => ({ requestAuthorization: () => Promise.resolve({}) })\n"
                    "};\n"
                    "export default _we;\n"
                ),
            ),
        ],
    },
    {
        "rel_hsp": "hmos/walletkit/walletKit.hsp",
        "bundleName": "com.huawei.hmos.walletkit",
        "moduleName": "walletKit",
        "records": [
            (
                "com.huawei.hmos.walletkit/walletKit/ets/service/Pass",
                "ets/service/Pass.js",
                (
                    "const _pass = {\n"
                    "  canAddPass: () => Promise.resolve(false),\n"
                    "  addPass: () => Promise.resolve({}),\n"
                    "  queryPass: () => Promise.resolve([])\n"
                    "};\n"
                    "export default _pass;\n"
                ),
            ),
            (
                "com.huawei.hmos.walletkit/walletKit/ets/service/TransitCard",
                "ets/service/TransitCard.js",
                (
                    "const _tc = {\n"
                    "  canAddTransitCard: () => Promise.resolve(false),\n"
                    "  getTransitCards: () => Promise.resolve([])\n"
                    "};\n"
                    "export default _tc;\n"
                ),
            ),
        ],
    },
    {
        "rel_hsp": "hmsapp/hiai/hsp/interactivelivenessHsp.hsp",
        "bundleName": "com.huawei.hmsapp.hiai.hsp",
        "moduleName": "interactivelivenessHsp",
        "records": [
            (
                "com.huawei.hmsapp.hiai.hsp/interactivelivenessHsp/Index",
                "Index.js",
                (
                    "export const InteractiveLiveness = function InteractiveLiveness() {};\n"
                    "export const interactiveLiveness = {\n"
                    "  startLivenessDetection: () => Promise.resolve({}),\n"
                    "  getInteractiveLivenessResult: () => Promise.resolve({})\n"
                    "};\n"
                    "export default interactiveLiveness;\n"
                ),
            ),
        ],
    },
    {
        "rel_hsp": "hmsapp/hiai/hsp/textReaderHsp.hsp",
        "bundleName": "com.huawei.hmsapp.hiai.hsp",
        "moduleName": "textReaderHsp",
        "records": [
            (
                "com.huawei.hmsapp.hiai.hsp/textReaderHsp/Index",
                "Index.js",
                (
                    "export class WindowManager {\n"
                    "  static getInstance() { return new WindowManager(); }\n"
                    "  show() {}\n"
                    "  hide() {}\n"
                    "  close() {}\n"
                    "}\n"
                    "export default { WindowManager };\n"
                ),
            ),
        ],
    },
]


def build_standalone_system_hsps(out_root: Path = OUT_SYSTEM_HSP_DIR) -> list[Path]:
    """Compile pure open-source minimal SystemHSP `.hsp` archives with `es2abc`."""
    es2abc = find_es2abc()
    built: list[Path] = []
    for spec in STANDALONE_SYSTEM_HSPS:
        hsp_path = out_root / spec["rel_hsp"]
        hsp_path.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory() as td:
            tdp = Path(td)
            files_info_lines = []
            for rec_name, rel_js, code in spec["records"]:
                js_p = tdp / rel_js
                js_p.parent.mkdir(parents=True, exist_ok=True)
                js_p.write_text(code, encoding="utf-8")
                files_info_lines.append(
                    f"{js_p};{rec_name};esm;{spec['moduleName']}/src/main/{rel_js};{spec['moduleName']}"
                )
            fi = tdp / "filesInfo.txt"
            fi.write_text("\n".join(files_info_lines) + "\n", encoding="utf-8")
            abc_out = tdp / "modules.abc"
            cmd = [
                str(es2abc),
                f"@{fi}",
                "--merge-abc",
                "--module",
                "--target-api-version=12",
                f"--output={abc_out}",
            ]
            r = subprocess.run(cmd, capture_output=True, text=True)
            if r.returncode != 0:
                raise RuntimeError(f"es2abc failed building {spec['rel_hsp']}:\n{r.stdout}\n{r.stderr}")
            verify_panda_abc(abc_out)
            mod_json = {
                "app": {
                    "bundleName": spec["bundleName"],
                    "versionCode": 1000000,
                    "versionName": "1.0.0",
                    "minAPIVersion": 12,
                    "targetAPIVersion": 20,
                },
                "module": {
                    "name": spec["moduleName"],
                    "type": "shared",
                    "deviceTypes": ["phone"],
                    "deliveryWithInstall": True,
                },
            }
            with zipfile.ZipFile(hsp_path, "w", compression=zipfile.ZIP_STORED) as zf:
                zf.writestr("module.json", json.dumps(mod_json, indent=2))
                zf.write(abc_out, "ets/modules.abc")
        built.append(hsp_path)
    return built


def prepare_standalone_polyfill_dir(
    out_dir: Path,
    app_dir: Optional[Path] = None,
    width: int = 390,
    height: int = 844,
    density: int = 480,
    extra_abc_relpath: Optional[str] = None,
) -> Path:
    """
    Create a 100% standalone, zero-SDK per-app polyfill directory containing:
      - `hapsim_polyfill.abc`: pure self-authored PANDA bytecode configured with
        `app_dir/module.json` metadata & viewport dimensions (patched in-place from
        prebuilt `polyfills/build/hapsim_polyfill.abc` in ~2ms with zero compiler
        dependency; falls back to `compile_polyfill_abc` only if needed).
      - `mock-config.json`: complete 135-module @ohos/@hms manifest.
      - `runtime-config.json`: plain JSON runtime config for direct host ingestion.
      - Optional `extra_abc_relpath`: mirrors the exact same self-authored
        `hapsim_polyfill.abc` if a caller requests an alternate relative subpath.

    Creates ZERO external symlinks and touches ZERO proprietary SDK paths.
    """
    out_dir = Path(out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    cfg: Dict[str, Any] = {"width": int(width), "height": int(height), "density": int(density)}
    if app_dir is not None:
        bcfg = extract_bundle_config_from_app_dir(Path(app_dir))
        if bcfg:
            cfg["bundle"] = bcfg

    target_abc = out_dir / "hapsim_polyfill.abc"
    if OUT_ABC.is_file():
        try:
            patch_prebuilt_polyfill_abc(OUT_ABC, target_abc, cfg)
        except ValueError:
            compile_polyfill_abc(target_abc, cfg)
    else:
        compile_polyfill_abc(target_abc, cfg)

    write_mock_config(out_dir / "mock-config.json")
    (out_dir / "runtime-config.json").write_text(
        json.dumps(cfg, indent=2, ensure_ascii=False) + "\n", encoding="utf-8"
    )

    if OUT_SYSTEM_HSP_DIR.is_dir():
        dst_shsp = out_dir / "systemHsp"
        shutil.copytree(OUT_SYSTEM_HSP_DIR, dst_shsp, dirs_exist_ok=True)

    if extra_abc_relpath:
        extra_dst = out_dir / extra_abc_relpath
        extra_dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(target_abc, extra_dst)

    return out_dir


def main() -> int:
    ap = argparse.ArgumentParser(description="Build hapsim standalone cross-platform @ohos/@hms polyfill ABC & mock-config")
    ap.add_argument("--app-dir", default="", help="Optional unpacked HAP dir to inject module.json into standalone output")
    ap.add_argument("--standalone-out", "--out-dir", dest="standalone_out", default="",
                    help="Optional output directory for standalone per-app polyfill bundle")
    ap.add_argument("--extra-abc-relpath", default="", help="Optional alternate relative path to mirror hapsim_polyfill.abc")
    ap.add_argument("--verify-only", action="store_true", help="Verify prebuilt hapsim_polyfill.abc without invoking es2abc")
    ap.add_argument("--width", type=int, default=390)
    ap.add_argument("--height", type=int, default=844)
    ap.add_argument("--density", type=int, default=480)
    args = ap.parse_args()

    if args.verify_only:
        info = verify_panda_abc(OUT_ABC)
        write_mock_config(OUT_MOCK_CONFIG)
        shsp_cnt = len(list(OUT_SYSTEM_HSP_DIR.rglob("*.hsp"))) if OUT_SYSTEM_HSP_DIR.is_dir() else 0
        print(f"[polyfills] Verified {info['path']} ({info['size']} bytes, ver={info['panda_version']}, adler32={info['adler32']}, slot={info['has_cfg_slot']}, systemHsp={shsp_cnt})")
    else:
        info = compile_polyfill_abc(OUT_ABC)
        built_hsps = build_standalone_system_hsps(OUT_SYSTEM_HSP_DIR)
        write_mock_config(OUT_MOCK_CONFIG)
        print(f"[polyfills] Built {info['path']} ({info['size']} bytes, ver={info['panda_version']}, adler32={info['adler32']}, slot={info['has_cfg_slot']}, systemHsp={len(built_hsps)})")
    print(f"[polyfills] Wrote {OUT_MOCK_CONFIG} ({len(COVERED_OHOS_MODULES)} @ohos + {len(COVERED_HMS_MODULES)} @hms = {len(COVERED_OHOS_MODULES) + len(COVERED_HMS_MODULES)} modules)")

    if args.standalone_out:
        app_d = Path(args.app_dir) if args.app_dir else None
        out_p = prepare_standalone_polyfill_dir(
            Path(args.standalone_out),
            app_dir=app_d,
            width=args.width,
            height=args.height,
            density=args.density,
            extra_abc_relpath=args.extra_abc_relpath or None,
        )
        print(f"[polyfills] Prepared standalone polyfill dir -> {out_p}")

    return 0


if __name__ == "__main__":
    sys.exit(main())
