import { UIAbility, Want } from '@kit.AbilityKit';
import { window } from '@kit.ArkUI';
import bridge from 'libarktsbridge.so';
import gadget from 'libgadgetloader.so';
import { Counter } from '../model/Counter';

export default class EntryAbility extends UIAbility {
  onCreate(want: Want): void {
    if (want.parameters?.fridaGadget === 'required') {
      bridge.registerHeapType({ name: 'Counter', module: 'entry', file: 'ets/model/Counter.ets' }, Counter);
      gadget.load(this.context.filesDir);
    }
  }

  onWindowStageCreate(windowStage: window.WindowStage): void {
    windowStage.loadContent('pages/Index');
  }
}
