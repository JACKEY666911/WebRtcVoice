#!/usr/bin/env bash
# build_deps.sh —— Linux 依赖引导脚本（与 bootstrap_deps.ps1 对称）
#
# 用法（源码树根目录）：
#   bash build_deps.sh [all|apm|opus|openssl|ldc|main|dist]
#
# 特性：
#   - 幂等：产物存在即跳过；
#   - 依赖源码包不随仓库分发：按 third_party/deps.lock.json 获取，全程校验 SHA256；
#     来源顺序为 本地 third_party/ → $WEBRTCVOICE_DEPS_CACHE → lock 内 sources；
#   - 子模块按 deps.lock.json 记录的 commit 检出，两平台共用一份锁定。
# 产物：third_party/ldc-install（静态）、third_party/webrtc_apm、third_party/opus-install；
#       dist 步骤另出 build/（动态库）、build-static/（静态库）与 dist/lib/linux-x64/。
set -euo pipefail

# 非交互 shell 常缺 ~/.local/bin（pip --user 安装的 meson/ninja 在此）
export PATH="$HOME/.local/bin:$PATH"

ROOT="$(cd "$(dirname "$0")" && pwd)"
TP="$ROOT/third_party"
BUILD="$ROOT/deps-build"
LOCK="$TP/deps.lock.json"
CACHE="${WEBRTCVOICE_DEPS_CACHE:-$HOME/.cache/libwebrtc-deps}"
STEP="${1:-all}"
mkdir -p "$TP" "$BUILD"

log() { echo "[build_deps] $*"; }
have() { [ -e "$TP/$1" ]; }

[ -f "$LOCK" ] || { echo "[build_deps] 缺少 $LOCK" >&2; exit 1; }

_sha256() { # 输出文件 SHA256，兼容 Linux/macOS
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$@" | awk '{print $1}'
    else
        shasum -a 256 "$@" | awk '{print $1}'
    fi
}

_lock() { # _lock <section> <name> <field>
    python3 -c 'import json,sys
v=json.load(open(sys.argv[1],encoding="utf-8"))[sys.argv[2]][sys.argv[3]][sys.argv[4]]
print("\n".join(v) if isinstance(v,list) else v)' "$LOCK" "$1" "$2" "$3"
}

verify() { # verify <path> <file>
    local want got
    want="$(_lock tarballs "$2" sha256)"
    got="$(_sha256 "$1")"
    [ -n "$want" ] && [ "$want" = "$got" ]
}

get_src() { # get_src <file> [optional] —— 本地 → 缓存 → lock 内 sources，全程校验 SHA256
    local f="$1" mode="${2:-}" dst="$TP/$1" url
    if [ -f "$dst" ]; then
        if verify "$dst" "$f"; then
            mkdir -p "$CACHE"
            [ -f "$CACHE/$f" ] || cp "$dst" "$CACHE/$f" 2>/dev/null || true
            log "使用本地源码包 $f"
            return
        fi
        log "本地 $f 校验失败，移至 $f.bad 后重新获取"
        mv -f "$dst" "$dst.bad"
    fi
    if [ -f "$CACHE/$f" ] && verify "$CACHE/$f" "$f"; then
        cp "$CACHE/$f" "$dst"
        log "缓存命中 $f"
        return
    fi
    while IFS= read -r url; do
        [ -n "$url" ] || continue
        log "下载 $url"
        if curl -fL --retry 3 --retry-delay 2 --connect-timeout 20 --max-time 1800 \
                -o "$dst.part" "$url"; then
            if verify "$dst.part" "$f"; then
                mv "$dst.part" "$dst"
                rm -f "$dst.bad"
                mkdir -p "$CACHE"
                cp "$dst" "$CACHE/$f"
                log "已获取并校验 $f"
                return
            fi
            log "SHA256 不匹配，丢弃：$url"
        fi
        rm -f "$dst.part"
    done <<< "$(_lock tarballs "$f" sources)"
    if [ "$mode" = "optional" ]; then
        return 1
    fi
    echo "无法获取 $f —— 检查网络，或手工放入 $TP/ 或 $CACHE/" >&2
    exit 1
}

step_apm() {
    if have webrtc_apm/lib/libwebrtc-audio-processing-2.a; then log "APM 已存在，跳过"; return; fi
    command -v meson >/dev/null || {
        python3 -m pip install --user meson 2>/dev/null \
            || { echo "缺少 meson 且 pip 不可用；请先安装：sudo apt install meson（或 pip install meson）" >&2; exit 1; }
    }
    command -v ninja >/dev/null || {
        python3 -m pip install --user ninja 2>/dev/null \
            || { echo "缺少 ninja 且 pip 不可用；请先安装：sudo apt install ninja-build" >&2; exit 1; }
    }
    get_src webrtc-audio-processing-v2.1-src.tar.gz
    [ -d "$TP/webrtc-audio-processing-v2.1" ] || tar -xzf "$TP/webrtc-audio-processing-v2.1-src.tar.gz" -C "$TP"
    local dir="$TP/webrtc-audio-processing-v2.1"
    [ -d "$dir/build" ] || meson setup "$dir/build" "$dir" --buildtype=release --default-library=static
    ninja -C "$dir/build"
    rm -rf "$dir/staging"
    meson install -C "$dir/build" --destdir "$dir/staging" --no-rebuild
    local dst="$TP/webrtc_apm" stage
    # meson 1.x 在 destdir 下重建完整 prefix（usr/local/include），动态定位
    stage="$(find "$dir/staging" -maxdepth 4 -type d -name "webrtc-audio-processing-2" 2>/dev/null | head -1)"
    [ -n "$stage" ] || { echo "[build_deps] 找不到 APM 安装头文件目录" >&2; exit 1; }
    stage="$(dirname "$stage")"
    mkdir -p "$dst/lib/absl" "$dst/include"
    cp "$dir/build/webrtc/modules/audio_processing/libwebrtc-audio-processing-2.a" "$dst/lib/"
    # absl 产物为 thin archive（成员指向构建目录内 .o），直接复制后路径失效 → 转普通归档
    local a b
    for a in "$dir"/build/subprojects/abseil-cpp-*/libabsl_*.a; do
        [ -f "$a" ] || continue
        b="$(basename "$a")"
        rm -f "$dst/lib/absl/$b"
        if file "$a" | grep -q "thin archive"; then
            ( cd "$(dirname "$a")" && ar qcs "$dst/lib/absl/$b" $(ar t "$a") ) \
                || { echo "[build_deps] 警告：$b 转普通归档失败" >&2; }
        else
            cp "$a" "$dst/lib/absl/"
        fi
    done
    rm -rf "$dst/include/webrtc-audio-processing-2"
    cp -r "$stage/webrtc-audio-processing-2" "$dst/include/"
    [ -d "$stage/absl" ] && cp -r "$stage/absl" "$dst/include/webrtc-audio-processing-2/absl"
    log "APM 完成 -> third_party/webrtc_apm/"
}

step_opus() {
    if pkg-config --exists opus; then log "系统 opus 可用，跳过"; return; fi
    if have opus-install/include/opus/opus.h; then log "Opus 产物已存在，跳过"; return; fi
    get_src opus-1.5.2.tar.gz
    [ -d "$BUILD/opus-1.5.2" ] || tar -xzf "$TP/opus-1.5.2.tar.gz" -C "$BUILD"
    cmake -S "$BUILD/opus-1.5.2" -B "$BUILD/opus-1.5.2/build" \
        -DOPUS_BUILD_PROGRAMS=OFF -DOPUS_BUILD_TESTING=OFF \
        -DCMAKE_INSTALL_PREFIX="$TP/opus-install" -DCMAKE_BUILD_TYPE=Release
    cmake --build "$BUILD/opus-1.5.2/build" -j"$(nproc)"
    cmake --install "$BUILD/opus-1.5.2/build"
    log "Opus 完成 -> third_party/opus-install/"
}

step_openssl() {
    if pkg-config --exists openssl; then log "系统 openssl 可用，跳过"; return; fi
    log "请安装系统包：apt install libssl-dev（或 openssl-devel）"
    exit 1
}

step_ldc() {
    local dir="$TP/libdatachannel-0.25.0" subs
    # 解包树缺失时先解压：主工程的 nlohmann-json 头来自 deps/json，与 ldc-install 是否存在无关
    if [ ! -f "$dir/deps/json/include/nlohmann/json.hpp" ]; then
        if get_src libdatachannel-0.25.0-full.tar.gz optional; then
            log "解压完整源码包（含子模块）"
            tar -xzf "$TP/libdatachannel-0.25.0-full.tar.gz" -C "$TP"
        fi
    fi
    if have ldc-install/lib/cmake/LibDataChannel; then
        if [ ! -f "$dir/deps/json/include/nlohmann/json.hpp" ]; then
            echo "缺少 nlohmann-json 头：完整源码包不可用，且系统未安装 libnlohmann-json3-dev" >&2
            exit 1
        fi
        log "libdatachannel 产物已存在，跳过"; return
    fi
    step_openssl
    # 回退：标准包 + 按 deps.lock.json 记录的 commit 补齐子模块
    if [ ! -f "$dir/CMakeLists.txt" ]; then
        get_src libdatachannel-0.25.0.tar.gz
        tar -xzf "$TP/libdatachannel-0.25.0.tar.gz" -C "$TP"
    fi
    subs="$(python3 -c 'import json,sys
for k,v in json.load(open(sys.argv[1],encoding="utf-8"))["submodules"].items():
    print(k, v["url"], v["sha"], sep="\t")' "$LOCK")"
    [ -n "$subs" ] || { echo "deps.lock.json 缺少 submodules" >&2; exit 1; }
    while IFS=$'\t' read -r name url sha; do
        [ -n "$name" ] || continue
        if [ -z "$(find "$dir/deps/$name" -type f -print -quit 2>/dev/null)" ]; then
            log "补齐子模块 $name ..."
            git -C "$dir/deps/$name" init -q
            git -C "$dir/deps/$name" fetch -q --depth 1 "$url" "$sha" || { echo "子模块 $name 获取失败" >&2; exit 1; }
            git -C "$dir/deps/$name" checkout -q FETCH_HEAD
        fi
    done <<< "$subs"
    cmake -S "$dir" -B "$dir/build" -DBUILD_SHARED_LIBS=OFF \
        -DNO_EXAMPLES=ON -DNO_TESTS=ON -DWARNINGS_AS_ERRORS=OFF \
        -DCMAKE_INSTALL_PREFIX="$TP/ldc-install" -DCMAKE_BUILD_TYPE=Release
    cmake --build "$dir/build" -j"$(nproc)"
    cmake --install "$dir/build"
    log "libdatachannel 完成 -> third_party/ldc-install/"
}

step_main() {
    cmake -S "$ROOT" -B "$ROOT/build" -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_PREFIX_PATH="$TP/opus-install"
    cmake --build "$ROOT/build" -j"$(nproc)"
    ctest --test-dir "$ROOT/build" --output-on-failure
}

step_dist() {
    step_main
    cmake -S "$ROOT" -B "$ROOT/build-static" -DCMAKE_BUILD_TYPE=Release \
        -DWEBRTCVOICE_BUILD_SHARED=OFF -DCMAKE_PREFIX_PATH="$TP/opus-install"
    cmake --build "$ROOT/build-static" -j"$(nproc)"
    local out="$ROOT/dist/lib/linux-x64"
    mkdir -p "$out"
    cp "$ROOT/build/libWebRtcVoice.so" "$ROOT/build-static/libWebRtcVoice.a" "$out/"
    printf '%s\n' "WebRtcVoice linux-x64 产物（GCC / CMake Release）" \
        "  libWebRtcVoice.so  动态库（libdatachannel/APM/abseil 已静态链入）" \
        "  libWebRtcVoice.a   静态库" \
        "运行时系统依赖：libopus0  libasound2  libssl3(OpenSSL 3)" \
        "头文件见 ../../include/webrtc_voice.h（ABI 已冻结，双平台通用）" > "$out/README.txt"
    log "dist 完成 -> dist/lib/linux-x64/（so + a + README）"
}

case "$STEP" in
    apm) step_apm ;;
    opus) step_opus ;;
    openssl) step_openssl ;;
    ldc) step_ldc ;;
    main) step_main ;;
    dist) step_dist ;;
    all) step_apm; step_opus; step_openssl; step_ldc; step_dist ;;
esac
log "步骤 '$STEP' 完成"
