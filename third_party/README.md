# third_party 依赖清单

策略：**源码包不入库、由 `deps.lock.json` 锁定并按 SHA256 获取**；构建产物同样不入库（见根目录 `.gitignore`）。
所有依赖为必需项，缺失时主工程 CMake 配置期直接报错；重建统一走
`bash build_deps.sh all`（Linux）或 `bootstrap_deps.ps1 -Step all`（Windows）。

## 源码包（按 `deps.lock.json` 获取）

仓库内不含下列 tarball。引导脚本按 `deps.lock.json` 记录的来源顺序获取并校验 SHA256：
本地 `third_party/` → `$LIBWEBRTC_DEPS_CACHE`（默认 `~/.cache/libwebrtc-deps`）→
GitHub Release 附件 → 上游官方地址。网络受限时可把包放入 `third_party/` 或缓存目录后直接重跑。

| 包 | 版本 | 许可证 | 用途 | 来源 |
|---|---|---|---|---|
| `libdatachannel-0.25.0-full.tar.gz` | v0.25.0 | MPL-2.0 | **完整源码包（已含 deps 子模块）**，优先使用，命中即完全离线 | 本项目 Release |
| `libdatachannel-0.25.0.tar.gz` | v0.25.0 | MPL-2.0 | ICE/DTLS-SRTP/RTP/WebSocket 传输层（回退包：子模块需按 commit 补齐） | github.com/paullouisageneau/libdatachannel |
| `webrtc-audio-processing-v2.1-src.tar.gz` | v2.1 | BSD-3-Clause | AEC/NS/AGC（meson 构建，**含 subprojects/abseil 源码，可离线构建**） | freedesktop.org/software/webrtc-audio-processing |
| `opus-1.5.2.tar.gz` | 1.5.2 | BSD-3-Clause | 音频编解码（系统无 opus 时的兜底，`build_deps.sh` 自动构建到 `opus-install/`） | downloads.xiph.org/releases/opus |
| `openssl-3.0.15.tar.gz` | 3.0.15 | Apache-2.0 | DTLS/TLS（Windows 引导脚本使用；Linux 用系统 `libssl-dev`） | openssl.org |

> Release 附件发布后**禁止替换**：内容变更会导致 SHA256 失配。需要换包时新建 tag，
> 并同步更新 `deps.lock.json` 中的 `sources` 与 `sha256`。

## 子模块（按 `deps.lock.json` 中的 commit 检出）

libdatachannel 的 `deps/*` 在官方发布 tarball 中为空目录。引导脚本优先解压 `libdatachannel-0.25.0-full.tar.gz`
（已含下列子模块，**完全离线**）；该包不可用时才回退标准包并按下列 commit 逐个补齐，两个平台共用同一份锁定。

| 子模块 | 来源 |
|---|---|
| `json` | github.com/nlohmann/json |
| `libjuice` | github.com/paullouisageneau/libjuice |
| `libsrtp` | github.com/cisco/libsrtp |
| `plog` | github.com/SergiusTheBest/plog |
| `usrsctp` | github.com/paullouisageneau/usrsctp |

## 解包目录与产物（不入库，构建脚本生成）

| 目录 | 内容 | 说明 |
|---|---|---|
| `libdatachannel-0.25.0/` | 解包源码 | tarball 内 `deps/*` 子模块为空目录，需按锁定 commit 补齐（引导脚本已内置；Linux 侧 git 直连 GitHub 不稳定时可用 `git fetch --depth 1`） |
| `ldc-install/` | libdatachannel **静态**安装前缀 | 主工程 CMake 自动加入 `CMAKE_PREFIX_PATH`；**必须保持静态**（`BUILD_SHARED_LIBS=OFF`），否则库产物失去自包含性 |
| `webrtc_apm/` | APM 构建产物 | `lib/` 主库 + `lib/absl/` abseil 静态库 + `include/`（absl 头需拷入 `include/webrtc-audio-processing-2/absl/`）；Windows 侧产物为 `*.lib` |
| `opus-install/` | Opus 构建产物 | 仅系统无 opus 时生成 |

## 注意事项

- 版本必须锁定：实现依赖 libdatachannel v0.25 特定行为（无 `restartIce()`、
  `bytesSent()/rtt()` 纯媒体通道恒 0 等），升级前需回归验证；
- APM 的 meson 构建在 Windows 必须 `-Dcpp_std=c++20`（上游使用 C++20 指定初始化器）；
- APM 源码包必须是 freedesktop 发布的 `-src.tar.gz`（内含 abseil 源码），
  用 git archive 生成的包会缺 subprojects，离线构建会失败；
- 解包树内 `examples/ pages/ test/` 为无关内容，本地可安全删除（不影响构建）。
