if (!("finalizeConstruction" in ViewPU.prototype)) {
  Reflect.set(ViewPU.prototype, "finalizeConstruction", () => {});
}

function runRealElfTests() {
  const out = {
    jd: "JD:SKIP",
    xhs: "XHS:SKIP",
    fx: "FX:SKIP",
    loader: "LOADER:SKIP",
  };
  try {
    const ld = globalThis.requireNapi('hapsim_loader', false);
    if (ld && typeof ld.loadAbcModule === 'function' && typeof ld.loadModule === 'function') {
      out.loader = 'LOADER:OK';
    } else {
      out.loader = 'LOADER:FAIL';
    }
  } catch (e) {
    out.loader = 'LOADER:ERR:' + String(e);
  }
  try {
    const h3 = globalThis.requireNapi('h3aoi', true);
    if (h3 && typeof h3.latLngToCell === 'function') {
      const cell = h3.latLngToCell(39.9042, 116.4074, 7);
      const disk = (typeof h3.gridDisk === 'function') ? h3.gridDisk(cell, 1) : [];
      out.jd = 'JD h3aoi: cell=' + String(cell) + ' disk=' + (Array.isArray(disk) ? disk.length : -1);
    } else {
      out.jd = 'JD h3aoi: LOAD_FAIL';
    }
  } catch (e) {
    out.jd = 'JD ERR:' + String(e);
  }
  try {
    const wa = globalThis.requireNapi('waanalytics', true);
    if (wa && typeof wa.add === 'function') {
      out.xhs = 'XHS waanalytics: add(123,456)=' + wa.add(123, 456);
    } else {
      out.xhs = 'XHS waanalytics: LOAD_FAIL';
    }
  } catch (e) {
    out.xhs = 'XHS ERR:' + String(e);
  }
  try {
    const fx = globalThis.requireNapi('fixture_napi', true);
    if (fx && typeof fx.add === 'function') {
      const sum = fx.add(19.5, 22.5);
      const gr = fx.greet('HarmonyOS');
      const raw = fx.readRaw('hello.txt');
      const mask = fx.runSelfTests();
      out.fx = 'ELF fixture: ' + sum + ' | ' + gr + ' | ' + raw + ' | mask=0x' + mask.toString(16);
    } else {
      out.fx = 'ELF fixture: LOAD_FAIL';
    }
  } catch (e) {
    out.fx = 'FX ERR:' + String(e);
  }
  console.info('[HapSimELF] RESULTS: ' + JSON.stringify(out));
  return out;
}

class Index extends ViewPU {
  constructor(parent, params, __localStorage, elmtId = -1, paramsLambda = undefined, extraInfo) {
    super(parent, __localStorage, elmtId, extraInfo);
    if (typeof paramsLambda === "function") this.paramsGenerator_ = paramsLambda;
    const res = runRealElfTests();
    this.__count = new ObservedPropertySimplePU(0, this, "count");
    this.__jdRes = new ObservedPropertySimplePU(res.jd, this, "jdRes");
    this.__xhsRes = new ObservedPropertySimplePU(res.xhs, this, "xhsRes");
    this.__fxRes = new ObservedPropertySimplePU(res.fx, this, "fxRes");
    this.setInitiallyProvidedValue(params);
    this.finalizeConstruction();
  }
  setInitiallyProvidedValue(params) {}
  updateStateVars(params) {}
  purgeVariableDependenciesOnElmtId(rmElmtId) {
    this.__count.purgeDependencyOnElmtId(rmElmtId);
    this.__jdRes.purgeDependencyOnElmtId(rmElmtId);
    this.__xhsRes.purgeDependencyOnElmtId(rmElmtId);
    this.__fxRes.purgeDependencyOnElmtId(rmElmtId);
  }
  aboutToBeDeleted() {
    this.__count.aboutToBeDeleted();
    this.__jdRes.aboutToBeDeleted();
    this.__xhsRes.aboutToBeDeleted();
    this.__fxRes.aboutToBeDeleted();
    SubscriberManager.Get().delete(this.id__());
    this.aboutToBeDeletedInternal();
  }
  get count() { return this.__count.get(); }
  set count(v) { this.__count.set(v); }
  get jdRes() { return this.__jdRes.get(); }
  set jdRes(v) { this.__jdRes.set(v); }
  get xhsRes() { return this.__xhsRes.get(); }
  set xhsRes(v) { this.__xhsRes.set(v); }
  get fxRes() { return this.__fxRes.get(); }
  set fxRes(v) { this.__fxRes.set(v); }

  initialRender() {
    this.observeComponentCreation2((elmtId, isInitialRender) => {
      Column.create();
      Column.width('100%');
      Column.height('100%');
      Column.backgroundColor('#0B1120');
      Column.justifyContent(FlexAlign.Center);
      Column.alignItems(HorizontalAlign.Center);
      Column.padding(16);
      Column.id('root_column');
    }, Column);

    this.observeComponentCreation2((elmtId, isInitialRender) => {
      Text.create('HAPSIM Real OHOS ELF + Release');
      Text.fontSize(17);
      Text.fontWeight(FontWeight.Bold);
      Text.fontColor('#38BDF8');
      Text.margin({ bottom: 14 });
      Text.id('title_text');
    }, Text);
    Text.pop();

    this.observeComponentCreation2((elmtId, isInitialRender) => {
      Text.create(this.jdRes);
      Text.fontSize(11);
      Text.fontColor('#FACC15');
      Text.margin({ bottom: 8 });
      Text.id('jd_result');
    }, Text);
    Text.pop();

    this.observeComponentCreation2((elmtId, isInitialRender) => {
      Text.create(this.xhsRes);
      Text.fontSize(12);
      Text.fontColor('#FB7185');
      Text.margin({ bottom: 8 });
      Text.id('xhs_result');
    }, Text);
    Text.pop();

    this.observeComponentCreation2((elmtId, isInitialRender) => {
      Text.create(this.fxRes);
      Text.fontSize(10);
      Text.fontColor('#4ADE80');
      Text.margin({ bottom: 16 });
      Text.id('fx_result');
    }, Text);
    Text.pop();

    this.observeComponentCreation2((elmtId, isInitialRender) => {
      Text.create('Clicks: ' + this.count);
      Text.fontSize(22);
      Text.fontWeight(FontWeight.Bold);
      Text.fontColor('#F8FAFC');
      Text.margin({ bottom: 16 });
      Text.id('counter_text');
    }, Text);
    Text.pop();

    this.observeComponentCreation2((elmtId, isInitialRender) => {
      Button.createWithLabel('Tap Release UI');
      Button.width(170);
      Button.height(48);
      Button.fontSize(15);
      Button.fontColor('#FFFFFF');
      Button.backgroundColor('#2563EB');
      Button.borderRadius(10);
      Button.id('tap_button');
      Button.onClick(() => {
        this.count = this.count + 1;
        console.info('[HapSimELF] Button clicked! count=' + this.count);
      });
    }, Button);
    Button.pop();

    Column.pop();
  }
  rerender() { this.updateDirtyElements(); }
}

loadDocument(new Index(undefined, {}, undefined, -1, () => {}, { page: "entry/src/main/ets/pages/Index.ets", line: 1, col: 1 }));
