#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <utility>

namespace rkpipe {

struct QueueStats {
    size_t capacity = 0;
    size_t current_depth = 0;
    size_t max_depth = 0;
    uint64_t pushed = 0;
    uint64_t popped = 0;
    uint64_t dropped_old = 0;
    uint64_t dropped_new = 0;
    uint64_t cleared = 0;
};

template <typename T>
class BoundedQueue {
public:
    explicit BoundedQueue(size_t capacity) : capacity_(capacity > 0 ? capacity : 1) {}

    // Blocking push (for Record branch: preserve continuity, wait for consumer if full).
    // Returns false only if the queue is closed.
    bool PushWait(T item) {
        std::unique_lock<std::mutex> lk(mtx_);
        cv_not_full_.wait(lk, [this]() { return closed_ || q_.size() < capacity_; });
        if (closed_) {
            return false;
        }
        q_.push_back(std::move(item));
        ++pushed_;
        if (q_.size() > max_depth_) {
            max_depth_ = q_.size();
        }
        lk.unlock();
        cv_not_empty_.notify_one();
        return true;
    }

    // Non-blocking push that drops the oldest UNCONSUMED queued item when full
    // (for Infer branch: bound latency & cap slot occupancy at capacity + 1 in-flight).
    bool PushDropOldest(T item, bool* dropped_old_out = nullptr) {
        T evicted{};
        bool did_evict = false;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (closed_) {
                return false;
            }
            if (q_.size() >= capacity_) {
                // Move evicted item out so its destructor (e.g. FramePool ReturnSlot)
                // runs AFTER releasing BoundedQueue::mtx_ (prevents nested locking).
                evicted = std::move(q_.front());
                q_.pop_front();
                ++dropped_old_;
                did_evict = true;
            }
            q_.push_back(std::move(item));
            ++pushed_;
            if (q_.size() > max_depth_) {
                max_depth_ = q_.size();
            }
        }
        if (dropped_old_out) {
            *dropped_old_out = did_evict;
        }
        cv_not_empty_.notify_one();
        // `evicted` goes out of scope here, cleanly releasing its FramePool refcount lock-free of mtx_.
        return true;
    }

    // Blocking pop: waits until an item is available, or returns false once closed AND drained.
    bool PopWait(T* out) {
        std::unique_lock<std::mutex> lk(mtx_);
        cv_not_empty_.wait(lk, [this]() { return closed_ || !q_.empty(); });
        if (q_.empty()) {
            return false;
        }
        *out = std::move(q_.front());
        q_.pop_front();
        ++popped_;
        lk.unlock();
        cv_not_full_.notify_one();
        return true;
    }

    // Close queue: unblocks all waiters. Existing items remain drainable by PopWait().
    void Close() {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            closed_ = true;
        }
        cv_not_empty_.notify_all();
        cv_not_full_.notify_all();
    }

    // Discard any remaining queued items (useful for Infer branch on shutdown).
    void Clear() {
        std::deque<T> junk;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            junk.swap(q_);
            cleared_ += junk.size();
        }
        cv_not_full_.notify_all();
        // `junk` destroyed outside mtx_.
    }

    QueueStats GetStats() const {
        std::lock_guard<std::mutex> lk(mtx_);
        QueueStats s;
        s.capacity = capacity_;
        s.current_depth = q_.size();
        s.max_depth = max_depth_;
        s.pushed = pushed_;
        s.popped = popped_;
        s.dropped_old = dropped_old_;
        s.dropped_new = dropped_new_;
        s.cleared = cleared_;
        return s;
    }

private:
    const size_t capacity_;
    mutable std::mutex mtx_;
    std::condition_variable cv_not_empty_;
    std::condition_variable cv_not_full_;
    std::deque<T> q_;
    bool closed_ = false;

    size_t max_depth_ = 0;
    uint64_t pushed_ = 0;
    uint64_t popped_ = 0;
    uint64_t dropped_old_ = 0;
    uint64_t dropped_new_ = 0;
    uint64_t cleared_ = 0;
};

}  // namespace rkpipe
