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
