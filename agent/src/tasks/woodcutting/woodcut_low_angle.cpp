#include "woodcut_low_angle.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "../task_internal.hpp"
#include "petit/axe_probe.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/line_route.hpp"
#include "petit/nav/woodcutting_vision.hpp"
#include "petit/network_recovery.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/lexicon/ui_lexicon.hpp"
#include "petit/perception/ocr/ocr_utils.hpp"
#include "petit/perception/onnx/chop_viewgen_ai.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/services/eat_service.hpp"
#include "woodcut_hold.hpp"

namespace petit::nav {
namespace {

using Config = AutoWoodcuttingConfig;
constexpr double kPi = std::numbers::pi;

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
          safe(c.mapper->safe_rect()),
          width(c.mapper->frame_width()),
          height(c.mapper->frame_height()),
          scale(safe.h / 720.0),
          deadline(now() + 60.0 * cfg.effective_max_total_minutes()),
          station_deadline(now() + cfg.nav_timeout_per_tree_s) {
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

        // 归一化俯仰角初始化（u = 0.0 表示保持用户当前手动视角）。
        if (cfg.low_angle_pitch_u > 0.0 && !stopped()) {
            for (int i = 0; i < 3 && !stopped(); ++i) {
                (void)joy.drag_camera(0.0, +180.0, 6, 0.020, /*resume_move=*/false);
                wait(0.06);
            }
            const double total_up_dy = -cfg.low_angle_pitch_u * 380.0;
            constexpr int kPitchChunks = 3;
            const double chunk_dy = total_up_dy / static_cast<double>(kPitchChunks);
            for (int i = 0; i < kPitchChunks && !stopped(); ++i) {
                (void)joy.drag_camera(0.0, chunk_dy, 6, 0.020, /*resume_move=*/false);
                wait(0.06);
            }
            wait(0.15);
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
        int consec_recenters = 0;
        int consec_yaw_trims = 0;
        int consec_recoveries = 0;
        int trip_steps = 0;
        double last_auto_jump_s = -1e9;
        constexpr int kMaxEndProbes = 3;
        constexpr double kEndProbeStepS = 0.16;
        constexpr double kEndProbeMaxYawDeg = 15.0;
        const int eff_max_trees = cfg.effective_max_trees();
        const int eff_max_steps = cfg.effective_max_steps();

        auto hit_step_limit = [&]() -> bool {
            ++trip_steps;
            return eff_max_steps > 0 && trip_steps >= eff_max_steps;
        };

        auto drag_yaw_deg = [&](double yaw_deg) {
            const double deg_per_px = std::max(0.05, joy.effective_deg_per_camera_px720());
            const double total_dx = yaw_deg / deg_per_px;
            const int chunks = std::clamp(static_cast<int>(std::ceil(std::abs(total_dx) / 130.0)), 1, 6);
            const double chunk_dx = total_dx / static_cast<double>(chunks);
            for (int ci = 0; ci < chunks && !stopped(); ++ci) {
                (void)joy.drag_camera(chunk_dx, 0.0, 6, 0.020, /*resume_move=*/false);
                wait(0.04);
            }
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
                int cnt = 0;
                double sum_x = 0.0;
                const int w = last_seg.white_line_mask.width();
                const int h = last_seg.white_line_mask.height();
                for (int y = std::max(0, h * 500 / 720); y < std::min(h, h * 718 / 720); ++y) {
                    const std::uint8_t* row = last_seg.white_line_mask.row(y);
                    for (int x = std::max(0, w * 120 / 1280); x < std::min(w, w * 1160 / 1280); ++x) {
                        if (row[x] != 0) {
                            sum_x += static_cast<double>(x);
                            ++cnt;
                        }
                    }
                }
                if (cnt >= 120) {
                    const double mean_x = sum_x / static_cast<double>(cnt);
                    const double err_x = mean_x - 640.0;
                    if (std::abs(err_x) >= 65.0) {
                        const double step_angle = (err_x > 0.0) ? 0.0 : kPi;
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
                        const double trim = std::clamp(ro.rail_angle_deg, -25.0, 25.0);
                        drag_yaw_deg(trim);
                        wait(0.10);
                    }
                    petit::detail::emit_info(ctx, "白线砍树（低俯角倒走）：转镜扫描已找回白线，重新复位继续倒走");
                    return true;
                }
            }

            // 3) 若俯仰角因树冠碰撞偏移导致白线被挡，重压俯仰至低俯角后再小幅复扫一次。
            if (!stopped()) {
                for (int i = 0; i < 3 && !stopped(); ++i) {
                    (void)joy.drag_camera(0.0, +180.0, 6, 0.020, /*resume_move=*/false);
                    wait(0.05);
                }
                const double pitch_u = (cfg.low_angle_pitch_u > 0.0) ? cfg.low_angle_pitch_u : 0.55;
                const double chunk_dy = (-pitch_u * 380.0) / 3.0;
                for (int i = 0; i < 3 && !stopped(); ++i) {
                    (void)joy.drag_camera(0.0, chunk_dy, 6, 0.020, /*resume_move=*/false);
                    wait(0.05);
                }
                wait(0.15);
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

            // 2. 终点检测（PR #1253：区分真终点与底部掉落物遮挡，仅明确空地连续 2 帧才判终点，否则最多短步复核 3 次）。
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
                const bool yaw_trusted = (!obs.valid_rail || std::abs(obs.rail_angle_deg) <= kEndProbeMaxYawDeg);
                if (end_probe_count < kMaxEndProbes && yaw_trusted) {
                    ++end_probe_count;
                    if (end_probe_count == 1) {
                        petit::detail::emit_info(
                            ctx, "白线砍树（低俯角倒走）：白线底部疑似被掉落物遮挡，短步倒退复核延续……");
                    }
                    if (stopped() || !joy.step_move(kPi * 0.5, 0.85, kEndProbeStepS, true)) {
                        if (custom_deadline_reached()) {
                            joy.release_all();
                            return complete("已达自定义最长时长");
                        }
                        return fail("低俯角倒走终点复核触控未完成");
                    }
                    mem.advance_backward(42.0);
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

            // 3. 90° 拐角分支检测 -> 平滑转动视角约 90°。
            if (obs.branch_side != 0 && !obs.bottom_continues) {
                lost_frames = 0;
                end_probe_count = 0;
                consec_recenters = 0;
                consec_yaw_trims = 0;
                joy.release_all(TouchReleaseReason::SharpTurn);
                const double deg_per_px = std::max(0.05, joy.effective_deg_per_camera_px720());
                const double total_dx = (90.0 / deg_per_px) * static_cast<double>(obs.turn_sign);
                constexpr int kTurnChunks = 4;
                const double chunk_dx = total_dx / static_cast<double>(kTurnChunks);
                for (int i = 0; i < kTurnChunks && !stopped(); ++i) {
                    (void)joy.drag_camera(chunk_dx, 0.0, 6, 0.020, /*resume_move=*/false);
                    wait(0.05);
                }
                wait(0.15);
                continue;
            }

            // 4. 沿白线倒走（横向居中 -> 航向微调 -> 倒退步进）。
            if (obs.valid_rail || obs.has_stub) {
                lost_frames = 0;
                if (obs.bottom_continues) {
                    end_probe_count = 0;
                }
                consec_recoveries = 0;
                const double lat_err = obs.rail_x_at_feet - 640.0;
                if (std::abs(lat_err) > 56.0 && consec_recenters < 1) {
                    const double recenter_angle = (lat_err > 0.0) ? 0.0 : kPi;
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
                    const double signed_dx = (obs.rail_angle_deg > 0.0) ? raw_dx : -raw_dx;
                    (void)joy.drag_camera(signed_dx, 0.0, 6, 0.020, /*resume_move=*/false);
                    ++consec_yaw_trims;
                    consec_recenters = 0;
                    wait(0.08);
                    continue;
                }

                // 倒退走（+PI/2 为摇杆向下）；前方存在待进站砍树砖时缩短步长确保落入 [530, 574]。
                const bool approaching = obs.approach_tile.has_value();
                const double step_s = approaching ? 0.13 : 0.20;
                if (stopped() || !joy.step_move(kPi * 0.5, 0.85, step_s, true)) {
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

            // 5. 连续丢失白线保护：若正处于掉落物遮挡短步复核中，允许在限额内继续短步探查；
            // 否则先尝试横移回线 + 左右扩角转镜扫描 + 俯仰复位找回白线，再判定失败。
            if (end_probe_count > 0 && end_probe_count < kMaxEndProbes) {
                ++end_probe_count;
                if (stopped() || !joy.step_move(kPi * 0.5, 0.85, kEndProbeStepS, true)) {
                    if (custom_deadline_reached()) {
                        joy.release_all();
                        return complete("已达自定义最长时长");
                    }
                    return fail("低俯角倒走终点复核触控未完成");
                }
                mem.advance_backward(42.0);
                if (hit_step_limit()) {
                    joy.release_all();
                    return complete("已达单趟最大步数保护上限（" + std::to_string(trip_steps) + " 步）");
                }
                wait(0.10);
                continue;
            }
            if (++lost_frames >= 2) {
                if (consec_recoveries < 3 && recover_rail(*seg)) {
                    ++consec_recoveries;
                    lost_frames = 0;
                    dead_end_hits = 0;
                    end_probe_count = 0;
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
    double now() const { return ctx.clock->now_s(); }
    static services::AutoEatServiceConfig make_woodcut_eat_config() noexcept {
        services::AutoEatServiceConfig ecfg{};
        ecfg.require_idle_hud = false;
        return ecfg;
    }
    bool stopped() const {
        return ctx.should_stop() || now() >= deadline || ctx.mapper->safe_rect() != safe ||
               ctx.mapper->frame_width() != width || ctx.mapper->frame_height() != height;
    }
    bool custom_deadline_reached() const {
        return cfg.custom_stop && !ctx.should_stop() && now() >= deadline &&
               ctx.mapper->safe_rect() == safe && ctx.mapper->frame_width() == width &&
               ctx.mapper->frame_height() == height;
    }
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
    void wait(double duration) {
        for (double left = duration; left > 1e-5 && !stopped(); left -= 0.05) {
            ctx.clock->sleep_s(std::min(0.05, left));
        }
    }
    Image capture() {
        if (stopped()) return {};
        auto f = ctx.frames->capture();
        if (!f.ok() || stopped() || f.value.width() != width || f.value.height() != height ||
            f.value.channels() < 3) {
            return {};
        }
        return std::move(f.value);
    }
    bool capture_settled(Image& frame, double delay, bool require_change) {
        wait(delay);
        if (stopped()) return false;
        if (!require_change) {
            auto next = capture();
            if (next.empty()) return false;
            frame = std::move(next);
            return true;
        }
        for (int i = 0; i < 3 && !stopped(); ++i) {
            auto next = capture();
            if (next.empty()) return false;
            if (route_frame_changed(frame.view(), next.view())) {
                frame = std::move(next);
                return true;
            }
            wait(0.10);
        }
        return false;
    }
    std::optional<ChopViewGenSegResult> segment_frame(const ImageView& view) {
        frame_perception_.reset_for_frame(view, ++frame_seq_);
        perception::onnx::ScopedFramePerception frame_scope(frame_perception_);
        if (shared_vg_ != nullptr) {
            return shared_vg_->segment(
                view, 1280, 720,
                ChopViewGenSegmenterAI::kDefaultWhiteLineThr,
                ChopViewGenSegmenterAI::kDefaultWaterThr,
                ChopViewGenSegmenterAI::kDefaultSoilThr,
                ChopViewGenSegmenterAI::kDefaultTileThr,
                /*apply_roi_and_hud=*/true,
                nullptr);
        }
        if (fallback_vg_ != nullptr) {
            return fallback_vg_->segment(
                view, 1280, 720,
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
    bool ensure_axe(Image& frame) {
        return ensure_woodcut_axe_equipped(
            ctx,
            joy,
            frame,
            [this]() { return stopped(); },
            [this](double s) { wait(s); },
            [this]() { return capture(); });
    }
    bool has_pickup_pill(const ImageView& frame) {
        return has_woodcut_pickup_pill(ctx, frame, [this]() { return stopped(); });
    }
    bool is_bag_or_tool_stopped(const ImageView& view) const {
        if (ctx.ocr == nullptr || ctx.mapper == nullptr || view.empty()) return false;
        const auto hits = petit::detail::ocr_roi(ctx, view, ctx.mapper->roi("center_toast"));
        return perception::default_ui_lexicon().is_bag_or_tool_stop(perception::extract_ocr_texts(hits));
    }
    services::ServiceContext make_service_context() {
        services::ServiceContext sctx = petit::detail::make_service_context(ctx);
        sctx.capture_frame = [this]() -> Result<Image> {
            Image f = capture();
            if (f.empty()) {
                return Result<Image>::failure(ErrorCode::PerceptionEmptyFrame, "低俯角砍树抓帧失败");
            }
            return Result<Image>::success(std::move(f));
        };
        sctx.is_stopping = [this]() { return stopped(); };
        return sctx;
    }
    services::GuardPolicy make_eat_policy(bool allow_eat_flag) {
        services::GuardPolicy policy = services::GuardPolicy::woodcutting();
        policy.allow_eat = allow_eat_flag;
        policy.release_joystick = [this]() { joy.release_all(TouchReleaseReason::Interact); };
        return policy;
    }
    bool is_low_stamina_now(const ImageView& view) {
        if (!ctx.food || view.empty()) return false;
        eat_service_.bag_backoff() = ctx.food->bag_backoff();
        services::ServiceContext sctx = make_service_context();
        perception::FramePerception fp;
        fp.reset_for_frame(view, ++frame_seq_);
        const auto v = eat_service_.evaluate_stamina(sctx, fp, make_eat_policy(true), now());
        if (v.decision == services::StaminaDecision::LatchSuppressed ||
            v.decision == services::StaminaDecision::CooldownActive) {
            return false;
        }
        return v.hunger_zero || v.low_stamina_toast;
    }
    bool try_safe_eat(Image& cur) {
        if (!ctx.food || cur.empty()) return false;
        auto& backoff = ctx.food->bag_backoff();
        eat_service_.bag_backoff() = backoff;
        services::ServiceContext sctx = make_service_context();
        perception::FramePerception fp;
        fp.reset_for_frame(cur.view(), ++frame_seq_);
        const auto er = eat_service_.execute_eat(sctx, fp, make_eat_policy(cfg.auto_eat), now(), false);
        backoff = eat_service_.bag_backoff();
        if (er.outcome == services::EatOutcome::AteRestored || er.outcome == services::EatOutcome::NotNeeded) {
            return capture_settled(cur, 0.10, /*require_change=*/false);
        }
        if (er.outcome == services::EatOutcome::Deferred && !er.hud_pre_blocked) {
            petit::detail::emit_info(ctx, "白线砍树暂缓本轮补食（" + er.message + "），继续挥斧流程");
            return capture_settled(cur, 0.08, /*require_change=*/false);
        }
        return false;
    }
    bool interact(Image& frame, bool shake) {
        return interact_woodcut_pill(
            ctx,
            joy,
            frame,
            shake,
            [this]() { return stopped(); },
            [this](Image& f, double d, bool req) { return capture_settled(f, d, req); });
    }

    LowAngleHarvestOutcome harvest_tile(const LowAngleTile& tile, Image& frame) {
        joy.release_all(TouchReleaseReason::Interact);
        if (!ensure_axe(frame)) {
            fail("请预先装备斧头并校准操作图标，未确认工具时不会挥斧");
            return LowAngleHarvestOutcome::Fatal;
        }

        // 1. 侧步进站踩砖（对齐 PR #787 _SIDE_STEP_ON_TILE_MIN_PX=95 / _SIDE_STEP_OVERSHOOT_PX=245）。
        const double step_angle = (tile.side < 0) ? kPi : 0.0;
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
            if (!route_axe_ready(ctx, frame.view())) {
                fail("进站后未复核斧头图标");
                return LowAngleHarvestOutcome::Fatal;
            }
            HoldChopOptions hold_opts{};
            hold_opts.duration_s = cfg.hold_chop_seconds;
            hold_opts.auto_eat = cfg.auto_eat;

            const Rect feedback_roi{
                std::max(0, width / 2 - static_cast<int>(160.0 * scale)),
                std::max(0, height / 2 - static_cast<int>(180.0 * scale)),
                std::min(width, static_cast<int>(320.0 * scale)),
                std::min(height, static_cast<int>(300.0 * scale)),
            };
            HoldChopCallbacks hold_cb{};
            hold_cb.is_stopped = [this]() { return stopped(); };
            hold_cb.capture_frame = [this]() { return capture(); };
            hold_cb.has_trunk = [](const ImageView&) { return true; };
            hold_cb.has_pickup_pill = [this](const ImageView& view) { return has_pickup_pill(view); };
            hold_cb.is_axe_ready = [this](const ImageView& view) { return route_axe_ready(ctx, view); };
            hold_cb.has_hit_feedback = [feedback_roi](const ImageView& before, const ImageView& after) {
                return detect_chop_hit_feedback(before, after, feedback_roi, false).hit;
            };
            hold_cb.is_low_stamina = [this](const ImageView& view) { return is_low_stamina_now(view); };
            hold_cb.try_auto_eat = [this](Image& cur) { return try_safe_eat(cur); };
            hold_cb.is_bag_full = [this](const ImageView& view) { return is_bag_or_tool_stopped(view); };

            const auto hr = run_woodcut_hold_chop(ctx, joy, frame, hold_opts, hold_cb);
            if (!hr.ok()) {
                fail(hr.reason.empty() ? "长按挥斧中止" : hr.reason.c_str());
                return LowAngleHarvestOutcome::Fatal;
            }
            hit = hr.hit_confirmed;
        } else {
            for (int i = 0; i < cfg.hits_per_tree && !stopped(); ++i) {
                if (is_low_stamina_now(frame.view())) {
                    if (!cfg.auto_eat || stopped()) {
                        fail("体力不足，已停手");
                        return LowAngleHarvestOutcome::Fatal;
                    }
                    if (!try_safe_eat(frame)) {
                        fail("补食未确认，已停手");
                        return LowAngleHarvestOutcome::Fatal;
                    }
                }
                if (!route_axe_ready(ctx, frame.view())) {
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
                if (is_bag_or_tool_stopped(frame.view())) {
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

        const double return_angle = (tile.side < 0) ? 0.0 : kPi;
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
    Rect safe;
    int width;
    int height;
    double scale;
    double deadline;
    double station_deadline;
    int done = 0;
    const ChopViewGenSegmenterAI* shared_vg_ = nullptr;
    std::unique_ptr<ChopViewgenAI> fallback_vg_;
    perception::FramePerception frame_perception_{};
    std::uint64_t frame_seq_ = 0;
    NetworkReconnectGuard net_guard_{};
    services::AutoEatService eat_service_{make_woodcut_eat_config()};
};

} // namespace

bool run_woodcut_low_angle_route(TaskContext& ctx, const AutoWoodcuttingConfig& cfg) {
    if (!ctx.frames || !ctx.touch || !ctx.mapper || !ctx.clock || ctx.should_stop()) {
        return false;
    }
    return LowAngleWoodRun(ctx, cfg).run();
}

} // namespace petit::nav
