#pragma once

#include <array>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

#include "petit/image.hpp"

namespace petit {

struct TaskContext;
class JsonValue;
enum class RoutePhase { Fishing, Cast, Navigation, FishSearch, BiteWait, Reel, CameraTurn, Capture, Inference, Retry, Stall, Count };
enum class RouteResult { Unknown, Ok, Failed, Timeout, Cancelled, Recovered };
enum class MovementEvidence { Idle, Unknown, Progress, NoProgress };
namespace nav { struct VoObservation; }

// 判断两帧中间主画面是否存在真实像素变化，排除重复缓存帧或仅边缘 HUD 刷新。
bool route_frame_changed(const ImageView& prev, const ImageView& cur) noexcept;

// 仅对有效且帧已更新的 VO 观测归类移动结果；VO 失效或缓存帧记为 Unknown 而非停滞。
MovementEvidence classify_route_vo(ImageView previous, ImageView current,
                                   const nav::VoObservation& vo) noexcept;

enum class StallReason { MovementNoProgress, ReelNoProgress };

// 含嵌套关系的阶段耗时统计器（例如 Cast/BiteWait/Reel 包含于 Fishing 内，不可直接相加）；
// 纯只读观测，绝不主动截屏、等待或发起触控，且通过活跃时钟冻结扣除暂停时长。
class RouteMetrics {
public:
    class Span {
    public:
        Span() = default;
        ~Span() noexcept { finish(); }
        Span(Span&& other) noexcept;
        Span& operator=(Span&& other) noexcept;
        Span(const Span&) = delete;
        Span& operator=(const Span&) = delete;
        void finish(RouteResult result = RouteResult::Unknown) noexcept;
        void dismiss() noexcept { owner_ = nullptr; }
    private:
        friend class RouteMetrics;
        Span(RouteMetrics& owner, RoutePhase phase, double started) noexcept;
        RouteMetrics* owner_ = nullptr;
        RoutePhase phase_ = RoutePhase::Fishing;
        double started_ = 0;
    };

    // RAII 暂停守卫：作用域内冻结活跃时钟，支持嵌套调用。
    class PauseScope {
    public:
        PauseScope() = default;
        ~PauseScope() noexcept { resume(); }
        PauseScope(PauseScope&& other) noexcept;
        PauseScope& operator=(PauseScope&& other) noexcept;
        PauseScope(const PauseScope&) = delete;
        PauseScope& operator=(const PauseScope&) = delete;
        void resume() noexcept;
    private:
        friend class RouteMetrics;
        explicit PauseScope(RouteMetrics& owner) noexcept;
        RouteMetrics* owner_ = nullptr;
    };

    RouteMetrics(TaskContext& ctx, std::string_view task);
    ~RouteMetrics() noexcept;
    RouteMetrics(const RouteMetrics&) = delete;
    RouteMetrics& operator=(const RouteMetrics&) = delete;

    Span measure(RoutePhase phase) noexcept;

    // 暂停/恢复活跃时钟（可嵌套），确保暂停期间不虚增活跃阶段耗时与停滞时长。
    void pause() noexcept;
    void resume() noexcept;
    PauseScope pause_scope() noexcept;
    // 显式扣减外部已测得的暂停时长（秒），用于无法成对包裹 pause/resume 的等待路径。
    void deduct_pause_s(double seconds) noexcept;
    bool is_paused() const noexcept { return pause_depth_ > 0; }
    double paused_s() const noexcept;

    // 仅喂入独立且新鲜的观测；Unknown/Idle 会打断连续停滞证据链。
    void observe_movement(MovementEvidence evidence, ImageView matched_frame = {}) noexcept;
    // 仅在新鲜收线提示下连续被拒触控时建立收线停滞证据。
    void observe_reel_press(bool accepted, ImageView cue) noexcept;
    void end_reel(RouteResult result) noexcept;
    void finish_stall(RouteResult result) noexcept;
    static Span measure_active(TaskContext& ctx, RoutePhase phase) noexcept;
    static PauseScope pause_active(TaskContext& ctx) noexcept;
    static RouteMetrics* active(TaskContext& ctx) noexcept;

private:
    struct Stat {
        std::int64_t ms = 0, max_ms = 0;
        int count = 0, unsuccessful = 0;
    };
    void record(RoutePhase phase, double start, double end, RouteResult result, bool publish = true) noexcept;
    void begin_stall(StallReason reason, double start, double now) noexcept;
    void emit_stall(bool begin, RouteResult result) noexcept;
    JsonValue counters_json() const;
    void publish_snapshot(bool force) noexcept;
    double raw_now() const noexcept;
    double now() const noexcept;
    RouteResult default_result() const noexcept;

    TaskContext& ctx_;
    std::string task_;
    RouteMetrics* previous_ = nullptr;
    std::array<Stat, static_cast<unsigned>(RoutePhase::Count)> stats_{};
    RouteResult last_result_ = RouteResult::Unknown;
    RoutePhase last_phase_ = RoutePhase::Fishing;
    double published_at_ = -1e10;
    double paused_total_s_ = 0.0;
    double pause_started_ = 0.0;
    mutable double max_active_now_ = std::numeric_limits<double>::quiet_NaN();
    unsigned pause_depth_ = 0;
    double still_since_ = 0, last_observation_ = 0, last_recovery_ = -1e10;
    double stall_since_ = 0, stall_last_evidence_ = 0;
    unsigned still_observations_ = 0, unknown_observations_ = 0;
    std::uint64_t stall_id_ = 0;
    StallReason stall_reason_ = StallReason::MovementNoProgress;
    double refused_since_ = 0, last_refused_ = 0;
    unsigned refused_presses_ = 0;
    std::uint32_t last_reel_signature_ = 0;
    bool dirty_ = false;
};

} // namespace petit
