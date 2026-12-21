#include "fishing_core.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/input/touch_actions.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/services/eat_service.hpp"
#include "petit/services/tool_service.hpp"
#include "petit/water_vision.hpp"

namespace petit {

namespace {

std::string strip_radiant_markers(std::string_view raw) {
    std::string s(raw);
    auto erase_all = [&](std::string_view mk) {
        std::size_t pos = 0;
        while ((pos = s.find(mk, pos)) != std::string::npos) {
            s.erase(pos, mk.size());
        }
    };
    // 精准擦除前缀/中缀/后缀焕彩标签，禁止 resize(cut) 误砍前缀【焕彩】之后的鱼名，且绝不触碰「炫彩」。
    static constexpr std::array<std::string_view, 16> kTagMarkers = {
        "（焕彩个体）", "(焕彩个体)", "【焕彩个体】", "[焕彩个体]",
        "（焕彩）", "(焕彩)", "【焕彩】", "[焕彩]",
        "·焕彩", "•焕彩",
        "（焕彩", "(焕彩", "【焕彩", "[焕彩",
        "的焕彩个体", "焕彩个体",
    };
    for (std::string_view mk : kTagMarkers) {
        erase_all(mk);
    }
    erase_all("焕彩");
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
        s.erase(s.begin());
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) {
        s.pop_back();
    }
    return s;
}

std::optional<std::string> extract_descriptive_dialogue_name(std::string_view core) {
    static constexpr std::array<std::string_view, 7> kCues = {
        "第一次钓到了", "钓到了", "钓上了", "捕获了", "竟然是少见的", "是少见的", "……是",
    };
    std::size_t after_cue = std::string_view::npos;
    for (std::string_view cue : kCues) {
        if (const std::size_t p = core.rfind(cue); p != std::string_view::npos) {
            const std::size_t end = p + cue.size();
            if (after_cue == std::string_view::npos || end > after_cue) {
                after_cue = end;
            }
        }
    }
    if (after_cue == std::string_view::npos || after_cue >= core.size()) {
        return std::nullopt;
    }

    std::string_view tail = core.substr(after_cue);
    static constexpr std::array<std::string_view, 6> kStops = {"。", "！", "？", "!", "?", "\n"};
    std::size_t stop_pos = tail.size();
    for (std::string_view st : kStops) {
        if (const std::size_t p = tail.find(st); p != std::string_view::npos && p < stop_pos) {
            stop_pos = p;
        }
    }
    tail = tail.substr(0, stop_pos);

    // 形容词修饰句（如 "喜欢啃食螺蛳的青鱼" / "神秘的星海荧光鱼"）取最后一个「的」或「是」后的鱼种名。
    std::size_t split_after = 0;
    if (const std::size_t p_de = tail.rfind("的"); p_de != std::string_view::npos) {
        split_after = std::max(split_after, p_de + std::string_view("的").size());
    }
    if (const std::size_t p_shi = tail.rfind("是"); p_shi != std::string_view::npos) {
        split_after = std::max(split_after, p_shi + std::string_view("是").size());
    }
    if (split_after > 0 && split_after < tail.size()) {
        const std::string cand(tail.substr(split_after));
        if (auto name = extract_catch_name({cand}, /*dialogue_only=*/false); name.has_value()) {
            return name;
        }
    }
    const std::string whole(tail);
    return extract_catch_name({whole}, /*dialogue_only=*/false);
}

bool set_fishing_rod_equipped(TaskContext& ctx, const ImageView& frame, bool want_equipped) {
    if (ctx.hud_probe == nullptr || ctx.mapper == nullptr || ctx.touch == nullptr ||
        ctx.clock == nullptr || frame.empty()) {
        return false;
    }
    if (!want_equipped && ctx.frames == nullptr) {
        return false;
    }
    services::ServiceContext sctx = detail::make_service_context(ctx);
    perception::FramePerception fp;
    fp.reset_for_frame(frame, 1);
    services::ToolService tool_svc;
    return tool_svc
        .set_tool_equipped(sctx, fp, services::ToolKind::FishingRod, want_equipped,
                           services::GuardPolicy::standard())
        .ok();
}

} // namespace

namespace fishing_core {

std::vector<std::string> ocr_texts(TaskContext& ctx, const ImageView& frame, const Rect& roi) {
    std::vector<std::string> texts;
    if (ctx.ocr == nullptr || frame.empty() || roi.empty()) {
        return texts;
    }
    const auto hits = ctx.ocr->recognize(frame, roi);
    texts.reserve(hits.size());
    for (const auto& h : hits) {
        if (!h.text.empty()) {
            texts.push_back(h.text);
        }
    }
    return texts;
}

bool is_idle_hud(TaskContext& ctx, const ImageView& frame) {
    if (ctx.hud_probe == nullptr || ctx.mapper == nullptr) {
        return false;
    }
    return ctx.hud_probe->is_idle_hud(frame, *ctx.mapper);
}

bool retract_cast_and_wait(TaskContext& ctx) {
    if (ctx.frames == nullptr || ctx.touch == nullptr || ctx.clock == nullptr || ctx.mapper == nullptr) {
        return false;
    }
    if (auto pre = ctx.frames->capture(); pre.ok() && is_idle_hud(ctx, pre.value.view())) {
        return true;
    }
    const Point cast_pt = ctx.mapper->point("cast_button");
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (ctx.should_stop()) {
            return false;
        }
        (void)ctx.touch->down(0, cast_pt.x, cast_pt.y);
        ctx.clock->sleep_s(0.08);
        (void)ctx.touch->up(0);

        // 实测单次收竿动画需 ~1.70-1.85s 才恢复右侧工具轮空闲徽章；将首拍窗口设为 2.25s
        // （配合 0.10s 早退轮询），确保一拍收竿稳定命中空闲态，杜绝 1.55s 提前超时触发第 2 次误复抛入水。
        const double deadline = ctx.clock->now_s() + 2.25;
        while (ctx.clock->now_s() < deadline) {
            if (ctx.should_stop()) {
                return false;
            }
            ctx.clock->sleep_s(0.10);
            auto cap = ctx.frames->capture();
            if (cap.ok() && is_idle_hud(ctx, cap.value.view())) {
                return true;
            }
        }
    }
    return false;
}

} // namespace fishing_core

namespace detail {

void ensure_rod_equipped(TaskContext& ctx, const ImageView& frame) {
    (void)set_fishing_rod_equipped(ctx, frame, /*want_equipped=*/true);
}

// 举着钓竿时角色不能移动，巡海/走路前必须切回空手；复用 L2 ToolService 统一收竿路径。
bool stow_rod_if_equipped(TaskContext& ctx, const ImageView& frame) {
    return set_fishing_rod_equipped(ctx, frame, /*want_equipped=*/false);
}

} // namespace detail

bool is_radiant_catch_text(const std::vector<std::string>& texts) {
    std::string joined;
    for (const auto& t : texts) {
        joined += t;
    }
    if (joined.empty()) return false;
    // 严格匹配「焕彩」，绝不将鱼种名「薄荷炫彩灯鱼」中的「炫彩」误判为焕彩个体。
    return joined.find("焕彩个体") != std::string::npos ||
           joined.find("焕发了新光彩") != std::string::npos ||
           joined.find("焕彩") != std::string::npos ||
           joined.find("煥彩") != std::string::npos;
}

bool has_new_catch_cue_text(const std::vector<std::string>& texts) {
    std::string joined;
    for (const auto& t : texts) {
        if (!joined.empty() && !t.empty()) joined.push_back(' ');
        joined += t;
    }
    if (joined.empty()) return false;
    if (joined.find("第一次") != std::string::npos ||
        joined.find("首次") != std::string::npos ||
        joined.find("初次") != std::string::npos ||
        joined.find("新图鉴") != std::string::npos ||
        joined.find("新圖鑑") != std::string::npos) {
        return true;
    }
    std::string lower;
    lower.reserve(joined.size());
    for (unsigned char ch : joined) {
        lower.push_back(static_cast<char>(std::tolower(ch)));
    }
    auto has_word_phrase = [&](std::string_view phrase) {
        std::size_t pos = 0;
        while ((pos = lower.find(phrase, pos)) != std::string::npos) {
            const bool left_ok = (pos == 0) || !std::isalnum(static_cast<unsigned char>(lower[pos - 1]));
            const std::size_t end = pos + phrase.size();
            const bool right_ok = (end >= lower.size()) || !std::isalnum(static_cast<unsigned char>(lower[end]));
            if (left_ok && right_ok) return true;
            pos += phrase.size();
        }
        return false;
    };
    return has_word_phrase("my first") || has_word_phrase("first time");
}

bool is_friend_catch_toast_text(std::string_view text) {
    if (text.empty()) return false;
    static constexpr std::string_view kFriendMarkers[] = {
        "好友", "友邻", "队友", "同伴", "玩家", "拜访", "访客", "帮助", "赠送", "送给", "送来", "的渔获",
    };
    for (const auto marker : kFriendMarkers) {
        if (text.find(marker) != std::string_view::npos) {
            return true;
        }
    }
    return false;
}

bool is_friend_catch_toast_texts(const std::vector<std::string>& texts) {
    for (const auto& t : texts) {
        if (is_friend_catch_toast_text(t)) {
            return true;
        }
    }
    return false;
}

CatchOcrInfo extract_catch_info(const std::vector<std::string>& texts, bool dialogue_only) {
    CatchOcrInfo info{};
    if (texts.empty()) return info;
    info.is_radiant = is_radiant_catch_text(texts);
    if (dialogue_only) {
        info.has_new_cue = has_new_catch_cue_text(texts);
    }

    std::vector<std::string> cleaned_lines;
    cleaned_lines.reserve(texts.size());
    std::string joined;
    for (const auto& t : texts) {
        const std::string stripped = strip_radiant_markers(t);
        if (!stripped.empty()) {
            cleaned_lines.push_back(stripped);
            joined += stripped;
        }
    }
    if (cleaned_lines.empty()) {
        return info;
    }

    if (dialogue_only) {
        // 1. 优先保留显式括号渔获名（如「星光鲤」），兼容既有单测与常规句式。
        const bool has_bracket =
            joined.find("「") != std::string::npos || joined.find("『") != std::string::npos ||
            joined.find("【") != std::string::npos || joined.find("《") != std::string::npos;
        if (has_bracket) {
            if (auto bracket = extract_catch_name(cleaned_lines, /*dialogue_only=*/true);
                bracket.has_value() && bracket->find("焕彩") == std::string::npos) {
                info.name = std::move(bracket);
                return info;
            }
        }
        // 2. 形容词修饰句与焕彩句式（如 "钓到了喜欢啃食螺蛳的青鱼的焕彩个体"）优先取尾句鱼种名。
        if (auto tail = extract_descriptive_dialogue_name(joined);
            tail.has_value() && tail->find("焕彩") == std::string::npos) {
            info.name = std::move(tail);
            return info;
        }
        // 3. 回退通用前缀剥离（如 "+1 虹鳟鱼" / "获得 蓝鳍金枪鱼 1条"）。
        if (auto direct = extract_catch_name(cleaned_lines, /*dialogue_only=*/true);
            direct.has_value() && direct->find("焕彩") == std::string::npos) {
            info.name = std::move(direct);
            return info;
        }
        return info;
    }

    if (auto toast_name = extract_catch_name(cleaned_lines, /*dialogue_only=*/false);
        toast_name.has_value() && toast_name->find("焕彩") == std::string::npos) {
        info.name = std::move(toast_name);
    }
    return info;
}

bool is_pre_eat_hud_ready(TaskContext& ctx, const ImageView& frame, bool require_idle_hud) {
    if (frame.empty() || ctx.mapper == nullptr) {
        return false;
    }
    if (is_map_overlay_frame(frame) ||
        BiteDetector::detect_cast_button_gold_ring(frame, *ctx.mapper) ||
        (ctx.bite != nullptr && ctx.bite->detect(frame, *ctx.mapper).has_value())) {
        return false;
    }
    services::AutoEatServiceConfig ecfg{};
    ecfg.require_idle_hud = require_idle_hud;
    services::AutoEatService eat_svc(ecfg);
    const services::ServiceContext sctx = detail::make_service_context(ctx);
    perception::FramePerception fp;
    fp.reset_for_frame(frame, 1);
    return eat_svc.is_pre_eat_hud_ready(sctx, fp, services::GuardPolicy::standard());
}

bool retract_if_line_still_active(TaskContext& ctx,
                                  const ImageView& ref_frame,
                                  double settle_s,
                                  Image* out_live_frame) {
    if (ctx.frames == nullptr || ctx.touch == nullptr || ctx.clock == nullptr ||
        ctx.mapper == nullptr || ctx.hud_probe == nullptr || ref_frame.empty()) {
        return false;
    }
    if (ctx.hud_probe->is_idle_hud(ref_frame, *ctx.mapper)) {
        return false;
    }
    if (settle_s > 0.0) {
        ctx.clock->sleep_s(settle_s);
    }
    if (ctx.should_stop()) {
        return false;
    }
    auto live = ctx.frames->capture();
    if (!live.ok()) {
        return false;
    }
    if (out_live_frame != nullptr) {
        *out_live_frame = live.value.clone();
    }
    if (!ctx.hud_probe->is_idle_hud(live.value.view(), *ctx.mapper)) {
        (void)fishing_core::retract_cast_and_wait(ctx);
        if (out_live_frame != nullptr && !ctx.should_stop()) {
            if (auto after = ctx.frames->capture(); after.ok()) {
                *out_live_frame = std::move(after.value);
            }
        }
        return true;
    }
    return false;
}

AutoEatResult run_safe_eat_guarded(TaskContext& ctx,
                                   const AutoEatConfig& cfg,
                                   bool force_attempt,
                                   double pre_eat_timeout_s,
                                   double pre_eat_settle_s,
                                   bool* out_pre_check_blocked) {
    if (out_pre_check_blocked != nullptr) {
        *out_pre_check_blocked = false;
    }
    AutoEatResult res{};
    if (ctx.frames == nullptr || ctx.touch == nullptr || ctx.clock == nullptr ||
        ctx.mapper == nullptr || ctx.food == nullptr) {
        res.outcome = EatOutcome::CaptureFailed;
        res.message = "TaskContext 缺少必要依赖";
        return res;
    }

    // 进食前等待空闲主界面前先强制释放全部活跃触点，避免携带残指（如摇杆/视角手指）阻塞进食。
    ctx.touch->release_all();

    const double deadline = ctx.clock->now_s() + std::max(0.0, pre_eat_timeout_s);
    const double poll_step = std::clamp(cfg.poll_interval_s, 0.10, 0.20);
    bool hud_ready = false;
    int pre_bag_close_attempts = 0;
    double last_pre_bag_close_t = -1e9;

    while (!ctx.should_stop()) {
        auto cap = ctx.frames->capture();
        if (!cap.ok()) {
            res.outcome = EatOutcome::CaptureFailed;
            res.message = cap.error;
            return res;
        }
        const ImageView fv = cap.value.view();
        if (is_pre_eat_hud_ready(ctx, fv, /*require_idle_hud=*/true)) {
            if (pre_eat_settle_s > 0.0) {
                ctx.clock->sleep_s(pre_eat_settle_s);
                if (ctx.should_stop()) {
                    res.outcome = EatOutcome::Stopped;
                    res.message = "已手动停止补食";
                    return res;
                }
                auto rechk = ctx.frames->capture();
                if (!rechk.ok()) {
                    res.outcome = EatOutcome::CaptureFailed;
                    res.message = rechk.error;
                    return res;
                }
                if (is_pre_eat_hud_ready(ctx, rechk.value.view(), /*require_idle_hud=*/true)) {
                    hud_ready = true;
                    break;
                }
            } else {
                hud_ready = true;
                break;
            }
        } else if (const FoodBagHit pre_bag = ctx.food->detect_food_bag_open(fv, *ctx.mapper);
                   pre_bag.is_any_bag_open()) {
            const double now_t = ctx.clock->now_s();
            if (pre_bag_close_attempts < 3 && (now_t - last_pre_bag_close_t) >= 0.65) {
                ++pre_bag_close_attempts;
                last_pre_bag_close_t = now_t;
                ctx.touch->release_all();
                if (pre_bag_close_attempts == 1) {
                    const Point close_pt = pre_bag.close_pt;
                    const bool sent = ctx.touch->click(close_pt.x, close_pt.y);
                    detail::emit_warn(ctx, "进食预检发现便携餐食包/背包处于打开状态，第 1 次点击 X (" +
                                               std::to_string(close_pt.x) + "," +
                                               std::to_string(close_pt.y) + ") " +
                                               std::string(sent ? "已发送" : "失败"));
                } else if (pre_bag_close_attempts == 2) {
                    const Point alt_pt = ctx.mapper->map_point({Anchor::TopRight, -66.0, 35.0});
                    const bool sent = ctx.touch->click(alt_pt.x, alt_pt.y);
                    detail::emit_warn(ctx, "进食预检背包仍未关闭，第 2 次点击高位 X (" +
                                               std::to_string(alt_pt.x) + "," +
                                               std::to_string(alt_pt.y) + ") " +
                                               std::string(sent ? "已发送" : "失败"));
                } else {
                    const bool back_sent = ctx.touch->click_key(common::kAndroidKeyBack);
                    detail::emit_warn(ctx, "进食预检背包两次点击 X 仍未关闭，尝试 BACK 键兜底 " +
                                               std::string(back_sent ? "已发送" : "未支持/失败"));
                }
            }
        } else if (dismiss_overeat_confirm(ctx, fv)) {
            res.outcome = EatOutcome::OvereatDismissed;
            res.overeat_cancelled = true;
            res.message = "进食前清理过饱确认弹窗";
            return res;
        }

        const double rem = deadline - ctx.clock->now_s();
        if (rem <= 0.0) {
            break;
        }
        ctx.clock->sleep_s(std::min(poll_step, rem));
    }

    if (ctx.should_stop()) {
        res.outcome = EatOutcome::Stopped;
        res.message = "已手动停止补食";
        return res;
    }
    if (!hud_ready) {
        if (out_pre_check_blocked != nullptr) {
            *out_pre_check_blocked = true;
        }
        res.outcome = EatOutcome::NotNeeded;
        res.stop_reason_code = detail::eat_stop_reason_code(detail::EatStopReason::PreWaitTimeout);
        res.message = "进食前等待空闲主界面超时（仍在使用工具或存在界面遮挡），本次跳过补食";
        detail::emit_warn(ctx, res.message);
        return res;
    }
    return run_auto_eat(ctx, cfg, force_attempt);
}

namespace fishing_core {

AutoEatResult run_safe_eat_with_rod_retry(TaskContext& ctx,
                                          const AutoEatConfig& ecfg,
                                          bool force_attempt,
                                          int& io_eat_attempts,
                                          bool& out_pre_blocked,
                                          double pre_eat_timeout_s,
                                          double pre_eat_settle_s,
                                          const std::function<bool(const ImageView&)>& retry_frame_ok) {
    out_pre_blocked = false;
    AutoEatResult er = run_safe_eat_guarded(
        ctx, ecfg, force_attempt, pre_eat_timeout_s, pre_eat_settle_s, &out_pre_blocked);
    io_eat_attempts += er.attempts;
    if (out_pre_blocked && !ctx.should_stop() && ctx.hud_probe != nullptr && ctx.frames != nullptr) {
        if (auto retry_cap = ctx.frames->capture();
            retry_cap.ok() && !retry_cap.value.empty() &&
            (!retry_frame_ok || retry_frame_ok(retry_cap.value.view())) &&
            !ctx.hud_probe->is_rod_equipped(retry_cap.value.view(), *ctx.mapper)) {
            detail::ensure_rod_equipped(ctx, retry_cap.value.view());
            out_pre_blocked = false;
            er = run_safe_eat_guarded(
                ctx, ecfg, force_attempt, pre_eat_timeout_s, pre_eat_settle_s, &out_pre_blocked);
            io_eat_attempts += er.attempts;
        }
    }
    return er;
}

std::optional<FishingStopReason> run_fixed_fallback_eat(TaskContext& ctx,
                                                        const FixedFishingConfig& cfg,
                                                        bool force,
                                                        const ImageView& ref_frame,
                                                        int& consecutive_eat_failures,
                                                        int& total_eat_attempts,
                                                        detail::EatDiagnostics& eat_diag,
                                                        std::string& out_message) {
    auto stop_with = [&](detail::EatStopReason er_reason, FishingStopReason fr) -> FishingStopReason {
        eat_diag.set(er_reason);
        out_message = detail::eat_stop_reason_cn(eat_diag.reason);
        return fr;
    };
    if (!cfg.auto_eat || ctx.food == nullptr) {
        return stop_with(!cfg.auto_eat ? detail::EatStopReason::Disabled : detail::EatStopReason::StateBlocked,
                         FishingStopReason::OutOfStaminaNoFood);
    }
    if (consecutive_eat_failures >= cfg.max_eat_attempts) {
        return stop_with(detail::EatStopReason::MaxAttemptsReached, FishingStopReason::EatCircuitBroken);
    }
    ctx.touch->release_all();
    if (!ref_frame.empty()) {
        (void)retract_if_line_still_active(ctx, ref_frame, 0.18);
        if (ctx.hud_probe != nullptr && !ctx.hud_probe->is_rod_equipped(ref_frame, *ctx.mapper)) {
            detail::ensure_rod_equipped(ctx, ref_frame);
        }
    }
    bool effective_force = force;
    if (!effective_force && !ref_frame.empty()) {
        const FoodStatus pre_st = ctx.food->inspect(ref_frame, *ctx.mapper);
        if (pre_st.low_stamina_toast && !pre_st.hunger_zero) effective_force = true;
    }
    AutoEatConfig ecfg{};
    ecfg.max_eat_attempts = cfg.max_eat_attempts;
    ecfg.defer_when_slot_hidden = false;
    bool pre_blocked = false;
    AutoEatResult er = run_safe_eat_with_rod_retry(ctx, ecfg, effective_force, total_eat_attempts, pre_blocked);
    if (!pre_blocked && er.outcome == EatOutcome::NotNeeded && !effective_force && !ctx.should_stop()) {
        effective_force = true;
        er = run_safe_eat_guarded(ctx, ecfg, /*force_attempt=*/true, 2.6, 0.12, &pre_blocked);
        total_eat_attempts += er.attempts;
    }
    if (pre_blocked) {
        ++consecutive_eat_failures;
        detail::emit_warn(ctx, "补食前主界面持续受阻，未能执行补食（失败 " +
                                   std::to_string(consecutive_eat_failures) + "/" +
                                   std::to_string(cfg.max_eat_attempts) + "）");
        if (effective_force || consecutive_eat_failures >= cfg.max_eat_attempts) {
            return stop_with(detail::EatStopReason::PreWaitTimeout, FishingStopReason::EatCircuitBroken);
        }
        return std::nullopt;
    }
    switch (er.outcome) {
    case EatOutcome::AteRestored:
    case EatOutcome::OvereatDismissed:
        consecutive_eat_failures = 0;
        eat_diag.reason = detail::EatStopReason::None;
        return std::nullopt;
    case EatOutcome::NotNeeded: {
        ++consecutive_eat_failures;
        detail::emit_warn(ctx, "已检出体力不足但补食返回无需进食，拒绝静默放行（失败 " +
                                   std::to_string(consecutive_eat_failures) + "/" +
                                   std::to_string(cfg.max_eat_attempts) + "）");
        const bool exhausted = consecutive_eat_failures >= cfg.max_eat_attempts;
        if (effective_force || exhausted) {
            return stop_with(detail::classify_eat_stop_reason(er, false, cfg.auto_eat, exhausted),
                             FishingStopReason::EatCircuitBroken);
        }
        return std::nullopt;
    }
    case EatOutcome::NoFoodConfigured:
        return stop_with(detail::classify_eat_stop_reason(er, false, cfg.auto_eat),
                         FishingStopReason::OutOfStaminaNoFood);
    case EatOutcome::CircuitBroken:
        ++consecutive_eat_failures;
        return stop_with(detail::classify_eat_stop_reason(
                             er, false, cfg.auto_eat, consecutive_eat_failures >= cfg.max_eat_attempts),
                         FishingStopReason::EatCircuitBroken);
    case EatOutcome::Stopped: return FishingStopReason::Stopped;
    case EatOutcome::CaptureFailed: return FishingStopReason::CaptureFailed;
    }
    return std::nullopt;
}

} // namespace fishing_core

} // namespace petit
