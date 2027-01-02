#include "petit/tasks_v2.hpp"
#include "../task_internal.hpp"
#include "aim/aim_session.hpp"
#include "core/fishing_core.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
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
        // 兼容真机（如 RMX3888 720P 线性区实测 ky≈0.65）并封堵 <=0.55 极端塌缩；
        // 物理摇杆饱和污染已由 finish_hit_cast 的 <=152px 线性区守卫根治。
        const double lo_y = std::clamp(default_gain * 0.34, 0.55, 0.72);
        const double hi_x = default_gain * 1.05;
        const double hi_y = default_gain * 0.95;
        // 俯视 3D 等距相机天然存在水平轻微阻尼（~0.84×）与纵向透视前缩（sin(pitch)≈0.74×），
        // 跨设备/分辨率均按标称 default_gain 比例初始化冷启动先验，避免前 10 竿系统性短跳 35%~45%。
        const double cold_kx = std::clamp(default_gain * 0.84, lo_x, hi_x);
        const double cold_ky = std::clamp(default_gain * 0.74, lo_y, hi_y);
        Seed out{cold_kx, cold_ky, false, false};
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
        const double lo_y = std::clamp(default_gain * 0.34, 0.55, 0.72);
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

void reset_v037_session_gain_prior() noexcept {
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
                       bool use_onnx_in,
                       std::optional<Point> player_feet_in,
                       bool coastal_patrol_in)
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
      player_feet(player_feet_in),
      coastal_patrol(coastal_patrol_in),
      hot(active_pond_hot_tuning()),
      prof(resolve_effective_aim_cast_profile(cast_strategy_in, ctx_in.resolver)),
      verify_step_prof(load_fishing_tuning_profile(ctx_in.resolver)->cast_aim.aim_verify_step),
      eff_v037_first_jump_frac(prof.fast_first_jump_frac),
      eff_v037_min_solid_conf(prof.min_solid_conf),
      eff_v037_occluded_max_dist_720(std::min(prof.occluded_max_dist_720, hot.solid_one_nudge_max_dist_720)),
      eff_v037_require_real_fish(prof.require_real_fish_obs_for_occluded),
      eff_v037_release_max_drift_720(prof.release_max_drift_720),
      eff_v037_nudge_settle_s(prof.nudge_settle_s),
      eff_v037_release_max_dist_720(std::min(prof.release_max_dist_720, hot.solid_one_nudge_max_dist_720)),
      eff_v037_micro_sweep_step_720(prof.micro_sweep_step_720),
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
      has_live_fish_fn(static_cast<bool>(live_fish_detect_fn_in) || static_cast<bool>(local_fish_detect_fn_in)),
      origin_guard(target_xy_in) {
    // 每次开启新瞄准会话时清空上次残留的低体力中断快照，防止跨竿串读旧触发源。
    services::clear_last_aim_stamina_abort_record();
    const CastCalibrationKey calib_key =
        CastCalibrationKey::make(cast_strategy, frame_w, frame_h, phys_short_side, eff_dpi);
    if (use_online_calib) {
        g_reticle_aim_calib.begin_cast(calib_key, default_gain, default_gain, calib_store_ptr);
        if (const auto notice = g_reticle_aim_calib.consume_change_notice();
            notice.has_value() && !notice->message_cn.empty()) {
            detail::emit_info(ctx, notice->message_cn);
        }
    } else if (prof.fast_damped_first_jump) {
        seed_v037_session_gain(frame_w, frame_h, phys_short_side, eff_dpi, default_gain,
                               cast_kx, cast_ky, v037_has_session_prior);
        if (hot.cold_gain_prior_cap >= 0.45) {
            // 仅在启用作用域增益锚定（如 SixPond_TurboCastV4）时将起始 kx/ky 钳制在当前池有效增益带，
            // 既防短拖噪声抬高至 167%，也防右池低增益 (45%) 串扰左池致首跳 2x 过冲撞隔墙；其他钓鱼任务该字段为 0.0，零影响。
            const double lo_lim = std::max(0.45, hot.cold_gain_prior_cap * 0.78);
            const double cap_lim = v037_has_session_prior ? (hot.cold_gain_prior_cap * 1.15) : hot.cold_gain_prior_cap;
            cast_kx = std::clamp(cast_kx, lo_lim, cap_lim);
            cast_ky = std::clamp(cast_ky, lo_lim, cap_lim);
        }
        if ((v037_has_session_prior || hot.cold_gain_prior_cap >= 0.45) &&
            (cast_kx < 1.25 || cast_ky < 1.25)) {
            PETIT_DBG_LOG(ctx, "[POND_DIAG][GAIN] seed kx=" + std::to_string(static_cast<int>(std::lround(cast_kx * 100.0))) +
                                   "% ky=" + std::to_string(static_cast<int>(std::lround(cast_ky * 100.0))) +
                                   "% prior=" + std::to_string(v037_has_session_prior ? 1 : 0) +
                                   " cap=" + std::to_string(static_cast<int>(std::lround(hot.cold_gain_prior_cap * 100.0))) + "%");
        }
    }
    telem.aim_started_s = ctx.clock->now_s();
    max_stick_radius_720 = std::clamp(hot.max_stick_radius_720, kCastStickAntiWindupRadius720, 560.0);
    const Rect safe = ctx.mapper->safe_rect();
    safe_x0 = std::clamp(safe.x, 0, frame_w - 1);
    safe_y0 = std::clamp(safe.y, 0, frame_h - 1);
    safe_x1 = std::clamp(safe.right() - 1, safe_x0, frame_w - 1);
    safe_y1 = std::clamp(safe.bottom() - 1, safe_y0, frame_h - 1);
    const double target_x_720 = static_cast<double>(target_xy.x - safe_x0) / s;
    const double target_y_720 = static_cast<double>(target_xy.y - safe_y0) / s;
    const double mid_x_720 = (static_cast<double>(safe_x1 - safe_x0 + 1) * 0.5) / s;
    guard_lower_left = should_enable_coastal_lower_left_guard(
        coastal_patrol, strict_hit, target_x_720, target_y_720, mid_x_720);
    // 独立触控拖拽边界：避开左半屏移动摇杆区（实测 x<=412 触控重置）与顶栏，严禁污染 safe_x0/y0 鱼影屏幕目标区。
    const int min_dx = static_cast<int>(std::lround(std::clamp(hot.min_drag_x_720, 280.0, 960.0) * s));
    const int min_dy = static_cast<int>(std::lround(std::clamp(hot.min_drag_y_720, 40.0, 320.0) * s));
    const int max_drag_x0 = std::max(safe_x0, cast_pt.x - static_cast<int>(std::lround(120.0 * s)));
    const int max_drag_y0 = std::max(safe_y0, cast_pt.y - static_cast<int>(std::lround(120.0 * s)));
    drag_x0 = std::clamp(std::max(safe_x0, min_dx), safe_x0, max_drag_x0);
    drag_y0 = std::clamp(std::max(safe_y0, min_dy), safe_y0, max_drag_y0);
    // 右/底屏缘留 12px@720p 安全余量，避免触控顶死 frame_w-1/frame_h-1 触发系统边缘手势或触点重置。
    const int right_bottom_margin = static_cast<int>(std::lround(12.0 * s));
    drag_x1 = std::max(drag_x0, safe_x1 - right_bottom_margin);
    drag_y1 = std::max(drag_y0, safe_y1 - right_bottom_margin);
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
    // 兜底确保任意入口调用 detect_bobber_now（含 reticle_cls 与 6 类 aim_ring YOLO 复核）时均存在有效帧上下文。
    perception::FramePerception local_fp;
    std::optional<perception::onnx::ScopedFramePerception> local_scope;
    if (!fv.empty() && !perception::onnx::ScopedFramePerception::matches_frame(fv)) {
        local_fp.reset_for_frame(fv, ++aim_frame_seq);
        local_scope.emplace(local_fp, /*detach_on_exit=*/true);
    }
    const double t0 = ctx.clock->now_s();
    BobberHit out = invoke_bobber_detect(ctx, fv, pred, reticle_ai, use_onnx);
    const std::optional<Point> anchor_pred =
        pred.has_value()
            ? pred
            : ((res.final_bobber.x > 0 && res.final_bobber.y > 0)
                   ? std::optional<Point>(res.final_bobber)
                   : v037_origin_bobber);
    // 方案 A 融合兜底：正常 30Hz 帧保持 CV + 71KB reticle_cls 零额外开销；仅当连续失锁（none_streak>=2）
    // 且 6 类 bpp_fishing_v5 就绪时，按 0.25s 节流借 aim_ring_solid/dashed 找回白圈，并交由 reticle_cls 单一真源复核。
    if (!static_cast<bool>(g_bobber_detect_test_hook) &&
        out.state == BobberState::None && none_streak >= 2 && use_onnx &&
        ctx.coastal_ai != nullptr && ctx.coastal_ai->fish.ready() && ctx.coastal_ai->fish.is_multiclass_6() &&
        (t0 - last_aim_ring_yolo_t) >= 0.25) {
        last_aim_ring_yolo_t = t0;
        const auto all = ctx.coastal_ai->fish.detect_all_classes(
            fv, /*conf_fish=*/2.0, /*conf_gold=*/2.0, /*conf_bobber=*/2.0, /*conf_aim_ring=*/0.40, 0.45);
        if (!all.aim_rings.empty()) {
            const FishDetBox* best = nullptr;
            double best_key = -1e9;
            for (const auto& ring : all.aim_rings) {
                const Point pt{static_cast<int>(std::lround(0.5 * (ring.x1 + ring.x2))),
                               static_cast<int>(std::lround(0.5 * (ring.y1 + ring.y2)))};
                double key = ring.score;
                if (anchor_pred.has_value()) {
                    const double d720 = std::hypot(static_cast<double>(pt.x - anchor_pred->x),
                                                   static_cast<double>(pt.y - anchor_pred->y)) / std::max(0.25, s);
                    if (d720 > 320.0) continue;
                    key -= d720 * 0.0005;
                }
                if (best == nullptr || key > best_key) {
                    best = &ring;
                    best_key = key;
                }
            }
            if (best != nullptr) {
                const Point pt{static_cast<int>(std::lround(0.5 * (best->x1 + best->x2))),
                               static_cast<int>(std::lround(0.5 * (best->y1 + best->y2)))};
                const bool is_solid = (best->raw_class_id == kBppFishClassAimSolid);
                if (reticle_ai != nullptr && reticle_ai->ready()) {
                    if (const auto cls = reticle_ai->classify(fv, pt.x, pt.y, s, 1.0); cls.has_value()) {
                        const double p_none = cls->probs[static_cast<std::size_t>(ReticleClass::None)];
                        const double p_miss = cls->probs[static_cast<std::size_t>(ReticleClass::Miss)];
                        const double p_solid = cls->probs[static_cast<std::size_t>(ReticleClass::Solid)];
                        const double p_red = cls->probs[static_cast<std::size_t>(ReticleClass::Red)];
                        BobberState resolved = BobberState::None;
                        if (p_none >= 0.80 ||
                            (cls->label == ReticleClass::None && p_solid < 0.25 && p_miss < 0.25 && p_red < 0.25)) {
                            resolved = BobberState::None;
                        } else if (p_red >= 0.65 && p_red >= p_solid && p_red >= p_miss) {
                            resolved = BobberState::Red;
                        } else if ((p_solid >= 0.72 || (is_solid && p_solid >= 0.50)) &&
                                   p_solid > p_miss && p_miss < 0.25) {
                            resolved = BobberState::Hit;
                        } else {
                            resolved = BobberState::Miss;
                        }
                        if (resolved != BobberState::None) {
                            out.center = pt;
                            out.score = (resolved == BobberState::Red) ? p_red : best->score;
                            out.state = resolved;
                            out.ai_used = true;
                            out.ai_label = cls->label;
                            out.ai_confidence = cls->confidence;
                            out.ai_probs = cls->probs;
                        }
                    }
                } else {
                    // reticle_cls 不可用时仅作 Miss 位置找回，严禁伪造 ai_used=true 直接放行实线抛竿。
                    out.center = pt;
                    out.score = best->score;
                    out.state = BobberState::Miss;
                    out.ai_used = false;
                }
            }
        }
    }
    // Run 28 防误检护栏：拦截单帧跳变至右侧 HUD 按钮区（如鱼竿红漂图标）的虚假红圈。
    if (out.state == BobberState::Red && anchor_pred.has_value()) {
        const Rect safe = ctx.mapper->safe_rect();
        const int right_hud_x = static_cast<int>(std::lround(safe.right() - 200.0 * s));
        const int right_hud_y = static_cast<int>(std::lround(safe.y + 270.0 * s));
        const double jump_720 =
            std::hypot(static_cast<double>(out.center.x - anchor_pred->x),
                       static_cast<double>(out.center.y - anchor_pred->y)) /
            std::max(0.25, s);
        if (out.center.x >= right_hud_x && out.center.y >= right_hud_y &&
            jump_720 > hot.bobber_jump_filter_px_720) {
            out = BobberHit{};
        }
    }
    const double dt_ms = std::max(0.0, (ctx.clock->now_s() - t0) * 1000.0);
    telem.bobber_ms += dt_ms;
    ++telem.bobber_calls;
    if (auto* f = active_fishing_funnel(); f && dt_ms > 0.0) {
        f->record_stage_ms(FunnelStage::Recognition, dt_ms);
    }
    return out;
}

bool AimSession::observe_visual_stamina_frame(const ImageView& fv,
                                              const FoodStatus& fst,
                                              std::uint64_t frame_seq) {
    last_stamina_food_status = fst;
    has_last_stamina_food_status = true;
    const bool same_frame =
        (frame_seq != 0u && frame_seq == last_visual_stamina_frame_seq &&
         fv.data() == last_visual_stamina_frame_ptr);
    if (same_frame) {
        return visual_stamina_streak >= 2;
    }
    last_visual_stamina_frame_seq = frame_seq;
    last_visual_stamina_frame_ptr = fv.data();
    if (fst.hunger_zero || fst.low_stamina_toast) {
        ++visual_stamina_streak;
        if (visual_stamina_streak >= 2) {
            pending_stamina_trigger = fst.hunger_zero
                                          ? services::EatTriggerSource::AimHungerZero
                                          : services::EatTriggerSource::AimLowStaminaToast;
            return true;
        }
        char score_buf[96];
        std::snprintf(score_buf, sizeof(score_buf), "zero_score=%.3f toast_score=%.3f",
                      fst.zero_score, fst.toast_score);
        PETIT_DBG_LOG(ctx,
                      std::string("[AIM] 单帧纯视觉疑似低体力，等待连续第2帧确认 [trigger=") +
                          (fst.hunger_zero ? "aim_hunger_zero" : "aim_low_stamina_toast") + " " + score_buf +
                          " zero_geom_ok=" + std::to_string(fst.zero_geometry_ok ? 1 : 0) +
                          " slot_visible=" + std::to_string(fst.food_slot_visible ? 1 : 0) +
                          " food_configured=" + std::to_string(fst.food_configured ? 1 : 0) + "]");
        return false;
    }
    visual_stamina_streak = 0;
    return false;
}

bool AimSession::check_aim_toasts(const ImageView& fv, bool allow_ocr, bool* out_cast_rejected,
                                  bool skip_food_inspect) {
    if (out_cast_rejected) *out_cast_rejected = false;
    if (!skip_food_inspect && ctx.food != nullptr) {
        // 同帧内若已在 observe 步骤完成 FoodVision::inspect，则直接去重防单帧自增为 2 帧；
        // 退出阶段独立抓帧（ScopedFramePerception 已解绑）则按新帧编号进入 2 帧防抖。
        const bool same_tick_frame = perception::onnx::ScopedFramePerception::matches_frame(fv);
        const bool already_checked_current_tick =
            same_tick_frame && aim_frame_seq != 0u && aim_frame_seq == last_visual_stamina_frame_seq;
        if (!already_checked_current_tick) {
            const FoodStatus fst = ctx.food->inspect(fv, *ctx.mapper);
            const std::uint64_t seq = same_tick_frame ? aim_frame_seq : ++aim_frame_seq;
            if (observe_visual_stamina_frame(fv, fst, seq)) {
                return true;
            }
        } else if (visual_stamina_streak >= 2) {
            return true;
        }
    }
    if (allow_ocr && ctx.ocr != nullptr) {
        const auto texts = fishing_core::ocr_center_toast_cached(ctx, fv);
        if (is_no_stamina_texts(texts)) {
            if (ctx.food != nullptr &&
                (!has_last_stamina_food_status || aim_frame_seq != last_visual_stamina_frame_seq)) {
                last_stamina_food_status = ctx.food->inspect(fv, *ctx.mapper);
                has_last_stamina_food_status = true;
            }
            pending_stamina_trigger = services::EatTriggerSource::AimOcrNoStamina;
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
            Point verified_center{};
            {
                const ImageView sfv = second.value.view();
                perception::FramePerception second_fp;
                second_fp.reset_for_frame(sfv, ++aim_frame_seq);
                perception::onnx::ScopedFramePerception second_scope(second_fp, /*detach_on_exit=*/true);
                const BobberHit hit = detect_bobber_now(sfv, bobber);
                const double delta = std::hypot(static_cast<double>(hit.center.x) - bobber.x,
                                                static_cast<double>(hit.center.y) - bobber.y);
                if (hit.state != BobberState::Hit || delta > 24.0 * s ||
                    !authorize_release(sfv, hit.center)) {
                    return reject();
                }
                verified_center = hit.center;
            }
            if (ctx.should_stop()) return reject(AimCastStatus::Stopped);
            bobber = verified_center;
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
    const double fin_s = std::max(0.25, s);
    telem.final_dist_720 = std::hypot(
        static_cast<double>(bobber.x - res.final_fish.x),
        static_cast<double>(bobber.y - res.final_fish.y)) / fin_s;
    telem.final_dy_720 = static_cast<double>(bobber.y - res.final_fish.y) / fin_s;
    finalize_trial(true, "");
    // 当启用作用域增益锚定（如 SixPond_TurboCastV4 的 cold_gain_prior_cap）时，
    // 严禁把六池特调钳制出的低 kx/ky 写回进程共享 g_v037_session_gain，避免污染同进程其他钓鱼任务。
    // 同时仅在游戏物理蓄力摇杆线性区内（<=152px@720p）采集起止端到端稳态斜率，
    // 防止饱和长拖（200~430px）或竿中瞬态在途斜率把共享 ky 拉崩至 50% 诱发后续首跳撞岸红球。
    if (prof.fast_damped_first_jump && !use_online_calib && hot.cold_gain_prior_cap < 0.45) {
        constexpr double kPhysicalAimStickLinearCap720 = 152.0;
        const double linear_cap_720 = std::min(max_stick_radius_720 * 0.86, kPhysicalAimStickLinearCap720);
        if (v037_origin_bobber.has_value() && !v037_ever_clipped &&
            std::hypot(stick_x, stick_y) <= linear_cap_720) {
            double commit_kx = cast_kx;
            bool commit_obs_x = false;
            double commit_ky = cast_ky;
            bool commit_obs_y = false;
            const double total_drx = static_cast<double>(bobber.x - v037_origin_bobber->x) / s;
            const double total_dry = static_cast<double>(bobber.y - v037_origin_bobber->y) / s;
            if (std::abs(stick_x) >= 28.0 && std::abs(total_drx) >= 18.0 && (total_drx * stick_x > 0.0)) {
                commit_kx = total_drx / stick_x;
                commit_obs_x = true;
            }
            if (std::abs(stick_y) >= 28.0 && std::abs(total_dry) >= 18.0 && (total_dry * stick_y > 0.0)) {
                commit_ky = total_dry / stick_y;
                commit_obs_y = true;
            }
            if (commit_obs_x || commit_obs_y) {
                commit_v037_session_gain_hit(frame_w, frame_h, phys_short_side, eff_dpi, default_gain,
                                             commit_kx, commit_obs_x, commit_ky, commit_obs_y);
            }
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

AimCastOutcome AimSession::abort_stamina(const Image& frame, services::EatTriggerSource trigger) {
    const services::EatTriggerSource resolved_trigger =
        (trigger != services::EatTriggerSource::None)
            ? trigger
            : ((pending_stamina_trigger != services::EatTriggerSource::None)
                   ? pending_stamina_trigger
                   : services::EatTriggerSource::AimLowStaminaToast);

    FoodStatus diag_st = last_stamina_food_status;
    if (!has_last_stamina_food_status && ctx.food != nullptr && !frame.empty()) {
        diag_st = ctx.food->inspect(frame.view(), *ctx.mapper);
    }
    bool slot_visible = diag_st.food_slot_visible;
    bool food_configured = diag_st.food_configured;
    // OCR 命中但视觉无零值/吐司时，FoodVision::inspect 会提前返回而不测快捷栏可见性，这里按需补测以保证日志真实。
    if (!slot_visible && ctx.food != nullptr && !frame.empty() &&
        !diag_st.hunger_zero && !diag_st.low_stamina_toast) {
        slot_visible = ctx.food->is_quick_food_slot_visible(frame.view(), *ctx.mapper);
        if (slot_visible) {
            food_configured = !ctx.food->has_empty_template() ||
                              (ctx.food->match_empty_slot(frame.view(), *ctx.mapper) <
                               FoodVision::kEmptySlotGrayCcThreshold);
        }
    }
    const Point eat_pt = ctx.mapper->bottom_anchored_point("eat_button");

    services::AimStaminaAbortRecord rec{};
    rec.trigger = resolved_trigger;
    rec.zero_score = diag_st.zero_score;
    rec.zero_geom_ok = diag_st.zero_geometry_ok;
    rec.toast_score = diag_st.toast_score;
    rec.slot_visible = slot_visible;
    rec.food_configured = food_configured;
    rec.eat_pt = eat_pt;
    services::set_last_aim_stamina_abort_record(rec);

    char score_buf[96];
    std::snprintf(score_buf, sizeof(score_buf), "zero_score=%.3f toast_score=%.3f",
                  rec.zero_score, rec.toast_score);
    detail::emit_info(
        ctx,
        std::string("瞄准阶段触发低体力中断 [trigger=") +
            services::eat_trigger_source_code(rec.trigger) + " " + score_buf +
            " zero_geom_ok=" + std::to_string(rec.zero_geom_ok ? 1 : 0) +
            " slot_visible=" + std::to_string(rec.slot_visible ? 1 : 0) +
            " food_configured=" + std::to_string(rec.food_configured ? 1 : 0) +
            " eat_pt=(" + std::to_string(rec.eat_pt.x) + "," + std::to_string(rec.eat_pt.y) + ")]");

    res.stamina_exhausted = true;
    res.status = AimCastStatus::StaminaExhausted;
    res.last_frame = frame.clone();
    (void)ctx.touch->up(0);
    res.cancelled = true;
    res.cast_released = false;
    return res;
}

AimCastOutcome AimSession::abort_cast_rejected(const Image& frame,
                                               bool already_invalid,
                                               bool early_knob_abort,
                                               double knob_red_px_720) {
    cancel_cast(already_invalid, knob_red_px_720);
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
                                      bool allow_predictive_lead,
                                      bool strict_v040_jump) {
    if (allow_predictive_lead && prof.predictive_lead) {
        const auto [epx, epy] = tracker.predict_position(rnow, s);
        const double reloc_jump_px = std::hypot(
            static_cast<double>(rel.cx) - epx,
            static_cast<double>(rel.cy) - epy);
        // 多鱼同屏切换邻鱼 (>45px) 一律清零速度，防止把两鱼间距误算成伪速度将实线圈拖进红区。
        const double same_fish_max_jump =
            (strict_v040_jump && prof.strategy == CastStrategy::V040Adaptive) ? (45.0 * s) : (72.0 * s);
        if (reloc_jump_px <= same_fish_max_jump) {
            tracker.observe(rnow, static_cast<double>(rel.cx), static_cast<double>(rel.cy), s);
        } else {
            tracker.reset(rnow, static_cast<double>(rel.cx), static_cast<double>(rel.cy), s);
            ++aim_target_id;
        }
        (void)kalman_tracker.update(rnow, {rel}, s);
        const auto [pfx, pfy] = tracker.predict_position(rnow, s);
        ts.cur_fx = pfx;
        ts.cur_fy = pfy;
        const double rel_sp_720 = tracker.speed() / s;
        const double rel_d_720 = std::hypot(
            static_cast<double>(ts.active_bobber_center.x) - ts.cur_fx,
            static_cast<double>(ts.active_bobber_center.y) - ts.cur_fy) / s;
        const bool rel_valid_lead =
            (!strict_v040_jump)
                ? true
                : ((prof.strategy == CastStrategy::V040Adaptive)
                       ? (rel_d_720 > 50.0 && tracker.observation_count() >= 3 &&
                          rel_sp_720 >= 22.0 && rel_sp_720 <= 120.0)
                       : (rel_sp_720 <= 145.0));
        const auto [pax, pay] = rel_valid_lead
            ? tracker.predict_intercept(rnow, ts.active_bobber_center, s, ts.intercept_reticle_speed_720)
            : std::make_pair(ts.cur_fx, ts.cur_fy);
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
    origin_guard.try_follow(res.final_fish, s);
    stale_micro_probe_active = false;
    stale_micro_probe_steps = 0;
    fish_miss_ticks = 0;
    last_sync_saw_fish = true;
    ever_saw_real_fish = true;
    last_real_fish_obs_t = rnow;
    last_fish_sync_t = rnow;
}

AimCastOutcome AimSession::run() {
    auto trial_guard = common::make_scope_guard(
        [&]() {
            finalize_trial(false, "uncommitted");
            LastAimDiagSnapshot snap{};
            snap.invoked = true;
            snap.status = res.status;
            snap.early_stopped = early_stopped;
            snap.dashed_aborted = dashed_cancel_abort || res.dashed_aborted;
            snap.cast_released = res.cast_released;
            snap.final_fish = res.final_fish;
            snap.timed_out = loop_timed_out && !res.cast_released && !res.clamped &&
                             !res.cast_rejected && !snap.early_stopped && !snap.dashed_aborted &&
                             res.status == AimCastStatus::Cancelled;
            if (!early_stop_reason.empty()) {
                snap.cancel_reason = early_stop_reason;
            } else if (snap.timed_out) {
                snap.cancel_reason = "timeout";
            } else if (res.clamped || res.status == AimCastStatus::Clamped) {
                snap.cancel_reason = "out_of_range";
            } else if (snap.dashed_aborted) {
                snap.cancel_reason = "dashed_abort";
            }
            record_last_aim_diag_snapshot(snap);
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
                    " ret_ms=" + std::to_string(telem.first_reticle_ms >= 0.0 ? static_cast<int>(std::lround(telem.first_reticle_ms)) : -1) +
                    " jump1_ms=" + std::to_string(telem.first_jump_ms >= 0.0 ? static_cast<int>(std::lround(telem.first_jump_ms)) : -1) +
                    " init_d=" + std::to_string(telem.init_dist_720 >= 0.0 ? static_cast<int>(std::lround(telem.init_dist_720)) : -1) +
                    " j1_d=" + std::to_string(telem.jump1_err_720 >= 0.0 ? static_cast<int>(std::lround(telem.jump1_err_720)) : -1) +
                    " fin_d=" + std::to_string(telem.final_dist_720 >= 0.0 ? static_cast<int>(std::lround(telem.final_dist_720)) : -1) +
                    " fin_dy=" + std::to_string(static_cast<int>(std::lround(telem.final_dy_720))) +
                    " kx=" + std::to_string(static_cast<int>(std::lround(active_kx() * 100.0))) +
                    "% ky=" + std::to_string(static_cast<int>(std::lround(active_ky() * 100.0))) +
                    "% reason=" + (snap.cancel_reason.empty() ? std::string("none") : snap.cancel_reason));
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
    auto frame_is_non_solid_live = [](const ImageView& fv) noexcept -> bool {
        if (fv.empty() || fv.width() < 16 || fv.height() < 16 || fv.channels() < 3) {
            return false;
        }
        const std::uint8_t* p0 = fv.row(fv.height() / 5) + (fv.width() / 5) * fv.channels();
        const int b0 = p0[0];
        const int g0 = p0[1];
        const int r0 = p0[2];
        for (int gy = 1; gy <= 4; ++gy) {
            const int y = (fv.height() * gy) / 5;
            const std::uint8_t* row = fv.row(y);
            for (int gx = 1; gx <= 4; ++gx) {
                const int x = (fv.width() * gx) / 5;
                const std::uint8_t* px = row + x * fv.channels();
                if (std::abs(static_cast<int>(px[0]) - b0) +
                        std::abs(static_cast<int>(px[1]) - g0) +
                        std::abs(static_cast<int>(px[2]) - r0) >= 18) {
                    return true;
                }
            }
        }
        return false;
    };
    bool cast_down_ok = false;
    for (int attempt = 1; ; ++attempt) {
        down_ts = ctx.clock->now_s();
        if (ctx.touch->down(0, cast_pt.x, cast_pt.y)) {
            cast_down_ok = true;
            break;
        }
        if (!should_retry_transient_aim_touch_down(attempt, ctx.should_stop()) || ctx.frames == nullptr) {
            break;
        }
        // 单帧短暂黑屏容忍窗（SINGLE_SOLID_TOLERATED）会短暂拒绝 touchDown；
        // 先退避 120ms 并补抓 1 帧刷新 StaleFrameGuard 健康态，仅在确认画面已恢复非纯色活帧时才重试，
        // 若仍为纯色冻帧或后端硬拒触控则立刻止损（严守 B2 单次 down 契约）。
        ctx.clock->sleep_s(kAimTransientTouchDownBackoffS);
        if (ctx.should_stop()) {
            break;
        }
        const auto refresh_cap = ctx.frames->capture();
        if (!refresh_cap.ok() || !frame_is_non_solid_live(refresh_cap.value.view())) {
            break;
        }
    }
    if (!cast_down_ok) {
        return make_cancelled(ctx.should_stop() ? AimCastStatus::Stopped : AimCastStatus::Cancelled);
    }
    // 4.0 / v037 快速阻尼瞄准直接采信 cast_hold_before_drag_s（不再被无模板兜底参数 fallback_hold_s 强行抬高至 200-350ms）；
    // 传统经典路径保持 kCastHoldBeforeDragS 下限兼容既有校准单测。
    if (prof.fast_damped_first_jump) {
        ctx.clock->sleep_s(std::clamp(hot.cast_hold_before_drag_s, 0.11, 0.35));
    } else {
        ctx.clock->sleep_s(std::max(kCastHoldBeforeDragS, std::clamp(fallback_hold_s, kCastHoldBeforeDragS, 0.35)));
    }

    started = ctx.clock->now_s();
    last_stamina_ocr_t = started - 1.0;
    last_ai_log_t = started - 1.0;
    last_fish_sync_t = started - 1.0;
    last_real_fish_obs_t = started;
    cur_ax = std::clamp(cast_pt.x, drag_x0, drag_x1);
    cur_ay = std::clamp(cast_pt.y, drag_y0, drag_y1);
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

    bool exited_by_break = false;
    while ((ctx.clock->now_s() - started) < timeout_s && !ctx.should_stop()) {
        AimTickState ts{};
        ts.iter_start_t = ctx.clock->now_s();
        const AimFlow obs_flow = run_observe_and_sync_step(ts);
        if (obs_flow == AimFlow::ReturnOutcome) return res;
        if (obs_flow == AimFlow::BreakLoop) { exited_by_break = true; break; }
        if (obs_flow == AimFlow::ContinueTick) {
            pace_aim_tick(ts.iter_start_t, 0.0);
            continue;
        }

        const AimFlow ver_flow = run_hit_verify_step(ts);
        if (ver_flow == AimFlow::ReturnOutcome) return res;
        if (ver_flow == AimFlow::BreakLoop) { exited_by_break = true; break; }
        if (ver_flow == AimFlow::ContinueTick) {
            pace_aim_tick(ts.iter_start_t, 0.0);
            continue;
        }

        const AimFlow st_flow = run_steer_step(ts);
        if (st_flow == AimFlow::ReturnOutcome) return res;
        if (st_flow == AimFlow::BreakLoop) { exited_by_break = true; break; }
    }
    if (!exited_by_break && !ctx.should_stop() && !capture_aborted &&
        (ctx.clock->now_s() - started) >= timeout_s) {
        loop_timed_out = true;
    }

    if (finalize_exit_release_or_cancel()) {
        return res;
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
    bool use_onnx,
    std::optional<Point> player_feet,
    bool coastal_patrol) {
    (void)cancel_down;
    (void)coast_side;
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) return AimCastOutcome{};
    PETIT_OP_SPAN(common::OpCategory::Action, "cast");
    aim_internal::AimSession session(
        ctx, target_xy, fallback_hold_s, timeout_s, strict_hit, guard_competitor, canal_mask_small,
        live_fish_detect_fn, std::move(initial_fish_velocity), cast_strategy, local_fish_detect_fn,
        authorize_release, use_onnx, player_feet, coastal_patrol);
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
