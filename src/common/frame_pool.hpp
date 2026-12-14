#pragma once

#include <malloc.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace dualamd {

struct HostNv12Frame {
    uint8_t* alignedData = nullptr;
    size_t capacityBytes = 0;
    size_t uvOffsetBytes = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    std::atomic<uint32_t> refCount{ 0 };

    HostNv12Frame() = default;
    ~HostNv12Frame() { Free(); }

    HostNv12Frame(const HostNv12Frame&) = delete;
    HostNv12Frame& operator=(const HostNv12Frame&) = delete;

    void AddRef() {
        refCount.fetch_add(1, std::memory_order_relaxed);
    }

    void Free() {
        if (alignedData != nullptr) {
            _aligned_free(alignedData);
            alignedData = nullptr;
            capacityBytes = 0;
            uvOffsetBytes = 0;
        }
    }

    void Allocate(uint32_t w, uint32_t h) {
        Free();
        width = w;
        height = h;
        // Align both Y start and UV start to 64-byte cache lines for AVX2 streaming copy.
        const size_t yBytes = static_cast<size_t>(w) * static_cast<size_t>(h);
        uvOffsetBytes = (yBytes + 63u) & ~static_cast<size_t>(63u);
        const size_t uvBytes = static_cast<size_t>(w) * static_cast<size_t>(h / 2);
        capacityBytes = ((uvOffsetBytes + uvBytes) + 63u) & ~static_cast<size_t>(63u);
        alignedData = static_cast<uint8_t*>(_aligned_malloc(capacityBytes, 64));
    }

    uint8_t* YData() { return alignedData; }
    const uint8_t* YData() const { return alignedData; }

    uint8_t* UvData() { return alignedData + uvOffsetBytes; }
    const uint8_t* UvData() const { return alignedData + uvOffsetBytes; }

    uint32_t YStride() const { return width; }
    uint32_t UvStride() const { return width; }
};

class Nv12FramePool {
public:
    void Initialize(size_t count, uint32_t width, uint32_t height) {
        std::lock_guard<std::mutex> lock(mutex_);
        storage_.clear();
        freeList_.clear();
        storage_.reserve(count);
        freeList_.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            auto frame = std::make_unique<HostNv12Frame>();
            frame->Allocate(width, height);
            freeList_.push_back(frame.get());
            storage_.push_back(std::move(frame));
        }
    }

    HostNv12Frame* Acquire() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (freeList_.empty()) {
            return nullptr;
        }
        HostNv12Frame* f = freeList_.back();
        freeList_.pop_back();
        f->refCount.store(1, std::memory_order_relaxed);
        return f;
    }

    void Release(HostNv12Frame* frame) {
        if (frame == nullptr) {
            return;
        }
        if (frame->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            std::lock_guard<std::mutex> lock(mutex_);
            freeList_.push_back(frame);
        }
    }

    void Clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        freeList_.clear();
        storage_.clear();
    }

private:
    std::mutex mutex_;
    std::vector<std::unique_ptr<HostNv12Frame>> storage_;
    std::vector<HostNv12Frame*> freeList_;
};

// Bounded SPSC queue (default capacity = 4) with non-blocking TryPush for capture
// and low-CPU blocking PopWait for the encode submit thread.
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324) // intentional cache-line alignment padding
#endif
template <typename T, size_t Capacity = 4>
class BoundedSpscQueue {
public:
    static constexpr size_t kRingSize = Capacity + 1;

    bool TryPush(const T& item) {
        const size_t head = head_.load(std::memory_order_relaxed);
        const size_t next = (head + 1) % kRingSize;
        if (next == tail_.load(std::memory_order_acquire)) {
            return false; // Queue full -> caller drops newest frame without blocking
        }
        ring_[head] = item;
        head_.store(next, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lk(wakeMutex_);
            ++wakeSeq_;
        }
        wakeCv_.notify_one();
        return true;
    }

    bool TryPop(T& outItem) {
        const size_t tail = tail_.load(std::memory_order_relaxed);
        if (tail == head_.load(std::memory_order_acquire)) {
            return false;
        }
        outItem = ring_[tail];
        tail_.store((tail + 1) % kRingSize, std::memory_order_release);
        return true;
    }

    // Blocks until an item is popped or the queue is closed and empty.
    bool PopWait(T& outItem) {
        for (;;) {
            if (TryPop(outItem)) {
                return true;
            }
            if (closed_.load(std::memory_order_acquire)) {
                return TryPop(outItem);
            }
            std::unique_lock<std::mutex> lk(wakeMutex_);
            wakeCv_.wait(lk, [&]() {
                return head_.load(std::memory_order_acquire) != tail_.load(std::memory_order_relaxed) ||
                       closed_.load(std::memory_order_acquire);
            });
        }
    }

    void Close() {
        closed_.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lk(wakeMutex_);
            ++wakeSeq_;
        }
        wakeCv_.notify_all();
    }

    void Reset() {
        head_.store(0, std::memory_order_relaxed);
        tail_.store(0, std::memory_order_relaxed);
        closed_.store(false, std::memory_order_release);
    }

    size_t SizeApprox() const {
        const size_t h = head_.load(std::memory_order_acquire);
        const size_t t = tail_.load(std::memory_order_acquire);
        return (h >= t) ? (h - t) : (kRingSize - t + h);
    }

private:
    std::array<T, kRingSize> ring_{};
    alignas(64) std::atomic<size_t> head_{ 0 };
    alignas(64) std::atomic<size_t> tail_{ 0 };
    alignas(64) std::atomic<bool> closed_{ false };
    std::mutex wakeMutex_;
    std::condition_variable wakeCv_;
    uint64_t wakeSeq_ = 0;
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

struct QueuedVideoFrame {
    HostNv12Frame* frame = nullptr;
    int64_t pts100ns = 0;
    int64_t duration100ns = 0;
    uint64_t frameIndex = 0;
};

inline constexpr size_t kFrameQueueCapacity = 12; // 200 ms burst shock-absorber at 60 fps
using Nv12FrameQueue = BoundedSpscQueue<QueuedVideoFrame, kFrameQueueCapacity>;

} // namespace dualamd
