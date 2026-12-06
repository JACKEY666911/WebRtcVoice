#!/bin/sh
# package_for_windows.sh —— 打包纯源码交付物（Linux -> Windows 迁移用）
#
# 剔除内容：
#   - build/ build-static/ deps-build/   Linux CMake 缓存与依赖中间构建目录
#   - dist/                              交付产物（Linux so/a）
#   - third_party/ 解包目录与二进制（ldc-install、webrtc_apm、opus-install、
#     libdatachannel-0.25.0/、webrtc-audio-processing-v2.1/）
#   - .cache/.vscode/.trae          IDE 与缓存残留
#   - WebRtcVoice-*.tar.gz                 双向交付包自身
# 保留内容：
#   - .git                        版本历史（约 1MB），便于 Windows 侧继续开发
#   - README.md / *.md            文档随源码保留（README、V1、开发说明、审计报告）
#   - third_party/*.tar.gz        依赖源码包（版本锁定，Windows 侧离线重建用）：
#       libdatachannel-0.25.0-full.tar.gz       完整源码包（已含 deps 子模块），离线首选
#       libdatachannel-0.25.0.tar.gz            实现按 v0.25 特定行为编写，不用浮动版本
#       webrtc-audio-processing-v2.1-src.tar.gz 含 subprojects/abseil 源码，meson 可离线构建
#     这些包不在 git 仓库内：打包时从 $WEBRTCVOICE_DEPS_CACHE（默认 ~/.cache/libwebrtc-deps）
#     自动补入，打完包后删除，保持工作区干净。
#   - 注：tarball 的 libdatachannel deps/* 为空，Windows 侧 bootstrap_deps.ps1
#     会按 deps.lock.json 记录的 commit 补齐（需网络）；本地已补齐的解包树不随包迁移。
#
# 用法：sh package_for_windows.sh
# 产物：WebRtcVoice-src-<日期>.tar.gz（与脚本同目录）
set -e
cd "$(dirname "$0")"

# 交付包需内含依赖源码包以支持接收方离线构建
CACHE="${WEBRTCVOICE_DEPS_CACHE:-$HOME/.cache/libwebrtc-deps}"
FILLED=""
for f in libdatachannel-0.25.0-full.tar.gz libdatachannel-0.25.0.tar.gz \
         webrtc-audio-processing-v2.1-src.tar.gz opus-1.5.2.tar.gz openssl-3.0.15.tar.gz; do
    if [ ! -f "third_party/$f" ] && [ -f "$CACHE/$f" ]; then
        cp "$CACHE/$f" "third_party/$f"
        FILLED="$FILLED third_party/$f"
    fi
done
if [ -n "$FILLED" ]; then trap 'rm -f $FILLED' EXIT; fi

NAME="WebRtcVoice-src-$(date +%Y%m%d).tar.gz"
OUT="/tmp/$NAME"

tar --exclude='./build' \
    --exclude='./build-static' \
    --exclude='./deps-build' \
    --exclude='./dist' \
    --exclude='./third_party/ldc-install' \
    --exclude='./third_party/webrtc_apm' \
    --exclude='./third_party/opus-install' \
    --exclude='./third_party/libdatachannel-0.25.0' \
    --exclude='./third_party/webrtc-audio-processing-v2.1' \
    --exclude='./.cache' \
    --exclude='./.vscode' \
    --exclude='./.trae' \
    --exclude='./.screenshots' \
    --exclude='./WebRtcVoice-*.tar.gz' \
    -czf "$OUT" .
mv "$OUT" ./
OUT="./$NAME"

echo "打包完成: $OUT"
echo "内容:"
tar -tzf "$OUT" | grep -v '/$' | head -50
echo "..."
echo "大小: $(du -h "$OUT" | cut -f1)"
