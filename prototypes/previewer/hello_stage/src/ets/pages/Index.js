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
