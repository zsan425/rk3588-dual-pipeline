#define MODULE_TAG "rkpipe_frame_pool"

#include "core/frame_pool.hpp"

#include <chrono>
#include <sstream>

namespace rkpipe {

namespace {
uint32_t Align16(uint32_t v) {
    return (v + 15u) & ~15u;
}
}  // namespace

std::shared_ptr<FramePool> FramePool::Create(uint32_t pool_size,
                                             uint32_t width,
                                             uint32_t height,
                                             std::string* err_msg) {
    std::shared_ptr<FramePool> pool(new FramePool());
    if (!pool->Init(pool_size, width, height, err_msg)) {
        return nullptr;
    }
    return pool;
}

bool FramePool::Init(uint32_t pool_size, uint32_t width, uint32_t height, std::string* err_msg) {
    if (pool_size == 0 || width == 0 || height == 0 || (width & 1u) || (height & 1u)) {
        if (err_msg) *err_msg = "Invalid FramePool arguments";
        return false;
    }

    width_ = width;
    height_ = height;
    hor_stride_ = Align16(width);
    ver_stride_ = Align16(height);
    frame_size_ = static_cast<size_t>(hor_stride_) * static_cast<size_t>(ver_stride_) * 3u / 2u;

    const MppBufferType buf_type = static_cast<MppBufferType>(
        MPP_BUFFER_TYPE_DMA_HEAP | MPP_BUFFER_FLAGS_CACHABLE | MPP_BUFFER_FLAGS_DMA32);

    MPP_RET ret = mpp_buffer_group_get_internal(&buf_grp_, buf_type);
    if (ret != MPP_OK || !buf_grp_) {
        if (err_msg) {
            std::ostringstream oss;
            oss << "FramePool mpp_buffer_group_get_internal failed: ret=" << ret;
            *err_msg = oss.str();
        }
        return false;
    }

    slots_.reserve(pool_size);
    free_ids_.reserve(pool_size);

    for (uint32_t i = 0; i < pool_size; ++i) {
        auto slot = std::make_unique<FrameSlot>();
        slot->slot_id = i;
        slot->width = width_;
        slot->height = height_;
        slot->hor_stride = hor_stride_;
        slot->ver_stride = ver_stride_;
        slot->buf_size = frame_size_;

        ret = mpp_buffer_get(buf_grp_, &slot->mpp_buf, frame_size_);
        if (ret != MPP_OK || !slot->mpp_buf) {
            if (err_msg) {
                std::ostringstream oss;
                oss << "FramePool mpp_buffer_get failed at slot " << i << ": ret=" << ret;
                *err_msg = oss.str();
            }
            return false;
        }
        slot->vir_addr = mpp_buffer_get_ptr(slot->mpp_buf);
        slot->dma_fd = mpp_buffer_get_fd(slot->mpp_buf);
        slot->leased.store(false, std::memory_order_relaxed);

        slots_.push_back(std::move(slot));
        free_ids_.push_back(i);
    }
    return true;
}

FramePool::~FramePool() {
    for (auto& slot : slots_) {
        if (slot && slot->mpp_buf) {
            mpp_buffer_put(slot->mpp_buf);
            slot->mpp_buf = nullptr;
        }
    }
    slots_.clear();
    if (buf_grp_) {
        mpp_buffer_group_put(buf_grp_);
        buf_grp_ = nullptr;
    }
}

FramePtr FramePool::WrapSlot(uint32_t slot_id) {
    FrameSlot* raw = slots_[slot_id].get();
    raw->seq = 0;
    raw->t_capture_ns = 0;
    raw->t_enqueued_ns = 0;
    raw->t_record_done_ns = 0;
    raw->t_infer_start_ns = 0;
    raw->t_infer_done_ns = 0;
    raw->leased.store(true, std::memory_order_release);

    // Custom deleter holds a weak_ptr to FramePool so releasing a FramePtr after pool destruction
    // never dereferences a dangling pointer.
    std::weak_ptr<FramePool> weak_pool = shared_from_this();
    return FramePtr(raw, [weak_pool, slot_id](FrameSlot* slot) {
        if (slot) {
            slot->leased.store(false, std::memory_order_release);
        }
        if (auto pool = weak_pool.lock()) {
            pool->ReturnSlot(slot_id);
        }
    });
}

void FramePool::ReturnSlot(uint32_t slot_id) {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        free_ids_.push_back(slot_id);
        ++released_;
    }
    cv_.notify_one();
}

FramePtr FramePool::TryAcquire() {
    uint32_t slot_id = 0;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (stopped_ || free_ids_.empty()) {
            ++exhausted_;
            return nullptr;
        }
        slot_id = free_ids_.back();
        free_ids_.pop_back();
        ++acquired_;
    }
    return WrapSlot(slot_id);
}

FramePtr FramePool::AcquireWait(int timeout_ms) {
    uint32_t slot_id = 0;
    {
        std::unique_lock<std::mutex> lk(mtx_);
        const bool ok = cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [this]() {
            return stopped_ || !free_ids_.empty();
        });
        if (!ok || stopped_ || free_ids_.empty()) {
            ++exhausted_;
            return nullptr;
        }
        slot_id = free_ids_.back();
        free_ids_.pop_back();
        ++acquired_;
    }
    return WrapSlot(slot_id);
}

void FramePool::Stop() {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        stopped_ = true;
    }
    cv_.notify_all();
}

FramePoolStats FramePool::GetStats() const {
    std::lock_guard<std::mutex> lk(mtx_);
    FramePoolStats s;
    s.total_slots = static_cast<uint32_t>(slots_.size());
    s.free_slots = static_cast<uint32_t>(free_ids_.size());
    s.acquired = acquired_;
    s.released = released_;
    s.exhausted = exhausted_;
    return s;
}

}  // namespace rkpipe
