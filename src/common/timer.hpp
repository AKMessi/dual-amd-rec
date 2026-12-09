#pragma once

#include "common/hr_util.hpp"

#include <Windows.h>
#include <cstdint>

namespace dualamd {

class QpcClock {
public:
    QpcClock() {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        freq_ = f.QuadPart > 0 ? f.QuadPart : 10'000'000LL;
    }

    int64_t NowRaw() const {
        LARGE_INTEGER c{};
        QueryPerformanceCounter(&c);
        return c.QuadPart;
    }

    int64_t RawTo100ns(int64_t ticks) const {
        int64_t sec = ticks / freq_;
        int64_t rem = ticks % freq_;
        return sec * 10'000'000LL + (rem * 10'000'000LL) / freq_;
    }

    int64_t Now100ns() const {
        return RawTo100ns(NowRaw());
    }

    double DeltaMs(int64_t startRaw, int64_t endRaw) const {
        return static_cast<double>(endRaw - startRaw) * 1000.0 / static_cast<double>(freq_);
    }

    int64_t Frequency() const { return freq_; }

private:
    int64_t freq_ = 10'000'000LL;
};

class HighResWaitableTimer {
public:
    HighResWaitableTimer() = default;

    bool Initialize(std::string& errorOut) {
        HANDLE h = CreateWaitableTimerExW(
            nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (h == nullptr) {
            // Fallback for older OS builds
            h = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
        }
        if (h == nullptr) {
            errorOut = "CreateWaitableTimerExW failed (Win32 error " +
                       std::to_string(GetLastError()) + ")";
            return false;
        }
        timer_.Reset(h);
        return true;
    }

    // Sleeps for relative100ns (100ns units). Returns false if cancelEvent became signaled.
    bool Wait100ns(int64_t relative100ns, HANDLE cancelEvent = nullptr) const {
        if (relative100ns <= 0) {
            if (cancelEvent != nullptr && WaitForSingleObject(cancelEvent, 0) == WAIT_OBJECT_0) {
                return false;
            }
            return true;
        }
        if (!timer_) {
            return true;
        }

        LARGE_INTEGER dueTime{};
        dueTime.QuadPart = -relative100ns;
        if (!SetWaitableTimer(timer_.Get(), &dueTime, 0, nullptr, nullptr, FALSE)) {
            return true;
        }

        if (cancelEvent != nullptr) {
            HANDLE handles[2] = { cancelEvent, timer_.Get() };
            DWORD waitRes = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
            return waitRes != WAIT_OBJECT_0;
        }

        WaitForSingleObject(timer_.Get(), INFINITE);
        return true;
    }

private:
    ScopedHandle timer_;
};

} // namespace dualamd
