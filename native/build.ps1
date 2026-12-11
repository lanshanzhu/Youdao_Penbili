$ErrorActionPreference = 'Stop'
# 交叉编译 native 模块（zig 工具链，与 video_player_x5 / deepseek-x5 同源）：
#   libjsapi_player.so   = player.c v3.6.5（fb 几何 ioctl 探测 + 越界裁剪）
#   libjsapi_httpjson.so = httpjson.c（form POST 原样 body；B 站 TV 登录 POST 必需）
#
# 产物布局 = **扁平 + 多 arch 子目录**（跨设备通用，勿删任一份）：
#   libs/libjsapi_*.so            → 老 falcon（X5 / S6，CV1826 家族）：直接用扁平目录
#   libs/arm-y08/libjsapi_*.so    → S7 Pro / Y08_CV1813（平台名 y08）
#   libs/arm-plum/libjsapi_*.so   → S6 Pro / CoCo-1826 Plum_V0（平台名 plum）
#   libs/arm-coco/libjsapi_*.so   → S6 / CoCo-1826（早期 falcon 兜底，平台名 coco）
#
# 背景：新 falcon 的 JQuick::processArchLibs 会把 <app>/libs/arm-<platform> 重命名成
# <app>/libs（平台名由 libfalcon.so 决定）。若包里只有 libs/arm-y08，S6/S6 Pro 的
# falcon 找不到 arm-plum → 插件不 dlopen → import('player') 失败，报
# PLAYER_NATIVE_MISSING。扁平 libs 是老 falcon 与"arch 目录缺失时保留扁平"的兜底。
#
# 路径可移植：$base 由脚本位置推出；zig 用 $env:ZIG_EXE，或回退本机开发布局（../env/pyzig）
$base = Split-Path -Parent $PSScriptRoot
$zig = $env:ZIG_EXE
if (-not $zig) {
  $cand = Join-Path (Split-Path -Parent (Split-Path -Parent $PSScriptRoot)) 'env\pyzig\ziglang\zig.exe'
  if (Test-Path $cand) { $zig = $cand }
}
if (-not $zig -or -not (Test-Path $zig)) { Write-Error '找不到 zig：请设置 ZIG_EXE 指向 zig.exe（ziglang.org 或 pip install ziglang）' }
$cache = if ($env:ZIG_CACHE) { $env:ZIG_CACHE } else { Join-Path $env:TEMP 'penbili-zig-cache' }
$env:ZIG_GLOBAL_CACHE_DIR = $cache
$env:ZIG_LOCAL_CACHE_DIR = $cache + '-local'

if (-not (Test-Path $zig)) { Write-Error "找不到 zig: $zig" }

# 先编到扁平 libs\，再复制到各 arch 子目录，保证三份二进制完全一致
$out = Join-Path $base 'libs'
if (-not (Test-Path $out)) { New-Item -ItemType Directory -Path $out | Out-Null }

$common = @(
  # -g0：不生成 DWARF（否则本机源码绝对路径会进 .so——开源前敏感终检的命中项）
  # -Wl,-s：strip 符号表（保留 .dynsym 导出，custom_init_jsapis 不受影响，构建脚本自检）
  'cc', '-target', 'arm-linux-gnueabihf.2.23', '-O2', '-g0', '-Wl,-s', '-fPIC', '-shared', '-fvisibility=hidden',
  '-I', "$base\native\iot-miniapp-sdk\include"
)
$zargs = $common + @(
  '-o', (Join-Path $out 'libjsapi_player.so'),
  "$base\native\csrc\player.c",
  "$base\native\stubs\libquickjs.so",
  '-lpthread',
  '-Wl,-soname,libjsapi_player.so'
)
& $zig @zargs
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$hargs = $common + @(
  '-o', (Join-Path $out 'libjsapi_httpjson.so'),
  "$base\native\csrc\httpjson.c",
  "$base\native\stubs\libquickjs.so",
  "$base\native\stubs\libcurl.so.4",
  '-lpthread',
  '-Wl,-soname,libjsapi_httpjson.so'
)
& $zig @hargs
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

# 复制到各设备 arch 子目录（内容逐字节相同）
foreach ($arch in @('arm-y08', 'arm-plum', 'arm-coco')) {
  $archDir = Join-Path $out $arch
  if (-not (Test-Path $archDir)) { New-Item -ItemType Directory -Path $archDir | Out-Null }
  foreach ($so in @('libjsapi_player.so', 'libjsapi_httpjson.so')) {
    Copy-Item (Join-Path $out $so) (Join-Path $archDir $so) -Force
  }
}

Get-ChildItem (Join-Path $out '*.so') | Select-Object Name, Length
foreach ($arch in @('arm-y08', 'arm-plum', 'arm-coco')) {
  Write-Output ("  libs\{0}:" -f $arch)
  Get-ChildItem (Join-Path (Join-Path $out $arch) '*.so') | Select-Object Name, Length
}
# ELF 结构 / 导出符号检查（进入 AMR 前的必做项）
foreach ($so in @('libjsapi_player.so', 'libjsapi_httpjson.so')) {
  python "$base\tools\inspect_elf.py" (Join-Path $out $so) | Select-Object -Last 5
  if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}
