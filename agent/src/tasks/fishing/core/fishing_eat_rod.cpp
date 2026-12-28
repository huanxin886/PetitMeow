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
    int consecutive_touch_failures = 0;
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
        const bool down_ok = ctx.touch->down(0, cast_pt.x, cast_pt.y);
        if (down_ok) {
            ctx.clock->sleep_s(0.08);
        }
        const bool up_ok = down_ok ? ctx.touch->up(0) : false;
        if (down_ok && !up_ok) {
            ++consecutive_touch_failures;
            detail::emit_warn(
                ctx, "[收竿异常] 收竿抬指失败（attempt=" + std::to_string(attempt + 1) + "/" +
                         std::to_string(capped_attempts) + " consecutive=" +
                         std::to_string(consecutive_touch_failures) + "），短退避后仅补抬不重按");
            ctx.clock->sleep_s(0.12);
            if (ctx.should_stop()) {
                (void)ctx.touch->up(0);
                return false;
            }
            // 先显式补抬已按下的触点 0，绝不直接进入下一拍 down 导致 50ms 双击打断收竿动画。
            const bool retry_up_ok = ctx.touch->up(0);
            if (!retry_up_ok) {
                ++consecutive_touch_failures;
                detail::emit_warn(
                    ctx, "[收竿异常] 补抬触点仍失败（attempt=" + std::to_string(attempt + 1) + "/" +
                             std::to_string(capped_attempts) + " consecutive=" +
                             std::to_string(consecutive_touch_failures) + "），提前中止收竿等待");
                break;
            }
            consecutive_touch_failures = 0;
            // 补抬成功说明本次单拍按压已闭环：若已恢复空闲 HUD 即刻返回，否则直接落入下方 2.25s 等待窗。
            if (auto cap = ctx.frames->capture(); cap.ok()) {
                const ImageView view = cap.value.view();
                if (is_idle_hud(ctx, view) ||
                    TemplateHudProbe::has_tool_wheel_cream_badge(view, *ctx.mapper)) {
                    return true;
                }
                if (!cap.value.empty()) {
                    last_cap = std::move(cap.value);
                }
            }
        } else if (!down_ok) {
            ++consecutive_touch_failures;
            detail::emit_warn(
                ctx, "[收竿异常] 触控注入失败（attempt=" + std::to_string(attempt + 1) + "/" +
                         std::to_string(capped_attempts) + " down_ok=0 up_ok=0 consecutive=" +
                         std::to_string(consecutive_touch_failures) + "），跳过 2.25s 盲等");
            // 连续 2 次触控注入失败（如虚拟屏窗口重建/失焦）立即中止，避免盲等 3 × 2.25s 拖垮取消收尾。
            if (consecutive_touch_failures >= 2 || attempt + 1 >= capped_attempts) {
                break;
            }
            ctx.clock->sleep_s(0.12);
            if (ctx.should_stop()) {
                return false;
            }
            if (auto cap = ctx.frames->capture(); cap.ok()) {
                const ImageView view = cap.value.view();
                if (is_idle_hud(ctx, view) ||
                    TemplateHudProbe::has_tool_wheel_cream_badge(view, *ctx.mapper)) {
                    return true;
                }
                if (!cap.value.empty()) {
                    last_cap = std::move(cap.value);
                }
            }
            continue;
        } else {
            consecutive_touch_failures = 0;
        }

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

namespace {

constexpr std::array<double, kPortableFoodGridCols> kPortableGridDxRight720 = {
    -397.0, -317.0, -237.0, -157.0,
};
constexpr std::array<double, kPortableFoodGridRows> kPortableGridDyTop720 = {
    115.0, 195.0, 275.0, 355.0, 435.0, 515.0,
};

bool sleep_interruptible_ctx(TaskContext& ctx, double dur_s) {
    if (dur_s <= 0.0 || ctx.clock == nullptr) {
        return !ctx.should_stop();
    }
    double remain = dur_s;
    while (remain > 0.0) {
        if (ctx.should_stop()) {
            return false;
        }
        const double step = std::min(remain, 0.05);
        ctx.clock->sleep_s(step);
        remain -= step;
    }
    return !ctx.should_stop();
}

bool close_bag_to_world(TaskContext& ctx, const FoodBagHit& initial_hit) {
    if (!initial_hit.is_any_bag_open()) {
        return true;
    }
    FoodBagHit cur = initial_hit;
    for (int attempt = 0; attempt < 3 && !ctx.should_stop(); ++attempt) {
        ctx.touch->release_all();
        if (attempt == 0) {
            const Point close_pt =
                (cur.close_pt.x > 0 || cur.close_pt.y > 0) ? cur.close_pt : ctx.mapper->point("close_button");
            (void)ctx.touch->click(close_pt.x, close_pt.y);
        } else if (attempt == 1) {
            // 移动端 1280x720 实测右上角 X 按钮精确中心 (1214, 34)。
            const Point exact_x = ctx.mapper->map_point({Anchor::TopRight, -66.0, 34.0});
            (void)ctx.touch->click(exact_x.x, exact_x.y);
        } else {
            (void)ctx.touch->click_key(common::kAndroidKeyBack);
        }
        const double deadline = ctx.clock->now_s() + 1.1;
        while (ctx.clock->now_s() < deadline && !ctx.should_stop()) {
            if (!sleep_interruptible_ctx(ctx, 0.15)) {
                return false;
            }
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) {
                return false;
            }
            cur = ctx.food->detect_food_bag_open(cap.value.view(), *ctx.mapper);
            if (!cur.is_any_bag_open()) {
                (void)sleep_interruptible_ctx(ctx, 0.25);
                return true;
            }
        }
    }
    return false;
}

} // namespace

Point portable_food_bag_cell_center(const CoordMapper& mapper, int col, int row) noexcept {
    const int c = std::clamp(col, 0, kPortableFoodGridCols - 1);
    const int r = std::clamp(row, 0, kPortableFoodGridRows - 1);
    return mapper.map_point({Anchor::TopRight, kPortableGridDxRight720[static_cast<std::size_t>(c)],
                             kPortableGridDyTop720[static_cast<std::size_t>(r)]});
}

bool is_portable_food_cell_occupied(const ImageView& frame, const CoordMapper& mapper, int col, int row) noexcept {
    if (frame.empty() || frame.channels() < 3 ||
        col < 0 || col >= kPortableFoodGridCols || row < 0 || row >= kPortableFoodGridRows) {
        return false;
    }
    const double s = std::max(0.25, mapper.scale());
    const Point center = portable_food_bag_cell_center(mapper, col, row);
    const int r_core = std::max(6, static_cast<int>(std::lround(18.0 * s)));
    const int r_ring_in = std::max(r_core + 2, static_cast<int>(std::lround(25.0 * s)));
    const int r_ring_out = std::max(r_ring_in + 2, static_cast<int>(std::lround(30.0 * s)));
    if (center.x - r_ring_out < 0 || center.x + r_ring_out >= frame.width() ||
        center.y - r_ring_out < 0 || center.y + r_ring_out >= frame.height()) {
        return false;
    }

    const int ch = frame.channels();
    const int step = std::max(1, static_cast<int>(std::lround(2.0 * s)));
    const int r_core_sq = r_core * r_core;
    const int r_in_sq = r_ring_in * r_ring_in;
    const int r_out_sq = r_ring_out * r_ring_out;

    // 先采样圆槽外环背景中值（无食物格为均匀米白 [203,225,229]，有食物格含图标/品质色环）。
    std::vector<int> ring_b, ring_g, ring_r;
    ring_b.reserve(96);
    ring_g.reserve(96);
    ring_r.reserve(96);
    for (int dy = -r_ring_out; dy <= r_ring_out; dy += step) {
        const std::uint8_t* rptr = frame.row(center.y + dy);
        for (int dx = -r_ring_out; dx <= r_ring_out; dx += step) {
            const int d2 = dx * dx + dy * dy;
            if (d2 < r_in_sq || d2 > r_out_sq) {
                continue;
            }
            const std::uint8_t* p = rptr + (center.x + dx) * ch;
            ring_b.push_back(p[0]);
            ring_g.push_back(p[1]);
            ring_r.push_back(p[2]);
        }
    }
    if (ring_b.empty()) {
        return false;
    }
    const std::size_t mid = ring_b.size() / 2;
    std::nth_element(ring_b.begin(), ring_b.begin() + static_cast<std::ptrdiff_t>(mid), ring_b.end());
    std::nth_element(ring_g.begin(), ring_g.begin() + static_cast<std::ptrdiff_t>(mid), ring_g.end());
    std::nth_element(ring_r.begin(), ring_r.begin() + static_cast<std::ptrdiff_t>(mid), ring_r.end());
    const int bg_b = ring_b[mid];
    const int bg_g = ring_g[mid];
    const int bg_r = ring_r[mid];

    double sum_b = 0.0, sum_g = 0.0, sum_r = 0.0;
    double sum_b2 = 0.0, sum_g2 = 0.0, sum_r2 = 0.0;
    int core_n = 0;
    int sat_n = 0;
    int local_diff_n = 0;
    for (int dy = -r_core; dy <= r_core; dy += step) {
        const std::uint8_t* rptr = frame.row(center.y + dy);
        for (int dx = -r_core; dx <= r_core; dx += step) {
            if (dx * dx + dy * dy > r_core_sq) {
                continue;
            }
            const std::uint8_t* p = rptr + (center.x + dx) * ch;
            const int bv = p[0], gv = p[1], rv = p[2];
            sum_b += bv;
            sum_g += gv;
            sum_r += rv;
            sum_b2 += static_cast<double>(bv * bv);
            sum_g2 += static_cast<double>(gv * gv);
            sum_r2 += static_cast<double>(rv * rv);
            ++core_n;
            const int l1_3 = std::abs(bv - bg_b) + std::abs(gv - bg_g) + std::abs(rv - bg_r);
            if (l1_3 > 48) {
                ++local_diff_n;
            }
            std::uint8_t hv = 0, sv = 0, vv = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], hv, sv, vv);
            if (sv > 45) {
                ++sat_n;
            }
        }
    }
    if (core_n < 16) {
        return false;
    }
    const double inv_n = 1.0 / static_cast<double>(core_n);
    auto ch_std = [inv_n](double s1, double s2) noexcept {
        const double m = s1 * inv_n;
        return std::sqrt(std::max(0.0, s2 * inv_n - m * m));
    };
    const double mean_std = (ch_std(sum_b, sum_b2) + ch_std(sum_g, sum_g2) + ch_std(sum_r, sum_r2)) / 3.0;
    const double sat_ratio = static_cast<double>(sat_n) * inv_n;
    const double local_diff_ratio = static_cast<double>(local_diff_n) * inv_n;
    // 实机无损统计：空槽 std=2.4..2.8、sat=0.000、local_diff=0.000；食物格 std=40..62、sat=0.58..1.00、local_diff=0.76..1.00。
    return mean_std >= 12.0 && (local_diff_ratio >= 0.15 || sat_ratio >= 0.12);
}

bool is_portable_food_cell_equipped(const ImageView& frame, const CoordMapper& mapper, int col, int row) noexcept {
    if (frame.empty() || frame.channels() < 3 ||
        col < 0 || col >= kPortableFoodGridCols || row < 0 || row >= kPortableFoodGridRows) {
        return false;
    }
    const double s = std::max(0.25, mapper.scale());
    const Point center = portable_food_bag_cell_center(mapper, col, row);
    const int x0 = std::max(0, center.x + static_cast<int>(std::lround(10.0 * s)));
    const int x1 = std::min(frame.width(), center.x + static_cast<int>(std::lround(34.0 * s)));
    const int y0 = std::max(0, center.y - static_cast<int>(std::lround(34.0 * s)));
    const int y1 = std::min(frame.height(), center.y - static_cast<int>(std::lround(10.0 * s)));
    if (x1 <= x0 + 4 || y1 <= y0 + 4) {
        return false;
    }
    const int ch = frame.channels();
    int total = 0;
    int yellow = 0;
    for (int y = y0; y < y1; ++y) {
        const std::uint8_t* rptr = frame.row(y);
        for (int x = x0; x < x1; ++x) {
            const std::uint8_t* p = rptr + x * ch;
            std::uint8_t hv = 0, sv = 0, vv = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], hv, sv, vv);
            ++total;
            if (hv >= 10 && hv <= 38 && sv >= 110 && vv >= 170) {
                ++yellow;
            }
        }
    }
    // 实机无损统计：未勾选右上角黄色占比 0.000..0.115，勾选后出现亮黄勾标 0.377。
    return total > 0 && (static_cast<double>(yellow) / static_cast<double>(total)) >= 0.24;
}

std::vector<Point> select_portable_food_cells_to_equip(const ImageView& frame,
                                                       const CoordMapper& mapper,
                                                       int max_equip) {
    std::vector<Point> out;
    const int limit = std::clamp(max_equip, 1, 3);
    if (frame.empty() || frame.channels() < 3) {
        return out;
    }
    std::vector<Point> candidates;
    candidates.reserve(static_cast<std::size_t>(kPortableFoodGridCols * kPortableFoodGridRows));
    for (int row = 0; row < kPortableFoodGridRows; ++row) {
        for (int col = 0; col < kPortableFoodGridCols; ++col) {
            if (is_portable_food_cell_occupied(frame, mapper, col, row) &&
                !is_portable_food_cell_equipped(frame, mapper, col, row)) {
                candidates.push_back(portable_food_bag_cell_center(mapper, col, row));
            }
        }
    }
    // 逆序选取：背包默认将紫色高稀有度料理排在前列、基础水果/普通食物排在末尾，优先消耗基础食物。
    for (auto it = candidates.rbegin(); it != candidates.rend() && static_cast<int>(out.size()) < limit; ++it) {
        out.push_back(*it);
    }
    return out;
}

bool try_refill_portable_food_bag(TaskContext& ctx, VirtualJoystick* stick, int max_equip) {
    if (ctx.frames == nullptr || ctx.touch == nullptr || ctx.clock == nullptr ||
        ctx.mapper == nullptr || ctx.food == nullptr || ctx.should_stop()) {
        return false;
    }
    // 硬安全护栏：未加载便携餐食包模板时无法可靠核验当前处于便携餐食包，严禁盲点背包网格。
    if (!ctx.food->has_food_bag_templates()) {
        return false;
    }
    if (stick != nullptr) {
        stick->release_all();
    } else {
        ctx.touch->release_all();
    }

    Image cur_frame;
    FoodBagHit cur_hit{};
    auto refresh_frame = [&]() -> bool {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            return false;
        }
        cur_frame = std::move(cap.value);
        cur_hit = ctx.food->detect_food_bag_open(cur_frame.view(), *ctx.mapper);
        return true;
    };
    if (!refresh_frame()) {
        return false;
    }

    // Step 1：若尚未打开任何背包，点击右上角背包图标 (1224, 52)；若停留在非消耗品页签则切回消耗品页签 (1214, 194)。
    if (!cur_hit.is_any_bag_open()) {
        detail::emit_info(ctx, "快捷食物槽为空，尝试自动打开背包 -> 便携餐食包补充食物……");
        const Point bag_btn = ctx.mapper->map_point({Anchor::TopRight, -56.0, 52.0});
        (void)ctx.touch->click(bag_btn.x, bag_btn.y);

        bool tried_consumables_tab = false;
        bool tried_eat_slot_fallback = false;
        const double open_start_s = ctx.clock->now_s();
        const double open_deadline_s = open_start_s + 2.4;
        while (ctx.clock->now_s() < open_deadline_s && !ctx.should_stop()) {
            if (!sleep_interruptible_ctx(ctx, 0.15) || !refresh_frame()) {
                return false;
            }
            if (cur_hit.is_any_bag_open()) {
                break;
            }
            const double waited_s = ctx.clock->now_s() - open_start_s;
            if (!tried_consumables_tab && waited_s >= 0.75) {
                tried_consumables_tab = true;
                const Point tab_pt = ctx.mapper->map_point({Anchor::TopRight, -66.0, 194.0});
                (void)ctx.touch->click(tab_pt.x, tab_pt.y);
            } else if (!tried_eat_slot_fallback && waited_s >= 1.50) {
                tried_eat_slot_fallback = true;
                const Point eat_pt = ctx.mapper->point("eat_button");
                (void)ctx.touch->click(eat_pt.x, eat_pt.y);
            }
        }
    }
    if (ctx.should_stop() || !cur_hit.is_any_bag_open()) {
        detail::emit_warn(ctx, "自动打开背包补食未能识别到背包界面，放弃本轮自动补槽");
        return false;
    }

    // Step 2：处于普通背包消耗品页时，点击左下「便携餐食包」入口 (68, 646)。
    if (cur_hit.is_regular_bag_entry()) {
        const Point entry_pt =
            (cur_hit.portable_entry_pt.x > 0 || cur_hit.portable_entry_pt.y > 0)
                ? cur_hit.portable_entry_pt
                : ctx.mapper->map_point({Anchor::BottomLeft, 68.0, -74.0});
        (void)ctx.touch->click(entry_pt.x, entry_pt.y);
        bool retried_entry = false;
        const double entry_start_s = ctx.clock->now_s();
        const double entry_deadline_s = entry_start_s + 1.8;
        while (ctx.clock->now_s() < entry_deadline_s && !ctx.should_stop()) {
            if (!sleep_interruptible_ctx(ctx, 0.15) || !refresh_frame()) {
                return false;
            }
            if (cur_hit.is_portable_food_bag()) {
                break;
            }
            if (!retried_entry && cur_hit.is_regular_bag_entry() &&
                (ctx.clock->now_s() - entry_start_s) >= 0.90) {
                retried_entry = true;
                (void)ctx.touch->click(entry_pt.x, entry_pt.y);
            }
        }
    }

    // Step 3：硬安全护栏——仅当明确处于便携餐食包（100% 食物过滤视图）时才点击装备食物。
    bool equipped_any = false;
    int clicked_count = 0;
    if (cur_hit.is_portable_food_bag() && !ctx.should_stop()) {
        // 等网格渲染稳定 0.15s 再扫描，防止过渡动画帧产生误判。
        if (!sleep_interruptible_ctx(ctx, 0.15) || !refresh_frame()) {
            return false;
        }
        if (cur_hit.is_portable_food_bag()) {
            const bool already_has_slot_food =
                (cur_hit.remove_score >= FoodVision::kFoodBagCcThreshold &&
                 cur_hit.remove_orange_ratio >= FoodVision::kFoodBagRemoveOrangeMinRatio);
            const std::vector<Point> picks =
                select_portable_food_cells_to_equip(cur_frame.view(), *ctx.mapper, max_equip);
            for (const Point& pt : picks) {
                if (ctx.should_stop()) {
                    break;
                }
                (void)ctx.touch->click(pt.x, pt.y);
                ++clicked_count;
                if (!sleep_interruptible_ctx(ctx, 0.30)) {
                    break;
                }
            }
            if (clicked_count > 0 && !ctx.should_stop() && refresh_frame()) {
                const bool has_remove_badge =
                    (cur_hit.remove_score >= 0.72 && cur_hit.remove_orange_ratio >= 0.18);
                bool any_equipped_check = false;
                for (int row = 0; row < kPortableFoodGridRows && !any_equipped_check; ++row) {
                    for (int col = 0; col < kPortableFoodGridCols; ++col) {
                        if (is_portable_food_cell_equipped(cur_frame.view(), *ctx.mapper, col, row)) {
                            any_equipped_check = true;
                            break;
                        }
                    }
                }
                equipped_any = has_remove_badge || any_equipped_check;
            } else if (already_has_slot_food) {
                equipped_any = true;
            }
        }
    }

    // Step 4：无论是否装备到食物，退出前必须干净关闭背包返回主世界，并重置误开背包退避计数。
    const bool closed_ok = close_bag_to_world(ctx, cur_hit);
    ctx.food->reset_bag_backoff();
    if (equipped_any && closed_ok) {
        detail::emit_info(ctx, "已自动从便携餐食包补充 " + std::to_string(std::max(1, clicked_count)) +
                                   " 格食物并关闭背包，即将继续自动进食");
        return true;
    }
    if (!equipped_any) {
        detail::emit_warn(ctx, "便携餐食包中未找到可装备食物，已关闭背包");
    } else if (!closed_ok) {
        detail::emit_warn(ctx, "便携餐食包补食后未能确认关闭返回主世界");
    }
    return false;
}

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
    if (ecfg.auto_refill_food_bag && !out_pre_blocked && er.outcome == EatOutcome::NoFoodConfigured &&
        !ctx.should_stop() && try_refill_portable_food_bag(ctx, nullptr, 3)) {
        out_pre_blocked = false;
        er = run_safe_eat_guarded(
            ctx, ecfg, /*force_attempt=*/true, pre_eat_timeout_s, pre_eat_settle_s, &out_pre_blocked);
        io_eat_attempts += er.attempts;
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
    ecfg.auto_refill_food_bag = cfg.auto_refill_food_bag;
    bool pre_blocked = false;
    AutoEatResult er = run_safe_eat_with_rod_retry(ctx, ecfg, effective_force, total_eat_attempts, pre_blocked);
    if (!pre_blocked && er.outcome == EatOutcome::NotNeeded && !effective_force && !ctx.should_stop()) {
        effective_force = true;
        er = run_safe_eat_with_rod_retry(ctx, ecfg, /*force_attempt=*/true, total_eat_attempts, pre_blocked);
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
