/* S6 / S6 Pro / S7 Pro 适配：Lansz兰山竹（2026-12），GPL-3.0；原生下载落盘能力移植自 P5 RK 版。 */
// 本地下载与播放（Penbili_Lansz）
//
// 【为什么下载走 native libcurl 而不是 $falcon.jsapi.http.downloadFile】
//   1. B 站流地址必须带 UA + Referer，缺一个就是 403（真机取流一直是这么带的）；
//      downloadFile 的参数形态没有文档，是否接受自定义头无法确认。
//   2. net.js 的 httpGetBinary 会把整个响应读进内存再拷成 ArrayBuffer；
//      durl 是完整 MP4，几十 MB 会直接撑爆 QuickJS 堆。
//   native 侧新增的 startDownload 是 fwrite 边收边写，内存只留游标
//   （见 httpjson.c 的「下载落盘」段）。
//
// 【为什么只下 durl 单文件，不下 DASH 双流】
//   durl（platform=html5, fnval=1）返回的是**一个自带音轨的完整 MP4**，
//   存下来就能播，不需要合并。DASH 是视频/音频两个独立 m4s，落盘后要
//   自己 mux 成 mp4/mkv，设备上没有 mp4box 这类库，ffmpeg 虽然存在但
//   再拉一次子进程做合并属于额外风险。所以这里走 durl。
//   画质固定 qn=16（640×360）：与播放侧 durl 阶梯同一条实测结论 ——
//   qn=32 的 durl 实际是 852×480，超本机解码预算。
//
// 【目录】/userdisk/Favorite/Penbili_Lansz
//   Favorite 是系统「文件互传/收藏」共用的可写区，用户用系统文件管理器
//   也能看到这些视频。拼写以真机 ls 为准（见 DIR 的注释）。

import { logWarn, getJson, setJson } from './storage.js';
import { headersToLines } from './net.js';

/*
 * 【为什么下载任务要落 storage】
 * 真机实测（2026-11-28）：用户在播放页点「下载」后退出，页面 onHide/onUnload
 * 会跑，内存态 dl.cur 随之丢失；而 native 线程其实还在写盘。结果就是
 * 「点了下载什么都没发生」——文件在写，UI 却不知道。
 * 所以任务描述（id/路径/标题/bvid）持久化，重进 app 时恢复跟踪。
 * 注意 id 是**进程内**自增的：miniapp 被重启后旧 id 就失效了，
 * 恢复时先用 dlProgress(id) 探一次，探不到（返回 null）说明任务已随
 * 进程消失，改为按文件是否落盘来判定，不假装还在下载。
 */
export const DL_TASK_KEY = 'bili_dl_task';

/*
 * 目标目录。
 * 注意是 Favorite（e-a）不是 Favourite：系统里这块目录的真机实名是
 * /userdisk/Favorite（framework 的 presetpkgs、文件互传都落在这里），
 * 拼错会新建出一个用户看不见的空目录。
 */
export const DL_DIR = '/userdisk/Favorite/Penbili_Lansz';

export const DL_QN = 16;            // durl 640x360，见文件头
export const DL_TIMEOUT_MS = 600000; // 10 分钟：几十 MB 在弱网下也够
/*
 * 文件名预算：**必须按「完整绝对路径」算，不能只算标题**。
 *
 * native 侧 pb2_src_open() 把路径 snprintf 进 pb2_src_t.location
 * （PB2_SRC_FIFO_MAX 字节），超长会**静默截断**：filesrc 拿着被砍掉尾巴的
 * 路径去 open()，文件明明躺在磁盘上却报 "No such file or directory"，
 * 表现就是「某些下载的视频无法播放」，而且和标题长短严格相关 ——
 * 短标题能播、长标题不能播，看着像玄学。
 *
 * 真机实录（P5，DL_DIR 32 字节 + 标题 + _BV1d5W26QEmZ.mp4）：
 *   「仅一集压抑极限！10月最疯新番！满足作者私欲的逆天产物？」→ 整条 130 字节，
 *   旧上限 128 → 截掉末尾 → 播不了。
 *
 * 现在按完整路径反推标题预算（含同名去重的 "(99)" 与结尾 NUL 余量）。
 * native 的 location 缓冲同步放宽到 512，这里取 400 留足安全带。
 */
const MAX_PATH_BYTES = 400;
const SUFFIX_RESERVE = 8;          // "(99)" 同名去重的最大额外字节

/* 标题可用的字节数：完整路径上限 − 目录 − 分隔符 − "_BVxxxxxxxxxx.mp4" − 去重余量 */
function nameBudget(bvid) {
  const bv = /^BV[0-9A-Za-z]{10}$/.test(String(bvid || '')) ? String(bvid) : '';
  const tail = (bv ? '_' + bv : '') + '.mp4';
  return MAX_PATH_BYTES - byteLen(DL_DIR) - 1 - byteLen(tail) - SUFFIX_RESERVE;
}

let mod = null;
let tried = false;

async function loadDl() {
  if (tried) return mod;
  tried = true;
  try {
    const m = await import('httpjson');
    const cand = m && (typeof m.startDownload === 'function' ? m : m.default);
    mod = cand && typeof cand.startDownload === 'function' ? cand : null;
  } catch (e) {
    mod = null;
  }
  if (!mod) logWarn('[dl] native 下载能力不可用（libjsapi_httpjson.so 缺 startDownload）');
  return mod;
}

/* 能力探测：UI 据此决定「下载」按钮是显示还是置灰 */
export async function downloadAvailable() {
  const m = await loadDl();
  return !!(m && typeof m.startDownload === 'function' && typeof m.takeDownload === 'function');
}

// ---- 文件名 ----
/*
 * B 站标题里有 / \ : * ? " < > | 和换行，全部会破坏路径或让 shell 工具误判；
 * 另外 falcon 的 <text> 里出现换行会整块不渲染（base.less 顶部记过这条），
 * 所以控制字符必须清掉。保留中文与常见标点，只把「危险字符」换成下划线。
 */
export function sanitizeName(title, bvid) {
  const raw = String(title || '').replace(/[\r\n\t]/g, ' ');
  let out = '';
  /* 预算按「标题 + bvid + 后缀 + 目录」的完整路径算，只限标题是不够的：
     以前这里写死 80 字节，中文标题 80 + 目录 32 + "_BV" + bvid + ".mp4" = 130，
     已经越过 native 的 location 上限，被静默截断后文件就播不了。 */
  const budget = nameBudget(bvid);
  for (let i = 0; i < raw.length && byteLen(out) < budget; i++) {
    const c = raw[i];
    /* 空格必须换成下划线。这是「某些下载的视频无法播放」的主因：
     * native valid_input() 与 player.js isSafeInput() 都以「无空白」为界，
     * 路径里只要有一个空格就整条拒绝（PLAYER_BAD_INPUT: 播放地址不合法）；
     * 而 gst 自己带引号是能吃空格的（真机 filesrc 实测 RC=0）。
     * 与其放宽所有调用方的校验面，不如让文件名一开始就不带空格。 */
    out += /[\\/:*?"<>|\x00-\x1f ]/.test(c) ? '_' : c;
  }
  /* 按字节预算截断时可能把多字节字符切一半，回退到完整字符边界 */
  while (out.length && byteLen(out) > budget) out = out.slice(0, -1);
  out = out.replace(/[_.\s]+$/, '');       // 结尾的点和空格让 ls/排序很难看
  if (!out) out = 'video';
  /* bvid 进文件名：同标题不同稿件不能互相覆盖。
     判据必须与 play_session/resolveVideoUrl 用的同一条 ^BV[0-9A-Za-z]{10}$
     （BV + 10 位 = 12 字符）。上一版写成 [BV]{9,10} 会把所有真实 bvid 判成
     非法 → bv 落空串 → 文件名退化成纯标题，两部同名稿件互相覆盖。 */
  const bv = /^BV[0-9A-Za-z]{10}$/.test(String(bvid || '')) ? String(bvid) : '';
  return { base: out, bvid: bv, fileName: (bv ? out + '_' + bv : out) + '.mp4' };
}

function byteLen(s) {
  let n = 0;
  for (let i = 0; i < s.length; i++) {
    const c = s.charCodeAt(i);
    n += c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
  }
  return n;
}

/* 目标绝对路径。同名已存在时自动加序号，绝不静默覆盖用户已有的视频。 */
export function targetPath(base, bvid, existingNames) {
  const names = existingNames || [];
  const stem = bvid ? base + '_' + bvid : base;
  let cand = stem + '.mp4';
  let i = 2;
  while (names.indexOf(cand) >= 0 && i < 100) {
    cand = stem + '(' + i + ').mp4';
    i++;
  }
  return DL_DIR + '/' + cand;
}

// ---- 列表 ----
// listDir 只回普通文件；按 mtime 倒序（最新下的排最前）
export async function listDownloads() {
  const m = await loadDl();
  if (!m || typeof m.listDir !== 'function') return { ok: false, message: 'NATIVE_MISSING' };
  let r;
  try {
    r = m.listDir(DL_DIR);
  } catch (e) {
    return { ok: false, message: (e && e.message) || String(e) };
  }
  if (!r || !r.ok) {
    // 目录不存在 = 还没下载过，正常空列表，不是错误
    if (r && r.errno === 2) return { ok: true, items: [] };
    return { ok: false, message: (r && r.error) || 'listDir 失败' };
  }
  const items = (r.entries || []).slice().sort((a, b) => (b.mtime || 0) - (a.mtime || 0));
  return { ok: true, items: items, truncated: !!r.truncated };
}

export function formatSize(bytes) {
  const n = Number(bytes) || 0;
  if (n < 1024) return n + 'B';
  if (n < 1024 * 1024) return (n / 1024).toFixed(0) + 'KB';
  return (n / 1048576).toFixed(1) + 'MB';
}

export function formatTime(sec) {
  const s = Math.max(0, Math.floor(Number(sec) || 0));
  const h = Math.floor(s / 3600);
  const m = Math.floor((s % 3600) / 60);
  const ss = s % 60;
  const p2 = (v) => (v < 10 ? '0' + v : String(v));
  return h > 0 ? h + ':' + p2(m) + ':' + p2(ss) : m + ':' + p2(ss);
}

// ---- 删除 ----
export async function removeDownload(path) {
  const m = await loadDl();
  if (!m || typeof m.deleteFile !== 'function') return { ok: false, message: 'NATIVE_MISSING' };
  try {
    const r = m.deleteFile(path);
    if (!r || !r.ok) logWarn('[dl] delete 失败 ' + path + ' errno=' + (r && r.errno));
    return { ok: !!(r && r.ok) };
  } catch (e) {
    return { ok: false, message: (e && e.message) || String(e) };
  }
}

// ---- 下载任务 ----
/*
 * startDownload(opts) → {ok, id} | {ok:false, message}
 * opts: { url, headers, path, timeoutMs }
 */
export async function startDownload(opts) {
  const m = await loadDl();
  if (!m) return { ok: false, message: '设备端缺少下载模块（需重装 PenBili）' };
  const mk = typeof m.makeDirs === 'function' ? m.makeDirs(DL_DIR) : null;
  if (mk && mk.ok === false) {
    logWarn('[dl] makeDirs 失败: ' + (mk.error || '?'));
    return { ok: false, message: '创建目录失败：' + (mk.error || '未知') };
  }
  let id;
  try {
    id = m.startDownload(opts.url, headersToLines(opts.headers || {}), opts.path,
                         opts.timeoutMs || DL_TIMEOUT_MS);
  } catch (e) {
    return { ok: false, message: '启动下载失败：' + ((e && e.message) || e) };
  }
  if (!(id > 0)) return { ok: false, message: 'native 未返回任务号' };
  logWarn('[dl] start id=' + id + ' path=' + opts.path);
  return { ok: true, id: id };
}

/* poll(id) → {state:'running'|'done'|'error', bytes, total, path?, message?} */
export async function pollDownload(id) {
  const m = await loadDl();
  if (!m) return { state: 'error', message: 'NATIVE_MISSING' };
  // takeDownload 一次就回收，所以先看 done 再取，避免轮询把结果吃掉
  let p = null;
  try {
    p = typeof m.dlProgress === 'function' ? m.dlProgress(id) : null;
  } catch (e) {
    return { state: 'error', message: (e && e.message) || String(e) };
  }
  if (!p) return { state: 'error', message: '任务不存在（可能已被清理）' };
  if (!p.done) {
    return { state: 'running', bytes: Number(p.bytes) || 0, total: Number(p.total) || 0 };
  }
  let r;
  try {
    r = m.takeDownload(id);
  } catch (e) {
    return { state: 'error', message: (e && e.message) || String(e) };
  }
  if (!r) return { state: 'error', message: '结果丢失' };
  if (r.ok) {
    return { state: 'done', bytes: Number(r.bytes) || 0, path: r.path, total: Number(r.bytes) || 0 };
  }
  return { state: 'error', message: r.error || ('HTTP ' + (r.status || 0)) };
}

export async function saveTask(task) {
  try {
    await setJson(DL_TASK_KEY, task || null);
  } catch (e) {
    logWarn('[dl] 任务持久化失败 ' + ((e && e.message) || e));
  }
}

export async function loadTask() {
  try {
    const v = await getJson(DL_TASK_KEY, null);
    return v && typeof v === 'object' && v.id > 0 ? v : null;
  } catch (e) {
    return null;
  }
}

/*
 * 恢复在途任务：native 还认这个 id 就继续轮询；
 * 不认（进程重启过）就按文件是否已落盘收尾，绝不显示「下载中」骗用户。
 */
export async function resumeTask() {
  const task = await loadTask();
  if (!task) return null;
  const m = await loadDl();
  if (!m || typeof m.dlProgress !== 'function') {
    await saveTask(null);
    return null;
  }
  let p = null;
  try {
    p = m.dlProgress(task.id);
  } catch (e) {
    p = null;
  }
  if (!p) {
    // id 已失效：任务随上一个进程一起没了
    await saveTask(null);
    return { lost: true, task: task };
  }
  if (p.done) {
    /* 必须 takeDownload 回收：native 的 job 链表上限 PB2_DL_MAX=8，
       不取走就永久占位，第 9 次下载会直接报「队列已满」。 */
    try {
      if (typeof m.takeDownload === 'function') m.takeDownload(task.id);
    } catch (e) {
      /* 取不到也要放行，槽位由 native 侧下次 cancelDownloads 兜底 */
    }
    await saveTask(null);
    return { finished: true, task: task };
  }
  return { running: true, task: task, bytes: Number(p.bytes) || 0, total: Number(p.total) || 0 };
}

export async function cancelDownload(id) {
  const m = await loadDl();
  if (!m || typeof m.cancelDownload !== 'function') return { ok: false };
  try {
    m.cancelDownload(id);
    return { ok: true };
  } catch (e) {
    return { ok: false, message: (e && e.message) || String(e) };
  }
}

/*
 * 本地文件 → player.open 的入参。
 * native 的 pb2_src_open 对「不以 http(s):// 开头」的 input 走本地分支：
 * 不起 ffmpeg，location 原样给 filesrc，pick_demuxer 按 .mp4 后缀选 qtdemux。
 * 所以本地播放不需要任何额外 native 改动。
 */
export function localPlayback(rs) {
  return {
    ok: true,
    url: rs.path,
    audioUrl: '',
    qn: 0,
    cid: 0,
    aid: 0,
    durationMs: 0,       // 交给 native 的 query_duration 报真实时长
    title: rs.title || '',
    width: rs.width || 640,
    height: rs.height || 360,
    local: true
  };
}
