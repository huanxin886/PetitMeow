#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>

#include "../task_internal.hpp"
#include "../task_service_bundle.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/line_route.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/nav/woodcutting_vision.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/lexicon/ui_lexicon.hpp"
#include "petit/perception/ocr/ocr_utils.hpp"
#include "petit/services/eat_service.hpp"
#include "petit/services/guard_policy.hpp"
#include "petit/services/tool_service.hpp"
#include "petit/virtual_joystick.hpp"
#include "woodcut_hold.hpp"

namespace petit::nav {

// 砍树全系共享会话基础操作（正向白线 / 低俯角倒走 / 侧向平移 / 果园选树复用）：
// 统一收口时钟/停机判据、可中断等待、抓帧结算、背包/耐久停机检测、
// L2 AutoEatService（严守 GuardPolicy::woodcutting() 禁止运行期开轮盘）、
// L2 ToolService 斧头只读探测与开局切斧，以及 HoldChopCallbacks 组装。
class WoodcutSessionOps {
public:
    WoodcutSessionOps(TaskContext& ctx,
                      const AutoWoodcuttingConfig& cfg,
                      std::string log_prefix = "白线砍树")
        : ctx_(ctx),
          cfg_(cfg),
          log_prefix_(std::move(log_prefix)),
          safe_(ctx.mapper->safe_rect()),
          width_(ctx.mapper->frame_width()),
          height_(ctx.mapper->frame_height()),
          scale_(safe_.h / 720.0),
          bundle_(ctx, ctx.clock->now_s() + 60.0 * cfg.effective_max_total_minutes()) {
        bundle_.init_eat(make_woodcut_eat_config());
        bundle_.set_extra_stop([this]() {
            return ctx_.mapper->safe_rect() != safe_ ||
                   ctx_.mapper->frame_width() != width_ ||
                   ctx_.mapper->frame_height() != height_;
        });
        bundle_.set_capture_override([this]() -> Result<Image> {
            Image f = capture();
            if (f.empty()) {
                return Result<Image>::failure(ErrorCode::PerceptionEmptyFrame, log_prefix_ + "抓帧失败");
            }
            return Result<Image>::success(std::move(f));
        });
    }

    [[nodiscard]] static services::AutoEatServiceConfig make_woodcut_eat_config() noexcept {
        services::AutoEatServiceConfig ecfg{};
        // 挥斧动作期间 is_idle_hud 可能短暂为 false，不按空闲 HUD 强拒进食。
        ecfg.require_idle_hud = false;
        return ecfg;
    }

    [[nodiscard]] const Rect& safe() const noexcept { return safe_; }
    [[nodiscard]] int width() const noexcept { return width_; }
    [[nodiscard]] int height() const noexcept { return height_; }
    [[nodiscard]] double scale() const noexcept { return scale_; }
    [[nodiscard]] double deadline() const noexcept { return bundle_.deadline(); }

    [[nodiscard]] double now() const { return bundle_.now_s(); }

    [[nodiscard]] int server_minute() const noexcept {
        return cfg_.now_epoch_sec_override > 0
                   ? common::utc8_minute_of_day(cfg_.now_epoch_sec_override)
                   : -1;
    }

    [[nodiscard]] bool stopped() const {
        return bundle_.stopped();
    }

    [[nodiscard]] bool custom_deadline_reached() const {
        return cfg_.custom_stop && !ctx_.should_stop() && now() >= bundle_.deadline() &&
               ctx_.mapper->safe_rect() == safe_ &&
               ctx_.mapper->frame_width() == width_ &&
               ctx_.mapper->frame_height() == height_;
    }

    void wait(double duration) {
        (void)common::sleep_interruptible(
            ctx_.clock,
            duration,
            [this]() { return stopped(); },
            0.05);
    }

    [[nodiscard]] Image capture() {
        if (stopped()) return {};
        auto f = ctx_.frames->capture();
        if (!f.ok() || stopped() || f.value.width() != width_ || f.value.height() != height_ ||
            f.value.channels() < 3) {
            return {};
        }
        return std::move(f.value);
    }

    [[nodiscard]] bool capture_settled(Image& frame, double delay, bool require_change) {
        wait(delay);
        if (stopped()) return false;
        if (!require_change) {
            auto next = capture();
            if (next.empty()) return false;
            frame = std::move(next);
            return true;
        }
        for (int i = 0; i < 3 && !stopped(); ++i) {
            auto next = capture();
            if (next.empty()) return false;
            if (route_frame_changed(frame.view(), next.view())) {
                frame = std::move(next);
                return true;
            }
            wait(0.10);
        }
        PETIT_DBG_LOG(ctx_, "[WOODCUT] capture_settled_unchanged retries=3");
        return false;
    }

    [[nodiscard]] bool is_bag_or_tool_stopped(const ImageView& view) const {
        if (ctx_.ocr == nullptr || ctx_.mapper == nullptr || view.empty()) return false;
        const auto hits = petit::detail::ocr_roi(ctx_, view, ctx_.mapper->roi("center_toast"));
        return perception::default_ui_lexicon().is_bag_or_tool_stop(perception::extract_ocr_texts(hits));
    }

    [[nodiscard]] services::ServiceContext& make_service_context() noexcept {
        return bundle_.sctx();
    }

    [[nodiscard]] services::GuardPolicy make_eat_policy(bool allow_eat_flag, VirtualJoystick& joy) const {
        // 砍树运行期严禁打开工具轮盘（allow_tool_wheel=false），进食前先安全释放摇杆。
        services::GuardPolicy policy = services::GuardPolicy::woodcutting();
        policy.allow_eat = allow_eat_flag;
        policy.release_joystick = [&joy]() { joy.release_all(TouchReleaseReason::Interact); };
        return policy;
    }

    [[nodiscard]] bool is_low_stamina_now(const ImageView& view, VirtualJoystick& joy) {
        if (!ctx_.food || view.empty()) return false;
        bundle_.reset_frame(view);
        const auto v = bundle_.evaluate_stamina_synced(
            make_eat_policy(/*allow_eat_flag=*/true, joy), now());
        if (v.decision == services::StaminaDecision::LatchSuppressed ||
            v.decision == services::StaminaDecision::CooldownActive) {
            return false;
        }
        if (v.hunger_zero || v.low_stamina_toast) {
            PETIT_DBG_LOG(ctx_, "[WOODCUT] low_stamina hunger_zero=" +
                                    std::to_string(v.hunger_zero ? 1 : 0) + " toast=" +
                                    std::to_string(v.low_stamina_toast ? 1 : 0));
            return true;
        }
        return false;
    }

    [[nodiscard]] bool try_safe_eat(Image& cur, VirtualJoystick& joy, bool log_unconfirmed = true) {
        if (!ctx_.food || cur.empty()) return false;
        const services::GuardPolicy policy = make_eat_policy(cfg_.auto_eat, joy);
        const auto er = bundle_.execute_eat_synced(cur.view(), policy, now(), /*force_attempt=*/false);
        PETIT_DBG_LOG(ctx_, "[WOODCUT] try_safe_eat outcome=" +
                                std::to_string(static_cast<int>(er.outcome)) +
                                " hud_blocked=" + std::to_string(er.hud_pre_blocked ? 1 : 0));
        if (er.outcome == services::EatOutcome::AteRestored || er.outcome == services::EatOutcome::NotNeeded) {
            return capture_settled(cur, 0.10, /*require_change=*/false);
        }
        // 冷却退避或挥斧期间食物槽短暂隐藏超时（零错误、非 HUD 阻塞）：按暂缓续跑处理，严禁误判停机。
        if (er.outcome == services::EatOutcome::Deferred && !er.hud_pre_blocked) {
            petit::detail::emit_info(ctx_, log_prefix_ + "暂缓本轮补食（" + er.message + "），继续挥斧流程");
            return capture_settled(cur, 0.08, /*require_change=*/false);
        }
        if (log_unconfirmed) {
            const std::string_view diag_code = er.diagnostics.code();
            std::string diag_msg = log_prefix_ + "补食未确认";
            if (!diag_code.empty()) {
                diag_msg += " [" + std::string(diag_code) + "]";
            }
            if (!er.message.empty()) {
                diag_msg += "：" + er.message;
            }
            petit::detail::emit_warn(ctx_, diag_msg);
        }
        return false;
    }

    [[nodiscard]] bool probe_axe_ready(const ImageView& view) {
        if (view.empty() || stopped()) return false;
        bundle_.reset_frame(view);
        return bundle_.tool().probe_axe_ready(bundle_.sctx(), bundle_.fp());
    }

    [[nodiscard]] bool ensure_axe_equipped(Image& frame, VirtualJoystick& joy) {
        return ensure_woodcut_axe_equipped(
            ctx_,
            joy,
            frame,
            [this]() { return stopped(); },
            [this](double s) { wait(s); },
            [this]() { return capture(); });
    }

    [[nodiscard]] bool has_pickup_pill(const ImageView& frame) {
        return has_woodcut_pickup_pill(ctx_, frame, [this]() { return stopped(); });
    }

    [[nodiscard]] bool interact_pill(Image& frame,
                                     VirtualJoystick& joy,
                                     bool shake,
                                     bool quiet_if_missing = false,
                                     int* out_actions = nullptr) {
        return interact_woodcut_pill(
            ctx_,
            joy,
            frame,
            shake,
            [this]() { return stopped(); },
            [this](Image& f, double d, bool req) { return capture_settled(f, d, req); },
            quiet_if_missing,
            out_actions);
    }

    [[nodiscard]] Rect default_feedback_roi() const noexcept {
        const int roi_x = std::clamp(width_ / 2 - static_cast<int>(160.0 * scale_), 0, width_);
        const int roi_y = std::clamp(height_ / 2 - static_cast<int>(180.0 * scale_), 0, height_);
        return Rect{
            roi_x,
            roi_y,
            std::clamp(static_cast<int>(320.0 * scale_), 0, width_ - roi_x),
            std::clamp(static_cast<int>(300.0 * scale_), 0, height_ - roi_y),
        };
    }

    [[nodiscard]] HoldChopCallbacks make_hold_chop_callbacks(
        VirtualJoystick& joy,
        std::function<bool(const ImageView&)> has_trunk,
        Rect feedback_roi,
        bool check_axe_ready = true,
        bool log_unconfirmed_eat = true) {
        HoldChopCallbacks cb{};
        cb.is_stopped = [this]() { return stopped(); };
        cb.capture_frame = [this]() { return capture(); };
        cb.has_trunk = std::move(has_trunk);
        cb.has_pickup_pill = [this](const ImageView& view) { return has_pickup_pill(view); };
        if (check_axe_ready) {
            cb.is_axe_ready = [this](const ImageView& view) { return probe_axe_ready(view); };
        } else {
            cb.is_axe_ready = [](const ImageView&) { return true; };
        }
        cb.has_hit_feedback = [feedback_roi](const ImageView& before, const ImageView& after) {
            return detect_chop_hit_feedback(before, after, feedback_roi, false).hit;
        };
        cb.is_low_stamina = [this, &joy](const ImageView& view) { return is_low_stamina_now(view, joy); };
        cb.try_auto_eat = [this, &joy, log_unconfirmed_eat](Image& cur) {
            return try_safe_eat(cur, joy, log_unconfirmed_eat);
        };
        cb.is_bag_full = [this](const ImageView& view) { return is_bag_or_tool_stopped(view); };
        return cb;
    }

    [[nodiscard]] std::uint64_t next_frame_seq() noexcept {
        return bundle_.next_frame_seq();
    }

private:
    TaskContext& ctx_;
    const AutoWoodcuttingConfig& cfg_;
    std::string log_prefix_;
    Rect safe_{};
    int width_ = 0;
    int height_ = 0;
    double scale_ = 1.0;
    petit::detail::TaskServiceBundle bundle_;
};

} // namespace petit::nav
