#pragma once

#include <cmath>
#include <cstddef>
#include <deque>
#include <functional>
#include <optional>
#include <utility>

namespace petit {

// 待确认赶海出钳记录（对应上游 MaaPetit PR #1787 / #1452）。
struct PendingClampRecord {
    int clamp_no = 0;
    double issued_at_s = 0.0;
    int class_id = -1;
};

// 赶海出钳单调幂等结算追踪器（PR #1787）：
// - 出钳输入一经发出即在任何 stop/rescan/focus 守卫前调用 register_clamp() 单调幂等登记；
// - 忽略 clamp_no <= last_registered_clamp_ 的重复或乱序登记，避免主路径与复核路径重复入队；
// - 收获确认时调用 confirm_clamp() 移出队列并计入 confirmed_count_；
// - 超时、重扫或停止退出时调用 expire_pending() 将未确认出钳归入 unconfirmed_count_，
//   退出清理传 save=false 以避免在终态前覆写运行中状态摘要。
class ClampSettlementTracker {
public:
    using SaveCallback = std::function<void()>;

    static constexpr double kDefaultConfirmTimeoutS = 4.0;

    explicit ClampSettlementTracker(SaveCallback on_save = {})
        : on_save_(std::move(on_save)) {}

    void set_save_callback(SaveCallback on_save) { on_save_ = std::move(on_save); }

    // 单调幂等登记一次已发出的出钳：仅接受严格大于 last_registered_clamp_ 的正编号。
    bool register_clamp(int clamp_no, double now_s, int class_id = -1) {
        if (clamp_no <= last_registered_clamp_) {
            return false;
        }
        const double ts = std::isfinite(now_s) ? now_s : 0.0;
        pending_.push_back(PendingClampRecord{clamp_no, ts, class_id});
        last_registered_clamp_ = clamp_no;
        return true;
    }

    // 将指定编号的待确认出钳标记为已确认收获（幂等）。
    bool confirm_clamp(int clamp_no) {
        for (auto it = pending_.begin(); it != pending_.end(); ++it) {
            if (it->clamp_no == clamp_no) {
                pending_.erase(it);
                ++confirmed_count_;
                return true;
            }
        }
        return false;
    }

    // 结算超时或中断的未确认出钳并转入 unconfirmed_count_：
    // - force_all=false：仅结算满足 (now_s - issued_at_s) >= max_wait_s 的记录；
    // - force_all=true：立即将队列中全部未确认记录转入 unconfirmed_count_；
    // - save=true 且存在新转入记录时调用持久化回调；退出收尾传 save=false 防止覆写终态。
    std::size_t expire_pending(double now_s,
                               double max_wait_s,
                               bool force_all = false,
                               bool save = true) {
        const double wait_limit =
            (std::isfinite(max_wait_s) && max_wait_s >= 0.0) ? max_wait_s : 0.0;
        const bool valid_now = std::isfinite(now_s);
        std::size_t expired_now = 0;

        std::deque<PendingClampRecord> remaining;
        while (!pending_.empty()) {
            const PendingClampRecord rec = pending_.front();
            pending_.pop_front();
            const bool timed_out = valid_now && ((now_s - rec.issued_at_s) >= wait_limit);
            if (force_all || timed_out) {
                ++unconfirmed_count_;
                ++expired_now;
                last_expired_ = rec;
            } else {
                remaining.push_back(rec);
            }
        }
        pending_.swap(remaining);

        if (expired_now > 0u && save && on_save_) {
            on_save_();
            ++save_calls_;
        }
        return expired_now;
    }

    void reset() noexcept {
        pending_.clear();
        last_registered_clamp_ = 0;
        confirmed_count_ = 0;
        unconfirmed_count_ = 0;
        save_calls_ = 0;
        last_expired_.reset();
    }

    [[nodiscard]] int last_registered_clamp() const noexcept { return last_registered_clamp_; }
    [[nodiscard]] int confirmed_count() const noexcept { return confirmed_count_; }
    [[nodiscard]] int unconfirmed_count() const noexcept { return unconfirmed_count_; }
    [[nodiscard]] std::size_t pending_count() const noexcept { return pending_.size(); }
    [[nodiscard]] bool has_pending() const noexcept { return !pending_.empty(); }
    [[nodiscard]] const std::deque<PendingClampRecord>& pending() const noexcept { return pending_; }
    [[nodiscard]] const std::optional<PendingClampRecord>& last_expired() const noexcept {
        return last_expired_;
    }
    [[nodiscard]] std::size_t save_calls() const noexcept { return save_calls_; }

private:
    std::deque<PendingClampRecord> pending_;
    int last_registered_clamp_ = 0;
    int confirmed_count_ = 0;
    int unconfirmed_count_ = 0;
    std::size_t save_calls_ = 0;
    std::optional<PendingClampRecord> last_expired_;
    SaveCallback on_save_;
};

} // namespace petit
