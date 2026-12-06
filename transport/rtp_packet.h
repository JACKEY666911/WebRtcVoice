#pragma once

#include <cstdint>
#include <cstddef>

namespace vc {

// RTP 头（RFC 3550）打包/解析：Opus 音频。
// 基础头 12 字节，可选 CSRC（CC*4）、扩展（X=1，4+4*len 字节）与 padding（P=1）。
// 解析会跳过 CSRC/扩展并裁掉 padding，返回真正的 payload 区。
class RtpPacket {
public:
    static constexpr int kHeaderSize = 12;
    static constexpr int kDefaultPayloadType = 111; /* Opus @48kHz 默认 PT */
    static constexpr uint32_t kClockRate = 48000;

    RtpPacket() = default;

    /* 协商后的动态 PT（0-127）；Unpack 只接受与该值一致的 RTP 包 */
    void SetPayloadType(int pt) {
        if (pt >= 0 && pt <= 127) {
            payload_type_ = pt;
        }
    }
    int payload_type() const { return payload_type_; }

    /* 打包：写 12 字节基础头 + payload；不支持 CSRC/扩展/padding。
     * 返回写入总字节数，失败返回 -1。 */
    int Pack(uint8_t* buf, size_t capacity, const uint8_t* payload, size_t payload_len,
             uint16_t seq, uint32_t timestamp, uint32_t ssrc, bool marker);

    /* 解包：完整解析头（跳过 CSRC/扩展、裁 padding），并校验 PT。
     * 失败返回 nullptr；成功返回 payload 指针（指向 buf 内部）。 */
    const uint8_t* Unpack(const uint8_t* buf, size_t len, uint16_t* seq, uint32_t* timestamp,
                          uint32_t* ssrc, bool* marker, size_t* payload_len);

    /* 解析 RTP 头结构，不做 PT 校验（统计/RTCP 区分用）。
     * 成功返回 true；payload 指针与长度均指向 buf 内有效区域。 */
    static bool ParseHeader(const uint8_t* buf, size_t len, uint16_t* seq, uint32_t* timestamp,
                            uint32_t* ssrc, bool* marker, uint8_t* payload_type,
                            size_t* payload_len, const uint8_t** payload);

    /* RFC 5761 RTP/RTCP 复用区分：RTCP PT 范围为 192-223 */
    static bool IsRtcp(const uint8_t* buf, size_t len);

private:
    int payload_type_ = kDefaultPayloadType;
};

} // namespace vc
