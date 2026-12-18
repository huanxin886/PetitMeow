#include "petit/fish_det_lut.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdlib>

namespace petit {

namespace {

constexpr float kInv255 = 1.0f / 255.0f;
constexpr int kMinWaterMaskSamples = 16;

float compute_rec601_luma(float mean_r, float mean_g, float mean_b) noexcept {
    return (0.299f * mean_r + 0.587f * mean_g + 0.114f * mean_b) * kInv255;
}

std::string_view trim_ascii(std::string_view s) noexcept {
    std::size_t b = 0;
    std::size_t e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b])) != 0) {
        ++b;
    }
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1])) != 0) {
        --e;
    }
    return s.substr(b, e - b);
}

bool equals_ignore_case(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto ca = static_cast<unsigned char>(a[i]);
        const auto cb = static_cast<unsigned char>(b[i]);
        if (std::tolower(ca) != std::tolower(cb)) {
            return false;
        }
    }
    return true;
}

std::optional<bool> parse_env_bool(std::string_view raw) noexcept {
    const std::string_view trimmed = trim_ascii(raw);
    if (trimmed.empty()) {
        return std::nullopt;
    }
    if (equals_ignore_case(trimmed, "1") || equals_ignore_case(trimmed, "true") ||
        equals_ignore_case(trimmed, "on") || equals_ignore_case(trimmed, "yes")) {
        return true;
    }
    if (equals_ignore_case(trimmed, "0") || equals_ignore_case(trimmed, "false") ||
        equals_ignore_case(trimmed, "off") || equals_ignore_case(trimmed, "no")) {
        return false;
    }
    return std::nullopt;
}

std::optional<float> parse_env_float(const char* raw) noexcept {
    if (raw == nullptr) {
        return std::nullopt;
    }
    const std::string_view trimmed = trim_ascii(raw);
    if (trimmed.empty() || trimmed.size() >= 64u) {
        return std::nullopt;
    }
    char buf[64]{};
    for (std::size_t i = 0; i < trimmed.size(); ++i) {
        buf[i] = trimmed[i];
    }
    errno = 0;
    char* end = nullptr;
    const float val = std::strtof(buf, &end);
    if (end == buf || *end != '\0' || errno == ERANGE || !std::isfinite(val)) {
        return std::nullopt;
    }
    return val;
}

std::optional<int> parse_env_int(const char* raw) noexcept {
    if (raw == nullptr) {
        return std::nullopt;
    }
    const std::string_view trimmed = trim_ascii(raw);
    if (trimmed.empty() || trimmed.size() >= 64u) {
        return std::nullopt;
    }
    char buf[64]{};
    for (std::size_t i = 0; i < trimmed.size(); ++i) {
        buf[i] = trimmed[i];
    }
    errno = 0;
    char* end = nullptr;
    const long val = std::strtol(buf, &end, 10);
    if (end == buf || *end != '\0' || errno == ERANGE) {
        return std::nullopt;
    }
    if (val < static_cast<long>(INT_MIN)) {
        return INT_MIN;
    }
    if (val > static_cast<long>(INT_MAX)) {
        return INT_MAX;
    }
    return static_cast<int>(val);
}

}  // namespace

FishDetLutConfig make_fish_det_lut_preset(FishDetLutPreset preset, bool enabled) noexcept {
    FishDetLutConfig cfg{};
    cfg.enabled = enabled;
    switch (preset) {
        case FishDetLutPreset::NightGamma:
            cfg.enable_white_balance = false;
            cfg.dark_luma_threshold = 0.28f;
            cfg.gamma_min = 0.78f;
            break;
        case FishDetLutPreset::NightGammaStrong:
            cfg.enable_white_balance = false;
            cfg.dark_luma_threshold = 0.32f;
            cfg.gamma_min = 0.70f;
            break;
        case FishDetLutPreset::WbAndGamma:
            cfg.enable_white_balance = true;
            cfg.dark_luma_threshold = 0.36f;
            cfg.gamma_min = 0.72f;
            cfg.gain_min = 0.75f;
            cfg.gain_max = 1.35f;
            break;
    }
    return cfg;
}

std::optional<FishDetLutPreset> parse_fish_det_lut_preset(std::string_view raw) noexcept {
    const std::string_view trimmed = trim_ascii(raw);
    if (trimmed.empty()) {
        return std::nullopt;
    }
    if (equals_ignore_case(trimmed, "night_gamma") || equals_ignore_case(trimmed, "default") ||
        equals_ignore_case(trimmed, "safe")) {
        return FishDetLutPreset::NightGamma;
    }
    if (equals_ignore_case(trimmed, "night_gamma_strong") ||
        equals_ignore_case(trimmed, "strong")) {
        return FishDetLutPreset::NightGammaStrong;
    }
    if (equals_ignore_case(trimmed, "wb_and_gamma") || equals_ignore_case(trimmed, "wb") ||
        equals_ignore_case(trimmed, "legacy")) {
        return FishDetLutPreset::WbAndGamma;
    }
    return std::nullopt;
}

const char* fish_det_lut_preset_to_string(FishDetLutPreset preset) noexcept {
    switch (preset) {
        case FishDetLutPreset::NightGamma:
            return "night_gamma";
        case FishDetLutPreset::NightGammaStrong:
            return "night_gamma_strong";
        case FishDetLutPreset::WbAndGamma:
            return "wb_and_gamma";
    }
    return "night_gamma";
}

FishDetLutConfig fish_det_lut_config_from_env() noexcept {
    FishDetLutConfig cfg = make_fish_det_lut_preset(FishDetLutPreset::NightGamma, false);

    if (const char* raw_lut = std::getenv("PETIT_FISH_DET_LUT"); raw_lut != nullptr) {
        const std::string_view sv(raw_lut);
        if (const auto b = parse_env_bool(sv); b.has_value()) {
            cfg.enabled = *b;
        } else if (const auto preset = parse_fish_det_lut_preset(sv); preset.has_value()) {
            cfg = make_fish_det_lut_preset(*preset, /*enabled=*/true);
        }
    }

    if (const char* raw_mode = std::getenv("PETIT_FISH_DET_LUT_MODE"); raw_mode != nullptr) {
        const std::string_view trimmed = trim_ascii(raw_mode);
        if (equals_ignore_case(trimmed, "custom")) {
            cfg = make_fish_det_lut_preset(FishDetLutPreset::NightGamma, cfg.enabled);
        } else if (const auto preset = parse_fish_det_lut_preset(trimmed); preset.has_value()) {
            cfg = make_fish_det_lut_preset(*preset, cfg.enabled);
        }
    }

    if (const auto v = parse_env_float(std::getenv("PETIT_FISH_DET_LUT_DARK_LUMA_THRESHOLD"));
        v.has_value()) {
        cfg.dark_luma_threshold = std::clamp(*v, cfg.dark_luma_floor + 0.02f, 0.80f);
    }
    if (const auto v = parse_env_float(std::getenv("PETIT_FISH_DET_LUT_GAMMA_MIN"));
        v.has_value()) {
        cfg.gamma_min = std::clamp(*v, 0.35f, 1.0f);
    }
    if (const char* raw_wb = std::getenv("PETIT_FISH_DET_LUT_WB"); raw_wb != nullptr) {
        if (const auto wb = parse_env_bool(raw_wb); wb.has_value()) {
            cfg.enable_white_balance = *wb;
        }
    }
    if (const auto v = parse_env_float(std::getenv("PETIT_FISH_DET_LUT_GAIN_MAX"));
        v.has_value()) {
        cfg.gain_max = std::clamp(*v, 1.0f, 2.0f);
        cfg.gain_min = std::clamp(1.0f / cfg.gain_max, 0.5f, 1.0f);
    }
    if (const auto v = parse_env_int(std::getenv("PETIT_FISH_DET_LUT_UPDATE_INTERVAL"));
        v.has_value()) {
        cfg.update_interval_frames = std::clamp(*v, 1, 600);
    }

    cfg.dark_luma_threshold = std::clamp(cfg.dark_luma_threshold, cfg.dark_luma_floor + 0.02f, 0.80f);
    cfg.gamma_min = std::clamp(cfg.gamma_min, 0.35f, 1.0f);
    cfg.gain_max = std::clamp(cfg.gain_max, 1.0f, 2.0f);
    cfg.gain_min = std::clamp(cfg.gain_min, 0.5f, 1.0f);
    cfg.update_interval_frames = std::clamp(cfg.update_interval_frames, 1, 600);
    return cfg;
}

FishDetLutTable FishDetLutTable::identity() noexcept {
    FishDetLutTable table{};
    for (int v = 0; v < 256; ++v) {
        const float val = static_cast<float>(v) * kInv255;
        table.lut[0][v] = val;
        table.lut[1][v] = val;
        table.lut[2][v] = val;
    }
    table.is_identity = true;
    table.gain_r = 1.0f;
    table.gain_g = 1.0f;
    table.gain_b = 1.0f;
    table.gamma = 1.0f;
    return table;
}

FishDetWaterStats sample_fish_water_stats(const ImageView& bgr_frame,
                                          const Rect& roi,
                                          const ImageView& water_mask_small,
                                          int sample_w,
                                          int sample_h) noexcept {
    FishDetWaterStats stats{};
    if (bgr_frame.empty() || bgr_frame.channels() < 3) {
        return stats;
    }

    const int sw = bgr_frame.width();
    const int sh = bgr_frame.height();
    const Rect region = roi.empty() ? Rect{0, 0, sw, sh} : roi.clamped(sw, sh);
    if (region.empty()) {
        return stats;
    }

    const int gw = std::clamp(sample_w > 0 ? sample_w : 64, 1, region.w);
    const int gh = std::clamp(sample_h > 0 ? sample_h : 36, 1, region.h);
    const int channels = bgr_frame.channels();

    const bool has_mask = !water_mask_small.empty() && water_mask_small.channels() == 1 &&
                          water_mask_small.width() > 0 && water_mask_small.height() > 0;
    const int mw = has_mask ? water_mask_small.width() : 0;
    const int mh = has_mask ? water_mask_small.height() : 0;

    double all_sum_r = 0.0;
    double all_sum_g = 0.0;
    double all_sum_b = 0.0;
    int all_count = 0;

    double mask_sum_r = 0.0;
    double mask_sum_g = 0.0;
    double mask_sum_b = 0.0;
    int mask_count = 0;

    for (int gy = 0; gy < gh; ++gy) {
        const int dy = std::clamp(
            static_cast<int>((static_cast<double>(gy) + 0.5) * static_cast<double>(region.h) /
                             static_cast<double>(gh)),
            0,
            region.h - 1);
        const int fy = region.y + dy;
        const std::uint8_t* row = bgr_frame.row(fy);
        const std::uint8_t* mrow = nullptr;
        if (has_mask) {
            const int my = std::clamp(
                static_cast<int>((static_cast<double>(fy) + 0.5) * static_cast<double>(mh) /
                                 static_cast<double>(sh)),
                0,
                mh - 1);
            mrow = water_mask_small.row(my);
        }

        for (int gx = 0; gx < gw; ++gx) {
            const int dx = std::clamp(
                static_cast<int>((static_cast<double>(gx) + 0.5) * static_cast<double>(region.w) /
                                 static_cast<double>(gw)),
                0,
                region.w - 1);
            const int fx = region.x + dx;
            const std::uint8_t* p =
                row + static_cast<std::size_t>(fx) * static_cast<std::size_t>(channels);
            const double b = static_cast<double>(p[0]);
            const double g = static_cast<double>(p[1]);
            const double r = static_cast<double>(p[2]);

            all_sum_r += r;
            all_sum_g += g;
            all_sum_b += b;
            ++all_count;

            if (mrow != nullptr) {
                const int mx = std::clamp(
                    static_cast<int>((static_cast<double>(fx) + 0.5) * static_cast<double>(mw) /
                                     static_cast<double>(sw)),
                    0,
                    mw - 1);
                if (mrow[mx] != 0) {
                    mask_sum_r += r;
                    mask_sum_g += g;
                    mask_sum_b += b;
                    ++mask_count;
                }
            }
        }
    }

    if (has_mask && mask_count >= kMinWaterMaskSamples) {
        const double inv = 1.0 / static_cast<double>(mask_count);
        stats.mean_r = static_cast<float>(mask_sum_r * inv);
        stats.mean_g = static_cast<float>(mask_sum_g * inv);
        stats.mean_b = static_cast<float>(mask_sum_b * inv);
        stats.luma = compute_rec601_luma(stats.mean_r, stats.mean_g, stats.mean_b);
        stats.sample_count = mask_count;
        stats.used_water_mask = true;
        return stats;
    }

    if (all_count > 0) {
        const double inv = 1.0 / static_cast<double>(all_count);
        stats.mean_r = static_cast<float>(all_sum_r * inv);
        stats.mean_g = static_cast<float>(all_sum_g * inv);
        stats.mean_b = static_cast<float>(all_sum_b * inv);
        stats.luma = compute_rec601_luma(stats.mean_r, stats.mean_g, stats.mean_b);
        stats.sample_count = all_count;
        stats.used_water_mask = false;
    }
    return stats;
}

FishDetLutTable build_fish_det_lut(const FishDetWaterStats& stats,
                                   const FishDetLutConfig& cfg) noexcept {
    const float gray = (stats.mean_r + stats.mean_g + stats.mean_b) / 3.0f;
    if (stats.sample_count <= 0 || !std::isfinite(gray) || gray < 1e-3f) {
        return FishDetLutTable::identity();
    }

    const float raw_r = gray / std::max(stats.mean_r, 1.0f);
    const float raw_g = gray / std::max(stats.mean_g, 1.0f);
    const float raw_b = gray / std::max(stats.mean_b, 1.0f);
    const float max_wb_dev =
        std::max({std::fabs(raw_r - 1.0f), std::fabs(raw_g - 1.0f), std::fabs(raw_b - 1.0f)});

    float gamma = 1.0f;
    const bool luma_normal = (stats.luma >= cfg.dark_luma_threshold);
    if (!luma_normal) {
        const float denom = std::max(cfg.dark_luma_threshold - cfg.dark_luma_floor, 1e-4f);
        const float t = std::clamp((cfg.dark_luma_threshold - stats.luma) / denom, 0.0f, 1.0f);
        const float gamma_min = std::clamp(cfg.gamma_min, 0.1f, 1.0f);
        gamma = 1.0f - t * (1.0f - gamma_min);
    }

    const bool wb_active = cfg.enable_white_balance && (max_wb_dev > cfg.wb_deadzone);
    if (!wb_active && luma_normal) {
        return FishDetLutTable::identity();
    }

    float gain_r = 1.0f;
    float gain_g = 1.0f;
    float gain_b = 1.0f;
    if (wb_active) {
        const float gmin = std::min(cfg.gain_min, cfg.gain_max);
        const float gmax = std::max(cfg.gain_min, cfg.gain_max);
        gain_r = std::clamp(raw_r, gmin, gmax);
        gain_g = std::clamp(raw_g, gmin, gmax);
        gain_b = std::clamp(raw_b, gmin, gmax);
    }

    if (luma_normal && gain_r == 1.0f && gain_g == 1.0f && gain_b == 1.0f) {
        return FishDetLutTable::identity();
    }

    FishDetLutTable table{};
    table.is_identity = false;
    table.gain_r = gain_r;
    table.gain_g = gain_g;
    table.gain_b = gain_b;
    table.gamma = gamma;

    const float gains[3] = {gain_r, gain_g, gain_b};
    const bool apply_gamma = (gamma < 0.9999f);
    for (int c = 0; c < 3; ++c) {
        const float g = gains[c];
        for (int v = 0; v < 256; ++v) {
            const float x = std::clamp(static_cast<float>(v) * kInv255 * g, 0.0f, 1.0f);
            table.lut[c][v] = apply_gamma ? std::pow(x, gamma) : x;
        }
    }
    return table;
}

FishDetLutController::FishDetLutController(const FishDetLutConfig& cfg)
    : enabled_(cfg.enabled), cfg_(cfg) {}

FishDetLutController::FishDetLutController(FishDetLutController&& other) noexcept {
    std::lock_guard<std::mutex> lock(other.mutex_);
    cfg_ = other.cfg_;
    ema_stats_ = other.ema_stats_;
    has_ema_ = other.has_ema_;
    current_table_ = other.current_table_;
    frame_count_ = other.frame_count_;
    update_count_ = other.update_count_;
    enabled_.store(cfg_.enabled, std::memory_order_relaxed);
}

FishDetLutController& FishDetLutController::operator=(FishDetLutController&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    std::scoped_lock lock(mutex_, other.mutex_);
    cfg_ = other.cfg_;
    ema_stats_ = other.ema_stats_;
    has_ema_ = other.has_ema_;
    current_table_ = other.current_table_;
    frame_count_ = other.frame_count_;
    update_count_ = other.update_count_;
    enabled_.store(cfg_.enabled, std::memory_order_relaxed);
    return *this;
}

FishDetLutTable FishDetLutController::observe_and_get_lut(const ImageView& bgr_frame,
                                                          const Rect& roi,
                                                          const ImageView& water_mask_small) {
    if (!enabled_.load(std::memory_order_relaxed)) {
        return FishDetLutTable::identity();
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (!cfg_.enabled) {
        return FishDetLutTable::identity();
    }

    const int interval = std::max(1, cfg_.update_interval_frames);
    const bool should_update =
        (frame_count_ == 0u) || ((frame_count_ % static_cast<std::uint64_t>(interval)) == 0u);
    ++frame_count_;

    if (should_update) {
        const FishDetWaterStats raw =
            sample_fish_water_stats(bgr_frame, roi, water_mask_small, cfg_.sample_w, cfg_.sample_h);
        if (raw.sample_count > 0) {
            if (!has_ema_) {
                ema_stats_ = raw;
                has_ema_ = true;
            } else {
                const float alpha = std::clamp(cfg_.ema_alpha, 0.0f, 1.0f);
                const float keep = 1.0f - alpha;
                ema_stats_.mean_r = keep * ema_stats_.mean_r + alpha * raw.mean_r;
                ema_stats_.mean_g = keep * ema_stats_.mean_g + alpha * raw.mean_g;
                ema_stats_.mean_b = keep * ema_stats_.mean_b + alpha * raw.mean_b;
                ema_stats_.luma =
                    compute_rec601_luma(ema_stats_.mean_r, ema_stats_.mean_g, ema_stats_.mean_b);
                ema_stats_.sample_count = raw.sample_count;
                ema_stats_.used_water_mask = raw.used_water_mask;
            }
            current_table_ = build_fish_det_lut(ema_stats_, cfg_);
            ++update_count_;
        }
    }
    return current_table_;
}

void FishDetLutController::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    ema_stats_ = {};
    has_ema_ = false;
    current_table_ = FishDetLutTable::identity();
    frame_count_ = 0;
    update_count_ = 0;
}

void FishDetLutController::set_config(const FishDetLutConfig& cfg) {
    std::lock_guard<std::mutex> lock(mutex_);
    cfg_ = cfg;
    enabled_.store(cfg.enabled, std::memory_order_relaxed);
    if (!cfg_.enabled) {
        current_table_ = FishDetLutTable::identity();
    } else if (has_ema_) {
        current_table_ = build_fish_det_lut(ema_stats_, cfg_);
    }
}

FishDetLutConfig FishDetLutController::config() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cfg_;
}

FishDetLutTable FishDetLutController::current_table() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_table_;
}

FishDetWaterStats FishDetLutController::current_stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ema_stats_;
}

std::uint64_t FishDetLutController::update_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return update_count_;
}

std::uint64_t FishDetLutController::frame_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return frame_count_;
}

}  // namespace petit
