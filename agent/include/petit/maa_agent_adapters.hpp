#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string_view>
#include <vector>

#include "petit/common/runtime/log.hpp"
#include "petit/maa_agent_runtime.hpp"
#include "petit/maa_api_dispatch.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/tasks.hpp"

namespace petit::agent_rt {

class SystemClock final : public petit::IClock {
public:
    explicit SystemClock(const AgentRuntime* rt) : rt_(rt) {}
    double now_s() const override;
    void sleep_s(double seconds) override;

private:
    const AgentRuntime* rt_ = nullptr;
};

class MaaTouchBackend final : public petit::ITouchBackend {
public:
    MaaTouchBackend(const MaaApiTable& api, MaaController* ctrl, int default_click_hold_ms = 75)
        : api_(api), ctrl_(ctrl), default_click_hold_ms_(default_click_hold_ms) {}
    bool touch_down(int contact, int x, int y, int pressure) override;
    bool touch_move(int contact, int x, int y, int pressure) override;
    bool touch_up(int contact) override;
    bool click(int x, int y, int contact, int pressure) override;
    bool click_short(int x, int y, int hold_ms, int contact, int pressure) override;
    bool swipe(int x1, int y1, int x2, int y2, int duration_ms, int contact, int pressure) override;
    bool click_key(int keycode) override;

private:
    const MaaApiTable& api_;
    MaaController* ctrl_ = nullptr;
    int default_click_hold_ms_ = 75;
};

class MaaTextInputProvider final : public petit::IInputTextProvider {
public:
    MaaTextInputProvider(const MaaApiTable& api, MaaController* ctrl) : api_(api), ctrl_(ctrl) {}
    bool input_text(std::string_view text) override;

private:
    const MaaApiTable& api_;
    MaaController* ctrl_ = nullptr;
};

class MaaAppLauncher final : public petit::IAppLauncher {
public:
    MaaAppLauncher(const MaaApiTable& api, MaaController* ctrl) : api_(api), ctrl_(ctrl) {}
    bool start_app(std::string_view package_or_intent) override;

private:
    const MaaApiTable& api_;
    MaaController* ctrl_ = nullptr;
};

class MaaFrameSource final : public petit::IFrameSource {
public:
    MaaFrameSource(const MaaApiTable& api, MaaController* ctrl) : api_(api), ctrl_(ctrl) {}
    ~MaaFrameSource() override { flush_suppressed_logs(); }
    void set_frame_observer(std::function<void(const petit::ImageView&)> cb) {
        on_frame_captured_ = std::move(cb);
    }
    void set_log_callback(std::function<void(std::string_view)> cb) {
        on_log_ = std::move(cb);
    }
    void set_stop_checker(std::function<bool()> cb) {
        is_stopping_fresh_ = std::move(cb);
    }
    void flush_suppressed_logs() noexcept;
    petit::Result<petit::Image> capture() override;
    petit::Result<petit::StampedFrame> capture_stamped() override;
    petit::Result<petit::StampedFrame> capture_fresh(
        std::int64_t now_monotonic_ns,
        const petit::FrameFreshnessPolicy& policy) override;

private:
    petit::Result<petit::Image> capture_raw_image(petit::FrameStamp* out_stamp);
    petit::FrameStamp query_controller_frame_stamp() const;
    const MaaApiTable& api_;
    MaaController* ctrl_ = nullptr;
    // 线程安全帧缓冲池：复用同尺寸截屏存储消除每帧 MB 级堆分配，同时严守 Image 值语义独占所有权。
    petit::FrameBufferPool frame_pool_{};
    std::function<void(const petit::ImageView&)> on_frame_captured_;
    std::function<void(std::string_view)> on_log_;
    std::function<bool()> is_stopping_fresh_;
    petit::common::LogRateLimiter stale_log_limiter_{5.0};
    double last_stale_now_s_ = 0.0;
};

// 单次 ActionSession 周期内 MaaOcrProvider 零锁命中与穿透统计。
struct OcrProviderStats {
    std::uint64_t calls = 0;
    std::uint64_t l1_hits = 0;
    std::uint64_t l2_hits = 0;
    std::uint64_t blank_skips = 0;
    std::uint64_t l3_calls = 0;
    std::uint64_t non_empty = 0;
    std::uint64_t failures = 0;
};

class MaaOcrProvider final : public petit::IOcrProvider {
public:
    using ClockFn = double (*)(void*) noexcept;

    MaaOcrProvider(const MaaApiTable& api,
                   MaaContext* ctx,
                   MaaTasker* tasker,
                   petit::perception::OcrRoiCacheConfig cache_cfg = {})
        : api_(api), ctx_(ctx), tasker_(tasker), cross_frame_cache_(cache_cfg) {}
    std::vector<petit::OcrHit> recognize(const petit::ImageView& frame, const petit::Rect& roi) override;
    std::vector<petit::OcrHit> recognize(const petit::ImageView& frame,
                                         const petit::Rect& roi,
                                         const petit::OcrOptions& options) override;

    void set_clock_for_test(ClockFn fn, void* ctx) noexcept {
        clock_fn_ = fn;
        clock_ctx_ = ctx;
    }
    void clear_cache() noexcept { cross_frame_cache_.clear(); }
    [[nodiscard]] petit::perception::OcrRoiCacheStats cross_frame_cache_stats() const noexcept {
        return cross_frame_cache_.stats();
    }
    [[nodiscard]] OcrProviderStats stats() const noexcept;

private:
    [[nodiscard]] double now_s() const noexcept;

    const MaaApiTable& api_;
    MaaContext* ctx_ = nullptr;
    MaaTasker* tasker_ = nullptr;
    mutable std::mutex recognize_mu_;
    petit::perception::OcrRoiFingerprintCache cross_frame_cache_;
    ClockFn clock_fn_ = nullptr;
    void* clock_ctx_ = nullptr;
    mutable std::atomic<std::uint64_t> stat_calls_{0};
    mutable std::atomic<std::uint64_t> stat_l1_hits_{0};
    mutable std::atomic<std::uint64_t> stat_l2_hits_{0};
    mutable std::atomic<std::uint64_t> stat_blank_skips_{0};
    mutable std::atomic<std::uint64_t> stat_l3_calls_{0};
    mutable std::atomic<std::uint64_t> stat_non_empty_{0};
    mutable std::atomic<std::uint64_t> stat_failures_{0};
};

} // namespace petit::agent_rt
