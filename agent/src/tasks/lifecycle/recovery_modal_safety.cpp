#include "recovery_modal_safety.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

#include "petit/coastal/coastal_micro_runner.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/utf8.hpp"
#include "petit/network_recovery.hpp"
#include "petit/task_recovery.hpp"
#include "petit/virtual_joystick.hpp"
#include "../task_internal.hpp"

namespace petit {

namespace detail::recovery {

std::string compact_ws(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) {
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            out.push_back(c);
        }
    }
    return out;
}

bool is_game_exit_button_text(std::string_view raw) {
    const std::string c = compact_ws(raw);
    static constexpr std::array<std::string_view, 7> kSystemExitKeywords = {
        "退出游戏", "关闭游戏", "退出账号", "退出登录", "登出", "注销", "切换账号",
    };
    return common::contains_any(c, kSystemExitKeywords);
}

ModalSafetyVerdict evaluate_modal_safety_before_click(TaskContext& ctx,
                                                      const ImageView& fv,
                                                      VirtualJoystick* stick,
                                                      const std::vector<OcrHit>& extra_hits) {
    if (!ctx.mapper || fv.empty()) {
        return ModalSafetyVerdict::UnverifiedNoOcr;
    }
    if (!ctx.ocr) {
        detail::emit_warn(ctx, "检测到暖白居中模态弹窗但无 OCR 能力，无法排除风控/支付/退出弹窗，严禁盲点并安全退出自愈");
        return ModalSafetyVerdict::UnverifiedNoOcr;
    }
    std::vector<OcrHit> combined = detail::ocr_roi(ctx, fv, network_modal_scan_roi(*ctx.mapper));
    if (ctx.should_stop()) {
        return ModalSafetyVerdict::RiskStopped;
    }
    combined.insert(combined.end(), extra_hits.begin(), extra_hits.end());

    const auto dec = classify_network_disconnect_hits(combined, *ctx.mapper, &fv, false);
    if (dec.kind == NetworkModalKind::BlockedManualLogin) {
        if (stick != nullptr) {
            stick->release_all(TouchReleaseReason::UserStop);
        } else if (ctx.touch != nullptr) {
            ctx.touch->release_all();
        }
        const std::string_view cat =
            dec.risk_category.empty() ? std::string_view("remote_login") : std::string_view(dec.risk_category);
        petit::coastal::emit_risk_circuit_breaker(
            ctx,
            cat,
            "MANUAL_LOGIN_REQUIRED 对话自愈检测到账号登录/安全验证/异地顶号弹窗，严禁点击「退出游戏」或兜底坐标，任务已立即熔断停止。");
        return ModalSafetyVerdict::RiskStopped;
    }
    if (dec.kind == NetworkModalKind::BlockedPayment || dec.kind == NetworkModalKind::BlockedPureExit) {
        if (stick != nullptr) {
            stick->release_all(TouchReleaseReason::UserStop);
        } else if (ctx.touch != nullptr) {
            ctx.touch->release_all();
        }
        detail::emit_err(ctx, "[BLOCKED_MODAL] 对话自愈检测到支付/充值或纯退出确认弹窗，已零点击中止自愈并停止任务。");
        ctx.post_stop();
        return ModalSafetyVerdict::RiskStopped;
    }
    if (dec.kind == NetworkModalKind::NetworkDisconnect) {
        detail::emit_warn(ctx, "对话自愈检测到网络断线弹窗，零点击跳过并交由 NetworkReconnectGuard 处理");
        return ModalSafetyVerdict::DeferToNetworkGuard;
    }
    for (const auto& h : combined) {
        if (is_game_exit_button_text(h.text)) {
            detail::emit_warn(ctx, "暖白模态框包含「退出游戏/关闭游戏」系统按钮，严禁对话自愈误点，立即零点击退出自愈");
            return ModalSafetyVerdict::DeferToNetworkGuard;
        }
    }
    return ModalSafetyVerdict::Safe;
}

bool is_map_track_cancel_text(std::string_view compact) {
    return compact.find("取消寻找") != std::string_view::npos ||
           compact.find("取消追踪") != std::string_view::npos;
}

bool is_explicit_exit_text(std::string_view raw) {
    const std::string c = compact_ws(raw);
    if (c.empty() || is_map_track_cancel_text(c) || is_game_exit_button_text(c)) {
        return false;
    }
    static constexpr std::array<std::string_view, 25> kExitKeywords = {
        "取消", "再见", "下次再聊", "下次聊", "下次再说", "下次",
        "离开", "退出", "不了", "不用了", "不需要", "先走了",
        "结束", "返回", "现在没事了", "没事了", "没什么事",
        "先不聊了", "不打扰了", "晚点再聊", "待会再聊",
        "改天再聊", "回头再聊", "回见", "关闭",
    };
    for (std::string_view kw : kExitKeywords) {
        if (c.find(kw) != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool is_danger_choice_text(std::string_view raw) {
    const std::string c = compact_ws(raw);
    if (c.empty()) {
        return false;
    }
    if (is_game_exit_button_text(c)) {
        return true;
    }
    const auto& lexicon = perception::default_ui_lexicon();
    if (lexicon.contains_any(c, perception::LexiconCategory::TopRightHud) ||
        lexicon.contains_any(c, perception::LexiconCategory::TopRightHudSeasonal) ||
        lexicon.contains_any(c, perception::LexiconCategory::BlockingOverlayForbid) ||
        lexicon.contains_any(c, perception::LexiconCategory::BlockingExitForbid)) {
        return true;
    }
    static constexpr std::string_view kExtraDangerKeywords[] = {
        "呼叫救援", "救援", "脱离", "赠送", "送礼", "赠礼",
        "买点什么", "买东西", "卖东西", "出售", "商店",
        "删除", "解散", "传送", "去星空街市", "出海", "星海航行",
        "唤舟", "搬家", "季卡", "月卡", "种星月卡",
    };
    return common::contains_any(c, kExtraDangerKeywords);
}

bool is_system_toast_text(std::string_view raw) {
    const std::string c = compact_ws(raw);
    if (c.empty()) {
        return false;
    }
    return common::contains_any(c, {"去打开界面", "无法打开界面", "无法打开", "当前状态无法", "当前状态",
                                    "暂不可用", "不可使用", "无法使用", "体力不足", "体力耗尽",
                                    "背包已满", "距离过远", "距离太远", "操作过于频繁", "请稍后再试", "冷却中"});
}

bool is_choice_noise_text(std::string_view raw) {
    const std::string c = compact_ws(raw);
    if (c.empty()) {
        return true;
    }
    std::string core;
    core.reserve(c.size());
    bool all_ascii = true;
    for (std::size_t i = 0; i < c.size();) {
        const unsigned char ch = static_cast<unsigned char>(c[i]);
        if (ch < 0x80u) {
            if (std::isalnum(ch)) {
                core.push_back(static_cast<char>(ch));
            }
            ++i;
            continue;
        }
        std::size_t step = 1;
        if ((ch & 0xE0u) == 0xC0u) step = 2;
        else if ((ch & 0xF0u) == 0xE0u) step = 3;
        else if ((ch & 0xF8u) == 0xF0u) step = 4;
        step = std::min(step, c.size() - i);
        const std::string_view glyph = std::string_view(c).substr(i, step);
        if (glyph != "。" && glyph != "，" && glyph != "！" && glyph != "？" && glyph != "：" &&
            glyph != "；" && glyph != "、" && glyph != "…" && glyph != "·" && glyph != "「" &&
            glyph != "」" && glyph != "『" && glyph != "』" && glyph != "（" && glyph != "）" &&
            glyph != "【" && glyph != "】") {
            all_ascii = false;
            core.append(glyph);
        }
        i += step;
    }
    if (core.empty()) {
        return true;
    }
    // 拦截单字符（如 "P"/"7"/"O"/"一"/"品"）与纯 ASCII/数字噪点，防止误把图标残字当对话选项。
    return common::utf8_codepoint_count(core) <= 1u || all_ascii;
}

bool is_input_prompt_choice_text(std::string_view raw) {
    const std::string c = compact_ws(raw);
    if (c.empty()) {
        return false;
    }
    if (common::ends_with(c, "……") || common::ends_with(c, "…") || common::ends_with(c, "...")) {
        return true;
    }
    return common::contains_any(c, {"自己说", "输入", "写下", "自己写", "请输入"});
}

bool is_world_interact_text(std::string_view raw) {
    const std::string c = compact_ws(raw);
    if (c.empty()) {
        return false;
    }
    return common::contains_any(c, {"拾取", "采摘", "采集", "摇树", "坐下", "查看", "打开", "雪球", "浇水", "收获", "进入",
                                    "聊天", "对话", "交谈", "打招呼", "抚摸", "互动"});
}

bool rects_overlap(const Rect& a, const Rect& b) noexcept {
    return a.x < b.right() && a.right() > b.x && a.y < b.bottom() && a.bottom() > b.y;
}

bool is_rect_in_excluded_hud_action_or_toast(const Rect& box, const CoordMapper& mapper) noexcept {
    if (box.empty()) return true;
    const double s = std::max(0.25, mapper.scale());
    const Point center = box.center();
    const Rect top_hud = mapper.roi("top_right_hud");
    if (!top_hud.empty() &&
        (rects_overlap(box, top_hud) || (center.x >= top_hud.x && center.y < top_hud.bottom()))) {
        return true;
    }
    auto hits_action = [&](std::string_view slot, double radius_720) -> bool {
        if (!mapper.has_point(slot)) return false;
        const Point ac = mapper.point(slot);
        const int r = std::max(8, static_cast<int>(std::ceil(radius_720 * s)));
        const Rect ex{ac.x - r, ac.y - r, r * 2, r * 2};
        return rects_overlap(box, ex);
    };
    if (hits_action("cast_button", 104.0) || hits_action("sprint_button", 66.0) ||
        hits_action("tool_wheel", 60.0) || hits_action("eat_button", 58.0)) {
        return true;
    }
    // 排除中轴上方 center_toast 核心文字带（如「去打开界面 [647,197]」），不影响右侧真实对话胶囊 (cx >= 800)。
    const Rect toast_core = mapper.map_roi({Anchor::TopCenter, -160.0, 150.0, 320.0, 110.0});
    if (!toast_core.empty() &&
        center.x >= toast_core.x && center.x < toast_core.right() &&
        center.y >= toast_core.y && center.y < toast_core.bottom()) {
        return true;
    }
    return false;
}

std::vector<OcrHit> collect_pill_only_ocr_hits(TaskContext& ctx,
                                               const ImageView& fv,
                                               const std::vector<Rect>& pills) {
    std::vector<OcrHit> hits;
    if (!ctx.ocr || !ctx.mapper || fv.empty() || pills.empty()) {
        return hits;
    }
    const double s = std::max(0.25, ctx.mapper->scale());
    const int pad_x = std::max(2, static_cast<int>(std::lround(6.0 * s)));
    const int pad_y = std::max(2, static_cast<int>(std::lround(4.0 * s)));
    for (const Rect& pill : pills) {
        if (ctx.should_stop()) break;
        if (is_rect_in_excluded_hud_action_or_toast(pill, *ctx.mapper)) continue;
        const Rect padded = Rect{pill.x - pad_x, pill.y - pad_y, pill.w + 2 * pad_x, pill.h + 2 * pad_y}
                                .clamped(fv.width(), fv.height());
        if (padded.empty()) continue;
        const auto sub = detail::ocr_roi(ctx, fv, padded);
        for (const auto& sh : sub) {
            if (sh.text.empty()) continue;
            OcrHit copy = sh;
            if (copy.box.empty()) copy.box = pill;
            if (is_rect_in_excluded_hud_action_or_toast(copy.box, *ctx.mapper)) continue;
            hits.push_back(std::move(copy));
        }
    }
    return hits;
}

std::vector<OcrHit> collect_choice_ocr_hits(TaskContext& ctx,
                                            const ImageView& fv,
                                            const std::vector<Rect>& pills) {
    std::vector<OcrHit> hits;
    if (!ctx.ocr || !ctx.mapper || fv.empty()) {
        return hits;
    }
    hits = detail::ocr_roi(ctx, fv, ctx.mapper->roi("dialogue_choice"));
    if (ctx.should_stop() || pills.empty()) {
        return hits;
    }
    // 某些低对比度或阴影背景下整框 OCR 可能漏检局部胶囊，逐个补检未覆盖的胶囊区域。
    const double s = std::max(0.25, ctx.mapper->scale());
    const int pad_x = std::max(2, static_cast<int>(std::lround(6.0 * s)));
    const int pad_y = std::max(2, static_cast<int>(std::lround(4.0 * s)));
    for (const Rect& pill : pills) {
        if (ctx.should_stop()) break;
        bool covered = false;
        for (const auto& h : hits) {
            if (!h.box.empty() && rects_overlap(pill, h.box)) {
                covered = true;
                break;
            }
        }
        if (covered) continue;
        const Rect padded = Rect{pill.x - pad_x, pill.y - pad_y, pill.w + 2 * pad_x, pill.h + 2 * pad_y}
                                .clamped(fv.width(), fv.height());
        const auto sub = detail::ocr_roi(ctx, fv, padded);
        for (const auto& sh : sub) {
            if (!sh.text.empty()) {
                OcrHit copy = sh;
                if (copy.box.empty()) copy.box = pill;
                hits.push_back(std::move(copy));
            }
        }
    }
    return hits;
}

std::optional<Point> pick_safe_choice_click_point(const std::vector<OcrHit>& hits,
                                                  const std::vector<Rect>& pills,
                                                  bool allow_non_exit_fallback,
                                                  bool* out_used_explicit_exit) {
    if (out_used_explicit_exit) *out_used_explicit_exit = false;

    auto is_forbidden_choice = [](std::string_view text) -> bool {
        const std::string c = compact_ws(text);
        return c.empty() || is_game_exit_button_text(c) || is_map_track_cancel_text(c) ||
               is_danger_choice_text(c) || is_world_interact_text(c) ||
               is_system_toast_text(c) || is_choice_noise_text(c);
    };

    // 1. 显式退出/取消词绝对优先（「取消」高于其他退出词，同级取最靠下者）。
    std::optional<OcrHit> best_exit;
    bool best_is_cancel = false;
    for (const auto& h : hits) {
        if (h.box.empty() || is_forbidden_choice(h.text) || !is_explicit_exit_text(h.text)) continue;
        const std::string c = compact_ws(h.text);
        const bool is_cancel = (c.find("取消") != std::string::npos);
        if (!best_exit.has_value() ||
            (is_cancel && !best_is_cancel) ||
            (is_cancel == best_is_cancel && h.box.center().y > best_exit->box.center().y)) {
            best_exit = h;
            best_is_cancel = is_cancel;
        }
    }
    if (best_exit.has_value()) {
        if (out_used_explicit_exit) *out_used_explicit_exit = true;
        return best_exit->box.center();
    }

    // 仅存在 [pills ] 且无奶油气泡、未命中任何显式安全退出词时严禁盲点底部块。
    if (!allow_non_exit_fallback) {
        return std::nullopt;
    }

    // 2. 无显式退出词（纯剧情分支）：严格排除危险/大世界交互/系统吐司/单字及 ASCII 噪点，取最底部安全选项。
    std::optional<OcrHit> bottom_safe_no_input;
    std::optional<OcrHit> bottom_safe_any;
    for (const auto& h : hits) {
        const std::string c = compact_ws(h.text);
        if (h.box.empty() || is_forbidden_choice(h.text)) {
            continue;
        }
        if (!bottom_safe_any.has_value() || h.box.center().y > bottom_safe_any->box.center().y) {
            bottom_safe_any = h;
        }
        if (!is_input_prompt_choice_text(c)) {
            if (!bottom_safe_no_input.has_value() || h.box.center().y > bottom_safe_no_input->box.center().y) {
                bottom_safe_no_input = h;
            }
        }
    }
    if (bottom_safe_no_input.has_value()) {
        return bottom_safe_no_input->box.center();
    }
    if (bottom_safe_any.has_value()) {
        return bottom_safe_any->box.center();
    }

    // 3. 若存在 OCR 命中但全被安全规则排除，严禁盲点视觉胶囊。
    if (!hits.empty()) {
        return std::nullopt;
    }

    // 4. 奶油气泡已确认且无 OCR 命中但检测到视觉选项胶囊：选最底部胶囊。
    if (!pills.empty()) {
        const Rect* bottom = &pills.front();
        for (const Rect& p : pills) {
            if (p.center().y > bottom->center().y) {
                bottom = &p;
            }
        }
        return bottom->center();
    }
    return std::nullopt;
}

} // namespace detail::recovery

bool has_broadcast_ocr_keyword(TaskContext& ctx, const ImageView& frame) {
    if (!ctx.ocr || !ctx.mapper || frame.empty() || ctx.should_stop()) {
        return false;
    }
    // 顶边上扩至 720p y=445（底边保持 675），覆盖实机 y=455 处主播名牌「鹊可」及下方播报正文；
    // 若扩展区返回空（如仅匹配旧底区的单测 mock），再兜底扫一次原底区 y=520..675。
    const Rect bcast_roi = detail::map_720(*ctx.mapper, 220.0, 445.0, 840.0, 230.0);
    auto bcast_hits = detail::ocr_roi(ctx, frame, bcast_roi);
    if (bcast_hits.empty() && !ctx.should_stop()) {
        const Rect lower_roi = detail::map_720(*ctx.mapper, 220.0, 520.0, 840.0, 155.0);
        bcast_hits = detail::ocr_roi(ctx, frame, lower_roi);
    }
    if (bcast_hits.empty()) {
        return false;
    }
    std::vector<std::string> texts;
    texts.reserve(bcast_hits.size());
    for (const auto& h : bcast_hits) {
        if (!h.text.empty()) {
            texts.push_back(h.text);
        }
    }
    if (contains_any_keyword(texts, blocking_overlay_forbid_keywords())) {
        return false;
    }
    return detail::find_ocr_any(bcast_hits, {"每日星光播报", "星光播报", "每日播报", "嗒啦",
                                             "鹊可", "实习主播", "超短波趣闻", "奇迹花车",
                                             "今日趣闻", "播报完毕"})
        .has_value();
}

std::optional<Point> find_corner_skip_button(TaskContext& ctx, const ImageView& fv) {
    if (!ctx.ocr || !ctx.mapper || fv.empty() || ctx.should_stop()) {
        return std::nullopt;
    }
    // 使用 BottomRight / TopRight 锚定兼容非 16:9 超宽与窄屏设备（1280x720 下与原坐标完全一致）。
    const std::array<Rect, 2> rois = {{
        ctx.mapper->map_roi({Anchor::BottomRight, -220.0, -110.0, 210.0, 95.0}).clamped(fv.width(), fv.height()),
        ctx.mapper->map_roi({Anchor::TopRight, -200.0, 15.0, 190.0, 85.0}).clamped(fv.width(), fv.height()),
    }};
    for (const Rect& roi : rois) {
        if (roi.empty()) continue;
        const auto hits = detail::ocr_roi(ctx, fv, roi);
        if (ctx.should_stop()) return std::nullopt;
        std::vector<std::string> texts;
        texts.reserve(hits.size());
        for (const auto& h : hits) {
            if (!h.text.empty()) texts.push_back(h.text);
        }
        if (contains_any_keyword(texts, blocking_exit_forbid_keywords())) {
            continue;
        }
        for (const auto& h : hits) {
            const std::string c = detail::recovery::compact_ws(h.text);
            if (c.find("跳过") != std::string::npos || c.find("跳過") != std::string::npos ||
                c.find("Skip") != std::string::npos || c.find("SKIP") != std::string::npos) {
                return h.box.center();
            }
        }
    }
    return std::nullopt;
}

} // namespace petit
