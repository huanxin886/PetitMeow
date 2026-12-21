#include "petit/task_custom_sequence.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/virtual_joystick.hpp"

namespace petit {

namespace {

constexpr double kSleepSliceS = 0.05;

std::string trim_whitespace(std::string_view sv) {
    std::size_t b = 0;
    std::size_t e = sv.size();
    while (b < e) {
        const unsigned char ch = static_cast<unsigned char>(sv[b]);
        if (std::isspace(ch) != 0) { ++b; continue; }
        if (b + 3 <= e && static_cast<unsigned char>(sv[b]) == 0xE3 &&
            static_cast<unsigned char>(sv[b + 1]) == 0x80 &&
            static_cast<unsigned char>(sv[b + 2]) == 0x80) { b += 3; continue; }
        break;
    }
    while (e > b) {
        const unsigned char ch = static_cast<unsigned char>(sv[e - 1]);
        if (std::isspace(ch) != 0) { --e; continue; }
        if (e >= b + 3 && static_cast<unsigned char>(sv[e - 3]) == 0xE3 &&
            static_cast<unsigned char>(sv[e - 2]) == 0x80 &&
            static_cast<unsigned char>(sv[e - 1]) == 0x80) { e -= 3; continue; }
        break;
    }
    return std::string(sv.substr(b, e - b));
}

std::string to_lower_ascii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    return out;
}

bool is_finite_double(double v) noexcept { return std::isfinite(v); }

int resolve_effective_display_id(const CustomSequenceConfig& cfg) noexcept {
    if (cfg.display_id >= 0) return cfg.display_id;
    if (const char* env = std::getenv("PETIT_DISPLAY_ID"); env != nullptr && env[0] != '\0') {
        char* end = nullptr;
        const long v = std::strtol(env, &end, 10);
        if (end != env && *end == '\0' && v >= 0 && v <= 100000) return static_cast<int>(v);
    }
    return -1;
}

bool env_requires_virtual_display() noexcept {
    if (const char* env = std::getenv("PETIT_REQUIRE_VIRTUAL_DISPLAY"); env != nullptr) {
        const std::string s = to_lower_ascii(trim_whitespace(env));
        return s == "1" || s == "true" || s == "yes";
    }
    return false;
}

bool sleep_cancellable(TaskContext& ctx, double duration_s) noexcept {
    if (duration_s <= 0.0) return !ctx.should_stop();
    const double start_s = ctx.clock ? ctx.clock->now_s() : 0.0;
    double remaining = duration_s;
    while (remaining > 1e-9) {
        if (ctx.should_stop()) return false;
        const double slice = std::min(remaining, kSleepSliceS);
        if (ctx.clock) {
            const double before_s = ctx.clock->now_s();
            ctx.clock->sleep_s(slice);
            const double after_s = ctx.clock->now_s();
            if (after_s <= before_s) {
                remaining -= slice;
            } else {
                remaining = duration_s - (after_s - start_s);
            }
        } else {
            remaining -= slice;
        }
    }
    return !ctx.should_stop();
}

} // namespace
CustomSequenceResult run_custom_sequence(TaskContext& ctx, const CustomSequenceConfig& cfg) {
    CustomSequenceResult result;
    const double start_s = ctx.clock ? ctx.clock->now_s() : 0.0;

    auto finish = [&](bool ok, CustomStepOutcome outcome, std::string msg) {
        result.ok = ok;
        result.final_outcome = outcome;
        result.elapsed_s = ctx.clock ? std::max(0.0, ctx.clock->now_s() - start_s) : 0.0;
        result.message = std::move(msg);
        return result;
    };

    // 1. 首次触控前做全序列强校验
    auto valid = validate_custom_sequence_config(cfg);
    if (!valid.ok()) {
        ctx.emit_log("自定义动作配置非法，已拒绝执行：" + valid.error);
        return finish(false, CustomStepOutcome::InvalidConfig, valid.error);
    }

    // 2. Display #0 硬隔离边界：严禁在虚拟屏模式下向主屏 (display_id == 0) 注入触控
    const bool require_vd = cfg.require_virtual_display || env_requires_virtual_display();
    const int eff_display_id = resolve_effective_display_id(cfg);
    if (require_vd && eff_display_id <= 0) {
        const std::string err = "Display guard rejected: virtual display required (display_id=" +
                                std::to_string(eff_display_id) + ")";
        ctx.emit_log(err);
        return finish(false, CustomStepOutcome::DisplayGuardRejected, err);
    }
    if (cfg.display_id == 0) {
        const std::string err = "Display guard rejected: Display #0 touch injection is forbidden";
        ctx.emit_log(err);
        return finish(false, CustomStepOutcome::DisplayGuardRejected, err);
    }

    if (!cfg.dry_run && (!ctx.touch || !ctx.mapper || !ctx.clock)) {
        return finish(false, CustomStepOutcome::InvalidConfig,
                      "TaskContext missing touch/mapper/clock");
    }

    // 仅在非 dry_run 且依赖完整时构造 VirtualJoystick（单一触控执行者，析构自动释放触点）
    std::optional<VirtualJoystick> stick_opt;
    if (!cfg.dry_run && ctx.touch && ctx.mapper && ctx.clock) {
        stick_opt.emplace(*ctx.touch, *ctx.mapper, *ctx.clock);
        stick_opt->set_external_stop_probe([&ctx]() { return ctx.should_stop(); });
    }

    auto release_move_if_held = [&](TouchReleaseReason reason) {
        if (stick_opt && stick_opt->is_move_held()) {
            stick_opt->release_move(reason);
        }
    };

    const std::size_t begin_idx =
        (cfg.single_step_index >= 0) ? static_cast<std::size_t>(cfg.single_step_index) : 0;
    const std::size_t end_idx =
        (cfg.single_step_index >= 0) ? (begin_idx + 1) : cfg.steps.size();

    for (std::size_t i = begin_idx; i < end_idx; ++i) {
        if (ctx.should_stop()) {
            release_move_if_held(TouchReleaseReason::UserStop);
            return finish(false, CustomStepOutcome::Stopped, "stopped by user");
        }

        const auto& step = cfg.steps[i];
        const double step_start_s = ctx.clock ? ctx.clock->now_s() : 0.0;
        CustomStepTrace trace;
        trace.step_id = step.id;
        trace.type = step.type;
        trace.requested_ms = (step.type == CustomStepType::OcrTap) ? step.timeout_ms : step.duration_ms;

        // ---- MOVE ----
        if (step.type == CustomStepType::Move) {
            if (cfg.dry_run) {
                trace.outcome = CustomStepOutcome::DryRunPreview;
                trace.detail = "dry-run move " +
                               std::string(common_move_direction_to_string(step.direction));
                result.traces.push_back(std::move(trace));
                ++result.steps_executed;
                continue;
            }

            CommonMovementStep common_step;
            common_step.direction = step.direction;
            common_step.duration_ms = step.duration_ms;
            common_step.angle_deg = step.angle_deg;
            common_step.sprint = step.sprint;
            const double angle_rad = common_movement_step_stick_angle_rad(common_step);

            CruiseControlOptions opts;
            opts.enforce_outer_ring = true;
            opts.sprint_requested = step.sprint;
            if (!stick_opt->drive_cruise(angle_rad, 1.0, opts)) {
                release_move_if_held(TouchReleaseReason::UserStop);
                trace.outcome = ctx.should_stop() ? CustomStepOutcome::Stopped
                                                  : CustomStepOutcome::TouchFailed;
                trace.detail = "drive_cruise failed";
                result.traces.push_back(std::move(trace));
                return finish(false, trace.outcome, "step '" + step.id + "' move failed");
            }

            // 可选疾跑请求：仅在当前未疾跑时点击一次 sprint 槽位
            if (step.sprint && ctx.frames != nullptr) {
                auto frame_res = ctx.frames->capture();
                if (frame_res.ok() && !frame_res.value.empty() &&
                    !detect_is_sprinting(frame_res.value.view(), *ctx.mapper)) {
                    stick_opt->tap_slot("sprint", 0.04, true);
                }
            }

            const double hold_start_s = ctx.clock->now_s();
            const bool completed = sleep_cancellable(ctx, static_cast<double>(step.duration_ms) / 1000.0);
            trace.actual_ms = static_cast<int>(
                std::llround(std::max(0.0, ctx.clock->now_s() - hold_start_s) * 1000.0));

            if (!completed) {
                release_move_if_held(TouchReleaseReason::UserStop);
                trace.outcome = CustomStepOutcome::Stopped;
                trace.detail = "move cancelled";
                result.traces.push_back(std::move(trace));
                return finish(false, CustomStepOutcome::Stopped, "step '" + step.id + "' cancelled");
            }

            // 若下一步不是连续 MOVE（或已到末尾），立即释放摇杆并确认移动已结束
            const bool next_is_move =
                (i + 1 < end_idx) && (cfg.steps[i + 1].type == CustomStepType::Move);
            if (!next_is_move) {
                release_move_if_held(TouchReleaseReason::NormalHold);
            }

            trace.outcome = CustomStepOutcome::Succeeded;
            ++result.moves_executed;
            ++result.steps_executed;
            result.traces.push_back(std::move(trace));
            continue;
        }

        // 开始 WAIT / TAP / OCR_TAP 前必须确认移动已释放
        release_move_if_held(TouchReleaseReason::Interact);

        // ---- WAIT ----
        if (step.type == CustomStepType::Wait) {
            if (cfg.dry_run) {
                trace.outcome = CustomStepOutcome::DryRunPreview;
                trace.detail = "dry-run wait";
                result.traces.push_back(std::move(trace));
                ++result.steps_executed;
                continue;
            }
            const bool completed = sleep_cancellable(ctx, static_cast<double>(step.duration_ms) / 1000.0);
            trace.actual_ms = static_cast<int>(
                std::llround(std::max(0.0, ctx.clock->now_s() - step_start_s) * 1000.0));
            if (!completed) {
                trace.outcome = CustomStepOutcome::Stopped;
                trace.detail = "wait cancelled";
                result.traces.push_back(std::move(trace));
                return finish(false, CustomStepOutcome::Stopped, "step '" + step.id + "' cancelled");
            }
            trace.outcome = CustomStepOutcome::Succeeded;
            ++result.steps_executed;
            result.traces.push_back(std::move(trace));
            continue;
        }

        // ---- TAP ----
        if (step.type == CustomStepType::Tap) {
            int frame_w = ctx.mapper ? ctx.mapper->frame_width() : 0;
            int frame_h = ctx.mapper ? ctx.mapper->frame_height() : 0;
            Rect safe = ctx.mapper ? ctx.mapper->safe_rect() : Rect{};

            if (ctx.frames != nullptr) {
                auto frame_res = ctx.frames->capture();
                if (!frame_res.ok() || frame_res.value.empty()) {
                    trace.outcome = CustomStepOutcome::CaptureFailed;
                    trace.detail = frame_res.error.empty() ? "empty frame" : frame_res.error;
                    result.traces.push_back(std::move(trace));
                    return finish(false, CustomStepOutcome::CaptureFailed,
                                  "step '" + step.id + "' capture failed");
                }
                if (frame_res.value.width() != frame_w || frame_res.value.height() != frame_h) {
                    trace.outcome = CustomStepOutcome::OutOfBounds;
                    trace.detail = "frame geometry mismatch with CoordMapper";
                    result.traces.push_back(std::move(trace));
                    return finish(false, CustomStepOutcome::OutOfBounds,
                                  "step '" + step.id + "' display geometry changed");
                }
            }

            const auto mapped = map_normalized_content_point(step.u, step.v, safe, frame_w, frame_h);
            if (!mapped.has_value()) {
                trace.outcome = CustomStepOutcome::OutOfBounds;
                trace.detail = "mapped tap point out of content bounds";
                result.traces.push_back(std::move(trace));
                return finish(false, CustomStepOutcome::OutOfBounds,
                              "step '" + step.id + "' tap out of bounds");
            }
            trace.mapped_point = *mapped;

            if (cfg.dry_run) {
                trace.outcome = CustomStepOutcome::DryRunPreview;
                trace.detail = "dry-run tap (" + std::to_string(mapped->x) + "," +
                               std::to_string(mapped->y) + ")";
                result.traces.push_back(std::move(trace));
                ++result.steps_executed;
                continue;
            }

            if (!stick_opt->tap_action(*mapped, 0.04, false)) {
                trace.outcome = ctx.should_stop() ? CustomStepOutcome::Stopped
                                                  : CustomStepOutcome::TouchFailed;
                trace.detail = "tap_action failed";
                result.traces.push_back(std::move(trace));
                return finish(false, trace.outcome, "step '" + step.id + "' tap failed");
            }

            trace.clicked = true;
            trace.outcome = CustomStepOutcome::Succeeded;
            trace.actual_ms = static_cast<int>(
                std::llround(std::max(0.0, ctx.clock->now_s() - step_start_s) * 1000.0));
            ++result.taps_sent;
            ++result.steps_executed;
            result.traces.push_back(std::move(trace));
            continue;
        }

        // ---- OCR_TAP ----
        if (step.type == CustomStepType::OcrTap) {
            if (ctx.ocr == nullptr) {
                trace.outcome = CustomStepOutcome::OcrUnavailable;
                trace.detail = "OCR provider unavailable";
                result.traces.push_back(std::move(trace));
                return finish(false, CustomStepOutcome::OcrUnavailable,
                              "step '" + step.id + "' OCR unavailable");
            }
            if (ctx.frames == nullptr || ctx.mapper == nullptr) {
                trace.outcome = CustomStepOutcome::CaptureFailed;
                trace.detail = "frame source or mapper unavailable";
                result.traces.push_back(std::move(trace));
                return finish(false, CustomStepOutcome::CaptureFailed,
                              "step '" + step.id + "' frame source unavailable");
            }

            const CustomNormalizedRoi norm_roi = step.roi.value_or(CustomNormalizedRoi{0.0, 0.0, 1.0, 1.0});
            const double deadline_s = step_start_s + static_cast<double>(step.timeout_ms) / 1000.0;
            const std::string target = trim_whitespace(step.text);

            bool step_done = false;
            while (!step_done) {
                if (ctx.should_stop()) {
                    trace.outcome = CustomStepOutcome::Stopped;
                    trace.detail = "ocr_tap cancelled";
                    result.traces.push_back(std::move(trace));
                    return finish(false, CustomStepOutcome::Stopped,
                                  "step '" + step.id + "' cancelled");
                }

                auto frame_res = ctx.frames->capture();
                if (!frame_res.ok() || frame_res.value.empty()) {
                    trace.outcome = CustomStepOutcome::CaptureFailed;
                    trace.detail = frame_res.error.empty() ? "empty frame" : frame_res.error;
                    result.traces.push_back(std::move(trace));
                    return finish(false, CustomStepOutcome::CaptureFailed,
                                  "step '" + step.id + "' capture failed");
                }

                const int fw = frame_res.value.width();
                const int fh = frame_res.value.height();
                if (fw != ctx.mapper->frame_width() || fh != ctx.mapper->frame_height()) {
                    trace.outcome = CustomStepOutcome::OutOfBounds;
                    trace.detail = "frame geometry mismatch during OCR";
                    result.traces.push_back(std::move(trace));
                    return finish(false, CustomStepOutcome::OutOfBounds,
                                  "step '" + step.id + "' display geometry changed");
                }

                const auto roi_px = map_normalized_content_roi(norm_roi, ctx.mapper->safe_rect(), fw, fh);
                if (!roi_px.has_value()) {
                    trace.outcome = CustomStepOutcome::OutOfBounds;
                    trace.detail = "OCR ROI out of bounds";
                    result.traces.push_back(std::move(trace));
                    return finish(false, CustomStepOutcome::OutOfBounds,
                                  "step '" + step.id + "' ROI out of bounds");
                }

                const auto hits = ctx.ocr->recognize(frame_res.value.view(), *roi_px);
                std::vector<OcrHit> matched;
                for (const auto& h : hits) {
                    if (!is_finite_double(h.score) || h.score < step.min_confidence) continue;
                    if (h.box.empty()) continue;
                    if (h.box.x < 0 || h.box.y < 0 ||
                        h.box.x + h.box.w > fw || h.box.y + h.box.h > fh) {
                        continue;
                    }
                    const Point center = h.box.center();
                    if (center.x < roi_px->x || center.x >= roi_px->x + roi_px->w ||
                        center.y < roi_px->y || center.y >= roi_px->y + roi_px->h) {
                        continue;
                    }
                    const std::string text_clean = trim_whitespace(h.text);
                    if (text_clean.empty()) continue;
                    const bool text_ok = (step.match_mode == CustomOcrMatchMode::Exact)
                                             ? (text_clean == target)
                                             : (text_clean.find(target) != std::string::npos);
                    if (text_ok) {
                        matched.push_back(h);
                    }
                }

                trace.match_count = static_cast<int>(matched.size());
                if (matched.size() == 1) {
                    const Point click_pt = matched.front().box.center();
                    trace.mapped_point = click_pt;
                    trace.actual_ms = static_cast<int>(
                        std::llround(std::max(0.0, ctx.clock->now_s() - step_start_s) * 1000.0));
                    if (cfg.dry_run) {
                        trace.outcome = CustomStepOutcome::DryRunPreview;
                        trace.detail = "dry-run ocr_tap unique match";
                        result.traces.push_back(std::move(trace));
                        ++result.steps_executed;
                        step_done = true;
                        break;
                    }
                    if (!stick_opt->tap_action(click_pt, 0.04, false)) {
                        trace.outcome = ctx.should_stop() ? CustomStepOutcome::Stopped
                                                          : CustomStepOutcome::TouchFailed;
                        trace.detail = "ocr_tap touch failed";
                        result.traces.push_back(std::move(trace));
                        return finish(false, trace.outcome,
                                      "step '" + step.id + "' ocr_tap touch failed");
                    }
                    trace.clicked = true;
                    trace.outcome = CustomStepOutcome::Succeeded;
                    ++result.taps_sent;
                    ++result.steps_executed;
                    result.traces.push_back(std::move(trace));
                    step_done = true;
                    break;
                }

                if (matched.size() > 1) {
                    // 多处可信命中：严禁猜测点击，零点击停止并提示缩小 ROI
                    trace.outcome = CustomStepOutcome::Ambiguous;
                    trace.actual_ms = static_cast<int>(
                        std::llround(std::max(0.0, ctx.clock->now_s() - step_start_s) * 1000.0));
                    trace.detail = "ambiguous OCR matches (" + std::to_string(matched.size()) +
                                   "), narrow ROI";
                    result.traces.push_back(std::move(trace));
                    return finish(false, CustomStepOutcome::Ambiguous,
                                  "step '" + step.id + "' ambiguous OCR matches");
                }

                // 未命中：检查是否超时（dry_run 只检一帧）
                const double now_s = ctx.clock ? ctx.clock->now_s() : deadline_s;
                if (cfg.dry_run || now_s + 1e-9 >= deadline_s) {
                    trace.actual_ms = static_cast<int>(
                        std::llround(std::max(0.0, now_s - step_start_s) * 1000.0));
                    if (step.on_miss == CustomOcrOnMiss::Skip) {
                        trace.outcome = CustomStepOutcome::SkippedTimeout;
                        trace.detail = "OCR target not found before timeout, skipped";
                        result.traces.push_back(std::move(trace));
                        ++result.ocr_skipped;
                        ++result.steps_executed;
                        step_done = true;
                        break;
                    }
                    trace.outcome = CustomStepOutcome::TimedOut;
                    trace.detail = "OCR target not found before timeout";
                    result.traces.push_back(std::move(trace));
                    return finish(false, CustomStepOutcome::TimedOut,
                                  "step '" + step.id + "' OCR timed out");
                }

                const double wait_s = std::min(cfg.ocr_poll_interval_s, deadline_s - now_s);
                if (!sleep_cancellable(ctx, wait_s)) {
                    trace.outcome = CustomStepOutcome::Stopped;
                    trace.detail = "ocr_tap cancelled during poll";
                    result.traces.push_back(std::move(trace));
                    return finish(false, CustomStepOutcome::Stopped,
                                  "step '" + step.id + "' cancelled");
                }
            }
        }
    }

    release_move_if_held(TouchReleaseReason::NormalHold);
    const std::string ok_msg = "executed " + std::to_string(result.steps_executed) +
                               " steps (moves=" + std::to_string(result.moves_executed) +
                               ", taps=" + std::to_string(result.taps_sent) +
                               ", skipped=" + std::to_string(result.ocr_skipped) + ")";
    return finish(true,
                  cfg.dry_run ? CustomStepOutcome::DryRunPreview : CustomStepOutcome::Succeeded,
                  ok_msg);
}

} // namespace petit
