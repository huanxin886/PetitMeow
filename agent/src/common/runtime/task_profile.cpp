#include "petit/common/runtime/task_profile.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <sstream>
#include <unordered_set>

#include "petit/common/runtime/log.hpp"

namespace petit::common {
namespace {

constexpr std::size_t kMaxTaskProfileFileBytes = 2u * 1024u * 1024u;
constexpr int kMaxMergeDepth = 16;

void deep_merge_objects(JsonValue& dst, const JsonValue& src, int depth) {
    if (depth >= kMaxMergeDepth || !dst.is_object() || !src.is_object()) {
        return;
    }
    auto& dst_map = dst.as_object();
    for (const auto& [k, v] : src.as_object()) {
        if (v.is_object()) {
            if (auto it = dst_map.find(k); it != dst_map.end() && it->second.is_object()) {
                deep_merge_objects(it->second, v, depth + 1);
                continue;
            }
        }
        dst.set(k, v);
    }
}

bool read_bounded_file(const std::filesystem::path& path, std::string& out) {
    // 分块有界读取（<= 2 MiB），避免 file_size + rdbuf TOCTOU 竞态与大文件 OOM。
    std::ifstream ifs(path, std::ios::in | std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }
    out.clear();
    out.reserve(4096u);
    std::array<char, 4096u> chunk{};
    while (ifs.read(chunk.data(), static_cast<std::streamsize>(chunk.size())) || ifs.gcount() > 0) {
        const auto got = static_cast<std::size_t>(ifs.gcount());
        if (out.size() + got > kMaxTaskProfileFileBytes) {
            out.clear();
            return false;
        }
        out.append(chunk.data(), got);
        if (ifs.eof()) {
            break;
        }
    }
    if (ifs.bad()) {
        out.clear();
        return false;
    }
    return true;
}

} // namespace

TaskProfileView TaskProfileView::section(std::string_view key) const noexcept {
    if (!valid()) {
        return TaskProfileView(nullptr);
    }
    const auto* child = node_->find(key);
    if (child == nullptr || !child->is_object()) {
        return TaskProfileView(nullptr);
    }
    return TaskProfileView(child);
}

int TaskProfileView::read_int(std::string_view key, int fallback, int min_v, int max_v) const noexcept {
    const int clamped_fb = std::clamp(fallback, min_v, max_v);
    if (!valid()) {
        return clamped_fb;
    }
    const auto* v = node_->find(key);
    if (v == nullptr || !v->is_number()) {
        return clamped_fb;
    }
    const double raw_d = v->as_double(static_cast<double>(clamped_fb));
    if (!std::isfinite(raw_d)) {
        return clamped_fb;
    }
    // 先在浮点域裁剪到目标区间再四舍五入，防止超大有限值（如 1e30）触发 std::lround UB。
    const double bounded = std::clamp(raw_d, static_cast<double>(min_v), static_cast<double>(max_v));
    return std::clamp(static_cast<int>(std::lround(bounded)), min_v, max_v);
}

double TaskProfileView::read_double(std::string_view key, double fallback, double min_v, double max_v) const noexcept {
    const double clamped_fb = std::clamp(fallback, min_v, max_v);
    if (!valid()) {
        return clamped_fb;
    }
    const auto* v = node_->find(key);
    if (v == nullptr || !v->is_number()) {
        return clamped_fb;
    }
    const double raw_d = v->as_double(clamped_fb);
    if (!std::isfinite(raw_d)) {
        return clamped_fb;
    }
    return std::clamp(raw_d, min_v, max_v);
}

bool TaskProfileView::read_bool(std::string_view key, bool fallback) const noexcept {
    if (!valid()) {
        return fallback;
    }
    const auto* v = node_->find(key);
    if (v == nullptr || !v->is_bool()) {
        return fallback;
    }
    return v->as_bool(fallback);
}

std::string TaskProfileView::read_string(std::string_view key,
                                         std::string_view fallback,
                                         bool allow_empty) const {
    if (!valid()) {
        return std::string(fallback);
    }
    const auto* v = node_->find(key);
    if (v == nullptr || !v->is_string()) {
        return std::string(fallback);
    }
    const std::string s = v->as_string();
    if (s.empty()) {
        return allow_empty ? s : std::string(fallback);
    }
    return s;
}

Rect720 TaskProfileView::read_rect720(std::string_view key, int fx, int fy, int fw, int fh) const noexcept {
    const Rect720 fb{fx, fy, fw, fh};
    if (!valid()) {
        return fb;
    }
    const auto* v = node_->find(key);
    if (v == nullptr || !v->is_array()) {
        return fb;
    }
    const auto& arr = v->as_array();
    if (arr.size() != 4u) {
        return fb;
    }
    double vals[4]{};
    for (std::size_t i = 0; i < 4u; ++i) {
        if (!arr[i].is_number()) {
            return fb;
        }
        vals[i] = arr[i].as_double();
        if (!std::isfinite(vals[i])) {
            return fb;
        }
    }
    // 先裁剪浮点域再 lround，杜绝极端 JSON 数值触发整数溢出 UB。
    const int x = std::clamp(static_cast<int>(std::lround(std::clamp(vals[0], -2560.0, 2560.0))), -2560, 2560);
    const int y = std::clamp(static_cast<int>(std::lround(std::clamp(vals[1], -1440.0, 1440.0))), -1440, 1440);
    const int w = std::clamp(static_cast<int>(std::lround(std::clamp(vals[2], 0.0, 2560.0))), 0, 2560);
    const int h = std::clamp(static_cast<int>(std::lround(std::clamp(vals[3], 0.0, 1440.0))), 0, 1440);
    if (w <= 0 || h <= 0) {
        return fb;
    }
    return Rect720{x, y, w, h};
}

Point720 TaskProfileView::read_point720(std::string_view key, double fx, double fy) const noexcept {
    const Point720 fb{fx, fy};
    if (!valid()) {
        return fb;
    }
    const auto* v = node_->find(key);
    if (v == nullptr || !v->is_array()) {
        return fb;
    }
    const auto& arr = v->as_array();
    if (arr.size() != 2u || !arr[0].is_number() || !arr[1].is_number()) {
        return fb;
    }
    const double x = arr[0].as_double();
    const double y = arr[1].as_double();
    if (!std::isfinite(x) || !std::isfinite(y)) {
        return fb;
    }
    return Point720{std::clamp(x, -2560.0, 2560.0), std::clamp(y, -1440.0, 1440.0)};
}

Rect TaskProfileView::read_mapped_rect720(const CoordMapper& mapper,
                                          std::string_view key,
                                          int fx, int fy, int fw, int fh) const noexcept {
    const Rect720 r = read_rect720(key, fx, fy, fw, fh);
    return mapper.map_720(
        static_cast<double>(r.x), static_cast<double>(r.y),
        static_cast<double>(r.w), static_cast<double>(r.h));
}

Point TaskProfileView::read_mapped_point720(const CoordMapper& mapper,
                                            std::string_view key,
                                            double fx, double fy) const noexcept {
    const Point720 p = read_point720(key, fx, fy);
    return mapper.map_pt_720(p.x, p.y);
}

std::vector<std::string> TaskProfileView::read_string_list(
    std::string_view key,
    const std::vector<std::string>& fallback,
    bool allow_empty) const {
    if (!valid()) {
        return fallback;
    }
    const auto* v = node_->find(key);
    if (v == nullptr || !v->is_array()) {
        return fallback;
    }
    const auto& arr = v->as_array();
    // 仅显式空数组 [] 视作合法清空（allow_empty=true）；含非字符串元素或全为空串的畸形数组安全回退 fallback。
    if (arr.empty()) {
        return allow_empty ? std::vector<std::string>{} : fallback;
    }
    std::vector<std::string> out;
    std::unordered_set<std::string> seen;
    for (const auto& item : arr) {
        if (!item.is_string()) {
            return fallback;
        }
        const std::string s = item.as_string();
        if (s.empty()) continue;
        if (seen.insert(s).second) {
            out.push_back(s);
        }
    }
    if (out.empty()) {
        return fallback;
    }
    return out;
}

std::string TaskProfile::layer_fingerprint(const ResourceResolver* resolver, std::string_view rel_path) {
    if (resolver == nullptr || rel_path.empty()) {
        return {};
    }
    const auto paths = resolver->data_layer_paths(rel_path);
    std::ostringstream oss;
    oss << "n=" << paths.size();
    for (const auto& p : paths) {
        std::error_code ec_sz;
        const auto sz = std::filesystem::file_size(p, ec_sz);
        std::error_code ec_mt;
        const auto mt = std::filesystem::last_write_time(p, ec_mt);
        const std::string pstr = p.generic_string();
        oss << '|' << pstr.size() << ':' << pstr
            << '#' << (ec_sz ? 0ull : static_cast<unsigned long long>(sz))
            << '@' << (ec_mt ? 0ll : static_cast<long long>(mt.time_since_epoch().count()));
    }
    return oss.str();
}

TaskProfile TaskProfile::load(const ResourceResolver* resolver, std::string_view rel_path) {
    TaskProfile profile;
    if (resolver == nullptr || rel_path.empty()) {
        return profile;
    }
    const auto paths = resolver->data_layer_paths(rel_path);
    for (const auto& p : paths) {
        std::string raw;
        if (!read_bounded_file(p, raw)) {
            Logger::instance().log(LogLevel::Warn, "task_profile",
                                   "skip unreadable or oversized profile layer: " + p.filename().string(),
                                   /*to_stderr=*/true);
            continue;
        }
        auto parsed = parse_json(raw);
        if (!parsed.ok() || !parsed.value.is_object()) {
            Logger::instance().log(LogLevel::Warn, "task_profile",
                                   "skip invalid JSON profile layer: " + p.filename().string(),
                                   /*to_stderr=*/true);
            continue;
        }
        deep_merge_objects(profile.root_, parsed.value, 0);
        ++profile.loaded_layers_;
    }
    return profile;
}

TaskProfile TaskProfile::from_json_layers(const std::vector<std::string>& json_layers) {
    TaskProfile profile;
    for (const auto& raw : json_layers) {
        auto parsed = parse_json(raw);
        if (!parsed.ok() || !parsed.value.is_object()) {
            continue;
        }
        deep_merge_objects(profile.root_, parsed.value, 0);
        ++profile.loaded_layers_;
    }
    return profile;
}

} // namespace petit::common
