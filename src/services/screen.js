// 屏幕几何（纯函数，Node 可单测）
//
// 版权：上游 PenBili-CVI（GPL-3.0）；S7 Pro 适配 Lansz兰山竹（2026-12）
//
// 设备 profile：
//   有道 X5      : logical 800x254，physical(fb) 254x800，direction 270
//   S7 Pro (y08) : logical 800x254，physical(fb) 240x1020，direction 270
//   S6 Pro (plum): logical 800x254，physical(fb) 260x640，direction 270
//   S6   (coco)  : logical 800x254，physical(fb) 260x640，direction 270
//   触控         : direction 270
//
// 注意：S6 系列的 260x640 来自 dictpen-vm/packs/s6pro/pack.toml 的
// [display] xres=640 yres=260 rotation=270（fb 物理 = 260x640），与 S7 Pro 的
// 240x1020 不同；运行时仍优先用 player.info() 的 ioctl 真值。
//
// 关键：`PHYSICAL` 是**/dev/fb0 的坐标系**（fb 的 xres/yres），不是"旋转后"的尺寸。
// X5 的 fb 是 254 宽 × 800 高，所以 PHYSICAL = {254,800}；S7 Pro 的 fb 是
// 240 宽 × 1020 高，PHYSICAL 必须是 {240,1020}。硬编码 254x800 在 S7 上会把
// 视频矩形算到面板外（x 变负、宽度超出 240），这就是"视频错位"的根因。
//
// 因此 PHYSICAL 改为**运行时探测**（native 侧 ioctl 优先，见 native/csrc/player.c 的
// fb_open），本文件的常量只是探测不可用时的兜底默认值。
//
// 逻辑→物理的映射带**比例缩放**：
//   direction 270 下，逻辑宽 → 物理高、逻辑高 → 物理宽，
//   pw = h * panel.width  / logical.height
//   ph = w * panel.height / logical.width
// 在 X5 上（panel 254x800 / logical 800x254）缩放系数恰好都是 1，结果与旧版逐字节一致；
// 在 S7 Pro 上（panel 240x1020）自动缩放，且最后再做面板内裁剪，保证永不越界。
//
// 本项目布局：视频洞放**逻辑左列** {0,0,452,254}，右列 348px 给步骤面板。

export const LOGICAL = { width: 800, height: 254 };
export const PHYSICAL = { width: 254, height: 800 };
export const DIRECTION = 270;

// 左列视频洞的逻辑宽度（16:9 信箱适配 800x254 → 452x254）
export const VIDEO_COL_WIDTH = 452;

// 左侧选项栏宽度（浏览态与播放态共用同一列）
export const BAR_WIDTH = 174;

function num(v, fallback) {
  const n = typeof v === 'number' ? v : parseFloat(v);
  return isFinite(n) && n > 0 ? Math.round(n) : fallback;
}

// Falcon 运行时逻辑面宽度：官方 y08 应用就是靠 parseInt($currentScreenWidth) 取真实宽度
// （桌面 amr 的 SystemDialog.vue / VideoContainer.vue 均如此）。取不到就回退常量。
function runtimeLogicalWidth() {
  try {
    if (typeof $currentScreenWidth !== 'undefined' && $currentScreenWidth) {
      return num($currentScreenWidth, 0);
    }
  } catch (e) {
    /* 非 Falcon 环境（Node 单测）没有该全局，走默认 */
  }
  return 0;
}

function runtimeLogicalHeight() {
  try {
    if (typeof $currentScreenHeight !== 'undefined' && $currentScreenHeight) {
      return num($currentScreenHeight, 0);
    }
  } catch (e) {
    /* 同上 */
  }
  return 0;
}

// 逻辑空间：优先 Falcon 运行时真值，否则用本文件常量。
// 与 services/viewport.js::resolveViewport() 同源（都读 $currentScreenWidth/Height），
// 保证 UI 铺满的尺寸与视频逻辑矩形使用同一套几何，避免出现"视频洞对不上视频"。
export function resolveLogical(fb) {
  const w = runtimeLogicalWidth();
  const h = runtimeLogicalHeight();
  if (w > 0 && h > 0) return { width: w, height: h };
  // Falcon 运行时全局缺失时（实测 S6 Pro 模拟器），用 player.info() 的 fb 几何兜底：
  // fb 竖屏(高>宽) → 逻辑面 = 转置后的横屏（长边×短边）。
  if (fb) {
    const fw = num(fb.width || fb.fbXres, 0);
    const fh = num(fb.height || fb.fbYres, 0);
    if (fw > 0 && fh > 0) {
      return fw > fh ? { width: fw, height: fh } : { width: fh, height: fw };
    }
  }
  return { width: LOGICAL.width, height: LOGICAL.height };
}

// 物理空间（fb 坐标系）：由 player.info() 的探测结果得出。
//   info.fbXres / info.fbYres 是 /dev/fb0 的可见分辨率（FBIOGET_VSCREENINFO 或 sysfs）
// 探测失败返回 null，由调用方回退到 PHYSICAL 常量。
export function resolvePhysical(info) {
  if (!info) return null;
  const w = num(info.fbXres, 0);
  const h = num(info.fbYres, 0);
  if (w > 0 && h > 0) return { width: w, height: h };
  return null;
}

// 逻辑空间信箱适配：返回 { x, y, width, height }（居中）
export function fitLogicalRect(videoWidth, videoHeight, logical) {
  const box = logical || LOGICAL;
  const vw = num(videoWidth, 640);
  const vh = num(videoHeight, 360);
  const boxAspect = box.width / box.height;
  const aspect = vw / vh;
  let w;
  let h;
  if (aspect >= boxAspect) {
    w = box.width;
    h = Math.round(box.width / aspect);
  } else {
    h = box.height;
    w = Math.round(box.height * aspect);
  }
  if (w > box.width) w = box.width;
  if (h > box.height) h = box.height;
  return {
    x: Math.round((box.width - w) / 2),
    y: Math.round((box.height - h) / 2),
    width: w,
    height: h
  };
}

// 本项目的视频逻辑矩形：信箱适配后靠左放在视频列内（右侧面板不被盖住）
export function probeLogicalVideoRect(videoWidth, videoHeight, logical) {
  const box = logical || LOGICAL;
  const fit = fitLogicalRect(videoWidth, videoHeight, box);
  return { x: 0, y: fit.y, width: fit.width, height: fit.height };
}

// 逻辑矩形 → 物理矩形（direction 270：逻辑宽→物理高、逻辑高→物理宽，带比例缩放 + 面板内裁剪）
export function logicalRectToPhysicalRect(rect, logical, physical) {
  const box = logical || LOGICAL;
  const panel = physical || PHYSICAL;
  const w = num(rect.width, box.height);
  const h = num(rect.height, box.width);

  // direction 270 的轴互换
  let pw = Math.round((h * panel.width) / box.height);
  let ph = Math.round((w * panel.height) / box.width);

  // 缩放后仍要落在面板内：四舍五入可能多出 1px，直接 clamp
  if (pw > panel.width) pw = panel.width;
  if (ph > panel.height) ph = panel.height;
  if (pw < 1) pw = 1;
  if (ph < 1) ph = 1;

  let x = Math.round((panel.width - pw) / 2);
  let y = Math.round((panel.height - ph) / 2);
  if (x < 0) x = 0;
  if (y < 0) y = 0;
  if (x + pw > panel.width) x = panel.width - pw;
  if (y + ph > panel.height) y = panel.height - ph;

  return { x: x, y: y, width: pw, height: ph };
}

// direction 0 的 fb（S6 Pro VM / Cherry V0）：逻辑宽→物理宽、逻辑高→物理高（不转置）。
// S7/X5/真机 S6 都走 direction 270 的 logicalRectToPhysicalRect，历史行为不变。
export function unrotatedRectToPhysicalRect(rect, logical, physical) {
  const box = logical || LOGICAL;
  const panel = physical || PHYSICAL;
  const sx = panel.width / box.width;
  const sy = panel.height / box.height;
  let w = Math.round(rect.width * sx);
  let h = Math.round(rect.height * sy);
  if (w > panel.width) w = panel.width;
  if (h > panel.height) h = panel.height;
  if (w < 1) w = 1;
  if (h < 1) h = 1;
  let x = Math.round(rect.x * sx);
  let y = Math.round(rect.y * sy);
  if (x < 0) x = 0;
  if (y < 0) y = 0;
  if (x + w > panel.width) { w = panel.width - x; if (w < 1) w = 1; }
  if (y + h > panel.height) { h = panel.height - y; if (h < 1) h = 1; }
  return { x: x, y: y, width: w, height: h };
}

// 在给定物理区域里按**视频真实宽高比**等比信箱适配（居中）。
//
// 为什么必须单独做这一步（S7 Pro「视频错位/变形」的真正根因）：
// 设计空间是 800x254，而 S7 Pro 的实际逻辑面是 1020x240（= 240x1020 面板旋转 270°），
// Falcon 会把 setViewPort(800) 的布局**非等比**拉伸到 1020x240：
//   kx = 1020/800 = 1.275（横向）、ky = 240/254 = 0.945（纵向）。
// 如果直接把设计空间的矩形按这两个系数各向异性放大成物理矩形，视频就被横向拉长 35%，
// 画面上表现为「横着摊开、人像变胖」，位置也会偏离预期。
//
// X5 上设计空间恰好等于物理空间的转置（800x254 ↔ 254x800），kx=ky=1，
// 本函数对 16:9 输入返回的区域与原矩形逐像素相同，历史行为不变。
//
// 旋转 270° 后物理宽对应视频高，所以目标物理宽高比 = videoHeight / videoWidth。
export function fitPhysicalRectToVideo(videoWidth, videoHeight, region, transposed) {
  const r = region || { x: 0, y: 0, width: PHYSICAL.width, height: PHYSICAL.height };
  const vw = num(videoWidth, 16);
  const vh = num(videoHeight, 9);
  const rw = Math.max(1, Math.round(r.width));
  const rh = Math.max(1, Math.round(r.height));
  // direction 270 的 fb：物理宽对应视频高 → 目标宽高比 = videoHeight/videoWidth。
  // direction 0 的 fb（S6 Pro VM / Cherry V0 overlay）：物理宽对应视频宽 → videoWidth/videoHeight。
  const target = transposed === false ? vw / vh : vh / vw;
  const regionRatio = rw / rh;

  let w;
  let h;
  if (regionRatio > target) {
    // 区域比视频"更宽"：高度受限，左右留边
    h = rh;
    w = Math.round(h * target);
  } else {
    // 区域比视频"更窄"：宽度受限，上下留边
    w = rw;
    h = Math.round(w / target);
  }
  if (w > rw) w = rw;
  if (h > rh) h = rh;
  if (w < 1) w = 1;
  if (h < 1) h = 1;

  const x = Math.round(r.x + (rw - w) / 2);
  const y = Math.round(r.y + (rh - h) / 2);
  return { x: x, y: y, width: w, height: h };
}

// native 需要的物理视频矩形（含偶数对齐，避免行字节错位）
// opts: { logical, physical } —— 传了就用（运行时探测值），不传用默认常量
export function probeVideoRects(videoWidth, videoHeight, opts) {
  const o = opts || {};
  const box = o.logical || LOGICAL;
  const panel = o.physical || PHYSICAL;
  const transposed = o.transposed !== undefined
    ? !!o.transposed
    : panel.height > panel.width;
  const logical = probeLogicalVideoRect(videoWidth, videoHeight, box);
  // 先把逻辑矩形（各向异性）映射成物理区域，再让画面按真实宽高比信箱适配进该区域
  const region = transposed
    ? logicalRectToPhysicalRect(logical, box, panel)
    : unrotatedRectToPhysicalRect(logical, box, panel);
  const physical = fitPhysicalRectToVideo(videoWidth, videoHeight, region, transposed);
  return { logical: logical, physical: physical };
}

// 播放态视频矩形：**必须信箱适配到视频列 452x254**（不能用全屏 800 作 box：
// 21:9 等比 16:9 更宽的视频在全屏 box 下按高适配得 w=593>452 → blit 越出列、
// 溢出到左右栏（真机实测 bug）；16:9 恰好 452 所以历史未暴露）。
// 列内居中与全屏居中数学恒等（174+(452-w)/2 ≡ (800-w)/2），logicalRectToPhysicalRect
// 的"居中=真实旋转变换"前提（video_player 真机证据）继续成立。
export function playVideoRects(videoWidth, videoHeight, opts) {
  const o = opts || {};
  const box = o.logical || LOGICAL;
  const panel = o.physical || PHYSICAL;
  const transposed = o.transposed !== undefined
    ? !!o.transposed
    : panel.height > panel.width;
  const fit = fitLogicalRect(videoWidth, videoHeight, { width: VIDEO_COL_WIDTH, height: box.height });
  const logical = {
    x: Math.round((box.width - fit.width) / 2),
    y: fit.y,
    width: fit.width,
    height: fit.height
  };
  const region = transposed
    ? logicalRectToPhysicalRect(logical, box, panel)
    : unrotatedRectToPhysicalRect(logical, box, panel);
  const physical = fitPhysicalRectToVideo(videoWidth, videoHeight, region, transposed);
  return { logical: logical, physical: physical };
}

// 逻辑点 → 物理点（四种 direction 的纯函数；触控/调试对拍用）
export function logicalToPhysicalPoint(point, direction, logical, physical) {
  const box = logical || LOGICAL;
  const panel = physical || PHYSICAL;
  const x = Math.round(typeof point.x === 'number' ? point.x : 0);
  const y = Math.round(typeof point.y === 'number' ? point.y : 0);
  const cx = Math.min(Math.max(x, 0), box.width - 1);
  const cy = Math.min(Math.max(y, 0), box.height - 1);
  const dir = ((Math.round(direction / 90) * 90) % 360 + 360) % 360;
  // 非 1:1 面板（S7 Pro 240x1020）也按比例换算，保证触控点不偏
  const sx = panel.width / box.height;
  const sy = panel.height / box.width;
  let px;
  let py;
  if (dir === 0) {
    px = cx;
    py = cy;
  } else if (dir === 90) {
    px = cy;
    py = box.width - 1 - cx;
  } else if (dir === 180) {
    px = box.width - 1 - cx;
    py = box.height - 1 - cy;
  } else {
    px = box.height - 1 - cy;
    py = cx;
  }
  if (dir === 270) return { x: Math.round(px * sx), y: Math.round(py * sy) };
  return { x: Math.round(px), y: Math.round(py) };
}

// 物理矩形是否落在面板内（native 侧入参校验的前置检查）
export function isRectInsidePanel(rect, panel) {
  const p = panel || PHYSICAL;
  if (!rect) return false;
  const x = Math.round(rect.x);
  const y = Math.round(rect.y);
  const w = Math.round(rect.width);
  const h = Math.round(rect.height);
  if (w <= 0 || h <= 0) return false;
  if (x < 0 || y < 0) return false;
  if (x + w > p.width || y + h > p.height) return false;
  return true;
}


/* ---------- 3.6.2 可拖动进度条工具（移植自 P5 RK 版，Lansz兰山竹，GPL-3.0） ----------
 * 左栏宽 174，左右 padding 各 8 → 轨道可见宽 158，实际命中宽 = 158 - 8×2 = 142。
 * 笔尖触点 pageX 是设计空间坐标（左栏从 x=0 开始），所以命中测试只需减左 padding。
 * 拖动期间不向 native 下发 seek（一次 seek 要重建管线，连发会黑闪），
 * touchend 只发最后一次落点 —— 天然 debounce。 */
export const SEEK_PAD_X = 8;
export const SEEK_TRACK_W = 142;
export const SEEK_KNOB_W = 12;
export const SEEK_FILL_MAX = SEEK_TRACK_W - SEEK_KNOB_W; // 130

// 触点 x（设计空间 px）→ [0,1] 比例；非数字返回 null
export function seekRatioFromX(x, trackWidth) {
  const n = Number(x);
  if (!isFinite(n)) return null;
  const w = Number(trackWidth) > 0 ? Number(trackWidth) : SEEK_TRACK_W;
  const r = (n - SEEK_PAD_X) / w;
  if (!isFinite(r)) return null;
  return r < 0 ? 0 : r > 1 ? 1 : r;
}

// [0,1] 比例 → 填充像素宽（右端留圆点直径，否则圆点顶出轨道）
export function seekFillWidth(ratio, fillMax) {
  const r = Number(ratio);
  if (!isFinite(r)) return 0;
  const max = Number(fillMax) > 0 ? Number(fillMax) : SEEK_FILL_MAX;
  const w = Math.round(max * (r < 0 ? 0 : r > 1 ? 1 : r));
  return w < 0 ? 0 : w > max ? max : w;
}
