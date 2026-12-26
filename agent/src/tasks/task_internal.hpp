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

#include "petit/common/input/touch_actions.hpp"
#include "petit/common/runtime/op_tracer.hpp"
#include "petit/common/runtime/telemetry.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/utf8.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/food_vision.hpp"
#include "petit/json_lite.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/lexicon/ui_lexicon.hpp"
#include "petit/perception/ocr/ocr_utils.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/runtime_shot.hpp"
#include "petit/services/dialogue_service.hpp"
#include "petit/services/guard_policy.hpp"
#include "petit/services/overlay_guard.hpp"
#include "petit/services/phone_menu.hpp"
#include "petit/tasks.hpp"
#include "explore/eat_diagnostics.hpp"
#include "lifecycle/reward_popup_guard.hpp"

namespace petit::detail {

inline void emit_level_log(TaskContext& ctx, common::LogLevel level, std::string_view msg) {
    ctx.emit_level_log(level, msg);
}

inline void emit_debug(TaskContext& ctx, std::string_view msg) {
    ctx.emit_level_log(common::LogLevel::Debug, msg);
}

inline void emit_info(TaskContext& ctx, std::string_view msg) {
    ctx.emit_level_log(common::LogLevel::Info, msg);
}

inline void emit_ok(TaskContext& ctx, std::string_view msg) {
    ctx.emit_level_log(common::LogLevel::Ok, msg);
}

inline void emit_warn(TaskContext& ctx, std::string_view msg) {
    ctx.emit_level_log(common::LogLevel::Warn, msg);
}

inline void emit_err(TaskContext& ctx, std::string_view msg) {
    ctx.emit_level_log(common::LogLevel::Error, msg);
}

// 运行期零开销门控调试日志宏：Release 与 Debug 构建均受 PETIT_LOG_LEVEL / runtime_log_level 动态控制，
// 关闭时短路跳过 msg_expr 求值与字符串构造；PETIT_IF_DEBUG 仍保留给极重调试状态块。
#define PETIT_DBG_LOG(ctx, msg_expr)                                          \
    do {                                                                      \
        if (::petit::common::is_debug_log_enabled()) {                        \
            ::petit::detail::emit_debug((ctx), (msg_expr));                   \
        }                                                                     \
    } while (false)

#ifdef PETIT_DEBUG_LOG
#define PETIT_IF_DEBUG(...) __VA_ARGS__
#else
#define PETIT_IF_DEBUG(...)
#endif

/**
 * 训练数据采集请求：agent 只发脱敏事件与判决依据，截帧、右下角 UID 遮黑与容量配额由 Kotlin 侧统一处理。
 *
 * 高频调用点应显式传入自有 RuntimeShotThrottle；严禁在此引入隐藏全局 static 节流器，
 * 避免多任务或离线 FakeClock 单测在同时间戳下跨用例误吞事件。
 */
inline void emit_shot(TaskContext& ctx,
                      std::string_view event,
                      std::string_view stage,
                      std::string_view tag,
                      const JsonValue* meta = nullptr,
                      RuntimeShotThrottle* throttle = nullptr) {
    if (!ctx.log) return;
    if (throttle != nullptr) {
        const double now_s = (ctx.clock != nullptr) ? ctx.clock->now_s() : 0.0;
        const std::string_view throttle_tag = tag.empty() ? stage : tag;
        if (!throttle->allow(event, throttle_tag, now_s)) {
            return;
        }
    }
    JsonValue obj = JsonValue::object();
    obj.set("event", std::string(event));
    obj.set("stage", std::string(stage));
    obj.set("tag", std::string(tag));
    if (meta != nullptr) obj.set("meta", *meta);
    JsonValue sanitized = common::sanitize_telemetry_json(obj);
    common::attach_trace_context_fields(sanitized);
    common::ProtocolEmitter([&ctx](std::string_view line) { ctx.emit_log(line); }).emit_shot(sanitized.dump());
}

// L3 TaskContext -> L2 ServiceContext 统一轻量桥接（供全部业务任务与兼容薄壳共享）。
inline services::ServiceContext make_service_context(TaskContext& ctx) {
    services::ServiceContext sctx{};
    if (ctx.frames != nullptr) {
        sctx.capture_frame = [&ctx]() { return ctx.frames->capture(); };
    }
    sctx.touch = ctx.touch;
    if (ctx.ocr != nullptr) {
        sctx.ocr.recognize_fn = [&ctx](const ImageView& frame, const Rect& roi) -> std::vector<OcrHit> {
            if (ctx.should_stop() || frame.empty() || roi.empty()) return {};
            return ctx.ocr->recognize(frame, roi.clamped(frame.width(), frame.height()));
        };
    }
    if (ctx.clock != nullptr) {
        sctx.clock = services::ServiceClock{
            [&ctx]() { return ctx.clock->now_s(); },
            [&ctx](double seconds) { ctx.clock->sleep_s(seconds); },
        };
    }
    sctx.mapper = ctx.mapper;
    sctx.resolver = ctx.resolver;
    sctx.dialogue = ctx.dialogue;
    sctx.food = ctx.food;
    if (ctx.vision != nullptr) {
        sctx.claim_vision = &ctx.vision->claim;
        sctx.yellow_catch = &ctx.vision->yellow_catch;
    }
    if (!ctx.debug_root.empty()) {
        sctx.debug_root = ctx.debug_root.string();
    }
    if (ctx.hud_probe != nullptr) {
        sctx.is_idle_hud = [&ctx](const ImageView& frame, const CoordMapper& mapper) {
            return ctx.hud_probe->is_idle_hud(frame, mapper);
        };
        sctx.is_rod_equipped = [&ctx](const ImageView& frame, const CoordMapper& mapper) {
            return ctx.hud_probe->is_rod_equipped(frame, mapper);
        };
    }
    sctx.is_stopping = [&ctx]() { return ctx.should_stop(); };
    sctx.request_stop = [&ctx]() { ctx.post_stop(); };
    if (ctx.log) {
        sctx.log = [&ctx](std::string_view msg) { ctx.emit_log(msg); };
    }
    return sctx;
}

inline std::vector<OcrHit> ocr_roi(TaskContext& ctx,
                                   const ImageView& frame,
                                   const Rect& roi,
                                   const OcrOptions& options) {
    if (ctx.ocr == nullptr || frame.empty() || roi.empty() || ctx.should_stop()) return {};
    // 若当前调用链已挂载同帧 ScopedFramePerception，优先复用单帧 ROI OCR 缓存避免重复识别。
    perception::FramePerception* scoped_fp =
        perception::onnx::ScopedFramePerception::matches_frame(frame)
            ? perception::onnx::ScopedFramePerception::current()
            : nullptr;
    if (scoped_fp != nullptr) {
        if (const auto* cached = scoped_fp->try_hit_ocr_roi_cache(roi, /*tolerance_px=*/0, options);
            cached != nullptr) {
            return *cached;
        }
    }
    const auto res = perception::ocr_roi(ctx.ocr, frame, roi, options);
    if (res.ok()) {
        if (scoped_fp != nullptr) {
            scoped_fp->record_external_ocr_roi_result(roi, res.value, options);
        }
        return res.value;
    }
    // 兼容既有离线小图单测（如 320x224 切片配合 1280x720 mapper）：钳位越界时沿用原 L3 透传契约。
    const Rect clamped = roi.clamped(frame.width(), frame.height());
    return clamped.empty() ? ctx.ocr->recognize(frame, clamped, options) : std::vector<OcrHit>{};
}

inline std::vector<OcrHit> ocr_roi(TaskContext& ctx, const ImageView& frame, const Rect& roi) {
    return ocr_roi(ctx, frame, roi, OcrOptions{});
}

inline std::optional<OcrHit> find_ocr_button_label(const std::vector<OcrHit>& hits,
                                                   std::initializer_list<std::string_view> keywords,
                                                   std::size_t max_extra_codepoints = 0) {
    return perception::find_ocr_button_label(hits, keywords, max_extra_codepoints);
}

inline std::optional<OcrHit> find_ocr_any(const std::vector<OcrHit>& hits,
                                          std::initializer_list<std::string_view> keywords,
                                          bool exact = false) {
    return perception::find_ocr_any(hits, keywords, exact);
}

inline std::optional<OcrHit> find_ocr_roi(TaskContext& ctx,
                                          const ImageView& frame,
                                          const Rect& roi,
                                          std::initializer_list<std::string_view> keywords,
                                          bool exact = false) {
    return perception::find_ocr_any(ocr_roi(ctx, frame, roi), keywords, exact);
}

inline Rect map_720(const CoordMapper& mapper, double x, double y, double w, double h) {
    return mapper.map_720(x, y, w, h);
}

inline Point map_pt_720(const CoordMapper& mapper, double x, double y) {
    return mapper.map_pt_720(x, y);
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

// 检查主世界左上角 HUD 是否已显示「正在寻找 <目标友邻>」（定义于 explore/resident_tracking.cpp）。
bool is_already_tracking_on_hud(TaskContext& ctx, const ImageView& fv, std::string_view target_name);

// 去除全部 ASCII 空白字符（委托 L0 common::compact_ascii_ws）。
inline std::string compact_ascii_ws(std::string_view sv) {
    return common::compact_ascii_ws(sv);
}

// 友邻名模糊匹配（双向异体字别名 + >=3 字纯中文名首尾 2 字残缺容错；定义于 explore/resident_tracking.cpp）。
bool matches_resident_name_fuzzy(std::string_view ocr_text, std::string_view target_name);

enum class DialogueSpeakerMatch {
    Match,
    Other,
    Unknown,
};

// 校验对话气泡名牌归属：空或无法辨识保持兼容 (Unknown)，仅明确识出非目标友邻时返回 Other。
DialogueSpeakerMatch classify_dialogue_speaker(const std::vector<OcrHit>& speaker_hits,
                                               std::string_view target_name);

inline bool click_hit_or(TaskContext& ctx, const std::optional<OcrHit>& hit, const Point& fallback) {
    if (!ctx.touch || ctx.should_stop()) return false;
    const std::optional<Point> pt =
        (hit.has_value() && !hit->box.empty()) ? std::optional<Point>(hit->box.center()) : std::nullopt;
    return common::click_hit_or(ctx.touch, pt, fallback);
}

// 委托 L0 common::hold_click_action（含虚拟屏同点 move 与 RAII 抬指守卫）。
inline bool hold_click_action(TaskContext& ctx, const Point& pt, double hold_s = 0.42) {
    return common::hold_click_action(
        ctx.touch,
        ctx.clock,
        pt.x,
        pt.y,
        hold_s,
        [&ctx]() { return ctx.should_stop(); });
}

inline bool is_phone_menu_open(TaskContext& ctx, const ImageView& frame) {
    if (!ctx.mapper || frame.empty()) return false;
    perception::FramePerception fp;
    fp.reset_for_frame(frame, 1);
    return services::PhoneMenuService::is_phone_menu_open(make_service_context(ctx), fp);
}

inline bool is_main_world_hud(TaskContext& ctx, const ImageView& frame) {
    if (!ctx.mapper || frame.empty()) return false;
    perception::FramePerception fp;
    fp.reset_for_frame(frame, 1);
    return services::PhoneMenuService::is_main_world_hud(make_service_context(ctx), fp);
}

inline bool wait_phone_render(TaskContext& ctx, double timeout_s = 3.0) {
    if (!ctx.frames || !ctx.clock || !ctx.mapper) return false;
    services::ServiceContext sctx = make_service_context(ctx);
    perception::FramePerception fp;
    return services::PhoneMenuService::wait_phone_render(sctx, fp, timeout_s);
}

inline bool open_phone_menu(TaskContext& ctx) {
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) return false;
    services::ServiceContext sctx = make_service_context(ctx);
    services::GuardPolicy policy = services::GuardPolicy::standard();
    policy.release_joystick_before_act = false;
    perception::FramePerception fp;
    return services::PhoneMenuService::open_phone_menu(sctx, fp, policy).ok;
}

inline bool close_phone_menu(TaskContext& ctx) {
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) return false;
    services::ServiceContext sctx = make_service_context(ctx);
    services::GuardPolicy policy = services::GuardPolicy::standard();
    policy.release_joystick_before_act = false;
    perception::FramePerception fp;
    return services::PhoneMenuService::close_phone_menu(sctx, fp, policy).ok;
}

// 关闭安全领奖/月卡/通行证免费领/教学/好友互动总结遮挡弹窗（薄委托 L2 OverlayGuard，同帧 ROI OCR 零重复）。
inline bool dismiss_blocking_overlay_if_safe(TaskContext& ctx,
                                             const ImageView& frame,
                                             std::string* out_kind = nullptr,
                                             bool* out_guard_tripped = nullptr) {
    if (!ctx.ocr || !ctx.mapper || !ctx.touch || !ctx.clock || frame.empty()) {
        return false;
    }
    services::ServiceContext sctx = make_service_context(ctx);
    services::GuardPolicy policy = services::GuardPolicy::standard();
    policy.release_joystick_before_act = false;
    perception::FramePerception fp;
    fp.reset_for_frame(frame, 1);

    services::OverlayEvalOptions opts{};
    opts.check_network_modal = false;
    opts.check_incoming_call = false;
    services::OverlayGuard guard{};
    const services::OverlayVerdict v = guard.evaluate_overlay(fp, sctx, policy, ctx.clock->now_s(), opts);
    if (!v.detected() || !v.safe_to_act) {
        return false;
    }

    auto legacy_kind = [](services::OverlayKind k) -> const char* {
        switch (k) {
        case services::OverlayKind::FriendSummary: return "friend_summary";
        case services::OverlayKind::GuideModal: return "guide_modal";
        case services::OverlayKind::BlankCloseOverlay: return "blank_close";
        case services::OverlayKind::MonthlyCardReward: return "monthly_card";
        case services::OverlayKind::BattlePassFreeClaim: return "battle_pass";
        default: return "reward_overlay";
        }
    };
    const char* kind_str = legacy_kind(v.kind);
    const services::OverlayHandleResult h = guard.handle_overlay(sctx, fp, v, policy);
    if (h.blocked_unsafe || (!h.cleared && !ctx.should_stop())) {
        if (out_guard_tripped != nullptr) {
            *out_guard_tripped = true;
        }
        return false;
    }
    if (!h.handled) {
        return false;
    }
    if (out_kind != nullptr) {
        *out_kind = kind_str;
    } else if (v.kind == services::OverlayKind::FriendSummary) {
        emit_info(ctx, "检测到「好友互动总结」弹窗遮挡画面，已点击关闭按钮 (" +
                           std::to_string(v.action_pt.x) + "," + std::to_string(v.action_pt.y) + ")");
    } else if (v.kind == services::OverlayKind::GuideModal) {
        emit_info(ctx, "检测到只读教学说明弹窗，已自动点击确认按钮 (" +
                           std::to_string(v.action_pt.x) + "," + std::to_string(v.action_pt.y) + ")");
    } else if (v.kind == services::OverlayKind::BlankCloseOverlay) {
        emit_info(ctx, "检测到「点击空白处关闭」安全遮挡提示，已点击关闭 (" +
                           std::to_string(v.action_pt.x) + "," + std::to_string(v.action_pt.y) + ")");
    } else if (v.kind == services::OverlayKind::MonthlyCardReward) {
        emit_info(ctx, "检测到「种星月卡 / 季卡」每日安全领奖弹窗，已点击左侧空白领取");
    } else if (v.kind == services::OverlayKind::BattlePassFreeClaim) {
        emit_info(ctx, "检测到通行证免费安全领奖弹窗，已点击安全领取");
    } else {
        emit_info(ctx, "检测到安全奖励遮挡弹窗，已点击左侧空白关闭");
    }
    return true;
}

inline bool dismiss_friend_summary_if_present(TaskContext& ctx,
                                              const ImageView& frame,
                                              double& last_check_t,
                                              double interval_s = 1.2) {
    if (!ctx.mapper || !ctx.touch || !ctx.clock || frame.empty()) return false;
    const double now = ctx.clock->now_s();
    if ((now - last_check_t) < interval_s) return false;
    last_check_t = now;
    if (!detect_friend_summary_popup(frame, *ctx.mapper).has_value()) return false;
    return dismiss_blocking_overlay_if_safe(ctx, frame);
}

inline bool dismiss_incoming_call_if_present(TaskContext& ctx,
                                             const ImageView& frame,
                                             double& last_check_t,
                                             double interval_s = 1.5) {
    if (!ctx.mapper || !ctx.touch || !ctx.clock || frame.empty()) return false;
    const double now = ctx.clock->now_s();
    if ((now - last_check_t) < interval_s) return false;
    last_check_t = now;
    services::ServiceContext sctx = make_service_context(ctx);
    services::GuardPolicy policy = services::GuardPolicy::standard();
    policy.release_joystick_before_act = false;
    services::OverlayEvalOptions opts{};
    opts.check_network_modal = false;
    opts.check_blocking_overlays = false;
    opts.check_friend_summary = false;
    opts.check_incoming_call = true;
    perception::FramePerception fp;
    fp.reset_for_frame(frame, 1);
    services::OverlayGuard guard{};
    const auto v = guard.evaluate_overlay(fp, sctx, policy, now, opts);
    if (v.kind != services::OverlayKind::IncomingCall) return false;
    const auto h = guard.handle_overlay(sctx, fp, v, policy);
    if (h.handled) {
        emit_info(ctx, "检测到右上角「友邻来电」浮窗，已自动点击红钮挂断 (" +
                           std::to_string(v.action_pt.x) + "," + std::to_string(v.action_pt.y) + ")");
    }
    return h.handled;
}

template <typename StillInSubappFn>
inline bool close_subapp_and_phone_to_world(TaskContext& ctx,
                                            StillInSubappFn&& still_in_subapp,
                                            bool close_phone_if_open = true,
                                            double close_x_threshold = 0.78,
                                            double wait_timeout_s = 2.0,
                                            bool assume_post_reward = false) {
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || ctx.should_stop()) return false;
    services::ServiceContext sctx = make_service_context(ctx);
    services::GuardPolicy policy = services::GuardPolicy::standard();
    policy.release_joystick_before_act = false;
    services::PhoneExitOptions opts{};
    opts.close_phone_if_open = close_phone_if_open;
    opts.close_x_threshold = close_x_threshold;
    opts.wait_timeout_s = wait_timeout_s;
    opts.assume_post_reward = assume_post_reward;
    services::OverlayGuard guard{};
    perception::FramePerception fp;
    return services::PhoneMenuService::close_subapp_and_phone_to_world(
               sctx, fp, guard, std::forward<StillInSubappFn>(still_in_subapp), policy, opts)
        .ok;
}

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

// 30Hz Deadline 定频休眠（委托 L0 common::sleep_until_deadline）。
inline void sleep_until_deadline(IClock* clock, double next_deadline_s) {
    common::sleep_until_deadline(clock, next_deadline_s);
}

// 持续性常驻任务连续截屏失败/空帧容错器：
// 单次偶发截屏失败或空帧时短退避重试，连续达到上限才判 CaptureFailed；任意有效帧立即清零计数。
enum class TransientCaptureAction { Ok, Retry, Abort };

struct TransientCaptureTracker {
    static constexpr int kDefaultMaxConsecutiveFailures = 3;
    static constexpr double kDefaultRetryBackoffS = 0.12;

    int max_consecutive_failures = kDefaultMaxConsecutiveFailures;
    double retry_backoff_s = kDefaultRetryBackoffS;
    int consecutive_failures = 0;

    void reset() noexcept { consecutive_failures = 0; }

    TransientCaptureAction on_failure(TaskContext& ctx,
                                      std::string_view raw_error,
                                      std::string& out_error) {
        out_error = raw_error.empty() ? std::string("截屏返回空帧") : std::string(raw_error);
        if (ctx.should_stop()) return TransientCaptureAction::Abort;
        ++consecutive_failures;
        if (consecutive_failures < max_consecutive_failures) {
            emit_warn(ctx, "偶发截屏失败/空帧（第 " + std::to_string(consecutive_failures) + "/" +
                               std::to_string(max_consecutive_failures) + " 次：" + out_error +
                               "），" + std::to_string(static_cast<int>(std::lround(retry_backoff_s * 1000.0))) +
                               "ms 后重试");
            if (ctx.clock != nullptr && retry_backoff_s > 0.0) {
                ctx.clock->sleep_s(retry_backoff_s);
            }
            return ctx.should_stop() ? TransientCaptureAction::Abort : TransientCaptureAction::Retry;
        }
        return TransientCaptureAction::Abort;
    }

    TransientCaptureAction capture(TaskContext& ctx, Result<Image>& out_cap, std::string& out_error) {
        out_cap = ctx.frames->capture();
        if (out_cap.ok() && !out_cap.value.empty()) {
            consecutive_failures = 0;
            return TransientCaptureAction::Ok;
        }
        return on_failure(ctx, out_cap.ok() ? std::string_view{} : std::string_view(out_cap.error), out_error);
    }
};

// 空闲边界检测右上角「络米足迹」橙色礼物角标并顺手领奖（纯触控适配移动端）。
struct HudFootprintsClaimState {
    double cooldown_until = -1e9;
    int attempts = 0;
    int total_claimed = 0;
    int total_claimed_perm = 0;
    int total_claimed_daily = 0;
    FootprintsScheduler scheduler{};
    bool scheduler_initialized = false;
    bool resume_realtime_after_order = false;
    bool order_deferred = false;
    StarOrderPatrolGate* star_order_gate = nullptr;
    std::function<double()> epoch_now_fn;

    void configure_scheduler(const FootprintsScheduleConfig& cfg, double start_mono_s) {
        scheduler.configure(cfg);
        scheduler.start_session(start_mono_s);
        scheduler_initialized = true;
        resume_realtime_after_order = false;
        order_deferred = false;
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

[[nodiscard]] bool is_hud_footprints_claim_due(const HudFootprintsClaimState& state,
                                               double mono_now_s,
                                               const WallLocalTime& local,
                                               FootprintsBoundaryKind boundary) noexcept;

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

// 开局检查左侧是否存在「备忘录任务追踪」，若有则打开手机 -> 备忘录 -> 取消追踪并退回主世界，防止遮挡左侧提示与视野。
bool maybe_untrack_left_memo(TaskContext& ctx, const ImageView& frame);

// ---- 通用结构化指标发射桥接（@@PETIT:METRIC@@） ----

inline double round_metric_1dp(double v) {
    if (!std::isfinite(v) || v <= 0.0) return 0.0;
    const double r = std::round(v * 10.0) / 10.0;
    return (r == 0.0) ? 0.0 : r;
}

inline void emit_metric_json(TaskContext& ctx, const JsonValue& obj) {
    if (!ctx.log) return;
    common::ProtocolEmitter([&ctx](std::string_view line) { ctx.emit_log(line); }).emit_metric_json(obj);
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

} // namespace petit::detail
