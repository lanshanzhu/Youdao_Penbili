import { BasePage } from './base-page.js';

// 设计宽度仍然是 X5 的 800px（Falcon 以 setViewPort 为基准把 CSS 等比缩放到真实
// 逻辑面）。但真实逻辑面各机型不同：X5 800x254、S6 640x260、S7 Pro 1020x240。
// CSS 高度写死 254px 会在非 X5 机型上留白/溢出 → 现在由 services/viewport.js 读取
// $currentScreenWidth/$currentScreenHeight 算出 designHeight，各页面 :style 使用。
// 物理面板（fb）几何仍由 native 侧 ioctl 探测（见 native/csrc/player.c fb_open）。
import { DESIGN_WIDTH, viewportForApp, setViewportInfo } from './services/viewport.js';
import { getPlayerModule } from './services/player.js';

class App extends $falcon.App {
  constructor() {
    super();
  }

  onLaunch(options) {
    super.onLaunch(options);
    this.setViewPort(DESIGN_WIDTH);
    $falcon.useDefaultBasePageClass(BasePage);
    // 触发一次运行时视口探测：结果由各页面 :style 取用（未取到时回退 800x254）。
    viewportForApp();
    // falcon 上 $currentScreenWidth/Height 读不到 → 用 native fb 几何作尺寸源。
    getPlayerModule().then((mod) => (mod && typeof mod.info === 'function') ? mod.info() : null)
      .then((info) => { if (info) setViewportInfo(info); })
      .catch(() => {});
  }

  onShow() {
    super.onShow();
  }

  onHide() {
    super.onHide();
  }

  onDestroy() {
    super.onDestroy();
  }
}

export default App;
