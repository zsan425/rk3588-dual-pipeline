#define MODULE_TAG "rkpipe_mpp_enc"

#include "codec/mpp_h264_encoder.hpp"

#include <cstring>
#include <ctime>
#include <sstream>

#include <rockchip/mpp_frame.h>
#include <rockchip/mpp_meta.h>
#include <rockchip/mpp_packet.h>
#include <rockchip/rk_venc_cfg.h>
#include <rockchip/rk_venc_cmd.h>
#include <rockchip/rk_venc_rc.h>

namespace rkpipe {

MppH264Encoder::~MppH264Encoder() {
    Shutdown();
}

bool MppH264Encoder::SetError(std::string* err_msg, const std::string& msg) {
    if (err_msg) {
        *err_msg = msg;
    }
    return false;
}

int64_t MppH264Encoder::NowMonotonicNs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000LL + static_cast<int64_t>(ts.tv_nsec);
}

bool MppH264Encoder::Init(const H264EncoderConfig& cfg, std::string* err_msg) {
    Shutdown();

    if (cfg.width == 0 || cfg.height == 0 || (cfg.width & 1u) || (cfg.height & 1u) ||
        cfg.fps == 0 || cfg.bitrate_bps == 0) {
        return SetError(err_msg, "Invalid encoder config: width/height must be positive even numbers, fps/bitrate > 0");
    }

    cfg_ = cfg;
    hor_stride_ = Align16(cfg_.width);
    ver_stride_ = Align16(cfg_.height);
    // NV12 layout: Y plane (hor_stride * ver_stride) + interleaved UV plane (hor_stride * ver_stride / 2)
    frame_size_ = static_cast<size_t>(hor_stride_) * static_cast<size_t>(ver_stride_) * 3u / 2u;

    // On 8GB RK3588 Orange Pi 5:
    // - /dev/dma_heap/system is 0600 root:root, while system-dma32 is 0666 root:video.
    // - DMA32 guarantees <4GB physical address so MPP and RGA can share the same dma_buf_fd.
    const MppBufferType buf_type = static_cast<MppBufferType>(
        MPP_BUFFER_TYPE_DMA_HEAP | MPP_BUFFER_FLAGS_CACHABLE | MPP_BUFFER_FLAGS_DMA32);

    MPP_RET ret = mpp_buffer_group_get_internal(&buf_grp_, buf_type);
    if (ret != MPP_OK || !buf_grp_) {
        std::ostringstream oss;
        oss << "mpp_buffer_group_get_internal(DMA_HEAP|CACHABLE|DMA32) failed: ret=" << ret;
        return SetError(err_msg, oss.str());
    }

    ret = mpp_buffer_get(buf_grp_, &pkt_buf_, frame_size_);
    if (ret != MPP_OK || !pkt_buf_) {
        Shutdown();
        std::ostringstream oss;
        oss << "mpp_buffer_get(pkt_buf, " << frame_size_ << ") failed: ret=" << ret;
        return SetError(err_msg, oss.str());
    }

    ret = mpp_create(&ctx_, &mpi_);
    if (ret != MPP_OK || !ctx_ || !mpi_) {
        Shutdown();
        std::ostringstream oss;
        oss << "mpp_create failed: ret=" << ret;
        return SetError(err_msg, oss.str());
    }

    MppPollType timeout = MPP_POLL_BLOCK;
    ret = mpi_->control(ctx_, MPP_SET_OUTPUT_TIMEOUT, &timeout);
    if (ret != MPP_OK) {
        Shutdown();
        std::ostringstream oss;
        oss << "MPP_SET_OUTPUT_TIMEOUT failed: ret=" << ret;
        return SetError(err_msg, oss.str());
    }

    ret = mpp_init(ctx_, MPP_CTX_ENC, MPP_VIDEO_CodingAVC);
    if (ret != MPP_OK) {
        Shutdown();
        std::ostringstream oss;
        oss << "mpp_init(MPP_CTX_ENC, AVC) failed: ret=" << ret;
        return SetError(err_msg, oss.str());
    }

    ret = mpp_enc_cfg_init(&enc_cfg_);
    if (ret != MPP_OK || !enc_cfg_) {
        Shutdown();
        std::ostringstream oss;
        oss << "mpp_enc_cfg_init failed: ret=" << ret;
        return SetError(err_msg, oss.str());
    }

    ret = mpi_->control(ctx_, MPP_ENC_GET_CFG, enc_cfg_);
    if (ret != MPP_OK) {
        Shutdown();
        std::ostringstream oss;
        oss << "MPP_ENC_GET_CFG failed: ret=" << ret;
        return SetError(err_msg, oss.str());
    }

    // Input frame format and 16-byte aligned strides (e.g., 1920x1080 -> hor=1920, ver=1088)
    mpp_enc_cfg_set_s32(enc_cfg_, "prep:width", static_cast<RK_S32>(cfg_.width));
    mpp_enc_cfg_set_s32(enc_cfg_, "prep:height", static_cast<RK_S32>(cfg_.height));
    mpp_enc_cfg_set_s32(enc_cfg_, "prep:hor_stride", static_cast<RK_S32>(hor_stride_));
    mpp_enc_cfg_set_s32(enc_cfg_, "prep:ver_stride", static_cast<RK_S32>(ver_stride_));
    mpp_enc_cfg_set_s32(enc_cfg_, "prep:format", static_cast<RK_S32>(MPP_FMT_YUV420SP));

    // CBR rate control without frame drop
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:mode", static_cast<RK_S32>(MPP_ENC_RC_MODE_CBR));
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:fps_in_flex", 0);
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:fps_in_num", static_cast<RK_S32>(cfg_.fps));
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:fps_in_denom", 1);
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:fps_out_flex", 0);
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:fps_out_num", static_cast<RK_S32>(cfg_.fps));
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:fps_out_denom", 1);
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:gop", static_cast<RK_S32>(cfg_.gop));

    const int64_t bps = static_cast<int64_t>(cfg_.bitrate_bps);
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:bps_target", static_cast<RK_S32>(bps));
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:bps_max", static_cast<RK_S32>(bps * 17 / 16));
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:bps_min", static_cast<RK_S32>(bps * 15 / 16));
    mpp_enc_cfg_set_u32(enc_cfg_, "rc:drop_mode", static_cast<RK_U32>(MPP_ENC_RC_DROP_FRM_DISABLED));

    mpp_enc_cfg_set_s32(enc_cfg_, "rc:qp_init", -1);
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:qp_max", 51);
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:qp_min", 10);
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:qp_max_i", 51);
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:qp_min_i", 10);
    mpp_enc_cfg_set_s32(enc_cfg_, "rc:qp_ip", 2);

    // H.264 High Profile, Level 4.0 (1080p30)
    mpp_enc_cfg_set_s32(enc_cfg_, "codec:type", static_cast<RK_S32>(MPP_VIDEO_CodingAVC));
    mpp_enc_cfg_set_s32(enc_cfg_, "h264:profile", 100);
    mpp_enc_cfg_set_s32(enc_cfg_, "h264:level", 40);
    mpp_enc_cfg_set_s32(enc_cfg_, "h264:cabac_en", 1);
    mpp_enc_cfg_set_s32(enc_cfg_, "h264:cabac_idc", 0);
    mpp_enc_cfg_set_s32(enc_cfg_, "h264:trans8x8", 1);

    ret = mpi_->control(ctx_, MPP_ENC_SET_CFG, enc_cfg_);
    if (ret != MPP_OK) {
        Shutdown();
        std::ostringstream oss;
        oss << "MPP_ENC_SET_CFG failed: ret=" << ret;
        return SetError(err_msg, oss.str());
    }

    MppEncHeaderMode header_mode = MPP_ENC_HEADER_MODE_EACH_IDR;
    ret = mpi_->control(ctx_, MPP_ENC_SET_HEADER_MODE, &header_mode);
    if (ret != MPP_OK) {
        Shutdown();
        std::ostringstream oss;
        oss << "MPP_ENC_SET_HEADER_MODE failed: ret=" << ret;
        return SetError(err_msg, oss.str());
    }

    initialized_ = true;
    return true;
}

void MppH264Encoder::Shutdown() {
    initialized_ = false;
    if (enc_cfg_) {
        mpp_enc_cfg_deinit(enc_cfg_);
        enc_cfg_ = nullptr;
    }
    if (ctx_) {
        mpp_destroy(ctx_);
        ctx_ = nullptr;
        mpi_ = nullptr;
    }
    if (pkt_buf_) {
        mpp_buffer_put(pkt_buf_);
        pkt_buf_ = nullptr;
    }
    if (buf_grp_) {
        mpp_buffer_group_put(buf_grp_);
        buf_grp_ = nullptr;
    }
}

bool MppH264Encoder::AllocInputBuffer(MppBuffer* out_buf, std::string* err_msg) {
    if (!initialized_ || !buf_grp_ || !out_buf) {
        return SetError(err_msg, "Encoder not initialized or out_buf is null");
    }
    *out_buf = nullptr;
    MPP_RET ret = mpp_buffer_get(buf_grp_, out_buf, frame_size_);
    if (ret != MPP_OK || !*out_buf) {
        std::ostringstream oss;
        oss << "mpp_buffer_get(input_buf, " << frame_size_ << ") failed: ret=" << ret;
        return SetError(err_msg, oss.str());
    }
    return true;
}

void MppH264Encoder::ReleaseBuffer(MppBuffer* buf) {
    if (buf && *buf) {
        mpp_buffer_put(*buf);
        *buf = nullptr;
    }
}

bool MppH264Encoder::GetHeaderBytes(std::vector<uint8_t>* out_hdr, std::string* err_msg) {
    if (!initialized_ || !out_hdr) {
        return SetError(err_msg, "Encoder not initialized or out_hdr is null");
    }
    out_hdr->clear();

    MppPacket packet = nullptr;
    MPP_RET ret = mpp_packet_init_with_buffer(&packet, pkt_buf_);
    if (ret != MPP_OK || !packet) {
        return SetError(err_msg, "mpp_packet_init_with_buffer failed for SPS/PPS header");
    }
    mpp_packet_set_length(packet, 0);

    ret = mpi_->control(ctx_, MPP_ENC_GET_HDR_SYNC, packet);
    if (ret != MPP_OK) {
        mpp_packet_deinit(&packet);
        std::ostringstream oss;
        oss << "MPP_ENC_GET_HDR_SYNC failed: ret=" << ret;
        return SetError(err_msg, oss.str());
    }

    mpp_buffer_sync_ro_begin(pkt_buf_);
    const auto* ptr = static_cast<const uint8_t*>(mpp_packet_get_pos(packet));
    const size_t len = mpp_packet_get_length(packet);
    if (ptr && len > 0) {
        out_hdr->assign(ptr, ptr + len);
    }
    mpp_buffer_sync_ro_end(pkt_buf_);

    mpp_packet_deinit(&packet);
    return !out_hdr->empty() ? true : SetError(err_msg, "SPS/PPS header length is 0");
}

bool MppH264Encoder::EncodeFrame(MppBuffer input_buf,
                                 int64_t pts_us,
                                 bool eos,
                                 std::vector<uint8_t>* out_bytes,
                                 EncodedFrameInfo* out_info,
                                 std::string* err_msg) {
    if (!initialized_ || !input_buf || !out_bytes) {
        return SetError(err_msg, "Invalid arguments or encoder not initialized");
    }
    out_bytes->clear();

    MppFrame frame = nullptr;
    MPP_RET ret = mpp_frame_init(&frame);
    if (ret != MPP_OK || !frame) {
        return SetError(err_msg, "mpp_frame_init failed");
    }

    mpp_frame_set_width(frame, cfg_.width);
    mpp_frame_set_height(frame, cfg_.height);
    mpp_frame_set_hor_stride(frame, hor_stride_);
    mpp_frame_set_ver_stride(frame, ver_stride_);
    mpp_frame_set_fmt(frame, MPP_FMT_YUV420SP);
    mpp_frame_set_pts(frame, pts_us);
    mpp_frame_set_eos(frame, eos ? 1u : 0u);
    mpp_frame_set_buffer(frame, input_buf);

    MppPacket out_pkt = nullptr;
    ret = mpp_packet_init_with_buffer(&out_pkt, pkt_buf_);
    if (ret != MPP_OK || !out_pkt) {
        mpp_frame_deinit(&frame);
        return SetError(err_msg, "mpp_packet_init_with_buffer failed");
    }
    mpp_packet_set_length(out_pkt, 0);

    MppMeta meta = mpp_frame_get_meta(frame);
    mpp_meta_set_packet(meta, KEY_OUTPUT_PACKET, out_pkt);

    const int64_t t0_ns = NowMonotonicNs();

    ret = mpi_->encode_put_frame(ctx_, frame);
    if (ret != MPP_OK) {
        mpp_frame_deinit(&frame);
        mpp_packet_deinit(&out_pkt);
        std::ostringstream oss;
        oss << "encode_put_frame failed: ret=" << ret;
        return SetError(err_msg, oss.str());
    }
    mpp_frame_deinit(&frame);

    bool is_intra = false;
    RK_U32 eoi = 1;
    do {
        MppPacket packet = nullptr;
        ret = mpi_->encode_get_packet(ctx_, &packet);
        if (ret != MPP_OK || !packet) {
            std::ostringstream oss;
            oss << "encode_get_packet failed: ret=" << ret;
            return SetError(err_msg, oss.str());
        }

        MppBuffer pbuf = mpp_packet_get_buffer(packet);
        if (pbuf) {
            mpp_buffer_sync_ro_begin(pbuf);
        }
        const auto* ptr = static_cast<const uint8_t*>(mpp_packet_get_pos(packet));
        const size_t len = mpp_packet_get_length(packet);
        if (ptr && len > 0) {
            out_bytes->insert(out_bytes->end(), ptr, ptr + len);
        }
        if (pbuf) {
            mpp_buffer_sync_ro_end(pbuf);
        }

        if (mpp_packet_has_meta(packet)) {
            MppMeta pmeta = mpp_packet_get_meta(packet);
            RK_S32 intra_flag = 0;
            if (mpp_meta_get_s32(pmeta, KEY_OUTPUT_INTRA, &intra_flag) == MPP_OK && intra_flag != 0) {
                is_intra = true;
            }
        }

        eoi = mpp_packet_is_partition(packet) ? mpp_packet_is_eoi(packet) : 1u;
        mpp_packet_deinit(&packet);
    } while (!eoi);

    const int64_t t1_ns = NowMonotonicNs();

    if (out_info) {
        out_info->bytes = out_bytes->size();
        out_info->encode_ms = static_cast<double>(t1_ns - t0_ns) / 1e6;
        out_info->is_intra = is_intra;
    }
    return true;
}

}  // namespace rkpipe
