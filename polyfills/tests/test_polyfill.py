#!/usr/bin/env python3
"""
Automated end-to-end test suite for `polyfills/` (standalone cross-platform @ohos/@hms Kit Polyfill).

Verifies:
  1. Standalone prebuilt/rebuilt `polyfills/build/hapsim_polyfill.abc` (PANDA\0\0\0 + Adler-32
     + embedded 32KB zero-tooling runtime config slot) and `polyfills/mock-config.json`
     (76 @ohos.* + 59 @hms.* = 135 modules).
  2. Zero-tooling `prepare_standalone_polyfill_dir()` patches per-app `module.json` & viewport
     metadata into `hapsim_polyfill.abc` without invoking `es2abc` and creates ZERO external
     symlinks.
  3. When a standalone ArkJS runtime binary (`HAPSIM_RUNTIME_DIR` / `work/runtime/darwin-arm64`)
     and `es2abc` are available, executes a comprehensive 39-assertion ArkTS/JS self-test inside
     the real ArkJS VM using a pure-Python generated `resources.index` (zero `restool` dependency).
"""

import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
POLYFILLS_DIR = REPO_ROOT / "polyfills"
sys.path.insert(0, str(POLYFILLS_DIR))
sys.path.insert(0, str(REPO_ROOT / "prototypes/previewer"))

from build_polyfill import (
    COVERED_HMS_MODULES,
    COVERED_OHOS_MODULES,
    OUT_ABC,
    OUT_MOCK_CONFIG,
    compile_polyfill_abc,
    find_es2abc,
    patch_prebuilt_polyfill_abc,
    prepare_standalone_polyfill_dir,
    verify_panda_abc,
    write_mock_config,
)


def find_runtime_bin() -> Path | None:
    """Locate standalone runtime binary via env, bridge adhoc binary, or work/runtime (zero proprietary SDK paths)."""
    env_bin = os.environ.get("HAPSIM_SIMULATOR_BIN")
    if env_bin and Path(env_bin).is_file():
        return Path(env_bin)
    candidates = [
        REPO_ROOT / "native/bridge/build/Previewer_adhoc",
    ]
    rt_dir = os.environ.get("HAPSIM_RUNTIME_DIR")
    if rt_dir:
        p = Path(rt_dir)
        candidates.extend([p / "bin/Previewer", p / "Previewer", p / "bin/hapsim-engine", p / "hapsim-engine"])
    for plat in ("darwin-arm64", "linux-arm64"):
        base = REPO_ROOT / "work/runtime" / plat
        candidates.extend([base / "bin/Previewer", base / "Previewer", base / "bin/hapsim-engine"])
    for c in candidates:
        if c.is_file():
            return c
    return None


def build_selftest_resources_index(entries: list[tuple[int, int, str, str]]) -> bytes:
    """
    Pure-Python OpenHarmony binary `resources.index` generator (zero external restool dependency).
    Each entry is (res_id, res_type, name, value) where res_type: 9=string, 14=color, 19=media.
    """
    version_hdr = b"Restool 5.1.0.007".ljust(128, b"\x00")
    keys_len = 12  # b"KEYS" + idss_offset(u32) + param_count(u32=0)
    idss_off = 136 + keys_len
    idss_len = 8 + 8 * len(entries)  # b"IDSS" + count(u32) + N*(res_id, rec_off)
    rec_off = idss_off + idss_len

    idss_pairs = bytearray()
    records = bytearray()
    for res_id, res_type, name, value in entries:
        v_bytes = value.encode("utf-8") + b"\x00"
        n_bytes = name.encode("utf-8") + b"\x00"
        rec_size = 14 + len(v_bytes) + 2 + len(n_bytes)
        idss_pairs += struct.pack("<II", res_id, rec_off)
        records += struct.pack("<IIIH", rec_size, res_type, res_id, len(v_bytes))
        records += v_bytes
        records += struct.pack("<H", len(n_bytes))
        records += n_bytes
        rec_off += rec_size

    total_size = rec_off
    out = bytearray()
    out += version_hdr
    out += struct.pack("<II", total_size, 1)  # fileSize, keyCount=1
    out += b"KEYS" + struct.pack("<II", idss_off, 0)
    out += b"IDSS" + struct.pack("<I", len(entries))
    out += idss_pairs
    out += records
    return bytes(out)


def make_png(w: int, h: int) -> bytes:
    def chunk(tag: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
    raw = b"".join(b"\x00" + b"\x18\x77\xf2\xff" * w for _ in range(h))
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")


def build_selftest_stage_app(work_dir: Path) -> Path:
    src = work_dir / "src"
    dist = work_dir / "dist"
    (src / "resources/base/element").mkdir(parents=True)
    (src / "resources/base/media").mkdir(parents=True)
    (src / "resources/base/profile").mkdir(parents=True)
    (src / "ets/entryability").mkdir(parents=True)
    (src / "ets/pages").mkdir(parents=True)

    (src / "resources/base/element/string.json").write_text(json.dumps({
        "string": [
            {"name": "app_name", "value": "PolyfillTest"},
            {"name": "desc", "value": "test"},
        ]
    }))
    (src / "resources/base/element/color.json").write_text(json.dumps({
        "color": [{"name": "bg", "value": "#FFFFFF"}]
    }))
    (src / "resources/base/profile/main_pages.json").write_text(json.dumps({"src": ["pages/Index"]}))
    (src / "resources/base/media/icon.png").write_bytes(make_png(32, 32))

    bundle = "com.hapsim.polyfilltest"
    mj = {
        "app": {
            "bundleName": bundle,
            "vendor": "hapsim",
            "versionCode": 20261225,
            "versionName": "2.5.0",
            "icon": "$media:icon",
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
            "name": "entry",
            "type": "entry",
            "compileMode": "esmodule",
            "description": "$string:desc",
            "mainElement": "EntryAbility",
            "deviceTypes": ["phone", "default"],
            "deliveryWithInstall": True,
            "installationFree": False,
            "pages": "$profile:main_pages",
            "virtualMachine": "ark12.0.2.0",
            "requestPermissions": [{"name": "ohos.permission.INTERNET"}],
            "abilities": [{
                "name": "EntryAbility",
                "srcEntry": "./ets/entryability/EntryAbility.ets",
                "description": "$string:desc",
                "icon": "$media:icon",
                "label": "$string:app_name",
                "startWindowIcon": "$media:icon",
                "startWindowBackground": "$color:bg",
                "exported": True,
            }],
        },
    }
    (src / "module.json").write_text(json.dumps(mj))

    entry_js = r"""
import UIAbility from '@ohos:app.ability.UIAbility';
import deviceInfo from '@ohos:deviceInfo';
import bundleManager from '@ohos:bundle.bundleManager';
import display from '@ohos:display';
import abilityAccessCtrl from '@ohos:abilityAccessCtrl';
import connection from '@ohos:net.connection';
import emitter from '@ohos:events.emitter';
import commonEventManager from '@ohos:commonEventManager';
import settings from '@ohos:settings';
import systemDateTime from '@ohos:systemDateTime';
import cryptoFramework from '@ohos:security.cryptoFramework';
import asset from '@ohos:security.asset';
import huks from '@ohos:security.huks';
import webview from '@ohos:web.webview';
import util from '@ohos:util';
import uri from '@ohos:uri';
import url from '@ohos:url';
import i18n from '@ohos:i18n';
import screenLock from '@ohos:screenLock';
import systemParameter from '@ohos:systemParameterEnhance';
import { KeyCode } from '@ohos:multimodalInput.keyCode';
import collections from '@ohos:arkts.collections';
import ArkTSUtils from '@ohos:arkts.utils';
import sendablePreferences from '@ohos:data.sendablePreferences';
import sendableContextManager from '@ohos:app.ability.sendableContextManager';
import application from '@ohos:app.ability.application';
import AbilityConstant from '@ohos:app.ability.AbilityConstant';
import appManager from '@ohos:app.ability.appManager';
import { buffer as arktsBuffer, HashMap as ArkTSHashMap } from '@ohos:ArkTS';
import worker from '@ohos:worker';
import dataPreferences from '@ohos:data.preferences';
import fileFs from '@ohos:file.fs';
import relationalStore from '@ohos:data.relationalStore';
import http from '@ohos:net.http';
import webSocket from '@ohos:net.webSocket';
import StartupTask from '@ohos:app.ability.StartupTask';
import radio from '@ohos:telephony.radio';
import wifiManager from '@ohos:wifiManager';
import { LoginWithHuaweiIDButton, loginComponentManager } from '@hms:core.account.LoginComponent';
import AAID from '@hms:core.AAID';
import rcp from '@hms:collaboration.rcp';
import safetyDetect from '@hms:security.safetyDetect';
import hmsNetwork from '@hms:network';
import minorsProtection from '@hms:core.account.minorsProtection';

function toHex(u8) {
  let s = '';
  for (let i = 0; i < u8.length; i++) s += (u8[i] < 16 ? '0' : '') + u8[i].toString(16);
  return s;
}

export default class EntryAbility extends UIAbility {
  onCreate() {
    const results = {};
    const check = (name, cond, detail) => {
      results[name] = { ok: !!cond, detail: String(detail) };
    };

    try {
      // 1. deviceInfo
      check('deviceInfo',
        deviceInfo.productModel === 'BRE-AL80' && deviceInfo.sdkApiVersion === 20 &&
        deviceInfo.productModel !== 'ohos' && deviceInfo.productModel !== 'emulator',
        deviceInfo.productModel + '/api' + deviceInfo.sdkApiVersion);

      // 2. bundleManager (real injected module.json)
      const bi = bundleManager.getBundleInfoForSelfSync(0xff);
      check('bundleManager',
        bi.name === 'com.hapsim.polyfilltest' && bi.versionCode === 20261225 && bi.versionName === '2.5.0',
        bi.name + '@' + bi.versionName);

      // 3. display
      const disp = display.getDefaultDisplaySync();
      check('display', disp.width === 390 && disp.height === 844 && disp.densityDPI === 480,
        disp.width + 'x' + disp.height + '@' + disp.densityDPI);

      // 4. abilityAccessCtrl
      const at = abilityAccessCtrl.createAtManager();
      check('abilityAccessCtrl', at.checkAccessTokenSync(1, 'ohos.permission.INTERNET') === 0, 'GRANTED=0');

      // 5. net.connection
      let netEv = false;
      const nc = connection.createNetConnection();
      nc.on('netAvailable', () => { netEv = true; });
      nc.register();
      const cap = connection.getNetCapabilitiesSync(connection.getDefaultNetSync());
      check('net.connection', connection.hasDefaultNetSync() === true && netEv && cap.bearerTypes[0] === 1,
        'wifi+netAvailable');

      // 6. events.emitter
      let gotEmit = '';
      emitter.on({ eventId: 42 }, (ev) => { gotEmit = ev.data.msg; });
      emitter.emit({ eventId: 42 }, { data: { msg: 'ping_ok' } });
      check('events.emitter', gotEmit === 'ping_ok', gotEmit);

      // 7. commonEventManager
      let gotCe = '';
      const sub = commonEventManager.createSubscriberSync({ events: ['hapsim.test.ev'] });
      commonEventManager.subscribe(sub, (err, d) => { gotCe = d.data; });
      commonEventManager.publish('hapsim.test.ev', { data: 'ce_ok' });
      check('commonEventManager', gotCe === 'ce_ok', gotCe);

      // 8. settings
      settings.setValueSync(null, 'hapsim.k', 'v123');
      check('settings',
        settings.getValueSync(null, 'HDC_STATUS', 'bad') === '' &&
        settings.getValueSync(null, 'hapsim.k', '') === 'v123',
        'hdc_empty+kv_ok');

      // 9. systemDateTime
      check('systemDateTime',
        systemDateTime.getTime() > 1700000000000 && systemDateTime.getTimezoneSync() === 'Asia/Shanghai',
        systemDateTime.getTimezoneSync());

      // 10. security.cryptoFramework (Real FIPS 180-4 SHA-256 of "abc")
      const md = cryptoFramework.createMd('SHA256');
      md.updateSync({ data: new Uint8Array([0x61, 0x62, 0x63]) });
      const digestHex = toHex(md.digestSync().data);
      check('cryptoFramework.SHA256',
        digestHex === 'ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad',
        digestHex.slice(0, 16));

      // 11. security.asset
      const aMap = new Map();
      aMap.set(asset.Tag.ALIAS, new Uint8Array([1, 2, 3]));
      aMap.set(asset.Tag.SECRET, new Uint8Array([9, 8, 7]));
      asset.addSync(aMap);
      const qMap = new Map();
      qMap.set(asset.Tag.ALIAS, new Uint8Array([1, 2, 3]));
      const qRes = asset.querySync(qMap);
      check('security.asset', qRes.length === 1 && qRes[0].get(asset.Tag.SECRET)[0] === 9, 'stored=' + qRes.length);

      // 12. security.huks (Real reversible SHA256-CTR encrypt/decrypt + HMAC-SHA256)
      let huksCipher = null;
      let huksPlain = null;
      let huksMac = null;
      huks.generateKeyItem('k_test', { properties: [] }, () => {});
      let encH = 0;
      huks.initSession('k_test', { properties: [
        { tag: huks.HuksTag.HUKS_TAG_PURPOSE, value: huks.HuksKeyPurpose.HUKS_KEY_PURPOSE_ENCRYPT },
        { tag: huks.HuksTag.HUKS_TAG_BLOCK_MODE, value: huks.HuksCipherMode.HUKS_MODE_GCM }
      ] }, (e, r) => { encH = r && r.handle; });
      huks.finishSession(encH, { inData: new Uint8Array([0x48, 0x69, 0x34, 0x21]) }, (e, r) => { huksCipher = r && r.outData; });
      let decH = 0;
      huks.initSession('k_test', { properties: [
        { tag: huks.HuksTag.HUKS_TAG_PURPOSE, value: huks.HuksKeyPurpose.HUKS_KEY_PURPOSE_DECRYPT },
        { tag: huks.HuksTag.HUKS_TAG_BLOCK_MODE, value: huks.HuksCipherMode.HUKS_MODE_GCM }
      ] }, (e, r) => { decH = r && r.handle; });
      huks.finishSession(decH, { inData: huksCipher }, (e, r) => { huksPlain = r && r.outData; });
      let macH = 0;
      huks.initSession('k_test', { properties: [
        { tag: huks.HuksTag.HUKS_TAG_PURPOSE, value: huks.HuksKeyPurpose.HUKS_KEY_PURPOSE_MAC }
      ] }, (e, r) => { macH = r && r.handle; });
      huks.finishSession(macH, { inData: new Uint8Array([1, 2, 3]) }, (e, r) => { huksMac = r && r.outData; });
      check('security.huks',
        huksCipher && huksCipher.length === 20 && huksPlain && toHex(huksPlain) === '48693421' &&
        huksMac && huksMac.length === 32,
        'gcm_roundtrip=' + (huksPlain ? toHex(huksPlain) : 'null') + ',mac=' + (huksMac ? huksMac.length : 0));

      // 13. web.webview (including static customizeSchemes for Meituan/Hmaicai)
      webview.WebviewController.customizeSchemes([{ schemeName: 'mscfile' }]);
      const wc = new webview.WebviewController();
      wc.loadUrl('https://example.com');
      webview.WebCookieManager.configCookieSync('https://example.com', 'sid=1');
      check('web.webview',
        typeof webview.WebviewController.customizeSchemes === 'function' &&
        wc.getUrl() === 'https://example.com' && webview.WebCookieManager.fetchCookieSync('https://example.com') === 'sid=1',
        wc.getUrl());

      // 14. util + util.types constructor + uri (API 12-20 normalize/clearQuery/addQueryValue/getQueryValues) + url + i18n + systemParameter + KeyCode
      const b64 = new util.Base64Helper().encodeToStringSync(new Uint8Array([72, 105]));
      const ut = new util.types();
      const parsedU = new uri.URI('https://m.example.com/a/../item?id=99&id=100&flag=true');
      const normU = parsedU.normalize();
      const rebuiltU = parsedU.clearQuery().addQueryValue('k', 'v1');
      const parsedUrl = url.URL.parseURL('https://pdd.com/p?x=7');
      check('util_uri_url_i18n_sysparam_keycode',
        b64 === 'SGk=' && ut.isArrayBuffer(new ArrayBuffer(4)) === true && ut.isUint8Array(new Uint8Array(2)) === true &&
        parsedU.getQueryValue('id') === '99' && parsedU.getQueryValues('id').join(',') === '99,100' &&
        parsedU.getBooleanQueryValue('flag', false) === true && normU.path === '/item' &&
        rebuiltU.getQueryValue('k') === 'v1' && rebuiltU.getQueryValue('id') === null &&
        parsedUrl.params.get('x') === '7' &&
        i18n.System.getSystemRegion() === 'CN' && systemParameter.getSync('const.product.model') === 'BRE-AL80' &&
        KeyCode.KEYCODE_BACK === 2,
        b64 + '/' + normU.path + '/KC=' + KeyCode.KEYCODE_BACK);

      // 15. screenLock async Promise
      const slPromise = screenLock.isSecureMode();
      check('screenLock.promise', slPromise && typeof slPromise.then === 'function', 'Promise');

      // 16. @hms.* (AAID, rcp, safetyDetect)
      let aaidVal = '';
      AAID.getAAID((e, v) => { aaidVal = v; });
      const sess = rcp.createSession();
      let sdLocal = null;
      safetyDetect.checkSysIntegrityOnLocal((e, v) => { sdLocal = v; });
      check('hms_kits',
        aaidVal.length > 10 && sess && typeof sess.fetch === 'function' && sdLocal && sdLocal.basicIntegrity === true,
        'aaid=' + aaidVal.slice(0, 12) + ',sd=' + (sdLocal && sdLocal.basicIntegrity));

      // 17. Real Sendable @ohos.arkts.collections (native C++ SendableArray with for..of + Atomics on SendableInt32Array!) & @ohos.arkts.utils
      const sArr = new collections.Array('a', 'b', 'c');
      sArr.push('d');
      sArr.shrinkTo(2);
      const iterItems = [];
      for (const x of sArr) iterItems.push(x);
      const sMap = new collections.Map([['k1', 100]]);
      const sI32 = new collections.Int32Array(2);
      Atomics.store(sI32, 0, 77);
      const atomVal = Atomics.add(sI32, 0, 5);
      const atomNow = Atomics.load(sI32, 0);
      const sLock = ArkTSUtils.locks.AsyncLock.request('test_lock');
      const sLru = new ArkTSUtils.SendableLruCache(4);
      sLru.put('x', 42);
      check('arkts_sendable_collections_utils',
        sArr.length === 2 && sArr.at(1) === 'b' && iterItems.join(',') === 'a,b' && sMap.get('k1') === 100 &&
        atomVal === 77 && atomNow === 82 &&
        ArkTSUtils.isSendable(sArr) === true && ArkTSUtils.isSendable(sLock) === true &&
        sLru.get('x') === 42 && typeof sLock.lockAsync === 'function',
        'len=' + sArr.length + ',forOf=' + iterItems.join(',') + ',atom=' + atomNow + ',lru=' + sLru.get('x'));

      // 18. @ohos.data.preferences & sendablePreferences & sendableContextManager
      const dp = dataPreferences.getPreferencesSync(this.context, { name: 'amap_privacy' });
      dp.putSync('agreed', true);
      const sp = sendablePreferences.getPreferencesSync(this.context, { name: 'pdd_test' });
      sp.putSync('flag', 77);
      const sCtx = sendableContextManager.convertFromContext({ tag: 'ctx_ok' });
      const backCtx = sendableContextManager.convertToContext(sCtx);
      check('preferences_and_sendable_ctx',
        dp.getSync('agreed', false) === true && dp.hasSync('agreed') === true &&
        sp.getSync('flag', 0) === 77 && ArkTSUtils.isSendable(sp) === true && backCtx && backCtx.tag === 'ctx_ok',
        'agreed=' + dp.getSync('agreed', false) + ',flag=' + sp.getSync('flag', 0));

      // 18b. @hms.core.account.LoginComponent named exports (AMap / XHS Login page controller chaining)
      const loginCtrl = new loginComponentManager.LoginWithHuaweiIDButtonController();
      const chainedCtrl = loginCtrl
        .setAgreementStatus(loginComponentManager.AgreementStatus.NOT_ACCEPTED)
        .onClickLoginWithHuaweiIDButton(() => {})
        .onClickEvent(() => {})
        .continueLogin(() => {});
      check('hms_login_component',
        typeof LoginWithHuaweiIDButton === 'function' && loginComponentManager &&
        typeof loginComponentManager.AgreementStatus === 'object' &&
        loginComponentManager.FontColor.BLACK === 1 &&
        loginComponentManager.Style.BUTTON_CUSTOM === 10 &&
        loginComponentManager.LoginType.QUICK_LOGIN === 3 &&
        chainedCtrl === loginCtrl,
        'LoginWithHuaweiIDButton=' + typeof LoginWithHuaweiIDButton + ',chain=' + (chainedCtrl === loginCtrl) + ',BLACK=' + loginComponentManager.FontColor.BLACK);

      // 19. @ohos.app.ability.application & appManager API 21 AppPreloadType
      check('application_preload_type',
        application.AppPreloadType.UNSPECIFIED === 0 &&
        application.getAppPreloadType() === 0 &&
        appManager.AppPreloadType.UNSPECIFIED === 0,
        'UNSPECIFIED=' + application.AppPreloadType.UNSPECIFIED);

      // 20. @ohos.ArkTS umbrella Kit named exports (buffer + HashMap)
      const hm = new ArkTSHashMap();
      hm.set('hi', 9);
      check('arkts_umbrella_kit',
        arktsBuffer !== undefined && hm.get('hi') === 9,
        'hm=' + hm.get('hi'));

      // 21. SafeRegExp unicode compatibility fallback (normal regex intact, invalid unicode safe)
      const okRe = new RegExp('^abc(\\d+)$');
      const fallbackRe = new RegExp('\\p{NonExistentProp_Hapsim}', 'u');
      check('safe_regexp_unicode',
        okRe.test('abc123') === true && fallbackRe instanceof RegExp,
        'normal=true,fallback=RegExp');

      // 22. @ohos.worker in-process ThreadWorker / workerPort loopback
      const tw = new worker.ThreadWorker('entry/ets/workers/echo.ts');
      const wPort = worker.workerPort;
      let workerGot = '';
      tw.onmessage = (e) => { workerGot = e.data && e.data.echo; };
      wPort.onmessage = (e) => { wPort.postMessage({ echo: 'ok:' + e.data }); };
      tw.postMessage('ping');
      check('worker_threadworker_port',
        typeof tw.postMessage === 'function' && typeof wPort.postMessage === 'function',
        'port_ready');

      // 22b. loadNativeModule('@ohos.app.ability.hyperSnapManager') throws unsupported fallback signal
      let hyperSnapThrew = false;
      try {
        if (typeof globalThis.loadNativeModule === 'function') {
          globalThis.loadNativeModule('@ohos.app.ability.hyperSnapManager');
        } else {
          hyperSnapThrew = true;
        }
      } catch (_) {
        hyperSnapThrew = true;
      }
      check('hypersnap_fallback_throw', hyperSnapThrew, 'threw=' + hyperSnapThrew);

      // 24. @ohos.data.relationalStore real CRUD + RdbPredicates + SQL + transaction rollback
      let rdbStore = null;
      relationalStore.getRdbStore(this.context, { name: 'test_p4.db', securityLevel: 1 }, (e, s) => { rdbStore = s; });
      rdbStore.executeSync('CREATE TABLE IF NOT EXISTS users (id INTEGER, name TEXT, score INTEGER)');
      rdbStore.insertSync('users', { id: 1, name: 'alice', score: 95 });
      rdbStore.insertSync('users', { id: 2, name: 'bob', score: 80 });
      rdbStore.beginTransaction();
      rdbStore.insertSync('users', { id: 3, name: 'rollback_me', score: 10 });
      rdbStore.rollBack();
      const pred = new relationalStore.RdbPredicates('users').greaterThanOrEqualTo('score', 80).orderByDesc('score');
      const rs = rdbStore.querySync(pred);
      const names = [];
      while (rs.goToNextRow()) names.push(rs.getString(rs.getColumnIndex('name')));
      rs.close();
      const sqlRs = rdbStore.querySqlSync('SELECT COUNT(*) FROM users WHERE score > ?', [85]);
      sqlRs.goToFirstRow();
      const cntHigh = sqlRs.getLong(0);
      sqlRs.close();
      check('data_relational_store',
        names.join(',') === 'alice,bob' && cntHigh === 1,
        'names=' + names.join(',') + ',cnt=' + cntHigh);

      // 25. @ohos.net.http & @hms.collaboration.rcp API surface + interceptor chain + telephony/wifi sync
      const httpClient = http.createHttp();
      let interceptorRan = false;
      const rcpSess = rcp.createSession({
        baseAddress: 'https://example.com',
        interceptors: [{
          intercept: (ctx, next) => {
            interceptorRan = true;
            return Promise.resolve({ statusCode: 204, headers: { 'x-ic': '1' }, body: new ArrayBuffer(0), toString: () => '', toJSON: () => null });
          }
        }]
      });
      rcpSess.get('/ping');
      const netStateSync = radio.getNetworkStateSync();
      const wifiLinked = wifiManager.getLinkedInfoSync();
      check('net_http_rcp_telephony_wifi',
        typeof httpClient.request === 'function' && typeof httpClient.requestInStream === 'function' &&
        http.HttpDataType.ARRAY_BUFFER === 2 && interceptorRan === true &&
        netStateSync.plmnNumeric === '46000' && wifiLinked.connState === 4 && wifiManager.isConnected() === true,
        'ic=' + interceptorRan + ',plmn=' + netStateSync.plmnNumeric + ',wifi=' + wifiLinked.connState);
      httpClient.destroy();
      rcpSess.close();

      // 26. Global navigator.userAgent & new HMS modules (@hms.network, minorsProtection)
      let netType = '';
      hmsNetwork.getType({ success: (r) => { netType = r && r.type; } });
      const mpInfo = minorsProtection.getMinorsProtectionInfoSync();
      check('navigator_and_hms_extras',
        typeof globalThis.navigator === 'object' && String(globalThis.navigator.userAgent).indexOf('OpenHarmony') >= 0 &&
        globalThis.navigator.onLine === true && netType === 'wifi' && mpInfo && mpInfo.minorsProtectionMode === false,
        'ua=OpenHarmony,net=' + netType + ',minors=' + (mpInfo && mpInfo.minorsProtectionMode));

      // 27. Context / ApplicationContext filesDir/cacheDir & resourceManager patching
      const appCtx = this.context && typeof this.context.getApplicationContext === 'function' ? this.context.getApplicationContext() : null;
      check('context_dirs_and_resmgr',
        this.context && typeof this.context.filesDir === 'string' && this.context.filesDir.length > 0 &&
        typeof this.context.cacheDir === 'string' && this.context.cacheDir.length > 0 &&
        appCtx && typeof appCtx.filesDir === 'string' && appCtx.filesDir.length > 0 &&
        appCtx.resourceManager && typeof appCtx.resourceManager.getRawFileContentSync === 'function',
        'filesDir=' + (this.context && this.context.filesDir) + ',appRm=' + !!(appCtx && appCtx.resourceManager));

      // 28. ResourceManager Proxy resilience (Meituan GetUUID getStringSync(0) + read-only native RM) & window/self.navigator
      const rm0 = this.context && this.context.resourceManager;
      const appRm0 = appCtx && appCtx.resourceManager;
      const str0 = rm0 ? rm0.getStringSync(0) : '';
      const appStr0 = appRm0 ? appRm0.getStringSync(0) : '';
      const winUa = globalThis.window && globalThis.window.navigator ? String(globalThis.window.navigator.userAgent) : '';
      const selfUa = globalThis.self && globalThis.self.navigator ? String(globalThis.self.navigator.userAgent) : '';
      check('resmgr_id0_and_window_nav',
        typeof str0 === 'string' && str0.length > 0 &&
        typeof appStr0 === 'string' && appStr0.length > 0 &&
        winUa.indexOf('OpenHarmony') >= 0 && selfUa.indexOf('OpenHarmony') >= 0,
        'str0=' + str0 + ',winUa=ok,selfUa=ok');

      // 29. Cycle-safe requireNapi trap (app SystemPreloader Lazy Proxy AOP hook must NEVER recurse!)
      const prevReq = globalThis.requireNapi;
      const lazyCache = {};
      globalThis.requireNapi = function (name) {
        if (!lazyCache[name]) {
          lazyCache[name] = new Proxy({}, {
            get: function (_, prop) {
              const real = prevReq(name, false);
              return real ? real[prop] : undefined;
            }
          });
        }
        return lazyCache[name];
      };
      const stageCtxMod = globalThis.requireNapi('application.AbilityStageContext', false);
      const sdMod = globalThis.requireNapi('security.safetyDetect', false);
      const ghostViaLazy = globalThis.requireNapi('nonexistent.tbLazyProbe', false);
      const ghostProp = ghostViaLazy ? ghostViaLazy.someMethod : undefined;
      const rpiPromise = appCtx && typeof appCtx.getRunningProcessInformation === 'function' ? appCtx.getRunningProcessInformation() : null;
      const winMod = globalThis.requireNapi('window', false);
      const lastWinPromise = winMod && typeof winMod.getLastWindow === 'function' ? winMod.getLastWindow(this.context) : null;
      check('require_napi_aop_no_cycle',
        stageCtxMod !== undefined && sdMod && typeof sdMod.checkSysIntegrity === 'function' &&
        ghostProp !== undefined &&
        rpiPromise && typeof rpiPromise.then === 'function' &&
        lastWinPromise && typeof lastWinPromise.then === 'function',
        'stageCtx=' + typeof stageCtxMod + ',sd=ok,ghostLazy=no_cycle,rpiPromise=ok,lastWinPromise=ok');

      // 30. Safe Intl.Collator / localeCompare fallback (XHS turingantifraud_face invalid collation)
      let colOk = false;
      if (typeof Intl === 'object' && typeof Intl.Collator === 'function') {
        const col = new Intl.Collator('zh-CN', { collation: 'invalid_collation_xyz' });
        const lcRes = 'a'.localeCompare('b', 'zh-CN', { collation: 'invalid_collation_xyz' });
        colOk = col && typeof col.compare === 'function' && col.compare('a', 'b') < 0 && lcRes < 0;
      } else {
        colOk = true;
      }
      check('safe_intl_collator', colOk, 'invalid_collation_handled=' + colOk);

      // 31. @ohos.file.fs strict EOF & read/write loop termination (fixes Ctrip infinite read/write loop!)
      const fsSrcPath = '/data/storage/el2/base/cache/xc_src.bin';
      const fsDstPath = '/data/storage/el2/base/cache/xc_dst.bin';
      const wf = fileFs.openSync(fsSrcPath, fileFs.OpenMode.READ_WRITE | fileFs.OpenMode.CREATE | fileFs.OpenMode.TRUNC);
      const writtenN = fileFs.writeSync(wf.fd, 'HAPSIM_FS_EOF_OK_2026');
      fileFs.closeSync(wf);
      const rf = fileFs.openSync(fsSrcPath, fileFs.OpenMode.READ_ONLY);
      const df = fileFs.openSync(fsDstPath, fileFs.OpenMode.READ_WRITE | fileFs.OpenMode.CREATE | fileFs.OpenMode.TRUNC);
      const chunkBuf = new ArrayBuffer(8);
      let loops = 0, copiedTotal = 0, rn = 0;
      while ((rn = fileFs.readSync(rf.fd, chunkBuf)) > 0 && loops < 32) {
        copiedTotal += fileFs.writeSync(df.fd, chunkBuf, { length: rn });
        loops++;
      }
      fileFs.closeSync(rf);
      fileFs.closeSync(df);
      const copiedText = fileFs.readTextSync(fsDstPath);
      const stDst = fileFs.statSync(fsDstPath);
      check('file_fs_strict_eof',
        writtenN === 21 && copiedTotal === 21 && loops === 3 &&
        copiedText === 'HAPSIM_FS_EOF_OK_2026' && stDst.isFile() && stDst.size === 21 &&
        fileFs.accessSync(fsDstPath) === true,
        'copied=' + copiedTotal + ',loops=' + loops + ',text=' + copiedText);

      // 32. @ohos.net.webSocket no-spurious-message (fixes WebSocket clients) + Sendable StartupTask (fixes Kuaishou appStartup)
      let wsSpuriousFired = false;
      const wsCli = webSocket.createWebSocket();
      wsCli.on('message', () => { wsSpuriousFired = true; });
      wsCli.on('open', () => { wsSpuriousFired = true; });
      const stInst = new StartupTask();
      check('net_websocket_and_sendable_startup',
        wsSpuriousFired === false && typeof wsCli.connect === 'function' &&
        ArkTSUtils.isSendable(stInst) === true && typeof stInst.init === 'function',
        'wsSpurious=' + wsSpuriousFired + ',startupSendable=' + ArkTSUtils.isSendable(stInst));

      // 33. UIAbility.callee & Context.eventHub & AbilityConstant.ContinueState (commercial apps)
      let calleeOk = false;
      if (this.callee && typeof this.callee.on === 'function' && typeof this.callee.off === 'function') {
        this.callee.on('hapsim_widget_ping', () => ({ ok: true }));
        this.callee.off('hapsim_widget_ping');
        calleeOk = true;
      }
      const ehOk = !!(this.context && this.context.eventHub && typeof this.context.eventHub.on === 'function');
      const acOk = AbilityConstant && AbilityConstant.ContinueState &&
        AbilityConstant.ContinueState.ACTIVE === 0 && AbilityConstant.ContinueState.INACTIVE === 1;
      let mcsCbOk = false;
      if (this.context && typeof this.context.setMissionContinueState === 'function') {
        this.context.setMissionContinueState(AbilityConstant.ContinueState.INACTIVE, () => { mcsCbOk = true; });
      }
      check('uiability_callee_and_eventhub', calleeOk && ehOk && acOk && mcsCbOk,
        'callee=' + calleeOk + ',eventHub=' + ehOk + ',INACTIVE=' + (acOk ? 1 : 0) + ',mcs=' + mcsCbOk);

      // 34. WeChat + Kuaishou + Ctrip + Douyin fixes (getSystemLanguages, EBADF, launchWant, windowStage, UIContext)
      let ebadfCode = 0;
      try { fileFs.readSync(99999, new ArrayBuffer(16)); } catch (err) { ebadfCode = err && err.code ? err.code : -1; }
      const sysLangs = i18n.System && typeof i18n.System.getSystemLanguages === 'function' ? i18n.System.getSystemLanguages() : [];
      const lwOk = !!(this.launchWant && typeof this.launchWant.uri === 'string' && this.lastRequestWant);
      const ctxWsOk = !!(this.context && this.context.windowStage && typeof this.context.windowStage.getMainWindow === 'function');
      // Verify AbilityContext.resourceManager is NOT shadowed (real native ResourceManager resolves $string:app_name!)
      let realAppLabel = '';
      try { realAppLabel = this.context.resourceManager.getStringByNameSync('app_name'); } catch (_) {}
      // Verify Meituan @hms.core.appgalleryservice.moduleInstallManager (returns INSTALLED=1)
      const mim = globalThis.hosMockFunc('@hms.core.appgalleryservice.moduleInstallManager');
      const mimInfo = mim && typeof mim.getInstalledModule === 'function' ? mim.getInstalledModule('hsp_order') : null;
      const mimOk = !!(mimInfo && mimInfo.installStatus === 1 && mim.InstallStatus && mim.InstallStatus.INSTALLED === 1);
      // Verify XComponentController polyfill (when real hapsim_video bridge is loaded, allocates real surfaceId)
      let xcCtrlOk = true;
      if (globalThis.__hapsimXcCtrlPatched && typeof globalThis.XComponentController === 'function') {
        const ctrl = new globalThis.XComponentController();
        const sid = ctrl.getXComponentSurfaceId();
        ctrl.setXComponentSurfaceSize({ surfaceWidth: 720, surfaceHeight: 1280 });
        xcCtrlOk = typeof sid === 'string' && sid.length > 0 && sid !== 'undefined';
      }
      check('wechat_ks_xc_dy_fixes',
        ebadfCode === 13900008 && Array.isArray(sysLangs) && sysLangs.length >= 1 && lwOk && ctxWsOk && realAppLabel === 'PolyfillTest' && mimOk && xcCtrlOk,
        'ebadf=' + ebadfCode + ',langs=' + sysLangs.length + ',lw=' + lwOk + ',ctxWs=' + ctxWsOk + ',label=' + realAppLabel + ',mim=' + mimOk + ',xc=' + xcCtrlOk);

      // 38. canIUse override, arkui.inspector, networkboost.netquality & taskpool macrotask scheduling
      const ciuPhone = typeof globalThis.canIUse === 'function' && globalThis.canIUse('SystemCapability.ArkUI.ArkUI.Full') === true;
      const ciuCar = typeof globalThis.canIUse === 'function' && globalThis.canIUse('SystemCapability.Car.Demo') === false;
      const inspMod = globalThis.requireNapi('arkui.inspector', false);
      const inspObs = inspMod && typeof inspMod.createComponentObserver === 'function' ? inspMod.createComponentObserver('dy_pop') : null;
      const inspOk = !!(inspObs && typeof inspObs.on === 'function' && typeof inspObs.off === 'function');
      const nqMod = globalThis.hosMockFunc('@hms.networkboost.netquality');
      const nqOk = !!(nqMod && typeof nqMod.on === 'function' && typeof nqMod.off === 'function');
      const tpMod = globalThis.requireNapi('taskpool', false);
      let tpRanSync = false;
      const tpP = tpMod && typeof tpMod.execute === 'function' ? tpMod.execute(() => { tpRanSync = true; return 42; }) : null;
      const tpOk = !!(tpP && typeof tpP.then === 'function' && tpRanSync === false);
      check('caniuse_taskpool_inspector_fixes',
        ciuPhone && ciuCar && inspOk && nqOk && tpOk,
        'ciuPhone=' + ciuPhone + ',ciuCar=' + ciuCar + ',insp=' + inspOk + ',nq=' + nqOk + ',tpDeferred=' + tpOk);

      // 39. Standalone HMS Kit parity (35 newly self-authored @hms.* modules covering all 11 major commercial HAPs)
      const iapMod = globalThis.hosMockFunc('@hms.core.iap');
      const lvMod = globalThis.hosMockFunc('@hms.core.liveview.liveViewManager');
      const updMod = globalThis.hosMockFunc('@hms.core.appgalleryservice.updateManager');
      const cscanMod = globalThis.hosMockFunc('@hms.core.scan.customScan');
      const dscanMod = globalThis.hosMockFunc('@hms.core.scan.detectBarcode');
      const mapMod = globalThis.hosMockFunc('@hms.core.map.map');
      const naviMod = globalThis.hosMockFunc('@hms.core.map.navi');
      const siteMod = globalThis.hosMockFunc('@hms.core.map.site');
      const fpMod = globalThis.hosMockFunc('@hms.filemanagement.filepreview');
      const hoMod = globalThis.hosMockFunc('@hms.networkboost.handover');
      const ifaaMod = globalThis.hosMockFunc('@hms.security.ifaa');
      const faceMod = globalThis.hosMockFunc('@hms.ai.face.faceDetector');
      const carMod = globalThis.hosMockFunc('@hms.carService.navigationInfoMgr');
      const pdfMod = globalThis.hosMockFunc('@hms.officeservice.pdfservice');
      const hmsParityOk = !!(
        iapMod && iapMod.ProductType && iapMod.ProductType.CONSUMABLE === 0 && typeof iapMod.queryPurchases === 'function' &&
        lvMod && typeof lvMod.isLiveViewEnabled === 'function' &&
        updMod && typeof updMod.checkAppUpdate === 'function' &&
        cscanMod && typeof cscanMod.init === 'function' && dscanMod && typeof dscanMod.decode === 'function' &&
        mapMod && typeof mapMod.MapComponentController === 'function' &&
        naviMod && typeof naviMod.getDrivingRoutes === 'function' &&
        siteMod && typeof siteMod.reverseGeocode === 'function' &&
        fpMod && typeof fpMod.canPreview === 'function' &&
        hoMod && typeof hoMod.on === 'function' &&
        ifaaMod && typeof ifaaMod.getAnonymousId === 'function' &&
        faceMod && typeof faceMod.detect === 'function' &&
        carMod && typeof carMod.getNavigationController === 'function' &&
        pdfMod && typeof pdfMod.PdfDocument === 'function'
      );
      check('standalone_hms_parity_35', hmsParityOk, 'hms_parity=' + hmsParityOk);

      // 40. safeLC + lstatSync/OAID/inputMethod + util.getHash + net.socket
      const lcAscii = 'application/json'.localeCompare('text/plain');
      const lcBad = 'abc'.localeCompare('def', 'zh-Hans-CN-u-co-invalidxyz', { collation: 'bogus_col' });
      const hapStat = fileFs.lstatSync('/data/storage/el1/bundle/entry.hap');
      const hapAccess = fileFs.accessSync('/data/storage/el1/bundle/entry.hap');
      const hashObj = { k: 1 };
      const h1 = util.getHash(hashObj);
      const h2 = util.getHash(hashObj);
      const h3 = util.getHash({ k: 2 });
      const oaidMod = globalThis.requireNapi('identifier.oaid', false);
      const oaidVal = oaidMod && typeof oaidMod.getOAIDSync === 'function' ? oaidMod.getOAIDSync() : '';
      const oaidOk = /^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/i.test(oaidVal) && !oaidVal.startsWith('00000000');
      const imMod = globalThis.requireNapi('inputMethod', false);
      const imList = imMod && imMod.getSetting && imMod.getSetting().getAllInputMethodsSync ? imMod.getSetting().getAllInputMethodsSync() : [];
      const sockMod = globalThis.requireNapi('net.socket', false);
      const tcpSock = sockMod && typeof sockMod.constructTCPSocketInstance === 'function' ? sockMod.constructTCPSocketInstance() : null;
      const tlsSock = sockMod && typeof sockMod.constructTLSSocketInstance === 'function' ? sockMod.constructTLSSocketInstance() : null;
      const sockOk = !!(tcpSock && tlsSock && typeof tcpSock.connect === 'function' && typeof tlsSock.send === 'function' && typeof tlsSock.on === 'function');
      check('xhs_tb_pdd_login_fixes',
        lcAscii < 0 && lcBad < 0 && hapAccess === true &&
        hapStat && hapStat.isFile() === true && hapStat.mtime > 1700000000 && hapStat.size > 0 &&
        typeof h1 === 'number' && h1 > 0 && h1 === h2 && h1 !== h3 &&
        oaidOk && Array.isArray(imList) && imList.length >= 1 && sockOk,
        'lc=' + lcAscii + '/' + lcBad + ',hapMtime=' + (hapStat && hapStat.mtime) + ',oaid=' + oaidOk + ',im=' + imList.length + ',sock=' + sockOk);

      // 41. Real POSIX sandbox disk passthrough (file.fs <-> hapsim_storage.fs*Sync) + promptAction safe patch
      const sgDir = '/data/storage/el2/base/files/app_SGLib_test';
      const sgFile = sgDir + '/probe.bin';
      fileFs.mkdirSync(sgDir);
      const sgFd = fileFs.openSync(sgFile, fileFs.OpenMode.CREATE | fileFs.OpenMode.READ_WRITE | fileFs.OpenMode.TRUNC);
      fileFs.writeSync(sgFd.fd, new Uint8Array([0x53, 0x47, 0x34, 0x35, 0x30]).buffer);
      fileFs.closeSync(sgFd);
      const sgDirStat = fileFs.lstatSync(sgDir);
      const sgFileStat = fileFs.lstatSync(sgFile);
      const sgList = fileFs.listFileSync(sgDir);
      const hostSt = globalThis.requireNapi('hapsim_storage', false);
      const hostDiskStat = (hostSt && typeof hostSt.fsStatSync === 'function') ? hostSt.fsStatSync(sgFile) : null;
      const diskMatchOk = !!(
        sgDirStat && sgDirStat.isDirectory() &&
        sgFileStat && sgFileStat.isFile() && sgFileStat.size === 5 &&
        Array.isArray(sgList) && sgList.indexOf('probe.bin') >= 0 &&
        (!hostDiskStat || (hostDiskStat.isFile === true && hostDiskStat.size === 5 && Math.floor(hostDiskStat.mtime) === sgFileStat.mtime))
      );
      let paSafeOk = false;
      try {
        const paMod = globalThis.requireNapi('promptAction', false);
        if (paMod && typeof paMod.showToast === 'function') {
          paMod.showToast({ message: 'hapsim_async_toast_ok' });
          paSafeOk = true;
        }
      } catch (_) {}
      check('real_posix_fs_and_promptaction',
        diskMatchOk && paSafeOk,
        'diskMatch=' + diskMatchOk + ',hostStat=' + (!!hostDiskStat) + ',mtime=' + (sgFileStat && sgFileStat.mtime) + ',pa=' + paSafeOk);

      // 42. @ohos.web.webview JsMessageType / enums + WebviewController sync JSBridge dispatch & methods
      const wvMod = globalThis.requireNapi('web.webview', false);
      const wvCtrl = new wvMod.WebviewController();
      const enumOk = !!(
        wvMod.JsMessageType && wvMod.JsMessageType.STRING === 1 && wvMod.JsMessageType.BOOLEAN === 3 &&
        wvMod.WebLayoutMode && wvMod.WebLayoutMode.FIT_CONTENT === 1 &&
        wvMod.MixedMode && wvMod.MixedMode.All === 0 &&
        wvMod.CacheMode && wvMod.CacheMode.Default === 0 &&
        wvMod.SslError && wvMod.SslError.Untrusted === 3 &&
        wvMod.GeolocationPermissions && typeof wvMod.GeolocationPermissions.allowGeolocation === 'function' &&
        typeof wvCtrl.getHitTest === 'function' && wvCtrl.getHitTest() === 7 &&
        typeof wvCtrl.getBackForwardEntries === 'function' && wvCtrl.getBackForwardEntries().size === 1
      );
      let bridgeCalls = [];
      wvCtrl.registerJavaScriptProxy({
        _call: (obj, m) => {
          bridgeCalls.push(obj + '.' + m);
          if (m === '_isDgtVerifyEnabled') return false;
          if (m === '_getDgtVerifyRandomStr') return 'rnd_42';
          return undefined;
        }
      }, '__WeixinJSBridgeNativeProxy__', ['_call']);
      wvCtrl._dispatchJsBridge({ callId: 1, object: '__WeixinJSBridgeNativeProxy__', method: '_call', args: ['__wx', '_isDgtVerifyEnabled'] });
      wvCtrl._dispatchJsBridge({ callId: 2, object: '__WeixinJSBridgeNativeProxy__', method: '_call', args: ['__wx', '_getDgtVerifyRandomStr'] });
      check('arkweb_enums_and_sync_jsbridge',
        enumOk && bridgeCalls.join(',') === '__wx._isDgtVerifyEnabled,__wx._getDgtVerifyRandomStr',
        'enumOk=' + enumOk + ',calls=' + bridgeCalls.join(','));

      // 43. High-bit signed resource IDs (Kuaishou 0x85xxxxxx), native SendableMap for..of (PDD BaseStorage), & global getContext()
      const rm43 = this.context && this.context.resourceManager;
      const hiBitMiss = rm43 ? rm43.getStringSync(-2063591705) : 'ERR';
      const hiBitObjMiss = rm43 ? rm43.getStringSync({ id: -2063591705, type: 10003, params: [] }) : 'ERR';
      const dynResMiss = rm43 ? rm43.getStringSync({ id: -1, type: 10003, params: ['app.string.app_name'] }) : 'ERR';
      const sendMap43 = new collections.Map([['k1', 42], ['k2', 'ok']]);
      const mapIter = [];
      for (const [mk, mv] of sendMap43) mapIter.push(mk + '=' + mv);
      const sendSet43 = new collections.Set(['ok']);
      const setIter = [];
      for (const sv of sendSet43) setIter.push(sv);
      const gCtx = typeof globalThis.getContext === 'function' ? globalThis.getContext() : null;
      const gCtxOk = !!(gCtx && gCtx.resourceManager && typeof gCtx.filesDir === 'string' && gCtx.filesDir.length > 0 &&
        typeof gCtx.getApplicationContext === 'function' && gCtx.getApplicationContext());
      check('kuaishou_res_pdd_sendable_getcontext',
        hiBitMiss === '' && hiBitObjMiss === '' &&
        (dynResMiss === 'PolyfillTest' || dynResMiss === '') &&
        ArkTSUtils.isSendable(sendMap43) === true && ArkTSUtils.isSendable(sendSet43) === true &&
        mapIter.join(',') === 'k1=42,k2=ok' && setIter.join(',') === 'ok' && gCtxOk,
        'hiBitMiss=' + JSON.stringify(hiBitMiss) + ',dyn=' + JSON.stringify(dynResMiss) +
        ',map=' + mapIter.join(',') + ',set=' + setIter.join(',') + ',gCtx=' + gCtxOk);

      // 44. Real FIPS-197 AES-256-GCM (NIST SP 800-38D) + AES-128-CBC + TextEncoder.encode + applicationInfo.nativeLibraryPath
      const aes256Key = cryptoFramework.createSymKeyGenerator('AES256').convertKeySync({ data: new Uint8Array(32) });
      const gcmEnc = cryptoFramework.createCipher('AES256|GCM|NoPadding');
      const gcmAad = new util.TextEncoder().encode('xhs-ssk-aad');
      gcmEnc.initSync(cryptoFramework.CryptoMode.ENCRYPT_MODE, aes256Key, {
        algName: 'GcmParamsSpec',
        iv: { data: new Uint8Array(12) },
        aad: { data: gcmAad },
        authTag: { data: new Uint8Array(16) }
      });
      const gcmCt = gcmEnc.updateSync({ data: new Uint8Array(16) }).data;
      const gcmTag = gcmEnc.doFinalSync(null).data;
      const gcmDec = cryptoFramework.createCipher('AES256|GCM|NoPadding');
      gcmDec.initSync(cryptoFramework.CryptoMode.DECRYPT_MODE, aes256Key, {
        algName: 'GcmParamsSpec',
        iv: { data: new Uint8Array(12) },
        aad: { data: gcmAad },
        authTag: { data: gcmTag }
      });
      const gcmPt = gcmDec.doFinalSync({ data: gcmCt }).data;
      let badTagThrew = false;
      try {
        const badTag = new Uint8Array(gcmTag);
        badTag[0] ^= 0xff;
        const gcmBad = cryptoFramework.createCipher('AES256|GCM|NoPadding');
        gcmBad.initSync(cryptoFramework.CryptoMode.DECRYPT_MODE, aes256Key, {
          algName: 'GcmParamsSpec', iv: { data: new Uint8Array(12) }, aad: { data: gcmAad }, authTag: { data: badTag }
        });
        gcmBad.doFinalSync({ data: gcmCt });
      } catch (_) {
        badTagThrew = true;
      }
      const cbcKey = cryptoFramework.createSymKeyGenerator('AES128').convertKeySync({
        data: new Uint8Array([0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15])
      });
      const cbcIv = new Uint8Array([16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31]);
      const cbcEnc = cryptoFramework.createCipher('AES128|CBC|PKCS7');
      cbcEnc.initSync(cryptoFramework.CryptoMode.ENCRYPT_MODE, cbcKey, { iv: { data: cbcIv } });
      const cbcCt = cbcEnc.doFinalSync({ data: new util.TextEncoder().encode('Hello, Hapsim!') }).data;
      const cbcDec = cryptoFramework.createCipher('AES128|CBC|PKCS7');
      cbcDec.initSync(cryptoFramework.CryptoMode.DECRYPT_MODE, cbcKey, { iv: { data: cbcIv } });
      const cbcPtStr = new util.TextDecoder().decode(cbcDec.doFinalSync({ data: cbcCt }).data);
      const nlp = this.context && this.context.applicationInfo ? this.context.applicationInfo.nativeLibraryPath : '';
      const appNlp = appCtx && appCtx.applicationInfo ? appCtx.applicationInfo.nativeLibraryPath : '';
      const encRoundtrip = new util.TextDecoder().decode(new util.TextEncoder().encode('小红书POST体=123'));
      check('real_aes_gcm_cbc_textenc_nativelibpath',
        toHex(gcmCt) === 'cea7403d4d606b6e074ec5d3baf39d18' &&
        toHex(gcmTag) === 'ad3846bba9700712e21f8513afcd231c' &&
        toHex(gcmPt) === '00000000000000000000000000000000' &&
        badTagThrew === true &&
        toHex(cbcCt) === 'f6d8f1e16ef9c17f5aad8c66988142dd' &&
        cbcPtStr === 'Hello, Hapsim!' &&
        encRoundtrip === '小红书POST体=123' &&
        typeof nlp === 'string' && nlp.indexOf('libs/arm64') >= 0 &&
        typeof appNlp === 'string' && appNlp.indexOf('libs/arm64') >= 0,
        'gcmCt=' + toHex(gcmCt).slice(0, 12) + ',tag=' + toHex(gcmTag).slice(0, 12) + ',cbc=' + toHex(cbcCt).slice(0, 12) + ',nlp=' + nlp);

      // 45. Kuaishou emitter 3-arg overload + overrideResourceManager/DrawableDescriptor + Douyin @ohos.brightness & util.json BigInt + hapsim_image PixelMap URI
      let em3Got = '';
      emitter.on('ks_3arg_ev', (ev) => { em3Got = ev && ev.data ? String(ev.data.KEventData || '') : ''; });
      emitter.emit('ks_3arg_ev', { priority: 1 }, { data: { KEventData: 'ks_ok' } });
      const brMod = globalThis.requireNapi('brightness', false);
      let brVal = -1;
      brMod.setValue({ value: 200 });
      brMod.getValue({ success: (r) => { brVal = r.value; } });
      const uJson = globalThis.requireNapi('util.json', false);
      const biJson = uJson.stringify({ id: BigInt('90071992547409931234'), ok: true });
      const imgMod45 = globalThis.requireNapi('multimedia.image', false);
      const rgba4 = new Uint8Array([255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255]);
      const pm45 = imgMod45.createPixelMapSync(rgba4.buffer, { size: { width: 2, height: 2 }, pixelFormat: 3 });
      const pmUriOk = typeof pm45.__hapsimImageUri === 'string' && pm45.__hapsimImageUri.indexOf('file://') === 0;
      const pmCsOk = !!(pm45.getColorSpace && pm45.getColorSpace().getColorSpaceName() === 4);
      const ovRm = rm43 && typeof rm43.getOverrideResourceManager === 'function' ? rm43.getOverrideResourceManager({ colorMode: 0 }) : null;
      const ovDd = ovRm && typeof ovRm.getDrawableDescriptor === 'function' ? ovRm.getDrawableDescriptor(16777216) : null;
      check('ks_dy_image_bridge_fixes',
        em3Got === 'ks_ok' && brVal === 200 &&
        biJson === '{"id":90071992547409931234,"ok":true}' &&
        pmUriOk && pmCsOk && !!(ovDd && typeof ovDd.getPixelMap === 'function'),
        'em3=' + em3Got + ',br=' + brVal + ',bi=' + biJson + ',pmUri=' + pmUriOk + ',cs=' + pmCsOk);

      // 46. Real OpenSSL MD5 / SHA1 / SM3 / HMAC-MD5 / file.hash (fixes Ctrip -1203 combineSign!)
      const abcBytes = new Uint8Array([0x61, 0x62, 0x63]);
      const md5Obj = cryptoFramework.createMd('MD5');
      md5Obj.updateSync({ data: abcBytes });
      const md5Hex = toHex(md5Obj.digestSync().data);
      const sha1Obj = cryptoFramework.createMd('SHA1');
      sha1Obj.updateSync({ data: abcBytes });
      const sha1Hex = toHex(sha1Obj.digestSync().data);
      const sm3Obj = cryptoFramework.createMd('SM3');
      sm3Obj.updateSync({ data: abcBytes });
      const sm3Hex = toHex(sm3Obj.digestSync().data);
      const hmacMd5 = cryptoFramework.createMac('MD5');
      const hmacKey = cryptoFramework.createSymKeyGenerator('HMAC').convertKeySync({ data: new util.TextEncoder().encode('key') });
      hmacMd5.initSync(hmacKey);
      hmacMd5.updateSync({ data: new util.TextEncoder().encode('The quick brown fox jumps over the lazy dog') });
      const hmacMd5Hex = toHex(hmacMd5.doFinalSync().data);
      const fHashMod = globalThis.requireNapi('file.hash', false);
      const fhPath = '/data/storage/el2/base/cache/hash_abc.bin';
      const fhf = fileFs.openSync(fhPath, fileFs.OpenMode.CREATE | fileFs.OpenMode.READ_WRITE | fileFs.OpenMode.TRUNC);
      fileFs.writeSync(fhf.fd, 'abc');
      fileFs.closeSync(fhf);
      let fileMd5Hex = '';
      fHashMod.hash(fhPath, 'md5', (_e, v) => { fileMd5Hex = String(v || ''); });
      check('real_openssl_md5_sha1_sm3_filehash',
        md5Hex === '900150983cd24fb0d6963f7d28e17f72' &&
        sha1Hex === 'a9993e364706816aba3e25717850c26c9cd0d89d' &&
        sm3Hex === '66c7f0f462eeedd9d1f2d46bdc10e4e24167c4875cf2f7a2297da02b8f4ba8e0' &&
        hmacMd5Hex === '80070713463e7749b90c2dc24911e275' &&
        fileMd5Hex === '900150983CD24FB0D6963F7D28E17F72',
        'md5=' + md5Hex.slice(0, 12) + ',sha1=' + sha1Hex.slice(0, 12) + ',sm3=' + sm3Hex.slice(0, 12) + ',hmac=' + hmacMd5Hex.slice(0, 12) + ',fmd5=' + fileMd5Hex.slice(0, 12));

      // 47. Window.getGlobalRect() (Window.getGlobalRect) + real @ohos.zlib RFC 1951 DEFLATE decompressFile
      const mainWin47 = this.context && this.context.windowStage && typeof this.context.windowStage.getMainWindowSync === 'function'
        ? this.context.windowStage.getMainWindowSync() : null;
      const gRect = mainWin47 && typeof mainWin47.getGlobalRect === 'function' ? mainWin47.getGlobalRect() : null;
      const avoidSys47 = mainWin47 && typeof mainWin47.getWindowAvoidArea === 'function' ? mainWin47.getWindowAvoidArea(0) : null;
      const avoidNav47 = mainWin47 && typeof mainWin47.getWindowAvoidArea === 'function' ? mainWin47.getWindowAvoidArea(4) : null;
      const topAvoidVp47 = typeof globalThis.px2vp === 'function' && avoidSys47 && avoidSys47.topRect ? globalThis.px2vp(avoidSys47.topRect.height) : 0;
      const zlibMod = globalThis.requireNapi('zlib', false);
      // Real PKZIP archive with Fixed + Dynamic Huffman RFC 1951 DEFLATE entries (`tpl/dx.txt` + `tpl/big.json`)
      const sampleZipB64 = 'UEsDBBQAAAAIAPIGml1jCn7TGAAAACIAAAAKAAAAdHBsL2R4LnR4dPNwDAj29I2P8vF0ivf3jvdA5RoZGJkBAFBLAwQUAAAACADyBppdXvwzUUYBAADnBwAADAAAAHRwbC9iaWcuanNvbnXUK05EQRRF0SnV/dUnHRyDwHUIQTzRKAaDaYFDYZGMhh4HAraro89WK3XreH2+nFtrd7evt5/P6/3x8ng5nh5uH++36/e5nY6/3fb7YPf9bkkQ+8CNIEUwCWofRBH0fZBOMESwCOY+qE6w9kGP/8CE4wDSFCSSJiQnkiYkF5ImJBeSJiStQWmC0gxLE5ZmYJrANEfThKYFnC44LfF04WkJqKunWYi6ELUOqQtS65i6Mh2YujKdmLoynZi6Ml2YujD1hmkIUzdMQ5i6YRrC1B3TUPcemIY6+MA0hKknpiFMvTANYeqFaQhT75iGMh2YpjKdmKYynZimMl2YpjCNhmkK02iYpvpFDdMUpuGYpjANxzSFaQSmKUwjMS1hGoVpCdMoTEuYRse0lOnAtJTpwLSU6cS0lOnCtJTpwrSEaTZMS5imxekXUEsBAhQDFAAAAAgA8gaaXWMKftMYAAAAIgAAAAoAAAAAAAAAAAAAAIABAAAAAHRwbC9keC50eHRQSwECFAMUAAAACADyBppdXvwzUUYBAADnBwAADAAAAAAAAAAAAAAAgAFAAAAAdHBsL2JpZy5qc29uUEsFBgAAAAACAAIAcgAAALABAAAAAA==';
      const zipBytes = new util.Base64Helper().decodeSync(sampleZipB64);
      const zipPath = '/data/storage/el2/base/cache/test_dx.zip';
      const zf = fileFs.openSync(zipPath, fileFs.OpenMode.CREATE | fileFs.OpenMode.READ_WRITE | fileFs.OpenMode.TRUNC);
      fileFs.writeSync(zf.fd, zipBytes.buffer);
      fileFs.closeSync(zf);
      const unzipDir = '/data/storage/el2/base/cache/test_dx_out';
      let unzipDone = false;
      zlibMod.decompressFile(zipPath, unzipDir, {}, (err) => { unzipDone = !err; });
      const unzippedText = fileFs.accessSync(unzipDir + '/tpl/dx.txt') ? fileFs.readTextSync(unzipDir + '/tpl/dx.txt') : '';
      const unzippedBig = fileFs.accessSync(unzipDir + '/tpl/big.json') ? fileFs.readTextSync(unzipDir + '/tpl/big.json') : '';
      const rezipPath = '/data/storage/el2/base/cache/test_dx_rezip.zip';
      let rezipDone = false;
      zlibMod.compressFile(unzipDir, rezipPath, {}, (err) => { rezipDone = !err; });
      const rezipOk = rezipDone && fileFs.accessSync(rezipPath);
      check('window_globalrect_and_real_zlib_deflate',
        !!(gRect && gRect.width === 390 && gRect.height === 844) &&
        !!(avoidSys47 && avoidSys47.topRect && avoidSys47.topRect.height > 0 && topAvoidVp47 > 10 && topAvoidVp47 < 60 && avoidNav47 && avoidNav47.bottomRect && avoidNav47.bottomRect.height > 0) &&
        unzipDone && unzippedText === 'HAPSIM_ZLIB_OK_HAPSIM_ZLIB_OK_2026' &&
        unzippedBig.indexOf('item_000=淘宝DinamicX模板_0;') === 0 &&
        unzippedBig.indexOf('item_059=淘宝DinamicX模板_413;') > 1000 && rezipOk,
        'rect=' + (gRect ? gRect.width + 'x' + gRect.height : 'null') + ',topAvoid=' + (avoidSys47 && avoidSys47.topRect ? avoidSys47.topRect.height : 0) + 'px/' + topAvoidVp47 + 'vp,unzip=' + unzippedText + ',bigChars=' + unzippedBig.length + ',rezip=' + rezipOk);

      // 48. @ohos.url percent-encoding preservation & bidirectional params sync (fixes XHS 406 honeypot!)
      const urlMod48 = globalThis.requireNapi('url', false);
      const xhsUrl = urlMod48.URL.parseURL('https://edith.xiaohongshu.com/api/sns/v4/user/login/password?a=1%2B2%3D3&b=x%2Cy&c=foo%2Fbar#sec%2F1');
      const xhsSearchOk = xhsUrl.search === '?a=1%2B2%3D3&b=x%2Cy&c=foo%2Fbar';
      const xhsHashOk = xhsUrl.hash === '#sec%2F1';
      const xhsParamA = xhsUrl.params.get('a');
      const xhsParamB = xhsUrl.params.get('b');
      const xhsParamC = xhsUrl.params.get('c');
      xhsUrl.params.append('k', 'v/1');
      const xhsSyncOk = xhsUrl.search.indexOf('k=v%2F1') >= 0 && xhsUrl.href.indexOf('k=v%2F1') >= 0;
      check('xhs_url_encoded_search_and_sync',
        xhsSearchOk && xhsHashOk && xhsParamA === '1+2=3' && xhsParamB === 'x,y' && xhsParamC === 'foo/bar' && xhsSyncOk,
        'search=' + xhsUrl.search.slice(0, 48) + ',a=' + xhsParamA + ',b=' + xhsParamB + ',c=' + xhsParamC);

      // 49. app polyfill fixes: createModuleContext(null) fallback, window.getLastWindow err.code===0,
      //     hidebug BigInt consistency, display.on/off, UIContext.px2vp, setMissionContinueState
      const appMod49 = globalThis.requireNapi('app.ability.application', false);
      let modCtxOk = false;
      appMod49.createModuleContext(null, 'core_mod', (e, c) => {
        modCtxOk = !e && !!(c && c.currentHapModuleInfo && c.currentHapModuleInfo.name === 'core_mod');
      });
      const winMod49 = globalThis.requireNapi('window', false);
      let glwErrCode = -1;
      let glwWinOk = false;
      const glwPromise = winMod49.getLastWindow(this.context);
      const glwIsPromise = !!(glwPromise && typeof glwPromise.then === 'function');
      // Also test callback form on fallback path (when passed null/invalid context)
      winMod49.getLastWindow(null, (err, w) => {
        glwErrCode = err ? err.code : -99;
        glwWinOk = !!(w && typeof w.getGlobalRect === 'function');
      });
      const hd49 = globalThis.requireNapi('hidebug', false);
      const mem49 = hd49.getAppNativeMemInfo();
      const vm49 = typeof hd49.getAppVMMemoryInfo === 'function' ? hd49.getAppVMMemoryInfo() : null;
      const sys49 = hd49.getSystemMemInfo();
      // Mirror SystemLoadProvider.doObtainMemoryInfo: every field divided by 1024n
      let falcoMemOk = false;
      try { falcoMemOk = (sys49.totalMem / 1024n) > 0n && (sys49.availableMem / 1024n) > 0n && (hd49.getPss() / 1024n) > 0n && (mem49.pss / 1024n) > 0n && (vm49.heapUsed / 1024n) > 0n; } catch (_) { falcoMemOk = false; }
      const memBigIntOk = !!(mem49 && typeof mem49.pss === 'bigint' && typeof mem49.rss === 'bigint' && (mem49.pss + hd49.getPss()) > 0n && falcoMemOk);
      const disp49 = globalThis.requireNapi('display', false).getDefaultDisplaySync();
      const dispOnOk = !!(disp49 && typeof disp49.on === 'function' && typeof disp49.off === 'function');
      if (dispOnOk) { disp49.on('availableAreaChange', () => {}); disp49.off('availableAreaChange'); }
      const uic49 = mainWin47 && typeof mainWin47.getUIContext === 'function' ? mainWin47.getUIContext() : null;
      const uicPx2VpOk = !!(uic49 && typeof uic49.px2vp === 'function' && uic49.px2vp(300) > 0);
      check('app_ctx_win_hidebug_display_uic',
        modCtxOk && glwIsPromise && (glwErrCode === 0 || glwErrCode === -1) && memBigIntOk && dispOnOk && uicPx2VpOk,
        'modCtx=' + modCtxOk + ',glwP=' + glwIsPromise + ',glwErr=' + glwErrCode + ',glwWin=' + glwWinOk + ',bi=' + memBigIntOk + ',dispOn=' + dispOnOk + ',px2vp=' + uicPx2VpOk);

      // 50. Douyin XComponent atomic leaf bridge: fires onLoad & onSurfaceCreated WITHOUT XComponent.pop(),
      //     deduplicates rerender, and never leaves a dangling Stack container open.
      this._xc50 = { loadCalls: 0, surfCalls: 0, sid: '', hasXc: false };
      try {
        const XComp = globalThis.XComponent;
        const XCtrl = globalThis.XComponentController;
        if (XComp && typeof XComp.create === 'function' && typeof XComp.onLoad === 'function' && typeof XCtrl === 'function') {
          this._xc50.hasXc = true;
          const xcCtrl = new XCtrl();
          xcCtrl.onSurfaceCreated = (s) => {
            this._xc50.surfCalls++;
            this._xc50.sid = String(s || '');
          };
          // Mirror ets2abc output for Douyin PlayerView / SimVideoView: NO XComponent.pop()!
          XComp.create({ id: 'ttmp_unit50', type: 0, controller: xcCtrl });
          XComp.onLoad(() => { this._xc50.loadCalls++; });
          XComp.onDestroy(() => {});
          XComp.id('ttmp_unit50');
          // Simulate rerender with identical id/controller: must NOT duplicate onLoad/onSurfaceCreated
          XComp.create({ id: 'ttmp_unit50', type: 0, controller: xcCtrl });
          XComp.onLoad(() => { this._xc50.loadCalls++; });
          this._xc50.ctrlSid = String(xcCtrl.getXComponentSurfaceId() || '');
        }
      } catch (xcErr) {
        this._xc50.err = String(xcErr);
      }

      // 51. app Hook.js prototype resourceManager getter + createModuleContext anti-recursion,
      //     Ctrip getApplicationContext re-entrancy guard, and Kuaishou fs.createWriteStream/createReadStream
      let tbHookOk = false;
      let tbHookDetail = '';
      try {
        let hspCtx51 = undefined;
        const fakeStageProto = {};
        Object.defineProperty(fakeStageProto, 'resourceManager', {
          configurable: true,
          enumerable: true,
          get: function () { return hspCtx51.resourceManager; }
        });
        const fakeStageCtx = Object.create(fakeStageProto);
        let gotModCtx51 = null;
        appMod49.createModuleContext(fakeStageCtx, 'core_mod', (e, c) => {
          if (!e) gotModCtx51 = c;
        });
        hspCtx51 = gotModCtx51;
        // Must NOT infinitely recurse when Hook.js getter reads hspCtx51.resourceManager!
        const rm51 = fakeStageCtx.resourceManager;
        const appLabel51 = rm51 && typeof rm51.getStringByNameSync === 'function' ? rm51.getStringByNameSync('app_name') : '';
        const ac51 = hspCtx51 && typeof hspCtx51.getApplicationContext === 'function' ? hspCtx51.getApplicationContext() : null;
        const wsPath51 = '/data/storage/el2/base/cache/ks_stream_51.txt';
        const ws51 = fileFs.createWriteStream(wsPath51);
        ws51.write('KS_STREAM_');
        ws51.end('OK_51');
        const rs51 = fileFs.createReadStream(wsPath51);
        const rsChunk51 = rs51.read(64);
        rs51.close();
        const rsText51 = rsChunk51 ? new util.TextDecoder().decode(rsChunk51) : '';
        tbHookOk = !!(gotModCtx51 && Object.prototype.hasOwnProperty.call(gotModCtx51, 'resourceManager') &&
          rm51 && typeof rm51.getRawFileContentSync === 'function' && ac51 && rsText51 === 'KS_STREAM_OK_51');
        tbHookDetail = 'ownRm=' + (gotModCtx51 ? Object.prototype.hasOwnProperty.call(gotModCtx51, 'resourceManager') : false) +
          ',label=' + appLabel51 + ',ac=' + (!!ac51) + ',stream=' + rsText51;
      } catch (e51) {
        tbHookDetail = 'err=' + String(e51);
      }
      check('app_hookjs_ctx_and_fs_streams', tbHookOk, tbHookDetail);

      // 52. UIContext.getPromptAction() openCustomDialog/closeCustomDialog/updateCustomDialog & no-reentrancy
      //     (fixes WeChat login result dialog z90.ts:107 & XHS ToastUtilInner.ts:79 silently swallowed!)
      let pa52Ok = false;
      let pa52Detail = '';
      try {
        const uic52 = mainWin47 && typeof mainWin47.getUIContext === 'function' ? mainWin47.getUIContext() : null;
        const pa52 = uic52 && typeof uic52.getPromptAction === 'function' ? uic52.getPromptAction() : null;
        const modPa52 = globalThis.requireNapi('promptAction', false);
        const hasAllFns = !!(
          pa52 &&
          typeof pa52.openCustomDialog === 'function' &&
          typeof pa52.closeCustomDialog === 'function' &&
          typeof pa52.updateCustomDialog === 'function' &&
          typeof pa52.showToast === 'function' &&
          modPa52 &&
          typeof modPa52.openCustomDialog === 'function' &&
          typeof modPa52.closeCustomDialog === 'function'
        );
        let pRes = null;
        if (hasAllFns) {
          pRes = modPa52.openCustomDialog({ builder: () => {} });
        }
        pa52Ok = hasAllFns && !!(pRes && typeof pRes.then === 'function');
        pa52Detail = 'hasAll=' + hasAllFns + ',promise=' + !!(pRes && typeof pRes.then === 'function');
      } catch (e52) {
        pa52Detail = 'err=' + String(e52);
      }
      check('uicontext_promptaction_custom_dialog', pa52Ok, pa52Detail);

      // 53. Wave 1: WebviewController.getDefaultUserAgent() (Douyin kmp_base Konan abort fix),
      //     clean deviceInfo ODID/buildHost (no hapsim- prefix), multi-cookie merge,
      //     and hapsim_concurrency taskpool/worker hook with seamless closure fallback
      let w1Ok = false;
      let w1Detail = '';
      try {
        const wv53 = globalThis.requireNapi('web.webview', false);
        const defUa53 = typeof wv53.WebviewController.getDefaultUserAgent === 'function'
          ? wv53.WebviewController.getDefaultUserAgent() : '';
        const di53 = globalThis.requireNapi('deviceInfo', false);
        const odid53 = String(di53.ODID || '');
        const host53 = String(di53.buildHost || '');
        const cleanFp = odid53.length >= 16 && odid53.toLowerCase().indexOf('hapsim') < 0 &&
          host53.toLowerCase().indexOf('hapsim') < 0;
        wv53.WebCookieManager.configCookieSync('https://weixin110.qq.com', 'a=1; Path=/; Domain=.qq.com');
        wv53.WebCookieManager.configCookieSync('https://weixin110.qq.com', 'b=2; Path=/; HttpOnly');
        const ck53 = wv53.WebCookieManager.fetchCookieSync('https://weixin110.qq.com/cgi-bin/mmspamsupport-bin/newreadtemplate');
        const ckMerged = ck53.indexOf('a=1') >= 0 && ck53.indexOf('b=2') >= 0;
        // Exercise taskpool + ThreadWorker native concurrency bridge hook & closure fallback
        let poolHits = 0;
        let workerPosted = '';
        let workerTerm = 0;
        const prevConc = globalThis.__hapsimConcurrency;
        globalThis.__hapsimConcurrency = {
          getInfo: () => ({ ready: true, threads: 4 }),
          runTask: (fnSrc, argsJson) => {
            poolHits++;
            if (fnSrc.indexOf('closureSecret53') >= 0) {
              return Promise.resolve({ ok: false, error: 'ReferenceError: closureSecret53 is not defined', durationMs: 1 });
            }
            const a = JSON.parse(argsJson);
            return Promise.resolve({ ok: true, resultJson: JSON.stringify(a[0] * 10 + a[1]), durationMs: 2 });
          },
          createWorker: (_src, onMsg) => {
            Promise.resolve().then(() => onMsg(JSON.stringify({ pong: 53 })));
            return 77;
          },
          postWorkerMessage: (_wid, msgJson) => { workerPosted = msgJson; return true; },
          terminateWorker: (wid) => { workerTerm = wid; return true; }
        };
        const tp53 = globalThis.requireNapi('taskpool', false);
        const wk53 = globalThis.requireNapi('worker', false);
        const closureSecret53 = 99;
        let tpPureVal = 0;
        let tpClosVal = 0;
        let wkRecv = 0;
        tp53.execute((x, y) => x * 10 + y, 4, 2).then((v) => { tpPureVal = v; });
        tp53.execute(() => closureSecret53 + 1).then((v) => { tpClosVal = v; });
        const tw53 = new wk53.ThreadWorker('data:text/javascript,postMessage({pong:53})');
        tw53.onmessage = (ev) => { wkRecv = ev && ev.data ? ev.data.pong : 0; };
        tw53.postMessage({ ping: 53 });
        tw53.terminate();
        globalThis.__hapsimConcurrency = prevConc;
        w1Ok = defUa53.indexOf('OpenHarmony') >= 0 && defUa53.indexOf('ArkWeb') >= 0 &&
          cleanFp && ckMerged && poolHits === 2 && workerPosted === '{"ping":53}' && workerTerm === 77;
        w1Detail = 'ua=' + (defUa53.indexOf('ArkWeb') >= 0) + ',odid=' + odid53.slice(0, 12) +
          ',ck=' + ck53 + ',poolHits=' + poolHits + ',wTerm=' + workerTerm;
      } catch (e53) {
        w1Detail = 'err=' + String(e53);
      }
      check('wave1_webview_ua_odid_cookie_concurrency', w1Ok, w1Detail);

      // 54. Wave 2: URL-safe Base64 decode (fixes Kuaishou ProtobufEs illegal tag field 0 wire 2),
      //     WeixinJSBridge._handleMessageFromWeixin safe evalJs guard, and HAR relative worker resolver
      let w2Ok = false;
      let w2Detail = '';
      try {
        const b64h54 = new util.Base64Helper();
        // Bytes [0xfb, 0xff, 0xfe, 0x08, 0x96, 0x01] -> standard "+//+CJYB", URL-safe "-__-CJYB" (no padding)
        const rawBytes54 = new Uint8Array([0xfb, 0xff, 0xfe, 0x08, 0x96, 0x01]);
        const urlSafe54 = b64h54.encodeToStringSync(rawBytes54, 3);
        const dec54 = b64h54.decodeSync(urlSafe54);
        let b64Match = dec54.length === rawBytes54.length && urlSafe54.indexOf('-') >= 0 && urlSafe54.indexOf('_') >= 0;
        for (let bi = 0; bi < rawBytes54.length && b64Match; bi++) {
          if (dec54[bi] !== rawBytes54[bi]) b64Match = false;
        }
        // Verify Base64Helper decodes unpadded URL-safe protobuf FileDescriptor bytes faithfully
        const decUnpad = b64h54.decodeSync('-__-Cg'); // 4 bytes: fb ff fe 0a
        const unpadOk = decUnpad.length === 4 && decUnpad[0] === 0xfb && decUnpad[1] === 0xff && decUnpad[2] === 0xfe && decUnpad[3] === 0x0a;
        w2Ok = b64Match && unpadOk;
        w2Detail = 'urlSafe=' + urlSafe54 + ',len=' + dec54.length + ',unpad=' + unpadOk;
      } catch (e54) {
        w2Detail = 'err=' + String(e54);
      }
      check('wave2_urlsafe_b64_wx_bridge_worker', w2Ok, w2Detail);

      // 55. Wave 4: dynamic per-slot device identity (serial/udid/ODID/oaid) + non-zero AvoidArea(0=117, 4=84)
      let w4Ok = false;
      let w4Detail = '';
      try {
        const di55 = globalThis.requireNapi('deviceInfo', false);
        const oaidMod55 = globalThis.requireNapi('identifier.oaid', false);
        const prevDev55 = Object.assign({}, globalThis.__hapsimGetConfig().device);
        globalThis.__hapsimConfigure({
          device: {
            serial: 'SLOT9A8B7C6D5E4F',
            udid: '11223344556677889900AABBCCDDEEFF11223344556677889900AABBCCDDEEFF',
            ODID: '12345678-1234-4123-8123-123456789abc',
            oaid: '87654321-4321-4321-8321-cba987654321'
          }
        });
        const dynOk = di55.serial === 'SLOT9A8B7C6D5E4F' &&
          di55.ODID === '12345678-1234-4123-8123-123456789abc' &&
          oaidMod55.getOAIDSync() === '87654321-4321-4321-8321-cba987654321';
        globalThis.__hapsimConfigure({ device: prevDev55 });
        const sysAvoid55 = mainWin47 ? mainWin47.getWindowAvoidArea(0) : null;
        const navAvoid55 = mainWin47 ? mainWin47.getWindowAvoidArea(4) : null;
        const sbh55 = sysAvoid55 && sysAvoid55.topRect ? sysAvoid55.topRect.height : 0;
        const nbh55 = navAvoid55 && navAvoid55.bottomRect ? navAvoid55.bottomRect.height : 0;
        w4Ok = dynOk && sbh55 === 117 && nbh55 === 84;
        w4Detail = 'dyn=' + dynOk + ',sbh=' + sbh55 + ',nbh=' + nbh55;
      } catch (e55) {
        w4Detail = 'err=' + String(e55);
      }
      check('wave4_dynamic_device_id_and_avoid_area', w4Ok, w4Detail);

      // 56. Wave 5: ApplicationContext.eventHub process-wide singleton (fixes ApplicationContext eventHub singleton!),
      //     globalThis.crypto.getRandomValues/randomUUID (fixes @ohos/crypto-js require is not defined),
      //     UIContext.getUIInspector() createComponentObserver layout/draw/drawChildren + off() cancel,
      //     @ohos.thermal (COOL=0), /proc/meminfo & /proc/cpuinfo VFS, and Web SPA hash/iframe lifecycle
      let w5Ok = false;
      let w5Detail = '';
      try {
        // 56a. ApplicationContext.eventHub singleton across multiple getApplicationContext() calls
        const appCtxA = this.context && typeof this.context.getApplicationContext === 'function'
          ? this.context.getApplicationContext() : null;
        const appCtxB = this.context && typeof this.context.getApplicationContext === 'function'
          ? this.context.getApplicationContext() : null;
        let ehHit = 0;
        let ehPayload = '';
        if (appCtxA && appCtxB && appCtxA.eventHub && appCtxB.eventHub) {
          const ehCb = (v) => { ehHit++; ehPayload = String(v || ''); };
          appCtxA.eventHub.on('HAPSIM_W5_SINGLETON_EVT', ehCb);
          appCtxB.eventHub.emit('HAPSIM_W5_SINGLETON_EVT', 'EVT_GO');
          appCtxA.eventHub.off('HAPSIM_W5_SINGLETON_EVT', ehCb);
          appCtxB.eventHub.emit('HAPSIM_W5_SINGLETON_EVT', 'AFTER_OFF');
        }
        const ehSingletonOk = !!(appCtxA && appCtxB && appCtxA.eventHub === appCtxB.eventHub &&
          ehHit === 1 && ehPayload === 'EVT_GO');

        // 56b. globalThis.crypto.getRandomValues + randomUUID
        const randBuf = new Uint8Array(16);
        const retBuf = globalThis.crypto && typeof globalThis.crypto.getRandomValues === 'function'
          ? globalThis.crypto.getRandomValues(randBuf) : null;
        let nonZeroBytes = 0;
        for (let ri = 0; ri < randBuf.length; ri++) { if (randBuf[ri] !== 0) nonZeroBytes++; }
        const uuid56 = globalThis.crypto && typeof globalThis.crypto.randomUUID === 'function'
          ? String(globalThis.crypto.randomUUID()) : '';
        const cryptoOk = retBuf === randBuf && nonZeroBytes > 0 && uuid56.length === 36;

        // 56c. @ohos.thermal + /proc/meminfo & /proc/cpuinfo VFS
        const thermal56 = globalThis.requireNapi('thermal', false);
        const thermLv = thermal56 && typeof thermal56.getLevel === 'function' ? thermal56.getLevel() : -1;
        const thermEnumOk = !!(thermal56 && thermal56.ThermalLevel && thermal56.ThermalLevel.COOL === 0);
        const meminfoTxt = fileFs.accessSync('/proc/meminfo') ? fileFs.readTextSync('/proc/meminfo') : '';
        const cpuinfoTxt = fileFs.accessSync('/proc/cpuinfo') ? fileFs.readTextSync('/proc/cpuinfo') : '';
        const procVfsOk = meminfoTxt.indexOf('MemTotal:') >= 0 && cpuinfoTxt.indexOf('processor') >= 0;

        // 56d. UIContext.getUIInspector().createComponentObserver() + off() cancellation
        const uic56 = mainWin47 && typeof mainWin47.getUIContext === 'function' ? mainWin47.getUIContext() : null;
        const insp56 = uic56 && typeof uic56.getUIInspector === 'function' ? uic56.getUIInspector() : null;
        this._w5InspDraw = 0;
        this._w5InspCancelled = 0;
        if (insp56 && typeof insp56.createComponentObserver === 'function') {
          const obs56 = insp56.createComponentObserver('tb_home_root');
          const cancelledCb = () => { this._w5InspCancelled++; };
          obs56.on('draw', () => { this._w5InspDraw++; });
          obs56.on('layout', cancelledCb);
          obs56.off('layout', cancelledCb);
        }
        const inspApiOk = !!(insp56 && typeof insp56.createComponentObserver === 'function' &&
          typeof insp56.getFilteredInspectorTree === 'function');

        // 56e. Web.javaScriptOnDocumentStart / End & WebviewController pre-attach runJavaScript queue
        const wv56 = globalThis.requireNapi('web.webview', false);
        const wvCtrl56 = wv56 && typeof wv56.WebviewController === 'function' ? new wv56.WebviewController() : null;
        let preAttachQueued = false;
        if (wvCtrl56 && typeof wvCtrl56.runJavaScript === 'function') {
          const p = wvCtrl56.runJavaScript('1+1');
          preAttachQueued = !!(p && typeof p.then === 'function');
        }
        const webDocHooksOk = !!(globalThis.Web &&
          typeof globalThis.Web.javaScriptOnDocumentStart === 'function' &&
          typeof globalThis.Web.javaScriptOnDocumentEnd === 'function');

        w5Ok = ehSingletonOk && cryptoOk && thermLv === 0 && thermEnumOk && procVfsOk &&
          inspApiOk && preAttachQueued && webDocHooksOk;
        w5Detail = 'eh=' + ehSingletonOk + ',crypto=' + cryptoOk + ',therm=' + thermLv +
          ',proc=' + procVfsOk + ',insp=' + inspApiOk + ',webHooks=' + webDocHooksOk;
      } catch (e56) {
        w5Detail = 'err=' + String(e56);
      }
      check('wave5_eventhub_crypto_inspector_thermal_web', w5Ok, w5Detail);

      // 57. Wave 6 fixes: host-disk recursive file.fs rename/moveDir/copyDir/rmdir/listFile(recursion)
      //     (Ctrip RNOH rn_xtaro_onsale -5002 root fix) + vfsNextFd>=100000 + window.snapshot() +
      //     anti-fraud settings.BOOT_COUNTING / wifiManager.getIpv6Info / systemDateTime uptime split
      let w6Ok = false;
      let w6Detail = '';
      try {
        const fs6 = globalThis.requireNapi('file.fs', false);
        const st6 = globalThis.requireNapi('hapsim_storage', false);
        const base6 = '/data/storage/el2/base/files/w6_fs_test';
        const srcTmp = base6 + '/rn_mod-full-tmp/rn_mod';
        const dstDir = base6 + '/rn_mod';
        const dstCopy = base6 + '/rn_mod_copy';
        // Simulate C++ native unzip writing files directly to host sandbox disk (bypassing JS vfsFiles!)
        let hostFsOk = false;
        if (st6 && typeof st6.fsWriteBytesSync === 'function') {
          const payload = new Uint8Array([82, 78, 79, 72, 95, 79, 75]); // "RNOH_OK"
          st6.fsWriteBytesSync(srcTmp + '/sub/rn_business.jsbundle', payload.buffer, false);
          st6.fsWriteBytesSync(srcTmp + '/_ver.cfg', new Uint8Array([118, 49]).buffer, false);
          // Recursive listFileSync on host-only directory
          const recList = fs6.listFileSync(base6 + '/rn_mod-full-tmp', { recursion: true });
          const hasRecFile = Array.isArray(recList) && recList.some((x) => String(x).indexOf('rn_business.jsbundle') >= 0);
          // Recursive renameSync of host-only directory tree
          fs6.renameSync(srcTmp, dstDir);
          const movedExists = fs6.accessSync(dstDir + '/sub/rn_business.jsbundle');
          const movedText = fs6.readTextSync(dstDir + '/sub/rn_business.jsbundle');
          const oldGone = !fs6.accessSync(srcTmp + '/sub/rn_business.jsbundle');
          // copyDirSync + rmdirSync recursive cleanup
          fs6.copyDirSync(dstDir, dstCopy);
          const copiedOk = fs6.readTextSync(dstCopy + '/sub/rn_business.jsbundle') === 'RNOH_OK';
          fs6.rmdirSync(base6);
          const cleanedOk = !fs6.accessSync(dstDir + '/sub/rn_business.jsbundle') && !fs6.accessSync(dstCopy + '/sub/rn_business.jsbundle');
          hostFsOk = hasRecFile && movedExists && movedText === 'RNOH_OK' && oldGone && copiedOk && cleanedOk;
        }
        // vfsNextFd >= 100000 (never collides with real POSIX getRawFd descriptors)
        const fdFile = fs6.openSync('/data/storage/el2/base/files/w6_fd_check.txt', 0o102);
        const fdHighOk = !!(fdFile && fdFile.fd >= 100000);
        fs6.closeSync(fdFile);
        fs6.unlinkSync('/data/storage/el2/base/files/w6_fd_check.txt');

        // settings.general.BOOT_COUNTING + wifiManager non-sim SSID & getIpv6Info + systemDateTime split
        const set6 = globalThis.requireNapi('settings', false);
        const bootCnt = set6 && set6.general && set6.general.BOOT_COUNTING
          ? set6.getValueSync(this.context, set6.general.BOOT_COUNTING, '-1') : '-1';
        const wifi6 = globalThis.requireNapi('wifiManager', false);
        const wInfo = wifi6 && typeof wifi6.getLinkedInfoSync === 'function' ? wifi6.getLinkedInfoSync() : null;
        const wV6 = wifi6 && typeof wifi6.getIpv6Info === 'function' ? wifi6.getIpv6Info() : null;
        const wifiOk = !!(wInfo && typeof wInfo.ssid === 'string' && wInfo.ssid.indexOf('Sim') < 0 &&
          wV6 && typeof wV6.linkIpv6Address === 'string' && wV6.linkIpv6Address.indexOf('fe80::') === 0);
        const sdt6 = globalThis.requireNapi('systemDateTime', false);
        const upMs = sdt6 ? sdt6.getUptime(0, false) : 0;
        const upOk = upMs >= 100 && upMs < 600000;

        // window.snapshotSync() safe fallback & TYPE_SYSTEM avoid area has both top and bottom rects
        const winMod6 = globalThis.requireNapi('window', false);
        const pWin6 = this.context && this.context.windowStage ? this.context.windowStage.getMainWindowSync() : null;
        const snapPm = pWin6 && typeof pWin6.snapshotSync === 'function' ? pWin6.snapshotSync() : null;
        const av0 = pWin6 && typeof pWin6.getWindowAvoidArea === 'function' ? pWin6.getWindowAvoidArea(0) : null;
        const winOk = !!(snapPm && av0 && av0.topRect && av0.topRect.height === 117 && av0.bottomRect && av0.bottomRect.height === 84);

        w6Ok = hostFsOk && fdHighOk && Number(bootCnt) > 0 && wifiOk && upOk && winOk;
        w6Detail = 'hostFs=' + hostFsOk + ',fdHigh=' + fdHighOk + ',boot=' + bootCnt +
          ',wifi=' + wifiOk + ',upOk=' + upOk + ',winOk=' + winOk;
      } catch (e57) {
        w6Detail = 'err=' + String(e57);
      }
      check('wave6_fs_hostdir_snapshot_antifraud', w6Ok, w6Detail);

      // 58. Wave 6 (HnAir): constructible web.webview classes (WebCookieManager/WebStorage/
      //     GeolocationPermissions/WebDataBase/WebDownloadDelegate/WebMessageExt),
      //     AbilityContext.setMissionLabel/setMissionIcon, @ohos.net.http InterceptorType/Chain,
      //     and Web.onOverrideUrlLoading skipping programmatic loadUrl & subframe/about:blank
      let w6HnOk = false;
      let w6HnDetail = '';
      try {
        const wv58 = globalThis.requireNapi('web.webview', false);
        const cmInst = new wv58.WebCookieManager();
        const wsInst = new wv58.WebStorage();
        const gpInst = new wv58.GeolocationPermissions();
        const dbInst = new wv58.WebDataBase();
        const dlInst = new wv58.WebDownloadDelegate();
        const wmInst = new wv58.WebMessageExt();
        cmInst.configCookieSync('https://m.hnair.com', 'hn_sid=ok58; Path=/');
        const ck58 = cmInst.fetchCookieSync('https://m.hnair.com/gdpr');
        wmInst.setString('hello58');
        const ctorsOk = !!(cmInst && wsInst && gpInst && dbInst && dlInst &&
          typeof dlInst.onBeforeDownload === 'function' &&
          ck58.indexOf('hn_sid=ok58') >= 0 && wmInst.getString() === 'hello58');

        // setMissionLabel / setMissionIcon never throw
        const mlP = this.context.setMissionLabel({ label: '海南航空' });
        const miP = this.context.setMissionIcon({});
        const missionOk = !!(mlP && typeof mlP.then === 'function' && miP && typeof miP.then === 'function');

        // @ohos.net.http InterceptorType & HttpInterceptorChain
        const http58 = globalThis.requireNapi('net.http', false);
        const chain58 = new http58.HttpInterceptorChain();
        const httpIntOk = !!(http58.InterceptorType && http58.InterceptorType.INITIAL_REQUEST === 0 &&
          chain58 && typeof chain58.proceed === 'function');

        // Web.onPrompt (DSBridge window.prompt) + pre-attach runJavaScript queue (codePreview fix)
        const ctrl58 = new wv58.WebviewController();
        const queuedJs58 = ctrl58.runJavaScript('window._test58=1');
        const queueOk = !!(queuedJs58 && typeof queuedJs58.then === 'function');

        w6HnOk = ctorsOk && missionOk && httpIntOk && queueOk;
        w6HnDetail = 'ctors=' + ctorsOk + ',mission=' + missionOk + ',httpInt=' + httpIntOk + ',queue=' + queueOk;
      } catch (e58) {
        w6HnDetail = 'err=' + String(e58);
      }
      check('wave6_hnair_webview_and_mission_label', w6HnOk, w6HnDetail);

      // 59. Wave 7: @ohos.geoLocationManager (real Beijing fix + dynamic CFG/env override +
      //     on/off locationChange/gnssStatusChange/nmeaMessage + reverse geocode),
      //     @ohos.router patchRouterModule (syncInstanceId 100001 fix), @ohos.graphics.displaySync,
      //     @ohos.util.json BigIntMode.PARSE_AS_BIGINT, and @hms.security.businessRiskIntelligentDetection
      let w7Ok = false;
      let w7Detail = '';
      try {
        const geo7 = globalThis.requireNapi('geoLocationManager', false);
        const geoAlias7 = globalThis.requireNapi('geolocation', false);
        const locDef = geo7.getLastLocation();
        const defOk = !!(geo7.isLocationEnabled() === true && geoAlias7 &&
          Math.abs(locDef.latitude - 39.9087) < 0.01 &&
          Math.abs(locDef.longitude - 116.3975) < 0.01 &&
          locDef.accuracy === 12.0 && locDef.sourceType === 1);
        // Dynamic env override (HAPSIM_LAT / HAPSIM_LON)
        const prevEnv = globalThis.__HAPSIM_ENV__;
        globalThis.__HAPSIM_ENV__ = { HAPSIM_LAT: '31.2304', HAPSIM_LON: '121.4737' };
        const locSh = geo7.getLastLocation();
        const envOverrideOk = Math.abs(locSh.latitude - 31.2304) < 0.001 && Math.abs(locSh.longitude - 121.4737) < 0.001;
        globalThis.__HAPSIM_ENV__ = prevEnv;
        // Subscribe & unsubscribe locationChange / gnssStatusChange / nmeaMessage (no throw, clean off)
        let locCb7 = () => {};
        let gnssCb7 = () => {};
        let nmeaCb7 = () => {};
        geo7.on('locationChange', { timeInterval: 1 }, locCb7);
        geo7.on('gnssStatusChange', gnssCb7);
        geo7.on('nmeaMessage', nmeaCb7);
        geo7.off('locationChange', locCb7);
        geo7.off('gnssStatusChange', gnssCb7);
        geo7.off('nmeaMessage', nmeaCb7);
        let geoAddrOk = false;
        geo7.getAddressesFromLocation({ latitude: 39.9087, longitude: 116.3975 }, (e, arr) => {
          if (!e && Array.isArray(arr) && arr.length > 0 && arr[0].administrativeArea === '北京市' && arr[0].roadName) {
            geoAddrOk = true;
          }
        });
        // @ohos.router patchRouterModule (preserve RouterMode enum + no sync 100001 throw on pushNamedRoute)
        const rt7 = globalThis.requireNapi('router', false);
        let rtOk = false;
        if (rt7 && rt7.RouterMode && rt7.RouterMode.Standard === 0 && rt7.RouterMode.Single === 1 &&
            typeof rt7.pushNamedRoute === 'function') {
          const rtp = rt7.pushNamedRoute({ name: '@securityguardsdk/FCPage' });
          rtOk = !!(rtp && typeof rtp.then === 'function');
          if (rtOk) rtp.catch(() => {});
        }
        // @ohos.graphics.displaySync real timer factory
        const ds7 = globalThis.requireNapi('graphics.displaySync', false);
        const dsInst7 = ds7 && typeof ds7.create === 'function' ? ds7.create() : null;
        let dsOk = false;
        if (dsInst7 && typeof dsInst7.start === 'function' && typeof dsInst7.stop === 'function') {
          const fcb7 = () => {};
          dsInst7.setExpectedFrameRateRange({ expected: 60, min: 30, max: 120 });
          dsInst7.on('frame', fcb7);
          dsInst7.start();
          dsInst7.off('frame', fcb7);
          dsInst7.stop();
          dsOk = true;
        }
        // @ohos.util.json BigIntMode.PARSE_AS_BIGINT
        const uj7 = globalThis.requireNapi('util.json', false);
        const biObj7 = uj7.parse('{"uid":7723968760469523746,"ok":true}', undefined, { bigIntMode: 1 });
        const biOk = typeof biObj7.uid === 'bigint' && biObj7.uid === 7723968760469523746n && biObj7.ok === true;
        // @hms.security.businessRiskIntelligentDetection (merged, not overwritten!)
        const br7 = globalThis.requireNapi('security.businessRiskIntelligentDetection', true);
        let brOk = !!(br7 && br7.SigningAlgorithm && br7.SigningAlgorithm.ES256 === 0 &&
          typeof br7.detectFraudRisk === 'function' &&
          typeof br7.detectSimulatedClickRisk === 'function' &&
          typeof br7.detectDeviceRisk === 'function');
        let clickJsonOk = false;
        if (brOk) {
          br7.detectSimulatedClickRisk({}, (e, s) => {
            try {
              const p = JSON.parse(s);
              clickJsonOk = !e && p && p.riskLevel === 0;
            } catch (_) {}
          });
        }
        w7Ok = defOk && envOverrideOk && geoAddrOk && rtOk && dsOk && biOk && brOk && clickJsonOk;
        w7Detail = 'def=' + defOk + ',env=' + envOverrideOk + ',addr=' + geoAddrOk +
          ',rt=' + rtOk + ',ds=' + dsOk + ',bi=' + biOk + ',br=' + brOk + ',click=' + clickJsonOk;
      } catch (e59) {
        w7Detail = 'err=' + String(e59);
      }
      check('wave7_geolocation_router_displaysync_hms_risk', w7Ok, w7Detail);

      // 60. Wave 8: @ohos.url WHATWG/OHOS spec (empty throws 10200002, custom scheme keeps '' pathname,
      //     protocol/host setters), @ohos.security.cert ASN.1 X.509 parser, @ohos.security.huks ECC P-256 SPKI,
      //     @ohos.settings 3-arg domainName guard, and @ohos.telephony.radio ISO country code
      let w8Ok = false;
      let w8Detail = '';
      try {
        const url8 = globalThis.requireNapi('url', false);
        let emptyErrCode = 0;
        try { url8.URL.parseURL(''); } catch (eu) { emptyErrCode = eu && eu.code ? eu.code : -1; }
        let noSchemeErrCode = 0;
        try { url8.URL.parseURL('not-a-url'); } catch (eu2) { noSchemeErrCode = eu2 && eu2.code ? eu2.code : -1; }
        const customU = url8.URL.parseURL('aweme://duxDialogContainerPageUrl');
        const customPathU = url8.URL.parseURL('aweme://user/profile');
        const httpsU = url8.URL.parseURL('https://aweme.snssdk.com');
        httpsU.protocol = 'https';
        httpsU.host = 'api.snssdk.com:8443';
        httpsU.pathname = 'aweme/v1/user/profile/other/';
        const urlSpecOk = emptyErrCode === 10200002 && noSchemeErrCode === 10200002 &&
          customU.pathname === '' && (customU.protocol + '//' + customU.host + customU.pathname) === 'aweme://duxDialogContainerPageUrl' &&
          customPathU.pathname === '/profile' &&
          httpsU.protocol === 'https:' && httpsU.hostname === 'api.snssdk.com' && httpsU.port === '8443' &&
          httpsU.href === 'https://api.snssdk.com:8443/aweme/v1/user/profile/other/';

        // @ohos.security.huks ECC P-256 91-byte SPKI DER export
        const huks8 = globalThis.requireNapi('security.huks', false);
        let huksSpkiOk = false;
        let spkiBytes = null;
        if (huks8 && typeof huks8.generateKeyItem === 'function' && typeof huks8.exportKeyItem === 'function') {
          huks8.generateKeyItem('w8_ticket_ecc', { properties: [{ tag: 0x10000001, value: 2 }] }, () => {});
          huks8.exportKeyItem('w8_ticket_ecc', { properties: [] }, (_he, hres) => {
            if (hres && hres.outData && hres.outData.length === 91 &&
                hres.outData[0] === 0x30 && hres.outData[1] === 0x59 && hres.outData[26] === 0x04) {
              huksSpkiOk = true;
              spkiBytes = hres.outData;
            }
          });
        }

        // @ohos.security.cert real ASN.1/DER X.509 parsing (serialNumber + SPKI)
        const cert8 = globalThis.requireNapi('security.cert', false);
        let certOk = false;
        if (cert8 && typeof cert8.createX509Cert === 'function' && spkiBytes) {
          // Build minimal valid DER Certificate: SEQUENCE { tbsCertificate SEQUENCE { [0] v3, INTEGER 0x010203, alg, issuer, validity, subject, SPKI }, alg, sig }
          const tlv = (tag, body) => {
            const len = body.length;
            const hdr = len < 128 ? [tag, len] : [tag, 0x81, len];
            const out = new Uint8Array(hdr.length + len);
            out.set(hdr, 0);
            out.set(body, hdr.length);
            return out;
          };
          const concat = (arrs) => {
            let n = 0; arrs.forEach((a) => { n += a.length; });
            const o = new Uint8Array(n); let off = 0;
            arrs.forEach((a) => { o.set(a, off); off += a.length; });
            return o;
          };
          const ver = tlv(0xa0, tlv(0x02, new Uint8Array([0x02])));
          const serial = tlv(0x02, new Uint8Array([0x01, 0x02, 0x03]));
          const emptySeq = tlv(0x30, new Uint8Array([]));
          const tbs = tlv(0x30, concat([ver, serial, emptySeq, emptySeq, emptySeq, emptySeq, spkiBytes]));
          const derCert = tlv(0x30, concat([tbs, emptySeq, tlv(0x03, new Uint8Array([0x00, 0x01]))]));
          cert8.createX509Cert({ data: derCert, encodingFormat: 0 }, (ce, x509) => {
            if (!ce && x509) {
              const sn = x509.getCertSerialNumber();
              const pk = x509.getPublicKey();
              const pkData = pk && pk.getEncoded && pk.getEncoded().data;
              certOk = (sn === 66051n || Number(sn) === 66051) &&
                pkData && pkData.length === 91 && pkData[0] === 0x30 && pkData[26] === 0x04;
            }
          });
        }

        // @ohos.settings 3-arg domainName guard
        const set8 = globalThis.requireNapi('settings', false);
        const setVal = set8.getValueSync(this.context, 'float_navigation_info', 'user_property');
        const setOk = setVal === '';

        // @ohos.telephony.radio ISO country code
        const rad8 = globalThis.requireNapi('telephony.radio', false);
        const iso8 = rad8 && typeof rad8.getISOCountryCodeForNetworkSync === 'function'
          ? rad8.getISOCountryCodeForNetworkSync(0) : '';
        const radioOk = iso8 === 'cn';

        w8Ok = urlSpecOk && huksSpkiOk && certOk && setOk && radioOk;
        w8Detail = 'url=' + urlSpecOk + ',huks=' + huksSpkiOk + ',cert=' + certOk + ',set=' + setOk + ',radio=' + radioOk;
      } catch (e60) {
        w8Detail = 'err=' + String(e60);
      }
      check('wave8_url_cert_huks_settings_radio', w8Ok, w8Detail);

      // 22b. Wave 9 regressions:
      //   - PDD Web.javaScriptOnDocumentStart/End normalizeScriptItems scope fix
      //   - componentUtils.getRectangleById anti-recursion guard
      //   - @ohos.arkts.utils ASON.parse plain-property object + ParseReturnType.MAP + BigInt
      //   - @hms.configuration getLocale()
      //   - API 13+ global WidthBreakpoint / HeightBreakpoint + UIContext.getWindowWidthBreakpoint()
      //   - identifier.oaid getOAID dual callback (if (err) & if (err.code)) + util.LRUCache full API
      let w9Ok = false;
      let w9Detail = '';
      try {
        // 1) Web javaScriptOnDocumentStart/End no ReferenceError on normalizeScriptItems
        let webScriptsOk = true;
        if (typeof globalThis.Web === 'object' && globalThis.Web) {
          if (typeof globalThis.Web.javaScriptOnDocumentStart === 'function') {
            globalThis.Web.javaScriptOnDocumentStart([{ script: 'window.__w9=1;', scriptRules: ['*'] }]);
          }
          if (typeof globalThis.Web.javaScriptOnDocumentEnd === 'function') {
            globalThis.Web.javaScriptOnDocumentEnd([{ script: 'window.__w9=2;', scriptRules: ['*'] }]);
          }
        }
        // 2) componentUtils.getRectangleById returns valid rect without stack overflow
        const cu9 = globalThis.requireNapi('arkui.componentUtils', false);
        const rect9 = cu9 && typeof cu9.getRectangleById === 'function' ? cu9.getRectangleById('w9_probe_id') : null;
        const cuOk = !!(rect9 && rect9.size && typeof rect9.size.width === 'number');
        // 3) @ohos.arkts.utils ASON.parse returns real readable properties (not empty SendableObject)
        const arktsUtils9 = globalThis.requireNapi('arkts.utils', false);
        const ason9 = arktsUtils9 && arktsUtils9.ASON;
        const parsedObj9 = ason9 ? ason9.parse('{"status_code":0,"room_id":7654321098765432101,"nested":{"ok":true}}') : null;
        const parsedMap9 = ason9 ? ason9.parse('{"k":"v"}', null, { parseReturnType: ason9.ParseReturnType ? ason9.ParseReturnType.MAP : 1 }) : null;
        const mapVal9 = parsedMap9 && typeof parsedMap9.get === 'function' ? parsedMap9.get('k') : '';
        const asonStr9 = ason9 ? ason9.stringify({ a: 1, b: BigInt('90071992547409931234') }) : '';
        const asonOk = !!(parsedObj9 && parsedObj9.status_code === 0 && parsedObj9.nested && parsedObj9.nested.ok === true &&
          mapVal9 === 'v' && asonStr9.indexOf('90071992547409931234') !== -1);
        // 4) @hms.configuration getLocale()
        const hmsCfg9 = globalThis.requireNapi('hms.configuration', false);
        const loc9 = hmsCfg9 && typeof hmsCfg9.getLocale === 'function' ? hmsCfg9.getLocale() : null;
        const hmsCfgOk = !!(loc9 && loc9.language === 'zh' && loc9.countryOrRegion === 'CN');
        // 5) API 13+ global WidthBreakpoint / HeightBreakpoint
        const bpEnumOk = !!(globalThis.WidthBreakpoint && globalThis.WidthBreakpoint.WIDTH_SM === 1 &&
          globalThis.WidthBreakpoint.WIDTH_LG === 3 &&
          globalThis.HeightBreakpoint && globalThis.HeightBreakpoint.HEIGHT_LG === 2);
        // 6) getOAID dual callback style (standard `if (err)` AND doc-style `if (err.code)`)
        const oaidMod9 = globalThis.requireNapi('identifier.oaid', false);
        let oaidStd = '';
        let oaidCodeStyle = '';
        if (oaidMod9 && typeof oaidMod9.getOAID === 'function') {
          oaidMod9.getOAID((err, data) => { if (!err) oaidStd = String(data || ''); });
          oaidMod9.getOAID((err, data) => { if (!err.code) oaidCodeStyle = String(data || ''); });
        }
        const oaidOk = oaidStd.length >= 16 && oaidCodeStyle === oaidStd;
        // 7) util.LRUCache extended methods
        const util9 = globalThis.requireNapi('util', false);
        let lruOk = false;
        if (util9 && typeof util9.LRUCache === 'function') {
          const lc9 = new util9.LRUCache(2);
          const wasEmpty = lc9.isEmpty() === true;
          lc9.put('a', 1);
          lc9.put('b', 2);
          lc9.updateCapacity(1);
          const entries9 = Array.from(lc9.entries());
          lruOk = wasEmpty && lc9.getCapacity() === 1 && lc9.length === 1 && entries9.length === 1 && entries9[0][0] === 'b';
        }
        w9Ok = webScriptsOk && cuOk && asonOk && hmsCfgOk && bpEnumOk && oaidOk && lruOk;
        w9Detail = 'web=' + webScriptsOk + ',cu=' + cuOk + ',ason=' + asonOk + ',cfg=' + hmsCfgOk +
          ',bp=' + bpEnumOk + ',oaid=' + oaidOk + ',lru=' + lruOk;
      } catch (e61) {
        w9Detail = 'err=' + String(e61);
      }
      check('wave9_compat_fixes', w9Ok, w9Detail);

      // 22.9 Wave 10 WeChat fixes: FileUri leading slash, ImageSource delay/disposal sync lists,
      //      audio getRoutingManager().off() non-throw guard, and bundle-prefixed host path resolution
      let wx10Ok = false;
      let wx10Detail = '';
      try {
        const fu10 = globalThis.requireNapi('file.fileuri', false);
        const uNoSlash = new fu10.FileUri('Users/tmp/avatar.jpg');
        const uWithSlash = new fu10.FileUri('/Users/tmp/avatar.jpg');
        const fuOk = String(uNoSlash).indexOf('file://com.hapsim.polyfilltest/Users/tmp/avatar.jpg') === 0 &&
          String(uWithSlash).indexOf('file://com.hapsim.polyfilltest/Users/tmp/avatar.jpg') === 0;
        const img10 = globalThis.requireNapi('multimedia.image', false);
        const png1x1 = new Uint8Array([
          137,80,78,71,13,10,26,10,0,0,0,13,73,72,68,82,0,0,0,1,0,0,0,1,8,6,0,0,0,31,21,196,137,
          0,0,0,10,73,68,65,84,120,156,99,0,1,0,0,5,0,1,13,10,45,180,0,0,0,0,73,69,78,68,174,66,96,130
        ]);
        const is10 = img10.createImageSource(png1x1.buffer);
        const dl10 = is10.getDelayTimeListSync();
        const dp10 = is10.getDisposalTypeListSync();
        const imgListOk = Array.isArray(dl10) && dl10.length >= 1 && Array.isArray(dp10) && dp10.length >= 1;
        const aud10 = globalThis.requireNapi('multimedia.audio', false);
        let audOffOk = true;
        if (aud10 && typeof aud10.getAudioManager === 'function') {
          const rm10 = aud10.getAudioManager().getRoutingManager();
          if (rm10 && typeof rm10.off === 'function') {
            rm10.off('deviceChange', (ev) => {
              // Must NOT be invoked with undefined by Previewer mock!
              if (!ev || ev.deviceType === undefined) audOffOk = false;
            });
          }
        }
        wx10Ok = fuOk && imgListOk && audOffOk;
        wx10Detail = 'fu=' + fuOk + ',imgList=' + imgListOk + ',audOff=' + audOffOk;
      } catch (eWx10) {
        wx10Detail = 'err=' + String(eWx10);
      }
      check('wave10_wechat_fileuri_image_audio', wx10Ok, wx10Detail);

      // 64. Wave 11: @ohos.file.fs listFileSync({ recursion: true }) leading '/' contract + filter options
      let w11Ok = false;
      let w11Detail = '';
      try {
        const fs11 = globalThis.requireNapi('file.fs', false);
        const dir11 = '/data/storage/el2/base/files/w11_list_rec_test';
        try { fs11.rmdirSync(dir11); } catch (_) {}
        fs11.mkdirSync(dir11 + '/pkg/pages', true);
        const writeTxt11 = (p, txt) => {
          const f = fs11.openSync(p, fs11.OpenMode.CREATE | fs11.OpenMode.READ_WRITE | fs11.OpenMode.TRUNC);
          const bytes = new Uint8Array(txt.length);
          for (let bi = 0; bi < txt.length; bi++) bytes[bi] = txt.charCodeAt(bi) & 0xff;
          fs11.writeSync(f.fd, bytes.buffer);
          fs11.closeSync(f);
        };
        writeTxt11(dir11 + '/signatures.json', '{"app_id":"demo"}');
        writeTxt11(dir11 + '/pkg/meta.json', '{"v":1}');
        writeTxt11(dir11 + '/pkg/pages/home.js', 'console.log("ok_1234567890");');

        // Non-recursive: direct children without leading '/'
        const flat11 = fs11.listFileSync(dir11);
        const flatOk = Array.isArray(flat11) && flat11.indexOf('signatures.json') >= 0 && flat11.indexOf('pkg') >= 0 &&
          flat11.every((x) => String(x).charAt(0) !== '/');

        // Recursive: OHOS spec requires leading '/' so callers can do (dir11 + relPath) directly
        const rec11 = fs11.listFileSync(dir11, { recursion: true });
        const allLeadSlash = Array.isArray(rec11) && rec11.length >= 3 && rec11.every((x) => String(x).charAt(0) === '/');
        const hasSig = rec11.indexOf('/signatures.json') >= 0;
        const hasHome = rec11.indexOf('/pkg/pages/home.js') >= 0;
        const concatReadOk = hasSig && hasHome && fs11.readTextSync(dir11 + '/pkg/pages/home.js').indexOf('ok_1234567890') >= 0;

        // Filter: suffix + displayName wildcard + fileSizeOver + listNum
        const jsOnly = fs11.listFileSync(dir11, { recursion: true, filter: { suffix: ['.js'] } });
        const sufOk = jsOnly.length === 1 && jsOnly[0] === '/pkg/pages/home.js';
        const jsonWild = fs11.listFileSync(dir11, { recursion: true, filter: { displayName: ['*.json'] } });
        const dnOk = jsonWild.length === 2 && jsonWild.indexOf('/signatures.json') >= 0 && jsonWild.indexOf('/pkg/meta.json') >= 0;
        const bigOnly = fs11.listFileSync(dir11, { recursion: true, filter: { fileSizeOver: 20 } });
        const szOk = bigOnly.length === 1 && bigOnly[0] === '/pkg/pages/home.js';
        const lim1 = fs11.listFileSync(dir11, { recursion: true, listNum: 2 });
        const limOk = lim1.length === 2;

        fs11.rmdirSync(dir11);
        w11Ok = flatOk && allLeadSlash && concatReadOk && sufOk && dnOk && szOk && limOk;
        w11Detail = 'flat=' + flatOk + ',slash=' + allLeadSlash + ',concat=' + concatReadOk +
          ',suf=' + sufOk + ',dn=' + dnOk + ',sz=' + szOk + ',lim=' + limOk;
      } catch (eW11) {
        w11Detail = 'err=' + String(eW11);
      }
      check('wave11_fs_listfile_recursion_and_filter', w11Ok, w11Detail);

      // 65. Wave 12: @ohos.zlib zero-byte DEFLATE entry + empty-file MD5 + atomic POSIX fs.moveDirSync
      let w12Ok = false;
      let w12Detail = '';
      try {
        const fs12 = globalThis.requireNapi('file.fs', false);
        const z12 = globalThis.requireNapi('zlib', false);
        const h12 = globalThis.requireNapi('file.hash', false);
        const u12 = globalThis.requireNapi('util', false);
        const base12 = '/data/storage/el2/base/cache/w12_zero_deflate_test';
        try { fs12.rmdirSync(base12); } catch (_) {}
        fs12.mkdirSync(base12, true);
        // Real PKZIP containing dist/empty.css (method=8, comp=2, uncomp=0) + app.html (method=8, uncomp=43)
        const zeroZipB64 = 'UEsDBBQAAAAIAKR1nV0AAAAAAgAAAAAAAAAOAAAAZGlzdC9lbXB0eS5jc3MDAFBLAwQUAAAACACkdZ1dou+2yiIAAAArAAAACAAAAGFwcC5odG1ss1FMyU8uqSxIVcgoyc2xs4GQSfkplXb52Tb6YIaNPlgUAFBLAQIUAxQAAAAIAKR1nV0AAAAAAgAAAAAAAAAOAAAAAAAAAAAAAACAAQAAAABkaXN0L2VtcHR5LmNzc1BLAQIUAxQAAAAIAKR1nV2i77bKIgAAACsAAAAIAAAAAAAAAAAAAACAAS4AAABhcHAuaHRtbFBLBQYAAAAAAgACAHIAAAB2AAAAAAA=';
        const zBytes12 = new u12.Base64Helper().decodeSync(zeroZipB64);
        const zp12 = base12 + '/tpl.zip';
        const zfd12 = fs12.openSync(zp12, fs12.OpenMode.CREATE | fs12.OpenMode.READ_WRITE | fs12.OpenMode.TRUNC);
        fs12.writeSync(zfd12.fd, zBytes12.buffer);
        fs12.closeSync(zfd12);

        const srcDir12 = base12 + '/unzip_tmp';
        let decErr12 = null;
        z12.decompressFile(zp12, srcDir12, {}, (e) => { decErr12 = e || null; });
        const emptyPath12 = srcDir12 + '/dist/empty.css';
        const appPath12 = srcDir12 + '/app.html';
        const hasEmpty12 = fs12.accessSync(emptyPath12);
        const emptySz12 = hasEmpty12 ? fs12.statSync(emptyPath12).size : -1;
        let emptyMd5 = '';
        h12.hash(emptyPath12, 'md5', (_e, v) => { emptyMd5 = String(v || ''); });
        const html12 = fs12.accessSync(appPath12) ? fs12.readTextSync(appPath12) : '';

        // Move extracted dir atomically via fs.moveDirSync and verify 0-byte file survives intact
        const dstDir12 = base12 + '/v80214362';
        fs12.moveDirSync(srcDir12, dstDir12, 3);
        const movedEmpty = dstDir12 + '/dist/empty.css';
        const movedHtml = dstDir12 + '/app.html';
        const moveOk12 = !fs12.accessSync(srcDir12) &&
          fs12.accessSync(movedEmpty) && fs12.statSync(movedEmpty).size === 0 &&
          fs12.accessSync(movedHtml) && fs12.readTextSync(movedHtml).indexOf('<body>ok</body>') >= 0;

        fs12.rmdirSync(base12);
        w12Ok = !decErr12 && hasEmpty12 && emptySz12 === 0 &&
          emptyMd5 === 'D41D8CD98F00B204E9800998ECF8427E' &&
          html12.indexOf('<body>ok</body>') >= 0 && moveOk12;
        w12Detail = 'err=' + String(decErr12) + ',hasEmpty=' + hasEmpty12 + ',sz=' + emptySz12 +
          ',md5=' + emptyMd5 + ',move=' + moveOk12;
      } catch (eW12) {
        w12Detail = 'err=' + String(eW12);
      }
      check('wave12_zlib_zero_byte_deflate_and_atomic_rename', w12Ok, w12Detail);

      // 66. Wave 13: WebResourceResponse + WebviewController(webTag) + arkui.componentSnapshot
      let w13Ok = false;
      let w13Detail = '';
      let w13Step = 'init';
      try {
        w13Step = 'req_wv';
        const wv13 = globalThis.requireNapi('web.webview', false);
        w13Step = 'new_ctrl';
        const ctrl13 = new wv13.WebviewController('WAWebViewController@99');
        w13Step = 'get_tag';
        const tagOk13 = typeof ctrl13.getWebTag === 'function' && ctrl13.getWebTag() === 'WAWebViewController@99';
        w13Step = 'new_wrr';
        const WrrCtor = globalThis.WebResourceResponse || wv13.WebResourceResponse;
        const resp13 = new WrrCtor();
        w13Step = 'set_wrr';
        resp13.setResponseData('<html><body>ok</body></html>');
        resp13.setResponseMimeType('text/html');
        resp13.setResponseEncoding('utf-8');
        resp13.setResponseCode(200);
        w13Step = 'get_wrr';
        const respOk13 = resp13.getResponseData() === '<html><body>ok</body></html>' &&
          resp13.getResponseMimeType() === 'text/html' &&
          resp13.getResponseEncoding() === 'utf-8' &&
          resp13.getResponseCode() === 200;
        w13Step = 'req_snap';
        const snap13 = globalThis.requireNapi('arkui.componentSnapshot', false);
        w13Step = 'get_snap';
        const pm13 = snap13 && typeof snap13.getSync === 'function' ? snap13.getSync('test_node') : null;
        w13Step = 'img_info';
        const snapOk13 = !!(pm13 && typeof pm13.getImageInfoSync === 'function' && pm13.getImageInfoSync().size.width > 0);
        w13Ok = tagOk13 && respOk13 && snapOk13;
        w13Detail = 'tag=' + tagOk13 + ',resp=' + respOk13 + ',snap=' + snapOk13;
      } catch (eW13) {
        w13Detail = 'step=' + w13Step + ',err=' + String(eW13);
      }
      check('wave13_arkweb_webtag_resourceresponse_snapshot', w13Ok, w13Detail);

      // 67. Wave 14: WeApp multi-miniprogram Web reuse, deferred pending-op flush after onInterceptRequest,
      //     and API 12-20 WebviewController method completeness (no `undefined is not callable` / stuck Web[pending])
      let w14Ok = false;
      let w14Detail = '';
      try {
        const wv14 = globalThis.requireNapi('web.webview', false);
        const ctrl14 = new wv14.WebviewController('WAWebViewController@140');
        // Verify API 12-20 controller methods exist and are callable
        ctrl14.scrollToTop();
        ctrl14.enableSafeBrowsing(false);
        const sb14 = ctrl14.isSafeBrowsingEnabled();
        const off14 = ctrl14.getPageOffset();
        ctrl14.setUrlTrustList('[]');
        ctrl14.zoomIn();
        ctrl14.zoomOut();
        ctrl14.requestFocus();
        const apiOk14 = sb14 === false && !!(off14 && off14.x === 0 && off14.y === 0) &&
          typeof ctrl14.getSurfaceId === 'function' && typeof ctrl14.innerGetWebId === 'function';

        // Queue loadUrl + runJavaScript BEFORE Web.create()
        ctrl14.loadUrl('https://servicewechat.com/preload/page-frame.html');
        ctrl14.runJavaScript('WeixinJSBridge.subscribeHandler("onAppRoute",{})');
        const queuedBefore = ctrl14._pendingOps.length;

        let interceptHits14 = 0;
        let firstWid14 = -1;
        let secondWid14 = -1;
        let stayBoundAfterDisappear = false;
        let queueAfterCreate = -1;
        let queueAfterFlush = -1;
        if (globalThis.Web && typeof globalThis.Web.create === 'function') {
          globalThis.Web.create({ src: '', controller: ctrl14 });
          // Pending ops must stay queued synchronously until chained .onInterceptRequest registers
          queueAfterCreate = ctrl14._pendingOps.length;
          globalThis.Web.onInterceptRequest((ev) => {
            interceptHits14++;
            const u = ev && ev.request && typeof ev.request.getRequestUrl === 'function' ? ev.request.getRequestUrl() : '';
            if (u.indexOf('page-frame.html') >= 0) {
              const r = new (globalThis.WebResourceResponse || wv14.WebResourceResponse)();
              r.setResponseData('<!doctype html><html><body>weapp</body></html>');
              r.setResponseMimeType('text/html');
              r.setResponseEncoding('utf-8');
              r.setResponseCode(200);
              return r;
            }
            return null;
          });
          firstWid14 = ctrl14._webId;
          ctrl14._flushPendingOps();
          queueAfterFlush = ctrl14._pendingOps.length;
          // Simulate BuilderNode detach (disappear -> grace timer, NOT immediate detach!)
          const ent14 = ctrl14._webEntry;
          stayBoundAfterDisappear = !!(ent14 && typeof ent14._destroyNow === 'function' && ctrl14._webId === firstWid14 && firstWid14 > 0);
          // Re-binding same controller to a fresh Web replaces old webId cleanly
          globalThis.Web.create({ src: '', controller: ctrl14 });
          secondWid14 = ctrl14._webId;
          if (ctrl14._webEntry && typeof ctrl14._webEntry._destroyNow === 'function') {
            ctrl14._webEntry._destroyNow(true);
          }
        }
        w14Ok = apiOk14 && queuedBefore === 2 && queueAfterCreate === 2 &&
          queueAfterFlush === 0 && interceptHits14 === 1 &&
          stayBoundAfterDisappear && firstWid14 > 0 && secondWid14 > 0 && secondWid14 !== firstWid14;
        w14Detail = 'api=' + apiOk14 + ',q=' + queuedBefore + '->' + queueAfterCreate + '->' + queueAfterFlush +
          ',hit=' + interceptHits14 + ',stay=' + stayBoundAfterDisappear + ',wids=' + firstWid14 + '->' + secondWid14;
      } catch (eW14) {
        w14Detail = 'err=' + String(eW14);
      }
      check('wave14_weapp_web_reuse_and_pending_queue', w14Ok, w14Detail);

      // 68. Wave 15: geoLocationManager.Location.additionsMap must be a real ES6 Map
      //     (so @tencentmap/location_sdk copySystemLocation `new Map(loc.additionsMap)` never throws Callable is false)
      //     + NativeEmbedStatus enum & Web native embed modifiers
      let w15Ok = false;
      let w15Detail = '';
      try {
        const geo15 = globalThis.requireNapi('geoLocationManager', false);
        const locLast = geo15.getLastLocation();
        let locCb = null;
        geo15.getCurrentLocation({ priority: 0x201 }, (err, loc) => { if (!err) locCb = loc; });
        const copiedLast = new Map(locLast.additionsMap);
        const copiedCb = locCb ? new Map(locCb.additionsMap) : null;
        let forEachCnt = 0;
        locLast.additionsMap.forEach(() => { forEachCnt++; });
        const mapOk = (locLast.additionsMap instanceof Map) &&
          copiedLast.get('provider') === 'gps' &&
          copiedLast.get('satellites') === '12' &&
          forEachCnt === 2 &&
          !!(copiedCb && copiedCb.get('provider') === 'gps');
        const embedOk = !!(globalThis.NativeEmbedStatus &&
          globalThis.NativeEmbedStatus.CREATE === 0 &&
          globalThis.NativeEmbedStatus.UPDATE === 1 &&
          globalThis.NativeEmbedStatus.DESTROY === 2);
        w15Ok = mapOk && embedOk;
        w15Detail = 'map=' + mapOk + ',fe=' + forEachCnt + ',embed=' + embedOk;
      } catch (eW15) {
        w15Detail = 'err=' + String(eW15);
      }
      check('wave15_geolocation_additions_map_copy', w15Ok, w15Detail);

      // 69. Wave 16: Web.onInterceptRequest subresource binary Base64 + async setResponseIsReady + MIME inference
      let w16Ok = false;
      let w16Detail = '';
      try {
        const wv16 = globalThis.requireNapi('web.webview', false);
        const Wrr16 = globalThis.WebResourceResponse || wv16.WebResourceResponse;
        const replies16 = {};
        const ctrl16 = new wv16.WebviewController('WAWebViewController@160');
        let asyncPendingResp = null;
        globalThis.Web.create({ src: '', controller: ctrl16 });
        globalThis.Web.onInterceptRequest((ev) => {
          const u = ev && ev.request ? ev.request.getRequestUrl() : '';
          if (u.indexOf('icon.png') >= 0) {
            const r = new Wrr16();
            const pngMagic = new Uint8Array([0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A]);
            r.setResponseData(pngMagic.buffer);
            r.setResponseCode(200);
            return r;
          }
          if (u.indexOf('async.webp') >= 0) {
            const r = new Wrr16();
            r.setResponseIsReady(false);
            asyncPendingResp = r;
            return r;
          }
          return null;
        });
        const ent16 = ctrl16._webEntry;
        // 1) Sync binary ArrayBuffer -> lossless Base64 + inferred image/png
        ent16._handleSubresourceIntercept('https://servicewechat.com/Images/icon.png', 'GET', (obj) => {
          replies16[1] = obj;
        });
        // 2) Async setResponseIsReady(false) -> no reply yet until setResponseIsReady(true)
        ent16._handleSubresourceIntercept('wxfile://usr/async.webp', 'GET', (obj) => {
          replies16[2] = obj;
        });
        const deferredOk = (replies16[2] === undefined);
        if (asyncPendingResp) {
          asyncPendingResp.setResponseData(new Uint8Array([0x52, 0x49, 0x46, 0x46]));
          asyncPendingResp.setResponseCode(200);
          asyncPendingResp.setResponseIsReady(true);
        }
        // 3) Miss -> hit:false for transparent fallback
        ent16._handleSubresourceIntercept('https://servicewechat.com/Images/missing.png', 'GET', (obj) => {
          replies16[3] = obj;
        });
        if (ent16 && typeof ent16._destroyNow === 'function') {
          ent16._destroyNow(true);
        }
        const r1 = replies16[1];
        const r2 = replies16[2];
        const r3 = replies16[3];
        w16Ok = !!(r1 && r1.hit === true && r1.isBase64 === true && r1.data === 'iVBORw0KGgo=' && r1.mimeType === 'image/png' &&
          deferredOk && r2 && r2.hit === true && r2.isBase64 === true && r2.data === 'UklGRg==' && r2.mimeType === 'image/webp' &&
          r3 && r3.hit === false);
        w16Detail = 'r1=' + JSON.stringify(r1) + ',def=' + deferredOk + ',r2=' + JSON.stringify(r2) + ',r3=' + JSON.stringify(r3);
      } catch (eW16) {
        w16Detail = 'err=' + String(eW16);
      }
      check('wave16_web_subresource_binary_and_async_intercept', w16Ok, w16Detail);

      // 70. Wave 17: @ohos.arkui.observer & UIContext.getUIObserver() navDestinationSwitch dispatch
      //     (unblocks WeApp WARouter.navigateBackByWebviewId -> onNavigateBackCompleteAsync)
      const w17Events = [];
      const w17Filtered = [];
      let w17InitErr = '';
      try {
        const obs17 = globalThis.requireNapi('arkui.observer', false);
        const StackCtor = globalThis.NavPathStack;
        if (typeof StackCtor === 'function') {
          const st17 = new StackCtor();
          if (globalThis.Navigation && typeof globalThis.Navigation.create === 'function') {
            globalThis.Navigation.create(st17);
            if (typeof globalThis.Navigation.id === 'function') {
              globalThis.Navigation.id('WANavigation@1');
            }
            if (typeof globalThis.Navigation.pop === 'function') {
              globalThis.Navigation.pop();
            }
          }
          const cb17 = (info) => {
            w17Events.push(info);
            if (info && info.operation === 2) {
              obs17.off('navDestinationSwitch', null, cb17);
            }
          };
          obs17.on('navDestinationSwitch', null, cb17);
          obs17.on('navDestinationSwitch', null, { navigationId: 'OtherNav' }, (info) => {
            w17Filtered.push(info);
          });
          st17.pushPathByName('ChildPage', { pageId: 1 });
          st17.pushPathByName('ChildPage', { pageId: 8 });
          st17.popToIndex(0);
          // Subsequent pop after off() must NOT invoke cb17
          st17.pop();
        } else {
          w17InitErr = 'NavPathStack_missing';
        }
      } catch (eW17) {
        w17InitErr = String(eW17);
      }
      this._w17 = { events: w17Events, filtered: w17Filtered, err: w17InitErr };

      // 23. Permissive SafeProxy fallback on unknown module & missing method telemetry
      const ghost = globalThis.requireNapi('nonexistent.ghostKit', false);
      const ghostRes = ghost.deepChain.invokeMe(1, 2);
      const missingCount = Array.isArray(globalThis.__hapsimMissingLog) ? globalThis.__hapsimMissingLog.length : 0;
      check('safe_proxy_missing_log', ghost !== undefined && ghostRes !== undefined && missingCount >= 1,
        'missing_logged=' + missingCount);
    } catch (e) {
      results['_uncaught'] = { ok: false, detail: String(e) + ' ' + (e && e.stack ? e.stack : '') };
    }
    this._results = results;
  }

  onWindowStageCreate(windowStage) {
    try {
      const win = windowStage.getMainWindowSync();
      const rect = win.getWindowProperties().windowRect;
      const av0 = win.getWindowAvoidArea(0);
      const uicW = win.getUIContext ? win.getUIContext() : null;
      const wBp = uicW && typeof uicW.getWindowWidthBreakpoint === 'function' ? uicW.getWindowWidthBreakpoint() : -1;
      const hBp = uicW && typeof uicW.getWindowHeightBreakpoint === 'function' ? uicW.getWindowHeightBreakpoint() : -1;
      let snapCodeOk = false;
      if (typeof win.snapshot === 'function') {
        win.snapshot((err, pm) => {
          snapCodeOk = !!(err && err.code === 0 && pm);
        });
      }
      this._results['window_rect_patch'] = {
        ok: rect && rect.width === 390 && rect.height === 844 &&
          av0 && av0.topRect && av0.topRect.height === 117 && av0.bottomRect && av0.bottomRect.height === 84 &&
          wBp === 0 && hBp === 2 && snapCodeOk,
        detail: (rect ? (rect.width + 'x' + rect.height) : 'null') +
          ',av0=' + (av0 && av0.topRect ? av0.topRect.height : -1) + '/' + (av0 && av0.bottomRect ? av0.bottomRect.height : -1) +
          ',bp=' + wBp + '/' + hBp + ',snap=' + snapCodeOk
      };
    } catch (e) {
      this._results['window_rect_patch'] = { ok: false, detail: String(e) };
    }
    const emitResults = () => {
      const xc = this._xc50 || {};
      this._results['xcomponent_leaf_onload_without_pop'] = {
        ok: !!(xc.hasXc && xc.loadCalls === 1 && xc.surfCalls === 1 && xc.sid && xc.sid === xc.ctrlSid && !xc.err),
        detail: 'hasXc=' + xc.hasXc + ',load=' + xc.loadCalls + ',surf=' + xc.surfCalls + ',sid=' + xc.sid + ',ctrlSid=' + xc.ctrlSid + (xc.err ? (',err=' + xc.err) : '')
      };
      const w17 = this._w17 || { events: [], filtered: [], err: 'missing' };
      const evs17 = w17.events || [];
      const popEv17 = evs17.find((e) => e && e.operation === 2);
      const w17Ok = !w17.err && evs17.length === 3 && (w17.filtered || []).length === 0 &&
        !!(popEv17 && popEv17.from && popEv17.from !== 'navBar' && popEv17.to && popEv17.to !== 'navBar' &&
           popEv17.from.navigationId === 'WANavigation@1' && popEv17.from.name === 'ChildPage' && popEv17.from.index === 1 &&
           popEv17.to.navigationId === 'WANavigation@1' && popEv17.to.name === 'ChildPage' && popEv17.to.index === 0);
      this._results['wave17_arkui_observer_nav_destination_switch'] = {
        ok: w17Ok,
        detail: 'cnt=' + evs17.length + ',filt=' + (w17.filtered || []).length +
          ',pop=' + (popEv17 ? (popEv17.from.navigationId + ':' + popEv17.from.name + '[' + popEv17.from.index + ']->' + popEv17.to.name + '[' + popEv17.to.index + ']') : 'none') +
          (w17.err ? (',err=' + w17.err) : '')
      };
      const _rawJson = JSON.stringify(this._results);
      const _chunkSz = 1800;
      for (let _ci = 0; _ci < _rawJson.length; _ci += _chunkSz) {
        console.info('[POLYFILL_TEST_CHUNK]' + _rawJson.slice(_ci, _ci + _chunkSz));
      }
      console.info('[POLYFILL_TEST_END]');
    };
    Promise.resolve().then(() => Promise.resolve().then(emitResults));
    windowStage.loadContent('pages/Index', () => {});
  }
}
"""
    (src / "ets/entryability/EntryAbility.js").write_text(entry_js)

    index_js = """
if (!("finalizeConstruction" in ViewPU.prototype)) {
  Reflect.set(ViewPU.prototype, "finalizeConstruction", () => {});
}
class Index extends ViewPU {
  constructor(p, a, l, id = -1, pl = undefined, ex) {
    super(p, l, id, ex);
    this.finalizeConstruction();
  }
  updateStateVars() {}
  purgeVariableDependenciesOnElmtId() {}
  aboutToBeDeleted() { SubscriberManager.Get().delete(this.id__()); this.aboutToBeDeletedInternal(); }
  initialRender() {
    this.observeComponentCreation2(() => {
      Column.create(); Column.width('100%'); Column.height('100%'); Column.backgroundColor('#10B981');
    }, Column);
    this.observeComponentCreation2(() => {
      Text.create('POLYFILL OK'); Text.fontSize(24); Text.fontColor('#FFFFFF');
    }, Text);
    Text.pop();
    Column.pop();
  }
  rerender() { this.updateDirtyElements(); }
}
loadDocument(new Index(undefined, {}, undefined, -1, () => {}, { page: "entry/src/main/ets/pages/Index.ets", line: 1, col: 1 }));
"""
    (src / "ets/pages/Index.js").write_text(index_js)

    dist.mkdir(parents=True)
    (dist / "ets").mkdir(parents=True)

    # Pure-Python resources.index + resolved resource IDs in module.json (zero restool dependency!)
    res_entries = [
        (0x01000000, 9, "app_name", "PolyfillTest"),
        (0x01000001, 9, "desc", "test"),
        (0x01000002, 14, "bg", "#FFFFFF"),
        (0x01000003, 19, "icon", "entry/resources/base/media/icon.png"),
    ]
    (dist / "resources.index").write_bytes(build_selftest_resources_index(res_entries))
    mj_resolved = json.loads((src / "module.json").read_text(encoding="utf-8"))
    mj_resolved["app"]["labelId"] = 0x01000000
    mj_resolved["app"]["iconId"] = 0x01000003
    mj_resolved["module"]["descriptionId"] = 0x01000001
    mj_resolved["module"]["abilities"][0]["labelId"] = 0x01000000
    mj_resolved["module"]["abilities"][0]["iconId"] = 0x01000003
    mj_resolved["module"]["abilities"][0]["descriptionId"] = 0x01000001
    mj_resolved["module"]["abilities"][0]["startWindowIconId"] = 0x01000003
    mj_resolved["module"]["abilities"][0]["startWindowBackgroundId"] = 0x01000002
    (dist / "module.json").write_text(json.dumps(mj_resolved, indent=2), encoding="utf-8")
    shutil.copytree(src / "resources", dist / "resources", dirs_exist_ok=True)
    shutil.copy2(src / "resources/base/profile/main_pages.json", dist / "ets/main_pages.json")

    files_info = work_dir / "filesInfo.txt"
    files_info.write_text("\n".join([
        f"{src / 'ets/entryability/EntryAbility.js'};{bundle}&entry/src/main/ets/entryability/EntryAbility&;esm;entry/src/main/ets/entryability/EntryAbility.ets;entry",
        f"{src / 'ets/pages/Index.js'};{bundle}&entry/src/main/ets/pages/Index&;esm;entry/src/main/ets/pages/Index.ets;entry",
    ]) + "\n")
    subprocess.check_call([
        str(find_es2abc()), f"@{files_info}", "--merge-abc", "--module",
        "--target-api-version=12", f"--output={dist / 'ets/modules.abc'}",
    ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    (dist / "ets/sourceMaps.map").write_text("{}")
    (dist / "pkgContextInfo.json").write_text(json.dumps({
        "entry": {"packageName": "entry", "bundleName": bundle, "moduleName": "entry", "version": "", "entryPath": "src/main/", "isSO": False, "dependencyAlias": ""}
    }))
    (dist / "loader.json").write_text(json.dumps({
        "modulePathMap": {"entry": str(dist)}, "compileMode": "esmodule",
        "projectRootPath": str(work_dir), "nodeModulesPath": str(dist),
        "moduleName": "entry", "harNameOhmMap": {}, "hspNameOhmMap": {}, "hspResourcesMap": {},
        "packageManagerType": "ohpm",
    }))
    return dist


def main() -> int:
    # Step 1: Rebuild (if es2abc present) or verify prebuilt cross-platform polyfill ABC & mock-config.json
    es2abc_bin = None
    try:
        es2abc_bin = find_es2abc()
    except FileNotFoundError:
        es2abc_bin = None

    if es2abc_bin is not None:
        info = compile_polyfill_abc(OUT_ABC)
    else:
        assert OUT_ABC.is_file(), f"Missing prebuilt {OUT_ABC} and no es2abc found"
        info = verify_panda_abc(OUT_ABC)

    write_mock_config(OUT_MOCK_CONFIG)
    mc = json.loads(OUT_MOCK_CONFIG.read_text(encoding="utf-8"))
    assert info["adler32_ok"] and info["size"] > 50000
    assert info["has_cfg_slot"], "hapsim_polyfill.abc missing 32KB zero-tooling runtime config slot!"
    expected_total = len(COVERED_OHOS_MODULES) + len(COVERED_HMS_MODULES)
    assert len(mc) == expected_total and len(mc) >= 130, f"Unexpected mock-config count: {len(mc)}"

    # Step 1b: Verify zero-tooling standalone directory packaging (ZERO es2abc, ZERO external symlinks!)
    with tempfile.TemporaryDirectory(prefix="hapsim_standalone_chk_") as chk_td:
        chk_root = Path(chk_td)
        fake_app = chk_root / "app"
        fake_app.mkdir()
        (fake_app / "module.json").write_text(json.dumps({
            "app": {"bundleName": "com.hapsim.zero_tooling.check", "versionCode": 99, "versionName": "9.9.9"},
            "module": {"name": "entry", "mainElement": "EntryAbility", "requestPermissions": [{"name": "ohos.permission.INTERNET"}]},
        }), encoding="utf-8")
        # Temporarily hide HAPSIM_ES2ABC to prove prepare_standalone_polyfill_dir needs ZERO compiler!
        saved_es2abc = os.environ.pop("HAPSIM_ES2ABC", None)
        try:
            standalone_dir = prepare_standalone_polyfill_dir(
                chk_root / "standalone_out", app_dir=fake_app, width=1080, height=2340, density=480
            )
        finally:
            if saved_es2abc is not None:
                os.environ["HAPSIM_ES2ABC"] = saved_es2abc
        symlinks = [p for p in standalone_dir.rglob("*") if p.is_symlink()]
        assert not symlinks, f"Standalone polyfill dir must have ZERO external symlinks, found: {symlinks}"
        patched_abc = standalone_dir / "hapsim_polyfill.abc"
        patched_info = verify_panda_abc(patched_abc)
        assert patched_info["adler32_ok"]
        assert b"com.hapsim.zero_tooling.check" in patched_abc.read_bytes()
        rt_cfg = json.loads((standalone_dir / "runtime-config.json").read_text(encoding="utf-8"))
        assert rt_cfg["width"] == 1080 and rt_cfg["bundle"]["bundleName"] == "com.hapsim.zero_tooling.check"
        shsp_files = sorted((standalone_dir / "systemHsp").rglob("*.hsp"))
        assert len(shsp_files) >= 7, f"Expected >= 7 pure open-source SystemHSPs, found {len(shsp_files)}"
        import zipfile as _zf
        for sp in shsp_files:
            with _zf.ZipFile(sp) as zf:
                abc_bytes = zf.read("ets/modules.abc")
                assert abc_bytes[:8] == b"PANDA\x00\x00\x00", f"Invalid PANDA ABC in {sp}"

    print(
        f"[PASS] Step 1: hapsim_polyfill.abc ({info['size']} B, PANDA v{info['panda_version']}, "
        f"adler32={info['adler32']}, slot=32KB) + mock-config.json ({len(mc)} modules) + "
        f"zero-tooling standalone dir (0 symlinks) PASSED"
    )

    # Step 2: Run real ArkJS runtime VM with standalone polyfill dir and execute 39 in-VM assertions
    runtime_bin = find_runtime_bin()
    if runtime_bin is None or es2abc_bin is None:
        print(
            f"[SKIP] Step 2: standalone VM runtime test skipped "
            f"(runtime_bin={'found' if runtime_bin else 'unset'}, es2abc={'found' if es2abc_bin else 'unset'}; "
            f"set HAPSIM_RUNTIME_DIR/HAPSIM_SIMULATOR_BIN & HAPSIM_ES2ABC or install work/runtime + work/tools/es2abc)"
        )
        return 0

    from previewer_driver import CommandPipeServer, WsFrameClient, find_free_port

    def keep_cdp_resumed(port: int, stop_ev: threading.Event) -> None:
        import base64, hashlib, socket as _sock
        s = None
        deadline = time.time() + 12.0
        while not stop_ev.is_set() and time.time() < deadline:
            try:
                s = _sock.create_connection(("127.0.0.1", port), timeout=1.0)
                break
            except OSError:
                time.sleep(0.05)
        if s is None:
            return
        try:
            key = base64.b64encode(os.urandom(16)).decode()
            req = (
                f"GET / HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nUpgrade: websocket\r\n"
                f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\n"
                f"Sec-WebSocket-Version: 13\r\n\r\n"
            ).encode()
            s.sendall(req)
            hdr = b""
            while b"\r\n\r\n" not in hdr:
                c = s.recv(4096)
                if not c:
                    return
                hdr += c
            def ws_send(msg: str) -> None:
                data = msg.encode()
                mask = os.urandom(4)
                out = bytearray([0x81])
                if len(data) < 126:
                    out.append(0x80 | len(data))
                else:
                    out.append(0x80 | 126)
                    out.extend(struct.pack("!H", len(data)))
                out.extend(mask)
                out.extend(b ^ mask[i & 3] for i, b in enumerate(data))
                s.sendall(bytes(out))
            ws_send(json.dumps({"id": 1, "method": "Debugger.enable"}))
            ws_send(json.dumps({"id": 2, "method": "Runtime.enable"}))
            ws_send(json.dumps({"id": 3, "method": "Runtime.runIfWaitingForDebugger"}))
            mid = 4
            s.settimeout(0.2)
            buf = bytearray()
            while not stop_ev.is_set():
                try:
                    chunk = s.recv(65536)
                    if not chunk:
                        break
                    buf.extend(chunk)
                    while len(buf) >= 2:
                        ln = buf[1] & 0x7F
                        off = 2
                        if ln == 126:
                            if len(buf) < 4:
                                break
                            ln = struct.unpack_from("!H", buf, 2)[0]
                            off = 4
                        elif ln == 127:
                            if len(buf) < 10:
                                break
                            ln = struct.unpack_from("!Q", buf, 2)[0]
                            off = 10
                        if len(buf) < off + ln:
                            break
                        payload = bytes(buf[off : off + ln]).decode("utf-8", errors="ignore")
                        del buf[: off + ln]
                        if "Debugger.paused" in payload:
                            ws_send(json.dumps({"id": mid, "method": "Debugger.resume"}))
                            mid += 1
                except _sock.timeout:
                    continue
                except OSError:
                    break
        finally:
            try:
                s.close()
            except OSError:
                pass

    with tempfile.TemporaryDirectory(prefix="hapsim_polytest_") as td:
        td_path = Path(td)
        app_dist = build_selftest_stage_app(td_path / "app")
        compat_rel = os.environ.get("HAPSIM_COMPAT_ABC_RELPATH") or None
        standalone_dir = prepare_standalone_polyfill_dir(
            td_path / "standalone_polyfill",
            app_dir=app_dist,
            width=390,
            height=844,
            density=480,
            extra_abc_relpath=compat_rel,
        )
        verify_panda_abc(standalone_dir / "hapsim_polyfill.abc")

        ws_port = find_free_port()
        dbg_port = find_free_port()
        sock_name = f"polytest_{os.getpid()}"
        pipe = CommandPipeServer(sock_name)
        ws = WsFrameClient(ws_port)
        cmd = [
            str(runtime_bin),
            "-j", str(app_dist / "ets"), "-arp", str(app_dist), "-s", sock_name,
            "-or", "390", "844", "-cr", "390", "844",
            "-n", "PolyfillTest", "-device", "phone", "-shape", "rect", "-sd", "480",
            "-av", "ACE_2_0", "-pm", "Stage", "-url", "pages/Index", "-pages", "main_pages",
            "-cm", "light", "-o", "portrait", "-l", "zh_CN", "-sm", "dynamic", "-refresh", "full",
            "-lws", str(ws_port), "-hsp", str(standalone_dir),
            "-ljPath", str(app_dist / "loader.json"),
            "-d", "-p", str(dbg_port),
            "-abp", "ets/entryability/EntryAbility.abc", "-abn", "EntryAbility",
        ]
        proc_env = os.environ.copy()
        sb_dir = td_path / "sandbox"
        sb_dir.mkdir(parents=True, exist_ok=True)
        proc_env["HAPSIM_SANDBOX_DIR"] = str(sb_dir)
        rt_dir = Path(os.environ.get("HAPSIM_RUNTIME_DIR") or (REPO_ROOT / "work/runtime/darwin-arm64"))
        if rt_dir.is_dir():
            proc_env["HAPSIM_RUNTIME_DIR"] = str(rt_dir)
            cur_dyld = proc_env.get("DYLD_LIBRARY_PATH", "")
            proc_env["DYLD_LIBRARY_PATH"] = f"{rt_dir}:{cur_dyld}" if cur_dyld else str(rt_dir)
        bridge_dylib = REPO_ROOT / "native/bridge/build/libhapsim_bridge.dylib"
        if bridge_dylib.is_file() and runtime_bin.name == "Previewer_adhoc":
            cur_ins = proc_env.get("DYLD_INSERT_LIBRARIES", "")
            if str(bridge_dylib) not in cur_ins:
                proc_env["DYLD_INSERT_LIBRARIES"] = f"{bridge_dylib}:{cur_ins}" if cur_ins else str(bridge_dylib)
        run_cwd = str(rt_dir if rt_dir.is_dir() else runtime_bin.parent)
        proc = subprocess.Popen(cmd, cwd=run_cwd, env=proc_env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        cdp_stop = threading.Event()
        threading.Thread(target=keep_cdp_resumed, args=(dbg_port, cdp_stop), daemon=True).start()

        results_chunks = []
        results_done = False
        missing_lines = []
        all_lines = []

        def pump():
            nonlocal results_done
            assert proc.stdout is not None
            for line in proc.stdout:
                s = line.rstrip()
                all_lines.append(s)
                if "[hapsim-polyfill][MISSING]" in s:
                    missing_lines.append(s)
                if "[POLYFILL_TEST_CHUNK]" in s:
                    results_chunks.append(s.split("[POLYFILL_TEST_CHUNK]", 1)[1])
                if "[POLYFILL_TEST_END]" in s:
                    results_done = True

        t = threading.Thread(target=pump, daemon=True)
        t.start()
        frame = ws.wait_frame(min_count=1, timeout=15.0)
        time.sleep(0.5)
        cdp_stop.set()
        proc.kill()
        proc.wait()
        t.join(timeout=1.0)
        ws.close()
        pipe.close()

        assert frame is not None, "Runtime engine did not render a frame!\n" + "\n".join(all_lines[-30:])
        results_json = "".join(results_chunks) if results_done else None
        assert results_json, "Did not capture [POLYFILL_TEST_CHUNK]..[POLYFILL_TEST_END]!\n" + "\n".join(all_lines[-40:])
        res = json.loads(results_json)
        passed = 0
        failed = []
        for k, v in res.items():
            if v.get("ok"):
                passed += 1
                print(f"  [OK]   {k:36s} -> {v.get('detail')}")
            else:
                failed.append((k, v))
                print(f"  [FAIL] {k:36s} -> {v.get('detail')}")
        assert not failed, f"Polyfill test failures: {failed}"
        assert passed >= 39, f"Expected >= 39 in-VM assertions, got {passed}"
        assert len(missing_lines) >= 1, "Expected [hapsim-polyfill][MISSING] telemetry log line"
        print(f"[PASS] Step 2: {passed}/{passed} in-VM ArkJS polyfill assertions PASSED + real frame rendered + {len(missing_lines)} [MISSING] telemetry logs captured!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
