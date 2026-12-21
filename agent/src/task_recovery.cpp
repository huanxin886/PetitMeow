#include "petit/task_recovery.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

#include "petit/coastal/coastal_micro_runner.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/dialogue_detector.hpp"
#include "petit/food_vision.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/network_recovery.hpp"
#include "petit/pitch_control.hpp"
#include "petit/png_loader.hpp"
#include "petit/recovery_friend_paging.hpp"
#include "petit/route_metrics.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"
#include "task_internal.hpp"
#include "visit_failure_reasons.hpp"

namespace petit {

namespace {

thread_local PitchLockMode g_pitch_lock_mode = PitchLockMode::Auto;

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

bool ends_with_sv(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

bool contains_any(std::string_view compact, const std::initializer_list<std::string_view>& kws) {
    for (std::string_view kw : kws) {
        if (!kw.empty() && compact.find(kw) != std::string_view::npos) {
            return true;
        }
    }
    return false;
}

bool is_game_exit_button_text(std::string_view raw) {
    const std::string c = compact_ws(raw);
    return c.find("退出游戏") != std::string::npos || c.find("关闭游戏") != std::string::npos;
}

enum class ModalSafetyVerdict {
    Safe,
    RiskStopped,
    DeferToNetworkGuard,
    UnverifiedNoOcr,
};

// 对暖白/居中模态框做任何点击前必须先排除顶号/风控/支付/纯退出/断线弹窗，
// 无 OCR 能力时严禁放行 Safe，防止在无法核验文本的情况下误点「退出游戏」或未知按钮。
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
    if (c.empty() || is_map_track_cancel_text(c)) {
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
    static constexpr std::string_view kDangerKeywords[] = {
        "呼叫救援", "救援", "脱离", "赠送", "送礼", "赠礼",
        "购买", "买点什么", "买东西", "卖东西", "出售", "商店", "商城", "充值", "续费", "开通", "订阅",
        "删除", "解散", "传送", "去星空街市", "出海", "星海航行",
        "唤舟", "搬家", "¥", "￥",
        "星球建设", "星湾", "活动中心", "络米足迹", "背包", "沐雪季", "季卡", "月卡", "种星月卡",
    };
    for (std::string_view kw : kDangerKeywords) {
        if (c.find(kw) != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool is_system_toast_text(std::string_view raw) {
    const std::string c = compact_ws(raw);
    if (c.empty()) {
        return false;
    }
    return contains_any(c, {"去打开界面", "无法打开界面", "无法打开", "当前状态无法", "当前状态",
                            "暂不可用", "不可使用", "无法使用", "体力不足", "体力耗尽",
                            "背包已满", "距离过远", "距离太远", "操作过于频繁", "请稍后再试", "冷却中"});
}

std::size_t count_utf8_codepoints(std::string_view s) noexcept {
    std::size_t count = 0;
    for (unsigned char ch : s) {
        if ((ch & 0xC0u) != 0x80u) {
            ++count;
        }
    }
    return count;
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
    return count_utf8_codepoints(core) <= 1u || all_ascii;
}

bool is_input_prompt_choice_text(std::string_view raw) {
    const std::string c = compact_ws(raw);
    if (c.empty()) {
        return false;
    }
    if (ends_with_sv(c, "……") || ends_with_sv(c, "…") || ends_with_sv(c, "...")) {
        return true;
    }
    return contains_any(c, {"自己说", "输入", "写下", "自己写", "请输入"});
}

bool is_world_interact_text(std::string_view raw) {
    const std::string c = compact_ws(raw);
    if (c.empty()) {
        return false;
    }
    return contains_any(c, {"拾取", "采摘", "采集", "摇树", "坐下", "查看", "打开", "雪球", "浇水", "收获", "进入",
                            "聊天", "对话", "交谈", "打招呼", "抚摸", "互动"});
}

bool rects_overlap(const Rect& a, const Rect& b) noexcept {
    return a.x < b.right() && a.right() > b.x && a.y < b.bottom() && a.bottom() > b.y;
}

double warm_white_ratio(const ImageView& frame_bgr, const Rect& roi) {
    const Rect r = roi.clamped(frame_bgr.width(), frame_bgr.height());
    if (r.empty() || frame_bgr.channels() < 3) {
        return 0.0;
    }
    int total = 0;
    int warm_white = 0;
    for (int y = r.y; y < r.bottom(); y += 2) {
        for (int x = r.x; x < r.right(); x += 2) {
            const std::uint8_t* p = frame_bgr.ptr(x, y);
            const int b = p[0];
            const int g = p[1];
            const int rv = p[2];
            ++total;
            if (rv >= 220 && g >= 210 && b >= 175 && rv >= b) {
                ++warm_white;
            }
        }
    }
    return (total > 0) ? (static_cast<double>(warm_white) / static_cast<double>(total)) : 0.0;
}

bool has_writable_pi_root(const TaskContext& ctx, const nav::NavSessionOptions& opt) {
    if (!opt.pi_root.empty()) return true;
    if (const char* env_p = std::getenv("PETIT_PI_ROOT"); env_p != nullptr && env_p[0] != '\0') {
        return true;
    }
    if (ctx.resolver != nullptr && !ctx.resolver->resource_root().empty()) {
        return true;
    }
    return !ctx.debug_root.empty();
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

// 无奶油气泡（纯 [pills ]）专用局部 OCR：仅识别已过滤胶囊的包围盒，严禁整框扫 dialogue_choice 吃到右上 HUD/中轴吐司。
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

// 在给定候选 OCR 列表与视觉胶囊中选出最安全的退出/推进目标点。
// allow_non_exit_fallback 仅在奶油气泡或对话模板确认命中时为 true；纯 [pills ] 未命中显式退出词时恒返回 nullopt（零盲点）。
std::optional<Point> pick_safe_choice_click_point(const std::vector<OcrHit>& hits,
                                                  const std::vector<Rect>& pills,
                                                  bool allow_non_exit_fallback,
                                                  bool* out_used_explicit_exit = nullptr) {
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

struct FrameBlockState {
    std::optional<IncomingCallHit> incoming_call;
    std::optional<FriendSummaryHit> friend_summary;
    std::optional<Point> skip_button;
    bool has_photo_mode = false;
    bool has_phone_menu = false;
    bool has_bag_or_panel = false;
    std::optional<Point> panel_close_pt;
    bool has_cream = false;
    std::optional<DialogueHit> dialogue_hit;
    std::vector<Rect> pills;
    bool has_modal = false;
    bool has_broadcast = false;
    bool broadcast_ocr_confirmed = false;
    bool pills_confirmed_blocking = false;
    std::vector<OcrHit> pre_choice_ocr;

    bool is_blocked() const noexcept {
        return incoming_call.has_value() || friend_summary.has_value() || skip_button.has_value() ||
               has_photo_mode || has_phone_menu || has_bag_or_panel || has_cream ||
               dialogue_hit.has_value() || pills_confirmed_blocking || has_modal || has_broadcast;
    }
};

Image extract_broadcast_core_gray(const ImageView& frame_bgr, const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return {};
    }
    const Rect base_core = mapper.map_roi({Anchor::BottomCenter, -250.0, -175.0, 505.0, 105.0});
    const Rect core = CoordMapper::scale_bottom_anchored_roi(
                          base_core, mapper.safe_rect().bottom(), frame_bgr.height(), mapper.vertical_scale(), 0)
                          .clamped(frame_bgr.width(), frame_bgr.height());
    if (core.empty()) {
        return {};
    }
    const int sw = std::max(1, (core.w + 3) / 4);
    const int sh = std::max(1, (core.h + 3) / 4);
    Image gray(sw, sh, 1, 0);
    const int sc = frame_bgr.channels();
    for (int gy = 0; gy < sh; ++gy) {
        const int sy = std::min(core.bottom() - 1, core.y + gy * 4);
        const std::uint8_t* src_row = frame_bgr.row(sy);
        std::uint8_t* dst_row = gray.row(gy);
        for (int gx = 0; gx < sw; ++gx) {
            const int sx = std::min(core.right() - 1, core.x + gx * 4);
            const std::uint8_t* p = src_row + sx * sc;
            dst_row[gx] = static_cast<std::uint8_t>(
                (29 * static_cast<int>(p[0]) + 150 * static_cast<int>(p[1]) + 77 * static_cast<int>(p[2])) >> 8);
        }
    }
    return gray;
}

double mean_absdiff_gray(const Image& a, const Image& b) noexcept {
    if (a.empty() || b.empty() || a.width() != b.width() || a.height() != b.height() ||
        a.channels() != 1 || b.channels() != 1) {
        return 255.0;
    }
    const int total = a.width() * a.height();
    if (total <= 0) {
        return 255.0;
    }
    long long sum = 0;
    for (int y = 0; y < a.height(); ++y) {
        const std::uint8_t* ra = a.row(y);
        const std::uint8_t* rb = b.row(y);
        for (int x = 0; x < a.width(); ++x) {
            sum += std::abs(static_cast<int>(ra[x]) - static_cast<int>(rb[x]));
        }
    }
    return static_cast<double>(sum) / static_cast<double>(total);
}

// <0.05ms 快速像素预门控：判断当前帧是否具备手机应用菜单的视觉特征，
// 仅在命中特征时才进入模板匹配 + phone_apps 大框 OCR 精检，保证正常 3D 行走热路径 0 模板匹配、0 OCR。
// 满足以下任一线索即放行：
// 1) 左侧手机卡片区 (126,135,455,440) 浅米白/亮卡片像素占比 >= 0.42（同时排除全屏纯白过场）；
// 2) 左上外侧关闭钮 (65,53,36,36) 检出黑色圆底 + 中心高对比亮白 × 特征。
bool has_phone_menu_visual_cue(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return false;
    }
    const int sc = frame_bgr.channels();

    // 线索 1：左侧手机亮/米白卡片面板（步长 4 采样，要求上下半区同时满足卡片占比，排除左侧半屏白浪/天空反光）。
    const Rect panel = detail::map_720(mapper, 126.0, 135.0, 455.0, 440.0)
                           .clamped(frame_bgr.width(), frame_bgr.height());
    if (!panel.empty()) {
        const int mid_y = panel.y + panel.h / 2;
        int total = 0;
        int card_px = 0;
        int top_tot = 0, top_card = 0;
        int bot_tot = 0, bot_card = 0;
        for (int y = panel.y; y < panel.bottom(); y += 4) {
            const std::uint8_t* row = frame_bgr.row(y);
            const bool is_top = (y < mid_y);
            for (int x = panel.x; x < panel.right(); x += 4) {
                const std::uint8_t* p = row + x * sc;
                const int b = p[0];
                const int g = p[1];
                const int r = p[2];
                const int mx = std::max({b, g, r});
                const int mn = std::min({b, g, r});
                const int luma = (29 * b + 150 * g + 77 * r) >> 8;
                ++total;
                if (is_top) ++top_tot; else ++bot_tot;
                if (luma >= 195 && mn >= 165 && (mx - mn) <= 55) {
                    ++card_px;
                    if (is_top) ++top_card; else ++bot_card;
                }
            }
        }
        const bool both_halves_card =
            (top_tot > 0 && static_cast<double>(top_card) / static_cast<double>(top_tot) >= 0.30) &&
            (bot_tot > 0 && static_cast<double>(bot_card) / static_cast<double>(bot_tot) >= 0.30);
        if (total > 0 && both_halves_card &&
            static_cast<double>(card_px) / static_cast<double>(total) >= 0.42) {
            // 排除全屏纯白过场（手机菜单右侧为主世界暗化背景，不会整片纯白）。
            const Rect right_bg = detail::map_720(mapper, 840.0, 135.0, 320.0, 320.0)
                                      .clamped(frame_bgr.width(), frame_bgr.height());
            int r_tot = 0;
            int r_white = 0;
            for (int y = right_bg.y; y < right_bg.bottom(); y += 8) {
                const std::uint8_t* row = frame_bgr.row(y);
                for (int x = right_bg.x; x < right_bg.right(); x += 8) {
                    const std::uint8_t* p = row + x * sc;
                    const int mn = std::min({static_cast<int>(p[0]), static_cast<int>(p[1]), static_cast<int>(p[2])});
                    ++r_tot;
                    if (mn >= 225) {
                        ++r_white;
                    }
                }
            }
            if (r_tot <= 0 || static_cast<double>(r_white) / static_cast<double>(r_tot) < 0.85) {
                return true;
            }
        }
    }

    // 线索 2：左上外侧无彩深黑圆底关闭钮 (83,71) -> 框 (65,53,36,36) 内检出纯中性暗黑底 + 中心高对比亮白 ×
    // （收紧色度差 <= 24 与亮度 mx <= 75，排除主世界左上角半透明 FPS 悬浮条叠加左侧深青海水触发误检）。
    const Rect close_roi = detail::map_720(mapper, 65.0, 53.0, 36.0, 36.0)
                               .clamped(frame_bgr.width(), frame_bgr.height());
    if (close_roi.w >= 8 && close_roi.h >= 8) {
        const double cx = static_cast<double>(close_roi.x) + static_cast<double>(close_roi.w) * 0.5;
        const double cy = static_cast<double>(close_roi.y) + static_cast<double>(close_roi.h) * 0.5;
        const double r_outer = static_cast<double>(std::min(close_roi.w, close_roi.h)) * 0.48;
        const double r_inner = static_cast<double>(std::min(close_roi.w, close_roi.h)) * 0.30;
        const double r_outer2 = r_outer * r_outer;
        const double r_inner2 = r_inner * r_inner;
        int disc_total = 0;
        int dark_disc = 0;
        int center_total = 0;
        int white_x = 0;
        for (int y = close_roi.y; y < close_roi.bottom(); y += 2) {
            const std::uint8_t* row = frame_bgr.row(y);
            const double dy = static_cast<double>(y) + 0.5 - cy;
            for (int x = close_roi.x; x < close_roi.right(); x += 2) {
                const double dx = static_cast<double>(x) + 0.5 - cx;
                const double d2 = dx * dx + dy * dy;
                if (d2 > r_outer2) continue;
                const std::uint8_t* p = row + x * sc;
                const int b = p[0];
                const int g = p[1];
                const int r = p[2];
                const int mx = std::max({b, g, r});
                const int mn = std::min({b, g, r});
                const int luma = (29 * b + 150 * g + 77 * r) >> 8;
                ++disc_total;
                if (mx <= 75 && (mx - mn) <= 24) {
                    ++dark_disc;
                }
                if (d2 <= r_inner2) {
                    ++center_total;
                    if (luma >= 200 && mn >= 175 && (mx - mn) <= 50) {
                        ++white_x;
                    }
                }
            }
        }
        if (disc_total >= 12 && center_total >= 6) {
            const double dark_ratio = static_cast<double>(dark_disc) / static_cast<double>(disc_total);
            const double white_ratio = static_cast<double>(white_x) / static_cast<double>(center_total);
            if (dark_ratio >= 0.35 && white_ratio >= 0.08 && white_ratio <= 0.65) {
                return true;
            }
        }
    }

    return false;
}

// <0.05ms 圆形关闭钮像素特征检测（支持深色圆底+白 × 或浅米白圆底+深色 ×）。
bool has_circular_close_x_cue(const ImageView& frame_bgr, const Rect& close_roi) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || close_roi.w < 8 || close_roi.h < 8) {
        return false;
    }
    const int sc = frame_bgr.channels();
    const double cx = static_cast<double>(close_roi.x) + static_cast<double>(close_roi.w) * 0.5;
    const double cy = static_cast<double>(close_roi.y) + static_cast<double>(close_roi.h) * 0.5;
    const double r_outer = static_cast<double>(std::min(close_roi.w, close_roi.h)) * 0.48;
    const double r_inner = static_cast<double>(std::min(close_roi.w, close_roi.h)) * 0.30;
    const double r_outer2 = r_outer * r_outer;
    const double r_inner2 = r_inner * r_inner;
    int disc_total = 0;
    int dark_disc = 0;
    int light_disc = 0;
    int center_total = 0;
    int white_x = 0;
    int dark_x = 0;
    for (int y = close_roi.y; y < close_roi.bottom(); y += 2) {
        const std::uint8_t* row = frame_bgr.row(y);
        const double dy = static_cast<double>(y) + 0.5 - cy;
        for (int x = close_roi.x; x < close_roi.right(); x += 2) {
            const double dx = static_cast<double>(x) + 0.5 - cx;
            const double d2 = dx * dx + dy * dy;
            if (d2 > r_outer2) continue;
            const std::uint8_t* p = row + x * sc;
            const int b = p[0];
            const int g = p[1];
            const int r = p[2];
            const int mx = std::max({b, g, r});
            const int mn = std::min({b, g, r});
            const int sat = mx - mn;
            const int luma = (29 * b + 150 * g + 77 * r) >> 8;
            ++disc_total;
            if (mx <= 95 && sat <= 45) {
                ++dark_disc;
            }
            if (luma >= 195 && mn >= 165 && sat <= 55) {
                ++light_disc;
            }
            if (d2 <= r_inner2) {
                ++center_total;
                if (luma >= 200 && mn >= 175 && sat <= 50) {
                    ++white_x;
                }
                if (luma <= 110 && mx <= 135 && sat <= 60) {
                    ++dark_x;
                }
            }
        }
    }
    if (disc_total < 12 || center_total < 6) {
        return false;
    }
    const double dark_ratio = static_cast<double>(dark_disc) / static_cast<double>(disc_total);
    const double light_ratio = static_cast<double>(light_disc) / static_cast<double>(disc_total);
    const double white_x_ratio = static_cast<double>(white_x) / static_cast<double>(center_total);
    const double dark_x_ratio = static_cast<double>(dark_x) / static_cast<double>(center_total);
    const bool dark_disc_white_x = (dark_ratio >= 0.35 && white_x_ratio >= 0.08 && white_x_ratio <= 0.65);
    const bool light_disc_dark_x = (light_ratio >= 0.40 && dark_x_ratio >= 0.08 && dark_x_ratio <= 0.55);
    return dark_disc_white_x || light_disc_dark_x;
}

struct RightPanelCue {
    bool big_panel = false;         // 右侧大块浅米白卡片面板（背包/仓库/图鉴/消耗品）
    bool modal_x = false;           // 深色圆底板 + 白 × 的小弹窗式关闭钮
    std::optional<Point> close_pt;  // 面板右上角 × 的实测中心，直接作为点击目标
};

// 真机「消耗品/背包」面板的关闭钮是裸深棕色笔画（中心一点浅色圆点），与资源模板 ui/close_x.png
// （深色底板 + 白 ×）形态不同，模板匹配 CC 在面板帧上恒不命中；这里改用几何特征直判，
// 顺带给出真实可点坐标，避免写死坐标把点击落到空白面板上。
std::optional<Point> locate_top_right_close_x(const ImageView& frame_bgr,
                                              const CoordMapper& mapper) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return std::nullopt;
    }
    const Rect roi = detail::map_720(mapper, 1180.0, 6.0, 88.0, 80.0)
                         .clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.w < 12 || roi.h < 12) {
        return std::nullopt;
    }
    const int sc = frame_bgr.channels();
    int dark = 0;
    int min_x = roi.right();
    int max_x = -1;
    int min_y = roi.bottom();
    int max_y = -1;
    for (int y = roi.y; y < roi.bottom(); y += 2) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = roi.x; x < roi.right(); x += 2) {
            const std::uint8_t* p = row + x * sc;
            if (((29 * p[0] + 150 * p[1] + 77 * p[2]) >> 8) > 100) {
                continue;
            }
            ++dark;
            min_x = std::min(min_x, x);
            max_x = std::max(max_x, x);
            min_y = std::min(min_y, y);
            max_y = std::max(max_y, y);
        }
    }
    const int w = max_x - min_x + 1;
    const int h = max_y - min_y + 1;
    const double s = std::max(0.25, mapper.scale());
    const int min_side = std::max(8, static_cast<int>(std::lround(10.0 * s)));
    const int max_side = std::max(min_side + 2, static_cast<int>(std::lround(34.0 * s)));
    // 深色簇必须「小而方」：全黑加载屏、世界 HUD 图标群、进度条底槽的簇都远超此边长。
    if (dark < 20 || w < min_side || h < min_side || w > max_side || h > max_side ||
        std::abs(w - h) > std::max(6, static_cast<int>(std::lround(10.0 * s)))) {
        return std::nullopt;
    }
    const double fill = static_cast<double>(dark) * 4.0 / static_cast<double>(w * h);
    if (fill < 0.12) {
        return std::nullopt;
    }
    // × 落在浅色圆底按钮上：簇四周取样点必须仍然亮，排除深色场景里的暗块。
    const int pad = std::max(3, static_cast<int>(std::lround(4.0 * s)));
    const std::array<Point, 4> around = {
        Point{min_x - pad, min_y - pad}, Point{max_x + pad, min_y - pad},
        Point{min_x - pad, max_y + pad}, Point{max_x + pad, max_y + pad},
    };
    for (const Point& pt : around) {
        if (pt.x < 0 || pt.y < 0 || pt.x >= frame_bgr.width() || pt.y >= frame_bgr.height()) {
            return std::nullopt;
        }
        const std::uint8_t* p = frame_bgr.ptr(pt.x, pt.y);
        if (((29 * p[0] + 150 * p[1] + 77 * p[2]) >> 8) < 180) {
            return std::nullopt;
        }
    }
    return Point{(min_x + max_x) / 2, (min_y + max_y) / 2};
}

// <0.05ms 右侧背包/图鉴/仓库面板与右上关闭 × 的预门控（严保正常 3D 主世界帧 0 模板匹配、0 OCR）。
RightPanelCue scan_right_panel_cue(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept {
    RightPanelCue cue{};
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return cue;
    }
    // 线索 1：小弹窗风格的深色圆底 + 白 × 关闭钮（实测 (1212, 54)，兼顾默认 close_button (1212, 46)）。
    const Rect close_roi_54 = detail::map_720(mapper, 1192.0, 34.0, 40.0, 40.0)
                                  .clamped(frame_bgr.width(), frame_bgr.height());
    const Rect close_roi_46 = detail::map_720(mapper, 1192.0, 26.0, 40.0, 40.0)
                                  .clamped(frame_bgr.width(), frame_bgr.height());
    cue.modal_x = has_circular_close_x_cue(frame_bgr, close_roi_54) ||
                  has_circular_close_x_cue(frame_bgr, close_roi_46);

    // 线索 2：右侧背包/仓库/图鉴大块浅米白卡片面板（步长 4 采样，同时排除全屏纯白过场）。
    const int sc = frame_bgr.channels();
    const Rect right_panel = detail::map_720(mapper, 700.0, 110.0, 520.0, 510.0)
                                 .clamped(frame_bgr.width(), frame_bgr.height());
    if (!right_panel.empty()) {
        int total = 0;
        int card_px = 0;
        for (int y = right_panel.y; y < right_panel.bottom(); y += 4) {
            const std::uint8_t* row = frame_bgr.row(y);
            for (int x = right_panel.x; x < right_panel.right(); x += 4) {
                const std::uint8_t* p = row + x * sc;
                const int b = p[0];
                const int g = p[1];
                const int r = p[2];
                const int mx = std::max({b, g, r});
                const int mn = std::min({b, g, r});
                const int luma = (29 * b + 150 * g + 77 * r) >> 8;
                ++total;
                if (luma >= 195 && mn >= 165 && (mx - mn) <= 55) {
                    ++card_px;
                }
            }
        }
        if (total > 0 && static_cast<double>(card_px) / static_cast<double>(total) >= 0.42) {
            const Rect left_bg = detail::map_720(mapper, 60.0, 135.0, 260.0, 320.0)
                                     .clamped(frame_bgr.width(), frame_bgr.height());
            int l_tot = 0;
            int l_white = 0;
            for (int y = left_bg.y; y < left_bg.bottom(); y += 8) {
                const std::uint8_t* row = frame_bgr.row(y);
                for (int x = left_bg.x; x < left_bg.right(); x += 8) {
                    const std::uint8_t* p = row + x * sc;
                    const int mn = std::min({static_cast<int>(p[0]), static_cast<int>(p[1]), static_cast<int>(p[2])});
                    ++l_tot;
                    if (mn >= 225) ++l_white;
                }
            }
            if (l_tot <= 0 || static_cast<double>(l_white) / static_cast<double>(l_tot) < 0.85) {
                cue.big_panel = true;
            }
        }
    }

    // 线索 3：只有前两条命中才做 × 定位，正常主世界热路径额外开销为 0。
    if (cue.big_panel || cue.modal_x) {
        cue.close_pt = locate_top_right_close_x(frame_bgr, mapper);
    }
    return cue;
}

FrameBlockState inspect_blocking_state(TaskContext& ctx, const ImageView& fv) {
    FrameBlockState st{};
    if (!ctx.mapper || fv.empty()) {
        return st;
    }
    if (is_map_overlay_frame(fv)) {
        st.has_bag_or_panel = true;
        st.panel_close_pt = detail::map_pt_720(*ctx.mapper, 1212.0, 46.0);
        return st;
    }
    if (is_photo_mode_open(fv, *ctx.mapper)) {
        st.has_photo_mode = true;
        return st;
    }

    st.incoming_call = detect_incoming_call_popup(fv, *ctx.mapper);
    if (const auto fhit = detect_friend_summary_popup(fv, *ctx.mapper); fhit.has_value() && ctx.ocr != nullptr) {
        const auto title_hits = detail::ocr_roi(ctx, fv, ctx.mapper->map_roi(kFriendSummaryTitleRoiSpec));
        std::vector<std::string> title_texts;
        title_texts.reserve(title_hits.size());
        for (const auto& h : title_hits) {
            if (!h.text.empty()) title_texts.push_back(h.text);
        }
        if (!contains_any_keyword(title_texts, blocking_exit_forbid_keywords()) &&
            contains_any_keyword(title_texts, friend_summary_keywords())) {
            st.friend_summary = fhit;
        }
    }
    if (has_phone_menu_visual_cue(fv, *ctx.mapper)) {
        st.has_phone_menu = detail::is_phone_menu_open(ctx, fv);
    }
    const bool raw_cream = DialogueDetector::has_cream_bubble_body(fv, *ctx.mapper);
    if (ctx.dialogue != nullptr) {
        st.dialogue_hit = ctx.dialogue->detect(fv, *ctx.mapper);
    }
    st.pills = DialogueDetector::find_choice_pills(fv, *ctx.mapper);
    const bool idle_hud = (ctx.hud_probe != nullptr && ctx.hud_probe->is_idle_hud(fv, *ctx.mapper));
    const bool raw_modal =
        !idle_hud && (is_text_input_modal_open(fv, *ctx.mapper) || detect_center_prompt_modal(fv, *ctx.mapper));
    // 冬季雪地/浅色广场在未手持钓竿（idle_hud=false）时，纯视觉奶油底色、暖白弹窗、右侧大块浅色面板
    // 均可误触发；惰性校验主世界右上角 HUD（不含易与背包标题混淆的“背包”），命中则确认处于正常主世界。
    bool main_world_checked = idle_hud;
    bool main_world_hud = idle_hud;
    auto ensure_main_world_hud = [&]() -> bool {
        if (!main_world_checked) {
            main_world_checked = true;
            const auto tr = detail::ocr_roi(ctx, fv, ctx.mapper->roi("top_right_hud"));
            if (detail::find_ocr_any(tr, {"活动中心", "星海唤舟", "星球建设", "星湾", "络米足迹", "街市导览", "沐雪季"})
                    .has_value()) {
                main_world_hud = true;
            }
        }
        return main_world_hud;
    };
    if ((raw_cream && !st.dialogue_hit.has_value()) || raw_modal) {
        (void)ensure_main_world_hud();
    }
    st.has_cream = raw_cream && (!main_world_hud || st.dialogue_hit.has_value());
    st.has_modal = raw_modal && !main_world_hud;
    if (DialogueDetector::has_dark_broadcast_box(fv, *ctx.mapper)) {
        const bool ocr_broadcast = has_broadcast_ocr_keyword(ctx, fv);
        // 若主世界空闲 HUD 仍清晰可见，仅在 OCR 佐证播报关键词时才认定为暗色播报框，避免夜间深色场景误报。
        if (ocr_broadcast || !ensure_main_world_hud()) {
            st.has_broadcast = true;
            st.broadcast_ocr_confirmed = ocr_broadcast;
        }
    }

    // 误开背包/右侧面板及角落引导「跳过」按钮检测（仅非空闲 HUD 且像素预门控命中时才进模板/OCR 精检，零正常热路径开销）。
    // 注意：全屏羊皮纸风格大地图/背包/活动面板本身会命中 raw_cream，因此这里用 !st.dialogue_hit.has_value() 而非 !st.has_cream。
    if (!idle_hud && !st.has_phone_menu && !st.dialogue_hit.has_value() && !st.incoming_call.has_value()) {
        const RightPanelCue panel_cue = scan_right_panel_cue(fv, *ctx.mapper);
        if (panel_cue.big_panel || panel_cue.modal_x || raw_cream || raw_modal) {
            if (!panel_cue.big_panel || !panel_cue.close_pt.has_value()) {
                st.skip_button = find_corner_skip_button(ctx, fv);
            }
        }
        if (panel_cue.big_panel || panel_cue.modal_x) {
            // 最先做便宜的像素直判：面板帧上模板恒不命中、OCR 又贵，这条能直接省掉整段 OCR。
            // 大块米白面板 + 已定位到 × 本身就是充分证据：面板帧上 close_x.png 模板恒不命中
            // （真机 × 是裸深棕笔画，模板是深色底板 + 白 ×），OCR 也可能未就绪，
            // 少了这条兜底就只剩「看着角色卡死到任务超时」。
            if (!st.has_bag_or_panel && panel_cue.big_panel && panel_cue.close_pt.has_value()) {
                st.has_bag_or_panel = true;
                st.panel_close_pt = *panel_cue.close_pt;
            }
            if (!st.has_bag_or_panel && ctx.vision != nullptr) {
                if (const auto cx = ctx.vision->claim.find_close_x(fv, *ctx.mapper, 0.80); cx.has_value()) {
                    st.has_bag_or_panel = true;
                    st.panel_close_pt = *cx;
                }
            }
            if (!st.has_bag_or_panel && ctx.ocr != nullptr && !ensure_main_world_hud()) {
                auto check_panel_ocr = [&](const Rect& roi) -> bool {
                    const auto hits = detail::ocr_roi(ctx, fv, roi);
                    if (hits.empty()) return false;
                    std::vector<std::string> texts;
                    texts.reserve(hits.size());
                    for (const auto& h : hits) {
                        if (!h.text.empty()) texts.push_back(h.text);
                    }
                    // 注意：不得复用含「消耗」子串的通用付费禁词表，避免误杀背包合法页签「消耗品」；
                    // 此处仅排除付费确认与退出游戏对话框关键词，右上角 × 为纯关闭退出操作。
                    static const std::vector<std::string_view> kPanelForbid = {
                        "购买", "续费", "充值", "退出游戏", "确定退出", "¥", "￥", "开通", "订阅",
                    };
                    if (contains_any_keyword(texts, kPanelForbid)) {
                        return false;
                    }
                    return detail::find_ocr_any(hits, {"背包", "消耗品", "装备", "图鉴", "仓库",
                                                       "区域负荷", "区域负荷显示", "点击地图", "星海坐标", "星球地图",
                                                       "友邻", "设施", "飞件箱", "日常飞件", "系统飞件"})
                        .has_value();
                };
                const Rect right_top_roi = detail::map_720(*ctx.mapper, 680.0, 15.0, 540.0, 240.0);
                const Rect left_top_roi = detail::map_720(*ctx.mapper, 60.0, 15.0, 320.0, 110.0);
                const Rect left_bot_roi = detail::map_720(*ctx.mapper, 20.0, 580.0, 420.0, 130.0);
                if (check_panel_ocr(right_top_roi) ||
                    (!ctx.should_stop() && check_panel_ocr(left_top_roi)) ||
                    (!ctx.should_stop() && panel_cue.modal_x && check_panel_ocr(left_bot_roi))) {
                    st.has_bag_or_panel = true;
                    st.panel_close_pt =
                        panel_cue.close_pt.value_or(detail::map_pt_720(*ctx.mapper, 1212.0, 54.0));
                }
            }
        }
    }

    if (st.has_cream || st.dialogue_hit.has_value()) {
        st.pills_confirmed_blocking = !st.pills.empty();
    } else if (!st.pills.empty()) {
        // 无奶油气泡（纯 [pills ]）时绝不允许任何关键词短路绕过 ensure_main_world_hud()：
        // 1) 主世界右上角 HUD 可见 -> 直接否决；
        // 2) 剔除落在右上 HUD / 右下动作钮 / 中心吐司带的框后，仅 OCR 胶囊自身包围盒；
        // 3) 命中大世界交互词（「对话」「交谈」「拾取」等）直接放行；仅在明确识出显式安全退出词时确认阻塞。
        if (!ensure_main_world_hud()) {
            std::vector<Rect> safe_pills;
            safe_pills.reserve(st.pills.size());
            for (const Rect& pill : st.pills) {
                if (!is_rect_in_excluded_hud_action_or_toast(pill, *ctx.mapper)) {
                    safe_pills.push_back(pill);
                }
            }
            st.pills = std::move(safe_pills);
            if (!st.pills.empty() && ctx.ocr != nullptr) {
                st.pre_choice_ocr = collect_pill_only_ocr_hits(ctx, fv, st.pills);
                bool saw_world_interact = false;
                bool saw_explicit_exit = false;
                for (const auto& h : st.pre_choice_ocr) {
                    if (is_world_interact_text(h.text)) {
                        saw_world_interact = true;
                        break;
                    }
                    if (!is_system_toast_text(h.text) && !is_choice_noise_text(h.text) &&
                        !is_danger_choice_text(h.text) && !is_game_exit_button_text(h.text) &&
                        is_explicit_exit_text(h.text)) {
                        saw_explicit_exit = true;
                    }
                }
                if (!saw_world_interact && saw_explicit_exit) {
                    st.pills_confirmed_blocking = true;
                }
            }
        }
    }

    return st;
}

double region_pixel_ratio(const ImageView& frame_bgr,
                          const Rect& roi,
                          bool (*pred)(int b, int g, int r) noexcept) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || roi.empty()) return 0.0;
    const Rect r = roi.clamped(frame_bgr.width(), frame_bgr.height());
    if (r.empty()) return 0.0;
    const int ch = frame_bgr.channels();
    int total = 0;
    int hits = 0;
    for (int y = r.y; y < r.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.ptr(0, y);
        for (int x = r.x; x < r.right(); ++x) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            if (pred(p[0], p[1], p[2])) ++hits;
            ++total;
        }
    }
    return (total > 0) ? (static_cast<double>(hits) / static_cast<double>(total)) : 0.0;
}

bool is_home_door_warm_bgr(int b, int g, int r) noexcept {
    return r > 150 && g > 95 && (r - b) > 35;
}

bool is_home_door_gold_bgr(int b, int g, int r) noexcept {
    return r > 180 && g > 140 && b < 140;
}

bool is_bright_label_bgr(int b, int g, int r) noexcept {
    return r > 200 && g > 200 && b > 200;
}

bool is_top_bag_warm_bgr(int b, int g, int r) noexcept {
    return r > 165 && g > 115 && b < 120;
}

bool is_top_phone_warm_bgr(int b, int g, int r) noexcept {
    return r > 175 && g > 145 && b < 155;
}

bool is_youhu_active_tab_yellow_bgr(int b, int g, int r) noexcept {
    return r > 210 && g > 165 && b < 120;
}

bool has_main_world_corner_icons_visual(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept {
    const Rect phone_roi = detail::map_720(mapper, 42.0, 18.0, 44.0, 58.0);
    const Rect bag_roi = detail::map_720(mapper, 1186.0, 22.0, 60.0, 54.0);
    const double phone_warm = region_pixel_ratio(frame_bgr, phone_roi, &is_top_phone_warm_bgr);
    const double bag_warm = region_pixel_ratio(frame_bgr, bag_roi, &is_top_bag_warm_bgr);
    return phone_warm >= 0.07 && bag_warm >= 0.16;
}

bool has_youhu_tab_visual_cue(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept {
    const Rect left_tab = detail::map_720(mapper, 60.0, 24.0, 180.0, 48.0);
    const Rect right_tab = detail::map_720(mapper, 285.0, 24.0, 200.0, 48.0);
    return region_pixel_ratio(frame_bgr, left_tab, &is_youhu_active_tab_yellow_bgr) >= 0.28 ||
           region_pixel_ratio(frame_bgr, right_tab, &is_youhu_active_tab_yellow_bgr) >= 0.28;
}

double compute_center_world_mad_gray(const ImageView& a, const ImageView& b) noexcept {
    if (a.empty() || b.empty() || a.channels() < 3 || b.channels() < 3) return -1.0;
    if (a.width() != b.width() || a.height() != b.height()) return 255.0;
    const int w = a.width();
    const int h = a.height();
    const int x0 = (w * 20) / 100;
    const int x1 = std::max(x0 + 1, (w * 80) / 100);
    const int y0 = (h * 18) / 100;
    const int y1 = std::max(y0 + 1, (h * 78) / 100);
    const int step = std::max(1, std::min(w, h) / 90);
    const int cha = a.channels();
    const int chb = b.channels();
    double sum = 0.0;
    int cnt = 0;
    for (int y = y0; y < y1; y += step) {
        const std::uint8_t* ra = a.ptr(0, y);
        const std::uint8_t* rb = b.ptr(0, y);
        for (int x = x0; x < x1; x += step) {
            const std::uint8_t* pa = ra + static_cast<std::size_t>(x) * static_cast<std::size_t>(cha);
            const std::uint8_t* pb = rb + static_cast<std::size_t>(x) * static_cast<std::size_t>(chb);
            const double la = 0.114 * pa[0] + 0.587 * pa[1] + 0.299 * pa[2];
            const double lb = 0.114 * pb[0] + 0.587 * pb[1] + 0.299 * pb[2];
            sum += std::abs(la - lb);
            ++cnt;
        }
    }
    return (cnt > 0) ? (sum / static_cast<double>(cnt)) : -1.0;
}

// 计算二值海面掩膜水平归一化质心 x ∈ [0, 1]（无足够海面像素时返回 std::nullopt）。
std::optional<double> compute_ocean_centroid_x_norm(const ImageView& mask_small) noexcept {
    if (mask_small.empty() || mask_small.width() <= 0 || mask_small.height() <= 0) return std::nullopt;
    const int w = mask_small.width();
    const int h = mask_small.height();
    const int ch = mask_small.channels();
    double sum_x = 0.0;
    int cnt = 0;
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = mask_small.ptr(0, y);
        for (int x = 0; x < w; ++x) {
            if (row[static_cast<std::size_t>(x) * static_cast<std::size_t>(ch)] > 0) {
                sum_x += static_cast<double>(x);
                ++cnt;
            }
        }
    }
    if (cnt < 24) return std::nullopt;
    return (sum_x / static_cast<double>(cnt)) / static_cast<double>(w);
}

void turn_camera_horizontal_deg(TaskContext& ctx, VirtualJoystick& stick, double degrees) {
    if (ctx.should_stop() || std::abs(degrees) < 1.0) return;
    // R125：VirtualJoystick::drag_camera 带起步驻留，实测无 adb swipe 的 touchSlop 损耗，直接使用 effective_deg_per_camera_px720 (0.215 deg/px -> 837px=180°)，避免 0.78x 过转 50° 撞向码头右侧木箱堆。
    const double deg_per_px = std::max(0.08, stick.effective_deg_per_camera_px720());
    double remaining = degrees / deg_per_px;
    constexpr double kMaxSegPx720 = 260.0;
    while (std::abs(remaining) >= 1.0 && !ctx.should_stop()) {
        const double step = std::clamp(remaining, -kMaxSegPx720, kMaxSegPx720);
        (void)stick.drag_camera(step, 0.0, 8, 0.018, /*resume_move=*/false);
        remaining -= step;
        if (std::abs(remaining) >= 1.0 && ctx.clock != nullptr && !ctx.should_stop()) {
            ctx.clock->sleep_s(0.04);
        }
    }
}

struct DockCoastProbe {
    double ocean_ratio = 0.0;
    double raw_deep_ratio = 0.0;
    double ahead_water_ratio = 0.0;
    double feet_water_ratio = 0.0;
    double pier_ratio = 0.0;
    int pier_under_feet_px = 0;
    int pier_near_feet_px = 0;
    int pier_ahead_px = 0;
    double inland_grass_ratio = 0.0;
    double inland_snow_ratio = 0.0;
    bool pier_detected = false;
    OceanSide side = OceanSide::None;
    std::optional<double> centroid_x_norm;
};

DockCoastProbe probe_dock_coast_frame(const TaskContext& ctx, const ImageView& fv) {
    DockCoastProbe out{};
    if (fv.empty()) return out;
    const CoastalSegmenterAI* seg_ai =
        (ctx.coastal_ai != nullptr && ctx.coastal_ai->segmenter.ready()) ? &ctx.coastal_ai->segmenter : nullptr;
    const BeachSegmenterAI* beach_seg =
        (ctx.coastal_ai != nullptr && ctx.coastal_ai->beach_seg.ready()) ? &ctx.coastal_ai->beach_seg : nullptr;
    const CoastalSceneSegment sc = segment_coastal_scene(
        fv, seg_ai, ctx.mapper, /*allow_onnx=*/(seg_ai != nullptr), beach_seg, /*force_beach_seg=*/false);
    out.ocean_ratio = sc.ocean.ocean_ratio;
    out.raw_deep_ratio = sc.raw_deep_ocean_ratio;
    out.pier_ratio = sc.pier_ratio;
    out.inland_grass_ratio = sc.inland_grass_ratio;
    out.inland_snow_ratio = sc.inland_snow_ratio;
    const PierObstacleState pst = analyze_pier_obstacle(sc.pier_mask_small.view());
    out.pier_under_feet_px = pst.under_feet_px;
    out.pier_near_feet_px = pst.near_feet_px;
    out.pier_ahead_px = pst.ahead_px;
    out.pier_detected = (sc.pier_ratio >= 0.03) || (pst.near_feet_px >= 2000) || (pst.under_feet_px >= 1200);
    const ImageView mask = sc.raw_deep_mask_small.empty() ? sc.ocean.mask_small.view() : sc.raw_deep_mask_small.view();
    out.side = detect_ocean_side(mask);
    if (out.side == OceanSide::None) {
        out.side = detect_ocean_side(sc.ocean.mask_small.view());
    }
    const OceanSide analysis_side = (out.side != OceanSide::None) ? out.side : OceanSide::Right;
    const CoastlineAnalysis ca = analyze_coastline(sc.ocean.mask_small.view(), analysis_side);
    out.ahead_water_ratio = ca.ahead_water_ratio;
    out.feet_water_ratio = ca.feet_water_ratio;
    out.centroid_x_norm = compute_ocean_centroid_x_norm(sc.ocean.mask_small.view());
    return out;
}

} // namespace

MoveReleaseGuard::~MoveReleaseGuard() noexcept {
    if (stick != nullptr) {
        if (release_all_contacts) {
            stick->release_all();
        } else {
            stick->release_move();
        }
    }
}

bool is_photo_mode_open(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 ||
        frame_bgr.width() < 320 || frame_bgr.height() < 240) {
        return false;
    }
    const int sc = frame_bgr.channels();
    // 1. 右侧拍照快门竖直深炭色底栏：采样上下两段（避开顶部退出门 (1228,38) 与中部白快门 (1222,360)）。
    const Rect upper_bar = detail::map_720(mapper, 1198.0, 92.0, 76.0, 200.0)
                               .clamped(frame_bgr.width(), frame_bgr.height());
    const Rect lower_bar = detail::map_720(mapper, 1198.0, 428.0, 76.0, 200.0)
                               .clamped(frame_bgr.width(), frame_bgr.height());
    if (upper_bar.w < 12 || upper_bar.h < 24 || lower_bar.w < 12 || lower_bar.h < 24) {
        return false;
    }
    auto check_dark_slate_bar = [&](const Rect& r, double& out_mean_v) -> bool {
        int tot = 0, hit = 0;
        long long sum_v = 0;
        for (int y = r.y; y < r.bottom(); y += 4) {
            const std::uint8_t* row = frame_bgr.row(y);
            for (int x = r.x; x < r.right(); x += 4) {
                const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(sc);
                const int b = p[0], g = p[1], rv = p[2];
                const int mx = std::max({b, g, rv});
                const int mn = std::min({b, g, rv});
                ++tot;
                sum_v += mx;
                if (mx >= 28 && mx <= 112 && (mx - mn) <= 38) {
                    ++hit;
                }
            }
        }
        out_mean_v = (tot > 0) ? (static_cast<double>(sum_v) / static_cast<double>(tot)) : 0.0;
        return tot >= 12 && (static_cast<double>(hit) / static_cast<double>(tot)) >= 0.82;
    };
    double up_v = 0.0, lo_v = 0.0;
    if (!check_dark_slate_bar(upper_bar, up_v) || !check_dark_slate_bar(lower_bar, lo_v) ||
        std::abs(up_v - lo_v) > 22.0) {
        return false;
    }

    // 2. 右中圆形纯白快门大圆心 (1222, 360)：内圆 r<=18*s 高亮低饱和纯白，且显著亮于上下深炭底栏。
    const Point shutter_c = detail::map_pt_720(mapper, 1222.0, 360.0);
    const double s = std::max(0.25, mapper.scale());
    const int rad = std::max(4, static_cast<int>(std::lround(17.0 * s)));
    const int rad2 = rad * rad;
    if (shutter_c.x - rad < 0 || shutter_c.x + rad >= frame_bgr.width() ||
        shutter_c.y - rad < 0 || shutter_c.y + rad >= frame_bgr.height()) {
        return false;
    }
    int c_tot = 0, c_white = 0;
    long long sum_white_v = 0;
    for (int dy = -rad; dy <= rad; dy += 2) {
        const std::uint8_t* row = frame_bgr.row(shutter_c.y + dy);
        for (int dx = -rad; dx <= rad; dx += 2) {
            if (dx * dx + dy * dy > rad2) continue;
            const std::uint8_t* p =
                row + static_cast<std::size_t>(shutter_c.x + dx) * static_cast<std::size_t>(sc);
            const int b = p[0], g = p[1], rv = p[2];
            const int mx = std::max({b, g, rv});
            const int mn = std::min({b, g, rv});
            ++c_tot;
            sum_white_v += mx;
            if (mx >= 195 && (mx - mn) <= 40) {
                ++c_white;
            }
        }
    }
    if (c_tot < 8 || (static_cast<double>(c_white) / static_cast<double>(c_tot)) < 0.68) {
        return false;
    }
    const double mean_shutter_v = static_cast<double>(sum_white_v) / static_cast<double>(c_tot);
    if ((mean_shutter_v - 0.5 * (up_v + lo_v)) < 95.0) {
        return false;
    }

    // 3. 左侧 3D 取景窗非全黑过场（排除黑屏加载动画）。
    const Rect view_roi = detail::map_720(mapper, 160.0, 120.0, 860.0, 480.0)
                              .clamped(frame_bgr.width(), frame_bgr.height());
    int v_tot = 0;
    long long v_sum = 0;
    for (int y = view_roi.y; y < view_roi.bottom(); y += 16) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = view_roi.x; x < view_roi.right(); x += 16) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(sc);
            ++v_tot;
            v_sum += std::max({p[0], p[1], p[2]});
        }
    }
    return v_tot > 0 && (static_cast<double>(v_sum) / static_cast<double>(v_tot)) >= 18.0;
}

bool dismiss_photo_mode_if_open(TaskContext& ctx,
                                const ImageView& frame_bgr,
                                VirtualJoystick* stick) {
    if (!ctx.mapper || !ctx.touch || !ctx.clock || frame_bgr.empty() || ctx.should_stop()) {
        return false;
    }
    if (!is_photo_mode_open(frame_bgr, *ctx.mapper)) {
        return false;
    }
    if (stick != nullptr) {
        stick->release_move();
    }
    const Point exit_pt = detail::map_pt_720(*ctx.mapper, 1228.0, 38.0);
    detail::emit_warn(ctx, "检测到误入拍照模式界面，立即点击右上角退出门钮 (" +
                               std::to_string(exit_pt.x) + "," + std::to_string(exit_pt.y) + ") 返回主世界");
    (void)ctx.touch->click(exit_pt.x, exit_pt.y);
    ctx.clock->sleep_s(0.50);
    if (ctx.frames && !ctx.should_stop()) {
        if (auto c2 = ctx.frames->capture(); c2.ok() && !c2.value.empty() &&
            is_photo_mode_open(c2.value.view(), *ctx.mapper)) {
            (void)ctx.touch->click(exit_pt.x, exit_pt.y);
            ctx.clock->sleep_s(0.50);
        }
    }
    return true;
}

bool is_text_input_modal_open(const ImageView& frame_bgr, const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return false;
    }
    const double center_ratio =
        warm_white_ratio(frame_bgr, mapper.map_roi({Anchor::Center, -230.0, -140.0, 460.0, 210.0}));
    if (center_ratio < 0.55) {
        return false;
    }
    // 排除整屏纯白/浅灰过场或合成高亮底图（真实弹窗周围存在深色遮罩或 3D 世界背景）。
    const double tl_ratio =
        warm_white_ratio(frame_bgr, mapper.map_roi({Anchor::TopLeft, 20.0, 20.0, 100.0, 100.0}));
    const double tr_ratio =
        warm_white_ratio(frame_bgr, mapper.map_roi({Anchor::TopRight, -120.0, 20.0, 100.0, 100.0}));
    if (tl_ratio >= 0.85 && tr_ratio >= 0.85) {
        return false;
    }
    return true;
}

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

int count_water_deep_cells(const nav::WeightedTraversableGrid& grid) noexcept {
    if (grid.empty()) {
        return 0;
    }
    int count = 0;
    for (int gy = 0; gy < grid.height(); ++gy) {
        for (int gx = 0; gx < grid.width(); ++gx) {
            if (grid.cell_kind(gx, gy) == nav::GridCellKind::WaterDeep) {
                ++count;
            }
        }
    }
    return count;
}

ScopedPitchLockMode::ScopedPitchLockMode(PitchLockMode mode) noexcept
    : prev_(g_pitch_lock_mode) {
    g_pitch_lock_mode = mode;
}

ScopedPitchLockMode::~ScopedPitchLockMode() noexcept {
    g_pitch_lock_mode = prev_;
}

bool lock_top_down_pitch(TaskContext& ctx, VirtualJoystick& stick, int passes) {
    if (!ctx.clock || ctx.should_stop()) {
        return false;
    }
    const int n = std::clamp(passes, 1, 10);

    auto run_fixed_passes = [&](int count) -> bool {
        for (int i = 0; i < count; ++i) {
            if (ctx.should_stop()) {
                return false;
            }
            // 真机实测极性：+dy 压向顶部全俯视，-dy 抬向天空。
            (void)stick.drag_camera(0.0, 120.0, 4, 0.012, /*resume_move=*/false);
            if (i + 1 < count && !ctx.should_stop()) {
                ctx.clock->sleep_s(0.02);
            }
        }
        return !ctx.should_stop();
    };

    // 优先使用无参照光流俯仰控制器（#414）：
    // - 完整真机运行时（Auto 模式下具备实时帧源与运行期 resolver/coastal_ai）或显式 OpticalFlow 模式下启用；
    // - 离线索引脚本模拟测试（仅注入 mock frames）或无帧/纯色低纹理场景保持零抓帧平滑回退固定步数。
    const bool allow_optical =
        (g_pitch_lock_mode == PitchLockMode::OpticalFlow) ||
        (g_pitch_lock_mode == PitchLockMode::Auto &&
         ctx.frames != nullptr && ctx.resolver != nullptr && ctx.coastal_ai != nullptr);

    if (allow_optical && ctx.frames != nullptr) {
        if (auto cap = ctx.frames->capture(); cap.ok() && !cap.value.empty()) {
            double bg_std = 0.0;
            double vgrad = 0.0;
            inspect_pitch_background_texture(cap.value.view(), bg_std, vgrad, PitchZone::Full);
            if (bg_std >= 8.0 && vgrad >= 2.0) {
                PitchControlConfig pcfg{};
                pcfg.step_dy = 120.0;
                pcfg.down_drag_sign = +1; // 严守真机已验证 +dy 压向全俯视极性
                pcfg.auto_detect_polarity = false;
                pcfg.stop_confirm_steps = 2;
                pcfg.max_limit_steps = std::max(n + 3, 8);
                pcfg.max_elapsed_s = 3.5;
                pcfg.step_settle_s = 0.03;

                const ImageView init_view = cap.value.view();
                PitchController ctrl = PitchController::for_task(ctx, stick, pcfg);
                const auto drive = ctrl.drive_to_limit(PitchDirection::Down, &init_view);
                if (drive.stopped || ctx.should_stop()) {
                    return false;
                }
                if (drive.reached_limit || drive.valid_flow_steps > 0) {
                    return !ctx.should_stop();
                }
                // 光流不可信/纹理不足时补齐剩余固定下压步数。
                const int remain = std::max(0, n - drive.steps);
                return (remain > 0) ? run_fixed_passes(remain) : !ctx.should_stop();
            }
        }
    }

    return run_fixed_passes(n);
}

std::optional<Point> find_corner_skip_button(TaskContext& ctx, const ImageView& fv) {
    if (!ctx.ocr || !ctx.mapper || fv.empty() || ctx.should_stop()) {
        return std::nullopt;
    }
    const std::array<Rect, 2> rois = {{
        detail::map_720(*ctx.mapper, 1060.0, 610.0, 210.0, 95.0).clamped(fv.width(), fv.height()),
        detail::map_720(*ctx.mapper, 1080.0, 15.0, 190.0, 85.0).clamped(fv.width(), fv.height()),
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
            const std::string c = compact_ws(h.text);
            if (c.find("跳过") != std::string::npos || c.find("跳過") != std::string::npos ||
                c.find("Skip") != std::string::npos || c.find("SKIP") != std::string::npos) {
                return h.box.center();
            }
        }
    }
    return std::nullopt;
}

DialogueRecoveryResult recover_from_accidental_dialogue(TaskContext& ctx,
                                                        VirtualJoystick* stick,
                                                        double max_wait_s,
                                                        bool relock_pitch_after,
                                                        const ImageView* initial_frame) {
    DialogueRecoveryResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || ctx.should_stop()) {
        res.recovered = !ctx.should_stop();
        return res;
    }

    Image owned_first;
    ImageView first_view{};
    if (initial_frame != nullptr && !initial_frame->empty()) {
        first_view = *initial_frame;
    } else {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            return res;
        }
        owned_first = std::move(cap.value);
        first_view = owned_first.view();
    }

    FrameBlockState st = inspect_blocking_state(ctx, first_view);
    if (!st.is_blocked()) {
        res.was_blocked = false;
        res.recovered = true;
        return res;
    }

    res.was_blocked = true;
    res.recovered = false;
    if (stick != nullptr) {
        stick->release_all();
    } else {
        ctx.touch->release_all();
    }
    detail::emit_warn(ctx,
                      "检测到误触发对话/弹窗/来电/残留手机菜单，启动全局自愈退出……[" +
                          std::string(st.has_cream ? "cream " : "") +
                          (st.dialogue_hit.has_value() ? "dlg " : "") +
                          (st.has_modal ? "modal " : "") +
                          (st.pills_confirmed_blocking ? "pills " : "") +
                          (st.has_broadcast ? "bcast " : "") +
                          (st.has_photo_mode ? "photo " : "") +
                          (st.has_phone_menu ? "phone " : "") +
                          (st.has_bag_or_panel ? "panel " : "") +
                          (st.skip_button.has_value() ? "skip " : "") +
                          (st.incoming_call.has_value() ? "call " : "") +
                          (st.friend_summary.has_value() ? "friend " : "") + "]");

    const double deadline = ctx.clock->now_s() + std::clamp(max_wait_s, 0.5, 30.0);
    // 安全底部居中推进点（避开右侧 cast_button (1044..1228,454..638) 与左侧摇杆）。
    const Point advance_pt = ctx.mapper->has_point("dialogue_continue")
                                 ? ctx.mapper->point("dialogue_continue")
                                 : detail::map_pt_720(*ctx.mapper, 640.0, 620.0);
    // 手机应用菜单左上外侧黑色圆底关闭钮（1280x720 实测 (83, 71)）与右上背包/面板关闭钮 (1212, 54)。
    const Point phone_close_pt = detail::map_pt_720(*ctx.mapper, 83.0, 71.0);
    const Point photo_exit_pt = detail::map_pt_720(*ctx.mapper, 1228.0, 38.0);
    const Point right_panel_close_pt = detail::map_pt_720(*ctx.mapper, 1212.0, 54.0);
    const Rect modal_btns_roi = detail::map_720(*ctx.mapper, 360.0, 400.0, 560.0, 150.0);

    int absent_streak = 0;
    int photo_exit_clicks = 0;
    int phone_menu_clicks = 0;
    int panel_close_clicks = 0;
    int modal_unrecognized_retries = 0;
    int pure_visual_cream_clicks = 0;
    int pure_visual_broadcast_clicks = 0;
    Image prev_broadcast_gray;
    bool used_initial = false;

    for (int iter = 0; iter < 40 && !ctx.should_stop() && ctx.clock->now_s() < deadline; ++iter) {
        Image cur_buf;
        ImageView fv{};
        if (!used_initial) {
            used_initial = true;
            fv = first_view;
        } else {
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) {
                break;
            }
            cur_buf = std::move(cap.value);
            fv = cur_buf.view();
            st = inspect_blocking_state(ctx, fv);
        }

        // 0) 最高优安全前置隔离：只要存在暖白居中模态框或中心弹窗视觉线索，先排除顶号/风控/支付/纯退出/断线弹窗，
        //    命中任意阻断项立即零点击交由风险熔断停机或断线守卫，杜绝后续任意分支误点「退出游戏」或兜底点。
        if (st.has_modal || detect_center_modal_visual_cue(fv, *ctx.mapper)) {
            const auto safety = evaluate_modal_safety_before_click(ctx, fv, stick, {});
            if (safety != ModalSafetyVerdict::Safe) {
                res.was_blocked = false;
                res.recovered = false;
                break;
            }
        }

        // a) 友邻来电 -> 立即挂断。
        if (st.incoming_call.has_value()) {
            absent_streak = 0;
            (void)ctx.touch->click(st.incoming_call->hangup.x, st.incoming_call->hangup.y);
            ++res.actions_taken;
            ctx.clock->sleep_s(0.28);
            continue;
        }

        // a2) 「好友互动总结」模态弹窗 -> 直接点动态定位的右上角关闭 X 退出（绝不发 Back 键）。
        if (st.friend_summary.has_value()) {
            absent_streak = 0;
            (void)ctx.touch->click(st.friend_summary->close_pt.x, st.friend_summary->close_pt.y);
            ++res.actions_taken;
            detail::emit_info(ctx, "检测到「好友互动总结」弹窗遮挡画面，已点击关闭 X (" +
                                       std::to_string(st.friend_summary->close_pt.x) + "," +
                                       std::to_string(st.friend_summary->close_pt.y) + ")");
            ctx.clock->sleep_s(0.55);
            continue;
        }

        // a3) 引导/赛季遮罩角落「跳过」按钮（如沐雪季引导页右下角「跳过」）-> 直接点击跳过。
        if (st.skip_button.has_value()) {
            absent_streak = 0;
            (void)ctx.touch->click(st.skip_button->x, st.skip_button->y);
            ++res.actions_taken;
            detail::emit_info(ctx, "检测到引导/赛季遮罩「跳过」按钮，已点击跳过 (" +
                                       std::to_string(st.skip_button->x) + "," +
                                       std::to_string(st.skip_button->y) + ")");
            ctx.clock->sleep_s(0.55);
            continue;
        }

        // a4) 误入「拍照模式」-> 点击右上角退出门钮 (1228, 38)（最多 3 次）退回主世界。
        if (st.has_photo_mode) {
            absent_streak = 0;
            if (photo_exit_clicks >= 3) {
                detail::emit_warn(ctx, "拍照模式点击退出门钮已达上限（3 次），停止重试");
                break;
            }
            ++photo_exit_clicks;
            (void)ctx.touch->click(photo_exit_pt.x, photo_exit_pt.y);
            ++res.actions_taken;
            detail::emit_info(ctx, "检测到误入拍照模式，已点击右上退出门钮 (" +
                                       std::to_string(photo_exit_pt.x) + "," +
                                       std::to_string(photo_exit_pt.y) + ") 退回主世界（第 " +
                                       std::to_string(photo_exit_clicks) + " 次）");
            ctx.clock->sleep_s(0.48);
            continue;
        }

        // b) 误停留/残留手机应用菜单页面 -> 点击左上外侧关闭钮 (83, 71)（最多 2 次）退回主世界，
        //    并轮询等待 0.8~1.1s 滑出动画结束，杜绝在滑出过渡帧二次点击 (83,71) 把刚关掉的手机重新点开。
        if (st.has_phone_menu) {
            absent_streak = 0;
            if (phone_menu_clicks >= 2) {
                detail::emit_warn(ctx, "残留手机应用菜单点击关闭已达上限（2 次），停止重试");
                break;
            }
            ++phone_menu_clicks;
            (void)ctx.touch->click(phone_close_pt.x, phone_close_pt.y);
            ++res.actions_taken;
            detail::emit_info(ctx, "检测到残留手机应用菜单页面，已点击关闭钮 (83,71) 退回主世界（第 " +
                                       std::to_string(phone_menu_clicks) + " 次）");
            for (int poll = 0; poll < 4 && !ctx.should_stop() && ctx.clock->now_s() < deadline; ++poll) {
                ctx.clock->sleep_s(0.28);
                auto pc = ctx.frames->capture();
                if (!pc.ok() || pc.value.empty()) {
                    break;
                }
                if (!has_phone_menu_visual_cue(pc.value.view(), *ctx.mapper) ||
                    !detail::is_phone_menu_open(ctx, pc.value.view())) {
                    break;
                }
            }
            continue;
        }

        // c) 误开背包/右侧面板 -> 点击右上角关闭 × (1212, 54)（最多 2 次上限防误点）退回主世界。
        if (st.has_bag_or_panel) {
            absent_streak = 0;
            if (panel_close_clicks >= 2) {
                detail::emit_warn(ctx, "误开背包/右侧面板点击关闭 × 已达上限（2 次），停止重试");
                break;
            }
            ++panel_close_clicks;
            const Point close_pt = st.panel_close_pt.value_or(right_panel_close_pt);
            (void)ctx.touch->click(close_pt.x, close_pt.y);
            ++res.actions_taken;
            detail::emit_info(ctx, "检测到误开背包/右侧面板，已点击右上关闭 × (" +
                                       std::to_string(close_pt.x) + "," + std::to_string(close_pt.y) +
                                       ") 退回主世界（第 " + std::to_string(panel_close_clicks) + " 次）");
            ctx.clock->sleep_s(0.42);
            continue;
        }

        // d) 暖白模态弹窗（文本输入/救援确认弹窗）-> 先核验排除顶号/风控/支付/退游弹窗，再优先 OCR 点「取消」。
        if (st.has_modal) {
            absent_streak = 0;
            auto modal_hits = detail::ocr_roi(ctx, fv, modal_btns_roi);
            if (ctx.should_stop()) break;
            if (modal_hits.empty()) {
                modal_hits = detail::ocr_roi(ctx, fv, ctx.mapper->roi("center_dialog"));
                if (ctx.should_stop()) break;
            }
            if (evaluate_modal_safety_before_click(ctx, fv, stick, modal_hits) != ModalSafetyVerdict::Safe) {
                res.was_blocked = false;
                res.recovered = false;
                break;
            }
            std::optional<OcrHit> cancel_hit;
            bool saw_game_exit = false;
            for (const auto& h : modal_hits) {
                if (is_game_exit_button_text(h.text)) {
                    saw_game_exit = true;
                    cancel_hit.reset();
                    break;
                }
                if (is_explicit_exit_text(h.text)) {
                    cancel_hit = h;
                    if (compact_ws(h.text).find("取消") != std::string::npos) {
                        break;
                    }
                }
            }
            if (saw_game_exit) {
                res.was_blocked = false;
                res.recovered = false;
                break;
            }
            if (cancel_hit.has_value() && !cancel_hit->box.empty()) {
                modal_unrecognized_retries = 0;
                if (ctx.should_stop()) break;
                const Point pt = cancel_hit->box.center();
                if (ctx.touch->click(pt.x, pt.y)) {
                    ++res.actions_taken;
                }
            } else if (modal_unrecognized_retries < 1) {
                // 仅允许零点击等待 1 帧重检以容忍模态弹出过渡态，严禁对未知暖白模态盲点固定兜底坐标。
                ++modal_unrecognized_retries;
                ctx.clock->sleep_s(0.35);
                continue;
            } else {
                detail::emit_warn(ctx, "暖白弹窗无 OCR 结果或缺少明确取消按钮，严禁盲点兜底坐标，安全退出自愈");
                res.recovered = false;
                break;
            }
            ctx.clock->sleep_s(0.38);
            continue;
        }

        // c) 选项胶囊 / 对话分支（包含「呼叫救援/取消」与无退出词纯剧情分支）。
        const bool has_choice_stage =
            st.pills_confirmed_blocking ||
            (st.dialogue_hit.has_value() && st.dialogue_hit->kind == DialogueKind::Choice);
        if (has_choice_stage) {
            absent_streak = 0;
            const std::vector<Rect>& cand_pills =
                (st.dialogue_hit.has_value() && !st.dialogue_hit->choice_boxes.empty())
                    ? st.dialogue_hit->choice_boxes
                    : st.pills;
            const bool allow_non_exit = st.has_cream || st.dialogue_hit.has_value();
            std::vector<OcrHit> choice_hits =
                !st.pre_choice_ocr.empty()
                    ? st.pre_choice_ocr
                    : (allow_non_exit ? collect_choice_ocr_hits(ctx, fv, cand_pills)
                                      : collect_pill_only_ocr_hits(ctx, fv, cand_pills));
            if (ctx.should_stop()) break;

            bool used_exit = false;
            if (const auto pt = pick_safe_choice_click_point(choice_hits, cand_pills, allow_non_exit, &used_exit);
                pt.has_value()) {
                (void)ctx.touch->click(pt->x, pt->y);
                ++res.actions_taken;
                ctx.clock->sleep_s(0.38);
            } else if (allow_non_exit) {
                (void)ctx.touch->click(advance_pt.x, advance_pt.y);
                ++res.actions_taken;
                ctx.clock->sleep_s(0.32);
            } else {
                // 纯 [pills ] 无显式退出词时零点击立即中止，杜绝盲点或空等。
                break;
            }
            continue;
        }

        // d) 奶油对话气泡（可能附带无视觉框的文字选项，先 OCR 选项区，否则检测等待三点或点击推进）。
        if (st.has_cream || st.dialogue_hit.has_value()) {
            absent_streak = 0;
            if (ctx.ocr != nullptr) {
                Rect choice_roi = ctx.mapper->roi("dialogue_choice");
                // 奶油气泡可见时将无框选项扫描区下界裁剪至 720p y<=460（位于实机气泡顶部 y=468 上方），
                // 彻底避免鹊可播报等奶油气泡正文（如 y=524/546）落入 dialogue_choice 被误当分支选项点击。
                const int cream_choice_bottom =
                    st.has_cream ? detail::map_pt_720(*ctx.mapper, 0.0, 460.0).y : choice_roi.bottom();
                if (st.has_cream && choice_roi.bottom() > cream_choice_bottom) {
                    choice_roi.h = std::max(0, cream_choice_bottom - choice_roi.y);
                }
                if (!choice_roi.empty()) {
                    const auto raw_choice_hits = detail::ocr_roi(ctx, fv, choice_roi);
                    if (ctx.should_stop()) break;
                    std::vector<OcrHit> choice_hits;
                    choice_hits.reserve(raw_choice_hits.size());
                    for (const auto& h : raw_choice_hits) {
                        if (st.has_cream && !h.box.empty() && h.box.center().y > cream_choice_bottom) {
                            continue;
                        }
                        choice_hits.push_back(h);
                    }
                    if (!choice_hits.empty()) {
                        if (const auto pt =
                                pick_safe_choice_click_point(choice_hits, {}, /*allow_non_exit_fallback=*/true, nullptr);
                            pt.has_value()) {
                            (void)ctx.touch->click(pt->x, pt->y);
                            ++res.actions_taken;
                            ctx.clock->sleep_s(0.38);
                            continue;
                        }
                    }
                }
            }
            const bool waiting_dots = ctx.dialogue != nullptr && ctx.dialogue->has_waiting_dots(fv, *ctx.mapper);
            if (waiting_dots) {
                ctx.clock->sleep_s(0.30);
            } else {
                if (!st.dialogue_hit.has_value()) {
                    if (pure_visual_cream_clicks >= 3 && !has_broadcast_ocr_keyword(ctx, fv)) {
                        detail::emit_warn(ctx, "纯视觉奶油底色无对话模板命中且点击已达上限（3 次），触发防误报熔断退出");
                        break;
                    }
                    if (pure_visual_cream_clicks < 3) {
                        ++pure_visual_cream_clicks;
                    }
                } else {
                    pure_visual_cream_clicks = 0;
                }
                (void)ctx.touch->click(advance_pt.x, advance_pt.y);
                ++res.actions_taken;
                ctx.clock->sleep_s(0.32);
            }
            continue;
        }

        // e) 底部暗色「每日星光播报」框 -> 点击安全底部居中推进点跳过；
        //    无 OCR 佐证的纯视觉命中严格限制 <= 3 次且点击后若画面无变化立即熔断，绝不产生 12s 点击风暴。
        if (st.has_broadcast) {
            absent_streak = 0;
            if (!st.broadcast_ocr_confirmed) {
                Image cur_gray = extract_broadcast_core_gray(fv, *ctx.mapper);
                const bool unchanged = !prev_broadcast_gray.empty() &&
                                       mean_absdiff_gray(prev_broadcast_gray, cur_gray) < 2.0;
                if (unchanged || pure_visual_broadcast_clicks >= 3) {
                    detail::emit_warn(ctx, "纯视觉暗色播报框点击无变化或达上限（" +
                                               std::to_string(pure_visual_broadcast_clicks) +
                                               " 次），触发防误报熔断退出");
                    break;
                }
                prev_broadcast_gray = std::move(cur_gray);
                ++pure_visual_broadcast_clicks;
            } else {
                pure_visual_broadcast_clicks = 0;
                prev_broadcast_gray = {};
            }
            (void)ctx.touch->click(advance_pt.x, advance_pt.y);
            ++res.actions_taken;
            ctx.clock->sleep_s(0.35);
            continue;
        }

        // f) 确认已恢复正常态：空闲 HUD 恢复立即退出，否则连续 2 帧无任何对话/弹窗即退出。
        if (ctx.hud_probe != nullptr && ctx.hud_probe->is_idle_hud(fv, *ctx.mapper)) {
            res.recovered = true;
            break;
        }
        if (detail::dismiss_blocking_overlay_if_safe(ctx, fv)) {
            absent_streak = 0;
            ++res.actions_taken;
            continue;
        }
        if (++absent_streak >= 2) {
            res.recovered = true;
            break;
        }
        ctx.clock->sleep_s(0.20);
    }

    if (res.recovered && stick != nullptr && relock_pitch_after && !ctx.should_stop()) {
        res.relocked_pitch = lock_top_down_pitch(ctx, *stick);
    }
    if (res.recovered) {
        detail::emit_info(ctx, "误触发对话/弹窗自愈成功（操作 " + std::to_string(res.actions_taken) +
                                   " 次" + (res.relocked_pitch ? "，已重锁俯视角" : "") + "）");
    } else {
        detail::emit_warn(ctx, "误触发对话/弹窗自愈超时或中断");
    }
    return res;
}

bool ensure_island_map_ready(TaskContext& ctx,
                             nav::NavSession& nav,
                             std::string_view task_tag,
                             const nav::NavSessionOptions& nav_opt,
                             bool require_valid_ocean,
                             bool* io_auto_init_attempted) {
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || ctx.should_stop()) {
        return false;
    }
    if (!nav_opt.use_cached_map) {
        return false;
    }

    (void)recover_from_accidental_dialogue(ctx, nullptr, 12.0, /*relock_pitch_after=*/false);
    if (ctx.should_stop()) {
        return false;
    }

    if (!nav.active()) {
        (void)nav.try_attach(ctx, task_tag, nav_opt);
    }
    if (ctx.should_stop()) {
        return false;
    }

    auto is_ready = [&]() -> bool {
        if (!nav.active()) return false;
        if (require_valid_ocean && count_water_deep_cells(nav.grid()) <= 0) return false;
        return true;
    };
    if (is_ready()) {
        return true;
    }

    // 单次任务内仅允许自动重建 1 次，且需要具备合法可写地图根目录，失败后由调用方平滑降级。
    if (!nav_opt.allow_initial_map_open || !has_writable_pi_root(ctx, nav_opt)) {
        return false;
    }
    if (io_auto_init_attempted != nullptr) {
        if (*io_auto_init_attempted) {
            return false;
        }
        *io_auto_init_attempted = true;
    }

    const bool invalid_ocean = nav.active() && require_valid_ocean && count_water_deep_cells(nav.grid()) <= 0;
    detail::emit_info(ctx, invalid_ocean
                               ? "当前岛屿缓存地图外海格数为 0（疑似黄昏废图），自动触发 M 图重建……"
                               : "未命中当前岛屿缓存地图，自动触发 M 图全岛建图……");

    nav::IslandMapInitConfig init_cfg{};
    init_cfg.pi_root = nav::resolve_pi_root(ctx, nav_opt.pi_root);
    init_cfg.assume_min_zoom = nav_opt.assume_min_zoom;
    init_cfg.manual_zoom_grace_s = nav_opt.manual_zoom_grace_s;
    init_cfg.preserve_overrides = true;

    if (!run_island_map_init(ctx, init_cfg) || ctx.should_stop()) {
        detail::emit_warn(ctx, "自动 M 图建图未完成，平滑降级至兜底寻路");
        return false;
    }

    nav::NavSessionOptions retry_opt = nav_opt;
    retry_opt.pi_root = init_cfg.pi_root;
    if (!nav.try_attach(ctx, task_tag, retry_opt) ||
        (require_valid_ocean && count_water_deep_cells(nav.grid()) <= 0)) {
        if (!retry_opt.island_id.empty() && !ctx.should_stop()) {
            retry_opt.island_id.clear();
            (void)nav.try_attach(ctx, task_tag, retry_opt);
        }
    }
    return is_ready();
}

bool has_top_home_return_visual_cue(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    if (!has_main_world_corner_icons_visual(frame_bgr, mapper)) return false;
    const Rect door_roi = detail::map_720(mapper, 700.0, 18.0, 56.0, 54.0);
    const Rect txt_roi = detail::map_720(mapper, 705.0, 72.0, 45.0, 20.0);
    const double door_warm = region_pixel_ratio(frame_bgr, door_roi, &is_home_door_warm_bgr);
    const double door_gold = region_pixel_ratio(frame_bgr, door_roi, &is_home_door_gold_bgr);
    const double txt_white = region_pixel_ratio(frame_bgr, txt_roi, &is_bright_label_bgr);
    return door_warm >= 0.25 && door_gold >= 0.10 && txt_white >= 0.06;
}

std::optional<Point> find_top_home_return_template(const ImageView& frame_bgr,
                                                   const CoordMapper& mapper,
                                                   const ImageView& template_bgra,
                                                   double template_scale_factor,
                                                   double* out_score) noexcept {
    if (out_score != nullptr) *out_score = 0.0;
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || template_bgra.empty() ||
        template_bgra.channels() < 3 || template_scale_factor <= 0.05) {
        return std::nullopt;
    }

    // 覆盖移动端 (650..830, 0..115) 与上游右锚定顶栏 (710..930, 0..88) 并集 ROI
    const Rect roi = detail::map_720(mapper, 650.0, 0.0, 280.0, 115.0)
                         .clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.empty()) return std::nullopt;

    const Image roi_gray = to_gray8(frame_bgr.subview(roi));
    const Image tpl_gray = to_gray8(template_bgra);
    Image tpl_mask;
    if (template_bgra.channels() >= 4) {
        tpl_mask = extract_alpha_channel(template_bgra);
        for (int y = 0; y < tpl_mask.height(); ++y) {
            std::uint8_t* row = tpl_mask.row(y);
            for (int x = 0; x < tpl_mask.width(); ++x) {
                row[x] = row[x] > 0 ? 255 : 0;
            }
        }
    } else {
        tpl_mask = Image(template_bgra.width(), template_bgra.height(), 1, 255);
    }

    const double base_sx = mapper.scale() * template_scale_factor;
    const std::array<double, 2> sy_factors = {1.0, 1.0 / 0.9};
    double best_score = 0.0;
    std::optional<Point> best_center;

    for (double sy_mul : sy_factors) {
        const int tw = std::max(4, static_cast<int>(std::lround(tpl_gray.width() * base_sx)));
        const int th = std::max(4, static_cast<int>(std::lround(tpl_gray.height() * base_sx * sy_mul)));
        if (tw > roi_gray.width() || th > roi_gray.height()) continue;

        const InterpMode interp = (tw < tpl_gray.width() || th < tpl_gray.height())
                                      ? InterpMode::Area
                                      : InterpMode::Bilinear;
        const Image scaled_tpl =
            (tw == tpl_gray.width() && th == tpl_gray.height())
                ? tpl_gray.clone()
                : resize(tpl_gray.view(), tw, th, interp);
        Image scaled_mask =
            (tw == tpl_mask.width() && th == tpl_mask.height())
                ? tpl_mask.clone()
                : resize(tpl_mask.view(), tw, th, InterpMode::Nearest);
        int mask_count = 0;
        for (int y = 0; y < scaled_mask.height(); ++y) {
            std::uint8_t* row = scaled_mask.row(y);
            for (int x = 0; x < scaled_mask.width(); ++x) {
                if (row[x] > 127) {
                    row[x] = 255;
                    ++mask_count;
                } else {
                    row[x] = 0;
                }
            }
        }
        if (mask_count == 0) continue;

        const MatchResult mr = match_template_best(
            roi_gray.view(), scaled_tpl.view(), MatchMethod::CCoeffNormed, scaled_mask.view());
        if (!mr.valid || !std::isfinite(mr.score) || mr.score > 1.001 || mr.score <= 0.82) {
            continue;
        }
        if (mr.location.x < 0 || mr.location.y < 0 ||
            mr.location.x + tw > roi_gray.width() || mr.location.y + th > roi_gray.height()) {
            continue;
        }

        // 弹窗压暗时顶栏图标仍会保留高相关性，用掩膜区均亮 >= 125 过滤压暗态
        double lum_sum = 0.0;
        for (int y = 0; y < th; ++y) {
            const std::uint8_t* mrow = scaled_mask.row(y);
            const std::uint8_t* grow = roi_gray.row(mr.location.y + y) + mr.location.x;
            for (int x = 0; x < tw; ++x) {
                if (mrow[x] != 0) lum_sum += static_cast<double>(grow[x]);
            }
        }
        const double mean_lum = lum_sum / static_cast<double>(mask_count);
        if (mean_lum < 125.0) continue;

        if (mr.score > best_score) {
            best_score = mr.score;
            best_center = Point{roi.x + mr.location.x + tw / 2, roi.y + mr.location.y + th / 2};
        }
    }

    if (out_score != nullptr) *out_score = best_score;
    return best_center;
}

DockExitToCoastResult navigate_out_of_dock_to_coast(TaskContext& ctx,
                                                    VirtualJoystick& stick,
                                                    const DockExitToCoastConfig& cfg) {
    DockExitToCoastResult res{};
    if (!ctx.frames || !ctx.clock || !ctx.mapper || ctx.should_stop()) {
        res.message = "缺少依赖或任务已停止";
        return res;
    }

    // 1. 标准大码头出生点视角对齐（平视态判定区分度最高）：
    //    刚返航/落地默认镜头面向角色正面与大海灯塔（码头桥在镜头背后），先水平转镜 180° 对准角色背后，
    //    让左前方的码头桥与岛上绿树进入视野，并用平视帧视觉闭环确认已彻底背对大海（oc<6%）。
    if (cfg.align_camera_behind_spawn && !ctx.should_stop()) {
        bool need_turn_180 = cfg.force_turn_180_to_bridge;
        if (auto pre_cap = ctx.frames->capture(); pre_cap.ok() && !pre_cap.value.empty()) {
            const DockCoastProbe pre = probe_dock_coast_frame(ctx, pre_cap.value.view());
            const double pre_land = std::max(pre.inland_grass_ratio, pre.inland_snow_ratio);
            const bool facing_sea = (pre.ocean_ratio >= 0.06 || pre.raw_deep_ratio >= 0.05) && pre_land < 0.03;
            detail::emit_info(ctx, "标准大码头出港前探针: oc=" + std::to_string(static_cast<int>(pre.ocean_ratio * 100.0)) +
                                       "% deep=" + std::to_string(static_cast<int>(pre.raw_deep_ratio * 100.0)) +
                                       "% land=" + std::to_string(static_cast<int>(pre_land * 100.0)) +
                                       "% pier=" + std::to_string(static_cast<int>(pre.pier_ratio * 100.0)) +
                                       "% under=" + std::to_string(pre.pier_under_feet_px) +
                                       " near=" + std::to_string(pre.pier_near_feet_px));
            if (pre_land >= 0.05 && pre.ocean_ratio < 0.06 && pre.raw_deep_ratio < 0.05) {
                need_turn_180 = false;
            } else if (facing_sea) {
                need_turn_180 = true;
            }
        }
        if (need_turn_180 && !ctx.should_stop()) {
            detail::emit_info(ctx, "标准大码头出生点面向大海，先分段转镜 180° 对准角色背后以锁定码头桥……");
            turn_camera_horizontal_deg(ctx, stick, 180.0);
            ctx.clock->sleep_s(0.22);
            // 平视闭环复核：仅在仍见大片海面(>=16%)时按 45° 补转，避免桥右侧少量侧海水(5~10%)触发过转撞向木箱堆。
            for (int fix = 0; fix < 3 && !ctx.should_stop(); ++fix) {
                auto post_cap = ctx.frames->capture();
                if (!post_cap.ok() || post_cap.value.empty()) break;
                const DockCoastProbe post = probe_dock_coast_frame(ctx, post_cap.value.view());
                if (post.ocean_ratio < 0.16 && post.raw_deep_ratio < 0.12) {
                    break;
                }
                detail::emit_info(ctx, "转镜 180° 后仍见大片海面(oc=" +
                                           std::to_string(static_cast<int>(post.ocean_ratio * 100.0)) +
                                           "%)，补转 +45° 对准角色背后码头桥……");
                turn_camera_horizontal_deg(ctx, stick, 45.0);
                ctx.clock->sleep_s(0.20);
            }
        } else {
            detail::emit_info(ctx, "视角已对准角色背后与码头桥，直接执行标准大码头固定出港动作……");
        }
    }
    if (ctx.should_stop()) return res;

    // 2. 标准大码头实机标定固定出港动作（保持平视直接过桥，避免过早压俯视干扰）：
    //    (a) 微左前(-PI/2 - 10° ≈ -0.175 rad) 连续按住 1.20s，正中切入码头桥入口；
    //    (b) 正前(-PI/2) 连续按住 2.80s，笔直走完码头桥踏上开阔沙滩；
    //    (c) 随后压至全俯视角做视觉闭环复核（若仍在木桥上则续走直至彻底离桥）。
    const double align_s = std::clamp(cfg.align_bridge_step_s, 0.0, 2.0);
    if (align_s >= 0.10 && !ctx.should_stop()) {
        (void)stick.step_move(-VirtualJoystick::kPi * 0.5 - 0.175, 1.0, 1.20, /*release_after=*/false);
    }
    if (ctx.should_stop()) return res;

    const double fwd_total = std::clamp(std::max(cfg.exit_dock_forward_s, 2.8), 0.3, 4.0);
    (void)stick.step_move(-VirtualJoystick::kPi * 0.5, 1.0, fwd_total, /*release_after=*/true);
    if (ctx.should_stop()) return res;

    // 3. 压至全俯视角，稳定后续离桥复核、横向缓冲与海岸视觉判定。
    (void)lock_top_down_pitch(ctx, stick, std::clamp(cfg.pitch_passes, 1, 8));
    if (ctx.should_stop()) return res;

    int extra_dock_steps = 0;
    {
        auto is_still_on_dock = [](const DockCoastProbe& p) -> bool {
            return p.pier_detected || p.pier_near_feet_px >= 1800 || p.pier_under_feet_px >= 1000 ||
                   p.pier_ahead_px >= 5000;
        };
        Image prev_dock_f;
        int dock_fwd_stalls = 0;
        constexpr int kMaxExtraDockSteps = 12;
        for (int ext = 0; ext < kMaxExtraDockSteps && !ctx.should_stop(); ++ext) {
            auto dc = ctx.frames->capture();
            if (!dc.ok() || dc.value.empty()) break;
            const DockCoastProbe dp = probe_dock_coast_frame(ctx, dc.value.view());
            const double dp_inland_land = std::max(dp.inland_grass_ratio, dp.inland_snow_ratio);
            const bool still_on_heavy_deck =
                dp.pier_detected || dp.pier_near_feet_px >= 12000 || dp.pier_under_feet_px >= 6000;
            if ((!is_still_on_dock(dp) || dp_inland_land >= 0.22) && !still_on_heavy_deck) {
                if (extra_dock_steps > 0 && dp_inland_land < 0.20 && !ctx.should_stop()) {
                    (void)stick.step_move(-VirtualJoystick::kPi * 0.5, 1.0, 0.60, /*release_after=*/true);
                }
                break;
            }
            if (!prev_dock_f.empty()) {
                const double mad = compute_center_world_mad_gray(prev_dock_f.view(), dc.value.view());
                if (mad >= 0.0 && mad < 2.5) {
                    if (++dock_fwd_stalls >= 2) {
                        detail::emit_info(ctx, "出码头桥直行遇前方阻挡，提前转入横向缓冲绕离……");
                        break;
                    }
                } else {
                    dock_fwd_stalls = 0;
                }
            }
            prev_dock_f = std::move(dc.value);
            if (extra_dock_steps == 0) {
                detail::emit_info(ctx, "仍在码头桥延伸段，视觉闭环继续直行直至彻底下桥进入沙滩……");
            }
            (void)stick.step_move(-VirtualJoystick::kPi * 0.5, 1.0, 0.50, /*release_after=*/true);
            ++extra_dock_steps;
        }
    }
    if (ctx.should_stop()) return res;

    // 4. 下桥后沿开阔沙滩留足横向安全缓冲（默认优先西侧/左移避开东侧咖啡厅与拱门，遇阻自适应切换东侧）。
    const double buf_total = std::clamp(cfg.lateral_buffer_s, 0.4, 6.0);
    constexpr int kBufferSegs = 4;
    const double buf_seg = buf_total / static_cast<double>(kBufferSegs);
    int buffer_dir = -1; // -1=西侧(angle=PI，左侧开阔沙滩), +1=东侧(angle=0)
    int primary_stalls = 0;
    int primary_pier_hits = 0;
    auto is_on_wooden_deck = [](const DockCoastProbe& p) -> bool {
        return p.pier_detected || p.pier_near_feet_px >= 18000 || p.pier_under_feet_px >= 10000;
    };
    Image prev_buf_frame;
    if (auto c0 = ctx.frames->capture(); c0.ok() && !c0.value.empty()) {
        prev_buf_frame = std::move(c0.value);
    }
    for (int i = 0; i < kBufferSegs && !ctx.should_stop(); ++i) {
        const double ang = (buffer_dir > 0) ? 0.0 : VirtualJoystick::kPi;
        (void)stick.step_move(ang, 1.0, buf_seg, /*release_after=*/true);
        if (ctx.should_stop()) return res;
        if (buffer_dir < 0 && cfg.lateral_stall_mad > 0.0) {
            if (auto ci = ctx.frames->capture(); ci.ok() && !ci.value.empty()) {
                if (!prev_buf_frame.empty()) {
                    const double mad = compute_center_world_mad_gray(prev_buf_frame.view(), ci.value.view());
                    if (mad >= 0.0 && mad < cfg.lateral_stall_mad) {
                        ++primary_stalls;
                    } else {
                        primary_stalls = 0;
                    }
                }
                const DockCoastProbe bp = probe_dock_coast_frame(ctx, ci.value.view());
                if (is_on_wooden_deck(bp)) {
                    ++primary_pier_hits;
                } else {
                    primary_pier_hits = 0;
                }
                prev_buf_frame = std::move(ci.value);
                if (primary_stalls >= 2 || primary_pier_hits >= 2) {
                    buffer_dir = 1;
                    detail::emit_info(ctx, "码头西侧缓冲遇阻，自动切换东侧留足开阔沙滩缓冲……");
                    for (int e = 0; e < kBufferSegs + 1 && !ctx.should_stop(); ++e) {
                        (void)stick.step_move(0.0, 1.0, buf_seg, /*release_after=*/true);
                    }
                    break;
                }
            }
        }
    }
    res.buffer_direction = buffer_dir;
    if (ctx.should_stop()) return res;

    // 5. 水平分段转镜 180° 对准海边（若欠转未见海面，按 45° 闭环补转直至锁定海面）。
    detail::emit_info(ctx, "已走出码头桥并留足沙滩缓冲，分段转镜 180° 对准海边……");
    turn_camera_horizontal_deg(ctx, stick, 180.0);
    ctx.clock->sleep_s(0.22);
    for (int fix = 0; fix < 3 && !ctx.should_stop(); ++fix) {
        auto sea_cap = ctx.frames->capture();
        if (!sea_cap.ok() || sea_cap.value.empty()) break;
        const DockCoastProbe sp = probe_dock_coast_frame(ctx, sea_cap.value.view());
        if (sp.ocean_ratio >= 0.06 || sp.raw_deep_ratio >= 0.05) {
            break;
        }
        detail::emit_info(ctx, "转海 180° 后海面仍偏少(oc=" +
                                   std::to_string(static_cast<int>(sp.ocean_ratio * 100.0)) +
                                   "%)，补转 +45° 对准海边……");
        turn_camera_horizontal_deg(ctx, stick, 45.0);
        ctx.clock->sleep_s(0.20);
    }
    if (ctx.should_stop()) return res;

    // 6. 视觉闭环自动朝海走到黄金海岸线（未见海时 360° 环扫自动锁海，见海后按质心微调对准海面）。
    auto check_reached = [&](const DockCoastProbe& p) -> bool {
        if (is_on_wooden_deck(p)) {
            return false;
        }
        return p.ocean_ratio >= cfg.target_ocean_ratio ||
               p.raw_deep_ratio >= std::max(0.18, cfg.target_ocean_ratio - 0.02) ||
               p.ahead_water_ratio >= cfg.target_ahead_water ||
               p.feet_water_ratio >= cfg.target_feet_water;
    };

    DockCoastProbe last_probe{};
    if (auto init_sea = ctx.frames->capture(); init_sea.ok() && !init_sea.value.empty()) {
        last_probe = probe_dock_coast_frame(ctx, init_sea.value.view());
        if (check_reached(last_probe)) {
            res.reached_coast = true;
        }
    }
    int blind_steps = 0;
    const int max_steps = std::clamp(cfg.max_sea_walk_steps + (extra_dock_steps > 0 ? 3 : 0), 1, 12);
    for (int step = 0; step < max_steps && !res.reached_coast && !ctx.should_stop(); ++step) {
        double move_ang = -VirtualJoystick::kPi * 0.5;
        if (last_probe.centroid_x_norm.has_value() && last_probe.ocean_ratio >= 0.05) {
            const double err = std::clamp((*last_probe.centroid_x_norm - 0.5) * 2.0, -1.0, 1.0);
            move_ang += err * (18.0 * VirtualJoystick::kPi / 180.0);
        }
        const double step_s = (last_probe.ocean_ratio >= 0.22)
                                  ? std::clamp(cfg.sea_walk_fine_step_s, 0.15, 1.2)
                                  : std::clamp(cfg.sea_walk_step_s, 0.20, 1.5);
        (void)stick.step_move(move_ang, 1.0, step_s, /*release_after=*/true);
        ++res.sea_walk_steps;
        if (ctx.should_stop()) return res;
        ctx.clock->sleep_s(0.15);

        auto fc = ctx.frames->capture();
        if (!fc.ok() || fc.value.empty()) continue;
        last_probe = probe_dock_coast_frame(ctx, fc.value.view());
        if (check_reached(last_probe)) {
            res.reached_coast = true;
            break;
        }
        if (last_probe.ocean_ratio < 0.04 && last_probe.raw_deep_ratio < 0.03) {
            ++blind_steps;
            if (blind_steps >= 2 && cfg.enable_visual_sea_scan && !res.used_visual_scan) {
                res.used_visual_scan = true;
                double best_ratio = last_probe.ocean_ratio;
                int best_idx = 0;
                for (int k = 1; k <= 5 && !ctx.should_stop(); ++k) {
                    turn_camera_horizontal_deg(ctx, stick, 60.0);
                    ctx.clock->sleep_s(0.15);
                    if (auto sc = ctx.frames->capture(); sc.ok() && !sc.value.empty()) {
                        const auto sp = probe_dock_coast_frame(ctx, sc.value.view());
                        if (sp.ocean_ratio > best_ratio) {
                            best_ratio = sp.ocean_ratio;
                            best_idx = k;
                            last_probe = sp;
                        }
                    }
                }
                if (!ctx.should_stop()) {
                    const int back_steps = (best_idx == 0) ? 1 : (best_idx - 5);
                    if (back_steps != 0) {
                        turn_camera_horizontal_deg(ctx, stick, static_cast<double>(back_steps) * 60.0);
                        ctx.clock->sleep_s(0.15);
                    }
                    if (check_reached(last_probe)) {
                        res.reached_coast = true;
                        break;
                    }
                }
                blind_steps = 0;
            }
        } else {
            blind_steps = 0;
        }
    }
    if (ctx.should_stop()) return res;

    // 6. 背离木码头侧转 90° 进入平行海岸线巡海交棒姿态：
    // 东侧缓冲(+1) 左转 -90° -> 海在右、码头在后；西侧缓冲(-1) 右转 +90° -> 海在左、码头在后。
    turn_camera_horizontal_deg(ctx, stick, (buffer_dir > 0) ? -90.0 : 90.0);
    ctx.clock->sleep_s(0.20);
    if (ctx.should_stop()) return res;

    if (auto final_cap = ctx.frames->capture(); final_cap.ok() && !final_cap.value.empty()) {
        auto fp = probe_dock_coast_frame(ctx, final_cap.value.view());
        if (fp.ahead_water_ratio >= 0.45 && !ctx.should_stop()) {
            // 岸线呈弧湾时转满 90° 后前方仍正对大片海面（aw>=45%），向背海侧固定微调 18° 对齐切线且不丢海侧。
            turn_camera_horizontal_deg(ctx, stick, (buffer_dir > 0) ? -18.0 : 18.0);
            ctx.clock->sleep_s(0.15);
            if (auto fc_trim = ctx.frames->capture(); fc_trim.ok() && !fc_trim.value.empty()) {
                fp = probe_dock_coast_frame(ctx, fc_trim.value.view());
            }
        }
        if (fp.ocean_ratio < cfg.coast_ready_min_ratio && fp.side != OceanSide::None &&
            fp.feet_water_ratio < cfg.target_feet_water && !ctx.should_stop()) {
            const double sea_ang = (fp.side == OceanSide::Right) ? 0.0 : VirtualJoystick::kPi;
            (void)stick.step_move(sea_ang, 1.0, 0.30, /*release_after=*/true);
            ctx.clock->sleep_s(0.15);
            if (auto fc2 = ctx.frames->capture(); fc2.ok() && !fc2.value.empty()) {
                fp = probe_dock_coast_frame(ctx, fc2.value.view());
            }
        }
        res.final_ocean_ratio = fp.ocean_ratio;
        res.final_side = fp.side;
        res.final_pier_detected = fp.pier_detected;
        if (fp.ocean_ratio >= 0.08 && fp.side != OceanSide::None && !is_on_wooden_deck(fp)) {
            res.reached_coast = true;
        }
    }

    res.completed = !ctx.should_stop();
    res.message = res.reached_coast
                      ? "已走出码头留足缓冲并视觉朝海抵达海岸线"
                      : "已完成出码头与横向缓冲移动（未完全锁定海面，交由巡海状态机兜底扫描）";
    detail::emit_info(ctx, res.message);
    return res;
}

UnstuckResult try_unstuck_recovery(TaskContext& ctx,
                                   VirtualJoystick* stick,
                                   nav::NavSession* nav,
                                   const nav::UnstuckConfig& cfg,
                                   nav::UnstuckState& state) {
    UnstuckResult res{};
    if (!cfg.enable_visit_unstuck ||
        !ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || ctx.should_stop()) {
        return res;
    }

    const int max_attempts = std::clamp(cfg.max_attempts, 0, 5);
    const double now_s = ctx.clock->now_s();
    if (max_attempts <= 0 || state.attempts >= max_attempts) {
        res.message = "深度脱卡次数已达本次任务上限";
        return res;
    }
    if (cfg.cooldown_s > 0.0 && (now_s - state.last_attempt_s) < cfg.cooldown_s) {
        res.message = "深度脱卡处于冷却期";
        return res;
    }

    if (stick != nullptr) {
        stick->release_all();
    }
    state.attempts += 1;
    state.last_attempt_s = now_s;
    res.attempted = true;
    // 脱卡过程计入活跃时钟暂停，自动从 RouteMetrics 与海岸无鱼获计时器中剔除。
    auto route_pause = RouteMetrics::pause_active(ctx);

    const bool has_nav = (nav != nullptr && nav->active());
    Image before_world_frame;
    if (auto bc = ctx.frames->capture(); bc.ok() && !bc.value.empty()) {
        before_world_frame = std::move(bc.value);
    }

    auto is_youhu_page = [&](const ImageView& fv) -> bool {
        if (has_youhu_tab_visual_cue(fv, *ctx.mapper)) return true;
        const Rect tab_roi = detail::map_720(*ctx.mapper, 40.0, 10.0, 500.0, 90.0);
        return detail::find_ocr_roi(ctx, fv, tab_roi, {"星空过客", "星空好友"}).has_value();
    };

    auto is_menu_or_settings_frame = [&](const ImageView& fv) -> bool {
        if (detail::is_phone_menu_open(ctx, fv) || is_youhu_page(fv)) return true;
        const Rect hdr = detail::map_720(*ctx.mapper, 40, 15, 240, 85);
        return detail::find_ocr_roi(ctx, fv, hdr,
                                    {"设置", "账号", "控制", "画面", "声音", "语言", "好友", "友呼", "星海"})
            .has_value();
    };

    auto close_residual_ui = [&]() {
        if (ctx.should_stop()) return;
        const Point settings_close = detail::map_pt_720(*ctx.mapper, 1212, 54);
        const Point phone_close = detail::map_pt_720(*ctx.mapper, 83, 71);
        for (int i = 0; i < 3 && !ctx.should_stop(); ++i) {
            auto c = ctx.frames->capture();
            if (!c.ok() || c.value.empty()) break;
            const ImageView fv = c.value.view();
            const Rect hdr = detail::map_720(*ctx.mapper, 40, 15, 240, 85);
            if (is_youhu_page(fv) ||
                detail::find_ocr_roi(ctx, fv, hdr, {"设置", "账号", "控制", "画面", "声音", "语言", "好友", "友呼", "星海"}).has_value()) {
                (void)ctx.touch->click(settings_close.x, settings_close.y);
                ctx.clock->sleep_s(0.45);
                continue;
            }
            if (detail::is_phone_menu_open(ctx, fv)) {
                (void)ctx.touch->click(phone_close.x, phone_close.y);
                ctx.clock->sleep_s(0.45);
                continue;
            }
            break;
        }
        (void)recover_from_accidental_dialogue(ctx, stick, 6.0, /*relock_pitch_after=*/false);
    };

    auto verify_visual_displacement = [&]() -> bool {
        if (ctx.should_stop() || before_world_frame.empty()) return false;
        auto ac = ctx.frames->capture();
        if (!ac.ok() || ac.value.empty()) return false;
        const ImageView av = ac.value.view();
        if (is_menu_or_settings_frame(av) || is_youhu_page(av) || is_text_input_modal_open(av, *ctx.mapper)) {
            return false;
        }
        const double mad = compute_center_world_mad_gray(before_world_frame.view(), av);
        return mad >= 12.0;
    };

    if (cfg.enable_visit_unstuck && !ctx.should_stop()) {
        detail::emit_info(ctx, "尝试深度脱卡（拜访好友星球返航本岛码头并自动走向海岸线）……");
        Image return_home_tpl;
        double return_home_tpl_scale = 1.0;
        if (ctx.resolver != nullptr) {
            if (auto p = ctx.resolver->resolve_image("ui/return_home.png"); p.has_value()) {
                if (auto img = load_png_file(*p); img.ok() && !img.value.empty()) {
                    return_home_tpl = std::move(img.value);
                    return_home_tpl_scale = ctx.resolver->resolve_image_scale_factor("ui/return_home.png");
                }
            }
        }
        auto find_top_home_button = [&](const ImageView& fv) -> std::optional<Point> {
            if (!return_home_tpl.empty()) {
                if (auto tpl_pt = find_top_home_return_template(
                        fv, *ctx.mapper, return_home_tpl.view(), return_home_tpl_scale);
                    tpl_pt.has_value()) {
                    return tpl_pt;
                }
            }
            const Rect top_home_roi = detail::map_720(*ctx.mapper, 650.0, 0.0, 180.0, 115.0);
            if (auto hit = detail::find_ocr_roi(ctx, fv, top_home_roi, {"回家", "返回星球", "离开星球"});
                hit.has_value()) {
                return hit->box.center();
            }
            return std::nullopt;
        };

        bool departed = false;
        bool already_on_friend_planet = false;
        if (auto pre_cap = ctx.frames->capture(); pre_cap.ok() && !pre_cap.value.empty()) {
            if (find_top_home_button(pre_cap.value.view()).has_value()) {
                already_on_friend_planet = true;
                departed = true;
                detail::emit_info(ctx, "检测到当前已身处好友星球（顶栏可见「回家」），直接跳过拜访入口返航本岛码头……");
            }
        }
        const Rect full_roi = detail::map_720(*ctx.mapper, 40.0, 20.0, 1200.0, 680.0);
        const Rect interact_roi = detail::map_720(*ctx.mapper, 940.0, 600.0, 320.0, 115.0);
        std::vector<Point> friend_candidates;
        std::size_t next_friend_idx = 0;
        std::vector<FriendListRow> current_friend_rows;
        std::vector<std::string> seen_friend_labels;
        int total_friend_attempts = 0;
        int friend_scroll_count = 0;
        bool switched_friends_tab = false;
        VisitFailureMatch last_visit_failure{};

        auto has_seen_friend = [&](const std::string& label) -> bool {
            return std::find(seen_friend_labels.begin(), seen_friend_labels.end(), label) !=
                   seen_friend_labels.end();
        };
        auto append_friend_candidates_from_frame = [&](const ImageView& fv, bool allow_fallback) {
            const Rect list_roi = detail::map_720(*ctx.mapper, 30.0, 96.0, 540.0, 548.0);
            const auto hits = detail::ocr_roi(ctx, fv, list_roi);
            bool found_online_only = false;
            bool saw_pinned_banner = false;
            const double scale = std::max(0.25, ctx.mapper->scale());
            for (const auto& h : hits) {
                const std::string c = compact_ws(h.text);
                if (c.empty() || c.find("好友申请") != std::string::npos) {
                    continue;
                }
                const int cy_720 = static_cast<int>(
                    std::lround(static_cast<double>(h.box.center().y - ctx.mapper->safe_rect().y) / scale));
                if (is_friend_pinned_banner(c, cy_720)) {
                    saw_pinned_banner = true;
                    continue;
                }
                const bool looks_offline =
                    contains_any(c, {"离线", "天前", "小时前", "分钟前", "周前", "月前"});
                const bool looks_online =
                    !looks_offline && (c.find("在线") != std::string::npos);
                if (looks_offline && !looks_online) {
                    if (!has_seen_friend(c) &&
                        static_cast<int>(friend_candidates.size()) < kMaxFriendVisitAttempts) {
                        seen_friend_labels.push_back(c);
                        friend_candidates.push_back(h.box.center());
                    }
                    continue;
                }
                if (looks_online) {
                    found_online_only = true;
                }
            }
            if (allow_fallback && friend_candidates.empty() && !found_online_only) {
                const bool has_interact_now =
                    detail::find_ocr_roi(ctx, fv, interact_roi, {"互动"}).has_value();
                if (switched_friends_tab || has_interact_now) {
                    const double fallback_y = saw_pinned_banner
                                                  ? static_cast<double>(kFriendCardCentersY720[0] + kFriendBannerHeight720)
                                                  : 210.0;
                    if (saw_pinned_banner) {
                        detail::emit_info(ctx, "自动复位：检测到挚友置顶提示，从提示下方的第一张好友卡片开始。");
                    }
                    friend_candidates.push_back(detail::map_pt_720(*ctx.mapper, 220.0, fallback_y));
                }
            }
        };

        auto emit_visit_failure_metric = [&](const char* mode, const VisitFailureMatch& fm) {
            JsonValue m = JsonValue::object();
            m.set("event", "visit_failure");
            m.set("mode", mode);
            m.set("reason_code", fm.code);
            m.set("reason_label", fm.label);
            ctx.emit_log("@@PETIT:METRIC@@ " + m.dump());
        };
        auto probe_immediate_visit_failure = [&]() -> VisitFailureMatch {
            for (int p = 0; p < 3 && !ctx.should_stop(); ++p) {
                ctx.clock->sleep_s(0.45);
                if (ctx.should_stop()) break;
                if (auto chk = ctx.frames->capture(); chk.ok() && !chk.value.empty()) {
                    if (auto fm = detect_visit_failure_toast(ctx, chk.value.view()); fm.matched()) {
                        return fm;
                    }
                }
            }
            return {};
        };
        auto try_next_friend_candidate = [&]() -> bool {
            while (total_friend_attempts < kMaxFriendVisitAttempts && !ctx.should_stop()) {
                if (next_friend_idx >= friend_candidates.size()) {
                    if (friend_scroll_count >= kMaxFriendScrolls || current_friend_rows.empty()) {
                        break;
                    }
                    std::vector<FriendListRow> next_rows;
                    const auto shift = scroll_friends_list_down(ctx, current_friend_rows, next_rows);
                    ++friend_scroll_count;
                    if (!shift.has_value() || *shift <= 0) {
                        break;
                    }
                    current_friend_rows = std::move(next_rows);
                    if (auto sc = ctx.frames->capture(); sc.ok() && !sc.value.empty()) {
                        append_friend_candidates_from_frame(sc.value.view(), /*allow_fallback=*/false);
                    }
                    if (next_friend_idx >= friend_candidates.size()) {
                        break;
                    }
                }
                const Point selected_friend = friend_candidates[next_friend_idx++];
                ++total_friend_attempts;
                if (!ctx.touch->click(selected_friend.x, selected_friend.y)) {
                    continue;
                }
                ctx.clock->sleep_s(0.60);
                bool visit_sent = false;
                if (auto vc = ctx.frames->capture(); vc.ok() && !vc.value.empty() && !ctx.should_stop()) {
                    // 实机 2 步：右下「互动」(1126,658) -> 弹出浮层「拜访星球」(1122,434)。
                    if (auto interact_btn = detail::find_ocr_roi(ctx, vc.value.view(), interact_roi, {"互动"});
                        interact_btn.has_value()) {
                        const Point ipt = interact_btn->box.center();
                        if (ctx.touch->click(ipt.x, ipt.y)) {
                            ctx.clock->sleep_s(0.80);
                            if (auto pc2 = ctx.frames->capture(); pc2.ok() && !pc2.value.empty() && !ctx.should_stop()) {
                                const Rect popup_roi = detail::map_720(*ctx.mapper, 940.0, 300.0, 330.0, 320.0);
                                Point visit_pt = detail::map_pt_720(*ctx.mapper, 1122.0, 434.0);
                                bool visit_ready = true;
                                if (auto go = detail::find_ocr_roi(ctx, pc2.value.view(), popup_roi,
                                                                   {"拜访星球", "前往星球", "拜访", "去Ta的星球", "前往"});
                                    go.has_value()) {
                                    visit_pt = go->box.center();
                                } else if (ctx.ocr != nullptr) {
                                    visit_ready = switched_friends_tab || is_youhu_page(pc2.value.view());
                                }
                                if (visit_ready && ctx.touch->click(visit_pt.x, visit_pt.y)) {
                                    visit_sent = true;
                                }
                            }
                        }
                    } else if (auto go = detail::find_ocr_roi(ctx, vc.value.view(), full_roi,
                                                              {"拜访星球", "前往星球", "拜访", "去Ta的星球"});
                               go.has_value()) {
                        // 兼容直接展示「前往星球 / 拜访」按钮的旧界面与单测 mock。
                        const Point gpt = go->box.center();
                        if (!ctx.should_stop() && ctx.touch->click(gpt.x, gpt.y)) {
                            visit_sent = true;
                        }
                    } else if (switched_friends_tab && is_youhu_page(vc.value.view())) {
                        // 纯视觉兜底：点击实机标定的右下「互动」(1126,658) -> 「拜访星球」(1122,434)。
                        const Point ipt = detail::map_pt_720(*ctx.mapper, 1126.0, 658.0);
                        if (ctx.touch->click(ipt.x, ipt.y)) {
                            ctx.clock->sleep_s(0.80);
                            const Point vpt = detail::map_pt_720(*ctx.mapper, 1122.0, 434.0);
                            if (!ctx.should_stop() && ctx.touch->click(vpt.x, vpt.y)) {
                                visit_sent = true;
                            }
                        }
                    }
                }
                if (!visit_sent) {
                    continue;
                }
                // 仅在识别到明确失败提示（如客户端版本不一致）时等待提示消失并换下一位可见好友；
                // 无明确失败提示时绝不重复发拜访请求，交由后续超时保护处理。
                if (auto fm = probe_immediate_visit_failure(); fm.matched()) {
                    last_visit_failure = fm;
                    detail::emit_warn(
                        ctx, "好友拜访失败（" + fm.label + "），等待提示消失后尝试下一位可见好友");
                    emit_visit_failure_metric("friend_list", fm);
                    (void)wait_visit_failure_toast_dismissed(ctx);
                    continue;
                }
                return true;
            }
            return false;
        };

        if (!already_on_friend_planet && detail::open_phone_menu(ctx) && !ctx.should_stop()) {
            const Rect menu_roi = detail::map_720(*ctx.mapper, 60.0, 80.0, 560.0, 580.0);
            if (auto mc = ctx.frames->capture(); mc.ok() && !mc.value.empty()) {
                Point ept = detail::map_pt_720(*ctx.mapper, 412.0, 316.0);
                bool has_entry = has_phone_menu_visual_cue(mc.value.view(), *ctx.mapper);
                if (auto entry = detail::find_ocr_roi(ctx, mc.value.view(), menu_roi,
                                                      {"友呼", "好友", "星海", "拜访"});
                    entry.has_value()) {
                    ept = entry->box.center();
                    has_entry = true;
                }
                if (has_entry && ctx.touch->click(ept.x, ept.y)) {
                    // 等待「友呼」过渡动画渲染就绪（实机约 2.0~3.5s；单测瞬切则首帧即过）。
                    nav::sleep_interruptible(ctx, 1.0);
                    Image youhu_frame;
                    for (int poll = 0; poll < 6 && !ctx.should_stop(); ++poll) {
                        if (auto yc = ctx.frames->capture(); yc.ok() && !yc.value.empty()) {
                            youhu_frame = std::move(yc.value);
                            if (is_youhu_page(youhu_frame.view()) ||
                                detail::find_ocr_roi(ctx, youhu_frame.view(), full_roi,
                                                     {"星空码", "输入星空码", "离线", "小时前", "分钟前", "分前", "天前", "前在线"})
                                    .has_value()) {
                                break;
                            }
                        }
                        nav::sleep_interruptible(ctx, 0.65);
                    }

                    if (!cfg.visit_star_code.empty()) {
                        // 显式配置了拜访星空码时，文本输入不可用或失败必须直接中止，绝不转点陌生好友。
                        if (ctx.text_input == nullptr) {
                            detail::emit_warn(ctx, "深度脱卡已配置星空码但文本输入接口不可用，已中止");
                        } else if (!ctx.should_stop()) {
                            auto sc = youhu_frame.empty() ? ctx.frames->capture()
                                                          : Result<Image>::success(std::move(youhu_frame));
                            if (sc.ok() && !sc.value.empty()) {
                                if (auto code_btn = detail::find_ocr_roi(ctx, sc.value.view(), full_roi,
                                                                         {"星空码", "输入星空码", "搜索", "拜访"});
                                    code_btn.has_value()) {
                                    const Point cpt = code_btn->box.center();
                                    if (ctx.touch->click(cpt.x, cpt.y)) {
                                        ctx.clock->sleep_s(0.45);
                                        if (!ctx.should_stop() && ctx.text_input->input_text(cfg.visit_star_code)) {
                                            ctx.clock->sleep_s(0.45);
                                            if (auto vc = ctx.frames->capture(); vc.ok() && !vc.value.empty()) {
                                                if (auto go = detail::find_ocr_roi(ctx, vc.value.view(), full_roi,
                                                                                   {"前往", "拜访星球", "拜访", "确认", "确定"});
                                                    go.has_value()) {
                                                    const Point gpt = go->box.center();
                                                    if (!ctx.should_stop() && ctx.touch->click(gpt.x, gpt.y)) {
                                                        if (auto fm = probe_immediate_visit_failure(); fm.matched()) {
                                                            last_visit_failure = fm;
                                                            detail::emit_warn(ctx, "星空码拜访失败：" + fm.label);
                                                            emit_visit_failure_metric("star_code", fm);
                                                            (void)wait_visit_failure_toast_dismissed(ctx);
                                                        } else {
                                                            departed = true;
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    } else if (!ctx.should_stop()) {
                        // 实机标定路径：「友呼」默认在「星空过客」，需先切换至右侧「星空好友」页签 (384,46)。
                        const Rect tab_roi = detail::map_720(*ctx.mapper, 40.0, 10.0, 500.0, 90.0);
                        if (!youhu_frame.empty()) {
                            if (auto tab = detail::find_ocr_roi(ctx, youhu_frame.view(), tab_roi, {"星空好友"});
                                tab.has_value()) {
                                const Point tpt = tab->box.center();
                                if (ctx.touch->click(tpt.x, tpt.y)) {
                                    switched_friends_tab = true;
                                    nav::sleep_interruptible(ctx, 1.0);
                                }
                            } else if (has_youhu_tab_visual_cue(youhu_frame.view(), *ctx.mapper)) {
                                const Point tpt = detail::map_pt_720(*ctx.mapper, 384.0, 46.0);
                                if (ctx.touch->click(tpt.x, tpt.y)) {
                                    switched_friends_tab = true;
                                    nav::sleep_interruptible(ctx, 1.0);
                                }
                            }
                        }

                        auto fc = (switched_friends_tab || youhu_frame.empty())
                                      ? ctx.frames->capture()
                                      : Result<Image>::success(std::move(youhu_frame));
                        if (fc.ok() && !fc.value.empty() && !ctx.should_stop()) {
                            if (ensure_friends_tab_active(ctx, fc.value)) {
                                current_friend_rows = read_friend_list_rows(ctx, fc.value.view());
                                append_friend_candidates_from_frame(fc.value.view(), /*allow_fallback=*/true);
                                departed = try_next_friend_candidate();
                            }
                        }
                    }
                    if (!departed && last_visit_failure.matched()) {
                        close_residual_ui();
                        res.failure_reason_code = last_visit_failure.code;
                        res.failure_reason_label = last_visit_failure.label;
                        res.message = "深度脱卡拜访失败：" + last_visit_failure.label;
                        return res;
                    }
                }
            }
        }

        if (departed && !ctx.should_stop()) {
            // 等待进入好友星球：支持自动点击过场右上角「跳过」，并优先检测顶栏「回家」图标。
            bool saw_top_home = false;
            std::optional<Point> top_home_pt;
            while (departed && !ctx.should_stop()) {
                saw_top_home = false;
                top_home_pt.reset();
                int skip_clicks = 0;
                int main_world_no_top_home_streak = 0;
                bool retry_next_friend = false;
                const double wait_friend_start = ctx.clock->now_s();
                if (!already_on_friend_planet) {
                    nav::sleep_interruptible(ctx, 4.0);
                }
                while (!ctx.should_stop() && (ctx.clock->now_s() - wait_friend_start) < 55.0) {
                    if (auto fc = ctx.frames->capture(); fc.ok() && !fc.value.empty()) {
                        const ImageView fv = fc.value.view();
                        if (auto hpt = find_top_home_button(fv); hpt.has_value()) {
                            saw_top_home = true;
                            top_home_pt = hpt;
                            break;
                        }
                        const bool in_youhu = is_youhu_page(fv);
                        const bool hud_ready = !in_youhu &&
                                               (detail::is_main_world_hud(ctx, fv) ||
                                                has_main_world_corner_icons_visual(fv, *ctx.mapper));
                        if (in_youhu || !hud_ready) {
                            if (auto fm = detect_visit_failure_toast(ctx, fv); fm.matched()) {
                                last_visit_failure = fm;
                                emit_visit_failure_metric(
                                    cfg.visit_star_code.empty() ? "friend_list" : "star_code", fm);
                                if (cfg.visit_star_code.empty() &&
                                    total_friend_attempts < kMaxFriendVisitAttempts &&
                                    !ctx.should_stop()) {
                                    detail::emit_warn(
                                        ctx,
                                        "拜访等待期间识别到失败提示（" + fm.label +
                                            "），等待提示消失后尝试下一位可见好友");
                                    (void)wait_visit_failure_toast_dismissed(ctx);
                                    departed = try_next_friend_candidate();
                                    if (departed) {
                                        retry_next_friend = true;
                                        break;
                                    }
                                    close_residual_ui();
                                    res.failure_reason_code = last_visit_failure.code;
                                    res.failure_reason_label = last_visit_failure.label;
                                    res.message = "深度脱卡拜访失败：" + last_visit_failure.label;
                                    return res;
                                }
                                detail::emit_warn(ctx, "拜访等待期间识别到失败提示：" + fm.label);
                                (void)wait_visit_failure_toast_dismissed(ctx);
                                close_residual_ui();
                                res.failure_reason_code = fm.code;
                                res.failure_reason_label = fm.label;
                                res.message = "深度脱卡拜访失败：" + fm.label;
                                return res;
                            }
                        }
                        // 仅在已离开「友呼」页签且非主世界 HUD 时点击过场「跳过」，防止误点友呼右上关闭 X。
                        if (!in_youhu && !hud_ready && skip_clicks < 3) {
                            if (auto skip_pt = find_corner_skip_button(ctx, fv); skip_pt.has_value()) {
                                (void)ctx.touch->click(skip_pt->x, skip_pt->y);
                                ++skip_clicks;
                                main_world_no_top_home_streak = 0;
                                nav::sleep_interruptible(ctx, 1.5);
                                continue;
                            }
                        }
                        // 仅在已确认进入主世界 HUD 且连续 3 帧无顶栏「回家」时，才切换旧 UI 手机菜单兜底；
                        // 黑屏/加载画面期间绝不早退，避免长加载提前跳出导致滞留好友星球。
                        if (hud_ready) {
                            ++main_world_no_top_home_streak;
                            if (main_world_no_top_home_streak >= 3) {
                                break;
                            }
                        } else {
                            main_world_no_top_home_streak = 0;
                        }
                    }
                    nav::sleep_interruptible(ctx, 1.2);
                }
                if (retry_next_friend) {
                    continue;
                }
                break;
            }

            bool return_home_clicked = false;
            auto confirm_home_modal = [&](bool allow_legacy_no_modal) -> bool {
                const Rect modal_ok_roi = detail::map_720(*ctx.mapper, 580.0, 380.0, 360.0, 140.0);
                const Rect full_roi = detail::map_720(*ctx.mapper, 60.0, 60.0, 1160.0, 620.0);
                for (int poll = 0; poll < 5 && !ctx.should_stop(); ++poll) {
                    ctx.clock->sleep_s(0.45);
                    if (auto cc = ctx.frames->capture(); cc.ok() && !cc.value.empty()) {
                        const ImageView cfv = cc.value.view();
                        if (auto ok_hit = detail::find_ocr_roi(ctx, cfv, modal_ok_roi, {"确认", "确定"});
                            ok_hit.has_value()) {
                            const Point cpt = ok_hit->box.center();
                            return !ctx.should_stop() && ctx.touch->click(cpt.x, cpt.y);
                        }
                        if (auto ok_hit = detail::find_ocr_roi(ctx, cfv, full_roi, {"确认", "确定"});
                            ok_hit.has_value()) {
                            const Point cpt = ok_hit->box.center();
                            return !ctx.should_stop() && ctx.touch->click(cpt.x, cpt.y);
                        }
                        if (is_text_input_modal_open(cfv, *ctx.mapper)) {
                            const Point cpt = detail::map_pt_720(*ctx.mapper, 768.0, 456.0);
                            return !ctx.should_stop() && ctx.touch->click(cpt.x, cpt.y);
                        }
                    }
                }
                return allow_legacy_no_modal && !ctx.should_stop();
            };

            bool top_home_click_sent = false;
            if (top_home_pt.has_value() && !ctx.should_stop()) {
                // 实机主路径：直接点击好友星球顶栏「回家」(728,48) -> 确认框「确认」(768,456)；
                // 若首击落在入场渐变动画未弹出确认框，自动重试最多 3 次，确保稳定触发返航。
                for (int attempt = 0; attempt < 3 && !return_home_clicked && !ctx.should_stop(); ++attempt) {
                    Point click_pt = *top_home_pt;
                    if (attempt > 0) {
                        auto rc = ctx.frames->capture();
                        if (!rc.ok() || rc.value.empty()) break;
                        const auto fresh_pt = find_top_home_button(rc.value.view());
                        if (!fresh_pt.has_value()) break;
                        click_pt = *fresh_pt;
                    }
                    if (!ctx.should_stop() && ctx.touch->click(click_pt.x, click_pt.y)) {
                        top_home_click_sent = true;
                        return_home_clicked = confirm_home_modal(/*allow_legacy_no_modal=*/false);
                    }
                    if (!return_home_clicked && attempt < 2) {
                        ctx.clock->sleep_s(0.60);
                    }
                }
            }
            // 已见过顶栏回家时，仅在新帧仍确认身处好友星球时改走手机菜单。
            // 顶栏消失或抓帧失败也可能是正在加载，不能盲点。
            bool can_try_legacy_home = !saw_top_home;
            if (!return_home_clicked && saw_top_home && !ctx.should_stop()) {
                if (auto rc = ctx.frames->capture(); rc.ok() && !rc.value.empty()) {
                    can_try_legacy_home = find_top_home_button(rc.value.view()).has_value();
                }
            }
            if (!return_home_clicked && can_try_legacy_home &&
                !ctx.should_stop() && detail::open_phone_menu(ctx) && !ctx.should_stop()) {
                // 兜底路径：通过手机菜单查找「回家 / 返回星球 / 我的星球 / 离开星球」。
                const Rect full_roi = detail::map_720(*ctx.mapper, 60.0, 60.0, 1160.0, 620.0);
                if (auto hc = ctx.frames->capture(); hc.ok() && !hc.value.empty()) {
                    if (auto home = detail::find_ocr_roi(ctx, hc.value.view(), full_roi,
                                                         {"回家", "返回星球", "我的星球", "离开星球"});
                        home.has_value()) {
                        const Point hpt = home->box.center();
                        if (!ctx.should_stop() && ctx.touch->click(hpt.x, hpt.y)) {
                            return_home_clicked = confirm_home_modal(/*allow_legacy_no_modal=*/true);
                        }
                    }
                }
            }

            // 等待返航加载并实证回到本岛码头（支持返航过场「跳过」，且顶栏「回家」彻底消失、非弹窗/菜单）。
            bool verified_top_home_gone = false;
            // 无弹窗直返也受同一套返航画面验证约束；点击回执只允许开始观察。
            const bool verify_direct_top_home = top_home_click_sent && !can_try_legacy_home;
            if ((return_home_clicked || verify_direct_top_home) && !ctx.should_stop()) {
                const double return_start = ctx.clock->now_s();
                int ret_skip_clicks = 0;
                nav::sleep_interruptible(ctx, 7.0);
                if (saw_top_home) {
                    int home_gone_streak = 0;
                    while (!ctx.should_stop() && (ctx.clock->now_s() - return_start) < 55.0) {
                        if (auto rc = ctx.frames->capture(); rc.ok() && !rc.value.empty()) {
                            const ImageView rfv = rc.value.view();
                            const bool still_has_home = find_top_home_button(rfv).has_value();
                            const bool hud_ready = detail::is_main_world_hud(ctx, rfv) ||
                                                   has_main_world_corner_icons_visual(rfv, *ctx.mapper);
                            if (!hud_ready && !still_has_home && ret_skip_clicks < 2) {
                                if (auto skip_pt = find_corner_skip_button(ctx, rfv); skip_pt.has_value()) {
                                    (void)ctx.touch->click(skip_pt->x, skip_pt->y);
                                    ++ret_skip_clicks;
                                    home_gone_streak = 0;
                                    nav::sleep_interruptible(ctx, 1.5);
                                    continue;
                                }
                            }
                            if (!still_has_home && hud_ready && !is_text_input_modal_open(rfv, *ctx.mapper)) {
                                ++home_gone_streak;
                                if (home_gone_streak >= 2) {
                                    verified_top_home_gone = true;
                                    break;
                                }
                            } else {
                                home_gone_streak = 0;
                            }
                        } else {
                            home_gone_streak = 0;
                        }
                        nav::sleep_interruptible(ctx, 1.0);
                    }
                }
            }

            close_residual_ui();
            bool verified_back_home = false;
            if ((return_home_clicked || verified_top_home_gone) && !ctx.should_stop()) {
                // 硬防线：只要仍检测到好友星球顶栏「回家」图标，严禁假报已返回本岛！
                bool still_on_friend_planet = false;
                if (auto chk = ctx.frames->capture(); chk.ok() && !chk.value.empty()) {
                    still_on_friend_planet = find_top_home_button(chk.value.view()).has_value();
                }
                if (!still_on_friend_planet) {
                    if (saw_top_home) {
                        // 顶栏「回家」路径必须硬性实证顶栏「回家」消失且恢复本岛主世界 HUD，
                        // 严禁在超时（卡黑屏加载或确认弹窗）时回落 verify_visual_displacement() 假报成功。
                        if (verified_top_home_gone) {
                            if (has_nav) {
                                (void)nav->maybe_reprobe(ctx, /*stalled=*/true, /*target_missing=*/false, /*force=*/true);
                            }
                            verified_back_home = true;
                        }
                    } else if (has_nav) {
                        verified_back_home =
                            nav->maybe_reprobe(ctx, /*stalled=*/true, /*target_missing=*/false, /*force=*/true);
                    } else {
                        verified_back_home = verify_visual_displacement();
                    }
                }
            }

            if (verified_back_home && !ctx.should_stop()) {
                if (stick != nullptr && cfg.exit_dock_to_coast) {
                    DockExitToCoastConfig dock_cfg{};
                    dock_cfg.align_camera_behind_spawn = true;
                    dock_cfg.force_turn_180_to_bridge = true;
                    const auto dock_res = navigate_out_of_dock_to_coast(ctx, *stick, dock_cfg);
                    res.exited_dock_to_coast = dock_res.reached_coast;
                }
                res.recovered = true;
                res.tier_used = 2;
                res.message = res.exited_dock_to_coast
                                  ? "深度脱卡完成（已实证拜访返航本岛、走出码头留足缓冲并抵达海岸线）"
                                  : "深度脱卡完成（已实证拜访并返航至原岛）";
                detail::emit_info(ctx, res.message);
                return res;
            }
            detail::emit_warn(ctx, "深度脱卡未能实证成功返航原岛，拒绝假报恢复以免滞留他人星球");
            res.message = "深度脱卡未能实证返航原岛";
            return res;
        }
        close_residual_ui();
        detail::emit_warn(ctx, "深度脱卡未找到可用星空码/好友拜访入口");
    }

    res.message = "深度脱卡未能生效";
    return res;
}

namespace {

std::string to_lower_trimmed(std::string_view sv) {
    std::size_t a = 0;
    std::size_t b = sv.size();
    while (a < b && std::isspace(static_cast<unsigned char>(sv[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(sv[b - 1]))) --b;
    std::string out;
    out.reserve(b - a);
    for (std::size_t i = a; i < b; ++i) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(sv[i]))));
    }
    return out;
}

bool parse_post_home_kind(std::string_view raw, PostHomeMoveKind& out) noexcept {
    const std::string key = to_lower_trimmed(raw);
    if (key == "forward" || key == "w") {
        out = PostHomeMoveKind::Forward;
        return true;
    }
    if (key == "backward" || key == "s") {
        out = PostHomeMoveKind::Backward;
        return true;
    }
    if (key == "left" || key == "a") {
        out = PostHomeMoveKind::Left;
        return true;
    }
    if (key == "right" || key == "d") {
        out = PostHomeMoveKind::Right;
        return true;
    }
    if (key == "angle") {
        out = PostHomeMoveKind::Angle;
        return true;
    }
    if (key == "wait") {
        out = PostHomeMoveKind::Wait;
        return true;
    }
    if (key == "off") {
        out = PostHomeMoveKind::Off;
        return true;
    }
    return false;
}

bool parse_strict_step_duration(const JsonValue& val, double max_s, double& out_dur) noexcept {
    constexpr double kMinDur = 0.01;
    const double cap = std::clamp(max_s, kMinDur, 30.0);
    double parsed = 0.0;
    if (val.is_number()) {
        parsed = val.as_double();
        if (!std::isfinite(parsed)) return false;
        // 校验最多两位小数（容忍 IEEE754 浮点舍入噪声）。
        const double scaled = parsed * 100.0;
        if (std::abs(scaled - std::round(scaled)) > 1e-4) return false;
    } else if (val.is_string()) {
        const std::string s = to_lower_trimmed(val.as_string());
        if (s.empty() || s.size() > 8u) return false;
        // 严格匹配 (?:0|[1-9][0-9]?)(?:[.][0-9]{1,2})?，拒绝 nan/inf/负数/三位小数/前导零。
        std::size_t pos = 0;
        if (s[pos] == '0') {
            ++pos;
            if (pos < s.size() && s[pos] != '.') return false;
        } else if (s[pos] >= '1' && s[pos] <= '9') {
            ++pos;
            if (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') ++pos;
            if (pos < s.size() && s[pos] != '.') return false;
        } else {
            return false;
        }
        if (pos < s.size()) {
            if (s[pos] != '.') return false;
            ++pos;
            const std::size_t frac_start = pos;
            while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') ++pos;
            const std::size_t frac_len = pos - frac_start;
            if (pos != s.size() || frac_len < 1u || frac_len > 2u) return false;
        }
        char* end_ptr = nullptr;
        parsed = std::strtod(s.c_str(), &end_ptr);
        if (end_ptr != s.c_str() + s.size() || !std::isfinite(parsed)) return false;
    } else {
        return false;
    }
    if (parsed < kMinDur - 1e-9 || parsed > cap + 1e-9) return false;
    out_dur = std::clamp(parsed, kMinDur, cap);
    return true;
}

bool parse_strict_angle(const JsonValue& val, double& out_deg) noexcept {
    double parsed = 0.0;
    if (val.is_number()) {
        parsed = val.as_double();
    } else if (val.is_string()) {
        const std::string s = to_lower_trimmed(val.as_string());
        if (s.empty()) return false;
        char* end_ptr = nullptr;
        parsed = std::strtod(s.c_str(), &end_ptr);
        if (end_ptr != s.c_str() + s.size()) return false;
    } else {
        return false;
    }
    if (!std::isfinite(parsed)) return false;
    out_deg = parsed;
    return true;
}

double post_home_step_stick_angle_rad(const PostHomeMovementStep& step) noexcept {
    switch (step.kind) {
        case PostHomeMoveKind::Forward:
            return -VirtualJoystick::kPi * 0.5;
        case PostHomeMoveKind::Right:
            return 0.0;
        case PostHomeMoveKind::Backward:
            return VirtualJoystick::kPi * 0.5;
        case PostHomeMoveKind::Left:
            return VirtualJoystick::kPi;
        case PostHomeMoveKind::Angle:
            return (-90.0 + step.angle_deg) * (VirtualJoystick::kPi / 180.0);
        case PostHomeMoveKind::Wait:
        case PostHomeMoveKind::Off:
            break;
    }
    return -VirtualJoystick::kPi * 0.5;
}

} // namespace

Result<std::vector<PostHomeMovementStep>> parse_post_home_movement_steps(
    std::string_view json_text,
    double max_step_duration_s) {
    const double cap = std::clamp(max_step_duration_s, 0.01, 30.0);
    const std::string trimmed = to_lower_trimmed(json_text);
    if (trimmed.empty()) {
        return Result<std::vector<PostHomeMovementStep>>::success({});
    }

    auto parsed = parse_json(json_text);
    if (!parsed.ok()) {
        return Result<std::vector<PostHomeMovementStep>>::failure("自定义回家移动步骤 JSON 解析失败：" + parsed.error);
    }

    const JsonValue* route_val = &parsed.value;
    JsonValue nested_route_storage;
    if (parsed.value.is_object()) {
        if (const auto* en = parsed.value.find("custom_movement")) {
            if (!en->is_bool()) {
                return Result<std::vector<PostHomeMovementStep>>::failure("custom_movement 必须为布尔值");
            }
            if (!en->as_bool()) {
                return Result<std::vector<PostHomeMovementStep>>::success({});
            }
        }
        const JsonValue* mv = parsed.value.find("movements");
        if (mv == nullptr) {
            return Result<std::vector<PostHomeMovementStep>>::success({});
        }
        if (mv->is_string()) {
            auto sub = parse_json(mv->as_string());
            if (!sub.ok() || !sub.value.is_array()) {
                return Result<std::vector<PostHomeMovementStep>>::failure("movements 字符串必须是合法 JSON 数组");
            }
            nested_route_storage = std::move(sub.value);
            route_val = &nested_route_storage;
        } else {
            route_val = mv;
        }
    }

    if (!route_val->is_array()) {
        return Result<std::vector<PostHomeMovementStep>>::failure("自定义回家移动步骤必须为 JSON 数组");
    }

    std::vector<PostHomeMovementStep> steps;
    const auto& arr = route_val->as_array();
    steps.reserve(arr.size());

    for (std::size_t idx = 0; idx < arr.size(); ++idx) {
        const JsonValue& item = arr[idx];
        const std::string tag = "第 " + std::to_string(idx + 1) + " 步";
        PostHomeMovementStep step{};

        if (item.is_array()) {
            const auto& tup = item.as_array();
            if (tup.size() < 2u || tup.size() > 4u || !tup[0].is_string()) {
                return Result<std::vector<PostHomeMovementStep>>::failure(tag + "二元组格式无效");
            }
            if (!parse_post_home_kind(tup[0].as_string(), step.kind)) {
                return Result<std::vector<PostHomeMovementStep>>::failure(tag + "方向无效");
            }
            if (step.kind == PostHomeMoveKind::Off) {
                continue;
            }
            if (!parse_strict_step_duration(tup[1], cap, step.duration_s)) {
                return Result<std::vector<PostHomeMovementStep>>::failure(
                    tag + "时长无效（需在 0.01~" + std::to_string(static_cast<int>(std::round(cap))) +
                    " 秒内且最多两位小数）");
            }
            if (step.kind == PostHomeMoveKind::Angle) {
                if (tup.size() < 3u || !parse_strict_angle(tup[2], step.angle_deg)) {
                    return Result<std::vector<PostHomeMovementStep>>::failure(tag + "缺少有效角度值");
                }
                if (tup.size() >= 4u) {
                    if (!tup[3].is_bool()) {
                        return Result<std::vector<PostHomeMovementStep>>::failure(tag + "sprint 必须为布尔值");
                    }
                    step.sprint = tup[3].as_bool();
                }
            } else if (tup.size() >= 3u) {
                if (!tup[2].is_bool()) {
                    return Result<std::vector<PostHomeMovementStep>>::failure(tag + "sprint 必须为布尔值");
                }
                step.sprint = (step.kind != PostHomeMoveKind::Wait) && tup[2].as_bool();
            }
            steps.push_back(step);
        } else if (item.is_object()) {
            const JsonValue* df = item.find("dir");
            if (df == nullptr || !df->is_string() || !parse_post_home_kind(df->as_string(), step.kind)) {
                return Result<std::vector<PostHomeMovementStep>>::failure(tag + "方向字段缺失或无效");
            }
            if (step.kind == PostHomeMoveKind::Off) {
                continue;
            }
            const JsonValue* tf = item.find("duration_s");
            if (tf == nullptr || !parse_strict_step_duration(*tf, cap, step.duration_s)) {
                return Result<std::vector<PostHomeMovementStep>>::failure(tag + "时长字段缺失或超出限制");
            }
            if (step.kind == PostHomeMoveKind::Angle) {
                const JsonValue* af = item.find("angle_deg");
                if (af == nullptr || !parse_strict_angle(*af, step.angle_deg)) {
                    return Result<std::vector<PostHomeMovementStep>>::failure(tag + "角度字段缺失或无效");
                }
            }
            if (const auto* sf = item.find("sprint")) {
                if (!sf->is_bool()) {
                    return Result<std::vector<PostHomeMovementStep>>::failure(tag + "sprint 字段必须为布尔值");
                }
                step.sprint = (step.kind != PostHomeMoveKind::Wait) && sf->as_bool();
            }
            steps.push_back(step);
        } else {
            return Result<std::vector<PostHomeMovementStep>>::failure(tag + "格式必须为数组或对象");
        }
    }

    return Result<std::vector<PostHomeMovementStep>>::success(std::move(steps));
}

PostHomeMovementResult execute_post_home_movements(TaskContext& ctx,
                                                   VirtualJoystick& stick,
                                                   const std::vector<PostHomeMovementStep>& steps,
                                                   double max_step_duration_s) {
    PostHomeMovementResult res{};
    const double cap = std::clamp(max_step_duration_s, 0.01, 30.0);

    bool has_active_step = false;
    for (const auto& s : steps) {
        if (s.kind != PostHomeMoveKind::Off) {
            has_active_step = true;
            break;
        }
    }
    if (!has_active_step) {
        res.ok = true;
        res.message = "无自定义回家步进，保持原落地点";
        return res;
    }

    if (!ctx.clock || ctx.should_stop()) {
        res.ok = false;
        res.message = ctx.should_stop() ? "任务已停止，未执行回家后自定义步进" : "缺少时钟依赖";
        return res;
    }

    MoveReleaseGuard release_guard(&stick, /*release_all_contacts=*/true);

    auto sleep_chunked = [&](double duration_s, double& out_slept) -> bool {
        out_slept = 0.0;
        const double t_start = ctx.clock->now_s();
        const double deadline = t_start + duration_s;
        while (!ctx.should_stop()) {
            const double rem = deadline - ctx.clock->now_s();
            if (rem <= 1e-4) break;
            ctx.clock->sleep_s(std::min(0.10, rem));
        }
        out_slept = std::max(0.0, ctx.clock->now_s() - t_start);
        return !ctx.should_stop();
    };

    for (const auto& step : steps) {
        if (step.kind == PostHomeMoveKind::Off) {
            continue;
        }
        if (ctx.should_stop()) {
            res.ok = false;
            res.message = "执行回家后自定义步进途中收到停止信号";
            return res;
        }
        if (!std::isfinite(step.duration_s) || step.duration_s < 0.01) {
            res.ok = false;
            res.message = "回家后自定义步进存在非法时长";
            return res;
        }
        const double dur = std::clamp(step.duration_s, 0.01, cap);

        if (step.kind == PostHomeMoveKind::Wait) {
            double slept = 0.0;
            if (!sleep_chunked(dur, slept)) {
                res.total_duration_s += slept;
                res.ok = false;
                res.message = "等待步骤途中收到停止信号";
                return res;
            }
            res.total_duration_s += dur;
            res.steps_executed += 1;
            continue;
        }

        if (step.kind == PostHomeMoveKind::Angle && !std::isfinite(step.angle_deg)) {
            res.ok = false;
            res.message = "角度步进包含非有限角度值";
            return res;
        }
        const double angle_rad = post_home_step_stick_angle_rad(step);

        if (stick.is_multitouch()) {
            // 多指模式：整段长步进保持单次持续按住左摇杆（可选长按冲刺钮），分片轮询停止信号，末端统一释放。
            if (!stick.push(angle_rad, 1.0)) {
                stick.release_all();
                res.ok = false;
                res.message = "左摇杆推杆失败，已中止回家后自定义步进";
                return res;
            }
            if (step.sprint && ctx.touch && ctx.mapper) {
                const Point sp = ctx.mapper->point("sprint_button");
                (void)ctx.touch->down(VirtualJoystick::kActionContact, sp.x, sp.y);
            }
            double slept = 0.0;
            const bool completed = sleep_chunked(dur, slept);
            stick.release_all();
            if (!completed) {
                res.total_duration_s += slept;
                res.ok = false;
                res.message = "移动步骤途中收到停止信号，已释放全部触点";
                return res;
            }
            res.total_duration_s += dur;
            res.steps_executed += 1;
        } else {
            // 无障碍单指模式：按 <=0.45s 短步推进并随时响应停止。
            if (step.sprint) {
                (void)stick.tap_slot("sprint_button", 0.04, false);
                if (ctx.should_stop()) {
                    res.ok = false;
                    res.message = "疾跑触发后收到停止信号";
                    return res;
                }
            }
            double rem = dur;
            while (rem > 1e-4) {
                if (ctx.should_stop()) {
                    res.ok = false;
                    res.message = "移动步骤途中收到停止信号";
                    return res;
                }
                const double chunk = std::min(rem, 0.45);
                if (!stick.step_move(angle_rad, 1.0, chunk, /*release_after=*/true)) {
                    res.ok = false;
                    res.message = "单指步进执行失败";
                    return res;
                }
                res.total_duration_s += chunk;
                rem -= chunk;
            }
            res.steps_executed += 1;
        }
    }

    res.ok = !ctx.should_stop();
    res.message = res.ok ? "已完成回家后自定义步进" : "回家后自定义步进被中止";
    return res;
}

UnstuckResult try_unstuck_recovery_with_post_home_steps(
    TaskContext& ctx,
    VirtualJoystick* stick,
    nav::NavSession* nav,
    const nav::UnstuckConfig& cfg,
    nav::UnstuckState& state,
    const std::vector<PostHomeMovementStep>& post_home_steps) {
    UnstuckResult res = try_unstuck_recovery(ctx, stick, nav, cfg, state);
    if (post_home_steps.empty() || !res.recovered || stick == nullptr || ctx.should_stop()) {
        return res;
    }
    const auto move_res = execute_post_home_movements(ctx, *stick, post_home_steps);
    if (!move_res.ok) {
        res.recovered = false;
        res.message = "返航后自定义步进失败：" + move_res.message;
    } else if (move_res.steps_executed > 0) {
        res.message += "（已追加自定义步进 " + std::to_string(move_res.steps_executed) + " 步）";
    }
    return res;
}

} // namespace petit
