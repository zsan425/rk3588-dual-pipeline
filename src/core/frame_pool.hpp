#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <rockchip/mpp_buffer.h>

namespace rkpipe {

struct FrameSlot {
    uint32_t slot_id = 0;
    uint64_t seq = 0;

    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t hor_stride = 0;
    uint32_t ver_stride = 0;

    MppBuffer mpp_buf = nullptr;
    void* vir_addr = nullptr;
    int dma_fd = -1;
    size_t buf_size = 0;

    // 5-point CLOCK_MONOTONIC timestamps (nanoseconds)
    int64_t t_capture_ns = 0;
    int64_t t_enqueued_ns = 0;
    int64_t t_record_done_ns = 0;
    int64_t t_infer_start_ns = 0;
    int64_t t_infer_done_ns = 0;

    std::atomic<bool> leased{false};
};

using FramePtr = std::shared_ptr<FrameSlot>;

struct FramePoolStats {
    uint32_t total_slots = 0;
    uint32_t free_slots = 0;
    uint64_t acquired = 0;
    uint64_t released = 0;
    uint64_t exhausted = 0;
};

// Fixed-size DMA32 cachable MppBuffer frame pool.
// Slots are allocated once at startup and recycled automatically via shared_ptr custom deleter
// when ALL branch consumers (record + infer) release their references.
class FramePool : public std::enable_shared_from_this<FramePool> {
public:
    static std::shared_ptr<FramePool> Create(uint32_t pool_size,
                                             uint32_t width,
                                             uint32_t height,
                                             std::string* err_msg = nullptr);

    ~FramePool();

    FramePool(const FramePool&) = delete;
    FramePool& operator=(const FramePool&) = delete;

    // Non-blocking acquire: returns nullptr immediately if all slots are currently leased.
    FramePtr TryAcquire();

    // Blocking acquire up to timeout_ms (returns nullptr on timeout or Stop()).
    FramePtr AcquireWait(int timeout_ms);

    void Stop();

    FramePoolStats GetStats() const;
    uint32_t hor_stride() const { return hor_stride_; }
    uint32_t ver_stride() const { return ver_stride_; }
    size_t frame_bytes() const { return frame_size_; }

private:
    FramePool() = default;
    bool Init(uint32_t pool_size, uint32_t width, uint32_t height, std::string* err_msg);
    void ReturnSlot(uint32_t slot_id);
    FramePtr WrapSlot(uint32_t slot_id);

    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t hor_stride_ = 0;
    uint32_t ver_stride_ = 0;
    size_t frame_size_ = 0;

    MppBufferGroup buf_grp_ = nullptr;
    std::vector<std::unique_ptr<FrameSlot>> slots_;

    mutable std::mutex mtx_;
    std::condition_variable cv_;
    std::vector<uint32_t> free_ids_;
    bool stopped_ = false;

    uint64_t acquired_ = 0;
    uint64_t released_ = 0;
    uint64_t exhausted_ = 0;
};

}  // namespace rkpipe
