#define MODULE_TAG "day2_bench"

#include "codec/mpp_h264_encoder.hpp"
#include "core/bounded_queue.hpp"
#include "core/frame_pool.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

namespace {

int64_t NowMonotonicNs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000LL + static_cast<int64_t>(ts.tv_nsec);
}

void SleepUntilMonotonicNs(int64_t target_ns) {
    timespec ts{};
    ts.tv_sec = static_cast<time_t>(target_ns / 1'000'000'000LL);
    ts.tv_nsec = static_cast<long>(target_ns % 1'000'000'000LL);
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {
    }
}

double Percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const size_t idx = static_cast<size_t>(p * static_cast<double>(v.size() - 1));
    return v[idx];
}

// Fast deterministic NV12 writer with sequence watermark embedded in first & last scanlines
// so the infer thread can verify zero torn-read (no overwrite while reading!).
void FillDeterministicNv12(rkpipe::FrameSlot& slot, uint64_t seq) {
    auto* base = static_cast<uint8_t*>(slot.vir_addr);
    const size_t y_bytes = static_cast<size_t>(slot.hor_stride) * static_cast<size_t>(slot.ver_stride);
    const size_t uv_bytes = y_bytes / 2u;

    const uint8_t tag = static_cast<uint8_t>((seq * 37u + 19u) & 0xFFu);
    // Write top & bottom halves with deterministic seq-derived pattern for torn-read detection
    std::memset(base, static_cast<int>(tag), y_bytes);
    std::memset(base + y_bytes, static_cast<int>(tag ^ 0x5Au), uv_bytes);

    // Embed 64-bit seq in first row and last active Y row
    std::memcpy(base, &seq, sizeof(seq));
    std::memcpy(base + static_cast<size_t>(slot.height - 1u) * slot.hor_stride, &seq, sizeof(seq));
}

// Simulates slow AI inference: reads top half, sleeps infer_ms, then verifies bottom half
// still belongs to the EXACT SAME seq (detects torn read / premature buffer reuse!).
bool SimulateSlowInferAndVerify(const rkpipe::FrameSlot& slot, int infer_ms) {
    mpp_buffer_sync_ro_begin(slot.mpp_buf);
    const auto* base = static_cast<const uint8_t*>(slot.vir_addr);
    uint64_t top_seq = 0;
    std::memcpy(&top_seq, base, sizeof(top_seq));
    const uint8_t expected_tag = static_cast<uint8_t>((slot.seq * 37u + 19u) & 0xFFu);
    const uint8_t top_sample = base[sizeof(uint64_t) + 64];
    mpp_buffer_sync_ro_end(slot.mpp_buf);

    if (infer_ms > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(infer_ms));
    }

    mpp_buffer_sync_ro_begin(slot.mpp_buf);
    uint64_t bot_seq = 0;
    std::memcpy(&bot_seq, base + static_cast<size_t>(slot.height - 1u) * slot.hor_stride, sizeof(bot_seq));
    const uint8_t bot_sample = base[static_cast<size_t>(slot.height - 1u) * slot.hor_stride + sizeof(uint64_t) + 64];
    mpp_buffer_sync_ro_end(slot.mpp_buf);

    return (top_seq == slot.seq) && (bot_seq == slot.seq) &&
           (top_sample == expected_tag) && (bot_sample == expected_tag);
}

struct BenchConfig {
    std::string mode = "dual";  // "serial" or "dual"
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t fps = 30;
    uint32_t duration_sec = 5;  // 5s @ 30fps = 150 scheduled frames
    uint32_t pool_size = 6;
    size_t rec_q_cap = 3;
    size_t inf_q_cap = 1;
    int infer_ms = 80;
    std::string out_h264 = "build/day2_out.h264";
};

bool ParseArgs(int argc, char** argv, BenchConfig& cfg) {
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next_val = [&](const char* name) -> std::string {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for " << name << "\n";
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--mode") cfg.mode = next_val("--mode");
        else if (a == "--fps") cfg.fps = static_cast<uint32_t>(std::strtoul(next_val("--fps").c_str(), nullptr, 10));
        else if (a == "--sec") cfg.duration_sec = static_cast<uint32_t>(std::strtoul(next_val("--sec").c_str(), nullptr, 10));
        else if (a == "--pool") cfg.pool_size = static_cast<uint32_t>(std::strtoul(next_val("--pool").c_str(), nullptr, 10));
        else if (a == "--rec-q") cfg.rec_q_cap = static_cast<size_t>(std::strtoul(next_val("--rec-q").c_str(), nullptr, 10));
        else if (a == "--inf-q") cfg.inf_q_cap = static_cast<size_t>(std::strtoul(next_val("--inf-q").c_str(), nullptr, 10));
        else if (a == "--infer-ms") cfg.infer_ms = std::atoi(next_val("--infer-ms").c_str());
        else if (a == "--out") cfg.out_h264 = next_val("--out");
        else {
            std::cerr << "Unknown arg: " << a << "\n";
            return false;
        }
    }
    return (cfg.mode == "serial" || cfg.mode == "dual");
}

int RunSerial(const BenchConfig& cfg) {
    rkpipe::H264EncoderConfig enc_cfg;
    enc_cfg.width = cfg.width;
    enc_cfg.height = cfg.height;
    enc_cfg.fps = cfg.fps;
    enc_cfg.gop = cfg.fps;

    rkpipe::MppH264Encoder encoder;
    std::string err;
    if (!encoder.Init(enc_cfg, &err)) {
        std::cerr << "[FAIL] Encoder init: " << err << "\n";
        return 1;
    }

    auto pool = rkpipe::FramePool::Create(1, cfg.width, cfg.height, &err);
    if (!pool) {
        std::cerr << "[FAIL] FramePool create: " << err << "\n";
        return 1;
    }

    std::ofstream ofs(cfg.out_h264, std::ios::binary | std::ios::trunc);
    std::vector<uint8_t> hdr, pkt;
    if (!encoder.GetHeaderBytes(&hdr, &err)) {
        std::cerr << "[FAIL] Header: " << err << "\n";
        return 1;
    }
    ofs.write(reinterpret_cast<const char*>(hdr.data()), static_cast<std::streamsize>(hdr.size()));

    const int64_t period_ns = 1'000'000'000LL / cfg.fps;
    const int64_t start_ns = NowMonotonicNs();
    const int64_t end_ns = start_ns + static_cast<int64_t>(cfg.duration_sec) * 1'000'000'000LL;
    const uint64_t expected_frames = static_cast<uint64_t>(cfg.fps) * cfg.duration_sec;

    uint64_t captured = 0;
    uint64_t missed_camera_frames = 0;
    uint64_t torn_reads = 0;
    std::vector<double> enc_ms_list, infer_age_ms_list;

    int64_t next_tick_ns = start_ns;
    while (NowMonotonicNs() < end_ns) {
        const int64_t now = NowMonotonicNs();
        if (now < next_tick_ns) {
            SleepUntilMonotonicNs(next_tick_ns);
        } else if (now - next_tick_ns >= period_ns) {
            // Camera sensor ticks missed while serial loop was blocked by slow infer!
            const uint64_t skipped = static_cast<uint64_t>((now - next_tick_ns) / period_ns);
            missed_camera_frames += skipped;
            next_tick_ns += static_cast<int64_t>(skipped) * period_ns;
        }

        auto frame = pool->TryAcquire();
        if (!frame) break;
        frame->seq = captured + missed_camera_frames;
        frame->t_capture_ns = NowMonotonicNs();

        mpp_buffer_sync_begin(frame->mpp_buf);
        FillDeterministicNv12(*frame, frame->seq);
        mpp_buffer_sync_end(frame->mpp_buf);

        rkpipe::EncodedFrameInfo einfo{};
        if (!encoder.EncodeFrame(frame->mpp_buf,
                                 static_cast<int64_t>(captured) * (1'000'000LL / cfg.fps),
                                 false, &pkt, &einfo, &err)) {
            std::cerr << "[FAIL] Serial EncodeFrame: " << err << "\n";
            return 1;
        }
        ofs.write(reinterpret_cast<const char*>(pkt.data()), static_cast<std::streamsize>(pkt.size()));
        enc_ms_list.push_back(einfo.encode_ms);

        if (!SimulateSlowInferAndVerify(*frame, cfg.infer_ms)) {
            ++torn_reads;
        }
        const int64_t done_ns = NowMonotonicNs();
        infer_age_ms_list.push_back(static_cast<double>(done_ns - frame->t_capture_ns) / 1e6);

        ++captured;
        next_tick_ns += period_ns;
    }

    const double actual_sec = static_cast<double>(NowMonotonicNs() - start_ns) / 1e9;
    std::cout << std::fixed << std::setprecision(2)
              << "\n=== [MODE: SERIAL BASELINE] (infer=" << cfg.infer_ms << "ms, target=" << cfg.fps << "fps x " << cfg.duration_sec << "s) ===\n"
              << "Expected camera frames : " << expected_frames << "\n"
              << "Recorded H.264 frames  : " << captured << " (effective " << (captured / actual_sec) << " fps)\n"
              << "Missed camera frames   : " << missed_camera_frames << "  <-- RECORDING BROKEN BY SLOW INFER!\n"
              << "MPP HW encode latency  : P50=" << Percentile(enc_ms_list, 0.50) << " ms | P99=" << Percentile(enc_ms_list, 0.99) << " ms\n"
              << "Infer frame age        : P50=" << Percentile(infer_age_ms_list, 0.50) << " ms | P99=" << Percentile(infer_age_ms_list, 0.99) << " ms\n"
              << "Torn reads detected    : " << torn_reads << "\n";
    return 0;
}

int RunDual(const BenchConfig& cfg) {
    rkpipe::H264EncoderConfig enc_cfg;
    enc_cfg.width = cfg.width;
    enc_cfg.height = cfg.height;
    enc_cfg.fps = cfg.fps;
    enc_cfg.gop = cfg.fps;

    rkpipe::MppH264Encoder encoder;
    std::string err;
    if (!encoder.Init(enc_cfg, &err)) {
        std::cerr << "[FAIL] Encoder init: " << err << "\n";
        return 1;
    }

    auto pool = rkpipe::FramePool::Create(cfg.pool_size, cfg.width, cfg.height, &err);
    if (!pool) {
        std::cerr << "[FAIL] FramePool create: " << err << "\n";
        return 1;
    }

    std::ofstream ofs(cfg.out_h264, std::ios::binary | std::ios::trunc);
    std::vector<uint8_t> hdr;
    if (!encoder.GetHeaderBytes(&hdr, &err)) {
        std::cerr << "[FAIL] Header: " << err << "\n";
        return 1;
    }
    ofs.write(reinterpret_cast<const char*>(hdr.data()), static_cast<std::streamsize>(hdr.size()));

    rkpipe::BoundedQueue<rkpipe::FramePtr> rec_q(cfg.rec_q_cap);
    rkpipe::BoundedQueue<rkpipe::FramePtr> inf_q(cfg.inf_q_cap);

    std::atomic<bool> fatal_err{false};
    uint64_t rec_frames = 0;
    uint64_t rec_seq_gaps = 0;
    uint64_t inf_frames = 0;
    uint64_t torn_reads = 0;
    std::vector<double> enc_ms_list;
    std::vector<double> rec_e2e_ms_list;
    std::vector<double> infer_age_ms_list;

    // Thread 2: Record branch (continuous H.264 encoding via RKMPP, drains queue cleanly on shutdown)
    std::thread record_thread([&]() {
        std::vector<uint8_t> pkt;
        pkt.reserve(256 * 1024);
        uint64_t expected_seq = 0;
        bool has_prev = false;

        rkpipe::FramePtr frame;
        while (rec_q.PopWait(&frame)) {
            if (has_prev && frame->seq != expected_seq) {
                rec_seq_gaps += (frame->seq - expected_seq);
            }
            expected_seq = frame->seq + 1;
            has_prev = true;

            rkpipe::EncodedFrameInfo einfo{};
            std::string enc_err;
            const int64_t pts_us = static_cast<int64_t>(frame->seq) * (1'000'000LL / cfg.fps);
            if (!encoder.EncodeFrame(frame->mpp_buf, pts_us, false, &pkt, &einfo, &enc_err)) {
                std::cerr << "[FAIL] Record EncodeFrame seq=" << frame->seq << ": " << enc_err << "\n";
                fatal_err.store(true);
                break;
            }
            ofs.write(reinterpret_cast<const char*>(pkt.data()), static_cast<std::streamsize>(pkt.size()));
            frame->t_record_done_ns = NowMonotonicNs();
            enc_ms_list.push_back(einfo.encode_ms);
            rec_e2e_ms_list.push_back(static_cast<double>(frame->t_record_done_ns - frame->t_capture_ns) / 1e6);
            ++rec_frames;
            // Release record branch's shared_ptr immediately so slot returns as soon as infer is also done
            frame.reset();
        }
        ofs.flush();
    });

    // Thread 3: Inference branch (slow consumer, verifies zero torn read over entire infer_ms window)
    std::thread infer_thread([&]() {
        rkpipe::FramePtr frame;
        while (inf_q.PopWait(&frame)) {
            frame->t_infer_start_ns = NowMonotonicNs();
            if (!SimulateSlowInferAndVerify(*frame, cfg.infer_ms)) {
                ++torn_reads;
            }
            frame->t_infer_done_ns = NowMonotonicNs();
            infer_age_ms_list.push_back(static_cast<double>(frame->t_infer_done_ns - frame->t_capture_ns) / 1e6);
            ++inf_frames;
            frame.reset();
        }
    });

    // Thread 1 (main): Capture loop paced at exact camera FPS (30fps = 33.33ms/frame)
    const uint64_t total_scheduled = static_cast<uint64_t>(cfg.fps) * cfg.duration_sec;
    const int64_t period_ns = 1'000'000'000LL / cfg.fps;
    const int64_t start_ns = NowMonotonicNs();
    uint64_t captured = 0;
    uint64_t pool_starved_drops = 0;

    for (uint64_t seq = 0; seq < total_scheduled && !fatal_err.load(); ++seq) {
        const int64_t tick_ns = start_ns + static_cast<int64_t>(seq) * period_ns;
        SleepUntilMonotonicNs(tick_ns);

        // Non-blocking TryAcquire models a real 30fps camera sensor that cannot stop time:
        // if no free slot exists when the camera frame arrives, the frame is dropped!
        auto frame = pool->TryAcquire();
        if (!frame) {
            ++pool_starved_drops;
            continue;
        }

        frame->seq = seq;
        frame->t_capture_ns = NowMonotonicNs();

        mpp_buffer_sync_begin(frame->mpp_buf);
        FillDeterministicNv12(*frame, seq);
        mpp_buffer_sync_end(frame->mpp_buf);

        frame->t_enqueued_ns = NowMonotonicNs();

        // Dispatch SAME zero-copy FramePtr to both branches:
        // - Infer branch: PushDropOldest (evicts stale unconsumed frame, caps slot usage at inf_q_cap + 1)
        // - Record branch: PushWait (preserves continuity)
        inf_q.PushDropOldest(frame);
        rec_q.PushWait(std::move(frame));
        ++captured;
    }

    const double capture_elapsed_s = static_cast<double>(NowMonotonicNs() - start_ns) / 1e9;

    // Graceful shutdown:
    // 1. Close record queue -> record_thread drains ALL queued frames so no tail frames are lost.
    // 2. Clear & close infer queue -> infer_thread finishes current in-flight frame and exits cleanly.
    rec_q.Close();
    inf_q.Clear();
    inf_q.Close();

    record_thread.join();
    infer_thread.join();

    const auto pstats = pool->GetStats();
    const auto rstats = rec_q.GetStats();
    const auto istats = inf_q.GetStats();

    const bool inv_pool_balanced = (pstats.acquired == pstats.released) && (pstats.free_slots == pstats.total_slots);
    const bool inv_rec_exact = (rec_frames == captured);
    const bool inv_inf_balanced = (istats.pushed == istats.popped + istats.dropped_old + istats.cleared);
    const bool inv_zero_torn = (torn_reads == 0);

    std::cout << std::fixed << std::setprecision(2)
              << "\n=== [MODE: DUAL-BRANCH] (pool=" << cfg.pool_size
              << ", rec_q=" << cfg.rec_q_cap
              << ", inf_q=" << cfg.inf_q_cap
              << ", infer=" << cfg.infer_ms << "ms) ===\n"
              << "Scheduled camera frames: " << total_scheduled << " (" << capture_elapsed_s << " s)\n"
              << "Pool-starved drops     : " << pool_starved_drops << " (pool exhausted=" << pstats.exhausted << ")\n"
              << "Recorded H.264 frames  : " << rec_frames << " / " << total_scheduled
              << " (seq gaps=" << rec_seq_gaps << ", rec_q max_depth=" << rstats.max_depth << ")\n"
              << "MPP HW encode latency  : P50=" << Percentile(enc_ms_list, 0.50)
              << " ms | P99=" << Percentile(enc_ms_list, 0.99) << " ms\n"
              << "Record end-to-end lat  : P50=" << Percentile(rec_e2e_ms_list, 0.50)
              << " ms | P99=" << Percentile(rec_e2e_ms_list, 0.99) << " ms\n"
              << "Infer frames processed : " << inf_frames
              << " | dropped_old=" << istats.dropped_old
              << " | cleared_on_stop=" << istats.cleared
              << " (inf_q max_depth=" << istats.max_depth << ")\n"
              << "Infer frame age (P50/99): P50=" << Percentile(infer_age_ms_list, 0.50)
              << " ms | P99=" << Percentile(infer_age_ms_list, 0.99) << " ms\n"
              << "Torn reads detected    : " << torn_reads << "\n"
              << "Pool accounting        : acquired=" << pstats.acquired
              << ", released=" << pstats.released
              << ", free=" << pstats.free_slots << "/" << pstats.total_slots << "\n"
              << "Invariants             : pool_balanced=" << (inv_pool_balanced ? "PASS" : "FAIL")
              << " | rec_exact=" << (inv_rec_exact ? "PASS" : "FAIL")
              << " | inf_balanced=" << (inv_inf_balanced ? "PASS" : "FAIL")
              << " | zero_torn=" << (inv_zero_torn ? "PASS" : "FAIL") << "\n";

    return (fatal_err.load() || !inv_pool_balanced || !inv_rec_exact || !inv_inf_balanced || !inv_zero_torn) ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    BenchConfig cfg;
    if (!ParseArgs(argc, argv, cfg)) {
        std::cerr << "Usage: day2_dual_bench [--mode serial|dual] [--fps 30] [--sec 5] "
                     "[--pool 6] [--rec-q 3] [--inf-q 1] [--infer-ms 80] [--out path.h264]\n";
        return 2;
    }
    return (cfg.mode == "serial") ? RunSerial(cfg) : RunDual(cfg);
}
