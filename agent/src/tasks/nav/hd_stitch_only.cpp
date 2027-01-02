#include "petit/hd_stitch_only.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <limits>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "petit/common/io/atomic_file.hpp"
#include "petit/common/json/json_extract.hpp"
#include "petit/common/math/stats.hpp"
#include "petit/common/runtime/telemetry.hpp"
#include "petit/common/text/sha256.hpp"
#include "petit/common/vision/uid_mask.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/island_cache.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/nav/spherical_stitch.hpp"

namespace petit {

namespace nav {

namespace {

namespace fs = std::filesystem;

constexpr double kAspect16By9 = 16.0 / 9.0;
constexpr double kAspect16By9Tolerance = 0.03;
constexpr double kMinPairNccFloor = 0.15;
constexpr double kMaxPairNccCeil = 0.90;
constexpr double kMinOverlapRatio = 0.35;
constexpr double kMaxOverlapRatio = 0.75;
constexpr int kMinHdDimensionPx = 64;
constexpr int kDefaultAdaptiveBandPx = 28;
constexpr double kMinStallMeanDiff = 3.0;
constexpr double kMaxStallMeanDiff = 4.5;

std::int64_t wall_epoch_ms() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// 线程安全纯算术 UTC 日历拆分（Howard Hinnant civil_from_days），避免 gmtime 平台差异与锁竞争。
struct UtcCalendar {
    int year = 1970;
    unsigned month = 1;
    unsigned day = 1;
    unsigned hour = 0;
    unsigned minute = 0;
    unsigned second = 0;
};

UtcCalendar epoch_ms_to_utc(std::int64_t epoch_ms) noexcept {
    const std::int64_t clamped_ms = std::max<std::int64_t>(0, epoch_ms);
    const std::int64_t total_sec = clamped_ms / 1000;
    const std::int64_t days = total_sec / 86400;
    const std::int64_t sec_of_day = total_sec % 86400;

    const std::int64_t z = days + 719468;
    const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const std::uint64_t doe = static_cast<std::uint64_t>(z - era * 146097);
    const std::uint64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    std::int64_t y = static_cast<std::int64_t>(yoe) + era * 400;
    const std::uint64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const std::uint64_t mp = (5 * doy + 2) / 153;
    const unsigned d = static_cast<unsigned>(doy - (153 * mp + 2) / 5 + 1);
    const unsigned m = static_cast<unsigned>(mp < 10 ? mp + 3 : mp - 9);
    if (m <= 2) {
        ++y;
    }

    UtcCalendar out{};
    out.year = static_cast<int>(y);
    out.month = m;
    out.day = d;
    out.hour = static_cast<unsigned>(sec_of_day / 3600);
    out.minute = static_cast<unsigned>((sec_of_day % 3600) / 60);
    out.second = static_cast<unsigned>(sec_of_day % 60);
    return out;
}

std::uint32_t generate_entropy_u32(std::uint64_t seed_hint) noexcept {
    if (seed_hint != 0u) {
        std::uint64_t x = seed_hint ^ 0x9E3779B97F4A7C15ull;
        x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
        x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
        x ^= (x >> 31);
        return static_cast<std::uint32_t>(x & 0xFFFFFFFFu);
    }
    static std::atomic<std::uint64_t> g_counter{1};
    const std::uint64_t seq = g_counter.fetch_add(1, std::memory_order_relaxed);
    std::uint64_t mixed = static_cast<std::uint64_t>(wall_epoch_ms()) ^ (seq * 0x9E3779B97F4A7C15ull);
    try {
        std::random_device rd;
        mixed ^= (static_cast<std::uint64_t>(rd()) << 32) | static_cast<std::uint64_t>(rd());
    } catch (...) {
        // 某些受限沙盒环境 random_device 不可用时退回单调计数器混合值。
    }
    mixed = (mixed ^ (mixed >> 30)) * 0xBF58476D1CE4E5B9ull;
    mixed = (mixed ^ (mixed >> 27)) * 0x94D049BB133111EBull;
    mixed ^= (mixed >> 31);
    return static_cast<std::uint32_t>(mixed & 0xFFFFFFFFu);
}

// 1/8 下采样像素差判定相机是否触及地图物理边界停滞（压制海浪与雪花粒子抖动）。
bool is_viewport_stalled(const ImageView& prev, const ImageView& cur, const Rect& roi) {
    if (prev.empty() || cur.empty() || prev.width() != cur.width() || prev.height() != cur.height()) {
        return false;
    }
    const Rect rc = roi.clamped(prev.width(), prev.height());
    if (rc.w < 16 || rc.h < 16) {
        return mean_absdiff_gray(to_gray8(prev).view(), to_gray8(cur).view()) < 1.5;
    }
    const int sw = std::max(4, rc.w / 8);
    const int sh = std::max(4, rc.h / 8);
    const Image sa = resize(prev.subview(rc), sw, sh, InterpMode::Area);
    const Image sb = resize(cur.subview(rc), sw, sh, InterpMode::Area);
    const int ch = std::min(sa.channels(), sb.channels());
    if (ch <= 0) return false;

    std::vector<int> diffs;
    diffs.reserve(static_cast<std::size_t>(sw) * static_cast<std::size_t>(sh) * static_cast<std::size_t>(ch));
    std::int64_t sum = 0;
    for (int y = 0; y < sh; ++y) {
        const std::uint8_t* ra = sa.row(y);
        const std::uint8_t* rb = sb.row(y);
        for (int x = 0; x < sw * ch; ++x) {
            const int d = std::abs(static_cast<int>(ra[x]) - static_cast<int>(rb[x]));
            diffs.push_back(d);
            sum += d;
        }
    }
    if (diffs.empty()) return false;
    const double mean_d = static_cast<double>(sum) / static_cast<double>(diffs.size());
    if (mean_d > kMaxStallMeanDiff) return false;
    const std::size_t p75_idx = (diffs.size() * 3u) / 4u;
    std::nth_element(diffs.begin(), diffs.begin() + static_cast<std::ptrdiff_t>(p75_idx), diffs.end());
    return diffs[p75_idx] <= (mean_d <= kMinStallMeanDiff ? 2 : 1);
}

// 计算两张裁剪视口的相对位移（phase_correlate + 局部 ZNCC 精修）。
TileRegResult measure_frame_shift(const ImageView& prev_frame,
                                  const ImageView& cur_frame,
                                  const FlatGridCropSpec& crop_spec,
                                  bool apply_safe_crop,
                                  Vec2d hint_shift) {
    if (prev_frame.empty() || cur_frame.empty()) {
        return {};
    }
    const Rect r_prev = apply_safe_crop
                            ? crop_spec.resolve_crop(prev_frame)
                            : Rect{0, 0, prev_frame.width(), prev_frame.height()};
    const Rect r_cur = apply_safe_crop
                           ? crop_spec.resolve_crop(cur_frame)
                           : Rect{0, 0, cur_frame.width(), cur_frame.height()};
    if (r_prev.w < 32 || r_prev.h < 32 || r_prev.w != r_cur.w || r_prev.h != r_cur.h) {
        return {};
    }
    const Image a = to_bgr24(prev_frame.subview(r_prev));
    const Image b = to_bgr24(cur_frame.subview(r_cur));
    return register_tile_pair(a.view(), b.view(), hint_shift, /*refine_radius_px=*/20);
}

// 将拼接后的 BGR24 画布与覆盖掩膜转为 BGRA32：不可见像素保持透明并清零 RGB（对齐 PR #1896）。
Image build_rgba_canvas_with_clean_transparency(const ImageView& pano_bgr,
                                                const ImageView& valid_mask,
                                                std::int64_t* out_transparent_pixels) {
    const int w = pano_bgr.width();
    const int h = pano_bgr.height();
    Image out(w, h, PixelFormat::BGRA32, 0);
    if (w <= 0 || h <= 0) {
        if (out_transparent_pixels) *out_transparent_pixels = 0;
        return out;
    }

    Image aligned_mask;
    ImageView mask_view = valid_mask;
    if (!mask_view.empty() && (mask_view.width() != w || mask_view.height() != h)) {
        aligned_mask = resize(mask_view, w, h, InterpMode::Nearest);
        mask_view = aligned_mask.view();
    }

    const int src_ch = pano_bgr.channels();
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* src_row = pano_bgr.row(y);
        const std::uint8_t* m_row = mask_view.empty() ? nullptr : mask_view.row(y);
        std::uint8_t* dst_row = out.row(y);
        for (int x = 0; x < w; ++x) {
            const bool is_valid = (m_row == nullptr) || (m_row[x] != 0);
            std::uint8_t* dp = dst_row + static_cast<std::size_t>(x) * 4u;
            if (!is_valid) {
                dp[0] = 0;
                dp[1] = 0;
                dp[2] = 0;
                dp[3] = 0;
            } else if (src_ch >= 3) {
                const std::uint8_t* sp = src_row + static_cast<std::size_t>(x) * static_cast<std::size_t>(src_ch);
                dp[0] = sp[0];
                dp[1] = sp[1];
                dp[2] = sp[2];
                dp[3] = 255;
            } else {
                const std::uint8_t g = src_row[x];
                dp[0] = g;
                dp[1] = g;
                dp[2] = g;
                dp[3] = 255;
            }
        }
    }
    if (out_transparent_pixels) {
        std::int64_t t_cnt = 0;
        for (int y = 0; y < h; ++y) {
            const std::uint8_t* row = out.row(y);
            for (int x = 0; x < w; ++x) {
                if (row[static_cast<std::size_t>(x) * 4u + 3u] == 0) {
                    ++t_cnt;
                }
            }
        }
        *out_transparent_pixels = t_cnt;
    }
    return out;
}

std::int64_t count_transparent_pixels_bgra(const ImageView& img) noexcept {
    if (img.empty() || img.channels() < 4) return 0;
    std::int64_t count = 0;
    const int ch = img.channels();
    for (int y = 0; y < img.height(); ++y) {
        const std::uint8_t* row = img.row(y);
        for (int x = 0; x < img.width(); ++x) {
            if (row[static_cast<std::size_t>(x) * static_cast<std::size_t>(ch) + 3u] == 0) {
                ++count;
            }
        }
    }
    return count;
}

OuterBorderLandRatios compute_canvas_border_ratios(const ImageView& img, int band_px) {
    OuterBorderLandRatios r{};
    if (img.empty()) return r;
    const Image bgr = to_bgr24(img);
    const int eff_band = std::clamp(band_px, 8, std::max(8, std::min(bgr.width(), bgr.height()) / 4));
    r.north = border_land_ratio(bgr.view(), 0, eff_band);
    r.south = border_land_ratio(bgr.view(), 1, eff_band);
    r.west = border_land_ratio(bgr.view(), 2, eff_band);
    r.east = border_land_ratio(bgr.view(), 3, eff_band);
    return r;
}

JsonValue border_ratios_to_json(const OuterBorderLandRatios& b) {
    JsonValue obj = JsonValue::object();
    obj.set("north", b.north);
    obj.set("south", b.south);
    obj.set("west", b.west);
    obj.set("east", b.east);
    return obj;
}

std::string residual_bucket_label(double median_residual_px) {
    if (!std::isfinite(median_residual_px) || median_residual_px < 0.0) {
        return "unknown";
    }
    if (median_residual_px < 1.0) return "lt_1";
    if (median_residual_px < 2.0) return "1_to_2";
    return "ge_2";
}

// 受限质量摘要遥测：默认关闭，仅用户显式启用时发射，严禁携带路径、哈希、UID、昵称、坐标或错误原文。
void emit_optional_quality_summary(TaskContext& ctx,
                                   const HdStitchConfig& cfg,
                                   const HdStitchResult& res,
                                   double duration_s) {
    if (!cfg.share_quality_telemetry) {
        return;
    }
    const int duration_bucket_10s =
        static_cast<int>(std::max(0.0, std::floor(duration_s / 10.0))) * 10;
    JsonValue payload = JsonValue::object();
    payload.set("event", std::string("task_summary"));
    payload.set("task", std::string(kHdStitchActionName));
    payload.set("mode", std::string(hd_stitch_mode_wire_name(cfg.mode)));
    payload.set("stage", res.stage);
    payload.set("ok", res.ok);
    payload.set("early_stop", res.early_stop);
    payload.set("duration_bucket_10s", duration_bucket_10s);
    if (res.stitched_count > 0) {
        payload.set("residual_bucket", residual_bucket_label(res.median_residual_px));
    }
    ctx.emit_metric_json(payload);
}

// RAII 地图与区域负荷显示关闭守卫，确保任意提前返回或异常路径下均恢复游戏界面状态。
class ScopedHdMapGuard {
public:
    ScopedHdMapGuard(TaskContext& ctx,
                     const std::function<bool(TaskContext&)>& close_fn,
                     const std::function<bool(TaskContext&, bool)>& grid_fn) noexcept
        : ctx_(&ctx), close_fn_(close_fn), grid_fn_(grid_fn) {}

    ~ScopedHdMapGuard() noexcept { close_all(); }

    ScopedHdMapGuard(const ScopedHdMapGuard&) = delete;
    ScopedHdMapGuard& operator=(const ScopedHdMapGuard&) = delete;

    void mark_map_open() noexcept { map_open_ = true; }
    void mark_region_grid_enabled() noexcept { region_grid_enabled_ = true; }

    void restore_region_grid() noexcept {
        if (!region_grid_enabled_ || ctx_ == nullptr) return;
        region_grid_enabled_ = false;
        try {
            if (!ctx_->should_stop() && grid_fn_) {
                (void)grid_fn_(*ctx_, false);
            }
        } catch (...) {
        }
    }

    void close_all() noexcept {
        restore_region_grid();
        if (!map_open_ || ctx_ == nullptr) return;
        map_open_ = false;
        try {
            if (close_fn_) {
                (void)close_fn_(*ctx_);
            }
        } catch (...) {
        }
    }

private:
    TaskContext* ctx_ = nullptr;
    std::function<bool(TaskContext&)> close_fn_;
    std::function<bool(TaskContext&, bool)> grid_fn_;
    bool map_open_ = false;
    bool region_grid_enabled_ = false;
};

struct EffectiveRuntimeOps {
    std::function<bool(TaskContext&)> open_map;
    std::function<bool(TaskContext&)> close_map;
    std::function<bool(TaskContext&)> ensure_max_zoom;
    std::function<bool(TaskContext&, bool)> set_region_load_grid;
    std::function<void(TaskContext&, int, int, int, int, int)> swipe_no_inertia;
    std::function<void(TaskContext&, double)> sleep_s;
    std::function<fs::path(const TaskContext&, const fs::path&)> resolve_pi_root;
};

EffectiveRuntimeOps resolve_runtime_ops(const HdStitchRuntimeHooks* hooks) {
    EffectiveRuntimeOps ops{};
    ops.open_map = (hooks && hooks->open_map)
                       ? hooks->open_map
                       : [](TaskContext& c) { return open_mobile_map(c, 1.35, nullptr, nullptr); };
    ops.close_map = (hooks && hooks->close_map)
                        ? hooks->close_map
                        : [](TaskContext& c) { return close_mobile_map(c, 0.45); };
    ops.ensure_max_zoom = (hooks && hooks->ensure_max_zoom)
                              ? hooks->ensure_max_zoom
                              : [](TaskContext& c) { return ensure_max_map_zoom(c, 0.0); };
    ops.set_region_load_grid = (hooks && hooks->set_region_load_grid)
                                   ? hooks->set_region_load_grid
                                   : [](TaskContext& c, bool on) { return set_mobile_region_load_grid(c, on); };
    ops.swipe_no_inertia =
        (hooks && hooks->swipe_no_inertia)
            ? hooks->swipe_no_inertia
            : [](TaskContext& c, int x0, int y0, int x1, int y1, int dur_ms) {
                  swipe_controlled_no_inertia(c, x0, y0, x1, y1, dur_ms, 12, 0.08, 380);
              };
    ops.sleep_s = (hooks && hooks->sleep_s)
                      ? hooks->sleep_s
                      : [](TaskContext& c, double s) { sleep_interruptible(c, s); };
    ops.resolve_pi_root =
        (hooks && hooks->resolve_pi_root)
            ? hooks->resolve_pi_root
            : [](const TaskContext& c, const fs::path& p) { return resolve_pi_root(c, p); };
    return ops;
}

} // namespace

std::string_view hd_stitch_mode_wire_name(HdStitchMode mode) noexcept {
    switch (mode) {
    case HdStitchMode::PlanarGrid:
        return "planar_grid";
    case HdStitchMode::HdDrag:
    default:
        return "hd_drag";
    }
}

HdStitchMode parse_hd_stitch_mode(std::string_view raw, HdStitchMode fallback) noexcept {
    if (raw == "planar_grid" || raw == "planar" || raw == "flat_grid") {
        return HdStitchMode::PlanarGrid;
    }
    if (raw == "hd_drag" || raw == "hd" || raw == "stitch_hd") {
        return HdStitchMode::HdDrag;
    }
    return fallback;
}

HdStitchConfig HdStitchConfig::from_json(std::string_view json_text) {
    HdStitchConfig cfg{};
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) {
        return cfg;
    }
    const JsonValue& o = parsed.value;
    const std::string root = common::json_string(o, "pi_root");
    if (!root.empty()) {
        cfg.pi_root = fs::path(root);
    }
    const std::string mode_str = common::json_string_any(o, {"stitch_mode", "mode", "map_source"});
    if (!mode_str.empty()) {
        cfg.mode = parse_hd_stitch_mode(mode_str, cfg.mode);
    }
    cfg.max_cols = std::clamp(common::json_int(o, "max_cols", cfg.max_cols), 1, 24);
    cfg.max_rows = std::clamp(common::json_int(o, "max_rows", cfg.max_rows), 1, 24);
    cfg.overlap_ratio = std::clamp(
        common::json_double(o, "overlap_ratio", cfg.overlap_ratio), kMinOverlapRatio, kMaxOverlapRatio);
    cfg.min_pair_ncc = std::clamp(
        common::json_double(o, "min_pair_ncc", cfg.min_pair_ncc), kMinPairNccFloor, kMaxPairNccCeil);
    cfg.max_median_residual_px = std::clamp(
        common::json_double(o, "max_median_residual_px", cfg.max_median_residual_px), 0.5, 25.0);
    cfg.max_turn_dy_height_ratio = std::clamp(
        common::json_double(o, "max_turn_dy_height_ratio", cfg.max_turn_dy_height_ratio), 0.25, 0.85);
    cfg.tile_size_px = std::clamp(common::json_double(o, "tile_size_px", cfg.tile_size_px), 8.0, 256.0);
    cfg.enable_staggered_return = common::json_bool(o, "enable_staggered_return", cfg.enable_staggered_return);
    cfg.enable_south_edge_supplement =
        common::json_bool(o, "enable_south_edge_supplement", cfg.enable_south_edge_supplement);
    cfg.require_16_by_9 = common::json_bool(o, "require_16_by_9", cfg.require_16_by_9);
    cfg.apply_safe_crop = common::json_bool(o, "apply_safe_crop", cfg.apply_safe_crop);
    cfg.repair_black_holes = common::json_bool(o, "repair_black_holes", cfg.repair_black_holes);
    cfg.share_quality_telemetry =
        common::json_bool(o, "share_quality_telemetry", cfg.share_quality_telemetry);
    return cfg;
}

bool is_valid_hd_stitch_aspect_16_9(int width, int height) noexcept {
    if (width < 320 || height < 180) {
        return false;
    }
    const double ratio = static_cast<double>(width) / static_cast<double>(height);
    return std::abs(ratio - kAspect16By9) <= kAspect16By9Tolerance;
}

bool is_safe_stitch_id(std::string_view id) noexcept {
    if (id.empty() || id.size() > 64u) {
        return false;
    }
    const unsigned char first = static_cast<unsigned char>(id.front());
    const bool first_ok =
        (first >= 'a' && first <= 'z') || (first >= 'A' && first <= 'Z') || (first >= '0' && first <= '9');
    if (!first_ok) {
        return false;
    }
    for (const char ch : id) {
        const unsigned char u = static_cast<unsigned char>(ch);
        const bool ok = (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') ||
                        ch == '_' || ch == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

std::string make_hd_stitch_id(std::int64_t epoch_ms, std::uint64_t entropy_seed) {
    const std::int64_t effective_ms = (epoch_ms > 0) ? epoch_ms : wall_epoch_ms();
    const UtcCalendar utc = epoch_ms_to_utc(effective_ms);
    const std::uint32_t rnd = generate_entropy_u32(entropy_seed);
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%04d%02d%02d-%02d%02d%02d-%08x",
                  utc.year, utc.month, utc.day, utc.hour, utc.minute, utc.second, rnd);
    return std::string(buf);
}

fs::path hd_stitches_root_dir(const fs::path& pi_root) {
    return pi_root / "cache" / "islands" / std::string(kHdStitchesSubdirName);
}

Result<fs::path> hd_stitch_output_dir(const fs::path& pi_root, std::string_view stitch_id) {
    if (pi_root.empty()) {
        return Result<fs::path>::failure("hd stitch pi_root is empty");
    }
    if (!is_safe_stitch_id(stitch_id)) {
        return Result<fs::path>::failure("invalid hd stitch_id");
    }
    return Result<fs::path>::success(hd_stitches_root_dir(pi_root) / std::string(stitch_id));
}

bool apply_hd_stitch_dual_uid_mask(Image& img) noexcept {
    // 强制同时遮盖右下角常驻 UID 与手机标题栏 UID（fail-closed）；任一区域无效时拒绝落盘。
    return common::mask_diagnostic_uid_regions(img, /*phone_closed=*/false);
}

HdSweepStepGeometry compute_hd_sweep_step_geometry(const HdSweepPlanParams& params) noexcept {
    HdSweepStepGeometry g{};
    if (params.crop_w <= 0 || params.crop_h <= 0) {
        return g;
    }
    const double overlap = std::clamp(params.overlap_ratio, kMinOverlapRatio, kMaxOverlapRatio);
    const double advance = 1.0 - overlap;
    // 水平与垂直步幅均留足安全重叠，确保错列折返时任意弱纹理区域均有跨行邻接支撑。
    g.step_x_px = std::clamp(
        static_cast<int>(std::lround(static_cast<double>(params.crop_w) * advance * 0.56)),
        32, std::max(32, (params.crop_w * 42) / 100));
    g.step_y_px = std::clamp(
        static_cast<int>(std::lround(static_cast<double>(params.crop_h) * advance * 0.62)),
        24, std::max(24, (params.crop_h * 45) / 100));
    g.stagger_offset_x_px = params.staggered_return ? std::max(16, g.step_x_px / 2) : 0;
    g.south_supplement_step_x_px =
        params.south_edge_supplement ? std::max(24, (g.step_x_px * 7) / 10) : 0;
    return g;
}

HdTurnVerification verify_hd_row_turn(const ImageView& prev_frame,
                                      const ImageView& next_frame,
                                      const FlatGridCropSpec& crop_spec,
                                      double expected_dy_px,
                                      double max_turn_dy_height_ratio) {
    HdTurnVerification out{};
    if (prev_frame.empty() || next_frame.empty()) {
        return out;
    }
    const Rect crop = crop_spec.resolve_crop(prev_frame);
    if (crop.w < 32 || crop.h < 32) {
        return out;
    }
    const TileRegResult reg = measure_frame_shift(
        prev_frame, next_frame, crop_spec, /*apply_safe_crop=*/true, Vec2d{0.0, expected_dy_px});
    if (!reg.ok) {
        return out;
    }
    out.measured_dx_px = reg.dx;
    out.measured_dy_px = reg.dy;
    out.ncc = reg.ncc;
    const double max_dy = std::clamp(max_turn_dy_height_ratio, 0.25, 0.85) * static_cast<double>(crop.h);
    if (std::abs(reg.dy) > max_dy) {
        out.exceeded_max_dy = true;
        out.ok = false;
        return out;
    }
    out.ok = (reg.ncc >= 0.30);
    return out;
}

std::vector<StitchTileInput> filter_south_edge_supplement_tiles(
    const std::vector<StitchTileInput>& main_tiles,
    const std::vector<StitchTileInput>& south_candidates,
    const FlatGridCropSpec& crop_spec,
    bool apply_safe_crop,
    double min_overlap_ncc) {
    std::vector<StitchTileInput> accepted;
    if (main_tiles.empty() || south_candidates.empty()) {
        return accepted;
    }
    const double thresh = std::clamp(min_overlap_ncc, kMinPairNccFloor, kMaxPairNccCeil);

    // 定位主扫图最南行索引，作为南缘补采瓦片跨行配准的锚定集合。
    int max_main_row = main_tiles.front().grid_row;
    for (const auto& t : main_tiles) {
        max_main_row = std::max(max_main_row, t.grid_row);
    }
    std::vector<std::size_t> south_row_indices;
    for (std::size_t i = 0; i < main_tiles.size(); ++i) {
        if (main_tiles[i].grid_row == max_main_row) {
            south_row_indices.push_back(i);
        }
    }
    if (south_row_indices.empty()) {
        return accepted;
    }

    accepted.reserve(south_candidates.size());
    for (const auto& cand : south_candidates) {
        if (cand.bgr.empty()) continue;
        // 选择与候选瓦片水平参考坐标最接近的至多 3 张主扫南行瓦片做独立复核。
        std::vector<std::pair<double, std::size_t>> ranked;
        ranked.reserve(south_row_indices.size());
        for (const std::size_t idx : south_row_indices) {
            const double dist = (cand.has_measured_pos && main_tiles[idx].has_measured_pos)
                                    ? std::abs(cand.measured_x_px - main_tiles[idx].measured_x_px)
                                    : static_cast<double>(std::abs(cand.grid_col - main_tiles[idx].grid_col) * 200);
            ranked.emplace_back(dist, idx);
        }
        std::sort(ranked.begin(), ranked.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        const std::size_t checks = std::min<std::size_t>(ranked.size(), 3u);

        double best_ncc = -1.0;
        double best_x = cand.measured_x_px;
        double best_y = cand.measured_y_px;
        bool best_valid = false;
        for (std::size_t k = 0; k < checks; ++k) {
            const auto& ref = main_tiles[ranked[k].second];
            Vec2d hint{};
            if (cand.has_measured_pos && ref.has_measured_pos) {
                hint = {cand.measured_x_px - ref.measured_x_px, cand.measured_y_px - ref.measured_y_px};
            }
            const TileRegResult reg =
                measure_frame_shift(ref.bgr.view(), cand.bgr.view(), crop_spec, apply_safe_crop, hint);
            if (reg.ok && reg.ncc >= thresh && reg.ncc > best_ncc) {
                best_ncc = reg.ncc;
                if (ref.has_measured_pos) {
                    best_x = ref.measured_x_px + reg.dx;
                    best_y = ref.measured_y_px + reg.dy;
                }
                best_valid = true;
            }
        }
        if (best_valid) {
            StitchTileInput kept = cand;
            kept.grid_row = max_main_row + 1;
            if (main_tiles[south_row_indices.front()].has_measured_pos) {
                kept.has_measured_pos = true;
                kept.measured_x_px = best_x;
                kept.measured_y_px = best_y;
            }
            accepted.push_back(std::move(kept));
        }
    }
    return accepted;
}

HdRegistrationQuality evaluate_hd_stitch_quality(const std::vector<StitchTileInput>& tiles,
                                                 const StitchResult& stitch,
                                                 const HdStitchConfig& cfg) {
    HdRegistrationQuality q{};
    q.input_count = static_cast<int>(tiles.size());
    q.stitched_count = stitch.stitched_count;
    q.min_pair_ncc = stitch.min_pair_ncc;
    q.mean_pair_ncc = stitch.mean_pair_ncc;

    if (tiles.empty()) {
        q.failure_reason = "no_input_tiles";
        return q;
    }
    if (stitch.panorama_bgr.empty() || stitch.panorama_bgr.width() < kMinHdDimensionPx ||
        stitch.panorama_bgr.height() < kMinHdDimensionPx) {
        q.failure_reason = "degenerate_panorama_size";
        return q;
    }
    const int min_stitched = std::max(1, (q.input_count + 1) / 2);
    if (stitch.stitched_count < min_stitched) {
        q.failure_reason = "collapsed_stitch";
        return q;
    }
    if (tiles.size() >= 2u && stitch.mean_pair_ncc < cfg.min_pair_ncc) {
        q.failure_reason = "low_pair_ncc";
        return q;
    }

    // 计算相邻瓦片对的配准位移残差中位数（当具备扫图实测坐标时）。
    std::vector<double> residuals;
    if (stitch.tile_origins_px.size() == tiles.size() && tiles.size() >= 2u) {
        for (std::size_t i = 0; i < tiles.size(); ++i) {
            if (!tiles[i].has_measured_pos) continue;
            for (std::size_t j = i + 1; j < tiles.size(); ++j) {
                if (!tiles[j].has_measured_pos) continue;
                const int dr = std::abs(tiles[i].grid_row - tiles[j].grid_row);
                const int dc = std::abs(tiles[i].grid_col - tiles[j].grid_col);
                if (dr + dc != 1) continue;
                const double opt_dx = stitch.tile_origins_px[j].x - stitch.tile_origins_px[i].x;
                const double opt_dy = stitch.tile_origins_px[j].y - stitch.tile_origins_px[i].y;
                const double meas_dx = tiles[j].measured_x_px - tiles[i].measured_x_px;
                const double meas_dy = tiles[j].measured_y_px - tiles[i].measured_y_px;
                const double err = std::hypot(opt_dx - meas_dx, opt_dy - meas_dy);
                if (std::isfinite(err)) {
                    residuals.push_back(err);
                }
            }
        }
    }
    q.median_residual_px = residuals.empty() ? 0.0 : common::median_small(residuals);
    if (q.median_residual_px > cfg.max_median_residual_px) {
        q.failure_reason = "excessive_registration_residual";
        return q;
    }

    q.passed = true;
    return q;
}

HdStitchResult stitch_and_save_hd_tiles(
    const std::vector<StitchTileInput>& main_tiles,
    const std::vector<StitchTileInput>& south_supplement_candidates,
    const fs::path& pi_root,
    const HdStitchConfig& cfg,
    std::string_view explicit_stitch_id,
    std::int64_t created_at_ms) {
    HdStitchResult out{};
    out.mode = cfg.mode;
    out.stage = "validate_input";

    if (main_tiles.empty()) {
        out.error = "hd stitch failed: main_tiles is empty";
        return out;
    }
    if (pi_root.empty()) {
        out.error = "hd stitch failed: pi_root is empty";
        return out;
    }

    const FlatGridCropSpec crop_spec{};
    // 1. 强制对每一张输入瓦片副本施加双 UID 遮罩（fail-closed），绝不让原始手机标题/右下角 UID 进入拼接管线。
    std::vector<StitchTileInput> masked_main;
    masked_main.reserve(main_tiles.size());
    for (const auto& t : main_tiles) {
        if (t.bgr.empty()) {
            out.error = "hd stitch failed: empty tile frame";
            return out;
        }
        if (cfg.require_16_by_9 && !is_valid_hd_stitch_aspect_16_9(t.bgr.width(), t.bgr.height())) {
            out.stage = "aspect_check";
            out.error = "hd stitch failed: input frame aspect ratio is not 16:9";
            return out;
        }
        StitchTileInput copy = t;
        copy.bgr = Image::from_view(t.bgr.view());
        if (!apply_hd_stitch_dual_uid_mask(copy.bgr)) {
            out.stage = "mask_and_save";
            out.error = "hd stitch failed: dual UID mask rejected input tile";
            return out;
        }
        masked_main.push_back(std::move(copy));
    }

    std::vector<StitchTileInput> masked_south;
    masked_south.reserve(south_supplement_candidates.size());
    for (const auto& t : south_supplement_candidates) {
        if (t.bgr.empty()) continue;
        if (cfg.require_16_by_9 && !is_valid_hd_stitch_aspect_16_9(t.bgr.width(), t.bgr.height())) {
            continue;
        }
        StitchTileInput copy = t;
        copy.bgr = Image::from_view(t.bgr.view());
        if (!apply_hd_stitch_dual_uid_mask(copy.bgr)) {
            out.stage = "mask_and_save";
            out.error = "hd stitch failed: dual UID mask rejected south supplement tile";
            return out;
        }
        masked_south.push_back(std::move(copy));
    }

    // 2. 南缘补采瓦片经跨行重叠复核后并入总瓦片集（仅保留通过重叠阈值的有效补片）。
    std::vector<StitchTileInput> accepted_south;
    if (cfg.enable_south_edge_supplement && !masked_south.empty()) {
        accepted_south = filter_south_edge_supplement_tiles(
            masked_main, masked_south, crop_spec, cfg.apply_safe_crop, cfg.min_pair_ncc);
    }

    std::vector<StitchTileInput> all_tiles;
    all_tiles.reserve(masked_main.size() + accepted_south.size());
    for (auto& t : masked_main) all_tiles.push_back(std::move(t));
    for (auto& t : accepted_south) all_tiles.push_back(std::move(t));

    // 统计覆盖的逻辑行列范围与扫描边缘陆地占比。
    std::set<int> row_set;
    std::set<int> col_set;
    for (const auto& t : all_tiles) {
        row_set.insert(t.grid_row);
        col_set.insert(t.grid_col);
    }
    out.rows = static_cast<int>(row_set.size());
    out.cols = static_cast<int>(col_set.size());
    out.tile_count = static_cast<int>(all_tiles.size());
    out.south_supplement_tiles = static_cast<int>(accepted_south.size());

    const Rect border_roi = cfg.apply_safe_crop
                                ? crop_spec.resolve_crop(all_tiles.front().bgr.view())
                                : Rect{0, 0, all_tiles.front().bgr.width(), all_tiles.front().bgr.height()};
    out.border = compute_outer_border_land_ratios(all_tiles, kDefaultAdaptiveBandPx, border_roi);

    // 3. 复用既有 flat_grid_stitch 拼接内核（不修改任何岛屿地形导航缓存）。
    out.stage = "stitch";
    FlatGridStitchConfig fcfg{};
    fcfg.crop_spec = crop_spec;
    fcfg.apply_safe_crop = cfg.apply_safe_crop;
    fcfg.min_pair_ncc = cfg.min_pair_ncc;
    // HdDrag 模式不开启绿色网格线故不强制区块拉正；PlanarGrid 模式启用 16x16 区块拉正。
    fcfg.rectify_chunk_grid = (cfg.mode == HdStitchMode::PlanarGrid);
    fcfg.skip_final_chunk_rectify = false;
    fcfg.repair_black_holes = cfg.repair_black_holes;
    fcfg.default_tile_size_px = cfg.tile_size_px;
    fcfg.serpentine_sweep = true;

    auto stitch_res = stitch_flat_grid_rows(all_tiles, fcfg);
    if (!stitch_res.ok()) {
        out.error = "hd stitch failed: " + stitch_res.error;
        return out;
    }

    // 4. 配准质量门控：任一关键指标不通过即拒绝出图，严禁落盘半成品。
    out.stage = "quality_gate";
    const HdRegistrationQuality qual =
        evaluate_hd_stitch_quality(all_tiles, stitch_res.value.stitch, cfg);
    out.stitched_count = qual.stitched_count;
    out.min_pair_ncc = qual.min_pair_ncc;
    out.mean_pair_ncc = qual.mean_pair_ncc;
    out.median_residual_px = qual.median_residual_px;
    if (!qual.passed) {
        out.error = "hd stitch quality gate rejected output: " + qual.failure_reason;
        return out;
    }

    // 5. 生成高分辨率 BGRA32 成图（不可见角透明且 RGB 清零）并再次强制双区 UID 遮盖（fail-closed）。
    out.stage = "mask_and_save";
    std::int64_t initial_transparent = 0;
    Image final_canvas = build_rgba_canvas_with_clean_transparency(
        stitch_res.value.stitch.panorama_bgr.view(),
        stitch_res.value.unrectified_valid_mask.view(),
        &initial_transparent);
    if (!apply_hd_stitch_dual_uid_mask(final_canvas)) {
        out.error = "hd stitch failed: final canvas dual UID mask check failed";
        return out;
    }
    const std::int64_t transparent_pixels = count_transparent_pixels_bgra(final_canvas.view());
    out.width = final_canvas.width();
    out.height = final_canvas.height();
    out.transparent_pixels = transparent_pixels;
    out.cropped_border = compute_canvas_border_ratios(final_canvas.view(), kDefaultAdaptiveBandPx);

    // 6. 编码 PNG 并计算 SHA-256 摘要，随后原子落盘 map.png -> manifest.json（最后写清单防半成品暴露）。
    auto png_res = encode_png_bytes(final_canvas.view());
    if (!png_res.ok() || png_res.value.empty()) {
        out.error = "hd stitch failed to encode png: " + png_res.error;
        return out;
    }

    const std::int64_t now_ms = (created_at_ms > 0) ? created_at_ms : wall_epoch_ms();
    const std::string stitch_id =
        explicit_stitch_id.empty() ? make_hd_stitch_id(now_ms) : std::string(explicit_stitch_id);
    auto dir_res = hd_stitch_output_dir(pi_root, stitch_id);
    if (!dir_res.ok()) {
        out.error = dir_res.error;
        return out;
    }

    const std::string sha256_hex = common::sha256_hex_lower(std::string_view(
        reinterpret_cast<const char*>(png_res.value.data()), png_res.value.size()));
    const fs::path stitch_dir = dir_res.value;
    const fs::path img_path = stitch_dir / std::string(kHdStitchImageFileName);
    const fs::path manifest_path = stitch_dir / std::string(kHdStitchManifestFileName);

    std::string io_err;
    if (!common::write_file_atomic(img_path, png_res.value, common::AtomicWriteMode::Fast, &io_err)) {
        out.error = "hd stitch failed to write map.png: " + io_err;
        return out;
    }

    JsonValue manifest = JsonValue::object();
    manifest.set("schema_version", 1);
    manifest.set("stitch_id", stitch_id);
    manifest.set("mode", std::string(hd_stitch_mode_wire_name(cfg.mode)));
    manifest.set("created_at_ms", now_ms);
    manifest.set("image_file", std::string(kHdStitchImageFileName));
    manifest.set("width", out.width);
    manifest.set("height", out.height);
    manifest.set("file_size_bytes", static_cast<std::int64_t>(png_res.value.size()));
    manifest.set("sha256", sha256_hex);
    manifest.set("tile_count", out.tile_count);
    manifest.set("stitched_count", out.stitched_count);
    manifest.set("rows", out.rows);
    manifest.set("cols", out.cols);
    manifest.set("south_supplement_tiles", out.south_supplement_tiles);
    manifest.set("transparent_pixels", out.transparent_pixels);
    manifest.set("min_pair_ncc", out.min_pair_ncc);
    manifest.set("mean_pair_ncc", out.mean_pair_ncc);
    manifest.set("median_residual_px", out.median_residual_px);
    manifest.set("dual_uid_masked", true);
    manifest.set("border", border_ratios_to_json(out.border));
    manifest.set("cropped_border", border_ratios_to_json(out.cropped_border));

    if (!common::write_file_atomic(manifest_path, manifest.dump(), common::AtomicWriteMode::Fast, &io_err)) {
        std::error_code rm_ec;
        fs::remove(img_path, rm_ec);
        out.error = "hd stitch failed to write manifest.json: " + io_err;
        return out;
    }

    out.ok = true;
    out.stage = "done";
    out.stitch_id = stitch_id;
    out.output_dir = stitch_dir;
    out.image_path = img_path;
    out.manifest_path = manifest_path;
    out.sha256 = sha256_hex;
    out.file_size_bytes = static_cast<std::int64_t>(png_res.value.size());
    return out;
}

HdStitchResult run_hd_stitch_only_detailed(TaskContext& ctx,
                                           const HdStitchConfig& cfg,
                                           const HdStitchRuntimeHooks* hooks) {
    HdStitchResult out{};
    out.mode = cfg.mode;
    out.stage = "init";

    const double t0 = ctx.clock ? ctx.clock->now_s() : 0.0;
    auto finalize_telemetry = [&]() {
        const double elapsed_s = ctx.clock ? std::max(0.0, ctx.clock->now_s() - t0) : 0.0;
        emit_optional_quality_summary(ctx, cfg, out, elapsed_s);
    };

    if (!ctx.frames || !ctx.clock) {
        out.error = "hd stitch failed: missing frames or clock in TaskContext";
        finalize_telemetry();
        return out;
    }
    if (hooks == nullptr && (!ctx.touch || !ctx.mapper)) {
        out.error = "hd stitch failed: missing touch or mapper in TaskContext";
        finalize_telemetry();
        return out;
    }

    const EffectiveRuntimeOps ops = resolve_runtime_ops(hooks);
    const fs::path pi_root = ops.resolve_pi_root(ctx, cfg.pi_root);
    if (pi_root.empty()) {
        out.error = "hd stitch failed: unable to resolve pi_root";
        finalize_telemetry();
        return out;
    }

    // 1. 打开移动端大地图并安装 RAII 关闭守卫（严禁触碰岛屿地形缓存或移动角色）。
    out.stage = "open_map";
    if (ctx.should_stop()) {
        out.early_stop = true;
        out.error = "hd stitch stopped before opening map";
        finalize_telemetry();
        return out;
    }
    if (!ops.open_map(ctx)) {
        out.error = "hd stitch failed: unable to open mobile map";
        finalize_telemetry();
        return out;
    }
    ScopedHdMapGuard map_guard(ctx, ops.close_map, ops.set_region_load_grid);
    map_guard.mark_map_open();

    // 2. 严格 16:9 画幅检查。
    out.stage = "aspect_check";
    auto first_cap = ctx.frames->capture();
    if (!first_cap.ok() || first_cap.value.empty()) {
        out.error = "hd stitch failed: initial map capture failed";
        finalize_telemetry();
        return out;
    }
    if (cfg.require_16_by_9 &&
        !is_valid_hd_stitch_aspect_16_9(first_cap.value.width(), first_cap.value.height())) {
        out.error = "hd stitch aborted: game viewport is not 16:9";
        finalize_telemetry();
        return out;
    }

    // 3. 按模式开启区域负荷网格并放大至最大倍率。
    out.stage = "zoom";
    if (cfg.mode == HdStitchMode::PlanarGrid) {
        if (!ops.set_region_load_grid(ctx, true)) {
            out.error = "hd stitch failed: unable to enable region load grid";
            finalize_telemetry();
            return out;
        }
        map_guard.mark_region_grid_enabled();
    }
    if (!ops.ensure_max_zoom(ctx)) {
        out.early_stop = ctx.should_stop();
        out.error = "hd stitch aborted: unable to confirm max map zoom";
        finalize_telemetry();
        return out;
    }

    auto start_cap = ctx.frames->capture();
    if (!start_cap.ok() || start_cap.value.empty()) {
        out.error = "hd stitch failed: capture after max zoom failed";
        finalize_telemetry();
        return out;
    }
    Image cur = std::move(start_cap.value);

    // 4. 错列折返 + 南缘补采高清拖扫（从西北角出发蛇形向南扫，实测位移，不移动角色）。
    out.stage = "sweep";
    const FlatGridCropSpec crop_spec{};
    const Rect safe_crop = cfg.apply_safe_crop
                               ? crop_spec.resolve_crop(cur.view())
                               : Rect{0, 0, cur.width(), cur.height()};
    const HdSweepStepGeometry geom = compute_hd_sweep_step_geometry(HdSweepPlanParams{
        safe_crop.w,
        safe_crop.h,
        cfg.overlap_ratio,
        cfg.enable_staggered_return,
        cfg.enable_south_edge_supplement,
    });
    const int cx = safe_crop.x + safe_crop.w / 2;
    const int cy = safe_crop.y + safe_crop.h / 2;
    const int min_x = std::min(cx, safe_crop.x + 8);
    const int max_x = std::max(cx, safe_crop.right() - 8);
    const int min_y = std::min(cy, safe_crop.y + 8);
    const int max_y = std::max(cy, safe_crop.bottom() - 8);

    auto pan_pixels = [&](int dx_view, int dy_view, int dur_ms, double settle_s) {
        const int half_x = dx_view / 2;
        const int half_y = dy_view / 2;
        const int x0 = std::clamp(cx + half_x, min_x, max_x);
        const int x1 = std::clamp(cx - half_x, min_x, max_x);
        const int y0 = std::clamp(cy + half_y, min_y, max_y);
        const int y1 = std::clamp(cy - half_y, min_y, max_y);
        ops.swipe_no_inertia(ctx, x0, y0, x1, y1, dur_ms);
        ops.sleep_s(ctx, settle_s);
    };

    // 4.1 归位西北角（NW）：大步幅先向西再向北推至物理边界（连续 2 次停滞确认触界）。
    auto push_to_edge = [&](int dx_view, int dy_view, int max_steps) {
        int stalls = 0;
        for (int s = 0; s < max_steps && !ctx.should_stop(); ++s) {
            const Image prev = cur;
            pan_pixels(dx_view, dy_view, 210, 0.14);
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) break;
            cur = std::move(cap.value);
            if (is_viewport_stalled(prev.view(), cur.view(), safe_crop)) {
                if (++stalls >= 2) break;
            } else {
                stalls = 0;
            }
        }
    };
    push_to_edge(-std::min(safe_crop.w / 2, geom.step_x_px * 2), 0, std::max(8, cfg.max_cols));
    push_to_edge(0, -std::min(safe_crop.h / 2, geom.step_y_px * 2), std::max(8, cfg.max_rows));
    if (ctx.should_stop()) {
        out.early_stop = true;
        out.error = "hd stitch stopped during NW corner alignment";
        finalize_telemetry();
        return out;
    }

    // 4.2 蛇形错列折返逐行向南扫图。
    std::vector<StitchTileInput> main_tiles;
    std::vector<StitchTileInput> south_candidates;
    double cur_x_px = 0.0;
    double cur_y_px = 0.0;
    int cur_col = 0;
    int min_col = 0;

    auto push_tile = [&](std::vector<StitchTileInput>& dst, const Image& frame, int row, int col) {
        StitchTileInput tile{};
        tile.bgr = frame;
        tile.grid_row = row;
        tile.grid_col = col;
        tile.has_measured_pos = true;
        tile.measured_x_px = cur_x_px;
        tile.measured_y_px = cur_y_px;
        min_col = std::min(min_col, col);
        dst.push_back(std::move(tile));
    };

    double active_step_y = static_cast<double>(geom.step_y_px);
    int last_row_dir = +1;
    int last_row_idx = 0;
    for (int row = 0; row < cfg.max_rows && !ctx.should_stop(); ++row) {
        const int dir_x = ((row % 2) == 0) ? +1 : -1;
        last_row_dir = dir_x;
        last_row_idx = row;

        // 奇数行折返前先做半步错列偏移（仅当尚未触界时），使本行瓦片跨接上行两块接缝增强弱纹理配准。
        if (row > 0 && cfg.enable_staggered_return && geom.stagger_offset_x_px > 0) {
            const Image pre_stagger = cur;
            pan_pixels(dir_x * geom.stagger_offset_x_px, 0, 150, 0.10);
            auto cap = ctx.frames->capture();
            if (cap.ok() && !cap.value.empty() &&
                !is_viewport_stalled(pre_stagger.view(), cap.value.view(), safe_crop)) {
                const TileRegResult reg = measure_frame_shift(
                    pre_stagger.view(), cap.value.view(), crop_spec, cfg.apply_safe_crop,
                    Vec2d{static_cast<double>(dir_x * geom.stagger_offset_x_px), 0.0});
                cur_x_px += reg.ok ? reg.dx : static_cast<double>(dir_x * geom.stagger_offset_x_px);
                cur_y_px += reg.ok ? reg.dy : 0.0;
                cur = std::move(cap.value);
            }
        }

        push_tile(main_tiles, cur, row, cur_col);

        for (int step = 1; step < cfg.max_cols && !ctx.should_stop(); ++step) {
            const Image prev = cur;
            bool moved = false;
            for (int attempt = 0; attempt < 2 && !ctx.should_stop(); ++attempt) {
                pan_pixels(dir_x * geom.step_x_px, 0, 175, 0.11);
                auto cap = ctx.frames->capture();
                if (!cap.ok() || cap.value.empty()) break;
                cur = std::move(cap.value);
                if (!is_viewport_stalled(prev.view(), cur.view(), safe_crop)) {
                    moved = true;
                    break;
                }
            }
            if (!moved) {
                break; // 连续两次停滞确认抵达东/西物理边界
            }
            const TileRegResult reg = measure_frame_shift(
                prev.view(), cur.view(), crop_spec, cfg.apply_safe_crop,
                Vec2d{static_cast<double>(dir_x * geom.step_x_px), 0.0});
            cur_x_px += reg.ok ? reg.dx : static_cast<double>(dir_x * geom.step_x_px);
            cur_y_px += reg.ok ? reg.dy : 0.0;
            cur_col += dir_x;
            push_tile(main_tiles, cur, row, cur_col);
        }

        if (row + 1 >= cfg.max_rows || ctx.should_stop()) {
            break;
        }

        // 向南换行并复核纵向实测重叠：仅停滞时最多重试 2 次；实测纵向位移超过 0.57*h 上限立即早退拒绝出图。
        const Image row_end = cur;
        bool moved_south = false;
        for (int attempt = 0; attempt < 2 && !ctx.should_stop(); ++attempt) {
            pan_pixels(0, static_cast<int>(std::lround(active_step_y)), 180, 0.12);
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) break;
            cur = std::move(cap.value);
            if (!is_viewport_stalled(row_end.view(), cur.view(), safe_crop)) {
                moved_south = true;
                break;
            }
        }
        if (!moved_south) {
            break; // 抵达南物理边界
        }
        const HdTurnVerification turn = verify_hd_row_turn(
            row_end.view(), cur.view(), crop_spec, active_step_y, cfg.max_turn_dy_height_ratio);
        if (turn.exceeded_max_dy) {
            out.early_stop = true;
            out.error = "hd stitch aborted: row turn vertical displacement exceeded overlap cap";
            finalize_telemetry();
            return out;
        }
        if (turn.ok) {
            cur_x_px += turn.measured_dx_px;
            cur_y_px += turn.measured_dy_px;
            active_step_y = std::clamp(std::abs(turn.measured_dy_px), 24.0, static_cast<double>(safe_crop.h) * 0.48);
        } else {
            cur_y_px += active_step_y;
        }
    }

    // 4.3 南缘补采：沿南物理边反向高重叠横向补拍，补齐码头栈桥最南端。
    if (cfg.enable_south_edge_supplement && !ctx.should_stop() && geom.south_supplement_step_x_px > 0 &&
        !main_tiles.empty()) {
        const int sup_dir = -last_row_dir;
        int sup_col = cur_col;
        const int max_sup_steps = std::max(2, std::min(cfg.max_cols, 10));
        for (int s = 0; s < max_sup_steps && !ctx.should_stop(); ++s) {
            const Image prev = cur;
            pan_pixels(sup_dir * geom.south_supplement_step_x_px, 0, 165, 0.11);
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) break;
            cur = std::move(cap.value);
            if (is_viewport_stalled(prev.view(), cur.view(), safe_crop)) {
                break;
            }
            const TileRegResult reg = measure_frame_shift(
                prev.view(), cur.view(), crop_spec, cfg.apply_safe_crop,
                Vec2d{static_cast<double>(sup_dir * geom.south_supplement_step_x_px), 0.0});
            cur_x_px += reg.ok ? reg.dx : static_cast<double>(sup_dir * geom.south_supplement_step_x_px);
            cur_y_px += reg.ok ? reg.dy : 0.0;
            sup_col += sup_dir;
            push_tile(south_candidates, cur, last_row_idx + 1, sup_col);
        }
    }

    // 扫图完成后立刻关闭大地图浮层，再执行离线拼接与落盘。
    map_guard.close_all();

    if (ctx.should_stop()) {
        out.early_stop = true;
        out.error = "hd stitch stopped during sweep";
        finalize_telemetry();
        return out;
    }

    // 归一化列索引与参考坐标起点至 >= 0。
    if (!main_tiles.empty()) {
        double min_mx = main_tiles.front().measured_x_px;
        double min_my = main_tiles.front().measured_y_px;
        for (const auto& t : main_tiles) {
            min_mx = std::min(min_mx, t.measured_x_px);
            min_my = std::min(min_my, t.measured_y_px);
        }
        for (const auto& t : south_candidates) {
            min_mx = std::min(min_mx, t.measured_x_px);
            min_my = std::min(min_my, t.measured_y_px);
        }
        for (auto& t : main_tiles) {
            t.grid_col -= min_col;
            t.measured_x_px -= min_mx;
            t.measured_y_px -= min_my;
        }
        for (auto& t : south_candidates) {
            t.grid_col -= min_col;
            t.measured_x_px -= min_mx;
            t.measured_y_px -= min_my;
        }
    }

    out = stitch_and_save_hd_tiles(main_tiles, south_candidates, pi_root, cfg);
    if (out.ok) {
        ctx.emit_log("[info] HD stitch saved: id=" + out.stitch_id +
                     " size=" + std::to_string(out.width) + "x" + std::to_string(out.height) +
                     " tiles=" + std::to_string(out.stitched_count) + "/" + std::to_string(out.tile_count));
    } else {
        ctx.emit_log("[warn] HD stitch aborted at stage=" + out.stage + ": " + out.error);
    }
    finalize_telemetry();
    return out;
}

} // namespace nav

bool run_island_hd_stitch_only(TaskContext& ctx) {
    return nav::run_hd_stitch_only_detailed(ctx, nav::HdStitchConfig{}).ok;
}

bool run_island_hd_stitch_only(TaskContext& ctx, const nav::HdStitchConfig& cfg) {
    return nav::run_hd_stitch_only_detailed(ctx, cfg).ok;
}

bool run_island_hd_stitch_only(TaskContext& ctx, std::string_view params_json) {
    return nav::run_hd_stitch_only_detailed(ctx, nav::HdStitchConfig::from_json(params_json)).ok;
}

} // namespace petit
