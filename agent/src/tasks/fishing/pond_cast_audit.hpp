#pragma once

#include <cstddef>
#include <deque>
#include <optional>
#include <string>
#include <vector>

#include "petit/image.hpp"
#include "core/fishing_metrics.hpp"
#include "pond_cast_gate.hpp"
#include "pond_cast_reach.hpp"
#include "pond_cast_recovery_guards.hpp"

namespace petit {

// 对齐上游 #773 鱼塘失败跳过区与未抛竿候选审计常量（1280x720 基准像素）。
inline constexpr double kPondFailSkipRadiusPx720 = 75.0;
inline constexpr double kPondFailSkipDefaultTtlS = 12.0;
inline constexpr double kPondFailSkipStanceTtlS = 5.0;
inline constexpr std::size_t kPondFailSkipMaxEntries = 16;

inline constexpr double kPondAuditMatchRadiusPx720 = 110.0;
inline constexpr double kPondAuditEntryTtlS = 3.0;
inline constexpr double kPondAuditRateWindowS = 10.0;
inline constexpr std::size_t kPondAuditMaxLogsPerWindow = 20;

// 失败跳过区：记录瞄准取消或浮漂未确认的鱼影位置，在 TTL 内阻止下一帧重复停步重瞄同一目标。
class PondFailSkipZone {
public:
    struct Entry {
        Point pt{};
        bool is_gold = false;
        double expires_at_s = 0.0;
    };

    void add(Point pt,
             bool is_gold,
             double now_s,
             double scale = 1.0,
             double ttl_s = kPondFailSkipDefaultTtlS);

    double remaining_s(Point pt, bool is_gold, double now_s, double scale = 1.0) const noexcept;
    bool contains(Point pt, bool is_gold, double now_s, double scale = 1.0) const noexcept {
        return remaining_s(pt, is_gold, now_s, scale) > 0.0;
    }

    void prune(double now_s) noexcept;
    void clear() noexcept { entries_.clear(); }
    std::size_t size() const noexcept { return entries_.size(); }

private:
    std::vector<Entry> entries_;
};

enum class PondSkipAuditReason {
    FilterSkipZone,
    GateTooFar,
    GateOccluded,
    GateAngle,
    ConfirmFailed,
    AimCancelled,
};

const char* pond_skip_audit_reason_key(PondSkipAuditReason reason) noexcept;
const char* pond_skip_audit_reason_cn(PondSkipAuditReason reason) noexcept;
PondSkipAuditReason pond_skip_audit_reason_from_gate(PondCastGateReason reason) noexcept;

struct PondSkipAuditCounts {
    int skip_zone = 0;
    int gate_too_far = 0;
    int gate_occluded = 0;
    int gate_angle = 0;
    int confirm_failed = 0;
    int aim_cancelled = 0;

    int total() const noexcept {
        return skip_zone + gate_too_far + gate_occluded + gate_angle + confirm_failed + aim_cancelled;
    }
};

// 鱼塘未抛竿结构化审计记录器（对齐上游 #773 inland_cast_audit.py）：
// 同鱼（同金边标记且 <=110px）同原因去重、原因变化即记、3s 未见自动过期、10s 窗口限流 20 条并统计省略数。
class PondSkipAuditTracker {
public:
    std::optional<std::string> observe(PondSkipAuditReason reason,
                                       Point pt,
                                       bool is_gold,
                                       double now_s,
                                       double scale = 1.0,
                                       const std::string& extra_detail = {});

    const PondSkipAuditCounts& counts() const noexcept { return counts_; }
    int suppressed_count() const noexcept { return suppressed_; }
    std::string format_summary_cn() const;
    void clear() noexcept;

private:
    struct TrackedFish {
        Point pt{};
        bool is_gold = false;
        PondSkipAuditReason last_reason = PondSkipAuditReason::FilterSkipZone;
        double last_seen_s = 0.0;
    };

    void prune_tracked(double now_s) noexcept;
    void prune_rate_window(double now_s) noexcept;

    std::vector<TrackedFish> tracked_;
    std::deque<double> emit_times_;
    PondSkipAuditCounts counts_{};
    int suppressed_ = 0;
};

// Run 24 Walk-1：鱼塘复核帧丢弃统计（画面未变/未持竿），写入任务收尾摘要，消除黑盒静默吞鱼。
struct PondConfirmDropStats {
    int unchanged = 0;
    int rod_off = 0;

    int total() const noexcept { return unchanged + rod_off; }

    std::string format_summary_cn() const {
        if (total() <= 0) return {};
        return "【鱼塘复核过滤摘要】共丢弃 " + std::to_string(total()) +
               " 次（画面未变=" + std::to_string(unchanged) +
               ", 未持竿=" + std::to_string(rod_off) + "）";
    }
};

}  // namespace petit
