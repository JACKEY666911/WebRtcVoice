/*
 * rtp_header_test.cpp —— RTP 头完整解析（审计 P1-1）
 *
 * 覆盖：CSRC(CC)、头部扩展(X)、padding(P)、动态 PT、截断/越界拒绝、RTCP 识别。
 */
#include "transport/rtp_packet.h"

#include <cstdio>
#include <cstring>
#include <vector>

namespace {

int g_fail = 0;

void Check(bool cond, const char* what, int line) {
    if (!cond) {
        std::printf("FAIL: %s (line %d)\n", what, line);
        ++g_fail;
    }
}

#define CHECK(cond) Check((cond), #cond, __LINE__)

constexpr size_t kPlen = 96;

std::vector<uint8_t> MakePlain(uint8_t pt, uint16_t seq, uint32_t ts, uint32_t ssrc,
                               bool marker) {
    std::vector<uint8_t> p(12 + kPlen);
    p[0] = 0x80;
    p[1] = static_cast<uint8_t>((marker ? 0x80 : 0) | (pt & 0x7F));
    p[2] = static_cast<uint8_t>(seq >> 8);
    p[3] = static_cast<uint8_t>(seq & 0xFF);
    p[4] = static_cast<uint8_t>(ts >> 24);
    p[5] = static_cast<uint8_t>(ts >> 16);
    p[6] = static_cast<uint8_t>(ts >> 8);
    p[7] = static_cast<uint8_t>(ts & 0xFF);
    p[8] = static_cast<uint8_t>(ssrc >> 24);
    p[9] = static_cast<uint8_t>(ssrc >> 16);
    p[10] = static_cast<uint8_t>(ssrc >> 8);
    p[11] = static_cast<uint8_t>(ssrc & 0xFF);
    for (size_t i = 0; i < kPlen; i++) {
        p[12 + i] = static_cast<uint8_t>(i);
    }
    return p;
}

/* 在基础头后插入 CSRC */
void AddCsrc(std::vector<uint8_t>& p, int count) {
    p[0] = static_cast<uint8_t>(p[0] | (count & 0x0F));
    std::vector<uint8_t> csrc(static_cast<size_t>(count) * 4, 0xAB);
    p.insert(p.begin() + 12, csrc.begin(), csrc.end());
}

/* 在基础头后插入扩展（X=1，words 个 32bit 字）；CSRC 之后 */
void AddExtension(std::vector<uint8_t>& p, uint16_t words) {
    p[0] = static_cast<uint8_t>(p[0] | 0x10);
    std::vector<uint8_t> ext(4 + static_cast<size_t>(words) * 4, 0xCD);
    ext[0] = 0xBE;
    ext[1] = 0xDE;
    ext[2] = static_cast<uint8_t>(words >> 8);
    ext[3] = static_cast<uint8_t>(words & 0xFF);
    const size_t pos = 12 + static_cast<size_t>(p[0] & 0x0F) * 4;
    p.insert(p.begin() + static_cast<std::ptrdiff_t>(pos), ext.begin(), ext.end());
}

void TestRoundTrip() {
    vc::RtpPacket pkt;
    CHECK(pkt.payload_type() == 111);

    uint8_t payload[40];
    for (int i = 0; i < 40; i++) {
        payload[i] = static_cast<uint8_t>(i + 1);
    }
    uint8_t buf[128];
    const int n = pkt.Pack(buf, sizeof(buf), payload, sizeof(payload), 1234, 0x11223344u,
                           0xAABBCCDDu, true);
    CHECK(n == 12 + 40);
    CHECK(buf[0] == 0x80);
    CHECK(buf[1] == (0x80 | 111));

    uint16_t seq = 0;
    uint32_t ts = 0, ssrc = 0;
    bool marker = false;
    size_t plen = 0;
    const uint8_t* p = pkt.Unpack(buf, static_cast<size_t>(n), &seq, &ts, &ssrc, &marker, &plen);
    CHECK(p != nullptr);
    CHECK(seq == 1234);
    CHECK(ts == 0x11223344u);
    CHECK(ssrc == 0xAABBCCDDu);
    CHECK(marker);
    CHECK(plen == 40);
    CHECK(p != nullptr && std::memcmp(p, payload, 40) == 0);
}

void TestDynamicPayloadType() {
    vc::RtpPacket pkt;
    pkt.SetPayloadType(109);

    uint8_t buf[64];
    const int n = pkt.Pack(buf, sizeof(buf), nullptr, 0, 1, 2, 3, false);
    CHECK(n == 12);
    CHECK(buf[1] == 109);

    uint16_t seq = 0;
    size_t plen = 0;
    CHECK(pkt.Unpack(buf, static_cast<size_t>(n), &seq, nullptr, nullptr, nullptr, &plen) !=
          nullptr);
    CHECK(plen == 0);

    /* 非协商 PT 必须拒绝 */
    vc::RtpPacket other;
    other.SetPayloadType(111);
    CHECK(other.Unpack(buf, static_cast<size_t>(n), &seq, nullptr, nullptr, nullptr, &plen) ==
          nullptr);
}

void TestCsrc() {
    auto p = MakePlain(111, 7, 9000, 0x01020304, false);
    AddCsrc(p, 2);
    vc::RtpPacket pkt;
    uint16_t seq = 0;
    size_t plen = 0;
    const uint8_t* payload =
        pkt.Unpack(p.data(), p.size(), &seq, nullptr, nullptr, nullptr, &plen);
    CHECK(payload != nullptr);
    CHECK(seq == 7);
    CHECK(plen == kPlen);
    CHECK(payload != nullptr && payload[0] == 0);
}

void TestExtension() {
    auto p = MakePlain(111, 8, 9000, 0x01020304, false);
    AddExtension(p, 3);
    vc::RtpPacket pkt;
    uint16_t seq = 0;
    size_t plen = 0;
    const uint8_t* payload =
        pkt.Unpack(p.data(), p.size(), &seq, nullptr, nullptr, nullptr, &plen);
    CHECK(payload != nullptr);
    CHECK(seq == 8);
    CHECK(plen == kPlen);
}

void TestPadding() {
    auto p = MakePlain(111, 9, 9000, 0x01020304, false);
    p[0] = static_cast<uint8_t>(p[0] | 0x20);
    const size_t pad = 7;
    p.insert(p.end(), pad, 0);
    p.back() = static_cast<uint8_t>(pad); /* 最后一字节为 padding 长度 */

    vc::RtpPacket pkt;
    uint16_t seq = 0;
    size_t plen = 0;
    const uint8_t* payload =
        pkt.Unpack(p.data(), p.size(), &seq, nullptr, nullptr, nullptr, &plen);
    CHECK(payload != nullptr);
    CHECK(plen == kPlen);
}

void TestCsrcExtensionPadding() {
    auto p = MakePlain(111, 10, 9000, 0x01020304, false);
    AddCsrc(p, 1);
    AddExtension(p, 2); /* CSRC 在基础头后、扩展在 CSRC 后 */
    p[0] = static_cast<uint8_t>(p[0] | 0x20);
    const size_t pad = 4;
    p.insert(p.end(), pad, 0);
    p.back() = static_cast<uint8_t>(pad);

    vc::RtpPacket pkt;
    uint16_t seq = 0;
    size_t plen = 0;
    const uint8_t* payload =
        pkt.Unpack(p.data(), p.size(), &seq, nullptr, nullptr, nullptr, &plen);
    CHECK(payload != nullptr);
    CHECK(seq == 10);
    CHECK(plen == kPlen);
}

void TestMalformed() {
    vc::RtpPacket pkt;
    uint16_t seq = 0;
    size_t plen = 0;

    /* 太短 */
    auto p = MakePlain(111, 1, 2, 3, false);
    CHECK(pkt.Unpack(p.data(), 11, &seq, nullptr, nullptr, nullptr, &plen) == nullptr);

    /* 版本错误 */
    p = MakePlain(111, 1, 2, 3, false);
    p[0] = 0x40;
    CHECK(pkt.Unpack(p.data(), p.size(), &seq, nullptr, nullptr, nullptr, &plen) == nullptr);

    /* CSRC 越界：短包上声明 15 个 CSRC */
    p = MakePlain(111, 1, 2, 3, false);
    p.resize(20); /* 12 + 8 字节 payload，容纳不下 60 字节 CSRC */
    p[0] = static_cast<uint8_t>(p[0] | 0x0F);
    CHECK(pkt.Unpack(p.data(), p.size(), &seq, nullptr, nullptr, nullptr, &plen) == nullptr);

    /* 扩展长度越界 */
    p = MakePlain(111, 1, 2, 3, false);
    AddExtension(p, 4);
    p[14] = 0xFF; /* 扩展 words 改为 0xFF00，远超包长 */
    p[15] = 0xFF;
    CHECK(pkt.Unpack(p.data(), p.size(), &seq, nullptr, nullptr, nullptr, &plen) == nullptr);

    /* padding 长度为 0 */
    p = MakePlain(111, 1, 2, 3, false);
    p[0] = static_cast<uint8_t>(p[0] | 0x20);
    p.back() = 0;
    CHECK(pkt.Unpack(p.data(), p.size(), &seq, nullptr, nullptr, nullptr, &plen) == nullptr);

    /* padding 长度大于 payload 区 */
    p = MakePlain(111, 1, 2, 3, false);
    p[0] = static_cast<uint8_t>(p[0] | 0x20);
    p.back() = 0xFF;
    CHECK(pkt.Unpack(p.data(), p.size(), &seq, nullptr, nullptr, nullptr, &plen) == nullptr);
}

void TestPackValidation() {
    vc::RtpPacket pkt;
    uint8_t buf[20];
    uint8_t tiny[8] = {0};
    CHECK(pkt.Pack(nullptr, sizeof(buf), nullptr, 0, 0, 0, 0, false) == -1);
    CHECK(pkt.Pack(buf, sizeof(buf), nullptr, 1, 0, 0, 0, false) == -1);
    CHECK(pkt.Pack(buf, 11, nullptr, 0, 0, 0, 0, false) == -1);
    CHECK(pkt.Pack(buf, sizeof(buf), tiny, 9, 0, 0, 0, false) == -1);
    CHECK(pkt.Pack(buf, sizeof(buf), tiny, 8, 0, 0, 0, false) == 20);
}

void TestRtcpDetection() {
    uint8_t rr[8] = {0x80, 201, 0, 1, 0, 0, 0, 0}; /* RR PT=201 -> 201&0x7F=73 */
    uint8_t sr[8] = {0x80, 200, 0, 6, 0, 0, 0, 0};
    CHECK(vc::RtpPacket::IsRtcp(rr, sizeof(rr)));
    CHECK(vc::RtpPacket::IsRtcp(sr, sizeof(sr)));

    auto rtp = MakePlain(111, 1, 2, 3, true);
    CHECK(!vc::RtpPacket::IsRtcp(rtp.data(), rtp.size()));
    CHECK(!vc::RtpPacket::IsRtcp(nullptr, 0));
}

void TestParseHeaderIgnoresPayloadType() {
    auto p = MakePlain(109, 42, 0xDEADBEEF, 0xCAFEBABE, false);
    uint16_t seq = 0;
    uint32_t ts = 0, ssrc = 0;
    bool marker = true;
    uint8_t pt = 0;
    size_t plen = 0;
    const uint8_t* payload = nullptr;
    CHECK(vc::RtpPacket::ParseHeader(p.data(), p.size(), &seq, &ts, &ssrc, &marker, &pt, &plen,
                                     &payload));
    CHECK(seq == 42);
    CHECK(ts == 0xDEADBEEF);
    CHECK(ssrc == 0xCAFEBABE);
    CHECK(!marker);
    CHECK(pt == 109);
    CHECK(plen == kPlen);
    CHECK(payload != nullptr && payload[0] == 0);
}

} // namespace

int main() {
    TestRoundTrip();
    TestDynamicPayloadType();
    TestCsrc();
    TestExtension();
    TestPadding();
    TestCsrcExtensionPadding();
    TestMalformed();
    TestPackValidation();
    TestRtcpDetection();
    TestParseHeaderIgnoresPayloadType();

    if (g_fail == 0) {
        std::printf("rtp_header_test: all checks passed\n");
        return 0;
    }
    std::printf("rtp_header_test: %d check(s) failed\n", g_fail);
    return 1;
}
