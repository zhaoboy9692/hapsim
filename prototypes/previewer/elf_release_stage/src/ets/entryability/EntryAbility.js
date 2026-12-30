import UIAbility from '@ohos:app.ability.UIAbility';
export default class EntryAbility extends UIAbility {
  onCreate() {
    console.info('[HapSimELF] EntryAbility.onCreate (Release mode, no debugLine)');
  }
  onWindowStageCreate(windowStage) {
    windowStage.loadContent('pages/Index', (err) => {
      if (err && err.code) {
        console.error('[HapSimELF] loadContent err: ' + JSON.stringify(err));
      } else {
        console.info('[HapSimELF] loadContent pages/Index OK');
      }
    });
  }
}
