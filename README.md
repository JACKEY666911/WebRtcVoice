# WebRtcVoice

跨平台（Windows / Linux）**1v1 语音通话库**：基于 WebRTC 标准链路（ICE / DTLS-SRTP / RTP）与 Opus 编解码，集成 WebRTC APM 音频处理（回声消除 / 降噪 / 自动增益），对外暴露**纯 C ABI**，信令完全无关（由宿主注入）。

```
状态：MVP 完成 · ABI 已冻结（只增不改）· 构建：CMake ≥ 3.20
Linux：ctest 11/11 历史基线（新增 resampler 用例待复跑）
Windows：ctest 12/12（VS2022 Release；有声卡真机设备自检、热插拔通过；无声卡环境 device/selftest/smoke/net_loopback 自动 SKIP）
库版本：0.1.1（vc_version() 返回该值）· 字符串一律 UTF-8
```

本文同时面向**使用者**和**维护者**：前半部分讲接入与接口，后半部分讲架构、构建、测试与维护约定。

## 目录

- [1. 能力与边界](#1-能力与边界)
- [2. 快速开始](#2-快速开始)
- [3. 五分钟跑通](#3-五分钟跑通)
- [4. 核心概念](#4-核心概念)
- [5. 接口参考](#5-接口参考)
- [6. 典型流程](#6-典型流程)
- [7. 错误码总表](#7-错误码总表)
- [8. 架构与实现](#8-架构与实现)
- [9. 测试](#9-测试)
- [10. 常见问题](#10-常见问题)
- [11. 调试建议](#11-调试建议)
- [12. 版本与兼容](#12-版本与兼容)
- [13. 维护者须知](#13-维护者须知)
- [附录 A：枚举值](#附录-a枚举值)
- [License](#license)

---

## 1. 能力与边界

### 1.1 能力

| 能力 | 说明 |
|---|---|
| 1v1 语音通话 | ICE + DTLS-SRTP + RTP，Opus 编解码，PT 按 SDP 协商（默认 111） |
| 音频处理 | 采集 → APM（AEC 回声消除 / NS 降噪 / AGC 自动增益）→ Opus → RTP；接收侧解码、抖动缓冲、音量控制、播放 |
| 音频设备适配 | 支持端点原生 16k/32k/48k 采样率，采集/播放边界自动重采样；内部统一 48k/单声道/10ms |
| 信令无关 | 库不定义信令协议，也不连接信令服务器；宿主通过 4 个发送回调 + 3 个喂入接口完成对接 |
| 单路通话 | 同一引擎同一时间只允许一路通话 |
| 音频设备自检 | 麦克风 → APM → 扬声器本地环回，用于通话前验证设备，不经网络与编解码 |
| 统计与诊断 | RTT、丢包率、抖动、码率、MOS、本地/远端音量、ICE 子状态、设备事件、进程级日志 |

工程特性：

- **标准 WebRTC 传输**：libdatachannel v0.25.0，ICE + DTLS-SRTP + RTP（Opus，PT 按 SDP 协商，默认 111，RFC 7587）。
- **10ms 处理帧 / 20ms 包**：音频线程无锁、无分配、无日志（SPSC 队列与网络线程交换数据）。
- **健壮性**：呼叫/ICE 超时、断线 ICE restart、设备热插拔与默认设备切换自动恢复（2s 重试）、信令断线指数退避重连（1s→30s）。
- **依赖强制、零 stub**：任一外部依赖缺失在 CMake 配置期直接报错，不存在静默降级。

### 1.2 不提供的能力

- 多人会议、视频、屏幕共享、录音/文件落盘。
- 音频设备枚举与手动切换（固定使用系统默认输入/输出设备）。
- 信令协议、信令服务器、账号体系（由宿主实现）。
- 内置 NAT 穿透服务器（STUN/TURN 地址需宿主配置，留空即 host 直连）。
- 自适应抖动缓冲 / 时间伸缩（当前为重排 + 预缓冲实现）。
- 解码侧 FEC/NACK 恢复（当前丢包走 PLC 补偿）。

### 1.3 已知限制

- 单路：通话进行中再次 `vc_make_call` 返回 `VC_ERR_ALREADY_EXISTS`，收到新来电返回 `VC_ERR_SIG_BUSY`。
- 仅 Opus：`VCConfig.codec_priority` 必须为 0，传其他值 `vc_engine_init` 返回 `VC_ERR_NOT_SUPPORTED`。
- 内部音频处理固定 48k/单声道/10ms；设备端 16k/32k/48k 自动转换，44.1k 端点暂不支持。
- `rtt_ms` 来自 RTCP RR，约 1 秒粒度；统计回调约 2 秒一次。
- 设备相关接口固定使用系统默认端点，设备热插拔/默认设备切换由库自动恢复（约 2 秒重试）。
- NAT 穿透需在 `VCConfig` 中自行配置 STUN/TURN 地址；留空走局域网 host 直连。
- 信令回调（`send_offer` / `send_answer` / `send_ice` / `send_hangup`）内禁止重入引擎或调用 `vc_engine_destroy`，需在回调返回后由调用方线程销毁。
- `vc_engine_destroy` 前必须保证没有其他线程正在调用同一引擎 API（库不做“边用边销毁”保护）。
- 日志级别/回调/文件为进程级全局配置；多引擎共享，文件以 `vc_set_log_file(e, NULL)` 关闭。
- 未注入可用信令（`send_offer`/`send_answer`）时，`vc_make_call`/`vc_answer` 返回 `VC_ERR_INVALID_STATE`。
- 抖动缓冲为自研重排/预缓冲实现（无时间伸缩/自适应深度，待替换 NetEq）。

---

## 2. 快速开始

### 2.1 产物与运行时依赖

| 产物 | 用途 |
|---|---|
| `include/webrtc_voice.h` | 唯一需要包含的头文件 |
| `libWebRtcVoice.so`（Linux）/ `WebRtcVoice.dll` + `WebRtcVoice.lib`（Windows） | 动态库方式 |
| `libWebRtcVoice.a` / `WebRtcVoice.lib` | 静态库方式（使用方需定义 `WEBRTC_VOICE_STATIC`） |
| `lib/cmake/WebRtcVoice/` | CMake 包配置，推荐使用 |

| 平台 | 运行期依赖 |
|---|---|
| Linux | 系统库 `libopus0`、`libasound2`、`libssl3`（动态库已静态链入 libdatachannel/APM） |
| Windows | 无额外运行时；使用 `/MD` 运行时（Release 构建） |

### 2.2 CMake 集成（推荐）

```cmake
list(APPEND CMAKE_PREFIX_PATH "<SDK前缀>")
find_package(WebRtcVoice CONFIG REQUIRED)
target_link_libraries(your_app PRIVATE WebRtcVoice::WebRtcVoice)
```

安装 SDK：

```bash
# Linux（单配置生成器）
cmake --install build --prefix <SDK前缀>
# Windows（VS 多配置生成器必须带 --config，否则会装进 Debug 目录）
cmake --install build --config Release --prefix <SDK前缀>
```

产出 `include/` + `lib/` + `lib/cmake/WebRtcVoice/`。

### 2.3 手工链接

- Linux：`-lWebRtcVoice`，并把 SDK 的 `include/` 加入头文件路径。
- Windows：链接 `WebRtcVoice.lib`，运行期把 `WebRtcVoice.dll` 放到可执行文件同目录或 PATH。
- 静态库：额外定义 `WEBRTC_VOICE_STATIC`（此时 `VC_API` 为空，不产生导入导出符号）。

动态库 `.so`/`.dll` 已自包含（静态链入 libdatachannel/APM/abseil，运行时仅需系统 `libopus0 libasound2 libssl3`）；静态变体会把私有依赖捆绑进 `lib/vclibs/`，并导出 `WebRtcVoiceConfig.cmake` 自动补挂 `libm`、C++ 运行时与依赖库，使用方无需手动列举。

演示客户端、信令服务器等配套程序为独立项目，不在本树范围。

### 2.4 从源码构建

从源码构建分三步：**装工具链 → 跑引导脚本 → 验证**。依赖源码包不随仓库提供，引导脚本按 `third_party/deps.lock.json` 自动获取并校验 SHA256。

**第 1 步：安装工具链**

Linux（Debian / Ubuntu）：

```bash
sudo apt install -y build-essential cmake git python3-pip \
                    libssl-dev libasound2-dev libopus-dev
pip3 install --user meson ninja    # meson 需 >= 0.63（Ubuntu 22.04 apt 版偏旧）
```

Windows：

| 组件 | 说明 |
|---|---|
| Visual Studio 2022 | 勾选“使用 C++ 的桌面开发” |
| CMake ≥ 3.20 | 安装时加入 PATH |
| git | 获取 libdatachannel 子模块 |
| Python 3 + pip | `pip install meson ninja`（meson ≥ 0.63） |
| Strawberry Perl | **源码构建 OpenSSL 必需** |

**第 2 步：跑引导脚本**

```bash
# Linux
bash build_deps.sh all
```

```powershell
# Windows
powershell -ExecutionPolicy Bypass -File bootstrap_deps.ps1 -Step all
```

脚本幂等，依次完成：获取并校验依赖 → 编译 libdatachannel / APM / Opus（/ OpenSSL）→ 编译主工程 → 跑 ctest；任一步产物已存在则跳过。

**第 3 步：验证**

```bash
ctest --test-dir build --output-on-failure
```

期望 **12/12 通过**（smoke / engine_p2 / net_loopback / device / selftest / pacing / start_failure / callback_selfstop / jitter / resampler / rtp_header / statemachine），Windows 加 `-C Release`。无音频设备时 `device` / `selftest` / `smoke` / `net_loopback` 自动 SKIP（仍计为通过）；其余为纯软件测试，不依赖硬件。库产物在 `build/`；`bash build_deps.sh dist` 另出 `dist/lib/linux-x64/`。

**手工构建（依赖已就绪时）**

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

Windows 构建要点：APM 必须 `-Dcpp_std=c++20`；CRT 全线 `/MD`；libdatachannel 锁定 v0.25.0 源码构建。

**静态库变体**

`-DWEBRTCVOICE_BUILD_SHARED=OFF`（使用方同时定义 `WEBRTC_VOICE_STATIC`）。私有依赖（libdatachannel / APM / abseil / Opus）以静态归档装入 `lib/vclibs/`，导出的 `WebRtcVoiceConfig.cmake` 会自动补挂依赖。

**完全离线构建**

把 `third_party/deps.lock.json` 列出的源码包（含 `libdatachannel-0.25.0-full.tar.gz`，已内置 deps 子模块）放入 `third_party/` 或 `$WEBRTCVOICE_DEPS_CACHE` 目录后执行脚本，全程不联网。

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

---

## 3. 五分钟跑通

### 3.1 调用顺序

```
vc_engine_create
      ↓
vc_engine_init（注册回调）
      ↓
vc_set_signaling（注入发送回调，主叫需 send_offer，被叫需 send_answer）
      ↓
主叫：vc_make_call                    被叫：收到远端 offer → vc_on_incoming_call
      ↓                                       ↓
send_offer 发往对端                     on_incoming_call 通知 UI → vc_answer
      ↓                                       ↓
收到 answer → vc_on_remote_sdp         send_answer 发往对端
      ↓                                       ↓
双向：vc_on_remote_ice 喂入对端 ICE 候选
      ↓
on_call_state(CONNECTED) 开始通话
      ↓
vc_hangup / 对端挂断 / 失败 → on_call_state(CLOSED) → on_call_state(IDLE)
      ↓
vc_engine_destroy
```

### 3.2 最小可编译示例

```c
#include "webrtc_voice.h"
#include <stdio.h>
#include <string.h>

/* ---------- 引擎回调：全部在库的回调线程上串行执行 ---------- */

static void OnCallState(VCCallHandle call, int state, void* ud) {
    (void)ud;
    printf("call=%u state=%d\n", (unsigned)call, state);
    /* VC_STATE_CONNECTED 表示可以通话；VC_STATE_IDLE 表示可以发起下一次呼叫 */
}

static VCCallHandle g_pending_call = 0;

static void OnIncomingCall(VCCallHandle call, const char* peer_id, void* ud) {
    (void)ud;
    printf("incoming call=%u from=%s\n", (unsigned)call, peer_id);
    /* 回调内不要阻塞或调用引擎 API；记录句柄，交给 UI/主线程处理。
       UI 用户点击接听后，由主线程调用 vc_answer(e, g_pending_call)。 */
    g_pending_call = call;
}

static void OnCallFailed(VCCallHandle call, int errcode, void* ud) {
    (void)ud;
    printf("call=%u failed: %s\n", (unsigned)call, vc_error_string(errcode));
}

/* ---------- 信令发送：由宿主通过自己的通道（WebSocket/HTTP/自定义）实现 ---------- */

static int SendOffer(const char* peer, const char* sdp, void* ud) {
    (void)ud;
    /* 例如：把 {type:"offer", to:peer, sdp:sdp} 发给信令服务器 */
    printf("send offer to %s, %zu bytes\n", peer, strlen(sdp));
    return 0; /* 返回 0 表示发送成功；非 0 会让本次呼叫以 VC_ERR_SIG_SEND 结束 */
}

static int SendAnswer(const char* peer, const char* sdp, void* ud) {
    (void)ud;
    printf("send answer to %s, %zu bytes\n", peer, strlen(sdp));
    return 0;
}

static int SendIce(const char* peer, const char* cand, void* ud) {
    (void)ud;
    printf("send ice to %s: %s\n", peer, cand);
    return 0; /* 失败只记日志，不会中断通话 */
}

static int SendHangup(const char* peer, int reason, void* ud) {
    (void)ud;
    printf("send hangup to %s, reason=%d\n", peer, reason);
    return 0;
}

/* ---------- 启动 ---------- */

static VCEngine* StartEngine(void) {
    VCConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.enable_aec = 1;
    cfg.enable_ns = 1;
    cfg.enable_agc = 1;
    /* 需要公网穿透时填写；留空即局域网 host 直连 */
    /* cfg.stun_url = "stun:stun.example.com:3478"; */
    /* cfg.turn_url = "turn:turn.example.com:3478"; cfg.turn_user = "..."; cfg.turn_pass = "..."; */

    VCEngine* e = vc_engine_create(&cfg); /* 失败返回 NULL */
    if (e == NULL) return NULL;

    VCCallbacks cb;
    memset(&cb, 0, sizeof(cb));
    cb.on_call_state = OnCallState;
    cb.on_incoming_call = OnIncomingCall;
    cb.on_call_failed = OnCallFailed;
    cb.user_data = e; /* 回调里需要引擎句柄时可这样传 */

    if (vc_engine_init(e, &cb) != VC_OK) {
        vc_engine_destroy(e);
        return NULL;
    }

    VCSignaling sig;
    memset(&sig, 0, sizeof(sig));
    sig.send_offer = SendOffer;
    sig.send_answer = SendAnswer;
    sig.send_ice = SendIce;
    sig.send_hangup = SendHangup;
    vc_set_signaling(e, &sig);

    return e;
}

/* ---------- 主叫 ---------- */

static void CallerDial(VCEngine* e, const char* peer) {
    VCCallHandle call = 0;
    int rc = vc_make_call(e, peer, &call);
    if (rc != VC_OK) {
        printf("make_call failed: %s\n", vc_error_string(rc));
        return;
    }
    /* 之后等待信令通道送回 answer / ICE，分别调用：
       vc_on_remote_sdp(e, call, answer_sdp);
       vc_on_remote_ice(e, call, candidate);
       连接建立后收到 on_call_state(CONNECTED)。 */
}

/* ---------- 被叫：信令通道收到 offer 时调用 ---------- */

static void CalleeOnOffer(VCEngine* e, const char* peer, const char* offer_sdp) {
    VCCallHandle call = 0;
    int rc = vc_on_incoming_call(e, peer, offer_sdp, &call);
    if (rc != VC_OK) {
        /* 例如忙线：通知对端 busy */
        printf("reject incoming: %s\n", vc_error_string(rc));
        return;
    }
    /* on_incoming_call 回调会被触发；用户接听时调用 vc_answer(e, call) */
}

int main(void) {
    VCEngine* e = StartEngine();
    if (e == NULL) return 1;

    CallerDial(e, "peer-B");
    /* 事件循环 / 等待用户操作 ... */

    vc_engine_destroy(e);
    return 0;
}
```

更完整的端到端参考（双引擎、真实 SDP 交换）见 `tests/smoke_test.c` 与 `tests/net_loopback_test.c`。

---

## 4. 核心概念

### 4.1 引擎生命周期

```c
VCEngine* e = vc_engine_create(&cfg);   /* 失败返回 NULL */
vc_engine_init(e, &callbacks);          /* 同一引擎重复 init 返回 VC_ERR_INVALID_STATE */
/* ... 使用 ... */
vc_engine_destroy(e);                   /* 传 NULL 安全；销毁后不再触发任何回调 */
```

- `vc_engine_create(NULL)` 合法，表示使用全部默认配置。
- 销毁前必须保证**没有其他线程正在调用同一引擎的 API，也没有正在执行的回调**；库不做“边用边销毁”保护。
- 不要在回调内调用 `vc_engine_destroy`。
- 一个进程可以有多个引擎（例如被叫自测场景），但日志配置是进程级全局的。

### 4.2 单路通话

同一引擎同一时间只有一路通话。通话状态非 `IDLE` 时：

- `vc_make_call` 返回 `VC_ERR_ALREADY_EXISTS`。
- `vc_on_incoming_call` 返回 `VC_ERR_SIG_BUSY`。
- 想发起第二路必须先 `vc_hangup`，并等到 `on_call_state(IDLE)`。

### 4.3 信令是宿主的事

库只负责媒体与状态机，信令由宿主完成。对接只有两组接口：

**发送侧**：通过 `VCSignaling` 注入 4 个回调。

| 回调 | 何时触发 | 宿主应做什么 | 返回值影响 |
|---|---|---|---|
| `send_offer(peer, sdp, ud)` | 主叫 `vc_make_call` 产生 offer 后 | 把 SDP 发给 `peer` | 非 0 → 呼叫失败并返回 `VC_ERR_SIG_SEND` |
| `send_answer(peer, sdp, ud)` | 被叫 `vc_answer` 产生 answer 后 | 把 SDP 发给 `peer` | 非 0 → 通话失败并返回 `VC_ERR_SIG_SEND` |
| `send_ice(peer, cand, ud)` | 本端产生 ICE 候选时 | 把候选发给 `peer` | 非 0 仅记警告，不中断通话 |
| `send_hangup(peer, reason, ud)` | 本端挂断时 | 把挂断原因发给 `peer` | 返回值被忽略 |

注意：

- 这些回调可能在**调用 API 的线程**或**库的回调线程**上被调用，必须线程安全、快速返回。
- 回调内**禁止重入引擎 API**（例如在 `send_offer` 里再调 `vc_make_call`）。
- `peer` 就是调用 `vc_make_call` / `vc_on_incoming_call` 时传入的 `peer_id`，引擎原样回传，宿主可用它路由。

**接收侧**：把对端信令喂回引擎。

| 接口 | 使用场景 |
|---|---|
| `vc_on_incoming_call(e, peer, sdp, &call)` | 被叫收到 offer |
| `vc_on_remote_sdp(e, call, sdp)` | 主叫收到 answer；通话中收到重协商 offer/answer |
| `vc_on_remote_ice(e, call, candidate)` | 收到对端 ICE 候选（可能在 answer 之前到达，库会暂存） |

ICE 候选的到达顺序不保证：先于 offer/answer 到达的候选会被暂存，连接对象就绪后自动补挂。

仓库内的 WebSocket + JSON 参考适配器（`signaling/signaling_iface.h`、`signaling/signaling_adapter_ws.cpp`）演示了如何把“信令通道”接到 `vc_on_*` 系列接口；它不是对外 C ABI，宿主可以按自己的协议自行实现。

### 4.4 回调线程模型

所有 `VCCallbacks` 回调都在**同一条回调线程上串行执行**，不会重入、不会并发。规则：

1. 回调内禁止阻塞（不要做同步网络请求、等待锁、`sleep`）。
2. 回调内禁止调用会阻塞的引擎 API；需要挂断等操作时，投递到自己的线程再调用。
3. 回调参数中的字符串（如 `peer_id`）和 `VCNetStats*` **只在本次回调期间有效**，需要保留请自行拷贝。
4. 回调队列有上限（1024）；宿主长期阻塞回调会导致新事件被丢弃。

### 4.5 状态机

状态值：

| 值 | 状态 | 含义 |
|---|---|---|
| 0 | `VC_STATE_IDLE` | 空闲，可发起/接入通话 |
| 1 | `VC_STATE_CALLING` | 主叫已发出 offer，等待 answer |
| 2 | `VC_STATE_RINGING` | 被叫已收到来电，等待接听 |
| 3 | `VC_STATE_CONNECTING` | SDP 已交换，ICE/DTLS 建立中 |
| 4 | `VC_STATE_CONNECTED` | 通话中 |
| 5 | `VC_STATE_CLOSED` | 已结束，随后自动回到 `IDLE` |

迁移表：

| 当前状态 | 事件 | 新状态 |
|---|---|---|
| IDLE | 本端发起呼叫 | CALLING |
| IDLE | 收到来电 | RINGING |
| CALLING | 收到远端 answer | CONNECTING |
| RINGING | 本端接听 | CONNECTING |
| CONNECTING | ICE + DTLS 建立 | CONNECTED |
| CALLING / RINGING / CONNECTING / CONNECTED | 任一方挂断 | CLOSED |
| RINGING | 拒接 / 占线 | CLOSED |
| CALLING / RINGING | 响铃超时 | CLOSED |
| CALLING / RINGING / CONNECTING / CONNECTED | 失败（ICE/DTLS/媒体等） | CLOSED |
| CLOSED | 自动复位 | IDLE |

结束顺序：失败时先 `on_call_failed`，再 `on_call_state(CLOSED)`，最后 `on_call_state(IDLE)`；正常挂断则是 `CLOSED` → `IDLE`。`CLOSED` 和 `IDLE` 携带同一个通话句柄，`IDLE` 到达后可以发起下一次呼叫。

---

## 5. 接口参考

接口分组速览：

| 组 | 接口 |
|---|---|
| 生命周期 | `vc_engine_create / init / destroy`、`vc_version`、`vc_error_string` |
| 呼叫控制 | `vc_make_call / vc_answer / vc_hangup / vc_fail_call / vc_set_mute / vc_set_volume` |
| 音频设备自检 | `vc_start_selftest / vc_stop_selftest / vc_get_audio_levels` |
| 信令注入 | `vc_set_signaling`；连接状态 `vc_set_signaling_connected`；喂入 `vc_on_incoming_call / vc_on_remote_sdp / vc_on_remote_ice` |
| 统计诊断 | `vc_get_stats`；回调 `on_network_quality`（2s 周期）、`on_audio_level` |
| 日志 | `vc_set_log_level / vc_set_log_callback / vc_set_log_file` |

规则：返回值 `0` 成功、负值为 `VCError`；回调字符串仅回调期间有效；回调内禁止阻塞或同步调用引擎 API。

### 5.1 配置 `VCConfig`

| 字段 | 说明 | 默认 |
|---|---|---|
| `stun_url` | STUN 服务器，如 `"stun:host:3478"`；留空走 host 直连 | 空 |
| `turn_url` | TURN 服务器，如 `"turn:host:3478"`；留空不启用 | 空 |
| `turn_user` / `turn_pass` | TURN 用户名/密码 | 空 |
| `codec_priority` | 编解码优先级；当前仅支持 0（Opus） | 0 |
| `enable_aec` | 回声消除 | 0（关闭） |
| `enable_ns` | 噪声抑制 | 0（关闭） |
| `enable_agc` | 自动增益 | 0（关闭） |
| `ring_timeout_ms` | 响铃超时；≤0 用默认值 | 30000 |
| `ice_timeout_ms` | ICE 建连超时；≤0 用默认值 | 15000 |
| `reserved[8]` | ABI 预留，必须置 0 | 0 |

字符串指针由库内部深拷贝，`vc_engine_create` 返回后即可释放。

### 5.2 回调 `VCCallbacks`

| 回调 | 触发时机 | 参数说明 |
|---|---|---|
| `on_call_state(call, state, ud)` | 每次状态迁移 | `state` 为 `VCCallState` |
| `on_incoming_call(call, peer_id, ud)` | 被叫收到来电 | `peer_id` 仅回调期间有效；尚未接听 |
| `on_call_failed(call, errcode, ud)` | 通话失败 | `errcode` 为 `VCError`；随后会收到 `CLOSED` |
| `on_ice_state(call, ice_state, ud)` | ICE 子状态变化 | `VCIceState`，独立于通话状态上报 |
| `on_signaling_conn(connected, ud)` | 宿主调用 `vc_set_signaling_connected` 后 | 1=已连接，0=已断开 |
| `on_audio_level(call, local, remote, ud)` | 通话中约每 2 秒 | 音量 0-9 |
| `on_network_quality(call, stats, ud)` | 通话中约每 2 秒 | `VCNetStats*` 仅回调期间有效 |
| `on_audio_device(event, ud)` | 设备丢失/切换/恢复/不可用 | `VCAudioDeviceEvent` |

`ud` 为 `VCCallbacks.user_data` 原样回传。不需要的回调可以置 `NULL`。

`VCNetStats` 字段：

| 字段 | 含义 |
|---|---|
| `rtt_ms` | 往返时延（RTCP RR，约 1 秒粒度） |
| `packet_loss` | 接收侧丢包率 0~1 |
| `jitter_ms` | 接收侧抖动 |
| `bitrate_kbps` | 当前发送码率 |
| `mos` | 估计 MOS 1~5 |
| `audio_level_local` / `audio_level_remote` | 本地/远端音量 0-9 |

### 5.3 生命周期与信息

| 接口 | 说明 | 常见错误 |
|---|---|---|
| `vc_engine_create(cfg)` | 创建引擎；`cfg` 可为 `NULL` | 返回 `NULL` 表示内存分配失败 |
| `vc_engine_init(e, cb)` | 初始化并注册回调；`cb` 不能为 `NULL` | `VC_ERR_INVALID_ARG`、`VC_ERR_INVALID_STATE`（重复 init）、`VC_ERR_NOT_SUPPORTED`（codec_priority 非 0） |
| `vc_engine_destroy(e)` | 停止线程并释放；`NULL` 安全 | 无返回值 |
| `vc_version()` | 返回版本字符串，如 `"0.1.1"` | — |
| `vc_error_string(code)` | 错误码转中文描述 | 未知码返回“未知错误” |

### 5.4 呼叫控制

| 接口 | 说明 | 主要错误 |
|---|---|---|
| `vc_make_call(e, peer_id, &call)` | 主叫发起呼叫；同步调用 `send_offer` | `VC_ERR_INVALID_ARG`（空指针/peer 超过 256 字节）、`VC_ERR_NOT_INITIALIZED`、`VC_ERR_ALREADY_EXISTS`、`VC_ERR_INVALID_STATE`（未注入 `send_offer`/自检中）、`VC_ERR_SIG_SEND`、传输或 offer 生成错误 |
| `vc_answer(e, call)` | 被叫接听；启动媒体链路并同步调用 `send_answer` | `VC_ERR_INVALID_ARG`（句柄不匹配）、`VC_ERR_INVALID_STATE`（非 ringing/无传输/未注入 `send_answer`）、`VC_ERR_SIG_SEND`、`VC_ERR_MEDIA_*`（设备或编解码失败） |
| `vc_hangup(e, call, reason)` | 挂断；`reason` 原样传给 `send_hangup` | `VC_ERR_NOT_INITIALIZED`、`VC_ERR_INVALID_STATE`（已空闲）、`VC_ERR_INVALID_ARG`（句柄不匹配） |
| `vc_fail_call(e, call, reason)` | 本端判定失败：**不发送 hangup**，直接 `on_call_failed(reason)` → `CLOSED` → `IDLE` | `VC_ERR_INVALID_STATE`、`VC_ERR_INVALID_ARG` |
| `vc_set_mute(e, call, mute)` | 麦克风静音；`mute` 非 0 即静音 | `VC_ERR_INVALID_ARG`（无通话/句柄不匹配） |
| `vc_set_volume(e, level)` | 播放音量 0-100，全局生效 | `VC_ERR_INVALID_ARG`（越界）、`VC_ERR_NOT_INITIALIZED` |

`vc_fail_call` 的典型用途：信令层收到对端 `busy` / `reject` 时，把错误码透传给上层 UI，而不是伪装成正常挂断。

### 5.5 信令注入与喂入

| 接口 | 说明 |
|---|---|
| `vc_set_signaling(e, &sig)` | 注入发送回调；结构体内容会被拷贝。主叫至少要有 `send_offer`，被叫至少要有 `send_answer` |
| `vc_set_signaling_connected(e, connected)` | 上报与信令服务器的连接状态，触发 `on_signaling_conn`；由宿主的信令层调用 |
| `vc_on_incoming_call(e, peer, sdp, &call)` | 被叫喂入 offer；成功后 `on_incoming_call` 回调触发。`out` 可为 `NULL` |
| `vc_on_remote_sdp(e, call, sdp)` | 主叫喂入 answer；通话中用于重协商 |
| `vc_on_remote_ice(e, call, candidate)` | 喂入对端 ICE 候选 |

输入限制：

| 字段 | 上限 | 超限结果 |
|---|---|---|
| `peer_id` | 256 字节 | `VC_ERR_INVALID_ARG` |
| SDP | 256 KiB | `VC_ERR_INVALID_ARG` |
| ICE 候选 | 4 KiB | `VC_ERR_INVALID_ARG` |

### 5.6 统计查询

```c
VCNetStats st;
if (vc_get_stats(e, call, &st) == VC_OK) {
    printf("rtt=%dms loss=%.2f%% jitter=%dms bitrate=%dkbps\n",
           st.rtt_ms, st.packet_loss * 100, st.jitter_ms, st.bitrate_kbps);
}
```

- 需要传入当前通话句柄；句柄不匹配返回 `VC_ERR_INVALID_ARG`。
- 传输尚未就绪时传输类字段为 0，音量字段仍会填充，函数返回 `VC_OK`。

### 5.7 音频设备自检

用于通话前验证麦克风与扬声器，链路为“采集 → APM → 播放”，**不经编码、RTP 和网络**。

```c
int rc = vc_start_selftest(e, /*enable_ns=*/1, /*enable_agc=*/1);
if (rc == VC_OK) {
    for (int i = 0; i < 10; ++i) {
        int cap = 0, ren = 0;
        vc_get_audio_levels(e, &cap, &ren); /* 建议约 200ms 轮询 */
        printf("capture=%d render=%d\n", cap, ren);
    }
    vc_stop_selftest(e); /* 幂等 */
}
```

- 自检强制关闭 AEC（否则扬声器声音会被当成回声消除）。
- 与通话互斥：通话中启动自检返回 `VC_ERR_INVALID_STATE`；自检中拨号/接听同样被拒。
- 设备打开失败返回 `VC_ERR_MEDIA_DEVICE_OPEN`。
- 未在自检时查询电平返回 `VC_ERR_INVALID_STATE`。
- `vc_get_audio_levels` 的两个输出指针可传 `NULL` 忽略其中一个，但不能同时为 `NULL`。

### 5.8 日志

日志配置是**进程级全局单例**，多个引擎共享同一套配置；接口的引擎句柄参数仅用于保持签名一致。

| 接口 | 说明 |
|---|---|
| `vc_set_log_level(e, level)` | 级别：0 VERBOSE、1 DEBUG、2 INFO、3 WARN、4 ERROR、5 NONE |
| `vc_set_log_callback(e, cb, ud)` | 自定义日志回调；`cb=NULL` 取消 |
| `vc_set_log_file(e, path)` | 日志落盘；`path=NULL` 关闭文件 |

`VCLogCallback(level, msg, ud)` 在锁外调用并带重入保护。日志中不会打印 token、密钥等敏感信息。

---

## 6. 典型流程

### 6.1 主叫

1. `vc_make_call(e, "peer-B", &call)` → 状态 `CALLING`，引擎调用 `send_offer`。
2. 对端 answer 经宿主信令通道到达 → `vc_on_remote_sdp(e, call, answer_sdp)` → 状态 `CONNECTING`。
3. 双方 ICE 候选经 `send_ice` 发出、`vc_on_remote_ice` 喂入。
4. ICE + DTLS 建立 → `on_ice_state(VC_ICE_CONNECTED/COMPLETED)` → `on_call_state(CONNECTED)`。

### 6.2 被叫

1. 对端 offer 经宿主信令通道到达 → `vc_on_incoming_call(e, "peer-A", offer_sdp, &call)` → 状态 `RINGING`，触发 `on_incoming_call`。
2. 用户接听 → `vc_answer(e, call)` → 状态 `CONNECTING`，引擎调用 `send_answer`。
3. 后续 ICE 与主叫相同。
4. 用户拒接则调用 `vc_hangup`（或由宿主回 busy 后 `vc_fail_call`）。

### 6.3 超时与失败

| 场景 | 结果 |
|---|---|
| 主叫/被叫响铃超过 `ring_timeout_ms` | `on_call_failed(VC_ERR_SIG_NO_ANSWER)` → `CLOSED` → `IDLE` |
| 进入 `CONNECTING` 后 ICE 超过 `ice_timeout_ms` | `on_call_failed(VC_ERR_NET_ICE_FAILED)` |
| ICE 子状态变为 `VC_ICE_FAILED` | 同上，统一失败清理 |
| 通话中断线 | 先自动尝试 ICE restart；恢复失败按 `VC_ERR_NET_DISCONNECTED` 结束 |
| 接听/收到 answer 时媒体启动失败 | `on_call_failed(VC_ERR_MEDIA_*)`，并向对端发送 hangup |

### 6.4 设备事件

| 事件 | 含义 | 建议处理 |
|---|---|---|
| `VC_DEV_UNAVAILABLE` | 无可用音频设备（通话会以 `VC_ERR_MEDIA_DEVICE_OPEN` 失败） | 提示用户检查设备 |
| `VC_DEV_CAPTURE_LOST` / `VC_DEV_RENDER_LOST` | 采集/播放设备丢失 | 提示并等待自动恢复 |
| `VC_DEV_SWITCHED` | 系统默认设备切换 | 库会自动重开设备 |
| `VC_DEV_RECOVERED` | 设备恢复 | 恢复正常 UI 状态 |

---

## 7. 错误码总表

所有返回 `int` 的接口：`0` 成功，负值为 `VCError`。`vc_error_string()` 返回中文描述。

### 7.1 通用（-1 ~ -99）

| 数值 | 枚举 | 描述 | 典型原因与处理 |
|---|---|---|---|
| 0 | `VC_OK` | 成功 | — |
| -1 | `VC_ERR_INVALID_ARG` | 参数非法 | 空指针、句柄不匹配、字符串超限、音量越界；检查参数 |
| -2 | `VC_ERR_INVALID_STATE` | 当前状态不允许该调用 | 未注入信令就拨号、状态不是 ringing 就接听、自检与通话互斥；按状态机顺序调用 |
| -3 | `VC_ERR_NOT_INITIALIZED` | 引擎未初始化 | 先 `vc_engine_init` |
| -4 | `VC_ERR_ALREADY_EXISTS` | 已有通话 | 单路约束；先挂断并等待 `IDLE` |
| -5 | `VC_ERR_NO_MEMORY` | 内存不足 | 降低并发/检查系统内存 |
| -6 | `VC_ERR_INTERNAL` | 内部错误 | C ABI 边界捕获到异常；收集日志反馈 |
| -7 | `VC_ERR_NOT_SUPPORTED` | 功能不支持 | `codec_priority` 非 0；改为 0（Opus） |
| -8 | `VC_ERR_TIMEOUT` | 通用超时 | 保留错误码，具体超时通常映射为 -106 / -300 |

### 7.2 信令（-100 ~ -199）

以下错误码通常由宿主的信令层或库内参考适配器产生，再经由 `on_call_failed` 透传给上层。

| 数值 | 枚举 | 描述 | 典型原因与处理 |
|---|---|---|---|
| -100 | `VC_ERR_SIG_CONNECT` | 连接信令服务器失败 | 宿主信令层连接失败；检查 URL/网络/服务端 |
| -101 | `VC_ERR_SIG_AUTH` | 登录/鉴权失败 | token 过期或账号无权限；重新登录 |
| -102 | `VC_ERR_SIG_SEND` | 信令发送失败 | `send_offer`/`send_answer` 返回非 0；检查发送通道 |
| -103 | `VC_ERR_SIG_PEER_OFFLINE` | 对端离线 | 提示用户对方不在线 |
| -104 | `VC_ERR_SIG_REJECTED` | 对端拒接 | 提示被拒；通常配合 `vc_fail_call` |
| -105 | `VC_ERR_SIG_BUSY` | 对端占线 | 本端通话中收到新来电也会同步返回该码 |
| -106 | `VC_ERR_SIG_NO_ANSWER` | 呼叫无应答超时 | 响铃超时；可让用户重拨 |

### 7.3 媒体（-200 ~ -299）

| 数值 | 枚举 | 描述 | 典型原因与处理 |
|---|---|---|---|
| -200 | `VC_ERR_MEDIA_CODEC` | 编解码器初始化失败 | Opus 初始化失败；检查依赖与资源 |
| -201 | `VC_ERR_MEDIA_DEVICE_OPEN` | 音频设备打开失败 | 无麦克风/扬声器、被独占、权限不足；同时会收到 `VC_DEV_UNAVAILABLE` |
| -202 | `VC_ERR_MEDIA_DEVICE_LOST` | 音频设备丢失/拔出 | 设备热插拔；等待自动恢复或提示用户 |
| -203 | `VC_ERR_MEDIA_APM` | APM 初始化失败 | 音频处理模块初始化失败；检查依赖 |

### 7.4 网络（-300 ~ -399）

| 数值 | 枚举 | 描述 | 典型原因与处理 |
|---|---|---|---|
| -300 | `VC_ERR_NET_ICE_FAILED` | ICE 连接失败 | 网络不可达/候选不足；检查 STUN/TURN 与防火墙 |
| -301 | `VC_ERR_NET_DTLS_FAILED` | DTLS 握手失败 | 证书/指纹协商异常；检查两端实现 |
| -302 | `VC_ERR_NET_SRTP` | SRTP 错误 | 密钥或加密协商异常 |
| -303 | `VC_ERR_NET_DISCONNECTED` | 通话连接断开 | 网络中断且 ICE restart 未恢复；提示重拨 |

---

## 8. 架构与实现

### 8.1 总体架构

```
宿主应用（C / C++ / C# P/Invoke）
        │  纯 C ABI：include/webrtc_voice.h
┌───────▼────────────────────────────────────────────┐
│ core/engine        生命周期·状态机·超时·统计·回调派发  │
│   ├─ call_statemachine   6 状态 × 11 事件迁移表      │
│   ├─ transport/          libdatachannel PeerConnection│
│   │    └─ rtp_packet     RFC3550 打包/解包（CSRC/扩展/padding，动态 PT） │
│   ├─ audio/media_pipeline 采集→APM→Opus→RTP→发送     │
│   │    ├─ device_alsa / device_wasapi  平台音频设备
│   │    ├─ pcm_resampler               设备原生率与 48k 互转   │
│   │    ├─ apm_wrapper   webrtc-audio-processing v2.1 │
│   │    ├─ opus_wrapper  编解码 + PLC                 │
│   │    └─ jitter_buffer 重排/预缓冲                  │
│   └─ signaling/          信令注入点 + WS 参考适配器    │
│ common/            logger · callback_thread · spsc    │
└──────────────────────────────────────────────────────┘
```

### 8.2 线程模型

| 线程 | 职责 | 约束 |
|---|---|---|
| 调用方线程 | 所有 `vc_*` API | 引擎内部加锁，任意线程可调 |
| 网络线程 | libdatachannel 收发包 | Listener 回调只投递，不取引擎锁 |
| 音频线程 | 采集/播放回调 | 无锁、无分配、无日志 |
| worker 线程 | Opus 编解码（单线程，含 PLC） | 与网络线程经 SPSC 队列交接 |
| 回调线程 | 全部用户回调 | 串行派发，永不重入 |

### 8.3 目录结构

```
include/webrtc_voice.h   对外唯一 C ABI 头（已冻结）
core/                       引擎、状态机、错误码
transport/                  libdatachannel 封装、RTP 打包、ICE restart
audio/                      媒体管线、设备层(ALSA/WASAPI)、重采样、APM、Opus、抖动缓冲
signaling/                  信令内部接口 + WebSocket 参考适配器
common/                     日志、回调线程、SPSC 无锁队列
tests/                      smoke / engine_p2 / net_loopback / device / selftest / pacing /
                            start_failure / callback_selfstop / jitter / resampler /
                            rtp_header / statemachine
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

### 8.4 音频设备与采样率适配

内部音频管线固定为 **48k / 单声道 / 10ms**，设备差异在边界消化：

```
采集：设备原生 16k/32k/48k → 单声道/格式转换 → [重采样到 48k] → APM → Opus → RTP
接收：RTP → Opus 解码 → 抖动缓冲 → APM(48k) → [重采样到设备原生率] → 设备播放
```

关键约束：

- 采集/播放端点优先按原生 16k/32k/48k 打开；16k/32k 与内部 48k 之间由 `audio/pcm_resampler.*` 双向转换。
- 降采样使用 Blackman 窗 sinc，并按输出 Nyquist 缩放截止频率，避免混叠。
- 44.1k 端点暂不支持；设备打开时会明确返回 `VC_ERR_MEDIA_DEVICE_OPEN`，不会静默变速。
- RTP 时间戳始终按 48k 时钟推进，20ms 包步进 960，与内部 PCM 采样率无关。
- 设备热插拔/默认设备切换只重新打开端点并重建设备侧重采样器，APM/Opus 不重建。
- 采集/播放线程仍然无锁、无分配、无日志。

---

## 9. 测试

| 测试 | 覆盖 |
|---|---|
| `smoke` | C ABI、状态迁移、单路拒呼、回调串行、NULL 安全（无音频设备时 SKIP） |
| `net_loopback` | 双引擎回环 ICE+DTLS 建连、统计、挂断闭环（无音频设备时 SKIP） |
| `device` | 平台音频设备环回 + Opus 编解码往返（无音频端点时设备部分 SKIP） |
| `selftest` | 音频设备自检 C API：设备接入、2s 电平查询、自检期间拒呼（无音频设备时 SKIP） |
| `pacing` | 播放节拍：假设备 + 虚拟时钟，断言 2 秒渲染 ≈200 帧（10ms/帧），防泵帧超速 |
| `start_failure` | 设备打开失败必须返回 `VC_ERR_MEDIA_DEVICE_OPEN` 并上报 `VC_DEV_UNAVAILABLE`，不得静默降级 |
| `callback_selfstop` | 回调线程内停止自身不得死锁，随后销毁回调线程对象不得崩溃；队列过载按 1024 上限丢弃（回归） |
| `engine_p2` | 无信令拨号拒绝、超长输入拒绝、`vc_set_signaling_connected` 触发 `on_signaling_conn`（回归） |
| `jitter` | 抖动缓冲：乱序重排、重复丢弃、预缓冲、丢包跳过、16 位序号回绕 |
| `resampler` | 设备边界重采样：16k/32k/48k 九种组合、10ms 块长度、1kHz 频率/RMS、直流增益、44.1k 拒绝 |
| `rtp_header` | RTP 头完整解析：CSRC/扩展/padding、动态 PT、截断/越界拒绝、RTCP 识别 |
| `statemachine` | 6×11=66 组合全迁移（17 合法 + 49 非法）+ 生命周期路径 |

每次改动后必跑 `ctest`（Windows 加 `-C Release`）。

2026-12-07 音频边界改造后：Release 全量构建通过；16k/32k/48k 双向重采样矩阵 9/9 通过；非设备回归 9/9 通过；Windows 全量 `ctest` 12/12 通过。设备项仍需在 16k 蓝牙头戴真机上复验。

---

## 10. 常见问题

**Q1：`vc_make_call` 返回 `VC_ERR_INVALID_STATE`？**

未调用 `vc_set_signaling`，或 `send_offer` 为 `NULL`；也可能正在自检、或状态不是 `IDLE`（此时应返回 `VC_ERR_ALREADY_EXISTS`，可打印 `vc_error_string` 区分）。

**Q2：`vc_answer` 返回 `VC_ERR_MEDIA_DEVICE_OPEN`？**

没有可用的麦克风或扬声器，或设备被其他程序独占。先调用 `vc_start_selftest` 验证设备；Windows 上确认没有禁用默认通信设备。

**Q3：回调里能调用 `vc_hangup` 吗？**

不建议。回调线程上禁止阻塞和重入引擎。把操作投递到自己的线程，等回调返回后再调用。

**Q4：`vc_engine_destroy` 崩溃或卡住？**

销毁前还有其他线程在调用该引擎 API，或回调仍在执行。先停止业务线程、等待回调结束，再销毁；不要在回调内销毁。

**Q5：收不到 `on_incoming_call`？**

确认宿主在收到对端 offer 时调用了 `vc_on_incoming_call`；若引擎非空闲会返回 `VC_ERR_SIG_BUSY`，不会触发来电回调。

**Q6：通话建立但没有声音？**

按顺序排查：

1. `on_call_state` 是否到达 `CONNECTED`。
2. `vc_get_stats` 的音量字段是否为 0（本地音量长期 0 多半是采集设备问题）。
3. 是否调用过 `vc_set_mute(e, call, 1)`。
4. `vc_set_volume` 是否被设为 0。
5. 是否有 `on_audio_device` 的丢失/不可用事件。
6. 打开 `VC_LOG_DEBUG` 查看设备打开与编解码日志。

使用 16k 蓝牙头戴耳机时，库会按端点原生 16k 打开并转换到内部 48k；若仍无声，先确认系统默认通信设备已切换到该耳机，并检查日志中的 `capture format` / `render format`。

**Q7：`rtt_ms` 一直是 0？**

RTT 依赖 RTCP RR，约 1 秒粒度；刚建立连接或对端不回 RR 时会为 0，属于正常现象。

**Q8：多个引擎的日志互相影响？**

日志级别/回调/文件是进程级全局配置，多引擎共享；需要隔离时在进程内只配置一次。

**Q9：回调里的 `peer_id` 能保存吗？**

不能直接保存。字符串只在回调期间有效，需要保留请用 `strdup` / `std::string` 拷贝。

**Q10：静态库链接报未定义符号？**

使用方需定义 `WEBRTC_VOICE_STATIC`，并通过 `find_package(WebRtcVoice CONFIG)` 链接 `WebRtcVoice::WebRtcVoice`，让 CMake 自动补挂私有依赖。

---

## 11. 调试建议

```c
vc_set_log_level(e, VC_LOG_DEBUG);
vc_set_log_callback(e, MyLogCallback, NULL);
vc_set_log_file(e, "webrtc_voice.log"); /* 结束时 vc_set_log_file(e, NULL) 关闭 */
```

重点关注日志中的：

- `make_call` / `incoming_call` / `answer` / `hangup`：通话控制流。
- `media pipeline start failed`：设备/编解码失败原因。
- `ice timeout` / `ice restart`：网络异常。
- `capture format` / `render format`：设备实际采样率、声道与是否需要重采样。
- `ws://` 明文警告：生产环境应使用 `wss://`。

自动化验证可直接参考 `ctest`：

```bash
ctest --test-dir build --output-on-failure
```

`smoke` 与 `net_loopback` 是现成的双引擎端到端示例；`callback_selfstop`、`start_failure`、`jitter` 等是纯软件回归，可在无音频设备环境运行。

---

## 12. 版本与兼容

- 接口在同一 MAJOR 版本内**只增不改**，结构体通过 `reserved` 字段预留扩展空间。
- 新增回调/接口以追加方式加入；旧代码不设置新回调也能正常工作。
- 升级前建议：重新跑本仓库 `ctest`，并复核 `VCConfig` 字段与错误码是否新增。
- `vc_version()` 可用于运行时打印版本，便于排查“客户端库版本不一致”问题。

---

## 13. 维护者须知

### 13.1 硬约束

1. **C ABI 只增不改**：不改已有函数签名、枚举值、结构体字段布局与顺序。
2. **音频热路径禁止阻塞**：不 sleep、不做磁盘/网络 IO、不等待互斥锁。
3. **播放必须时钟驱动**：严格每 10ms 泵一帧，禁止按循环速度泵帧。
4. **跨线程只走无锁队列**；对外回调在非音频线程派发。
5. **失败必须可观测**：设备打开/编解码失败返回错误码并上报事件，禁止静默降级。
6. **文档同步**：代码、配置或行为变更必须同步更新 `README.md`、`WebRtcVoice-V1.md` 与 `WebRtcVoice-开发说明.md`。

### 13.2 依赖契约

**消费方（用 SDK 产物）**：库已自包含，无需安装本树 `third_party/` 任何内容。运行时仅需系统库：Linux `libopus0 libasound2 libssl3`；Windows 无额外运行时（CRT `/MD`）。

**维护方（从源码构建）**：依赖版本必须锁定，行为与之绑定。

| 依赖 | 锁定版本 | 原因 |
|---|---|---|
| libdatachannel | **v0.25.x** | 实现依赖其特定行为（无 `restartIce()`、`bytesSent()/rtt()` 纯媒体恒 0、`setLocalDescription(Unspec)` 重协商语义） |
| webrtc-audio-processing | **v2.1** | v2 与 v1 API 不兼容（Builder 模式、`kModerate`、`scoped_refptr`） |
| Opus / OpenSSL / nlohmann-json / ALSA | 由 `deps.lock.json` 锁定 | 无行为绑定，仅保证可复现 |

升级前两项需回归 `ctest` 并复核 `transport/`、`audio/apm_wrapper.cpp` 相关适配点。依赖源码包不入库，版本、SHA256 与子模块 commit 统一记录在 `third_party/deps.lock.json`。

### 13.3 内部文档

| 文档 | 内容 |
|---|---|
| `WebRtcVoice-V1.md` | 权威设计文档 |
| `WebRtcVoice-开发说明.md` | 实现现状、硬约束、构建细节、关键决策、踩坑记录、待办 |

两份文档为内部维护文档，本地维护、不随仓库分发；动手前至少阅读 V1 的接口、状态机、音频与工程结构章节。完整待办与优先级见 `WebRtcVoice-开发说明.md` 的待办清单。

### 13.4 发布前检查

- `ctest` 全量通过（Windows `ctest -C Release`）；无音频设备时确认设备类测试为 SKIP 而非 FAIL。
- 有声卡/蓝牙头戴真机时，验证设备自检、16k HFP 采集/播放、热插拔与默认设备切换。
- 复核 `README.md`、`WebRtcVoice-V1.md`、`WebRtcVoice-开发说明.md` 与代码一致，无过期描述。
- 打包产物包含 `include/`、`lib/`、`lib/cmake/WebRtcVoice/` 与 `LICENSE`。

---

## 附录 A：枚举值

### A.1 通话状态 `VCCallState`

| 值 | 名称 |
|---|---|
| 0 | `VC_STATE_IDLE` |
| 1 | `VC_STATE_CALLING` |
| 2 | `VC_STATE_RINGING` |
| 3 | `VC_STATE_CONNECTING` |
| 4 | `VC_STATE_CONNECTED` |
| 5 | `VC_STATE_CLOSED` |

### A.2 ICE 状态 `VCIceState`

| 值 | 名称 |
|---|---|
| 0 | `VC_ICE_NEW` |
| 1 | `VC_ICE_CHECKING` |
| 2 | `VC_ICE_CONNECTED` |
| 3 | `VC_ICE_COMPLETED` |
| 4 | `VC_ICE_DISCONNECTED` |
| 5 | `VC_ICE_FAILED` |
| 6 | `VC_ICE_CLOSED` |

### A.3 音频设备事件 `VCAudioDeviceEvent`

| 值 | 名称 | 含义 |
|---|---|---|
| 0 | `VC_DEV_CAPTURE_LOST` | 采集设备丢失 |
| 1 | `VC_DEV_RENDER_LOST` | 播放设备丢失 |
| 2 | `VC_DEV_SWITCHED` | 默认设备切换 |
| 3 | `VC_DEV_RECOVERED` | 设备恢复 |
| 4 | `VC_DEV_UNAVAILABLE` | 初始打开失败/当前无可用设备 |

### A.4 日志级别 `VCLogLevel`

| 值 | 名称 |
|---|---|
| 0 | `VC_LOG_VERBOSE` |
| 1 | `VC_LOG_DEBUG` |
| 2 | `VC_LOG_INFO` |
| 3 | `VC_LOG_WARN` |
| 4 | `VC_LOG_ERROR` |
| 5 | `VC_LOG_NONE` |

---

## License

本项目以 [MIT License](LICENSE) 开源（Copyright © 2026 Jason）。

依赖许可证：libdatachannel 为 MPL-2.0（仅约束其自身文件，本项目静态链接不改变自身 MIT 授权）；nlohmann-json 为 MIT；Opus、webrtc-audio-processing 为 BSD-3-Clause；OpenSSL 为 Apache-2.0；ALSA 为 LGPL-2.1（本库仅动态链接调用）。分发时保留本 LICENSE 及各依赖的版权与许可声明即可。
