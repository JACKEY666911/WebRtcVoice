/*
 * rtp_packet.cpp —— RTP 打包/解包（RFC 3550）
 *
 * 解析支持：版本校验、CSRC 列表（CC）、头部扩展（X）、padding（P）；
 * 打包仅生成最简 12 字节头（Opus 音频无需 CSRC/扩展/padding）。
 * 动态 payload type 由 SetPayloadType 配置（协商结果），默认 111。
 */
#include "transport/rtp_packet.h"

#include <cstring>

namespace vc {

int RtpPacket::Pack(uint8_t* buf, size_t capacity, const uint8_t* payload, size_t payload_len,
                    uint16_t seq, uint32_t timestamp, uint32_t ssrc, bool marker) {
    if (buf == nullptr) {
        return -1;
    }
    if (payload == nullptr && payload_len > 0) {
        return -1;
    }
    if (capacity < kHeaderSize || payload_len > capacity - kHeaderSize) {
        return -1;
    }
    /* V=2, P=0, X=0, CC=0 */
    buf[0] = 0x80;
    /* M (1 bit) | PT (7 bits) */
    buf[1] = static_cast<uint8_t>((marker ? 0x80 : 0) | (payload_type_ & 0x7F));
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

bool RtpPacket::ParseHeader(const uint8_t* buf, size_t len, uint16_t* seq,
                            uint32_t* timestamp, uint32_t* ssrc, bool* marker,
                            uint8_t* payload_type, size_t* payload_len,
                            const uint8_t** payload) {
    if (buf == nullptr || len < kHeaderSize) {
        return false;
    }
    /* V=2 */
    if ((buf[0] >> 6) != 2) {
        return false;
    }
    const bool has_padding = (buf[0] & 0x20) != 0;
    const bool has_extension = (buf[0] & 0x10) != 0;
    const size_t csrc_count = static_cast<size_t>(buf[0] & 0x0F);

    size_t header_len = kHeaderSize + csrc_count * 4;
    if (header_len > len) {
        return false; /* CSRC 越界 */
    }
    if (has_extension) {
        /* 扩展头：2 字节 profile + 2 字节 length（单位 32bit word） */
        if (header_len + 4 > len) {
            return false;
        }
        const size_t ext_words = static_cast<size_t>((static_cast<uint16_t>(buf[header_len + 2])
                                                      << 8) |
                                                     buf[header_len + 3]);
        if (ext_words > (len - header_len - 4) / 4) {
            return false; /* 扩展长度越界 */
        }
        header_len += 4 + ext_words * 4;
    }

    size_t plen = len - header_len;
    if (has_padding) {
        if (plen == 0) {
            return false;
        }
        const size_t padding = buf[len - 1];
        if (padding == 0 || padding > plen) {
            return false;
        }
        plen -= padding;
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
    if (payload_type != nullptr) {
        *payload_type = static_cast<uint8_t>(buf[1] & 0x7F);
    }
    if (payload_len != nullptr) {
        *payload_len = plen;
    }
    if (payload != nullptr) {
        *payload = buf + header_len;
    }
    return true;
}

const uint8_t* RtpPacket::Unpack(const uint8_t* buf, size_t len, uint16_t* seq,
                                 uint32_t* timestamp, uint32_t* ssrc, bool* marker,
                                 size_t* payload_len) {
    uint8_t pt = 0;
    const uint8_t* payload = nullptr;
    if (!ParseHeader(buf, len, seq, timestamp, ssrc, marker, &pt, payload_len, &payload)) {
        return nullptr;
    }
    if (pt != payload_type_) {
        return nullptr; /* 非协商 PT，丢弃 */
    }
    return payload;
}

bool RtpPacket::IsRtcp(const uint8_t* buf, size_t len) {
    if (buf == nullptr || len < 2) {
        return false;
    }
    /* RFC 5761：RTP/RTCP 复用下 PT 64-95（含 marker 位屏蔽后）必为 RTCP，
     * 与 libdatachannel 的 IsRtcp 判定保持一致 */
    const uint8_t pt = static_cast<uint8_t>(buf[1] & 0x7F);
    return pt >= 64 && pt <= 95;
}

} // namespace vc
