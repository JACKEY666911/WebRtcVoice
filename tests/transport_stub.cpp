/*
 * transport_stub.cpp —— 节拍测试专用：RtcTransport 的空实现
 *
 * 播放节拍测试不建立真实网络链路，只需满足 media_pipeline.cpp 的链接引用，
 * 避免为测试引入 libdatachannel 依赖。
 */
#include "transport/rtc_transport.h"

namespace vc {

int RtcTransport::SendRtpPacket(const uint8_t* data, std::size_t len) {
    (void)data;
    (void)len;
    return 0;
}

} // namespace vc
