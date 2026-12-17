#include "pond_cast_audit.hpp"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <sstream>

namespace petit {
namespace {

double safe_scale(double scale) noexcept {
    return (std::isfinite(scale) && scale > 0.1) ? scale : 1.0;
}

double pt_dist(Point a, Point b) noexcept {
    return std::hypot(static_cast<double>(a.x - b.x), static_cast<double>(a.y - b.y));
}

}  // namespace

void PondFailSkipZone::add(Point pt, bool is_gold, double now_s, double scale, double ttl_s) {
    if (!std::isfinite(now_s) || !std::isfinite(ttl_s) || ttl_s <= 0.0) {
        return;
    }
    prune(now_s);
    const double radius = kPondFailSkipRadiusPx720 * safe_scale(scale);
    const double expires = now_s + ttl_s;
    for (auto& e : entries_) {
        if (e.is_gold == is_gold && pt_dist(e.pt, pt) <= radius) {
            e.pt = pt;
            e.expires_at_s = std::max(e.expires_at_s, expires);
            return;
        }
    }
    if (entries_.size() >= kPondFailSkipMaxEntries) {
        auto oldest = std::min_element(entries_.begin(), entries_.end(),
                                       [](const Entry& a, const Entry& b) {
                                           return a.expires_at_s < b.expires_at_s;
                                       });
        if (oldest != entries_.end()) {
            *oldest = Entry{pt, is_gold, expires};
            return;
        }
    }
    entries_.push_back(Entry{pt, is_gold, expires});
}

double PondFailSkipZone::remaining_s(Point pt, bool is_gold, double now_s, double scale) const noexcept {
    if (!std::isfinite(now_s)) return 0.0;
    const double radius = kPondFailSkipRadiusPx720 * safe_scale(scale);
    double best = 0.0;
    for (const auto& e : entries_) {
        if (e.is_gold != is_gold || e.expires_at_s <= now_s) continue;
        if (pt_dist(e.pt, pt) <= radius) {
            best = std::max(best, e.expires_at_s - now_s);
        }
    }
    return best;
}

void PondFailSkipZone::prune(double now_s) noexcept {
    if (!std::isfinite(now_s)) return;
    std::erase_if(entries_, [now_s](const Entry& e) { return e.expires_at_s <= now_s; });
}

const char* pond_skip_audit_reason_key(PondSkipAuditReason reason) noexcept {
    switch (reason) {
        case PondSkipAuditReason::FilterSkipZone:
            return "skip_zone";
        case PondSkipAuditReason::GateTooFar:
            return "too_far";
        case PondSkipAuditReason::GateOccluded:
            return "occluded";
        case PondSkipAuditReason::GateAngle:
            return "angle_out_of_range";
        case PondSkipAuditReason::ConfirmFailed:
            return "confirm_failed";
        case PondSkipAuditReason::AimCancelled:
            return "aim_cancelled";
    }
    return "unknown";
}

const char* pond_skip_audit_reason_cn(PondSkipAuditReason reason) noexcept {
    switch (reason) {
        case PondSkipAuditReason::FilterSkipZone:
            return "位于失败跳过区";
        case PondSkipAuditReason::GateTooFar:
            return "超出可达包络";
        case PondSkipAuditReason::GateOccluded:
            return "陆地/半岛阻隔";
        case PondSkipAuditReason::GateAngle:
            return "角度/带位超限";
        case PondSkipAuditReason::ConfirmFailed:
            return "二次确认未匹配";
        case PondSkipAuditReason::AimCancelled:
            return "瞄准取消";
    }
    return "未知原因";
}

PondSkipAuditReason pond_skip_audit_reason_from_gate(PondCastGateReason reason) noexcept {
    switch (reason) {
        case PondCastGateReason::TooFar:
            return PondSkipAuditReason::GateTooFar;
        case PondCastGateReason::Occluded:
            return PondSkipAuditReason::GateOccluded;
        case PondCastGateReason::AngleOutOfRange:
        case PondCastGateReason::Allowed:
            return PondSkipAuditReason::GateAngle;
    }
    return PondSkipAuditReason::GateAngle;
}

void PondSkipAuditTracker::prune_tracked(double now_s) noexcept {
    std::erase_if(tracked_, [now_s](const TrackedFish& f) {
        return (now_s - f.last_seen_s) > kPondAuditEntryTtlS;
    });
}

void PondSkipAuditTracker::prune_rate_window(double now_s) noexcept {
    while (!emit_times_.empty() && (now_s - emit_times_.front()) > kPondAuditRateWindowS) {
        emit_times_.pop_front();
    }
}

std::optional<std::string> PondSkipAuditTracker::observe(PondSkipAuditReason reason,
                                                         Point pt,
                                                         bool is_gold,
                                                         double now_s,
                                                         double scale,
                                                         const std::string& extra_detail) {
    if (!std::isfinite(now_s)) return std::nullopt;
    switch (reason) {
        case PondSkipAuditReason::FilterSkipZone:
            ++counts_.skip_zone;
            break;
        case PondSkipAuditReason::GateTooFar:
            ++counts_.gate_too_far;
            break;
        case PondSkipAuditReason::GateOccluded:
            ++counts_.gate_occluded;
            break;
        case PondSkipAuditReason::GateAngle:
            ++counts_.gate_angle;
            break;
        case PondSkipAuditReason::ConfirmFailed:
            ++counts_.confirm_failed;
            break;
        case PondSkipAuditReason::AimCancelled:
            ++counts_.aim_cancelled;
            break;
    }

    prune_tracked(now_s);
    const double match_r = kPondAuditMatchRadiusPx720 * safe_scale(scale);
    TrackedFish* matched = nullptr;
    double best_d = match_r + 1.0;
    for (auto& t : tracked_) {
        if (t.is_gold != is_gold) continue;
        const double d = pt_dist(t.pt, pt);
        if (d <= match_r && d < best_d) {
            best_d = d;
            matched = &t;
        }
    }

    if (matched != nullptr) {
        matched->pt = pt;
        matched->last_seen_s = now_s;
        if (matched->last_reason == reason) {
            return std::nullopt;
        }
        matched->last_reason = reason;
    } else {
        if (tracked_.size() >= 32) {
            tracked_.erase(tracked_.begin());
        }
        tracked_.push_back(TrackedFish{pt, is_gold, reason, now_s});
    }

    prune_rate_window(now_s);
    if (emit_times_.size() >= kPondAuditMaxLogsPerWindow) {
        ++suppressed_;
        return std::nullopt;
    }
    emit_times_.push_back(now_s);

    std::ostringstream oss;
    oss << "[鱼塘候选] 未抛竿：" << pond_skip_audit_reason_cn(reason);
    if (!extra_detail.empty()) {
        oss << "（" << extra_detail << "）";
    }
    oss << "｜reason=" << pond_skip_audit_reason_key(reason)
        << " x=" << pt.x << " y=" << pt.y
        << " gold=" << (is_gold ? 1 : 0);
    if (suppressed_ > 0) {
        oss << "（此前限流省略 " << suppressed_ << " 条）";
        suppressed_ = 0;
    }
    return oss.str();
}

std::string PondSkipAuditTracker::format_summary_cn() const {
    if (counts_.total() == 0 && suppressed_ == 0) {
        return {};
    }
    std::ostringstream oss;
    oss << "【鱼塘候选审计】总跳过 " << counts_.total() << " 次"
        << "（跳过区=" << counts_.skip_zone
        << "，太远=" << counts_.gate_too_far
        << "，阻隔=" << counts_.gate_occluded
        << "，角度=" << counts_.gate_angle
        << "，复核失败=" << counts_.confirm_failed
        << "，瞄准取消=" << counts_.aim_cancelled << "）";
    if (suppressed_ > 0) {
        oss << "｜限流省略 " << suppressed_ << " 条";
    }
    return oss.str();
}

void PondSkipAuditTracker::clear() noexcept {
    tracked_.clear();
    emit_times_.clear();
    counts_ = {};
    suppressed_ = 0;
}

}  // namespace petit
