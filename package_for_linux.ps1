﻿# package_for_linux.ps1 —— 打包纯源码交付物（Windows -> Linux 迁移用）
# 与 package_for_windows.sh 对称：保留依赖源码 tar 包，剔除 Windows 构建产物。
#
# 剔除内容：
#   - build/ build-static/ deps-build/    CMake 缓存与依赖中间构建目录
#   - dist/                               交付产物目录（重新打包时由脚本再生成）
#   - third_party/ 解包目录与二进制（ldc-install、webrtc_apm、opus-install、openssl、
#     libdatachannel-0.25.0/、webrtc-audio-processing-v2.1/）
#   - .cache/ .screenshots/               IDE 与截图残留
#   - 旧交付包与日志
# 保留内容：
#   - third_party/*.tar.gz          依赖源码包（Linux 侧 build_deps.sh 离线重建用）
#     这些包不在 git 仓库内：打包时从 $env:WEBRTCVOICE_DEPS_CACHE
#     （默认 %LOCALAPPDATA%\libwebrtc-deps）自动补入，打完包后删除。
#   - bootstrap_deps.ps1 / build_deps.sh / CMakeLists.txt / 源码 / 文档
#
# 用法：powershell -ExecutionPolicy Bypass -File package_for_linux.ps1
# 产物：WebRtcVoice-forlinux-<日期>.tar.gz（与脚本同目录）

$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot

# 交付包需内含依赖源码包以支持接收方离线构建
$cache = if ($env:WEBRTCVOICE_DEPS_CACHE) { $env:WEBRTCVOICE_DEPS_CACHE } `
         else { Join-Path $HOME '.cache/libwebrtc-deps' }
$filled = @()
foreach ($f in 'libdatachannel-0.25.0-full.tar.gz', 'libdatachannel-0.25.0.tar.gz',
               'webrtc-audio-processing-v2.1-src.tar.gz',
               'opus-1.5.2.tar.gz', 'openssl-3.0.15.tar.gz') {
    $dst = Join-Path 'third_party' $f
    $src = Join-Path $cache $f
    if (-not (Test-Path $dst) -and (Test-Path $src)) {
        Copy-Item $src $dst -Force
        $filled += $dst
    }
}

$name = "WebRtcVoice-forlinux-$(Get-Date -Format yyyyMMdd).tar.gz"
$out = Join-Path $env:TEMP $name

$excludes = @(
    '--exclude=./build',
    '--exclude=./deps-build',
    '--exclude=./build-static',
    '--exclude=./dist',
    '--exclude=./.cache',
    '--exclude=./.screenshots',
    '--exclude=./third_party/ldc-install',
    '--exclude=./third_party/webrtc_apm',
    '--exclude=./third_party/opus-install',
    '--exclude=./third_party/openssl',
    '--exclude=./third_party/libdatachannel-0.25.0',
    '--exclude=./third_party/webrtc-audio-processing-v2.1',
    '--exclude=./third_party/apm-staging',
    '--exclude=./.git',
    '--exclude=./.vscode',
    '--exclude=./.trae',
    '--exclude=./WebRtcVoice-*.tar.gz'
)

# Windows 自带 bsdtar，支持 --exclude
try {
    & tar @excludes -czf $out .
    if ($LASTEXITCODE -ne 0) { throw "tar 打包失败 exit=$LASTEXITCODE" }
} finally {
    $filled | ForEach-Object { Remove-Item $_ -Force -ErrorAction SilentlyContinue }
}
Move-Item $out (Join-Path $PSScriptRoot $name) -Force

$full = Join-Path $PSScriptRoot $name
Write-Host "打包完成: $name  ($([math]::Round((Get-Item $full).Length / 1MB, 1)) MB)"
Write-Host "内容（前 40 项）:"
tar -tzf $full | Where-Object { $_ -notmatch '/$' } | Select-Object -First 40
Write-Host '...'
Write-Host "Linux 侧用法：解包后 bash build_deps.sh all（需 cmake/meson/gcc；ALSA 依赖见开发说明 4.1/4.2）"
Write-Host "注意：tar 若在本机 NTFS 上生成，Unix 可执行位会丢失——Linux 侧解压后对 server/linux-x64 产物 chmod +x"
