#include "woodcut_low_angle.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "../task_internal.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/common/math/angle.hpp"
#include "petit/common/vision/mask_ops.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/line_route.hpp"
#include "petit/nav/camera_control.hpp"
#include "petit/nav/woodcutting_vision.hpp"
#include "petit/network_recovery.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/onnx/chop_viewgen_ai.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/pitch_control.hpp"
#include "woodcut_hold.hpp"
#include "woodcut_session_ops.hpp"

namespace petit::nav {
namespace {

using Config = AutoWoodcuttingConfig;

enum class LowAngleHarvestOutcome {
    Done,
    Fatal,
};

class LowAngleWoodRun {
public:
    LowAngleWoodRun(TaskContext& c, const Config& config)
        : ctx(c),
          cfg(config),
          joy(*c.touch, *c.mapper, *c.clock),
          ops_(c, config, "低俯角砍树"),
          station_deadline(ops_.now() + cfg.nav_timeout_per_tree_s) {
        joy.set_external_stop_probe([this] { return stopped(); });
    }

    bool run() {
        // 统一走 L1 ModelRegistry 解析 chop_viewgen_seg，严禁裸建 Ort::Session。
        std::vector<std::string> vg_warnings;
        std::string vg_file;
        if (ctx.coastal_ai != nullptr) {
            shared_vg_ = ctx.coastal_ai->resolve_chop_viewgen_segmenter(
                ctx.resolver, &vg_warnings, &vg_file);
        } else if (ctx.resolver != nullptr) {
            fallback_vg_ = std::make_unique<ChopViewgenAI>();
            if (!fallback_vg_->load_from_resolver(*ctx.resolver, "auto", 1, &vg_warnings, &vg_file)) {
                fallback_vg_.reset();
            }
        } else {
            return fail("低俯角倒走砍树需要资源解析器以加载 chop_viewgen_seg.onnx");
        }
        if (shared_vg_ == nullptr && (fallback_vg_ == nullptr || !fallback_vg_->ready())) {
            return fail("低俯角倒走砍树模型 chop_viewgen_seg.onnx 未找到或加载失败");
        }
        petit::detail::emit_info(
            ctx, "白线砍树（低俯角倒走模式）：已加载 5 类视角泛化分割模型 " + vg_file +
                     "，启用防重砍记忆与 90° 拐角自动转向。");
        petit::detail::emit_woodcutting_progress(ctx, 0, "confirmed");

        auto reset_pitch = [&](double target_pitch_u, double step_wait_s) {
            // 接入闭环 PitchController 控俯仰，确保单段垂直拖拽严格不超过 VirtualJoystick::kMaxCameraSegDy720 (130px)。
            if (!pitch_ctrl_.has_value()) {
                PitchControlConfig pcfg{};
                pcfg.step_dy = 120.0;
                pcfg.max_step_dy = VirtualJoystick::kMaxCameraSegDy720;
                pcfg.step_settle_s = step_wait_s;
                pcfg.down_drag_sign = +1;
                pcfg.auto_detect_polarity = false;
                PitchControlIO pio{};
                pio.send_dy = [this](double dy_720) -> bool {
                    if (stopped()) return false;
                    const double clamped = std::clamp(
                        dy_720, -VirtualJoystick::kMaxCameraSegDy720, VirtualJoystick::kMaxCameraSegDy720);
                    return joy.drag_camera(0.0, clamped, 6, 0.020, /*resume_move=*/false);
                };
                pio.capture = [this]() -> std::optional<Image> {
                    Image f = capture();
                    if (f.empty()) return std::nullopt;
                    return f;
                };
                pio.sleep_s = [this](double s) { wait(s); };
                pio.now_s = [this]() { return now(); };
                pio.is_stopped = [this]() { return stopped(); };
                pitch_ctrl_.emplace(std::move(pio), pcfg);
            }
            const PitchMoveResult pr = pitch_ctrl_->set_pitch(target_pitch_u, /*reanchor=*/true);
            if (!pr.succeeded && !stopped()) {
                // 低纹理/无光流场景回退分段压俯仰：每段严格遵守 |dy| <= 120px <= kMaxCameraSegDy720。
                auto drag_pitch_clamped = [&](double total_dy) {
                    const double abs_dy = std::abs(total_dy);
                    if (abs_dy <= 1e-3) return;
                    const int chunks = std::max(1, static_cast<int>(std::ceil(abs_dy / 120.0)));
                    const double seg_dy = std::clamp(
                        total_dy / static_cast<double>(chunks),
                        -VirtualJoystick::kMaxCameraSegDy720,
                        VirtualJoystick::kMaxCameraSegDy720);
                    for (int i = 0; i < chunks && !stopped(); ++i) {
                        (void)joy.drag_camera(0.0, seg_dy, 6, 0.020, /*resume_move=*/false);
                        wait(step_wait_s);
                    }
                };
                drag_pitch_clamped(+540.0);
                drag_pitch_clamped(-target_pitch_u * 380.0);
            }
            wait(0.15);
        };

        // 归一化俯仰角初始化（u = 0.0 表示保持用户当前手动视角）。
        if (cfg.low_angle_pitch_u > 0.0 && !stopped()) {
            reset_pitch(cfg.low_angle_pitch_u, 0.06);
        }
        {
            Image startup_frame = capture();
            if (!startup_frame.empty() && !ensure_axe(startup_frame)) {
                return fail("自动切换「镐斧」失败，请确认工具栏中包含镐斧后重试");
            }
        }

        BackwardChopMemory mem{};
        int lost_frames = 0;
        int dead_end_hits = 0;
        int end_probe_count = 0;
        double end_probe_px_total = 0.0;
        int consec_recenters = 0;
        int consec_yaw_trims = 0;
        int consec_recoveries = 0;
        int trip_steps = 0;
        double last_auto_jump_s = -1e9;
        const int eff_max_trees = cfg.effective_max_trees();
        const int eff_max_steps = cfg.effective_max_steps();

        auto hit_step_limit = [&]() -> bool {
            ++trip_steps;
            return eff_max_steps > 0 && trip_steps >= eff_max_steps;
        };

        auto drag_yaw_deg = [&](double yaw_deg) {
            SegmentedYawConfig ycfg{};
            ycfg.max_seg_px = 130.0;
            ycfg.min_rem_px = 1e-3;
            ycfg.steps = 6;
            ycfg.step_dt_s = 0.020;
            ycfg.inter_seg_wait_s = 0.04;
            ycfg.wait_after_last = true;
            ycfg.stop_on_drag_fail = false;
            ycfg.even_split = true;
            ycfg.min_segments = 1;
            ycfg.max_segments = 6;
            (void)drag_yaw_degrees(
                joy, yaw_deg, 0.0, ycfg, [&]() { return stopped(); }, [&](double s) { wait(s); });
        };

        auto probe_frame = [&](Image* out_frame,
                               std::optional<ChopViewGenSegResult>* out_seg,
                               LowAngleObs* out_obs) -> bool {
            Image f = capture();
            if (f.empty()) return false;
            auto s = segment_frame(f.view());
            if (!s.has_value()) return false;
            LowAngleObs o = analyze_low_angle_masks(
                s->white_line_mask.view(), s->soil_mask.view(), s->chop_tile_mask.view(), &mem);
            if (out_frame != nullptr) *out_frame = std::move(f);
            if (out_seg != nullptr) *out_seg = std::move(s);
            if (out_obs != nullptr) *out_obs = o;
            return true;
        };

        auto recover_rail = [&](const ChopViewGenSegResult& last_seg) -> bool {
            joy.release_all(TouchReleaseReason::SharpTurn);
            // 1) 若画面下半部偏左/偏右可见明显白线（例如砍树回轨偏出 kRailXMin..kRailXMax），先横移回线。
            if (!last_seg.white_line_mask.empty() && last_seg.white_line_mask.channels() == 1) {
                const int w = last_seg.white_line_mask.width();
                const int h = last_seg.white_line_mask.height();
                const int x0 = std::max(0, w * 120 / 1280);
                const int x1 = std::min(w, w * 1160 / 1280);
                const int y0 = std::max(0, h * 500 / 720);
                const int y1 = std::min(h, h * 718 / 720);
                const Rect roi{x0, y0, std::max(0, x1 - x0), std::max(0, y1 - y0)};
                const auto centroid = common::mask_centroid_norm(last_seg.white_line_mask.view(), 0, roi);
                const double sx = 1280.0 / static_cast<double>(w);
                const double sy = 720.0 / static_cast<double>(h);
                const double count_ref = static_cast<double>(centroid.count) * (sx * sy);
                const double cx_ref = (w == 1280 && h == 720)
                    ? centroid.cx_px
                    : (centroid.cx_px + 0.5) * sx;
                if (centroid.valid && count_ref >= 120.0) {
                    const double err_x = cx_ref - 640.0;
                    if (std::abs(err_x) >= 65.0) {
                        const double step_angle = (err_x > 0.0) ? 0.0 : common::kPi;
                        for (int step = 0; step < 2 && !stopped(); ++step) {
                            (void)joy.step_move(step_angle, 0.78, 0.20, true);
                            joy.release_all(TouchReleaseReason::Interact);
                            wait(0.10);
                            LowAngleObs ro{};
                            if (probe_frame(nullptr, nullptr, &ro) &&
                                (ro.valid_rail || ro.has_stub || ro.ready_tile.has_value())) {
                                petit::detail::emit_info(ctx, "白线砍树（低俯角倒走）：横移回线已找回白线");
                                return true;
                            }
                        }
                    }
                }
            }

            // 2) 左右交替扩角转动视角扫描白线，一旦找回立即复位继续。
            petit::detail::emit_info(ctx, "白线砍树（低俯角倒走）：林下暂时丢失白线，正在左右转动视角扫描复位……");
            constexpr double kSweepDeltasDeg[] = {-28.0, +56.0, -84.0, +112.0, -140.0, +168.0, -210.0, +252.0};
            for (double delta_deg : kSweepDeltasDeg) {
                if (stopped()) return false;
                drag_yaw_deg(delta_deg);
                wait(0.12);
                LowAngleObs ro{};
                if (probe_frame(nullptr, nullptr, &ro) && (ro.valid_rail || ro.has_stub)) {
                    if (ro.valid_rail && std::abs(ro.rail_angle_deg) > 6.0) {
                        // 屏幕 +y 向下，rail_angle_deg > 0 表示白线向右下斜（SE），需逆时针左转（负 dx）使正后方回正。
                        const double trim = std::clamp(-ro.rail_angle_deg, -25.0, 25.0);
                        drag_yaw_deg(trim);
                        wait(0.10);
                    }
                    petit::detail::emit_info(ctx, "白线砍树（低俯角倒走）：转镜扫描已找回白线，重新复位继续倒走");
                    return true;
                }
            }

            // 3) 若俯仰角因树冠碰撞偏移导致白线被挡，重压俯仰至低俯角后再小幅复扫一次。
            if (!stopped()) {
                reset_pitch((cfg.low_angle_pitch_u > 0.0) ? cfg.low_angle_pitch_u : 0.55, 0.05);
                constexpr double kPitchRecheckDeg[] = {0.0, -35.0, +70.0};
                for (double d : kPitchRecheckDeg) {
                    if (stopped()) return false;
                    if (std::abs(d) > 1.0) {
                        drag_yaw_deg(d);
                        wait(0.12);
                    }
                    LowAngleObs ro{};
                    if (probe_frame(nullptr, nullptr, &ro) && (ro.valid_rail || ro.has_stub)) {
                        petit::detail::emit_info(ctx, "白线砍树（低俯角倒走）：重新校准低俯角后已找回白线");
                        return true;
                    }
                }
            }
            return false;
        };

        while (!stopped()) {
            PETIT_OP_ROUND(ctx);
            if (now() >= station_deadline) {
                return fail("低俯角倒走寻找下一站超时，已停止移动");
            }
            Image frame = capture();
            if (frame.empty()) {
                if (custom_deadline_reached()) {
                    joy.release_all();
                    return complete("已达自定义最长时长");
                }
                return fail("截图失败或显示区域已改变");
            }
            if (cfg.auto_jump && (now() - last_auto_jump_s) >= 0.55 &&
                JumpPromptDetector::is_visible(frame.view(), *ctx.mapper)) {
                (void)joy.tap_slot("jump_button", 0.04);
                last_auto_jump_s = now();
            }
            if (const auto nr = net_guard_.check_throttled(
                    ctx, frame.view(), &joy, 2.0, /*require_visual_hint=*/true, /*unconditional_ocr_interval_s=*/8.0);
                !nr.ok_to_continue()) {
                return false;
            } else if (nr.recovered()) {
                lost_frames = 0;
                dead_end_hits = 0;
                continue;
            }
            if (ctx.mapper != nullptr && ctx.hud_probe != nullptr &&
                !ctx.hud_probe->is_idle_hud(frame.view(), *ctx.mapper) &&
                services::detect_dimmed_reward_overlay_cue_fast(frame.view(), *ctx.mapper)) {
                joy.release_all();
                if (petit::detail::dismiss_blocking_overlay_if_safe(ctx, frame.view())) {
                    petit::detail::emit_info(ctx, "白线砍树：工具栏消失且检测到月卡/奖励弹窗，已自动领取并继续");
                    lost_frames = 0;
                    continue;
                }
            }

            const auto seg = segment_frame(frame.view());
            if (!seg.has_value()) {
                return fail("chop_viewgen_seg 推理失败");
            }

            const LowAngleObs obs = analyze_low_angle_masks(
                seg->white_line_mask.view(), seg->soil_mask.view(), seg->chop_tile_mask.view(), &mem);
            mem.observe(obs.tiles);

            // 1. 同行沙土砍树点就绪 -> 侧步进站挥斧拾取并回轨。
            if (obs.ready_tile.has_value()) {
                lost_frames = 0;
                dead_end_hits = 0;
                end_probe_count = 0;
                end_probe_px_total = 0.0;
                consec_recenters = 0;
                consec_yaw_trims = 0;
                consec_recoveries = 0;
                const LowAngleHarvestOutcome ho = harvest_tile(*obs.ready_tile, frame);
                if (ho == LowAngleHarvestOutcome::Fatal) {
                    return false;
                }
                if (ho == LowAngleHarvestOutcome::Done) {
                    ++done;
                    petit::detail::emit_woodcutting_progress(ctx, done, "confirmed");
                    mem.remember_chopped(*obs.ready_tile);
                    station_deadline = now() + cfg.nav_timeout_per_tree_s;
                    if (eff_max_trees > 0 && done >= eff_max_trees) {
                        joy.release_all();
                        return complete("已完成目标砍树数量（低俯角倒走）");
                    }
                }
                continue;
            }

            // 2. 终点检测（PR #1890 避坑收紧：去掉易越界 1.68-2.23 格的 3 次 0.16s 盲探，
            //    仅明确空地连续 2 帧直接停；疑似掉落物遮挡时受单次有界短探步 0.05-0.08s + 像素余量硬门控）。
            if (obs.dead_end) {
                const LowAngleRouteEndKind end_kind = classify_low_angle_route_end(frame.view(), obs);
                if (end_kind == LowAngleRouteEndKind::ClearEnd) {
                    if (++dead_end_hits >= 2) {
                        joy.release_all();
                        return complete("已到达白线终点（低俯角倒走）");
                    }
                    wait(0.14);
                    continue;
                }
                dead_end_hits = 0;
                const LowAngleEndProbeDecision probe_dec = evaluate_low_angle_end_probe(
                    obs, end_kind, end_probe_count, end_probe_px_total);
                if (probe_dec.allow_probe) {
                    ++end_probe_count;
                    petit::detail::emit_info(
                        ctx, "白线砍树（低俯角倒走）：白线底部疑似被掉落物遮挡，执行单次有界短探步复核延续……");
                    if (stopped() || !joy.step_move(common::kPi * 0.5, 0.85, probe_dec.step_s, true)) {
                        if (custom_deadline_reached()) {
                            joy.release_all();
                            return complete("已达自定义最长时长");
                        }
                        return fail("低俯角倒走终点复核触控未完成");
                    }
                    end_probe_px_total += probe_dec.expected_progress_px;
                    mem.advance_backward(probe_dec.expected_progress_px);
                    consec_recenters = 0;
                    consec_yaw_trims = 0;
                    if (hit_step_limit()) {
                        joy.release_all();
                        return complete("已达单趟最大步数保护上限（" + std::to_string(trip_steps) + " 步）");
                    }
                    wait(0.10);
                    continue;
                }
                joy.release_all();
                return complete("白线底部复核后未见延续，已到达终点（低俯角倒走）");
            }
            dead_end_hits = 0;

            // 3. 90° 拐角分支检测 -> 统一走 drag_yaw_deg 平滑转动视角 90°。
            if (obs.branch_side != 0 && !obs.bottom_continues) {
                lost_frames = 0;
                end_probe_count = 0;
                end_probe_px_total = 0.0;
                consec_recenters = 0;
                consec_yaw_trims = 0;
                joy.release_all(TouchReleaseReason::SharpTurn);
                drag_yaw_deg(90.0 * static_cast<double>(obs.turn_sign));
                wait(0.15);
                continue;
            }

            // 4. 沿白线倒走（横向居中 -> 航向微调 -> 倒退步进）。
            if (obs.valid_rail || obs.has_stub) {
                lost_frames = 0;
                if (obs.bottom_continues) {
                    end_probe_count = 0;
                    end_probe_px_total = 0.0;
                }
                consec_recoveries = 0;
                const double lat_err = obs.rail_x_at_feet - 640.0;
                if (std::abs(lat_err) > 56.0 && consec_recenters < 1) {
                    const double recenter_angle = (lat_err > 0.0) ? 0.0 : common::kPi;
                    const double dur = (std::abs(lat_err) > 68.0) ? 0.16 : 0.11;
                    if (stopped() || !joy.step_move(recenter_angle, 0.72, dur, true)) {
                        return fail("低俯角横向回中触控未完成");
                    }
                    ++consec_recenters;
                    consec_yaw_trims = 0;
                    wait(0.08);
                    continue;
                }
                if (obs.valid_rail && std::abs(lat_err) <= 60.0 &&
                    std::abs(obs.rail_angle_deg) > 5.5 && consec_yaw_trims < 2) {
                    const double raw_dx = std::clamp(std::abs(obs.rail_angle_deg) * 3.5, 12.0, 90.0);
                    // rail_angle_deg > 0 为向右下斜，须逆时针左转（负 dx）收拢偏航。
                    const double signed_dx = (obs.rail_angle_deg > 0.0) ? -raw_dx : raw_dx;
                    SegmentedYawConfig trim_cfg{};
                    trim_cfg.max_seg_px = 130.0;
                    trim_cfg.min_rem_px = 1e-3;
                    trim_cfg.steps = 6;
                    trim_cfg.step_dt_s = 0.020;
                    trim_cfg.stop_on_drag_fail = false;
                    (void)nav::drag_yaw_segmented(joy, signed_dx, trim_cfg, [&]() { return stopped(); });
                    ++consec_yaw_trims;
                    consec_recenters = 0;
                    wait(0.08);
                    continue;
                }

                // 倒退走（+PI/2 为摇杆向下）；前方存在待进站砍树砖时缩短步长确保落入 [530, 574]。
                const bool approaching = obs.approach_tile.has_value();
                const double step_s = approaching ? 0.13 : 0.20;
                if (stopped() || !joy.step_move(common::kPi * 0.5, 0.85, step_s, true)) {
                    if (custom_deadline_reached()) {
                        joy.release_all();
                        return complete("已达自定义最长时长");
                    }
                    return fail("低俯角倒走触控未完成");
                }
                mem.advance_backward(approaching ? 42.0 : BackwardChopMemory::kStepBackwardProgressPx);
                consec_recenters = 0;
                consec_yaw_trims = 0;
                if (hit_step_limit()) {
                    joy.release_all();
                    return complete("已达单趟最大步数保护上限（" + std::to_string(trip_steps) + " 步）");
                }
                wait(0.09);
                continue;
            }

            // 5. 连续丢失白线保护（PR #1890：丢线期间严禁追加盲探倒走，
            //    直接走横移回线 + 左右扩角转镜扫描 + 俯仰复位找回白线，失败再停机）。
            if (++lost_frames >= 2) {
                if (consec_recoveries < 3 && recover_rail(*seg)) {
                    ++consec_recoveries;
                    lost_frames = 0;
                    dead_end_hits = 0;
                    end_probe_count = 0;
                    end_probe_px_total = 0.0;
                    consec_recenters = 0;
                    consec_yaw_trims = 0;
                    continue;
                }
                if (lost_frames >= 4 || consec_recoveries >= 3) {
                    if (const auto nr = net_guard_.check_and_recover(
                            ctx, frame.view(), &joy, /*require_visual_hint=*/false);
                        !nr.ok_to_continue()) {
                        return false;
                    } else if (nr.recovered()) {
                        lost_frames = 0;
                        consec_recoveries = 0;
                        end_probe_count = 0;
                        end_probe_px_total = 0.0;
                        continue;
                    }
                    if (end_probe_count > 0) {
                        return fail("低俯角倒走终点复核期间丢失白线，终点未确认，已停止移动");
                    }
                    return fail("低俯角倒走连续丢失白线，已停止移动");
                }
            }
            wait(0.14);
        }

        joy.release_all();
        if (custom_deadline_reached()) {
            return complete("已达自定义最长时长");
        }
        return false;
    }

private:
    double now() const { return ops_.now(); }
    bool stopped() const { return ops_.stopped(); }
    bool custom_deadline_reached() const { return ops_.custom_deadline_reached(); }
    bool fail(std::string_view what) {
        if (!ctx.should_stop() && !custom_deadline_reached()) {
            petit::detail::emit_err(ctx, "白线砍树：" + std::string(what));
        }
        return false;
    }
    bool complete(const std::string& reason) {
        if (ctx.should_stop()) return false;
        petit::detail::emit_ok(ctx, "白线砍树：" + reason + "，完成 " + std::to_string(done) + " 棵");
        return true;
    }
    void wait(double duration) { ops_.wait(duration); }
    Image capture() { return ops_.capture(); }
    bool capture_settled(Image& frame, double delay, bool require_change) {
        return ops_.capture_settled(frame, delay, require_change);
    }
    std::optional<ChopViewGenSegResult> segment_frame(const ImageView& view) {
        frame_perception_.reset_for_frame(view, ops_.next_frame_seq());
        perception::onnx::ScopedFramePerception frame_scope(frame_perception_);
        // 直接输出模型原生 480x288 掩膜，跳过 4 路全分辨率上采样；几何层已按归一化 1280x720 语义缩放。
        if (shared_vg_ != nullptr) {
            return shared_vg_->segment(
                view,
                ChopViewGenSegmenterAI::kInputW,
                ChopViewGenSegmenterAI::kInputH,
                ChopViewGenSegmenterAI::kDefaultWhiteLineThr,
                ChopViewGenSegmenterAI::kDefaultWaterThr,
                ChopViewGenSegmenterAI::kDefaultSoilThr,
                ChopViewGenSegmenterAI::kDefaultTileThr,
                /*apply_roi_and_hud=*/true,
                nullptr);
        }
        if (fallback_vg_ != nullptr) {
            return fallback_vg_->segment(
                view,
                ChopViewGenSegmenterAI::kInputW,
                ChopViewGenSegmenterAI::kInputH,
                ChopViewGenSegmenterAI::kDefaultWhiteLineThr,
                ChopViewGenSegmenterAI::kDefaultWaterThr,
                ChopViewGenSegmenterAI::kDefaultSoilThr,
                ChopViewGenSegmenterAI::kDefaultTileThr,
                /*apply_roi_and_hud=*/true,
                nullptr,
                now());
        }
        return std::nullopt;
    }
    bool ensure_axe(Image& frame) { return ops_.ensure_axe_equipped(frame, joy); }
    bool interact(Image& frame, bool shake) { return ops_.interact_pill(frame, joy, shake); }

    LowAngleHarvestOutcome harvest_tile(const LowAngleTile& tile, Image& frame) {
        PETIT_OP_SPAN(common::OpCategory::Action, "chop");
        joy.release_all(TouchReleaseReason::Interact);
        if (!ensure_axe(frame)) {
            fail("请预先装备斧头并校准操作图标，未确认工具时不会挥斧");
            return LowAngleHarvestOutcome::Fatal;
        }

        // 1. 侧步进站踩砖（对齐 PR #787 _SIDE_STEP_ON_TILE_MIN_PX=95 / _SIDE_STEP_OVERSHOOT_PX=245）。
        const double step_angle = (tile.side < 0) ? common::kPi : 0.0;
        const double target_px = std::clamp(std::abs(tile.dx_from_feet), 95.0, 245.0);
        const double side_dur_s = std::clamp(target_px / 440.0, 0.34, 0.48);
        if (stopped() || !joy.step_move(step_angle, 0.85, side_dur_s, true)) {
            fail("低俯角侧步进站未完成");
            return LowAngleHarvestOutcome::Fatal;
        }
        joy.release_all(TouchReleaseReason::Interact);
        if (!capture_settled(frame, 0.14, /*require_change=*/false)) {
            fail("低俯角进站后无法获取画面");
            return LowAngleHarvestOutcome::Fatal;
        }

        if (cfg.species_mode == "shake_then_chop" && !interact(frame, true)) {
            fail("摇树操作未确认");
            return LowAngleHarvestOutcome::Fatal;
        }

        // 2. 执行挥斧（复用长按 / 计次双模式与体力/背包保护）。
        bool hit = false;
        if (cfg.chop_mode == "hold") {
            if (!ops_.probe_axe_ready(frame.view())) {
                fail("进站后未复核斧头图标");
                return LowAngleHarvestOutcome::Fatal;
            }
            HoldChopOptions hold_opts{};
            hold_opts.duration_s = cfg.hold_chop_seconds;
            hold_opts.auto_eat = cfg.auto_eat;

            const HoldChopCallbacks hold_cb = ops_.make_hold_chop_callbacks(
                joy,
                [](const ImageView&) { return true; },
                ops_.default_feedback_roi(),
                /*check_axe_ready=*/true,
                /*log_unconfirmed_eat=*/false);

            const auto hr = run_woodcut_hold_chop(ctx, joy, frame, hold_opts, hold_cb);
            if (!hr.ok()) {
                fail(hr.reason.empty() ? "长按挥斧中止" : hr.reason.c_str());
                return LowAngleHarvestOutcome::Fatal;
            }
            hit = hr.hit_confirmed;
        } else {
            for (int i = 0; i < cfg.hits_per_tree && !stopped(); ++i) {
                bool ate_this_hit = false;
                if (ops_.is_low_stamina_now(frame.view(), joy)) {
                    if (!cfg.auto_eat || stopped()) {
                        fail("体力不足，已停手");
                        return LowAngleHarvestOutcome::Fatal;
                    }
                    if (!ops_.try_safe_eat(frame, joy, /*log_unconfirmed=*/false)) {
                        fail("补食未确认，已停手");
                        return LowAngleHarvestOutcome::Fatal;
                    }
                    ate_this_hit = true;
                }
                bool axe_ok = ops_.probe_axe_ready(frame.view());
                if (!axe_ok && ate_this_hit) {
                    // 进食结束瞬间右下工具图标可能短暂淡出，等待 0.25s（可中断）重抓复核后再判失败。
                    if (!common::sleep_interruptible(ctx.clock, 0.25, [this]() { return stopped(); }, 0.05)) {
                        fail("到达时限或显示区域改变");
                        return LowAngleHarvestOutcome::Fatal;
                    }
                    if (Image recheck = capture(); !recheck.empty()) {
                        frame = std::move(recheck);
                    }
                    axe_ok = ops_.probe_axe_ready(frame.view());
                }
                if (!axe_ok) {
                    fail("未能复核斧头图标");
                    return LowAngleHarvestOutcome::Fatal;
                }
                if (stopped() || !joy.tap_slot("cast_button", 0.09, false)) {
                    fail("挥斧触控未受理");
                    return LowAngleHarvestOutcome::Fatal;
                }
                if (!capture_settled(frame, 0.42, /*require_change=*/false)) {
                    fail("挥斧后无法获取画面");
                    return LowAngleHarvestOutcome::Fatal;
                }
                if (ops_.is_bag_or_tool_stopped(frame.view())) {
                    fail("背包已满或工具耐久耗尽");
                    return LowAngleHarvestOutcome::Fatal;
                }
                hit = true;
                if (i + 1 < cfg.hits_per_tree && !capture_settled(frame, 0.32, /*require_change=*/false)) {
                    fail("未确认下一次挥斧窗口");
                    return LowAngleHarvestOutcome::Fatal;
                }
            }
        }
        if (stopped() || !hit) {
            fail("低俯角挥斧未完成");
            return LowAngleHarvestOutcome::Fatal;
        }

        // 3. 掉落物拾取与退回白线中心（_RETURN_RAIL_TOL_PX = 52）。
        wait(0.25);
        (void)capture_settled(frame, 0.05, /*require_change=*/false);
        if (cfg.auto_pickup && !interact(frame, false)) {
            fail("拾取未确认");
            return LowAngleHarvestOutcome::Fatal;
        }

        const double return_angle = (tile.side < 0) ? 0.0 : common::kPi;
        for (int attempt = 0; attempt < 4 && !stopped(); ++attempt) {
            const double dur = (attempt == 0) ? std::clamp(side_dur_s * 0.85, 0.20, 0.40) : 0.11;
            if (!joy.step_move(return_angle, 0.80, dur, true)) {
                break;
            }
            joy.release_all(TouchReleaseReason::Interact);
            if (!capture_settled(frame, 0.10, /*require_change=*/false)) {
                break;
            }
            const auto seg = segment_frame(frame.view());
            if (!seg.has_value()) break;
            const LowAngleObs check_obs = analyze_low_angle_masks(
                seg->white_line_mask.view(), seg->soil_mask.view(), seg->chop_tile_mask.view(), nullptr);
            if ((check_obs.valid_rail || check_obs.has_stub) &&
                std::abs(check_obs.rail_x_at_feet - 640.0) <= 52.0) {
                break;
            }
        }
        return LowAngleHarvestOutcome::Done;
    }

    TaskContext& ctx;
    const Config& cfg;
    VirtualJoystick joy;
    WoodcutSessionOps ops_;
    double station_deadline;
    int done = 0;
    const ChopViewGenSegmenterAI* shared_vg_ = nullptr;
    std::unique_ptr<ChopViewgenAI> fallback_vg_;
    perception::FramePerception frame_perception_{};
    NetworkReconnectGuard net_guard_{};
    std::optional<PitchController> pitch_ctrl_;
};

} // namespace

LowAngleEndProbeDecision evaluate_low_angle_end_probe(const LowAngleObs& obs,
                                                      LowAngleRouteEndKind end_kind,
                                                      int probes_used,
                                                      double probed_px_total) noexcept {
    LowAngleEndProbeDecision out{};
    if (!obs.dead_end || end_kind == LowAngleRouteEndKind::ClearEnd) {
        return out;
    }
    if ((!obs.valid_rail && !obs.has_stub) || obs.wl_y_max <= 0) {
        return out;
    }
    if (probes_used < 0 || probes_used >= kLowAngleMaxEndProbes) {
        return out;
    }
    if (!std::isfinite(probed_px_total) || probed_px_total < 0.0) {
        return out;
    }
    if (obs.valid_rail && std::abs(obs.rail_angle_deg) > kLowAngleEndProbeMaxYawDeg) {
        return out;
    }
    // 像素余量硬门控：不确定态须白线已延伸至底缘近区（>= 630px），避免真终点高悬时盲探越界。
    if (end_kind == LowAngleRouteEndKind::Uncertain && obs.wl_y_max < kLowAngleEndProbeMinWlYMax720) {
        return out;
    }
    const double remaining_px = kLowAngleEndProbeMaxTotalPx - probed_px_total;
    if (remaining_px < kLowAngleEndProbeMinRemainingPx) {
        return out;
    }
    // 将可用像素余量线性映射到有界短探步 [0.05s, 0.08s]（单步上限 <= 28px < 0.4 格）。
    const double frac = std::clamp(remaining_px / kLowAngleEndProbeMaxTotalPx, 0.0, 1.0);
    out.allow_probe = true;
    out.step_s = std::clamp(
        kLowAngleEndProbeMinStepS + (kLowAngleEndProbeMaxStepS - kLowAngleEndProbeMinStepS) * frac,
        kLowAngleEndProbeMinStepS, kLowAngleEndProbeMaxStepS);
    out.expected_progress_px = std::min(remaining_px, out.step_s * 300.0);
    return out;
}

bool run_woodcut_low_angle_route(TaskContext& ctx, const AutoWoodcuttingConfig& cfg) {
    if (!ctx.frames || !ctx.touch || !ctx.mapper || !ctx.clock || ctx.should_stop()) {
        return false;
    }
    return LowAngleWoodRun(ctx, cfg).run();
}

} // namespace petit::nav
