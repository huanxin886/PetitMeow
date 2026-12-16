#include "petit/cast_calibration.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <system_error>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "petit/json_lite.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks.hpp"

namespace petit {

namespace {

std::atomic<std::uint64_t> g_tmp_seq{0};

bool is_valid_gain(double value) noexcept {
    return std::isfinite(value) && value >= kCastCalibMinGain && value <= kCastCalibMaxGain;
}

double round4(double value) noexcept {
    return std::round(value * 10000.0) / 10000.0;
}

double compute_median(std::vector<double> values) {
    if (values.empty()) {
        return 0.0;
    }
    std::sort(values.begin(), values.end());
    const std::size_t n = values.size();
    if ((n & 1u) != 0u) {
        return values[n / 2u];
    }
    return 0.5 * (values[n / 2u - 1u] + values[n / 2u]);
}

bool parse_axis_field(const JsonValue& entry_obj,
                      std::string_view key,
                      std::optional<double>& out_value) {
    out_value.reset();
    const JsonValue* field = entry_obj.find(key);
    if (field == nullptr || field->is_null()) {
        return true;
    }
    if (!field->is_number()) {
        return false;
    }
    const double val = field->as_double(0.0);
    if (!is_valid_gain(val)) {
        return false;
    }
    out_value = round4(val);
    return true;
}

std::optional<CastGainPair> parse_gain_entry(const JsonValue& entry_obj) {
    if (!entry_obj.is_object()) {
        return std::nullopt;
    }
    CastGainPair pair{};
    if (!parse_axis_field(entry_obj, "kx", pair.kx) ||
        !parse_axis_field(entry_obj, "ky", pair.ky)) {
        return std::nullopt;
    }
    if (!pair.has_any()) {
        return std::nullopt;
    }
    return pair;
}

// 读取现存缓存文件中所有合法条目；损坏/版本不符直接返回空表以便容错重写。
std::map<std::string, CastGainPair, std::less<>> load_all_valid_entries(
    const std::filesystem::path& file_path) {
    std::map<std::string, CastGainPair, std::less<>> out;
    if (file_path.empty()) {
        return out;
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(file_path, ec) || ec) {
        return out;
    }
    std::ifstream ifs(file_path, std::ios::binary);
    if (!ifs.is_open()) {
        return out;
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    if (ifs.bad()) {
        return out;
    }
    const auto parsed = parse_json(oss.str());
    if (!parsed.ok() || !parsed.value.is_object()) {
        return out;
    }
    const JsonValue& root = parsed.value;
    const JsonValue* ver = root.find("schema_version");
    if (ver == nullptr || !ver->is_number() || ver->as_int(-1) != kCastCalibSchemaVersion) {
        return out;
    }
    const JsonValue* entries = root.find("entries");
    if (entries == nullptr || !entries->is_object()) {
        return out;
    }
    for (const auto& [k, v] : entries->as_object()) {
        if (k.empty()) {
            continue;
        }
        if (const auto pair = parse_gain_entry(v); pair.has_value()) {
            out.emplace(k, *pair);
        }
    }
    return out;
}

bool atomic_write_json_text(const std::filesystem::path& dst_path, std::string_view text) {
    if (dst_path.empty()) {
        return false;
    }
    std::error_code ec;
    const std::filesystem::path parent = dst_path.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            return false;
        }
    }
    const std::uint64_t seq = g_tmp_seq.fetch_add(1, std::memory_order_relaxed);
    std::filesystem::path tmp_path = dst_path;
    tmp_path += ".tmp." + std::to_string(seq);

    auto cleanup_tmp = [&]() noexcept {
        std::error_code rm_ec;
        std::filesystem::remove(tmp_path, rm_ec);
    };

    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return false;
        }
        ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            cleanup_tmp();
            return false;
        }
    }

#ifdef _WIN32
    const std::wstring wtmp = tmp_path.wstring();
    const std::wstring wdst = dst_path.wstring();
    if (!MoveFileExW(wtmp.c_str(), wdst.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        cleanup_tmp();
        return false;
    }
#else
    std::filesystem::rename(tmp_path, dst_path, ec);
    if (ec) {
        cleanup_tmp();
        return false;
    }
#endif
    return true;
}

} // namespace

CastCalibrationKey CastCalibrationKey::make(CastStrategy strategy,
                                            int width,
                                            int height,
                                            int short_side,
                                            int dpi) {
    CastCalibrationKey key{};
    key.strategy = cast_strategy_to_string(strategy);
    key.width = width;
    key.height = height;
    key.short_side = std::max(0, short_side);
    key.dpi = std::max(0, dpi);
    return key;
}

bool CastCalibrationKey::valid() const noexcept {
    return !strategy.empty() && width > 0 && height > 0;
}

std::string CastCalibrationKey::entry_key() const {
    if (!valid()) {
        return {};
    }
    std::string key = strategy + ":" + std::to_string(width) + "x" + std::to_string(height);
    if (short_side > 0 && dpi > 0) {
        key += ":s" + std::to_string(short_side) + ":d" + std::to_string(dpi);
    }
    return key;
}

RollingMedianGainFilter::RollingMedianGainFilter(const CastGainPair& seed) {
    reset(seed);
}

void RollingMedianGainFilter::reset(const CastGainPair& seed) {
    windows_[0].clear();
    windows_[1].clear();
    if (seed.kx.has_value() && is_valid_gain(*seed.kx)) {
        windows_[0].push_back(round4(*seed.kx));
    }
    if (seed.ky.has_value() && is_valid_gain(*seed.ky)) {
        windows_[1].push_back(round4(*seed.ky));
    }
}

double RollingMedianGainFilter::accept(int axis, double sample, double current_stable) {
    const double safe_current = is_valid_gain(current_stable)
        ? current_stable
        : std::clamp(1.0 / kReticleBaseInvGain720, kCastCalibMinGain, kCastCalibMaxGain);
    if ((axis != 0 && axis != 1) || !is_valid_gain(sample)) {
        return round4(safe_current);
    }
    auto& window = windows_[static_cast<std::size_t>(axis)];
    window.push_back(round4(sample));
    if (window.size() > kCastCalibWindowSize) {
        window.erase(window.begin(),
                     window.begin() + static_cast<std::ptrdiff_t>(window.size() - kCastCalibWindowSize));
    }
    if (window.size() == 1u) {
        return round4(sample);
    }
    // 已积累 >=4 个有效样本后收紧权重，且任何单次更新绝对不超过当前稳定倍率的 8%。
    const double weight = (window.size() >= 4u) ? 0.25 : 0.50;
    const double med = compute_median(window);
    const double raw_delta = (med - safe_current) * weight;
    const double limit = safe_current * kCastCalibMaxStepRatio;
    const double clamped_delta = std::clamp(raw_delta, -limit, limit);
    return std::clamp(round4(safe_current + clamped_delta), kCastCalibMinGain, kCastCalibMaxGain);
}

std::size_t RollingMedianGainFilter::sample_count(int axis) const noexcept {
    if (axis != 0 && axis != 1) {
        return 0u;
    }
    return windows_[static_cast<std::size_t>(axis)].size();
}

const std::vector<double>& RollingMedianGainFilter::samples(int axis) const noexcept {
    static const std::vector<double> kEmpty;
    if (axis != 0 && axis != 1) {
        return kEmpty;
    }
    return windows_[static_cast<std::size_t>(axis)];
}

void CastTrialState::record_motion(bool is_direct, bool is_probing, bool is_retry) {
    if (!is_direct) {
        ++corrections;
    }
    if (is_retry) {
        reject("retry");
    } else if (is_probing) {
        reject("probing");
    } else if (corrections > 3 && !rejected) {
        reject("too_many_corrections");
    }
}

void CastTrialState::record_rebound(double prev_gap_720, double cur_gap_720) {
    if (std::isfinite(prev_gap_720) && std::isfinite(cur_gap_720) &&
        (cur_gap_720 - prev_gap_720) >= 24.0) {
        reject("rebound");
    }
}

void CastTrialState::record_axis_observation(int axis, double live_gain) {
    if (!is_valid_gain(live_gain)) {
        return;
    }
    const double rounded = round4(live_gain);
    if (axis == 0) {
        live_kx = rounded;
        provisional.kx = rounded;
    } else if (axis == 1) {
        live_ky = rounded;
        provisional.ky = rounded;
    }
}

void CastTrialState::reject(std::string_view reason) {
    rejected = true;
    if (reject_reason.empty() && !reason.empty()) {
        reject_reason.assign(reason);
    }
}

CastCalibrationStore::CastCalibrationStore(std::filesystem::path file_path)
    : file_path_(std::move(file_path)) {}

std::filesystem::path CastCalibrationStore::resolve_cache_path(const TaskContext& ctx) {
    if (ctx.resolver != nullptr && !ctx.resolver->overrides_root().empty()) {
        return ctx.resolver->overrides_root() / "cast_calibration.json";
    }
    if (!ctx.debug_root.empty()) {
        return ctx.debug_root / "cast_calibration.json";
    }
    return {};
}

std::optional<CastGainPair> CastCalibrationStore::load(const CastCalibrationKey& key) const {
    if (file_path_.empty() || !key.valid()) {
        return std::nullopt;
    }
    const auto entries = load_all_valid_entries(file_path_);
    const auto it = entries.find(key.entry_key());
    if (it == entries.end()) {
        return std::nullopt;
    }
    return it->second;
}

bool CastCalibrationStore::save(const CastCalibrationKey& key,
                                const CastGainPair& observed_gain) const {
    if (file_path_.empty() || !key.valid() || !observed_gain.has_any()) {
        return false;
    }
    if ((observed_gain.kx.has_value() && !is_valid_gain(*observed_gain.kx)) ||
        (observed_gain.ky.has_value() && !is_valid_gain(*observed_gain.ky))) {
        return false;
    }

    auto entries = load_all_valid_entries(file_path_);
    const std::string k = key.entry_key();
    CastGainPair merged = entries.contains(k) ? entries[k] : CastGainPair{};
    if (observed_gain.kx.has_value()) {
        merged.kx = round4(*observed_gain.kx);
    }
    if (observed_gain.ky.has_value()) {
        merged.ky = round4(*observed_gain.ky);
    }
    if (!merged.has_any()) {
        return false;
    }
    if (entries.contains(k) && entries[k] == merged) {
        return true;
    }
    entries[k] = merged;

    JsonValue entries_obj = JsonValue::object();
    for (const auto& [entry_k, pair] : entries) {
        JsonValue item = JsonValue::object();
        if (pair.kx.has_value()) {
            item.set("kx", *pair.kx);
        }
        if (pair.ky.has_value()) {
            item.set("ky", *pair.ky);
        }
        entries_obj.set(entry_k, std::move(item));
    }

    JsonValue root = JsonValue::object();
    root.set("schema_version", kCastCalibSchemaVersion);
    root.set("entries", std::move(entries_obj));
    return atomic_write_json_text(file_path_, root.dump());
}

void CastAdaptiveCalibrator::reset_for_test(double kx, double ky, int n) {
    active_key_ = {};
    loaded_store_path_.clear();
    has_loaded_key_ = false;
    active_trial_.reset();
    flick_overshoots_ = 0;

    if (kx > 0.0 && ky > 0.0 && is_valid_gain(kx) && is_valid_gain(ky)) {
        explicit_test_override_ = true;
        stable_kx_ = round4(kx);
        stable_ky_ = round4(ky);
        const int safe_n = std::max(0, n);
        samples_x_ = safe_n;
        samples_y_ = safe_n;
        total_samples_ = safe_n;
        if (safe_n > 0) {
            filter_.reset(CastGainPair{stable_kx_, stable_ky_});
        } else {
            filter_.reset({});
        }
    } else {
        explicit_test_override_ = false;
        const double base = round4(1.0 / kReticleBaseInvGain720);
        stable_kx_ = base;
        stable_ky_ = base;
        samples_x_ = 0;
        samples_y_ = 0;
        total_samples_ = 0;
        filter_.reset({});
    }
}

void CastAdaptiveCalibrator::begin_cast(const CastCalibrationKey& key,
                                        double default_kx,
                                        double default_ky,
                                        const CastCalibrationStore* store) {
    const double safe_def_x = is_valid_gain(default_kx) ? round4(default_kx) : round4(1.0 / kReticleBaseInvGain720);
    const double safe_def_y = is_valid_gain(default_ky) ? round4(default_ky) : round4(1.0 / kReticleBaseInvGain720);
    const std::filesystem::path store_path = (store != nullptr) ? store->path() : std::filesystem::path{};

    if (!explicit_test_override_) {
        const bool key_changed = !has_loaded_key_ || !(key == active_key_) || (store_path != loaded_store_path_);
        if (key_changed) {
            active_key_ = key;
            loaded_store_path_ = store_path;
            has_loaded_key_ = true;
            flick_overshoots_ = 0;
            stable_kx_ = safe_def_x;
            stable_ky_ = safe_def_y;
            samples_x_ = 0;
            samples_y_ = 0;
            total_samples_ = 0;
            CastGainPair seed{};
            if (store != nullptr && store->has_path() && key.valid()) {
                if (const auto loaded = store->load(key); loaded.has_value()) {
                    seed = *loaded;
                    if (loaded->kx.has_value()) {
                        stable_kx_ = *loaded->kx;
                        samples_x_ = 1;
                    }
                    if (loaded->ky.has_value()) {
                        stable_ky_ = *loaded->ky;
                        samples_y_ = 1;
                    }
                    total_samples_ = std::max(samples_x_, samples_y_);
                }
            }
            filter_.reset(seed);
        }
    }

    CastTrialState trial{};
    trial.live_kx = stable_kx_;
    trial.live_ky = stable_ky_;
    active_trial_ = std::move(trial);
}

bool CastAdaptiveCalibrator::consume_allow_flick() {
    if (flick_overshoots_ < kOvershootFallbackThreshold) {
        return true;
    }
    flick_overshoots_ = 0;
    samples_x_ = 0;
    samples_y_ = 0;
    if (active_trial_.has_value()) {
        active_trial_->reject("overshoot_fallback");
    }
    return false;
}

void CastAdaptiveCalibrator::record_flick_result(bool overshot) {
    flick_overshoots_ = overshot ? (flick_overshoots_ + 1) : 0;
}

int CastAdaptiveCalibrator::direct_confidence(double ex_720, double ey_720) const noexcept {
    const double ax = std::isfinite(ex_720) ? std::abs(ex_720) : 0.0;
    const double ay = std::isfinite(ey_720) ? std::abs(ey_720) : 0.0;
    const double significant = std::max(6.0, 0.2 * std::max(ax, ay));
    const int cx = (ax >= significant) ? std::min(2, samples_x_) : 2;
    const int cy = (ay >= significant) ? std::min(2, samples_y_) : 2;
    return std::min(cx, cy);
}

double CastAdaptiveCalibrator::direct_fraction(double ex_720, double ey_720) const noexcept {
    const int conf = direct_confidence(ex_720, ey_720);
    double frac = (conf == 0) ? kCastDirectUncalibratedScale : (conf == 1 ? 0.84 : 1.0);
    if (flick_overran()) {
        frac = std::min(frac, 0.90);
    }
    return frac;
}

void CastAdaptiveCalibrator::observe_live_axis(int axis, double sent_720, double observed_720) {
    if (axis != 0 && axis != 1) {
        return;
    }
    // 小位移信噪比不足，反向位移通常来自丢圈跳变或另一目标，绝不采信。
    if (!std::isfinite(sent_720) || !std::isfinite(observed_720) ||
        std::abs(sent_720) < 6.0 || std::abs(observed_720) < 4.0 ||
        sent_720 * observed_720 <= 0.0) {
        return;
    }
    const double k_obs = observed_720 / sent_720;
    if (!std::isfinite(k_obs) || k_obs < kCastCalibMobileMinGain || k_obs > kCastCalibMobileMaxGain) {
        return;
    }
    if (!active_trial_.has_value()) {
        CastTrialState trial{};
        trial.live_kx = stable_kx_;
        trial.live_ky = stable_ky_;
        active_trial_ = std::move(trial);
    }
    const double cur_live = (axis == 0) ? active_trial_->live_kx : active_trial_->live_ky;
    const double updated_live =
        std::clamp(0.70 * cur_live + 0.30 * k_obs, kCastCalibMobileMinGain, kCastCalibMobileMaxGain);
    active_trial_->record_axis_observation(axis, updated_live);
}

void CastAdaptiveCalibrator::record_trial_motion(bool is_direct, bool is_probing, bool is_retry) {
    if (active_trial_.has_value()) {
        active_trial_->record_motion(is_direct, is_probing, is_retry);
    }
}

void CastAdaptiveCalibrator::record_trial_rebound(double prev_gap_720, double cur_gap_720) {
    if (active_trial_.has_value()) {
        active_trial_->record_rebound(prev_gap_720, cur_gap_720);
    }
}

void CastAdaptiveCalibrator::reject_trial(std::string_view reason) {
    if (active_trial_.has_value()) {
        active_trial_->reject(reason);
    }
}

bool CastAdaptiveCalibrator::commit_cast(bool hit_cast_success,
                                         bool stopped,
                                         std::string_view /*cancel_reason*/,
                                         const CastCalibrationStore* store) {
    if (!active_trial_.has_value()) {
        return false;
    }
    const CastTrialState trial = *active_trial_;
    active_trial_.reset();

    if (!hit_cast_success || stopped || trial.rejected || !trial.provisional.has_any()) {
        return false;
    }

    CastGainPair observed_stable{};
    bool updated = false;
    if (trial.provisional.kx.has_value()) {
        stable_kx_ = std::clamp(filter_.accept(0, *trial.provisional.kx, stable_kx_),
                                kCastCalibMobileMinGain, kCastCalibMobileMaxGain);
        if (samples_x_ < 1000000) ++samples_x_;
        observed_stable.kx = stable_kx_;
        updated = true;
    }
    if (trial.provisional.ky.has_value()) {
        stable_ky_ = std::clamp(filter_.accept(1, *trial.provisional.ky, stable_ky_),
                                kCastCalibMobileMinGain, kCastCalibMobileMaxGain);
        if (samples_y_ < 1000000) ++samples_y_;
        observed_stable.ky = stable_ky_;
        updated = true;
    }
    if (updated && total_samples_ < 1000000) {
        ++total_samples_;
    }

    if (updated && !explicit_test_override_ && store != nullptr && store->has_path() && active_key_.valid()) {
        (void)store->save(active_key_, observed_stable);
    }
    return updated;
}

void RouteRecastTracker::arm(const FishShadow& target,
                             double start_dist_720,
                             double start_walk_s,
                             double started_at_s) {
    active_ = true;
    ready_ = false;
    target_ = target;
    start_dist_720_ = std::isfinite(start_dist_720) ? std::max(0.0, start_dist_720) : 0.0;
    start_walk_s_ = std::isfinite(start_walk_s) ? start_walk_s : 0.0;
    started_at_s_ = std::isfinite(started_at_s) ? started_at_s : 0.0;
}

void RouteRecastTracker::reset() noexcept {
    active_ = false;
    ready_ = false;
    target_ = {};
    start_dist_720_ = 0.0;
    start_walk_s_ = 0.0;
    started_at_s_ = 0.0;
}

bool RouteRecastTracker::expired(double walk_s, double now_s) const noexcept {
    if (!active_) {
        return true;
    }
    return ((walk_s - start_walk_s_) + 1e-9) >= kMaxWalkS ||
           ((now_s - started_at_s_) + 1e-9) >= kMaxWallS;
}

std::optional<FishShadow> RouteRecastTracker::observe(
    const std::vector<FishShadow>& fishes,
    double scale,
    double walk_s,
    const std::function<double(const FishShadow&)>& dist_720_fn) {
    if (!active_) {
        return std::nullopt;
    }
    const double s = std::max(0.25, scale);
    const FishShadow* matched = nullptr;
    double best_d_720 = kMatchRadiusPx720 + 1.0;
    for (const auto& f : fishes) {
        if (f.is_gold != target_.is_gold) {
            continue;
        }
        const double d_720 = std::hypot(static_cast<double>(f.cx - target_.cx),
                                        static_cast<double>(f.cy - target_.cy)) / s;
        if (d_720 <= kMatchRadiusPx720 && d_720 < best_d_720) {
            best_d_720 = d_720;
            matched = &f;
        }
    }
    if (matched == nullptr) {
        return std::nullopt;
    }
    target_ = *matched;
    const double cur_dist_720 = dist_720_fn ? dist_720_fn(*matched) : start_dist_720_;
    ready_ = (((walk_s - start_walk_s_) + 1e-9) >= kMinWalkBeforeRetryS) &&
             (((start_dist_720_ - cur_dist_720) + 1e-9) >= kMinCloserPx720);
    return ready_ ? std::optional<FishShadow>(*matched) : std::nullopt;
}

} // namespace petit
