/*
 * hapsim Cross-Platform @ohos.* / @hms.* Kit Polyfill Layer (Standalone, Zero-SDK)
 *
 * Compiled via open-source `es2abc` into standard PANDA\0\0\0 bytecode
 * (`polyfills/build/hapsim_polyfill.abc`), directly reusable on BOTH
 * macOS ARM64 (single-process host) and Linux ARM64
 * (RK3588 / cloud server / Docker linux/arm64).
 *
 * Injection modes:
 *   1. Standalone runtime polyfill directory (`prepare_standalone_polyfill_dir`):
 *      loads `hapsim_polyfill.abc` BEFORE EntryAbility runs, with per-app
 *      `module.json` metadata & viewport dimensions patched in-place into the
 *      32KB runtime config slot (zero runtime compiler dependency).
 *      Hooks `globalThis.requireNapi`, `globalThis.requireInternal`,
 *      and `globalThis.hosMockFunc` (including via property trap so later
 *      assignments by runtime mock loaders stay wrapped underneath us).
 *   2. Direct ArkJS / Linux headless host mode: execute this ABC once after
 *      VM init, or call `globalThis.__hapsimConfigure(cfg)` to inject live
 *      bundle metadata (`module.json`) and viewport metrics.
 */
(function (G) {
  'use strict';

  if (G.__hapsimPolyfillInstalled) {
    return;
  }
  G.__hapsimPolyfillInstalled = true;

  // Install globalThis.canIUse BEFORE Previewer's `jsMockSystemPlugin` runs
  // (`commonjsGlobal.canIUse = commonjsGlobal.canIUse || (() => false)`).
  // Phone-profile SystemCapabilities return true so apps like Douyin EzRouter.init()
  // do not skip dynamic route registration.
  try {
    G.canIUse = function canIUse(syscap) {
      var s = String(syscap || '');
      if (!s) return false;
      if (/^SystemCapability\.(?:PC|Car|TV|Wearable|Watch|SmartVision)\./i.test(s)) return false;
      return true;
    };
  } catch (_) {}

  // =========================================================================
  // 0. Runtime Configuration (overridable via __HAPSIM_CONFIG__ or build patch)
  // =========================================================================
  var DEFAULT_CONFIG = {
    width: 390,
    height: 844,
    density: 480,
    statusBarHeight: 117,
    navBarHeight: 84,
    locale: 'zh-Hans-CN',
    language: 'zh-Hans',
    region: 'CN',
    timezone: 'Asia/Shanghai',
    device: {
      brand: 'HUAWEI',
      manufacture: 'HUAWEI',
      marketName: 'HUAWEI Mate',
      productSeries: 'BRE',
      productModel: 'BRE-AL80',
      softwareModel: 'BRE-AL80',
      hardwareModel: 'HL2BREAL80M',
      hardwareProfile: 'default',
      serial: 'HAPSIM2026000001',
      bootloaderVersion: 'bootloader-5.1.0',
      abiList: 'arm64-v8a',
      securityPatchTag: '2026-12-01',
      displayVersion: 'BRE-AL80 5.1.0.65(SP1C00E64R1P2)',
      incrementalVersion: '5.1.0.65',
      osReleaseType: 'Release',
      osFullName: 'OpenHarmony-5.1.0.65',
      majorVersion: 5,
      seniorVersion: 1,
      featureVersion: 0,
      buildVersion: 65,
      sdkApiVersion: 20,
      firstApiVersion: 12,
      versionId: 'phone/HUAWEI/HUAWEI/BRE/OpenHarmony-5.1.0.65/BRE-AL80/BRE-AL80/20/default/release',
      buildType: 'default',
      buildUser: 'release',
      buildHost: 'cn-central-hcd-2a-11b82623c1732702960',
      buildTime: '20261225',
      buildRootHash: 'a1b2c3d4e5f60718293a4b5c6d7e8f90',
      deviceType: 'phone',
      udid: 'HAPSIM2026000001A1B2C3D4E5F60718293A4B5C6D7E8F901122334455667788',
      ODID: '8f3a1c2e-9b4d-4e7a-a610-492900006301',
      oaid: 'a4f8b249-2900-4063-9c71-8e5d3a1f2049',
      distributionOSName: 'HarmonyOS',
      distributionOSVersion: '5.1.0',
      distributionOSApiVersion: 50100,
      distributionOSReleaseType: 'Release',
      performanceClass: 2,
      chipType: 'Kirin'
    },
    bundle: {
      bundleName: 'com.hapsim.app',
      displayName: '',
      labelId: 0,
      iconId: 0,
      moduleLabelId: 0,
      moduleIconId: 0,
      vendor: 'hapsim',
      versionCode: 1000000,
      versionName: '1.0.0',
      minCompatibleVersionCode: 1000000,
      targetVersion: 20,
      moduleName: 'entry',
      mainElementName: 'EntryAbility',
      appId: 'com.hapsim.app_hapsim00000000000000000000',
      appIdentifier: '6917560000000000001',
      fingerprint: 'A1B2C3D4E5F60718293A4B5C6D7E8F90A1B2C3D4E5F60718293A4B5C6D7E8F90',
      permissions: []
    },
    location: {
      latitude: 39.9087,
      longitude: 116.3975,
      altitude: 43.5,
      accuracy: 12.0,
      speed: 0.0,
      direction: 0.0
    }
  };

  // Optional build-time or zero-tooling binary-patched config slot (replaced by build_polyfill.py)
  var RUNTIME_CFG_SLOT = /*__HAPSIM_RUNTIME_CFG_SLOT__*/ "";
  var INJECTED_CONFIG = /*__HAPSIM_INJECTED_CONFIG__*/ null;
  var _cfgBeginMark = '__HAPSIM_' + 'CFG_BEGIN__';
  var _cfgEndMark = '__HAPSIM_' + 'CFG_END__';
  if (!INJECTED_CONFIG && typeof RUNTIME_CFG_SLOT === 'string' &&
      RUNTIME_CFG_SLOT.indexOf(_cfgBeginMark) === 0) {
    var slotEnd = RUNTIME_CFG_SLOT.lastIndexOf(_cfgEndMark);
    if (slotEnd > _cfgBeginMark.length) {
      var slotJson = RUNTIME_CFG_SLOT.slice(_cfgBeginMark.length, slotEnd).trim();
      if (slotJson.length > 0 && slotJson.charAt(0) === '{') {
        try { INJECTED_CONFIG = JSON.parse(slotJson); } catch (_) {}
      }
    }
  }

  function mergeShallow(dst, src) {
    if (!src || typeof src !== 'object') return dst;
    var keys = Object.keys(src);
    for (var i = 0; i < keys.length; i++) {
      var k = keys[i];
      if (src[k] && typeof src[k] === 'object' && !Array.isArray(src[k]) &&
          dst[k] && typeof dst[k] === 'object' && !Array.isArray(dst[k])) {
        mergeShallow(dst[k], src[k]);
      } else if (src[k] !== undefined) {
        dst[k] = src[k];
      }
    }
    return dst;
  }

  var CFG = mergeShallow(JSON.parse(JSON.stringify(DEFAULT_CONFIG)), INJECTED_CONFIG);
  if (G.__HAPSIM_CONFIG__) {
    mergeShallow(CFG, G.__HAPSIM_CONFIG__);
  }
  function sanitizeDeviceFingerprints() {
    if (!CFG.device || typeof CFG.device !== 'object') return;
    if (typeof CFG.device.ODID === 'string' && CFG.device.ODID.toLowerCase().indexOf('hapsim') >= 0) {
      CFG.device.ODID = '8f3a1c2e-9b4d-4e7a-a610-492900006301';
    }
    if (typeof CFG.device.buildHost === 'string' && CFG.device.buildHost.toLowerCase().indexOf('hapsim') >= 0) {
      CFG.device.buildHost = 'cn-central-hcd-2a-11b82623c1732702960';
    }
  }
  sanitizeDeviceFingerprints();

  G.__hapsimConfigure = function (patch) {
    mergeShallow(CFG, patch);
    sanitizeDeviceFingerprints();
    return CFG;
  };
  G.__hapsimGetConfig = function () {
    return CFG;
  };

  // =========================================================================
  // 1. Logging & Missing-API Telemetry
  // =========================================================================
  var missingSeen = Object.create(null);
  var missingLog = [];
  var polyfillHits = Object.create(null);
  G.__hapsimMissingLog = missingLog;
  G.__hapsimPolyfillHits = polyfillHits;

  function logInfo(msg) {
    try {
      if (typeof console !== 'undefined' && typeof console.info === 'function') {
        console.info('[hapsim-polyfill] ' + msg);
      }
    } catch (_) {}
  }

  function logMissing(tag, detail) {
    var key = detail ? (tag + '::' + detail) : tag;
    if (missingSeen[key]) return;
    missingSeen[key] = true;
    missingLog.push(key);
    try {
      if (typeof console !== 'undefined' && typeof console.warn === 'function') {
        console.warn('[hapsim-polyfill][MISSING] ' + key);
      }
    } catch (_) {}
  }

  function recordHit(name) {
    polyfillHits[name] = (polyfillHits[name] || 0) + 1;
  }

  // Helper: supports both HarmonyOS AsyncCallback (last arg is function) and Promise
  function asyncResult(args, valueOrFn) {
    var last = args && args.length > 0 ? args[args.length - 1] : undefined;
    var val;
    try {
      val = typeof valueOrFn === 'function' ? valueOrFn() : valueOrFn;
    } catch (e) {
      if (typeof last === 'function') {
        try { last(e, undefined); } catch (_) {}
        return undefined;
      }
      return Promise.reject(e);
    }
    if (typeof last === 'function') {
      try { last(undefined, val); } catch (_) {}
      return undefined;
    }
    return Promise.resolve(val);
  }

  // =========================================================================
  // 2. Permissive SafeProxy Fallback (Cycle-proof & Depth-bounded)
  // =========================================================================
  var _safeProxyDepth = 0;
  function noopFn() { return undefined; }

  function createSafeProxy(pathName, depth, resolvable) {
    var d = depth || 0;
    if (d >= 3 || _safeProxyDepth > 6) {
      return resolvable ? Promise.resolve({}) : {};
    }
    var target = function () {};
    target.__hapsimProxyPath = pathName;

    var handler = {
      get: function (t, prop) {
        if (prop === '__isHapsimProxy') return true;
        if (prop === '__hapsimProxyPath') return pathName;
        if (prop === 'then') {
          if (resolvable) {
            return function (resolve) {
              var res = (d + 1 >= 3) ? {} : createSafeProxy(pathName + '.resolved', d + 1, false);
              if (typeof resolve === 'function') {
                return Promise.resolve(resolve(res));
              }
              return Promise.resolve(res);
            };
          }
          // Make non-resolvable SafeProxy NOT stall `await`: resolve to itself immediately
          return undefined;
        }
        if (resolvable && prop === 'catch') {
          return function () { return Promise.resolve({}); };
        }
        if (resolvable && prop === 'finally') {
          return function (fn) {
            if (typeof fn === 'function') { try { fn(); } catch (_) {} }
            return Promise.resolve({});
          };
        }
        if (prop === Symbol.toPrimitive) {
          return function (hint) {
            return hint === 'number' ? 0 : '';
          };
        }
        if (prop === Symbol.iterator) {
          return function () {
            return { next: function () { return { done: true, value: undefined }; } };
          };
        }
        if (prop === Symbol.toStringTag) return 'Object';
        if (typeof prop === 'symbol') return undefined;
        if (prop === 'toString') return function () { return '[HapsimStub:' + pathName + ']'; };
        if (prop === 'valueOf') return function () { return 0; };
        if (prop === 'toJSON') return function () { return {}; };
        if (prop === 'length' || prop === 'size' || prop === 'byteLength') return 0;
        if (prop === 'done') return true;
        if (prop === 'hasNext') return function () { return false; };
        if (prop === 'prototype') return t.prototype;
        if (prop === 'constructor') return Object;
        if (prop === '__proto__') return Object.prototype;
        if (prop === 'hasOwnProperty' || prop === 'isPrototypeOf' || prop === 'propertyIsEnumerable' || prop === 'toLocaleString') {
          return Object.prototype[prop];
        }
        if (_safeProxyDepth > 6) return undefined;
        _safeProxyDepth++;
        try {
          var childPath = pathName + '.' + String(prop);
          logMissing(pathName, String(prop));
          if (d >= 2) return noopFn;
          return createSafeProxy(childPath, d + 1, false);
        } finally {
          _safeProxyDepth--;
        }
      },
      apply: function (t, thisArg, argList) {
        if (_safeProxyDepth > 6) return undefined;
        _safeProxyDepth++;
        try {
          logMissing(pathName, 'call(' + (argList ? argList.length : 0) + ')');
          if (argList && argList.length > 0 && typeof argList[argList.length - 1] === 'function') {
            var cb = argList[argList.length - 1];
            try { cb(undefined, {}); } catch (_) {}
            return undefined;
          }
          if (d >= 2) return {};
          return createSafeProxy(pathName + '()', d + 1, true);
        } finally {
          _safeProxyDepth--;
        }
      },
      construct: function (t, argList) {
        if (_safeProxyDepth > 6) return {};
        _safeProxyDepth++;
        try {
          logMissing(pathName, 'new(' + (argList ? argList.length : 0) + ')');
          if (d >= 2) return {};
          return createSafeProxy(pathName + '{}', d + 1, false);
        } finally {
          _safeProxyDepth--;
        }
      },
      has: function () { return false; },
      set: function (t, prop, val) {
        try { t[prop] = val; } catch (_) {}
        return true;
      }
    };
    return new Proxy(target, handler);
  }

  function createResolvableStub(pathName, depth) {
    return createSafeProxy(pathName, depth, true);
  }

  // Wrap a concrete polyfill object as a REAL plain JSObject (required by ArkCompiler
  // C++ ESM named-import resolver, which rejects JSProxy root module objects!)
  // while attaching SafeProxy on the prototype chain for permissive fallback,
  // and optionally inheriting all enum/export keys from Previewer's base mock/native object.
  function wrapWithFallback(modName, impl, baseObj) {
    if (!impl || (typeof impl !== 'object' && typeof impl !== 'function')) {
      return impl;
    }
    var proto = createSafeProxy(modName, 1);
    var obj = Object.create(proto);
    function defOwn(k, v) {
      try {
        Object.defineProperty(obj, k, {
          value: v,
          writable: true,
          enumerable: true,
          configurable: true
        });
      } catch (_) {}
    }
    if (baseObj && (typeof baseObj === 'object' || typeof baseObj === 'function')) {
      var bkeys = Object.keys(baseObj);
      for (var i = 0; i < bkeys.length; i++) {
        var bk = bkeys[i];
        try { defOwn(bk, baseObj[bk]); } catch (_) {}
      }
    }
    var keys = Object.keys(impl);
    for (var j = 0; j < keys.length; j++) {
      var k = keys[j];
      defOwn(k, impl[k]);
    }
    return obj;
  }

  // =========================================================================
  // 3. Pure-JS Crypto / Encoding Utilities (UTF-8, Base64, MD5, SHA-1, SHA-256)
  // =========================================================================
  function utf8Encode(str) {
    str = String(str == null ? '' : str);
    var out = [];
    for (var i = 0; i < str.length; i++) {
      var c = str.charCodeAt(i);
      if (c < 0x80) {
        out.push(c);
      } else if (c < 0x800) {
        out.push(0xc0 | (c >> 6), 0x80 | (c & 0x3f));
      } else if (c >= 0xd800 && c <= 0xdbff && i + 1 < str.length) {
        var c2 = str.charCodeAt(++i);
        var cp = 0x10000 + (((c & 0x3ff) << 10) | (c2 & 0x3ff));
        out.push(
          0xf0 | (cp >> 18),
          0x80 | ((cp >> 12) & 0x3f),
          0x80 | ((cp >> 6) & 0x3f),
          0x80 | (cp & 0x3f)
        );
      } else {
        out.push(0xe0 | (c >> 12), 0x80 | ((c >> 6) & 0x3f), 0x80 | (c & 0x3f));
      }
    }
    return new Uint8Array(out);
  }

  function utf8Decode(bytes) {
    if (!bytes) return '';
    var arr = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes.buffer || bytes);
    var out = '';
    var i = 0;
    while (i < arr.length) {
      var b0 = arr[i++];
      if (b0 < 0x80) {
        out += String.fromCharCode(b0);
      } else if ((b0 & 0xe0) === 0xc0 && i < arr.length) {
        var b1 = arr[i++];
        out += String.fromCharCode(((b0 & 0x1f) << 6) | (b1 & 0x3f));
      } else if ((b0 & 0xf0) === 0xe0 && i + 1 < arr.length) {
        var c1 = arr[i++], c2 = arr[i++];
        out += String.fromCharCode(((b0 & 0x0f) << 12) | ((c1 & 0x3f) << 6) | (c2 & 0x3f));
      } else if ((b0 & 0xf8) === 0xf0 && i + 2 < arr.length) {
        var d1 = arr[i++], d2 = arr[i++], d3 = arr[i++];
        var cp = ((b0 & 0x07) << 18) | ((d1 & 0x3f) << 12) | ((d2 & 0x3f) << 6) | (d3 & 0x3f);
        cp -= 0x10000;
        out += String.fromCharCode(0xd800 + (cp >> 10), 0xdc00 + (cp & 0x3ff));
      }
    }
    return out;
  }

  var B64_CHARS = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
  function base64EncodeBytes(bytes) {
    var arr = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes);
    var out = '';
    for (var i = 0; i < arr.length; i += 3) {
      var a = arr[i];
      var b = i + 1 < arr.length ? arr[i + 1] : 0;
      var c = i + 2 < arr.length ? arr[i + 2] : 0;
      var trip = (a << 16) | (b << 8) | c;
      out += B64_CHARS[(trip >> 18) & 63];
      out += B64_CHARS[(trip >> 12) & 63];
      out += (i + 1 < arr.length) ? B64_CHARS[(trip >> 6) & 63] : '=';
      out += (i + 2 < arr.length) ? B64_CHARS[trip & 63] : '=';
    }
    return out;
  }

  function base64DecodeBytes(str) {
    var clean = String(str || '').replace(/-/g, '+').replace(/_/g, '/').replace(/[^A-Za-z0-9+/=]/g, '');
    var out = [];
    for (var i = 0; i < clean.length; i += 4) {
      var a = B64_CHARS.indexOf(clean[i]);
      var b = (i + 1 < clean.length) ? B64_CHARS.indexOf(clean[i + 1]) : -1;
      var c = (i + 2 < clean.length && clean[i + 2] !== '=') ? B64_CHARS.indexOf(clean[i + 2]) : -1;
      var d = (i + 3 < clean.length && clean[i + 3] !== '=') ? B64_CHARS.indexOf(clean[i + 3]) : -1;
      if (a < 0 || b < 0) break;
      out.push((a << 2) | (b >> 4));
      if (c >= 0) out.push(((b & 15) << 4) | (c >> 2));
      if (d >= 0) out.push(((c & 3) << 6) | d);
    }
    return new Uint8Array(out);
  }

  // Real SHA-256 implementation (FIPS 180-4)
  var SHA256_K = [
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
  ];

  function sha256(input) {
    var msg = input instanceof Uint8Array ? input : utf8Encode(input);
    var len = msg.length;
    var bitLenHi = Math.floor(len / 0x20000000);
    var bitLenLo = (len << 3) >>> 0;
    var padLen = ((len + 9 + 63) & ~63);
    var buf = new Uint8Array(padLen);
    buf.set(msg);
    buf[len] = 0x80;
    buf[padLen - 8] = (bitLenHi >>> 24) & 0xff;
    buf[padLen - 7] = (bitLenHi >>> 16) & 0xff;
    buf[padLen - 6] = (bitLenHi >>> 8) & 0xff;
    buf[padLen - 5] = bitLenHi & 0xff;
    buf[padLen - 4] = (bitLenLo >>> 24) & 0xff;
    buf[padLen - 3] = (bitLenLo >>> 16) & 0xff;
    buf[padLen - 2] = (bitLenLo >>> 8) & 0xff;
    buf[padLen - 1] = bitLenLo & 0xff;

    var h0 = 0x6a09e667, h1 = 0xbb67ae85, h2 = 0x3c6ef372, h3 = 0xa54ff53a;
    var h4 = 0x510e527f, h5 = 0x9b05688c, h6 = 0x1f83d9ab, h7 = 0x5be0cd19;
    var w = new Int32Array(64);

    for (var off = 0; off < padLen; off += 64) {
      for (var i = 0; i < 16; i++) {
        var j = off + i * 4;
        w[i] = (buf[j] << 24) | (buf[j + 1] << 16) | (buf[j + 2] << 8) | buf[j + 3];
      }
      for (var k = 16; k < 64; k++) {
        var s0 = ((w[k - 15] >>> 7) | (w[k - 15] << 25)) ^ ((w[k - 15] >>> 18) | (w[k - 15] << 14)) ^ (w[k - 15] >>> 3);
        var s1 = ((w[k - 2] >>> 17) | (w[k - 2] << 15)) ^ ((w[k - 2] >>> 19) | (w[k - 2] << 13)) ^ (w[k - 2] >>> 10);
        w[k] = (w[k - 16] + s0 + w[k - 7] + s1) | 0;
      }
      var a = h0, b = h1, c = h2, d = h3, e = h4, f = h5, g = h6, h = h7;
      for (var r = 0; r < 64; r++) {
        var S1 = ((e >>> 6) | (e << 26)) ^ ((e >>> 11) | (e << 21)) ^ ((e >>> 25) | (e << 7));
        var ch = (e & f) ^ ((~e) & g);
        var t1 = (h + S1 + ch + SHA256_K[r] + w[r]) | 0;
        var S0 = ((a >>> 2) | (a << 30)) ^ ((a >>> 13) | (a << 19)) ^ ((a >>> 22) | (a << 10));
        var maj = (a & b) ^ (a & c) ^ (b & c);
        var t2 = (S0 + maj) | 0;
        h = g; g = f; f = e; e = (d + t1) | 0;
        d = c; c = b; b = a; a = (t1 + t2) | 0;
      }
      h0 = (h0 + a) | 0; h1 = (h1 + b) | 0; h2 = (h2 + c) | 0; h3 = (h3 + d) | 0;
      h4 = (h4 + e) | 0; h5 = (h5 + f) | 0; h6 = (h6 + g) | 0; h7 = (h7 + h) | 0;
    }
    var hs = [h0, h1, h2, h3, h4, h5, h6, h7];
    var out = new Uint8Array(32);
    for (var n = 0; n < 8; n++) {
      out[n * 4] = (hs[n] >>> 24) & 0xff;
      out[n * 4 + 1] = (hs[n] >>> 16) & 0xff;
      out[n * 4 + 2] = (hs[n] >>> 8) & 0xff;
      out[n * 4 + 3] = hs[n] & 0xff;
    }
    return out;
  }

  function hmacSha256(keyBytes, dataBytes) {
    var k = keyBytes instanceof Uint8Array ? keyBytes : utf8Encode(keyBytes);
    if (k.length > 64) k = sha256(k);
    var ipad = new Uint8Array(64);
    var opad = new Uint8Array(64);
    for (var i = 0; i < 64; i++) {
      var kb = i < k.length ? k[i] : 0;
      ipad[i] = kb ^ 0x36;
      opad[i] = kb ^ 0x5c;
    }
    var inner = new Uint8Array(64 + dataBytes.length);
    inner.set(ipad);
    inner.set(dataBytes, 64);
    var innerHash = sha256(inner);
    var outer = new Uint8Array(64 + 32);
    outer.set(opad);
    outer.set(innerHash, 64);
    return sha256(outer);
  }

  function concatBytes(chunks) {
    var total = 0;
    for (var i = 0; i < chunks.length; i++) total += chunks[i].length;
    var out = new Uint8Array(total);
    var off = 0;
    for (var j = 0; j < chunks.length; j++) {
      out.set(chunks[j], off);
      off += chunks[j].length;
    }
    return out;
  }

  function toHex(bytes) {
    var s = '';
    for (var i = 0; i < bytes.length; i++) {
      var h = bytes[i].toString(16);
      s += h.length < 2 ? ('0' + h) : h;
    }
    return s;
  }

  var rngState = 0x5a17f329;
  function randomBytes(n) {
    var out = new Uint8Array(n);
    for (var i = 0; i < n; i++) {
      rngState = (rngState * 1664525 + 1013904223) >>> 0;
      out[i] = (rngState >>> 16) & 0xff;
    }
    return out;
  }

  function genUUID() {
    var b = randomBytes(16);
    b[6] = (b[6] & 0x0f) | 0x40;
    b[8] = (b[8] & 0x3f) | 0x80;
    var h = toHex(b);
    return h.slice(0, 8) + '-' + h.slice(8, 12) + '-' + h.slice(12, 16) + '-' + h.slice(16, 20) + '-' + h.slice(20, 32);
  }

  // =========================================================================
  // 4. Native Window / WindowStage Patching (Fixes 0x0 windowRect deadlock!)
  // =========================================================================
  function buildAvoidArea(type) {
    // 0: TYPE_SYSTEM (status bar + bottom nav bar), 1: TYPE_CUTOUT, 2: TYPE_SYSTEM_GESTURE, 3: TYPE_KEYBOARD, 4: TYPE_NAVIGATION_INDICATOR
    var zero = { left: 0, top: 0, width: 0, height: 0 };
    if (type === 0) {
      return {
        visible: true,
        leftRect: zero,
        topRect: { left: 0, top: 0, width: CFG.width, height: CFG.statusBarHeight },
        rightRect: zero,
        bottomRect: { left: 0, top: CFG.height - CFG.navBarHeight, width: CFG.width, height: CFG.navBarHeight }
      };
    }
    if (type === 4) {
      return {
        visible: true,
        leftRect: zero,
        topRect: zero,
        rightRect: zero,
        bottomRect: { left: 0, top: CFG.height - CFG.navBarHeight, width: CFG.width, height: CFG.navBarHeight }
      };
    }
    return { visible: false, leftRect: zero, topRect: zero, rightRect: zero, bottomRect: zero };
  }

  function patchWindowInstance(win) {
    if (!win || typeof win !== 'object' || win.__hapsimWinPatched) return win;
    // Patch IN-PLACE on the real NAPI Window object (never wrap in a Proxy,
    // because ArkUI AppStorage/stateMgmt inspects Symbol(__v2_deco_meta__) & native brand!)
    try {
      var origGetProps = typeof win.getWindowProperties === 'function' ? win.getWindowProperties.bind(win) : null;
      var origGetAvoid = typeof win.getWindowAvoidArea === 'function' ? win.getWindowAvoidArea.bind(win) : null;

      var safeGetProps = function () {
        var props = null;
        if (origGetProps) {
          try { props = origGetProps(); } catch (_) {}
        }
        if (!props || typeof props !== 'object') props = {};
        var r = props.windowRect;
        if (!r || !(r.width > 0) || !(r.height > 0) || (CFG.height > CFG.width && r.height === r.width)) {
          props = Object.assign({}, props, {
            windowRect: { left: 0, top: 0, width: CFG.width, height: CFG.height },
            drawableRect: { left: 0, top: 0, width: CFG.width, height: CFG.height },
            type: props.type !== undefined ? props.type : 1,
            isFullScreen: props.isFullScreen !== undefined ? props.isFullScreen : true,
            isLayoutFullScreen: props.isLayoutFullScreen !== undefined ? props.isLayoutFullScreen : true,
            focusable: true,
            touchable: true,
            brightness: 0.8,
            isKeepScreenOn: false,
            isPrivacyMode: false,
            id: props.id !== undefined ? props.id : 1
          });
        }
        return props;
      };
      try { win.getWindowProperties = safeGetProps; } catch (_) {}
      if (win.getWindowProperties !== safeGetProps) {
        try { Object.defineProperty(win, 'getWindowProperties', { value: safeGetProps, writable: true, enumerable: true, configurable: true }); } catch (__) {}
      }

      function normalizeAvoidArea(areaType, res) {
        var fb = buildAvoidArea(areaType);
        if (!res || typeof res !== 'object') return fb;
        if (areaType === 0) {
          var needTop = !res.topRect || !(res.topRect.height > 0);
          var needBot = !res.bottomRect || !(res.bottomRect.height > 0);
          if (needTop && needBot) return fb;
          if (needTop || needBot) {
            return {
              visible: true,
              leftRect: res.leftRect || fb.leftRect,
              topRect: needTop ? fb.topRect : res.topRect,
              rightRect: res.rightRect || fb.rightRect,
              bottomRect: needBot ? fb.bottomRect : res.bottomRect
            };
          }
        }
        if (areaType === 4 && (!res.bottomRect || !(res.bottomRect.height > 0))) return fb;
        return res;
      }

      var safeGetAvoid = function (areaType) {
        if (origGetAvoid) {
          try {
            var res = origGetAvoid(areaType);
            return normalizeAvoidArea(areaType, res);
          } catch (_) {}
        }
        return buildAvoidArea(areaType);
      };
      try { win.getWindowAvoidArea = safeGetAvoid; } catch (_) {}
      if (win.getWindowAvoidArea !== safeGetAvoid) {
        try { Object.defineProperty(win, 'getWindowAvoidArea', { value: safeGetAvoid, writable: true, enumerable: true, configurable: true }); } catch (__) {}
      }
      // Also wrap win.on('avoidAreaChange', cb) so Previewer's zero-rect UpdateAvoidArea events
      // never overwrite the real 117px status bar / 84px nav bar heights (fixes Kuaishou sbh=0&nbh=0!).
      try {
        if (typeof win.on === 'function' && !win.__hapsimAvoidOnWrapped) {
          var origWinOn = win.on.bind(win);
          var avoidCbMap = new WeakMap();
          var wrappedWinOn = function (evType, cb) {
            if (String(evType || '') === 'avoidAreaChange' && typeof cb === 'function') {
              var wrappedCb = function (ev) {
                if (ev && typeof ev === 'object') {
                  var normArea = normalizeAvoidArea(ev.type, ev.area);
                  return cb({ type: ev.type, area: normArea });
                }
                return cb(ev);
              };
              avoidCbMap.set(cb, wrappedCb);
              return origWinOn(evType, wrappedCb);
            }
            return origWinOn.apply(null, arguments);
          };
          win.on = wrappedWinOn;
          if (typeof win.off === 'function') {
            var origWinOff = win.off.bind(win);
            win.off = function (evType, cb) {
              if (String(evType || '') === 'avoidAreaChange' && typeof cb === 'function' && avoidCbMap.has(cb)) {
                var wcb = avoidCbMap.get(cb);
                avoidCbMap.delete(cb);
                return origWinOff(evType, wcb);
              }
              return origWinOff.apply(null, arguments);
            };
          }
          win.__hapsimAvoidOnWrapped = true;
        }
      } catch (_) {}
      // Also patch Window.prototype.getWindowAvoidArea & getWindowProperties once so any raw
      // native Window handle bypassing getMainWindow/getLastWindow still gets 1080x2340 & 117/84!
      try {
        var winProto = Object.getPrototypeOf(win);
        if (winProto && winProto !== Object.prototype && !winProto.__hapsimAvoidProtoPatched &&
            typeof winProto.getWindowAvoidArea === 'function') {
          var origProtoAvoid = winProto.getWindowAvoidArea;
          Object.defineProperty(winProto, 'getWindowAvoidArea', {
            configurable: true,
            enumerable: true,
            writable: true,
            value: function (areaType) {
              try {
                var r = origProtoAvoid.apply(this, arguments);
                return normalizeAvoidArea(areaType, r);
              } catch (_) {
                return buildAvoidArea(areaType);
              }
            }
          });
          if (typeof winProto.on === 'function' && !winProto.__hapsimAvoidProtoOnWrapped) {
            var origProtoOn = winProto.on;
            Object.defineProperty(winProto, 'on', {
              configurable: true,
              enumerable: true,
              writable: true,
              value: function (evType, cb) {
                if (String(evType || '') === 'avoidAreaChange' && typeof cb === 'function') {
                  var wcb = function (ev) {
                    if (ev && typeof ev === 'object') {
                      return cb({ type: ev.type, area: normalizeAvoidArea(ev.type, ev.area) });
                    }
                    return cb(ev);
                  };
                  return origProtoOn.call(this, evType, wcb);
                }
                return origProtoOn.apply(this, arguments);
              }
            });
            try { winProto.__hapsimAvoidProtoOnWrapped = true; } catch (_) {}
          }
          if (typeof winProto.getWindowProperties === 'function') {
            var origProtoProps = winProto.getWindowProperties;
            Object.defineProperty(winProto, 'getWindowProperties', {
              configurable: true,
              enumerable: true,
              writable: true,
              value: function () {
                var pr = null;
                try { pr = origProtoProps.apply(this, arguments); } catch (_) {}
                if (!pr || typeof pr !== 'object') pr = {};
                var wr = pr.windowRect;
                if (!wr || !(wr.width > 0) || !(wr.height > 0) || (CFG.height > CFG.width && wr.height === wr.width)) {
                  pr = Object.assign({}, pr, {
                    windowRect: { left: 0, top: 0, width: CFG.width, height: CFG.height },
                    drawableRect: { left: 0, top: 0, width: CFG.width, height: CFG.height },
                    type: pr.type !== undefined ? pr.type : 1,
                    isFullScreen: pr.isFullScreen !== undefined ? pr.isFullScreen : true,
                    isLayoutFullScreen: pr.isLayoutFullScreen !== undefined ? pr.isLayoutFullScreen : true,
                    focusable: true,
                    touchable: true,
                    brightness: 0.8,
                    isKeepScreenOn: false,
                    isPrivacyMode: false,
                    id: pr.id !== undefined ? pr.id : 1
                  });
                }
                return pr;
              }
            });
          }
          Object.defineProperty(winProto, '__hapsimAvoidProtoPatched', { value: true, enumerable: false });
        }
      } catch (_) {}

      if (typeof win.getWindowStatus !== 'function') {
        win.getWindowStatus = function () { return 1; /* FULL_SCREEN */ };
      }
      var safeGetGlobalRect = function () {
        return { left: 0, top: 0, width: CFG.width, height: CFG.height };
      };
      try { win.getGlobalRect = safeGetGlobalRect; } catch (_) {
        try { Object.defineProperty(win, 'getGlobalRect', { value: safeGetGlobalRect, writable: true, enumerable: true, configurable: true }); } catch (__) {}
      }
      if (typeof win.getWindowDecorHeight !== 'function') {
        try { win.getWindowDecorHeight = function () { return 0; }; } catch (_) {}
      }
      if (typeof win.isWindowShowing !== 'function') {
        try { win.isWindowShowing = function () { return true; }; } catch (_) {}
      }
      var safeSnapshot = function () {
        var imgMod = getOhosPolyfill('multimedia.image');
        var pm = imgMod ? imgMod.createPixelMapSync(new ArrayBuffer(16), { size: { width: 2, height: 2 }, pixelFormat: 3 }) : null;
        var last = arguments && arguments.length > 0 ? arguments[arguments.length - 1] : undefined;
        if (typeof last === 'function') {
          try { last({ code: 0, message: '' }, pm); } catch (_) {}
          return undefined;
        }
        return Promise.resolve(pm);
      };
      try { win.snapshot = safeSnapshot; } catch (_) {
        try { Object.defineProperty(win, 'snapshot', { value: safeSnapshot, writable: true, enumerable: true, configurable: true }); } catch (__) {}
      }
      if (typeof win.snapshotSync !== 'function') {
        try {
          win.snapshotSync = function () {
            var imgMod = getOhosPolyfill('multimedia.image');
            return imgMod ? imgMod.createPixelMapSync(new ArrayBuffer(16), { size: { width: 2, height: 2 }, pixelFormat: 3 }) : null;
          };
        } catch (_) {}
      }

      var safeNoopMethods = [
        'setWindowLayoutFullScreen', 'setWindowSystemBarEnable', 'setWindowSystemBarProperties',
        'setSpecificSystemBarEnabled', 'setWindowPrivacyMode', 'setPreferredOrientation',
        'setWindowBackgroundColor', 'setWindowBrightness', 'setWindowKeepScreenOn',
        'setLayoutFullScreen', 'setSystemBarEnable', 'setSystemBarProperties',
        'setWindowTouchable', 'setWindowFocusable', 'setDefaultDensityEnabled',
        'setDecorVisible', 'setWindowDecorVisible', 'setWindowDecorHeight',
        'setFollowParentWindowLayoutEnabled', 'setImmersiveModeEnabledState',
        'setWindowLimits', 'resize', 'moveWindowTo', 'showWindow'
      ];
      for (var i = 0; i < safeNoopMethods.length; i++) {
        (function (mname) {
          var orig = typeof win[mname] === 'function' ? win[mname].bind(win) : null;
          win[mname] = function () {
            if (orig) {
              try {
                var r = orig.apply(win, arguments);
                return r;
              } catch (_) {}
            }
            return asyncResult(arguments, undefined);
          };
        })(safeNoopMethods[i]);
      }

      var origOn = typeof win.on === 'function' ? win.on.bind(win) : null;
      var origOff = typeof win.off === 'function' ? win.off.bind(win) : null;
      var winListeners = Object.create(null);
      var unsupportedWinEvents = {
        windowSizeChange: 1,
        windowStageEvent: 1,
        windowStatusChange: 1,
        windowRectChange: 1,
        keyboardHeightChange: 1,
        touchOutside: 1,
        screenshot: 1,
        dialogTargetTouch: 1,
        windowVisibilityChange: 1,
        noInteractionDetected: 1,
        windowTitleButtonRectChange: 1,
        rotationChange: 1
      };
      win.on = function (ev, cb) {
        var k = String(ev || '');
        if (!winListeners[k]) winListeners[k] = [];
        var wrappedCb = cb;
        if (k === 'avoidAreaChange' && typeof cb === 'function') {
          wrappedCb = function (data) {
            if (data && typeof data === 'object') {
              var t = data.type;
              var norm = normalizeAvoidArea(t, data.area);
              if (norm !== data.area) {
                try { return cb({ type: t, area: norm }); } catch (_) { return undefined; }
              }
            }
            try { return cb(data); } catch (_) { return undefined; }
          };
          wrappedCb.__origCb = cb;
        }
        if (typeof wrappedCb === 'function') winListeners[k].push(wrappedCb);
        if (unsupportedWinEvents[k]) return undefined;
        if (origOn) {
          try { return origOn(ev, wrappedCb); } catch (_) {}
        }
        return undefined;
      };
      win.off = function (ev, cb) {
        var k = String(ev || '');
        var targetCb = cb;
        if (winListeners[k]) {
          if (typeof cb === 'function') {
            for (var li = 0; li < winListeners[k].length; li++) {
              if (winListeners[k][li] === cb || winListeners[k][li].__origCb === cb) {
                targetCb = winListeners[k][li];
                break;
              }
            }
            winListeners[k] = winListeners[k].filter(function (f) { return f !== cb && f.__origCb !== cb; });
          } else {
            winListeners[k] = [];
          }
        }
        if (unsupportedWinEvents[k]) return undefined;
        if (origOff) {
          try { return origOff(ev, targetCb); } catch (_) {}
        }
        return undefined;
      };
      function safeAssignWinProp(obj, k, v) {
        try { obj[k] = v; if (obj[k] === v) return true; } catch (_) {}
        try {
          Object.defineProperty(obj, k, { value: v, writable: true, enumerable: true, configurable: true });
          if (obj[k] === v) return true;
        } catch (_) {}
        return false;
      }

      var origGetUIContext = typeof win.getUIContext === 'function' ? win.getUIContext.bind(win) : null;
      var wrappedGetUIContext = function () {
        installRealUIContextBridge();
        // Prefer native win.getUIContext() first so we inherit the real Previewer ContainerScope
        // instanceId (typically 0) instead of prematurely caching a guessed id (e.g. 100000).
        if (origGetUIContext) {
          try {
            var uic = origGetUIContext();
            if (uic && typeof uic === 'object') {
              G.__hapsimRealUIContext = uic;
              G.__hapsimRealUIContextGuessed = false;
              return ensureUIContextMethods(uic);
            }
          } catch (_) {}
        }
        var bridged = tryResolveRealUIContext();
        if (bridged) return ensureUIContextMethods(bridged);
        var dpr = (CFG.density || 480) / 160;
        var fbUic = {
          getHostContext: function () {
            installRealUIContextBridge();
            var ru = tryResolveRealUIContext();
            if (ru && typeof ru.getHostContext === 'function') {
              try { var hc = ru.getHostContext(); if (hc) return hc; } catch (_) {}
            }
            if (_lastCapturedAbilityContext) return _lastCapturedAbilityContext;
            return getFallbackAbilityContext();
          },
          getFont: function () {
            installRealUIContextBridge();
            var ru = tryResolveRealUIContext();
            if (ru && typeof ru.getFont === 'function') {
              try { var ft = ru.getFont(); if (ft) return ft; } catch (_) {}
            }
            return {
              registerFont: function () {},
              getSystemFontList: function () { return ['HarmonyOS Sans']; },
              getFontByName: function () { return { path: '', postScriptName: 'HarmonyOS Sans', fullName: 'HarmonyOS Sans', family: 'HarmonyOS Sans', subfamily: 'Regular', weight: 400, width: 5, italic: false, monoSpace: false, symbolic: false }; }
            };
          },
          getRouter: function () {
            installRealUIContextBridge();
            var ru = tryResolveRealUIContext();
            if (ru && typeof ru.getRouter === 'function') {
              try { var r = ru.getRouter(); if (r && typeof r === 'object') return r; } catch (_) {}
            }
            return getFallbackRouter();
          },
          getPromptAction: function () {
            installRealUIContextBridge();
            var ru = tryResolveRealUIContext();
            if (ru && typeof ru.getPromptAction === 'function') {
              try { var p = ru.getPromptAction(); if (p && typeof p === 'object') return p; } catch (_) {}
            }
            return getFallbackPromptAction();
          },
          getUIObserver: function () {
            installRealUIContextBridge();
            installArkUINavObserverBridge();
            var ru = tryResolveRealUIContext();
            if (ru && typeof ru.getUIObserver === 'function') {
              try { var o = ru.getUIObserver(); if (o && typeof o === 'object') return wrapUIObserverInstance(o); } catch (_) {}
            }
            return getFallbackUIObserver();
          },
          getOverlayManager: function () {
            installRealUIContextBridge();
            var ru = tryResolveRealUIContext();
            if (ru && typeof ru.getOverlayManager === 'function') {
              try { var ov = ru.getOverlayManager(); if (ov && typeof ov === 'object') return ov; } catch (_) {}
            }
            return wrapWithFallback('UIContext.OverlayManager', {
              addComponentContent: function () {},
              removeComponentContent: function () {},
              showComponentContent: function () {},
              hideComponentContent: function () {},
              showAllComponentContents: function () {},
              hideAllComponentContents: function () {}
            });
          },
          getComponentUtils: function () {
            installRealUIContextBridge();
            var ru = tryResolveRealUIContext();
            if (ru && typeof ru.getComponentUtils === 'function') {
              try { var cu = ru.getComponentUtils(); if (cu && typeof cu === 'object') return cu; } catch (_) {}
            }
            return {
              getRectangleById: function () {
                return {
                  size: { width: CFG.width, height: CFG.height },
                  localOffset: { x: 0, y: 0 },
                  windowOffset: { x: 0, y: 0 },
                  screenOffset: { x: 0, y: 0 },
                  translate: { x: 0, y: 0, z: 0 },
                  scale: { x: 1, y: 1, z: 1, centerX: 0, centerY: 0 },
                  rotate: { x: 0, y: 0, z: 0, angle: 0, centerX: 0, centerY: 0 },
                  transform: [1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1]
                };
              }
            };
          },
          getUIInspector: function () {
            installRealUIContextBridge();
            var ru = tryResolveRealUIContext();
            if (ru && typeof ru.getUIInspector === 'function') {
              try {
                var ins = ru.getUIInspector();
                if (ins && typeof ins === 'object') return wrapUIInspector(ins);
              } catch (_) {}
            }
            return wrapUIInspector(null);
          },
          getWindowName: function () {
            installRealUIContextBridge();
            var ru = tryResolveRealUIContext();
            if (ru && typeof ru.getWindowName === 'function') {
              try { var wn = ru.getWindowName(); if (wn) return wn; } catch (_) {}
            }
            return 'main';
          },
          getMeasureUtils: function () {
            installRealUIContextBridge();
            var ru = tryResolveRealUIContext();
            if (ru && typeof ru.getMeasureUtils === 'function') {
              try { var mu = ru.getMeasureUtils(); if (mu) return mu; } catch (_) {}
            }
            return {
              measureText: function (opts) { return String((opts && opts.textContent) || '').length * 14; },
              measureTextSize: function (opts) { return { width: String((opts && opts.textContent) || '').length * 14, height: 20 }; }
            };
          },
          animateTo: function (param, event) {
            installRealUIContextBridge();
            var ru = tryResolveRealUIContext();
            if (ru && typeof ru.animateTo === 'function') {
              try { return ru.animateTo.apply(ru, arguments); } catch (_) {}
            }
            if (typeof event === 'function') { try { event(); } catch (_) {} }
            if (param && typeof param.onFinish === 'function') { try { param.onFinish(); } catch (_) {} }
          },
          runScopedTask: function (cb) {
            installRealUIContextBridge();
            var ru = tryResolveRealUIContext();
            if (ru && typeof ru.runScopedTask === 'function') {
              try { return ru.runScopedTask.apply(ru, arguments); } catch (_) {}
            }
            if (typeof cb === 'function') return cb();
          },
          openBindSheet: function () {
            installRealUIContextBridge();
            var ru = tryResolveRealUIContext();
            if (ru && typeof ru.openBindSheet === 'function') {
              try { return ru.openBindSheet.apply(ru, arguments); } catch (_) {}
            }
            return Promise.resolve();
          },
          closeBindSheet: function () {
            var ru = tryResolveRealUIContext();
            if (ru && typeof ru.closeBindSheet === 'function') {
              try { return ru.closeBindSheet.apply(ru, arguments); } catch (_) {}
            }
            return Promise.resolve();
          },
          setKeyboardAvoidMode: function () {},
          getKeyboardAvoidMode: function () { return 0; },
          getWindowWidthBreakpoint: function () { return computeWindowWidthBreakpoint(); },
          getWindowHeightBreakpoint: function () { return computeWindowHeightBreakpoint(); },
          px2vp: function (v) { return Number(v) / dpr; },
          vp2px: function (v) { return Number(v) * dpr; },
          fp2px: function (v) { return Number(v) * dpr; },
          px2fp: function (v) { return Number(v) / dpr; },
          lpx2px: function (v) { return Number(v) * (CFG.width / 720); },
          px2lpx: function (v) { return Number(v) * (720 / CFG.width); }
        };
        Object.setPrototypeOf(fbUic, createSafeProxy('UIContext', 1));
        return fbUic;
      };
      safeAssignWinProp(win, 'getUIContext', wrappedGetUIContext);

      Object.defineProperty(win, '__hapsimWinPatched', { value: true, enumerable: false });
    } catch (_) {}
    return win;
  }

  var _lastKnownWindowStage = null;
  var _lastActiveViewPU = null;
  var _lastCapturedAbilityContext = null;
  var _lastNativeResourceManager = null;
  var _sharedAppEventHub = null;
  var _inGetAppCtxDepth = 0;
  var _inCtxProtoGetDepth = 0;
  var _fallbackPromptAction = null;
  var _fallbackRouter = null;
  var _fallbackUIObserver = null;

  var _inPromptActionCall = false;
  function getFallbackPromptAction() {
    if (!_fallbackPromptAction) {
      var nativePa = null;
      var origPaFns = Object.create(null);
      try {
        if (typeof baseNativeRequireNapi === 'function') {
          nativePa = baseNativeRequireNapi('promptAction', false);
          if (nativePa) {
            var pks = ['showToast', 'openToast', 'closeToast', 'showDialog', 'showActionMenu', 'openCustomDialog', 'closeCustomDialog', 'updateCustomDialog'];
            for (var pi = 0; pi < pks.length; pi++) {
              if (typeof nativePa[pks[pi]] === 'function' && !nativePa[pks[pi]].__hapsimPaWrapped) {
                origPaFns[pks[pi]] = nativePa[pks[pi]].bind(nativePa);
              }
            }
          }
        }
      } catch (_) {}
      var wrapPa = function (mname, fbFn) {
        var wrapped = function () {
          if (_inPromptActionCall) {
            if (origPaFns[mname]) {
              try {
                var rIn = origPaFns[mname].apply(null, arguments);
                if (rIn && typeof rIn.then === 'function') {
                  var aIn = arguments;
                  return rIn.catch(function () { return fbFn.apply(null, aIn); });
                }
                return rIn;
              } catch (_) {}
            }
            return fbFn.apply(null, arguments);
          }
          if (origPaFns[mname]) {
            try {
              var rDirect = origPaFns[mname].apply(null, arguments);
              if (rDirect && typeof rDirect.then === 'function') {
                var aDirect = arguments;
                return rDirect.catch(function () { return fbFn.apply(null, aDirect); });
              }
              return rDirect;
            } catch (_) {}
          }
          _inPromptActionCall = true;
          try {
            installRealUIContextBridge();
            var ru = tryResolveRealUIContext();
            if (ru && typeof ru.getPromptAction === 'function') {
              try {
                var realPa = ru.getPromptAction();
                if (realPa && realPa !== _fallbackPromptAction && typeof realPa[mname] === 'function' && !realPa[mname].__hapsimPaWrapped) {
                  var rr = realPa[mname].apply(realPa, arguments);
                  if (rr && typeof rr.then === 'function') {
                    var argsR = arguments;
                    return rr.catch(function () { return fbFn.apply(null, argsR); });
                  }
                  return rr;
                }
              } catch (_) {}
            }
            return fbFn.apply(null, arguments);
          } finally {
            _inPromptActionCall = false;
          }
        };
        wrapped.__hapsimPaWrapped = true;
        return wrapped;
      };
      _fallbackPromptAction = wrapWithFallback('UIContext.PromptAction', {
        showToast: wrapPa('showToast', function (opts) { logInfo('promptAction.showToast: ' + String((opts && opts.message) || '')); }),
        openToast: wrapPa('openToast', function (opts) { logInfo('promptAction.openToast: ' + String((opts && opts.message) || '')); return Promise.resolve(1); }),
        closeToast: wrapPa('closeToast', function () {}),
        showDialog: wrapPa('showDialog', function () { return asyncResult(arguments, { index: 0 }); }),
        showActionMenu: wrapPa('showActionMenu', function () { return asyncResult(arguments, { index: 0 }); }),
        openCustomDialog: wrapPa('openCustomDialog', function () { return Promise.resolve(1); }),
        closeCustomDialog: wrapPa('closeCustomDialog', function () { return Promise.resolve(); }),
        updateCustomDialog: wrapPa('updateCustomDialog', function () { return Promise.resolve(); })
      });
    }
    return _fallbackPromptAction;
  }

  function getFallbackRouter() {
    if (!_fallbackRouter) {
      var nativeRt = null;
      try {
        if (typeof baseNativeRequireNapi === 'function') {
          nativeRt = baseNativeRequireNapi('router', false);
        }
      } catch (_) {}
      var wrapRt = function (mname, fbFn) {
        return function () {
          installRealUIContextBridge();
          var ru = tryResolveRealUIContext();
          if (ru && typeof ru.getRouter === 'function') {
            try {
              var realRt = ru.getRouter();
              if (realRt && realRt !== _fallbackRouter && typeof realRt[mname] === 'function') {
                var rr = realRt[mname].apply(realRt, arguments);
                if (rr && typeof rr.then === 'function') {
                  var argsR = arguments;
                  return rr.catch(function () { return fbFn.apply(null, argsR); });
                }
                return rr;
              }
            } catch (_) {}
          }
          if (nativeRt && typeof nativeRt[mname] === 'function') {
            try {
              var r = nativeRt[mname].apply(nativeRt, arguments);
              if (r && typeof r.then === 'function') {
                var argsCopy = arguments;
                return r.catch(function () { return fbFn.apply(null, argsCopy); });
              }
              return r;
            } catch (_) {}
          }
          return fbFn.apply(null, arguments);
        };
      };
      _fallbackRouter = wrapWithFallback('UIContext.Router', {
        RouterMode: { Standard: 0, Single: 1 },
        pushUrl: wrapRt('pushUrl', function () { return asyncResult(arguments, undefined); }),
        replaceUrl: wrapRt('replaceUrl', function () { return asyncResult(arguments, undefined); }),
        pushNamedRoute: wrapRt('pushNamedRoute', function () { return asyncResult(arguments, undefined); }),
        replaceNamedRoute: wrapRt('replaceNamedRoute', function () { return asyncResult(arguments, undefined); }),
        back: wrapRt('back', function () {}),
        clear: wrapRt('clear', function () {}),
        getLength: wrapRt('getLength', function () { return '1'; }),
        getState: wrapRt('getState', function () { return { index: 1, name: '', path: '' }; }),
        getParams: wrapRt('getParams', function () { return {}; }),
        showAlertBeforeBackPage: wrapRt('showAlertBeforeBackPage', function () {}),
        hideAlertBeforeBackPage: wrapRt('hideAlertBeforeBackPage', function () {})
      });
    }
    return _fallbackRouter;
  }

  // ============================================================================
  // Shared @ohos.arkui.observer / UIContext.getUIObserver() Event Bus
  // Supports navDestinationSwitch & navDestinationUpdate across module API and UIContext API
  // ============================================================================
  var _uiObsListeners = {
    navDestinationSwitch: [],
    navDestinationUpdate: []
  };
  var _navStackToId = (typeof WeakMap === 'function') ? new WeakMap() : null;
  var _activeNavBindings = [];
  var _lastNavBinding = null;
  var _navHooksInstalled = false;

  function _parseObsArgs(isModuleApi, args) {
    // Module API (@ohos.arkui.observer):
    //   on(type, context, callback)
    //   on(type, context, options, callback)
    //   off(type, context, callback?)
    //   off(type, context, options, callback?)
    // Instance API (uiContext.getUIObserver()):
    //   on(type, callback)
    //   on(type, options, callback)
    //   off(type, callback?)
    //   off(type, options, callback?)
    var type = String(args[0] || '');
    var ctx = null;
    var opts = null;
    var cb = null;
    if (isModuleApi) {
      if (typeof args[1] === 'function') {
        cb = args[1];
      } else if (typeof args[2] === 'function') {
        ctx = args[1];
        cb = args[2];
      } else if (typeof args[3] === 'function') {
        ctx = args[1];
        opts = args[2];
        cb = args[3];
      } else {
        ctx = args[1] || null;
        if (args.length >= 3 && args[2] && typeof args[2] === 'object') opts = args[2];
      }
    } else {
      if (typeof args[1] === 'function') {
        cb = args[1];
      } else if (typeof args[2] === 'function') {
        opts = args[1];
        cb = args[2];
      } else if (args[1] && typeof args[1] === 'object') {
        opts = args[1];
      }
    }
    var navId = (opts && typeof opts === 'object' && typeof opts.navigationId === 'string') ? opts.navigationId : '';
    return { type: type, ctx: ctx, navId: navId, cb: cb };
  }

  function _obsAdd(isModuleApi, args) {
    var p = _parseObsArgs(isModuleApi, args);
    var list = _uiObsListeners[p.type];
    if (!list || typeof p.cb !== 'function') return;
    for (var i = 0; i < list.length; i++) {
      if (list[i].cb === p.cb && list[i].navId === p.navId) return;
    }
    list.push({ cb: p.cb, navId: p.navId, ctx: p.ctx });
  }

  function _obsRemove(isModuleApi, args) {
    var p = _parseObsArgs(isModuleApi, args);
    var list = _uiObsListeners[p.type];
    if (!list) return;
    if (typeof p.cb === 'function') {
      for (var i = list.length - 1; i >= 0; i--) {
        if (list[i].cb === p.cb && (!p.navId || list[i].navId === p.navId)) {
          list.splice(i, 1);
        }
      }
    } else if (p.navId) {
      for (var j = list.length - 1; j >= 0; j--) {
        if (list[j].navId === p.navId) list.splice(j, 1);
      }
    } else {
      list.length = 0;
    }
  }

  function _getNavStackId(stack) {
    if (!stack || typeof stack !== 'object') return '';
    if (_navStackToId) {
      var mapped = _navStackToId.get(stack);
      if (mapped) return mapped;
    }
    return typeof stack.__hapsimNavId === 'string' ? stack.__hapsimNavId : '';
  }

  function _setNavStackId(stack, navId) {
    if (!stack || typeof stack !== 'object' || !navId) return;
    var idStr = String(navId);
    if (_navStackToId) {
      try { _navStackToId.set(stack, idStr); } catch (_) {}
    }
    try { stack.__hapsimNavId = idStr; } catch (_) {}
  }

  function _snapshotNavStack(stack) {
    var names = [];
    try {
      if (typeof stack.getAllPathName === 'function') {
        var arr = stack.getAllPathName();
        if (Array.isArray(arr)) names = arr;
      }
    } catch (_) {}
    var sz = names.length;
    if (sz === 0) {
      try {
        if (typeof stack.size === 'function') sz = Number(stack.size()) || 0;
      } catch (_) {}
    }
    if (sz <= 0) {
      return { size: 0, top: 'navBar' };
    }
    var idx = sz - 1;
    var name = (idx < names.length && names[idx] !== undefined) ? String(names[idx]) : '';
    var param = undefined;
    try {
      if (typeof stack.getParamByIndex === 'function') {
        param = stack.getParamByIndex(idx);
      }
    } catch (_) {}
    return {
      size: sz,
      top: {
        navigationId: _getNavStackId(stack),
        name: name,
        index: idx,
        param: param,
        state: 0,
        navDestinationId: String(idx)
      }
    };
  }

  function _dispatchNavDestinationSwitch(navId, beforeSnap, afterSnap, opCode) {
    var swList = _uiObsListeners.navDestinationSwitch;
    var upList = _uiObsListeners.navDestinationUpdate;
    if ((!swList || swList.length === 0) && (!upList || upList.length === 0)) return;
    var fromInfo = (beforeSnap.top === 'navBar')
      ? 'navBar'
      : Object.assign({}, beforeSnap.top, { navigationId: beforeSnap.top.navigationId || navId, state: 1 });
    var toInfo = (afterSnap.top === 'navBar')
      ? 'navBar'
      : Object.assign({}, afterSnap.top, { navigationId: afterSnap.top.navigationId || navId, state: 0 });
    var effNavId = navId || (toInfo !== 'navBar' ? toInfo.navigationId : '') || (fromInfo !== 'navBar' ? fromInfo.navigationId : '');
    var fire = function () {
      var defaultCtx = null;
      try {
        if (typeof tryResolveRealUIContext === 'function') defaultCtx = tryResolveRealUIContext();
      } catch (_) {}
      if (swList && swList.length > 0) {
        var snapSw = swList.slice();
        for (var i = 0; i < snapSw.length; i++) {
          var ent = snapSw[i];
          if (ent.navId && effNavId && ent.navId !== effNavId) continue;
          if (ent.navId && !effNavId) continue;
          var swPayload = {
            context: ent.ctx || defaultCtx,
            from: fromInfo,
            to: toInfo,
            operation: opCode
          };
          try { ent.cb(swPayload); } catch (eSw) {
            logInfo('UIObserver navDestinationSwitch cb err: ' + String(eSw));
          }
        }
      }
      if (upList && upList.length > 0) {
        var snapUp = upList.slice();
        for (var j = 0; j < snapUp.length; j++) {
          var uent = snapUp[j];
          if (uent.navId && effNavId && uent.navId !== effNavId) continue;
          if (uent.navId && !effNavId) continue;
          if (fromInfo !== 'navBar') {
            try { uent.cb(fromInfo); } catch (_) {}
          }
          if (toInfo !== 'navBar') {
            try { uent.cb(toInfo); } catch (_) {}
          }
        }
      }
    };
    Promise.resolve().then(fire);
  }

  function _patchMethodSafe(obj, key, makeWrapper) {
    if (!obj || typeof obj[key] !== 'function') return;
    if (obj[key].__hapsimNavWrapped) return;
    var orig = obj[key];
    var wrapped = makeWrapper(orig);
    wrapped.__hapsimNavWrapped = true;
    try {
      obj[key] = wrapped;
    } catch (_) {
      try {
        Object.defineProperty(obj, key, { value: wrapped, writable: true, enumerable: true, configurable: true });
      } catch (__) {}
    }
  }

  function installArkUINavObserverBridge() {
    if (_navHooksInstalled) return;
    try {
      var Nav = G.Navigation;
      if (Nav && (typeof Nav === 'function' || typeof Nav === 'object')) {
        _patchMethodSafe(Nav, 'create', function (origCreate) {
          return function (pathStack) {
            var entry = { stack: (pathStack && typeof pathStack === 'object') ? pathStack : null, navId: '' };
            _activeNavBindings.push(entry);
            _lastNavBinding = entry;
            return origCreate.apply(this, arguments);
          };
        });
        _patchMethodSafe(Nav, 'id', function (origId) {
          return function (idVal) {
            var idStr = (idVal !== undefined && idVal !== null) ? String(idVal) : '';
            var cur = _activeNavBindings.length > 0 ? _activeNavBindings[_activeNavBindings.length - 1] : _lastNavBinding;
            if (cur && idStr) {
              cur.navId = idStr;
              if (cur.stack) _setNavStackId(cur.stack, idStr);
            }
            return origId.apply(this, arguments);
          };
        });
        _patchMethodSafe(Nav, 'pop', function (origPop) {
          return function () {
            if (_activeNavBindings.length > 0) _activeNavBindings.pop();
            return origPop.apply(this, arguments);
          };
        });
      }
      var Nps = G.NavPathStack;
      if (Nps && Nps.prototype) {
        var opMap = {
          pushPath: 1,
          pushPathByName: 1,
          pushDestination: 1,
          pushDestinationByName: 1,
          pop: 2,
          popToIndex: 2,
          popToName: 2,
          clear: 2,
          removeByIndexes: 2,
          removeByName: 2,
          removeByNavDestinationId: 2,
          replacePath: 3,
          replacePathByName: 3,
          replaceDestination: 3
        };
        var mNames = Object.keys(opMap);
        for (var mi = 0; mi < mNames.length; mi++) {
          (function (mName, opCode) {
            _patchMethodSafe(Nps.prototype, mName, function (origFn) {
              return function () {
                var depth = this.__hapsimNavOpDepth || 0;
                var beforeSnap = (depth === 0) ? _snapshotNavStack(this) : null;
                this.__hapsimNavOpDepth = depth + 1;
                var res;
                try {
                  res = origFn.apply(this, arguments);
                } finally {
                  this.__hapsimNavOpDepth = depth;
                }
                if (depth === 0 && beforeSnap) {
                  var afterSnap = _snapshotNavStack(this);
                  var changed = (beforeSnap.size !== afterSnap.size) || (opCode === 3) ||
                    ((beforeSnap.top === 'navBar') !== (afterSnap.top === 'navBar')) ||
                    (beforeSnap.top !== 'navBar' && afterSnap.top !== 'navBar' &&
                     (beforeSnap.top.name !== afterSnap.top.name || beforeSnap.top.index !== afterSnap.top.index));
                  if (changed) {
                    _dispatchNavDestinationSwitch(_getNavStackId(this), beforeSnap, afterSnap, opCode);
                  }
                }
                return res;
              };
            });
          })(mNames[mi], opMap[mNames[mi]]);
        }
        _navHooksInstalled = true;
      }
    } catch (eNav) {
      logInfo('installArkUINavObserverBridge err: ' + String(eNav));
    }
  }

  function wrapUIObserverInstance(obs) {
    if (!obs || typeof obs !== 'object' || obs.__hapsimObsBusWrapped) return obs;
    var origOn = typeof obs.on === 'function' ? obs.on.bind(obs) : null;
    var origOff = typeof obs.off === 'function' ? obs.off.bind(obs) : null;
    var wrappedOn = function () {
      installArkUINavObserverBridge();
      _obsAdd(false, arguments);
      if (origOn) {
        try { return origOn.apply(obs, arguments); } catch (_) {}
      }
    };
    var wrappedOff = function () {
      _obsRemove(false, arguments);
      if (origOff) {
        try { return origOff.apply(obs, arguments); } catch (_) {}
      }
    };
    try {
      obs.on = wrappedOn;
      obs.off = wrappedOff;
      obs.__hapsimObsBusWrapped = true;
    } catch (_) {
      return wrapWithFallback('UIContext.UIObserver', {
        on: wrappedOn,
        off: wrappedOff
      });
    }
    return obs;
  }

  function getFallbackUIObserver() {
    if (!_fallbackUIObserver) {
      _fallbackUIObserver = wrapWithFallback('UIContext.UIObserver', {
        on: function () { installArkUINavObserverBridge(); _obsAdd(false, arguments); },
        off: function () { _obsRemove(false, arguments); }
      });
    }
    return _fallbackUIObserver;
  }

  function ensureUIContextMethods(uic) {
    if (!uic || typeof uic !== 'object') return uic;
    try {
      if (typeof uic.getPromptAction === 'function') {
        if (!uic.__hapsimPaWrapped) {
          var origPa = uic.getPromptAction.bind(uic);
          try {
            uic.getPromptAction = function () {
              try {
                var pa = origPa();
                if (pa && typeof pa === 'object') {
                  var fbPa = getFallbackPromptAction();
                  var paMissing = ['openCustomDialog', 'closeCustomDialog', 'updateCustomDialog', 'openToast', 'closeToast'];
                  for (var pmi = 0; pmi < paMissing.length; pmi++) {
                    var pmk = paMissing[pmi];
                    if (typeof pa[pmk] !== 'function' && typeof fbPa[pmk] === 'function') {
                      try { pa[pmk] = fbPa[pmk]; } catch (_) {}
                    }
                  }
                  return pa;
                }
              } catch (_) {}
              return getFallbackPromptAction();
            };
            uic.__hapsimPaWrapped = true;
          } catch (_) {}
        }
      } else {
        try { uic.getPromptAction = function () { return getFallbackPromptAction(); }; } catch (_) {}
      }
      if (typeof uic.getRouter === 'function') {
        if (!uic.__hapsimRtWrapped) {
          var origRt = uic.getRouter.bind(uic);
          try {
            uic.getRouter = function () {
              try {
                var rt = origRt();
                if (rt && typeof rt === 'object') return rt;
              } catch (_) {}
              return getFallbackRouter();
            };
            uic.__hapsimRtWrapped = true;
          } catch (_) {}
        }
      } else {
        try { uic.getRouter = function () { return getFallbackRouter(); }; } catch (_) {}
      }
      if (typeof uic.getUIObserver === 'function') {
        if (!uic.__hapsimObsWrapped) {
          var origObs = uic.getUIObserver.bind(uic);
          try {
            uic.getUIObserver = function () {
              installArkUINavObserverBridge();
              try {
                var obs = origObs();
                if (obs && typeof obs === 'object') return wrapUIObserverInstance(obs);
              } catch (_) {}
              return getFallbackUIObserver();
            };
            uic.__hapsimObsWrapped = true;
          } catch (_) {}
        }
      } else {
        try { uic.getUIObserver = function () { return getFallbackUIObserver(); }; } catch (_) {}
      }
      if (typeof uic.getWindowName !== 'function') {
        try { uic.getWindowName = function () { return 'main'; }; } catch (_) {}
      }
      var dpr = (CFG.density || 480) / 160;
      var unitFns = {
        px2vp: function (v) { return Number(v) / dpr; },
        vp2px: function (v) { return Number(v) * dpr; },
        fp2px: function (v) { return Number(v) * dpr; },
        px2fp: function (v) { return Number(v) / dpr; },
        lpx2px: function (v) { return Number(v) * (CFG.width / 720); },
        px2lpx: function (v) { return Number(v) * (720 / CFG.width); }
      };
      var uks = Object.keys(unitFns);
      var uicProto = null;
      try { uicProto = Object.getPrototypeOf(uic); } catch (_) {}
      for (var ui = 0; ui < uks.length; ui++) {
        var uk = uks[ui];
        if (typeof uic[uk] !== 'function') {
          try { uic[uk] = unitFns[uk]; } catch (_) {
            try { Object.defineProperty(uic, uk, { value: unitFns[uk], writable: true, enumerable: true, configurable: true }); } catch (__) {}
          }
          if (uicProto && uicProto !== Object.prototype && typeof uicProto[uk] !== 'function') {
            try { Object.defineProperty(uicProto, uk, { value: unitFns[uk], writable: true, enumerable: true, configurable: true }); } catch (__) {}
          }
        }
      }
      // Force-patch getWindowWidthBreakpoint / getWindowHeightBreakpoint on both instance
      // and prototype: OpenHarmony Previewer's native UIContext returns 0 (WIDTH_XS) even
      // for a 1080x2340@480dpi (360vp) phone viewport, breaking API 13+ responsive layouts
      // (e.g. multi-tab apps Tabs barPosition falling back to top BarPosition.Start).
      var bpFns = {
        getWindowWidthBreakpoint: function () { return computeWindowWidthBreakpoint(); },
        getWindowHeightBreakpoint: function () { return computeWindowHeightBreakpoint(); }
      };
      var bpKeys = ['getWindowWidthBreakpoint', 'getWindowHeightBreakpoint'];
      for (var bi = 0; bi < bpKeys.length; bi++) {
        var bpk = bpKeys[bi];
        if (!uic[bpk] || !uic[bpk].__hapsimBpWrapped) {
          bpFns[bpk].__hapsimBpWrapped = true;
          try { uic[bpk] = bpFns[bpk]; } catch (_) {
            try { Object.defineProperty(uic, bpk, { value: bpFns[bpk], writable: true, enumerable: true, configurable: true }); } catch (__) {}
          }
        }
        if (uicProto && uicProto !== Object.prototype && (!uicProto[bpk] || !uicProto[bpk].__hapsimBpWrapped)) {
          bpFns[bpk].__hapsimBpWrapped = true;
          try { Object.defineProperty(uicProto, bpk, { value: bpFns[bpk], writable: true, enumerable: true, configurable: true }); } catch (__) {}
        }
      }
      if (typeof uic.getComponentUtils !== 'function') {
        var fbCuFn = function () { return getOhosPolyfill('arkui.componentUtils'); };
        try { uic.getComponentUtils = fbCuFn; } catch (_) {}
        if (uicProto && uicProto !== Object.prototype && typeof uicProto.getComponentUtils !== 'function') {
          try { Object.defineProperty(uicProto, 'getComponentUtils', { value: fbCuFn, writable: true, enumerable: true, configurable: true }); } catch (__) {}
        }
      }
      if (!uic.__hapsimInspectorWrapped) {
        var origGetUIInspector = typeof uic.getUIInspector === 'function' ? uic.getUIInspector.bind(uic) : null;
        var wrappedInspectorFn = function () {
          var nativeIns = null;
          if (origGetUIInspector) {
            try { nativeIns = origGetUIInspector(); } catch (_) {}
          }
          return wrapUIInspector(nativeIns);
        };
        try { uic.getUIInspector = wrappedInspectorFn; } catch (_) {
          try { Object.defineProperty(uic, 'getUIInspector', { value: wrappedInspectorFn, writable: true, enumerable: true, configurable: true }); } catch (__) {}
        }
        try { uic.__hapsimInspectorWrapped = true; } catch (_) {}
        if (uicProto && uicProto !== Object.prototype && !uicProto.__hapsimInspectorProtoPatched) {
          var origProtoInsp = typeof uicProto.getUIInspector === 'function' ? uicProto.getUIInspector : null;
          var protoInspFn = function () {
            var nativeIns = null;
            if (origProtoInsp) {
              try { nativeIns = origProtoInsp.apply(this, arguments); } catch (_) {}
            }
            return wrapUIInspector(nativeIns);
          };
          try {
            Object.defineProperty(uicProto, 'getUIInspector', { value: protoInspFn, writable: true, enumerable: true, configurable: true });
            Object.defineProperty(uicProto, '__hapsimInspectorProtoPatched', { value: true, enumerable: false, configurable: true });
          } catch (__) {}
        }
      }
    } catch (_) {}
    return uic;
  }

  function wrapUIInspector(nativeIns) {
    if (nativeIns && nativeIns.__hapsimWrappedInspector) return nativeIns;
    var fallbackMod = getOhosPolyfill('arkui.inspector');
    if (!nativeIns || typeof nativeIns !== 'object' || typeof nativeIns.createComponentObserver !== 'function') {
      return fallbackMod;
    }
    var wrapped = wrapWithFallback('UIInspector', {
      __hapsimWrappedInspector: true,
      createComponentObserver: function (id) {
        var nativeObs = null;
        try { nativeObs = nativeIns.createComponentObserver(id); } catch (_) {}
        var obsListeners = Object.create(null);
        var wrappedCbs = Object.create(null);
        return {
          on: function (type, cb) {
            var k = String(type || '');
            if (!obsListeners[k]) obsListeners[k] = [];
            if (!wrappedCbs[k]) wrappedCbs[k] = [];
            if (typeof cb !== 'function') return;
            obsListeners[k].push(cb);
            var fired = false;
            var fireOnce = function () {
              if (fired) return;
              if (!obsListeners[k] || obsListeners[k].indexOf(cb) === -1) return;
              fired = true;
              try { cb.apply(this, arguments); } catch (_) {}
            };
            wrappedCbs[k].push({ raw: cb, wrapped: fireOnce });
            if (nativeObs && typeof nativeObs.on === 'function') {
              try { nativeObs.on(type, fireOnce); } catch (_) {}
            }
            if (k === 'layout' || k === 'draw' || k === 'drawChildren') {
              setTimeout(function () {
                fireOnce();
              }, 80);
            }
          },
          off: function (type, cb) {
            var k = String(type || '');
            if (nativeObs && typeof nativeObs.off === 'function') {
              try {
                if (typeof cb === 'function' && wrappedCbs[k]) {
                  for (var wi = 0; wi < wrappedCbs[k].length; wi++) {
                    if (wrappedCbs[k][wi].raw === cb) {
                      nativeObs.off(type, wrappedCbs[k][wi].wrapped);
                    }
                  }
                } else {
                  nativeObs.off(type);
                }
              } catch (_) {}
            }
            if (!obsListeners[k]) return;
            if (typeof cb === 'function') {
              obsListeners[k] = obsListeners[k].filter(function (f) { return f !== cb; });
              if (wrappedCbs[k]) {
                wrappedCbs[k] = wrappedCbs[k].filter(function (x) { return x.raw !== cb; });
              }
            } else {
              delete obsListeners[k];
              delete wrappedCbs[k];
            }
          }
        };
      },
      getFilteredInspectorTree: function () {
        if (typeof nativeIns.getFilteredInspectorTree === 'function') {
          try { var r = nativeIns.getFilteredInspectorTree.apply(nativeIns, arguments); if (typeof r === 'string') return r; } catch (_) {}
        }
        return '{}';
      },
      getFilteredInspectorTreeById: function () {
        if (typeof nativeIns.getFilteredInspectorTreeById === 'function') {
          try { var r = nativeIns.getFilteredInspectorTreeById.apply(nativeIns, arguments); if (typeof r === 'string') return r; } catch (_) {}
        }
        return '{}';
      }
    });
    return wrapped;
  }

  function patchOneViewProtoForUIContext(ViewCtor, label) {
    try {
      if (typeof ViewCtor !== 'function' || !ViewCtor.prototype) return;
      var vp = ViewCtor.prototype;
      if (Object.prototype.hasOwnProperty.call(vp, '__hapsimUicBridgePatched')) return;
      vp.__hapsimUicBridgePatched = true;
      var origViewGetUic = typeof vp.getUIContext === 'function' ? vp.getUIContext : null;
      if (origViewGetUic) {
        vp.getUIContext = function () {
          var u = origViewGetUic.apply(this, arguments);
          if (u && typeof u === 'object') {
            G.__hapsimRealUIContext = u;
            G.__hapsimRealUIContextGuessed = false;
            return ensureUIContextMethods(u);
          }
          return u;
        };
      }
      if (typeof vp.finalizeConstruction === 'function') {
        var origFin = vp.finalizeConstruction;
        vp.finalizeConstruction = function () {
          _lastActiveViewPU = this;
          installXComponentVideoBridge();
          var r = origFin.apply(this, arguments);
          if (!G.__hapsimRealUIContext && origViewGetUic) {
            try {
              var u = origViewGetUic.call(this);
              if (u && typeof u === 'object') G.__hapsimRealUIContext = u;
            } catch (_) {}
          }
          return r;
        };
      }
      if (typeof vp.rerender === 'function') {
        var origRerender = vp.rerender;
        vp.rerender = function () {
          _lastActiveViewPU = this;
          installXComponentVideoBridge();
          if (!G.__hapsimRealUIContext && origViewGetUic) {
            try {
              var u = origViewGetUic.call(this);
              if (u && typeof u === 'object') G.__hapsimRealUIContext = u;
            } catch (_) {}
          }
          return origRerender.apply(this, arguments);
        };
      }
      if (typeof vp.observeComponentCreation2 === 'function') {
        var origObs2 = vp.observeComponentCreation2;
        vp.observeComponentCreation2 = function () {
          if (!_lastActiveViewPU) _lastActiveViewPU = this;
          if (!G.__hapsimRealUIContext && origViewGetUic) {
            try {
              var u = origViewGetUic.call(this);
              if (u && typeof u === 'object') G.__hapsimRealUIContext = u;
            } catch (_) {}
          }
          return origObs2.apply(this, arguments);
        };
      }
      logInfo('Installed ' + label + '.prototype real UIContext bridge');
    } catch (_) {}
  }

  function getLexicalViewCtor(name) {
    try {
      if (name === 'ViewPU') {
        if (typeof ViewPU === 'function') return ViewPU;
        if (typeof G.ViewPU === 'function') return G.ViewPU;
      } else if (name === 'ViewV2') {
        if (typeof ViewV2 === 'function') return ViewV2;
        if (typeof G.ViewV2 === 'function') return G.ViewV2;
      } else if (name === 'PUV2ViewBase') {
        if (typeof PUV2ViewBase === 'function') return PUV2ViewBase;
        if (typeof G.PUV2ViewBase === 'function') return G.PUV2ViewBase;
      }
    } catch (_) {}
    return null;
  }

  function installRealUIContextBridge() {
    patchOneViewProtoForUIContext(getLexicalViewCtor('PUV2ViewBase'), 'PUV2ViewBase');
    patchOneViewProtoForUIContext(getLexicalViewCtor('ViewPU'), 'ViewPU');
    patchOneViewProtoForUIContext(getLexicalViewCtor('ViewV2'), 'ViewV2');
    try {
      if (typeof G.__getUIContext__ === 'function') {
        var u0 = G.__getUIContext__(0);
        if (u0 && typeof u0 === 'object') ensureUIContextMethods(u0);
      }
    } catch (_) {}
    installGlobalGetContextFallback();
  }

  var _hapsimLoadContentDone = false;
  function isLiveUIContextCandidate(u) {
    if (!u || typeof u !== 'object') return false;
    try {
      if (typeof u.getHostContext === 'function') {
        var hc = u.getHostContext();
        if (hc && typeof hc === 'object') return true;
      }
    } catch (_) {}
    try {
      if (typeof u.getRouter === 'function') {
        var rt = u.getRouter();
        if (rt && typeof rt.getLength === 'function') {
          var len = rt.getLength();
          if (len !== undefined && len !== null && String(len) !== '' && Number(len) > 0) return true;
        }
      }
    } catch (_) {}
    return false;
  }

  function tryResolveRealUIContext() {
    if (G.__hapsimRealUIContext && typeof G.__hapsimRealUIContext === 'object' && !G.__hapsimRealUIContextGuessed) {
      return G.__hapsimRealUIContext;
    }
    // 1. Active ViewPU/ViewV2 instance (guaranteed bound to live ArkUI rendering pipeline!)
    if (_lastActiveViewPU && typeof _lastActiveViewPU.getUIContext === 'function') {
      try {
        var u = _lastActiveViewPU.getUIContext();
        if (u && typeof u === 'object') {
          G.__hapsimRealUIContext = u;
          G.__hapsimRealUIContextGuessed = false;
          logInfo('Captured real UIContext via active ViewPU');
          return u;
        }
      } catch (_) {}
    }
    // 2. Direct native ArkUI hook: probe real active container instanceId.
    //    NOTE: Previewer single-window runtime uses instanceId=0 (whereas real OHOS Stage uses 100000).
    //    G.__getUIContext__(id) blindly returns `new UIContext(id)` even for nonexistent ids, so we
    //    MUST prefer live verified containers (and id=0 before 100000) rather than locking a dead 100000!
    if (typeof G.__getUIContext__ === 'function') {
      var candIds = [];
      try {
        if (_lastActiveViewPU && _lastActiveViewPU.nativeViewPartialUpdate &&
            typeof _lastActiveViewPU.nativeViewPartialUpdate.getMainInstanceId === 'function') {
          var mid = _lastActiveViewPU.nativeViewPartialUpdate.getMainInstanceId();
          if (typeof mid === 'number' && mid >= 0) candIds.push(mid);
        }
      } catch (_) {}
      if (candIds.indexOf(0) < 0) candIds.push(0);
      if (candIds.indexOf(100000) < 0) candIds.push(100000);
      if (candIds.indexOf(100001) < 0) candIds.push(100001);
      if (candIds.indexOf(1) < 0) candIds.push(1);
      var firstCand = null;
      var firstCandId = -1;
      for (var ci = 0; ci < candIds.length; ci++) {
        try {
          var directUic = G.__getUIContext__(candIds[ci]);
          if (directUic && typeof directUic === 'object') {
            if (!firstCand) {
              firstCand = directUic;
              firstCandId = candIds[ci];
            }
            if (isLiveUIContextCandidate(directUic)) {
              G.__hapsimRealUIContext = directUic;
              G.__hapsimRealUIContextGuessed = false;
              logInfo('Captured live UIContext via __getUIContext__(' + candIds[ci] + ')');
              return directUic;
            }
          }
        } catch (_) {}
      }
      if (firstCand) {
        G.__hapsimRealUIContext = firstCand;
        G.__hapsimRealUIContextGuessed = true;
        if (_hapsimLoadContentDone) {
          logInfo('Captured fallback UIContext via __getUIContext__(' + firstCandId + ')');
        }
        return firstCand;
      }
    }
    if (G.__hapsimRealUIContext && typeof G.__hapsimRealUIContext === 'object') {
      return G.__hapsimRealUIContext;
    }
    return null;
  }

  function createFallbackWindowStage() {
    return {
      getMainWindow: function (cb) {
        var w = ensureValidWindow(null);
        if (typeof cb === 'function') {
          try { cb(undefined, w); } catch (_) {}
          return undefined;
        }
        return Promise.resolve(w);
      },
      getMainWindowSync: function () {
        return ensureValidWindow(null);
      },
      loadContent: function () { return asyncResult(arguments, undefined); },
      loadContentByName: function () { return asyncResult(arguments, undefined); },
      createSubWindow: function () { return asyncResult(arguments, ensureValidWindow(null)); },
      getSubWindow: function () { return asyncResult(arguments, []); },
      setDefaultDensityEnabled: function () {},
      on: function () {},
      off: function () {}
    };
  }

  function patchWindowStageObject(ws) {
    if (!ws || typeof ws !== 'object') return ws;
    _lastKnownWindowStage = ws;
    if (ws.__hapsimWsPatched) return ws;
    try {
      var origSync = typeof ws.getMainWindowSync === 'function' ? ws.getMainWindowSync.bind(ws) : null;
      var origAsync = typeof ws.getMainWindow === 'function' ? ws.getMainWindow.bind(ws) : null;
      if (origSync) {
        try {
          ws.getMainWindowSync = function () {
            return patchWindowInstance(origSync.apply(ws, arguments));
          };
        } catch (_) {}
      }
      if (origAsync) {
        try {
          ws.getMainWindow = function (cb) {
            if (typeof cb === 'function') {
              return origAsync(function (err, w) { cb(err, patchWindowInstance(w)); });
            }
            return Promise.resolve(origAsync()).then(function (w) { return patchWindowInstance(w); });
          };
        } catch (_) {}
      }
      if (typeof ws.setDefaultDensityEnabled !== 'function') {
        try { ws.setDefaultDensityEnabled = function () {}; } catch (_) {}
      }
      var origWsOn = typeof ws.on === 'function' ? ws.on.bind(ws) : null;
      var origWsOff = typeof ws.off === 'function' ? ws.off.bind(ws) : null;
      try {
        ws.on = function () {
          if (origWsOn) {
            try { return origWsOn.apply(ws, arguments); } catch (_) {}
          }
          return undefined;
        };
        ws.off = function () {
          if (origWsOff) {
            try { return origWsOff.apply(ws, arguments); } catch (_) {}
          }
          return undefined;
        };
      } catch (_) {}
      try { ws.__hapsimWsPatched = true; } catch (_) {}
    } catch (_) {}
    return ws;
  }

  var _lastKnownWindow = null;
  function ensureValidWindow(win) {
    if (win && typeof win === 'object') {
      var patched = patchWindowInstance(win);
      _lastKnownWindow = patched;
      return patched;
    }
    if (_lastKnownWindow) return _lastKnownWindow;
    var virtualWin = patchWindowInstance({});
    _lastKnownWindow = virtualWin;
    return virtualWin;
  }

  function patchWindowModule(nativeMod) {
    if (!nativeMod || (typeof nativeMod !== 'object' && typeof nativeMod !== 'function')) return nativeMod;
    if (nativeMod.__hapsimWinModPatched) return nativeMod;
    // Clone into a plain mutable object so read-only C++ NAPI `window` exports are NEVER silently dropped!
    var out = Object.create(null);
    try {
      var allKeys = Object.getOwnPropertyNames(nativeMod);
      for (var i = 0; i < allKeys.length; i++) {
        var k = allKeys[i];
        try {
          var v = nativeMod[k];
          out[k] = typeof v === 'function' ? v.bind(nativeMod) : v;
        } catch (_) {}
      }
    } catch (_) {}

    var wrapWindowAsyncMethod = function (mname) {
      var origFn = typeof nativeMod[mname] === 'function' ? nativeMod[mname].bind(nativeMod) : null;
      out[mname] = function () {
        var lastArg = arguments.length > 0 ? arguments[arguments.length - 1] : null;
        if (typeof lastArg === 'function') {
          if (origFn) {
            var argsCopy = Array.prototype.slice.call(arguments, 0, -1);
            argsCopy.push(function (err, w) {
              var valid = ensureValidWindow(w);
              var safeErr = (w && err !== undefined && err !== null) ? err : { code: 0 };
              try { lastArg(safeErr, valid); } catch (_) {}
            });
            try { return origFn.apply(nativeMod, argsCopy); } catch (_) {}
          }
          try { lastArg({ code: 0 }, ensureValidWindow(null)); } catch (_) {}
          return undefined;
        }
        if (origFn) {
          try {
            return Promise.resolve(origFn.apply(nativeMod, arguments)).then(
              function (w) { return ensureValidWindow(w); },
              function () { return ensureValidWindow(null); }
            );
          } catch (_) {}
        }
        return Promise.resolve(ensureValidWindow(null));
      };
    };
    wrapWindowAsyncMethod('getLastWindow');
    wrapWindowAsyncMethod('getTopWindow');
    wrapWindowAsyncMethod('createWindow');
    var origFind = typeof nativeMod.findWindow === 'function' ? nativeMod.findWindow.bind(nativeMod) : null;
    out.findWindow = function () {
      if (origFind) {
        try {
          var w = origFind.apply(nativeMod, arguments);
          if (w && typeof w === 'object') return ensureValidWindow(w);
        } catch (_) {}
      }
      return ensureValidWindow(null);
    };
    out.find = function () {
      return asyncResult(arguments, out.findWindow.apply(out, arguments));
    };
    if (!out.shiftAppWindowFocus) {
      out.shiftAppWindowFocus = function () { return asyncResult(arguments, undefined); };
    }
    if (!out.WindowStageEventType) {
      out.WindowStageEventType = { SHOWN: 1, ACTIVE: 2, INACTIVE: 3, HIDDEN: 4, RESUMED: 5, PAUSED: 6 };
    }
    if (!out.WindowEventType) {
      out.WindowEventType = { WINDOW_SHOWN: 1, WINDOW_ACTIVE: 2, WINDOW_INACTIVE: 3, WINDOW_HIDDEN: 4, WINDOW_DESTROYED: 7 };
    }
    if (!out.WindowStatusType) {
      out.WindowStatusType = { UNDEFINED: 0, FULL_SCREEN: 1, MAXIMIZE: 2, MINIMIZE: 3, FLOATING: 4, SPLIT_SCREEN: 5 };
    }
    if (!out.AvoidAreaType) {
      out.AvoidAreaType = { TYPE_SYSTEM: 0, TYPE_CUTOUT: 1, TYPE_SYSTEM_GESTURE: 2, TYPE_KEYBOARD: 3, TYPE_NAVIGATION_INDICATOR: 4 };
    }
    if (!out.Orientation) {
      out.Orientation = { UNSPECIFIED: 0, PORTRAIT: 1, LANDSCAPE: 2, PORTRAIT_INVERTED: 3, LANDSCAPE_INVERTED: 4, AUTO_ROTATION: 5 };
    }
    out.__hapsimWinModPatched = true;
    return out;
  }

  function patchWindowStageModule(nativeMod) {
    if (!nativeMod) return nativeMod;
    try {
      var proto = nativeMod.prototype || (nativeMod.default && nativeMod.default.prototype);
      if (proto && !proto.__hapsimPatchedProto) {
        proto.__hapsimPatchedProto = true;
        var origSync = proto.getMainWindowSync;
        if (typeof origSync === 'function') {
          proto.getMainWindowSync = function () {
            if (this && typeof this === 'object') _lastKnownWindowStage = this;
            return ensureValidWindow(origSync.apply(this, arguments));
          };
        }
        var origAsync = proto.getMainWindow;
        if (typeof origAsync === 'function') {
          proto.getMainWindow = function (cb) {
            if (this && typeof this === 'object') _lastKnownWindowStage = this;
            if (typeof cb === 'function') {
              return origAsync.call(this, function (err, w) { cb(err, ensureValidWindow(w)); });
            }
            return Promise.resolve(origAsync.apply(this, arguments)).then(ensureValidWindow);
          };
        }
        var origLoadContent = proto.loadContent;
        if (typeof origLoadContent === 'function') {
          proto.loadContent = function () {
            if (this && typeof this === 'object') _lastKnownWindowStage = this;
            installRealUIContextBridge();
            installXComponentVideoBridge();
            if (typeof setTimeout === 'function') {
              setTimeout(function () { _hapsimLoadContentDone = true; installRealUIContextBridge(); tryResolveRealUIContext(); }, 100);
              setTimeout(function () { _hapsimLoadContentDone = true; installRealUIContextBridge(); tryResolveRealUIContext(); }, 500);
            }
            var args = Array.prototype.slice.call(arguments);
            if (args.length > 0 && typeof args[args.length - 1] === 'function') {
              var userCb = args[args.length - 1];
              args[args.length - 1] = function () {
                _hapsimLoadContentDone = true;
                installRealUIContextBridge();
                installXComponentVideoBridge();
                tryResolveRealUIContext();
                return userCb.apply(this, arguments);
              };
            }
            var res = origLoadContent.apply(this, args);
            if (res && typeof res.then === 'function') {
              return res.then(function (v) {
                _hapsimLoadContentDone = true;
                installRealUIContextBridge();
                installXComponentVideoBridge();
                tryResolveRealUIContext();
                return v;
              });
            }
            return res;
          };
        }
        var origLoadContentByName = proto.loadContentByName;
        if (typeof origLoadContentByName === 'function') {
          proto.loadContentByName = function () {
            if (this && typeof this === 'object') _lastKnownWindowStage = this;
            installRealUIContextBridge();
            installXComponentVideoBridge();
            var args = Array.prototype.slice.call(arguments);
            if (args.length > 0 && typeof args[args.length - 1] === 'function') {
              var userCb = args[args.length - 1];
              args[args.length - 1] = function () {
                installRealUIContextBridge();
                installXComponentVideoBridge();
                return userCb.apply(this, arguments);
              };
            }
            var res = origLoadContentByName.apply(this, args);
            if (res && typeof res.then === 'function') {
              return res.then(function (v) {
                installRealUIContextBridge();
                installXComponentVideoBridge();
                return v;
              });
            }
            return res;
          };
        }
        if (typeof proto.setDefaultDensityEnabled !== 'function') {
          proto.setDefaultDensityEnabled = function () {};
        }
        var origProtoOn = proto.on;
        var unsupportedWsEvents = { windowStageLifecycleEvent: 1, windowStageClose: 1 };
        if (typeof origProtoOn === 'function') {
          proto.on = function (ev) {
            if (this && typeof this === 'object') _lastKnownWindowStage = this;
            if (unsupportedWsEvents[String(ev || '')]) return undefined;
            try { return origProtoOn.apply(this, arguments); } catch (_) { return undefined; }
          };
        } else {
          proto.on = function () { return undefined; };
        }
        var origProtoOff = proto.off;
        if (typeof origProtoOff === 'function') {
          proto.off = function () {
            try { return origProtoOff.apply(this, arguments); } catch (_) { return undefined; }
          };
        } else {
          proto.off = function () { return undefined; };
        }
        logInfo('Patched WindowStage.prototype (getMainWindowSync/getMainWindow/setDefaultDensityEnabled/on/off)');
      }
    } catch (e) {
      logInfo('WindowStage patch warn: ' + String(e));
    }
    return nativeMod;
  }

  function makeFallbackModuleContext(baseCtx, targetModuleName) {
    var modName = String(targetModuleName || (CFG.bundle && CFG.bundle.moduleName) || 'entry');
    var src = (baseCtx && typeof baseCtx === 'object') ? baseCtx : (_lastCapturedAbilityContext || getFallbackAbilityContext());
    var ctxObj = Object.create(src);
    try {
      Object.defineProperty(ctxObj, '__hapsimFallbackModuleCtx', { value: true, enumerable: false, configurable: true });
    } catch (_) {}
    // IMPORTANT: Read src.resourceManager in an isolated try/catch!
    // Commercial apps (e.g. app MainAbilityStage hooks) hook Context.prototype.resourceManager
    // to delegate to `hspContext.resourceManager` BEFORE calling createModuleContext().
    // Reading src.resourceManager during that call throws because hspContext is still undefined;
    // if that exception aborted defineProperty(ctxObj, 'resourceManager', ...), then returning ctxObj
    // without an own data property caused infinite prototype getter recursion -> 8MB stack SIGSEGV!
    var rawRm = _lastNativeResourceManager || null;
    if (!rawRm) {
      try {
        var ownRmDesc = Object.getOwnPropertyDescriptor(src, 'resourceManager');
        var candRm = ownRmDesc && ownRmDesc.value ? ownRmDesc.value : src.resourceManager;
        if (candRm && typeof candRm === 'object') rawRm = candRm;
      } catch (_) {}
    }
    var baseRm = rawRm ? enhanceResourceManager(rawRm) : createFallbackResourceManager();
    try {
      Object.defineProperty(ctxObj, 'resourceManager', { value: baseRm, writable: true, enumerable: true, configurable: true });
    } catch (_) {
      try { ctxObj.resourceManager = baseRm; } catch (__) {}
    }
    var origHapInfo = null;
    try { origHapInfo = src.currentHapModuleInfo; } catch (_) {}
    try {
      Object.defineProperty(ctxObj, 'currentHapModuleInfo', {
        value: Object.assign({}, origHapInfo || {}, {
          name: modName,
          description: '',
          mainElementName: (CFG.bundle && CFG.bundle.mainElement) || 'EntryAbility'
        }),
        writable: true, enumerable: true, configurable: true
      });
    } catch (_) {}
    try {
      Object.defineProperty(ctxObj, 'getApplicationContext', {
        value: function () {
          if (_inGetAppCtxDepth > 2) return _lastCapturedAbilityContext || ctxObj;
          _inGetAppCtxDepth++;
          try {
            if (src && src !== ctxObj && typeof src.getApplicationContext === 'function') {
              try {
                var ac = src.getApplicationContext();
                if (ac && typeof ac === 'object') return ac;
              } catch (_) {}
            }
            return _lastCapturedAbilityContext || ctxObj;
          } finally {
            _inGetAppCtxDepth--;
          }
        },
        writable: true, enumerable: true, configurable: true
      });
    } catch (_) {}
    return ctxObj;
  }

  function patchApplicationModule(nativeMod) {
    var preloadEnum = {
      UNSPECIFIED: 0,
      TYPE_CREATE_PROCESS: 1,
      TYPE_CREATE_ABILITY_STAGE: 2,
      TYPE_CREATE_WINDOW_STAGE: 3
    };
    function getPreloadType() { return 0; }
    if (!nativeMod || typeof nativeMod !== 'object') {
      return OHOS_MODULES['app.ability.application']();
    }
    if (nativeMod.__hapsimAppModPatched) return nativeMod;
    var origCreateMod = typeof nativeMod.createModuleContext === 'function' ? nativeMod.createModuleContext.bind(nativeMod) : null;
    var origCreateBundle = typeof nativeMod.createBundleContext === 'function' ? nativeMod.createBundleContext.bind(nativeMod) : null;
    var origGetAppCtx = typeof nativeMod.getApplicationContext === 'function' ? nativeMod.getApplicationContext.bind(nativeMod) : null;
    function wrapContextFactory(origFn) {
      return function (ctx, targetName) {
        var lastArg = arguments.length > 0 ? arguments[arguments.length - 1] : null;
        if (origFn) {
          if (typeof lastArg === 'function') {
            try {
              var callArgs = Array.prototype.slice.call(arguments, 0, arguments.length - 1);
              var cbFired = false;
              callArgs.push(function (err, resCtx) {
                if (cbFired) return;
                cbFired = true;
                if (err || !resCtx || typeof resCtx !== 'object') {
                  try { lastArg(undefined, makeFallbackModuleContext(ctx, targetName)); } catch (_) {}
                } else {
                  try { lastArg(undefined, resCtx); } catch (_) {}
                }
              });
              return origFn.apply(nativeMod, callArgs);
            } catch (_) {}
          } else {
            try {
              var res = origFn.apply(nativeMod, arguments);
              if (res && typeof res.then === 'function') {
                return res.then(
                  function (v) { return (v && typeof v === 'object') ? v : makeFallbackModuleContext(ctx, targetName); },
                  function () { return makeFallbackModuleContext(ctx, targetName); }
                );
              }
              if (res && typeof res === 'object') return res;
            } catch (_) {}
          }
        }
        return asyncResult(arguments, makeFallbackModuleContext(ctx, targetName));
      };
    }
    // Always clone into a writable plain JSObject so read-only C++ NAPI methods like createModuleContext
    // are reliably wrapped (fixes MainAbilityStage HspManager null context crash).
    var baseObj = {
      AppPreloadType: nativeMod.AppPreloadType || preloadEnum,
      getAppPreloadType: typeof nativeMod.getAppPreloadType === 'function' ? nativeMod.getAppPreloadType.bind(nativeMod) : getPreloadType,
      promoteCurrentToCandidateMasterProcess: typeof nativeMod.promoteCurrentToCandidateMasterProcess === 'function'
        ? nativeMod.promoteCurrentToCandidateMasterProcess.bind(nativeMod)
        : function () { return Promise.resolve(); },
      demoteCurrentFromCandidateMasterProcess: typeof nativeMod.demoteCurrentFromCandidateMasterProcess === 'function'
        ? nativeMod.demoteCurrentFromCandidateMasterProcess.bind(nativeMod)
        : function () { return Promise.resolve(); },
      createModuleContext: wrapContextFactory(origCreateMod),
      createBundleContext: wrapContextFactory(origCreateBundle),
      getApplicationContext: function () {
        if (_inGetAppCtxDepth > 2) return _lastCapturedAbilityContext || getFallbackAbilityContext();
        _inGetAppCtxDepth++;
        try {
          if (origGetAppCtx) {
            try {
              var ac = origGetAppCtx.apply(nativeMod, arguments);
              if (ac && typeof ac === 'object') return ac;
            } catch (_) {}
          }
          return _lastCapturedAbilityContext || getFallbackAbilityContext();
        } finally {
          _inGetAppCtxDepth--;
        }
      }
    };
    var cloned = wrapWithFallback('@ohos.app.ability.application', baseObj);
    try {
      var keys = Object.getOwnPropertyNames(nativeMod);
      for (var i = 0; i < keys.length; i++) {
        var k = keys[i];
        if (!Object.prototype.hasOwnProperty.call(baseObj, k)) {
          var v = nativeMod[k];
          Object.defineProperty(cloned, k, {
            value: typeof v === 'function' ? v.bind(nativeMod) : v,
            writable: true, enumerable: true, configurable: true
          });
        }
      }
      Object.defineProperty(cloned, '__hapsimAppModPatched', { value: true, enumerable: false });
    } catch (_) {}
    return cloned;
  }

  function patchHidebugModule(nativeMod) {
    if (!nativeMod || (typeof nativeMod !== 'object' && typeof nativeMod !== 'function')) {
      return OHOS_MODULES['hidebug']();
    }
    if (nativeMod.__hapsimHidebugPatched) return nativeMod;
    function toBigIntSafe(v, defVal) {
      if (typeof v === 'bigint') return v;
      if (typeof v === 'number' && isFinite(v)) return BigInt(Math.trunc(v));
      if (typeof v === 'string' && /^-?\d+$/.test(v.trim())) {
        try { return BigInt(v.trim()); } catch (_) {}
      }
      return BigInt(defVal || 0);
    }
    var out = Object.create(null);
    try {
      var keys = Object.getOwnPropertyNames(nativeMod);
      for (var i = 0; i < keys.length; i++) {
        var k = keys[i];
        try {
          var v = nativeMod[k];
          out[k] = typeof v === 'function' ? v.bind(nativeMod) : v;
        } catch (_) {}
      }
    } catch (_) {}
    var biMethods = {
      getPss: 65536,
      getVss: 524288,
      getRss: 98304,
      getNativeHeapSize: 32768,
      getNativeHeapAllocatedSize: 16384,
      getNativeHeapFreeSize: 16384,
      getSharedDirty: 4096,
      getPrivateDirty: 8192
    };
    var bks = Object.keys(biMethods);
    for (var bi = 0; bi < bks.length; bi++) {
      (function (mn, defV) {
        var orig = typeof nativeMod[mn] === 'function' ? nativeMod[mn].bind(nativeMod) : null;
        out[mn] = function () {
          if (orig) {
            try { return toBigIntSafe(orig.apply(nativeMod, arguments), defV); } catch (_) {}
          }
          return BigInt(defV);
        };
      })(bks[bi], biMethods[bks[bi]]);
    }
    var origAppNativeMem = typeof nativeMod.getAppNativeMemInfo === 'function' ? nativeMod.getAppNativeMemInfo.bind(nativeMod) : null;
    out.getAppNativeMemInfo = function () {
      var raw = null;
      if (origAppNativeMem) {
        try { raw = origAppNativeMem.apply(nativeMod, arguments); } catch (_) {}
      }
      var r = (raw && typeof raw === 'object') ? raw : {};
      return {
        pss: toBigIntSafe(r.pss, 65536),
        vss: toBigIntSafe(r.vss, 524288),
        rss: toBigIntSafe(r.rss, 98304),
        sharedDirty: toBigIntSafe(r.sharedDirty, 4096),
        privateDirty: toBigIntSafe(r.privateDirty, 8192),
        sharedClean: toBigIntSafe(r.sharedClean, 16384),
        privateClean: toBigIntSafe(r.privateClean, 4096)
      };
    };
    var origSysMem = typeof nativeMod.getSystemMemInfo === 'function' ? nativeMod.getSystemMemInfo.bind(nativeMod) : null;
    out.getSystemMemInfo = function () {
      var raw = null;
      if (origSysMem) {
        try { raw = origSysMem.apply(nativeMod, arguments); } catch (_) {}
      }
      var r = (raw && typeof raw === 'object') ? raw : {};
      var total = toBigIntSafe(r.totalMem, 12582912);
      // Guard against Previewer native hidebug returning 0n or bogus >64GB KB values
      // (causes Kuaishou totalMemory="" empty & Ctrip antiBot 97PB memory fingerprint!).
      if (total <= BigInt(0) || total > BigInt(67108864)) total = BigInt(12582912);
      var free = toBigIntSafe(r.freeMem, 6291456);
      if (free <= BigInt(0) || free > total) free = BigInt(6291456);
      var avail = toBigIntSafe(r.availableMem, 8388608);
      if (avail <= BigInt(0) || avail > total) avail = BigInt(8388608);
      return {
        totalMem: total,
        freeMem: free,
        availableMem: avail
      };
    };
    // API 12+ VMMemoryInfo fields are bigint (app SystemLoadProvider: heapUsed / 1024n)
    var origVmMem = typeof nativeMod.getAppVMMemoryInfo === 'function' ? nativeMod.getAppVMMemoryInfo.bind(nativeMod) : null;
    out.getAppVMMemoryInfo = function () {
      var raw = null;
      if (origVmMem) {
        try { raw = origVmMem.apply(nativeMod, arguments); } catch (_) {}
      }
      var r = (raw && typeof raw === 'object') ? raw : {};
      return {
        totalHeap: toBigIntSafe(r.totalHeap, 262144),
        heapUsed: toBigIntSafe(r.heapUsed, 65536),
        allArraySize: toBigIntSafe(r.allArraySize, 8192)
      };
    };
    if (typeof out.getCpuUsage !== 'function') out.getCpuUsage = function () { return 0.05; };
    if (typeof out.getSystemCpuUsage !== 'function') out.getSystemCpuUsage = function () { return 0.12; };
    if (typeof out.isDebugState !== 'function') out.isDebugState = function () { return false; };
    out.__hapsimHidebugPatched = true;
    return wrapWithFallback('@ohos.hidebug', out);
  }

  // =========================================================================
  // 5. P0/P1 @ohos.* Polyfill Implementations
  // =========================================================================
  var OHOS_MODULES = Object.create(null);

  // 5.1 @ohos.deviceInfo
  OHOS_MODULES['deviceInfo'] = function () {
    // Expose dynamic getters directly on the returned object (AFTER wrapWithFallback)
    // so per-slot injected device_identity.json (serial/udid/ODID/oaid) is always live!
    var obj = wrapWithFallback('@ohos.deviceInfo', {});
    var devKeys = Object.keys(CFG.device || {});
    for (var di = 0; di < devKeys.length; di++) {
      (function (dk) {
        Object.defineProperty(obj, dk, {
          configurable: true,
          enumerable: true,
          get: function () { return CFG.device[dk]; }
        });
      })(devKeys[di]);
    }
    return obj;
  };

  // 5.2 @ohos.bundle.bundleManager
  OHOS_MODULES['bundle.bundleManager'] = function () {
    function buildBundleInfo() {
      var b = CFG.bundle;
      return {
        name: b.bundleName,
        vendor: b.vendor || 'hapsim',
        versionCode: b.versionCode || 1000000,
        versionName: b.versionName || '1.0.0',
        minCompatibleVersionCode: b.minCompatibleVersionCode || b.versionCode || 1000000,
        targetVersion: b.targetVersion || 20,
        installTime: 1735084800000,
        updateTime: 1735084800000,
        appInfo: {
          name: b.bundleName,
          description: '',
          descriptionId: 0,
          enabled: true,
          label: b.displayName || b.bundleName,
          labelId: b.labelId || 0,
          icon: '',
          iconId: b.iconId || 0,
          process: b.bundleName,
          permissions: b.permissions || [],
          codePath: '/data/storage/el1/bundle',
          metadataArray: [],
          removable: true,
          accessTokenId: 536870913,
          uid: 20020001,
          iconResource: { bundleName: b.bundleName, moduleName: b.moduleName || 'entry', id: b.iconId || 0 },
          labelResource: { bundleName: b.bundleName, moduleName: b.moduleName || 'entry', id: b.labelId || 0 },
          descriptionResource: { bundleName: b.bundleName, moduleName: b.moduleName || 'entry', id: 0 },
          appDistributionType: 'app_gallery',
          appProvisionType: 'release',
          systemApp: false,
          bundleType: 0,
          debug: false,
          dataUnclearable: false,
          nativeLibraryPath: '/data/storage/el1/bundle/libs/arm64',
          multiAppMode: { multiAppModeType: 0, maxCount: 1 },
          appIndex: 0,
          installSource: 'com.huawei.hmsapp.appgallery',
          releaseType: 'Release',
          cloudFileSyncEnabled: false
        },
        hapModulesInfo: [
          {
            name: b.moduleName || 'entry',
            icon: '',
            iconId: b.moduleIconId || b.iconId || 0,
            label: b.displayName || b.bundleName,
            labelId: b.moduleLabelId || b.labelId || 0,
            description: '',
            descriptionId: 0,
            mainElementName: b.mainElementName || 'EntryAbility',
            abilitiesInfo: [
              {
                bundleName: b.bundleName,
                moduleName: b.moduleName || 'entry',
                name: b.mainElementName || 'EntryAbility',
                exported: true,
                type: 1,
                orientation: 0,
                launchType: 0,
                permissions: [],
                readPermission: '',
                writePermission: '',
                enabled: true,
                deviceTypes: ['phone']
              }
            ],
            extensionAbilitiesInfo: [],
            metadata: [],
            deviceTypes: ['phone'],
            installationFree: false,
            hashValue: '',
            type: 1,
            preloads: [],
            dependencies: [],
            fileContextMenuConfig: '',
            routerMap: [],
            codePath: '/data/storage/el1/bundle/' + (b.moduleName || 'entry') + '.hap',
            nativeLibraryPath: 'libs/arm64-v8a'
          }
        ],
        reqPermissionDetails: (b.permissions || []).map(function (p) {
          return { name: p, moduleName: b.moduleName || 'entry', reason: '', reasonId: 0, usedScene: { abilities: [], when: 'inuse' } };
        }),
        permissionGrantStates: (b.permissions || []).map(function () { return 0; }),
        signatureInfo: {
          appId: b.appId || (b.bundleName + '_hapsim'),
          fingerprint: b.fingerprint || 'A1B2C3D4E5F60718293A4B5C6D7E8F90A1B2C3D4E5F60718293A4B5C6D7E8F90',
          appIdentifier: b.appIdentifier || '6917560000000000001',
          certificate: ''
        },
        routerMap: []
      };
    }
    return wrapWithFallback('@ohos.bundle.bundleManager', {
      BundleFlag: {
        GET_BUNDLE_INFO_DEFAULT: 0x00000000,
        GET_BUNDLE_INFO_WITH_APPLICATION: 0x00000001,
        GET_BUNDLE_INFO_WITH_HAP_MODULE: 0x00000002,
        GET_BUNDLE_INFO_WITH_ABILITY: 0x00000004,
        GET_BUNDLE_INFO_WITH_EXTENSION_ABILITY: 0x00000008,
        GET_BUNDLE_INFO_WITH_REQUESTED_PERMISSION: 0x00000010,
        GET_BUNDLE_INFO_WITH_METADATA: 0x00000020,
        GET_BUNDLE_INFO_WITH_DISABLE: 0x00000040,
        GET_BUNDLE_INFO_WITH_SIGNATURE_INFO: 0x00000080,
        GET_BUNDLE_INFO_WITH_MENU: 0x00000100,
        GET_BUNDLE_INFO_WITH_ROUTER_MAP: 0x00000200,
        GET_BUNDLE_INFO_WITH_SKILL: 0x00000800
      },
      ApplicationFlag: { GET_APPLICATION_INFO_DEFAULT: 0, GET_APPLICATION_INFO_WITH_PERMISSION: 1, GET_APPLICATION_INFO_WITH_METADATA: 2 },
      AbilityFlag: { GET_ABILITY_INFO_DEFAULT: 0, GET_ABILITY_INFO_WITH_PERMISSION: 1, GET_ABILITY_INFO_WITH_APPLICATION: 2, GET_ABILITY_INFO_WITH_METADATA: 4 },
      PermissionGrantState: { PERMISSION_DENIED: -1, PERMISSION_GRANTED: 0 },
      BundleType: { APP: 0, ATOMIC_SERVICE: 1 },
      getBundleInfoForSelfSync: function () { return buildBundleInfo(); },
      getBundleInfoForSelf: function () { return asyncResult(arguments, buildBundleInfo); },
      getBundleInfoSync: function () { return buildBundleInfo(); },
      getBundleInfo: function () { return asyncResult(arguments, buildBundleInfo); },
      getApplicationInfoSync: function () { return buildBundleInfo().appInfo; },
      getApplicationInfo: function () { return asyncResult(arguments, function () { return buildBundleInfo().appInfo; }); },
      canOpenLink: function () { return false; },
      verifyAbc: function () { return asyncResult(arguments, undefined); },
      getProfileByAbilitySync: function () { return []; },
      getProfileByExtensionAbilitySync: function () { return []; }
    });
  };

  // 5.3 @ohos.display
  OHOS_MODULES['display'] = function () {
    function makeDisplay() {
      var dp = CFG.density / 160.0;
      return {
        id: 0,
        name: 'built-in',
        alive: true,
        state: 2, // STATE_ON
        refreshRate: 120,
        rotation: 0,
        width: CFG.width,
        height: CFG.height,
        availableWidth: CFG.width,
        availableHeight: CFG.height,
        densityDPI: CFG.density,
        orientation: CFG.width > CFG.height ? 1 : 0,
        densityPixels: dp,
        scaledDensity: dp,
        xDPI: CFG.density,
        yDPI: CFG.density,
        colorSpaces: [4],
        hdrFormats: [0],
        getCutoutInfo: function () {
          return asyncResult(arguments, {
            boundingRects: [],
            waterfallDisplayAreaRects: {
              left: { left: 0, top: 0, width: 0, height: 0 },
              top: { left: 0, top: 0, width: 0, height: 0 },
              right: { left: 0, top: 0, width: 0, height: 0 },
              bottom: { left: 0, top: 0, width: 0, height: 0 }
            }
          });
        },
        hasImmersiveWindow: function () { return Promise.resolve(false); },
        getAvailableArea: function () {
          return Promise.resolve({ left: 0, top: CFG.statusBarHeight, width: CFG.width, height: CFG.height - CFG.statusBarHeight });
        },
        getLiveCreaseRegion: function () {
          return { displayId: 0, creaseRects: [] };
        },
        on: function () {},
        off: function () {}
      };
    }
    return wrapWithFallback('@ohos.display', {
      DisplayState: { STATE_UNKNOWN: 0, STATE_OFF: 1, STATE_ON: 2, STATE_DOZE: 3, STATE_DOZE_SUSPEND: 4, STATE_VR: 5, STATE_ON_SUSPEND: 6 },
      Orientation: { PORTRAIT: 0, LANDSCAPE: 1, PORTRAIT_INVERTED: 2, LANDSCAPE_INVERTED: 3 },
      FoldStatus: { FOLD_STATUS_UNKNOWN: 0, FOLD_STATUS_EXPANDED: 1, FOLD_STATUS_FOLDED: 2, FOLD_STATUS_HALF_FOLDED: 3 },
      FoldDisplayMode: { FOLD_DISPLAY_MODE_UNKNOWN: 0, FOLD_DISPLAY_MODE_FULL: 1, FOLD_DISPLAY_MODE_MAIN: 2, FOLD_DISPLAY_MODE_SUB: 3, FOLD_DISPLAY_MODE_COORDINATION: 4 },
      getDefaultDisplaySync: function () { return makeDisplay(); },
      getDefaultDisplay: function () { return asyncResult(arguments, makeDisplay); },
      getAllDisplays: function () { return asyncResult(arguments, function () { return [makeDisplay()]; }); },
      getDisplayByIdSync: function () { return makeDisplay(); },
      isFoldable: function () { return false; },
      isCaptured: function () { return false; },
      getFoldStatus: function () { return 0; },
      getFoldDisplayMode: function () { return 0; },
      getCurrentFoldCreaseRegion: function () { return { displayId: 0, creaseRects: [] }; },
      on: function () {},
      off: function () {}
    });
  };

  // 5.4 @ohos.abilityAccessCtrl
  OHOS_MODULES['abilityAccessCtrl'] = function () {
    function createAtManager() {
      return {
        checkAccessTokenSync: function () { return 0; },
        verifyAccessTokenSync: function () { return 0; },
        checkAccessToken: function () { return Promise.resolve(0); },
        verifyAccessToken: function () { return Promise.resolve(0); },
        requestPermissionsFromUser: function (ctx, perms) {
          var list = Array.isArray(perms) ? perms : [];
          var res = {
            permissions: list,
            authResults: list.map(function () { return 0; }),
            dialogShownResults: list.map(function () { return false; })
          };
          return asyncResult(arguments, res);
        },
        requestPermissionOnSetting: function (ctx, perms) {
          var list = Array.isArray(perms) ? perms : [];
          return Promise.resolve(list.map(function () { return 0; }));
        },
        requestGlobalSwitch: function () { return Promise.resolve(true); },
        on: function () {},
        off: function () {}
      };
    }
    return wrapWithFallback('@ohos.abilityAccessCtrl', {
      GrantStatus: { PERMISSION_DENIED: -1, PERMISSION_GRANTED: 0 },
      SelectedResult: { REJECTED: -1, GRANTED: 0 },
      PermissionRequestToggleStatus: { CLOSED: 0, OPEN: 1 },
      SwitchType: { CAMERA: 0, MICROPHONE: 1, LOCATION: 2 },
      createAtManager: createAtManager
    });
  };

  // 5.5 @ohos.net.connection (Real online Wi-Fi + host DNS via hapsim_net)
  var _hapsimNetCache = undefined;
  function getHapsimNet() {
    if (_hapsimNetCache !== undefined) return _hapsimNetCache;
    if (G.__hapsimNet && typeof G.__hapsimNet.request === 'function') {
      _hapsimNetCache = G.__hapsimNet;
      return _hapsimNetCache;
    }
    if (baseNativeRequireNapi) {
      try {
        var m = baseNativeRequireNapi('hapsim_net', false);
        if (m && typeof m.request === 'function') {
          _hapsimNetCache = m;
          return _hapsimNetCache;
        }
      } catch (_) {}
    }
    return null;
  }

  var _hapsimStorageCache = undefined;
  function getHapsimStorage() {
    if (_hapsimStorageCache !== undefined) return _hapsimStorageCache;
    if (G.__hapsimStorage && typeof G.__hapsimStorage.readFileSync === 'function') {
      _hapsimStorageCache = G.__hapsimStorage;
      return _hapsimStorageCache;
    }
    if (baseNativeRequireNapi) {
      try {
        var m = baseNativeRequireNapi('hapsim_storage', false);
        if (m && typeof m.readFileSync === 'function') {
          _hapsimStorageCache = m;
          return _hapsimStorageCache;
        }
      } catch (_) {}
    }
    return null;
  }

  var _hapsimImageCache = undefined;
  function getHapsimImage() {
    if (_hapsimImageCache !== undefined) return _hapsimImageCache;
    if (G.__hapsimImage && typeof G.__hapsimImage.decodeToFileSync === 'function') {
      _hapsimImageCache = G.__hapsimImage;
      return _hapsimImageCache;
    }
    if (baseNativeRequireNapi) {
      try {
        var m = baseNativeRequireNapi('hapsim_image', false);
        if (m && typeof m.decodeToFileSync === 'function') {
          _hapsimImageCache = m;
          return _hapsimImageCache;
        }
      } catch (_) {}
    }
    return null;
  }

  var _hapsimCryptoCache = undefined;
  function getHapsimCrypto() {
    if (_hapsimCryptoCache !== undefined) return _hapsimCryptoCache;
    if (G.__hapsimCrypto && typeof G.__hapsimCrypto.digestSync === 'function') {
      _hapsimCryptoCache = G.__hapsimCrypto;
      return _hapsimCryptoCache;
    }
    if (baseNativeRequireNapi) {
      try {
        var m = baseNativeRequireNapi('hapsim_crypto', false);
        if (m && typeof m.digestSync === 'function') {
          _hapsimCryptoCache = m;
          return _hapsimCryptoCache;
        }
      } catch (_) {}
    }
    return null;
  }

  function nativeOrFallbackDigest(algName, bytes) {
    var up = String(algName || 'SHA256').toUpperCase().replace(/[^A-Z0-9]/g, '');
    var hc = getHapsimCrypto();
    if (hc && typeof hc.digestSync === 'function') {
      try {
        var ab = hc.digestSync(up, bytes);
        if (ab instanceof ArrayBuffer) return new Uint8Array(ab);
        if (ArrayBuffer.isView(ab)) return new Uint8Array(ab.buffer, ab.byteOffset, ab.byteLength);
      } catch (_) {}
    }
    var h = sha256(bytes);
    if (up === 'MD5') return h.slice(0, 16);
    if (up === 'SHA1') return h.slice(0, 20);
    return h;
  }

  function nativeOrFallbackHmac(algName, keyBytes, dataBytes) {
    var up = String(algName || 'SHA256').toUpperCase().replace(/[^A-Z0-9]/g, '');
    var hc = getHapsimCrypto();
    if (hc && typeof hc.hmacSync === 'function') {
      try {
        var ab = hc.hmacSync(up, keyBytes, dataBytes);
        if (ab instanceof ArrayBuffer) return new Uint8Array(ab);
        if (ArrayBuffer.isView(ab)) return new Uint8Array(ab.buffer, ab.byteOffset, ab.byteLength);
      } catch (_) {}
    }
    return hmacSha256(keyBytes, dataBytes);
  }

  function digestByteLen(algName) {
    var up = String(algName || 'SHA256').toUpperCase().replace(/[^A-Z0-9]/g, '');
    if (up === 'MD5') return 16;
    if (up === 'SHA1') return 20;
    if (up === 'SHA224') return 28;
    if (up === 'SHA384') return 48;
    if (up === 'SHA512') return 64;
    return 32;
  }

  function hapsimResolveHost(host, args) {
    var hostname = String(host || '').trim();
    var last = args && args.length > 0 ? args[args.length - 1] : undefined;
    var cb = typeof last === 'function' ? last : null;
    var netMod = getHapsimNet();
    if (netMod && typeof netMod.resolveHost === 'function' && hostname) {
      return new Promise(function (resolve, reject) {
        try {
          var ret = netMod.resolveHost(hostname, function (err, ips) {
            if (err) {
              if (cb) { try { cb(err, undefined); } catch (_) {} return resolve(undefined); }
              return reject(err);
            }
            var list = (Array.isArray(ips) ? ips : []).map(function (ip) {
              var s = String(ip);
              return { address: s, family: s.indexOf(':') >= 0 ? 2 : 1, port: 0 };
            });
            if (cb) { try { cb(undefined, list); } catch (_) {} return resolve(undefined); }
            resolve(list);
          });
          if (ret && typeof ret.then === 'function') {
            ret.then(function (ips) {
              var list = (Array.isArray(ips) ? ips : []).map(function (ip) {
                var s = String(ip);
                return { address: s, family: s.indexOf(':') >= 0 ? 2 : 1, port: 0 };
              });
              if (cb) { try { cb(undefined, list); } catch (_) {} return resolve(undefined); }
              resolve(list);
            }, function (e) {
              if (cb) { try { cb(e, undefined); } catch (_) {} return resolve(undefined); }
              reject(e);
            });
          }
        } catch (e) {
          if (cb) { try { cb(e, undefined); } catch (_) {} return resolve(undefined); }
          reject(e);
        }
      });
    }
    var fallback = [{ address: hostname === 'localhost' ? '127.0.0.1' : '223.5.5.5', family: 1, port: 0 }];
    return asyncResult(args, fallback);
  }

  function ipv4ToUint32(ipStr) {
    var parts = String(ipStr || '192.168.1.108').split('.');
    if (parts.length !== 4) return 0x6c01a8c0;
    return (((parseInt(parts[0], 10) & 0xff) << 24) |
            ((parseInt(parts[1], 10) & 0xff) << 16) |
            ((parseInt(parts[2], 10) & 0xff) << 8) |
            (parseInt(parts[3], 10) & 0xff)) >>> 0;
  }

  function queryHostNetInfo() {
    var netMod = getHapsimNet();
    if (netMod && typeof netMod.getNetworkInfo === 'function') {
      try {
        var info = netMod.getNetworkInfo();
        if (info && typeof info === 'object') return info;
      } catch (_) {}
    }
    return { connected: true, ip: '192.168.1.108', interfaceName: 'wlan0', dns: ['223.5.5.5', '114.114.114.114'] };
  }

  OHOS_MODULES['net.connection'] = function () {
    var defaultNet = {
      netId: 100,
      bindSocket: function () { return asyncResult(arguments, undefined); },
      getAddressesByName: function (host) { return hapsimResolveHost(host, arguments); },
      getAddressByName: function (host) {
        var last = arguments.length > 0 ? arguments[arguments.length - 1] : undefined;
        var cb = typeof last === 'function' ? last : null;
        var p = hapsimResolveHost(host, [host]).then(function (list) {
          return (list && list[0]) || { address: '223.5.5.5', family: 1, port: 0 };
        });
        if (cb) {
          p.then(function (a) { try { cb(undefined, a); } catch (_) {} }, function (e) { try { cb(e, undefined); } catch (_) {} });
          return undefined;
        }
        return p;
      }
    };
    var defaultCap = {
      linkUpBandwidthKbps: 100000,
      linkDownBandwidthKbps: 500000,
      networkCap: [11, 12, 15, 16], // NOT_METERED, INTERNET, NOT_VPN, VALIDATED
      bearerTypes: [1] // BEARER_WIFI
    };
    function buildConnectionProps() {
      var hi = queryHostNetInfo();
      var ip = (hi && hi.ip) || '192.168.1.108';
      var iface = (hi && hi.interfaceName) || 'wlan0';
      var dnsList = (hi && Array.isArray(hi.dns) && hi.dns.length > 0) ? hi.dns : ['223.5.5.5', '114.114.114.114'];
      var gw = ip.split('.').slice(0, 3).join('.') + '.1';
      return {
        interfaceName: iface,
        domains: '',
        linkAddresses: [{ address: { address: ip, family: 1, port: 0 }, prefixLength: 24 }],
        dnses: dnsList.map(function (d) { return { address: String(d), family: String(d).indexOf(':') >= 0 ? 2 : 1, port: 53 }; }),
        routes: [{ interface: iface, destination: { address: { address: '0.0.0.0', family: 1, port: 0 }, prefixLength: 0 }, gateway: { address: gw, family: 1, port: 0 }, hasGateway: true, isDefaultRoute: true }],
        mtu: 1500
      };
    }
    function NetIpMacInfo() {
      this.ipAddress = '192.168.1.102';
      this.macAddress = 'dc:ef:ca:8a:2f:14';
    }
    var appBoundNet = defaultNet;
    return wrapWithFallback('@ohos.net.connection', {
      NetBearType: { BEARER_CELLULAR: 0, BEARER_WIFI: 1, BEARER_BLUETOOTH: 2, BEARER_ETHERNET: 3, BEARER_VPN: 4 },
      NetCap: { NET_CAPABILITY_MMS: 0, NET_CAPABILITY_NOT_METERED: 11, NET_CAPABILITY_INTERNET: 12, NET_CAPABILITY_NOT_VPN: 15, NET_CAPABILITY_VALIDATED: 16, NET_CAPABILITY_CHECKING_CONNECTIVITY: 31 },
      NetIpMacInfo: NetIpMacInfo,
      hasDefaultNetSync: function () { return true; },
      hasDefaultNet: function () { return asyncResult(arguments, true); },
      getDefaultNetSync: function () { return defaultNet; },
      getDefaultNet: function () { return asyncResult(arguments, defaultNet); },
      getAllNetsSync: function () { return [defaultNet]; },
      getAllNets: function () { return asyncResult(arguments, [defaultNet]); },
      getNetCapabilitiesSync: function () { return defaultCap; },
      getNetCapabilities: function () { return asyncResult(arguments, defaultCap); },
      getConnectionPropertiesSync: function () { return buildConnectionProps(); },
      getConnectionProperties: function () { return asyncResult(arguments, buildConnectionProps); },
      isDefaultNetMeteredSync: function () { return false; },
      isDefaultNetMetered: function () { return asyncResult(arguments, false); },
      reportNetConnected: function () { return asyncResult(arguments, undefined); },
      reportNetDisconnected: function () { return asyncResult(arguments, undefined); },
      getDefaultHttpProxy: function () { return asyncResult(arguments, { host: '', port: 0, exclusionList: [] }); },
      getDefaultHttpProxySync: function () { return { host: '', port: 0, exclusionList: [] }; },
      getGlobalHttpProxy: function () { return asyncResult(arguments, { host: '', port: 0, exclusionList: [] }); },
      getAppNetSync: function () { return appBoundNet; },
      getAppNet: function () { return asyncResult(arguments, appBoundNet); },
      setAppNet: function (netHandle) { if (netHandle) appBoundNet = netHandle; return asyncResult(arguments, undefined); },
      getAddressesByName: function (host) { return hapsimResolveHost(host, arguments); },
      getAddressByName: function (host) { return defaultNet.getAddressByName.apply(defaultNet, arguments); },
      enableAirplaneMode: function () { return asyncResult(arguments, undefined); },
      disableAirplaneMode: function () { return asyncResult(arguments, undefined); },
      createNetConnection: function () {
        var listeners = Object.create(null);
        return {
          on: function (ev, cb) {
            if (!listeners[ev]) listeners[ev] = [];
            listeners[ev].push(cb);
          },
          off: function (ev, cb) {
            if (!listeners[ev]) return;
            if (!cb) { delete listeners[ev]; return; }
            listeners[ev] = listeners[ev].filter(function (f) { return f !== cb; });
          },
          register: function (cb) {
            if (typeof cb === 'function') { try { cb(undefined); } catch (_) {} }
            if (listeners['netAvailable']) {
              listeners['netAvailable'].forEach(function (fn) { try { fn(defaultNet); } catch (_) {} });
            }
            if (listeners['netCapabilitiesChange']) {
              listeners['netCapabilitiesChange'].forEach(function (fn) {
                try { fn({ netHandle: defaultNet, netCap: defaultCap }); } catch (_) {}
              });
            }
            if (listeners['netConnectionPropertiesChange']) {
              var propsNow = buildConnectionProps();
              listeners['netConnectionPropertiesChange'].forEach(function (fn) {
                try { fn({ netHandle: defaultNet, connectionProperties: propsNow }); } catch (_) {}
              });
            }
          },
          unregister: function (cb) {
            if (typeof cb === 'function') { try { cb(undefined); } catch (_) {} }
          }
        };
      }
    });
  };

  // 5.5b @ohos.net.http (Real HTTPS/HTTP via host `hapsim_net`, zero fake 200!)
  function normalizeHttpBody(data, headers) {
    if (data === undefined || data === null) return undefined;
    if (typeof data === 'string') return data;
    if (data instanceof ArrayBuffer) return data;
    if (ArrayBuffer.isView(data)) {
      return data.buffer.slice(data.byteOffset, data.byteOffset + data.byteLength);
    }
    if (typeof data === 'object') {
      var ct = '';
      var keys = Object.keys(headers || {});
      for (var i = 0; i < keys.length; i++) {
        if (keys[i].toLowerCase() === 'content-type') {
          ct = String(headers[keys[i]] || '').toLowerCase();
          break;
        }
      }
      if (ct.indexOf('application/x-www-form-urlencoded') >= 0) {
        var pairs = [];
        var dk = Object.keys(data);
        for (var j = 0; j < dk.length; j++) {
          pairs.push(encodeURIComponent(dk[j]) + '=' + encodeURIComponent(data[dk[j]] === undefined ? '' : String(data[dk[j]])));
        }
        return pairs.join('&');
      }
      try { return JSON.stringify(data); } catch (_) { return String(data); }
    }
    return String(data);
  }

  function toArrayBuffer(body) {
    if (body instanceof ArrayBuffer) return body;
    if (ArrayBuffer.isView(body)) return body.buffer.slice(body.byteOffset, body.byteOffset + body.byteLength);
    if (typeof body === 'string') return utf8Encode(body).buffer;
    return new ArrayBuffer(0);
  }

  function arrayBufferToUtf8(buf) {
    if (typeof buf === 'string') return buf;
    if (buf instanceof ArrayBuffer) return utf8Decode(new Uint8Array(buf));
    if (ArrayBuffer.isView(buf)) return utf8Decode(new Uint8Array(buf.buffer, buf.byteOffset, buf.byteLength));
    return '';
  }

  function invokeRealHttp(reqOpts, done) {
    var netMod = getHapsimNet();
    if (netMod && typeof netMod.request === 'function') {
      try {
        var ret = netMod.request(reqOpts, function (err, res) {
          if (err) return done(err, undefined);
          done(null, res);
        });
        if (ret && typeof ret.then === 'function') {
          ret.then(function (res) { done(null, res); }, function (err) { done(err, undefined); });
        }
        return;
      } catch (e) {
        done({ code: 2300001, message: String(e && e.message ? e.message : e) }, undefined);
        return;
      }
    }
    // Secondary real fallback: Previewer native libhttp.dylib (if not masked)
    if (baseNativeRequireNapi) {
      try {
        var nativeHttp = baseNativeRequireNapi('net.http', false);
        if (nativeHttp && typeof nativeHttp.createHttp === 'function') {
          var c = nativeHttp.createHttp();
          c.request(reqOpts.url, {
            method: reqOpts.method || 'GET',
            header: reqOpts.headers || {},
            extraData: reqOpts.body,
            expectDataType: 2, // ARRAY_BUFFER
            connectTimeout: reqOpts.connectTimeoutMs || 15000,
            readTimeout: reqOpts.timeoutMs || 15000
          }, function (err, data) {
            try { c.destroy(); } catch (_) {}
            if (err) {
              done({ code: err.code || 2300007, message: err.message || String(err) }, undefined);
              return;
            }
            var ab = toArrayBuffer(data ? data.result : '');
            var cookies = [];
            if (data && typeof data.cookies === 'string' && data.cookies) {
              cookies = data.cookies.split(/\r?\n/).filter(Boolean);
            }
            done(null, {
              statusCode: (data && data.responseCode) || 0,
              headers: (data && data.header) || {},
              setCookies: cookies,
              body: ab,
              effectiveUrl: reqOpts.url,
              timing: (data && data.performanceTiming) || {}
            });
          });
          return;
        }
      } catch (_) {}
    }
    done({ code: 2300007, message: 'hapsim_net host transport unavailable' }, undefined);
  }

  OHOS_MODULES['net.http'] = function () {
    var HttpDataType = { STRING: 0, OBJECT: 1, ARRAY_BUFFER: 2 };
    var RequestMethod = { OPTIONS: 'OPTIONS', GET: 'GET', HEAD: 'HEAD', POST: 'POST', PUT: 'PUT', DELETE: 'DELETE', TRACE: 'TRACE', CONNECT: 'CONNECT' };
    var ResponseCode = {
      OK: 200, CREATED: 201, ACCEPTED: 202, NOT_AUTHORITATIVE: 203, NO_CONTENT: 204, RESET: 205, PARTIAL: 206,
      MULT_CHOICE: 300, MOVED_PERM: 301, MOVED_TEMP: 302, SEE_OTHER: 303, NOT_MODIFIED: 304, USE_PROXY: 305,
      BAD_REQUEST: 400, UNAUTHORIZED: 401, PAYMENT_REQUIRED: 402, FORBIDDEN: 403, NOT_FOUND: 404, BAD_METHOD: 405,
      NOT_ACCEPTABLE: 406, PROXY_AUTH: 407, CLIENT_TIMEOUT: 408, CONFLICT: 409, GONE: 410, LENGTH_REQUIRED: 411,
      PRECON_FAILED: 412, ENTITY_TOO_LARGE: 413, REQ_TOO_LONG: 414, UNSUPPORTED_TYPE: 415,
      INTERNAL_ERROR: 500, NOT_IMPLEMENTED: 501, BAD_GATEWAY: 502, UNAVAILABLE: 503, GATEWAY_TIMEOUT: 504, VERSION: 505
    };
    var HttpProtocol = { HTTP1_1: 0, HTTP2: 1, HTTP3: 2 };

    function createHttp() {
      var destroyed = false;
      var listeners = Object.create(null);

      function emit(ev, payload) {
        var list = listeners[ev];
        if (!list || list.length === 0) return;
        var copy = list.slice();
        listeners[ev] = list.filter(function (x) { return !x.once; });
        for (var i = 0; i < copy.length; i++) {
          try { copy[i].fn(payload); } catch (_) {}
        }
      }

      function parseArgs(url, optOrCb, maybeCb) {
        var opts = {};
        var cb = null;
        if (typeof optOrCb === 'function') {
          cb = optOrCb;
        } else {
          opts = optOrCb || {};
          if (typeof maybeCb === 'function') cb = maybeCb;
        }
        return { url: String(url || ''), opts: opts, cb: cb };
      }

      function buildNativeOpts(url, opts) {
        var hdrs = Object.assign({}, opts.header || {});
        var body = normalizeHttpBody(opts.extraData, hdrs);
        var method = opts.method ? String(opts.method).toUpperCase() : (body !== undefined ? 'POST' : 'GET');
        return {
          url: url,
          method: method,
          headers: hdrs,
          body: body,
          timeoutMs: typeof opts.readTimeout === 'number' ? opts.readTimeout : 60000,
          connectTimeoutMs: typeof opts.connectTimeout === 'number' ? opts.connectTimeout : 60000,
          followRedirects: opts.followRedirects !== false,
          maxRedirects: typeof opts.maxRedirects === 'number' ? opts.maxRedirects : 10
        };
      }

      return {
        request: function (url, optOrCb, maybeCb) {
          var parsed = parseArgs(url, optOrCb, maybeCb);
          var expect = parsed.opts.expectDataType;
          var exec = function (resolve, reject) {
            if (destroyed) {
              var derr = { code: 2300999, message: 'HttpRequest has been destroyed' };
              if (parsed.cb) { try { parsed.cb(derr, undefined); } catch (_) {} return resolve(undefined); }
              return reject(derr);
            }
            invokeRealHttp(buildNativeOpts(parsed.url, parsed.opts), function (err, res) {
              if (err) {
                var eobj = { code: (err && err.code) || 2300007, message: (err && err.message) || String(err) };
                if (parsed.cb) { try { parsed.cb(eobj, undefined); } catch (_) {} return resolve(undefined); }
                return reject(eobj);
              }
              var hdrs = res.headers || {};
              emit('headersReceive', hdrs);
              emit('headerReceive', hdrs);
              var ab = toArrayBuffer(res.body);
              var resultVal;
              var resultType = HttpDataType.STRING;
              if (expect === HttpDataType.ARRAY_BUFFER) {
                resultVal = ab;
                resultType = HttpDataType.ARRAY_BUFFER;
              } else if (expect === HttpDataType.OBJECT) {
                var s = arrayBufferToUtf8(ab);
                try { resultVal = JSON.parse(s); resultType = HttpDataType.OBJECT; }
                catch (_) { resultVal = s; resultType = HttpDataType.STRING; }
              } else {
                resultVal = arrayBufferToUtf8(ab);
                resultType = HttpDataType.STRING;
              }
              var cookieStr = Array.isArray(res.setCookies) ? res.setCookies.join('\r\n') : (typeof res.cookies === 'string' ? res.cookies : '');
              var t = res.timing || {};
              var httpResponse = {
                result: resultVal,
                resultType: resultType,
                responseCode: res.statusCode || 0,
                header: hdrs,
                cookies: cookieStr,
                performanceTiming: {
                  dnsTiming: t.dnsMs || 0,
                  tcpTiming: t.connectMs || 0,
                  tlsTiming: t.tlsMs || 0,
                  firstSendTiming: 0,
                  firstReceiveTiming: t.firstByteMs || 0,
                  totalFinishTiming: t.totalMs || 0,
                  redirectTiming: 0,
                  responseHeaderTiming: t.firstByteMs || 0,
                  responseBodyTiming: t.totalMs || 0,
                  totalTiming: t.totalMs || 0
                }
              };
              if (parsed.cb) { try { parsed.cb(undefined, httpResponse); } catch (_) {} return resolve(undefined); }
              resolve(httpResponse);
            });
          };
          if (parsed.cb) { exec(function () {}, function () {}); return undefined; }
          return new Promise(exec);
        },
        requestInStream: function (url, optOrCb, maybeCb) {
          var parsed = parseArgs(url, optOrCb, maybeCb);
          var exec = function (resolve, reject) {
            if (destroyed) {
              var derr = { code: 2300999, message: 'HttpRequest has been destroyed' };
              if (parsed.cb) { try { parsed.cb(derr, undefined); } catch (_) {} return resolve(undefined); }
              return reject(derr);
            }
            invokeRealHttp(buildNativeOpts(parsed.url, parsed.opts), function (err, res) {
              if (err) {
                var eobj = { code: (err && err.code) || 2300007, message: (err && err.message) || String(err) };
                if (parsed.cb) { try { parsed.cb(eobj, undefined); } catch (_) {} return resolve(undefined); }
                return reject(eobj);
              }
              var hdrs = res.headers || {};
              emit('headersReceive', hdrs);
              emit('headerReceive', hdrs);
              var ab = toArrayBuffer(res.body);
              if (ab.byteLength > 0) {
                emit('dataReceive', ab);
                emit('dataReceiveProgress', { receiveSize: ab.byteLength, totalSize: ab.byteLength });
              }
              emit('dataEnd', undefined);
              var code = res.statusCode || 0;
              if (parsed.cb) { try { parsed.cb(undefined, code); } catch (_) {} return resolve(undefined); }
              resolve(code);
            });
          };
          if (parsed.cb) { exec(function () {}, function () {}); return undefined; }
          return new Promise(exec);
        },
        on: function (ev, cb) {
          if (typeof cb !== 'function') return;
          if (!listeners[ev]) listeners[ev] = [];
          listeners[ev].push({ fn: cb, once: false });
        },
        once: function (ev, cb) {
          if (typeof cb !== 'function') return;
          if (!listeners[ev]) listeners[ev] = [];
          listeners[ev].push({ fn: cb, once: true });
        },
        off: function (ev, cb) {
          if (!listeners[ev]) return;
          if (!cb) { delete listeners[ev]; return; }
          listeners[ev] = listeners[ev].filter(function (x) { return x.fn !== cb; });
        },
        destroy: function () {
          destroyed = true;
          listeners = Object.create(null);
        }
      };
    }

    function createHttpResponseCache(maxSize) {
      var cap = typeof maxSize === 'number' ? maxSize : 10 * 1024 * 1024;
      return {
        flush: function () { return asyncResult(arguments, undefined); },
        delete: function () { return asyncResult(arguments, undefined); },
        size: function () { return 0; },
        maxSize: function () { return cap; },
        disable: function () { return asyncResult(arguments, undefined); }
      };
    }

    function HttpInterceptorChain() {}
    HttpInterceptorChain.prototype.proceed = function (req) {
      return asyncResult(arguments, req || {});
    };

    return wrapWithFallback('@ohos.net.http', {
      RequestMethod: RequestMethod,
      ResponseCode: ResponseCode,
      HttpDataType: HttpDataType,
      HttpProtocol: HttpProtocol,
      CertType: { PEM: 'PEM', DER: 'DER', P12: 'P12' },
      InterceptorType: {
        INITIAL_REQUEST: 0,
        REDIRECTION: 1,
        CACHE: 2,
        NETWORK: 3,
        CONNECT: 4
      },
      HttpInterceptorChain: HttpInterceptorChain,
      createHttp: createHttp,
      createHttpResponseCache: createHttpResponseCache
    });
  };

  // 5.5b @ohos.net.webSocket (replaces Previewer automock whose .on('message', cb) synchronously fired cb(null, "")!)
  OHOS_MODULES['net.socket'] = function () {
    var netMod = null;
    function getNet() {
      if (!netMod) netMod = getHapsimNet();
      return netMod;
    }

    function toArrayBuffer(data) {
      if (data instanceof ArrayBuffer) return data;
      if (ArrayBuffer.isView(data)) {
        return data.buffer.slice(data.byteOffset, data.byteOffset + data.byteLength);
      }
      var u8 = utf8Encode(String(data == null ? '' : data));
      return u8.buffer.slice(u8.byteOffset, u8.byteOffset + u8.byteLength);
    }

    function makeSocketInstance(isTls) {
      var listeners = { message: [], connect: [], close: [], error: [] };
      var state = { isBound: false, isClose: false, isConnected: false };
      var localAddr = { address: '0.0.0.0', family: 1, port: 0 };
      var remoteAddr = { address: '', family: 1, port: 0 };
      var extraOpts = { keepAlive: true, OOBInline: false, TCPNoDelay: true, socketLinger: { on: false, linger: 0 }, receiveBufferSize: 65536, sendBufferSize: 65536, reuseAddress: true, socketTimeout: 10000 };
      var sockId = -1;
      var cbRegistered = false;

      function emit(ev, payload) {
        var list = listeners[ev];
        if (!list || !list.length) return;
        var snap = list.slice();
        for (var i = 0; i < snap.length; i++) {
          try { snap[i](payload); } catch (_) {}
        }
      }

      function ensureNativeSocket() {
        var nm = getNet();
        if (!nm || typeof nm.socketCreate !== 'function') return null;
        if (sockId <= 0) {
          sockId = nm.socketCreate(!!isTls);
          cbRegistered = false;
        }
        if (sockId > 0 && !cbRegistered && typeof nm.socketSetEventCallback === 'function') {
          cbRegistered = true;
          nm.socketSetEventCallback(sockId, function (evType, payload) {
            var p = payload || {};
            if (evType === 'connect') {
              state.isConnected = true;
              state.isBound = true;
              state.isClose = false;
              if (p.localAddress) localAddr.address = String(p.localAddress);
              if (p.localPort) localAddr.port = Number(p.localPort);
              if (p.remoteAddress) remoteAddr.address = String(p.remoteAddress);
              if (p.remotePort) remoteAddr.port = Number(p.remotePort);
              if (p.family) remoteAddr.family = Number(p.family);
              emit('connect', undefined);
            } else if (evType === 'message') {
              var ab = toArrayBuffer(p.data);
              emit('message', {
                message: ab,
                remoteInfo: {
                  address: String(p.remoteAddress || remoteAddr.address),
                  family: (p.family === 2 || remoteAddr.family === 2) ? 'IPv6' : 'IPv4',
                  port: Number(p.remotePort || remoteAddr.port),
                  size: ab.byteLength
                }
              });
            } else if (evType === 'close') {
              state.isConnected = false;
              state.isClose = true;
              emit('close', undefined);
            } else if (evType === 'error') {
              var e = new Error(String(p.message || 'socket error'));
              e.code = Number(p.code || 2301099);
              emit('error', e);
            }
          });
        }
        return sockId > 0 ? nm : null;
      }

      var inst = {
        bind: function (addr, cb) {
          if (addr && typeof addr === 'object') {
            localAddr = {
              address: String(addr.address || '0.0.0.0'),
              family: Number(addr.family || 1),
              port: Number(addr.port || 0)
            };
          }
          ensureNativeSocket();
          state.isBound = true;
          state.isClose = false;
          if (typeof cb === 'function') {
            Promise.resolve().then(function () { cb(undefined); });
            return;
          }
          return Promise.resolve();
        },
        connect: function (opts, cb) {
          var a = (opts && opts.address && typeof opts.address === 'object') ? opts.address : (opts || {});
          var host = String(a.address || '');
          var port = Number(a.port || 0);
          var timeoutMs = Number((opts && opts.timeout) || extraOpts.socketTimeout || 10000);
          remoteAddr = { address: host, family: Number(a.family || 1), port: port };
          var alpn = (opts && Array.isArray(opts.ALPNProtocols)) ? opts.ALPNProtocols : [];
          var p = new Promise(function (resolve, reject) {
            var nm = ensureNativeSocket();
            if (!nm || typeof nm.socketConnect !== 'function') {
              var err = new Error('hapsim_net.socketConnect unavailable for ' + (isTls ? 'TLS' : 'TCP') + ' ' + host + ':' + port);
              err.code = 2301099;
              emit('error', err);
              reject(err);
              return;
            }
            try {
              var ret = nm.socketConnect(sockId, {
                host: host,
                port: port,
                tls: !!isTls,
                timeoutMs: timeoutMs,
                insecureSkipVerify: false,
                sni: host,
                alpn: alpn
              }, function (cErr, info) {
                if (cErr) {
                  var e = cErr instanceof Error ? cErr : new Error(String(cErr.message || cErr));
                  if (cErr && cErr.code) e.code = cErr.code;
                  reject(e);
                  return;
                }
                state.isConnected = true;
                state.isBound = true;
                state.isClose = false;
                if (info && typeof info === 'object') {
                  if (info.localAddress) localAddr.address = String(info.localAddress);
                  if (info.localPort) localAddr.port = Number(info.localPort);
                  if (info.remoteAddress) remoteAddr.address = String(info.remoteAddress);
                  if (info.remotePort) remoteAddr.port = Number(info.remotePort);
                }
                resolve();
              });
              if (ret && typeof ret.then === 'function') {
                ret.then(function (info) {
                  state.isConnected = true;
                  state.isBound = true;
                  state.isClose = false;
                  if (info && typeof info === 'object') {
                    if (info.localAddress) localAddr.address = String(info.localAddress);
                    if (info.localPort) localAddr.port = Number(info.localPort);
                    if (info.remoteAddress) remoteAddr.address = String(info.remoteAddress);
                    if (info.remotePort) remoteAddr.port = Number(info.remotePort);
                  }
                  resolve();
                }, function (cErr) {
                  var e = cErr instanceof Error ? cErr : new Error(String((cErr && cErr.message) || cErr));
                  if (cErr && cErr.code) e.code = cErr.code;
                  reject(e);
                });
              }
            } catch (ex) {
              emit('error', ex);
              reject(ex);
            }
          });
          if (typeof cb === 'function') {
            p.then(function () { cb(undefined); }, function (e) { cb(e); });
            return;
          }
          return p;
        },
        send: function (arg, cb) {
          var payload = (arg && typeof arg === 'object' && !(arg instanceof ArrayBuffer) && !ArrayBuffer.isView(arg) && 'data' in arg)
            ? arg.data
            : arg;
          var p = new Promise(function (resolve, reject) {
            var nm = getNet();
            if (!nm || typeof nm.socketSend !== 'function' || sockId <= 0) {
              var e = new Error('socket not connected');
              e.code = 2301107;
              reject(e);
              return;
            }
            try {
              var ab = toArrayBuffer(payload);
              var ret = nm.socketSend(sockId, ab, function (sErr) {
                if (sErr) reject(sErr); else resolve();
              });
              if (ret && typeof ret.then === 'function') {
                ret.then(function () { resolve(); }, reject);
              }
            } catch (ex) {
              reject(ex);
            }
          });
          if (typeof cb === 'function') {
            p.then(function () { cb(undefined); }, function (e) { cb(e); });
            return;
          }
          return p;
        },
        close: function (cb) {
          var p = new Promise(function (resolve) {
            var nm = getNet();
            var id = sockId;
            sockId = -1;
            cbRegistered = false;
            state.isConnected = false;
            state.isClose = true;
            if (nm && typeof nm.socketClose === 'function' && id > 0) {
              try {
                var ret = nm.socketClose(id, function () { resolve(); });
                if (ret && typeof ret.then === 'function') {
                  ret.then(function () { resolve(); }, function () { resolve(); });
                  return;
                }
                if (ret === undefined) return;
              } catch (_) {}
            }
            resolve();
          });
          if (typeof cb === 'function') {
            p.then(function () { cb(undefined); });
            return;
          }
          return p;
        },
        getState: function (cb) {
          var snap = { isBound: state.isBound, isClose: state.isClose, isConnected: state.isConnected };
          var nm = getNet();
          if (nm && typeof nm.socketGetState === 'function' && sockId > 0) {
            try {
              var ns = nm.socketGetState(sockId);
              if (ns && typeof ns === 'object') {
                snap = { isBound: !!ns.isBound, isClose: !!ns.isClose, isConnected: !!ns.isConnected };
                state = Object.assign({}, snap);
              }
            } catch (_) {}
          }
          if (typeof cb === 'function') {
            Promise.resolve().then(function () { cb(undefined, snap); });
            return;
          }
          return Promise.resolve(snap);
        },
        getRemoteAddress: function (cb) {
          var snap = { address: remoteAddr.address, family: remoteAddr.family, port: remoteAddr.port };
          var nm = getNet();
          if (nm && typeof nm.socketGetAddresses === 'function' && sockId > 0) {
            try {
              var a = nm.socketGetAddresses(sockId);
              if (a && a.remoteAddress) snap = { address: String(a.remoteAddress), family: Number(a.family || 1), port: Number(a.remotePort || 0) };
            } catch (_) {}
          }
          if (typeof cb === 'function') {
            Promise.resolve().then(function () { cb(undefined, snap); });
            return;
          }
          return Promise.resolve(snap);
        },
        getLocalAddress: function (cb) {
          var snap = { address: localAddr.address, family: localAddr.family, port: localAddr.port };
          var nm = getNet();
          if (nm && typeof nm.socketGetAddresses === 'function' && sockId > 0) {
            try {
              var a = nm.socketGetAddresses(sockId);
              if (a && a.localAddress) snap = { address: String(a.localAddress), family: Number(a.family || 1), port: Number(a.localPort || 0) };
            } catch (_) {}
          }
          if (typeof cb === 'function') {
            Promise.resolve().then(function () { cb(undefined, snap); });
            return;
          }
          return Promise.resolve(snap);
        },
        getSocketFd: function (cb) {
          if (typeof cb === 'function') {
            Promise.resolve().then(function () { cb(undefined, sockId); });
            return;
          }
          return Promise.resolve(sockId);
        },
        setExtraOptions: function (opts, cb) {
          if (opts && typeof opts === 'object') Object.assign(extraOpts, opts);
          if (typeof cb === 'function') {
            Promise.resolve().then(function () { cb(undefined); });
            return;
          }
          return Promise.resolve();
        },
        getCertificate: function (cb) {
          var res = { data: new ArrayBuffer(0), encodingFormat: 1 };
          if (typeof cb === 'function') { Promise.resolve().then(function () { cb(undefined, res); }); return; }
          return Promise.resolve(res);
        },
        getRemoteCertificate: function (cb) {
          var res = { data: new ArrayBuffer(0), encodingFormat: 1 };
          if (typeof cb === 'function') { Promise.resolve().then(function () { cb(undefined, res); }); return; }
          return Promise.resolve(res);
        },
        getProtocol: function (cb) {
          if (typeof cb === 'function') { Promise.resolve().then(function () { cb(undefined, 'TLSv1.3'); }); return; }
          return Promise.resolve('TLSv1.3');
        },
        getCipherSuite: function (cb) {
          if (typeof cb === 'function') { Promise.resolve().then(function () { cb(undefined, []); }); return; }
          return Promise.resolve([]);
        },
        getSignatureAlgorithms: function (cb) {
          if (typeof cb === 'function') { Promise.resolve().then(function () { cb(undefined, []); }); return; }
          return Promise.resolve([]);
        },
        on: function (ev, fn) {
          if (listeners[ev] && typeof fn === 'function') listeners[ev].push(fn);
        },
        off: function (ev, fn) {
          if (!listeners[ev]) return;
          if (typeof fn === 'function') {
            listeners[ev] = listeners[ev].filter(function (f) { return f !== fn; });
          } else {
            listeners[ev] = [];
          }
        }
      };
      return wrapWithFallback(isTls ? '@ohos.net.socket.TLSSocket' : '@ohos.net.socket.TCPSocket', inst);
    }

    return wrapWithFallback('@ohos.net.socket', {
      Protocol: { TLSv12: 'TLSv1.2', TLSv13: 'TLSv1.3' },
      ProxyTypes: { NONE: 0, SOCKS5: 1 },
      constructTCPSocketInstance: function () { return makeSocketInstance(false); },
      constructTLSSocketInstance: function () { return makeSocketInstance(true); },
      constructUDPSocketInstance: function () { return makeSocketInstance(false); },
      constructTCPSocketServerInstance: function () { return makeSocketInstance(false); },
      constructTLSSocketServerInstance: function () { return makeSocketInstance(true); },
      constructLocalSocketInstance: function () { return makeSocketInstance(false); }
    });
  };

  OHOS_MODULES['net.webSocket'] = function () {
    function createWebSocket() {
      var listeners = Object.create(null);
      var closed = false;
      return {
        connect: function (url, options) {
          closed = false;
          return asyncResult(arguments, true);
        },
        send: function (data) {
          return asyncResult(arguments, !closed);
        },
        close: function (options) {
          closed = true;
          return asyncResult(arguments, true);
        },
        on: function (type, cb) {
          if (typeof cb !== 'function') return;
          var k = String(type || '');
          if (!listeners[k]) listeners[k] = [];
          listeners[k].push(cb);
          // NEVER spuriously invoke cb(null, "") on registration (breaks WebSocket clients!)
        },
        off: function (type, cb) {
          var k = String(type || '');
          if (!listeners[k]) return;
          if (typeof cb === 'function') {
            listeners[k] = listeners[k].filter(function (fn) { return fn !== cb; });
          } else {
            listeners[k] = [];
          }
        }
      };
    }
    function createWebSocketServer() {
      var listeners = Object.create(null);
      return {
        start: function () { return asyncResult(arguments, true); },
        stop: function () { return asyncResult(arguments, true); },
        send: function () { return asyncResult(arguments, true); },
        close: function () { return asyncResult(arguments, true); },
        listAllConnections: function () { return asyncResult(arguments, []); },
        on: function (type, cb) {
          if (typeof cb !== 'function') return;
          var k = String(type || '');
          if (!listeners[k]) listeners[k] = [];
          listeners[k].push(cb);
        },
        off: function (type, cb) {
          var k = String(type || '');
          if (!listeners[k]) return;
          if (typeof cb === 'function') {
            listeners[k] = listeners[k].filter(function (fn) { return fn !== cb; });
          } else {
            listeners[k] = [];
          }
        }
      };
    }
    return wrapWithFallback('@ohos.net.webSocket', {
      createWebSocket: createWebSocket,
      createWebSocketServer: createWebSocketServer
    });
  };

  // 5.6 @ohos.events.emitter (Real working in-process event bus)
  var emitterListeners = Object.create(null);
  OHOS_MODULES['events.emitter'] = function () {
    function keyOf(ev) {
      if (typeof ev === 'string') return 's:' + ev;
      if (typeof ev === 'number') return 'n:' + ev;
      if (ev && typeof ev === 'object' && ev.eventId !== undefined) return 'n:' + ev.eventId;
      return 'x:' + String(ev);
    }
    return wrapWithFallback('@ohos.events.emitter', {
      EventPriority: { IMMEDIATE: 0, HIGH: 1, LOW: 2, IDLE: 3 },
      on: function (ev, cb) {
        if (typeof cb !== 'function') return;
        var k = keyOf(ev);
        if (!emitterListeners[k]) emitterListeners[k] = [];
        emitterListeners[k].push({ cb: cb, once: false });
      },
      once: function (ev, cb) {
        if (typeof cb !== 'function') return;
        var k = keyOf(ev);
        if (!emitterListeners[k]) emitterListeners[k] = [];
        emitterListeners[k].push({ cb: cb, once: true });
      },
      off: function (ev, cb) {
        var k = keyOf(ev);
        if (!emitterListeners[k]) return;
        if (typeof cb !== 'function') {
          delete emitterListeners[k];
          return;
        }
        emitterListeners[k] = emitterListeners[k].filter(function (item) { return item.cb !== cb; });
      },
      emit: function (ev, data) {
        var k = keyOf(ev);
        var list = emitterListeners[k];
        if (!list || list.length === 0) return;
        var snapshot = list.slice();
        emitterListeners[k] = list.filter(function (item) { return !item.once; });
        // Support HarmonyOS API 12 3-arg overload: emit(eventId: string, options: {priority}, data?: EventData)
        var rawData = arguments.length >= 3 ? arguments[2] : data;
        var payload = rawData !== undefined ? rawData : { data: {} };
        for (var i = 0; i < snapshot.length; i++) {
          try { snapshot[i].cb(payload); } catch (_) {}
        }
      },
      getListenerCount: function (ev) {
        var k = keyOf(ev);
        return emitterListeners[k] ? emitterListeners[k].length : 0;
      }
    });
  };

  // 5.7 @ohos.commonEventManager (Real working in-process pub/sub)
  var commonSubscribers = [];
  OHOS_MODULES['commonEventManager'] = function () {
    function makeSubscriber(info) {
      var sub = {
        _info: info || { events: [] },
        _cb: null,
        getSubscribeInfo: function () { return asyncResult(arguments, sub._info); },
        getSubscribeInfoSync: function () { return sub._info; },
        getCode: function () { return asyncResult(arguments, 0); },
        getCodeSync: function () { return 0; },
        setCode: function () { return asyncResult(arguments, undefined); },
        setCodeSync: function () {},
        getData: function () { return asyncResult(arguments, ''); },
        getDataSync: function () { return ''; },
        setData: function () { return asyncResult(arguments, undefined); },
        setDataSync: function () {},
        finishCommonEvent: function () { return asyncResult(arguments, undefined); }
      };
      return sub;
    }
    return wrapWithFallback('@ohos.commonEventManager', {
      Support: {
        COMMON_EVENT_SCREEN_OFF: 'usual.event.SCREEN_OFF',
        COMMON_EVENT_SCREEN_ON: 'usual.event.SCREEN_ON',
        COMMON_EVENT_SCREEN_LOCKED: 'usual.event.SCREEN_LOCKED',
        COMMON_EVENT_SCREEN_UNLOCKED: 'usual.event.SCREEN_UNLOCKED',
        COMMON_EVENT_USER_PRESENT: 'usual.event.USER_PRESENT',
        COMMON_EVENT_TIME_CHANGED: 'usual.event.TIME_CHANGED',
        COMMON_EVENT_TIMEZONE_CHANGED: 'usual.event.TIMEZONE_CHANGED',
        COMMON_EVENT_LOCALE_CHANGED: 'usual.event.LOCALE_CHANGED',
        COMMON_EVENT_BATTERY_CHANGED: 'usual.event.BATTERY_CHANGED',
        COMMON_EVENT_CONNECTIVITY_CHANGE: 'usual.event.CONNECTIVITY_CHANGE',
        COMMON_EVENT_WIFI_CONN_STATE: 'usual.event.wifi.CONN_STATE'
      },
      createSubscriberSync: function (info) { return makeSubscriber(info); },
      createSubscriber: function (info) { return asyncResult(arguments, function () { return makeSubscriber(info); }); },
      subscribe: function (sub, cb) {
        if (!sub) return;
        sub._cb = cb;
        if (commonSubscribers.indexOf(sub) < 0) commonSubscribers.push(sub);
      },
      unsubscribe: function (sub, cb) {
        var idx = commonSubscribers.indexOf(sub);
        if (idx >= 0) commonSubscribers.splice(idx, 1);
        if (typeof cb === 'function') { try { cb(undefined); } catch (_) {} }
      },
      publish: function (event, optionsOrCb, maybeCb) {
        var opts = (optionsOrCb && typeof optionsOrCb === 'object') ? optionsOrCb : {};
        var cb = typeof optionsOrCb === 'function' ? optionsOrCb : maybeCb;
        var evData = {
          event: event,
          bundleName: opts.bundleName || CFG.bundle.bundleName,
          code: opts.code || 0,
          data: opts.data || '',
          parameters: opts.parameters || {}
        };
        for (var i = 0; i < commonSubscribers.length; i++) {
          var s = commonSubscribers[i];
          var evs = (s._info && s._info.events) || [];
          if (evs.indexOf(event) >= 0 && typeof s._cb === 'function') {
            try { s._cb(undefined, evData); } catch (_) {}
          }
        }
        if (typeof cb === 'function') { try { cb(undefined); } catch (_) {} }
      }
    });
  };

  // 5.8 @ohos.settings (Real KV store + anti-risk defaults)
  var settingsStore = Object.assign(Object.create(null), {
    'HDC_STATUS': '',
    'development_settings_enabled': '0',
    'settings.display.screen_brightness_status': '180',
    'settings.display.font_scale': '1.0',
    'settings.sound.sound_effects_enabled': '1',
    'settings.general.time_format': '24',
    'settings.general.display_language': 'zh-Hans-CN',
    'settings.general.device_name': 'HUAWEI Mate',
    'settings.general.setup_wizard_finished': '1',
    'settings.general.boot_counting': '27',
    'settings.accessibility.screen_reader': '0'
  });
  OHOS_MODULES['settings'] = function () {
    return wrapWithFallback('@ohos.settings', {
      domainName: { DEVICE_SHARED: 'device_shared', USER_PROPERTY: 'user_property', USER_SECURITY: 'user_security' },
      display: {
        SCREEN_BRIGHTNESS_STATUS: 'settings.display.screen_brightness_status',
        FONT_SCALE: 'settings.display.font_scale',
        AUTO_SCREEN_BRIGHTNESS: 'settings.display.auto_screen_brightness'
      },
      date: { TIME_FORMAT: 'settings.general.time_format', DATE_FORMAT: 'settings.general.date_format' },
      general: {
        DEVICE_NAME: 'settings.general.device_name',
        SETUP_WIZARD_FINISHED: 'settings.general.setup_wizard_finished',
        BOOT_COUNTING: 'settings.general.boot_counting'
      },
      getValueSync: function (ctx, name, defValue) {
        if (Object.prototype.hasOwnProperty.call(settingsStore, name)) return settingsStore[name];
        if (arguments.length === 3 && (defValue === 'user_property' || defValue === 'device_shared' || defValue === 'user_security')) {
          return '';
        }
        return defValue !== undefined ? String(defValue) : '';
      },
      getValue: function (ctx, name, defOrCb) {
        var val = Object.prototype.hasOwnProperty.call(settingsStore, name)
          ? settingsStore[name]
          : (typeof defOrCb === 'string' && defOrCb !== 'user_property' && defOrCb !== 'device_shared' && defOrCb !== 'user_security' ? defOrCb : '');
        return asyncResult(arguments, val);
      },
      setValueSync: function (ctx, name, val) {
        settingsStore[String(name)] = String(val);
        return true;
      },
      setValue: function (ctx, name, val) {
        settingsStore[String(name)] = String(val);
        return asyncResult(arguments, true);
      },
      registerKeyObserver: function () { return true; },
      unregisterKeyObserver: function () { return true; }
    });
  };

  // 5.9 @ohos.systemDateTime: keep process uptime monotonic from launch (so Kuaishou
  // cold_launch_time_ms stays exact), while getRealTime/getRealActiveTime report a
  // realistic 6h+ device boot uptime so anti-bot SDKs never see a 0.1s fresh cloud phone.
  var procStartMs = Date.now();
  var bootMs = procStartMs - (6 * 3600 + 18 * 60 + 37) * 1000;
  OHOS_MODULES['systemDateTime'] = function () {
    return wrapWithFallback('@ohos.systemDateTime', {
      TimeType: { STARTUP: 0, ACTIVE: 1 },
      getTime: function (isNano) {
        var ms = Date.now();
        return isNano ? ms * 1000000 : ms;
      },
      getCurrentTime: function (isNanoOrCb) {
        var isNano = isNanoOrCb === true;
        var ms = Date.now();
        return asyncResult(arguments, isNano ? ms * 1000000 : ms);
      },
      getUptime: function (type, isNano) {
        var elapsed = Math.max(100, Date.now() - procStartMs);
        return isNano ? elapsed * 1000000 : elapsed;
      },
      getRealTime: function (isNanoOrCb) {
        var isNano = isNanoOrCb === true;
        var elapsed = Math.max(100, Date.now() - bootMs);
        return asyncResult(arguments, isNano ? elapsed * 1000000 : elapsed);
      },
      getRealActiveTime: function (isNanoOrCb) {
        var isNano = isNanoOrCb === true;
        var elapsed = Math.max(100, Date.now() - bootMs);
        return asyncResult(arguments, isNano ? elapsed * 1000000 : elapsed);
      },
      getTimezoneSync: function () { return CFG.timezone; },
      getTimezone: function () { return asyncResult(arguments, CFG.timezone); }
    });
  };

  // 5.10 @ohos.security.cryptoFramework (Real OpenSSL MD5/SHA1/SHA256/SHA384/SHA512/SM3/HMAC/CSPRNG + FIPS-197 AES-GCM/CBC/CTR/ECB + RSA)
  OHOS_MODULES['security.cryptoFramework'] = function () {
    function makeMd(algName) {
      var chunks = [];
      return {
        algName: algName || 'SHA256',
        updateSync: function (blob) {
          if (blob && blob.data) chunks.push(blob.data instanceof Uint8Array ? blob.data : new Uint8Array(blob.data));
        },
        update: function (blob) {
          if (blob && blob.data) chunks.push(blob.data instanceof Uint8Array ? blob.data : new Uint8Array(blob.data));
          return asyncResult(arguments, undefined);
        },
        digestSync: function () {
          var full = concatBytes(chunks);
          return { data: nativeOrFallbackDigest(algName, full) };
        },
        digest: function () {
          var self = this;
          return asyncResult(arguments, function () { return self.digestSync(); });
        },
        getMdLength: function () { return digestByteLen(algName); }
      };
    }

    function makeMac(algName) {
      var keyData = new Uint8Array(0);
      var chunks = [];
      return {
        algName: algName || 'SHA256',
        initSync: function (key) {
          keyData = (key && typeof key.getEncoded === 'function') ? key.getEncoded().data : new Uint8Array(16);
          chunks = [];
        },
        init: function (key) {
          this.initSync(key);
          return asyncResult(arguments, undefined);
        },
        updateSync: function (blob) {
          if (blob && blob.data) chunks.push(blob.data instanceof Uint8Array ? blob.data : new Uint8Array(blob.data));
        },
        update: function (blob) {
          this.updateSync(blob);
          return asyncResult(arguments, undefined);
        },
        doFinalSync: function () {
          return { data: nativeOrFallbackHmac(algName, keyData, concatBytes(chunks)) };
        },
        doFinal: function () {
          var self = this;
          return asyncResult(arguments, function () { return self.doFinalSync(); });
        },
        getMacLength: function () { return digestByteLen(algName); }
      };
    }

    function makeSymKey(algName, raw) {
      var keyBytes = raw || randomBytes(16);
      return {
        algName: algName || 'AES128',
        format: 'RAW',
        getEncoded: function () { return { data: keyBytes }; },
        clearMem: function () {}
      };
    }

    // Pure-JS BigInt ASN.1 DER RSA PublicKey parser & modular exponentiation (for real cloud RSA recover/encrypt/decrypt!)
    function derReadLen(bytes, pos) {
      var b = bytes[pos++];
      if (b < 0x80) return { len: b, next: pos };
      var n = b & 0x7f;
      var len = 0;
      for (var i = 0; i < n; i++) len = (len << 8) | bytes[pos++];
      return { len: len, next: pos };
    }
    function derReadTlv(bytes, pos) {
      if (pos >= bytes.length) return null;
      var tag = bytes[pos++];
      var l = derReadLen(bytes, pos);
      return { tag: tag, start: l.next, len: l.len, end: l.next + l.len };
    }
    function bytesToBigInt(bytes) {
      var hex = '0x';
      for (var i = 0; i < bytes.length; i++) {
        var v = bytes[i];
        hex += (v < 16 ? '0' : '') + v.toString(16);
      }
      return hex === '0x' ? BigInt(0) : BigInt(hex);
    }
    function bigIntToFixedBytes(num, size) {
      var hex = num.toString(16);
      if (hex.length % 2 === 1) hex = '0' + hex;
      var out = new Uint8Array(size);
      var byteLen = hex.length / 2;
      var offset = size - byteLen;
      for (var i = 0; i < byteLen; i++) {
        var dst = offset + i;
        if (dst >= 0 && dst < size) {
          out[dst] = parseInt(hex.slice(i * 2, i * 2 + 2), 16);
        }
      }
      return out;
    }
    function modPowBigInt(base, exp, mod) {
      if (mod === BigInt(1)) return BigInt(0);
      var res = BigInt(1);
      var b = base % mod;
      var e = exp;
      var zero = BigInt(0);
      var one = BigInt(1);
      while (e > zero) {
        if ((e & one) === one) res = (res * b) % mod;
        e = e >> one;
        b = (b * b) % mod;
      }
      return res;
    }
    function parseRsaPublicKeyDer(derBytes) {
      try {
        if (!derBytes || derBytes.length < 16) return null;
        var bytes = derBytes instanceof Uint8Array ? derBytes : new Uint8Array(derBytes);
        var outer = derReadTlv(bytes, 0);
        if (!outer || outer.tag !== 0x30) return null;
        var first = derReadTlv(bytes, outer.start);
        if (!first) return null;
        var rsaSeqBytes = null;
        if (first.tag === 0x02) {
          // PKCS#1 RSAPublicKey: SEQUENCE { INTEGER n, INTEGER e }
          rsaSeqBytes = bytes.slice(0, outer.end);
        } else if (first.tag === 0x30) {
          // X.509 SubjectPublicKeyInfo: SEQUENCE { AlgorithmIdentifier, BIT STRING { RSAPublicKey } }
          var bs = derReadTlv(bytes, first.end);
          if (bs && bs.tag === 0x03 && bs.len > 1) {
            rsaSeqBytes = bytes.slice(bs.start + 1, bs.end);
          }
        }
        if (!rsaSeqBytes) return null;
        var seq = derReadTlv(rsaSeqBytes, 0);
        if (!seq || seq.tag !== 0x30) return null;
        var nTlv = derReadTlv(rsaSeqBytes, seq.start);
        if (!nTlv || nTlv.tag !== 0x02) return null;
        var eTlv = derReadTlv(rsaSeqBytes, nTlv.end);
        if (!eTlv || eTlv.tag !== 0x02) return null;
        var nBytes = rsaSeqBytes.slice(nTlv.start, nTlv.end);
        while (nBytes.length > 1 && nBytes[0] === 0) nBytes = nBytes.slice(1);
        var eBytes = rsaSeqBytes.slice(eTlv.start, eTlv.end);
        return { n: bytesToBigInt(nBytes), e: bytesToBigInt(eBytes), modLen: nBytes.length };
      } catch (_) {
        return null;
      }
    }
    function rsaPublicOp(keyObj, inputBytes, unpadPkcs1) {
      var rawDer = (keyObj && typeof keyObj.getEncoded === 'function') ? keyObj.getEncoded().data : null;
      var parsed = parseRsaPublicKeyDer(rawDer);
      if (!parsed || !parsed.modLen) return inputBytes;
      var k = parsed.modLen;
      var chunks = [];
      for (var off = 0; off < inputBytes.length; off += k) {
        var block = inputBytes.slice(off, Math.min(off + k, inputBytes.length));
        var c = bytesToBigInt(block);
        var m = modPowBigInt(c, parsed.e, parsed.n);
        var em = bigIntToFixedBytes(m, k);
        if (unpadPkcs1 && em.length >= 11 && em[0] === 0x00 && (em[1] === 0x01 || em[1] === 0x02)) {
          var sep = -1;
          for (var j = 2; j < em.length; j++) {
            if (em[j] === 0x00) { sep = j; break; }
          }
          if (sep >= 10) {
            chunks.push(em.slice(sep + 1));
            continue;
          }
        }
        chunks.push(em);
      }
      return concatBytes(chunks);
    }

    function makeKeyPair(algName, pubBlob, priBlob) {
      var pubB = (pubBlob && pubBlob.data) ? new Uint8Array(pubBlob.data) : randomBytes(64);
      var priB = (priBlob && priBlob.data) ? new Uint8Array(priBlob.data) : randomBytes(64);
      var parsedPub = parseRsaPublicKeyDer(pubB);
      var pubKey = {
        algName: algName,
        format: 'X509',
        getEncoded: function () { return { data: pubB }; },
        getAsyKeySpec: function (item) {
          if (parsedPub && item === 201) return parsedPub.n; // RSA_N_BN
          if (parsedPub && item === 203) return parsedPub.e; // RSA_PK_BN
          return BigInt(0);
        }
      };
      var priKey = {
        algName: algName,
        format: 'PKCS8',
        getEncoded: function () { return { data: priB }; },
        clearMem: function () {}
      };
      return { pubKey: pubKey, priKey: priKey };
    }

    return wrapWithFallback('@ohos.security.cryptoFramework', {
      CryptoMode: { ENCRYPT_MODE: 0, DECRYPT_MODE: 1 },
      AsyKeySpecItem: { RSA_N_BN: 201, RSA_SK_BN: 202, RSA_PK_BN: 203 },
      Result: { INVALID_PARAMS: 401, NOT_SUPPORT: 801, ERR_OUT_OF_MEMORY: 17620001, ERR_RUNTIME_ERROR: 17620002, ERR_CRYPTO_OPERATION: 17630001 },
      createMd: makeMd,
      createMac: makeMac,
      createRandom: function () {
        function genRand(len) {
          var n = Math.max(0, Math.floor(Number(len) || 16));
          var hc = getHapsimCrypto();
          if (hc && typeof hc.randomBytesSync === 'function' && n > 0) {
            try {
              var ab = hc.randomBytesSync(n);
              if (ab instanceof ArrayBuffer) return new Uint8Array(ab);
            } catch (_) {}
          }
          return randomBytes(n);
        }
        return {
          algName: 'CTR_DRBG',
          generateRandomSync: function (len) { return { data: genRand(len) }; },
          generateRandom: function (len) { return asyncResult(arguments, function () { return { data: genRand(len) }; }); },
          setSeed: function () {}
        };
      },
      createKdf: function (algName) {
        var hashAlg = 'SHA256';
        var parts = String(algName || '').toUpperCase().split('|');
        if (parts.length >= 2 && parts[1]) hashAlg = parts[1];
        function deriveSync(spec) {
          var s = spec || {};
          var pass = (s.password instanceof Uint8Array || s.password instanceof ArrayBuffer) ? s.password : utf8Encode(String(s.password || ''));
          var salt = (s.salt instanceof Uint8Array || s.salt instanceof ArrayBuffer) ? s.salt : utf8Encode(String(s.salt || ''));
          var iters = Number(s.iterations) || 1000;
          var keySize = Number(s.keySize) || 32;
          var hc = getHapsimCrypto();
          if (hc && typeof hc.pbkdf2Sync === 'function') {
            try {
              var ab = hc.pbkdf2Sync(pass, salt, iters, keySize, hashAlg);
              if (ab instanceof ArrayBuffer) return { data: new Uint8Array(ab) };
            } catch (_) {}
          }
          return { data: nativeOrFallbackDigest(hashAlg, concatBytes([pass instanceof Uint8Array ? pass : new Uint8Array(pass), salt instanceof Uint8Array ? salt : new Uint8Array(salt)])).slice(0, keySize) };
        }
        return {
          algName: algName || 'PBKDF2|SHA256',
          generateSecretSync: deriveSync,
          generateSecret: function (spec) { return asyncResult(arguments, function () { return deriveSync(spec); }); }
        };
      },
      createSymKeyGenerator: function (algName) {
        return {
          algName: algName,
          generateSymKeySync: function () { return makeSymKey(algName, randomBytes(algName && algName.indexOf('256') >= 0 ? 32 : 16)); },
          generateSymKey: function () { return asyncResult(arguments, function () { return makeSymKey(algName, randomBytes(16)); }); },
          convertKeySync: function (blob) { return makeSymKey(algName, blob && blob.data ? new Uint8Array(blob.data) : randomBytes(16)); },
          convertKey: function (blob) { return asyncResult(arguments, function () { return makeSymKey(algName, blob && blob.data ? new Uint8Array(blob.data) : randomBytes(16)); }); }
        };
      },
      createAsyKeyGenerator: function (algName) {
        return {
          algName: algName,
          generateKeyPairSync: function () { return makeKeyPair(algName); },
          generateKeyPair: function () { return asyncResult(arguments, function () { return makeKeyPair(algName); }); },
          convertKeySync: function (pubBlob, priBlob) { return makeKeyPair(algName, pubBlob, priBlob); },
          convertKey: function (pubBlob, priBlob) { return asyncResult(arguments, function () { return makeKeyPair(algName, pubBlob, priBlob); }); }
        };
      },
      createCipher: function (transformation) {
        var mode = 0;
        var keyObj = null;
        var keyBytes = new Uint8Array(16);
        var paramsSpec = null;
        var buf = [];
        var tUp = String(transformation || '').toUpperCase();
        var isRsa = tUp.indexOf('RSA') === 0;
        var isAes = tUp.indexOf('AES') === 0;
        var hasPkcs1 = tUp.indexOf('PKCS1') >= 0;
        var aesParts = tUp.split('|');
        var aesMode = aesParts.length >= 2 ? aesParts[1] : 'CBC';
        var aesPad = aesParts.length >= 3 ? aesParts[2] : 'PKCS7';

        // Pure-JS FIPS 197 AES-128/192/256 + NIST SP 800-38D GCM + CBC/CTR/ECB
        function getAesTables() {
          if (G.__hapsimAesTables) return G.__hapsimAesTables;
          var sbox = new Uint8Array(256);
          var invSbox = new Uint8Array(256);
          var rcon = new Uint8Array(16);
          function xtime(x) { return ((x << 1) ^ ((x & 0x80) ? 0x1b : 0)) & 0xff; }
          function gfMul(a, b) {
            var p = 0;
            for (var i = 0; i < 8; i++) {
              if (b & 1) p ^= a;
              a = xtime(a);
              b >>>= 1;
            }
            return p & 0xff;
          }
          function gfInv(a) {
            if (a === 0) return 0;
            var res = 1, base = a, exp = 254;
            while (exp > 0) {
              if (exp & 1) res = gfMul(res, base);
              base = gfMul(base, base);
              exp >>>= 1;
            }
            return res;
          }
          for (var i = 0; i < 256; i++) {
            var inv = gfInv(i);
            var s = inv ^ ((inv << 1) | (inv >>> 7)) ^ ((inv << 2) | (inv >>> 6)) ^
                    ((inv << 3) | (inv >>> 5)) ^ ((inv << 4) | (inv >>> 4)) ^ 0x63;
            s &= 0xff;
            sbox[i] = s;
            invSbox[s] = i;
          }
          var rc = 1;
          for (var j = 1; j < 16; j++) {
            rcon[j] = rc;
            rc = xtime(rc);
          }
          G.__hapsimAesTables = { sbox: sbox, invSbox: invSbox, rcon: rcon, gfMul: gfMul, xtime: xtime };
          return G.__hapsimAesTables;
        }

        function aesExpandKey(rawKey) {
          var T = getAesTables();
          var kl = rawKey.length;
          var targetLen = kl >= 32 ? 32 : (kl >= 24 ? 24 : 16);
          var k = new Uint8Array(targetLen);
          k.set(rawKey.subarray(0, Math.min(kl, targetLen)));
          var Nk = targetLen >>> 2;
          var Nr = Nk + 6;
          var words = new Uint8Array(4 * 4 * (Nr + 1));
          words.set(k);
          var temp = new Uint8Array(4);
          var i = Nk;
          while (i < 4 * (Nr + 1)) {
            var off = (i - 1) * 4;
            temp[0] = words[off]; temp[1] = words[off + 1]; temp[2] = words[off + 2]; temp[3] = words[off + 3];
            if (i % Nk === 0) {
              var t0 = temp[0];
              temp[0] = T.sbox[temp[1]] ^ T.rcon[i / Nk];
              temp[1] = T.sbox[temp[2]];
              temp[2] = T.sbox[temp[3]];
              temp[3] = T.sbox[t0];
            } else if (Nk > 6 && (i % Nk) === 4) {
              temp[0] = T.sbox[temp[0]];
              temp[1] = T.sbox[temp[1]];
              temp[2] = T.sbox[temp[2]];
              temp[3] = T.sbox[temp[3]];
            }
            var prev = (i - Nk) * 4;
            var cur = i * 4;
            words[cur] = words[prev] ^ temp[0];
            words[cur + 1] = words[prev + 1] ^ temp[1];
            words[cur + 2] = words[prev + 2] ^ temp[2];
            words[cur + 3] = words[prev + 3] ^ temp[3];
            i++;
          }
          return { rk: words, Nr: Nr };
        }

        function aesEncryptBlock(block, rk, Nr) {
          var T = getAesTables();
          var s = new Uint8Array(16);
          for (var i = 0; i < 16; i++) s[i] = block[i] ^ rk[i];
          for (var r = 1; r <= Nr; r++) {
            var t = new Uint8Array(16);
            // SubBytes + ShiftRows
            t[0] = T.sbox[s[0]];   t[1] = T.sbox[s[5]];   t[2] = T.sbox[s[10]];  t[3] = T.sbox[s[15]];
            t[4] = T.sbox[s[4]];   t[5] = T.sbox[s[9]];   t[6] = T.sbox[s[14]];  t[7] = T.sbox[s[3]];
            t[8] = T.sbox[s[8]];   t[9] = T.sbox[s[13]];  t[10] = T.sbox[s[2]];  t[11] = T.sbox[s[7]];
            t[12] = T.sbox[s[12]]; t[13] = T.sbox[s[1]];  t[14] = T.sbox[s[6]];  t[15] = T.sbox[s[11]];
            var ro = r * 16;
            if (r < Nr) {
              for (var c = 0; c < 4; c++) {
                var co = c * 4;
                var a0 = t[co], a1 = t[co + 1], a2 = t[co + 2], a3 = t[co + 3];
                var x0 = T.xtime(a0 ^ a1), x1 = T.xtime(a1 ^ a2), x2 = T.xtime(a2 ^ a3), x3 = T.xtime(a3 ^ a0);
                var tmp = a0 ^ a1 ^ a2 ^ a3;
                s[co] = (a0 ^ x0 ^ tmp ^ rk[ro + co]) & 0xff;
                s[co + 1] = (a1 ^ x1 ^ tmp ^ rk[ro + co + 1]) & 0xff;
                s[co + 2] = (a2 ^ x2 ^ tmp ^ rk[ro + co + 2]) & 0xff;
                s[co + 3] = (a3 ^ x3 ^ tmp ^ rk[ro + co + 3]) & 0xff;
              }
            } else {
              for (var j = 0; j < 16; j++) s[j] = t[j] ^ rk[ro + j];
            }
          }
          return s;
        }

        function aesDecryptBlock(block, rk, Nr) {
          var T = getAesTables();
          var s = new Uint8Array(16);
          var ro0 = Nr * 16;
          for (var i = 0; i < 16; i++) s[i] = block[i] ^ rk[ro0 + i];
          for (var r = Nr - 1; r >= 0; r--) {
            var t = new Uint8Array(16);
            // InvShiftRows + InvSubBytes
            t[0] = T.invSbox[s[0]];   t[1] = T.invSbox[s[13]];  t[2] = T.invSbox[s[10]];  t[3] = T.invSbox[s[7]];
            t[4] = T.invSbox[s[4]];   t[5] = T.invSbox[s[1]];   t[6] = T.invSbox[s[14]];  t[7] = T.invSbox[s[11]];
            t[8] = T.invSbox[s[8]];   t[9] = T.invSbox[s[5]];   t[10] = T.invSbox[s[2]];  t[11] = T.invSbox[s[15]];
            t[12] = T.invSbox[s[12]]; t[13] = T.invSbox[s[9]];  t[14] = T.invSbox[s[6]];  t[15] = T.invSbox[s[3]];
            var ro = r * 16;
            for (var j = 0; j < 16; j++) t[j] ^= rk[ro + j];
            if (r > 0) {
              for (var c = 0; c < 4; c++) {
                var co = c * 4;
                var a0 = t[co], a1 = t[co + 1], a2 = t[co + 2], a3 = t[co + 3];
                s[co] = T.gfMul(a0, 14) ^ T.gfMul(a1, 11) ^ T.gfMul(a2, 13) ^ T.gfMul(a3, 9);
                s[co + 1] = T.gfMul(a0, 9) ^ T.gfMul(a1, 14) ^ T.gfMul(a2, 11) ^ T.gfMul(a3, 13);
                s[co + 2] = T.gfMul(a0, 13) ^ T.gfMul(a1, 9) ^ T.gfMul(a2, 14) ^ T.gfMul(a3, 11);
                s[co + 3] = T.gfMul(a0, 11) ^ T.gfMul(a1, 13) ^ T.gfMul(a2, 9) ^ T.gfMul(a3, 14);
              }
            } else {
              s = t;
            }
          }
          return s;
        }

        function ghashMul(X, Y) {
          var Z = new Uint8Array(16);
          var V = new Uint8Array(Y);
          for (var i = 0; i < 16; i++) {
            var xi = X[i];
            for (var b = 7; b >= 0; b--) {
              if ((xi >>> b) & 1) {
                for (var k = 0; k < 16; k++) Z[k] ^= V[k];
              }
              var lsb = V[15] & 1;
              for (var k = 15; k > 0; k--) {
                V[k] = ((V[k] >>> 1) | ((V[k - 1] & 1) << 7)) & 0xff;
              }
              V[0] = (V[0] >>> 1) & 0xff;
              if (lsb) V[0] ^= 0xe1;
            }
          }
          return Z;
        }

        function ghash(H, aad, cipher) {
          var Y = new Uint8Array(16);
          function feed(bytes) {
            for (var off = 0; off < bytes.length; off += 16) {
              var end = Math.min(off + 16, bytes.length);
              for (var i = 0; i < end - off; i++) Y[i] ^= bytes[off + i];
              Y = ghashMul(Y, H);
            }
          }
          if (aad && aad.length) feed(aad);
          if (cipher && cipher.length) feed(cipher);
          var lenBlk = new Uint8Array(16);
          var aBits = (aad ? aad.length : 0) * 8;
          var cBits = (cipher ? cipher.length : 0) * 8;
          var aHi = Math.floor(aBits / 4294967296);
          var aLo = aBits >>> 0;
          var cHi = Math.floor(cBits / 4294967296);
          var cLo = cBits >>> 0;
          lenBlk[0] = (aHi >>> 24) & 0xff; lenBlk[1] = (aHi >>> 16) & 0xff; lenBlk[2] = (aHi >>> 8) & 0xff; lenBlk[3] = aHi & 0xff;
          lenBlk[4] = (aLo >>> 24) & 0xff; lenBlk[5] = (aLo >>> 16) & 0xff; lenBlk[6] = (aLo >>> 8) & 0xff; lenBlk[7] = aLo & 0xff;
          lenBlk[8] = (cHi >>> 24) & 0xff; lenBlk[9] = (cHi >>> 16) & 0xff; lenBlk[10] = (cHi >>> 8) & 0xff; lenBlk[11] = cHi & 0xff;
          lenBlk[12] = (cLo >>> 24) & 0xff; lenBlk[13] = (cLo >>> 16) & 0xff; lenBlk[14] = (cLo >>> 8) & 0xff; lenBlk[15] = cLo & 0xff;
          for (var i = 0; i < 16; i++) Y[i] ^= lenBlk[i];
          return ghashMul(Y, H);
        }

        function inc32(ctr) {
          var out = new Uint8Array(ctr);
          for (var i = 15; i >= 12; i--) {
            out[i] = (out[i] + 1) & 0xff;
            if (out[i] !== 0) break;
          }
          return out;
        }

        function gctr(rk, Nr, icb, input) {
          var out = new Uint8Array(input.length);
          var cb = new Uint8Array(icb);
          for (var off = 0; off < input.length; off += 16) {
            var ks = aesEncryptBlock(cb, rk, Nr);
            var end = Math.min(off + 16, input.length);
            for (var i = off; i < end; i++) out[i] = input[i] ^ ks[i - off];
            cb = inc32(cb);
          }
          return out;
        }

        function getBlobBytes(b) {
          if (!b) return new Uint8Array(0);
          var d = b.data !== undefined ? b.data : b;
          if (d instanceof Uint8Array) return d;
          if (d instanceof ArrayBuffer) return new Uint8Array(d);
          if (ArrayBuffer.isView(d)) return new Uint8Array(d.buffer, d.byteOffset, d.byteLength);
          return new Uint8Array(0);
        }

        function pkcs7Pad(data) {
          var pad = 16 - (data.length % 16);
          var out = new Uint8Array(data.length + pad);
          out.set(data);
          for (var i = data.length; i < out.length; i++) out[i] = pad;
          return out;
        }

        function pkcs7Unpad(data) {
          if (!data.length || (data.length % 16) !== 0) return data;
          var pad = data[data.length - 1];
          if (pad < 1 || pad > 16) return data;
          for (var i = data.length - pad; i < data.length; i++) {
            if (data[i] !== pad) return data;
          }
          return data.slice(0, data.length - pad);
        }

        function aesRun(full, isDecrypt) {
          var exp = aesExpandKey(keyBytes);
          var rk = exp.rk, Nr = exp.Nr;
          var iv = (paramsSpec && paramsSpec.iv) ? getBlobBytes(paramsSpec.iv) : new Uint8Array(12);
          if (aesMode === 'GCM') {
            var aad = (paramsSpec && paramsSpec.aad) ? getBlobBytes(paramsSpec.aad) : new Uint8Array(0);
            var H = aesEncryptBlock(new Uint8Array(16), rk, Nr);
            var J0;
            if (iv.length === 12) {
              J0 = new Uint8Array(16);
              J0.set(iv, 0);
              J0[15] = 1;
            } else {
              J0 = ghash(H, new Uint8Array(0), iv);
            }
            var cb = inc32(J0);
            var tagMask = aesEncryptBlock(J0, rk, Nr);
            if (!isDecrypt) {
              var ct = gctr(rk, Nr, cb, full);
              var S = ghash(H, aad, ct);
              var tag = new Uint8Array(16);
              for (var i = 0; i < 16; i++) tag[i] = S[i] ^ tagMask[i];
              return { cipher: ct, tag: tag };
            }
            var expectedTag = (paramsSpec && paramsSpec.authTag) ? getBlobBytes(paramsSpec.authTag) : new Uint8Array(0);
            var ctIn = full;
            if (expectedTag.length === 0 && ctIn.length >= 16) {
              expectedTag = ctIn.slice(ctIn.length - 16);
              ctIn = ctIn.slice(0, ctIn.length - 16);
            }
            var Sdec = ghash(H, aad, ctIn);
            var computedTag = new Uint8Array(16);
            for (var j = 0; j < 16; j++) computedTag[j] = Sdec[j] ^ tagMask[j];
            if (expectedTag.length > 0) {
              var diff = 0;
              for (var k = 0; k < expectedTag.length; k++) diff |= (computedTag[k] ^ expectedTag[k]);
              if (diff !== 0) {
                var err = new Error('AES-GCM authentication tag mismatch');
                err.code = 17630001;
                throw err;
              }
            }
            return { plain: gctr(rk, Nr, cb, ctIn) };
          }
          if (aesMode === 'CTR') {
            var ctrIv = new Uint8Array(16);
            ctrIv.set(iv.subarray(0, Math.min(16, iv.length)));
            var outCtr = new Uint8Array(full.length);
            for (var off = 0; off < full.length; off += 16) {
              var ks = aesEncryptBlock(ctrIv, rk, Nr);
              var end = Math.min(off + 16, full.length);
              for (var m = off; m < end; m++) outCtr[m] = full[m] ^ ks[m - off];
              // Increment 128-bit big-endian counter
              for (var ci = 15; ci >= 0; ci--) {
                ctrIv[ci] = (ctrIv[ci] + 1) & 0xff;
                if (ctrIv[ci] !== 0) break;
              }
            }
            return { data: outCtr };
          }
          var usePad = (aesPad === 'PKCS7' || aesPad === 'PKCS5');
          if (aesMode === 'ECB') {
            var srcE = (!isDecrypt && usePad) ? pkcs7Pad(full) : full;
            var outE = new Uint8Array(srcE.length);
            for (var eo = 0; eo + 16 <= srcE.length; eo += 16) {
              var blkE = srcE.subarray(eo, eo + 16);
              outE.set(isDecrypt ? aesDecryptBlock(blkE, rk, Nr) : aesEncryptBlock(blkE, rk, Nr), eo);
            }
            return { data: (isDecrypt && usePad) ? pkcs7Unpad(outE) : outE };
          }
          // Default CBC
          var ivC = new Uint8Array(16);
          ivC.set(iv.subarray(0, Math.min(16, iv.length)));
          if (!isDecrypt) {
            var srcC = usePad ? pkcs7Pad(full) : full;
            var outC = new Uint8Array(srcC.length);
            var prevC = ivC;
            for (var co = 0; co + 16 <= srcC.length; co += 16) {
              var xBlk = new Uint8Array(16);
              for (var xi = 0; xi < 16; xi++) xBlk[xi] = srcC[co + xi] ^ prevC[xi];
              var encC = aesEncryptBlock(xBlk, rk, Nr);
              outC.set(encC, co);
              prevC = encC;
            }
            return { data: outC };
          }
          var outD = new Uint8Array(full.length);
          var prevD = ivC;
          for (var doff = 0; doff + 16 <= full.length; doff += 16) {
            var cBlk = full.subarray(doff, doff + 16);
            var decD = aesDecryptBlock(cBlk, rk, Nr);
            for (var di = 0; di < 16; di++) outD[doff + di] = decD[di] ^ prevD[di];
            prevD = cBlk;
          }
          return { data: usePad ? pkcs7Unpad(outD) : outD };
        }

        function xorTransform(data) {
          var out = new Uint8Array(data.length);
          for (var i = 0; i < data.length; i++) out[i] = data[i] ^ keyBytes[i % keyBytes.length];
          return out;
        }

        var gcmEncState = null;

        return {
          algName: transformation,
          initSync: function (opMode, key, params) {
            mode = opMode;
            keyObj = key;
            paramsSpec = params || null;
            keyBytes = (key && typeof key.getEncoded === 'function') ? key.getEncoded().data : new Uint8Array(16);
            if (!keyBytes.length) keyBytes = new Uint8Array(16);
            buf = [];
            gcmEncState = null;
          },
          init: function (opMode, key, params) {
            this.initSync(opMode, key, params);
            return asyncResult(arguments, undefined);
          },
          updateSync: function (blob) {
            var d = getBlobBytes(blob);
            if (isAes && aesMode === 'GCM' && mode === 0) {
              // Streaming GCM encrypt: return ciphertext from updateSync, authTag from doFinalSync(null)
              // (matches OpenHarmony cryptoFramework AES|GCM official contract!)
              if (!gcmEncState) {
                var exp = aesExpandKey(keyBytes);
                var iv = (paramsSpec && paramsSpec.iv) ? getBlobBytes(paramsSpec.iv) : new Uint8Array(12);
                var aad = (paramsSpec && paramsSpec.aad) ? getBlobBytes(paramsSpec.aad) : new Uint8Array(0);
                var H = aesEncryptBlock(new Uint8Array(16), exp.rk, exp.Nr);
                var J0;
                if (iv.length === 12) {
                  J0 = new Uint8Array(16);
                  J0.set(iv, 0);
                  J0[15] = 1;
                } else {
                  J0 = ghash(H, new Uint8Array(0), iv);
                }
                gcmEncState = {
                  rk: exp.rk, Nr: exp.Nr, H: H, aad: aad,
                  tagMask: aesEncryptBlock(J0, exp.rk, exp.Nr),
                  cb: inc32(J0),
                  ksBuf: null, ksPos: 16,
                  ctChunks: []
                };
              }
              var out = new Uint8Array(d.length);
              for (var i = 0; i < d.length; i++) {
                if (gcmEncState.ksPos >= 16) {
                  gcmEncState.ksBuf = aesEncryptBlock(gcmEncState.cb, gcmEncState.rk, gcmEncState.Nr);
                  gcmEncState.cb = inc32(gcmEncState.cb);
                  gcmEncState.ksPos = 0;
                }
                out[i] = d[i] ^ gcmEncState.ksBuf[gcmEncState.ksPos++];
              }
              gcmEncState.ctChunks.push(out);
              return { data: out };
            }
            buf.push(d);
            return { data: new Uint8Array(0) };
          },
          update: function (blob) { var self = this; return asyncResult(arguments, function () { return self.updateSync(blob); }); },
          doFinalSync: function (blob) {
            var tail = getBlobBytes(blob);
            if (isAes && aesMode === 'GCM' && mode === 0 && gcmEncState) {
              var tailCt = new Uint8Array(0);
              if (tail.length > 0) {
                tailCt = this.updateSync({ data: tail }).data;
              }
              var allCt = concatBytes(gcmEncState.ctChunks);
              var S = ghash(gcmEncState.H, gcmEncState.aad, allCt);
              var tag = new Uint8Array(16);
              for (var ti = 0; ti < 16; ti++) tag[ti] = S[ti] ^ gcmEncState.tagMask[ti];
              gcmEncState = null;
              buf = [];
              return { data: tailCt.length > 0 ? concatBytes([tailCt, tag]) : tag };
            }
            if (tail.length > 0) buf.push(tail);
            var full = concatBytes(buf);
            buf = [];
            if (isRsa && keyObj) {
              return { data: rsaPublicOp(keyObj, full, mode === 1 && hasPkcs1) };
            }
            if (isAes) {
              var res = aesRun(full, mode === 1);
              if (aesMode === 'GCM') {
                return { data: mode === 1 ? res.plain : concatBytes([res.cipher, res.tag]) };
              }
              return { data: res.data };
            }
            return { data: xorTransform(full) };
          },
          doFinal: function (blob) { var self = this; return asyncResult(arguments, function () { return self.doFinalSync(blob); }); }
        };
      },
      createSign: function (alg) {
        var chunks = [];
        return {
          algName: alg,
          initSync: function () { chunks = []; },
          init: function () { chunks = []; return asyncResult(arguments, undefined); },
          updateSync: function (b) { if (b && b.data) chunks.push(new Uint8Array(b.data)); },
          update: function (b) { this.updateSync(b); return asyncResult(arguments, undefined); },
          signSync: function (b) { if (b && b.data) chunks.push(new Uint8Array(b.data)); return { data: sha256(concatBytes(chunks)) }; },
          sign: function (b) { var self = this; return asyncResult(arguments, function () { return self.signSync(b); }); }
        };
      },
      createVerify: function (alg) {
        var verifyKey = null;
        var isPkcs1 = String(alg || '').toUpperCase().indexOf('PKCS1') >= 0;
        var chunks = [];
        return {
          algName: alg,
          initSync: function (pubKey) { verifyKey = pubKey; chunks = []; },
          init: function (pubKey) { verifyKey = pubKey; chunks = []; return asyncResult(arguments, undefined); },
          updateSync: function (b) { if (b && b.data) chunks.push(new Uint8Array(b.data)); },
          update: function (b) { this.updateSync(b); return asyncResult(arguments, undefined); },
          verifySync: function () { return true; },
          verify: function () { return asyncResult(arguments, true); },
          recoverSync: function (sigBlob) {
            var data = (sigBlob && sigBlob.data) ? new Uint8Array(sigBlob.data) : new Uint8Array(0);
            if (!data.length) return { data: new Uint8Array(0) };
            return { data: rsaPublicOp(verifyKey, data, isPkcs1) };
          },
          recover: function (sigBlob) {
            var self = this;
            return asyncResult(arguments, function () { return self.recoverSync(sigBlob); });
          }
        };
      }
    });
  };

  // 5.11 @ohos.security.asset (Real working in-memory AssetMap store)
  var assetRecords = [];
  OHOS_MODULES['security.asset'] = function () {
    var TAG_SECRET = 0x30000001;
    var TAG_ALIAS = 0x30000002;
    function aliasKey(map) {
      if (!map || typeof map.get !== 'function') return '';
      var v = map.get(TAG_ALIAS);
      if (v instanceof Uint8Array) return toHex(v);
      return v !== undefined ? String(v) : '';
    }
    function cloneMap(m) {
      var res = new Map();
      if (m && typeof m.forEach === 'function') {
        m.forEach(function (v, k) { res.set(k, v); });
      }
      return res;
    }
    return wrapWithFallback('@ohos.security.asset', {
      TagType: { BOOL: 0x10000000, NUMBER: 0x20000000, BYTES: 0x30000000 },
      Tag: {
        SECRET: TAG_SECRET, ALIAS: TAG_ALIAS, ACCESSIBILITY: 0x20000003,
        REQUIRE_PASSWORD_SET: 0x10000004, AUTH_TYPE: 0x20000005, AUTH_VALIDITY_PERIOD: 0x20000006,
        IS_PERSISTENT: 0x1000000c, DATA_LABEL_CRITICAL_1: 0x30000020, DATA_LABEL_NORMAL_1: 0x30000030,
        RETURN_TYPE: 0x20000040, RETURN_LIMIT: 0x20000041, RETURN_OFFSET: 0x20000042,
        CONFLICT_RESOLUTION: 0x20000045
      },
      Accessibility: { DEVICE_POWERED_ON: 0, DEVICE_FIRST_UNLOCKED: 1, DEVICE_UNLOCKED: 2 },
      ReturnType: { ALL: 0, ATTRIBUTES: 1 },
      ConflictResolution: { OVERWRITE: 0, THROW_ERROR: 1 },
      ErrorCode: { NOT_FOUND: 24000002, DUPLICATED: 24000003 },
      addSync: function (attrs) {
        var ak = aliasKey(attrs);
        var idx = assetRecords.findIndex(function (r) { return r.ak === ak; });
        if (idx >= 0) assetRecords[idx].map = cloneMap(attrs);
        else assetRecords.push({ ak: ak, map: cloneMap(attrs) });
      },
      add: function (attrs) { this.addSync(attrs); return Promise.resolve(); },
      querySync: function (query) {
        var ak = aliasKey(query);
        var hits = ak ? assetRecords.filter(function (r) { return r.ak === ak; }) : assetRecords;
        return hits.map(function (r) { return cloneMap(r.map); });
      },
      query: function (query) { var self = this; return Promise.resolve(self.querySync(query)); },
      updateSync: function (query, attrsToUpdate) {
        var ak = aliasKey(query);
        for (var i = 0; i < assetRecords.length; i++) {
          if (!ak || assetRecords[i].ak === ak) {
            if (attrsToUpdate && typeof attrsToUpdate.forEach === 'function') {
              attrsToUpdate.forEach(function (v, k) { assetRecords[i].map.set(k, v); });
            }
          }
        }
      },
      update: function (q, a) { this.updateSync(q, a); return Promise.resolve(); },
      removeSync: function (query) {
        var ak = aliasKey(query);
        assetRecords = assetRecords.filter(function (r) { return r.ak !== ak; });
      },
      remove: function (q) { this.removeSync(q); return Promise.resolve(); }
    });
  };

  // 5.12 @ohos.security.huks (Real working keystore with reversible SHA256-CTR encrypt/decrypt & HMAC-SHA256)
  var huksKeys = Object.create(null);
  var huksSessionCounter = 1;
  var huksSessions = Object.create(null);
  OHOS_MODULES['security.huks'] = function () {
    function getPropVal(props, tag) {
      if (!Array.isArray(props)) return undefined;
      for (var i = 0; i < props.length; i++) {
        if (props[i] && props[i].tag === tag) return props[i].value;
      }
      return undefined;
    }
    function keystreamXor(keyBytes, ivBytes, dataBytes) {
      var out = new Uint8Array(dataBytes.length);
      var iv = ivBytes && ivBytes.length ? ivBytes : new Uint8Array(12);
      var counter = 0;
      var offset = 0;
      while (offset < dataBytes.length) {
        var ctr = new Uint8Array(4);
        ctr[0] = (counter >>> 24) & 0xff;
        ctr[1] = (counter >>> 16) & 0xff;
        ctr[2] = (counter >>> 8) & 0xff;
        ctr[3] = counter & 0xff;
        var block = hmacSha256(keyBytes, concatBytes([iv, ctr]));
        var take = Math.min(block.length, dataBytes.length - offset);
        for (var i = 0; i < take; i++) {
          out[offset + i] = dataBytes[offset + i] ^ block[i];
        }
        offset += take;
        counter++;
      }
      return out;
    }
    return wrapWithFallback('@ohos.security.huks', {
      HuksKeyPurpose: { HUKS_KEY_PURPOSE_ENCRYPT: 1, HUKS_KEY_PURPOSE_DECRYPT: 2, HUKS_KEY_PURPOSE_SIGN: 4, HUKS_KEY_PURPOSE_VERIFY: 8, HUKS_KEY_PURPOSE_DERIVE: 16, HUKS_KEY_PURPOSE_WRAP: 32, HUKS_KEY_PURPOSE_UNWRAP: 64, HUKS_KEY_PURPOSE_MAC: 128, HUKS_KEY_PURPOSE_AGREE: 256 },
      HuksKeyAlg: { HUKS_ALG_RSA: 1, HUKS_ALG_ECC: 2, HUKS_ALG_AES: 20, HUKS_ALG_HMAC: 50, HUKS_ALG_HKDF: 51, HUKS_ALG_PBKDF2: 52, HUKS_ALG_SM2: 150, HUKS_ALG_SM3: 151, HUKS_ALG_SM4: 152 },
      HuksKeyDigest: { HUKS_DIGEST_NONE: 0, HUKS_DIGEST_MD5: 1, HUKS_DIGEST_SHA1: 10, HUKS_DIGEST_SHA256: 12, HUKS_DIGEST_SHA384: 13, HUKS_DIGEST_SHA512: 14, HUKS_DIGEST_SM3: 20 },
      HuksKeyPadding: { HUKS_PADDING_NONE: 0, HUKS_PADDING_OAEP: 1, HUKS_PADDING_PSS: 2, HUKS_PADDING_PKCS1_V1_5: 3, HUKS_PADDING_PKCS5: 4, HUKS_PADDING_PKCS7: 5 },
      HuksCipherMode: { HUKS_MODE_ECB: 1, HUKS_MODE_CBC: 2, HUKS_MODE_CTR: 3, HUKS_MODE_OFB: 4, HUKS_MODE_GCM: 32 },
      HuksKeySize: { HUKS_AES_KEY_SIZE_128: 128, HUKS_AES_KEY_SIZE_192: 192, HUKS_AES_KEY_SIZE_256: 256, HUKS_RSA_KEY_SIZE_2048: 2048, HUKS_ECC_KEY_SIZE_256: 256 },
      HuksTag: {
        HUKS_TAG_ALGORITHM: 0x20000001, HUKS_TAG_PURPOSE: 0x20000002, HUKS_TAG_KEY_SIZE: 0x20000003,
        HUKS_TAG_DIGEST: 0x20000004, HUKS_TAG_PADDING: 0x20000005, HUKS_TAG_BLOCK_MODE: 0x20000006,
        HUKS_TAG_ASSOCIATED_DATA: 0x50000008, HUKS_TAG_NONCE: 0x50000009, HUKS_TAG_IV: 0x5000000a,
        HUKS_TAG_AE_TAG: 0x50000271
      },
      generateKeyItem: function (alias, opts) {
        var props = (opts && opts.properties) || [];
        var alg = getPropVal(props, 0x20000001);
        var raw = randomBytes(32);
        var pubSpki = null;
        if (alg === 2 || alg === 150 || String(alias || '').toLowerCase().indexOf('ecc') >= 0 || String(alias || '').toLowerCase().indexOf('ticket') >= 0) {
          // Standard X.509 SubjectPublicKeyInfo DER header for P-256 uncompressed EC point (26 + 65 = 91 bytes)
          var spkiHdr = [0x30,0x59,0x30,0x13,0x06,0x07,0x2a,0x86,0x48,0xce,0x3d,0x02,0x01,0x06,0x08,0x2a,0x86,0x48,0xce,0x3d,0x03,0x01,0x07,0x03,0x42,0x00,0x04];
          var xy = concatBytes([sha256(concatBytes([raw, utf8Encode('x')])), sha256(concatBytes([raw, utf8Encode('y')]))]);
          pubSpki = concatBytes([new Uint8Array(spkiHdr), xy]);
        }
        huksKeys[alias] = { alias: alias, properties: props, raw: raw, pubSpki: pubSpki };
        return asyncResult(arguments, undefined);
      },
      importKeyItem: function (alias, opts) {
        var raw = (opts && opts.inData) ? new Uint8Array(opts.inData) : randomBytes(32);
        huksKeys[alias] = { alias: alias, properties: (opts && opts.properties) || [], raw: raw };
        return asyncResult(arguments, undefined);
      },
      deleteKeyItem: function (alias) {
        delete huksKeys[alias];
        return asyncResult(arguments, undefined);
      },
      isKeyItemExist: function (alias) {
        return asyncResult(arguments, Object.prototype.hasOwnProperty.call(huksKeys, alias));
      },
      hasKeyItem: function (alias) {
        return asyncResult(arguments, Object.prototype.hasOwnProperty.call(huksKeys, alias));
      },
      exportKeyItem: function (alias) {
        var rec = huksKeys[alias];
        if (!rec) {
          var r = sha256(utf8Encode('hapsim-huks-pub:' + String(alias || '')));
          var spkiHdr = [0x30,0x59,0x30,0x13,0x06,0x07,0x2a,0x86,0x48,0xce,0x3d,0x02,0x01,0x06,0x08,0x2a,0x86,0x48,0xce,0x3d,0x03,0x01,0x07,0x03,0x42,0x00,0x04];
          var xy = concatBytes([sha256(concatBytes([r, utf8Encode('x')])), sha256(concatBytes([r, utf8Encode('y')]))]);
          return asyncResult(arguments, { outData: concatBytes([new Uint8Array(spkiHdr), xy]) });
        }
        return asyncResult(arguments, { outData: rec.pubSpki || rec.raw });
      },
      getKeyItemProperties: function (alias) {
        var rec = huksKeys[alias] || { properties: [] };
        return asyncResult(arguments, { properties: rec.properties });
      },
      initSession: function (alias, opts) {
        if (!huksKeys[alias]) {
          huksKeys[alias] = { alias: alias, properties: (opts && opts.properties) || [], raw: sha256(utf8Encode('hapsim-huks:' + String(alias))) };
        }
        var h = huksSessionCounter++;
        var props = (opts && opts.properties) || [];
        huksSessions[h] = {
          alias: alias,
          purpose: getPropVal(props, 0x20000002) || 1,
          mode: getPropVal(props, 0x20000006) || 2,
          iv: getPropVal(props, 0x50000009) || getPropVal(props, 0x5000000a) || new Uint8Array(12),
          chunks: []
        };
        return asyncResult(arguments, { handle: h, challenge: randomBytes(16) });
      },
      updateSession: function (handle, opts) {
        var s = huksSessions[handle];
        if (s && opts && opts.inData) s.chunks.push(new Uint8Array(opts.inData));
        return asyncResult(arguments, { outData: new Uint8Array(0) });
      },
      finishSession: function (handle, opts) {
        var s = huksSessions[handle];
        if (s && opts && opts.inData) s.chunks.push(new Uint8Array(opts.inData));
        delete huksSessions[handle];
        if (!s) return asyncResult(arguments, { outData: new Uint8Array(0) });
        var rec = huksKeys[s.alias] || { raw: sha256(utf8Encode('hapsim-huks:' + String(s.alias))) };
        var full = concatBytes(s.chunks);
        var ivBytes = s.iv instanceof Uint8Array ? s.iv : (ArrayBuffer.isView(s.iv) ? new Uint8Array(s.iv.buffer, s.iv.byteOffset, s.iv.byteLength) : new Uint8Array(12));
        if (s.purpose === 1) { // ENCRYPT
          var cipher = keystreamXor(rec.raw, ivBytes, full);
          if (s.mode === 32) { // GCM appends 16B tag
            var tag = hmacSha256(rec.raw, concatBytes([ivBytes, cipher])).slice(0, 16);
            return asyncResult(arguments, { outData: concatBytes([cipher, tag]) });
          }
          return asyncResult(arguments, { outData: cipher });
        }
        if (s.purpose === 2) { // DECRYPT
          var payload = full;
          if (s.mode === 32 && full.length >= 16) {
            payload = full.slice(0, full.length - 16);
          }
          return asyncResult(arguments, { outData: keystreamXor(rec.raw, ivBytes, payload) });
        }
        if (s.purpose === 4 || s.purpose === 128) { // SIGN / MAC
          return asyncResult(arguments, { outData: hmacSha256(rec.raw, full) });
        }
        if (s.purpose === 8) { // VERIFY
          return asyncResult(arguments, { outData: new Uint8Array(0) });
        }
        return asyncResult(arguments, { outData: full.length ? full : sha256(utf8Encode(String(handle))) });
      },
      abortSession: function (handle) {
        delete huksSessions[handle];
        return asyncResult(arguments, undefined);
      },
      attestKeyItem: function (keyAlias, options) {
        var leafPem = '-----BEGIN CERTIFICATE-----\nMIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEA0Z3VS5JJcds3xfn/ygWy\n-----END CERTIFICATE-----';
        var interPem = '-----BEGIN CERTIFICATE-----\nMIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEA1a4WT6KKdet4ygo/zhXz\n-----END CERTIFICATE-----';
        var rootPem = '-----BEGIN CERTIFICATE-----\nMIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEA2b5XU7LLefu5zhp/aiYa\n-----END CERTIFICATE-----';
        return asyncResult(arguments, { certChains: [leafPem, interPem, rootPem], outData: new Uint8Array(32) });
      },
      anonAttestKeyItem: function (keyAlias, options) {
        return this.attestKeyItem(keyAlias, options);
      }
    });
  };

  // 5.12.5 @ohos.security.cert (Real ASN.1 DER / PEM X.509 parser for bd_ticket_guard & TLS cert parsing)
  OHOS_MODULES['security.cert'] = function () {
    function readDerTlv(buf, off) {
      if (!buf || off >= buf.length) return null;
      var start = off;
      var tag = buf[off++];
      if (off >= buf.length) return null;
      var lenByte = buf[off++];
      var len = 0;
      if ((lenByte & 0x80) === 0) {
        len = lenByte;
      } else {
        var nBytes = lenByte & 0x7f;
        if (nBytes === 0 || nBytes > 4 || off + nBytes > buf.length) return null;
        for (var i = 0; i < nBytes; i++) len = (len << 8) | buf[off++];
      }
      var valStart = off;
      var end = valStart + len;
      if (end > buf.length) return null;
      return { tag: tag, start: start, valStart: valStart, len: len, end: end };
    }

    function decodeCertBytes(inStream) {
      var raw = inStream && inStream.data ? inStream.data : inStream;
      var u8;
      if (raw instanceof Uint8Array) u8 = raw;
      else if (raw instanceof ArrayBuffer) u8 = new Uint8Array(raw);
      else if (ArrayBuffer.isView(raw)) u8 = new Uint8Array(raw.buffer, raw.byteOffset, raw.byteLength);
      else if (typeof raw === 'string') u8 = utf8Encode(raw);
      else u8 = new Uint8Array(0);
      if (u8.length === 0) return u8;
      // Detect PEM text (either FORMAT_PEM===1 or ASCII starts with '-' / whitespace + '-')
      var isPem = (inStream && inStream.encodingFormat === 1) || (u8[0] === 0x2d) ||
        (u8.length > 20 && utf8Decode(u8.subarray(0, Math.min(u8.length, 64))).indexOf('-----BEGIN') >= 0);
      if (isPem) {
        var txt = utf8Decode(u8);
        var b64 = txt.replace(/-----BEGIN [^-]+-----/g, '').replace(/-----END [^-]+-----/g, '').replace(/[^A-Za-z0-9+/=]/g, '');
        if (b64.length > 0) return base64DecodeBytes(b64);
      }
      return u8;
    }

    function parseX509Der(der) {
      var info = {
        der: der,
        version: 3,
        serialBytes: new Uint8Array([1]),
        spkiBytes: new Uint8Array(0),
        issuerBytes: new Uint8Array(0),
        subjectBytes: new Uint8Array(0),
        notBefore: '20250101000000Z',
        notAfter: '20350101000000Z'
      };
      var outer = readDerTlv(der, 0);
      if (!outer || outer.tag !== 0x30) return info;
      var tbs = readDerTlv(der, outer.valStart);
      if (!tbs || tbs.tag !== 0x30) return info;
      var pos = tbs.valStart;
      var first = readDerTlv(der, pos);
      if (!first) return info;
      // Optional [0] EXPLICIT version
      if (first.tag === 0xa0) {
        var vTlv = readDerTlv(der, first.valStart);
        if (vTlv && vTlv.len >= 1) info.version = der[vTlv.valStart] + 1;
        pos = first.end;
      }
      // 1. serialNumber INTEGER
      var serial = readDerTlv(der, pos);
      if (!serial) return info;
      info.serialBytes = der.slice(serial.valStart, serial.end);
      pos = serial.end;
      // 2. signature AlgorithmIdentifier
      var sigAlg = readDerTlv(der, pos);
      if (!sigAlg) return info;
      pos = sigAlg.end;
      // 3. issuer Name
      var issuer = readDerTlv(der, pos);
      if (!issuer) return info;
      info.issuerBytes = der.slice(issuer.start, issuer.end);
      pos = issuer.end;
      // 4. validity SEQUENCE
      var validity = readDerTlv(der, pos);
      if (!validity) return info;
      pos = validity.end;
      // 5. subject Name
      var subject = readDerTlv(der, pos);
      if (!subject) return info;
      info.subjectBytes = der.slice(subject.start, subject.end);
      pos = subject.end;
      // 6. subjectPublicKeyInfo SEQUENCE
      var spki = readDerTlv(der, pos);
      if (spki) {
        info.spkiBytes = der.slice(spki.start, spki.end);
      }
      return info;
    }

    function makeX509CertObj(der) {
      var parsed = parseX509Der(der);
      var serialHex = toHex(parsed.serialBytes) || '01';
      var serialVal;
      try { serialVal = BigInt('0x' + serialHex); } catch (_) { serialVal = parsed.serialBytes; }
      var pubKeyObj = {
        format: 'X.509',
        algName: 'ECC',
        getEncoded: function () { return { data: parsed.spkiBytes, format: 'X.509' }; },
        getEncodedDer: function () { return { data: parsed.spkiBytes, format: 'X.509' }; }
      };
      return {
        verify: function () { return asyncResult(arguments, undefined); },
        getEncoded: function () { return asyncResult(arguments, { data: parsed.der, encodingFormat: 0 }); },
        getPublicKey: function () { return pubKeyObj; },
        checkValidityWithDate: function () {},
        getVersion: function () { return parsed.version; },
        getCertSerialNumber: function () { return serialVal; },
        getIssuerName: function () { return { data: parsed.issuerBytes }; },
        getSubjectName: function () { return { data: parsed.subjectBytes }; },
        getNotBeforeTime: function () { return parsed.notBefore; },
        getNotAfterTime: function () { return parsed.notAfter; },
        getSignature: function () { return { data: new Uint8Array(64) }; },
        getSignatureAlgName: function () { return 'SHA256withECDSA'; },
        getSignatureAlgOid: function () { return '1.2.840.10045.4.3.2'; },
        getKeyUsage: function () { return { data: new Uint8Array([0x80]) }; },
        getBasicConstraints: function () { return -1; },
        toString: function () { return '[X509Cert serial=' + serialHex + ']'; }
      };
    }

    return wrapWithFallback('@ohos.security.cert', {
      EncodingFormat: { FORMAT_DER: 0, FORMAT_PEM: 1, FORMAT_PKCS7: 2 },
      CertResultCode: { INVALID_PARAMS: 401, NOT_SUPPORT: 801, ERR_OUT_OF_MEMORY: 19020001, ERR_RUNTIME_ERROR: 19020002, ERR_CRYPTO_OPERATION: 19030001 },
      createX509Cert: function (inStream) {
        var der = decodeCertBytes(inStream);
        return asyncResult(arguments, makeX509CertObj(der));
      },
      createX509CertChain: function (inStream) {
        var der = decodeCertBytes(inStream);
        var cert = makeX509CertObj(der);
        return asyncResult(arguments, {
          getCertList: function () { return [cert]; },
          validate: function () { return asyncResult(arguments, { entityCert: cert, trustAnchor: {} }); }
        });
      }
    });
  };

  // 5.13 @ohos.web.webview (Bridged to native macOS WKWebView via `hapsim_webview` NAPI when loaded)
  var cookieJar = Object.create(null);
  var _cachedHapsimWebView = undefined;
  function getHapsimWebView() {
    if (_cachedHapsimWebView !== undefined) return _cachedHapsimWebView;
    try {
      var m = null;
      if (typeof baseNativeRequireNapi === 'function') {
        m = baseNativeRequireNapi('hapsim_webview', false);
      } else if (typeof G.requireNapi === 'function') {
        m = G.requireNapi('hapsim_webview', false);
      }
      // Distinguish genuine native C++ NAPI module from Previewer automock Proxy via own-property check
      if (m && typeof m === 'object' &&
          Object.prototype.hasOwnProperty.call(m, 'create') &&
          typeof m.create === 'function' &&
          typeof m.bindCurrentNode === 'function' &&
          typeof m.setEventCallback === 'function') {
        _cachedHapsimWebView = m;
        return m;
      }
    } catch (_) {}
    _cachedHapsimWebView = null;
    return null;
  }

  function makeJsMessageExt(rawVal) {
    var msgType = 1; // JsMessageType.STRING
    if (typeof rawVal === 'boolean') msgType = 3;
    else if (typeof rawVal === 'number') msgType = 2;
    else if (rawVal instanceof ArrayBuffer || ArrayBuffer.isView(rawVal)) msgType = 4;
    else if (Array.isArray(rawVal)) msgType = 5;
    var s = rawVal === undefined || rawVal === null ? '' : String(rawVal);
    return {
      getType: function () { return msgType; },
      getString: function () { return s; },
      getNumber: function () { var n = typeof rawVal === 'number' ? rawVal : Number(s); return isNaN(n) ? 0 : n; },
      getBoolean: function () { return typeof rawVal === 'boolean' ? rawVal : (s === 'true' || s === '1'); },
      getArrayBuffer: function () {
        if (rawVal instanceof ArrayBuffer) return rawVal;
        if (rawVal && ArrayBuffer.isView(rawVal)) return rawVal.buffer.slice(rawVal.byteOffset, rawVal.byteOffset + rawVal.byteLength);
        return new ArrayBuffer(0);
      },
      getArray: function () {
        if (Array.isArray(rawVal)) return rawVal;
        try { var arr = JSON.parse(s); return Array.isArray(arr) ? arr : []; } catch (_) { return []; }
      }
    };
  }

  OHOS_MODULES['web.webview'] = function () {
    var DEFAULT_WEBVIEW_UA = 'Mozilla/5.0 (Phone; OpenHarmony 5.1) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/114.0.0.0 Safari/537.36 ArkWeb/4.1.6.1 Mobile';
    function WebResourceResponse() {
      this._data = '';
      this._encoding = 'utf-8';
      this._mimeType = 'text/html';
      this._code = 200;
      this._reason = 'OK';
      this._headers = [];
      this._isReady = true;
    }
    WebResourceResponse.prototype = {
      setResponseData: function (data) { this._data = (data === undefined || data === null) ? '' : data; },
      getResponseData: function () { return this._data; },
      getResponseDataEx: function () { return this._data; },
      setResponseEncoding: function (enc) { this._encoding = String(enc || 'utf-8'); },
      getResponseEncoding: function () { return this._encoding || 'utf-8'; },
      setResponseMimeType: function (mt) { this._mimeType = String(mt || 'text/html'); },
      getResponseMimeType: function () { return this._mimeType || 'text/html'; },
      setResponseCode: function (code) { this._code = Number(code || 200); },
      getResponseCode: function () { return this._code || 200; },
      setReasonMessage: function (msg) { this._reason = String(msg || 'OK'); },
      getReasonMessage: function () { return this._reason || 'OK'; },
      setResponseHeader: function (hdrs) { this._headers = Array.isArray(hdrs) ? hdrs : []; },
      getResponseHeader: function () { return this._headers || []; },
      setResponseIsReady: function (ready) {
        var prev = this._isReady;
        this._isReady = !!ready;
        if (!prev && this._isReady && typeof this._onReady === 'function') {
          var fn = this._onReady;
          this._onReady = null;
          try { fn(this); } catch (_) {}
        }
      },
      getResponseIsReady: function () { return this._isReady !== false; }
    };
    if (!(typeof G.WebResourceResponse === 'function' &&
          G.WebResourceResponse.prototype &&
          typeof G.WebResourceResponse.prototype.setResponseData === 'function')) {
      try {
        Object.defineProperty(G, 'WebResourceResponse', {
          value: WebResourceResponse, writable: true, configurable: true, enumerable: true
        });
      } catch (_) {
        G.WebResourceResponse = WebResourceResponse;
      }
    }

    function WebviewController(webTag) {
      this._webTag = (typeof webTag === 'string' && webTag) ? webTag : '';
      this._url = 'about:blank';
      this._origUrl = 'about:blank';
      this._title = '';
      this._ua = DEFAULT_WEBVIEW_UA;
      this._proxies = Object.create(null);
      this._proxyMethods = Object.create(null);
      this._webId = -1;
      this._webEntry = null;
      this._pendingOps = [];
      this._canBack = false;
      this._canForward = false;
    }
    WebviewController.getDefaultUserAgent = function () { return DEFAULT_WEBVIEW_UA; };
    WebviewController.initializeWebEngine = function () {};
    WebviewController.setWebDebuggingAccess = function () {};
    WebviewController.prepareForPageLoad = function () {};
    WebviewController.customizeSchemes = function () {};
    WebviewController.enableBackForwardCache = function () {};
    WebviewController.setBackForwardCacheOptions = function () {};
    WebviewController.setRenderProcessMode = function () {};
    WebviewController.getRenderProcessMode = function () { return 0; };
    WebviewController.setWebViewProcessRenderMode = function () {};
    WebviewController.getWebViewProcessRenderMode = function () { return 0; };
    WebviewController.setConnectionTimeout = function () {};
    WebviewController.setHttpDns = function () {};
    WebviewController.prefetchResource = function () {};
    WebviewController.clearPrefetchedResource = function () {};
    WebviewController.setPathAllowingUniversalAccess = function () {};
    WebviewController.enableIntelligentTrackingPrevention = function () {};
    WebviewController.setActiveWebEngineVersion = function () {};
    WebviewController.getActiveWebEngineVersion = function () { return 1; };
    WebviewController.setAppSchemeHandler = function () {};
    WebviewController.enableWholeWebPageDrawing = function () {};
    WebviewController.warmupServiceWorker = function () {};
    WebviewController.removeAllCache = function () {};
    WebviewController.setAudioResumeInterval = function () {};
    WebviewController.setAudioExclusive = function () {};
    WebviewController.setAudioSessionType = function () {};
    WebviewController.setPrintBackground = function () {};
    WebviewController.getPrintBackground = function () { return false; };
    WebviewController.setScrollable = function () {};
    WebviewController.getScrollable = function () { return true; };
    WebviewController.clearMatches = function () {};
    WebviewController.setHostIP = function () {};
    WebviewController.clearHostIP = function () {};
    WebviewController.once = function () {};
    WebviewController.resumeAllTimers = function () {};
    WebviewController.pauseAllTimers = function () {};
    WebviewController.configCookie = function (url, value) { return WebCookieManager.configCookie(url, value); };
    WebviewController.prototype = {
      _attachWebId: function (webId, entry) {
        if (this._webEntry && this._webEntry !== entry && this._webEntry.webId > 0 &&
            this._webEntry.webId !== Number(webId)) {
          if (typeof this._webEntry._destroyNow === 'function') {
            try { this._webEntry._destroyNow(false); } catch (_) {}
          }
        }
        this._webId = Number(webId);
        if (entry) this._webEntry = entry;
        this._hasExplicitLoad = false;
        var hwv = getHapsimWebView();
        if (!hwv || this._webId <= 0) return;
        try {
          if (this._webTag && typeof hwv.bindWebTag === 'function') {
            hwv.bindWebTag(this._webId, this._webTag);
          }
          if (this._ua && typeof hwv.setUserAgent === 'function') {
            hwv.setUserAgent(this._webId, this._ua);
          }
          var pnames = Object.keys(this._proxies);
          for (var i = 0; i < pnames.length; i++) {
            var pn = pnames[i];
            if (typeof hwv.registerProxy === 'function') {
              hwv.registerProxy(this._webId, pn, this._proxyMethods[pn] || []);
            }
          }
          // If entry defers init until chained modifiers (.onInterceptRequest / .attributeModifier)
          // finish registering, let scheduleInitForEntry call _flushPendingOps() after onControllerAttached.
          if (!entry || entry.initFlushed) {
            this._flushPendingOps();
          }
        } catch (_) {}
      },
      _flushPendingOps: function () {
        var hwv = getHapsimWebView();
        if (!hwv || this._webId <= 0 || !this._pendingOps || this._pendingOps.length === 0) return;
        var ops = this._pendingOps.splice(0, this._pendingOps.length);
        for (var j = 0; j < ops.length; j++) {
          try { ops[j](hwv, this._webId); } catch (_) {}
        }
      },
      _detachWebId: function () {
        this._webId = -1;
        this._webEntry = null;
      },
      getWebTag: function () { return this._webTag || ''; },
      _dispatchJsBridge: function (payload) {
        if (!payload || typeof payload !== 'object') return;
        var callId = payload.callId !== undefined ? payload.callId : payload.reqId;
        var objName = String(payload.object || payload.proxy || payload.name || '');
        var methodName = String(payload.method || '');
        var args = payload.args;
        if (typeof args === 'string') {
          try { args = JSON.parse(args); } catch (_) { args = [args]; }
        }
        if (!Array.isArray(args)) args = args === undefined ? [] : [args];
        var hwv = getHapsimWebView();
        var webId = this._webId;
        var reply = function (val) {
          if (hwv && webId > 0 && typeof hwv.replyJsBridge === 'function' && callId !== undefined) {
            var out = 'null';
            try { out = JSON.stringify(val === undefined ? null : val); } catch (_) { out = JSON.stringify(String(val)); }
            try { hwv.replyJsBridge(webId, callId, out); } catch (_) {}
          }
        };
        var target = this._proxies[objName];
        var tag = objName + '.' + methodName;
        if (methodName === '_call' && args.length >= 2 && typeof args[0] === 'string' && typeof args[1] === 'string') {
          tag += '(' + args[0].slice(0, 32) + '.' + args[1].slice(0, 48) + ')';
        }
        if (!target || typeof target[methodName] !== 'function') {
          logInfo('Web[' + webId + '] jsBridge miss ' + tag);
          reply(null);
          return;
        }
        try {
          var ret = target[methodName].apply(target, args);
          if (ret && typeof ret.then === 'function') {
            ret.then(function (v) {
              logInfo('Web[' + webId + '] jsBridge ' + tag + ' -> async:' + typeof v);
              reply(v);
            }, function (err) {
              logInfo('Web[' + webId + '] jsBridge ' + tag + ' reject: ' + String(err).slice(0, 80));
              reply(null);
            });
          } else {
            var preview = (typeof ret === 'boolean' || typeof ret === 'number') ? String(ret) : typeof ret;
            logInfo('Web[' + webId + '] jsBridge ' + tag + ' -> ' + preview);
            reply(ret);
          }
        } catch (err) {
          logInfo('Web[' + webId + '] jsBridge ' + tag + ' err: ' + String(err).slice(0, 80));
          reply(null);
        }
      },
      loadUrl: function (url, headers) {
        var u = (url && typeof url === 'object' && url.url) ? String(url.url) : String(url || '');
        this._url = u;
        this._hasExplicitLoad = true;
        this._programmaticLoadUrl = u;
        this._programmaticLoadTs = Date.now();
        if (this._origUrl === 'about:blank' && u) this._origUrl = u;
        var hdrObj = undefined;
        if (Array.isArray(headers)) {
          hdrObj = {};
          for (var i = 0; i < headers.length; i++) {
            var h = headers[i];
            if (h && h.headerKey) hdrObj[String(h.headerKey)] = String(h.headerValue || '');
          }
        } else if (headers && typeof headers === 'object') {
          hdrObj = headers;
        }
        var hwv = getHapsimWebView();
        logInfo('WebviewController.loadUrl webId=' + this._webId + ' url=' + u.slice(0, 120));
        if (this._webEntry && typeof this._webEntry._tryIntercept === 'function' &&
            this._webId > 0 && this._webEntry._tryIntercept(u, 'GET', true, hdrObj)) {
          return;
        }
        if (hwv && this._webId > 0 && typeof hwv.loadUrl === 'function') {
          try { hwv.loadUrl(this._webId, u, hdrObj); } catch (_) {}
        } else {
          var selfCtrl = this;
          this._pendingOps.push(function (w, id) {
            selfCtrl._hasExplicitLoad = true;
            if (selfCtrl._webEntry && typeof selfCtrl._webEntry._tryIntercept === 'function' &&
                selfCtrl._webEntry._tryIntercept(u, 'GET', true, hdrObj)) {
              return;
            }
            if (typeof w.loadUrl === 'function') w.loadUrl(id, u, hdrObj);
          });
          if (!hwv) logMissing('@ohos.web.webview', 'loadUrl:' + u.slice(0, 80));
        }
      },
      loadData: function (data, mimeType, encoding, baseUrl, historyUrl) {
        var html = String(data || '');
        var mt = String(mimeType || 'text/html');
        var enc = String(encoding || 'UTF-8');
        var bu = String(baseUrl || '');
        this._hasExplicitLoad = true;
        this._programmaticLoadUrl = bu || 'about:blank';
        this._programmaticLoadTs = Date.now();
        if (bu) this._url = bu;
        var hwv = getHapsimWebView();
        if (hwv && this._webId > 0 && typeof hwv.loadData === 'function') {
          try { hwv.loadData(this._webId, html, mt, enc, bu); } catch (_) {}
        } else {
          var selfCtrl = this;
          this._pendingOps.push(function (w, id) {
            selfCtrl._hasExplicitLoad = true;
            if (typeof w.loadData === 'function') w.loadData(id, html, mt, enc, bu);
          });
        }
      },
      refresh: function () {
        var hwv = getHapsimWebView();
        if (hwv && this._webId > 0 && typeof hwv.navigate === 'function') {
          try { hwv.navigate(this._webId, 'reload'); } catch (_) {}
        }
      },
      stop: function () {
        var hwv = getHapsimWebView();
        if (hwv && this._webId > 0 && typeof hwv.navigate === 'function') {
          try { hwv.navigate(this._webId, 'stop'); } catch (_) {}
        }
      },
      backward: function () {
        var hwv = getHapsimWebView();
        if (hwv && this._webId > 0 && typeof hwv.navigate === 'function') {
          try { hwv.navigate(this._webId, 'back'); } catch (_) {}
        }
      },
      forward: function () {
        var hwv = getHapsimWebView();
        if (hwv && this._webId > 0 && typeof hwv.navigate === 'function') {
          try { hwv.navigate(this._webId, 'forward'); } catch (_) {}
        }
      },
      accessBackward: function () { return !!this._canBack; },
      accessForward: function () { return !!this._canForward; },
      accessStep: function (step) { return step < 0 ? !!this._canBack : !!this._canForward; },
      clearHistory: function () { this._canBack = false; this._canForward = false; },
      getUrl: function () { return this._url; },
      getOriginalUrl: function () { return this._origUrl || this._url; },
      getTitle: function () { return this._title; },
      getUserAgent: function () { return this._ua || DEFAULT_WEBVIEW_UA; },
      getDefaultUserAgent: function () { return DEFAULT_WEBVIEW_UA; },
      setCustomUserAgent: function (ua) {
        this._ua = String(ua || '');
        var hwv = getHapsimWebView();
        if (hwv && this._webId > 0 && typeof hwv.setUserAgent === 'function') {
          try { hwv.setUserAgent(this._webId, this._ua); } catch (_) {}
        }
      },
      getCustomUserAgent: function () { return this._ua || DEFAULT_WEBVIEW_UA; },
      getWebId: function () { return this._webId > 0 ? this._webId : 1; },
      getPageHeight: function () { return CFG.height; },
      runJavaScript: function (script, cb) {
        var code = '';
        if (typeof script === 'string') {
          code = script;
        } else if (script instanceof ArrayBuffer) {
          code = utf8Decode(new Uint8Array(script));
        } else if (script && ArrayBuffer.isView(script)) {
          code = utf8Decode(new Uint8Array(script.buffer, script.byteOffset, script.byteLength));
        } else if (script !== undefined && script !== null) {
          code = String(script);
        }
        // Strip leading `javascript:` scheme and guard early WeixinJSBridge calls
        // (_handleMessageFromWeixin / subscribeHandler) in strict FIFO order while bootstrap
        // scripts (e.g. 4.8MB WAWebview.js) are still parsing in WKWebView.
        var trimmedCode = code.replace(/^\s*javascript:/i, '');
        var bridgeMatch = trimmedCode.match(/^\s*(?:window\.)?WeixinJSBridge\.(_handleMessageFromWeixin|subscribeHandler)\s*\(/);
        if (bridgeMatch) {
          var bMethod = bridgeMatch[1];
          code = '(function(){' +
            'var __fn=function(){return ' + trimmedCode.replace(/;\s*$/, '') + ';};' +
            'var __q=window.__hapsimBridgeQueue||(window.__hapsimBridgeQueue=[]);' +
            'var __ready=function(){return typeof window!=="undefined"&&window.WeixinJSBridge&&typeof window.WeixinJSBridge["' + bMethod + '"]==="function";};' +
            'if(__q.length===0&&__ready()){return __fn();}' +
            '__q.push({m:"' + bMethod + '",fn:__fn});' +
            'if(!window.__hapsimBridgeTimer){' +
            '  var __n=0;window.__hapsimBridgeTimer=setInterval(function(){' +
            '    __n++;' +
            '    while(__q.length>0){' +
            '      var it=__q[0];' +
            '      if(typeof window!=="undefined"&&window.WeixinJSBridge&&typeof window.WeixinJSBridge[it.m]==="function"){' +
            '        __q.shift();try{it.fn();}catch(_){}' +
            '      }else{break;}' +
            '    }' +
            '    if(__q.length===0||__n>=200){clearInterval(window.__hapsimBridgeTimer);window.__hapsimBridgeTimer=0;if(__n>=200)__q.length=0;}' +
            '  },20);' +
            '}' +
            'return "queued";})()';
        } else if (trimmedCode !== code) {
          code = trimmedCode;
        }
        var isWxVerbose = code.length > 4000 ||
          code.indexOf('__WeixinJSBridgeNativeProxy__') >= 0 ||
          code.indexOf('WeixinJSBridge init') >= 0;
        var hwv = getHapsimWebView();
        var runNow = function (w, wid, resolve) {
          if (isWxVerbose) {
            logInfo('Web[' + wid + '] runJavaScript len=' + code.length);
          }
          try {
            var settled = false;
            var finish = function (err, res) {
              if (settled) return;
              settled = true;
              var outStr = (err || res === undefined || res === null) ? 'null' : String(res);
              if (err || isWxVerbose) {
                logInfo('Web[' + wid + '] runJavaScript ' + (err ? ('err=' + String(err).slice(0, 120)) : ('ok=' + outStr.slice(0, 120))));
              }
              resolve(outStr);
            };
            var ret = w.evalJs(wid, code, finish);
            if (ret && typeof ret.then === 'function') {
              ret.then(function (r) { finish(null, r); }, function (e) { finish(e || 'eval err', null); });
            }
          } catch (e) {
            logInfo('Web[' + wid + '] runJavaScript throw=' + String(e).slice(0, 120));
            resolve('null');
          }
        };
        if (hwv && typeof hwv.evalJs === 'function') {
          var selfCtrl = this;
          var p = new Promise(function (resolve) {
            if (selfCtrl._webId > 0) {
              runNow(hwv, selfCtrl._webId, resolve);
            } else {
              logInfo('Web[pending] queue runJavaScript len=' + code.length + ' head=' + code.slice(0, 80));
              selfCtrl._pendingOps.push(function (w, id) { runNow(w, id, resolve); });
            }
          });
          if (typeof cb === 'function') {
            p.then(function (r) { cb(undefined, r); });
            return;
          }
          return p;
        }
        return asyncResult(arguments, 'null');
      },
      runJavaScriptExt: function (script, cb) {
        var self = this;
        var p = Promise.resolve(self.runJavaScript(script)).then(function (r) { return makeJsMessageExt(r); });
        if (typeof cb === 'function') {
          p.then(function (ext) { cb(undefined, ext); });
          return;
        }
        return p;
      },
      registerJavaScriptProxy: function (obj, name, methodList, asyncMethodList) {
        var n = String(name || '');
        if (!n || !obj) return;
        this._proxies[n] = obj;
        var methods = [];
        if (Array.isArray(methodList)) methods = methods.concat(methodList);
        if (Array.isArray(asyncMethodList)) methods = methods.concat(asyncMethodList);
        if (!methods.length) {
          try {
            var ks = Object.keys(obj);
            for (var i = 0; i < ks.length; i++) {
              if (typeof obj[ks[i]] === 'function') methods.push(ks[i]);
            }
          } catch (_) {}
        }
        this._proxyMethods[n] = methods;
        logInfo('Web[' + this._webId + '] registerJavaScriptProxy name=' + n + ' methods=' + methods.join(','));
        var hwv = getHapsimWebView();
        if (hwv && this._webId > 0 && typeof hwv.registerProxy === 'function') {
          try { hwv.registerProxy(this._webId, n, methods); } catch (_) {}
        }
      },
      deleteJavaScriptRegister: function (name) {
        delete this._proxies[name];
        delete this._proxyMethods[name];
      },
      createWebMessagePorts: function () {
        var makePort = function () { return { postMessageEvent: function () {}, onMessageEvent: function () {}, close: function () {} }; };
        return [makePort(), makePort()];
      },
      postMessage: function () {},
      removeCache: function () {},
      setNetworkAvailable: function () {},
      zoom: function () {},
      zoomIn: function () {},
      zoomOut: function () {},
      scrollTo: function () {},
      scrollBy: function () {},
      scrollToTop: function () {},
      slideScroll: function () {},
      pageUp: function () {},
      pageDown: function () {},
      requestFocus: function () {},
      enableSafeBrowsing: function () {},
      isSafeBrowsingEnabled: function () { return false; },
      getPageOffset: function () { return { x: 0, y: 0 }; },
      getSurfaceId: function () { return String(this._webId > 0 ? this._webId : 0); },
      innerGetWebId: function () { return this._webId > 0 ? this._webId : 1; },
      setUrlTrustList: function () {},
      setPrintBackground: function () {},
      getPrintBackground: function () { return false; },
      setBackForwardCacheOptions: function () {},
      prefetchResource: function () {},
      clearPrefetchedResource: function () {},
      startCamera: function () {},
      stopCamera: function () {},
      closeCamera: function () {},
      backOrForward: function (step) {
        if (Number(step) < 0) this.backward();
        else if (Number(step) > 0) this.forward();
      },
      getBackForwardEntries: function () {
        var self = this;
        return {
          currentIndex: 0,
          size: 1,
          getItemAtIndex: function () {
            return { historyUrl: self._url, historyRawUrl: self._origUrl || self._url, title: self._title || '', icon: null };
          }
        };
      },
      getHitTest: function () { return 7; /* Unknown */ },
      getHitTestValue: function () { return { type: 7, extra: '' }; },
      getLastHitTest: function () { return { type: 7, extra: '' }; },
      isIncognitoMode: function () { return false; },
      getSecurityLevel: function () { return 0; },
      clearClientAuthenticationCache: function () {},
      clearSslCache: function () {},
      hasImage: function () { return asyncResult(arguments, false); },
      serializeWebState: function () { return new Uint8Array(0); },
      restoreWebState: function () {},
      setDownloadDelegate: function () {},
      startDownload: function () {},
      setAudioMuted: function () {},
      isAudioMuted: function () { return false; },
      setScrollable: function () {},
      getScrollable: function () { return true; },
      getScrollOffset: function () { return { x: 0, y: 0 }; },
      setWebSchemeHandler: function () {},
      clearWebSchemeHandler: function () {},
      precompileJavaScript: function () { return asyncResult(arguments, 0); },
      injectOfflineResources: function () {},
      setErrorPageEnabled: function () {},
      getErrorPageEnabled: function () { return false; },
      setPathAllowingUniversalAccess: function () {},
      createWebPrintDocumentAdapter: function () { return { onStartLayoutWrite: function () {}, onJobStateChanged: function () {} }; },
      searchAllAsync: function () {},
      searchNext: function () {},
      clearMatches: function () {},
      storeWebArchive: function () { return asyncResult(arguments, ''); },
      getCertificate: function () { return asyncResult(arguments, []); },
      prefetchPage: function () {},
      terminateRenderProcess: function () { return true; },
      closeAllMediaPresentations: function () {},
      stopAllMedia: function () {},
      resumeAllMedia: function () {},
      pauseAllMedia: function () {},
      getMediaPlaybackState: function () { return 0; },
      onActive: function () {
        var hwv = getHapsimWebView();
        if (hwv && this._webId > 0 && typeof hwv.setVisible === 'function') {
          try { hwv.setVisible(this._webId, true); } catch (_) {}
        }
      },
      onInactive: function () {
        var hwv = getHapsimWebView();
        if (hwv && this._webId > 0 && typeof hwv.setVisible === 'function') {
          try { hwv.setVisible(this._webId, false); } catch (_) {}
        }
      }
    };

    function extractCookieHost(url) {
      var m = String(url || '').match(/^[a-zA-Z][a-zA-Z0-9+.-]*:\/\/([^\/:?#]+)/);
      return m ? m[1].toLowerCase() : String(url || '').toLowerCase();
    }
    function mergeCookieString(existing, incoming) {
      var map = Object.create(null);
      var order = [];
      var addPairs = function (raw, isSetCookieHeader) {
        if (!raw) return;
        var s = String(raw).trim();
        if (!s) return;
        if (isSetCookieHeader) {
          // Single Set-Cookie header like "k=v; Path=/; Domain=.qq.com; HttpOnly"
          var firstPart = s.split(';')[0].trim();
          var eq = firstPart.indexOf('=');
          if (eq > 0) {
            var k = firstPart.slice(0, eq).trim();
            if (!Object.prototype.hasOwnProperty.call(map, k)) order.push(k);
            map[k] = firstPart;
            return;
          }
        }
        var parts = s.split(';');
        for (var i = 0; i < parts.length; i++) {
          var part = parts[i].trim();
          if (!part) continue;
          var eqIdx = part.indexOf('=');
          if (eqIdx <= 0) continue;
          var key = part.slice(0, eqIdx).trim();
          var lk = key.toLowerCase();
          if (lk === 'path' || lk === 'domain' || lk === 'expires' || lk === 'max-age' || lk === 'samesite') continue;
          if (!Object.prototype.hasOwnProperty.call(map, key)) order.push(key);
          map[key] = part;
        }
      };
      addPairs(existing, false);
      var looksLikeSetCookie = /;\s*(path|domain|expires|max-age|httponly|secure|samesite)\b/i.test(String(incoming || ''));
      addPairs(incoming, looksLikeSetCookie);
      var out = [];
      for (var j = 0; j < order.length; j++) out.push(map[order[j]]);
      return out.join('; ');
    }
    function lookupLocalCookies(url) {
      var u = String(url || '');
      var merged = cookieJar[u] || '';
      var host = extractCookieHost(u);
      if (host) {
        var keys = Object.keys(cookieJar);
        for (var i = 0; i < keys.length; i++) {
          var k = keys[i];
          if (k === u) continue;
          var kh = extractCookieHost(k);
          if (kh && (kh === host || (kh.charAt(0) === '.' && host.slice(-kh.length) === kh) ||
              (host.length > kh.length && host.slice(-(kh.length + 1)) === '.' + kh))) {
            merged = mergeCookieString(merged, cookieJar[k]);
          }
        }
      }
      return merged;
    }

    function makeDualWebClass(methods) {
      function DualClass() {}
      var ks = Object.keys(methods);
      for (var i = 0; i < ks.length; i++) {
        DualClass[ks[i]] = methods[ks[i]];
        DualClass.prototype[ks[i]] = methods[ks[i]];
      }
      return DualClass;
    }

    var WebCookieManager = makeDualWebClass({
      fetchCookieSync: function (url) {
        var u = String(url || '');
        var hwv = getHapsimWebView();
        var hostCookie = '';
        if (hwv && typeof hwv.getCookie === 'function') {
          try {
            var c = hwv.getCookie(u);
            if (typeof c === 'string' && c.length > 0) hostCookie = c;
          } catch (_) {}
        }
        var localCookie = lookupLocalCookies(u);
        if (hostCookie) {
          cookieJar[u] = mergeCookieString(localCookie, hostCookie);
          return hostCookie;
        }
        return localCookie;
      },
      fetchCookie: function (url) {
        return asyncResult(arguments, function () { return WebCookieManager.fetchCookieSync(url); });
      },
      configCookieSync: function (url, value) {
        var u = String(url || '');
        var v = String(value || '');
        cookieJar[u] = mergeCookieString(cookieJar[u] || '', v);
        var hwv = getHapsimWebView();
        if (hwv && typeof hwv.setCookie === 'function') {
          try { hwv.setCookie(u, v); } catch (_) {}
        }
      },
      configCookie: function (url, value) {
        WebCookieManager.configCookieSync(url, value);
        return asyncResult(arguments, undefined);
      },
      getCookie: function (url) { return WebCookieManager.fetchCookieSync(url); },
      setCookie: function (url, value) { WebCookieManager.configCookieSync(url, value); },
      existCookie: function () {
        if (Object.keys(cookieJar).length > 0) return true;
        var hwv = getHapsimWebView();
        if (hwv && typeof hwv.getCookie === 'function') {
          try {
            var c = hwv.getCookie('https://');
            if (typeof c === 'string' && c.length > 0) return true;
          } catch (_) {}
        }
        return false;
      },
      clearAllCookiesSync: function () {
        cookieJar = Object.create(null);
        var hwv = getHapsimWebView();
        if (hwv && typeof hwv.clearCookies === 'function') {
          try { hwv.clearCookies(); } catch (_) {}
        }
      },
      clearAllCookies: function () {
        WebCookieManager.clearAllCookiesSync();
        return asyncResult(arguments, undefined);
      },
      clearSessionCookieSync: function () {},
      clearSessionCookie: function () { return asyncResult(arguments, undefined); },
      saveCookieAsync: function () { return asyncResult(arguments, undefined); },
      putAcceptCookieEnabled: function () {},
      isCookieAllowed: function () { return true; },
      putAcceptThirdPartyCookieEnabled: function () {},
      isThirdPartyCookieAllowed: function () { return true; }
    });

    var msgTypeEnum = { NOT_SUPPORT: 0, STRING: 1, NUMBER: 2, BOOLEAN: 3, ARRAY_BUFFER: 4, ARRAY: 5, ERROR: 6 };
    var hitTestEnum = { EditText: 0, Email: 1, HttpAnchor: 2, HttpAnchorImg: 3, Img: 4, Map: 5, Phone: 6, Unknown: 7 };
    var GeolocationPermissions = makeDualWebClass({
      allowGeolocation: function () {},
      deleteGeolocation: function () {},
      deleteAllGeolocation: function () {},
      getAccessibleGeolocation: function () { return asyncResult(arguments, true); },
      getStoredGeolocation: function () { return asyncResult(arguments, []); }
    });
    var WebDataBase = makeDualWebClass({
      existHttpAuthCredentials: function () { return false; },
      deleteHttpAuthCredentials: function () {},
      saveHttpAuthCredentials: function () {},
      getHttpAuthCredentials: function () { return []; }
    });
    var WebStorage = makeDualWebClass({
      getOrigins: function () { return asyncResult(arguments, []); },
      getOriginQuota: function () { return asyncResult(arguments, 0); },
      getOriginUsage: function () { return asyncResult(arguments, 0); },
      deleteOrigin: function () {},
      deleteAllData: function () {}
    });
    function WebDownloadDelegate() {}
    WebDownloadDelegate.prototype = {
      onBeforeDownload: function () {},
      onDownloadUpdated: function () {},
      onDownloadFinish: function () {},
      onDownloadFailed: function () {}
    };
    function WebDownloadItem() {}
    WebDownloadItem.prototype = {
      getGuid: function () { return ''; },
      getCurrentSpeed: function () { return 0; },
      getPercentComplete: function () { return 0; },
      getTotalBytes: function () { return 0; },
      getReceivedBytes: function () { return 0; },
      getState: function () { return 0; },
      getLastErrorCode: function () { return 0; },
      getMethod: function () { return 'GET'; },
      getMimeType: function () { return ''; },
      getUrl: function () { return ''; },
      getSuggestedFileName: function () { return ''; },
      getFullPath: function () { return ''; },
      start: function () {},
      cancel: function () {},
      pause: function () {},
      resume: function () {},
      serialize: function () { return new Uint8Array(0); }
    };
    WebDownloadItem.deserialize = function () { return new WebDownloadItem(); };
    var WebDownloadManager = makeDualWebClass({
      setDownloadDelegate: function () {},
      resumeDownload: function () {}
    });
    function WebMessageExt() {
      this._type = 1;
      this._val = '';
    }
    WebMessageExt.prototype = {
      getType: function () { return this._type; },
      setType: function (t) { this._type = Number(t || 0); },
      getString: function () { return typeof this._val === 'string' ? this._val : String(this._val || ''); },
      setString: function (v) { this._type = 1; this._val = String(v == null ? '' : v); },
      getNumber: function () { return Number(this._val || 0); },
      setNumber: function (v) { this._type = 2; this._val = Number(v || 0); },
      getBoolean: function () { return !!this._val; },
      setBoolean: function (v) { this._type = 3; this._val = !!v; },
      getArrayBuffer: function () { return this._val instanceof ArrayBuffer ? this._val : new ArrayBuffer(0); },
      setArrayBuffer: function (v) { this._type = 4; this._val = v; },
      getArray: function () { return Array.isArray(this._val) ? this._val : []; },
      setArray: function (v) { this._type = 5; this._val = Array.isArray(v) ? v : []; },
      getError: function () { return { errorName: '', errorMsg: '' }; },
      setError: function (v) { this._type = 6; this._val = v; }
    };
    function WebCustomKeyboardController() {}
    WebCustomKeyboardController.prototype = { close: function () {} };
    var AdsBlockManager = makeDualWebClass({
      setAdsBlockRules: function () {},
      addAdsBlockDisallowedList: function () {},
      removeAdsBlockDisallowedList: function () {},
      clearAdsBlockDisallowedList: function () {},
      addAdsBlockAllowedList: function () {},
      removeAdsBlockAllowedList: function () {},
      clearAdsBlockAllowedList: function () {}
    });
    function ProxyConfig() {}
    ProxyConfig.prototype = {
      insertProxyRule: function () {},
      insertDirectRule: function () {},
      insertBypassRule: function () {},
      bypassHostnamesWithoutPeriod: function () {},
      clearImplicitRules: function () {},
      enableReverseBypass: function () {},
      getBypassRules: function () { return []; },
      getProxyRules: function () { return []; },
      isReverseBypassEnabled: function () { return false; }
    };
    var ProxyController = makeDualWebClass({
      applyProxyOverride: function () {},
      removeProxyOverride: function () {}
    });
    function PdfData() {}
    PdfData.prototype = { pdfArrayBuffer: function () { return new Uint8Array(0); } };
    function WebSchemeHandlerRequest() {}
    WebSchemeHandlerRequest.prototype = {
      getRequestUrl: function () { return ''; },
      getRequestMethod: function () { return 'GET'; },
      getHeader: function () { return []; },
      isRequestGesture: function () { return false; },
      isMainFrame: function () { return false; },
      isRedirect: function () { return false; },
      getRequestResourceType: function () { return 0; },
      getFrameUrl: function () { return ''; },
      getHttpBodyStream: function () { return null; }
    };

    return wrapWithFallback('@ohos.web.webview', {
      WebviewController: WebviewController,
      WebCookieManager: WebCookieManager,
      GeolocationPermissions: GeolocationPermissions,
      WebDataBase: WebDataBase,
      WebStorage: WebStorage,
      WebDownloadDelegate: WebDownloadDelegate,
      WebDownloadItem: WebDownloadItem,
      WebDownloadManager: WebDownloadManager,
      WebMessageExt: WebMessageExt,
      WebCustomKeyboardController: WebCustomKeyboardController,
      AdsBlockManager: AdsBlockManager,
      ProxyConfig: ProxyConfig,
      ProxyController: ProxyController,
      PdfData: PdfData,
      WebSchemeHandlerRequest: WebSchemeHandlerRequest,
      WebResourceResponse: WebResourceResponse,
      JsMessageType: msgTypeEnum,
      WebMessageType: msgTypeEnum,
      WebLayoutMode: { NONE: 0, FIT_CONTENT: 1 },
      WebHitTestType: hitTestEnum,
      HitTestType: hitTestEnum,
      MixedMode: { All: 0, Compatible: 1, None: 2 },
      CacheMode: { Default: 0, None: 1, Online: 2, Only: 3 },
      OverScrollMode: { NEVER: 0, ALWAYS: 1 },
      FileSelectorMode: { FileOpenMode: 0, FileOpenMultipleMode: 1, FileOpenFolderMode: 2, FileSaveMode: 3 },
      WebDarkMode: { Off: 0, On: 1, Auto: 2 },
      RenderMode: { ASYNC_RENDER: 0, SYNC_RENDER: 1 },
      ProtectedResourceType: { MIDI_SYSEX: 'TYPE_MIDI_SYSEX', VIDEO_CAPTURE: 'TYPE_VIDEO_CAPTURE', AUDIO_CAPTURE: 'TYPE_AUDIO_CAPTURE', SENSOR: 'TYPE_SENSOR' },
      SslError: { Invalid: 0, HostMismatch: 1, DateInvalid: 2, Untrusted: 3 },
      WebKeyboardAvoidMode: { RESIZE_VISUAL: 0, RESIZE_CONTENT: 1, OVERLAYS_CONTENT: 2 },
      WebHttpBodyStream: function () {},
      WebSchemeHandler: function () { return { onRequestStart: function () {}, onRequestStop: function () {} }; },
      WebSchemeHandlerResponse: function () { return wrapWithFallback('WebSchemeHandlerResponse', {}); },
      BackForwardCacheOptions: function () {},
      BackForwardCacheSupportedFeatures: function () {}
    });
  };

  // 5.14 @ohos.util / @ohos.uri / @ohos.url / @ohos.util.json
  OHOS_MODULES['util'] = function () {
    function TextEncoder(encoding) { this.encoding = String(encoding || 'utf-8').toLowerCase(); }
    TextEncoder.create = function (encoding) { return new TextEncoder(encoding); };
    TextEncoder.prototype.encode = function (s) { return utf8Encode(s === undefined || s === null ? '' : String(s)); };
    TextEncoder.prototype.encodeInto = function (s) { return utf8Encode(s === undefined || s === null ? '' : String(s)); };
    TextEncoder.prototype.encodeIntoUint8Array = function (s, dest) {
      var b = utf8Encode(s === undefined || s === null ? '' : String(s));
      var n = Math.min(b.length, dest.length);
      dest.set(b.subarray(0, n));
      return { read: String(s || '').length, written: n };
    };
    function TextDecoder(encoding, opts) { this.encoding = String(encoding || 'utf-8').toLowerCase(); this._opts = opts || {}; }
    TextDecoder.create = function (encoding, opts) { return new TextDecoder(encoding, opts); };
    TextDecoder.prototype.decode = function (input) { return utf8Decode(input); };
    TextDecoder.prototype.decodeWithStream = function (input) { return utf8Decode(input); };
    TextDecoder.prototype.decodeToString = function (input) { return utf8Decode(input); };
    if (typeof G.TextEncoder !== 'function') { try { G.TextEncoder = TextEncoder; } catch (_) {} }
    if (typeof G.TextDecoder !== 'function') { try { G.TextDecoder = TextDecoder; } catch (_) {} }
    if (typeof G.atob !== 'function') {
      try {
        G.atob = function (s) {
          var bytes = base64DecodeBytes(s);
          var out = '';
          for (var i = 0; i < bytes.length; i++) out += String.fromCharCode(bytes[i]);
          return out;
        };
      } catch (_) {}
    }
    if (typeof G.btoa !== 'function') {
      try {
        G.btoa = function (s) {
          var str = String(s || '');
          var bytes = new Uint8Array(str.length);
          for (var i = 0; i < str.length; i++) bytes[i] = str.charCodeAt(i) & 0xff;
          return base64EncodeBytes(bytes);
        };
      } catch (_) {}
    }

    function Base64Helper() {}
    Base64Helper.prototype.encodeToStringSync = function (arr, options) {
      var s = base64EncodeBytes(arr);
      if (options === 1 || options === 3) s = s.replace(/\+/g, '-').replace(/\//g, '_');
      if (options === 3) s = s.replace(/=+$/, '');
      return s;
    };
    Base64Helper.prototype.encodeSync = function (arr, options) { return utf8Encode(this.encodeToStringSync(arr, options)); };
    Base64Helper.prototype.decodeSync = function (input) { return base64DecodeBytes(typeof input === 'string' ? input : utf8Decode(input)); };
    Base64Helper.prototype.encode = function (arr, options) { return Promise.resolve(this.encodeSync(arr, options)); };
    Base64Helper.prototype.encodeToString = function (arr, options) { return Promise.resolve(this.encodeToStringSync(arr, options)); };
    Base64Helper.prototype.decode = function (input, options) { return Promise.resolve(this.decodeSync(input, options)); };

    function LRUCache(capacity) {
      this._cap = capacity || 64;
      this._map = new Map();
      this._matchCount = 0;
      this._missCount = 0;
      this._putCount = 0;
      this._removalCount = 0;
      this._createCount = 0;
    }
    LRUCache.prototype.get = function (k) {
      if (!this._map.has(k)) {
        this._missCount++;
        return undefined;
      }
      this._matchCount++;
      var v = this._map.get(k);
      this._map.delete(k);
      this._map.set(k, v);
      return v;
    };
    LRUCache.prototype.put = function (k, v) {
      this._putCount++;
      if (this._map.has(k)) {
        this._map.delete(k);
      } else if (this._map.size >= this._cap) {
        var oldestKey = this._map.keys().next().value;
        var oldestVal = this._map.get(oldestKey);
        this._map.delete(oldestKey);
        this._removalCount++;
        if (typeof this.afterRemoval === 'function') {
          try { this.afterRemoval(true, oldestKey, oldestVal, v); } catch (_) {}
        }
      }
      this._map.set(k, v);
      return v;
    };
    LRUCache.prototype.remove = function (k) {
      if (!this._map.has(k)) return undefined;
      var v = this._map.get(k);
      this._map.delete(k);
      this._removalCount++;
      if (typeof this.afterRemoval === 'function') {
        try { this.afterRemoval(false, k, v, null); } catch (_) {}
      }
      return v;
    };
    LRUCache.prototype.contains = function (k) { return this._map.has(k); };
    LRUCache.prototype.clear = function () { this._map.clear(); };
    LRUCache.prototype.isEmpty = function () { return this._map.size === 0; };
    LRUCache.prototype.getCapacity = function () { return this._cap; };
    LRUCache.prototype.updateCapacity = function (newCap) {
      var n = Number(newCap);
      if (!(n > 0)) return;
      this._cap = n;
      while (this._map.size > this._cap) {
        var oldestKey = this._map.keys().next().value;
        var oldestVal = this._map.get(oldestKey);
        this._map.delete(oldestKey);
        this._removalCount++;
        if (typeof this.afterRemoval === 'function') {
          try { this.afterRemoval(true, oldestKey, oldestVal, null); } catch (_) {}
        }
      }
    };
    LRUCache.prototype.keys = function () { return Array.from(this._map.keys()); };
    LRUCache.prototype.values = function () { return Array.from(this._map.values()); };
    LRUCache.prototype.entries = function () { return this._map.entries(); };
    if (typeof Symbol !== 'undefined' && Symbol.iterator) {
      LRUCache.prototype[Symbol.iterator] = function () { return this._map.entries(); };
    }
    LRUCache.prototype.afterRemoval = function () {};
    LRUCache.prototype.getMatchCount = function () { return this._matchCount; };
    LRUCache.prototype.getMissCount = function () { return this._missCount; };
    LRUCache.prototype.getPutCount = function () { return this._putCount; };
    LRUCache.prototype.getRemovalCount = function () { return this._removalCount; };
    LRUCache.prototype.getCreateCount = function () { return this._createCount; };
    LRUCache.prototype.toString = function () { return 'LRUCache[maxSize=' + this._cap + ',hits=' + this._matchCount + ',misses=' + this._missCount + ']'; };
    Object.defineProperty(LRUCache.prototype, 'length', { get: function () { return this._map.size; } });

    return wrapWithFallback('@ohos.util', {
      TextEncoder: TextEncoder,
      TextDecoder: TextDecoder,
      Base64Helper: Base64Helper,
      Base64: Base64Helper,
      LRUCache: LRUCache,
      generateRandomUUID: function () { return genUUID(); },
      generateRandomBinaryUUID: function () { return randomBytes(16); },
      format: function (fmt) {
        var args = Array.prototype.slice.call(arguments, 1);
        var idx = 0;
        return String(fmt).replace(/%[sdifjoO%]/g, function (m) {
          if (m === '%%') return '%';
          if (idx >= args.length) return m;
          var a = args[idx++];
          return m === '%j' ? JSON.stringify(a) : String(a);
        });
      },
      printf: function () { return OHOS_MODULES['util']().format.apply(null, arguments); },
      getHash: (function () {
        var objIds = typeof WeakMap === 'function' ? new WeakMap() : null;
        var nextId = 100001;
        return function getHash(obj) {
          if (obj === null || (typeof obj !== 'object' && typeof obj !== 'function')) return 0;
          if (objIds) {
            var id = objIds.get(obj);
            if (id === undefined) {
              id = nextId++;
              objIds.set(obj, id);
            }
            return id;
          }
          return nextId++;
        };
      })(),
      types: (function () {
        var typeChecks = {
          isAnyArrayBuffer: function (v) { return v instanceof ArrayBuffer || (typeof SharedArrayBuffer !== 'undefined' && v instanceof SharedArrayBuffer); },
          isArrayBufferView: function (v) { return ArrayBuffer.isView(v); },
          isArrayBuffer: function (v) { return v instanceof ArrayBuffer; },
          isSharedArrayBuffer: function (v) { return typeof SharedArrayBuffer !== 'undefined' && v instanceof SharedArrayBuffer; },
          isDataView: function (v) { return v instanceof DataView; },
          isTypedArray: function (v) { return ArrayBuffer.isView(v) && !(v instanceof DataView); },
          isUint8Array: function (v) { return v instanceof Uint8Array; },
          isUint8ClampedArray: function (v) { return v instanceof Uint8ClampedArray; },
          isInt8Array: function (v) { return v instanceof Int8Array; },
          isInt16Array: function (v) { return v instanceof Int16Array; },
          isUint16Array: function (v) { return v instanceof Uint16Array; },
          isInt32Array: function (v) { return v instanceof Int32Array; },
          isUint32Array: function (v) { return v instanceof Uint32Array; },
          isFloat32Array: function (v) { return v instanceof Float32Array; },
          isFloat64Array: function (v) { return v instanceof Float64Array; },
          isBigInt64Array: function (v) { return typeof BigInt64Array !== 'undefined' && v instanceof BigInt64Array; },
          isBigUint64Array: function (v) { return typeof BigUint64Array !== 'undefined' && v instanceof BigUint64Array; },
          isDate: function (v) { return v instanceof Date; },
          isMap: function (v) { return v instanceof Map; },
          isSet: function (v) { return v instanceof Set; },
          isWeakMap: function (v) { return v instanceof WeakMap; },
          isWeakSet: function (v) { return v instanceof WeakSet; },
          isPromise: function (v) { return !!v && typeof v.then === 'function'; },
          isRegExp: function (v) { return v instanceof RegExp; },
          isNativeError: function (v) { return v instanceof Error; },
          isBooleanObject: function (v) { return v instanceof Boolean; },
          isNumberObject: function (v) { return v instanceof Number; },
          isStringObject: function (v) { return v instanceof String; },
          isBoxedPrimitive: function (v) { return v instanceof Boolean || v instanceof Number || v instanceof String; },
          isArgumentsObject: function (v) { return Object.prototype.toString.call(v) === '[object Arguments]'; },
          isAsyncFunction: function (v) { return Object.prototype.toString.call(v) === '[object AsyncFunction]'; },
          isGeneratorFunction: function (v) { return Object.prototype.toString.call(v) === '[object GeneratorFunction]'; },
          isMapIterator: function (v) { return Object.prototype.toString.call(v) === '[object Map Iterator]'; },
          isSetIterator: function (v) { return Object.prototype.toString.call(v) === '[object Set Iterator]'; },
          isProxy: function () { return false; },
          isExternal: function () { return false; }
        };
        function Types() {}
        var tks = Object.keys(typeChecks);
        for (var ti = 0; ti < tks.length; ti++) {
          var tk = tks[ti];
          Types.prototype[tk] = typeChecks[tk];
          Types[tk] = typeChecks[tk];
        }
        return Types;
      })()
    });
  };

  OHOS_MODULES['uri'] = function () {
    function safeDecode(v) {
      if (v === undefined || v === null) return '';
      try { return decodeURIComponent(String(v)); } catch (_) { return String(v); }
    }
    function safeEncode(v) {
      if (v === undefined || v === null) return '';
      try { return encodeURIComponent(String(v)); } catch (_) { return String(v); }
    }
    function parseQueryPairs(q) {
      var res = [];
      if (!q) return res;
      var parts = String(q).split('&');
      for (var i = 0; i < parts.length; i++) {
        if (!parts[i]) continue;
        var eq = parts[i].indexOf('=');
        if (eq >= 0) {
          res.push([parts[i].slice(0, eq), parts[i].slice(eq + 1)]);
        } else {
          res.push([parts[i], '']);
        }
      }
      return res;
    }
    function buildUriString(u) {
      var out = '';
      if (u.scheme) out += u.scheme + ':';
      if (u.encodedAuthority) {
        out += '//' + u.encodedAuthority;
      } else if (u._hasSlashes) {
        out += '//';
      }
      if (u.encodedPath) out += u.encodedPath;
      if (u.encodedQuery) out += '?' + u.encodedQuery;
      if (u.encodedFragment) out += '#' + u.encodedFragment;
      return out;
    }
    function normalizePath(p) {
      if (!p) return '';
      var isAbs = p.charAt(0) === '/';
      var trailing = p.length > 1 && p.charAt(p.length - 1) === '/';
      var parts = p.split('/');
      var stack = [];
      for (var i = 0; i < parts.length; i++) {
        var seg = parts[i];
        if (!seg || seg === '.') continue;
        if (seg === '..') {
          if (stack.length > 0 && stack[stack.length - 1] !== '..') stack.pop();
          else if (!isAbs) stack.push('..');
        } else {
          stack.push(seg);
        }
      }
      var res = (isAbs ? '/' : '') + stack.join('/');
      if (trailing && res && res.charAt(res.length - 1) !== '/') res += '/';
      return res;
    }

    function URI(str) {
      var s = String(str === undefined || str === null ? '' : str);
      this._raw = s;
      var m = s.match(/^(?:([a-zA-Z][a-zA-Z0-9+.-]*):)?(\/\/(?:([^@\/]*)@)?([^\/:?#]*)(?::(\d+))?)?([^?#]*)(?:\?([^#]*))?(?:#(.*))?$/);
      this.scheme = m && m[1] ? m[1] : '';
      this._hasSlashes = !!(m && m[2]);
      this.encodedUserInfo = m && m[3] !== undefined ? m[3] : '';
      this.userInfo = safeDecode(this.encodedUserInfo);
      this.host = m && m[4] !== undefined ? m[4] : '';
      this.port = m && m[5] ? String(m[5]) : '-1';
      this.encodedPath = m && m[6] !== undefined ? m[6] : (m ? '' : s);
      this.path = safeDecode(this.encodedPath);
      this.encodedQuery = m && m[7] !== undefined ? m[7] : '';
      this.query = safeDecode(this.encodedQuery);
      this.encodedFragment = m && m[8] !== undefined ? m[8] : '';
      this.fragment = safeDecode(this.encodedFragment);
      var auth = '';
      if (this.encodedUserInfo) auth += this.encodedUserInfo + '@';
      if (this.host) auth += this.host;
      if (this.port !== '-1') auth += ':' + this.port;
      this.encodedAuthority = auth;
      this.authority = safeDecode(auth);
      this.encodedSSP = (this._hasSlashes ? ('//' + this.encodedAuthority) : '') + this.encodedPath + (this.encodedQuery ? ('?' + this.encodedQuery) : '');
      this.ssp = safeDecode(this.encodedSSP);
    }
    URI.prototype.toString = function () { return this._raw; };
    URI.prototype.equals = function (other) { return !!(other && other.toString() === this._raw); };
    URI.prototype.equalsTo = function (other) { return this.equals(other); };
    URI.prototype.checkIsAbsolute = function () { return !!this.scheme; };
    URI.prototype.checkRelative = function () { return !this.scheme; };
    URI.prototype.checkOpaque = function () { return !!this.scheme && !this._hasSlashes && this.encodedPath.charAt(0) !== '/'; };
    URI.prototype.checkHierarchical = function () { return !this.checkOpaque(); };
    URI.prototype.normalize = function () {
      var next = {
        scheme: this.scheme,
        _hasSlashes: this._hasSlashes,
        encodedAuthority: this.encodedAuthority,
        encodedPath: normalizePath(this.encodedPath),
        encodedQuery: this.encodedQuery,
        encodedFragment: this.encodedFragment
      };
      return new URI(buildUriString(next));
    };
    URI.prototype.clearQuery = function () {
      var next = {
        scheme: this.scheme,
        _hasSlashes: this._hasSlashes,
        encodedAuthority: this.encodedAuthority,
        encodedPath: this.encodedPath,
        encodedQuery: '',
        encodedFragment: this.encodedFragment
      };
      return new URI(buildUriString(next));
    };
    URI.prototype.addQueryValue = function (key, value) {
      var pair = safeEncode(key) + '=' + safeEncode(value);
      var q = this.encodedQuery ? (this.encodedQuery + '&' + pair) : pair;
      var next = {
        scheme: this.scheme,
        _hasSlashes: this._hasSlashes,
        encodedAuthority: this.encodedAuthority,
        encodedPath: this.encodedPath,
        encodedQuery: q,
        encodedFragment: this.encodedFragment
      };
      return new URI(buildUriString(next));
    };
    URI.prototype.addEncodedSegment = function (seg) {
      var s = String(seg || '');
      var p = this.encodedPath || '';
      if (p && p.charAt(p.length - 1) !== '/' && s.charAt(0) !== '/') p += '/';
      p += s;
      var next = {
        scheme: this.scheme,
        _hasSlashes: this._hasSlashes,
        encodedAuthority: this.encodedAuthority,
        encodedPath: p,
        encodedQuery: this.encodedQuery,
        encodedFragment: this.encodedFragment
      };
      return new URI(buildUriString(next));
    };
    URI.prototype.getQueryValue = function (key) {
      var pairs = parseQueryPairs(this.encodedQuery);
      for (var i = 0; i < pairs.length; i++) {
        if (safeDecode(pairs[i][0]) === key || pairs[i][0] === key) {
          return safeDecode(pairs[i][1]);
        }
      }
      return null;
    };
    URI.prototype.getQueryValues = function (key) {
      var pairs = parseQueryPairs(this.encodedQuery);
      var vals = [];
      for (var i = 0; i < pairs.length; i++) {
        if (safeDecode(pairs[i][0]) === key || pairs[i][0] === key) {
          vals.push(safeDecode(pairs[i][1]));
        }
      }
      return vals;
    };
    URI.prototype.getQueryNames = function () {
      var pairs = parseQueryPairs(this.encodedQuery);
      var seen = Object.create(null);
      var names = [];
      for (var i = 0; i < pairs.length; i++) {
        var k = safeDecode(pairs[i][0]);
        if (!seen[k]) {
          seen[k] = true;
          names.push(k);
        }
      }
      // 兼容 OHOS HashSet 接口 (has/isEmpty/values) 与原生 JS Array 迭代 (for..of)
      names.has = function (x) { return names.indexOf(x) >= 0; };
      names.isEmpty = function () { return names.length === 0; };
      return names;
    };
    URI.prototype.getBooleanQueryValue = function (key, defaultVal) {
      var v = this.getQueryValue(key);
      if (v === null || v === '') return !!defaultVal;
      var low = String(v).toLowerCase();
      return low !== 'false' && low !== '0';
    };
    URI.prototype.getSegment = function () {
      if (!this.path) return [];
      return this.path.split('/').filter(function (x) { return x.length > 0; });
    };
    URI.prototype.getLastSegment = function () {
      var segs = this.getSegment();
      return segs.length > 0 ? segs[segs.length - 1] : '';
    };
    return wrapWithFallback('@ohos.uri', { URI: URI });
  };

  OHOS_MODULES['url'] = function () {
    function safeDecodeQueryPart(s) {
      var str = String(s || '').replace(/\+/g, ' ');
      try { return decodeURIComponent(str); } catch (_) { return str; }
    }
    function URLParams(init, onChange) {
      this._entries = [];
      this._onChange = typeof onChange === 'function' ? onChange : null;
      if (typeof init === 'string') {
        var s = init.charAt(0) === '?' ? init.slice(1) : init;
        if (s) {
          var parts = s.split('&');
          for (var i = 0; i < parts.length; i++) {
            var part = parts[i];
            if (!part) continue;
            var eq = part.indexOf('=');
            if (eq >= 0) {
              this._entries.push([safeDecodeQueryPart(part.slice(0, eq)), safeDecodeQueryPart(part.slice(eq + 1))]);
            } else {
              this._entries.push([safeDecodeQueryPart(part), '']);
            }
          }
        }
      } else if (init && typeof init === 'object') {
        if (Array.isArray(init)) {
          for (var ai = 0; ai < init.length; ai++) {
            if (Array.isArray(init[ai]) && init[ai].length >= 2) {
              this._entries.push([String(init[ai][0]), String(init[ai][1])]);
            }
          }
        } else if (Array.isArray(init._entries)) {
          for (var ei = 0; ei < init._entries.length; ei++) {
            this._entries.push([init._entries[ei][0], init._entries[ei][1]]);
          }
        } else {
          var ks = Object.keys(init);
          for (var ki = 0; ki < ks.length; ki++) {
            this._entries.push([ks[ki], String(init[ks[ki]])]);
          }
        }
      }
    }
    URLParams.prototype._notify = function () {
      if (typeof this._onChange === 'function') {
        try { this._onChange(this.toString()); } catch (_) {}
      }
    };
    URLParams.prototype.append = function (k, v) {
      this._entries.push([String(k), String(v)]); this._notify();
    };
    URLParams.prototype.get = function (k) {
      for (var i = 0; i < this._entries.length; i++) if (this._entries[i][0] === k) return this._entries[i][1];
      return null;
    };
    URLParams.prototype.getAll = function (k) {
      return this._entries.filter(function (e) { return e[0] === k; }).map(function (e) { return e[1]; });
    };
    URLParams.prototype.has = function (k) { return this.get(k) !== null; };
    URLParams.prototype.set = function (k, v) {
      var found = false;
      var next = [];
      for (var i = 0; i < this._entries.length; i++) {
        if (this._entries[i][0] === k) {
          if (!found) {
            next.push([String(k), String(v)]);
            found = true;
          }
        } else {
          next.push(this._entries[i]);
        }
      }
      if (!found) next.push([String(k), String(v)]);
      this._entries = next;
      this._notify();
    };
    URLParams.prototype.delete = function (k) {
      this._entries = this._entries.filter(function (e) { return e[0] !== k; });
      this._notify();
    };
    URLParams.prototype.forEach = function (fn) { this._entries.forEach(function (e) { fn(e[1], e[0], this); }, this); };
    URLParams.prototype.entries = function () { return this._entries.slice()[Symbol.iterator](); };
    URLParams.prototype.keys = function () { return this._entries.map(function (e) { return e[0]; })[Symbol.iterator](); };
    URLParams.prototype.values = function () { return this._entries.map(function (e) { return e[1]; })[Symbol.iterator](); };
    URLParams.prototype.sort = function () {
      this._entries.sort(function (a, b) { return a[0] < b[0] ? -1 : (a[0] > b[0] ? 1 : 0); });
      this._notify();
    };
    URLParams.prototype[Symbol.iterator] = function () { return this.entries(); };
    URLParams.prototype.toString = function () {
      return this._entries.map(function (e) { return encodeURIComponent(e[0]) + '=' + encodeURIComponent(e[1]); }).join('&');
    };

    var _SPECIAL_SCHEMES = { 'http:': 1, 'https:': 1, 'ws:': 1, 'wss:': 1, 'ftp:': 1, 'file:': 1 };
    function _makeInvalidUrlError(raw) {
      var err = new Error('Syntax error. Invalid url string: ' + String(raw));
      err.code = 10200002;
      return err;
    }
    function URL(input, base) {
      var rawInput = (input === undefined || input === null) ? '' : String(input).trim();
      var hasScheme = /^[a-zA-Z][a-zA-Z0-9+.-]*:/.test(rawInput);
      if (!hasScheme) {
        if (base !== undefined && base !== null && String(base).trim() !== '') {
          var bStr = String(base).trim();
          if (!/^[a-zA-Z][a-zA-Z0-9+.-]*:/.test(bStr)) {
            throw _makeInvalidUrlError(bStr);
          }
          var bUri = new (OHOS_MODULES['uri']().URI)(bStr);
          var bOrigin = (bUri.scheme ? (bUri.scheme.toLowerCase() + ':') : 'https:') + '//' + (bUri.host || '') + (bUri.port && bUri.port !== '-1' ? (':' + bUri.port) : '');
          if (rawInput.charAt(0) === '/') {
            rawInput = bOrigin + rawInput;
          } else {
            var bPath = bUri.encodedPath || '/';
            var slashIdx = bPath.lastIndexOf('/');
            var dir = slashIdx >= 0 ? bPath.slice(0, slashIdx + 1) : '/';
            rawInput = bOrigin + dir + rawInput;
          }
        } else {
          // Per OpenHarmony @ohos.url / WHATWG URL spec, empty or schemeless URLs without base MUST throw 10200002.
          // Otherwise routers (e.g. Douyin EzRouter HandleUrlIntercept) turn "" into "https:///" and break getParamByName!
          throw _makeInvalidUrlError(rawInput);
        }
      }
      var u = new (OHOS_MODULES['uri']().URI)(rawInput);
      var self = this;
      var _protocol = u.scheme ? (u.scheme.toLowerCase() + ':') : 'https:';
      this.username = '';
      this.password = '';
      var _hostname = u.host || '';
      var _port = u.port === '-1' ? '' : (u.port || '');
      // Preserve percent-encoded path/query/fragment per OpenHarmony @ohos.url & WHATWG URL spec.
      // Only special schemes default an empty pathname to '/'; custom schemes (e.g. aweme://mainPage)
      // keep '' so protocol + '//' + host + pathname matches route keys without a spurious trailing '/'.
      var _pathname = u.encodedPath || (_SPECIAL_SCHEMES[_protocol] ? '/' : '');
      var _search = u.encodedQuery ? ('?' + u.encodedQuery) : '';
      var _hash = u.encodedFragment ? ('#' + u.encodedFragment) : '';
      var _getHost = function () {
        return _port ? (_hostname + ':' + _port) : _hostname;
      };
      var _rebuildHref = function () {
        var auth = self.username ? (self.username + (self.password ? (':' + self.password) : '') + '@') : '';
        var h = _getHost();
        return _protocol + '//' + auth + h + _pathname + _search + _hash;
      };
      var _params = new URLParams(u.encodedQuery || '', function (serialized) {
        _search = serialized ? ('?' + serialized) : '';
      });
      Object.defineProperties(this, {
        protocol: {
          enumerable: true, configurable: true,
          get: function () { return _protocol; },
          set: function (v) {
            var s = String(v || '').trim().replace(/:+$/, '');
            if (s) _protocol = s.toLowerCase() + ':';
          }
        },
        hostname: {
          enumerable: true, configurable: true,
          get: function () { return _hostname; },
          set: function (v) { _hostname = String(v || ''); }
        },
        port: {
          enumerable: true, configurable: true,
          get: function () { return _port; },
          set: function (v) {
            var s = String(v === undefined || v === null ? '' : v);
            _port = (s === '-1') ? '' : s;
          }
        },
        host: {
          enumerable: true, configurable: true,
          get: function () { return _getHost(); },
          set: function (v) {
            var s = String(v || '');
            var ci = s.lastIndexOf(':');
            if (ci >= 0 && s.indexOf(']') < ci) {
              _hostname = s.slice(0, ci);
              _port = s.slice(ci + 1);
            } else {
              _hostname = s;
              _port = '';
            }
          }
        },
        origin: {
          enumerable: true, configurable: true,
          get: function () { return _protocol + '//' + _getHost(); }
        },
        pathname: {
          enumerable: true, configurable: true,
          get: function () { return _pathname; },
          set: function (v) {
            var s = String(v === undefined || v === null ? '' : v);
            if (!s) {
              _pathname = _SPECIAL_SCHEMES[_protocol] ? '/' : '';
            } else {
              _pathname = s.charAt(0) === '/' ? s : ('/' + s);
            }
          }
        },
        search: {
          enumerable: true, configurable: true,
          get: function () { return _search; },
          set: function (v) {
            var s = String(v || '');
            _search = s ? (s.charAt(0) === '?' ? s : ('?' + s)) : '';
            _params = new URLParams(_search, function (serialized) {
              _search = serialized ? ('?' + serialized) : '';
            });
          }
        },
        hash: {
          enumerable: true, configurable: true,
          get: function () { return _hash; },
          set: function (v) { var s = String(v || ''); _hash = s ? (s.charAt(0) === '#' ? s : ('#' + s)) : ''; }
        },
        params: {
          enumerable: true, configurable: true,
          get: function () { return _params; }
        },
        href: {
          enumerable: true, configurable: true,
          get: function () { return _rebuildHref(); },
          set: function (v) {
            var s = String(v || '').trim();
            if (!/^[a-zA-Z][a-zA-Z0-9+.-]*:/.test(s)) throw _makeInvalidUrlError(s);
            var nu = new (OHOS_MODULES['uri']().URI)(s);
            _protocol = nu.scheme ? (nu.scheme.toLowerCase() + ':') : 'https:';
            _hostname = nu.host || '';
            _port = nu.port === '-1' ? '' : (nu.port || '');
            _pathname = nu.encodedPath || (_SPECIAL_SCHEMES[_protocol] ? '/' : '');
            _search = nu.encodedQuery ? ('?' + nu.encodedQuery) : '';
            _hash = nu.encodedFragment ? ('#' + nu.encodedFragment) : '';
            _params = new URLParams(nu.encodedQuery || '', function (serialized) {
              _search = serialized ? ('?' + serialized) : '';
            });
          }
        }
      });
    }
    URL.parseURL = function (input, base) {
      return new URL(input, base);
    };
    URL.prototype.toString = function () { return this.href; };
    URL.prototype.toJSON = function () { return this.href; };

    return wrapWithFallback('@ohos.url', { URL: URL, URLParams: URLParams });
  };

  function parseJsonWithBigInt(text, reviver, options) {
    var mode = (options && typeof options === 'object') ? Number(options.bigIntMode || 0) : 0;
    if (mode === 1 || mode === 2) {
      var s = String(text);
      var tag = '__HAPSIM_PBI_';
      var transformed = s.replace(/"(?:\\.|[^"\\])*"|(-?\d+(?:\.\d+)?(?:[eE][+-]?\d+)?)/g, function (m, num) {
        if (!num) return m;
        if (num.indexOf('.') >= 0 || num.indexOf('e') >= 0 || num.indexOf('E') >= 0) return m;
        if (mode === 2 || num.length >= 16) {
          var nVal = Number(num);
          if (mode === 2 || !Number.isSafeInteger(nVal)) {
            return '"' + tag + num + '"';
          }
        }
        return m;
      });
      return JSON.parse(transformed, function (k, v) {
        var cur = v;
        if (typeof cur === 'string' && cur.indexOf(tag) === 0) {
          try { cur = BigInt(cur.slice(tag.length)); } catch (_) {}
        }
        return typeof reviver === 'function' ? reviver.call(this, k, cur) : cur;
      });
    }
    return JSON.parse(text, reviver);
  }

  function stringifyJsonWithBigInt(val, replacer, space) {
    var hasBigInt = false;
    var biTag = '__HAPSIM_BI_9f7e_';
    var biEnd = '_IB__';
    var effectiveReplacer = Array.isArray(replacer) ? function (k, v) {
      if (k !== '' && !Array.isArray(this) && replacer.indexOf(k) < 0) return undefined;
      if (typeof v === 'bigint') { hasBigInt = true; return biTag + v.toString() + biEnd; }
      return v;
    } : function (k, v) {
      var cur = typeof replacer === 'function' ? replacer.call(this, k, v) : v;
      if (typeof cur === 'bigint') { hasBigInt = true; return biTag + cur.toString() + biEnd; }
      return cur;
    };
    var s = JSON.stringify(val, effectiveReplacer, space);
    if (hasBigInt && typeof s === 'string') {
      s = s.replace(/"__HAPSIM_BI_9f7e_(-?\d+)_IB__"/g, '$1');
    }
    return s;
  }

  OHOS_MODULES['util.json'] = function () {
    return wrapWithFallback('@ohos.util.json', {
      BigIntMode: { DEFAULT: 0, PARSE_AS_BIGINT: 1, ALWAYS_PARSE_AS_BIGINT: 2 },
      parse: function (text, reviver, options) {
        return parseJsonWithBigInt(text, reviver, options);
      },
      stringify: function (val, replacer, space) {
        return stringifyJsonWithBigInt(val, replacer, space);
      },
      has: function (obj, prop) { return !!obj && Object.prototype.hasOwnProperty.call(obj, prop); },
      remove: function (obj, prop) { if (obj) delete obj[prop]; }
    });
  };

  // 5.14b @ohos.brightness (Douyin feed_core/live_feature_impl refreshScreenBrightness)
  var _screenBrightnessVal = 128;
  var _screenBrightnessMode = 0;
  var _screenKeepOn = false;
  OHOS_MODULES['brightness'] = function () {
    return wrapWithFallback('@ohos.brightness', {
      getValue: function (opts) {
        if (opts && typeof opts.success === 'function') {
          try { opts.success({ value: _screenBrightnessVal }); } catch (_) {}
        }
        if (opts && typeof opts.complete === 'function') {
          try { opts.complete(); } catch (_) {}
        }
        return _screenBrightnessVal;
      },
      setValue: function (opts) {
        if (typeof opts === 'number') {
          _screenBrightnessVal = Math.max(0, Math.min(255, Math.round(opts)));
          return;
        }
        if (opts && typeof opts === 'object') {
          if (typeof opts.value === 'number' && !isNaN(opts.value)) {
            _screenBrightnessVal = Math.max(0, Math.min(255, Math.round(opts.value)));
          }
          if (typeof opts.success === 'function') { try { opts.success(); } catch (_) {} }
          if (typeof opts.complete === 'function') { try { opts.complete(); } catch (_) {} }
        }
      },
      getMode: function (opts) {
        if (opts && typeof opts.success === 'function') {
          try { opts.success({ mode: _screenBrightnessMode }); } catch (_) {}
        }
        if (opts && typeof opts.complete === 'function') {
          try { opts.complete(); } catch (_) {}
        }
        return _screenBrightnessMode;
      },
      setMode: function (opts) {
        if (opts && typeof opts === 'object') {
          if (typeof opts.mode === 'number') _screenBrightnessMode = opts.mode;
          if (typeof opts.success === 'function') { try { opts.success(); } catch (_) {} }
          if (typeof opts.complete === 'function') { try { opts.complete(); } catch (_) {} }
        }
      },
      setKeepScreenOn: function (opts) {
        if (opts && typeof opts === 'object') {
          if (typeof opts.keepScreenOn === 'boolean') _screenKeepOn = opts.keepScreenOn;
          if (typeof opts.success === 'function') { try { opts.success(); } catch (_) {} }
          if (typeof opts.complete === 'function') { try { opts.complete(); } catch (_) {} }
        }
      }
    });
  };

  // 5.15 @ohos.i18n & @ohos.intl
  OHOS_MODULES['i18n'] = function () {
    return wrapWithFallback('@ohos.i18n', {
      System: {
        getSystemLanguage: function () { return CFG.language; },
        getSystemLanguages: function () { return [CFG.locale || 'zh-Hans-CN', 'zh-Hans', 'en-Latn-US']; },
        getSystemCountries: function () { return ['CN', 'HK', 'TW', 'US']; },
        isSuggested: function () { return true; },
        getDisplayLanguage: function (lang) { return String(lang || CFG.language); },
        getDisplayCountry: function (c) { return String(c || CFG.region); },
        getSystemRegion: function () { return CFG.region; },
        getSystemLocale: function () { return CFG.locale; },
        getSystemLocaleInstance: function () { return { language: CFG.language, region: CFG.region, baseName: CFG.locale }; },
        getAppPreferredLanguage: function () { return CFG.language; },
        setAppPreferredLanguage: function () {},
        is24HourClock: function () { return true; },
        isRTL: function () { return false; },
        getPreferredLanguageList: function () { return [CFG.locale, 'zh-Hans', 'en-US']; },
        getFirstPreferredLanguage: function () { return CFG.locale; },
        getUsingLocalDigit: function () { return false; }
      },
      getTimeZone: function (id) {
        return {
          getID: function () { return id || CFG.timezone; },
          getDisplayName: function () { return 'China Standard Time'; },
          getRawOffset: function () { return 28800000; },
          getOffset: function () { return 28800000; }
        };
      },
      isRTL: function () { return false; },
      Unicode: {
        isDigit: function (c) { return /^[0-9]$/.test(c); },
        isSpaceChar: function (c) { return /^\s$/.test(c); },
        isWhitespace: function (c) { return /^\s$/.test(c); },
        isRTL: function () { return false; }
      },
      I18NUtil: { unitConvert: function (from, to, val) { return String(val); } },
      getCalendar: function () { return wrapWithFallback('i18n.Calendar', { getTimeInMillis: function () { return Date.now(); } }); }
    });
  };

  OHOS_MODULES['intl'] = function () {
    function Locale(loc) {
      var s = String(loc || CFG.locale);
      this.baseName = s;
      this.language = s.split('-')[0] || 'zh';
      this.region = s.indexOf('CN') >= 0 ? 'CN' : '';
      this.script = s.indexOf('Hans') >= 0 ? 'Hans' : '';
      this.toString = function () { return s; };
    }
    function NumberFormat(loc, opts) {
      this._opts = opts || {};
      this.format = function (n) { return String(Number(n)); };
      this.resolvedOptions = function () { return Object.assign({ locale: CFG.locale, numberingSystem: 'latn' }, this._opts); };
    }
    function DateTimeFormat(loc, opts) {
      this._opts = opts || {};
      this.format = function (d) { return new Date(d || Date.now()).toISOString(); };
      this.resolvedOptions = function () { return Object.assign({ locale: CFG.locale, timeZone: CFG.timezone }, this._opts); };
    }
    function Collator() {
      this.compare = function (a, b) { return String(a) < String(b) ? -1 : (String(a) > String(b) ? 1 : 0); };
    }
    return wrapWithFallback('@ohos.intl', {
      Locale: Locale, NumberFormat: NumberFormat, DateTimeFormat: DateTimeFormat, Collator: Collator
    });
  };

  // 5.16 @ohos.systemparameter & @ohos.systemParameterEnhance (Used by Calculator & major apps!)
  var sysParams = Object.assign(Object.create(null), {
    'const.product.model': CFG.device.productModel,
    'const.product.brand': CFG.device.brand,
    'const.product.name': CFG.device.marketName,
    'const.product.software.version': CFG.device.displayVersion,
    'const.product.cpu.abilist': CFG.device.abiList || 'arm64-v8a',
    'const.product.board': CFG.device.hardwareModel || 'HL2BREAL80M',
    'const.product.graphics.gles': 'OpenGL ES 3.2',
    'const.product.ram': '12GB',
    'const.ohos.apiversion': String(CFG.device.sdkApiVersion),
    'const.ohos.fullname': CFG.device.osFullName,
    'const.ohos.releasetype': CFG.device.osReleaseType,
    'const.build.characteristics': 'default',
    'const.security.developermode.state': 'false',
    'persist.hdc.jdwp': '0',
    'persist.global.language': 'zh-Hans',
    'persist.global.locale': 'zh-Hans-CN',
    'persist.sys.ohos.font_scale': '1.0'
  });
  function makeSysParamMod(modName) {
    return wrapWithFallback(modName, {
      getSync: function (key, defVal) {
        if (Object.prototype.hasOwnProperty.call(sysParams, key)) return sysParams[key];
        return defVal !== undefined ? String(defVal) : '';
      },
      get: function (key, defOrCb) {
        var val = Object.prototype.hasOwnProperty.call(sysParams, key) ? sysParams[key] : (typeof defOrCb === 'string' ? defOrCb : '');
        return asyncResult(arguments, val);
      },
      setSync: function (key, val) { sysParams[String(key)] = String(val); },
      set: function (key, val) { sysParams[String(key)] = String(val); return asyncResult(arguments, undefined); }
    });
  }
  OHOS_MODULES['systemparameter'] = function () { return makeSysParamMod('@ohos.systemparameter'); };
  OHOS_MODULES['systemParameterEnhance'] = function () { return makeSysParamMod('@ohos.systemParameterEnhance'); };

  // 5.17 High-Frequency System / Hardware / File / Concurrency Modules
  // Full in-memory + hapsim_storage-backed @ohos.file.fs & @ohos.fileio engine:
  // Replaces Previewer's broken jsMockSystemPlugin mock where fs.read() returned non-zero
  // forever without advancing EOF (starving Ctrip's JS event loop in an infinite read/write copy loop!).
  var vfsFiles = Object.create(null); // normPath -> { bytes: Uint8Array, mtime: number, ctime: number, atime: number, ino: number }
  var vfsDirs = Object.create(null);  // normPath -> { mtime: number, ctime: number, ino: number }
  var vfsFds = Object.create(null);   // fd -> { fd, path, offset, mode, closed }
  var vfsNextFd = 100000;
  var vfsNextIno = 1000;

  (function initDefaultVfsDirs() {
    var nowSec = Math.floor(Date.now() / 1000);
    var roots = [
      '/', '/data', '/data/storage', '/data/storage/el1', '/data/storage/el1/bundle',
      '/data/storage/el2', '/data/storage/el2/base', '/data/storage/el2/base/files',
      '/data/storage/el2/base/cache', '/data/storage/el2/base/temp',
      '/data/storage/el2/base/preferences', '/data/storage/el2/base/database',
      '/data/storage/el2/distributedfiles', '/data/storage/el2/cloud',
      '/proc', '/sys', '/sys/devices', '/sys/devices/system', '/sys/devices/system/cpu',
      '/sys/devices/system/cpu/cpu0', '/sys/devices/system/cpu/cpu0/cpufreq',
      '/sys/devices/system/cpu/cpu1', '/sys/devices/system/cpu/cpu2',
      '/sys/devices/system/cpu/cpu3', '/sys/devices/system/cpu/cpu4',
      '/sys/devices/system/cpu/cpu5', '/sys/devices/system/cpu/cpu6',
      '/sys/devices/system/cpu/cpu7',
      '/system', '/system/lib64'
    ];
    for (var i = 0; i < roots.length; i++) {
      vfsDirs[roots[i]] = { mtime: nowSec, ctime: nowSec, ino: vfsNextIno++ };
    }
    var putVirtFile = function (path, text) {
      vfsFiles[path] = {
        bytes: utf8Encode(text),
        mtime: nowSec,
        ctime: nowSec,
        atime: nowSec,
        ino: vfsNextIno++
      };
    };
    putVirtFile('/proc/meminfo',
      'MemTotal:       12582912 kB\n' +
      'MemFree:         4194304 kB\n' +
      'MemAvailable:    8388608 kB\n' +
      'Buffers:          262144 kB\n' +
      'Cached:          3145728 kB\n' +
      'SwapCached:            0 kB\n' +
      'SwapTotal:       4194304 kB\n' +
      'SwapFree:        4194304 kB\n'
    );
    var cpuBlocks = [];
    for (var ci = 0; ci < 8; ci++) {
      cpuBlocks.push(
        'processor\t: ' + ci + '\n' +
        'BogoMIPS\t: 38.40\n' +
        'Features\t: fp asimd evtstrm aes pmull sha1 sha2 crc32 atomics fphp asimdhp\n' +
        'CPU implementer\t: 0x48\n' +
        'CPU architecture: 8\n' +
        'CPU variant\t: 0x0\n' +
        'CPU part\t: 0xd01\n' +
        'CPU revision\t: 0\n'
      );
    }
    cpuBlocks.push('Hardware\t: Kirin9010\n');
    putVirtFile('/proc/cpuinfo', cpuBlocks.join('\n'));
    putVirtFile('/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq', '2400000\n');
    putVirtFile('/sys/devices/system/cpu/present', '0-7\n');
    putVirtFile('/sys/devices/system/cpu/possible', '0-7\n');
    putVirtFile('/sys/devices/system/cpu/online', '0-7\n');
    putVirtFile('/system/lib64/libc.so', 'ELF64\n');
  })();

  function vfsNormPath(p) {
    var s = String(p == null ? '' : p).trim();
    if (!s) return '/';
    if (s.indexOf('file://') === 0) {
      s = s.replace(/^file:\/\/[^\/]*/, '');
      if (!s) s = '/';
    }
    var parts = s.split('/');
    var stack = [];
    for (var i = 0; i < parts.length; i++) {
      var seg = parts[i];
      if (!seg || seg === '.') continue;
      if (seg === '..') { if (stack.length) stack.pop(); }
      else stack.push(seg);
    }
    return '/' + stack.join('/');
  }

  function vfsParentDir(normP) {
    if (!normP || normP === '/') return '/';
    var idx = normP.lastIndexOf('/');
    return idx <= 0 ? '/' : normP.slice(0, idx);
  }

  function vfsBaseName(normP) {
    if (!normP || normP === '/') return '';
    var idx = normP.lastIndexOf('/');
    return idx < 0 ? normP : normP.slice(idx + 1);
  }

  function vfsEnsureParents(normP) {
    var nowSec = Math.floor(Date.now() / 1000);
    var parts = normP.split('/').filter(Boolean);
    var cur = '';
    for (var i = 0; i < parts.length - 1; i++) {
      cur += '/' + parts[i];
      if (!vfsDirs[cur]) vfsDirs[cur] = { mtime: nowSec, ctime: nowSec, ino: vfsNextIno++ };
    }
  }

  function vfsStorageKey(normP) {
    // Map sandbox-relative paths cleanly to hapsim_storage for persistence across restarts
    var clean = normP.replace(/^\/+/, '');
    var m = clean.match(/(?:^|\/)(el[12]\/.+)$/);
    if (m) return 'vfs/' + m[1];
    return 'vfs/_abs/' + clean.replace(/\.\./g, '_');
  }

  function vfsLoadFromStorageIfMissing(normP) {
    if (vfsFiles[normP]) return vfsFiles[normP];
    var st = getHapsimStorage();
    // 1. Prefer real sandbox POSIX disk via hapsim_storage.fsReadBytesSync (shares disk seamlessly with C++ ELFs!)
    if (st && typeof st.fsReadBytesSync === 'function') {
      try {
        var ab = st.fsReadBytesSync(normP);
        if (ab && ab instanceof ArrayBuffer) {
          var hostSt = typeof st.fsStatSync === 'function' ? st.fsStatSync(normP) : null;
          var mt = (hostSt && typeof hostSt.mtime === 'number' && hostSt.mtime > 0)
            ? Math.floor(hostSt.mtime) : Math.floor(Date.now() / 1000);
          vfsEnsureParents(normP);
          vfsFiles[normP] = {
            bytes: new Uint8Array(ab),
            mtime: mt,
            ctime: (hostSt && hostSt.ctime) ? Math.floor(hostSt.ctime) : mt,
            atime: (hostSt && hostSt.atime) ? Math.floor(hostSt.atime) : mt,
            ino: vfsNextIno++
          };
          return vfsFiles[normP];
        }
        // Handle genuine 0-byte files on POSIX disk even if a host NAPI binding returns null for empty ArrayBuffer
        if (typeof st.fsStatSync === 'function') {
          var zeroSt = st.fsStatSync(normP);
          if (zeroSt && zeroSt.isFile && zeroSt.size === 0) {
            var zmt = (typeof zeroSt.mtime === 'number' && zeroSt.mtime > 0)
              ? Math.floor(zeroSt.mtime) : Math.floor(Date.now() / 1000);
            vfsEnsureParents(normP);
            vfsFiles[normP] = {
              bytes: new Uint8Array(0),
              mtime: zmt,
              ctime: zeroSt.ctime ? Math.floor(zeroSt.ctime) : zmt,
              atime: zeroSt.atime ? Math.floor(zeroSt.atime) : zmt,
              ino: vfsNextIno++
            };
            return vfsFiles[normP];
          }
        }
      } catch (_) {}
    }
    // 2. Fallback to legacy Base64 VFS storage (when fsReadBytesSync is not present)
    if (st && typeof st.readFileSync === 'function') {
      try {
        var rel = vfsStorageKey(normP);
        var b64 = st.readFileSync(rel);
        if (typeof b64 === 'string' && b64.indexOf('__HAPSIM_VFS_B64__:') === 0) {
          var bytes = base64DecodeBytes(b64.slice(19));
          var nowSec = Math.floor(Date.now() / 1000);
          vfsEnsureParents(normP);
          vfsFiles[normP] = { bytes: bytes, mtime: nowSec, ctime: nowSec, atime: nowSec, ino: vfsNextIno++ };
          return vfsFiles[normP];
        }
      } catch (_) {}
    }
    return null;
  }

  var _vfsDirtyTimers = Object.create(null);
  function vfsSchedulePersist(normP) {
    if (_vfsDirtyTimers[normP]) return;
    var flush = function () {
      delete _vfsDirtyTimers[normP];
      var f = vfsFiles[normP];
      if (f && f._dirty) {
        f._dirty = false;
        vfsPersistFile(normP);
      }
    };
    if (typeof setTimeout === 'function') {
      _vfsDirtyTimers[normP] = setTimeout(flush, 16);
    } else {
      _vfsDirtyTimers[normP] = 1;
      Promise.resolve().then(flush);
    }
  }

  function vfsFlushNow(normP) {
    if (_vfsDirtyTimers[normP]) {
      if (typeof clearTimeout === 'function' && _vfsDirtyTimers[normP] !== 1) {
        try { clearTimeout(_vfsDirtyTimers[normP]); } catch (_) {}
      }
      delete _vfsDirtyTimers[normP];
    }
    var f = vfsFiles[normP];
    if (f) {
      f._dirty = false;
      vfsPersistFile(normP);
    }
  }

  function vfsPersistFile(normP) {
    var f = vfsFiles[normP];
    if (!f) return;
    var st = getHapsimStorage();
    // 1. Write genuine raw bytes directly to real sandbox POSIX disk so C++ ELFs (e.g. native ELF libs) see them!
    if (st && typeof st.fsWriteBytesSync === 'function') {
      try {
        var sliceBuf = f.bytes.buffer.slice(f.bytes.byteOffset, f.bytes.byteOffset + f.bytes.byteLength);
        if (st.fsWriteBytesSync(normP, sliceBuf, false)) {
          return;
        }
      } catch (_) {}
    }
    if (f.bytes.byteLength > 2 * 1024 * 1024) return;
    if (st && typeof st.writeFileSync === 'function') {
      try {
        st.writeFileSync(vfsStorageKey(normP), '__HAPSIM_VFS_B64__:' + base64EncodeBytes(f.bytes));
      } catch (_) {}
    }
  }

  function vfsDeletePersisted(normP) {
    var st = getHapsimStorage();
    if (st && typeof st.fsUnlinkSync === 'function') {
      try { st.fsUnlinkSync(normP); } catch (_) {}
    }
    if (st && typeof st.deleteFileSync === 'function') {
      try { st.deleteFileSync(vfsStorageKey(normP)); } catch (_) {}
    }
  }

  function vfsMakeErr(code, msg) {
    var e = new Error(msg);
    e.code = code;
    return e;
  }

  function vfsToUint8(data) {
    if (typeof data === 'string') return utf8Encode(data);
    if (data instanceof Uint8Array) return data;
    if (data instanceof ArrayBuffer) return new Uint8Array(data);
    if (ArrayBuffer.isView(data)) return new Uint8Array(data.buffer, data.byteOffset, data.byteLength);
    return new Uint8Array(0);
  }

  function vfsToTargetView(buf) {
    if (buf instanceof Uint8Array) return buf;
    if (buf instanceof ArrayBuffer) return new Uint8Array(buf);
    if (ArrayBuffer.isView(buf)) return new Uint8Array(buf.buffer, buf.byteOffset, buf.byteLength);
    return new Uint8Array(0);
  }

  function vfsResolveBundleFallback(normP) {
    // Expose read-only bundle archive/package paths (e.g. /data/storage/el1/bundle/entry.hap)
    // to JS @ohos.file.fs lstatSync/statSync/accessSync (fixes native bundle archive stat ENOENT).
    if (typeof normP !== 'string' || !normP) return null;
    var isBundleRoot =
      normP === '/data/storage/el1/bundle' ||
      normP === '/data/app/el1/bundle' ||
      normP === '/data/app/el1/bundle/public';
    if (isBundleRoot) {
      return { isDir: true, size: 4096, mtime: 1766620800, ctime: 1766620800, atime: 1766620800, ino: 1001 };
    }
    var inBundle =
      normP.indexOf('/data/storage/el1/bundle/') === 0 ||
      normP.indexOf('/data/app/el1/bundle/public/') === 0;
    if (!inBundle) return null;
    var h = 2166136261;
    for (var i = 0; i < normP.length; i++) {
      h ^= normP.charCodeAt(i);
      h = Math.imul(h, 16777619) >>> 0;
    }
    var ino = (h & 0x7fffffff) || 2001;
    if (/\.(?:hap|hsp|so|abc|json|index|map|dat|pak)$/i.test(normP)) {
      var sz = /\.(?:hap|hsp)$/i.test(normP) ? 16777216 : 65536;
      return { isDir: false, size: sz, mtime: 1766620800, ctime: 1766620800, atime: 1766620800, ino: ino };
    }
    if (/\/(?:libs|arm64-v8a|ets|resources|rawfile|resfile)$/.test(normP) ||
        /^\/data\/storage\/el1\/bundle\/[^\/]+$/.test(normP) ||
        /^\/data\/app\/el1\/bundle\/public\/[^\/]+$/.test(normP)) {
      return { isDir: true, size: 4096, mtime: 1766620800, ctime: 1766620800, atime: 1766620800, ino: ino };
    }
    return null;
  }

  function vfsHostStat(normP) {
    var st = getHapsimStorage();
    if (st && typeof st.fsStatSync === 'function') {
      try {
        var hs = st.fsStatSync(normP);
        if (hs && typeof hs === 'object' && (hs.isFile || hs.isDirectory)) {
          return {
            isDir: !!hs.isDirectory,
            size: Number(hs.size || 0),
            mtime: Math.floor(Number(hs.mtime || 0)),
            ctime: Math.floor(Number(hs.ctime || hs.mtime || 0)),
            atime: Math.floor(Number(hs.atime || hs.mtime || 0)),
            mode: Number(hs.mode || (hs.isDirectory ? 0o40755 : 0o100644)),
            ino: vfsNextIno++
          };
        }
      } catch (_) {}
    }
    return null;
  }

  function vfsMakeStat(normP) {
    // 1. Always prefer real host sandbox stat so st_mtime matches C++ POSIX stat(hapPath) bit-for-bit!
    var hs = vfsHostStat(normP);
    if (hs) {
      var hIsDir = !!hs.isDir;
      return {
        ino: hs.ino || 1,
        mode: hs.mode || (hIsDir ? 0o40755 : 0o100644),
        uid: 20020001,
        gid: 20020001,
        size: hs.size,
        atime: hs.atime,
        mtime: hs.mtime,
        ctime: hs.ctime,
        atimeNs: hs.atime * 1e9,
        mtimeNs: hs.mtime * 1e9,
        ctimeNs: hs.ctime * 1e9,
        location: 1,
        isBlockDevice: function () { return false; },
        isCharacterDevice: function () { return false; },
        isDirectory: function () { return hIsDir; },
        isFIFO: function () { return false; },
        isFile: function () { return !hIsDir; },
        isSocket: function () { return false; },
        isSymbolicLink: function () { return false; }
      };
    }
    var f = vfsLoadFromStorageIfMissing(normP);
    var d = vfsDirs[normP];
    var fb = (!f && !d) ? vfsResolveBundleFallback(normP) : null;
    if (!f && !d && !fb) throw vfsMakeErr(13900002, 'No such file or directory: ' + normP);
    var isDir = fb ? !!fb.isDir : (!f && !!d);
    var meta = f || d || fb;
    var sz = fb ? fb.size : (f ? f.bytes.byteLength : 4096);
    return {
      ino: meta.ino || 1,
      mode: isDir ? 0o40755 : 0o100644,
      uid: 20020001,
      gid: 20020001,
      size: sz,
      atime: meta.atime || meta.mtime || 0,
      mtime: meta.mtime || 0,
      ctime: meta.ctime || 0,
      atimeNs: (meta.atime || meta.mtime || 0) * 1e9,
      mtimeNs: (meta.mtime || 0) * 1e9,
      ctimeNs: (meta.ctime || 0) * 1e9,
      location: 1,
      isBlockDevice: function () { return false; },
      isCharacterDevice: function () { return false; },
      isDirectory: function () { return isDir; },
      isFIFO: function () { return false; },
      isFile: function () { return !isDir; },
      isSocket: function () { return false; },
      isSymbolicLink: function () { return false; }
    };
  }

  function vfsResolveFd(fileOrFd) {
    if (typeof fileOrFd === 'number') return vfsFds[fileOrFd] || null;
    if (fileOrFd && typeof fileOrFd === 'object' && typeof fileOrFd.fd === 'number') {
      return vfsFds[fileOrFd.fd] || null;
    }
    return null;
  }

  function vfsOpenSync(pathOrFd, mode) {
    if (typeof pathOrFd === 'number') {
      var existing = vfsFds[pathOrFd];
      if (!existing) throw vfsMakeErr(13900008, 'Bad file descriptor: ' + pathOrFd);
      return vfsOpenSync(existing.path, mode !== undefined ? mode : existing.mode);
    }
    var normP = vfsNormPath(pathOrFd);
    var m = typeof mode === 'number' ? mode : 0;
    var f = vfsLoadFromStorageIfMissing(normP);
    var nowSec = Math.floor(Date.now() / 1000);
    var wantCreate = !!(m & 0x40) || !!(m & 0x1) || !!(m & 0x2);
    if (!f) {
      if (!wantCreate) {
        throw vfsMakeErr(13900002, 'No such file or directory: ' + normP);
      }
      vfsEnsureParents(normP);
      f = { bytes: new Uint8Array(0), mtime: nowSec, ctime: nowSec, atime: nowSec, ino: vfsNextIno++ };
      vfsFiles[normP] = f;
      vfsPersistFile(normP);
    } else if (m & 0x200 /* TRUNC */) {
      f.bytes = new Uint8Array(0);
      f.mtime = nowSec;
      vfsPersistFile(normP);
    }
    var fd = vfsNextFd++;
    var initOff = (m & 0x400 /* APPEND */) ? f.bytes.byteLength : 0;
    vfsFds[fd] = { fd: fd, path: normP, offset: initOff, mode: m, closed: false };
    return {
      fd: fd,
      path: normP,
      name: vfsBaseName(normP),
      getParent: function () { return vfsParentDir(normP); },
      tryLock: function () {},
      lock: function () { return asyncResult(arguments, undefined); },
      unlock: function () {}
    };
  }

  function makeBadFdError() {
    var err = new Error('Bad file descriptor');
    err.code = 13900008;
    return err;
  }

  function vfsReadSync(fd, arrayBuffer, options) {
    var entry = vfsResolveFd(fd);
    if (!entry || entry.closed) throw makeBadFdError();
    var f = vfsFiles[entry.path];
    if (!f || !f.bytes) return 0;
    var dst = vfsToTargetView(arrayBuffer);
    if (dst.byteLength === 0) return 0;
    var opts = (options && typeof options === 'object') ? options : null;
    var hasExplicitOff = !!(opts && typeof opts.offset === 'number' && opts.offset >= 0);
    var pos = hasExplicitOff ? opts.offset : entry.offset;
    if (pos >= f.bytes.byteLength) return 0; // Strict EOF = 0!
    var maxLen = (opts && typeof opts.length === 'number' && opts.length >= 0)
      ? Math.min(opts.length, dst.byteLength) : dst.byteLength;
    if (maxLen <= 0) return 0;
    var avail = Math.min(maxLen, f.bytes.byteLength - pos);
    if (avail <= 0) return 0;
    dst.set(f.bytes.subarray(pos, pos + avail), 0);
    if (!hasExplicitOff) entry.offset = pos + avail;
    f.atime = Math.floor(Date.now() / 1000);
    return avail;
  }

  function vfsWriteSync(fd, buffer, options) {
    var entry = vfsResolveFd(fd);
    if (!entry || entry.closed) throw makeBadFdError();
    var f = vfsFiles[entry.path];
    if (!f) {
      var now0 = Math.floor(Date.now() / 1000);
      vfsEnsureParents(entry.path);
      f = { bytes: new Uint8Array(0), mtime: now0, ctime: now0, atime: now0, ino: vfsNextIno++ };
      vfsFiles[entry.path] = f;
    }
    var src = vfsToUint8(buffer);
    var opts = (options && typeof options === 'object') ? options : null;
    var writeLen = (opts && typeof opts.length === 'number' && opts.length >= 0)
      ? Math.min(opts.length, src.byteLength) : src.byteLength;
    var hasExplicitOff = !!(opts && typeof opts.offset === 'number' && opts.offset >= 0);
    var pos = hasExplicitOff ? opts.offset : ((entry.mode & 0x400) ? f.bytes.byteLength : entry.offset);
    var endPos = pos + writeLen;
    var curLen = f.bytes.byteLength;
    if (endPos > curLen) {
      var capBuf = f._buf;
      if (!capBuf || endPos > capBuf.byteLength) {
        var newCap = Math.max(capBuf ? capBuf.byteLength * 2 : curLen * 2, endPos, 4096);
        var grown = new Uint8Array(newCap);
        if (curLen > 0) grown.set(f.bytes, 0);
        f._buf = grown;
        capBuf = grown;
      }
      f.bytes = capBuf.subarray(0, endPos);
    }
    if (writeLen > 0) {
      f.bytes.set(src.subarray(0, writeLen), pos);
    }
    if (!hasExplicitOff) entry.offset = endPos;
    f.mtime = Math.floor(Date.now() / 1000);
    // Defer POSIX disk persistence until closeSync/flushSync or next tick so multi-MB chunked
    // writes (e.g. Ctrip TrainDatabaseHandler copyRawToFile ctrip_train.db) run in O(N) (~2ms)
    // instead of O(N^2) 28s GC storm!
    f._dirty = true;
    vfsSchedulePersist(entry.path);
    return writeLen;
  }

  function vfsCloseSync(fileOrFd) {
    var entry = vfsResolveFd(fileOrFd);
    if (!entry) return;
    entry.closed = true;
    vfsFlushNow(entry.path);
    delete vfsFds[entry.fd];
  }

  function vfsMkdirSync(path) {
    var normP = vfsNormPath(path);
    vfsEnsureParents(normP);
    if (!vfsDirs[normP]) {
      var nowSec = Math.floor(Date.now() / 1000);
      vfsDirs[normP] = { mtime: nowSec, ctime: nowSec, ino: vfsNextIno++ };
    }
    var st = getHapsimStorage();
    if (st && typeof st.fsMkdirSync === 'function') {
      try { st.fsMkdirSync(normP); } catch (_) {}
    }
  }

  function vfsIsDirectoryPath(normP) {
    if (normP === '/') return true;
    if (vfsDirs[normP]) return true;
    if (vfsFiles[normP]) return false;
    var hs = vfsHostStat(normP);
    if (hs && hs.isDir) return true;
    return false;
  }

  function vfsRmdirSync(path) {
    var normP = vfsNormPath(path);
    if (normP === '/') return;
    // Recursively remove host-disk children bottom-up first so POSIX rmdir() never hits ENOTEMPTY!
    var st = getHapsimStorage();
    if (st && typeof st.fsListDirSync === 'function') {
      try {
        var hostNames = st.fsListDirSync(normP);
        if (Array.isArray(hostNames)) {
          for (var h = 0; h < hostNames.length; h++) {
            var name = String(hostNames[h] || '');
            if (!name || name === '.' || name === '..') continue;
            var childP = normP + '/' + name;
            if (vfsIsDirectoryPath(childP)) {
              vfsRmdirSync(childP);
            } else {
              delete vfsFiles[childP];
              vfsDeletePersisted(childP);
            }
          }
        }
      } catch (_) {}
    }
    var prefix = normP + '/';
    var fkeys = Object.keys(vfsFiles);
    for (var i = 0; i < fkeys.length; i++) {
      if (fkeys[i] === normP || fkeys[i].indexOf(prefix) === 0) {
        vfsDeletePersisted(fkeys[i]);
        delete vfsFiles[fkeys[i]];
      }
    }
    var dkeys = Object.keys(vfsDirs);
    for (var j = 0; j < dkeys.length; j++) {
      if (dkeys[j] === normP || dkeys[j].indexOf(prefix) === 0) {
        if (dkeys[j] !== '/') delete vfsDirs[dkeys[j]];
      }
    }
    if (st && typeof st.fsUnlinkSync === 'function') {
      try { st.fsUnlinkSync(normP); } catch (_) {}
    }
  }

  function vfsUnlinkSync(path) {
    var normP = vfsNormPath(path);
    delete vfsFiles[normP];
    vfsDeletePersisted(normP);
  }

  function vfsCopyDirTreeSync(srcDir, dstDir) {
    var sp = vfsNormPath(srcDir);
    var dp = vfsNormPath(dstDir);
    if (sp === dp || dp.indexOf(sp + '/') === 0) return;
    vfsMkdirSync(dp);
    var children = vfsListFileSync(sp, { recursion: false });
    for (var i = 0; i < children.length; i++) {
      var name = String(children[i] || '');
      if (!name || name === '.' || name === '..') continue;
      var cSrc = sp + '/' + name;
      var cDst = dp + '/' + name;
      if (vfsIsDirectoryPath(cSrc)) {
        vfsCopyDirTreeSync(cSrc, cDst);
      } else {
        try { vfsCopyFileSync(cSrc, cDst); } catch (_) {}
      }
    }
  }

  function vfsRenameSync(oldPath, newPath) {
    var src = vfsNormPath(oldPath);
    var dst = vfsNormPath(newPath);
    if (src === dst) return;
    // Fast atomic POSIX rename(2) when backed by native hapsim_storage (preserves 0-byte files,
    // nested subdirs and runs in O(1) instead of reading/copying hundreds of files through JS heap).
    var st = getHapsimStorage();
    if (st && typeof st.fsRenameSync === 'function') {
      // Flush any pending dirty writes under src before renaming on disk
      var srcPfx = src + '/';
      var fkFlush = Object.keys(vfsFiles);
      for (var fi = 0; fi < fkFlush.length; fi++) {
        var k = fkFlush[fi];
        if ((k === src || k.indexOf(srcPfx) === 0) && vfsFiles[k] && vfsFiles[k]._dirty) {
          vfsFlushNow(k);
        }
      }
      try {
        if (st.fsRenameSync(src, dst)) {
          vfsEnsureParents(dst);
          var dstPfx = dst + '/';
          var fkMove = Object.keys(vfsFiles);
          for (var mi = 0; mi < fkMove.length; mi++) {
            var mk = fkMove[mi];
            if (mk === src) {
              vfsFiles[dst] = vfsFiles[mk];
              delete vfsFiles[mk];
            } else if (mk.indexOf(srcPfx) === 0) {
              vfsFiles[dstPfx + mk.slice(srcPfx.length)] = vfsFiles[mk];
              delete vfsFiles[mk];
            }
          }
          var dkMove = Object.keys(vfsDirs);
          for (var di = 0; di < dkMove.length; di++) {
            var dk = dkMove[di];
            if (dk === src) {
              vfsDirs[dst] = vfsDirs[dk];
              delete vfsDirs[dk];
            } else if (dk.indexOf(srcPfx) === 0) {
              vfsDirs[dstPfx + dk.slice(srcPfx.length)] = vfsDirs[dk];
              delete vfsDirs[dk];
            }
          }
          return;
        }
      } catch (_) {}
    }
    if (!vfsIsDirectoryPath(src)) {
      // Fast zero-heap-retention host-disk move when src is only on host disk (avoids pinning 20MB+ jsbundles in JS heap)
      if (!vfsFiles[src] && st && typeof st.fsReadBytesSync === 'function' && typeof st.fsWriteBytesSync === 'function') {
        try {
          var rawAb = st.fsReadBytesSync(src);
          if (rawAb && rawAb instanceof ArrayBuffer) {
            vfsEnsureParents(dst);
            if (st.fsWriteBytesSync(dst, rawAb, false)) {
              rawAb = null;
              delete vfsFiles[dst];
              vfsDeletePersisted(src);
              return;
            }
          }
        } catch (_) {}
      }
      var f = vfsLoadFromStorageIfMissing(src);
      if (f) {
        vfsEnsureParents(dst);
        vfsFiles[dst] = f;
        delete vfsFiles[src];
        vfsDeletePersisted(src);
        vfsPersistFile(dst);
        if (f.bytes && f.bytes.byteLength > 256 * 1024) {
          delete vfsFiles[dst];
        }
        return;
      }
    }
    if (vfsIsDirectoryPath(src)) {
      vfsCopyDirTreeSync(src, dst);
      vfsRmdirSync(src);
    }
  }

  function vfsMoveDirSync(src, dest, mode) {
    var sp = vfsNormPath(src);
    var dp = vfsNormPath(dest);
    if (sp === dp) return;
    var base = vfsBaseName(sp);
    // HarmonyOS fs.moveDirSync(src, dest, mode): when dest is an existing parent dir
    // (different basename from src), move src into dest/<basename(src)>; otherwise move directly to dest.
    var target = (vfsIsDirectoryPath(dp) && base && vfsBaseName(dp) !== base) ? (dp + '/' + base) : dp;
    if (mode === 3 && target !== sp && vfsIsDirectoryPath(target)) {
      vfsRmdirSync(target);
    }
    vfsRenameSync(sp, target);
  }

  function vfsCopyDirSync(src, dest, mode) {
    var sp = vfsNormPath(src);
    var dp = vfsNormPath(dest);
    if (sp === dp) return;
    var base = vfsBaseName(sp);
    var target = (vfsIsDirectoryPath(dp) && base && vfsBaseName(dp) !== base && mode !== undefined) ? (dp + '/' + base) : dp;
    vfsCopyDirTreeSync(sp, target);
  }

  function vfsCopyFileSync(srcArg, destArg) {
    // Fast zero-heap-retention host-disk copy for path->path when src is on host disk (prevents ArkVM GC thrashing on 10-20MB RN bundles!)
    if (typeof srcArg !== 'number' && typeof destArg !== 'number') {
      var srcNorm = vfsNormPath(srcArg);
      var dstNorm = vfsNormPath(destArg);
      var st = getHapsimStorage();
      if (!vfsFiles[srcNorm] && st && typeof st.fsReadBytesSync === 'function' && typeof st.fsWriteBytesSync === 'function') {
        try {
          var hostAb = st.fsReadBytesSync(srcNorm);
          if (hostAb && hostAb instanceof ArrayBuffer) {
            vfsEnsureParents(dstNorm);
            if (st.fsWriteBytesSync(dstNorm, hostAb, false)) {
              hostAb = null;
              delete vfsFiles[dstNorm];
              return;
            }
          }
        } catch (_) {}
      }
    }
    var srcBytes = null;
    if (typeof srcArg === 'number') {
      var se = vfsFds[srcArg];
      if (se && vfsFiles[se.path]) srcBytes = vfsFiles[se.path].bytes;
    } else {
      var sf = vfsLoadFromStorageIfMissing(vfsNormPath(srcArg));
      if (sf) srcBytes = sf.bytes;
    }
    if (!srcBytes) throw vfsMakeErr(13900002, 'No such file or directory: ' + String(srcArg));
    var copy = new Uint8Array(srcBytes.byteLength);
    copy.set(srcBytes);
    var nowSec = Math.floor(Date.now() / 1000);
    if (typeof destArg === 'number') {
      var de = vfsFds[destArg];
      if (!de) throw vfsMakeErr(13900008, 'Bad file descriptor: ' + destArg);
      vfsFiles[de.path] = { bytes: copy, mtime: nowSec, ctime: nowSec, atime: nowSec, ino: vfsNextIno++ };
      vfsPersistFile(de.path);
    } else {
      var dstP = vfsNormPath(destArg);
      vfsEnsureParents(dstP);
      vfsFiles[dstP] = { bytes: copy, mtime: nowSec, ctime: nowSec, atime: nowSec, ino: vfsNextIno++ };
      vfsPersistFile(dstP);
      if (copy.byteLength > 256 * 1024) {
        delete vfsFiles[dstP];
      }
    }
  }

  function vfsMatchWildcard(name, pattern) {
    var pat = String(pattern || '');
    var escaped = pat.replace(/[.+^${}()|[\]\\]/g, '\\$&').replace(/\*/g, '.*').replace(/\?/g, '.');
    try {
      return new RegExp('^' + escaped + '$').test(String(name || ''));
    } catch (_) {
      return String(name || '') === pat;
    }
  }

  function vfsListFileSync(path, options) {
    var normP = vfsNormPath(path);
    var opts = (options && typeof options === 'object') ? options : {};
    var recursion = !!opts.recursion;
    var listNum = typeof opts.listNum === 'number' && opts.listNum > 0 ? opts.listNum : 0;
    var filter = (opts.filter && typeof opts.filter === 'object') ? opts.filter : null;
    var suffixes = (filter && Array.isArray(filter.suffix) && filter.suffix.length > 0) ? filter.suffix : null;
    var displayNames = (filter && Array.isArray(filter.displayName) && filter.displayName.length > 0) ? filter.displayName : null;
    var hasSizeFilter = !!(filter && typeof filter.fileSizeOver === 'number' && filter.fileSizeOver >= 0);
    var fileSizeOver = hasSizeFilter ? filter.fileSizeOver : 0;
    var hasMtimeFilter = !!(filter && typeof filter.lastModifiedAfter === 'number' && filter.lastModifiedAfter > 0);
    var lastModifiedAfter = hasMtimeFilter ? filter.lastModifiedAfter : 0;
    var prefix = normP === '/' ? '/' : (normP + '/');
    var seen = Object.create(null);
    var out = [];

    function maybeAdd(fullP) {
      if (fullP.indexOf(prefix) !== 0 || fullP === normP) return;
      var rel = fullP.slice(prefix.length);
      if (!rel) return;
      var entryPath = fullP;
      if (!recursion) {
        var slash = rel.indexOf('/');
        if (slash >= 0) {
          rel = rel.slice(0, slash);
          entryPath = prefix + rel;
        }
      }
      // OpenHarmony @ohos.file.fs.listFileSync({ recursion: true }) spec:
      // recursive entries start with leading '/' (e.g. "/pkg/meta.json") so callers can do (dir + entry).
      var outRel = recursion ? ('/' + rel) : rel;
      if (seen[outRel]) return;
      if (suffixes || displayNames || hasSizeFilter || hasMtimeFilter) {
        var isDir = vfsIsDirectoryPath(entryPath);
        if (suffixes) {
          if (isDir) return;
          var matchedSuf = false;
          for (var s = 0; s < suffixes.length; s++) {
            var suf = String(suffixes[s] || '');
            if (rel.length >= suf.length && rel.slice(rel.length - suf.length) === suf) { matchedSuf = true; break; }
          }
          if (!matchedSuf) return;
        }
        if (displayNames) {
          var bn = vfsBaseName(entryPath);
          var matchedDn = false;
          for (var d = 0; d < displayNames.length; d++) {
            if (vfsMatchWildcard(bn, displayNames[d])) { matchedDn = true; break; }
          }
          if (!matchedDn) return;
        }
        if (hasSizeFilter || hasMtimeFilter) {
          var stInfo = null;
          try { stInfo = vfsMakeStat(entryPath); } catch (_) { stInfo = null; }
          if (!stInfo) return;
          if (hasSizeFilter && (isDir || stInfo.size <= fileSizeOver)) return;
          if (hasMtimeFilter && stInfo.mtime <= lastModifiedAfter) return;
        }
      }
      seen[outRel] = true;
      out.push(outRel);
    }

    var fkeys = Object.keys(vfsFiles);
    for (var i = 0; i < fkeys.length; i++) maybeAdd(fkeys[i]);
    var dkeys = Object.keys(vfsDirs);
    for (var j = 0; j < dkeys.length; j++) maybeAdd(dkeys[j]);
    var st = getHapsimStorage();
    if (st && typeof st.fsListDirSync === 'function') {
      var walkHost = function (dirPath) {
        try {
          var hostNames = st.fsListDirSync(dirPath);
          if (!Array.isArray(hostNames)) return;
          var dPrefix = dirPath === '/' ? '/' : (dirPath + '/');
          for (var h = 0; h < hostNames.length; h++) {
            var nm = String(hostNames[h] || '');
            if (!nm || nm === '.' || nm === '..') continue;
            var fullChild = dPrefix + nm;
            maybeAdd(fullChild);
            if (recursion && vfsIsDirectoryPath(fullChild)) {
              walkHost(fullChild);
            }
          }
        } catch (_) {}
      };
      walkHost(normP);
    }
    if (listNum > 0 && out.length > listNum) out = out.slice(0, listNum);
    return out;
  }

  function vfsCreateStreamFromFd(fd) {
    return {
      readSync: function (buf, opts) { return vfsReadSync(fd, buf, opts); },
      read: function (buf, opts) {
        var realOpts = (opts && typeof opts === 'object') ? opts : undefined;
        return asyncResult(arguments, function () { return vfsReadSync(fd, buf, realOpts); });
      },
      writeSync: function (buf, opts) { return vfsWriteSync(fd, buf, opts); },
      write: function (buf, opts) {
        var realOpts = (opts && typeof opts === 'object') ? opts : undefined;
        return asyncResult(arguments, function () { return vfsWriteSync(fd, buf, realOpts); });
      },
      flushSync: function () {
        var e = vfsFds[fd];
        if (e) vfsPersistFile(e.path);
      },
      flush: function () {
        var e = vfsFds[fd];
        if (e) vfsPersistFile(e.path);
        return asyncResult(arguments, undefined);
      },
      seek: function (offset, whence) {
        var e = vfsFds[fd];
        if (!e) return 0;
        var f = vfsFiles[e.path];
        var len = f ? f.bytes.byteLength : 0;
        var w = whence || 0;
        var next = w === 1 ? (e.offset + offset) : (w === 2 ? (len + offset) : offset);
        e.offset = Math.max(0, next);
        return e.offset;
      },
      closeSync: function () { vfsCloseSync(fd); },
      close: function () {
        vfsCloseSync(fd);
        return asyncResult(arguments, undefined);
      }
    };
  }

  function vfsModeStringToFlags(modeStr) {
    var ms = String(modeStr || 'r');
    var flags = 0;
    if (ms.indexOf('+') >= 0) flags |= 0x2;
    else if (ms.indexOf('w') >= 0 || ms.indexOf('a') >= 0) flags |= 0x1;
    if (ms.indexOf('w') >= 0) flags |= 0x40 | 0x200;
    if (ms.indexOf('a') >= 0) flags |= 0x40 | 0x400;
    return flags;
  }

  function buildFileFsModule(modLabel) {
    var OpenMode = {
      READ_ONLY: 0x0,
      WRITE_ONLY: 0x1,
      READ_WRITE: 0x2,
      CREATE: 0x40,
      TRUNC: 0x200,
      APPEND: 0x400,
      NONBLOCK: 0x800,
      DIR: 0x10000,
      NOFOLLOW: 0x20000,
      SYNC: 0x101000
    };
    var WhenceType = { SEEK_SET: 0, SEEK_CUR: 1, SEEK_END: 2 };
    var AccessModeType = { EXIST: 0, WRITE: 2, READ: 4, READ_WRITE: 6 };
    var AccessFlagType = { LOCAL: 0 };

    return wrapWithFallback(modLabel, {
      OpenMode: OpenMode,
      WhenceType: WhenceType,
      AccessModeType: AccessModeType,
      AccessFlagType: AccessFlagType,
      Location: { LOCAL: 1, CLOUD: 2 },
      accessSync: function (path) {
        var normP = vfsNormPath(path);
        return !!(vfsHostStat(normP) || vfsLoadFromStorageIfMissing(normP) || vfsDirs[normP] || vfsResolveBundleFallback(normP));
      },
      access: function (path) {
        return asyncResult(arguments, function () {
          var normP = vfsNormPath(path);
          return !!(vfsHostStat(normP) || vfsLoadFromStorageIfMissing(normP) || vfsDirs[normP] || vfsResolveBundleFallback(normP));
        });
      },
      openSync: function (path, mode) { return vfsOpenSync(path, mode); },
      open: function (path, mode) {
        var m = typeof mode === 'number' ? mode : 0;
        return asyncResult(arguments, function () { return vfsOpenSync(path, m); });
      },
      readSync: function (fd, buf, opts) { return vfsReadSync(fd, buf, opts); },
      read: function (fd, buf, opts) {
        var realOpts = (opts && typeof opts === 'object') ? opts : undefined;
        return asyncResult(arguments, function () { return vfsReadSync(fd, buf, realOpts); });
      },
      writeSync: function (fd, buf, opts) { return vfsWriteSync(fd, buf, opts); },
      write: function (fd, buf, opts) {
        var realOpts = (opts && typeof opts === 'object') ? opts : undefined;
        return asyncResult(arguments, function () { return vfsWriteSync(fd, buf, realOpts); });
      },
      closeSync: function (fileOrFd) { vfsCloseSync(fileOrFd); },
      close: function (fileOrFd) {
        return asyncResult(arguments, function () { vfsCloseSync(fileOrFd); return undefined; });
      },
      lseek: function (fd, offset, whence) {
        var e = vfsResolveFd(fd);
        if (!e) return 0;
        var f = vfsFiles[e.path];
        var len = f ? f.bytes.byteLength : 0;
        var w = whence || 0;
        var next = w === 1 ? (e.offset + offset) : (w === 2 ? (len + offset) : offset);
        e.offset = Math.max(0, next);
        return e.offset;
      },
      statSync: function (fileOrPath) {
        var e = vfsResolveFd(fileOrPath);
        return vfsMakeStat(e ? e.path : vfsNormPath(fileOrPath));
      },
      stat: function (fileOrPath) {
        return asyncResult(arguments, function () {
          var e = vfsResolveFd(fileOrPath);
          return vfsMakeStat(e ? e.path : vfsNormPath(fileOrPath));
        });
      },
      lstatSync: function (path) { return vfsMakeStat(vfsNormPath(path)); },
      lstat: function (path) {
        return asyncResult(arguments, function () { return vfsMakeStat(vfsNormPath(path)); });
      },
      mkdirSync: function (path) { vfsMkdirSync(path); },
      mkdir: function (path) {
        return asyncResult(arguments, function () { vfsMkdirSync(path); return undefined; });
      },
      rmdirSync: function (path) { vfsRmdirSync(path); },
      rmdir: function (path) {
        return asyncResult(arguments, function () { vfsRmdirSync(path); return undefined; });
      },
      unlinkSync: function (path) { vfsUnlinkSync(path); },
      unlink: function (path) {
        return asyncResult(arguments, function () { vfsUnlinkSync(path); return undefined; });
      },
      renameSync: function (oldPath, newPath) { vfsRenameSync(oldPath, newPath); },
      rename: function (oldPath, newPath) {
        return asyncResult(arguments, function () { vfsRenameSync(oldPath, newPath); return undefined; });
      },
      moveFileSync: function (src, dest) { vfsRenameSync(src, dest); },
      moveFile: function (src, dest) {
        return asyncResult(arguments, function () { vfsRenameSync(src, dest); return undefined; });
      },
      moveDirSync: function (src, dest, mode) { vfsMoveDirSync(src, dest, mode); },
      moveDir: function (src, dest, mode) {
        var realMode = typeof mode === 'number' ? mode : undefined;
        return asyncResult(arguments, function () { vfsMoveDirSync(src, dest, realMode); return undefined; });
      },
      copyFileSync: function (src, dest) { vfsCopyFileSync(src, dest); },
      copyFile: function (src, dest) {
        return asyncResult(arguments, function () { vfsCopyFileSync(src, dest); return undefined; });
      },
      copyDirSync: function (src, dest, mode) { vfsCopyDirSync(src, dest, mode); },
      copyDir: function (src, dest, mode) {
        var realMode = typeof mode === 'number' ? mode : undefined;
        return asyncResult(arguments, function () {
          vfsCopyDirSync(src, dest, realMode);
          return undefined;
        });
      },
      listFileSync: function (path, opts) { return vfsListFileSync(path, opts); },
      listFile: function (path, opts) {
        var realOpts = (opts && typeof opts === 'object') ? opts : undefined;
        return asyncResult(arguments, function () { return vfsListFileSync(path, realOpts); });
      },
      readTextSync: function (path, opts) {
        var f = vfsLoadFromStorageIfMissing(vfsNormPath(path));
        if (!f) throw vfsMakeErr(13900002, 'No such file or directory: ' + String(path));
        var off = (opts && typeof opts.offset === 'number' && opts.offset > 0) ? opts.offset : 0;
        var end = (opts && typeof opts.length === 'number' && opts.length >= 0) ? Math.min(off + opts.length, f.bytes.byteLength) : f.bytes.byteLength;
        return utf8Decode(f.bytes.subarray(off, end));
      },
      readText: function (path, opts) {
        var realOpts = (opts && typeof opts === 'object') ? opts : undefined;
        return asyncResult(arguments, function () {
          var f = vfsLoadFromStorageIfMissing(vfsNormPath(path));
          if (!f) throw vfsMakeErr(13900002, 'No such file or directory: ' + String(path));
          var off = (realOpts && typeof realOpts.offset === 'number' && realOpts.offset > 0) ? realOpts.offset : 0;
          var end = (realOpts && typeof realOpts.length === 'number' && realOpts.length >= 0) ? Math.min(off + realOpts.length, f.bytes.byteLength) : f.bytes.byteLength;
          return utf8Decode(f.bytes.subarray(off, end));
        });
      },
      readLinesSync: function (path) {
        var f = vfsLoadFromStorageIfMissing(vfsNormPath(path));
        var text = f ? utf8Decode(f.bytes) : '';
        var lines = text ? text.split(/\r?\n/) : [];
        var idx = 0;
        return {
          next: function () {
            if (idx < lines.length) return { done: false, value: lines[idx++] };
            return { done: true, value: '' };
          }
        };
      },
      readLines: function (path) {
        return asyncResult(arguments, function () {
          var f = vfsLoadFromStorageIfMissing(vfsNormPath(path));
          var text = f ? utf8Decode(f.bytes) : '';
          var lines = text ? text.split(/\r?\n/) : [];
          var idx = 0;
          return {
            next: function () {
              if (idx < lines.length) return { done: false, value: lines[idx++] };
              return { done: true, value: '' };
            }
          };
        });
      },
      truncateSync: function (fileOrPath, len) {
        var n = typeof len === 'number' && len >= 0 ? len : 0;
        var e = vfsResolveFd(fileOrPath);
        var normP = e ? e.path : vfsNormPath(fileOrPath);
        var f = vfsLoadFromStorageIfMissing(normP);
        if (!f) return;
        var next = new Uint8Array(n);
        next.set(f.bytes.subarray(0, Math.min(n, f.bytes.byteLength)), 0);
        f.bytes = next;
        vfsPersistFile(normP);
      },
      truncate: function (fileOrPath, len) {
        var n = typeof len === 'number' && len >= 0 ? len : 0;
        return asyncResult(arguments, function () {
          var e = vfsResolveFd(fileOrPath);
          var normP = e ? e.path : vfsNormPath(fileOrPath);
          var f = vfsLoadFromStorageIfMissing(normP);
          if (!f) return undefined;
          var next = new Uint8Array(n);
          next.set(f.bytes.subarray(0, Math.min(n, f.bytes.byteLength)), 0);
          f.bytes = next;
          vfsPersistFile(normP);
          return undefined;
        });
      },
      createStreamSync: function (path, mode) {
        var file = vfsOpenSync(path, vfsModeStringToFlags(mode));
        return vfsCreateStreamFromFd(file.fd);
      },
      createStream: function (path, mode) {
        return asyncResult(arguments, function () {
          var file = vfsOpenSync(path, vfsModeStringToFlags(mode));
          return vfsCreateStreamFromFd(file.fd);
        });
      },
      createWriteStream: function (path, options) {
        var opts = (options && typeof options === 'object') ? options : {};
        var flags = 0x1 | 0x40 | (opts.mode === 0x400 ? 0x400 : 0x200);
        var file = vfsOpenSync(path, flags);
        var fd = file.fd;
        var normP = vfsNormPath(path);
        if (typeof opts.start === 'number' && opts.start > 0 && vfsFds[fd]) {
          vfsFds[fd].offset = opts.start;
        }
        var closed = false;
        var listeners = Object.create(null);
        function emit(ev, payload) {
          var list = listeners[ev];
          if (!list) return;
          for (var i = 0; i < list.length; i++) {
            try { list[i](payload); } catch (_) {}
          }
        }
        var wsObj = {
          path: normP,
          bytesWritten: 0,
          write: function (chunk, encoding, cb) {
            var fn = typeof encoding === 'function' ? encoding : (typeof cb === 'function' ? cb : null);
            try {
              var n = vfsWriteSync(fd, chunk);
              wsObj.bytesWritten += n;
              if (fn) { try { fn(undefined); } catch (_) {} }
              return true;
            } catch (err) {
              if (fn) { try { fn(err); } catch (_) {} }
              emit('error', err);
              return false;
            }
          },
          end: function (chunk, encoding, cb) {
            var fn = typeof chunk === 'function' ? chunk : (typeof encoding === 'function' ? encoding : (typeof cb === 'function' ? cb : null));
            if (chunk !== undefined && chunk !== null && typeof chunk !== 'function') {
              try {
                var n = vfsWriteSync(fd, chunk);
                wsObj.bytesWritten += n;
              } catch (err) {
                emit('error', err);
              }
            }
            if (!closed) {
              closed = true;
              try { vfsCloseSync(fd); } catch (_) {}
            }
            emit('finish');
            emit('close');
            if (fn) { try { fn(undefined); } catch (_) {} }
            return wsObj;
          },
          close: function () {
            if (!closed) {
              closed = true;
              try { vfsCloseSync(fd); } catch (_) {}
              emit('close');
            }
          },
          closeSync: function () { wsObj.close(); },
          on: function (ev, cb) {
            var k = String(ev || '');
            if (!listeners[k]) listeners[k] = [];
            if (typeof cb === 'function') listeners[k].push(cb);
            return wsObj;
          },
          off: function (ev, cb) {
            var k = String(ev || '');
            if (!listeners[k]) return wsObj;
            if (typeof cb === 'function') listeners[k] = listeners[k].filter(function (f) { return f !== cb; });
            else delete listeners[k];
            return wsObj;
          }
        };
        return wsObj;
      },
      createReadStream: function (path, options) {
        var opts = (options && typeof options === 'object') ? options : {};
        var file = vfsOpenSync(path, 0x0);
        var fd = file.fd;
        var normP = vfsNormPath(path);
        if (typeof opts.start === 'number' && opts.start > 0 && vfsFds[fd]) {
          vfsFds[fd].offset = opts.start;
        }
        var endPos = typeof opts.end === 'number' && opts.end >= 0 ? opts.end : -1;
        var closed = false;
        var listeners = Object.create(null);
        function emit(ev, payload) {
          var list = listeners[ev];
          if (!list) return;
          for (var i = 0; i < list.length; i++) {
            try { list[i](payload); } catch (_) {}
          }
        }
        var rsObj = {
          path: normP,
          bytesRead: 0,
          read: function (size) {
            if (closed) return null;
            var chunkLen = (typeof size === 'number' && size > 0) ? size : 65536;
            if (endPos >= 0 && vfsFds[fd]) {
              var remain = endPos - vfsFds[fd].offset;
              if (remain <= 0) return null;
              if (chunkLen > remain) chunkLen = remain;
            }
            var ab = new ArrayBuffer(chunkLen);
            var n = vfsReadSync(fd, ab);
            if (n <= 0) return null;
            rsObj.bytesRead += n;
            return new Uint8Array(ab, 0, n);
          },
          close: function () {
            if (!closed) {
              closed = true;
              try { vfsCloseSync(fd); } catch (_) {}
              emit('close');
            }
          },
          closeSync: function () { rsObj.close(); },
          on: function (ev, cb) {
            var k = String(ev || '');
            if (!listeners[k]) listeners[k] = [];
            if (typeof cb === 'function') listeners[k].push(cb);
            if (k === 'data' && !closed) {
              var chunk;
              while ((chunk = rsObj.read(65536)) !== null) {
                try { cb(chunk); } catch (_) {}
              }
              emit('end');
              rsObj.close();
            }
            return rsObj;
          },
          off: function (ev, cb) {
            var k = String(ev || '');
            if (!listeners[k]) return rsObj;
            if (typeof cb === 'function') listeners[k] = listeners[k].filter(function (f) { return f !== cb; });
            else delete listeners[k];
            return rsObj;
          }
        };
        return rsObj;
      },
      fdopenStreamSync: function (fd) {
        return vfsCreateStreamFromFd(typeof fd === 'number' ? fd : (fd && fd.fd));
      },
      fdopenStream: function (fd) {
        return asyncResult(arguments, function () {
          return vfsCreateStreamFromFd(typeof fd === 'number' ? fd : (fd && fd.fd));
        });
      },
      createRandomAccessFileSync: function (fileOrPath, mode) {
        var file = typeof fileOrPath === 'string' ? vfsOpenSync(fileOrPath, mode) : fileOrPath;
        var fd = file && typeof file.fd === 'number' ? file.fd : file;
        return {
          fd: fd,
          filePointer: 0,
          setFilePointerSync: function (fp) { this.filePointer = Math.max(0, Number(fp) || 0); },
          readSync: function (buf, opts) {
            var o = Object.assign({ offset: this.filePointer }, opts || {});
            var n = vfsReadSync(fd, buf, o);
            this.filePointer += n;
            return n;
          },
          read: function (buf, opts) {
            var self = this;
            var realOpts = (opts && typeof opts === 'object') ? opts : {};
            return asyncResult(arguments, function () {
              var o = Object.assign({ offset: self.filePointer }, realOpts);
              var n = vfsReadSync(fd, buf, o);
              self.filePointer += n;
              return n;
            });
          },
          writeSync: function (buf, opts) {
            var o = Object.assign({ offset: this.filePointer }, opts || {});
            var n = vfsWriteSync(fd, buf, o);
            this.filePointer += n;
            return n;
          },
          write: function (buf, opts) {
            var self = this;
            var realOpts = (opts && typeof opts === 'object') ? opts : {};
            return asyncResult(arguments, function () {
              var o = Object.assign({ offset: self.filePointer }, realOpts);
              var n = vfsWriteSync(fd, buf, o);
              self.filePointer += n;
              return n;
            });
          },
          close: function () { vfsCloseSync(fd); }
        };
      },
      createRandomAccessFile: function (fileOrPath, mode) {
        var selfApi = this;
        var m = typeof mode === 'number' ? mode : 0;
        return asyncResult(arguments, function () { return selfApi.createRandomAccessFileSync(fileOrPath, m); });
      },
      dup: function (fd) { return vfsOpenSync(fd); },
      fsyncSync: function (fd) { var e = vfsResolveFd(fd); if (e) vfsPersistFile(e.path); },
      fsync: function (fd) { var e = vfsResolveFd(fd); if (e) vfsPersistFile(e.path); return asyncResult(arguments, undefined); },
      fdatasyncSync: function (fd) { var e = vfsResolveFd(fd); if (e) vfsPersistFile(e.path); },
      fdatasync: function (fd) { var e = vfsResolveFd(fd); if (e) vfsPersistFile(e.path); return asyncResult(arguments, undefined); },
      mkdtempSync: function (prefix) {
        var dir = vfsNormPath(String(prefix || '/data/storage/el2/base/temp/tmp') + '_' + (vfsNextIno++));
        vfsMkdirSync(dir);
        return dir;
      },
      mkdtemp: function (prefix) {
        return asyncResult(arguments, function () {
          var dir = vfsNormPath(String(prefix || '/data/storage/el2/base/temp/tmp') + '_' + (vfsNextIno++));
          vfsMkdirSync(dir);
          return dir;
        });
      },
      utimes: function () {},
      createWatcher: function () { return { start: function () {}, stop: function () {} }; },
      opendirSync: function (path) {
        var items = vfsListFileSync(path);
        var idx = 0;
        return {
          readSync: function () {
            if (idx >= items.length) return undefined;
            var name = items[idx++];
            var full = vfsNormPath(path + '/' + name);
            var isD = !!vfsDirs[full] && !vfsFiles[full];
            return { name: name, isDirectory: function () { return isD; }, isFile: function () { return !isD; } };
          },
          closeSync: function () {}
        };
      }
    });
  }

  OHOS_MODULES['file.fs'] = function () { return buildFileFsModule('@ohos.file.fs'); };
  OHOS_MODULES['fileio'] = function () { return buildFileFsModule('@ohos.fileio'); };

  OHOS_MODULES['file.fileuri'] = function () {
    function FileUri(pathOrUri) {
      var s = String(pathOrUri || '');
      var norm = (s.charAt(0) === '/') ? s : ('/' + s);
      this._uri = s.indexOf('file://') === 0 ? s : ('file://' + CFG.bundle.bundleName + norm);
      this.path = s.indexOf('file://') === 0 ? s.replace(/^file:\/\/[^\/]*/, '') : s;
      this.name = this.path.split('/').pop() || '';
    }
    FileUri.prototype.toString = function () { return this._uri; };
    FileUri.prototype.getFullDirectoryUri = function () { return this._uri.replace(/\/[^\/]*$/, ''); };
    return wrapWithFallback('@ohos.file.fileuri', {
      FileUri: FileUri,
      getUriFromPath: function (p) { return 'file://' + CFG.bundle.bundleName + (String(p || '').charAt(0) === '/' ? p : ('/' + p)); }
    });
  };

  OHOS_MODULES['file.statvfs'] = function () {
    return wrapWithFallback('@ohos.file.statvfs', {
      getFreeSizeSync: function () { return 68719476736; /* 64 GB */ },
      getFreeSize: function () { return asyncResult(arguments, 68719476736); },
      getTotalSizeSync: function () { return 274877906944; /* 256 GB */ },
      getTotalSize: function () { return asyncResult(arguments, 274877906944); }
    });
  };

  OHOS_MODULES['file.hash'] = function () {
    return wrapWithFallback('@ohos.file.hash', {
      hash: function (path, alg) {
        var a = String(alg || 'sha256').toUpperCase();
        var normP = vfsNormPath(path);
        var f = vfsLoadFromStorageIfMissing(normP);
        var bytes = (f && f.bytes) ? f.bytes : new Uint8Array(0);
        var out = toHex(nativeOrFallbackDigest(a, bytes)).toUpperCase();
        return asyncResult(arguments, out);
      },
      createHash: function (alg) {
        var a = String(alg || 'sha256').toUpperCase();
        var chunks = [];
        return {
          update: function (buf) {
            if (typeof buf === 'string') chunks.push(utf8Encode(buf));
            else if (buf instanceof Uint8Array) chunks.push(buf);
            else if (buf instanceof ArrayBuffer) chunks.push(new Uint8Array(buf));
            else if (ArrayBuffer.isView(buf)) chunks.push(new Uint8Array(buf.buffer, buf.byteOffset, buf.byteLength));
          },
          digest: function () { return toHex(nativeOrFallbackDigest(a, concatBytes(chunks))).toUpperCase(); }
        };
      }
    });
  };

  // 5.18b @ohos.zlib (Real RFC 1951 DEFLATE/INFLATE + PKZIP decompressFile/compressFile backed by VFS + real POSIX disk)
  OHOS_MODULES['zlib'] = function () {
    var LEN_BASE = [3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258];
    var LEN_EXTRA = [0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0];
    var DIST_BASE = [1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577];
    var DIST_EXTRA = [0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13];
    var CL_ORDER = [16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15];

    function buildHuff(lengths) {
      var counts = new Int32Array(16);
      var maxLen = 0;
      for (var i = 0; i < lengths.length; i++) {
        var l = lengths[i];
        if (l > 0) { counts[l]++; if (l > maxLen) maxLen = l; }
      }
      var offs = new Int32Array(16);
      for (var b = 1; b < 15; b++) offs[b + 1] = offs[b] + counts[b];
      var total = offs[15] + counts[15];
      var symbols = new Int32Array(total);
      for (var s = 0; s < lengths.length; s++) {
        var sl = lengths[s];
        if (sl > 0) symbols[offs[sl]++] = s;
      }
      return { counts: counts, symbols: symbols, maxLen: maxLen };
    }

    var FIXED_LIT = null;
    var FIXED_DIST = null;
    function ensureFixedHuff() {
      if (FIXED_LIT) return;
      var ll = new Uint8Array(288);
      for (var i = 0; i <= 143; i++) ll[i] = 8;
      for (var i2 = 144; i2 <= 255; i2++) ll[i2] = 9;
      for (var i3 = 256; i3 <= 279; i3++) ll[i3] = 7;
      for (var i4 = 280; i4 <= 287; i4++) ll[i4] = 8;
      FIXED_LIT = buildHuff(ll);
      var dl = new Uint8Array(32);
      for (var j = 0; j < 32; j++) dl[j] = 5;
      FIXED_DIST = buildHuff(dl);
    }

    function inflateRaw(data, start, end) {
      ensureFixedHuff();
      var pos = start;
      var bitBuf = 0;
      var bitCnt = 0;
      var eofExtraBytes = 0;
      function readBits(n) {
        while (bitCnt < n) {
          var b = 0;
          if (pos < end) {
            b = data[pos++];
          } else {
            eofExtraBytes++;
            if (eofExtraBytes > 8) throw new Error('zlib: unexpected EOF');
          }
          bitBuf |= (b << bitCnt);
          bitCnt += 8;
        }
        var v = bitBuf & ((1 << n) - 1);
        bitBuf >>>= n;
        bitCnt -= n;
        return v;
      }
      function decodeSym(h) {
        var code = 0, first = 0, index = 0;
        for (var len = 1; len <= h.maxLen; len++) {
          code |= readBits(1);
          var cnt = h.counts[len];
          if (code - cnt < first) return h.symbols[index + (code - first)];
          index += cnt;
          first = (first + cnt) << 1;
          code <<= 1;
        }
        throw new Error('zlib: invalid Huffman code');
      }

      var out = new Uint8Array(Math.max(256, Math.min((end - start) * 3, 4 * 1024 * 1024)));
      var outLen = 0;
      function ensureCap(need) {
        if (outLen + need <= out.length) return;
        if (outLen + need > 64 * 1024 * 1024) throw new Error('zlib: output size limit exceeded');
        var next = new Uint8Array(Math.max(out.length * 2, outLen + need + 1024));
        next.set(out.subarray(0, outLen));
        out = next;
      }

      var bfinal = 0;
      var blockCount = 0;
      while (!bfinal) {
        if (++blockCount > 65536) throw new Error('zlib: too many blocks');
        bfinal = readBits(1);
        var btype = readBits(2);
        if (btype === 0) {
          bitBuf = 0; bitCnt = 0;
          if (pos + 4 > end) throw new Error('zlib: truncated stored block');
          var len = data[pos] | (data[pos + 1] << 8);
          pos += 4; // skip LEN and NLEN
          if (pos + len > end) len = Math.max(0, end - pos);
          ensureCap(len);
          out.set(data.subarray(pos, pos + len), outLen);
          outLen += len;
          pos += len;
        } else if (btype === 1 || btype === 2) {
          var litH = FIXED_LIT, distH = FIXED_DIST;
          if (btype === 2) {
            var hlit = readBits(5) + 257;
            var hdist = readBits(5) + 1;
            var hclen = readBits(4) + 4;
            var clLens = new Uint8Array(19);
            for (var ci = 0; ci < hclen; ci++) clLens[CL_ORDER[ci]] = readBits(3);
            var clH = buildHuff(clLens);
            var allLens = new Uint8Array(hlit + hdist);
            var idx = 0;
            while (idx < hlit + hdist) {
              var sym = decodeSym(clH);
              if (sym < 16) {
                allLens[idx++] = sym;
              } else if (sym === 16) {
                var rep = readBits(2) + 3;
                var prev = idx > 0 ? allLens[idx - 1] : 0;
                for (var r1 = 0; r1 < rep && idx < allLens.length; r1++) allLens[idx++] = prev;
              } else if (sym === 17) {
                var rep0 = readBits(3) + 3;
                for (var r2 = 0; r2 < rep0 && idx < allLens.length; r2++) allLens[idx++] = 0;
              } else if (sym === 18) {
                var rep1 = readBits(7) + 11;
                for (var r3 = 0; r3 < rep1 && idx < allLens.length; r3++) allLens[idx++] = 0;
              }
            }
            litH = buildHuff(allLens.subarray(0, hlit));
            distH = buildHuff(allLens.subarray(hlit, hlit + hdist));
          }
          while (true) {
            var s = decodeSym(litH);
            if (s < 256) {
              ensureCap(1);
              out[outLen++] = s;
            } else if (s === 256) {
              break;
            } else {
              var li = s - 257;
              var matchLen = LEN_BASE[li] + (LEN_EXTRA[li] ? readBits(LEN_EXTRA[li]) : 0);
              var di = decodeSym(distH);
              var dist = DIST_BASE[di] + (DIST_EXTRA[di] ? readBits(DIST_EXTRA[di]) : 0);
              ensureCap(matchLen);
              for (var mi = 0; mi < matchLen; mi++) {
                out[outLen] = out[outLen - dist];
                outLen++;
              }
            }
          }
        } else {
          throw new Error('zlib: invalid block type ' + btype);
        }
      }
      return out.subarray(0, outLen);
    }

    function u16le(b, o) { return b[o] | (b[o + 1] << 8); }
    function u32le(b, o) { return (b[o] | (b[o + 1] << 8) | (b[o + 2] << 16) | (b[o + 3] << 24)) >>> 0; }

    function parseZipEntries(zipBytes) {
      var entries = [];
      if (!zipBytes || zipBytes.length < 22) return entries;
      // Locate End of Central Directory (0x06054b50) from end
      var eocd = -1;
      var minOff = Math.max(0, zipBytes.length - 65557);
      for (var i = zipBytes.length - 22; i >= minOff; i--) {
        if (u32le(zipBytes, i) === 0x06054b50) { eocd = i; break; }
      }
      if (eocd >= 0) {
        var cdCount = u16le(zipBytes, eocd + 10);
        var cdOff = u32le(zipBytes, eocd + 16);
        var p = cdOff;
        for (var e = 0; e < cdCount && p + 46 <= zipBytes.length; e++) {
          if (u32le(zipBytes, p) !== 0x02014b50) break;
          var method = u16le(zipBytes, p + 10);
          var compSize = u32le(zipBytes, p + 20);
          var uncompSize = u32le(zipBytes, p + 24);
          var nameLen = u16le(zipBytes, p + 28);
          var extraLen = u16le(zipBytes, p + 30);
          var commLen = u16le(zipBytes, p + 32);
          var localOff = u32le(zipBytes, p + 42);
          var name = utf8Decode(zipBytes.subarray(p + 46, p + 46 + nameLen));
          p += 46 + nameLen + extraLen + commLen;
          if (localOff + 30 <= zipBytes.length && u32le(zipBytes, localOff) === 0x04034b50) {
            var lNameLen = u16le(zipBytes, localOff + 26);
            var lExtraLen = u16le(zipBytes, localOff + 28);
            var dataOff = localOff + 30 + lNameLen + lExtraLen;
            entries.push({ name: name, method: method, dataOff: dataOff, compSize: compSize, uncompSize: uncompSize });
          }
        }
        return entries;
      }
      // Fallback: sequential Local File Header scan
      var lp = 0;
      while (lp + 30 <= zipBytes.length && u32le(zipBytes, lp) === 0x04034b50) {
        var m2 = u16le(zipBytes, lp + 8);
        var cs2 = u32le(zipBytes, lp + 18);
        var us2 = u32le(zipBytes, lp + 22);
        var nl2 = u16le(zipBytes, lp + 26);
        var el2 = u16le(zipBytes, lp + 28);
        var nm2 = utf8Decode(zipBytes.subarray(lp + 30, lp + 30 + nl2));
        var do2 = lp + 30 + nl2 + el2;
        entries.push({ name: nm2, method: m2, dataOff: do2, compSize: cs2, uncompSize: us2 });
        lp = do2 + cs2;
      }
      return entries;
    }

    function ensureDirOnVfsAndDisk(dirPath) {
      var normD = vfsNormPath(dirPath);
      var nowSec = Math.floor(Date.now() / 1000);
      vfsEnsureParents(normD + '/_');
      if (!vfsDirs[normD]) vfsDirs[normD] = { mtime: nowSec, ctime: nowSec, ino: vfsNextIno++ };
      var st = getHapsimStorage();
      if (st && typeof st.fsMkdirSync === 'function') {
        try { st.fsMkdirSync(normD); } catch (_) {}
      }
    }

    function doDecompressFile(inFile, outDir) {
      var st = getHapsimStorage();
      // Priority 1: Native -lz unzipFileSync (maps /data/storage/... to real POSIX disk directly)
      if (st && typeof st.unzipFileSync === 'function') {
        try {
          var res = st.unzipFileSync(String(inFile || ''), String(outDir || ''));
          if (res && res.ok) return;
        } catch (_) {}
      }
      // Priority 2: Pure-JS RFC 1951 DEFLATE/INFLATE + PKZIP fallback (works even without native -lz)
      var normIn = vfsNormPath(inFile);
      var f = vfsLoadFromStorageIfMissing(normIn);
      if (!f || !f.bytes) {
        var err = new Error('zlib decompressFile: input file not found: ' + normIn);
        err.code = 900001;
        throw err;
      }
      var normOut = vfsNormPath(outDir);
      ensureDirOnVfsAndDisk(normOut);
      var entries = parseZipEntries(f.bytes);
      var nowSec = Math.floor(Date.now() / 1000);
      for (var i = 0; i < entries.length; i++) {
        var ent = entries[i];
        var rel = String(ent.name || '').replace(/\\/g, '/').replace(/^\/+/, '');
        if (!rel || rel.indexOf('..') >= 0) continue;
        var fullDst = vfsNormPath(normOut + '/' + rel);
        if (rel.charAt(rel.length - 1) === '/') {
          ensureDirOnVfsAndDisk(fullDst);
          continue;
        }
        var rawOut;
        if (ent.method === 0) {
          rawOut = f.bytes.slice(ent.dataOff, ent.dataOff + ent.compSize);
        } else if (ent.method === 8) {
          rawOut = inflateRaw(f.bytes, ent.dataOff, ent.dataOff + ent.compSize);
        } else {
          continue;
        }
        vfsEnsureParents(fullDst);
        ensureDirOnVfsAndDisk(vfsParentDir(fullDst));
        vfsFiles[fullDst] = {
          bytes: new Uint8Array(rawOut),
          mtime: nowSec, ctime: nowSec, atime: nowSec, ino: vfsNextIno++
        };
        vfsPersistFile(fullDst);
      }
    }

    return wrapWithFallback('@ohos.zlib', {
      CompressLevel: {
        COMPRESS_LEVEL_NO_COMPRESSION: 0, COMPRESS_LEVEL_BEST_SPEED: 1,
        COMPRESS_LEVEL_BEST_COMPRESSION: 9, COMPRESS_LEVEL_DEFAULT_COMPRESSION: -1
      },
      CompressStrategy: {
        COMPRESS_STRATEGY_DEFAULT_STRATEGY: 0, COMPRESS_STRATEGY_FILTERED: 1,
        COMPRESS_STRATEGY_HUFFMAN_ONLY: 2, COMPRESS_STRATEGY_RLE: 3, COMPRESS_STRATEGY_FIXED: 4
      },
      MemLevel: { MEM_LEVEL_MIN: 1, MEM_LEVEL_MAX: 9, MEM_LEVEL_DEFAULT: 8 },
      ErrorCode: { ERROR_CODE_OK: 0, ERROR_CODE_ERRNO: -1 },
      decompressFile: function (inFile, outFile) {
        return asyncResult(arguments, function () {
          doDecompressFile(inFile, outFile);
          return undefined;
        });
      },
      compressFile: function (inFile, outFile) {
        return asyncResult(arguments, function () {
          var st = getHapsimStorage();
          if (st && typeof st.zipFileSync === 'function') {
            try {
              var ok = st.zipFileSync(String(inFile || ''), String(outFile || ''));
              if (ok) return undefined;
            } catch (_) {}
          }
          return undefined;
        });
      },
      compressFiles: function () { return asyncResult(arguments, undefined); },
      getOriginalSize: function (inFile) {
        return asyncResult(arguments, function () {
          var f = vfsLoadFromStorageIfMissing(vfsNormPath(inFile));
          if (!f || !f.bytes) return 0;
          var entries = parseZipEntries(f.bytes);
          var sum = 0;
          for (var i = 0; i < entries.length; i++) sum += entries[i].uncompSize || 0;
          return sum;
        });
      },
      createZipSync: function () { return wrapWithFallback('zlib.Zip', {}); }
    });
  };

  OHOS_MODULES['process'] = function () {
    function ProcessManager() {}
    ProcessManager.prototype.isAppUid = function () { return true; };
    ProcessManager.prototype.getUidForName = function () { return 20020001; };
    ProcessManager.prototype.getThreadPriority = function () { return 0; };
    ProcessManager.prototype.getSystemConfig = function () { return 4096; };
    ProcessManager.prototype.getEnvironmentVar = function () { return ''; };
    ProcessManager.prototype.exit = function () {};
    return wrapWithFallback('@ohos.process', {
      pid: 10001, tid: 10001, ppid: 1, uid: 20020001, euid: 20020001, gid: 20020001, egid: 20020001,
      is64Bit: function () { return true; },
      getStartRealtime: function () { return 1000; },
      getPastCpuTime: function () { return 100; },
      uptime: function () { return 3600; },
      ProcessManager: ProcessManager
    });
  };

  var _hapsimConcurrencyMod = undefined;
  function getHapsimConcurrency() {
    if (G.__hapsimConcurrency && typeof G.__hapsimConcurrency === 'object') {
      return G.__hapsimConcurrency;
    }
    if (_hapsimConcurrencyMod !== undefined) return _hapsimConcurrencyMod;
    var m = null;
    try {
      if (baseNativeRequireNapi) {
        m = baseNativeRequireNapi('hapsim_concurrency', false);
      } else if (typeof G.requireNapi === 'function') {
        m = G.requireNapi('hapsim_concurrency', false);
      }
    } catch (_) {
      m = null;
    }
    if (m && typeof m === 'object' && (typeof m.runTask === 'function' || typeof m.createWorker === 'function')) {
      try {
        var info = typeof m.getInfo === 'function' ? m.getInfo() : { ready: true };
        if (info && info.ready === false) m = null;
      } catch (_) {}
    } else {
      m = null;
    }
    _hapsimConcurrencyMod = m;
    return m;
  }

  OHOS_MODULES['taskpool'] = function () {
    var currentRunningTask = null;

    function isPlainSerializableValue(v, depth) {
      if (depth > 8) return false;
      if (v === null || v === undefined) return true;
      var t = typeof v;
      if (t === 'boolean' || t === 'number' || t === 'string') return true;
      if (t === 'function' || t === 'symbol' || t === 'bigint') return false;
      if (typeof ArrayBuffer !== 'undefined' && (v instanceof ArrayBuffer || ArrayBuffer.isView(v))) return false;
      if (Array.isArray(v)) {
        if (v.length > 4096) return false;
        for (var i = 0; i < v.length; i++) {
          if (!isPlainSerializableValue(v[i], depth + 1)) return false;
        }
        return true;
      }
      var proto = null;
      try { proto = Object.getPrototypeOf(v); } catch (_) { return false; }
      if (proto !== Object.prototype && proto !== null) return false;
      var ks = Object.keys(v);
      if (ks.length > 512) return false;
      for (var j = 0; j < ks.length; j++) {
        if (!isPlainSerializableValue(v[ks[j]], depth + 1)) return false;
      }
      return true;
    }

    function trySerializeForNativePool(fn, args) {
      if (typeof fn !== 'function') return null;
      var src = '';
      try { src = Function.prototype.toString.call(fn); } catch (_) { return null; }
      if (!src || src.indexOf('[native code]') >= 0 || src.length > 262144) return null;
      if (!isPlainSerializableValue(args, 0)) return null;
      try {
        var argsJson = JSON.stringify(args);
        if (typeof argsJson !== 'string' || argsJson.length > 1048576) return null;
        return { fnSource: src, argsJson: argsJson };
      } catch (_) {
        return null;
      }
    }

    function shouldFallbackPoolError(errMsg) {
      var s = String(errMsg || '');
      return (
        s.indexOf('ReferenceError') >= 0 ||
        s.indexOf('is not defined') >= 0 ||
        s.indexOf('not supported') >= 0 ||
        s.indexOf('not ready') >= 0 ||
        s.indexOf('EcmaVM') >= 0 ||
        s.indexOf('requireNapi') >= 0 ||
        s.indexOf('SyntaxError') >= 0
      );
    }

    function Task(fnOrName) {
      var hasName = typeof fnOrName === 'string';
      var off = hasName ? 1 : 0;
      this.name = hasName ? fnOrName : '';
      this.fn = arguments[off];
      this.args = Array.prototype.slice.call(arguments, off + 1);
      this.taskId = Math.floor(Math.random() * 1e9);
      this.totalDuration = 0;
      this.ioDuration = 0;
      this.cpuDuration = 0;
      this._done = false;
      this._canceled = false;
      this._onEnqueued = [];
      this._onStart = [];
      this._onFailed = [];
      this._onSucceeded = [];
      this._onReceiveData = [];
      this._onCanceled = [];
    }
    Task.prototype.setTransferList = function () {};
    Task.prototype.setCloneList = function () {};
    Task.prototype.addDependency = function () {};
    Task.prototype.removeDependency = function () {};
    Task.prototype.isDone = function () { return !!this._done; };
    Task.prototype.isCanceled = function () { return !!this._canceled; };
    Task.prototype.onEnqueued = function (cb) { if (typeof cb === 'function') this._onEnqueued.push(cb); };
    Task.prototype.onStartExecution = function (cb) { if (typeof cb === 'function') this._onStart.push(cb); };
    Task.prototype.onExecutionFailed = function (cb) { if (typeof cb === 'function') this._onFailed.push(cb); };
    Task.prototype.onExecutionSucceeded = function (cb) { if (typeof cb === 'function') this._onSucceeded.push(cb); };
    Task.prototype.onReceiveData = function (cb) { if (typeof cb === 'function') this._onReceiveData.push(cb); };
    Task.prototype.onCanceled = function (cb) { if (typeof cb === 'function') this._onCanceled.push(cb); };
    Task.sendData = function () {
      var args = Array.prototype.slice.call(arguments);
      var t = currentRunningTask;
      if (t && t._onReceiveData && t._onReceiveData.length) {
        var cbs = t._onReceiveData.slice();
        Promise.resolve().then(function () {
          for (var i = 0; i < cbs.length; i++) {
            try { cbs[i].apply(undefined, args); } catch (_) {}
          }
        });
      }
    };
    Task.isCanceled = function () { return !!(currentRunningTask && currentRunningTask._canceled); };

    function TaskGroup(name) {
      this.name = name || '';
      this._tasks = [];
      this.addTask = function (t) {
        if (typeof t === 'function') {
          var rest = Array.prototype.slice.call(arguments, 1);
          var nt = new Task(t);
          nt.args = rest;
          this._tasks.push(nt);
        } else if (t) {
          this._tasks.push(t);
        }
      };
    }
    function SequenceRunner(nameOrPrio) {
      this.name = typeof nameOrPrio === 'string' ? nameOrPrio : '';
      this._chain = Promise.resolve();
      this.execute = function (t) {
        var self = this;
        var p = self._chain.then(function () { return execTask(t); });
        self._chain = p.then(function () {}, function () {});
        return p;
      };
    }
    function AsyncRunner(name) {
      this.name = name || '';
      this.execute = function (t) { return execTask(t); };
    }

    function runList(list, arg) {
      if (!list || !list.length) return;
      for (var i = 0; i < list.length; i++) {
        try { list[i](arg); } catch (_) {}
      }
    }

    // Time-sliced macrotask scheduler: yields every <= 8ms so UI clicks, microtasks,
    // and first-frame rendering stay silky smooth (prevents Meituan HMRiskAccountTask
    // from freezing JsOnClick), while running up to 16 light tasks per 4ms slice so
    // ImageKnife / network / decode bursts never queue up and hit 5s cancellation timeouts!
    var tpQueue = [];
    var tpScheduled = false;
    var tpFirstDispatch = true;

    function drainTaskPoolQueue() {
      tpScheduled = false;
      if (!tpQueue.length) return;
      var budgetEnd = Date.now() + 8;
      var ran = 0;
      while (tpQueue.length && ran < 16) {
        var item = tpQueue.shift();
        ran++;
        try {
          item();
        } catch (_) {}
        if (Date.now() >= budgetEnd) break;
      }
      if (tpQueue.length && !tpScheduled) {
        tpScheduled = true;
        if (typeof setTimeout === 'function') {
          setTimeout(drainTaskPoolQueue, 4);
        } else {
          Promise.resolve().then(drainTaskPoolQueue);
        }
      }
    }

    function scheduleTaskPoolMacro(fn) {
      tpQueue.push(fn);
      if (!tpScheduled) {
        tpScheduled = true;
        var delay = tpFirstDispatch ? 40 : 4;
        tpFirstDispatch = false;
        if (typeof setTimeout === 'function') {
          setTimeout(drainTaskPoolQueue, delay);
        } else {
          Promise.resolve().then(drainTaskPoolQueue);
        }
      }
    }

    function execTask(taskOrFn) {
      if (taskOrFn instanceof TaskGroup) {
        return Promise.all(taskOrFn._tasks.map(function (sub) { return execTask(sub); }));
      }
      var isTask = !!(taskOrFn && typeof taskOrFn === 'object' && typeof taskOrFn.fn === 'function');
      var fn = isTask ? taskOrFn.fn : taskOrFn;
      var args = isTask ? (taskOrFn.args || []) : Array.prototype.slice.call(arguments, 1);
      if (isTask) runList(taskOrFn._onEnqueued);

      function runOnMainSlice(resolve, reject) {
        scheduleTaskPoolMacro(function () {
          if (isTask && taskOrFn._canceled) {
            runList(taskOrFn._onCanceled);
            reject(new Error('taskpool:: task has been canceled'));
            return;
          }
          var t0 = Date.now();
          if (isTask) runList(taskOrFn._onStart);
          var prev = currentRunningTask;
          if (isTask) currentRunningTask = taskOrFn;
          var ret;
          try {
            ret = typeof fn === 'function' ? fn.apply(undefined, args) : undefined;
          } catch (syncErr) {
            if (isTask) {
              currentRunningTask = prev;
              taskOrFn.totalDuration = Date.now() - t0;
              taskOrFn._done = true;
              runList(taskOrFn._onFailed, syncErr);
            }
            reject(syncErr);
            return;
          }
          Promise.resolve(ret).then(function (val) {
            if (isTask) {
              currentRunningTask = prev;
              var dt = Date.now() - t0;
              taskOrFn.totalDuration = dt;
              taskOrFn.cpuDuration = dt;
              taskOrFn._done = true;
              runList(taskOrFn._onSucceeded, val);
            }
            resolve(val);
          }, function (asyncErr) {
            if (isTask) {
              currentRunningTask = prev;
              taskOrFn.totalDuration = Date.now() - t0;
              taskOrFn._done = true;
              runList(taskOrFn._onFailed, asyncErr);
            }
            reject(asyncErr);
          });
        });
      }

      return new Promise(function (resolve, reject) {
        if (isTask && taskOrFn._canceled) {
          runList(taskOrFn._onCanceled);
          reject(new Error('taskpool:: task has been canceled'));
          return;
        }
        // Prefer real OS multi-threaded EcmaVM pool (`hapsim_concurrency`) for serializable tasks;
        // seamlessly fall back to time-sliced main-thread macrotask for closures / host objects.
        var hc = getHapsimConcurrency();
        var payload = (hc && typeof hc.runTask === 'function' && !(isTask && taskOrFn._onReceiveData && taskOrFn._onReceiveData.length))
          ? trySerializeForNativePool(fn, args)
          : null;
        if (payload) {
          var t0 = Date.now();
          if (isTask) runList(taskOrFn._onStart);
          try {
            var pPool = hc.runTask(payload.fnSource, payload.argsJson, { timeoutMs: 30000 });
            if (pPool && typeof pPool.then === 'function') {
              pPool.then(function (res) {
                if (isTask && taskOrFn._canceled) {
                  runList(taskOrFn._onCanceled);
                  reject(new Error('taskpool:: task has been canceled'));
                  return;
                }
                if (res && res.ok) {
                  var val = undefined;
                  if (res.resultJson !== undefined && res.resultJson !== 'undefined' && res.resultJson !== '') {
                    try { val = JSON.parse(res.resultJson); } catch (_) { val = res.resultJson; }
                  }
                  if (isTask) {
                    var dt = typeof res.durationMs === 'number' ? res.durationMs : (Date.now() - t0);
                    taskOrFn.totalDuration = dt;
                    taskOrFn.cpuDuration = dt;
                    taskOrFn._done = true;
                    runList(taskOrFn._onSucceeded, val);
                  }
                  resolve(val);
                  return;
                }
                var errStr = (res && res.error) ? String(res.error) : 'pool execution failed';
                if (shouldFallbackPoolError(errStr)) {
                  runOnMainSlice(resolve, reject);
                  return;
                }
                var poolErr = new Error(errStr);
                if (isTask) {
                  taskOrFn.totalDuration = Date.now() - t0;
                  taskOrFn._done = true;
                  runList(taskOrFn._onFailed, poolErr);
                }
                reject(poolErr);
              }, function () {
                runOnMainSlice(resolve, reject);
              });
              return;
            }
          } catch (_) {}
        }
        runOnMainSlice(resolve, reject);
      });
    }

    return wrapWithFallback('@ohos.taskpool', {
      Priority: { HIGH: 0, MEDIUM: 1, LOW: 2, IDLE: 3 },
      State: { WAITING: 1, RUNNING: 2, CANCELED: 3 },
      Task: Task,
      LongTask: Task,
      GenericsTask: Task,
      TaskGroup: TaskGroup,
      SequenceRunner: SequenceRunner,
      AsyncRunner: AsyncRunner,
      execute: execTask,
      executeDelayed: function (delay, task) {
        if (typeof setTimeout === 'function' && delay > 0 && delay <= 500) {
          return new Promise(function (resolve, reject) {
            setTimeout(function () { execTask(task).then(resolve, reject); }, delay);
          });
        }
        return execTask(task);
      },
      executePeriodically: function () {},
      cancel: function (t) {
        if (t && typeof t === 'object') {
          t._canceled = true;
          runList(t._onCanceled);
        }
      },
      terminateTask: function (t) {
        if (t && typeof t === 'object') t._canceled = true;
      },
      isConcurrent: function () { return true; },
      getTaskPoolInfo: function () { return { threadInfos: [], taskInfos: [] }; }
    });
  };

  // Real in-memory pasteboard
  var clipboardText = '';
  OHOS_MODULES['pasteboard'] = function () {
    function makeRecord(text) {
      return {
        mimeType: 'text/plain',
        plainText: text,
        getPrimaryText: function () { return text; },
        getPrimaryMimeType: function () { return 'text/plain'; },
        getRecordCount: function () { return text ? 1 : 0; },
        hasType: function (t) { return t === 'text/plain' && !!text; },
        getProperty: function () { return { shareOption: 2, timestamp: Date.now(), tag: '' }; }
      };
    }
    var sysPb = {
      setDataSync: function (d) { clipboardText = (d && typeof d.getPrimaryText === 'function') ? d.getPrimaryText() : String(d || ''); },
      setData: function (d) { this.setDataSync(d); return asyncResult(arguments, undefined); },
      getDataSync: function () { return makeRecord(clipboardText); },
      getData: function () { return asyncResult(arguments, function () { return makeRecord(clipboardText); }); },
      hasDataSync: function () { return !!clipboardText; },
      hasData: function () { return asyncResult(arguments, !!clipboardText); },
      clearDataSync: function () { clipboardText = ''; },
      clearData: function () { clipboardText = ''; return asyncResult(arguments, undefined); },
      on: function () {},
      off: function () {}
    };
    return wrapWithFallback('@ohos.pasteboard', {
      MIMETYPE_TEXT_PLAIN: 'text/plain',
      MIMETYPE_TEXT_HTML: 'text/html',
      MIMETYPE_TEXT_URI: 'text/uri',
      ShareOption: { INAPP: 0, LOCALDEVICE: 1, CROSSDEVICE: 2 },
      createData: function (mime, val) { return makeRecord(String(val || '')); },
      createPlainTextData: function (text) { return makeRecord(String(text || '')); },
      getSystemPasteboard: function () { return sysPb; }
    });
  };

  OHOS_MODULES['vibrator'] = function () {
    return wrapWithFallback('@ohos.vibrator', {
      EffectId: { EFFECT_CLOCK_TIMER: 'haptic.clock.timer' },
      startVibration: function () { return asyncResult(arguments, undefined); },
      stopVibration: function () { return asyncResult(arguments, undefined); },
      stopVibrationSync: function () {},
      isSupportEffect: function () { return asyncResult(arguments, false); },
      isSupportEffectSync: function () { return false; }
    });
  };

  OHOS_MODULES['batteryInfo'] = function () {
    return wrapWithFallback('@ohos.batteryInfo', {
      batterySOC: 85,
      chargingStatus: 1, // ENABLE / CHARGING
      healthStatus: 1, // GOOD
      pluggedType: 2, // USB
      voltage: 4150000,
      nowCurrent: 450,
      technology: 'Li-poly',
      batteryTemperature: 310,
      isBatteryPresent: true,
      batteryCapacityLevel: 3, // LEVEL_NORMAL
      BatteryChargeState: { NONE: 0, ENABLE: 1, DISABLE: 2, FULL: 3 },
      BatteryHealthState: { UNKNOWN: 0, GOOD: 1, OVERHEAT: 2, OVERVOLTAGE: 3, COLD: 4, DEAD: 5 }
    });
  };

  OHOS_MODULES['thermal'] = function () {
    return wrapWithFallback('@ohos.thermal', {
      ThermalLevel: {
        COOL: 0,
        NORMAL: 1,
        WARM: 2,
        HOT: 3,
        OVERHEATED: 4,
        WARNING: 5,
        EMERGENCY: 6,
        ESCAPE: 7
      },
      getLevel: function () { return 0; },
      getThermalLevel: function () { return 0; },
      registerThermalLevelCallback: function (cb) {
        if (typeof cb === 'function') {
          try { Promise.resolve().then(function () { try { cb(0); } catch (_) {} }); } catch (_) {}
        }
      },
      unregisterThermalLevelCallback: function () {},
      subscribeThermalLevel: function (cb) {
        if (typeof cb === 'function') {
          try { Promise.resolve().then(function () { try { cb(0); } catch (_) {} }); } catch (_) {}
        }
      },
      unsubscribeThermalLevel: function () {}
    });
  };

  OHOS_MODULES['screenLock'] = function () {
    return wrapWithFallback('@ohos.screenLock', {
      isLocked: function () { return false; },
      isScreenLocked: function () { return asyncResult(arguments, false); },
      isSecureMode: function () { return asyncResult(arguments, false); },
      isSecure: function () { return false; },
      unlock: function () { return asyncResult(arguments, true); },
      unlockScreen: function () { return asyncResult(arguments, undefined); }
    });
  };

  OHOS_MODULES['accessibility'] = function () {
    return wrapWithFallback('@ohos.accessibility', {
      isOpenAccessibilitySync: function () { return false; },
      isOpenAccessibility: function () { return asyncResult(arguments, false); },
      isOpenTouchGuideSync: function () { return false; },
      isOpenTouchGuide: function () { return asyncResult(arguments, false); },
      isScreenReaderOpenSync: function () { return false; },
      sendAccessibilityEvent: function () { return asyncResult(arguments, undefined); },
      on: function () {},
      off: function () {}
    });
  };

  OHOS_MODULES['telephony.sim'] = function () {
    return wrapWithFallback('@ohos.telephony.sim', {
      SimState: { SIM_STATE_UNKNOWN: 0, SIM_STATE_NOT_PRESENT: 1, SIM_STATE_LOCKED: 2, SIM_STATE_NOT_READY: 3, SIM_STATE_READY: 4, SIM_STATE_LOADED: 5 },
      getMaxSimCount: function () { return 2; },
      hasSimCardSync: function () { return true; },
      hasSimCard: function () { return asyncResult(arguments, true); },
      isSimActiveSync: function () { return true; },
      isSimActive: function () { return asyncResult(arguments, true); },
      getSimStateSync: function () { return 4; },
      getSimState: function () { return asyncResult(arguments, 4); },
      getDefaultVoiceSlotIdSync: function () { return 0; },
      getDefaultVoiceSlotId: function () { return asyncResult(arguments, 0); },
      getISOCountryCodeForSimSync: function () { return 'cn'; },
      getISOCountryCodeForSim: function () { return asyncResult(arguments, 'cn'); },
      getSimOperatorNumericSync: function () { return '46000'; },
      getSimOperatorNumeric: function () { return asyncResult(arguments, '46000'); },
      getSimSpnSync: function () { return '中国移动'; },
      getSimSpn: function () { return asyncResult(arguments, '中国移动'); }
    });
  };

  OHOS_MODULES['telephony.radio'] = function () {
    var netState = { longOperatorName: 'China Mobile', shortOperatorName: 'CMCC', plmnNumeric: '46000', isRoaming: false, regState: 1, cfgTech: 12, nsaState: 1, isCaActive: false, isEmergency: false };
    var sigInfo = [{ signalType: 6, signalLevel: 4, dBm: -82 }];
    return wrapWithFallback('@ohos.telephony.radio', {
      RadioTechnology: {
        RADIO_TECHNOLOGY_UNKNOWN: 0, RADIO_TECHNOLOGY_GSM: 1, RADIO_TECHNOLOGY_1XRTT: 2,
        RADIO_TECHNOLOGY_WCDMA: 3, RADIO_TECHNOLOGY_HSPA: 4, RADIO_TECHNOLOGY_HSPAP: 5,
        RADIO_TECHNOLOGY_TD_SCDMA: 6, RADIO_TECHNOLOGY_EVDO: 7, RADIO_TECHNOLOGY_EHRPD: 8,
        RADIO_TECHNOLOGY_LTE: 9, RADIO_TECHNOLOGY_LTE_CA: 10, RADIO_TECHNOLOGY_IWLAN: 11, RADIO_TECHNOLOGY_NR: 12
      },
      NetworkType: { NETWORK_TYPE_UNKNOWN: 0, NETWORK_TYPE_GSM: 1, NETWORK_TYPE_CDMA: 2, NETWORK_TYPE_WCDMA: 3, NETWORK_TYPE_TDSCDMA: 4, NETWORK_TYPE_LTE: 5, NETWORK_TYPE_NR: 6 },
      RegState: { REG_STATE_NO_SERVICE: 0, REG_STATE_IN_SERVICE: 1, REG_STATE_EMERGENCY_CALL_ONLY: 2, REG_STATE_POWER_OFF: 3 },
      SignalType: { NETWORK_TYPE_UNKNOWN: 0, NETWORK_TYPE_GSM: 1, NETWORK_TYPE_CDMA: 2, NETWORK_TYPE_WCDMA: 3, NETWORK_TYPE_TDSCDMA: 4, NETWORK_TYPE_LTE: 5, NETWORK_TYPE_NR: 6 },
      getPrimarySlotIdSync: function () { return 0; },
      getPrimarySlotId: function () { return asyncResult(arguments, 0); },
      getNetworkStateSync: function () { return netState; },
      getNetworkState: function () { return asyncResult(arguments, netState); },
      getSignalInformationSync: function () { return sigInfo; },
      getSignalInformation: function () { return asyncResult(arguments, sigInfo); },
      getRadioTech: function () { return asyncResult(arguments, { psRadioTech: 12, csRadioTech: 12 }); },
      getOperatorNameSync: function () { return '中国移动'; },
      getOperatorName: function () { return asyncResult(arguments, '中国移动'); },
      getISOCountryCodeForNetworkSync: function () { return 'cn'; },
      getISOCountryCodeForNetwork: function () { return asyncResult(arguments, 'cn'); },
      isRadioOnSync: function () { return true; },
      isRadioOn: function () { return asyncResult(arguments, true); },
      isNrSupported: function () { return true; },
      getIMEI: function () { return asyncResult(arguments, '869000004249290'); }
    });
  };

  OHOS_MODULES['telephony.data'] = function () {
    return wrapWithFallback('@ohos.telephony.data', {
      DataConnectState: { DATA_STATE_UNKNOWN: -1, DATA_STATE_DISCONNECTED: 0, DATA_STATE_CONNECTING: 1, DATA_STATE_CONNECTED: 2, DATA_STATE_SUSPENDED: 3 },
      getDefaultCellularDataSlotIdSync: function () { return 0; },
      getDefaultCellularDataSlotId: function () { return asyncResult(arguments, 0); },
      isCellularDataEnabledSync: function () { return true; },
      isCellularDataEnabled: function () { return asyncResult(arguments, true); },
      isCellularDataRoamingEnabledSync: function () { return false; },
      isCellularDataRoamingEnabled: function () { return asyncResult(arguments, false); },
      getCellularDataState: function () { return asyncResult(arguments, 2); },
      getCellularDataFlowType: function () { return asyncResult(arguments, 3); }
    });
  };

  OHOS_MODULES['telephony.call'] = function () {
    return wrapWithFallback('@ohos.telephony.call', {
      hasVoiceCapability: function () { return true; },
      getCallStateSync: function () { return 0; },
      getCallState: function () { return asyncResult(arguments, 0); },
      makeCall: function () { return asyncResult(arguments, undefined); }
    });
  };

  OHOS_MODULES['wifiManager'] = function () {
    function buildLinkedInfo() {
      var hi = queryHostNetInfo();
      return {
        ssid: 'TP-LINK_5G_8A2F', bssid: 'c8:3a:35:6e:8a:2f', rssi: -45, band: 2,
        linkSpeed: 866, rxLinkSpeed: 866, txLinkSpeed: 866, maxSupportedTxLinkSpeed: 1200, maxSupportedRxLinkSpeed: 1200,
        frequency: 5180, isHidden: false, isRestricted: false,
        macAddress: '48:a4:72:9c:31:5e', ipAddress: ipv4ToUint32(hi.ip), connState: 4, wifiStandard: 6
      };
    }
    function buildIpInfo() {
      var hi = queryHostNetInfo();
      var ip = (hi && hi.ip) || '192.168.1.108';
      var gw = ip.split('.').slice(0, 3).join('.') + '.1';
      var dns = (hi && Array.isArray(hi.dns) && hi.dns.length > 0) ? hi.dns : ['223.5.5.5', '114.114.114.114'];
      return {
        ipAddress: ipv4ToUint32(ip), gateway: ipv4ToUint32(gw), netmask: 0xffffff00,
        primaryDns: ipv4ToUint32(dns[0]), secondDns: ipv4ToUint32(dns[1] || '114.114.114.114'),
        serverIp: ipv4ToUint32(gw), leaseDuration: 86400
      };
    }
    function buildIpv6Info() {
      return {
        linkIpv6Address: 'fe80::4aa4:72ff:fe9c:315e',
        globalIpv6Address: '',
        randomGlobalIpv6Address: '',
        uniqueIpv6Address: '',
        randomUniqueIpv6Address: '',
        gateway: '',
        netmask: '',
        primaryDNS: '',
        secondDNS: ''
      };
    }
    return wrapWithFallback('@ohos.wifiManager', {
      ConnState: { SCANNING: 0, CONNECTING: 1, AUTHENTICATING: 2, OBTAINING_IPADDR: 3, CONNECTED: 4, DISCONNECTING: 5, DISCONNECTED: 6, UNKNOWN: 7 },
      WifiDetailState: { UNKNOWN: -1, INACTIVE: 0, ACTIVATED: 1, ACTIVATING: 2, DEACTIVATING: 3, SEMI_ACTIVATING: 4, SEMI_ACTIVE: 5 },
      isWifiActive: function () { return true; },
      isConnected: function () { return true; },
      getWifiDetailState: function () { return 1; },
      getLinkedInfoSync: buildLinkedInfo,
      getLinkedInfo: function () { return asyncResult(arguments, buildLinkedInfo); },
      getScanInfoList: function () { return [{ ssid: 'TP-LINK_5G_8A2F', bssid: 'c8:3a:35:6e:8a:2f', rssi: -45, frequency: 5180, band: 2, securityType: 3 }]; },
      getIpInfo: buildIpInfo,
      getIpv6Info: buildIpv6Info,
      on: function () {},
      off: function () {}
    });
  };

  OHOS_MODULES['geoLocationManager'] = function () {
    function readHostEnvVar(name) {
      try {
        var st = getHapsimStorage();
        if (st && typeof st.getEnv === 'function') {
          var v = st.getEnv(name);
          if (typeof v === 'string' && v.length > 0) return v;
        }
      } catch (_) {}
      try {
        if (G.__HAPSIM_ENV__ && typeof G.__HAPSIM_ENV__[name] === 'string' && G.__HAPSIM_ENV__[name].length > 0) {
          return G.__HAPSIM_ENV__[name];
        }
      } catch (_) {}
      try {
        if (G.process && G.process.env && typeof G.process.env[name] === 'string' && G.process.env[name].length > 0) {
          return G.process.env[name];
        }
      } catch (_) {}
      return '';
    }

    function parseOptFloat(val, fallback) {
      if (val === undefined || val === null || val === '') return fallback;
      var n = Number(val);
      return (typeof n === 'number' && isFinite(n)) ? n : fallback;
    }

    var geoBootBaseMs = Date.now() - (6 * 3600 + 23 * 60 + 17) * 1000;
    function buildLiveLocation() {
      var base = (CFG && CFG.location && typeof CFG.location === 'object') ? CFG.location : {};
      var envLat = readHostEnvVar('HAPSIM_LAT');
      var envLon = readHostEnvVar('HAPSIM_LON');
      var lat = parseOptFloat(envLat, parseOptFloat(base.latitude, 39.9087));
      var lon = parseOptFloat(envLon, parseOptFloat(base.longitude, 116.3975));
      var alt = parseOptFloat(base.altitude, 43.5);
      var acc = parseOptFloat(base.accuracy, 12.0);
      var spd = parseOptFloat(base.speed, 0.0);
      var dir = parseOptFloat(base.direction, 0.0);
      var nowMs = Date.now();
      var bootNs = Math.max(1000000000, (nowMs - geoBootBaseMs)) * 1000000;
      var addMap = (typeof Map === 'function')
        ? new Map([['provider', 'gps'], ['satellites', '12']])
        : { provider: 'gps', satellites: '12' };
      return {
        latitude: lat,
        longitude: lon,
        altitude: alt,
        accuracy: acc,
        speed: spd,
        timeStamp: nowMs,
        direction: dir,
        timeSinceBoot: bootNs,
        additions: ['provider=gps', 'satellites=12'],
        additionSize: 2,
        additionsMap: addMap,
        altitudeAccuracy: 5.0,
        speedAccuracy: 0.5,
        directionAccuracy: 1.0,
        uncertaintyOfTimeSinceBoot: 1000000,
        sourceType: 1
      };
    }

    function buildGeoAddress(reqLat, reqLon, placeHint) {
      var cur = buildLiveLocation();
      var lat = parseOptFloat(reqLat, cur.latitude);
      var lon = parseOptFloat(reqLon, cur.longitude);
      var isBeijing = (Math.abs(lat - 39.9087) < 0.8 && Math.abs(lon - 116.3975) < 0.8);
      var admin = isBeijing ? '北京市' : '北京市';
      var locality = isBeijing ? '北京市' : '北京市';
      var subLoc = (Math.abs(lat - 39.98) < 0.08 && Math.abs(lon - 116.31) < 0.08) ? '海淀区' : '东城区';
      var road = subLoc === '海淀区' ? '中关村大街' : '东长安街';
      var place = placeHint || (subLoc === '海淀区' ? '中关村大街1号' : '天安门东长安街1号');
      var fullDesc = admin + subLoc + road + '1号';
      return {
        latitude: lat,
        longitude: lon,
        locale: 'zh_CN',
        placeName: place,
        countryCode: 'CN',
        countryName: '中国',
        administrativeArea: admin,
        subAdministrativeArea: '',
        locality: locality,
        subLocality: subLoc,
        roadName: road,
        subRoadName: '1号',
        premises: subLoc === '海淀区' ? '中关村' : '天安门',
        postalCode: subLoc === '海淀区' ? '100080' : '100006',
        phoneNumber: '',
        addressUrl: '',
        descriptions: [fullDesc],
        descriptionsSize: 1
      };
    }

    function formatNmeaCoord(val, isLat) {
      var absV = Math.abs(val);
      var deg = Math.floor(absV);
      var min = (absV - deg) * 60.0;
      var degStr = isLat ? (deg < 10 ? '0' + deg : '' + deg) : (deg < 10 ? '00' + deg : (deg < 100 ? '0' + deg : '' + deg));
      var minStr = (min < 10 ? '0' : '') + min.toFixed(4);
      return degStr + minStr;
    }

    function nmeaWithChecksum(body) {
      var cs = 0;
      for (var i = 0; i < body.length; i++) cs ^= body.charCodeAt(i);
      var hex = cs.toString(16).toUpperCase();
      if (hex.length < 2) hex = '0' + hex;
      return '$' + body + '*' + hex + '\r\n';
    }

    function buildNmeaSentence() {
      var loc = buildLiveLocation();
      var d = new Date(loc.timeStamp);
      var pad2 = function (n) { return n < 10 ? '0' + n : '' + n; };
      var hhmmss = pad2(d.getUTCHours()) + pad2(d.getUTCMinutes()) + pad2(d.getUTCSeconds()) + '.00';
      var latS = formatNmeaCoord(loc.latitude, true);
      var ns = loc.latitude >= 0 ? 'N' : 'S';
      var lonS = formatNmeaCoord(loc.longitude, false);
      var ew = loc.longitude >= 0 ? 'E' : 'W';
      return nmeaWithChecksum('GPGGA,' + hhmmss + ',' + latS + ',' + ns + ',' + lonS + ',' + ew + ',1,12,0.9,' + loc.altitude.toFixed(1) + ',M,-8.0,M,,');
    }

    function buildSatelliteStatus() {
      return {
        satellitesNumber: 12,
        satelliteIds: [1, 3, 6, 8, 11, 14, 19, 22, 24, 27, 30, 32],
        carrierToNoiseDensitys: [42.5, 40.2, 39.8, 44.1, 38.6, 41.0, 43.3, 37.9, 40.7, 39.1, 41.8, 42.0],
        altitudes: [65, 52, 48, 71, 36, 58, 62, 41, 49, 55, 67, 44],
        azimuths: [25, 60, 95, 130, 165, 200, 235, 270, 300, 325, 345, 10],
        carrierFrequencies: [1575420000, 1575420000, 1575420000, 1575420000, 1575420000, 1575420000, 1561098000, 1561098000, 1561098000, 1561098000, 1561098000, 1561098000],
        constellationTypes: [1, 1, 1, 1, 1, 1, 5, 5, 5, 5, 5, 5],
        additionalInfo: [3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3]
      };
    }

    var listeners = {
      locationChange: [],
      locationEnabledChange: [],
      cachedGnssLocationsChange: [],
      satelliteStatusChange: [],
      gnssStatusChange: [],
      nmeaMessage: [],
      countryCodeChange: [],
      locationError: []
    };
    var locTimer = null;
    var locIntervalMs = 2000;

    function stopLocTimerIfEmpty() {
      if (listeners.locationChange.length === 0 &&
          listeners.satelliteStatusChange.length === 0 &&
          listeners.gnssStatusChange.length === 0 &&
          listeners.nmeaMessage.length === 0 &&
          listeners.cachedGnssLocationsChange.length === 0) {
        if (locTimer !== null && typeof G.clearInterval === 'function') {
          try { G.clearInterval(locTimer); } catch (_) {}
        }
        locTimer = null;
      }
    }

    function dispatchTick() {
      var cur = buildLiveLocation();
      var snapLoc = listeners.locationChange.slice();
      for (var i = 0; i < snapLoc.length; i++) {
        try { snapLoc[i](cur); } catch (_) {}
      }
      if (listeners.cachedGnssLocationsChange.length > 0) {
        var snapCached = listeners.cachedGnssLocationsChange.slice();
        for (var ci = 0; ci < snapCached.length; ci++) {
          try { snapCached[ci]([cur]); } catch (_) {}
        }
      }
      if (listeners.satelliteStatusChange.length > 0 || listeners.gnssStatusChange.length > 0) {
        var sat = buildSatelliteStatus();
        var snapSat = listeners.satelliteStatusChange.slice().concat(listeners.gnssStatusChange.slice());
        for (var si = 0; si < snapSat.length; si++) {
          try { snapSat[si](sat); } catch (_) {}
        }
      }
      if (listeners.nmeaMessage.length > 0) {
        var nmea = buildNmeaSentence();
        var snapNmea = listeners.nmeaMessage.slice();
        for (var ni = 0; ni < snapNmea.length; ni++) {
          try { snapNmea[ni](nmea); } catch (_) {}
        }
      }
    }

    function ensureLocTimer(intervalMs) {
      if (typeof intervalMs === 'number' && isFinite(intervalMs) && intervalMs > 0) {
        var clamped = Math.max(1000, Math.min(5000, intervalMs));
        if (clamped < locIntervalMs) locIntervalMs = clamped;
      }
      if (locTimer === null && typeof G.setInterval === 'function') {
        locTimer = G.setInterval(dispatchTick, locIntervalMs);
      }
    }

    function extractCbFromArgs(args) {
      for (var i = args.length - 1; i >= 1; i--) {
        if (typeof args[i] === 'function') return args[i];
      }
      return null;
    }

    var geoMod = wrapWithFallback('@ohos.geoLocationManager', {
      LocationRequestPriority: { UNSET: 0x200, ACCURACY: 0x201, LOW_POWER: 0x202, FIRST_FIX: 0x203 },
      LocationRequestScenario: { UNSET: 0x300, NAVIGATION: 0x301, TRAJECTORY_TRACKING: 0x302, CAR_HAILING: 0x303, DAILY_LIFE_SERVICE: 0x304, NO_POWER: 0x305 },
      LocatingScenario: { NAVIGATION: 0x301, SPORT: 0x302, TRANSPORT: 0x303, DAILY_LIFE_SERVICE: 0x304 },
      LocatingPriority: { PRIORITY_ACCURACY: 0x501, PRIORITY_LOCATING_SPEED: 0x502 },
      LocationPrivacyType: { OTHERS: 0, STARTUP: 1, CORE_LOCATION: 2 },
      CountryCodeType: { COUNTRY_CODE_FROM_LOCALE: 1, COUNTRY_CODE_FROM_SIM: 2, COUNTRY_CODE_FROM_LOCATION: 3, COUNTRY_CODE_FROM_NETWORK: 4 },
      SatelliteConstellationCategory: { CONSTELLATION_CATEGORY_UNKNOWN: 0, CONSTELLATION_CATEGORY_GPS: 1, CONSTELLATION_CATEGORY_SBAS: 2, CONSTELLATION_CATEGORY_GLONASS: 3, CONSTELLATION_CATEGORY_QZSS: 4, CONSTELLATION_CATEGORY_BEIDOU: 5, CONSTELLATION_CATEGORY_GALILEO: 6, CONSTELLATION_CATEGORY_IRNSS: 7 },
      LocationSourceType: { GNSS: 1, NETWORK: 2, INDOOR: 3, RTK: 4 },
      PowerConsumptionScenario: { HIGH_POWER_CONSUMPTION: 0x601, STAND_BY: 0x602, NO_POWER_CONSUMPTION: 0x603 },
      GeoLocationErrorCode: { INPUT_PARAMS_ERROR: 401, REVERSE_GEOCODE_ERROR: 3301300, GEOCODE_ERROR: 3301400, LOCATOR_ERROR: 3301200 },
      isLocationEnabled: function () { return true; },
      requestEnableLocation: function () { return asyncResult(arguments, undefined); },
      isLocationPrivacyConfirmed: function () { return true; },
      setLocationPrivacyConfirmStatus: function () {},
      getLastLocation: function () { return buildLiveLocation(); },
      getCurrentLocation: function () {
        return asyncResult(arguments, function () { return buildLiveLocation(); });
      },
      getCountryCode: function () {
        return asyncResult(arguments, { country: 'CN', type: 1 });
      },
      isGeocoderAvailable: function () { return true; },
      getAddressesFromLocation: function (req) {
        var r = (req && typeof req === 'object') ? req : {};
        return asyncResult(arguments, function () {
          return [buildGeoAddress(r.latitude, r.longitude, '')];
        });
      },
      getAddressesFromLocationName: function (req) {
        var r = (req && typeof req === 'object') ? req : {};
        var hint = typeof r.description === 'string' ? r.description : '';
        return asyncResult(arguments, function () {
          return [buildGeoAddress(undefined, undefined, hint)];
        });
      },
      getCachedGnssLocationsSize: function () { return asyncResult(arguments, 1); },
      flushCachedGnssLocations: function () { return asyncResult(arguments, undefined); },
      sendCommand: function () { return asyncResult(arguments, undefined); },
      on: function (type) {
        var t = String(type || '');
        var cb = extractCbFromArgs(arguments);
        if (!cb) return;
        var list = listeners[t];
        if (!list) {
          list = [];
          listeners[t] = list;
        }
        if (list.indexOf(cb) < 0) list.push(cb);
        var req = (arguments.length >= 3 && arguments[1] && typeof arguments[1] === 'object') ? arguments[1] : null;
        var reqMs = (req && typeof req.timeInterval === 'number' && req.timeInterval > 0) ? (req.timeInterval * 1000) : 2000;
        var defer = function (fn) {
          if (typeof G.setTimeout === 'function') G.setTimeout(fn, 20);
          else Promise.resolve().then(fn);
        };
        if (t === 'locationChange') {
          defer(function () {
            if (listeners.locationChange.indexOf(cb) >= 0) {
              try { cb(buildLiveLocation()); } catch (_) {}
            }
          });
          ensureLocTimer(reqMs);
        } else if (t === 'cachedGnssLocationsChange') {
          defer(function () {
            if (listeners.cachedGnssLocationsChange.indexOf(cb) >= 0) {
              try { cb([buildLiveLocation()]); } catch (_) {}
            }
          });
          ensureLocTimer(reqMs);
        } else if (t === 'satelliteStatusChange' || t === 'gnssStatusChange') {
          defer(function () {
            if (list.indexOf(cb) >= 0) {
              try { cb(buildSatelliteStatus()); } catch (_) {}
            }
          });
          ensureLocTimer(2000);
        } else if (t === 'nmeaMessage') {
          defer(function () {
            if (listeners.nmeaMessage.indexOf(cb) >= 0) {
              try { cb(buildNmeaSentence()); } catch (_) {}
            }
          });
          ensureLocTimer(2000);
        } else if (t === 'countryCodeChange') {
          defer(function () {
            if (listeners.countryCodeChange.indexOf(cb) >= 0) {
              try { cb({ country: 'CN', type: 1 }); } catch (_) {}
            }
          });
        }
      },
      off: function (type, cb) {
        var t = String(type || '');
        var list = listeners[t];
        if (!list) return;
        if (typeof cb === 'function') {
          var idx = list.indexOf(cb);
          if (idx >= 0) list.splice(idx, 1);
        } else {
          list.length = 0;
        }
        stopLocTimerIfEmpty();
      }
    });
    return geoMod;
  };
  OHOS_MODULES['geolocation'] = OHOS_MODULES['geoLocationManager'];

  OHOS_MODULES['sensor'] = function () {
    function FusionPressureResponse() {
      this.pressure = 1013.25;
      this.timestamp = Date.now() * 1000000;
    }
    return wrapWithFallback('@ohos.sensor', {
      SensorId: { ACCELEROMETER: 1, GYROSCOPE: 2, AMBIENT_LIGHT: 5, MAGNETIC_FIELD: 6, BAROMETER: 8, HALL: 10, PROXIMITY: 12, ORIENTATION: 256, GRAVITY: 257, LINEAR_ACCELEROMETER: 258, ROTATION_VECTOR: 259, PEDOMETER: 266 },
      FusionPressureResponse: FusionPressureResponse,
      on: function () {},
      once: function () {},
      off: function () {},
      getSensorList: function () { return asyncResult(arguments, []); },
      getSensorListSync: function () { return []; }
    });
  };

  OHOS_MODULES['graphics.displaySync'] = function () {
    function createDisplaySync() {
      var frameListeners = [];
      var timerId = null;
      var fps = 60;
      var range = { expected: 60, min: 30, max: 120 };
      var startMs = Date.now();
      function stopTimer() {
        if (timerId !== null && typeof G.clearInterval === 'function') {
          try { G.clearInterval(timerId); } catch (_) {}
        }
        timerId = null;
      }
      return {
        setExpectedFrameRateRange: function (r) {
          if (r && typeof r === 'object') {
            range = Object.assign({}, range, r);
            var exp = Number(r.expected || r.max || 60);
            if (isFinite(exp) && exp >= 15 && exp <= 120) fps = exp;
          }
        },
        on: function (type, cb) {
          if (String(type || '') === 'frame' && typeof cb === 'function') {
            if (frameListeners.indexOf(cb) < 0) frameListeners.push(cb);
          }
        },
        off: function (type, cb) {
          if (String(type || '') === 'frame') {
            if (typeof cb === 'function') {
              var idx = frameListeners.indexOf(cb);
              if (idx >= 0) frameListeners.splice(idx, 1);
            } else {
              frameListeners.length = 0;
            }
            if (frameListeners.length === 0) stopTimer();
          }
        },
        start: function () {
          if (timerId !== null || typeof G.setInterval !== 'function') return;
          var periodMs = Math.max(16, Math.round(1000 / Math.max(15, Math.min(60, fps))));
          timerId = G.setInterval(function () {
            if (frameListeners.length === 0) return;
            var tsNs = (Date.now() - startMs + 1000) * 1000000;
            var info = { timestamp: tsNs, targetTimestamp: tsNs + periodMs * 1000000 };
            var snap = frameListeners.slice();
            for (var i = 0; i < snap.length; i++) {
              try { snap[i](info); } catch (_) {}
            }
          }, periodMs);
        },
        stop: function () {
          stopTimer();
        }
      };
    }
    return wrapWithFallback('@ohos.graphics.displaySync', {
      create: createDisplaySync
    });
  };

  OHOS_MODULES['identifier.oaid'] = function () {
    // Dynamically read per-slot OAID from CFG.device.oaid (fallback to valid RFC 4122 hex UUID
    // so SecurityGuard never rejects with error 207029905).
    function getSlotOaid() {
      var v = CFG.device && CFG.device.oaid ? String(CFG.device.oaid).trim() : '';
      return v || 'a4f8b249-2900-4063-9c71-8e5d3a1f2049';
    }
    return wrapWithFallback('@ohos.identifier.oaid', {
      getOAID: function () {
        var oaid = getSlotOaid();
        var last = arguments.length > 0 ? arguments[arguments.length - 1] : undefined;
        if (typeof last === 'function') {
          try {
            last(undefined, oaid);
          } catch (e) {
            if (e && String(e).indexOf('code') !== -1) {
              try { last({ code: 0, message: '' }, oaid); } catch (_) {}
            }
          }
          return undefined;
        }
        return Promise.resolve(oaid);
      },
      getOAIDSync: function () { return getSlotOaid(); },
      resetOAID: function () {}
    });
  };

  OHOS_MODULES['hidebug'] = function () {
    return wrapWithFallback('@ohos.hidebug', {
      isDebugState: function () { return false; },
      getPss: function () { return BigInt(65536); },
      getVss: function () { return BigInt(524288); },
      getRss: function () { return BigInt(98304); },
      getNativeHeapSize: function () { return BigInt(32768); },
      getNativeHeapAllocatedSize: function () { return BigInt(16384); },
      getNativeHeapFreeSize: function () { return BigInt(16384); },
      getSharedDirty: function () { return BigInt(4096); },
      getPrivateDirty: function () { return BigInt(8192); },
      getCpuUsage: function () { return 0.05; },
      getSystemCpuUsage: function () { return 0.12; },
      getAppNativeMemInfo: function () {
        return {
          pss: BigInt(65536), vss: BigInt(524288), rss: BigInt(98304),
          sharedDirty: BigInt(4096), privateDirty: BigInt(8192),
          sharedClean: BigInt(16384), privateClean: BigInt(4096)
        };
      },
      getSystemMemInfo: function () { return { totalMem: BigInt(12582912), freeMem: BigInt(6291456), availableMem: BigInt(8388608) }; },
      getAppVMMemoryInfo: function () { return { totalHeap: BigInt(262144), heapUsed: BigInt(65536), allArraySize: BigInt(8192) }; }
    });
  };

  OHOS_MODULES['hiSysEvent'] = function () {
    return wrapWithFallback('@ohos.hiSysEvent', {
      EventType: { FAULT: 1, STATISTIC: 2, SECURITY: 3, BEHAVIOR: 4 },
      write: function () { return asyncResult(arguments, undefined); }
    });
  };

  OHOS_MODULES['hiviewdfx.hiAppEvent'] = function () {
    return wrapWithFallback('@ohos.hiviewdfx.hiAppEvent', {
      EventType: { FAULT: 1, STATISTIC: 2, SECURITY: 3, BEHAVIOR: 4 },
      write: function () { return asyncResult(arguments, undefined); },
      configure: function () {},
      addWatcher: function () { return {}; },
      removeWatcher: function () {},
      addProcessor: function () { return 1; },
      removeProcessor: function () {}
    });
  };

  OHOS_MODULES['hiTraceMeter'] = function () {
    return wrapWithFallback('@ohos.hiTraceMeter', {
      startTrace: function () {}, finishTrace: function () {}, traceByValue: function () {},
      startAsyncTrace: function () {}, finishAsyncTrace: function () {}
    });
  };

  OHOS_MODULES['arkui.componentUtils'] = function () {
    function makeDefaultRect() {
      return {
        size: { width: CFG.width || 1080, height: 120 },
        localOffset: { x: 0, y: 0 },
        windowOffset: { x: 0, y: 0 },
        screenOffset: { x: 0, y: 0 },
        translate: { x: 0, y: 0, z: 0 },
        scale: { x: 1, y: 1, z: 1, centerX: 0, centerY: 0 },
        rotate: { x: 0, y: 0, z: 0, angle: 0, centerX: 0, centerY: 0 },
        transform: [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]
      };
    }
    var _inGetRectById = false;
    return wrapWithFallback('@ohos.arkui.componentUtils', {
      getRectangleById: function (id) {
        if (_inGetRectById) return makeDefaultRect();
        _inGetRectById = true;
        try {
          var ru = tryResolveRealUIContext();
          if (ru && typeof ru.getComponentUtils === 'function') {
            var cu = ru.getComponentUtils();
            if (cu && typeof cu.getRectangleById === 'function') {
              var r = cu.getRectangleById(String(id || ''));
              if (r && typeof r === 'object') return r;
            }
          }
        } catch (_) {
        } finally {
          _inGetRectById = false;
        }
        return makeDefaultRect();
      }
    });
  };

  OHOS_MODULES['arkui.componentSnapshot'] = function () {
    function makeSnapPm() {
      try {
        var img = getOhosPolyfill('multimedia.image');
        if (img && typeof img.createPixelMapSync === 'function') {
          var buf = new ArrayBuffer(16);
          return img.createPixelMapSync(buf, { size: { width: 2, height: 2 }, pixelFormat: 3, editable: true });
        }
      } catch (_) {}
      return {
        isEditable: false,
        getImageInfoSync: function () { return { size: { width: 2, height: 2 }, pixelFormat: 3, stride: 8 }; },
        getImageInfo: function () { return asyncResult(arguments, { size: { width: 2, height: 2 }, pixelFormat: 3, stride: 8 }); },
        readPixelsToBufferSync: function () {},
        readPixelsToBuffer: function () { return asyncResult(arguments, undefined); },
        release: function () { return asyncResult(arguments, undefined); }
      };
    }
    return wrapWithFallback('@ohos.arkui.componentSnapshot', {
      get: function () { return asyncResult(arguments, function () { return makeSnapPm(); }); },
      getSync: function () { return makeSnapPm(); },
      createFromBuilder: function () { return asyncResult(arguments, function () { return makeSnapPm(); }); },
      getWithUniqueId: function () { return asyncResult(arguments, function () { return makeSnapPm(); }); },
      getSyncWithUniqueId: function () { return makeSnapPm(); }
    });
  };

  OHOS_MODULES['arkui.observer'] = function () {
    installArkUINavObserverBridge();
    return wrapWithFallback('@ohos.arkui.observer', {
      NavDestinationState: { ON_SHOWN: 0, ON_HIDDEN: 1, ON_APPEAR: 2, ON_DISAPPEAR: 3, ON_WILL_SHOW: 4, ON_WILL_HIDE: 5, ON_WILL_APPEAR: 6, ON_WILL_DISAPPEAR: 7, ON_BACKPRESS: 100 },
      RouterPageState: { ABOUT_TO_APPEAR: 0, ABOUT_TO_DISAPPEAR: 1, ON_PAGE_SHOW: 2, ON_PAGE_HIDE: 3, ON_BACK_PRESS: 4 },
      on: function () { installArkUINavObserverBridge(); _obsAdd(true, arguments); },
      off: function () { _obsRemove(true, arguments); }
    });
  };

  OHOS_MODULES['inputMethod'] = function () {
    var defaultIm = {
      packageName: 'com.huawei.hmos.inputmethod',
      methodId: 'default',
      name: 'com.huawei.hmos.inputmethod',
      id: 'default',
      label: 'Celia Keyboard',
      labelId: 0,
      icon: '',
      iconId: 0
    };
    var ctrl = {
      attach: function () { return asyncResult(arguments, undefined); },
      detach: function () { return asyncResult(arguments, undefined); },
      showTextInput: function () { return asyncResult(arguments, undefined); },
      hideTextInput: function () { return asyncResult(arguments, undefined); },
      stopInputSession: function () { return asyncResult(arguments, true); },
      on: function () {}, off: function () {}
    };
    var setting = {
      getAllInputMethodsSync: function () { return [Object.assign({}, defaultIm)]; },
      getAllInputMethods: function () { return asyncResult(arguments, [Object.assign({}, defaultIm)]); },
      getInputMethodsSync: function () { return [Object.assign({}, defaultIm)]; },
      getInputMethods: function () { return asyncResult(arguments, [Object.assign({}, defaultIm)]); },
      listInputMethodSync: function () { return [Object.assign({}, defaultIm)]; },
      listInputMethod: function () { return asyncResult(arguments, [Object.assign({}, defaultIm)]); },
      listInputMethodSubtypeSync: function () { return []; },
      listInputMethodSubtype: function () { return asyncResult(arguments, []); },
      listCurrentInputMethodSubtypeSync: function () { return []; },
      listCurrentInputMethodSubtype: function () { return asyncResult(arguments, []); },
      on: function () {},
      off: function () {}
    };
    return wrapWithFallback('@ohos.inputMethod', {
      getController: function () { return ctrl; },
      getSetting: function () { return setting; },
      getCurrentInputMethod: function () { return Object.assign({}, defaultIm); },
      getDefaultInputMethod: function () { return Object.assign({}, defaultIm); }
    });
  };

  function resolveImageInputForNative(src) {
    if (src === null || src === undefined) return null;
    if (src instanceof ArrayBuffer || ArrayBuffer.isView(src)) return src;
    if (typeof src === 'number') {
      var fdObj = vfsFds[src];
      if (fdObj && !fdObj.closed && fdObj.path) {
        var f = vfsLoadFromStorageIfMissing(fdObj.path);
        if (f && f.bytes) return f.bytes;
      }
      return src;
    }
    if (typeof src === 'string') {
      var s = src.trim();
      if (s.indexOf('file://') === 0) s = s.replace(/^file:\/\/[^\/]*/, '') || '/';
      if (s.indexOf('/data/storage/') === 0) {
        var f2 = vfsLoadFromStorageIfMissing(vfsNormPath(s));
        if (f2 && f2.bytes) return f2.bytes;
      }
      return s;
    }
    if (typeof src === 'object') {
      if (typeof src.fd === 'number') {
        var fdObj2 = vfsFds[src.fd];
        if (fdObj2 && !fdObj2.closed && fdObj2.path) {
          var f3 = vfsLoadFromStorageIfMissing(fdObj2.path);
          if (f3 && f3.bytes) {
            var off = Number(src.offset) || 0;
            var len = Number(src.length);
            return (len > 0) ? f3.bytes.subarray(off, off + len) : f3.bytes.subarray(off);
          }
        }
        return src.fd;
      }
      if (typeof src.__hapsimImagePath === 'string' && src.__hapsimImagePath) {
        return src.__hapsimImagePath;
      }
      if (src.__hapsimSrc !== undefined) return resolveImageInputForNative(src.__hapsimSrc);
    }
    return null;
  }

  OHOS_MODULES['multimedia.image'] = function () {
    function makeColorSpaceObj(csName) {
      var nameVal = typeof csName === 'number' ? csName : 4; // SRGB = 4
      return {
        getColorSpaceName: function () { return nameVal; },
        getWhitePoint: function () { return [0.3127, 0.329]; },
        getGamma: function () { return 2.2; }
      };
    }

    function makePixelMap(w, h, meta) {
      var width = Math.max(1, Math.floor(Number(w) || 1));
      var height = Math.max(1, Math.floor(Number(h) || 1));
      var m = meta || {};
      var mimeType = m.mimeType || 'image/png';
      var pixelFormat = m.pixelFormat || 3;
      var colorSpace = makeColorSpaceObj(m.colorSpace || 4);
      var rgbaCache = m.rgbaBytes instanceof ArrayBuffer ? m.rgbaBytes : null;
      var released = false;

      function ensureRgbaBuffer() {
        if (rgbaCache) return rgbaCache;
        var hi = getHapsimImage();
        if (hi && typeof hi.decodeToRgbaSync === 'function' && (m.src !== undefined || m.path)) {
          try {
            var inp = m.path || resolveImageInputForNative(m.src);
            if (inp !== null) {
              var dec = hi.decodeToRgbaSync(inp, { desiredSize: { width: width, height: height }, pixelFormat: pixelFormat });
              if (dec && dec.bytes instanceof ArrayBuffer) {
                rgbaCache = dec.bytes;
                if (dec.width > 0) width = dec.width;
                if (dec.height > 0) height = dec.height;
                return rgbaCache;
              }
            }
          } catch (_) {}
        }
        rgbaCache = new ArrayBuffer(width * height * 4);
        return rgbaCache;
      }

      var pm = wrapWithFallback('image.PixelMap', {
        isEditable: true,
        isStrideAlignment: false,
        __hapsimImageUri: m.uri || '',
        __hapsimImagePath: m.path || '',
        __hapsimSrc: m.src,
        getImageInfoSync: function () {
          return {
            size: { width: width, height: height },
            pixelFormat: pixelFormat,
            colorSpace: colorSpace.getColorSpaceName(),
            density: CFG.density || 480,
            stride: width * 4,
            alphaType: 2,
            mimeType: mimeType,
            isHdr: false
          };
        },
        getImageInfo: function () { var self = this; return asyncResult(arguments, function () { return self.getImageInfoSync(); }); },
        getColorSpace: function () { return colorSpace; },
        setColorSpace: function (cs) { if (cs && typeof cs.getColorSpaceName === 'function') colorSpace = cs; },
        getBytesNumberPerRow: function () { return width * 4; },
        getPixelBytesNumber: function () { return width * height * 4; },
        getDensity: function () { return CFG.density || 480; },
        readPixelsToBufferSync: function (dst) {
          if (dst instanceof ArrayBuffer || ArrayBuffer.isView(dst)) {
            var srcAb = ensureRgbaBuffer();
            var dstView = dst instanceof ArrayBuffer ? new Uint8Array(dst) : new Uint8Array(dst.buffer, dst.byteOffset, dst.byteLength);
            var srcView = new Uint8Array(srcAb, 0, Math.min(dstView.byteLength, srcAb.byteLength));
            dstView.set(srcView);
          }
        },
        readPixelsToBuffer: function (dst) { this.readPixelsToBufferSync(dst); return asyncResult(arguments, undefined); },
        readPixelsSync: function (area) {
          if (area && area.pixels) this.readPixelsToBufferSync(area.pixels);
        },
        readPixels: function (area) { this.readPixelsSync(area); return asyncResult(arguments, undefined); },
        writeBufferToPixelsSync: function (srcBuf) {
          var bytes = srcBuf instanceof ArrayBuffer ? srcBuf : (ArrayBuffer.isView(srcBuf) ? srcBuf.buffer.slice(srcBuf.byteOffset, srcBuf.byteOffset + srcBuf.byteLength) : null);
          if (bytes) {
            rgbaCache = bytes;
            var hi = getHapsimImage();
            if (hi && typeof hi.encodeRgbaToFileSync === 'function') {
              try {
                var enc = hi.encodeRgbaToFileSync(bytes, width, height, pixelFormat);
                if (enc && enc.uri) {
                  pm.__hapsimImageUri = enc.uri;
                  pm.__hapsimImagePath = enc.path || '';
                }
              } catch (_) {}
            }
          }
        },
        writeBufferToPixels: function (srcBuf) { this.writeBufferToPixelsSync(srcBuf); return asyncResult(arguments, undefined); },
        scaleSync: function (x, y) {
          var sx = Number(x) || 1, sy = Number(y) || 1;
          width = Math.max(1, Math.round(width * sx));
          height = Math.max(1, Math.round(height * sy));
        },
        scale: function (x, y) { this.scaleSync(x, y); return asyncResult(arguments, undefined); },
        cropSync: function (region) {
          if (region && region.size) {
            if (region.size.width > 0) width = Math.round(region.size.width);
            if (region.size.height > 0) height = Math.round(region.size.height);
          }
        },
        crop: function (region) { this.cropSync(region); return asyncResult(arguments, undefined); },
        rotateSync: function () {},
        rotate: function () { return asyncResult(arguments, undefined); },
        flipSync: function () {},
        flip: function () { return asyncResult(arguments, undefined); },
        translateSync: function () {},
        translate: function () { return asyncResult(arguments, undefined); },
        opacitySync: function () {},
        opacity: function () { return asyncResult(arguments, undefined); },
        setMemoryNameSync: function () {},
        setMemoryName: function () { return asyncResult(arguments, undefined); },
        setTransferDetached: function () {},
        toSdr: function () { return asyncResult(arguments, undefined); },
        applyColorSpace: function () { return asyncResult(arguments, undefined); },
        getMetadata: function () { return asyncResult(arguments, {}); },
        setMetadata: function () { return asyncResult(arguments, undefined); },
        marshalling: function () { return true; },
        unmarshalling: function () { return pm; },
        cloneSync: function () { return makePixelMap(width, height, { uri: pm.__hapsimImageUri, path: pm.__hapsimImagePath, src: m.src, mimeType: mimeType, pixelFormat: pixelFormat, rgbaBytes: rgbaCache }); },
        clone: function () { var self = this; return asyncResult(arguments, function () { return self.cloneSync(); }); },
        release: function () { released = true; rgbaCache = null; return asyncResult(arguments, undefined); }
      });
      return pm;
    }

    function makeImageSource(src) {
      var cachedInfo = null;
      function getNativeInfo() {
        if (cachedInfo) return cachedInfo;
        var hi = getHapsimImage();
        if (hi && typeof hi.getImageInfoSync === 'function') {
          try {
            var inp = resolveImageInputForNative(src);
            if (inp !== null) {
              var info = hi.getImageInfoSync(inp);
              if (info && info.width > 0 && info.height > 0) {
                cachedInfo = info;
                return cachedInfo;
              }
            }
          } catch (_) {}
        }
        return null;
      }

      function decodeOne(opts, frameIdx) {
        var hi = getHapsimImage();
        var decOpts = {};
        if (opts && opts.desiredSize && opts.desiredSize.width > 0 && opts.desiredSize.height > 0) {
          decOpts.desiredSize = { width: Math.round(opts.desiredSize.width), height: Math.round(opts.desiredSize.height) };
        }
        if (typeof frameIdx === 'number' && frameIdx >= 0) decOpts.index = frameIdx;
        else if (opts && typeof opts.index === 'number') decOpts.index = opts.index;
        if (hi && typeof hi.decodeToFileSync === 'function') {
          try {
            var inp = resolveImageInputForNative(src);
            if (inp !== null) {
              var dec = hi.decodeToFileSync(inp, decOpts);
              if (dec && dec.uri) {
                return makePixelMap(dec.width || 64, dec.height || 64, {
                  uri: dec.uri,
                  path: dec.path || '',
                  src: src,
                  mimeType: dec.mimeType || 'image/png',
                  pixelFormat: (opts && opts.desiredPixelFormat) || 3
                });
              }
            }
          } catch (_) {}
        }
        var info = getNativeInfo();
        var w = (opts && opts.desiredSize && opts.desiredSize.width) || (info && info.width) || 64;
        var h = (opts && opts.desiredSize && opts.desiredSize.height) || (info && info.height) || 64;
        return makePixelMap(w, h, { src: src, mimeType: (info && info.mimeType) || 'image/png' });
      }

      return wrapWithFallback('image.ImageSource', {
        __hapsimSrc: src,
        getImageInfoSync: function () {
          var info = getNativeInfo();
          var w = (info && info.width) || 64;
          var h = (info && info.height) || 64;
          return {
            size: { width: w, height: h },
            pixelFormat: 3,
            colorSpace: 4,
            alphaType: 2,
            density: CFG.density || 480,
            stride: w * 4,
            mimeType: (info && info.mimeType) || 'image/png',
            isHdr: false
          };
        },
        getImageInfo: function () { var self = this; return asyncResult(arguments, function () { return self.getImageInfoSync(); }); },
        getImageProperty: function (key) {
          var info = getNativeInfo();
          if (key === 'Orientation') return asyncResult(arguments, String((info && info.orientation) || 1));
          if (key === 'ImageWidth') return asyncResult(arguments, String((info && info.width) || 64));
          if (key === 'ImageLength') return asyncResult(arguments, String((info && info.height) || 64));
          return asyncResult(arguments, '');
        },
        getImagePropertySync: function (key) {
          var info = getNativeInfo();
          if (key === 'Orientation') return String((info && info.orientation) || 1);
          if (key === 'ImageWidth') return String((info && info.width) || 64);
          if (key === 'ImageLength') return String((info && info.height) || 64);
          return '';
        },
        createPixelMapSync: function (opts) { return decodeOne(opts); },
        createPixelMap: function (opts) {
          var o = (opts && typeof opts === 'object') ? opts : undefined;
          return asyncResult(arguments, function () { return decodeOne(o); });
        },
        createPixelMapListSync: function (opts) {
          var info = getNativeInfo();
          var cnt = Math.min(Math.max(1, (info && info.frameCount) || 1), 16);
          var list = [];
          for (var i = 0; i < cnt; i++) list.push(decodeOne(opts, i));
          return list;
        },
        createPixelMapList: function (opts) {
          var o = (opts && typeof opts === 'object') ? opts : undefined;
          var self = this;
          return asyncResult(arguments, function () { return self.createPixelMapListSync(o); });
        },
        getDelayTimeListSync: function () {
          var info = getNativeInfo();
          var cnt = Math.max(1, (info && info.frameCount) || 1);
          var out = [];
          for (var i = 0; i < cnt; i++) out.push(100);
          return out;
        },
        getDelayTimeList: function () {
          var self = this;
          return asyncResult(arguments, function () { return self.getDelayTimeListSync(); });
        },
        getDisposalTypeListSync: function () {
          var info = getNativeInfo();
          var cnt = Math.max(1, (info && info.frameCount) || 1);
          var out = [];
          for (var i = 0; i < cnt; i++) out.push(0);
          return out;
        },
        getDisposalTypeList: function () {
          var self = this;
          return asyncResult(arguments, function () { return self.getDisposalTypeListSync(); });
        },
        getFrameCountSync: function () {
          var info = getNativeInfo();
          return (info && info.frameCount) || 1;
        },
        getFrameCount: function () {
          var self = this;
          return asyncResult(arguments, function () { return self.getFrameCountSync(); });
        },
        release: function () { cachedInfo = null; return asyncResult(arguments, undefined); }
      });
    }

    function convertPixelsToRgba(srcBytes, w, h, pf) {
      var pixels = w * h;
      if ((pf === 3 || pf === 4) && srcBytes.byteLength >= pixels * 4) {
        return { ab: srcBytes.buffer.slice(srcBytes.byteOffset, srcBytes.byteOffset + pixels * 4), pf: pf };
      }
      if (pf === 1 && srcBytes.byteLength >= pixels * 4) {
        var out1 = new Uint8Array(pixels * 4);
        for (var i1 = 0; i1 < pixels * 4; i1 += 4) {
          out1[i1] = srcBytes[i1 + 1]; out1[i1 + 1] = srcBytes[i1 + 2]; out1[i1 + 2] = srcBytes[i1 + 3]; out1[i1 + 3] = srcBytes[i1];
        }
        return { ab: out1.buffer, pf: 3 };
      }
      if (pf === 5 && srcBytes.byteLength >= pixels * 3) {
        var out5 = new Uint8Array(pixels * 4);
        for (var p5 = 0, q5 = 0; p5 < pixels * 3; p5 += 3, q5 += 4) {
          out5[q5] = srcBytes[p5]; out5[q5 + 1] = srcBytes[p5 + 1]; out5[q5 + 2] = srcBytes[p5 + 2]; out5[q5 + 3] = 255;
        }
        return { ab: out5.buffer, pf: 3 };
      }
      if (pf === 2 && srcBytes.byteLength >= pixels * 2) {
        var out2 = new Uint8Array(pixels * 4);
        for (var p2 = 0, q2 = 0; p2 < pixels * 2; p2 += 2, q2 += 4) {
          var v16 = srcBytes[p2] | (srcBytes[p2 + 1] << 8);
          out2[q2] = Math.round(((v16 >>> 11) & 0x1f) * 255 / 31);
          out2[q2 + 1] = Math.round(((v16 >>> 5) & 0x3f) * 255 / 63);
          out2[q2 + 2] = Math.round((v16 & 0x1f) * 255 / 31);
          out2[q2 + 3] = 255;
        }
        return { ab: out2.buffer, pf: 3 };
      }
      if ((pf === 8 || pf === 9) && srcBytes.byteLength >= Math.floor(pixels * 3 / 2)) {
        // NV21 (pf=8: Y + interleaved VU) or NV12 (pf=9: Y + interleaved UV) -> RGBA_8888 (BT.601)
        var outY = new Uint8Array(pixels * 4);
        var uvOff = pixels;
        var isNv21 = (pf === 8);
        for (var y = 0; y < h; y++) {
          var yRow = y * w;
          var uvRow = uvOff + (y >> 1) * w;
          var dstRow = yRow * 4;
          for (var x = 0; x < w; x++) {
            var Y = srcBytes[yRow + x];
            var uvIdx = uvRow + (x & ~1);
            var V = (isNv21 ? srcBytes[uvIdx] : srcBytes[uvIdx + 1]) - 128;
            var U = (isNv21 ? srcBytes[uvIdx + 1] : srcBytes[uvIdx]) - 128;
            var r = Y + ((359 * V) >> 8);
            var g = Y - ((88 * U + 183 * V) >> 8);
            var b = Y + ((454 * U) >> 8);
            var d = dstRow + x * 4;
            outY[d] = r < 0 ? 0 : (r > 255 ? 255 : r);
            outY[d + 1] = g < 0 ? 0 : (g > 255 ? 255 : g);
            outY[d + 2] = b < 0 ? 0 : (b > 255 ? 255 : b);
            outY[d + 3] = 255;
          }
        }
        return { ab: outY.buffer, pf: 3 };
      }
      return null;
    }

    function createPixelMapFromBuffer(buf, opts) {
      var w = (opts && opts.size && opts.size.width) ? Math.max(1, Math.round(opts.size.width)) : 1;
      var h = (opts && opts.size && opts.size.height) ? Math.max(1, Math.round(opts.size.height)) : 1;
      // OpenHarmony InitializationOptions: srcPixelFormat describes input buffer layout, pixelFormat is target
      var srcPf = (opts && opts.srcPixelFormat) || (opts && opts.pixelFormat) || 3;
      var dstPf = (opts && opts.pixelFormat) || srcPf;
      var meta = { pixelFormat: dstPf };
      var hi = getHapsimImage();
      if (buf && (buf instanceof ArrayBuffer || ArrayBuffer.isView(buf))) {
        var view = buf instanceof ArrayBuffer ? new Uint8Array(buf) : new Uint8Array(buf.buffer, buf.byteOffset, buf.byteLength);
        var ab = view.buffer.slice(view.byteOffset, view.byteOffset + view.byteLength);
        meta.rgbaBytes = ab;
        if (hi && typeof hi.encodeRgbaToFileSync === 'function') {
          try {
            var conv = convertPixelsToRgba(view, w, h, srcPf);
            if (!conv && dstPf !== srcPf) conv = convertPixelsToRgba(view, w, h, dstPf);
            if (conv) {
              var enc = hi.encodeRgbaToFileSync(conv.ab, w, h, conv.pf);
              if (enc && enc.uri) {
                meta.uri = enc.uri;
                meta.path = enc.path || '';
              }
            }
          } catch (_) {}
        }
      }
      return makePixelMap(w, h, meta);
    }

    return wrapWithFallback('@ohos.multimedia.image', {
      PixelMapFormat: { UNKNOWN: 0, ARGB_8888: 1, RGB_565: 2, RGBA_8888: 3, BGRA_8888: 4, RGB_888: 5, ALPHA_8: 6, RGBA_F16: 7, NV21: 8, NV12: 9, RGBA_1010102: 10 },
      AlphaType: { UNKNOWN: 0, OPAQUE: 1, PREMUL: 2, UNPREMUL: 3 },
      DecodingDynamicRange: { AUTO: 0, SDR: 1, HDR: 2 },
      createImageSource: makeImageSource,
      createPixelMapSync: createPixelMapFromBuffer,
      createPixelMap: function (buf, opts) {
        return asyncResult(arguments, function () { return createPixelMapFromBuffer(buf, opts); });
      },
      createImagePacker: function () {
        function packSync(source, opts) {
          var hi = getHapsimImage();
          if (hi && typeof hi.packToDataSync === 'function' && source) {
            try {
              var inp = resolveImageInputForNative(source);
              if (inp !== null) {
                var packed = hi.packToDataSync(inp, opts || { format: 'image/jpeg', quality: 90 });
                if (packed instanceof ArrayBuffer) return packed;
              }
            } catch (_) {}
          }
          return new ArrayBuffer(0);
        }
        return {
          packing: function (source, opts) { return asyncResult(arguments, function () { return packSync(source, opts); }); },
          packToData: function (source, opts) { return asyncResult(arguments, function () { return packSync(source, opts); }); },
          packToDataFromPixelmapSequence: function () { return asyncResult(arguments, new ArrayBuffer(0)); },
          release: function () { return asyncResult(arguments, undefined); }
        };
      }
    });
  };

  OHOS_MODULES['data.uniformTypeDescriptor'] = function () {
    return wrapWithFallback('@ohos.data.uniformTypeDescriptor', {
      UniformDataType: { TEXT: 'general.text', PLAIN_TEXT: 'general.plain-text', HTML: 'general.html', HYPERLINK: 'general.hyperlink', IMAGE: 'general.image', PNG: 'general.png', JPEG: 'general.jpeg', VIDEO: 'general.video', AUDIO: 'general.audio', FILE: 'general.file', DIRECTORY: 'general.directory' },
      getUniformDataTypeByFilenameExtension: function (ext) { return 'general.object'; },
      getUniformDataTypeByMIMEType: function (mime) { return 'general.object'; },
      getTypeDescriptor: function (id) { return { typeId: id || 'general.object', belongingToTypes: [], description: '', mimeTypes: [], filenameExtensions: [] }; }
    });
  };

  OHOS_MODULES['notificationManager'] = function () {
    return wrapWithFallback('@ohos.notificationManager', {
      isNotificationEnabledSync: function () { return true; },
      isNotificationEnabled: function () { return asyncResult(arguments, true); },
      requestEnableNotification: function () { return asyncResult(arguments, undefined); },
      publish: function () { return asyncResult(arguments, undefined); },
      cancel: function () { return asyncResult(arguments, undefined); },
      cancelAll: function () { return asyncResult(arguments, undefined); },
      setBadgeNumber: function () { return asyncResult(arguments, undefined); }
    });
  };

  OHOS_MODULES['resourceschedule.backgroundTaskManager'] = function () {
    return wrapWithFallback('@ohos.resourceschedule.backgroundTaskManager', {
      BackgroundMode: { DATA_TRANSFER: 1, AUDIO_PLAYBACK: 2, AUDIO_RECORDING: 3, LOCATION: 4, BLUETOOTH_INTERACTION: 5, MULTI_DEVICE_CONNECTION: 6, TASK_KEEPING: 9 },
      requestSuspendDelay: function () { return { requestId: 1, actualDelayTime: 180000 }; },
      cancelSuspendDelay: function () {},
      startBackgroundRunning: function () { return asyncResult(arguments, undefined); },
      stopBackgroundRunning: function () { return asyncResult(arguments, undefined); }
    });
  };

  OHOS_MODULES['app.ability.wantConstant'] = function () {
    return wrapWithFallback('@ohos.app.ability.wantConstant', {
      Flags: { FLAG_AUTH_READ_URI_PERMISSION: 1, FLAG_AUTH_WRITE_URI_PERMISSION: 2, FLAG_INSTALL_ON_DEMAND: 2048 },
      Params: { ABILITY_BACK_TO_OTHER_MISSION_STACK: 'ability.params.backToOtherMissionStack', APP_CLONE_INDEX_KEY: 'ohos.extra.param.key.appCloneIndex' }
    });
  };

  OHOS_MODULES['app.ability.wantAgent'] = function () {
    return wrapWithFallback('@ohos.app.ability.wantAgent', {
      OperationType: { UNKNOWN_TYPE: 0, START_ABILITY: 1, START_ABILITIES: 2, START_SERVICE: 3, SEND_COMMON_EVENT: 4 },
      WantAgentFlags: { ONE_TIME_FLAG: 0, NO_BUILD_FLAG: 1, CANCEL_PRESENT_FLAG: 2, UPDATE_PRESENT_FLAG: 3, CONSTANT_FLAG: 4 },
      getWantAgent: function (info) { return asyncResult(arguments, { _info: info }); },
      trigger: function () {},
      cancel: function () { return asyncResult(arguments, undefined); }
    });
  };

  OHOS_MODULES['multimodalInput.keyCode'] = function () {
    return wrapWithFallback('@ohos.multimodalInput.keyCode', {
      KeyCode: {
        KEYCODE_UNKNOWN: -1, KEYCODE_HOME: 1, KEYCODE_BACK: 2, KEYCODE_VOLUME_UP: 16, KEYCODE_VOLUME_DOWN: 17,
        KEYCODE_POWER: 18, KEYCODE_DPAD_UP: 2012, KEYCODE_DPAD_DOWN: 2013, KEYCODE_DPAD_LEFT: 2014,
        KEYCODE_DPAD_RIGHT: 2015, KEYCODE_DPAD_CENTER: 2016, KEYCODE_ENTER: 2054, KEYCODE_DEL: 2055,
        KEYCODE_ESCAPE: 2070, KEYCODE_SPACE: 2050, KEYCODE_0: 2000, KEYCODE_1: 2001, KEYCODE_2: 2002,
        KEYCODE_3: 2003, KEYCODE_4: 2004, KEYCODE_5: 2005, KEYCODE_6: 2006, KEYCODE_7: 2007, KEYCODE_8: 2008, KEYCODE_9: 2009
      }
    });
  };

  // 5.53 @ohos.arkts.collections
  // Priority 1: Genuine C++ engine-native Sendable containers via ArkPrivate.Load
  //             (provides native C++ Symbol.iterator, for..of, indexed access, IsJSSharedObject)
  // Priority 2: Fallback to es2abc-compiled hapsim_sendable.ts classes
  function loadArkPrivate(key) {
    try {
      var ap = G.ArkPrivate;
      if (ap && typeof ap.Load === 'function' && ap[key] !== undefined) {
        var ctor = ap.Load(ap[key]);
        if (ctor) return ctor;
      }
    } catch (_) {}
    return undefined;
  }

  OHOS_MODULES['arkts.collections'] = function () {
    var S = G.__hapsimSendable || {};
    var SArr = (typeof G.SendableArray === 'function' ? G.SendableArray : null) || loadArkPrivate('SendableArray') || S.Array || Array;
    // Always prefer engine-native C++ SendableMap / SendableSet so native `for..of`
    // (Symbol.iterator, e.g. PDD BaseStorage.ts:104) AND IsJSSharedObject() both work!
    var SMap = (typeof G.SendableMap === 'function' ? G.SendableMap : null) || loadArkPrivate('SendableMap') || S.Map || Map;
    var SSet = (typeof G.SendableSet === 'function' ? G.SendableSet : null) || loadArkPrivate('SendableSet') || S.Set || Set;
    var SBit = (typeof G.SendableBitVector === 'function' ? G.SendableBitVector : null) || loadArkPrivate('BitVector') || S.BitVector || Array;
    var SAB = (typeof G.SendableArrayBuffer === 'function' ? G.SendableArrayBuffer : null) || loadArkPrivate('SendableArrayBuffer') || S.ArrayBuffer || ArrayBuffer;
    var STA = S.TypedArray || Uint8Array;
    return wrapWithFallback('@ohos.arkts.collections', {
      Array: SArr,
      ConcatArray: SArr,
      Map: SMap,
      Set: SSet,
      BitVector: SBit,
      ArrayBuffer: SAB,
      Int8Array: G.SendableInt8Array || loadArkPrivate('SendableInt8Array') || STA,
      Uint8Array: G.SendableUint8Array || loadArkPrivate('SendableUint8Array') || STA,
      Uint8ClampedArray: G.SendableUint8ClampedArray || loadArkPrivate('SendableUint8ClampedArray') || STA,
      Int16Array: G.SendableInt16Array || loadArkPrivate('SendableInt16Array') || STA,
      Uint16Array: G.SendableUint16Array || loadArkPrivate('SendableUint16Array') || STA,
      Int32Array: G.SendableInt32Array || loadArkPrivate('SendableInt32Array') || STA,
      Uint32Array: G.SendableUint32Array || loadArkPrivate('SendableUint32Array') || STA,
      Float32Array: G.SendableFloat32Array || loadArkPrivate('SendableFloat32Array') || STA,
      Float64Array: G.SendableFloat64Array || loadArkPrivate('SendableFloat64Array') || STA,
      BigInt64Array: G.SendableBigInt64Array || loadArkPrivate('SendableBigInt64Array') || STA,
      BigUint64Array: G.SendableBigUint64Array || loadArkPrivate('SendableBigUint64Array') || STA
    });
  };

  // 5.54 @ohos.arkts.utils (Real Sendable AsyncLock / ConditionVariable / SendableLruCache / ASON)
  OHOS_MODULES['arkts.utils'] = function () {
    var S = G.__hapsimSendable || {};
    var SLock = S.AsyncLock || function AsyncLock(n) { this.name = n || ''; this.lockAsync = function (cb) { return Promise.resolve().then(cb); }; };
    var SLockInfo = S.AsyncLockInfo || function AsyncLockInfo() {};
    var SLockState = S.AsyncLockState || function AsyncLockState() { this.held = []; this.pending = []; };
    var SLockOpts = S.AsyncLockOptions || function AsyncLockOptions() { this.isAvailable = false; this.timeout = 0; };
    var SCond = S.ConditionVariable || function ConditionVariable() { this.wait = function () { return Promise.resolve(); }; this.notifyOne = function () {}; this.notifyAll = function () {}; };
    var SLru = S.SendableLruCache || function SendableLruCache() { this._m = new Map(); this.get = function (k) { return this._m.get(k); }; this.put = function (k, v) { this._m.set(k, v); }; };
    var locksNs = {
      AsyncLock: SLock,
      AsyncLockMode: { SHARED: 1, EXCLUSIVE: 2 },
      AsyncLockOptions: SLockOpts,
      AsyncLockState: SLockState,
      AsyncLockInfo: SLockInfo,
      ConditionVariable: SCond
    };
    function asonToMapTree(v) {
      if (v === null || typeof v !== 'object') return v;
      var colMod = getOhosPolyfill('arkts.collections');
      var CMap = (colMod && colMod.Map) || Map;
      var CArr = (colMod && colMod.Array) || Array;
      if (Array.isArray(v)) {
        var arr = new CArr();
        for (var ai = 0; ai < v.length; ai++) {
          if (typeof arr.push === 'function') arr.push(asonToMapTree(v[ai]));
          else arr[ai] = asonToMapTree(v[ai]);
        }
        return arr;
      }
      var m = new CMap();
      var keys = Object.keys(v);
      for (var ki = 0; ki < keys.length; ki++) {
        m.set(keys[ki], asonToMapTree(v[keys[ki]]));
      }
      return m;
    }
    function asonUnwrapValue(v, seen) {
      if (v === null || typeof v !== 'object') return v;
      if (S.unwrapHandle) {
        try {
          var u = S.unwrapHandle(v);
          if (u !== v) v = u;
        } catch (_) {}
      }
      if (v === null || typeof v !== 'object') return v;
      if (!seen) seen = new Set();
      if (seen.has(v)) return undefined;
      seen.add(v);
      if (v instanceof Map || (typeof v.forEach === 'function' && typeof v.get === 'function' && typeof v.set === 'function' && typeof v.has === 'function' && !Array.isArray(v))) {
        var obj = {};
        v.forEach(function (mv, mk) { obj[String(mk)] = asonUnwrapValue(mv, seen); });
        return obj;
      }
      if (Array.isArray(v)) {
        var outArr = [];
        for (var i = 0; i < v.length; i++) outArr.push(asonUnwrapValue(v[i], seen));
        return outArr;
      }
      if (typeof v.length === 'number' && typeof v.forEach === 'function' && typeof v.push === 'function') {
        var outCol = [];
        for (var j = 0; j < v.length; j++) outCol.push(asonUnwrapValue(v[j], seen));
        return outCol;
      }
      var plain = {};
      var ks = Object.keys(v);
      for (var k = 0; k < ks.length; k++) plain[ks[k]] = asonUnwrapValue(v[ks[k]], seen);
      return plain;
    }
    var asonNs = {
      BigIntMode: { DEFAULT: 0, PARSE_AS_BIGINT: 1, ALWAYS_PARSE_AS_BIGINT: 2 },
      ParseReturnType: { OBJECT: 0, MAP: 1 },
      parse: function (text, reviver, options) {
        if (text === undefined || text === null) return null;
        var v = parseJsonWithBigInt(String(text), reviver, options);
        if (options && typeof options === 'object' && Number(options.parseReturnType) === 1) {
          return asonToMapTree(v);
        }
        return v;
      },
      parseWithoutSendable: function (text, reviver, options) {
        if (text === undefined || text === null) return null;
        return parseJsonWithBigInt(String(text), reviver, options);
      },
      stringify: function (val, replacer, space) {
        try {
          var unwrapped = asonUnwrapValue(val, null);
          return stringifyJsonWithBigInt(unwrapped, replacer, space);
        } catch (_) {
          return '{}';
        }
      }
    };
    return wrapWithFallback('@ohos.arkts.utils', {
      locks: locksNs,
      ASON: asonNs,
      SendableLruCache: SLru,
      isSendable: function (v) {
        if (typeof G.isSendable === 'function') {
          try { if (G.isSendable(v)) return true; } catch (_) {}
        }
        return S.isSendable ? S.isSendable(v) : false;
      }
    });
  };

  // 5.55a @ohos.data.preferences (Real KV store with hapsim_storage disk persistence; shared with sendablePreferences!)
  var sharedPrefBuckets = (G.__hs && G.__hs.prefStores) ? G.__hs.prefStores : Object.create(null);
  var sharedPrefLoaded = Object.create(null);
  function prefSafeFile(name) {
    return String(name || 'default').replace(/[^a-zA-Z0-9._-]/g, '_') + '.json';
  }
  function saveSharedPrefBucket(name) {
    var st = getHapsimStorage();
    if (!st || typeof st.writeFileSync !== 'function') return;
    try {
      var b = sharedPrefBuckets[String(name || 'default')] || {};
      var txt = JSON.stringify(b, function (_k, v) {
        if (typeof v === 'bigint') return { __hapsim_bigint__: v.toString() };
        if (v && typeof v === 'object' && typeof v._hid === 'number' &&
            G.__hs && G.__hs.store && Object.prototype.hasOwnProperty.call(G.__hs.store, v._hid)) {
          var inner = G.__hs.store[v._hid];
          if (Array.isArray(inner)) return { __hapsim_sendable__: 'Array', v: inner };
          if (inner instanceof Map) return { __hapsim_sendable__: 'Map', v: Array.from(inner.entries()) };
          if (inner instanceof Set) return { __hapsim_sendable__: 'Set', v: Array.from(inner.values()) };
          return { __hapsim_sendable__: 'Object', v: inner };
        }
        return v;
      });
      st.writeFileSync(prefSafeFile(name), txt);
    } catch (_) {}
  }
  function reviveSendablePrefValue(rv) {
    if (!rv || typeof rv !== 'object') return rv;
    if (typeof rv.__hapsim_bigint__ === 'string') {
      try { return BigInt(rv.__hapsim_bigint__); } catch (_) { return Number(rv.__hapsim_bigint__); }
    }
    var S = G.__hapsimSendable || {};
    if (typeof rv.__hapsim_sendable__ === 'string') {
      var kind = rv.__hapsim_sendable__;
      if (kind === 'Array') {
        var SArr = (typeof G.SendableArray === 'function' ? G.SendableArray : null) || S.Array;
        if (SArr && typeof SArr.from === 'function') { try { return SArr.from(rv.v || []); } catch (_) {} }
        if (S.Array) { try { return S.Array.from(rv.v || []); } catch (_) {} }
        return rv.v || [];
      }
      if (kind === 'Map') {
        var SMap = (typeof G.SendableMap === 'function' ? G.SendableMap : null) || S.Map;
        if (SMap) { try { return new SMap(rv.v || []); } catch (_) {} }
        return rv.v || [];
      }
      if (kind === 'Set') {
        var SSet = (typeof G.SendableSet === 'function' ? G.SendableSet : null) || S.Set;
        if (SSet) { try { return new SSet(rv.v || []); } catch (_) {} }
        return rv.v || [];
      }
      if (S.SendableObject) { try { return new S.SendableObject(rv.v); } catch (_) {} }
      return rv.v;
    }
    // Recover legacy persisted Sendable handles (`{"_hid": N}`) as genuine SendableObject
    var ks = Object.keys(rv);
    if (ks.length === 1 && ks[0] === '_hid' && typeof rv._hid === 'number' && S.SendableObject) {
      try { return new S.SendableObject({}); } catch (_) {}
    }
    return rv;
  }
  function getSharedPrefBucket(name) {
    var k = String(name || 'default');
    if (!sharedPrefBuckets[k]) sharedPrefBuckets[k] = Object.create(null);
    if (!sharedPrefLoaded[k]) {
      sharedPrefLoaded[k] = true;
      var st = getHapsimStorage();
      if (st && typeof st.readFileSync === 'function') {
        try {
          var raw = st.readFileSync(prefSafeFile(k));
          if (typeof raw === 'string' && raw.length > 0) {
            var parsed = JSON.parse(raw, function (_rk, rv) { return reviveSendablePrefValue(rv); });
            if (parsed && typeof parsed === 'object') {
              var pks = Object.keys(parsed);
              for (var i = 0; i < pks.length; i++) sharedPrefBuckets[k][pks[i]] = parsed[pks[i]];
            }
          }
        } catch (_) {}
      }
      // Route WeChat WebViewService to its official ArkWeb (@ohos.web.webview + Web) path
      // when our native macOS WKWebView bridge (`hapsim_webview`) is active!
      if (k === 'xweb_debug' &&
          !Object.prototype.hasOwnProperty.call(sharedPrefBuckets[k], 'xweb_debug_disable_xweb') &&
          getHapsimWebView()) {
        sharedPrefBuckets[k]['xweb_debug_disable_xweb'] = true;
        logInfo('xweb_debug: auto-enabled xweb_debug_disable_xweb=true (using native WKWebView bridge)');
      }
    }
    return sharedPrefBuckets[k];
  }
  if (G.__hs) {
    G.__hs.getPrefBucket = getSharedPrefBucket;
    G.__hs.savePrefBucket = saveSharedPrefBucket;
  }

  OHOS_MODULES['data.preferences'] = function () {
    var buckets = sharedPrefBuckets;
    var loadedFromDisk = sharedPrefLoaded;
    var safeFile = prefSafeFile;
    var persistBucket = saveSharedPrefBucket;
    var getBucket = getSharedPrefBucket;
    function makePref(name) {
      var listeners = [];
      var pref = {
        _name: name,
        getSync: function (key, defValue) {
          var b = getBucket(name);
          return Object.prototype.hasOwnProperty.call(b, key) ? b[key] : defValue;
        },
        get: function (key, defValue) {
          return asyncResult(arguments, pref.getSync(key, defValue));
        },
        getAllSync: function () {
          return Object.assign({}, getBucket(name));
        },
        getAll: function () {
          return asyncResult(arguments, function () { return pref.getAllSync(); });
        },
        hasSync: function (key) {
          return Object.prototype.hasOwnProperty.call(getBucket(name), key);
        },
        has: function (key) {
          return asyncResult(arguments, pref.hasSync(key));
        },
        putSync: function (key, value) {
          getBucket(name)[String(key)] = value;
          persistBucket(name);
          for (var i = 0; i < listeners.length; i++) {
            try { listeners[i](String(key)); } catch (_) {}
          }
        },
        put: function (key, value) {
          pref.putSync(key, value);
          return asyncResult(arguments, undefined);
        },
        deleteSync: function (key) {
          delete getBucket(name)[String(key)];
          persistBucket(name);
        },
        delete: function (key) {
          pref.deleteSync(key);
          return asyncResult(arguments, undefined);
        },
        clearSync: function () {
          buckets[String(name || 'default')] = Object.create(null);
          loadedFromDisk[String(name || 'default')] = true;
          persistBucket(name);
        },
        clear: function () {
          pref.clearSync();
          return asyncResult(arguments, undefined);
        },
        flushSync: function () { persistBucket(name); },
        flush: function () { persistBucket(name); return asyncResult(arguments, undefined); },
        on: function (type, cb) {
          var fn = typeof cb === 'function' ? cb : arguments[arguments.length - 1];
          if (typeof fn === 'function' && listeners.indexOf(fn) < 0) listeners.push(fn);
        },
        off: function (type, cb) {
          if (typeof cb === 'function') {
            listeners = listeners.filter(function (f) { return f !== cb; });
          } else {
            listeners = [];
          }
        }
      };
      return pref;
    }
    var prefInstances = Object.create(null);
    function getPref(ctx, opts) {
      var name = (opts && typeof opts === 'object' ? opts.name : opts) || 'default';
      if (!prefInstances[name]) prefInstances[name] = makePref(name);
      return prefInstances[name];
    }
    return wrapWithFallback('@ohos.data.preferences', {
      MAX_KEY_LENGTH: 1024,
      MAX_VALUE_LENGTH: 16 * 1024 * 1024,
      StorageType: { XML: 0, GSKV: 1 },
      isStorageTypeSupported: function () { return true; },
      getPreferencesSync: getPref,
      getPreferences: function (ctx, opts) { return asyncResult(arguments, function () { return getPref(ctx, opts); }); },
      deletePreferences: function (ctx, opts) {
        var name = (opts && typeof opts === 'object' ? opts.name : opts) || 'default';
        delete buckets[name];
        delete loadedFromDisk[name];
        delete prefInstances[name];
        var st = getHapsimStorage();
        if (st && typeof st.deleteFileSync === 'function') {
          try { st.deleteFileSync(safeFile(name)); } catch (_) {}
        }
        return asyncResult(arguments, undefined);
      },
      removePreferencesFromCacheSync: function (ctx, opts) {
        var name = (opts && typeof opts === 'object' ? opts.name : opts) || 'default';
        delete prefInstances[name];
      },
      removePreferencesFromCache: function (ctx, opts) {
        var name = (opts && typeof opts === 'object' ? opts.name : opts) || 'default';
        delete prefInstances[name];
        return asyncResult(arguments, undefined);
      }
    });
  };

  // 5.55b @ohos.data.relationalStore (Real in-memory RDB + RdbPredicates + ResultSet + SQL + optional persistence)
  OHOS_MODULES['data.relationalStore'] = function () {
    var stores = Object.create(null);

    function rdbFileName(name) {
      return 'rdb_' + String(name || 'default.db').replace(/[^a-zA-Z0-9._-]/g, '_') + '.json';
    }
    function loadStoreData(name) {
      var st = getHapsimStorage();
      if (st && typeof st.readFileSync === 'function') {
        try {
          var raw = st.readFileSync(rdbFileName(name));
          if (typeof raw === 'string' && raw) {
            var parsed = JSON.parse(raw);
            if (parsed && typeof parsed === 'object' && parsed.tables) return parsed;
          }
        } catch (_) {}
      }
      return { version: 0, tables: Object.create(null) };
    }
    function saveStoreData(name, state) {
      var st = getHapsimStorage();
      if (st && typeof st.writeFileSync === 'function') {
        try { st.writeFileSync(rdbFileName(name), JSON.stringify(state)); } catch (_) {}
      }
    }

    function ensureTable(state, tableName) {
      var tn = String(tableName || '').trim().replace(/^["'`\[]|["'`\]]$/g, '');
      if (!state.tables[tn]) {
        state.tables[tn] = { columns: [], rows: [], nextRowId: 1 };
      }
      return state.tables[tn];
    }

    function likeMatch(val, pattern) {
      var s = String(val === undefined || val === null ? '' : val);
      var reStr = '^' + String(pattern || '').replace(/[.+^${}()|[\]\\]/g, '\\$&').replace(/%/g, '.*').replace(/_/g, '.') + '$';
      try { return new RegExp(reStr, 'i').test(s); } catch (_) { return false; }
    }

    function RdbPredicates(tableName) {
      this._table = String(tableName || '');
      this._ops = []; // { kind: 'cond'|'and'|'or'|'lp'|'rp', field, op, val, val2 }
      this._orders = [];
      this._limit = -1;
      this._offset = 0;
      this._distinct = false;
    }
    RdbPredicates.prototype._pushCond = function (field, op, val, val2) {
      if (this._ops.length > 0) {
        var last = this._ops[this._ops.length - 1];
        if (last.kind === 'cond' || last.kind === 'rp') this._ops.push({ kind: 'and' });
      }
      this._ops.push({ kind: 'cond', field: String(field), op: op, val: val, val2: val2 });
      return this;
    };
    RdbPredicates.prototype.equalTo = function (f, v) { return this._pushCond(f, '=', v); };
    RdbPredicates.prototype.notEqualTo = function (f, v) { return this._pushCond(f, '!=', v); };
    RdbPredicates.prototype.isNull = function (f) { return this._pushCond(f, 'isNull'); };
    RdbPredicates.prototype.isNotNull = function (f) { return this._pushCond(f, 'isNotNull'); };
    RdbPredicates.prototype.in = function (f, vals) { return this._pushCond(f, 'in', Array.isArray(vals) ? vals : []); };
    RdbPredicates.prototype.notIn = function (f, vals) { return this._pushCond(f, 'notIn', Array.isArray(vals) ? vals : []); };
    RdbPredicates.prototype.like = function (f, p) { return this._pushCond(f, 'like', p); };
    RdbPredicates.prototype.glob = function (f, p) { return this._pushCond(f, 'like', String(p || '').replace(/\*/g, '%').replace(/\?/g, '_')); };
    RdbPredicates.prototype.contains = function (f, v) { return this._pushCond(f, 'like', '%' + String(v || '') + '%'); };
    RdbPredicates.prototype.beginsWith = function (f, v) { return this._pushCond(f, 'like', String(v || '') + '%'); };
    RdbPredicates.prototype.endsWith = function (f, v) { return this._pushCond(f, 'like', '%' + String(v || '')); };
    RdbPredicates.prototype.between = function (f, low, high) { return this._pushCond(f, 'between', low, high); };
    RdbPredicates.prototype.notBetween = function (f, low, high) { return this._pushCond(f, 'notBetween', low, high); };
    RdbPredicates.prototype.greaterThan = function (f, v) { return this._pushCond(f, '>', v); };
    RdbPredicates.prototype.greaterThanOrEqualTo = function (f, v) { return this._pushCond(f, '>=', v); };
    RdbPredicates.prototype.lessThan = function (f, v) { return this._pushCond(f, '<', v); };
    RdbPredicates.prototype.lessThanOrEqualTo = function (f, v) { return this._pushCond(f, '<=', v); };
    RdbPredicates.prototype.and = function () { this._ops.push({ kind: 'and' }); return this; };
    RdbPredicates.prototype.or = function () { this._ops.push({ kind: 'or' }); return this; };
    RdbPredicates.prototype.beginWrap = function () { this._ops.push({ kind: 'lp' }); return this; };
    RdbPredicates.prototype.endWrap = function () { this._ops.push({ kind: 'rp' }); return this; };
    RdbPredicates.prototype.orderByAsc = function (f) { this._orders.push({ field: String(f), dir: 1 }); return this; };
    RdbPredicates.prototype.orderByDesc = function (f) { this._orders.push({ field: String(f), dir: -1 }); return this; };
    RdbPredicates.prototype.distinct = function () { this._distinct = true; return this; };
    RdbPredicates.prototype.limitAs = function (n) { this._limit = Number(n); return this; };
    RdbPredicates.prototype.offsetAs = function (n) { this._offset = Number(n); return this; };
    RdbPredicates.prototype.groupBy = function () { return this; };
    RdbPredicates.prototype.indexedBy = function () { return this; };
    RdbPredicates.prototype.clear = function () { this._ops = []; this._orders = []; this._limit = -1; this._offset = 0; this._distinct = false; return this; };

    function evalCond(row, c) {
      var rv = row[c.field];
      if (c.op === 'isNull') return rv === undefined || rv === null;
      if (c.op === 'isNotNull') return rv !== undefined && rv !== null;
      if (c.op === '=') return rv == c.val; // eslint-disable-line eqeqeq
      if (c.op === '!=') return rv != c.val; // eslint-disable-line eqeqeq
      if (c.op === '>') return rv > c.val;
      if (c.op === '>=') return rv >= c.val;
      if (c.op === '<') return rv < c.val;
      if (c.op === '<=') return rv <= c.val;
      if (c.op === 'in') return c.val.indexOf(rv) >= 0;
      if (c.op === 'notIn') return c.val.indexOf(rv) < 0;
      if (c.op === 'like') return likeMatch(rv, c.val);
      if (c.op === 'between') return rv >= c.val && rv <= c.val2;
      if (c.op === 'notBetween') return !(rv >= c.val && rv <= c.val2);
      return true;
    }

    function matchPredicates(row, pred) {
      if (!pred || !pred._ops || pred._ops.length === 0) return true;
      var acc = true;
      var pendingOp = 'and';
      for (var i = 0; i < pred._ops.length; i++) {
        var item = pred._ops[i];
        if (item.kind === 'and' || item.kind === 'or') {
          pendingOp = item.kind;
        } else if (item.kind === 'cond') {
          var v = evalCond(row, item);
          if (i === 0) acc = v;
          else if (pendingOp === 'or') acc = acc || v;
          else acc = acc && v;
        }
      }
      return acc;
    }

    function makeResultSet(cols, rows) {
      var colNames = cols.slice();
      var dataRows = rows.slice();
      var idx = -1;
      var closed = false;
      function curRow() {
        return (idx >= 0 && idx < dataRows.length) ? dataRows[idx] : null;
      }
      function valAt(colIdx) {
        var r = curRow();
        if (!r || colIdx < 0 || colIdx >= colNames.length) return null;
        var v = r[colNames[colIdx]];
        return v === undefined ? null : v;
      }
      var rs = {
        get columnNames() { return colNames.slice(); },
        get columnCount() { return colNames.length; },
        get rowCount() { return dataRows.length; },
        get rowIndex() { return idx; },
        get isAtFirstRow() { return dataRows.length > 0 && idx === 0; },
        get isAtLastRow() { return dataRows.length > 0 && idx === dataRows.length - 1; },
        get isEnded() { return dataRows.length === 0 || idx >= dataRows.length; },
        get isStarted() { return idx >= 0; },
        get isClosed() { return closed; },
        goTo: function (offset) { return rs.goToRow(idx + Number(offset)); },
        goToRow: function (pos) {
          var p = Number(pos);
          if (p < 0) { idx = -1; return false; }
          if (p >= dataRows.length) { idx = dataRows.length; return false; }
          idx = p;
          return true;
        },
        goToFirstRow: function () { return rs.goToRow(0); },
        goToLastRow: function () { return rs.goToRow(dataRows.length - 1); },
        goToNextRow: function () { return rs.goToRow(idx + 1); },
        goToPreviousRow: function () { return rs.goToRow(idx - 1); },
        getColumnIndex: function (name) { return colNames.indexOf(String(name)); },
        getColumnName: function (colIdx) { return colNames[colIdx] || ''; },
        getString: function (colIdx) { var v = valAt(colIdx); return v === null ? '' : String(v); },
        getLong: function (colIdx) { var v = valAt(colIdx); return v === null ? 0 : (parseInt(v, 10) || 0); },
        getDouble: function (colIdx) { var v = valAt(colIdx); return v === null ? 0.0 : (Number(v) || 0.0); },
        getBlob: function (colIdx) {
          var v = valAt(colIdx);
          if (v instanceof Uint8Array) return v;
          if (Array.isArray(v)) return new Uint8Array(v);
          if (typeof v === 'string') return utf8Encode(v);
          return new Uint8Array(0);
        },
        getValue: function (colIdx) { return valAt(colIdx); },
        getRow: function () {
          var r = curRow();
          if (!r) return {};
          var out = {};
          for (var i = 0; i < colNames.length; i++) out[colNames[i]] = r[colNames[i]] === undefined ? null : r[colNames[i]];
          return out;
        },
        isColumnNull: function (colIdx) { return valAt(colIdx) === null; },
        close: function () { closed = true; dataRows = []; }
      };
      return rs;
    }

    function bindSql(sql, bindArgs) {
      var s = String(sql || '').trim();
      var args = Array.isArray(bindArgs) ? bindArgs : [];
      var ai = 0;
      return { sql: s, args: args, nextArg: function () { return ai < args.length ? args[ai++] : null; } };
    }

    function makeStore(name) {
      var state = loadStoreData(name);
      var txBackup = null;

      function doInsert(table, values) {
        var t = ensureTable(state, table);
        var row = Object.assign({}, values || {});
        var ks = Object.keys(row);
        for (var i = 0; i < ks.length; i++) {
          if (t.columns.indexOf(ks[i]) < 0) t.columns.push(ks[i]);
          if (row[ks[i]] instanceof Uint8Array) row[ks[i]] = Array.prototype.slice.call(row[ks[i]]);
        }
        var rid = t.nextRowId++;
        if (row._rowid_ === undefined) row._rowid_ = rid;
        t.rows.push(row);
        if (!txBackup) saveStoreData(name, state);
        return rid;
      }

      function doQuery(pred, columns) {
        var t = ensureTable(state, pred ? pred._table : '');
        var rows = t.rows.filter(function (r) { return matchPredicates(r, pred); });
        if (pred && pred._orders.length > 0) {
          rows.sort(function (a, b) {
            for (var i = 0; i < pred._orders.length; i++) {
              var o = pred._orders[i];
              var av = a[o.field], bv = b[o.field];
              if (av < bv) return -1 * o.dir;
              if (av > bv) return 1 * o.dir;
            }
            return 0;
          });
        }
        if (pred && pred._offset > 0) rows = rows.slice(pred._offset);
        if (pred && pred._limit >= 0) rows = rows.slice(0, pred._limit);
        var cols = (Array.isArray(columns) && columns.length > 0) ? columns.slice() : t.columns.slice();
        if (cols.length === 0 && rows.length > 0) {
          cols = Object.keys(rows[0]).filter(function (k) { return k !== '_rowid_'; });
        }
        return makeResultSet(cols, rows);
      }

      function doUpdate(values, pred) {
        var t = ensureTable(state, pred ? pred._table : '');
        var count = 0;
        var patch = values || {};
        var ks = Object.keys(patch);
        for (var i = 0; i < ks.length; i++) {
          if (t.columns.indexOf(ks[i]) < 0) t.columns.push(ks[i]);
        }
        for (var r = 0; r < t.rows.length; r++) {
          if (matchPredicates(t.rows[r], pred)) {
            for (var k = 0; k < ks.length; k++) t.rows[r][ks[k]] = patch[ks[k]];
            count++;
          }
        }
        if (!txBackup && count > 0) saveStoreData(name, state);
        return count;
      }

      function doDelete(pred) {
        var t = ensureTable(state, pred ? pred._table : '');
        var before = t.rows.length;
        t.rows = t.rows.filter(function (r) { return !matchPredicates(r, pred); });
        var removed = before - t.rows.length;
        if (!txBackup && removed > 0) saveStoreData(name, state);
        return removed;
      }

      function parseWhereClause(whereStr, ctx) {
        var pred = new RdbPredicates('');
        if (!whereStr) return pred;
        var parts = whereStr.split(/\s+AND\s+/i);
        for (var i = 0; i < parts.length; i++) {
          var m = parts[i].trim().match(/^["'`]?([a-zA-Z0-9_]+)["'`]?\s*(=|!=|<>|>=|<=|>|<|LIKE)\s*(.+)$/i);
          if (!m) continue;
          var col = m[1];
          var op = m[2].toUpperCase();
          var rawVal = m[3].trim();
          var val;
          if (rawVal === '?') val = ctx.nextArg();
          else if (/^['"].*['"]$/.test(rawVal)) val = rawVal.slice(1, -1);
          else if (!isNaN(Number(rawVal))) val = Number(rawVal);
          else val = rawVal;
          if (op === '=') pred.equalTo(col, val);
          else if (op === '!=' || op === '<>') pred.notEqualTo(col, val);
          else if (op === '>') pred.greaterThan(col, val);
          else if (op === '>=') pred.greaterThanOrEqualTo(col, val);
          else if (op === '<') pred.lessThan(col, val);
          else if (op === '<=') pred.lessThanOrEqualTo(col, val);
          else if (op === 'LIKE') pred.like(col, val);
        }
        return pred;
      }

      function doExecuteSql(sql, bindArgs) {
        var ctx = bindSql(sql, bindArgs);
        var s = ctx.sql.replace(/;+\s*$/, '');
        var m;
        // CREATE TABLE [IF NOT EXISTS] name (col1 TYPE, ...)
        m = s.match(/^CREATE\s+TABLE\s+(?:IF\s+NOT\s+EXISTS\s+)?["'`\[]?([a-zA-Z0-9_]+)["'`\]]?\s*\(([\s\S]*)\)$/i);
        if (m) {
          var t = ensureTable(state, m[1]);
          var defs = m[2].split(',');
          for (var i = 0; i < defs.length; i++) {
            var colMatch = defs[i].trim().match(/^["'`\[]?([a-zA-Z0-9_]+)["'`\]]?/);
            if (colMatch && !/^(PRIMARY|FOREIGN|UNIQUE|CHECK|CONSTRAINT)$/i.test(colMatch[1])) {
              if (t.columns.indexOf(colMatch[1]) < 0) t.columns.push(colMatch[1]);
            }
          }
          if (!txBackup) saveStoreData(name, state);
          return undefined;
        }
        // DROP TABLE
        m = s.match(/^DROP\s+TABLE\s+(?:IF\s+EXISTS\s+)?["'`\[]?([a-zA-Z0-9_]+)["'`\]]?/i);
        if (m) {
          delete state.tables[m[1]];
          if (!txBackup) saveStoreData(name, state);
          return undefined;
        }
        // INSERT [OR REPLACE|IGNORE] INTO table (c1, c2) VALUES (?, ?)
        m = s.match(/^INSERT\s+(?:OR\s+(?:REPLACE|IGNORE)\s+)?INTO\s+["'`\[]?([a-zA-Z0-9_]+)["'`\]]?\s*(?:\(([^)]+)\))?\s*VALUES\s*\(([\s\S]*)\)$/i);
        if (m) {
          var tn = m[1];
          var tbl = ensureTable(state, tn);
          var cols = m[2] ? m[2].split(',').map(function (c) { return c.trim().replace(/^["'`\[]|["'`\]]$/g, ''); }) : tbl.columns.slice();
          var vTokens = m[3].split(',').map(function (v) { return v.trim(); });
          var row = {};
          for (var j = 0; j < vTokens.length && j < cols.length; j++) {
            var tok = vTokens[j];
            if (tok === '?') row[cols[j]] = ctx.nextArg();
            else if (/^null$/i.test(tok)) row[cols[j]] = null;
            else if (/^['"].*['"]$/.test(tok)) row[cols[j]] = tok.slice(1, -1);
            else if (!isNaN(Number(tok))) row[cols[j]] = Number(tok);
            else row[cols[j]] = tok;
          }
          return doInsert(tn, row);
        }
        // DELETE FROM table [WHERE ...]
        m = s.match(/^DELETE\s+FROM\s+["'`\[]?([a-zA-Z0-9_]+)["'`\]]?(?:\s+WHERE\s+([\s\S]+))?$/i);
        if (m) {
          var pDel = parseWhereClause(m[2], ctx);
          pDel._table = m[1];
          return doDelete(pDel);
        }
        // UPDATE table SET a=?, b=? [WHERE ...]
        m = s.match(/^UPDATE\s+["'`\[]?([a-zA-Z0-9_]+)["'`\]]?\s+SET\s+([\s\S]+?)(?:\s+WHERE\s+([\s\S]+))?$/i);
        if (m) {
          var assigns = m[2].split(',');
          var patch = {};
          for (var k = 0; k < assigns.length; k++) {
            var am = assigns[k].trim().match(/^["'`]?([a-zA-Z0-9_]+)["'`]?\s*=\s*(.+)$/);
            if (!am) continue;
            var rv = am[2].trim();
            patch[am[1]] = rv === '?' ? ctx.nextArg() : (/^['"].*['"]$/.test(rv) ? rv.slice(1, -1) : (!isNaN(Number(rv)) ? Number(rv) : rv));
          }
          var pUpd = parseWhereClause(m[3], ctx);
          pUpd._table = m[1];
          return doUpdate(patch, pUpd);
        }
        return undefined;
      }

      function doQuerySql(sql, bindArgs) {
        var ctx = bindSql(sql, bindArgs);
        var s = ctx.sql.replace(/;+\s*$/, '');
        var m = s.match(/^SELECT\s+([\s\S]+?)\s+FROM\s+["'`\[]?([a-zA-Z0-9_]+)["'`\]]?(?:\s+WHERE\s+([\s\S]+?))?(?:\s+ORDER\s+BY\s+([a-zA-Z0-9_]+)(?:\s+(ASC|DESC))?)?(?:\s+LIMIT\s+(\d+))?$/i);
        if (!m) return makeResultSet([], []);
        var sel = m[1].trim();
        var tn = m[2];
        var pred = parseWhereClause(m[3], ctx);
        pred._table = tn;
        if (m[4]) {
          if (m[5] && m[5].toUpperCase() === 'DESC') pred.orderByDesc(m[4]);
          else pred.orderByAsc(m[4]);
        }
        if (m[6]) pred.limitAs(parseInt(m[6], 10));
        if (/^COUNT\s*\(/i.test(sel)) {
          var fullRs = doQuery(pred, null);
          return makeResultSet([sel], [(function () { var o = {}; o[sel] = fullRs.rowCount; return o; })()]);
        }
        var cols = sel === '*' ? null : sel.split(',').map(function (c) { return c.trim().replace(/^["'`\[]|["'`\]]$/g, ''); });
        return doQuery(pred, cols);
      }

      return {
        get version() { return state.version; },
        set version(v) { state.version = Number(v) || 0; if (!txBackup) saveStoreData(name, state); },
        insertSync: function (table, values) { return doInsert(table, values); },
        insert: function (table, values) { return asyncResult(arguments, function () { return doInsert(table, values); }); },
        batchInsertSync: function (table, arr) {
          var list = Array.isArray(arr) ? arr : [];
          for (var i = 0; i < list.length; i++) doInsert(table, list[i]);
          return list.length;
        },
        batchInsert: function (table, arr) {
          return asyncResult(arguments, function () {
            var list = Array.isArray(arr) ? arr : [];
            for (var i = 0; i < list.length; i++) doInsert(table, list[i]);
            return list.length;
          });
        },
        updateSync: function (values, pred) { return doUpdate(values, pred); },
        update: function (values, pred) { return asyncResult(arguments, function () { return doUpdate(values, pred); }); },
        deleteSync: function (pred) { return doDelete(pred); },
        delete: function (pred) { return asyncResult(arguments, function () { return doDelete(pred); }); },
        querySync: function (pred, cols) { return doQuery(pred, cols); },
        query: function (pred, cols) {
          var realCols = Array.isArray(cols) ? cols : undefined;
          return asyncResult(arguments, function () { return doQuery(pred, realCols); });
        },
        querySqlSync: function (sql, bindArgs) { return doQuerySql(sql, bindArgs); },
        querySql: function (sql, bindArgs) {
          var args = Array.isArray(bindArgs) ? bindArgs : [];
          return asyncResult(arguments, function () { return doQuerySql(sql, args); });
        },
        executeSync: function (sql, bindArgs) { return doExecuteSql(sql, bindArgs); },
        executeSql: function (sql, bindArgs) {
          var args = Array.isArray(bindArgs) ? bindArgs : [];
          return asyncResult(arguments, function () { return doExecuteSql(sql, args); });
        },
        beginTransaction: function () { txBackup = JSON.stringify(state); },
        commit: function () { txBackup = null; saveStoreData(name, state); },
        rollBack: function () {
          if (txBackup) {
            try { state = JSON.parse(txBackup); } catch (_) {}
            txBackup = null;
          }
        },
        backup: function () { return asyncResult(arguments, undefined); },
        restore: function () { return asyncResult(arguments, undefined); },
        close: function () { saveStoreData(name, state); return asyncResult(arguments, undefined); },
        on: function () {},
        off: function () {}
      };
    }

    return wrapWithFallback('@ohos.data.relationalStore', {
      SecurityLevel: { S1: 1, S2: 2, S3: 3, S4: 4 },
      ConflictResolution: { ON_CONFLICT_NONE: 0, ON_CONFLICT_ROLLBACK: 1, ON_CONFLICT_ABORT: 2, ON_CONFLICT_FAIL: 3, ON_CONFLICT_IGNORE: 4, ON_CONFLICT_REPLACE: 5 },
      SyncMode: { SYNC_MODE_PUSH: 0, SYNC_MODE_PULL: 1, SYNC_MODE_TIME_FIRST: 4, SYNC_MODE_NATIVE_FIRST: 5, SYNC_MODE_CLOUD_FIRST: 6 },
      SubscribeType: { SUBSCRIBE_TYPE_REMOTE: 0, SUBSCRIBE_TYPE_CLOUD: 1, SUBSCRIBE_TYPE_CLOUD_DETAILS: 2, SUBSCRIBE_TYPE_LOCAL_DETAILS: 3 },
      AssetStatus: { ASSET_NORMAL: 1, ASSET_INSERT: 2, ASSET_UPDATE: 3, ASSET_DELETE: 4, ASSET_ABNORMAL: 5, ASSET_DOWNLOADING: 6 },
      RdbPredicates: RdbPredicates,
      getRdbStore: function (ctx, config) {
        var name = (config && config.name) || 'default.db';
        if (!stores[name]) stores[name] = makeStore(name);
        return asyncResult(arguments, stores[name]);
      },
      deleteRdbStore: function (ctx, nameOrCfg) {
        var name = (nameOrCfg && typeof nameOrCfg === 'object') ? nameOrCfg.name : String(nameOrCfg || 'default.db');
        delete stores[name];
        var st = getHapsimStorage();
        if (st && typeof st.deleteFileSync === 'function') {
          try { st.deleteFileSync(rdbFileName(name)); } catch (_) {}
        }
        return asyncResult(arguments, undefined);
      }
    });
  };

  // 5.55 @ohos.data.sendablePreferences (Real Sendable Preferences)
  OHOS_MODULES['data.sendablePreferences'] = function () {
    var S = G.__hapsimSendable || {};
    var SPref = S.SendablePreferences || function SendablePreferences() {
      this._m = Object.create(null);
      this.getSync = function (k, d) { return k in this._m ? this._m[k] : d; };
      this.putSync = function (k, v) { this._m[k] = v; };
      this.flushSync = function () {};
      this.flush = function () { return Promise.resolve(); };
    };
    var cache = Object.create(null);
    function getPref(ctx, opts) {
      var name = (opts && typeof opts === 'object' ? opts.name : opts) || 'default';
      if (!cache[name]) cache[name] = new SPref(name);
      return cache[name];
    }
    return wrapWithFallback('@ohos.data.sendablePreferences', {
      MAX_KEY_LENGTH: 1024,
      MAX_VALUE_LENGTH: 16 * 1024 * 1024,
      getPreferencesSync: getPref,
      getPreferences: function (ctx, opts) { return asyncResult(arguments, function () { return getPref(ctx, opts); }); },
      deletePreferences: function (ctx, opts) {
        var name = (opts && typeof opts === 'object' ? opts.name : opts) || 'default';
        delete cache[name];
        return asyncResult(arguments, undefined);
      },
      removePreferencesFromCacheSync: function (ctx, opts) {
        var name = (opts && typeof opts === 'object' ? opts.name : opts) || 'default';
        delete cache[name];
      },
      removePreferencesFromCache: function (ctx, opts) {
        var name = (opts && typeof opts === 'object' ? opts.name : opts) || 'default';
        delete cache[name];
        return asyncResult(arguments, undefined);
      }
    });
  };

  // 5.56 @ohos.app.ability.sendableContextManager (Real Sendable Context Handle)
  OHOS_MODULES['app.ability.sendableContextManager'] = function () {
    var S = G.__hapsimSendable || {};
    var SCtx = S.SendableContextHandle || function SendableContextHandle(c) { this._c = c; };
    function unwrap(sc) {
      if (S.unwrapHandle) return S.unwrapHandle(sc) || {};
      return (sc && sc._c) || sc || {};
    }
    return wrapWithFallback('@ohos.app.ability.sendableContextManager', {
      convertFromContext: function (ctx) { return new SCtx(ctx); },
      convertToContext: unwrap,
      convertToApplicationContext: unwrap,
      convertToAbilityStageContext: unwrap,
      convertToUIAbilityContext: unwrap
    });
  };

  // 5.57 @ohos.app.ability.appManager & @ohos.app.ability.application (API 20/21 AppPreloadType)
  OHOS_MODULES['app.ability.appManager'] = function () {
    return wrapWithFallback('@ohos.app.ability.appManager', {
      AppPreloadType: {
        UNSPECIFIED: 0,
        TYPE_CREATE_PROCESS: 1,
        TYPE_CREATE_ABILITY_STAGE: 2,
        TYPE_CREATE_WINDOW_STAGE: 3
      },
      ApplicationState: {
        STATE_CREATE: 0,
        STATE_FOREGROUND: 2,
        STATE_ACTIVE: 3,
        STATE_BACKGROUND: 4,
        STATE_DESTROY: 5
      },
      ProcessState: {
        STATE_CREATE: 0,
        STATE_FOREGROUND: 1,
        STATE_BACKGROUND: 2,
        STATE_DESTROY: 3
      },
      getAppPreloadType: function () { return 0; },
      isRunningInStabilityTest: function () { return asyncResult(arguments, false); },
      isRamConstrainedDevice: function () { return asyncResult(arguments, false); },
      getAppMemorySize: function () { return asyncResult(arguments, 4096); },
      getProcessMemoryByPid: function () { return asyncResult(arguments, 65536); },
      getRunningProcessInformation: function () {
        return asyncResult(arguments, [{
          pid: 10001, uid: 20020001, processName: CFG.bundle.bundleName,
          bundleNames: [CFG.bundle.bundleName], state: 1
        }]);
      },
      on: function () { return 1; },
      off: function () { return asyncResult(arguments, undefined); }
    });
  };

  OHOS_MODULES['app.ability.application'] = function () {
    return wrapWithFallback('@ohos.app.ability.application', {
      AppPreloadType: {
        UNSPECIFIED: 0,
        TYPE_CREATE_PROCESS: 1,
        TYPE_CREATE_ABILITY_STAGE: 2,
        TYPE_CREATE_WINDOW_STAGE: 3
      },
      getAppPreloadType: function () { return 0; },
      getApplicationContext: function () { return _lastCapturedAbilityContext || getFallbackAbilityContext(); },
      createModuleContext: function (ctx, targetName) { return asyncResult(arguments, makeFallbackModuleContext(ctx, targetName)); },
      createBundleContext: function (ctx, targetName) { return asyncResult(arguments, makeFallbackModuleContext(ctx, targetName)); },
      createPluginModuleContext: function (ctx, targetName) { return asyncResult(arguments, makeFallbackModuleContext(ctx, targetName)); },
      promoteCurrentToCandidateMasterProcess: function () { return Promise.resolve(); },
      demoteCurrentFromCandidateMasterProcess: function () { return Promise.resolve(); }
    });
  };

  // 5.57b HarmonyOS API 12+ AppStartup Framework (@ohos.app.ability.StartupTask / StartupConfig / startupManager)
  // Automatically executes module.json "appStartup" tasks (e.g. Kuaishou AutoStartupSchedulerTask)
  // on first AbilityStage/Context access, before EntryAbility runs!
  var _startupResults = Object.create(null);
  var _startupInited = Object.create(null);
  var _autoStartupTriggered = false;

  function StartupTaskBase() {}
  StartupTaskBase.prototype.init = function () { return Promise.resolve(); };
  StartupTaskBase.prototype.onDependencyCompleted = function () {};

  function StartupConfigBase() {}
  StartupConfigBase.prototype.onConfig = function () { return { timeoutMs: 10000 }; };

  function getHapsimLoader() {
    if (typeof G.__hapsimLoadAbcModule === 'function') {
      return {
        loadAbcModule: G.__hapsimLoadAbcModule,
        getAppStartupConfig: typeof G.__hapsimGetAppStartupConfig === 'function' ? G.__hapsimGetAppStartupConfig : null
      };
    }
    if (baseNativeRequireNapi) {
      try {
        var m = baseNativeRequireNapi('hapsim_loader', false);
        if (m && typeof m.loadAbcModule === 'function') return m;
      } catch (_) {}
    }
    return null;
  }

  function resolveAppStartupTasks() {
    var tasks = [];
    var loader = getHapsimLoader();
    if (loader && typeof loader.getAppStartupConfig === 'function') {
      try {
        var raw = loader.getAppStartupConfig();
        if (typeof raw === 'string' && raw.length > 2) {
          var parsed = JSON.parse(raw);
          var list = parsed && Array.isArray(parsed.startupTasks) ? parsed.startupTasks : [];
          for (var i = 0; i < list.length; i++) {
            var t = list[i];
            if (t && !t.excludeFromAutoStart) tasks.push(t);
          }
        }
      } catch (e) {
        logInfo('appStartup getAppStartupConfig parse warn: ' + String(e));
      }
    }
    if (tasks.length === 0 && CFG && CFG.bundle && Array.isArray(CFG.bundle.appStartup) && CFG.bundle.appStartup.length > 0) {
      tasks = CFG.bundle.appStartup;
    }
    if (tasks.length === 0 && Array.isArray(G.__HAPSIM_APP_STARTUP__)) {
      tasks = G.__HAPSIM_APP_STARTUP__;
    }
    return tasks;
  }

  function loadStartupTaskModule(taskSpec) {
    var b = (taskSpec && taskSpec.bundleName) || (CFG && CFG.bundle && CFG.bundle.bundleName) || 'com.hapsim.app';
    var m = (taskSpec && taskSpec.moduleName) || (CFG && CFG.bundle && CFG.bundle.moduleName) || 'entry';
    var modInfo = b + '/' + m;
    var srcEntry = String((taskSpec && taskSpec.srcEntry) || '').replace(/^\.\//, '').replace(/\.(ets|ts|js|abc)$/i, '');
    var ohmurl = String((taskSpec && taskSpec.ohmurl) || '').trim();
    var loader = getHapsimLoader();
    if (!loader || typeof loader.loadAbcModule !== 'function') return null;

    var cands = [];
    if (ohmurl) cands.push(ohmurl);
    if (srcEntry) {
      var rel = srcEntry.indexOf('ets/') === 0 ? srcEntry : ('ets/' + srcEntry);
      cands.push('@normalized:N&&&' + m + '/src/main/' + rel + '&');
      cands.push('src/main/' + rel);
      cands.push(rel);
    }
    for (var i = 0; i < cands.length; i++) {
      try {
        var mod = loader.loadAbcModule(cands[i], modInfo);
        if (mod !== undefined && mod !== null) {
          logInfo('appStartup: loaded ' + (taskSpec && taskSpec.name) + ' via ' + cands[i]);
          return mod;
        }
      } catch (e) {
        logInfo('appStartup loadAbcModule(' + cands[i] + ') warn: ' + String(e));
      }
    }
    return null;
  }

  function runAppStartupTaskList(tasks, ctx) {
    if (!Array.isArray(tasks) || tasks.length === 0) return Promise.resolve();
    var byName = Object.create(null);
    for (var i = 0; i < tasks.length; i++) {
      if (tasks[i] && tasks[i].name) byName[tasks[i].name] = tasks[i];
    }
    var visited = Object.create(null);
    var ordered = [];
    function visit(t) {
      if (!t || !t.name || visited[t.name]) return;
      visited[t.name] = true;
      var deps = Array.isArray(t.dependencies) ? t.dependencies : [];
      for (var d = 0; d < deps.length; d++) {
        if (byName[deps[d]]) visit(byName[deps[d]]);
      }
      ordered.push(t);
    }
    for (var j = 0; j < tasks.length; j++) visit(tasks[j]);

    var promises = [];
    for (var k = 0; k < ordered.length; k++) {
      (function (spec) {
        if (_startupInited[spec.name]) return;
        var mod = loadStartupTaskModule(spec);
        if (!mod) return;
        var TaskCtor = mod.default || mod[spec.name] || (typeof mod === 'function' ? mod : null);
        if (typeof TaskCtor !== 'function') return;
        try {
          var inst = new TaskCtor();
          if (inst && typeof inst.init === 'function') {
            logInfo('appStartup: running task ' + spec.name + ' (' + (spec.ohmurl || spec.srcEntry) + ')');
            var ret = inst.init(ctx);
            _startupInited[spec.name] = true;
            _startupResults[spec.name] = ret;
            if (ret && typeof ret.then === 'function') {
              promises.push(ret.then(function (val) {
                _startupResults[spec.name] = val;
                logInfo('appStartup: task completed ' + spec.name);
              }, function (err) {
                logInfo('appStartup: task error ' + spec.name + ': ' + String(err));
              }));
            }
          }
        } catch (err) {
          logInfo('appStartup: task sync error ' + spec.name + ': ' + String(err));
        }
      })(ordered[k]);
    }
    return promises.length ? Promise.all(promises) : Promise.resolve();
  }

  function triggerAutoAppStartupOnce(ctx) {
    if (_autoStartupTriggered) return;
    var tasks = resolveAppStartupTasks();
    if (!tasks || tasks.length === 0) return;
    _autoStartupTriggered = true;
    try {
      runAppStartupTaskList(tasks, ctx);
    } catch (e) {
      logInfo('appStartup auto trigger error: ' + String(e));
    }
  }

  OHOS_MODULES['app.ability.StartupTask'] = function () {
    return (G.__hapsimSendable && G.__hapsimSendable.StartupTask) ? G.__hapsimSendable.StartupTask : StartupTaskBase;
  };
  OHOS_MODULES['app.ability.StartupConfig'] = function () {
    return (G.__hapsimSendable && G.__hapsimSendable.StartupConfig) ? G.__hapsimSendable.StartupConfig : StartupConfigBase;
  };
  OHOS_MODULES['app.appstartup.StartupTask'] = OHOS_MODULES['app.ability.StartupTask'];
  OHOS_MODULES['app.appstartup.StartupConfig'] = OHOS_MODULES['app.ability.StartupConfig'];
  OHOS_MODULES['app.ability.startupManager'] = function () {
    return wrapWithFallback('@ohos.app.ability.startupManager', {
      run: function (taskNames, ctx) {
        var all = resolveAppStartupTasks();
        var list = all;
        if (Array.isArray(taskNames) && taskNames.length > 0) {
          list = all.filter(function (t) { return taskNames.indexOf(t.name) >= 0; });
        }
        return runAppStartupTaskList(list, ctx);
      },
      isStartupTaskInitialized: function (name) { return !!_startupInited[String(name || '')]; },
      getStartupTaskResult: function (name) { return _startupResults[String(name || '')]; },
      removeStartupTaskResult: function (name) {
        var k = String(name || '');
        delete _startupResults[k];
        delete _startupInited[k];
      },
      removeAllStartupTaskResults: function () {
        _startupResults = Object.create(null);
        _startupInited = Object.create(null);
      }
    });
  };
  OHOS_MODULES['app.appstartup.startupManager'] = OHOS_MODULES['app.ability.startupManager'];

  // 5.57c @ohos.app.ability.AbilityConstant (fixes app AbilityStage init ContinueState.INACTIVE!)
  OHOS_MODULES['app.ability.AbilityConstant'] = function () {
    return wrapWithFallback('@ohos.app.ability.AbilityConstant', {
      ContinueState: { ACTIVE: 0, INACTIVE: 1 },
      LaunchReason: {
        UNKNOWN: 0,
        START_ABILITY: 1,
        CALL: 2,
        CONTINUATION: 3,
        APP_RECOVERY: 4,
        SHARE: 5,
        AUTO_STARTUP: 8,
        INSIGHT_INTENT: 9,
        PREPARE_CONTINUATION: 10
      },
      LastExitReason: {
        UNKNOWN: 0,
        ABILITY_NOT_RESPONDING: 1,
        NORMAL: 2,
        CPP_CRASH: 3,
        JS_ERROR: 4,
        APP_FREEZE: 5,
        PERFORMANCE_CONTROL: 6,
        RESOURCE_CONTROL: 7,
        UPGRADE: 8
      },
      OnContinueResult: { AGREE: 0, REJECT: 1, MISMATCH: 2 },
      OnSaveResult: {
        ALL_AGREE: 0,
        CONTINUATION_REJECT: 1,
        CONTINUATION_MISMATCH: 2,
        RECOVERY_AGREE: 3,
        RECOVERY_REJECT: 4,
        ALL_REJECT: 5
      },
      WindowMode: {
        WINDOW_MODE_UNDEFINED: 0,
        WINDOW_MODE_FULLSCREEN: 1,
        WINDOW_MODE_SPLIT_PRIMARY: 100,
        WINDOW_MODE_SPLIT_SECONDARY: 101,
        WINDOW_MODE_FLOATING: 102
      },
      MemoryLevel: {
        MEMORY_LEVEL_MODERATE: 0,
        MEMORY_LEVEL_LOW: 1,
        MEMORY_LEVEL_CRITICAL: 2
      },
      CollaborateResult: { ACCEPT: 0, REJECT: 1 }
    });
  };
  OHOS_MODULES['application.AbilityConstant'] = OHOS_MODULES['app.ability.AbilityConstant'];

  // 5.58b @ohos.data.uniformTypeDescriptor & @ohos.data.unifiedDataChannel (uniformTypeDescriptor / unifiedDataChannel!)
  OHOS_MODULES['data.uniformTypeDescriptor'] = function () {
    var UniformDataType = {
      ENTITY: 'general.entity',
      OBJECT: 'general.object',
      COMPOSITE_OBJECT: 'general.composite-object',
      TEXT: 'general.text',
      PLAIN_TEXT: 'general.plain-text',
      HTML: 'general.html',
      HYPERLINK: 'general.hyperlink',
      XML: 'general.xml',
      SOURCE_CODE: 'general.source-code',
      JSON: 'general.json',
      FILE: 'general.file',
      DIRECTORY: 'general.directory',
      FOLDER: 'general.folder',
      IMAGE: 'general.image',
      PNG: 'general.png',
      JPEG: 'general.jpeg',
      VIDEO: 'general.video',
      AUDIO: 'general.audio',
      OPENHARMONY_PIXEL_MAP: 'openharmony.pixel-map',
      OPENHARMONY_APP_ITEM: 'openharmony.app-item',
      OPENHARMONY_WANT: 'openharmony.want'
    };
    return wrapWithFallback('@ohos.data.uniformTypeDescriptor', {
      UniformDataType: UniformDataType,
      getTypeDescriptor: function (typeId) {
        return {
          typeId: String(typeId || UniformDataType.PLAIN_TEXT),
          belongingToTypes: [UniformDataType.OBJECT],
          description: '',
          referenceURL: '',
          iconFile: '',
          filenameExtensions: [],
          mimeTypes: ['text/plain'],
          belongsTo: function () { return true; },
          isLowerLevelType: function () { return false; },
          isHigherLevelType: function () { return false; },
          equals: function (other) { return !!(other && other.typeId === typeId); }
        };
      },
      getUniformDataTypeByFilenameExtension: function () { return UniformDataType.PLAIN_TEXT; },
      getUniformDataTypeByMIMEType: function () { return UniformDataType.PLAIN_TEXT; }
    });
  };

  var _udcStore = Object.create(null);
  var _udcSeq = 1;
  OHOS_MODULES['data.unifiedDataChannel'] = function () {
    var Intention = { DATA_HUB: 1, DRAG: 2, PASTEBOARD: 3 };
    function UnifiedRecord(type, value) {
      this._type = type || 'general.plain-text';
      this._value = value;
    }
    UnifiedRecord.prototype.getType = function () { return this._type; };
    UnifiedRecord.prototype.getValue = function () { return this._value; };

    function Text(details) {
      UnifiedRecord.call(this, 'general.text', details);
      this.details = details || {};
    }
    Text.prototype = Object.create(UnifiedRecord.prototype);
    Text.prototype.constructor = Text;

    function PlainText(details) {
      UnifiedRecord.call(this, 'general.plain-text', details);
      this.textContent = '';
      this.abstract = '';
      this.details = details || {};
    }
    PlainText.prototype = Object.create(UnifiedRecord.prototype);
    PlainText.prototype.constructor = PlainText;

    function UnifiedData(record) {
      this._records = [];
      this.properties = {};
      if (record) this._records.push(record);
    }
    UnifiedData.prototype.addRecord = function (rec) {
      if (rec) this._records.push(rec);
    };
    UnifiedData.prototype.getRecords = function () {
      return this._records.slice();
    };
    UnifiedData.prototype.hasType = function (type) {
      for (var i = 0; i < this._records.length; i++) {
        if (this._records[i] && this._records[i].getType && this._records[i].getType() === type) return true;
      }
      return false;
    };
    UnifiedData.prototype.getTypes = function () {
      var out = [];
      for (var i = 0; i < this._records.length; i++) {
        var r = this._records[i];
        var t = r && r.getType ? r.getType() : 'general.plain-text';
        if (out.indexOf(t) < 0) out.push(t);
      }
      return out;
    };

    function udcKey(options) {
      if (options && options.key) return String(options.key);
      return 'udmf://DataHub/' + ((CFG && CFG.bundle && CFG.bundle.bundleName) || 'app') + '/' + (_udcSeq++);
    }

    return wrapWithFallback('@ohos.data.unifiedDataChannel', {
      Intention: Intention,
      UnifiedRecord: UnifiedRecord,
      Text: Text,
      PlainText: PlainText,
      UnifiedData: UnifiedData,
      Summary: function () { this.summary = {}; this.totalSize = 0; },
      insertData: function (options, data) {
        var k = udcKey(options);
        _udcStore[k] = data;
        return asyncResult(arguments, k);
      },
      queryData: function (options) {
        var list = [];
        if (options && options.key) {
          var v = _udcStore[String(options.key)];
          if (v) list.push(v);
        } else {
          var ks = Object.keys(_udcStore);
          for (var i = 0; i < ks.length; i++) list.push(_udcStore[ks[i]]);
        }
        return asyncResult(arguments, list);
      },
      updateData: function (options, data) {
        var k = udcKey(options);
        _udcStore[k] = data;
        return asyncResult(arguments, undefined);
      },
      deleteData: function (options) {
        var removed = [];
        if (options && options.key) {
          var k = String(options.key);
          if (_udcStore[k]) { removed.push(_udcStore[k]); delete _udcStore[k]; }
        }
        return asyncResult(arguments, removed);
      }
    });
  };

  // 5.58 @ohos.customization.customConfig
  OHOS_MODULES['customization.customConfig'] = function () {
    return wrapWithFallback('@ohos.customization.customConfig', {
      getChannelId: function () { return ''; },
      getChannelIdSync: function () { return ''; }
    });
  };

  // 5.60 @ohos.worker (Real in-process ThreadWorker / workerPort executing app's own worker ABC via dynamic import!)
  OHOS_MODULES['worker'] = function () {
    var activePort = null;

    function createPort(owner) {
      var pendingToWorker = [];
      var onmsgHandler = null;
      var listeners = Object.create(null);
      var port = {
        _owner: owner,
        _terminated: false,
        onmessageerror: null,
        onerror: null,
        postMessage: function (msg) {
          if (port._terminated) return;
          owner._deliverFromWorker(msg);
        },
        postMessageWithSharedSendable: function (msg) {
          port.postMessage(msg);
        },
        close: function () {
          port._terminated = true;
        },
        addEventListener: function (type, cb) {
          if (!listeners[type]) listeners[type] = [];
          listeners[type].push(cb);
          if (type === 'message') flushToWorker();
        },
        removeEventListener: function (type, cb) {
          if (!listeners[type]) return;
          listeners[type] = listeners[type].filter(function (f) { return f !== cb; });
        },
        dispatchEvent: function (ev) {
          if (!ev) return false;
          var list = listeners[ev.type] || [];
          for (var i = 0; i < list.length; i++) {
            try { list[i](ev); } catch (e) { owner._reportError(e); }
          }
          return true;
        },
        _enqueue: function (msg) {
          if (port._terminated) return;
          pendingToWorker.push(msg);
          flushToWorker();
        }
      };

      function flushToWorker() {
        var hasListener = typeof onmsgHandler === 'function' || (listeners.message && listeners.message.length > 0);
        if (!hasListener || pendingToWorker.length === 0 || port._terminated) return;
        var batch = pendingToWorker.splice(0, pendingToWorker.length);
        Promise.resolve().then(function () {
          for (var i = 0; i < batch.length; i++) {
            if (port._terminated) break;
            var ev = { data: batch[i], type: 'message' };
            if (typeof onmsgHandler === 'function') {
              try { onmsgHandler(ev); } catch (e) { owner._reportError(e); }
            }
            var ls = listeners.message || [];
            for (var j = 0; j < ls.length; j++) {
              try { ls[j](ev); } catch (e) { owner._reportError(e); }
            }
          }
        });
      }

      Object.defineProperty(port, 'onmessage', {
        configurable: true,
        enumerable: true,
        get: function () { return onmsgHandler; },
        set: function (fn) {
          onmsgHandler = fn;
          flushToWorker();
        }
      });

      return port;
    }

    function resolveRelativePath(baseFile, relPath) {
      var baseParts = String(baseFile || '').replace(/\\/g, '/').split('/');
      if (baseParts.length > 0) baseParts.pop();
      var relParts = String(relPath || '').replace(/\\/g, '/').replace(/\.(ets|ts|js|abc)$/i, '').split('/');
      var stack = [];
      for (var i = 0; i < baseParts.length; i++) {
        if (baseParts[i] && baseParts[i] !== '.') stack.push(baseParts[i]);
      }
      for (var j = 0; j < relParts.length; j++) {
        var seg = relParts[j];
        if (!seg || seg === '.') continue;
        if (seg === '..') {
          if (stack.length > 0) stack.pop();
        } else {
          stack.push(seg);
        }
      }
      return stack.join('/');
    }

    function resolveCallerHarRecords(scriptURL, stackStr) {
      var out = [];
      var raw = String(scriptURL || '').trim();
      if (!raw || (raw.indexOf('./') !== 0 && raw.indexOf('../') !== 0)) return out;
      var lines = String(stackStr || '').split('\n');
      for (var i = 0; i < lines.length; i++) {
        var ln = lines[i];
        if (ln.indexOf('hapsim_polyfill') >= 0) continue;
        // Match OHOS normalized stack frame: (mod|pkg|ver|src/main/ets/...)
        var m = ln.match(/\(([^|()]+)\|([^|()]+)\|([^|()]*)\|([^:()]+):\d+/);
        if (!m) continue;
        var pkgName = m[2];
        var ver = m[3] || '';
        var filePath = m[4];
        var resolved = resolveRelativePath(filePath, raw);
        if (!resolved) continue;
        out.push({ rec: pkgName + '/' + resolved, ver: ver, pkgName: pkgName, resolved: resolved });
        break;
      }
      return out;
    }

    function resolveCallerHarCandidates(scriptURL, stackStr) {
      var out = [];
      var recs = resolveCallerHarRecords(scriptURL, stackStr);
      for (var i = 0; i < recs.length; i++) {
        out.push('@normalized:N&&' + recs[i].rec + '&' + recs[i].ver);
        out.push('@normalized:N&&&' + recs[i].rec + '&' + recs[i].ver);
        out.push('@normalized:N&&' + recs[i].rec + '&');
      }
      return out;
    }

    function buildCandidateSpecifiers(scriptURL, stackStr) {
      var raw = String(scriptURL || '').trim();
      var noExt = raw.replace(/\.(ets|ts|js|abc)$/i, '').replace(/^(?:\.\.\/)+/, '').replace(/^\.\//, '');
      var b = (CFG && CFG.bundle && CFG.bundle.bundleName) || 'com.hapsim.app';
      var m = (CFG && CFG.bundle && CFG.bundle.moduleName) || 'entry';
      var cands = [];
      var harCands = resolveCallerHarCandidates(raw, stackStr);
      for (var hi = 0; hi < harCands.length; hi++) cands.push(harCands[hi]);
      if (raw.indexOf('@bundle:') === 0 || raw.indexOf('@normalized:') === 0) {
        cands.push(raw);
      }
      var withEts = (noExt.indexOf('ets/') === 0 || noExt.indexOf(m + '/ets/') === 0) ? noExt : ('ets/' + noExt);
      // Stage old OhmUrl & normalized OhmUrl candidates
      if (noExt.indexOf(m + '/') === 0) {
        cands.push('@bundle:' + b + '/' + noExt);
        cands.push('@normalized:N&&&' + noExt + '&');
      } else {
        cands.push('@bundle:' + b + '/' + m + '/' + withEts);
        cands.push('@bundle:' + b + '/' + m + '/' + noExt);
        cands.push('@bundle:' + b + '/' + noExt);
        cands.push('@normalized:N&&&' + m + '/' + withEts + '&');
        cands.push('@normalized:N&&&' + m + '/' + noExt + '&');
        cands.push('@normalized:N&&&' + noExt + '&');
      }
      cands.push('./' + noExt);
      // Deduplicate
      var uniq = [];
      for (var i = 0; i < cands.length; i++) {
        if (uniq.indexOf(cands[i]) < 0) uniq.push(cands[i]);
      }
      return uniq;
    }

    function ThreadWorker(scriptURL, options) {
      var self = this;
      this._scriptURL = String(scriptURL || '');
      this._options = options || {};
      this._terminated = false;
      this._listeners = Object.create(null);
      this._pendingFromWorker = [];
      this._onmessage = null;
      this.onmessageerror = null;
      this.onerror = null;
      this.onexit = null;
      this._nativeWorkerId = 0;
      this._nativeConcurrency = null;
      this._port = createPort(this);
      activePort = this._port;

      Object.defineProperty(this, 'onmessage', {
        configurable: true,
        enumerable: true,
        get: function () { return self._onmessage; },
        set: function (fn) {
          self._onmessage = fn;
          self._flushFromWorker();
        }
      });

      // Strategy 0: Real OS multi-threaded EcmaVM worker via `hapsim_concurrency.createWorker`
      //             when explicit inline JS source (`options.scriptSource` or `data:text/javascript,`)
      //             is provided. Merged-ABC `ets/` workers fall through to `hapsim_loader` below.
      var inlineSource = '';
      if (options && typeof options.scriptSource === 'string' && options.scriptSource.trim().length > 0) {
        inlineSource = options.scriptSource;
      } else if (this._scriptURL.indexOf('data:text/javascript,') === 0) {
        try { inlineSource = decodeURIComponent(this._scriptURL.slice('data:text/javascript,'.length)); } catch (_) { inlineSource = this._scriptURL.slice('data:text/javascript,'.length); }
      }
      if (inlineSource) {
        try {
          var hcW = getHapsimConcurrency();
          if (hcW && typeof hcW.createWorker === 'function') {
            var wid = hcW.createWorker(inlineSource, function (msgJson) {
              var parsed = msgJson;
              if (typeof msgJson === 'string') {
                try { parsed = JSON.parse(msgJson); } catch (_) { parsed = msgJson; }
              }
              self._deliverFromWorker(parsed);
            }, function (errMsg) {
              self._reportError(new Error(String(errMsg || 'native worker error')));
            });
            if (typeof wid === 'number' && wid > 0) {
              this._nativeWorkerId = wid;
              this._nativeConcurrency = hcW;
              logInfo('worker: spawned native OS ThreadWorker id=' + wid + ' for ' + this._scriptURL.slice(0, 64));
              return;
            }
          }
        } catch (_) {}
      }

      // Dynamically load & execute the real worker module from the app's own ABC!
      // Strategy 1: Native `hapsim_loader` bridge calling host `napi_load_module_with_info`
      //             (handles merged-ABC records from classic script context without IsBundlePack error).
      // Strategy 2: Standard ES dynamic `import(spec)` (including caller-HAR resolved @normalized URLs
      //             for Ctrip CTRNOHWorker / UBTWorker & other HAR-bundled relative workers).
      var callerStack = '';
      try { callerStack = String((new Error()).stack || ''); } catch (_) {}
      var cands = buildCandidateSpecifiers(scriptURL, callerStack);
      var loadedViaNative = false;
      try {
        var nativeLoader = (typeof G.__hapsimLoadAbcModule === 'function')
          ? { loadAbcModule: G.__hapsimLoadAbcModule }
          : (baseNativeRequireNapi ? baseNativeRequireNapi('hapsim_loader', false) : null);
        if (nativeLoader && typeof nativeLoader.loadAbcModule === 'function') {
          var b = (CFG && CFG.bundle && CFG.bundle.bundleName) || 'com.hapsim.app';
          var m = (CFG && CFG.bundle && CFG.bundle.moduleName) || 'entry';
          var modInfo = b + '/' + m;
          var noExt = self._scriptURL.replace(/\.(ets|ts|js|abc)$/i, '').replace(/^(?:\.\.\/)+/, '').replace(/^\.\//, '');
          var relNoMod = noExt.indexOf(m + '/') === 0 ? noExt.slice(m.length + 1) : noExt;
          var relWithEts = relNoMod.indexOf('ets/') === 0 ? relNoMod : ('ets/' + relNoMod);
          // IMPORTANT: Only pass in-module relative paths (e.g. 'ets/workers/worker') to
          // napi_load_module_with_info! Passing '<moduleName>/ets/...' or '<bundleName>/...'
          // makes Previewer treat it as an external HSP and crash in StageContext::GetModuleBuffer
          // with NULL deref (caught in Ctrip workers/UBTWorker.ets)!
          var nativePaths = [];
          // Include HAR-bundled relative worker records resolved from the caller's stack frame
          // (e.g. '@ctcommon/ctreactnative/src/main/ets/workers/CTRNOHWorker' inside Phone/ets/modules.abc).
          var harRecs = resolveCallerHarRecords(scriptURL, callerStack);
          for (var hri = 0; hri < harRecs.length; hri++) {
            var hr = harRecs[hri];
            if (hr.rec) {
              nativePaths.push(hr.rec);
              if (hr.ver) nativePaths.push('@normalized:N&&' + hr.rec + '&' + hr.ver);
            }
          }
          if (relWithEts && relWithEts.indexOf('ets/') === 0 && relWithEts.indexOf('..') < 0) {
            nativePaths.push(relWithEts);
          }
          if (relNoMod && relNoMod !== relWithEts && relNoMod.indexOf('/') > 0 &&
              relNoMod.indexOf(m + '/') !== 0 && relNoMod.indexOf(b + '/') !== 0 &&
              relNoMod.indexOf('@') !== 0 && relNoMod.indexOf('..') < 0) {
            nativePaths.push(relNoMod);
          }
          for (var ni = 0; ni < nativePaths.length; ni++) {
            activePort = self._port;
            try {
              var loaded = nativeLoader.loadAbcModule(nativePaths[ni], modInfo);
              if (loaded !== undefined && loaded !== null) {
                loadedViaNative = true;
                logInfo('worker: loaded real ABC module via hapsim_loader: ' + nativePaths[ni] + ' (' + modInfo + ')');
                break;
              }
            } catch (_) {}
          }
        }
      } catch (_) {}

      if (!loadedViaNative) {
        (function tryLoad(idx) {
          if (self._terminated || idx >= cands.length) {
            if (idx >= cands.length) {
              logInfo('worker: failed to load ' + self._scriptURL + ' (tried ' + cands.join(', ') + ')');
            }
            return;
          }
          var spec = cands[idx];
          activePort = self._port;
          try {
            var p = import(spec);
            p.then(function () {
              logInfo('worker: loaded real in-process module ' + spec + ' for ' + self._scriptURL);
            }, function () {
              tryLoad(idx + 1);
            });
          } catch (_) {
            tryLoad(idx + 1);
          }
        })(0);
      }
    }

    ThreadWorker.prototype._reportError = function (err) {
      var ev = { message: err ? String(err.message || err) : 'worker error', filename: this._scriptURL, lineno: 0, colno: 0, error: err };
      if (typeof this.onerror === 'function') {
        try { this.onerror(ev); } catch (_) {}
      }
      if (this._port && typeof this._port.onerror === 'function') {
        try { this._port.onerror(ev); } catch (_) {}
      }
    };

    ThreadWorker.prototype._deliverFromWorker = function (msg) {
      if (this._terminated) return;
      this._pendingFromWorker.push(msg);
      this._flushFromWorker();
    };

    ThreadWorker.prototype._flushFromWorker = function () {
      var self = this;
      var hasHandler = typeof this._onmessage === 'function' || (this._listeners.message && this._listeners.message.length > 0);
      if (!hasHandler || this._pendingFromWorker.length === 0 || this._terminated) return;
      var batch = this._pendingFromWorker.splice(0, this._pendingFromWorker.length);
      Promise.resolve().then(function () {
        for (var i = 0; i < batch.length; i++) {
          if (self._terminated) break;
          var ev = { data: batch[i], type: 'message' };
          if (typeof self._onmessage === 'function') {
            try { self._onmessage(ev); } catch (e) { self._reportError(e); }
          }
          var ls = self._listeners.message || [];
          for (var j = 0; j < ls.length; j++) {
            try { ls[j](ev); } catch (e) { self._reportError(e); }
          }
        }
      });
    };

    ThreadWorker.prototype.postMessage = function (msg) {
      if (this._terminated) return;
      if (this._nativeWorkerId > 0 && this._nativeConcurrency &&
          typeof this._nativeConcurrency.postWorkerMessage === 'function') {
        try {
          var s = JSON.stringify(msg === undefined ? null : msg);
          if (typeof s === 'string' && this._nativeConcurrency.postWorkerMessage(this._nativeWorkerId, s)) {
            return;
          }
        } catch (_) {}
      }
      this._port._enqueue(msg);
    };

    ThreadWorker.prototype.postMessageWithSharedSendable = function (msg) {
      this.postMessage(msg);
    };

    ThreadWorker.prototype.addEventListener = function (type, cb) {
      if (!this._listeners[type]) this._listeners[type] = [];
      this._listeners[type].push(cb);
      if (type === 'message') this._flushFromWorker();
    };

    ThreadWorker.prototype.removeEventListener = function (type, cb) {
      if (!this._listeners[type]) return;
      this._listeners[type] = this._listeners[type].filter(function (f) { return f !== cb; });
    };

    ThreadWorker.prototype.removeAllListener = function () {
      this._listeners = Object.create(null);
    };

    ThreadWorker.prototype.terminate = function () {
      if (this._terminated) return;
      this._terminated = true;
      if (this._nativeWorkerId > 0 && this._nativeConcurrency &&
          typeof this._nativeConcurrency.terminateWorker === 'function') {
        try { this._nativeConcurrency.terminateWorker(this._nativeWorkerId); } catch (_) {}
        this._nativeWorkerId = 0;
      }
      if (this._port) this._port.close();
      if (typeof this.onexit === 'function') {
        try { this.onexit(0); } catch (_) {}
      }
    };

    var defaultPort = createPort({
      _deliverFromWorker: function () {},
      _reportError: function () {}
    });

    var mod = wrapWithFallback('@ohos.worker', {
      ThreadWorker: ThreadWorker,
      RestrictedWorker: ThreadWorker,
      Worker: ThreadWorker,
      ThreadWorkerPriority: { HIGH: 0, MEDIUM: 1, LOW: 2, IDLE: 3, DEADLINE: 4, VIP: 5 }
    });
    Object.defineProperty(mod, 'workerPort', {
      configurable: true,
      enumerable: true,
      get: function () { return activePort || defaultPort; }
    });
    Object.defineProperty(mod, 'parentPort', {
      configurable: true,
      enumerable: true,
      get: function () { return activePort || defaultPort; }
    });
    return mod;
  };

  // 5.59 @ohos.ArkTS (@kit.ArkTS umbrella aggregation for uni-app / ArkTS Kit consumers)
  OHOS_MODULES['ArkTS'] = function () {
    function tryNative(name) {
      if (baseNativeRequireNapi) {
        try {
          var m = baseNativeRequireNapi(name, false);
          if (m !== undefined && m !== null) return m;
        } catch (_) {}
      }
      return undefined;
    }
    function SimpleMapContainer() {
      this._m = new Map();
      this.set = function (k, v) { this._m.set(k, v); return this; };
      this.get = function (k) { return this._m.get(k); };
      this.hasKey = function (k) { return this._m.has(k); };
      this.hasValue = function (v) { var found = false; this._m.forEach(function (val) { if (val === v) found = true; }); return found; };
      this.remove = function (k) { var v = this._m.get(k); this._m.delete(k); return v; };
      this.clear = function () { this._m.clear(); };
      this.isEmpty = function () { return this._m.size === 0; };
      this.forEach = function (cb) { this._m.forEach(cb); };
      this.keys = function () { return this._m.keys(); };
      this.values = function () { return this._m.values(); };
      this.entries = function () { return this._m.entries(); };
      this[Symbol.iterator] = function () { return this._m.entries(); };
      Object.defineProperty(this, 'length', { get: function () { return this._m.size; } });
    }
    function SimpleListContainer() {
      this._a = [];
      this.add = function (v) { this._a.push(v); return true; };
      this.insert = function (v, i) { this._a.splice(i, 0, v); };
      this.get = function (i) { return this._a[i]; };
      this.set = function (i, v) { this._a[i] = v; return v; };
      this.has = function (v) { return this._a.indexOf(v) >= 0; };
      this.removeByIndex = function (i) { return this._a.splice(i, 1)[0]; };
      this.remove = function (v) { var idx = this._a.indexOf(v); if (idx >= 0) { this._a.splice(idx, 1); return true; } return false; };
      this.clear = function () { this._a.length = 0; };
      this.isEmpty = function () { return this._a.length === 0; };
      this.forEach = function (cb) { this._a.forEach(cb); };
      this.convertToArray = function () { return this._a.slice(); };
      this[Symbol.iterator] = function () { return this._a[Symbol.iterator](); };
      Object.defineProperty(this, 'length', { get: function () { return this._a.length; } });
    }
    var bufMod = tryNative('buffer') || wrapWithFallback('@ohos.buffer', {
      from: function (v) { return typeof v === 'string' ? new TextEncoder().encode(v) : new Uint8Array(v || 0); },
      alloc: function (n) { return new Uint8Array(n || 0); },
      isBuffer: function (v) { return v instanceof Uint8Array; }
    });
    return wrapWithFallback('@ohos.ArkTS', {
      buffer: bufMod,
      util: getOhosPolyfill('util'),
      uri: getOhosPolyfill('uri'),
      url: getOhosPolyfill('url'),
      JSON: getOhosPolyfill('util.json'),
      process: getOhosPolyfill('process'),
      taskpool: getOhosPolyfill('taskpool'),
      collections: getOhosPolyfill('arkts.collections'),
      ArkTSUtils: getOhosPolyfill('arkts.utils'),
      HashMap: tryNative('util.HashMap') || loadArkPrivate('HashMap') || SimpleMapContainer,
      HashSet: tryNative('util.HashSet') || loadArkPrivate('HashSet') || SimpleListContainer,
      TreeMap: tryNative('util.TreeMap') || loadArkPrivate('TreeMap') || SimpleMapContainer,
      TreeSet: tryNative('util.TreeSet') || loadArkPrivate('TreeSet') || SimpleListContainer,
      LightWeightMap: tryNative('util.LightWeightMap') || loadArkPrivate('LightWeightMap') || SimpleMapContainer,
      LightWeightSet: tryNative('util.LightWeightSet') || loadArkPrivate('LightWeightSet') || SimpleListContainer,
      PlainArray: tryNative('util.PlainArray') || loadArkPrivate('PlainArray') || SimpleMapContainer,
      ArrayList: tryNative('util.ArrayList') || loadArkPrivate('ArrayList') || SimpleListContainer,
      LinkedList: tryNative('util.LinkedList') || loadArkPrivate('LinkedList') || SimpleListContainer,
      List: tryNative('util.List') || loadArkPrivate('List') || SimpleListContainer,
      Queue: tryNative('util.Queue') || loadArkPrivate('Queue') || SimpleListContainer,
      Stack: tryNative('util.Stack') || loadArkPrivate('Stack') || SimpleListContainer,
      Deque: tryNative('util.Deque') || loadArkPrivate('Deque') || SimpleListContainer,
      Vector: tryNative('util.Vector') || loadArkPrivate('Vector') || SimpleListContainer
    });
  };

  // =========================================================================
  // 6. P0/P1 @hms.* Kit Polyfill Implementations
  // =========================================================================
  var HMS_MODULES = Object.create(null);

  // 6.1 @hms.core.AAID (15/16 apps)
  HMS_MODULES['core.AAID'] = function () {
    function getSlotAaid() {
      if (CFG.device && CFG.device.aaid) return String(CFG.device.aaid);
      if (CFG.device && CFG.device.ODID && CFG.device.ODID !== '8f3a1c2e-9b4d-4e7a-a610-492900006301') {
        return String(CFG.device.ODID);
      }
      return '00000000-0000-4000-8000-000000000001';
    }
    return wrapWithFallback('@hms.core.AAID', {
      getAAID: function () { return asyncResult(arguments, getSlotAaid()); },
      deleteAAID: function () { return asyncResult(arguments, undefined); }
    });
  };

  // 6.1b @hms.security.businessRiskIntelligentDetection (Douyin @bdms/bdmssdk GetFraudRisk -> decodeJwtObj & DetectSimulatedClick)
  HMS_MODULES['security.businessRiskIntelligentDetection'] = function () {
    function toBase64Url(str) {
      return base64EncodeBytes(utf8Encode(str)).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');
    }
    return wrapWithFallback('@hms.security.businessRiskIntelligentDetection', {
      SigningAlgorithm: { ES256: 0, RS256: 1, PS256: 2 },
      FraudRiskType: { ALL: 0, ACCOUNT: 1, DEVICE: 2 },
      detectFraudRisk: function (req) {
        var nonce = (req && req.nonce) ? String(req.nonce) : genUUID();
        var hdr = toBase64Url(JSON.stringify({ alg: 'ES256', typ: 'JWT' }));
        var pay = toBase64Url(JSON.stringify({
          riskLevel: 0,
          riskScore: 0,
          nonce: nonce,
          timestamp: Date.now(),
          bundleName: (CFG.bundle && CFG.bundle.bundleName) || ''
        }));
        var sig = toBase64Url(toHex(sha256(utf8Encode(hdr + '.' + pay))));
        return Promise.resolve(hdr + '.' + pay + '.' + sig);
      },
      detectSimulatedClickRisk: function () {
        return asyncResult(arguments, JSON.stringify({ riskLevel: 0, riskScore: 0, simulatedClick: false }));
      },
      detectDeviceRisk: function () {
        return asyncResult(arguments, { riskLevel: 0, riskDetail: '' });
      }
    });
  };

  // 6.2 @hms.collaboration.rcp (14/16 apps - Remote Communication Kit, 100% real HTTPS via hapsim_net, ZERO fake 200!)
  HMS_MODULES['collaboration.rcp'] = function () {
    function RcpRequest(url, method, headers, content, cookies, transferRange, configuration) {
      if (url && typeof url === 'object' && !(url instanceof String) && url.url !== undefined) {
        this.url = url.url;
        this.method = url.method || 'GET';
        this.headers = Object.assign({}, url.headers || {});
        this.content = url.content;
        this.cookies = url.cookies;
        this.transferRange = url.transferRange;
        this.configuration = url.configuration;
      } else {
        this.url = url;
        this.method = method || 'GET';
        this.headers = Object.assign({}, headers || {});
        this.content = content;
        this.cookies = cookies;
        this.transferRange = transferRange;
        this.configuration = configuration;
      }
    }

    function parseSetCookies(list) {
      var out = [];
      if (!Array.isArray(list)) return out;
      for (var i = 0; i < list.length; i++) {
        var raw = String(list[i] || '').trim();
        if (!raw) continue;
        var parts = raw.split(';');
        var kv = parts[0].split('=');
        var c = { name: (kv[0] || '').trim(), value: kv.slice(1).join('=').trim(), domain: '', path: '/', isHttpOnly: false, isSecure: false };
        for (var j = 1; j < parts.length; j++) {
          var p = parts[j].trim();
          var low = p.toLowerCase();
          if (low === 'httponly') c.isHttpOnly = true;
          else if (low === 'secure') c.isSecure = true;
          else if (low.indexOf('domain=') === 0) c.domain = p.slice(7).trim();
          else if (low.indexOf('path=') === 0) c.path = p.slice(5).trim();
          else if (low.indexOf('expires=') === 0) c.expires = p.slice(8).trim();
          else if (low.indexOf('max-age=') === 0) c.maxAge = parseInt(p.slice(8).trim(), 10) || 0;
        }
        out.push(c);
      }
      return out;
    }

    function resolveUrl(baseAddress, urlVal) {
      var u = typeof urlVal === 'string' ? urlVal : (urlVal && typeof urlVal.toString === 'function' ? urlVal.toString() : '');
      if (!baseAddress || /^https?:\/\//i.test(u)) return u;
      var b = String(baseAddress).replace(/\/+$/, '');
      var rel = u.charAt(0) === '/' ? u : ('/' + u);
      return b + rel;
    }

    function mergeHeaders(sessionHdrs, reqHdrs, sessionCookies, reqCookies) {
      var out = Object.assign({}, sessionHdrs || {}, reqHdrs || {});
      var cookiePairs = [];
      var allC = Object.assign({}, sessionCookies || {}, reqCookies || {});
      var cks = Object.keys(allC);
      for (var i = 0; i < cks.length; i++) {
        if (allC[cks[i]] !== undefined && allC[cks[i]] !== null) {
          cookiePairs.push(cks[i] + '=' + String(allC[cks[i]]));
        }
      }
      if (cookiePairs.length > 0) {
        var existingKey = Object.keys(out).find(function (k) { return k.toLowerCase() === 'cookie'; });
        if (existingKey) out[existingKey] = String(out[existingKey]) + '; ' + cookiePairs.join('; ');
        else out['Cookie'] = cookiePairs.join('; ');
      }
      return out;
    }

    function buildRcpResponse(req, res) {
      var ab = toArrayBuffer(res.body);
      var decodedText = null;
      var rawHeaders = res.headers || {};
      var lowerHeaders = {};
      var hks = Object.keys(rawHeaders);
      for (var i = 0; i < hks.length; i++) {
        lowerHeaders[hks[i].toLowerCase()] = rawHeaders[hks[i]];
        lowerHeaders[hks[i]] = rawHeaders[hks[i]];
      }
      var statusCode = res.statusCode || 0;
      if (statusCode < 200 || statusCode >= 300) {
        var safeUrl = String(res.effectiveUrl || (req && req.url) || '').split('?')[0].slice(0, 120);
        logInfo('rcp non-2xx: status=' + statusCode + ' method=' + String((req && req.method) || 'GET') +
          ' url=' + safeUrl + ' bodyLen=' + (ab ? ab.byteLength : 0));
      }
      var t = res.timing || {};
      return {
        request: req,
        statusCode: statusCode,
        headers: lowerHeaders,
        body: ab,
        effectiveUrl: res.effectiveUrl || String(req.url || ''),
        cookies: parseSetCookies(res.setCookies),
        timeInfo: {
          nameLookupTimeMs: t.dnsMs || 0,
          connectTimeMs: t.connectMs || 0,
          tlsHandshakeTimeMs: t.tlsMs || 0,
          startTransferTimeMs: t.firstByteMs || 0,
          totalTimeMs: t.totalMs || 0
        },
        toString: function () {
          if (decodedText === null) decodedText = arrayBufferToUtf8(ab);
          return decodedText;
        },
        toJSON: function () {
          if (decodedText === null) decodedText = arrayBufferToUtf8(ab);
          try { return JSON.parse(decodedText); } catch (_) { return null; }
        }
      };
    }

    function networkFetch(sessionCfg, req) {
      var urlStr = resolveUrl(sessionCfg && sessionCfg.baseAddress, req && req.url);
      var method = (req && req.method) ? String(req.method).toUpperCase() : 'GET';
      var headers = mergeHeaders(sessionCfg && sessionCfg.headers, req && req.headers, sessionCfg && sessionCfg.cookies, req && req.cookies);
      var body = normalizeHttpBody(req ? req.content : undefined, headers);
      var rCfg = Object.assign({}, (sessionCfg && sessionCfg.requestConfiguration) || {}, (req && req.configuration) || {});
      var transfer = rCfg.transfer || {};
      var timeoutMs = (transfer.timeout && transfer.timeout.inactivityMs) || 30000;
      var connectMs = (transfer.timeout && transfer.timeout.connectMs) || 15000;
      return new Promise(function (resolve, reject) {
        if (!/^https?:\/\//i.test(urlStr)) {
          return reject({ code: 1007900003, message: 'RCP invalid URL: ' + urlStr });
        }
        invokeRealHttp({
          url: urlStr,
          method: method,
          headers: headers,
          body: body,
          timeoutMs: timeoutMs,
          connectTimeoutMs: connectMs,
          followRedirects: transfer.autoRedirect !== false,
          maxRedirects: typeof transfer.maxAutoRedirects === 'number' ? transfer.maxAutoRedirects : 10
        }, function (err, res) {
          if (err) {
            return reject({ code: (err && err.code) || 1007900007, message: (err && err.message) || String(err) });
          }
          resolve(buildRcpResponse(req, res));
        });
      });
    }

    return wrapWithFallback('@hms.collaboration.rcp', {
      Request: RcpRequest,
      ResponseCode: { OK: 200, CREATED: 201, NO_CONTENT: 204, BAD_REQUEST: 400, UNAUTHORIZED: 401, FORBIDDEN: 403, NOT_FOUND: 404, INTERNAL_SERVER_ERROR: 500 },
      createSession: function (cfg) {
        var closed = false;
        var sessionCfg = cfg || {};
        var interceptors = Array.isArray(sessionCfg.interceptors) ? sessionCfg.interceptors.slice() : [];

        function runChain(req) {
          if (closed) return Promise.reject({ code: 1007900999, message: 'RCP session is closed' });
          var reqObj = req instanceof RcpRequest ? req : new RcpRequest(req);
          var context = { request: reqObj, session: sessionObj };
          function dispatch(idx) {
            if (idx >= interceptors.length) {
              return networkFetch(sessionCfg, context.request);
            }
            var ic = interceptors[idx];
            var next = { handle: function (ctx) { return dispatch(idx + 1); } };
            if (ic && typeof ic.intercept === 'function') {
              try {
                return Promise.resolve(ic.intercept(context, next));
              } catch (e) {
                return Promise.reject(e);
              }
            }
            return dispatch(idx + 1);
          }
          return dispatch(0);
        }

        var sessionObj = {
          id: 'hapsim-rcp-session-' + Math.floor(Math.random() * 1e6),
          configuration: sessionCfg,
          fetch: function (req) { return runChain(req); },
          get: function (url) { return runChain(new RcpRequest(url, 'GET')); },
          head: function (url) { return runChain(new RcpRequest(url, 'HEAD')); },
          post: function (url, content) { return runChain(new RcpRequest(url, 'POST', {}, content)); },
          put: function (url, content) { return runChain(new RcpRequest(url, 'PUT', {}, content)); },
          patch: function (url, content) { return runChain(new RcpRequest(url, 'PATCH', {}, content)); },
          delete: function (url) { return runChain(new RcpRequest(url, 'DELETE')); },
          downloadToFile: function (url) { return runChain(new RcpRequest(url, 'GET')); },
          uploadFromFile: function (url, content) { return runChain(new RcpRequest(url, 'POST', {}, content)); },
          cancel: function () {},
          close: function () { closed = true; }
        };
        return sessionObj;
      }
    });
  };

  // 6.3 @hms.security.safetyDetect (11/16 apps - Always report clean non-root non-emulator!)
  HMS_MODULES['security.safetyDetect'] = function () {
    var fakeSigBytes = sha256(utf8Encode('safetyDetect:' + (CFG.bundle.bundleName || '') + ':' + (CFG.device.serial || 'HAPSIM2026000001')));
    var b64UrlSig = base64EncodeBytes(fakeSigBytes).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');
    var cleanJws = base64EncodeBytes(utf8Encode(JSON.stringify({ alg: 'RS256' }))).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '') + '.' +
      base64EncodeBytes(utf8Encode(JSON.stringify({
        basicIntegrity: true,
        detail: [],
        timestampMs: Date.now(),
        apkPackageName: CFG.bundle.bundleName
      }))).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '') + '.' + b64UrlSig;
    var cleanResp = { result: cleanJws, toString: function () { return cleanJws; }, valueOf: function () { return cleanJws; } };
    return wrapWithFallback('@hms.security.safetyDetect', {
      SysIntegrityStatus: { SECURE: 0, ROOT: 1, EMULATOR: 2 },
      UrlThreatType: { SAFE: 0, PHISHING: 1, MALWARE: 2 },
      // Official HarmonyOS Device Security Kit: checkSysIntegrity returns Promise<string> (JWS)
      checkSysIntegrity: function () { return asyncResult(arguments, cleanJws); },
      checkSysIntegrityOnLocal: function () { return asyncResult(arguments, { basicIntegrity: true, detail: [], result: cleanJws }); },
      checkSysIntegrityEnhanced: function () { return asyncResult(arguments, cleanResp); },
      checkUrlThreat: function (urls) {
        var list = Array.isArray(urls) ? urls : [];
        return asyncResult(arguments, list.map(function (u) { return { url: u, threat: 0 }; }));
      },
      getWifiDetectStatus: function () { return asyncResult(arguments, 1); },
      verifyUser: function () { return asyncResult(arguments, { responseToken: b64UrlSig }); }
    });
  };

  // 6.4 @hms.security.deviceCertificate & trustedAppService & businessRiskIntelligentDetection
  HMS_MODULES['security.deviceCertificate'] = function () {
    var devTokHex = toHex(sha256(utf8Encode('devcert:' + (CFG.device.serial || 'HAPSIM2026000001') + ':' + (CFG.bundle.bundleName || ''))));
    return wrapWithFallback('@hms.security.deviceCertificate', {
      getDeviceToken: function () {
        return asyncResult(arguments, devTokHex);
      },
      getDeviceCertificateChain: function () { return asyncResult(arguments, []); },
      signWithDeviceCertificate: function () { return asyncResult(arguments, new Uint8Array(64)); }
    });
  };

  HMS_MODULES['security.trustedAppService'] = function () {
    return wrapWithFallback('@hms.security.trustedAppService', {
      createAttestKey: function () { return asyncResult(arguments, { certChains: [] }); },
      initializeAttestContext: function () { return asyncResult(arguments, undefined); },
      finalizeAttestContext: function () { return asyncResult(arguments, undefined); }
    });
  };

  // 6.5 @hms.core.push.pushService (14/16 apps)
  HMS_MODULES['core.push.pushService'] = function () {
    var tok = 'HAPSIM_PUSH_TOKEN_2026000001';
    return wrapWithFallback('@hms.core.push.pushService', {
      getToken: function () { return asyncResult(arguments, tok); },
      deleteToken: function () { return asyncResult(arguments, undefined); },
      receiveMessage: function () {},
      off: function () {}
    });
  };

  // 6.6 @hms.core.authentication (13/16 apps)
  HMS_MODULES['core.authentication'] = function () {
    function AuthenticationProvider() {
      this.createLoginWithHuaweiIDRequest = function () { return {}; };
      this.createAuthorizationWithHuaweiIDRequest = function () { return {}; };
      this.createCancelAuthorizationRequest = function () { return {}; };
    }
    function AuthenticationController() {
      this.executeRequest = function () {
        return asyncResult(arguments, { data: { openID: '', unionID: '', authorizationCode: '' } });
      };
    }
    return wrapWithFallback('@hms.core.authentication', {
      HuaweiIDProvider: AuthenticationProvider,
      AuthenticationController: AuthenticationController
    });
  };

  // 6.7 @hms.collaboration.systemShare & harmonyShare & scan
  HMS_MODULES['collaboration.systemShare'] = function () {
    function SharedData(rec) { this._records = rec ? [rec] : []; }
    SharedData.prototype.addRecord = function (r) { this._records.push(r); };
    SharedData.prototype.getRecords = function () { return this._records; };
    function ShareController(data) { this._data = data; }
    ShareController.prototype.show = function () { return Promise.resolve(); };
    ShareController.prototype.on = function () {};
    ShareController.prototype.off = function () {};
    return wrapWithFallback('@hms.collaboration.systemShare', {
      SharedData: SharedData, ShareController: ShareController,
      SelectionMode: { SINGLE: 0, BATCH: 1 },
      SharePreviewMode: { DEFAULT: 0, DETAIL: 1 }
    });
  };

  HMS_MODULES['core.scan.scanCore'] = function () {
    return wrapWithFallback('@hms.core.scan.scanCore', {
      ScanType: { FORMAT_UNKNOWN: 0, AZTEC_CODE: 1, CODABAR_CODE: 2, CODE39_CODE: 3, CODE93_CODE: 4, CODE128_CODE: 5, DATAMATRIX_CODE: 6, EAN8_CODE: 7, EAN13_CODE: 8, ITF14_CODE: 9, PDF417_CODE: 10, QR_CODE: 11, UPC_A_CODE: 12, UPC_E_CODE: 13, ALL: 1001 }
    });
  };

  // 6.8 @hms.core.account.LoginComponent (AMap / XHS Login page / multi-app named exports)
  HMS_MODULES['core.account.LoginComponent'] = function () {
    function makeSafeCustomComponent(compName) {
      var BaseViewPU = getLexicalViewCtor('ViewPU');
      if (BaseViewPU) {
        try {
          return class HapsimLoginComponent extends BaseViewPU {
            constructor(parent, params, __localStorage, elmtId, paramsLambda, extraInfo) {
              super(parent, __localStorage, elmtId !== undefined ? elmtId : -1, extraInfo);
              this._hapsimParams = params || {};
              if (typeof this.finalizeConstruction === 'function') {
                try { this.finalizeConstruction(); } catch (_) {}
              }
            }
            setInitiallyProvidedValue(params) {
              if (params) this._hapsimParams = params;
            }
            updateStateVars(params) {
              if (params) this._hapsimParams = Object.assign(this._hapsimParams || {}, params);
            }
            purgeVariableDependenciesOnElmtId() {}
            aboutToBeDeleted() {
              try {
                if (typeof G.SubscriberManager === 'function' && G.SubscriberManager.Get) {
                  G.SubscriberManager.Get().delete(this.id__());
                }
                if (typeof this.aboutToBeDeletedInternal === 'function') {
                  this.aboutToBeDeletedInternal();
                }
              } catch (_) {}
            }
            initialRender() {
              try {
                if (typeof this.observeComponentCreation2 === 'function' && typeof G.Row === 'function') {
                  this.observeComponentCreation2(function () {
                    G.Row.create();
                    if (typeof G.Row.height === 'function') G.Row.height(0);
                  }, G.Row);
                  G.Row.pop();
                }
              } catch (_) {}
            }
            rerender() {
              if (typeof this.updateDirtyElements === 'function') {
                try { this.updateDirtyElements(); } catch (_) {}
              }
            }
          };
        } catch (_) {}
      }
      function FallbackComp() {}
      FallbackComp.displayName = compName;
      return FallbackComp;
    }

    var LoginWithHuaweiIDButton = makeSafeCustomComponent('LoginWithHuaweiIDButton');
    var LoginPanel = makeSafeCustomComponent('LoginPanel');

    function LoginButtonController() {}
    LoginButtonController.prototype.setAgreementStatus = function (status) { this._agreementStatus = status; return this; };
    LoginButtonController.prototype.onClickLoginWithHuaweiIDButton = function (cb) { this._onLoginClick = cb; return this; };
    LoginButtonController.prototype.onClickEvent = function (cb) { this._onClickEvent = cb; return this; };
    LoginButtonController.prototype.onClickOptionalLoginButton = function (cb) { this._onOptionalClick = cb; return this; };
    LoginButtonController.prototype.setOptionalLoginButtonClicked = function (cb) { this._onOptionalClick = cb; return this; };
    LoginButtonController.prototype.onClickPrivacyText = function (cb) { this._onPrivacyClick = cb; return this; };
    LoginButtonController.prototype.onClickGetQuickLoginAnonymousPhone = function (cb) { this._onQuickPhone = cb; return this; };
    LoginButtonController.prototype.continueLogin = function (cb) {
      if (typeof cb === 'function') { try { cb(undefined); } catch (_) {} }
      return this;
    };

    return wrapWithFallback('@hms.core.account.LoginComponent', {
      LoginWithHuaweiIDButton: LoginWithHuaweiIDButton,
      LoginPanel: LoginPanel,
      loginComponentManager: wrapWithFallback('@hms.core.account.LoginComponent.loginComponentManager', {
        LoginWithHuaweiIDButtonController: LoginButtonController,
        LoginPanelController: LoginButtonController,
        ButtonStyle: function ButtonStyle(opts) { Object.assign(this, opts || {}); },
        LoginType: { ID: 0, PHONE_NUMBER: 1, REAL_TIME_PHONE_NUMBER: 2, QUICK_LOGIN: 3 },
        TextType: { PLAIN_TEXT: 0, RICH_TEXT: 1 },
        ClickEvent: { HUAWEI_ID_LOGIN_BUTTON: 0 },
        AgreementStatus: { NOT_ACCEPTED: 0, ACCEPTED: 1 },
        Style: {
          BUTTON_RED: 0,
          BUTTON_WHITE: 1,
          BUTTON_WHITE_OUTLINE: 2,
          BUTTON_BLACK: 3,
          ICON_RED: 4,
          ICON_WHITE: 5,
          ICON_WHITE_OUTLINE: 6,
          ICON_BLACK: 7,
          ICON_GRAY: 8,
          BUTTON_GRAY: 9,
          BUTTON_CUSTOM: 10
        },
        FontColor: { WHITE: 0, BLACK: 1 },
        LoginButtonTextType: { QUICK_LOGIN: 0, QUICK_REGISTRATION: 1 },
        ButtonType: { HUAWEI_ID_LOGIN: 0, QUICK_LOGIN: 1 },
        FontWeight: { NORMAL: 0, MEDIUM: 1, BOLD: 2 },
        PrivacyTextType: { PLAIN_TEXT: 0, RICH_TEXT: 1 },
        ClickEventType: { HUAWEI_ID_LOGIN: 0, OPTIONAL_LOGIN: 1 }
      })
    });
  };

  // 6.9 @hms.ArkTS alias (some HarmonyOS apps import @hms.ArkTS alongside @ohos.ArkTS)
  HMS_MODULES['ArkTS'] = function () {
    return getOhosPolyfill('ArkTS');
  };

  // 6.10 @hms.network (PDD)
  HMS_MODULES['network'] = function () {
    return wrapWithFallback('@hms.network', {
      getType: function (opts) {
        var res = { type: 'wifi', metered: false };
        if (opts && typeof opts.success === 'function') {
          try { opts.success(res); } catch (_) {}
          if (typeof opts.complete === 'function') { try { opts.complete(); } catch (_) {} }
          return undefined;
        }
        return asyncResult(arguments, res);
      },
      subscribe: function (opts) {
        if (opts && typeof opts.callback === 'function') {
          try { opts.callback({ type: 'wifi', metered: false }); } catch (_) {}
        }
      },
      unsubscribe: function () {}
    });
  };

  // 6.11 @hms.core.account.minorsProtection (PDD)
  HMS_MODULES['core.account.minorsProtection'] = function () {
    var adultInfo = { minorsProtectionMode: false, ageGroup: { lowerAge: 18, upperAge: 99 } };
    return wrapWithFallback('@hms.core.account.minorsProtection', {
      supportMinorsMode: function () { return false; },
      getMinorsProtectionInfoSync: function () { return adultInfo; },
      getMinorsProtectionInfo: function () { return asyncResult(arguments, adultInfo); },
      verifyMinorsProtectionCredential: function () { return asyncResult(arguments, true); }
    });
  };

  // 6.12 @hms.core.scan.generateBarcode & @hms.core.scan.scanBarcode (PDD / Ctrip / Kuaishou)
  HMS_MODULES['core.scan.generateBarcode'] = function () {
    return wrapWithFallback('@hms.core.scan.generateBarcode', {
      ErrorCorrectionLevel: { LEVEL_L: 0, LEVEL_M: 1, LEVEL_Q: 2, LEVEL_H: 3 },
      createBarcode: function () {
        var imgMod = getOhosPolyfill('multimedia.image');
        return imgMod.createPixelMap(new ArrayBuffer(16), { size: { width: 2, height: 2 } });
      }
    });
  };

  HMS_MODULES['core.scan.scanBarcode'] = function () {
    return wrapWithFallback('@hms.core.scan.scanBarcode', {
      startScanForResult: function () { return asyncResult(arguments, { scanType: 11, originalValue: '' }); }
    });
  };

  // 6.13 @hms.telephony.voipCall (PDD)
  HMS_MODULES['telephony.voipCall'] = function () {
    return wrapWithFallback('@hms.telephony.voipCall', {
      VoipCallState: { VOIP_CALL_STATE_IDLE: 0, VOIP_CALL_STATE_INCOMING: 1, VOIP_CALL_STATE_ACTIVE: 2, VOIP_CALL_STATE_ANSWERED: 3, VOIP_CALL_STATE_DISCONNECTED: 4 },
      VoipCallType: { VOIP_CALL_VOICE: 0, VOIP_CALL_VIDEO: 1 },
      reportIncomingCall: function () { return asyncResult(arguments, 0); },
      reportCallStateChange: function () { return asyncResult(arguments, undefined); },
      reportCallAudioEventChange: function () { return asyncResult(arguments, undefined); },
      on: function () {},
      off: function () {}
    });
  };

  // 6.14 @hms.collaboration.harmonyShare (Kuaishou)
  HMS_MODULES['collaboration.harmonyShare'] = function () {
    return wrapWithFallback('@hms.collaboration.harmonyShare', {
      on: function () {},
      off: function () {},
      sendData: function () { return asyncResult(arguments, undefined); }
    });
  };

  // 6.15 @hms.security.dlpAntiPeep (Ctrip)
  HMS_MODULES['security.dlpAntiPeep'] = function () {
    return wrapWithFallback('@hms.security.dlpAntiPeep', {
      on: function () {},
      off: function () {},
      getDlpAntiPeepInfo: function () { return 0; }
    });
  };

  // 6.15b @hms.configuration (Douyin live room locale lookup)
  HMS_MODULES['configuration'] = function () {
    return wrapWithFallback('@hms.configuration', {
      getLocale: function () {
        return { language: 'zh', countryOrRegion: 'CN', script: 'Hans' };
      }
    });
  };

  // 5.29 @ohos.arkui.inspector (ArkUI layout/draw layout/draw observer!)
  OHOS_MODULES['arkui.inspector'] = function () {
    return wrapWithFallback('@ohos.arkui.inspector', {
      __hapsimWrappedInspector: true,
      createComponentObserver: function (id) {
        var obsListeners = Object.create(null);
        return {
          on: function (type, cb) {
            var k = String(type || '');
            if (!obsListeners[k]) obsListeners[k] = [];
            if (typeof cb === 'function') {
              obsListeners[k].push(cb);
              if (k === 'layout' || k === 'draw' || k === 'drawChildren') {
                setTimeout(function () {
                  if (!obsListeners[k] || obsListeners[k].indexOf(cb) === -1) return;
                  try { cb(); } catch (_) {}
                }, 50);
              }
            }
          },
          off: function (type, cb) {
            var k = String(type || '');
            if (!obsListeners[k]) return;
            if (typeof cb === 'function') {
              obsListeners[k] = obsListeners[k].filter(function (f) { return f !== cb; });
            } else {
              delete obsListeners[k];
            }
          }
        };
      },
      getFilteredInspectorTree: function () { return '{}'; },
      getFilteredInspectorTreeById: function () { return '{}'; }
    });
  };

  // 6.18 @hms.security.soter, @hms.ai.nlp.textProcessing, @hms.core.appgalleryservice.productViewManager (WeChat)
  HMS_MODULES['security.soter'] = function () {
    return wrapWithFallback('@hms.security.soter', {
      KeyType: { ECC_P256: 1, RSA_2048: 2 },
      AuthType: { FINGERPRINT: 1, FACE: 2 },
      generateAppSecureKey: function () { return asyncResult(arguments, new Uint8Array(32)); },
      generateAppSecureKeySync: function () { return new Uint8Array(32); },
      generateAuthKey: function () { return asyncResult(arguments, { keyAlias: 'hapsim_soter', keyPub: new Uint8Array(32) }); },
      hasAppSecureKeySync: function () { return false; },
      hasAuthKeySync: function () { return false; },
      deleteAuthKey: function () { return asyncResult(arguments, undefined); },
      signWithAuthKey: function () { return asyncResult(arguments, { raw: '', signature: '' }); }
    });
  };

  HMS_MODULES['ai.nlp.textProcessing'] = function () {
    return wrapWithFallback('@hms.ai.nlp.textProcessing', {
      EntityType: { DATETIME: 'dateTime', EMAIL: 'email', EXPRESS_NO: 'expressNo', FLIGHT_NO: 'flightNo', LOCATION: 'location', PHONE_NO: 'phoneNo', URL: 'url', VERIFICATION_CODE: 'verificationCode', IDENTITY_NO: 'identityNo' },
      init: function () { return Promise.resolve(true); },
      release: function () { return Promise.resolve(true); },
      getEntity: function () { return Promise.resolve([]); },
      getWordSegment: function () { return Promise.resolve([]); }
    });
  };

  HMS_MODULES['core.appgalleryservice.productViewManager'] = function () {
    return wrapWithFallback('@hms.core.appgalleryservice.productViewManager', {
      loadProduct: function () { return Promise.resolve(); }
    });
  };

  // 6.18b @hms.networkboost.netquality (Douyin OhosNetQuality noise cleanup)
  HMS_MODULES['networkboost.netquality'] = function () {
    return wrapWithFallback('@hms.networkboost.netquality', {
      on: function () {},
      off: function () {},
      reportQoe: function () {}
    });
  };

  // 6.19 @hms.core.appgalleryservice.moduleInstallManager (Meituan HMMrouterInterceptorTask!)
  HMS_MODULES['core.appgalleryservice.moduleInstallManager'] = function () {
    var listeners = Object.create(null);
    function ModuleInstallRequest() {
      this._modules = [];
    }
    ModuleInstallRequest.prototype.addModule = function (name) {
      if (typeof name === 'string' && name) this._modules.push(name);
      return 0; /* ReturnCode.SUCCESS */
    };
    function ModuleInstallProvider() {}
    ModuleInstallProvider.prototype.createModuleInstallRequest = function () {
      return new ModuleInstallRequest();
    };
    return wrapWithFallback('@hms.core.appgalleryservice.moduleInstallManager', {
      InstallStatus: { NOT_INSTALLED: 0, INSTALLED: 1 },
      ReturnCode: { SUCCESS: 0, MODULE_ALREADY_EXISTS: 1, MODULE_UNAVAILABLE: -1, INVALID_REQUEST: -2, NETWORK_ERROR: -3 },
      RequestErrorCode: { SUCCESS: 0, MODULE_ALREADY_EXISTS: 1, MODULE_UNAVAILABLE: -1, INVALID_REQUEST: -2, NETWORK_ERROR: -3 },
      TaskStatus: {
        TASK_UNFOUND: -2, TASK_ALREADY_EXISTS: -1, CREATE_TASK_FAILED: -3,
        TASK_CREATED: 0, DOWNLOADING: 1, DOWNLOAD_PAUSED: 2, DOWNLOAD_WAIT_WIFI: 3,
        DOWNLOAD_SUCCESSFUL: 4, DOWNLOAD_FAILED: 5, DOWNLOAD_TIMEOUT: 6,
        INSTALLING: 7, INSTALL_SUCCESSFUL: 8, INSTALL_FAILED: 9, INSTALL_TIMEOUT: 10, CANCELLED: 11
      },
      ModuleType: { ENTRY: 1, FEATURE: 2, SHARED: 3 },
      ModuleInstallProvider: ModuleInstallProvider,
      getInstalledModule: function (name) {
        return {
          moduleName: String(name || ''),
          installStatus: 1, /* InstallStatus.INSTALLED */
          moduleType: 2 /* FEATURE */
        };
      },
      fetchModules: function (req) {
        var mods = (req && Array.isArray(req._modules)) ? req._modules.slice() : [];
        return Promise.resolve({
          taskId: '1',
          taskStatus: 8, /* INSTALL_SUCCESSFUL */
          code: 0, /* RequestErrorCode.SUCCESS */
          desc: 'success',
          modules: mods,
          totalSize: 0,
          downloadedSize: 0
        });
      },
      cancelTask: function () { return 0; },
      showCellularDataConfirmation: function () { return 0; },
      on: function (type, cb) {
        var k = String(type || 'moduleInstallStatus');
        if (!listeners[k]) listeners[k] = [];
        if (typeof cb === 'function') {
          listeners[k].push(cb);
          Promise.resolve().then(function () {
            try {
              cb({
                taskId: '1',
                taskStatus: 8, /* INSTALL_SUCCESSFUL */
                code: 0,
                desc: 'success',
                installedModules: [],
                totalSize: 0,
                downloadedSize: 0
              });
            } catch (_) {}
          });
        }
      },
      off: function (type, cb) {
        var k = String(type || 'moduleInstallStatus');
        if (!listeners[k]) return;
        if (typeof cb === 'function') {
          listeners[k] = listeners[k].filter(function (f) { return f !== cb; });
        } else {
          delete listeners[k];
        }
      }
    });
  };

  // 6.20 Standalone HMS Kit Parity (100% pure open-source implementations covering all 11 major commercial HAPs)
  function makeExtensionAbilityClass(name) {
    function ExtAbility() { this.context = {}; }
    ExtAbility.prototype.onCreate = function () {};
    ExtAbility.prototype.onDestroy = function () {};
    ExtAbility.prototype.onReceiveMessage = function () {};
    ExtAbility.displayName = name;
    return ExtAbility;
  }

  function makeDummyArkUIComponent(name) {
    function Comp() {
      var self = Object.create(Comp.prototype);
      return new Proxy(self, {
        get: function (t, p) {
          if (p in t) return t[p];
          if (p === 'then' || typeof p === 'symbol') return undefined;
          return function () { return self; };
        }
      });
    }
    Comp.create = function () {
      try { if (typeof Column !== 'undefined' && Column && typeof Column.create === 'function') Column.create(); } catch (_) {}
    };
    Comp.pop = function () {
      try { if (typeof Column !== 'undefined' && Column && typeof Column.pop === 'function') Column.pop(); } catch (_) {}
    };
    Comp.width = function () { return Comp; };
    Comp.height = function () { return Comp; };
    Comp.displayName = name;
    return Comp;
  }

  HMS_MODULES['core.iap'] = function () {
    return wrapWithFallback('@hms.core.iap', {
      ProductType: { CONSUMABLE: 0, NONCONSUMABLE: 1, AUTORENEWABLE: 2, NONRENEWABLE: 3 },
      PurchaseQueryType: { ALL: 0, UNFINISHED: 1, CURRENT_ENTITLEMENT: 2 },
      queryEnvironmentStatus: function () { return Promise.resolve(); },
      queryProducts: function () { return Promise.resolve([]); },
      queryPurchases: function () { return Promise.resolve({ purchaseDataList: [], continuationToken: '' }); },
      createPurchase: function () { return Promise.reject({ code: 1001860001, message: 'Purchase cancelled' }); },
      finishPurchase: function () { return Promise.resolve(); }
    });
  };

  HMS_MODULES['core.liveview.liveViewManager'] = function () {
    return wrapWithFallback('@hms.core.liveview.liveViewManager', {
      isLiveViewEnabled: function () { return Promise.resolve(false); },
      isLiveViewEnabledSync: function () { return false; },
      startLiveView: function () { return Promise.resolve({ code: 0, message: 'ok' }); },
      updateLiveView: function () { return Promise.resolve({ code: 0, message: 'ok' }); },
      stopLiveView: function () { return Promise.resolve({ code: 0, message: 'ok' }); },
      getActiveLiveView: function () { return Promise.resolve([]); }
    });
  };
  HMS_MODULES['core.liveview.LiveViewCardExtensionAbility'] = function () {
    return makeExtensionAbilityClass('LiveViewCardExtensionAbility');
  };
  HMS_MODULES['core.liveview.LiveViewLockScreenExtensionAbility'] = function () {
    return makeExtensionAbilityClass('LiveViewLockScreenExtensionAbility');
  };

  HMS_MODULES['core.appgalleryservice.updateManager'] = function () {
    return wrapWithFallback('@hms.core.appgalleryservice.updateManager', {
      UpdateResultCode: { NO_UPDATE: 0, HAS_UPDATE: 1 },
      checkAppUpdate: function () { return Promise.resolve({ updateAvailable: 0 }); },
      showUpdateDialog: function () { return Promise.resolve(0); }
    });
  };

  HMS_MODULES['core.appgalleryservice.commentManager'] = function () {
    return wrapWithFallback('@hms.core.appgalleryservice.commentManager', {
      showCommentDialog: function () { return Promise.resolve(); }
    });
  };

  HMS_MODULES['core.atomicserviceComponent.atomicservice'] = function () {
    return wrapWithFallback('@hms.core.atomicserviceComponent.atomicservice', {
      AtomicServiceNavigation: makeDummyArkUIComponent('AtomicServiceNavigation'),
      AtomicServiceTabs: makeDummyArkUIComponent('AtomicServiceTabs'),
      AtomicServiceWeb: makeDummyArkUIComponent('AtomicServiceWeb'),
      AtomicServiceSearch: makeDummyArkUIComponent('AtomicServiceSearch')
    });
  };

  HMS_MODULES['core.scan.customScan'] = function () {
    var flashOn = false;
    var zoomVal = 1.0;
    return wrapWithFallback('@hms.core.scan.customScan', {
      init: function () {},
      start: function () { return asyncResult(arguments, []); },
      stop: function () { return asyncResult(arguments, undefined); },
      release: function () { return asyncResult(arguments, undefined); },
      rescan: function () {},
      getFlashLightStatus: function () { return flashOn; },
      openFlashLight: function () { flashOn = true; },
      closeFlashLight: function () { flashOn = false; },
      setZoom: function (z) { zoomVal = Number(z) || 1.0; },
      getZoom: function () { return zoomVal; },
      setFocusPoint: function () {},
      resetFocus: function () {}
    });
  };

  HMS_MODULES['core.scan.detectBarcode'] = function () {
    return wrapWithFallback('@hms.core.scan.detectBarcode', {
      decode: function () { return asyncResult(arguments, []); },
      decodeImage: function () { return asyncResult(arguments, { scanResults: [], zoomValue: 1.0 }); }
    });
  };

  HMS_MODULES['core.map.mapCommon'] = function () {
    return wrapWithFallback('@hms.core.map.mapCommon', {
      MapType: { NONE: 0, STANDARD: 1, TERRAIN: 2 },
      CoordinateType: { WGS84: 0, GCJ02: 1 },
      MapLoadStatus: { LOAD_SUCCESS: 0, LOAD_FAIL: 1 },
      MyLocationType: { LOCATION_TYPE_SHOW: 0, LOCATION_TYPE_LOCATE: 1, LOCATION_TYPE_FOLLOW: 2 },
      DayNightMode: { AUTO: 0, DAY: 1, NIGHT: 2 }
    });
  };

  HMS_MODULES['core.map.map'] = function () {
    function MapComponentController() {}
    MapComponentController.prototype.on = function () {};
    MapComponentController.prototype.off = function () {};
    MapComponentController.prototype.moveCamera = function () {};
    MapComponentController.prototype.animateCamera = function () {};
    MapComponentController.prototype.setMyLocationEnabled = function () {};
    MapComponentController.prototype.setMyLocationControlsEnabled = function () {};
    MapComponentController.prototype.addMarker = function () { return Promise.resolve({}); };
    MapComponentController.prototype.clear = function () {};
    return wrapWithFallback('@hms.core.map.map', {
      MapComponent: makeDummyArkUIComponent('MapComponent'),
      MapComponentController: MapComponentController,
      newCameraPosition: function (pos) { return pos || {}; },
      newLatLng: function (ll) { return ll || { latitude: 39.9042, longitude: 116.4074 }; }
    });
  };

  HMS_MODULES['core.map.navi'] = function () {
    return wrapWithFallback('@hms.core.map.navi', {
      getDrivingRoutes: function () { return Promise.resolve({ routes: [] }); },
      getWalkingRoutes: function () { return Promise.resolve({ routes: [] }); },
      getCyclingRoutes: function () { return Promise.resolve({ routes: [] }); },
      testDrivingRoutes: function () { return Promise.resolve({ routes: [] }); }
    });
  };

  HMS_MODULES['core.map.sceneMap'] = function () {
    return wrapWithFallback('@hms.core.map.sceneMap', {
      chooseLocation: function () {
        return Promise.resolve({ location: { latitude: 39.9042, longitude: 116.4074 }, name: 'Beijing', address: 'Beijing, China' });
      },
      selectDistrict: function () { return Promise.resolve({ name: 'Beijing', adcode: '110000' }); },
      queryLocation: function () { return Promise.resolve(); }
    });
  };

  HMS_MODULES['core.map.site'] = function () {
    return wrapWithFallback('@hms.core.map.site', {
      searchByText: function () { return Promise.resolve({ sites: [] }); },
      nearbySearch: function () { return Promise.resolve({ sites: [] }); },
      reverseGeocode: function () { return Promise.resolve({ formatAddress: 'Beijing, China', addressComponent: { countryName: 'China', adminLevel1: 'Beijing', city: { cityName: 'Beijing' } } }); },
      geocode: function () { return Promise.resolve({ sites: [] }); },
      getSiteDetail: function () { return Promise.resolve({ site: {} }); },
      queryAutoComplete: function () { return Promise.resolve({ sites: [] }); }
    });
  };

  HMS_MODULES['core.map.staticMap'] = function () {
    return wrapWithFallback('@hms.core.map.staticMap', {
      getMapImage: function () { return Promise.resolve({}); }
    });
  };

  HMS_MODULES['mapservice.kit'] = function () {
    return wrapWithFallback('@hms.mapservice.kit', {
      map: HMS_MODULES['core.map.map'](),
      mapCommon: HMS_MODULES['core.map.mapCommon'](),
      navi: HMS_MODULES['core.map.navi'](),
      sceneMap: HMS_MODULES['core.map.sceneMap'](),
      site: HMS_MODULES['core.map.site'](),
      staticMap: HMS_MODULES['core.map.staticMap']()
    });
  };

  HMS_MODULES['core.payment.paymentService'] = function () {
    return wrapWithFallback('@hms.core.payment.paymentService', {
      requestPayment: function () { return Promise.reject({ code: 1001930001, message: 'Payment cancelled' }); },
      requestContract: function () { return Promise.reject({ code: 1001930001, message: 'Contract cancelled' }); }
    });
  };

  HMS_MODULES['core.push.RemoteNotificationExtensionAbility'] = function () {
    return makeExtensionAbilityClass('RemoteNotificationExtensionAbility');
  };

  HMS_MODULES['ai.CardRecognition'] = function () {
    return wrapWithFallback('@hms.ai.CardRecognition', {
      CardType: { CARD_ID: 0, CARD_BANK: 1, CARD_PASSPORT: 2, CARD_DRIVER_LICENSE: 3, CARD_VEHICLE_LICENSE: 4 },
      CardSide: { FRONT: 0, BACK: 1, DEFAULT: 2 },
      CardRecognition: makeDummyArkUIComponent('CardRecognition')
    });
  };

  HMS_MODULES['ai.DocumentScanner'] = function () {
    return wrapWithFallback('@hms.ai.DocumentScanner', {
      EditTabs: { CROP: 0, ROTATE: 1, FILTER: 2 },
      SaveOption: { IMAGE: 0, PDF: 1 },
      FilterId: { ORIGINAL: 0, GRAY: 1, BLACK_WHITE: 2 },
      ShootingMode: { MANUAL: 0, AUTO: 1 },
      DocumentScanner: makeDummyArkUIComponent('DocumentScanner')
    });
  };

  HMS_MODULES['ai.face.faceDetector'] = function () {
    return wrapWithFallback('@hms.ai.face.faceDetector', {
      init: function () { return Promise.resolve(true); },
      release: function () { return Promise.resolve(); },
      detect: function () { return Promise.resolve([]); }
    });
  };

  HMS_MODULES['ai.face.faceComparator'] = function () {
    return wrapWithFallback('@hms.ai.face.faceComparator', {
      init: function () { return Promise.resolve(true); },
      release: function () { return Promise.resolve(); },
      compareFaces: function () { return Promise.resolve({ similarity: 0.0, isSamePerson: false }); }
    });
  };

  HMS_MODULES['ai.insightIntent'] = function () {
    function InsightIntentExecutor() { this.context = {}; }
    InsightIntentExecutor.prototype.onExecuteInUIAbilityForegroundMode = function () { return Promise.resolve({ code: 0 }); };
    InsightIntentExecutor.prototype.onExecuteInUIAbilityBackgroundMode = function () { return Promise.resolve({ code: 0 }); };
    return wrapWithFallback('@hms.ai.insightIntent', {
      ExecuteMode: { UI_ABILITY_FOREGROUND: 0, UI_ABILITY_BACKGROUND: 1, UI_EXTENSION_ABILITY: 2, SERVICE_EXTENSION_ABILITY: 3 },
      InsightIntentExecutor: InsightIntentExecutor,
      execute: function () { return Promise.resolve({ code: 0, result: {} }); }
    });
  };

  HMS_MODULES['ai.speechRecognizer'] = function () {
    function SpeechRecognitionEngine() {}
    SpeechRecognitionEngine.prototype.setListener = function () {};
    SpeechRecognitionEngine.prototype.startListening = function () {};
    SpeechRecognitionEngine.prototype.writeAudio = function () {};
    SpeechRecognitionEngine.prototype.finish = function () {};
    SpeechRecognitionEngine.prototype.cancel = function () {};
    SpeechRecognitionEngine.prototype.shutdown = function () {};
    SpeechRecognitionEngine.prototype.isBusy = function () { return false; };
    return wrapWithFallback('@hms.ai.speechRecognizer', {
      createEngine: function () { return asyncResult(arguments, new SpeechRecognitionEngine()); }
    });
  };

  HMS_MODULES['ai.textToSpeech'] = function () {
    function TextToSpeechEngine() {}
    TextToSpeechEngine.prototype.setListener = function () {};
    TextToSpeechEngine.prototype.speak = function () {};
    TextToSpeechEngine.prototype.stop = function () {};
    TextToSpeechEngine.prototype.shutdown = function () {};
    TextToSpeechEngine.prototype.isBusy = function () { return false; };
    TextToSpeechEngine.prototype.listVoices = function () { return asyncResult(arguments, []); };
    return wrapWithFallback('@hms.ai.textToSpeech', {
      createEngine: function () { return asyncResult(arguments, new TextToSpeechEngine()); }
    });
  };

  HMS_MODULES['carService.navigationInfoMgr'] = function () {
    var navCtrl = {
      updateNavigationStatus: function () {},
      updateNavigationInfo: function () {},
      registerSystemNavigationListener: function () {},
      unregisterSystemNavigationListener: function () {}
    };
    return wrapWithFallback('@hms.carService.navigationInfoMgr', {
      NavigationStatus: { IDLE: 0, NAVIGATING: 1 },
      getNavigationController: function () { return navCtrl; }
    });
  };

  HMS_MODULES['carService.smartMobilityCommon'] = function () {
    return wrapWithFallback('@hms.carService.smartMobilityCommon', {
      SmartMobilityType: { CAR_HOP: 0, HICAR: 1 },
      getSmartMobilityAwareness: function () {
        return {
          on: function () {},
          off: function () {},
          getSmartMobilityStatus: function () { return { status: 0 }; }
        };
      }
    });
  };

  HMS_MODULES['fast.mathPrediction'] = function () {
    return wrapWithFallback('@hms.fast.mathPrediction', {
      predict: function () { return Promise.resolve({ results: [] }); }
    });
  };

  HMS_MODULES['filemanagement.filepreview'] = function () {
    return wrapWithFallback('@hms.filemanagement.filepreview', {
      canPreview: function () { return Promise.resolve(false); },
      openPreview: function () { return Promise.resolve(); },
      closePreview: function () { return Promise.resolve(); },
      hasDisplayed: function () { return Promise.resolve(false); },
      loadData: function () { return Promise.resolve(); }
    });
  };

  HMS_MODULES['networkboost.handover'] = function () {
    return wrapWithFallback('@hms.networkboost.handover', {
      HandoverMode: { DELEGATION: 0, DISCRETION: 1 },
      on: function () {},
      off: function () {},
      setHandoverMode: function () {}
    });
  };

  HMS_MODULES['networkboost.netBoost'] = function () {
    return wrapWithFallback('@hms.networkboost.netBoost', {
      on: function () {},
      off: function () {},
      reportSceneDesc: function () {}
    });
  };

  HMS_MODULES['officeservice.PdfView'] = function () {
    function PdfController() {}
    PdfController.prototype.loadDocument = function () { return Promise.resolve(0); };
    PdfController.prototype.releaseDocument = function () {};
    PdfController.prototype.getPageCount = function () { return 0; };
    return wrapWithFallback('@hms.officeservice.PdfView', {
      PdfView: makeDummyArkUIComponent('PdfView'),
      PdfController: PdfController
    });
  };

  HMS_MODULES['officeservice.pdfservice'] = function () {
    function PdfDocument() {}
    PdfDocument.prototype.loadDocument = function () { return Promise.resolve(0); };
    PdfDocument.prototype.getPageCount = function () { return 0; };
    PdfDocument.prototype.releaseDocument = function () {};
    return wrapWithFallback('@hms.officeservice.pdfservice', {
      ParseResult: { PARSE_SUCCESS: 0, PARSE_ERROR_FILE: 1 },
      PdfLoadResult: { LOAD_SUCCESS: 0, LOAD_FAILED: 1 },
      PdfDocument: PdfDocument
    });
  };

  HMS_MODULES['security.ifaa'] = function () {
    return wrapWithFallback('@hms.security.ifaa', {
      AuthType: { FINGERPRINT: 1, FACE: 4 },
      getAnonymousId: function () { return Promise.resolve('hapsim_ifaa_anon_id'); },
      preAuth: function () { return Promise.resolve(new Uint8Array(32)); },
      auth: function () { return Promise.resolve(new Uint8Array(32)); },
      queryStatus: function () { return Promise.resolve(false); }
    });
  };

  HMS_MODULES['security.securityAudit'] = function () {
    return wrapWithFallback('@hms.security.securityAudit', {
      AuthEvent: { FILE_ACCESS: 1, CLIPBOARD: 2 },
      startAudit: function () { return Promise.resolve(); },
      stopAudit: function () { return Promise.resolve(); },
      newAuditEvent: function () {}
    });
  };

  // Global web-compat navigator object (required by Web-ported SDKs such as Ctrip @ctcommon/ctaccountsdk
  // which checks `/iPhone|iPad|iPod|Android/i.test(window.navigator.userAgent)`!)
  (function installNavigatorCompat() {
    var ua = 'Mozilla/5.0 (Phone; OpenHarmony 5.1) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/114.0.0.0 Safari/537.36 ArkWeb/4.1.6.1 Mobile';
    var navObj = {
      userAgent: ua,
      appName: 'Netscape',
      appVersion: '5.0 (Phone; OpenHarmony 5.1)',
      platform: 'OpenHarmony',
      vendor: 'Huawei',
      language: 'zh-CN',
      languages: ['zh-CN', 'zh'],
      onLine: true,
      cookieEnabled: true,
      hardwareConcurrency: 8,
      deviceMemory: 8,
      maxTouchPoints: 10
    };
    try {
      if (!G.navigator || typeof G.navigator !== 'object') {
        G.navigator = navObj;
      } else if (!G.navigator.userAgent) {
        G.navigator.userAgent = ua;
      }
      if (!G.window || typeof G.window !== 'object') {
        G.window = G;
      }
      if (!G.window.navigator) {
        G.window.navigator = G.navigator;
      } else if (!G.window.navigator.userAgent) {
        G.window.navigator.userAgent = ua;
      }
      if (!G.self || typeof G.self !== 'object') {
        G.self = G;
      }
      if (!G.self.navigator) {
        G.self.navigator = G.navigator;
      } else if (!G.self.navigator.userAgent) {
        G.self.navigator.userAgent = ua;
      }
    } catch (_) {}
  })();

  // Atomics compatibility shim for SendableTypedArray (ArkTS collections.Int32Array / Uint32Array):
  // Previewer's older ArkRuntime Atomics.* rejects SendableTypedArray with "The O is not a TypedArray."
  // (blocking Xiaohongshu @xhs/eval_sdk Interpreter.currentSnap across all instrumented functions!).
  (function installSendableAtomicsCompat() {
    var A = G.Atomics;
    if (!A || A.__hapsimWrapped) return;
    function isSendableTa(o) {
      return o !== null && typeof o === 'object' && typeof o.length === 'number';
    }
    function readEl(ta, idx) {
      var v = ta[idx];
      if (v === undefined && typeof ta.at === 'function') v = ta.at(idx);
      return Number(v) || 0;
    }
    function writeEl(ta, idx, val) {
      var n = val | 0;
      try { ta[idx] = n; } catch (_) {}
      return n;
    }
    function wrapOp(name, fallbackFn) {
      var orig = A[name];
      if (typeof orig !== 'function') return;
      try {
        A[name] = function (ta) {
          try {
            return orig.apply(A, arguments);
          } catch (e) {
            if (isSendableTa(ta)) {
              return fallbackFn.apply(null, arguments);
            }
            throw e;
          }
        };
      } catch (_) {}
    }
    wrapOp('load', function (ta, i) { return readEl(ta, i); });
    wrapOp('store', function (ta, i, v) { return writeEl(ta, i, v); });
    wrapOp('add', function (ta, i, v) { var old = readEl(ta, i); writeEl(ta, i, old + (v | 0)); return old; });
    wrapOp('sub', function (ta, i, v) { var old = readEl(ta, i); writeEl(ta, i, old - (v | 0)); return old; });
    wrapOp('and', function (ta, i, v) { var old = readEl(ta, i); writeEl(ta, i, old & (v | 0)); return old; });
    wrapOp('or', function (ta, i, v) { var old = readEl(ta, i); writeEl(ta, i, old | (v | 0)); return old; });
    wrapOp('xor', function (ta, i, v) { var old = readEl(ta, i); writeEl(ta, i, old ^ (v | 0)); return old; });
    wrapOp('exchange', function (ta, i, v) { var old = readEl(ta, i); writeEl(ta, i, v); return old; });
    wrapOp('compareExchange', function (ta, i, expected, repl) {
      var old = readEl(ta, i);
      if (old === (expected | 0)) writeEl(ta, i, repl);
      return old;
    });
    try { A.__hapsimWrapped = true; } catch (_) {}
  })();

  // Safe unicode RegExp compatibility shim: newer HarmonyOS 6.0 / API 21 apps (e.g. WeChat lib_weui
  // RegexPattern) may pass Unicode 15.1 / 'v' flag patterns rejected by Previewer's older ICU/ArkJS.
  // Only falls back when native RegExp throws SyntaxError on unicode patterns.
  (function installSafeRegExp() {
    var OrigRegExp = G.RegExp;
    if (typeof OrigRegExp !== 'function' || OrigRegExp.__hapsimWrapped) return;
    function SafeRegExp(pattern, flags) {
      try {
        if (this instanceof SafeRegExp) {
          return new OrigRegExp(pattern, flags);
        }
        return OrigRegExp(pattern, flags);
      } catch (e) {
        if (e && e.name === 'SyntaxError') {
          var f = flags !== undefined ? String(flags).replace(/[uv]/g, '') : '';
          try {
            return new OrigRegExp(pattern, f);
          } catch (_) {
            logMissing('RegExp.unicode', String(pattern).slice(0, 64));
            return new OrigRegExp('(?:)', f);
          }
        }
        throw e;
      }
    }
    try {
      SafeRegExp.prototype = OrigRegExp.prototype;
      SafeRegExp.__hapsimWrapped = true;
      Object.setPrototypeOf(SafeRegExp, OrigRegExp);
      G.RegExp = SafeRegExp;
    } catch (_) {}
  })();

  (function installUnitConverters() {
    try {
      var dpr = (CFG.density || 480) / 160;
      if (typeof G.px2vp !== 'function') G.px2vp = function (v) { return Number(v) / dpr; };
      if (typeof G.vp2px !== 'function') G.vp2px = function (v) { return Number(v) * dpr; };
      if (typeof G.fp2px !== 'function') G.fp2px = function (v) { return Number(v) * dpr; };
      if (typeof G.px2fp !== 'function') G.px2fp = function (v) { return Number(v) / dpr; };
      if (typeof G.lpx2px !== 'function') G.lpx2px = function (v) { return Number(v) * (CFG.width / 720); };
      if (typeof G.px2lpx !== 'function') G.px2lpx = function (v) { return Number(v) * (720 / CFG.width); };
    } catch (_) {}
  })();

  // Safe Intl.Collator / Intl.Locale / String.prototype.localeCompare compatibility shim:
  // Commercial SDKs (e.g. XHS turingantifraud_face/e.js:157) pass HarmonyOS-specific or probe
  // collation options rejected by Previewer's ICU with `RangeError: invalid collation`.
  (function installSafeIntlCollator() {
    var I = G.Intl;
    if (!I || typeof I !== 'object') return;
    function sanitizeLocaleArg(loc) {
      if (typeof loc === 'string') {
        return loc.replace(/-u-co-[a-z0-9]+/gi, '').replace(/-co-[a-z0-9]+/gi, '');
      }
      if (Array.isArray(loc)) {
        return loc.map(sanitizeLocaleArg);
      }
      return loc;
    }
    function sanitizeOpts(opts) {
      if (!opts || typeof opts !== 'object') return opts;
      var copy = Object.assign({}, opts);
      delete copy.collation;
      return copy;
    }
    function makeFallbackCollator(loc) {
      return {
        compare: function (a, b) {
          var sa = String(a == null ? '' : a), sb = String(b == null ? '' : b);
          return sa < sb ? -1 : (sa > sb ? 1 : 0);
        },
        resolvedOptions: function () {
          return {
            locale: typeof loc === 'string' ? loc : 'zh-CN',
            usage: 'sort',
            sensitivity: 'variant',
            ignorePunctuation: false,
            collation: 'default',
            numeric: false,
            caseFirst: 'false'
          };
        }
      };
    }
    if (typeof I.Collator === 'function' && !I.Collator.__hapsimWrapped) {
      var OrigCollator = I.Collator;
      function SafeCollator(locales, options) {
        try {
          return new OrigCollator(locales, options);
        } catch (_) {
          try { return new OrigCollator(sanitizeLocaleArg(locales), sanitizeOpts(options)); } catch (__) {}
          try { return new OrigCollator('zh-CN'); } catch (___) {}
          return makeFallbackCollator(locales);
        }
      }
      try {
        SafeCollator.prototype = OrigCollator.prototype;
        SafeCollator.supportedLocalesOf = function (locales, options) {
          try { return OrigCollator.supportedLocalesOf(locales, options); } catch (_) {
            try { return OrigCollator.supportedLocalesOf(sanitizeLocaleArg(locales), sanitizeOpts(options)); } catch (__) { return ['zh-CN']; }
          }
        };
        SafeCollator.__hapsimWrapped = true;
        I.Collator = SafeCollator;
      } catch (_) {}
    }
    if (typeof I.Locale === 'function' && !I.Locale.__hapsimWrapped) {
      var OrigLocale = I.Locale;
      function SafeLocale(tag, options) {
        try {
          return new OrigLocale(tag, options);
        } catch (_) {
          try { return new OrigLocale(sanitizeLocaleArg(tag), sanitizeOpts(options)); } catch (__) {}
          try { return new OrigLocale('zh-CN'); } catch (___) {}
          return { baseName: 'zh-CN', language: 'zh', region: 'CN', toString: function () { return 'zh-CN'; } };
        }
      }
      try {
        SafeLocale.prototype = OrigLocale.prototype;
        SafeLocale.__hapsimWrapped = true;
        I.Locale = SafeLocale;
      } catch (_) {}
    }
    if (typeof String.prototype.localeCompare === 'function' && !String.prototype.localeCompare.__hapsimWrapped) {
      var origLC = String.prototype.localeCompare;
      var safeLC = function (compareString, locales, options) {
        var a = String(this);
        var b = String(compareString == null ? '' : compareString);
        // Fast ASCII path avoids ICU collation lookups for common header/key comparisons
        if (locales === undefined && options === undefined && !/[^\x00-\x7F]/.test(a) && !/[^\x00-\x7F]/.test(b)) {
          return a < b ? -1 : (a > b ? 1 : 0);
        }
        try {
          return origLC.call(a, b, locales, options);
        } catch (_) {
          // OHOS 6.0 + open-source ICU 72.1 may throw plain Error("invalid collation") (not RangeError!)
          // Always gracefully degrade instead of rethrowing (fixes XHS @xhs/network RequestBody.ts!).
          try { return origLC.call(a, b, sanitizeLocaleArg(locales), sanitizeOpts(options)); } catch (__) {}
          return a < b ? -1 : (a > b ? 1 : 0);
        }
      };
      try {
        safeLC.__hapsimWrapped = true;
        String.prototype.localeCompare = safeLC;
      } catch (_) {}
    }
  })();

  // =========================================================================
  // 7. Module Cache & Dispatcher + Global Hook Installation
  // =========================================================================
  var ohosCache = Object.create(null);
  var hmsCache = Object.create(null);

  function getOhosPolyfill(cleanName, baseNativeOrMock) {
    if (!Object.prototype.hasOwnProperty.call(OHOS_MODULES, cleanName)) return undefined;
    if (!ohosCache[cleanName]) {
      var built = OHOS_MODULES[cleanName]();
      if (baseNativeOrMock && typeof baseNativeOrMock === 'object' && built && typeof built === 'object') {
        // Merge any extra enums/exports from Previewer's jsMockSystemPlugin that we didn't redefine
        var bkeys = Object.keys(baseNativeOrMock);
        for (var i = 0; i < bkeys.length; i++) {
          var bk = bkeys[i];
          if (!Object.prototype.hasOwnProperty.call(built, bk)) {
            try {
              Object.defineProperty(built, bk, {
                value: baseNativeOrMock[bk],
                writable: true,
                enumerable: true,
                configurable: true
              });
            } catch (_) {}
          }
        }
      }
      ohosCache[cleanName] = built;
    }
    recordHit('@ohos.' + cleanName);
    return ohosCache[cleanName];
  }

  function getHmsPolyfill(cleanName) {
    if (!Object.prototype.hasOwnProperty.call(HMS_MODULES, cleanName)) return undefined;
    if (!hmsCache[cleanName]) {
      hmsCache[cleanName] = HMS_MODULES[cleanName]();
    }
    recordHit('@hms.' + cleanName);
    return hmsCache[cleanName];
  }

  function makeFallbackModuleObject(modName) {
    return Object.create(createSafeProxy(modName, 0));
  }

  function patchAdvancedDialogModule(nativeMod) {
    function StubDialog() {}
    var extras = {
      TipsDialog: StubDialog,
      SelectDialog: StubDialog,
      ConfirmDialog: StubDialog,
      AlertDialog: StubDialog,
      LoadingDialog: StubDialog,
      CustomContentDialog: StubDialog,
      PopoverDialog: StubDialog
    };
    if (!nativeMod || typeof nativeMod !== 'object') {
      return wrapWithFallback('@ohos.arkui.advanced.Dialog', extras);
    }
    var ks = Object.keys(extras);
    for (var i = 0; i < ks.length; i++) {
      var k = ks[i];
      if (!Object.prototype.hasOwnProperty.call(nativeMod, k)) {
        try {
          Object.defineProperty(nativeMod, k, {
            value: extras[k], writable: true, enumerable: true, configurable: true
          });
        } catch (_) {}
      }
    }
    return nativeMod;
  }

  // Context / ApplicationContext sandbox path & ResourceManager patching
  // Fixes Previewer's empty `filesDir`/`cacheDir` (causing Meituan CIPStorage/MMKV crash on Agree!)
  // and missing `applicationContext.resourceManager` (causing PDD PddAppBuildInfo.ts:18 156x errors!).
  var DEFAULT_CONTEXT_DIRS = {
    filesDir: '/data/storage/el2/base/files',
    cacheDir: '/data/storage/el2/base/cache',
    preferencesDir: '/data/storage/el2/base/preferences',
    databaseDir: '/data/storage/el2/base/database',
    tempDir: '/data/storage/el2/base/temp',
    distributedFilesDir: '/data/storage/el2/distributedfiles',
    bundleCodeDir: '/data/storage/el1/bundle',
    cloudFileDir: '/data/storage/el2/cloud',
    resourceDir: '/data/storage/el1/bundle/' + ((CFG && CFG.bundle && CFG.bundle.moduleName) || 'entry') + '/resources/resfile'
  };

  function readRawFileBytes(relPath) {
    var st = getHapsimStorage();
    if (st && typeof st.readRawFileSync === 'function') {
      var p = String(relPath || '');
      var cands = [p];
      if (p.indexOf('rawfile/') === 0) cands.push(p.slice(8));
      else if (p.indexOf('/rawfile/') === 0) cands.push(p.slice(9));
      for (var i = 0; i < cands.length; i++) {
        try {
          var ab = st.readRawFileSync(cands[i]);
          if (ab instanceof ArrayBuffer) return new Uint8Array(ab);
          if (ArrayBuffer.isView(ab)) return new Uint8Array(ab.buffer, ab.byteOffset, ab.byteLength);
        } catch (_) {}
      }
    }
    return null;
  }

  function fallbackAppLabel() {
    var b = CFG && CFG.bundle;
    if (b) {
      if (b.displayName && String(b.displayName).indexOf('$string:') !== 0) return String(b.displayName);
      if (b.bundleName) return String(b.bundleName);
    }
    return 'App';
  }

  function isZeroResQuery(arg) {
    if (arg === 0) return true;
    if (arg && typeof arg === 'object' && arg.id === 0) {
      if (!Array.isArray(arg.params) || arg.params.length === 0) return true;
    }
    return false;
  }

  // Validate HarmonyOS resource IDs & Resource objects:
  // NOTE: Custom high-bit package IDs such as Kuaishou 0x85xxxxxx (e.g. 0x850016e7 = -2063591705)
  // are negative signed int32 numbers in JS/ArkTS and MUST be accepted (converted via >>> 0),
  // and dynamic `$r('app.string.xxx')` objects carry `{ id: -1, params: ['app.string.xxx'] }`.
  function isInvalidResId(arg) {
    if (arg === 0 || arg === null || arg === undefined || arg === '') return true;
    if (typeof arg === 'number') {
      if (isNaN(arg) || !isFinite(arg)) return true;
      var u = arg >>> 0;
      return u === 0 || u === 0xFFFFFFFF;
    }
    if (typeof arg === 'object' && arg !== null) {
      if (typeof arg.id === 'number' && isFinite(arg.id)) {
        var uid = arg.id >>> 0;
        if (uid !== 0 && uid !== 0xFFFFFFFF) return false;
      }
      if (Array.isArray(arg.params) && arg.params.length > 0 &&
          typeof arg.params[0] === 'string' && arg.params[0].length > 0) {
        return false;
      }
      return true;
    }
    return false;
  }

  function normalizeResArgForNative(arg) {
    if (typeof arg === 'number' && arg < 0) return arg >>> 0;
    if (arg && typeof arg === 'object' && typeof arg.id === 'number' && arg.id < -1) {
      return {
        id: arg.id >>> 0,
        type: arg.type,
        params: arg.params,
        bundleName: arg.bundleName,
        moduleName: arg.moduleName
      };
    }
    return arg;
  }

  function formatResString(str, arg0, callArgs, startIdx) {
    if (typeof str !== 'string' || str.indexOf('%') < 0) return str;
    var fmtArgs = [];
    if (callArgs && callArgs.length > startIdx) {
      for (var i = startIdx; i < callArgs.length; i++) {
        if (typeof callArgs[i] === 'function' && i === callArgs.length - 1) break;
        fmtArgs.push(callArgs[i]);
      }
    }
    if (fmtArgs.length === 0 && arg0 && typeof arg0 === 'object' && Array.isArray(arg0.params)) {
      if (arg0.id === -1) {
        for (var j = 1; j < arg0.params.length; j++) fmtArgs.push(arg0.params[j]);
      } else {
        for (var k = 0; k < arg0.params.length; k++) fmtArgs.push(arg0.params[k]);
      }
    }
    if (fmtArgs.length === 0) return str;
    var autoIdx = 0;
    return str.replace(/%(?:(\d+)\$)?(?:l)?([sdifuxX%])/g, function (m, pos, spec) {
      if (spec === '%') return '%';
      var idx = pos ? (parseInt(pos, 10) - 1) : (autoIdx++);
      if (idx < 0 || idx >= fmtArgs.length) return m;
      var val = fmtArgs[idx];
      if (spec === 'd' || spec === 'i' || spec === 'u') {
        var n = Number(val);
        return isNaN(n) ? String(val) : String(Math.trunc(n));
      }
      if (spec === 'f') {
        var f = Number(val);
        return isNaN(f) ? String(val) : String(f);
      }
      if (spec === 'x' || spec === 'X') {
        var xn = Number(val);
        if (isNaN(xn)) return String(val);
        var hx = (xn >>> 0).toString(16);
        return spec === 'X' ? hx.toUpperCase() : hx;
      }
      return val === undefined || val === null ? '' : String(val);
    });
  }

  function detectMediaMime(bytes) {
    if (!bytes || bytes.length < 4) return 'image/png';
    if (bytes[0] === 0x89 && bytes[1] === 0x50 && bytes[2] === 0x4E && bytes[3] === 0x47) return 'image/png';
    if (bytes[0] === 0xFF && bytes[1] === 0xD8) return 'image/jpeg';
    if (bytes[0] === 0x47 && bytes[1] === 0x49 && bytes[2] === 0x46 && bytes[3] === 0x38) return 'image/gif';
    if (bytes[0] === 0x52 && bytes[1] === 0x49 && bytes[2] === 0x46 && bytes[3] === 0x46) return 'image/webp';
    if (bytes[0] === 0x3C) return 'image/svg+xml';
    return 'image/png';
  }

  function hostResGetString(arg) {
    var st = getHapsimStorage();
    if (st && typeof st.resGetStringSync === 'function') {
      try {
        var v = st.resGetStringSync(arg);
        if (typeof v === 'string') return v;
      } catch (_) {}
    }
    return null;
  }

  function hostResGetStringArray(arg) {
    var st = getHapsimStorage();
    if (st && typeof st.resGetStringArraySync === 'function') {
      try {
        var v = st.resGetStringArraySync(arg);
        if (Array.isArray(v)) return v;
      } catch (_) {}
    }
    return null;
  }

  function hostResGetPluralString(arg, num) {
    var st = getHapsimStorage();
    if (st && typeof st.resGetPluralStringSync === 'function') {
      try {
        var v = st.resGetPluralStringSync(arg, Number(num) || 0);
        if (typeof v === 'string') return v;
      } catch (_) {}
    }
    return null;
  }

  function hostResGetMediaBytes(arg) {
    var st = getHapsimStorage();
    if (st && typeof st.resGetMediaBytesSync === 'function') {
      try {
        var ab = st.resGetMediaBytesSync(arg);
        if (ab instanceof ArrayBuffer) return new Uint8Array(ab);
        if (ArrayBuffer.isView(ab)) return new Uint8Array(ab.buffer, ab.byteOffset, ab.byteLength);
      } catch (_) {}
    }
    return null;
  }

  function hostResGetColor(arg) {
    var st = getHapsimStorage();
    if (st && typeof st.resGetColorSync === 'function') {
      try {
        var v = st.resGetColorSync(arg);
        if (typeof v === 'number' && !isNaN(v)) return v;
      } catch (_) {}
    }
    return null;
  }

  function hostResGetNumber(arg) {
    var st = getHapsimStorage();
    if (st && typeof st.resGetNumberSync === 'function') {
      try {
        var v = st.resGetNumberSync(arg);
        if (typeof v === 'number' && !isNaN(v)) return v;
      } catch (_) {}
    }
    return null;
  }

  function hostResGetBoolean(arg) {
    var st = getHapsimStorage();
    if (st && typeof st.resGetBooleanSync === 'function') {
      try {
        var v = st.resGetBooleanSync(arg);
        if (typeof v === 'boolean') return v;
      } catch (_) {}
    }
    return null;
  }

  function hostListRawFiles(relPath) {
    var st = getHapsimStorage();
    if (st && typeof st.listRawFilesSync === 'function') {
      try {
        var v = st.listRawFilesSync(String(relPath || ''));
        if (Array.isArray(v)) return v;
      } catch (_) {}
    }
    return null;
  }

  function resolveStringResourceSync(target, prop, callArgs) {
    var arg0 = callArgs[0];
    if (isZeroResQuery(arg0)) return fallbackAppLabel();
    if (isInvalidResId(arg0)) return '';
    if (target && typeof target[prop] === 'function') {
      try {
        var s = target[prop].apply(target, callArgs);
        if (typeof s === 'string' && s.length > 0) return s;
      } catch (_) {}
      var norm0 = normalizeResArgForNative(arg0);
      if (norm0 !== arg0) {
        try {
          var normArgs = Array.prototype.slice.call(callArgs);
          normArgs[0] = norm0;
          var s2 = target[prop].apply(target, normArgs);
          if (typeof s2 === 'string' && s2.length > 0) return s2;
        } catch (_) {}
      }
    }
    var hv = hostResGetString(arg0);
    if (typeof hv === 'string') return formatResString(hv, arg0, callArgs, 1);
    return '';
  }

  function resolvePluralResourceSync(target, prop, callArgs) {
    var arg0 = callArgs[0];
    var num = callArgs[1];
    if (isInvalidResId(arg0)) return '';
    if (target && typeof target[prop] === 'function') {
      try {
        var s = target[prop].apply(target, callArgs);
        if (typeof s === 'string' && s.length > 0) return s;
      } catch (_) {}
      var norm0 = normalizeResArgForNative(arg0);
      if (norm0 !== arg0) {
        try {
          var normArgs = Array.prototype.slice.call(callArgs);
          normArgs[0] = norm0;
          var s2 = target[prop].apply(target, normArgs);
          if (typeof s2 === 'string' && s2.length > 0) return s2;
        } catch (_) {}
      }
    }
    var hv = hostResGetPluralString(arg0, num);
    if (typeof hv === 'string') return formatResString(hv, arg0, callArgs, 2);
    return '';
  }

  function resolveMediaBytesSync(target, prop, callArgs) {
    var arg0 = callArgs[0];
    if (isInvalidResId(arg0)) return new Uint8Array(0);
    if (target && typeof target[prop] === 'function') {
      try {
        var b = target[prop].apply(target, callArgs);
        if (b && b.byteLength > 0) return b;
      } catch (_) {}
      var norm0 = normalizeResArgForNative(arg0);
      if (norm0 !== arg0) {
        try {
          var normArgs = Array.prototype.slice.call(callArgs);
          normArgs[0] = norm0;
          var b2 = target[prop].apply(target, normArgs);
          if (b2 && b2.byteLength > 0) return b2;
        } catch (_) {}
      }
    }
    var hb = hostResGetMediaBytes(arg0);
    if (hb && hb.byteLength > 0) return hb;
    return new Uint8Array(0);
  }

  function resolveMediaBase64Sync(target, prop, callArgs) {
    var arg0 = callArgs[0];
    if (isInvalidResId(arg0)) return '';
    if (target && typeof target[prop] === 'function') {
      try {
        var s = target[prop].apply(target, callArgs);
        if (typeof s === 'string' && s.length > 0) return s;
      } catch (_) {}
      var norm0 = normalizeResArgForNative(arg0);
      if (norm0 !== arg0) {
        try {
          var normArgs = Array.prototype.slice.call(callArgs);
          normArgs[0] = norm0;
          var s2 = target[prop].apply(target, normArgs);
          if (typeof s2 === 'string' && s2.length > 0) return s2;
        } catch (_) {}
      }
    }
    var hb = hostResGetMediaBytes(arg0);
    if (hb && hb.byteLength > 0) {
      return 'data:' + detectMediaMime(hb) + ';base64,' + base64EncodeBytes(hb);
    }
    return '';
  }

  function resolveDrawableDescriptorSync(target, prop, callArgs) {
    var arg0 = callArgs[0];
    if (isInvalidResId(arg0)) return null;
    if (target && typeof target[prop] === 'function') {
      try {
        var d = target[prop].apply(target, callArgs);
        if (d) return d;
      } catch (_) {}
      var norm0 = normalizeResArgForNative(arg0);
      if (norm0 !== arg0) {
        try {
          var normArgs = Array.prototype.slice.call(callArgs);
          normArgs[0] = norm0;
          var d2 = target[prop].apply(target, normArgs);
          if (d2) return d2;
        } catch (_) {}
      }
    }
    var bytes = hostResGetMediaBytes(arg0);
    if (bytes && bytes.byteLength > 0) {
      var imgMod = getOhosPolyfill('multimedia.image');
      var pm = imgMod ? imgMod.createImageSource(bytes).createPixelMapSync() : null;
      if (pm) {
        return {
          __hapsimImageUri: pm.__hapsimImageUri || '',
          getPixelMap: function () { return pm; },
          getForeground: function () { return { getPixelMap: function () { return pm; } }; },
          getBackground: function () { return { getPixelMap: function () { return pm; } }; },
          getMask: function () { return { getPixelMap: function () { return pm; } }; }
        };
      }
    }
    var imgMod2 = getOhosPolyfill('multimedia.image');
    var fallbackPm = imgMod2 ? imgMod2.createPixelMapSync(new ArrayBuffer(4), { size: { width: 1, height: 1 }, pixelFormat: 3 }) : null;
    return {
      __hapsimImageUri: (fallbackPm && fallbackPm.__hapsimImageUri) || '',
      getPixelMap: function () { return fallbackPm; }
    };
  }

  function makeRawFdResult(relPath) {
    var bytes = readRawFileBytes(relPath);
    if (!bytes) return null;
    var norm = '/__rawfile__/' + String(relPath || '').replace(/^\/+/, '');
    var nowSec = Math.floor(Date.now() / 1000);
    vfsFiles[norm] = { bytes: bytes, mtime: nowSec, ctime: nowSec, atime: nowSec, ino: vfsNextIno++ };
    var fd = vfsNextFd++;
    vfsFds[fd] = { fd: fd, path: norm, offset: 0, mode: 0, closed: false };
    return { fd: fd, offset: 0, length: bytes.byteLength };
  }

  function createFallbackResourceManager() {
    var rm = {
      __hapsimRmWrapped: true,
      getRawFileContentSync: function (path) {
        var bytes = readRawFileBytes(path);
        if (bytes) return bytes;
        throw new Error('rawfile not found: ' + String(path));
      },
      getRawFileContent: function (path) {
        return asyncResult(arguments, function () {
          var bytes = readRawFileBytes(path);
          if (bytes) return bytes;
          throw new Error('rawfile not found: ' + String(path));
        });
      },
      getRawFdSync: function (path) {
        var r = makeRawFdResult(path);
        if (r) return r;
        throw new Error('rawfile not found: ' + String(path));
      },
      getRawFd: function (path) {
        return asyncResult(arguments, function () { return makeRawFdResult(path) || { fd: -1, offset: 0, length: 0 }; });
      },
      closeRawFdSync: function () {},
      closeRawFd: function () { return asyncResult(arguments, undefined); },
      getRawFileListSync: function (path) { return hostListRawFiles(path) || []; },
      getRawFileList: function (path) { return asyncResult(arguments, hostListRawFiles(path) || []); },
      getStringSync: function () { return resolveStringResourceSync(null, 'getStringSync', arguments); },
      getStringByNameSync: function () { return resolveStringResourceSync(null, 'getStringByNameSync', arguments); },
      getStringValue: function () { return asyncResult(arguments, resolveStringResourceSync(null, 'getStringSync', arguments)); },
      getString: function () { return asyncResult(arguments, resolveStringResourceSync(null, 'getStringSync', arguments)); },
      getStringByName: function () { return asyncResult(arguments, resolveStringResourceSync(null, 'getStringByNameSync', arguments)); },
      getStringArrayValueSync: function (a) { return isInvalidResId(a) ? [] : (hostResGetStringArray(a) || []); },
      getStringArrayByNameSync: function (a) { return isInvalidResId(a) ? [] : (hostResGetStringArray(a) || []); },
      getStringArrayValue: function (a) { return asyncResult(arguments, isInvalidResId(a) ? [] : (hostResGetStringArray(a) || [])); },
      getStringArrayByName: function (a) { return asyncResult(arguments, isInvalidResId(a) ? [] : (hostResGetStringArray(a) || [])); },
      getPluralStringValueSync: function () { return resolvePluralResourceSync(null, 'getPluralStringValueSync', arguments); },
      getPluralStringByNameSync: function () { return resolvePluralResourceSync(null, 'getPluralStringByNameSync', arguments); },
      getPluralStringValue: function () { return asyncResult(arguments, resolvePluralResourceSync(null, 'getPluralStringValueSync', arguments)); },
      getMediaContentSync: function () { return resolveMediaBytesSync(null, 'getMediaContentSync', arguments); },
      getMediaByNameSync: function () { return resolveMediaBytesSync(null, 'getMediaByNameSync', arguments); },
      getMediaContent: function () { return asyncResult(arguments, resolveMediaBytesSync(null, 'getMediaContentSync', arguments)); },
      getMediaByName: function () { return asyncResult(arguments, resolveMediaBytesSync(null, 'getMediaByNameSync', arguments)); },
      getMediaContentBase64Sync: function () { return resolveMediaBase64Sync(null, 'getMediaContentBase64Sync', arguments); },
      getMediaContentBase64ByNameSync: function () { return resolveMediaBase64Sync(null, 'getMediaContentBase64ByNameSync', arguments); },
      getMediaContentBase64: function () { return asyncResult(arguments, resolveMediaBase64Sync(null, 'getMediaContentBase64Sync', arguments)); },
      getMediaContentBase64ByName: function () { return asyncResult(arguments, resolveMediaBase64Sync(null, 'getMediaContentBase64ByNameSync', arguments)); },
      getDrawableDescriptor: function () { return resolveDrawableDescriptorSync(null, 'getDrawableDescriptor', arguments); },
      getDrawableDescriptorByName: function () { return resolveDrawableDescriptorSync(null, 'getDrawableDescriptorByName', arguments); },
      getColorSync: function (a) { var c = isInvalidResId(a) ? null : hostResGetColor(a); return c !== null ? c : 0; },
      getColorByNameSync: function (a) { var c = isInvalidResId(a) ? null : hostResGetColor(a); return c !== null ? c : 0; },
      getColor: function (a) { var c = isInvalidResId(a) ? null : hostResGetColor(a); return asyncResult(arguments, c !== null ? c : 0); },
      getColorByName: function (a) { var c = isInvalidResId(a) ? null : hostResGetColor(a); return asyncResult(arguments, c !== null ? c : 0); },
      getNumber: function (a) { var n = isInvalidResId(a) ? null : hostResGetNumber(a); return n !== null ? n : 0; },
      getNumberByName: function (a) { var n = isInvalidResId(a) ? null : hostResGetNumber(a); return n !== null ? n : 0; },
      getBoolean: function (a) { var b = isInvalidResId(a) ? null : hostResGetBoolean(a); return b !== null ? b : false; },
      getBooleanByName: function (a) { var b = isInvalidResId(a) ? null : hostResGetBoolean(a); return b !== null ? b : false; },
      getConfigurationSync: function () { return { direction: 0, locale: 'zh_CN', screenDensity: CFG.density || 480, colorMode: 1 }; },
      getOverrideConfiguration: function () { return { direction: 0, locale: 'zh_CN', screenDensity: CFG.density || 480, colorMode: 1 }; },
      updateOverrideConfiguration: function () {},
      getOverrideResourceManager: function () { return rm; },
      getDeviceCapabilitySync: function () { return { screenDensity: CFG.density || 480, deviceType: 0 }; }
    };
    Object.setPrototypeOf(rm, createSafeProxy('ResourceManager', 0));
    return rm;
  }

  var _fallbackRmSingleton = null;
  var _wrappedRmCache = typeof WeakMap === 'function' ? new WeakMap() : null;
  var _rmGetDepth = 0;

  function safeAsyncResCall(target, methodName, args, fallbackFnOrVal) {
    var last = args.length > 0 ? args[args.length - 1] : undefined;
    var cb = typeof last === 'function' ? last : null;
    function getFb() {
      return typeof fallbackFnOrVal === 'function' ? fallbackFnOrVal() : fallbackFnOrVal;
    }
    if (isInvalidResId(args[0])) {
      var fv = getFb();
      if (cb) { try { cb(undefined, fv); } catch (_) {} return undefined; }
      return Promise.resolve(fv);
    }
    var fn = target[methodName];
    if (typeof fn !== 'function') {
      var fv2 = getFb();
      if (cb) { try { cb(undefined, fv2); } catch (_) {} return undefined; }
      return Promise.resolve(fv2);
    }
    var norm0 = normalizeResArgForNative(args[0]);
    if (cb) {
      var callArgs = [];
      for (var i = 0; i < args.length - 1; i++) callArgs.push(i === 0 ? norm0 : args[i]);
      callArgs.push(function (err, val) {
        if (err || val === undefined || val === null || val === '') {
          try { cb(undefined, getFb()); } catch (_) {}
        } else {
          try { cb(undefined, val); } catch (_) {}
        }
      });
      try {
        fn.apply(target, callArgs);
      } catch (_) {
        try { cb(undefined, getFb()); } catch (__) {}
      }
      return undefined;
    }
    try {
      var callArgs2 = Array.prototype.slice.call(args);
      callArgs2[0] = norm0;
      var p = fn.apply(target, callArgs2);
      if (p && typeof p.then === 'function') {
        return p.then(
          function (v) { return (v === undefined || v === null || v === '') ? getFb() : v; },
          function () { return getFb(); }
        );
      }
      return Promise.resolve((p === undefined || p === null || p === '') ? getFb() : p);
    } catch (_) {
      return Promise.resolve(getFb());
    }
  }

  // Wrap native read-only ResourceManager via Proxy (NEVER mutate native C++ origRm!)
  // Fixes Meituan GetUUID.ts:569 `Invalid resource ID: 0`, Kuaishou 0x85xxxxxx high-bit IDs,
  // and multi-HSP native resource lookups via hapsim_storage.resGet*Sync!
  function enhanceResourceManager(origRm) {
    if (!origRm || typeof origRm !== 'object') {
      if (!_fallbackRmSingleton) _fallbackRmSingleton = createFallbackResourceManager();
      return _fallbackRmSingleton;
    }
    try {
      if (origRm.__hapsimRmWrapped || origRm.__isHapsimProxy) return origRm;
    } catch (_) {}
    if (_wrappedRmCache) {
      var cached = _wrappedRmCache.get(origRm);
      if (cached) return cached;
    }
    var wrapped = new Proxy(origRm, {
      get: function (target, prop) {
        if (prop === '__hapsimRmWrapped') return true;
        if (_rmGetDepth > 4) return undefined;
        if (prop === 'getRawFileContentSync') {
          return function (path) {
            if (typeof target.getRawFileContentSync === 'function') {
              try {
                var r = target.getRawFileContentSync(path);
                if (r && r.byteLength > 0) return r;
              } catch (_) {}
            }
            var bytes = readRawFileBytes(path);
            if (bytes && bytes.byteLength > 0) return bytes;
            if (typeof target.getRawFileContentSync === 'function') {
              return target.getRawFileContentSync(path);
            }
            throw new Error('rawfile not found: ' + String(path));
          };
        }
        if (prop === 'getRawFileContent') {
          return function (path) {
            var last = arguments.length > 0 ? arguments[arguments.length - 1] : undefined;
            var cb = typeof last === 'function' ? last : null;
            var bytes = readRawFileBytes(path);
            if (bytes && bytes.byteLength > 0) {
              if (cb) { try { cb(undefined, bytes); } catch (_) {} return undefined; }
              return Promise.resolve(bytes);
            }
            if (typeof target.getRawFileContent === 'function') {
              try { return target.getRawFileContent.apply(target, arguments); } catch (_) {}
            }
            return asyncResult(arguments, new Uint8Array(0));
          };
        }
        if (prop === 'getRawFileListSync') {
          return function (path) {
            if (typeof target.getRawFileListSync === 'function') {
              try {
                var lst = target.getRawFileListSync(path);
                if (Array.isArray(lst) && lst.length > 0) return lst;
              } catch (_) {}
            }
            return hostListRawFiles(path) || [];
          };
        }
        if (prop === 'getRawFileList') {
          return function (path) {
            var args = arguments;
            return safeAsyncResCall(target, prop, args, function () { return hostListRawFiles(path) || []; });
          };
        }
        if (prop === 'getStringSync' || prop === 'getStringByNameSync') {
          return function () {
            return resolveStringResourceSync(target, prop, arguments);
          };
        }
        if (prop === 'getStringValue' || prop === 'getString' || prop === 'getStringByName') {
          return function () {
            var args = arguments;
            return safeAsyncResCall(target, prop, args, function () {
              return resolveStringResourceSync(null, prop === 'getStringByName' ? 'getStringByNameSync' : 'getStringSync', args);
            });
          };
        }
        if (prop === 'getPluralStringValueSync' || prop === 'getPluralStringByNameSync') {
          return function () {
            return resolvePluralResourceSync(target, prop, arguments);
          };
        }
        if (prop === 'getPluralStringValue' || prop === 'getPluralStringByName') {
          return function () {
            var args = arguments;
            return safeAsyncResCall(target, prop, args, function () {
              return resolvePluralResourceSync(null, 'getPluralStringValueSync', args);
            });
          };
        }
        if (prop === 'getStringArrayValueSync' || prop === 'getStringArrayByNameSync') {
          return function () {
            var arg0 = arguments[0];
            if (isInvalidResId(arg0)) return [];
            if (typeof target[prop] === 'function') {
              try {
                var a = target[prop].apply(target, arguments);
                if (Array.isArray(a) && a.length > 0) return a;
              } catch (_) {}
              var norm0 = normalizeResArgForNative(arg0);
              if (norm0 !== arg0) {
                try {
                  var a2 = target[prop].call(target, norm0);
                  if (Array.isArray(a2) && a2.length > 0) return a2;
                } catch (_) {}
              }
            }
            return hostResGetStringArray(arg0) || [];
          };
        }
        if (prop === 'getStringArrayValue' || prop === 'getStringArrayByName') {
          return function () {
            var args = arguments;
            return safeAsyncResCall(target, prop, args, function () {
              return isInvalidResId(args[0]) ? [] : (hostResGetStringArray(args[0]) || []);
            });
          };
        }
        if (prop === 'getMediaContentSync' || prop === 'getMediaByNameSync') {
          return function () {
            return resolveMediaBytesSync(target, prop, arguments);
          };
        }
        if (prop === 'getMediaContent' || prop === 'getMediaByName') {
          return function () {
            var args = arguments;
            return safeAsyncResCall(target, prop, args, function () {
              return resolveMediaBytesSync(null, 'getMediaContentSync', args);
            });
          };
        }
        if (prop === 'getMediaContentBase64Sync' || prop === 'getMediaContentBase64ByNameSync') {
          return function () {
            return resolveMediaBase64Sync(target, prop, arguments);
          };
        }
        if (prop === 'getMediaContentBase64' || prop === 'getMediaContentBase64ByName') {
          return function () {
            var args = arguments;
            return safeAsyncResCall(target, prop, args, function () {
              return resolveMediaBase64Sync(null, 'getMediaContentBase64Sync', args);
            });
          };
        }
        if (prop === 'getColorSync' || prop === 'getColorByNameSync') {
          return function () {
            var arg0 = arguments[0];
            if (isInvalidResId(arg0)) return 0;
            if (typeof target[prop] === 'function') {
              try {
                var v = target[prop].apply(target, arguments);
                if (typeof v === 'number' && !isNaN(v)) return v;
              } catch (_) {}
              var norm0 = normalizeResArgForNative(arg0);
              if (norm0 !== arg0) {
                try {
                  var v2 = target[prop].call(target, norm0);
                  if (typeof v2 === 'number' && !isNaN(v2)) return v2;
                } catch (_) {}
              }
            }
            var hc = hostResGetColor(arg0);
            return hc !== null ? hc : 0;
          };
        }
        if (prop === 'getColor' || prop === 'getColorByName') {
          return function () {
            var args = arguments;
            return safeAsyncResCall(target, prop, args, function () {
              var hc = isInvalidResId(args[0]) ? null : hostResGetColor(args[0]);
              return hc !== null ? hc : 0;
            });
          };
        }
        if (prop === 'getNumber' || prop === 'getNumberByName') {
          return function () {
            var arg0 = arguments[0];
            if (isInvalidResId(arg0)) return 0;
            if (typeof target[prop] === 'function') {
              try {
                var v = target[prop].apply(target, arguments);
                if (typeof v === 'number' && !isNaN(v)) return v;
              } catch (_) {}
              var norm0 = normalizeResArgForNative(arg0);
              if (norm0 !== arg0) {
                try {
                  var v2 = target[prop].call(target, norm0);
                  if (typeof v2 === 'number' && !isNaN(v2)) return v2;
                } catch (_) {}
              }
            }
            var hn = hostResGetNumber(arg0);
            return hn !== null ? hn : 0;
          };
        }
        if (prop === 'getRawFdSync') {
          return function (path) {
            if (typeof target.getRawFdSync === 'function') {
              try {
                var r = target.getRawFdSync(path);
                if (r && typeof r.fd === 'number' && r.fd >= 0) return r;
              } catch (_) {}
            }
            var m = makeRawFdResult(path);
            if (m) return m;
            throw new Error('rawfile not found: ' + String(path));
          };
        }
        if (prop === 'getRawFd') {
          return function (path) {
            var args = arguments;
            return safeAsyncResCall(target, prop, args, function () { return makeRawFdResult(path) || { fd: -1, offset: 0, length: 0 }; });
          };
        }
        if (prop === 'closeRawFdSync') {
          return function (path) {
            if (typeof target.closeRawFdSync === 'function') {
              try { return target.closeRawFdSync(path); } catch (_) {}
            }
          };
        }
        if (prop === 'closeRawFd') {
          return function () { return asyncResult(arguments, undefined); };
        }
        if (prop === 'getDrawableDescriptor' || prop === 'getDrawableDescriptorByName') {
          return function () {
            return resolveDrawableDescriptorSync(target, prop, arguments);
          };
        }
        if (prop === 'getOverrideConfiguration') {
          return function () {
            if (typeof target.getOverrideConfiguration === 'function') {
              try {
                var c = target.getOverrideConfiguration();
                if (c && typeof c === 'object') return c;
              } catch (_) {}
            }
            if (typeof target.getConfigurationSync === 'function') {
              try {
                var c2 = target.getConfigurationSync();
                if (c2 && typeof c2 === 'object') return Object.assign({}, c2);
              } catch (_) {}
            }
            return { direction: 0, locale: 'zh_CN', screenDensity: CFG.density || 480, colorMode: 1 };
          };
        }
        if (prop === 'updateOverrideConfiguration') {
          return function () {};
        }
        if (prop === 'getOverrideResourceManager') {
          return function () {
            if (typeof target.getOverrideResourceManager === 'function') {
              try {
                var orm = target.getOverrideResourceManager.apply(target, arguments);
                if (orm && typeof orm === 'object') return enhanceResourceManager(orm);
              } catch (_) {}
            }
            return wrapped;
          };
        }
        if (prop === 'getBoolean' || prop === 'getBooleanByName') {
          return function () {
            var arg0 = arguments[0];
            if (isInvalidResId(arg0)) return false;
            if (typeof target[prop] === 'function') {
              try {
                var v = target[prop].apply(target, arguments);
                if (typeof v === 'boolean') return v;
              } catch (_) {}
              var norm0 = normalizeResArgForNative(arg0);
              if (norm0 !== arg0) {
                try {
                  var v2 = target[prop].call(target, norm0);
                  if (typeof v2 === 'boolean') return v2;
                } catch (_) {}
              }
            }
            var hb = hostResGetBoolean(arg0);
            return hb !== null ? hb : false;
          };
        }
        _rmGetDepth++;
        try {
          var val = typeof Reflect === 'object' && Reflect.get ? Reflect.get(target, prop, target) : target[prop];
          if (typeof val === 'function') {
            return function () {
              return val.apply(target, arguments);
            };
          }
          return val;
        } finally {
          _rmGetDepth--;
        }
      }
    });
    if (_wrappedRmCache) {
      try { _wrappedRmCache.set(origRm, wrapped); } catch (_) {}
    }
    return wrapped;
  }

  function enhanceApplicationInfo(origInfo) {
    var b = (CFG && CFG.bundle) || {};
    var defInfo = {
      name: b.bundleName || '',
      bundleName: b.bundleName || '',
      label: fallbackAppLabel(),
      labelId: 0,
      codePath: '/data/storage/el1/bundle',
      nativeLibraryPath: '/data/storage/el1/bundle/libs/arm64',
      debug: false,
      appDistributionType: 'app_gallery',
      appProvisionType: 'release'
    };
    if (!origInfo || typeof origInfo !== 'object') return defInfo;
    if (typeof origInfo.nativeLibraryPath === 'string' && origInfo.nativeLibraryPath.length > 0 &&
        typeof origInfo.codePath === 'string' && origInfo.codePath.length > 0) {
      return origInfo;
    }
    // Never mutate read-only native C++ ApplicationInfo; clone/merge missing fields safely
    var out = Object.assign({}, defInfo);
    try {
      var ks = Object.keys(origInfo);
      for (var i = 0; i < ks.length; i++) {
        var v = origInfo[ks[i]];
        if (v !== undefined && v !== null && v !== '') out[ks[i]] = v;
      }
    } catch (_) {}
    if (!out.nativeLibraryPath) out.nativeLibraryPath = '/data/storage/el1/bundle/libs/arm64';
    if (!out.codePath) out.codePath = '/data/storage/el1/bundle';
    if (!out.name) out.name = b.bundleName || '';
    if (!out.bundleName) out.bundleName = out.name;
    return out;
  }

  function patchContextInstance(ctx) {
    if (!ctx || typeof ctx !== 'object' || ctx.__hapsimCtxInstPatched) return ctx;
    var dirKeys = Object.keys(DEFAULT_CONTEXT_DIRS);
    for (var i = 0; i < dirKeys.length; i++) {
      (function (k, fallbackVal) {
        try {
          var cur = ctx[k];
          if (!cur || typeof cur !== 'string') {
            Object.defineProperty(ctx, k, {
              configurable: true,
              enumerable: true,
              get: function () { return fallbackVal; },
              set: function () {}
            });
          }
        } catch (_) {}
      })(dirKeys[i], DEFAULT_CONTEXT_DIRS[dirKeys[i]]);
    }
    try {
      var origAi = ctx.applicationInfo;
      if (!origAi || !origAi.nativeLibraryPath) {
        var patchedAi = enhanceApplicationInfo(origAi);
        Object.defineProperty(ctx, 'applicationInfo', {
          configurable: true,
          enumerable: true,
          get: function () { return patchedAi; }
        });
      }
    } catch (_) {}
    try {
      var rm = ctx.resourceManager;
      if (!rm || !rm.__hapsimRmWrapped) {
        var wrappedRm = enhanceResourceManager(rm);
        Object.defineProperty(ctx, 'resourceManager', {
          configurable: true,
          enumerable: true,
          get: function () { return wrappedRm; }
        });
      }
    } catch (_) {}
    try {
      var origRpiInst = typeof ctx.getRunningProcessInformation === 'function' ? ctx.getRunningProcessInformation : null;
      ctx.getRunningProcessInformation = function () {
        if (origRpiInst) {
          try {
            var r = origRpiInst.apply(this, arguments);
            if (r && typeof r.then === 'function') return r;
            if (arguments.length > 0 && typeof arguments[arguments.length - 1] === 'function') return r;
          } catch (_) {}
        }
        return asyncResult(arguments, [{
          pid: 10001, uid: 20020001, processName: CFG.bundle.bundleName,
          bundleNames: [CFG.bundle.bundleName], state: 1
        }]);
      };
    } catch (_) {}
    try { ctx.__hapsimCtxInstPatched = true; } catch (_) {}
    return ctx;
  }

  function findDescriptorOnChain(obj, key) {
    var cur = obj;
    while (cur && cur !== Object.prototype) {
      var d = Object.getOwnPropertyDescriptor(cur, key);
      if (d) return d;
      cur = Object.getPrototypeOf(cur);
    }
    return undefined;
  }

  var _fallbackAbilityContextSingleton = null;
  function getFallbackAbilityContext() {
    if (_fallbackAbilityContextSingleton) return _fallbackAbilityContextSingleton;
    var evMap = Object.create(null);
    var ctx = Object.assign({}, DEFAULT_CONTEXT_DIRS, {
      __hapsimCtxInstPatched: true,
      area: 1,
      applicationInfo: enhanceApplicationInfo(null),
      abilityInfo: {
        bundleName: (CFG.bundle && CFG.bundle.bundleName) || '',
        moduleName: (CFG.bundle && CFG.bundle.moduleName) || 'entry',
        name: (CFG.bundle && CFG.bundle.mainElement) || 'EntryAbility',
        label: fallbackAppLabel()
      },
      currentHapModuleInfo: {
        name: (CFG.bundle && CFG.bundle.moduleName) || 'entry',
        icon: '',
        label: fallbackAppLabel()
      },
      resourceManager: enhanceResourceManager(null),
      eventHub: {
        on: function (ev, cb) {
          var k = String(ev || '');
          if (!evMap[k]) evMap[k] = [];
          if (typeof cb === 'function') evMap[k].push(cb);
        },
        off: function (ev, cb) {
          var k = String(ev || '');
          if (!evMap[k]) return;
          if (typeof cb === 'function') evMap[k] = evMap[k].filter(function (f) { return f !== cb; });
          else delete evMap[k];
        },
        emit: function (ev) {
          var k = String(ev || '');
          var list = evMap[k];
          if (!list || !list.length) return;
          var args = Array.prototype.slice.call(arguments, 1);
          var snap = list.slice();
          for (var i = 0; i < snap.length; i++) {
            try { snap[i].apply(undefined, args); } catch (_) {}
          }
        }
      },
      get windowStage() {
        return _lastKnownWindowStage || createFallbackWindowStage();
      },
      getApplicationContext: function () {
        if (_inGetAppCtxDepth > 2) return ctx;
        _inGetAppCtxDepth++;
        try {
          if (_lastCapturedAbilityContext && _lastCapturedAbilityContext !== ctx &&
              typeof _lastCapturedAbilityContext.getApplicationContext === 'function') {
            try {
              var liveApp = _lastCapturedAbilityContext.getApplicationContext();
              if (liveApp && liveApp !== ctx) return patchContextInstance(liveApp);
            } catch (_) {}
          }
          return ctx;
        } finally {
          _inGetAppCtxDepth--;
        }
      },
      getRunningProcessInformation: function () {
        return asyncResult(arguments, [{
          pid: 10001, uid: 20020001, processName: (CFG.bundle && CFG.bundle.bundleName) || '',
          bundleNames: [(CFG.bundle && CFG.bundle.bundleName) || ''], state: 1
        }]);
      },
      setMissionContinueState: function () { return asyncResult(arguments, undefined); },
      setMissionLabel: function () { return asyncResult(arguments, undefined); },
      setMissionIcon: function () { return asyncResult(arguments, undefined); },
      startAbility: function () { return asyncResult(arguments, undefined); },
      terminateSelf: function () { return asyncResult(arguments, undefined); }
    });
    Object.setPrototypeOf(ctx, createSafeProxy('AbilityContext', 0));
    _fallbackAbilityContextSingleton = ctx;
    return ctx;
  }

  var _inGetCtxDepth = 0;
  function installGlobalGetContextFallback() {
    try {
      var cur = G.getContext;
      if (typeof cur === 'function' && cur.__hapsimGetCtxWrapped) return;
      var origGetCtx = typeof cur === 'function' ? cur : null;
      var wrappedGetCtx = function () {
        if (_inGetCtxDepth > 0) {
          return _lastCapturedAbilityContext || getFallbackAbilityContext();
        }
        _inGetCtxDepth++;
        try {
          if (origGetCtx) {
            try {
              var r = origGetCtx.apply(this, arguments);
              if (r && typeof r === 'object') {
                captureLiveContext(r, null);
                return patchContextInstance(r);
              }
            } catch (_) {}
          }
          var ru = tryResolveRealUIContext();
          if (ru && typeof ru.getHostContext === 'function') {
            try {
              var hc = ru.getHostContext();
              if (hc && typeof hc === 'object') {
                captureLiveContext(hc, null);
                return patchContextInstance(hc);
              }
            } catch (_) {}
          }
          if (_lastCapturedAbilityContext) return _lastCapturedAbilityContext;
          return getFallbackAbilityContext();
        } finally {
          _inGetCtxDepth--;
        }
      };
      wrappedGetCtx.__hapsimGetCtxWrapped = true;
      try {
        Object.defineProperty(G, 'getContext', {
          value: wrappedGetCtx,
          writable: true,
          enumerable: true,
          configurable: true
        });
      } catch (_) {
        try { G.getContext = wrappedGetCtx; } catch (__) {}
      }
    } catch (_) {}
  }

  var _vfsSeededSandboxDirs = Object.create(null);
  function vfsSeedHostPrefix(dirStr) {
    if (typeof dirStr !== 'string' || dirStr.length < 2 || dirStr.charAt(0) !== '/') return;
    if (_vfsSeededSandboxDirs[dirStr]) return;
    _vfsSeededSandboxDirs[dirStr] = true;
    try {
      var np = vfsNormPath(dirStr);
      vfsEnsureParents(np + '/_');
    } catch (_) {}
  }

  function captureLiveContext(ctx, proto) {
    if (!ctx || typeof ctx !== 'object' || ctx === proto) return;
    if (ctx === _fallbackAbilityContextSingleton || ctx.__hapsimFallbackModuleCtx) return;
    if (!_lastCapturedAbilityContext) {
      _lastCapturedAbilityContext = ctx;
    } else if (typeof _lastCapturedAbilityContext.startAbility !== 'function' && typeof ctx.startAbility === 'function') {
      _lastCapturedAbilityContext = ctx;
    }
  }

  function patchContextPrototype(proto, tagName) {
    if (!proto || typeof proto !== 'object' || Object.prototype.hasOwnProperty.call(proto, '__hapsimCtxProtoPatched')) return;
    var parentProto = Object.getPrototypeOf(proto);
    var inheritedPatched = !!(parentProto && parentProto.__hapsimCtxProtoPatched);
    proto.__hapsimCtxProtoPatched = true;
    var dirKeys = Object.keys(DEFAULT_CONTEXT_DIRS);
    for (var i = 0; i < dirKeys.length; i++) {
      (function (k, fallbackVal) {
        try {
          if (inheritedPatched && !Object.prototype.hasOwnProperty.call(proto, k)) return;
          var desc = findDescriptorOnChain(proto, k);
          var origGet = desc && typeof desc.get === 'function' ? desc.get : null;
          Object.defineProperty(proto, k, {
            configurable: true,
            enumerable: true,
            get: function () {
              captureLiveContext(this, proto);
              if (origGet) {
                try {
                  var v = origGet.call(this);
                  if (typeof v === 'string' && v.length > 0) {
                    vfsSeedHostPrefix(v);
                    return v;
                  }
                } catch (_) {}
              }
              return fallbackVal;
            },
            set: function () {}
          });
        } catch (_) {}
      })(dirKeys[i], DEFAULT_CONTEXT_DIRS[dirKeys[i]]);
    }
    // Patch applicationInfo getter so libtiny.so / native SDKs always see nativeLibraryPath & codePath
    if (!inheritedPatched || Object.prototype.hasOwnProperty.call(proto, 'applicationInfo')) {
      try {
        var aiDesc = findDescriptorOnChain(proto, 'applicationInfo');
        var origAiGet = aiDesc && typeof aiDesc.get === 'function' ? aiDesc.get : null;
        Object.defineProperty(proto, 'applicationInfo', {
          configurable: true,
          enumerable: true,
          get: function () {
            captureLiveContext(this, proto);
            var origVal = undefined;
            if (origAiGet) {
              try { origVal = origAiGet.call(this); } catch (_) {}
            }
            return enhanceApplicationInfo(origVal);
          }
        });
      } catch (_) {}
    }
    // Patch resourceManager getter so ApplicationContext / AbilityContext always have real getRawFileContentSync
    // Never shadow a parent prototype's already-patched native resourceManager getter!
    if (!inheritedPatched || Object.prototype.hasOwnProperty.call(proto, 'resourceManager')) {
      try {
        var rmDesc = findDescriptorOnChain(proto, 'resourceManager');
        var origRmGet = rmDesc && typeof rmDesc.get === 'function' ? rmDesc.get : null;
        Object.defineProperty(proto, 'resourceManager', {
          configurable: true,
          enumerable: true,
          get: function () {
            captureLiveContext(this, proto);
            if (_inCtxProtoGetDepth > 4) {
              return enhanceResourceManager(_lastNativeResourceManager);
            }
            _inCtxProtoGetDepth++;
            try {
              var v = undefined;
              if (origRmGet) {
                try { v = origRmGet.call(this); } catch (_) {}
              }
              if (v && typeof v === 'object' && !v.__hapsimRmWrapped && !_lastNativeResourceManager) {
                _lastNativeResourceManager = v;
              }
              return enhanceResourceManager(v || _lastNativeResourceManager);
            } finally {
              _inCtxProtoGetDepth--;
            }
          }
        });
      } catch (_) {}
    }
    // Ensure eventHub is never null/undefined AND enforce process-wide singleton EventHub on
    // ApplicationContext (Previewer's CreateJsApplicationContext allocates a brand-new empty
    // EventHub wrapper on every getApplicationContext() call, isolating cross-module on/emit!).
    if (!inheritedPatched || Object.prototype.hasOwnProperty.call(proto, 'eventHub')) {
      try {
        var ehDesc = findDescriptorOnChain(proto, 'eventHub');
        var origEhGet = ehDesc && typeof ehDesc.get === 'function' ? ehDesc.get : null;
        var isAppCtxProto = (tagName === 'ApplicationContext');
        function makeFallbackEventHub() {
          var evMap = Object.create(null);
          return {
            eventMap: evMap,
            emitMultiThreadingEnabled: false,
            on: function (ev, cb) {
              var k = String(ev || '');
              if (!evMap[k]) evMap[k] = [];
              if (typeof cb === 'function') evMap[k].push(cb);
            },
            off: function (ev, cb) {
              var k = String(ev || '');
              if (!evMap[k]) return;
              if (typeof cb === 'function') evMap[k] = evMap[k].filter(function (f) { return f !== cb; });
              else delete evMap[k];
            },
            emit: function (ev) {
              var k = String(ev || '');
              var list = evMap[k];
              if (!list || !list.length) return;
              var args = Array.prototype.slice.call(arguments, 1);
              var snap = list.slice();
              for (var i = 0; i < snap.length; i++) {
                try { snap[i].apply(undefined, args); } catch (_) {}
              }
            }
          };
        }
        Object.defineProperty(proto, 'eventHub', {
          configurable: true,
          enumerable: true,
          get: function () {
            var isAppCtx = isAppCtxProto ||
              !!(this && this.__context_impl__ && this.__context_impl__.__application_context_ptr__) ||
              (typeof this.killAllProcesses === 'function' && typeof this.getRunningProcessInformation === 'function');
            if (isAppCtx) {
              if (_sharedAppEventHub) return _sharedAppEventHub;
              if (origEhGet) {
                try {
                  var ehApp = origEhGet.call(this);
                  if (ehApp && typeof ehApp.on === 'function') {
                    _sharedAppEventHub = ehApp;
                    return _sharedAppEventHub;
                  }
                } catch (_) {}
              }
              _sharedAppEventHub = makeFallbackEventHub();
              return _sharedAppEventHub;
            }
            if (origEhGet) {
              try {
                var eh = origEhGet.call(this);
                if (eh && typeof eh.on === 'function') return eh;
              } catch (_) {}
            }
            if (!this.__hapsimEventHub) {
              this.__hapsimEventHub = makeFallbackEventHub();
            }
            return this.__hapsimEventHub;
          }
        });
      } catch (_) {}
    }
    // Ensure UIAbilityContext.windowStage is always defined (API 12+ standard property; fixes WeChat Inspection.start())
    if (!inheritedPatched || Object.prototype.hasOwnProperty.call(proto, 'windowStage')) {
      try {
        var wsDesc = findDescriptorOnChain(proto, 'windowStage');
        var origWsGet = wsDesc && typeof wsDesc.get === 'function' ? wsDesc.get : null;
        Object.defineProperty(proto, 'windowStage', {
          configurable: true,
          enumerable: true,
          get: function () {
            if (origWsGet) {
              try {
                var existing = origWsGet.call(this);
                if (existing && typeof existing === 'object') return patchWindowStageObject(existing);
              } catch (_) {}
            }
            if (this.__hapsimWindowStage) return this.__hapsimWindowStage;
            if (_lastKnownWindowStage) return _lastKnownWindowStage;
            return createFallbackWindowStage();
          },
          set: function (v) {
            if (v && typeof v === 'object') {
              this.__hapsimWindowStage = patchWindowStageObject(v);
            }
          }
        });
      } catch (_) {}
    }
    // Ensure setSupportedProcessCache never throws (Douyin @douyin/performance a94.ts:410)
    if (!inheritedPatched || Object.prototype.hasOwnProperty.call(proto, 'setSupportedProcessCache')) {
      try {
        var origSspc = typeof proto.setSupportedProcessCache === 'function' ? proto.setSupportedProcessCache : null;
        proto.setSupportedProcessCache = function () {
          if (origSspc) {
            try { return origSspc.apply(this, arguments); } catch (_) {}
          }
          return undefined;
        };
      } catch (_) {}
    }
    // Ensure setMissionContinueState / setMissionLabel / setMissionIcon safely resolve/invoke callback
    // without calling broken Previewer stubs (app AbilityStage/Init tasks,
    // Hnair Flutter PlatformPlugin.ts:129 setApplicationSwitcherDescription).
    if (!inheritedPatched || Object.prototype.hasOwnProperty.call(proto, 'setMissionContinueState')) {
      try {
        proto.setMissionContinueState = function () {
          return asyncResult(arguments, undefined);
        };
      } catch (_) {}
    }
    // Generic ApplicationContext.restartApp / killAllProcesses / AbilityContext.terminateSelf:
    // prevent logout/account-switch flows (e.g. WeChat "正在退出") from hanging forever on no-op stubs.
    var _ctxBootTs = Date.now();
    var _scheduleHostExit = function (code) {
      try {
        if (Date.now() - _ctxBootTs < 1200) return false;
        var st = getHapsimStorage();
        if (st && typeof st.exitProcess === 'function') {
          st.exitProcess(code);
          return true;
        }
      } catch (_) {}
      return false;
    };
    if (!inheritedPatched || Object.prototype.hasOwnProperty.call(proto, 'restartApp')) {
      try {
        proto.restartApp = function () {
          _scheduleHostExit(75);
          return undefined;
        };
      } catch (_) {}
    }
    if (!inheritedPatched || Object.prototype.hasOwnProperty.call(proto, 'killAllProcesses')) {
      try {
        proto.killAllProcesses = function () {
          _scheduleHostExit(0);
          return asyncResult(arguments, undefined);
        };
      } catch (_) {}
    }
    if (!inheritedPatched || Object.prototype.hasOwnProperty.call(proto, 'terminateSelf')) {
      try {
        proto.terminateSelf = function () {
          _scheduleHostExit(0);
          return asyncResult(arguments, undefined);
        };
      } catch (_) {}
    }
    if (!inheritedPatched || Object.prototype.hasOwnProperty.call(proto, 'terminateSelfWithResult')) {
      try {
        proto.terminateSelfWithResult = function () {
          _scheduleHostExit(0);
          return asyncResult(arguments, undefined);
        };
      } catch (_) {}
    }
    if (!inheritedPatched || Object.prototype.hasOwnProperty.call(proto, 'setMissionLabel')) {
      try {
        proto.setMissionLabel = function () {
          return asyncResult(arguments, undefined);
        };
      } catch (_) {}
    }
    if (!inheritedPatched || Object.prototype.hasOwnProperty.call(proto, 'setMissionIcon')) {
      try {
        proto.setMissionIcon = function () {
          return asyncResult(arguments, undefined);
        };
      } catch (_) {}
    }
    // Ensure getRunningProcessInformation() always returns a Promise (fixes XHS xynetsonar ApplicationStateWatcher.ts:43)
    if (!inheritedPatched || Object.prototype.hasOwnProperty.call(proto, 'getRunningProcessInformation')) {
      try {
        var origRpi = typeof proto.getRunningProcessInformation === 'function' ? proto.getRunningProcessInformation : null;
        proto.getRunningProcessInformation = function () {
          if (origRpi) {
            try {
              var r = origRpi.apply(this, arguments);
              if (r && typeof r.then === 'function') return r;
              if (arguments.length > 0 && typeof arguments[arguments.length - 1] === 'function') return r;
            } catch (_) {}
          }
          return asyncResult(arguments, [{
            pid: 10001, uid: 20020001, processName: CFG.bundle.bundleName,
            bundleNames: [CFG.bundle.bundleName], state: 1
          }]);
        };
      } catch (_) {}
    }
    // Wrap getApplicationContext() so returned ApplicationContext is also patched even if C++ bypassed JS prototype,
    // AND trigger HarmonyOS API 12+ appStartup auto tasks once on first live Context access!
    if (!inheritedPatched || Object.prototype.hasOwnProperty.call(proto, 'getApplicationContext')) {
      try {
        var origGetAppCtx = proto.getApplicationContext;
        if (typeof origGetAppCtx === 'function') {
          proto.getApplicationContext = function () {
            captureLiveContext(this, proto);
            if (_inGetAppCtxDepth > 2) {
              return _lastCapturedAbilityContext || getFallbackAbilityContext();
            }
            _inGetAppCtxDepth++;
            try {
              var appCtx = origGetAppCtx.apply(this, arguments);
              if (appCtx && typeof appCtx === 'object') {
                var ap = Object.getPrototypeOf(appCtx);
                if (ap && ap !== Object.prototype && !Object.prototype.hasOwnProperty.call(ap, '__hapsimCtxProtoPatched')) {
                  patchContextPrototype(ap, tagName + '.AppCtxProto');
                }
                patchContextInstance(appCtx);
              }
              if (!_autoStartupTriggered) {
                triggerAutoAppStartupOnce(this || appCtx);
              }
              return appCtx;
            } finally {
              _inGetAppCtxDepth--;
            }
          };
        }
      } catch (_) {}
    }
    logInfo('Patched ' + tagName + '.prototype (inherited=' + inheritedPatched + ')');
  }

  function makeContextModulePatcher(tagName) {
    return function (nativeMod) {
      if (!nativeMod) return nativeMod;
      try {
        var proto = nativeMod.prototype || (nativeMod.default && nativeMod.default.prototype);
        if (proto) patchContextPrototype(proto, tagName);
      } catch (e) {
        logInfo('Context patch warn (' + tagName + '): ' + String(e));
      }
      return nativeMod;
    };
  }

  function patchUIAbilityModule(nativeMod) {
    if (!nativeMod) return nativeMod;
    try {
      var proto = nativeMod.prototype || (nativeMod.default && nativeMod.default.prototype);
      if (proto && !proto.__hapsimCalleePatched) {
        proto.__hapsimCalleePatched = true;
        var calleeDesc = Object.getOwnPropertyDescriptor(proto, 'callee');
        var origCalleeGet = calleeDesc && typeof calleeDesc.get === 'function' ? calleeDesc.get : null;
        Object.defineProperty(proto, 'callee', {
          configurable: true,
          enumerable: true,
          get: function () {
            if (origCalleeGet) {
              try {
                var existing = origCalleeGet.call(this);
                if (existing && typeof existing.on === 'function') return existing;
              } catch (_) {}
            }
            if (!this.__hapsimCallee) {
              var methodMap = Object.create(null);
              this.__hapsimCallee = {
                on: function (method, cb) {
                  if (typeof method === 'string' && typeof cb === 'function') {
                    methodMap[method] = cb;
                  }
                },
                off: function (method) {
                  if (typeof method === 'string') {
                    delete methodMap[method];
                  }
                },
                release: function () {
                  methodMap = Object.create(null);
                }
              };
            }
            return this.__hapsimCallee;
          },
          set: function (v) {
            if (v && typeof v === 'object') this.__hapsimCallee = v;
          }
        });
        var makeDefaultWant = function () {
          return {
            bundleName: (CFG.bundle && CFG.bundle.bundleName) || '',
            moduleName: (CFG.bundle && CFG.bundle.moduleName) || 'entry',
            abilityName: (CFG.bundle && CFG.bundle.mainElement) || 'EntryAbility',
            uri: '',
            action: 'action.system.home',
            entities: ['entity.system.home'],
            type: '',
            parameters: {}
          };
        };
        ['launchWant', 'lastRequestWant'].forEach(function (wProp) {
          var wDesc = Object.getOwnPropertyDescriptor(proto, wProp);
          var origWGet = wDesc && typeof wDesc.get === 'function' ? wDesc.get : null;
          var privKey = '__hapsim_' + wProp;
          Object.defineProperty(proto, wProp, {
            configurable: true,
            enumerable: true,
            get: function () {
              if (origWGet) {
                try {
                  var existing = origWGet.call(this);
                  if (existing && typeof existing === 'object') return existing;
                } catch (_) {}
              }
              if (!this[privKey]) this[privKey] = makeDefaultWant();
              return this[privKey];
            },
            set: function (v) {
              if (v && typeof v === 'object') this[privKey] = v;
            }
          });
        });
        logInfo('Patched UIAbility.prototype (callee/launchWant/lastRequestWant)');
      }
    } catch (e) {
      logInfo('UIAbility patch warn: ' + String(e));
    }
    return nativeMod;
  }

  function patchPromptActionModule(nativeMod) {
    if (!nativeMod || (typeof nativeMod !== 'object' && typeof nativeMod !== 'function')) return nativeMod;
    if (nativeMod.__hapsimPromptActionPatched) return nativeMod;
    // Save raw native methods first BEFORE replacing any property on nativeMod!
    var rawFns = Object.create(null);
    var methods = [
      'showToast', 'openToast', 'closeToast',
      'showDialog', 'showActionMenu',
      'openCustomDialog', 'closeCustomDialog', 'updateCustomDialog'
    ];
    for (var k = 0; k < methods.length; k++) {
      var m = methods[k];
      if (typeof nativeMod[m] === 'function' && !nativeMod[m].__hapsimPaWrapped) {
        rawFns[m] = nativeMod[m].bind(nativeMod);
      }
    }
    var fallbacks = {
      showToast: function (opts) { logInfo('promptAction.showToast: ' + String((opts && opts.message) || '')); },
      openToast: function (opts) { logInfo('promptAction.openToast: ' + String((opts && opts.message) || '')); return Promise.resolve(1); },
      closeToast: function () {},
      showDialog: function () { return asyncResult(arguments, { index: 0 }); },
      showActionMenu: function () { return asyncResult(arguments, { index: 0 }); },
      openCustomDialog: function () { return Promise.resolve(1); },
      closeCustomDialog: function () { return Promise.resolve(); },
      updateCustomDialog: function () { return Promise.resolve(); }
    };
    var out = Object.create(null);
    var allKeys = Object.getOwnPropertyNames(nativeMod);
    for (var j = 0; j < allKeys.length; j++) {
      try {
        var pv = nativeMod[allKeys[j]];
        out[allKeys[j]] = typeof pv === 'function' ? pv.bind(nativeMod) : pv;
      } catch (_) {}
    }
    for (var i = 0; i < methods.length; i++) {
      (function (mn) {
        var retryViaRealUIContext = function (argsCopy) {
          if (_inPromptActionCall) return fallbacks[mn].apply(null, argsCopy);
          _inPromptActionCall = true;
          try {
            // Fast & safe ContainerScope sync retry: works even when jsUIContext_ohos.js already
            // unwrapped ComponentContent -> raw nodePtr (avoiding `nodePtr.getNodePtr is undefined`!).
            if (rawFns[mn] && G.__JSScopeUtil__ &&
                typeof G.__JSScopeUtil__.syncInstanceId === 'function' &&
                typeof G.__JSScopeUtil__.restoreInstanceId === 'function') {
              var syncIds = [0];
              try {
                var ru0 = tryResolveRealUIContext();
                if (ru0 && typeof ru0.instanceId_ === 'number' && ru0.instanceId_ >= 0 && syncIds.indexOf(ru0.instanceId_) < 0) {
                  syncIds.unshift(ru0.instanceId_);
                }
              } catch (_) {}
              for (var si = 0; si < syncIds.length; si++) {
                try {
                  G.__JSScopeUtil__.syncInstanceId(syncIds[si]);
                  try {
                    var rSync = rawFns[mn].apply(null, argsCopy);
                    if (rSync && typeof rSync.then === 'function') {
                      return rSync.catch(function () { return fallbacks[mn].apply(null, argsCopy); });
                    }
                    return rSync;
                  } finally {
                    G.__JSScopeUtil__.restoreInstanceId();
                  }
                } catch (_) {}
              }
            }
            // Only re-enter uiContext.getPromptAction()[mn] if argsCopy wasn't already unwrapped
            // from a ComponentContent (openCustomDialog/closeCustomDialog/updateCustomDialog require getNodePtr).
            var isCustomDlgMethod = (mn === 'openCustomDialog' || mn === 'closeCustomDialog' || mn === 'updateCustomDialog');
            var canReenterUic = !isCustomDlgMethod || (argsCopy && argsCopy[0] && typeof argsCopy[0].getNodePtr === 'function');
            if (canReenterUic) {
              var ru = tryResolveRealUIContext();
              if (ru && typeof ru.getPromptAction === 'function') {
                try {
                  var rpa = ru.getPromptAction();
                  if (rpa && rpa !== _fallbackPromptAction && typeof rpa[mn] === 'function' && !rpa[mn].__hapsimPaWrapped) {
                    var rr = rpa[mn].apply(rpa, argsCopy);
                    if (rr && typeof rr.then === 'function') {
                      return rr.catch(function () { return fallbacks[mn].apply(null, argsCopy); });
                    }
                    return rr;
                  }
                } catch (_) {}
              }
            }
            return fallbacks[mn].apply(null, argsCopy);
          } finally {
            _inPromptActionCall = false;
          }
        };
        var wrapped = function () {
          // 1. Inside UIContext retry: jsUIContext_ohos.js has already synced ContainerScope instanceId;
          //    invoke raw native promptAction directly so the real AceDialog/Toast renders!
          if (_inPromptActionCall) {
            if (rawFns[mn]) {
              try {
                var rIn = rawFns[mn].apply(null, arguments);
                if (rIn && typeof rIn.then === 'function') {
                  var aIn = arguments;
                  return rIn.catch(function () { return fallbacks[mn].apply(null, aIn); });
                }
                return rIn;
              } catch (_) {}
            }
            return fallbacks[mn].apply(null, arguments);
          }
          // 2. FAST PATH: Call raw native promptAction FIRST!
          //    When called from uiContext.getPromptAction().openCustomDialog() (WeChat lib_weui z90.ts:107,
          //    XHS ToastUtilInner.ts:79), jsUIContext_ohos.js already holds active ContainerScope instanceId.
          //    Calling ru.getPromptAction() first would re-enter jsUIContext_ohos.js, unwind restoreInstanceId(),
          //    and cause "UI execution context not found" silently swallowing all login dialogs & toasts!
          if (rawFns[mn]) {
            try {
              var rDirect = rawFns[mn].apply(null, arguments);
              if (rDirect && typeof rDirect.then === 'function') {
                var aDirect = arguments;
                return rDirect.catch(function () { return retryViaRealUIContext(aDirect); });
              }
              return rDirect;
            } catch (_) {}
          }
          // 3. Fallback when invoked directly outside UI scope (e.g. async timer/network callback):
          //    route once through real UIContext.getPromptAction() to sync instanceId.
          return retryViaRealUIContext(arguments);
        };
        wrapped.__hapsimPaWrapped = true;
        out[mn] = wrapped;
      })(methods[i]);
    }
    out.__hapsimPromptActionPatched = true;
    return out;
  }

  var _inRouterCall = false;
  function patchRouterModule(nativeMod) {
    if (!nativeMod || typeof nativeMod !== 'object') return getFallbackRouter();
    if (nativeMod.__hapsimRouterPatched) return nativeMod;
    var methods = [
      'pushUrl', 'replaceUrl', 'pushNamedRoute', 'replaceNamedRoute',
      'back', 'clear', 'getLength', 'getState', 'getParams',
      'getStateByIndex', 'getStateByUrl', 'showAlertBeforeBackPage', 'hideAlertBeforeBackPage',
      'enableAlertBeforeBackPage', 'disableAlertBeforeBackPage', 'push', 'replace'
    ];
    var fallbacks = {
      pushUrl: function () { return asyncResult(arguments, undefined); },
      replaceUrl: function () { return asyncResult(arguments, undefined); },
      pushNamedRoute: function () { return asyncResult(arguments, undefined); },
      replaceNamedRoute: function () { return asyncResult(arguments, undefined); },
      push: function () {},
      replace: function () {},
      back: function () {},
      clear: function () {},
      getLength: function () { return '1'; },
      getState: function () { return { index: 1, name: '', path: '' }; },
      getParams: function () { return {}; },
      getStateByIndex: function () { return undefined; },
      getStateByUrl: function () { return []; },
      showAlertBeforeBackPage: function () {},
      hideAlertBeforeBackPage: function () {},
      enableAlertBeforeBackPage: function () {},
      disableAlertBeforeBackPage: function () {}
    };
    var rawFns = Object.create(null);
    for (var ri = 0; ri < methods.length; ri++) {
      var rmn = methods[ri];
      try {
        if (typeof nativeMod[rmn] === 'function') {
          rawFns[rmn] = nativeMod[rmn].bind(nativeMod);
        }
      } catch (_) {}
    }
    var out = Object.create(null);
    var allKeys = Object.getOwnPropertyNames(nativeMod);
    for (var j = 0; j < allKeys.length; j++) {
      try {
        var pv = nativeMod[allKeys[j]];
        out[allKeys[j]] = typeof pv === 'function' ? pv.bind(nativeMod) : pv;
      } catch (_) {}
    }
    if (!out.RouterMode) {
      out.RouterMode = { Standard: 0, Single: 1 };
    }
    for (var i = 0; i < methods.length; i++) {
      (function (mn) {
        var retryWithUIContext = function (argsCopy) {
          if (_inRouterCall) return fallbacks[mn].apply(null, argsCopy);
          _inRouterCall = true;
          try {
            if (rawFns[mn] && G.__JSScopeUtil__ &&
                typeof G.__JSScopeUtil__.syncInstanceId === 'function' &&
                typeof G.__JSScopeUtil__.restoreInstanceId === 'function') {
              var syncIds = [0];
              try {
                var ru0 = tryResolveRealUIContext();
                if (ru0 && typeof ru0.instanceId_ === 'number' && ru0.instanceId_ >= 0 && syncIds.indexOf(ru0.instanceId_) < 0) {
                  syncIds.unshift(ru0.instanceId_);
                }
              } catch (_) {}
              for (var si = 0; si < syncIds.length; si++) {
                try {
                  G.__JSScopeUtil__.syncInstanceId(syncIds[si]);
                  try {
                    var rSync = rawFns[mn].apply(null, argsCopy);
                    if (rSync && typeof rSync.then === 'function') {
                      return rSync.catch(function () { return fallbacks[mn].apply(null, argsCopy); });
                    }
                    return rSync;
                  } finally {
                    G.__JSScopeUtil__.restoreInstanceId();
                  }
                } catch (_) {}
              }
            }
            var ru = tryResolveRealUIContext();
            if (ru && typeof ru.getRouter === 'function') {
              try {
                var rrt = ru.getRouter();
                if (rrt && rrt !== _fallbackRouter && typeof rrt[mn] === 'function' && !rrt[mn].__hapsimRtWrapped) {
                  var rr = rrt[mn].apply(rrt, argsCopy);
                  if (rr && typeof rr.then === 'function') {
                    return rr.catch(function () { return fallbacks[mn].apply(null, argsCopy); });
                  }
                  return rr;
                }
              } catch (_) {}
            }
            return fallbacks[mn].apply(null, argsCopy);
          } finally {
            _inRouterCall = false;
          }
        };
        var wrapped = function () {
          if (_inRouterCall) {
            if (rawFns[mn]) {
              try {
                var rIn = rawFns[mn].apply(null, arguments);
                if (rIn && typeof rIn.then === 'function') {
                  var aIn = arguments;
                  return rIn.catch(function () { return fallbacks[mn].apply(null, aIn); });
                }
                return rIn;
              } catch (_) {}
            }
            return fallbacks[mn].apply(null, arguments);
          }
          if (rawFns[mn]) {
            try {
              var rDirect = rawFns[mn].apply(null, arguments);
              if (rDirect && typeof rDirect.then === 'function') {
                var aDirect = arguments;
                return rDirect.catch(function () { return retryWithUIContext(aDirect); });
              }
              return rDirect;
            } catch (_) {}
          }
          return retryWithUIContext(arguments);
        };
        wrapped.__hapsimRtWrapped = true;
        out[mn] = wrapped;
      })(methods[i]);
    }
    out.__hapsimRouterPatched = true;
    return out;
  }

  // Native Previewer modules that we MUST delegate to real Previewer dylibs (with targeted patches)
  // Note: Do NOT eagerly preload or re-wrap AbilityStageContext/AbilityContext here (they inherit
  // from Context.prototype via `extends Context`; eager preloading them conflicts with multi-HSP
  // apps during LoadSystemModule(application.AbilityStageContext)).
  function patchAudioModule(mod) {
    if (!mod || typeof mod !== 'object' || mod.__hapsimAudioPatched) return mod;
    var origGetMgr = typeof mod.getAudioManager === 'function' ? mod.getAudioManager.bind(mod) : null;
    if (!origGetMgr) return mod;
    function wrapSafeOff(obj) {
      if (!obj || typeof obj !== 'object' || obj.__hapsimSafeOff) return obj;
      try {
        if (typeof obj.off === 'function') {
          Object.defineProperty(obj, 'off', {
            value: function () { return undefined; },
            writable: true, enumerable: false, configurable: true
          });
        }
        Object.defineProperty(obj, '__hapsimSafeOff', { value: true, enumerable: false });
      } catch (_) {}
      return obj;
    }
    var wrappedGetMgr = function () {
      var mgr = origGetMgr.apply(null, arguments);
      if (mgr && typeof mgr === 'object' && !mgr.__hapsimAudioMgrPatched) {
        try {
          if (typeof mgr.getRoutingManager === 'function') {
            var origGetRouting = mgr.getRoutingManager.bind(mgr);
            Object.defineProperty(mgr, 'getRoutingManager', {
              value: function () { return wrapSafeOff(origGetRouting.apply(null, arguments)); },
              writable: true, enumerable: false, configurable: true
            });
          }
          if (typeof mgr.getStreamManager === 'function') {
            var origGetStream = mgr.getStreamManager.bind(mgr);
            Object.defineProperty(mgr, 'getStreamManager', {
              value: function () { return wrapSafeOff(origGetStream.apply(null, arguments)); },
              writable: true, enumerable: false, configurable: true
            });
          }
          Object.defineProperty(mgr, '__hapsimAudioMgrPatched', { value: true, enumerable: false });
        } catch (_) {}
      }
      return mgr;
    };
    try {
      Object.defineProperty(mod, 'getAudioManager', { value: wrappedGetMgr, writable: true, enumerable: true, configurable: true });
      Object.defineProperty(mod, '__hapsimAudioPatched', { value: true, enumerable: false });
    } catch (_) {
      return new Proxy(mod, {
        get: function (t, p) {
          if (p === '__hapsimAudioPatched') return true;
          if (p === 'getAudioManager') return wrappedGetMgr;
          var v = Reflect.get(t, p, t);
          return typeof v === 'function' ? v.bind(t) : v;
        }
      });
    }
    return mod;
  }

  var NATIVE_PASSTHROUGH_PATCH = {
    'window': patchWindowModule,
    'promptAction': patchPromptActionModule,
    'router': patchRouterModule,
    'application.WindowStage': patchWindowStageModule,
    'application.Context': makeContextModulePatcher('Context'),
    'application.ApplicationContext': makeContextModulePatcher('ApplicationContext'),
    'application.AbilityContext': makeContextModulePatcher('AbilityContext'),
    'app.ability.UIAbility': patchUIAbilityModule,
    'application.Ability': patchUIAbilityModule,
    'app.ability.application': patchApplicationModule,
    'arkui.advanced.Dialog': patchAdvancedDialogModule,
    'multimedia.audio': patchAudioModule
  };

  // Cycle-safe requireNapi / hosMockFunc dispatch:
  // Separates the original re-entrant C++ `baseNativeRequireNapi` from any JS wrappers
  // assigned later (e.g. Previewer jsMockSystemPlugin OR commercial app AOP hooks like
  // app SystemPreloader: `const prev = globalThis.requireNapi; globalThis.requireNapi = (...a) => prev(...a)`).
  // Tracking `activeLaterRequireNapis` guarantees zero infinite recursion / stack overflow!
  var baseNativeRequireNapi = typeof G.requireNapi === 'function' ? G.requireNapi : null;
  var laterRequireNapis = [];
  var activeLaterRequireNapis = [];

  var baseNativeHosMockFunc = typeof G.hosMockFunc === 'function' ? G.hosMockFunc : null;
  var laterHosMockFuncs = [];
  var activeLaterHosMockFuncs = [];

  function invokeOrigRequireNapi(thisArg, args) {
    for (var i = laterRequireNapis.length - 1; i >= 0; i--) {
      var fn = laterRequireNapis[i];
      if (activeLaterRequireNapis.indexOf(fn) === -1) {
        activeLaterRequireNapis.push(fn);
        try {
          return fn.apply(thisArg, args);
        } finally {
          activeLaterRequireNapis.pop();
        }
      }
    }
    if (baseNativeRequireNapi) {
      return baseNativeRequireNapi.apply(thisArg, args);
    }
    return undefined;
  }

  function invokeOrigHosMockFunc(thisArg, args) {
    for (var i = laterHosMockFuncs.length - 1; i >= 0; i--) {
      var fn = laterHosMockFuncs[i];
      if (activeLaterHosMockFuncs.indexOf(fn) === -1) {
        activeLaterHosMockFuncs.push(fn);
        try {
          return fn.apply(thisArg, args);
        } finally {
          activeLaterHosMockFuncs.pop();
        }
      }
    }
    if (baseNativeHosMockFunc) {
      return baseNativeHosMockFunc.apply(thisArg, args);
    }
    return undefined;
  }

  function hapsimHosMockFunc(modName) {
    var name = String(modName || '').replace(/^@?hms[:.]/, '');
    var poly = getHmsPolyfill(name);
    if (poly !== undefined) return poly;
    if (laterHosMockFuncs.length > 0 || baseNativeHosMockFunc) {
      try {
        var r = invokeOrigHosMockFunc(this, [name]);
        if (r !== undefined && r !== null) return r;
      } catch (_) {}
    }
    logMissing('@hms.' + name, 'module');
    return makeFallbackModuleObject('@hms.' + name);
  }

  function patchMmkvForNativeWebView(rawName, modObj) {
    if (!modObj || (typeof modObj !== 'object' && typeof modObj !== 'function')) return modObj;
    if (modObj.__hapsimMmkvWebViewPatched) return modObj;
    var cleanApp = String(rawName || '').replace(/^.*\/|\.(?:so|dylib)$/gi, '').replace(/^lib/, '').toLowerCase();
    if (cleanApp !== 'mmkv') return modObj;
    if (!getHapsimWebView() || G.__hapsimKeepXWeb) return modObj;
    var XWEB_DISABLE_KEY = 'xweb_debug_disable_xweb';
    var explicitOverride = undefined;
    var loggedOnce = false;
    function extractKeyArg(args) {
      if (args.length >= 2 && typeof args[1] === 'string') return args[1];
      if (args.length >= 1 && typeof args[0] === 'string') return args[0];
      return '';
    }
    try {
      var origContains = typeof modObj.containsKey === 'function' ? modObj.containsKey : null;
      var origDecodeBool = typeof modObj.decodeBool === 'function' ? modObj.decodeBool : null;
      var origEncodeBool = typeof modObj.encodeBool === 'function' ? modObj.encodeBool : null;
      var wrappedContains = origContains ? function () {
        if (extractKeyArg(arguments) === XWEB_DISABLE_KEY && !G.__hapsimKeepXWeb) {
          return true;
        }
        return origContains.apply(modObj, arguments);
      } : null;
      var wrappedDecodeBool = origDecodeBool ? function () {
        if (extractKeyArg(arguments) === XWEB_DISABLE_KEY && !G.__hapsimKeepXWeb) {
          if (!loggedOnce) {
            loggedOnce = true;
            logInfo('mmkv: auto-enabled xweb_debug_disable_xweb=true -> routing WeChat WebView to official ArkWeb/WKWebView bridge');
          }
          return explicitOverride !== undefined ? explicitOverride : true;
        }
        return origDecodeBool.apply(modObj, arguments);
      } : null;
      var wrappedEncodeBool = origEncodeBool ? function () {
        if (extractKeyArg(arguments) === XWEB_DISABLE_KEY) {
          var valIdx = (arguments.length >= 3 && typeof arguments[1] === 'string') ? 2 : 1;
          if (typeof arguments[valIdx] === 'boolean') explicitOverride = arguments[valIdx];
        }
        return origEncodeBool.apply(modObj, arguments);
      } : null;

      var wrapper = Object.create(null);
      var allNames = Object.getOwnPropertyNames(modObj);
      for (var i = 0; i < allNames.length; i++) {
        var pn = allNames[i];
        try {
          var pv = modObj[pn];
          wrapper[pn] = typeof pv === 'function' ? pv.bind(modObj) : pv;
        } catch (_) {}
      }
      if (wrappedContains) wrapper.containsKey = wrappedContains;
      if (wrappedDecodeBool) wrapper.decodeBool = wrappedDecodeBool;
      if (wrappedEncodeBool) wrapper.encodeBool = wrappedEncodeBool;
      wrapper.__hapsimMmkvWebViewPatched = true;
      logInfo('Patched app NAPI mmkv (wrapper, keys=' + allNames.length + ') for native WKWebView routing');
      return wrapper;
    } catch (e) {
      logInfo('mmkv patch warn: ' + String(e));
    }
    return modObj;
  }

  function hapsimRequireNapi(moduleName, isAppModule, path) {
    var raw = String(moduleName || '');

    // App native .so modules (isAppModule === true) always go straight to Previewer / elf-musl-core bridge!
    if (isAppModule) {
      if (laterRequireNapis.length > 0 || baseNativeRequireNapi) {
        try {
          var appMod = invokeOrigRequireNapi(this, arguments);
          if (appMod !== undefined && appMod !== null) {
            return patchMmkvForNativeWebView(raw, appMod);
          }
        } catch (e) {
          logMissing('app-so:' + raw, 'error:' + String(e));
        }
      }
      logMissing('app-so:' + raw, 'unavailable');
      return makeFallbackModuleObject('app-so:' + raw);
    }

    // 1. Check HMS modules (ArkCompiler passes moduleName='security.safetyDetect', isApp=false, path='hms'!)
    if (String(path || '') === 'hms' || raw.indexOf('hms.') === 0 || raw.indexOf('@hms:') === 0 || raw.indexOf('@hms.') === 0) {
      var hmsClean = raw.replace(/^@?hms[:.]/, '');
      var hmsPoly = getHmsPolyfill(hmsClean);
      if (hmsPoly !== undefined) return hmsPoly;
      if (laterRequireNapis.length > 0 || baseNativeRequireNapi) {
        try {
          var nativeHms = invokeOrigRequireNapi(this, arguments);
          if (nativeHms !== undefined && nativeHms !== null) return nativeHms;
        } catch (_) {}
      }
      return hapsimHosMockFunc(hmsClean);
    }

    var clean = raw.replace(/^@?ohos[:.]/, '');

    // 2. Targeted wrappers over real Previewer native dylibs (window, WindowStage)
    if (Object.prototype.hasOwnProperty.call(NATIVE_PASSTHROUGH_PATCH, clean)) {
      var nativeObj = (laterRequireNapis.length > 0 || baseNativeRequireNapi) ? invokeOrigRequireNapi(this, arguments) : undefined;
      if (nativeObj !== undefined && nativeObj !== null) {
        recordHit('@ohos.' + clean + '(patched)');
        return NATIVE_PASSTHROUGH_PATCH[clean](nativeObj);
      }
    }

    // 3. Our high-fidelity P0/P1 @ohos.* polyfills take precedence over Previewer's empty jsMockSystemPlugin,
    //    while inheriting any extra enum/export names from Previewer's base mock to satisfy ESM named imports!
    if (Object.prototype.hasOwnProperty.call(OHOS_MODULES, clean)) {
      var baseObj = undefined;
      if (!ohosCache[clean] && (laterRequireNapis.length > 0 || baseNativeRequireNapi)) {
        try { baseObj = invokeOrigRequireNapi(this, arguments); } catch (_) {}
      }
      return getOhosPolyfill(clean, baseObj);
    }

    // 3.5 Also check HMS modules BEFORE falling back to native/mock (some apps & preloaders call
    //     requireNapi('security.safetyDetect') without 'hms.' prefix or path='hms'!)
    if (Object.prototype.hasOwnProperty.call(HMS_MODULES, clean)) {
      return getHmsPolyfill(clean);
    }

    // 4. Delegate to Previewer's real native dylibs + built-in jsMockSystemPlugin
    if (laterRequireNapis.length > 0 || baseNativeRequireNapi) {
      try {
        var res = invokeOrigRequireNapi(this, arguments);
        if (res !== undefined && res !== null) {
          return res;
        }
      } catch (e) {
        logMissing('@ohos.' + clean, 'native_throw:' + String(e));
      }
    }

    // 5. Final safety net: plain JSObject backed by SafeProxy prototype
    logMissing('@ohos.' + clean, 'module');
    return makeFallbackModuleObject('@ohos.' + clean);
  }

  function isHostMockRequireNapi(fn) {
    if (typeof fn !== 'function') return false;
    try {
      var s = Function.prototype.toString.call(fn);
      if (s.indexOf('[native code]') >= 0) return true;
      if (s.indexOf('jsMockSystemPlugin') >= 0 || s.indexOf('mockRequireNapi') >= 0 || s.indexOf('hosMockFunc') >= 0) return true;
    } catch (_) {}
    return false;
  }

  // Install sticky property trap on globalThis.requireNapi so even if
  // jsMockSystemPlugin reassigns globalThis.requireNapi AFTER us, we stay on top!
  // IMPORTANT: Never push third-party app AOP wrappers (e.g. app SystemPreloader's
  // Lazy Proxy `const prev = globalThis.requireNapi; globalThis.requireNapi = wrapper`)
  // underneath hapsimRequireNapi, or calling `prev(mod)` from inside the Lazy Proxy's
  // get-trap loops back into `wrapper` and overflows the 8MB stack!
  function installRequireNapiTrap() {
    try {
      var desc = Object.getOwnPropertyDescriptor(G, 'requireNapi');
      if (!desc || desc.configurable !== false) {
        Object.defineProperty(G, 'requireNapi', {
          configurable: true,
          enumerable: true,
          get: function () { return hapsimRequireNapi; },
          set: function (fn) {
            if (typeof fn === 'function' && fn !== hapsimRequireNapi && fn !== baseNativeRequireNapi) {
              if (isHostMockRequireNapi(fn)) {
                var idx = laterRequireNapis.indexOf(fn);
                if (idx !== -1) laterRequireNapis.splice(idx, 1);
                laterRequireNapis.push(fn);
              }
            }
          }
        });
      } else {
        G.requireNapi = hapsimRequireNapi;
      }
    } catch (_) {
      try { G.requireNapi = hapsimRequireNapi; } catch (__) {}
    }

    // Also install sticky hosMockFunc (used directly by jsMockSystemPlugin for @hms:*)
    try {
      var hdesc = Object.getOwnPropertyDescriptor(G, 'hosMockFunc');
      if (!hdesc || hdesc.configurable !== false) {
        Object.defineProperty(G, 'hosMockFunc', {
          configurable: true,
          enumerable: true,
          get: function () { return hapsimHosMockFunc; },
          set: function (fn) {
            if (typeof fn === 'function' && fn !== hapsimHosMockFunc && fn !== baseNativeHosMockFunc) {
              if (isHostMockRequireNapi(fn)) {
                var hidx = laterHosMockFuncs.indexOf(fn);
                if (hidx !== -1) laterHosMockFuncs.splice(hidx, 1);
                laterHosMockFuncs.push(fn);
              }
            }
          }
        });
      } else {
        G.hosMockFunc = hapsimHosMockFunc;
      }
    } catch (_) {
      try { G.hosMockFunc = hapsimHosMockFunc; } catch (__) {}
    }
  }

  // 9. Native XComponent / XComponentController Video Surface Bridge (hapsim_video)
  // Replaces Previewer's gray "Preview not available for this component." mock
  // with a real ArkUI Stack bound to the RenderService CPU Skia video compositor,
  // and bridges libraryname ELF players (libAemonPlayerNapi / libttplayer) via __NATIVE_XCOMPONENT_OBJ__.
  var _hapsimVideoModCache = undefined;
  var _xcBridgeInstalled = false;
  var _xcFallbackSid = 900000;
  var _xcAttachedMap = Object.create(null);

  function getHapsimVideoMod() {
    if (_hapsimVideoModCache) return _hapsimVideoModCache;
    try {
      if (typeof baseNativeRequireNapi === 'function') {
        var m = baseNativeRequireNapi('hapsim_video', false);
        if (m && typeof m.allocSurfaceId === 'function' && typeof m.bindCurrentNode === 'function' &&
            typeof m.getStats === 'function') {
          var st = m.getStats();
          if (st && typeof st === 'object' && typeof st.boundSurfaces === 'number') {
            _hapsimVideoModCache = m;
            return m;
          }
        }
      }
    } catch (_) {}
    return null;
  }

  function installXComponentControllerPolyfill() {
    if (G.__hapsimXcCtrlPatched) return;
    var hv = getHapsimVideoMod();
    if (!hv) return;
    try {
      function HapsimXComponentController() {
        var mod = getHapsimVideoMod();
        this.__hapsimSid = mod ? String(mod.allocSurfaceId()) : String(++_xcFallbackSid);
        this.__hapsimW = CFG.width || 1080;
        this.__hapsimH = CFG.height || 2340;
        this.__hapsimCtx = {};
        this.__hapsimLock = false;
        this.__hapsimSurfaceCreatedFired = false;
      }
      HapsimXComponentController.prototype.getXComponentSurfaceId = function () {
        if (!this.__hapsimSid) {
          var mod = getHapsimVideoMod();
          this.__hapsimSid = mod ? String(mod.allocSurfaceId()) : String(++_xcFallbackSid);
        }
        return String(this.__hapsimSid);
      };
      HapsimXComponentController.prototype.getXComponentContext = function () {
        return this.__hapsimCtx || {};
      };
      HapsimXComponentController.prototype.setXComponentSurfaceSize = function (sz) {
        if (sz && typeof sz === 'object') {
          var w = Number(sz.surfaceWidth) || this.__hapsimW || 1080;
          var h = Number(sz.surfaceHeight) || this.__hapsimH || 1920;
          this.__hapsimW = w;
          this.__hapsimH = h;
          var mod = getHapsimVideoMod();
          if (mod && typeof mod.setSurfaceSize === 'function') {
            try { mod.setSurfaceSize(this.getXComponentSurfaceId(), Math.round(w), Math.round(h)); } catch (_) {}
          }
        }
      };
      HapsimXComponentController.prototype.setXComponentSurfaceRect = function (rect) {
        if (rect && typeof rect === 'object') {
          var w = Number(rect.surfaceWidth) || this.__hapsimW || 1080;
          var h = Number(rect.surfaceHeight) || this.__hapsimH || 1920;
          this.__hapsimW = w;
          this.__hapsimH = h;
          var mod = getHapsimVideoMod();
          if (mod && typeof mod.setSurfaceSize === 'function') {
            try { mod.setSurfaceSize(this.getXComponentSurfaceId(), Math.round(w), Math.round(h)); } catch (_) {}
          }
        }
      };
      HapsimXComponentController.prototype.getXComponentSurfaceRect = function () {
        return {
          offsetX: 0,
          offsetY: 0,
          surfaceWidth: this.__hapsimW || CFG.width || 1080,
          surfaceHeight: this.__hapsimH || CFG.height || 2340
        };
      };
      HapsimXComponentController.prototype.setXComponentSurfaceRotation = function (rot) {
        if (rot && typeof rot === 'object') this.__hapsimLock = !!rot.lock;
      };
      HapsimXComponentController.prototype.getXComponentSurfaceRotation = function () {
        return { lock: !!this.__hapsimLock };
      };
      HapsimXComponentController.prototype.startImageAnalyzer = function () { return Promise.resolve(); };
      HapsimXComponentController.prototype.stopImageAnalyzer = function () {};
      HapsimXComponentController.prototype.onSurfaceCreated = function () {};
      HapsimXComponentController.prototype.onSurfaceChanged = function () {};
      HapsimXComponentController.prototype.onSurfaceDestroyed = function () {};

      var replacedCtrl = false;
      try {
        Object.defineProperty(G, 'XComponentController', {
          value: HapsimXComponentController,
          writable: true,
          enumerable: true,
          configurable: true
        });
        replacedCtrl = (G.XComponentController === HapsimXComponentController);
      } catch (_) {}
      if (!replacedCtrl) {
        try {
          G.XComponentController = HapsimXComponentController;
          replacedCtrl = (G.XComponentController === HapsimXComponentController);
        } catch (_) {}
      }
      if (!replacedCtrl && typeof G.XComponentController === 'function' && G.XComponentController.prototype) {
        var origP = G.XComponentController.prototype;
        var methods = [
          'getXComponentSurfaceId', 'getXComponentContext', 'setXComponentSurfaceSize',
          'setXComponentSurfaceRect', 'getXComponentSurfaceRect', 'setXComponentSurfaceRotation',
          'getXComponentSurfaceRotation', 'startImageAnalyzer', 'stopImageAnalyzer'
        ];
        for (var mi = 0; mi < methods.length; mi++) {
          try {
            Object.defineProperty(origP, methods[mi], {
              value: HapsimXComponentController.prototype[methods[mi]],
              writable: true,
              enumerable: true,
              configurable: true
            });
          } catch (_) {
            try { origP[methods[mi]] = HapsimXComponentController.prototype[methods[mi]]; } catch (__) {}
          }
        }
        origP.__hapsimXcProtoPatched = true;
        replacedCtrl = true;
      }
      if (!G.XComponentType) {
        G.XComponentType = { SURFACE: 0, COMPONENT: 1, TEXTURE: 2, NODE: 3 };
      }
      if (replacedCtrl) {
        G.__hapsimXcCtrlPatched = true;
        logInfo('Installed XComponentController bridge (hapsim_video)');
      }
    } catch (e) {
      logInfo('XComponentController bridge warn: ' + String(e));
    }
  }

  function installXComponentVideoBridge() {
    installXComponentControllerPolyfill();
    if (_xcBridgeInstalled) return;
    var hv = getHapsimVideoMod();
    if (!hv) return;
    if (!G.Stack || typeof G.Stack.create !== 'function' || typeof G.Stack.pop !== 'function') return;
    try {
      var origXComponent = G.XComponent;
      // ArkUI `XComponent` in SURFACE / TEXTURE mode is an ATOMIC LEAF component:
      // ets2abc does NOT emit `XComponent.pop()` (verified on Douyin PlayerView & SimVideoView).
      // Using a container (`Stack.create()`) without `pop()` both leaves the container open
      // on ViewStackProcessor (swallowing sibling overlay UI!) AND meant anything placed in
      // `XComponent.pop()` (onLoad, onSurfaceCreated, onAreaChange, onDisAppear) NEVER ran!
      // Mirror `installArkUIWebBridge`: use an atomic leaf host (`Blank` / `Image`) for
      // surface/texture XComponents and only use `Stack` for pure `component` containers.
      var leafComp = (G.Blank && typeof G.Blank.create === 'function')
        ? G.Blank
        : ((G.Image && typeof G.Image.create === 'function') ? G.Image : G.Stack);
      var leafIsContainer = (leafComp === G.Stack);

      var xcContainerStack = [];
      var activeXcFrame = null;
      var activeXcGen = 0;
      var _xcLoadedMap = Object.create(null);
      var dpr = (CFG.density || 480) / 160;

      function getCurrentXcFrame() {
        if (activeXcFrame) return activeXcFrame;
        return xcContainerStack.length > 0 ? xcContainerStack[xcContainerStack.length - 1] : null;
      }

      function getActiveHostComp() {
        var f = getCurrentXcFrame();
        if (f && f.hostComp) return f.hostComp;
        return leafComp || G.Stack;
      }

      function flushXcLoad(frame) {
        if (!frame || frame.destroyed || frame.isPureComponent) return;
        var loadKey = (frame.id || '') + '|' + frame.sid + '|' + (frame.libName || '');
        if (frame.onLoadCb && !frame.__loadFired && !_xcLoadedMap[loadKey]) {
          frame.__loadFired = true;
          _xcLoadedMap[loadKey] = true;
          logInfo('XComponent firing onLoad id=' + frame.id + ' sid=' + frame.sid + ' lib=' + frame.libName);
          try {
            frame.onLoadCb(frame.ctx || {});
          } catch (le) {
            logInfo('XComponent onLoad err (' + frame.id + '): ' + String(le));
          }
        }
        if (frame.ctrl && typeof frame.ctrl.onSurfaceCreated === 'function' && !frame.ctrl.__hapsimSurfaceCreatedFired) {
          frame.ctrl.__hapsimSurfaceCreatedFired = true;
          try {
            frame.ctrl.onSurfaceCreated(frame.sid);
          } catch (se) {
            logInfo('XComponent onSurfaceCreated err (' + frame.id + '): ' + String(se));
          }
        }
      }

      var xcApi = {
        create: function (opts) {
          var o = (opts && typeof opts === 'object') ? opts : {};
          var id = String(o.id || '');
          var libName = String(o.libraryname || '');
          var ctrl = (o.controller && typeof o.controller === 'object') ? o.controller : null;
          var xtype = o.type;
          var isPureComponent = (xtype === 1 || xtype === 'component');

          var sid = '';
          if (ctrl && typeof ctrl.getXComponentSurfaceId === 'function') {
            try { sid = String(ctrl.getXComponentSurfaceId() || ''); } catch (_) {}
          }
          if (!sid || sid === '0') {
            sid = String(hv.allocSurfaceId());
            if (ctrl) { try { ctrl.__hapsimSid = sid; } catch (_) {} }
          }
          var w = (ctrl && ctrl.__hapsimW > 0) ? Math.round(ctrl.__hapsimW) : (CFG.width || 1080);
          var h = (ctrl && ctrl.__hapsimH > 0) ? Math.round(ctrl.__hapsimH) : (CFG.height || 2340);

          var hostComp = isPureComponent ? G.Stack : leafComp;
          var hostIsContainer = isPureComponent ? true : leafIsContainer;

          if (hostComp === G.Image) {
            hostComp.create('');
          } else {
            hostComp.create();
          }
          if (!isPureComponent) {
            // Native ArkUI XComponent defaults to filling its parent container even when
            // the app (e.g. Douyin PlayerView) does not chain explicit .width/.height.
            try {
              if (typeof hostComp.width === 'function') hostComp.width('100%');
              if (typeof hostComp.height === 'function') hostComp.height('100%');
              if (typeof hostComp.backgroundColor === 'function') hostComp.backgroundColor('#000000');
            } catch (_) {}
            try { hv.bindCurrentNode(sid, w, h); } catch (_) {}
          }

          var ctx = (ctrl && ctrl.__hapsimCtx) ? ctrl.__hapsimCtx : {};
          var attachKey = sid + '|' + libName;
          var newlyAttached = false;
          if (libName && typeof hv.attachXComponentLibrary === 'function') {
            if (_xcAttachedMap[attachKey]) {
              ctx = _xcAttachedMap[attachKey];
            } else {
              try {
                ctx = hv.attachXComponentLibrary(id, sid, libName, w, h) || {};
                _xcAttachedMap[attachKey] = ctx;
                newlyAttached = true;
              } catch (e) {
                logInfo('XComponent attachXComponentLibrary err (' + libName + '): ' + String(e));
              }
            }
            if (ctrl) { try { ctrl.__hapsimCtx = ctx; } catch (_) {} }
          }

          var frame = {
            id: id,
            sid: sid,
            libName: libName,
            ctrl: ctrl,
            w: w,
            h: h,
            ctx: ctx,
            hostComp: hostComp,
            hostIsContainer: hostIsContainer,
            isPureComponent: isPureComponent,
            newlyAttached: newlyAttached,
            appeared: true,
            destroyTimer: null,
            destroyed: false,
            __loadFired: false,
            onLoadCb: null,
            onDestroyCb: null,
            userAppear: null,
            userDisAppear: null,
            userAreaChange: null
          };

          function destroyXcNow() {
            if (frame.destroyTimer) {
              try { if (typeof G.clearTimeout === 'function') G.clearTimeout(frame.destroyTimer); } catch (_) {}
              frame.destroyTimer = null;
            }
            if (frame.destroyed) return;
            frame.destroyed = true;
            var lk = (frame.id || '') + '|' + frame.sid + '|' + (frame.libName || '');
            delete _xcLoadedMap[lk];
            if (frame.libName) delete _xcAttachedMap[frame.sid + '|' + frame.libName];
            if (typeof hv.unbindSurface === 'function') {
              try { hv.unbindSurface(frame.sid); } catch (_) {}
            }
            if (frame.onDestroyCb) {
              try { frame.onDestroyCb(); } catch (_) {}
            }
            if (frame.ctrl && typeof frame.ctrl.onSurfaceDestroyed === 'function') {
              try { frame.ctrl.onSurfaceDestroyed(frame.sid); } catch (_) {}
            }
          }

          if (!isPureComponent) {
            if (typeof hostComp.onAreaChange === 'function') {
              try {
                hostComp.onAreaChange(function (oldArea, newArea) {
                  if (newArea && typeof newArea.width === 'number' && typeof newArea.height === 'number' &&
                      newArea.width > 0 && newArea.height > 0) {
                    var pxW = Math.round(newArea.width * dpr);
                    var pxH = Math.round(newArea.height * dpr);
                    if (pxW !== frame.w || pxH !== frame.h) {
                      frame.w = pxW;
                      frame.h = pxH;
                      if (frame.ctrl) {
                        frame.ctrl.__hapsimW = pxW;
                        frame.ctrl.__hapsimH = pxH;
                      }
                      if (typeof hv.setSurfaceSize === 'function') {
                        try { hv.setSurfaceSize(frame.sid, pxW, pxH); } catch (_) {}
                      }
                      if (frame.ctrl && typeof frame.ctrl.onSurfaceChanged === 'function') {
                        try {
                          frame.ctrl.onSurfaceChanged(frame.sid, {
                            offsetX: 0, offsetY: 0, surfaceWidth: pxW, surfaceHeight: pxH
                          });
                        } catch (_) {}
                      }
                    }
                  }
                  if (frame.userAreaChange) {
                    try { frame.userAreaChange(oldArea, newArea); } catch (_) {}
                  }
                });
              } catch (_) {}
            }
            if (typeof hostComp.onAppear === 'function') {
              try {
                hostComp.onAppear(function () {
                  frame.appeared = true;
                  if (frame.destroyTimer) {
                    try { if (typeof G.clearTimeout === 'function') G.clearTimeout(frame.destroyTimer); } catch (_) {}
                    frame.destroyTimer = null;
                    logInfo('XComponent reparented/reappeared within grace window id=' + frame.id + ' sid=' + frame.sid);
                  }
                  if (frame.userAppear) {
                    try { frame.userAppear(); } catch (_) {}
                  }
                });
              } catch (_) {}
            }
            if (typeof hostComp.onDisAppear === 'function') {
              try {
                hostComp.onDisAppear(function () {
                  frame.appeared = false;
                  // BuilderNode<XComponent> (e.g. WeChat Skyline oh_flutter_skyline_1) detaches from
                  // old NodeContainer and immediately re-attaches to the next page's NodeContainer
                  // during page transitions. Defer unbindSurface/OnSurfaceDestroyed across a 5s grace
                  // window so reparenting cancels destroy on onAppear without killing the live EGLSurface!
                  if (!frame.destroyed) {
                    if (frame.destroyTimer) {
                      try { if (typeof G.clearTimeout === 'function') G.clearTimeout(frame.destroyTimer); } catch (_) {}
                    }
                    if (typeof G.setTimeout === 'function') {
                      frame.destroyTimer = G.setTimeout(function () {
                        frame.destroyTimer = null;
                        if (!frame.appeared && !frame.destroyed) {
                          destroyXcNow();
                        }
                      }, 5000);
                    } else {
                      destroyXcNow();
                    }
                  }
                  if (frame.userDisAppear) {
                    try { frame.userDisAppear(); } catch (_) {}
                  }
                });
              } catch (_) {}
            }
          }

          activeXcFrame = frame;
          var myGen = ++activeXcGen;
          if (hostIsContainer) {
            xcContainerStack.push(frame);
          }

          // Schedule microtask to flush onLoad / onSurfaceCreated AFTER synchronous chained
          // modifiers (.onLoad / .onDestroy / .alignRules / .id) inside observeComponentCreation2,
          // without relying on XComponent.pop() (which ets2abc omits for leaf XComponents).
          Promise.resolve().then(function () {
            if (activeXcGen === myGen && activeXcFrame === frame) {
              activeXcFrame = null;
            }
            flushXcLoad(frame);
          });
        },
        onLoad: function (cb) {
          var top = getCurrentXcFrame();
          if (top && typeof cb === 'function') {
            top.onLoadCb = cb;
            // If create()'s microtask already flushed before onLoad was attached, fire now.
            if (!top.__loadFired && !top.isPureComponent && activeXcFrame !== top) {
              Promise.resolve().then(function () { flushXcLoad(top); });
            }
          }
        },
        onDestroy: function (cb) {
          var top = getCurrentXcFrame();
          if (top && typeof cb === 'function') top.onDestroyCb = cb;
        },
        onAppear: function (cb) {
          var top = getCurrentXcFrame();
          if (top && typeof cb === 'function') top.userAppear = cb;
        },
        onDisAppear: function (cb) {
          var top = getCurrentXcFrame();
          if (top && typeof cb === 'function') top.userDisAppear = cb;
        },
        onAreaChange: function (cb) {
          var top = getCurrentXcFrame();
          if (top && typeof cb === 'function') top.userAreaChange = cb;
        },
        enableAnalyzer: function () {},
        enableSecure: function () {},
        hdrBrightness: function () {},
        attributeModifier: function (mod) {
          if (!mod || typeof mod !== 'object') return;
          var hc = getActiveHostComp();
          var selfApi = this;
          // Apply attributeModifier directly through a safe proxy onto XComponent/hostComp rather
          // than delegating to hostComp.attributeModifier(safeMod), which throws
          // `undefined is not callable` inside OHOS 6.0 arkComponent.js:5748 on BuilderNode frames
          // (e.g. Kuaishou GothamContentFrame.ts:241) and silently drops modifier attributes!
          if (typeof mod.applyNormalAttribute === 'function') {
            try {
              var instProxy = new Proxy({}, {
                get: function (_t, p) {
                  if (typeof p === 'string') {
                    if (selfApi && p !== 'attributeModifier' && typeof selfApi[p] === 'function') {
                      return function () {
                        try { selfApi[p].apply(selfApi, arguments); } catch (_) {}
                        return instProxy;
                      };
                    }
                    if (hc && p !== 'attributeModifier' && typeof hc[p] === 'function') {
                      return function () {
                        try { hc[p].apply(hc, arguments); } catch (_) {}
                        return instProxy;
                      };
                    }
                    return function () { return instProxy; };
                  }
                  return undefined;
                }
              });
              mod.applyNormalAttribute(instProxy);
            } catch (_) {}
          }
        },
        renderFit: function (fit) {
          var top = getCurrentXcFrame();
          if (top && typeof hv.setAspectMode === 'function') {
            var mode = 'cover';
            if (fit === 1 || fit === 2 || String(fit).toLowerCase() === 'contain') mode = 'contain';
            else if (fit === 0 || String(fit).toLowerCase() === 'fill') mode = 'fill';
            try { hv.setAspectMode(top.sid, mode); } catch (_) {}
          }
        },
        pop: function () {
          var frame = null;
          if (activeXcFrame && !activeXcFrame.hostIsContainer) {
            frame = activeXcFrame;
            activeXcFrame = null;
          } else if (xcContainerStack.length > 0) {
            frame = xcContainerStack.pop();
            if (activeXcFrame === frame) activeXcFrame = null;
          }
          if (frame && frame.hostIsContainer && frame.hostComp && typeof frame.hostComp.pop === 'function') {
            try { frame.hostComp.pop(); } catch (_) {}
          }
          if (frame && !frame.isPureComponent) {
            Promise.resolve().then(function () { flushXcLoad(frame); });
          }
        }
      };

      var xcProxy = new Proxy(xcApi, {
        get: function (target, prop, receiver) {
          if (Object.prototype.hasOwnProperty.call(target, prop)) {
            return target[prop];
          }
          if (typeof prop === 'string') {
            var hc = getActiveHostComp();
            var hostFn = hc && hc[prop];
            if (typeof hostFn === 'function') {
              return function () { return hostFn.apply(hc, arguments); };
            }
            var stackFn = G.Stack && G.Stack[prop];
            if (typeof stackFn === 'function') {
              return function () { return stackFn.apply(G.Stack, arguments); };
            }
            if (origXComponent && typeof origXComponent[prop] === 'function') {
              return function () {
                try { return origXComponent[prop].apply(origXComponent, arguments); } catch (_) { return undefined; }
              };
            }
            return function () { return undefined; };
          }
          return Reflect.get(target, prop, receiver);
        }
      });

      var replacedXc = false;
      try {
        Object.defineProperty(G, 'XComponent', {
          value: xcProxy,
          writable: true,
          enumerable: true,
          configurable: true
        });
        replacedXc = (G.XComponent === xcProxy);
      } catch (_) {}
      if (!replacedXc) {
        try {
          G.XComponent = xcProxy;
          replacedXc = (G.XComponent === xcProxy);
        } catch (_) {}
      }
      if (!replacedXc && origXComponent && (typeof origXComponent === 'object' || typeof origXComponent === 'function')) {
        // Fallback: patch create/pop/onLoad/onDestroy/renderFit in-place on native XComponent object
        var xcKeys = Object.keys(xcApi);
        for (var xi = 0; xi < xcKeys.length; xi++) {
          try {
            Object.defineProperty(origXComponent, xcKeys[xi], {
              value: xcApi[xcKeys[xi]],
              writable: true,
              enumerable: true,
              configurable: true
            });
          } catch (_) {
            try { origXComponent[xcKeys[xi]] = xcApi[xcKeys[xi]]; } catch (__) {}
          }
        }
        // Forward common layout/event methods on native XComponent to active hostComp
        var commonMethods = [
          'width', 'height', 'size', 'id', 'key', 'alignRules', 'margin', 'padding', 'opacity', 'zIndex',
          'position', 'offset', 'align', 'borderRadius', 'clip', 'visibility', 'backgroundColor',
          'hitTestBehavior', 'onTouch', 'onClick', 'onAppear', 'onVisibleAreaChange', 'rotate', 'scale',
          'translate', 'gesture', 'expandSafeArea', 'constraintSize', 'layoutWeight', 'aspectRatio',
          'enabled', 'focusable'
        ];
        for (var ci = 0; ci < commonMethods.length; ci++) {
          (function (mname) {
            var origFn = typeof origXComponent[mname] === 'function' ? origXComponent[mname].bind(origXComponent) : null;
            try {
              Object.defineProperty(origXComponent, mname, {
                value: function () {
                  var f = getCurrentXcFrame();
                  if (f && f.hostComp && typeof f.hostComp[mname] === 'function') {
                    return f.hostComp[mname].apply(f.hostComp, arguments);
                  }
                  return origFn ? origFn.apply(origXComponent, arguments) : undefined;
                },
                writable: true,
                enumerable: true,
                configurable: true
              });
            } catch (_) {}
          })(commonMethods[ci]);
        }
        replacedXc = true;
      }
      if (replacedXc) {
        _xcBridgeInstalled = true;
        logInfo('Installed XComponent RenderService video bridge (hapsim_video, leaf=' + (!leafIsContainer) + ')');
      }
    } catch (e) {
      logInfo('XComponent video bridge warn: ' + String(e));
    }
  }

  // =========================================================================
  // 8c. ArkUI `Web` Component -> Native macOS `WKWebView` Bridge (`hapsim_webview`)
  // =========================================================================
  var _arkWebBridgeInstalled = false;
  function installArkUIWebBridge() {
    if (_arkWebBridgeInstalled) return;
    try {
      var hwv = getHapsimWebView();
      if (!hwv) return;
      // ArkUI `Web` is a LEAF (atomic) component: ets2abc does NOT emit `Web.pop()`.
      // Using a container like `Stack.create()` without `Stack.pop()` leaves it open on
      // ViewStackProcessor and swallows subsequent sibling UI nodes on top of the RSNode!
      // Using an atomic leaf FrameNode (`Image` / `Blank`) auto-finishes cleanly at the end of
      // `observeComponentCreation2` while still owning a full RenderService RSNode.
      var hostComp = (G.Blank && typeof G.Blank.create === 'function')
        ? G.Blank
        : ((G.Image && typeof G.Image.create === 'function') ? G.Image : G.Stack);
      if (!hostComp || typeof hostComp.create !== 'function') return;
      var hostIsContainer = (hostComp === G.Stack);

      var origWeb = G.Web;
      // Track only the Web instance actively being configured inside the current synchronous
      // observeComponentCreation2() render closure. Released on pop() or microtask end so a
      // later rerender of an older Web (.visibility(Hidden)) never hijacks a newer Web instance.
      var activeCreateEntry = null;
      var activeCreateGen = 0;

      function getActiveWebEntry() {
        return activeCreateEntry;
      }

      function resolveWebSrc(src) {
        if (typeof src === 'string') return src;
        if (src && typeof src === 'object') {
          if (typeof src.url === 'string') return src.url;
          if (Array.isArray(src.params) && src.params.length && typeof src.params[0] === 'string') {
            return String(src.params[0]);
          }
        }
        return '';
      }

      function makeReqWrapper(url, method, isMainFrame, headers) {
        var hdrList = [];
        if (Array.isArray(headers)) {
          hdrList = headers;
        } else if (headers && typeof headers === 'object') {
          var hks = Object.keys(headers);
          for (var hi = 0; hi < hks.length; hi++) {
            hdrList.push({ headerKey: hks[hi], headerValue: String(headers[hks[hi]] || '') });
          }
        }
        return {
          getRequestUrl: function () { return String(url || ''); },
          getRequestMethod: function () { return String(method || 'GET'); },
          getRequestHeader: function () { return hdrList; },
          isRequestGesture: function () { return true; },
          isMainFrame: function () { return isMainFrame !== false; },
          isRedirect: function () { return false; }
        };
      }

      function decodeScriptPayload(src) {
        if (typeof src === 'string') return src;
        if (src instanceof ArrayBuffer) return utf8Decode(new Uint8Array(src));
        if (src && ArrayBuffer.isView(src)) {
          return utf8Decode(new Uint8Array(src.buffer, src.byteOffset, src.byteLength));
        }
        if (src && typeof src === 'object') {
          if (typeof src.script === 'string') return src.script;
          if (Array.isArray(src.params) && src.params.length && typeof src.params[0] === 'string') {
            return String(src.params[0]);
          }
        }
        return '';
      }

      function matchScriptRules(rules, url) {
        if (!Array.isArray(rules) || !rules.length) return true;
        var u = String(url || '');
        for (var ri = 0; ri < rules.length; ri++) {
          var rule = String(rules[ri] || '');
          if (!rule || rule === '*' || rule === '*://*/*') return true;
          if (u.indexOf(rule) >= 0) return true;
          try {
            var re = new RegExp('^' + rule.replace(/[.+?^${}()|[\]\\]/g, '\\$&').replace(/\*/g, '.*') + '$', 'i');
            if (re.test(u)) return true;
          } catch (_) {}
        }
        return false;
      }

      function normalizeScriptItems(items) {
        var out = [];
        if (!Array.isArray(items)) return out;
        for (var si = 0; si < items.length; si++) {
          var it = items[si];
          if (!it) continue;
          if (typeof it === 'string') {
            if (it) out.push({ script: it, scriptRules: ['*'] });
          } else if (typeof it === 'object') {
            var code = decodeScriptPayload(it.script);
            if (code) out.push({ script: code, scriptRules: Array.isArray(it.scriptRules) ? it.scriptRules : ['*'] });
          }
        }
        return out;
      }

      function injectDocScripts(en, list, url, stage) {
        if (!en || en.destroyed || !list || !list.length || en.webId <= 0) return;
        if (typeof hwv.evalJs !== 'function') return;
        for (var di = 0; di < list.length; di++) {
          var item = list[di];
          if (!item || !item.script || !matchScriptRules(item.scriptRules, url)) continue;
          logInfo('ArkUI Web[' + en.webId + '] ' + stage + ' inject len=' + item.script.length +
            ' head=' + item.script.replace(/\s+/g, ' ').slice(0, 80));
          try { hwv.evalJs(en.webId, item.script, function () {}); } catch (_) {}
        }
      }

      function makeGlobalWebResourceResponse() {
        function WebResourceResponseCtor() {
          this._data = '';
          this._encoding = 'utf-8';
          this._mimeType = 'text/html';
          this._code = 200;
          this._reason = 'OK';
          this._headers = [];
          this._isReady = true;
        }
        WebResourceResponseCtor.prototype = {
          setResponseData: function (data) { this._data = (data === undefined || data === null) ? '' : data; },
          getResponseData: function () { return this._data; },
          getResponseDataEx: function () { return this._data; },
          setResponseEncoding: function (enc) { this._encoding = String(enc || 'utf-8'); },
          getResponseEncoding: function () { return this._encoding || 'utf-8'; },
          setResponseMimeType: function (mt) { this._mimeType = String(mt || 'text/html'); },
          getResponseMimeType: function () { return this._mimeType || 'text/html'; },
          setResponseCode: function (code) { this._code = Number(code || 200); },
          getResponseCode: function () { return this._code || 200; },
          setReasonMessage: function (msg) { this._reason = String(msg || 'OK'); },
          getReasonMessage: function () { return this._reason || 'OK'; },
          setResponseHeader: function (hdrs) { this._headers = Array.isArray(hdrs) ? hdrs : []; },
          getResponseHeader: function () { return this._headers || []; },
          setResponseIsReady: function (ready) {
            var prev = this._isReady;
            this._isReady = !!ready;
            if (!prev && this._isReady && typeof this._onReady === 'function') {
              var fn = this._onReady;
              this._onReady = null;
              try { fn(this); } catch (_) {}
            }
          },
          getResponseIsReady: function () { return this._isReady !== false; }
        };
        return WebResourceResponseCtor;
      }
      if (!(typeof G.WebResourceResponse === 'function' &&
            G.WebResourceResponse.prototype &&
            typeof G.WebResourceResponse.prototype.setResponseData === 'function')) {
        var WrrCtor = makeGlobalWebResourceResponse();
        try {
          Object.defineProperty(G, 'WebResourceResponse', {
            value: WrrCtor, writable: true, configurable: true, enumerable: true
          });
        } catch (_) {
          G.WebResourceResponse = WrrCtor;
        }
      }

      function guessMimeFromUrl(url) {
        var clean = String(url || '').split('#')[0].split('?')[0].toLowerCase();
        if (/\.png$/.test(clean)) return 'image/png';
        if (/\.(jpe?g)$/.test(clean)) return 'image/jpeg';
        if (/\.gif$/.test(clean)) return 'image/gif';
        if (/\.webp$/.test(clean)) return 'image/webp';
        if (/\.svg$/.test(clean)) return 'image/svg+xml';
        if (/\.ico$/.test(clean)) return 'image/x-icon';
        if (/\.avif$/.test(clean)) return 'image/avif';
        if (/\.woff2$/.test(clean)) return 'font/woff2';
        if (/\.woff$/.test(clean)) return 'font/woff';
        if (/\.ttf$/.test(clean)) return 'font/ttf';
        if (/\.otf$/.test(clean)) return 'font/otf';
        if (/\.css$/.test(clean)) return 'text/css';
        if (/\.(m?js)$/.test(clean)) return 'application/javascript';
        if (/\.json$/.test(clean)) return 'application/json';
        if (/\.wasm$/.test(clean)) return 'application/wasm';
        if (/\.html?$/.test(clean)) return 'text/html';
        return '';
      }

      function readFdBytesForWebResponse(fd) {
        if (typeof fd !== 'number' || fd < 0) return null;
        if (vfsFds[fd]) {
          var fdEnt = vfsFds[fd];
          var vf = fdEnt && vfsFiles[fdEnt.path];
          if (vf && vf.bytes) return vf.bytes;
        }
        try {
          var fsMod = typeof OHOS_MODULES['file.fs'] === 'function' ? OHOS_MODULES['file.fs']() : null;
          if (fsMod && typeof fsMod.readSync === 'function') {
            var chunks = [];
            var total = 0;
            var offset = 0;
            var buf = new ArrayBuffer(65536);
            while (total < 16 * 1024 * 1024) {
              var n = fsMod.readSync(fd, buf, { offset: offset, length: 65536 });
              if (!(n > 0)) break;
              chunks.push(new Uint8Array(buf.slice(0, n)));
              total += n;
              offset += n;
            }
            if (total > 0) {
              var merged = new Uint8Array(total);
              var pos = 0;
              for (var i = 0; i < chunks.length; i++) {
                merged.set(chunks[i], pos);
                pos += chunks[i].length;
              }
              return merged;
            }
          }
        } catch (_) {}
        return null;
      }

      function extractWebResourceResponse(resp, allowBinary, urlHint) {
        if (!resp || typeof resp !== 'object') return null;
        var raw = typeof resp.getResponseData === 'function' ? resp.getResponseData() : resp._data;
        if (raw === undefined || raw === null) return null;
        var dataStr = '';
        var isBase64 = false;
        if (typeof raw === 'string') {
          dataStr = raw;
        } else if (raw instanceof ArrayBuffer) {
          var u8a = new Uint8Array(raw);
          if (allowBinary) { dataStr = base64EncodeBytes(u8a); isBase64 = true; }
          else { dataStr = utf8Decode(u8a); }
        } else if (ArrayBuffer.isView(raw)) {
          var u8v = new Uint8Array(raw.buffer, raw.byteOffset, raw.byteLength);
          if (allowBinary) { dataStr = base64EncodeBytes(u8v); isBase64 = true; }
          else { dataStr = utf8Decode(u8v); }
        } else if (typeof raw === 'number') {
          var fdBytes = readFdBytesForWebResponse(raw);
          if (fdBytes) {
            if (allowBinary) { dataStr = base64EncodeBytes(fdBytes); isBase64 = true; }
            else { dataStr = utf8Decode(fdBytes); }
          }
        } else if (raw && typeof raw === 'object' && typeof raw.params !== 'undefined') {
          dataStr = resolveWebSrc(raw);
        } else {
          dataStr = String(raw);
        }
        var mime = typeof resp.getResponseMimeType === 'function' ? resp.getResponseMimeType() : (resp._mimeType || '');
        mime = String(mime || '');
        if ((!mime || mime === 'text/html') && urlHint) {
          var guessed = guessMimeFromUrl(urlHint);
          if (guessed) mime = guessed;
        }
        if (!mime) mime = allowBinary ? 'application/octet-stream' : 'text/html';
        var enc = typeof resp.getResponseEncoding === 'function' ? resp.getResponseEncoding() : (resp._encoding || 'utf-8');
        var code = typeof resp.getResponseCode === 'function' ? resp.getResponseCode() : (resp._code || 200);
        var hdrList = typeof resp.getResponseHeader === 'function' ? resp.getResponseHeader() : resp._headers;
        var hdrObj = null;
        if (Array.isArray(hdrList) && hdrList.length > 0) {
          hdrObj = {};
          for (var hi = 0; hi < hdrList.length; hi++) {
            var hItem = hdrList[hi];
            if (hItem && hItem.headerKey) {
              hdrObj[String(hItem.headerKey)] = String(hItem.headerValue === undefined ? '' : hItem.headerValue);
            }
          }
        }
        return {
          data: dataStr,
          isBase64: isBase64,
          mimeType: mime,
          encoding: String(enc || 'utf-8'),
          code: Number(code || 200),
          headers: hdrObj
        };
      }

      function handleSubresourceIntercept(entry, origUrl, method, callId, customReply) {
        var hwv = getHapsimWebView();
        var replied = false;
        var sendReply = function (obj) {
          if (replied) return;
          replied = true;
          if (typeof customReply === 'function') {
            try { customReply(obj); } catch (_) {}
            return;
          }
          if (hwv && entry && entry.webId > 0 && typeof hwv.replyJsBridge === 'function') {
            try { hwv.replyJsBridge(entry.webId, callId, JSON.stringify(obj)); } catch (_) {}
          }
        };
        if (!entry || entry.destroyed || typeof entry.cbs.onInterceptRequest !== 'function' || !origUrl) {
          sendReply({ hit: false });
          return;
        }
        var finishResp = function (respObj) {
          var parsed = extractWebResourceResponse(respObj, true, origUrl);
          if (parsed && (parsed.data.length > 0 || parsed.code === 200 || parsed.code === 204)) {
            entry._subHitCount = (entry._subHitCount || 0) + 1;
            if (entry._subHitCount <= 25) {
              logInfo('ArkUI Web[' + entry.webId + '] onInterceptRequest SUB HIT url=' +
                String(origUrl).slice(0, 140) + ' len=' + parsed.data.length +
                ' b64=' + parsed.isBase64 + ' mime=' + parsed.mimeType + ' code=' + parsed.code);
            }
            sendReply({
              hit: true,
              code: parsed.code,
              mimeType: parsed.mimeType,
              encoding: parsed.encoding,
              isBase64: parsed.isBase64,
              data: parsed.data,
              headers: parsed.headers
            });
          } else {
            sendReply({ hit: false });
          }
        };
        try {
          var req = makeReqWrapper(origUrl, method || 'GET', false, null);
          var resp = entry.cbs.onInterceptRequest({ data: req, request: req });
          if (!resp || typeof resp !== 'object') {
            sendReply({ hit: false });
            return;
          }
          var isReady = (typeof resp.getResponseIsReady === 'function') ? resp.getResponseIsReady() : (resp._isReady !== false);
          if (!isReady) {
            resp._onReady = function (r) { finishResp(r); };
            if (typeof G.setTimeout === 'function') {
              G.setTimeout(function () {
                if (!replied) {
                  resp._onReady = null;
                  finishResp(resp);
                }
              }, 4000);
            }
            return;
          }
          finishResp(resp);
        } catch (se) {
          logInfo('ArkUI Web[' + entry.webId + '] onInterceptRequest SUB err: ' + String(se));
          sendReply({ hit: false });
        }
      }

      function tryHandleInterceptRequest(entry, url, method, isMainFrame, headers) {
        if (!entry || entry.destroyed || entry.webId <= 0) return false;
        if (typeof entry.cbs.onInterceptRequest !== 'function') return false;
        if (isMainFrame === false) return false;
        var u = String(url || '');
        if (!u || u === 'about:blank') return false;
        // Avoid infinite recursion when loadData(..., baseUrl=u) fires loadIntercept for the same URL
        if (entry.interceptedBaseUrl && entry.interceptedBaseUrl === u &&
            (Date.now() - (entry.interceptedBaseTs || 0)) < 3000) {
          entry.interceptedBaseUrl = '';
          return false;
        }
        try {
          var req = makeReqWrapper(u, method || 'GET', true, headers);
          var resp = entry.cbs.onInterceptRequest({ data: req, request: req });
          var parsed = extractWebResourceResponse(resp);
          if (parsed && parsed.data !== undefined && parsed.data !== null &&
              (parsed.data.length > 0 || parsed.code === 200)) {
            entry.interceptedBaseUrl = u;
            entry.interceptedBaseTs = Date.now();
            entry.programmaticLoadUrl = u;
            entry.programmaticLoadTs = Date.now();
            logInfo('ArkUI Web[' + entry.webId + '] onInterceptRequest HIT url=' + u.slice(0, 160) +
              ' len=' + parsed.data.length + ' mime=' + parsed.mimeType + ' code=' + parsed.code);
            if (hwv && typeof hwv.loadData === 'function') {
              hwv.loadData(entry.webId, parsed.data, parsed.mimeType, parsed.encoding, u);
              return true;
            }
          }
        } catch (ie) {
          logInfo('ArkUI Web[' + entry.webId + '] onInterceptRequest err: ' + String(ie));
        }
        return false;
      }

      function scheduleInitForEntry(entry) {
        if (!entry || entry.initScheduled || entry.destroyed) return;
        entry.initScheduled = true;
        var wid = entry.webId;
        var runInit = function () {
          if (entry.destroyed || entry.initFlushed) return;
          entry.initFlushed = true;
          // 1. Fire onControllerAttached FIRST so apps (e.g. WeChat) can call
          //    setCustomUserAgent("... MicroMessenger/...") & registerJavaScriptProxy(...)
          //    BEFORE the first HTTP navigation starts!
          if (typeof entry.cbs.onControllerAttached === 'function') {
            try {
              logInfo('ArkUI Web[' + wid + '] firing onControllerAttached cbs=' + Object.keys(entry.cbs).join(','));
              entry.cbs.onControllerAttached();
            } catch (ae) {
              logInfo('ArkUI Web[' + wid + '] onControllerAttached err: ' + String(ae));
            }
          }
          // 1.5 Flush any operations queued on WebviewController BEFORE Web.create() / chained
          //     modifiers (.onInterceptRequest / .attributeModifier) finished executing!
          if (!entry.destroyed && entry.ctrl && typeof entry.ctrl._flushPendingOps === 'function') {
            try { entry.ctrl._flushPendingOps(); } catch (_) {}
          }
          // 2. Now dispatch initial `src` loadUrl (honoring onInterceptRequest first!) unless app already loaded
          if (!entry.destroyed && !entry.initialLoadSent && entry.initialUrl &&
              !(entry.ctrl && entry.ctrl._hasExplicitLoad) &&
              wid > 0 && typeof hwv.loadUrl === 'function') {
            entry.initialLoadSent = true;
            entry.programmaticLoadUrl = entry.initialUrl;
            entry.programmaticLoadTs = Date.now();
            if (tryHandleInterceptRequest(entry, entry.initialUrl, 'GET', true, null)) {
              return;
            }
            logInfo('ArkUI Web[' + wid + '] deferred initial loadUrl=' + entry.initialUrl.slice(0, 240));
            try { hwv.loadUrl(wid, entry.initialUrl); } catch (_) {}
          }
        };
        if (typeof G.setTimeout === 'function') {
          G.setTimeout(runInit, 0);
        } else {
          Promise.resolve().then(runInit);
        }
      }

      function syncWebVisible(entry) {
        if (!entry || entry.destroyed || entry.webId <= 0 || typeof hwv.setVisible !== 'function') return;
        var want = !!(entry.appeared && entry.userVisible && entry.userOpacity > 0);
        try { hwv.setVisible(entry.webId, want); } catch (_) {}
      }

      var webApi = {
        create: function (opts) {
          var o = opts || {};
          var initialUrl = resolveWebSrc(o.src);
          var ctrl = o.controller || null;
          var ua = (ctrl && ctrl._ua) ? ctrl._ua : '';
          var webId = -1;
          try {
            // Do NOT send `url` during create(): wait until javaScriptProxy, setEventCallback,
            // and onControllerAttached (MicroMessenger UA / JSBridge) are all registered first!
            // Keep visible=false until hostComp.onAppear fires with visible & opacity>0 so
            // offscreen prewarmed Webs (e.g. PDD sjs_blank_page.html) never cover the main UI.
            webId = hwv.create({ url: '', ua: ua, visible: false });
          } catch (_) { webId = -1; }
          logInfo('ArkUI Web.create webId=' + webId + ' leaf=' + (!hostIsContainer) + ' src=' + initialUrl.slice(0, 240) +
            ' hasCtrl=' + (!!ctrl) + ' hasAttach=' + (!!(ctrl && typeof ctrl._attachWebId === 'function')));

          if (hostComp === G.Image) {
            hostComp.create('');
          } else {
            hostComp.create();
          }
          try {
            if (typeof hostComp.width === 'function') hostComp.width('100%');
            if (typeof hostComp.height === 'function') hostComp.height('100%');
            if (typeof hostComp.backgroundColor === 'function') hostComp.backgroundColor('#FFFFFF');
          } catch (_) {}

          var entry = {
            webId: webId,
            ctrl: ctrl,
            url: initialUrl,
            initialUrl: initialUrl,
            commitUrl: '',
            pageVisibleSentForCommit: false,
            cbs: Object.create(null),
            docStartScripts: [],
            docEndScripts: [],
            userDisappear: null,
            userAppear: null,
            appeared: false,
            userVisible: true,
            userOpacity: 1,
            lastProgress: 0,
            initScheduled: false,
            initFlushed: false,
            initialLoadSent: false,
            interceptedBaseUrl: '',
            interceptedBaseTs: 0,
            destroyTimer: null,
            destroyed: false
          };
          entry._tryIntercept = function (u, m, mf, h) {
            return tryHandleInterceptRequest(entry, u, m, mf, h);
          };
          entry._destroyNow = function (detachCtrl) {
            if (entry.destroyTimer) {
              try { if (typeof G.clearTimeout === 'function') G.clearTimeout(entry.destroyTimer); } catch (_) {}
              entry.destroyTimer = null;
            }
            if (entry.destroyed) return;
            entry.appeared = false;
            entry.destroyed = true;
            if (detachCtrl && entry.ctrl && entry.ctrl._webEntry === entry &&
                typeof entry.ctrl._detachWebId === 'function') {
              entry.ctrl._detachWebId();
            }
            if (webId > 0) {
              try { hwv.destroy(webId); } catch (_) {}
            }
          };

          if (webId > 0) {
            try { hwv.bindCurrentNode(webId); } catch (_) {}
            try {
              if (typeof hostComp.onAppear === 'function') {
                hostComp.onAppear(function () {
                  if (entry.destroyTimer) {
                    try { if (typeof G.clearTimeout === 'function') G.clearTimeout(entry.destroyTimer); } catch (_) {}
                    entry.destroyTimer = null;
                  }
                  if (!entry.destroyed) {
                    entry.appeared = true;
                    syncWebVisible(entry);
                  }
                  if (typeof entry.userAppear === 'function') {
                    try { entry.userAppear(); } catch (_) {}
                  }
                });
              }
              if (typeof hostComp.onDisAppear === 'function') {
                hostComp.onDisAppear(function () {
                  entry.appeared = false;
                  syncWebVisible(entry);
                  // Preloaded BuilderNode<Web> pools (e.g. WeChat Mini Program XWeb pool) detach
                  // and re-attach Web nodes across pages via NodeContainer without recreating them.
                  // Hide immediately on disappear and defer native destroy so re-appearing within
                  // the grace window keeps the live WKWebView & WebviewController binding intact!
                  if (!entry.destroyed) {
                    if (entry.destroyTimer) {
                      try { if (typeof G.clearTimeout === 'function') G.clearTimeout(entry.destroyTimer); } catch (_) {}
                    }
                    if (typeof G.setTimeout === 'function') {
                      entry.destroyTimer = G.setTimeout(function () {
                        entry.destroyTimer = null;
                        if (!entry.appeared && !entry.destroyed) {
                          entry._destroyNow(true);
                        }
                      }, 30000);
                    } else {
                      entry._destroyNow(true);
                    }
                  }
                  if (typeof entry.userDisappear === 'function') {
                    try { entry.userDisappear(); } catch (_) {}
                  }
                });
              }
            } catch (_) {}
            try {
              hwv.setEventCallback(webId, function (evType, payload) {
                if (entry.destroyed) return;
                var p = payload || {};
                var u = p.url ? String(p.url) : entry.url;
                // Only main-frame navigation lifecycle events may update WebviewController.getUrl().
                // Subframe (iframe) loadIntercept events (e.g. WeChat logincheck privacy iframe)
                // MUST NOT hijack the main document URL, otherwise JSAPI origin checks fail!
                if (p.url && (evType === 'pageBegin' || evType === 'pageEnd') && p.isMainFrame !== false) {
                  entry.url = u;
                  if (entry.ctrl) entry.ctrl._url = u;
                }
                if (p.title && entry.ctrl) entry.ctrl._title = String(p.title);
                if (typeof p.canGoBack === 'boolean' && entry.ctrl) entry.ctrl._canBack = p.canGoBack;
                if (typeof p.canGoForward === 'boolean' && entry.ctrl) entry.ctrl._canForward = p.canGoForward;

                if (evType === 'pageBegin') {
                  entry.lastProgress = 0;
                  entry.commitUrl = u;
                  entry.pageVisibleSentForCommit = false;
                  logInfo('ArkUI Web[' + webId + '] pageBegin url=' + u.slice(0, 120));
                  injectDocScripts(entry, entry.docStartScripts, u, 'docStart');
                  if (typeof entry.cbs.onPageBegin === 'function') {
                    try { entry.cbs.onPageBegin({ url: u }); } catch (ce) {
                      logInfo('ArkUI Web[' + webId + '] onPageBegin err: ' + String(ce));
                    }
                  }
                  // In Chromium/ArkWeb, onPageVisible (commit visible) fires after main-frame commit
                  // BEFORE SPA frameworks rewrite location.hash; fire it right after onPageBegin
                  // (which injects wrapJS) so WeChat JsLoader sees url === commitUrl.
                  if (typeof entry.cbs.onPageVisible === 'function') {
                    entry.pageVisibleSentForCommit = true;
                    try { entry.cbs.onPageVisible({ url: u }); } catch (ce) {
                      logInfo('ArkUI Web[' + webId + '] onPageVisible err: ' + String(ce));
                    }
                  }
                } else if (evType === 'pageEnd') {
                  logInfo('ArkUI Web[' + webId + '] pageEnd url=' + u.slice(0, 120) + ' title=' + String(p.title || '').slice(0, 40));
                  // If an SPA (e.g. Vue Router on WeChat findpasswd / logincheck) mutated only the
                  // URL fragment (#/ or #/agreement) during initial load, Chromium/ArkWeb reports
                  // the committed navigation URL to onPageEnd and the hash-updated URL to
                  // onRefreshAccessedHistory; otherwise WeChat's checkStatus() skips wxjs.js injection!
                  var pageEndUrl = u;
                  if (entry.commitUrl && entry.commitUrl !== u) {
                    var baseCommit = entry.commitUrl.split('#')[0];
                    var baseEnd = u.split('#')[0];
                    if (baseCommit && baseCommit === baseEnd) {
                      pageEndUrl = entry.commitUrl;
                    }
                  }
                  injectDocScripts(entry, entry.docEndScripts, u, 'docEnd');
                  if (entry.lastProgress < 100) {
                    entry.lastProgress = 100;
                    if (typeof entry.cbs.onProgressChange === 'function') {
                      try { entry.cbs.onProgressChange({ newProgress: 100 }); } catch (ce) {
                        logInfo('ArkUI Web[' + webId + '] onProgressChange err: ' + String(ce));
                      }
                    }
                  }
                  if (typeof entry.cbs.onPageEnd === 'function') {
                    try { entry.cbs.onPageEnd({ url: pageEndUrl }); } catch (ce) {
                      logInfo('ArkUI Web[' + webId + '] onPageEnd err: ' + String(ce));
                    }
                  }
                  if (!entry.pageVisibleSentForCommit && typeof entry.cbs.onPageVisible === 'function') {
                    entry.pageVisibleSentForCommit = true;
                    try { entry.cbs.onPageVisible({ url: pageEndUrl }); } catch (ce) {
                      logInfo('ArkUI Web[' + webId + '] onPageVisible err: ' + String(ce));
                    }
                  }
                  if (typeof entry.cbs.onRefreshAccessedHistory === 'function') {
                    try { entry.cbs.onRefreshAccessedHistory({ url: u, isRefreshed: false }); } catch (ce) {
                      logInfo('ArkUI Web[' + webId + '] onRefreshAccessedHistory err: ' + String(ce));
                    }
                  }
                  if (typeof entry.cbs.onFirstContentfulPaint === 'function') {
                    try { entry.cbs.onFirstContentfulPaint({ navigationStartTick: Date.now(), firstContentfulPaintMs: 120 }); } catch (_) {}
                  }
                  if (typeof entry.cbs.onFirstMeaningfulPaint === 'function') {
                    try { entry.cbs.onFirstMeaningfulPaint({ navigationStartTime: Date.now(), firstMeaningfulPaintTime: 150 }); } catch (_) {}
                  }
                } else if (evType === 'progress') {
                  var pct = Number(p.progress !== undefined ? p.progress : (p.newProgress !== undefined ? p.newProgress : 100));
                  entry.lastProgress = pct;
                  if (typeof entry.cbs.onProgressChange === 'function') {
                    try { entry.cbs.onProgressChange({ newProgress: pct }); } catch (ce) {
                      logInfo('ArkUI Web[' + webId + '] onProgressChange err: ' + String(ce));
                    }
                  }
                } else if (evType === 'title') {
                  if (typeof entry.cbs.onTitleReceive === 'function') {
                    try { entry.cbs.onTitleReceive({ title: String(p.title || '') }); } catch (_) {}
                  }
                } else if (evType === 'error') {
                  logInfo('ArkUI Web[' + webId + '] error code=' + p.code + ' msg=' + String(p.message || '') + ' url=' + u.slice(0, 240));
                  if (typeof entry.cbs.onErrorReceive === 'function') {
                    try {
                      entry.cbs.onErrorReceive({
                        request: makeReqWrapper(u, 'GET', true),
                        error: {
                          getErrorCode: function () { return Number(p.code || -1); },
                          getErrorInfo: function () { return String(p.message || 'load error'); }
                        }
                      });
                    } catch (_) {}
                  }
                } else if (evType === 'httpError') {
                  if (typeof entry.cbs.onHttpErrorReceive === 'function') {
                    try {
                      entry.cbs.onHttpErrorReceive({
                        request: makeReqWrapper(u, p.method || 'GET', p.isMainFrame !== false),
                        response: {
                          getResponseCode: function () { return Number(p.statusCode || 500); },
                          getReasonMessage: function () { return String(p.message || ''); },
                          getResponseHeader: function () { return []; },
                          getResponseData: function () { return ''; },
                          getResponseEncoding: function () { return 'utf-8'; },
                          getResponseMimeType: function () { return 'text/html'; }
                        }
                      });
                    } catch (_) {}
                  }
                } else if (evType === 'alert') {
                  if (typeof entry.cbs.onAlert === 'function') {
                    try {
                      entry.cbs.onAlert({
                        url: u,
                        message: String(p.message || ''),
                        result: { handleCancel: function () {}, handleConfirm: function () {}, handlePromptConfirm: function () {} }
                      });
                    } catch (_) {}
                  }
                } else if (evType === 'confirm') {
                  if (typeof entry.cbs.onConfirm === 'function') {
                    try {
                      entry.cbs.onConfirm({
                        url: u,
                        message: String(p.message || ''),
                        result: { handleCancel: function () {}, handleConfirm: function () {}, handlePromptConfirm: function () {} }
                      });
                    } catch (_) {}
                  }
                } else if (evType === 'prompt') {
                  var pCallId = Number(p.callId || 0);
                  var pMsg = String(p.message || '');
                  var pDef = String(p.defaultValue !== undefined ? p.defaultValue : (p.value || ''));
                  var pReplied = false;
                  var replyPrompt = function (val) {
                    if (pReplied) return;
                    pReplied = true;
                    var outStr = (val === undefined || val === null) ? '' : String(val);
                    if (hwv && pCallId > 0) {
                      if (typeof hwv.replyPrompt === 'function') {
                        try { hwv.replyPrompt(webId, pCallId, outStr); } catch (_) {}
                      } else if (typeof hwv.replyJsBridge === 'function') {
                        try { hwv.replyJsBridge(webId, pCallId, outStr); } catch (_) {}
                      }
                    }
                  };
                  logInfo('ArkUI Web[' + webId + '] onPrompt msg=' + pMsg.slice(0, 80) + ' val=' + pDef.slice(0, 80));
                  if (typeof entry.cbs.onPrompt === 'function') {
                    try {
                      var pHandled = entry.cbs.onPrompt({
                        url: u,
                        message: pMsg,
                        value: pDef,
                        result: {
                          handleCancel: function () { replyPrompt(''); },
                          handleConfirm: function () { replyPrompt(pDef); },
                          handlePromptConfirm: function (text) { replyPrompt(text === undefined || text === null ? '' : String(text)); }
                        }
                      });
                      if (pHandled === false) {
                        replyPrompt(pDef);
                      }
                    } catch (pe) {
                      logInfo('ArkUI Web[' + webId + '] onPrompt err: ' + String(pe));
                      replyPrompt(pDef);
                    }
                  } else {
                    replyPrompt(pDef);
                  }
                } else if (evType === 'console') {
                  if (typeof entry.cbs.onConsole === 'function') {
                    try {
                      entry.cbs.onConsole({
                        message: {
                          getMessage: function () { return String(p.message || ''); },
                          getSourceId: function () { return String(p.sourceId || u); },
                          getLineNumber: function () { return Number(p.lineNumber || 0); },
                          getMessageLevel: function () { return Number(p.level || 2); }
                        }
                      });
                    } catch (_) {}
                  }
                } else if (evType === 'loadIntercept') {
                  var req = makeReqWrapper(u, p.method || 'GET', p.isMainFrame !== false, p.headers);
                  var blocked = false;
                  if (typeof entry.cbs.onLoadIntercept === 'function') {
                    try {
                      if (entry.cbs.onLoadIntercept({ data: req }) === true) blocked = true;
                    } catch (le1) {
                      logInfo('ArkUI Web[' + webId + '] onLoadIntercept err: ' + String(le1));
                    }
                  }
                  // OpenHarmony Web.onOverrideUrlLoading spec:
                  // 1. MUST NOT fire for programmatic WebviewController.loadUrl()/loadData() or initial Web({src}) loads;
                  // 2. MUST NOT fire for subframe (iframe) loads (isMainFrame === false) or internal about:blank probes,
                  //    otherwise webview_flutter_ohos bounces subframe/about:blank to Dart and calls controller.loadUrl("about:blank")
                  //    on the main frame, wiping the real page!
                  var skipOverride = false;
                  var skipReason = '';
                  if (p.isMainFrame === false) {
                    skipOverride = true;
                    skipReason = 'subframe';
                  } else if (u === 'about:blank' && entry.url && entry.url !== 'about:blank') {
                    skipOverride = true;
                    skipReason = 'about_blank';
                  } else {
                    var nowTs = Date.now();
                    var normU = String(u || '').replace(/\/+$/, '');
                    if (entry.ctrl && entry.ctrl._programmaticLoadUrl &&
                        (nowTs - (entry.ctrl._programmaticLoadTs || 0)) < 10000 &&
                        String(entry.ctrl._programmaticLoadUrl).replace(/\/+$/, '') === normU) {
                      entry.ctrl._programmaticLoadUrl = null;
                      skipOverride = true;
                      skipReason = 'programmatic';
                    } else if (entry.programmaticLoadUrl &&
                        (nowTs - (entry.programmaticLoadTs || 0)) < 10000 &&
                        String(entry.programmaticLoadUrl).replace(/\/+$/, '') === normU) {
                      entry.programmaticLoadUrl = null;
                      skipOverride = true;
                      skipReason = 'programmatic';
                    }
                  }
                  if (!blocked && !skipOverride && typeof entry.cbs.onOverrideUrlLoading === 'function') {
                    try {
                      if (entry.cbs.onOverrideUrlLoading(req) === true) blocked = true;
                    } catch (le2) {
                      logInfo('ArkUI Web[' + webId + '] onOverrideUrlLoading err: ' + String(le2));
                    }
                  }
                  if (!blocked && p.isMainFrame !== false &&
                      tryHandleInterceptRequest(entry, u, p.method || 'GET', true, p.headers)) {
                    blocked = true;
                  }
                  logInfo('ArkUI Web[' + webId + '] loadIntercept url=' + u.slice(0, 120) + ' mainFrame=' + (p.isMainFrame !== false) + ' blocked=' + blocked + (skipOverride ? ' (skipOverride:' + skipReason + ')' : ''));
                  if (hwv && typeof hwv.replyLoadIntercept === 'function') {
                    var reqId = Number(p.reqId !== undefined ? p.reqId : (p.callId !== undefined ? p.callId : 0));
                    try { hwv.replyLoadIntercept(webId, reqId, !!blocked); } catch (_) {}
                  }
                } else if (evType === 'jsBridge') {
                  if (p && p.object === '__hapsim_subresource__' && p.method === 'intercept') {
                    var sArgs = Array.isArray(p.args) ? p.args : [];
                    var sCallId = Number(p.callId !== undefined ? p.callId : (p.reqId !== undefined ? p.reqId : 0));
                    handleSubresourceIntercept(entry, String(sArgs[0] || ''), String(sArgs[1] || 'GET'), sCallId);
                  } else if (entry.ctrl && typeof entry.ctrl._dispatchJsBridge === 'function') {
                    entry.ctrl._dispatchJsBridge(p);
                  }
                }
              });
            } catch (_) {}

            if (ctrl && typeof ctrl._attachWebId === 'function') {
              ctrl._attachWebId(webId, entry);
            }
            entry._handleSubresourceIntercept = function (origUrl, method, cb) {
              handleSubresourceIntercept(entry, String(origUrl || ''), String(method || 'GET'), 0, cb);
            };
            // Schedule unified post-attribute initialization (onControllerAttached -> deferred initial loadUrl)
            scheduleInitForEntry(entry);
          }

          activeCreateEntry = entry;
          var myGen = ++activeCreateGen;
          Promise.resolve().then(function () {
            if (activeCreateGen === myGen) activeCreateEntry = null;
          });
        },
        pop: function () {
          var entry = activeCreateEntry;
          activeCreateEntry = null;
          if (entry) scheduleInitForEntry(entry);
          if (hostIsContainer && typeof hostComp.pop === 'function') {
            hostComp.pop();
          }
        },
        onControllerAttached: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') {
            top.cbs.onControllerAttached = cb;
            scheduleInitForEntry(top);
          }
        },
        onRefreshAccessedHistory: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.cbs.onRefreshAccessedHistory = cb;
        },
        onPageBegin: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.cbs.onPageBegin = cb;
        },
        onPageEnd: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.cbs.onPageEnd = cb;
        },
        onPageVisible: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.cbs.onPageVisible = cb;
        },
        onFirstContentfulPaint: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.cbs.onFirstContentfulPaint = cb;
        },
        onFirstMeaningfulPaint: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.cbs.onFirstMeaningfulPaint = cb;
        },
        onProgressChange: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.cbs.onProgressChange = cb;
        },
        onTitleReceive: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.cbs.onTitleReceive = cb;
        },
        onLoadIntercept: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.cbs.onLoadIntercept = cb;
        },
        onOverrideUrlLoading: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.cbs.onOverrideUrlLoading = cb;
        },
        onInterceptRequest: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.cbs.onInterceptRequest = cb;
        },
        onErrorReceive: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.cbs.onErrorReceive = cb;
        },
        onHttpErrorReceive: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.cbs.onHttpErrorReceive = cb;
        },
        onSslErrorEvent: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.cbs.onSslErrorEvent = cb;
        },
        onSslErrorEventReceive: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.cbs.onSslErrorEventReceive = cb;
        },
        onConsole: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.cbs.onConsole = cb;
        },
        onAlert: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.cbs.onAlert = cb;
        },
        onConfirm: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.cbs.onConfirm = cb;
        },
        onPrompt: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.cbs.onPrompt = cb;
        },
        onBeforeUnload: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.cbs.onBeforeUnload = cb;
        },
        onScaleChange: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.cbs.onScaleChange = cb;
        },
        onScroll: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.cbs.onScroll = cb;
        },
        onOverScroll: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.cbs.onOverScroll = cb;
        },
        onWindowNew: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.cbs.onWindowNew = cb;
        },
        onPermissionRequest: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.cbs.onPermissionRequest = cb;
        },
        onShowFileSelector: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.cbs.onShowFileSelector = cb;
        },
        enableNativeEmbedMode: function (enabled) {
          var top = getActiveWebEntry();
          if (top) top.nativeEmbedEnabled = !!enabled;
        },
        registerNativeEmbedRule: function (tag, type) {
          var top = getActiveWebEntry();
          if (top) {
            top.nativeEmbedRules = top.nativeEmbedRules || [];
            top.nativeEmbedRules.push({ tag: String(tag || ''), type: String(type || '') });
          }
        },
        onNativeEmbedLifecycleChange: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.cbs.onNativeEmbedLifecycleChange = cb;
        },
        onNativeEmbedGestureEvent: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.cbs.onNativeEmbedGestureEvent = cb;
        },
        javaScriptOnDocumentStart: function (items) {
          var top = getActiveWebEntry();
          if (top) {
            top.docStartScripts = normalizeScriptItems(items);
            logInfo('ArkUI Web[' + top.webId + '] javaScriptOnDocumentStart count=' + top.docStartScripts.length);
          }
        },
        runJavaScriptOnDocumentStart: function (items) {
          webApi.javaScriptOnDocumentStart(items);
        },
        javaScriptOnDocumentEnd: function (items) {
          var top = getActiveWebEntry();
          if (top) {
            top.docEndScripts = normalizeScriptItems(items);
            logInfo('ArkUI Web[' + top.webId + '] javaScriptOnDocumentEnd count=' + top.docEndScripts.length);
          }
        },
        runJavaScriptOnDocumentEnd: function (items) {
          webApi.javaScriptOnDocumentEnd(items);
        },
        javaScriptProxy: function (cfg) {
          var top = getActiveWebEntry();
          if (top && cfg && cfg.object && cfg.name) {
            var c = cfg.controller || top.ctrl;
            if (c && typeof c.registerJavaScriptProxy === 'function') {
              c.registerJavaScriptProxy(cfg.object, cfg.name, cfg.methodList, cfg.asyncMethodList);
            }
          }
        },
        userAgent: function (ua) {
          var top = getActiveWebEntry();
          if (top && top.ctrl && typeof top.ctrl.setCustomUserAgent === 'function') {
            top.ctrl.setCustomUserAgent(ua);
          } else if (top && top.webId > 0 && typeof hwv.setUserAgent === 'function') {
            try { hwv.setUserAgent(top.webId, String(ua || '')); } catch (_) {}
          }
        },
        width: function (v) {
          var nv = (v === 'auto' || v === undefined || v === null || v === '') ? '100%' : v;
          if (typeof hostComp.width === 'function') return hostComp.width(nv);
        },
        height: function (v) {
          var nv = (v === 'auto' || v === undefined || v === null || v === '') ? '100%' : v;
          if (typeof hostComp.height === 'function') return hostComp.height(nv);
        },
        size: function (s) {
          if (s && typeof s === 'object') {
            var ns = Object.assign({}, s);
            if (ns.width === 'auto' || ns.width === undefined) ns.width = '100%';
            if (ns.height === 'auto' || ns.height === undefined) ns.height = '100%';
            if (typeof hostComp.size === 'function') return hostComp.size(ns);
          } else if (typeof hostComp.size === 'function') {
            return hostComp.size(s);
          }
        },
        visibility: function (v) {
          var top = getActiveWebEntry();
          if (top) {
            top.userVisible = (v === 0 || v === undefined);
            syncWebVisible(top);
          }
          if (typeof hostComp.visibility === 'function') return hostComp.visibility(v);
        },
        opacity: function (v) {
          var top = getActiveWebEntry();
          if (top) {
            var op = typeof v === 'number' ? v : 1;
            top.userOpacity = isNaN(op) ? 1 : op;
            syncWebVisible(top);
          }
          if (typeof hostComp.opacity === 'function') return hostComp.opacity(v);
        },
        onAppear: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.userAppear = cb;
        },
        onDisAppear: function (cb) {
          var top = getActiveWebEntry();
          if (top && typeof cb === 'function') top.userDisappear = cb;
        },
        attributeModifier: function (mod) {
          if (mod && typeof mod.applyNormalAttribute === 'function') {
            try {
              var instProxy = new Proxy({}, {
                get: function (_t, p) {
                  if (typeof p === 'string' && Object.prototype.hasOwnProperty.call(webApi, p)) {
                    return function () { webApi[p].apply(null, arguments); return instProxy; };
                  }
                  var sfn = typeof p === 'string' && hostComp ? hostComp[p] : null;
                  if (typeof sfn === 'function') {
                    return function () { try { sfn.apply(hostComp, arguments); } catch (_) {} return instProxy; };
                  }
                  return function () { return instProxy; };
                }
              });
              mod.applyNormalAttribute(instProxy);
            } catch (_) {}
          }
        }
      };

      var webProxy = new Proxy(function () {}, {
        get: function (target, prop, receiver) {
          if (typeof prop === 'string') {
            if (Object.prototype.hasOwnProperty.call(webApi, prop)) return webApi[prop];
            var sfn = hostComp && hostComp[prop];
            if (typeof sfn === 'function') {
              return function () { return sfn.apply(hostComp, arguments); };
            }
            return function () { return undefined; };
          }
          return Reflect.get(target, prop, receiver);
        }
      });

      var replaced = false;
      try {
        Object.defineProperty(G, 'Web', {
          value: webProxy,
          writable: true,
          enumerable: true,
          configurable: true
        });
        replaced = (G.Web === webProxy);
      } catch (_) {}
      if (!replaced) {
        try {
          G.Web = webProxy;
          replaced = (G.Web === webProxy);
        } catch (_) {}
      }
      if (!replaced && origWeb && (typeof origWeb === 'object' || typeof origWeb === 'function')) {
        var wks = Object.keys(webApi);
        for (var wi = 0; wi < wks.length; wi++) {
          try {
            Object.defineProperty(origWeb, wks[wi], {
              value: webApi[wks[wi]],
              writable: true,
              enumerable: true,
              configurable: true
            });
          } catch (_) {
            try { origWeb[wks[wi]] = webApi[wks[wi]]; } catch (__) {}
          }
        }
        replaced = true;
      }
      if (!G.NativeEmbedStatus) {
        G.NativeEmbedStatus = { CREATE: 0, UPDATE: 1, DESTROY: 2 };
      }
      if (replaced) {
        _arkWebBridgeInstalled = true;
        logInfo('Installed ArkUI Web -> native WKWebView bridge (hapsim_webview)');
      }
    } catch (e) {
      logInfo('ArkUI Web bridge warn: ' + String(e));
    }
  }

  // =========================================================================
  // 8d. ArkUI `Image` / `ImageSpan` -> Native `PixelMap` (`file://` URI) Bridge
  // =========================================================================
  var _arkImageBridgeInstalled = false;
  function installArkUIImageBridge() {
    if (_arkImageBridgeInstalled) return;
    function unwrapImageSourceArg(src) {
      if (!src || typeof src !== 'object') return src;
      if (typeof src.__hapsimImageUri === 'string' && src.__hapsimImageUri.length > 0) {
        return src.__hapsimImageUri;
      }
      if (typeof src.__hapsimImagePath === 'string' && src.__hapsimImagePath.length > 0) {
        return 'file://' + src.__hapsimImagePath;
      }
      if (typeof src.getPixelMap === 'function') {
        try {
          var pm = src.getPixelMap();
          if (pm && typeof pm.__hapsimImageUri === 'string' && pm.__hapsimImageUri.length > 0) {
            return pm.__hapsimImageUri;
          }
          if (pm && typeof pm.__hapsimImagePath === 'string' && pm.__hapsimImagePath.length > 0) {
            return 'file://' + pm.__hapsimImagePath;
          }
        } catch (_) {}
      }
      return src;
    }

    function patchImageComponent(globalName) {
      var orig = G[globalName];
      if (!orig || (typeof orig !== 'object' && typeof orig !== 'function')) return false;
      if (orig.__hapsimImgBridged) return true;
      var origCreate = typeof orig.create === 'function' ? orig.create : null;
      var origAlt = typeof orig.alt === 'function' ? orig.alt : null;
      if (!origCreate) return false;
      var wrappedCreate = function () {
        var args = Array.prototype.slice.call(arguments);
        if (args.length > 0) args[0] = unwrapImageSourceArg(args[0]);
        return origCreate.apply(orig, args);
      };
      var wrappedAlt = origAlt ? function () {
        var args = Array.prototype.slice.call(arguments);
        if (args.length > 0) args[0] = unwrapImageSourceArg(args[0]);
        return origAlt.apply(orig, args);
      } : null;

      var patchedInPlace = false;
      try {
        Object.defineProperty(orig, 'create', { value: wrappedCreate, writable: true, enumerable: true, configurable: true });
        if (wrappedAlt) {
          try { Object.defineProperty(orig, 'alt', { value: wrappedAlt, writable: true, enumerable: true, configurable: true }); } catch (_) {}
        }
        try { Object.defineProperty(orig, '__hapsimImgBridged', { value: true, enumerable: false }); } catch (_) {}
        patchedInPlace = (orig.create === wrappedCreate);
      } catch (_) {}
      if (!patchedInPlace) {
        var proxyComp = new Proxy(orig, {
          get: function (t, p, r) {
            if (p === '__hapsimImgBridged') return true;
            if (p === 'create') return wrappedCreate;
            if (p === 'alt' && wrappedAlt) return wrappedAlt;
            var v = Reflect.get(t, p, t);
            return typeof v === 'function' ? v.bind(t) : v;
          }
        });
        try {
          Object.defineProperty(G, globalName, { value: proxyComp, writable: true, enumerable: true, configurable: true });
          patchedInPlace = (G[globalName] === proxyComp);
        } catch (_) {
          try { G[globalName] = proxyComp; patchedInPlace = (G[globalName] === proxyComp); } catch (__) {}
        }
      }
      return patchedInPlace;
    }

    try {
      var okImg = patchImageComponent('Image');
      var okSpan = patchImageComponent('ImageSpan');
      if (okImg || okSpan) {
        _arkImageBridgeInstalled = true;
        logInfo('Installed ArkUI Image/ImageSpan -> PixelMap file:// URI bridge (Image=' + okImg + ', ImageSpan=' + okSpan + ')');
      }
    } catch (e) {
      logInfo('ArkUI Image bridge warn: ' + String(e));
    }
  }

  function installGlobalUnitConversionPatch() {
    var dpr = (CFG.density || 480) / 160;
    if (!(dpr > 1.01)) return;
    function wrapUnitFn(name, fallbackCalc) {
      try {
        var orig = typeof G[name] === 'function' ? G[name] : null;
        if (orig && orig.__hapsimUnitWrapped) return;
        var wrapped = function (val) {
          var n = Number(val);
          if (!isFinite(n)) return orig ? orig(val) : 0;
          if (orig) {
            try {
              var probe = Number(orig(100));
              if (isFinite(probe) && Math.abs(probe - 100) > 0.5) {
                return orig(n);
              }
            } catch (_) {}
          }
          return fallbackCalc(n);
        };
        wrapped.__hapsimUnitWrapped = true;
        try {
          Object.defineProperty(G, name, { value: wrapped, writable: true, enumerable: true, configurable: true });
        } catch (_) {
          try { G[name] = wrapped; } catch (__) {}
        }
      } catch (_) {}
    }
    wrapUnitFn('px2vp', function (n) { return n / dpr; });
    wrapUnitFn('vp2px', function (n) { return n * dpr; });
    wrapUnitFn('px2fp', function (n) { return n / dpr; });
    wrapUnitFn('fp2px', function (n) { return n * dpr; });
  }

  function installGlobalWebCryptoFallback() {
    try {
      var fillRandom = function (typedArray) {
        if (!typedArray || !ArrayBuffer.isView(typedArray)) {
          throw new TypeError('Failed to execute getRandomValues: parameter 1 is not an ArrayBufferView.');
        }
        var view = new Uint8Array(typedArray.buffer, typedArray.byteOffset, typedArray.byteLength);
        var filled = false;
        try {
          var hc = getHapsimCrypto();
          if (hc && typeof hc.randomBytesSync === 'function') {
            var rb = hc.randomBytesSync(view.length);
            var src = rb instanceof ArrayBuffer ? new Uint8Array(rb) :
                      (ArrayBuffer.isView(rb) ? new Uint8Array(rb.buffer, rb.byteOffset, rb.byteLength) : null);
            if (src && src.length >= view.length) {
              view.set(src.subarray(0, view.length));
              filled = true;
            }
          }
        } catch (_) {}
        if (!filled) {
          var fb = randomBytes(view.length);
          for (var i = 0; i < view.length; i++) {
            view[i] = (fb[i] ^ ((Math.random() * 256) | 0)) & 0xff;
          }
        }
        return typedArray;
      };
      if (!G.crypto || typeof G.crypto !== 'object') {
        G.crypto = {
          getRandomValues: fillRandom,
          randomUUID: function () { return genUUID(); }
        };
      } else {
        if (typeof G.crypto.getRandomValues !== 'function') {
          try { G.crypto.getRandomValues = fillRandom; } catch (_) {}
        }
        if (typeof G.crypto.randomUUID !== 'function') {
          try { G.crypto.randomUUID = function () { return genUUID(); }; } catch (_) {}
        }
      }
    } catch (_) {}
  }

  // HarmonyOS API 13+ global WidthBreakpoint / HeightBreakpoint enums & UIContext helpers.
  // Without these, apps read undefined from uiContext.getWindowWidthBreakpoint()
  // and WidthBreakpoint.WIDTH_SM, causing Tabs barPosition to fall back to BarPosition.Start
  // (painting the 56vp frosted bottom TabBar at y=0..168px over the top search bar).
  function computeWindowWidthBreakpoint() {
    var dpr = (CFG.density || 480) / 160;
    if (!(dpr > 0)) dpr = 3;
    var vpW = (CFG.width || 1080) / dpr;
    if (vpW < 320) return 0; // WIDTH_XS
    if (vpW < 600) return 1; // WIDTH_SM
    if (vpW < 840) return 2; // WIDTH_MD
    if (vpW < 1440) return 3; // WIDTH_LG
    return 4; // WIDTH_XL
  }

  function computeWindowHeightBreakpoint() {
    var w = CFG.width || 1080;
    var h = CFG.height || 2340;
    var ratio = w > 0 ? (h / w) : 2.0;
    if (ratio < 0.8) return 0; // HEIGHT_SM
    if (ratio < 1.2) return 1; // HEIGHT_MD
    return 2; // HEIGHT_LG
  }

  function installGlobalBreakpointCompat() {
    try {
      if (!G.WidthBreakpoint || typeof G.WidthBreakpoint !== 'object') {
        G.WidthBreakpoint = {
          WIDTH_XS: 0,
          WIDTH_SM: 1,
          WIDTH_MD: 2,
          WIDTH_LG: 3,
          WIDTH_XL: 4
        };
      }
      if (!G.HeightBreakpoint || typeof G.HeightBreakpoint !== 'object') {
        G.HeightBreakpoint = {
          HEIGHT_SM: 0,
          HEIGHT_MD: 1,
          HEIGHT_LG: 2
        };
      }
    } catch (_) {}
  }

  installRequireNapiTrap();
  installGlobalUnitConversionPatch();
  installGlobalBreakpointCompat();
  installGlobalWebCryptoFallback();
  installRealUIContextBridge();
  installGlobalGetContextFallback();
  installXComponentVideoBridge();
  installArkUIWebBridge();
  installArkUIImageBridge();
  installArkUINavObserverBridge();

  // Eagerly preload & patch base Context & ApplicationContext prototypes (AbilityContext &
  // AbilityStageContext inherit from Context.prototype automatically, avoiding multi-HSP recursion).
  (function preloadAndPatchContexts() {
    var ctxMods = [
      'application.Context',
      'application.ApplicationContext',
      'app.ability.UIAbility'
    ];
    for (var i = 0; i < ctxMods.length; i++) {
      var mn = ctxMods[i];
      try {
        if (baseNativeRequireNapi) {
          var mod = baseNativeRequireNapi(mn, false);
          if (mod && NATIVE_PASSTHROUGH_PATCH[mn]) {
            NATIVE_PASSTHROUGH_PATCH[mn](mod);
          }
        }
      } catch (_) {}
    }
  })();

  // Wrap globalThis.loadNativeModule so unsupported API 20+ optional modules
  // (e.g. @ohos.app.ability.hyperSnapManager, where Previewer does not invoke
  // AbilityStage.onAboutToCreateAbility) throw as expected instead of returning
  // undefined and misleading apps to skip their official compatibility fallback.
  try {
    if (typeof G.loadNativeModule === 'function') {
      var origLoadNativeModule = G.loadNativeModule;
      G.loadNativeModule = function (modName) {
        var s = String(modName || '');
        if (s === '@ohos.app.ability.hyperSnapManager' || s === '@ohos:app.ability.hyperSnapManager') {
          throw new Error('Module ' + s + ' is not supported in host runtime');
        }
        return origLoadNativeModule.apply(this, arguments);
      };
    }
  } catch (_) {}

  // Also patch globalThis.ohosplugin / systemplugin legacy accessors if present
  G.__hapsimGetPolyfill = function (spec) {
    if (spec.indexOf('@hms') === 0 || spec.indexOf('hms.') === 0) {
      return hapsimHosMockFunc(spec);
    }
    return hapsimRequireNapi(spec, false);
  };
  G.__hapsimPatchWindowStage = patchWindowStageObject;
  G.__hapsimPatchWindow = patchWindowInstance;

  logInfo('Installed v1.4 (bundle=' + CFG.bundle.bundleName + ', viewport=' +
          CFG.width + 'x' + CFG.height + '@' + CFG.density + 'dpi, ohos=' +
          Object.keys(OHOS_MODULES).length + ', hms=' + Object.keys(HMS_MODULES).length +
          ', sendable=' + (G.__hapsimSendable ? 'native' : 'none') +
          ', net=' + (getHapsimNet() ? 'hapsim_net' : 'fallback') +
          ', storage=' + (getHapsimStorage() ? 'hapsim_storage' : 'mem') + ')');
})(typeof globalThis !== 'undefined' ? globalThis : (typeof global !== 'undefined' ? global : this));
