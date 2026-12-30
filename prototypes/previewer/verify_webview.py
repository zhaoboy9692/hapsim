#!/usr/bin/env python3
"""verify_webview.py — 端到端验证 hapsim_webview (离屏 WKWebView + RSNode 合成 + 点击 + JSBridge + Host IPC)

验证双模式：
  1. Offscreen WKWebView 模式（无 HAPSIM_WEBVIEW_SOCK）：
     - 在真实 Stage HAP 中用 ArkUI Stack + hapsim_webview.create + bindCurrentNode 模拟 Web 组件；
     - 加载带高亮绿色按钮 (#07C160) 与 WeixinJSBridge.invoke 的真实 HTML；
     - 断言 pageBegin / pageEnd / title / evalJs 回调全部真实触发；
     - 断言离屏 WKWebView 抓帧经 hapsim_video_submit_frame 原位画入 RSNode，
       截图顶部原生深蓝标题栏保持完整且下方 WebView 区域渲染出真实绿色按钮；
     - 通过 Previewer MousePress/MouseRelease 点击网页内绿色按钮，断言按钮变亮蓝 (#1677FF)
       且真实触发 jsBridge (WeixinJSBridge.invoke) 回调到 ArkTS！
  2. Host IPC 模式（设置 HAPSIM_WEBVIEW_SOCK）：
     - 启动本地 Unix Domain Socket Server 模拟 host/webview_ipc.py；
     - 断言收到 create / setFrame (含 origW/origH) / registerJsProxy / loadUrl / evalJs，
       反向回推 pageEnd / evalResult / jsBridge 全部闭环送达 ArkTS！
"""

from __future__ import annotations

import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import zipfile
from pathlib import Path

from PIL import Image

from previewer_runtime import PreviewerRuntime

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
ES2ABC = Path(os.environ.get("HAPSIM_ES2ABC", str(REPO_ROOT / "work/tools/es2abc")))
RESTOOL = Path(os.environ.get("HAPSIM_RESTOOL", str(REPO_ROOT / "work/tools/restool")))
ARTIFACTS_DIR = Path("/tmp/hapsim-artifacts")


def build_webview_test_hap(work_dir: Path, mode: str) -> Path:
    src = work_dir / "src"
    dist = work_dir / "dist"
    (src / "ets/entryability").mkdir(parents=True)
    (src / "ets/pages").mkdir(parents=True)
    (src / "resources/base/element").mkdir(parents=True)
    (src / "resources/base/media").mkdir(parents=True)
    (src / "resources/base/profile").mkdir(parents=True)
    (dist / "ets").mkdir(parents=True)

    Image.new("RGBA", (64, 64), (7, 193, 96, 255)).save(src / "resources/base/media/icon.png")
    (src / "resources/base/element/string.json").write_text(json.dumps({
        "string": [
            {"name": "module_desc", "value": "webview test"},
            {"name": "EntryAbility_desc", "value": "webview test"},
            {"name": "EntryAbility_label", "value": "WebViewTest"},
        ]
    }))
    (src / "resources/base/element/color.json").write_text(json.dumps({
        "color": [{"name": "bg", "value": "#FFFFFF"}]
    }))
    (src / "resources/base/profile/main_pages.json").write_text(json.dumps({"src": ["pages/Index"]}))
    (src / "module.json").write_text(json.dumps({
        "app": {
            "bundleName": "com.hapsim.webviewtest",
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

    (src / "ets/entryability/EntryAbility.js").write_text("""\
import UIAbility from '@ohos:app.ability.UIAbility';
export default class EntryAbility extends UIAbility {
  onWindowStageCreate(ws) {
    ws.loadContent('pages/Index', () => {});
  }
}
""")

    if mode == "offscreen":
        index_js = """\
if (!("finalizeConstruction" in ViewPU.prototype)) {
  Reflect.set(ViewPU.prototype, "finalizeConstruction", () => {});
}

const TEST_HTML =
  '<!DOCTYPE html><html><head><meta name="viewport" content="width=360,initial-scale=1">' +
  '<title>WX_VERIFY_INIT</title>' +
  '<style>html,body{margin:0;padding:0;width:100%;height:100%;background:#ffffff;}' +
  '#btn{position:fixed;left:20px;top:40px;width:320px;height:200px;background:#07c160;color:#fff;font-size:28px;border:none;border-radius:12px;}' +
  '</style></head><body>' +
  '<button id="btn" onclick="doVerify()">VERIFY_NOW</button>' +
  '<script>' +
  'function doVerify(){' +
  '  document.getElementById("btn").style.background = "#1677ff";' +
  '  var s = null, b = null;' +
  '  if (window.WeixinJSBridge && window.WeixinJSBridge.invoke) {' +
  '    s = window.WeixinJSBridge.invoke("verifyTicket", "tk_9527");' +
  '    b = window.WeixinJSBridge.isEnabled();' +
  '  }' +
  '  document.title = "WX_VERIFIED_OK|" + String(s) + "|" + String(b) + "|" + (typeof b);' +
  '}' +
  '</script></body></html>';

class Index extends ViewPU {
  constructor(parent, params, __ls, elmtId = -1, paramsLambda = undefined, extraInfo) {
    super(parent, __ls, elmtId, extraInfo);
    if (typeof paramsLambda === 'function') this.paramsGenerator_ = paramsLambda;
    this._hwv = globalThis.requireNapi('hapsim_webview', false);
    this._webId = this._hwv.create({ ua: 'HapSimTestUA/1.0', visible: true });
    this._events = [];
    this._bridgeCalls = [];
    this._hwv.setEventCallback(this._webId, (evType, payload) => {
      this._events.push({ evType, url: payload && payload.url, title: payload && payload.title });
      if (evType === 'jsBridge') {
        this._bridgeCalls.push(payload);
        console.info('[WV_BRIDGE] ' + JSON.stringify(payload));
        if (payload && payload.method === 'isEnabled') {
          this._hwv.replyJsBridge(this._webId, payload.callId || 1, 'false');
        } else {
          this._hwv.replyJsBridge(this._webId, payload.callId || 1, JSON.stringify('SYNC_TOKEN_42'));
        }
        if (this._bridgeCalls.length >= 2) {
          this._hwv.evalJs(this._webId, 'document.title').then((t) => {
            console.info('[WV_AFTER_CLICK] ' + JSON.stringify({ title: t, calls: this._bridgeCalls.length }));
          });
        }
      }
      if (evType === 'pageEnd') {
        this._hwv.evalJs(this._webId, 'document.title + "|" + navigator.userAgent').then((r) => {
          console.info('[WV_READY] ' + JSON.stringify({ info: this._hwv.getInfo(), evalRes: r, events: this._events.length }));
        });
      }
    });
    this._hwv.registerProxy(this._webId, 'WeixinJSBridge', ['invoke', 'isEnabled']);
    this.finalizeConstruction();
  }
  setInitiallyProvidedValue() {}
  updateStateVars() {}
  purgeVariableDependenciesOnElmtId() {}
  aboutToBeDeleted() { SubscriberManager.Get().delete(this.id__()); this.aboutToBeDeletedInternal(); }
  initialRender() {
    this.observeComponentCreation2(() => {
      Column.create(); Column.width('100%'); Column.height('100%'); Column.backgroundColor('#FFFFFF');
    }, Column);
    // 顶部原生导航栏 (60vp = 180px @3x, 深蓝 #1E293B)
    this.observeComponentCreation2(() => {
      Row.create(); Row.width('100%'); Row.height(60); Row.backgroundColor('#1E293B');
    }, Row);
    this.observeComponentCreation2(() => {
      Text.create('NATIVE TOP BAR'); Text.fontColor('#FFFFFF'); Text.fontSize(18);
    }, Text);
    Text.pop();
    Row.pop();
    // 下方 WebView 容器 (剩余全屏)
    this.observeComponentCreation2(() => {
      Stack.create(); Stack.width('100%'); Stack.layoutWeight(1); Stack.backgroundColor('#EEEEEE');
      const b = this._hwv.bindCurrentNode(this._webId);
      console.info('[WV_BOUND] ' + JSON.stringify(b));
      this._hwv.loadData(this._webId, TEST_HTML, 'text/html', 'utf-8', 'https://weixin.qq.com/');
    }, Stack);
    Stack.pop();
    Column.pop();
  }
  rerender() { this.updateDirtyElements(); }
}

loadDocument(new Index(undefined, {}, undefined, -1, () => {}, { page: 'entry/src/main/ets/pages/Index.ets', line: 1, col: 1 }));
"""
    else:
        index_js = """\
if (!("finalizeConstruction" in ViewPU.prototype)) {
  Reflect.set(ViewPU.prototype, "finalizeConstruction", () => {});
}

class Index extends ViewPU {
  constructor(parent, params, __ls, elmtId = -1, paramsLambda = undefined, extraInfo) {
    super(parent, __ls, elmtId, extraInfo);
    if (typeof paramsLambda === 'function') this.paramsGenerator_ = paramsLambda;
    this._hwv = globalThis.requireNapi('hapsim_webview', false);
    this._webId = this._hwv.create({ url: 'https://weixin.qq.com/verify', ua: 'WXTestUA', visible: true });
    this._hwv.setEventCallback(this._webId, (evType, payload) => {
      if (evType === 'jsBridge') {
        this._hwv.replyJsBridge(this._webId, payload.callId || 1, '{"ok":true}');
      }
      if (evType === 'pageEnd') {
        this._hwv.evalJs(this._webId, 'document.title').then((r) => {
          console.info('[WV_IPC_REPORT] ' + JSON.stringify({ info: this._hwv.getInfo(), evalRes: r, url: payload.url }));
        });
      }
    });
    this._hwv.registerProxy(this._webId, 'WeixinJSBridge', ['invoke', 'isEnabled']);
    this.finalizeConstruction();
  }
  setInitiallyProvidedValue() {}
  updateStateVars() {}
  purgeVariableDependenciesOnElmtId() {}
  aboutToBeDeleted() { SubscriberManager.Get().delete(this.id__()); this.aboutToBeDeletedInternal(); }
  initialRender() {
    this.observeComponentCreation2(() => {
      Column.create(); Column.width('100%'); Column.height('100%');
    }, Column);
    this.observeComponentCreation2(() => {
      Row.create(); Row.width('100%'); Row.height(60); Row.backgroundColor('#1E293B');
    }, Row);
    Row.pop();
    this.observeComponentCreation2(() => {
      Stack.create(); Stack.width('100%'); Stack.layoutWeight(1);
      this._hwv.bindCurrentNode(this._webId);
    }, Stack);
    Stack.pop();
    Column.pop();
  }
  rerender() { this.updateDirtyElements(); }
}

loadDocument(new Index(undefined, {}, undefined, -1, () => {}, { page: 'entry/src/main/ets/pages/Index.ets', line: 1, col: 1 }));
"""

    (src / "ets/pages/Index.js").write_text(index_js)

    tmp_res = work_dir / "res_out"
    tmp_res.mkdir(parents=True, exist_ok=True)
    subprocess.check_call([
        str(RESTOOL), "-i", str(src), "-j", str(src / "module.json"),
        "-p", "com.hapsim.webviewtest", "-o", str(tmp_res),
        "-r", str(tmp_res / "ResourceTable.txt"), "-f",
    ], stdout=subprocess.DEVNULL)
    shutil.copy2(tmp_res / "resources.index", dist / "resources.index")
    shutil.copy2(tmp_res / "module.json", dist / "module.json")
    shutil.copytree(src / "resources", dist / "resources", dirs_exist_ok=True)

    fi = work_dir / "filesInfo.txt"
    fi.write_text("\n".join([
        f"{src / 'ets/entryability/EntryAbility.js'};com.hapsim.webviewtest&entry/src/main/ets/entryability/EntryAbility&;esm;entry/src/main/ets/entryability/EntryAbility.ets;entry",
        f"{src / 'ets/pages/Index.js'};com.hapsim.webviewtest&entry/src/main/ets/pages/Index&;esm;entry/src/main/ets/pages/Index.ets;entry",
    ]) + "\n")
    subprocess.check_call([
        str(ES2ABC), f"@{fi}", "--merge-abc", "--module",
        "--target-api-version=12", f"--output={dist / 'ets/modules.abc'}",
    ])

    hap = dist / "webview_test.hap"
    with zipfile.ZipFile(hap, "w", zipfile.ZIP_DEFLATED) as zf:
        for f in sorted(dist.rglob("*")):
            if f.is_file() and f != hap:
                zf.write(f, f.relative_to(dist))
    return hap


def avg_rgb(img: Image.Image, box: tuple[int, int, int, int]) -> tuple[float, float, float]:
    crop = img.crop(box).convert("RGB")
    px = list(crop.getdata())
    n = max(1, len(px))
    return (sum(p[0] for p in px) / n, sum(p[1] for p in px) / n, sum(p[2] for p in px) / n)


def test_offscreen_mode() -> None:
    print("=== [WebView 1/2] Offscreen WKWebView + RSNode Compositor + Click + JSBridge ===")
    with tempfile.TemporaryDirectory(prefix="hapsim_wv_off_") as td:
        work = Path(td)
        hap = build_webview_test_hap(work / "build", "offscreen")
        with PreviewerRuntime(work_dir=work / "rt") as rt:
            rt.start(hap, width=1080, height=2340, dpi=480, compress_width=1080, compress_height=2340, timeout=20.0)
            ready = None
            deadline = time.time() + 14.0
            while time.time() < deadline:
                for l in rt.get_logs(250):
                    if "[WV_READY] " in l:
                        ready = json.loads(l.split("[WV_READY] ", 1)[1].strip())
                        break
                if ready is not None:
                    break
                time.sleep(0.2)
            assert ready is not None, f"Missing [WV_READY]; logs={rt.get_logs(30)}"
            assert ready["info"]["mode"] == "offscreen-wkwebview", ready
            assert "WX_VERIFY_INIT|HapSimTestUA/1.0" in ready["evalRes"], ready
            time.sleep(0.8)  # let snapshot draw into RSNode

            before_png = ARTIFACTS_DIR / "wv_offscreen_before.png"
            rt.save_screenshot_png(before_png)
            im1 = Image.open(before_png)
            top_bar = avg_rgb(im1, (200, 30, 880, 140))     # #1E293B (30,41,59)
            btn_before = avg_rgb(im1, (180, 360, 700, 700))  # y=180(bar)+120(40vp) -> #07C160
            print(f"  before: top_bar={top_bar} btn_before={btn_before} ready={ready['evalRes']}")
            assert top_bar[2] > top_bar[0] and top_bar[0] < 60, f"Native top bar corrupted: {top_bar}"
            assert btn_before[1] > 150 and btn_before[0] < 60, f"WebView green button not rendered: {btn_before}"

            # Click inside green button at screen (540, 520) -> local (540, 340) -> pt (180, 113)
            rt.tap(540, 520)
            after_info = None
            deadline = time.time() + 6.0
            while time.time() < deadline:
                for l in rt.get_logs(250):
                    if "[WV_AFTER_CLICK] " in l:
                        after_info = json.loads(l.split("[WV_AFTER_CLICK] ", 1)[1].strip())
                        break
                if after_info is not None:
                    break
                time.sleep(0.2)
            assert after_info is not None, f"WebView click/JSBridge did not fire! logs={rt.get_logs(40)}"
            assert after_info["title"] == "WX_VERIFIED_OK|SYNC_TOKEN_42|false|boolean" and after_info["calls"] >= 2, after_info
            time.sleep(0.8)

            after_png = ARTIFACTS_DIR / "wv_offscreen_after.png"
            rt.save_screenshot_png(after_png)
            im2 = Image.open(after_png)
            btn_after = avg_rgb(im2, (180, 360, 700, 700))  # #1677FF (22,119,255)
            print(f"  after click: btn_after={btn_after} after_info={after_info}")
            assert btn_after[2] > 180 and btn_after[2] > btn_after[1] + 60, f"Button did not turn blue: {btn_after}"
            print(f"  PASS! before={before_png} after={after_png}")


def test_host_ipc_mode() -> None:
    print("=== [WebView 2/2] Host IPC Mode (HAPSIM_WEBVIEW_SOCK NDJSON Protocol) ===")
    with tempfile.TemporaryDirectory(prefix="hapsim_wv_ipc_") as td:
        work = Path(td)
        sock_path = work / "webview.sock"
        received: list[dict] = []
        stop_ev = threading.Event()

        srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        srv.bind(str(sock_path))
        srv.listen(4)
        srv.settimeout(0.3)

        def server_loop() -> None:
            while not stop_ev.is_set():
                try:
                    conn, _ = srv.accept()
                except socket.timeout:
                    continue
                except OSError:
                    break
                with conn:
                    conn.settimeout(0.3)
                    buf = b""
                    sent_page_end = False
                    while not stop_ev.is_set():
                        try:
                            chunk = conn.recv(4096)
                        except socket.timeout:
                            continue
                        except OSError:
                            break
                        if not chunk:
                            break
                        buf += chunk
                        while b"\n" in buf:
                            line, buf = buf.split(b"\n", 1)
                            msg = json.loads(line.decode("utf-8"))
                            received.append(msg)
                            cmd = msg.get("cmd")
                            wid = msg.get("id", 1)
                            if cmd == "loadUrl" and not sent_page_end:
                                sent_page_end = True
                                conn.sendall((json.dumps({
                                    "event": "jsBridge", "type": "jsBridge", "webId": wid, "id": wid,
                                    "callId": 7, "proxy": "WeixinJSBridge", "method": "invoke", "args": ["ok"]
                                }) + "\n").encode())
                                conn.sendall((json.dumps({
                                    "event": "pageEnd", "type": "pageEnd", "webId": wid, "id": wid,
                                    "url": msg.get("url", "")
                                }) + "\n").encode())
                            elif cmd == "evalJs":
                                conn.sendall((json.dumps({
                                    "event": "evalResult", "type": "evalResult", "webId": wid, "id": wid,
                                    "reqId": msg.get("reqId"), "result": "IPC_TITLE_OK", "error": ""
                                }) + "\n").encode())

        th = threading.Thread(target=server_loop, daemon=True)
        th.start()
        try:
            hap = build_webview_test_hap(work / "build", "ipc")
            with PreviewerRuntime(work_dir=work / "rt") as rt:
                rt.start(
                    hap, width=1080, height=2340, dpi=480, compress_width=1080, compress_height=2340,
                    extra_env={"HAPSIM_WEBVIEW_SOCK": str(sock_path)}, timeout=20.0,
                )
                rep = None
                deadline = time.time() + 12.0
                while time.time() < deadline:
                    for l in rt.get_logs(250):
                        if "[WV_IPC_REPORT] " in l:
                            rep = json.loads(l.split("[WV_IPC_REPORT] ", 1)[1].strip())
                            break
                    if rep is not None:
                        break
                    time.sleep(0.2)
                assert rep is not None, f"Missing [WV_IPC_REPORT]; received={received}"
                assert rep["info"]["mode"] == "host-ipc" and rep["info"]["sockConnected"] is True, rep
                assert rep["evalRes"] == "IPC_TITLE_OK", rep
                cmds = [m.get("cmd") for m in received]
                set_frames = [m for m in received if m.get("cmd") == "setFrame"]
                print(f"  received cmds={cmds} setFrames={set_frames} report={rep}")
                assert "create" in cmds and "loadUrl" in cmds and "registerJsProxy" in cmds and "jsBridgeResult" in cmds
                assert any(sf.get("origW") == 1080 and sf.get("origH") == 2340 and sf.get("y", 0) >= 150 for sf in set_frames), set_frames
                print("  PASS! Host IPC full round-trip + auto RSNode setFrame verified!")
        finally:
            stop_ev.set()
            srv.close()
            th.join(timeout=2.0)


def main() -> int:
    test_offscreen_mode()
    test_host_ipc_mode()
    print("\nALL HAPSIM_WEBVIEW DUAL-MODE E2E CHECKS PASSED!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
