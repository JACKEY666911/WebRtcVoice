#pragma once

#include <cstdint>
#include <cstddef>

namespace vc {

// RTP 头（RFC 3550 简化版）：Opus 音频用，固定 12 字节。
// 布局：
//   V=2, P=0, X=0, CC=0 (1 byte)
//   M (1 bit), PT=111 (7 bits)
//   sequence number (16 bits)
//   timestamp (32 bits, Opus 48kHz 时钟)
//   SSRC (32 bits)
class RtpPacket {
public:
    static constexpr int kHeaderSize = 12;
    static constexpr int kPayloadType = 111; /* Opus @48kHz，与 SDP 协商一致 */
    static constexpr uint32_t kClockRate = 48000;

    RtpPacket() = default;

    /* 打包：把 PCM 采样数（帧数）写入 RTP 头，payload 紧跟其后 */
    int Pack(uint8_t* buf, size_t capacity, const uint8_t* payload, size_t payload_len,
             uint16_t seq, uint32_t timestamp, uint32_t ssrc, bool marker);

    /* 解包：返回 payload 指针（指向 buf 内部）和长度；失败返回 nullptr */
    const uint8_t* Unpack(const uint8_t* buf, size_t len, uint16_t* seq, uint32_t* timestamp,
                          uint32_t* ssrc, bool* marker, size_t* payload_len);

private:
    uint32_t ssrc_ = 0;
};

} // namespace vc
