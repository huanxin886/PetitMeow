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

#include "petit/cast_adaptive_v2.hpp"
#include "petit/cast_calibration.hpp"
#include "petit/common/runtime/op_span.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/common/vision/uid_mask.hpp"
#include "petit/fishing_funnel.hpp"
#include "petit/pitch_control.hpp"
#include "petit/pond.hpp"
#include "petit/services/overlay_guard.hpp"
#include "petit/virtual_joystick.hpp"
#include "../../task_internal.hpp"
#include "../core/fishing_core.hpp"

namespace petit::six_pond {

namespace {

constexpr double kPi = std::numbers::pi;
constexpr double kSkipZoneRadius720 = 60.0;
constexpr double kSkipZoneTtlS = 22.0;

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
    p.cast_strategy = cfg.cast_strategy;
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
    if (current_total_catches - side_start_catches_ + pending >= kMaxCatchesPerSide) {
        return "side";
    }
    if (current_total_catches - visit_start_catches_ + pending >= kMaxCatchesPerPond) {
        return "pond";
    }
    return std::nullopt;
}

int SixPondRouteStateMachine::remaining_room(int current_total_catches,
                                             std::string_view query_pond) const noexcept {
    if (side_char_ == '\0') {
        return kMaxCatchesPerPond;
    }
    const bool same_pond = query_pond.empty() || (query_pond == visit_pond_);
    const int pond_caught = same_pond ? std::max(0, current_total_catches - visit_start_catches_) : 0;
    const int side_caught = std::max(0, current_total_catches - side_start_catches_);
    return std::max(0, std::min(kMaxCatchesPerPond - pond_caught, kMaxCatchesPerSide - side_caught));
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
        stick_.set_calibrated_deg_per_camera_px720(1.0 / ppd_);
    }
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
    double remaining = dx_720;
    while (std::abs(remaining) >= 1.0) {
        if (ctx_.should_stop()) {
            return false;
        }
        const double piece = std::clamp(remaining, -VirtualJoystick::kMaxCameraSegDx720,
                                        VirtualJoystick::kMaxCameraSegDx720);
        if (!stick_.drag_camera(piece, 0.0, 6, 0.018, resume_move)) {
            return false;
        }
        remaining -= piece;
        if (std::abs(remaining) >= 1.0 && !sleep_checked(ctx_, 0.025, deadline_s_)) {
            return false;
        }
    }
    return true;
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

    int stalled = 0;
    int no_motion = 0;
    double probe_x = 0.0;
    double probe_angle = 0.0;

    for (int iter = 0; iter < 52; ++iter) {
        if (ctx_.should_stop()) {
            return Result<Image>::failure("手动停止");
        }
        if (std::abs(remaining) < 0.80) {
            return Result<Image>::success(std::move(cur_720));
        }
        const double cap = (scale_samples_ < 2) ? std::min(260.0, 18.0 * ppd_) : std::min(1560.0, 72.0 * ppd_);
        const double dx = std::clamp(remaining * ppd_, -cap, cap);
        const PolarSignature prev_polar = compute_polar_signature(cur_720.view());
        if (!burst_yaw(dx, resume_move)) {
            return Result<Image>::failure("水平转镜失败");
        }
        if (!sleep_checked(ctx_, (std::abs(dx) > 260.0) ? 0.094 : 0.072, deadline_s_)) {
            return Result<Image>::failure("手动停止");
        }
        auto next_rd = read_heading();
        if (!next_rd.ok) {
            return Result<Image>::failure(next_rd.error);
        }
        cur_720 = std::move(next_rd.norm_720);
        const double b = next_rd.yaw_deg;
        const PolarShiftResult ps = estimate_polar_rotation_shift(prev_polar, compute_polar_signature(cur_720.view()));
        const double predicted = dx / std::max(1.0, ppd_);
        no_motion = (ps.delta_deg == 0 && ps.quality > 0.94 && std::abs(dx) >= 20.0) ? (no_motion + 1) : 0;
        if (no_motion >= 5 && std::abs(remaining) > 2.0) {
            return Result<Image>::failure("连续五次转向后场景未转动，请检查触控授权与前台状态");
        }
        const double change = (ps.quality < 0.27 || std::abs(static_cast<double>(ps.delta_deg) - predicted) > 22.0)
                                  ? predicted
                                  : static_cast<double>(ps.delta_deg);
        const double delta = unwrap_grid_angle(a, b, change, 90.0);
        probe_x += dx;
        probe_angle += delta;
        if (std::abs(probe_angle) > 2.0) {
            const double ratio = probe_x / probe_angle;
            if (ratio >= kMinValidPpd && ratio <= kMaxValidPpd && std::abs(probe_angle) > 6.0) {
                ++scale_samples_;
                double gain = (scale_samples_ <= 2) ? 0.85 : 0.40;
                double measured = ratio;
                if (calibrated_ppd_.has_value()) {
                    measured = std::clamp(measured, 0.95 * (*calibrated_ppd_), 1.05 * (*calibrated_ppd_));
                    gain = 0.08;
                }
                ppd_ = (1.0 - gain) * ppd_ + gain * measured;
                probe_x = 0.0;
                probe_angle = 0.0;
            }
        }
        stalled = (std::abs(delta) < 0.25) ? (stalled + 1) : 0;
        if (stalled >= 4) {
            if (std::abs(remaining) < 1.5) {
                return Result<Image>::success(std::move(cur_720));
            }
            return Result<Image>::failure("水平镜头没有响应");
        }
        remaining -= delta;
        a = b;
    }
    if (std::abs(remaining) > 1.6) {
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
                                      bool log_wait) {
    const double now_s = (ctx_.clock != nullptr) ? ctx_.clock->now_s() : 0.0;
    const auto yaw = estimate_pair_grid_yaw(norm_720);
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
                                                              bool trusted_leg) const {
    if (!station.is_double()) {
        return std::nullopt;
    }
    const auto yaw = estimate_pair_grid_yaw(norm_720);
    if (!yaw.has_value() || std::abs(*yaw) > 2.0 ||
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
        if (std::abs(mark - 600) < 48 || std::abs(mark - 600) > 115) return std::nullopt;
        if (!check_bank_edges(norm_720, station, mark)) return std::nullopt;
        const auto seg = segment_water(raw_frame);
        const auto cov = compute_station_water_fractions(seg.water.mask_small.view(), station);
        if (std::min(cov.left, cov.right) < 0.60) return std::nullopt;
        return static_cast<int>(std::lround(static_cast<double>(mark - 600) / 0.8));
    }
    if (std::abs(corner->yaw - *yaw) > 1.6 || std::abs(corner->y - 647) > 14) {
        return std::nullopt;
    }
    const int offset = corner->x - 794;
    if (std::abs(offset) < 56 || std::abs(offset) > 195) {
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
    if (auto t = turn_degrees(0.0); !t.ok()) {
        return Result<LandingSnapshot>::failure(t.error);
    }
    LandingSnapshot snap{};
    for (int i = 0; i < 4; ++i) {
        const auto cap = capture_six_frame(ctx_, true);
        if (!cap.ok) return Result<LandingSnapshot>::failure(cap.error);
        if (verify_station(station, current_leg, cap.raw.view(), cap.norm_720.view(), &snap, /*log_wait=*/true) ||
            (i == 1 && realign_double_station(station, current_leg, cap.raw.view(), cap.norm_720.view(), trusted_leg, &snap))) {
            return Result<LandingSnapshot>::success(std::move(snap));
        }
        if (!sleep_checked(ctx_, 0.10, deadline_s_)) {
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
                                                                      double pre_turn_deg) {
    PETIT_OP_SPAN(common::OpCategory::Navigation, "six_pond_advance");
    AdvanceOutcome out{};
    detail::emit_info(ctx_, "换位：" + std::string(from_station.name) + " → " + std::string(dest_station.name) +
                                "（面朝" + std::string(dest_station.heading_zh) + "）");

    // 移动端转镜与移动隔离：先安全停步转右 90°，再满推左摇杆前进，兼容单指无障碍与多指 Shizuku 后端
    stop_moving(TouchReleaseReason::SharpTurn);
    if (std::abs(pre_turn_deg) >= 0.5) {
        const auto turned = turn_degrees(pre_turn_deg, /*resume_move=*/false);
        if (!turned.ok()) {
            out.stopped = ctx_.should_stop();
            out.error = turned.error;
            return out;
        }
    }
    if (!keep_moving_forward()) {
        out.stopped = ctx_.should_stop();
        out.error = "启动前进摇杆失败";
        return out;
    }

    double start_s = ctx_.clock->now_s();
    const double earliest_s = dest_station.is_double() ? 1.4 : 0.45;
    double deadline_leg_s = dest_station.is_double() ? 7.5 : 4.0;
    double next_trim_s = 0.45;
    bool retry_used = false;
    int hits = 0;
    LandingSnapshot prev_hit{};
    LandingSnapshot cur_hit{};

    while (!ctx_.should_stop()) {
        if (!sleep_checked(ctx_, 0.045, deadline_s_)) {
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
            (void)keep_moving_forward();
            deadline_leg_s = (ctx_.clock->now_s() - start_s) + (dest_station.is_double() ? 4.5 : 2.5);
            hits = 0;
            continue;
        }

        const auto yaw = estimate_pair_grid_yaw(cap.norm_720.view());
        if (!yaw.has_value() || std::abs(*yaw) > 12.0) {
            hits = 0;
            continue;
        }
        if (std::abs(*yaw) > 1.3 && elapsed >= next_trim_s) {
            const double trim_dx = (*yaw) * ppd_;
            (void)burst_yaw(trim_dx, /*resume_move=*/true);
            next_trim_s = elapsed + 0.32;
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
            !verify_station(dest_station, current_leg + 1, cap.raw.view(), cap.norm_720.view(), &cur_hit)) {
            hits = 0;
            continue;
        }
        if (++hits == 1) {
            prev_hit = cur_hit;
        } else if (hits >= 2) {
            if (frames_visually_distinct(prev_hit.frame_720.view(), cur_hit.frame_720.view())) {
                stop_moving(TouchReleaseReason::Interact);
                out.ok = true;
                out.landing = std::move(cur_hit);
                return out;
            }
            hits = 1;
            prev_hit = cur_hit;
        }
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
    Image prev_road;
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
        if (!sleep_checked(ctx_, std::min(0.15, rem), deadline_s_)) {
            out.stopped = true;
            break;
        }
        const auto cap = capture_six_frame(ctx_, true);
        if (!cap.ok) {
            out.stopped = cap.stopped;
            break;
        }
        if (ctx_.hud_probe != nullptr && !ctx_.hud_probe->is_idle_hud(cap.raw.view(), *ctx_.mapper)) {
            break;
        }
        const auto yaw = estimate_pair_grid_yaw(cap.norm_720.view());
        if (!yaw.has_value() || std::abs(*yaw) > 5.0) {
            break;
        }
        LandingSnapshot hit{};
        int matched_step = -1;
        if (verify_station(cur_station, current_leg, cap.raw.view(), cap.norm_720.view(), &hit)) {
            matched_step = 0;
        } else if (verify_station(next_station, current_leg + 1, cap.raw.view(), cap.norm_720.view(), &hit)) {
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

        // 道路静态检测：走到墙角无法继续前进时尽早停步转入四方向搜点
        const Image road = cap.norm_720.crop(Rect{410, 520, 620, 172});
        if (!prev_road.empty()) {
            const double diff = mean_absdiff_gray(to_gray8(prev_road.view()).view(), to_gray8(road.view()).view());
            steady = (diff < 3.5) ? (steady + 1) : 0;
        }
        prev_road = road;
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
        sm.cast_strategy = detail::cast_strategy_wire_name(cfg_.cast_strategy);
        sm.line_model = (ai_.inland_seg != nullptr && ai_.inland_seg->ready()) ? "v7" : "cv";
        metric_guard_.set_strategy_meta(std::move(sm));
        popup_state_.last_call_check_s = start_s_;
        fp_state_.configure_scheduler(cfg_.footprints_schedule, start_s_);
        last_call_check_s_ = start_s_;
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

        // 2. 加载内置三池标定种子与本机已校准剖面（overrides 覆盖优先）
        load_calibration_assets(first.raw.width(), first.raw.height());

        if (!cfg_.route_only) {
            if (ctx_.hud_probe == nullptr) {
                finish_fatal("MISSING_HUD_PROBE", "缺少 HUD 探针，无法执行双排六池钓鱼");
                return;
            }
            detail::ensure_rod_equipped(ctx_, first.raw.view());
            if (ctx_.should_stop()) {
                finish_stopped();
                return;
            }
        }

        detail::emit_info(ctx_, "启动双排六池顺时针巡回" +
                                    std::string(cfg_.route_only ? "（仅测试寻路一圈）" : "") +
                                    "，策略=" + detail::cast_strategy_wire_name(cfg_.cast_strategy) +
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

    void load_calibration_assets(int w, int h) {
        for (int n = 1; n <= 3; ++n) {
            if (auto s = store_.load_seed(n); s.ok()) {
                pool_seeds_[static_cast<std::size_t>(n - 1)] = s.value;
            }
        }
        if (const auto prof = store_.load_profile(w, h); prof.has_value()) {
            nav_.apply_device_profile(*prof);
            detail::emit_info(ctx_, "已加载六池设备校准剖面（" + std::to_string(w) + "×" + std::to_string(h) +
                                        "，ppd=" + format_fixed(nav_.ppd(), 3) + "）");
        }
    }

    void maybe_report_efficiency(bool is_final = false) {
        if (cfg_.route_only) return;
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
        const double now_s = ctx_.clock->now_s();
        meter_.begin_recovery(now_s);
        nav_.stop_moving(TouchReleaseReason::Risk);
        stick_.release_all(TouchReleaseReason::Risk);
        skip_zones_.clear();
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

    // 观测当前池的可抛鱼影（复用本仓 inland_seg_v7 + detect_inland_pond_fish_shadows + 分池几何边界过滤）。
    struct PondScanOutcome {
        bool ok = false;
        bool water_unclear = false;
        std::vector<FishShadow> targets;
        detail::PondSceneSegment scene;
        int visible_count = 0;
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
        const auto cov = compute_station_water_fractions(res.scene.water.mask_small.view(), station);
        if (!is_pond_water_ok(norm_720, station, pond_id, cov, /*reel=*/false)) {
            res.water_unclear = true;
            res.error = std::string(station.name) + " 暂未确认 " + std::string(pond_id) + " 水面";
            return res;
        }

        InlandPondFishDetectOptions dopts{};
        dopts.use_onnx = cfg_.use_onnx;
        dopts.target_quality = cfg_.target_quality;
        dopts.conf_fish = 0.35;
        dopts.conf_gold = 0.35;
        dopts.min_y_720 = 65.0;
        dopts.max_y_720 = 460.0;
        const auto raw_hits = detect_inland_pond_fish_shadows(
            raw_frame, *ctx_.mapper, res.scene.water, ai_.fish_det, ctx_.fish_detector, dopts);

        const double sx = frame_scale_to_720_x(raw_frame);
        const double sy = frame_scale_to_720_y(raw_frame);
        const double now_s = ctx_.clock->now_s();
        // 清理过期跳过区
        skip_zones_.erase(std::remove_if(skip_zones_.begin(), skip_zones_.end(),
                                         [now_s](const SkipZoneEntry& e) { return e.until_s <= now_s; }),
                          skip_zones_.end());

        std::vector<FishShadow> in_pool;
        for (const auto& f : raw_hits) {
            const double fx = static_cast<double>(f.cx) * sx;
            const double fy = static_cast<double>(f.cy) * sy;
            if (!fish_belongs_to_pond(pond_id, fx, fy)) {
                continue;
            }
            if (!matches_target_quality(f, cfg_.target_quality)) {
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
            for (const auto& sz : skip_zones_) {
                if (std::hypot(fx - sz.cx_720, fy - sz.cy_720) <= kSkipZoneRadius720) {
                    skipped = true;
                    break;
                }
            }
            if (!skipped) {
                res.targets.push_back(f);
            }
        }
        const Point feet = ctx_.mapper->map_pt_720(640.0, 450.0);
        sort_inland_fish_shadows(res.targets, feet, cfg_.target_quality, ctx_.mapper->scale());
        if (static_cast<int>(res.targets.size()) > room) {
            res.targets.resize(static_cast<std::size_t>(std::max(0, room)));
        }
        res.ok = true;
        return res;
    }

    // 针对单个池循环钓鱼，直至该池清空、达到每池/每侧上限、达到全局目标或出现可恢复/致命错误。
    LoopExit visit_single_pond(std::string_view pond_id) {
        PETIT_OP_SPAN(common::OpCategory::Action, "six_pond_visit");
        route_.begin_visit(pond_id, out_.total_catches);
        skip_zones_.clear();
        if (route_.limit_reason(out_.total_catches).has_value()) {
            nav_.log_debug("池/侧已满，跳过 " + std::string(pond_id));
            return LoopExit::Completed;
        }

        int empty_streak = 0;
        int failures = 0;
        int water_dropouts = 0;

        while (!ctx_.should_stop() && ctx_.clock->now_s() < deadline_s_) {
            if (route_.reached_catch_limit(out_.total_catches)) {
                finish_completed("已达总钓获上限");
                return LoopExit::Completed;
            }
            if (route_.limit_reason(out_.total_catches).has_value()) {
                return LoopExit::Completed;
            }
            if (failures >= 3) {
                detail::emit_info(ctx_, std::string(pond_id) + " 池连续失败 3 次，本圈先跳过余鱼");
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
                continue;
            }

            if (fishing_core::check_bag_full(ctx_, cap.raw.view(), &last_bag_ocr_s_, 3.0)) {
                finish_fatal("BAG_FULL", "检测到背包已满，已安全停止六池钓鱼");
                return LoopExit::Fatal;
            }

            if (cfg_.auto_eat) {
                bool ate = false;
                if (!fishing_core::ensure_patrol_stamina_ok(
                        ctx_, stick_, cap.raw.view(), cfg_.auto_eat, out_.eat_attempts, &ate,
                        cfg_.auto_refill_food_bag)) {
                    finish_fatal("OUT_OF_STAMINA", "体力耗尽且无法补食，已安全停止六池钓鱼");
                    return LoopExit::Fatal;
                }
                if (ate) {
                    continue;
                }
            }

            // 第一帧观测鱼影
            const auto scan1 = scan_pond_targets(pond_id, cap.raw.view(), cap.norm_720.view());
            if (scan1.water_unclear) {
                if (++water_dropouts >= 2) {
                    last_lost_reason_ = scan1.error;
                    return LoopExit::Lost;
                }
                (void)internal::sleep_checked(ctx_, 0.15, deadline_s_);
                continue;
            }
            water_dropouts = 0;
            if (scan1.targets.empty()) {
                if (++empty_streak >= 3) {
                    return LoopExit::Completed;
                }
                (void)internal::sleep_checked(ctx_, 0.13, deadline_s_);
                continue;
            }

            // 双帧独立确认目标（对齐上游 PondFishing::confirm）
            if (!internal::sleep_checked(ctx_, 0.045, deadline_s_)) {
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
            if (!scan2.ok || scan2.targets.empty()) {
                if (++empty_streak >= 3) {
                    return LoopExit::Completed;
                }
                (void)internal::sleep_checked(ctx_, 0.13, deadline_s_);
                continue;
            }
            const auto matched = detail::match_pond_fish(
                scan1.targets.front(), scan2.targets, 95.0 * ctx_.mapper->scale());
            if (!matched.has_value()) {
                if (++empty_streak >= 3) {
                    return LoopExit::Completed;
                }
                continue;
            }
            empty_streak = 0;

            // 执行移动端闭环瞄准抛竿 + 等咬收线结算
            const FishShadow target = *matched;
            const Point target_pt{target.cx, target.cy};
            const Point feet_pt = ctx_.mapper->map_pt_720(640.0, 450.0);

            auto live_detect = [&](const ImageView& live_fv) -> std::vector<FishShadow> {
                const Image live_720 = normalize_frame_to_720(live_fv);
                const auto ls = scan_pond_targets(pond_id, live_fv, live_720.view(), &scan2.scene);
                return ls.targets;
            };
            auto auth_release = [&](const ImageView& auth_fv, Point bobber_pt) -> bool {
                const double bx = static_cast<double>(bobber_pt.x) * frame_scale_to_720_x(auth_fv);
                const double by = static_cast<double>(bobber_pt.y) * frame_scale_to_720_y(auth_fv);
                return fish_belongs_to_pond(pond_id, bx, by);
            };

            const int casts_before = out_.casts_attempted;
            const int catches_before = out_.total_catches;
            const AimCastOutcome aim = aim_and_cast_reticle_guarded(
                ctx_, target_pt, /*fallback_hold_s=*/0.35,
                resolve_aim_window_default_s(cfg_.cast_strategy),
                /*strict_hit=*/true, /*cancel_down=*/true, OceanSide::None,
                /*guard_competitor=*/false, ImageView{}, live_detect, std::nullopt,
                cfg_.cast_strategy, LocalFishDetectFn{}, auth_release, cfg_.use_onnx, feet_pt);

            if (aim.status == AimCastStatus::Stopped || ctx_.should_stop()) {
                return LoopExit::Stopped;
            }
            if (aim.status == AimCastStatus::StaminaExhausted) {
                if (!cfg_.auto_eat) {
                    finish_fatal("OUT_OF_STAMINA", "瞄准期间体力耗尽且未开启自动进食");
                    return LoopExit::Fatal;
                }
                bool pre_blocked = false;
                AutoEatConfig ecfg{};
                ecfg.defer_when_slot_hidden = false;
                ecfg.auto_refill_food_bag = cfg_.auto_refill_food_bag;
                const auto er = fishing_core::run_safe_eat_with_rod_retry(
                    ctx_, ecfg, /*force_attempt=*/true, out_.eat_attempts, pre_blocked);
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
                    scan2.visible_count == 1 && !target.is_gold;
                const double eff_bite = single_normal ? std::min(cfg_.bite_timeout_s, 14.0) : cfg_.bite_timeout_s;
                const PatrolFishingConfig core_cfg = make_core_fishing_config(cfg_, eff_bite);

                PatrolFishingResult sub_out{};
                sub_out.casts_attempted = out_.casts_attempted;
                sub_out.total_catches = out_.total_catches;
                sub_out.new_catches = out_.new_catches;
                sub_out.radiant_catches = out_.radiant_catches;
                sub_out.red_events = out_.red_events;
                sub_out.eat_attempts = out_.eat_attempts;
                sub_out.bite_timeouts = out_.bite_timeouts;
                sub_out.reel_timeouts = out_.reel_timeouts;
                sub_out.escaped = out_.escaped;
                sub_out.harvest_counts = out_.harvest_counts;

                fishing_core::PatrolSessionStats pstats{};
                pstats.task = "PetitSixPondFishing";
                pstats.mode = "six_pond";
                pstats.session_id = metric_guard_.session_id();
                pstats.session_start_s = start_s_;
                pstats.escaped = out_.escaped;
                pstats.bite_timeouts = out_.bite_timeouts;
                pstats.reel_timeouts = out_.reel_timeouts;

                // sub_out 为本轮循环栈局部变量，必须剥离 async_catch_settler 走同步结算，杜绝后台线程持有悬空 &sub_out 导致栈 UAF。
                TaskContext sync_ctx = ctx_;
                sync_ctx.async_catch_settler = nullptr;
                const auto reel_outcome = fishing_core::run_one_bite_and_reel(
                    sync_ctx, core_cfg, illum_cache_, sub_out, last_call_check_s_,
                    nullptr, deadline_s_, aim.final_bobber, &pstats, target.is_gold,
                    /*strict_pond_result=*/true, /*already_bitten=*/false,
                    /*allow_visual_toast_fallback=*/true, /*max_post_wait_s=*/0.45,
                    cfg_.fast_bite, ImageView{});

                // 同步统一结算计数
                out_.total_catches = sub_out.total_catches;
                out_.new_catches = sub_out.new_catches;
                out_.radiant_catches = sub_out.radiant_catches;
                out_.red_events = sub_out.red_events;
                out_.eat_attempts = sub_out.eat_attempts;
                out_.bite_timeouts = sub_out.bite_timeouts;
                out_.reel_timeouts = sub_out.reel_timeouts;
                out_.escaped = sub_out.escaped;
                out_.harvest_counts = std::move(sub_out.harvest_counts);

                meter_.record_cast_result(pond_id,
                                          std::max(0, out_.casts_attempted - casts_before),
                                          std::max(0, out_.total_catches - catches_before),
                                          ctx_.clock->now_s());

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
                        finish_completed("已达总钓获上限");
                        return LoopExit::Completed;
                    }
                    if (route_.limit_reason(out_.total_catches).has_value()) {
                        return LoopExit::Completed;
                    }
                } else {
                    ++failures;
                    skip_zones_.push_back(SkipZoneEntry{
                        static_cast<double>(target.cx) * frame_scale_to_720_x(cap2.raw.view()),
                        static_cast<double>(target.cy) * frame_scale_to_720_y(cap2.raw.view()),
                        ctx_.clock->now_s() + kSkipZoneTtlS,
                    });
                }
            } else {
                ++failures;
                skip_zones_.push_back(SkipZoneEntry{
                    static_cast<double>(target.cx) * frame_scale_to_720_x(cap2.raw.view()),
                    static_cast<double>(target.cy) * frame_scale_to_720_y(cap2.raw.view()),
                    ctx_.clock->now_s() + kSkipZoneTtlS,
                });
                (void)internal::sleep_checked(ctx_, 0.16, deadline_s_);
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

            const auto& station = route_.current_station();
            detail::emit_info(ctx_, "已到 " + std::string(station.name) + "，面朝" +
                                        std::string(station.heading_zh) +
                                        (cfg_.route_only ? "（寻路确认）" : "，开始检查池中鱼影"));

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
                        break;
                    }
                }
            }

            // 跨站右转 90° 并前进至下一站
            const auto& dest = route_.next_station();
            const bool allow_travel_food =
                !cfg_.route_only && cfg_.auto_eat && cfg_.travel_food && dest.is_double();
            internal::SixPondNavigator::TransitHookFn hook;
            if (allow_travel_food) {
                hook = [this](const ImageView& raw, const ImageView& norm_720,
                              double elapsed_s, double yaw_deg, double& io_start_s, std::string& fatal_err) {
                    return handle_crossing_travel_food(raw, norm_720, elapsed_s, yaw_deg, io_start_s, fatal_err);
                };
            }
            const auto adv = nav_.advance_to_station(station, dest, route_.leg(), hook, 90.0);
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
            (void)route_.advance_leg();
            out_.legs_completed = route_.leg();
            out_.laps_completed = route_.completed_laps();
        }
        return ctx_.should_stop() ? LoopExit::Stopped : LoopExit::Completed;
    }

    void finalize_common_metrics(std::string_view status, std::string_view reason = {}) {
        nav_.stop_moving(TouchReleaseReason::UserStop);
        stick_.release_all(TouchReleaseReason::UserStop);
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
    SixPondEfficiencyMeter meter_;
    SixPondRouteStateMachine route_;
    std::int64_t day_key_ = 0;

    std::array<std::optional<SixPondFlickSeed>, 3> pool_seeds_{};
    std::vector<SkipZoneEntry> skip_zones_;
    IlluminantCache illum_cache_{};
    NetworkReconnectGuard net_guard_{};
    detail::PondPopupGuardState popup_state_{};
    services::OverlayGuard overlay_guard_{};
    services::DialogueService dialogue_service_{};
    detail::HudFootprintsClaimState fp_state_{};
    double last_call_check_s_ = 0.0;
    double last_bag_ocr_s_ = -1e9;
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
