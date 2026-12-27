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
    // 精准擦除前缀/中缀/后缀焕彩标签及青字低对比度形近 OCR 错字，禁止误砍前缀【焕彩】之后的鱼名，且绝不触碰鱼名中的裸「炫彩」。
    static constexpr std::array<std::string_view, 52> kTagMarkers = {
        "（焕彩个体）", "(焕彩个体)", "【焕彩个体】", "[焕彩个体]",
        "（换彩个体）", "(换彩个体)", "【换彩个体】", "[换彩个体]",
        "（焕彩）", "(焕彩)", "【焕彩】", "[焕彩]",
        "（煥彩）", "(煥彩)", "【煥彩】", "[煥彩]",
        "（换彩）", "(换彩)", "【换彩】", "[换彩]",
        "（焕采）", "(焕采)", "【焕采】", "[焕采]",
        "（烷彩）", "【烷彩】", "（烧彩）", "【烧彩】", "（烁彩）", "【烁彩】",
        "·焕彩", "•焕彩", "·换彩", "•换彩",
        "（焕彩", "(焕彩", "【焕彩", "[焕彩",
        "（换彩", "(换彩", "【换彩", "[换彩",
        "的焕彩个体", "的煥彩个体", "的焕采个体", "的换彩个体", "的炫彩个体",
        "的烷彩个体", "的烧彩个体", "的烁彩个体", "的烛彩个体", "的烦彩个体",
    };
    static constexpr std::array<std::string_view, 28> kSuffixMarkers = {
        "的焕彩个休", "的焕彩个件", "的换彩个休", "的换彩个件",
        "的焕彩个", "的换彩个", "的炫彩个",
        "的焕彩", "的煥彩", "的焕采", "的换彩", "的烷彩", "的烧彩", "的烁彩", "的烛彩",
        "焕彩个体", "煥彩个体", "焕采个体", "换彩个体", "炫彩个体",
        "烷彩个体", "烧彩个体", "烁彩个体", "烛彩个体", "烦彩个体",
        "焕彩个休", "焕彩个件", "换彩个休",
    };
    for (std::string_view mk : kTagMarkers) {
        erase_all(mk);
    }
    for (std::string_view mk : kSuffixMarkers) {
        erase_all(mk);
    }
    erase_all("焕彩");
    erase_all("煥彩");
    erase_all("焕采");
    erase_all("煥采");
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
    // 清理焕彩后缀被 OCR 截断后残留在尾部的孤立助词/残字（如 "红月雷龙的" / "红月雷龙的个体"）。
    auto trim_tail_suffix = [&](std::string_view suf) {
        if (tail.size() >= suf.size() && tail.substr(tail.size() - suf.size()) == suf) {
            tail.remove_suffix(suf.size());
            return true;
        }
        return false;
    };
    bool trimmed = true;
    while (trimmed && !tail.empty()) {
        trimmed = false;
        while (!tail.empty() && (tail.back() == ' ' || tail.back() == '\t')) {
            tail.remove_suffix(1);
            trimmed = true;
        }
        for (std::string_view suf : {"的个体", "的个休", "的个件", "的个", "个体", "的"}) {
            if (trim_tail_suffix(suf)) {
                trimmed = true;
                break;
            }
        }
    }

    // 形容词修饰句（如 "喜欢啃食螺蛳的青鱼" / "难得一见的红月雷龙"）取最后一个「的」或「是」后的鱼种名。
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

// 复用线程级 ToolService（免去每次切竿重复构建 7 项内建轮盘表），每次调用前清单帧缓存防止跨帧/跨单测污染。
services::ToolService& session_rod_tool_service() {
    thread_local services::ToolService svc;
    svc.reset_cache();
    return svc;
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
    return session_rod_tool_service()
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

bool retract_cast_and_wait(TaskContext& ctx, int max_attempts) {
    if (ctx.frames == nullptr || ctx.touch == nullptr || ctx.clock == nullptr || ctx.mapper == nullptr) {
        return false;
    }
    if (auto pre = ctx.frames->capture(); pre.ok() && is_idle_hud(ctx, pre.value.view())) {
        return true;
    }
    const Point cast_pt = ctx.mapper->point("cast_button");
    const int capped_attempts = std::clamp(max_attempts, 1, 3);
    Image last_cap;
    for (int attempt = 0; attempt < capped_attempts; ++attempt) {
        if (ctx.should_stop()) {
            return false;
        }
        if (attempt > 0) {
            const bool tool_wheel =
                !last_cap.empty() &&
                TemplateHudProbe::has_tool_wheel_cream_badge(last_cap.view(), *ctx.mapper);
            const bool active_fish_sig =
                !last_cap.empty() &&
                TemplateHudProbe::is_active_fishing_hud_signature(last_cap.view(), *ctx.mapper);
            PETIT_DBG_LOG(ctx, "[FISH] retract_cast_and_wait retry attempt=" + std::to_string(attempt) +
                                   " tool_wheel=" + std::to_string(tool_wheel ? 1 : 0) +
                                   " active_fish_sig=" + std::to_string(active_fish_sig ? 1 : 0));
        }
        (void)ctx.touch->down(0, cast_pt.x, cast_pt.y);
        ctx.clock->sleep_s(0.08);
        (void)ctx.touch->up(0);

        // 实测单次收竿动画需 ~1.70-1.85s 才恢复右侧工具轮空闲徽章；保持 2.25s 安全首拍窗口
        // （配合 0.06s 早退轮询降低尾延迟），同时识别右侧米白工具轮圆钮即刻早退，
        // 避免自定义钓竿皮肤/弱帧漏检 is_idle_hud 时误触发第 2/3 次连点把刚收起的竿反甩入水。
        const double deadline = ctx.clock->now_s() + 2.25;
        while (ctx.clock->now_s() < deadline) {
            if (ctx.should_stop()) {
                return false;
            }
            ctx.clock->sleep_s(0.06);
            auto cap = ctx.frames->capture();
            if (cap.ok()) {
                const ImageView view = cap.value.view();
                if (is_idle_hud(ctx, view) ||
                    TemplateHudProbe::has_tool_wheel_cream_badge(view, *ctx.mapper)) {
                    return true;
                }
                if (!cap.value.empty()) {
                    last_cap = std::move(cap.value);
                }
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
    // 严格守护防误判边界：绝不匹配鱼种名「薄荷炫彩灯鱼」中的裸「炫彩」，
    // 同时覆盖焕彩专属生态台词与青色低对比度「焕彩」在带「个体」/括号/「的」语境下的高频 OCR 形近错字。
    static constexpr std::array<std::string_view, 34> kRadiantMarkers = {
        "焕彩个体", "煥彩个体", "焕采个体", "煥采个体",
        "换彩个体", "炫彩个体", "烷彩个体", "烧彩个体", "烁彩个体", "烛彩个体", "烦彩个体",
        "换采个体", "炫采个体", "焕彩个休", "焕彩个件", "换彩个休", "换彩个件",
        "的换彩", "的烷彩", "的烧彩", "的烁彩", "的烛彩",
        "【换彩", "（换彩", "(换彩", "[换彩", "【烷彩", "【烧彩", "【烁彩",
        "焕发了新光彩", "焕发新光彩", "焕发了新光", "换发了新光", "更好的生态让生物",
    };
    if (joined.find("焕彩") != std::string::npos ||
        joined.find("煥彩") != std::string::npos ||
        joined.find("焕采") != std::string::npos ||
        joined.find("煥采") != std::string::npos ||
        joined.find("生态让生物焕") != std::string::npos ||
        joined.find("生态让生物换") != std::string::npos ||
        joined.find("让生物焕发") != std::string::npos ||
        joined.find("让生物换发") != std::string::npos) {
        return true;
    }
    for (std::string_view mk : kRadiantMarkers) {
        if (joined.find(mk) != std::string::npos) {
            return true;
        }
    }
    std::string lower;
    lower.reserve(joined.size());
    for (unsigned char ch : joined) {
        lower.push_back(static_cast<char>(std::tolower(ch)));
    }
    return lower.find("radiant") != std::string::npos;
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
    std::string raw_joined;
    for (const auto& t : texts) {
        raw_joined += t;
        const std::string stripped = strip_radiant_markers(t);
        if (!stripped.empty()) {
            cleaned_lines.push_back(stripped);
        }
    }
    // 对按阅读顺序拼接后的整句再执行一次焕彩标签擦除，防止青字拆框（如 "红月雷龙的" + "焕彩个体！"）残留尾「的」。
    const std::string joined = strip_radiant_markers(raw_joined);
    if (cleaned_lines.empty() && joined.empty()) {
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

RetractLineOutcome retract_line_if_active_detailed(TaskContext& ctx,
                                                   const ImageView& ref_frame,
                                                   double settle_s,
                                                   Image* out_live_frame,
                                                   int max_attempts) {
    if (ctx.frames == nullptr || ctx.touch == nullptr || ctx.clock == nullptr ||
        ctx.mapper == nullptr || ctx.hud_probe == nullptr || ref_frame.empty()) {
        return RetractLineOutcome::Aborted;
    }
    if (ctx.should_stop()) {
        return RetractLineOutcome::Aborted;
    }
    if (ctx.hud_probe->is_idle_hud(ref_frame, *ctx.mapper)) {
        return RetractLineOutcome::AlreadyIdle;
    }
    if (settle_s > 0.0) {
        ctx.clock->sleep_s(settle_s);
    }
    if (ctx.should_stop()) {
        return RetractLineOutcome::Aborted;
    }
    auto live = ctx.frames->capture();
    if (!live.ok() || live.value.empty()) {
        return RetractLineOutcome::Aborted;
    }
    if (out_live_frame != nullptr) {
        *out_live_frame = live.value.clone();
    }
    if (ctx.hud_probe->is_idle_hud(live.value.view(), *ctx.mapper)) {
        return RetractLineOutcome::AlreadyIdle;
    }
    const bool retracted = fishing_core::retract_cast_and_wait(ctx, max_attempts);
    if (out_live_frame != nullptr && !ctx.should_stop()) {
        if (auto after = ctx.frames->capture(); after.ok()) {
            *out_live_frame = std::move(after.value);
        }
    }
    if (ctx.should_stop()) {
        return RetractLineOutcome::Aborted;
    }
    return retracted ? RetractLineOutcome::RetractedToIdle
                     : RetractLineOutcome::RetractFailed;
}

bool retract_if_line_still_active(TaskContext& ctx,
                                  const ImageView& ref_frame,
                                  double settle_s,
                                  Image* out_live_frame,
                                  int max_attempts) {
    return retract_line_if_active_detailed(ctx, ref_frame, settle_s, out_live_frame, max_attempts) ==
           RetractLineOutcome::RetractedToIdle;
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

    services::AutoEatServiceConfig ecfg{};
    ecfg.max_eat_attempts = cfg.max_eat_attempts;
    ecfg.settle_timeout_s = cfg.settle_timeout_s;
    ecfg.poll_interval_s = cfg.poll_interval_s;
    ecfg.food_bag_circuit_limit = std::clamp(cfg.food_bag_circuit_limit, 1, 10);
    ecfg.slot_reappear_timeout_s = std::clamp(cfg.slot_reappear_timeout_s, 0.0, 5.0);
    ecfg.defer_when_slot_hidden = cfg.defer_when_slot_hidden;
    ecfg.require_idle_hud = true;

    services::ServiceContext sctx = detail::make_service_context(ctx);
    // 组合地图遮挡与黄钩咬钩图标作为空闲 HUD 前置门槛，避免 L2 反向依赖 BiteDetector/地图检测。
    sctx.is_idle_hud = [&ctx](const ImageView& f, const CoordMapper& m) {
        if (is_map_overlay_frame(f) ||
            (ctx.bite != nullptr && ctx.bite->detect(f, m).has_value())) {
            return false;
        }
        return ctx.hud_probe != nullptr ? ctx.hud_probe->is_idle_hud(f, m) : true;
    };

    services::PreEatGuardOptions pre_opts{};
    pre_opts.timeout_s = std::max(0.0, pre_eat_timeout_s);
    pre_opts.settle_s = std::max(0.0, pre_eat_settle_s);
    pre_opts.close_portable_bag_before_eat = true;
    pre_opts.dismiss_overeat_before_eat = true;

    services::AutoEatService eat_svc(ecfg);
    const services::PreEatGuardResult pre =
        eat_svc.wait_pre_eat_ready(sctx, services::GuardPolicy::standard(), pre_opts);
    if (pre.stopped || ctx.should_stop()) {
        res.outcome = EatOutcome::Stopped;
        res.message = "已手动停止补食";
        return res;
    }
    if (pre.capture_failed) {
        res.outcome = EatOutcome::CaptureFailed;
        res.message = pre.message;
        return res;
    }
    if (pre.overeat_dismissed) {
        res.outcome = EatOutcome::OvereatDismissed;
        res.overeat_cancelled = true;
        res.message = pre.message.empty() ? "进食前清理过饱确认弹窗" : pre.message;
        return res;
    }
    if (!pre.hud_ready) {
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
