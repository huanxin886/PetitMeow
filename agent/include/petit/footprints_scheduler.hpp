#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

#include "petit/json_lite.hpp"

namespace petit {

// #1514 整点星订单查单优先窗口常量（单位：秒，按整点后偏移计时）：
// - [0, 1)s：宿主/代理整点派发竞态保护窗，暂让络米足迹避免抢占整点空闲槽位；
// - [4, 38)s：实际允许查单窗口（等待游戏 4s 刷新订单，并预留 15s 扫单回主界面，严守 53s 上报截止）；
// - 53s：与 Android 端 StarOrderReminderScheduler.PATROL_PUBLISH_CUTOFF_MS (53000ms) 对齐。
inline constexpr double kStarOrderDispatchGraceS = 1.0;
inline constexpr double kStarOrderCheckFromS = 4.0;
inline constexpr double kStarOrderCheckUntilS = 38.0;
inline constexpr double kStarOrderResultUntilS = 53.0;

// #1514 巡逻查星订单优先门控：
// - precedes_footprints() 在不消耗 pending() 1s 重试节流的前提下，为整点查单预留空闲槽位；
// - pending() 仅在 [4, 38)s 内以 1s 节流检查是否存在当前巡逻与当前小时的有效查单请求。
struct StarOrderPatrolGate {
    std::string owner;  // 巡逻归属标识（如 "pond" / "ocean"）
    std::filesystem::path mailbox_dir;  // 可选邮箱目录（patrol + <owner> 文件协议）
    std::function<bool(std::string_view owner, std::int64_t hour_epoch)> request_probe;
    std::function<bool(std::int64_t hour_epoch)> check_runner;
    std::int64_t done_hour = -1;
    double retry_until_s = -1e9;

    static std::int64_t hour_epoch_of(double epoch_now_s) noexcept;
    static double elapsed_in_hour(double epoch_now_s) noexcept;

    [[nodiscard]] bool is_requested(double epoch_now_s) const;
    [[nodiscard]] bool precedes_footprints(double epoch_now_s) const;
    [[nodiscard]] bool pending(double epoch_now_s);
    void mark_done(std::int64_t hour_epoch) noexcept { done_hour = hour_epoch; }
};

// 线程局部星订单巡逻上下文 RAII 绑定，使足迹领取辅助函数在无需改写全部上游签名时感知当前巡逻查单优先级。
StarOrderPatrolGate* active_star_order_patrol() noexcept;

class ScopedStarOrderPatrol {
public:
    explicit ScopedStarOrderPatrol(StarOrderPatrolGate* gate) noexcept;
    ~ScopedStarOrderPatrol() noexcept;
    ScopedStarOrderPatrol(const ScopedStarOrderPatrol&) = delete;
    ScopedStarOrderPatrol& operator=(const ScopedStarOrderPatrol&) = delete;

private:
    StarOrderPatrolGate* prev_ = nullptr;
};

// 钓鱼任务中「自动领取络米足迹」触发策略。
enum class FootprintsTriggerMode {
    Interval,   // 默认：按间隔分钟顺便检查（有角标才开手册，尽量不打断钓鱼）
    Scheduled,  // 每日定点集中领取（如 05:50，按 06:00 游戏日防重）
    Hybrid,     // 间隔领取 + 每日刷新前定点兜底
    Realtime,   // 出现角标即时触发（带防抖最短冷却）
    Periodic,   // 按自然时钟整点/半点定时批量领取（并附每日 05:50 重置前补领）
};

// 钓鱼任务中的检查时机避让策略（绝不在咬钩/拉线/抛竿瞬间打断）。
enum class FootprintsIdlePolicy {
    AfterCatchOrGap, // 默认：收竿后或巡逻无鱼空闲隙检查
    PatrolGapOnly,   // 仅在巡逻换位无鱼空闲隙检查，最大程度保全钓鱼节奏
};

// 钓鱼途中顺手领取的足迹范围。
enum class FootprintsScope {
    DailyOnly, // 默认：仅领「每日」活跃奖励，耗时最短
    All,       // 「常驻」+「每日」全部领取
};

// 钓鱼主循环上报的当前空闲边界类型。
enum class FootprintsBoundaryKind {
    Startup,    // 开局初始空闲边界
    AfterCatch, // 收竿回到主世界后的空闲边界
    PatrolGap,  // 巡逻换位无鱼空闲隙（或定点钓鱼无鱼等待空窗）
};

// 细分化钓鱼足迹自动领取配置（挂载于 FixedFishingConfig / PatrolFishingConfig）。
struct FootprintsScheduleConfig {
    bool use_unified_time = false;        // true=优先采用全局统一时间/策略，false=使用本任务独立设置
    FootprintsTriggerMode trigger_mode = FootprintsTriggerMode::Interval;
    int interval_minutes = 30;            // [5, 360]，默认 30 分钟
    int periodic_interval_minutes = 60;   // Periodic 模式自然时钟粒度：60=每小时整点（默认），30=每半小时
    std::string schedule_time = "05:50";  // 本地 HH:MM，默认 05:50
    int schedule_hour = 5;
    int schedule_minute = 50;
    bool schedule_time_valid = true;
    FootprintsIdlePolicy idle_policy = FootprintsIdlePolicy::AfterCatchOrGap;
    FootprintsScope scope = FootprintsScope::DailyOnly;
    int daily_reset_hour = 6;             // 每日 06:00 游戏日重置
    double realtime_cooldown_s = 45.0;    // realtime 模式领后最短冷却
    double zero_claim_cooldown_s = 300.0; // 无可领项后的防重冷却
    double fail_cooldown_s = 180.0;       // 打开/退出/核验失败退避冷却
    int scheduled_max_retries = 3;        // 每日定点窗口最大失败重试次数
    double scheduled_retry_cooldown_s = 180.0;

    bool daily_only() const noexcept { return scope == FootprintsScope::DailyOnly; }
    bool uses_schedule() const noexcept {
        return trigger_mode == FootprintsTriggerMode::Scheduled ||
               trigger_mode == FootprintsTriggerMode::Hybrid;
    }
    bool uses_interval() const noexcept {
        return trigger_mode == FootprintsTriggerMode::Interval ||
               trigger_mode == FootprintsTriggerMode::Hybrid;
    }
    bool uses_periodic() const noexcept {
        return trigger_mode == FootprintsTriggerMode::Periodic;
    }
};

// 本地墙钟快照（可由真实本地时钟构造，也可在离线单测中确定性注入跨 05:50 / 06:00 时刻）。
struct WallLocalTime {
    int year = 2026;
    int month = 1;
    int day = 1;
    int hour = 12;
    int minute = 0;
    int second = 0;

    static WallLocalTime now_local();
};

// 调度器单次空闲边界决策。
struct FootprintsDecision {
    bool should_check = false;
    bool force_open_without_badge = false; // 定点模式到点时即使右上角角标漏检也主动打开核查
    bool is_scheduled_run = false;
    bool daily_only = true;
    std::string reason;
};

// 一次足迹领取执行回执（供调度器做跨日记账与失败安全降级）。
struct FootprintsAttemptOutcome {
    bool triggered = false;
    bool opened = false;
    bool returned_to_hud = false;
    bool claim_unverified = false;
    int claimed_count = 0;
    bool is_scheduled_run = false;
    std::string reason;
};

// 解析与规范化辅助函数。
bool parse_footprints_hhmm(std::string_view raw, int& out_hour, int& out_minute);
std::string format_footprints_hhmm(int hour, int minute);
std::string_view footprints_trigger_mode_name(FootprintsTriggerMode mode) noexcept;
std::string_view footprints_idle_policy_name(FootprintsIdlePolicy policy) noexcept;
std::string_view footprints_scope_name(FootprintsScope scope) noexcept;
bool try_parse_footprints_trigger_mode(std::string_view raw, FootprintsTriggerMode& out) noexcept;
bool try_parse_footprints_idle_policy(std::string_view raw, FootprintsIdlePolicy& out) noexcept;
bool try_parse_footprints_scope(std::string_view raw, FootprintsScope& out) noexcept;

// 从已解析的 JSON 对象或原始 JSON 文本解析细分化足迹调度字段（向后兼容旧参数）。
void parse_footprints_schedule_json(const JsonValue& obj, FootprintsScheduleConfig& out);
void parse_footprints_schedule_json(std::string_view json_text, FootprintsScheduleConfig& out);

// 按 daily_reset_hour（默认 06:00）计算当前所属游戏日键（YYYY-MM-DD）。
std::string compute_game_day_key(const WallLocalTime& local, int daily_reset_hour = 6);

// 计算当前时刻在游戏日内的已过分钟数 [0, 1439]（06:00 -> 0，次日 05:50 -> 1430）。
int minutes_since_game_day_reset(int hour, int minute, int daily_reset_hour = 6) noexcept;

// 按自然本地时钟粒度（30 或 60 分钟）计算单调槽位序号，用于整点/半点定时批量领取与跨时段合并。
std::int64_t compute_periodic_slot_index(const WallLocalTime& local, int period_minutes = 60) noexcept;

// 纯 C++ 钓鱼足迹调度状态机：
// - 跨 06:00 游戏日自动重置定点完成态与重试计数；
// - 间隔模式避免频繁打断钓鱼，到点后结合零 OCR 预检触发；
// - 定点/混合模式保证单游戏日最多成功一次，遇打开失败/未确认回到主世界/领后未核验绝不误标当日完成。
class FootprintsScheduler {
public:
    explicit FootprintsScheduler(const FootprintsScheduleConfig& cfg = {});

    void configure(const FootprintsScheduleConfig& cfg);
    void start_session(double mono_now_s);
    void anchor_periodic_start(const WallLocalTime& local) noexcept;

    const FootprintsScheduleConfig& config() const noexcept { return cfg_; }
    const std::string& active_game_day_key() const noexcept { return active_game_day_; }
    bool is_scheduled_done_today() const noexcept { return scheduled_done_today_; }
    int scheduled_failure_count() const noexcept { return scheduled_failures_; }
    int total_claimed() const noexcept { return total_claimed_; }
    int total_attempts() const noexcept { return total_attempts_; }
    bool resume_realtime_after_order() const noexcept { return resume_realtime_after_order_; }
    bool consume_invalid_time_warning();

    bool allows_boundary(FootprintsBoundaryKind boundary) const noexcept;
    [[nodiscard]] bool is_due(double mono_now_s,
                              const WallLocalTime& local,
                              FootprintsBoundaryKind boundary) const noexcept;
    FootprintsDecision evaluate(double mono_now_s,
                                const WallLocalTime& local,
                                FootprintsBoundaryKind boundary,
                                bool star_order_precedes = false);
    void record_attempt_result(const FootprintsAttemptOutcome& outcome,
                               double mono_now_s,
                               const WallLocalTime& local);

    std::string describe_policy_cn() const;

private:
    void sync_game_day(const WallLocalTime& local);
    bool is_scheduled_due_now(const WallLocalTime& local) const noexcept;
    bool is_periodic_prereset_due_now(const WallLocalTime& local) const noexcept;

    FootprintsScheduleConfig cfg_{};
    bool session_started_ = false;
    double next_interval_due_s_ = -1e9;
    double interval_no_badge_retry_until_s_ = -1e9;
    double realtime_cooldown_until_s_ = -1e9;

    bool periodic_anchor_initialized_ = false;
    std::int64_t periodic_last_handled_slot_ = -1;
    double periodic_retry_until_s_ = -1e9;
    bool resume_realtime_after_order_ = false;

    std::string active_game_day_;
    bool scheduled_done_today_ = false;
    int scheduled_failures_ = 0;
    double scheduled_retry_until_s_ = -1e9;
    bool invalid_time_warned_ = false;

    int total_attempts_ = 0;
    int total_claimed_ = 0;
};

} // namespace petit
