#include "petit/cast_calibration.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <limits>
#include <sstream>
#include <system_error>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "petit/common/io/atomic_file.hpp"
#include "petit/common/math/stats.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/json_lite.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks.hpp"

namespace petit {

namespace {

namespace fs = std::filesystem;

bool is_ascii_alpha(unsigned char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

bool is_disallowed_system_prefix(const std::string& norm_lower) {
    static constexpr std::array<std::string_view, 14> kBlockedPrefixes = {
        "/system", "/vendor", "/product", "/apex", "/proc", "/sys",
        "/dev", "/etc", "/bin", "/sbin", "/root", "/boot",
        "c:/windows", "c:/program files",
    };
    if (norm_lower == "/" || norm_lower == "c:" || norm_lower == "c:/") {
        return true;
    }
    for (std::string_view pref : kBlockedPrefixes) {
        if (norm_lower == pref) return true;
        if (norm_lower.size() > pref.size() &&
            norm_lower.compare(0, pref.size(), pref) == 0 &&
            norm_lower[pref.size()] == '/') {
            return true;
        }
    }
    return false;
}

bool is_valid_mode_name(std::string_view mode) noexcept {
    if (mode.empty() || mode.size() > 64) {
        return false;
    }
    for (unsigned char c : mode) {
        const bool ok = (c >= 'a' && c <= 'z') ||
                        (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') ||
                        c == '_' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool is_valid_sector_name(std::string_view sector) noexcept {
    static constexpr std::array<std::string_view, 8> kSectors = {
        "right", "down_right", "down", "down_left",
        "left", "up_left", "up", "up_right",
    };
    return std::find(kSectors.begin(), kSectors.end(), sector) != kSectors.end();
}

bool is_valid_entry_key_resolution(std::string_view entry_key) noexcept {
    const std::size_t first_colon = entry_key.find(':');
    if (first_colon == std::string_view::npos || first_colon == 0) {
        return false;
    }
    const std::size_t second_colon = entry_key.find(':', first_colon + 1);
    const std::string_view res_part = (second_colon == std::string_view::npos)
                                          ? entry_key.substr(first_colon + 1)
                                          : entry_key.substr(first_colon + 1, second_colon - first_colon - 1);
    return is_calibration_resolution(res_part);
}

bool is_valid_gain(double value) noexcept {
    return std::isfinite(value) && value >= kCastCalibMinGain && value <= kCastCalibMaxGain;
}

double round4(double value) noexcept {
    return std::round(value * 10000.0) / 10000.0;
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

// 读取现存缓存文件中所有合法条目；损坏/版本不符/非法路径直接返回空表以便容错重写。
std::map<std::string, CastGainPair, std::less<>> load_all_valid_entries(
    const std::filesystem::path& file_path) {
    std::map<std::string, CastGainPair, std::less<>> out;
    if (file_path.empty() || !validate_safe_calibration_file_path(file_path)) {
        return out;
    }
    std::error_code ec;
    const fs::file_status st = fs::symlink_status(file_path, ec);
    if (ec || st.type() != fs::file_type::regular || is_reparse_or_symlink_path(file_path)) {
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
        if (k.empty() || !is_valid_entry_key_resolution(k)) {
            continue;
        }
        if (const auto pair = parse_gain_entry(v); pair.has_value()) {
            out.emplace(k, *pair);
        }
    }
    return out;
}

bool match_cast_aim_filename(std::string_view name, std::string_view mode) {
    const std::string p_base = std::string(mode) + "-";
    const std::string p_local = "local-" + std::string(mode) + "-";
    const std::string p_speed = "speed-" + std::string(mode) + "-";
    const std::string p_range = "range-" + std::string(mode) + "-";
    const std::string p_reach = "reach-" + std::string(mode) + "-";

    const std::array<std::pair<std::string_view, bool>, 3> sector_prefixes = {{
        {p_base, false},
        {p_local, false},
        {p_reach, false},
    }};
    for (const auto& [pref, require_sector] : sector_prefixes) {
        if (name.size() <= pref.size() + 5u || name.compare(0, pref.size(), pref) != 0) {
            continue;
        }
        if (name.compare(name.size() - 5u, 5u, ".json") != 0) {
            continue;
        }
        const std::string_view stem = name.substr(pref.size(), name.size() - pref.size() - 5u);
        const std::size_t dash = stem.find('-');
        if (dash == std::string_view::npos) {
            if (!require_sector && is_calibration_resolution(stem)) {
                return true;
            }
        } else {
            const std::string_view dims = stem.substr(0, dash);
            const std::string_view sector = stem.substr(dash + 1);
            if (is_calibration_resolution(dims) && is_valid_sector_name(sector)) {
                return true;
            }
        }
    }

    const std::array<std::string_view, 5> plain_prefixes = {
        p_base, p_local, p_speed, p_range, p_reach,
    };
    for (std::string_view pref : plain_prefixes) {
        if (name.size() <= pref.size() + 5u || name.compare(0, pref.size(), pref) != 0) {
            continue;
        }
        if (name.compare(name.size() - 5u, 5u, ".json") != 0) {
            continue;
        }
        const std::string_view rest = name.substr(pref.size(), name.size() - pref.size() - 5u);
        if (is_calibration_resolution(rest)) {
            return true;
        }
    }
    return false;
}

bool match_flick_filename(std::string_view name, std::string_view mode) {
    const std::string pref = std::string(mode) + "-";
    if (name.size() <= pref.size() + 5u || name.compare(0, pref.size(), pref) != 0) {
        return false;
    }
    if (name.compare(name.size() - 5u, 5u, ".json") != 0) {
        return false;
    }
    const std::string_view rest = name.substr(pref.size(), name.size() - pref.size() - 5u);
    return is_calibration_resolution(rest);
}

} // namespace

bool is_calibration_dimension(std::string_view value) noexcept {
    if (value.empty() || value.size() > 9u) {
        return false;
    }
    const unsigned char first = static_cast<unsigned char>(value[0]);
    if (first < '1' || first > '9') {
        return false;
    }
    for (std::size_t i = 1; i < value.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(value[i]);
        if (c < '0' || c > '9') {
            return false;
        }
    }
    return true;
}

bool is_calibration_resolution(std::string_view value) noexcept {
    const std::size_t x_pos = value.find('x');
    if (x_pos == std::string_view::npos) {
        return false;
    }
    const std::string_view w = value.substr(0, x_pos);
    const std::string_view h = value.substr(x_pos + 1);
    return is_calibration_dimension(w) && is_calibration_dimension(h);
}

std::optional<std::pair<int, int>> parse_calibration_resolution(std::string_view value) noexcept {
    const std::size_t x_pos = value.find('x');
    if (x_pos == std::string_view::npos) {
        return std::nullopt;
    }
    const std::string_view ws = value.substr(0, x_pos);
    const std::string_view hs = value.substr(x_pos + 1);
    if (!is_calibration_dimension(ws) || !is_calibration_dimension(hs)) {
        return std::nullopt;
    }
    auto parse_u = [](std::string_view s) noexcept -> std::optional<int> {
        std::int64_t acc = 0;
        for (char ch : s) {
            acc = acc * 10 + static_cast<std::int64_t>(ch - '0');
            if (acc > std::numeric_limits<int>::max()) {
                return std::nullopt;
            }
        }
        return static_cast<int>(acc);
    };
    const auto w = parse_u(ws);
    const auto h = parse_u(hs);
    if (!w.has_value() || !h.has_value()) {
        return std::nullopt;
    }
    return std::make_pair(*w, *h);
}

bool is_safe_calibration_subdir_name(std::string_view subdir) noexcept {
    if (subdir.empty() || subdir == "." || subdir == ".." || subdir.size() > 64u) {
        return false;
    }
    for (unsigned char c : subdir) {
        if (c < 0x20 || c == 0x7F) return false;
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' ||
            c == '"' || c == '<' || c == '>' || c == '|') {
            return false;
        }
    }
    return true;
}

bool is_safe_calibration_path_spec(std::string_view raw_path) {
    const std::string trimmed = common::trim_ascii(raw_path);
    if (trimmed.empty() || trimmed.size() > 260u) {
        return false;
    }
    if (trimmed.size() >= 2u &&
        ((trimmed[0] == '\\' && trimmed[1] == '\\') || (trimmed[0] == '/' && trimmed[1] == '/'))) {
        return false;
    }
    for (std::size_t i = 0; i < trimmed.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(trimmed[i]);
        if (c < 0x20 || c == 0x7F) return false;
        if (c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') return false;
        if (c == ':' && !(i == 1u && is_ascii_alpha(static_cast<unsigned char>(trimmed[0])))) {
            return false;
        }
    }

    std::string slash_norm = trimmed;
    std::replace(slash_norm.begin(), slash_norm.end(), '\\', '/');
    std::size_t pos = 0;
    while (pos <= slash_norm.size()) {
        const std::size_t next = slash_norm.find('/', pos);
        const std::size_t end = (next == std::string::npos) ? slash_norm.size() : next;
        const std::string_view seg(slash_norm.data() + pos, end - pos);
        if (seg == "..") {
            return false;
        }
        if (next == std::string::npos) break;
        pos = next + 1u;
    }

    std::string lower = common::to_lower_ascii(slash_norm);
    while (lower.size() > 1u && lower.back() == '/') {
        lower.pop_back();
    }
    return !is_disallowed_system_prefix(lower);
}

bool is_reparse_or_symlink_path(const std::filesystem::path& path) noexcept {
    if (path.empty()) {
        return false;
    }
#ifdef _WIN32
    // Windows 下 std::filesystem::is_symlink 可能放过 NTFS 目录联接点 (mklink /J)，
    // 必须检查 FILE_ATTRIBUTE_REPARSE_POINT (0x400) 与上游 #1578 对齐。
    constexpr DWORD kFileAttributeReparsePoint = 0x400u;
    const DWORD attrs = ::GetFileAttributesW(path.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & kFileAttributeReparsePoint) != 0u) {
        return true;
    }
#endif
    std::error_code ec;
    const fs::file_status st = fs::symlink_status(path, ec);
    if (ec) {
        return false;
    }
    return st.type() == fs::file_type::symlink;
}

bool validate_safe_calibration_file_path(const std::filesystem::path& file_path,
                                         const std::filesystem::path& allowed_root) {
    if (file_path.empty()) {
        return false;
    }
    const std::string path_str = file_path.string();
    if (!is_safe_calibration_path_spec(path_str)) {
        return false;
    }
    const fs::path fname = file_path.filename();
    if (fname.empty() || fname == "." || fname == "..") {
        return false;
    }

    // 检查文件本身：若存在，严禁为符号链接/重解析点且必须是常规文件。
    {
        std::error_code ec;
        const fs::file_status st = fs::symlink_status(file_path, ec);
        if (!ec && st.type() != fs::file_type::not_found) {
            if (is_reparse_or_symlink_path(file_path) || st.type() != fs::file_type::regular) {
                return false;
            }
        }
    }

    if (!allowed_root.empty()) {
        const fs::path norm_root = allowed_root.lexically_normal();
        const fs::path norm_file = file_path.lexically_normal();
        const fs::path rel = norm_file.lexically_relative(norm_root);
        if (rel.empty()) {
            return false;
        }
        fs::path cur = norm_root;
        for (const auto& part : rel) {
            if (part == "..") {
                return false;
            }
            cur /= part;
            std::error_code ec;
            const fs::file_status st = fs::symlink_status(cur, ec);
            if (ec || st.type() == fs::file_type::not_found) {
                continue;
            }
            if (is_reparse_or_symlink_path(cur)) {
                return false;
            }
            const bool is_leaf = (cur == norm_file);
            if (!is_leaf && st.type() != fs::file_type::directory) {
                return false;
            }
            if (is_leaf && st.type() != fs::file_type::regular) {
                return false;
            }
        }
        return true;
    }

    // 未指定根目录时校验直接父校准目录（例如 overrides / cast_aim_v2 / debug_root），
    // 防止通过符号链接或 NTFS 目录联接点重定向读写，同时不误伤系统根级只读链接（如 /sdcard -> /storage）。
    const fs::path parent = file_path.parent_path();
    if (!parent.empty()) {
        std::error_code ec;
        const fs::file_status pst = fs::symlink_status(parent, ec);
        if (!ec && pst.type() != fs::file_type::not_found) {
            if (is_reparse_or_symlink_path(parent) || pst.type() != fs::file_type::directory) {
                return false;
            }
        }
    }
    return true;
}

Result<std::optional<std::filesystem::path>> resolve_safe_calibration_dir(
    const std::filesystem::path& root,
    std::string_view subdir,
    std::string_view config_parent) {
    if (root.empty() || !is_safe_calibration_path_spec(root.string())) {
        return Result<std::optional<fs::path>>::failure(
            ErrorCode::TaskInvalidConfig, "Invalid calibration directory");
    }
    if (!is_safe_calibration_subdir_name(subdir)) {
        return Result<std::optional<fs::path>>::failure(
            ErrorCode::TaskInvalidConfig, "Invalid calibration directory");
    }
    if (!config_parent.empty() && !is_safe_calibration_subdir_name(config_parent)) {
        return Result<std::optional<fs::path>>::failure(
            ErrorCode::TaskInvalidConfig, "Invalid calibration directory");
    }

    fs::path dir = root;
    std::array<std::string_view, 2> parts = {config_parent, subdir};
    for (std::string_view part : parts) {
        if (part.empty()) {
            continue;
        }
        dir /= fs::path(part);
        std::error_code ec;
        const fs::file_status st = fs::symlink_status(dir, ec);
        if (ec) {
            if (ec == std::errc::no_such_file_or_directory || st.type() == fs::file_type::not_found) {
                return Result<std::optional<fs::path>>::success(std::nullopt);
            }
            return Result<std::optional<fs::path>>::failure(
                ErrorCode::TaskInvalidConfig, "Failed to inspect calibration directory: " + ec.message());
        }
        if (st.type() == fs::file_type::not_found) {
            return Result<std::optional<fs::path>>::success(std::nullopt);
        }
        if (is_reparse_or_symlink_path(dir) || st.type() != fs::file_type::directory) {
            return Result<std::optional<fs::path>>::failure(
                ErrorCode::TaskInvalidConfig, "Invalid calibration directory");
        }
    }
    return Result<std::optional<fs::path>>::success(std::optional<fs::path>(std::move(dir)));
}

Result<std::size_t> clear_calibration_files(const std::filesystem::path& root,
                                            std::string_view subdir,
                                            std::string_view mode) {
    if (!is_valid_mode_name(mode)) {
        return Result<std::size_t>::failure(ErrorCode::TaskInvalidConfig, "Invalid calibration mode");
    }
    const auto dir_res = resolve_safe_calibration_dir(root, subdir, "config");
    if (!dir_res.ok()) {
        return Result<std::size_t>::failure(dir_res.code, dir_res.error);
    }
    if (!dir_res.value.has_value()) {
        return Result<std::size_t>::success(0u);
    }
    const fs::path& dir = *dir_res.value;
    std::error_code ec;
    std::size_t removed = 0;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (ec) {
            return Result<std::size_t>::failure(
                ErrorCode::TaskInvalidConfig, "Failed to read calibration directory: " + ec.message());
        }
        const std::string name = entry.path().filename().string();
        bool matched = false;
        if (subdir == "cast_aim_v2") {
            matched = match_cast_aim_filename(name, mode);
        } else if (subdir == "flick_calibration") {
            matched = match_flick_filename(name, mode);
        } else {
            return Result<std::size_t>::failure(ErrorCode::TaskInvalidConfig, "Unsupported calibration subdir");
        }
        if (!matched) {
            continue;
        }
        std::error_code st_ec;
        const fs::file_status st = fs::symlink_status(entry.path(), st_ec);
        if (st_ec || st.type() != fs::file_type::regular || is_reparse_or_symlink_path(entry.path())) {
            continue;
        }
        std::error_code rm_ec;
        if (fs::remove(entry.path(), rm_ec) && !rm_ec) {
            ++removed;
        }
    }
    return Result<std::size_t>::success(removed);
}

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
    const double med = common::median_small(std::vector<double>(window));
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

bool CastCalibrationStore::validate_path() const {
    return !file_path_.empty() && validate_safe_calibration_file_path(file_path_);
}

std::filesystem::path CastCalibrationStore::resolve_cache_path(const TaskContext& ctx) {
    if (ctx.resolver != nullptr && !ctx.resolver->overrides_root().empty()) {
        const fs::path candidate = ctx.resolver->overrides_root() / "cast_calibration.json";
        if (validate_safe_calibration_file_path(candidate)) {
            return candidate;
        }
    }
    if (!ctx.debug_root.empty()) {
        const fs::path candidate = ctx.debug_root / "cast_calibration.json";
        if (validate_safe_calibration_file_path(candidate)) {
            return candidate;
        }
    }
    return {};
}

std::optional<CastGainPair> CastCalibrationStore::load(const CastCalibrationKey& key) const {
    if (!validate_path() || !key.valid()) {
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
    if (!validate_path() || !key.valid() || !observed_gain.has_any()) {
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
    return common::write_file_atomic(file_path_, root.dump(), common::AtomicWriteMode::Fast);
}

void CastAdaptiveCalibrator::reset_for_test(double kx, double ky, int n) {
    active_key_ = {};
    loaded_store_path_.clear();
    has_loaded_key_ = false;
    last_change_notice_.reset();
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
            const bool had_prev = has_loaded_key_ && active_key_.valid();
            const CastCalibrationKey prev_key = active_key_;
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
            bool loaded_from_store = false;
            if (store != nullptr && store->has_path() && key.valid()) {
                if (const auto loaded = store->load(key); loaded.has_value()) {
                    seed = *loaded;
                    loaded_from_store = true;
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

            const bool res_changed = had_prev && key.valid() &&
                                     (key.width != prev_key.width || key.height != prev_key.height);
            const bool spec_changed = had_prev && key.valid() &&
                                      (key.short_side != prev_key.short_side || key.dpi != prev_key.dpi);
            if (res_changed || spec_changed) {
                CastCalibrationChangeNotice notice{};
                notice.resolution_changed = res_changed;
                notice.display_spec_changed = spec_changed;
                notice.loaded_from_store = loaded_from_store;
                notice.prev_width = prev_key.width;
                notice.prev_height = prev_key.height;
                notice.cur_width = key.width;
                notice.cur_height = key.height;
                const std::string res_desc = std::to_string(prev_key.width) + "x" + std::to_string(prev_key.height) +
                                             " -> " + std::to_string(key.width) + "x" + std::to_string(key.height);
                if (res_changed) {
                    notice.message_cn = loaded_from_store
                        ? ("检测到画面分辨率变化（" + res_desc + "），已切换至对应分辨率抛竿校准缓存")
                        : ("检测到画面分辨率变化（" + res_desc + "），已重置抛竿倍率并按新分辨率重新校准");
                } else {
                    notice.message_cn = loaded_from_store
                        ? "检测到显示规格变化（短边/DPI），已切换至对应抛竿校准缓存"
                        : "检测到显示规格变化（短边/DPI），已重置抛竿倍率并重新校准";
                }
                last_change_notice_ = std::move(notice);
            } else {
                last_change_notice_.reset();
            }
        }
    }

    CastTrialState trial{};
    trial.live_kx = stable_kx_;
    trial.live_ky = stable_ky_;
    active_trial_ = std::move(trial);
}

std::optional<CastCalibrationChangeNotice> CastAdaptiveCalibrator::consume_change_notice() {
    std::optional<CastCalibrationChangeNotice> out = std::move(last_change_notice_);
    last_change_notice_.reset();
    return out;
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
    const int cx = (ax >= significant) ? std::clamp(samples_x_, 0, 2) : 2;
    const int cy = (ay >= significant) ? std::clamp(samples_y_, 0, 2) : 2;
    return std::clamp(std::min(cx, cy), 0, 2);
}

ReturnGainUpdateResult update_range_return_gain_720(double current_gain,
                                                    double sent_720,
                                                    double observed_720,
                                                    double prev_err_720,
                                                    double new_err_720,
                                                    double min_gain,
                                                    double max_gain) noexcept {
    ReturnGainUpdateResult out{};
    out.next_gain = current_gain;
    if (!std::isfinite(current_gain) || current_gain <= 1e-6 ||
        !std::isfinite(sent_720) || !std::isfinite(observed_720) ||
        !std::isfinite(prev_err_720) || !std::isfinite(new_err_720) ||
        !std::isfinite(min_gain) || !std::isfinite(max_gain) || min_gain > max_gain) {
        return out;
    }
    const bool closer = std::abs(new_err_720) < std::abs(prev_err_720);
    const bool crossed = (prev_err_720 * new_err_720) < 0.0;
    if (!closer && !crossed) {
        return out;
    }
    if (sent_720 == 0.0 || observed_720 == 0.0 || (sent_720 * observed_720) <= 0.0) {
        return out;
    }
    const double expected_travel = std::abs(sent_720) * current_gain;
    if (expected_travel < kCastCalibReturnMinTravelPx720 ||
        std::abs(observed_720) < kCastCalibReturnMinObservedPx720) {
        return out;
    }
    const double measured = std::abs(observed_720) / std::abs(sent_720);
    if (!std::isfinite(measured) || measured <= 1e-6) {
        return out;
    }
    const double ratio = measured / current_gain;
    if (ratio >= (1.0 / kCastCalibReturnGainAdjustRatio) && ratio <= kCastCalibReturnGainAdjustRatio) {
        return out;
    }
    double bounded = std::clamp(measured, min_gain, max_gain);
    // 跨过目标且误差未缩小：远边界裁剪可能低估实测位移（从而低估正向增益 k），再上调一档步进阻尼。
    if (crossed && !closer && bounded > current_gain) {
        bounded = std::min(max_gain, bounded * kCastCalibReturnGainAdjustRatio);
    }
    if (std::abs(bounded - current_gain) <= 1e-6) {
        return out;
    }
    out.next_gain = round4(bounded);
    out.measured_gain = round4(measured);
    out.updated = true;
    return out;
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
