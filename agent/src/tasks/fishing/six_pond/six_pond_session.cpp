#include "petit/six_pond.hpp"
#include "six_pond_internal.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <numbers>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "petit/async_catch_settler.hpp"
#include "petit/cast_adaptive_v2.hpp"
#include "petit/cast_calibration.hpp"
#include "petit/common/runtime/op_span.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/common/vision/uid_mask.hpp"
#include "petit/fishing_funnel.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "petit/food_vision.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/pitch_control.hpp"
#include "petit/pond.hpp"
#include "petit/services/eat_service.hpp"
#include "petit/services/overlay_guard.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"
#include "../../task_internal.hpp"
#include "../core/fishing_core.hpp"

namespace petit::six_pond {

namespace {

constexpr double kPi = std::numbers::pi;
// 池内归一化相对坐标 (u, v) 跳过区半径与阶梯退避时长（恢复 v3_r8/v3_r14 黄金配置，防止 B3 死角鱼每圈反复撞红 7 次）；
// 明确墙弹/死角（wall_trap）首档 65s 跨完整一圈，避免同一条贴墙死角鱼连续反复撞墙。
constexpr double kSkipZoneUvRadius = 0.16;
constexpr double kSkipTier1TtlS = 25.0;
constexpr double kSkipTier2TtlS = 60.0;
constexpr double kSkipTier3TtlS = 120.0;
constexpr double kSkipWallTier1TtlS = 65.0;
constexpr double kSkipWallTier2TtlS = 150.0;
constexpr double kSkipWallTier3TtlS = 240.0;
constexpr double kSkipHistoryTtlS = 180.0;

std::string format_fixed(double v, int prec) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(prec) << v;
    return oss.str();
}

std::int64_t current_epoch_seconds(std::int64_t override_epoch) noexcept {
    if (override_epoch > 0) {
        return override_epoch;
    }
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

struct SkipZoneEntry {
    double u = 0.5;
    double v = 0.5;
    int tier = 1;
    double until_s = 0.0;
    double history_until_s = 0.0;
};

// 构造供共用 fishing_core::run_one_bite_and_reel 使用的 PatrolFishingConfig 映射视图。
PatrolFishingConfig make_core_fishing_config(const SixPondFishingConfig& cfg, double eff_bite_timeout_s) {
    PatrolFishingConfig p{};
    p.nav_mode = "white_line";
    p.cast_strategy = cfg.six_pond_turbo_v4 ? CastStrategy::V040Adaptive : cfg.cast_strategy;
    p.target_quality = cfg.target_quality;
    p.auto_eat = cfg.auto_eat;
    p.auto_refill_food_bag = cfg.auto_refill_food_bag;
    p.auto_claim_footprints = cfg.auto_claim_footprints;
    p.footprints_schedule = cfg.footprints_schedule;
    p.ocr_catch_name = cfg.ocr_catch_name;
    p.radiant_screenshot = cfg.radiant_screenshot;
    p.gentle_redline = cfg.gentle_redline;
    p.use_knock_audio = cfg.use_knock_audio;
    p.use_onnx = cfg.use_onnx;
    p.bite_timeout_s = std::clamp(eff_bite_timeout_s, 8.0, 40.0);
    p.reel_timeout_s = std::clamp(cfg.reel_timeout_s, 15.0, 120.0);
    p.max_catches = cfg.effective_max_catches();
    p.patrol_minutes = cfg.effective_max_duration_s() / 60.0;
    return p;
}

double frame_scale_to_720_x(const ImageView& frame) noexcept {
    return (frame.width() > 0) ? (static_cast<double>(kRefWidth) / static_cast<double>(frame.width())) : 1.0;
}

double frame_scale_to_720_y(const ImageView& frame) noexcept {
    return (frame.height() > 0) ? (static_cast<double>(kRefHeight) / static_cast<double>(frame.height())) : 1.0;
}

const char* aim_status_to_tag(AimCastStatus st) noexcept {
    switch (st) {
    case AimCastStatus::HitCast: return "hit_cast";
    case AimCastStatus::Released: return "released";
    case AimCastStatus::Clamped: return "clamped";
    case AimCastStatus::Cancelled: return "cancelled";
    case AimCastStatus::CastRejected: return "rejected";
    case AimCastStatus::CompetitorAborted: return "competitor";
    case AimCastStatus::StaminaExhausted: return "stamina";
    case AimCastStatus::Stopped: return "stopped";
    case AimCastStatus::CaptureFailed: return "cap_fail";
    }
    return "unknown";
}

const char* reel_outcome_to_tag(fishing_core::CastReelOutcome o) noexcept {
    switch (o) {
    case fishing_core::CastReelOutcome::Caught: return "caught";
    case fishing_core::CastReelOutcome::Escaped: return "escaped";
    case fishing_core::CastReelOutcome::Miss: return "miss";
    case fishing_core::CastReelOutcome::CastRejected: return "rejected";
    case fishing_core::CastReelOutcome::StaminaExhausted: return "stamina";
    case fishing_core::CastReelOutcome::Stopped: return "stopped";
    case fishing_core::CastReelOutcome::CaptureFailed: return "cap_fail";
    }
    return "unknown";
}

} // namespace

// ============================================================================
// 1. 日切键、效率计量器与巡回状态机
// ============================================================================

std::int64_t server_day_key_utc8_06(std::int64_t epoch_sec) noexcept {
    // UTC+8 游戏日以 06:00 为分界 -> 偏移 UTC+2 小时后按 86400 整除即得单调游戏日编号。
    constexpr std::int64_t kSecPerDay = 86400;
    constexpr std::int64_t kShift = 2 * 3600; // (epoch + 8h - 6h)
    const std::int64_t shifted = epoch_sec + kShift;
    return (shifted >= 0) ? (shifted / kSecPerDay) : ((shifted - kSecPerDay + 1) / kSecPerDay);
}

SixPondEfficiencyMeter::SixPondEfficiencyMeter(double start_s) noexcept {
    reset(start_s);
}

void SixPondEfficiencyMeter::reset(double start_s) noexcept {
    started_s_ = std::isfinite(start_s) ? start_s : 0.0;
    next_due_s_ = started_s_ + kEfficiencyPeriodS;
    recent_.clear();
    pool_casts_.fill(0);
    pool_hits_.fill(0);
    recasts_ = 0;
    meals_ = 0;
    meal_resumes_ = 0;
    recoveries_ = 0;
    recovering_since_s_.reset();
    recovery_total_s_ = 0.0;
}

void SixPondEfficiencyMeter::record_cast_result(std::string_view pond_id, int casts, int hits, double now_s) {
    const int pnum = pool_number_from_pond(pond_id);
    if (pnum < 1 || pnum > 3 || casts < 0 || hits < 0) {
        return;
    }
    const std::size_t idx = static_cast<std::size_t>(pnum - 1);
    pool_casts_[idx] += casts;
    pool_hits_[idx] += hits;
    recasts_ += std::max(0, casts - 1);
    if (hits > 0 && std::isfinite(now_s)) {
        recent_.emplace_back(now_s, hits);
    }
}

void SixPondEfficiencyMeter::record_meal(int eats_added, bool resumed_directly) noexcept {
    if (eats_added <= 0) return;
    meals_ += eats_added;
    if (resumed_directly) {
        meal_resumes_ += eats_added;
    }
}

void SixPondEfficiencyMeter::begin_recovery(double now_s) noexcept {
    if (!recovering_since_s_.has_value() && std::isfinite(now_s)) {
        recovering_since_s_ = now_s;
        ++recoveries_;
    }
}

void SixPondEfficiencyMeter::end_recovery(double now_s) noexcept {
    if (recovering_since_s_.has_value() && std::isfinite(now_s)) {
        recovery_total_s_ += std::max(0.0, now_s - *recovering_since_s_);
        recovering_since_s_.reset();
    }
}

bool SixPondEfficiencyMeter::should_report(double now_s, bool is_final) const noexcept {
    if (!std::isfinite(now_s) || now_s <= started_s_) {
        return false;
    }
    return is_final || now_s >= next_due_s_;
}

SixPondEfficiencySnapshot SixPondEfficiencyMeter::take_report(double now_s,
                                                              int total_casts,
                                                              int total_catches,
                                                              bool is_final) {
    SixPondEfficiencySnapshot snap{};
    snap.is_final = is_final;
    const double elapsed = std::max(0.0, now_s - started_s_);
    snap.elapsed_s = elapsed;
    if (elapsed > 0.0) {
        const std::int64_t period_idx = static_cast<std::int64_t>(elapsed / kEfficiencyPeriodS) + 1;
        next_due_s_ = started_s_ + static_cast<double>(period_idx) * kEfficiencyPeriodS;
    }
    while (!recent_.empty() && recent_.front().first <= now_s - kEfficiencyPeriodS) {
        recent_.pop_front();
    }
    int recent_sum = 0;
    for (const auto& [t, h] : recent_) {
        (void)t;
        recent_sum += h;
    }
    snap.total_casts = total_casts;
    snap.total_catches = total_catches;
    snap.catches_per_hour = (elapsed > 0.0) ? (static_cast<double>(total_catches) * 3600.0 / elapsed) : 0.0;
    snap.recent_30m_catches = recent_sum;
    snap.pool_casts = pool_casts_;
    snap.pool_hits = pool_hits_;
    snap.recasts = recasts_;
    snap.recoveries = recoveries_;
    snap.recovery_s = recovery_total_s_ +
                      (recovering_since_s_.has_value() ? std::max(0.0, now_s - *recovering_since_s_) : 0.0);
    snap.meal_events = meals_;
    snap.meal_resumes = meal_resumes_;
    return snap;
}

std::string SixPondEfficiencyMeter::format_report_cn(const SixPondEfficiencySnapshot& snap) {
    const int total_sec = static_cast<int>(std::max(0.0, snap.elapsed_s));
    const int hh = total_sec / 3600;
    const int mm = (total_sec % 3600) / 60;
    const int ss = total_sec % 60;
    char clock_buf[32]{};
    std::snprintf(clock_buf, sizeof(clock_buf), "%02d:%02d:%02d", hh, mm, ss);

    std::string ratios;
    for (int i = 0; i < 3; ++i) {
        if (i > 0) ratios += "，";
        ratios += std::to_string(i + 1) + "池 ";
        const int c = snap.pool_casts[static_cast<std::size_t>(i)];
        const int h = snap.pool_hits[static_cast<std::size_t>(i)];
        ratios += (c > 0) ? (format_fixed(100.0 * static_cast<double>(h) / static_cast<double>(c), 1) + "%")
                          : std::string("—");
    }

    return std::string("【六池效率】") + clock_buf +
           " 钓获 " + std::to_string(snap.total_catches) + " 条，" +
           format_fixed(snap.catches_per_hour, 1) + " 条/小时，近30分钟 " +
           std::to_string(snap.recent_30m_catches) + " 条。" + ratios + "。" +
           "重抛 " + std::to_string(snap.recasts) + " 次，恢复 " + std::to_string(snap.recoveries) +
           " 次共 " + format_fixed(snap.recovery_s, 1) + " 秒，途中进食续行 " +
           std::to_string(snap.meal_resumes) + "/" + std::to_string(snap.meal_events) + " 次。";
}

SixPondRouteStateMachine::SixPondRouteStateMachine(int start_index,
                                                   int target_laps,
                                                   int max_catches,
                                                   int max_stalled_retries) noexcept
    : target_laps_(std::clamp(target_laps, 0, 9999)),
      max_catches_(std::clamp(max_catches, 0, 500)),
      max_stalled_retries_(std::clamp(max_stalled_retries, 1, 20)) {
    reset(start_index);
}

void SixPondRouteStateMachine::reset(int start_index) noexcept {
    start_index_ = ((start_index % kStationCount) + kStationCount) % kStationCount;
    leg_ = 0;
    side_char_ = '\0';
    side_leg_anchor_ = -1;
    side_start_catches_ = 0;
    visit_pond_.clear();
    visit_leg_ = -1;
    visit_start_catches_ = 0;
    last_progress_ = {-1, -1};
    stalled_failures_ = 0;
}

void SixPondRouteStateMachine::set_start_index(int start_index) noexcept {
    start_index_ = ((start_index % kStationCount) + kStationCount) % kStationCount;
}

void SixPondRouteStateMachine::set_catch_caps(int per_pond, int per_side) noexcept {
    max_catches_per_pond_ = std::clamp(per_pond, 1, 20);
    max_catches_per_side_ = std::clamp(per_side, max_catches_per_pond_, 40);
}

void SixPondRouteStateMachine::begin_visit(std::string_view pond_id, int current_total_catches) {
    if (pond_id.size() < 2u) {
        return;
    }
    const char side = pond_id[0];
    const int anchor = leg_ - (pond_id[1] == '1' ? 1 : 0);
    if (side != side_char_ || anchor != side_leg_anchor_) {
        side_char_ = side;
        side_leg_anchor_ = anchor;
        side_start_catches_ = current_total_catches;
    }
    if (visit_leg_ != leg_ || visit_pond_ != pond_id) {
        visit_start_catches_ = current_total_catches;
    }
    visit_leg_ = leg_;
    visit_pond_.assign(pond_id);
}

std::optional<std::string_view> SixPondRouteStateMachine::limit_reason(int current_total_catches,
                                                                       int pending) const noexcept {
    if (side_char_ == '\0') {
        return std::nullopt;
    }
    if (current_total_catches - side_start_catches_ + pending >= max_catches_per_side_) {
        return "side";
    }
    if (current_total_catches - visit_start_catches_ + pending >= max_catches_per_pond_) {
        return "pond";
    }
    return std::nullopt;
}

int SixPondRouteStateMachine::remaining_room(int current_total_catches,
                                             std::string_view query_pond) const noexcept {
    if (side_char_ == '\0') {
        return max_catches_per_pond_;
    }
    const bool same_pond = query_pond.empty() || (query_pond == visit_pond_);
    const int pond_caught = same_pond ? std::max(0, current_total_catches - visit_start_catches_) : 0;
    const int side_caught = std::max(0, current_total_catches - side_start_catches_);
    return std::max(0, std::min(max_catches_per_pond_ - pond_caught, max_catches_per_side_ - side_caught));
}

bool SixPondRouteStateMachine::advance_leg() noexcept {
    ++leg_;
    return reached_lap_limit();
}

bool SixPondRouteStateMachine::reached_lap_limit() const noexcept {
    return target_laps_ > 0 && leg_ >= target_laps_ * kStationCount;
}

bool SixPondRouteStateMachine::reached_catch_limit(int total_catches) const noexcept {
    return max_catches_ > 0 && total_catches >= max_catches_;
}

bool SixPondRouteStateMachine::record_recovery_failure(int total_catches) noexcept {
    const std::pair<int, int> progress{leg_, total_catches};
    if (progress == last_progress_) {
        ++stalled_failures_;
    } else {
        last_progress_ = progress;
        stalled_failures_ = 1;
    }
    return stalled_failures_ <= max_stalled_retries_;
}

double SixPondRouteStateMachine::recovery_backoff_s() const noexcept {
    return std::min(8.0, 0.6 * static_cast<double>(std::max(1, stalled_failures_)));
}

// ============================================================================
// 2. 内部共享工具与纯触控移动端巡回导航器（SixPondNavigator）
// ============================================================================

namespace internal {

SixPondAiModels resolve_ai_models(TaskContext& ctx, bool use_onnx) {
    SixPondAiModels out{};
    if (!use_onnx || ctx.coastal_ai == nullptr) {
        return out;
    }
    std::vector<std::string> warns;
    out.inland_seg = ctx.coastal_ai->resolve_inland_segmenter("v7", ctx.resolver, nullptr, &warns);
    out.fish_det = ctx.coastal_ai->resolve_fish_detector(ctx.resolver, &warns);
    out.reticle_cls = ctx.coastal_ai->resolve_reticle_classifier(ctx.resolver, &warns);
    for (const auto& w : warns) {
        detail::emit_debug(ctx, "[六池AI] " + w);
    }
    return out;
}

bool sleep_checked(TaskContext& ctx, double seconds, double deadline_s) {
    if (ctx.should_stop() || ctx.clock == nullptr) {
        return !ctx.should_stop();
    }
    const double now_s = ctx.clock->now_s();
    const double rem = std::min(seconds, std::max(0.0, deadline_s - now_s));
    if (rem <= 1e-6) {
        return !ctx.should_stop() && (now_s < deadline_s);
    }
    return common::sleep_interruptible(
        ctx.clock, rem, [&]() { return ctx.should_stop() || ctx.clock->now_s() >= deadline_s; }, 0.04);
}

CapturedSixFrame capture_six_frame(TaskContext& ctx, bool require_aspect_16_9) {
    CapturedSixFrame out{};
    if (ctx.should_stop()) {
        out.stopped = true;
        out.error = "手动停止";
        return out;
    }
    if (ctx.frames == nullptr) {
        out.error = "缺少截帧接口";
        return out;
    }
    auto cap = ctx.frames->capture();
    if (!cap.ok() || cap.value.empty()) {
        out.stopped = (cap.code == ErrorCode::TaskCancelled) || ctx.recheck_stopped();
        out.error = out.stopped ? "手动停止"
                                : (cap.ok() ? "截取到空画面" : ("截帧失败：" + cap.error));
        return out;
    }
    const int w = cap.value.width();
    const int h = cap.value.height();
    if (require_aspect_16_9 && !is_supported_aspect(w, h)) {
        out.aspect_invalid = true;
        out.error = "当前游戏画面为 " + std::to_string(w) + "×" + std::to_string(h) +
                    "，双排六池仅支持 16:9（如 1280×720 / 1920×1080），请调整后重试";
        return out;
    }
    out.raw = std::move(cap.value);
    out.norm_720 = normalize_frame_to_720(out.raw.view());
    if (out.norm_720.empty()) {
        out.error = "画面归一化至 1280×720 失败";
        return out;
    }
    out.ok = true;
    return out;
}

bool ensure_six_pond_rod_equipped(TaskContext& ctx,
                                  std::string_view context_label,
                                  double deadline_s,
                                  int max_attempts,
                                  bool* out_stopped) {
    if (out_stopped != nullptr) *out_stopped = false;
    if (ctx.hud_probe == nullptr || ctx.mapper == nullptr) {
        return false;
    }
    const int capped_attempts = std::clamp(max_attempts, 1, 3);
    for (int rod_try = 0; rod_try <= capped_attempts; ++rod_try) {
        if (ctx.should_stop()) {
            if (out_stopped != nullptr) *out_stopped = true;
            return false;
        }
        const auto cap = capture_six_frame(ctx, true);
        if (cap.stopped) {
            if (out_stopped != nullptr) *out_stopped = true;
            return false;
        }
        if (!cap.ok) {
            return false;
        }
        if (ctx.hud_probe->is_rod_equipped(cap.raw.view(), *ctx.mapper)) {
            return true;
        }
        if (rod_try >= capped_attempts) {
            return false;
        }
        detail::emit_info(ctx, std::string(context_label) + "未检测到手持鱼竿，正在自动切换鱼竿（第 " +
                                   std::to_string(rod_try + 1) + "/" +
                                   std::to_string(capped_attempts) + " 次）……");
        detail::ensure_rod_equipped(ctx, cap.raw.view());
        if (!sleep_checked(ctx, 0.45, deadline_s)) {
            if (out_stopped != nullptr) *out_stopped = ctx.should_stop();
            return false;
        }
    }
    return false;
}

void save_masked_debug_bmp(TaskContext& ctx,
                           const ImageView& frame_bgr,
                           std::string_view subdir,
                           std::string_view filename) {
    if (ctx.debug_root.empty() || frame_bgr.empty() || subdir.empty() || filename.empty()) {
        return;
    }
    auto is_safe_segment = [](std::string_view seg) noexcept -> bool {
        if (seg.empty() || seg == "." || seg == "..") return false;
        for (unsigned char c : seg) {
            if (c < 0x20u || c == '/' || c == '\\' || c == ':') return false;
        }
        return true;
    };
    if (!is_safe_segment(subdir) || !is_safe_segment(filename) || is_reparse_or_symlink_path(ctx.debug_root)) {
        return;
    }
    const std::filesystem::path sub_dir = ctx.debug_root / std::filesystem::path(subdir);
    const std::filesystem::path candidate = sub_dir / std::filesystem::path(filename);
    std::error_code ec;
    std::filesystem::create_directories(sub_dir, ec);
    if (ec || is_reparse_or_symlink_path(sub_dir) || is_reparse_or_symlink_path(candidate)) {
        return;
    }
    Image masked = Image::from_view(frame_bgr);
    if (!common::mask_diagnostic_uid_regions(masked)) {
        return;
    }
    (void)save_bmp_file(candidate, masked.view());
}

bool frames_visually_distinct(const ImageView& a, const ImageView& b) noexcept {
    if (a.empty() || b.empty() || a.width() != b.width() || a.height() != b.height() || a.channels() != b.channels()) {
        return true;
    }
    const int w = a.width();
    const int h = a.height();
    const int ch = a.channels();
    const int step_x = std::max(1, w / 40);
    const int step_y = std::max(1, h / 24);
    int diff_cnt = 0;
    for (int y = 0; y < h; y += step_y) {
        const std::uint8_t* ra = a.row(y);
        const std::uint8_t* rb = b.row(y);
        for (int x = 0; x < w; x += step_x) {
            const int off = x * ch;
            int d = 0;
            for (int c = 0; c < std::min(3, ch); ++c) {
                d += std::abs(static_cast<int>(ra[off + c]) - static_cast<int>(rb[off + c]));
            }
            if (d > 12) {
                ++diff_cnt;
                if (diff_cnt >= 4) {
                    return true;
                }
            }
        }
    }
    return false;
}

SixPondNavigator::SixPondNavigator(TaskContext& ctx,
                                   VirtualJoystick& stick,
                                   const SixPondAiModels& ai,
                                   bool use_onnx,
                                   bool enable_sprint,
                                   bool six_debug,
                                   double deadline_s)
    : ctx_(ctx),
      stick_(stick),
      ai_(ai),
      use_onnx_(use_onnx),
      enable_sprint_(enable_sprint),
      six_debug_(six_debug),
      deadline_s_(deadline_s) {
    const double eff_dpp = stick_.effective_deg_per_camera_px720();
    if (std::isfinite(eff_dpp) && eff_dpp > 1e-4) {
        ppd_ = std::clamp(1.0 / eff_dpp, kMinValidPpd, kMaxValidPpd);
    }
}

void SixPondNavigator::set_ppd(double ppd, bool mark_converged) noexcept {
    if (!std::isfinite(ppd)) return;
    ppd_ = std::clamp(ppd, kMinValidPpd, kMaxValidPpd);
    if (mark_converged) {
        ppd_samples_ = std::max(ppd_samples_, 2);
        stick_.set_calibrated_deg_per_camera_px720(1.0 / ppd_);
    }
}

void SixPondNavigator::record_online_ppd_sample(double measured_ppd) noexcept {
    if (!std::isfinite(measured_ppd) || measured_ppd < kMinValidPpd || measured_ppd > kMaxValidPpd) {
        return;
    }
    ++ppd_samples_;
    if (online_ppd_samples_.size() < 16u) {
        online_ppd_samples_.push_back(measured_ppd);
    }
    // 纯会话内存态在线平滑收敛（冷启动首测快速靠拢，后续低权重微调，永不落盘写脏配置文件）。
    const double gain = (ppd_samples_ == 1) ? 0.65 : ((ppd_samples_ <= 3) ? 0.35 : 0.18);
    const double bounded = (ppd_samples_ <= 1)
                               ? measured_ppd
                               : std::clamp(measured_ppd, 0.85 * ppd_, 1.15 * ppd_);
    ppd_ = std::clamp((1.0 - gain) * ppd_ + gain * bounded, kMinValidPpd, kMaxValidPpd);
    stick_.set_calibrated_deg_per_camera_px720(1.0 / ppd_);
}

void SixPondNavigator::log_debug(std::string_view msg) const {
    if (six_debug_ && !ctx_.should_stop()) {
        detail::emit_info(ctx_, std::string("[六池 Debug] ") + std::string(msg));
    }
}

bool SixPondNavigator::pitch_to_top_down(bool initial) {
    PETIT_OP_SPAN(common::OpCategory::CameraTurn, "six_pond_pitch_top");
    if (ctx_.should_stop()) {
        return false;
    }
    PitchControlConfig pcfg{};
    pcfg.max_limit_steps = initial ? 3 : 2;
    pcfg.max_elapsed_s = initial ? 0.95 : 0.65;
    PitchController ctrl = PitchController::for_task(ctx_, stick_, pcfg);
    const PitchDriveResult r = ctrl.drive_to_limit(PitchDirection::Down);
    if (r.stopped || ctx_.should_stop()) {
        return false;
    }
    top_down_pitched_ = true;
    if (initial) {
        (void)sleep_checked(ctx_, 0.04, deadline_s_);
    }
    return true;
}

bool SixPondNavigator::burst_yaw(double dx_720, bool resume_move) {
    PETIT_OP_SPAN(common::OpCategory::CameraTurn, "six_pond_burst_yaw");
    if (ctx_.should_stop()) {
        return false;
    }
    if (std::abs(dx_720) < 1.0) {
        return true;
    }
    // VirtualJoystick::drag_camera 内部已按 kMaxCameraSegDx720 恒速分段并守住段间冷却；
    // 若跨进程触控偶发瞬态丢段失败，在未停止前提下自动补试一次，根治单次瞬态触发 10s 自动恢复。
    if (stick_.drag_camera(dx_720, 0.0, 6, 0.018, resume_move)) {
        return true;
    }
    if (ctx_.should_stop()) {
        return false;
    }
    (void)sleep_checked(ctx_, 0.045, deadline_s_);
    return !ctx_.should_stop() && stick_.drag_camera(dx_720, 0.0, 6, 0.018, resume_move);
}

DirectedWaterHeading SixPondNavigator::estimate_directed_heading(const ImageView& raw_frame,
                                                                 const ImageView& norm_720,
                                                                 detail::PondSceneSegment* io_scene) const {
    detail::PondSceneSegment local_scene{};
    detail::PondSceneSegment* scene_ptr = io_scene;
    if (scene_ptr == nullptr || scene_ptr->water.mask_small.empty()) {
        if (!raw_frame.empty() && ctx_.mapper != nullptr) {
            local_scene = segment_water(raw_frame);
            if (io_scene != nullptr) {
                *io_scene = local_scene;
                scene_ptr = io_scene;
            } else {
                scene_ptr = &local_scene;
            }
        }
    }
    const ImageView water_v = (scene_ptr != nullptr) ? scene_ptr->water.mask_small.view() : ImageView{};
    const ImageView white_v = (scene_ptr != nullptr) ? scene_ptr->white_line_mask.view() : ImageView{};
    return estimate_directed_water_heading(water_v, white_v, norm_720);
}

std::optional<double> SixPondNavigator::estimate_heading(const ImageView& raw_frame,
                                                         const ImageView& norm_720,
                                                         Image* out_water_small) const {
    detail::PondSceneSegment scene{};
    const DirectedWaterHeading h = estimate_directed_heading(raw_frame, norm_720, &scene);
    if (out_water_small != nullptr && !scene.water.mask_small.empty()) {
        *out_water_small = std::move(scene.water.mask_small);
    }
    return h.fine_yaw_deg;
}

SixPondNavigator::YawReadResult SixPondNavigator::read_heading() {
    YawReadResult out{};
    for (int i = 0; i < 6; ++i) {
        if (ctx_.should_stop()) {
            out.stopped = true;
            out.error = "手动停止";
            return out;
        }
        const auto cap = capture_six_frame(ctx_, true);
        if (cap.stopped) {
            out.stopped = true;
            out.error = cap.error;
            return out;
        }
        if (!cap.ok) {
            out.error = cap.error;
            return out;
        }
        detail::PondSceneSegment scene{};
        const DirectedWaterHeading h = estimate_directed_heading(cap.raw.view(), cap.norm_720.view(), &scene);
        if (h.fine_yaw_deg.has_value()) {
            out.ok = true;
            out.raw = cap.raw;
            out.norm_720 = cap.norm_720;
            out.water_small = std::move(scene.water.mask_small);
            out.white_line_mask = std::move(scene.white_line_mask);
            out.heading = h;
            out.yaw_deg = *h.fine_yaw_deg;
            return out;
        }
        if (i == 2) {
            log_debug("angle_retry");
        }
        if (!sleep_checked(ctx_, 0.075, deadline_s_)) {
            out.stopped = true;
            out.error = "手动停止";
            return out;
        }
    }
    out.error = "持续无法确定岸边角度";
    return out;
}

Result<Image> SixPondNavigator::turn_degrees(double deg, bool resume_move) {
    PETIT_OP_SPAN(common::OpCategory::CameraTurn, "six_pond_turn");
    auto rd = read_heading();
    if (!rd.ok) {
        return Result<Image>::failure(rd.error);
    }
    Image cur_720 = std::move(rd.norm_720);
    double a = rd.yaw_deg;
    double remaining = deg + a;

    const double stop_tol_deg = (std::abs(deg) >= 30.0) ? 2.80 : 2.20;
    if (std::abs(remaining) < stop_tol_deg) {
        return Result<Image>::success(std::move(cur_720));
    }

    int stalled = 0;
    int no_motion = 0;
    int sign_flip_osc = 0;
    double prev_rem_sign = 0.0;
    double probe_x = 0.0;
    double probe_angle = 0.0;
    const double turn_t0_s = (ctx_.clock != nullptr) ? ctx_.clock->now_s() : 0.0;
    PolarSignature cur_polar = compute_polar_signature(cur_720.view());

    // 硬上限 9 轮且 <=2.2s，并加入正负翻转震荡熔断，彻底杜绝走廊石坎边 -8°<->+27° 死循环 52 轮（v3_r7 14s 事故）。
    for (int iter = 0; iter < 9; ++iter) {
        if (ctx_.should_stop()) {
            return Result<Image>::failure("手动停止");
        }
        if (std::abs(remaining) < stop_tol_deg || (iter >= 2 && std::abs(remaining) <= 3.6)) {
            return Result<Image>::success(std::move(cur_720));
        }
        if (ctx_.clock != nullptr && iter >= 3 && (ctx_.clock->now_s() - turn_t0_s) >= 2.2) {
            if (std::abs(remaining) <= 8.5) {
                return Result<Image>::success(std::move(cur_720));
            }
            return Result<Image>::failure("镜头角度校准超时熔断");
        }
        // 冷启动（ppd_samples_==0）用 45° 探测段在线收敛内存 ppd（摊薄移动端 ~18px 拖拽起手死区），
        // 一旦收敛即允许单步直达 95°，零历史脏盘污染。
        const double cap = (ppd_samples_ < 1) ? std::min(240.0, 45.0 * ppd_) : std::min(1560.0, 95.0 * ppd_);
        double dx = std::clamp(remaining * ppd_, -cap, cap);
        if (std::abs(dx) < 22.0) {
            const double sign = (dx >= 0.0) ? 1.0 : -1.0;
            dx = sign * std::min(46.0, std::abs(dx) + 12.0 + 10.0 * static_cast<double>(stalled));
        } else if (stalled > 0 && std::abs(dx) < 38.0) {
            const double sign = (dx >= 0.0) ? 1.0 : -1.0;
            dx = sign * std::min(48.0, std::abs(dx) + 14.0 * static_cast<double>(stalled));
        }
        if (!burst_yaw(dx, resume_move)) {
            return Result<Image>::failure("水平转镜失败");
        }
        if (!sleep_checked(ctx_, (std::abs(dx) > 260.0) ? 0.075 : 0.055, deadline_s_)) {
            return Result<Image>::failure("手动停止");
        }
        auto next_rd = read_heading();
        if (!next_rd.ok) {
            return Result<Image>::failure(next_rd.error);
        }
        cur_720 = std::move(next_rd.norm_720);
        const double b = next_rd.yaw_deg;
        PolarSignature next_polar = compute_polar_signature(cur_720.view());
        const PolarShiftResult ps = estimate_polar_rotation_shift(cur_polar, next_polar);
        cur_polar = std::move(next_polar);

        const double predicted = dx / std::max(1.0, ppd_);
        no_motion = (ps.delta_deg == 0 && ps.quality > 0.94 && std::abs(dx) >= 24.0) ? (no_motion + 1) : 0;
        if (no_motion >= 5 && std::abs(remaining) > 3.5) {
            return Result<Image>::failure("连续五次转向后场景未转动，请检查触控授权与前台状态");
        }
        const double ps_deg = static_cast<double>(ps.delta_deg);
        // 若多段拖拽偶发丢段，polar 实测值与预期同向且严格远离 0°/90° 对称混叠区（18°<=|ps|<=72°）时采信 polar，
        // 防止 90° 中心对称池场景下 ps≈0°@0.45 混叠峰被误当成未转而重复多转 90°。
        const bool polar_partial_trust =
            (ps.quality >= 0.38 && (ps_deg * dx > 0.0) &&
             std::abs(ps_deg) >= 18.0 && std::abs(ps_deg) <= 72.0 &&
             std::abs(ps_deg) <= std::abs(predicted) + 22.0);
        const double change =
            (ps.quality < 0.27 || (!polar_partial_trust && std::abs(ps_deg - predicted) > 22.0))
                ? predicted
                : ps_deg;
        const double delta = unwrap_grid_angle(a, b, change, 90.0);
        log_debug("turn iter=" + std::to_string(iter) + " rem=" + format_fixed(remaining, 2) +
                  " dx=" + format_fixed(dx, 1) + " a=" + format_fixed(a, 2) + " b=" + format_fixed(b, 2) +
                  " ps=" + std::to_string(ps.delta_deg) + "@" + format_fixed(ps.quality, 2) +
                  " delta=" + format_fixed(delta, 2) + " ppd=" + format_fixed(ppd_, 3));
        const bool clean_turn_obs = (std::abs(delta - predicted) < 15.0);
        if (clean_turn_obs) {
            probe_x += dx;
            probe_angle += delta;
        }
        if (std::abs(probe_angle) > 2.0) {
            const double ratio = probe_x / probe_angle;
            // 仅在大角转动（>=35°）上采样 ppd，防止短角 ~25° 把触控死区虚摊为偏高 ppd。
            if (ratio >= kMinValidPpd && ratio <= kMaxValidPpd && std::abs(probe_angle) >= 35.0 && stalled == 0) {
                record_online_ppd_sample(ratio);
                probe_x = 0.0;
                probe_angle = 0.0;
            }
        }
        stalled = (std::abs(delta) < 0.25) ? (stalled + 1) : 0;
        if (stalled >= 3 && std::abs(remaining) <= 3.8) {
            // 余角已落在站位验证（±5°）与行进纠偏容差内，放行避免死区微拖反复失败触发 10s 自动恢复。
            return Result<Image>::success(std::move(cur_720));
        }
        if (stalled >= 4) {
            return Result<Image>::failure("水平镜头没有响应");
        }
        const double next_rem = remaining - delta;
        if (detect_turn_oscillation_flip(remaining, delta, prev_rem_sign, sign_flip_osc)) {
            log_debug("turn_osc_break iter=" + std::to_string(iter) + " rem=" + format_fixed(next_rem, 2));
            if (std::abs(next_rem) <= 9.0) {
                return Result<Image>::success(std::move(cur_720));
            }
            return Result<Image>::failure("镜头角度正负震荡熔断");
        }
        remaining = next_rem;
        a = b;
    }
    if (std::abs(remaining) > 2.5) {
        return Result<Image>::failure("镜头角度校准未收敛");
    }
    return Result<Image>::success(std::move(cur_720));
}

detail::PondSceneSegment SixPondNavigator::segment_water(const ImageView& frame_raw) const {
    if (ctx_.mapper == nullptr || frame_raw.empty()) {
        return {};
    }
    // 六池路径直接消费 4 类 inland_seg_v7（同帧保留 water + white_line + soil），
    // 并旁路 filter_decorative_tiled_water_mask，彻底杜绝雪地反光水面被硬编码亮白瓷砖规则挖成 wpx=0，
    // 同时零修改公共 pond_vision_ops.cpp 守住跨任务零回归红线。
    InlandWaterSceneSegment shared =
        segment_inland_water_scene(frame_raw, ctx_.mapper, ai_.inland_seg, use_onnx_);
    detail::PondSceneSegment out{};
    out.white_line_mask = std::move(shared.white_line_mask);
    out.soil_mask = std::move(shared.soil_mask);
    out.water = std::move(shared.water);
    out.hud_valid = std::move(shared.hud_valid);
    out.size = shared.size;
    out.from_onnx = shared.from_onnx;
    out.water_px = shared.water_px;
    out.soil_px = shared.soil_px;
    return out;
}

bool SixPondNavigator::verify_station(const SixPondStation& station,
                                      int current_leg,
                                      const ImageView& raw_frame,
                                      const ImageView& norm_720,
                                      LandingSnapshot* out_landing,
                                      bool log_wait,
                                      std::optional<double> precomputed_yaw,
                                      bool allow_station_relaxed,
                                      const ImageView& precomputed_water_small,
                                      const ImageView& precomputed_white_line,
                                      double double_near_front_min) {
    const double now_s = (ctx_.clock != nullptr) ? ctx_.clock->now_s() : 0.0;
    Image water_small = !precomputed_water_small.empty() ? Image::from_view(precomputed_water_small) : Image{};
    Image white_line = !precomputed_white_line.empty() ? Image::from_view(precomputed_white_line) : Image{};
    if (water_small.empty() && !raw_frame.empty() && ctx_.mapper != nullptr) {
        auto seg = segment_water(raw_frame);
        water_small = std::move(seg.water.mask_small);
        if (white_line.empty()) {
            white_line = std::move(seg.white_line_mask);
        }
    }
    if (water_small.empty()) {
        return false;
    }

    std::optional<double> yaw = precomputed_yaw;
    if (!yaw.has_value()) {
        yaw = estimate_six_pond_yaw(norm_720, water_small.view(), white_line.view());
    }
    if (!yaw.has_value() || std::abs(*yaw) > 5.0) {
        return false;
    }

    const auto mark = detect_water_topology_pose(
        station, water_small.view(), yaw, allow_station_relaxed, double_near_front_min);
    if (!mark.has_value()) {
        if (log_wait) {
            const auto cov = compute_station_water_fractions(water_small.view(), station);
            log_debug("定位 " + std::string(station.name) + " 等待水面拓扑确认：左 " +
                      format_fixed(cov.left * 100.0, 1) + "% 右 " + format_fixed(cov.right * 100.0, 1) + "%");
        }
        return false;
    }

    if (out_landing != nullptr) {
        out_landing->leg = current_leg;
        out_landing->timestamp_s = now_s;
        out_landing->frame_720 = Image::from_view(norm_720);
        out_landing->water_mask_small = std::move(water_small);
        out_landing->white_line_mask = std::move(white_line);
        out_landing->yaw_deg = *yaw;
        out_landing->mark_720 = *mark;
    }
    return true;
}

Result<LandingSnapshot> SixPondNavigator::stand_at_station(const SixPondStation& station,
                                                           int current_leg,
                                                           bool trusted_leg) {
    PETIT_OP_SPAN(common::OpCategory::Navigation, "six_pond_stand");
    LandingSnapshot snap{};
    // 进场先读一次当前航向：已基本对正（<=2.8°）直接校验跳过冗余 turn_degrees(0.0)。
    if (const auto pre = capture_six_frame(ctx_, true); pre.ok) {
        detail::PondSceneSegment pre_seg{};
        const auto pre_h = estimate_directed_heading(pre.raw.view(), pre.norm_720.view(), &pre_seg);
        if (pre_h.fine_yaw_deg.has_value() && std::abs(*pre_h.fine_yaw_deg) <= 2.8 &&
            verify_station(station, current_leg, pre.raw.view(), pre.norm_720.view(), &snap,
                           /*log_wait=*/false, pre_h.fine_yaw_deg, /*allow_station_relaxed=*/!trusted_leg,
                           pre_seg.water.mask_small.view(), pre_seg.white_line_mask.view())) {
            return Result<LandingSnapshot>::success(std::move(snap));
        }
        if (!pre_h.fine_yaw_deg.has_value() || std::abs(*pre_h.fine_yaw_deg) > 2.8) {
            if (auto t = turn_degrees(0.0); !t.ok()) {
                return Result<LandingSnapshot>::failure(t.error);
            }
        }
    } else if (pre.stopped) {
        return Result<LandingSnapshot>::failure("手动停止");
    } else if (auto t = turn_degrees(0.0); !t.ok()) {
        return Result<LandingSnapshot>::failure(t.error);
    }
    for (int i = 0; i < 4; ++i) {
        const auto cap = capture_six_frame(ctx_, true);
        if (!cap.ok) return Result<LandingSnapshot>::failure(cap.error);
        detail::PondSceneSegment seg{};
        const auto h = estimate_directed_heading(cap.raw.view(), cap.norm_720.view(), &seg);
        if (verify_station(station, current_leg, cap.raw.view(), cap.norm_720.view(), &snap,
                           /*log_wait=*/true, h.fine_yaw_deg, /*allow_station_relaxed=*/!trusted_leg,
                           seg.water.mask_small.view(), seg.white_line_mask.view())) {
            return Result<LandingSnapshot>::success(std::move(snap));
        }
        if (!sleep_checked(ctx_, 0.06, deadline_s_)) {
            return Result<LandingSnapshot>::failure("手动停止");
        }
    }

    // 站位未确认：松开摇杆进入静止重定位，基于纯水体掩膜拓扑复核
    stop_moving(TouchReleaseReason::Interact);
    detail::emit_info(ctx_, std::string(station.name) + " 钓位暂时看不清，暂停移动并重新定位");
    int hits = 0;
    bool adjusted = false;
    for (int i = 0; i < 8; ++i) {
        if (!sleep_checked(ctx_, 0.12, deadline_s_)) {
            return Result<LandingSnapshot>::failure("手动停止");
        }
        const auto cap = capture_six_frame(ctx_, true);
        if (!cap.ok) return Result<LandingSnapshot>::failure(cap.error);
        if (ctx_.hud_probe != nullptr && !ctx_.hud_probe->is_idle_hud(cap.raw.view(), *ctx_.mapper)) {
            hits = 0;
            continue;
        }
        if (verify_station(station, current_leg, cap.raw.view(), cap.norm_720.view(), &snap,
                           /*log_wait=*/false, std::nullopt, /*allow_station_relaxed=*/true)) {
            if (++hits >= 2) {
                return Result<LandingSnapshot>::success(std::move(snap));
            }
            continue;
        }
        hits = 0;
        if (i == 1 && !top_down_pitched_) {
            (void)pitch_to_top_down(/*initial=*/false);
        }
        if (!adjusted && i >= 2) {
            const auto yaw = estimate_heading(cap.raw.view(), cap.norm_720.view());
            if (yaw.has_value() && std::abs(*yaw) >= 0.8 && std::abs(*yaw) <= 12.0) {
                (void)turn_degrees(0.0);
                adjusted = true;
            }
        }
    }
    return Result<LandingSnapshot>::failure("多次核验后仍无法确认 " + std::string(station.name) + " 钓位，请检查站位和朝向");
}

bool SixPondNavigator::keep_moving_forward(const ImageView* frame_for_sprint,
                                           double stick_angle_rad) {
    if (ctx_.should_stop()) {
        return false;
    }
    CruiseControlOptions copts{};
    copts.enforce_outer_ring = true;
    copts.sprint_requested = enable_sprint_;
    if (!stick_.drive_cruise(stick_angle_rad, 1.0, copts)) {
        if (ctx_.should_stop()) return false;
        (void)sleep_checked(ctx_, 0.035, deadline_s_);
        if (ctx_.should_stop() || !stick_.drive_cruise(stick_angle_rad, 1.0, copts)) {
            return false;
        }
    }
    if (enable_sprint_ && frame_for_sprint != nullptr && !frame_for_sprint->empty() && ctx_.mapper != nullptr) {
        // 使用实测冲刺环精确中心 (960, 590) 的全天候相对检测 + 连续 2 帧灭环防抖（防高延迟旧帧误关疾跑）。
        const bool visual_sprint = detect_six_pond_sprinting_relative(*frame_for_sprint, *ctx_.mapper);
        if (visual_sprint) {
            sprint_off_streak_ = 0;
        } else {
            ++sprint_off_streak_;
            const double now_s = (ctx_.clock != nullptr) ? ctx_.clock->now_s() : 0.0;
            if (sprint_off_streak_ >= 2 && sprint_taps_this_leg_ < 2 && (now_s - last_sprint_tap_s_) >= 0.60) {
                const Point sp_pt = ctx_.mapper->map_pt_720(960.0, 590.0);
                if (stick_.tap_action(sp_pt, 0.050, /*resume_move=*/true)) {
                    last_sprint_tap_s_ = (ctx_.clock != nullptr) ? ctx_.clock->now_s() : now_s;
                    ++sprint_taps_this_leg_;
                    sprint_off_streak_ = 0;
                }
            }
        }
    }
    return true;
}

void SixPondNavigator::stop_moving(TouchReleaseReason reason) noexcept {
    stick_.release_sprint_hold(reason, /*clear_sprinting=*/true);
    stick_.release_move(reason);
}

SixPondNavigator::AdvanceOutcome SixPondNavigator::advance_to_station(const SixPondStation& from_station,
                                                                      const SixPondStation& dest_station,
                                                                      int current_leg,
                                                                      const TransitHookFn& transit_hook,
                                                                      double pre_turn_deg,
                                                                      double open_loop_pre_yaw_deg,
                                                                      bool turbo_moving_turn,
                                                                      bool /*outward_turn_bias*/,
                                                                      const ArrivalProbeFn& arrival_probe,
                                                                      bool rolling_entry) {
    PETIT_OP_SPAN(common::OpCategory::Navigation, "six_pond_advance");
    AdvanceOutcome out{};
    const double leg_t0_s = (ctx_.clock != nullptr) ? ctx_.clock->now_s() : 0.0;
    detail::emit_info(ctx_, "换位：" + std::string(from_station.name) + " → " + std::string(dest_station.name) +
                                "（面朝" + std::string(dest_station.heading_zh) + "）");

    // 1. 第一性原理冷启动并发换位：
    // - 多指后端从第 1 段起即直接走并发转跑（彻底消除前 2 段停步 normal 冷启动税与短角 36° 触控死区虚高 ppd）；
    // - 首段落地 0.34s 后由同分布 online_ppd_refine 自动收敛至设备真实 ppd（精度 <0.5°），零磁盘标定依赖。
    const bool can_moving_turn = turbo_moving_turn && stick_.is_multitouch();
    const SixPondLegKind leg_kind = classify_leg_kind(from_station, dest_station);
    bool moved_during_turn = false;
    bool pre_turn_sprint_ok = false;
    double moving_turn_cmd_deg = 0.0;
    double moving_turn_cmd_dx = 0.0;
    sprint_taps_this_leg_ = 0;
    sprint_off_streak_ = 0;
    if (!rolling_entry) {
        last_sprint_tap_s_ = -1e9;
    }

    // 方案 A Stage A3-v3（Helium 50a8c6ef 全片实锤一分为二）：
    // 仅在长腿（leaving_single == true，即 a2→b1 / b2→a1，开阔粉毯转角）于 burst_yaw 前用纯净 0+2 双指提前点亮冲刺（实省 ~0.48s/段）；
    // 短腿（a1→a2 / b1→b2，含 +37° open_loop）转角余量窄，严禁前置冲刺，完整保留过弯后再点按。
    auto try_pre_turn_sprint = [&]() -> bool {
        if (!enable_sprint_ || rolling_entry || ctx_.mapper == nullptr) {
            return false;
        }
        const Point sp_pt = ctx_.mapper->map_pt_720(960.0, 590.0);
        if (stick_.tap_action(sp_pt, 0.045, /*resume_move=*/true)) {
            last_sprint_tap_s_ = (ctx_.clock != nullptr) ? ctx_.clock->now_s() : 0.0;
            ++sprint_taps_this_leg_;
            // 方案 A Stage A8e（跨 215+ 长腿统计铁证：滚转过站 0/113=0.0% bad_yaw vs 停步长腿 5/102=4.9% 吞 45° 段）：
            // tap_action 抬指后仅带 30ms 间隔，紧接 contact 1 burst_yaw 偶发 Unity 多指吞段；
            // 补足 75ms 净冷却（合计 ~105ms 贴齐 kCameraSegmentGapS），同时角色已处于满速前冲零停顿。
            (void)sleep_checked(ctx_, 0.075, deadline_s_);
            return true;
        }
        return false;
    };

    if (can_moving_turn && std::abs(open_loop_pre_yaw_deg) >= 5.0) {
        const double rem_deg = std::clamp(open_loop_pre_yaw_deg, 5.0, 90.0);
        const double mid_screen_rad = (-90.0 + 0.66 * rem_deg) * (kPi / 180.0);
        CruiseControlOptions copts{};
        copts.enforce_outer_ring = true;
        copts.sprint_requested = enable_sprint_;
        if (stick_.drive_cruise(mid_screen_rad, 1.0, copts)) {
            // open_loop_pre_yaw_deg 仅在离开双池站（a1/b1 +37°）进入短边时触发，严禁前置冲刺防满速擦白石沿。
            const double cmd_dx = rem_deg * ppd_;
            if (!burst_yaw(cmd_dx, /*resume_move=*/true)) {
                stop_moving(TouchReleaseReason::Risk);
                if (ctx_.should_stop()) {
                    out.stopped = true;
                    out.error = "手动停止";
                    return out;
                }
                detail::emit_debug(ctx_, "[SIX][LEG_FALLBACK] 并发开环补转触控未完成，自动回正");
                (void)sleep_checked(ctx_, 0.070, deadline_s_);
                const auto chk = capture_six_frame(ctx_, true);
                const auto chk_yaw = chk.ok ? estimate_heading(chk.raw.view(), chk.norm_720.view()) : std::nullopt;
                if (!chk_yaw.has_value() || std::abs(*chk_yaw) > 22.0) {
                    (void)burst_yaw(0.5 * rem_deg * ppd_, /*resume_move=*/false);
                    (void)sleep_checked(ctx_, 0.070, deadline_s_);
                }
                const auto rem_turn = turn_degrees(0.0, /*resume_move=*/false);
                if (!rem_turn.ok()) {
                    out.stopped = ctx_.should_stop();
                    out.error = rem_turn.error;
                    return out;
                }
                moved_during_turn = true;
            } else {
                moved_during_turn = true;
                moving_turn_cmd_deg = rem_deg;
                moving_turn_cmd_dx = cmd_dx;
            }
        }
    } else if (can_moving_turn && std::abs(pre_turn_deg - 90.0) < 1.0) {
        // 恒定安全外弧：
        // - SINGLE -> DOUBLE（长边）：1.8x 满速入弯（rolling_entry 或 pre_turn_sprint_ok）使用已验证外弧 -0.27π；
        // - DOUBLE -> SINGLE（短边）：温和避角弧 (-0.065π, -0.345π)。
        const bool leaving_single = !from_station.is_double();
        // 方案 A Stage A3-v6（a3e Helium 47491751 +2.3s 帧网格铁证）：
        // seg1_rad=-0.14π 起步东北斜走会直接钩挂 a2 右端凸起白石 L 角（L2 3.22s trims=2 / L6 3.04s trims=1 且熄冲刺），
        // 而 a3d seg1_rad=-0.05π 9/9 零钩角全 <=2.54s；故第 1 段恢复 -0.05π 干净东出避角，第 2 段保持 -0.36π 收回走廊甜区。
        const double seg1_rad = leaving_single ? (-0.05 * kPi) : (-0.065 * kPi);
        CruiseControlOptions copts{};
        copts.enforce_outer_ring = true;
        copts.sprint_requested = enable_sprint_;
        if (stick_.drive_cruise(seg1_rad, 1.0, copts)) {
            if (leaving_single) {
                pre_turn_sprint_ok = try_pre_turn_sprint();
            }
            const double seg2_rad =
                leaving_single
                    ? ((rolling_entry ? -0.27 : (pre_turn_sprint_ok ? -0.36 : -0.35)) * kPi)
                    : (-0.345 * kPi);
            const double half_dx = 45.0 * ppd_;
            if (!burst_yaw(half_dx, /*resume_move=*/true)) {
                stop_moving(TouchReleaseReason::Risk);
                if (ctx_.should_stop()) {
                    out.stopped = true;
                    out.error = "手动停止";
                    return out;
                }
                detail::emit_debug(ctx_, "[SIX][LEG_FALLBACK] 并发前段 45° 触控未完成，检测水岸回正");
                (void)sleep_checked(ctx_, 0.070, deadline_s_);
                const auto chk = capture_six_frame(ctx_, true);
                const auto chk_yaw = chk.ok ? estimate_heading(chk.raw.view(), chk.norm_720.view()) : std::nullopt;
                if (!chk_yaw.has_value()) {
                    (void)burst_yaw(45.0 * ppd_, /*resume_move=*/false);
                    (void)sleep_checked(ctx_, 0.070, deadline_s_);
                    const auto rem_turn = turn_degrees(0.0, /*resume_move=*/false);
                    if (!rem_turn.ok()) {
                        out.stopped = ctx_.should_stop();
                        out.error = rem_turn.error;
                        return out;
                    }
                    moved_during_turn = true;
                }
            } else {
                (void)stick_.drive_cruise(seg2_rad, 1.0, copts);
                // 严禁在两段 45° burst_yaw 之间插入 contact 2 疾跑点击（v3_r7 实锤 65ms 抬指触发多指吞段丢 35°，
                // 直接斜撞中间过道左池石坎）；保持 0+1 纯净双指 90° 过弯，转正入直道后立即干净点按 (960, 590)。
                if (!burst_yaw(half_dx, /*resume_move=*/true)) {
                    stop_moving(TouchReleaseReason::Risk);
                    if (ctx_.should_stop()) {
                        out.stopped = true;
                        out.error = "手动停止";
                        return out;
                    }
                    detail::emit_debug(ctx_, "[SIX][LEG_FALLBACK] 并发后段 45° 触控未完成，补转回正 0°");
                    (void)burst_yaw(45.0 * ppd_, /*resume_move=*/false);
                    (void)sleep_checked(ctx_, 0.070, deadline_s_);
                    const auto rem_turn = turn_degrees(0.0, /*resume_move=*/false);
                    if (!rem_turn.ok()) {
                        out.stopped = ctx_.should_stop();
                        out.error = rem_turn.error;
                        return out;
                    }
                    moved_during_turn = true;
                } else {
                    moved_during_turn = true;
                    moving_turn_cmd_deg = 90.0;
                    moving_turn_cmd_dx = 2.0 * half_dx;
                }
            }
        }
    }

    if (!moved_during_turn) {
        stop_moving(TouchReleaseReason::SharpTurn);
        if (std::abs(open_loop_pre_yaw_deg) >= 5.0) {
            if (!burst_yaw(open_loop_pre_yaw_deg * ppd_, /*resume_move=*/false)) {
                out.stopped = ctx_.should_stop();
                out.error = "开环补转水平镜头失败";
                return out;
            }
            if (!sleep_checked(ctx_, 0.070, deadline_s_)) {
                out.stopped = true;
                out.error = "手动停止";
                return out;
            }
            const auto trim = turn_degrees(0.0, /*resume_move=*/false);
            if (!trim.ok()) {
                out.stopped = ctx_.should_stop();
                out.error = trim.error;
                return out;
            }
        } else if (std::abs(pre_turn_deg) >= 0.5) {
            const auto turned = turn_degrees(pre_turn_deg, /*resume_move=*/false);
            if (!turned.ok()) {
                out.stopped = ctx_.should_stop();
                out.error = turned.error;
                return out;
            }
        }
    }

    double current_stick_rad = -kPi * 0.5;
    if (!keep_moving_forward(nullptr, current_stick_rad)) {
        out.stopped = ctx_.should_stop();
        out.error = "启动前进摇杆失败";
        return out;
    }
    if (enable_sprint_ && !rolling_entry && !pre_turn_sprint_ok && ctx_.mapper != nullptr) {
        // 若前置冲刺未执行（非并发回退路径），转弯结束后补按一次冲刺真中心 (960, 590)。
        const double pre_tap_wait_s = moved_during_turn ? 0.020 : 0.040;
        if (sleep_checked(ctx_, pre_tap_wait_s, deadline_s_)) {
            const Point sp_pt = ctx_.mapper->map_pt_720(960.0, 590.0);
            if (stick_.tap_action(sp_pt, 0.060, /*resume_move=*/true)) {
                last_sprint_tap_s_ = (ctx_.clock != nullptr) ? ctx_.clock->now_s() : 0.0;
                ++sprint_taps_this_leg_;
            }
        }
    }

    // 2. 单层闭环巡航主循环：
    // - 每帧仅 1 次 segment_water（同步服务航向、横向水沿伺服与到站拓扑核验，零重复推理）；
    // - 取消 0.48s LEG_YAW_RECOVER 急刹与 LEG_TIMEOUT_RETRY 拖延，改为不停步在线微修 + 单层 ZNCC 脱困；
    // - 并发落定后自动利用残余偏航在线精修内存 ppd，长周期保持零系统性偏航。
    double start_s = ctx_.clock->now_s();
    const double earliest_s = moved_during_turn
                                  ? (dest_station.is_double() ? 0.45 : 0.14)
                                  : (dest_station.is_double() ? 0.90 : 0.28);
    double deadline_leg_s = dest_station.is_double() ? (moved_during_turn ? 5.4 : 7.0) : 3.8;
    // 方案 A Stage A6d（a6b 9/11 短边 trims=1 与 a6c yaw=+18.78°/+23.17° 欠转实锤）：
    // 短边（a1→a2 / b1→b2）转完后已自带 ~80ms 冲刺点按缓冲且全段仅需 ~0.22s 到站，
    // 提前至 elapsed>=0.16s 启动不停步在线修偏（长边保持 0.36s 防弯后残余惯性）。
    double next_trim_s = moved_during_turn ? (dest_station.is_double() ? 0.36 : 0.16) : 0.40;
    int severe_yaw_streak = 0;
    int null_yaw_streak = 0;
    int yaw_trim_streak = 0;
    int fast_unstick_count = 0;
    double last_unstick_s = -1e9;
    bool online_ppd_updated = false;
    std::optional<double> prev_stable_yaw_for_ppd;

    Image progress_ref_720{};
    double progress_ref_s = start_s;
    std::optional<double> progress_ref_edge_x;
    bool has_smooth_left_edge = false;
    double smooth_left_edge_val = 360.0;
    int lost_edge_frames = 0;

    int hits = 0;
    bool hit1_empty_roll_ok = false;
    LandingSnapshot prev_hit{};
    LandingSnapshot cur_hit{};

    while (!ctx_.should_stop()) {
        const double loop_sleep_s = ((ctx_.clock->now_s() - start_s) >= earliest_s) ? 0.014 : 0.024;
        if (!sleep_checked(ctx_, loop_sleep_s, deadline_s_)) {
            out.stopped = true;
            out.error = "手动停止";
            break;
        }
        const auto cap = capture_six_frame(ctx_, true);
        if (cap.stopped) {
            out.stopped = true;
            out.error = cap.error;
            break;
        }
        if (!cap.ok) {
            out.error = cap.error;
            break;
        }
        const ImageView raw_view = cap.raw.view();
        const double now_s = ctx_.clock->now_s();
        const double elapsed = now_s - start_s;

        // 单帧单次分割 + 全天候零色值有向航向估计
        detail::PondSceneSegment seg{};
        const DirectedWaterHeading h = estimate_directed_heading(raw_view, cap.norm_720.view(), &seg);
        const auto yaw = h.fine_yaw_deg;

        // 横向水沿连续比例伺服（仅在巡航对正后启用，带死区防画龙 + 2 帧防抖防 wpx=0 跳变）
        std::optional<double> cur_left_edge_x;
        if (!seg.water.mask_small.empty() && seg.water_px >= 4000) {
            const SixPondWaterSdf sdf = compute_water_sdf_small(seg.water.mask_small.view());
            cur_left_edge_x = sdf.measure_left_bank_edge_x_720();
        }
        if (cur_left_edge_x.has_value() && *cur_left_edge_x >= 120.0 && *cur_left_edge_x <= 630.0) {
            lost_edge_frames = 0;
            smooth_left_edge_val = has_smooth_left_edge
                                       ? (0.55 * smooth_left_edge_val + 0.45 * (*cur_left_edge_x))
                                       : *cur_left_edge_x;
            has_smooth_left_edge = true;
        } else if (++lost_edge_frames >= 3) {
            has_smooth_left_edge = false;
        }

        current_stick_rad = -kPi * 0.5;
        const double servo_start_s = (leg_kind == SixPondLegKind::CorridorLong) ? 0.28 : 0.42;
        const double servo_max_yaw = (leg_kind == SixPondLegKind::CorridorLong) ? 16.0 : 6.5;
        if (elapsed >= servo_start_s && yaw.has_value() && std::abs(*yaw) <= servo_max_yaw && has_smooth_left_edge) {
            const double x_edge = smooth_left_edge_val;
            if (leg_kind == SixPondLegKind::CorridorLong) {
                // 顺时针中间长过道（a2->b1 / b2->a1）不变量：左侧恒为蓝色水池石坎，右侧恒为宽阔粉红地毯主道。
                // 目标走廊带右移至 x_edge ∈ [290, 395] 远离左池石坎与 A3/A2 凸起石墩角；
                // 放宽至 |yaw|<=16° 持续生效，x_edge>450 时强右偏 (-0.30π) 立刻回粉毯主道。
                if (x_edge > 450.0) {
                    const double corr = std::clamp(0.16 * kPi + (x_edge - 450.0) * 0.0012 * kPi, 0.16 * kPi, 0.24 * kPi);
                    current_stick_rad = -kPi * 0.5 + corr;
                } else if (x_edge > 395.0) {
                    const double corr = std::clamp((x_edge - 395.0) * 0.0012 * kPi, 0.0, 0.15 * kPi);
                    current_stick_rad = -kPi * 0.5 + corr;
                } else if (x_edge < 290.0 && std::abs(*yaw) <= 6.5) {
                    const double corr = std::clamp((290.0 - x_edge) * 0.0012 * kPi, 0.0, 0.11 * kPi);
                    current_stick_rad = -kPi * 0.5 - corr;
                }
            } else {
                // 短边贴单池岸线：安全带 x_edge ∈ [380, 535]。若东滑远离单池（x_edge < 380）温和左拉；
                // 若过度贴岸（x_edge > 535）温和右偏。
                if (x_edge < 380.0) {
                    const double corr = std::clamp((380.0 - x_edge) * 0.0012 * kPi, 0.0, 0.14 * kPi);
                    current_stick_rad = -kPi * 0.5 - corr;
                } else if (x_edge > 535.0) {
                    const double corr = std::clamp((x_edge - 535.0) * 0.0010 * kPi, 0.0, 0.10 * kPi);
                    current_stick_rad = -kPi * 0.5 + corr;
                }
            }
        }
        (void)keep_moving_forward(&raw_view, current_stick_rad);

        // 超硬限直接交给外层 <=2s 极速水岸复位，绝不原地死等 12s
        if (elapsed > deadline_leg_s) {
            out.error = "前往 " + std::string(dest_station.name) + " 超时，交由极速水岸复位";
            break;
        }

        // 并发转弯落定后的在线内存 ppd 静默自校准：
        // 严格限定 90° 双段滑转（moving_turn_cmd_deg >= 85°）且 |yaw|<=5.5°，避免 53° 单段死区拉低 ppd
        // 与极端偏移帧（如 v2_r5 L316 yaw=6.84°）虚拉 ppd。
        if (moved_during_turn && !online_ppd_updated && out.yaw_trims == 0 &&
            moving_turn_cmd_deg >= 85.0 && elapsed >= 0.34 && elapsed <= 1.20 &&
            yaw.has_value() && std::abs(*yaw) <= 5.5) {
            if (prev_stable_yaw_for_ppd.has_value() && std::abs(*yaw - *prev_stable_yaw_for_ppd) <= 2.2) {
                const double avg_yaw = 0.5 * (*yaw + *prev_stable_yaw_for_ppd);
                const double actual_deg = moving_turn_cmd_deg - avg_yaw;
                if (actual_deg >= 35.0) {
                    const double obs_ppd = moving_turn_cmd_dx / actual_deg;
                    if (obs_ppd >= kMinValidPpd && obs_ppd <= kMaxValidPpd) {
                        record_online_ppd_sample(obs_ppd);
                        log_debug("online_ppd_refine cmd=" + format_fixed(moving_turn_cmd_deg, 1) +
                                  " yaw=" + format_fixed(avg_yaw, 2) + " obs=" + format_fixed(obs_ppd, 3) +
                                  " ppd=" + format_fixed(ppd_, 3));
                    }
                }
                online_ppd_updated = true;
            } else {
                prev_stable_yaw_for_ppd = *yaw;
            }
        }

        // 航向异常分级处理（方案 A Stage A6d，a6c 实锤 +18.78°/+23.17° 顺时针欠转）：
        // - 轻中度欠转/偏航（<= 28°）：28°×4.65≈130px < 280px 单段极限，直接交由下方不停步在线单步 burst_yaw 即时纠回，
        //   彻底消除 +18..28° 欠转在 0.42..0.60s 干等后急刹停步（stop_moving + turn_degrees(0.0) 亏 1.0–2.3s）；
        // - 仅真正严重丢段（|yaw| > 28° 连 4 帧，如 +42° 丢一整段 45°，或连续 12 帧盲航向）才停步回正。
        if (!yaw.has_value() || std::abs(*yaw) > 28.0) {
            hits = 0;
            if (yaw.has_value()) {
                if (elapsed >= 0.42) ++severe_yaw_streak;
                null_yaw_streak = 0;
            } else {
                ++null_yaw_streak;
                severe_yaw_streak = 0;
            }
            const bool severe_skew = yaw.has_value() && elapsed >= 0.52 && severe_yaw_streak >= 4;
            const bool blind_yaw = !yaw.has_value() && elapsed >= 1.00 && null_yaw_streak >= 12;
            if (severe_skew || blind_yaw) {
                severe_yaw_streak = 0;
                null_yaw_streak = 0;
                ++out.bad_yaw_recoveries;
                detail::emit_debug(ctx_, "[SIX][LEG_YAW_RECOVER] from=" + std::string(from_station.name) +
                                             " to=" + std::string(dest_station.name) +
                                             " elapsed=" + format_fixed(elapsed, 2) + "s" +
                                             " yaw=" + (yaw.has_value() ? (format_fixed(*yaw, 2) + "°") : std::string("null")) +
                                             " ol=" + format_fixed(open_loop_pre_yaw_deg, 0) + "°");
                stop_moving(TouchReleaseReason::SharpTurn);
                // 中间长过道已知左侧必为蓝池石坎、右侧必为开阔粉红地毯：先轻步向右前方撤离石坎再回正镜头，防止顶死石坎边震荡。
                if (leg_kind == SixPondLegKind::CorridorLong) {
                    (void)stick_.step_move(corridor_escape_stick_rad(leg_kind, true), 0.90, 0.28, /*release_after=*/true);
                }
                (void)turn_degrees(0.0, /*resume_move=*/false);
                sprint_taps_this_leg_ = 0;
                sprint_off_streak_ = 0;
                last_sprint_tap_s_ = -1e9;
                (void)keep_moving_forward(nullptr, -kPi * 0.5);
                progress_ref_720 = {};
                progress_ref_s = ctx_.clock->now_s();
            }
            continue;
        }
        severe_yaw_streak = 0;
        null_yaw_streak = 0;

        // 单层光照无关 ZNCC + 水沿位移进度脱困（彻底取代 dry_courtyard_mean_l1 与 3 模态补丁）
        // 方案 A Stage A3（a2_closed_pivot Helium 56ea008a 实锤 leg=8 无撞墙在雪地粉毯宽通道慢走误触发 zncc_stall -2.25s）：
        // 走廊长段提高卡死门槛至 zncc>=0.970 且持续 >=0.72s，既彻底消除宽道慢行误脱困，真卡墙仍 <0.75s 迅速脱困。
        if (elapsed >= 0.45) {
            const double stall_zncc_thresh = (leg_kind == SixPondLegKind::CorridorLong) ? 0.970 : 0.955;
            const double stall_min_dur_s = (leg_kind == SixPondLegKind::CorridorLong) ? 0.72 : 0.58;
            const bool moved_visual = progress_ref_720.empty() ||
                                      (compute_roi_zncc(progress_ref_720.view(), cap.norm_720.view()) < stall_zncc_thresh);
            const bool moved_edge = cur_left_edge_x.has_value() && progress_ref_edge_x.has_value() &&
                                    (std::abs(*cur_left_edge_x - *progress_ref_edge_x) >= 18.0);
            if (moved_visual || moved_edge) {
                progress_ref_720 = cap.norm_720;
                progress_ref_s = now_s;
                progress_ref_edge_x = cur_left_edge_x;
            } else if ((now_s - progress_ref_s) >= stall_min_dur_s && std::abs(*yaw) <= 10.0) {
                const int max_unsticks = 2;
                if (fast_unstick_count < max_unsticks && (now_s - last_unstick_s) >= 1.05) {
                    ++fast_unstick_count;
                    last_unstick_s = now_s;
                    detail::emit_debug(ctx_, "[SIX][LEG_FAST_UNSTICK] from=" + std::string(from_station.name) +
                                                 " to=" + std::string(dest_station.name) +
                                                 " elapsed=" + format_fixed(elapsed, 2) + "s" +
                                                 " n=" + std::to_string(fast_unstick_count) + " mode=zncc_stall");
                    if (leg_kind == SixPondLegKind::CorridorLong) {
                        // 中间过道遇阻恒为左侧池沿石坎（顺时针不变量）：按 corridor_escape_stick_rad (-0.10π) 撤上开阔粉红地毯主道继续前行。
                        (void)stick_.step_move(corridor_escape_stick_rad(leg_kind, true), 0.92, 0.34, /*release_after=*/true);
                        deadline_leg_s = std::max(deadline_leg_s, elapsed + 3.2);
                    } else {
                        // 短边顶墙停住时：若偏航在 (3.5°, 10°] 先原地微修正再复核，避免已抵 b2 墙角（t=61.5s）被误推入东侧干庭院；
                        // 若仍未抵岸则仅在真正紧贴左水唇（cov_left >= 0.85 且 x_edge > 545）时轻向右让，其余情况一律向左后拉回池边。
                        bool arrived_on_stall = verify_station(
                            dest_station, current_leg + 1, raw_view, cap.norm_720.view(), &cur_hit,
                            /*log_wait=*/false, yaw, /*allow_station_relaxed=*/true,
                            seg.water.mask_small.view(), seg.white_line_mask.view());
                        if (!arrived_on_stall && std::abs(*yaw) > 3.5 && std::abs(*yaw) <= 10.0) {
                            stop_moving(TouchReleaseReason::SharpTurn);
                            (void)burst_yaw((*yaw) * ppd_, /*resume_move=*/false);
                            if (sleep_checked(ctx_, 0.055, deadline_s_)) {
                                const auto sq_cap = capture_six_frame(ctx_, true);
                                if (sq_cap.ok) {
                                    detail::PondSceneSegment sq_seg{};
                                    const auto sq_h = estimate_directed_heading(
                                        sq_cap.raw.view(), sq_cap.norm_720.view(), &sq_seg);
                                    arrived_on_stall = verify_station(
                                        dest_station, current_leg + 1, sq_cap.raw.view(), sq_cap.norm_720.view(),
                                        &cur_hit, /*log_wait=*/false, sq_h.fine_yaw_deg,
                                        /*allow_station_relaxed=*/true,
                                        sq_seg.water.mask_small.view(), sq_seg.white_line_mask.view());
                                }
                            }
                        }
                        if (arrived_on_stall) {
                            stop_moving(TouchReleaseReason::Interact);
                            out.ok = true;
                            out.used_moving_turn = moved_during_turn;
                            // 原地已到站并未执行侧移脱困，严禁置位 fast_unsticks 误触发后续 single_corner_unwedge 倒退！
                            out.fast_unsticks = std::max(0, fast_unstick_count - 1);
                            out.elapsed_s = (ctx_.clock != nullptr) ? std::max(0.0, ctx_.clock->now_s() - leg_t0_s) : 0.0;
                            out.landing = std::move(cur_hit);
                            const std::string leg_msg =
                                "[SIX][LEG] from=" + std::string(from_station.name) +
                                " to=" + std::string(dest_station.name) +
                                " leg=" + std::to_string(current_leg + 1) +
                                " mode=" + std::string(moved_during_turn ? "moving" : "normal") +
                                " open_loop=" + format_fixed(open_loop_pre_yaw_deg, 0) + "°" +
                                " ms=" + std::to_string(static_cast<int>(std::lround(out.elapsed_s * 1000.0))) +
                                " trims=" + std::to_string(out.yaw_trims) +
                                " bad_yaw=" + std::to_string(out.bad_yaw_recoveries) +
                                " ppd=" + format_fixed(ppd_, 3) +
                                " yaw=" + format_fixed(out.landing.yaw_deg, 2) + "°" +
                                " mark=" + std::to_string(out.landing.mark_720);
                            detail::emit_debug(ctx_, leg_msg);
                            return out;
                        }
                        const auto scov = compute_station_water_fractions(seg.water.mask_small.view(), dest_station);
                        const bool jammed_on_left_curb =
                            (scov.left >= 0.85 && (has_smooth_left_edge ? smooth_left_edge_val : 450.0) > 545.0);
                        const double esc_ang = corridor_escape_stick_rad(leg_kind, jammed_on_left_curb);
                        (void)stick_.step_move(esc_ang, 0.85, 0.28, /*release_after=*/true);
                        deadline_leg_s = std::max(deadline_leg_s, elapsed + 2.2);
                    }
                    (void)keep_moving_forward(nullptr, -kPi * 0.5);
                    progress_ref_720 = {};
                    progress_ref_s = ctx_.clock->now_s();
                    progress_ref_edge_x.reset();
                    hits = 0;
                    continue;
                }
            }
            // 短段防纯干庭院东滑兜底：仅当画面纯干无水（left<35% 且 right<8%）且超 1.90s 才左拉一次
            if (!dest_station.is_double() && elapsed >= 1.90 && fast_unstick_count < 1 &&
                (now_s - last_unstick_s) >= 0.95) {
                const auto scov = compute_station_water_fractions(seg.water.mask_small.view(), dest_station);
                if (scov.left < 0.35 && scov.right < 0.08) {
                    ++fast_unstick_count;
                    last_unstick_s = now_s;
                    detail::emit_debug(ctx_, "[SIX][LEG_FAST_UNSTICK] from=" + std::string(from_station.name) +
                                                 " to=" + std::string(dest_station.name) +
                                                 " elapsed=" + format_fixed(elapsed, 2) + "s" +
                                                 " n=" + std::to_string(fast_unstick_count) + " mode=short_dry_left");
                    (void)stick_.step_move(0.94 * kPi, 0.90, 0.34, /*release_after=*/true);
                    deadline_leg_s = std::max(deadline_leg_s, elapsed + 2.0);
                    (void)keep_moving_forward(nullptr, -kPi * 0.5);
                    progress_ref_720 = {};
                    progress_ref_s = ctx_.clock->now_s();
                    hits = 0;
                    continue;
                }
            }
        }

        // 不停步在线微修航向（<= 28° 边跑边修），要求连续 2 帧超阈值防抖：
        // 消除并发过弯落定瞬间单帧噪声触发冗余 trims=1（每段多耗 ~250ms 并清零 hits），同时真实欠转/偏航即时纠回。
        const double trim_yaw_thresh = !dest_station.is_double() ? 5.0 : (moved_during_turn ? 4.2 : 3.0);
        if (std::abs(*yaw) > trim_yaw_thresh && elapsed >= next_trim_s) {
            if (++yaw_trim_streak >= 2) {
                const double trim_dx = (*yaw) * ppd_;
                detail::emit_debug(ctx_, "[SIX][LEG_TRIM] from=" + std::string(from_station.name) +
                                             " to=" + std::string(dest_station.name) +
                                             " elapsed=" + format_fixed(elapsed, 2) + "s" +
                                             " yaw=" + format_fixed(*yaw, 2) + "°" +
                                             " ol=" + format_fixed(open_loop_pre_yaw_deg, 0) + "°");
                (void)burst_yaw(trim_dx, /*resume_move=*/true);
                ++out.yaw_trims;
                yaw_trim_streak = 0;
                next_trim_s = elapsed + 0.36;
                hits = 0;
                continue;
            }
        } else {
            yaw_trim_streak = 0;
        }

        if (transit_hook) {
            std::string fatal_err;
            const TransitHookOutcome hook_res =
                transit_hook(raw_view, cap.norm_720.view(), elapsed, *yaw, start_s, fatal_err);
            if (!fatal_err.empty()) {
                out.fatal = true;
                out.error = std::move(fatal_err);
                break;
            }
            if (hook_res == TransitHookOutcome::AbortLeg) {
                out.stopped = ctx_.should_stop();
                if (!out.stopped) {
                    out.error = "途中进食后姿态/HUD 复核未通过，转入有界恢复";
                }
                break;
            }
            if (hook_res == TransitHookOutcome::Resumed) {
                hits = 0;
                continue;
            }
        }

        // 复用同帧水掩膜与航向做拓扑确认：仅真正满速滚转进入（rolling_entry）提早至 0.52，
        // pre_turn_sprint_ok（零速起步）保持 0.60 避免在 cov_left=55-79% 处早停入 A3/A2 L 型砖角。
        const double double_near_min = (rolling_entry && dest_station.is_double()) ? 0.52 : 0.60;
        const bool double_cov_ready =
            !dest_station.is_double() || elapsed >= 3.2 ||
            (compute_station_water_fractions(seg.water.mask_small.view(), dest_station).left >= 0.80);
        if (elapsed < earliest_s || !double_cov_ready ||
            !verify_station(dest_station, current_leg + 1, raw_view, cap.norm_720.view(), &cur_hit,
                            /*log_wait=*/false, yaw, /*allow_station_relaxed=*/false,
                            seg.water.mask_small.view(), seg.white_line_mask.view(), double_near_min)) {
            hits = 0;
            hit1_empty_roll_ok = false;
            continue;
        }
        if (++hits == 1) {
            prev_hit = cur_hit;
            hit1_empty_roll_ok = false;
            // 满速疾跑进双池站（a1/b1）单帧立刹防过冲：双池站绝不滚转过站，且 verify_station 已同时满足
            // 左右双池 >=48%、脚下无水、身前近水 >=60% 与 |yaw|<=4.5°；若再多跑 1 帧等待 hit 2（+70ms 疾跑+滑行），
            // 会多冲半步顶死 A3/A2 白色石墩角（v3_r6 L4/L12/L16 mark=640..648 连发 10 次 red_px=2155）。
            // 首帧即刹精准停在 L8 蓝砖净空区（mark≈585..605）并同步省下 ~70ms/长腿。
            // 方案 A Stage A3-v4（Helium 96655be3 铁证）：单帧早刹必须同时确认左侧双池水覆 cov.left >= 0.85，
            // 严禁在 cov=(55-79%, 100%) 偏右早停把角色锁死在 A3/A2 白色隔堤 L 型砖角凹口（消除 9/10 拒抛）。
            const bool double_left_cov_full =
                dest_station.is_double() &&
                (compute_station_water_fractions(seg.water.mask_small.view(), dest_station).left >= 0.85);
            const bool double_sprint_early_brake =
                double_left_cov_full && enable_sprint_ && elapsed >= 1.50 && std::abs(*yaw) <= 4.5;
            if (double_sprint_early_brake) {
                stop_moving(TouchReleaseReason::Interact);
                out.arrival_raw = cap.raw;
                out.arrival_norm_720 = cap.norm_720;
                out.arrival_scene = std::move(seg);
                out.ok = true;
                out.used_moving_turn = moved_during_turn;
                out.rolling_empty_passthrough = false;
                out.fast_unsticks = fast_unstick_count;
                out.elapsed_s = (ctx_.clock != nullptr) ? std::max(0.0, ctx_.clock->now_s() - leg_t0_s) : 0.0;
                out.landing = std::move(cur_hit);
                const std::string leg_msg =
                    "[SIX][LEG] from=" + std::string(from_station.name) +
                    " to=" + std::string(dest_station.name) +
                    " leg=" + std::to_string(current_leg + 1) +
                    " mode=" + std::string(moved_during_turn ? "moving" : "normal") +
                    " open_loop=" + format_fixed(open_loop_pre_yaw_deg, 0) + "°" +
                    " ms=" + std::to_string(static_cast<int>(std::lround(out.elapsed_s * 1000.0))) +
                    " trims=" + std::to_string(out.yaw_trims) +
                    " bad_yaw=" + std::to_string(out.bad_yaw_recoveries) +
                    " ppd=" + format_fixed(ppd_, 3) +
                    " yaw=" + format_fixed(out.landing.yaw_deg, 2) + "°" +
                    " mark=" + std::to_string(out.landing.mark_720);
                detail::emit_debug(ctx_, leg_msg);
                return out;
            }
            if (arrival_probe) {
                const auto pr1 = arrival_probe(raw_view, cap.norm_720.view(), seg, dest_station, *yaw, 1);
                hit1_empty_roll_ok = pr1.empty_confirmed && pr1.can_roll_passthrough;
            }
            continue;
        }
        if (hits >= 2) {
            if (hits == 2 && !prev_hit.frame_720.empty() &&
                !frames_visually_distinct(prev_hit.frame_720.view(), cur_hit.frame_720.view())) {
                hits = 1;
                prev_hit = cur_hit;
                continue;
            }
            bool roll_empty = false;
            if (arrival_probe) {
                const auto pr2 = arrival_probe(raw_view, cap.norm_720.view(), seg, dest_station, *yaw, 2);
                // 严格限定仅单池站（a2/b2）且本段零 bad_yaw 恢复时允许不停步满速滚转过站，根治双池滚转切角撞石坎。
                roll_empty = !dest_station.is_double() && (out.bad_yaw_recoveries == 0) &&
                             hit1_empty_roll_ok && pr2.empty_confirmed && pr2.can_roll_passthrough;
            }
            if (!roll_empty) {
                stop_moving(TouchReleaseReason::Interact);
                out.arrival_raw = cap.raw;
                out.arrival_norm_720 = cap.norm_720;
                out.arrival_scene = std::move(seg);
            }
            out.ok = true;
            out.used_moving_turn = moved_during_turn;
            out.rolling_empty_passthrough = roll_empty;
            out.fast_unsticks = fast_unstick_count;
            out.elapsed_s = (ctx_.clock != nullptr) ? std::max(0.0, ctx_.clock->now_s() - leg_t0_s) : 0.0;
            out.landing = std::move(cur_hit);
            const std::string leg_msg =
                "[SIX][LEG] from=" + std::string(from_station.name) +
                " to=" + std::string(dest_station.name) +
                " leg=" + std::to_string(current_leg + 1) +
                " mode=" + std::string(moved_during_turn ? "moving" : "normal") +
                " open_loop=" + format_fixed(open_loop_pre_yaw_deg, 0) + "°" +
                " ms=" + std::to_string(static_cast<int>(std::lround(out.elapsed_s * 1000.0))) +
                " trims=" + std::to_string(out.yaw_trims) +
                " bad_yaw=" + std::to_string(out.bad_yaw_recoveries) +
                " ppd=" + format_fixed(ppd_, 3) +
                " yaw=" + format_fixed(out.landing.yaw_deg, 2) + "°" +
                " mark=" + std::to_string(out.landing.mark_720) +
                (roll_empty ? " roll=1" : "");
            detail::emit_debug(ctx_, leg_msg);
            return out;
        }
    }

    out.used_moving_turn = moved_during_turn;
    out.elapsed_s = (ctx_.clock != nullptr) ? std::max(0.0, ctx_.clock->now_s() - leg_t0_s) : 0.0;
    if (!out.stopped) {
        detail::emit_debug(ctx_, "[SIX][LEG_ERR] from=" + std::string(from_station.name) +
                                     " to=" + std::string(dest_station.name) +
                                     " mode=" + std::string(moved_during_turn ? "moving" : "normal") +
                                     " ms=" + std::to_string(static_cast<int>(std::lround(out.elapsed_s * 1000.0))) +
                                     " trims=" + std::to_string(out.yaw_trims) +
                                     " err=" + out.error);
    }
    stop_moving(out.stopped ? TouchReleaseReason::UserStop : TouchReleaseReason::Risk);
    return out;
}

SixPondNavigator::InitialWaterAcquireResult SixPondNavigator::acquire_initial_station_from_water() {
    PETIT_OP_SPAN(common::OpCategory::Navigation, "six_pond_initial_water_acquire");
    InitialWaterAcquireResult out{};

    auto try_lock_in_place = [&](bool align_yaw_first,
                                 int* out_water_px = nullptr,
                                 std::optional<double>* out_normal_deg = nullptr) -> bool {
        if (align_yaw_first) {
            const auto pre = capture_six_frame(ctx_, true);
            if (pre.stopped) {
                out.stopped = true;
                out.error = "手动停止";
                return false;
            }
            if (pre.ok) {
                detail::PondSceneSegment pre_seg{};
                const auto h = estimate_directed_heading(pre.raw.view(), pre.norm_720.view(), &pre_seg);
                // 画面无有效池水（背对池塘/干庭院）时免去冗余 turn_degrees(0.0) 与二次分割，大幅压缩中段开局/复位耗时。
                if (pre_seg.water_px < 25000) {
                    if (out_water_px != nullptr) *out_water_px = pre_seg.water_px;
                    if (out_normal_deg != nullptr) *out_normal_deg = h.water_normal_deg;
                    return false;
                }
                // 方案 A Stage A2：根治歪视角起跑（如上轮残留 +37° 偏镜把双池 b1 右侧裁切后被 turn(0) 误吸到最近 90° 错认成单池 a2）：
                // 当有向水岸法向偏离屏幕中心 22°..65° 时，先朝水体中心粗回正再执行 turn_degrees(0.0) 锁定真实正交网格轴。
                if (h.water_normal_deg.has_value() &&
                    std::abs(*h.water_normal_deg) > 22.0 && std::abs(*h.water_normal_deg) <= 65.0) {
                    const double recenter_deg = std::clamp(*h.water_normal_deg, -55.0, 55.0);
                    (void)burst_yaw(recenter_deg * ppd_, /*resume_move=*/false);
                    (void)sleep_checked(ctx_, 0.060, deadline_s_);
                    (void)turn_degrees(0.0, /*resume_move=*/false);
                    if (ctx_.should_stop()) {
                        out.stopped = true;
                        out.error = "手动停止";
                        return false;
                    }
                } else {
                    if (!h.fine_yaw_deg.has_value()) {
                        (void)burst_yaw(45.0 * ppd_, /*resume_move=*/false);
                        (void)sleep_checked(ctx_, 0.055, deadline_s_);
                    }
                    if (!h.fine_yaw_deg.has_value() || std::abs(*h.fine_yaw_deg) > 2.6) {
                        (void)turn_degrees(0.0, /*resume_move=*/false);
                        if (ctx_.should_stop()) {
                            out.stopped = true;
                            out.error = "手动停止";
                            return false;
                        }
                    }
                }
            }
        }
        const auto cap = capture_six_frame(ctx_, true);
        if (cap.stopped) {
            out.stopped = true;
            out.error = "手动停止";
            return false;
        }
        if (!cap.ok) {
            out.error = cap.error;
            return false;
        }
        detail::PondSceneSegment seg{};
        const auto h = estimate_directed_heading(cap.raw.view(), cap.norm_720.view(), &seg);
        if (out_water_px != nullptr) {
            *out_water_px = seg.water_px;
        }
        if (out_normal_deg != nullptr) {
            *out_normal_deg = h.water_normal_deg;
        }
        const ImageView wsmall = seg.water.mask_small.view();
        const ImageView wline = seg.white_line_mask.view();
        // 2 态拓扑诚实锁站：优先校验 DOUBLE (0)；若判为 SINGLE (1)，先以严格池墙/右干地门控校验（allow_station_relaxed=false），
        // 严防偏镜裁切后的双池被误锁成单池 a2 致首段错跑 6.3s。
        if (const auto topo = classify_visible_water_station(wsmall); topo.has_value()) {
            const int idx = *topo;
            const bool relaxed = (idx == 0);
            LandingSnapshot snap{};
            if (verify_station(station_at(idx), 0, cap.raw.view(), cap.norm_720.view(), &snap,
                               /*log_wait=*/false, h.fine_yaw_deg, relaxed, wsmall, wline)) {
                out.ok = true;
                out.station_index = idx;
                out.landing = std::move(snap);
                return true;
            }
        }
        for (int idx : {0, 1}) {
            LandingSnapshot snap{};
            if (verify_station(station_at(idx), 0, cap.raw.view(), cap.norm_720.view(), &snap,
                               /*log_wait=*/false, h.fine_yaw_deg, /*allow_station_relaxed=*/true, wsmall, wline)) {
                out.ok = true;
                out.station_index = idx;
                out.landing = std::move(snap);
                return true;
            }
        }
        return false;
    };

    // 1) 当前视角直接看水就位（站在任意台面 0 走位起钓）
    int dir0_water_px = 0;
    std::optional<double> dir0_normal_deg;
    if (try_lock_in_place(/*align_yaw_first=*/true, &dir0_water_px, &dir0_normal_deg) || out.stopped) {
        return out;
    }

    // 2) 利用 360° 有向水岸法向：若侧向已见有效水面（>=12000px 且偏移 >28°），一步直接转向水面，免去盲转 360°。
    bool faced_water = (dir0_water_px >= 85000);
    if (!faced_water && dir0_water_px >= 12000 && dir0_normal_deg.has_value() && std::abs(*dir0_normal_deg) > 28.0) {
        const double step_deg = std::clamp(*dir0_normal_deg, -135.0, 135.0);
        (void)burst_yaw(step_deg * ppd_, /*resume_move=*/false);
        if (!sleep_checked(ctx_, 0.060, deadline_s_)) {
            out.stopped = true;
            out.error = "手动停止";
            return out;
        }
        int after_wpx = 0;
        if (try_lock_in_place(/*align_yaw_first=*/true, &after_wpx) || out.stopped) {
            return out;
        }
        faced_water = (after_wpx >= 45000);
    }

    // 3) 若当前完全背对水池，才执行 90° 扫视寻最大水域并最短角回转。
    if (!faced_water) {
        int best_dir = (dir0_water_px >= 6000) ? 0 : -1;
        int best_water_px = dir0_water_px;
        int cur_dir = 0;
        for (int dir = 1; dir <= 3 && !ctx_.should_stop(); ++dir) {
            (void)burst_yaw(90.0 * ppd_, /*resume_move=*/false);
            cur_dir = dir;
            if (!sleep_checked(ctx_, 0.060, deadline_s_)) {
                out.stopped = true;
                out.error = "手动停止";
                return out;
            }
            int dir_wpx = 0;
            if (try_lock_in_place(/*align_yaw_first=*/true, &dir_wpx) || out.stopped) {
                return out;
            }
            if (dir_wpx > best_water_px) {
                best_water_px = dir_wpx;
                best_dir = dir;
            }
            if (dir_wpx >= 110000) {
                break;
            }
        }
        if (ctx_.should_stop()) {
            out.stopped = true;
            out.error = "手动停止";
            return out;
        }
        const int target_dir = (best_dir >= 0 && best_water_px >= 6000) ? best_dir : 0;
        int delta_q = (target_dir - cur_dir + 4) % 4;
        if (delta_q == 3) delta_q = -1;
        if (delta_q != 0) {
            (void)burst_yaw(static_cast<double>(delta_q) * 90.0 * ppd_, /*resume_move=*/false);
            (void)sleep_checked(ctx_, 0.060, deadline_s_);
            (void)turn_degrees(0.0, /*resume_move=*/false);
        }
    }

    // 4) 若站在中段过道尚未贴近池沿，沿水岸法向快推 <= 2.2s（全程 ZNCC 判卡，零固定灰度差阈值）
    for (int leg_try = 0; leg_try < 2 && !ctx_.should_stop(); ++leg_try) {
        if (!keep_moving_forward()) {
            out.stopped = ctx_.should_stop();
            break;
        }
        const double walk_t0 = ctx_.clock->now_s();
        Image progress_ref_720;
        double progress_ref_s = walk_t0;
        bool curb_sidestep_used = false;
        while (!ctx_.should_stop() && (ctx_.clock->now_s() - walk_t0) < 2.2) {
            if (!sleep_checked(ctx_, 0.040, deadline_s_)) {
                out.stopped = true;
                break;
            }
            const auto c = capture_six_frame(ctx_, true);
            if (!c.ok) {
                out.stopped = c.stopped;
                break;
            }
            const ImageView rv = c.raw.view();
            (void)keep_moving_forward(&rv);
            detail::PondSceneSegment seg{};
            const auto h = estimate_directed_heading(rv, c.norm_720.view(), &seg);
            const ImageView ws = seg.water.mask_small.view();
            const ImageView wl = seg.white_line_mask.view();
            if (h.fine_yaw_deg.has_value() && std::abs(*h.fine_yaw_deg) > 4.2 && std::abs(*h.fine_yaw_deg) <= 14.0) {
                (void)burst_yaw((*h.fine_yaw_deg) * ppd_, /*resume_move=*/true);
            }
            for (int idx : {0, 1}) {
                LandingSnapshot snap{};
                if (verify_station(station_at(idx), 0, rv, c.norm_720.view(), &snap,
                                   /*log_wait=*/false, h.fine_yaw_deg, /*allow_station_relaxed=*/false, ws, wl)) {
                    stop_moving(TouchReleaseReason::Interact);
                    out.ok = true;
                    out.station_index = idx;
                    out.landing = std::move(snap);
                    return out;
                }
            }
            const double now_s = ctx_.clock->now_s();
            if (progress_ref_720.empty() || compute_roi_zncc(progress_ref_720.view(), c.norm_720.view()) < 0.955) {
                progress_ref_720 = c.norm_720;
                progress_ref_s = now_s;
            } else if ((now_s - progress_ref_s) >= 0.42) {
                if (!curb_sidestep_used && (now_s - walk_t0) + 0.55 < 2.2) {
                    curb_sidestep_used = true;
                    progress_ref_720 = {};
                    progress_ref_s = now_s;
                    (void)stick_.step_move(0.38 * kPi, 0.90, 0.42, /*release_after=*/true);
                    (void)keep_moving_forward();
                    continue;
                }
                break;
            }
        }
        stop_moving(out.stopped ? TouchReleaseReason::UserStop : TouchReleaseReason::Interact);
        if (out.stopped) return out;
        if (try_lock_in_place(/*align_yaw_first=*/true) || out.stopped) {
            return out;
        }
        (void)burst_yaw(90.0 * ppd_, /*resume_move=*/false);
        (void)sleep_checked(ctx_, 0.060, deadline_s_);
        if (try_lock_in_place(/*align_yaw_first=*/true) || out.stopped) {
            return out;
        }
    }

    out.error = "台面寻水仍未确认有效池水，请确认角色站在双排六池台面上";
    return out;
}

SixPondNavigator::WalkCornerResult SixPondNavigator::fast_reacquire_station_on_snow(
    const SixPondStation& cur_station,
    const SixPondStation& next_station,
    int current_leg) {
    PETIT_OP_SPAN(common::OpCategory::Navigation, "six_pond_fast_snow_reset");
    WalkCornerResult out{};

    auto check_candidates = [&](const ImageView& raw_v, const ImageView& norm_v, bool relaxed,
                                bool allow_cross_row_jump) -> bool {
        detail::PondSceneSegment seg{};
        const auto h = estimate_directed_heading(raw_v, norm_v, &seg);
        if (!h.fine_yaw_deg.has_value() || std::abs(*h.fine_yaw_deg) > 5.0) {
            return false;
        }
        const ImageView ws = seg.water.mask_small.view();
        const ImageView wl = seg.white_line_mask.view();
        LandingSnapshot hit{};
        // 严格尊重内部已知行次/路段状态：优先锁定 next_station，仅在 3 阶段兜底才允许跨行跳站（防止 A/B 排对称误跳）。
        const bool prefer_next_double = next_station.is_double() && !cur_station.is_double();
        if (prefer_next_double &&
            verify_station(next_station, current_leg + 1, raw_v, norm_v, &hit, false, h.fine_yaw_deg, relaxed, ws, wl)) {
            out.found = true;
            out.advance_step = 1;
            out.raw_frame = Image::from_view(raw_v);
            out.norm_720 = Image::from_view(norm_v);
            out.landing = std::move(hit);
            return true;
        }
        if (verify_station(cur_station, current_leg, raw_v, norm_v, &hit, false, h.fine_yaw_deg, relaxed, ws, wl)) {
            out.found = true;
            out.advance_step = 0;
            out.raw_frame = Image::from_view(raw_v);
            out.norm_720 = Image::from_view(norm_v);
            out.landing = std::move(hit);
            return true;
        }
        if (!prefer_next_double &&
            verify_station(next_station, current_leg + 1, raw_v, norm_v, &hit, false, h.fine_yaw_deg, relaxed, ws, wl)) {
            out.found = true;
            out.advance_step = 1;
            out.raw_frame = Image::from_view(raw_v);
            out.norm_720 = Image::from_view(norm_v);
            out.landing = std::move(hit);
            return true;
        }
        if (relaxed && allow_cross_row_jump) {
            for (int step : {2, 3}) {
                const auto& cand = station_at(current_leg + step);
                if (verify_station(cand, current_leg + step, raw_v, norm_v, &hit, false, h.fine_yaw_deg, true, ws, wl)) {
                    out.found = true;
                    out.advance_step = step;
                    out.raw_frame = Image::from_view(raw_v);
                    out.norm_720 = Image::from_view(norm_v);
                    out.landing = std::move(hit);
                    return true;
                }
            }
        }
        return false;
    };

    // 1) 按内部路线状态优先脱离中间过道左侧石坎：
    // 若已知正在前往双池站（a2->b1 或 b2->a1），顺时针左侧恒为蓝池石坎、右侧恒为宽阔粉红地毯，
    // 先直接向右平撤 0.28s 脱离石坎视野，再做 360° 有向水岸法向回正，彻底杜绝石坎角边 -8°<->+27° 死锁。
    if (next_station.is_double()) {
        (void)stick_.step_move(0.0, 0.92, 0.28, /*release_after=*/true);
        (void)sleep_checked(ctx_, 0.045, deadline_s_);
    }
    if (!top_down_pitched_) {
        (void)pitch_to_top_down(/*initial=*/false);
    }
    if (const auto c0 = capture_six_frame(ctx_, true); c0.ok) {
        detail::PondSceneSegment seg0{};
        const auto h0 = estimate_directed_heading(c0.raw.view(), c0.norm_720.view(), &seg0);
        if (!h0.fine_yaw_deg.has_value()) {
            const double kick_deg = (h0.water_normal_deg.has_value() && std::abs(*h0.water_normal_deg) > 25.0)
                                        ? std::clamp(*h0.water_normal_deg, -135.0, 135.0)
                                        : 45.0;
            (void)burst_yaw(kick_deg * ppd_, /*resume_move=*/false);
            (void)sleep_checked(ctx_, 0.055, deadline_s_);
        }
    } else if (c0.stopped) {
        out.stopped = true;
        return out;
    }
    (void)turn_degrees(0.0, /*resume_move=*/false);
    if (ctx_.should_stop()) {
        out.stopped = true;
        return out;
    }
    if (const auto c1 = capture_six_frame(ctx_, true); c1.ok) {
        if (check_candidates(c1.raw.view(), c1.norm_720.view(), /*relaxed=*/true, /*allow_cross_row_jump=*/false)) {
            return out;
        }
    } else if (c1.stopped) {
        out.stopped = true;
        return out;
    }

    // 2) 全天候 ZNCC 防撞墙向水快推（<= 2.1s）
    auto walk_toward_water_and_lock = [&](double max_walk_s, bool always_relaxed, bool allow_cross_row) -> bool {
        if (!keep_moving_forward()) {
            out.stopped = ctx_.should_stop();
            return false;
        }
        const double walk_t0 = ctx_.clock->now_s();
        Image progress_ref_720;
        double progress_ref_s = walk_t0;
        bool curb_sidestep_used = false;
        while (!ctx_.should_stop() && (ctx_.clock->now_s() - walk_t0) < max_walk_s) {
            if (!sleep_checked(ctx_, 0.075, deadline_s_)) {
                out.stopped = true;
                break;
            }
            const auto cap = capture_six_frame(ctx_, true);
            if (!cap.ok) {
                out.stopped = cap.stopped;
                break;
            }
            const ImageView rv = cap.raw.view();
            (void)keep_moving_forward(&rv);
            if (ctx_.hud_probe != nullptr && !ctx_.hud_probe->is_idle_hud(rv, *ctx_.mapper)) {
                break;
            }
            const auto yaw = estimate_heading(rv, cap.norm_720.view());
            if (yaw.has_value() && std::abs(*yaw) > 4.2 && std::abs(*yaw) <= 13.5) {
                (void)burst_yaw((*yaw) * ppd_, /*resume_move=*/true);
            }
            const double now_s = ctx_.clock->now_s();
            const bool use_relaxed = always_relaxed || ((now_s - walk_t0) >= 1.15);
            if (check_candidates(rv, cap.norm_720.view(), use_relaxed, allow_cross_row)) {
                stop_moving(TouchReleaseReason::Interact);
                return true;
            }
            if (progress_ref_720.empty() || compute_roi_zncc(progress_ref_720.view(), cap.norm_720.view()) < 0.955) {
                progress_ref_720 = cap.norm_720;
                progress_ref_s = now_s;
            } else if ((now_s - progress_ref_s) >= 0.42) {
                if (!curb_sidestep_used && (now_s - walk_t0) + 0.55 < max_walk_s) {
                    curb_sidestep_used = true;
                    progress_ref_720 = {};
                    progress_ref_s = now_s;
                    const double esc = corridor_escape_stick_rad(classify_leg_kind(cur_station, next_station), true);
                    (void)stick_.step_move(esc, 0.90, 0.34, /*release_after=*/true);
                    (void)keep_moving_forward();
                    continue;
                }
                break;
            }
        }
        stop_moving(out.stopped ? TouchReleaseReason::UserStop : TouchReleaseReason::Interact);
        return false;
    };

    if (walk_toward_water_and_lock(2.10, /*always_relaxed=*/false, /*allow_cross_row=*/false) || out.stopped) {
        return out;
    }

    // 3) 四向 90° 寻水（遇大水立即打断）+ 最短角回转向心贴岸锁站
    int best_dir = -1;
    int best_water_px = 0;
    int cur_dir = 0;
    for (int dir = 0; dir < 4 && !ctx_.should_stop(); ++dir) {
        if (dir > 0) {
            (void)burst_yaw(90.0 * ppd_, /*resume_move=*/false);
            cur_dir = dir;
            if (!sleep_checked(ctx_, 0.055, deadline_s_)) {
                out.stopped = true;
                return out;
            }
            (void)turn_degrees(0.0, /*resume_move=*/false);
        }
        const auto c = capture_six_frame(ctx_, true);
        if (c.stopped) {
            out.stopped = true;
            return out;
        }
        if (!c.ok) continue;
        if (check_candidates(c.raw.view(), c.norm_720.view(), /*relaxed=*/true, /*allow_cross_row_jump=*/true)) {
            return out;
        }
        const int wpx = segment_water(c.raw.view()).water_px;
        if (wpx > best_water_px) {
            best_water_px = wpx;
            best_dir = dir;
        }
        if (dir > 0 && wpx >= 85000) {
            break;
        }
    }
    if (ctx_.should_stop()) {
        out.stopped = true;
        return out;
    }

    const bool has_water_target = (best_dir >= 0 && best_water_px >= 6000);
    const int target_dir = has_water_target ? best_dir : 0;
    int delta_q = (target_dir - cur_dir + 4) % 4;
    if (delta_q == 3) delta_q = -1;
    if (delta_q != 0) {
        (void)burst_yaw(static_cast<double>(delta_q) * 90.0 * ppd_, /*resume_move=*/false);
        if (!sleep_checked(ctx_, 0.055, deadline_s_)) {
            out.stopped = true;
            return out;
        }
        (void)turn_degrees(0.0, /*resume_move=*/false);
    }
    if (has_water_target) {
        if (walk_toward_water_and_lock(2.10, /*always_relaxed=*/true, /*allow_cross_row=*/true) || out.stopped) {
            return out;
        }
        if (const auto cf = capture_six_frame(ctx_, true); cf.ok) {
            (void)check_candidates(cf.raw.view(), cf.norm_720.view(), /*relaxed=*/true, /*allow_cross_row_jump=*/true);
        } else if (cf.stopped) {
            out.stopped = true;
        }
    }
    return out;
}

} // namespace internal

// ============================================================================
// 3. 双排六池自动巡回钓鱼主会话（SixPondFishingSession）
// ============================================================================

namespace {

class SixPondFishingSession {
public:
    SixPondFishingSession(TaskContext& ctx,
                          const SixPondFishingConfig& cfg,
                          VirtualJoystick& stick,
                          internal::SixPondNavigator& nav,
                          const internal::SixPondAiModels& ai,
                          SixPondFishingResult& out)
        : ctx_(ctx),
          cfg_(cfg),
          stick_(stick),
          nav_(nav),
          ai_(ai),
          out_(out),
          start_s_(ctx.clock->now_s()),
          deadline_s_(start_s_ + cfg.effective_max_duration_s()),
          meter_(start_s_),
          route_(0, cfg.effective_laps(), cfg.effective_max_catches(), cfg.max_stalled_retries),
          day_key_(server_day_key_utc8_06(current_epoch_seconds(cfg.now_epoch_sec_override))),
          funnel_bind_(&funnel_, "six_pond") {
        // 上游 #1855：仅寻路（route_only=true）绝不写入钓鱼会话统计，避免污染渔获数据。
        if (!cfg_.route_only) {
            metric_guard_.emplace(ctx_, "PetitSixPondFishing", "six_pond", start_s_, [this]() {
                detail::FishSessionEndMetric m{};
                m.casts = out_.casts_attempted;
                m.catches = out_.total_catches;
                m.radiant_catches = out_.radiant_catches;
                m.new_catches = out_.new_catches;
                m.red_events = out_.red_events;
                m.eats = out_.eat_attempts;
                m.escaped = out_.escaped;
                m.bite_timeouts = out_.bite_timeouts;
                m.reel_timeouts = out_.reel_timeouts;
                m.timeouts = out_.bite_timeouts + out_.reel_timeouts;
                return m;
            });
            detail::FishSessionStrategyMeta sm{};
            sm.target_quality = cfg_.target_quality;
            sm.patrol_strategy = "six_ponds";
            sm.cast_strategy = cfg_.six_pond_turbo_v4
                                   ? std::string("six_pond_v040_turbo")
                                   : std::string(detail::cast_strategy_wire_name(cfg_.cast_strategy));
            sm.line_model = (ai_.inland_seg != nullptr && ai_.inland_seg->ready()) ? "v7" : "cv";
            metric_guard_->set_strategy_meta(std::move(sm));
            pstats_.session_id = metric_guard_->session_id();
        }
        pstats_.task = "PetitSixPondFishing";
        pstats_.mode = "six_pond";
        pstats_.session_start_s = start_s_;
        popup_state_.last_call_check_s = start_s_;
        fp_state_.configure_scheduler(cfg_.footprints_schedule, start_s_);
        last_call_check_s_ = start_s_;
        // 六池 4.0 特调模式放宽每池/每侧上限至 (4, 8)，避免单池 3 条或同侧第 5 条清晰鱼影被人为上限提前跳过。
        if (cfg_.six_pond_turbo_v4) {
            route_.set_catch_caps(4, 8);
        }
    }

    void run() {
        // 1. 启动画面 16:9 强校验（零触控前置门控）
        const auto first = internal::capture_six_frame(ctx_, true);
        if (first.stopped) {
            finish_stopped();
            return;
        }
        if (!first.ok) {
            finish_fatal(first.aspect_invalid ? "SIX_POND_UNSUPPORTED_ASPECT" : "CAPTURE_FAILED", first.error);
            return;
        }
        frame_w_ = first.raw.width();
        frame_h_ = first.raw.height();

        if (!cfg_.route_only) {
            if (ctx_.hud_probe == nullptr) {
                finish_fatal("MISSING_HUD_PROBE", "缺少 HUD 探针，无法执行双排六池钓鱼");
                return;
            }
            // 会话启动时清空跨任务遗留的 v037 增益先验，避免与其他钓鱼模式互相串扰。
            detail::reset_v037_session_gain_prior();
            if (cfg_.no_catch_notify) {
                no_catch_alert_.start(start_s_);
            }
            if (!ctx_.hud_probe->is_rod_equipped(first.raw.view(), *ctx_.mapper)) {
                bool rod_stopped = false;
                (void)internal::ensure_six_pond_rod_equipped(ctx_, "开局", deadline_s_, 2, &rod_stopped);
                if (rod_stopped || ctx_.should_stop()) {
                    finish_stopped();
                    return;
                }
            }
        }

        const std::string strategy_label =
            cfg_.six_pond_turbo_v4
                ? "six_pond_v040_turbo（六池 4.0 特调极速替代原策略）"
                : std::string(detail::cast_strategy_wire_name(cfg_.cast_strategy));
        detail::emit_info(ctx_, "启动双排六池顺时针巡回" +
                                    std::string(cfg_.route_only ? "（仅测试寻路一圈）" : "") +
                                    "，策略=" + strategy_label +
                                    "，自动进食=" + std::string(cfg_.auto_eat ? "开" : "关"));

        // 3. 外层有界恢复主循环：开局免校准「台上看水即起」，失位走雪地抗干扰极速复位
        bool started = false;
        while (!ctx_.should_stop() && ctx_.clock->now_s() < deadline_s_) {
            if (started) {
                if (route_.reached_catch_limit(out_.total_catches)) {
                    finish_completed("已达总钓获上限");
                    return;
                }
                if (route_.reached_lap_limit()) {
                    finish_completed("已完成目标巡回圈数");
                    return;
                }
            }

            if (!started) {
                (void)nav_.pitch_to_top_down(/*initial=*/true);
                started = true;
                const auto init_acq = nav_.acquire_initial_station_from_water();
                if (init_acq.stopped || ctx_.should_stop()) {
                    finish_stopped();
                    return;
                }
                if (init_acq.ok) {
                    route_.set_start_index(init_acq.station_index);
                    initial_landing_ = init_acq.landing;
                    has_initial_landing_ = true;
                } else {
                    last_lost_reason_ = init_acq.error;
                    if (!handle_recoverable_loss(last_lost_reason_)) {
                        return;
                    }
                    continue;
                }
            } else {
                const auto rec_ok = run_recovery_restore();
                if (ctx_.should_stop()) {
                    finish_stopped();
                    return;
                }
                if (!rec_ok.ok()) {
                    if (!handle_recoverable_loss(rec_ok.error)) {
                        return;
                    }
                    continue;
                }
            }

            meter_.end_recovery(ctx_.clock->now_s());
            const auto run_res = run_patrol_loop();
            if (ctx_.should_stop()) {
                finish_stopped();
                return;
            }
            if (run_res == LoopExit::Completed) {
                return;
            }
            if (run_res == LoopExit::Fatal) {
                return;
            }
            // LoopExit::Lost -> 进入有界自动恢复
            if (!handle_recoverable_loss(last_lost_reason_)) {
                return;
            }
        }

        if (ctx_.should_stop()) {
            finish_stopped();
        } else {
            finish_completed("已达到最长巡回时长");
        }
    }

private:
    enum class LoopExit {
        Completed,
        Lost,
        Fatal,
        Stopped,
    };

    CastStrategy effective_cast_strategy() const noexcept {
        return cfg_.six_pond_turbo_v4 ? CastStrategy::V040Adaptive : cfg_.cast_strategy;
    }

    // 同步成员 sub_out_ 与后台异步结算器结果至 out_（成员地址固定 + 析构 ScopedDrain 杜绝悬空指针）。
    void sync_async_settlement(bool drain_all) {
        if (ctx_.async_catch_settler != nullptr) {
            if (drain_all) {
                ctx_.async_catch_settler->drain();
            } else {
                ctx_.async_catch_settler->poll_apply_completed();
            }
        }
        out_.total_catches = sub_out_.total_catches;
        out_.new_catches = sub_out_.new_catches;
        out_.radiant_catches = sub_out_.radiant_catches;
        out_.red_events = sub_out_.red_events;
        out_.bite_timeouts = sub_out_.bite_timeouts;
        out_.reel_timeouts = sub_out_.reel_timeouts;
        out_.escaped = sub_out_.escaped;
        out_.harvest_counts = sub_out_.harvest_counts;
    }

    void maybe_report_efficiency(bool is_final = false) {
        if (cfg_.route_only) return;
        if (is_final) {
            sync_async_settlement(/*drain_all=*/true);
        } else {
            sync_async_settlement(/*drain_all=*/false);
        }
        const double now_s = ctx_.clock->now_s();
        if (!is_final && cfg_.no_catch_notify) {
            no_catch_alert_.tick(ctx_, now_s);
        }
        if (!meter_.should_report(now_s, is_final)) {
            return;
        }
        const auto snap = meter_.take_report(now_s, out_.casts_attempted, out_.total_catches, is_final);
        if (!ctx_.should_stop()) {
            detail::emit_info(ctx_, SixPondEfficiencyMeter::format_report_cn(snap));
        }
    }

    bool handle_recoverable_loss(const std::string& reason) {
        station_yaw_bias_deg_ = 0.0;
        station_pivoted_ = false;
        last_cast_pond_.clear();
        const double now_s = ctx_.clock->now_s();
        meter_.begin_recovery(now_s);
        nav_.stop_moving(TouchReleaseReason::Risk);
        stick_.release_all(TouchReleaseReason::Risk);
        skip_zones_.clear();
        pond_skip_zones_.clear();
        maybe_report_efficiency(/*is_final=*/false);

        if (!route_.record_recovery_failure(out_.total_catches)) {
            finish_fatal("SIX_POND_RECOVERY_EXHAUSTED",
                         "连续 " + std::to_string(cfg_.max_stalled_retries) +
                             " 次恢复仍无进展，已安全停止。最后原因：" + reason);
            return false;
        }
        ++out_.recoveries;
        const double backoff = std::min(0.45, route_.recovery_backoff_s());
        detail::emit_warn(ctx_, "六池自动恢复第 " + std::to_string(route_.stalled_failures()) +
                                    " 次（" + reason + "），已松开触控，等待 " + format_fixed(backoff, 2) + "s 后极速复位");
        return internal::sleep_checked(ctx_, backoff, deadline_s_);
    }

    Result<bool> run_recovery_restore() {
        PETIT_OP_SPAN(common::OpCategory::Navigation, "six_pond_recovery");
        const double rec_t0 = ctx_.clock->now_s();
        const auto cap = internal::capture_six_frame(ctx_, true);
        if (!cap.ok) return Result<bool>::failure(cap.error);

        // 先通过本仓 L2 弹窗/断网守卫清理可能遮挡（含白名单拜访自动同意 #1853）
        const auto g = detail::guard_pond_patrol_overlay(
            ctx_, stick_, cap.raw.view(), popup_state_, /*allow_blurred_rod_hint=*/true,
            nullptr, &overlay_guard_, &dialogue_service_,
            cfg_.auto_accept_visit, cfg_.visit_whitelist);
        if (g == detail::PondPopupGuardOutcome::Stopped || ctx_.should_stop()) {
            return Result<bool>::failure("手动停止");
        }
        if (g == detail::PondPopupGuardOutcome::OverlayBlocked) {
            finish_fatal("OVERLAY_BLOCKED", "命中安全阻断弹窗，停止六池恢复");
            return Result<bool>::failure("命中安全阻断弹窗");
        }
        if (g == detail::PondPopupGuardOutcome::GameRestarted) {
            finish_fatal("pond_game_restarted", "检测到游戏疑似重启并回到启动画面，已停止触控");
            return Result<bool>::failure("检测到游戏疑似重启并回到启动画面");
        }
        if (!cfg_.route_only) {
            detail::ensure_rod_equipped(ctx_, cap.raw.view());
        }
        // 若失位发生在带右池 +37° 预偏角期间，先原地回正镜头使正交水岸重新入画。
        if (station_yaw_bias_deg_ > 5.0) {
            const double unwind = station_yaw_bias_deg_;
            station_yaw_bias_deg_ = 0.0;
            (void)nav_.burst_yaw(-unwind * nav_.ppd(), /*resume_move=*/false);
            (void)internal::sleep_checked(ctx_, 0.060, deadline_s_);
        }

        const auto& cur_st = route_.current_station();
        const auto& nxt_st = route_.next_station();
        internal::LandingSnapshot snap{};
        // 单池前往双池失位时优先校验双池目标站（与 fast_reacquire_station_on_snow 保持严格一致），确保已跑抵 b1/a1 时一步直锁下一站。
        const bool prefer_next_double = nxt_st.is_double() && !cur_st.is_double();
        if (prefer_next_double &&
            nav_.verify_station(nxt_st, route_.leg() + 1, cap.raw.view(), cap.norm_720.view(), &snap,
                                /*log_wait=*/false, std::nullopt, /*allow_station_relaxed=*/true)) {
            (void)route_.advance_leg();
            initial_landing_ = std::move(snap);
            has_initial_landing_ = true;
            return Result<bool>::success(true);
        }
        if (nav_.verify_station(cur_st, route_.leg(), cap.raw.view(), cap.norm_720.view(), &snap,
                                /*log_wait=*/false, std::nullopt, /*allow_station_relaxed=*/true)) {
            initial_landing_ = std::move(snap);
            has_initial_landing_ = true;
            return Result<bool>::success(true);
        }
        if (!prefer_next_double &&
            nav_.verify_station(nxt_st, route_.leg() + 1, cap.raw.view(), cap.norm_720.view(), &snap,
                                /*log_wait=*/false, std::nullopt, /*allow_station_relaxed=*/true)) {
            (void)route_.advance_leg();
            initial_landing_ = std::move(snap);
            has_initial_landing_ = true;
            return Result<bool>::success(true);
        }

        // 执行雪地抗干扰极速复位找线（水岸法向回正 + 有界寻水逼近 + 四向快扫重锁）
        const auto reset = nav_.fast_reacquire_station_on_snow(cur_st, nxt_st, route_.leg());
        if (reset.stopped || ctx_.should_stop()) {
            return Result<bool>::failure("手动停止");
        }
        if (reset.found) {
            for (int s = 0; s < reset.advance_step; ++s) {
                (void)route_.advance_leg();
            }
            initial_landing_ = reset.landing;
            has_initial_landing_ = true;
            const double rec_s = std::max(0.0, ctx_.clock->now_s() - rec_t0);
            detail::emit_info(ctx_, "极速水岸复位已重锁 " + std::string(route_.current_station().name) +
                                        "（耗时 " + format_fixed(rec_s, 2) + "s）");
            return Result<bool>::success(true);
        }
        return Result<bool>::failure("快速寻水复位暂未确认钓位，换向重试");
    }

    // 换边长跨途中提前检查低体力（连续 2 次读到低体力/归零信号才松杆补食，补食后双帧空闲+航向复核再续行）。
    internal::SixPondNavigator::TransitHookOutcome handle_crossing_travel_food(const ImageView& raw_frame,
                                                                               const ImageView& norm_720,
                                                                               double elapsed_s,
                                                                               double yaw_deg,
                                                                               double& io_start_s,
                                                                               std::string& out_fatal_err) {
        using Outcome = internal::SixPondNavigator::TransitHookOutcome;
        if (cfg_.route_only || !cfg_.auto_eat || !cfg_.travel_food || ctx_.food == nullptr || ctx_.mapper == nullptr) {
            return Outcome::Ignored;
        }
        if (elapsed_s < 0.06 || elapsed_s >= 1.25 || std::abs(yaw_deg) > 1.3) {
            return Outcome::Ignored;
        }
        if (ctx_.food->bag_backoff().paused()) {
            return Outcome::Ignored;
        }
        const FoodStatus fs = ctx_.food->inspect(raw_frame, *ctx_.mapper);
        const bool need_food = fs.hud_visible && (fs.hunger_zero || fs.low_stamina_toast);
        if (!need_food) {
            travel_low_stamina_streak_ = 0;
            return Outcome::Ignored;
        }
        // 需要两帧不同画面的连续低体力读数才中断奔跑进食
        if (++travel_low_stamina_streak_ < 2) {
            return Outcome::Ignored;
        }
        travel_low_stamina_streak_ = 0;
        const double meal_t0 = ctx_.clock->now_s();
        nav_.stop_moving(TouchReleaseReason::Interact);

        AutoEatConfig ecfg{};
        ecfg.defer_when_slot_hidden = false;
        ecfg.auto_refill_food_bag = cfg_.auto_refill_food_bag;
        bool pre_blocked = false;
        const int before_eats = out_.eat_attempts;
        const AutoEatResult er = fishing_core::run_safe_eat_with_rod_retry(
            ctx_, ecfg, /*force_attempt=*/false, out_.eat_attempts, pre_blocked);
        const int added = std::max(0, out_.eat_attempts - before_eats);
        out_.travel_eat_attempts += added;
        if (er.outcome == EatOutcome::AteRestored) {
            last_ate_ok_s_ = ctx_.clock->now_s();
        }

        if (ctx_.should_stop() || er.outcome == EatOutcome::Stopped) {
            return Outcome::AbortLeg;
        }
        if (er.outcome == EatOutcome::NoFoodConfigured || er.outcome == EatOutcome::CircuitBroken) {
            out_fatal_err = er.message.empty() ? "途中进食失败（无食物或触发熔断）" : er.message;
            return Outcome::AbortLeg;
        }

        // 进食后校验连续两帧空闲 HUD 与航向角 <= 5° 再恢复奔跑；未通过时中止本段并交外层有界恢复，绝不盲跑。
        bool resumed_ok = false;
        for (int k = 0; k < 2; ++k) {
            if (!internal::sleep_checked(ctx_, 0.12, deadline_s_)) break;
            const auto post = internal::capture_six_frame(ctx_, true);
            if (!post.ok) break;
            const auto post_yaw = nav_.estimate_heading(post.raw.view(), post.norm_720.view());
            const bool idle = (ctx_.hud_probe == nullptr) || ctx_.hud_probe->is_idle_hud(post.raw.view(), *ctx_.mapper);
            if (!idle || !post_yaw.has_value() || std::abs(*post_yaw) > 5.0) {
                resumed_ok = false;
                break;
            }
            resumed_ok = (k == 1);
        }
        meter_.record_meal(added, resumed_ok);
        const double paused_s = std::max(0.0, ctx_.clock->now_s() - meal_t0);
        io_start_s += paused_s;
        (void)norm_720;
        if (!resumed_ok) {
            nav_.stop_moving(TouchReleaseReason::Risk);
            nav_.log_debug("meal_resume_failed paused=" + format_fixed(paused_s, 2) + "s");
            return Outcome::AbortLeg;
        }
        (void)nav_.keep_moving_forward();
        nav_.log_debug("meal_resume paused=" + format_fixed(paused_s, 2) + "s");
        return Outcome::Resumed;
    }

    // 结合站内右侧池顺时针预偏角（station_yaw_bias_deg_）校验鱼影/落点归属目标池。
    bool fish_belongs_to_pond_biased(std::string_view pond_id, double cx_720, double cy_720) const noexcept {
        return fish_belongs_to_pond_with_bias(pond_id, cx_720, cy_720, station_yaw_bias_deg_);
    }

    // 池内归一化相对坐标 (u, v) 分层 SkipZone 操作（25s -> 60s -> 120s 阶梯退避，取代 660s 像素硬封锁）。
    bool is_in_skip_zone(std::string_view pond_id, double u, double v, double now_s) {
        auto& zones = active_skip_zones(pond_id);
        zones.erase(std::remove_if(zones.begin(), zones.end(),
                                   [now_s](const SkipZoneEntry& e) {
                                       return e.until_s <= now_s && e.history_until_s <= now_s;
                                   }),
                    zones.end());
        for (const auto& sz : zones) {
            if (sz.until_s > now_s && std::hypot(u - sz.u, v - sz.v) <= kSkipZoneUvRadius) {
                return true;
            }
        }
        return false;
    }

    void upsert_skip_zone(std::string_view pond_id, double u, double v, double now_s, bool turbo_mode,
                          bool wall_trap = false) {
        auto& zones = active_skip_zones(pond_id);
        const double t1 = wall_trap ? kSkipWallTier1TtlS : kSkipTier1TtlS;
        const double t2 = wall_trap ? kSkipWallTier2TtlS : kSkipTier2TtlS;
        const double t3 = wall_trap ? kSkipWallTier3TtlS : kSkipTier3TtlS;
        for (auto& sz : zones) {
            if (std::hypot(u - sz.u, v - sz.v) <= kSkipZoneUvRadius) {
                sz.tier = std::min(3, sz.tier + 1);
                const double ttl = !turbo_mode ? t1
                                               : ((sz.tier == 1) ? t1 : ((sz.tier == 2) ? t2 : t3));
                sz.u = 0.5 * (sz.u + u);
                sz.v = 0.5 * (sz.v + v);
                sz.until_s = now_s + ttl;
                sz.history_until_s = now_s + std::max(kSkipHistoryTtlS, ttl + 60.0);
                return;
            }
        }
        zones.push_back(SkipZoneEntry{u, v, 1, now_s + t1, now_s + std::max(kSkipHistoryTtlS, t1 + 60.0)});
    }

    void clear_skip_zone_near(std::string_view pond_id, double u, double v) {
        auto& zones = active_skip_zones(pond_id);
        zones.erase(std::remove_if(zones.begin(), zones.end(),
                                   [u, v](const SkipZoneEntry& e) {
                                       return std::hypot(u - e.u, v - e.v) <= kSkipZoneUvRadius;
                                   }),
                    zones.end());
    }

    // 第一性原理水体距离场（SDF）选鱼预筛：用单一物理量 sdf_720(fx, fy) >= r_safe + 动态隔堤分水岭
    // 取代全部 40+ 个 720p 写死像素边界与死角表，自动随站位漂移、昼夜、雪地与高低池形态自适应。
    bool fish_in_active_pond(std::string_view pond_id,
                             double cx_720,
                             double cy_720,
                             const SixPondWaterSdf* sdf = nullptr,
                             std::optional<double> divider_x_720 = std::nullopt,
                             double score_hint = 0.90) const noexcept {
        const auto side = target_side_for_pond(pond_id);
        if (!fish_belongs_to_pond_biased(pond_id, cx_720, cy_720)) {
            return false;
        }
        // 双池正视状态使用实时水体干谷分水岭隔离左右池，防止站位微偏导致固定 x=600 跨池误选。
        if (station_yaw_bias_deg_ <= 5.0 && divider_x_720.has_value() && side.has_value() && *side != 0) {
            if (*side < 0 && cx_720 >= *divider_x_720 - 8.0) return false;
            if (*side > 0 && cx_720 <= *divider_x_720 + 8.0) return false;
        }
        if (cfg_.six_pond_turbo_v4) {
            // 物理抛竿摇杆最大可达圆与角色头顶极近遮挡盲区（与池壁像素无关的相机/操控硬极限）；
            // 北端极限 y<114 绝对超距，y∈[114,128) 低置信（<0.65）为远端水波/墙边弱影（修 v2_r5 L546 3.01s）。
            if (cy_720 < 114.0 || (cy_720 < 128.0 && score_hint < 0.65) ||
                std::hypot(cx_720 - 640.0, cy_720 - 450.0) > 490.0) {
                return false;
            }
            if (cy_720 > 410.0 && std::abs(cx_720 - 640.0) < 70.0) {
                return false;
            }
            if (side.has_value() &&
                is_unreachable_six_pond_left_dead_zone(*side, station_yaw_bias_deg_, cx_720, cy_720)) {
                return false;
            }
            // 核心物理安全边距：鱼点距最近非水池壁/隔堤/混凝土唇/绿墙距离必须满足 r_safe；
            // 高置信真鱼 r_safe=18px（滤除贴前混凝土壁 15px 无法收心死角鱼如 v2_r8 B3 (410,405)），低置信弱影 r_safe=22px。
            if (sdf != nullptr && sdf->valid()) {
                const double r_safe = (score_hint >= 0.50) ? 18.0 : 22.0;
                if (sdf->dist_720(cx_720, cy_720) < r_safe) {
                    return false;
                }
            }
        }
        return true;
    }

    // 方案 A Stage A2：基于实时水体 SDF 包围盒（pool_box）与双池中隔堤谷底（divider_x_720）的视觉闭环岸位微转。
    // 取代开环盲角表：跨隔堤自动补足安全步距防圈生对岸撞红，已在右池前则正北对正防撞外墙，同池免冗余微转。
    bool pre_cast_body_pivot(std::string_view pond_id,
                             const Point& target_pt,
                             const Point& feet_pt,
                             bool force_strong_shore_hug,
                             const SixPondPoolBox& pool_box,
                             std::optional<double> divider_x_720 = std::nullopt) {
        const bool pool_changed = (last_cast_pond_ != pond_id);
        const double mapper_s = (ctx_.mapper != nullptr) ? std::max(0.25, ctx_.mapper->scale()) : 1.0;
        const double target_x_720 = static_cast<double>(target_pt.x) / mapper_s;
        const double target_y_720 = static_cast<double>(target_pt.y) / mapper_s;
        const double feet_x_720 = static_cast<double>(feet_pt.x) / mapper_s;
        const double feet_y_720 = static_cast<double>(feet_pt.y) / mapper_s;

        const SixPondPivotPlan plan = plan_six_pond_body_pivot(
            phys_state_.pond_side, pond_id, station_yaw_bias_deg_,
            force_strong_shore_hug, station_pivoted_, pool_changed,
            last_pivot_ang_, phys_state_.last_target_x_720,
            target_x_720, target_y_720, feet_x_720, feet_y_720,
            pool_box, divider_x_720);
        if (!plan.should_pivot) {
            return false;
        }

        const auto side = target_side_for_pond(pond_id);
        const bool left_pool = (side == std::optional<int>(-1));
        const bool right_pool = (side == std::optional<int>(1));
        if (stick_.step_move(plan.angle_rad, plan.mag, plan.dur_s, /*release_after=*/true)) {
            station_pivoted_ = true;
            last_pivot_ang_ = plan.angle_rad;
            last_cast_pond_ = std::string(pond_id);
            phys_state_.last_target_x_720 = target_x_720;
            if (left_pool) {
                phys_state_.pond_side = SixPondPondSideState::LeftPool;
            } else if (right_pool) {
                phys_state_.pond_side = (station_yaw_bias_deg_ > 5.0)
                                            ? SixPondPondSideState::RightPool37
                                            : SixPondPondSideState::RightPool;
            } else {
                phys_state_.pond_side = SixPondPondSideState::SinglePool;
            }
            emit_six_trace("[SIX][PIVOT] pond=" + std::string(pond_id) +
                           " ang=" + format_fixed(plan.angle_rad * 180.0 / kPi, 1) +
                           "° mag=" + format_fixed(plan.mag, 2) +
                           " dur=" + format_fixed(plan.dur_s * 1000.0, 0) + "ms" +
                           (divider_x_720.has_value() ? (" div=" + format_fixed(*divider_x_720, 0)) : std::string{}) +
                           (force_strong_shore_hug ? " strong=1" : ""));
            (void)internal::sleep_checked(ctx_, plan.settle_s, deadline_s_);
            return true;
        }
        return false;
    }

    // 统一结构化诊断输出：始终写 Debug 日志进入 run.jsonl；开启 six_debug 时同步可见于 Info 调试栏。
    void emit_six_trace(std::string_view msg) const {
        if (ctx_.should_stop()) return;
        if (nav_.six_debug()) {
            nav_.log_debug(msg);
        } else {
            detail::emit_debug(ctx_, msg);
        }
    }

    // 仅在 six_debug=true 且扫描判空时触发低阈值裸检诊断（常规模式零开销）：
    // 精确透视 conf=0.12 原图与暗夜/夕阳归一化二次检出，以及每条鱼影在 HUD/水门/池界/死角上的拦截点。
    void log_empty_pond_raw_diag(std::string_view pond_id,
                                 const ImageView& raw_frame,
                                 const detail::PondSceneSegment& scene,
                                 double min_y_720,
                                 double max_y_720,
                                 double conf_fish_cur,
                                 double conf_gold_cur) const {
        if (!nav_.six_debug() || !cfg_.use_onnx || ai_.fish_det == nullptr || !ai_.fish_det->ready() ||
            scene.water.mask_small.empty() || raw_frame.empty() || ctx_.mapper == nullptr) {
            return;
        }
        const int fw = raw_frame.width();
        const int fh = raw_frame.height();
        const double sx = frame_scale_to_720_x(raw_frame);
        const double sy = frame_scale_to_720_y(raw_frame);
        const double ui_s = std::max(0.25, ctx_.mapper->scale());
        const double ry = static_cast<double>(fh) / static_cast<double>(std::max(1, ctx_.mapper->frame_height()));
        const double frame_s = std::max(0.25, ui_s * ry);

        const Image hud_valid = build_pond_hud_valid_mask_small(320, 180, ctx_.mapper);

        FishRoiPreprocessOptions roi_opts{};
        roi_opts.suppress_non_water = true;
        roi_opts.mask_dilate_small_px = 2;
        roi_opts.suppress_blend = 0.72;
        roi_opts.pad_px_720 = 36;
        roi_opts.min_ocean_ratio = 0.015;
        roi_opts.max_scale_720 = 0.72;

        auto describe_boxes = [&](const std::vector<FishDetBox>& boxes, std::string_view pass_tag) -> std::string {
            std::string s = std::string(pass_tag) + "=" + std::to_string(boxes.size()) + "[";
            const std::size_t lim = std::min<std::size_t>(boxes.size(), 10u);
            for (std::size_t i = 0; i < lim; ++i) {
                if (i > 0) s += ",";
                const auto& b = boxes[i];
                const double fcx = 0.5 * (b.x1 + b.x2);
                const double fcy = 0.5 * (b.y1 + b.y2);
                const double x720 = fcx * sx;
                const double y720 = fcy * sy;
                const int hx = std::clamp(static_cast<int>(std::lround(fcx * 320.0 / std::max(1, fw))), 0, 319);
                const int hy = std::clamp(static_cast<int>(std::lround(fcy * 180.0 / std::max(1, fh))), 0, 179);
                const bool hud_ok = (hud_valid.row(hy)[hx] != 0);
                const FishWaterGateDetail gate = evaluate_fish_water_gate(
                    b, fw, fh, frame_s, scene.water.mask_small.view(), {}, nullptr, 28.0, false, false, {});
                const bool in_bounds = fish_belongs_to_pond_biased(pond_id, x720, y720);
                const double thr = b.is_gold ? conf_gold_cur : conf_fish_cur;
                std::string fate;
                if (b.score < thr) {
                    fate = "conf<" + format_fixed(thr, 2);
                } else if (y720 < min_y_720 || y720 > max_y_720) {
                    fate = "yrange";
                } else if (!hud_ok) {
                    fate = "hud";
                } else if (!gate.passed) {
                    fate = "wgate(in=" + std::to_string(gate.center_in_water ? 1 : 0) +
                           ",d=" + format_fixed(gate.center_dist_px_720, 0) +
                           ",i=" + std::to_string(gate.interior_hits) +
                           ",r=" + std::to_string(gate.ring_hits) + ")";
                } else if (!in_bounds) {
                    fate = "bounds";
                } else {
                    fate = "pass";
                }
                s += "(" + std::to_string(static_cast<int>(std::lround(x720))) + "," +
                     std::to_string(static_cast<int>(std::lround(y720))) + "," +
                     format_fixed(b.score, 2) + (b.is_gold ? "G" : "") + ":" + fate + ")";
            }
            if (boxes.size() > lim) s += ",+" + std::to_string(boxes.size() - lim);
            s += "]";
            return s;
        };

        const auto raw_boxes = ai_.fish_det->detect_with_ocean_mask(
            raw_frame, scene.water.mask_small.view(), {}, 0.12, 0.15, 0.45, true, roi_opts);
        std::string msg = "[SIX][RAW_DIAG] pond=" + std::string(pond_id) +
                          " bias=" + format_fixed(station_yaw_bias_deg_, 0) + "° " +
                          describe_boxes(raw_boxes, "p1");
        const Image norm_img = normalize_six_pond_frame_adaptive(raw_frame, scene.water.mask_small.view());
        if (!norm_img.empty()) {
            const auto norm_boxes = ai_.fish_det->detect_with_ocean_mask(
                norm_img.view(), scene.water.mask_small.view(), {}, 0.12, 0.15, 0.45, true, roi_opts);
            msg += " " + describe_boxes(norm_boxes, "p2_adapt");
        }
        emit_six_trace(msg);
    }

    // 六池专属全图检鱼（使用 build_six_pond_hud_valid_mask_small 去盲区，绝不改动共享 detect_inland_pond_fish_shadows）。
    std::vector<FishShadow> detect_six_pond_fish_shadows(const ImageView& frame_bgr,
                                                         const RiverSegmentResult& water,
                                                         const InlandPondFishDetectOptions& opts) const {
        if (opts.use_onnx && ai_.fish_det != nullptr && ai_.fish_det->ready() &&
            !water.mask_small.empty() && ctx_.mapper != nullptr) {
            FishRoiPreprocessOptions roi_opts{};
            roi_opts.suppress_non_water = true;
            roi_opts.mask_dilate_small_px = 2;
            roi_opts.suppress_blend = 0.72;
            roi_opts.pad_px_720 = 36;
            roi_opts.min_ocean_ratio = 0.015;
            roi_opts.max_scale_720 = 0.72;
            const auto boxes = ai_.fish_det->detect_with_ocean_mask(
                frame_bgr, water.mask_small.view(), {}, opts.conf_fish, opts.conf_gold,
                /*nms_iou=*/0.45, /*fallback_full_frame=*/true, roi_opts);
            return filter_six_pond_onnx_fish_boxes(
                frame_bgr, *ctx_.mapper, boxes, water.mask_small.view(),
                opts.target_quality, opts.min_y_720, opts.max_y_720, opts.water_tol_px_720);
        }
        return detect_inland_pond_fish_shadows(
            frame_bgr, *ctx_.mapper, water, ai_.fish_det, ctx_.fish_detector, opts);
    }

    // 观测当前池的可抛鱼影（复用本仓 inland_seg_v7 + 320x180 水体 SDF 距离场 + 归一化 (u, v) SkipZone）。
    struct PondScanOutcome {
        bool ok = false;
        bool water_unclear = false;
        std::vector<FishShadow> targets;
        detail::PondSceneSegment scene;
        SixPondWaterSdf sdf{};
        std::optional<double> divider_x_720;
        SixPondPoolBox pool_box{};
        int visible_count = 0;
        int raw_count = 0;
        int water_px = 0;
        double cov_left = 0.0;
        double cov_right = 0.0;
        int drop_bounds = 0;
        int drop_corner = 0;
        int drop_quality = 0;
        int drop_skip_zone = 0;
        int drop_room = 0;
        std::string hits_brief;
        std::string error;
    };
    PondScanOutcome scan_pond_targets(std::string_view pond_id,
                                      const ImageView& raw_frame,
                                      const ImageView& norm_720,
                                      const detail::PondSceneSegment* reuse_scene = nullptr,
                                      const std::vector<FishShadow>* reuse_raw_hits = nullptr,
                                      bool allow_empty_recheck = true) {
        PondScanOutcome res{};
        const auto& station = route_.current_station();
        res.scene = (reuse_scene != nullptr && !reuse_scene->water.mask_small.empty())
                        ? *reuse_scene
                        : nav_.segment_water(raw_frame);
        res.water_px = res.scene.water_px;
        const auto cov = compute_station_water_fractions(res.scene.water.mask_small.view(), station);
        res.cov_left = cov.left;
        res.cov_right = cov.right;
        last_cov_right_ = cov.right;

        if (station_yaw_bias_deg_ > 5.0 && target_side_for_pond(pond_id) == std::optional<int>(1)) {
            if (res.scene.water.mask_small.empty() || res.scene.water_px < 12000) {
                res.water_unclear = true;
                res.error = std::string(station.name) + " 预偏镜下暂未确认 " + std::string(pond_id) + " 水面";
                emit_six_trace("[SIX][SCAN] st=" + std::string(station.name) + " pond=" + std::string(pond_id) +
                               " bias=" + format_fixed(station_yaw_bias_deg_, 0) + "° water_ok=0 wpx=" +
                               std::to_string(res.water_px) + " cov=(" + format_fixed(cov.left * 100.0, 0) + "%," +
                               format_fixed(cov.right * 100.0, 0) + "%)");
                return res;
            }
        } else {
            const auto cur_yaw =
                estimate_six_pond_yaw(norm_720, res.scene.water.mask_small.view(), res.scene.white_line_mask.view());
            if (!is_pond_water_ok(station, pond_id, cov, cur_yaw, /*reel=*/false)) {
                res.water_unclear = true;
                res.error = std::string(station.name) + " 暂未确认 " + std::string(pond_id) + " 水面";
                emit_six_trace("[SIX][SCAN] st=" + std::string(station.name) + " pond=" + std::string(pond_id) +
                               " bias=" + format_fixed(station_yaw_bias_deg_, 0) + "° water_ok=0 wpx=" +
                               std::to_string(res.water_px) + " cov=(" + format_fixed(cov.left * 100.0, 0) + "%," +
                               format_fixed(cov.right * 100.0, 0) + "%)");
                return res;
            }
        }

        // 单帧 320x180 水体 SDF 距离场（<0.25ms）：同时产出隔堤干谷、活动池稳健包围盒与几何水心。
        res.sdf = compute_water_sdf_small(res.scene.water.mask_small.view());
        if (station.is_double() && station_yaw_bias_deg_ <= 5.0 && res.sdf.valid()) {
            res.divider_x_720 = res.sdf.find_double_divider_x_720();
        }
        const int pond_side_val = target_side_for_pond(pond_id).value_or(0);
        if (res.sdf.valid()) {
            res.pool_box = res.sdf.compute_pool_water_box_720(
                pond_side_val, station_yaw_bias_deg_, res.divider_x_720);
        }

        InlandPondFishDetectOptions dopts{};
        dopts.use_onnx = cfg_.use_onnx;
        dopts.target_quality = cfg_.target_quality;
        dopts.conf_fish = 0.24;
        dopts.conf_gold = 0.25;
        dopts.min_y_720 = cfg_.six_pond_turbo_v4 ? 90.0 : 65.0;
        dopts.max_y_720 = 460.0;
        std::vector<FishShadow> raw_hits =
            (reuse_raw_hits != nullptr)
                ? *reuse_raw_hits
                : detect_six_pond_fish_shadows(raw_frame, res.scene.water, dopts);

        const double sx = frame_scale_to_720_x(raw_frame);
        const double sy = frame_scale_to_720_y(raw_frame);
        auto has_any_in_pool = [&](const std::vector<FishShadow>& hits) -> bool {
            for (const auto& f : hits) {
                if (fish_belongs_to_pond_biased(pond_id, static_cast<double>(f.cx) * sx,
                                                static_cast<double>(f.cy) * sy) &&
                    matches_target_quality(f, cfg_.target_quality)) {
                    return true;
                }
            }
            return false;
        };
        // 仅在首扫允许补检（消除空池第 2 帧重复全图 ONNX）：若水域偏暗/对比受压缩则自适应分位数拉伸补检。
        const bool single_empty_recheck =
            allow_empty_recheck && raw_hits.empty() && target_side_for_pond(pond_id) == std::optional<int>(0);
        if (allow_empty_recheck &&
            (single_empty_recheck || (!raw_hits.empty() && !has_any_in_pool(raw_hits))) &&
            cfg_.use_onnx && !res.scene.water.mask_small.empty()) {
            const Image adapt_img = normalize_six_pond_frame_adaptive(raw_frame, res.scene.water.mask_small.view());
            if (!adapt_img.empty()) {
                dopts.confirming = true;
                raw_hits = detect_six_pond_fish_shadows(adapt_img.view(), res.scene.water, dopts);
            } else if (single_empty_recheck) {
                dopts.confirming = true;
                raw_hits = detect_six_pond_fish_shadows(raw_frame, res.scene.water, dopts);
            }
        }
        res.raw_count = static_cast<int>(raw_hits.size());

        // 双池站左池（A3/B3, bias==0°）全图检鱼结果已完整覆盖右侧邻池（A2/B2）：缓存供右池 0ms 复用首扫或双空直跳。
        if (cfg_.six_pond_turbo_v4 && station.is_double() && station_yaw_bias_deg_ < 5.0 &&
            pond_id == station.ponds[0]) {
            const std::string_view right_pond = station.ponds[1];
            bool right_has_valid = false;
            bool right_has_high_conf = false;
            for (const auto& f : raw_hits) {
                const double fx = static_cast<double>(f.cx) * sx;
                const double fy = static_cast<double>(f.cy) * sy;
                if (fish_in_active_pond(right_pond, fx, fy, &res.sdf, res.divider_x_720, f.score) &&
                    matches_target_quality(f, cfg_.target_quality)) {
                    right_has_valid = true;
                    if (f.score >= 0.55) {
                        right_has_high_conf = true;
                    }
                }
            }
            bool left_has_valid = false;
            for (const auto& f : raw_hits) {
                const double fx = static_cast<double>(f.cx) * sx;
                const double fy = static_cast<double>(f.cy) * sy;
                if (fish_in_active_pond(pond_id, fx, fy, &res.sdf, res.divider_x_720, f.score) &&
                    matches_target_quality(f, cfg_.target_quality)) {
                    left_has_valid = true;
                    break;
                }
            }
            if (dual_scan_cache_.leg != route_.leg()) {
                dual_scan_cache_ = {};
                dual_scan_cache_.leg = route_.leg();
            }
            dual_scan_cache_.ts_s = ctx_.clock->now_s();
            dual_scan_cache_.cov_left = cov.left;
            dual_scan_cache_.cov_right = cov.right;
            dual_scan_cache_.water_px = res.water_px;
            dual_scan_cache_.scene = res.scene;
            dual_scan_cache_.all_raw_hits = raw_hits;
            dual_scan_cache_.right_has_high_conf_fish = right_has_high_conf;
            dual_scan_cache_.raw = Image::from_view(raw_frame);
            dual_scan_cache_.norm_720 = Image::from_view(norm_720);
            if (!left_has_valid && !right_has_valid) {
                ++dual_scan_cache_.both_empty_frames;
            } else {
                dual_scan_cache_.both_empty_frames = 0;
            }
        }

        const double now_s = ctx_.clock->now_s();
        std::vector<FishShadow> in_pool;
        std::string brief;
        int brief_n = 0;
        auto append_brief = [&](double x720, double y720, double sc, bool gold, std::string_view fate) {
            if (brief_n >= 10) return;
            if (brief_n > 0) brief += ",";
            brief += "(" + std::to_string(static_cast<int>(std::lround(x720))) + "," +
                     std::to_string(static_cast<int>(std::lround(y720))) + "," +
                     format_fixed(sc, 2) + (gold ? "G" : "") + ":" + std::string(fate) + ")";
            ++brief_n;
        };

        for (const auto& f : raw_hits) {
            const double fx = static_cast<double>(f.cx) * sx;
            const double fy = static_cast<double>(f.cy) * sy;
            if (!fish_belongs_to_pond_biased(pond_id, fx, fy)) {
                ++res.drop_bounds;
                append_brief(fx, fy, f.score, f.is_gold, "bounds");
                continue;
            }
            if (!fish_in_active_pond(pond_id, fx, fy, &res.sdf, res.divider_x_720, f.score)) {
                ++res.drop_corner;
                append_brief(fx, fy, f.score, f.is_gold, "sdf");
                continue;
            }
            if (!matches_target_quality(f, cfg_.target_quality)) {
                ++res.drop_quality;
                append_brief(fx, fy, f.score, f.is_gold, "qual");
                continue;
            }
            in_pool.push_back(f);
        }
        res.visible_count = static_cast<int>(in_pool.size());
        const int room = route_.remaining_room(out_.total_catches, pond_id);
        for (const auto& f : in_pool) {
            const double fx = static_cast<double>(f.cx) * sx;
            const double fy = static_cast<double>(f.cy) * sy;
            const auto [u, v] = res.pool_box.to_uv(fx, fy);
            if (!is_in_skip_zone(pond_id, u, v, now_s)) {
                res.targets.push_back(f);
                append_brief(fx, fy, f.score, f.is_gold, "ok");
            } else {
                ++res.drop_skip_zone;
                append_brief(fx, fy, f.score, f.is_gold, "skip");
            }
        }
        const Point feet = ctx_.mapper->map_pt_720(640.0, 450.0);
        sort_inland_fish_shadows(res.targets, feet, cfg_.target_quality, ctx_.mapper->scale());
        // 连续 SDF 开阔度 + 高置信优先排序：同池多鱼时优先开阔池心（sdf >= 30px 且远离帽下），边缘鱼排后不漏钓。
        if (cfg_.six_pond_turbo_v4 && res.targets.size() >= 2u) {
            std::stable_partition(res.targets.begin(), res.targets.end(), [&](const FishShadow& f) {
                const double fx = static_cast<double>(f.cx) * sx;
                const double fy = static_cast<double>(f.cy) * sy;
                const bool open_water = !res.sdf.valid() || (res.sdf.dist_720(fx, fy) >= 28.0);
                const bool near_hat = (fy > 365.0 && fx >= 560.0 && fx <= 760.0);
                return open_water && !near_hat;
            });
            std::stable_partition(res.targets.begin(), res.targets.end(),
                                  [](const FishShadow& f) { return f.score >= 0.50; });
        }
        if (static_cast<int>(res.targets.size()) > room) {
            res.drop_room = static_cast<int>(res.targets.size()) - std::max(0, room);
            res.targets.resize(static_cast<std::size_t>(std::max(0, room)));
        }
        res.hits_brief = std::move(brief);
        res.ok = true;

        emit_six_trace("[SIX][SCAN] st=" + std::string(station.name) + " pond=" + std::string(pond_id) +
                       " bias=" + format_fixed(station_yaw_bias_deg_, 0) + "°" +
                       " wpx=" + std::to_string(res.water_px) +
                       " cov=(" + format_fixed(cov.left * 100.0, 0) + "%," + format_fixed(cov.right * 100.0, 0) + "%)" +
                       " raw=" + std::to_string(res.raw_count) +
                       " vis=" + std::to_string(res.visible_count) +
                       " avail=" + std::to_string(res.targets.size()) +
                       " room=" + std::to_string(room) +
                       " drop=(b:" + std::to_string(res.drop_bounds) +
                       ",c:" + std::to_string(res.drop_corner) +
                       ",q:" + std::to_string(res.drop_quality) +
                       ",s:" + std::to_string(res.drop_skip_zone) +
                       ",r:" + std::to_string(res.drop_room) + ")" +
                       (res.hits_brief.empty() ? std::string{} : (" hits=[" + res.hits_brief + "]")));
        return res;
    }

    // 六池专属甩狙 2.0：3 通道镜头平移抵消在线增益（kx / ky_up / ky_dn）+ 2 次判定直达鱼影极速抛竿。
    // 严格隔离在 SixPondFishingSession 内部，零修改共享 aim/ 与其他钓鱼任务；完整保留体力、红球、防落水干撤与双帧实线门禁。
    AimCastOutcome run_six_pond_flick_cast_v2(
        std::string_view pond_id,
        Point target_xy,
        double timeout_s,
        const ImageView& cancel_mask_small,
        const std::function<std::vector<FishShadow>(const ImageView&)>& live_fish_detect_fn,
        const LocalFishDetectFn& local_fish_detect_fn,
        const std::function<bool(const ImageView&, Point)>& authorize_release,
        Point feet_pt,
        SixPondFlickScene scene,
        bool near_elevated_south_wall) {
        AimCastOutcome res{};
        if (ctx_.frames == nullptr || ctx_.touch == nullptr || ctx_.clock == nullptr ||
            ctx_.mapper == nullptr || ctx_.vision == nullptr) {
            res.cancelled = true;
            res.status = AimCastStatus::Cancelled;
            return res;
        }
        PETIT_OP_SPAN(common::OpCategory::Action, "cast");
        services::clear_last_aim_stamina_abort_record();

        const double aim_started_s = ctx_.clock->now_s();
        const Point cast_pt = ctx_.mapper->cast_stick_center();
        const double s = std::max(0.25, ctx_.mapper->scale());
        const int frame_w = std::max(1, ctx_.mapper->frame_width());
        const int frame_h = std::max(1, ctx_.mapper->frame_height());
        const int phys_short_side = resolve_display_short_side(frame_h, 0);
        const int eff_dpi = resolve_display_dpi(phys_short_side, 0);
        const double dpi_ratio = std::clamp(reticle_radial_gain_720(phys_short_side, eff_dpi) / 1.72, 0.55, 2.20);
        SixPondFlickGain live_gain = flick_gains_.get(scene, dpi_ratio);

        constexpr double kMaxStickR720 = 420.0;
        const Rect safe = ctx_.mapper->safe_rect();
        const int safe_x0 = std::clamp(safe.x, 0, frame_w - 1);
        const int safe_y0 = std::clamp(safe.y, 0, frame_h - 1);
        const int safe_x1 = std::clamp(safe.right() - 1, safe_x0, frame_w - 1);
        const int safe_y1 = std::clamp(safe.bottom() - 1, safe_y0, frame_h - 1);
        const int min_dx = static_cast<int>(std::lround(500.0 * s));
        const int min_dy = static_cast<int>(std::lround(100.0 * s));
        const int drag_x0 = std::clamp(std::max(safe_x0, min_dx), safe_x0,
                                       std::max(safe_x0, cast_pt.x - static_cast<int>(std::lround(120.0 * s))));
        const int drag_y0 = std::clamp(std::max(safe_y0, min_dy), safe_y0,
                                       std::max(safe_y0, cast_pt.y - static_cast<int>(std::lround(120.0 * s))));
        const int right_bottom_margin = static_cast<int>(std::lround(12.0 * s));
        const int drag_x1 = std::max(drag_x0, safe_x1 - right_bottom_margin);
        const int drag_y1 = std::max(drag_y0, safe_y1 - right_bottom_margin);

        const ReticleClassifierAI* reticle_ai =
            (cfg_.use_onnx && ai_.reticle_cls != nullptr && ai_.reticle_cls->ready())
                ? ai_.reticle_cls
                : ((cfg_.use_onnx && ctx_.coastal_ai != nullptr && ctx_.coastal_ai->reticle.ready())
                       ? &ctx_.coastal_ai->reticle
                       : nullptr);

        // 遥测计数（输出与既有 [TELEM][AIM] 完全同构，保持 KPI 解析零改动）
        double first_hit_ms = -1.0;
        double verify2_ms = 0.0;
        double cap_ms = 0.0;
        int cap_calls = 0;
        double bobber_ms = 0.0;
        int bobber_calls = 0;
        double fish_ms = 0.0;
        int fish_calls = 0;
        int verify2_passes = 0;
        int verify2_nudges = 0;
        int verify2_relocates = 0;
        double cancel_ms = 0.0;
        int loop_frames = 0;
        double first_reticle_ms = -1.0;
        double first_jump_ms = -1.0;
        double init_dist_720 = -1.0;
        double jump1_err_720 = -1.0;
        double final_dist_720 = -1.0;
        double final_dy_720 = 0.0;
        std::string cancel_reason = "none";

        double stick_x = 0.0;
        double stick_y = 0.0;
        int cur_ax = std::clamp(cast_pt.x, drag_x0, drag_x1);
        int cur_ay = std::clamp(cast_pt.y, drag_y0, drag_y1);
        bool reticle_ever_seen = false;
        bool knob_red_ever_seen = false;
        bool ever_clipped = false;
        bool capture_aborted = false;
        double last_knob_red_720 = 0.0;
        BobberState last_seen_state = BobberState::None;
        std::optional<Point> prev_bobber;
        double last_aim_ring_yolo_t = -1e9;
        int visual_stamina_streak = 0;
        double last_stamina_ocr_t = aim_started_s - 1.0;
        services::EatTriggerSource pending_stamina_trigger = services::EatTriggerSource::None;
        FoodStatus last_stamina_food_status{};
        bool has_last_stamina_food_status = false;

        auto emit_telem = [&]() {
            const double total_ms = std::max(0.0, (ctx_.clock->now_s() - aim_started_s) * 1000.0);
            funnel_.record_stage_ms(FunnelStage::Aim, total_ms);
            if (first_hit_ms >= 0.0) funnel_.record_stage_ms(FunnelStage::AimFirstLocate, first_hit_ms);
            if (verify2_passes > 0) funnel_.record_stage_ms(FunnelStage::AimSecondVerify, verify2_ms);
            PETIT_DBG_LOG(
                ctx_,
                "[TELEM][AIM] algo=six_pond strat=six_pond_flick_v2 status=" +
                    std::string(aim_status_to_tag(res.status)) +
                    " total_ms=" + std::to_string(static_cast<int>(std::lround(total_ms))) +
                    " locate1_ms=" + std::to_string(first_hit_ms >= 0.0 ? static_cast<int>(std::lround(first_hit_ms)) : -1) +
                    " verify2_ms=" + std::to_string(static_cast<int>(std::lround(verify2_ms))) +
                    " cap_ms=" + std::to_string(static_cast<int>(std::lround(cap_ms))) +
                    " cap_n=" + std::to_string(cap_calls) +
                    " model_ms=" + std::to_string(static_cast<int>(std::lround(bobber_ms + fish_ms))) +
                    " bobber_ms=" + std::to_string(static_cast<int>(std::lround(bobber_ms))) +
                    " bobber_n=" + std::to_string(bobber_calls) +
                    " fish_ms=" + std::to_string(static_cast<int>(std::lround(fish_ms))) +
                    " fish_n=" + std::to_string(fish_calls) +
                    " v_pass=" + std::to_string(verify2_passes) +
                    " v_nudge=" + std::to_string(verify2_nudges) +
                    " v_reloc=" + std::to_string(verify2_relocates) +
                    " cancel_ms=" + std::to_string(static_cast<int>(std::lround(cancel_ms))) +
                    " frames=" + std::to_string(loop_frames) +
                    " ret_ms=" + std::to_string(first_reticle_ms >= 0.0 ? static_cast<int>(std::lround(first_reticle_ms)) : -1) +
                    " jump1_ms=" + std::to_string(first_jump_ms >= 0.0 ? static_cast<int>(std::lround(first_jump_ms)) : -1) +
                    " init_d=" + std::to_string(init_dist_720 >= 0.0 ? static_cast<int>(std::lround(init_dist_720)) : -1) +
                    " j1_d=" + std::to_string(jump1_err_720 >= 0.0 ? static_cast<int>(std::lround(jump1_err_720)) : -1) +
                    " fin_d=" + std::to_string(final_dist_720 >= 0.0 ? static_cast<int>(std::lround(final_dist_720)) : -1) +
                    " fin_dy=" + std::to_string(static_cast<int>(std::lround(final_dy_720))) +
                    " kx=" + std::to_string(static_cast<int>(std::lround(live_gain.kx * 100.0))) +
                    "% ky=" + std::to_string(static_cast<int>(std::lround(live_gain.ky_up * 100.0))) +
                    "% reason=" + cancel_reason);
        };

        auto capture_frame = [&]() -> Result<Image> {
            const double t0 = ctx_.clock->now_s();
            auto cap = ctx_.frames->capture();
            const double dt = std::max(0.0, (ctx_.clock->now_s() - t0) * 1000.0);
            cap_ms += dt;
            ++cap_calls;
            funnel_.record_stage_ms(FunnelStage::Capture, dt);
            return cap;
        };

        auto detect_bobber = [&](const ImageView& fv, std::optional<Point> pred, int none_streak_cur) -> BobberHit {
            const double t0 = ctx_.clock->now_s();
            BobberHit out = ctx_.vision->bobber.detect(fv, *ctx_.mapper, pred, reticle_ai, cfg_.use_onnx);
            const std::optional<Point> anchor_pred =
                pred.has_value()
                    ? pred
                    : ((res.final_bobber.x > 0 && res.final_bobber.y > 0)
                           ? std::optional<Point>(res.final_bobber)
                           : res.initial_bobber);
            // 连续 2 帧无圈时按 0.25s 节流借 6 类 aim_ring YOLO 找回，再经 reticle_cls 单一真源复核。
            if (out.state == BobberState::None && none_streak_cur >= 2 && cfg_.use_onnx &&
                ctx_.coastal_ai != nullptr && ctx_.coastal_ai->fish.ready() &&
                ctx_.coastal_ai->fish.is_multiclass_6() && (t0 - last_aim_ring_yolo_t) >= 0.25) {
                last_aim_ring_yolo_t = t0;
                const auto all = ctx_.coastal_ai->fish.detect_all_classes(
                    fv, /*conf_fish=*/2.0, /*conf_gold=*/2.0, /*conf_bobber=*/2.0, /*conf_aim_ring=*/0.40, 0.45);
                const FishDetBox* best = nullptr;
                double best_key = -1e9;
                for (const auto& ring : all.aim_rings) {
                    const Point pt{static_cast<int>(std::lround(0.5 * (ring.x1 + ring.x2))),
                                   static_cast<int>(std::lround(0.5 * (ring.y1 + ring.y2)))};
                    double key = ring.score;
                    if (anchor_pred.has_value()) {
                        const double d720 = std::hypot(static_cast<double>(pt.x - anchor_pred->x),
                                                       static_cast<double>(pt.y - anchor_pred->y)) / s;
                        if (d720 > 320.0) continue;
                        key -= d720 * 0.0005;
                    }
                    if (best == nullptr || key > best_key) {
                        best = &ring;
                        best_key = key;
                    }
                }
                if (best != nullptr && reticle_ai != nullptr && reticle_ai->ready()) {
                    const Point pt{static_cast<int>(std::lround(0.5 * (best->x1 + best->x2))),
                                   static_cast<int>(std::lround(0.5 * (best->y1 + best->y2)))};
                    const bool is_solid = (best->raw_class_id == kBppFishClassAimSolid);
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
                }
            }
            // 防误检右侧 HUD 按钮区虚假红圈。
            if (out.state == BobberState::Red && anchor_pred.has_value()) {
                const int right_hud_x = static_cast<int>(std::lround(safe.right() - 200.0 * s));
                const int right_hud_y = static_cast<int>(std::lround(safe.y + 270.0 * s));
                const double jump_720 =
                    std::hypot(static_cast<double>(out.center.x - anchor_pred->x),
                               static_cast<double>(out.center.y - anchor_pred->y)) / s;
                if (out.center.x >= right_hud_x && out.center.y >= right_hud_y && jump_720 > 300.0) {
                    out = BobberHit{};
                }
            }
            const double dt = std::max(0.0, (ctx_.clock->now_s() - t0) * 1000.0);
            bobber_ms += dt;
            ++bobber_calls;
            funnel_.record_stage_ms(FunnelStage::Recognition, dt);
            return out;
        };

        auto detect_fish_local = [&](const ImageView& fv, Point center, int half_720) -> std::vector<FishShadow> {
            const double t0 = ctx_.clock->now_s();
            std::vector<FishShadow> hits;
            if (local_fish_detect_fn) {
                const int half = std::max(120, static_cast<int>(std::lround(static_cast<double>(half_720) * s)));
                const int x0 = std::clamp(center.x - half, 0, std::max(0, fv.width() - 1));
                const int y0 = std::clamp(center.y - half, 0, std::max(0, fv.height() - 1));
                const int x1 = std::clamp(center.x + half, x0 + 1, fv.width());
                const int y1 = std::clamp(center.y + half, y0 + 1, fv.height());
                hits = local_fish_detect_fn(fv, Rect{x0, y0, x1 - x0, y1 - y0});
            }
            if (hits.empty() && live_fish_detect_fn) {
                hits = live_fish_detect_fn(fv);
            }
            const double dt = std::max(0.0, (ctx_.clock->now_s() - t0) * 1000.0);
            fish_ms += dt;
            ++fish_calls;
            funnel_.record_stage_ms(FunnelStage::Recognition, dt);
            return hits;
        };

        auto abort_stamina = [&](const Image& frame, services::EatTriggerSource trigger) -> AimCastOutcome {
            const services::EatTriggerSource resolved =
                (trigger != services::EatTriggerSource::None)
                    ? trigger
                    : ((pending_stamina_trigger != services::EatTriggerSource::None)
                           ? pending_stamina_trigger
                           : services::EatTriggerSource::AimLowStaminaToast);
            FoodStatus diag = last_stamina_food_status;
            if (!has_last_stamina_food_status && ctx_.food != nullptr && !frame.empty()) {
                diag = ctx_.food->inspect(frame.view(), *ctx_.mapper);
            }
            services::AimStaminaAbortRecord rec{};
            rec.trigger = resolved;
            rec.zero_score = diag.zero_score;
            rec.zero_geom_ok = diag.zero_geometry_ok;
            rec.toast_score = diag.toast_score;
            rec.slot_visible = diag.food_slot_visible;
            rec.food_configured = diag.food_configured;
            rec.eat_pt = ctx_.mapper->bottom_anchored_point("eat_button");
            services::set_last_aim_stamina_abort_record(rec);
            res.stamina_exhausted = true;
            res.cancelled = true;
            res.cast_released = false;
            res.status = AimCastStatus::StaminaExhausted;
            res.last_frame = frame.clone();
            if (!ctx_.touch->up(0)) ctx_.touch->release_all();
            cancel_reason = "stamina";
            emit_telem();
            return res;
        };

        // 安全干岸撤竿：未见圈或强红球 (>=500px) 零拖直接抬指防抬镜；其余沿脚底干步道 3 段拉红后松手。
        auto cancel_flick_cast = [&](bool already_invalid, double knob_red_hint = -1.0) {
            const double c_t0 = ctx_.clock->now_s();
            if (ctx_.should_stop() || capture_aborted) {
                if (!ctx_.touch->up(0)) ctx_.touch->release_all();
                res.cancelled = true;
                res.cast_released = false;
                cancel_ms += std::max(0.0, (ctx_.clock->now_s() - c_t0) * 1000.0);
                return;
            }
            const bool stick_displaced = (std::hypot(stick_x, stick_y) >= 4.0);
            const bool never_saw =
                !reticle_ever_seen && !knob_red_ever_seen &&
                (last_seen_state == BobberState::None) &&
                (res.final_bobber.x == 0 && res.final_bobber.y == 0) &&
                !stick_displaced;
            const double cur_red = (knob_red_hint >= 0.0) ? knob_red_hint : last_knob_red_720;
            // 严守双场景零误落水干撤（v3_r13 Helium 71df833e + v3_r14 Helium 232daa5c + v3_r15 Helium 243f1fdc 实锤）：
            // 1) 已确认强红球 (>=500px，含原地 start_red 与已拖到池沿的 dragged_red)：原地直接抬指免拖，严禁反向拖回水中；
            // 2) 仅 zero_detect 轻推后仍未见圈（!reticle_ever_seen && stick_displaced）：先 3 步归中回 cast_pt 等 75ms 再抬指。
            const bool strong_red_exempt = already_invalid && (cur_red >= 500.0);
            bool red_confirmed = strong_red_exempt;
            if (stick_displaced && !reticle_ever_seen) {
                for (int step = 1; step <= 3 && !ctx_.should_stop(); ++step) {
                    const double f = static_cast<double>(step) / 3.0;
                    const int tx = static_cast<int>(std::lround(cur_ax + (cast_pt.x - cur_ax) * f));
                    const int ty = static_cast<int>(std::lround(cur_ay + (cast_pt.y - cur_ay) * f));
                    (void)ctx_.touch->move(0, tx, ty);
                    if (step < 3) ctx_.clock->sleep_s(0.012);
                }
                cur_ax = cast_pt.x;
                cur_ay = cast_pt.y;
                stick_x = 0.0;
                stick_y = 0.0;
                ctx_.clock->sleep_s(0.075);
                red_confirmed = already_invalid;
            } else if (!never_saw && !strong_red_exempt) {
                Point cancel_pt = ctx_.mapper->has_point("cast_cancel")
                                      ? ctx_.mapper->point("cast_cancel")
                                      : ctx_.mapper->map_pt_720(1136.0, 360.0);
                if (res.final_bobber.x != 0 || res.final_bobber.y != 0) {
                    const double dx = static_cast<double>(feet_pt.x - res.final_bobber.x);
                    const double dy = static_cast<double>(feet_pt.y - res.final_bobber.y);
                    const double len = std::hypot(dx, dy);
                    if (len >= 12.0 * s) {
                        double best_ux = dx / len;
                        double best_uy = dy / len;
                        if (!cancel_mask_small.empty() && cancel_mask_small.channels() == 1) {
                            const double base_ang = std::atan2(dy, dx);
                            const double sx_m = static_cast<double>(cancel_mask_small.width()) / static_cast<double>(frame_w);
                            const double sy_m = static_cast<double>(cancel_mask_small.height()) / static_cast<double>(frame_h);
                            const double dry_max_y = static_cast<double>(frame_h) * 0.86;
                            auto is_dry = [&](double fx, double fy) -> bool {
                                if (fx < 0.0 || fx >= frame_w || fy < 0.0 || fy >= dry_max_y) return false;
                                const int mx = std::clamp(static_cast<int>(std::lround(fx * sx_m)), 0, cancel_mask_small.width() - 1);
                                const int my = std::clamp(static_cast<int>(std::lround(fy * sy_m)), 0, cancel_mask_small.height() - 1);
                                return *cancel_mask_small.ptr(mx, my) == 0;
                            };
                            double best_d = 1e9;
                            for (int i = 0; i < 8; ++i) {
                                const double ang = base_ang + static_cast<double>(i) * (kPi * 0.25);
                                const double ux = std::cos(ang);
                                const double uy = std::sin(ang);
                                for (double d720 = 28.0; d720 <= 220.0; d720 += 24.0) {
                                    if (is_dry(res.final_bobber.x + ux * d720 * s, res.final_bobber.y + uy * d720 * s) &&
                                        is_dry(res.final_bobber.x + ux * (d720 + 32.0) * s, res.final_bobber.y + uy * (d720 + 32.0) * s)) {
                                        const double score = d720 + (i == 0 ? 0.0 : 25.0);
                                        if (score < best_d) {
                                            best_d = score;
                                            best_ux = ux;
                                            best_uy = uy;
                                        }
                                        break;
                                    }
                                }
                            }
                        }
                        const double r_req = std::min(320.0, kMaxStickR720);
                        cancel_pt = Point{
                            std::clamp(static_cast<int>(std::lround(cast_pt.x + best_ux * r_req * s)), drag_x0, drag_x1),
                            std::clamp(static_cast<int>(std::lround(cast_pt.y + best_uy * r_req * s)), drag_y0, drag_y1),
                        };
                    }
                }
                for (int step = 1; step <= 3 && !ctx_.should_stop(); ++step) {
                    const double f = static_cast<double>(step) / 3.0;
                    const int tx = static_cast<int>(std::lround(cur_ax + (cancel_pt.x - cur_ax) * f));
                    const int ty = static_cast<int>(std::lround(cur_ay + (cancel_pt.y - cur_ay) * f));
                    (void)ctx_.touch->move(0, tx, ty);
                    if (step < 3) ctx_.clock->sleep_s(0.014);
                }
                cur_ax = cancel_pt.x;
                cur_ay = cancel_pt.y;
                int red_streak_cancel = 0;
                for (int poll = 0; poll < 6 && !ctx_.should_stop(); ++poll) {
                    ctx_.clock->sleep_s(0.036);
                    auto chk = capture_frame();
                    if (!chk.ok()) break;
                    const auto kr = BobberDetector::detect_cast_knob_red_invalid(chk.value.view(), *ctx_.mapper, cast_pt);
                    if (kr.is_red_invalid && kr.red_pixels_720 >= 400.0) {
                        if (++red_streak_cancel >= 2) {
                            red_confirmed = true;
                            break;
                        }
                    } else {
                        red_streak_cancel = 0;
                    }
                }
            }
            const double up_ts_cancel = ctx_.clock->now_s();
            if (!ctx_.touch->up(0)) {
                ctx_.touch->release_all();
            }
            if (!ctx_.should_stop() && ctx_.hud_probe != nullptr) {
                bool idle_restored = false;
                Image last_after;
                for (int p = 0; p < 10 && !ctx_.should_stop(); ++p) {
                    ctx_.clock->sleep_s(0.045);
                    auto chk = capture_frame();
                    if (!chk.ok()) break;
                    if (ctx_.hud_probe->is_idle_hud(chk.value.view(), *ctx_.mapper)) {
                        idle_restored = true;
                        break;
                    }
                    last_after = std::move(chk.value);
                }
                // 终极防落水锁死保险：抬手后仍未恢复空闲 HUD 且确认在钓态（或曾拉偏摇杆）时，主动安全收竿清场！
                if (!idle_restored && !last_after.empty() && !ctx_.should_stop()) {
                    const bool active_cast =
                        TemplateHudProbe::is_positive_active_fishing_hud(last_after.view(), *ctx_.mapper) ||
                        (!red_confirmed && stick_displaced);
                    if (active_cast) {
                        const double wait_left = 0.90 - (ctx_.clock->now_s() - up_ts_cancel);
                        if (wait_left > 0.0) ctx_.clock->sleep_s(wait_left);
                        if (!ctx_.should_stop()) {
                            auto fcap = capture_frame();
                            const ImageView rv = fcap.ok() ? fcap.value.view() : last_after.view();
                            if (!ctx_.hud_probe->is_idle_hud(rv, *ctx_.mapper)) {
                                (void)retract_line_if_active_detailed(ctx_, rv, 0.0, nullptr, 3);
                                nav_.log_debug("[SIX][FLICK] cancel_cast wet-release auto retracted");
                            }
                        }
                    }
                }
            }
            res.cancelled = true;
            res.cast_released = false;
            cancel_ms += std::max(0.0, (ctx_.clock->now_s() - c_t0) * 1000.0);
        };

        auto check_frame_stamina_and_toasts = [&](const Image& frame, bool reticle_vis, bool is_red,
                                                  int none_streak_cur, bool& out_rejected) -> bool {
            out_rejected = false;
            const ImageView fv = frame.view();
            bool stamina_healthy = false;
            if (ctx_.food != nullptr) {
                const FoodStatus fst = ctx_.food->inspect(fv, *ctx_.mapper);
                last_stamina_food_status = fst;
                has_last_stamina_food_status = true;
                if (fst.hunger_zero || fst.low_stamina_toast) {
                    if (++visual_stamina_streak >= 2) {
                        pending_stamina_trigger = fst.hunger_zero
                                                      ? services::EatTriggerSource::AimHungerZero
                                                      : services::EatTriggerSource::AimLowStaminaToast;
                        return true;
                    }
                } else {
                    visual_stamina_streak = 0;
                    stamina_healthy = !fst.food_bag_open;
                }
            }
            const double now = ctx_.clock->now_s();
            const bool need_ocr =
                ctx_.ocr != nullptr &&
                (!stamina_healthy || is_red || (!reticle_vis && none_streak_cur >= 2)) &&
                ((now - last_stamina_ocr_t) >= 0.35) &&
                fishing_core::has_center_toast_pill(fv, *ctx_.mapper);
            if (need_ocr) {
                last_stamina_ocr_t = now;
                const auto texts = fishing_core::ocr_center_toast_cached(ctx_, fv);
                if (is_no_stamina_texts(texts)) {
                    pending_stamina_trigger = services::EatTriggerSource::AimOcrNoStamina;
                    return true;
                }
                if (is_reject_cast_texts(texts)) {
                    out_rejected = true;
                }
            }
            return false;
        };

        // 0. 按下抛竿键（含单帧黑屏瞬态重试保护）
        double down_ts = ctx_.clock->now_s();
        bool down_ok = false;
        for (int attempt = 1; attempt <= 2 && !ctx_.should_stop(); ++attempt) {
            down_ts = ctx_.clock->now_s();
            if (ctx_.touch->down(0, cast_pt.x, cast_pt.y)) {
                down_ok = true;
                break;
            }
            if (attempt == 1) {
                ctx_.clock->sleep_s(0.120);
                (void)capture_frame();
            }
        }
        if (!down_ok) {
            res.cancelled = true;
            res.status = ctx_.should_stop() ? AimCastStatus::Stopped : AimCastStatus::Cancelled;
            cancel_reason = "touch_down_failed";
            emit_telem();
            return res;
        }
        // 实测出圈时间恒 >=320ms；初等 0.215s 跳过前 3 帧无效截帧+模型开销且避开缩镜初帧抖动。
        ctx_.clock->sleep_s(0.215);

        const double started = ctx_.clock->now_s();
        res.final_fish = target_xy;
        Point cur_fish = target_xy;
        bool ever_saw_real_fish = false;
        double last_real_fish_t = started;

        // Phase 0：等待抛竿白圈首次出现（通常 t≈330–360ms），期间同步守卫低体力、t>=0.28s 起手红球挽救与零检出 48px 推圈唤醒。
        Image spawn_frame;
        BobberHit spawn_bh{};
        int spawn_none_streak = 0;
        int spawn_red_streak = 0;
        bool tried_zero_detect_nudge = false;
        while (!ctx_.should_stop() && (ctx_.clock->now_s() - down_ts) < 0.90) {
            auto cap = capture_frame();
            if (!cap.ok()) {
                capture_aborted = true;
                cancel_flick_cast(false);
                res.status = ctx_.should_stop() ? AimCastStatus::Stopped : AimCastStatus::CaptureFailed;
                cancel_reason = "capture_failed";
                emit_telem();
                return res;
            }
            ++loop_frames;
            const ImageView fv = cap.value.view();
            perception::FramePerception fp;
            fp.reset_for_frame(fv, ++flick_frame_seq_);
            perception::onnx::ScopedFramePerception fp_scope(fp, /*detach_on_exit=*/true);
            const double now = ctx_.clock->now_s();

            BobberHit bh = detect_bobber(fv, std::nullopt, spawn_none_streak);
            last_seen_state = bh.state;

            bool toast_rej = false;
            if (check_frame_stamina_and_toasts(cap.value,
                                               bh.state == BobberState::Hit || bh.state == BobberState::Miss,
                                               bh.state == BobberState::Red,
                                               spawn_none_streak, toast_rej)) {
                return abort_stamina(cap.value, pending_stamina_trigger);
            }
            if (toast_rej) {
                cancel_flick_cast(false);
                res.cast_rejected = true;
                res.status = AimCastStatus::CastRejected;
                res.last_frame = std::move(cap.value);
                cancel_reason = "toast_reject";
                emit_telem();
                return res;
            }

            if (bh.state != BobberState::Hit && (now - down_ts) >= kCastInvalidEarlyCheckS) {
                const auto kr = BobberDetector::detect_cast_knob_red_invalid(fv, *ctx_.mapper, cast_pt);
                if (kr.is_red_invalid) {
                    knob_red_ever_seen = true;
                    last_knob_red_720 = kr.red_pixels_720;
                    // v3_r15 实测 start_red 72px 挽救 0/5 成功且单次多耗 ~400ms；遇强红球零拖瞬抬，立刻交由外层右池脱堤微转重试。
                    cancel_flick_cast(/*already_invalid=*/true, kr.red_pixels_720);
                    res.cast_rejected = true;
                    res.invalid_knob_early_abort = true;
                    res.status = AimCastStatus::CastRejected;
                    res.last_frame = std::move(cap.value);
                    cancel_reason = "start_red";
                    emit_telem();
                    return res;
                }
            }

            if (bh.state == BobberState::Red) {
                if (++spawn_red_streak >= 3) {
                    cancel_flick_cast(/*already_invalid=*/true);
                    res.cast_rejected = true;
                    res.status = AimCastStatus::CastRejected;
                    res.last_frame = std::move(cap.value);
                    cancel_reason = "red_ring";
                    emit_telem();
                    return res;
                }
                ctx_.clock->sleep_s(0.034);
                continue;
            }
            spawn_red_streak = 0;

            if (bh.state == BobberState::Hit || bh.state == BobberState::Miss) {
                reticle_ever_seen = true;
                first_reticle_ms = std::max(0.0, (now - aim_started_s) * 1000.0);
                spawn_bh = bh;
                spawn_frame = std::move(cap.value);
                break;
            }
            ++spawn_none_streak;
            // 对齐 AimSession 零检出自愈（消 v3_r12 t=92s/t=144s 遮挡帽子致 no_reticle_spawn 空等 9.5s）：
            // 连续 3 帧无圈且距按竿 >=0.40s 时，3 段微斜坡向鱼影方向轻推 48px 唤醒 IBeginDragHandler 并把圈推出遮挡区。
            if (!tried_zero_detect_nudge && spawn_none_streak >= 3 && (now - down_ts) >= 0.40 &&
                std::hypot(stick_x, stick_y) < 2.0) {
                tried_zero_detect_nudge = true;
                double nvx = static_cast<double>(target_xy.x - feet_pt.x);
                double nvy = static_cast<double>(target_xy.y - feet_pt.y);
                const double nlen = std::hypot(nvx, nvy);
                if (nlen < 1.0) {
                    nvx = 0.0;
                    nvy = -1.0;
                } else {
                    nvx /= nlen;
                    nvy /= nlen;
                }
                const int nax = std::clamp(static_cast<int>(std::lround(cast_pt.x + nvx * 48.0 * s)), drag_x0, drag_x1);
                const int nay = std::clamp(static_cast<int>(std::lround(cast_pt.y + nvy * 48.0 * s)), drag_y0, drag_y1);
                for (int st = 1; st <= 3 && !ctx_.should_stop(); ++st) {
                    const double f = static_cast<double>(st) / 3.0;
                    (void)ctx_.touch->move(0,
                        static_cast<int>(std::lround(cur_ax + (nax - cur_ax) * f)),
                        static_cast<int>(std::lround(cur_ay + (nay - cur_ay) * f)));
                    if (st < 3) ctx_.clock->sleep_s(0.012);
                }
                cur_ax = nax;
                cur_ay = nay;
                stick_x = static_cast<double>(cur_ax - cast_pt.x) / s;
                stick_y = static_cast<double>(cur_ay - cast_pt.y) / s;
                ctx_.clock->sleep_s(0.055);
                continue;
            }
            ctx_.clock->sleep_s(0.042);
        }

        if (!reticle_ever_seen) {
            cancel_flick_cast(false);
            res.status = ctx_.should_stop() ? AimCastStatus::Stopped : AimCastStatus::Cancelled;
            cancel_reason = "no_reticle_spawn";
            emit_telem();
            return res;
        }

        // 恢复 v3_r14 黄金门控（726ms 史低均耗、69.9s PURE CTRL）：46/24/58/62px（紧贴南高墙时收紧至 26/14/30/32px）。
        const double solid_zero_d = near_elevated_south_wall ? 26.0 : 46.0;
        const double solid_zero_dy = near_elevated_south_wall ? 14.0 : 24.0;
        const double solid_one_d = near_elevated_south_wall ? 30.0 : 58.0;
        const double solid_wide_d = near_elevated_south_wall ? 32.0 : 62.0;

        auto is_solid_reticle = [](const BobberHit& h, double min_conf) noexcept -> bool {
            if (h.state != BobberState::Hit) return false;
            if (!h.ai_used) return true;
            return h.ai_label == ReticleClass::Solid && h.ai_confidence >= min_conf;
        };

        Point p0 = spawn_bh.center;
        Point f0 = target_xy;
        bool f0_was_real = false;
        res.initial_bobber = p0;
        res.final_bobber = p0;
        prev_bobber = p0;

        auto confirm_and_release = [&](Point first_bobber) -> std::optional<AimCastOutcome> {
            const double v2_t0 = ctx_.clock->now_s();
            if (first_hit_ms < 0.0) {
                first_hit_ms = std::max(0.0, (v2_t0 - aim_started_s) * 1000.0);
            }
            Point anchor = first_bobber;
            for (int pass = 0; pass < 3 && !ctx_.should_stop(); ++pass) {
                ++verify2_passes;
                ctx_.clock->sleep_s(0.034);
                auto c2 = capture_frame();
                if (!c2.ok()) {
                    capture_aborted = true;
                    verify2_ms += std::max(0.0, (ctx_.clock->now_s() - v2_t0) * 1000.0);
                    cancel_flick_cast(false);
                    res.status = ctx_.should_stop() ? AimCastStatus::Stopped : AimCastStatus::CaptureFailed;
                    cancel_reason = "capture_failed";
                    emit_telem();
                    return res;
                }
                const ImageView fv2 = c2.value.view();
                perception::FramePerception fp2;
                fp2.reset_for_frame(fv2, ++flick_frame_seq_);
                perception::onnx::ScopedFramePerception fp2_scope(fp2, /*detach_on_exit=*/true);
                const BobberHit bh2 = detect_bobber(fv2, anchor, 0);
                last_seen_state = bh2.state;
                if (bh2.state == BobberState::Red) {
                    verify2_ms += std::max(0.0, (ctx_.clock->now_s() - v2_t0) * 1000.0);
                    cancel_flick_cast(/*already_invalid=*/true);
                    res.cast_rejected = true;
                    res.status = AimCastStatus::CastRejected;
                    res.last_frame = std::move(c2.value);
                    cancel_reason = "confirm_red";
                    emit_telem();
                    return res;
                }
                if (!is_solid_reticle(bh2, 0.65)) {
                    if (bh2.state == BobberState::Miss) {
                        prev_bobber = bh2.center;
                        res.final_bobber = bh2.center;
                    }
                    verify2_ms += std::max(0.0, (ctx_.clock->now_s() - v2_t0) * 1000.0);
                    return std::nullopt;
                }
                const double drift2 = std::hypot(static_cast<double>(bh2.center.x - anchor.x),
                                                 static_cast<double>(bh2.center.y - anchor.y)) / s;
                anchor = bh2.center;
                prev_bobber = bh2.center;
                res.final_bobber = bh2.center;
                if (drift2 > 10.0 && pass < 2) {
                    continue;
                }
                if (authorize_release && !authorize_release(fv2, bh2.center)) {
                    verify2_ms += std::max(0.0, (ctx_.clock->now_s() - v2_t0) * 1000.0);
                    return std::nullopt;
                }
                verify2_ms += std::max(0.0, (ctx_.clock->now_s() - v2_t0) * 1000.0);

                const bool stopped_before_up = ctx_.should_stop();
                const bool up_ok = !stopped_before_up && ctx_.touch->up(0);
                if (stopped_before_up || !up_ok) {
                    if (!stopped_before_up || !ctx_.touch->up(0)) ctx_.touch->release_all();
                    res.cast_released = false;
                    res.hit_fish = false;
                    res.cancelled = true;
                    res.status = stopped_before_up ? AimCastStatus::Stopped : AimCastStatus::Cancelled;
                    cancel_reason = stopped_before_up ? "stopped" : "touch_up_failed";
                    emit_telem();
                    return res;
                }

                // 端到端镜头平移抵消在线分轴增益回写（仅限未顶边、未切鱼且线性区 <=220px，杜绝 0.46 异常样本污染）。
                if (f0_was_real && ever_saw_real_fish && !ever_clipped && verify2_relocates == 0 &&
                    std::hypot(stick_x, stick_y) <= 220.0) {
                    const double fish_jump = std::hypot(static_cast<double>(cur_fish.x - f0.x),
                                                        static_cast<double>(cur_fish.y - f0.y)) / s;
                    if (fish_jump <= 100.0) {
                        const double cl_x = ((f0.x - p0.x) - (cur_fish.x - bh2.center.x)) / s;
                        const double cl_y = ((f0.y - p0.y) - (cur_fish.y - bh2.center.y)) / s;
                        if (std::abs(stick_x) >= 28.0 && cl_x * stick_x > 0.0) {
                            (void)flick_gains_.observe_x(scene, cl_x / stick_x, dpi_ratio);
                        }
                        if (std::abs(stick_y) >= 28.0 && cl_y * stick_y > 0.0) {
                            (void)flick_gains_.observe_y(scene, stick_y, cl_y / stick_y, dpi_ratio);
                        }
                    }
                }

                res.cast_released = true;
                res.hit_fish = true;
                res.status = AimCastStatus::HitCast;
                res.final_bobber = bh2.center;
                res.last_frame = std::move(c2.value);
                final_dist_720 = std::hypot(static_cast<double>(bh2.center.x - cur_fish.x),
                                            static_cast<double>(bh2.center.y - cur_fish.y)) / s;
                final_dy_720 = static_cast<double>(bh2.center.y - cur_fish.y) / s;
                detail::emit_info(
                    ctx_, "六池甩狙2.0双帧实线确认松手 [pond=" + std::string(pond_id) +
                              " conf=" + std::to_string(static_cast<int>(std::lround(bh2.ai_confidence * 100.0))) +
                              "% dist=" + std::to_string(static_cast<int>(std::lround(final_dist_720))) +
                              "px corr=" + std::to_string(verify2_nudges) + "]");
                emit_telem();
                return res;
            }
            verify2_ms += std::max(0.0, (ctx_.clock->now_s() - v2_t0) * 1000.0);
            return std::nullopt;
        };

        // 判定 #1（出圈帧）：局部 ROI 刷新鱼影真位 -> 若起手已实线则直进双帧确认，否则一步 3 通道分轴甩狙直达！
        {
            const ImageView sfv = spawn_frame.view();
            perception::FramePerception sfp;
            sfp.reset_for_frame(sfv, ++flick_frame_seq_);
            perception::onnx::ScopedFramePerception sfp_scope(sfp, /*detach_on_exit=*/true);
            const auto fishes0 = detect_fish_local(sfv, target_xy, 160);
            const FishShadow* best0 = nullptr;
            double best0_d = 165.0;
            for (const auto& fh : fishes0) {
                const double d = std::hypot(static_cast<double>(fh.cx - target_xy.x),
                                            static_cast<double>(fh.cy - target_xy.y)) / s;
                if (d < best0_d) {
                    best0_d = d;
                    best0 = &fh;
                }
            }
            if (best0 != nullptr) {
                f0 = Point{best0->cx, best0->cy};
                f0_was_real = true;
                cur_fish = f0;
                res.final_fish = f0;
                ever_saw_real_fish = true;
                last_real_fish_t = ctx_.clock->now_s();
            }
        }

        const double ex0 = static_cast<double>(f0.x - p0.x) / s;
        const double ey0 = static_cast<double>(f0.y - p0.y) / s;
        const double d0 = std::hypot(ex0, ey0);
        init_dist_720 = d0;

        if (is_solid_reticle(spawn_bh, 0.72) && d0 <= solid_zero_d && std::abs(ey0) <= solid_zero_dy &&
            (!authorize_release || authorize_release(spawn_frame.view(), p0))) {
            if (auto done = confirm_and_release(p0); done.has_value()) {
                return *done;
            }
        }

        bool has_pending_move_obs = false;
        Point last_move_p = p0;
        Point last_move_f = f0;
        double last_move_dsx = 0.0;
        double last_move_dsy = 0.0;
        bool last_move_had_real_fish = f0_was_real;
        bool did_flick1 = false;
        bool just_moved = false;
        int settle_waits = 0;

        if (d0 > 14.0 || !is_solid_reticle(spawn_bh, 0.72)) {
            const SixPondFlickStep plan =
                compute_six_pond_flick_step(stick_x, stick_y, ex0, ey0, live_gain, /*step_idx=*/0, kMaxStickR720);
            const int raw_ax = static_cast<int>(std::lround(cast_pt.x + plan.next_sx * s));
            const int raw_ay = static_cast<int>(std::lround(cast_pt.y + plan.next_sy * s));
            const int ax = std::clamp(raw_ax, drag_x0, drag_x1);
            const int ay = std::clamp(raw_ay, drag_y0, drag_y1);
            if (plan.boundary_clipped || ax != raw_ax || ay != raw_ay) {
                ever_clipped = true;
            }
            const double flick1_dist_720 =
                std::hypot(static_cast<double>(ax - cur_ax), static_cast<double>(ay - cur_ay)) / s;
            if (flick1_dist_720 >= 1.5) {
                // 短中距（<=135px）2 段 10ms 斜坡、大步（>135px）3 段 20ms 平滑斜坡；按甩距自适应飞行等待窗 [85ms, 130ms]。
                const int ramp_steps = (flick1_dist_720 > 135.0) ? 3 : 2;
                bool moved = true;
                for (int st = 1; st <= ramp_steps && !ctx_.should_stop(); ++st) {
                    const double frac = static_cast<double>(st) / static_cast<double>(ramp_steps);
                    const int tx = static_cast<int>(std::lround(cur_ax + (ax - cur_ax) * frac));
                    const int ty = static_cast<int>(std::lround(cur_ay + (ay - cur_ay) * frac));
                    if (!ctx_.touch->move(0, tx, ty)) {
                        moved = false;
                        break;
                    }
                    if (st < ramp_steps) ctx_.clock->sleep_s(0.010);
                }
                if (moved) {
                    const double j1_ts = ctx_.clock->now_s();
                    first_jump_ms = std::max(0.0, (j1_ts - aim_started_s) * 1000.0);
                    last_move_p = p0;
                    last_move_f = f0;
                    last_move_dsx = static_cast<double>(ax - cur_ax) / s;
                    last_move_dsy = static_cast<double>(ay - cur_ay) / s;
                    last_move_had_real_fish = f0_was_real;
                    has_pending_move_obs = true;
                    did_flick1 = true;
                    just_moved = true;
                    settle_waits = 0;
                    cur_ax = ax;
                    cur_ay = ay;
                    stick_x = static_cast<double>(cur_ax - cast_pt.x) / s;
                    stick_y = static_cast<double>(cur_ay - cast_pt.y) / s;
                    nav_.log_debug("[SIX][FLICK1] pond=" + std::string(pond_id) +
                                   " d0=" + std::to_string(static_cast<int>(std::lround(d0))) +
                                   " e=(" + std::to_string(static_cast<int>(std::lround(ex0))) + "," +
                                   std::to_string(static_cast<int>(std::lround(ey0))) + ")" +
                                   " stk=(" + std::to_string(static_cast<int>(std::lround(stick_x))) + "," +
                                   std::to_string(static_cast<int>(std::lround(stick_y))) + ")" +
                                   " k=(" + format_fixed(live_gain.kx, 2) + "," +
                                   format_fixed(live_gain.ky_for_error(ey0), 2) + ")");
                    const double flight_sleep_s = std::clamp(0.068 + 0.00038 * flick1_dist_720, 0.085, 0.130);
                    ctx_.clock->sleep_s(flight_sleep_s);
                }
            }
        }

        // 判定 #2 与有界极速闭环（最多 3 次精修，先停稳再修正防在途叠推过冲）。
        int corrections = 0;
        int micro_sweeps = 0;
        int none_streak = 0;
        int red_streak = 0;
        int edge_clamp_streak = 0;
        while (!ctx_.should_stop() && (ctx_.clock->now_s() - started) < timeout_s) {
            auto cap = capture_frame();
            if (!cap.ok()) {
                capture_aborted = true;
                cancel_flick_cast(false);
                res.status = ctx_.should_stop() ? AimCastStatus::Stopped : AimCastStatus::CaptureFailed;
                cancel_reason = "capture_failed";
                emit_telem();
                return res;
            }
            ++loop_frames;
            const ImageView fv = cap.value.view();
            perception::FramePerception fp;
            fp.reset_for_frame(fv, ++flick_frame_seq_);
            perception::onnx::ScopedFramePerception fp_scope(fp, /*detach_on_exit=*/true);
            const double now = ctx_.clock->now_s();

            const auto kr = BobberDetector::detect_cast_knob_red_invalid(fv, *ctx_.mapper, cast_pt);
            if (kr.is_red_invalid && kr.red_pixels_720 >= 400.0) {
                knob_red_ever_seen = true;
                last_knob_red_720 = kr.red_pixels_720;
                cancel_flick_cast(/*already_invalid=*/true, kr.red_pixels_720);
                res.cast_rejected = true;
                res.invalid_knob_early_abort = true;
                res.status = AimCastStatus::CastRejected;
                res.last_frame = std::move(cap.value);
                cancel_reason = "dragged_red";
                emit_telem();
                return res;
            }

            // 关键修复（v3_r11 Helium b135ee40 实锤）：刚甩出大步或刚丢圈时严禁以旧起手点 prev_bobber 做局部搜圈，
            // 一律传 nullopt 全图定位新落点，彻底杜绝一甩直达命中鱼群后在旧位搜丢白圈（lost_reticle）。
            const std::optional<Point> search_pred = (just_moved || none_streak >= 1) ? std::nullopt : prev_bobber;
            BobberHit bh = detect_bobber(fv, search_pred, none_streak);
            last_seen_state = bh.state;

            bool toast_rej = false;
            if (check_frame_stamina_and_toasts(cap.value,
                                               bh.state == BobberState::Hit || bh.state == BobberState::Miss,
                                               bh.state == BobberState::Red,
                                               none_streak, toast_rej)) {
                return abort_stamina(cap.value, pending_stamina_trigger);
            }
            if (toast_rej) {
                cancel_flick_cast(false);
                res.cast_rejected = true;
                res.status = AimCastStatus::CastRejected;
                res.last_frame = std::move(cap.value);
                cancel_reason = "toast_reject";
                emit_telem();
                return res;
            }

            if (bh.state == BobberState::Red) {
                if (++red_streak >= 2) {
                    cancel_flick_cast(/*already_invalid=*/true);
                    res.cast_rejected = true;
                    res.status = AimCastStatus::CastRejected;
                    res.last_frame = std::move(cap.value);
                    cancel_reason = "red_ring";
                    emit_telem();
                    return res;
                }
                ctx_.clock->sleep_s(0.034);
                continue;
            }
            red_streak = 0;

            if (bh.state == BobberState::None) {
                if (++none_streak >= 4) {
                    cancel_flick_cast(false);
                    res.status = AimCastStatus::Cancelled;
                    cancel_reason = "lost_reticle";
                    emit_telem();
                    return res;
                }
                ctx_.clock->sleep_s(0.034);
                continue;
            }
            none_streak = 0;
            const double frame_drift_720 =
                (!just_moved && prev_bobber.has_value())
                    ? (std::hypot(static_cast<double>(bh.center.x - prev_bobber->x),
                                  static_cast<double>(bh.center.y - prev_bobber->y)) / s)
                    : 0.0;
            const bool first_post_move_frame = just_moved;
            just_moved = false;
            prev_bobber = bh.center;
            res.final_bobber = bh.center;

            // 同步检出浮漂周边真实鱼影，区分圈内命中鱼与游离重锚鱼。
            const auto fishes = detect_fish_local(fv, bh.center, 155);
            const FishShadow* nearby = nullptr;
            double nearby_d = 1e9;
            const FishShadow* relocated = nullptr;
            double relocated_d = 1e9;
            for (const auto& fh : fishes) {
                const double fd = std::hypot(static_cast<double>(fh.cx - bh.center.x),
                                             static_cast<double>(fh.cy - bh.center.y)) / s;
                if (fd <= kCastVerifyRadius720 && fd < nearby_d) {
                    nearby_d = fd;
                    nearby = &fh;
                } else if (fd > kCastVerifyRadius720 && fd <= kCastTargetSnapRadius720 && fd < relocated_d) {
                    relocated_d = fd;
                    relocated = &fh;
                }
            }
            const FishShadow* active_fish = (nearby != nullptr) ? nearby : relocated;
            if (active_fish != nullptr) {
                const Point new_f{active_fish->cx, active_fish->cy};
                if (std::hypot(static_cast<double>(new_f.x - cur_fish.x),
                               static_cast<double>(new_f.y - cur_fish.y)) / s > 60.0) {
                    ++verify2_relocates;
                }
                cur_fish = new_f;
                res.final_fish = cur_fish;
                ever_saw_real_fish = true;
                last_real_fish_t = now;
            }

            if (did_flick1 && jump1_err_720 < 0.0) {
                jump1_err_720 = std::hypot(static_cast<double>(bh.center.x - cur_fish.x),
                                           static_cast<double>(bh.center.y - cur_fish.y)) / s;
            }

            const double ex = static_cast<double>(cur_fish.x - bh.center.x) / s;
            const double ey = static_cast<double>(cur_fish.y - bh.center.y) / s;
            const double d = std::hypot(ex, ey);
            const double abs_dy = std::abs(ey);
            const double signed_bob_below_fish_dy = static_cast<double>(bh.center.y - cur_fish.y) / s;
            const int pin_tol = static_cast<int>(std::lround(6.0 * s));
            const bool pinned_at_edge =
                (cur_ax <= drag_x0 + pin_tol || cur_ax >= drag_x1 - pin_tol ||
                 cur_ay <= drag_y0 + pin_tol || cur_ay >= drag_y1 - pin_tol ||
                 std::hypot(stick_x, stick_y) >= kMaxStickR720 * 0.90);
            const double conf = bh.ai_used ? bh.ai_confidence : bh.score;
            const bool auth_ok = (!authorize_release || authorize_release(fv, bh.center));

            bool solid_ready = false;
            if (is_solid_reticle(bh, 0.55) && auth_ok) {
                if (nearby != nullptr) {
                    solid_ready =
                        (conf >= 0.78 && d <= solid_zero_d && abs_dy <= solid_zero_dy) ||
                        (corrections >= 1 && conf >= 0.74 && d <= solid_one_d && signed_bob_below_fish_dy <= solid_zero_dy) ||
                        (conf >= 0.55 && d <= 20.0) ||
                        (pinned_at_edge && conf >= 0.85 && d <= 52.0);
                } else if (ever_saw_real_fish && (now - last_real_fish_t) <= 2.0 &&
                           conf >= 0.80 && d <= 52.0) {
                    solid_ready = true;
                }
            }

            if (solid_ready) {
                if (auto done = confirm_and_release(bh.center); done.has_value()) {
                    return *done;
                }
                continue;
            }

            // 防在途叠推过冲（v3_r11 Helium b135ee40 实锤）：
            // 若刚完成甩指且尚未命中实线，先用 1–2 帧 (34ms) 确认浮漂已物理停稳（帧间漂移 <= 10px），
            // 严禁在浮漂仍在滑向鱼影时叠推第二脚导致冲穿池壁变红/左右震荡。
            if ((first_post_move_frame || frame_drift_720 > 10.0) && settle_waits < 2 &&
                (ctx_.clock->now_s() - started) < timeout_s - 0.25) {
                ++settle_waits;
                ctx_.clock->sleep_s(0.034);
                continue;
            }

            // 仅在浮漂物理停稳后更新单步镜头平移抵消增益，严防在途残距把实时 kx/ky 拉低诱发过冲。
            if (has_pending_move_obs && active_fish != nullptr && last_move_had_real_fish) {
                const double f_jump = std::hypot(static_cast<double>(cur_fish.x - last_move_f.x),
                                                 static_cast<double>(cur_fish.y - last_move_f.y)) / s;
                if (f_jump <= 115.0) {
                    const double cl_x = ((last_move_f.x - last_move_p.x) - (cur_fish.x - bh.center.x)) / s;
                    const double cl_y = ((last_move_f.y - last_move_p.y) - (cur_fish.y - bh.center.y)) / s;
                    if (std::abs(last_move_dsx) >= 24.0 && cl_x * last_move_dsx > 0.0) {
                        const double obs_kx = std::clamp(cl_x / last_move_dsx, SixPondFlickGainStore::kMinKxBase * dpi_ratio, 2.20);
                        live_gain.kx = 0.65 * obs_kx + 0.35 * live_gain.kx;
                    }
                    if (std::abs(last_move_dsy) >= 24.0 && cl_y * last_move_dsy > 0.0) {
                        const double min_ky =
                            ((last_move_dsy < 0.0) ? SixPondFlickGainStore::kMinKyUpBase : SixPondFlickGainStore::kMinKyDnBase) *
                            dpi_ratio;
                        const double obs_ky = std::clamp(cl_y / last_move_dsy, min_ky, 2.20);
                        if (last_move_dsy < 0.0) {
                            live_gain.ky_up = 0.65 * obs_ky + 0.35 * live_gain.ky_up;
                        } else {
                            live_gain.ky_dn = 0.65 * obs_ky + 0.35 * live_gain.ky_dn;
                        }
                    }
                }
            }
            has_pending_move_obs = false;

            if (pinned_at_edge && d > 55.0) {
                if (++edge_clamp_streak >= 2) {
                    cancel_flick_cast(false);
                    res.clamped = true;
                    res.status = AimCastStatus::Clamped;
                    cancel_reason = "out_of_range";
                    emit_telem();
                    return res;
                }
            } else {
                edge_clamp_streak = 0;
            }

            if (corrections >= 3) {
                break;
            }

            double adj_ex = ex;
            double adj_ey = ey;
            if (bh.state == BobberState::Miss && d <= 12.0 && micro_sweeps < 2) {
                adj_ey += (micro_sweeps % 2 == 0) ? -9.0 : 9.0;
                ++micro_sweeps;
            }
            const SixPondFlickStep step =
                compute_six_pond_flick_step(stick_x, stick_y, adj_ex, adj_ey, live_gain, corrections + 1, kMaxStickR720);
            const int raw_ax = static_cast<int>(std::lround(cast_pt.x + step.next_sx * s));
            const int raw_ay = static_cast<int>(std::lround(cast_pt.y + step.next_sy * s));
            const int ax = std::clamp(raw_ax, drag_x0, drag_x1);
            const int ay = std::clamp(raw_ay, drag_y0, drag_y1);
            if (step.boundary_clipped || ax != raw_ax || ay != raw_ay) {
                ever_clipped = true;
            }
            const double move_dist_720 =
                std::hypot(static_cast<double>(ax - cur_ax), static_cast<double>(ay - cur_ay)) / s;
            if (move_dist_720 < 1.5) {
                if (is_solid_reticle(bh, 0.72) && d <= solid_wide_d && auth_ok) {
                    if (auto done = confirm_and_release(bh.center); done.has_value()) {
                        return *done;
                    }
                }
                if (++edge_clamp_streak >= 2) {
                    cancel_flick_cast(false);
                    res.clamped = true;
                    res.status = AimCastStatus::Clamped;
                    cancel_reason = "edge_saturated";
                    emit_telem();
                    return res;
                }
                ctx_.clock->sleep_s(0.034);
                continue;
            }

            bool corr_moved = true;
            if (move_dist_720 > 55.0) {
                const int mx = static_cast<int>(std::lround(0.5 * (cur_ax + ax)));
                const int my = static_cast<int>(std::lround(0.5 * (cur_ay + ay)));
                corr_moved = ctx_.touch->move(0, mx, my);
                if (corr_moved && !ctx_.should_stop()) {
                    ctx_.clock->sleep_s(0.010);
                    corr_moved = ctx_.touch->move(0, ax, ay);
                }
            } else {
                corr_moved = ctx_.touch->move(0, ax, ay);
            }
            if (corr_moved) {
                last_move_p = bh.center;
                last_move_f = cur_fish;
                last_move_dsx = static_cast<double>(ax - cur_ax) / s;
                last_move_dsy = static_cast<double>(ay - cur_ay) / s;
                last_move_had_real_fish = (active_fish != nullptr);
                has_pending_move_obs = true;
                just_moved = (move_dist_720 >= 25.0);
                settle_waits = 0;
                cur_ax = ax;
                cur_ay = ay;
                stick_x = static_cast<double>(cur_ax - cast_pt.x) / s;
                stick_y = static_cast<double>(cur_ay - cast_pt.y) / s;
                ++corrections;
                ++verify2_nudges;
                ctx_.clock->sleep_s((move_dist_720 > 35.0) ? 0.105 : 0.075);
            } else {
                ctx_.clock->sleep_s(0.034);
            }
        }

        cancel_flick_cast(false);
        res.status = ctx_.should_stop() ? AimCastStatus::Stopped : AimCastStatus::Cancelled;
        cancel_reason = ctx_.should_stop() ? "stopped" : "timeout";
        emit_telem();
        return res;
    }

    // 针对单个池循环钓鱼，直至该池清空、达到每池/每侧上限、达到全局目标或出现可恢复/致命错误。
    LoopExit visit_single_pond(std::string_view pond_id) {
        PETIT_OP_SPAN(common::OpCategory::Action, "six_pond_visit");
        route_.begin_visit(pond_id, out_.total_catches);
        if (!cfg_.six_pond_turbo_v4) {
            skip_zones_.clear();
        }
        const double pond_t0_s = ctx_.clock->now_s();
        const int start_catches = out_.total_catches;
        const int start_casts = out_.casts_attempted;
        int scans_count = 0;
        int max_raw_seen = 0;
        int max_vis_seen = 0;
        PondScanOutcome last_scan{};
        bool has_last_scan = false;
        int empty_streak = 0;
        int failures = 0;
        int water_dropouts = 0;
        bool confirmed_station_water = false;

        auto log_pond_leave = [&](std::string_view reason_tag, std::string_view reason_zh) {
            const double elapsed_s = std::max(0.0, ctx_.clock->now_s() - pond_t0_s);
            const int pond_catches = std::max(0, out_.total_catches - start_catches);
            const int pond_casts = std::max(0, out_.casts_attempted - start_casts);
            emit_six_trace("[SIX][LEAVE] st=" + std::string(route_.current_station().name) +
                           " pond=" + std::string(pond_id) +
                           " reason=" + std::string(reason_tag) +
                           " catches=" + std::to_string(pond_catches) +
                           " casts=" + std::to_string(pond_casts) +
                           " fails=" + std::to_string(failures) +
                           " scans=" + std::to_string(scans_count) +
                           " max_raw=" + std::to_string(max_raw_seen) +
                           " max_vis=" + std::to_string(max_vis_seen) +
                           " ms=" + std::to_string(static_cast<int>(std::lround(elapsed_s * 1000.0))));
            if (ctx_.should_stop()) return;
            std::string summary = std::string(pond_id) + " 池" + std::string(reason_zh);
            if (pond_catches > 0 || pond_casts > 0) {
                summary += "：上鱼 " + std::to_string(pond_catches) + " / 抛竿 " + std::to_string(pond_casts);
            }
            if (reason_tag == "empty" || reason_tag == "confirm_empty" || reason_tag == "confirm_miss") {
                summary += "（扫描 " + std::to_string(scans_count) + " 帧";
                if (has_last_scan) {
                    if (last_scan.raw_count > 0) {
                        summary += "，裸检 " + std::to_string(last_scan.raw_count) + " 条｜边界外 " +
                                   std::to_string(last_scan.drop_bounds) + "、死角 " +
                                   std::to_string(last_scan.drop_corner) + "、跳过 " +
                                   std::to_string(last_scan.drop_skip_zone);
                    } else {
                        summary += "，未见鱼影";
                    }
                    summary += "，水覆 L=" + format_fixed(last_scan.cov_left * 100.0, 0) + "% R=" +
                               format_fixed(last_scan.cov_right * 100.0, 0) + "%";
                }
                summary += "）";
            } else if (reason_tag == "pond_limit" || reason_tag == "side_limit") {
                summary += "（本池峰值可见 " + std::to_string(max_vis_seen) + " 条）";
            } else if (reason_tag == "water_unclear" && has_last_scan) {
                summary += "（水覆 L=" + format_fixed(last_scan.cov_left * 100.0, 0) + "% R=" +
                           format_fixed(last_scan.cov_right * 100.0, 0) + "%，wpx=" +
                           std::to_string(last_scan.water_px) + "）";
            }
            summary += "，耗时 " + format_fixed(elapsed_s, 1) + "s";
            detail::emit_info(ctx_, summary);
        };

        if (const auto lim = route_.limit_reason(out_.total_catches); lim.has_value()) {
            log_pond_leave(*lim == "side" ? "side_limit_pre" : "pond_limit_pre",
                           *lim == "side"
                               ? ("跳过（同侧已达 " + std::to_string(route_.max_catches_per_side()) + " 条上限）")
                               : ("跳过（单池已达 " + std::to_string(route_.max_catches_per_pond()) + " 条上限）"));
            return LoopExit::Completed;
        }

        bool need_strong_pivot = station_post_unstick_;
        station_post_unstick_ = false;
        bool just_yaw_assisted = false;
        bool single_corner_unwedged = false;
        bool saw_unbiased_fish_before_yaw = false;
        bool suppress_right_yaw_assist = false;
        double last_visit_guard_s = -1e9;
        std::optional<std::pair<double, double>> last_failed_tgt_720;
        int same_tgt_fail_streak = 0;
        bool same_tgt_saw_invalid = false;
        detail::PondSceneSegment cached_empty_scene{};
        detail::PondSceneSegment stationary_scene_{};
        double stationary_scene_bias_deg_ = -999.0;
        int last_catch_visible_count_ = 0;
        const bool turbo = cfg_.six_pond_turbo_v4;
        const CastStrategy eff_strat = effective_cast_strategy();

        // 仅当开启独立开关 SixPond_TurboCastV4 时，通过线程局部 ScopedPondHotTuningProfile 注入六池专属 4.0 极速参数，
        // 离开当前池作用域自动还原，对其他所有钓鱼任务零影响。
        PondHotTuningProfile turbo_hot = active_pond_hot_tuning();
        if (turbo) {
            // 六池专属 30fps 同步极速拍频（仅限当前池作用域，零跨任务影响）：
            // - cast_hold=0.085s / inflight=0.075s / loop=34ms 对齐 30fps (33.3ms) 单帧节奏；
            // - Stage A10b 验证 0.22s 虽压低 bob 至 16.3ms，但全轮 18/21=216.2/h 未晋升，按棘轮还原。
            turbo_hot.cast_hold_before_drag_s = 0.085;
            const auto pond_side = target_side_for_pond(pond_id);
            // Stage A5a 棘轮复核证伪 0.94、Stage A9f 证伪 0.90/0.88（6 次 dragged_into_red 拒抛，cancel=11.9s）；
            // 严格守住实证最稳甜区（Right=0.84 / Single=0.84 / Left=0.82，配 Right=0.75/Left=0.85/Single=1.00 增益）。
            turbo_hot.first_jump_frac_override =
                (pond_side.has_value() && *pond_side == 1)
                    ? 0.84
                    : ((pond_side.has_value() && *pond_side == 0) ? 0.84 : 0.82);
            turbo_hot.v040_inflight_fresh_s = 0.075;
            turbo_hot.aim_min_loop_period_ms = 34.0;
            turbo_hot.cold_gain_prior_cap =
                (pond_side.has_value() && *pond_side == 1)
                    ? 0.75
                    : ((pond_side.has_value() && *pond_side == 0) ? 1.00 : 0.85);
            turbo_hot.solid_confirm_sleep_ms = 34.0;
            turbo_hot.allow_outer_solid_frame1_seed = true;
            turbo_hot.verify_max_passes = 4;
            turbo_hot.solid_zero_nudge_max_dist_720 = 46.0;
            turbo_hot.solid_zero_nudge_max_dy_720 = 24.0;
            turbo_hot.solid_one_nudge_max_dist_720 = 58.0;
            // 实测证实普通鱼战斗+庆祝为游戏固定 ~4.61s 时长，保留 40ms/22ms 最稳省电拍频（34/14ms 反而 4648ms）。
            turbo_hot.reel_confirm_min_s = 0.07;
            turbo_hot.reel_confirm_fallback_s = 0.09;
            turbo_hot.reel_pulse_hold_ms = 40.0;
            turbo_hot.reel_pulse_gap_ms = 22.0;
        }
        std::optional<ScopedPondHotTuningProfile> turbo_scope;
        if (turbo) {
            turbo_scope.emplace(&turbo_hot);
        }

        // 双池站左池（A3/B3）刚在 bias==0° 下连续 2 帧确认左右两池均无有效鱼影（镜头未偏转）时，
        // 右池（A2/B2）已在相同 2 帧全景视野中验证为空，直接 0ms 共享空池离池省去 ~120ms 重复双扫。
        const auto& cur_station_ref = route_.current_station();
        if (turbo && cur_station_ref.is_double() && pond_id == cur_station_ref.ponds[1] &&
            station_yaw_bias_deg_ < 5.0 &&
            dual_scan_cache_.leg == route_.leg() &&
            (ctx_.clock->now_s() - dual_scan_cache_.ts_s) <= 0.30 &&
            dual_scan_cache_.both_empty_frames >= 2 &&
            is_pond_water_ok(cur_station_ref, pond_id,
                             WaterFractions{dual_scan_cache_.cov_left, dual_scan_cache_.cov_right},
                             0.0, false)) {
            scans_count = dual_scan_cache_.both_empty_frames;
            last_scan.cov_left = dual_scan_cache_.cov_left;
            last_scan.cov_right = dual_scan_cache_.cov_right;
            last_scan.water_px = dual_scan_cache_.water_px;
            has_last_scan = true;
            dual_scan_cache_ = {};
            log_pond_leave("empty", "空池离池");
            return LoopExit::Completed;
        }

        while (!ctx_.should_stop() && ctx_.clock->now_s() < deadline_s_) {
            sync_async_settlement(/*drain_all=*/false);
            if (route_.reached_catch_limit(out_.total_catches)) {
                log_pond_leave("catch_limit", "完成（已达总钓获上限）");
                finish_completed("已达总钓获上限");
                return LoopExit::Completed;
            }
            if (const auto lim = route_.limit_reason(out_.total_catches); lim.has_value()) {
                log_pond_leave(*lim == "side" ? "side_limit" : "pond_limit",
                               *lim == "side"
                                   ? ("结束（达同侧 " + std::to_string(route_.max_catches_per_side()) + " 条上限）")
                                   : ("结束（达单池 " + std::to_string(route_.max_catches_per_pond()) + " 条上限）"));
                return LoopExit::Completed;
            }
            const int max_pond_failures = turbo ? 4 : 3;
            if (failures >= max_pond_failures) {
                log_pond_leave("failures_limit", "跳过（连续失败 " + std::to_string(failures) + " 次）");
                return LoopExit::Completed;
            }

            // 跨日 06:00 刷新守卫
            const std::int64_t cur_day = server_day_key_utc8_06(current_epoch_seconds(cfg_.now_epoch_sec_override));
            if (cur_day != day_key_) {
                day_key_ = cur_day;
                last_lost_reason_ = "已过每日 06:00 刷新时间，复查钓鱼界面";
                return LoopExit::Lost;
            }

            const bool can_reuse_dual_first_frame =
                turbo && scans_count == 0 && cur_station_ref.is_double() &&
                pond_id == cur_station_ref.ponds[1] && station_yaw_bias_deg_ < 5.0 &&
                dual_scan_cache_.leg == route_.leg() &&
                (ctx_.clock->now_s() - dual_scan_cache_.ts_s) <= 0.22 &&
                !dual_scan_cache_.raw.empty() && !dual_scan_cache_.scene.water.mask_small.empty();
            const bool can_reuse_arrival_frame =
                turbo && !can_reuse_dual_first_frame && scans_count == 0 &&
                pond_id == cur_station_ref.ponds[0] && station_yaw_bias_deg_ < 5.0 &&
                arrival_scan_cache_.leg == route_.leg() &&
                (ctx_.clock->now_s() - arrival_scan_cache_.ts_s) <= 0.20 &&
                !arrival_scan_cache_.raw.empty() && !arrival_scan_cache_.scene.water.mask_small.empty();

            internal::CapturedSixFrame cap{};
            if (can_reuse_dual_first_frame) {
                cap.ok = true;
                cap.raw = dual_scan_cache_.raw;
                cap.norm_720 = dual_scan_cache_.norm_720;
            } else if (can_reuse_arrival_frame) {
                cap.ok = true;
                cap.raw = arrival_scan_cache_.raw;
                cap.norm_720 = arrival_scan_cache_.norm_720;
            } else {
                cap = internal::capture_six_frame(ctx_, true);
                if (cap.stopped) return LoopExit::Stopped;
                if (!cap.ok) {
                    last_lost_reason_ = cap.error;
                    return LoopExit::Lost;
                }
            }

            // 弹窗/来电/断网/背包满检查：进池首拍必检，同池高频复扫（~55ms/拍）按 0.45s (>2.2Hz) 节流省去背靠背重复全图模板探针。
            const double guard_now_s = ctx_.clock->now_s();
            if (!turbo || scans_count == 0 || (guard_now_s - last_visit_guard_s) >= 0.45) {
                last_visit_guard_s = guard_now_s;
                const auto guard = detail::guard_pond_patrol_overlay(
                    ctx_, stick_, cap.raw.view(), popup_state_, /*allow_blurred_rod_hint=*/true,
                    nullptr, &overlay_guard_, &dialogue_service_,
                    cfg_.auto_accept_visit, cfg_.visit_whitelist);
                if (guard == detail::PondPopupGuardOutcome::Stopped || ctx_.should_stop()) {
                    return LoopExit::Stopped;
                }
                if (guard == detail::PondPopupGuardOutcome::OverlayBlocked) {
                    finish_fatal("OVERLAY_BLOCKED", "钓鱼期间命中付费/退出安全阻断弹窗，已零点击停止");
                    return LoopExit::Fatal;
                }
                if (guard == detail::PondPopupGuardOutcome::GameRestarted) {
                    finish_fatal("pond_game_restarted", "检测到游戏疑似重启并回到启动画面，已停止触控");
                    return LoopExit::Fatal;
                }
                if (guard == detail::PondPopupGuardOutcome::Continue) {
                    (void)internal::sleep_checked(ctx_, 0.12, deadline_s_);
                    continue;
                }

                const auto nr = net_guard_.check_and_recover(ctx_, cap.raw.view(), nullptr, /*require_visual_hint=*/true);
                if (nr.is_fatal()) {
                    out_.network_fatal = true;
                    finish_fatal("NETWORK_FATAL", "网络断线重连失败，停止六池钓鱼");
                    return LoopExit::Fatal;
                }
                if (nr.recovered()) {
                    detail::ensure_rod_equipped(ctx_, cap.raw.view());
                    skip_zones_.clear();
                    pond_skip_zones_.clear();
                    continue;
                }
            }

            if (fishing_core::check_bag_full(ctx_, cap.raw.view(), &last_bag_ocr_s_, 3.0)) {
                finish_fatal("BAG_FULL", "检测到背包已满，已安全停止六池钓鱼");
                return LoopExit::Fatal;
            }

            // 第一帧观测鱼影：首拍后（可能正值进站减速/收鱼淡出）复查时绝不复用旧水体掩膜，确保获得静止清晰水面分割；
            // 同站刚从空池 3 号池切到 2 号池（0 抛竿且 bias==0°）时可复用 1ms 前刚分割好的同站静止水体掩膜省 ~25ms。
            // 静态站位水体掩膜复用：角色在同一偏航角静止未动（如收鱼后复扫/空池复扫）直接复用同站已分割水掩膜省 ~35ms ONNX；
            // 凡发生微转/脱角/偏镜/补食均立即失效重分割。
            const bool can_reuse_stationary_scene =
                turbo && !just_yaw_assisted && !stationary_scene_.water.mask_small.empty() &&
                std::abs(stationary_scene_bias_deg_ - station_yaw_bias_deg_) < 1.0;
            const detail::PondSceneSegment* empty_reuse =
                can_reuse_dual_first_frame
                    ? &dual_scan_cache_.scene
                    : (can_reuse_arrival_frame
                           ? &arrival_scan_cache_.scene
                           : (can_reuse_stationary_scene
                                  ? &stationary_scene_
                                  : ((turbo && scans_count == 0 && station_yaw_bias_deg_ < 5.0 &&
                                      !station_reuse_scene_.water.mask_small.empty())
                                         ? &station_reuse_scene_
                                         : ((turbo && empty_streak >= 2 && !just_yaw_assisted && !cached_empty_scene.water.mask_small.empty())
                                                ? &cached_empty_scene
                                                : nullptr))));
            const std::vector<FishShadow>* reuse_hits =
                can_reuse_dual_first_frame
                    ? &dual_scan_cache_.all_raw_hits
                    : (can_reuse_arrival_frame && arrival_scan_cache_.has_raw_hits
                           ? &arrival_scan_cache_.all_raw_hits
                           : nullptr);
            const auto scan1 = scan_pond_targets(
                pond_id, cap.raw.view(), cap.norm_720.view(), empty_reuse, reuse_hits,
                /*allow_empty_recheck=*/(empty_streak == 0));
            if (can_reuse_dual_first_frame) {
                dual_scan_cache_ = {};
            }
            if (can_reuse_arrival_frame) {
                arrival_scan_cache_ = {};
            }
            station_reuse_scene_ = {};
            ++scans_count;
            max_raw_seen = std::max(max_raw_seen, scan1.raw_count);
            max_vis_seen = std::max(max_vis_seen, scan1.visible_count);
            last_scan = scan1;
            has_last_scan = true;
            if (scan1.water_unclear) {
                cached_empty_scene = {};
                stationary_scene_ = {};
                // 同站已确认清晰大水面后若遇模拟器高延迟瞬态全零空掩膜（r14_video 01:39.6 L228-229 wpx=0 但绿水 100% 清晰），
                // 放宽至连续 4 帧确认再报错，避免 200ms 瞬态空掩膜误打断池内节奏。
                const int max_dropouts = (confirmed_station_water && scan1.water_px == 0) ? 4 : 2;
                if (++water_dropouts >= max_dropouts) {
                    log_pond_leave("water_unclear", "水面异常（转入自动恢复）");
                    last_lost_reason_ = scan1.error;
                    return LoopExit::Lost;
                }
                (void)internal::sleep_checked(ctx_, 0.12, deadline_s_);
                continue;
            }
            water_dropouts = 0;
            if (scan1.water_px >= 80000) {
                confirmed_station_water = true;
                stationary_scene_ = scan1.scene;
                stationary_scene_bias_deg_ = station_yaw_bias_deg_;
            }
            if (scan1.targets.empty()) {
                cached_empty_scene = scan1.scene;
                // (1) 若刚钓起本池唯一可见鱼影且起鱼后首帧全图检出 0 条，1 帧快离；
                // (2) 双池站首帧检出左池 0 鱼且同帧右池已有 >=1 条高置信真鱼（>=0.55），直接 0ms 切右池省 ~110ms 复扫。
                const bool fast_single_fish_clear =
                    turbo && (out_.total_catches > start_catches) &&
                    (last_catch_visible_count_ == 1) && (scan1.visible_count == 0);
                const bool fast_right_ready_switch =
                    turbo && cur_station_ref.is_double() && pond_id == cur_station_ref.ponds[0] &&
                    station_yaw_bias_deg_ < 5.0 && out_.casts_attempted == start_casts &&
                    dual_scan_cache_.leg == route_.leg() && dual_scan_cache_.right_has_high_conf_fish &&
                    scan1.visible_count == 0;
                const int empty_limit = (fast_single_fish_clear || fast_right_ready_switch) ? 1 : (turbo ? 2 : 3);
                if (++empty_streak >= empty_limit) {
                    // 仅当 +37° 下完全未检到目标（非 SDF 判死角过滤）且 0° 确实有鱼时，回退 0° 一次避免无效往返。
                    if (turbo && station_yaw_bias_deg_ > 5.0 && out_.casts_attempted == start_casts &&
                        saw_unbiased_fish_before_yaw && !suppress_right_yaw_assist &&
                        last_scan.drop_corner == 0 && last_scan.drop_skip_zone == 0) {
                        const double unwind = station_yaw_bias_deg_;
                        (void)nav_.burst_yaw(-unwind * nav_.ppd(), /*resume_move=*/false);
                        station_yaw_bias_deg_ = 0.0;
                        last_pivot_ang_ += unwind * (kPi / 180.0);
                        station_pivoted_ = false;
                        last_cast_pond_.clear();
                        phys_state_.pond_side = SixPondPondSideState::Center;
                        suppress_right_yaw_assist = true;
                        saw_unbiased_fish_before_yaw = false;
                        empty_streak = 0;
                        cached_empty_scene = {};
                        stationary_scene_ = {};
                        nav_.log_debug("turbo_right_pool_revert_0deg_recheck pond=" + std::string(pond_id));
                        (void)internal::sleep_checked(ctx_, 0.075, deadline_s_);
                        continue;
                    }
                    if (out_.casts_attempted == start_casts && station_yaw_bias_deg_ < 5.0 &&
                        !scan1.scene.water.mask_small.empty()) {
                        station_reuse_scene_ = scan1.scene;
                    }
                    log_pond_leave("empty", (out_.total_catches > start_catches) ? "清空" : "空池离池");
                    return LoopExit::Completed;
                }
                // 刚疾跑刹停进站 <240ms 首帧未见鱼时（如 r26 01:19 A1 81ms 双帧急停俯仰晃动漏掉南侧大鱼），
                // 第 2 帧留 65ms 等镜头俯仰停稳再复核（有鱼 0ms 开销，全轮空池仅 +0.2s）。
                const bool post_arrival_first_empty =
                    turbo && scans_count == 1 && (ctx_.clock->now_s() - station_arrival_s_) < 0.24;
                (void)internal::sleep_checked(ctx_, turbo ? (post_arrival_first_empty ? 0.065 : 0.015) : 0.13, deadline_s_);
                continue;
            }
            cached_empty_scene = {};
            just_yaw_assisted = false;

            // 仅在确认当前池确实有可钓目标鱼后才检查并执行原地补食（省去空池每帧体力探针，且避免在刚钓空的 a2/b2 原地站桩进食后才跑长段）；
            // 视频 r2_video.mp4 (00:41.500) 实证补食完成后 ~0.45s HUD 体力已回涨至 29。
            if (cfg_.auto_eat && (ctx_.clock->now_s() - last_ate_ok_s_) >= 3.5) {
                bool ate = false;
                if (!fishing_core::ensure_patrol_stamina_ok(
                        ctx_, stick_, cap.raw.view(), cfg_.auto_eat, out_.eat_attempts, &ate,
                        cfg_.auto_refill_food_bag)) {
                    finish_fatal("OUT_OF_STAMINA", "体力耗尽且无法补食，已安全停止六池钓鱼");
                    return LoopExit::Fatal;
                }
                if (ate) {
                    const double eat_done_s = ctx_.clock->now_s();
                    last_ate_ok_s_ = eat_done_s;
                    // 进食会重置角色朝向；视频 v2_r5 实证「钓竿按钮重现」与「体力数字跳至 30」严格同步于同一帧：
                    // 轮询连续 2 帧 is_idle_hud 替代固定等待，既根治 eat1 早抛盲甩（3.26s）又省去 eat2 冗余静置（~1.0s）。
                    station_pivoted_ = false;
                    last_cast_pond_.clear();
                    phys_state_.pond_side = SixPondPondSideState::Center;
                    stationary_scene_ = {};
                    // Stage A1 Helium 358c34bc 实锤 0.22s 在体力 27->30 动画结束前即开竿触发 3.38s 零检出落水；
                    // 回调至 0.42s（仍比初版 0.55s 快 130ms）兼顾稳态与效率。
                    if (!internal::sleep_checked(ctx_, 0.42, deadline_s_)) {
                        return LoopExit::Stopped;
                    }
                    if (ctx_.hud_probe != nullptr && ctx_.mapper != nullptr) {
                        int idle_ready_streak = 0;
                        while (!ctx_.should_stop() && (ctx_.clock->now_s() - eat_done_s) < 2.40) {
                            const auto ecap = internal::capture_six_frame(ctx_, true);
                            if (ecap.stopped) return LoopExit::Stopped;
                            if (ecap.ok && ctx_.hud_probe->is_idle_hud(ecap.raw.view(), *ctx_.mapper)) {
                                if (++idle_ready_streak >= 2) {
                                    break;
                                }
                            } else {
                                idle_ready_streak = 0;
                            }
                            if (!internal::sleep_checked(ctx_, 0.065, deadline_s_)) {
                                return LoopExit::Stopped;
                            }
                        }
                    } else {
                        (void)internal::sleep_checked(ctx_, 1.05, deadline_s_);
                    }
                    continue;
                }
            }

            // 方案 A Stage A9d（a9a +28.08s 与 a9c +18.87s 连续实锤）：原先 +0.88π（+158.4° 西南）脱角会向南倒退跨过横瀑布墙，
            // 导致 A1 首次抛竿圈落入下池 pos=(360,549) 并跨墙撞红球（-4.2..4.7s + 丢鱼）；改为 -0.92π（-165.6° 西北偏西）
            // 仅在停靠贴近右侧高台边角（cov_left < 0.80 或起手红球重试且 cov_left < 0.85）时向西微北脱离右侧边角，杜绝回退下池。
            if (turbo && target_side_for_pond(pond_id) == std::optional<int>(0) &&
                !single_corner_unwedged &&
                (last_scan.cov_left < 0.80 || (need_strong_pivot && last_scan.cov_left < 0.85))) {
                const double since_arr_u = ctx_.clock->now_s() - station_arrival_s_;
                if (since_arr_u >= 0.072 && since_arr_u < 0.480) {
                    (void)internal::sleep_checked(ctx_, 0.480 - since_arr_u, deadline_s_);
                }
                if (stick_.step_move(-0.92 * kPi, 0.85, 0.23, /*release_after=*/true)) {
                    single_corner_unwedged = true;
                    station_pivoted_ = false;
                    last_cast_pond_.clear();
                    phys_state_.pond_side = SixPondPondSideState::Center;
                    stationary_scene_ = {};
                    nav_.log_debug("turbo_single_corner_unwedge pond=" + std::string(pond_id));
                    (void)internal::sleep_checked(ctx_, 0.035, deadline_s_);
                    continue;
                }
            }

            // 单程 +37° 偏镜：仅当右池鱼明显偏右（fx >= 845）时才顺时针转 +37° 扩大射界；
            // fx ∈ [795, 845) 直接 0° 直抛，防止把近西侧真鱼（如 v2_r4 L579 fx=801）甩向 A3-A2 斜向隔堤连红丢鱼。
            if (turbo && station_yaw_bias_deg_ < 5.0 &&
                target_side_for_pond(pond_id) == std::optional<int>(1)) {
                const double top_fx_720 =
                    static_cast<double>(scan1.targets.front().cx) * frame_scale_to_720_x(cap.raw.view());
                const double top_fy_720 =
                    static_cast<double>(scan1.targets.front().cy) * frame_scale_to_720_y(cap.raw.view());
                const bool far_upper_right_must_bias = (top_fx_720 >= 885.0 && top_fy_720 < 305.0);
                if ((!suppress_right_yaw_assist || far_upper_right_must_bias) &&
                    top_fx_720 >= 865.0 && !(top_fy_720 >= 325.0 && top_fx_720 <= 885.0)) {
                    constexpr double kRightPoolYawBiasDeg = 37.0;
                    const bool yaw_ok = nav_.burst_yaw(kRightPoolYawBiasDeg * nav_.ppd(), /*resume_move=*/false);
                    if (yaw_ok) {
                        saw_unbiased_fish_before_yaw = true;
                        station_yaw_bias_deg_ = kRightPoolYawBiasDeg;
                        last_pivot_ang_ -= kRightPoolYawBiasDeg * (kPi / 180.0);
                        station_pivoted_ = false;
                        phys_state_.pond_side = SixPondPondSideState::Center;
                        stationary_scene_ = {};
                        just_yaw_assisted = true;
                        nav_.log_debug("turbo_right_pool_yaw_assist +" +
                                       format_fixed(kRightPoolYawBiasDeg, 0) + "° fx=" +
                                       format_fixed(top_fx_720, 0));
                        (void)internal::sleep_checked(ctx_, 0.075, deadline_s_);
                        continue;
                    }
                }
            }

            // 静止高置信鱼影（>=0.50）在六池 4.0 特调下跳过二次确认直入瞄准；
            // 低置信暗夜鱼影（0.24..0.49）与普通模式均强制双帧独立匹配，杜绝单帧噪点误抛。
            // 静止高置信鱼影（>=0.50）且前帧未刚扫出空池（empty_streak==0）时跳过二次确认直入瞄准（真鱼 0ms 额外开销）；
            // 若前帧刚扫出 vis=0（如 r18_video 02:58 L329->L331 收鱼计数跳动瞬间冒出单帧 0.87 虚检），强制 32ms 双帧复核拦住空池残影。
            FishShadow target{};
            detail::PondSceneSegment active_scene = scan1.scene;
            SixPondWaterSdf active_sdf = scan1.sdf;
            std::optional<double> active_div_x = scan1.divider_x_720;
            SixPondPoolBox active_pool_box = scan1.pool_box;
            int visible_count = scan1.visible_count;
            Image confirm_raw_for_scale = cap.raw;
            const bool skip_confirm = turbo && (empty_streak == 0) && (scan1.targets.front().score >= 0.50);
            if (skip_confirm) {
                target = scan1.targets.front();
                empty_streak = 0;
            } else {
                if (!internal::sleep_checked(ctx_, turbo ? 0.032 : 0.045, deadline_s_)) {
                    return LoopExit::Stopped;
                }
                const auto cap2 = internal::capture_six_frame(ctx_, true);
                if (cap2.stopped) return LoopExit::Stopped;
                if (!cap2.ok) {
                    last_lost_reason_ = cap2.error;
                    return LoopExit::Lost;
                }
                const auto scan2 = scan_pond_targets(
                    pond_id, cap2.raw.view(), cap2.norm_720.view(),
                    cfg_.fast_aim ? &scan1.scene : nullptr, nullptr, /*allow_empty_recheck=*/false);
                ++scans_count;
                max_raw_seen = std::max(max_raw_seen, scan2.raw_count);
                max_vis_seen = std::max(max_vis_seen, scan2.visible_count);
                last_scan = scan2;
                has_last_scan = true;
                if (!scan2.ok || scan2.targets.empty()) {
                    if (++empty_streak >= (turbo ? 2 : 3)) {
                        log_pond_leave("confirm_empty", "二次确认空池离池");
                        return LoopExit::Completed;
                    }
                    (void)internal::sleep_checked(ctx_, turbo ? 0.065 : 0.13, deadline_s_);
                    continue;
                }
                const auto matched = detail::match_pond_fish(
                    scan1.targets.front(), scan2.targets, 95.0 * ctx_.mapper->scale());
                if (!matched.has_value()) {
                    if (turbo && scan2.targets.front().score >= 0.50) {
                        empty_streak = 0;
                        target = scan2.targets.front();
                        active_scene = scan2.scene;
                        active_sdf = scan2.sdf;
                        active_div_x = scan2.divider_x_720;
                        active_pool_box = scan2.pool_box;
                        visible_count = scan2.visible_count;
                        confirm_raw_for_scale = cap2.raw;
                    } else {
                        if (++empty_streak >= (turbo ? 2 : 3)) {
                            log_pond_leave("confirm_miss", "双帧匹配落空离池");
                            return LoopExit::Completed;
                        }
                        continue;
                    }
                } else {
                    empty_streak = 0;
                    target = *matched;
                    active_scene = scan2.scene;
                    active_sdf = scan2.sdf;
                    active_div_x = scan2.divider_x_720;
                    active_pool_box = scan2.pool_box;
                    visible_count = scan2.visible_count;
                    confirm_raw_for_scale = cap2.raw;
                }
            }
            ++sub_out_.fish_sighted;

            // 执行移动端闭环瞄准抛竿 + 等咬收线结算
            const Point target_pt{target.cx, target.cy};
            const Point feet_pt = ctx_.mapper->map_pt_720(640.0, 450.0);

            bool did_pivot = false;
            const bool was_strong_pivot = need_strong_pivot;
            if (turbo) {
                // 视觉闭环岸位微转：结合实时 pool_box 与 divider_x_720 杜绝跨隔堤起圈与外墙撞红。
                did_pivot = pre_cast_body_pivot(pond_id, target_pt, feet_pt, need_strong_pivot,
                                                active_pool_box, active_div_x);
                if (did_pivot) {
                    stationary_scene_ = {};
                }
                need_strong_pivot = false;
            }

            // 按下抛竿前微转复核走 SDF 严格预筛；瞄准中途 live_detect / local_detect_fn / auth_release
            // 仅校验池界归属防跨池误抛，并对贴壁/贴隔堤目标沿水体 SDF 正梯度内缩 <=18px，绝不拖上池沿变红。
            auto detect_with_gate = [&](const ImageView& live_fv, bool strict_precast_bounds) -> std::vector<FishShadow> {
                if (turbo) {
                    InlandPondFishDetectOptions dopts{};
                    dopts.use_onnx = cfg_.use_onnx;
                    dopts.target_quality = cfg_.target_quality;
                    dopts.conf_fish = strict_precast_bounds ? 0.24 : 0.21;
                    dopts.conf_gold = strict_precast_bounds ? 0.25 : 0.22;
                    dopts.min_y_720 = strict_precast_bounds ? 65.0 : 50.0;
                    dopts.max_y_720 = 470.0;
                    const auto hits = detect_six_pond_fish_shadows(live_fv, active_scene.water, dopts);
                    const double lsx = frame_scale_to_720_x(live_fv);
                    const double lsy = frame_scale_to_720_y(live_fv);
                    const double inv_lsx = (lsx > 1e-6) ? (1.0 / lsx) : 1.0;
                    const double inv_lsy = (lsy > 1e-6) ? (1.0 / lsy) : 1.0;
                    std::vector<FishShadow> out_hits;
                    out_hits.reserve(hits.size());
                    for (auto f : hits) {
                        const double fx = static_cast<double>(f.cx) * lsx;
                        const double fy = static_cast<double>(f.cy) * lsy;
                        const bool ok_gate =
                            strict_precast_bounds
                                ? fish_in_active_pond(pond_id, fx, fy, &active_sdf, active_div_x, f.score)
                                : fish_belongs_to_pond_biased(pond_id, fx, fy);
                        if (ok_gate && matches_target_quality(f, cfg_.target_quality)) {
                            if (!strict_precast_bounds && active_sdf.valid()) {
                                const auto [nx720, ny720] = active_sdf.nudge_point_inward_720(fx, fy, 22.0, 14.0);
                                f.cx = static_cast<int>(std::lround(nx720 * inv_lsx));
                                f.cy = static_cast<int>(std::lround(ny720 * inv_lsy));
                            }
                            out_hits.push_back(f);
                        }
                    }
                    return out_hits;
                }
                const Image live_720 = normalize_frame_to_720(live_fv);
                const auto ls = scan_pond_targets(pond_id, live_fv, live_720.view(), &active_scene, nullptr, false);
                return ls.targets;
            };
            auto live_detect = [&](const ImageView& live_fv) -> std::vector<FishShadow> {
                return detect_with_gate(live_fv, /*strict_precast_bounds=*/false);
            };

            Point eff_target_pt = target_pt;
            // 常规高置信目标（>=0.55 且非失败强重试）免去微转后冗余全图抓帧+YOLO（ppost 均耗 ~70ms），
            // 直接交由 aim 首帧 live_detect/local_detect_fn 实时锁定（first_snap_pred_max=120px 完全覆盖微转位移）。
            const bool need_post_pivot_recheck = did_pivot && (!turbo || was_strong_pivot || target.score < 0.55);
            if (need_post_pivot_recheck) {
                const auto ppost = internal::capture_six_frame(ctx_, true);
                if (ppost.stopped) return LoopExit::Stopped;
                if (ppost.ok) {
                    auto post_hits = detect_with_gate(ppost.raw.view(), /*strict_precast_bounds=*/true);
                    if (post_hits.empty()) {
                        active_scene = nav_.segment_water(ppost.raw.view());
                        active_sdf = compute_water_sdf_small(active_scene.water.mask_small.view());
                        if (route_.current_station().is_double() && station_yaw_bias_deg_ <= 5.0 && active_sdf.valid()) {
                            active_div_x = active_sdf.find_double_divider_x_720();
                        }
                        if (active_sdf.valid()) {
                            active_pool_box = active_sdf.compute_pool_water_box_720(
                                target_side_for_pond(pond_id).value_or(0), station_yaw_bias_deg_, active_div_x);
                        }
                        post_hits = detect_with_gate(ppost.raw.view(), /*strict_precast_bounds=*/true);
                    }
                    if (post_hits.empty()) {
                        nav_.log_debug("turbo_post_pivot_fish_vanished pond=" + std::string(pond_id));
                        continue;
                    }
                    std::stable_partition(post_hits.begin(), post_hits.end(),
                                          [](const FishShadow& f) { return f.score >= 0.50; });
                    const bool has_high = post_hits.front().score >= 0.50;
                    const FishShadow* best_post = &post_hits.front();
                    double best_d = 1e18;
                    for (const auto& fh : post_hits) {
                        if (has_high && fh.score < 0.50) break;
                        const double d = std::hypot(static_cast<double>(fh.cx - target_pt.x),
                                                    static_cast<double>(fh.cy - target_pt.y));
                        if (d < best_d) {
                            best_d = d;
                            best_post = &fh;
                        }
                    }
                    target = *best_post;
                    eff_target_pt = Point{target.cx, target.cy};
                    confirm_raw_for_scale = ppost.raw;
                }
            }
            auto auth_release = [&](const ImageView& auth_fv, Point bobber_pt) -> bool {
                const double bx = static_cast<double>(bobber_pt.x) * frame_scale_to_720_x(auth_fv);
                const double by = static_cast<double>(bobber_pt.y) * frame_scale_to_720_y(auth_fv);
                if (fish_belongs_to_pond_biased(pond_id, bx, by)) {
                    return true;
                }
                // 进瞄缩镜约 ~15% 会把贴近中隔堤的已锁定真鱼（如 v3_r4 t=281s B3 solid 100% dist=7px）略推过巡逻坐标系 x=600 线，
                // 给予 ±35px 缩镜松手裕量防误撤满置信命中，同时仍严阻跨池误抛。
                const auto pside = target_side_for_pond(pond_id);
                if (pside.has_value() && *pside < 0 && station_yaw_bias_deg_ <= 5.0) {
                    return (by > 80.0 && by < 455.0 && bx > 140.0 && bx < 635.0);
                }
                if (pside.has_value() && *pside > 0 && station_yaw_bias_deg_ <= 5.0) {
                    return (by > 105.0 && by < 455.0 && bx > 565.0 && bx < 1140.0);
                }
                return false;
            };

            // 局部检鱼使用真实水体掩膜；cancel_cast 使用基于实时拓扑桥接窄隔堤的防落水干撤掩膜（零硬编码像素框）。
            LocalFishDetectFn local_detect_fn{};
            const ImageView raw_water_mask_small =
                !active_scene.water.mask_small.empty() ? active_scene.water.mask_small.view() : ImageView{};
            const Image cancel_mask_small =
                !raw_water_mask_small.empty()
                    ? build_six_pond_cancel_mask_small(
                          raw_water_mask_small, target_side_for_pond(pond_id).value_or(0), station_yaw_bias_deg_)
                    : Image{};
            const ImageView aim_cancel_mask_view =
                !cancel_mask_small.empty() ? cancel_mask_small.view() : raw_water_mask_small;
            if (turbo && cfg_.use_onnx && ai_.fish_det != nullptr && ai_.fish_det->ready() && !raw_water_mask_small.empty()) {
                const CoordMapper mapper_copy = *ctx_.mapper;
                Image water_copy = Image::from_view(raw_water_mask_small);
                const SixPondWaterSdf sdf_copy = active_sdf;
                const FishDetectorOnnx* fish_det_ptr = ai_.fish_det;
                const std::string quality_copy = cfg_.target_quality;
                local_detect_fn = [this, pond_id, mapper_copy, water_copy = std::move(water_copy),
                                   sdf_copy, fish_det_ptr, quality_copy](
                                      const ImageView& fv, const Rect& roi) -> std::vector<FishShadow> {
                    const Rect clamped = roi.clamped(fv.width(), fv.height());
                    if (clamped.w < 32 || clamped.h < 32) return {};
                    FishRoiPreprocessOptions roi_opts{};
                    roi_opts.suppress_non_water = true;
                    roi_opts.mask_dilate_small_px = 2;
                    roi_opts.suppress_blend = 0.72;
                    roi_opts.max_scale_720 = 0.60;
                    const auto boxes = fish_det_ptr->detect_in_roi(
                        fv, clamped, /*conf_fish=*/0.21, /*conf_gold=*/0.22, /*nms_iou=*/0.45,
                        water_copy.view(), {}, roi_opts);
                    auto hits = filter_six_pond_onnx_fish_boxes(
                        fv, mapper_copy, boxes, water_copy.view(), quality_copy, 50.0, 470.0, 24.0);
                    const double lsx = frame_scale_to_720_x(fv);
                    const double lsy = frame_scale_to_720_y(fv);
                    const double inv_lsx = (lsx > 1e-6) ? (1.0 / lsx) : 1.0;
                    const double inv_lsy = (lsy > 1e-6) ? (1.0 / lsy) : 1.0;
                    std::vector<FishShadow> out_hits;
                    out_hits.reserve(hits.size());
                    for (auto f : hits) {
                        const double fx = static_cast<double>(f.cx) * lsx;
                        const double fy = static_cast<double>(f.cy) * lsy;
                        if (fish_belongs_to_pond_biased(pond_id, fx, fy)) {
                            if (sdf_copy.valid()) {
                                const auto [nx720, ny720] = sdf_copy.nudge_point_inward_720(fx, fy, 22.0, 14.0);
                                f.cx = static_cast<int>(std::lround(nx720 * inv_lsx));
                                f.cy = static_cast<int>(std::lround(ny720 * inv_lsy));
                            }
                            out_hits.push_back(f);
                        }
                    }
                    return out_hits;
                };
            }

            const int casts_before = out_.casts_attempted;
            const int catches_before = out_.total_catches;
            Point aim_target_pt = eff_target_pt;
            if (turbo && turbo_scope.has_value()) {
                const auto pside = target_side_for_pond(pond_id);
                // 保持实证最稳首跳阻尼（0.82/0.84）与分侧冷启增益（Right=0.75 / Single=1.00 / Left=0.85）；
                // Stage A9b 证伪 0.63/0.85 增益、Stage A9f 证伪 0.90/0.88 首跳（均增红球/v2 退化），均已回退。
                turbo_hot.first_jump_frac_override =
                    (pside.has_value() && *pside == 1)
                        ? ((station_yaw_bias_deg_ > 5.0) ? 0.84 : 0.82)
                        : ((pside.has_value() && *pside == 0) ? 0.84 : 0.82);
                turbo_hot.cold_gain_prior_cap =
                    (pside.has_value() && *pside == 1)
                        ? 0.75
                        : ((pside.has_value() && *pside == 0) ? 1.00 : 0.85);
                // 仅对抬高左池（A3/B3）贴南混凝土壁鱼（y>=310 且 sdf<28px）收紧实线放竿容差至 26/14/30/32px，
                // 杜绝其余开阔池鱼（v3_r3 A1/A2/B2）误入紧致门控触发 v_pass=10..15 慢尾巴（-4.5s/5m）。
                const double sx_eff = frame_scale_to_720_x(confirm_raw_for_scale.view());
                const double sy_eff = frame_scale_to_720_y(confirm_raw_for_scale.view());
                const double eff_tx_720 = static_cast<double>(eff_target_pt.x) * sx_eff;
                const double eff_ty_720 = static_cast<double>(eff_target_pt.y) * sy_eff;
                if (active_sdf.valid()) {
                    const auto [nx720, ny720] = active_sdf.nudge_point_inward_720(eff_tx_720, eff_ty_720, 22.0, 14.0);
                    if (sx_eff > 1e-6 && sy_eff > 1e-6) {
                        aim_target_pt = Point{static_cast<int>(std::lround(nx720 / sx_eff)),
                                              static_cast<int>(std::lround(ny720 / sy_eff))};
                    }
                }
                const bool near_elevated_south_wall =
                    pside.has_value() && (*pside == -1) && (eff_ty_720 >= 310.0) &&
                    active_sdf.valid() && (active_sdf.dist_720(eff_tx_720, eff_ty_720) < 28.0);
                if (near_elevated_south_wall) {
                    turbo_hot.solid_zero_nudge_max_dist_720 = 26.0;
                    turbo_hot.solid_zero_nudge_max_dy_720 = 14.0;
                    turbo_hot.solid_one_nudge_max_dist_720 = 30.0;
                    turbo_hot.solid_wide_max_dist_720 = 32.0;
                } else {
                    turbo_hot.solid_zero_nudge_max_dist_720 = 46.0;
                    turbo_hot.solid_zero_nudge_max_dy_720 = 24.0;
                    turbo_hot.solid_one_nudge_max_dist_720 = 58.0;
                    turbo_hot.solid_wide_max_dist_720 = 62.0;
                }
                (void)turbo_scope->update(&turbo_hot);
                // 方案 A Stage A1：仅在未执行微转且刚急停时保留 220ms 刹停稳态窗（叠加出圈自然 330ms 共 550ms），
                // 去除原先 420ms 冗余盲等，每站首竿实省 ~180–200ms。
                if (!did_pivot && out_.casts_attempted == start_casts && station_yaw_bias_deg_ < 5.0) {
                    const double since_arr_s = ctx_.clock->now_s() - station_arrival_s_;
                    if (since_arr_s >= 0.0 && since_arr_s < 0.220) {
                        (void)internal::sleep_checked(ctx_, 0.220 - since_arr_s, deadline_s_);
                    }
                }
            }
            const double aim_window_s = turbo ? 1.88 : resolve_aim_window_default_s(eff_strat);
            // 方案 A Stage A1：停用脆性 SixPondFlickCastV2（同条件 A/B 输 60/h、6 取消、2.44s 干撤），
            // 六池统一由 V040Adaptive + 作用域 turbo_hot 驱动，保留 run_six_pond_flick_cast_v2 仅作备用。
            constexpr bool use_six_pond_flick_v2 = false;
            const AimCastOutcome aim = [&]() {
                if constexpr (use_six_pond_flick_v2) {
                    const auto flick_pside = target_side_for_pond(pond_id);
                    const bool flick_near_south_wall =
                        turbo && flick_pside.has_value() && (*flick_pside == -1) &&
                        (static_cast<double>(eff_target_pt.y) * frame_scale_to_720_y(confirm_raw_for_scale.view()) >= 310.0) &&
                        active_sdf.valid() &&
                        (active_sdf.dist_720(
                             static_cast<double>(eff_target_pt.x) * frame_scale_to_720_x(confirm_raw_for_scale.view()),
                             static_cast<double>(eff_target_pt.y) * frame_scale_to_720_y(confirm_raw_for_scale.view())) < 28.0);
                    return run_six_pond_flick_cast_v2(
                        pond_id, aim_target_pt, /*timeout_s=*/1.65, aim_cancel_mask_view,
                        live_detect, local_detect_fn, auth_release, feet_pt,
                        resolve_six_pond_flick_scene(flick_pside, station_yaw_bias_deg_),
                        flick_near_south_wall);
                }
                return aim_and_cast_reticle_guarded(
                    ctx_, aim_target_pt, /*fallback_hold_s=*/turbo ? 0.14 : 0.35,
                    aim_window_s,
                    /*strict_hit=*/true, /*cancel_down=*/true, OceanSide::None,
                    /*guard_competitor=*/false, aim_cancel_mask_view, live_detect, std::nullopt,
                    eff_strat, local_detect_fn, auth_release, cfg_.use_onnx, feet_pt);
            }();

            if (aim.status == AimCastStatus::Stopped || ctx_.should_stop()) {
                return LoopExit::Stopped;
            }
            if (aim.status == AimCastStatus::StaminaExhausted) {
                const services::AimStaminaAbortRecord aim_abort = services::last_aim_stamina_abort_record();
                services::clear_last_aim_stamina_abort_record();
                const services::EatTriggerSource trigger_src =
                    aim_abort.valid() ? aim_abort.trigger : services::EatTriggerSource::AimLowStaminaToast;
                if (!services::is_authoritative_stamina_empty_trigger(trigger_src) &&
                    (ctx_.clock->now_s() - last_ate_ok_s_) < 3.5) {
                    // 刚补食成功 <3.5s 内体力恢复动画尚在回涨，一次等足回涨窗口避免二次重按撤竿（R39 / R1 77.3s）。
                    const double rem_settle = std::clamp(2.05 - (ctx_.clock->now_s() - last_ate_ok_s_), 0.45, 1.35);
                    (void)internal::sleep_checked(ctx_, rem_settle, deadline_s_);
                    continue;
                }
                if (!cfg_.auto_eat) {
                    finish_fatal("OUT_OF_STAMINA", "瞄准期间体力耗尽且未开启自动进食");
                    return LoopExit::Fatal;
                }
                services::ScopedEatTriggerSource trigger_scope(trigger_src);
                bool pre_blocked = false;
                AutoEatConfig ecfg{};
                ecfg.defer_when_slot_hidden = false;
                ecfg.auto_refill_food_bag = cfg_.auto_refill_food_bag;
                const auto er = fishing_core::run_safe_eat_with_rod_retry(
                    ctx_, ecfg, /*force_attempt=*/true, out_.eat_attempts, pre_blocked);
                if (er.outcome == EatOutcome::AteRestored || er.outcome == EatOutcome::OvereatDismissed) {
                    last_ate_ok_s_ = ctx_.clock->now_s();
                    station_pivoted_ = false;
                    last_cast_pond_.clear();
                    (void)internal::sleep_checked(ctx_, 0.45, deadline_s_);
                }
                if (er.outcome == EatOutcome::NoFoodConfigured || er.outcome == EatOutcome::CircuitBroken) {
                    finish_fatal("OUT_OF_STAMINA", er.message.empty() ? "补食失败，停止六池钓鱼" : er.message);
                    return LoopExit::Fatal;
                }
                continue;
            }
            if (aim.status == AimCastStatus::CaptureFailed) {
                last_lost_reason_ = "瞄准期间截帧失败";
                return LoopExit::Lost;
            }

            // 高延迟抖动（r14_video 00:21.000 L53 @ 99ms）下抬手接口偶发返回失败并走 release_all 兜底，但画面中浮漂实际已精准落水切入持竿等待 HUD；
            // 对非红球、非顶边的 Cancelled 补 2 帧非空闲 HUD 复核（正常命中与红球拒抛 0ms 额外开销），若已落水直接衔接等咬收线，避免盲重按撤竿惊鱼并白丢 3.9s。
            bool recovered_touch_up_cast = false;
            if (turbo && !aim.cast_released && aim.status == AimCastStatus::Cancelled &&
                !aim.invalid_knob_early_abort && !aim.clamped &&
                ctx_.hud_probe != nullptr && ctx_.mapper != nullptr) {
                int non_idle_hits = 0;
                for (int probe = 0; probe < 2; ++probe) {
                    if (!internal::sleep_checked(ctx_, 0.055, deadline_s_)) break;
                    const auto pchk = internal::capture_six_frame(ctx_, true);
                    if (!pchk.ok) break;
                    if (ctx_.hud_probe->is_idle_hud(pchk.raw.view(), *ctx_.mapper)) {
                        break;
                    }
                    if (probe == 1 && nav_.segment_water(pchk.raw.view()).water_px < 60000) {
                        break;
                    }
                    ++non_idle_hits;
                }
                if (non_idle_hits >= 2) {
                    recovered_touch_up_cast = true;
                    nav_.log_debug("turbo_recover_touch_up_already_cast pond=" + std::string(pond_id));
                }
            }

            if ((aim.cast_released && aim.hit_fish) || recovered_touch_up_cast) {
                ++out_.casts_attempted;
                funnel_.record_cast();
                const bool single_normal =
                    cfg_.fast_aim && cfg_.target_quality == "all" &&
                    visible_count == 1 && !target.is_gold;
                const double eff_bite = turbo
                                            ? (target.is_gold ? std::min(cfg_.bite_timeout_s, 16.0)
                                                              : std::min(cfg_.bite_timeout_s, 11.5))
                                            : (single_normal ? std::min(cfg_.bite_timeout_s, 14.0) : cfg_.bite_timeout_s);
                const PatrolFishingConfig core_cfg = make_core_fishing_config(cfg_, eff_bite);

                // 先回收异步已完成结算，再将主线程新增的 casts/eats 同步进稳定地址成员 sub_out_，
                // 零 UAF 安全启用 async_catch_settler (<1ms 放行下一竿)。
                sync_async_settlement(/*drain_all=*/false);
                sub_out_.casts_attempted = out_.casts_attempted;
                sub_out_.eat_attempts = out_.eat_attempts;
                pstats_.escaped = sub_out_.escaped;
                pstats_.bite_timeouts = sub_out_.bite_timeouts;
                pstats_.reel_timeouts = sub_out_.reel_timeouts;

                // 保持 a9a 基线 7.80s 静默窗（严守单变量棘轮，不在未晋升轮上叠补丁；a9c 验证 8.50s 零静默空竿，待后续单测）。
                const double post_wait_s = turbo ? 0.015 : 0.45;
                const double knock_silence_s = turbo ? 7.80 : 0.0;
                const Point eff_bobber = recovered_touch_up_cast ? target_pt : aim.final_bobber;
                // 保持 last_pivot_ang_ 为真实身体朝向不被浮漂偏移污染，仅同步显式池侧状态与目标横向位置。
                station_pivoted_ = true;
                last_cast_pond_ = std::string(pond_id);
                phys_state_.last_target_x_720 =
                    static_cast<double>(target.cx) * frame_scale_to_720_x(confirm_raw_for_scale.view());
                if (const auto cside = target_side_for_pond(pond_id); cside.has_value()) {
                    if (*cside < 0) {
                        phys_state_.pond_side = SixPondPondSideState::LeftPool;
                    } else if (*cside > 0) {
                        phys_state_.pond_side = (station_yaw_bias_deg_ > 5.0)
                                                    ? SixPondPondSideState::RightPool37
                                                    : SixPondPondSideState::RightPool;
                    } else {
                        phys_state_.pond_side = SixPondPondSideState::SinglePool;
                    }
                }
                std::function<bool(const ImageView&)> passive_visit_poll;
                if (cfg_.auto_accept_visit && has_visit_whitelist(cfg_.visit_whitelist)) {
                    passive_visit_poll = [this](const ImageView& fv) {
                        const auto vst = detail::handle_pond_visit_request(
                            ctx_, fv, popup_state_.visit_request,
                            cfg_.auto_accept_visit, cfg_.visit_whitelist,
                            [this]() { stick_.release_all(TouchReleaseReason::Interact); });
                        return vst == detail::PondVisitRequestStatus::Clicked ||
                               vst == detail::PondVisitRequestStatus::Stopped;
                    };
                }
                const double reel_t0_s = ctx_.clock->now_s();
                const auto reel_outcome = fishing_core::run_one_bite_and_reel(
                    ctx_, core_cfg, illum_cache_, sub_out_, last_call_check_s_,
                    nullptr, deadline_s_, eff_bobber, &pstats_, target.is_gold,
                    /*strict_pond_result=*/true, /*already_bitten=*/false,
                    /*allow_visual_toast_fallback=*/true, post_wait_s,
                    cfg_.fast_bite, ImageView{}, std::move(passive_visit_poll), knock_silence_s, &net_guard_);
                const double reel_elapsed_s = std::max(0.0, ctx_.clock->now_s() - reel_t0_s);

                // 回收本竿立即计数（异步 OCR 名称/新图鉴将在下一竿或结束前于主线程 poll/drain 安全合入）
                out_.eat_attempts = sub_out_.eat_attempts;
                sync_async_settlement(/*drain_all=*/false);

                meter_.record_cast_result(pond_id,
                                          std::max(0, out_.casts_attempted - casts_before),
                                          std::max(0, out_.total_catches - catches_before),
                                          ctx_.clock->now_s());
                emit_six_trace("[SIX][CAST] pond=" + std::string(pond_id) +
                               " tgt=(" + std::to_string(static_cast<int>(std::lround(target.cx * frame_scale_to_720_x(confirm_raw_for_scale.view())))) +
                               "," + std::to_string(static_cast<int>(std::lround(target.cy * frame_scale_to_720_y(confirm_raw_for_scale.view())))) +
                               "," + format_fixed(target.score, 2) + (target.is_gold ? "G" : "") + ")" +
                               " vis=" + std::to_string(visible_count) +
                               " bias=" + format_fixed(station_yaw_bias_deg_, 0) + "°" +
                               " aim=" + std::string(aim_status_to_tag(aim.status)) +
                               " reel=" + std::string(reel_outcome_to_tag(reel_outcome)));

                if (reel_outcome == fishing_core::CastReelOutcome::Stopped || ctx_.should_stop()) {
                    if (sub_out_.interrupt_reason == "network_fatal") {
                        finish_fatal(sub_out_.error_code.empty() ? "NETWORK_DISCONNECTED" : sub_out_.error_code,
                                     sub_out_.message.empty() ? "收线期间检测到致命断线弹窗，已安全停止" : sub_out_.message);
                        return LoopExit::Fatal;
                    }
                    return LoopExit::Stopped;
                }
                if (reel_outcome == fishing_core::CastReelOutcome::StaminaExhausted) {
                    finish_fatal("OUT_OF_STAMINA", "收线阶段体力耗尽且无法补食");
                    return LoopExit::Fatal;
                }
                if (reel_outcome == fishing_core::CastReelOutcome::CaptureFailed) {
                    last_lost_reason_ = "等咬/收线阶段截帧失败";
                    return LoopExit::Lost;
                }
                if (reel_outcome == fishing_core::CastReelOutcome::Caught) {
                    const double caught_x_720 =
                        static_cast<double>(target.cx) * frame_scale_to_720_x(confirm_raw_for_scale.view());
                    const double caught_y_720 =
                        static_cast<double>(target.cy) * frame_scale_to_720_y(confirm_raw_for_scale.view());
                    const auto [cu, cv] = active_pool_box.to_uv(caught_x_720, caught_y_720);
                    clear_skip_zone_near(pond_id, cu, cv);
                    last_catch_visible_count_ = visible_count;
                    failures = 0;
                    need_strong_pivot = false;
                    last_failed_tgt_720.reset();
                    same_tgt_fail_streak = 0;
                    same_tgt_saw_invalid = false;
                    funnel_.record_catch();
                    if (!cfg_.route_only && cfg_.no_catch_notify) {
                        no_catch_alert_.on_catch(ctx_, ctx_.clock->now_s());
                    }
                    if (cfg_.auto_claim_footprints) {
                        bool triggered = false;
                        if (!fishing_core::claim_footprints_after_catch(
                                ctx_, fp_state_, out_.footprints_claimed, &triggered)) {
                            finish_fatal("FOOTPRINTS_EXIT_FAILED", "顺手领取络米足迹后未能确认返回主世界");
                            return LoopExit::Fatal;
                        }
                    }
                    if (route_.reached_catch_limit(out_.total_catches)) {
                        log_pond_leave("catch_limit", "完成（已达总钓获上限）");
                        finish_completed("已达总钓获上限");
                        return LoopExit::Completed;
                    }
                    if (const auto lim = route_.limit_reason(out_.total_catches); lim.has_value()) {
                        log_pond_leave(*lim == "side" ? "side_limit" : "pond_limit",
                                       *lim == "side"
                                           ? ("结束（达同侧 " + std::to_string(route_.max_catches_per_side()) + " 条上限）")
                                           : ("结束（达单池 " + std::to_string(route_.max_catches_per_pond()) + " 条上限）"));
                        return LoopExit::Completed;
                    }
                } else {
                    ++failures;
                    const double miss_x_720 =
                        static_cast<double>(target.cx) * frame_scale_to_720_x(confirm_raw_for_scale.view());
                    const double miss_y_720 =
                        static_cast<double>(target.cy) * frame_scale_to_720_y(confirm_raw_for_scale.view());
                    const bool same_as_prev =
                        last_failed_tgt_720.has_value() &&
                        std::hypot(miss_x_720 - last_failed_tgt_720->first,
                                   miss_y_720 - last_failed_tgt_720->second) <= 95.0;
                    same_tgt_fail_streak = same_as_prev ? (same_tgt_fail_streak + 1) : 1;
                    last_failed_tgt_720 = std::make_pair(miss_x_720, miss_y_720);
                    // 落水 <3.5s 即回空闲（典型撞混凝土池壁瞬间取消）立刻按 wall_trap 写入 65s 跨圈跳过区；
                    // 正常入水等咬未碰钩（>=3.5s）保留 1 次重扫补抛，连续 2 次失败再入跳过区。
                    const bool instant_wall_bounce =
                        turbo && (reel_outcome == fishing_core::CastReelOutcome::Miss) && (reel_elapsed_s < 3.5);
                    if (!turbo || instant_wall_bounce ||
                        reel_outcome != fishing_core::CastReelOutcome::Miss || same_tgt_fail_streak >= 2) {
                        const auto [mu, mv] = active_pool_box.to_uv(miss_x_720, miss_y_720);
                        upsert_skip_zone(pond_id, mu, mv, ctx_.clock->now_s(), turbo, instant_wall_bounce);
                        last_failed_tgt_720.reset();
                        same_tgt_fail_streak = 0;
                    }
                }
            } else {
                const double fail_x_720 =
                    static_cast<double>(target.cx) * frame_scale_to_720_x(confirm_raw_for_scale.view());
                const double fail_y_720 =
                    static_cast<double>(target.cy) * frame_scale_to_720_y(confirm_raw_for_scale.view());
                // 特调策略：若右侧 2 号池未预偏镜时命中 clamped，直接顺时针预转 +37° 重试，不把该鱼打入跳过区。
                if (turbo && aim.clamped && station_yaw_bias_deg_ < 5.0 &&
                    target_side_for_pond(pond_id) == std::optional<int>(1)) {
                    constexpr double kRightPoolYawBiasDeg = 37.0;
                    if (nav_.burst_yaw(kRightPoolYawBiasDeg * nav_.ppd(), /*resume_move=*/false)) {
                        station_yaw_bias_deg_ = kRightPoolYawBiasDeg;
                        last_pivot_ang_ -= kRightPoolYawBiasDeg * (kPi / 180.0);
                        station_pivoted_ = false;
                        phys_state_.pond_side = SixPondPondSideState::Center;
                        stationary_scene_ = {};
                        nav_.log_debug("turbo_clamp_recover_yaw +" + format_fixed(kRightPoolYawBiasDeg, 0) + "°");
                        (void)internal::sleep_checked(ctx_, 0.065, deadline_s_);
                        continue;
                    }
                }
                const bool same_as_prev_fail =
                    last_failed_tgt_720.has_value() &&
                    std::hypot(fail_x_720 - last_failed_tgt_720->first,
                               fail_y_720 - last_failed_tgt_720->second) <= 95.0;
                same_tgt_fail_streak = same_as_prev_fail ? (same_tgt_fail_streak + 1) : 1;
                same_tgt_saw_invalid =
                    (same_as_prev_fail && same_tgt_saw_invalid) || aim.invalid_knob_early_abort;
                last_failed_tgt_720 = std::make_pair(fail_x_720, fail_y_720);
                // 基于水体 SDF 边距统一判边缘死角：距岸壁 <28px 且首败撞红球/顶边直接入 65s->150s->240s 跨圈跳过区，
                // 开阔池心鱼保留 1 次朝水心轻转重试机会。
                const bool edge_wall_trap =
                    turbo && active_sdf.valid() &&
                    (active_sdf.dist_720(fail_x_720, fail_y_720) < 28.0) &&
                    (aim.invalid_knob_early_abort || aim.clamped);
                const bool banish_to_skip = !turbo || edge_wall_trap || (same_tgt_fail_streak >= 2);
                emit_six_trace("[SIX][CAST] pond=" + std::string(pond_id) +
                               " tgt=(" + std::to_string(static_cast<int>(std::lround(fail_x_720))) +
                               "," + std::to_string(static_cast<int>(std::lround(fail_y_720))) +
                               "," + format_fixed(target.score, 2) + (target.is_gold ? "G" : "") + ")" +
                               " vis=" + std::to_string(visible_count) +
                               " bias=" + format_fixed(station_yaw_bias_deg_, 0) + "°" +
                               " aim=" + std::string(aim_status_to_tag(aim.status)) +
                               " hit=" + std::to_string(aim.hit_fish ? 1 : 0) +
                               " rel=" + std::to_string(aim.cast_released ? 1 : 0) +
                               " clamp=" + std::to_string(aim.clamped ? 1 : 0) +
                               " inv=" + std::to_string(aim.invalid_knob_early_abort ? 1 : 0) +
                               (banish_to_skip ? " -> skip_zone" : " -> retry_water_center"));
                if (turbo) {
                    need_strong_pivot = true;
                }
                ++failures;
                if (banish_to_skip) {
                    const auto [fu, fv] = active_pool_box.to_uv(fail_x_720, fail_y_720);
                    upsert_skip_zone(pond_id, fu, fv, ctx_.clock->now_s(), turbo, edge_wall_trap);
                    last_failed_tgt_720.reset();
                    same_tgt_fail_streak = 0;
                    same_tgt_saw_invalid = false;
                }
                (void)internal::sleep_checked(ctx_, turbo ? 0.06 : 0.16, deadline_s_);
            }
        }
        return ctx_.should_stop() ? LoopExit::Stopped : LoopExit::Completed;
    }

    LoopExit run_patrol_loop() {
        double cur_yaw_deg = 0.0;
        if (has_initial_landing_) {
            cur_yaw_deg = initial_landing_.yaw_deg;
            has_initial_landing_ = false;
        } else {
            const auto stand = nav_.stand_at_station(route_.current_station(), route_.leg(), /*trusted_leg=*/false);
            if (!stand.ok()) {
                if (ctx_.should_stop()) return LoopExit::Stopped;
                last_lost_reason_ = stand.error;
                return LoopExit::Lost;
            }
            cur_yaw_deg = stand.value.yaw_deg;
        }
        bool has_prev_leg = false;
        double prev_leg_s = 0.0;
        bool prev_leg_moving = false;
        bool rolling_from_prev_empty = false;
        int consecutive_rolling_skips = 0;

        while (!ctx_.should_stop() && ctx_.clock->now_s() < deadline_s_) {
            maybe_report_efficiency(/*is_final=*/false);
            if (route_.reached_lap_limit()) {
                finish_completed("已完成 " + std::to_string(cfg_.effective_laps()) + " 圈顺时针巡回");
                return LoopExit::Completed;
            }
            if (route_.reached_catch_limit(out_.total_catches)) {
                finish_completed("已达总钓获上限");
                return LoopExit::Completed;
            }

            station_yaw_bias_deg_ = 0.0;
            station_pivoted_ = false;
            last_cast_pond_.clear();
            const auto& station = route_.current_station();
            phys_state_.row_side = row_side_for_station(station);
            phys_state_.leg_kind = SixPondLegKind::AtStation;
            phys_state_.pond_side = SixPondPondSideState::Center;
            phys_state_.last_target_x_720 = 640.0;
            station_arrival_s_ = has_prev_leg ? ctx_.clock->now_s() : -1e9;
            station_reuse_scene_ = {};
            dual_scan_cache_ = {};
            if (rolling_from_prev_empty) {
                // 上一站已在到站双帧确认空池并保持满速疾跑滚转过站，直接记 0ms 离池并衔接下一段并发转跑。
                for (int pi = 0; pi < station.pond_count; ++pi) {
                    const std::string_view p = station.ponds[static_cast<std::size_t>(pi)];
                    emit_six_trace("[SIX][LEAVE] st=" + std::string(station.name) +
                                   " pond=" + std::string(p) +
                                   " reason=empty catches=0 casts=0 fails=0 scans=2 max_raw=0 max_vis=0 ms=0");
                }
                detail::emit_info(ctx_, "已到 " + std::string(station.name) + "，双帧确认空池不停步满速滚转过站（换位 " +
                                            format_fixed(prev_leg_s, 2) + "s，yaw=" + format_fixed(cur_yaw_deg, 1) + "°）");
            } else {
                std::string ponds_label(station.ponds[0]);
                if (station.pond_count == 2) {
                    ponds_label += "/" + std::string(station.ponds[1]);
                }
                std::string arrive_msg =
                    "已到 " + std::string(station.name) + "，面朝" + std::string(station.heading_zh) +
                    "（待检 " + ponds_label + "｜";
                if (has_prev_leg) {
                    arrive_msg += "换位 " + format_fixed(prev_leg_s, 2) + "s/" +
                                  (prev_leg_moving ? "并发转跑" : "常规转跑") + "，yaw=" +
                                  format_fixed(cur_yaw_deg, 1) + "°）";
                } else {
                    arrive_msg += "起始就位，yaw=" + format_fixed(cur_yaw_deg, 1) + "°）";
                }
                arrive_msg += cfg_.route_only ? "（寻路确认）" : "，开始检查池中鱼影";
                detail::emit_info(ctx_, arrive_msg);

                if (cfg_.route_only) {
                    if (!internal::sleep_checked(ctx_, 0.60, deadline_s_)) {
                        return LoopExit::Stopped;
                    }
                } else {
                    for (int pi = 0; pi < station.pond_count; ++pi) {
                        const std::string_view pond = station.ponds[static_cast<std::size_t>(pi)];
                        // 恢复重入时跳过本段已钓完的 3 号池
                        if (route_.active_visit_leg() == route_.leg() &&
                            !route_.active_pond().empty() &&
                            pi == 0 && station.pond_count == 2 &&
                            route_.active_pond() == station.ponds[1]) {
                            detail::emit_info(ctx_, "恢复重入：" + std::string(station.name) +
                                                        " 跳过已完成池 " + std::string(pond) +
                                                        "，续钓 " + std::string(station.ponds[1]));
                            continue;
                        }
                        const LoopExit ve = visit_single_pond(pond);
                        if (ve != LoopExit::Completed) {
                            return ve;
                        }
                        if (out_.completed_target || ctx_.should_stop()) {
                            return out_.completed_target ? LoopExit::Completed : LoopExit::Stopped;
                        }
                        if (route_.limit_reason(out_.total_catches) == std::optional<std::string_view>("side")) {
                            if (pi + 1 < station.pond_count) {
                                detail::emit_info(ctx_, std::string(station.name) + " 同侧累计已满 " +
                                                            std::to_string(route_.max_catches_per_side()) +
                                                            " 条，提前结束余池 " +
                                                            std::string(station.ponds[static_cast<std::size_t>(pi + 1)]));
                            }
                            break;
                        }
                    }
                }
            }

            // 跨站右转至下一个正交网格轴并前进至下一站
            const auto& dest = route_.next_station();
            const double pre_bias = station_yaw_bias_deg_;
            station_yaw_bias_deg_ = 0.0;
            const double open_loop_deg = (pre_bias > 5.0) ? std::max(0.0, 90.0 - pre_bias) : 0.0;
            const bool allow_travel_food =
                !cfg_.route_only && !cfg_.six_pond_turbo_v4 && cfg_.auto_eat && cfg_.travel_food && dest.is_double();
            internal::SixPondNavigator::TransitHookFn hook;
            if (allow_travel_food) {
                hook = [this](const ImageView& raw, const ImageView& norm_720,
                              double elapsed_s, double yaw_deg, double& io_start_s, std::string& fatal_err) {
                    return handle_crossing_travel_food(raw, norm_720, elapsed_s, yaw_deg, io_start_s, fatal_err);
                };
            }
            if (!rolling_from_prev_empty && cfg_.six_pond_turbo_v4 && station.is_double()) {
                // 按显式池侧状态精准决定离站微退避：停在右池（A2/B2）才轻撤避角，停在左池（A3/B3）或居中零后退。
                if (phys_state_.pond_side == SixPondPondSideState::RightPool) {
                    (void)stick_.step_move(kPi, 0.70, 0.07, /*release_after=*/true);
                } else if (phys_state_.pond_side == SixPondPondSideState::RightPool37) {
                    (void)stick_.step_move(0.82 * kPi, 0.70, 0.06, /*release_after=*/true);
                }
            }
            phys_state_.leg_kind = classify_leg_kind(station, dest);
            const bool single_pivoted = !rolling_from_prev_empty && !station.is_double() && station_pivoted_;
            const bool use_moving_turn = cfg_.six_pond_turbo_v4;

            // 到站双帧实时探鱼钩子（零重复分割）：
            // - 双帧均确认全站无鱼且航向/水覆充足时允许不停步满速滚转过站（省急停+复扫+重新加速 ~0.7-0.9s）；
            // - 只要任一池见鱼立即刹停并把当帧与检鱼结果直接缓存给 visit_single_pond（0ms 复用，彻底消除 480ms 急停硬直等待）。
            internal::SixPondNavigator::ArrivalProbeFn arrival_probe;
            std::vector<FishShadow> latest_arrival_hits;
            bool has_latest_arrival_hits = false;
            if (cfg_.six_pond_turbo_v4 && !cfg_.route_only && cfg_.use_onnx &&
                ai_.fish_det != nullptr && ai_.fish_det->ready()) {
                const bool allow_roll_this_leg = (consecutive_rolling_skips < 3);
                arrival_probe = [this, allow_roll_this_leg, &latest_arrival_hits, &has_latest_arrival_hits](
                                    const ImageView& raw_fv,
                                    const ImageView& /*norm_720*/,
                                    const detail::PondSceneSegment& seg,
                                    const SixPondStation& dest_st,
                                    double yaw_deg,
                                    int /*hit_idx*/) -> internal::SixPondNavigator::ArrivalProbeResult {
                    internal::SixPondNavigator::ArrivalProbeResult pr{};
                    if (raw_fv.empty() || seg.water.mask_small.empty()) {
                        return pr;
                    }
                    InlandPondFishDetectOptions dopts{};
                    dopts.use_onnx = true;
                    dopts.target_quality = cfg_.target_quality;
                    dopts.conf_fish = 0.21;
                    dopts.conf_gold = 0.22;
                    dopts.min_y_720 = 90.0;
                    dopts.max_y_720 = 460.0;
                    auto hits = detect_six_pond_fish_shadows(raw_fv, seg.water, dopts);
                    if (hits.empty()) {
                        const Image adapt = normalize_six_pond_frame_adaptive(raw_fv, seg.water.mask_small.view());
                        if (!adapt.empty()) {
                            hits = detect_six_pond_fish_shadows(adapt.view(), seg.water, dopts);
                        }
                    }
                    latest_arrival_hits = hits;
                    has_latest_arrival_hits = true;

                    const SixPondWaterSdf sdf = compute_water_sdf_small(seg.water.mask_small.view());
                    const std::optional<double> div_x =
                        (dest_st.is_double() && sdf.valid()) ? sdf.find_double_divider_x_720() : std::nullopt;
                    const double sx = frame_scale_to_720_x(raw_fv);
                    const double sy = frame_scale_to_720_y(raw_fv);
                    const double now_s = ctx_.clock->now_s();
                    bool any_fish = false;
                    for (int pi = 0; pi < dest_st.pond_count && !any_fish; ++pi) {
                        const std::string_view pid = dest_st.ponds[static_cast<std::size_t>(pi)];
                        const int pside = target_side_for_pond(pid).value_or(0);
                        const SixPondPoolBox pbox =
                            sdf.valid() ? sdf.compute_pool_water_box_720(pside, 0.0, div_x) : SixPondPoolBox{};
                        for (const auto& f : hits) {
                            const double fx = static_cast<double>(f.cx) * sx;
                            const double fy = static_cast<double>(f.cy) * sy;
                            if (!fish_in_active_pond(pid, fx, fy, &sdf, div_x, f.score)) continue;
                            if (!matches_target_quality(f, cfg_.target_quality)) continue;
                            const auto [u, v] = pbox.to_uv(fx, fy);
                            if (is_in_skip_zone(pid, u, v, now_s)) continue;
                            any_fish = true;
                            break;
                        }
                    }
                    pr.empty_confirmed = !any_fish;
                    if (!any_fish && !dest_st.is_double() && allow_roll_this_leg && std::abs(yaw_deg) <= 3.6) {
                        const auto cov = compute_station_water_fractions(seg.water.mask_small.view(), dest_st);
                        pr.can_roll_passthrough = (cov.left >= 0.72);
                    }
                    return pr;
                };
            }

            const auto adv = nav_.advance_to_station(
                station, dest, route_.leg(), hook, 90.0, open_loop_deg,
                /*turbo_moving_turn=*/use_moving_turn, /*outward_turn_bias=*/single_pivoted,
                arrival_probe, /*rolling_entry=*/rolling_from_prev_empty);
            if (adv.stopped || ctx_.should_stop()) {
                return LoopExit::Stopped;
            }
            if (adv.fatal) {
                finish_fatal("SIX_POND_TRAVEL_FATAL", adv.error);
                return LoopExit::Fatal;
            }
            if (!adv.ok) {
                last_lost_reason_ = adv.error;
                return LoopExit::Lost;
            }
            has_prev_leg = true;
            prev_leg_s = adv.elapsed_s;
            prev_leg_moving = adv.used_moving_turn;
            rolling_from_prev_empty = adv.rolling_empty_passthrough;
            if (rolling_from_prev_empty) {
                ++consecutive_rolling_skips;
                arrival_scan_cache_ = {};
            } else {
                consecutive_rolling_skips = 0;
                if (!adv.arrival_raw.empty() && !adv.arrival_scene.water.mask_small.empty()) {
                    arrival_scan_cache_.leg = route_.leg() + 1;
                    arrival_scan_cache_.ts_s = ctx_.clock->now_s();
                    arrival_scan_cache_.raw = adv.arrival_raw;
                    arrival_scan_cache_.norm_720 = adv.arrival_norm_720;
                    arrival_scan_cache_.scene = adv.arrival_scene;
                    arrival_scan_cache_.has_raw_hits = has_latest_arrival_hits;
                    arrival_scan_cache_.all_raw_hits = std::move(latest_arrival_hits);
                } else {
                    arrival_scan_cache_ = {};
                }
            }
            station_post_unstick_ = (adv.fast_unsticks > 0);
            cur_yaw_deg = adv.landing.yaw_deg;
            (void)route_.advance_leg();
            out_.legs_completed = route_.leg();
            out_.laps_completed = route_.completed_laps();
        }
        return ctx_.should_stop() ? LoopExit::Stopped : LoopExit::Completed;
    }

    void finalize_common_metrics(std::string_view status, std::string_view reason = {}) {
        nav_.stop_moving(TouchReleaseReason::UserStop);
        stick_.release_all(TouchReleaseReason::UserStop);
        sync_async_settlement(/*drain_all=*/true);
        maybe_report_efficiency(/*is_final=*/true);
        if (!cfg_.route_only) {
            funnel_.emit_summary_metric(ctx_, "PetitSixPondFishing");
        }
        if (!out_.harvest_counts.empty()) {
            out_.summary = format_harvest_summary(out_.harvest_counts, out_.total_catches);
        }
        if (metric_guard_.has_value()) {
            metric_guard_->finish(status, reason);
        }
    }

    void finish_completed(std::string msg) {
        out_.ok = true;
        out_.completed_target = true;
        out_.legs_completed = route_.leg();
        out_.laps_completed = route_.completed_laps();
        out_.message = std::move(msg);
        finalize_common_metrics("completed");
    }

    void finish_stopped() {
        out_.ok = false;
        out_.stopped_by_user = true;
        out_.legs_completed = route_.leg();
        out_.laps_completed = route_.completed_laps();
        out_.error_code = "TASK_CANCELLED";
        out_.message = "手动停止";
        finalize_common_metrics("stopped", "user_stop");
    }

    void finish_fatal(std::string code, std::string msg) {
        out_.ok = false;
        out_.legs_completed = route_.leg();
        out_.laps_completed = route_.completed_laps();
        out_.error_code = std::move(code);
        out_.message = std::move(msg);
        finalize_common_metrics("interrupted", out_.error_code);
    }

    TaskContext& ctx_;
    const SixPondFishingConfig& cfg_;
    VirtualJoystick& stick_;
    internal::SixPondNavigator& nav_;
    const internal::SixPondAiModels& ai_;
    SixPondFishingResult& out_;

    double start_s_ = 0.0;
    double deadline_s_ = 0.0;
    int frame_w_ = 0;
    int frame_h_ = 0;
    SixPondEfficiencyMeter meter_;
    SixPondRouteStateMachine route_;
    std::int64_t day_key_ = 0;

    double station_yaw_bias_deg_ = 0.0;
    bool station_pivoted_ = false;
    bool station_post_unstick_ = false;
    double last_cov_right_ = 1.0;
    double station_arrival_s_ = -1e9;
    double last_pivot_ang_ = -kPi * 0.5;
    std::string last_cast_pond_;
    SixPondPhysicalState phys_state_{};
    SixPondFlickGainStore flick_gains_{};
    std::uint64_t flick_frame_seq_ = 0;
    detail::PondSceneSegment station_reuse_scene_{};
    internal::LandingSnapshot initial_landing_{};
    bool has_initial_landing_ = false;

    struct UnbiasedDualScanCache {
        int leg = -1;
        double ts_s = -1e9;
        int both_empty_frames = 0;
        bool right_has_high_conf_fish = false;
        int water_px = 0;
        double cov_left = 0.0;
        double cov_right = 0.0;
        Image raw;
        Image norm_720;
        detail::PondSceneSegment scene{};
        std::vector<FishShadow> all_raw_hits;
    } dual_scan_cache_{};

    struct ArrivalScanCache {
        int leg = -1;
        double ts_s = -1e9;
        bool has_raw_hits = false;
        Image raw;
        Image norm_720;
        detail::PondSceneSegment scene{};
        std::vector<FishShadow> all_raw_hits;
    } arrival_scan_cache_{};

    PatrolFishingResult sub_out_{};
    fishing_core::PatrolSessionStats pstats_{};
    AsyncCatchSettler::ScopedDrain async_drain_{ctx_.async_catch_settler};

    std::vector<SkipZoneEntry>& active_skip_zones(std::string_view pond_id) {
        if (cfg_.six_pond_turbo_v4) {
            return pond_skip_zones_[std::string(pond_id)];
        }
        return skip_zones_;
    }

    std::vector<SkipZoneEntry> skip_zones_;
    std::map<std::string, std::vector<SkipZoneEntry>> pond_skip_zones_;
    IlluminantCache illum_cache_{};
    NetworkReconnectGuard net_guard_{};
    detail::PondPopupGuardState popup_state_{};
    services::OverlayGuard overlay_guard_{};
    services::DialogueService dialogue_service_{};
    detail::HudFootprintsClaimState fp_state_{};
    double last_call_check_s_ = 0.0;
    double last_bag_ocr_s_ = -1e9;
    double last_ate_ok_s_ = -1e9;
    int travel_low_stamina_streak_ = 0;
    std::string last_lost_reason_;

    FishingFunnel funnel_{};
    ScopedFishingFunnelBinding funnel_bind_;
    detail::NoCatchAlertTracker no_catch_alert_{"PetitSixPondFishing", "six_pond"};
    std::optional<detail::FishSessionMetricGuard> metric_guard_;
};

} // namespace

SixPondFishingResult run_six_pond_fishing(TaskContext& ctx, const SixPondFishingConfig& cfg) {
    PETIT_OP_SPAN(common::OpCategory::Action, "six_pond_fishing");
    SixPondFishingResult out{};
    if (!cfg.error.empty()) {
        out.ok = false;
        out.error_code = "INVALID_CONFIG";
        out.message = cfg.error;
        return out;
    }
    if (ctx.frames == nullptr || ctx.touch == nullptr || ctx.clock == nullptr || ctx.mapper == nullptr) {
        out.ok = false;
        out.error_code = "MISSING_CONTEXT";
        out.message = "缺少画面、触控、时钟或坐标映射上下文";
        return out;
    }
    if (ctx.should_stop()) {
        out.ok = false;
        out.stopped_by_user = true;
        out.error_code = "TASK_CANCELLED";
        out.message = "手动停止";
        return out;
    }

    detail::emit_info(ctx, "双排六池钓鱼（特定蓝图专用 / 实验性模式，仅支持 16:9 画面，纯移动端触控）。");

    TouchCommandScope touch_gate(*ctx.touch, [&ctx]() { return !ctx.should_stop(); });
    VirtualJoystick stick(*ctx.touch, *ctx.mapper, *ctx.clock);
    fishing_core::ScopedStickStopProbe stop_probe(stick, ctx);
    fishing_core::ScopedStickReleaseGuard release_guard(stick, TouchReleaseReason::UserStop);

    const auto ai = internal::resolve_ai_models(ctx, cfg.use_onnx);
    const double deadline_s = ctx.clock->now_s() + cfg.effective_max_duration_s();
    internal::SixPondNavigator nav(ctx, stick, ai, cfg.use_onnx, cfg.enable_sprint, cfg.six_debug, deadline_s);

    SixPondFishingSession session(ctx, cfg, stick, nav, ai, out);
    session.run();
    return out;
}

std::string format_six_pond_fishing_summary_cn(const SixPondFishingResult& r) {
    std::string s = "双排六池钓鱼结束（" +
                    (r.message.empty() ? std::string(r.ok ? "已完成" : "已中断") : r.message) +
                    "）：完成 " + std::to_string(r.laps_completed) + " 圈（" +
                    std::to_string(r.legs_completed) + " 段），上鱼 " +
                    std::to_string(r.total_catches) + "（新图鉴 " + std::to_string(r.new_catches) +
                    "），抛竿 " + std::to_string(r.casts_attempted) +
                    "，等咬超时 " + std::to_string(r.bite_timeouts) +
                    "，收线超时 " + std::to_string(r.reel_timeouts) +
                    "，脱钩 " + std::to_string(r.escaped) +
                    "，红线 " + std::to_string(r.red_events) +
                    "，补食 " + std::to_string(r.eat_attempts) +
                    "（途中 " + std::to_string(r.travel_eat_attempts) + "）" +
                    "，自动恢复 " + std::to_string(r.recoveries) + " 次";
    if (r.footprints_claimed > 0) {
        s += "，顺手领足迹 " + std::to_string(r.footprints_claimed) + " 项";
    }
    if (!r.summary.empty()) {
        s += "｜" + r.summary;
    }
    return s;
}

} // namespace petit::six_pond
