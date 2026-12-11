// 物理面板几何探测（fb 坐标系）
//
// 版权：本文件为 PenBili-CVI 的 S7 Pro 适配新增，作者 Lansz兰山竹（2026-12），GPL-3.0。
//
// 为什么需要这个模块：`/dev/fb0` 的可见分辨率随机型不同——
//   有道 X5      : 254 宽 × 800 高
//   S7 Pro (y08) : 240 宽 × 1020 高
// JS 侧如果硬编码 254×800，在 S7 Pro 上算出的视频矩形会超出面板（x 变负 / 宽超 240），
// 贴在 fb 上就是"视频错位"。所以物理矩形一律基于 native 侧探测到的真实几何计算。
//
// 探测来源：native `player.info()` 的 fbXres/fbYres（ioctl 优先、sysfs 兜底，
// 见 native/csrc/player.c 的 fb_open）→ 失败回退 screen.js 的 PHYSICAL 常量（X5 值）。
//
// **不做跨调用缓存**：面板几何只在开播时探一次，一次 ioctl 的代价远小于一次 ffmpeg 起播；
// 而缓存会把"探测失败"钉死到进程生命周期（插件晚于页面加载时就会永久退化到 254x800，
// 在 S7 Pro 上正是错位的来源）。这里只把上一次结果留给诊断页展示。
import { PHYSICAL, resolveLogical, resolvePhysical } from './screen.js';

const DEFAULT_SOURCE = 'default';

let last = { panel: PHYSICAL, source: DEFAULT_SOURCE, probed: false };

// 纯函数：探测一次面板几何。永远不抛（探测失败不是致命错误，回退默认值即可）。
// 返回 { panel, source, probed }
export async function probePanel(player) {
  try {
    const info = player && typeof player.info === 'function' ? await player.info() : null;
    const p = resolvePhysical(info);
    if (p) return { panel: p, source: (info && info.fbSource) || 'native', probed: true };
    // native 探测失败兜底：direction 270 下 fb = Falcon 逻辑面转置。
    // X5 800x254→254x800、S6 640x260→260x640、S7 1020x240→240x1020 全部成立，
    // 比固定回退 X5 的 254x800 更接近真机（S6/S7 上固定回退必然错位）。
    const logical = resolveLogical();
    if (logical.width > 0 && logical.height > 0) {
      const panel = { width: logical.height, height: logical.width };
      const base = (info && info.fbSource) ? 'default(' + info.fbSource + ')' : 'default';
      // 推导结果与 X5 常量相同（Node 单测 / 无 Falcon 全局时必然如此）→ 沿用旧来源串
      if (panel.width === PHYSICAL.width && panel.height === PHYSICAL.height) {
        return { panel: PHYSICAL, source: base, probed: false };
      }
      const src = (info && info.fbSource) ? 'logical(' + info.fbSource + ')' : 'logical';
      return { panel: panel, source: src, probed: false };
    }
    if (info && info.fbSource) return { panel: PHYSICAL, source: DEFAULT_SOURCE + '(' + info.fbSource + ')', probed: false };
    return { panel: PHYSICAL, source: DEFAULT_SOURCE, probed: false };
  } catch (e) {
    return { panel: PHYSICAL, source: DEFAULT_SOURCE + '(error)', probed: false };
  }
}

// 播放前调用：拿本次要用的面板几何（每次都探，避免把失败结果钉死）
export async function getPanel(player) {
  const r = await probePanel(player);
  last = r;
  return r.panel;
}

// 诊断页用：最近一次探测的几何 + 来源（ioctl / sysfs / default）
export function panelInfo() {
  return { panel: last.panel, source: last.source, probed: last.probed };
}

// 单测与诊断重跑用
export function resetPanelCache() {
  last = { panel: PHYSICAL, source: DEFAULT_SOURCE, probed: false };
}

// 已知几何时直接注入（单测覆盖 S7 Pro 的 240×1020 / 诊断页强制指定）
// 返回 false 表示入参非法；注入后 panelInfo 可见，但 getPanel 仍以真实探测为准。
export function setPanel(panel) {
  const w = panel && Math.round(panel.width);
  const h = panel && Math.round(panel.height);
  if (w > 0 && h > 0) {
    last = { panel: { width: w, height: h }, source: 'override', probed: true };
    return true;
  }
  return false;
}
