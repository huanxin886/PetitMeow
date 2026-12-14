#include "petit/pond.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>

#include "petit/json_lite.hpp"
#include "petit/line_route.hpp"
#include "petit/paving.hpp"
#include "petit/virtual_joystick.hpp"
#include "task_internal.hpp"

namespace petit {
namespace {

constexpr int kMaxLostFrames = 3;
// 抛竿/退岸偏离路线时的有界回线步数上限与防 180° 折返震荡夹角阈值（约 135°）。
constexpr int kMaxGuideBackSteps = 6;
constexpr double kGuideBackMaxReversalRad = 2.35;
// 低纹理水面/土路 VO 返回 Unknown 时允许按路线连续跟进兜底的有界上限 ([H-05])。
constexpr int kMaxLowTextureFallbackSteps = 8;
// 鱼塘抛竿落水浮漂确认：跳过 0.35s 抬竿帧后再轮询 10×0.14s ≈ 1.75s，连续 3 次未确认才停机 ([H-04])。
constexpr double kFloatPreSettleS = 0.35;
constexpr int kFloatConfirmPolls = 10;
constexpr double kFloatConfirmPollIntervalS = 0.14;
constexpr int kMaxConsecutiveFloatUnverified = 3;
constexpr double kCastDistance720 = 165.0;
constexpr double kLockRadius720 = 42.0;
constexpr double kHeadingForward = -VirtualJoystick::kPi / 2.0;

Point center(const FishShadow& fish) { return {fish.cx, fish.cy}; }

bool mask_at(const ImageView& mask, Size frame, Point p) {
    if (mask.empty() || mask.channels() != 1 || frame.empty() ||
        p.x < 0 || p.x >= frame.width || p.y < 0 || p.y >= frame.height) {
        return false;
    }
    const int x = static_cast<int>(static_cast<long long>(p.x) * mask.width() / frame.width);
    const int y = static_cast<int>(static_cast<long long>(p.y) * mask.height() / frame.height);
    return mask.row(y)[x] != 0;
}

bool wet_center(const ImageView& water, Size frame, Point p, double scale) {
    const int r = std::max(1, static_cast<int>(std::lround(5.0 * scale)));
    return mask_at(water, frame, p) && mask_at(water, frame, {p.x - r, p.y}) &&
           mask_at(water, frame, {p.x + r, p.y}) && mask_at(water, frame, {p.x, p.y - r}) &&
           mask_at(water, frame, {p.x, p.y + r});
}

double distance(Point a, Point b) {
    return std::hypot(static_cast<double>(a.x) - b.x, static_cast<double>(a.y) - b.y);
}

bool elapsed(TaskContext& ctx, double deadline) { return ctx.clock->now_s() >= deadline; }

bool parse_sun_hours_hhmm(std::string_view text, int& out_sunrise, int& out_sunset) {
    auto minutes = [&](std::size_t i) -> int {
        auto digit = [&](std::size_t k) {
            return i + k < text.size() && text[i + k] >= '0' && text[i + k] <= '9';
        };
        if (!digit(0) || !digit(1) || i + 2 >= text.size() || text[i + 2] != ':' ||
            !digit(3) || !digit(4)) {
            return -1;
        }
        const int h = 10 * (text[i] - '0') + (text[i + 1] - '0');
        const int m = 10 * (text[i + 3] - '0') + (text[i + 4] - '0');
        return (h < 24 && m < 60) ? (60 * h + m) : -1;
    };
    if (text.size() != 11 || text[5] != '-') return false;
    const int rise = minutes(0);
    const int set = minutes(6);
    if (rise < 0 || set < 0 || rise == set) return false;
    out_sunrise = rise;
    out_sunset = set;
    return true;
}

bool water_valid(const RiverSegmentResult& river) {
    return !river.rejected_map_overlay && !river.rejected_coastal_beach &&
           river.river_ratio >= 0.025 && !river.mask_small.empty();
}

int min_inland_water_px(Size frame) {
    if (frame.empty()) return 2500;
    const int adaptive = static_cast<int>(std::lround(0.015 * static_cast<double>(frame.width) * static_cast<double>(frame.height)));
    return std::max(2500, adaptive);
}

bool pond_scene_water_valid(const detail::PondSceneSegment& scene) {
    if (scene.water.mask_small.empty() || scene.size.empty()) return false;
    if (scene.from_onnx) {
        return scene.water_px >= min_inland_water_px(scene.size);
    }
    return water_valid(scene.water);
}

const InlandSegmenterAI* resolve_inland_seg_ai(const TaskContext& ctx, bool use_onnx) {
    return (use_onnx && ctx.coastal_ai != nullptr && ctx.coastal_ai->inland_seg.ready())
               ? &ctx.coastal_ai->inland_seg
               : nullptr;
}

bool is_safe_target(const detail::PondSceneSegment& scene,
                    const CoordMapper& mapper,
                    Point feet,
                    Point target,
                    const ImageView& route = {}) {
    constexpr Rect kBody720 = {-30, -50, 60, 61};
    const double scale = mapper.scale();
    const int bx = target.x - feet.x;
    const int by = target.y - feet.y;
    if (bx >= kBody720.x * scale && bx < kBody720.right() * scale &&
        by >= kBody720.y * scale && by < kBody720.bottom() * scale) {
        return false;
    }
    const auto water = scene.water.mask_small.view();
    // 白线/路基排斥严格绕开 water_mask，绝不因水面白色瞄准圈或白波误遮水中鱼影。
    const bool blocked_by_road = mask_at(route, scene.size, target) && !mask_at(water, scene.size, target);
    return pond_scene_water_valid(scene) && mask_at(scene.hud_valid.view(), scene.size, target) &&
           !blocked_by_road &&
           distance(feet, target) <= kCastDistance720 * scale &&
           detail::pond_has_single_shore(water, scene.size, feet, target, scale);
}

std::vector<FishShadow> pond_fish(TaskContext& ctx,
                                  const PondFishingConfig& cfg,
                                  const ImageView& frame,
                                  const detail::PondSceneSegment& scene,
                                  Point feet,
                                  const ImageView& route = {},
                                  bool confirming = false) {
    if (!pond_scene_water_valid(scene)) return {};
    const FishDetectorOnnx* fish_ai =
        cfg.fishing.use_onnx && ctx.coastal_ai && ctx.coastal_ai->fish.ready()
            ? &ctx.coastal_ai->fish
            : nullptr;
    InlandPondFishDetectOptions popts{};
    popts.use_onnx = cfg.fishing.use_onnx;
    popts.target_quality = cfg.fishing.target_quality;
    popts.max_y_720 = 720.0;
    popts.water_tol_px_720 = 28.0;
    popts.dedup_dist_px_720 = 38.0;
    popts.budget_is_single_core = (ctx.coastal_ai != nullptr && !ctx.coastal_ai->allow_parallel());
    popts.confirming = confirming;
    popts.route_exclusion_mask = route;

    auto candidates = detect_inland_pond_fish_shadows(
        frame, *ctx.mapper, scene.water, fish_ai, ctx.fish_detector, popts);
    std::erase_if(candidates, [&](const FishShadow& fish) {
        return !is_safe_target(scene, *ctx.mapper, feet, center(fish), route);
    });
    return candidates;
}

// 落水后的真实浮漂：委托 4 边围水 + 白帽联合校验 find_inland_red_white_bobber 并按落点半径收紧。
std::vector<Point> pond_floats(const ImageView& frame,
                               const detail::PondSceneSegment& scene,
                               const CoordMapper& mapper,
                               Point feet,
                               Point landing) {
    if (!pond_scene_water_valid(scene)) return {};
    const double scale = mapper.scale();
    const double max_dist = std::max(4.0, 31.0 * scale);
    auto hits = detail::find_inland_red_white_bobber(
        frame, scene.water.mask_small.view(), mapper, feet, landing, /*search_radius_720=*/36.0);
    std::erase_if(hits, [&](Point p) {
        return distance(p, landing) > max_dist || !is_safe_target(scene, mapper, feet, p);
    });
    return hits;
}

bool frame_geometry_ok(const TaskContext& ctx, const ImageView& frame, Size size, Rect safe) {
    return !frame.empty() && frame.channels() >= 3 && frame.width() == size.width &&
           frame.height() == size.height && ctx.mapper->frame_width() == size.width &&
           ctx.mapper->frame_height() == size.height && ctx.mapper->safe_rect() == safe;
}

// 共享瞄准/收线辅助期间锁存几何尺寸，分辨率或安全区漂移时立即阻断后续触控。
class GeometryCheckedFrames final : public IFrameSource {
public:
    GeometryCheckedFrames(TaskContext& ctx, Size geometry, Rect safe, double deadline)
        : ctx_(ctx),
          original_(*ctx.frames),
          geometry_(geometry),
          safe_(safe),
          deadline_(deadline),
          original_stop_(ctx.is_stopping) {
        ctx_.is_stopping = [this] {
            const bool requested_stop = externally_stopped();
            if (!requested_stop &&
                (ctx_.mapper->frame_width() != geometry_.width ||
                 ctx_.mapper->frame_height() != geometry_.height ||
                 ctx_.mapper->safe_rect() != safe_)) {
                failed_ = true;
            }
            return failed_ || requested_stop || elapsed(ctx_, deadline_);
        };
        ctx_.frames = this;
    }
    ~GeometryCheckedFrames() override {
        ctx_.frames = &original_;
        ctx_.is_stopping = std::move(original_stop_);
    }

    bool externally_stopped() const {
        return (ctx_.touch && ctx_.touch->is_stopped()) || (original_stop_ && original_stop_());
    }
    bool failed() const { return failed_; }
    Result<Image> capture() override {
        if (ctx_.should_stop()) return Result<Image>::failure("stopped");
        auto result = original_.capture();
        if (!result.ok() || !frame_geometry_ok(ctx_, result.value.view(), geometry_, safe_)) {
            if (!externally_stopped()) failed_ = true;
            return Result<Image>::failure("pond_capture_unverified");
        }
        if (ctx_.should_stop()) return Result<Image>::failure("stopped");
        return result;
    }

private:
    TaskContext& ctx_;
    IFrameSource& original_;
    Size geometry_;
    Rect safe_;
    double deadline_;
    std::function<bool()> original_stop_;
    bool failed_ = false;
};

} // namespace

detail::PondSceneSegment detail::segment_pond_scene(const ImageView& frame,
                                                    const CoordMapper& mapper,
                                                    const InlandSegmenterAI* inland_seg,
                                                    bool allow_onnx) {
    PondSceneSegment out{};
    if (frame.empty() || frame.channels() < 3) {
        return out;
    }
    out.size = {frame.width(), frame.height()};
    const int min_px = min_inland_water_px(out.size);

    // 1. 优先运行 inland_seg.onnx：同帧产出白线掩膜（类别 1）与内陆水域掩膜（类别 2）。
    if (allow_onnx && inland_seg != nullptr && inland_seg->ready()) {
        if (auto seg = inland_seg->segment(frame, frame.width(), frame.height()); seg.has_value()) {
            out.white_line_mask = std::move(seg->white_line_mask);
            if (seg->water_px >= min_px && !seg->water_mask_small.empty()) {
                out.from_onnx = true;
                out.water_px = seg->water_px;
                out.water.mask_small = resize(seg->water_mask_small.view(), 320, 180, InterpMode::Nearest);
                out.water.river_ratio = seg->water_ratio;
                out.water.river_area_720 = static_cast<int>(std::lround(
                    seg->water_ratio * 1280.0 * 720.0));
                out.hud_valid = build_hud_valid_mask_small(
                    out.water.mask_small.width(), out.water.mask_small.height(), false, &mapper);
                return out;
            }
        }
    }

    // 2. 未加载或水域像素未达标时回退/融合 segment_river_water（保留青绿雪塘兜底）。
    out.water = segment_river_water(frame);
    if (water_valid(out.water)) {
        const double total_frame = static_cast<double>(frame.width()) * static_cast<double>(frame.height());
        out.water_px = static_cast<int>(std::lround(out.water.river_ratio * total_frame));
        out.hud_valid = build_hud_valid_mask_small(
            out.water.mask_small.width(), out.water.mask_small.height(), false, &mapper);
    }
    return out;
}

bool detail::active_pond_float(TaskContext& ctx, const ImageView& frame, Point expected) {
    if (!ctx.mapper || frame.empty() || frame.channels() < 3 ||
        frame.width() != ctx.mapper->frame_width() || frame.height() != ctx.mapper->frame_height()) {
        return false;
    }
    const auto scene = segment_pond_scene(frame, *ctx.mapper, resolve_inland_seg_ai(ctx, true), true);
    const auto candidates = pond_floats(frame, scene, *ctx.mapper, route_feet(*ctx.mapper), expected);
    return candidates.size() == 1 && distance(candidates.front(), expected) <= 10.0 * ctx.mapper->scale();
}

bool detail::pond_has_single_shore(const ImageView& water,
                                   Size frame,
                                   Point feet,
                                   Point target,
                                   double scale) {
    if (!std::isfinite(scale) || scale <= 0.0 || frame.empty() ||
        feet.x < 0 || feet.x >= frame.width || feet.y < 0 || feet.y >= frame.height ||
        !wet_center(water, frame, target, scale) || mask_at(water, frame, feet)) {
        return false;
    }
    const double len = distance(feet, target);
    if (!std::isfinite(len) || len > frame.width + static_cast<double>(frame.height)) return false;
    const int samples = std::max(32, static_cast<int>(std::ceil(len)));
    bool wet = false;
    for (int i = 1; i <= samples; ++i) {
        const double f = static_cast<double>(i) / samples;
        const Point p{static_cast<int>(std::lround(feet.x + f * (target.x - feet.x))),
                      static_cast<int>(std::lround(feet.y + f * (target.y - feet.y)))};
        if (mask_at(water, frame, p)) {
            if (!wet) {
                // 半岛隔离判据：首段入水前脚下连续陆地跨度 > 180px (720p) 说明对面是隔半岛另一鱼塘，拒抛。
                const double land_span_px_720 = distance(feet, p) / scale;
                if (land_span_px_720 > 180.0) {
                    return false;
                }
                wet = true;
            }
        } else if (wet) {
            return false;
        }
    }
    return wet;
}

std::optional<double> detail::infer_pond_cancel_hint(const ImageView& water_mask,
                                                     Size frame,
                                                     Point feet,
                                                     std::optional<Point> target) {
    if (water_mask.empty() || water_mask.channels() != 1 || frame.empty()) {
        return std::nullopt;
    }
    const int mw = water_mask.width();
    const int mh = water_mask.height();
    double sum_x = 0.0;
    double sum_y = 0.0;
    int count = 0;
    for (int y = 0; y < mh; ++y) {
        const std::uint8_t* row = water_mask.row(y);
        for (int x = 0; x < mw; ++x) {
            if (row[x] != 0) {
                sum_x += static_cast<double>(x) + 0.5;
                sum_y += static_cast<double>(y) + 0.5;
                ++count;
            }
        }
    }
    if (count < 20) {
        return std::nullopt;
    }
    const double cx = (sum_x / static_cast<double>(count)) * static_cast<double>(frame.width) / static_cast<double>(mw);
    const double cy = (sum_y / static_cast<double>(count)) * static_cast<double>(frame.height) / static_cast<double>(mh);
    double vx = cx - static_cast<double>(feet.x);
    double vy = cy - static_cast<double>(feet.y);
    if (target.has_value()) {
        // 结合水域质心与原目标方位，偏向岸边水线方向。
        const double tx = static_cast<double>(target->x - feet.x);
        const double ty = static_cast<double>(target->y - feet.y);
        const double tn = std::hypot(tx, ty);
        const double wn = std::hypot(vx, vy);
        if (tn > 1e-3 && wn > 1e-3) {
            vx = 0.65 * (vx / wn) + 0.35 * (tx / tn);
            vy = 0.65 * (vy / wn) + 0.35 * (ty / tn);
        }
    }
    if (std::hypot(vx, vy) < 1e-3) {
        return std::nullopt;
    }
    return std::atan2(vy, vx);
}

std::vector<Point> detail::find_inland_red_white_bobber(const ImageView& frame,
                                                        const ImageView& water_mask,
                                                        const CoordMapper& mapper,
                                                        Point feet,
                                                        std::optional<Point> landing_hint,
                                                        double search_radius_720) {
    std::vector<Point> hits;
    if (frame.empty() || frame.channels() < 3 || water_mask.empty() || water_mask.channels() != 1) {
        return hits;
    }
    const Size frame_sz{frame.width(), frame.height()};
    const double scale = std::max(0.25, mapper.scale());
    const double scale2 = scale * scale;

    Rect window{0, 0, frame.width(), frame.height()};
    if (landing_hint.has_value() && search_radius_720 > 0.0) {
        const int r = std::max(8, static_cast<int>(std::lround(search_radius_720 * scale)));
        window = Rect{landing_hint->x - r, landing_hint->y - r, 2 * r + 1, 2 * r + 1}
                     .clamped(frame.width(), frame.height());
    } else {
        window = mapper.safe_rect().clamped(frame.width(), frame.height());
    }
    if (window.empty()) return hits;

    Image red_mask(window.w, window.h, 1, 0);
    for (int y = 0; y < window.h; ++y) {
        std::uint8_t* dst = red_mask.row(y);
        for (int x = 0; x < window.w; ++x) {
            const auto* bgr = frame.ptr(window.x + x, window.y + y);
            const int b = bgr[0], g = bgr[1], r = bgr[2];
            bool is_red = (r >= 150 && r - b >= 45 && r - g >= 15);
            if (!is_red && r >= 120 && r > b + 35 && r > g + 20) {
                std::uint8_t hh = 0, ss = 0, vv = 0;
                bgr_to_hsv_pixel(static_cast<std::uint8_t>(b), static_cast<std::uint8_t>(g),
                                 static_cast<std::uint8_t>(r), hh, ss, vv);
                is_red = ((hh <= 14 || hh >= 165) && ss >= 85 && vv >= 120);
            }
            if (is_red) {
                dst[x] = 255;
            }
        }
    }

    const double ring_r = 56.0 * scale;
    const double ring_r2 = ring_r * ring_r;
    const int ring_i = std::max(4, static_cast<int>(std::lround(ring_r)));
    const int ring_step = std::max(1, static_cast<int>(std::lround(2.0 * scale)));
    const int cap_half = std::max(6, static_cast<int>(std::lround(24.0 * scale)));
    const double player_excl_r = 78.0 * scale;

    for (const auto& part : connected_components(red_mask.view())) {
        const double area_720 = static_cast<double>(part.area) / scale2;
        if (area_720 < 35.0 || area_720 > 380.0) {
            continue;
        }
        const Point p{window.x + part.x + part.w / 2, window.y + part.y + part.h / 2};

        // 1. 剔除角色 78px 半径内误检（防止粉红袖口/衣领混入浮漂）。
        if (distance(p, feet) <= player_excl_r) {
            continue;
        }

        // 2. 56px 环水覆盖 >= 0.52 且上下左右 4 个正交扇区水域均值均 >= 0.22。
        int ring_total = 0;
        int ring_water = 0;
        int sec_total[4] = {0, 0, 0, 0}; // 0:上, 1:下, 2:左, 3:右
        int sec_water[4] = {0, 0, 0, 0};
        for (int dy = -ring_i; dy <= ring_i; dy += ring_step) {
            const int sy = p.y + dy;
            for (int dx = -ring_i; dx <= ring_i; dx += ring_step) {
                const int d2 = dx * dx + dy * dy;
                if (d2 == 0 || static_cast<double>(d2) > ring_r2) continue;
                const int sx = p.x + dx;
                const bool in_water = (sx >= 0 && sx < frame.width() && sy >= 0 && sy < frame.height()) &&
                                      mask_at(water_mask, frame_sz, {sx, sy});
                ++ring_total;
                if (in_water) ++ring_water;

                const int sec = (std::abs(dy) >= std::abs(dx)) ? ((dy < 0) ? 0 : 1) : ((dx < 0) ? 2 : 3);
                ++sec_total[sec];
                if (in_water) ++sec_water[sec];
            }
        }
        if (ring_total == 0 || static_cast<double>(ring_water) / static_cast<double>(ring_total) < 0.52) {
            continue;
        }
        bool all_four_wet = true;
        for (int s = 0; s < 4; ++s) {
            if (sec_total[s] == 0 || static_cast<double>(sec_water[s]) / static_cast<double>(sec_total[s]) < 0.22) {
                all_four_wet = false;
                break;
            }
        }
        if (!all_four_wet) {
            continue;
        }

        // 3. 周围 48x48 窗口白色浮帽像素（S <= 70 && V >= 155）>= 40 px (720p 归一化)。
        const int wx0 = std::max(0, p.x - cap_half);
        const int wx1 = std::min(frame.width() - 1, p.x + cap_half - 1);
        const int wy0 = std::max(0, p.y - cap_half);
        const int wy1 = std::min(frame.height() - 1, p.y + cap_half - 1);
        int white_px = 0;
        for (int y = wy0; y <= wy1; ++y) {
            for (int x = wx0; x <= wx1; ++x) {
                const auto* bgr = frame.ptr(x, y);
                std::uint8_t hh = 0, ss = 0, vv = 0;
                bgr_to_hsv_pixel(bgr[0], bgr[1], bgr[2], hh, ss, vv);
                if (ss <= 70 && vv >= 155) {
                    ++white_px;
                }
            }
        }
        const double white_px_720 = static_cast<double>(white_px) / scale2;
        if (white_px_720 < 40.0) {
            continue;
        }

        hits.push_back(p);
    }

    if (landing_hint.has_value() && hits.size() > 1) {
        std::sort(hits.begin(), hits.end(), [&](Point a, Point b) {
            return distance(a, *landing_hint) < distance(b, *landing_hint);
        });
    }
    return hits;
}

std::optional<FishShadow> detail::match_pond_fish(const FishShadow& target,
                                                  const std::vector<FishShadow>& candidates,
                                                  double radius) {
    if (!std::isfinite(radius) || radius <= 0.0) return std::nullopt;
    const FishShadow* best = nullptr;
    double nearest = std::numeric_limits<double>::infinity();
    double second = nearest;
    for (const auto& f : candidates) {
        if (f.quality != target.quality || f.is_gold != target.is_gold) continue;
        const double d = distance(center(f), center(target));
        if (d > radius) continue;
        if (d < nearest) {
            second = nearest;
            nearest = d;
            best = &f;
        } else {
            second = std::min(second, d);
        }
    }
    if (!best || second - nearest < 0.25 * radius) return std::nullopt;
    return *best;
}

PondFishingConfig PondFishingConfig::from_json(std::string_view json) {
    PondFishingConfig cfg;
    cfg.fishing = PatrolFishingConfig::from_json(json);
    // 独立视觉鱼塘路线：强制关闭地图、缓存、海边寻路与三态疾跑，防止旧覆写带入 sprint_mode=always ([M-02])。
    cfg.fishing.use_map = false;
    cfg.fishing.use_cached_map = false;
    cfg.fishing.auto_nav_to_coast = false;
    cfg.fishing.continuous_sprint = false;
    cfg.fishing.sprint_mode = PatrolSprintMode::Off;
    cfg.fishing.sprint_mode_explicit = false;
    cfg.fishing.auto_claim_footprints = false;
    cfg.fishing.patrol_only = false;
    cfg.fishing.custom_stop = false;

    const auto root = parse_json(json);
    if (!root.ok() || !root.value.is_object()) {
        cfg.error = "invalid_config";
        return cfg;
    }
    const auto timeout = [&](std::string_view key, int lo, int hi, double& dest) {
        const auto* v = root.value.find(key);
        if (!v) return true;
        const double n = v->as_double();
        if (!v->is_number() || !std::isfinite(n) || n < lo || n > hi || std::trunc(n) != n) {
            return false;
        }
        dest = n;
        return true;
    };
    if (!timeout("bite_timeout_s", 8, 40, cfg.fishing.bite_timeout_s) ||
        !timeout("reel_timeout_s", 15, 60, cfg.fishing.reel_timeout_s)) {
        cfg.error = "invalid_pond_timeout";
        return cfg;
    }
    if (const auto* sun = root.value.find("sun_hours")) {
        if (!sun->is_string() || !parse_sun_hours_hhmm(sun->as_string(), cfg.sunrise, cfg.sunset)) {
            cfg.error = "invalid_sun_hours";
            return cfg;
        }
    }
    if (const auto* material = root.value.find("route_material")) {
        cfg.route_material = material->as_string_or("");
        if (cfg.route_material.empty()) cfg.error = "invalid_route_material";
    }
    if (const auto* custom = root.value.find("custom_hsv")) {
        if (!custom->is_string()) {
            cfg.error = "invalid_custom_hsv";
        } else {
            cfg.custom_hsv = custom->as_string();
        }
    }
    if (cfg.error.empty() && cfg.route_material != "white_line" &&
        !valid_paving_config(cfg.route_material, cfg.custom_hsv)) {
        cfg.error = "invalid_route_material";
    }
    return cfg;
}

PatrolFishingResult run_pond_fishing(TaskContext& ctx, const PondFishingConfig& cfg) {
    PatrolFishingResult out;
    auto fail = [&](std::string code, std::string message) {
        out.ok = false;
        out.error_code = std::move(code);
        out.message = std::move(message);
    };
    if (!cfg.error.empty()) fail(cfg.error, "鱼塘路线配置无效");
    if (ctx.should_stop()) fail("stopped", "已停止鱼塘钓鱼");
    if (!out.ok) return out;
    if (!ctx.frames || !ctx.clock || !ctx.mapper || !ctx.touch || !ctx.hud_probe ||
        !ctx.bite || !ctx.bite->ready() || !ctx.vision || !ctx.vision->bobber.has_templates()) {
        fail("pond_missing_vision", "缺少鱼塘所需的画面、钓竿、咬钩或瞄准识别，未执行触控");
        return out;
    }

    const double start_s = ctx.clock->now_s();
    const double deadline = start_s + cfg.fishing.effective_patrol_seconds();
    int escaped = 0;
    int timeouts = 0;
    detail::FishSessionMetricGuard session(ctx, "PetitInlandLakeFishing", "pond", start_s, [&] {
        detail::FishSessionEndMetric report{};
        report.casts = out.casts_attempted;
        report.catches = out.total_catches;
        report.radiant_catches = out.radiant_catches;
        report.new_catches = out.new_catches;
        report.red_events = out.red_events;
        report.eats = out.eat_attempts;
        report.escaped = escaped;
        report.timeouts = timeouts;
        return report;
    });

    const int catch_limit = cfg.fishing.effective_max_catches();
    const Size geometry{ctx.mapper->frame_width(), ctx.mapper->frame_height()};
    const Rect safe = ctx.mapper->safe_rect();
    const int server_minute = cfg.now_epoch_sec_override > 0
                                  ? static_cast<int>(((cfg.now_epoch_sec_override / 60 + 480) % 1440 + 1440) % 1440)
                                  : -1;
    const InlandSegmenterAI* inland_ai = resolve_inland_seg_ai(ctx, cfg.fishing.use_onnx);
    auto segment_frame = [&](const ImageView& fv) {
        return detail::segment_pond_scene(fv, *ctx.mapper, inland_ai, cfg.fishing.use_onnx);
    };
    auto observe_pond_route = [&](const ImageView& fv, double cur_heading, const detail::PondSceneSegment& sc) {
        const ImageView nn_wl = (cfg.route_material == "white_line") ? sc.white_line_mask.view() : ImageView{};
        const ImageView wa_m = (cfg.route_material == "white_line" && pond_scene_water_valid(sc))
                                   ? sc.water.mask_small.view()
                                   : ImageView{};
        return observe_route(fv, *ctx.mapper, cur_heading, cfg.route_material, cfg.custom_hsv,
                             server_minute, cfg.sunrise, cfg.sunset, false, false, nn_wl, wa_m);
    };

    GeometryCheckedFrames frames(ctx, geometry, safe, deadline);
    const TouchCommandScope touch_gate(*ctx.touch, [&] { return !ctx.should_stop(); });
    VirtualJoystick stick(*ctx.touch, *ctx.mapper, *ctx.clock);
    stick.set_external_stop_probe([&] { return ctx.should_stop() || elapsed(ctx, deadline); });
    IlluminantCache illuminant;
    double last_call_check_s = ctx.clock->now_s();
    double heading = kHeadingForward;

    // 拆分 UI 遮挡计数与路线丢失计数 ([M-07])；解耦缓存帧与低纹理 VO 兜底 ([H-05])；连续未确认浮漂容错 ([H-04])。
    int ui_blocked_frames = 0;
    int route_lost_frames = 0;
    int unchanged_moves = 0;
    int low_texture_steps = 0;
    int reliable_still = 0;
    double reliable_still_since = 0.0;
    int consecutive_float_unverified = 0;
    bool moved = false;
    bool rod_select_attempted = false;
    bool has_prev_route = false;
    Point prev_nearest{};
    double prev_heading = heading;
    Result<Image> after{};
    Image before_step;
    bool fishing_last_tick = false;
    bool skip_search_once = false;
    int guide_back_steps = 0;
    int guide_back_no_improve = 0;
    std::optional<double> last_guide_back_angle;
    double last_guide_back_dist = std::numeric_limits<double>::infinity();

    detail::emit_info(ctx, "鱼塘沿线视觉钓鱼：不开地图、不疾跑；丢失路线或鱼影时停止触控");
    while (!ctx.should_stop() && !elapsed(ctx, deadline)) {
        if (catch_limit > 0 && out.total_catches >= catch_limit) {
            out.message = "达到鱼塘钓鱼数量上限";
            break;
        }
        auto cap = after.value.empty() ? ctx.frames->capture() : std::move(after);
        after = {};
        if (ctx.should_stop()) break;
        if (!cap.ok() || !frame_geometry_ok(ctx, cap.value.view(), geometry, safe)) {
            fail("pond_capture", "鱼塘截屏失败或显示区域发生变化");
            break;
        }
        if (ctx.should_stop() || elapsed(ctx, deadline)) break;
        const auto frame = cap.value.view();

        bool pending_low_texture_verify = false;
        if (!before_step.empty()) {
            const auto motion = route_motion_detail(before_step.view(), frame);
            if (!motion.frame_changed) {
                reliable_still = 0;
                if (++unchanged_moves >= kMaxLostFrames) {
                    fail("pond_frame_unverified", "移动后未能确认画面更新，已松开摇杆");
                    break;
                }
                ctx.clock->sleep_s(0.12);
                continue;
            }
            unchanged_moves = 0;
            if (motion.status == RouteMotionStatus::Unknown && motion.low_texture_vo) {
                // 画面已刷新但低纹理场景 VO 不可信：先观察路线连续性，避免 3 帧直接误熔断 ([H-05])。
                reliable_still = 0;
                pending_low_texture_verify = true;
            } else if (motion.status == RouteMotionStatus::NoProgress) {
                low_texture_steps = 0;
                const double observed_s = ctx.clock->now_s();
                if (reliable_still++ == 0) reliable_still_since = observed_s;
                if (reliable_still >= 3 && observed_s - reliable_still_since >= 2.5) {
                    fail("pond_movement_stalled", "连续沿线移动没有可靠位移，已松开摇杆");
                    break;
                }
                before_step = {};
            } else {
                reliable_still = 0;
                low_texture_steps = 0;
                before_step = {};
            }
        }

        if (!is_pre_eat_hud_ready(ctx, frame, false)) {
            reliable_still = 0;
            if (++ui_blocked_frames >= kMaxLostFrames) {
                fail("pond_ui_blocked", "主世界界面被遮挡或有活动鱼线，停止沿线移动");
                break;
            }
            ctx.clock->sleep_s(0.13);
            continue;
        }
        ui_blocked_frames = 0;

        // budget == 1 严守串行：每帧先 1 核跑 inland_seg 拿到白线与水域，达标后再串行跑 fish_det。
        const auto scene = segment_frame(frame);
        LineObservation route = observe_pond_route(frame, heading, scene);
        bool guiding_back = false;
        if (route.status == RouteStatus::Follow) {
            guide_back_steps = 0;
            guide_back_no_improve = 0;
            last_guide_back_angle.reset();
            last_guide_back_dist = std::numeric_limits<double>::infinity();
        } else if ((route.status == RouteStatus::Lost ||
                    (route.status == RouteStatus::End && (fishing_last_tick || guide_back_steps > 0))) &&
                   guide_back_steps < kMaxGuideBackSteps) {
            // 上游 PR #517：抛竿退岸后若站在水边距路线超出正常挂线半径，先尝试朝最近可信路线走回去，
            // 配合步数上限、禁止近似 180° 反向折返、距离收敛与前方涉水校验，彻底避免来回死循环。
            Image precomputed_wl;
            if (cfg.route_material == "white_line" && !scene.white_line_mask.empty()) {
                precomputed_wl = fuse_inland_white_line_mask(
                    frame,
                    scene.white_line_mask.view(),
                    pond_scene_water_valid(scene) ? scene.water.mask_small.view() : ImageView{},
                    ctx.mapper,
                    /*include_soil_sandwich=*/true);
            }
            if (auto gb = guide_back_to_line(frame, *ctx.mapper, route, heading, cfg.route_material,
                                             cfg.custom_hsv, server_minute, cfg.sunrise, cfg.sunset,
                                             precomputed_wl.view());
                gb.has_value()) {
                const bool reversal =
                    last_guide_back_angle.has_value() &&
                    std::abs(std::remainder(gb->angle - *last_guide_back_angle, 2.0 * std::numbers::pi)) >
                        kGuideBackMaxReversalRad;
                const bool stalled_dist =
                    guide_back_steps > 0 && gb->dist_px >= last_guide_back_dist - 3.0 * ctx.mapper->scale();
                const int next_no_improve = stalled_dist ? (guide_back_no_improve + 1) : 0;
                const auto gb_look = [&](double d) {
                    return Point{
                        gb->synthetic.feet.x +
                            static_cast<int>(std::lround(std::cos(gb->angle) * d * ctx.mapper->scale())),
                        gb->synthetic.feet.y +
                            static_cast<int>(std::lround(std::sin(gb->angle) * d * ctx.mapper->scale())),
                    };
                };
                const bool wet_ahead =
                    pond_scene_water_valid(scene) &&
                    (mask_at(scene.water.mask_small.view(), geometry, gb_look(14.0)) ||
                     mask_at(scene.water.mask_small.view(), geometry, gb_look(27.0)));
                if (!reversal && next_no_improve < 2 && !wet_ahead) {
                    route = std::move(gb->synthetic);
                    guiding_back = true;
                    ++guide_back_steps;
                    guide_back_no_improve = next_no_improve;
                    last_guide_back_angle = gb->angle;
                    last_guide_back_dist = gb->dist_px;
                    detail::emit_info(ctx, "偏离鱼塘路线，启动安全回线引导（距线约 " +
                                               std::to_string(static_cast<int>(std::lround(gb->dist_px))) +
                                               "px，第 " + std::to_string(guide_back_steps) + "/" +
                                               std::to_string(kMaxGuideBackSteps) + " 步）");
                }
            }
        }
        if (route.status != RouteStatus::Follow) {
            reliable_still = 0;
            if (++route_lost_frames < kMaxLostFrames) {
                ctx.clock->sleep_s(0.13);
                continue;
            }
            if (moved && route.status == RouteStatus::End && !fishing_last_tick) {
                out.message = "白线/铺路尽头，已停步";
            } else {
                fail(route.status == RouteStatus::Ambiguous ? "pond_route_ambiguous" : "pond_route_lost",
                     "未能重新确认脚下路线，请站上路线并对准前方后重试");
            }
            break;
        }
        route_lost_frames = 0;
        if (!guiding_back) {
            fishing_last_tick = false;
        }

        if (pending_low_texture_verify) {
            const double scale = ctx.mapper->scale();
            const bool route_progressed =
                has_prev_route &&
                (distance(route.nearest, prev_nearest) >= 2.0 * scale ||
                 std::abs(std::remainder(route.heading - prev_heading, 2.0 * std::numbers::pi)) >= 0.03);
            if (route_progressed) {
                low_texture_steps = 0;
            } else if (++low_texture_steps > kMaxLowTextureFallbackSteps) {
                fail("pond_motion_unverified", "低纹理路段连续推进未确认进展，已停止推进");
                break;
            }
            before_step = {};
        }

        if (!ctx.hud_probe->is_rod_equipped(frame, *ctx.mapper)) {
            if (rod_select_attempted) {
                fail("pond_rod_unverified", "无法确认手持钓竿或处于空闲状态");
                break;
            }
            detail::ensure_rod_equipped(ctx, frame);
            rod_select_attempted = true;
            // 修复 [M-07]：切竿后等待 0.35s 结算切竿动画，避免下一帧立刻误报未装备。
            if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
                ctx.clock->sleep_s(0.35);
            }
            continue;
        }
        // 修复 [M-07]：确认已装备钓竿后复位尝试标志，后续意外脱竿仍可正常重装。
        rod_select_attempted = false;

        auto candidates = !guiding_back && !skip_search_once && !route.bend && pond_scene_water_valid(scene)
                              ? pond_fish(ctx, cfg, frame, scene, route.feet, route.mask.view(), /*confirming=*/false)
                              : std::vector<FishShadow>{};
        skip_search_once = false;
        if (!candidates.empty()) {
            reliable_still = 0;
            low_texture_steps = 0;
            ctx.clock->sleep_s(0.14);
            if (ctx.should_stop() || elapsed(ctx, deadline)) break;
            auto confirm = ctx.frames->capture();
            if (ctx.should_stop()) break;
            if (!confirm.ok() || !frame_geometry_ok(ctx, confirm.value.view(), geometry, safe)) {
                fail("pond_capture", "找鱼复核失败或显示区域发生变化");
                break;
            }
            auto cf = confirm.value.view();
            if (route_frame_changed(frame, cf) && ctx.hud_probe->is_rod_equipped(cf, *ctx.mapper)) {
                const auto confirmed_scene = segment_frame(cf);
                const auto confirmed_route = observe_pond_route(cf, heading, confirmed_scene);
                const auto locked = confirmed_route.status == RouteStatus::Follow
                                        ? detail::match_pond_fish(
                                              candidates.front(),
                                              pond_fish(ctx, cfg, cf, confirmed_scene,
                                                        confirmed_route.feet,
                                                        confirmed_route.mask.view(),
                                                        /*confirming=*/true),
                                              kLockRadius720 * ctx.mapper->scale())
                                        : std::nullopt;
                if (locked && !ctx.should_stop() && deadline - ctx.clock->now_s() >= 0.3) {
                    ++out.fish_sighted;
                    bool release_verified = false;
                    FishShadow tracked = *locked;
                    Image last_live_frame = confirm.value.clone();
                    Image last_authorized_frame = confirm.value.clone();
                    // 修复 [M-07]：瞄准回调全程透传 confirmed_route.mask.view()，屏蔽路面暗斑。
                    auto live = [&](const ImageView& fv) -> std::vector<FishShadow> {
                        if (ctx.should_stop() || elapsed(ctx, deadline) ||
                            !frame_geometry_ok(ctx, fv, geometry, safe) ||
                            !route_frame_changed(last_live_frame.view(), fv)) {
                            return {};
                        }
                        last_live_frame = Image::from_view(fv);
                        const auto fresh_scene = segment_frame(fv);
                        const auto same = detail::match_pond_fish(
                            tracked,
                            pond_fish(ctx, cfg, fv, fresh_scene, confirmed_route.feet,
                                      confirmed_route.mask.view(), /*confirming=*/true),
                            kLockRadius720 * ctx.mapper->scale());
                        if (!same) return {};
                        tracked = *same;
                        return {*same};
                    };
                    auto authorize = [&](const ImageView& fv, Point bobber) {
                        if (ctx.should_stop() || elapsed(ctx, deadline) ||
                            !frame_geometry_ok(ctx, fv, geometry, safe)) {
                            return false;
                        }
                        const auto fresh_scene = segment_frame(fv);
                        if (!is_safe_target(fresh_scene, *ctx.mapper, confirmed_route.feet, bobber,
                                            confirmed_route.mask.view())) {
                            return false;
                        }
                        const auto same = detail::match_pond_fish(
                            tracked,
                            pond_fish(ctx, cfg, fv, fresh_scene, confirmed_route.feet,
                                      confirmed_route.mask.view(), /*confirming=*/true),
                            kLockRadius720 * ctx.mapper->scale());
                        release_verified = same &&
                                           distance(center(*same), bobber) <= 36.0 * ctx.mapper->scale() &&
                                           route_frame_changed(last_authorized_frame.view(), fv);
                        if (release_verified) last_authorized_frame = Image::from_view(fv);
                        return release_verified;
                    };
                    // 对齐统一签名 ([H-02])：第 13 参 local_fish_detect_fn 传空，第 14 参传 authorize。
                    const auto aim = aim_and_cast_reticle_guarded(
                        ctx, center(tracked), 0.2, std::min(5.5, deadline - ctx.clock->now_s()),
                        true, true, OceanSide::None, false, {}, live, std::nullopt,
                        cfg.fishing.cast_strategy, {}, authorize);
                    fishing_last_tick = true;
                    skip_search_once = true;
                    has_prev_route = false;
                    if (frames.failed()) break;
                    if (ctx.should_stop() || aim.status == AimCastStatus::Stopped) break;
                    if (aim.status == AimCastStatus::CaptureFailed) {
                        fail("pond_aim_capture", "瞄准时截屏失败");
                        break;
                    }
                    if (!aim.cast_released && pond_scene_water_valid(confirmed_scene)) {
                        if (const auto cancel_hint = detail::infer_pond_cancel_hint(
                                confirmed_scene.water.mask_small.view(), geometry, confirmed_route.feet,
                                center(tracked));
                            cancel_hint.has_value()) {
                            const int deg = static_cast<int>(std::lround(*cancel_hint * 180.0 / std::numbers::pi));
                            detail::emit_info(ctx, "鱼塘瞄准取消，记录靠岸水线方位提示 (" + std::to_string(deg) + "°)");
                        }
                    }

                    auto reel = detail::PondReelOutcome::Miss;
                    if (aim.cast_released && aim.hit_fish && release_verified) {
                        ++out.casts_attempted;
                        std::optional<Point> real_float;
                        std::optional<Point> candidate;
                        const auto pre_release = aim.last_frame.view();
                        const auto old_scene = segment_frame(pre_release);
                        auto old_floats = pond_floats(pre_release, old_scene, *ctx.mapper,
                                                      confirmed_route.feet, aim.final_bobber);
                        const auto earlier = pond_floats(cf, confirmed_scene, *ctx.mapper,
                                                         confirmed_route.feet, aim.final_bobber);
                        old_floats.insert(old_floats.end(), earlier.begin(), earlier.end());
                        Image previous = aim.last_frame.clone();
                        Image last_poll_frame;

                        // 修复 [H-04]：先跳过起手 0.35s 抬竿帧，再在最多 10×0.14s 窗内确认落水新浮漂。
                        if (pond_scene_water_valid(old_scene) && !ctx.should_stop() && !elapsed(ctx, deadline)) {
                            ctx.clock->sleep_s(kFloatPreSettleS);
                        }
                        for (int i = 0; pond_scene_water_valid(old_scene) && i < kFloatConfirmPolls &&
                                        !ctx.should_stop() && !elapsed(ctx, deadline);
                             ++i) {
                            ctx.clock->sleep_s(kFloatConfirmPollIntervalS);
                            if (ctx.should_stop() || elapsed(ctx, deadline)) break;
                            auto cast_frame = ctx.frames->capture();
                            if (!cast_frame.ok()) {
                                if (!ctx.should_stop() || frames.failed()) {
                                    reel = detail::PondReelOutcome::CaptureFailed;
                                }
                                break;
                            }
                            const auto cast_view = cast_frame.value.view();
                            last_poll_frame = cast_frame.value.clone();
                            if (!route_frame_changed(previous.view(), cast_view)) continue;
                            const auto cast_scene = segment_frame(cast_view);
                            const auto observed = pond_floats(cast_view, cast_scene, *ctx.mapper,
                                                              confirmed_route.feet, aim.final_bobber);
                            const double same_radius = 10.0 * ctx.mapper->scale();
                            const bool unique_new =
                                observed.size() == 1 &&
                                !ctx.hud_probe->is_idle_hud(cast_view, *ctx.mapper) &&
                                std::none_of(old_floats.begin(), old_floats.end(), [&](Point p) {
                                    return distance(p, observed.front()) <= same_radius;
                                });
                            previous = std::move(cast_frame.value);
                            if (!unique_new) {
                                candidate.reset();
                                continue;
                            }
                            if (candidate && distance(*candidate, observed.front()) <= same_radius) {
                                real_float = observed.front();
                                break;
                            }
                            candidate = observed.front();
                        }

                        if (real_float && !ctx.should_stop()) {
                            consecutive_float_unverified = 0;
                            reel = detail::reel_pond_cast(ctx, cfg.fishing, illuminant, out,
                                                          last_call_check_s, deadline, *real_float,
                                                          tracked.is_gold, session.session_id(),
                                                          start_s, escaped, timeouts);
                        } else if (reel != detail::PondReelOutcome::CaptureFailed &&
                                   !ctx.should_stop() && !elapsed(ctx, deadline)) {
                            // 修复 [H-04]：单次未确认浮漂时先安全收竿防挂线并记 Miss，连续 3 次未确认再报错停机。
                            if (!last_poll_frame.empty() &&
                                frame_geometry_ok(ctx, last_poll_frame.view(), geometry, safe)) {
                                (void)retract_if_line_still_active(ctx, last_poll_frame.view(), 0.15);
                            } else if (auto recover = ctx.frames->capture();
                                       recover.ok() && frame_geometry_ok(ctx, recover.value.view(), geometry, safe)) {
                                (void)retract_if_line_still_active(ctx, recover.value.view(), 0.15);
                            }
                            ++consecutive_float_unverified;
                            detail::emit_warn(ctx, "抛竿后未确认水中浮漂，已尝试安全收竿（连续 " +
                                                       std::to_string(consecutive_float_unverified) + "/" +
                                                       std::to_string(kMaxConsecutiveFloatUnverified) + " 次）");
                            if (consecutive_float_unverified >= kMaxConsecutiveFloatUnverified) {
                                fail("pond_float_unverified", "连续抛竿未能确认水中浮漂，已停止触控");
                                break;
                            }
                            reel = detail::PondReelOutcome::Miss;
                        }
                    }

                    if (frames.failed()) break;
                    if (ctx.should_stop() || reel == detail::PondReelOutcome::Stopped) break;
                    if (reel == detail::PondReelOutcome::CaptureFailed) {
                        fail("pond_reel_capture", "等咬或收线时截屏失败");
                        break;
                    }
                    if (aim.stamina_exhausted || reel == detail::PondReelOutcome::Stamina) {
                        if (!cfg.fishing.auto_eat || !ctx.food || elapsed(ctx, deadline)) {
                            fail("pond_stamina", "体力不足，鱼塘钓鱼已停止");
                            break;
                        }
                        auto live_frame = ctx.frames->capture();
                        if (ctx.should_stop()) break;
                        if (live_frame.ok() && frame_geometry_ok(ctx, live_frame.value.view(), geometry, safe)) {
                            (void)retract_if_line_still_active(ctx, live_frame.value.view(), 0.15);
                        }
                        const auto meal = run_safe_eat_guarded(ctx, AutoEatConfig{}, true);
                        out.eat_attempts += meal.attempts;
                        if (meal.outcome != EatOutcome::AteRestored &&
                            meal.outcome != EatOutcome::NotNeeded &&
                            meal.outcome != EatOutcome::OvereatDismissed) {
                            fail("pond_stamina", "补食未确认，鱼塘钓鱼已停止");
                            break;
                        }
                    }
                    continue;
                }
            }
            after = std::move(confirm);
        }

        const auto after_scene = !after.value.empty() ? segment_frame(after.value.view()) : detail::PondSceneSegment{};
        const auto step_route = !after.value.empty()
                                    ? observe_pond_route(after.value.view(), heading, after_scene)
                                    : LineObservation{};
        const auto& step = after.value.empty() ? route : step_route;
        if (step.status != RouteStatus::Follow) continue;
        const auto step_frame = after.value.empty() ? frame : after.value.view();
        if (ctx.should_stop() || elapsed(ctx, deadline)) break;
        if (!after.value.empty() && !is_pre_eat_hud_ready(ctx, step_frame, false)) continue;
        if (!ctx.hud_probe->is_rod_equipped(step_frame, *ctx.mapper)) continue;

        const auto water = after.value.empty() ? scene.water.mask_small.view() : after_scene.water.mask_small.view();
        const auto look = [&](double d) {
            return Point{
                step.feet.x + static_cast<int>(std::lround(std::cos(step.angle) * d * ctx.mapper->scale())),
                step.feet.y + static_cast<int>(std::lround(std::sin(step.angle) * d * ctx.mapper->scale())),
            };
        };
        if (mask_at(water, geometry, look(14.0)) || mask_at(water, geometry, look(27.0))) {
            fail("pond_water_ahead", "路线前方被识别为水面，已停止以免走入鱼塘");
            break;
        }
        before_step = Image::from_view(step_frame);
        after = {};
        if (!route_step(ctx, stick, step)) {
            if (!ctx.should_stop() && !elapsed(ctx, deadline)) {
                fail("pond_touch_unconfirmed", "沿线触控未成功，已松开摇杆");
            }
            break;
        }
        prev_nearest = step.nearest;
        prev_heading = step.heading;
        has_prev_route = true;
        heading = step.heading;
        moved = true;
        ctx.clock->sleep_s(0.10);
    }

    stick.release_all();
    if (frames.failed()) {
        fail("pond_capture_unverified", "画面无法核验或显示区域发生变化，本轮已停止");
    } else if (frames.externally_stopped()) {
        fail("stopped", "已停止鱼塘钓鱼");
    } else if (elapsed(ctx, deadline) && (out.ok || out.error_code.empty())) {
        out.ok = true;
        out.error_code.clear();
        out.message = "达到鱼塘钓鱼时长上限";
    } else if (out.message.empty()) {
        fail("pond_interrupted", "鱼塘钓鱼提前结束");
    }

    out.summary = format_harvest_summary(out.harvest_counts, out.total_catches);
    if (out.radiant_catches > 0) {
        out.summary += "｜焕彩 ×" + std::to_string(out.radiant_catches);
    }
    session.finish(frames.failed() ? "interrupted"
                                   : frames.externally_stopped() ? "stopped"
                                                                 : out.ok ? "completed" : "interrupted");
    return out;
}

} // namespace petit
