/*
 * rtp_packet.cpp —— RTP 打包/解包（RFC 3550 简化版）
 *
 * 仅支持固定 12 字节头（V=2, P=0, X=0, CC=0），无扩展、无 padding、无 CSRC。
 * Opus 音频约定：PT=111，时钟率 48000，20ms 包 = 960 采样。
 */
#include "transport/rtp_packet.h"

#include <cstring>

namespace vc {

int RtpPacket::Pack(uint8_t* buf, size_t capacity, const uint8_t* payload, size_t payload_len,
                    uint16_t seq, uint32_t timestamp, uint32_t ssrc, bool marker) {
    if (buf == nullptr || capacity < kHeaderSize + payload_len) {
        return -1;
    }
    /* V=2, P=0, X=0, CC=0 */
    buf[0] = 0x80;
    /* M (1 bit) | PT (7 bits) */
    buf[1] = static_cast<uint8_t>((marker ? 0x80 : 0) | (kPayloadType & 0x7F));
    /* sequence number (big-endian) */
    buf[2] = static_cast<uint8_t>(seq >> 8);
    buf[3] = static_cast<uint8_t>(seq & 0xFF);
    /* timestamp (big-endian) */
    buf[4] = static_cast<uint8_t>(timestamp >> 24);
    buf[5] = static_cast<uint8_t>(timestamp >> 16);
    buf[6] = static_cast<uint8_t>(timestamp >> 8);
    buf[7] = static_cast<uint8_t>(timestamp & 0xFF);
    /* SSRC (big-endian) */
    buf[8] = static_cast<uint8_t>(ssrc >> 24);
    buf[9] = static_cast<uint8_t>(ssrc >> 16);
    buf[10] = static_cast<uint8_t>(ssrc >> 8);
    buf[11] = static_cast<uint8_t>(ssrc & 0xFF);
    /* payload */
    if (payload_len > 0) {
        std::memcpy(buf + kHeaderSize, payload, payload_len);
    }
    return static_cast<int>(kHeaderSize + payload_len);
}

const uint8_t* RtpPacket::Unpack(const uint8_t* buf, size_t len, uint16_t* seq,
                                 uint32_t* timestamp, uint32_t* ssrc, bool* marker,
                                 size_t* payload_len) {
    if (buf == nullptr || len < kHeaderSize) {
        return nullptr;
    }
    /* V=2, P=0, X=0, CC=0 */
    if ((buf[0] & 0xF0) != 0x80 || (buf[0] & 0x0F) != 0) {
        return nullptr;
    }
    /* PT 校验 */
    const uint8_t pt = buf[1] & 0x7F;
    if (pt != kPayloadType) {
        return nullptr;
    }
    if (seq != nullptr) {
        *seq = static_cast<uint16_t>((static_cast<uint16_t>(buf[2]) << 8) | buf[3]);
    }
    if (timestamp != nullptr) {
        *timestamp = (static_cast<uint32_t>(buf[4]) << 24) |
                     (static_cast<uint32_t>(buf[5]) << 16) |
                     (static_cast<uint32_t>(buf[6]) << 8) | static_cast<uint32_t>(buf[7]);
    }
    if (ssrc != nullptr) {
        *ssrc = (static_cast<uint32_t>(buf[8]) << 24) | (static_cast<uint32_t>(buf[9]) << 16) |
                (static_cast<uint32_t>(buf[10]) << 8) | static_cast<uint32_t>(buf[11]);
    }
    if (marker != nullptr) {
        *marker = (buf[1] & 0x80) != 0;
    }
    if (payload_len != nullptr) {
        *payload_len = len - kHeaderSize;
    }
    return buf + kHeaderSize;
}

} // namespace vc
