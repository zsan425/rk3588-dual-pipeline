#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include <rockchip/mpp_buffer.h>
#include <rockchip/rk_mpi.h>

namespace rkpipe {

struct H264EncoderConfig {
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t fps = 30;
    uint32_t bitrate_bps = 4'000'000;  // 4 Mbps CBR
    uint32_t gop = 30;
};

struct EncodedFrameInfo {
    size_t bytes = 0;
    double encode_ms = 0.0;
    bool is_intra = false;
};

class MppH264Encoder {
public:
    MppH264Encoder() = default;
    ~MppH264Encoder();

    MppH264Encoder(const MppH264Encoder&) = delete;
    MppH264Encoder& operator=(const MppH264Encoder&) = delete;

    static uint32_t Align16(uint32_t v) { return (v + 15u) & ~15u; }

    bool Init(const H264EncoderConfig& cfg, std::string* err_msg = nullptr);
    void Shutdown();

    // Allocate a DMA32 cachable NV12 input buffer compatible with both MPP and RGA on 8GB RK3588.
    bool AllocInputBuffer(MppBuffer* out_buf, std::string* err_msg = nullptr);
    void ReleaseBuffer(MppBuffer* buf);

    // Retrieve H.264 SPS/PPS Annex-B header bytes.
    bool GetHeaderBytes(std::vector<uint8_t>* out_hdr, std::string* err_msg = nullptr);

    // Encode one NV12 frame stored in an MppBuffer (zero extra input copy).
    // Caller must ensure CPU writes are flushed via mpp_buffer_sync_end() before calling.
    bool EncodeFrame(MppBuffer input_buf,
                     int64_t pts_us,
                     bool eos,
                     std::vector<uint8_t>* out_bytes,
                     EncodedFrameInfo* out_info = nullptr,
                     std::string* err_msg = nullptr);

    uint32_t width() const { return cfg_.width; }
    uint32_t height() const { return cfg_.height; }
    uint32_t hor_stride() const { return hor_stride_; }
    uint32_t ver_stride() const { return ver_stride_; }
    size_t frame_buffer_bytes() const { return frame_size_; }

private:
    static bool SetError(std::string* err_msg, const std::string& msg);
    static int64_t NowMonotonicNs();

    H264EncoderConfig cfg_{};
    uint32_t hor_stride_ = 0;
    uint32_t ver_stride_ = 0;
    size_t frame_size_ = 0;

    MppCtx ctx_ = nullptr;
    MppApi* mpi_ = nullptr;
    MppEncCfg enc_cfg_ = nullptr;
    MppBufferGroup buf_grp_ = nullptr;
    MppBuffer pkt_buf_ = nullptr;
    bool initialized_ = false;
};

}  // namespace rkpipe
