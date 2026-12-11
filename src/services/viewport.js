// 运行时视口自适应（纯函数，Node 可单测）
//
// 版权：本文件为 PenBili-CVI 的 S6/S6 Pro/S7 Pro 适配新增，作者 Lansz兰山竹（2026-12），GPL-3.0。
//
// 问题：app.js 写死 setViewPort(800)，容器把 CSS 按 viewPort 基准等比缩放到真实
// 逻辑面宽度。CSS 骨架按 X5 的 800x254 写死，于是缩放后 CSS 高度 =
// 254 * (realW / 800)：只有 X5(800x254) 恰好铺满，S6(640x260 横屏) 会留白，
// S7 Pro(1020x240) 会溢出。用户反馈「UI 不是全屏，下方有空的部分」即此。
//
// 方案：读取 Falcon 运行时全局 $currentScreenWidth/$currentScreenHeight 得到真实
// 逻辑面尺寸，按「设计宽度 800 保持不变」算出该机型的逻辑设计高度：
//   scale = realW / 800
//   designH = realH / scale = 254 * realH / realW
// 根容器与所有高度列的 inline style 用 designH（而不是写死 254px），宽度列按
// scale 比例分配（bar/content/play/info）；Falcon 缩放后 CSS 坐标恰好铺满真实屏幕。
// 取不到运行时全局（Node 单测）时回退 X5 的 800x254 → 所有历史行为不变。
import { LOGICAL } from './screen.js';

export const DESIGN_WIDTH = 800;
export const DESIGN_HEIGHT = LOGICAL.height; // 254

const DESIGN_BAR = 174;
const DESIGN_VIDEO = 452;
const DESIGN_INFO = DESIGN_WIDTH - DESIGN_BAR - DESIGN_VIDEO; // 174
const DESIGN_CONTENT = DESIGN_WIDTH - DESIGN_BAR;             // 626
const DESIGN_PANEL = DESIGN_WIDTH - DESIGN_VIDEO;             // 348

// app 启动时由 player.info() 写入；falcon 上 $currentScreenWidth/Height 读不到，
// fb 几何是唯一可靠的尺寸源（native ioctl 探测，竖屏时转置成横屏逻辑面）。
let cachedFb = null;
export function setViewportInfo(info) { cachedFb = info || null; }

function pos(v, fallback) {
  const n = typeof v === 'number' ? v : parseFloat(v);
  return isFinite(n) && n > 0 ? Math.round(n) : fallback;
}

function runtimeSize() {
  let w = 0;
  let h = 0;
  try {
    if (typeof $currentScreenWidth !== 'undefined') w = pos($currentScreenWidth, 0);
  } catch (e) { /* 非 Falcon 环境 */ }
  try {
    if (typeof $currentScreenHeight !== 'undefined') h = pos($currentScreenHeight, 0);
  } catch (e) { /* 同上 */ }
  return { w: w, h: h };
}

// 返回 { width, height, scale, designWidth, designHeight, cols, source }
// cols = 按设计空间给出的所有容器尺寸（px，字符串），供 .vue 的 :style 使用。
export function resolveViewport(fb) {
  const rt = runtimeSize();
  fb = fb || cachedFb;
  // 尺寸源优先级：Falcon 运行时全局 > player.info() fb 几何 > 默认 800x254。
  // 实测 falcon 上 $currentScreenWidth/Height 常读不到（回到 default），而 fb 几何
  // 由 native ioctl 稳定给出；fb 为竖屏(高>宽)时转置成横屏逻辑面（direction 270）。
  let fbW = 0;
  let fbH = 0;
  if (fb) {
    const w = pos(fb.width || fb.fbXres, 0);
    const h = pos(fb.height || fb.fbYres, 0);
    if (w > 0 && h > 0) {
      fbW = h > w ? h : w;  // 逻辑宽 = 面板长边
      fbH = h > w ? w : h;  // 逻辑高 = 面板短边
    }
  }
  const realW = rt.w > 0 ? rt.w : (fbW > 0 ? fbW : DESIGN_WIDTH);
  const realH = rt.h > 0 ? rt.h : (fbH > 0 ? fbH : DESIGN_HEIGHT);
  const scale = realW / DESIGN_WIDTH;
  const designH = Math.max(1, Math.round(realH / scale));
  const bar = DESIGN_BAR;
  const video = DESIGN_VIDEO;
  const info = DESIGN_INFO;
  const content = DESIGN_CONTENT;
  const panel = DESIGN_PANEL;
  // 首帧 info() 尚未到达时 source=default，此时用 100% 让容器铺满（CSS 高度自适应），
  // 拿到 fb 后用精确 px，二者在 X5 上都是 254，历史行为不变。
  const fillH = (rt.w > 0 && rt.h > 0) || fbW > 0 ? designH + 'px' : '100%';
  const cols = {
    page: { width: DESIGN_WIDTH + 'px', height: fillH },
    bar: { width: bar + 'px', height: fillH },
    content: { width: content + 'px', height: fillH },
    list: { width: content + 'px', height: fillH },
    vrow: { height: Math.round(72 * designH / DESIGN_HEIGHT) + 'px' },
    play: { width: video + 'px', height: fillH },
    hole: { width: video + 'px', height: fillH },
    info: { width: info + 'px', height: fillH },
    qrWrap: { width: content + 'px', height: fillH },
    artScroll: { width: video + 'px', height: fillH },
    comments: { width: content + 'px', height: fillH },
    diagPanel: { width: panel + 'px', height: fillH },
    diagVideo: { width: video + 'px', height: fillH }
  };
  return {
    width: realW,
    height: realH,
    scale: scale,
    designWidth: DESIGN_WIDTH,
    designHeight: designH,
    cols: cols,
    source: rt.w > 0 && rt.h > 0 ? 'runtime' : (fbW > 0 ? 'fb' : 'default')
  };
}

// app.js 使用：setViewPort 仍传设计宽度 800（保持缩放规则不变），但布局高度
// 由 resolveViewport().designHeight 提供，二者组合铺满真实屏幕。
export function viewportForApp() {
  const v = resolveViewport();
  return { viewPort: DESIGN_WIDTH, designHeight: v.designHeight, source: v.source };
}


// 登录二维码的自适应布局（纯函数，Node 可单测）
// 背景：二维码渲染原本写死 QR_CELL=4 / qr-box 228x228，只有 X5(designH=254) 装得下；
// S7 Pro 逻辑面 1020x240 → designH=188，228px 的盒子底部被裁，用户看到"只显示一半"。
// 方案：按 designHeight 反推每模块像素 cell（X5=4、S6=5、S7 Pro=3），盒边长与
// 垂直居中边距一并返回；X5 参数与历史逐像素一致（228px / margin-top 13px）。
export function qrLayout(designHeight, qrSize, quiet) {
  const modules = (qrSize > 0 ? qrSize : 49) + (quiet >= 0 ? quiet : 4) * 2;
  const budget = Math.max(0, designHeight - 12); // 上下各留 6px 呼吸区
  let cell = Math.floor(budget / modules);
  if (cell < 2) cell = 2;
  if (cell > 6) cell = 6;
  const boxPx = modules * cell;
  const marginTopPx = Math.max(0, Math.round((designHeight - boxPx) / 2));
  return { cell: cell, boxPx: boxPx, marginTopPx: marginTopPx, modules: modules };
}
