/*
 * hapsim Real ArkTS Sendable Classes (compiled via OpenHarmony es2abc --target-api-version=12)
 *
 * Emits genuine `callruntime.definesendableclass` bytecode so instances pass
 * ArkRuntime's strict `IsJSSharedObject()` / `Sendable obj Match field type`
 * runtime checks (e.g. Pinduoduo XLogShared, PddSendablePreferences, ArkTS
 * @Sendable classes holding collections.Array / ArkTSUtils.locks.AsyncLock).
 *
 * Critical ArkCompiler Sendable rule:
 *   Methods and constructors of `'use sendable'` classes MUST NOT capture outer
 *   lexical closure variables (SendableEnv has no parent JS lexical env).
 *   Therefore every Sendable method accesses shared backing stores exclusively
 *   via `globalThis.__hs` (global property lookup, zero closure capture!).
 */
(function (G: any) {
  'use strict';

  G.__hs = {
    nextHid: 1,
    store: Object.create(null),
    namedLocks: Object.create(null),
    namedConds: Object.create(null),
    prefStores: Object.create(null),
    alloc: function (initVal: any): number {
      var id = G.__hs.nextHid++;
      G.__hs.store[id] = initVal;
      return id;
    },
    getArr: function (id: number): any[] {
      var a = G.__hs.store[id];
      if (!a) {
        a = [];
        G.__hs.store[id] = a;
      }
      return a;
    },
    getMap: function (id: number): Map<any, any> {
      var m = G.__hs.store[id];
      if (!m) {
        m = new Map();
        G.__hs.store[id] = m;
      }
      return m;
    },
    getSet: function (id: number): Set<any> {
      var s = G.__hs.store[id];
      if (!s) {
        s = new Set();
        G.__hs.store[id] = s;
      }
      return s;
    },
    getPrefBucket: function (name: string): any {
      var k = String(name || 'default');
      if (!G.__hs.prefStores[k]) {
        G.__hs.prefStores[k] = Object.create(null);
      }
      return G.__hs.prefStores[k];
    }
  };

  // ---- Sendable collections.Array ----
  class SendableArray {
    _hid: number = 0;

    constructor() {
      'use sendable';
      var arr: any[] = [];
      if (arguments.length === 1 && typeof arguments[0] === 'number') {
        arr = new Array(arguments[0]);
      } else if (arguments.length > 0) {
        for (var i = 0; i < arguments.length; i++) {
          arr.push(arguments[i]);
        }
      }
      this._hid = (globalThis as any).__hs.alloc(arr);
    }

    get length(): number {
      return (globalThis as any).__hs.getArr(this._hid).length;
    }

    at(index: number): any {
      var a = (globalThis as any).__hs.getArr(this._hid);
      var i = index < 0 ? a.length + index : index;
      return a[i];
    }

    push(): number {
      var a = (globalThis as any).__hs.getArr(this._hid);
      for (var i = 0; i < arguments.length; i++) {
        a.push(arguments[i]);
      }
      return a.length;
    }

    pop(): any {
      return (globalThis as any).__hs.getArr(this._hid).pop();
    }

    shift(): any {
      return (globalThis as any).__hs.getArr(this._hid).shift();
    }

    unshift(): number {
      var a = (globalThis as any).__hs.getArr(this._hid);
      for (var i = arguments.length - 1; i >= 0; i--) {
        a.unshift(arguments[i]);
      }
      return a.length;
    }

    slice(start?: number, end?: number): SendableArray {
      var hs = (globalThis as any).__hs;
      var res = new (globalThis as any).__hapsimSendable.Array();
      hs.store[res._hid] = hs.getArr(this._hid).slice(start, end);
      return res;
    }

    splice(start: number, deleteCount?: number): SendableArray {
      var hs = (globalThis as any).__hs;
      var a = hs.getArr(this._hid);
      var args: any[] = [];
      for (var i = 0; i < arguments.length; i++) args.push(arguments[i]);
      var removed = Array.prototype.splice.apply(a, args as any);
      var res = new (globalThis as any).__hapsimSendable.Array();
      hs.store[res._hid] = removed;
      return res;
    }

    concat(): SendableArray {
      var hs = (globalThis as any).__hs;
      var out = hs.getArr(this._hid).slice();
      for (var i = 0; i < arguments.length; i++) {
        var arg = arguments[i];
        if (arg && typeof arg === 'object' && typeof arg._hid === 'number' && Array.isArray(hs.store[arg._hid])) {
          out = out.concat(hs.store[arg._hid]);
        } else if (Array.isArray(arg)) {
          out = out.concat(arg);
        } else {
          out.push(arg);
        }
      }
      var res = new (globalThis as any).__hapsimSendable.Array();
      hs.store[res._hid] = out;
      return res;
    }

    join(sep?: string): string {
      return (globalThis as any).__hs.getArr(this._hid).join(sep);
    }

    indexOf(val: any, fromIndex?: number): number {
      return (globalThis as any).__hs.getArr(this._hid).indexOf(val, fromIndex);
    }

    lastIndexOf(val: any, fromIndex?: number): number {
      var a = (globalThis as any).__hs.getArr(this._hid);
      return arguments.length > 1 ? a.lastIndexOf(val, fromIndex as number) : a.lastIndexOf(val);
    }

    includes(val: any, fromIndex?: number): boolean {
      return (globalThis as any).__hs.getArr(this._hid).indexOf(val, fromIndex) >= 0;
    }

    forEach(cb: any): void {
      var a = (globalThis as any).__hs.getArr(this._hid);
      for (var i = 0; i < a.length; i++) {
        cb(a[i], i, this);
      }
    }

    map(cb: any): SendableArray {
      var hs = (globalThis as any).__hs;
      var a = hs.getArr(this._hid);
      var out: any[] = [];
      for (var i = 0; i < a.length; i++) {
        out.push(cb(a[i], i, this));
      }
      var res = new (globalThis as any).__hapsimSendable.Array();
      hs.store[res._hid] = out;
      return res;
    }

    filter(cb: any): SendableArray {
      var hs = (globalThis as any).__hs;
      var a = hs.getArr(this._hid);
      var out: any[] = [];
      for (var i = 0; i < a.length; i++) {
        if (cb(a[i], i, this)) out.push(a[i]);
      }
      var res = new (globalThis as any).__hapsimSendable.Array();
      hs.store[res._hid] = out;
      return res;
    }

    find(cb: any): any {
      var a = (globalThis as any).__hs.getArr(this._hid);
      for (var i = 0; i < a.length; i++) {
        if (cb(a[i], i, this)) return a[i];
      }
      return undefined;
    }

    findIndex(cb: any): number {
      var a = (globalThis as any).__hs.getArr(this._hid);
      for (var i = 0; i < a.length; i++) {
        if (cb(a[i], i, this)) return i;
      }
      return -1;
    }

    some(cb: any): boolean {
      var a = (globalThis as any).__hs.getArr(this._hid);
      for (var i = 0; i < a.length; i++) {
        if (cb(a[i], i, this)) return true;
      }
      return false;
    }

    every(cb: any): boolean {
      var a = (globalThis as any).__hs.getArr(this._hid);
      for (var i = 0; i < a.length; i++) {
        if (!cb(a[i], i, this)) return false;
      }
      return true;
    }

    reduce(cb: any, initVal?: any): any {
      var a = (globalThis as any).__hs.getArr(this._hid);
      var idx = 0;
      var acc: any;
      if (arguments.length >= 2) {
        acc = initVal;
      } else {
        acc = a[0];
        idx = 1;
      }
      for (; idx < a.length; idx++) {
        acc = cb(acc, a[idx], idx, this);
      }
      return acc;
    }

    fill(val: any, start?: number, end?: number): SendableArray {
      (globalThis as any).__hs.getArr(this._hid).fill(val, start, end);
      return this;
    }

    sort(cmp?: any): SendableArray {
      (globalThis as any).__hs.getArr(this._hid).sort(cmp);
      return this;
    }

    reverse(): SendableArray {
      (globalThis as any).__hs.getArr(this._hid).reverse();
      return this;
    }

    shrinkTo(arrayLength: number): void {
      var a = (globalThis as any).__hs.getArr(this._hid);
      var n = Math.max(0, Math.floor(Number(arrayLength) || 0));
      if (n < a.length) a.length = n;
    }

    extendTo(arrayLength: number, initValue: any): void {
      var a = (globalThis as any).__hs.getArr(this._hid);
      var n = Math.floor(Number(arrayLength) || 0);
      while (a.length < n) a.push(initValue);
    }

    entries(): any {
      return (globalThis as any).__hs.getArr(this._hid).entries();
    }

    keys(): any {
      return (globalThis as any).__hs.getArr(this._hid).keys();
    }

    values(): any {
      return (globalThis as any).__hs.getArr(this._hid).values();
    }

    toString(): string {
      return (globalThis as any).__hs.getArr(this._hid).toString();
    }

    static create(arrayLength: number, initialValue: any): SendableArray {
      var hs = (globalThis as any).__hs;
      var res = new (globalThis as any).__hapsimSendable.Array();
      var a: any[] = [];
      var n = Math.max(0, Math.floor(Number(arrayLength) || 0));
      for (var i = 0; i < n; i++) a.push(initialValue);
      hs.store[res._hid] = a;
      return res;
    }

    static from(src: any, mapFn?: any): SendableArray {
      var hs = (globalThis as any).__hs;
      var res = new (globalThis as any).__hapsimSendable.Array();
      var raw: any[] = [];
      if (src && typeof src === 'object' && typeof src._hid === 'number' && Array.isArray(hs.store[src._hid])) {
        raw = hs.store[src._hid].slice();
      } else if (src) {
        raw = Array.from(src);
      }
      if (typeof mapFn === 'function') {
        raw = raw.map(function (v, idx) { return mapFn(v, idx); });
      }
      hs.store[res._hid] = raw;
      return res;
    }

    static of(): SendableArray {
      var hs = (globalThis as any).__hs;
      var res = new (globalThis as any).__hapsimSendable.Array();
      var a: any[] = [];
      for (var i = 0; i < arguments.length; i++) a.push(arguments[i]);
      hs.store[res._hid] = a;
      return res;
    }

    static isArray(v: any): boolean {
      return v instanceof (globalThis as any).__hapsimSendable.Array || Array.isArray(v);
    }
  }

  // ---- Sendable collections.Map ----
  class SendableMap {
    _hid: number = 0;

    constructor(entries?: any) {
      'use sendable';
      var hs = (globalThis as any).__hs;
      var m = new Map();
      if (entries) {
        if (typeof entries._hid === 'number' && hs.store[entries._hid] instanceof Map) {
          hs.store[entries._hid].forEach(function (v: any, k: any) { m.set(k, v); });
        } else if (entries instanceof Map) {
          entries.forEach(function (v: any, k: any) { m.set(k, v); });
        } else if (Array.isArray(entries)) {
          for (var i = 0; i < entries.length; i++) {
            if (entries[i] && entries[i].length >= 2) m.set(entries[i][0], entries[i][1]);
          }
        } else {
          var symIt = (globalThis as any).Symbol && (globalThis as any).Symbol.iterator;
          if (symIt && typeof entries[symIt] === 'function') {
            var it = entries[symIt]();
            var step = it.next();
            while (!step.done) {
              if (step.value && step.value.length >= 2) m.set(step.value[0], step.value[1]);
              step = it.next();
            }
          }
        }
      }
      this._hid = hs.alloc(m);
    }

    get size(): number {
      return (globalThis as any).__hs.getMap(this._hid).size;
    }

    get(k: any): any {
      return (globalThis as any).__hs.getMap(this._hid).get(k);
    }

    set(k: any, v: any): SendableMap {
      (globalThis as any).__hs.getMap(this._hid).set(k, v);
      return this;
    }

    has(k: any): boolean {
      return (globalThis as any).__hs.getMap(this._hid).has(k);
    }

    delete(k: any): boolean {
      return (globalThis as any).__hs.getMap(this._hid).delete(k);
    }

    clear(): void {
      (globalThis as any).__hs.getMap(this._hid).clear();
    }

    forEach(cb: any): void {
      var self = this;
      (globalThis as any).__hs.getMap(this._hid).forEach(function (v: any, k: any) { cb(v, k, self); });
    }

    keys(): any {
      return (globalThis as any).__hs.getMap(this._hid).keys();
    }

    values(): any {
      return (globalThis as any).__hs.getMap(this._hid).values();
    }

    entries(): any {
      return (globalThis as any).__hs.getMap(this._hid).entries();
    }
  }

  // ---- Sendable collections.Set ----
  class SendableSet {
    _hid: number = 0;

    constructor(values?: any) {
      'use sendable';
      var hs = (globalThis as any).__hs;
      var s = new Set();
      if (values) {
        if (typeof values._hid === 'number' && hs.store[values._hid] instanceof Set) {
          hs.store[values._hid].forEach(function (v: any) { s.add(v); });
        } else if (values instanceof Set) {
          values.forEach(function (v: any) { s.add(v); });
        } else if (Array.isArray(values)) {
          for (var i = 0; i < values.length; i++) s.add(values[i]);
        } else {
          var symIt2 = (globalThis as any).Symbol && (globalThis as any).Symbol.iterator;
          if (symIt2 && typeof values[symIt2] === 'function') {
            var it = values[symIt2]();
            var step = it.next();
            while (!step.done) {
              s.add(step.value);
              step = it.next();
            }
          }
        }
      }
      this._hid = hs.alloc(s);
    }

    get size(): number {
      return (globalThis as any).__hs.getSet(this._hid).size;
    }

    add(v: any): SendableSet {
      (globalThis as any).__hs.getSet(this._hid).add(v);
      return this;
    }

    has(v: any): boolean {
      return (globalThis as any).__hs.getSet(this._hid).has(v);
    }

    delete(v: any): boolean {
      return (globalThis as any).__hs.getSet(this._hid).delete(v);
    }

    clear(): void {
      (globalThis as any).__hs.getSet(this._hid).clear();
    }

    forEach(cb: any): void {
      var self = this;
      (globalThis as any).__hs.getSet(this._hid).forEach(function (v: any) { cb(v, v, self); });
    }

    keys(): any {
      return (globalThis as any).__hs.getSet(this._hid).keys();
    }

    values(): any {
      return (globalThis as any).__hs.getSet(this._hid).values();
    }

    entries(): any {
      return (globalThis as any).__hs.getSet(this._hid).entries();
    }
  }

  // ---- Sendable collections.BitVector ----
  class SendableBitVector {
    _hid: number = 0;

    constructor(length?: number) {
      'use sendable';
      var n = Math.max(0, Math.floor(Number(length) || 0));
      var a: number[] = [];
      for (var i = 0; i < n; i++) a.push(0);
      this._hid = (globalThis as any).__hs.alloc(a);
    }

    get length(): number {
      return (globalThis as any).__hs.getArr(this._hid).length;
    }

    push(bit: number): boolean {
      (globalThis as any).__hs.getArr(this._hid).push(bit ? 1 : 0);
      return true;
    }

    pop(): number {
      var a = (globalThis as any).__hs.getArr(this._hid);
      return a.length ? a.pop() : -1;
    }

    has(bit: number, fromIndex: number, toIndex: number): boolean {
      var a = (globalThis as any).__hs.getArr(this._hid);
      var b = bit ? 1 : 0;
      for (var i = fromIndex; i < toIndex && i < a.length; i++) {
        if (a[i] === b) return true;
      }
      return false;
    }

    resize(len: number): void {
      var a = (globalThis as any).__hs.getArr(this._hid);
      var n = Math.max(0, Math.floor(Number(len) || 0));
      if (n < a.length) a.length = n;
      while (a.length < n) a.push(0);
    }
  }

  // ---- Sendable collections.ArrayBuffer & TypedArrays ----
  class SendableArrayBuffer {
    _hid: number = 0;

    constructor(byteLength?: number) {
      'use sendable';
      var n = Math.max(0, Math.floor(Number(byteLength) || 0));
      this._hid = (globalThis as any).__hs.alloc(new ArrayBuffer(n));
    }

    get byteLength(): number {
      var b = (globalThis as any).__hs.store[this._hid];
      return b ? b.byteLength : 0;
    }

    slice(begin?: number, end?: number): SendableArrayBuffer {
      var hs = (globalThis as any).__hs;
      var b: ArrayBuffer = hs.store[this._hid] || new ArrayBuffer(0);
      var out = new (globalThis as any).__hapsimSendable.ArrayBuffer(0);
      hs.store[out._hid] = b.slice(begin || 0, end);
      return out;
    }
  }

  class SendableTypedArray {
    _hid: number = 0;
    _kind: string = 'Uint8Array';

    constructor(arg?: any) {
      'use sendable';
      var hs = (globalThis as any).__hs;
      var view: any;
      if (typeof arg === 'number') {
        view = new Uint8Array(arg);
      } else if (arg && typeof arg._hid === 'number' && hs.store[arg._hid] instanceof ArrayBuffer) {
        view = new Uint8Array(hs.store[arg._hid]);
      } else if (arg && typeof arg.length === 'number') {
        view = new Uint8Array(arg);
      } else {
        view = new Uint8Array(0);
      }
      this._hid = hs.alloc(view);
    }

    get length(): number {
      var v = (globalThis as any).__hs.store[this._hid];
      return v ? v.length : 0;
    }

    get byteLength(): number {
      var v = (globalThis as any).__hs.store[this._hid];
      return v ? v.byteLength : 0;
    }

    get byteOffset(): number {
      var v = (globalThis as any).__hs.store[this._hid];
      return v ? v.byteOffset : 0;
    }

    at(index: number): any {
      var v = (globalThis as any).__hs.store[this._hid];
      if (!v) return undefined;
      return v[index < 0 ? v.length + index : index];
    }

    set(arr: any, offset?: number): void {
      var v = (globalThis as any).__hs.store[this._hid];
      if (v) v.set(arr, offset || 0);
    }

    subarray(begin?: number, end?: number): SendableTypedArray {
      var hs = (globalThis as any).__hs;
      var out = new (globalThis as any).__hapsimSendable.TypedArray(0);
      hs.store[out._hid] = hs.store[this._hid].subarray(begin, end);
      return out;
    }
  }

  // ---- Sendable ArkTSUtils.locks.AsyncLock & ConditionVariable & SendableLruCache ----
  class SendableAsyncLockInfo {
    name: string = '';
    mode: number = 1;
    contextId: number = 1;

    constructor(name?: string, mode?: number) {
      'use sendable';
      if (name !== undefined) this.name = String(name);
      if (mode !== undefined) this.mode = Number(mode);
    }
  }

  class SendableAsyncLockState {
    _hid: number = 0;

    constructor() {
      'use sendable';
      var S = (globalThis as any).__hapsimSendable;
      this._hid = (globalThis as any).__hs.alloc({ held: new S.Array(), pending: new S.Array() });
    }

    get held(): SendableArray {
      return (globalThis as any).__hs.store[this._hid].held;
    }

    get pending(): SendableArray {
      return (globalThis as any).__hs.store[this._hid].pending;
    }
  }

  class SendableAsyncLockOptions {
    isAvailable: boolean = false;
    timeout: number = 0;

    constructor() {
      'use sendable';
    }
  }

  class SendableAsyncLock {
    name: string = '';

    constructor(name?: string) {
      'use sendable';
      var hs = (globalThis as any).__hs;
      this.name = name !== undefined ? String(name) : ('lock_' + (hs.nextHid++));
    }

    lockAsync(callback: any, mode?: any, options?: any): Promise<any> {
      try {
        var r = typeof callback === 'function' ? callback() : undefined;
        return Promise.resolve(r);
      } catch (e) {
        return Promise.reject(e);
      }
    }

    static request(name: string): SendableAsyncLock {
      var hs = (globalThis as any).__hs;
      var k = String(name || '');
      if (!hs.namedLocks[k]) {
        hs.namedLocks[k] = new (globalThis as any).__hapsimSendable.AsyncLock(k);
      }
      return hs.namedLocks[k];
    }

    static query(name: string): SendableAsyncLockState {
      return new (globalThis as any).__hapsimSendable.AsyncLockState();
    }

    static queryAll(): SendableArray {
      return new (globalThis as any).__hapsimSendable.Array();
    }
  }

  class SendableConditionVariable {
    name: string = '';

    constructor(name?: string) {
      'use sendable';
      this.name = name !== undefined ? String(name) : '';
    }

    wait(): Promise<void> {
      return Promise.resolve();
    }

    waitFor(timeout: number): Promise<void> {
      return Promise.resolve();
    }

    notifyOne(): void {}
    notifyAll(): void {}

    static request(name: string): SendableConditionVariable {
      var hs = (globalThis as any).__hs;
      var k = String(name || '');
      if (!hs.namedConds[k]) {
        hs.namedConds[k] = new (globalThis as any).__hapsimSendable.ConditionVariable(k);
      }
      return hs.namedConds[k];
    }
  }

  class SendableLruCache {
    _hid: number = 0;
    _cap: number = 64;

    constructor(capacity?: number) {
      'use sendable';
      this._cap = capacity && capacity > 0 ? Math.floor(capacity) : 64;
      this._hid = (globalThis as any).__hs.alloc(new Map());
    }

    get length(): number {
      return (globalThis as any).__hs.getMap(this._hid).size;
    }

    get(k: any): any {
      var m = (globalThis as any).__hs.getMap(this._hid);
      if (!m.has(k)) return undefined;
      var v = m.get(k);
      m.delete(k);
      m.set(k, v);
      return v;
    }

    put(k: any, v: any): any {
      var m = (globalThis as any).__hs.getMap(this._hid);
      var prev = m.get(k);
      if (m.has(k)) m.delete(k);
      m.set(k, v);
      while (m.size > this._cap) {
        var firstKey = m.keys().next().value;
        m.delete(firstKey);
      }
      return prev;
    }

    remove(k: any): any {
      var m = (globalThis as any).__hs.getMap(this._hid);
      var v = m.get(k);
      m.delete(k);
      return v;
    }

    contains(k: any): boolean {
      return (globalThis as any).__hs.getMap(this._hid).has(k);
    }

    clear(): void {
      (globalThis as any).__hs.getMap(this._hid).clear();
    }

    isEmpty(): boolean {
      return (globalThis as any).__hs.getMap(this._hid).size === 0;
    }

    keys(): any[] {
      return Array.from((globalThis as any).__hs.getMap(this._hid).keys());
    }

    values(): any[] {
      return Array.from((globalThis as any).__hs.getMap(this._hid).values());
    }

    getCapacity(): number {
      return this._cap;
    }

    updateCapacity(newCap: number): void {
      if (newCap > 0) this._cap = Math.floor(newCap);
    }
  }

  // ---- Sendable Preferences & Context Handles ----
  class SendablePreferences {
    _name: string = 'default';

    constructor(name?: string) {
      'use sendable';
      this._name = String(name || 'default');
    }

    getSync(key: string, defValue: any): any {
      var b = (globalThis as any).__hs.getPrefBucket(this._name);
      return Object.prototype.hasOwnProperty.call(b, key) ? b[key] : defValue;
    }

    get(key: string, defValue: any): Promise<any> {
      return Promise.resolve(this.getSync(key, defValue));
    }

    getAllSync(): any {
      var b = (globalThis as any).__hs.getPrefBucket(this._name);
      var out = new (globalThis as any).__hapsimSendable.Map();
      var keys = Object.keys(b);
      for (var i = 0; i < keys.length; i++) out.set(keys[i], b[keys[i]]);
      return out;
    }

    getAll(): Promise<any> {
      return Promise.resolve(this.getAllSync());
    }

    hasSync(key: string): boolean {
      return Object.prototype.hasOwnProperty.call((globalThis as any).__hs.getPrefBucket(this._name), key);
    }

    has(key: string): Promise<boolean> {
      return Promise.resolve(this.hasSync(key));
    }

    putSync(key: string, value: any): void {
      var hs = (globalThis as any).__hs;
      hs.getPrefBucket(this._name)[String(key)] = value;
      if (hs.savePrefBucket) hs.savePrefBucket(this._name);
    }

    put(key: string, value: any): Promise<void> {
      this.putSync(key, value);
      return Promise.resolve();
    }

    deleteSync(key: string): void {
      var hs = (globalThis as any).__hs;
      delete hs.getPrefBucket(this._name)[String(key)];
      if (hs.savePrefBucket) hs.savePrefBucket(this._name);
    }

    delete(key: string): Promise<void> {
      this.deleteSync(key);
      return Promise.resolve();
    }

    clearSync(): void {
      var hs = (globalThis as any).__hs;
      hs.prefStores[this._name] = Object.create(null);
      if (hs.savePrefBucket) hs.savePrefBucket(this._name);
    }

    clear(): Promise<void> {
      this.clearSync();
      return Promise.resolve();
    }

    flush(): Promise<void> {
      var hs = (globalThis as any).__hs;
      if (hs.savePrefBucket) hs.savePrefBucket(this._name);
      return Promise.resolve();
    }

    flushSync(): void {
      var hs = (globalThis as any).__hs;
      if (hs.savePrefBucket) hs.savePrefBucket(this._name);
    }

    on(type: string, cb: any): void {}
    off(type: string, cb?: any): void {}
  }

  class SendableContextHandle {
    _hid: number = 0;

    constructor(ctx?: any) {
      'use sendable';
      this._hid = (globalThis as any).__hs.alloc(ctx || {});
    }
  }

  class SendableObject {
    _hid: number = 0;

    constructor(val?: any) {
      'use sendable';
      this._hid = (globalThis as any).__hs.alloc(val);
    }
  }

  class SendableStartupTask {
    constructor() {
      'use sendable';
    }

    init(_context?: any): Promise<void> {
      return Promise.resolve();
    }

    onDependencyCompleted(_dependency: string, _result: any): void {}
  }

  class SendableStartupConfig {
    constructor() {
      'use sendable';
    }

    onConfig(): any {
      return { timeoutMs: 10000 };
    }
  }

  G.__hapsimSendable = {
    Array: SendableArray,
    Map: SendableMap,
    Set: SendableSet,
    BitVector: SendableBitVector,
    ArrayBuffer: SendableArrayBuffer,
    TypedArray: SendableTypedArray,
    AsyncLock: SendableAsyncLock,
    AsyncLockInfo: SendableAsyncLockInfo,
    AsyncLockState: SendableAsyncLockState,
    AsyncLockOptions: SendableAsyncLockOptions,
    ConditionVariable: SendableConditionVariable,
    SendableLruCache: SendableLruCache,
    SendablePreferences: SendablePreferences,
    SendableContextHandle: SendableContextHandle,
    SendableObject: SendableObject,
    StartupTask: SendableStartupTask,
    StartupConfig: SendableStartupConfig,
    unwrapHandle: function (h: any) {
      if (h && typeof h === 'object' && typeof h._hid === 'number') {
        return G.__hs.store[h._hid];
      }
      return h;
    },
    isSendable: function (v: any): boolean {
      if (v === null || v === undefined) return true;
      var t = typeof v;
      if (t === 'boolean' || t === 'number' || t === 'string' || t === 'bigint') return true;
      return (
        v instanceof SendableArray ||
        v instanceof SendableMap ||
        v instanceof SendableSet ||
        v instanceof SendableBitVector ||
        v instanceof SendableArrayBuffer ||
        v instanceof SendableTypedArray ||
        v instanceof SendableAsyncLock ||
        v instanceof SendableAsyncLockInfo ||
        v instanceof SendableAsyncLockState ||
        v instanceof SendableAsyncLockOptions ||
        v instanceof SendableConditionVariable ||
        v instanceof SendableLruCache ||
        v instanceof SendablePreferences ||
        v instanceof SendableContextHandle ||
        v instanceof SendableObject ||
        v instanceof SendableStartupTask ||
        v instanceof SendableStartupConfig
      );
    }
  };
})(typeof globalThis !== 'undefined' ? globalThis : (typeof global !== 'undefined' ? global : this));
