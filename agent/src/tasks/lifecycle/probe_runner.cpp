#include "petit/probe_runner.hpp"
#include "probe_internal.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/coastal_contour.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/ort_session.hpp"
#include "petit/png_loader.hpp"
#include "petit/tasks.hpp"
#include "petit/water_vision.hpp"

namespace petit {

namespace fs = std::filesystem;

namespace probe_detail {
fs::path utf8_to_path(std::string_view utf8) {
    return fs::path(std::u8string_view(
        reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}

// 按 '/' 与 '\\' 双分隔符扫描原始路径段，保证 Android/POSIX 下同样拦截 "foo\\..\\bar"。
bool has_parent_traversal(std::string_view raw, const fs::path& p) {
    std::size_t start = 0;
    while (start <= raw.size()) {
        std::size_t end = start;
        while (end < raw.size() && raw[end] != '/' && raw[end] != '\\') ++end;
        if (end - start == 2 && raw[start] == '.' && raw[start + 1] == '.') return true;
        if (end == raw.size()) break;
        start = end + 1;
    }
    for (const auto& part : p) {
        if (part == "..") return true;
    }
    return false;
}

std::optional<ProbeResponse> validate_safe_path(std::string_view raw,
                                                const char* field_name,
                                                fs::path& out) {
    if (raw.find('\0') != std::string_view::npos) {
        return make_error(kProbeExitInvalidRequest, "invalid_request",
                          std::string(field_name) + " contains NUL byte");
    }
    const fs::path p = utf8_to_path(raw);
    if (has_parent_traversal(raw, p)) {
        return make_error(kProbeExitIoError, "io_error",
                          std::string(field_name) + " contains forbidden '..' path segment");
    }
    out = p;
    return std::nullopt;
}

bool has_png_extension(const fs::path& p) {
    std::string ext = p.extension().string();
    for (char& ch : ext) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return ext == ".png";
}

Insets resolve_safe_insets(const ProbeOptions& opts) {
    if (opts.safe_insets != Insets{}) return opts.safe_insets;
    if (const char* env = std::getenv("PETIT_SAFE_INSETS"); env != nullptr && env[0] != '\0') {
        auto parsed = CoordMapper::parse_safe_insets(env);
        if (parsed.ok()) return parsed.value;
    }
    return {};
}

double round_digits(double v, int digits) {
    if (!std::isfinite(v)) return 0.0;
    double scale = 1.0;
    for (int i = 0; i < digits; ++i) scale *= 10.0;
    const double r = std::round(v * scale) / scale;
    return (r == 0.0) ? 0.0 : r;
}

ProbeResponse make_error(int exit_code, const char* error_code, std::string message) {
    JsonValue obj = JsonValue::object();
    obj.set("ok", false);
    obj.set("error_code", error_code);
    obj.set("error", std::move(message));
    return {exit_code, std::move(obj)};
}

JsonValue make_point_arr(int x, int y) {
    JsonValue arr = JsonValue::array();
    arr.push_back(x);
    arr.push_back(y);
    return arr;
}

JsonValue make_rect_arr(const Rect& r) {
    JsonValue arr = JsonValue::array();
    arr.push_back(r.x);
    arr.push_back(r.y);
    arr.push_back(r.w);
    arr.push_back(r.h);
    return arr;
}

CoordMapper build_mapper(int width, int height, const ResourceResolver& resolver, const ProbeOptions& opts) {
    CoordMapper mapper(width, height, resolve_safe_insets(opts));
    (void)mapper.load_profiles(resolver);
    return mapper;
}

std::optional<ProbeResponse> require_string_field(const JsonValue& req,
                                                  std::string_view key,
                                                  std::string& out) {
    const auto* v = req.find(key);
    if (!v || !v->is_string() || v->as_string().empty()) {
        return make_error(kProbeExitInvalidRequest, "invalid_request",
                          "missing or invalid string field '" + std::string(key) + "'");
    }
    out = v->as_string();
    return std::nullopt;
}

std::optional<ProbeResponse> load_png_checked(std::string_view raw_path,
                                              const char* field_name,
                                              bool allow_resolver_image,
                                              const ResourceResolver& resolver,
                                              LoadedImage& out) {
    if (raw_path.empty()) {
        return make_error(kProbeExitInvalidRequest, "invalid_request",
                          std::string(field_name) + " must be a non-empty valid string");
    }
    fs::path p;
    if (auto err = validate_safe_path(raw_path, field_name, p)) return err;
    fs::path resolved = p;
    if (allow_resolver_image && !p.is_absolute()) {
        if (const auto found = resolver.resolve_image(raw_path); found.has_value()) {
            resolved = *found;
        }
    }
    if (!has_png_extension(resolved)) {
        return make_error(kProbeExitIoError, "io_error",
                          std::string(field_name) + " only supports .png files: " + std::string(raw_path));
    }
    std::error_code ec;
    if (!fs::is_regular_file(resolved, ec) || ec) {
        return make_error(kProbeExitIoError, "io_error",
                          std::string(field_name) + " does not exist: " + std::string(raw_path));
    }
    auto decoded = load_png_file(resolved);
    if (!decoded.ok() || decoded.value.empty()) {
        return make_error(kProbeExitIoError, "io_error",
                          std::string("failed to decode ") + field_name + ": " + decoded.error);
    }
    out.img = std::move(decoded.value);
    out.resolved_path = std::move(resolved);
    return std::nullopt;
}

} // namespace probe_detail

namespace {

using namespace probe_detail;

constexpr std::size_t kMaxRequestBytes = 4u * 1024u * 1024u;
constexpr std::size_t kMaxScalesCount = 32u;

JsonValue make_vec3_arr(double a, double b, double c, int digits = 2) {
    JsonValue arr = JsonValue::array();
    arr.push_back(round_digits(a, digits));
    arr.push_back(round_digits(b, digits));
    arr.push_back(round_digits(c, digits));
    return arr;
}

std::optional<ProbeResponse> build_resolver(const JsonValue& req,
                                            const ProbeOptions& opts,
                                            ResourceResolver& out) {
    fs::path pi_root = opts.default_pi_root;
    if (const auto* v = req.find("pi_root"); v && !v->is_null()) {
        if (!v->is_string()) {
            return make_error(kProbeExitInvalidRequest, "invalid_request", "'pi_root' must be a string");
        }
        if (!v->as_string().empty()) {
            if (auto err = validate_safe_path(v->as_string(), "pi_root", pi_root)) return err;
        }
    }
    if (pi_root.empty()) {
        std::error_code ec;
        const auto cwd = fs::current_path(ec);
        pi_root = ec ? fs::path(".") : cwd;
    }
    ResourceResolver base = ResourceResolver::from_environment(pi_root);
    fs::path overrides_dir = base.overrides_root();
    if (!opts.default_overrides_dir.empty()) overrides_dir = opts.default_overrides_dir;
    if (const auto* v = req.find("overrides_dir"); v && !v->is_null()) {
        if (!v->is_string()) {
            return make_error(kProbeExitInvalidRequest, "invalid_request",
                              "'overrides_dir' must be a string");
        }
        if (!v->as_string().empty()) {
            if (auto err = validate_safe_path(v->as_string(), "overrides_dir", overrides_dir)) return err;
        }
    }
    out = ResourceResolver(base.resource_root(), overrides_dir);
    return std::nullopt;
}

std::optional<ProbeResponse> parse_roi_value(const JsonValue& val, int fw, int fh, Rect& out) {
    if (!val.is_array() || val.as_array().size() != 4) {
        return make_error(kProbeExitInvalidRequest, "invalid_request",
                          "'roi' must be a 4-element integer array [x, y, w, h]");
    }
    const auto& arr = val.as_array();
    int nums[4] = {0, 0, 0, 0};
    for (int i = 0; i < 4; ++i) {
        const auto& el = arr[static_cast<std::size_t>(i)];
        if (!el.is_number() || !std::isfinite(el.as_double()) || std::abs(el.as_double()) > 1e7) {
            return make_error(kProbeExitInvalidRequest, "invalid_request",
                              "'roi' elements must be finite numbers");
        }
        nums[i] = static_cast<int>(std::lround(el.as_double()));
    }
    if (nums[0] < 0 || nums[1] < 0 || nums[2] <= 0 || nums[3] <= 0) {
        return make_error(kProbeExitInvalidRequest, "invalid_request",
                          "'roi' requires x >= 0, y >= 0, w > 0, h > 0");
    }
    const Rect clamped = Rect{nums[0], nums[1], nums[2], nums[3]}.clamped(fw, fh);
    if (clamped.empty()) {
        return make_error(kProbeExitInvalidRequest, "invalid_request",
                          "'roi' does not intersect image bounds");
    }
    out = clamped;
    return std::nullopt;
}

std::optional<ProbeResponse> parse_scales(const JsonValue& req, std::vector<double>& out) {
    out.clear();
    const auto* v = req.find("scales");
    if (!v || v->is_null()) {
        out.push_back(1.0);
        return std::nullopt;
    }
    if (!v->is_array() || v->as_array().empty() || v->as_array().size() > kMaxScalesCount) {
        return make_error(kProbeExitInvalidRequest, "invalid_request",
                          "'scales' must be a non-empty array (max 32 elements)");
    }
    for (const auto& item : v->as_array()) {
        if (!item.is_number()) {
            return make_error(kProbeExitInvalidRequest, "invalid_request",
                              "'scales' elements must be positive numbers");
        }
        const double sc = item.as_double();
        if (!std::isfinite(sc) || sc <= 0.0 || sc > 4.0) {
            return make_error(kProbeExitInvalidRequest, "invalid_request",
                              "'scales' values must be in (0.0, 4.0]");
        }
        out.push_back(sc);
    }
    return std::nullopt;
}

enum class TplMode { Auto, Bgr, Gray, Rgba };

std::optional<ProbeResponse> parse_tpl_mode(const JsonValue& req, TplMode& out) {
    const auto* v = req.find("mode");
    if (!v || v->is_null()) { out = TplMode::Auto; return std::nullopt; }
    if (!v->is_string()) {
        return make_error(kProbeExitInvalidRequest, "invalid_request", "'mode' must be a string");
    }
    const std::string& m = v->as_string();
    if (m == "auto") { out = TplMode::Auto; return std::nullopt; }
    if (m == "bgr") { out = TplMode::Bgr; return std::nullopt; }
    if (m == "gray") { out = TplMode::Gray; return std::nullopt; }
    if (m == "rgba") { out = TplMode::Rgba; return std::nullopt; }
    return make_error(kProbeExitInvalidRequest, "invalid_request",
                      "'mode' must be one of: auto, bgr, gray, rgba");
}

struct PreparedTemplate {
    TplMode resolved_mode = TplMode::Bgr;
    Image tpl;
    Image mask;
    int base_w = 0;
    int base_h = 0;
};

bool has_partial_alpha(const ImageView& img) {
    if (img.channels() != 4) return false;
    for (int y = 0; y < img.height(); ++y) {
        const std::uint8_t* row = img.row(y);
        for (int x = 0; x < img.width(); ++x) {
            if (row[x * 4 + 3] < 255) return true;
        }
    }
    return false;
}

PreparedTemplate prepare_template(const Image& raw_tpl, TplMode req_mode) {
    PreparedTemplate out{};
    out.base_w = raw_tpl.width();
    out.base_h = raw_tpl.height();
    TplMode mode = req_mode;
    if (mode == TplMode::Auto) {
        if (raw_tpl.channels() == 4 && has_partial_alpha(raw_tpl.view())) mode = TplMode::Rgba;
        else if (raw_tpl.channels() == 1) mode = TplMode::Gray;
        else mode = TplMode::Bgr;
    }
    out.resolved_mode = mode;
    if (mode == TplMode::Gray) {
        out.tpl = to_gray8(raw_tpl.view());
    } else if (mode == TplMode::Rgba) {
        out.tpl = to_bgr24(raw_tpl.view());
        out.mask = extract_alpha_channel(raw_tpl.view());
    } else {
        out.tpl = to_bgr24(raw_tpl.view());
    }
    return out;
}

struct MultiScaleMatch {
    bool valid = false;
    double best_scale = 1.0;
    double cc_score = 0.0;
    double sq_score = 0.0;
    Rect box{};
};

MultiScaleMatch run_multiscale_match(const ImageView& frame,
                                     const Rect& roi,
                                     const PreparedTemplate& ptpl,
                                     const std::vector<double>& scales) {
    MultiScaleMatch best{};
    const ImageView sub = frame.subview(roi);
    if (sub.empty()) return best;

    const Image crop = (ptpl.resolved_mode == TplMode::Gray) ? to_gray8(sub) : to_bgr24(sub);
    double best_cc = -std::numeric_limits<double>::infinity();
    for (double sc : scales) {
        const int tw = std::max(1, static_cast<int>(std::lround(ptpl.base_w * sc)));
        const int th = std::max(1, static_cast<int>(std::lround(ptpl.base_h * sc)));
        if (crop.width() < tw || crop.height() < th) continue;
        Image scaled_tpl, scaled_mask;
        ImageView tpl_v = ptpl.tpl.view();
        ImageView mask_v = ptpl.mask.view();
        if (tw != ptpl.base_w || th != ptpl.base_h) {
            const InterpMode interp = (sc < 1.0) ? InterpMode::Area : InterpMode::Bilinear;
            scaled_tpl = resize(ptpl.tpl.view(), tw, th, interp);
            tpl_v = scaled_tpl.view();
            if (!ptpl.mask.empty()) {
                scaled_mask = resize(ptpl.mask.view(), tw, th, interp);
                mask_v = scaled_mask.view();
            }
        }
        const MatchResult cc = match_template_best(crop.view(), tpl_v, MatchMethod::CCoeffNormed, mask_v);
        if (!cc.valid) continue;
        const double cc_val = std::isfinite(cc.score) ? cc.score : 0.0;
        if (!best.valid || cc_val > best_cc) {
            best_cc = cc_val;
            const ImageView patch = crop.subview({cc.location.x, cc.location.y, tw, th});
            const double raw_sq = match_patch_score(patch, tpl_v, MatchMethod::OneMinusSqDiffNormed, mask_v);
            best.valid = true;
            best.best_scale = sc;
            best.cc_score = cc_val;
            best.sq_score = std::isfinite(raw_sq) ? raw_sq : 0.0;
            best.box = {roi.x + cc.location.x, roi.y + cc.location.y, tw, th};
        }
    }
    return best;
}

// 精确线性插值直方图分位数（与 numpy.percentile / petit::percentile 数学等价，避免大数组分配）。
double hist_percentile(const std::uint64_t* hist, int bins, int offset, std::uint64_t total, double q) {
    if (total == 0) return 0.0;
    const double pos = (std::clamp(q, 0.0, 100.0) / 100.0) * static_cast<double>(total - 1);
    const auto lo_idx = static_cast<std::uint64_t>(std::floor(pos));
    const auto hi_idx = static_cast<std::uint64_t>(std::ceil(pos));
    auto value_at = [&](std::uint64_t target) -> double {
        std::uint64_t acc = 0;
        for (int i = 0; i < bins; ++i) {
            acc += hist[i];
            if (acc > target) return static_cast<double>(i + offset);
        }
        return static_cast<double>(bins - 1 + offset);
    };
    const double vlo = value_at(lo_idx);
    if (lo_idx == hi_idx) return vlo;
    return vlo + (value_at(hi_idx) - vlo) * (pos - static_cast<double>(lo_idx));
}

ProbeResponse handle_match_template_region(const JsonValue& req, const ResourceResolver& resolver) {
    std::string img_path, tpl_path;
    if (auto err = require_string_field(req, "image_path", img_path)) return *err;
    if (auto err = require_string_field(req, "template_path", tpl_path)) return *err;

    TplMode mode = TplMode::Auto;
    if (auto err = parse_tpl_mode(req, mode)) return *err;
    std::vector<double> scales;
    if (auto err = parse_scales(req, scales)) return *err;

    LoadedImage frame, tpl;
    if (auto err = load_png_checked(img_path, "image_path", false, resolver, frame)) return *err;
    if (auto err = load_png_checked(tpl_path, "template_path", true, resolver, tpl)) return *err;

    Rect roi{0, 0, frame.img.width(), frame.img.height()};
    if (const auto* rv = req.find("roi"); rv && !rv->is_null()) {
        if (auto err = parse_roi_value(*rv, frame.img.width(), frame.img.height(), roi)) return *err;
    }

    const PreparedTemplate ptpl = prepare_template(tpl.img, mode);
    const MultiScaleMatch m = run_multiscale_match(frame.img.view(), roi, ptpl, scales);
    if (!m.valid) {
        return make_error(kProbeExitInvalidRequest, "invalid_request",
                          "ROI is smaller than scaled template across all scales");
    }

    JsonValue out = JsonValue::object();
    out.set("ok", true);
    out.set("roi", make_rect_arr(roi));
    out.set("template_size", make_point_arr(ptpl.base_w, ptpl.base_h));
    out.set("best_scale", round_digits(m.best_scale, 4));
    out.set("cc_score", round_digits(m.cc_score, 4));
    out.set("sq_score", round_digits(m.sq_score, 4));
    out.set("center", make_point_arr(m.box.x + m.box.w / 2, m.box.y + m.box.h / 2));
    out.set("box", make_rect_arr(m.box));
    return {kProbeExitOk, std::move(out)};
}

ProbeResponse handle_sample_region_colors(const JsonValue& req, const ResourceResolver& resolver) {
    std::string img_path;
    if (auto err = require_string_field(req, "image_path", img_path)) return *err;
    const auto* rv = req.find("roi");
    if (!rv || rv->is_null()) {
        return make_error(kProbeExitInvalidRequest, "invalid_request", "missing required field 'roi'");
    }

    LoadedImage frame;
    if (auto err = load_png_checked(img_path, "image_path", false, resolver, frame)) return *err;
    Rect roi{};
    if (auto err = parse_roi_value(*rv, frame.img.width(), frame.img.height(), roi)) return *err;

    const Image patch = to_bgr24(frame.img.subview(roi));
    const std::uint64_t total =
        static_cast<std::uint64_t>(patch.width()) * static_cast<std::uint64_t>(patch.height());
    if (total == 0) {
        return make_error(kProbeExitInvalidRequest, "invalid_request", "empty ROI after clamping");
    }

    std::array<std::uint64_t, 256> hb{}, hg{}, hr{}, hh{}, hs{}, hv{};
    std::array<std::uint64_t, 511> h_bg{}, h_gr{};
    std::vector<float> r_over_b;
    r_over_b.reserve(static_cast<std::size_t>(total));

    double sb = 0.0, sg = 0.0, sr = 0.0, sh = 0.0, ss = 0.0, sv = 0.0;
    std::uint64_t cream_cnt = 0;
    std::uint64_t charcoal_cnt = 0;

    for (int y = 0; y < patch.height(); ++y) {
        const std::uint8_t* row = patch.row(y);
        for (int x = 0; x < patch.width(); ++x) {
            const int b = row[x * 3 + 0], g = row[x * 3 + 1], r = row[x * 3 + 2];
            std::uint8_t ph = 0, ps = 0, pv = 0;
            bgr_to_hsv_pixel(static_cast<std::uint8_t>(b), static_cast<std::uint8_t>(g),
                             static_cast<std::uint8_t>(r), ph, ps, pv);
            ++hb[static_cast<std::size_t>(b)];
            ++hg[static_cast<std::size_t>(g)];
            ++hr[static_cast<std::size_t>(r)];
            ++hh[static_cast<std::size_t>(ph)];
            ++hs[static_cast<std::size_t>(ps)];
            ++hv[static_cast<std::size_t>(pv)];
            ++h_bg[static_cast<std::size_t>((b - g) + 255)];
            ++h_gr[static_cast<std::size_t>((g - r) + 255)];
            r_over_b.push_back(static_cast<float>(r) / static_cast<float>(std::max(b, 1)));
            sb += b; sg += g; sr += r; sh += ph; ss += ps; sv += pv;
            // 暖奶油对话气泡底色（对齐 DialogueDetector::has_cream_bubble_body）。
            if (b >= 190 && b <= 238 && g >= 215 && g <= 252 && r >= 220 && r <= 254 && r >= b + 10) {
                ++cream_cnt;
            }
            // 手机端交互胶囊炭棕底色 BGR (43,47,54) ±18。
            if (std::abs(b - 43) <= 18 && std::abs(g - 47) <= 18 && std::abs(r - 54) <= 18) {
                ++charcoal_cnt;
            }
        }
    }

    const std::size_t mid = r_over_b.size() / 2;
    std::nth_element(r_over_b.begin(), r_over_b.begin() + static_cast<std::ptrdiff_t>(mid), r_over_b.end());
    double med_rb = static_cast<double>(r_over_b[mid]);
    if (r_over_b.size() % 2 == 0) {
        const float lo = *std::max_element(r_over_b.begin(),
                                           r_over_b.begin() + static_cast<std::ptrdiff_t>(mid));
        med_rb = 0.5 * (static_cast<double>(lo) + med_rb);
    }

    auto build_stats = [&](double s0, double s1, double s2,
                           const std::array<std::uint64_t, 256>& h0,
                           const std::array<std::uint64_t, 256>& h1,
                           const std::array<std::uint64_t, 256>& h2) {
        const double inv = 1.0 / static_cast<double>(total);
        JsonValue st = JsonValue::object();
        st.set("mean", make_vec3_arr(s0 * inv, s1 * inv, s2 * inv, 2));
        for (const auto& [name, q] : std::array<std::pair<const char*, double>, 3>{
                 {{"p10", 10.0}, {"p50", 50.0}, {"p90", 90.0}}}) {
            st.set(name, make_vec3_arr(hist_percentile(h0.data(), 256, 0, total, q),
                                       hist_percentile(h1.data(), 256, 0, total, q),
                                       hist_percentile(h2.data(), 256, 0, total, q), 2));
        }
        return st;
    };

    JsonValue out = JsonValue::object();
    out.set("ok", true);
    out.set("roi", make_rect_arr(roi));
    out.set("pixel_count", static_cast<std::int64_t>(total));
    out.set("bgr", build_stats(sb, sg, sr, hb, hg, hr));
    out.set("hsv", build_stats(sh, ss, sv, hh, hs, hv));
    out.set("median_r_over_b", round_digits(med_rb, 4));
    out.set("median_b_minus_g", round_digits(hist_percentile(h_bg.data(), 511, -255, total, 50.0), 2));
    out.set("median_g_minus_r", round_digits(hist_percentile(h_gr.data(), 511, -255, total, 50.0), 2));
    out.set("cream_bubble_ratio",
            round_digits(static_cast<double>(cream_cnt) / static_cast<double>(total), 4));
    out.set("charcoal_pill_ratio",
            round_digits(static_cast<double>(charcoal_cnt) / static_cast<double>(total), 4));
    return {kProbeExitOk, std::move(out)};
}

std::optional<ProbeResponse> parse_string_array(const JsonValue& req,
                                                std::string_view key,
                                                std::vector<std::string>& out) {
    out.clear();
    const auto* v = req.find(key);
    if (!v || v->is_null()) return std::nullopt;
    if (!v->is_array()) {
        return make_error(kProbeExitInvalidRequest, "invalid_request",
                          "'" + std::string(key) + "' must be an array of paths");
    }
    for (const auto& item : v->as_array()) {
        if (!item.is_string() || item.as_string().empty()) {
            return make_error(kProbeExitInvalidRequest, "invalid_request",
                              "'" + std::string(key) + "' elements must be non-empty strings");
        }
        out.push_back(item.as_string());
    }
    return std::nullopt;
}

ProbeResponse handle_test_template(const JsonValue& req, const ResourceResolver& resolver) {
    std::string tpl_path;
    if (auto err = require_string_field(req, "template_path", tpl_path)) return *err;

    TplMode mode = TplMode::Auto;
    if (auto err = parse_tpl_mode(req, mode)) return *err;
    std::vector<double> scales;
    if (auto err = parse_scales(req, scales)) return *err;

    std::vector<std::string> pos_paths, neg_paths;
    if (auto err = parse_string_array(req, "positive_frames", pos_paths)) return *err;
    if (auto err = parse_string_array(req, "negative_frames", neg_paths)) return *err;

    LoadedImage tpl;
    if (auto err = load_png_checked(tpl_path, "template_path", true, resolver, tpl)) return *err;
    const PreparedTemplate ptpl = prepare_template(tpl.img, mode);
    const JsonValue* roi_val = req.find("roi");
    const bool has_roi = (roi_val != nullptr && !roi_val->is_null());

    auto eval_list = [&](const std::vector<std::string>& paths,
                         JsonValue& arr_out,
                         std::vector<double>& ccs_out) -> std::optional<ProbeResponse> {
        arr_out = JsonValue::array();
        ccs_out.clear();
        for (const auto& path_str : paths) {
            LoadedImage frame;
            if (auto err = load_png_checked(path_str, "frame", false, resolver, frame)) return err;
            Rect roi{0, 0, frame.img.width(), frame.img.height()};
            if (has_roi) {
                if (auto err = parse_roi_value(*roi_val, frame.img.width(), frame.img.height(), roi)) {
                    return err;
                }
            }
            const MultiScaleMatch m = run_multiscale_match(frame.img.view(), roi, ptpl, scales);
            if (!m.valid) {
                return make_error(kProbeExitInvalidRequest, "invalid_request",
                                  "ROI is smaller than scaled template for frame: " + path_str);
            }
            const double cc_r = round_digits(m.cc_score, 4);
            ccs_out.push_back(cc_r);
            JsonValue entry = JsonValue::object();
            entry.set("path", path_str);
            entry.set("cc_score", cc_r);
            entry.set("sq_score", round_digits(m.sq_score, 4));
            entry.set("best_scale", round_digits(m.best_scale, 4));
            entry.set("box", make_rect_arr(m.box));
            arr_out.push_back(std::move(entry));
        }
        return std::nullopt;
    };

    JsonValue pos_arr, neg_arr;
    std::vector<double> pos_ccs, neg_ccs;
    if (auto err = eval_list(pos_paths, pos_arr, pos_ccs)) return *err;
    if (auto err = eval_list(neg_paths, neg_arr, neg_ccs)) return *err;

    const double min_pos = pos_ccs.empty() ? 0.0 : *std::min_element(pos_ccs.begin(), pos_ccs.end());
    const double max_neg = neg_ccs.empty() ? 0.0 : *std::max_element(neg_ccs.begin(), neg_ccs.end());
    const double margin = (!pos_ccs.empty() && !neg_ccs.empty()) ? round_digits(min_pos - max_neg, 4) : 0.0;

    JsonValue out = JsonValue::object();
    out.set("ok", true);
    out.set("template_size", make_point_arr(ptpl.base_w, ptpl.base_h));
    out.set("positive", std::move(pos_arr));
    out.set("negative", std::move(neg_arr));
    out.set("min_positive_cc", round_digits(min_pos, 4));
    out.set("max_negative_cc", round_digits(max_neg, 4));
    out.set("separation_margin", margin);
    return {kProbeExitOk, std::move(out)};
}

ProbeResponse handle_nav_detect(const JsonValue& req, const ResourceResolver& resolver) {
    std::string img_path;
    if (auto err = require_string_field(req, "image_path", img_path)) return *err;

    std::string mode = "all";
    if (const auto* mv = req.find("mode"); mv && !mv->is_null()) {
        if (!mv->is_string()) {
            return make_error(kProbeExitInvalidRequest, "invalid_request", "'mode' must be a string");
        }
        if (!mv->as_string().empty()) {
            mode = mv->as_string();
        }
    }
    if (mode != "objects" && mode != "arrow" && mode != "dhash" && mode != "all") {
        return make_error(kProbeExitInvalidRequest, "invalid_request",
                          "'mode' must be one of: objects, arrow, dhash, all");
    }

    LoadedImage frame;
    if (auto err = load_png_checked(img_path, "image_path", false, resolver, frame)) return *err;

    const Image bgr = to_bgr24(frame.img.view());
    const std::string raw = nav_probe_detect_json(bgr.view(), mode);
    auto parsed = parse_json(raw);
    if (!parsed.ok() || !parsed.value.is_object()) {
        return make_error(kProbeExitInternalError, "internal_error",
                          "nav_probe_detect_json returned invalid JSON");
    }
    const auto* ok_field = parsed.value.find("ok");
    if (ok_field && ok_field->is_bool() && !ok_field->as_bool()) {
        const auto* err_field = parsed.value.find("error");
        return make_error(kProbeExitInternalError, "internal_error",
                          (err_field && err_field->is_string()) ? err_field->as_string()
                                                                : std::string("nav_detect failed"));
    }
    parsed.value.set("ok", true);
    return {kProbeExitOk, std::move(parsed.value)};
}

JsonValue build_coastal_ai_status_json(const CoastalAiBundle& bundle) {
    const auto& ort_rt = OrtRuntime::instance();
    JsonValue status = JsonValue::object();
    status.set("ort_available", ort_rt.available());
    status.set("ort_version", ort_rt.version_string());
    status.set("ort_api_version", static_cast<int>(ort_rt.api_version()));
    if (!ort_rt.available() && !ort_rt.last_error().empty()) {
        status.set("ort_error", ort_rt.last_error());
    }
    status.set("reticle_cls", bundle.reticle.ready());
    status.set("coastal_seg", bundle.segmenter.ready());
    status.set("fish_det", bundle.fish.ready());
    const auto& rep = bundle.load_report();
    status.set("inland_seg", bundle.inland_seg.ready());
    status.set("active_inland_version", bundle.active_inland_version());
    status.set("beach_seg", bundle.beach_seg.ready());
    status.set("beachcombing_det", bundle.beach_det.ready());
    status.set("beachcombing_det_crop", bundle.beach_crop_det.ready());
    status.set("real_cpu_cores", rep.inference.real_cpu_cores);
    status.set("hard_cap_threads", rep.inference.hard_cap_threads);
    status.set("effective_budget_threads", rep.inference.effective_budget());
    status.set("allow_parallel", rep.allow_parallel);

    auto make_model_status = [](const CoastalAiModelLoadStatus& st, bool ready_now) {
        JsonValue o = JsonValue::object();
        o.set("ready", ready_now);
        o.set("requested_precision", model_precision_to_string(st.requested));
        o.set("resolved_precision", model_precision_to_string(st.resolved));
        o.set("filename", st.filename);
        o.set("intra_threads", st.intra_threads);
        o.set("fell_back", st.fell_back);
        if (!st.fallback_reason.empty()) {
            o.set("fallback_reason", st.fallback_reason);
        }
        return o;
    };
    JsonValue models = JsonValue::object();
    models.set("reticle_cls", make_model_status(rep.reticle, bundle.reticle.ready()));
    models.set("coastal_seg", make_model_status(rep.coastal_seg, bundle.segmenter.ready()));
    models.set("fish_det", make_model_status(rep.fish_det, bundle.fish.ready()));
    models.set("inland_seg", make_model_status(rep.inland_seg, bundle.inland_seg.ready()));
    models.set("beach_seg", make_model_status(rep.beach_seg, bundle.beach_seg.ready()));
    models.set("beachcombing_det", make_model_status(rep.beachcombing_det, bundle.beach_det.ready()));
    models.set("beachcombing_det_crop", make_model_status(rep.beachcombing_det_crop, bundle.beach_crop_det.ready()));
    status.set("models", std::move(models));
    return status;
}

void log_coastal_ai_status_stderr(const CoastalAiBundle& bundle) {
    const auto& ort_rt = OrtRuntime::instance();
    std::cerr << "[petit-probe] CoastalAiBundle: ort="
              << (ort_rt.available()
                      ? (ort_rt.version_string() + "/api" + std::to_string(ort_rt.api_version()))
                      : ("degraded:" + ort_rt.last_error()))
              << " " << bundle.load_report().format_diag_summary()
              << '\n';
}

const char* bobber_state_name(BobberState st) {
    switch (st) {
    case BobberState::Hit: return "hit";
    case BobberState::Miss: return "miss";
    case BobberState::Red: return "red";
    case BobberState::None:
    default: return "none";
    }
}

ProbeResponse handle_inspect_coastal_ai(const JsonValue& req,
                                        const ResourceResolver& resolver,
                                        const ProbeOptions& opts) {
    CoastalAiBundle bundle;
    std::vector<std::string> ai_warnings;
    (void)bundle.load_from_resolver_with_options(resolver, CoastalAiLoadOptions::from_env(), &ai_warnings);
    for (const auto& warn : ai_warnings) {
        std::cerr << "[petit-probe] AI模型回退提示: " << warn << '\n';
    }
    log_coastal_ai_status_stderr(bundle);

    VisionBundle vision;
    (void)vision.bobber.load_from_resolver(resolver);
    vision.bobber.set_reticle_classifier(&bundle.reticle);

    TaskContext ctx{};
    ctx.resolver = &resolver;
    ctx.vision = &vision;
    ctx.coastal_ai = &bundle;

    bool use_onnx = true;
    if (const auto* uv = req.find("use_onnx"); uv && !uv->is_null()) {
        if (!uv->is_bool()) {
            return make_error(kProbeExitInvalidRequest, "invalid_request", "'use_onnx' must be a boolean");
        }
        use_onnx = uv->as_bool();
    }

    JsonValue out = JsonValue::object();
    out.set("ok", true);
    out.set("coastal_ai", build_coastal_ai_status_json(*ctx.coastal_ai));

    const auto* img_v = req.find("image_path");
    if (img_v && !img_v->is_null()) {
        if (!img_v->is_string() || img_v->as_string().empty()) {
            return make_error(kProbeExitInvalidRequest, "invalid_request",
                              "'image_path' must be a non-empty string");
        }
        LoadedImage frame;
        if (auto err = load_png_checked(img_v->as_string(), "image_path", false, resolver, frame)) {
            return *err;
        }
        const Image bgr = to_bgr24(frame.img.view());
        const CoordMapper mapper = build_mapper(bgr.width(), bgr.height(), resolver, opts);

        const CoastalSegmenterAI* seg_ai =
            (use_onnx && ctx.coastal_ai->segmenter.ready()) ? &ctx.coastal_ai->segmenter : nullptr;
        const BeachSegmenterAI* beach_seg_ai =
            (use_onnx && ctx.coastal_ai->beach_seg.ready()) ? &ctx.coastal_ai->beach_seg : nullptr;
        const FishDetectorOnnx* fish_ai =
            (use_onnx && ctx.coastal_ai->fish.ready()) ? &ctx.coastal_ai->fish : nullptr;
        const ReticleClassifierAI* reticle_ai =
            (use_onnx && ctx.coastal_ai->reticle.ready()) ? &ctx.coastal_ai->reticle : nullptr;

        bool force_beach_seg = false;
        if (const auto* fbv = req.find("force_beach_seg"); fbv && fbv->is_bool()) {
            force_beach_seg = fbv->as_bool();
        }
        const CoastalSceneSegment scene =
            segment_coastal_scene(bgr.view(), seg_ai, &mapper, use_onnx, beach_seg_ai, force_beach_seg);
        const PierObstacleState pier = analyze_pier_obstacle(scene.pier_mask_small.view());
        const auto fishes = detect_fish_shadows(bgr.view(), mapper, &scene.ocean, nullptr,
                                                use_onnx, std::nullopt, "all",
                                                fish_ai, scene.pier_mask_small.view());
        const BobberHit bh = ctx.vision->bobber.detect(bgr.view(), mapper, std::nullopt, reticle_ai);

        out.set("width", bgr.width());
        out.set("height", bgr.height());

        JsonValue sc = JsonValue::object();
        sc.set("from_onnx", scene.from_onnx);
        sc.set("used_beach_seg_onnx", scene.used_beach_seg_onnx);
        sc.set("used_tidal_branch", scene.ocean.used_tidal_branch);
        sc.set("raw_deep_ocean_ratio", round_digits(scene.raw_deep_ocean_ratio, 4));
        sc.set("ocean_ratio", round_digits(scene.ocean.ocean_ratio, 4));
        sc.set("tidal_ratio", round_digits(scene.tidal_ratio, 4));
        sc.set("on_tidal_flat", scene.on_tidal_flat);
        sc.set("beach_sand_ratio", round_digits(scene.beach_sand_ratio, 4));
        sc.set("inland_grass_ratio", round_digits(scene.inland_grass_ratio, 4));
        sc.set("ocean_area_720", scene.ocean.ocean_area_720);
        sc.set("pier_ratio", round_digits(scene.pier_ratio, 4));
        sc.set("pier_detected", pier.detected);
        sc.set("pier_ahead_px", pier.ahead_px);
        sc.set("pier_near_feet_px", pier.near_feet_px);
        sc.set("pier_total_px", pier.total_px);
        out.set("scene", std::move(sc));

        JsonValue farr = JsonValue::array();
        for (const auto& f : fishes) {
            JsonValue fo = JsonValue::object();
            fo.set("center", make_point_arr(f.cx, f.cy));
            fo.set("box", make_rect_arr(f.box));
            fo.set("score", round_digits(f.score, 4));
            fo.set("is_gold", f.is_gold);
            fo.set("from_onnx", f.from_onnx);
            fo.set("branch", f.branch);
            farr.push_back(std::move(fo));
        }
        out.set("fish_count", static_cast<int>(fishes.size()));
        out.set("fishes", std::move(farr));

        JsonValue bo = JsonValue::object();
        bo.set("state", bobber_state_name(bh.state));
        bo.set("center", make_point_arr(bh.center.x, bh.center.y));
        bo.set("score", round_digits(bh.score, 4));
        bo.set("ai_used", bh.ai_used);
        bo.set("ai_label", reticle_class_to_string(bh.ai_label));
        bo.set("ai_confidence", round_digits(bh.ai_confidence, 4));
        out.set("bobber", std::move(bo));
    }

    return {kProbeExitOk, std::move(out)};
}

std::optional<ProbeResponse> read_stream_limited(std::istream& in, std::string& out) {
    out.clear();
    char buf[8192];
    while (in.good()) {
        in.read(buf, sizeof(buf));
        const std::streamsize got = in.gcount();
        if (got > 0) {
            if (out.size() + static_cast<std::size_t>(got) > kMaxRequestBytes) {
                return make_error(kProbeExitInvalidRequest, "invalid_request",
                                  "request JSON exceeds 4 MiB limit");
            }
            out.append(buf, static_cast<std::size_t>(got));
        }
    }
    if (in.bad()) {
        return make_error(kProbeExitIoError, "io_error", "failed reading request JSON from stdin");
    }
    return std::nullopt;
}

int write_response(std::ostream& out, const ProbeResponse& resp) {
    out << resp.body.dump() << '\n';
    out.flush();
    return resp.exit_code;
}

} // namespace

ProbeResponse run_probe_request(const JsonValue& req, const ProbeOptions& opts) {
    try {
        if (!req.is_object()) {
            return make_error(kProbeExitInvalidRequest, "invalid_request",
                              "request root must be a JSON object");
        }
        std::string op;
        if (auto err = require_string_field(req, "op", op)) return *err;

        ResourceResolver resolver;
        if (auto err = build_resolver(req, opts, resolver)) return *err;
        if (op == "inspect_coastal_ai") return handle_inspect_coastal_ai(req, resolver, opts);
        if (op == "inspect_water_vision") return handle_inspect_water_vision(req, resolver, opts);
        if (op == "match_template_region") return handle_match_template_region(req, resolver);
        if (op == "sample_region_colors") return handle_sample_region_colors(req, resolver);
        if (op == "detect_incoming_call") return handle_detect_incoming_call(req, resolver, opts);
        if (op == "detect_game_state") return handle_detect_game_state(req, resolver, opts);
        if (op == "test_template") return handle_test_template(req, resolver);
        if (op == "nav_detect") return handle_nav_detect(req, resolver);
        return make_error(kProbeExitInvalidRequest, "invalid_request", "unsupported op: " + op);
    } catch (const std::exception& e) {
        return make_error(kProbeExitInternalError, "internal_error", e.what());
    } catch (...) {
        return make_error(kProbeExitInternalError, "internal_error", "unknown internal exception");
    }
}

int run_probe_cli(int argc, char** argv, std::istream& in, std::ostream& out) {
    try {
        if (argc < 3 || argv == nullptr || argv[1] == nullptr ||
            std::string_view(argv[1]) != "--probe") {
            return write_response(
                out,
                make_error(kProbeExitInvalidRequest, "invalid_request",
                           "usage: --probe <request_json_path_or_-> [--pi-root <dir>] [--overrides-dir <dir>]"));
        }

        std::string req_source;
        ProbeOptions opts{};
        for (int i = 2; i < argc; ++i) {
            if (argv[i] == nullptr) {
                return write_response(out, make_error(kProbeExitInvalidRequest, "invalid_request", "null argument"));
            }
            const std::string_view arg(argv[i]);
            if (arg == "--pi-root" || arg == "--overrides-dir") {
                if (i + 1 >= argc || argv[i + 1] == nullptr || argv[i + 1][0] == '\0') {
                    return write_response(
                        out, make_error(kProbeExitInvalidRequest, "invalid_request",
                                        std::string(arg) + " requires a directory value"));
                }
                fs::path val;
                if (auto err = validate_safe_path(argv[++i], arg == "--pi-root" ? "--pi-root" : "--overrides-dir", val)) {
                    return write_response(out, *err);
                }
                if (arg == "--pi-root") opts.default_pi_root = val;
                else opts.default_overrides_dir = val;
            } else if (arg.rfind("--pi-root=", 0) == 0 || arg.rfind("--overrides-dir=", 0) == 0) {
                const bool is_pi = (arg.rfind("--pi-root=", 0) == 0);
                const std::string_view raw_val = arg.substr(is_pi ? 10 : 16);
                if (raw_val.empty()) {
                    return write_response(
                        out, make_error(kProbeExitInvalidRequest, "invalid_request",
                                        std::string(is_pi ? "--pi-root" : "--overrides-dir") +
                                            " requires a non-empty directory value"));
                }
                fs::path val;
                if (auto err = validate_safe_path(raw_val, is_pi ? "--pi-root" : "--overrides-dir", val)) {
                    return write_response(out, *err);
                }
                if (is_pi) opts.default_pi_root = val;
                else opts.default_overrides_dir = val;
            } else if (arg != "-" && arg.rfind("--", 0) == 0) {
                return write_response(
                    out, make_error(kProbeExitInvalidRequest, "invalid_request",
                                    "unknown option: " + std::string(arg)));
            } else if (req_source.empty()) {
                req_source = std::string(arg);
            } else {
                return write_response(
                    out, make_error(kProbeExitInvalidRequest, "invalid_request",
                                    "unexpected extra argument: " + std::string(arg)));
            }
        }
        if (req_source.empty()) {
            return write_response(
                out, make_error(kProbeExitInvalidRequest, "invalid_request",
                                "missing <request_json_path_or_-> argument"));
        }

        std::string json_text;
        if (req_source == "-") {
            if (auto err = read_stream_limited(in, json_text)) return write_response(out, *err);
        } else {
            fs::path rp;
            if (auto err = validate_safe_path(req_source, "request path", rp)) {
                return write_response(out, *err);
            }
            std::error_code ec;
            if (!fs::is_regular_file(rp, ec) || ec) {
                return write_response(
                    out, make_error(kProbeExitIoError, "io_error",
                                    "request JSON file does not exist: " + req_source));
            }
            const auto fsz = fs::file_size(rp, ec);
            if (!ec && fsz > kMaxRequestBytes) {
                return write_response(
                    out, make_error(kProbeExitInvalidRequest, "invalid_request",
                                    "request JSON file exceeds 4 MiB limit"));
            }
            std::ifstream ifs(rp, std::ios::binary);
            if (!ifs.is_open()) {
                return write_response(
                    out, make_error(kProbeExitIoError, "io_error",
                                    "failed to open request JSON file: " + req_source));
            }
            if (auto err = read_stream_limited(ifs, json_text)) return write_response(out, *err);
        }

        auto parsed = parse_json(json_text);
        if (!parsed.ok()) {
            return write_response(
                out, make_error(kProbeExitInvalidRequest, "invalid_request",
                                "invalid request JSON: " + parsed.error));
        }
        return write_response(out, run_probe_request(parsed.value, opts));
    } catch (const std::exception& e) {
        return write_response(out, make_error(kProbeExitInternalError, "internal_error", e.what()));
    } catch (...) {
        return write_response(
            out, make_error(kProbeExitInternalError, "internal_error", "unknown internal exception"));
    }
}

int run_probe_cli(int argc, char** argv) {
    return run_probe_cli(argc, argv, std::cin, std::cout);
}

} // namespace petit
