# PenBili

**有道词典笔 X5 / S6 / S6 Pro / S7 Pro 上的哔哩哔哩播放器**（Falcon / QuickJS mini-app，Vue 2 SFC）。本发布以仓库 `v2.7.0` 源码为基线，当前版本号为 `3.6.5`（上游 `2.9.4` + S7 Pro 适配 + S6 / S6 Pro 适配，见 [S7 Pro 适配](#s7-pro-适配要点) 与 [S6 / S6 Pro 适配](#s6--s6-pro-适配)）。

> **`3.6.5` 变更（本派生版，适配作者 Lansz兰山竹）**：**适配有道 S7 Pro（YDPX7-1 / Y08，Cvitek CV1826B，物理面板 240×1020）与 S6 / S6 Pro（CoCo / Plum，CV1826，armhf）**。
> ① **fb 几何改为运行时探测**：`native/csrc/player.c` 的 `fb_open()` 原先完全依赖 `/sys/class/graphics/fb0/{stride,bits_per_pixel,virtual_size,modes}`，在 S7 Pro 上只要 sysfs 缺失就直接 `PLAYER_FB_FAILED` 起不了播；现改为 **`FBIOGET_VSCREENINFO` + `FBIOGET_FSCREENINFO` 优先、sysfs 兜底**，两路都失败才报错。
> ② **修掉视频错位**：`src/services/screen.js` 的物理矩形映射拆成两步 —— 先按 `panel`/`logical box` 的实际比例把逻辑矩形映射成物理**区域**（X5 上系数恰为 1，结果与旧版逐字节一致），再由新函数 `fitPhysicalRectToVideo()` 让画面在区域内按**视频真实宽高比**等比信箱适配。S7 Pro 的 Falcon 会把 `setViewPort(800)` 的 800×254 设计稿**非等比**拉伸到 1020×240（横向 ×1.275、纵向 ×0.945），若把这两个系数直接乘到视频矩形上，16:9 画面会被横向压扁 35% —— 这正是错位/变形的根因。`fb_blit()` 同时增加裁剪，越界帧不再溢进下一块缓冲（撕裂/错位的直接来源）。
> ③ **物理几何由 native 探测后回传 JS**：新增 `src/services/panel.js`（`getPanel`/`probePanel`/`setPanel`），`play_session.js` 与 `bili/probe.js` 在算矩形前先取真实 fb 几何。**不做跨调用缓存**——缓存会把一次探测失败钉死到进程生命周期，那正是退化成 254×800 造成错位的来源。
> ④ **原生库放进 `libs/arm-y08/`**：框架 `JQuick::processArchLibs` 会把 `<app>/libs/arm-<platform>` 重命名成 `<app>/libs`，平台名由 `libfalcon.so` 决定（S7 Pro = `y08`）。放扁平的 `libs/` 根下会导致插件不被 dlopen，播放器直接缺失。参照官方桌面 AMR 的 `libs/arm-y08/libjsapi_dictpen_home.so`。
> ⑤ **音频不写死声卡**：S7 Pro 的扬声器是 **card 1**（AW883XX SmartPA），X5 是 card 0；两台都交给 `pcm.!default`（`/etc/asound.conf` 已配 `speaker → spk_softvol → plughw:1,0`），不传 `hw:0,0`。
> ⑥ 逻辑面 `800×254` / `direction 270` / `setViewPort(800)` **一律不动**：官方 S7 Pro 桌面与视频播放器 AMR 的 `root-page` 默认样式就是 `800px × 254px`，**设计空间**与 X5 相同，所以 UI 排版层不需要为 S7 Pro 改任何数值。注意设计空间 ≠ 实际逻辑面：S7 Pro 上 Falcon 呈现给 JS 的 `$currentScreenWidth` 是 **1020**（`$currentScreenHeight` 240），它把 800×254 设计稿非等比拉伸铺满 1020×240 —— 真机截图 `work/s7/dev/shot1.png`（1020×240）实测左右黑边仅 2px、卡片像素宽度与官方素材 `309x240`/`229x240` 一比一，可证不是等比留边。因此**位置**沿用 800 设计稿、**视频画面**必须按真实宽高比在映射出的物理区域内等比适配（见 ②）。
> ⑧ **全 S 系列 UI 视口自适应**（2026-12 追加，适配作者 Lansz兰山竹）：`$currentScreenWidth/Height` 在 falcon 上读不到（实测回退 default），改用 `player.info()` 的 fb 几何作尺寸源，按 `designH = 短边×800/长边` 算出设计高度（X5 254 / S6 325 / S7 Pro 188），各页面 `:style` 用 `$vp.cols.*` 铺满；CSS 写死 `254px` 全部改 `100%` 兜底。模拟器日志 `vp=640x260→325 (fb)`，截图确认 640×260 底部无留白。
> ⑦ **修掉真机 S6 上的三处问题**（2026-12 追加，适配作者 Lansz兰山竹）：
>  - **画面旋转 90° + 横向拉伸 + 位置偏下**（问题 1、2 同源）：`play_session.js` / `bili/probe.js` 原先把 `transpose: 2` 写死，但 `screen.js` 的物理几何是按 fb 方向**动态判定**的（竖屏 fb 旋转、横屏 fb 直出）。在 fb 为横屏的机型上，JS 按不旋转算出横屏矩形，`ffmpeg` 却仍 `transpose=2` 输出竖屏帧，`fb_blit()` 把竖帧按横矩形贴 → 旋转 + 拉伸 + 偏下。修复：`transpose` 改为随面板方向动态取值（`panel.height > panel.width ? 2 : 0`），native 侧 `ffmpeg` 滤镜同步联动——旋转时 `scale(out_h,out_w),transpose=2`，直出时 `scale(out_w,out_h)` 且不加 transpose 滤镜。X5 / S7 Pro（竖屏 fb）行为不变。
>  - **返回列表时末帧声音"抽搐"**（问题 3）：`stop_children()` 原先在最后才关闭 `aplay` 管道写端，退出过程中音频 writer 持续把残余数据塞进 ALSA 缓冲。修复：`stop_flag` 置位后**立即** `close_fd(&aplay_fd)`，writer 收到 `EBADF/EPIPE` 自行停止，再 kill 子进程。

> ⑨ **新增可拖动进度条与视频下载功能**（2026-12 追加，适配作者 Lansz兰山竹）：
>  - **进度条**：播放态左栏 ±20s 下方新增可拖动进度条，几何常量（`SEEK_TRACK_W=142`/`SEEK_KNOB_W=12`）由 `screen.js` 单点定义、DOM 与命中共用；拖动期间**只更新本地 `seekDragMs`，0 次 `player.seek()`**，`touchend` 取最后一次触点后经绝对定位 `seekTo()` 一次下发（native seek 要重建管线，连发会黑闪/卡死）。填充宽随拖拽跟手，松手后回到轮询位置。
>  - **视频下载**：`native/csrc/httpjson.c` 移植 P5 RK 版的下载落盘 API（`startDownload`/`dlProgress`/`takeDownload`/`cancelDownload`/`fileSize`/`deleteFile`/`listDir`），后台线程 curl 边收边写；配套 `src/services/download.js`。取流走 **durl 单文件（`fnval=1`, `qn=16`, 640x360 自带音轨）**，保存到 `/userdisk/Favorite/Penbili_Lansz/<标题>_<BV号>.mp4`；本地 mp4 直接喂播放器（native `pb2_src_open` 对非 http 输入走 filesrc + qtdemux，无需额外 native 改动）。**「下载」是顶级标签**（左栏第 4 项，一眼可见，不是藏在「我的」里的三级入口），点开即可播放/删除/刷新已下载稿件；播放信息列另有「下载」按钮保存当前稿件；任务描述持久化到 storage 供跨页恢复。5 个左栏标签改为 flex 平分高度，X5/S6/S7 Pro 各屏高均不溢出。
>  - **libcurl 常量修正**：`CURLOPT_MAXREDIRS=68`（非 10068，落在 OBJECTPOINT 空档会 curl rc=48 静默失败）、`CURLOPT_HEADERFUNCTION=20079`（非 20074，否则响应头写进 mp4 正文导致文件不可播）。
>  - 版本号统一 `3.6.5`；单测新增进度条几何与下载 API 断言，全套 116 条全过。
> ⑩ **修掉本地下载视频起播失败「Option reconnect not found」**（2026-12 追加，适配作者 Lansz兰山竹）：
>  - 根因：`native/csrc/player.c` 的 4 条 `spawn_ffmpeg` 路径无条件给 ffmpeg 下发 `-reconnect` / `-reconnect_streamed` /
>    `-reconnect_delay_max` 及 `-user_agent` / `-headers` —— 这些都是 **HTTP 协议私有选项**，下载到本地的 mp4 走
>    file protocol，ffmpeg 直接报 `Option reconnect not found` 退出 → 起播失败。网络播放不受影响，所以之前没暴露。
>  - 修复：新增 `input_uses_network()`（判 `http://` / `https://` 前缀），4 条路径的 reconnect 与 UA/headers
>    全部按输入协议门控，仅网络输入下发；本地文件直出。命令行 A/B 铁证：同一本地 mp4 带 `-reconnect` → RC=1
>    「Option reconnect not found」，不带 → RC=0 正常出帧。
> ⑪ **修掉 S7 Pro 登录二维码只显示一半**（2026-12 追加，适配作者 Lansz兰山竹）：
>  - 根因：二维码网格写死 `QR_CELL=4`、`.qr-box` 固定 228×228px（57 模块×4px），只有 X5 的设计高度 254px 装得下；
>    S7 Pro 逻辑面 1020×240 → designHeight≈188px，228>188 底部被裁 → "只显示一半"；S6 设计高 325px 装得下所以正常。
>  - 修复：`viewport.js` 新增纯函数 `qrLayout(designHeight, qrSize, quiet)`，按设计高度反推每模块像素 cell
>    （X5=4→228px、S6=5→285px、S7 Pro=3→171px）；二维码盒宽高/垂直居中边距与每行段宽、行高全部由
>    `qrCell/qrBoxPx/qrBoxMargin` inline style 动态给出，去掉 base.less 里写死的 228px/4px。
>  - 验证：单测新增 `qrAutofitTests`（6 断言，含 X5 逐像素回归 cell=4/228px/margin13）；全套 116→122 断言通过。
> ⑫ **修掉本地视频不显示进度条/时间、+20s 无效**（2026-12-07 追加，适配作者 Lansz兰山竹）：

>  - 根因三症状同源：`src/services/download.js` 的 `localPlayback()` 返回 `durationMs: 0`，而 S 版 native 没有 P5 的
>    GStreamer `query_duration`，`player.c` 的 `s->duration_ms` 恒 0 → `status.durationMs=0` → 时间文本只剩当前时间、
>    进度条填充恒 0、`onSeek()` 判定「时长未知」直接 return。
>  - 修复：`native/csrc/player.c` 新增无外部依赖的 MP4 `moov→mvhd` box 解析（`probe_local_duration_ms()`，兼容
>    version 0/1 timescale+duration），本地文件起播时若 `durationMs<=0` 则探测并写回 `s->duration_ms`；
>    `src/services/play_session.js` 的 `readStatus()` 透传 `durationMs`，`openResolved()` 立即用 native open 回传的时长
>    初始化 session；`src/pages/index/index.vue` 轮询 tick 用 `Object.assign` 整体替换 session 回写 durationMs
>    （falcon 响应式原地赋值不触发重渲染）。
>  - 验证：模拟器端到端自检（真实 847.424s 下载视频）`openLocalVideo ok=true dur=847424`、
>    `status dur=847424 pos=0`；mvhd v0/v1/30fps 三个合成样本 host 单测全过；网络播放回归 `PASS qn=16`，
>    全套单测 116 passed / 0 failed。

> ⑬ **3.6.5（Lansz兰山竹）**：修掉两处卡顿——① 返回列表：`stop_children()` 的进程回收由 1500ms×3 优雅轮询改为 200ms 强杀（`kill_child_fast()`），实测网络停止 1500ms+ → 35ms；② 本地视频：本地文件改走墙钟节拍（`paced=1`）并关闭音频环 800ms 预蓄与 250ms 低水位滞回（降到 200ms、无滞回），避免本地稳定供给被音频锚 hold 卡住，`session_reset()` 不再清除 `local_input` 以保 seek 后仍走本地路径。E2E 实测本地 847424ms 视频 `dur=847424`、`frames=22→18` 持续出帧、seek 到 60000ms 生效、停止 345ms。
> ⑭ **3.6.5（Lansz兰山竹）**：修掉播放卡顿——① **在线视频**：`session_start()` 的 `paced` 统一改为墙钟节拍（原音频锚驱动使画面按音频字节台阶跳帧，模拟器指标 `videoSkips` 每秒 +8、5 秒 30 帧快进），`audio_writer_thread` 起播预蓄统一 200ms；修复后同一 diag 自检 `skip=0`、`PASS frames=102`。② **本地视频音频几秒一卡**：本地 durl 单文件原由一个 ffmpeg 进程同时输出视频 fd3 + 音频 fd4，视频管道 1MB 满后 ffmpeg 阻塞、音频随之断供，环形缓冲周期性见底 → aplay 每隔几秒顿一次；现于 `js_open()` 把本地输入同时写入 `audio_input`，复用 DASH 的独立音频进程（`spawn_ffaudio`），音视频解耦。本地 847s 视频 1.5/3/5s 三次采样 `skip=0 u=0 w=0 rd=0`、帧数 30→66→114 持续增长、播放位 1.25→2.75→4.75s 线性推进。网络播放回归 `PASS qn=16`；单测 116 passed。

在逻辑分辨率 800×254 的设备屏幕上提供推荐流、DASH 播放、视频/图文/直播三栏搜索、图文阅读、评论浏览/发表、TV 协议扫码登录与播放历史。
弹幕已于 v2.7.0 移除，以避免弱设备上的逐帧文字渲染拖慢视频解码。

> **`2.9.0` 变更**：**直播间播放上线** —— 搜索三栏的「直播」由占位转为可用：直播间经**服务端转码**取 360/480/540p 流（服务端以 **HLS 分片**回传，笔端当点播地址播放）；「我的 → 直播设置」配置转码服务器地址与起播缓冲，并带**重定向解析缓存**（外网端口每次打洞都会变，启动时 2s 探测、失效自动重解析）。
> **`2.9.1` 变更**：**修掉搜索偶发「B站 code=?：WBI 密钥获取失败」** —— 根因是笔端 HTTP 栈偶发 DNS 解析超时（真机 `YHttpManager` 日志 `Resolving timed out after 6000 milliseconds`，连系统自有域名一起偶发），`nav` 取签名密钥被殃及。改为**短退避重试 3 趟（jsapi → native libcurl → jsapi）+ 双栈兜底**，单趟超时收敛到 7s；同时把真实失败原因（stage/code）透传到界面，不再只显示 `code=?`。新增 `wbiStress` 诊断种子与 5 条单测（107 条全绿）。
> **`2.9.2` 变更**：**修掉直播卡顿/帧率低（~4fps）且无声** —— 根因是 native 播放器的「音频锚节流」在**单进程音视频**路径（直播）上形成自锁：视频 pipe 上限仅 1MB、音频 writer 要等环形缓冲蓄满 800ms 才开写、而 ffmpeg 同进程产出音视频 → 视频 writer 等音频锚（恒 0，实测 `drift ≡ -frames×33ms`）每帧撞满 200ms 限幅 → ffmpeg 被满 pipe 堵死 → 环永远蓄不满 → **帧率恒 4.2fps 且 aplay 全程无数据（无声）**。改为**直播走墙钟节拍**（`duration_ms<=0`）+ **直播关闭水位滞回**（可闻滞后收敛到管道+ALSA ≈0.56s）+ 墙钟基线对齐首帧、并按音频管道延迟补偿画面。同时把直播默认画质从 480p 改为 **254（= 视口 452×254，1:1 无缩放）**：480p 在本机软解+缩放+转置+rgb32 链上只有 0.83x（必卡），254 有 2.3~2.8x。实测：**4.2fps → 30.0fps**、音频 19.7KB/s → **176KB/s（实时）**、欠载 0、音画偏移稳定 -0.5s（不再漂移）。
> **`2.9.3` 变更**：**给笔端真正加上缓冲，消掉「卡一下→画面突然加快」的循环**。① 笔端的缓冲深度由**两条管道**决定（视频 pipe = 画面延迟、aplay pipe = 声音延迟），而视频 pipe 的 8MB 扩容**一直没生效**（`/proc/sys/fs/pipe-max-size` 默认 1MB 把申请顶回去，程序无 CAP_SYS_RESOURCE）→ 现在启动时先放宽该 sysctl，视频 pipe 实测拿到 **32MB（≈1.5–2s 存量）**，直播同时把 aplay 管道加深到 256KB（≈1.68s）使两侧量级相当；② 墙钟落后时的追赶**限制在 1.25 倍速**（原来是不限速快放，所以观感是「整段突然加快」）；③ 新增**自适应音画对齐伺服**：用实测 avDrift 反向微调画面目标，把这台设备/这套缓冲下的残差压到 **±30ms**（起播约 10s 内收敛）。另：把设置项「起播缓冲」正名为 **「服务端分片窗口」**——它只决定服务端保留多少分片（笔端落后时的抗抖动余量），**并不影响起播时间**（此前命名误导）。
> **`2.9.4` 变更**：**修掉「连续播放 30 分钟后音频落后视频约 1.5 秒」+ 打通外网直播链路**。
> ① **音视频分离双进程**：单进程 ffmpeg 串行写视频/音频两个输出，视频 pipe（32MB 缓冲）被填满时 ffmpeg **整体阻塞** → 音频同停 → 环/管道被抽干 → ALSA underrun（真机实测 8 次、最长 2.36s）→ **音频内容永久落后**（累计 3.17s）。改为视频进程 + 音频进程各自独立拉同一条转码地址，视频背压不再牵连音频产出。
> ② **外网链路修复**（STUN 打洞 + Cloudflare 301 场景）：CF 的 301 规则**会丢弃 query string**（`best/live?room=...` → `xyz:端口/live`，服务端 400）；`jsapi.http` 不跟随 301，重定向解析改走 **native libcurl**（`FOLLOWLOCATION=1`）拿终点 host 回写 `resolvedAddr`，播放直连打洞地址绕过 301；降级（解析失败）不再回写缓存；探测超时 2s/5s → 8s/15s（打洞端口 TCP connect 实测可达 5s+）；直播首帧上限 15s→60s、并禁用断流重启（`-ss` seek 对 HLS 直播滑动窗口无效，会卡死循环）。
> **30 分钟外网长测**（某在播房间，手机热点 + STUN 打洞）：帧率 **29.95fps**、位置增速 **1.00x 实时**、**underrun 0 次**（修复前 8 次累计 3.17s）、丢帧/重启 0；音画偏移 `d` 全程稳定，仅 19.7 分钟处一次外网抖动导致音频进程短暂断供 ~2s（偏移最深 -2232ms），**伺服 30s 内自愈到 -40ms，无永久落后**（修复前会永久落后 1.5s）。

![version](https://img.shields.io/badge/version-3.6.5-blue)
![license](https://img.shields.io/badge/license-GPL--3.0-green)

> ⑮ **3.6.5 音画同步修复（2026-12-11 追加，适配作者 Lansz兰山竹）**：3.6.4 把播放统一为墙钟节拍后，自适应对齐伺服仍只服务直播（`duration_ms<=0`），点播与本地会话的 `paceAlignMs` 恒为 0，画面比可闻声音早一个 aplay 管道 + ALSA 缓冲（实测在线约 667ms、本地约 126ms）。本版在起播 writer 填满后按实测 drift 做一次性大幅对齐（clamp 0..4000ms），并把 ±100ms/秒慢伺服与趋势落盘扩展到全部会话；同时把 native / JS 帧率基准统一为 30fps（原 24fps）。S6 Pro 模拟器实测：在线 `pal=1009ms` 后 drift 收敛 -25~0ms、本地 `pal=167ms` 后 `drift=24ms`，两者 `sk=0` 无跳帧、`PASS qn=16`。

## 截图

**主页（推荐流）**

![主页](docs/screenshots/home.png)

**播放中**

![播放中](docs/screenshots/playing.png)

**评论区**

![评论区](docs/screenshots/comments.png)

以上为 `2.7.1` 在真机 有道 X5 上的实测截图  

## 功能

- **播放**：DASH 分离视频与 AAC 音轨，当前请求 360p（id16）并优先选择 AVC；必要时回退单文件流；按视频实际宽高信箱适配，支持 ±20 秒定位与播放历史。
- **音画同步**：轻微漂移时平滑追赶；音频领先超过 1 秒时只重启视频流并重新对齐，音频不中断；首帧等待有 15 秒上限，失败后自动恢复。
- **网络抖动缓冲**：FFmpeg 输入线程预取压缩数据包（视频队列 300、音频队列 700）；它不是解码后的视频帧缓存，也不保证所有网络条件下固定 15 秒可用缓冲。
- **音频**：独立解码进程与音频环形缓冲，支持设备默认输出和 A2DP 音频路由。
- **评论**：分页浏览、子回复、系统输入法发表评论；评论面板打开时维持音频播放并避免视频闪烁；评论类型参数化（视频=1、专栏图文=12）。
- **搜索**：关键词搜索，结果分「视频 / 图文 / 直播」三栏，各自独立缓存与分页。
- **直播播放**：搜索直播间 → 经服务端转码取流（`/live?room=N`，笔端登录 cookie 由服务端代为拉 720p 源，避免未登录风控）；服务端以 **HLS（1s 分片、滑动窗口）**回传，笔端 ffmpeg 的 hls demuxer 当普通点播地址消费，`durationMs=0` → 不判播完、不提供定位。**输出高度默认 254**（= 视口 452×254，与屏 1:1 → 笔端缩放被跳过，2.3~2.8x 余量）；480p 会被笔端缩回 452×254 却只剩 0.83x（必卡），故不再作推荐档。
- **图文阅读**：专栏详情以文本/图片混排块渲染（opus 结构化段落优先，content HTML 兜底）；正文按块级标签分段（每段独立成块），段内 `<br>` 视为软换行；`/x/article/view` 需 WBI 签名，走 native libcurl 传输并携带完整浏览器头（瘦请求头会被风控判 -352）；图片按原始比例等比渲染。
- **登录**：TV 协议扫码登录、登录态持久化、过期检查与刷新。

## 设备与兼容性

| 项目 | 值 |
| --- | --- |
| 机型 | 有道词典笔 **X5**（`254×800` 物理面板）／**S7 Pro**（YDPX7-1 / `Y08_CV1813_V0`，Cvitek CV1826B，`240×1020` 物理面板） |
| 运行时 | Falcon mini-app / QuickJS 20200705 |
| 逻辑屏幕 | 设计空间 800×254（两台相同）；实际逻辑面 X5 = 800×254、S7 Pro = **1020×240**（Falcon 把 800×254 设计稿非等比拉伸铺满） |
| 视频区域 | 设计空间 452×254；物理矩形由 native 探测的面板几何 + 视频真实宽高比等比信箱算出 |
| 物理 fb | **运行时 ioctl 探测**（`FBIOGET_VSCREENINFO`/`FBIOGET_FSCREENINFO`），sysfs 兜底；不写死 |
| 原生库目录 | `libs/arm-y08/`（框架 `processArchLibs` 会把它改名成 `libs`） |
| 音频 | 走 `pcm.!default`，不指定 `hw:N,M`（X5 是 card 0，S7 Pro 是 card 1 / AW883XX） |

### S7 Pro 适配要点

S7 Pro 与 X5 在**显示通路**上完全同构：都是直接写 `/dev/fb0`（无合成器、无 Wayland、无 `/dev/dri`）、都用 `/usr/bin/ffmpeg` 软解（`--disable-outdevs --disable-indevs`，不能直出 fbdev/alsa，只能 `-f rawvideo pipe:N`）、都用 `/usr/bin/aplay` 出声。差异在**物理面板尺寸**、**Falcon 的组合面**与**声卡编号**：

| | X5 | S7 Pro |
| --- | --- | --- |
| 物理面板 | 254×800（竖） | **240×1020**（竖，panel 驱动 `AXS15231B-240x1020`） |
| 设计空间 | 800×254 | 800×254（`root-page` 默认档，与 X5 相同） |
| 实际逻辑面（`$currentScreenWidth`） | 800×254 | **1020×240**（= 240×1020 面板旋转 270°，与物理面 1:1） |
| 映射关系 | 设计空间到物理面**恒等转置**（系数 1） | 设计空间被**非等比拉伸**：横向 ×1.275、纵向 ×0.945 |
| SoC | Cvitek CV1826（armhf） | Cvitek **CV1826B**（armv7hf，Cortex-A53，glibc 2.33） |
| 扬声器 | card 0 | **card 1**（AW883XX SmartPA） |
| 触摸设备 | `/dev/input/by-path/axs_ts` | `/dev/input/by-path/axs_ts` |
| 背光 | `/sys/devices/platform/backlight/backlight/backlight/brightness` | 同左（0 关 / 200 开） |

`2.9.4` 及之前把 `PHYSICAL` 硬编码成 `{254,800}`，在 S7 Pro 上算出的矩形会落到面板外 —— 这是「视频错位」的第一层。第二层更隐蔽：S7 Pro 的 Falcon 把 800×254 设计稿**非等比**拉伸到 1020×240，若把这两个轴系数直接乘到视频矩形上，16:9 源会得到 `{x:0, y:222, width:240, height:576}`，宽高比 0.4167 而正确值应为 0.5625 —— **画面被横向压扁 35%**。现在 `screen.js` 先映射物理区域、再由 `fitPhysicalRectToVideo()` 按视频真实宽高比等比信箱适配，S7 Pro 上 16:9 源得到 **`{x:0, y:297, width:240, height:427}`**（240/427 = 0.5622），X5 上仍是 `{x:0, y:174, width:254, height:452}` 与旧版逐字节一致。

判定依据是真机截图 `work/s7/dev/shot1.png`（1020×240，`miniapp_cli capture` 输出）：左右黑边仅 2px（等比留边应为各 132px），四张卡片实测宽度 309 / 229 / 229 px，与官方桌面 amr 内素材 `309x240`、`229x240` **像素一比一**，且铺满 240 高 —— 证明逻辑面就是 1020×240 且 1:1 映射。该截图不随包分发。

### S6 / S6 Pro 适配

两台同为 **Cvitek/Sophgo CV1826、32 位 armhf 用户态**，与 X5 / S7 Pro 共用同一份 `libjsapi_player.so` / `libjsapi_httpjson.so`，无需重编针对不同 ABI 的二进制。差异在**平台名、屏幕方向与 rootfs 权限**：

| | S6 Pro | S6 |
| --- | --- | --- |
| 板级标识 | `Plum_V0`（`get_pcba_version`）/ `CoCo-1826`（`etc/version`） | `CoCo-1826` |
| Falcon 平台名（arch 目录） | **`plum`** → `libs/arm-plum/` | **`coco`** → `libs/arm-coco/` |
| 物理面板 | 260×640，`direction 270`（逻辑横屏 640×260） | 同左 |
| rootfs | 只读（`/usr` 不可写） | 可读写 |
| 触屏 | `/dev/input/by-path/axs_ts` | 同左 |

- **`PLAYER_NATIVE_MISSING` 根因**：框架 `JQuick::processArchLibs` 只认 `libs/arm-<平台名>`；平台名由 `libfalcon.so` 决定（S6 Pro 镜像内 `libs/arm-plum` 出现 150 次，`arm-y08`/`arm-coco` 为 0）。上一版仅有 `libs/arm-y08/`，S6 上插件不加载，`import('player')` 找不到 C 模块、回退找 `framework/js_modules/player.js` 也失败，于是起播报此错。
- **修复**：`native/build.ps1` 编完同时写扁平 `libs/` 与三份 arch 目录，打包器把整个 `libs/` 目录原样打进 AMR；安装后由 `processArchLibs` 按机型选正确的那份。
- **覆盖安装不会重新提取 `libs/*.so`**：升级前必须先 `miniapp_cli uninstall 8002026120500001`，再 `miniapp_cli install <amr>`，否则仍用旧槽位的 so。
- **几何与旋转**：`fb_open()` 的 ioctl 探测在 S6 Pro 模拟器上读到 `fb=640x260 src=ioctl`（VM 把 `direction` overlay 成 0；真机 260×640 / 270）。`screen.js` 按 `panel.height > panel.width` 自动判定转置与否。传给播放器的 `transpose` 也按同一判据动态取值，native 的 `ffmpeg` 滤镜与之一致——横屏 fb 直出（`scale(out_w,out_h)`、无 transpose 滤镜），竖屏 fb 旋转（`scale(out_h,out_w),transpose=2`）。历史上 `transpose: 2` 写死会让横屏 fb 上的画面旋转 90° 并被横向拉伸、位置偏下，现已修复；模拟器复验 `step play ok | out=362x204 24fps`（16:9 横屏直出）。
- **验证命令**（`dictpen-vm` 模拟器，guest SSH 通道）：

```sh
cd dictpen-vm
.venv/Scripts/python.exe scripts/dpctl.py sh -c 'miniapp_cli uninstall 8002026120500001; miniapp_cli install /tmp/PenBili.amr; miniapp_cli start 8002026120500001 diag'
.venv/Scripts/python.exe scripts/dpctl.py sh -c 'cat /userdata/applog/DictPen_*.log | grep -E "step native|step play|PASS qn"'
```

设备画像、诊断日志、运行截图及本地环境信息不随此版本分发。更换设备或固件时应重新验证屏幕几何与解码能力。

## 转码服务器（直播服务端）

直播必须有一台**自建转码服务器**：词典笔既解不动 720p、也播不了 https 源，所以由服务端拉流转码后回传。
服务端源码与完整文档在 **[`server/`](server/)**（`live_proxy.py` 单文件 + systemd 单元 + 依赖说明，
发布包 `PenBili-server.zip` 与客户端 AMR 一同附在 Release 页）。

### 服务端如何使用

```bash
# 1) 依赖：Python 3.7+（纯标准库，无需 pip install）+ 系统 ffmpeg（带 libx264）
sudo apt install ffmpeg

# 2) 启动（默认端口 2050）
python3 server/live_proxy.py --port 2050
# 常驻运行：把 server/penbili-live.service 放进 /etc/systemd/system/ 后
#   sudo systemctl enable --now penbili-live

# 3) 验证
curl -s http://127.0.0.1:2050/health          # → {"ok":true,"version":"5.1",...}
curl -si 'http://127.0.0.1:2050/live?room=<房间号>' | grep -i location   # 302 → m3u8 地址
```

笔端侧：「我的 → **直播设置**」填 `http://<服务器IP>:2050`（**只认 http**），点**测连**确认连通；
未填写时点直播会提示「未填写转码服务器地址，无法播放」。人在外面时需自建一条 http 隧道——
Cloudflare 这类强制 https 的 CDN 会 301 并**丢掉 query**，笔端吃不了。

**接口**：`GET /health`（探测/负载/重定向解析）、`GET /live?room=&ck=&res=&bv=&trans=&buf=&seg=` →
302 到 `/hls/<sid>/index.m3u8`、`GET /hls/<sid>/…`（播放列表与分片）。
常用参数：`ck` 笔端 cookie（解锁 720p 源并隔离多用户）、`res` 输出高度（默认 254）、
`bv` 码率（默认 700k）、`trans=0` 直通不转码、`buf` 服务端分片窗口（默认 6s，**只影响抗抖动余量、不影响起播**）。
并发默认 6 路、空闲 25s 回收会话、同参数重入复用会话（重连秒开）。

### 服务端实现思路

- **为什么用 HLS 而不是长连接**：早期版本推一条 chunked FLV，两端强耦合（服务端要蓄水/剥头，
  笔端要墙钟节流/丢音频）。v5 改为「1 秒分片 + 滑动窗口」的 HLS 后，**笔端用 ffmpeg 自带的
  hls demuxer 当普通点播地址播**，点播代码零改动，断线重连也只是重读列表，天然容忍重启。
- **会话模型**：`sid = sha1(room|ck|res|bv|trans|seg)[:12]` → 同参数复用同一会话（秒开）；
  按 cookie 哈希隔离多用户、同 cookie 换房间旧会话让位；janitor 每 5s 回收 25s 无请求的会话；
  ffmpeg 因源站断流/直链过期退出时自动重取新线路重开。
- **转码参数全是真机结论**：`probesize` 必须 256KB（否则 1/3 概率探不到音频 → 整段无声）；
  视频码率用 `-maxrate`+`-bufsize` VBV 锁上限（只给 `-b:v` 会超发 2 倍）；
  音频**绝不加裸 `-maxrate`**（无 `-bufsize` 时 ffmpeg 静默丢整条音轨）；`preset veryfast` 非
  `ultrafast`（防马赛克）；GOP=30 与 1s 分片对齐，每片恰好 1 个关键帧。
- **输出高度默认 254**：笔端视频视口就是 452×254，**输出==视口时 sws_scale 走恒等快路径被跳过**，
  真机吞吐 480p 只有 0.83x（必卡）、360p 1.03x（零余量）、**452×254 有 2.3~2.8x**。
- **安全**：cookie 只保留可打印 ASCII、分片名白名单防路径穿越、上游只放行 B 站 CDN 域名防 SSRF；
  服务端本身**无鉴权，请勿把端口直接暴露公网**，部署在内网或加密隧道后。

## 性能诊断记录

一次约 4.5 分钟的播放采样（253 个样本）中，播放稳定期未观察到超过 1 秒的停帧；超过 1 秒的停顿出现在流启动或首帧恢复阶段。该轮中视频解码约占单核 55–81%，应用进程约 5%，全机约 25%。这说明该样本中的停顿更像首帧/流启动等待，而非持续的解码饱和；不同视频和网络下结果可能不同。

`2.7.1` 真机自检（有道 X5，DASH 360p / AVC）实测：首帧约 1.1 秒；稳定播放期音画漂移 2–36 ms、重同步 0 次、缓冲约 0.56 秒；±20 秒定位后约 1.5 秒恢复出帧。音频首帧会等待视频首帧后同步开播，避免起播瞬间的唇音错位。该数据仍适用于 `2.9.4`（点播 DASH 本就是双进程，本轮只改直播链路，点播未动）。

`2.9.4` 外网直播 30 分钟长测（手机热点 + STUN 打洞 + CF 301，某在播房间，服务端 res=254）：
帧率 29.95fps、位置 1.00x 实时、underrun 0 次、丢帧/重启 0、音画偏移 `d` 全程稳定在 ±100ms（除 19.7 分钟一次外网抖动致音频进程短暂断供 ~2s、偏移 -2232ms，伺服 30s 内自愈）。
对照：修复前（单进程）30 分钟后音频永久落后 1.5s、underrun 8 次累计 3.17s。

`2.9.0` 直播实测（笔端直连服务端内网 2050，在播房间）：笔端 ffmpeg 拉 HLS 12 秒解出 360 帧（恰好 30fps、零丢帧），起播阶段大于 2 倍速、稳态 1.23 倍速；服务端侧 ffmpeg 播同一条 m3u8 12 秒零告警。

`2.9.2` 直播实测（同上房间，服务端 res=254）：修复前 **4.2fps**（`frames` 每 5s 仅 +21、播放位置每 5s 只走 700ms ≈ 0.14x、音频仅 19.7KB/s、aplay 零消耗）；修复后 **30.0fps**（每 5s +150 帧、位置 1000ms/s）、音频 **176KB/s 实时**、欠载/丢包 0、`avDrift` 稳定 −0.5s。服务端分片 452×254@30fps + aac 44100。

## 构建与测试

前置：Node.js 18+、有道小程序打包器 **aiot-vue-cli**（1.0.32 验证）；重建 native 库另需 Zig（`arm-linux-gnueabihf.2.23` target）。

```bash
npm ci
npm test                    # 116 条逻辑、协议与几何回归测试（含图文正文解析、直播地址/画质档与重定向缓存）
node test/qr_login_test.js  # 21 条登录协议测试

# 打包 AMR（QuickJS 生产包）
npm run build

# 可选：从 native 源码重建库
# PowerShell: $env:ZIG_EXE = 'C:\path\to\zig.exe'; npm run native
```

## 安装与真机自检

具体命令以设备上的 `miniapp_cli --help` 为准：

```bash
adb push PenBili.amr /tmp/PenBili.amr
adb shell miniapp_cli install /tmp/PenBili.amr
adb shell miniapp_cli start 8002026120500001 index   # 页面名**不带** `--`；写成 `--index` 会报 could not load module filename '--index.js'
```

本地部署、自检与截图采集：`npm run deploy`（依赖 ADB 可访问设备）。

## 致谢

- [SocialSisterYi/bilibili-API-collect](https://github.com/SocialSisterYi/bilibili-API-collect)：B 站接口文档。
- 腾讯 **WorkBuddy**：开发环境与 Agent 工具链。
- **GLM-5.3-Flash**（智谱）、DeepSeek 与小米 MiMo：代码协作与排障。
- **Lansz兰山竹**：S7 Pro（Y08 / CV1826B / 240×1020 面板）与 S6 / S6 Pro（Plum / CoCo）适配、fb 几何运行时探测、视频等比信箱、多平台 `libs/arm-*` 原生库布局。

## 衍生作品说明（GPL-3.0 §5）

本仓库是 [PenBili-CVI](https://github.com/56dz/PenBili-CVI) 的**衍生版本**，上游基线为 `2.9.4`。

- **修改者**：Lansz兰山竹
- **修改日期**：2026-12
- **修改内容**（相对上游 `2.9.4`）：
  1. `native/csrc/player.c` —— `fb_open()` 改为 `FBIOGET_VSCREENINFO`/`FBIOGET_FSCREENINFO` 优先、sysfs 兜底；`fb_blit()` 增加越界裁剪；`js_info()` 增加 `fbXres/fbYres/fbXresVirtual/fbYresVirtual/fbBuffers/fbRotate/fbSource`；`PLAYER_VERSION` → `3.6.5`。
  2. `src/services/screen.js` —— `logicalRectToPhysicalRect()` 加入按面板比例缩放；新增 `resolveLogical()`/`resolvePhysical()`/`runtimeLogicalWidth|Height()`；`probeVideoRects`/`playVideoRects`/`probeLogicalVideoRect` 增加可选 `{logical, physical}` 参数；`logicalToPhysicalPoint()` 按面板比例换算。
  3. `src/services/panel.js` —— **新增文件**，运行时面板探测与注入（`getPanel`/`probePanel`/`panelInfo`/`setPanel`/`resetPanelCache`）。
  4. `src/services/play_session.js`、`src/services/bili/probe.js` —— 算视频矩形前先取真实面板几何。
  5. `native/build.ps1` —— 产物输出改为扁平 `libs/` + `libs/arm-y08/` + `libs/arm-plum/` + `libs/arm-coco/` 四重布局。
  6. `src/app.json` —— 增加 `props.supportUnInstall` 与 `props.addDesktop`（各平台 false）。
  7. `package.json` / `README.md` / 新增 `NOTICE` —— 版本号、署名、衍生说明。
  8. `test/run.js` —— 新增 S7 Pro 几何、面板探测、触控映射用例（116 条全绿）。
  9. S6 / S6 Pro 平台适配：`libs/arm-plum/`、`libs/arm-coco/` 加入打包，修掉 `PLAYER_NATIVE_MISSING`；`src/services/panel.js` / `screen.js` 支持 `direction 0` 横屏面板 （`panel.height > panel.width` 自动判定转置）。S6 Pro 模拟器实测起播通过（见上文）。

按 GPL-3.0，本衍生版本同样以 **GPL-3.0** 发布，完整许可证见 [LICENSE](LICENSE)，修改声明见 [NOTICE](NOTICE)。原始版权归上游作者所有。

## 免责声明

- 本项目为个人学习用途，与哔哩哔哩、有道（网易）均无关联；相关商标归其权利人所有。
- `native/iot-miniapp-sdk/include` 为有道小程序官方 SDK 头文件，仅作为 native 模块的编译依赖随仓库分发；版权归原权利人，不适用于本仓库 GPL-3.0 授权。
- 使用本软件访问服务时请遵守哔哩哔哩用户协议；账号安全责任自负。
- **无任何担保**；详见 LICENSE。

## 许可证

[GPL-3.0](LICENSE)（GNU General Public License v3.0）
