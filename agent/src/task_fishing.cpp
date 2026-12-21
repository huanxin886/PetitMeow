#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "task_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>

#include "petit/fish_tracker.hpp"
#include "petit/fishing_funnel.hpp"
#include "petit/fixed_fishing_helper.hpp"
#include "petit/json_lite.hpp"
#include "petit/network_recovery.hpp"
#include "petit/task_recovery.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"

namespace petit {

namespace {

double round_metric(double v, int digits) {
    if (!std::isfinite(v)) return 0.0;
    double scale = 1.0;
    for (int i = 0; i < digits; ++i) scale *= 10.0;
    const double r = std::round(v * scale) / scale;
    return (r == 0.0) ? 0.0 : r;
}

void emit_wait_bite_metric(TaskContext& ctx,
                           double gate_ms,
                           double gold_ratio,
                           double bite_cc,
                           double fps,
                           bool gate_triggered,
                           bool safety_refine) {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("task", "fixed_fishing");
    obj.set("phase", "wait_bite");
    obj.set("gate_ms", round_metric(gate_ms, 3));
    obj.set("gold_ratio", round_metric(gold_ratio, 4));
    obj.set("bite_cc", round_metric(bite_cc, 4));
    obj.set("fps", round_metric(fps, 1));
    obj.set("gate", gate_triggered);
    obj.set("safety", safety_refine);
    ctx.emit_log(std::string("@@PETIT:METRIC@@ ") + obj.dump());
}

void emit_reel_metric(TaskContext& ctx,
                      bool locked,
                      int roi_px,
                      bool has_red,
                      double fps) {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("task", "fixed_fishing");
    obj.set("phase", "reel");
    obj.set("locked", locked);
    obj.set("roi_px", roi_px);
    obj.set("red", has_red);
    obj.set("fps", round_metric(fps, 1));
    ctx.emit_log(std::string("@@PETIT:METRIC@@ ") + obj.dump());
}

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

void ensure_rod_equipped(TaskContext& ctx, const ImageView& frame) {
    if (ctx.hud_probe == nullptr || ctx.mapper == nullptr || ctx.touch == nullptr || ctx.clock == nullptr) {
        return;
    }
    if (ctx.hud_probe->is_rod_equipped(frame, *ctx.mapper)) {
        return;
    }
    if (ctx.frames == nullptr) {
        detail::emit_warn(ctx, "无法抓帧校验右侧工具栏展开状态，跳过点击钓竿以防误触「星湾」");
        return;
    }
    // 防抖复核：钓获/收竿动画恢复空闲 HUD 期间，单帧 is_rod_equipped 可能短暂误判为未持竿；
    // 连续 2 次短间隔复核仍未持竿时才展开工具栏，避免在已持钓竿（✓）时误开工具栏空耗 4~5s。
    Image debounced_frame;
    for (const double delay_s : {0.16, 0.20}) {
        if (ctx.should_stop()) return;
        ctx.clock->sleep_s(delay_s);
        if (ctx.should_stop()) return;
        if (auto rc = ctx.frames->capture(); rc.ok() && !rc.value.empty()) {
            if (ctx.hud_probe->is_rod_equipped(rc.value.view(), *ctx.mapper)) {
                return;
            }
            debounced_frame = std::move(rc.value);
        }
    }
    const ImageView base_view = !debounced_frame.empty() ? debounced_frame.view() : frame;

    // 实机风险护栏：移动端短点 (1165,360) 仅触发空手交互，必须长按 ~0.65s 才能展开右侧微弧工具栏；
    // 未展开工具栏时盲点 wheel_rod (1038,63) 会误触右上角「星湾」(1032..1088, 11..92)。
    // 仅当右侧工具胶囊区 (960,40,150,220) 帧差 >= 18.0（实测展开 63~131，未展开≈0）或 OCR 识出钓竿时才点击。
    constexpr double kExpandDiffThreshold = 18.0;
    constexpr int kMaxAttempts = 2;
    const Point wheel = ctx.mapper->point("tool_wheel");
    const Rect panel_roi = ctx.mapper->map_roi({Anchor::TopRight, -320.0, 40.0, 150.0, 220.0});
    const Rect bar_roi = ctx.mapper->map_roi({Anchor::TopRight, -400.0, 10.0, 310.0, 630.0});

    Image before_gray = to_gray8(base_view.subview(panel_roi));
    detail::emit_info(ctx, "当前未手持钓竿，正在长按右侧工具钮展开工具栏切换「钓竿」……");

    for (int attempt = 1; attempt <= kMaxAttempts; ++attempt) {
        if (ctx.should_stop()) return;
        if (attempt > 1) {
            if (auto bc = ctx.frames->capture(); bc.ok()) {
                if (ctx.hud_probe->is_rod_equipped(bc.value.view(), *ctx.mapper)) return;
                before_gray = to_gray8(bc.value.view().subview(panel_roi));
            }
        }
        (void)detail::hold_click_action(ctx, wheel, 0.65);
        ctx.clock->sleep_s(0.45);
        if (ctx.should_stop()) return;

        auto wc = ctx.frames->capture();
        if (!wc.ok()) {
            detail::emit_warn(ctx, "打开工具栏后截屏失败，放弃点击以防误触「星湾」");
            return;
        }
        const ImageView wv = wc.value.view();
        if (ctx.hud_probe->is_rod_equipped(wv, *ctx.mapper)) {
            return;
        }

        Point rod = ctx.mapper->point("wheel_rod");
        bool ocr_found = false;
        if (ctx.ocr != nullptr) {
            if (auto hit = detail::find_ocr_roi(ctx, wv, bar_roi, {"钓竿", "鱼竿"}); hit.has_value()) {
                rod = hit->box.center();
                ocr_found = true;
            }
        }

        const Image after_gray = to_gray8(wv.subview(panel_roi));
        double diff = 0.0;
        if (!before_gray.empty() && before_gray.width() == after_gray.width() &&
            before_gray.height() == after_gray.height()) {
            diff = mean_absdiff_gray(before_gray.view(), after_gray.view());
        }

        if (ocr_found || diff >= kExpandDiffThreshold) {
            detail::emit_info(ctx, ocr_found
                                       ? "OCR 已识别工具栏「钓竿」，点击切换"
                                       : ("已确认工具栏展开（帧差=" +
                                          std::to_string(static_cast<int>(std::lround(diff))) +
                                          "），点击回退坐标切换「钓竿」"));
            (void)ctx.touch->click(rod.x, rod.y);
            ctx.clock->sleep_s(0.75);
            return;
        }

        detail::emit_warn(ctx, "第 " + std::to_string(attempt) + "/" + std::to_string(kMaxAttempts) +
                                   " 次未确认右侧工具栏展开（帧差=" +
                                   std::to_string(static_cast<int>(std::lround(diff))) +
                                   " < 18，且未识出钓竿），拒绝盲点以防误触「星湾」");
        before_gray = after_gray;
    }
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
        // （配合 0.10s 早退轮询），确保一拍收竿稳定命中空闲态，杜绝 1.55s 提前超时触发第 2 次误复抛入水（6.3s -> ~2.5s）。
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

} // namespace

namespace detail {
void ensure_rod_equipped(TaskContext& ctx, const ImageView& frame) {
    ::petit::ensure_rod_equipped(ctx, frame);
}

// 举着钓竿时角色不能移动，巡海/走路前必须切回空手。
// 与 ensure_rod_equipped 走同一条工具栏路径，只是目标状态相反；返回是否已脱手。
bool stow_rod_if_equipped(TaskContext& ctx, const ImageView& frame) {
    if (ctx.hud_probe == nullptr || ctx.mapper == nullptr || ctx.touch == nullptr ||
        ctx.clock == nullptr || ctx.frames == nullptr) {
        return false;
    }
    ImageView cur = frame;
    if (cur.empty()) return false;
    if (!ctx.hud_probe->is_rod_equipped(cur, *ctx.mapper)) return true;

    constexpr double kExpandDiffThreshold = 18.0;
    const Point wheel = ctx.mapper->point("tool_wheel");
    const Rect panel_roi = ctx.mapper->map_roi({Anchor::TopRight, -320.0, 40.0, 150.0, 220.0});
    const Rect bar_roi = ctx.mapper->map_roi({Anchor::TopRight, -400.0, 10.0, 310.0, 630.0});
    Image before_gray = to_gray8(cur.subview(panel_roi));

    for (int attempt = 0; attempt < 2; ++attempt) {
        if (ctx.should_stop()) return false;
        if (attempt > 0) {
            if (auto bc = ctx.frames->capture(); bc.ok() && !bc.value.empty()) {
                if (!ctx.hud_probe->is_rod_equipped(bc.value.view(), *ctx.mapper)) return true;
                before_gray = to_gray8(bc.value.view().subview(panel_roi));
            }
        }
        (void)detail::hold_click_action(ctx, wheel, 0.65);
        ctx.clock->sleep_s(0.45);
        if (ctx.should_stop()) return false;
        auto wc = ctx.frames->capture();
        if (!wc.ok() || wc.value.empty()) return false;
        const ImageView wv = wc.value.view();
        if (!ctx.hud_probe->is_rod_equipped(wv, *ctx.mapper)) return true;

        Point rod = ctx.mapper->point("wheel_rod");
        bool ocr_found = false;
        if (ctx.ocr != nullptr) {
            if (auto hit = detail::find_ocr_roi(ctx, wv, bar_roi, {"钓竿", "鱼竿"}); hit.has_value()) {
                rod = hit->box.center();
                ocr_found = true;
            }
        }
        const Image after_gray = to_gray8(wv.subview(panel_roi));
        double diff = 0.0;
        if (!before_gray.empty() && before_gray.width() == after_gray.width() &&
            before_gray.height() == after_gray.height()) {
            diff = mean_absdiff_gray(before_gray.view(), after_gray.view());
        }
        if (!ocr_found && diff < kExpandDiffThreshold) {
            detail::emit_warn(ctx, "收竿时未确认右侧工具栏展开（帧差<18 且无钓竿文本），拒绝盲点以防误触「星湾」");
            before_gray = after_gray;
            continue;
        }

        // 工具栏已展开时再点一次钓竿槽位就会切回空手。
        (void)ctx.touch->click(rod.x, rod.y);
        ctx.clock->sleep_s(0.35);
        if (ctx.should_stop()) return false;
        auto after = ctx.frames->capture();
        if (after.ok() && !after.value.empty() &&
            !ctx.hud_probe->is_rod_equipped(after.value.view(), *ctx.mapper)) {
            return true;
        }
    }
    return false;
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
    if (is_map_overlay_frame(frame)) {
        return false;
    }
    if (detect_incoming_call_popup(frame, *ctx.mapper).has_value()) {
        return false;
    }
    if (detect_friend_summary_popup(frame, *ctx.mapper).has_value()) {
        return false;
    }
    const bool has_hud_probe = (ctx.hud_probe != nullptr);
    const bool idle_hud = has_hud_probe && ctx.hud_probe->is_idle_hud(frame, *ctx.mapper);
    if (require_idle_hud && has_hud_probe && !idle_hud) {
        return false;
    }
    if (ctx.dialogue != nullptr && ctx.dialogue->detect(frame, *ctx.mapper).has_value()) {
        return false;
    }
    if (DialogueDetector::has_cream_bubble_body(frame, *ctx.mapper)) {
        // 晴天亮沙滩/浅色地面易在底部气泡区触发纯色暖奶油误报；
        // 当主世界空闲持竿 HUD 或橙色 0 体力锚点明确可见且无对话选项胶囊时，不视为真实对话气泡。
        const bool has_pills = !DialogueDetector::find_choice_pills(frame, *ctx.mapper).empty();
        const bool main_world_hud_visible =
            idle_hud ||
            (has_hud_probe && ctx.hud_probe->is_rod_equipped(frame, *ctx.mapper)) ||
            (ctx.food != nullptr &&
             ctx.food->recheck_hunger_zero(frame, *ctx.mapper) >= FoodVision::kZeroMaskCcThreshold);
        if (!main_world_hud_visible || has_pills) {
            return false;
        }
    }
    if (BiteDetector::detect_cast_button_gold_ring(frame, *ctx.mapper)) {
        return false;
    }
    if (ctx.bite != nullptr && ctx.bite->detect(frame, *ctx.mapper).has_value()) {
        return false;
    }
    return true;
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
        (void)retract_cast_and_wait(ctx);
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

    const double pre_wait_start = ctx.clock->now_s();
    const double deadline = pre_wait_start + std::max(0.0, pre_eat_timeout_s);
    const double poll_step = std::clamp(cfg.poll_interval_s, 0.10, 0.20);
    bool hud_ready = false;
    int pre_bag_close_attempts = 0;
    double last_pre_bag_close_t = -1e9;
    Image last_frame;

    while (!ctx.should_stop()) {
        auto cap = ctx.frames->capture();
        if (!cap.ok()) {
            res.outcome = EatOutcome::CaptureFailed;
            res.message = cap.error;
            return res;
        }
        last_frame = std::move(cap.value);
        const ImageView fv = last_frame.view();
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
                last_frame = std::move(rechk.value);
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
                    const bool back_sent = ctx.touch->click_key(4);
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
        detail::EatFailureDiagContext diag{};
        diag.trigger_source = force_attempt ? "强制补食" : "体力归零/力气不足";
        diag.active_contacts = ctx.touch->active_count();
        diag.pre_wait_s = std::max(0.0, ctx.clock->now_s() - pre_wait_start);
        if (!last_frame.empty()) {
            const ImageView fv = last_frame.view();
            if (const auto cue = blocking_popup_cue(fv, *ctx.mapper); cue.has_value()) {
                diag.popup_cue = std::string(*cue);
            }
            diag.map_overlay = is_map_overlay_frame(fv);
            diag.food_bag_open = ctx.food->detect_food_bag_open(fv, *ctx.mapper).is_any_bag_open();
            diag.dialogue_active =
                (ctx.dialogue != nullptr && ctx.dialogue->detect(fv, *ctx.mapper).has_value()) ||
                DialogueDetector::has_cream_bubble_body(fv, *ctx.mapper);
            diag.cast_active =
                BiteDetector::detect_cast_button_gold_ring(fv, *ctx.mapper) ||
                (ctx.bite != nullptr && ctx.bite->detect(fv, *ctx.mapper).has_value());
            diag.has_hud_probe = (ctx.hud_probe != nullptr);
            diag.hud_idle = diag.has_hud_probe && ctx.hud_probe->is_idle_hud(fv, *ctx.mapper);
            const FoodStatus st_now = ctx.food->inspect(fv, *ctx.mapper);
            diag.slot_visible =
                st_now.food_slot_visible || ctx.food->is_quick_food_slot_visible(fv, *ctx.mapper);
            diag.hunger_zero =
                st_now.hunger_zero ||
                (ctx.food->recheck_hunger_zero(fv, *ctx.mapper) >= FoodVision::kZeroMaskCcThreshold);
            if (st_now.low_stamina_toast) {
                diag.trigger_source = "力气不足提示";
            } else if (diag.hunger_zero) {
                diag.trigger_source = "体力归零";
            }
            if (diag.slot_visible) {
                diag.food_configured =
                    ctx.food->has_empty_template()
                        ? (ctx.food->match_empty_slot(fv, *ctx.mapper) < FoodVision::kEmptySlotGrayCcThreshold)
                        : st_now.food_configured;
            }
        }
        res.outcome = EatOutcome::NotNeeded;
        res.stop_reason_code = detail::eat_stop_reason_code(detail::EatStopReason::PreWaitTimeout);
        res.message = "进食前等待空闲主界面超时（" +
                      detail::format_eat_failure_summary(diag, "跳过补食") + "）";
        detail::emit_warn(ctx, res.message);
        return res;
    }
    return run_auto_eat(ctx, cfg, force_attempt);
}

// 零 OCR 极速评分左侧渔获弹窗帧（<0.1ms）：捕获收线末段仅存 ~0.9s 的左侧白字暗底鱼获浮条。
double score_catch_toast_frame(const ImageView& fv, const CoordMapper& mapper) {
    if (fv.empty() || fv.channels() < 3) return 0.0;
    const Rect r = mapper.roi("catch_toast");
    if (r.w < 24 || r.h < 16) return 0.0;
    const int x0 = std::clamp(r.x, 0, fv.width() - 1);
    const int y0 = std::clamp(r.y, 0, fv.height() - 1);
    const int x1 = std::clamp(r.right(), x0 + 1, fv.width());
    const int y1 = std::clamp(r.bottom(), y0 + 1, fv.height());
    int white_px = 0;
    int left_white_px = 0;
    int dark_px = 0;
    int total = 0;
    const int left_cut = x0 + std::max(1, (x1 - x0) / 2);
    for (int y = y0; y < y1; y += 2) {
        const std::uint8_t* row = fv.ptr(0, y);
        for (int x = x0; x < x1; x += 2) {
            const int b = row[x * 3 + 0];
            const int g = row[x * 3 + 1];
            const int rr = row[x * 3 + 2];
            const int mx = std::max({b, g, rr});
            const int mn = std::min({b, g, rr});
            const int sat = (mx > 0) ? ((mx - mn) * 255 / mx) : 0;
            ++total;
            if (mx >= 200 && sat <= 65) {
                ++white_px;
                if (x < left_cut) ++left_white_px;
            } else if (mx <= 120) {
                ++dark_px;
            }
        }
    }
    if (total <= 0) return 0.0;
    const double white_ratio = static_cast<double>(white_px) / static_cast<double>(total);
    const double dark_ratio = static_cast<double>(dark_px) / static_cast<double>(total);
    if (white_px < 10 || left_white_px < 5 || white_ratio > 0.48 || dark_ratio < 0.10) {
        return 0.0;
    }
    return static_cast<double>(std::min(white_px, 240)) * (1.0 + dark_ratio);
}

inline bool is_toast_white_bgr(const std::uint8_t* p) noexcept {
    const int b = p[0], g = p[1], r = p[2];
    const int mx = std::max({b, g, r});
    if (mx < 200) return false;
    const int mn = std::min({b, g, r});
    return (mx - mn) * 255 <= 65 * mx;
}

struct CatchToastDiffStats {
    double mean_l1 = 0.0;
    int white_xor_px = 0;
    double white_xor_ratio = 0.0;
};

// 计算两张同尺寸 catch_toast 裁剪图的通道均值 L1 差异与白字掩膜空间异或比例，
// 既能排除静态常驻备忘录（白字坐标重合 XOR≈0），也能避免备忘录 white_px 触顶 240 钳位时屏蔽新弹出鱼获条。
CatchToastDiffStats compare_catch_toast_crops(const ImageView& cur, const ImageView& base) {
    CatchToastDiffStats out{};
    if (cur.empty() || base.empty() || cur.width() != base.width() || cur.height() != base.height() ||
        cur.channels() < 3 || base.channels() < 3) {
        return out;
    }
    std::int64_t l1_sum = 0;
    std::int64_t l1_cnt = 0;
    int cur_white = 0;
    int base_white = 0;
    int xor_white = 0;
    for (int y = 0; y < cur.height(); y += 2) {
        const std::uint8_t* ra = cur.row(y);
        const std::uint8_t* rb = base.row(y);
        for (int x = 0; x < cur.width(); x += 2) {
            const std::uint8_t* pa = ra + static_cast<std::size_t>(x) * static_cast<std::size_t>(cur.channels());
            const std::uint8_t* pb = rb + static_cast<std::size_t>(x) * static_cast<std::size_t>(base.channels());
            l1_sum += std::abs(static_cast<int>(pa[0]) - static_cast<int>(pb[0])) +
                      std::abs(static_cast<int>(pa[1]) - static_cast<int>(pb[1])) +
                      std::abs(static_cast<int>(pa[2]) - static_cast<int>(pb[2]));
            l1_cnt += 3;
            const bool wa = is_toast_white_bgr(pa);
            const bool wb = is_toast_white_bgr(pb);
            if (wa) ++cur_white;
            if (wb) ++base_white;
            if (wa != wb) ++xor_white;
        }
    }
    if (l1_cnt > 0) {
        out.mean_l1 = static_cast<double>(l1_sum) / static_cast<double>(l1_cnt);
    }
    out.white_xor_px = xor_white;
    const int white_denom = cur_white + base_white;
    if (white_denom > 0) {
        out.white_xor_ratio = static_cast<double>(xor_white) / static_cast<double>(white_denom);
    }
    return out;
}

bool is_new_catch_toast_pop_in(double cur_score,
                               const ImageView& cur_crop,
                               double base_score,
                               const ImageView& base_crop) {
    if (cur_score <= 0.0) {
        return false;
    }
    if (base_score <= 0.0) {
        return true;
    }
    if (base_crop.empty()) {
        return cur_score >= base_score + 15.0;
    }
    const CatchToastDiffStats diff = compare_catch_toast_crops(cur_crop, base_crop);
    if (diff.mean_l1 < 12.0) {
        return false;
    }
    if (cur_score >= base_score + 15.0) {
        return true;
    }
    // 兼容左栏常驻备忘录已触发 white_px >= 240 钳位导致分值增量被压扁的场景：
    // 若白字像素空间分布显著重构（XOR>=12 且占比>=0.22），仍判定为新弹出鱼获条。
    return diff.white_xor_px >= 12 && diff.white_xor_ratio >= 0.22;
}

bool has_explicit_catch_verb_texts(const std::vector<std::string>& texts) {
    if (texts.empty() || is_line_snap_texts(texts)) {
        return false;
    }
    // 10c C2：通用动词「获得」不再单独放行无鱼名渔获结算（防「获得经验/获得物品」误计），
    // 带真实鱼名的「获得 虹鳟鱼 x1」仍由 extract_catch_info 产出 fish_name 走快速放行。
    for (const auto& t : texts) {
        if (t.find("钓到") != std::string::npos || t.find("钓上") != std::string::npos ||
            t.find("捕获") != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool is_non_choice_dialogue(const DialogueDetector* dlg,
                            const ImageView& frame,
                            const CoordMapper& mapper) {
    if (dlg == nullptr || frame.empty()) {
        return false;
    }
    const auto hit = dlg->detect(frame, mapper);
    // 10c C1：普通选项气泡（DialogueKind::Choice）绝不视为新图鉴渔获对话。
    return hit.has_value() && hit->kind != DialogueKind::Choice;
}

bool has_new_catch_dialogue_evidence(const std::vector<std::string>& texts) {
    if (texts.empty() || is_line_snap_texts(texts)) {
        return false;
    }
    for (const auto& t : texts) {
        if (t.find("钓到") != std::string::npos || t.find("钓上") != std::string::npos ||
            t.find("捕获") != std::string::npos || t.find("新图鉴") != std::string::npos ||
            t.find("图鉴") != std::string::npos || t.find("新纪录") != std::string::npos ||
            t.find("新记录") != std::string::npos || t.find("焕彩") != std::string::npos ||
            t.find("少见的") != std::string::npos || t.find("第一次") != std::string::npos) {
            return true;
        }
    }
    return false;
}

// 零 OCR 极速识别右下角钓鱼主按钮状态（<0.15ms），支持早/白/昏/夜全时段基线差分：
// 1) 普通钓鱼：咬钩点击后保持俯视角+鱼竿图标，按钮周围持续出现亮黄色波动环 (spool_core < 0.34)，需高频连点；
//    若提供咬钩前平静帧 calm_baseline，则要求相对背景有真实正向黄度增量，彻底抑制黄昏橙金/白天暖木静态背景误触发，
//    同时对暗夜低亮度黄波放宽 V>=175（需强 ΔR>=48, ΔG>=36, Δ(R-B)>=40）保证暗夜不漏检；
// 2) 需要拉线的钓鱼：点击起竿后切换为白色圆形渔轮摇柄图标且无黄色波动 (white_ratio >= 0.042, spool_core >= 0.34)，需常按拉线+红线延迟放拉。
ReelButtonVisual inspect_reel_button_visual(const ImageView& fv,
                                            const CoordMapper& mapper,
                                            const ImageView& calm_baseline) {
    ReelButtonVisual out{};
    if (fv.empty() || fv.channels() < 3 || fv.width() < 320 || fv.height() < 240) {
        return out;
    }
    const double s = std::max(0.25, mapper.scale());
    const int fw = fv.width();
    const int fh = fv.height();
    const bool has_baseline = !calm_baseline.empty() && calm_baseline.channels() >= 3 &&
                              calm_baseline.width() == fw && calm_baseline.height() == fh;
    const int x0 = std::clamp(static_cast<int>(std::lround(fw - 245.0 * s)), 0, fw - 1);
    const int x1 = std::clamp(static_cast<int>(std::lround(fw - 45.0 * s)), x0 + 1, fw);
    const int y0 = std::clamp(static_cast<int>(std::lround(fh - 275.0 * s)), 0, fh - 1);
    const int y1 = std::clamp(static_cast<int>(std::lround(fh - 75.0 * s)), y0 + 1, fh);
    const int step = std::max(1, static_cast<int>(std::lround(2.0 * s)));

    int total = 0;
    int yellow_cnt = 0;
    int yellow_quad_cnt[4] = {0, 0, 0, 0};
    const int roi_cx = (x0 + x1) / 2;
    const int roi_cy = (y0 + y1) / 2;
    std::vector<int> wx;
    std::vector<int> wy;
    wx.reserve(256);
    wy.reserve(256);

    for (int y = y0; y < y1; y += step) {
        const std::uint8_t* row = fv.ptr(0, y);
        const std::uint8_t* brow = has_baseline ? calm_baseline.ptr(0, y) : nullptr;
        for (int x = x0; x < x1; x += step) {
            const int b = row[x * 3 + 0];
            const int g = row[x * 3 + 1];
            const int r = row[x * 3 + 2];
            ++total;
            bool is_yellow_px = false;
            if (has_baseline) {
                const int bb = brow[x * 3 + 0];
                const int bg = brow[x * 3 + 1];
                const int br = brow[x * 3 + 2];
                const int dr = r - br;
                const int dg = g - bg;
                const int db = b - bb;
                const int l1_diff = std::abs(dr) + std::abs(dg) + std::abs(db);
                // 过滤黄昏/白天/早晨静态橙黄背景像素，仅放行相对平静基线显著变暖/变亮的动态黄波
                const bool has_warm_delta = (dr >= 22 && dg >= 16) || (l1_diff >= 45 && dr >= 15);
                if (has_warm_delta) {
                    const bool bright_day_cand = (r >= 215 && g >= 185 && (r - b) >= 105 && (g - b) >= 75);
                    const bool dark_night_cand =
                        (r >= 180 && g >= 150 && (r - b) >= 85 && (g - b) >= 55 &&
                         dr >= 48 && dg >= 36 && (dr - db) >= 40);
                    if (bright_day_cand || dark_night_cand) {
                        std::uint8_t hh = 0, ss = 0, vv = 0;
                        bgr_to_hsv_pixel(static_cast<std::uint8_t>(b),
                                         static_cast<std::uint8_t>(g),
                                         static_cast<std::uint8_t>(r), hh, ss, vv);
                        if ((bright_day_cand && hh >= 21 && hh <= 34 && ss >= 135 && vv >= 210) ||
                            (dark_night_cand && hh >= 19 && hh <= 36 && ss >= 115 && vv >= 175)) {
                            is_yellow_px = true;
                        }
                    }
                }
            } else if (r >= 215 && g >= 185 && (r - b) >= 105 && (g - b) >= 75) {
                std::uint8_t hh = 0, ss = 0, vv = 0;
                bgr_to_hsv_pixel(static_cast<std::uint8_t>(b),
                                 static_cast<std::uint8_t>(g),
                                 static_cast<std::uint8_t>(r), hh, ss, vv);
                if (hh >= 21 && hh <= 34 && ss >= 135 && vv >= 210) {
                    is_yellow_px = true;
                }
            }
            if (is_yellow_px) {
                ++yellow_cnt;
                const int q = (y >= roi_cy ? 2 : 0) + (x >= roi_cx ? 1 : 0);
                ++yellow_quad_cnt[q];
            }
            if (r >= 190 && g >= 190 && b >= 180) {
                const int mx = std::max({b, g, r});
                const int mn = std::min({b, g, r});
                if (mx >= 195 && (mx - mn) * 255 <= 52 * mx) {
                    wx.push_back(x);
                    wy.push_back(y);
                }
            }
        }
    }
    if (total <= 0) {
        return out;
    }
    out.bright_yellow_ratio = static_cast<double>(yellow_cnt) / static_cast<double>(total);
    out.white_ratio = static_cast<double>(wx.size()) / static_cast<double>(total);

    if (out.white_ratio >= 0.042 && wx.size() >= 12) {
        auto mid_x = wx.begin() + static_cast<std::ptrdiff_t>(wx.size() / 2);
        auto mid_y = wy.begin() + static_cast<std::ptrdiff_t>(wy.size() / 2);
        std::nth_element(wx.begin(), mid_x, wx.end());
        std::nth_element(wy.begin(), mid_y, wy.end());
        const int wcx = *mid_x;
        const int wcy = *mid_y;
        const int rad = std::max(4, static_cast<int>(std::lround(19.0 * s)));
        const int cx0 = std::max(x0, wcx - rad);
        const int cx1 = std::min(x1, wcx + rad + 1);
        const int cy0 = std::max(y0, wcy - rad);
        const int cy1 = std::min(y1, wcy + rad + 1);
        int core_total = 0;
        int core_white = 0;
        for (int y = cy0; y < cy1; y += step) {
            const std::uint8_t* row = fv.ptr(0, y);
            for (int x = cx0; x < cx1; x += step) {
                const int b = row[x * 3 + 0];
                const int g = row[x * 3 + 1];
                const int r = row[x * 3 + 2];
                ++core_total;
                if (r >= 190 && g >= 190 && b >= 180) {
                    const int mx = std::max({b, g, r});
                    const int mn = std::min({b, g, r});
                    if (mx >= 195 && (mx - mn) * 255 <= 52 * mx) {
                        ++core_white;
                    }
                }
            }
        }
        if (core_total > 0) {
            out.spool_core_fill = static_cast<double>(core_white) / static_cast<double>(core_total);
        }
    }

    int yellow_quads = 0;
    const int min_quad_px = std::max(3, total / 250);
    for (int q = 0; q < 4; ++q) {
        if (yellow_quad_cnt[q] >= min_quad_px) {
            ++yellow_quads;
        }
    }
    out.has_reel_spool = (out.white_ratio >= 0.042 && out.spool_core_fill >= 0.34);
    out.has_yellow_ripple =
        !out.has_reel_spool && (out.bright_yellow_ratio >= 0.025) && (yellow_quads >= 3);
    return out;
}

ReelResult run_reel_loop(TaskContext& ctx,
                         const FixedFishingConfig& cfg,
                         IlluminantCache& illum_cache,
                         const ImageView& calm_button_baseline) {
    ReelResult res{};
    if (ctx.frames == nullptr || ctx.touch == nullptr || ctx.clock == nullptr || ctx.mapper == nullptr) {
        res.outcome = ReelOutcome::CaptureFailed;
        return res;
    }

    const Point cast_pt = ctx.mapper->point("cast_button");
    const double start_s = ctx.clock->now_s();
    RedLinePulser pulser(ctx.touch->capability());
    RoundLineLock line_lock(ctx.mapper->roi("red_line"), ctx.mapper->scale());
    ReelBackgroundModel bg_model(ctx.mapper->roi("red_line"), ctx.mapper->scale());

    bool holding = false;
    auto ensure_hold = [&]() {
        if (!holding) {
            if (ctx.touch->down(0, cast_pt.x, cast_pt.y)) {
                holding = true;
            }
        }
    };
    auto ensure_release = [&]() {
        if (holding || ctx.touch->is_pressed(0)) {
            (void)ctx.touch->up(0);
            holding = false;
        }
    };

    const CastStrategyProfile cast_prof = resolve_cast_strategy_profile(cfg.cast_strategy);
    if (cast_prof.reel_immediate_hold_on_bite) {
        // v034_classic / center_recheck / flick_cast：咬钩瞬间即刻长按起竿，消除 60ms+55ms 短点松手空窗。
        ensure_hold();
    } else {
        // mobile_refined：咬钩后先执行一次起竿短点，让客户端切换出「普通鱼黄色波动」或「拉线鱼白色渔轮」。
        ensure_hold();
        ctx.clock->sleep_s(0.060);
        ensure_release();
        ctx.clock->sleep_s(0.055);
    }

    bool ordinary_ripple_mode = false;
    bool line_pull_confirmed = false;
    bool logged_ordinary_mode = false;
    bool logged_pull_mode = false;
    [[maybe_unused]] double reel_cap_ms_sum = 0.0;
    [[maybe_unused]] int reel_frames = 0;
    [[maybe_unused]] auto reel_outcome_str = [](ReelOutcome oc) noexcept -> const char* {
        switch (oc) {
        case ReelOutcome::Caught: return "caught";
        case ReelOutcome::NewCatch: return "new_catch";
        case ReelOutcome::Timeout: return "timeout";
        case ReelOutcome::Stopped: return "stopped";
        case ReelOutcome::CaptureFailed: return "capture_failed";
        }
        return "unknown";
    };
    struct ReelTelemGuard {
        std::function<void()> on_exit;
        ~ReelTelemGuard() noexcept {
            if (on_exit) {
                try { on_exit(); } catch (...) {}
            }
        }
    } reel_telem_guard{[&]() {
        [[maybe_unused]] const double total_ms = std::max(0.0, (ctx.clock->now_s() - start_s) * 1000.0);
        PETIT_DBG_LOG(
            ctx,
            "[TELEM][REEL] algo=" + std::string(active_fishing_algo()) +
                " outcome=" + std::string(reel_outcome_str(res.outcome)) +
                " total_ms=" + std::to_string(static_cast<int>(std::lround(total_ms))) +
                " cap_ms=" + std::to_string(static_cast<int>(std::lround(reel_cap_ms_sum))) +
                " frames=" + std::to_string(reel_frames) +
                " mode=" + std::string(line_pull_confirmed ? "pull" : (ordinary_ripple_mode ? "tap" : "init")) +
                " red_ev=" + std::to_string(res.red_events) +
                " taps=" + std::to_string(res.pulse_taps));
    }};
    double last_yellow_ripple_t = start_s;
    int idle_streak = 0;
    double last_reel_metric_t = start_s;
    double last_popup_check_t = start_s;
    double last_bg_red_sample_t = start_s - 1.0;
    std::vector<Segment> bg_pending_segments;
    bg_pending_segments.reserve(6);
    std::vector<Segment> bg_ignore_segments;
    bg_ignore_segments.reserve(6);
    const int full_red_roi_px = ctx.mapper->roi("red_line").area();
    struct ToastCand {
        double score = 0.0;
        double t_s = 0.0;
        CatchToastFrame frame;
    };
    constexpr double kToastWindowS = 6.0;      // 长拉锯期仅保留最近 6s 候选帧，防前期浪花噪点占死 3 槽
    constexpr double kToastFreshCutoffS = 4.0; // 若 3 槽均老于 4s，仍附加末段 recent_reel_frames 兜底
    std::vector<ToastCand> toast_buf;
    toast_buf.reserve(4);
    std::vector<std::pair<double, CatchToastFrame>> recent_reel_frames;
    recent_reel_frames.reserve(6);
    double best_toast_full_score = 0.0;
    double best_toast_full_t_s = -1e9;
    Image best_toast_full_frame;
    const bool track_catch_toasts = cfg.ocr_catch_name || cfg.radiant_screenshot.enabled;
    // 基线捕获：记录起竿初期（无渔获弹窗期）的 catch_toast 视觉状态，避免把常驻左栏备忘录当成新弹出战利品横幅。
    bool toast_baseline_captured = false;
    double baseline_toast_score = 0.0;
    Image baseline_toast_crop;
    bool saw_toast_visual_pop_in = false;
    double last_red_tension_t = -1e9;
    Image last_pre_idle_snap_crop;
    Image first_idle_snap_crop;
    const Rect snap_roi_full = detail::line_snap_roi(*ctx.mapper);
    const Rect toast_primary_roi = ctx.mapper->roi("catch_toast");
    auto make_snap_crop = [&](const Image& frame) -> Image {
        const Rect r = snap_roi_full.clamped(frame.width(), frame.height());
        return r.empty() ? Image{} : frame.crop(r);
    };
    auto check_toast_visual_pop_in = [&](const Image& frame, double ts) {
        if (saw_toast_visual_pop_in || ts <= 0.0) return;
        const Rect r = toast_primary_roi.clamped(frame.width(), frame.height());
        if (r.empty()) return;
        const Image cur_crop = frame.crop(r);
        if (is_new_catch_toast_pop_in(ts, cur_crop.view(), baseline_toast_score, baseline_toast_crop.view())) {
            saw_toast_visual_pop_in = true;
        }
    };
    // 只裁弹窗那一块：OCR 永远读 catch_toast 附近，整帧 clone 是纯浪费
    auto make_toast_frame = [&](const Image& frame) {
        const Rect crop = catch_toast_capture_roi(
            ctx.mapper->roi("catch_toast"), frame.width(), frame.height());
        return CatchToastFrame{frame.crop(crop), crop};
    };
    double last_recent_reel_t = start_s - 1.0;
    auto finalize_toasts = [&]() {
        const double end_t = ctx.clock->now_s();
        toast_buf.erase(
            std::remove_if(toast_buf.begin(), toast_buf.end(),
                           [&](const ToastCand& tc) { return (end_t - tc.t_s) > kToastWindowS; }),
            toast_buf.end());
        std::sort(toast_buf.begin(), toast_buf.end(),
                  [](const ToastCand& a, const ToastCand& b) { return a.score > b.score; });
        const double best_ts = toast_buf.empty() ? 0.0 : toast_buf.front().score;
        (void)best_ts;
        bool has_fresh_toast = false;
        res.catch_toast_frames.clear();
        for (auto& tc : toast_buf) {
            if ((end_t - tc.t_s) <= kToastFreshCutoffS) {
                has_fresh_toast = true;
            }
            res.catch_toast_frames.push_back(std::move(tc.frame));
        }
        // 兜底：若高分弹窗帧为空或全部早于 4s（长拉锯前期背景残留），补 1 帧收尾前 ~1.4s 历史帧供 OCR 兜底；
        // 注意：此盲兜底帧绝不置位 saw_toast_visual_pop_in，且当起竿首帧已存在残余气泡且全程无新弹出时不补盲帧（#1092）。
        const bool stale_without_pop = (baseline_toast_score > 0.0) && !saw_toast_visual_pop_in;
        if (!stale_without_pop && (res.catch_toast_frames.empty() || !has_fresh_toast) && !recent_reel_frames.empty()) {
            const double target_t = end_t - 1.4;
            std::size_t best_idx = 0;
            double best_dt = 1e9;
            for (std::size_t i = 0; i < recent_reel_frames.size(); ++i) {
                const double dt = std::abs(recent_reel_frames[i].first - target_t);
                if (dt < best_dt) {
                    best_dt = dt;
                    best_idx = i;
                }
            }
            res.catch_toast_frames.push_back(std::move(recent_reel_frames[best_idx].second));
        }
        res.saw_toast_visual_pop_in = saw_toast_visual_pop_in;
        if (cfg.radiant_screenshot.enabled && !best_toast_full_frame.empty()) {
            res.best_toast_full_frame = std::move(best_toast_full_frame);
        }
        PETIT_DBG_LOG(ctx, std::string("[REEL] Done ms=") +
                               std::to_string(static_cast<int>(std::lround((ctx.clock->now_s() - start_s) * 1000.0))) +
                               " mode=" + (line_pull_confirmed ? "spool" : (logged_ordinary_mode ? "yellow" : "fast")) +
                               " taps=" + std::to_string(res.pulse_taps) +
                               " red_ev=" + std::to_string(pulser.red_event_count()) +
                               " toasts=" + std::to_string(res.catch_toast_frames.size()) +
                               " pop_in=" + (saw_toast_visual_pop_in ? "1" : "0") +
                               " best_ts=" + std::to_string(static_cast<int>(std::lround(best_ts))));
    };

    while (true) {
        const double now_s = ctx.clock->now_s();
        const double elapsed = now_s - start_s;
        if (ctx.should_stop()) {
            ensure_release();
            res.outcome = ReelOutcome::Stopped;
            res.red_events = pulser.red_event_count();
            return res;
        }
        if (elapsed >= cfg.reel_timeout_s) {
            ensure_release();
            res.outcome = ReelOutcome::Timeout;
            res.red_events = pulser.red_event_count();
            return res;
        }

        // 不变量：进入红线控线态后，每次抓帧期间全程保持松键，避免抓帧耗时导致拉断鱼线。
        if (pulser.should_be_released_for_capture()) {
            ensure_release();
        }

        const double pre_cap_s = ctx.clock->now_s();
        auto cap = ctx.frames->capture();
        if (!cap.ok()) {
            ensure_release();
            res.outcome = ReelOutcome::CaptureFailed;
            res.red_events = pulser.red_event_count();
            return res;
        }
        const ImageView fv = cap.value.view();
        const double post_cap_s = ctx.clock->now_s();
        const double raw_cap_ms = std::max(0.0, (post_cap_s - pre_cap_s) * 1000.0);
        reel_cap_ms_sum += raw_cap_ms;
        ++reel_frames;
        if (auto* f = active_fishing_funnel(); f && raw_cap_ms > 0.0) {
            f->record_stage_ms(FunnelStage::Capture, raw_cap_ms);
        }
        const double cap_cost_s = std::clamp(post_cap_s - pre_cap_s, 0.0, 0.08);
        const double post_elapsed = post_cap_s - start_s;

        // 起竿首帧记录左栏 catch_toast 视觉基线（排除已有常驻备忘录与上一竿残余气泡；若配置 idle_confirm_min_s==0 且首帧已回空闲则不污染基线）。
        if (!toast_baseline_captured && post_elapsed < 0.35) {
            const bool early_idle = (cfg.idle_confirm_min_s <= 0.01) && is_idle_hud(ctx, fv);
            if (!early_idle) {
                baseline_toast_score = score_catch_toast_frame(fv, *ctx.mapper);
                res.had_stale_baseline_toast = (baseline_toast_score > 0.0);
                const Rect r = toast_primary_roi.clamped(cap.value.width(), cap.value.height());
                if (!r.empty()) {
                    baseline_toast_crop = cap.value.crop(r);
                }
            }
            toast_baseline_captured = true;
        }

        // 收线末段实时检测左侧渔获弹窗视觉弹出（全模式开启，供 ocr_catch_name=false 防断线误计），
        // 并在开启 OCR/焕彩截图时缓存高分裁剪帧（#1092：若起竿首帧已存在残余气泡，仅在新弹出后才入队）。
        if (post_elapsed >= 0.35 || cfg.idle_confirm_min_s <= 0.01) {
            const double ts = score_catch_toast_frame(fv, *ctx.mapper);
            check_toast_visual_pop_in(cap.value, ts);
            if (track_catch_toasts) {
                if ((post_cap_s - last_recent_reel_t) >= 0.35) {
                    last_recent_reel_t = post_cap_s;
                    recent_reel_frames.emplace_back(post_cap_s, make_toast_frame(cap.value));
                    if (recent_reel_frames.size() > 6) {
                        recent_reel_frames.erase(recent_reel_frames.begin());
                    }
                }
                const bool fresh_toast_allowed = (baseline_toast_score <= 0.0) || saw_toast_visual_pop_in;
                if (ts > 0.0 && fresh_toast_allowed) {
                    toast_buf.erase(
                        std::remove_if(toast_buf.begin(), toast_buf.end(),
                                       [&](const ToastCand& tc) { return (post_cap_s - tc.t_s) > kToastWindowS; }),
                        toast_buf.end());
                    if (cfg.radiant_screenshot.enabled &&
                        (ts > best_toast_full_score || (post_cap_s - best_toast_full_t_s) > kToastWindowS)) {
                        best_toast_full_score = ts;
                        best_toast_full_t_s = post_cap_s;
                        best_toast_full_frame = cap.value.clone();
                    }
                    bool merged_recent = false;
                    for (auto& tc : toast_buf) {
                        if (std::abs(post_cap_s - tc.t_s) < 0.18) {
                            merged_recent = true;
                            if (ts > tc.score) {
                                tc.score = ts;
                                tc.t_s = post_cap_s;
                                tc.frame = make_toast_frame(cap.value);
                            }
                            break;
                        }
                    }
                    if (!merged_recent) {
                        if (toast_buf.size() < 3) {
                            toast_buf.push_back({ts, post_cap_s, make_toast_frame(cap.value)});
                        } else {
                            auto min_it = std::min_element(
                                toast_buf.begin(), toast_buf.end(),
                                [](const ToastCand& a, const ToastCand& b) { return a.score < b.score; });
                            if (min_it != toast_buf.end() && ts > min_it->score) {
                                min_it->score = ts;
                                min_it->t_s = post_cap_s;
                                min_it->frame = make_toast_frame(cap.value);
                            }
                        }
                    }
                }
            }
        }

        // 优先级 1：新图鉴/特殊渔获对话气泡（排除 DialogueKind::Choice 普通选项气泡）。
        if (is_non_choice_dialogue(ctx.dialogue, fv, *ctx.mapper)) {
            ensure_release();
            finalize_toasts();
            res.outcome = ReelOutcome::NewCatch;
            res.red_events = pulser.red_event_count();
            res.ended_near_red_tension = (last_red_tension_t > -1e8) && ((post_cap_s - last_red_tension_t) <= 1.2);
            res.dialogue_frame = std::move(cap.value);
            return res;
        }

        // 优先级 1.5：收线期间零 OCR 节流检测「好友互动总结」与「学会了/知道了」教学弹窗（同步 #158/#168/#228：
        // OCR 未确认时施加 5.0s 冷却，绝不在侧视角隐藏 HUD 帧反复松手或高频跑 OCR）。
        if (post_elapsed >= 0.60 && (post_cap_s - last_popup_check_t) >= 1.0) {
            last_popup_check_t = post_cap_s;
            if (detect_friend_summary_popup(fv, *ctx.mapper).has_value() ||
                detail::has_center_guide_modal_cue(fv, *ctx.mapper)) {
                ensure_release();
                if (detail::dismiss_blocking_overlay_if_safe(ctx, fv)) {
                    idle_streak = 0;
                    pulser.reset();
                    line_lock.reset();
                    bg_model.reset();
                    ensure_hold();
                    continue;
                }
                last_popup_check_t = post_cap_s + 4.0; // 合计 5.0s 冷却防假阳性重复打断收线
                if (!pulser.should_be_released_for_capture()) {
                    ensure_hold();
                }
            }
        }

        // 优先级 2：起竿 0.80s 后连续 2 帧恢复空闲 HUD -> 退出收线循环（保存 pre_idle / idle_streak==1 / end_frame 扩展裁剪供结算器判别真上鱼 vs 断线）。
        if (post_elapsed >= cfg.idle_confirm_min_s && is_idle_hud(ctx, fv)) {
            ++idle_streak;
            const double ts_idle = score_catch_toast_frame(fv, *ctx.mapper);
            check_toast_visual_pop_in(cap.value, ts_idle);
            if (idle_streak == 1) {
                first_idle_snap_crop = make_snap_crop(cap.value);
            } else if (idle_streak >= 2) {
                ensure_release();
                finalize_toasts();
                res.outcome = ReelOutcome::Caught;
                res.red_events = pulser.red_event_count();
                res.ended_near_red_tension =
                    (last_red_tension_t > -1e8) && ((post_cap_s - last_red_tension_t) <= 1.2);
                res.snap_check_crops.clear();
                res.snap_check_crops.reserve(3);
                if (!first_idle_snap_crop.empty()) {
                    res.snap_check_crops.push_back(std::move(first_idle_snap_crop));
                }
                if (Image end_snap = make_snap_crop(cap.value); !end_snap.empty()) {
                    res.snap_check_crops.push_back(std::move(end_snap));
                }
                if (!last_pre_idle_snap_crop.empty()) {
                    res.snap_check_crops.push_back(std::move(last_pre_idle_snap_crop));
                }
                res.end_frame = std::move(cap.value);
                return res;
            }
        } else {
            idle_streak = 0;
            first_idle_snap_crop = Image{};
            if (post_elapsed >= std::max(0.35, cfg.idle_confirm_min_s - 0.35)) {
                last_pre_idle_snap_crop = make_snap_crop(cap.value);
            }
        }

        // 优先级 2.5：区分「普通钓鱼（按钮黄色波动 -> 连续点击）」与「需要拉线的钓鱼（无黄波/渔轮图标 -> 持续拉线 + 红线延迟放拉）」。
        const ReelButtonVisual btn_vis = inspect_reel_button_visual(fv, *ctx.mapper, calm_button_baseline);
        if (btn_vis.has_reel_spool) {
            line_pull_confirmed = true;
            ordinary_ripple_mode = false;
            if (!logged_pull_mode) {
                logged_pull_mode = true;
                detail::emit_info(ctx, "识别到拉线鱼状态（渔轮无黄色波动），启用持续拉线 + 红线延迟放拉控线");
            }
        } else if (!line_pull_confirmed && btn_vis.has_yellow_ripple) {
            ordinary_ripple_mode = true;
            last_yellow_ripple_t = post_cap_s;
            if (!logged_ordinary_mode && post_elapsed >= 0.22) {
                logged_ordinary_mode = true;
                detail::emit_info(ctx, "识别到普通鱼按钮黄色波动，切换高频连续点击收竿");
            }
        } else if (ordinary_ripple_mode && (post_cap_s - last_yellow_ripple_t) > 0.90) {
            ordinary_ripple_mode = false;
        }

        if (ordinary_ripple_mode) {
            if (idle_streak > 0 || saw_toast_visual_pop_in) {
                ensure_release();
                ctx.clock->sleep_s(0.055);
                continue;
            }
            pulser.reset();
            line_lock.reset();
            bg_model.reset();
            ensure_release();
            if (ctx.touch->down(0, cast_pt.x, cast_pt.y)) {
                holding = true;
            }
            ctx.clock->sleep_s(0.048);
            ensure_release();
            ++res.pulse_taps;
            ctx.clock->sleep_s(0.042);
            continue;
        }

        // 优先级 3：起竿保护期 (0.35..0.95s) 采集静态背景红线干扰并抑制，0.50s 起建立相机对齐静态红度基线；
        // 保护期后启用高占空比红线稳拉控线，并在无红线安全帧持续刷新双时刻背景基线。
        if (cfg.gentle_redline && post_elapsed < cfg.initial_lift_hold_s) {
            if (post_elapsed >= 0.50) {
                (void)bg_model.observe_safe(post_cap_s, fv);
            }
            if (post_elapsed >= 0.35 && post_elapsed <= std::min(0.95, cfg.initial_lift_hold_s - 0.10) &&
                bg_ignore_segments.size() < 6 && (post_cap_s - last_bg_red_sample_t) >= 0.20) {
                last_bg_red_sample_t = post_cap_s;
                const auto& illum = illum_cache.get(fv, post_cap_s);
                if (auto bg_hit = RedLineDetector::detect(fv, *ctx.mapper, illum, nullptr, nullptr); bg_hit.has_value()) {
                    // 要求同一位置背景红段至少跨 2 帧稳定复现才加入抑制表，防止早期 0.4s 真实咬钩红线被单帧误吞。
                    bool already_ignored = false;
                    for (const auto& old_seg : bg_ignore_segments) {
                        if (red_lines_compatible(bg_hit->segment, old_seg, 18.0, 28.0)) {
                            already_ignored = true;
                            break;
                        }
                    }
                    if (!already_ignored) {
                        bool confirmed_pending = false;
                        for (const auto& pend : bg_pending_segments) {
                            if (red_lines_compatible(bg_hit->segment, pend, 18.0, 28.0)) {
                                confirmed_pending = true;
                                break;
                            }
                        }
                        if (confirmed_pending) {
                            bg_ignore_segments.push_back(bg_hit->segment);
                        } else if (bg_pending_segments.size() < 6) {
                            bg_pending_segments.push_back(bg_hit->segment);
                        }
                    }
                }
            }
            ensure_hold();
        } else if (cfg.gentle_redline && post_elapsed >= cfg.initial_lift_hold_s) {
            // 若当帧已见空闲 HUD（待第 2 帧确认收尾），禁止再次松键又重按触发误抛竿。
            if (idle_streak > 0) {
                const double interval = base_frame_interval_s(ActivityPhase::Reel);
                if (interval > 0.0) {
                    ctx.clock->sleep_s(interval);
                }
                continue;
            }
            const auto& illum = illum_cache.get(fv, post_cap_s);
            const auto pre_lock = line_lock.region();
            auto red_hit = RedLineDetector::detect(fv, *ctx.mapper, illum, &line_lock, &bg_model);
            if (red_hit.has_value() && !bg_ignore_segments.empty()) {
                for (const auto& bg_seg : bg_ignore_segments) {
                    if (red_lines_compatible(red_hit->segment, bg_seg, 18.0, 28.0)) {
                        red_hit.reset();
                        line_lock.reset();
                        break;
                    }
                }
            }
            const bool was_in_red_mode = pulser.in_red_mode();
            const PulseAction act = pulser.update(red_hit.has_value(), post_cap_s);
            if (red_hit.has_value() || pulser.in_red_mode()) {
                last_red_tension_t = post_cap_s;
            }
            if (!red_hit.has_value() && !was_in_red_mode && !pulser.in_red_mode()) {
                (void)bg_model.observe_safe(post_cap_s, fv);
            }
            const bool emit_event = (act == PulseAction::PulseTapNow) ||
                                    (red_hit.has_value() && !pre_lock.has_value() && line_lock.region().has_value());
            if (emit_event || (post_cap_s - last_reel_metric_t) >= 2.0) {
                last_reel_metric_t = post_cap_s;
                const double fps = base_fps(ActivityPhase::Reel);
                const int active_px = pre_lock.has_value() ? pre_lock->area() : full_red_roi_px;
                emit_reel_metric(ctx, line_lock.region().has_value(), active_px, red_hit.has_value(), fps);
            }
            if (act == PulseAction::HoldContinuous) {
                ensure_hold();
            } else if (act == PulseAction::ReleaseAndWait) {
                ensure_release();
                // 仍在红线脉冲松手冷却窗口内时按精确剩余时长唤醒，避免叠睡整帧 38.46ms 拉低占空比。
                if (pulser.in_red_mode() && pulser.clear_streak() == 0) {
                    const double remain_s = pulser.next_tap_at() - ctx.clock->now_s();
                    if (remain_s > 0.0) {
                        const double wait_s = std::clamp(
                            remain_s - cap_cost_s, 0.005, base_frame_interval_s(ActivityPhase::Reel));
                        ctx.clock->sleep_s(wait_s);
                        continue;
                    }
                }
            } else if (act == PulseAction::PulseTapNow) {
                // 高占空比控线（~155ms 稳拉后松开，远低于 0.80s 断线阈值），彻底消除 45ms 微点导致的反复甩杆感。
                // 按住时长与松线冷却直接取自后端能力并跳过尾部多余的 base_frame_interval_s(Reel) (~38.46ms) 叠加休眠：
                // 严格保留 should_be_released_for_capture() 与 red_release_s 防断线松手下限，恢复设计占空比。
                const double steady_pull_s = pulser.pulse_duration_s();
                ensure_hold();
                ctx.clock->sleep_s(steady_pull_s);
                ensure_release();
                const double finish_t = ctx.clock->now_s();
                pulser.mark_pulse_finished(finish_t);
                ++res.pulse_taps;
                const double pre_release_wait_s = std::max(0.0, pulser.release_duration_s() - cap_cost_s);
                if (pre_release_wait_s > 0.0) {
                    ctx.clock->sleep_s(pre_release_wait_s);
                }
                continue;
            }
        } else {
            ensure_hold();
        }

        const double interval = base_frame_interval_s(ActivityPhase::Reel);
        if (interval > 0.0) {
            ctx.clock->sleep_s(interval);
        }
    }
}

namespace detail {

double score_catch_toast_visual(const ImageView& fv, const CoordMapper& mapper) {
    return score_catch_toast_frame(fv, mapper);
}

namespace {

// 严格鱼塘模式（strict_pond_result=true）对话/吐司 OCR 提取：
// - 拒绝任何断线词与低置信/越界碎片；
// - 兼容动词前缀（钓到/钓上/捕获/获得）、数量前缀（+1 鱼名）及已通过备忘录过滤的纯 catch_toast 鱼名，避免误杀真鱼获。
CatchOcrInfo strict_pond_extract_ocr(TaskContext& ctx,
                                     const ImageView& frame,
                                     Rect roi,
                                     bool dialogue,
                                     bool& out_line_snap,
                                     bool* out_friend_toast = nullptr) {
    CatchOcrInfo info{};
    if (frame.empty() || !ctx.ocr || ctx.should_stop()) return info;
    roi = roi.clamped(frame.width(), frame.height());
    if (roi.empty()) return info;
    const auto hits = ocr_roi(ctx, frame, roi);
    std::vector<OcrHit> verified;
    std::vector<std::string> texts;
    for (const auto& hit : hits) {
        if (is_line_snap_texts({hit.text})) {
            out_line_snap = true;
            return {};
        }
        if (!dialogue && is_friend_catch_toast_text(hit.text)) {
            if (out_friend_toast != nullptr) *out_friend_toast = true;
            return {};
        }
        const double min_score = dialogue ? 0.70 : 0.65;
        if (!std::isfinite(hit.score) || hit.score < min_score || hit.box.w < 8 || hit.box.h < 5 ||
            hit.box.x < roi.x || hit.box.y < roi.y ||
            hit.box.w > roi.w || hit.box.h > roi.h ||
            hit.box.x > roi.right() - hit.box.w || hit.box.y > roi.bottom() - hit.box.h) {
            continue;
        }
        const auto& t = hit.text;
        const bool has_verb_or_bracket =
            t.find("钓到") != std::string::npos || t.find("钓上") != std::string::npos ||
            t.find("捕获") != std::string::npos || t.find("获得") != std::string::npos ||
            t.find("+") != std::string::npos || t.find("＋") != std::string::npos ||
            (dialogue && (t.find("「") != std::string::npos || t.find("《") != std::string::npos));
        if (dialogue && !has_verb_or_bracket) {
            continue;
        }
        verified.push_back(hit);
        texts.push_back(t);
    }
    if (verified.empty()) {
        return info;
    }
    // 复用与 catch_ocr_hit_usable 一致的边界过滤后，统一交由 extract_catch_info 剥离【焕彩】与形容词修饰句。
    std::vector<std::string> usable_texts;
    usable_texts.reserve(verified.size());
    for (const auto& h : verified) {
        if (roi.w > 0 && roi.h > 0) {
            if (h.box.w >= roi.w * 9 / 10 && h.box.h >= roi.h * 9 / 10) continue;
            if (h.box.x - roi.x <= 4) continue;
        }
        usable_texts.push_back(h.text);
    }
    if (usable_texts.empty()) {
        return info;
    }
    const CatchOcrInfo parsed = extract_catch_info(usable_texts, dialogue);
    info.name = parsed.name;
    info.is_radiant = info.name.has_value() && (parsed.is_radiant || is_radiant_catch_text(texts));
    info.has_new_cue = dialogue && (parsed.has_new_cue || has_new_catch_cue_text(texts));
    return info;
}

void scan_catch_toast_in_view(TaskContext& ctx,
                              const ImageView& view,
                              const Rect& primary_roi,
                              const Rect& wide_roi,
                              bool strict_pond,
                              bool need_radiant,
                              std::optional<std::string>& io_fish_name,
                              bool& io_is_radiant,
                              bool& io_explicit_verb,
                              bool& io_line_snap,
                              bool* io_friend_toast = nullptr) {
    if (view.empty() || !ctx.ocr) return;
    auto run_roi = [&](const Rect& roi) {
        const Rect cr = roi.clamped(view.width(), view.height());
        if (cr.empty()) return;
        if (strict_pond) {
            const CatchOcrInfo sinfo =
                strict_pond_extract_ocr(ctx, view, cr, /*dialogue=*/false, io_line_snap, io_friend_toast);
            if (io_line_snap) return;
            io_is_radiant = io_is_radiant || sinfo.is_radiant;
            if (sinfo.name.has_value() && !io_fish_name.has_value()) {
                io_fish_name = sinfo.name;
            }
            return;
        }
        std::vector<std::string> texts;
        for (const auto& h : ocr_roi(ctx, view, cr)) {
            if (!h.text.empty()) texts.push_back(h.text);
        }
        if (texts.empty()) return;
        if (is_line_snap_texts(texts)) {
            io_line_snap = true;
            return;
        }
        if (is_friend_catch_toast_texts(texts)) {
            if (io_friend_toast != nullptr) *io_friend_toast = true;
            return;
        }
        if (has_explicit_catch_verb_texts(texts)) {
            io_explicit_verb = true;
        }
        const CatchOcrInfo info = extract_catch_info(texts, /*dialogue_only=*/false);
        io_is_radiant = io_is_radiant || info.is_radiant;
        if (info.name.has_value() && !io_fish_name.has_value()) {
            io_fish_name = info.name;
        }
    };

    run_roi(primary_roi);
    if (io_line_snap) return;
    if ((!io_fish_name.has_value() || (need_radiant && !io_is_radiant)) && !(wide_roi == primary_roi)) {
        run_roi(wide_roi);
    }
}

void dismiss_new_catch_dialogue_loop(TaskContext& ctx,
                                     const SettleReelOptions& opts,
                                     const std::function<bool()>& can_run) {
    if (!opts.dismiss_new_catch_dialogue || !ctx.touch || !ctx.mapper || !ctx.clock) return;
    const Point cont_pt = ctx.mapper->point("dialogue_continue");
    if (opts.strict_pond_result) {
        const int strict_clicks = std::clamp(opts.max_dialogue_dismiss_clicks, 1, 4);
        for (int k = 0; k < strict_clicks && can_run(); ++k) {
            (void)ctx.touch->click(cont_pt.x, cont_pt.y);
            if (!ctx.frames || k + 1 >= strict_clicks) break;
            ctx.clock->sleep_s(std::min(0.45, opts.dialogue_dismiss_sleep_s));
            if (!can_run()) break;
            auto c = ctx.frames->capture();
            if (!c.ok() || c.value.empty()) break;
            if (ctx.hud_probe != nullptr && ctx.hud_probe->is_idle_hud(c.value.view(), *ctx.mapper)) {
                break;
            }
            if (ctx.dialogue == nullptr || !ctx.dialogue->detect(c.value.view(), *ctx.mapper).has_value()) {
                break;
            }
        }
        return;
    }
    int clear_cnt = 0;
    const int max_clicks = std::max(1, opts.max_dialogue_dismiss_clicks);
    for (int k = 0; k < max_clicks && can_run(); ++k) {
        (void)ctx.touch->click(cont_pt.x, cont_pt.y);
        ctx.clock->sleep_s(opts.dialogue_dismiss_sleep_s);
        if (!can_run() || !ctx.frames) break;
        auto c = ctx.frames->capture();
        if (!c.ok() || c.value.empty()) break;
        if (ctx.hud_probe != nullptr && ctx.hud_probe->is_idle_hud(c.value.view(), *ctx.mapper)) {
            break;
        }
        if (ctx.dialogue == nullptr || !ctx.dialogue->detect(c.value.view(), *ctx.mapper).has_value()) {
            ++clear_cnt;
            if (clear_cnt >= 2) break;
            ctx.clock->sleep_s(0.35);
        } else {
            clear_cnt = 0;
        }
    }
}

} // namespace

SettleReelResult settle_reel_outcome(TaskContext& ctx,
                                     const ReelResult& rr,
                                     const SettleReelOptions& opts) {
    SettleReelResult out{};
    if (!ctx.mapper || !ctx.clock) {
        out.outcome = SettledReelOutcome::Escaped;
        return out;
    }
    const auto can_run = [&]() -> bool {
        if (ctx.should_stop()) return false;
        if (ctx.clock->now_s() >= opts.deadline_s) return false;
        if (opts.can_continue && !opts.can_continue()) return false;
        return true;
    };
    const bool need_ocr =
        (ctx.ocr != nullptr) && (opts.ocr_catch_name || opts.radiant_screenshot || opts.strict_pond_result);
    const Rect primary_roi = ctx.mapper->roi("catch_toast");
    const Rect wide_roi{
        std::max(0, primary_roi.x - primary_roi.w / 6),
        std::max(0, primary_roi.y - primary_roi.h),
        primary_roi.w + primary_roi.w / 3,
        primary_roi.h * 2 + primary_roi.h / 2,
    };

    auto settle_as_new_catch_dialogue = [&](const ImageView& dlg_view) -> SettleReelResult {
        SettleReelResult nc{};
        // 10c C1：防御选项气泡（Choice）与空帧/无 OCR 空证被误结算为新图鉴上鱼并误点选项。
        if (dlg_view.empty()) {
            nc.outcome = SettledReelOutcome::Escaped;
            return nc;
        }
        if (ctx.dialogue != nullptr) {
            if (const auto dhit = ctx.dialogue->detect(dlg_view, *ctx.mapper);
                dhit.has_value() && dhit->kind == DialogueKind::Choice) {
                nc.outcome = SettledReelOutcome::Escaped;
                return nc;
            }
        }
        if (ctx.ocr == nullptr) {
            nc.outcome = SettledReelOutcome::Escaped;
            return nc;
        }

        // 复核新图鉴对话帧不含断线词，且具备正向渔获/新图鉴证据，禁止非严格空证直接判 Caught。
        const Rect droi = ctx.mapper->bottom_anchored_roi("dialogue_text", 4);
        std::vector<std::string> dtexts;
        for (const auto& h : ocr_roi(ctx, dlg_view, droi)) {
            if (!h.text.empty()) dtexts.push_back(h.text);
        }
        if (is_line_snap_texts(dtexts) || is_line_snap_in_frame(ctx, dlg_view)) {
            nc.outcome = SettledReelOutcome::Escaped;
            nc.confirmed_by_line_snap_ocr = true;
            return nc;
        }
        if (opts.strict_pond_result) {
            bool saw_snap = false;
            const CatchOcrInfo sinfo = strict_pond_extract_ocr(ctx, dlg_view, droi, /*dialogue=*/true, saw_snap);
            if (saw_snap) {
                nc.outcome = SettledReelOutcome::Escaped;
                nc.confirmed_by_line_snap_ocr = true;
                return nc;
            }
            const bool flavor_new_catch =
                (rr.outcome == ReelOutcome::NewCatch) && !dtexts.empty() &&
                (ctx.dialogue != nullptr && ctx.dialogue->detect(dlg_view, *ctx.mapper).has_value());
            if (!sinfo.name.has_value() && !flavor_new_catch) {
                nc.outcome = SettledReelOutcome::Escaped;
                return nc;
            }
            nc.outcome = SettledReelOutcome::Caught;
            nc.fish_name = sinfo.name;
            nc.is_radiant = sinfo.is_radiant;
            const bool has_new_cue = sinfo.has_new_cue || has_new_catch_cue_text(dtexts);
            nc.is_new_catch = (!nc.is_radiant) || has_new_cue;
            dismiss_new_catch_dialogue_loop(ctx, opts, can_run);
            return nc;
        }
        const CatchOcrInfo info = extract_catch_info(dtexts, /*dialogue_only=*/true);
        if (!info.name.has_value() && !has_new_catch_dialogue_evidence(dtexts)) {
            nc.outcome = SettledReelOutcome::Escaped;
            return nc;
        }
        if (need_ocr) {
            nc.fish_name = info.name;
            nc.is_radiant = info.is_radiant;
        }

        nc.outcome = SettledReelOutcome::Caught;
        nc.is_new_catch = (!info.is_radiant) || info.has_new_cue;
        dismiss_new_catch_dialogue_loop(ctx, opts, can_run);

        if (need_ocr && can_run() && (!nc.fish_name.has_value() || (opts.radiant_screenshot && !nc.is_radiant))) {
            bool dummy_verb = false;
            bool dummy_snap = false;
            for (const auto& tf : rr.catch_toast_frames) {
                if (tf.empty()) continue;
                scan_catch_toast_in_view(ctx, tf.img.view(),
                                         roi_in_crop(primary_roi, tf.origin),
                                         roi_in_crop(wide_roi, tf.origin),
                                         /*strict_pond=*/false, opts.radiant_screenshot,
                                         nc.fish_name, nc.is_radiant, dummy_verb, dummy_snap);
                if (nc.fish_name.has_value() && (!opts.radiant_screenshot || nc.is_radiant)) {
                    break;
                }
            }
            if (ctx.frames && (!nc.fish_name.has_value() || (opts.radiant_screenshot && !nc.is_radiant))) {
                if (auto c = ctx.frames->capture(); c.ok() && !c.value.empty()) {
                    const bool prev_rad = nc.is_radiant;
                    scan_catch_toast_in_view(ctx, c.value.view(), primary_roi, wide_roi,
                                             /*strict_pond=*/false, opts.radiant_screenshot,
                                             nc.fish_name, nc.is_radiant, dummy_verb, dummy_snap);
                    if (nc.is_radiant && !prev_rad) {
                        nc.radiant_live_frame = std::move(c.value);
                    }
                }
            }
        }
        return nc;
    };

    if (rr.outcome == ReelOutcome::NewCatch) {
        return settle_as_new_catch_dialogue(rr.dialogue_frame.view());
    }

    // ---- ReelOutcome::Caught（收线回空闲 HUD）：正向获鱼证据 + 断线硬否决，彻底废除空证默认上鱼 ----
    // 1. 先检查快速上鱼证据（已屏蔽左栏备忘录、好友渔获提示与断线词），避免每条正常鱼串行跑多帧全宽 center_toast 同步 OCR。
    bool saw_explicit_verb = false;
    bool saw_line_snap = false;
    bool saw_friend_toast = false;
    const bool stale_end_frame_blocked = rr.had_stale_baseline_toast && !rr.saw_toast_visual_pop_in;
    if (need_ocr) {
        for (const auto& tf : rr.catch_toast_frames) {
            if (tf.empty() || !can_run()) continue;
            scan_catch_toast_in_view(ctx, tf.img.view(),
                                     roi_in_crop(primary_roi, tf.origin),
                                     roi_in_crop(wide_roi, tf.origin),
                                     opts.strict_pond_result, opts.radiant_screenshot,
                                     out.fish_name, out.is_radiant, saw_explicit_verb, saw_line_snap,
                                     &saw_friend_toast);
            if (saw_line_snap) {
                out.outcome = SettledReelOutcome::Escaped;
                out.confirmed_by_line_snap_ocr = true;
                return out;
            }
            if ((out.fish_name.has_value() || saw_explicit_verb) &&
                (!opts.radiant_screenshot || out.is_radiant)) {
                out.outcome = SettledReelOutcome::Caught;
                return out;
            }
        }
        if (!stale_end_frame_blocked && !rr.end_frame.empty() && can_run()) {
            scan_catch_toast_in_view(ctx, rr.end_frame.view(), primary_roi, wide_roi,
                                     opts.strict_pond_result, opts.radiant_screenshot,
                                     out.fish_name, out.is_radiant, saw_explicit_verb, saw_line_snap,
                                     &saw_friend_toast);
            if (saw_line_snap) {
                out.outcome = SettledReelOutcome::Escaped;
                out.confirmed_by_line_snap_ocr = true;
                return out;
            }
            if ((out.fish_name.has_value() || saw_explicit_verb) &&
                (!opts.radiant_screenshot || out.is_radiant)) {
                out.outcome = SettledReelOutcome::Caught;
                return out;
            }
        }
    }

    // 2. 关闭鱼名识别且未开焕彩截图（或无 OCR）时，若收线期已相对基线新弹出左栏暗底白字且非红线爆张力退出，零 OCR 零延时放行真鱼获。
    bool visual_pop_in = rr.saw_toast_visual_pop_in;
    if (!need_ocr && !opts.strict_pond_result && visual_pop_in && !rr.ended_near_red_tension) {
        out.outcome = SettledReelOutcome::Caught;
        out.confirmed_by_visual_toast = true;
        return out;
    }

    // 3. 未在快速路径确认鱼获：零延时核查过渡裁剪帧（snap_check_crops 已含 end_frame 扩展裁剪，避免重复扫 end_frame）。
    if (ctx.ocr != nullptr) {
        const bool snap_hit = !rr.snap_check_crops.empty()
                                  ? is_line_snap_in_frames(ctx, rr.snap_check_crops)
                                  : (!rr.end_frame.empty() && is_line_snap_in_frame(ctx, rr.end_frame.view()));
        if (snap_hit) {
            out.outcome = SettledReelOutcome::Escaped;
            out.confirmed_by_line_snap_ocr = true;
            return out;
        }
    }

    // 4. 尚未见鱼名也未见断线词：进入有界补等窗口（最多 1.2s，每 150ms 轮询一次），
    //    并发捕获延迟弹出的新图鉴、延迟浮现的鱼名（含未入库新鱼种）或延迟出现的断线横幅。
    const double end_toast_score =
        rr.end_frame.empty() ? 0.0 : score_catch_toast_frame(rr.end_frame.view(), *ctx.mapper);
    Image end_toast_crop;
    if (!rr.end_frame.empty()) {
        const Rect cr = primary_roi.clamped(rr.end_frame.width(), rr.end_frame.height());
        if (!cr.empty()) {
            end_toast_crop = rr.end_frame.crop(cr);
        }
    }
    const double wait_t0 = ctx.clock->now_s();
    const double poll_s = std::clamp(opts.post_wait_poll_s, 0.05, 0.30);
    const double max_wait_s = std::clamp(opts.max_post_wait_s, 0.0, 2.5);
    while (ctx.frames && can_run() && (ctx.clock->now_s() - wait_t0) < max_wait_s) {
        const double remain = max_wait_s - (ctx.clock->now_s() - wait_t0);
        const double step_s = std::min(poll_s, std::max(0.0, remain));
        if (step_s > 1e-4) {
            ctx.clock->sleep_s(step_s);
        }
        if (!can_run()) break;
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) break;
        const ImageView lv = cap.value.view();

        // 4a. 延迟弹出的新图鉴对话气泡（排除 DialogueKind::Choice 普通选项气泡）。
        if (is_non_choice_dialogue(ctx.dialogue, lv, *ctx.mapper)) {
            return settle_as_new_catch_dialogue(lv);
        }

        // 4b. 延迟浮现的中央断线横幅（硬否决，扩展 ROI 单次 OCR）。
        if (ctx.ocr != nullptr && is_line_snap_in_frame(ctx, lv)) {
            out.outcome = SettledReelOutcome::Escaped;
            out.confirmed_by_line_snap_ocr = true;
            return out;
        }

        // 4c. 延迟浮现的左侧渔获提示 OCR。
        if (need_ocr) {
            const bool prev_rad = out.is_radiant;
            scan_catch_toast_in_view(ctx, lv, primary_roi, wide_roi,
                                     opts.strict_pond_result, opts.radiant_screenshot,
                                     out.fish_name, out.is_radiant, saw_explicit_verb, saw_line_snap,
                                     &saw_friend_toast);
            if (saw_line_snap) {
                out.outcome = SettledReelOutcome::Escaped;
                out.confirmed_by_line_snap_ocr = true;
                return out;
            }
            if (out.is_radiant && !prev_rad) {
                out.radiant_live_frame = cap.value.clone();
            }
            if ((out.fish_name.has_value() || saw_explicit_verb) &&
                (!opts.radiant_screenshot || out.is_radiant)) {
                out.outcome = SettledReelOutcome::Caught;
                return out;
            }
        }

        // 4d. 独立视觉弹出检查：兼容「ocr_catch_name==false 且 radiant_screenshot==true」或显式开启视觉兜底时 OCR 漏检鱼名。
        const bool can_visual_fallback =
            ((!opts.ocr_catch_name || ctx.ocr == nullptr) && !opts.strict_pond_result) ||
            opts.allow_visual_toast_fallback;
        if (can_visual_fallback && !visual_pop_in && !rr.ended_near_red_tension) {
            const double live_ts = score_catch_toast_frame(lv, *ctx.mapper);
            const Rect cr = primary_roi.clamped(lv.width(), lv.height());
            if (live_ts > 0.0 && !cr.empty()) {
                const Image live_crop = cap.value.crop(cr);
                if (is_new_catch_toast_pop_in(live_ts, live_crop.view(), end_toast_score, end_toast_crop.view())) {
                    visual_pop_in = true;
                    if (!need_ocr) {
                        out.outcome = SettledReelOutcome::Caught;
                        out.confirmed_by_visual_toast = true;
                        return out;
                    }
                }
            }
        }
    }

    if (ctx.should_stop()) {
        out.outcome = SettledReelOutcome::Stopped;
        return out;
    }
    if (out.fish_name.has_value() || saw_explicit_verb) {
        out.outcome = SettledReelOutcome::Caught;
        return out;
    }
    const bool allow_visual_final =
        ((!opts.ocr_catch_name || ctx.ocr == nullptr) && !opts.strict_pond_result) ||
        opts.allow_visual_toast_fallback;
    if (allow_visual_final && visual_pop_in && !rr.ended_near_red_tension && !saw_friend_toast) {
        out.outcome = SettledReelOutcome::Caught;
        out.confirmed_by_visual_toast = true;
        return out;
    }
    // Fail-Closed：有界窗口内无鱼名、无明确战利品词、无视觉吐司弹出 -> 一律判 Escaped，绝不产出「未知渔获」！
    out.outcome = SettledReelOutcome::Escaped;
    return out;
}

} // namespace detail

FixedFishingResult run_fixed_fishing(TaskContext& ctx, const FixedFishingConfig& cfg) {
    FixedFishingResult res{};
    if (ctx.frames == nullptr || ctx.touch == nullptr || ctx.clock == nullptr ||
        ctx.mapper == nullptr || ctx.bite == nullptr) {
        res.reason = FishingStopReason::CaptureFailed;
        res.message = "TaskContext 缺少必要依赖";
        return res;
    }

    if (custom_stop_is_unbounded(cfg.custom_stop, cfg.custom_target_catches, cfg.custom_max_duration_minutes)) {
        // 两项都填 0 是 UI 明确支持的「不限」，只提示不拒绝
        detail::emit_warn(ctx, "已启用自定义停止条件但未设置阈值，按不限执行（最长 1440 分钟）");
    }

    const bool use_custom_stop = cfg.custom_stop;
    const int max_casts = std::clamp(cfg.max_casts, 1, 200);
    const int max_loop_steps = use_custom_stop ? 100000 : (max_casts * 2 + 8);
    const double start_t = ctx.clock->now_s();
    // 填 0 是「不限」，但 UI 文案承诺的是「最长 1440 分钟」：这里必须与 task_patrol 同口径，
    // 否则日志/界面写 24 小时、实际却跑到 100000 步或永不因时长停
    const double eff_max_minutes = (cfg.custom_max_duration_minutes > 0.0)
                                       ? cfg.custom_max_duration_minutes
                                       : kUnboundedStopMinutes;
    const double custom_deadline = use_custom_stop ? (start_t + eff_max_minutes * 60.0) : 1e18;
    const Point cast_pt = ctx.mapper->point("cast_button");
    IlluminantCache illum_cache(IlluminantCache::kDefaultRefreshIntervalS);
    detail::HudFootprintsClaimState fp_state{};
    fp_state.configure_scheduler(cfg.footprints_schedule, start_t);
    FishingFunnel funnel{};
    ScopedFishingFunnelBinding funnel_bind(&funnel, "fixed");
    double fixed_find_t0 = start_t;
    NetworkReconnectGuard net_guard{};
    auto check_fixed_network = [&](const ImageView& frame, bool require_visual_hint) -> int {
        if (frame.empty() || ctx.should_stop()) return 0;
        const auto nr = require_visual_hint
                            ? net_guard.check_throttled(ctx, frame, nullptr, 2.0, true, 8.0)
                            : net_guard.check_and_recover(ctx, frame, nullptr, false);
        if (nr.outcome == NetworkRecoveryOutcome::Ok) return 0;
        if (nr.recovered()) {
            if (!nr.last_frame.empty()) {
                ensure_rod_equipped(ctx, nr.last_frame.view());
            }
            return 1;
        }
        if (nr.is_fatal()) {
            res.reason = FishingStopReason::NetworkFatal;
            res.error_code = nr.error_code;
        } else {
            res.reason = FishingStopReason::Stopped;
        }
        res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
        return -1;
    };
    int consecutive_eat_failures = 0;
    int radiant_catches = 0;
    double last_call_check_t = -1e9;
    std::string target_note = "目标 " + std::to_string(max_casts) + " 竿";
    if (use_custom_stop) {
        target_note = "自定义停止(";
        if (cfg.custom_target_catches > 0) {
            target_note += "目标 " + std::to_string(cfg.custom_target_catches) + " 条";
        }
        if (cfg.custom_max_duration_minutes > 0.0) {
            if (cfg.custom_target_catches > 0) target_note += " / ";
            target_note += "最长 " + std::to_string(static_cast<int>(std::lround(cfg.custom_max_duration_minutes))) + " 分钟";
        }
        target_note += ")";
    }
    detail::emit_info(ctx, "开始定点钓鱼：" + target_note + "，自动瞄准=" +
                               std::string(cfg.auto_aim ? "开" : "关") + "，仅见鱼影=" +
                               std::string((cfg.auto_aim && cfg.require_fish_shadow) ? "开" : "关") + "，钓后回正=" +
                               std::string(cfg.recenter_water_after_catch ? "开" : "关") + "，策略=" +
                               std::string(cast_strategy_to_string(cfg.cast_strategy)) + "，ONNX=" +
                               std::string((cfg.use_onnx && ctx.coastal_ai != nullptr && ctx.coastal_ai->fish.ready())
                                               ? "就绪"
                                               : "纯视觉") +
                               "，自动补食=" + std::string(cfg.auto_eat ? "开" : "关") +
                               (cfg.auto_claim_footprints
                                    ? (" + 自动领足迹(" + fp_state.scheduler.describe_policy_cn() + ")")
                                    : ""));

    // 定点钓鱼专用的视角与受控转身句柄：平时仅走右侧 drag_camera(..., resume_move=false)，
    // 仅在镜头确认对准水面且检测到上鱼/红球早停/大水平回正后，允许极短原地微拨（0.06s/35%）将 3D 躯干对齐镜头前方。
    VirtualJoystick stick(*ctx.touch, *ctx.mapper, *ctx.clock);
    if (ctx.is_stopping) {
        stick.set_external_stop_probe(ctx.is_stopping);
    }
    struct FixedStickReleaseGuard {
        VirtualJoystick& s;
        ~FixedStickReleaseGuard() { s.release_all(TouchReleaseReason::Interact); }
    } stick_guard{stick};

    const CastStrategyProfile cast_prof = resolve_cast_strategy_profile(cfg.cast_strategy);
    FixedWaterAnchor water_anchor{};
    FixedBodyAlignState body_align_state{};
    FishShadowTracker fixed_fish_tracker;
    std::vector<FixedAvoidSpot> avoid_spots;
    FixedWaitFishState wait_state{};
    wait_state.last_call_check_t = last_call_check_t;

    if (cfg.auto_aim && cfg.require_fish_shadow && cfg.use_onnx &&
        (ctx.coastal_ai == nullptr || !ctx.coastal_ai->fish.ready())) {
        wait_state.warned_missing_model = true;
        emit_fixed_missing_fish_model_warning(ctx);
    }

    auto has_more_casts_planned = [&]() -> bool {
        if (ctx.should_stop()) return false;
        if (use_custom_stop) {
            if (cfg.custom_target_catches > 0 && res.total_catches >= cfg.custom_target_catches) {
                return false;
            }
            if (ctx.clock->now_s() >= custom_deadline) {
                return false;
            }
            return true;
        }
        return res.casts_attempted < max_casts;
    };

    auto maybe_recenter_water = [&](double aim_cam_dx_720, bool body_skew_suspect = false) {
        if (!cfg.recenter_water_after_catch || ctx.should_stop()) {
            return;
        }
        const FixedRecenterResult rc = recenter_camera_on_water(
            ctx, stick, water_anchor, aim_cam_dx_720, cfg.use_onnx, cfg.recenter_tol_norm);
        if (rc.attempted) {
            fixed_fish_tracker.reset();
            if (rc.aligned) {
                detail::emit_info(ctx, "钓后视角已对准水面（步数=" + std::to_string(rc.steps_taken) +
                                           "，水面=" +
                                           std::to_string(static_cast<int>(std::lround(rc.final_water_ratio * 100.0))) +
                                           "%）");
            }
        }
        const bool large_horiz_recenter =
            (rc.total_abs_dx_720 >= kFixedBodyAlignLargeYawDx720) ||
            (std::abs(aim_cam_dx_720) >= kFixedBodyAlignLargeYawDx720);
        if (has_more_casts_planned() && (body_skew_suspect || large_horiz_recenter)) {
            const FixedBodyAlignResult br = align_fixed_spot_body_to_camera(
                ctx, stick, rc, water_anchor, /*trigger_reason_met=*/true,
                res.casts_attempted, body_align_state);
            if (br.triggered) {
                fixed_fish_tracker.reset();
                detail::emit_info(ctx, "视角对准水面后已受控原地微拨对齐角色朝向（0.06s/35%）");
            }
        }
    };

    auto prune_avoid_spots = [&](double now_s) {
        std::erase_if(avoid_spots, [&](const FixedAvoidSpot& sp) { return sp.expire_at_s <= now_s; });
    };

    detail::FishSessionMetricGuard session_guard(
        ctx, "fixed_fishing", "spot", start_t, [&]() {
            detail::FishSessionEndMetric m{};
            m.casts = res.casts_attempted;
            m.catches = res.total_catches;
            m.radiant_catches = radiant_catches;
            m.new_catches = res.new_catches;
            m.red_events = res.red_events;
            m.eats = res.eat_attempts;
            m.escaped = res.escaped;
            m.bite_timeouts = res.bite_timeouts;
            m.reel_timeouts = res.reel_timeouts;
            m.timeouts = res.bite_timeouts + res.reel_timeouts;
            return m;
        });

    auto check_custom_stop = [&]() -> std::optional<FishingStopReason> {
        if (!use_custom_stop) return std::nullopt;
        if (cfg.custom_target_catches > 0 && res.total_catches >= cfg.custom_target_catches) {
            res.message = "已钓够 " + std::to_string(cfg.custom_target_catches) + " 条";
            return FishingStopReason::CustomTargetCatchesReached;
        }
        if (ctx.clock->now_s() >= custom_deadline) {
            res.message = "已达到 " + std::to_string(static_cast<int>(std::lround(eff_max_minutes))) + " 分钟";
            return FishingStopReason::CustomDurationReached;
        }
        return std::nullopt;
    };

    detail::EatDiagnostics eat_diag{};
    auto try_fallback_eat = [&](bool force, const ImageView& ref_frame = {}) -> std::optional<FishingStopReason> {
        if (!cfg.auto_eat || ctx.food == nullptr) {
            eat_diag.set(!cfg.auto_eat ? detail::EatStopReason::Disabled : detail::EatStopReason::StateBlocked);
            res.message = detail::eat_stop_reason_cn(eat_diag.reason);
            return FishingStopReason::OutOfStaminaNoFood;
        }
        if (consecutive_eat_failures >= cfg.max_eat_attempts) {
            eat_diag.set(detail::EatStopReason::MaxAttemptsReached);
            res.message = detail::eat_stop_reason_cn(eat_diag.reason);
            return FishingStopReason::EatCircuitBroken;
        }
        ctx.touch->release_all();
        if (!ref_frame.empty()) {
            (void)retract_if_line_still_active(ctx, ref_frame, 0.18);
        }
        bool effective_force = force;
        if (!ref_frame.empty() && ctx.hud_probe != nullptr &&
            !ctx.hud_probe->is_rod_equipped(ref_frame, *ctx.mapper)) {
            ensure_rod_equipped(ctx, ref_frame);
        }
        if (!effective_force && !ref_frame.empty()) {
            const FoodStatus pre_st = ctx.food->inspect(ref_frame, *ctx.mapper);
            if (pre_st.low_stamina_toast && !pre_st.hunger_zero) {
                effective_force = true;
            }
        }
        AutoEatConfig ecfg{};
        ecfg.max_eat_attempts = cfg.max_eat_attempts;
        ecfg.defer_when_slot_hidden = false;
        bool pre_blocked = false;
        AutoEatResult er = run_safe_eat_guarded(ctx, ecfg, effective_force, 2.6, 0.12, &pre_blocked);
        res.eat_attempts += er.attempts;
        if (pre_blocked && !ctx.should_stop() && ctx.hud_probe != nullptr) {
            if (auto retry_cap = ctx.frames->capture();
                retry_cap.ok() && !retry_cap.value.empty() &&
                !ctx.hud_probe->is_rod_equipped(retry_cap.value.view(), *ctx.mapper)) {
                ensure_rod_equipped(ctx, retry_cap.value.view());
                pre_blocked = false;
                er = run_safe_eat_guarded(ctx, ecfg, effective_force, 2.6, 0.12, &pre_blocked);
                res.eat_attempts += er.attempts;
            }
        }
        if (!pre_blocked && er.outcome == EatOutcome::NotNeeded && !effective_force && !ctx.should_stop()) {
            // 入口已确认低体力，若吐司在等 HUD 窗口内淡出导致 0 点击 NotNeeded，以强制补食补试一次。
            effective_force = true;
            pre_blocked = false;
            er = run_safe_eat_guarded(ctx, ecfg, /*force_attempt=*/true, 2.6, 0.12, &pre_blocked);
            res.eat_attempts += er.attempts;
        }
        if (pre_blocked) {
            ++consecutive_eat_failures;
            detail::emit_warn(ctx, "补食前主界面持续受阻，未能执行补食（失败 " +
                                       std::to_string(consecutive_eat_failures) + "/" +
                                       std::to_string(cfg.max_eat_attempts) + "）");
            if (effective_force || consecutive_eat_failures >= cfg.max_eat_attempts) {
                eat_diag.set(detail::EatStopReason::PreWaitTimeout);
                res.message = detail::eat_stop_reason_cn(eat_diag.reason);
                return FishingStopReason::EatCircuitBroken;
            }
            return std::nullopt;
        }
        switch (er.outcome) {
        case EatOutcome::AteRestored:
        case EatOutcome::OvereatDismissed:
            consecutive_eat_failures = 0;
            eat_diag.reason = detail::EatStopReason::None;
            return std::nullopt;
        case EatOutcome::NotNeeded:
            ++consecutive_eat_failures;
            detail::emit_warn(ctx, "已检出体力不足但补食返回无需进食，拒绝静默放行（失败 " +
                                       std::to_string(consecutive_eat_failures) + "/" +
                                       std::to_string(cfg.max_eat_attempts) + "）");
            if (effective_force || consecutive_eat_failures >= cfg.max_eat_attempts) {
                const bool exhausted = consecutive_eat_failures >= cfg.max_eat_attempts;
                eat_diag.set(detail::classify_eat_stop_reason(er, false, cfg.auto_eat, exhausted));
                res.message = detail::eat_stop_reason_cn(eat_diag.reason);
                return FishingStopReason::EatCircuitBroken;
            }
            return std::nullopt;
        case EatOutcome::NoFoodConfigured:
            eat_diag.set(detail::classify_eat_stop_reason(er, false, cfg.auto_eat));
            res.message = detail::eat_stop_reason_cn(eat_diag.reason);
            return FishingStopReason::OutOfStaminaNoFood;
        case EatOutcome::CircuitBroken:
            ++consecutive_eat_failures;
            eat_diag.set(detail::classify_eat_stop_reason(
                er, false, cfg.auto_eat, consecutive_eat_failures >= cfg.max_eat_attempts));
            res.message = detail::eat_stop_reason_cn(eat_diag.reason);
            return FishingStopReason::EatCircuitBroken;
        case EatOutcome::Stopped:
            return FishingStopReason::Stopped;
        case EatOutcome::CaptureFailed:
            return FishingStopReason::CaptureFailed;
        }
        return std::nullopt;
    };

    auto record_catch = [&](const ReelResult& rr, bool is_gold_shadow) -> bool {
        detail::SettleReelOptions sopts{};
        sopts.ocr_catch_name = cfg.ocr_catch_name;
        sopts.radiant_screenshot = cfg.radiant_screenshot.enabled;
        sopts.strict_pond_result = false;
        sopts.max_dialogue_dismiss_clicks = 8;
        sopts.dialogue_dismiss_sleep_s = 0.45;
        if (use_custom_stop) {
            sopts.deadline_s = custom_deadline;
        }
        const detail::SettleReelResult settled = detail::settle_reel_outcome(ctx, rr, sopts);
        if (settled.outcome == detail::SettledReelOutcome::Stopped) {
            res.reason = FishingStopReason::Stopped;
            if (res.message.empty()) {
                res.message = detail::fishing_stop_reason_cn(res.reason);
            }
            return false;
        }
        if (settled.outcome != detail::SettledReelOutcome::Caught) {
            ++res.escaped;
            detail::emit_fish_cast_result(ctx, "fixed_fishing", "fixed", session_guard.session_id(),
                                          "escaped", res.escaped, res.bite_timeouts, res.reel_timeouts);
            detail::emit_warn(ctx, "第 " + std::to_string(res.casts_attempted) +
                                       (settled.confirmed_by_line_snap_ocr
                                            ? " 竿检测到断线/脱钩提示，不计入钓获条数"
                                            : " 竿未检测到有效渔获提示，按断线/脱钩处理不计入钓获条数"));
            return false;
        }

        ++res.total_catches;
        if (settled.is_new_catch) {
            ++res.new_catches;
        }
        const std::optional<std::string> fish_name = cfg.ocr_catch_name ? settled.fish_name : std::nullopt;
        if (fish_name.has_value()) {
            res.harvest_counts[*fish_name] += 1;
        }
        if (settled.is_radiant) {
            ++radiant_catches;
            if (cfg.radiant_screenshot.enabled) {
                const ImageView primary_shot =
                    ((settled.is_new_catch || settled.is_radiant) && !rr.dialogue_frame.empty())
                        ? rr.dialogue_frame.view()
                        : (!settled.radiant_live_frame.empty()
                               ? settled.radiant_live_frame.view()
                               : (!rr.best_toast_full_frame.empty() ? rr.best_toast_full_frame.view()
                                                                    : rr.end_frame.view()));
                const ImageView fallback_shot =
                    !rr.end_frame.empty() ? rr.end_frame.view() : rr.dialogue_frame.view();
                (void)save_radiant_catch_screenshot(
                    ctx, cfg.radiant_screenshot, primary_shot, fallback_shot,
                    fish_name.value_or(""), "fixed");
            }
        }
        const std::string tag_new = settled.is_new_catch ? "（新图鉴！）" : "";
        const std::string tag_rad = settled.is_radiant ? "【焕彩】" : "";
        const std::string fname =
            fish_name.has_value()
                ? *fish_name
                : std::string(cfg.ocr_catch_name ? "已上鱼（待图鉴识别）" : "已上鱼（未开启鱼名识别）");
        detail::emit_ok(ctx, "第 " + std::to_string(res.casts_attempted) +
                                 (use_custom_stop ? std::string() : ("/" + std::to_string(max_casts))) +
                                 " 竿上鱼：" + fname + tag_rad + tag_new + "｜累计上鱼 " +
                                 std::to_string(res.total_catches) +
                                 " / 等咬超时 " + std::to_string(res.bite_timeouts) +
                                 " / 收线超时 " + std::to_string(res.reel_timeouts) +
                                 " / 断线脱钩 " + std::to_string(res.escaped) +
                                 " / 红线 " + std::to_string(res.red_events) +
                                 " / 补食 " + std::to_string(res.eat_attempts));
        detail::FishCatchMetric cm{};
        cm.task = session_guard.task();
        cm.mode = session_guard.mode();
        cm.session_id = session_guard.session_id();
        cm.fish_name = fish_name.value_or("");
        cm.is_radiant = settled.is_radiant;
        cm.is_new = settled.is_new_catch;
        cm.is_gold_shadow = is_gold_shadow;
        cm.casts = res.casts_attempted;
        cm.catches = res.total_catches;
        cm.red_events = res.red_events;
        cm.eats = res.eat_attempts;
        cm.escaped = res.escaped;
        cm.bite_timeouts = res.bite_timeouts;
        cm.reel_timeouts = res.reel_timeouts;
        cm.timeouts = res.bite_timeouts + res.reel_timeouts;
        cm.duration_s = session_guard.elapsed_s();
        detail::emit_fish_catch(ctx, cm);
        return true;
    };

    FixedWaitCallbacks wait_cbs{};
    wait_cbs.check_network = [&](const ImageView& fv,
                                 bool require_visual_hint,
                                 FishingStopReason& out_reason,
                                 std::string& out_code,
                                 std::string& out_msg) -> int {
        const int rc = check_fixed_network(fv, require_visual_hint);
        if (rc < 0) {
            out_reason = res.reason;
            out_code = res.error_code;
            out_msg = res.message;
        }
        return rc;
    };
    wait_cbs.try_eat = [&](bool force, const ImageView& ref_fv) -> std::optional<FishingStopReason> {
        return try_fallback_eat(force, ref_fv);
    };
    wait_cbs.claim_footprints = [&](const ImageView& fv, bool is_startup) -> FixedWaitFootprintsStatus {
        const FootprintsBoundaryKind boundary =
            is_startup ? FootprintsBoundaryKind::Startup : FootprintsBoundaryKind::PatrolGap;
        const auto fp_r = detail::maybe_claim_hud_footprints_scheduled(ctx, fv, fp_state, boundary);
        res.footprints_claimed = fp_state.total_claimed;
        if (!fp_r.triggered) {
            return FixedWaitFootprintsStatus::NotTriggered;
        }
        return fp_r.returned_to_hud ? FixedWaitFootprintsStatus::ClaimedReturnedHud
                                    : FixedWaitFootprintsStatus::FailedReturnHud;
    };
    wait_cbs.prepare_before_first_cast = [&](const ImageView& fv) -> bool {
        if (res.casts_attempted != 0) return false;
        ensure_rod_equipped(ctx, fv);
        return !ctx.should_stop() && detail::maybe_untrack_left_memo(ctx, fv);
    };

    for (int step = 0; step < max_loop_steps && (use_custom_stop || res.casts_attempted < max_casts); ++step) {
        if (ctx.should_stop()) {
            res.reason = FishingStopReason::Stopped;
            break;
        }
        if (const auto stop_r = check_custom_stop(); stop_r.has_value()) {
            res.reason = *stop_r;
            detail::emit_info(ctx, "已满足自定义停止条件（" + res.message + "），定点自动钓鱼安全收尾");
            break;
        }

        const bool strict_shadow_mode = cfg.auto_aim && cfg.require_fish_shadow;
        double session_aim_cam_dx = 0.0;
        std::optional<Point> bobber_hint;
        bool target_is_gold_shadow = false;
        bool cast_confirmed = false;
        std::optional<FishShadow> last_aimed_fish;
        FixedWaterScene active_scene{};

        if (strict_shadow_mode) {
            // Stage 0：独立等鱼状态机（0.25s 周期，连续 2 帧 / 120ms 复检，不消耗 max_loop_steps，0 左摇杆）。
            prune_avoid_spots(ctx.clock->now_s());
            wait_state.last_call_check_t = last_call_check_t;
            const FixedWaitFishResult wr = wait_for_fish_shadow(
                ctx, cfg, stick, water_anchor, fixed_fish_tracker, avoid_spots,
                use_custom_stop, custom_deadline, wait_state, wait_cbs);
            last_call_check_t = wait_state.last_call_check_t;

            if (wr.status == FixedWaitStatus::Stopped) {
                res.reason = FishingStopReason::Stopped;
                if (!wr.message.empty()) {
                    res.message = wr.message;
                    detail::emit_warn(ctx, res.message);
                }
                break;
            }
            if (wr.status == FixedWaitStatus::CustomDurationReached) {
                res.reason = FishingStopReason::CustomDurationReached;
                res.message = "已达到 " + std::to_string(static_cast<int>(std::lround(eff_max_minutes))) + " 分钟";
                detail::emit_info(ctx, "已满足自定义停止条件（" + res.message + "），定点自动钓鱼安全收尾");
                break;
            }
            if (wr.status == FixedWaitStatus::BagFullOrToolBroken) {
                res.reason = FishingStopReason::BagFullOrToolBroken;
                res.message = wr.message;
                break;
            }
            if (wr.status == FixedWaitStatus::OutOfStaminaNoFood) {
                res.reason = FishingStopReason::OutOfStaminaNoFood;
                break;
            }
            if (wr.status == FixedWaitStatus::EatCircuitBroken) {
                res.reason = FishingStopReason::EatCircuitBroken;
                break;
            }
            if (wr.status == FixedWaitStatus::NetworkFatal) {
                res.reason = FishingStopReason::NetworkFatal;
                res.error_code = wr.error_code;
                res.message = wr.message;
                break;
            }
            if (wr.status == FixedWaitStatus::CaptureFailed) {
                res.reason = FishingStopReason::CaptureFailed;
                res.message = wr.message;
                break;
            }
            if (wr.status == FixedWaitStatus::AlreadyCast) {
                cast_confirmed = true;
            } else {
                // Stage 1（严格鱼影门禁 + 复用海钓策略，绝不无鱼盲抛，0 左摇杆位移）。
                active_scene = wr.scene;
                FishShadow target_fish = wr.target_track.latest;
                std::optional<std::pair<double, double>> init_vel =
                    cast_prof.predictive_lead ? wr.init_vel : std::nullopt;
                const int next_cast = res.casts_attempted + 1;
                {
                    JsonValue shot_meta = JsonValue::object();
                    shot_meta.set("count", std::max(1, wr.visible_shadow_count));
                    shot_meta.set("quality", std::string(fish_quality_to_string(target_fish.quality)));
                    shot_meta.set("target", std::string(cfg.target_quality));
                    shot_meta.set("water_kind", std::string(fixed_water_kind_to_string(active_scene.kind)));
                    shot_meta.set("water_ratio", active_scene.water_ratio);
                    detail::emit_shot(ctx, "fish", "shadow_seen", "shadow_seen", &shot_meta);
                }

                bool aimed_released = false;
                bool fatal_abort = false;
                bool clamped_retried = false;
                bool invalid_knob_aborted = false;
                bool stamina_retried = false;
                const bool strict_hit_flag = has_effective_bobber_detector(ctx);
                const bool guard_bazaar_comp = (active_scene.kind == FixedWaterKind::BazaarCanal);

                while (!ctx.should_stop()) {
                    const auto live_fish_fn =
                        make_fixed_spot_live_fish_fn(ctx, active_scene, cfg.use_onnx, cfg.target_quality);
                    const LocalFishDetectFn local_fish_fn =
                        make_fixed_spot_local_fish_fn(ctx, active_scene, cfg.use_onnx, cfg.target_quality);
                    detail::emit_info(ctx, "第 " + std::to_string(next_cast) +
                                               (use_custom_stop ? std::string() : ("/" + std::to_string(max_casts))) +
                                               " 竿：已双帧确认鱼影（水域=" +
                                               std::string(fixed_water_kind_to_string(active_scene.kind)) +
                                               "，策略=" + std::string(cast_strategy_to_string(cfg.cast_strategy)) +
                                               "），瞄准 (" + std::to_string(target_fish.cx) + "," +
                                               std::to_string(target_fish.cy) + ")……");

                    const AimCastOutcome ar = aim_and_cast_reticle_guarded(
                        ctx, {target_fish.cx, target_fish.cy},
                        cfg.cast_hold_s, /*timeout_s=*/4.5,
                        /*strict_hit=*/strict_hit_flag, /*cancel_down=*/true,
                        OceanSide::None, /*guard_competitor=*/guard_bazaar_comp,
                        guard_bazaar_comp ? active_scene.water_mask_small.view() : ImageView{},
                        live_fish_fn, init_vel, cfg.cast_strategy, local_fish_fn,
                        {}, cfg.use_onnx);

                    if (ctx.should_stop() || ar.status == AimCastStatus::Stopped) {
                        res.reason = FishingStopReason::Stopped;
                        fatal_abort = true;
                        break;
                    }
                    if (ar.status == AimCastStatus::CaptureFailed) {
                        res.reason = FishingStopReason::CaptureFailed;
                        res.message = "瞄准期间截屏失败，中止本轮抛竿";
                        fatal_abort = true;
                        break;
                    }
                    if (ar.status == AimCastStatus::CastRejected || ar.cast_rejected) {
                        if (ar.invalid_knob_early_abort && !clamped_retried) {
                            clamped_retried = true;
                            invalid_knob_aborted = true;
                            avoid_spots.push_back({{target_fish.cx, target_fish.cy}, ctx.clock->now_s() + 3.0});
                            funnel.record_aim_cancel();
                            detail::emit_warn(ctx, "抛竿摇杆红球早停，暂避当前鱼影 3s 并继续等鱼（绝不移动站位）");
                            break;
                        }
                        funnel.record_verify_reject();
                        res.reason = FishingStopReason::RejectCastSpot;
                        res.message = "当前位置无法钓鱼，已停机";
                        detail::emit_warn(ctx, res.message);
                        fatal_abort = true;
                        break;
                    }
                    if (ar.status == AimCastStatus::StaminaExhausted || ar.stamina_exhausted) {
                        if (const auto stop_r = try_fallback_eat(/*force=*/true, ar.last_frame.view());
                            stop_r.has_value()) {
                            res.reason = *stop_r;
                            fatal_abort = true;
                            break;
                        }
                        if (!stamina_retried && !ctx.should_stop()) {
                            stamina_retried = true;
                            if (const auto re = reacquire_nearby_fish(
                                    ctx, target_fish, live_fish_fn, nullptr, kReacquireFishRadiusPx720, 3, 0.15);
                                re.has_value()) {
                                target_fish = re->fish;
                                init_vel.reset();
                                detail::emit_info(ctx, "补食后原地重锁邻近鱼影 (" + std::to_string(target_fish.cx) +
                                                           "," + std::to_string(target_fish.cy) + ")，继续瞄准抛竿……");
                                continue;
                            }
                        }
                        break;
                    }
                    if (ar.status == AimCastStatus::Clamped) {
                        if (!clamped_retried && !ctx.should_stop()) {
                            clamped_retried = true;
                            if (ar.final_fish.x > 0 || ar.final_fish.y > 0) {
                                target_fish.cx = ar.final_fish.x;
                                target_fish.cy = ar.final_fish.y;
                            }
                            const double max_yaw = std::min(cast_prof.clamp_retry_cam_max_total_dx, 260.0);
                            const int yaw_iters = std::min(cast_prof.clamp_retry_cam_max_iters, 2);
                            center_camera_yaw_only(ctx, stick, target_fish, live_fish_fn, session_aim_cam_dx,
                                                   max_yaw, yaw_iters, cfg.cast_strategy);
                            if (auto rc_cap = ctx.frames->capture(); rc_cap.ok() && !rc_cap.value.empty()) {
                                const FixedWaterScene refreshed = detect_fixed_spot_scene_only(
                                    ctx, rc_cap.value.view(), cfg.use_onnx, water_anchor.anchor_kind);
                                if (refreshed.kind != FixedWaterKind::Unknown) {
                                    active_scene = refreshed;
                                }
                            }
                            init_vel.reset();
                            continue;
                        }
                        avoid_spots.push_back({{target_fish.cx, target_fish.cy}, ctx.clock->now_s() + 3.0});
                        funnel.record_aim_cancel();
                        detail::emit_info(ctx, "鱼影超距触限，暂避该坐标 3s 并继续等待更近鱼影（绝不盲抛）");
                        break;
                    }
                    if (ar.cast_released) {
                        aimed_released = true;
                        last_aimed_fish = target_fish;
                        target_is_gold_shadow = target_fish.is_gold;
                        if (ar.final_bobber.x > 0 || ar.final_bobber.y > 0) {
                            bobber_hint = ar.final_bobber;
                        }
                        detail::emit_info(ctx, "第 " + std::to_string(next_cast) + " 竿：浮标锁鱼抛竿");
                        break;
                    }

                    // strict_hit 超时取消或竞钓中止：绝不滑落直抛，安全返回等鱼。
                    funnel.record_aim_cancel();
                    detail::emit_info(ctx, "第 " + std::to_string(next_cast) +
                                               " 竿未锁中目标鱼影，已安全取消抛竿（绝不无鱼盲抛）");
                    break;
                }

                if (fatal_abort) {
                    break;
                }
                if (!aimed_released) {
                    maybe_recenter_water(session_aim_cam_dx, invalid_knob_aborted);
                    fixed_fish_tracker.reset();
                    continue;
                }
            }
        } else {
            // 经典兼容模式（auto_aim=false 直抛，或 auto_aim=true && require_fish_shadow=false 兼容无鱼直抛）。
            const double cap_t0 = ctx.clock->now_s();
            auto cap = ctx.frames->capture();
            if (!cap.ok()) {
                res.reason = FishingStopReason::CaptureFailed;
                res.message = cap.error;
                break;
            }
            const double fv_cap_t = ctx.clock->now_s();
            funnel.record_stage_s(FunnelStage::Capture, std::max(0.0, fv_cap_t - cap_t0));
            const ImageView fv = cap.value.view();

            if (detail::dismiss_incoming_call_if_present(ctx, fv, last_call_check_t, 1.5)) {
                continue;
            }
            if (const int net_rc = check_fixed_network(fv, /*require_visual_hint=*/true); net_rc < 0) {
                break;
            } else if (net_rc > 0) {
                continue;
            }

            const auto center_texts = ocr_texts(ctx, fv, ctx.mapper->roi("center_toast"));
            if (is_bag_full_texts(center_texts)) {
                res.reason = FishingStopReason::BagFullOrToolBroken;
                res.message = "检测到背包已满或鱼竿耐久/鱼饵不足";
                break;
            }

            {
                const auto rec = recover_from_accidental_dialogue(ctx, nullptr, 12.0, /*relock_pitch_after=*/false, &fv);
                if (rec.was_blocked) {
                    continue;
                }
            }

            const bool idle_now = is_idle_hud(ctx, fv);
            if (!idle_now) {
                if (const int net_rc = check_fixed_network(fv, /*require_visual_hint=*/false); net_rc < 0) {
                    break;
                } else if (net_rc > 0) {
                    continue;
                }
                if (detail::dismiss_blocking_overlay_if_safe(ctx, fv)) {
                    continue;
                }
            }

            if (res.casts_attempted == 0) {
                ensure_rod_equipped(ctx, fv);
                if (!ctx.should_stop() && detail::maybe_untrack_left_memo(ctx, fv)) {
                    continue;
                }
            }

            if (cfg.auto_claim_footprints && idle_now && !ctx.should_stop() &&
                (!wait_state.startup_fp_checked || (fv_cap_t - wait_state.last_fp_poll_t) >= 3.0)) {
                const FootprintsBoundaryKind boundary =
                    wait_state.startup_fp_checked ? FootprintsBoundaryKind::PatrolGap : FootprintsBoundaryKind::Startup;
                wait_state.startup_fp_checked = true;
                wait_state.last_fp_poll_t = fv_cap_t;
                const auto fp_r = detail::maybe_claim_hud_footprints_scheduled(ctx, fv, fp_state, boundary);
                res.footprints_claimed = fp_state.total_claimed;
                if (fp_r.triggered) {
                    if (!fp_r.returned_to_hud) {
                        res.reason = FishingStopReason::Stopped;
                        res.message = "足迹领奖后未能确认返回主世界 HUD，安全停止定点钓鱼";
                        detail::emit_warn(ctx, res.message);
                        break;
                    }
                    continue;
                }
            }

            bool zero_stamina = false;
            if (ctx.food != nullptr) {
                const FoodStatus fst = ctx.food->inspect(fv, *ctx.mapper);
                zero_stamina = fst.hunger_zero || fst.low_stamina_toast;
                if (zero_stamina) {
                    if (const auto stop_r = try_fallback_eat(/*force=*/false, fv); stop_r.has_value()) {
                        res.reason = *stop_r;
                        break;
                    }
                    continue;
                }
            }

            cast_confirmed = (!idle_now && !zero_stamina && ctx.hud_probe != nullptr);
            if (!cast_confirmed) {
                bool aimed_released = false;
                bool attempted_aim = false;
                const int next_cast = res.casts_attempted + 1;
                if (cfg.auto_aim && has_effective_bobber_detector(ctx)) {
                    const FixedSpotDetection det = detect_fixed_spot_scene_and_fish(
                        ctx, fv, cfg.use_onnx, cfg.target_quality, water_anchor.anchor_kind, false);
                    active_scene = det.scene;
                    if (!water_anchor.initialized && det.scene.water_ratio >= 0.05) {
                        water_anchor = build_fixed_water_anchor(det.scene);
                    }
                    const double s = std::max(0.25, ctx.mapper->scale());
                    (void)fixed_fish_tracker.update(
                        fv_cap_t, det.shadows, s, det.scene.water_mask_small.view(), fv.width(), fv.height());
                    const Rect safe_f = ctx.mapper->safe_rect();
                    const Point player_pt{
                        static_cast<int>(std::lround(safe_f.x + safe_f.w * 0.5)),
                        static_cast<int>(std::lround(safe_f.y + 410.0 * s)),
                    };
                    if (!det.shadows.empty()) {
                        FishShadow target_fish = det.shadows.front();
                        if (const auto best = select_fixed_spot_target_fish(
                                fixed_fish_tracker, player_pt, cfg.target_quality, s,
                                /*require_confirmed=*/false, /*include_high_conf_first_frame=*/true);
                            best.has_value()) {
                            target_fish = best->latest;
                        }
                        const auto live_fish_fn =
                            make_fixed_spot_live_fish_fn(ctx, active_scene, cfg.use_onnx, cfg.target_quality);
                        const LocalFishDetectFn local_fish_fn =
                            make_fixed_spot_local_fish_fn(ctx, active_scene, cfg.use_onnx, cfg.target_quality);
                        attempted_aim = true;
                        const AimCastOutcome ar = aim_and_cast_reticle_guarded(
                            ctx, {target_fish.cx, target_fish.cy},
                            cfg.cast_hold_s, /*timeout_s=*/4.5,
                            /*strict_hit=*/false, /*cancel_down=*/true,
                            OceanSide::None, /*guard_competitor=*/false, {},
                            live_fish_fn, std::nullopt, cfg.cast_strategy, local_fish_fn,
                            {}, cfg.use_onnx);
                        if (ctx.should_stop() || ar.status == AimCastStatus::Stopped) {
                            res.reason = FishingStopReason::Stopped;
                            break;
                        }
                        if (ar.status == AimCastStatus::CaptureFailed) {
                            res.reason = FishingStopReason::CaptureFailed;
                            res.message = "瞄准期间截屏失败，中止本轮抛竿";
                            break;
                        }
                        if (ar.status == AimCastStatus::StaminaExhausted || ar.stamina_exhausted) {
                            if (const auto stop_r = try_fallback_eat(/*force=*/true, ar.last_frame.view());
                                stop_r.has_value()) {
                                res.reason = *stop_r;
                                break;
                            }
                            continue;
                        }
                        if (ar.status == AimCastStatus::CastRejected || ar.cast_rejected) {
                            funnel.record_verify_reject();
                            res.reason = FishingStopReason::RejectCastSpot;
                            res.message = "当前位置无法钓鱼，已停机";
                            detail::emit_warn(ctx, res.message);
                            break;
                        }
                        aimed_released = ar.cast_released;
                        if (ar.cancelled && !aimed_released) {
                            funnel.record_aim_cancel();
                            maybe_recenter_water(session_aim_cam_dx, ar.invalid_knob_early_abort);
                            continue;
                        }
                        if (aimed_released) {
                            target_is_gold_shadow = target_fish.is_gold;
                            if (ar.final_bobber.x > 0 || ar.final_bobber.y > 0) {
                                bobber_hint = ar.final_bobber;
                            }
                        }
                    } else {
                        detail::emit_info(ctx, "第 " + std::to_string(next_cast) + "/" + std::to_string(max_casts) +
                                                   " 竿：未发现目标鱼影，按兼容直抛模式抛竿");
                    }
                } else {
                    detail::emit_info(ctx, "第 " + std::to_string(next_cast) + "/" + std::to_string(max_casts) +
                                               " 竿：正在蓄力抛竿……");
                    if (cfg.recenter_water_after_catch && !water_anchor.initialized) {
                        const FixedWaterScene init_sc =
                            detect_fixed_spot_scene_only(ctx, fv, cfg.use_onnx, water_anchor.anchor_kind);
                        if (init_sc.water_ratio >= 0.05) {
                            water_anchor = build_fixed_water_anchor(init_sc);
                        }
                    }
                }
                if (!aimed_released && !attempted_aim) {
                    if (ctx.touch->down(0, cast_pt.x, cast_pt.y)) {
                        ctx.clock->sleep_s(cfg.cast_hold_s);
                        if (!ctx.touch->up(0)) {
                            ctx.touch->release_all();
                        }
                    } else {
                        continue;
                    }
                } else if (!aimed_released) {
                    maybe_recenter_water(session_aim_cam_dx, false);
                    continue;
                }
            }
        }

        if (!cast_confirmed) {
            // auto_aim 释竿与直抛统一进入 0ms 首帧先查 !is_idle_hud 的极速确认窗：
            // 正常离手首帧零盲等、零 OCR 直接进入等咬；若遇满包/断竿/缺体仍停留在空闲态，则精准停机或补食。
            {
                const double confirm_start = ctx.clock->now_s();
                const double confirm_deadline = confirm_start + cfg.cast_confirm_timeout_s;
                bool need_retry_loop = false;
                bool should_abort = false;
                int confirm_poll_idx = 0;
                while (ctx.clock->now_s() <= confirm_deadline) {
                    if (ctx.should_stop()) {
                        res.reason = FishingStopReason::Stopped;
                        should_abort = true;
                        break;
                    }
                    // 首轮先抓帧判 !is_idle_hud 再决定是否休眠，彻底砍掉无条件前置 120ms 盲等。
                    if (confirm_poll_idx > 0) {
                        ctx.clock->sleep_s(cfg.cast_confirm_poll_s);
                        if (ctx.should_stop()) {
                            res.reason = FishingStopReason::Stopped;
                            should_abort = true;
                            break;
                        }
                    }
                    ++confirm_poll_idx;
                    auto c = ctx.frames->capture();
                    if (!c.ok()) {
                        res.reason = FishingStopReason::CaptureFailed;
                        res.message = c.error;
                        should_abort = true;
                        break;
                    }
                    // 先用 is_idle_hud 判抛竿是否已离手生效；若松手首 1~2 帧处于 UI 淡出过渡期，先等 40ms 复检再跑 OCR，
                    // 避免动画过渡帧误触发 350~580ms 同步 OCR 阻塞等咬钩。
                    const bool left_idle_hud = (ctx.hud_probe != nullptr && !is_idle_hud(ctx, c.value.view()));
                    if (left_idle_hud) {
                        cast_confirmed = true;
                        break;
                    }
                    const bool allow_confirm_ocr =
                        (ctx.hud_probe == nullptr) || (confirm_poll_idx >= 3) ||
                        ((ctx.clock->now_s() - confirm_start) >= 0.08);
                    if (allow_confirm_ocr) {
                        const auto ttexts = ocr_texts(ctx, c.value.view(), ctx.mapper->roi("center_toast"));
                        if (is_bag_full_texts(ttexts)) {
                            res.reason = FishingStopReason::BagFullOrToolBroken;
                            should_abort = true;
                            break;
                        }
                        if (is_reject_cast_texts(ttexts)) {
                            funnel.record_verify_reject();
                            res.reason = FishingStopReason::RejectCastSpot;
                            res.message = "当前位置无法钓鱼，已停机";
                            should_abort = true;
                            break;
                        }
                        if (is_no_stamina_texts(ttexts)) {
                            if (const auto stop_r = try_fallback_eat(/*force=*/true, c.value.view()); stop_r.has_value()) {
                                res.reason = *stop_r;
                                should_abort = true;
                            } else {
                                need_retry_loop = true;
                            }
                            break;
                        }
                        if (ctx.hud_probe == nullptr) {
                            cast_confirmed = true;
                            break;
                        }
                    }
                }
                if (should_abort) {
                    break;
                }
                if (need_retry_loop) {
                    continue;
                }
            }
            if (!cast_confirmed) {
                ++res.cancelled_casts;
                funnel.record_empty_cast();
                detail::emit_warn(ctx, "抛竿未确认生效（已取消/未离手，累计 " +
                                           std::to_string(res.cancelled_casts) + " 次），检查弹窗与体力后重试");
                auto after = ctx.frames->capture();
                if (after.ok()) {
                    const ImageView av = after.value.view();
                    if (const int net_rc = check_fixed_network(av, /*require_visual_hint=*/false); net_rc < 0) {
                        break;
                    } else if (net_rc > 0) {
                        continue;
                    }
                    if (recover_from_accidental_dialogue(ctx, nullptr, 12.0, /*relock_pitch_after=*/false, &av).was_blocked) {
                        continue;
                    }
                    if (ctx.food != nullptr) {
                        const auto fst = ctx.food->inspect(av, *ctx.mapper);
                        if (fst.hunger_zero || fst.low_stamina_toast) {
                            if (const auto stop_r = try_fallback_eat(/*force=*/true, av); stop_r.has_value()) {
                                res.reason = *stop_r;
                                break;
                            }
                        }
                    }
                }
                maybe_recenter_water(session_aim_cam_dx, false);
                continue;
            }
        }

        ++res.casts_attempted;
        funnel.record_cast();
        const double cast_cycle_t0 = ctx.clock->now_s();
        const double find_ms = std::max(0.0, (cast_cycle_t0 - fixed_find_t0) * 1000.0);
        funnel.record_stage_ms(FunnelStage::FindFish, find_ms);
        PETIT_DBG_LOG(ctx, "[TELEM][FIND] algo=fixed cast=" + std::to_string(res.casts_attempted) +
                               " find_ms=" + std::to_string(static_cast<int>(std::lround(find_ms))));

        // Stage 2：等咬钩（30Hz Deadline + 按钮小 ROI 零浮点 LUT 黄波极速检测 + 按需 is_idle_hud 校验 + 每 6 帧安全精搜）。
        constexpr int kSafetyRefineStride = 6;
        constexpr int kIdleCheckStrideAfterGrace = 6;
        CastButtonWatcher btn_watcher;
        const double wait_start = ctx.clock->now_s();
        IKnockGate* knock_gate = cfg.use_knock_audio ? ctx.knock_gate : nullptr;
        bool knock_was_available = false;
        bool knock_failure_logged = false;
        bool knock_veto_logged = false;
        int knock_logged_count = 0;
        if (knock_gate != nullptr) {
            knock_gate->arm(wait_start);
            knock_was_available = knock_gate->available(wait_start);
        }
        double last_wait_metric_t = wait_start;
        double last_friend_popup_t = wait_start;
        int wait_frame_idx = 0;
        int idle_reappear_streak = 0;
        bool got_bite = false;
        bool got_early_dialogue = false;
        bool cast_cancelled = false;
        bool duration_expired_waiting = false;
        Image early_dialogue_frame;
        Image calm_button_baseline;
        bool fatal_stop = false;
        double effective_bite_timeout_s = cfg.bite_timeout_s;

        while ((ctx.clock->now_s() - wait_start) < effective_bite_timeout_s) {
            const double iter_start_s = ctx.clock->now_s();
            const double next_tick_s = iter_start_s + kWaitBiteFastPollS;
            if (ctx.should_stop()) {
                res.reason = FishingStopReason::Stopped;
                fatal_stop = true;
                break;
            }
            if (use_custom_stop && iter_start_s >= custom_deadline) {
                duration_expired_waiting = true;
                break;
            }
            auto c = ctx.frames->capture();
            if (!c.ok()) {
                res.reason = FishingStopReason::CaptureFailed;
                res.message = c.error;
                fatal_stop = true;
                break;
            }
            const ImageView wv = c.value.view();
            const double now_wait_t = ctx.clock->now_s();
            bool knock_protects_visual = false;
            if (knock_gate != nullptr) {
                const bool avail = knock_gate->available(now_wait_t);
                if (avail) {
                    knock_was_available = true;
                    const int k_cnt = knock_gate->knocks();
                    const double k_silent = knock_gate->silent_seconds(now_wait_t);
                    if (k_cnt > knock_logged_count) {
                        knock_logged_count = k_cnt;
                        detail::emit_info(ctx, "检测到碰钩声（第 " + std::to_string(k_cnt) + " 次），继续等咬钩");
                    }
                    if (k_cnt > 0 && k_silent < kKnockSilenceSeconds) {
                        knock_protects_visual = true;
                        effective_bite_timeout_s = std::max(
                            effective_bite_timeout_s, std::min(16.0, cfg.bite_timeout_s + 4.0));
                    } else if (k_silent >= kKnockSilenceSeconds) {
                        detail::emit_info(ctx, "连续 5.5 秒未闻碰钩声，判定未入鱼口提前收竿");
                        (void)retract_cast_and_wait(ctx);
                        cast_cancelled = true;
                        break;
                    }
                } else if (knock_was_available && !knock_failure_logged) {
                    knock_failure_logged = true;
                    detail::emit_info(ctx, "碰钩声监听在等待中失效，降级为纯视觉等咬钩");
                }
            }
            const int cur_frame_idx = wait_frame_idx++;
            const bool safety_refine = ((cur_frame_idx % kSafetyRefineStride) == 0);
            const CastButtonWatchResult btn = btn_watcher.step(wv, *ctx.mapper, now_wait_t);
            if (calm_button_baseline.empty() && !btn.candidate && !btn.triggered &&
                (now_wait_t - wait_start) >= 0.20) {
                calm_button_baseline = c.value.clone();
            }

            bool idle_checked = false;
            bool idle_now = false;
            auto check_idle_once = [&]() -> bool {
                if (!idle_checked) {
                    idle_checked = true;
                    idle_now = is_idle_hud(ctx, wv);
                }
                return idle_now;
            };

            // 按钮小 ROI 黄波/金环已确认时，仅按需校验 1 次 !is_idle_hud() 即刻提竿（<0.05ms），消除每帧 5 尺度空跑。
            const bool bite_by_ring = btn.triggered && !check_idle_once();
            BiteGateResult gate{};
            std::optional<BiteHit> bite_hit;
            if (!bite_by_ring && ctx.bite->ready()) {
                gate = BiteDetector::evaluate_bite_gate(wv, *ctx.mapper, bobber_hint, /*sample_cast_ring=*/false);
                if (gate.bobber_triggered || btn.candidate || safety_refine) {
                    bite_hit = ctx.bite->detect(wv, *ctx.mapper);
                }
            }
            const bool bite_by_icon = bite_hit.has_value();
            const double cur_fps = base_fps(ActivityPhase::WaitBite);
            const double best_gold_ratio = std::max({btn.ring_ratio, btn.wave_ratio, gate.bobber_gold_ratio});
            const double total_gate_ms = btn.elapsed_ms + gate.elapsed_ms;
            if (bite_by_icon || bite_by_ring) {
                emit_wait_bite_metric(ctx,
                                      total_gate_ms,
                                      best_gold_ratio,
                                      bite_hit ? bite_hit->cc_score : 0.0,
                                      cur_fps,
                                      btn.candidate || gate.bobber_triggered,
                                      safety_refine);
                got_bite = true;
                {
                    // 咬钩窗口是短瞬事件，错过就没了：带上命中方式与得分，便于后续校准检测器
                    JsonValue shot_meta = JsonValue::object();
                    shot_meta.set("elapsed_ms", total_gate_ms);
                    shot_meta.set("by_ring", bite_by_ring);
                    shot_meta.set("cc_score", bite_hit ? bite_hit->cc_score : 0.0);
                    shot_meta.set("cast", res.casts_attempted);
                    detail::emit_shot(ctx, "bite", bite_by_ring ? "ring" : "icon", "bite", &shot_meta);
                }
                if (bite_by_ring) {
                    detail::emit_info(ctx, "第 " + std::to_string(res.casts_attempted) +
                                               " 竿由主按钮小 ROI 黄波极速命中咬钩");
                }
                break;
            }
            if ((now_wait_t - last_wait_metric_t) >= 2.0) {
                last_wait_metric_t = now_wait_t;
                emit_wait_bite_metric(ctx,
                                      total_gate_ms,
                                      best_gold_ratio,
                                      0.0,
                                      cur_fps,
                                      btn.candidate || gate.bobber_triggered,
                                      safety_refine);
            }
            if (is_non_choice_dialogue(ctx.dialogue, wv, *ctx.mapper)) {
                got_early_dialogue = true;
                early_dialogue_frame = std::move(c.value);
                break;
            }
            (void)detail::dismiss_incoming_call_if_present(ctx, wv, last_call_check_t, 1.5);
            if (detail::dismiss_friend_summary_if_present(ctx, wv, last_friend_popup_t, 1.2)) {
                idle_reappear_streak = 0;
                continue;
            }
            if ((ctx.clock->now_s() - wait_start) >= cfg.bite_cancel_grace_s) {
                if (idle_checked || idle_reappear_streak > 0 || (cur_frame_idx % kIdleCheckStrideAfterGrace) == 0) {
                    if (check_idle_once()) {
                        ++idle_reappear_streak;
                        if (idle_reappear_streak >= 3) {
                            if (knock_protects_visual) {
                                if (!knock_veto_logged) {
                                    knock_veto_logged = true;
                                    detail::emit_info(
                                        ctx, "已检测到碰钩声（" + std::to_string(knock_logged_count) +
                                                 " 次），暂停视觉提前收竿，继续等咬钩");
                                }
                                idle_reappear_streak = 0;
                                continue;
                            }
                            cast_cancelled = true;
                            break;
                        }
                    } else {
                        idle_reappear_streak = 0;
                    }
                }
            } else {
                idle_reappear_streak = 0;
            }

            detail::sleep_until_deadline(ctx.clock, next_tick_s);
        }

        if (fatal_stop) {
            break;
        }
        if (duration_expired_waiting) {
            res.reason = FishingStopReason::CustomDurationReached;
            res.message = "已达到 " + std::to_string(static_cast<int>(std::lround(cfg.custom_max_duration_minutes))) + " 分钟";
            detail::emit_info(ctx, "已满足自定义停止条件（" + res.message + "），正在收竿并安全收尾");
            (void)retract_cast_and_wait(ctx);
            break;
        }
        if (cast_cancelled) {
            ++res.cancelled_casts;
            funnel.record_pre_bite_escape();
            funnel.record_stage_s(FunnelStage::WaitBite, std::max(0.0, ctx.clock->now_s() - wait_start));
            funnel.record_stage_s(FunnelStage::Cycle, std::max(0.0, ctx.clock->now_s() - cast_cycle_t0));
            if (funnel.should_emit_periodic(10)) {
                funnel.mark_periodic_emitted();
                detail::emit_info(ctx, funnel.format_periodic_cn(ctx.clock->now_s() - start_t));
            }
            detail::emit_warn(ctx, "第 " + std::to_string(res.casts_attempted) +
                                       " 竿提前回到空闲态（累计取消 " + std::to_string(res.cancelled_casts) + " 次）");
            auto c = ctx.frames->capture();
            if (c.ok()) {
                const ImageView cv = c.value.view();
                if (const int net_rc = check_fixed_network(cv, /*require_visual_hint=*/false); net_rc < 0) {
                    break;
                } else if (net_rc > 0) {
                    continue;
                }
                if (recover_from_accidental_dialogue(ctx, nullptr, 12.0, /*relock_pitch_after=*/false, &cv).was_blocked) {
                    continue;
                }
                if (ctx.food != nullptr) {
                    const auto fst = ctx.food->inspect(cv, *ctx.mapper);
                    if (fst.hunger_zero || fst.low_stamina_toast) {
                        if (const auto stop_r = try_fallback_eat(/*force=*/true, cv); stop_r.has_value()) {
                            res.reason = *stop_r;
                            break;
                        }
                        if (last_aimed_fish.has_value() && active_scene.kind != FixedWaterKind::Unknown &&
                            !ctx.should_stop()) {
                            const auto live_fn = make_fixed_spot_live_fish_fn(
                                ctx, active_scene, cfg.use_onnx, cfg.target_quality);
                            (void)reacquire_nearby_fish(
                                ctx, *last_aimed_fish, live_fn, nullptr, kReacquireFishRadiusPx720, 3, 0.15);
                        }
                    }
                }
            }
            maybe_recenter_water(session_aim_cam_dx);
            continue;
        }
        if (got_early_dialogue) {
            funnel.record_stage_s(FunnelStage::WaitBite, std::max(0.0, ctx.clock->now_s() - wait_start));
            ReelResult rr{};
            rr.outcome = ReelOutcome::NewCatch;
            rr.dialogue_frame = std::move(early_dialogue_frame);
            const bool caught_ok = record_catch(rr, target_is_gold_shadow);
            if (caught_ok) {
                funnel.record_catch();
            } else {
                funnel.record_hooked_lost();
            }
            funnel.record_stage_s(FunnelStage::Cycle, std::max(0.0, ctx.clock->now_s() - cast_cycle_t0));
            if (funnel.should_emit_periodic(10)) {
                funnel.mark_periodic_emitted();
                detail::emit_info(ctx, funnel.format_periodic_cn(ctx.clock->now_s() - start_t));
            }
            consecutive_eat_failures = 0;
            if (caught_ok && cfg.auto_claim_footprints && !ctx.should_stop()) {
                if (auto fc = ctx.frames->capture(); fc.ok() && !fc.value.empty()) {
                    const auto fp_r = detail::maybe_claim_hud_footprints_scheduled(
                        ctx, fc.value.view(), fp_state, FootprintsBoundaryKind::AfterCatch);
                    res.footprints_claimed = fp_state.total_claimed;
                    if (fp_r.triggered && !fp_r.returned_to_hud && !ctx.should_stop()) {
                        res.reason = FishingStopReason::Stopped;
                        res.message = "钓获后足迹领奖未能确认返回主世界 HUD，安全停止定点钓鱼";
                        detail::emit_warn(ctx, res.message);
                        break;
                    }
                }
            }
            maybe_recenter_water(session_aim_cam_dx, caught_ok);
            if (const auto stop_r = check_custom_stop(); stop_r.has_value()) {
                res.reason = *stop_r;
                detail::emit_info(ctx, "已满足自定义停止条件（" + res.message + "），定点自动钓鱼安全收尾");
                break;
            }
            continue;
        }
        if (!got_bite) {
            funnel.record_stage_s(FunnelStage::WaitBite, std::max(0.0, ctx.clock->now_s() - wait_start));
            if (auto tc = ctx.frames->capture(); tc.ok() && !tc.value.empty()) {
                if (const int net_rc = check_fixed_network(tc.value.view(), /*require_visual_hint=*/false);
                    net_rc < 0) {
                    break;
                } else if (net_rc > 0) {
                    continue;
                }
            }
            ++res.bite_timeouts;
            detail::emit_fish_cast_result(ctx, "fixed_fishing", "fixed", session_guard.session_id(),
                                          "bite_timeout", res.escaped, res.bite_timeouts, res.reel_timeouts);
            funnel.record_empty_cast();
            const double cyc_ms = std::max(0.0, (ctx.clock->now_s() - cast_cycle_t0) * 1000.0);
            funnel.record_stage_ms(FunnelStage::Cycle, cyc_ms);
            PETIT_DBG_LOG(ctx, "[TELEM][BITE] algo=fixed outcome=timeout wait_ms=" +
                                   std::to_string(static_cast<int>(std::lround((ctx.clock->now_s() - wait_start) * 1000.0))));
            PETIT_DBG_LOG(ctx, "[TELEM][CYCLE] algo=fixed outcome=bite_timeout total_ms=" +
                                   std::to_string(static_cast<int>(std::lround(cyc_ms))));
            if (funnel.should_emit_periodic(10)) {
                funnel.mark_periodic_emitted();
                detail::emit_info(ctx, funnel.format_periodic_cn(ctx.clock->now_s() - start_t));
            }
            detail::emit_warn(ctx, "第 " + std::to_string(res.casts_attempted) +
                                       " 竿抛钩等咬超时（未亮黄圈），收竿重试（累计等咬超时 " +
                                       std::to_string(res.bite_timeouts) + " 次）");
            (void)retract_cast_and_wait(ctx);
            maybe_recenter_water(session_aim_cam_dx);
            fixed_find_t0 = ctx.clock->now_s();
            continue;
        }

        // Stage 3：收竿与红线控线。
        const double bite_wait_ms = std::max(0.0, (ctx.clock->now_s() - wait_start) * 1000.0);
        funnel.record_stage_ms(FunnelStage::WaitBite, bite_wait_ms);
        PETIT_DBG_LOG(ctx, "[TELEM][BITE] algo=fixed outcome=bite wait_ms=" +
                               std::to_string(static_cast<int>(std::lround(bite_wait_ms))));
        const double reel_t0 = ctx.clock->now_s();
        detail::emit_info(ctx, "第 " + std::to_string(res.casts_attempted) + " 竿检测到咬钩，开始收线控线……");
        ReelResult rr = run_reel_loop(ctx, cfg, illum_cache, calm_button_baseline.view());
        const double reel_ms = std::max(0.0, (ctx.clock->now_s() - reel_t0) * 1000.0);
        funnel.record_stage_ms(FunnelStage::Reel, reel_ms);
        res.red_events += rr.red_events;
        res.pulse_taps += rr.pulse_taps;
        if (rr.outcome == ReelOutcome::Stopped) {
            res.reason = FishingStopReason::Stopped;
            break;
        }
        if (rr.outcome == ReelOutcome::CaptureFailed) {
            res.reason = FishingStopReason::CaptureFailed;
            res.message = "收线过程中截屏失败";
            break;
        }
        if (rr.outcome == ReelOutcome::Timeout) {
            if (!rr.end_frame.empty()) {
                if (const int net_rc = check_fixed_network(rr.end_frame.view(), /*require_visual_hint=*/false);
                    net_rc < 0) {
                    break;
                } else if (net_rc > 0) {
                    continue;
                }
            }
            ++res.reel_timeouts;
            detail::emit_fish_cast_result(ctx, "fixed_fishing", "fixed", session_guard.session_id(),
                                          "reel_timeout", res.escaped, res.bite_timeouts, res.reel_timeouts);
            funnel.record_hooked_lost();
            const double cyc_ms = std::max(0.0, (ctx.clock->now_s() - cast_cycle_t0) * 1000.0);
            funnel.record_stage_ms(FunnelStage::Cycle, cyc_ms);
            PETIT_DBG_LOG(ctx, "[TELEM][CYCLE] algo=fixed outcome=reel_timeout total_ms=" +
                                   std::to_string(static_cast<int>(std::lround(cyc_ms))) +
                                   " wait_ms=" + std::to_string(static_cast<int>(std::lround(bite_wait_ms))) +
                                   " reel_ms=" + std::to_string(static_cast<int>(std::lround(reel_ms))));
            fixed_find_t0 = ctx.clock->now_s();
            if (funnel.should_emit_periodic(10)) {
                funnel.mark_periodic_emitted();
                detail::emit_info(ctx, funnel.format_periodic_cn(ctx.clock->now_s() - start_t));
            }
            detail::emit_warn(ctx, "第 " + std::to_string(res.casts_attempted) +
                                       " 竿收线拉鱼超时，鱼已脱钩（累计收线超时 " + std::to_string(res.reel_timeouts) +
                                       " 次，成功 " + std::to_string(res.total_catches) + " 条）");
            maybe_recenter_water(session_aim_cam_dx);
            continue;
        }

        // Stage 4：新图鉴关闭、断线防误计、渔获名统计、顺手领足迹与钓后纯镜头回正对准水面。
        const bool caught_ok = record_catch(rr, target_is_gold_shadow);
        if (caught_ok) {
            funnel.record_catch();
        } else {
            funnel.record_hooked_lost();
        }
        const double cycle_ms = std::max(0.0, (ctx.clock->now_s() - cast_cycle_t0) * 1000.0);
        funnel.record_stage_ms(FunnelStage::Cycle, cycle_ms);
        PETIT_DBG_LOG(ctx, "[TELEM][CYCLE] algo=fixed outcome=" + std::string(caught_ok ? "caught" : "miss") +
                               " total_ms=" + std::to_string(static_cast<int>(std::lround(cycle_ms))) +
                               " wait_ms=" + std::to_string(static_cast<int>(std::lround(bite_wait_ms))) +
                               " reel_ms=" + std::to_string(static_cast<int>(std::lround(reel_ms))));
        fixed_find_t0 = ctx.clock->now_s();
        if (funnel.should_emit_periodic(10)) {
            funnel.mark_periodic_emitted();
            detail::emit_info(ctx, funnel.format_periodic_cn(ctx.clock->now_s() - start_t));
        }
        consecutive_eat_failures = 0;
        if (caught_ok && cfg.auto_claim_footprints && !ctx.should_stop()) {
            if (auto fc = ctx.frames->capture(); fc.ok() && !fc.value.empty()) {
                const auto fp_r = detail::maybe_claim_hud_footprints_scheduled(
                    ctx, fc.value.view(), fp_state, FootprintsBoundaryKind::AfterCatch);
                res.footprints_claimed = fp_state.total_claimed;
                if (fp_r.triggered && !fp_r.returned_to_hud && !ctx.should_stop()) {
                    res.reason = FishingStopReason::Stopped;
                    res.message = "钓获后足迹领奖未能确认返回主世界 HUD，安全停止定点钓鱼";
                    detail::emit_warn(ctx, res.message);
                    break;
                }
            }
        }
        maybe_recenter_water(session_aim_cam_dx, caught_ok);
        if (const auto stop_r = check_custom_stop(); stop_r.has_value()) {
            res.reason = *stop_r;
            detail::emit_info(ctx, "已满足自定义停止条件（" + res.message + "），定点自动钓鱼安全收尾");
            break;
        }
    }

    if (!use_custom_stop && res.reason == FishingStopReason::CompletedMaxCasts && res.casts_attempted < max_casts) {
        res.reason = FishingStopReason::LoopLimitReached;
    }
    ctx.touch->release_all();
    res.footprints_claimed = fp_state.total_claimed;
    res.summary = format_harvest_summary(res.harvest_counts, res.total_catches);
    if (radiant_catches > 0) {
        if (!res.summary.empty()) res.summary += "｜";
        res.summary += "【焕彩】×" + std::to_string(radiant_catches);
    }
    if (res.footprints_claimed > 0) {
        if (!res.summary.empty()) res.summary += "｜";
        res.summary += "顺手领足迹 " + std::to_string(res.footprints_claimed) + " 项";
    }
    if (res.message.empty()) {
        res.message = detail::fishing_stop_reason_cn(res.reason);
    }
    if (funnel.casts() > 0 || funnel.verify_rejects() > 0) {
        detail::emit_info(ctx, funnel.format_summary_cn(ctx.clock->now_s() - start_t));
    }
    session_guard.finish(detail::fishing_stop_reason_to_metric_status(res.reason),
                         detail::resolve_fishing_interrupt_reason(res.reason, eat_diag.reason));
    return res;
}

} // namespace petit
