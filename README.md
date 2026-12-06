# WebRtcVoice

跨平台（Windows / Linux）**1v1 语音通话库**：基于 WebRTC 标准链路（ICE / DTLS-SRTP / RTP）与 Opus 编解码，集成 WebRTC APM 音频处理（回声消除 / 降噪 / 自动增益），对外暴露**纯 C ABI**，信令完全无关（由宿主注入）。

```
状态：MVP 完成                 ABI：已冻结（只增不改）        构建：CMake ≥ 3.20
Linux：ctest 11/11（GCC, Release）    Windows：ctest 11/11（VS2022 Release；有声卡真机设备自检、热插拔通过；无声卡环境 device/selftest/smoke/net_loopback 自动 SKIP）
```

## 特性

- **标准 WebRTC 传输**：libdatachannel v0.25.0，ICE + DTLS-SRTP + RTP（Opus，PT 按 SDP 协商，默认 111，RFC 7587）
- **完整音频管线**：采集 → APM（AEC/NS/AGC）→ Opus 编码 → RTP 发送；接收 → 解码 → 抖动缓冲 → 音量 → 播放
- **10ms 处理帧 / 20ms 包**：音频线程无锁、无分配、无日志（SPSC 队列与网络线程交换数据）
- **健壮性**：呼叫/ICE 超时、断线 ICE restart、设备热插拔与默认设备切换自动恢复（2s 重试）、信令断线指数退避重连（1s→30s）
- **信令无关**：`vc_set_signaling` 注入 4 个发送回调即可工作；树内含 WebSocket 参考适配器（`signaling/signaling_adapter_ws.cpp`），可作为宿主接入的协议参考
- **单路通话**约束，状态机严格迁移，全量错误码
- **依赖强制、零 stub**：任一外部依赖缺失在 CMake 配置期直接报错，不存在静默降级

## 架构

```
宿主应用（C / C++ / C# P/Invoke）
        │  纯 C ABI：include/webrtc_voice.h
┌───────▼────────────────────────────────────────────┐
│ core/engine        生命周期·状态机·超时·统计·回调派发  │
│   ├─ call_statemachine   6 状态 × 11 事件迁移表      │
│   ├─ transport/          libdatachannel PeerConnection│
│   │    └─ rtp_packet     RFC3550 打包/解包（CSRC/扩展/padding，动态 PT） │
│   ├─ audio/media_pipeline 采集→APM→Opus→RTP→发送     │
│   │    ├─ device_alsa / device_wasapi  平台音频设备   │
│   │    ├─ apm_wrapper   webrtc-audio-processing v2.1 │
│   │    ├─ opus_wrapper  编解码 + PLC                 │
│   │    └─ jitter_buffer 重排/预缓冲                  │
│   └─ signaling/          信令注入点 + WS 参考适配器    │
│ common/            logger · callback_thread · spsc    │
└──────────────────────────────────────────────────────┘
```

线程模型：

| 线程 | 职责 | 约束 |
|---|---|---|
| 调用方线程 | 所有 `vc_*` API | 引擎内部加锁，任意线程可调 |
| 网络线程 | libdatachannel 收发包 | Listener 回调只投递，不取引擎锁 |
| 音频线程 | 采集/播放回调 | 无锁、无分配、无日志 |
| worker 线程 | Opus 编解码（单线程，含 PLC） | 与网络线程经 SPSC 队列交接 |
| 回调线程 | 全部用户回调 | 串行派发，永不重入 |

## 目录结构

```
include/webrtc_voice.h   对外唯一 C ABI 头（已冻结）
core/                       引擎、状态机、错误码
transport/                  libdatachannel 封装、RTP 打包、ICE restart
audio/                      媒体管线、设备层(ALSA/WASAPI)、APM、Opus、抖动缓冲
signaling/                  信令内部接口 + WebSocket 参考适配器
common/                     日志、回调线程、SPSC 无锁队列
tests/                      smoke / engine_p2 / net_loopback / device / selftest / pacing / start_failure / callback_selfstop / jitter / rtp_header / statemachine
third_party/                依赖锁定清单（deps.lock.json）与本地构建产物
cmake/                      CMake 包模板（WebRtcVoiceConfig.cmake.in）
WebRtcVoice-V1.md            权威设计文档（本地维护，不入库）
WebRtcVoice-开发说明.md       实现细节、硬约束、踩坑记录、待办（本地维护，不入库）
LICENSE                     MIT 开源许可
.gitignore                  构建产物/本地依赖不入库
bootstrap_deps.ps1          Windows 依赖一键引导（APM/Opus/OpenSSL/ldc/主工程）
build_deps.sh               Linux 依赖一键引导（对称，含 dist 产物步骤）
package_for_windows.sh      Linux→Windows 源码交付打包
package_for_linux.ps1       Windows→Linux 源码交付打包
dist/                       本树构建产出的库交付目录（build_deps.sh dist 步骤生成）
```

## 快速开始

从源码构建分三步：**装工具链 → 跑引导脚本 → 验证**。依赖源码包不随仓库提供，
引导脚本按 `third_party/deps.lock.json` 自动获取并校验 SHA256。

### 第 1 步：安装工具链

**Linux（Debian / Ubuntu）**

```bash
sudo apt install -y build-essential cmake git python3-pip \
                    libssl-dev libasound2-dev libopus-dev
pip3 install --user meson ninja    # meson 需 >= 0.63（Ubuntu 22.04 apt 版偏旧）
```

**Windows**

| 组件 | 说明 |
|---|---|
| Visual Studio 2022 | 勾选“使用 C++ 的桌面开发” |
| CMake ≥ 3.20 | 安装时加入 PATH |
| git | 获取 libdatachannel 子模块 |
| Python 3 + pip | `pip install meson ninja`（meson ≥ 0.63） |
| Strawberry Perl | **源码构建 OpenSSL 必需** |

### 第 2 步：跑引导脚本

```bash
# Linux
bash build_deps.sh all
```

```powershell
# Windows
powershell -ExecutionPolicy Bypass -File bootstrap_deps.ps1 -Step all
```

脚本幂等，依次完成：获取并校验依赖 → 编译 libdatachannel / APM / Opus（/ OpenSSL）→
编译主工程 → 跑 ctest；任一步产物已存在则跳过。

**完全离线构建**：把 `third_party/deps.lock.json` 列出的源码包（含 `libdatachannel-0.25.0-full.tar.gz`，
已内置 deps 子模块）放入 `third_party/` 或 `$WEBRTCVOICE_DEPS_CACHE` 目录后执行脚本，全程不联网。

网络受限时二选一：

```bash
export WEBRTCVOICE_DEPS_CACHE=/path/to/deps-cache    # 预置缓存目录
bash build_deps.sh all
```

```bash
# 从别处取得源码包后放入 third_party/，脚本校验通过即直接使用
cp libdatachannel-0.25.0-full.tar.gz webrtc-audio-processing-v2.1-src.tar.gz \
   opus-1.5.2.tar.gz openssl-3.0.15.tar.gz third_party/
bash build_deps.sh all
```

### 第 3 步：验证

```bash
ctest --test-dir build --output-on-failure
```

期望 **11/11 通过**（smoke / engine_p2 / net_loopback / device / selftest / pacing / start_failure / callback_selfstop / jitter / rtp_header / statemachine），Windows 加 `-C Release`。
无音频设备时 `device` / `selftest` / `smoke` / `net_loopback` 自动 SKIP（仍计为通过）；`pacing`、`jitter`、`rtp_header`、`start_failure`、`callback_selfstop`、`engine_p2` 为纯软件测试，不依赖硬件。
库产物在 `build/`；`bash build_deps.sh dist` 另出 `dist/lib/linux-x64/`。

### 手工构建（依赖已就绪时）

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

Windows 构建要点（详见开发说明 §4.3/§8）：APM 必须 `-Dcpp_std=c++20`；CRT 全线 `/MD`；
libdatachannel 锁定 v0.25.0 源码构建。

### 静态库变体

`-DWEBRTCVOICE_BUILD_SHARED=OFF`（使用方同时定义 `WEBRTC_VOICE_STATIC`）。私有依赖
（libdatachannel / APM / abseil / Opus）以静态归档装入 `lib/vclibs/`，导出的
`WebRtcVoiceConfig.cmake` 会自动补挂 `libm`、C++ 运行时与依赖库，使用方无需手动列举。

### 依赖契约

**消费方（用 SDK 产物）**：库已自包含，无需安装本树 `third_party/` 任何内容。
运行时仅需系统库：Linux `libopus0 libasound2 libssl3`；Windows 无额外运行时
（CRT `/MD`）。

**维护方（从源码构建）**：依赖版本必须锁定，行为与之绑定——

| 依赖 | 锁定版本 | 原因 |
|---|---|---|
| libdatachannel | **v0.25.x** | 实现依赖其特定行为（无 `restartIce()`、`bytesSent()/rtt()` 纯媒体恒 0、`setLocalDescription(Unspec)` 重协商语义） |
| webrtc-audio-processing | **v2.1** | v2 与 v1 API 不兼容（Builder 模式、`kModerate`、`scoped_refptr`） |
| Opus / OpenSSL / nlohmann-json / ALSA | 由 `deps.lock.json` 锁定 | 无行为绑定，仅保证可复现 |

升级前两项需回归 `ctest` 并复核 `transport/`、`audio/apm_wrapper.cpp` 相关适配点。
依赖源码包不入库，版本、SHA256 与子模块 commit 统一记录在 `third_party/deps.lock.json`。

## 使用示例（最小主叫流程）

```c
#include "webrtc_voice.h"
#include <stdio.h>
#include <string.h>

static void on_call_state(VCCallHandle c, int state, void* ud) {
    if (state == VC_STATE_CONNECTED) printf("通话已建立\n");
}
static void on_call_failed(VCCallHandle c, int err, void* ud) {
    printf("呼叫失败: %s\n", vc_error_string(err));
}

/* 信令发送：宿主实现（经自有通道把 SDP/ICE 送给对端） */
static int send_offer(const char* peer, const char* sdp, void* ud) { /* ... */ return 0; }
static int send_ice(const char* peer, const char* cand, void* ud)  { /* ... */ return 0; }
static int send_hangup(const char* peer, int reason, void* ud)     { /* ... */ return 0; }

int main(void) {
    VCConfig cfg; memset(&cfg, 0, sizeof cfg);
    cfg.enable_aec = cfg.enable_ns = cfg.enable_agc = 1;

    VCEngine* e = vc_engine_create(&cfg);

    VCCallbacks cb; memset(&cb, 0, sizeof cb);
    cb.on_call_state = on_call_state;
    cb.on_call_failed = on_call_failed;
    vc_engine_init(e, &cb);

    VCSignaling sig; memset(&sig, 0, sizeof sig);
    sig.send_offer = send_offer; sig.send_ice = send_ice; sig.send_hangup = send_hangup;
    vc_set_signaling(e, &sig);

    /* 主叫 */
    VCCallHandle call = 0;
    vc_make_call(e, "peer-B", &call);

    /* 被叫侧收到信令时（任意线程喂入）： */
    /* vc_on_incoming_call(e, "peer-A", sdp, &call);  vc_answer(e, call);      */
    /* vc_on_remote_sdp(e, call, answer_sdp);         vc_on_remote_ice(e, call, cand); */

    /* 通话中 */
    VCNetStats st; vc_get_stats(e, call, &st);
    vc_set_mute(e, call, 1);
    vc_hangup(e, call, 0);

    vc_engine_destroy(e);
    return 0;
}
```

链接：库自带 CMake 包导出，标准消费方式：

```bash
# Linux（单配置生成器）
cmake --install build --prefix <SDK前缀>

# Windows（VS 多配置生成器：必须指定 --config，否则会装到 Debug 目录）
cmake --install build --config Release --prefix <SDK前缀>
```

产出 `include/` + `lib/` + `lib/cmake/WebRtcVoice/`。

```cmake
list(APPEND CMAKE_PREFIX_PATH <SDK前缀>)
find_package(WebRtcVoice CONFIG REQUIRED)
target_link_libraries(app PRIVATE WebRtcVoice::WebRtcVoice)
```

动态库 `.so`/`.dll` 已自包含（静态链入 libdatachannel/APM/abseil，运行时仅需系统 `libopus0 libasound2 libssl3`）；静态变体会把私有依赖捆绑进 `lib/vclibs/` 并由 Config 自动补挂。手工链接（Windows `WebRtcVoice.lib`、Linux `-lWebRtcVoice`）亦可。

`build_deps.sh` 的 dist 步骤还会把裸产物（`libWebRtcVoice.so` + `libWebRtcVoice.a` + README）输出到 `dist/lib/linux-x64/`。演示客户端、信令服务器等配套程序为独立项目，不在本树范围。

## API 速览

| 组 | 接口 |
|---|---|
| 生命周期 | `vc_engine_create / init / destroy`、`vc_version`、`vc_error_string` |
| 呼叫控制 | `vc_make_call / vc_answer / vc_hangup / vc_fail_call / vc_set_mute / vc_set_volume` |
| 音频设备自检 | `vc_start_selftest / vc_stop_selftest / vc_get_audio_levels`（麦克风→APM→扬声器，验证设备接入，与通话互斥） |
| 信令注入 | `vc_set_signaling`；连接状态上报 `vc_set_signaling_connected`；喂入 `vc_on_incoming_call / vc_on_remote_sdp / vc_on_remote_ice` |
| 统计诊断 | `vc_get_stats`；回调 `on_network_quality`（2s 周期）、`on_audio_level` |
| 日志 | `vc_set_log_level / vc_set_log_callback / vc_set_log_file` |

规则：返回值 `0` 成功、负值为 `VCError`；回调字符串仅回调期间有效；回调内禁止阻塞或同步调用引擎 API。

## 测试

| 测试 | 覆盖 |
|---|---|
| `smoke` | C ABI、状态迁移、单路拒呼、回调串行、NULL 安全（无音频设备时 SKIP） |
| `net_loopback` | 双引擎回环 ICE+DTLS 建连、统计、挂断闭环（无音频设备时 SKIP） |
| `device` | 平台音频设备环回 + Opus 编解码往返（无音频端点时设备部分 SKIP） |
| `selftest` | 音频设备自检 C API：设备接入、2s 电平查询、自检期间拒呼（无音频设备时 SKIP） |
| `pacing` | 播放节拍：假设备 + 虚拟时钟，断言 2 秒渲染 ≈200 帧（10ms/帧），防泵帧超速（审计 P0 回归） |
| `start_failure` | 设备打开失败必须返回 `VC_ERR_MEDIA_DEVICE_OPEN` 并上报 `VC_DEV_UNAVAILABLE`，不得静默降级 |
| `callback_selfstop` | 回调线程内停止自身不得死锁，随后销毁回调线程对象不得崩溃；队列过载按 1024 上限丢弃（引擎 P1-3/P2-4 回归） |
| `engine_p2` | 无信令拨号拒绝、超长输入拒绝、`vc_set_signaling_connected` 触发 `on_signaling_conn`（引擎 P2 回归） |
| `jitter` | 抖动缓冲：乱序重排、重复丢弃、预缓冲、丢包跳过、16 位序号回绕（审计 P1-1） |
| `rtp_header` | RTP 头完整解析：CSRC/扩展/padding、动态 PT、截断/越界拒绝、RTCP 识别（transport 审计 P1-1） |
| `statemachine` | 6×11=66 组合全迁移（17 合法 + 49 非法）+ 生命周期路径 |

每次改动后必跑 `ctest`（Windows 加 `-C Release`）。

## 已知限制

- `rtt_ms` 取 RTCP RR（约 1s 粒度）；丢包/抖动为接收侧统计（RFC 3550 序号 + 到达间隔），与对端实现存在正常差异
- 仅局域网 host 候选（STUN/TURN 未实现）
- WASAPI 编译/链接/运行已验证；有声卡真机的设备自检（采集/播放/电平）与热插拔/设备切换均已通过
- 自检与通话均使用系统默认输入/输出设备（未提供设备枚举/切换）
- `codec_priority` 当前仅支持 0（Opus）；传 1（G.711）时 `vc_engine_init` 返回 `VC_ERR_NOT_SUPPORTED`
- 信令回调（`send_offer` / `send_answer` / `send_ice` / `send_hangup`）内禁止重入引擎或调用 `vc_engine_destroy`，需在回调返回后由调用方线程销毁
- `vc_engine_destroy` 前必须保证没有其他线程正在调用同一引擎 API（库不做“边用边销毁”保护）
- 日志级别/回调/文件为进程级全局配置；多引擎共享，文件以 `vc_set_log_file(e, NULL)` 关闭
- 未注入可用信令（`send_offer`/`send_answer`）时，`vc_make_call`/`vc_answer` 返回 `VC_ERR_INVALID_STATE`
- 抖动缓冲为自研重排/预缓冲实现（无时间伸缩/自适应深度，待替换 NetEq）

完整待办与优先级见本地 `WebRtcVoice-开发说明.md` §7（该文档不随仓库分发）。

## 文档索引

以下为内部设计文档，本地维护、不随仓库分发；`README.md` 是仓库内唯一的对外说明。

| 文档 | 内容 |
|---|---|
| `WebRtcVoice-V1.md` | 权威设计文档 |
| `WebRtcVoice-开发说明.md` | 实现现状、硬约束、构建细节、关键决策、踩坑记录、待办 |

## License

本项目以 [MIT License](LICENSE) 开源（Copyright © 2026 Jason）。

依赖许可证：libdatachannel 为 MPL-2.0（仅约束其自身文件，本项目静态链接不改变自身 MIT 授权）；nlohmann-json 为 MIT；Opus、webrtc-audio-processing 为 BSD-3-Clause；OpenSSL 为 Apache-2.0；ALSA 为 LGPL-2.1（本库仅动态链接调用）。分发时保留本 LICENSE 及各依赖的版权与许可声明即可。
