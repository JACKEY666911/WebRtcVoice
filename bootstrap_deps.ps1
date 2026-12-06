# bootstrap_deps.ps1 —— Windows 依赖引导脚本（libdatachannel / APM / Opus / OpenSSL）
#
# 用法（在源码树根目录）：
#   powershell -ExecutionPolicy Bypass -File bootstrap_deps.ps1 [-Step all|apm|opus|openssl|ldc|main]
#
# 特性：
#   - 幂等：产物已存在则跳过对应步骤；
#   - 依赖源码包不随仓库分发：按 third_party/deps.lock.json 获取并校验 SHA256，
#     来源顺序为 本地 third_party/ → $env:WEBRTCVOICE_DEPS_CACHE → lock 内 sources；
#   - 子模块按 deps.lock.json 记录的 commit 检出，与 Linux 侧共用一份锁定；
#   - 产物布局与 Linux 侧一致：third_party/ldc-install、third_party/webrtc_apm、
#     third_party/opus-install、third_party/openssl（主 CMakeLists 自动识别 ldc/webrtc_apm，
#     其余经 CMAKE_PREFIX_PATH 注入）。
#
# 前置要求：VS2022（vswhere 可见）、CMake >= 3.20、git、python/pip；
#           OpenSSL 源码构建另需 perl（Strawberry/Strawberry 自带即可）。

param(
    [ValidateSet('all', 'apm', 'opus', 'openssl', 'ldc', 'main')]
    [string]$Step = 'all'
)

$ErrorActionPreference = 'Stop'
$Root = $PSScriptRoot
$TP = Join-Path $Root 'third_party'
$Build = Join-Path $Root 'deps-build'   # 依赖的中间构建目录（可安全删除）
$LockFile = Join-Path $TP 'deps.lock.json'
$Cache = if ($env:WEBRTCVOICE_DEPS_CACHE) { $env:WEBRTCVOICE_DEPS_CACHE } `
         else { Join-Path $env:LOCALAPPDATA 'libwebrtc-deps' }
New-Item -ItemType Directory -Force -Path $TP, $Build | Out-Null
if (-not (Test-Path $LockFile)) { throw "缺少 $LockFile" }
$Lock = Get-Content $LockFile -Raw -Encoding UTF8 | ConvertFrom-Json

function Log($m) { Write-Host "[bootstrap] $m" -ForegroundColor Cyan }
function Have($rel) { Test-Path (Join-Path $TP $rel) }

# ---------------------------------------------------------------- 工具链环境
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) { throw 'vswhere 不存在：请安装 VS2022（含 C++ 工作负载）' }
$vsPath = & $vswhere -latest -property installationPath
if (-not $vsPath) { throw '未找到已安装的 Visual Studio' }
$devShell = Join-Path $vsPath 'Common7\Tools\Launch-VsDevShell.ps1'
Log "VS: $vsPath"

function Enter-Vs { & $devShell -Arch amd64 -SkipAutomaticLocation | Out-Null }

function Ensure-Meson {
    if (-not (Get-Command meson -ErrorAction SilentlyContinue)) {
        Log 'pip 安装 meson/ninja ...'
        pip install -q meson ninja
        if (-not (Get-Command meson -ErrorAction SilentlyContinue)) {
            pip install -q meson ninja -i https://mirrors.aliyun.com/pypi/simple/ --trusted-host mirrors.aliyun.com
        }
    }
    if (-not (Get-Command meson -ErrorAction SilentlyContinue)) { throw 'meson 不可用' }
}

# ---------------------------------------------------------------- 下载（本地 → 缓存 → lock，全程校验 SHA256）
# 键名含点号（如 libdatachannel-0.25.0.tar.gz），必须走 PSObject.Properties 取值
function Lock-Entry($file) { $Lock.tarballs.PSObject.Properties[$file].Value }

function Test-Sha($path, $file) {
    $want = (Lock-Entry $file).sha256
    if (-not $want) { return $false }
    (Get-FileHash $path -Algorithm SHA256).Hash -eq $want.ToUpper()
}

function Get-Src($file, [switch]$Optional) {
    $dst = Join-Path $TP $file
    if (Test-Path $dst) {
        if (Test-Sha $dst $file) {
            New-Item -ItemType Directory -Force -Path $Cache | Out-Null
            $cc = Join-Path $Cache $file
            if (-not (Test-Path $cc)) { Copy-Item $dst $cc -Force -ErrorAction SilentlyContinue }
            Log "使用本地源码包 $file"; return $dst
        }
        Log "本地 $file 校验失败，移至 .bad 后重新获取"; Move-Item $dst "$dst.bad" -Force
    }
    $cached = Join-Path $Cache $file
    if ((Test-Path $cached) -and (Test-Sha $cached $file)) {
        Copy-Item $cached $dst -Force; Log "缓存命中 $file"; return $dst
    }
    foreach ($u in (Lock-Entry $file).sources) {
        try {
            Log "下载 $u"
            $ProgressPreference = 'SilentlyContinue'
            Invoke-WebRequest -Uri $u -OutFile "$dst.part" -UseBasicParsing -TimeoutSec 1800
            if (Test-Sha "$dst.part" $file) {
                Move-Item "$dst.part" $dst -Force
                Remove-Item "$dst.bad" -Force -ErrorAction SilentlyContinue
                New-Item -ItemType Directory -Force -Path $Cache | Out-Null
                Copy-Item $dst (Join-Path $Cache $file) -Force
                Log "已获取并校验 $file"; return $dst
            }
            Log "SHA256 不匹配，丢弃：$u"; Remove-Item "$dst.part" -Force
        } catch {
            Log "下载失败：$($_.Exception.Message)"
            Remove-Item "$dst.part" -Force -ErrorAction SilentlyContinue
        }
    }
    if ($Optional) { return $null }
    throw "无法获取 $file —— 检查网络，或手工放入 $TP 或 $Cache"
}

function Run-Cmd($what) {
    Log "执行：$what"
    Invoke-Expression $what
    if ($LASTEXITCODE -ne 0) { throw "命令失败(exit=$LASTEXITCODE)：$what" }
}

# ---------------------------------------------------------------- 步骤 1：APM
function Step-APM {
    if (Have 'webrtc_apm\lib\webrtc-audio-processing-2.lib') { Log 'APM 产物已存在，跳过'; return }
    Ensure-Meson
    $src = Get-Src 'webrtc-audio-processing-v2.1-src.tar.gz'
    $dir = Join-Path $TP 'webrtc-audio-processing-v2.1'
    if (-not (Test-Path $dir)) { Run-Cmd "tar -xzf '$src' -C '$TP'" }
    Push-Location $dir
    Enter-Vs
    if (-not (Test-Path 'build-win')) {
        Run-Cmd "meson setup build-win --buildtype=release --default-library=static"
    }
    Run-Cmd "meson configure build-win -Dcpp_std=c++20"   # MSVC 严格模式：上游用了 C++20 指定初始化器
    Run-Cmd "ninja -C build-win"
    Run-Cmd "meson install -C build-win --destdir apm-staging --no-rebuild"
    Pop-Location
    $st = Join-Path $dir 'build-win\apm-staging'
    if (-not (Test-Path $st)) { $st = Join-Path $dir 'apm-staging' }
    $dst = Join-Path $TP 'webrtc_apm'
    New-Item -ItemType Directory -Force -Path "$dst\lib\absl", "$dst\include" | Out-Null
    # 主库（meson 产物名为 .a，实为 MSVC COFF，改 .lib 供 CMake 识别）
    Copy-Item "$dir\build-win\webrtc\modules\audio_processing\libwebrtc-audio-processing-2.a" `
              "$dst\lib\webrtc-audio-processing-2.lib" -Force
    Get-ChildItem "$dir\build-win\subprojects\abseil-cpp-*" -Filter *.a -File | ForEach-Object {
        $libName = ($_.BaseName -replace '^lib', '') + '.lib'
        Copy-Item $_.FullName (Join-Path "$dst\lib\absl" $libName) -Force
    }
    # meson 1.x 会在 destdir 下重建 prefix 目录，动态定位以兼容不同 prefix
    $stageDir = Get-ChildItem $st -Recurse -Directory -Filter 'webrtc-audio-processing-2' -ErrorAction SilentlyContinue |
                Select-Object -First 1
    if (-not $stageDir) { throw '找不到 APM 安装头文件目录（apm-staging）' }
    $incDir = $stageDir.Parent.FullName
    if (Test-Path "$dst\include\webrtc-audio-processing-2") { Remove-Item "$dst\include\webrtc-audio-processing-2" -Recurse -Force }
    Copy-Item $stageDir.FullName "$dst\include\" -Recurse
    if (Test-Path "$incDir\absl") { Copy-Item "$incDir\absl" "$dst\include\webrtc-audio-processing-2\absl" -Recurse }
    Log 'APM 完成 -> third_party/webrtc_apm/'
}

# ---------------------------------------------------------------- 步骤 2：Opus
function Step-Opus {
    if (Have 'opus-install\include\opus\opus.h') { Log 'Opus 产物已存在，跳过'; return }
    $src = Get-Src 'opus-1.5.2.tar.gz'
    $dir = Join-Path $Build 'opus-1.5.2'
    if (-not (Test-Path $dir)) { Run-Cmd "tar -xzf '$src' -C '$Build'" }
    $prefix = Join-Path $TP 'opus-install'
    Enter-Vs
    # 不指定 CMAKE_MSVC_RUNTIME_LIBRARY：默认 Release=/MD，与其余依赖及主工程一致
    Run-Cmd "cmake -S '$dir' -B '$dir\build' -G 'Visual Studio 17 2022' -A x64 -DOPUS_BUILD_PROGRAMS=OFF -DOPUS_BUILD_TESTING=OFF -DCMAKE_INSTALL_PREFIX='$prefix'"
    Run-Cmd "cmake --build '$dir\build' --config Release"
    Run-Cmd "cmake --install '$dir\build' --config Release"
    # opus 不带 CMake 包配置文件 -> 手写一个，保证 find_package(Opus) 可用
    $cm = "$prefix\lib\cmake\Opus"
    New-Item -ItemType Directory -Force -Path $cm | Out-Null
    @'
if(NOT TARGET Opus::opus)
  add_library(Opus::opus UNKNOWN IMPORTED)
  get_filename_component(_prefix "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
  find_library(_opus_lib NAMES opus opus.lib PATHS "${_prefix}/lib" REQUIRED)
  set_target_properties(Opus::opus PROPERTIES
    IMPORTED_LOCATION "${_opus_lib}"
    INTERFACE_INCLUDE_DIRECTORIES "${_prefix}/include")
endif()
'@ | Set-Content "$cm\OpusConfig.cmake" -Encoding UTF8
    Log 'Opus 完成 -> third_party/opus-install/'
}

# ---------------------------------------------------------------- 步骤 3：OpenSSL
function Step-OpenSSL {
    if (Have 'openssl\lib\libssl.lib') { Log 'OpenSSL 产物已存在，跳过'; return }
    # 源码构建（需 perl；no-asm 免 nasm；no-shared 出静态库）
    if (-not (Get-Command perl -ErrorAction SilentlyContinue)) {
        throw '源码构建 OpenSSL 需要 perl（Strawberry Perl 或等价实现）'
    }
    $src = Get-Src 'openssl-3.0.15.tar.gz'
    $dir = Join-Path $Build 'openssl-3.0.15'
    if (-not (Test-Path $dir)) { Run-Cmd "tar -xzf '$src' -C '$Build'" }
    $prefix = Join-Path $TP 'openssl'
    Push-Location $dir
    Enter-Vs
    # CFLAGS=/MD：no-shared 时 OpenSSL 强制 /MT（10-main.conf），需追加 /MD 覆盖，
    # 与 libdatachannel/APM/主工程的 /MD 一致，否则 LNK2038
    if (-not (Test-Path 'makefile')) {
        Run-Cmd "perl Configure VC-WIN64A no-shared no-asm 'CFLAGS=/MD' --prefix='$prefix' --openssldir='$prefix\ssl'"
    }
    Run-Cmd 'nmake'
    Run-Cmd 'nmake install_sw'
    Pop-Location
    Log 'OpenSSL 完成 -> third_party/openssl/'
}

# ---------------------------------------------------------------- 步骤 4：libdatachannel v0.25
function Step-LDC {
    $dir = Join-Path $TP 'libdatachannel-0.25.0'
    # 解包树缺失时先解压：主工程 nlohmann-json 头来自 deps\json，与 ldc-install 是否存在无关
    if (-not (Test-Path "$dir\deps\json\include\nlohmann\json.hpp")) {
        if (Get-Src 'libdatachannel-0.25.0-full.tar.gz' -Optional) {
            Log '解压完整源码包（含子模块）'
            Run-Cmd "tar -xzf '$(Join-Path $TP 'libdatachannel-0.25.0-full.tar.gz')' -C '$TP'"
        }
    }
    if (Have 'ldc-install\lib\cmake\LibDataChannel') {
        if (-not (Test-Path "$dir\deps\json\include\nlohmann\json.hpp")) {
            throw '缺少 nlohmann-json 头：完整源码包不可用，且系统未安装 nlohmann-json'
        }
        Log 'libdatachannel 产物已存在，跳过'; return
    }
    # 回退：标准包 + 按 deps.lock.json 记录的 commit 补齐子模块
    if (-not (Test-Path "$dir\CMakeLists.txt")) {
        $src = Get-Src 'libdatachannel-0.25.0.tar.gz'
        Run-Cmd "tar -xzf '$src' -C '$TP'"
    }
    foreach ($k in $Lock.submodules.PSObject.Properties.Name) {
        $p = Join-Path "$dir\deps" $k
        if (-not (Get-ChildItem $p -Recurse -File -ErrorAction SilentlyContinue | Select-Object -First 1)) {
            Log "补齐子模块 $k ..."
            $entry = $Lock.submodules.$k
            git -C $p init | Out-Null
            git -C $p fetch --depth 1 $entry.url $entry.sha
            if ($LASTEXITCODE -ne 0) { throw "子模块 $k 获取失败（网络受限？手工初始化 git submodule 后重跑）" }
            git -C $p checkout FETCH_HEAD | Out-Null
        }
    }
    $prefix = Join-Path $TP 'ldc-install'
    Enter-Vs
    Run-Cmd "cmake -S '$dir' -B '$dir\build' -G 'Visual Studio 17 2022' -A x64 -DBUILD_SHARED_LIBS=OFF -DNO_EXAMPLES=ON -DNO_TESTS=ON -DWARNINGS_AS_ERRORS=OFF -DOPENSSL_ROOT_DIR='$TP\openssl' -DCMAKE_INSTALL_PREFIX='$prefix' -DCMAKE_PREFIX_PATH='$TP\openssl'"
    Run-Cmd "cmake --build '$dir\build' --config Release"
    Run-Cmd "cmake --install '$dir\build' --config Release"
    Log 'libdatachannel 完成 -> third_party/ldc-install/'
}

# ---------------------------------------------------------------- 步骤 5：主工程
function Step-Main {
    # Windows 统一 Release（依赖均为 Release/MD 产物；Debug/MDd 需依赖同步出 Debug 版，超出当前范围）
    $b = Join-Path $Root 'build'
    Run-Cmd "cmake -S '$Root' -B '$b' -G 'Visual Studio 17 2022' -A x64 -DCMAKE_PREFIX_PATH='$TP\opus-install;$TP\openssl'"   # openssl 必须在：ldc 导出目标引用 OpenSSL::*
    Run-Cmd "cmake --build '$b' --config Release"
    Run-Cmd "ctest --test-dir '$b' -C Release --output-on-failure"
}

# ---------------------------------------------------------------- 调度
switch ($Step) {
    'apm'     { Step-APM }
    'opus'    { Step-Opus }
    'openssl' { Step-OpenSSL }
    'ldc'     { Step-LDC }
    'main'    { Step-Main }
    'all'     { Step-APM; Step-Opus; Step-OpenSSL; Step-LDC; Step-Main }
}
Log "步骤 '$Step' 完成"
