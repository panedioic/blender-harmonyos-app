import { hilog } from '@kit.PerformanceAnalysisKit';
import testNapi from 'libentry.so';

const DOMAIN = 0x0000;
const TAG = 'BlenderSubWin';

@Entry
@Component
struct SubWindowPage {
  @State winId: number = 0;
  private ctrl: XComponentController = new XComponentController();

  aboutToAppear(): void {
    const v = AppStorage.get<number>('pendingSubWinId');
    this.winId = (v === undefined || v === null) ? 0 : v;
    hilog.info(DOMAIN, TAG, `SubWindowPage aboutToAppear winId=${this.winId}`);
  }

  build() {
    Stack() {
      XComponent({
        id: `blender_sub_${this.winId}`,
        type: XComponentType.SURFACE,
        libraryname: 'entry',
        controller: this.ctrl,
      })
        .width('100%')
        .height('100%')
        .onLoad(() => {
          hilog.info(DOMAIN, TAG, `sub XComponent onLoad id=${this.winId}`);
        })
        .onDestroy(() => {
          hilog.info(DOMAIN, TAG, `sub XComponent onDestroy id=${this.winId}`);
        })
    }
    .width('100%')
    .height('100%')
    .focusable(true)                                // 让容器能拿键盘焦点
    .defaultFocus(true)                             // 打开子窗口时默认聚焦
    .onKeyEvent((event: KeyEvent) => {
      if (event.type === KeyType.Down || event.type === KeyType.Up) {
        const action = event.type === KeyType.Down ? 1 : 0;
        testNapi.sendKeyEventW(this.winId, action, event.keyCode, event.metaKey);
      }
      return true;                                  // 消费掉,不冒泡到系统
    })
  }
}
