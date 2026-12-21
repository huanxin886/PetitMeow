#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/exploration_vision.hpp"
#include "petit/food_vision.hpp"
#include "petit/json_lite.hpp"
#include "petit/tasks.hpp"
#include "eat_diagnostics.hpp"
#include "reward_popup_guard.hpp"

namespace petit {
struct PierObstacleState;
struct CoastalSceneSegment;
class RhythmAudioRuntime;
struct RhythmChartLibrary;
struct SongCard;
} // namespace petit

namespace petit::detail {

// A pair of failures must describe the dock after each attempt, not before it.
class DockTrapFailureWindow {
public:
    bool record_failed_bypass(const PierObstacleState* post_failure, double observed_s);
    void reset() { last_failure_s_.reset(); }

private:
    std::optional<double> last_failure_s_;
};

// Strong positive land evidence, independent of the coastline model.
bool has_classic_startup_inland_evidence(const CoastalSceneSegment& classic_scene);

inline void emit_info(TaskContext& ctx, std::string_view msg) {
    ctx.emit_log(msg);
}

inline void emit_ok(TaskContext& ctx, std::string_view msg) {
    ctx.emit_log(std::string("[ok] ") + std::string(msg));
}

inline void emit_warn(TaskContext& ctx, std::string_view msg) {
    ctx.emit_log(std::string("[warn] ") + std::string(msg));
}

inline void emit_err(TaskContext& ctx, std::string_view msg) {
    ctx.emit_log(std::string("[err] ") + std::string(msg));
}

// 仅在 Debug 打包（PETIT_DEBUG_LOG=1）时编译进二进制的详细诊断日志宏；Release 打包在预处理阶段彻底剥离（零字符串/零分支开销）。
#ifdef PETIT_DEBUG_LOG
inline void emit_debug(TaskContext& ctx, std::string_view msg) {
    ctx.emit_log(std::string("[DBG] ") + std::string(msg));
}
#define PETIT_DBG_LOG(ctx, msg_expr) ::petit::detail::emit_debug((ctx), (msg_expr))
#define PETIT_IF_DEBUG(...) __VA_ARGS__
#else
#define PETIT_DBG_LOG(ctx, msg_expr) ((void)0)
#define PETIT_IF_DEBUG(...)
#endif

/**
 * 训练数据采集请求：agent 只发事件与判决依据，截帧与落盘在 Kotlin 侧
 *
 * 不在 C++ 里存图：本仓库只有 PNG 解码没有编码器；而且右下角 UID 遮黑、
 * 同事件节流、容量配额都在 Kotlin 侧统一做。同 event+tag 有节流窗口，
 * 重复发不会堆图，所以调用点不必自己判重。
 */
inline void emit_shot(TaskContext& ctx,
                      std::string_view event,
                      std::string_view stage,
                      std::string_view tag,
                      const JsonValue* meta = nullptr) {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("event", std::string(event));
    obj.set("stage", std::string(stage));
    obj.set("tag", std::string(tag));
    if (meta != nullptr) obj.set("meta", *meta);
    ctx.emit_log(std::string("@@PETIT:SHOT@@ ") + obj.dump());
}

inline const char* fishing_stop_reason_cn(FishingStopReason reason) {
    switch (reason) {
    case FishingStopReason::CompletedMaxCasts: return "已达目标次数";
    case FishingStopReason::CustomTargetCatchesReached: return "已达自定义钓获条数";
    case FishingStopReason::CustomDurationReached: return "已达自定义最长时长";
    case FishingStopReason::InvalidCustomStop: return "自定义停止条件未设置有效阈值";
    case FishingStopReason::Stopped: return "已手动停止";
    case FishingStopReason::BagFullOrToolBroken: return "背包已满或工具损坏";
    case FishingStopReason::OutOfStaminaNoFood: return "体力耗尽且无食物";
    case FishingStopReason::EatCircuitBroken: return "补食失败触发熔断";
    case FishingStopReason::RejectCastSpot: return "当前位置无法钓鱼";
    case FishingStopReason::CaptureFailed: return "截屏失败";
    case FishingStopReason::LoopLimitReached: return "达到安全循环上限";
    case FishingStopReason::NetworkFatal: return "网络断线重连失败";
    default: return "已结束";
    }
}

inline const char* eat_outcome_cn(EatOutcome outcome) {
    switch (outcome) {
    case EatOutcome::AteRestored: return "已补食恢复";
    case EatOutcome::NotNeeded: return "体力充足无需补食";
    case EatOutcome::OvereatDismissed: return "过饱弹窗已取消";
    case EatOutcome::NoFoodConfigured: return "快捷食物槽为空";
    case EatOutcome::CircuitBroken: return "连续补食未恢复触发熔断";
    case EatOutcome::Stopped: return "已手动停止";
    case EatOutcome::CaptureFailed: return "截屏失败";
    default: return "已结束";
    }
}

inline const char* dialogue_stop_reason_cn(DialogueStopReason reason) {
    switch (reason) {
    case DialogueStopReason::Completed: return "对话已结束";
    case DialogueStopReason::PausedOnChoice: return "遇到选项胶囊已暂停";
    case DialogueStopReason::MaxStepsReached: return "达到最大推进步数";
    case DialogueStopReason::Stopped: return "已手动停止";
    case DialogueStopReason::CaptureFailed: return "截屏失败";
    default: return "已结束";
    }
}

inline std::string join_codes_preview(const std::vector<std::string>& items, std::size_t max_show = 6) {
    if (items.empty()) return {};
    std::string out;
    const std::size_t n = std::min(items.size(), max_show);
    for (std::size_t i = 0; i < n; ++i) {
        if (i > 0) out += ", ";
        out += items[i];
    }
    if (items.size() > max_show) {
        out += " 等共" + std::to_string(items.size()) + "个";
    }
    return out;
}

inline std::vector<OcrHit> ocr_roi(TaskContext& ctx, const ImageView& frame, const Rect& roi) {
    if (ctx.ocr == nullptr || frame.empty() || roi.empty() || ctx.should_stop()) {
        return {};
    }
    return ctx.ocr->recognize(frame, roi.clamped(frame.width(), frame.height()));
}

inline std::size_t utf8_codepoint_count(std::string_view sv) {
    std::size_t count = 0;
    for (unsigned char c : sv) {
        if ((c & 0xC0u) != 0x80u) {
            ++count;
        }
    }
    return count;
}

inline std::string_view trim_ascii_ws(std::string_view sv) {
    while (!sv.empty() && static_cast<unsigned char>(sv.front()) <= 0x20u) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && static_cast<unsigned char>(sv.back()) <= 0x20u) {
        sv.remove_suffix(1);
    }
    return sv;
}

// 严格匹配按钮短标签：默认要求去首尾空白后与关键词完全一致；
// 即使显式放宽 max_extra_codepoints > 0，也严禁命中含句子标点的配置说明或日志长句，防止前台自点。
inline std::optional<OcrHit> find_ocr_button_label(const std::vector<OcrHit>& hits,
                                                   std::initializer_list<std::string_view> keywords,
                                                   std::size_t max_extra_codepoints = 0) {
    auto has_sentence_punct = [](std::string_view s) {
        static constexpr std::string_view kSentencePuncts[] = {
            "。", "，", "；", "：", "、", "？", "！", "（", "）", "「", "」", "【", "】",
            ".", ",", ";", ":", "?", "!", "(", ")", "[", "]",
        };
        for (const auto p : kSentencePuncts) {
            if (s.find(p) != std::string_view::npos) {
                return true;
            }
        }
        return false;
    };

    for (const auto kw : keywords) {
        if (kw.empty()) continue;
        for (const auto& h : hits) {
            if (trim_ascii_ws(h.text) == kw) {
                return h;
            }
        }
    }
    if (max_extra_codepoints == 0) {
        return std::nullopt;
    }
    for (const auto kw : keywords) {
        if (kw.empty()) continue;
        const std::size_t kw_cp = utf8_codepoint_count(kw);
        for (const auto& h : hits) {
            const std::string_view trimmed = trim_ascii_ws(h.text);
            if (trimmed.empty() || has_sentence_punct(trimmed)) continue;
            if (trimmed.find(kw) == std::string_view::npos) continue;
            if (utf8_codepoint_count(trimmed) <= kw_cp + max_extra_codepoints) {
                return h;
            }
        }
    }
    return std::nullopt;
}

inline std::optional<OcrHit> find_ocr_any(const std::vector<OcrHit>& hits,
                                          std::initializer_list<std::string_view> keywords,
                                          bool exact = false) {
    for (const auto kw : keywords) {
        for (const auto& h : hits) {
            if (exact ? (h.text == kw) : (h.text.find(kw) != std::string::npos)) {
                return h;
            }
        }
    }
    return std::nullopt;
}

inline std::optional<OcrHit> find_ocr_roi(TaskContext& ctx,
                                          const ImageView& frame,
                                          const Rect& roi,
                                          std::initializer_list<std::string_view> keywords,
                                          bool exact = false) {
    return find_ocr_any(ocr_roi(ctx, frame, roi), keywords, exact);
}

inline Rect map_720(const CoordMapper& mapper, double x, double y, double w, double h) {
    return mapper.map_roi({Anchor::TopLeft, x, y, w, h});
}

inline Point map_pt_720(const CoordMapper& mapper, double x, double y) {
    return mapper.map_point({Anchor::TopLeft, x, y});
}

// 说话人名牌 ROI：BottomCenter 锚定 + 16:10 竖向底边缩放，与 bubble_interior 同源适配 16:10 / 21:9。
inline Rect dialogue_speaker_roi(const CoordMapper& mapper) {
    const Rect base = mapper.map_roi({Anchor::BottomCenter, -310.0, -232.0, 250.0, 52.0});
    return CoordMapper::scale_bottom_anchored_roi(
        base,
        mapper.safe_rect().bottom(),
        mapper.frame_height(),
        mapper.vertical_scale(),
        /*pad_y=*/0);
}

// 检查主世界左上角 HUD 是否已显示「正在寻找 <目标友邻>」（定义于 task_patrol_pickup.cpp）。
bool is_already_tracking_on_hud(TaskContext& ctx, const ImageView& fv, std::string_view target_name);

inline bool click_hit_or(TaskContext& ctx, const std::optional<OcrHit>& hit, const Point& fallback) {
    if (!ctx.touch || ctx.should_stop()) return false;
    const Point pt = (hit.has_value() && !hit->box.empty()) ? hit->box.center() : fallback;
    return ctx.touch->click(pt.x, pt.y);
}

// 手机端赶海钳/捕虫网瞬点 (1136,546) 无法触发挥夹，需长按 ~0.42s 潜行蓄力再松手捕获；
// 保持期间分段轮询 should_stop()，退出前始终保证释放 up(0)；若按下失败、抬指失败或中途停控均返回 false。
inline bool hold_click_action(TaskContext& ctx, const Point& pt, double hold_s = 0.42) {
    if (!ctx.touch || !ctx.clock || ctx.should_stop()) return false;
    if (!ctx.touch->down(0, pt.x, pt.y)) return false;
    // 按下后补一次同点 move，让手势轨迹连续
    //
    // 虚拟屏（MaaFwVirtualDisplay）的 down/up 是两次独立注入，中间没有事件；
    // 部分引擎把这种序列当成“按下即抖一下就抬”而不触发长按（实测帧差恒为 0）。
    // 同点 move 对单点点击语义无影响，但能让长按被正确识别。
    (void)ctx.touch->move(0, pt.x, pt.y);
    const double dur = std::clamp(hold_s, 0.05, 1.5);
    const double deadline = ctx.clock->now_s() + dur;
    while (!ctx.should_stop()) {
        const double rem = deadline - ctx.clock->now_s();
        if (rem <= 1e-4) break;
        ctx.clock->sleep_s(std::min(0.05, rem));
    }
    const bool stopped_mid_hold = ctx.should_stop();
    const bool up_ok = ctx.touch->up(0);
    return up_ok && !stopped_mid_hold;
}

inline bool is_phone_menu_open(TaskContext& ctx, const ImageView& frame);

inline bool is_main_world_hud(TaskContext& ctx, const ImageView& frame) {
    if (!ctx.mapper || frame.empty()) return false;
    // 手机菜单展开时会遮挡主世界操作区，严禁把已展开手机面板当成干净主世界 HUD 放行。
    if (is_phone_menu_open(ctx, frame)) {
        return false;
    }
    if (ctx.hud_probe && ctx.hud_probe->is_idle_hud(frame, *ctx.mapper)) {
        return true;
    }
    const auto tr = ocr_roi(ctx, frame, ctx.mapper->roi("top_right_hud"));
    if (find_ocr_any(tr, {"活动中心", "星海唤舟", "星球建设", "星湾", "络米足迹", "背包", "街市导览", "沐雪季"})
            .has_value()) {
        return true;
    }
    return false;
}

inline bool is_phone_menu_open(TaskContext& ctx, const ImageView& frame) {
    if (!ctx.mapper || frame.empty()) return false;
    if (ctx.vision) {
        if (ctx.vision->claim.find_phone_mail(frame, *ctx.mapper, 0.78).has_value() ||
            ctx.vision->claim.find_phone_settings(frame, *ctx.mapper, 0.78).has_value()) {
            return true;
        }
    }
    const Rect apps_roi = ctx.mapper->roi("phone_apps");
    const auto apps = ocr_roi(ctx, frame, apps_roi);
    if (apps.empty()) return false;
    // 主世界左侧常驻追踪栏（"· 备忘录暂无追踪" + "[→] 查看备忘录"）在手机菜单真正打开时会被面板完全遮挡；
    // 而在 3D 主世界中，phone_apps (x=95..620) 左边界恰好把 "查看备忘录" 截断为 box.x≈95 的独立 "备忘录"，
    // 一旦误判为手机菜单已打开，点击 (83,71) 反而会把主世界左上手机钮点开并陷入无限开关循环。
    if (find_ocr_any(apps, {"暂无追踪", "查看备忘", "备忘录暂无"}, /*exact=*/false).has_value()) {
        return false;
    }
    const double sc = std::max(0.25, ctx.mapper->scale());
    const int left_clip_max_x = apps_roi.x + std::max(8, static_cast<int>(std::lround(18.0 * sc)));
    const int min_app_icon_x = apps_roi.x + std::max(12, static_cast<int>(std::lround(28.0 * sc)));
    std::vector<OcrHit> inner_apps;
    inner_apps.reserve(apps.size());
    for (const auto& h : apps) {
        if (h.box.x <= left_clip_max_x && h.text.find("备忘录") != std::string::npos) {
            return false;
        }
        if (h.box.x >= min_app_icon_x) {
            inner_apps.push_back(h);
        }
    }
    return find_ocr_any(
               inner_apps,
               {"奇物商城", "星海唤舟", "络米足迹", "万象收藏", "星订单", "小栖地", "活动中心", "穿搭", "友呼"},
               /*exact=*/false)
        .has_value();
}

// 等待手机面板内容渲染就绪（对齐上游 #367 3.0s 空白加载帧宽限窗口）：
// 面板弹出初期既非主世界 HUD 也未渲染手机图标，期间禁止重复点击手机钮以免把面板误关；
// 若已超过动画起手期仍持续停留在主世界 HUD，说明点击未生效，提前退出以便外层重试。
inline bool wait_phone_render(TaskContext& ctx, double timeout_s = 3.0) {
    if (!ctx.frames || !ctx.clock || !ctx.mapper) return false;
    const double start_t = ctx.clock->now_s();
    const double deadline = start_t + std::max(0.0, timeout_s);
    while (!ctx.should_stop() && ctx.clock->now_s() < deadline) {
        ctx.clock->sleep_s(0.25);
        if (ctx.should_stop()) return false;
        auto pc = ctx.frames->capture();
        if (!pc.ok()) continue;
        const ImageView fv = pc.value.view();
        if (is_phone_menu_open(ctx, fv)) return true;
        if ((ctx.clock->now_s() - start_t) >= 0.75 && is_main_world_hud(ctx, fv)) {
            return false;
        }
    }
    return false;
}

inline bool open_phone_menu(TaskContext& ctx) {
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) return false;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (ctx.should_stop()) return false;
        auto cap = ctx.frames->capture();
        if (!cap.ok()) return false;
        if (is_phone_menu_open(ctx, cap.value.view())) return true;
        const Point btn = ctx.mapper->point("phone_button");
        (void)ctx.touch->click(btn.x, btn.y);
        if (wait_phone_render(ctx, 3.0)) return true;
    }
    if (ctx.should_stop()) return false;
    auto final_cap = ctx.frames->capture();
    return final_cap.ok() && is_phone_menu_open(ctx, final_cap.value.view());
}

inline bool close_phone_menu(TaskContext& ctx) {
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) return false;
    const Point close_pt = map_pt_720(*ctx.mapper, 83.0, 71.0);
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (ctx.should_stop()) return false;
        auto cap = ctx.frames->capture();
        if (!cap.ok()) return false;
        if (!is_phone_menu_open(ctx, cap.value.view())) return true;
        (void)ctx.touch->click(close_pt.x, close_pt.y);
        for (int poll = 0; poll < 4; ++poll) {
            if (ctx.should_stop()) return false;
            ctx.clock->sleep_s(0.30);
            auto pc = ctx.frames->capture();
            if (pc.ok() && !is_phone_menu_open(ctx, pc.value.view())) return true;
        }
    }
    return false;
}

inline int dismiss_reward_popup(TaskContext& ctx, int max_taps = 4, bool assume_clicked = false) {
    const RewardPopupGuardResult res = assume_clicked
                                           ? guard_post_reward_click(ctx, max_taps, /*allow_back_fallback=*/true)
                                           : guard_dismiss_reward_popup(ctx, max_taps, /*allow_back_fallback=*/true);
    if (res.blocked_unsafe || res.limit_exceeded) {
        return -1;
    }
    return res.dismissed_clicks + res.back_fallbacks;
}

inline bool is_monthly_card_overlay_texts(const std::vector<std::string>& texts) {
    return is_daily_card_overlay_texts(texts);
}

// 关闭安全领奖/月卡/好友互动总结遮挡弹窗（命中付费/续费/充值/支付/消耗/前往/退出关键词时严禁自动点击）。
inline bool dismiss_blocking_overlay_if_safe(TaskContext& ctx,
                                             const ImageView& frame,
                                             std::string* out_kind = nullptr,
                                             bool* out_guard_tripped = nullptr) {
    if (!ctx.ocr || !ctx.mapper || !ctx.touch || !ctx.clock || frame.empty()) {
        return false;
    }
    auto collect_texts = [&](const Rect& roi) {
        std::vector<std::string> texts;
        const auto hits = ocr_roi(ctx, frame, roi);
        texts.reserve(hits.size());
        for (const auto& h : hits) {
            if (!h.text.empty()) {
                texts.push_back(h.text);
            }
        }
        return texts;
    };

    // 优先走零 OCR 极速预检的「好友互动总结」通道：仅在视觉命中时对标题区做单次轻 OCR 确认。
    if (const auto fhit = detect_friend_summary_popup(frame, *ctx.mapper); fhit.has_value()) {
        const auto title_texts = collect_texts(ctx.mapper->map_roi(kFriendSummaryTitleRoiSpec));
        if (!contains_any_keyword(title_texts, blocking_exit_forbid_keywords()) &&
            contains_any_keyword(title_texts, friend_summary_keywords())) {
            if (out_kind != nullptr) {
                *out_kind = "friend_summary";
            } else {
                emit_info(ctx, "检测到「好友互动总结」弹窗遮挡画面，已点击右上关闭按钮 (" +
                                   std::to_string(fhit->close_pt.x) + "," + std::to_string(fhit->close_pt.y) + ")");
            }
            (void)ctx.touch->click(fhit->close_pt.x, fhit->close_pt.y);
            ctx.clock->sleep_s(0.55);
            return true;
        }
    }

    const auto prompt_texts = collect_texts(ctx.mapper->roi("blocking_prompt"));
    const auto modal_texts = collect_texts(ctx.mapper->roi("blocking_modal"));
    std::vector<std::string> combined = prompt_texts;
    combined.insert(combined.end(), modal_texts.begin(), modal_texts.end());

    if (contains_any_keyword(combined, blocking_exit_forbid_keywords())) {
        return false;
    }
    if (contains_any_keyword(combined, friend_summary_keywords())) {
        const Point close_pt = locate_friend_summary_close_button(frame, *ctx.mapper)
                                   .value_or(ctx.mapper->map_point(kFriendSummaryClosePointSpec));
        if (out_kind != nullptr) {
            *out_kind = "friend_summary";
        } else {
            emit_info(ctx, "检测到「好友互动总结」弹窗遮挡画面，已点击关闭按钮 (" +
                               std::to_string(close_pt.x) + "," + std::to_string(close_pt.y) + ")");
        }
        (void)ctx.touch->click(close_pt.x, close_pt.y);
        ctx.clock->sleep_s(0.55);
        return true;
    }
    if (has_blocking_overlay_forbid_texts(combined)) {
        return false;
    }
    // 同步电脑端 MaaPetit #228：钓鱼途中弹出的只读新手教学卡片（如「什么是紧绷红线」+ 底部「学会了/知道了」单按钮）自动点击按钮关闭。
    {
        auto trim_btn = [](std::string_view sv) {
            while (!sv.empty() && static_cast<unsigned char>(sv.front()) <= 0x20u) {
                sv.remove_prefix(1);
            }
            while (!sv.empty() && static_cast<unsigned char>(sv.back()) <= 0x20u) {
                sv.remove_suffix(1);
            }
            return sv;
        };
        static const std::vector<std::string_view> kGuideContextKeywords = {
            "什么是", "紧绷红线", "教学", "指南", "小贴士", "说明",
        };
        const bool has_guide_ctx = contains_any_keyword(combined, kGuideContextKeywords);
        auto scan_guide_btn = [&](const Rect& roi) -> std::optional<Point> {
            for (const auto& h : ocr_roi(ctx, frame, roi)) {
                const std::string_view t = trim_btn(h.text);
                if (t == "学会了" || t == "知道了" || t == "我知道了" || t == "明白了" ||
                    (has_guide_ctx && t == "好的")) {
                    return h.box.center();
                }
            }
            return std::nullopt;
        };
        std::optional<Point> guide_pt = scan_guide_btn(ctx.mapper->roi("blocking_modal"));
        if (!guide_pt.has_value()) {
            guide_pt = scan_guide_btn(ctx.mapper->roi("blocking_prompt"));
        }
        if (guide_pt.has_value()) {
            if (out_kind != nullptr) {
                *out_kind = "guide_modal";
            } else {
                emit_info(ctx, "检测到只读教学说明弹窗，已自动点击确认按钮 (" +
                                   std::to_string(guide_pt->x) + "," + std::to_string(guide_pt->y) + ")");
            }
            (void)ctx.touch->click(guide_pt->x, guide_pt->y);
            ctx.clock->sleep_s(0.45);
            return true;
        }
    }
    // 对齐上游 #321：完整识别到「点击空白处关闭」且候选唯一时点击该提示位置关闭安全遮挡。
    const bool has_blank_close = contains_any_keyword(combined, {"点击空白处关闭"});
    const bool has_prompt = contains_any_keyword(prompt_texts, blocking_overlay_prompt_keywords());
    const bool has_title = contains_any_keyword(modal_texts, blocking_overlay_title_keywords());
    if (!has_prompt && !has_title && !has_blank_close) {
        return false;
    }

    const bool is_monthly = is_monthly_card_overlay_texts(combined);
    if (!is_monthly && !has_title && has_blank_close) {
        std::vector<OcrHit> blank_hits;
        for (const auto& h : ocr_roi(ctx, frame, ctx.mapper->roi("blocking_prompt"))) {
            if (h.text.find("点击空白处关闭") != std::string::npos) {
                blank_hits.push_back(h);
            }
        }
        if (blank_hits.empty()) {
            for (const auto& h : ocr_roi(ctx, frame, ctx.mapper->roi("blocking_modal"))) {
                if (h.text.find("点击空白处关闭") != std::string::npos) {
                    blank_hits.push_back(h);
                }
            }
        }
        if (blank_hits.size() != 1) {
            return false;
        }
        const Point close_pt = blank_hits.front().box.empty()
                                   ? ctx.mapper->point("blocking_dismiss")
                                   : blank_hits.front().box.center();
        if (out_kind != nullptr) {
            *out_kind = "blank_close";
        } else {
            emit_info(ctx, "检测到「点击空白处关闭」安全遮挡提示，已点击关闭 (" +
                               std::to_string(close_pt.x) + "," + std::to_string(close_pt.y) + ")");
        }
        (void)ctx.touch->click(close_pt.x, close_pt.y);
        ctx.clock->sleep_s(0.45);
        return true;
    }

    if (out_kind != nullptr) {
        *out_kind = is_monthly ? "monthly_card" : "reward_overlay";
    } else {
        emit_info(ctx, is_monthly
                           ? "检测到「种星月卡 / 季卡」每日安全领奖弹窗，已点击左侧空白领取"
                           : "检测到安全奖励遮挡弹窗，已点击左侧空白关闭");
    }
    const Point pt = reward_blank_point(*ctx.mapper);
    (void)ctx.touch->click(pt.x, pt.y);
    ctx.clock->sleep_s(0.45);
    if (ctx.frames) {
        const auto gd = guard_post_reward_click(ctx, /*max_taps=*/3, /*allow_back_fallback=*/true);
        if (gd.blocked_unsafe || gd.limit_exceeded) {
            if (out_guard_tripped != nullptr) {
                *out_guard_tripped = true;
            }
            return false;
        }
    }
    return true;
}

// 节流零 OCR 预检「好友互动总结」弹窗并在标题 OCR 确认后自动关闭（常规帧零 OCR 开销）。
inline bool dismiss_friend_summary_if_present(TaskContext& ctx,
                                              const ImageView& frame,
                                              double& last_check_t,
                                              double interval_s = 1.2) {
    if (!ctx.mapper || !ctx.touch || !ctx.clock || frame.empty()) {
        return false;
    }
    const double now = ctx.clock->now_s();
    if ((now - last_check_t) < interval_s) {
        return false;
    }
    last_check_t = now;
    if (!detect_friend_summary_popup(frame, *ctx.mapper).has_value()) {
        return false;
    }
    return dismiss_blocking_overlay_if_safe(ctx, frame);
}

// 按 interval_s 节流检测右上角「友邻来电」胶囊并自动点击红色挂断钮。
// 多指后端在左手摇杆按住 contact 0 时走 contact 2 并发点击，避免中断移动。
inline bool dismiss_incoming_call_if_present(TaskContext& ctx,
                                             const ImageView& frame,
                                             double& last_check_t,
                                             double interval_s = 1.5) {
    if (!ctx.mapper || !ctx.touch || !ctx.clock || frame.empty()) {
        return false;
    }
    const double now = ctx.clock->now_s();
    if ((now - last_check_t) < interval_s) {
        return false;
    }
    last_check_t = now;
    const auto hit = detect_incoming_call_popup(frame, *ctx.mapper);
    if (!hit.has_value()) {
        return false;
    }
    const int contact = (ctx.touch->is_pressed(0) && ctx.touch->capability().max_contacts > 2) ? 2 : 0;
    if (!ctx.touch->click(hit->hangup.x, hit->hangup.y, contact)) {
        return false;
    }
    emit_info(ctx, "检测到右上角「友邻来电」浮窗，已自动点击红钮挂断 (" +
                       std::to_string(hit->hangup.x) + "," + std::to_string(hit->hangup.y) + ")");
    ctx.clock->sleep_s(0.25);
    return true;
}

inline void click_close_x_or_fallback(TaskContext& ctx, const ImageView& frame, double thr = 0.78) {
    if (!ctx.touch || !ctx.mapper) return;
    if (ctx.vision) {
        if (const auto pt = ctx.vision->claim.find_close_x(frame, *ctx.mapper, thr); pt.has_value()) {
            (void)ctx.touch->click(pt->x, pt->y);
            return;
        }
    }
    const Point fb = ctx.mapper->point("close_button");
    (void)ctx.touch->click(fb.x, fb.y);
}

// 关闭手机子 App（飞件箱/活动中心/万象收藏/设置等）并清理退回后展开的手机菜单，防止残留手机阻断后续一条龙任务：
// - 关子 App × 后轮询最长 wait_timeout_s（默认 2.0s），等待手机菜单淡入或直接回到主世界 HUD（修复 0.55s 过渡帧竞态）；
// - 检测到手机菜单打开时调用 close_phone_menu(ctx)；若为静态/无动画 mock 环境则有界退出不卡死单测。
template <typename StillInSubappFn>
inline bool close_subapp_and_phone_to_world(TaskContext& ctx,
                                            StillInSubappFn&& still_in_subapp,
                                            bool close_phone_if_open = true,
                                            double close_x_threshold = 0.78,
                                            double wait_timeout_s = 2.0,
                                            bool assume_post_reward = false) {
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || ctx.should_stop()) {
        return false;
    }
    auto cap = ctx.frames->capture();
    if (!cap.ok() || cap.value.empty()) return false;
    const ImageView first_fv = cap.value.view();
    if (is_main_world_hud(ctx, first_fv)) {
        return true;
    }
    if (is_phone_menu_open(ctx, first_fv)) {
        return close_phone_if_open ? close_phone_menu(ctx) : true;
    }
    bool closed_subapp = false;
    if (still_in_subapp(first_fv)) {
        click_close_x_or_fallback(ctx, first_fv, close_x_threshold);
        closed_subapp = true;
    } else {
        // 若子 App 页头被残留领奖弹窗（或刚执行过领奖后的残留「持有」物品详情）遮挡，先清弹窗再复核；
        // 守卫命中付费风险或超限未清掉时立即返回 false，防止在 close_phone_if_open=false 路径下误报已退出。
        const auto guard = assume_post_reward
                               ? guard_post_reward_click(ctx, /*max_taps=*/3, /*allow_back_fallback=*/true)
                               : guard_dismiss_reward_popup(ctx, /*max_taps=*/3, /*allow_back_fallback=*/true);
        if (!guard.cleared || guard.blocked_unsafe || guard.limit_exceeded) {
            return false;
        }
        if (guard.had_popup && !ctx.should_stop()) {
            auto after_guard = ctx.frames->capture();
            if (!after_guard.ok() || after_guard.value.empty()) {
                return false;
            }
            const ImageView afv = after_guard.value.view();
            if (is_main_world_hud(ctx, afv)) return true;
            if (is_phone_menu_open(ctx, afv)) {
                return close_phone_if_open ? close_phone_menu(ctx) : true;
            }
            if (still_in_subapp(afv)) {
                click_close_x_or_fallback(ctx, afv, close_x_threshold);
                closed_subapp = true;
            }
        }
        if (!closed_subapp && !close_phone_if_open) {
            return true;
        }
    }

    const double start_t = ctx.clock->now_s();
    const double deadline = start_t + std::clamp(wait_timeout_s, 0.25, 4.0);
    bool retried_close_x = false;
    while (!ctx.should_stop() && ctx.clock->now_s() < deadline) {
        ctx.clock->sleep_s(0.25);
        if (ctx.should_stop()) return false;
        auto pc = ctx.frames->capture();
        if (!pc.ok() || pc.value.empty()) return false;
        const ImageView fv = pc.value.view();
        if (is_phone_menu_open(ctx, fv)) {
            return close_phone_if_open ? close_phone_menu(ctx) : true;
        }
        if (is_main_world_hud(ctx, fv)) {
            return true;
        }
        if (closed_subapp && !retried_close_x && (ctx.clock->now_s() - start_t) >= 0.75 && still_in_subapp(fv)) {
            retried_close_x = true;
            click_close_x_or_fallback(ctx, fv, close_x_threshold);
        }
    }
    return false;
}

// 闭环浮标瞄准抛竿（供定点/海岸/河流/街市钓鱼复用）。
void ensure_rod_equipped(TaskContext& ctx, const ImageView& frame);
// 确保钓竿已收起（空手）。举竿时角色无法移动，巡海走路前必须先调用。
// 返回 true 表示已确认脱手。
bool stow_rod_if_equipped(TaskContext& ctx, const ImageView& frame);

// 零 OCR 极速预检屏幕中央是否弹出米白色教学说明卡片（供收线循环节流触发 #228「学会了/知道了」关闭，避免侧视角隐藏 HUD 误判）。
inline bool has_center_guide_modal_cue(const ImageView& frame, const CoordMapper& mapper) {
    if (frame.empty() || frame.channels() < 3) return false;
    const Rect r = mapper.roi("blocking_modal").clamped(frame.width(), frame.height());
    if (r.w < 80 || r.h < 60) return false;
    const int sx0 = r.x + r.w / 5;
    const int sx1 = r.right() - r.w / 5;
    const int sy0 = r.y + r.h / 5;
    const int sy1 = r.bottom() - r.h / 5;
    const int step_x = std::max(2, (sx1 - sx0) / 28);
    const int step_y = std::max(2, (sy1 - sy0) / 20);
    int total = 0;
    int cream = 0;
    for (int y = sy0; y < sy1; y += step_y) {
        const std::uint8_t* row = frame.row(y);
        for (int x = sx0; x < sx1; x += step_x) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(frame.channels());
            ++total;
            const int b = p[0], g = p[1], rv = p[2];
            if (rv >= 215 && g >= 208 && b >= 188 && (rv - b) <= 45 && std::abs(rv - g) <= 22) {
                ++cream;
            }
        }
    }
    return total > 0 && (static_cast<double>(cream) / static_cast<double>(total)) >= 0.45;
}

// 30Hz Deadline 定频休眠：扣除本轮截屏与视觉计算耗时，贴紧下一游戏渲染帧。
inline void sleep_until_deadline(IClock* clock, double next_deadline_s) {
    if (!clock) return;
    const double rem = next_deadline_s - clock->now_s();
    if (rem > 1e-4) {
        clock->sleep_s(rem);
    }
}

// 扩展断线提示 ROI：并集原 center_toast 与 TopCenter(-400, 95, 800, 360)（720p 下 y=95..455），
// 兼容 16:10 平板（如小米平板 6 Max 1152x720）居中偏下横幅防底边裁切。
inline Rect line_snap_roi(const CoordMapper& mapper) {
    const Rect primary = mapper.roi("center_toast");
    const Rect ext = mapper.map_roi(RoiSpec{Anchor::TopCenter, -400.0, 95.0, 800.0, 360.0});
    if (primary.empty()) return ext;
    if (ext.empty()) return primary;
    const int x0 = std::min(primary.x, ext.x);
    const int y0 = std::min(primary.y, ext.y);
    const int x1 = std::max(primary.right(), ext.right());
    const int y1 = std::max(primary.bottom(), ext.bottom());
    return Rect{x0, y0, x1 - x0, y1 - y0}.clamped(mapper.frame_width(), mapper.frame_height());
}

// 直接在给定帧或扩展 center_toast 裁剪区核查中央「鱼线断了/鱼跑了/挣脱」提示，避免 sleep 期间提示淡出漏检（Issue #3 / #16）。
// 扩展 ROI 为原 center_toast 的严格超集，单帧仅执行 1 次 OCR，严禁空结果二次重扫。
inline bool is_line_snap_in_frame(TaskContext& ctx, const ImageView& fv) {
    if (!ctx.ocr || !ctx.mapper || fv.empty()) return false;
    const Rect expanded = line_snap_roi(*ctx.mapper);
    const bool is_cropped = (fv.width() < ctx.mapper->frame_width() || fv.height() < ctx.mapper->frame_height());
    const Rect scan_roi = is_cropped ? Rect{0, 0, fv.width(), fv.height()}
                                     : expanded.clamped(fv.width(), fv.height());
    std::vector<std::string> texts;
    for (const auto& h : ocr_roi(ctx, fv, scan_roi)) {
        if (!h.text.empty()) texts.push_back(h.text);
    }
    return is_line_snap_texts(texts);
}

// 批量扫描收竿过渡裁剪帧（pre_idle / idle_streak==1 / end_frame），任一帧命中扩展断线词即返回 true。
inline bool is_line_snap_in_frames(TaskContext& ctx, const std::vector<Image>& frames) {
    if (!ctx.ocr || !ctx.mapper || frames.empty()) return false;
    for (const auto& f : frames) {
        if (!f.empty() && is_line_snap_in_frame(ctx, f.view())) {
            return true;
        }
    }
    return false;
}

// 收线后未见真实渔获提示时，检查屏幕中央扩展区是否出现断线/脱钩提示。
inline bool is_line_snap_after_reel(TaskContext& ctx) {
    if (!ctx.frames || !ctx.ocr || !ctx.mapper) return false;
    auto cap = ctx.frames->capture();
    if (!cap.ok() || cap.value.empty()) return false;
    return is_line_snap_in_frame(ctx, cap.value.view());
}

// 左侧渔获提示暗底白字零 OCR 视觉打分（供 run_reel_loop 与 settle_reel_outcome 共享）。
double score_catch_toast_visual(const ImageView& fv, const CoordMapper& mapper);

// 统一收竿结算器（Issue #16）：收口全部 5+2 条钓鱼链路，废除空证默认上鱼（Opt-Out）与断线误记「未知渔获」。
enum class SettledReelOutcome {
    Caught,
    Escaped,
    Stopped,
};

struct SettleReelOptions {
    bool ocr_catch_name = true;
    bool radiant_screenshot = false;
    bool strict_pond_result = false;
    bool allow_visual_toast_fallback = false;
    bool dismiss_new_catch_dialogue = true;
    int max_dialogue_dismiss_clicks = 6;
    double dialogue_dismiss_sleep_s = 0.40;
    double max_post_wait_s = 1.20;
    double post_wait_poll_s = 0.15;
    double deadline_s = 1e18;
    std::function<bool()> can_continue;
};

struct SettleReelResult {
    SettledReelOutcome outcome = SettledReelOutcome::Escaped;
    bool is_new_catch = false;
    bool is_radiant = false;
    bool confirmed_by_line_snap_ocr = false;
    bool confirmed_by_visual_toast = false;
    std::optional<std::string> fish_name;
    Image radiant_live_frame;
};

SettleReelResult settle_reel_outcome(TaskContext& ctx,
                                     const ReelResult& rr,
                                     const SettleReelOptions& opts);

// 钓鱼空闲边界检测右上角「络米足迹」橙色礼物角标并顺手领奖（纯触控适配移动端）。
struct HudFootprintsClaimState {
    double cooldown_until = -1e9;
    int attempts = 0;
    int total_claimed = 0;
    int total_claimed_perm = 0;
    int total_claimed_daily = 0;
    FootprintsScheduler scheduler{};
    bool scheduler_initialized = false;

    void configure_scheduler(const FootprintsScheduleConfig& cfg, double start_mono_s) {
        scheduler.configure(cfg);
        scheduler.start_session(start_mono_s);
        scheduler_initialized = true;
    }
};

struct HudFootprintsClaimResult {
    bool triggered = false;
    bool opened = false;
    int claimed = 0;
    int claimed_perm = 0;
    int claimed_daily = 0;
    bool claim_unverified = false;
    bool returned_to_hud = true;
    std::string reason;
};

HudFootprintsClaimResult maybe_claim_hud_footprints(TaskContext& ctx,
                                                    const ImageView& frame,
                                                    HudFootprintsClaimState& state,
                                                    double after_claim_cooldown_s = 25.0,
                                                    double zero_claim_cooldown_s = 300.0,
                                                    double open_fail_cooldown_s = 180.0,
                                                    double settle_wait_s = 0.8);

HudFootprintsClaimResult maybe_claim_hud_footprints_scheduled(TaskContext& ctx,
                                                              const ImageView& frame,
                                                              HudFootprintsClaimState& state,
                                                              FootprintsBoundaryKind boundary,
                                                              const WallLocalTime* wall_override = nullptr);

// 开局检查左侧是否存在「备忘录任务追踪」，若有则打开手机 -> 备忘录 -> 取消追踪并退回主世界，防止遮挡左侧鱼获提示与视野。
bool maybe_untrack_left_memo(TaskContext& ctx, const ImageView& frame);

struct AimCastResult {
    bool cast_released = false;
    bool hit_fish = false;
    bool clamped = false;
    bool cancelled = false;
    bool competitor_aborted = false;
    Point final_bobber{};
};

bool two_frame_competitor_check(TaskContext& ctx,
                                const ImageView& frame1,
                                const ImageView& canal_small,
                                double interval_s,
                                std::optional<Point> self_bobber = std::nullopt);

AimCastResult aim_and_cast_reticle(TaskContext& ctx,
                                   Point target_xy,
                                   double fallback_hold_s,
                                   double timeout_s,
                                   bool strict_hit,
                                   bool cancel_down,
                                   OceanSide coast_side = OceanSide::None,
                                   bool guard_competitor = false,
                                   const ImageView& canal_mask_small = {});

// ---- 结构化钓鱼鱼获统计事件（@@PETIT:METRIC@@，供 Android FishingStatsStore 实时入账） ----

inline double round_metric_1dp(double v) {
    if (!std::isfinite(v) || v <= 0.0) return 0.0;
    const double r = std::round(v * 10.0) / 10.0;
    return (r == 0.0) ? 0.0 : r;
}

inline std::string make_fishing_session_id(std::string_view mode) {
    static std::atomic<std::uint64_t> g_seq{1};
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
    const auto seq = g_seq.fetch_add(1, std::memory_order_relaxed);
    return std::string(mode) + "_" + std::to_string(now_ms) + "_" + std::to_string(seq);
}

inline void emit_metric_json(TaskContext& ctx, const JsonValue& obj) {
    if (!ctx.log) return;
    ctx.emit_log(std::string("@@PETIT:METRIC@@ ") + obj.dump());
}

// 兑换码分账号哈希同步事件（仅携带单向 SHA-256 截断哈希键，严禁包含明文 UID）。
inline void emit_redeem_account_metric(TaskContext& ctx, std::string_view account_hash) {
    if (!ctx.log || account_hash.empty()) return;
    JsonValue obj = JsonValue::object();
    obj.set("task", "redeem_codes");
    obj.set("phase", "redeem_account");
    obj.set("account_hash", std::string(account_hash));
    emit_metric_json(ctx, obj);
}

inline void emit_redeem_outcome_metric(TaskContext& ctx,
                                       std::string_view account_hash,
                                       std::string_view code,
                                       std::string_view outcome) {
    if (!ctx.log || code.empty() || outcome.empty()) return;
    JsonValue obj = JsonValue::object();
    obj.set("task", "redeem_codes");
    obj.set("phase", "redeem_outcome");
    obj.set("account_hash", account_hash.empty() ? std::string("default") : std::string(account_hash));
    obj.set("code", std::string(code));
    obj.set("outcome", std::string(outcome));
    emit_metric_json(ctx, obj);
}

struct FishSessionStrategyMeta {
    std::string target_quality;  // "all" | "gold_priority" | "gold_only"
    std::string patrol_strategy; // "white_line" | "white_line_legacy" | "water_edge" | "inner_bank"
    std::string cast_strategy;   // "v034_classic" | "mobile_refined" | "center_recheck" | "flick_cast" | "v037_fast_precise" | "v040_adaptive" | "predictive_flick" | "adaptive_flick" | "independent_reticle"
    std::string line_model;      // "v4" | "v6" | "v7" | "cv" | "v4_fallback_v7" | "v6_fallback_v7"

    bool empty() const noexcept {
        return target_quality.empty() && patrol_strategy.empty() &&
               cast_strategy.empty() && line_model.empty();
    }
};

inline std::string cast_strategy_wire_name(CastStrategy strategy) {
    switch (strategy) {
    case CastStrategy::V034Classic:
        return "v034_classic";
    case CastStrategy::MobileRefined:
        return "mobile_refined";
    case CastStrategy::CenterRecheck:
        return "center_recheck";
    case CastStrategy::FlickCast:
        return "flick_cast";
    case CastStrategy::V037FastPrecise:
        return "predictive_flick";
    case CastStrategy::V040Adaptive:
        return "adaptive_flick";
    case CastStrategy::AdaptiveFlick:
        return "adaptive_flick_v2";
    case CastStrategy::IndependentReticle:
        return "independent_reticle";
    }
    return {};
}

inline std::string format_effective_line_model(std::string_view requested,
                                               std::string_view active,
                                               bool has_ai,
                                               bool fell_back) {
    if (!has_ai) {
        return "cv";
    }
    if (fell_back && !requested.empty() && !active.empty() && requested != active) {
        return std::string(requested) + "_fallback_" + std::string(active);
    }
    if (!active.empty()) {
        return std::string(active);
    }
    if (!requested.empty()) {
        return std::string(requested);
    }
    return "cv";
}

inline void attach_strategy_meta(JsonValue& obj, const FishSessionStrategyMeta& meta) {
    if (!meta.target_quality.empty()) {
        obj.set("target_quality", meta.target_quality);
    }
    if (!meta.patrol_strategy.empty()) {
        obj.set("patrol_strategy", meta.patrol_strategy);
    }
    if (!meta.cast_strategy.empty()) {
        obj.set("cast_strategy", meta.cast_strategy);
    }
    if (!meta.line_model.empty()) {
        obj.set("line_model", meta.line_model);
    }
}

inline void emit_fish_session_start(TaskContext& ctx,
                                    std::string_view task,
                                    std::string_view mode,
                                    std::string_view session_id,
                                    const FishSessionStrategyMeta* meta = nullptr) {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("task", std::string(task));
    obj.set("phase", "fish_session_start");
    obj.set("mode", std::string(mode));
    obj.set("session_id", std::string(session_id));
    if (meta != nullptr) {
        attach_strategy_meta(obj, *meta);
    }
    emit_metric_json(ctx, obj);
}

inline void emit_fish_session_meta(TaskContext& ctx,
                                   std::string_view task,
                                   std::string_view mode,
                                   std::string_view session_id,
                                   const FishSessionStrategyMeta& meta) {
    if (!ctx.log || meta.empty()) return;
    JsonValue obj = JsonValue::object();
    obj.set("task", std::string(task));
    obj.set("phase", "fish_session_meta");
    obj.set("mode", std::string(mode));
    obj.set("session_id", std::string(session_id));
    attach_strategy_meta(obj, meta);
    emit_metric_json(ctx, obj);
}

struct FishCatchMetric {
    std::string_view task;
    std::string_view mode;
    std::string_view session_id;
    std::string fish_name;
    bool is_radiant = false;
    bool is_new = false;
    bool is_gold_shadow = false;
    int casts = 0;
    int catches = 0;
    int red_events = 0;
    int eats = 0;
    int escaped = 0;
    int bite_timeouts = 0;
    int reel_timeouts = 0;
    int timeouts = 0;
    double duration_s = 0.0;
};

inline void emit_fish_catch(TaskContext& ctx, const FishCatchMetric& m) {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("task", std::string(m.task));
    obj.set("phase", "fish_catch");
    obj.set("mode", std::string(m.mode));
    obj.set("session_id", std::string(m.session_id));
    if (!m.session_id.empty() && m.catches > 0) {
        obj.set("capture_id", std::string(m.session_id) + "#" + std::to_string(m.catches));
    }
    obj.set("fish_name", m.fish_name);
    obj.set("is_radiant", m.is_radiant);
    obj.set("is_new", m.is_new);
    obj.set("is_gold_shadow", m.is_gold_shadow);
    obj.set("casts", m.casts);
    obj.set("catches", m.catches);
    obj.set("red_events", m.red_events);
    obj.set("eats", m.eats);
    obj.set("escaped", m.escaped);
    obj.set("bite_timeouts", m.bite_timeouts);
    obj.set("reel_timeouts", m.reel_timeouts);
    obj.set("timeouts", std::max(m.timeouts, m.bite_timeouts + m.reel_timeouts));
    obj.set("duration_s", round_metric_1dp(m.duration_s));
    emit_metric_json(ctx, obj);
}

/** #921/#960 确认钓获焕彩鱼时的即时推送指标（任务未中止时发出）。 */
inline void emit_radiant_catch_alert(TaskContext& ctx,
                                     std::string_view task,
                                     std::string_view mode,
                                     std::string_view fish_name,
                                     int cast_index) {
    if (!ctx.log || ctx.should_stop()) return;
    JsonValue obj = JsonValue::object();
    obj.set("task", std::string(task));
    obj.set("phase", "fishing_radiant_catch");
    obj.set("mode", std::string(mode));
    if (!fish_name.empty()) {
        obj.set("fish_name", std::string(fish_name));
    }
    obj.set("cast_index", std::max(0, cast_index));
    emit_metric_json(ctx, obj);
}

/** #950 砍树累计进度快照（任务内单调最新值，宿主绝不二次累加）。 */
inline void emit_woodcutting_progress(TaskContext& ctx,
                                      int count,
                                      std::string_view unit = "confirmed") {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("task", "PetitAutoWoodcutting");
    obj.set("phase", "woodcutting_progress");
    obj.set("count", std::max(0, count));
    obj.set("unit", unit.empty() ? std::string("confirmed") : std::string(unit));
    emit_metric_json(ctx, obj);
}

/**
 * #859 每任务 5 分钟（300 秒）连续无鱼获提醒追踪器。
 *
 * 独立于海岸无鱼获停止策略：
 * - 有效持续无鱼获时长达到阈值（默认 300s）时发出一次 `active=true`（携带当前 `cycle`）；
 * - 确认上鱼后重置计时，若此前处于激活态则递增 `cycle` 并发出 `active=false`；
 * - 支持同步外部暂停累计秒数（如访问/网络重连），避免暂停期误报。
 */
class NoCatchAlertTracker {
public:
    static constexpr double kDefaultThresholdS = 300.0;

    NoCatchAlertTracker(std::string task,
                        std::string mode,
                        double threshold_s = kDefaultThresholdS)
        : task_(std::move(task)),
          mode_(std::move(mode)),
          threshold_s_(threshold_s > 0.0 ? threshold_s : kDefaultThresholdS) {}

    void start(double now_s, double paused_total_s = 0.0) {
        started_ = true;
        active_ = false;
        cycle_ = 0;
        paused_total_s_ = std::max(0.0, paused_total_s);
        last_catch_effective_s_ = effective_time(now_s);
    }

    void sync_paused_total(double paused_total_s) {
        if (paused_total_s > paused_total_s_) {
            paused_total_s_ = paused_total_s;
        }
    }

    void tick(TaskContext& ctx, double now_s) {
        if (!started_ || active_ || ctx.should_stop()) return;
        const double elapsed_s = std::max(0.0, effective_time(now_s) - last_catch_effective_s_);
        if (elapsed_s < threshold_s_) return;
        active_ = true;
        emit_state(ctx, true, elapsed_s);
    }

    void on_catch(TaskContext& ctx, double now_s) {
        if (!started_) {
            start(now_s, paused_total_s_);
            return;
        }
        last_catch_effective_s_ = effective_time(now_s);
        if (active_) {
            active_ = false;
            ++cycle_;
            emit_state(ctx, false, 0.0);
        }
    }

    bool active() const { return active_; }
    int cycle() const { return cycle_; }

private:
    double effective_time(double now_s) const {
        return now_s - paused_total_s_;
    }

    void emit_state(TaskContext& ctx, bool active, double elapsed_s) const {
        if (!ctx.log) return;
        JsonValue obj = JsonValue::object();
        obj.set("task", task_);
        obj.set("phase", "fishing_no_catch_alert");
        obj.set("mode", mode_);
        obj.set("active", active);
        obj.set("cycle", cycle_);
        obj.set("elapsed_s", round_metric_1dp(elapsed_s));
        emit_metric_json(ctx, obj);
    }

    std::string task_;
    std::string mode_;
    double threshold_s_ = kDefaultThresholdS;
    bool started_ = false;
    bool active_ = false;
    int cycle_ = 0;
    double paused_total_s_ = 0.0;
    double last_catch_effective_s_ = 0.0;
};

/** 轻量单竿失败事件（脱钩/等咬超时/收线超时），供悬浮窗实时调试面板即时记录，不进入账本入账阶段。 */
inline void emit_fish_cast_result(TaskContext& ctx,
                                  std::string_view task,
                                  std::string_view mode,
                                  std::string_view session_id,
                                  std::string_view cast_result,
                                  int escaped,
                                  int bite_timeouts,
                                  int reel_timeouts) {
    if (!ctx.log || cast_result.empty()) return;
    JsonValue obj = JsonValue::object();
    obj.set("task", std::string(task));
    obj.set("phase", "cast_result");
    obj.set("mode", std::string(mode));
    if (!session_id.empty()) {
        obj.set("session_id", std::string(session_id));
    }
    obj.set("cast_result", std::string(cast_result));
    obj.set("escaped", escaped);
    obj.set("bite_timeouts", bite_timeouts);
    obj.set("reel_timeouts", reel_timeouts);
    obj.set("timeouts", bite_timeouts + reel_timeouts);
    emit_metric_json(ctx, obj);
}

struct FishSessionEndMetric {
    std::string_view task;
    std::string_view mode;
    std::string_view session_id;
    std::string_view status = "completed"; // "completed" | "stopped" | "interrupted"
    std::string_view interrupt_reason;     // 可选异常中断归因码，如 no_catch_timeout / coast_search_failed
    int casts = 0;
    int catches = 0;
    int radiant_catches = 0;
    int new_catches = 0;
    int red_events = 0;
    int eats = 0;
    int escaped = 0;
    int bite_timeouts = 0;
    int reel_timeouts = 0;
    int timeouts = 0;
    double duration_s = 0.0;
    FishSessionStrategyMeta strategy_meta{};
};

inline void emit_fish_session_end(TaskContext& ctx, const FishSessionEndMetric& m) {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("task", std::string(m.task));
    obj.set("phase", "fish_session_end");
    obj.set("mode", std::string(m.mode));
    obj.set("session_id", std::string(m.session_id));
    obj.set("status", std::string(m.status));
    if (!m.interrupt_reason.empty()) {
        obj.set("interrupt_reason", std::string(m.interrupt_reason));
    }
    obj.set("casts", m.casts);
    obj.set("catches", m.catches);
    obj.set("radiant_catches", m.radiant_catches);
    obj.set("new_catches", m.new_catches);
    obj.set("red_events", m.red_events);
    obj.set("eats", m.eats);
    obj.set("escaped", m.escaped);
    obj.set("bite_timeouts", m.bite_timeouts);
    obj.set("reel_timeouts", m.reel_timeouts);
    obj.set("timeouts", std::max(m.timeouts, m.bite_timeouts + m.reel_timeouts));
    obj.set("duration_s", round_metric_1dp(m.duration_s));
    if (!m.strategy_meta.empty()) {
        attach_strategy_meta(obj, m.strategy_meta);
    }
    emit_metric_json(ctx, obj);
}

inline std::string_view fishing_stop_reason_to_metric_status(FishingStopReason reason) {
    switch (reason) {
    case FishingStopReason::CompletedMaxCasts:
    case FishingStopReason::CustomTargetCatchesReached:
    case FishingStopReason::CustomDurationReached:
        return "completed";
    case FishingStopReason::Stopped:
        return "stopped";
    default:
        return "interrupted";
    }
}

// 单场钓鱼会话统计 RAII 守卫：构造即发 fish_session_start，正常退出可显式 finish(status)，
// 异常/早退栈展开时析构兜底补发 1 次 fish_session_end，确保时长与计数不丢。
// 调用方须在被 snapshot_fn 捕获的局部计数器之后声明本守卫，保证析构顺序安全。
class FishSessionMetricGuard {
public:
    FishSessionMetricGuard(TaskContext& ctx,
                           std::string task,
                           std::string mode,
                           double start_t,
                           std::function<FishSessionEndMetric()> snapshot_fn)
        : ctx_(ctx),
          task_(std::move(task)),
          mode_(std::move(mode)),
          session_id_(make_fishing_session_id(mode_)),
          start_t_(start_t),
          snapshot_fn_(std::move(snapshot_fn)) {
        emit_fish_session_start(ctx_, task_, mode_, session_id_);
    }

    FishSessionMetricGuard(const FishSessionMetricGuard&) = delete;
    FishSessionMetricGuard& operator=(const FishSessionMetricGuard&) = delete;

    ~FishSessionMetricGuard() {
        if (!emitted_) {
            finish(ctx_.should_stop() ? "stopped" : "interrupted");
        }
    }

    const std::string& session_id() const { return session_id_; }
    const std::string& task() const { return task_; }
    const std::string& mode() const { return mode_; }
    double start_t() const { return start_t_; }
    double elapsed_s() const {
        return ctx_.clock ? std::max(0.0, ctx_.clock->now_s() - start_t_) : 0.0;
    }

    void set_strategy_meta(FishSessionStrategyMeta meta) {
        strategy_meta_ = std::move(meta);
        if (!emitted_ && !strategy_meta_.empty()) {
            emit_fish_session_meta(ctx_, task_, mode_, session_id_, strategy_meta_);
        }
    }

    void finish(std::string_view status, std::string_view interrupt_reason = {}) {
        if (emitted_) return;
        emitted_ = true;
        FishSessionEndMetric m = snapshot_fn_ ? snapshot_fn_() : FishSessionEndMetric{};
        m.task = task_;
        m.mode = mode_;
        m.session_id = session_id_;
        m.status = status;
        if (!interrupt_reason.empty()) {
            m.interrupt_reason = interrupt_reason;
        }
        if (m.strategy_meta.empty() && !strategy_meta_.empty()) {
            m.strategy_meta = strategy_meta_;
        }
        m.duration_s = elapsed_s();
        emit_fish_session_end(ctx_, m);
    }

private:
    TaskContext& ctx_;
    std::string task_;
    std::string mode_;
    std::string session_id_;
    double start_t_ = 0.0;
    std::function<FishSessionEndMetric()> snapshot_fn_;
    FishSessionStrategyMeta strategy_meta_{};
    bool emitted_ = false;
};

// 节拍演奏单场会话结束原因：严格区分正常完成、未进入、手动停止与截屏失败，避免中途停止误计为整曲完成。
enum class RhythmSessionEnd {
    NotEntered,
    Completed,
    Stopped,
    CaptureFailed,
};

RhythmSessionEnd run_single_rhythm_session(TaskContext& ctx,
                                           double replay_bias_s,
                                           int& bars_replayed,
                                           int& notes_played,
                                           Image* out_last_frame = nullptr,
                                           RhythmAudioRuntime* audio_rt = nullptr,
                                           const SongCard* song_card = nullptr,
                                           double audio_replay_bias_s = -0.130,
                                           const RhythmChartLibrary* charts = nullptr,
                                           double capture_lag_s = RhythmDetector::kVisionCaptureLagS);

} // namespace petit::detail
