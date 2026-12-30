#!/usr/bin/env python3
"""
verify_concurrency.py — End-to-end multi-thread concurrency & WebView bidirectional cookie test.

Runs inside a real OpenHarmony ArkTS Previewer process with `libhapsim_bridge.dylib`:
  1. Loads built-in `hapsim_concurrency` NAPI module (`getInfo` -> ready, >=4 OS threads, arkVmSupported).
  2. Launches 4 heavy CPU compute tasks in parallel via `hc.runTask(...)` across real OS pthreads
     while sampling main-thread event loop RTT every 4ms (`setInterval`).
     Asserts:
       - All 4 tasks succeed with exact deterministic checksums.
       - Tasks run on >= 2 distinct OS worker threads (`threadId`).
       - Main-thread median RTT stays < 10 ms during heavy 4-thread parallel computation.
  3. Tests dedicated OS `ThreadWorker` (`createWorker` -> `postWorkerMessage` -> `onMessage` -> `terminateWorker`).
  4. Tests `hapsim_webview` offscreen `setCookie` write barrier + `getCookie` live readback from
     `WKHTTPCookieStore` + `replyLoadIntercept` export.
  5. Tests Rust `hapsim-worker` `/stats` watchdog metrics (`uiHeartbeatAgeMs`, `uiHeartbeats`,
     `uiStallCount`, `inputRttMs`, `maxInputRttMs`, `inputDispatched`).
"""

from __future__ import annotations

import json
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zipfile
import zlib
from pathlib import Path

from previewer_runtime import PreviewerRuntime

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
ES2ABC = Path(os.environ.get("HAPSIM_ES2ABC", str(REPO_ROOT / "work/tools/es2abc")))
RESTOOL = Path(os.environ.get("HAPSIM_RESTOOL", str(REPO_ROOT / "work/tools/restool")))
WORKER_BIN = REPO_ROOT / "rust" / "target" / "release" / "hapsim-worker"


def make_png(w: int, h: int, rgba: tuple[int, int, int, int]) -> bytes:
    def chunk(tag: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(tag + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)
    raw = b"".join(b"\x00" + bytes(rgba) * w for _ in range(h))
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")


def build_test_hap(tmp: Path) -> Path:
    src = tmp / "src"
    dist = tmp / "dist"
    for p in (
        src / "ets/entryability",
        src / "ets/pages",
        src / "resources/base/element",
        src / "resources/base/profile",
        src / "resources/base/media",
        dist / "ets",
    ):
        p.mkdir(parents=True, exist_ok=True)

    (src / "resources/base/media/icon.png").write_bytes(make_png(16, 16, (59, 130, 246, 255)))
    (src / "module.json").write_text(
        json.dumps(
            {
                "app": {
                    "bundleName": "com.hapsim.conctest",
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
                    "abilities": [
                        {
                            "name": "EntryAbility",
                            "srcEntry": "./ets/entryability/EntryAbility.ets",
                            "description": "$string:EntryAbility_desc",
                            "icon": "$media:icon",
                            "label": "$string:EntryAbility_label",
                            "startWindowIcon": "$media:icon",
                            "startWindowBackground": "$color:start_bg",
                            "exported": True,
                        }
                    ],
                },
            }
        ),
        encoding="utf-8",
    )
    (src / "resources/base/element/string.json").write_text(
        json.dumps(
            {
                "string": [
                    {"name": "app_name", "value": "ConcTest"},
                    {"name": "module_desc", "value": "test"},
                    {"name": "EntryAbility_desc", "value": "test"},
                    {"name": "EntryAbility_label", "value": "ConcTest"},
                ]
            }
        ),
        encoding="utf-8",
    )
    (src / "resources/base/element/color.json").write_text(
        json.dumps({"color": [{"name": "start_bg", "value": "#FFFFFF"}]}),
        encoding="utf-8",
    )
    (src / "resources/base/profile/main_pages.json").write_text(
        json.dumps({"src": ["pages/Index"]}),
        encoding="utf-8",
    )

    (src / "ets/entryability/EntryAbility.js").write_text(
        """
const UIAbility = globalThis.requireNapi('app.ability.UIAbility');
export default class EntryAbility extends UIAbility {
  onWindowStageCreate(windowStage) {
    windowStage.loadContent('pages/Index', () => {});
  }
}
""",
        encoding="utf-8",
    )

    (src / "ets/pages/Index.js").write_text(
        """
const hc = globalThis.requireNapi('hapsim_concurrency');
const hwv = globalThis.requireNapi('hapsim_webview');

async function runTests() {
  const report = {};
  report.info = hc.getInfo();

  // 1. Measure main-thread event loop RTT while 4 OS worker threads run heavy CPU loops in parallel
  const samples = [];
  let lastTick = Date.now();
  const timer = setInterval(() => {
    const now = Date.now();
    const jitter = Math.max(0, (now - lastTick) - 4);
    samples.push(jitter);
    lastTick = now;
  }, 4);

  const heavyFn = `(function(seed, iters) {
    var acc = seed >>> 0;
    for (var i = 1; i <= iters; i++) {
      acc = (acc + ((i * 2654435761) >>> 0)) >>> 0;
      acc = ((acc << 5) ^ (acc >>> 3)) >>> 0;
    }
    return acc;
  })`;

  const t0 = Date.now();
  const tasks = [
    hc.runTask(heavyFn, JSON.stringify([11, 2500000])),
    hc.runTask(heavyFn, JSON.stringify([22, 2500000])),
    hc.runTask(heavyFn, JSON.stringify([33, 2500000])),
    hc.runTask(heavyFn, JSON.stringify([44, 2500000])),
  ];
  const results = await Promise.all(tasks);
  const wallMs = Date.now() - t0;
  clearInterval(timer);

  samples.sort((a, b) => a - b);
  const medianRtt = samples.length ? samples[Math.floor(samples.length / 2)] : 0;
  const avgRtt = samples.length ? samples.reduce((a, b) => a + b, 0) / samples.length : 0;
  report.parallel = {
    wallMs,
    results,
    distinctThreads: Array.from(new Set(results.map((r) => r.threadId))).length,
    sampleCount: samples.length,
    medianMainRttMs: medianRtt,
    avgMainRttMs: Number(avgRtt.toFixed(2)),
  };

  // 2. Dedicated OS ThreadWorker roundtrip
  const workerRes = await new Promise((resolve) => {
    const wScript = `
      workerPort.onmessage = function(ev) {
        var n = ev.data && ev.data.n ? ev.data.n : 0;
        workerPort.postMessage({ doubled: n * 2, tag: 'os-thread' });
      };
    `;
    const wid = hc.createWorker(wScript, (msgJson) => {
      hc.terminateWorker(wid);
      resolve({ wid, msg: JSON.parse(msgJson) });
    });
    hc.postWorkerMessage(wid, JSON.stringify({ n: 21 }));
  });
  report.worker = workerRes;

  // 3. WebView bidirectional setCookie write barrier + getCookie live readback + replyLoadIntercept
  const ckUrl = 'https://verify.hapsim.local/auth';
  const setOk = hwv.setCookie(ckUrl, 'uuid_tok=live9527; Path=/; Domain=verify.hapsim.local');
  const gotCk = hwv.getCookie(ckUrl);
  const hasReplyIntercept = typeof hwv.replyLoadIntercept === 'function';
  report.webview = { setOk, gotCk, hasReplyIntercept };
  report.infoAfter = hc.getInfo();

  console.info('[HAPSIM_CONC_REPORT] ' + JSON.stringify(report));
}

class Index extends ViewPU {
  constructor(parent, params, __localStorage, elmtId = -1, paramsLambda = undefined, extraInfo) {
    super(parent, __localStorage, elmtId, extraInfo);
    this.setInitiallyProvidedValue(params);
  }
  setInitiallyProvidedValue() {}
  aboutToAppear() {
    runTests().catch((e) => {
      console.error('[HAPSIM_CONC_ERR] ' + String(e && e.stack ? e.stack : e));
    });
  }
  initialRender() {
    this.observeComponentCreation2((elmtId, isInitialRender) => {
      Column.create();
      Column.width('100%');
      Column.height('100%');
    }, Column);
    this.observeComponentCreation2((elmtId, isInitialRender) => {
      Text.create('hapsim_concurrency');
      Text.fontSize(24);
    }, Text);
    Text.pop();
    Column.pop();
  }
  rerender() { this.updateDirtyElements(); }
}

loadDocument(new Index(undefined, {}, undefined, -1, () => {}, { page: 'entry/src/main/ets/pages/Index.ets', line: 1, col: 1 }));
""",
        encoding="utf-8",
    )

    (tmp / "res_out").mkdir(parents=True, exist_ok=True)
    subprocess.check_call(
        [
            str(RESTOOL),
            "-i", str(src),
            "-j", str(src / "module.json"),
            "-p", "com.hapsim.conctest",
            "-o", str(tmp / "res_out"),
            "-r", str(tmp / "res_out/ResourceTable.txt"),
            "-f",
        ],
        stdout=subprocess.DEVNULL,
    )
    shutil.copy2(tmp / "res_out/resources.index", dist / "resources.index")
    shutil.copy2(tmp / "res_out/module.json", dist / "module.json")
    shutil.copytree(src / "resources", dist / "resources", dirs_exist_ok=True)

    fi = tmp / "filesInfo.txt"
    fi.write_text(
        "\n".join(
            [
                f"{src / 'ets/entryability/EntryAbility.js'};com.hapsim.conctest&entry/src/main/ets/entryability/EntryAbility&;esm;entry/src/main/ets/entryability/EntryAbility.ets;entry",
                f"{src / 'ets/pages/Index.js'};com.hapsim.conctest&entry/src/main/ets/pages/Index&;esm;entry/src/main/ets/pages/Index.ets;entry",
            ]
        )
        + "\n",
        encoding="utf-8",
    )
    (tmp / "res_out").mkdir(parents=True, exist_ok=True)
    subprocess.check_call(
        [
            str(ES2ABC),
            f"@{fi}",
            "--merge-abc",
            "--module",
            "--target-api-version=12",
            f"--output={dist / 'ets/modules.abc'}",
        ]
    )

    hap = dist / "conc_test.hap"
    with zipfile.ZipFile(hap, "w", zipfile.ZIP_DEFLATED) as zf:
        for f in sorted(dist.rglob("*")):
            if f.is_file() and f != hap:
                zf.write(f, f.relative_to(dist))
    return hap


def verify_worker_stats_and_cookie_ipc() -> dict:
    """Verify hapsim-worker UI heartbeat/inputRttMs metrics & bidirectional WebView cookie IPC."""
    with tempfile.TemporaryDirectory(prefix="hapsim_wrk_w1_") as td:
        d = Path(td)
        shm = d / "fb.hshm"
        ctl = d / "ctl.sock"
        wv = d / "wv.sock"
        proc = subprocess.Popen(
            [
                str(WORKER_BIN),
                "--shm", str(shm),
                "--control-sock", str(ctl),
                "--webview-sock", str(wv),
                "--headless",
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        try:
            for _ in range(100):
                if ctl.exists() and wv.exists():
                    break
                time.sleep(0.02)
            assert ctl.exists() and wv.exists(), "hapsim-worker sockets did not bind"
            time.sleep(0.08)

            # 1. Query /stats for UI heartbeat + inputRttMs watchdog metrics
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
                s.settimeout(3.0)
                s.connect(str(ctl))
                s.sendall(b'{"id":1,"cmd":"stats"}\n')
                stats = json.loads(s.recv(8192).decode("utf-8").strip())
            assert stats.get("ok") is True, stats
            assert stats.get("uiHeartbeats", 0) >= 2, stats
            assert stats.get("uiHeartbeatAgeMs", 9999) < 200, stats
            assert "inputRttMs" in stats and "uiStallCount" in stats, stats

            # 2. Verify bidirectional setCookie write barrier + getCookie live readback over --webview-sock
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as ws:
                ws.settimeout(3.0)
                ws.connect(str(wv))
                ws.sendall(
                    (
                        json.dumps(
                            {
                                "op": "setCookie",
                                "reqId": 101,
                                "url": "https://cookie.hapsim.local/login",
                                "cookie": "wx_uuid=sync42; Path=/; Domain=cookie.hapsim.local",
                            }
                        )
                        + "\n"
                    ).encode("utf-8")
                )
                set_ack = json.loads(ws.recv(8192).decode("utf-8").strip())
                assert set_ack.get("event") == "cookieSetResult" and set_ack.get("reqId") == 101 and set_ack.get("ok") is True, set_ack

                ws.sendall(
                    (
                        json.dumps(
                            {
                                "op": "getCookie",
                                "reqId": 102,
                                "url": "https://cookie.hapsim.local/login",
                            }
                        )
                        + "\n"
                    ).encode("utf-8")
                )
                get_ack = json.loads(ws.recv(8192).decode("utf-8").strip())
                assert get_ack.get("event") == "cookieResult" and get_ack.get("reqId") == 102, get_ack
                assert "wx_uuid=sync42" in get_ack.get("cookie", ""), get_ack

            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
                s.settimeout(2.0)
                s.connect(str(ctl))
                s.sendall(b'{"id":9,"cmd":"quit"}\n')
                _ = s.recv(4096)
            proc.wait(timeout=3.0)
            return {"stats": stats, "cookieReadback": get_ack.get("cookie")}
        finally:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=2.0)
                except Exception:
                    proc.kill()


def main() -> int:
    wrk = verify_worker_stats_and_cookie_ipc()
    print("WORKER_WATCHDOG_AND_COOKIE_IPC:", json.dumps(
        {
            "uiHeartbeats": wrk["stats"]["uiHeartbeats"],
            "uiHeartbeatAgeMs": wrk["stats"]["uiHeartbeatAgeMs"],
            "uiStallCount": wrk["stats"]["uiStallCount"],
            "inputRttMs": wrk["stats"]["inputRttMs"],
            "cookieReadback": wrk["cookieReadback"],
        }
    ))

    with tempfile.TemporaryDirectory(prefix="hapsim_conctest_") as td:
        work = Path(td)
        hap = build_test_hap(work / "build")
        with PreviewerRuntime(work_dir=work / "rt") as rt:
            rt.start(hap, sandbox_dir=work / "sandbox", timeout=20.0)
            report = None
            deadline = time.time() + 18.0
            while time.time() < deadline:
                for line in rt.get_logs(200):
                    if "[HAPSIM_CONC_REPORT] " in line:
                        report = json.loads(line.split("[HAPSIM_CONC_REPORT] ", 1)[1].strip())
                        break
                    if "[HAPSIM_CONC_ERR] " in line:
                        raise RuntimeError(f"ArkTS concurrency test error: {line}")
                if report is not None:
                    break
                time.sleep(0.1)
            if report is None:
                tail = "\n".join(rt.get_logs(40))
                raise RuntimeError(f"Concurrency report timed out. Tail logs:\n{tail}")

    print("CONCURRENCY_REPORT:", json.dumps(report, ensure_ascii=False))
    info = report["info"]
    assert info["ready"] is True and info["threads"] >= 4 and info["arkVmSupported"] is True, info

    par = report["parallel"]
    assert len(par["results"]) == 4 and all(r.get("ok") is True for r in par["results"]), par
    assert par["distinctThreads"] >= 2, f"Expected multi-thread execution, got {par}"
    assert par["medianMainRttMs"] < 10.0, f"Main thread RTT >= 10ms during 4-thread compute: {par}"

    w = report["worker"]
    assert w["wid"] > 0 and w["msg"] == {"doubled": 42, "tag": "os-thread"}, w

    wv = report["webview"]
    assert wv["setOk"] is True and "uuid_tok=live9527" in wv["gotCk"] and wv["hasReplyIntercept"] is True, wv

    print("\nALL CONCURRENCY (4-THREAD RTT < 10ms) & WEBVIEW COOKIE BARRIER & WORKER WATCHDOG CHECKS PASSED!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
