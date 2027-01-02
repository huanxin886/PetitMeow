#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "aim_r24_guards.hpp"
#include "petit/cast_adaptive_v2.hpp"
#include "petit/cast_calibration.hpp"
#include "petit/coastal/mobile_cast_controller.hpp"
#include "petit/fish_tracker.hpp"
#include "petit/fishing_funnel.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/services/eat_service.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/water_vision.hpp"
#include "../../../tasks/task_internal.hpp"
#include "../core/fishing_metrics.hpp"

namespace petit::aim_internal {

struct AimPhaseTelemetry {
    double aim_started_s = 0.0;
    double cap_ms = 0.0;
    int cap_calls = 0;
    double bobber_ms = 0.0;
    int bobber_calls = 0;
    double fish_ms = 0.0;
    int fish_calls = 0;
    double first_hit_ms = -1.0;
    double first_reticle_ms = -1.0;
    double first_jump_ms = -1.0;
    double init_dist_720 = -1.0;
    double jump1_err_720 = -1.0;
    double final_dist_720 = -1.0;
    double final_dy_720 = 0.0;
    double verify2_ms = 0.0;
    int verify2_passes = 0;
    int verify2_nudges = 0;
    int verify2_relocates = 0;
    double cancel_ms = 0.0;
    int loop_frames = 0;
};

struct InFlightStickMove {
    double dx = 0.0;
    double dy = 0.0;
    double ts = 0.0;
};

struct VerifyFishScan {
    const FishShadow* nearby = nullptr;
    double nearby_d_720 = kCastVerifyRadius720 + 1.0;
    const FishShadow* relocated = nullptr;
    double relocated_d_720 = kCastTargetSnapRadius720 + 1.0;
};

enum class AimFlow {
    NextStep,
    ContinueTick,
    BreakLoop,
    ReturnOutcome,
};

struct AimTickState {
    double iter_start_t = 0.0;
    Image frame;
    ImageView fv;
    // 声明在 frame 之后确保析构先解绑线程局部 ScopedFramePerception 再释放 frame 内存，杜绝悬空视图。
    std::optional<perception::onnx::ScopedFramePerception> fp_scope;
    double now = 0.0;
    BobberHit bh{};
    double cur_fx = 0.0;
    double cur_fy = 0.0;
    double aim_tx = 0.0;
    double aim_ty = 0.0;
    Point active_bobber_center{};
    double fish_sp_720 = 0.0;
    double intercept_reticle_speed_720 = 260.0;
    double d_body_720 = 1e9;
    double d_center_720 = 1e9;
    double p_solid_now = 0.0;
    bool reticle_solid_verified = false;
};

// task_fishing_aim.cpp 内部单例访问器（避免多 TU 重复定义全局校准器或测试钩子）。
CastAdaptiveCalibrator& reticle_aim_calib();
BobberHit invoke_bobber_detect(TaskContext& ctx, const ImageView& fv, std::optional<Point> pred,
                               const ReticleClassifierAI* reticle_ai, bool use_onnx);
void seed_v037_session_gain(int frame_w, int frame_h, int phys_short_side, int eff_dpi,
                            double default_gain, double& out_kx, double& out_ky, bool& out_has_prior);
void commit_v037_session_gain_hit(int frame_w, int frame_h, int phys_short_side, int eff_dpi,
                                  double default_gain, double kx, bool obs_x, double ky, bool obs_y);

// 零堆分配紧凑局部灰度 ZNCC 鱼影追踪器（固定 24x16 网格、2px 步长覆盖 48x32px@720p 鱼影及水体轮廓边界）。
// 仅在两次 ONNX ROI 重锚定之间（非终审 hit_refine/verify、连续纯追踪 <=4 步、距上次 ONNX 确认 <0.35s）运行：
// 在预测点周围 ±24px(720p) 先粗(3px)后精(1px)搜索，仅在 zncc>=0.78、模板/候选方差充足且落点在有效区内时接受。
struct LocalFishZnccTracker {
    static constexpr int kTplW = 24;
    static constexpr int kTplH = 16;
    static constexpr int kSampleStep720 = 2;
    static constexpr int kTplSpanX = (kTplW - 1) * kSampleStep720 + 1; // 47
    static constexpr int kTplSpanY = (kTplH - 1) * kSampleStep720 + 1; // 31
    static constexpr std::size_t kTplSize = static_cast<std::size_t>(kTplW * kTplH);
    static constexpr int kSearchRadius720 = 24;
    static constexpr int kCoarseStep720 = 3;
    static constexpr int kFineHalfWin720 = 2;
    static constexpr int kBufW = 2 * kSearchRadius720 + kTplSpanX; // 95
    static constexpr int kBufH = 2 * kSearchRadius720 + kTplSpanY; // 79
    static constexpr std::size_t kBufSize = static_cast<std::size_t>(kBufW * kBufH);
    static constexpr int kMaxPureTrackSteps = 4;
    static constexpr double kMaxPureTrackAgeS = 0.35;
    static constexpr double kMinTrackIntervalS = 0.033;
    static constexpr double kMinZnccScore = 0.78;
    static constexpr double kMinVariance = 25.0; // 标准差 >= 5.0 灰阶，拒绝平坦水面/纯色帧

    struct TrackResult {
        bool accepted = false;
        Point pos{};
        double zncc = -1.0;
    };

    std::array<float, kTplSize> tpl_zero_mean_{};
    double tpl_norm_ = 0.0;
    double template_scale_ = 1.0;
    double last_onnx_confirm_s_ = -1e9;
    Point last_anchor_{};
    int pure_track_steps_ = 0;
    bool valid_ = false;

    static std::uint8_t sample_luma_u8(const ImageView& frame_bgr, int x, int y) noexcept {
        const std::uint8_t* p = frame_bgr.ptr(x, y);
        return static_cast<std::uint8_t>((p[0] * 29 + p[1] * 150 + p[2] * 77) >> 8);
    }

    void invalidate() noexcept {
        tpl_norm_ = 0.0;
        last_onnx_confirm_s_ = -1e9;
        last_anchor_ = {};
        pure_track_steps_ = 0;
        valid_ = false;
    }

    [[nodiscard]] bool valid() const noexcept { return valid_; }
    [[nodiscard]] int pure_track_steps() const noexcept { return pure_track_steps_; }
    [[nodiscard]] double last_onnx_confirm_s() const noexcept { return last_onnx_confirm_s_; }
    [[nodiscard]] Point last_anchor() const noexcept { return last_anchor_; }

    [[nodiscard]] bool can_pure_track(double now_s) const noexcept {
        if (!valid_ || pure_track_steps_ >= kMaxPureTrackSteps) {
            return false;
        }
        const double age_s = now_s - last_onnx_confirm_s_;
        return age_s >= 0.0 && age_s < kMaxPureTrackAgeS;
    }

    // 由 ONNX 确认鱼影时采样初始化/刷新模板并重置纯追踪计数。
    bool capture(const ImageView& frame_bgr, Point center_pt, double scale, double now_s) noexcept {
        invalidate();
        if (frame_bgr.empty() || frame_bgr.channels() < 3) {
            return false;
        }
        const double s = std::max(0.25, scale);
        const int fw = frame_bgr.width();
        const int fh = frame_bgr.height();

        std::array<double, kTplSize> raw{};
        double sum = 0.0;
        for (int ty = 0; ty < kTplH; ++ty) {
            const int sy = center_pt.y + static_cast<int>(std::lround((ty - kTplH / 2) * kSampleStep720 * s));
            if (sy < 0 || sy >= fh) {
                return false;
            }
            for (int tx = 0; tx < kTplW; ++tx) {
                const int sx = center_pt.x + static_cast<int>(std::lround((tx - kTplW / 2) * kSampleStep720 * s));
                if (sx < 0 || sx >= fw) {
                    return false;
                }
                const double g = static_cast<double>(sample_luma_u8(frame_bgr, sx, sy));
                raw[static_cast<std::size_t>(ty * kTplW + tx)] = g;
                sum += g;
            }
        }
        const double mean = sum / static_cast<double>(kTplSize);
        double var_sum = 0.0;
        for (std::size_t i = 0; i < kTplSize; ++i) {
            const double zm = raw[i] - mean;
            tpl_zero_mean_[i] = static_cast<float>(zm);
            var_sum += zm * zm;
        }
        if (var_sum < kMinVariance * static_cast<double>(kTplSize)) {
            return false;
        }
        tpl_norm_ = std::sqrt(var_sum);
        template_scale_ = s;
        last_onnx_confirm_s_ = now_s;
        last_anchor_ = center_pt;
        pure_track_steps_ = 0;
        valid_ = true;
        return true;
    }

    // 在预测点周围 ±24px(720p) 先粗(3px)后精(1px)搜索；失败时自动失效以便立即回退 ONNX ROI 重锚定。
    [[nodiscard]] TrackResult track(const ImageView& frame_bgr,
                                    Point pred_pt,
                                    double scale,
                                    const Rect& valid_rect,
                                    double now_s) noexcept {
        TrackResult out{};
        if (!can_pure_track(now_s) || frame_bgr.empty() || frame_bgr.channels() < 3) {
            return out;
        }
        const double s = std::max(0.25, scale);
        if (std::abs(s - template_scale_) > 1e-3 || tpl_norm_ <= 1e-6) {
            invalidate();
            return out;
        }
        const int fw = frame_bgr.width();
        const int fh = frame_bgr.height();

        // 将 95x79 规范搜索窗灰度一次搬入栈缓冲，保证 2px 步长粗/精搜索 L1 连续访存。
        std::array<int, kBufW> xs{};
        std::array<int, kBufH> ys{};
        std::array<std::uint8_t, kBufSize> patch_luma{};
        const int half_buf_x = kSearchRadius720 + (kTplW / 2) * kSampleStep720; // 48
        const int half_buf_y = kSearchRadius720 + (kTplH / 2) * kSampleStep720; // 40
        for (int gx = 0; gx < kBufW; ++gx) {
            xs[static_cast<std::size_t>(gx)] = pred_pt.x + static_cast<int>(std::lround((gx - half_buf_x) * s));
        }
        for (int gy = 0; gy < kBufH; ++gy) {
            ys[static_cast<std::size_t>(gy)] = pred_pt.y + static_cast<int>(std::lround((gy - half_buf_y) * s));
        }
        for (int gy = 0; gy < kBufH; ++gy) {
            const int sy = ys[static_cast<std::size_t>(gy)];
            if (sy < 0 || sy >= fh) {
                continue;
            }
            const std::uint8_t* row = frame_bgr.row(sy);
            const int ch = frame_bgr.channels();
            const std::size_t row_off = static_cast<std::size_t>(gy * kBufW);
            for (int gx = 0; gx < kBufW; ++gx) {
                const int sx = xs[static_cast<std::size_t>(gx)];
                if (sx < 0 || sx >= fw) {
                    continue;
                }
                const std::uint8_t* p = row + sx * ch;
                patch_luma[row_off + static_cast<std::size_t>(gx)] =
                    static_cast<std::uint8_t>((p[0] * 29 + p[1] * 150 + p[2] * 77) >> 8);
            }
        }

        const double min_patch_var_sum = kMinVariance * static_cast<double>(kTplSize);
        const double inv_n = 1.0 / static_cast<double>(kTplSize);
        auto eval_offset = [&](int dx_720, int dy_720) noexcept -> double {
            const int bx = dx_720 + kSearchRadius720;
            const int by = dy_720 + kSearchRadius720;
            if (xs[static_cast<std::size_t>(bx)] < 0 ||
                xs[static_cast<std::size_t>(bx + kTplSpanX - 1)] >= fw ||
                ys[static_cast<std::size_t>(by)] < 0 ||
                ys[static_cast<std::size_t>(by + kTplSpanY - 1)] >= fh) {
                return -2.0;
            }
            std::uint32_t sum_p = 0u;
            std::uint32_t sum_p2 = 0u;
            double dot = 0.0;
            for (int ty = 0; ty < kTplH; ++ty) {
                const std::size_t buf_off =
                    static_cast<std::size_t>((by + ty * kSampleStep720) * kBufW + bx);
                const std::size_t tpl_off = static_cast<std::size_t>(ty * kTplW);
                for (int tx = 0; tx < kTplW; ++tx) {
                    const std::uint32_t pv =
                        patch_luma[buf_off + static_cast<std::size_t>(tx * kSampleStep720)];
                    sum_p += pv;
                    sum_p2 += pv * pv;
                    dot += static_cast<double>(pv) *
                           static_cast<double>(tpl_zero_mean_[tpl_off + static_cast<std::size_t>(tx)]);
                }
            }
            const double var_sum =
                static_cast<double>(sum_p2) - static_cast<double>(sum_p) * static_cast<double>(sum_p) * inv_n;
            if (var_sum < min_patch_var_sum) {
                return -2.0;
            }
            return dot / (tpl_norm_ * std::sqrt(var_sum));
        };

        int best_dx = 0;
        int best_dy = 0;
        double best_score = -2.0;
        for (int dy = -kSearchRadius720; dy <= kSearchRadius720; dy += kCoarseStep720) {
            for (int dx = -kSearchRadius720; dx <= kSearchRadius720; dx += kCoarseStep720) {
                const double sc = eval_offset(dx, dy);
                if (sc > best_score) {
                    best_score = sc;
                    best_dx = dx;
                    best_dy = dy;
                }
            }
        }
        const int coarse_dx = best_dx;
        const int coarse_dy = best_dy;
        for (int dy = std::max(-kSearchRadius720, coarse_dy - kFineHalfWin720);
             dy <= std::min(kSearchRadius720, coarse_dy + kFineHalfWin720); ++dy) {
            for (int dx = std::max(-kSearchRadius720, coarse_dx - kFineHalfWin720);
                 dx <= std::min(kSearchRadius720, coarse_dx + kFineHalfWin720); ++dx) {
                if (dx == coarse_dx && dy == coarse_dy) {
                    continue;
                }
                const double sc = eval_offset(dx, dy);
                if (sc > best_score) {
                    best_score = sc;
                    best_dx = dx;
                    best_dy = dy;
                }
            }
        }

        out.zncc = best_score;
        const int out_x = pred_pt.x + static_cast<int>(std::lround(best_dx * s));
        const int out_y = pred_pt.y + static_cast<int>(std::lround(best_dy * s));
        const bool in_valid_rect =
            valid_rect.empty()
                ? (out_x >= 0 && out_x < fw && out_y >= 0 && out_y < fh)
                : (out_x >= valid_rect.x && out_x < valid_rect.x + valid_rect.w &&
                   out_y >= valid_rect.y && out_y < valid_rect.y + valid_rect.h);
        if (best_score < kMinZnccScore || !in_valid_rect) {
            invalidate();
            return out;
        }
        out.accepted = true;
        out.pos = Point{out_x, out_y};
        last_anchor_ = out.pos;
        ++pure_track_steps_;
        return out;
    }
};

struct AimSession {
    static constexpr double kInFlightMoveExpireS = 0.35;
    static constexpr std::size_t kMaxInFlightMoves = 4;

    double max_stick_radius_720 = 420.0;

    TaskContext& ctx;
    Point target_xy;
    double fallback_hold_s = 0.28;
    double timeout_s = 4.0;
    bool strict_hit = true;
    bool guard_competitor = false;
    ImageView canal_mask_small;
    const std::function<std::vector<FishShadow>(const ImageView&)>& live_fish_detect_fn;
    std::optional<std::pair<double, double>> initial_fish_velocity;
    CastStrategy cast_strategy = CastStrategy::MobileRefined;
    const LocalFishDetectFn& local_fish_detect_fn;
    const std::function<bool(const ImageView&, Point)>& authorize_release;
    bool use_onnx = true;
    std::optional<Point> player_feet;
    bool coastal_patrol = false;
    bool guard_lower_left = false;
    int lower_left_lost_frames = 0;

    AimCastOutcome res{};
    PondHotTuningProfile hot{};
    CastStrategyProfile prof{};
    AimVerifyStepProfile verify_step_prof{};
    double eff_v037_first_jump_frac = 0.85, eff_v037_min_solid_conf = 0.58, eff_v037_occluded_max_dist_720 = 56.0;
    bool eff_v037_require_real_fish = true;
    double eff_v037_release_max_drift_720 = 12.0, eff_v037_nudge_settle_s = 0.12;
    double eff_v037_release_max_dist_720 = 36.0, eff_v037_micro_sweep_step_720 = 14.0, eff_loop_sleep_s = 0.06;

    Point cast_pt{};
    double s = 1.0;
    int frame_w = 1280, frame_h = 720, phys_short_side = 720, eff_dpi = 320;
    double default_gain = 1.0;
    CastCalibrationStore calib_store;
    const CastCalibrationStore* calib_store_ptr = nullptr;
    bool use_online_calib = true;
    double cast_kx = 1.0, cast_ky = 1.0;
    bool v037_has_session_prior = false, v037_ever_clipped = false;
    bool cast_gain_calibrated = false, cast_kx_axis_obs = false, cast_ky_axis_obs = false, trial_finalized = false;
    std::optional<Point> v037_origin_bobber;
    AimPhaseTelemetry telem{};

    int safe_x0 = 0, safe_y0 = 0, safe_x1 = 0, safe_y1 = 0;
    int drag_x0 = 0, drag_y0 = 0, drag_x1 = 0, drag_y1 = 0, cur_ax = 0, cur_ay = 0;
    const ReticleClassifierAI* reticle_ai = nullptr;
    double down_ts = 0.0, started = 0.0, last_stamina_ocr_t = 0.0, stick_x = 0.0, stick_y = 0.0;
    double prev_bobber_scale = 1.0, last_sent_dx = 0.0, last_sent_dy = 0.0;
    std::optional<Point> prev_bobber, direct_settle_prev_pt, direct_start_bobber, direct_target_pt;
    std::optional<double> direct_settle_prev_gap_720;
    std::deque<InFlightStickMove> in_flight_moves;

    bool has_live_fish_fn = false, direct_pending = false, v034_first_miss_jump_done = false, fast_jump_done = false;
    double fast_jump_ts = -1.0;
    bool fast_jump_was_clipped = false;
    int motion_clamp_streak = 0, edge_clamp_streak = 0, reachability_clamp_streak = 0, aim_loop_frames = 0;
    double persistent_clamp_since_s = -1.0, persistent_clamp_best_dist_720 = 1e9;
    int dist_stall_streak = 0, solid_center_nudges = 0, v037_jump_resets = 0, v037_verify_cooldown_frames = 0;
    int v037_occluded_reject_streak = 0, v037_far_release_rejects = 0, direct_settle_samples = 0;
    int hit_confirm_streak = 0, miss_center_streak = 0, static_rock_miss_streak = 0, ai_dashed_center_streak = 0;
    int v040_dashed_target_streak = 0, v040_dashed_near_total = 0, v040_dir_flips = 0;
    bool v040_has_prev_angle = false, v040_orbit_hold_used = false, has_prev_aim_err = false;
    double v040_prev_angle_rad = 0.0, v040_orbit_angle_rad = 0.0, prev_aim_ex = 0.0, prev_aim_ey = 0.0;
    int near_miss_streak = 0, v037_occluded_sweep_steps = 0, hit_refine_ticks = 0, lost_hit_recover_tries = 0;
    int none_streak = 0, dbg_none_frames = 0, dbg_aim_frames = 0, red_streak = 0, fish_miss_ticks = 0, micro_idx = 0;
    double last_bobber_step_720 = 0.0, best_stall_dist_720 = 1e9, last_d_body_720 = 1e9, hit_refine_started_s = -1.0;
    double best_hit_sx = 0.0, best_hit_sy = 0.0, best_hit_d = 1e9, best_hit_t = -1.0, red_started_s = -1.0;
    double last_ai_log_t = 0.0, last_fish_sync_t = 0.0, last_real_fish_obs_t = 0.0;
    double last_aim_ring_yolo_t = -1e9;
    bool direct_settling = false, last_step_was_direct = false, last_step_boundary_clipped = false;
    bool reticle_ever_seen = false;
    double first_reticle_seen_t = -1.0;
    bool knob_red_ever_seen = false;
    double last_knob_red_pixels_720 = 0.0;
    bool knob_red_rescue_tried = false;
    double knob_red_rescue_started_s = -1.0;
    double knob_red_rescue_initial_px_720 = 0.0;
    bool dragged_red_pullback_tried = false;
    double dragged_red_pullback_started_s = -1.0;
    int recheck_center_nudge_count = 0;
    bool dashed_cancel_abort = false, zero_detect_nudged = false;
    bool zero_detect_repressed = false, zero_detect_cast_dropped = false;
    double zero_detect_drop_ts = -1.0;
    bool last_sync_saw_fish = true, first_live_snap = true;
    bool ever_saw_real_fish = true, capture_aborted = false;
    BobberState last_seen_state = BobberState::None, last_logged_state = BobberState::None;
    FishTrajectoryTracker tracker;
    FishShadowTracker kalman_tracker;
    AimOriginAnchorGuard origin_guard;
    AimEarlyStopGuard early_stop_guard;
    LocalFishZnccTracker zncc_tracker;
    std::uint64_t aim_target_id = 1u;
    bool stale_micro_probe_active = false;
    int stale_micro_probe_steps = 0;
    bool early_stopped = false;
    std::string early_stop_reason;
    bool loop_timed_out = false;
    perception::FramePerception aim_fp{};
    std::uint64_t aim_frame_seq = 0;
    // 纯视觉低体力 2 帧防抖状态与最近一次视觉诊断快照（防雪地/水面单帧反光误触 abort_stamina）。
    int visual_stamina_streak = 0;
    std::uint64_t last_visual_stamina_frame_seq = 0;
    const std::uint8_t* last_visual_stamina_frame_ptr = nullptr;
    FoodStatus last_stamina_food_status{};
    bool has_last_stamina_food_status = false;
    services::EatTriggerSource pending_stamina_trigger = services::EatTriggerSource::None;

    AimSession(TaskContext& ctx_in, Point target_xy_in, double fallback_hold_s_in, double timeout_s_in,
               bool strict_hit_in, bool guard_competitor_in, const ImageView& canal_mask_small_in,
               const std::function<std::vector<FishShadow>(const ImageView&)>& live_fish_detect_fn_in,
               std::optional<std::pair<double, double>> initial_fish_velocity_in,
               CastStrategy cast_strategy_in, const LocalFishDetectFn& local_fish_detect_fn_in,
               const std::function<bool(const ImageView&, Point)>& authorize_release_in,
               bool use_onnx_in, std::optional<Point> player_feet_in = std::nullopt,
               bool coastal_patrol_in = false);

    // 瞄准主循环定周期下限（1/14s ≈ 71.4ms，严格封顶 14 Hz，落于 12–15 Hz），
    // 确保 ZNCC 跳过 fish_det 推理后不会反向推高 screencap() 抓帧率。
    static constexpr double kAimMinLoopPeriodS = 1.0 / 14.0;

    double active_kx() const noexcept;
    double active_ky() const noexcept;
    void pace_aim_tick(double iter_start_t, double desired_period_s) const {
        const double floor_s = (hot.aim_min_loop_period_ms >= 20.0)
                                   ? std::clamp(hot.aim_min_loop_period_ms * 0.001, 0.020, kAimMinLoopPeriodS)
                                   : kAimMinLoopPeriodS;
        const double target_period_s = std::max(floor_s, desired_period_s);
        detail::sleep_until_deadline(ctx.clock, iter_start_t + target_period_s);
    }
    bool is_stick_pinned_at_drag_edge() const noexcept {
        return cur_ax <= drag_x0 + 2 || cur_ax >= drag_x1 - 2 ||
               cur_ay <= drag_y0 + 2 || cur_ay >= drag_y1 - 2;
    }
    void finalize_trial(bool hit_cast_success, std::string_view reason);
    void push_in_flight(double dx, double dy, double ts);
    void clear_in_flight() noexcept { in_flight_moves.clear(); }
    void reset_direct_settling(bool clear_anchor = true) noexcept;
    BobberHit detect_bobber_now(const ImageView& fv, std::optional<Point> pred);
    bool observe_visual_stamina_frame(const ImageView& fv, const FoodStatus& fst, std::uint64_t frame_seq);
    bool check_aim_toasts(const ImageView& fv, bool allow_ocr, bool* out_cast_rejected,
                          bool skip_food_inspect = false);
    Result<Image> capture_aim_frame();
    AimCastOutcome finish_hit_cast(Point bobber, Image frame, bool already_verified = false);
    AimCastOutcome abort_stamina(const Image& frame,
                                 services::EatTriggerSource trigger = services::EatTriggerSource::None);
    AimCastOutcome abort_cast_rejected(const Image& frame, bool already_invalid,
                                       bool early_knob_abort = false, double knob_red_px_720 = -1.0);
    bool commit_stick_move(int ax, int ay, double ts);
    bool try_commit_anti_windup_nudge(double err_dx_720, double err_dy_720, double kx, double ky,
                                      double max_step_720, double min_delta_720, double ts);
    std::pair<double, double> compute_lead_offset_720(double lead_t, double cap_720) const;
    VerifyFishScan scan_fishes_for_verify(const std::vector<FishShadow>& list, Point ref_pt, bool split_nearby) const;
    void apply_relocated_fish(AimTickState& ts, const FishShadow& rel, double rnow,
                              bool allow_predictive_lead, bool strict_v040_jump = false);
    bool is_verified_solid_reticle_at(const BobberHit& h, double ref_dist_720) const noexcept;
    bool is_verified_solid_reticle(const BobberHit& h, double d_body_720) const noexcept {
        return is_verified_solid_reticle_at(h, d_body_720);
    }
    bool is_inner_shore_near_feet(Point bob_pt, Point fish_pt, double bob_fish_d_720) const noexcept;

    // 挽救与零检出辅助（aim_recovery_helpers.cpp）
    bool move_stick_with_3step_ramp(int target_ax, int target_ay, double step_sleep_s = 0.012);
    AimFlow handle_knob_red_invalid(AimTickState& ts, const BobberDetector::CastKnobRedCheck& knob_red);
    AimFlow handle_zero_detect_none(AimTickState& ts);

    // 退出复核与 Run 82 红球取消状态机（aim_exit_cancel.cpp）
    void cancel_cast(bool already_invalid = false, double knob_red_pixels_720_hint = -1.0);
    bool finalize_exit_release_or_cancel();

    // 三个主阶段（aim_observe_step.cpp / aim_verify_step.cpp / aim_verify_classic.cpp / aim_steer_step.cpp）
    AimFlow run_observe_and_sync_step(AimTickState& ts);
    AimFlow run_hit_verify_step(AimTickState& ts);
    AimFlow run_hit_verify_classic_fallback(AimTickState& ts);
    AimFlow run_steer_step(AimTickState& ts);
    AimCastOutcome run();
};

} // namespace petit::aim_internal
