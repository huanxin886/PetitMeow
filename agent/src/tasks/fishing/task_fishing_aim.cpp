#include "petit/tasks_v2.hpp"
#include "../task_internal.hpp"
#include "aim/aim_session.hpp"
#include "core/fishing_core.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "petit/cast_calibration.hpp"
#include "petit/common/input/input_guards.hpp"
#include "petit/common/runtime/telemetry.hpp"
#include "petit/fish_tracker.hpp"
#include "petit/fishing_funnel.hpp"
#include "petit/virtual_joystick.hpp"

namespace petit {

namespace {

// 必须跨抛竿/跨任务调用保留：内部严格隔离单竿临时倍率与 5-sample 滚动中位数稳定倍率，
// 并按 (strategy, width, height) 持久化至可写 overrides 缓存目录。
CastAdaptiveCalibrator g_reticle_aim_calib;

// Round 21: v037 纯内存会话级各向异性增益先验（不落盘、按分辨率与物理规格隔离、仅由干净 HitCast 轴观测喂入）。
class V037SessionGainPrior {
public:
    struct Seed {
        double kx = 1.72;
        double ky = 1.72;
        bool has_x = false;
        bool has_y = false;
    };

    void reset() {
        key_w_ = key_h_ = key_short_ = key_dpi_ = 0;
        win_x_.clear();
        win_y_.clear();
    }

    Seed seed_for_cast(int w, int h, int short_side, int dpi, double default_gain) {
        ensure_key(w, h, short_side, dpi);
        const double lo_x = std::max(1.05, default_gain * 0.62);
        const double lo_y = std::min(0.45, default_gain * 0.30);
        const double hi_x = default_gain * 1.05;
        const double hi_y = default_gain * 0.95;
        Seed out{default_gain, default_gain, false, false};
        if (!win_x_.empty()) {
            out.kx = std::clamp(median_of(win_x_), lo_x, hi_x);
            out.has_x = true;
        }
        if (!win_y_.empty()) {
            out.ky = std::clamp(median_of(win_y_), lo_y, hi_y);
            out.has_y = true;
        }
        return out;
    }

    void commit_hit(int w, int h, int short_side, int dpi, double default_gain,
                    double kx, bool obs_x, double ky, bool obs_y) {
        ensure_key(w, h, short_side, dpi);
        const double lo_x = std::max(1.05, default_gain * 0.62);
        const double lo_y = std::min(0.45, default_gain * 0.30);
        const double max_accept_x = default_gain * 1.15;
        const double max_accept_y = default_gain * 1.05;
        const double hi_x = default_gain * 1.05;
        const double hi_y = default_gain * 0.95;
        if (obs_x && std::isfinite(kx) && kx >= lo_x && kx <= max_accept_x) {
            push_sample(win_x_, std::clamp(kx, lo_x, hi_x));
        }
        if (obs_y && std::isfinite(ky) && ky >= lo_y && ky <= max_accept_y) {
            push_sample(win_y_, std::clamp(ky, lo_y, hi_y));
        }
    }

private:
    static constexpr std::size_t kWindow = 5;
    int key_w_ = 0;
    int key_h_ = 0;
    int key_short_ = 0;
    int key_dpi_ = 0;
    std::deque<double> win_x_;
    std::deque<double> win_y_;

    void ensure_key(int w, int h, int short_side, int dpi) {
        if (w != key_w_ || h != key_h_ || short_side != key_short_ || dpi != key_dpi_) {
            key_w_ = w;
            key_h_ = h;
            key_short_ = short_side;
            key_dpi_ = dpi;
            win_x_.clear();
            win_y_.clear();
        }
    }

    static void push_sample(std::deque<double>& dq, double v) {
        if (dq.size() >= kWindow) dq.pop_front();
        dq.push_back(v);
    }

    static double median_of(const std::deque<double>& dq) {
        std::array<double, kWindow> tmp{};
        const std::size_t n = std::min(dq.size(), kWindow);
        for (std::size_t i = 0; i < n; ++i) {
            const double val = dq[i];
            std::size_t j = i;
            while (j > 0 && tmp[j - 1] > val) {
                tmp[j] = tmp[j - 1];
                --j;
            }
            tmp[j] = val;
        }
        if (n == 0) return 0.0;
        if (n % 2 == 1) return tmp[n / 2];
        return 0.5 * (tmp[n / 2 - 1] + tmp[n / 2]);
    }
};

V037SessionGainPrior g_v037_session_gain;

using BobberDetectHookFn =
    std::function<BobberHit(const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*)>;
BobberDetectHookFn g_bobber_detect_test_hook;

[[maybe_unused]] const char* aim_status_str(AimCastStatus st) noexcept {
    switch (st) {
    case AimCastStatus::HitCast: return "hit_cast";
    case AimCastStatus::Released: return "released";
    case AimCastStatus::Cancelled: return "cancelled";
    case AimCastStatus::Clamped: return "clamped";
    case AimCastStatus::CastRejected: return "rejected";
    case AimCastStatus::CompetitorAborted: return "competitor";
    case AimCastStatus::StaminaExhausted: return "stamina";
    case AimCastStatus::CaptureFailed: return "capture_failed";
    case AimCastStatus::Stopped: return "stopped";
    }
    return "unknown";
}

} // namespace

namespace detail {

void set_bobber_detect_test_hook(BobberDetectHookFn hook) {
    g_bobber_detect_test_hook = std::move(hook);
}

void reset_reticle_aim_calib_for_test(double kx, double ky, int n) {
    g_reticle_aim_calib.reset_for_test(kx, ky, n);
    g_v037_session_gain.reset();
}

std::tuple<double, double, int> get_reticle_aim_calib_for_test() {
    return {g_reticle_aim_calib.stable_kx(),
            g_reticle_aim_calib.stable_ky(),
            g_reticle_aim_calib.total_samples()};
}

int get_flick_overshoots_for_test() {
    return g_reticle_aim_calib.flick_overshoots();
}

} // namespace detail

bool has_effective_bobber_detector(const TaskContext& ctx) noexcept {
    if (static_cast<bool>(g_bobber_detect_test_hook)) {
        return true;
    }
    return ctx.vision != nullptr && ctx.vision->bobber.has_templates();
}

namespace aim_internal {

CastAdaptiveCalibrator& reticle_aim_calib() {
    return g_reticle_aim_calib;
}

BobberHit invoke_bobber_detect(TaskContext& ctx,
                               const ImageView& fv,
                               std::optional<Point> pred,
                               const ReticleClassifierAI* reticle_ai,
                               bool use_onnx) {
    return g_bobber_detect_test_hook
               ? g_bobber_detect_test_hook(fv, *ctx.mapper, pred, reticle_ai)
               : ctx.vision->bobber.detect(fv, *ctx.mapper, pred, reticle_ai, use_onnx);
}

void seed_v037_session_gain(int frame_w,
                            int frame_h,
                            int phys_short_side,
                            int eff_dpi,
                            double default_gain,
                            double& out_kx,
                            double& out_ky,
                            bool& out_has_prior) {
    const auto sd = g_v037_session_gain.seed_for_cast(frame_w, frame_h, phys_short_side, eff_dpi, default_gain);
    out_kx = sd.kx;
    out_ky = sd.ky;
    out_has_prior = sd.has_x || sd.has_y;
}

void commit_v037_session_gain_hit(int frame_w,
                                  int frame_h,
                                  int phys_short_side,
                                  int eff_dpi,
                                  double default_gain,
                                  double kx,
                                  bool obs_x,
                                  double ky,
                                  bool obs_y) {
    g_v037_session_gain.commit_hit(frame_w, frame_h, phys_short_side, eff_dpi, default_gain,
                                   kx, obs_x, ky, obs_y);
}

AimSession::AimSession(TaskContext& ctx_in,
                       Point target_xy_in,
                       double fallback_hold_s_in,
                       double timeout_s_in,
                       bool strict_hit_in,
                       bool guard_competitor_in,
                       const ImageView& canal_mask_small_in,
                       const std::function<std::vector<FishShadow>(const ImageView&)>& live_fish_detect_fn_in,
                       std::optional<std::pair<double, double>> initial_fish_velocity_in,
                       CastStrategy cast_strategy_in,
                       const LocalFishDetectFn& local_fish_detect_fn_in,
                       const std::function<bool(const ImageView&, Point)>& authorize_release_in,
                       bool use_onnx_in)
    : ctx(ctx_in),
      target_xy(target_xy_in),
      fallback_hold_s(fallback_hold_s_in),
      timeout_s(timeout_s_in),
      strict_hit(strict_hit_in),
      guard_competitor(guard_competitor_in),
      canal_mask_small(canal_mask_small_in),
      live_fish_detect_fn(live_fish_detect_fn_in),
      initial_fish_velocity(std::move(initial_fish_velocity_in)),
      cast_strategy(cast_strategy_in),
      local_fish_detect_fn(local_fish_detect_fn_in),
      authorize_release(authorize_release_in),
      use_onnx(use_onnx_in),
      prof(resolve_cast_strategy_profile(cast_strategy_in)),
      aim_tuning(prof.fast_damped_first_jump ? resolve_effective_pier_tuning(PierBypassTuningConfig{})
                                             : PierBypassTuningConfig{}),
      eff_v037_first_jump_frac(prof.fast_damped_first_jump
                                   ? std::clamp(aim_tuning.v037_first_jump_frac, 0.50, 0.96)
                                   : prof.fast_first_jump_frac),
      eff_v037_min_solid_conf(prof.fast_damped_first_jump
                                  ? std::clamp(aim_tuning.v037_min_solid_conf, 0.40, 0.85)
                                  : prof.min_solid_conf),
      eff_v037_occluded_max_dist_720(prof.fast_damped_first_jump
                                         ? std::clamp(aim_tuning.v037_occluded_max_dist_720, 18.0, 140.0)
                                         : prof.occluded_max_dist_720),
      eff_v037_require_real_fish(prof.fast_damped_first_jump ? aim_tuning.v037_require_real_fish_obs
                                                             : prof.require_real_fish_obs_for_occluded),
      eff_v037_release_max_drift_720(prof.fast_damped_first_jump
                                         ? std::clamp(aim_tuning.v037_release_max_drift_720, 4.0, 36.0)
                                         : prof.release_max_drift_720),
      eff_v037_nudge_settle_s(prof.fast_damped_first_jump
                                  ? std::clamp(aim_tuning.v037_nudge_settle_s, 0.04, 0.30)
                                  : prof.nudge_settle_s),
      eff_v037_release_max_dist_720(prof.fast_damped_first_jump
                                        ? std::clamp(aim_tuning.v037_release_max_dist_720, 12.0, 60.0)
                                        : prof.release_max_dist_720),
      eff_v037_micro_sweep_step_720(prof.fast_damped_first_jump
                                        ? std::clamp(aim_tuning.v037_micro_sweep_step_720, 6.0, 30.0)
                                        : prof.micro_sweep_step_720),
      eff_loop_sleep_s(prof.loop_sleep_s),
      cast_pt(ctx_in.mapper->cast_stick_center()),
      s(std::max(0.25, ctx_in.mapper->scale())),
      frame_w(std::max(1, ctx_in.mapper->frame_width())),
      frame_h(std::max(1, ctx_in.mapper->frame_height())),
      phys_short_side(resolve_display_short_side(frame_h)),
      eff_dpi(resolve_display_dpi(phys_short_side)),
      default_gain(reticle_radial_gain_720(phys_short_side, eff_dpi)),
      calib_store(CastCalibrationStore::resolve_cache_path(ctx_in)),
      calib_store_ptr(calib_store.has_path() ? &calib_store : nullptr),
      use_online_calib(!prof.use_fixed_nominal_gain),
      cast_kx(default_gain),
      cast_ky(default_gain),
      has_live_fish_fn(static_cast<bool>(live_fish_detect_fn_in) || static_cast<bool>(local_fish_detect_fn_in)) {
    const CastCalibrationKey calib_key =
        CastCalibrationKey::make(cast_strategy, frame_w, frame_h, phys_short_side, eff_dpi);
    if (use_online_calib) {
        g_reticle_aim_calib.begin_cast(calib_key, default_gain, default_gain, calib_store_ptr);
    } else if (prof.fast_damped_first_jump) {
        seed_v037_session_gain(frame_w, frame_h, phys_short_side, eff_dpi, default_gain,
                               cast_kx, cast_ky, v037_has_session_prior);
    }
    telem.aim_started_s = ctx.clock->now_s();
    const Rect safe = ctx.mapper->safe_rect();
    safe_x0 = std::clamp(safe.x, 0, frame_w - 1);
    safe_y0 = std::clamp(safe.y, 0, frame_h - 1);
    safe_x1 = std::clamp(safe.right() - 1, safe_x0, frame_w - 1);
    safe_y1 = std::clamp(safe.bottom() - 1, safe_y0, frame_h - 1);
    reticle_ai = (use_onnx && ctx.coastal_ai != nullptr && ctx.coastal_ai->reticle.ready())
                     ? &ctx.coastal_ai->reticle
                     : nullptr;
}

double AimSession::active_kx() const noexcept {
    return use_online_calib ? g_reticle_aim_calib.live_kx() : cast_kx;
}

double AimSession::active_ky() const noexcept {
    return use_online_calib ? g_reticle_aim_calib.live_ky() : cast_ky;
}

void AimSession::finalize_trial(bool hit_cast_success, std::string_view reason) {
    if (trial_finalized) return;
    trial_finalized = true;
    if (use_online_calib) {
        (void)g_reticle_aim_calib.commit_cast(hit_cast_success, ctx.should_stop(), reason, calib_store_ptr);
    }
}

void AimSession::push_in_flight(double dx, double dy, double ts) {
    if (std::hypot(dx, dy) < 1.0) return;
    if (in_flight_moves.size() >= kMaxInFlightMoves) {
        in_flight_moves.pop_front();
    }
    in_flight_moves.push_back(InFlightStickMove{dx, dy, ts});
}

void AimSession::reset_direct_settling(bool clear_anchor) noexcept {
    direct_settling = false;
    direct_settle_prev_pt.reset();
    direct_settle_prev_gap_720.reset();
    if (clear_anchor) {
        direct_start_bobber.reset();
        direct_target_pt.reset();
    }
}

BobberHit AimSession::detect_bobber_now(const ImageView& fv, std::optional<Point> pred) {
    const double t0 = ctx.clock->now_s();
    BobberHit out = invoke_bobber_detect(ctx, fv, pred, reticle_ai, use_onnx);
    const double dt_ms = std::max(0.0, (ctx.clock->now_s() - t0) * 1000.0);
    telem.bobber_ms += dt_ms;
    ++telem.bobber_calls;
    if (auto* f = active_fishing_funnel(); f && dt_ms > 0.0) {
        f->record_stage_ms(FunnelStage::Recognition, dt_ms);
    }
    return out;
}

bool AimSession::check_aim_toasts(const ImageView& fv, bool allow_ocr, bool* out_cast_rejected) {
    if (out_cast_rejected) *out_cast_rejected = false;
    if (ctx.food != nullptr) {
        const FoodStatus fst = ctx.food->inspect(fv, *ctx.mapper);
        if (fst.hunger_zero || fst.low_stamina_toast) {
            return true;
        }
    }
    if (allow_ocr && ctx.ocr != nullptr) {
        const auto texts = fishing_core::ocr_texts(ctx, fv, ctx.mapper->roi("center_toast"));
        if (is_no_stamina_texts(texts)) {
            return true;
        }
        if (is_reject_cast_texts(texts)) {
            if (out_cast_rejected) *out_cast_rejected = true;
            detail::emit_shot(ctx, "cast", "rejected", "cast_rejected");
        }
    }
    return false;
}

Result<Image> AimSession::capture_aim_frame() {
    const double cap_t0 = ctx.clock->now_s();
    auto cap = ctx.frames->capture();
    const double cap_dt_ms = std::max(0.0, (ctx.clock->now_s() - cap_t0) * 1000.0);
    telem.cap_ms += cap_dt_ms;
    ++telem.cap_calls;
    if (auto* f = active_fishing_funnel(); f && cap_dt_ms > 0.0) {
        f->record_stage_ms(FunnelStage::Capture, cap_dt_ms);
    }
    return cap;
}

AimCastOutcome AimSession::finish_hit_cast(Point bobber, Image frame, bool already_verified) {
    if (authorize_release) {
        auto reject = [&](AimCastStatus status = AimCastStatus::Cancelled) -> AimCastOutcome {
            cancel_cast();
            res.status = status;
            return res;
        };
        if (ctx.should_stop()) return reject(AimCastStatus::Stopped);
        if (!authorize_release(frame.view(), bobber)) return reject();
        if (!already_verified) {
            ctx.clock->sleep_s(0.06);
            if (ctx.should_stop()) return reject(AimCastStatus::Stopped);
            auto second = ctx.frames->capture();
            if (!second.ok()) {
                return reject(ctx.should_stop() ? AimCastStatus::Stopped : AimCastStatus::CaptureFailed);
            }
            const BobberHit hit = detect_bobber_now(second.value.view(), bobber);
            const double delta = std::hypot(static_cast<double>(hit.center.x) - bobber.x,
                                            static_cast<double>(hit.center.y) - bobber.y);
            if (hit.state != BobberState::Hit || delta > 24.0 * s ||
                !authorize_release(second.value.view(), hit.center)) {
                return reject();
            }
            if (ctx.should_stop()) return reject(AimCastStatus::Stopped);
            bobber = hit.center;
            frame = std::move(second.value);
        }
    }
    const bool stopped_before_up = ctx.should_stop();
    const bool up_ok = !stopped_before_up && ctx.touch->up(0);
    if (stopped_before_up || !up_ok) {
        if (!stopped_before_up || !ctx.touch->up(0)) {
            ctx.touch->release_all();
        }
        res.cast_released = false;
        res.hit_fish = false;
        res.cancelled = true;
        res.status = stopped_before_up ? AimCastStatus::Stopped : AimCastStatus::Cancelled;
        if (!stopped_before_up) {
            detail::emit_warn(ctx, "抛竿圈居中命中但触控抬起失败，已安全释放全部触点并中止本竿");
        }
        return res;
    }
    res.cast_released = true;
    res.hit_fish = true;
    res.status = AimCastStatus::HitCast;
    res.final_bobber = bobber;
    res.last_frame = std::move(frame);
    finalize_trial(true, "");
    if (prof.fast_damped_first_jump && !use_online_calib) {
        double commit_kx = cast_kx;
        bool commit_obs_x = cast_kx_axis_obs;
        double commit_ky = cast_ky;
        bool commit_obs_y = cast_ky_axis_obs;
        if (v037_origin_bobber.has_value() && !v037_ever_clipped &&
            std::hypot(stick_x, stick_y) < kMaxStickRadius720 * 0.86) {
            const double total_drx = static_cast<double>(bobber.x - v037_origin_bobber->x) / s;
            const double total_dry = static_cast<double>(bobber.y - v037_origin_bobber->y) / s;
            if (std::abs(stick_x) >= 22.0 && std::abs(total_drx) >= 14.0 && (total_drx * stick_x > 0.0)) {
                commit_kx = total_drx / stick_x;
                commit_obs_x = true;
            }
            if (std::abs(stick_y) >= 22.0 && std::abs(total_dry) >= 14.0 && (total_dry * stick_y > 0.0)) {
                commit_ky = total_dry / stick_y;
                commit_obs_y = true;
            }
        }
        if (commit_obs_x || commit_obs_y) {
            commit_v037_session_gain_hit(frame_w, frame_h, phys_short_side, eff_dpi, default_gain,
                                         commit_kx, commit_obs_x, commit_ky, commit_obs_y);
        }
    }
    PETIT_DBG_LOG(ctx, "[AIM] HitCast ms=" +
                           std::to_string(static_cast<int>(std::lround((ctx.clock->now_s() - started) * 1000.0))) +
                           " bob=(" + std::to_string(bobber.x) + "," + std::to_string(bobber.y) +
                           ") fish=(" + std::to_string(res.final_fish.x) + "," + std::to_string(res.final_fish.y) +
                           ") stick=(" + std::to_string(static_cast<int>(std::lround(stick_x))) + "," +
                           std::to_string(static_cast<int>(std::lround(stick_y))) +
                           ") kx=" + std::to_string(static_cast<int>(std::lround(active_kx() * 100.0))) +
                           "% ky=" + std::to_string(static_cast<int>(std::lround(active_ky() * 100.0))) + "%");
    return res;
}

AimCastOutcome AimSession::abort_stamina(const Image& frame) {
    res.stamina_exhausted = true;
    res.status = AimCastStatus::StaminaExhausted;
    res.last_frame = frame.clone();
    (void)ctx.touch->up(0);
    res.cancelled = true;
    res.cast_released = false;
    return res;
}

AimCastOutcome AimSession::abort_cast_rejected(const Image& frame, bool already_invalid, bool early_knob_abort) {
    cancel_cast(already_invalid);
    res.cast_rejected = true;
    if (early_knob_abort) res.invalid_knob_early_abort = true;
    res.status = AimCastStatus::CastRejected;
    res.last_frame = frame.clone();
    return res;
}

std::pair<double, double> AimSession::compute_lead_offset_720(double lead_t, double cap_720) const {
    double lx = (tracker.vx() / s) * lead_t;
    double ly = (tracker.vy() / s) * lead_t;
    const double lmag = std::hypot(lx, ly);
    if (lmag > cap_720) {
        lx *= (cap_720 / lmag);
        ly *= (cap_720 / lmag);
    }
    return {lx, ly};
}

VerifyFishScan AimSession::scan_fishes_for_verify(const std::vector<FishShadow>& list,
                                                  Point ref_pt,
                                                  bool split_nearby) const {
    VerifyFishScan out{};
    for (const auto& f : list) {
        const double d_720 = std::hypot(static_cast<double>(f.cx - ref_pt.x),
                                        static_cast<double>(f.cy - ref_pt.y)) / s;
        if (split_nearby && d_720 <= kCastVerifyRadius720 && d_720 < out.nearby_d_720) {
            out.nearby_d_720 = d_720;
            out.nearby = &f;
        } else if ((!split_nearby || d_720 > kCastVerifyRadius720) &&
                   d_720 <= kCastTargetSnapRadius720 && d_720 < out.relocated_d_720) {
            out.relocated_d_720 = d_720;
            out.relocated = &f;
        }
    }
    return out;
}

void AimSession::apply_relocated_fish(AimTickState& ts,
                                      const FishShadow& rel,
                                      double rnow,
                                      bool allow_predictive_lead) {
    if (allow_predictive_lead && prof.predictive_lead) {
        const auto [epx, epy] = tracker.predict_position(rnow, s);
        if (std::hypot(static_cast<double>(rel.cx) - epx, static_cast<double>(rel.cy) - epy) <= 72.0 * s) {
            tracker.observe(rnow, static_cast<double>(rel.cx), static_cast<double>(rel.cy), s);
        } else {
            tracker.reset(rnow, static_cast<double>(rel.cx), static_cast<double>(rel.cy), s);
        }
        (void)kalman_tracker.update(rnow, {rel}, s);
        const auto [pfx, pfy] = tracker.predict_position(rnow, s);
        ts.cur_fx = pfx;
        ts.cur_fy = pfy;
        const auto [pax, pay] = tracker.predict_intercept(
            rnow, ts.active_bobber_center, s, ts.intercept_reticle_speed_720);
        ts.aim_tx = std::clamp(pax, static_cast<double>(safe_x0), static_cast<double>(safe_x1));
        ts.aim_ty = std::clamp(pay, static_cast<double>(safe_y0), static_cast<double>(safe_y1));
    } else {
        tracker.reset(rnow, static_cast<double>(rel.cx), static_cast<double>(rel.cy), s);
        ts.cur_fx = static_cast<double>(rel.cx);
        ts.cur_fy = static_cast<double>(rel.cy);
        ts.aim_tx = std::clamp(ts.cur_fx, static_cast<double>(safe_x0), static_cast<double>(safe_x1));
        ts.aim_ty = std::clamp(ts.cur_fy, static_cast<double>(safe_y0), static_cast<double>(safe_y1));
    }
    res.final_fish = Point{rel.cx, rel.cy};
    fish_miss_ticks = 0;
    last_sync_saw_fish = true;
    ever_saw_real_fish = true;
    last_real_fish_obs_t = rnow;
    last_fish_sync_t = rnow;
}

bool AimSession::is_verified_solid_reticle(const BobberHit& h) const noexcept {
    if (h.state != BobberState::Hit) return false;
    if (h.ai_used) {
        const double p_sol = h.ai_probs[static_cast<std::size_t>(ReticleClass::Solid)];
        const double p_ms = h.ai_probs[static_cast<std::size_t>(ReticleClass::Miss)];
        const double eff_sol = (h.ai_label == ReticleClass::Solid) ? std::max(p_sol, h.ai_confidence) : p_sol;
        if (h.ai_label != ReticleClass::Solid && p_sol < 0.72) return false;
        const double min_solid_conf =
            (prof.fast_damped_first_jump && h.ai_label == ReticleClass::Solid && p_ms < 0.38)
                ? eff_v037_min_solid_conf
                : std::max(0.55, eff_v037_min_solid_conf);
        if (eff_sol < min_solid_conf) return false;
        if (h.ai_label != ReticleClass::Solid && p_ms >= 0.40) return false;
        return true;
    }
    return (h.ring_cov >= 0.50) && (h.ring_transitions <= 10);
}

AimCastOutcome AimSession::run() {
    auto trial_guard = common::make_scope_guard(
        [&]() {
            finalize_trial(false, "uncommitted");
            const double total_ms = std::max(0.0, (ctx.clock->now_s() - telem.aim_started_s) * 1000.0);
            if (auto* f = active_fishing_funnel()) {
                f->record_stage_ms(FunnelStage::Aim, total_ms);
                if (telem.first_hit_ms >= 0.0) f->record_stage_ms(FunnelStage::AimFirstLocate, telem.first_hit_ms);
                if (telem.verify2_passes > 0) f->record_stage_ms(FunnelStage::AimSecondVerify, telem.verify2_ms);
            }
            PETIT_DBG_LOG(
                ctx,
                "[TELEM][AIM] algo=" + std::string(active_fishing_algo()) +
                    " strat=" + std::string(cast_strategy_to_string(cast_strategy)) +
                    " status=" + std::string(aim_status_str(res.status)) +
                    " total_ms=" + std::to_string(static_cast<int>(std::lround(total_ms))) +
                    " locate1_ms=" + std::to_string(telem.first_hit_ms >= 0.0 ? static_cast<int>(std::lround(telem.first_hit_ms)) : -1) +
                    " verify2_ms=" + std::to_string(static_cast<int>(std::lround(telem.verify2_ms))) +
                    " cap_ms=" + std::to_string(static_cast<int>(std::lround(telem.cap_ms))) +
                    " cap_n=" + std::to_string(telem.cap_calls) +
                    " model_ms=" + std::to_string(static_cast<int>(std::lround(telem.bobber_ms + telem.fish_ms))) +
                    " bobber_ms=" + std::to_string(static_cast<int>(std::lround(telem.bobber_ms))) +
                    " bobber_n=" + std::to_string(telem.bobber_calls) +
                    " fish_ms=" + std::to_string(static_cast<int>(std::lround(telem.fish_ms))) +
                    " fish_n=" + std::to_string(telem.fish_calls) +
                    " v_pass=" + std::to_string(telem.verify2_passes) +
                    " v_nudge=" + std::to_string(telem.verify2_nudges) +
                    " v_reloc=" + std::to_string(telem.verify2_relocates) +
                    " cancel_ms=" + std::to_string(static_cast<int>(std::lround(telem.cancel_ms))) +
                    " frames=" + std::to_string(telem.loop_frames) +
                    " kx=" + std::to_string(static_cast<int>(std::lround(active_kx() * 100.0))) +
                    "% ky=" + std::to_string(static_cast<int>(std::lround(active_ky() * 100.0))) + "%");
        },
        [&ctx = ctx](std::string_view err) {
            ctx.emit_log(std::string("[warn] TrialRollbackGuard 退出收口异常: ") + std::string(err));
        });

    auto make_cancelled = [&](AimCastStatus st) -> AimCastOutcome {
        res.cancelled = true;
        res.cast_released = false;
        res.status = st;
        return res;
    };
    if (!has_effective_bobber_detector(ctx)) {
        if (authorize_release || strict_hit) return make_cancelled(AimCastStatus::Cancelled);
        if (ctx.should_stop()) return make_cancelled(AimCastStatus::Stopped);
        if (!ctx.touch->down(0, cast_pt.x, cast_pt.y)) {
            return make_cancelled(ctx.should_stop() ? AimCastStatus::Stopped : AimCastStatus::Cancelled);
        }
        ctx.clock->sleep_s(std::clamp(fallback_hold_s, 0.12, 1.2));
        if (!ctx.touch->up(0)) {
            ctx.touch->release_all();
            return make_cancelled(ctx.should_stop() ? AimCastStatus::Stopped : AimCastStatus::Cancelled);
        }
        res.cast_released = true;
        res.status = AimCastStatus::Released;
        return res;
    }

    if (authorize_release && ctx.should_stop()) return make_cancelled(AimCastStatus::Stopped);
    down_ts = ctx.clock->now_s();
    if (!ctx.touch->down(0, cast_pt.x, cast_pt.y)) {
        return make_cancelled(ctx.should_stop() ? AimCastStatus::Stopped : AimCastStatus::Cancelled);
    }
    ctx.clock->sleep_s(std::max(kCastHoldBeforeDragS, std::clamp(fallback_hold_s, kCastHoldBeforeDragS, 0.35)));

    started = ctx.clock->now_s();
    last_stamina_ocr_t = started - 1.0;
    last_ai_log_t = started - 1.0;
    last_fish_sync_t = started - 1.0;
    last_real_fish_obs_t = started;
    cur_ax = std::clamp(cast_pt.x, safe_x0, safe_x1);
    cur_ay = std::clamp(cast_pt.y, safe_y0, safe_y1);
    ever_saw_real_fish = !has_live_fish_fn;
    direct_pending = prof.direct_first_move && has_live_fish_fn;
    if (direct_pending && !g_reticle_aim_calib.consume_allow_flick()) {
        direct_pending = false;
        detail::emit_info(ctx, "连续两次首段过冲，本次降级改用分段瞄准");
    }
    tracker.reset(started, static_cast<double>(target_xy.x), static_cast<double>(target_xy.y), s);
    if (prof.predictive_lead && initial_fish_velocity.has_value()) {
        tracker.seed_velocity(initial_fish_velocity->first, initial_fish_velocity->second, s);
    }
    res.final_fish = target_xy;

    while ((ctx.clock->now_s() - started) < timeout_s && !ctx.should_stop()) {
        AimTickState ts{};
        const AimFlow obs_flow = run_observe_and_sync_step(ts);
        if (obs_flow == AimFlow::ReturnOutcome) return res;
        if (obs_flow == AimFlow::BreakLoop) break;
        if (obs_flow == AimFlow::ContinueTick) continue;

        const AimFlow ver_flow = run_hit_verify_step(ts);
        if (ver_flow == AimFlow::ReturnOutcome) return res;
        if (ver_flow == AimFlow::BreakLoop) break;
        if (ver_flow == AimFlow::ContinueTick) continue;

        const AimFlow st_flow = run_steer_step(ts);
        if (st_flow == AimFlow::ReturnOutcome) return res;
        if (st_flow == AimFlow::BreakLoop) break;
    }

    if (ctx.should_stop()) {
        (void)ctx.touch->up(0);
        (void)make_cancelled(AimCastStatus::Stopped);
    } else if (capture_aborted) {
        (void)ctx.touch->up(0);
        (void)make_cancelled(AimCastStatus::CaptureFailed);
    } else if (res.clamped) {
        cancel_cast();
        res.status = AimCastStatus::Clamped;
    } else if (last_seen_state == BobberState::Red) {
        if (auto fin_cap = ctx.frames->capture();
            fin_cap.ok() && !fin_cap.value.empty() &&
            check_aim_toasts(fin_cap.value.view(), /*allow_ocr=*/true, nullptr)) {
            return abort_stamina(fin_cap.value);
        }
        cancel_cast(/*already_invalid=*/true);
        res.cast_rejected = true;
        res.status = AimCastStatus::CastRejected;
    } else if (strict_hit || dashed_cancel_abort ||
               (has_live_fish_fn &&
                (fish_miss_ticks >= 6 || (ctx.clock->now_s() - last_real_fish_obs_t) > 2.2))) {
        const bool never_saw_reticle =
            (dbg_none_frames > 0 && last_seen_state == BobberState::None &&
             res.final_bobber.x == 0 && res.final_bobber.y == 0);
        cancel_cast(/*already_invalid=*/never_saw_reticle);
        res.status = AimCastStatus::Cancelled;
    } else if (!ctx.touch->up(0)) {
        ctx.touch->release_all();
        (void)make_cancelled(AimCastStatus::Cancelled);
    } else {
        res.cast_released = true;
        res.status = AimCastStatus::Released;
        detail::emit_shot(ctx, "cast", "released", "cast_released");
    }
    PETIT_DBG_LOG(ctx, "[AIM] Exit status=" + std::to_string(static_cast<int>(res.status)) +
                           " ms=" + std::to_string(static_cast<int>(std::lround((ctx.clock->now_s() - started) * 1000.0))) +
                           " frames=" + std::to_string(dbg_aim_frames) +
                           " none_frames=" + std::to_string(dbg_none_frames) +
                           " d_body=" + std::to_string(static_cast<int>(std::lround(last_d_body_720))) +
                           "px clamps(edge=" + std::to_string(edge_clamp_streak) +
                           ",mot=" + std::to_string(motion_clamp_streak) +
                           ",dist=" + std::to_string(dist_stall_streak) +
                           ") miss_ticks=" + std::to_string(fish_miss_ticks));
    return res;
}

} // namespace aim_internal

AimCastOutcome aim_and_cast_reticle_guarded(
    TaskContext& ctx,
    Point target_xy,
    double fallback_hold_s,
    double timeout_s,
    bool strict_hit,
    bool cancel_down,
    OceanSide coast_side,
    bool guard_competitor,
    const ImageView& canal_mask_small,
    const std::function<std::vector<FishShadow>(const ImageView&)>& live_fish_detect_fn,
    std::optional<std::pair<double, double>> initial_fish_velocity,
    CastStrategy cast_strategy,
    const LocalFishDetectFn& local_fish_detect_fn,
    const std::function<bool(const ImageView&, Point)>& authorize_release,
    bool use_onnx) {
    (void)cancel_down;
    (void)coast_side;
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) return AimCastOutcome{};
    aim_internal::AimSession session(
        ctx, target_xy, fallback_hold_s, timeout_s, strict_hit, guard_competitor, canal_mask_small,
        live_fish_detect_fn, std::move(initial_fish_velocity), cast_strategy, local_fish_detect_fn,
        authorize_release, use_onnx);
    return session.run();
}

namespace detail {

AimCastResult aim_and_cast_reticle(TaskContext& ctx,
                                   Point target_xy,
                                   double fallback_hold_s,
                                   double timeout_s,
                                   bool strict_hit,
                                   bool cancel_down,
                                   OceanSide coast_side,
                                   bool guard_competitor,
                                   const ImageView& canal_mask_small) {
    const AimCastOutcome o = aim_and_cast_reticle_guarded(
        ctx, target_xy, fallback_hold_s, timeout_s, strict_hit, cancel_down,
        coast_side, guard_competitor, canal_mask_small);
    AimCastResult r{};
    r.cast_released = o.cast_released;
    r.hit_fish = o.hit_fish;
    r.clamped = o.clamped;
    r.cancelled = o.cancelled;
    r.competitor_aborted = o.competitor_aborted;
    r.final_bobber = o.final_bobber;
    return r;
}

} // namespace detail

} // namespace petit
