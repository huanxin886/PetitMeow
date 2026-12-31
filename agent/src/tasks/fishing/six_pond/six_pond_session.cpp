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
#include "petit/pitch_control.hpp"
#include "petit/pond.hpp"
#include "petit/services/eat_service.hpp"
#include "petit/services/overlay_guard.hpp"
#include "petit/virtual_joystick.hpp"
#include "../../task_internal.hpp"
#include "../core/fishing_core.hpp"

namespace petit::six_pond {

namespace {

constexpr double kPi = std::numbers::pi;
constexpr double kSkipZoneRadius720 = 60.0;
constexpr double kSkipZoneTtlS = 22.0;
constexpr double kTurboSkipZoneTtlS = 180.0;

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
    double cx_720 = 0.0;
    double cy_720 = 0.0;
    double until_s = 0.0;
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

const char* inland_lighting_to_tag(InlandWaterLighting l) noexcept {
    switch (l) {
    case InlandWaterLighting::Normal: return "normal";
    case InlandWaterLighting::WarmSunset: return "sunset";
    case InlandWaterLighting::DimNight: return "dim_night";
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
        out.stopped = ctx.should_stop();
        out.error = cap.ok() ? "截取到空画面" : ("截帧失败：" + cap.error);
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
    const std::filesystem::path candidate = ctx.debug_root / std::filesystem::path(subdir) / std::filesystem::path(filename);
    if (!is_safe_profile_write_path(ctx.debug_root, candidate)) {
        return;
    }
    std::error_code ec;
    std::filesystem::create_directories(candidate.parent_path(), ec);
    if (ec) {
        return;
    }
    // 建目录后复检路径安全并拒绝符号链接/reparse point，防范 TOCTOU 替换。
    if (!is_safe_profile_write_path(ctx.debug_root, candidate) || is_reparse_or_symlink_path(candidate)) {
        return;
    }
    Image masked = Image::from_view(frame_bgr);
    common::mask_bottom_right_uid(masked);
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

bool LandingSnapshot::usable(int current_leg, double now_s, const SixPondStation& station, bool stopped) const noexcept {
    return !stopped &&
           !frame_720.empty() &&
           leg == current_leg &&
           now_s >= timestamp_s &&
           (now_s - timestamp_s) < 0.35 &&
           std::abs(yaw_deg) < 0.80 &&
           corner.has_value() &&
           is_corner_centered(station, corner) &&
           std::abs(corner->yaw - yaw_deg) < 1.7;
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

void SixPondNavigator::set_ppd(double ppd, bool calibrated) noexcept {
    if (!std::isfinite(ppd)) return;
    ppd_ = std::clamp(ppd, kMinValidPpd, kMaxValidPpd);
    if (calibrated) {
        calibrated_ppd_ = ppd_;
        online_ppd_persisted_ = true;
        stick_.set_calibrated_deg_per_camera_px720(1.0 / ppd_);
    }
}

std::optional<double> SixPondNavigator::take_converged_online_ppd() {
    if (calibrated_ppd_.has_value() || online_ppd_persisted_ || online_ppd_samples_.size() < 4u) {
        return std::nullopt;
    }
    std::vector<double> sorted = online_ppd_samples_;
    std::sort(sorted.begin(), sorted.end());
    const double med = sorted[sorted.size() / 2u];
    int consistent = 0;
    for (double v : sorted) {
        if (std::abs(v - med) <= 0.14 * med) {
            ++consistent;
        }
    }
    if (consistent < 3 || med < kMinValidPpd || med > kMaxValidPpd) {
        return std::nullopt;
    }
    online_ppd_persisted_ = true;
    calibrated_ppd_ = med;
    ppd_ = med;
    stick_.set_calibrated_deg_per_camera_px720(1.0 / med);
    return med;
}

void SixPondNavigator::apply_device_profile(const SixPondDeviceProfile& profile) {
    if (profile.ppd.has_value() && std::isfinite(*profile.ppd)) {
        set_ppd(*profile.ppd, /*calibrated=*/true);
    }
    for (int n = 1; n <= 3; ++n) {
        device_scales_[static_cast<std::size_t>(n - 1)] = profile.scales_for_pool(n);
    }
}

std::pair<double, double> SixPondNavigator::device_scales_for_pool(int pool_number) const noexcept {
    if (pool_number < 1 || pool_number > 3) {
        return {1.0, 1.0};
    }
    return device_scales_[static_cast<std::size_t>(pool_number - 1)];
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
    pcfg.max_limit_steps = initial ? 8 : 2;
    pcfg.max_elapsed_s = initial ? 3.2 : 1.0;
    PitchController ctrl = PitchController::for_task(ctx_, stick_, pcfg);
    const PitchDriveResult r = ctrl.drive_to_limit(PitchDirection::Down);
    if (r.stopped || ctx_.should_stop()) {
        return false;
    }
    if (initial) {
        (void)sleep_checked(ctx_, 0.09, deadline_s_);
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
    // VirtualJoystick::drag_camera 内部已按 kMaxCameraSegDx720 恒速分段并守住段间冷却，消除外层重复切片与 25ms 冗余等待。
    return stick_.drag_camera(dx_720, 0.0, 6, 0.018, resume_move);
}

SixPondNavigator::YawReadResult SixPondNavigator::read_heading() {
    YawReadResult out{};
    for (int i = 0; i < 9; ++i) {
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
        const auto yaw = estimate_pair_grid_yaw(cap.norm_720.view());
        if (yaw.has_value()) {
            out.ok = true;
            out.raw = cap.raw;
            out.norm_720 = cap.norm_720;
            out.yaw_deg = *yaw;
            return out;
        }
        if (i == 3) {
            log_debug("angle_retry");
            if (!sleep_checked(ctx_, 0.20, deadline_s_)) {
                out.stopped = true;
                out.error = "手动停止";
                return out;
            }
        }
        if (!sleep_checked(ctx_, 0.10, deadline_s_)) {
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
    double probe_x = 0.0;
    double probe_angle = 0.0;
    PolarSignature cur_polar = compute_polar_signature(cur_720.view());

    for (int iter = 0; iter < 52; ++iter) {
        if (ctx_.should_stop()) {
            return Result<Image>::failure("手动停止");
        }
        if (std::abs(remaining) < stop_tol_deg || (iter >= 2 && std::abs(remaining) <= 3.6)) {
            return Result<Image>::success(std::move(cur_720));
        }
        // 已具备有效 ppd 时单步允许直达 95°（消除 72° 硬帽强拆 2 轮闭环）；
        // 移动端 Unity 触控拖拽存在 ~18px 死区，小余角首拍直接叠加死区补偿避免必触发 delta=0 的空转与乒乓振荡。
        const double cap = (scale_samples_ < 2) ? std::min(260.0, 18.0 * ppd_) : std::min(1560.0, 95.0 * ppd_);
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
            if (ratio >= kMinValidPpd && ratio <= kMaxValidPpd && std::abs(probe_angle) > 12.0 && stalled == 0) {
                ++scale_samples_;
                if (online_ppd_samples_.size() < 12u) {
                    online_ppd_samples_.push_back(ratio);
                }
                double gain = (scale_samples_ <= 3) ? 0.55 : 0.30;
                double measured = ratio;
                if (calibrated_ppd_.has_value()) {
                    measured = std::clamp(measured, 0.90 * (*calibrated_ppd_), 1.10 * (*calibrated_ppd_));
                    gain = 0.18;
                }
                ppd_ = (1.0 - gain) * ppd_ + gain * measured;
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
        remaining -= delta;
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
    return detail::segment_pond_scene(frame_raw, *ctx_.mapper, ai_.inland_seg, use_onnx_);
}

bool SixPondNavigator::verify_station(const SixPondStation& station,
                                      int current_leg,
                                      const ImageView& raw_frame,
                                      const ImageView& norm_720,
                                      LandingSnapshot* out_landing,
                                      bool log_wait,
                                      std::optional<double> precomputed_yaw) {
    const double now_s = (ctx_.clock != nullptr) ? ctx_.clock->now_s() : 0.0;
    const auto yaw = precomputed_yaw.has_value() ? precomputed_yaw : estimate_pair_grid_yaw(norm_720);
    if (!yaw.has_value() || std::abs(*yaw) > 5.0) {
        return false;
    }
    auto corner = detect_white_pavement_corner(norm_720);
    const auto mark = detect_bank_pose(station, norm_720, yaw, &corner);
    if (!mark.has_value()) {
        return false;
    }
    const bool strong_edges = is_corner_centered(station, corner) &&
                              std::abs(corner->yaw - *yaw) < 1.8 &&
                              check_bank_edges(norm_720, station, *mark);
    Image water_small;
    if (!strong_edges) {
        const auto seg = segment_water(raw_frame);
        water_small = seg.water.mask_small;
        const auto cov = compute_station_water_fractions(water_small.view(), station);
        if (!is_valid_station_water(station, cov)) {
            if (log_wait) {
                log_debug("定位 " + std::string(station.name) + " 等待水面复核：左 " +
                          format_fixed(cov.left * 100.0, 1) + "% 右 " + format_fixed(cov.right * 100.0, 1) + "%");
            }
            return false;
        }
    }
    if (out_landing != nullptr) {
        out_landing->leg = current_leg;
        out_landing->timestamp_s = now_s;
        out_landing->frame_720 = Image::from_view(norm_720);
        out_landing->water_mask_small = std::move(water_small);
        out_landing->yaw_deg = *yaw;
        out_landing->corner = corner;
        out_landing->mark_720 = *mark;
    }
    return true;
}

std::optional<int> SixPondNavigator::estimate_recovery_offset(const SixPondStation& station,
                                                              const ImageView& raw_frame,
                                                              const ImageView& norm_720,
                                                              bool trusted_leg,
                                                              std::optional<double> precomputed_yaw) const {
    if (!station.is_double()) {
        return std::nullopt;
    }
    const auto yaw = precomputed_yaw.has_value() ? precomputed_yaw : estimate_pair_grid_yaw(norm_720);
    if (!yaw.has_value() || std::abs(*yaw) > 2.5 ||
        is_corner_centered(station, detect_left_pavement_corner(norm_720))) {
        return std::nullopt;
    }
    const auto corner = detect_white_pavement_corner(norm_720);
    if (!corner.has_value()) {
        // 仅已信任当前段且白线短暂被遮挡时，允许使用双池分界瀑布泡沫位置反推偏移
        if (!trusted_leg) return std::nullopt;
        const auto cands = detect_divider_candidates(norm_720);
        if (cands.size() != 1u) return std::nullopt;
        const int mark = cands.front();
        if (std::abs(mark - 600) < 36 || std::abs(mark - 600) > 115) return std::nullopt;
        if (!check_bank_edges(norm_720, station, mark)) return std::nullopt;
        const auto seg = segment_water(raw_frame);
        const auto cov = compute_station_water_fractions(seg.water.mask_small.view(), station);
        if (std::min(cov.left, cov.right) < 0.60) return std::nullopt;
        return static_cast<int>(std::lround(static_cast<double>(mark - 600) / 0.8));
    }
    if (std::abs(corner->yaw - *yaw) > 1.8 || std::abs(corner->y - 647) > 16) {
        return std::nullopt;
    }
    const int offset = corner->x - 794;
    // 下限由 56 放宽至 34，与 is_corner_centered(±36) 无缝衔接，消除 37..55px 既不可确认也不可纠偏的逻辑盲区。
    if (std::abs(offset) < 34 || std::abs(offset) > 195) {
        return std::nullopt;
    }
    const auto seg = segment_water(raw_frame);
    if (!is_valid_station_water(station, compute_station_water_fractions(seg.water.mask_small.view(), station))) {
        return std::nullopt;
    }
    return offset;
}

bool SixPondNavigator::realign_double_station(const SixPondStation& station,
                                              int current_leg,
                                              const ImageView& raw_frame,
                                              const ImageView& norm_720,
                                              bool trusted_leg,
                                              LandingSnapshot* out_landing) {
    auto offset = estimate_recovery_offset(station, raw_frame, norm_720, trusted_leg);
    if (!offset.has_value()) {
        return false;
    }
    for (int step = 0; step < 5; ++step) {
        if (!sleep_checked(ctx_, 0.07, deadline_s_)) return false;
        const auto c1 = capture_six_frame(ctx_, true);
        if (!c1.ok) return false;
        const auto again = estimate_recovery_offset(station, c1.raw.view(), c1.norm_720.view(), trusted_leg);
        if (!again.has_value() || std::abs(*again - *offset) > 14) {
            return false;
        }
        // 移动端使用左摇杆纯触控横向微移替代 PC A/D 键短按（offset < 0 向左，> 0 向右）
        const double strafe_angle = (*offset < 0) ? kPi : 0.0;
        const double dur_s = std::clamp((static_cast<double>(std::abs(*offset)) - 26.0) / 780.0, 0.045, 0.14);
        log_debug("corner_trim offset=" + std::to_string(*offset) + " dur=" + format_fixed(dur_s, 3) + "s");
        (void)stick_.step_move(strafe_angle, 0.85, dur_s, /*release_after=*/true);
        if (!sleep_checked(ctx_, 0.15, deadline_s_)) return false;
        const auto c2 = capture_six_frame(ctx_, true);
        if (!c2.ok) return false;
        if (verify_station(station, current_leg, c2.raw.view(), c2.norm_720.view(), out_landing)) {
            return true;
        }
        const auto next_off = estimate_recovery_offset(station, c2.raw.view(), c2.norm_720.view(), trusted_leg);
        if (!next_off.has_value() || ((*next_off) * (*offset) <= 0) || std::abs(*next_off) > std::abs(*offset) - 5) {
            return false;
        }
        offset = next_off;
    }
    return false;
}

Result<LandingSnapshot> SixPondNavigator::stand_at_station(const SixPondStation& station,
                                                           int current_leg,
                                                           bool trusted_leg) {
    PETIT_OP_SPAN(common::OpCategory::Navigation, "six_pond_stand");
    LandingSnapshot snap{};
    // 进场先读一次当前航向：已基本对正（<=2.8°）直接校验跳过冗余 turn_degrees(0.0)。
    if (const auto pre = capture_six_frame(ctx_, true); pre.ok) {
        const auto pre_yaw = estimate_pair_grid_yaw(pre.norm_720.view());
        if (pre_yaw.has_value() && std::abs(*pre_yaw) <= 2.8 &&
            verify_station(station, current_leg, pre.raw.view(), pre.norm_720.view(), &snap, /*log_wait=*/false, pre_yaw)) {
            return Result<LandingSnapshot>::success(std::move(snap));
        }
        if (!pre_yaw.has_value() || std::abs(*pre_yaw) > 2.8) {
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
        const auto yaw = estimate_pair_grid_yaw(cap.norm_720.view());
        if (verify_station(station, current_leg, cap.raw.view(), cap.norm_720.view(), &snap, /*log_wait=*/true, yaw) ||
            (i == 1 && realign_double_station(station, current_leg, cap.raw.view(), cap.norm_720.view(), trusted_leg, &snap))) {
            return Result<LandingSnapshot>::success(std::move(snap));
        }
        if (!sleep_checked(ctx_, 0.08, deadline_s_)) {
            return Result<LandingSnapshot>::failure("手动停止");
        }
    }

    // 站位未确认：松开摇杆进入静止重定位，要求连续两帧静止核验通过
    stop_moving(TouchReleaseReason::Interact);
    detail::emit_info(ctx_, std::string(station.name) + " 钓位暂时看不清，暂停移动并重新定位");
    int hits = 0;
    bool adjusted = false;
    for (int i = 0; i < 12; ++i) {
        if (!sleep_checked(ctx_, 0.16, deadline_s_)) {
            return Result<LandingSnapshot>::failure("手动停止");
        }
        const auto cap = capture_six_frame(ctx_, true);
        if (!cap.ok) return Result<LandingSnapshot>::failure(cap.error);
        if (ctx_.hud_probe != nullptr && !ctx_.hud_probe->is_idle_hud(cap.raw.view(), *ctx_.mapper)) {
            hits = 0;
            continue;
        }
        if (verify_station(station, current_leg, cap.raw.view(), cap.norm_720.view(), &snap)) {
            if (++hits >= 2) {
                return Result<LandingSnapshot>::success(std::move(snap));
            }
            continue;
        }
        hits = 0;
        if (i == 1) {
            (void)pitch_to_top_down(/*initial=*/false);
        }
        if (!adjusted && i >= 2) {
            const auto yaw = estimate_pair_grid_yaw(cap.norm_720.view());
            if (yaw.has_value() && std::abs(*yaw) >= 0.8 && std::abs(*yaw) <= 12.0) {
                (void)turn_degrees(0.0);
                adjusted = true;
            } else if (realign_double_station(station, current_leg, cap.raw.view(), cap.norm_720.view(), trusted_leg, &snap)) {
                return Result<LandingSnapshot>::success(std::move(snap));
            }
        }
    }
    return Result<LandingSnapshot>::failure("多次校准后仍无法确认 " + std::string(station.name) + " 钓位，请检查站位和朝向");
}

bool SixPondNavigator::keep_moving_forward(const ImageView* frame_for_sprint) {
    if (ctx_.should_stop()) {
        return false;
    }
    CruiseControlOptions copts{};
    copts.enforce_outer_ring = true;
    copts.sprint_requested = enable_sprint_;
    if (!stick_.drive_cruise(-kPi * 0.5, 1.0, copts)) {
        return false;
    }
    if (enable_sprint_) {
        std::optional<bool> visual_sprint;
        if (frame_for_sprint != nullptr && !frame_for_sprint->empty() && ctx_.mapper != nullptr) {
            visual_sprint = detect_is_sprinting(*frame_for_sprint, *ctx_.mapper);
        }
        SprintHoldConfig scfg{};
        scfg.mode = SprintControlMode::HoldLatch;
        (void)stick_.maintain_sprint_hold(/*want_sprint=*/true, visual_sprint, scfg);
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
                                                                      bool turbo_moving_turn) {
    PETIT_OP_SPAN(common::OpCategory::Navigation, "six_pond_advance");
    AdvanceOutcome out{};
    const double leg_t0_s = (ctx_.clock != nullptr) ? ctx_.clock->now_s() : 0.0;
    detail::emit_info(ctx_, "换位：" + std::string(from_station.name) + " → " + std::string(dest_station.name) +
                                "（面朝" + std::string(dest_station.heading_zh) + "）");

    // 六池极速多指并发换位：在 Root/Shizuku 多指后端且 ppd 已收敛时，右转镜头的同时按世界前向矢量同步满推左摇杆疾跑
    // （如 0°->45° 段推 -22.5°、45°->90° 段推 -67.5°，对称抵消侧向分量实现零净侧偏），消灭每圈 4.4s 站立死等。
    const bool can_moving_turn =
        turbo_moving_turn && stick_.is_multitouch() && (calibrated_ppd_.has_value() || scale_samples_ >= 2);
    bool moved_during_turn = false;
    if (can_moving_turn && std::abs(open_loop_pre_yaw_deg) >= 5.0) {
        // 已预偏 +bias°（如 +37°），剩余单段 53° 视角从 bias° 转至 90°；
        // maintain_sprint_hold 在转镜前约占 65ms 处于起始角，按时间加权零漂移公式取 0.66*rem_deg（-55°）抵消内偏，
        // 避免贴近抬高池墙角导致后续长边剐蹭超时。
        const double rem_deg = std::clamp(open_loop_pre_yaw_deg, 5.0, 90.0);
        const double mid_screen_rad = (-90.0 + 0.66 * rem_deg) * (kPi / 180.0);
        CruiseControlOptions copts{};
        copts.enforce_outer_ring = true;
        copts.sprint_requested = enable_sprint_;
        if (stick_.drive_cruise(mid_screen_rad, 1.0, copts)) {
            if (enable_sprint_) {
                SprintHoldConfig scfg{};
                scfg.mode = SprintControlMode::HoldLatch;
                (void)stick_.maintain_sprint_hold(/*want_sprint=*/true, std::nullopt, scfg);
            }
            if (!burst_yaw(rem_deg * ppd_, /*resume_move=*/true)) {
                stop_moving(TouchReleaseReason::Risk);
                if (ctx_.should_stop()) {
                    out.stopped = true;
                    out.error = "手动停止";
                    return out;
                }
                detail::emit_debug(ctx_, "[SIX][LEG_FALLBACK] 并发开环补转触控未完成，检测网格角自愈回正");
                (void)sleep_checked(ctx_, 0.070, deadline_s_);
                const auto chk = capture_six_frame(ctx_, true);
                const auto chk_yaw = chk.ok ? estimate_pair_grid_yaw(chk.norm_720.view()) : std::nullopt;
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
            }
        }
    } else if (can_moving_turn && std::abs(pre_turn_deg - 90.0) < 1.0) {
        // 标准 90° 换位拆为两段 45° 并发疾跑：
        // 前段计入 maintain_sprint_hold 约 65ms 起转前滞后，取 -14.4° (-0.08*pi) 实现零内偏；
        // 后段取 -64.8° (-0.36*pi) 轻贴外侧白粉步道，彻底远离内侧蓝砖与抬高池绿墙角。
        CruiseControlOptions copts{};
        copts.enforce_outer_ring = true;
        copts.sprint_requested = enable_sprint_;
        if (stick_.drive_cruise(-0.08 * kPi, 1.0, copts)) {
            if (enable_sprint_) {
                SprintHoldConfig scfg{};
                scfg.mode = SprintControlMode::HoldLatch;
                (void)stick_.maintain_sprint_hold(/*want_sprint=*/true, std::nullopt, scfg);
            }
            const double half_dx = 45.0 * ppd_;
            if (!burst_yaw(half_dx, /*resume_move=*/true)) {
                stop_moving(TouchReleaseReason::Risk);
                if (ctx_.should_stop()) {
                    out.stopped = true;
                    out.error = "手动停止";
                    return out;
                }
                detail::emit_debug(ctx_, "[SIX][LEG_FALLBACK] 并发前段 45° 触控未完成，检测网格角自愈回正");
                (void)sleep_checked(ctx_, 0.070, deadline_s_);
                const auto chk = capture_six_frame(ctx_, true);
                const auto chk_yaw = chk.ok ? estimate_pair_grid_yaw(chk.norm_720.view()) : std::nullopt;
                if (!chk_yaw.has_value()) {
                    // 镜头已偏入 ±45° 网格盲区：先开环补转剩余 45° 跳出盲区，再闭环回正 0°。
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
                (void)stick_.drive_cruise(-0.36 * kPi, 1.0, copts);
                if (!burst_yaw(half_dx, /*resume_move=*/true)) {
                    stop_moving(TouchReleaseReason::Risk);
                    if (ctx_.should_stop()) {
                        out.stopped = true;
                        out.error = "手动停止";
                        return out;
                    }
                    // 前段 45° 已完成，先开环补转剩余 45° 再闭环回正到 0.0° 正交白线轴（禁传 45.0° 导致斜角跑墙）。
                    detail::emit_debug(ctx_, "[SIX][LEG_FALLBACK] 并发后段 45° 触控未完成，原地补转剩余 45° 并回正 0°");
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
                }
            }
        }
    }

    if (!moved_during_turn) {
        // 传统隔离路径（单指无障碍 / 普通非 Turbo 模式 / 未校准 ppd）：先安全停步转右 90°，再满推左摇杆前进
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
    if (!keep_moving_forward()) {
        out.stopped = ctx_.should_stop();
        out.error = "启动前进摇杆失败";
        return out;
    }

    double start_s = ctx_.clock->now_s();
    const double earliest_s = moved_during_turn
                                  ? (dest_station.is_double() ? 0.45 : 0.12)
                                  : (dest_station.is_double() ? 0.95 : 0.30);
    double deadline_leg_s = dest_station.is_double() ? (moved_during_turn ? 5.6 : 7.5) : 4.0;
    double next_trim_s = moved_during_turn ? 0.14 : 0.45;
    int bad_yaw_streak = 0;
    bool retry_used = false;
    int hits = 0;
    LandingSnapshot prev_hit{};
    LandingSnapshot cur_hit{};

    while (!ctx_.should_stop()) {
        if (!sleep_checked(ctx_, 0.032, deadline_s_)) {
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
        // 维持前进推杆与奔跑状态（单指无障碍模式下需持续步进推杆）
        const ImageView raw_view = cap.raw.view();
        (void)keep_moving_forward(&raw_view);

        const double now_s = ctx_.clock->now_s();
        const double elapsed = now_s - start_s;
        if (elapsed > deadline_leg_s) {
            if (retry_used) {
                out.error = "前往 " + std::string(dest_station.name) + " 超时，未确认到岸";
                break;
            }
            retry_used = true;
            stop_moving(TouchReleaseReason::Interact);
            int steady = 0;
            bool recovered = false;
            for (int r = 0; r < 10; ++r) {
                if (!sleep_checked(ctx_, 0.16, deadline_s_)) {
                    out.stopped = true;
                    break;
                }
                const auto rc = capture_six_frame(ctx_, true);
                if (!rc.ok) break;
                const bool idle = (ctx_.hud_probe == nullptr) || ctx_.hud_probe->is_idle_hud(rc.raw.view(), *ctx_.mapper);
                const auto y = idle ? estimate_pair_grid_yaw(rc.norm_720.view()) : std::nullopt;
                steady = (y.has_value() && std::abs(*y) <= 12.0) ? (steady + 1) : 0;
                if (steady >= 2) {
                    recovered = true;
                    break;
                }
            }
            if (out.stopped || !recovered) {
                if (!out.stopped) out.error = "前往 " + std::string(dest_station.name) + " 超时且恢复失败";
                break;
            }
            // 长段跨池（a2→b1 / b2→a1）若在内侧抬高池转角剐蹭超时，先向右后撤离转角（+45°）0.30s 回到白粉步道再续行。
            if (dest_station.is_double()) {
                (void)stick_.step_move(0.25 * kPi, 0.85, 0.30, /*release_after=*/true);
            }
            (void)keep_moving_forward();
            deadline_leg_s = (ctx_.clock->now_s() - start_s) + (dest_station.is_double() ? 4.5 : 2.5);
            hits = 0;
            continue;
        }

        const auto yaw = estimate_pair_grid_yaw(cap.norm_720.view());
        if (!yaw.has_value() || std::abs(*yaw) > 12.0) {
            hits = 0;
            // 并发转镜若偶发丢段导致航向偏超 12°，立即原地回正一次自愈，绝不盲跑超时。
            if (moved_during_turn && elapsed >= 0.20 && ++bad_yaw_streak >= 3) {
                bad_yaw_streak = 0;
                ++out.bad_yaw_recoveries;
                detail::emit_debug(ctx_, "[SIX][LEG_YAW_RECOVER] from=" + std::string(from_station.name) +
                                             " to=" + std::string(dest_station.name) +
                                             " elapsed=" + format_fixed(elapsed, 2) + "s");
                stop_moving(TouchReleaseReason::SharpTurn);
                (void)turn_degrees(0.0, /*resume_move=*/false);
                (void)keep_moving_forward();
            }
            continue;
        }
        bad_yaw_streak = 0;
        // verify_station 允许 |yaw| <= 5.0°，并发转跑期间仅在偏角 > 3.8° 时中途微调，避免 2.9°~3.7° 触发冗余纠偏清空 hits。
        const double trim_yaw_thresh = moved_during_turn ? 3.8 : 2.8;
        if (std::abs(*yaw) > trim_yaw_thresh && elapsed >= next_trim_s) {
            const double trim_dx = (*yaw) * ppd_;
            (void)burst_yaw(trim_dx, /*resume_move=*/true);
            ++out.yaw_trims;
            next_trim_s = elapsed + 0.36;
            hits = 0;
            continue;
        }
        if (transit_hook) {
            std::string fatal_err;
            const TransitHookOutcome hook_res =
                transit_hook(cap.raw.view(), cap.norm_720.view(), elapsed, *yaw, start_s, fatal_err);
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
        if (elapsed < earliest_s ||
            !verify_station(dest_station, current_leg + 1, cap.raw.view(), cap.norm_720.view(), &cur_hit, false, yaw)) {
            hits = 0;
            continue;
        }
        if (++hits == 1) {
            prev_hit = cur_hit;
        } else if (hits >= 2) {
            if (frames_visually_distinct(prev_hit.frame_720.view(), cur_hit.frame_720.view())) {
                stop_moving(TouchReleaseReason::Interact);
                out.ok = true;
                out.used_moving_turn = moved_during_turn;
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
                    " yaw=" + format_fixed(out.landing.yaw_deg, 2) + "°" +
                    " mark=" + std::to_string(out.landing.mark_720);
                detail::emit_debug(ctx_, leg_msg);
                return out;
            }
            hits = 1;
            prev_hit = cur_hit;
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

Result<int> SixPondNavigator::confirm_current_station_index(const std::vector<int>& candidate_indices) {
    int prev_idx = -1;
    Image prev_720;
    for (int attempt = 0; attempt < 6; ++attempt) {
        if (!sleep_checked(ctx_, 0.11, deadline_s_)) {
            return Result<int>::failure("手动停止");
        }
        const auto cap = capture_six_frame(ctx_, true);
        if (!cap.ok) {
            return Result<int>::failure(cap.error);
        }
        int matched = -1;
        if (ctx_.hud_probe == nullptr || ctx_.hud_probe->is_idle_hud(cap.raw.view(), *ctx_.mapper)) {
            for (int idx : candidate_indices) {
                if (verify_station(station_at(idx), 0, cap.raw.view(), cap.norm_720.view())) {
                    matched = idx;
                    break;
                }
            }
        }
        if (matched >= 0 && matched == prev_idx &&
            frames_visually_distinct(prev_720.view(), cap.norm_720.view())) {
            return Result<int>::success(matched);
        }
        prev_idx = matched;
        prev_720 = cap.norm_720;
    }
    return Result<int>::failure("连续两帧未能确认当前钓位");
}

SixPondNavigator::WalkCornerResult SixPondNavigator::walk_to_corner_for_recovery(
    const SixPondStation& cur_station,
    const SixPondStation& next_station,
    int current_leg) {
    PETIT_OP_SPAN(common::OpCategory::Navigation, "six_pond_recovery_walk");
    WalkCornerResult out{};
    const double started_s = ctx_.clock->now_s();
    Image prev_road_gray;
    Image prev_hit_frame;
    int prev_step = -1;
    int steady = 0;

    if (!keep_moving_forward()) {
        out.stopped = ctx_.should_stop();
        return out;
    }
    for (int tick = 0; tick < 40; ++tick) {
        const double rem = 6.0 - (ctx_.clock->now_s() - started_s);
        if (rem <= 0.0) break;
        if (!sleep_checked(ctx_, std::min(0.14, rem), deadline_s_)) {
            out.stopped = true;
            break;
        }
        const auto cap = capture_six_frame(ctx_, true);
        if (!cap.ok) {
            out.stopped = cap.stopped;
            break;
        }
        const ImageView raw_view = cap.raw.view();
        (void)keep_moving_forward(&raw_view);
        if (ctx_.hud_probe != nullptr && !ctx_.hud_probe->is_idle_hud(raw_view, *ctx_.mapper)) {
            break;
        }
        const auto yaw = estimate_pair_grid_yaw(cap.norm_720.view());
        if (!yaw.has_value() || std::abs(*yaw) > 5.0) {
            break;
        }
        LandingSnapshot hit{};
        int matched_step = -1;
        if (verify_station(cur_station, current_leg, raw_view, cap.norm_720.view(), &hit, false, yaw)) {
            matched_step = 0;
        } else if (verify_station(next_station, current_leg + 1, raw_view, cap.norm_720.view(), &hit, false, yaw)) {
            matched_step = 1;
        }
        if (matched_step >= 0 && matched_step == prev_step &&
            frames_visually_distinct(prev_hit_frame.view(), cap.norm_720.view())) {
            stop_moving(TouchReleaseReason::Interact);
            out.found = true;
            out.advance_step = matched_step;
            out.raw_frame = cap.raw;
            out.norm_720 = cap.norm_720;
            out.landing = std::move(hit);
            return out;
        }
        prev_step = matched_step;
        prev_hit_frame = cap.norm_720;

        // 道路静态检测：缓存灰度图避免每拍重复转换，走到墙角停步转入四方向搜点
        Image cur_road_gray = to_gray8(cap.norm_720.subview(Rect{410, 520, 620, 172}));
        if (!prev_road_gray.empty()) {
            const double diff = mean_absdiff_gray(prev_road_gray.view(), cur_road_gray.view());
            steady = (diff < 3.5) ? (steady + 1) : 0;
        }
        prev_road_gray = std::move(cur_road_gray);
        if (matched_step < 0 && (ctx_.clock->now_s() - started_s) >= 1.0 && steady >= 3) {
            break;
        }
    }
    stop_moving(out.stopped ? TouchReleaseReason::UserStop : TouchReleaseReason::Interact);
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
                          SixPondCalibrationStore& store,
                          SixPondFishingResult& out)
        : ctx_(ctx),
          cfg_(cfg),
          stick_(stick),
          nav_(nav),
          ai_(ai),
          store_(store),
          out_(out),
          start_s_(ctx.clock->now_s()),
          deadline_s_(start_s_ + cfg.effective_max_duration_s()),
          meter_(start_s_),
          route_(0, cfg.effective_laps(), cfg.effective_max_catches(), cfg.max_stalled_retries),
          day_key_(server_day_key_utc8_06(current_epoch_seconds(cfg.now_epoch_sec_override))),
          funnel_bind_(&funnel_, "six_pond"),
          metric_guard_(ctx, "PetitSixPondFishing", "six_pond", start_s_, [this]() {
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
          }) {
        detail::FishSessionStrategyMeta sm{};
        sm.target_quality = cfg_.target_quality;
        sm.patrol_strategy = "six_ponds";
        sm.cast_strategy = cfg_.six_pond_turbo_v4
                               ? std::string("six_pond_v040_turbo")
                               : std::string(detail::cast_strategy_wire_name(cfg_.cast_strategy));
        sm.line_model = (ai_.inland_seg != nullptr && ai_.inland_seg->ready()) ? "v7" : "cv";
        metric_guard_.set_strategy_meta(std::move(sm));
        pstats_.task = "PetitSixPondFishing";
        pstats_.mode = "six_pond";
        pstats_.session_id = metric_guard_.session_id();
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

        // 2. 加载本机已校准设备剖面（overrides 覆盖优先；PC 鼠标分池种子在移动端钓鱼期不参与瞄准，避免无用磁盘解析）
        load_calibration_assets(frame_w_, frame_h_);

        if (!cfg_.route_only) {
            if (ctx_.hud_probe == nullptr) {
                finish_fatal("MISSING_HUD_PROBE", "缺少 HUD 探针，无法执行双排六池钓鱼");
                return;
            }
            // 会话启动时清空跨任务遗留的 v037 增益先验，避免与其他钓鱼模式互相串扰。
            detail::reset_v037_session_gain_prior();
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

        // 3. 外层有界恢复主循环（对齐上游 SixRecovery::run）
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

    void maybe_persist_online_ppd() {
        if (frame_w_ <= 0 || frame_h_ <= 0) return;
        const auto converged = nav_.take_converged_online_ppd();
        if (!converged.has_value()) return;
        SixPondDeviceProfile prof = store_.load_profile(frame_w_, frame_h_).value_or(SixPondDeviceProfile{});
        prof.width = frame_w_;
        prof.height = frame_h_;
        prof.ppd = *converged;
        if (const auto saved = store_.save_profile(prof); saved.ok()) {
            detail::emit_info(ctx_, "在线转向自收敛已保存六池 ppd=" + format_fixed(*converged, 3) +
                                        "（" + std::to_string(frame_w_) + "×" + std::to_string(frame_h_) + "）");
        }
    }

    void load_calibration_assets(int w, int h) {
        if (const auto prof = store_.load_profile(w, h); prof.has_value()) {
            nav_.apply_device_profile(*prof);
            detail::emit_info(ctx_, "已加载六池设备校准剖面（" + std::to_string(w) + "×" + std::to_string(h) +
                                        "，ppd=" + format_fixed(nav_.ppd(), 3) + "）");
        }
    }

    void maybe_report_efficiency(bool is_final = false) {
        if (cfg_.route_only) return;
        if (is_final) {
            sync_async_settlement(/*drain_all=*/true);
        } else {
            sync_async_settlement(/*drain_all=*/false);
        }
        const double now_s = ctx_.clock->now_s();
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
        station_left_raised_ = false;
        station_single_walled_ = false;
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
        const double backoff = route_.recovery_backoff_s();
        detail::emit_warn(ctx_, "六池自动恢复第 " + std::to_string(route_.stalled_failures()) +
                                    " 次（" + reason + "），已松开触控，等待 " + format_fixed(backoff, 1) + "s 后复查");
        return internal::sleep_checked(ctx_, backoff, deadline_s_);
    }

    Result<bool> run_recovery_restore() {
        PETIT_OP_SPAN(common::OpCategory::Navigation, "six_pond_recovery");
        const auto cap = internal::capture_six_frame(ctx_, true);
        if (!cap.ok) return Result<bool>::failure(cap.error);

        // 先通过本仓 L2 弹窗/断网守卫清理可能遮挡
        const auto g = detail::guard_pond_patrol_overlay(
            ctx_, stick_, cap.raw.view(), popup_state_, /*allow_blurred_rod_hint=*/true,
            nullptr, &overlay_guard_, &dialogue_service_);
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
        // 若失位发生在带右池 +26° 预偏角期间，先原地回正镜头使白线网格重新入画，避免恢复搜点连续读角失败。
        if (station_yaw_bias_deg_ > 5.0) {
            const double unwind = station_yaw_bias_deg_;
            station_yaw_bias_deg_ = 0.0;
            (void)nav_.burst_yaw(-unwind * nav_.ppd(), /*resume_move=*/false);
            (void)internal::sleep_checked(ctx_, 0.070, deadline_s_);
        }

        // 1) 原地两次复核
        const auto& cur_st = route_.current_station();
        const auto& nxt_st = route_.next_station();
        for (int attempt = 0; attempt < 2; ++attempt) {
            const auto c = internal::capture_six_frame(ctx_, true);
            if (!c.ok) return Result<bool>::failure(c.error);
            if (nav_.verify_station(cur_st, route_.leg(), c.raw.view(), c.norm_720.view())) {
                return Result<bool>::success(true);
            }
            if (nav_.verify_station(nxt_st, route_.leg() + 1, c.raw.view(), c.norm_720.view())) {
                (void)route_.advance_leg();
                return Result<bool>::success(true);
            }
            if (attempt == 0 && !internal::sleep_checked(ctx_, 0.15, deadline_s_)) {
                return Result<bool>::failure("手动停止");
            }
        }

        // 2) 压顶俯视 + 网格角回正 + 沿路走向墙角 + 四方向 90° 搜点
        (void)nav_.pitch_to_top_down(/*initial=*/true);
        const auto t0 = nav_.turn_degrees(0.0);
        if (!t0.ok()) {
            // 网格线暂时不可见时小转 15° 换视野
            (void)nav_.burst_yaw(15.0 * nav_.ppd(), /*resume_move=*/false);
            return Result<bool>::failure("搜点时暂未见路面网格线");
        }
        const auto walk = nav_.walk_to_corner_for_recovery(cur_st, nxt_st, route_.leg());
        if (walk.stopped) return Result<bool>::failure("手动停止");
        if (walk.found) {
            if (walk.advance_step == 1) {
                (void)route_.advance_leg();
            }
            detail::emit_info(ctx_, "沿路恢复已两帧确认 " + std::string(route_.current_station().name));
            return Result<bool>::success(true);
        }

        for (int dir = 0; dir < 4; ++dir) {
            const auto c = internal::capture_six_frame(ctx_, true);
            if (!c.ok) return Result<bool>::failure(c.error);
            if (nav_.verify_station(cur_st, route_.leg(), c.raw.view(), c.norm_720.view())) {
                return Result<bool>::success(true);
            }
            if (nav_.verify_station(nxt_st, route_.leg() + 1, c.raw.view(), c.norm_720.view())) {
                (void)route_.advance_leg();
                return Result<bool>::success(true);
            }
            if (dir < 3) {
                if (auto tr = nav_.turn_degrees(90.0); !tr.ok()) {
                    return Result<bool>::failure(tr.error);
                }
            }
        }
        return Result<bool>::failure("四方向搜点未确认钓位，松杆等待后换向重试");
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
            const auto post_yaw = estimate_pair_grid_yaw(post.norm_720.view());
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

    // 统一四路检鱼（扫描 / 瞄准全图 / 瞄准局部裁剪 / 释放复核）的目标池边界校验：
    // - Turbo 单池 A1/B1 未微转前严格拦截右侧绿墙与蓝地砖（fx > 595）；微转后池水右移 ~60px 放宽至 660；
    // - Turbo 左池 A3/B3 前岸绿砖唇位于 y>=402（跨 11 轮仅 2/12=16.7%）；抬高左池（cov.left<85%）后岸为 55px 混凝土斜墙（y<=158，跨 15 轮 0/14=0%），低左池不受影响。
    bool fish_in_active_pond(std::string_view pond_id, double cx_720, double cy_720) const noexcept {
        if (!fish_belongs_to_pond_biased(pond_id, cx_720, cy_720)) {
            return false;
        }
        if (cfg_.six_pond_turbo_v4) {
            const auto side = target_side_for_pond(pond_id);
            if (side == std::optional<int>(0)) {
                // 带右绿墙单池（到站未微转 cov.left<88%，probe_a2_real 实测绿墙 x=555）经 -136° 左微转右移 +60px 后
                // 初始 x>=471 跨 180 分钟 0/9=0% 全部拖红撞墙；宽敞单池（cov>=88%）保持原 595/660。
                const double max_single_x =
                    station_single_walled_ ? (station_pivoted_ ? 545.0 : 472.0)
                                           : (station_pivoted_ ? 660.0 : 595.0);
                if (cx_720 > max_single_x) {
                    return false;
                }
            } else if (side == std::optional<int>(-1)) {
                if (cy_720 >= 402.0) {
                    return false;
                }
                if (station_left_raised_ && cy_720 <= 158.0) {
                    return false;
                }
            } else if (side == std::optional<int>(1) && station_yaw_bias_deg_ > 5.0) {
                // +37° 右池跨 160 分钟实测：x > 812 落入右瀑布实墙（0/3=0%），y >= 405 落入角色脚边/前绿墙（0 次命中）。
                if (cx_720 > 812.0 || cy_720 >= 405.0) {
                    return false;
                }
            }
        }
        return true;
    }

    // 抛竿前左摇杆面向微转（严格避开双池正前方 -90° 砖砌中隔墙），让初始浮漂直接落入目标池中心纯水域；
    // 同池连钓且目标朝向差 <=24° 时直接跳过（0ms）。
    void pre_cast_body_pivot(std::string_view pond_id,
                             const Point& target_pt,
                             const Point& feet_pt,
                             bool force_strong_shore_hug) {
        const bool pool_changed = (last_cast_pond_ != pond_id);
        const double dx = static_cast<double>(target_pt.x - feet_pt.x);
        const double dy = static_cast<double>(target_pt.y - feet_pt.y);
        if (std::hypot(dx, dy) < 8.0) {
            return;
        }
        const double raw_ang = std::atan2(dy, dx);
        const auto side = target_side_for_pond(pond_id);
        double lo_ang = -0.82 * kPi;
        double hi_ang = -0.71 * kPi;
        // 左池为空时纯转镜 +37°（!station_pivoted_）角色等效朝向 -127°，首拍需一步到位用强转（-68.4°/0.62/195ms）
        // 避免 150ms@0.56/-50.4° 转角偏短起手红（消除 R28 全程 3 次失败中的 2 次：row 27 & row 811）。
        const bool pure_bias_first_pivot = (station_yaw_bias_deg_ > 5.0) && !station_pivoted_;
        if (!side.has_value() || *side == 0) {
            // 单池（A1/B1，side==0）：R26(9/10) / R28(A1 3/3) 黄金区间 [-144°, -136°]；失败重瞄收紧至 -138°。
            lo_ang = -0.80 * kPi;
            hi_ang = force_strong_shore_hug ? (-0.767 * kPi) : (-0.755 * kPi);
        } else if (*side < 0) {
            // 双池左池（A3/B3，side==-1）：R20(12/12) / R28(14/14) 100% 黄金区间 [-144°, -140°]。
            lo_ang = -0.80 * kPi;
            hi_ang = -0.778 * kPi;
        } else if (station_yaw_bias_deg_ > 5.0) {
            // 右池（A2/B2）已顺时针预偏 +37°：保留 R28/R35 零左顶边左界 -97.2°（-0.54π），
            // 右界统一封死至 -68.4°（-0.38π）避免 -50.4° 令 B2 右缘鱼落入 pos=(776,304) 撞右墙起手红（修 R35 row 1096）。
            lo_ang = -0.54 * kPi;
            hi_ang = -0.38 * kPi;
        } else {
            // 未预偏右池（A2/B2）：严禁指向正前隔墙，锁定右前水体 [-76°, -32°]
            lo_ang = -0.42 * kPi;
            hi_ang = -0.18 * kPi;
        }
        // 左池切右池（A3->A2 / B3->B2）：bias>5° 右界封死至 -68.4° 防撞右墙；
        // bias=0° 保持左界 -50°（R28 5/5=100%），右界放至 -34.2°（-0.19π）消除前右鱼 (790,394) 擦前砖唇（R37 row 935）。
        const bool cross_divider_to_right =
            pool_changed && !last_cast_pond_.empty() && side == std::optional<int>(1);
        const bool cross_divider_unbiased = cross_divider_to_right && (station_yaw_bias_deg_ <= 5.0);
        const double desired_ang =
            cross_divider_to_right
                ? (cross_divider_unbiased ? std::clamp(raw_ang, -0.278 * kPi, -0.19 * kPi)
                                          : std::clamp(raw_ang, -0.44 * kPi, -0.38 * kPi))
                : std::clamp(raw_ang, lo_ang, hi_ang);
        // 24° 朝向差即可令初始浮漂横向偏移 200~280px 导致右池连钓顶边（R25 row 799 / R26 row 772 / R27 row 48）；
        // 收紧同池免微转容差至 0.18 rad (~10°)，仅目标方位几乎不变时才跳过微转。
        if (!force_strong_shore_hug && station_pivoted_ && !pool_changed &&
            std::abs(desired_ang - last_pivot_ang_) <= 0.18) {
            return;
        }
        const bool single_pool = (!side.has_value() || *side == 0);
        const bool left_pool = (side == std::optional<int>(-1));
        const double mag = cross_divider_to_right
                               ? 0.65
                               : ((force_strong_shore_hug || single_pool || pure_bias_first_pivot)
                                      ? 0.62
                                      : (left_pool ? 0.60 : 0.56));
        const double dur_s =
            cross_divider_unbiased
                ? 0.265
                : (cross_divider_to_right
                       ? 0.220
                       : (single_pool
                              ? (force_strong_shore_hug ? 0.175 : 0.195)
                              : (force_strong_shore_hug
                                     ? 0.205
                                     : (pure_bias_first_pivot ? 0.195 : (left_pool ? 0.175 : 0.150)))));
        const double settle_s = cross_divider_to_right
                                    ? 0.065
                                    : ((force_strong_shore_hug || single_pool) ? 0.050 : 0.036);
        if (stick_.step_move(desired_ang, mag, dur_s, /*release_after=*/true)) {
            station_pivoted_ = true;
            last_pivot_ang_ = desired_ang;
            last_cast_pond_ = std::string(pond_id);
            nav_.log_debug("turbo_pivot pond=" + std::string(pond_id) +
                           " ang=" + format_fixed(desired_ang * 180.0 / kPi, 1) +
                           "° mag=" + format_fixed(mag, 2) +
                           " dur=" + format_fixed(dur_s * 1000.0, 0) + "ms" +
                           (force_strong_shore_hug ? " (strong)" : (cross_divider_to_right ? " (cross)" : "")));
            (void)internal::sleep_checked(ctx_, settle_s, deadline_s_);
        }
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

        const InlandWaterLightingInfo light =
            classify_inland_water_lighting(raw_frame, scene.water.mask_small.view());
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
                          " bias=" + format_fixed(station_yaw_bias_deg_, 0) + "°" +
                          " light=" + std::string(inland_lighting_to_tag(light.lighting)) +
                          "(" + format_fixed(light.mean_b, 0) + "," + format_fixed(light.mean_g, 0) + "," +
                          format_fixed(light.mean_r, 0) + ") " +
                          describe_boxes(raw_boxes, "p1");
        if (light.lighting != InlandWaterLighting::Normal) {
            const Image norm_img = normalize_inland_water_for_fish_det(raw_frame, light.lighting);
            if (!norm_img.empty()) {
                const auto norm_boxes = ai_.fish_det->detect_with_ocean_mask(
                    norm_img.view(), scene.water.mask_small.view(), {}, 0.12, 0.15, 0.45, true, roi_opts);
                msg += " " + describe_boxes(norm_boxes, "p2_norm");
            }
        }
        emit_six_trace(msg);
    }

    // 观测当前池的可抛鱼影（复用本仓 inland_seg_v7 + detect_inland_pond_fish_shadows + 分池几何边界过滤）。
    struct PondScanOutcome {
        bool ok = false;
        bool water_unclear = false;
        std::vector<FishShadow> targets;
        detail::PondSceneSegment scene;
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
                                      const detail::PondSceneSegment* reuse_scene = nullptr) {
        PondScanOutcome res{};
        const auto& station = route_.current_station();
        res.scene = (reuse_scene != nullptr && !reuse_scene->water.mask_small.empty())
                        ? *reuse_scene
                        : nav_.segment_water(raw_frame);
        res.water_px = res.scene.water_px;
        const auto cov = compute_station_water_fractions(res.scene.water.mask_small.view(), station);
        res.cov_left = cov.left;
        res.cov_right = cov.right;
        if (station_yaw_bias_deg_ <= 5.0 && target_side_for_pond(pond_id) == std::optional<int>(-1)) {
            station_left_raised_ = (cov.left < 0.85);
        } else if (!station_pivoted_ && target_side_for_pond(pond_id) == std::optional<int>(0)) {
            station_single_walled_ = (cov.left < 0.88);
        }

        if (station_yaw_bias_deg_ > 5.0 && target_side_for_pond(pond_id) == std::optional<int>(1)) {
            // 镜头已顺时针预偏对准 2 号池：白线角点移出原位，按有效水面像素校验水体清晰度。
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
            if (!is_pond_water_ok(norm_720, station, pond_id, cov, /*reel=*/false)) {
                res.water_unclear = true;
                res.error = std::string(station.name) + " 暂未确认 " + std::string(pond_id) + " 水面";
                emit_six_trace("[SIX][SCAN] st=" + std::string(station.name) + " pond=" + std::string(pond_id) +
                               " bias=" + format_fixed(station_yaw_bias_deg_, 0) + "° water_ok=0 wpx=" +
                               std::to_string(res.water_px) + " cov=(" + format_fixed(cov.left * 100.0, 0) + "%," +
                               format_fixed(cov.right * 100.0, 0) + "%)");
                return res;
            }
        }

        InlandPondFishDetectOptions dopts{};
        dopts.use_onnx = cfg_.use_onnx;
        dopts.target_quality = cfg_.target_quality;
        // 下调至 0.24/0.25 捞回暗夜低对比度鱼群，同时高于 0.23 任务文字误检噪底；
        // score < 0.50 的检出恒走双帧独立确认（match_pond_fish），确保零单帧噪点误抛。
        dopts.conf_fish = 0.24;
        dopts.conf_gold = 0.25;
        // Turbo 模式仅剔除 y < 90 极端顶壁带，不误滤 A1/B1 上缘有效鱼影。
        dopts.min_y_720 = cfg_.six_pond_turbo_v4 ? 90.0 : 65.0;
        dopts.max_y_720 = 460.0;
        auto raw_hits = detect_inland_pond_fish_shadows(
            raw_frame, *ctx_.mapper, res.scene.water, ai_.fish_det, ctx_.fish_detector, dopts);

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
        // 邻池暗夜/夕阳补检兜底：若双池中邻池已有亮鱼导致 detect_inland_pond_fish_shadows 跳过二次光照归一化，
        // 而当前目标池 0 鱼且画面处于暗夜/夕阳光照，补跑一次 confirming=true 确保当前池同样享受暗夜增强。
        if (!raw_hits.empty() && !has_any_in_pool(raw_hits) && cfg_.use_onnx &&
            !res.scene.water.mask_small.empty()) {
            const auto light = classify_inland_water_lighting(raw_frame, res.scene.water.mask_small.view());
            if (light.lighting != InlandWaterLighting::Normal) {
                dopts.confirming = true;
                raw_hits = detect_inland_pond_fish_shadows(
                    raw_frame, *ctx_.mapper, res.scene.water, ai_.fish_det, ctx_.fish_detector, dopts);
            }
        }
        res.raw_count = static_cast<int>(raw_hits.size());

        const double now_s = ctx_.clock->now_s();
        auto& active_skips = active_skip_zones(pond_id);
        // 清理过期跳过区
        active_skips.erase(std::remove_if(active_skips.begin(), active_skips.end(),
                                          [now_s](const SkipZoneEntry& e) { return e.until_s <= now_s; }),
                           active_skips.end());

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
            if (!fish_in_active_pond(pond_id, fx, fy)) {
                ++res.drop_bounds;
                append_brief(fx, fy, f.score, f.is_gold, "bounds");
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
            bool skipped = false;
            for (const auto& sz : active_skips) {
                if (std::hypot(fx - sz.cx_720, fy - sz.cy_720) <= kSkipZoneRadius720) {
                    skipped = true;
                    break;
                }
            }
            if (!skipped) {
                res.targets.push_back(f);
                append_brief(fx, fy, f.score, f.is_gold, "ok");
            } else {
                ++res.drop_skip_zone;
                append_brief(fx, fy, f.score, f.is_gold, "skip");
            }
        }
        const Point feet = ctx_.mapper->map_pt_720(640.0, 450.0);
        sort_inland_fish_shadows(res.targets, feet, cfg_.target_quality, ctx_.mapper->scale());
        // Turbo 多鱼优先级：将贴近角色脚边/蘑菇帽遮挡区（y>355 且 x∈[560,820]）与 +37° 右瀑布贴岸区（x>820）
        // 的鱼排到开阔水体鱼之后，避免首竿误入帽下或右瀑布红区（仅剩该鱼时仍正常垂钓，不漏钓）。
        if (cfg_.six_pond_turbo_v4 && res.targets.size() >= 2u) {
            std::stable_partition(res.targets.begin(), res.targets.end(), [&](const FishShadow& f) {
                const double fx = static_cast<double>(f.cx) * sx;
                const double fy = static_cast<double>(f.cy) * sy;
                const bool near_hat = (fy > 355.0 && fx >= 560.0 && fx <= 820.0);
                const bool near_right_waterfall = (station_yaw_bias_deg_ > 5.0 && fx > 820.0);
                return !near_hat && !near_right_waterfall;
            });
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
        if (res.targets.empty()) {
            log_empty_pond_raw_diag(pond_id, raw_frame, res.scene, dopts.min_y_720, dopts.max_y_720,
                                    dopts.conf_fish, dopts.conf_gold);
        }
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

        bool need_strong_pivot = false;
        bool just_yaw_assisted = false;
        std::optional<std::pair<double, double>> last_failed_tgt_720;
        int same_tgt_fail_streak = 0;
        bool same_tgt_saw_invalid = false;
        detail::PondSceneSegment cached_empty_scene{};
        const bool turbo = cfg_.six_pond_turbo_v4;
        const CastStrategy eff_strat = effective_cast_strategy();

        // 仅当开启独立开关 SixPond_TurboCastV4 时，通过线程局部 ScopedPondHotTuningProfile 注入六池专属 4.0 极速参数，
        // 离开当前池作用域自动还原，对其他所有钓鱼任务零影响。
        PondHotTuningProfile turbo_hot = active_pond_hot_tuning();
        if (turbo) {
            turbo_hot.cast_hold_before_drag_s = 0.11;
            // 分池首跳阻尼与真实增益带锚定（R28 总冠军黄金配置：43/46=93.5%，0 顶边，A1/A3/B2/B3 全 100%）：
            // - 右池 A2/B2 (+37°)：首跳 0.85 + cap=0.75（锚定 [58%, 86%]）；
            // - 单池 A1/B1：首跳 0.72 + cap=1.00（锚定 [78%, 115%]）；
            // - 左池 A3/B3：首跳 0.74 + cap=0.85（锚定 [66%, 98%]）。
            const auto pond_side = target_side_for_pond(pond_id);
            turbo_hot.first_jump_frac_override =
                (pond_side.has_value() && *pond_side == 1)
                    ? 0.85
                    : ((pond_side.has_value() && *pond_side == 0) ? 0.72 : 0.74);
            turbo_hot.v040_inflight_fresh_s = 0.09;
            // R10/R14/R28 冠军拍频：42/34ms 贴合 30fps，沿用默认实线收心门控（46/24/58/62）保持零等咬超时。
            turbo_hot.aim_min_loop_period_ms = 42.0;
            turbo_hot.cold_gain_prior_cap =
                (pond_side.has_value() && *pond_side == 1)
                    ? 0.75
                    : ((pond_side.has_value() && *pond_side == 0) ? 1.00 : 0.85);
            turbo_hot.solid_confirm_sleep_ms = 34.0;
            turbo_hot.allow_outer_solid_frame1_seed = true;
            turbo_hot.verify_max_passes = 4;
        }
        std::optional<ScopedPondHotTuningProfile> turbo_scope;
        if (turbo) {
            turbo_scope.emplace(&turbo_hot);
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

            const auto cap = internal::capture_six_frame(ctx_, true);
            if (cap.stopped) return LoopExit::Stopped;
            if (!cap.ok) {
                last_lost_reason_ = cap.error;
                return LoopExit::Lost;
            }

            // 弹窗/来电/断网/背包满/体力检查（全部复用本仓 L2/fishing_core 底座）
            const auto guard = detail::guard_pond_patrol_overlay(
                ctx_, stick_, cap.raw.view(), popup_state_, /*allow_blurred_rod_hint=*/true,
                nullptr, &overlay_guard_, &dialogue_service_);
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

            if (fishing_core::check_bag_full(ctx_, cap.raw.view(), &last_bag_ocr_s_, 3.0)) {
                finish_fatal("BAG_FULL", "检测到背包已满，已安全停止六池钓鱼");
                return LoopExit::Fatal;
            }

            // Turbo 补食成功后留 3.5s 冷却窗：游戏内「体力不足」提示吐司淡出需 ~1.5-2.5s，
            // 避免 30ms 极速连拍立刻复扫到残留旧吐司触发二次强制补食导致满饱弹窗或快捷栏隐藏误熔断（R30/R31）。
            if (cfg_.auto_eat && (ctx_.clock->now_s() - last_ate_ok_s_) >= 3.5) {
                bool ate = false;
                if (!fishing_core::ensure_patrol_stamina_ok(
                        ctx_, stick_, cap.raw.view(), cfg_.auto_eat, out_.eat_attempts, &ate,
                        cfg_.auto_refill_food_bag)) {
                    finish_fatal("OUT_OF_STAMINA", "体力耗尽且无法补食，已安全停止六池钓鱼");
                    return LoopExit::Fatal;
                }
                if (ate) {
                    last_ate_ok_s_ = ctx_.clock->now_s();
                    continue;
                }
            }

            // 第一帧观测鱼影：首拍后（可能正值进站减速/收鱼淡出）复查时绝不复用旧水体掩膜，确保获得静止清晰水面分割；
            // 同站刚从空池 3 号池切到 2 号池（0 抛竿且 bias==0°）时可复用 1ms 前刚分割好的同站静止水体掩膜省 ~25ms。
            const detail::PondSceneSegment* empty_reuse =
                (turbo && scans_count == 0 && station_yaw_bias_deg_ < 5.0 &&
                 !station_reuse_scene_.water.mask_small.empty())
                    ? &station_reuse_scene_
                    : ((turbo && empty_streak >= 2 && !just_yaw_assisted && !cached_empty_scene.water.mask_small.empty())
                           ? &cached_empty_scene
                           : nullptr);
            const auto scan1 = scan_pond_targets(pond_id, cap.raw.view(), cap.norm_720.view(), empty_reuse);
            station_reuse_scene_ = {};
            ++scans_count;
            max_raw_seen = std::max(max_raw_seen, scan1.raw_count);
            max_vis_seen = std::max(max_vis_seen, scan1.visible_count);
            last_scan = scan1;
            has_last_scan = true;
            if (scan1.water_unclear) {
                cached_empty_scene = {};
                if (++water_dropouts >= 2) {
                    log_pond_leave("water_unclear", "水面异常（转入自动恢复）");
                    last_lost_reason_ = scan1.error;
                    return LoopExit::Lost;
                }
                (void)internal::sleep_checked(ctx_, 0.15, deadline_s_);
                continue;
            }
            water_dropouts = 0;
            if (scan1.targets.empty()) {
                cached_empty_scene = scan1.scene;
                // Turbo 同样要求至少 2 帧确认空池（间隔 45ms > 1.3 帧@30fps，仅空池触发，有鱼 0ms 额外开销），
                // 彻底根治并发换位到站减速帧或收鱼 30ms 结算淡出帧的单帧误弃。
                const int empty_limit = turbo ? 2 : 3;
                if (++empty_streak >= empty_limit) {
                    if (out_.casts_attempted == start_casts && station_yaw_bias_deg_ < 5.0 &&
                        !scan1.scene.water.mask_small.empty()) {
                        station_reuse_scene_ = scan1.scene;
                    }
                    log_pond_leave("empty", (out_.total_catches > start_catches) ? "清空" : "空池离池");
                    return LoopExit::Completed;
                }
                (void)internal::sleep_checked(ctx_, turbo ? 0.045 : 0.13, deadline_s_);
                continue;
            }
            cached_empty_scene = {};
            just_yaw_assisted = false;

            // 六池 4.0 特调：仅当右侧 2 号池鱼影真正靠右屏缘（x >= 780，且非左下角近帽区 y > 330 && x < 840）时
            // 才顺时针预偏转 +37° 将 2 号池拉至屏幕正中；在多指后端下同步并发左摇杆预转体至 -63° 越过中隔堤，
            // 把 310ms 串行转体压缩至 0ms，并借 55ms+扫描（共 ~100ms）完成彻底停稳。
            if (turbo && station_yaw_bias_deg_ < 5.0 &&
                target_side_for_pond(pond_id) == std::optional<int>(1)) {
                // R20/R28 实证（A2+B2 24/26=92.3%，0 顶边）：仅当前优先目标 targets.front() 真正靠右（fx >= 780）才顺时针 +37°，
                // 严禁把近左鱼提前甩出左界引发 250~300px 长左拖顶边（R26 教训）。
                const double top_fx_720 =
                    static_cast<double>(scan1.targets.front().cx) * frame_scale_to_720_x(cap.raw.view());
                const double top_fy_720 =
                    static_cast<double>(scan1.targets.front().cy) * frame_scale_to_720_y(cap.raw.view());
                if (top_fx_720 >= 780.0 && !(top_fy_720 > 375.0 && top_fx_720 < 820.0)) {
                    constexpr double kRightPoolYawBiasDeg = 37.0;
                    // R18 实证：仅当左侧池刚钓过（station_pivoted_==true）时并发转体才 100% 落入 pos=(743~759)；
                    // 若左池为空（刚到站 ~130ms），并发推杆会被到站刹停窗口吞掉并被 +37° 镜头反甩至左侧 pos=(478~499) 顶边，
                    // 故此时仅纯转镜并交由后续 pre_cast_body_pivot 精准转向右池。
                    const bool concurrent_pivot = stick_.is_multitouch() && station_pivoted_;
                    if (concurrent_pivot) {
                        (void)stick_.push(-0.35 * kPi, 0.62);
                    }
                    const bool yaw_ok = nav_.burst_yaw(kRightPoolYawBiasDeg * nav_.ppd(), /*resume_move=*/concurrent_pivot);
                    if (concurrent_pivot) {
                        stick_.release_move(TouchReleaseReason::Interact);
                    }
                    if (yaw_ok) {
                        station_yaw_bias_deg_ = kRightPoolYawBiasDeg;
                        if (concurrent_pivot) {
                            station_pivoted_ = true;
                            last_pivot_ang_ = -0.39 * kPi; // 旋转后等效面向 -70° 右池水心
                            last_cast_pond_ = std::string(pond_id);
                        } else {
                            station_pivoted_ = false;
                        }
                        just_yaw_assisted = true;
                        nav_.log_debug("turbo_right_pool_yaw_assist +" +
                                       format_fixed(kRightPoolYawBiasDeg, 0) + "° fx=" +
                                       format_fixed(top_fx_720, 0) +
                                       (concurrent_pivot ? " (concurrent_pivot)" : ""));
                        (void)internal::sleep_checked(ctx_, 0.055, deadline_s_);
                        continue;
                    }
                }
            }

            // 静止高置信鱼影（>=0.50）在六池 4.0 特调下跳过二次确认直入瞄准；
            // 低置信暗夜鱼影（0.24..0.49）与普通模式均强制双帧独立匹配，杜绝单帧噪点误抛。
            FishShadow target{};
            detail::PondSceneSegment active_scene = scan1.scene;
            int visible_count = scan1.visible_count;
            Image confirm_raw_for_scale = cap.raw;
            const bool skip_confirm = turbo && scan1.targets.front().score >= 0.50;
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
                    cfg_.fast_aim ? &scan1.scene : nullptr);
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
                    if (++empty_streak >= (turbo ? 2 : 3)) {
                        log_pond_leave("confirm_miss", "双帧匹配落空离池");
                        return LoopExit::Completed;
                    }
                    continue;
                }
                empty_streak = 0;
                target = *matched;
                active_scene = scan2.scene;
                visible_count = scan2.visible_count;
                confirm_raw_for_scale = cap2.raw;
            }
            ++sub_out_.fish_sighted;

            // 执行移动端闭环瞄准抛竿 + 等咬收线结算
            const Point target_pt{target.cx, target.cy};
            const Point feet_pt = ctx_.mapper->map_pt_720(640.0, 450.0);

            if (turbo) {
                pre_cast_body_pivot(pond_id, target_pt, feet_pt, need_strong_pivot);
                need_strong_pivot = false;
            }

            // 瞄准期实时检鱼：零拷贝复用当前池水体掩膜，避免每拍整图 2.76MB 归一化与重复白线/Canny 校验。
            auto live_detect = [&](const ImageView& live_fv) -> std::vector<FishShadow> {
                if (turbo) {
                    InlandPondFishDetectOptions dopts{};
                    dopts.use_onnx = cfg_.use_onnx;
                    dopts.target_quality = cfg_.target_quality;
                    dopts.conf_fish = 0.25;
                    dopts.conf_gold = 0.25;
                    dopts.min_y_720 = 65.0;
                    dopts.max_y_720 = 465.0;
                    const auto hits = detect_inland_pond_fish_shadows(
                        live_fv, *ctx_.mapper, active_scene.water, ai_.fish_det, ctx_.fish_detector, dopts);
                    const double lsx = frame_scale_to_720_x(live_fv);
                    const double lsy = frame_scale_to_720_y(live_fv);
                    std::vector<FishShadow> out_hits;
                    out_hits.reserve(hits.size());
                    for (const auto& f : hits) {
                        if (fish_in_active_pond(pond_id, static_cast<double>(f.cx) * lsx,
                                                static_cast<double>(f.cy) * lsy) &&
                            matches_target_quality(f, cfg_.target_quality)) {
                            out_hits.push_back(f);
                        }
                    }
                    return out_hits;
                }
                const Image live_720 = normalize_frame_to_720(live_fv);
                const auto ls = scan_pond_targets(pond_id, live_fv, live_720.view(), &active_scene);
                return ls.targets;
            };
            auto auth_release = [&](const ImageView& auth_fv, Point bobber_pt) -> bool {
                const double bx = static_cast<double>(bobber_pt.x) * frame_scale_to_720_x(auth_fv);
                const double by = static_cast<double>(bobber_pt.y) * frame_scale_to_720_y(auth_fv);
                return fish_in_active_pond(pond_id, bx, by);
            };

            // 裁剪局部检鱼回调（供 verify2 / ONNX 局部重锚零全图重检）+ 透传缓存水域掩膜（供撤竿干岸精确定向），
            // 并套一层当前池边界过滤，防止局部裁剪跨中隔墙锁到邻池鱼或单池右缘蓝地砖误报。
            LocalFishDetectFn local_detect_fn{};
            const ImageView water_mask_small =
                !active_scene.water.mask_small.empty() ? active_scene.water.mask_small.view() : ImageView{};
            if (turbo && cfg_.use_onnx && ai_.fish_det != nullptr && ai_.fish_det->ready() && !water_mask_small.empty()) {
                LocalFishCropFilterOptions fopts{};
                fopts.min_y_720 = 65.0;
                fopts.max_y_720 = 470.0;
                fopts.conf_fish = 0.22;
                fopts.conf_gold = 0.22;
                fopts.pond_circular_joystick = true;
                auto raw_local_fn = make_water_mask_local_fish_detect_fn(
                    *ctx_.mapper, water_mask_small, ai_.fish_det, cfg_.target_quality, {}, 24.0, fopts);
                local_detect_fn = [this, pond_id, raw_local_fn = std::move(raw_local_fn)](
                                      const ImageView& fv, const Rect& roi) -> std::vector<FishShadow> {
                    auto hits = raw_local_fn(fv, roi);
                    const double lsx = frame_scale_to_720_x(fv);
                    const double lsy = frame_scale_to_720_y(fv);
                    std::vector<FishShadow> out_hits;
                    out_hits.reserve(hits.size());
                    for (const auto& f : hits) {
                        if (fish_in_active_pond(pond_id, static_cast<double>(f.cx) * lsx,
                                                static_cast<double>(f.cy) * lsy)) {
                            out_hits.push_back(f);
                        }
                    }
                    return out_hits;
                };
            }

            const int casts_before = out_.casts_attempted;
            const int catches_before = out_.total_catches;
            // Turbo 瞄准窗放宽至 3.0s（正常 0.5~0.9s 命中 0 开销，避免远鱼刚贴近鱼心 31px 就被 2.0s 掐断撤竿）。
            const double aim_window_s = turbo ? 3.0 : resolve_aim_window_default_s(eff_strat);
            const AimCastOutcome aim = aim_and_cast_reticle_guarded(
                ctx_, target_pt, /*fallback_hold_s=*/turbo ? 0.14 : 0.35,
                aim_window_s,
                /*strict_hit=*/true, /*cancel_down=*/true, OceanSide::None,
                /*guard_competitor=*/false, water_mask_small, live_detect, std::nullopt,
                eff_strat, local_detect_fn, auth_release, cfg_.use_onnx, feet_pt);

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
                    // 刚补食成功 <3.5s 内体力恢复动画尚在回涨，忽略 aim_hunger_zero 瞬态残留避免二次强制补食弹出满饱框（R39）。
                    (void)internal::sleep_checked(ctx_, 0.25, deadline_s_);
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

            if (aim.cast_released && aim.hit_fish) {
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

                // R10 冠军实测：沿用 fishing_wait_bite 默认 7.5s 碰钩静默兜底（0.0），
                // 配合默认 46/24px 实线收心门控实现 95.8% 上鱼率且空竿及时 7.5s 撤竿不白等 11.5s。
                const double post_wait_s = turbo ? 0.03 : 0.45;
                const double knock_silence_s = 0.0;
                const auto reel_outcome = fishing_core::run_one_bite_and_reel(
                    ctx_, core_cfg, illum_cache_, sub_out_, last_call_check_s_,
                    nullptr, deadline_s_, aim.final_bobber, &pstats_, target.is_gold,
                    /*strict_pond_result=*/true, /*already_bitten=*/false,
                    /*allow_visual_toast_fallback=*/true, post_wait_s,
                    cfg_.fast_bite, ImageView{}, {}, knock_silence_s);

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
                    failures = 0;
                    need_strong_pivot = false;
                    last_failed_tgt_720.reset();
                    same_tgt_fail_streak = 0;
                    same_tgt_saw_invalid = false;
                    funnel_.record_catch();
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
                    active_skip_zones(pond_id).push_back(SkipZoneEntry{
                        static_cast<double>(target.cx) * frame_scale_to_720_x(confirm_raw_for_scale.view()),
                        static_cast<double>(target.cy) * frame_scale_to_720_y(confirm_raw_for_scale.view()),
                        ctx_.clock->now_s() + (turbo ? kTurboSkipZoneTtlS : kSkipZoneTtlS),
                    });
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
                        station_pivoted_ = false;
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
                // 同一条鱼首次瞄准失败绝不立刻打入 22s skip_zone，而是触发 strong_pivot 当场补救重试 1 次；
                // 仅连续 2 次失败（或非 Turbo 模式）才拉黑该点位，避免单鱼池因一次瞬时起手偏差直接弃池。
                const bool banish_to_skip = !turbo || (same_tgt_fail_streak >= 2);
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
                               (banish_to_skip ? " -> skip_zone" : " -> retry_strong_pivot"));
                if (turbo) {
                    need_strong_pivot = true;
                }
                ++failures;
                if (banish_to_skip) {
                    // 两连败内任一次命中真实砖角/不可抛红球（inv=1）即写入 180s 长周期跳过区（修 R27 B3 跨 3 圈重撞 5 次）；
                    // 纯瞬态取消/游离（两次均 inv=0）仅作本访 22s 跳过，避免跨圈漏钓正常健康鱼。
                    const double ttl_s =
                        (turbo && same_tgt_saw_invalid) ? kTurboSkipZoneTtlS : kSkipZoneTtlS;
                    active_skip_zones(pond_id).push_back(SkipZoneEntry{
                        fail_x_720,
                        fail_y_720,
                        ctx_.clock->now_s() + ttl_s,
                    });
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
        const auto stand = nav_.stand_at_station(route_.current_station(), route_.leg(), /*trusted_leg=*/false);
        if (!stand.ok()) {
            if (ctx_.should_stop()) return LoopExit::Stopped;
            last_lost_reason_ = stand.error;
            return LoopExit::Lost;
        }
        bool has_prev_leg = false;
        double prev_leg_s = 0.0;
        bool prev_leg_moving = false;
        double cur_yaw_deg = stand.value.yaw_deg;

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
            station_reuse_scene_ = {};
            const auto& station = route_.current_station();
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

            // 跨站右转至下一个正交网格轴并前进至下一站：
            // 若右侧池曾顺时针预偏 +37°，通过 open_loop_pre_yaw_deg=53° 先开环把镜头甩回 0° 正交白线视野；
            // 单池站（a2/b2）若本轮曾向左前微转钓 A1/B1（10 分钟仅约 2~3 次），离站改用原地 90° 转后直行，
            // 避免偏离步道中线时并发斜切直接顶上抬高池绿墙转角触发 12s 超时与连续恢复。
            const auto& dest = route_.next_station();
            const double pre_bias = station_yaw_bias_deg_;
            station_yaw_bias_deg_ = 0.0;
            const double open_loop_deg = (pre_bias > 5.0) ? std::max(0.0, 90.0 - pre_bias) : 0.0;
            const bool allow_travel_food =
                !cfg_.route_only && cfg_.auto_eat && cfg_.travel_food && dest.is_double();
            internal::SixPondNavigator::TransitHookFn hook;
            if (allow_travel_food) {
                hook = [this](const ImageView& raw, const ImageView& norm_720,
                              double elapsed_s, double yaw_deg, double& io_start_s, std::string& fatal_err) {
                    return handle_crossing_travel_food(raw, norm_720, elapsed_s, yaw_deg, io_start_s, fatal_err);
                };
            }
            const bool use_moving_turn =
                cfg_.six_pond_turbo_v4 && !(!station.is_double() && station_pivoted_);
            const auto adv = nav_.advance_to_station(
                station, dest, route_.leg(), hook, 90.0, open_loop_deg, /*turbo_moving_turn=*/use_moving_turn);
            maybe_persist_online_ppd();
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
        metric_guard_.finish(status, reason);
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
    SixPondCalibrationStore& store_;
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
    bool station_left_raised_ = false;
    bool station_single_walled_ = false;
    double last_pivot_ang_ = -kPi * 0.5;
    std::string last_cast_pond_;
    detail::PondSceneSegment station_reuse_scene_{};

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
    detail::FishSessionMetricGuard metric_guard_;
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

    std::filesystem::path fallback_writable;
    if ((ctx.resolver == nullptr || ctx.resolver->overrides_root().empty()) && !ctx.debug_root.empty()) {
        fallback_writable = ctx.debug_root;
    }
    SixPondCalibrationStore store(ctx.resolver, std::move(fallback_writable));

    SixPondFishingSession session(ctx, cfg, stick, nav, ai, store, out);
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
