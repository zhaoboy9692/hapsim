#!/usr/bin/env python3
"""
verify_net_and_storage.py - 在真实开源 OpenHarmony ArkTS 进程内端到端验证：
  1. `hapsim_net.request` (Promise & Callback 双模式):
     - 本地自建 HTTP 服务：验证 POST 自定义 Header、Uint8Array 二进制 Body、多条 Set-Cookie 保留、
       302 重定向跟踪、effectiveUrl、响应 ArrayBuffer 字节精确回环、毫秒级 timing。
     - 真实外网 HTTPS（https://www.baidu.com/，走 macOS 系统 CA 根证书校验 + gzip/br 解压）拿到真实 200 状态码与非空响应体！
  2. `hapsim_net.resolveHost('www.baidu.com')`: 真实后台 DNS 解析返回有效 IP 列表。
  3. `hapsim_net.getNetworkInfo()`: 返回宿主机真实非回环 IPv4 与 DNS 服务器列表。
  4. `hapsim_storage`:
     - writeFileSync / readFileSync / listFilesSync / deleteFileSync 真实持久化落盘到 HAPSIM_SANDBOX_DIR/el2/preferences/
     - 路径穿越防御（../secret 拒绝）
     - readRawFileSync('hello.txt') 精确读取当前 App resources/rawfile 二进制 ArrayBuffer。
"""

from __future__ import annotations

import http.server
import json
import shutil
import socketserver
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zipfile
import zlib
from pathlib import Path

import os
from previewer_runtime import PreviewerRuntime

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
ES2ABC = Path(os.environ.get("HAPSIM_ES2ABC", str(REPO_ROOT / "work/tools/es2abc")))
RESTOOL = Path(os.environ.get("HAPSIM_RESTOOL", str(REPO_ROOT / "work/tools/restool")))


def make_png(w: int, h: int, rgba: tuple[int, int, int, int]) -> bytes:
    def chunk(tag: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(tag + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)
    raw = b"".join(b"\x00" + bytes(rgba) * w for _ in range(h))
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")


class _LocalTestHandler(http.server.BaseHTTPRequestHandler):
    img_redir_hits = 0
    img_ua = ""

    def log_message(self, fmt: str, *args: object) -> None:
        pass

    def do_GET(self) -> None:
        if self.path == "/redirect":
            self.send_response(302)
            self.send_header("Location", "/final")
            self.end_headers()
            return
        if self.path == "/img_redir":
            self.send_response(302)
            self.send_header("Location", "/img.png")
            self.end_headers()
            return
        if self.path == "/img.png":
            _LocalTestHandler.img_redir_hits += 1
            _LocalTestHandler.img_ua = self.headers.get("User-Agent", "")
            png = make_png(24, 24, (239, 68, 68, 255))
            self.send_response(200)
            self.send_header("Content-Type", "image/png")
            self.send_header("Content-Length", str(len(png)))
            self.end_headers()
            self.wfile.write(png)
            return
        if self.path == "/final":
            body = json.dumps({"redirected": True, "header_echo": self.headers.get("X-Hapsim-Test", "")}).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Set-Cookie", "sid=abc123; Path=/; HttpOnly")
            self.send_header("Set-Cookie", "uid=9527; Path=/; Expires=Wed, 21 Oct 2037 07:28:00 GMT")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        self.send_response(404)
        self.end_headers()

    def do_POST(self) -> None:
        ln = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(ln) if ln > 0 else b""
        resp = json.dumps({
            "method": "POST",
            "len": len(raw),
            "echo": raw.decode("utf-8", errors="replace"),
            "token": self.headers.get("X-Auth-Token", ""),
        }).encode("utf-8")
        self.send_response(201)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(resp)))
        self.end_headers()
        self.wfile.write(resp)


def build_test_hap(work_dir: Path, port: int) -> Path:
    src = work_dir / "src"
    dist = work_dir / "dist"
    tmp = work_dir / "tmp"
    for d in [
        src / "resources/base/element",
        src / "resources/base/media",
        src / "resources/base/profile",
        src / "resources/rawfile",
        src / "ets/entryability",
        src / "ets/pages",
        dist / "ets",
        tmp / "res_out",
    ]:
        d.mkdir(parents=True, exist_ok=True)

    (src / "resources/base/element/string.json").write_text(json.dumps({
        "string": [
            {"name": "app_name", "value": "NetStorageTest"},
            {"name": "module_desc", "value": "test"},
            {"name": "EntryAbility_desc", "value": "test"},
            {"name": "EntryAbility_label", "value": "NetStorageTest"},
        ]
    }))
    (src / "resources/base/element/color.json").write_text(json.dumps({
        "color": [{"name": "bg", "value": "#0F172A"}]
    }))
    (src / "resources/base/element/strarray.json").write_text(json.dumps({
        "strarray": [{"name": "tags", "value": [{"value": "alpha"}, {"value": "beta"}]}]
    }))
    (src / "resources/base/element/plural.json").write_text(json.dumps({
        "plural": [{
            "name": "items",
            "value": [
                {"quantity": "one", "value": "%d item"},
                {"quantity": "other", "value": "%d items"},
            ],
        }]
    }))
    (src / "resources/base/element/integer.json").write_text(json.dumps({
        "integer": [{"name": "max_retry", "value": 7}]
    }))
    (src / "resources/base/element/boolean.json").write_text(json.dumps({
        "boolean": [{"name": "enable_cache", "value": True}]
    }))
    (src / "resources/base/profile/main_pages.json").write_text(json.dumps({"src": ["pages/Index"]}))
    (src / "resources/base/media/icon.png").write_bytes(make_png(32, 32, (34, 197, 94, 255)))
    (src / "resources/rawfile/hello.txt").write_text("RAWFILE-PHASE4-OK-2026", encoding="utf-8")

    (src / "module.json").write_text(json.dumps({
        "app": {
            "bundleName": "com.hapsim.nettest",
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

    (src / "ets/pages/Index.js").write_text(f"""\
if (!("finalizeConstruction" in ViewPU.prototype)) {{
  Reflect.set(ViewPU.prototype, "finalizeConstruction", () => {{}});
}}

function abToStr(ab) {{
  const u8 = new Uint8Array(ab);
  let s = '';
  for (let i = 0; i < u8.length; i++) s += String.fromCharCode(u8[i]);
  return s;
}}

function abToHex(ab) {{
  const u8 = new Uint8Array(ab);
  let s = '';
  for (let i = 0; i < u8.length; i++) s += u8[i].toString(16).padStart(2, '0');
  return s;
}}

async function runAllTests() {{
  const net = globalThis.requireNapi('hapsim_net', false);
  const st = globalThis.requireNapi('hapsim_storage', false);
  const img = globalThis.requireNapi('hapsim_image', false);
  const cry = globalThis.requireNapi('hapsim_crypto', false);
  const report = {{}};

  // 1. Storage: write / read / list / delete / traversal block / rawfile
  const w1 = st.writeFileSync('prefs_a.json', '{{"agreed":true,"user":"demo"}}');
  const r1 = st.readFileSync('prefs_a.json');
  const list1 = st.listFilesSync();
  const trav = st.writeFileSync('../escape.txt', 'bad');
  const d1 = st.deleteFileSync('prefs_a.json');
  const r_after_del = st.readFileSync('prefs_a.json');
  // 留一个持久文件验证物理落盘 + 真沙箱 POSIX fs*Sync 验证 (供 @ohos.file.fs 与 C++ ELF 共享磁盘)
  st.writeFileSync('persisted.json', '{{"ok":42}}');
  const rawAb = st.readRawFileSync('hello.txt');
  const rawStr = rawAb ? abToStr(rawAb) : null;
  const rawList = st.listRawFilesSync('');
  const resLabelById = st.resGetStringSync(__LABEL_RES_ID__);
  const resLabelByName = st.resGetStringSync('EntryAbility_label');
  const resLabelByObj = st.resGetStringSync({{ id: -1, params: ['app.string.EntryAbility_label'] }});
  const resMissing = st.resGetStringSync('nonexistent_key_9999');
  const resColor = st.resGetColorSync('app.color.bg');
  const resStrArray = st.resGetStringArraySync('app.strarray.tags');
  const resPlural = st.resGetPluralStringSync('app.plural.items', 5);
  const resNumber = st.resGetNumberSync('app.integer.max_retry');
  const resBool = st.resGetBooleanSync('app.boolean.enable_cache');
  const resIconAb = st.resGetMediaBytesSync('app.media.icon');
  const resIconHead = resIconAb && resIconAb.byteLength >= 4
    ? Array.from(new Uint8Array(resIconAb.slice(0, 4))) : null;
  const fsDir = '/data/storage/el2/base/haps/entry/files/app_SGLib';
  const fsFile = fsDir + '/sg_probe.bin';
  const fsMk = st.fsMkdirSync(fsDir);
  const fsWr = st.fsWriteBytesSync(fsFile, new Uint8Array([83, 71, 52, 53, 48]));
  const fsSt = st.fsStatSync(fsFile);
  const fsRdAb = st.fsReadBytesSync(fsFile);
  const fsRdStr = fsRdAb ? abToStr(fsRdAb) : null;
  const fsList = st.fsListDirSync(fsDir);
  const fsTrav = st.fsWriteBytesSync('/data/storage/el2/../../etc/bad', 'nope');
  const zipPath = '/data/storage/el2/base/haps/entry/files/test_dx.zip';
  const unzipDir = '/data/storage/el2/base/haps/entry/files/unzipped_dx';
  const zipOk = st.zipFileSync(fsDir, zipPath);
  const unzipRes = st.unzipFileSync(zipPath, unzipDir);
  const unzipRdAb = st.fsReadBytesSync(unzipDir + '/sg_probe.bin');
  const unzipRdStr = unzipRdAb ? abToStr(unzipRdAb) : null;
  report.storage = {{ w1, r1, list1, trav, d1, r_after_del, rawStr, rawList, resLabelById, resLabelByName, resLabelByObj, resMissing, resColor, resStrArray, resPlural, resNumber, resBool, resIconHead, fsMk, fsWr, fsSt, fsRdStr, fsList, fsTrav, zipOk, unzipRes, unzipRdStr }};

  // 2. getNetworkInfo
  report.netInfo = net.getNetworkInfo();

  // 3. Local HTTP redirect + Set-Cookie + headers (Promise mode)
  const rRedir = await net.request({{
    url: 'http://127.0.0.1:{port}/redirect',
    method: 'GET',
    headers: {{ 'X-Hapsim-Test': 'phase4-redir' }},
    followRedirects: true,
    maxRedirects: 5,
    timeoutMs: 8000,
  }});
  report.localGet = {{
    statusCode: rRedir.statusCode,
    effectiveUrl: rRedir.effectiveUrl,
    setCookies: rRedir.setCookies,
    bodyText: abToStr(rRedir.body),
    timing: rRedir.timing,
  }};

  // 4. Local HTTP POST with Uint8Array binary body (Callback mode)
  const postPayload = new Uint8Array([104, 97, 112, 115, 105, 109, 45, 98, 105, 110]); // "hapsim-bin"
  report.localPost = await new Promise((resolve) => {{
    net.request({{
      url: 'http://127.0.0.1:{port}/echo',
      method: 'POST',
      headers: {{ 'X-Auth-Token': 'tok-9527', 'Content-Type': 'application/octet-stream' }},
      body: postPayload,
      timeoutMs: 8000,
    }}, (err, res) => {{
      if (err) resolve({{ err }});
      else resolve({{ statusCode: res.statusCode, bodyText: abToStr(res.body) }});
    }});
  }});

  // 5. Real DNS resolveHost
  report.dns = await net.resolveHost('www.baidu.com');

  // 6. Real internet HTTPS GET (strict macOS CA verification + gzip/br)
  try {{
    const rHttps = await net.request({{
      url: 'https://www.baidu.com/',
      method: 'GET',
      headers: {{ 'User-Agent': 'Mozilla/5.0 (Phone; OpenHarmony 5.1) HapSim/1.0' }},
      timeoutMs: 12000,
    }});
    report.realHttps = {{
      statusCode: rHttps.statusCode,
      bodyBytes: rHttps.body ? rHttps.body.byteLength : 0,
      hasHtml: abToStr(rHttps.body.slice(0, 512)).toLowerCase().indexOf('html') >= 0,
      effectiveUrl: rHttps.effectiveUrl,
      timing: rHttps.timing,
    }};
  }} catch (e) {{
    report.realHttps = {{ error: e }};
  }}

  // 7. Native POSIX/Network.framework TCP Socket (connect + send + message + getState + close)
  try {{
    const tcpId = net.socketCreate(false);
    let tcpRx = '';
    let tcpGotConnect = false;
    let tcpGotClose = false;
    const tcpDone = new Promise((resolve) => {{
      const timer = setTimeout(() => resolve('timeout'), 6000);
      net.socketSetEventCallback(tcpId, (ev, payload) => {{
        if (ev === 'connect') tcpGotConnect = true;
        else if (ev === 'message' && payload && payload.data) {{
          tcpRx += abToStr(payload.data);
          if (tcpRx.indexOf('phase4-tcp-ok') >= 0) {{
            clearTimeout(timer);
            resolve('ok');
          }}
        }} else if (ev === 'close') {{
          tcpGotClose = true;
        }}
      }});
    }});
    const tcpAddr = await net.socketConnect(tcpId, {{ host: '127.0.0.1', port: {port}, tls: false, timeoutMs: 5000 }});
    const tcpStateConn = net.socketGetState(tcpId);
    const httpRaw = 'POST /echo HTTP/1.1\\r\\nHost: 127.0.0.1\\r\\nX-Auth-Token: tok-tcp\\r\\nContent-Length: 13\\r\\nConnection: close\\r\\n\\r\\nphase4-tcp-ok';
    await net.socketSend(tcpId, httpRaw);
    const tcpWaitRes = await tcpDone;
    await net.socketClose(tcpId);
    const tcpStateClosed = net.socketGetState(tcpId);
    report.tcpSocket = {{
      wait: tcpWaitRes,
      gotConnect: tcpGotConnect,
      gotClose: tcpGotClose,
      stateConn: tcpStateConn,
      stateClosed: tcpStateClosed,
      remotePort: tcpAddr && tcpAddr.remotePort,
      hasEcho: tcpRx.indexOf('phase4-tcp-ok') >= 0 && tcpRx.indexOf('201') >= 0,
    }};
  }} catch (e) {{
    report.tcpSocket = {{ error: String(e && e.message ? e.message : e) }};
  }}

  // 8. Native TLS Socket (real TLS handshake to www.baidu.com:443 + raw HTTP/1.1 HEAD)
  try {{
    const tlsId = net.socketCreate(true);
    let tlsRx = '';
    const tlsDone = new Promise((resolve) => {{
      const timer = setTimeout(() => resolve('timeout'), 8000);
      net.socketSetEventCallback(tlsId, (ev, payload) => {{
        if (ev === 'message' && payload && payload.data) {{
          tlsRx += abToStr(payload.data);
          if (tlsRx.indexOf('\\r\\n\\r\\n') >= 0) {{
            clearTimeout(timer);
            resolve('ok');
          }}
        }}
      }});
    }});
    const tlsAddr = await net.socketConnect(tlsId, {{ host: 'www.baidu.com', port: 443, tls: true, timeoutMs: 8000 }});
    await net.socketSend(tlsId, 'HEAD / HTTP/1.1\\r\\nHost: www.baidu.com\\r\\nConnection: close\\r\\n\\r\\n');
    const tlsWaitRes = await tlsDone;
    const tlsSavedAddr = net.socketGetAddresses(tlsId);
    await net.socketClose(tlsId);
    report.tlsSocket = {{
      wait: tlsWaitRes,
      remotePort: tlsAddr && tlsAddr.remotePort,
      savedRemotePort: tlsSavedAddr && tlsSavedAddr.remotePort,
      firstLine: tlsRx.split('\\r\\n')[0] || '',
    }};
  }} catch (e) {{
    report.tlsSocket = {{ error: String(e && e.message ? e.message : e) }};
  }}

  // 9. Native macOS ImageIO engine (hapsim_image)
  try {{
    const iconBytes = st.resGetMediaBytesSync('app.media.icon');
    const info1 = img.getImageInfoSync(iconBytes);
    const rgba16 = img.decodeToRgbaSync(iconBytes, {{ desiredSize: {{ width: 16, height: 16 }} }});
    const px0 = rgba16 && rgba16.bytes ? Array.from(new Uint8Array(rgba16.bytes.slice(0, 4))) : null;
    const f1 = img.decodeToFileSync(iconBytes);
    const redPx = new Uint8Array(4 * 4 * 4);
    for (let i = 0; i < 16; i++) {{ redPx[i * 4] = 220; redPx[i * 4 + 1] = 30; redPx[i * 4 + 2] = 40; redPx[i * 4 + 3] = 255; }}
    const fRed = img.encodeRgbaToFileSync(redPx, 4, 4, 3);
    const fRedInfo = fRed ? img.getImageInfoSync(fRed.path) : null;
    const jpgAb = img.packToDataSync(iconBytes, {{ format: 'image/jpeg', quality: 90 }});
    const jpgHead = jpgAb && jpgAb.byteLength >= 3 ? Array.from(new Uint8Array(jpgAb.slice(0, 3))) : null;
    report.image = {{ info1, w16: rgba16 && rgba16.width, h16: rgba16 && rgba16.height, px0, f1, fRed, fRedInfo, jpgHead }};
  }} catch (e) {{
    report.image = {{ error: String(e) }};
  }}

  // 10. Native OpenSSL Crypto engine (hapsim_crypto: AES-256-GCM / AES-128-CBC / SHA256 / SM3 / HMAC / PBKDF2 / RAND)
  try {{
    const key32 = new Uint8Array(32);
    for (let i = 0; i < 32; i++) key32[i] = i + 1;
    const iv12 = new Uint8Array([1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12]);
    const enc = cry.aesGcmCryptSync({{ encrypt: true, key: key32, iv: iv12, data: 'XHS-SSK-SECRET-2026', aad: 'hdr' }});
    const dec1 = cry.aesGcmCryptSync({{ encrypt: false, key: key32, iv: iv12, data: enc.data, authTag: enc.authTag, aad: 'hdr' }});
    const combined = new Uint8Array(enc.data.byteLength + enc.authTag.byteLength);
    combined.set(new Uint8Array(enc.data), 0);
    combined.set(new Uint8Array(enc.authTag), enc.data.byteLength);
    const dec2 = cry.aesGcmCryptSync({{ encrypt: false, key: key32, iv: iv12, data: combined, aad: 'hdr' }});
    const tampered = new Uint8Array(combined);
    tampered[0] ^= 0xFF;
    const decBad = cry.aesGcmCryptSync({{ encrypt: false, key: key32, iv: iv12, data: tampered, aad: 'hdr' }});
    const key16 = key32.slice(0, 16);
    const iv16 = new Uint8Array(16);
    const cbcEnc = cry.aesCipherSync({{ encrypt: true, mode: 'CBC', padding: 'PKCS7', key: key16, iv: iv16, data: 'HELLO-CBC-AES128' }});
    const cbcDec = cry.aesCipherSync({{ encrypt: false, mode: 'CBC', padding: 'PKCS7', key: key16, iv: iv16, data: cbcEnc }});
    const sha256 = abToHex(cry.digestSync('SHA256', 'abc'));
    const sm3 = abToHex(cry.digestSync('SM3', 'abc'));
    const hmac = abToHex(cry.hmacSync('SHA256', 'key', 'The quick brown fox jumps over the lazy dog'));
    const pbk = cry.pbkdf2Sync('password', 'salt', 1000, 32, 'SHA256');
    const rnd = cry.randomBytesSync(32);
    report.crypto = {{
      gcmDec1: dec1 && dec1.data ? abToStr(dec1.data) : null,
      gcmDec2: dec2 && dec2.data ? abToStr(dec2.data) : null,
      gcmTagLen: enc && enc.authTag ? enc.authTag.byteLength : 0,
      gcmTamperBlocked: Boolean(decBad && decBad.error),
      cbcDec: cbcDec ? abToStr(cbcDec) : null,
      sha256,
      sm3,
      hmac,
      pbkLen: pbk ? pbk.byteLength : 0,
      rndLen: rnd ? rnd.byteLength : 0,
    }};
  }} catch (e) {{
    report.crypto = {{ error: String(e) }};
  }}

  console.info('[HAPSIM_NET_REPORT] ' + JSON.stringify(report));
}}

class Index extends ViewPU {{
  constructor(parent, params, __ls, elmtId = -1, paramsLambda = undefined, extraInfo) {{
    super(parent, __ls, elmtId, extraInfo);
    if (typeof paramsLambda === 'function') this.paramsGenerator_ = paramsLambda;
    this.finalizeConstruction();
    runAllTests().catch((e) => console.error('[HAPSIM_NET_ERR] ' + String(e)));
  }}
  setInitiallyProvidedValue() {{}}
  updateStateVars() {{}}
  purgeVariableDependenciesOnElmtId() {{}}
  aboutToBeDeleted() {{ SubscriberManager.Get().delete(this.id__()); this.aboutToBeDeletedInternal(); }}
  initialRender() {{
    this.observeComponentCreation2(() => {{
      Column.create(); Column.width('100%'); Column.height('100%'); Column.backgroundColor('#0F172A');
    }}, Column);
    this.observeComponentCreation2(() => {{
      Text.create('HAPSIM NET+STORAGE TEST'); Text.fontColor('#FFFFFF'); Text.fontSize(20);
    }}, Text);
    Text.pop();
    this.observeComponentCreation2(() => {{
      Image.create('http://127.0.0.1:{port}/img_redir'); Image.width(64); Image.height(64);
    }}, Image);
    Image.pop();
    Column.pop();
  }}
  rerender() {{ this.updateDirtyElements(); }}
}}

loadDocument(new Index(undefined, {{}}, undefined, -1, () => {{}}, {{ page: 'entry/src/main/ets/pages/Index.ets', line: 1, col: 1 }}));
""")

    subprocess.check_call([
        str(RESTOOL), "-i", str(src), "-j", str(src / "module.json"),
        "-p", "com.hapsim.nettest", "-o", str(tmp / "res_out"),
        "-r", str(tmp / "res_out/ResourceTable.txt"), "-f",
    ], stdout=subprocess.DEVNULL)
    shutil.copy2(tmp / "res_out/resources.index", dist / "resources.index")
    shutil.copy2(tmp / "res_out/module.json", dist / "module.json")
    shutil.copytree(src / "resources", dist / "resources", dirs_exist_ok=True)

    # 从 ResourceTable.txt 提取 EntryAbility_label 的真实编译数字 ID，用于测试按 uint32 ID 解析
    label_res_id = 0
    for line in (tmp / "res_out/ResourceTable.txt").read_text(encoding="utf-8", errors="ignore").splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[0] == "string" and parts[1] == "EntryAbility_label":
            label_res_id = int(parts[2], 16)
            break
    assert label_res_id > 0, "Failed to parse EntryAbility_label ID from ResourceTable.txt"

    (src / "ets/pages/Index.js").write_text(
        (src / "ets/pages/Index.js").read_text(encoding="utf-8").replace("__LABEL_RES_ID__", str(label_res_id)),
        encoding="utf-8",
    )

    fi = tmp / "filesInfo.txt"
    fi.write_text("\n".join([
        f"{src / 'ets/entryability/EntryAbility.js'};com.hapsim.nettest&entry/src/main/ets/entryability/EntryAbility&;esm;entry/src/main/ets/entryability/EntryAbility.ets;entry",
        f"{src / 'ets/pages/Index.js'};com.hapsim.nettest&entry/src/main/ets/pages/Index&;esm;entry/src/main/ets/pages/Index.ets;entry",
    ]) + "\n")
    subprocess.check_call([
        str(ES2ABC), f"@{fi}", "--merge-abc", "--module",
        "--target-api-version=12", f"--output={dist / 'ets/modules.abc'}",
    ])

    hap = dist / "net_storage_test.hap"
    with zipfile.ZipFile(hap, "w", zipfile.ZIP_DEFLATED) as zf:
        for f in sorted(dist.rglob("*")):
            if f.is_file() and f != hap:
                zf.write(f, f.relative_to(dist))
    return hap


def main() -> int:
    srv = socketserver.TCPServer(("127.0.0.1", 0), _LocalTestHandler)
    port = srv.server_address[1]
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()

    try:
        with tempfile.TemporaryDirectory(prefix="hapsim_nettest_") as td:
            work = Path(td)
            sandbox = work / "sandbox"
            hap = build_test_hap(work / "build", port)

            with PreviewerRuntime(work_dir=work / "rt") as rt:
                rt.start(hap, sandbox_dir=sandbox, timeout=20.0)
                report = None
                deadline = time.time() + 18.0
                while time.time() < deadline:
                    for line in rt.get_logs(200):
                        if "[HAPSIM_NET_REPORT] " in line:
                            raw = line.split("[HAPSIM_NET_REPORT] ", 1)[1].strip()
                            report = json.loads(raw)
                            break
                        if "[HAPSIM_NET_ERR] " in line:
                            raise RuntimeError(f"ArkTS test threw: {line}")
                    if report is not None:
                        break
                    time.sleep(0.2)

                if report is None:
                    print("Logs tail:")
                    for l in rt.get_logs(40):
                        print(" ", l)
                    raise TimeoutError("Did not receive [HAPSIM_NET_REPORT] from ArkTS")

            print("=== HAPSIM_NET & HAPSIM_STORAGE REPORT ===")
            print(json.dumps(report, indent=2, ensure_ascii=False))

            # 1. Storage 断言 + 磁盘真文件校验
            st = report["storage"]
            assert st["w1"] is True
            assert st["r1"] == '{"agreed":true,"user":"demo"}'
            assert "prefs_a.json" in st["list1"]
            assert st["trav"] is False, "Path traversal must be blocked!"
            assert st["d1"] is True
            assert st["r_after_del"] is None
            assert st["rawStr"] == "RAWFILE-PHASE4-OK-2026"
            assert "hello.txt" in st["rawList"], st
            assert st["resLabelById"] == "NetStorageTest", st
            assert st["resLabelByName"] == "NetStorageTest" and st["resLabelByObj"] == "NetStorageTest", st
            assert st["resMissing"] is None, st
            assert st["resColor"] == 0xFF0F172A, st
            assert st["resStrArray"] == ["alpha", "beta"], st
            assert isinstance(st["resPlural"], str) and "items" in st["resPlural"], st
            assert st["resNumber"] == 7, st
            assert st["resBool"] is True, st
            assert st["resIconHead"] == [137, 80, 78, 71], st  # PNG magic \x89PNG
            disk_file = sandbox / "el2/preferences/persisted.json"
            assert disk_file.is_file() and disk_file.read_text() == '{"ok":42}', f"Disk persistence failed: {disk_file}"
            assert st["fsMk"] is True and st["fsWr"] is True and st["fsRdStr"] == "SG450", st
            assert st["fsSt"] and st["fsSt"]["isFile"] is True and st["fsSt"]["size"] == 5, st
            assert "sg_probe.bin" in st["fsList"] and st["fsTrav"] is False, st
            assert st["zipOk"] is True and st["unzipRes"]["ok"] is True and st["unzipRes"]["files"] >= 1, st
            assert st["unzipRdStr"] == "SG450", st
            sg_disk = sandbox / "el2/base/haps/entry/files/app_SGLib/sg_probe.bin"
            assert sg_disk.is_file() and sg_disk.read_bytes() == b"SG450", f"Real sandbox fs file missing: {sg_disk}"

            # 2. Network info 断言
            ni = report["netInfo"]
            assert ni["connected"] is True and ni["ip"] and not ni["ip"].startswith("127.")
            assert isinstance(ni["dns"], list) and len(ni["dns"]) >= 1

            # 3. Local HTTP redirect + multi Set-Cookie + headers (Promise)
            lg = report["localGet"]
            assert lg["statusCode"] == 200
            assert lg["effectiveUrl"].endswith("/final")
            body_g = json.loads(lg["bodyText"])
            assert body_g["redirected"] is True and body_g["header_echo"] == "phase4-redir"
            cookies = lg["setCookies"]
            assert len(cookies) == 2 and any("sid=abc123" in c for c in cookies) and any("uid=9527" in c for c in cookies), \
                f"Expected 2 Set-Cookie entries, got: {cookies}"

            # 4. Local HTTP POST Uint8Array binary body (Callback)
            lp = report["localPost"]
            assert lp["statusCode"] == 201
            body_p = json.loads(lp["bodyText"])
            assert body_p == {"method": "POST", "len": 10, "echo": "hapsim-bin", "token": "tok-9527"}

            # 5. Real DNS
            dns = report["dns"]
            assert isinstance(dns, list) and len(dns) >= 1, f"DNS failed: {dns}"

            # 6. Real HTTPS (strict macOS CA + real TLS handshake + HTTP 200)
            rh = report["realHttps"]
            assert (
                rh.get("statusCode") == 200
                and rh.get("bodyBytes", 0) > 100
                and rh.get("hasHtml") is True
                and rh.get("timing", {}).get("tlsMs", 0) > 0
            ), f"Real HTTPS check failed: {rh}"

            # 7. Native TCP Socket
            ts = report["tcpSocket"]
            assert (
                ts.get("wait") == "ok"
                and ts.get("gotConnect") is True
                and ts.get("stateConn", {}).get("isConnected") is True
                and ts.get("stateClosed", {}).get("isClose") is True
                and ts.get("hasEcho") is True
            ), f"Native TCP Socket check failed: {ts}"

            # 8. Native TLS Socket (real TLS handshake to www.baidu.com:443)
            tlss = report["tlsSocket"]
            assert (
                tlss.get("wait") == "ok"
                and tlss.get("remotePort") == 443
                and tlss.get("firstLine", "").startswith("HTTP/1.1 200")
            ), f"Native TLS Socket check failed: {tlss}"

            # 9. Native macOS ImageIO engine (hapsim_image)
            im = report["image"]
            assert im["info1"]["width"] == 32 and im["info1"]["height"] == 32 and im["info1"]["mimeType"] == "image/png", im
            assert im["w16"] == 16 and im["h16"] == 16 and im["px0"] == [34, 197, 94, 255], im
            assert im["f1"]["uri"].startswith("file://") and Path(im["f1"]["path"]).is_file(), im
            assert im["fRed"]["uri"].startswith("file://") and im["fRedInfo"]["width"] == 4 and im["fRedInfo"]["height"] == 4, im
            assert im["jpgHead"] == [255, 216, 255], im

            # 10. Native OpenSSL Crypto engine (hapsim_crypto - NIST/RFC/SM3 精确测试向量)
            cr = report["crypto"]
            assert cr["gcmDec1"] == "XHS-SSK-SECRET-2026" and cr["gcmDec2"] == "XHS-SSK-SECRET-2026", cr
            assert cr["gcmTagLen"] == 16 and cr["gcmTamperBlocked"] is True, cr
            assert cr["cbcDec"] == "HELLO-CBC-AES128", cr
            assert cr["sha256"] == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", cr
            assert cr["sm3"] == "66c7f0f462eeedd9d1f2d46bdc10e4e24167c4875cf2f7a2297da02b8f4ba8e0", cr
            assert cr["hmac"] == "f7bc83f430538424b13298e6aa6fb143ef4d59a14946175997479dbc2d1a3cd8", cr
            assert cr["pbkLen"] == 32 and cr["rndLen"] == 32, cr

            # 11. ArkUI DownloadManagerPrview libcurl 增强断言 (302 重定向跟踪 + 移动 UA 升级)
            assert _LocalTestHandler.img_redir_hits >= 1, "ArkUI Image 302 redirect did not reach /img.png"
            assert "OpenHarmony" in _LocalTestHandler.img_ua, f"Expected upgraded UA, got: {_LocalTestHandler.img_ua}"

            print("\nALL HAPSIM_NET & HAPSIM_STORAGE & IMAGE & CRYPTO E2E CHECKS PASSED!")
            return 0
    finally:
        srv.shutdown()
        srv.server_close()


if __name__ == "__main__":
    sys.exit(main())
