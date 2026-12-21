#include "petit/cooking_task.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "petit/json_lite.hpp"
#include "petit/network_recovery.hpp"
#include "petit/png_loader.hpp"
#include "petit/radiant_screenshot.hpp"
#include "task_internal.hpp"

namespace petit {

namespace {

constexpr int kQuantityMaxPlusClicks = 6;
constexpr int kSlotMaxRetries = 2;
constexpr int kPostClickInsufficientConfirmFrames = 2;
constexpr int kPostClickDisabledConfirmFrames = 3;
constexpr int kHqConfirmMaxAttempts = 2;
constexpr double kSkipCooldownS = 0.18;
constexpr double kStage2CooldownS = 0.06;
constexpr double kRewardCooldownS = 0.40;
constexpr double kRewardFadeHoldS = 0.70;
constexpr double kPostSkipWindowS = 10.0;
constexpr double kRewardCloseWindowS = 4.0;
constexpr double kCookMenuArmWindowS = 8.0;
constexpr int kMaxRewardPresses = 5;
constexpr const char* kDefaultMiracleFeastDir = "overrides/cooking_screenshots/miracle_feast";

std::string trim_lower_ascii(std::string_view sv) {
    std::size_t a = 0;
    std::size_t b = sv.size();
    while (a < b && std::isspace(static_cast<unsigned char>(sv[a])) != 0) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(sv[b - 1])) != 0) --b;
    std::string out;
    out.reserve(b - a);
    for (std::size_t i = a; i < b; ++i) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(sv[i]))));
    }
    return out;
}

std::string trim_ascii(std::string_view sv) {
    std::size_t a = 0;
    std::size_t b = sv.size();
    while (a < b && std::isspace(static_cast<unsigned char>(sv[a])) != 0) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(sv[b - 1])) != 0) --b;
    return std::string(sv.substr(a, b - a));
}

bool parse_nonneg_int_string(std::string_view sv, int& out) {
    const std::string s = trim_lower_ascii(sv);
    if (s.empty()) return false;
    if (s == "unlimited" || s == "inf" || s == "infinite") {
        out = 0;
        return true;
    }
    int val = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        val = val * 10 + (c - '0');
        if (val > 100000) return false;
    }
    out = val;
    return true;
}

Image scale_tpl_xy(const Image& src, double sx, double sy, InterpMode mode) {
    if (src.empty() || (std::abs(sx - 1.0) < 0.02 && std::abs(sy - 1.0) < 0.02)) {
        return src;
    }
    const int w = std::max(2, static_cast<int>(std::lround(src.width() * sx)));
    const int h = std::max(2, static_cast<int>(std::lround(src.height() * sy)));
    return resize(src.view(), w, h, mode);
}

Image scale_tpl(const Image& src, double eff_scale, InterpMode mode) {
    return scale_tpl_xy(src, eff_scale, eff_scale, mode);
}

// #728: 非 16:9 窄屏（如 16:10 平板 vertical_scale=0.90）下纵向收窄并合并 ROI 覆盖范围。
Rect map_cook_roi(const CoordMapper& mapper, const RoiSpec& spec, int pad_y = 6) {
    const Rect base = mapper.map_roi(spec);
    const double vs = mapper.vertical_scale();
    if (base.empty() || vs >= 0.99) return base;
    if (spec.anchor == Anchor::BottomLeft || spec.anchor == Anchor::BottomCenter ||
        spec.anchor == Anchor::BottomRight) {
        const Rect sr = mapper.safe_rect();
        const Rect squeezed = CoordMapper::scale_bottom_anchored_roi(
            base, sr.y + sr.h, mapper.frame_height(), vs, pad_y);
        const int x0 = std::min(base.x, squeezed.x);
        const int y0 = std::min(base.y, squeezed.y);
        const int x1 = std::max(base.x + base.w, squeezed.x + squeezed.w);
        const int y1 = std::max(base.y + base.h, squeezed.y + squeezed.h);
        return Rect{x0, y0, x1 - x0, y1 - y0}.clamped(mapper.frame_width(), mapper.frame_height());
    }
    RoiSpec squeezed_spec = spec;
    squeezed_spec.y *= vs;
    squeezed_spec.h = std::max(4.0, spec.h * vs + static_cast<double>(pad_y));
    const Rect squeezed = mapper.map_roi(squeezed_spec);
    const int x0 = std::min(base.x, squeezed.x);
    const int y0 = std::min(base.y, squeezed.y);
    const int x1 = std::max(base.x + base.w, squeezed.x + squeezed.w);
    const int y1 = std::max(base.y + base.h, squeezed.y + squeezed.h);
    return Rect{x0, y0, x1 - x0, y1 - y0}.clamped(mapper.frame_width(), mapper.frame_height());
}

double dist3_bgr(const std::array<double, 3>& a, const std::array<double, 3>& b) {
    const double d0 = a[0] - b[0];
    const double d1 = a[1] - b[1];
    const double d2 = a[2] - b[2];
    return std::sqrt(d0 * d0 + d1 * d1 + d2 * d2);
}

// 将 OpenCV 8-bit H ∈ [0,179] 划分到 5 个宽容扇区，使蓝(93)/紫(144)/金(22) 稳居各自扇区中心。
int hue_sector_5(int h) {
    if (h <= 9 || h >= 161) return 0;   // 红/粉/玫红
    if (h <= 38) return 1;              // 橙/金黄
    if (h <= 75) return 2;              // 黄绿/翠绿
    if (h <= 114) return 3;             // 青/蓝
    return 4;                           // 靛/紫
}

double region_color_match_ratio(const ImageView& frame_bgr,
                                const Rect& roi,
                                const std::array<double, 3>& ref_bgr,
                                double max_dist) {
    const Rect r = roi.clamped(frame_bgr.width(), frame_bgr.height());
    if (r.empty() || frame_bgr.channels() < 3) return 0.0;
    int ok = 0;
    const int total = r.w * r.h;
    for (int y = r.y; y < r.y + r.h; ++y) {
        for (int x = r.x; x < r.x + r.w; ++x) {
            const std::uint8_t* p = frame_bgr.ptr(x, y);
            const double d0 = static_cast<double>(p[0]) - ref_bgr[0];
            const double d1 = static_cast<double>(p[1]) - ref_bgr[1];
            const double d2 = static_cast<double>(p[2]) - ref_bgr[2];
            if ((d0 * d0 + d1 * d1 + d2 * d2) <= max_dist * max_dist) {
                ++ok;
            }
        }
    }
    return static_cast<double>(ok) / static_cast<double>(std::max(1, total));
}

bool has_gold_reward_title_ink(const ImageView& patch_bgr) {
    if (patch_bgr.empty() || patch_bgr.channels() < 3) return false;
    int gold = 0;
    const int total = patch_bgr.width() * patch_bgr.height();
    for (int y = 0; y < patch_bgr.height(); ++y) {
        for (int x = 0; x < patch_bgr.width(); ++x) {
            const std::uint8_t* p = patch_bgr.ptr(x, y);
            std::uint8_t h = 0, sat = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, sat, v);
            if (h >= 14 && h <= 38 && sat >= 60 && v >= 150) {
                ++gold;
            }
        }
    }
    return static_cast<double>(gold) / static_cast<double>(std::max(1, total)) >=
           CookingDetector::kRewardTitleGoldMinRatio;
}

std::string quality_short_label_cn(CookMaxQuality q) {
    switch (q) {
    case CookMaxQuality::White: return "仅白色（普通）";
    case CookMaxQuality::Blue: return "蓝色及以下";
    case CookMaxQuality::Purple: return "紫色及以下";
    case CookMaxQuality::Gold: return "金色及以下";
    }
    return "蓝色及以下";
}

std::string slot_block_message_cn(std::string_view reason, CookMaxQuality max_quality) {
    const std::string scope = quality_short_label_cn(max_quality);
    if (reason == "radiant_slot") {
        return "检测到炫彩/焕彩食材进入右侧槽位（严禁消耗），已立即拒做并安全停机。";
    }
    if (reason == "blue_slot") {
        return "检测到蓝色（优质）食材进入右侧槽位，超出所选品质上限（" + scope + "），已安全停机。";
    }
    if (reason == "purple_slot") {
        return "检测到紫色（特优）食材进入右侧槽位，超出所选品质上限（" + scope + "），已安全停机。";
    }
    if (reason == "gold_slot") {
        return "检测到金色（顶级）食材进入右侧槽位，超出所选品质上限（" + scope + "），已安全停机。";
    }
    if (reason == "no_slots") {
        return "未检测到右侧食材槽位，已安全停机。";
    }
    if (reason == "unknown_slot") {
        return "右侧食材槽位品质未能确认为允许范围（" + scope + "，可能为未知/炫彩或遮挡），已安全停机。";
    }
    return "右侧食材槽位未通过品质安全校验（" + scope + "），已安全停机。";
}

// 3 阶段移动端出锅加速器（Stage 1 点击跳过图标 -> Stage 2 空白处连点 -> Stage 3 奖励淡入与确认），绝不发 keyevent 4。
class MobileCookingSkipController {
public:
    enum class Action { None, ClickSkip, ClickContinue };
    enum class Kind { Idle, Skip, Stage2, Reward, RewardFade, RewardClosing, Done };

    struct Decision {
        Action action = Action::None;
        Kind kind = Kind::Idle;
        Point click_pt{};
        double cooldown_s = 0.0;
    };

    MobileCookingSkipController(const MobileCookingVision& vision,
                                bool require_menu_gate,
                                bool enable_skip,
                                bool enable_confirm,
                                bool require_full_reward = false,
                                double post_skip_window_s = kPostSkipWindowS,
                                double skip_cooldown_s = kSkipCooldownS,
                                double stage2_cooldown_s = kStage2CooldownS,
                                double reward_cooldown_s = kRewardCooldownS,
                                double reward_fade_hold_s = kRewardFadeHoldS)
        : vision_(vision),
          require_menu_gate_(require_menu_gate),
          enable_skip_(enable_skip),
          enable_confirm_(enable_confirm),
          require_full_reward_(require_full_reward),
          post_skip_window_s_(std::max(1.0, post_skip_window_s)),
          skip_cooldown_s_(std::max(0.05, skip_cooldown_s)),
          stage2_cooldown_s_(std::max(0.05, stage2_cooldown_s)),
          reward_cooldown_s_(std::max(0.05, reward_cooldown_s)),
          reward_fade_hold_s_(std::max(0.0, reward_fade_hold_s)) {}

    bool in_stage2() const { return phase_ == Phase::Stage2; }

    void arm_from_cook_menu(double now_s) {
        cook_menu_armed_until_ = now_s + kCookMenuArmWindowS;
    }

    bool is_menu_armed(double now_s) const {
        return (!require_menu_gate_) || (now_s <= cook_menu_armed_until_);
    }

    void disarm_sequence() {
        phase_ = Phase::Idle;
        armed_until_ = 0.0;
        reward_miss_ = 0;
        reward_presses_ = 0;
        reward_fade_since_ = std::nullopt;
        reward_ready_since_ = std::nullopt;
    }

    Decision step(const ImageView& frame, const CoordMapper& mapper, double now_s, bool allow_standalone_reward) {
        if (frame.empty()) {
            return {};
        }
        if (cook_menu_armed_until_ > 0.0 && now_s > cook_menu_armed_until_) {
            cook_menu_armed_until_ = 0.0;
        }
        const Point safe_pt = CookingDetector::safe_continue_point(mapper);

        // #968：当 require_full_reward 开启时，先检查完整奖励结算页，防止残影跳过按钮或未淡入完成的结算页被提前误点。
        if (require_full_reward_ && enable_confirm_ &&
            (phase_ != Phase::Idle || (allow_standalone_reward && is_menu_armed(now_s)))) {
            if (auto rw = vision_.detect_reward(frame, mapper); rw.has_value()) {
                reward_fade_since_ = std::nullopt;
                if (phase_ == Phase::RewardClosing && reward_presses_ >= kMaxRewardPresses) {
                    disarm_sequence();
                    return {Action::None, Kind::Done, {}, 0.0};
                }
                if (phase_ != Phase::RewardClosing) {
                    if (!reward_ready_since_.has_value()) {
                        reward_ready_since_ = now_s;
                    }
                    if ((now_s - *reward_ready_since_) < reward_fade_hold_s_) {
                        return {Action::None, Kind::RewardFade, {}, 0.0};
                    }
                }
                return {Action::ClickContinue, Kind::Reward, safe_pt, reward_cooldown_s_};
            }
            reward_ready_since_ = std::nullopt;
        }

        // Stage 1: 点击右上角无键帽跳过图标。
        if (enable_skip_ && (phase_ != Phase::Idle || is_menu_armed(now_s))) {
            if (auto sk = vision_.detect_skip(frame, mapper); sk.has_value()) {
                return {Action::ClickSkip, Kind::Skip, sk->click_pt, skip_cooldown_s_};
            }
        }

        if (phase_ == Phase::Idle) {
            if (enable_confirm_ && allow_standalone_reward && is_menu_armed(now_s)) {
                if (!require_full_reward_) {
                    if (auto rw = vision_.detect_reward(frame, mapper); rw.has_value()) {
                        reward_fade_since_ = std::nullopt;
                        return {Action::ClickContinue, Kind::Reward, safe_pt, reward_cooldown_s_};
                    }
                }
                // #728/#968：若 Stage 1 漏检且结算页「点击屏幕继续」淡入延迟，保留金色「获得物品」标题兜底。
                if (vision_.detect_reward_title(frame, mapper).has_value()) {
                    if (!reward_fade_since_.has_value()) {
                        reward_fade_since_ = now_s;
                    }
                    if (require_full_reward_ || (now_s - *reward_fade_since_) < reward_fade_hold_s_) {
                        return {Action::None, Kind::RewardFade, {}, 0.0};
                    }
                    return {Action::ClickContinue, Kind::Reward, safe_pt, reward_cooldown_s_};
                }
                reward_fade_since_ = std::nullopt;
            } else {
                reward_fade_since_ = std::nullopt;
            }
            return {Action::None, Kind::Idle, {}, 0.0};
        }

        if (now_s > armed_until_) {
            disarm_sequence();
            return {Action::None, Kind::Done, {}, 0.0};
        }

        if (!enable_confirm_) {
            return {Action::None, Kind::Idle, {}, 0.0};
        }

        // Stage 3: 完整「获得物品」+「点击屏幕继续」结算界面（require_full_reward=false 路径）。
        if (!require_full_reward_) {
            if (auto rw = vision_.detect_reward(frame, mapper); rw.has_value()) {
                if (phase_ == Phase::RewardClosing && reward_presses_ >= kMaxRewardPresses) {
                    disarm_sequence();
                    return {Action::None, Kind::Done, {}, 0.0};
                }
                return {Action::ClickContinue, Kind::Reward, safe_pt, reward_cooldown_s_};
            }
        }

        // 一旦进入 RewardClosing，连续 2 帧不见结算页即收束，严禁退回盲点 Stage 2。
        if (phase_ == Phase::RewardClosing) {
            if (++reward_miss_ >= 2) {
                disarm_sequence();
                return {Action::None, Kind::Done, {}, 0.0};
            }
            return {Action::None, Kind::RewardClosing, {}, 0.0};
        }

        // Stage 2: 若金色「获得物品」横幅已淡入，短暂等待「点击屏幕继续」出现再单点关闭。
        if (vision_.detect_reward_title(frame, mapper).has_value()) {
            if (!reward_fade_since_.has_value()) {
                reward_fade_since_ = now_s;
            }
            if (require_full_reward_ || (now_s - *reward_fade_since_) < reward_fade_hold_s_) {
                return {Action::None, Kind::RewardFade, {}, 0.0};
            }
            return {Action::ClickContinue, Kind::Reward, safe_pt, reward_cooldown_s_};
        }
        reward_fade_since_ = std::nullopt;

        return {Action::ClickContinue, Kind::Stage2, safe_pt, stage2_cooldown_s_};
    }

    void on_acted(const Decision& d, double now_s) {
        if (d.action == Action::None) return;
        if (d.kind == Kind::Skip) {
            phase_ = Phase::Stage2;
            armed_until_ = now_s + post_skip_window_s_;
            reward_miss_ = 0;
            reward_presses_ = 0;
            reward_fade_since_ = std::nullopt;
            reward_ready_since_ = std::nullopt;
        } else if (d.kind == Kind::Reward) {
            if (phase_ != Phase::RewardClosing) {
                phase_ = Phase::RewardClosing;
                armed_until_ = now_s + kRewardCloseWindowS;
                reward_presses_ = 1;
            } else {
                ++reward_presses_;
            }
            reward_miss_ = 0;
            reward_fade_since_ = std::nullopt;
            reward_ready_since_ = std::nullopt;
            cook_menu_armed_until_ = std::max(cook_menu_armed_until_, now_s + kCookMenuArmWindowS);
        } else if (d.kind == Kind::Stage2) {
            phase_ = Phase::Stage2;
            reward_fade_since_ = std::nullopt;
            reward_ready_since_ = std::nullopt;
        }
    }

private:
    enum class Phase { Idle, Stage2, RewardClosing };

    const MobileCookingVision& vision_;
    bool require_menu_gate_ = true;
    bool enable_skip_ = true;
    bool enable_confirm_ = true;
    bool require_full_reward_ = false;
    double post_skip_window_s_ = kPostSkipWindowS;
    double skip_cooldown_s_ = kSkipCooldownS;
    double stage2_cooldown_s_ = kStage2CooldownS;
    double reward_cooldown_s_ = kRewardCooldownS;
    double reward_fade_hold_s_ = kRewardFadeHoldS;
    Phase phase_ = Phase::Idle;
    double cook_menu_armed_until_ = 0.0;
    double armed_until_ = 0.0;
    int reward_miss_ = 0;
    int reward_presses_ = 0;
    std::optional<double> reward_fade_since_;
    std::optional<double> reward_ready_since_;
};

struct MiracleFeastRoundTracker {
    bool enabled = false;
    bool handled = false;
    std::string dir;
    bool mask_uid = true;
    double pause_s = 1.5;

    bool try_capture(TaskContext& ctx,
                     const ImageView& frame,
                     AutoCookTaskResult& res,
                     const MobileCookingVision* vision = nullptr) {
        if (!enabled || handled || ctx.should_stop() || frame.empty()) {
            return false;
        }
        bool matched = false;
        if (vision != nullptr && ctx.mapper != nullptr) {
            const CookResultTitleKind title = vision->detect_result_title(frame, *ctx.mapper);
            if (title == CookResultTitleKind::MiracleFeast) {
                matched = true;
            } else if (title == CookResultTitleKind::Perfect) {
                handled = true;
                return false;
            }
        }
        if (!matched && ctx.ocr != nullptr) {
            const Rect full_roi{0, 0, frame.width(), frame.height()};
            const auto hits = ctx.ocr->recognize(frame, full_roi);
            for (const auto& h : hits) {
                if (is_miracle_feast_text(h.text)) {
                    matched = true;
                    break;
                }
            }
        }
        if (!matched || ctx.should_stop()) {
            return false;
        }

        handled = true;
        ++res.miracle_feast_detected;
        if (pause_s > 0.0 && ctx.clock != nullptr) {
            ctx.clock->sleep_s(pause_s);
        }
        if (ctx.should_stop()) {
            return true;
        }

        Image fresh_frame;
        ImageView primary{};
        if (ctx.frames != nullptr) {
            if (auto cap = ctx.frames->capture(); cap.ok() && !cap.value.empty()) {
                fresh_frame = std::move(cap.value);
                primary = fresh_frame.view();
            }
        }
        if (ctx.should_stop()) {
            return true;
        }

        RadiantScreenshotConfig shot_cfg{};
        shot_cfg.enabled = true;
        shot_cfg.dir = dir.empty() ? std::string(kDefaultMiracleFeastDir) : dir;
        shot_cfg.mask_uid = mask_uid;
        const auto saved = save_radiant_catch_screenshot(
            ctx, shot_cfg, primary, frame, "奇迹的盛宴", "miracle_feast");
        if (saved.saved) {
            ++res.miracle_feast_screenshots;
        }
        return true;
    }
};

void dismiss_hq_warning(TaskContext& ctx,
                        const MobileCookingVision& vision,
                        const Point& cancel_pt) {
    if (ctx.touch == nullptr) return;
    (void)ctx.touch->click(cancel_pt.x, cancel_pt.y);
    if (ctx.clock != nullptr) ctx.clock->sleep_s(0.35);
    if (ctx.should_stop() || ctx.frames == nullptr || ctx.mapper == nullptr) return;

    auto check = ctx.frames->capture();
    if (!check.ok() || check.value.empty()) return;
    if (auto still_open = vision.detect_high_quality_warning(check.value.view(), *ctx.mapper, true);
        still_open.has_value() && !ctx.should_stop()) {
        (void)ctx.touch->click(still_open->cancel_pt.x, still_open->cancel_pt.y);
        if (ctx.clock != nullptr) ctx.clock->sleep_s(0.35);
    }
}

struct MaximizeBatchOutcome {
    Image frame;
    std::optional<CookStartButtonHit> btn;
    int clicks = 0;
    std::optional<HighQualityWarningHit> hq_hit;
    bool capture_failed = false;
    std::string capture_error;
};

MaximizeBatchOutcome maximize_batch_quantity(TaskContext& ctx,
                                             const MobileCookingVision& vision,
                                             Image frame,
                                             CookStartButtonHit btn,
                                             double click_delay_s) {
    MaximizeBatchOutcome out{};
    out.frame = std::move(frame);
    out.btn = btn;

    for (int i = 0; i < kQuantityMaxPlusClicks; ++i) {
        if (ctx.should_stop() || !out.btn.has_value() || !out.btn->enabled) {
            break;
        }
        const auto plus_btn = vision.detect_quantity_plus_button(out.frame.view(), *ctx.mapper, out.btn);
        if (!plus_btn.has_value()) {
            break;
        }
        (void)ctx.touch->click(plus_btn->click_pt.x, plus_btn->click_pt.y);
        ++out.clicks;
        if (click_delay_s > 0.0) {
            ctx.clock->sleep_s(click_delay_s);
        }
        if (ctx.should_stop()) {
            break;
        }
        auto cap = ctx.frames->capture();
        if (!cap.ok()) {
            out.capture_failed = true;
            out.capture_error = cap.error;
            out.btn = std::nullopt;
            return out;
        }
        out.frame = std::move(cap.value);
        if (auto hq = vision.detect_high_quality_warning(out.frame.view(), *ctx.mapper, false);
            hq.has_value()) {
            out.btn = std::nullopt;
            out.hq_hit = hq;
            return out;
        }
        out.btn = vision.detect_cook_button(out.frame.view(), *ctx.mapper);
    }
    return out;
}

AutoCookTaskResult run_assist_only_loop(TaskContext& ctx,
                                        const AutoCookTaskConfig& cfg,
                                        const MobileCookingVision& vision) {
    AutoCookTaskResult res{};
    const int max_dishes = cfg.effective_assist_max_dishes();
    double armed_until = -1e9;
    double last_act = -1e9;
    double last_seen = ctx.clock->now_s();
    int reward_miss_streak = 0;
    bool saw_reward_in_dish = false;
    NetworkReconnectGuard net_guard{};
    MiracleFeastRoundTracker miracle_tracker{
        cfg.auto_miracle_feast_screenshot,
        false,
        cfg.miracle_feast_screenshot_dir,
        cfg.miracle_feast_screenshot_mask_uid,
        cfg.miracle_feast_pause_s,
    };

    while (!ctx.should_stop()) {
        if (max_dishes > 0 && res.dishes_completed >= max_dishes) {
            res.stop_reason = "max_dishes_reached";
            break;
        }
        const double now = ctx.clock->now_s();
        if (cfg.idle_timeout_s > 0.0 && (now - last_seen) >= cfg.idle_timeout_s) {
            res.stop_reason = "idle_timeout";
            break;
        }

        auto cap = ctx.frames->capture();
        if (!cap.ok()) {
            res.ok = false;
            res.stop_reason = "capture_failed";
            res.message = "截屏失败: " + cap.error;
            break;
        }
        const ImageView fv = cap.value.view();
        if (const auto nr = net_guard.check_throttled(
                ctx, fv, nullptr, 2.0, /*require_visual_hint=*/true, /*unconditional_ocr_interval_s=*/8.0);
            !nr.ok_to_continue()) {
            res.ok = false;
            res.error_code = nr.error_code;
            if (nr.is_fatal()) {
                res.stop_reason = "network_fatal";
                res.interrupt_reason = "network_fatal";
            } else {
                res.stop_reason = "manual_stop";
            }
            res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
            break;
        } else if (nr.recovered()) {
            last_seen = ctx.clock->now_s();
            continue;
        }
        const bool armed = (now <= armed_until);
        const Point safe_cont_pt = CookingDetector::safe_continue_point(*ctx.mapper);

        if (!armed) {
            if (auto hq = vision.detect_high_quality_warning(fv, *ctx.mapper, false); hq.has_value()) {
                ++res.hq_cancels;
                dismiss_hq_warning(ctx, vision, hq->cancel_pt);
                res.stop_reason = "hq_warning_modal";
                res.message = "检测到高品质食材确认弹窗，已点击「取消」并安全停机。";
                detail::emit_warn(ctx, res.message);
                break;
            }
            const auto slot_rep = MobileCookingVision::inspect_slots(fv, *ctx.mapper, cfg.max_quality);
            if (slot_rep.blocked_reason == "radiant_slot" ||
                slot_rep.blocked_reason == "gold_slot" ||
                slot_rep.blocked_reason == "purple_slot" ||
                slot_rep.blocked_reason == "blue_slot") {
                res.stop_reason = slot_rep.blocked_reason;
                res.message = slot_block_message_cn(slot_rep.blocked_reason, cfg.max_quality);
                detail::emit_warn(ctx, res.message);
                break;
            }
        }

        if (cfg.skip_animation) {
            if (auto sk = vision.detect_skip(fv, *ctx.mapper); sk.has_value() && (now - last_act) >= 0.40) {
                if (saw_reward_in_dish) {
                    ++res.dishes_completed;
                    ++res.rounds_completed;
                    detail::emit_ok(ctx, "完成第 " + std::to_string(res.dishes_completed) + " 道菜品");
                }
                (void)ctx.touch->click(sk->click_pt.x, sk->click_pt.y);
                ++res.skips;
                armed_until = now + 15.0;
                last_act = now;
                last_seen = now;
                saw_reward_in_dish = false;
                reward_miss_streak = 0;
                miracle_tracker.handled = false;
                ctx.clock->sleep_s(0.10);
                continue;
            }
        }

        if (cfg.auto_confirm && (armed || !cfg.skip_animation)) {
            if (auto rw = vision.detect_reward(fv, *ctx.mapper); rw.has_value() && (now - last_act) >= 0.40) {
                (void)miracle_tracker.try_capture(ctx, fv, res, &vision);
                if (ctx.should_stop()) break;
                (void)ctx.touch->click(safe_cont_pt.x, safe_cont_pt.y);
                ++res.rewards;
                saw_reward_in_dish = true;
                reward_miss_streak = 0;
                last_act = now;
                last_seen = now;
                ctx.clock->sleep_s(0.10);
                continue;
            }
            if (saw_reward_in_dish && ++reward_miss_streak >= 2) {
                ++res.dishes_completed;
                ++res.rounds_completed;
                detail::emit_ok(ctx, "完成第 " + std::to_string(res.dishes_completed) +
                                         (max_dishes > 0 ? ("/" + std::to_string(max_dishes)) : "") + " 道菜品");
                saw_reward_in_dish = false;
                reward_miss_streak = 0;
                miracle_tracker.handled = false;
            }
            if (auto sh = vision.detect_showcase(fv, *ctx.mapper); sh.has_value() && (now - last_act) >= 0.22) {
                (void)miracle_tracker.try_capture(ctx, fv, res, &vision);
                if (ctx.should_stop()) break;
                (void)ctx.touch->click(safe_cont_pt.x, safe_cont_pt.y);
                ++res.showcases;
                last_act = now;
                last_seen = now;
            }
        }
        ctx.clock->sleep_s(armed ? 0.10 : 0.20);
    }

    if (res.message.empty()) {
        if (ctx.should_stop()) {
            res.ok = false;
            res.stop_reason = "manual_stop";
            res.message = "自动烹饪（辅助模式）已手动停止";
        } else {
            res.message = "自动烹饪（辅助模式）完成";
        }
    }
    res.message += "：菜品 " + std::to_string(res.dishes_completed) +
                   "，跳过 " + std::to_string(res.skips) +
                   "，领奖 " + std::to_string(res.rewards) +
                   "，展示 " + std::to_string(res.showcases);
    if (res.miracle_feast_screenshots > 0) {
        res.message += "，奇迹盛宴截图 " + std::to_string(res.miracle_feast_screenshots);
    }
    return res;
}

} // namespace

// ---- 配置解析与枚举转换 ----

const char* cook_mode_to_string(CookMode mode) {
    switch (mode) {
    case CookMode::AutoCook: return "auto_cook";
    case CookMode::AssistOnly: return "assist_only";
    }
    return "auto_cook";
}

const char* cook_max_quality_to_string(CookMaxQuality quality) {
    switch (quality) {
    case CookMaxQuality::White: return "white";
    case CookMaxQuality::Blue: return "blue";
    case CookMaxQuality::Purple: return "purple";
    case CookMaxQuality::Gold: return "gold";
    }
    return "blue";
}

const char* mobile_cook_slot_rarity_to_string(MobileCookSlotRarity rarity) {
    switch (rarity) {
    case MobileCookSlotRarity::Normal: return "normal";
    case MobileCookSlotRarity::Blue: return "blue";
    case MobileCookSlotRarity::Purple: return "purple";
    case MobileCookSlotRarity::Gold: return "gold";
    case MobileCookSlotRarity::Radiant: return "radiant";
    case MobileCookSlotRarity::Unknown: break;
    }
    return "unknown";
}

CookMode parse_cook_mode(std::string_view raw) {
    const std::string norm = trim_lower_ascii(raw);
    if (norm == "assist_only" || norm == "assist") {
        return CookMode::AssistOnly;
    }
    return CookMode::AutoCook;
}

CookMaxQuality parse_cook_max_quality(std::string_view raw) {
    const std::string norm = trim_lower_ascii(raw);
    if (norm == "white" || norm == "normal") return CookMaxQuality::White;
    if (norm == "blue") return CookMaxQuality::Blue;
    if (norm == "purple") return CookMaxQuality::Purple;
    if (norm == "gold") return CookMaxQuality::Gold;
    return CookMaxQuality::Blue;
}

bool is_slot_rarity_allowed(MobileCookSlotRarity rarity, CookMaxQuality max_quality) {
    // 硬红线：Unknown 与 Radiant（炫彩/焕彩）在任何品质上限下绝对不允许消耗。
    if (rarity == MobileCookSlotRarity::Unknown || rarity == MobileCookSlotRarity::Radiant) {
        return false;
    }
    switch (max_quality) {
    case CookMaxQuality::White:
        return rarity == MobileCookSlotRarity::Normal;
    case CookMaxQuality::Blue:
        return rarity == MobileCookSlotRarity::Normal || rarity == MobileCookSlotRarity::Blue;
    case CookMaxQuality::Purple:
        return rarity == MobileCookSlotRarity::Normal || rarity == MobileCookSlotRarity::Blue ||
               rarity == MobileCookSlotRarity::Purple;
    case CookMaxQuality::Gold:
        return rarity == MobileCookSlotRarity::Normal || rarity == MobileCookSlotRarity::Blue ||
               rarity == MobileCookSlotRarity::Purple || rarity == MobileCookSlotRarity::Gold;
    }
    return false;
}

int AutoCookTaskConfig::effective_max_rounds() const {
    if (use_custom_rounds) {
        return std::clamp(custom_rounds, 0, 9999);
    }
    return std::clamp(max_rounds, 0, 10000);
}

int AutoCookTaskConfig::effective_assist_max_dishes() const {
    return std::clamp(max_dishes, 0, 500);
}

AutoCookTaskConfig AutoCookTaskConfig::from_json(std::string_view json_text) {
    AutoCookTaskConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& o = parsed.value;

    if (const auto* v = o.find("mode"); v && v->is_string()) {
        cfg.mode = parse_cook_mode(v->as_string());
    }
    if (const auto* v = o.find("max_quality"); v && v->is_string()) {
        cfg.max_quality = parse_cook_max_quality(v->as_string());
    }
    if (const auto* v = o.find("auto_max_batch"); v && v->is_bool()) {
        cfg.auto_max_batch = v->as_bool();
    }
    if (const auto* v = o.find("use_custom_rounds"); v && v->is_bool()) {
        cfg.use_custom_rounds = v->as_bool();
    }
    if (const auto* v = o.find("custom_rounds"); v != nullptr) {
        if (v->is_number()) {
            cfg.custom_rounds = std::clamp(v->as_int(0), 0, 9999);
        } else if (v->is_string()) {
            int parsed_cr = 0;
            if (parse_nonneg_int_string(v->as_string(), parsed_cr)) {
                cfg.custom_rounds = std::clamp(parsed_cr, 0, 9999);
            }
        }
    }
    if (const auto* v = o.find("recipe"); v && v->is_string()) {
        cfg.recipe = resolve_cooking_recipe_name(v->as_string());
    }
    if (const auto* v = o.find("max_rounds"); v != nullptr) {
        if (v->is_number()) {
            cfg.max_rounds = std::clamp(v->as_int(0), 0, 10000);
            cfg.has_explicit_max_rounds = true;
        } else if (v->is_string()) {
            int parsed_rounds = 0;
            if (parse_nonneg_int_string(v->as_string(), parsed_rounds)) {
                cfg.max_rounds = std::clamp(parsed_rounds, 0, 10000);
                cfg.has_explicit_max_rounds = true;
            }
        }
    }
    if (const auto* v = o.find("max_dishes"); v != nullptr) {
        if (v->is_number()) {
            cfg.max_dishes = std::clamp(v->as_int(20), 0, 500);
            cfg.has_explicit_max_dishes = true;
        } else if (v->is_string()) {
            int parsed_dishes = 20;
            if (parse_nonneg_int_string(v->as_string(), parsed_dishes)) {
                cfg.max_dishes = std::clamp(parsed_dishes, 0, 500);
                cfg.has_explicit_max_dishes = true;
            }
        }
    }
    if (const auto* v = o.find("skip_animation"); v && v->is_bool()) {
        cfg.skip_animation = v->as_bool();
    }
    if (const auto* v = o.find("auto_confirm"); v && v->is_bool()) {
        cfg.auto_confirm = v->as_bool();
    }
    if (const auto* v = o.find("auto_miracle_feast_screenshot"); v && v->is_bool()) {
        cfg.auto_miracle_feast_screenshot = v->as_bool();
    }
    if (const auto* v = o.find("miracle_feast_screenshot_dir"); v && v->is_string()) {
        cfg.miracle_feast_screenshot_dir = trim_ascii(v->as_string());
    }
    if (const auto* v = o.find("miracle_feast_screenshot_mask_uid"); v && v->is_bool()) {
        cfg.miracle_feast_screenshot_mask_uid = v->as_bool();
    }
    return cfg;
}

bool CookStartButtonHit::dimmed() const {
    return kind != CookButtonKind::Insufficient && !enabled &&
           (yellow_ratio + dimmed_yellow_ratio) >= MobileCookingVision::kStartBtnYellowMinRatio;
}

// ---- MobileCookingVision 实现 ----

void MobileCookingVision::set_start_btn(const Image& img, double tpl_scale) {
    start_btn_variants_.clear();
    add_start_btn_variant(img, tpl_scale);
}

void MobileCookingVision::set_insufficient_btn(const Image& img, double tpl_scale) {
    insufficient_btn_variants_.clear();
    add_insufficient_btn_variant(img, tpl_scale);
}

void MobileCookingVision::set_explore_btn(const Image& img, double tpl_scale) {
    explore_btn_variants_.clear();
    add_explore_btn_variant(img, tpl_scale);
}

void MobileCookingVision::set_hq_title(const Image& img, double tpl_scale) {
    hq_title_variants_.clear();
    add_hq_title_variant(img, tpl_scale);
}

void MobileCookingVision::set_hq_cancel(const Image& img, double tpl_scale) {
    hq_cancel_variants_.clear();
    add_hq_cancel_variant(img, tpl_scale);
}

void MobileCookingVision::set_hq_confirm(const Image& img, double tpl_scale) {
    hq_confirm_gray_ = img.empty() ? Image{} : to_gray8(img.view());
    hq_confirm_scale_ = tpl_scale > 0.0 ? tpl_scale : 1.0;
}

void MobileCookingVision::set_skip_icon(const Image& bgra_or_bgr, double /*tpl_scale*/) {
    stage_detector_.set_skip_icon(bgra_or_bgr);
    has_skip_tpl_ = !bgra_or_bgr.empty();
}

void MobileCookingVision::set_reward_title(const Image& img, double tpl_scale) {
    stage_detector_.set_reward_title(img);
    reward_title_variants_.clear();
    add_reward_title_variant(img, tpl_scale);
}

void MobileCookingVision::set_reward_continue(const Image& img, double tpl_scale) {
    stage_detector_.set_reward_continue(img);
    reward_cont_variants_.clear();
    add_reward_continue_variant(img, tpl_scale);
}

void MobileCookingVision::set_showcase_leaves(const Image& img, double /*tpl_scale*/) {
    stage_detector_.set_showcase_leaves(img);
    has_showcase_tpl_ = !img.empty();
}

void MobileCookingVision::add_start_btn_variant(const Image& img, double tpl_scale) {
    if (img.empty()) return;
    start_btn_variants_.push_back({to_gray8(img.view()), tpl_scale > 0.0 ? tpl_scale : 1.0});
}

void MobileCookingVision::add_insufficient_btn_variant(const Image& img, double tpl_scale) {
    if (img.empty()) return;
    insufficient_btn_variants_.push_back({to_gray8(img.view()), tpl_scale > 0.0 ? tpl_scale : 1.0});
}

void MobileCookingVision::add_explore_btn_variant(const Image& img, double tpl_scale) {
    if (img.empty()) return;
    explore_btn_variants_.push_back({to_gray8(img.view()), tpl_scale > 0.0 ? tpl_scale : 1.0});
}

void MobileCookingVision::add_hq_title_variant(const Image& img, double tpl_scale) {
    if (img.empty()) return;
    hq_title_variants_.push_back({to_gray8(img.view()), tpl_scale > 0.0 ? tpl_scale : 1.0});
}

void MobileCookingVision::add_hq_cancel_variant(const Image& img, double tpl_scale) {
    if (img.empty()) return;
    hq_cancel_variants_.push_back({to_gray8(img.view()), tpl_scale > 0.0 ? tpl_scale : 1.0});
}

void MobileCookingVision::add_reward_title_variant(const Image& img, double tpl_scale) {
    if (!img.empty()) {
        reward_title_variants_.push_back({to_gray8(img.view()), tpl_scale > 0.0 ? tpl_scale : 1.0});
    }
    has_reward_title_tpl_ = !reward_title_variants_.empty();
}

void MobileCookingVision::add_reward_continue_variant(const Image& img, double tpl_scale) {
    if (!img.empty()) {
        reward_cont_variants_.push_back({to_gray8(img.view()), tpl_scale > 0.0 ? tpl_scale : 1.0});
    }
    has_reward_cont_tpl_ = !reward_cont_variants_.empty();
}

void MobileCookingVision::add_miracle_marker(const Image& img, double tpl_scale) {
    if (img.empty()) return;
    miracle_marker_variants_.push_back({to_gray8(img.view()), tpl_scale > 0.0 ? tpl_scale : 1.0});
}

void MobileCookingVision::set_perfect_marker(const Image& img, double tpl_scale) {
    perfect_marker_variants_.clear();
    if (img.empty()) return;
    perfect_marker_variants_.push_back({to_gray8(img.view()), tpl_scale > 0.0 ? tpl_scale : 1.0});
}

Result<bool> MobileCookingVision::load_from_resolver(const ResourceResolver& resolver) {
    int loaded = 0;
    auto load_one = [&](std::string_view rel, auto setter) {
        if (auto p = resolver.resolve_image(rel); p.has_value()) {
            if (auto img = load_png_file(*p); img.ok()) {
                setter(img.value, resolver.resolve_image_scale_factor(rel));
                ++loaded;
            }
        }
    };

    load_one("exploration/cook_start_btn.png", [&](const Image& im, double sc) { set_start_btn(im, sc); });
    load_one("exploration/cook_start_btn_en.png", [&](const Image& im, double sc) { add_start_btn_variant(im, sc); });
    load_one("exploration/cook_insufficient_btn.png", [&](const Image& im, double sc) { set_insufficient_btn(im, sc); });
    load_one("exploration/cook_insufficient_btn_en.png", [&](const Image& im, double sc) { add_insufficient_btn_variant(im, sc); });
    load_one("exploration/cook_explore_btn.png", [&](const Image& im, double sc) { set_explore_btn(im, sc); });
    load_one("exploration/cook_explore_btn_en.png", [&](const Image& im, double sc) { add_explore_btn_variant(im, sc); });
    load_one("exploration/cook_hq_title.png", [&](const Image& im, double sc) { set_hq_title(im, sc); });
    load_one("exploration/cook_hq_title_en.png", [&](const Image& im, double sc) { add_hq_title_variant(im, sc); });
    load_one("exploration/cook_hq_cancel.png", [&](const Image& im, double sc) { set_hq_cancel(im, sc); });
    load_one("exploration/cook_hq_cancel_en.png", [&](const Image& im, double sc) { add_hq_cancel_variant(im, sc); });
    load_one("exploration/cook_hq_confirm.png", [&](const Image& im, double sc) { set_hq_confirm(im, sc); });
    load_one("exploration/cook_miracle_fork.png", [&](const Image& im, double sc) { add_miracle_marker(im, sc); });
    load_one("exploration/cook_miracle_feast_en.png", [&](const Image& im, double sc) { add_miracle_marker(im, sc); });
    load_one("exploration/cook_perfect_en.png", [&](const Image& im, double sc) { set_perfect_marker(im, sc); });

    // stage_detector_ 内部保留 720P/1080P 归一化缩放因子，供 detect_skip / detect_showcase 无损采样。
    if (auto sr = stage_detector_.load_from_resolver(resolver); sr.ok()) {
        has_skip_tpl_ = resolver.resolve_image("exploration/cook_skip_icon.png").has_value();
        has_showcase_tpl_ = resolver.resolve_image("exploration/cook_showcase_leaves.png").has_value();
        ++loaded;
    }
    load_one("exploration/cook_reward_title.png", [&](const Image& im, double sc) { add_reward_title_variant(im, sc); });
    load_one("exploration/cook_reward_title_en.png", [&](const Image& im, double sc) { add_reward_title_variant(im, sc); });
    load_one("exploration/cook_reward_continue.png", [&](const Image& im, double sc) { add_reward_continue_variant(im, sc); });
    load_one("exploration/cook_reward_continue_en.png", [&](const Image& im, double sc) { add_reward_continue_variant(im, sc); });

    if (loaded == 0) {
        return Result<bool>::failure("未加载到自动烹饪识别模板");
    }
    return Result<bool>::success(true);
}

bool MobileCookingVision::auto_cook_ready() const {
    return !start_btn_variants_.empty() && !hq_title_variants_.empty() && !hq_cancel_variants_.empty() &&
           has_skip_tpl_ && has_reward_title_tpl_ && has_reward_cont_tpl_;
}

bool MobileCookingVision::assist_ready() const {
    return has_skip_tpl_ || has_reward_title_tpl_ || has_reward_cont_tpl_ || has_showcase_tpl_;
}

CookResultTitleKind MobileCookingVision::detect_result_title(const ImageView& frame,
                                                             const CoordMapper& mapper) const {
    if (frame.empty() || frame.channels() < 3) return CookResultTitleKind::None;
    if (miracle_marker_variants_.empty() && perfect_marker_variants_.empty()) {
        return CookResultTitleKind::None;
    }
    const Rect roi = mapper.map_roi(kResultTitleRoi720);
    if (roi.empty()) return CookResultTitleKind::None;
    const Image crop_gray = to_gray8(frame.subview(roi));
    const double s = std::max(0.25, mapper.scale());

    for (const auto& v : miracle_marker_variants_) {
        const double eff_s = s * v.scale;
        const Image tpl = scale_tpl(v.gray, eff_s, eff_s < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
        if (tpl.width() <= crop_gray.width() && tpl.height() <= crop_gray.height()) {
            const MatchResult mr = match_template_best(crop_gray.view(), tpl.view(), MatchMethod::CCoeffNormed);
            if (mr.valid && mr.score >= kResultTitleCcThreshold) {
                return CookResultTitleKind::MiracleFeast;
            }
        }
    }
    for (const auto& v : perfect_marker_variants_) {
        const double eff_s = s * v.scale;
        const Image tpl = scale_tpl(v.gray, eff_s, eff_s < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
        if (tpl.width() <= crop_gray.width() && tpl.height() <= crop_gray.height()) {
            const MatchResult mr = match_template_best(crop_gray.view(), tpl.view(), MatchMethod::CCoeffNormed);
            if (mr.valid && mr.score >= kResultTitleCcThreshold) {
                return CookResultTitleKind::Perfect;
            }
        }
    }
    return CookResultTitleKind::None;
}

std::optional<CookStartButtonHit> MobileCookingVision::detect_cook_button(const ImageView& frame,
                                                                          const CoordMapper& mapper) const {
    if (frame.empty() || frame.channels() < 3) return std::nullopt;
    if (start_btn_variants_.empty() && insufficient_btn_variants_.empty()) return std::nullopt;

    const Rect roi = map_cook_roi(mapper, kStartBtnRoi720);
    if (roi.empty()) return std::nullopt;
    const Image crop_bgr = to_bgr24(frame.subview(roi));
    const Image crop_gray = to_gray8(crop_bgr.view());
    const double s = std::max(0.25, mapper.scale());
    const double vs = mapper.vertical_scale();

    std::optional<CookStartButtonHit> best_start;
    for (const auto& v : start_btn_variants_) {
        const double eff_s = s * v.scale;
        const Image tpl = scale_tpl_xy(v.gray, eff_s, eff_s * vs,
                                       eff_s < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
        if (tpl.width() <= crop_gray.width() && tpl.height() <= crop_gray.height()) {
            const MatchResult mr = match_template_best(crop_gray.view(), tpl.view(), MatchMethod::CCoeffNormed);
            if (mr.valid && mr.score >= kStartBtnCcThreshold &&
                (!best_start.has_value() || mr.score > best_start->score)) {
                const Rect local_box{mr.location.x, mr.location.y, tpl.width(), tpl.height()};
                const ImageView patch = crop_bgr.subview(local_box);
                int yellow = 0;
                int dimmed_yellow = 0;
                int teal = 0;
                const int total = std::max(1, patch.width() * patch.height());
                for (int y = 0; y < patch.height(); ++y) {
                    for (int x = 0; x < patch.width(); ++x) {
                        const std::uint8_t* p = patch.ptr(x, y);
                        std::uint8_t h = 0, sat = 0, val = 0;
                        bgr_to_hsv_pixel(p[0], p[1], p[2], h, sat, val);
                        if (h >= 15 && h <= 32) {
                            if (sat >= kStartBtnYellowMinSat && val >= kStartBtnBrightMinVal) {
                                ++yellow;
                            } else if (sat >= kStartBtnDimmedMinSat && val >= kStartBtnDimmedMinVal &&
                                       val < kStartBtnBrightMinVal) {
                                ++dimmed_yellow;
                            }
                        } else if (h >= 80 && h <= 105 && sat >= 80 && val >= 120) {
                            ++teal;
                        }
                    }
                }
                const double y_ratio = static_cast<double>(yellow) / static_cast<double>(total);
                const double d_ratio = static_cast<double>(dimmed_yellow) / static_cast<double>(total);
                const double t_ratio = static_cast<double>(teal) / static_cast<double>(total);
                // 防止青绿色「探索菜肴」按钮在灰度相关度接近阈值时串判为「开始烹饪」。
                if (!(t_ratio >= kExploreBtnTealMinRatio && y_ratio < 0.10 && d_ratio < 0.10)) {
                    const Rect abs_box{roi.x + local_box.x, roi.y + local_box.y, local_box.w, local_box.h};
                    CookStartButtonHit hit{};
                    hit.click_pt = abs_box.center();
                    hit.box = abs_box;
                    hit.score = mr.score;
                    hit.yellow_ratio = y_ratio;
                    hit.dimmed_yellow_ratio = d_ratio;
                    hit.enabled = (y_ratio >= kStartBtnYellowMinRatio);
                    hit.kind = CookButtonKind::Start;
                    best_start = hit;
                }
            }
        }
    }
    if (best_start.has_value()) {
        return best_start;
    }

    std::optional<CookStartButtonHit> best_insuff;
    for (const auto& v : insufficient_btn_variants_) {
        const double eff_s = s * v.scale;
        const Image tpl = scale_tpl_xy(v.gray, eff_s, eff_s * vs,
                                       eff_s < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
        if (tpl.width() <= crop_gray.width() && tpl.height() <= crop_gray.height()) {
            const MatchResult mr = match_template_best(crop_gray.view(), tpl.view(), MatchMethod::CCoeffNormed);
            if (mr.valid && mr.score >= kStartBtnCcThreshold &&
                (!best_insuff.has_value() || mr.score > best_insuff->score)) {
                const Rect local_box{mr.location.x, mr.location.y, tpl.width(), tpl.height()};
                if (patch_gray_std(crop_gray.view(), local_box) >= 10.0) {
                    const Rect abs_box{roi.x + local_box.x, roi.y + local_box.y, local_box.w, local_box.h};
                    CookStartButtonHit hit{};
                    hit.click_pt = abs_box.center();
                    hit.box = abs_box;
                    hit.score = mr.score;
                    hit.yellow_ratio = 0.0;
                    hit.dimmed_yellow_ratio = 0.0;
                    hit.enabled = false;
                    hit.kind = CookButtonKind::Insufficient;
                    best_insuff = hit;
                }
            }
        }
    }
    return best_insuff;
}

std::optional<CookExploreButtonHit> MobileCookingVision::detect_explore_button(const ImageView& frame,
                                                                               const CoordMapper& mapper) const {
    if (explore_btn_variants_.empty() || frame.empty() || frame.channels() < 3) return std::nullopt;
    const Rect roi = map_cook_roi(mapper, kStartBtnRoi720);
    if (roi.empty()) return std::nullopt;

    const Image crop_bgr = to_bgr24(frame.subview(roi));
    const Image crop_gray = to_gray8(crop_bgr.view());
    const double s = std::max(0.25, mapper.scale());
    const double vs = mapper.vertical_scale();
    std::optional<CookExploreButtonHit> best_hit;
    for (const auto& v : explore_btn_variants_) {
        const double eff_s = s * v.scale;
        const Image tpl = scale_tpl_xy(v.gray, eff_s, eff_s * vs,
                                       eff_s < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
        if (tpl.width() > crop_gray.width() || tpl.height() > crop_gray.height()) continue;

        const MatchResult mr = match_template_best(crop_gray.view(), tpl.view(), MatchMethod::CCoeffNormed);
        if (!mr.valid || mr.score < kExploreBtnCcThreshold) continue;
        if (best_hit.has_value() && mr.score <= best_hit->score) continue;

        const Rect local_box{mr.location.x, mr.location.y, tpl.width(), tpl.height()};
        const ImageView patch = crop_bgr.subview(local_box);
        int teal = 0;
        const int total = std::max(1, patch.width() * patch.height());
        for (int y = 0; y < patch.height(); ++y) {
            for (int x = 0; x < patch.width(); ++x) {
                const std::uint8_t* p = patch.ptr(x, y);
                std::uint8_t h = 0, sat = 0, val = 0;
                bgr_to_hsv_pixel(p[0], p[1], p[2], h, sat, val);
                if (h >= 80 && h <= 105 && sat >= 80 && val >= 120) {
                    ++teal;
                }
            }
        }
        const double teal_ratio = static_cast<double>(teal) / static_cast<double>(total);
        if (teal_ratio < kExploreBtnTealMinRatio) continue;

        const Rect abs_box{roi.x + local_box.x, roi.y + local_box.y, local_box.w, local_box.h};
        best_hit = CookExploreButtonHit{abs_box.center(), abs_box, mr.score, teal_ratio};
    }
    return best_hit;
}

std::optional<QuantityPlusButtonHit> MobileCookingVision::detect_quantity_plus_button(
    const ImageView& frame,
    const CoordMapper& mapper,
    const std::optional<CookStartButtonHit>& cook_btn,
    double horizontal_scale) const {
    if (frame.empty() || frame.channels() < 3) return std::nullopt;
    const auto btn = cook_btn.has_value() ? cook_btn : detect_cook_button(frame, mapper);
    if (!btn.has_value() || !btn->enabled) return std::nullopt;

    const double s = std::max(0.25, mapper.scale());
    const double h_scale = (std::isfinite(horizontal_scale) && horizontal_scale > 0.0)
                               ? std::clamp(horizontal_scale, 0.35, 1.0)
                               : 1.0;
    const bool need_desquash = (h_scale < 0.999);
    const int bx = btn->box.x;
    const int bcy = btn->click_pt.y;
    // #759/#1311：不同语言开始烹饪按钮模板裁切宽度不同，x 范围同时覆盖按钮左偏与 HUD 固定锚点；
    // 超宽屏横向压缩帧（h_scale < 1.0）按 h_scale 收缩横向 ROI 并在反拉伸（desquash）后保持圆形与十字对比度校验。
    const Point hud_plus = mapper.map_point(kQuantityPlusPoint720);
    const int rel_x0 = static_cast<int>(std::lround(bx - 148.0 * s * h_scale));
    const int rel_x1 = static_cast<int>(std::lround(bx - 74.0 * s * h_scale));
    const int hud_x0 = static_cast<int>(std::lround(hud_plus.x - 32.0 * s * h_scale));
    const int hud_x1 = static_cast<int>(std::lround(hud_plus.x + 32.0 * s * h_scale));
    const int x0 = std::clamp(std::min(rel_x0, hud_x0), 0, frame.width());
    const int x1 = std::clamp(std::max(rel_x1, hud_x1), 0, frame.width());
    const int y0 = std::clamp(static_cast<int>(std::lround(bcy - 26.0 * s)), 0, frame.height());
    const int y1 = std::clamp(static_cast<int>(std::lround(bcy + 42.0 * s)), 0, frame.height());
    const int raw_w = x1 - x0;
    const int raw_h = y1 - y0;
    const int min_w = std::max(10, static_cast<int>(std::lround(22.0 * s)));
    const int max_w = std::max(min_w + 4, static_cast<int>(std::lround(48.0 * s)));
    const int min_h = std::max(10, static_cast<int>(std::lround(20.0 * s)));
    const int max_h = std::max(min_h + 4, static_cast<int>(std::lround(48.0 * s)));
    const int min_area = std::max(60, static_cast<int>(std::lround(240.0 * s * s)));
    if (raw_w < std::max(6, static_cast<int>(std::lround(min_w * h_scale))) || raw_h < min_h) {
        return std::nullopt;
    }

    Image desquashed_roi;
    ImageView roi_view = frame.subview({x0, y0, raw_w, raw_h});
    if (need_desquash) {
        const int target_w = std::max(raw_w, static_cast<int>(std::lround(static_cast<double>(raw_w) / h_scale)));
        desquashed_roi = resize(roi_view, target_w, raw_h, InterpMode::Bilinear);
        if (desquashed_roi.empty()) return std::nullopt;
        roi_view = desquashed_roi.view();
    }
    const int roi_w = roi_view.width();
    const int roi_h = roi_view.height();
    if (roi_w < min_w || roi_h < min_h) return std::nullopt;
    const double x_ratio = static_cast<double>(raw_w) / static_cast<double>(std::max(1, roi_w));

    Image white_mask(roi_w, roi_h, 1, 0);
    for (int y = 0; y < roi_h; ++y) {
        std::uint8_t* mr = white_mask.row(y);
        for (int x = 0; x < roi_w; ++x) {
            const std::uint8_t* p = roi_view.ptr(x, y);
            std::uint8_t h = 0, sat = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, sat, v);
            if (sat <= kQuantityPlusWhiteMaxSat && v >= kQuantityPlusWhiteMinVal) {
                mr[x] = 255;
            }
        }
    }

    const auto comps = connected_components(white_mask.view());
    if (comps.empty()) return std::nullopt;

    const int rad = std::max(6, static_cast<int>(std::lround(12.0 * s)));
    const double expected_cx = static_cast<double>(bx) - kQuantityPlusRelDx720 * s * h_scale;
    const double expected_cy = static_cast<double>(bcy) + kQuantityPlusRelDy720 * s;

    bool has_best = false;
    double best_dist = 1e9;
    QuantityPlusButtonHit best_hit{};

    for (const auto& c : comps) {
        if (c.area < min_area || c.w < min_w || c.w > max_w || c.h < min_h || c.h > max_h) {
            continue;
        }
        const double aspect = static_cast<double>(c.w) / static_cast<double>(std::max(1, c.h));
        const double fill = static_cast<double>(c.area) / static_cast<double>(std::max(1, c.w * c.h));
        if (aspect < 0.65 || aspect > 1.45 || fill < 0.40 || fill > 0.88) {
            continue;
        }

        // 计算白色圆盘像素质心，保证与实机标定圆心一致。
        double sum_x = 0.0;
        double sum_y = 0.0;
        int cnt = 0;
        for (int yy = c.y; yy < c.y + c.h; ++yy) {
            const std::uint8_t* mr = white_mask.row(yy);
            for (int xx = c.x; xx < c.x + c.w; ++xx) {
                if (mr[xx] != 0) {
                    sum_x += static_cast<double>(xx);
                    sum_y += static_cast<double>(yy);
                    ++cnt;
                }
            }
        }
        if (cnt <= 0) continue;
        const double cx_roi = sum_x / static_cast<double>(cnt);
        const double cy_roi = sum_y / static_cast<double>(cnt);
        const int icx_roi = static_cast<int>(std::lround(cx_roi));
        const int icy_roi = static_cast<int>(std::lround(cy_roi));
        if (icx_roi - rad < 0 || icx_roi + rad >= roi_w ||
            icy_roi - rad < 0 || icy_roi + rad >= roi_h) {
            continue;
        }

        double diag_sum = 0.0;
        double cross_sum = 0.0;
        int diag_cnt = 0;
        int cross_cnt = 0;
        for (int dy = -rad; dy <= rad; ++dy) {
            for (int dx = -rad; dx <= rad; ++dx) {
                const double rx = static_cast<double>(dx) / s;
                const double ry = static_cast<double>(dy) / s;
                const double adx = std::abs(rx);
                const double ady = std::abs(ry);
                const double d = std::hypot(rx, ry);
                const bool is_cross = (adx <= 2.0 && ady <= 6.0) || (ady <= 2.0 && adx <= 6.0);
                const bool is_diag = (d >= 6.0 && d <= 11.0 && adx >= 4.0 && ady >= 4.0);
                if (!is_cross && !is_diag) continue;
                const std::uint8_t* p = roi_view.ptr(icx_roi + dx, icy_roi + dy);
                const double v = static_cast<double>(std::max({p[0], p[1], p[2]}));
                if (is_cross) {
                    cross_sum += v;
                    ++cross_cnt;
                } else {
                    diag_sum += v;
                    ++diag_cnt;
                }
            }
        }
        if (diag_cnt <= 0 || cross_cnt <= 0) continue;
        const double diag_v = diag_sum / static_cast<double>(diag_cnt);
        const double cross_v = cross_sum / static_cast<double>(cross_cnt);
        const double contrast = diag_v - cross_v;
        if (diag_v < kQuantityPlusDiagMinVal || cross_v > kQuantityPlusCrossMaxVal ||
            contrast < kQuantityPlusContrastMin) {
            continue;
        }

        const int abs_cx = x0 + static_cast<int>(std::lround(cx_roi * x_ratio));
        const int abs_cy = y0 + icy_roi;
        const double dist = std::hypot(static_cast<double>(abs_cx) - expected_cx,
                                       static_cast<double>(abs_cy) - expected_cy);
        QuantityPlusButtonHit cand{
            {abs_cx, abs_cy},
            {
                x0 + static_cast<int>(std::lround(static_cast<double>(c.x) * x_ratio)),
                y0 + c.y,
                std::max(1, static_cast<int>(std::lround(static_cast<double>(c.w) * x_ratio))),
                c.h,
            },
            contrast,
            diag_v,
            cross_v,
        };
        if (!has_best || dist < best_dist || (std::abs(dist - best_dist) < 1.0 && contrast > best_hit.contrast)) {
            has_best = true;
            best_dist = dist;
            best_hit = cand;
        }
    }
    return has_best ? std::optional<QuantityPlusButtonHit>(best_hit) : std::nullopt;
}

MobileIngredientSlot MobileCookingVision::classify_slot_bg_pixels(
    const std::vector<std::array<double, 3>>& bgr_pixels) {
    MobileIngredientSlot out{};
    if (bgr_pixels.empty()) return out;

    int n_purple = 0;
    int n_gold = 0;
    int n_blue = 0;
    int n_normal = 0;
    int n_chromatic_other = 0;
    std::array<int, 5> hue_counts{};

    for (const auto& px : bgr_pixels) {
        const double b = px[0], g = px[1], r = px[2];
        const double max_c = std::max({b, g, r});
        const double min_c = std::min({b, g, r});

        const bool is_purple =
            (dist3_bgr(px, CookingDetector::kSlotSwatchPurpleBgr) <= 24.0) ||
            ((b - g) >= 16.0 && (r - g) >= 14.0 && max_c >= 100.0 && max_c <= 215.0);
        const bool is_gold =
            (dist3_bgr(px, CookingDetector::kSlotSwatchGoldBgr) <= 28.0) ||
            ((r - b) >= 90.0 && (g - b) >= 65.0 && r >= 155.0 && g >= 120.0 && b <= 115.0);
        const bool is_blue =
            !is_purple && !is_gold &&
            ((dist3_bgr(px, CookingDetector::kSlotSwatchBlueBgr) <= 24.0) ||
             ((b - r) >= 35.0 && (g - r) >= 30.0 && std::abs(b - g) <= 22.0 && b >= 145.0 && b <= 220.0));
        const bool is_normal =
            !is_purple && !is_gold && !is_blue &&
            ((dist3_bgr(px, CookingDetector::kSlotSwatchNormalBgr) <= 22.0) ||
             ((max_c - min_c) <= 18.0 && max_c >= 172.0 && max_c <= 228.0));

        if (is_purple) ++n_purple;
        if (is_gold) ++n_gold;
        if (is_blue) ++n_blue;
        if (is_normal) ++n_normal;

        const auto cb = static_cast<std::uint8_t>(std::clamp(std::lround(b), 0L, 255L));
        const auto cg = static_cast<std::uint8_t>(std::clamp(std::lround(g), 0L, 255L));
        const auto cr = static_cast<std::uint8_t>(std::clamp(std::lround(r), 0L, 255L));
        std::uint8_t h = 0, sat = 0, v = 0;
        bgr_to_hsv_pixel(cb, cg, cr, h, sat, v);
        if (sat >= 42 && v >= 90) {
            ++hue_counts[static_cast<std::size_t>(hue_sector_5(h))];
        }
        if (!is_purple && !is_gold && !is_blue && !is_normal && sat >= 55 && v >= 85) {
            ++n_chromatic_other;
        }
    }

    const double inv = 1.0 / static_cast<double>(bgr_pixels.size());
    out.purple_ratio = static_cast<double>(n_purple) * inv;
    out.gold_ratio = static_cast<double>(n_gold) * inv;
    out.blue_ratio = static_cast<double>(n_blue) * inv;
    out.normal_ratio = static_cast<double>(n_normal) * inv;
    out.chromatic_other_ratio = static_cast<double>(n_chromatic_other) * inv;

    int distinct_buckets = 0;
    for (int cnt : hue_counts) {
        if (static_cast<double>(cnt) * inv >= 0.12) {
            ++distinct_buckets;
        }
    }
    out.distinct_hue_buckets = distinct_buckets;

    // 炫彩/焕彩食材判定：多色相虹彩渐变或高彩非四档标准色，在任何品质上限下绝对阻断。
    const bool multi_hue_radiant =
        (distinct_buckets >= 2) ||
        (out.gold_ratio >= 0.12 && out.purple_ratio >= 0.12) ||
        ((out.gold_ratio >= 0.15 || out.purple_ratio >= 0.15) &&
         (out.blue_ratio >= 0.15 || out.chromatic_other_ratio >= 0.15)) ||
        (out.chromatic_other_ratio >= 0.45);
    if (multi_hue_radiant) {
        out.rarity = MobileCookSlotRarity::Radiant;
        return out;
    }

    if (out.gold_ratio >= CookingDetector::kSlotNormalMinRatio &&
        out.purple_ratio < CookingDetector::kSlotRareContaminationMax &&
        out.blue_ratio < 0.12 && out.chromatic_other_ratio < 0.15) {
        out.rarity = MobileCookSlotRarity::Gold;
    } else if (out.purple_ratio >= CookingDetector::kSlotNormalMinRatio &&
               out.gold_ratio < CookingDetector::kSlotRareContaminationMax &&
               out.blue_ratio < 0.12 && out.chromatic_other_ratio < 0.15) {
        out.rarity = MobileCookSlotRarity::Purple;
    } else if (out.blue_ratio >= CookingDetector::kSlotNormalMinRatio &&
               out.purple_ratio < CookingDetector::kSlotRareContaminationMax &&
               out.gold_ratio < CookingDetector::kSlotRareContaminationMax &&
               out.chromatic_other_ratio < 0.15) {
        out.rarity = MobileCookSlotRarity::Blue;
    } else if (out.normal_ratio >= CookingDetector::kSlotNormalMinRatio &&
               out.purple_ratio < CookingDetector::kSlotRareContaminationMax &&
               out.gold_ratio < CookingDetector::kSlotRareContaminationMax &&
               out.blue_ratio < CookingDetector::kSlotRareContaminationMax &&
               out.chromatic_other_ratio < 0.15) {
        out.rarity = MobileCookSlotRarity::Normal;
    } else {
        out.rarity = MobileCookSlotRarity::Unknown;
    }
    return out;
}

MobileSlotSafetyReport MobileCookingVision::inspect_slots(const ImageView& frame_bgr,
                                                          const CoordMapper& mapper,
                                                          CookMaxQuality max_quality) {
    MobileSlotSafetyReport rep{};
    rep.max_quality = max_quality;
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        rep.blocked_reason = "no_slots";
        return rep;
    }

    const double s = std::max(0.25, mapper.scale());
    const double vs = std::max(0.50, mapper.vertical_scale());
    const int rad = std::max(10, static_cast<int>(std::lround(kSlotPatchRadius720 * s)));
    const int nms_dy = std::max(14, static_cast<int>(std::lround(kSlotNmsMinDy720 * s * vs)));
    const int probe_dx = std::max(6, static_cast<int>(std::lround(kSlotProbeDx720 * s)));
    constexpr double kRimMinRatio = 0.62;
    constexpr double kRimMinContrast = 24.0;
    constexpr double kRadToDeg = 180.0 / 3.14159265358979323846;

    // 移动端实机标定左弧采样环：r_rim = 38..41, r_bg = 31..35（非 16:9 窄屏按 vs 适配椭圆纵轴）。
    std::vector<std::pair<int, int>> rim_offs;
    std::vector<std::pair<int, int>> bg_offs;
    const double r_rim_lo = kSlotRimRadiusLo720 * s;
    const double r_rim_hi = kSlotRimRadiusHi720 * s;
    const double r_bg_lo = kSlotBgRadiusLo720 * s;
    const double r_bg_hi = kSlotBgRadiusHi720 * s;
    for (int dy = -rad; dy <= rad; ++dy) {
        for (int dx = -rad; dx <= rad; ++dx) {
            const double ang = std::atan2(static_cast<double>(dy), static_cast<double>(dx)) * kRadToDeg;
            if (ang < 100.0 && ang > -90.0) continue;
            const double d = std::hypot(static_cast<double>(dx), static_cast<double>(dy) / vs);
            if (d >= r_rim_lo && d <= r_rim_hi) rim_offs.emplace_back(dx, dy);
            if (d >= r_bg_lo && d <= r_bg_hi) bg_offs.emplace_back(dx, dy);
        }
    }
    if (rim_offs.empty() || bg_offs.empty()) {
        rep.blocked_reason = "no_slots";
        return rep;
    }

    struct SlotCand { double score; int cx; int cy; };
    std::vector<SlotCand> cands;
    for (int y720 = kSlotScanYMin720; y720 <= kSlotScanYMax720; y720 += 2) {
        double best_sc = 0.0;
        int best_cx = 0;
        int best_cy = 0;
        for (double rdx : kSlotRightDxCandidates720) {
            const Point c = mapper.map_point({Anchor::TopRight, rdx, static_cast<double>(y720)});
            if (c.x - rad < 0 || c.x + rad >= frame_bgr.width() ||
                c.y - rad < 0 || c.y + rad >= frame_bgr.height()) {
                continue;
            }
            const std::uint8_t* p0 = frame_bgr.ptr(c.x - probe_dx, c.y);
            if (!(p0[0] > 195 && p0[1] > 215 && p0[2] > 220)) continue;

            int rim_ok = 0;
            double rim_mean[3] = {0.0, 0.0, 0.0};
            for (const auto& [ox, oy] : rim_offs) {
                const std::uint8_t* p = frame_bgr.ptr(c.x + ox, c.y + oy);
                if (p[0] > 200 && p[1] > 220 && p[2] > 225) ++rim_ok;
                rim_mean[0] += p[0];
                rim_mean[1] += p[1];
                rim_mean[2] += p[2];
            }
            const double rim_ratio = static_cast<double>(rim_ok) / static_cast<double>(rim_offs.size());
            if (rim_ratio < kRimMinRatio) continue;

            double bg_mean[3] = {0.0, 0.0, 0.0};
            for (const auto& [ox, oy] : bg_offs) {
                const std::uint8_t* p = frame_bgr.ptr(c.x + ox, c.y + oy);
                bg_mean[0] += p[0];
                bg_mean[1] += p[1];
                bg_mean[2] += p[2];
            }
            const double inv_rim = 1.0 / static_cast<double>(rim_offs.size());
            const double inv_bg = 1.0 / static_cast<double>(bg_offs.size());
            const double d0 = rim_mean[0] * inv_rim - bg_mean[0] * inv_bg;
            const double d1 = rim_mean[1] * inv_rim - bg_mean[1] * inv_bg;
            const double d2 = rim_mean[2] * inv_rim - bg_mean[2] * inv_bg;
            if (std::sqrt(d0 * d0 + d1 * d1 + d2 * d2) < kRimMinContrast) continue;

            if (rim_ratio > best_sc) {
                best_sc = rim_ratio;
                best_cx = c.x;
                best_cy = c.y;
            }
        }
        if (best_sc >= kRimMinRatio) {
            cands.push_back({best_sc, best_cx, best_cy});
        }
    }

    std::sort(cands.begin(), cands.end(), [](const SlotCand& a, const SlotCand& b) {
        return a.score > b.score;
    });
    std::vector<SlotCand> picked;
    for (const auto& c : cands) {
        bool clash = false;
        for (const auto& p : picked) {
            if (std::abs(c.cy - p.cy) < nms_dy) {
                clash = true;
                break;
            }
        }
        if (!clash) picked.push_back(c);
    }
    std::sort(picked.begin(), picked.end(), [](const SlotCand& a, const SlotCand& b) {
        return a.cy < b.cy;
    });

    std::vector<std::array<double, 3>> bg_px;
    bg_px.reserve(bg_offs.size());
    for (const auto& c : picked) {
        bg_px.clear();
        for (const auto& [ox, oy] : bg_offs) {
            const std::uint8_t* p = frame_bgr.ptr(c.cx + ox, c.cy + oy);
            bg_px.push_back({static_cast<double>(p[0]), static_cast<double>(p[1]), static_cast<double>(p[2])});
        }
        MobileIngredientSlot ins = classify_slot_bg_pixels(bg_px);
        ins.center = {c.cx, c.cy};
        ins.rim_score = c.score;
        rep.slots.push_back(ins);
    }

    if (rep.slots.empty()) {
        rep.blocked_reason = "no_slots";
        return rep;
    }
    for (const auto& sl : rep.slots) {
        if (sl.rarity == MobileCookSlotRarity::Radiant) {
            rep.blocked_reason = "radiant_slot";
            return rep;
        }
    }
    if (!is_slot_rarity_allowed(MobileCookSlotRarity::Gold, max_quality)) {
        for (const auto& sl : rep.slots) {
            if (sl.rarity == MobileCookSlotRarity::Gold || sl.gold_ratio >= CookingDetector::kSlotRareBlockRatio) {
                rep.blocked_reason = "gold_slot";
                return rep;
            }
        }
    }
    if (!is_slot_rarity_allowed(MobileCookSlotRarity::Purple, max_quality)) {
        for (const auto& sl : rep.slots) {
            if (sl.rarity == MobileCookSlotRarity::Purple || sl.purple_ratio >= CookingDetector::kSlotRareBlockRatio) {
                rep.blocked_reason = "purple_slot";
                return rep;
            }
        }
    }
    if (!is_slot_rarity_allowed(MobileCookSlotRarity::Blue, max_quality)) {
        for (const auto& sl : rep.slots) {
            if (sl.rarity == MobileCookSlotRarity::Blue || sl.blue_ratio >= CookingDetector::kSlotRareBlockRatio) {
                rep.blocked_reason = "blue_slot";
                return rep;
            }
        }
    }
    for (const auto& sl : rep.slots) {
        if (!is_slot_rarity_allowed(sl.rarity, max_quality)) {
            rep.blocked_reason = "unknown_slot";
            return rep;
        }
    }
    rep.allowed = true;
    return rep;
}

bool MobileCookingVision::match_hq_modal_structure(const ImageView& frame_bgr, const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;

    static constexpr std::array<double, 3> kHdrRef{61.0, 65.0, 67.0};
    static constexpr std::array<double, 3> kCreamRef{212.0, 234.0, 236.0};
    static constexpr std::array<double, 3> kBtnRef{42.0, 46.0, 53.0};

    // 按移动端实机标定弹窗几何采样：深棕顶栏 y=75..135、米白主体 y=450..560、底部双深色胶囊 y=600..644（窄屏按 vs 纵向收窄）。
    const double vs = mapper.vertical_scale();
    const Rect hdr_l = mapper.map_roi({Anchor::TopCenter, -440.0, 75.0 * vs, 160.0, 60.0 * vs});
    const Rect hdr_r = mapper.map_roi({Anchor::TopCenter, 280.0, 75.0 * vs, 160.0, 60.0 * vs});
    if (region_color_match_ratio(frame_bgr, hdr_l, kHdrRef, 28.0) < 0.70 ||
        region_color_match_ratio(frame_bgr, hdr_r, kHdrRef, 28.0) < 0.70) {
        return false;
    }

    const Rect body = mapper.map_roi({Anchor::TopCenter, -380.0, 450.0 * vs, 760.0, 110.0 * vs});
    if (region_color_match_ratio(frame_bgr, body, kCreamRef, 28.0) < 0.70) {
        return false;
    }

    const Rect left_btn = mapper.map_roi({Anchor::BottomCenter, -230.0, -120.0 * vs, 200.0, 44.0 * vs});
    const Rect right_btn = mapper.map_roi({Anchor::BottomCenter, 25.0, -120.0 * vs, 200.0, 44.0 * vs});
    return region_color_match_ratio(frame_bgr, left_btn, kBtnRef, 30.0) >= 0.55 &&
           region_color_match_ratio(frame_bgr, right_btn, kBtnRef, 30.0) >= 0.55;
}

std::optional<HighQualityWarningHit> MobileCookingVision::detect_high_quality_warning(
    const ImageView& frame,
    const CoordMapper& mapper,
    bool allow_structural_fallback) const {
    if (frame.empty() || frame.channels() < 3) return std::nullopt;
    const double s = std::max(0.25, mapper.scale());
    const double vs = mapper.vertical_scale();

    double title_cc = 0.0;
    if (!hq_title_variants_.empty()) {
        const Rect roi = map_cook_roi(mapper, kHqTitleRoi720);
        const Image cg = to_gray8(frame.subview(roi));
        for (const auto& v : hq_title_variants_) {
            const double eff_s = s * v.scale;
            const Image tpl = scale_tpl_xy(v.gray, eff_s, eff_s * vs,
                                           eff_s < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
            if (tpl.width() <= cg.width() && tpl.height() <= cg.height()) {
                const MatchResult mr = match_template_best(cg.view(), tpl.view(), MatchMethod::CCoeffNormed);
                if (mr.valid && mr.score > title_cc) title_cc = mr.score;
            }
        }
    }

    double cancel_cc = 0.0;
    Point cancel_pt = mapper.map_point(kHqCancelFallback720);
    bool cancel_located = false;
    if (!hq_cancel_variants_.empty()) {
        const Rect roi = map_cook_roi(mapper, kHqCancelRoi720);
        const Image cg = to_gray8(frame.subview(roi));
        for (const auto& v : hq_cancel_variants_) {
            const double eff_s = s * v.scale;
            const Image tpl = scale_tpl_xy(v.gray, eff_s, eff_s * vs,
                                           eff_s < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
            if (tpl.width() <= cg.width() && tpl.height() <= cg.height()) {
                const MatchResult mr = match_template_best(cg.view(), tpl.view(), MatchMethod::CCoeffNormed);
                if (mr.valid && mr.score > cancel_cc) {
                    cancel_cc = mr.score;
                    if (cancel_cc >= kHqStructuralCancelCc) {
                        cancel_pt = {roi.x + mr.location.x + tpl.width() / 2,
                                     roi.y + mr.location.y + tpl.height() / 2};
                        cancel_located = true;
                    }
                }
            }
        }
    }

    double confirm_cc = 0.0;
    Point confirm_pt = mapper.map_point(kHqConfirmFallback720);
    bool confirm_located = false;
    if (!hq_confirm_gray_.empty()) {
        const Rect roi = map_cook_roi(mapper, kHqConfirmRoi720);
        const Image cg = to_gray8(frame.subview(roi));
        const double eff_s = s * hq_confirm_scale_;
        const Image tpl = scale_tpl_xy(hq_confirm_gray_, eff_s, eff_s * vs,
                                       eff_s < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
        if (tpl.width() <= cg.width() && tpl.height() <= cg.height()) {
            const MatchResult mr = match_template_best(cg.view(), tpl.view(), MatchMethod::CCoeffNormed);
            if (mr.valid) {
                confirm_cc = mr.score;
                if (confirm_cc >= kHqStructuralCancelCc) {
                    confirm_pt = {roi.x + mr.location.x + tpl.width() / 2,
                                  roi.y + mr.location.y + tpl.height() / 2};
                    confirm_located = true;
                }
            }
        }
    }
    if (!confirm_located && cancel_located) {
        const int dx = static_cast<int>(std::lround(kHqConfirmDx720 * s));
        const Point min_pt = mapper.map_point({Anchor::BottomCenter, 25.0, -98.0});
        const Point max_pt = mapper.map_point({Anchor::BottomCenter, 230.0, -98.0});
        confirm_pt = {std::clamp(cancel_pt.x + dx, min_pt.x, max_pt.x), cancel_pt.y};
    }

    const bool structural = match_hq_modal_structure(frame, mapper);
    const bool matched =
        (title_cc >= kHqTitleCcThreshold &&
         (cancel_cc >= kHqCancelCcThreshold || confirm_cc >= kHqConfirmCcThreshold)) ||
        (structural &&
         (title_cc >= kHqStructuralTitleCc || cancel_cc >= kHqStructuralCancelCc ||
          confirm_cc >= kHqStructuralCancelCc)) ||
        (allow_structural_fallback && structural);
    if (!matched) {
        return std::nullopt;
    }

    return HighQualityWarningHit{cancel_pt, confirm_pt, title_cc, cancel_cc, confirm_cc, structural};
}

std::optional<CookHit> MobileCookingVision::detect_skip(const ImageView& frame,
                                                        const CoordMapper& mapper) const {
    return stage_detector_.detect_skip(frame, mapper);
}

std::optional<double> MobileCookingVision::detect_reward_title(const ImageView& frame,
                                                               const CoordMapper& mapper) const {
    if (reward_title_variants_.empty() || frame.empty() || frame.channels() < 3) return std::nullopt;
    // #759：加宽至 240px 以容纳英文「Items Obtained」结算标题。
    const Rect roi = mapper.map_roi({Anchor::TopCenter, -120.0, 130.0, 240.0, 85.0});
    if (roi.empty()) return std::nullopt;

    const Image crop_bgr = to_bgr24(frame.subview(roi));
    const Image crop_gray = to_gray8(crop_bgr.view());
    const double s = std::max(0.25, mapper.scale());
    std::optional<double> best_score;

    for (const auto& v : reward_title_variants_) {
        const double eff_s = s * v.scale;
        const Image tpl = scale_tpl(v.gray, eff_s, eff_s < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
        if (tpl.width() > crop_gray.width() || tpl.height() > crop_gray.height()) continue;

        const MatchResult full = match_template_best(crop_gray.view(), tpl.view(), MatchMethod::CCoeffNormed);
        if (full.valid && full.score >= CookingDetector::kRewardTitleCcThreshold) {
            const Rect local_box{full.location.x, full.location.y, tpl.width(), tpl.height()};
            if (has_gold_reward_title_ink(crop_bgr.subview(local_box))) {
                if (!best_score.has_value() || full.score > *best_score) {
                    best_score = full.score;
                }
                continue;
            }
        }

        // 闪光遮挡单字回退：三等分切片中任意 2 片命中 >= 0.80 且对齐误差 <= 3px*s 仍判定命中。
        if (tpl.width() >= 18) {
            const int cw = tpl.width() / 3;
            struct SliceHit { int idx; Point expected_origin; double sc; };
            std::vector<SliceHit> good;
            for (int i = 0; i < 3; ++i) {
                const ImageView sub = tpl.subview({i * cw, 0, cw, tpl.height()});
                const MatchResult sm = match_template_best(crop_gray.view(), sub, MatchMethod::CCoeffNormed);
                if (sm.valid && sm.score >= CookingDetector::kRewardTitleCharCcThreshold) {
                    good.push_back({i, {sm.location.x - i * cw, sm.location.y}, sm.score});
                }
            }
            const int tol = std::max(3, static_cast<int>(std::lround(3.0 * s)));
            for (std::size_t i = 0; i < good.size(); ++i) {
                for (std::size_t j = i + 1; j < good.size(); ++j) {
                    if (std::abs(good[i].expected_origin.x - good[j].expected_origin.x) <= tol &&
                        std::abs(good[i].expected_origin.y - good[j].expected_origin.y) <= tol) {
                        const int ox = std::clamp(good[i].expected_origin.x, 0, std::max(0, crop_bgr.width() - tpl.width()));
                        const int oy = std::clamp(good[i].expected_origin.y, 0, std::max(0, crop_bgr.height() - tpl.height()));
                        const Rect local_box{ox, oy, tpl.width(), tpl.height()};
                        if (has_gold_reward_title_ink(crop_bgr.subview(local_box))) {
                            const double sc = std::min(good[i].sc, good[j].sc);
                            if (!best_score.has_value() || sc > *best_score) {
                                best_score = sc;
                            }
                        }
                    }
                }
            }
        }
    }
    return best_score;
}

std::optional<CookHit> MobileCookingVision::detect_reward(const ImageView& frame,
                                                          const CoordMapper& mapper) const {
    if (reward_cont_variants_.empty() || reward_title_variants_.empty() ||
        frame.empty() || frame.channels() < 3) {
        return std::nullopt;
    }
    const Rect cont_roi = mapper.map_roi({Anchor::BottomCenter, -110.0, -100.0, 220.0, 80.0});
    if (cont_roi.empty()) return std::nullopt;

    const Image cont_gray = to_gray8(frame.subview(cont_roi));
    const double s = std::max(0.25, mapper.scale());
    double best_cont_sc = -1.0;
    Rect best_abs_box{};
    for (const auto& v : reward_cont_variants_) {
        const double eff_s = s * v.scale;
        const Image tpl = scale_tpl(v.gray, eff_s, eff_s < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
        if (tpl.width() > cont_gray.width() || tpl.height() > cont_gray.height()) continue;

        const MatchResult mr = match_template_best(cont_gray.view(), tpl.view(), MatchMethod::CCoeffNormed);
        if (mr.valid && mr.score >= CookingDetector::kRewardContinueCcThreshold && mr.score > best_cont_sc) {
            best_cont_sc = mr.score;
            best_abs_box = {cont_roi.x + mr.location.x, cont_roi.y + mr.location.y, tpl.width(), tpl.height()};
        }
    }
    if (best_cont_sc < 0.0) return std::nullopt;

    const auto title_sc = detect_reward_title(frame, mapper);
    if (!title_sc.has_value()) return std::nullopt;

    return CookHit{CookStage::RewardContinue, CookingDetector::safe_continue_point(mapper), best_abs_box, *title_sc, best_cont_sc};
}

std::optional<CookHit> MobileCookingVision::detect_showcase(const ImageView& frame,
                                                            const CoordMapper& mapper) const {
    return stage_detector_.detect_showcase(frame, mapper);
}

// ---- 奇迹盛宴 OCR 识别 ----

bool is_miracle_feast_text(std::string_view text) {
    if (text.empty()) return false;
    std::string compact;
    compact.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        // 去除全角空格 U+3000 (E3 80 80)。
        if (i + 2 < text.size() && c == 0xE3 &&
            static_cast<unsigned char>(text[i + 1]) == 0x80 &&
            static_cast<unsigned char>(text[i + 2]) == 0x80) {
            i += 2;
            continue;
        }
        compact.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c));
    }
    return compact.find("奇迹的盛宴") != std::string::npos ||
           compact.find("奇跡的盛宴") != std::string::npos ||
           compact.find("奇蹟的盛宴") != std::string::npos ||
           compact.find("miraclefeast") != std::string::npos;
}

bool is_cook_backpack_full_text(std::string_view text) {
    if (text.empty()) return false;
    std::string compact;
    compact.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        if (i + 2 < text.size() && c == 0xE3 &&
            static_cast<unsigned char>(text[i + 1]) == 0x80 &&
            static_cast<unsigned char>(text[i + 2]) == 0x80) {
            i += 2;
            continue;
        }
        compact.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c));
    }
    static constexpr std::array<std::string_view, 8> kPhrases = {
        "背包已满", "背包已滿", "请先清理背包", "請先清理背包",
        "inventoryisfull", "backpackisfull", "inventoryfull", "backpackfull",
    };
    for (std::string_view phrase : kPhrases) {
        if (compact.find(phrase) != std::string::npos) {
            return true;
        }
    }
    return false;
}

std::string resolve_cooking_recipe_name(std::string_view raw) {
    const std::string t = trim_ascii(raw);
    if (t.empty()) return {};
    const std::string low = trim_lower_ascii(t);
    if (t == "鱼汤" || t == "魚湯" || low == "fish soup" || low == "fish_soup" || low == "fishsoup") {
        return "时鱼汤";
    }
    return t;
}

std::string format_recipe_quality_skip_reason(MobileCookSlotRarity detected,
                                              CookMaxQuality max_quality,
                                              bool hq_toggle_enabled) {
    if (detected == MobileCookSlotRarity::Radiant) {
        return "跳过菜谱：检测到炫彩/焕彩食材（严禁自动消耗）";
    }
    if (detected == MobileCookSlotRarity::Unknown) {
        return "跳过菜谱：右侧食材品质未能确认为安全范围";
    }
    const std::string det_s = mobile_cook_slot_rarity_to_string(detected);
    const std::string cap_s = quality_short_label_cn(max_quality);
    if (!hq_toggle_enabled &&
        (detected == MobileCookSlotRarity::Purple || detected == MobileCookSlotRarity::Gold)) {
        return "跳过菜谱：需要高品质（" + det_s + "）食材，当前未开启高品质开关（上限：" + cap_s + "）";
    }
    return "跳过菜谱：食材品质（" + det_s + "）超出设定上限（" + cap_s + "）";
}

// #812/#822 菜谱目录三列等级锁中心与亮卡/灰暗已掌握卡检测
std::vector<Point> MobileCookingVision::detect_locked_padlocks(const ImageView& frame_bgr,
                                                               const CoordMapper& mapper) {
    std::vector<Point> padlocks;
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return padlocks;
    const Rect area = mapper.map_roi({Anchor::TopLeft, 0.0, 85.0, 430.0, 573.0})
                          .clamped(frame_bgr.width(), frame_bgr.height());
    if (area.empty()) return padlocks;
    const double s = std::max(0.25, mapper.scale());
    const int min_w = std::max(6, static_cast<int>(std::lround(14.0 * s)));
    const int max_w = std::max(min_w + 4, static_cast<int>(std::lround(23.0 * s)));
    const int min_h = std::max(8, static_cast<int>(std::lround(17.0 * s)));
    const int max_h = std::max(min_h + 4, static_cast<int>(std::lround(26.0 * s)));
    const int col_tol = std::max(3, static_cast<int>(std::lround(4.0 * s)));
    const std::array<int, 3> cols = {
        mapper.map_point({Anchor::TopLeft, 99.0, 85.0}).x,
        mapper.map_point({Anchor::TopLeft, 231.0, 85.0}).x,
        mapper.map_point({Anchor::TopLeft, 362.0, 85.0}).x,
    };

    Image mask(area.w, area.h, 1, 0);
    for (int y = 0; y < area.h; ++y) {
        std::uint8_t* mr = mask.row(y);
        for (int x = 0; x < area.w; ++x) {
            const std::uint8_t* p = frame_bgr.ptr(area.x + x, area.y + y);
            if (p[0] >= 58 && p[0] <= 76 && p[1] >= 98 && p[1] <= 112 && p[2] >= 128 && p[2] <= 146) {
                mr[x] = 255;
            }
        }
    }
    for (const auto& c : connected_components(mask.view())) {
        if (c.w < min_w || c.w > max_w || c.h < min_h || c.h > max_h) continue;
        const int cx = area.x + c.x + c.w / 2;
        const int cy = area.y + c.y + c.h / 2;
        const int min_dx = std::min({std::abs(cx - cols[0]), std::abs(cx - cols[1]), std::abs(cx - cols[2])});
        if (min_dx <= col_tol) {
            padlocks.push_back(Point{cx, cy});
        }
    }
    std::sort(padlocks.begin(), padlocks.end(), [](const Point& a, const Point& b) {
        return a.y != b.y ? a.y < b.y : a.x < b.x;
    });
    return padlocks;
}

std::vector<RecipeCatalogCard> MobileCookingVision::detect_catalog_cards(const ImageView& frame_bgr,
                                                                         const CoordMapper& mapper,
                                                                         bool include_dimmed) {
    std::vector<RecipeCatalogCard> cards;
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return cards;
    const Rect area = mapper.map_roi({Anchor::TopLeft, 0.0, 85.0, 430.0, 573.0})
                          .clamped(frame_bgr.width(), frame_bgr.height());
    if (area.empty()) return cards;

    const double s = std::max(0.25, mapper.scale());
    const int min_w = std::max(40, static_cast<int>(std::lround(114.0 * s)));
    const int max_w = std::max(min_w + 8, static_cast<int>(std::lround(127.0 * s)));
    const int min_h = std::max(50, static_cast<int>(std::lround(136.0 * s)));
    const int max_h = std::max(min_h + 8, static_cast<int>(std::lround(148.0 * s)));
    const int col_tol = std::max(5, static_cast<int>(std::lround(8.0 * s)));
    const int cy_off = static_cast<int>(std::lround(64.0 * s));
    const std::array<int, 3> cols = {
        mapper.map_point({Anchor::TopLeft, 97.0, 85.0}).x,
        mapper.map_point({Anchor::TopLeft, 229.0, 85.0}).x,
        mapper.map_point({Anchor::TopLeft, 360.0, 85.0}).x,
    };

    auto make_mask = [&](std::array<int, 3> lo, std::array<int, 3> hi) -> Image {
        Image m(area.w, area.h, 1, 0);
        for (int y = 0; y < area.h; ++y) {
            std::uint8_t* mr = m.row(y);
            for (int x = 0; x < area.w; ++x) {
                const std::uint8_t* p = frame_bgr.ptr(area.x + x, area.y + y);
                if (p[0] >= lo[0] && p[0] <= hi[0] &&
                    p[1] >= lo[1] && p[1] <= hi[1] &&
                    p[2] >= lo[2] && p[2] <= hi[2]) {
                    mr[x] = 255;
                }
            }
        }
        return m;
    };

    // 1. 亮色卡片（BGR [201,232,233]..[245,255,255]）
    const Image bright_mask = make_mask({201, 232, 233}, {245, 255, 255});
    const int rib_min_px = std::max(100, static_cast<int>(std::lround(750.0 * s * s)));
    for (const auto& c : connected_components(bright_mask.view())) {
        if (c.w < min_w || c.w > max_w || c.h < min_h || c.h > max_h) continue;
        const int cx = area.x + c.x + c.w / 2;
        const int cy = area.y + c.y + cy_off;
        const int min_dx = std::min({std::abs(cx - cols[0]), std::abs(cx - cols[1]), std::abs(cx - cols[2])});
        if (min_dx > col_tol) continue;

        const Rect rib = Rect{
            cx - static_cast<int>(std::lround(52.0 * s)),
            cy + static_cast<int>(std::lround(45.0 * s)),
            static_cast<int>(std::lround(94.0 * s)),
            static_cast<int>(std::lround(24.0 * s)),
        }.clamped(frame_bgr.width(), frame_bgr.height());
        int rib_px = 0;
        for (int y = rib.y; y < rib.y + rib.h; ++y) {
            for (int x = rib.x; x < rib.x + rib.w; ++x) {
                const std::uint8_t* p = frame_bgr.ptr(x, y);
                if (p[0] >= 125 && p[0] <= 204 && p[1] >= 130 && p[1] <= 194 && p[2] >= 45 && p[2] <= 109) {
                    ++rib_px;
                }
            }
        }
        cards.push_back(RecipeCatalogCard{
            Point{cx, cy},
            Rect{area.x + c.x, area.y + c.y, c.w, c.h},
            rib_px > rib_min_px,
            false,
        });
    }

    // 2. 可选灰暗已掌握缺料卡片（BGR [124,134,137]..[170,180,183]，四边矩形边框 >=70%，排除亮卡与等级锁）
    if (include_dimmed) {
        const Image dimmed_mask = make_mask({124, 134, 137}, {170, 180, 183});
        std::optional<std::vector<Point>> padlocks;
        const int bright_dedup = std::max(8, static_cast<int>(std::lround(12.0 * s)));

        auto edge_ratio = [&](int rx, int ry, int rw, int rh) -> double {
            const Rect r = Rect{rx, ry, rw, rh}.clamped(dimmed_mask.width(), dimmed_mask.height());
            if (r.empty()) return 0.0;
            int nz = 0;
            for (int y = r.y; y < r.y + r.h; ++y) {
                const std::uint8_t* mr = dimmed_mask.row(y);
                for (int x = r.x; x < r.x + r.w; ++x) {
                    if (mr[x] != 0) ++nz;
                }
            }
            return static_cast<double>(nz) / static_cast<double>(r.w * r.h);
        };

        for (const auto& c : connected_components(dimmed_mask.view())) {
            if (c.w < min_w || c.w > max_w || c.h < min_h || c.h > max_h) continue;
            const int cx = area.x + c.x + c.w / 2;
            const int cy = area.y + c.y + cy_off;
            const int min_dx = std::min({std::abs(cx - cols[0]), std::abs(cx - cols[1]), std::abs(cx - cols[2])});
            if (min_dx > col_tol) continue;

            bool overlaps_bright = false;
            for (const auto& b : cards) {
                if (!b.dimmed && std::abs(cx - b.center.x) <= bright_dedup && std::abs(cy - b.center.y) <= bright_dedup) {
                    overlaps_bright = true;
                    break;
                }
            }
            if (overlaps_bright) continue;

            const int pad_t = std::max(3, static_cast<int>(std::lround(6.0 * s)));
            const int m20 = std::max(4, static_cast<int>(std::lround(20.0 * s)));
            const int m25 = std::max(5, static_cast<int>(std::lround(25.0 * s)));
            const int m15 = std::max(3, static_cast<int>(std::lround(15.0 * s)));
            const int m35 = std::max(6, static_cast<int>(std::lround(35.0 * s)));
            if (c.h <= 2 * m20 + 2 || c.w <= m15 + m35 + 2) continue;
            const bool edges_ok =
                edge_ratio(c.x, c.y + m20, pad_t, c.h - 2 * m20) >= 0.70 &&
                edge_ratio(c.x + c.w - pad_t, c.y + m25, pad_t, c.h - m25 - m20) >= 0.70 &&
                edge_ratio(c.x + m15, c.y + c.h - pad_t, c.w - 2 * m15, pad_t) >= 0.70 &&
                edge_ratio(c.x + m15, c.y, c.w - m15 - m35, pad_t) >= 0.70;
            if (!edges_ok) continue;

            if (!padlocks.has_value()) {
                padlocks = detect_locked_padlocks(frame_bgr, mapper);
            }
            const Rect abs_box{area.x + c.x, area.y + c.y, c.w, c.h};
            bool has_padlock = false;
            for (const auto& pl : *padlocks) {
                if (pl.x >= abs_box.x && pl.x <= abs_box.x + abs_box.w &&
                    pl.y >= abs_box.y && pl.y <= abs_box.y + abs_box.h) {
                    has_padlock = true;
                    break;
                }
            }
            if (has_padlock) continue;

            cards.push_back(RecipeCatalogCard{Point{cx, cy}, abs_box, false, true});
        }
    }

    const int row_bin = std::max(8, static_cast<int>(std::lround(15.0 * s)));
    std::sort(cards.begin(), cards.end(), [row_bin](const RecipeCatalogCard& a, const RecipeCatalogCard& b) {
        const int ra = a.center.y / row_bin;
        const int rb = b.center.y / row_bin;
        return ra != rb ? ra < rb : a.center.x < b.center.x;
    });
    return cards;
}

RecipeSelectionResult select_cooking_recipe(TaskContext& ctx,
                                            std::string_view recipe_name,
                                            int max_scroll_pages) {
    RecipeSelectionResult out{};
    out.resolved_name = resolve_cooking_recipe_name(recipe_name);
    if (out.resolved_name.empty()) {
        out.ok = true;
        return out;
    }
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || !ctx.ocr) {
        out.ok = false;
        out.stop_reason = "missing_context";
        return out;
    }

    auto has_unmastered = [&](const ImageView& frame, const Rect& roi) -> bool {
        const Rect r = roi.clamped(frame.width(), frame.height());
        if (r.empty()) return false;
        const auto hits = ctx.ocr->recognize(frame, r);
        for (const auto& h : hits) {
            if (h.text.find("待掌握") != std::string::npos ||
                h.text.find("未掌握") != std::string::npos ||
                h.text.find("未解锁") != std::string::npos) {
                return true;
            }
        }
        return false;
    };

    const Rect detail_title_roi = ctx.mapper->map_roi({Anchor::TopLeft, 455.0, 175.0, 225.0, 68.0});
    const Rect detail_badge_roi = ctx.mapper->map_roi({Anchor::TopLeft, 450.0, 225.0, 235.0, 95.0});

    auto matches_detail = [&](const ImageView& frame) -> bool {
        const Rect r = detail_title_roi.clamped(frame.width(), frame.height());
        if (r.empty()) return false;
        const auto hits = ctx.ocr->recognize(frame, r);
        std::string merged;
        for (const auto& h : hits) merged += h.text;
        return merged.find(out.resolved_name) != std::string::npos;
    };

    // 1. 检查右侧详情面板是否已选中目标菜谱
    auto cap0 = ctx.frames->capture();
    if (!cap0.ok()) {
        out.ok = false;
        out.stop_reason = "capture_failed";
        return out;
    }
    if (matches_detail(cap0.value.view())) {
        if (has_unmastered(cap0.value.view(), detail_badge_roi)) {
            detail::emit_warn(ctx, "菜谱「" + out.resolved_name + "」尚未掌握（待掌握），不支持自动制作，已停止。");
            out.ok = false;
            out.stop_reason = "recipe_unmastered";
            return out;
        }
        out.ok = true;
        out.stop_reason = "already_selected";
        return out;
    }

    // 2. 扫描左侧 3x4 菜谱网格（支持翻页，自动跳过灰暗缺料卡）
    static constexpr std::array<double, 3> kGridXs720 = {97.0, 229.0, 360.0};
    static constexpr std::array<double, 4> kGridYs720 = {163.0, 316.0, 470.0, 606.0};
    const int pages = std::max(0, max_scroll_pages);
    const double s = std::max(0.25, ctx.mapper->scale());
    Image cur_frame = std::move(cap0.value);

    for (int page = 0; page <= pages && !ctx.should_stop(); ++page) {
        const auto dimmed_cards = MobileCookingVision::detect_catalog_cards(cur_frame.view(), *ctx.mapper, true);
        for (double ry720 : kGridYs720) {
            for (double rx720 : kGridXs720) {
                if (ctx.should_stop()) {
                    out.ok = false;
                    out.stop_reason = "stopped";
                    return out;
                }
                const Point pt = ctx.mapper->map_point({Anchor::TopLeft, rx720, ry720});
                // 若当前位置已被识别为灰暗已掌握缺料卡，跳过点击以提速并避免误触。
                const bool is_dimmed_here = std::any_of(dimmed_cards.begin(), dimmed_cards.end(), [&](const RecipeCatalogCard& c) {
                    return c.dimmed && std::abs(c.center.x - pt.x) <= static_cast<int>(std::lround(28.0 * s)) &&
                           std::abs(c.center.y - pt.y) <= static_cast<int>(std::lround(28.0 * s));
                });
                if (is_dimmed_here) continue;

                (void)ctx.touch->click(pt.x, pt.y);
                ctx.clock->sleep_s(0.32);
                auto cap_c = ctx.frames->capture();
                if (!cap_c.ok()) {
                    out.ok = false;
                    out.stop_reason = "capture_failed";
                    return out;
                }
                cur_frame = std::move(cap_c.value);
                if (matches_detail(cur_frame.view())) {
                    const Rect card_badge = Rect{
                        pt.x - static_cast<int>(std::lround(64.0 * s)),
                        pt.y + static_cast<int>(std::lround(20.0 * s)),
                        static_cast<int>(std::lround(128.0 * s)),
                        static_cast<int>(std::lround(56.0 * s)),
                    };
                    if (has_unmastered(cur_frame.view(), card_badge) ||
                        has_unmastered(cur_frame.view(), detail_badge_roi)) {
                        detail::emit_warn(ctx, "菜谱「" + out.resolved_name + "」尚未掌握（待掌握），不支持自动制作，已停止。");
                        out.ok = false;
                        out.stop_reason = "recipe_unmastered";
                        return out;
                    }
                    detail::emit_info(ctx, "已自动选中菜谱「" + out.resolved_name + "」。");
                    out.ok = true;
                    out.stop_reason = "selected";
                    return out;
                }
            }
        }
        if (page < pages) {
            const Point p1 = ctx.mapper->map_point({Anchor::TopLeft, 229.0, 560.0});
            const Point p2 = ctx.mapper->map_point({Anchor::TopLeft, 229.0, 170.0});
            (void)ctx.touch->swipe(p1.x, p1.y, p2.x, p2.y, 350);
            ctx.clock->sleep_s(0.45);
            if (auto cap_n = ctx.frames->capture(); cap_n.ok()) {
                cur_frame = std::move(cap_n.value);
            } else {
                break;
            }
        }
    }

    detail::emit_warn(ctx, "未在菜谱列表中找到「" + out.resolved_name + "」（可能未解锁或不在当前页签），自动做菜已停止。");
    out.ok = false;
    out.stop_reason = "recipe_not_found";
    return out;
}

namespace {

constexpr double kBackpackPollS = 0.25;
constexpr double kBackpackWatchS = 2.0;

bool detect_cook_backpack_full(TaskContext& ctx, const ImageView& frame) {
    if (ctx.ocr == nullptr || ctx.mapper == nullptr || frame.empty()) return false;
    const Rect roi = ctx.mapper->map_roi(MobileCookingVision::kBackpackToastRoi720);
    if (roi.empty()) return false;
    const auto hits = ctx.ocr->recognize(frame, roi);
    std::string merged;
    for (const auto& h : hits) {
        merged += h.text;
    }
    return is_cook_backpack_full_text(merged);
}
} // namespace

// ---- 主动连续做菜状态机入口 ----

AutoCookTaskResult run_auto_cook_task(TaskContext& ctx,
                                      const AutoCookTaskConfig& cfg,
                                      const MobileCookingVision* vision_override) {
    AutoCookTaskResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.stop_reason = "missing_context";
        res.message = "自动烹饪启动失败：缺少运行上下文。";
        return res;
    }

    MobileCookingVision owned_vision;
    const MobileCookingVision* vision_ptr = vision_override;
    if (vision_ptr == nullptr) {
        if (ctx.resolver != nullptr) {
            (void)owned_vision.load_from_resolver(*ctx.resolver);
        }
        vision_ptr = &owned_vision;
    }
    const MobileCookingVision& vision = *vision_ptr;

    if (cfg.mode == CookMode::AssistOnly) {
        return run_assist_only_loop(ctx, cfg, vision);
    }

    if (!vision.auto_cook_ready()) {
        res.ok = false;
        res.stop_reason = "missing_templates";
        res.message = "缺少自动做菜识别模板（exploration/cook_*.png），任务无法启动。";
        detail::emit_err(ctx, res.message);
        return res;
    }

    const int max_rounds = cfg.effective_max_rounds();
    const bool allow_hq_modal =
        (cfg.max_quality == CookMaxQuality::Purple || cfg.max_quality == CookMaxQuality::Gold);
    const std::string resolved_recipe = resolve_cooking_recipe_name(cfg.recipe);
    const std::string recipe_desc = resolved_recipe.empty() ? std::string() : ("菜谱：" + resolved_recipe + "；");
    const std::string limit_desc =
        (max_rounds > 0) ? ("上限 " + std::to_string(max_rounds) + " 轮") : std::string("不限轮数");
    const std::string batch_desc = cfg.auto_max_batch ? "每轮自动拉满 5 份" : "保持当前份数";
    detail::emit_info(ctx, "自动烹饪已启动（" + recipe_desc + limit_desc + "；" + batch_desc + "；品质上限：" +
                               quality_short_label_cn(cfg.max_quality) + "，严禁消耗炫彩/焕彩食材）。");

    if (!resolved_recipe.empty()) {
        const auto sel = select_cooking_recipe(ctx, resolved_recipe);
        if (!sel.ok) {
            res.ok = false;
            res.stop_reason = sel.stop_reason;
            res.message = "自动选中菜谱「" + resolved_recipe + "」失败：" + sel.stop_reason;
            return res;
        }
    }

    // ---- Preflight：等待进入烹饪主界面（若中途启动在过场/结算则先安全清理） ----
    NetworkReconnectGuard net_guard{};
    auto check_cook_net = [&](const ImageView& fv, bool require_visual_hint) -> int {
        const auto nr = require_visual_hint
                            ? net_guard.check_throttled(ctx, fv, nullptr, 2.0, true, 8.0)
                            : net_guard.check_and_recover(ctx, fv, nullptr, false);
        if (nr.outcome == NetworkRecoveryOutcome::Ok) return 0;
        if (nr.recovered()) return 1;
        res.ok = false;
        res.error_code = nr.error_code;
        if (nr.is_fatal()) {
            res.stop_reason = "network_fatal";
            res.interrupt_reason = "network_fatal";
        } else {
            res.stop_reason = "manual_stop";
        }
        res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
        return -1;
    };

    const auto has_reward_overlay = [&](const ImageView& frame) -> bool {
        return vision.detect_reward(frame, *ctx.mapper).has_value() ||
               vision.detect_reward_title(frame, *ctx.mapper).has_value();
    };

    double start_deadline = ctx.clock->now_s() + std::max(0.2, cfg.start_wait_s);
    double hard_start_deadline = start_deadline + 12.0;
    MobileCookingSkipController preflight_ctrl(
        vision, false, cfg.skip_animation, cfg.auto_confirm,
        /*require_full_reward=*/true, kPostSkipWindowS,
        cfg.skip_cooldown_s, cfg.stage2_cooldown_s, cfg.reward_cooldown_s, cfg.reward_fade_hold_s);
    double next_skip_at = 0.0;
    MiracleFeastRoundTracker preflight_miracle{
        cfg.auto_miracle_feast_screenshot,
        false,
        cfg.miracle_feast_screenshot_dir,
        cfg.miracle_feast_screenshot_mask_uid,
        cfg.miracle_feast_pause_s,
    };

    while (!ctx.should_stop()) {
        auto cap = ctx.frames->capture();
        if (!cap.ok()) {
            res.ok = false;
            res.stop_reason = "capture_failed";
            res.message = "截屏失败: " + cap.error;
            return res;
        }
        const ImageView fv = cap.value.view();
        if (const int net_rc = check_cook_net(fv, /*require_visual_hint=*/true); net_rc < 0) {
            return res;
        } else if (net_rc > 0) {
            start_deadline = std::max(start_deadline, ctx.clock->now_s() + std::max(0.2, cfg.start_wait_s));
            continue;
        }
        if (auto hq = vision.detect_high_quality_warning(fv, *ctx.mapper, false); hq.has_value()) {
            ++res.hq_cancels;
            detail::emit_warn(ctx, "当前已弹出高品质食材确认弹窗，正在点击「取消」并安全停机。");
            dismiss_hq_warning(ctx, vision, hq->cancel_pt);
            res.stop_reason = "hq_warning_modal";
            res.message = "检测到高品质食材确认弹窗，已点击「取消」并安全停机。";
            return res;
        }
        if (!has_reward_overlay(fv)) {
            if (const auto pre_btn = vision.detect_cook_button(fv, *ctx.mapper);
                pre_btn.has_value() && !pre_btn->dimmed()) {
                break;
            }
        }

        const double now = ctx.clock->now_s();
        const auto d = preflight_ctrl.step(fv, *ctx.mapper, now, true);
        double step_sleep = cfg.poll_s;
        double deadline_now = now;
        if (d.action != MobileCookingSkipController::Action::None) {
            if (now >= next_skip_at) {
                if ((d.kind == MobileCookingSkipController::Kind::Stage2 ||
                     d.kind == MobileCookingSkipController::Kind::Reward) &&
                    preflight_miracle.try_capture(ctx, fv, res, &vision)) {
                    start_deadline = std::max(start_deadline, ctx.clock->now_s() + 4.0);
                    hard_start_deadline = std::max(hard_start_deadline, start_deadline + 12.0);
                    continue;
                }
                (void)ctx.touch->click(d.click_pt.x, d.click_pt.y);
                ctx.clock->sleep_s(d.kind == MobileCookingSkipController::Kind::Stage2 ? 0.02 : 0.08);
                if (d.kind == MobileCookingSkipController::Kind::Skip) ++res.skips;
                else if (d.kind == MobileCookingSkipController::Kind::Reward) ++res.rewards;
                else ++res.stage2_clicks;
                const double now_done = ctx.clock->now_s();
                preflight_ctrl.on_acted(d, now_done);
                next_skip_at = now_done + d.cooldown_s;
                if (d.kind != MobileCookingSkipController::Kind::Stage2) {
                    start_deadline = std::min(hard_start_deadline, std::max(start_deadline, now_done + 4.0));
                }
                deadline_now = now_done;
            }
            step_sleep = preflight_ctrl.in_stage2() ? std::min(cfg.poll_s, cfg.stage2_poll_s) : cfg.poll_s;
        } else if (d.kind == MobileCookingSkipController::Kind::RewardFade ||
                   d.kind == MobileCookingSkipController::Kind::RewardClosing) {
            if (d.kind == MobileCookingSkipController::Kind::RewardFade) {
                start_deadline = std::min(hard_start_deadline, std::max(start_deadline, now + 4.0));
            }
            step_sleep = (d.kind == MobileCookingSkipController::Kind::RewardFade)
                             ? std::min(cfg.poll_s, cfg.stage2_poll_s)
                             : cfg.poll_s;
        }
        if (deadline_now >= start_deadline) {
            res.ok = false;
            res.stop_reason = "cooking_ui_not_found";
            res.message = "未检测到烹饪界面与「开始烹饪」按钮，请先在灶台选好菜谱后再启动。";
            detail::emit_warn(ctx, res.message);
            return res;
        }
        ctx.clock->sleep_s(step_sleep);
    }

    // ---- 主循环：逐轮 2 帧品质复核 -> 自动拉满 5 份 -> 再 2 帧复核 -> 开火 -> 弹窗/动画/结算 ----
    int residual_reward_dismisses = 0;
    while (!ctx.should_stop()) {
        if (max_rounds > 0 && res.rounds_completed >= max_rounds) {
            res.stop_reason = "max_rounds_reached";
            res.message = "已完成设定的 " + std::to_string(res.rounds_completed) + " 轮自动做菜，任务安全结束。";
            detail::emit_ok(ctx, res.message);
            break;
        }

        auto cap1 = ctx.frames->capture();
        if (!cap1.ok()) {
            res.ok = false;
            res.stop_reason = "capture_failed";
            res.message = "截屏失败: " + cap1.error;
            break;
        }
        Image frame1 = std::move(cap1.value);
        if (const int net_rc = check_cook_net(frame1.view(), /*require_visual_hint=*/true); net_rc < 0) {
            break;
        } else if (net_rc > 0) {
            continue;
        }

        // 若上一轮退出时「获得物品 / 点击屏幕继续」结算遮罩仍滞留（或刚淡入），先安全点掉再校验主界面，
        // 避免误判为 cooking_ui_closed（烹饪界面已关闭或离开）。
        if (cfg.auto_confirm && has_reward_overlay(frame1.view())) {
            if (residual_reward_dismisses < 6) {
                ++residual_reward_dismisses;
                const Point safe_pt = CookingDetector::safe_continue_point(*ctx.mapper);
                (void)ctx.touch->click(safe_pt.x, safe_pt.y);
                ++res.rewards;
                ctx.clock->sleep_s(std::max(cfg.poll_s, 0.12));
                continue;
            }
            res.stop_reason = "round_timeout";
            res.message = "关闭残留「获得物品」结算画面超时（已完成 " +
                          std::to_string(res.rounds_completed) + " 轮），安全停止。";
            detail::emit_warn(ctx, res.message);
            break;
        }
        residual_reward_dismisses = 0;

        if (auto hq1 = vision.detect_high_quality_warning(frame1.view(), *ctx.mapper, false); hq1.has_value()) {
            ++res.hq_cancels;
            dismiss_hq_warning(ctx, vision, hq1->cancel_pt);
            res.stop_reason = "hq_warning_modal";
            res.message = "检测到高品质食材确认弹窗，已点击「取消」并安全停机。";
            detail::emit_warn(ctx, res.message);
            break;
        }

        auto btn1 = vision.detect_cook_button(frame1.view(), *ctx.mapper);
        // 2 帧防过渡抖动复核（#558）：界面未稳、按钮暗幕或首帧显示材料不足时复检 1 帧再定性。
        if (!btn1.has_value() || !btn1->enabled) {
            if (cfg.double_check_s > 0.0) {
                ctx.clock->sleep_s(cfg.double_check_s);
                if (ctx.should_stop()) break;
            }
            auto cap_retry = ctx.frames->capture();
            if (!cap_retry.ok()) {
                res.ok = false;
                res.stop_reason = "capture_failed";
                res.message = "截屏失败: " + cap_retry.error;
                break;
            }
            frame1 = std::move(cap_retry.value);
            if (auto hq_r = vision.detect_high_quality_warning(frame1.view(), *ctx.mapper, false); hq_r.has_value()) {
                ++res.hq_cancels;
                dismiss_hq_warning(ctx, vision, hq_r->cancel_pt);
                res.stop_reason = "hq_warning_modal";
                res.message = "检测到高品质食材确认弹窗，已点击「取消」并安全停机。";
                detail::emit_warn(ctx, res.message);
                break;
            }
            btn1 = vision.detect_cook_button(frame1.view(), *ctx.mapper);
        }

        if (!btn1.has_value()) {
            if (cfg.auto_confirm && has_reward_overlay(frame1.view())) {
                continue;
            }
            if (const int net_rc = check_cook_net(frame1.view(), /*require_visual_hint=*/false); net_rc < 0) {
                break;
            } else if (net_rc > 0) {
                continue;
            }
            res.stop_reason = "cooking_ui_closed";
            res.message = "烹饪界面已关闭或离开（已完成 " + std::to_string(res.rounds_completed) + " 轮），安全停止。";
            detail::emit_info(ctx, res.message);
            break;
        }
        if (!btn1->enabled) {
            res.stop_reason = "ingredients_exhausted";
            res.message = "「开始烹饪」按钮不可用（材料已耗尽或未满足配方，共完成 " +
                          std::to_string(res.rounds_completed) + " 轮），安全停止。";
            detail::emit_info(ctx, res.message);
            break;
        }

        // Layer 1：连续 2 帧稳定品质校验 + 自动拉满份数（拉满后重置 clear_frames 重验 2 帧）。
        std::vector<int> expected_rows;
        const int row_tol = std::max(4, static_cast<int>(std::lround(MobileCookingVision::kSlotRowTolerance720 * ctx.mapper->scale())));
        int retries = 0;
        int clear_frames = 0;
        bool adjust_batch = cfg.auto_max_batch;

        while (!ctx.should_stop()) {
            const auto report = MobileCookingVision::inspect_slots(frame1.view(), *ctx.mapper, cfg.max_quality);
            for (const auto& sl : report.slots) {
                const bool seen = std::any_of(expected_rows.begin(), expected_rows.end(), [&](int prev_y) {
                    return std::abs(sl.center.y - prev_y) <= row_tol;
                });
                if (!seen) expected_rows.push_back(sl.center.y);
            }

            std::string reason = report.blocked_reason;
            if (report.allowed && report.slots.size() != expected_rows.size()) {
                reason = "unknown_slot";
            }

            if (!reason.empty()) {
                const bool retryable = (reason == "unknown_slot" || reason == "no_slots");
                if (!retryable || retries >= kSlotMaxRetries) {
                    res.stop_reason = reason;
                    res.message = slot_block_message_cn(reason, cfg.max_quality) +
                                  "（已完成 " + std::to_string(res.rounds_completed) + " 轮）";
                    detail::emit_warn(ctx, res.message);
                    break;
                }
                clear_frames = 0;
                ++retries;
            } else {
                if (adjust_batch) {
                    adjust_batch = false;
                    auto batch = maximize_batch_quantity(ctx, vision, std::move(frame1), *btn1, cfg.quantity_click_delay_s);
                    res.quantity_clicks += batch.clicks;
                    if (ctx.should_stop()) break;
                    if (batch.capture_failed) {
                        res.ok = false;
                        res.stop_reason = "capture_failed";
                        res.message = "截屏失败: " + batch.capture_error;
                        break;
                    }
                    frame1 = std::move(batch.frame);
                    btn1 = batch.btn;
                    if (batch.hq_hit.has_value()) {
                        ++res.hq_cancels;
                        dismiss_hq_warning(ctx, vision, batch.hq_hit->cancel_pt);
                        res.stop_reason = "hq_warning_modal";
                        res.message = "调整份数时检测到高品质食材确认弹窗，已点击「取消」并安全停机。";
                        detail::emit_warn(ctx, res.message);
                        break;
                    }
                    if (!btn1.has_value() || !btn1->enabled) {
                        res.stop_reason = btn1.has_value() ? "ingredients_exhausted" : "cooking_ui_closed";
                        res.message = "调整份数后烹饪按钮不可用或界面已关闭（已完成 " +
                                      std::to_string(res.rounds_completed) + " 轮），安全停止。";
                        detail::emit_info(ctx, res.message);
                        break;
                    }
                    if (batch.clicks > 0) {
                        // 份数变化后清零连续稳定帧，强制对满额槽位重新执行 2 帧品质复核。
                        clear_frames = 0;
                        continue;
                    }
                }
                if (++clear_frames == 2) {
                    break;
                }
            }

            if (cfg.double_check_s > 0.0) {
                ctx.clock->sleep_s(cfg.double_check_s);
            }
            if (ctx.should_stop()) break;
            auto cap_next = ctx.frames->capture();
            if (!cap_next.ok()) {
                res.ok = false;
                res.stop_reason = "capture_failed";
                res.message = "截屏失败: " + cap_next.error;
                break;
            }
            frame1 = std::move(cap_next.value);
            if (auto warn = vision.detect_high_quality_warning(frame1.view(), *ctx.mapper, false); warn.has_value()) {
                ++res.hq_cancels;
                dismiss_hq_warning(ctx, vision, warn->cancel_pt);
                res.stop_reason = "hq_warning_modal";
                res.message = "确认帧检测到高品质食材确认弹窗，已点击「取消」并安全停机。";
                detail::emit_warn(ctx, res.message);
                break;
            }
            btn1 = vision.detect_cook_button(frame1.view(), *ctx.mapper);
            if (!btn1.has_value() || !btn1->enabled) {
                res.stop_reason = btn1.has_value() ? "ingredients_exhausted" : "cooking_ui_closed";
                res.message = "确认帧检测到烹饪按钮不可用或界面已关闭（已完成 " +
                              std::to_string(res.rounds_completed) + " 轮），安全停止。";
                detail::emit_info(ctx, res.message);
                break;
            }
        }

        if (clear_frames != 2 || ctx.should_stop() || !btn1.has_value()) {
            break;
        }

        // ---- 点击「开始烹饪」 ----
        (void)ctx.touch->click(btn1->click_pt.x, btn1->click_pt.y);
        ctx.clock->sleep_s(0.18);

        // ---- Layer 2：弹窗拦截/放行 + 出锅加速 + 奇迹盛宴截图 + 回主界面结算 ----
        double click_started = ctx.clock->now_s();
        const double round_budget_s = std::max(cfg.post_click_timeout_s, cfg.round_clear_timeout_s);
        double round_deadline = click_started + round_budget_s;
        double hard_round_deadline = round_deadline + 12.0;
        int click_retries = 0;
        int hq_confirm_attempts = 0;
        double next_hq_confirm_at = 0.0;
        int disabled_streak = 0;
        std::optional<double> disabled_since;
        bool left_main_screen = false;
        int return_menu_streak = 0;
        bool reward_seen = false;
        double next_backpack_check = click_started;
        // #728/#968：主动烹饪启用 require_full_reward 与 round_budget_s 窗口，等待完整获得物品渲染后再关闭。
        MobileCookingSkipController skip_ctrl(
            vision, false, cfg.skip_animation, cfg.auto_confirm,
            /*require_full_reward=*/true, round_budget_s,
            cfg.skip_cooldown_s, cfg.stage2_cooldown_s, cfg.reward_cooldown_s, cfg.reward_fade_hold_s);
        double next_act_at = 0.0;
        MiracleFeastRoundTracker round_miracle{
            cfg.auto_miracle_feast_screenshot,
            false,
            cfg.miracle_feast_screenshot_dir,
            cfg.miracle_feast_screenshot_mask_uid,
            cfg.miracle_feast_pause_s,
        };
        bool returned_to_menu = false;
        bool aborted = false;

        while (!ctx.should_stop()) {
            const double now = ctx.clock->now_s();
            auto cap = ctx.frames->capture();
            if (!cap.ok()) {
                res.ok = false;
                res.stop_reason = "capture_failed";
                res.message = "截屏失败: " + cap.error;
                aborted = true;
                break;
            }
            const ImageView fv = cap.value.view();
            if (const int net_rc = check_cook_net(fv, /*require_visual_hint=*/true); net_rc < 0) {
                aborted = true;
                break;
            } else if (net_rc > 0) {
                round_deadline = std::max(round_deadline, ctx.clock->now_s() + cfg.round_clear_timeout_s);
                continue;
            }

            // 优先级 1：高品质食材确认弹窗（white/blue 立即点取消停机；purple/gold 自动点确认）。
            if (auto hq = vision.detect_high_quality_warning(fv, *ctx.mapper, true); hq.has_value()) {
                disabled_streak = 0;
                disabled_since = std::nullopt;
                if (!allow_hq_modal) {
                    ++res.hq_cancels;
                    dismiss_hq_warning(ctx, vision, hq->cancel_pt);
                    res.stop_reason = "hq_warning_modal";
                    res.message = "触发高品质食材确认弹窗拦截（共完成 " +
                                  std::to_string(res.rounds_completed) + " 轮），已点击「取消」并停机。";
                    detail::emit_warn(ctx, res.message);
                    aborted = true;
                    break;
                }
                if (now < next_hq_confirm_at) {
                    ctx.clock->sleep_s(cfg.poll_s);
                    continue;
                }
                if (hq_confirm_attempts < kHqConfirmMaxAttempts) {
                    ++hq_confirm_attempts;
                    ++res.hq_confirms;
                    if (res.hq_confirms == 1) {
                        detail::emit_info(ctx, "检测到高品质食材确认弹窗，当前品质上限允许，已自动点击「开始烹饪」确认。");
                    }
                    (void)ctx.touch->click(hq->confirm_pt.x, hq->confirm_pt.y);
                    ctx.clock->sleep_s(0.25);
                    const double now_done = ctx.clock->now_s();
                    click_started = now_done;
                    next_backpack_check = now_done;
                    round_deadline = std::max(round_deadline, now_done + round_budget_s);
                    hard_round_deadline = std::max(hard_round_deadline, round_deadline + 12.0);
                    next_hq_confirm_at = now_done + std::max(0.0, cfg.hq_confirm_retry_s);
                    continue;
                }
                ++res.hq_cancels;
                dismiss_hq_warning(ctx, vision, hq->cancel_pt);
                res.stop_reason = "hq_confirm_no_response";
                res.message = "点击高品质弹窗「开始烹饪」后未进入烹饪（共完成 " +
                              std::to_string(res.rounds_completed) + " 轮），已点击「取消」并停机。";
                detail::emit_warn(ctx, res.message);
                aborted = true;
                break;
            }

            const bool reward_overlay = has_reward_overlay(fv);
            const auto btn = reward_overlay ? std::nullopt : vision.detect_cook_button(fv, *ctx.mapper);
            // #837 / #910：背包满时仍可能播放过场但不给物品，需检查顶部背包满提示并安全停机；
            // 按 #910/#912 仅依满包停机，不再以未确认获得物品提前中断。
            const bool returned = btn.has_value() && !btn->dimmed() && left_main_screen;
            const bool check_due =
                now >= next_backpack_check && (now - click_started) <= kBackpackWatchS;
            if (!reward_seen && (returned || check_due)) {
                const bool full = detect_cook_backpack_full(ctx, fv);
                if (ctx.should_stop()) {
                    aborted = true;
                    break;
                }
                next_backpack_check = now + kBackpackPollS;
                if (full) {
                    res.stop_reason = "backpack_full";
                    res.message = "背包已满，请先清理背包。自动做菜已停止（已完成 " +
                                  std::to_string(res.rounds_completed) + " 轮，本轮未计入）。";
                    detail::emit_warn(ctx, res.message);
                    aborted = true;
                    break;
                }
            }

            if (returned) {
                // 若仍处于 Stage 2（尚未经历结算收束），要求连续 2 帧非暗幕按钮再确认回主界面，
                // 防止跳过动画与「获得物品」淡入之间闪现 1 帧底层烹饪菜单导致提前结束本轮。
                const int need_return_frames = skip_ctrl.in_stage2() ? 2 : 1;
                if (++return_menu_streak >= need_return_frames) {
                    ++res.rounds_completed;
                    ++res.dishes_completed;
                    if (res.rounds_completed == 1 || (res.rounds_completed % 5 == 0)) {
                        detail::emit_ok(ctx, "已完成第 " + std::to_string(res.rounds_completed) + " 轮自动烹饪。");
                    }
                    if (cfg.settle_s > 0.0) {
                        ctx.clock->sleep_s(cfg.settle_s);
                    }
                    returned_to_menu = true;
                    break;
                }
                ctx.clock->sleep_s(cfg.poll_s);
                continue;
            }
            return_menu_streak = 0;

            double step_sleep = cfg.poll_s;
            double deadline_now = now;
            if (!btn.has_value()) {
                disabled_streak = 0;
                disabled_since = std::nullopt;
                left_main_screen = true;
                const auto d = skip_ctrl.step(fv, *ctx.mapper, now, true);
                if (d.kind == MobileCookingSkipController::Kind::Reward) {
                    reward_seen = true;
                }
                if (d.action != MobileCookingSkipController::Action::None) {
                    if (now >= next_act_at) {
                        if ((d.kind == MobileCookingSkipController::Kind::Stage2 ||
                             d.kind == MobileCookingSkipController::Kind::Reward) &&
                            round_miracle.try_capture(ctx, fv, res, &vision)) {
                            round_deadline = std::max(round_deadline, ctx.clock->now_s() + 10.0);
                            hard_round_deadline = std::max(hard_round_deadline, round_deadline + 12.0);
                            continue;
                        }
                        (void)ctx.touch->click(d.click_pt.x, d.click_pt.y);
                        ctx.clock->sleep_s(d.kind == MobileCookingSkipController::Kind::Stage2 ? 0.02 : 0.08);
                        if (d.kind == MobileCookingSkipController::Kind::Skip) ++res.skips;
                        else if (d.kind == MobileCookingSkipController::Kind::Reward) ++res.rewards;
                        else ++res.stage2_clicks;
                        const double now_done = ctx.clock->now_s();
                        skip_ctrl.on_acted(d, now_done);
                        next_act_at = now_done + d.cooldown_s;
                        if (d.kind != MobileCookingSkipController::Kind::Stage2) {
                            round_deadline = std::min(hard_round_deadline, std::max(round_deadline, now_done + 10.0));
                        }
                        deadline_now = now_done;
                    }
                    step_sleep = skip_ctrl.in_stage2() ? std::min(cfg.poll_s, cfg.stage2_poll_s) : cfg.poll_s;
                } else if (d.kind == MobileCookingSkipController::Kind::RewardFade ||
                           d.kind == MobileCookingSkipController::Kind::RewardClosing) {
                    step_sleep = (d.kind == MobileCookingSkipController::Kind::RewardFade)
                                     ? std::min(cfg.poll_s, cfg.stage2_poll_s)
                                     : cfg.poll_s;
                }
            } else if (!btn->enabled) {
                if (btn->dimmed()) {
                    // 弹窗暗幕或切页渐变导致黄色按钮变暗时重置计数，禁止误判为材料耗尽（#558）。
                    disabled_streak = 0;
                    disabled_since = std::nullopt;
                } else {
                    ++disabled_streak;
                    if (!disabled_since.has_value()) disabled_since = now;
                    const int need_frames = (btn->kind == CookButtonKind::Insufficient)
                                                ? kPostClickInsufficientConfirmFrames
                                                : kPostClickDisabledConfirmFrames;
                    const double need_sec = (btn->kind == CookButtonKind::Insufficient)
                                                ? 0.0
                                                : std::max(0.0, cfg.disabled_confirm_s);
                    if (disabled_streak >= need_frames && (now - *disabled_since) >= need_sec) {
                        res.stop_reason = "ingredients_exhausted";
                        res.message = "「开始烹饪」按钮变为不可用（已完成 " +
                                      std::to_string(res.rounds_completed) + " 轮），安全停止。";
                        detail::emit_info(ctx, res.message);
                        aborted = true;
                        break;
                    }
                }
            } else {
                disabled_streak = 0;
                disabled_since = std::nullopt;
                if ((now - click_started) >= cfg.retry_after_s) {
                    if (click_retries < 1) {
                        const auto recheck = MobileCookingVision::inspect_slots(fv, *ctx.mapper, cfg.max_quality);
                        if (!recheck.allowed) {
                            res.stop_reason = recheck.blocked_reason;
                            res.message = slot_block_message_cn(recheck.blocked_reason, cfg.max_quality) +
                                          "（已完成 " + std::to_string(res.rounds_completed) + " 轮）";
                            detail::emit_warn(ctx, res.message);
                            aborted = true;
                            break;
                        }
                        ++click_retries;
                        click_started = now;
                        (void)ctx.touch->click(btn->click_pt.x, btn->click_pt.y);
                        ctx.clock->sleep_s(0.18);
                        continue;
                    }
                    res.stop_reason = "cook_start_no_response";
                    res.message = "点击「开始烹饪」后未进入烹饪（可能背包已满，已完成 " +
                                  std::to_string(res.rounds_completed) + " 轮），安全停止。";
                    detail::emit_warn(ctx, res.message);
                    aborted = true;
                    break;
                }
            }

            if (deadline_now >= round_deadline) {
                res.stop_reason = "round_timeout";
                res.message = "等待本轮烹饪结算超时（已完成 " +
                              std::to_string(res.rounds_completed) + " 轮），安全停止。";
                detail::emit_warn(ctx, res.message);
                aborted = true;
                break;
            }
            if (!left_main_screen && (deadline_now - click_started) >= cfg.post_click_timeout_s) {
                res.stop_reason = "cook_start_no_response";
                res.message = "等待进入烹饪超时（已完成 " +
                              std::to_string(res.rounds_completed) + " 轮），安全停止。";
                detail::emit_warn(ctx, res.message);
                aborted = true;
                break;
            }
            ctx.clock->sleep_s(step_sleep);
        }

        if (aborted || !returned_to_menu) {
            break;
        }
    }

    if (ctx.should_stop() && res.stop_reason.empty()) {
        res.stop_reason = "manual_stop";
        res.message = "自动烹饪已手动停止（共完成 " + std::to_string(res.rounds_completed) + " 轮）。";
        detail::emit_info(ctx, res.message);
    }
    if (res.message.empty()) {
        res.message = "自动烹饪结束（共完成 " + std::to_string(res.rounds_completed) + " 轮）";
    }
    if (res.miracle_feast_screenshots > 0) {
        res.message += "｜奇迹盛宴截图 " + std::to_string(res.miracle_feast_screenshots) + " 张";
    }
    return res;
}

} // namespace petit
