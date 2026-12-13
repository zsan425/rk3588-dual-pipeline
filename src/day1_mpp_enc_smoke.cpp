#define MODULE_TAG "day1_smoke"

#include "codec/mpp_h264_encoder.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <string>
#include <vector>

namespace {

// Fill a deterministic moving color-bar pattern directly in NV12 (YUV420SP) layout
// respecting aligned hor_stride and ver_stride (critical for 1080 -> 1088 on RK3588).
void FillSyntheticNv12(uint8_t* base,
                       uint32_t width,
                       uint32_t height,
                       uint32_t hor_stride,
                       uint32_t ver_stride,
                       uint32_t frame_idx) {
    uint8_t* y_plane = base;
    uint8_t* uv_plane = base + static_cast<size_t>(hor_stride) * static_cast<size_t>(ver_stride);

    const uint32_t bar_shift = (frame_idx * 16u) % width;
    for (uint32_t y = 0; y < height; ++y) {
        uint8_t* row = y_plane + static_cast<size_t>(y) * hor_stride;
        for (uint32_t x = 0; x < width; ++x) {
            const uint32_t band = ((x + bar_shift) * 8u / width) & 7u;
            const uint8_t luma = static_cast<uint8_t>(32u + band * 28u);
            row[x] = luma;
        }
        if (hor_stride > width) {
            std::memset(row + width, 16, hor_stride - width);
        }
    }
    if (ver_stride > height) {
        std::memset(y_plane + static_cast<size_t>(height) * hor_stride,
                    16,
                    static_cast<size_t>(ver_stride - height) * hor_stride);
    }

    // Moving white bar marker to make motion unmistakably visible in playback
    const uint32_t box_w = 120;
    const uint32_t box_h = 80;
    const uint32_t box_x = (frame_idx * 18u) % (width - box_w);
    const uint32_t box_y = (height - box_h) / 2u;
    for (uint32_t y = box_y; y < box_y + box_h; ++y) {
        std::memset(y_plane + static_cast<size_t>(y) * hor_stride + box_x, 235, box_w);
    }

    const uint32_t uv_h = height / 2u;
    const uint32_t uv_ver_stride = ver_stride / 2u;
    const uint8_t u_val = static_cast<uint8_t>(64u + ((frame_idx * 3u) & 127u));
    const uint8_t v_val = static_cast<uint8_t>(192u - ((frame_idx * 3u) & 127u));
    for (uint32_t y = 0; y < uv_h; ++y) {
        uint8_t* row = uv_plane + static_cast<size_t>(y) * hor_stride;
        for (uint32_t x = 0; x < width; x += 2) {
            row[x] = u_val;
            row[x + 1] = v_val;
        }
        if (hor_stride > width) {
            std::memset(row + width, 128, hor_stride - width);
        }
    }
    if (uv_ver_stride > uv_h) {
        std::memset(uv_plane + static_cast<size_t>(uv_h) * hor_stride,
                    128,
                    static_cast<size_t>(uv_ver_stride - uv_h) * hor_stride);
    }
}

double Percentile(std::vector<double> vals, double p) {
    if (vals.empty()) return 0.0;
    std::sort(vals.begin(), vals.end());
    const size_t idx = static_cast<size_t>(p * static_cast<double>(vals.size() - 1));
    return vals[idx];
}

}  // namespace

int main(int argc, char** argv) {
    rkpipe::H264EncoderConfig cfg;
    uint32_t num_frames = 90;
    std::string out_path = "smoke_1080p.h264";

    if (argc >= 3) {
        cfg.width = static_cast<uint32_t>(std::strtoul(argv[1], nullptr, 10));
        cfg.height = static_cast<uint32_t>(std::strtoul(argv[2], nullptr, 10));
    }
    if (argc >= 4) {
        num_frames = static_cast<uint32_t>(std::strtoul(argv[3], nullptr, 10));
    }
    if (argc >= 5) {
        out_path = argv[4];
    }

    rkpipe::MppH264Encoder encoder;
    std::string err;
    if (!encoder.Init(cfg, &err)) {
        std::cerr << "[FAIL] Encoder Init: " << err << "\n";
        return 1;
    }

    std::cout << "[INFO] RK3588 MPP H.264 encoder ready: "
              << encoder.width() << "x" << encoder.height()
              << " (hor_stride=" << encoder.hor_stride()
              << ", ver_stride=" << encoder.ver_stride()
              << ", nv12_bytes=" << encoder.frame_buffer_bytes() << ")\n";

    MppBuffer input_buf = nullptr;
    if (!encoder.AllocInputBuffer(&input_buf, &err)) {
        std::cerr << "[FAIL] AllocInputBuffer: " << err << "\n";
        return 1;
    }

    std::cout << "[INFO] Allocated DMA32 input MppBuffer: fd=" << mpp_buffer_get_fd(input_buf)
              << ", size=" << mpp_buffer_get_size(input_buf) << "\n";

    std::ofstream ofs(out_path, std::ios::binary | std::ios::trunc);
    if (!ofs) {
        std::cerr << "[FAIL] Cannot open output file: " << out_path << "\n";
        encoder.ReleaseBuffer(&input_buf);
        return 1;
    }

    std::vector<uint8_t> hdr;
    if (!encoder.GetHeaderBytes(&hdr, &err)) {
        std::cerr << "[FAIL] GetHeaderBytes: " << err << "\n";
        encoder.ReleaseBuffer(&input_buf);
        return 1;
    }
    ofs.write(reinterpret_cast<const char*>(hdr.data()), static_cast<std::streamsize>(hdr.size()));
    std::cout << "[INFO] Wrote SPS/PPS header: " << hdr.size() << " bytes\n";

    std::vector<uint8_t> pkt_bytes;
    pkt_bytes.reserve(256 * 1024);
    std::vector<double> lat_ms;
    lat_ms.reserve(num_frames);

    size_t total_stream_bytes = hdr.size();
    uint32_t intra_count = 0;

    for (uint32_t i = 0; i < num_frames; ++i) {
        // Bracket CPU writes with explicit cache sync on DMA32 cachable MppBuffer
        mpp_buffer_sync_begin(input_buf);
        auto* ptr = static_cast<uint8_t*>(mpp_buffer_get_ptr(input_buf));
        FillSyntheticNv12(ptr, encoder.width(), encoder.height(),
                          encoder.hor_stride(), encoder.ver_stride(), i);
        mpp_buffer_sync_end(input_buf);

        rkpipe::EncodedFrameInfo info{};
        const int64_t pts_us = static_cast<int64_t>(i) * (1'000'000LL / cfg.fps);
        const bool is_last = (i + 1u == num_frames);
        if (!encoder.EncodeFrame(input_buf, pts_us, is_last, &pkt_bytes, &info, &err)) {
            std::cerr << "[FAIL] EncodeFrame #" << i << ": " << err << "\n";
            encoder.ReleaseBuffer(&input_buf);
            return 1;
        }

        ofs.write(reinterpret_cast<const char*>(pkt_bytes.data()),
                  static_cast<std::streamsize>(pkt_bytes.size()));
        total_stream_bytes += info.bytes;
        lat_ms.push_back(info.encode_ms);
        if (info.is_intra) {
            ++intra_count;
        }
    }

    ofs.flush();
    encoder.ReleaseBuffer(&input_buf);
    encoder.Shutdown();

    const double sum_ms = std::accumulate(lat_ms.begin(), lat_ms.end(), 0.0);
    const double avg_ms = sum_ms / static_cast<double>(lat_ms.size());
    const double p50 = Percentile(lat_ms, 0.50);
    const double p95 = Percentile(lat_ms, 0.95);
    const double p99 = Percentile(lat_ms, 0.99);
    const double max_ms = *std::max_element(lat_ms.begin(), lat_ms.end());
    const double min_ms = *std::min_element(lat_ms.begin(), lat_ms.end());
    const double duration_s = static_cast<double>(num_frames) / static_cast<double>(cfg.fps);
    const double avg_kbps = (static_cast<double>(total_stream_bytes) * 8.0 / 1000.0) / duration_s;

    std::cout << std::fixed << std::setprecision(2)
              << "\n=== Day 1 RK3588 MPP H.264 Smoke Summary ===\n"
              << "Output file      : " << out_path << "\n"
              << "Frames encoded   : " << num_frames << " (IDR/Intra frames: " << intra_count << ")\n"
              << "Total stream size: " << total_stream_bytes << " bytes (avg " << avg_kbps << " kbps @ " << cfg.fps << " fps)\n"
              << "HW encode latency: min=" << min_ms << " ms | avg=" << avg_ms
              << " ms | P50=" << p50 << " ms | P95=" << p95
              << " ms | P99=" << p99 << " ms | max=" << max_ms << " ms\n"
              << "Max HW throughput: " << (1000.0 / avg_ms) << " fps (encode stage only)\n";

    return 0;
}
