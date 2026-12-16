#ifndef MAAFWA_BRIDGE_PREVIEW_VSYNC_H
#define MAAFWA_BRIDGE_PREVIEW_VSYNC_H

#include "preview_contract.h"

#include <android/looper.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <thread>

namespace petit::preview {

// Dynamic AChoreographer VSync monitor running on a dedicated ALooper thread.
// Only posts callbacks while enhanced mode is active; sleeps indefinitely (0 wakeups) in OFF mode.
class PreviewVsyncMonitor {
public:
    using RefreshMilliHzFn = int32_t (*)();
    using OnTickNotifyFn = void (*)();

    PreviewVsyncMonitor(RefreshMilliHzFn refresh_fn, OnTickNotifyFn notify_fn);
    ~PreviewVsyncMonitor();

    void SetActive(bool active);
    void Shutdown();

    bool IsAvailable() const {
        return available_.load(std::memory_order_acquire);
    }

    int64_t LastVsyncNs() const {
        return last_vsync_ns_.load(std::memory_order_acquire);
    }

    int64_t NextVsyncNs() const {
        return next_vsync_ns_.load(std::memory_order_acquire);
    }

private:
    using OpaqueChoreographer = void;
    using OpaqueFrameCallbackData = void;
    using FrameCallbackFn = void (*)(long frameTimeNanos, void *data);
    using FrameCallback64Fn = void (*)(int64_t frameTimeNanos, void *data);
    using VsyncCallbackFn = void (*)(const OpaqueFrameCallbackData *data, void *userData);
    using GetInstanceFn = OpaqueChoreographer *(*)();
    using PostFrameCallbackFn = void (*)(OpaqueChoreographer *, FrameCallbackFn, void *);
    using PostFrameCallback64Fn = void (*)(OpaqueChoreographer *, FrameCallback64Fn, void *);
    using PostVsyncCallbackFn = void (*)(OpaqueChoreographer *, VsyncCallbackFn, void *);
    using GetFrameTimeNanosFn = int64_t (*)(const OpaqueFrameCallbackData *);
    using GetPreferredTimelineFn = size_t (*)(const OpaqueFrameCallbackData *);
    using GetTimelinesLengthFn = size_t (*)(const OpaqueFrameCallbackData *);
    using GetExpectedPresentFn = int64_t (*)(const OpaqueFrameCallbackData *, size_t);

    void ResolveSymbolsOnce();
    void OnTick(int64_t frameTimeNs, int64_t expectedPresentNs);
    void ScheduleNextLocked();
    void Loop();

    static void StaticVsyncCb(const OpaqueFrameCallbackData *cbData, void *userData);
    static void StaticCb64(int64_t frameTimeNanos, void *userData);
    static void StaticCb32(long frameTimeNanos, void *userData);

    RefreshMilliHzFn refresh_fn_ = nullptr;
    OnTickNotifyFn notify_fn_ = nullptr;

    std::mutex mu_;
    std::thread thread_;
    ALooper *looper_ = nullptr;
    OpaqueChoreographer *choreographer_ = nullptr;
    bool started_ = false;
    bool symbols_resolved_ = false;
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> active_{false};
    std::atomic<bool> available_{false};
    std::atomic<bool> callback_pending_{false};
    std::atomic<int64_t> last_vsync_ns_{kUnknownInt64};
    std::atomic<int64_t> next_vsync_ns_{kUnknownInt64};

    GetInstanceFn get_instance_ = nullptr;
    PostVsyncCallbackFn post_vsync_ = nullptr;
    GetFrameTimeNanosFn get_frame_time_ = nullptr;
    GetPreferredTimelineFn get_preferred_idx_ = nullptr;
    GetTimelinesLengthFn get_timelines_len_ = nullptr;
    GetExpectedPresentFn get_expected_present_ = nullptr;
    PostFrameCallback64Fn post_cb64_ = nullptr;
    PostFrameCallbackFn post_cb_ = nullptr;
};

}  // namespace petit::preview

#endif  // MAAFWA_BRIDGE_PREVIEW_VSYNC_H
