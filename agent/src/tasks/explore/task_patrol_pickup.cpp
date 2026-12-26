#include "explore_common.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "coastal_pickup_pd_adapter.hpp"
#include "petit/beach_vision.hpp"
#include "petit/coastal_contour.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/explore/coastal_shoal_planner.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/frame_motion_gate.hpp"
#include "petit/harvest_toast_ocr.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/bpp_map_tuning_profile.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/nav/start_point_navigator.hpp"
#include "petit/nav/terrain_zones.hpp"
#include "petit/nav/white_line_navigator.hpp"
#include "petit/network_recovery.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/services/tool_service.hpp"
#include "petit/task_recovery.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"

namespace petit {

namespace {

// 优先从缓存导航网格中估算离当前位置最近的深海方位（左/右）。
OceanSide infer_ocean_side_from_nav(const nav::NavSession& nav) {
    if (!nav.active() || !nav.pose().yaw_known) return OceanSide::None;
    const nav::Pose2D np = nav.pose();
    const auto shore = nav.find_nearest_shore_tile(
        static_cast<float>(np.x), static_cast<float>(np.y), "coastal_pickup");
    if (!shore.has_value()) return OceanSide::None;
    static constexpr int kDx8[8] = {1, -1, 0, 0, 1, 1, -1, -1};
    static constexpr int kDy8[8] = {0, 0, 1, -1, 1, -1, 1, -1};
    double vx = 0.0, vy = 0.0;
    int wcnt = 0;
    for (int d = 0; d < 8; ++d) {
        const int nx = shore->gx + kDx8[d];
        const int ny = shore->gy + kDy8[d];
        if (nav.grid().in_bounds(nx, ny) &&
            nav.grid().cell_kind(nx, ny) == nav::GridCellKind::WaterDeep) {
            vx += static_cast<double>(kDx8[d]);
            vy += static_cast<double>(kDy8[d]);
            ++wcnt;
        }
    }
    if (wcnt == 0 || (std::abs(vx) < 1e-6 && std::abs(vy) < 1e-6)) return OceanSide::None;
    const double sea_yaw = nav::normalize_angle_deg(std::atan2(vx, -vy) * (180.0 / VirtualJoystick::kPi));
    const double rel = nav::angle_diff_deg(sea_yaw, np.yaw_deg);
    return (rel < 0.0) ? OceanSide::Left : OceanSide::Right;
}

// 从真浅滩列表中筛选允许区域内的候选浅滩，并汇总全部待扫真浅滩格供草地归岸优先对准。
std::vector<nav::ShoalRegion> filter_allowed_shoals(const nav::NavSession& nav,
                                                    const nav::ShoalExtractionResult& ext) {
    std::vector<nav::ShoalRegion> out;
    if (ext.regions.empty()) return out;
    const bool has_zones = nav.has_zone_constraints("coastal_pickup");
    for (const auto& reg : ext.regions) {
        if (reg.safe_cells.empty()) continue;
        if (!has_zones) {
            out.push_back(reg);
            continue;
        }
        nav::ShoalRegion filtered = reg;
        filtered.safe_cells.clear();
        for (const Point& p : reg.safe_cells) {
            if (nav.is_point_allowed(static_cast<float>(p.x) + 0.5f,
                                     static_cast<float>(p.y) + 0.5f,
                                     "coastal_pickup")) {
                filtered.safe_cells.push_back(p);
            }
        }
        filtered.safe_area_cells = static_cast<int>(filtered.safe_cells.size());
        if (!filtered.safe_cells.empty()) {
            out.push_back(std::move(filtered));
        }
    }
    return out;
}

std::vector<Point> collect_pending_shoal_cells(const std::vector<nav::ShoalRegion>& regions,
                                               const std::set<int>& swept_ids) {
    std::vector<Point> cells;
    for (const auto& reg : regions) {
        if (swept_ids.count(reg.id) > 0) continue;
        cells.insert(cells.end(), reg.safe_cells.begin(), reg.safe_cells.end());
    }
    return cells;
}

std::optional<std::size_t> find_nearby_unswept_shoal_index(
    const std::vector<nav::ShoalRegion>& regions,
    const std::set<int>& swept_ids,
    nav::Vec2d pose_xy,
    double enter_radius_cells) {
    std::optional<std::size_t> best_idx;
    double best_d = enter_radius_cells;
    for (std::size_t i = 0; i < regions.size(); ++i) {
        if (swept_ids.count(regions[i].id) > 0) continue;
        for (const Point& p : regions[i].safe_cells) {
            const double d = std::hypot(pose_xy.x - (static_cast<double>(p.x) + 0.5),
                                        pose_xy.y - (static_cast<double>(p.y) + 0.5));
            if (d <= best_d) {
                best_d = d;
                best_idx = i;
            }
        }
    }
    return best_idx;
}

// 合并 beach_seg 净化浅滩掩膜与连通潮间带掩膜，确保 Tight-ROI 不漏掉浅滩龙虾/螃蟹/虾。
ImageView merge_shoal_masks_for_pickup_roi(const CoastalSceneSegment& scene, Image& scratch) {
    const bool has_beach_shoal = !scene.beach_shoal_mask_small.empty() &&
                                 scene.beach_shoal_mask_small.channels() == 1;
    const bool has_tidal = !scene.tidal_mask_small.empty() &&
                           scene.tidal_mask_small.channels() == 1;
    if (has_beach_shoal && has_tidal &&
        scene.beach_shoal_mask_small.width() == scene.tidal_mask_small.width() &&
        scene.beach_shoal_mask_small.height() == scene.tidal_mask_small.height()) {
        const int w = scene.beach_shoal_mask_small.width();
        const int h = scene.beach_shoal_mask_small.height();
        scratch = Image(w, h, 1, 0);
        for (int y = 0; y < h; ++y) {
            const std::uint8_t* a = scene.beach_shoal_mask_small.row(y);
            const std::uint8_t* b = scene.tidal_mask_small.row(y);
            std::uint8_t* dst = scratch.row(y);
            for (int x = 0; x < w; ++x) {
                dst[x] = (a[x] != 0u || b[x] != 0u) ? 255u : 0u;
            }
        }
        return scratch.view();
    }
    if (has_beach_shoal) return scene.beach_shoal_mask_small.view();
    if (has_tidal) return scene.tidal_mask_small.view();
    return {};
}

// 赶海单帧检测调度：
// - P1-5a：有有效 beach_seg 掩膜时合并沙滩+浅滩求 Tight-ROI，占比 <0.8% 短路跳过 beach_det；无 beach_seg 时全图兼容。
// - P1-5b：跳过高置信明确目标，按龙虾避险优先级/近距/不确定度排序后单帧最多调用 detect_crop Top-2。
BeachTargetPlan evaluate_beachcombing_frame_throttled(const ImageView& frame_bgr,
                                                      CoastalSceneSegment& scene,
                                                      const BeachDetectorAI* full_det,
                                                      const BeachDetectorAI* crop_det,
                                                      const CoordMapper* mapper,
                                                      const BeachFilterOptions& opts = {}) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return {};
    }
    if (full_det == nullptr || !full_det->ready()) {
        return evaluate_beachcombing_frame(frame_bgr, scene, nullptr, nullptr, mapper, opts);
    }

    std::vector<BeachDetection> raw_dets;
    if (scene.used_beach_seg_onnx) {
        Image shoal_scratch;
        const ImageView sand_v = (!scene.beach_sand_mask_small.empty() &&
                                  scene.beach_sand_mask_small.channels() == 1)
                                     ? scene.beach_sand_mask_small.view()
                                     : ImageView{};
        const ImageView shoal_v = merge_shoal_masks_for_pickup_roi(scene, shoal_scratch);
        const bool has_pickup_mask = !sand_v.empty() || !shoal_v.empty();
        if (has_pickup_mask) {
            const BeachRoiPreprocessOptions roi_opts{};
            const auto roi = BeachDetectorAI::compute_pickup_search_roi(
                sand_v, shoal_v, frame_bgr.width(), frame_bgr.height(), roi_opts);
            if (!roi.has_value()) {
                // beach_seg 有效但沙滩+浅滩占比 < 0.8%：标记已走检测路径以抑制无意义的 LAB 全图回退。
                BeachTargetPlan skipped{};
                skipped.used_onnx_detector = true;
                return skipped;
            }
            const double frame_area =
                std::max(1.0, static_cast<double>(frame_bgr.width()) * static_cast<double>(frame_bgr.height()));
            const double roi_area = static_cast<double>(roi->w) * static_cast<double>(roi->h);
            raw_dets = (roi_area / frame_area >= 0.90)
                           ? full_det->detect(frame_bgr, opts.base_conf, BeachDetectorAI::kDefaultNmsIou)
                           : full_det->detect_in_roi(
                                 frame_bgr, *roi, opts.base_conf, BeachDetectorAI::kDefaultNmsIou, roi_opts);
        } else {
            raw_dets = full_det->detect(frame_bgr, opts.base_conf, BeachDetectorAI::kDefaultNmsIou);
        }
    } else {
        raw_dets = full_det->detect(frame_bgr, opts.base_conf, BeachDetectorAI::kDefaultNmsIou);
    }

    std::vector<BeachDetection> used_reefs;
    const int erased = apply_reef_rock_erasure_to_scene(
        raw_dets, frame_bgr.width(), frame_bgr.height(), scene, mapper,
        opts.reef_rock_conf, opts.reef_erase_pad_px, &used_reefs);

    const ImageView shoal_for_filter =
        !scene.beach_shoal_mask_small.empty() ? scene.beach_shoal_mask_small.view() : scene.tidal_mask_small.view();

    std::vector<BeachDetection> prepared_dets;
    if (crop_det != nullptr && crop_det->ready()) {
        constexpr std::size_t kMaxCropVerifiesPerFrame = 2;
        constexpr float kCropSkipHighConf = 0.60f;
        const double frame_s = std::max(0.25, std::min(static_cast<double>(frame_bgr.width()) / 1280.0,
                                                       static_cast<double>(frame_bgr.height()) / 720.0));
        const double player_x = static_cast<double>(frame_bgr.width()) * 0.5;
        const double player_y = static_cast<double>(frame_bgr.height()) * 0.58;
        const double warn_dist_px = std::max(0.0, opts.lobster_warning_max_dist_px_720) * frame_s;
        const float track_conf = std::max(0.14f, opts.base_conf * 0.65f);

        struct CropCandidate {
            std::size_t index = 0;
            bool hazard_priority = false;
            int dist_bucket = 0;
            float uncertainty = 0.0f;
        };
        const double dist_bucket_px = std::max(1.0, 24.0 * frame_s);
        std::vector<CropCandidate> candidates;
        for (std::size_t i = 0; i < raw_dets.size(); ++i) {
            const BeachDetection& d = raw_dets[i];
            if (!is_beach_clawed_lobster(d.class_id) || d.confidence < opts.base_conf) {
                continue;
            }
            const double dist_px = std::hypot(d.cx() - player_x, d.cy() - player_y);
            const bool is_remote = opts.force_crop_verify ||
                                   (dist_px > opts.remote_lobster_dist_px_720 * frame_s) ||
                                   (d.width() < opts.remote_lobster_max_box_w_720 * frame_s);
            if (!is_remote) {
                continue;
            }
            const bool in_warn_radius = (dist_px <= warn_dist_px);
            const bool has_warn = d.has_warning();
            // 避险圈外且非预警的高置信明确螯龙虾直接跳过 crop，避免浪费推理预算。
            if (!opts.force_crop_verify && !has_warn && !in_warn_radius && d.confidence >= kCropSkipHighConf) {
                continue;
            }
            const double safe_dist = std::isfinite(dist_px) ? std::max(0.0, dist_px) : 1e9;
            const int dist_bucket = static_cast<int>(std::floor(safe_dist / dist_bucket_px));
            const float raw_unc = std::abs(d.confidence - opts.lobster_crop_verified_conf);
            const float safe_unc = std::isfinite(raw_unc) ? raw_unc : 1e9f;
            candidates.push_back(CropCandidate{
                i,
                has_warn || in_warn_radius,
                dist_bucket,
                safe_unc});
        }

        // 严格弱序：按 (hazard_priority desc, 24px 离散距离桶 asc, uncertainty asc, index asc) 排序，杜绝容差环 UB。
        std::stable_sort(candidates.begin(), candidates.end(),
                         [](const CropCandidate& a, const CropCandidate& b) {
                             if (a.hazard_priority != b.hazard_priority) return a.hazard_priority;
                             if (a.dist_bucket != b.dist_bucket) return a.dist_bucket < b.dist_bucket;
                             if (a.uncertainty != b.uncertainty) return a.uncertainty < b.uncertainty;
                             return a.index < b.index;
                         });

        std::vector<bool> dropped(raw_dets.size(), false);
        const std::size_t verify_count = std::min(kMaxCropVerifiesPerFrame, candidates.size());
        for (std::size_t k = 0; k < verify_count; ++k) {
            const std::size_t idx = candidates[k].index;
            const BeachDetection& cand = raw_dets[idx];
            const Point center{
                static_cast<int>(std::lround(cand.cx())),
                static_cast<int>(std::lround(cand.cy()))};
            const auto crop_dets = crop_det->detect_crop(
                frame_bgr, center, opts.crop_verify_size, track_conf, BeachDetectorAI::kDefaultNmsIou);
            const auto verified = verify_clawed_lobster_with_crop_detections(
                cand, crop_dets, frame_s, opts.lobster_crop_verified_conf);
            if (verified.has_value()) {
                raw_dets[idx] = *verified;
            } else {
                dropped[idx] = true;
            }
        }

        prepared_dets.reserve(raw_dets.size());
        for (std::size_t i = 0; i < raw_dets.size(); ++i) {
            if (!dropped[i]) {
                prepared_dets.push_back(raw_dets[i]);
            }
        }
    } else {
        prepared_dets = std::move(raw_dets);
    }

    // 传入 crop_det=nullptr，杜绝下游 filter_and_rank_beach_detections 再次触发无上限串行 detect_crop。
    BeachTargetPlan plan = filter_and_rank_beach_detections(
        prepared_dets,
        frame_bgr.width(),
        frame_bgr.height(),
        scene.ocean.mask_small.view(),
        shoal_for_filter,
        scene.beach_sand_mask_small.view(),
        opts,
        {},
        nullptr);
    plan.reef_rocks = std::move(used_reefs);
    plan.reef_rocks_erased = erased;
    return plan;
}

// 合并沙滩与浅滩掩膜（320x180 单通道），供赶海静态跳过门控计算沙滩局部 MAD。
ImageView build_beach_zone_mask_small(const CoastalSceneSegment& scene,
                                      Image& shoal_scratch,
                                      Image& beach_scratch) {
    const ImageView sand_v =
        (!scene.beach_sand_mask_small.empty() && scene.beach_sand_mask_small.channels() == 1)
            ? scene.beach_sand_mask_small.view()
            : ImageView{};
    const ImageView shoal_v = merge_shoal_masks_for_pickup_roi(scene, shoal_scratch);
    if (!sand_v.empty() && !shoal_v.empty() &&
        sand_v.width() == shoal_v.width() && sand_v.height() == shoal_v.height()) {
        beach_scratch = Image(sand_v.width(), sand_v.height(), 1, 0);
        const std::size_t n = static_cast<std::size_t>(sand_v.width()) *
                              static_cast<std::size_t>(sand_v.height());
        const std::uint8_t* sa = sand_v.data();
        const std::uint8_t* sb = shoal_v.data();
        std::uint8_t* dst = beach_scratch.data();
        for (std::size_t i = 0; i < n; ++i) {
            dst[i] = (sa[i] != 0 || sb[i] != 0) ? 255u : 0u;
        }
        return beach_scratch.view();
    }
    return !sand_v.empty() ? sand_v : shoal_v;
}

// L1 直行期 coastal_seg/beach_seg 帧间运动复用缓存：委托 FrameMotionGate（64x36 零堆分配缩略图、
// 连续复用上限 <= 3 帧、累计 MAD + 1D 平移量 + 时效硬门禁，转向/交互/贴边/警戒立即失效）。
struct CoastalSegReuseCache {
    FrameMotionGate gate{};
    CoastalSceneSegment scene{};
    bool allow_next_reuse = false;

    void invalidate() noexcept {
        gate.invalidate();
        allow_next_reuse = false;
    }

    bool try_reuse(const FrameThumb64x36& cur_thumb,
                   double now_s,
                   bool eligible_state,
                   CoastalSceneSegment& out_scene) {
        SegReuseConfig reuse_cfg{};
        reuse_cfg.max_consecutive_reuses = 3;
        reuse_cfg.max_mad = 5.5;
        reuse_cfg.max_shift_thumb_px = 1.3;
        reuse_cfg.max_age_s = 0.75;
        const SegReuseDecision dec =
            gate.evaluate_seg_reuse(cur_thumb, now_s, allow_next_reuse && eligible_state, reuse_cfg);
        if (!dec.can_reuse) {
            return false;
        }
        // 深拷贝掩膜，防止下游 apply_reef_rock_erasure_to_scene 原地改写缓存帧。
        out_scene = scene;
        gate.record_reused_tick();
        return true;
    }

    void store(const FrameThumb64x36& cur_thumb, double now_s, const CoastalSceneSegment& cur_scene) {
        scene = cur_scene;
        gate.commit_fresh_seg(cur_thumb, now_s);
        allow_next_reuse = false;
    }
};

// L1 赶海沙滩掩膜静态跳过门控：仅在无目标/无警戒且沙滩区域 MAD 与全局平移量均极低时跳过重复 beachcombing_det，
// 并配备 <= 1.2s 周期全量 beachcombing_det 强制兜底，避免静止/慢步期白跑目标检测。
struct BeachDetStaticGate {
    FrameMotionGate gate{};
    FrameThumb64x36 last_det_thumb{};
    bool last_had_target_or_warning = true;

    void invalidate() noexcept {
        gate.reset_full_detect_timer();
        last_det_thumb = {};
        last_had_target_or_warning = true;
    }

    bool should_skip_static_det(const FrameThumb64x36& cur_thumb,
                                const CoastalSceneSegment& scene,
                                double now_s,
                                bool eligible_state) const noexcept {
        if (!eligible_state || last_had_target_or_warning ||
            !cur_thumb.valid || !last_det_thumb.valid) {
            return false;
        }
        if (gate.is_full_detect_due(now_s, 1.2)) {
            return false;
        }
        const FrameMotionSample motion = FrameMotionGate::compare_thumbs(last_det_thumb, cur_thumb);
        if (!motion.valid || motion.shift_mag_thumb() >= 0.8) {
            return false;
        }
        Image shoal_scratch;
        Image beach_scratch;
        const ImageView beach_mask = build_beach_zone_mask_small(scene, shoal_scratch, beach_scratch);
        if (!beach_mask.empty()) {
            int masked_cells = 0;
            const double beach_mad =
                FrameMotionGate::masked_thumb_mad(last_det_thumb, cur_thumb, beach_mask, &masked_cells);
            if (masked_cells >= 24) {
                return beach_mad < 3.5;
            }
        }
        return motion.mad < 2.5;
    }

    void record_ran(const FrameThumb64x36& cur_thumb, double now_s, const BeachTargetPlan& plan) noexcept {
        last_det_thumb = cur_thumb;
        gate.mark_full_detect_ran(now_s);
        last_had_target_or_warning = !plan.targets.empty() || plan.has_lobster_warning;
    }
};

} // namespace

// ---- PetitCoastalPickup（双道沙滩防涉水 + 拾取 + 钳子 + 周期调度） ----

CoastalPickupConfig CoastalPickupConfig::from_json(std::string_view json_text) {
    CoastalPickupConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& obj = parsed.value;
    if (const auto* v = obj.find("filter_mode"); v && v->is_string() && !v->as_string().empty()) {
        cfg.filter_mode = v->as_string();
    }
    if (const auto* v = obj.find("block_snowball"); v && v->is_bool()) cfg.block_snowball = v->as_bool();
    if (const auto* v = obj.find("patrol_mode"); v && v->is_string() && !v->as_string().empty()) {
        cfg.patrol_mode = v->as_string();
    }
    if (const auto* v = obj.find("nav_mode"); v && v->is_string() && !v->as_string().empty()) {
        const std::string& nm = v->as_string();
        if (nm == "hybrid_pd_map" || nm == "coastal_visual" ||
            nm == "map_patrol" || nm == "white_line") {
            cfg.nav_mode = nm;
        }
    }
    if (const auto* v = obj.find("auto_generate_hybrid_route"); v && v->is_bool()) {
        cfg.auto_generate_hybrid_route = v->as_bool();
    }
    if (const auto* v = obj.find("route_material"); v && v->is_string() && !v->as_string().empty()) {
        cfg.route_material = v->as_string();
    }
    if (const auto* v = obj.find("custom_hsv"); v && v->is_string()) {
        cfg.custom_hsv = v->as_string();
    }
    if (const auto* v = obj.find("sun_hours"); v && v->is_string()) {
        (void)common::parse_sun_hours_hhmm(v->as_string(), cfg.sunrise, cfg.sunset);
    }
    if (const auto* v = obj.find("patrol_minutes"); v && v->is_number()) {
        cfg.patrol_minutes = std::clamp(v->as_double(5.0), 0.05, 180.0);
    }
    if (const auto* v = obj.find("interval_minutes"); v && v->is_number()) {
        cfg.interval_minutes = std::clamp(v->as_double(30.0), 0.0, 720.0);
    }
    if (const auto* v = obj.find("max_cycles"); v && v->is_number()) {
        cfg.max_cycles = std::clamp(v->as_int(1), 0, 50);
    }
    if (const auto* v = obj.find("enable_tongs"); v && v->is_bool()) cfg.enable_tongs = v->as_bool();
    if (const auto* v = obj.find("auto_eat"); v && v->is_bool()) cfg.auto_eat = v->as_bool();
    if (const auto* v = obj.find("beach_offset_px"); v && v->is_number()) {
        cfg.beach_offset_px_720 = std::clamp(v->as_double(225.0), 120.0, 340.0);
    }
    if (const auto* v = obj.find("map_nav_to_start"); v && v->is_bool()) cfg.map_nav_to_start = v->as_bool();
    if (const auto* v = obj.find("init_start_point"); v && v->is_bool()) cfg.init_start_point = v->as_bool();
    if (const auto* v = obj.find("map_checkpoint_density"); v && v->is_string() &&
        nav::is_valid_map_checkpoint_density(v->as_string())) {
        cfg.map_checkpoint_density = common::to_lower_ascii(v->as_string());
    }
    if (const auto* v = obj.find("map_nav_timeout_s"); v && v->is_number()) {
        cfg.map_nav_timeout_s = std::clamp(v->as_double(90.0), 15.0, 600.0);
    }
    if (const auto* v = obj.find("use_cached_map"); v && v->is_bool()) cfg.use_cached_map = v->as_bool();
    if (const auto* v = obj.find("island_id"); v && v->is_string()) cfg.island_id = v->as_string();
    if (const auto* v = obj.find("auto_nav_to_coast"); v && v->is_bool()) cfg.auto_nav_to_coast = v->as_bool();
    if (const auto* v = obj.find("enable_visit_unstuck"); v && v->is_bool()) cfg.enable_visit_unstuck = v->as_bool();
    if (const auto* v = obj.find("visit_star_code"); v && v->is_string()) cfg.visit_star_code = v->as_string();
    return cfg;
}

CoastalPickupResult run_coastal_pickup(TaskContext& ctx, const CoastalPickupConfig& cfg) {
    CoastalPickupResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.message = "缺少必要依赖";
        return res;
    }

    VirtualJoystick stick(*ctx.touch, *ctx.mapper, *ctx.clock);
    const services::ServiceContext sctx = detail::make_service_context(ctx);
    services::ToolService tool_svc{};
    perception::FramePerception tick_fp{};
    std::uint64_t frame_seq = 0;

    // 统一起步：白线模式或显式初始化开始点先执行起点标定/寻路；
    // hybrid_pd_map / map_patrol 直接挂载长生命周期 NavSession 避免开局重复开两次 M 图。
    bool handled_start_nav = false;
    if (cfg.init_start_point || (cfg.map_nav_to_start && cfg.nav_mode == "white_line")) {
        nav::StartPointNavConfig sp_cfg{};
        sp_cfg.map_nav_to_start = cfg.map_nav_to_start;
        sp_cfg.init_start_point = cfg.init_start_point;
        sp_cfg.auto_nav_to_coast = cfg.map_nav_to_start && cfg.auto_nav_to_coast;
        sp_cfg.map_checkpoint_density = cfg.map_checkpoint_density;
        sp_cfg.timeout_s = std::clamp(cfg.map_nav_timeout_s, 15.0, 600.0);
        sp_cfg.task_tag = "coastal_pickup";
        sp_cfg.island_id = cfg.island_id;
        sp_cfg.seek_white_line_on_arrival = (cfg.nav_mode == "white_line");
        sp_cfg.route_material = cfg.route_material;
        sp_cfg.custom_hsv = cfg.custom_hsv;
        sp_cfg.sunrise = cfg.sunrise;
        sp_cfg.sunset = cfg.sunset;
        sp_cfg.unstuck.enable_visit_unstuck = cfg.enable_visit_unstuck;
        sp_cfg.unstuck.visit_star_code = cfg.visit_star_code;
        (void)nav::navigate_to_task_start_point(ctx, stick, sp_cfg);
        handled_start_nav = true;
        if (ctx.should_stop()) {
            res.ok = false;
            res.message = "已停止定时自动赶海";
            return res;
        }
    }

    if (cfg.nav_mode == "white_line") {
        class PickupWhiteLineHooks final : public nav::IWhiteLineTaskHooks {
        public:
            PickupWhiteLineHooks(TaskContext& c,
                                 const CoastalPickupConfig& cf,
                                 CoastalPickupResult& r,
                                 const services::ServiceContext& sc,
                                 services::ToolService& ts,
                                 perception::FramePerception& fp,
                                 std::uint64_t& seq)
                : ctx(c), cfg(cf), res(r), sctx(sc), tool_svc(ts), tick_fp(fp), frame_seq(seq) {}
            nav::WhiteLineHookResult on_step_progress(int forward_steps,
                                                      const nav::WhiteLineSnapshot&) override {
                if ((forward_steps % 2) == 0) {
                    return {nav::HookDecision::PauseAndAct, {}};
                }
                return {};
            }
            nav::WhiteLineHookResult on_pause_act(Image& frame,
                                                  double,
                                                  VirtualJoystick& joy) override {
                if (frame.empty() || ctx.should_stop()) return {};
                const ImageView fv = frame.view();
                tick_fp.reset_for_frame(fv, ++frame_seq);
                if (cfg.enable_tongs && ctx.vision && ctx.vision->yellow_catch.has_tongs_template()) {
                    if (auto th = tool_svc.detect_yellow_catch(sctx, tick_fp, services::ToolKind::Tongs);
                        th.has_value()) {
                        joy.release_move();
                        const Point act_pt = ctx.mapper->point("cast_button");
                        (void)detail::hold_click_action(ctx, act_pt, 0.42);
                        ++res.tongs_caught;
                        ctx.clock->sleep_s(0.35);
                    }
                }
                if (!ctx.should_stop() && ctx.vision && ctx.vision->pickup.has_template()) {
                    if (auto pick = ctx.vision->pickup.detect(fv, *ctx.mapper); pick.has_value()) {
                        auto tags = detail::ocr_roi(ctx, fv, ctx.mapper->roi("item_tag"));
                        const auto prompt_hits = detail::ocr_roi(ctx, fv, ctx.mapper->roi("pickup_prompt"));
                        tags.insert(tags.end(), prompt_hits.begin(), prompt_hits.end());
                        bool saw_pier_npc = false;
                        bool is_snow = false;
                        std::optional<OcrHit> target_tag;
                        for (const auto& h : tags) {
                            if (cfg.block_snowball && h.text.find("雪球") != std::string::npos) {
                                is_snow = true;
                                continue;
                            }
                            const auto kind = classify_coastal_item(h.text, cfg.block_snowball);
                            if (kind == CoastalItemKind::PierNpc) {
                                saw_pier_npc = true;
                                break;
                            }
                            if (!target_tag.has_value() &&
                                is_shell_coral_pickup_enabled(cfg) &&
                                coastal_item_matches_filter(kind, cfg.filter_mode)) {
                                target_tag = h;
                            }
                        }
                        if (saw_pier_npc) {
                            ++res.pier_npc_avoided;
                            detail::emit_warn(ctx, "白线赶海检测到码头 NPC，拒绝点击交互按钮避免误出海");
                        } else if (is_snow && !target_tag.has_value()) {
                            ++res.snowballs_blocked;
                        } else if (target_tag.has_value()) {
                            // 严禁传入未注册槽位 "pickup_button"（静默回退 (0,0) 误点左上角）；
                            // 仅在 OCR 明确命中合法目标时点击真实交互胶囊/标签中心，兜底须经 has_point("interact_button") 校验。
                            std::optional<Point> click_pt;
                            if (pick->click_pt.x > 0 && pick->click_pt.y > 0) {
                                click_pt = pick->click_pt;
                            } else if (!pick->pill_box.empty()) {
                                click_pt = pick->pill_box.center();
                            } else if (!target_tag->box.empty()) {
                                click_pt = target_tag->box.center();
                            } else if (ctx.mapper->has_point("interact_button")) {
                                click_pt = ctx.mapper->point("interact_button");
                            }
                            if (click_pt.has_value() && ctx.touch &&
                                ctx.touch->click(click_pt->x, click_pt->y)) {
                                ++res.items_picked;
                                ctx.clock->sleep_s(0.30);
                            }
                        }
                    }
                }
                return {};
            }
            TaskContext& ctx;
            const CoastalPickupConfig& cfg;
            CoastalPickupResult& res;
            const services::ServiceContext& sctx;
            services::ToolService& tool_svc;
            perception::FramePerception& tick_fp;
            std::uint64_t& frame_seq;
        };
        PickupWhiteLineHooks hooks(ctx, cfg, res, sctx, tool_svc, tick_fp, frame_seq);
        nav::WhiteLineNavConfig nav_cfg{};
        nav_cfg.task_label = "赶海白线/地砖巡逻";
        nav_cfg.line_detector = "ai";
        nav_cfg.dead_end_mode = (cfg.patrol_mode == "one_way") ? "stop" : "loop";
        nav_cfg.auto_lock_pitch = true;
        nav_cfg.wood_stations = false;
        nav_cfg.continuous_cruise = true;
        nav_cfg.sunrise = cfg.sunrise;
        nav_cfg.sunset = cfg.sunset;
        nav_cfg.max_total_minutes = std::max(0.5, cfg.patrol_minutes);
        nav::WhiteLineNavigator navigator(ctx, nav_cfg, &hooks);
        const auto stats = navigator.run();
        res.cycles_completed = stats.completed ? 1 : 0;
        res.ok = stats.completed && !ctx.should_stop();
        res.message = "赶海白线/地砖巡逻完成（拾取 " + std::to_string(res.items_picked) +
                      "，钳子 " + std::to_string(res.tongs_caught) + "）";
        return res;
    }

    const bool shell_coral_pickup_on = is_shell_coral_pickup_enabled(cfg);
    const bool keep_map_patrol =
        (cfg.nav_mode == "map_patrol" || cfg.nav_mode == "hybrid_pd_map");
    nav::NavSession nav;
    nav::NavSessionOptions nav_opt{};
    nav_opt.use_cached_map = keep_map_patrol && cfg.use_cached_map;
    nav_opt.island_id = cfg.island_id;
    nav_opt.unstuck.enable_visit_unstuck = cfg.enable_visit_unstuck;
    nav_opt.unstuck.visit_star_code = cfg.visit_star_code;
    if (keep_map_patrol) {
        (void)nav.try_attach(ctx, "coastal_pickup", nav_opt);
    }
    nav::NavIdleGuard nav_idle_guard{&nav, &ctx};
    nav::UnstuckState unstuck_state{};
    if (nav.active()) {
        detail::emit_info(ctx, std::string("赶海已启用") +
                                   (cfg.nav_mode == "hybrid_pd_map" ? "混合 P/PD + 缓存地图" : "缓存地图巡滩") +
                                   "导航（网格 " + std::to_string(nav.grid().width()) + "x" +
                                   std::to_string(nav.grid().height()) + "）");
    } else if (cfg.nav_mode == "hybrid_pd_map") {
        detail::emit_info(ctx, "未检测到可用缓存岛屿地图，混合赶海模式已静默降级为视觉 P/PD 巡航");
    }

    // 加载赶海真浅滩与沙滩车道热更新调参（复用既有 nav.json 指纹缓存，零冗余新配置系统）。
    const auto bpp_tuning = nav::bpp::load_bpp_map_tuning_profile(ctx.resolver);
    const nav::bpp::BppCoastalShoalProfile shoal_tuning =
        (bpp_tuning != nullptr) ? bpp_tuning->coastal_shoal : nav::bpp::BppCoastalShoalProfile{};

    auto make_beach_weight_cfg = [&]() {
        explore::CoastalBeachWeightConfig bw_cfg{};
        bw_cfg.shell_coral_pickup_enabled = shell_coral_pickup_on;
        bw_cfg.beach_non_preferred_half_penalty = shoal_tuning.beach_non_preferred_half_penalty;
        bw_cfg.grass_near_penalty_no_pickup = shoal_tuning.grass_near_penalty_no_pickup;
        bw_cfg.grass_deep_penalty_no_pickup = shoal_tuning.grass_deep_penalty_no_pickup;
        bw_cfg.grass_near_penalty_with_pickup = shoal_tuning.grass_near_penalty_with_pickup;
        bw_cfg.grass_deep_penalty_with_pickup = shoal_tuning.grass_deep_penalty_with_pickup;
        bw_cfg.dock_apron_penalty = shoal_tuning.dock_apron_penalty;
        return bw_cfg;
    };

    // 构造赶海专属内存临时沙滩加权网格与跨岛真浅滩提取结果（零修改磁盘 soft_cost.bin）。
    nav::ShoalExtractConfig shoal_ext_cfg{};
    shoal_ext_cfg.shoal_nav_y_min = shoal_tuning.shoal_nav_y_min;
    shoal_ext_cfg.deep_sea_inset_cells = shoal_tuning.shoal_deep_sea_inset_cells;
    nav::ShoalExtractionResult shoal_extraction{};
    std::vector<nav::ShoalRegion> shoal_regions;
    nav::WeightedTraversableGrid coastal_grid{};
    if (nav.active() && nav.terrain_zones() != nullptr) {
        shoal_extraction = nav::extract_true_shoals(*nav.terrain_zones(), shoal_ext_cfg);
        shoal_regions = filter_allowed_shoals(nav, shoal_extraction);
        coastal_grid = explore::build_coastal_beach_weighted_grid(
            nav.grid(), *nav.terrain_zones(), make_beach_weight_cfg());
        detail::emit_info(
            ctx, "赶海地形分区已就绪：真浅滩 " + std::to_string(shoal_regions.size()) +
                     " 片，沙滩车道偏向=" + std::string(shell_coral_pickup_on ? "靠内陆（捡贝壳/珊瑚枝）" : "靠海（纯钳子/不捡贝壳）"));
    }

    explore::CoastalPickupPdConfig pd_cfg{};
    pd_cfg.shell_coral_pickup_enabled = shell_coral_pickup_on;
    pd_cfg.beach_seaward_offset_px_720 = shoal_tuning.beach_seaward_offset_px_720;
    pd_cfg.beach_inland_offset_px_720 = shoal_tuning.beach_inland_offset_px_720;
    pd_cfg.deg_per_camera_px_720 =
        nav.active() ? nav.effective_deg_per_camera_px(ctx.mapper->frame_height()) : 0.24;
    explore::CoastalPickupPdAdapter pd_adapter(pd_cfg);
    (void)lock_top_down_pitch(ctx, stick);

    const bool one_way = (cfg.patrol_mode == "one_way" || cfg.patrol_mode == "single_pass");
    const int target_cycles = one_way ? 1 : cfg.max_cycles;
    bool startup_coast_checked = handled_start_nav;
    double last_call_check_t = -1e9;
    double last_dlg_check_t = -1e9;
    double last_pitch_t = ctx.clock->now_s();
    NetworkReconnectGuard net_guard{};
    detail::emit_info(ctx, "开始海岸巡海赶海：模式=" + cfg.nav_mode +
                               "，巡逻=" + std::string(one_way ? "单程" : "往返") +
                               "，捡贝壳/珊瑚=" + std::string(shell_coral_pickup_on ? "开" : "关") +
                               "，计划轮次=" + (target_cycles > 0 ? std::to_string(target_cycles) : std::string("持续")) +
                               "，每轮 " + std::to_string(static_cast<int>(std::lround(cfg.patrol_minutes))) +
                               " 分钟，屏蔽雪球=" + std::string(cfg.block_snowball ? "开" : "关"));

    for (int cycle = 0; (target_cycles == 0 || cycle < target_cycles) && !ctx.should_stop(); ++cycle) {
        // 沙滩巡航偏移按是否启用贝壳/珊瑚枝动态锁定靠海侧 (50px) 或靠内陆侧 (135px)，每轮仅微调 ±10px 防单一轨迹。
        const double base_offset = explore::resolve_pickup_beach_offset_px_720(pd_cfg);
        const double lane_delta = (cycle % 2 == 0) ? 0.0 : (shell_coral_pickup_on ? -10.0 : 10.0);
        const double lane_offset = std::clamp(base_offset + lane_delta, 36.0, 220.0);
        pd_adapter.reset();
        const double cycle_start = ctx.clock->now_s();
        const double cycle_end = cycle_start + std::max(0.5, cfg.patrol_minutes * 60.0);
        double last_hb_t = cycle_start;
        double last_water_log_t = -1e9;
        double last_tick_t = cycle_start;
        bool cycle_interrupted = false;
        detail::emit_info(ctx, "开始第 " + std::to_string(cycle + 1) +
                                   (target_cycles > 0 ? ("/" + std::to_string(target_cycles)) : "") +
                                   " 轮海岸赶海（车道偏移 " + std::to_string(static_cast<int>(lane_offset)) + "px）");

        // 本轮真浅滩弓字形扫滩调度状态（map_patrol 与 hybrid_pd_map 共用）。
        std::set<int> swept_shoal_ids;
        explore::HybridShoalTourResult shoal_tour{};
        std::size_t shoal_tour_cursor = 0;
        std::optional<explore::ShoalSweepTracker> active_shoal_tracker;
        int active_shoal_id = 0;
        std::optional<nav::Vec2d> last_shoal_pose_xy;
        std::vector<nav::TileCoord> map_patrol_ring;
        std::size_t map_patrol_cursor = 0;
        int visual_shoal_streak = 0;
        bool visual_shoal_sweeping = false;
        int visual_shoal_legs = 0;
        double visual_shoal_leg_start_t = cycle_start;
        double visual_shoal_cooldown_until_t = -1e9;
        if (nav.active() && !shoal_regions.empty() && !coastal_grid.empty()) {
            const nav::Pose2D p0 = nav.pose();
            if (cfg.auto_generate_hybrid_route) {
                shoal_tour = explore::plan_hybrid_shoal_tour(
                    coastal_grid, *nav.terrain_zones(), nav::Vec2d{p0.x, p0.y}, shoal_regions);
                if (!shoal_tour.stops.empty()) {
                    detail::emit_info(
                        ctx, "启动自动生成混合路线：已排序 " + std::to_string(shoal_tour.stops.size()) +
                                 " 片真浅滩依次执行多趟弓字形往返扫滩");
                }
            }
            if (cfg.nav_mode == "map_patrol" && shoal_tour.stops.empty()) {
                map_patrol_ring = nav.build_optimized_patrol_tour("coastal_pickup", 6, 32, !one_way);
            }
        }

        OceanSide side = OceanSide::None;
        double last_bg_ocr_t = -1e9, skip_pickup_until = -1e9, last_tongs_t = -1e9, last_sal_t = -1e9, last_sal_log_t = -1e9;
        double last_motion_t = ctx.clock->now_s();
        int stall_ticks = 0, lost_streak = 0;
        detail::TransientCaptureTracker capture_tracker{};
        Image prev_frame;
        explore::NavMotionTracker nav_track(&nav, cycle_start);
        int nav_recovery_stalls = 0;
        int hard_stall_rounds = 0;
        double nav_recovery_cooldown_until = -1e9;
        double last_map_calib_t = cycle_start;
        std::int64_t nav_recovery_rev = nav.active() ? nav.overrides().revision : 0;
        bool prev_out_of_zone = false;
        LobsterWarningPauseGuard lobster_warn_guard{};
        CoastalSegReuseCache seg_cache{};
        BeachDetStaticGate beach_det_gate{};

        auto invalidate_all_motion_gates = [&]() noexcept {
            seg_cache.invalidate();
            beach_det_gate.invalidate();
        };

        auto handle_net_check = [&](const ImageView& fv, bool throttled, bool require_visual_hint) -> int {
            const int rc = explore::check_network_result(
                ctx, net_guard, fv, res, &stick, throttled, require_visual_hint);
            if (rc < 0) {
                cycle_interrupted = true;
            } else if (rc > 0) {
                (void)lock_top_down_pitch(ctx, stick);
                last_pitch_t = ctx.clock->now_s();
                prev_frame = {};
                stall_ticks = 0;
                lost_streak = 0;
                invalidate_all_motion_gates();
                nav_track.reset(last_pitch_t);
            }
            return rc;
        };

        auto run_shore_recovery = [&](const Image& cur_frame,
                                      bool stalled,
                                      bool target_missing,
                                      bool out_of_zone_only,
                                      bool reset_hard_stall_on_arrive) -> bool {
            bool arrived = false;
            if (!nav::try_nav_shore_recovery(ctx, stick, nav, cur_frame, nav_track.prev_frame(),
                                             "coastal_pickup", stalled, target_missing,
                                             out_of_zone_only, nav_recovery_stalls, arrived)) {
                return false;
            }
            if (arrived) {
                lost_streak = 0;
                stall_ticks = 0;
                if (reset_hard_stall_on_arrive) hard_stall_rounds = 0;
            }
            prev_frame = {};
            invalidate_all_motion_gates();
            nav_track.clear_after_recovery(ctx.clock->now_s());
            return true;
        };

        while (ctx.clock->now_s() < cycle_end && !ctx.should_stop()) {
            PETIT_OP_ROUND(ctx);
            PETIT_OP_SPAN(common::OpCategory::Action, "patrol_pickup");
            const double iter_start_t = ctx.clock->now_s();
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) {
                stick.release_move();
                seg_cache.invalidate();
                nav_track.reset(ctx.clock->now_s());
                std::string cap_err;
                const auto sv_err = cap.ok() ? std::string_view{} : std::string_view(cap.error);
                if (capture_tracker.on_failure(ctx, sv_err, cap_err) == detail::TransientCaptureAction::Retry) continue;
                res.ok = false; res.message = "截屏失败: " + cap_err; cycle_interrupted = true; break;
            }
            capture_tracker.reset();
            const ImageView fv = cap.value.view();
            // 绑定单帧共享感知缓存：同帧 coastal_seg 与 beach_seg 复用唯一一次 320x192 降采样，离拍自动 detach_frame。
            tick_fp.reset_for_frame(fv, ++frame_seq);
            perception::onnx::ScopedFramePerception tick_fp_scope(tick_fp, /*detach_on_exit=*/true);
            const double now = ctx.clock->now_s();
            bool did_nav_recovery = false;
            bool nav_did_discrete_step = false;
            bool commanded_walk = false;
            bool tick_had_turn_or_interact = false;
            bool reused_seg_this_tick = false;
            double walk_angle = -VirtualJoystick::kPi * 0.5;
            double walk_mag = 0.0;
            if (nav.active()) {
                nav_track.on_frame_captured(cap.value, now);
                if (nav.overrides().revision != nav_recovery_rev) {
                    nav_recovery_rev = nav.overrides().revision;
                    nav_recovery_cooldown_until = -1e9;
                    nav_recovery_stalls = 0;
                    seg_cache.invalidate();
                    if (nav.terrain_zones() != nullptr) {
                        shoal_regions = filter_allowed_shoals(nav, shoal_extraction);
                        coastal_grid = explore::build_coastal_beach_weighted_grid(
                            nav.grid(), *nav.terrain_zones(), make_beach_weight_cfg());
                    }
                }
            }
            if (detail::dismiss_incoming_call_if_present(ctx, fv, last_call_check_t, 1.5)) {
                seg_cache.invalidate();
                if (!stick.is_multitouch()) {
                    stick.release_move();
                }
            }
            if (const int net_rc = handle_net_check(fv, /*throttled=*/true, /*require_visual_hint=*/true);
                net_rc < 0) {
                break;
            } else if (net_rc > 0) {
                continue;
            }
            if ((now - last_dlg_check_t) >= 3.0) {
                last_dlg_check_t = now;
                const auto rec = recover_from_accidental_dialogue(ctx, &stick, 12.0, /*relock_pitch_after=*/true, &fv);
                if (rec.was_blocked) {
                    last_pitch_t = ctx.clock->now_s();
                    prev_frame = {};
                    seg_cache.invalidate();
                    nav_track.reset(last_pitch_t);
                    continue;
                }
            }
            if ((now - last_pitch_t) >= 12.0) {
                (void)stick.drag_camera(0.0, 110.0, 3, 0.012, /*resume_move=*/true);
                last_pitch_t = now;
                seg_cache.invalidate();
                tick_had_turn_or_interact = true;
            }
            if (now - last_hb_t >= 15.0) {
                last_hb_t = now;
                detail::emit_info(ctx, "巡海赶海中（第 " + std::to_string(cycle + 1) + " 轮 " +
                                           std::to_string(static_cast<int>(std::lround(now - cycle_start))) +
                                           "s）：拾取 " + std::to_string(res.items_picked) +
                                           " / 钳子 " + std::to_string(res.tongs_caught) +
                                           " / 拦雪球 " + std::to_string(res.snowballs_blocked) +
                                           " / 避NPC " + std::to_string(res.pier_npc_avoided) +
                                           " / 避水 " + std::to_string(res.water_evades));
            }

            if (cfg.auto_eat && ctx.food && is_pre_eat_hud_ready(ctx, fv, /*require_idle_hud=*/true)) {
                const auto fst = ctx.food->inspect(fv, *ctx.mapper);
                if (fst.hunger_zero || fst.low_stamina_toast) {
                    stick.release_move();
                    seg_cache.invalidate();
                    tick_had_turn_or_interact = true;
                    (void)run_safe_eat_guarded(ctx, AutoEatConfig{}, false);
                    nav_track.reset(ctx.clock->now_s());
                }
            }

            const CoastalSegmenterAI* seg_ai =
                ctx.coastal_ai ? ctx.coastal_ai->resolve_coastal_segmenter(ctx.resolver) : nullptr;
            const BeachSegmenterAI* beach_seg_ai =
                ctx.coastal_ai ? ctx.coastal_ai->resolve_beach_segmenter(ctx.resolver) : nullptr;
            // 首次进入赶海循环时按需懒加载 15 类全图/裁窗双检测器（失败后本轮不再重复扫盘）。
            if (ctx.coastal_ai != nullptr && ctx.resolver != nullptr &&
                (!ctx.coastal_ai->beach_det.ready() || !ctx.coastal_ai->beach_crop_det.ready())) {
                if (ctx.coastal_ai->load_report().beachcombing_det.filename.empty() &&
                    ctx.coastal_ai->load_report().beachcombing_det.fallback_reason.empty()) {
                    (void)ctx.coastal_ai->ensure_beachcombing_detectors_loaded(*ctx.resolver);
                }
            }
            const BeachDetectorAI* beach_det_ai =
                (ctx.coastal_ai && ctx.coastal_ai->beach_det.ready()) ? &ctx.coastal_ai->beach_det : nullptr;
            const BeachDetectorAI* beach_crop_ai =
                (ctx.coastal_ai && ctx.coastal_ai->beach_crop_det.ready()) ? &ctx.coastal_ai->beach_crop_det : nullptr;
            const FrameThumb64x36 cur_seg_thumb = FrameMotionGate::extract_thumb_64x36(fv);
            const bool seg_reuse_eligible =
                startup_coast_checked && !tick_had_turn_or_interact &&
                stall_ticks == 0 && lost_streak == 0 && !prev_out_of_zone &&
                !lobster_warn_guard.waiting && now >= skip_pickup_until;
            CoastalSceneSegment scene{};
            if (seg_cache.try_reuse(cur_seg_thumb, now, seg_reuse_eligible, scene)) {
                reused_seg_this_tick = true;
                seg_cache.allow_next_reuse = false;
            } else {
                seg_cache.invalidate();
                scene = segment_coastal_scene(fv, seg_ai, ctx.mapper, /*allow_onnx=*/true, beach_seg_ai,
                                              /*force_beach_seg=*/true);
                seg_cache.store(cur_seg_thumb, now, scene);
            }
            BeachTargetPlan beach_plan{};
            if (beach_det_ai != nullptr) {
                // L1 沙滩掩膜 + 帧间 MAD 静态跳过门控（<=1.2s 周期兜底；警戒态与有目标期绝不跳过）。
                const bool beach_det_skip_eligible =
                    startup_coast_checked && !tick_had_turn_or_interact &&
                    stall_ticks == 0 && lost_streak == 0 && !prev_out_of_zone &&
                    !lobster_warn_guard.waiting && now >= skip_pickup_until;
                if (beach_det_gate.should_skip_static_det(cur_seg_thumb, scene, now, beach_det_skip_eligible)) {
                    // 标记已走 ONNX 路径，避免下游在静态无目标帧退回全图 LAB 显著度扫描。
                    beach_plan.used_onnx_detector = true;
                } else {
                    // P1-5a Tight-ROI / 无滩区短路 + P1-5b Top-2 裁窗复核（严格串行，保持避险零削弱与礁岩 4px 擦除）。
                    beach_plan = evaluate_beachcombing_frame_throttled(fv, scene, beach_det_ai, beach_crop_ai, ctx.mapper);
                    beach_det_gate.record_ran(cur_seg_thumb, now, beach_plan);
                }
            }
            const OceanSegmentResult& ocean = scene.ocean;

            // 首帧若位于内陆（无明显海面）且尚未挂载长生命周期 NavSession，则用一次性作用域 NavSession 导至开始点/海边；
            // 已挂载 nav.active() 时严禁重复新建内层 NavSession（防双开 M 图及退出时陈旧位姿覆写 minimap_state.json）。
            if (!startup_coast_checked) {
                startup_coast_checked = true;
                if (!nav.active() && cfg.map_nav_to_start && (cfg.auto_nav_to_coast || keep_map_patrol) &&
                    cfg.patrol_minutes >= 0.10) {
                    const double rem_s = std::max(0.0, cycle_end - ctx.clock->now_s());
                    const double cfg_timeout_s = std::clamp(cfg.map_nav_timeout_s, 15.0, 600.0);
                    const double coast_timeout_s = std::min(cfg_timeout_s, std::max(1.5, rem_s * 0.85));
                    nav::StartPointNavConfig sp_cfg{};
                    sp_cfg.map_nav_to_start = true;
                    sp_cfg.init_start_point = false;
                    sp_cfg.auto_nav_to_coast = cfg.auto_nav_to_coast && (ocean.ocean_ratio < 0.10);
                    sp_cfg.map_checkpoint_density = cfg.map_checkpoint_density;
                    sp_cfg.allow_uncached_map_fallback = (cfg.patrol_minutes >= 0.50);
                    sp_cfg.task_tag = "coastal_pickup";
                    sp_cfg.island_id = cfg.island_id;
                    sp_cfg.timeout_s = coast_timeout_s;
                    sp_cfg.unstuck.enable_visit_unstuck = cfg.enable_visit_unstuck;
                    sp_cfg.unstuck.visit_star_code = cfg.visit_star_code;
                    if (sp_cfg.auto_nav_to_coast || ocean.ocean_ratio < 0.10) {
                        const auto sp_res = nav::navigate_to_task_start_point(ctx, stick, sp_cfg);
                        if (sp_res.used_map_nav) {
                            (void)lock_top_down_pitch(ctx, stick);
                            last_pitch_t = ctx.clock->now_s();
                            prev_frame = {};
                            side = OceanSide::None;
                            invalidate_all_motion_gates();
                            nav_track.reset(last_pitch_t);
                            continue;
                        }
                    }
                }
            }

            if (side == OceanSide::None) side = detect_ocean_side(ocean.mask_small.view());
            if (side == OceanSide::None && nav.active()) {
                side = infer_ocean_side_from_nav(nav);
            }
            if (nav.active() && !did_nav_recovery && cfg.patrol_minutes >= 0.30 &&
                ((now - last_map_calib_t) >= 28.0 ||
                 (nav.pose().sigma_xy >= 1.8 && (now - last_map_calib_t) >= 14.0))) {
                last_map_calib_t = now;
                nav_track.flush_pending_motion(now);
                const int maps_before = nav.map_open_count();
                const bool anchored = nav.maybe_reprobe(ctx, /*stalled=*/false, /*target_missing=*/false);
                if (nav.map_open_count() > maps_before && !ctx.should_stop()) {
                    (void)lock_top_down_pitch(ctx, stick);
                    last_pitch_t = ctx.clock->now_s();
                }
                if (anchored && !ctx.should_stop()) {
                    const nav::Pose2D ap = nav.pose();
                    if (const auto sh = nav.find_nearest_shore_tile(
                            static_cast<float>(ap.x), static_cast<float>(ap.y), "coastal_pickup");
                        sh.has_value()) {
                        const double sh_dist = std::hypot(sh->center_x() - ap.x, sh->center_y() - ap.y);
                        if (sh_dist > 3.5) {
                            detail::emit_info(
                                ctx, "缓存地图校准赶海：偏离缓存海岸 " +
                                         std::to_string(static_cast<int>(std::lround(sh_dist))) +
                                         " 格，触发 A* 归岸");
                            did_nav_recovery = true;
                            if (run_shore_recovery(cap.value, false, false, false, /*reset_hard_stall_on_arrive=*/true)) {
                                continue;
                            }
                        } else {
                            detail::emit_info(
                                ctx, "缓存地图完成赶海位姿校准：坐标=(" +
                                         std::to_string(static_cast<int>(std::lround(ap.x))) + "," +
                                         std::to_string(static_cast<int>(std::lround(ap.y))) + ")，距海岸 " +
                                         std::to_string(static_cast<int>(std::lround(sh_dist))) + " 格");
                        }
                    }
                }
            }
            const double tick_dt_s = std::clamp(now - last_tick_t, 0.04, 0.75);
            last_tick_t = now;
            // 纯深海掩膜（剔除浅滩与白浪）：用于浅滩涉水解禁与纯深海硬拦截；无 raw_deep 时回退 ocean 掩膜。
            const ImageView pure_deep_mask =
                (!scene.raw_deep_mask_small.empty() && scene.raw_deep_mask_small.channels() == 1)
                    ? scene.raw_deep_mask_small.view()
                    : ocean.mask_small.view();
            const auto deep_coast = analyze_coastline(pure_deep_mask, side, lane_offset);
            const auto coast = analyze_coastline(ocean.mask_small.view(), side, lane_offset);

            bool map_in_true_shoal = false;
            bool map_in_safe_wade = true;
            nav::Vec2d cur_pose_xy{};
            if (nav.active() && nav.terrain_zones() != nullptr) {
                const nav::Pose2D np = nav.pose();
                cur_pose_xy = nav::Vec2d{np.x, np.y};
                const int pgx = static_cast<int>(std::floor(np.x));
                const int pgy = static_cast<int>(std::floor(np.y));
                map_in_true_shoal = shoal_extraction.is_true_shoal(pgx, pgy);
                if (nav.terrain_zones()->is_deep_sea_ext(pgx, pgy) ||
                    (map_in_true_shoal && !shoal_extraction.is_safe_wade(pgx, pgy))) {
                    map_in_safe_wade = false;
                }
            }
            const bool in_shallow_wade = (map_in_true_shoal || scene.on_tidal_flat);

            // 1. 浅滩涉水解禁 + 纯深海硬拦截（仅地图越出 S_safe 或纯深海前水 >= 0.36 连续 2 帧 / 极端全深海触发）。
            explore::CoastalPickupTickInput safety_probe{};
            safety_probe.now_s = now;
            safety_probe.dt_s = tick_dt_s;
            safety_probe.ocean_side = side;
            safety_probe.deep_ahead_water_ratio = deep_coast.ahead_water_ratio;
            safety_probe.deep_feet_water_ratio = deep_coast.feet_water_ratio;
            safety_probe.raw_deep_ocean_ratio =
                (scene.raw_deep_ocean_ratio > 0.0) ? scene.raw_deep_ocean_ratio : deep_coast.ocean_ratio;
            safety_probe.tidal_ratio = scene.tidal_ratio;
            safety_probe.on_tidal_flat = scene.on_tidal_flat;
            safety_probe.inland_grass_ratio = scene.inland_grass_ratio;
            safety_probe.inland_snow_ratio = scene.inland_snow_ratio;
            safety_probe.beach_sand_ratio = scene.beach_sand_ratio;
            safety_probe.has_map_pose = nav.active();
            safety_probe.map_pose_xy = cur_pose_xy;
            safety_probe.map_pose_yaw_deg = nav.active() ? nav.pose().yaw_deg : 0.0;
            safety_probe.map_pose_yaw_known = nav.active() && nav.pose().yaw_known;
            safety_probe.map_in_true_shoal = map_in_true_shoal;
            safety_probe.map_in_safe_wade = map_in_safe_wade;
            safety_probe.coastal_grid = (!coastal_grid.empty()) ? &coastal_grid : nullptr;
            safety_probe.terrain_zones = nav.active() ? nav.terrain_zones() : nullptr;

            const bool deep_sea_triggered =
                (nav.active() && !map_in_safe_wade) ||
                (!in_shallow_wade &&
                 deep_coast.ahead_water_ratio >= pd_cfg.deep_sea_emergency_feet_ratio &&
                 deep_coast.feet_water_ratio >= pd_cfg.deep_sea_emergency_feet_ratio) ||
                (deep_coast.ahead_water_ratio >= pd_cfg.deep_sea_hard_evade_ratio &&
                 pd_adapter.deep_sea_streak() + 1 >= pd_cfg.deep_sea_hard_evade_frames);
            if (deep_sea_triggered) {
                (void)pd_adapter.step(safety_probe);
                invalidate_all_motion_gates();
                ++res.water_evades;
                PETIT_DBG_LOG(ctx, "[PICKUP] deep_sea_evade deep_ahead=" +
                                       std::to_string(static_cast<int>(std::lround(deep_coast.ahead_water_ratio * 100.0))) +
                                       "% deep_feet=" +
                                       std::to_string(static_cast<int>(std::lround(deep_coast.feet_water_ratio * 100.0))) +
                                       "% safe_wade=" + std::to_string(map_in_safe_wade ? 1 : 0));
                if (now - last_water_log_t >= 5.0) {
                    last_water_log_t = now;
                    detail::emit_info(ctx, "触发纯深海硬拦截向内陆转出（累计避水 " +
                                               std::to_string(res.water_evades) + " 次）");
                }
                const double away_dx = (side == OceanSide::Left) ? 190.0 : -190.0;
                (void)stick.drag_camera(away_dx, 0.0, 3, 0.014, true);
                nav::record_cam_drag_yaw(nav, away_dx);
                const double inland_angle = (side == OceanSide::Left) ? 0.0 : VirtualJoystick::kPi;
                (void)stick.step_move(inland_angle, 0.9, 0.35, /*release_after=*/false);
                nav::record_kinematic_step(nav, inland_angle, 0.9, 0.35);
                nav_track.set_moving_from_stick(stick, ctx.clock->now_s());
                ctx.clock->sleep_s(0.10);
                continue;
            }

            // 1.5 地图缓存区域约束：越界时跳过禁区采集趋近，优先 A* 回归最近允许岸边格。
            bool out_of_zone = false;
            if (nav.active()) {
                const nav::Pose2D pose = nav.pose();
                out_of_zone = nav.has_zone_constraints("coastal_pickup") &&
                              !nav.is_point_allowed(static_cast<float>(pose.x), static_cast<float>(pose.y), "coastal_pickup");
                if (out_of_zone && !prev_out_of_zone) {
                    nav_recovery_cooldown_until = -1e9;
                    nav_recovery_stalls = 0;
                }
                prev_out_of_zone = out_of_zone;
                if (out_of_zone && now >= nav_recovery_cooldown_until) {
                    PETIT_DBG_LOG(ctx, "[PICKUP] out_of_zone_recover stalls=" + std::to_string(stall_ticks) + " lost=" + std::to_string(lost_streak));
                    did_nav_recovery = true;
                    if (run_shore_recovery(cap.value, stall_ticks >= 5, lost_streak >= 6,
                                           /*out_of_zone_only=*/(lost_streak < 6 && stall_ticks < 5),
                                           /*reset_hard_stall_on_arrive=*/false)) {
                        continue;
                    }
                    const nav::Pose2D post_p = nav.pose();
                    out_of_zone = nav.has_zone_constraints("coastal_pickup") &&
                                  !nav.is_point_allowed(static_cast<float>(post_p.x), static_cast<float>(post_p.y), "coastal_pickup");
                    if (out_of_zone) nav_recovery_cooldown_until = now + 1.0;
                }
            }

            // 1.8 螯龙虾/海螯虾近距警戒姿态 {6, 9}（<=280px@720p）停步等待解除，上限 <=4.5s 后冷却绕离。
            const bool has_near_warning =
                !out_of_zone && beach_plan.used_onnx_detector && beach_plan.has_lobster_warning &&
                beach_plan.active_warning.has_value();
            bool warn_timed_out = false;
            if (lobster_warn_guard.should_pause(now, has_near_warning, &warn_timed_out)) {
                invalidate_all_motion_gates();
                stick.release_move();
                if (now - last_sal_log_t >= 2.0) {
                    last_sal_log_t = now;
                    detail::emit_info(
                        ctx, std::string("检测到近距警戒姿态 ") +
                                 beach_class_to_string(beach_plan.active_warning->warning_class_id) +
                                 "（距角色 " +
                                 std::to_string(static_cast<int>(std::lround(beach_plan.active_warning_dist_px_720))) +
                                 "px），停步等待解除再出钳");
                }
                detail::sleep_until_deadline(ctx.clock, iter_start_t + 0.22);
                continue;
            }
            if (warn_timed_out) {
                invalidate_all_motion_gates();
                tick_had_turn_or_interact = true;
                detail::emit_info(ctx, "警戒姿态停步等待已达 4.5s 上限，进入 3.0s 冷却绕离跳过以防站桩");
            }

            // 2. 钳子赶海黄标检测（委托 L2 ToolService；冷却 0.75s，长按主动作钮 0.42s 后松手挥夹）。
            if (!out_of_zone && cfg.enable_tongs && ctx.vision && ctx.vision->yellow_catch.has_tongs_template() &&
                (now - last_tongs_t) >= 0.75) {
                if (auto th = tool_svc.detect_yellow_catch(sctx, tick_fp, services::ToolKind::Tongs);
                    th.has_value()) {
                    pd_adapter.force_state(explore::CoastalPickupState::CaptureInteract, now);
                    invalidate_all_motion_gates();
                    stick.release_move();
                    const Point act_pt = ctx.mapper->point("cast_button");
                    (void)detail::hold_click_action(ctx, act_pt, 0.42);
                    ++res.tongs_caught;
                    if (nav.active()) {
                        nav.notify_event_completed();
                        if (active_shoal_tracker.has_value()) {
                            const nav::Pose2D cp = nav.pose();
                            active_shoal_tracker->mark_visited(nav::Vec2d{cp.x, cp.y});
                        }
                        nav_track.reset(ctx.clock->now_s());
                    }
                    detail::emit_ok(ctx, "赶海钳长按捕获 +1（图标 " + std::to_string(th->center.x) + "," +
                                             std::to_string(th->center.y) + "，累计 " +
                                             std::to_string(res.tongs_caught) + "）");
                    if (!ctx.should_stop()) {
                        ctx.clock->sleep_s(0.35);
                        HarvestToastOcr::observe_pickup_event(ctx, "", "shore", "coastal_pickup");
                    }
                    last_tongs_t = ctx.clock->now_s();
                    continue;
                }
            }

            // 3. 地上拾取检测（模板命中或后台 OCR 补漏）。
            const bool tpl_hit = (ctx.vision && ctx.vision->pickup.has_template() &&
                                  now >= skip_pickup_until &&
                                  ctx.vision->pickup.detect(fv, *ctx.mapper).has_value());
            if (tpl_hit || (now - last_bg_ocr_t) >= 0.65) {
                last_bg_ocr_t = now;
                auto all_tags = detail::ocr_roi(ctx, fv, ctx.mapper->roi("item_tag"));
                const auto prompt_hits = detail::ocr_roi(ctx, fv, ctx.mapper->roi("pickup_prompt"));
                all_tags.insert(all_tags.end(), prompt_hits.begin(), prompt_hits.end());

                bool saw_pier_npc = false;
                bool saw_snowball = false;
                std::optional<OcrHit> target_tag;
                for (const auto& h : all_tags) {
                    if (cfg.block_snowball && h.text.find("雪球") != std::string::npos) {
                        saw_snowball = true;
                        continue;
                    }
                    const auto kind = classify_coastal_item(h.text, cfg.block_snowball);
                    if (kind == CoastalItemKind::PierNpc) {
                        saw_pier_npc = true;
                        break;
                    }
                    if (shell_coral_pickup_on &&
                        coastal_item_matches_filter(kind, cfg.filter_mode) &&
                        (kind == CoastalItemKind::Shell || kind == CoastalItemKind::Coral || tpl_hit)) {
                        target_tag = h;
                        break;
                    }
                }

                if (saw_pier_npc) {
                    // 码头 NPC 硬避让：后退 0.9s + 向内陆绕离 1.4s，绝不按交互键误出海。
                    pd_adapter.force_state(explore::CoastalPickupState::CaptureInteract, now);
                    invalidate_all_motion_gates();
                    ++res.pier_npc_avoided;
                    detail::emit_warn(ctx, "检测到码头 NPC，后退绕离避免误出海（累计 " +
                                               std::to_string(res.pier_npc_avoided) + " 次）");
                    stick.release_move();
                    (void)stick.step_move(VirtualJoystick::kPi * 0.5, 1.0, 0.90);
                    nav::record_kinematic_step(nav, VirtualJoystick::kPi * 0.5, 1.0, 0.90);
                    const double inland_angle = (side == OceanSide::Left) ? 0.0 : VirtualJoystick::kPi;
                    (void)stick.step_move(inland_angle, 1.0, 1.40);
                    nav::record_kinematic_step(nav, inland_angle, 1.0, 1.40);
                    nav_track.reset(ctx.clock->now_s());
                    skip_pickup_until = ctx.clock->now_s() + 2.0;
                    continue;
                }
                if (saw_snowball && !target_tag.has_value()) {
                    seg_cache.invalidate();
                    tick_had_turn_or_interact = true;
                    ++res.snowballs_blocked;
                    detail::emit_info(ctx, "已拦截跳过雪球（累计 " + std::to_string(res.snowballs_blocked) + " 次）");
                    skip_pickup_until = ctx.clock->now_s() + 1.8;
                } else if (!out_of_zone && target_tag.has_value() && now >= skip_pickup_until) {
                    pd_adapter.force_state(explore::CoastalPickupState::CaptureInteract, now);
                    invalidate_all_motion_gates();
                    const double s = std::max(0.25, ctx.mapper->scale());
                    const double dist_px = std::hypot(target_tag->box.center().x - fv.width() * 0.5,
                                                      target_tag->box.center().y - fv.height() * 0.58) / s;
                    if (tpl_hit || dist_px <= 150.0) {
                        stick.release_move();
                        ctx.clock->sleep_s(0.10);
                        (void)stick.tap_slot("interact_button", 0.05, false);
                        ++res.items_picked;
                        if (nav.active()) nav.notify_event_completed();
                        detail::emit_ok(ctx, "拾取：" + target_tag->text + "（累计 " +
                                                 std::to_string(res.items_picked) + "）");
                        ctx.clock->sleep_s(0.38);
                        if (!ctx.should_stop()) {
                            static thread_local HarvestToastOcr s_pickup_harvest_ocr;
                            (void)s_pickup_harvest_ocr.observe_pickup_result_lazy(
                                ctx, target_tag->text, "shore", "coastal_pickup");
                            const auto rec = recover_from_accidental_dialogue(ctx, &stick, 8.0, true);
                            if (rec.was_blocked) last_pitch_t = ctx.clock->now_s();
                        }
                        nav_track.reset(ctx.clock->now_s());
                        continue;
                    }
                    // 远距目标：轻转视角靠近（将 dx 留至下拍 record_motion 与 VO 融合，避免偏航重复计入）。
                    const double dx = std::clamp((target_tag->box.center().x - fv.width() * 0.5) / s * 0.30, -140.0, 140.0);
                    PETIT_DBG_LOG(ctx, "[PICKUP] steer_far_target dist_px=" + std::to_string(static_cast<int>(std::lround(dist_px))) + " dx=" + std::to_string(static_cast<int>(std::lround(dx))));
                    (void)stick.drag_camera(dx, 0.0, 3, 0.014, true);
                    const bool pushed = stick.walk_forward(1.0);
                    if (nav.active()) {
                        nav_track.add_cam_dx(dx);
                        nav.publish_state("coastal_pickup", std::nullopt, {}, false);
                        nav_track.update_after_tick(
                            stick, false, pushed, -VirtualJoystick::kPi * 0.5, 0.95,
                            std::move(cap.value), ctx.clock->now_s());
                    }
                    detail::sleep_until_deadline(ctx.clock, iter_start_t + 0.22);
                    continue;
                }
            }

            // 4. 自动跳跃提示。
            if (JumpPromptDetector::is_visible(fv, *ctx.mapper)) {
                seg_cache.invalidate();
                tick_had_turn_or_interact = true;
                (void)stick.tap_slot("jump_button", 0.04);
            }

            // 5. 五态互斥导航闭环：真浅滩 PCA 往返扫滩 / 草地地图对准回岸 / 海钓 P/PD 沙滩车道巡航。
            bool want_shoal_sweep = false;
            if (nav.active() && !shoal_regions.empty() && !coastal_grid.empty()) {
                const nav::Pose2D np = nav.pose();
                const nav::Vec2d cur_xy{np.x, np.y};
                if (active_shoal_tracker.has_value()) {
                    if (last_shoal_pose_xy.has_value()) {
                        active_shoal_tracker->mark_segment_visited(*last_shoal_pose_xy, cur_xy);
                    } else {
                        active_shoal_tracker->mark_visited(cur_xy);
                    }
                    last_shoal_pose_xy = cur_xy;
                    if (active_shoal_tracker->is_complete(0.92)) {
                        const int cov_pct = static_cast<int>(std::lround(active_shoal_tracker->coverage_ratio() * 100.0));
                        detail::emit_ok(ctx, "完成真浅滩 #" + std::to_string(active_shoal_id) +
                                                 " 弓字形多趟扫滩（覆盖率 " + std::to_string(cov_pct) + "%）");
                        swept_shoal_ids.insert(active_shoal_id);
                        active_shoal_tracker.reset();
                        active_shoal_id = 0;
                        last_shoal_pose_xy.reset();
                    }
                }
                if (!active_shoal_tracker.has_value()) {
                    // 遇滩即扫：不论是否开启启动自动生成混合路线，到达任意未扫真浅滩 3.5 格内均切入多趟弓字形扫滩。
                    if (const auto near_idx = find_nearby_unswept_shoal_index(
                            shoal_regions, swept_shoal_ids, cur_xy, 3.5);
                        near_idx.has_value()) {
                        const auto& reg = shoal_regions[*near_idx];
                        explore::ShoalSweepPlanConfig sw_cfg{};
                        sw_cfg.lane_spacing_cells = shoal_tuning.shoal_sweep_lane_spacing_cells;
                        auto sw_plan = explore::plan_shoal_serpentine_sweep(
                            reg, shoal_extraction, sw_cfg, cur_xy, &coastal_grid);
                        if (!sw_plan.empty()) {
                            active_shoal_id = reg.id;
                            const int lanes = sw_plan.lane_count;
                            active_shoal_tracker.emplace(std::move(sw_plan));
                            active_shoal_tracker->mark_visited(cur_xy);
                            last_shoal_pose_xy = cur_xy;
                            detail::emit_info(
                                ctx, "进入真浅滩 #" + std::to_string(active_shoal_id) +
                                         "，切入 PCA 弓字形往返扫滩（共 " + std::to_string(lanes) + " 趟）");
                        } else {
                            swept_shoal_ids.insert(reg.id);
                        }
                    }
                }
                want_shoal_sweep = active_shoal_tracker.has_value();
            } else {
                // 纯视觉模式（coastal_visual 或无缓存降级）：识别宽浅滩连续 2 帧后触发有限视觉往返扫滩。
                if (!visual_shoal_sweeping && now >= visual_shoal_cooldown_until_t) {
                    if (scene.on_tidal_flat && scene.tidal_ratio >= 0.25) {
                        if (++visual_shoal_streak >= 2) {
                            visual_shoal_sweeping = true;
                            visual_shoal_legs = 0;
                            visual_shoal_leg_start_t = now;
                            visual_shoal_streak = 0;
                        }
                    } else {
                        visual_shoal_streak = 0;
                    }
                } else if (visual_shoal_sweeping) {
                    if ((!scene.on_tidal_flat && scene.tidal_ratio < 0.12) || visual_shoal_legs >= 3) {
                        visual_shoal_sweeping = false;
                        visual_shoal_cooldown_until_t = now + 8.0;
                    }
                }
                want_shoal_sweep = visual_shoal_sweeping;
            }

            const std::vector<Point> pending_shoals =
                (!shoal_regions.empty()) ? collect_pending_shoal_cells(shoal_regions, swept_shoal_ids)
                                         : std::vector<Point>{};
            const ImageView contour_mask = in_shallow_wade ? pure_deep_mask : ocean.mask_small.view();
            const auto contour_plan =
                (side != OceanSide::None)
                    ? plan_coastal_contour_2d(contour_mask, side, scene.pier_mask_small.view(), lane_offset)
                    : std::nullopt;

            safety_probe.contour_plan = contour_plan;
            safety_probe.has_fallback_steer = coast.steer_err_x_720.has_value();
            safety_probe.fallback_steer_err_x_720 =
                coast.steer_err_x_720.has_value() ? *coast.steer_err_x_720 : 0.0;
            safety_probe.pending_shoal_cells = pending_shoals.empty() ? nullptr : &pending_shoals;
            safety_probe.shoal_sweep_requested = want_shoal_sweep;

            const explore::CoastalPickupTickOutput pd_out = pd_adapter.step(safety_probe);
            if (pd_out.should_invalidate_frame_caches) {
                invalidate_all_motion_gates();
            }

            // 5a. 草地归岸态（GrassReturn）：按缓存地图 Dijkstra 对准沙滩/待扫真浅滩平滑回岸，无地图走视觉回岸。
            if (pd_out.state == explore::CoastalPickupState::GrassReturn) {
                tick_had_turn_or_interact = true;
                if (pd_out.state_changed) {
                    detail::emit_info(
                        ctx, pd_out.grass_return_used_map
                                 ? "检测到站在草地上，按缓存地图 Dijkstra 对准最近沙滩/真浅滩平滑回岸"
                                 : "检测到站在草地上，按视觉方向平滑回岸");
                }
                if (nav.active()) nav.publish_state("grass_return", std::nullopt, {}, false);
                if (std::abs(pd_out.yaw_dx_px_720) >= 6.0) {
                    if (pd_out.need_pivot) stick.release_move();
                    (void)stick.drag_camera(pd_out.yaw_dx_px_720, 0.0, 3, 0.014, !pd_out.need_pivot);
                    nav_track.add_cam_dx(pd_out.yaw_dx_px_720);
                }
                if (pd_out.walk_forward && stick.push(pd_out.walk_angle_rad, 0.95)) {
                    commanded_walk = true;
                    walk_angle = pd_out.walk_angle_rad;
                    walk_mag = 0.95;
                }
            } else if (pd_out.state == explore::CoastalPickupState::ShoalSweep &&
                       active_shoal_tracker.has_value() && nav.active() && !coastal_grid.empty()) {
                // 5b. 缓存地图真浅滩 PCA 弓字形多趟往返扫滩（支持捕捉中断后断点续扫）。
                lost_streak = 0;
                const nav::Pose2D np = nav.pose();
                const nav::Vec2d cur_xy{np.x, np.y};
                if (const auto wp_idx = active_shoal_tracker->select_next_waypoint_index(cur_xy);
                    wp_idx.has_value()) {
                    const auto& wp = active_shoal_tracker->plan().waypoints[*wp_idx];
                    const double wp_dist = std::hypot(
                        cur_xy.x - (static_cast<double>(wp.cell.x) + 0.5),
                        cur_xy.y - (static_cast<double>(wp.cell.y) + 0.5));
                    if (wp_dist <= 1.45) {
                        active_shoal_tracker->mark_waypoint_reached(*wp_idx);
                    } else {
                        const Point cur_cell{
                            static_cast<int>(std::floor(np.x)),
                            static_cast<int>(std::floor(np.y))};
                        const auto astar = explore::plan_coastal_path(
                            coastal_grid, cur_cell, wp.cell, /*allow_cliff_jump=*/false, 8);
                        if (astar.found && !astar.waypoints.empty()) {
                            std::vector<nav::TileCoord> path;
                            path.reserve(astar.waypoints.size());
                            for (const auto& wpt : astar.waypoints) {
                                path.push_back(nav::TileCoord{wpt.gx, wpt.gy});
                            }
                            Image post_frame;
                            const bool reached = nav.step_along_path(
                                ctx, stick, cap.value, post_frame, path, /*max_steps=*/3,
                                "shoal_sweep", /*keep_holding=*/false, cycle_end);
                            nav_did_discrete_step = true;
                            tick_had_turn_or_interact = true;
                            if (reached) {
                                active_shoal_tracker->mark_waypoint_reached(*wp_idx);
                            }
                            const nav::Pose2D after_p = nav.pose();
                            active_shoal_tracker->mark_segment_visited(cur_xy, nav::Vec2d{after_p.x, after_p.y});
                            last_shoal_pose_xy = nav::Vec2d{after_p.x, after_p.y};
                        } else {
                            // 单点偶发不可达时跳过该点避免浅滩卡死。
                            active_shoal_tracker->mark_waypoint_reached(*wp_idx);
                        }
                    }
                }
            } else if (pd_out.state == explore::CoastalPickupState::ShoalSweep && visual_shoal_sweeping) {
                // 5c. 纯视觉宽浅滩往返扫滩：沿浅滩直行并叠加 15 类生物趋近，近深水缘或单趟超时折返。
                lost_streak = 0;
                double steer_dx = 0.0;
                const double s = std::max(0.25, ctx.mapper->scale());
                if (beach_plan.used_onnx_detector && !out_of_zone && now >= skip_pickup_until) {
                    for (const auto& det : beach_plan.targets) {
                        if (det.has_warning()) continue;
                        if (explore::try_blend_pickup_target_steer(
                                det.cx(), fv, s, deep_coast, side, /*in_shallow_wade=*/true, steer_dx)) {
                            break;
                        }
                    }
                }
                const bool leg_turn_due =
                    (deep_coast.ahead_water_ratio >= 0.24) || ((now - visual_shoal_leg_start_t) >= 2.4);
                if (leg_turn_due) {
                    const double turn_sign = ((visual_shoal_legs % 2) == 0) ? 1.0 : -1.0;
                    const double turn_dx = turn_sign * 180.0;
                    (void)stick.drag_camera(turn_dx, 0.0, 4, 0.014, false);
                    visual_shoal_leg_start_t = now;
                    ++visual_shoal_legs;
                    tick_had_turn_or_interact = true;
                } else {
                    if (stick.walk_forward(1.0)) {
                        commanded_walk = true;
                        walk_angle = -VirtualJoystick::kPi * 0.5;
                        walk_mag = 1.0;
                    }
                    if (std::abs(steer_dx) >= 8.0) {
                        (void)stick.drag_camera(steer_dx, 0.0, 3, 0.014, true);
                        tick_had_turn_or_interact = true;
                    }
                }
            } else if (cfg.nav_mode == "map_patrol" && nav.active() && !coastal_grid.empty() &&
                       (!shoal_tour.stops.empty() || !map_patrol_ring.empty())) {
                // 5d. 缓存地图巡滩模式：沿沙滩车道加权路径前往下一片未扫真浅滩或环岛海岸路点。
                lost_streak = 0;
                std::optional<Point> map_goal;
                while (shoal_tour_cursor < shoal_tour.stops.size() &&
                       swept_shoal_ids.count(shoal_tour.stops[shoal_tour_cursor].shoal_id) > 0) {
                    ++shoal_tour_cursor;
                }
                if (shoal_tour_cursor < shoal_tour.stops.size()) {
                    map_goal = shoal_tour.stops[shoal_tour_cursor].entry_cell;
                } else if (!map_patrol_ring.empty()) {
                    if (map_patrol_cursor >= map_patrol_ring.size()) {
                        if (one_way) break;
                        map_patrol_cursor = 0;
                    }
                    const auto& tc = map_patrol_ring[map_patrol_cursor];
                    map_goal = Point{tc.gx, tc.gy};
                }
                if (map_goal.has_value()) {
                    const nav::Pose2D np = nav.pose();
                    const Point cur_cell{
                        static_cast<int>(std::floor(np.x)),
                        static_cast<int>(std::floor(np.y))};
                    const auto astar = explore::plan_coastal_path(
                        coastal_grid, cur_cell, *map_goal, /*allow_cliff_jump=*/true, 14);
                    if (astar.found && !astar.waypoints.empty()) {
                        std::vector<nav::TileCoord> path;
                        path.reserve(astar.waypoints.size());
                        for (const auto& wpt : astar.waypoints) {
                            path.push_back(nav::TileCoord{wpt.gx, wpt.gy});
                        }
                        Image post_frame;
                        const bool arrived = nav.step_along_path(
                            ctx, stick, cap.value, post_frame, path, /*max_steps=*/4,
                            "coastal_pickup", /*keep_holding=*/false, cycle_end);
                        nav_did_discrete_step = true;
                        tick_had_turn_or_interact = true;
                        if (arrived && shoal_tour_cursor >= shoal_tour.stops.size() && !map_patrol_ring.empty()) {
                            ++map_patrol_cursor;
                        }
                    } else if (shoal_tour_cursor < shoal_tour.stops.size()) {
                        swept_shoal_ids.insert(shoal_tour.stops[shoal_tour_cursor].shoal_id);
                        ++shoal_tour_cursor;
                    } else if (!map_patrol_ring.empty()) {
                        ++map_patrol_cursor;
                    }
                }
            } else if (contour_plan.has_value() || coast.steer_err_x_720.has_value()) {
                // 5e. 沿安全沙滩车道 P/PD 循迹（支持 hybrid_pd_map 视觉沿海 + 缓存地图自动衔接真浅滩 + 15 类生物趋近）。
                lost_streak = 0;
                if (!out_of_zone && stall_ticks < 5) {
                    nav_recovery_stalls = 0;
                    nav_recovery_cooldown_until = -1e9;
                }
                if (nav.active()) nav.publish_state("coastal_pickup", std::nullopt, {}, false);
                if (pd_out.walk_forward && stick.walk_forward(1.0)) {
                    commanded_walk = true;
                    walk_angle = -VirtualJoystick::kPi * 0.5;
                    walk_mag = 1.0;
                } else if (pd_out.need_pivot) {
                    stick.release_move();
                }
                double steer_dx = pd_out.yaw_dx_px_720;
                const bool safe_from_deep = (deep_coast.ahead_water_ratio < 0.20 &&
                                             (in_shallow_wade || deep_coast.feet_water_ratio < 0.16));
                if (!out_of_zone && safe_from_deep && now >= skip_pickup_until &&
                    (now - last_sal_t) >= 0.35) {
                    last_sal_t = now;
                    const double s = std::max(0.25, ctx.mapper->scale());
                    if (beach_plan.used_onnx_detector) {
                        for (const auto& det : beach_plan.targets) {
                            if (det.has_warning()) continue;
                            if (!explore::try_blend_pickup_target_steer(
                                    det.cx(), fv, s, deep_coast, side, in_shallow_wade, steer_dx)) {
                                continue;
                            }
                            if (now - last_sal_log_t >= 4.0) {
                                last_sal_log_t = now;
                                detail::emit_info(
                                    ctx, std::string("发现 15 类赶海目标 ") +
                                             beach_class_to_string(det.class_id) + " (" +
                                             std::to_string(static_cast<int>(std::lround(det.cx()))) + "," +
                                             std::to_string(static_cast<int>(std::lround(det.cy()))) +
                                             ")，conf=" + std::to_string(static_cast<int>(std::lround(det.confidence * 100.0f))) +
                                             "%，温和偏航趋近");
                            }
                            break;
                        }
                    } else if (shell_coral_pickup_on) {
                        // 无赶海检测器时仅在启用贝壳/珊瑚枝拾取时回退 LAB 显著度 detect_beach_collectibles。
                        for (const auto& cand : detect_beach_collectibles(fv, ocean.mask_small.view())) {
                            if (cand.saliency < 28.0 || cand.area_px_720 < 80 || cand.area_px_720 > 8500) continue;
                            if (!explore::try_blend_pickup_target_steer(
                                    static_cast<double>(cand.center.x), fv, s, deep_coast, side, in_shallow_wade, steer_dx)) {
                                continue;
                            }
                            if (now - last_sal_log_t >= 4.0) {
                                last_sal_log_t = now;
                                detail::emit_info(ctx, "发现高置信沙滩目标 (" + std::to_string(cand.center.x) + "," +
                                                           std::to_string(cand.center.y) + ")，显著度=" +
                                                           std::to_string(static_cast<int>(std::lround(cand.saliency))) +
                                                           "，温和偏航趋近");
                            }
                            break;
                        }
                    }
                }
                if (std::abs(steer_dx) >= 4.0) {
                    (void)stick.drag_camera(steer_dx, 0.0, 3, 0.014, !pd_out.need_pivot);
                    nav_track.add_cam_dx(steer_dx);
                    invalidate_all_motion_gates();
                    tick_had_turn_or_interact = true;
                }
            } else {
                // 视觉失海岸时：hybrid_pd_map 优先用沿海 A* 跨障碍前往下一片待扫真浅滩，否则回退标准丢海恢复。
                invalidate_all_motion_gates();
                tick_had_turn_or_interact = true;
                ++lost_streak;
                if (lost_streak == 4) {
                    const int net_rc = handle_net_check(fv, /*throttled=*/false, /*require_visual_hint=*/false);
                    if (net_rc < 0) break;
                    if (net_rc > 0) continue;
                }
                if (nav.active() && !coastal_grid.empty() && cfg.auto_generate_hybrid_route &&
                    lost_streak >= 3 && now >= nav_recovery_cooldown_until) {
                    while (shoal_tour_cursor < shoal_tour.stops.size() &&
                           swept_shoal_ids.count(shoal_tour.stops[shoal_tour_cursor].shoal_id) > 0) {
                        ++shoal_tour_cursor;
                    }
                    if (shoal_tour_cursor < shoal_tour.stops.size()) {
                        const nav::Pose2D np = nav.pose();
                        const auto astar = explore::plan_coastal_path(
                            coastal_grid,
                            Point{static_cast<int>(std::floor(np.x)), static_cast<int>(std::floor(np.y))},
                            shoal_tour.stops[shoal_tour_cursor].entry_cell,
                            /*allow_cliff_jump=*/true,
                            14);
                        if (astar.found && !astar.waypoints.empty()) {
                            std::vector<nav::TileCoord> path;
                            path.reserve(astar.waypoints.size());
                            for (const auto& wpt : astar.waypoints) {
                                path.push_back(nav::TileCoord{wpt.gx, wpt.gy});
                            }
                            Image post_frame;
                            (void)nav.step_along_path(
                                ctx, stick, cap.value, post_frame, path, /*max_steps=*/4,
                                "coastal_pickup", /*keep_holding=*/false, cycle_end);
                            nav_did_discrete_step = true;
                            lost_streak = 0;
                            continue;
                        }
                    }
                }
                if (nav.active() && !did_nav_recovery && lost_streak >= 4 && now >= nav_recovery_cooldown_until) {
                    did_nav_recovery = true;
                    nav_track.flush_pending_yaw();
                    if (run_shore_recovery(cap.value, stall_ticks >= 5, /*target_missing=*/true,
                                           /*out_of_zone_only=*/false, /*reset_hard_stall_on_arrive=*/false)) {
                        continue;
                    }
                    nav_recovery_cooldown_until = now + 1.0;
                }
                if (lost_streak >= 14) {
                    if (one_way) break;
                    pd_adapter.force_state(explore::CoastalPickupState::HazardRecover, now);
                    nav_track.flush_pending_yaw();
                    (void)stick.step_move(VirtualJoystick::kPi * 0.5, 1.0, 0.75);
                    nav::record_kinematic_step(nav, VirtualJoystick::kPi * 0.5, 1.0, 0.75);
                    const double turn_dx = (side == OceanSide::Left) ? -220.0 : 220.0;
                    (void)stick.drag_camera(turn_dx, 0.0, 4, 0.015, false);
                    nav::record_cam_drag_yaw(nav, turn_dx);
                    side = (side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left;
                    ++res.turnarounds;
                    lost_streak = 0;
                    nav_recovery_stalls = 0;
                    nav_recovery_cooldown_until = -1e9;
                    nav_did_discrete_step = true;
                } else {
                    if (nav.active()) nav.publish_state("coastal_pickup", std::nullopt, {}, false);
                    if (stick.walk_forward(1.0)) {
                        commanded_walk = true;
                        walk_angle = -VirtualJoystick::kPi * 0.5;
                        walk_mag = 0.9;
                    }
                }
            }

            // 6. 卡死检测（有地图缓存时优先 A* 回岸与限频纠偏，路径为空再退回旧脱困）。
            if (!prev_frame.empty() && (now - last_motion_t) >= 0.40) {
                if (coastal_scene_motion(prev_frame.view(), fv, side) < 1.8) {
                    if (++stall_ticks >= 5) {
                        const int net_rc = handle_net_check(fv, /*throttled=*/false, /*require_visual_hint=*/false);
                        if (net_rc < 0) break;
                        if (net_rc > 0) continue;
                        const auto rec = recover_from_accidental_dialogue(
                            ctx, &stick, 12.0, /*relock_pitch_after=*/true, &fv);
                        if (rec.was_blocked) {
                            last_dlg_check_t = ctx.clock->now_s();
                            last_pitch_t = last_dlg_check_t;
                            stall_ticks = 0;
                            prev_frame = {};
                            nav_track.reset(last_dlg_check_t);
                            continue;
                        }
                        nav_track.flush_accessibility_pulse(
                            stick.is_multitouch(), commanded_walk, walk_angle, walk_mag);
                        commanded_walk = false;
                        if (nav.active() && !did_nav_recovery) {
                            did_nav_recovery = true;
                            if (run_shore_recovery(cap.value, /*stalled=*/true, lost_streak >= 6,
                                                   /*out_of_zone_only=*/false, /*reset_hard_stall_on_arrive=*/false)) {
                                stall_ticks = 0;
                                last_motion_t = now;
                                continue;
                            }
                        }
                        ++hard_stall_rounds;
                        if (hard_stall_rounds >= 2 && nav_opt.unstuck.enable_visit_unstuck) {
                            const auto ur = try_unstuck_recovery(
                                ctx, &stick, nav.active() ? &nav : nullptr, nav_opt.unstuck, unstuck_state);
                            if (ur.recovered && !ctx.should_stop()) {
                                (void)lock_top_down_pitch(ctx, stick);
                                last_pitch_t = ctx.clock->now_s();
                                stall_ticks = 0;
                                lost_streak = 0;
                                nav_recovery_stalls = 0;
                                hard_stall_rounds = 0;
                                prev_frame = {};
                                side = OceanSide::None;
                                nav_track.reset(last_pitch_t);
                                continue;
                            }
                        }
                        const double inland_angle = (side == OceanSide::Left) ? 0.0 : VirtualJoystick::kPi;
                        (void)stick.step_move(VirtualJoystick::kPi * 0.5, 1.0, 0.55);
                        nav::record_kinematic_step(nav, VirtualJoystick::kPi * 0.5, 1.0, 0.55);
                        (void)stick.step_move(inland_angle, 1.0, 1.1);
                        nav::record_kinematic_step(nav, inland_angle, 1.0, 1.1);
                        stall_ticks = 0;
                        nav_recovery_stalls = 0;
                        nav_did_discrete_step = true;
                        invalidate_all_motion_gates();
                        tick_had_turn_or_interact = true;
                    }
                } else {
                    stall_ticks = 0;
                    hard_stall_rounds = 0;
                }
                prev_frame = cap.value.clone();
                last_motion_t = now;
            } else if (prev_frame.empty()) {
                prev_frame = cap.value.clone();
                last_motion_t = now;
            }

            // 仅当本拍全程健康直行（无转向/无交互/未贴边/无警戒/无卡滞）时，才授权下一帧按 FrameMotionGate（<=3帧）复用。
            const bool not_near_edge =
                coast.steer_err_x_720.has_value() && std::abs(*coast.steer_err_x_720) <= 65.0 &&
                coast.ahead_water_ratio < 0.14 && coast.feet_water_ratio < 0.12 &&
                ocean.ocean_ratio >= 0.04 && !scene.on_tidal_flat;
            if (!tick_had_turn_or_interact && not_near_edge &&
                !out_of_zone && stall_ticks == 0 && lost_streak == 0 && !lobster_warn_guard.waiting &&
                now >= skip_pickup_until) {
                seg_cache.allow_next_reuse = true;
            } else {
                seg_cache.invalidate();
            }
            (void)reused_seg_this_tick;

            nav_track.update_after_tick(stick, nav_did_discrete_step, commanded_walk, walk_angle, walk_mag,
                                        std::move(cap.value), ctx.clock->now_s());
            // 定周期 0.22s 控频，使跳分割与 Tight-ROI 短路帧真正进入休眠而不反增截屏频率。
            detail::sleep_until_deadline(ctx.clock, iter_start_t + 0.22);
        }

        nav_track.flush_pending_motion(ctx.clock->now_s());
        stick.release_move();
        if (ctx.should_stop()) cycle_interrupted = true;
        if (!cycle_interrupted) {
            ++res.cycles_completed;
            detail::emit_ok(ctx, "完成第 " + std::to_string(res.cycles_completed) +
                                     (target_cycles > 0 ? ("/" + std::to_string(target_cycles)) : "") +
                                     " 轮赶海｜拾取 " + std::to_string(res.items_picked) +
                                     " / 钳子 " + std::to_string(res.tongs_caught) +
                                     " / 拦雪球 " + std::to_string(res.snowballs_blocked) +
                                     " / 避NPC " + std::to_string(res.pier_npc_avoided) +
                                     " / 避水 " + std::to_string(res.water_evades));
        }
        if (!res.ok || ctx.should_stop() || one_way) break;
        if (target_cycles > 0 && res.cycles_completed >= target_cycles) break;

        // 轮间等待（分段睡眠快速响应急停）。
        const double wait_s = cfg.interval_minutes * 60.0;
        if (wait_s > 1.0) {
            detail::emit_info(ctx, "等待下一轮刷新（" + std::to_string(static_cast<int>(std::lround(wait_s))) + "s）……");
        }
        (void)common::sleep_interruptible(ctx.clock, wait_s, [&ctx]() { return ctx.should_stop(); }, 1.0);
    }

    stick.release_all();
    const std::string stats = "轮次 " + std::to_string(res.cycles_completed) +
                              "，拾取 " + std::to_string(res.items_picked) +
                              "，钳子 " + std::to_string(res.tongs_caught) +
                              "，拦雪球 " + std::to_string(res.snowballs_blocked) +
                              "，避NPC " + std::to_string(res.pier_npc_avoided) +
                              "，避水 " + std::to_string(res.water_evades) +
                              "，掉头 " + std::to_string(res.turnarounds);
    if (!res.ok) {
        res.message += "｜" + stats;
    } else if (ctx.should_stop()) {
        res.ok = false;
        res.message = "海岸赶海已手动停止：" + stats;
    } else {
        res.message = "海岸赶海完成：" + stats;
    }
    return res;
}

} // namespace petit
