#include "bridge_preview_vsync.h"

#include <dlfcn.h>

#include <cmath>
#include <utility>

namespace petit::preview {

PreviewVsyncMonitor::PreviewVsyncMonitor(RefreshMilliHzFn refresh_fn, OnTickNotifyFn notify_fn)
    : refresh_fn_(refresh_fn), notify_fn_(notify_fn) {}

PreviewVsyncMonitor::~PreviewVsyncMonitor() {
    Shutdown();
}

void PreviewVsyncMonitor::SetActive(bool active) {
    active_.store(active, std::memory_order_release);
    if (!active) {
        last_vsync_ns_.store(kUnknownInt64, std::memory_order_release);
        next_vsync_ns_.store(kUnknownInt64, std::memory_order_release);
        return;
    }
    std::lock_guard<std::mutex> lock(mu_);
    if (!started_) {
        started_ = true;
        stop_requested_.store(false, std::memory_order_release);
        thread_ = std::thread(&PreviewVsyncMonitor::Loop, this);
    } else if (looper_) {
        ALooper_wake(looper_);
    }
}

void PreviewVsyncMonitor::Shutdown() {
    active_.store(false, std::memory_order_release);
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> lock(mu_);
        stop_requested_.store(true, std::memory_order_release);
        if (looper_) {
            ALooper_wake(looper_);
        }
        if (thread_.joinable()) {
            toJoin = std::move(thread_);
        }
        started_ = false;
    }
    if (toJoin.joinable()) {
        toJoin.join();
    }
    last_vsync_ns_.store(kUnknownInt64, std::memory_order_release);
    next_vsync_ns_.store(kUnknownInt64, std::memory_order_release);
}

void PreviewVsyncMonitor::ResolveSymbolsOnce() {
    if (symbols_resolved_) {
        return;
    }
    symbols_resolved_ = true;
    void *lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        return;
    }
    get_instance_ = reinterpret_cast<GetInstanceFn>(dlsym(lib, "AChoreographer_getInstance"));
    post_vsync_ = reinterpret_cast<PostVsyncCallbackFn>(dlsym(lib, "AChoreographer_postVsyncCallback"));
    get_frame_time_ = reinterpret_cast<GetFrameTimeNanosFn>(
            dlsym(lib, "AChoreographerFrameCallbackData_getFrameTimeNanos"));
    get_preferred_idx_ = reinterpret_cast<GetPreferredTimelineFn>(
            dlsym(lib, "AChoreographerFrameCallbackData_getPreferredFrameTimelineIndex"));
    get_timelines_len_ = reinterpret_cast<GetTimelinesLengthFn>(
            dlsym(lib, "AChoreographerFrameCallbackData_getFrameTimelinesLength"));
    get_expected_present_ = reinterpret_cast<GetExpectedPresentFn>(
            dlsym(lib, "AChoreographerFrameCallbackData_getExpectedPresentationTimeNanos"));
    post_cb64_ = reinterpret_cast<PostFrameCallback64Fn>(
            dlsym(lib, "AChoreographer_postFrameCallback64"));
    post_cb_ = reinterpret_cast<PostFrameCallbackFn>(
            dlsym(lib, "AChoreographer_postFrameCallback"));
}

void PreviewVsyncMonitor::OnTick(int64_t frameTimeNs, int64_t expectedPresentNs) {
    callback_pending_.store(false, std::memory_order_release);
    if (!active_.load(std::memory_order_acquire) || stop_requested_.load(std::memory_order_acquire)) {
        return;
    }
    if (frameTimeNs > 0) {
        const int64_t prev = last_vsync_ns_.exchange(frameTimeNs, std::memory_order_acq_rel);
        int64_t nextNs = expectedPresentNs;
        if (nextNs <= frameTimeNs) {
            int64_t periodNs = 0;
            const int32_t milliHz = refresh_fn_ ? refresh_fn_() : 0;
            if (milliHz > 0) {
                periodNs = static_cast<int64_t>(
                        std::llround(1000000000000.0 / static_cast<double>(milliHz)));
            } else if (prev > 0 && frameTimeNs > prev && (frameTimeNs - prev) < 100000000LL) {
                periodNs = frameTimeNs - prev;
            }
            nextNs = (periodNs > 0) ? (frameTimeNs + periodNs) : kUnknownInt64;
        }
        next_vsync_ns_.store(nextNs, std::memory_order_release);
        if (notify_fn_) {
            notify_fn_();
        }
    }
    ScheduleNextLocked();
}

void PreviewVsyncMonitor::StaticVsyncCb(const OpaqueFrameCallbackData *cbData, void *userData) {
    auto *self = static_cast<PreviewVsyncMonitor *>(userData);
    if (!self || !cbData) {
        return;
    }
    const int64_t frameTimeNs = self->get_frame_time_ ? self->get_frame_time_(cbData) : kUnknownInt64;
    int64_t expectedPresentNs = kUnknownInt64;
    if (self->get_timelines_len_ && self->get_preferred_idx_ && self->get_expected_present_) {
        const size_t len = self->get_timelines_len_(cbData);
        const size_t pref = self->get_preferred_idx_(cbData);
        if (len > 0 && pref < len) {
            expectedPresentNs = self->get_expected_present_(cbData, pref);
        }
    }
    self->OnTick(frameTimeNs, expectedPresentNs);
}

void PreviewVsyncMonitor::StaticCb64(int64_t frameTimeNanos, void *userData) {
    auto *self = static_cast<PreviewVsyncMonitor *>(userData);
    if (self) {
        self->OnTick(frameTimeNanos, kUnknownInt64);
    }
}

void PreviewVsyncMonitor::StaticCb32(long frameTimeNanos, void *userData) {
    auto *self = static_cast<PreviewVsyncMonitor *>(userData);
    if (self) {
        self->OnTick(static_cast<int64_t>(frameTimeNanos), kUnknownInt64);
    }
}

void PreviewVsyncMonitor::ScheduleNextLocked() {
    if (!choreographer_ || !active_.load(std::memory_order_acquire) ||
        stop_requested_.load(std::memory_order_acquire)) {
        return;
    }
    bool expected = false;
    if (!callback_pending_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }
    if (post_vsync_ && get_frame_time_) {
        post_vsync_(choreographer_, &PreviewVsyncMonitor::StaticVsyncCb, this);
    } else if (post_cb64_) {
        post_cb64_(choreographer_, &PreviewVsyncMonitor::StaticCb64, this);
    } else if (post_cb_) {
        post_cb_(choreographer_, &PreviewVsyncMonitor::StaticCb32, this);
    } else {
        callback_pending_.store(false, std::memory_order_release);
    }
}

void PreviewVsyncMonitor::Loop() {
    ResolveSymbolsOnce();
    ALooper *looper = ALooper_prepare(0);
    if (looper) {
        ALooper_acquire(looper);
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        looper_ = looper;
    }
    if (get_instance_ && (post_vsync_ || post_cb64_ || post_cb_)) {
        choreographer_ = get_instance_();
    }
    const bool avail = (looper != nullptr && choreographer_ != nullptr);
    available_.store(avail, std::memory_order_release);
    if (!avail) {
        if (looper) {
            // 必须先在锁内置空 looper_ 再 release，避免并发 SetActive/Shutdown 唤醒悬空指针
            {
                std::lock_guard<std::mutex> lock(mu_);
                looper_ = nullptr;
            }
            ALooper_release(looper);
        }
        return;
    }

    while (!stop_requested_.load(std::memory_order_acquire)) {
        if (active_.load(std::memory_order_acquire)) {
            ScheduleNextLocked();
            ALooper_pollOnce(100, nullptr, nullptr, nullptr);
        } else {
            // 闲置态阻塞等待 ALooper_wake，零定时轮询唤醒
            ALooper_pollOnce(-1, nullptr, nullptr, nullptr);
        }
    }

    choreographer_ = nullptr;
    callback_pending_.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(mu_);
        looper_ = nullptr;
    }
    ALooper_release(looper);
}

}  // namespace petit::preview
