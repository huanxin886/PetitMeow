#include "explore_common.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "coastal_pickup_pd_adapter.hpp"
#include "petit/beach_vision.hpp"
#include "petit/clamp_settlement_tracker.hpp"
#include "petit/coastal_contour.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/common/vision/motion_observability.hpp"
#include "petit/explore/beach_capture_tracker.hpp"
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

// 统计前方走廊内木栈桥/码头掩膜像素占比，用于 P/PD 巡航提前向内陆轻偏绕开桥栏。
double compute_pier_ahead_ratio(const ImageView& pier_mask_small) noexcept {
    if (pier_mask_small.empty() || pier_mask_small.channels() != 1) return 0.0;
    const int w = pier_mask_small.width();
    const int h = pier_mask_small.height();
    const int x0 = std::clamp(w * 28 / 100, 0, w - 1);
    const int x1 = std::clamp(w * 72 / 100, x0 + 1, w);
    const int y0 = std::clamp(h * 18 / 100, 0, h - 1);
    const int y1 = std::clamp(h * 60 / 100, y0 + 1, h);
    int hits = 0;
    int total = 0;
    for (int y = y0; y < y1; ++y) {
        const std::uint8_t* row = pier_mask_small.row(y);
        for (int x = x0; x < x1; ++x) {
            if (row[x] != 0u) ++hits;
            ++total;
        }
    }
    return (total > 0) ? (static_cast<double>(hits) / static_cast<double>(total)) : 0.0;
}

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
    if (const auto* v = obj.find("auto_sprint"); v && v->is_bool()) {
        cfg.auto_sprint = v->as_bool();
    } else if (const auto* v2 = obj.find("enable_sprint"); v2 && v2->is_bool()) {
        cfg.auto_sprint = v2->as_bool();
    }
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
    services::ServiceContext sctx = detail::make_service_context(ctx);
    services::ToolService tool_svc{};
    perception::FramePerception tick_fp{};
    std::uint64_t frame_seq = 0;

    // 独立赶海场次指标守卫：全程仅发 harvest_session_*（kind="shore"），严禁与钓鱼 fish_session_* 串线。
    static std::atomic<std::uint64_t> s_shore_seq{0};
    const auto epoch_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::system_clock::now().time_since_epoch())
                              .count();
    const std::string shore_session_id =
        "shore_" + std::to_string(epoch_ms) + "_" +
        std::to_string(++s_shore_seq);
    const double run_start_s = ctx.clock->now_s();

    class ShoreSessionMetricGuard {
    public:
        ShoreSessionMetricGuard(TaskContext& c,
                                const CoastalPickupConfig& cf,
                                const CoastalPickupResult& r,
                                std::string sid,
                                double start_s)
            : ctx_(c), cfg_(cf), res_(r), session_id_(std::move(sid)), start_s_(start_s) {
            emit("harvest_session_start", "running");
        }
        ~ShoreSessionMetricGuard() { finish(); }

        void sync_progress() {
            if (finished_) return;
            emit("harvest_session_progress", "running");
        }

        void finish() {
            if (finished_) return;
            finished_ = true;
            const char* st = ctx_.should_stop() ? "stopped" : (res_.ok ? "completed" : "interrupted");
            emit("harvest_session_end", st);
        }

        const std::string& session_id() const noexcept { return session_id_; }

    private:
        void emit(std::string_view phase, const char* status) {
            HarvestToastOcr::HarvestSessionMetric m{};
            m.kind = "shore";
            m.session_id = session_id_;
            m.task = "coastal_pickup";
            m.nav_mode = cfg_.nav_mode;
            m.status = status;
            m.duration_s = ctx_.clock ? std::max(0.0, ctx_.clock->now_s() - start_s_) : 0.0;
            m.tongs_caught = res_.tongs_caught;
            m.items_picked = res_.items_picked;
            m.shells_picked = res_.shells_picked;
            m.corals_picked = res_.corals_picked;
            m.snowballs_blocked = res_.snowballs_blocked;
            m.shoals_swept = res_.shoals_swept;
            m.water_evades = res_.water_evades;
            m.pier_npc_avoided = res_.pier_npc_avoided;
            m.turnarounds = res_.turnarounds;
            m.cycles_completed = res_.cycles_completed;
            HarvestToastOcr::emit_harvest_session_metric(ctx_, phase, m);
        }

        TaskContext& ctx_;
        const CoastalPickupConfig& cfg_;
        const CoastalPickupResult& res_;
        std::string session_id_;
        double start_s_ = 0.0;
        bool finished_ = false;
    } shore_session_guard(ctx, cfg, res, shore_session_id, run_start_s);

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
                                 std::uint64_t& seq,
                                 const std::string& sid)
                : ctx(c), cfg(cf), res(r), sctx(sc), tool_svc(ts), tick_fp(fp), frame_seq(seq), shore_session_id(sid) {}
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
                                const auto picked_kind = classify_coastal_item(target_tag->text, cfg.block_snowball);
                                if (picked_kind == CoastalItemKind::Shell) {
                                    ++res.shells_picked;
                                    HarvestToastOcr::emit_shore_collectible_metric(
                                        ctx, "shell", target_tag->text, shore_session_id);
                                } else if (picked_kind == CoastalItemKind::Coral) {
                                    ++res.corals_picked;
                                    HarvestToastOcr::emit_shore_collectible_metric(
                                        ctx, "coral", target_tag->text, shore_session_id);
                                } else {
                                    HarvestToastOcr::observe_pickup_event(
                                        ctx, target_tag->text, "shore", shore_session_id);
                                }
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
            const std::string& shore_session_id;
        };
        PickupWhiteLineHooks hooks(ctx, cfg, res, sctx, tool_svc, tick_fp, frame_seq, shore_session_id);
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
    // 默认拾取内陆偏移甜点：若 nav.json 未自定义（仍为初始 135..140px）则收紧至 115px，
    // 兼顾干沙滩贝壳/珊瑚生成带与窄沙滩持续可见外海（消除 140px 边缘频繁丢海触发环扫）。
    pd_cfg.beach_inland_offset_px_720 =
        (std::abs(shoal_tuning.beach_inland_offset_px_720 - 135.0f) <= 6.0f)
            ? 115.0
            : static_cast<double>(shoal_tuning.beach_inland_offset_px_720);
    // 若调用方通过任务参数 beach_offset_px 显式覆写（偏离旧默认值 225.0），按当前车道生效便于热调参。
    if (std::abs(cfg.beach_offset_px_720 - 225.0) > 1e-6) {
        if (shell_coral_pickup_on) {
            pd_cfg.beach_inland_offset_px_720 = cfg.beach_offset_px_720;
        } else {
            pd_cfg.beach_seaward_offset_px_720 = cfg.beach_offset_px_720;
        }
    }
    // 放权给 PureYawEdgePDController 的连续 u_collide(aw_safe=0.18) 与 need_pivot(0.55) 丝滑过弯，
    // 仅在极端高前水 (>=0.66) 或脚下踩深海 (>=0.18 且前方 >=0.48) 连续 2 帧时触发硬拦截。
    pd_cfg.deep_sea_hard_evade_ratio = 0.66;
    pd_cfg.deep_sea_hard_evade_frames = 2;
    pd_cfg.deg_per_camera_px_720 =
        nav.active() ? nav.effective_deg_per_camera_px(ctx.mapper->frame_height()) : 0.24;
    explore::CoastalPickupPdAdapter pd_adapter(pd_cfg);
    explore::BeachTargetTracker target_tracker{};
    // PR #1787：单调幂等出钳结算追踪器，确保出钳后发生急停/断网重扫/切图不遗留悬空未确认记录。
    int clamp_attempt_seq = 0;
    ClampSettlementTracker clamp_tracker([&shore_session_guard]() {
        shore_session_guard.sync_progress();
    });

    // 启动自动装备赶海钳（ToolKind::Tongs）：若刚完成开局大地图校准先等待 0.45s 让界面淡出，
    // 避免角色此前手持斧头/钓竿/空手导致无法赶海或轮盘帧差为 0。
    bool tongs_equipped_ready = !cfg.enable_tongs;
    if (cfg.enable_tongs && !ctx.should_stop()) {
        if (nav.active() && nav.map_open_count() > 0) {
            ctx.clock->sleep_s(0.45);
        }
        if (!ctx.should_stop()) {
            if (auto init_cap = ctx.frames->capture(); init_cap.ok() && !init_cap.value.empty()) {
                tick_fp.reset_for_frame(init_cap.value.view(), ++frame_seq);
                services::GuardPolicy equip_policy = services::GuardPolicy::standard();
                equip_policy.release_joystick = [&stick]() { stick.release_move(TouchReleaseReason::Interact); };
                const auto sw = tool_svc.set_tool_equipped(
                    sctx, tick_fp, services::ToolKind::Tongs, /*want_equipped=*/true, equip_policy);
                tongs_equipped_ready = sw.ok() || sw.equipped_after;
                if (tongs_equipped_ready) {
                    detail::emit_info(ctx, "赶海启动已就绪赶海钳（" + sw.message + "）");
                } else {
                    detail::emit_warn(ctx, "赶海启动切赶海钳未完全确认（" + sw.message + "），仍保留黄标检测兜底");
                }
            }
        }
    }
    (void)lock_top_down_pitch(ctx, stick, /*swipes=*/5);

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
                               " 分钟，自动疾跑=" + std::string(cfg.auto_sprint ? "开" : "关") +
                               "，屏蔽雪球=" + std::string(cfg.block_snowball ? "开" : "关"));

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
            if (cfg.nav_mode == "map_patrol") {
                map_patrol_ring = nav.build_optimized_patrol_tour("coastal_pickup", 6, 32, !one_way);
            }
        }

        OceanSide side = OceanSide::None;
        double last_bg_ocr_t = -1e9, last_eat_check_t = -1e9, skip_pickup_until = -1e9, tpl_fp_cooldown_until = -1e9, last_tongs_t = -1e9, last_sal_t = -1e9, last_sal_log_t = -1e9;
        double last_chase_log_t = -1e9;
        double last_det_log_t = -1e9;
        bool ever_saw_coast_in_cycle = false;
        int lost_scan_steps = 0;
        int real_coast_streak = 0;
        explore::CoastalProgressWatchdog coast_watchdog{};
        coast_watchdog.reset(cycle_start);
        FrameThumb64x36 watchdog_anchor_thumb{};
        FrameThumb64x36 prev_watchdog_thumb{};
        double last_applied_cam_dx_720 = 0.0;
        double last_applied_walk_angle_rad = -VirtualJoystick::kPi * 0.5;
        double last_applied_walk_mag = 0.0;
        double sprint_suppress_until_t = -1e9;
        auto suppress_sprint = [&](double now_t, double cooldown_s) {
            sprint_suppress_until_t = std::max(sprint_suppress_until_t, now_t + cooldown_s);
            if (stick.is_sprint_held() || stick.sprinting_state()) {
                stick.release_sprint_hold(TouchReleaseReason::Interact, /*clear_sprinting=*/true);
            }
        };
        double shoal_sweep_start_t = -1e9;
        std::optional<std::size_t> shoal_wp_idx_cur;
        double shoal_wp_progress_t = -1e9;
        double shoal_wp_best_dist = 1e9;
        int shoal_wp_pivot_streak = 0;
        explore::ReturnShoreGoalLockState return_shore_lock{};
        // 单拍地图追踪 A* 短缓存（同格同目标 0.45s 内复用路径，避免 9Hz 重复搜索）。
        Point cached_astar_start{-1, -1};
        Point cached_astar_goal{-1, -1};
        bool cached_astar_allow_cliff = false;
        double cached_astar_t = -1e9;
        std::vector<nav::Waypoint> cached_astar_wps;
        double nav_stall_check_t = cycle_start;
        std::optional<nav::Vec2d> nav_stall_anchor_xy;
        int local_unstuck_streak = 0;
        double last_reef_log_t = -1e9;
        double last_motion_t = ctx.clock->now_s();
        int stall_ticks = 0, lost_streak = 0;
        int reprobe_fail_streak = nav.has_map_anchor() ? 0 : 1;
        double next_reprobe_allowed_t = cycle_start + (nav.has_map_anchor() ? 45.0 : 120.0);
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
        target_tracker.reset();

        auto apply_smooth_yaw = [&](double dx_720, bool need_pivot) -> double {
            if (std::abs(dx_720) < 3.5) return 0.0;
            if (need_pivot) {
                stick.release_move(TouchReleaseReason::SharpTurn);
            }
            if (stick.is_multitouch() && !need_pivot && std::abs(dx_720) <= 130.0) {
                CameraSlewConfig sc{};
                sc.max_yaw_rate_px720_s = 920.0;
                sc.max_yaw_accel_px720_s2 = 4600.0;
                const auto sr = stick.slew_camera(dx_720, 0.0, /*keep_contact_held=*/true, sc);
                if (sr.ok) {
                    nav_track.add_cam_dx(sr.applied_dx_720);
                    return sr.applied_dx_720;
                }
            }
            (void)stick.drag_camera(dx_720, 0.0, 3, 0.014, !need_pivot);
            nav_track.add_cam_dx(dx_720);
            return dx_720;
        };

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
            // 严格锚定不变量：未取得真实 M 图锚点（has_map_anchor()==false）或位姿不确定半径 >14 格时，
            // 严禁采信岛心默认假坐标执行 A* 寻路，避免未锚定时反向甩转把角色带进内陆雪林。
            if (!nav.has_map_anchor() || nav.pose().sigma_xy > 14.0) {
                return false;
            }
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
            if (const std::size_t expired_clamps = clamp_tracker.expire_pending(
                    now, ClampSettlementTracker::kDefaultConfirmTimeoutS, /*force_all=*/false, /*save=*/true);
                expired_clamps > 0u) {
                detail::emit_info(ctx, "赶海待确认出钳超时转未确认 +" + std::to_string(expired_clamps) +
                                           "（累计未确认 " + std::to_string(clamp_tracker.unconfirmed_count()) + "）");
            }
            // 每拍开头快照上拍运动量供 target_tracker 光流补偿，并强制清零本拍运动量，
            // 彻底根治跨拍陈旧 last_applied_cam_dx_720 重复喂给看门狗（自激 SpinInPlace）及误抑制疾跑！
            const double prev_tick_cam_dx_720 = last_applied_cam_dx_720;
            const double prev_tick_walk_angle_rad = last_applied_walk_angle_rad;
            const double prev_tick_walk_mag = last_applied_walk_mag;
            last_applied_cam_dx_720 = 0.0;
            last_applied_walk_mag = 0.0;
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
                clamp_tracker.expire_pending(ctx.clock->now_s(),
                                             ClampSettlementTracker::kDefaultConfirmTimeoutS,
                                             /*force_all=*/false,
                                             /*save=*/true);
                continue;
            }
            if ((now - last_dlg_check_t) >= 12.0 && !target_tracker.active_track().has_value()) {
                last_dlg_check_t = now;
                const auto rec = recover_from_accidental_dialogue(ctx, &stick, 12.0, /*relock_pitch_after=*/true, &fv);
                if (rec.was_blocked) {
                    last_pitch_t = ctx.clock->now_s();
                    clamp_tracker.expire_pending(last_pitch_t,
                                                 ClampSettlementTracker::kDefaultConfirmTimeoutS,
                                                 /*force_all=*/false,
                                                 /*save=*/true);
                    prev_frame = {};
                    seg_cache.invalidate();
                    nav_track.reset(last_pitch_t);
                    continue;
                }
            }
            if ((now - last_pitch_t) >= 35.0) {
                (void)stick.drag_camera(0.0, 110.0, 3, 0.012, /*resume_move=*/true);
                last_pitch_t = now;
                seg_cache.invalidate();
                tick_had_turn_or_interact = true;
            }
            if (now - last_hb_t >= 15.0) {
                last_hb_t = now;
                shore_session_guard.sync_progress();
                detail::emit_info(ctx, "巡海赶海中（第 " + std::to_string(cycle + 1) + " 轮 " +
                                           std::to_string(static_cast<int>(std::lround(now - cycle_start))) +
                                           "s）：拾取 " + std::to_string(res.items_picked) +
                                           " / 钳子 " + std::to_string(res.tongs_caught) +
                                           " / 拦雪球 " + std::to_string(res.snowballs_blocked) +
                                           " / 避NPC " + std::to_string(res.pier_npc_avoided) +
                                           " / 避水 " + std::to_string(res.water_evades));
            }

            if (cfg.auto_eat && ctx.food && !target_tracker.active_track().has_value() &&
                (now - last_eat_check_t) >= 2.5) {
                last_eat_check_t = now;
                if (is_pre_eat_hud_ready(ctx, fv, /*require_idle_hud=*/true)) {
                    const auto fst = ctx.food->inspect(fv, *ctx.mapper);
                    if (fst.hunger_zero || fst.low_stamina_toast) {
                        stick.release_move();
                        seg_cache.invalidate();
                        tick_had_turn_or_interact = true;
                        (void)run_safe_eat_guarded(ctx, AutoEatConfig{}, false);
                        nav_track.reset(ctx.clock->now_s());
                    }
                }
            }

            const CoastalSegmenterAI* seg_ai =
                ctx.coastal_ai ? ctx.coastal_ai->resolve_coastal_segmenter(ctx.resolver) : nullptr;
            // 5 类统一轻分割已内置深海/浅滩/沙滩/栈桥，无需懒加载闲置的 beach_seg_int8 模型。
            const BeachSegmenterAI* beach_seg_ai =
                (ctx.coastal_ai && !(seg_ai != nullptr && seg_ai->is_unified_5class()))
                    ? ctx.coastal_ai->resolve_beach_segmenter(ctx.resolver)
                    : nullptr;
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
                    // P1-5a Tight-ROI / 无滩区短路 + P1-5b Top-2 裁窗复核（追击期自动开启 rechase 降阈 0.38 稳锁惊逃小海鲜）。
                    BeachFilterOptions det_filter_opts{};
                    det_filter_opts.rechase = target_tracker.active_track().has_value();
                    beach_plan = evaluate_beachcombing_frame_throttled(
                        fv, scene, beach_det_ai, beach_crop_ai, ctx.mapper, det_filter_opts);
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
            if (side == OceanSide::None && nav.has_map_anchor()) {
                side = infer_ocean_side_from_nav(nav);
            }
            // 严禁在追击生物、浅滩扫滩（含视觉宽浅滩）期间弹出 25s 全屏大地图打断捕获；
            // 且若此前已重定位失败且本轮已在海岸顺行，严禁再做例行周期开图，仅在两轮 360° 环扫仍无海(>=10)或卡死停滞(>=5)时重试。
            const bool sweep_active_now = active_shoal_tracker.has_value() || visual_shoal_sweeping;
            const bool busy_harvesting =
                sweep_active_now || target_tracker.active_track().has_value() || scene.on_tidal_flat;
            const bool visual_cruise_suppress_reprobe =
                (reprobe_fail_streak >= 1 && ever_saw_coast_in_cycle && lost_scan_steps < 10 && stall_ticks < 5);
            const double routine_reprobe_s = (cfg.nav_mode == "hybrid_pd_map") ? 120.0 : 80.0;
            const bool reprobe_due =
                !busy_harvesting && !visual_cruise_suppress_reprobe &&
                ((now - last_map_calib_t) >= routine_reprobe_s ||
                 (nav.has_map_anchor() && nav.pose().sigma_xy >= 9.5 && (now - last_map_calib_t) >= 65.0));
            if (nav.active() && !did_nav_recovery && cfg.patrol_minutes >= 0.30 &&
                now >= next_reprobe_allowed_t && reprobe_due) {
                last_map_calib_t = now;
                nav_track.flush_pending_motion(now);
                stick.release_camera(TouchReleaseReason::Interact);
                const int maps_before = nav.map_open_count();
                const bool anchored = nav.maybe_reprobe(ctx, /*stalled=*/false, /*target_missing=*/false);
                if (nav.map_open_count() > maps_before && !ctx.should_stop()) {
                    (void)lock_top_down_pitch(ctx, stick, /*swipes=*/5);
                    last_pitch_t = ctx.clock->now_s();
                }
                if (anchored && !ctx.should_stop()) {
                    reprobe_fail_streak = 0;
                    next_reprobe_allowed_t = ctx.clock->now_s() + 30.0;
                    const nav::Pose2D ap = nav.pose();
                    const bool in_shoal_now = shoal_extraction.is_true_shoal(
                        static_cast<int>(std::floor(ap.x)), static_cast<int>(std::floor(ap.y)));
                    if (const auto sh = nav.find_nearest_shore_tile(
                            static_cast<float>(ap.x), static_cast<float>(ap.y), "coastal_pickup");
                        sh.has_value()) {
                        const double sh_dist = std::hypot(sh->center_x() - ap.x, sh->center_y() - ap.y);
                        // 身处宽大真浅滩内部时距外海/干岸线合法 >3.5 格，绝不触发旧归岸拉回！
                        // 已刚完成锚定时直接交由下方 map 沿海牵引平滑回岸，不再在同拍套娃发起第二次 REPROBE。
                        if (sh_dist > 5.5 && !in_shoal_now && !active_shoal_tracker.has_value()) {
                            detail::emit_info(
                                ctx, "缓存地图校准赶海：偏离缓存海岸 " +
                                         std::to_string(static_cast<int>(std::lround(sh_dist))) +
                                         " 格，交由沿海地图牵引平滑回岸");
                        } else {
                            detail::emit_info(
                                ctx, "缓存地图完成赶海位姿校准：坐标=(" +
                                         std::to_string(static_cast<int>(std::lround(ap.x))) + "," +
                                         std::to_string(static_cast<int>(std::lround(ap.y))) + ")，距海岸 " +
                                         std::to_string(static_cast<int>(std::lround(sh_dist))) + " 格");
                        }
                    }
                } else {
                    // 重定位失败指数退避（60s -> 180s -> 300s），严禁反复弹出全屏地图空转！
                    ++reprobe_fail_streak;
                    const double backoff_s = (reprobe_fail_streak == 1) ? 60.0
                                           : (reprobe_fail_streak == 2) ? 180.0
                                                                        : 300.0;
                    next_reprobe_allowed_t = ctx.clock->now_s() + backoff_s;
                    detail::emit_info(
                        ctx, "缓存地图本次重定位未锚定，退避 " +
                                 std::to_string(static_cast<int>(backoff_s)) +
                                 "s 并保持视觉 P/PD + 视觉扫滩运行");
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
            const double pier_ahead_ratio = compute_pier_ahead_ratio(scene.pier_mask_small.view());

            // 严格锚定不变量：仅当 NavSession 已获得真实 M 图锚点且不确定半径 <= 14.0 格时采信地图位姿；
            // 既杜绝未锚定的岛中央假坐标乱带路，又防止在 20+ 格超大真浅滩扫滩中途因 sigma 正常漂移超过 4.5 格而中断扫滩！
            const bool map_pose_anchored = nav.has_map_anchor() && nav.pose().sigma_xy <= 14.0;
            bool map_in_true_shoal = false;
            bool map_in_safe_wade = true;
            nav::Vec2d cur_pose_xy{};
            if (map_pose_anchored && nav.terrain_zones() != nullptr) {
                const nav::Pose2D np = nav.pose();
                cur_pose_xy = nav::Vec2d{np.x, np.y};
                const int pgx = static_cast<int>(std::floor(np.x));
                const int pgy = static_cast<int>(std::floor(np.y));
                map_in_true_shoal = shoal_extraction.is_true_shoal(pgx, pgy);
                const bool visually_facing_deep =
                    (deep_coast.ahead_water_ratio >= 0.32 || deep_coast.feet_water_ratio >= 0.14);
                if (nav.terrain_zones()->is_deep_sea_ext(pgx, pgy)) {
                    // 地图判落入外海深水时：必须同时具备视觉面向深海或大面积深海视野，防止 1-2 格位姿漂移在干沙滩零深海时误避水！
                    if (visually_facing_deep || deep_coast.ocean_ratio >= 0.35) {
                        map_in_safe_wade = false;
                    }
                } else if (map_in_true_shoal && !shoal_extraction.is_safe_wade(pgx, pgy)) {
                    // 仅处于真浅滩外侧 2 格内缩边缘带且视觉确已面向深海时才硬拦截，避免角色已面朝岸内回走时被反甩。
                    if (visually_facing_deep) {
                        map_in_safe_wade = false;
                    }
                }
                // 零开图几何锁真航向：当 flat_max_zoom 导致 yaw_known==false 但角色处于海岸且海面侧明确时，
                // 直接用地图外海方向 ± 90° 校准真实镜头朝向，彻底根治 180° 倒跑进内陆雪林！
                if (!np.yaw_known && side != OceanSide::None &&
                    (deep_coast.ocean_ratio >= 0.14 || ocean.ocean_ratio >= 0.18)) {
                    if (const auto cam_yaw = explore::infer_camera_yaw_from_coast_side(
                            *nav.terrain_zones(), cur_pose_xy, side);
                        cam_yaw.has_value()) {
                        nav.pose_estimator_mut().reset(
                            cur_pose_xy.x, cur_pose_xy.y, *cam_yaw,
                            std::max(0.25, np.sigma_xy), 10.0,
                            /*yaw_known=*/true, /*has_anchor=*/true);
                        detail::emit_info(
                            ctx, "零开图几何校准镜头真航向=" +
                                     std::to_string(static_cast<int>(std::lround(*cam_yaw))) +
                                     "°（海在" + (side == OceanSide::Left ? "左" : "右") + "侧）");
                    }
                }
            }
            const bool in_shallow_wade = (map_in_true_shoal || scene.on_tidal_flat);

            // 1. 浅滩涉水解禁 + 纯深海硬拦截（常规弯道交由 PureYawEdgePDController 连续 u_collide 丝滑过弯，
            //    仅地图越出 S_safe、脚下实踩深海 >=0.16 或纯深海前水 >=0.66 连续 2 帧才硬转出）。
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
            safety_probe.pier_ahead_ratio = pier_ahead_ratio;
            safety_probe.has_map_pose = map_pose_anchored;
            safety_probe.map_pose_xy = cur_pose_xy;
            safety_probe.map_pose_yaw_deg = map_pose_anchored ? nav.pose().yaw_deg : 0.0;
            safety_probe.map_pose_yaw_known = map_pose_anchored && nav.pose().yaw_known;
            safety_probe.map_in_true_shoal = map_in_true_shoal;
            safety_probe.map_in_safe_wade = map_in_safe_wade;
            safety_probe.coastal_grid = (map_pose_anchored && !coastal_grid.empty()) ? &coastal_grid : nullptr;
            safety_probe.terrain_zones = map_pose_anchored ? nav.terrain_zones() : nullptr;

            // 统一以 pd_adapter.would_trigger_deep_sea_hazard 为单一事实源，消除调用侧与适配器 streak 阈值错位。
            const bool deep_sea_triggered = pd_adapter.would_trigger_deep_sea_hazard(safety_probe);
            if (deep_sea_triggered) {
                (void)pd_adapter.step(safety_probe);
                suppress_sprint(now, 1.4);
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
                // 温和斜前转出（~23° + 45° 斜前步进），确保角色顺着海岸线滑回沙滩而非被 130° 直接甩进内陆雪地/护城河！
                const double away_dx = (side == OceanSide::Left) ? 105.0 : -105.0;
                (void)stick.drag_camera(away_dx, 0.0, 3, 0.014, true);
                nav::record_cam_drag_yaw(nav, away_dx);
                last_applied_cam_dx_720 = away_dx;
                const double inland_angle =
                    (side == OceanSide::Left) ? (-VirtualJoystick::kPi * 0.25) : (-VirtualJoystick::kPi * 0.75);
                (void)stick.step_move(inland_angle, 0.9, 0.25, /*release_after=*/false);
                nav::record_kinematic_step(nav, inland_angle, 0.9, 0.25);
                prev_frame = {};
                nav_track.update_after_tick(stick, /*nav_did_discrete_step=*/true, /*commanded_walk=*/false,
                                            inland_angle, 0.9, std::move(cap.value), ctx.clock->now_s(), false);
                ctx.clock->sleep_s(0.10);
                continue;
            }

            // 1.5 地图缓存区域约束：越界时跳过禁区采集趋近，优先 A* 回归最近允许岸边格。
            bool out_of_zone = false;
            if (map_pose_anchored) {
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
                suppress_sprint(now, 1.2);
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

            // 2. 钳子赶海黄标检测（委托 L2 ToolService；冷却 0.75s，长按主动作钮 0.42s 后做视觉/OCR 真实确认）。
            if (!out_of_zone && cfg.enable_tongs && ctx.vision && ctx.vision->yellow_catch.has_tongs_template() &&
                (now - last_tongs_t) >= 0.75) {
                if (auto th = tool_svc.detect_yellow_catch(sctx, tick_fp, services::ToolKind::Tongs);
                    th.has_value()) {
                    pd_adapter.force_state(explore::CoastalPickupState::CaptureInteract, now);
                    target_tracker.notify_strike_executed(now);
                    suppress_sprint(now, 1.2);
                    invalidate_all_motion_gates();
                    stick.release_move(TouchReleaseReason::Interact);
                    stick.release_camera(TouchReleaseReason::Interact);
                    const auto outcome = explore::execute_yellow_catch_hold(
                        ctx, tool_svc, sctx, frame_seq, /*is_bug=*/false, th->center,
                        "赶海钳", shore_session_id, res.tongs_caught, last_tongs_t,
                        /*warn_on_unconfirmed=*/true, fv);
                    if (outcome.confirmed) {
                        if (outcome.observation.has_value()) {
                            if (outcome.observation->matched && !outcome.observation->canonical_name.empty()) {
                                res.harvest_counts[outcome.observation->canonical_name] += 1;
                            }
                            if (outcome.observation->is_radiant) ++res.radiant_catches;
                            if (outcome.observation->is_new) ++res.new_catches;
                        }
                        shore_session_guard.sync_progress();
                    }
                    if (nav.active() && outcome.confirmed) {
                        nav.notify_event_completed();
                        if (active_shoal_tracker.has_value() && map_pose_anchored) {
                            const nav::Pose2D cp = nav.pose();
                            active_shoal_tracker->mark_visited(nav::Vec2d{cp.x, cp.y});
                        }
                        nav_track.reset(ctx.clock->now_s());
                    }
                    last_tongs_t = ctx.clock->now_s();
                    last_applied_cam_dx_720 = 0.0;
                    last_applied_walk_mag = 0.0;
                    continue;
                }
            }

            // 2.4 节流记录 15 类赶海检测目标（供实测诊断与类别分布统计，每 2.0s 最多一条）。
            if (beach_plan.used_onnx_detector && !beach_plan.targets.empty() && (now - last_det_log_t) >= 2.0) {
                last_det_log_t = now;
                const auto& top_det = beach_plan.targets.front();
                const int cx720 = static_cast<int>(std::lround(top_det.cx() * (1280.0 / std::max(1, fv.width()))));
                const int cy720 = static_cast<int>(std::lround(top_det.cy() * (720.0 / std::max(1, fv.height()))));
                detail::emit_info(
                    ctx, std::string("发现 15 类赶海目标 ") + beach_class_to_string(top_det.class_id) +
                             " conf=" + std::to_string(static_cast<int>(std::lround(top_det.confidence * 100.0f))) +
                             "% pos=(" + std::to_string(cx720) + "," + std::to_string(cy720) + ") count=" +
                             std::to_string(beach_plan.targets.size()));
            }

            // 2.5 15 类海洋生物多帧速度跟踪、360° 截击追捕与预判出钳（全模式/扫滩内全生效）：
            // - 严格跳过 {6,9} 警戒框与纯深海越界目标，纯 P/PD 禁捡贝壳时跳过 class 4；
            // - 预测生物进入赶海钳前方打击椭圆时提前出钳并用弹窗/收获 OCR 或目标消失真实复核，绝不虚报命中！
            std::optional<explore::BeachChaseCommand> deferred_shell_chase;
            if (!out_of_zone && beach_plan.used_onnx_detector && !has_near_warning && now >= skip_pickup_until) {
                const explore::BeachChaseCommand chase = target_tracker.update(
                    now, tick_dt_s, fv.width(), fv.height(), beach_plan.targets, deep_coast, side,
                    in_shallow_wade, shell_coral_pickup_on, cfg.enable_tongs, tongs_equipped_ready,
                    prev_tick_cam_dx_720, prev_tick_walk_angle_rad, prev_tick_walk_mag, pure_deep_mask);
                if (chase.should_predictive_strike) {
                    pd_adapter.force_state(explore::CoastalPickupState::CaptureInteract, now);
                    target_tracker.notify_strike_executed(now);
                    suppress_sprint(now, 1.2);
                    invalidate_all_motion_gates();
                    stick.release_move(TouchReleaseReason::Interact);
                    stick.release_camera(TouchReleaseReason::Interact);
                    const Point act_pt = ctx.mapper->point("cast_button");
                    // 实测小海鲜 280ms 略短易漏反馈，统一拉齐至 360ms（龙虾/海胆 420ms）贴合赶海钳真实长按蓄力窗。
                    const double strike_hold_s = is_beach_fleeing_small(chase.class_id) ? 0.36 : 0.42;
                    detail::emit_info(
                        ctx, std::string("预判出钳 ") + beach_class_to_string(chase.class_id) +
                                 " hold=" + std::to_string(static_cast<int>(std::lround(strike_hold_s * 1000.0))) +
                                 "ms pred=(" + std::to_string(static_cast<int>(std::lround(chase.strike_x_720))) + "," +
                                 std::to_string(static_cast<int>(std::lround(chase.strike_y_720))) + ") v=(" +
                                 std::to_string(static_cast<int>(std::lround(chase.vx_720_s))) + "," +
                                 std::to_string(static_cast<int>(std::lround(chase.vy_720_s))) + ")");
                    Image strike_pre_toast_crop;
                    const double strike_pre_toast_score =
                        ctx.mapper ? HarvestToastOcr::score_left_toast_visual(fv, *ctx.mapper, 411.0) : 0.0;
                    if (strike_pre_toast_score > 0.0 && ctx.mapper) {
                        const Rect droi = HarvestToastOcr::toast_diff_roi(*ctx.mapper)
                                              .clamped(fv.width(), fv.height());
                        if (!droi.empty()) {
                            strike_pre_toast_crop = cap.value.crop(droi);
                        }
                    }
                    const bool hold_ok = detail::hold_click_action(ctx, act_pt, strike_hold_s);
                    const int strike_clamp_no = hold_ok ? (++clamp_attempt_seq) : 0;
                    // PR #1787：在任何 stop/rescan 守卫前单调幂等登记已发出的出钳，防止中断后记录悬空丢失。
                    const bool strike_registered =
                        hold_ok && clamp_tracker.register_clamp(
                                       strike_clamp_no, ctx.clock->now_s(), static_cast<int>(chase.class_id));
                    if (strike_registered) {
                        shore_session_guard.sync_progress();
                    }
                    bool strike_confirmed = false;
                    CatchCardSettleResult strike_settled{};
                    if (hold_ok && !ctx.should_stop()) {
                        ctx.clock->sleep_s(0.18);
                        if (!ctx.should_stop()) {
                            Image post_init;
                            if (auto post_cap = ctx.frames->capture(); post_cap.ok() && !post_cap.value.empty()) {
                                post_init = std::move(post_cap.value);
                                if (explore::has_yellow_catch_feedback_ocr(ctx, post_init.view())) {
                                    strike_confirmed = true;
                                }
                            }
                            CatchCardSettleOptions sopts{};
                            sopts.kind_hint = "shore";
                            sopts.session_id = shore_session_id;
                            sopts.max_wait_s = 1.25;
                            sopts.poll_interval_s = 0.15;
                            sopts.pre_toast_crop = strike_pre_toast_crop.view();
                            sopts.pre_toast_score = strike_pre_toast_score;
                            strike_settled = HarvestToastOcr::settle_catch_event(ctx, post_init.view(), sopts);
                            if (strike_settled.feedback_detected ||
                                (strike_settled.observation.has_value() && strike_settled.observation->matched)) {
                                strike_confirmed = true;
                            }
                        }
                    }
                    if (strike_confirmed) {
                        if (strike_registered) {
                            clamp_tracker.confirm_clamp(strike_clamp_no);
                        }
                        ++res.tongs_caught;
                        if (strike_settled.observation.has_value()) {
                            if (strike_settled.observation->matched &&
                                !strike_settled.observation->canonical_name.empty()) {
                                res.harvest_counts[strike_settled.observation->canonical_name] += 1;
                            }
                            if (strike_settled.observation->is_radiant) ++res.radiant_catches;
                            if (strike_settled.observation->is_new) ++res.new_catches;
                        }
                        shore_session_guard.sync_progress();
                        if (nav.active()) {
                            nav.notify_event_completed();
                            if (active_shoal_tracker.has_value() && map_pose_anchored) {
                                const nav::Pose2D cp = nav.pose();
                                active_shoal_tracker->mark_visited(nav::Vec2d{cp.x, cp.y});
                            }
                            nav_track.reset(ctx.clock->now_s());
                        }
                        const bool has_card_name =
                            strike_settled.observation.has_value() &&
                            (strike_settled.observation->matched || !strike_settled.observation->raw_text.empty());
                        const std::string card_disp =
                            has_card_name
                                ? ("：" + HarvestToastOcr::format_catch_display_name(strike_settled.observation))
                                : std::string{};
                        detail::emit_ok(ctx, "预判赶海钳长按捕获 +1" + card_disp + "（" +
                                                 std::string(beach_class_to_string(chase.class_id)) +
                                                 "，累计 " + std::to_string(res.tongs_caught) + "）");
                    } else if (strike_registered) {
                        if (ctx.should_stop()) {
                            // 急停中断保留待确认记录，交由退出收尾以 save=false 统一计入未确认而不覆写终态。
                            detail::emit_info(ctx, "预判出钳后检测到停止信号，第 " + std::to_string(strike_clamp_no) +
                                                       " 钳将在退出收尾归入未确认");
                        } else {
                            detail::emit_info(ctx, "预判出钳后未检测到捕获反馈（" +
                                                       std::string(beach_class_to_string(chase.class_id)) +
                                                       "），继续追捕/巡航");
                        }
                    } else if (!ctx.should_stop()) {
                        detail::emit_info(ctx, "预判出钳后未检测到捕获反馈（" +
                                                   std::string(beach_class_to_string(chase.class_id)) +
                                                   "），继续追捕/巡航");
                    }
                    last_tongs_t = ctx.clock->now_s();
                    last_applied_cam_dx_720 = 0.0;
                    last_applied_walk_mag = 0.0;
                    continue;
                }
                if (chase.active) {
                    // 若当前锁定贝壳且已进入 145px 拾取圈，暂不提前 continue，先放行下方第 3 节拾取 OCR/交互以完成拾取！
                    if (chase.is_shell_ground_pickup && shell_coral_pickup_on && chase.dist_px_720 <= 145.0) {
                        deferred_shell_chase = chase;
                    } else {
                        pd_adapter.force_state(explore::CoastalPickupState::CaptureInteract, now);
                        invalidate_all_motion_gates();
                        tick_had_turn_or_interact = true;
                        const bool chase_want_sprint = explore::should_sprint_during_beach_chase(
                            chase, cfg.auto_sprint, stick.is_multitouch(),
                            deep_coast.ahead_water_ratio, deep_coast.feet_water_ratio,
                            pier_ahead_ratio, has_near_warning, out_of_zone);
                        if (!chase_want_sprint) {
                            suppress_sprint(now, 0.8);
                        }
                        if (now - last_chase_log_t >= 2.0) {
                            last_chase_log_t = now;
                            detail::emit_info(
                                ctx, std::string("预判追击 ") + beach_class_to_string(chase.class_id) +
                                         " dist=" + std::to_string(static_cast<int>(std::lround(chase.dist_px_720))) +
                                         "px" + (chase_want_sprint ? "[疾跑贴近]" : "") +
                                         " v=(" + std::to_string(static_cast<int>(std::lround(chase.vx_720_s))) + "," +
                                         std::to_string(static_cast<int>(std::lround(chase.vy_720_s))) + ") lead=(" +
                                         std::to_string(static_cast<int>(std::lround(chase.lead_x_720))) + "," +
                                         std::to_string(static_cast<int>(std::lround(chase.lead_y_720))) + ")");
                        }
                        last_applied_cam_dx_720 = apply_smooth_yaw(chase.yaw_dx_px_720, /*need_pivot=*/false);
                        if (stick.push(chase.walk_angle_rad, chase.walk_mag)) {
                            commanded_walk = true;
                            walk_angle = chase.walk_angle_rad;
                            walk_mag = chase.walk_mag;
                        }
                        if (chase_want_sprint && commanded_walk) {
                            const bool vis_sp = detect_is_sprinting(fv, *ctx.mapper);
                            SprintHoldConfig sp_cfg{};
                            sp_cfg.mode = SprintControlMode::VisualTap;
                            sp_cfg.full_hold_settle_s = 0.08;
                            sp_cfg.tap_debounce_s = 1.5;
                            sp_cfg.tap_hold_s = 0.055;
                            sp_cfg.max_dark_taps_per_gen = 2;
                            sp_cfg.resume_move_on_tap = true;
                            (void)stick.maintain_sprint_hold(true, vis_sp, sp_cfg);
                        }
                        last_applied_walk_angle_rad = walk_angle;
                        last_applied_walk_mag = commanded_walk ? walk_mag : 0.0;
                        prev_frame = cap.value.clone();
                        last_motion_t = now;
                        nav_track.update_after_tick(stick, false, commanded_walk, walk_angle, walk_mag,
                                                    std::move(cap.value), ctx.clock->now_s(),
                                                    stick.sprinting_state());
                        detail::sleep_until_deadline(ctx.clock, iter_start_t + 0.08);
                        continue;
                    }
                }
            } else {
                target_tracker.reset();
            }

            // 3. 地上拾取检测（模板命中带 2.5s 误报退避防云影/岩壁每拍双 OCR；贴近 ONNX 锁定贝壳时 0.75s 快查；
            //    常规干沙滩按 4.2s 单 ROI 轻巡检，且 pickup_prompt 为空时绝不盲跑第二路 item_tag OCR）。
            const bool close_shell_chase = deferred_shell_chase.has_value();
            const bool has_pickup_tpl = (ctx.vision && ctx.vision->pickup.has_template());
            const bool tpl_hit = (has_pickup_tpl && now >= skip_pickup_until && now >= tpl_fp_cooldown_until &&
                                  ctx.vision->pickup.detect(fv, *ctx.mapper).has_value());
            const bool fallback_bg_ocr_due =
                shell_coral_pickup_on && now >= skip_pickup_until &&
                ((close_shell_chase && (now - last_bg_ocr_t) >= 0.75) ||
                 (!in_shallow_wade && !active_shoal_tracker.has_value() && !visual_shoal_sweeping &&
                  !target_tracker.active_track().has_value() && ocean.ocean_ratio >= 0.04 &&
                  (now - last_bg_ocr_t) >= 4.20));
            if (tpl_hit || fallback_bg_ocr_due) {
                last_bg_ocr_t = now;
                auto all_tags = detail::ocr_roi(ctx, fv, ctx.mapper->roi("pickup_prompt"));
                bool saw_pier_npc = false;
                bool saw_snowball = false;
                std::optional<OcrHit> target_tag;
                auto scan_hits = [&](const std::vector<OcrHit>& hits) {
                    for (const auto& h : hits) {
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
                };
                scan_hits(all_tags);
                // 仅在 pickup_prompt 已有文字或已贴近 ONNX 锁定贝壳时补查 item_tag；pickup_prompt 为空时绝不因 tpl_hit 误报连跑两路 PPOCR。
                if (!saw_pier_npc && !target_tag.has_value() && (!all_tags.empty() || close_shell_chase)) {
                    const auto item_hits = detail::ocr_roi(ctx, fv, ctx.mapper->roi("item_tag"));
                    scan_hits(item_hits);
                }
                if (tpl_hit && !saw_pier_npc && !saw_snowball && !target_tag.has_value()) {
                    tpl_fp_cooldown_until = now + 4.0;
                }

                if (saw_pier_npc) {
                    // 码头 NPC 硬避让：后退 0.9s + 向内陆绕离 1.4s，绝不按交互键误出海。
                    pd_adapter.force_state(explore::CoastalPickupState::CaptureInteract, now);
                    suppress_sprint(now, 1.5);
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
                    suppress_sprint(now, 1.2);
                    invalidate_all_motion_gates();
                    const double s = std::max(0.25, ctx.mapper->scale());
                    const double dist_px = std::hypot(target_tag->box.center().x - fv.width() * 0.5,
                                                      target_tag->box.center().y - fv.height() * 0.58) / s;
                    if (tpl_hit || dist_px <= 150.0) {
                        stick.release_move();
                        ctx.clock->sleep_s(0.10);
                        (void)stick.tap_slot("interact_button", 0.05, false);
                        ++res.items_picked;
                        const auto picked_kind = classify_coastal_item(target_tag->text, cfg.block_snowball);
                        if (picked_kind == CoastalItemKind::Shell) {
                            ++res.shells_picked;
                        } else if (picked_kind == CoastalItemKind::Coral) {
                            ++res.corals_picked;
                        }
                        if (nav.active()) nav.notify_event_completed();
                        detail::emit_ok(ctx, "拾取：" + target_tag->text + "（累计 " +
                                                 std::to_string(res.items_picked) + "）");
                        ctx.clock->sleep_s(0.38);
                        if (!ctx.should_stop()) {
                            if (picked_kind == CoastalItemKind::Shell) {
                                HarvestToastOcr::emit_shore_collectible_metric(
                                    ctx, "shell", target_tag->text, shore_session_id);
                            } else if (picked_kind == CoastalItemKind::Coral) {
                                HarvestToastOcr::emit_shore_collectible_metric(
                                    ctx, "coral", target_tag->text, shore_session_id);
                            } else {
                                static thread_local HarvestToastOcr s_pickup_harvest_ocr;
                                (void)s_pickup_harvest_ocr.observe_pickup_result_lazy(
                                    ctx, target_tag->text, "shore", shore_session_id);
                            }
                            shore_session_guard.sync_progress();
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
                            std::move(cap.value), ctx.clock->now_s(), stick.sprinting_state());
                    }
                    detail::sleep_until_deadline(ctx.clock, iter_start_t + 0.22);
                    continue;
                }
            }

            // 3.5 若贴近 ONNX 锁定贝壳后本拍尚未弹拾取提示，继续平滑走近贝壳。
            if (deferred_shell_chase.has_value()) {
                const auto& sc = *deferred_shell_chase;
                pd_adapter.force_state(explore::CoastalPickupState::CaptureInteract, now);
                suppress_sprint(now, 0.8);
                invalidate_all_motion_gates();
                tick_had_turn_or_interact = true;
                last_applied_cam_dx_720 = apply_smooth_yaw(sc.yaw_dx_px_720, /*need_pivot=*/false);
                if (stick.push(sc.walk_angle_rad, sc.walk_mag)) {
                    commanded_walk = true;
                    walk_angle = sc.walk_angle_rad;
                    walk_mag = sc.walk_mag;
                }
                last_applied_walk_angle_rad = walk_angle;
                last_applied_walk_mag = commanded_walk ? walk_mag : 0.0;
                prev_frame = cap.value.clone();
                last_motion_t = now;
                nav_track.update_after_tick(stick, false, commanded_walk, walk_angle, walk_mag,
                                            std::move(cap.value), ctx.clock->now_s(),
                                            stick.sprinting_state());
                detail::sleep_until_deadline(ctx.clock, iter_start_t + 0.10);
                continue;
            }

            // 4. 自动跳跃提示。
            if (JumpPromptDetector::is_visible(fv, *ctx.mapper)) {
                seg_cache.invalidate();
                tick_had_turn_or_interact = true;
                (void)stick.tap_slot("jump_button", 0.04);
            }

            // 5. 五态互斥导航闭环：真浅滩 PCA 往返扫滩 / 草地地图对准回岸 / 海钓 P/PD 沙滩车道巡航。
            bool want_shoal_sweep = false;
            if (map_pose_anchored && !shoal_regions.empty() && !coastal_grid.empty()) {
                const nav::Pose2D np = nav.pose();
                const nav::Vec2d cur_xy{np.x, np.y};
                if (active_shoal_tracker.has_value()) {
                    if (last_shoal_pose_xy.has_value()) {
                        active_shoal_tracker->mark_segment_visited(*last_shoal_pose_xy, cur_xy);
                    } else {
                        active_shoal_tracker->mark_visited(cur_xy);
                    }
                    last_shoal_pose_xy = cur_xy;
                    const bool shoal_timed_out =
                        (shoal_sweep_start_t > -1e8) && ((now - shoal_sweep_start_t) >= 26.0);
                    const bool shoal_done_cov = active_shoal_tracker->is_complete(0.76);
                    const bool shoal_no_more_wp =
                        !active_shoal_tracker->select_next_waypoint_index(cur_xy).has_value();
                    if (shoal_done_cov || shoal_no_more_wp || shoal_timed_out) {
                        const int cov_pct = static_cast<int>(std::lround(active_shoal_tracker->coverage_ratio() * 100.0));
                        detail::emit_ok(ctx, "完成真浅滩 #" + std::to_string(active_shoal_id) +
                                                 " 单遍扫滩（覆盖率 " + std::to_string(cov_pct) + "%" +
                                                 (shoal_timed_out ? "，单滩限时收尾" : "") + "）");
                        ++res.shoals_swept;
                        shore_session_guard.sync_progress();
                        swept_shoal_ids.insert(active_shoal_id);
                        active_shoal_tracker.reset();
                        active_shoal_id = 0;
                        last_shoal_pose_xy.reset();
                        shoal_sweep_start_t = -1e9;
                        shoal_wp_idx_cur.reset();
                        shoal_wp_pivot_streak = 0;
                    }
                }
                if (!active_shoal_tracker.has_value()) {
                    // 遇滩即扫：不论是否开启启动自动生成混合路线，到达任意未扫真浅滩 3.2 格内均切入单遍弓字形扫滩。
                    if (const auto near_idx = find_nearby_unswept_shoal_index(
                            shoal_regions, swept_shoal_ids, cur_xy, 3.2);
                        near_idx.has_value()) {
                        const auto& reg = shoal_regions[*near_idx];
                        explore::ShoalSweepPlanConfig sw_cfg{};
                        sw_cfg.lane_spacing_cells = std::max(3.5, static_cast<double>(shoal_tuning.shoal_sweep_lane_spacing_cells));
                        sw_cfg.waypoint_step_cells = 4.2;
                        sw_cfg.vis_radius_cells = 4.6;
                        sw_cfg.target_coverage_ratio = 0.85;
                        sw_cfg.max_detour_waypoints = 2;
                        auto sw_plan = explore::plan_shoal_serpentine_sweep(
                            reg, shoal_extraction, sw_cfg, cur_xy, &coastal_grid);
                        if (!sw_plan.empty()) {
                            active_shoal_id = reg.id;
                            const int lanes = sw_plan.lane_count;
                            active_shoal_tracker.emplace(std::move(sw_plan), /*vis_radius_cells=*/4.6);
                            active_shoal_tracker->mark_visited(cur_xy);
                            last_shoal_pose_xy = cur_xy;
                            shoal_sweep_start_t = now;
                            shoal_wp_idx_cur.reset();
                            shoal_wp_progress_t = now;
                            shoal_wp_best_dist = 1e9;
                            shoal_wp_pivot_streak = 0;
                            detail::emit_info(
                                ctx, "进入真浅滩 #" + std::to_string(active_shoal_id) +
                                         "，切入 PCA 弓字形单遍扫滩（共 " + std::to_string(lanes) + " 趟）");
                        } else {
                            swept_shoal_ids.insert(reg.id);
                        }
                    }
                }
                want_shoal_sweep = active_shoal_tracker.has_value();
            } else {
                // 纯视觉模式（coastal_visual 或未锚定降级）：识别真宽浅滩连续 2 帧后触发单遍往返 2 趟扫滩（限时 11s）。
                if (!visual_shoal_sweeping && now >= visual_shoal_cooldown_until_t) {
                    if (scene.on_tidal_flat && scene.tidal_ratio >= 0.25 && scene.raw_deep_ocean_ratio < 0.38) {
                        if (++visual_shoal_streak >= 2) {
                            visual_shoal_sweeping = true;
                            visual_shoal_legs = 0;
                            visual_shoal_leg_start_t = now;
                            shoal_sweep_start_t = now;
                            visual_shoal_streak = 0;
                            detail::emit_info(ctx, "视觉识别宽浅滩（tidal=" +
                                                       std::to_string(static_cast<int>(std::lround(scene.tidal_ratio * 100.0))) +
                                                       "%），切入单遍往返扫滩");
                        }
                    } else {
                        visual_shoal_streak = 0;
                    }
                } else if (visual_shoal_sweeping) {
                    const bool vis_timed_out = (shoal_sweep_start_t > -1e8) && ((now - shoal_sweep_start_t) >= 14.5);
                    if ((!scene.on_tidal_flat && scene.tidal_ratio < 0.10) || visual_shoal_legs >= 2 || vis_timed_out) {
                        visual_shoal_sweeping = false;
                        visual_shoal_cooldown_until_t = now + 18.0;
                        shoal_sweep_start_t = -1e9;
                        side = explore::resolve_ocean_side_after_visual_shoal(
                            side, detect_ocean_side(ocean.mask_small.view()), visual_shoal_legs);
                        if (visual_shoal_legs > 0) {
                            ++res.shoals_swept;
                            shore_session_guard.sync_progress();
                        }
                        detail::emit_info(ctx, "视觉宽浅滩单遍扫滩结束（完成 " +
                                                   std::to_string(visual_shoal_legs) + " 趟），恢复沿海巡航");
                    }
                }
                want_shoal_sweep = visual_shoal_sweeping;
            }

            // 连续单拍跟踪地图目标点（严格前瞻 >=2.2 格避免绕脚下格原地打转；全程走单拍连续平滑跟踪 + 2 拍原地转安全阀，
            // 严禁在 yaw_known==false 时退回 step_along_path 陷入雪地/沙地低纹理 swal=1 原地狂转死循环）。
            auto steer_toward_map_cell_one_tick = [&](Point goal_cell, const char* status_tag, bool allow_cliff) -> bool {
                const nav::Pose2D np = nav.pose();
                const nav::Vec2d cur_pos{np.x, np.y};
                const double gdx = (static_cast<double>(goal_cell.x) + 0.5) - np.x;
                const double gdy = (static_cast<double>(goal_cell.y) + 0.5) - np.y;
                if (std::hypot(gdx, gdy) <= 2.1) {
                    shoal_wp_pivot_streak = 0;
                    return true;
                }
                const Point cur_cell{static_cast<int>(std::floor(np.x)), static_cast<int>(std::floor(np.y))};
                const bool cache_hit =
                    !cached_astar_wps.empty() &&
                    cur_cell == cached_astar_start &&
                    goal_cell == cached_astar_goal &&
                    allow_cliff == cached_astar_allow_cliff &&
                    (now - cached_astar_t) < 0.45;
                if (!cache_hit) {
                    const auto astar = explore::plan_coastal_path(coastal_grid, cur_cell, goal_cell, allow_cliff, 12);
                    if (!astar.found || astar.waypoints.empty()) {
                        // 航点不可达（如被礁石包围）立即视为到达跳过，严禁停滞！
                        cached_astar_wps.clear();
                        shoal_wp_pivot_streak = 0;
                        return true;
                    }
                    cached_astar_start = cur_cell;
                    cached_astar_goal = goal_cell;
                    cached_astar_allow_cliff = allow_cliff;
                    cached_astar_t = now;
                    cached_astar_wps = astar.waypoints;
                }
                const Point look_cell = explore::select_coastal_lookahead_cell(
                    cached_astar_wps, cur_pos, goal_cell, /*min_lookahead_cells=*/2.2);
                const double dx = (static_cast<double>(look_cell.x) + 0.5) - np.x;
                const double dy = (static_cast<double>(look_cell.y) + 0.5) - np.y;
                const double des_yaw = nav::normalize_angle_deg(std::atan2(dx, -dy) * (180.0 / VirtualJoystick::kPi));
                const double err_deg = nav::angle_diff_deg(des_yaw, np.yaw_deg);
                const double dpp = std::max(0.08, pd_cfg.deg_per_camera_px_720);
                const double max_turn_px = (std::abs(err_deg) >= 90.0) ? 120.0 : 80.0;
                const double turn_dx = std::clamp(err_deg / dpp, -max_turn_px, max_turn_px);
                bool pivot = (std::abs(err_deg) >= 75.0);
                if (pivot) {
                    ++shoal_wp_pivot_streak;
                    // 安全阀：最多连续原地转 2 拍，第 3 拍起强制边走边转向，彻底杜绝原地傻转！
                    if (shoal_wp_pivot_streak >= 3) {
                        pivot = false;
                        shoal_wp_pivot_streak = 0;
                    }
                } else {
                    shoal_wp_pivot_streak = 0;
                }
                last_applied_cam_dx_720 = apply_smooth_yaw(turn_dx, pivot);
                nav.publish_state(status_tag, std::nullopt, {}, false);
                if (!pivot && stick.walk_forward(1.0)) {
                    commanded_walk = true;
                    walk_angle = -VirtualJoystick::kPi * 0.5;
                    walk_mag = 1.0;
                }
                tick_had_turn_or_interact = true;
                return false;
            };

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

            // 5a. 统一地图回岸目标锁存（单源 Dijkstra + 滞回锁存，彻底根治 GrassReturn 与 hybrid_return_shore_goal 抢方向盘及跨中垂线来回折返）。
            std::optional<Point> unified_return_shore_goal;
            if (map_pose_anchored && nav.terrain_zones() != nullptr && !coastal_grid.empty()) {
                const int pgx = static_cast<int>(std::floor(cur_pose_xy.x));
                const int pgy = static_cast<int>(std::floor(cur_pose_xy.y));
                const bool on_coast_cell =
                    nav.terrain_zones()->is_beach(pgx, pgy) || shoal_extraction.is_true_shoal(pgx, pgy);
                const bool has_visual_coast_anchor =
                    (ocean.ocean_ratio >= 0.04) || coast.steer_err_x_720.has_value();
                const bool defer_to_visual_yaw_lock = (!nav.pose().yaw_known && has_visual_coast_anchor);
                const bool want_map_return_shore =
                    !on_coast_cell && !defer_to_visual_yaw_lock &&
                    (pd_out.state == explore::CoastalPickupState::GrassReturn ||
                     cfg.nav_mode == "hybrid_pd_map");
                if (on_coast_cell) {
                    (void)explore::update_locked_return_shore_goal(
                        return_shore_lock, now, cur_pose_xy, /*on_coast_cell=*/true, std::nullopt);
                } else if (want_map_return_shore) {
                    std::optional<Point> raw_cand;
                    if (!return_shore_lock.locked_goal.has_value() ||
                        (now - return_shore_lock.last_cand_eval_t) >= 2.0) {
                        return_shore_lock.last_cand_eval_t = now;
                        if (pd_out.grass_return_used_map && pd_out.grass_return_target_cell.has_value()) {
                            raw_cand = pd_out.grass_return_target_cell;
                        } else {
                            const auto dijk = explore::plan_grass_return_target(
                                coastal_grid, *nav.terrain_zones(), cur_pose_xy, nullptr);
                            if (dijk.found) {
                                raw_cand = dijk.target_cell;
                            } else if (const auto sh = nav.find_nearest_shore_tile(
                                           static_cast<float>(cur_pose_xy.x), static_cast<float>(cur_pose_xy.y),
                                           "coastal_pickup");
                                       sh.has_value()) {
                                const double sh_d =
                                    std::hypot(sh->center_x() - cur_pose_xy.x, sh->center_y() - cur_pose_xy.y);
                                if (sh_d >= 3.5) {
                                    raw_cand = Point{sh->gx, sh->gy};
                                }
                            }
                        }
                    }
                    const auto dec = explore::update_locked_return_shore_goal(
                        return_shore_lock, now, cur_pose_xy, /*on_coast_cell=*/false, raw_cand);
                    unified_return_shore_goal = dec.active_goal;
                }
            }

            // 5.0 浅滩大型礁石前向滑绕：仅在真实海岸/浅滩环境生效，杜绝内陆房屋/雪崖误报把角色顶回雪地高台！
            const bool can_reef_avoid =
                in_shallow_wade || map_in_true_shoal || scene.tidal_ratio >= 0.08 || ocean.ocean_ratio >= 0.04;
            const explore::ReefRockAvoidance reef_avoid =
                can_reef_avoid
                    ? explore::compute_reef_rock_avoidance(beach_plan.reef_rocks, fv.width(), fv.height(), side)
                    : explore::ReefRockAvoidance{};
            if (reef_avoid.blocked && pd_out.state != explore::CoastalPickupState::HazardRecover) {
                if (now - last_reef_log_t >= 3.0) {
                    last_reef_log_t = now;
                    detail::emit_info(
                        ctx, "检测到前方浅滩大礁石（cx=" +
                                 std::to_string(static_cast<int>(std::lround(reef_avoid.rock_cx_720))) +
                                 "px），主动斜前滑绕避障");
                }
                last_applied_cam_dx_720 = apply_smooth_yaw(reef_avoid.yaw_dx_px_720, /*need_pivot=*/false);
                if (stick.push(reef_avoid.walk_angle_rad, 0.95)) {
                    commanded_walk = true;
                    walk_angle = reef_avoid.walk_angle_rad;
                    walk_mag = 0.95;
                }
                tick_had_turn_or_interact = true;
            } else if (pd_out.state == explore::CoastalPickupState::GrassReturn) {
                tick_had_turn_or_interact = true;
                if (pd_out.state_changed) {
                    detail::emit_info(
                        ctx, unified_return_shore_goal.has_value()
                                 ? "检测到站在草地上，按缓存地图锁定最近沙滩/真浅滩平滑回岸"
                                 : "检测到站在草地上，按视觉方向平滑回岸");
                }
                if (unified_return_shore_goal.has_value() && map_pose_anchored && !coastal_grid.empty()) {
                    // 深内陆尚未校准真实镜头航向时，严禁用未校准 0° 航向盲走，优先调 run_shore_recovery 由 VO 校航向直返海岸。
                    if (!nav.pose().yaw_known && ocean.ocean_ratio < 0.02 && !did_nav_recovery &&
                        now >= nav_recovery_cooldown_until) {
                        did_nav_recovery = true;
                        nav_track.flush_pending_yaw();
                        if (run_shore_recovery(cap.value, /*stalled=*/false, /*target_missing=*/true,
                                               /*out_of_zone_only=*/false, /*reset_hard_stall_on_arrive=*/false)) {
                            coast_watchdog.reset(ctx.clock->now_s());
                            watchdog_anchor_thumb = {};
                            continue;
                        }
                        nav_recovery_cooldown_until = now + 8.0;
                    }
                    (void)steer_toward_map_cell_one_tick(
                        *unified_return_shore_goal, "grass_return", /*allow_cliff=*/true);
                } else {
                    if (nav.active()) nav.publish_state("grass_return", std::nullopt, {}, false);
                    last_applied_cam_dx_720 = apply_smooth_yaw(pd_out.yaw_dx_px_720, pd_out.need_pivot);
                    if (pd_out.walk_forward && stick.push(pd_out.walk_angle_rad, 0.95)) {
                        commanded_walk = true;
                        walk_angle = pd_out.walk_angle_rad;
                        walk_mag = 0.95;
                    }
                }
            } else if (pd_out.state == explore::CoastalPickupState::ShoalSweep &&
                       active_shoal_tracker.has_value() && map_pose_anchored && !coastal_grid.empty()) {
                // 5b. 缓存地图真浅滩 PCA 弓字形多趟往返扫滩（单拍连续跟踪，零盲跑，支持捕捉后断点续扫）。
                lost_streak = 0;
                lost_scan_steps = 0;
                ever_saw_coast_in_cycle = true;
                const nav::Pose2D np = nav.pose();
                const nav::Vec2d cur_xy{np.x, np.y};
                if (const auto wp_idx = active_shoal_tracker->select_next_waypoint_index(cur_xy);
                    wp_idx.has_value()) {
                    const auto& wp = active_shoal_tracker->plan().waypoints[*wp_idx];
                    const double wp_dist = std::hypot(
                        cur_xy.x - (static_cast<double>(wp.cell.x) + 0.5),
                        cur_xy.y - (static_cast<double>(wp.cell.y) + 0.5));
                    if (!shoal_wp_idx_cur.has_value() || *shoal_wp_idx_cur != *wp_idx) {
                        shoal_wp_idx_cur = *wp_idx;
                        shoal_wp_progress_t = now;
                        shoal_wp_best_dist = wp_dist;
                        shoal_wp_pivot_streak = 0;
                    } else if (wp_dist < shoal_wp_best_dist - 0.65) {
                        shoal_wp_best_dist = wp_dist;
                        shoal_wp_progress_t = now;
                    }
                    const bool wp_stalled = (now - shoal_wp_progress_t) >= 4.0;
                    if (wp_dist <= 2.2 || wp_stalled) {
                        active_shoal_tracker->mark_waypoint_reached(*wp_idx);
                        shoal_wp_idx_cur.reset();
                        shoal_wp_pivot_streak = 0;
                    } else {
                        const bool reached = steer_toward_map_cell_one_tick(wp.cell, "shoal_sweep", /*allow_cliff=*/false);
                        if (reached) {
                            active_shoal_tracker->mark_waypoint_reached(*wp_idx);
                            shoal_wp_idx_cur.reset();
                        }
                        const nav::Pose2D after_p = nav.pose();
                        active_shoal_tracker->mark_segment_visited(cur_xy, nav::Vec2d{after_p.x, after_p.y});
                        last_shoal_pose_xy = nav::Vec2d{after_p.x, after_p.y};
                    }
                }
            } else if (pd_out.state == explore::CoastalPickupState::ShoalSweep && visual_shoal_sweeping) {
                // 5c. 纯视觉宽浅滩弓字形单遍往返扫滩（2 趟完整去返后正向出滩，限时 14.5s）：近纯深海缘或单趟超时执行横向错位 + 145° 两段折返。
                lost_streak = 0;
                lost_scan_steps = 0;
                ever_saw_coast_in_cycle = true;
                const bool leg_turn_due =
                    (deep_coast.ahead_water_ratio >= 0.34) || ((now - visual_shoal_leg_start_t) >= 4.0);
                if (leg_turn_due) {
                    const double total_turn_dx = explore::compute_visual_shoal_uturn_dx_720(
                        visual_shoal_legs, pd_cfg.deg_per_camera_px_720, 145.0);
                    const double half_dx = total_turn_dx * 0.5;
                    stick.release_move(TouchReleaseReason::SharpTurn);
                    stick.release_camera(TouchReleaseReason::SharpTurn);
                    // 两段平滑横拖凑足 ~145° 掉头，并夹一段 0.26s 横向错位步避免原路踩重脚印。
                    (void)stick.drag_camera(half_dx, 0.0, 4, 0.014, false);
                    nav::record_cam_drag_yaw(nav, half_dx);
                    const double shift_angle = (total_turn_dx > 0.0) ? (-VirtualJoystick::kPi * 0.25)
                                                                     : (-VirtualJoystick::kPi * 0.75);
                    (void)stick.step_move(shift_angle, 0.9, 0.26, /*release_after=*/true);
                    nav::record_kinematic_step(nav, shift_angle, 0.9, 0.26);
                    (void)stick.drag_camera(half_dx, 0.0, 4, 0.014, false);
                    nav::record_cam_drag_yaw(nav, half_dx);
                    last_applied_cam_dx_720 = total_turn_dx;
                    visual_shoal_leg_start_t = ctx.clock->now_s();
                    ++visual_shoal_legs;
                    nav_did_discrete_step = true;
                    tick_had_turn_or_interact = true;
                } else {
                    last_applied_cam_dx_720 = 0.0;
                    if (stick.walk_forward(1.0)) {
                        commanded_walk = true;
                        walk_angle = -VirtualJoystick::kPi * 0.5;
                        walk_mag = 1.0;
                    }
                }
            } else if (unified_return_shore_goal.has_value() && map_pose_anchored && !coastal_grid.empty()) {
                // 5c2. 混合模式离岸/内陆回干沙滩牵引：共用唯一锁存回岸目标，杜绝双源抢方向盘来回折返。
                lost_streak = 0;
                (void)steer_toward_map_cell_one_tick(*unified_return_shore_goal, "return_shore", /*allow_cliff=*/true);
            } else if (cfg.nav_mode == "map_patrol" && map_pose_anchored && nav.pose().yaw_known &&
                       !coastal_grid.empty() && (!shoal_tour.stops.empty() || !map_patrol_ring.empty())) {
                // 5d. 缓存地图巡滩模式：仅在真实镜头航向已校准（yaw_known==true）后单拍连续沿沙滩车道加权路径前往下一片未扫真浅滩；
                //     若起步处于宽浅滩暂未锁真航向，则自然落入 5e 海岸 P/PD 顺行 1-2s，一见外海侧即零开图锁真航向，彻底杜绝 180° 错走雪林！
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
                    const bool arrived = steer_toward_map_cell_one_tick(*map_goal, "coastal_pickup", /*allow_cliff=*/true);
                    if (arrived && shoal_tour_cursor >= shoal_tour.stops.size() && !map_patrol_ring.empty()) {
                        ++map_patrol_cursor;
                    }
                }
            } else if ((ocean.ocean_ratio >= 0.020 || scene.tidal_ratio >= 0.12) &&
                       (contour_plan.has_value() || coast.steer_err_x_720.has_value())) {
                // 5e. 沿安全沙滩车道连续 P/PD 循迹（要求真实海岸/浅滩占比 >=2.0%/12%，滤除悬崖后 <1% 海缝且保窄滩流畅）。
                lost_streak = 0;
                ever_saw_coast_in_cycle = true;
                if (++real_coast_streak >= 3) {
                    lost_scan_steps = 0;
                }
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
                const bool safe_from_deep = (deep_coast.ahead_water_ratio < 0.25 &&
                                             (in_shallow_wade || deep_coast.feet_water_ratio < 0.16));
                if (!out_of_zone && safe_from_deep && now >= skip_pickup_until &&
                    (now - last_sal_t) >= 0.35 && !beach_plan.used_onnx_detector && shell_coral_pickup_on) {
                    last_sal_t = now;
                    const double s = std::max(0.25, ctx.mapper->scale());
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
                last_applied_cam_dx_720 = apply_smooth_yaw(steer_dx, pd_out.need_pivot);
                if (std::abs(last_applied_cam_dx_720) >= 3.5) {
                    invalidate_all_motion_gates();
                    tick_had_turn_or_interact = true;
                }
            } else {
                // 视觉失海岸时：hybrid_pd_map 已锚定优先用沿海 A* 跨障碍前往下一片待扫真浅滩，否则走三段几何找海。
                invalidate_all_motion_gates();
                tick_had_turn_or_interact = true;
                real_coast_streak = 0;
                ++lost_streak;
                if (lost_streak == 4) {
                    const int net_rc = handle_net_check(fv, /*throttled=*/true, /*require_visual_hint=*/true);
                    if (net_rc < 0) break;
                    if (net_rc > 0) continue;
                }
                if (map_pose_anchored && !coastal_grid.empty() && cfg.auto_generate_hybrid_route &&
                    lost_streak >= 3 && now >= nav_recovery_cooldown_until) {
                    while (shoal_tour_cursor < shoal_tour.stops.size() &&
                           swept_shoal_ids.count(shoal_tour.stops[shoal_tour_cursor].shoal_id) > 0) {
                        ++shoal_tour_cursor;
                    }
                    if (shoal_tour_cursor < shoal_tour.stops.size()) {
                        (void)steer_toward_map_cell_one_tick(
                            shoal_tour.stops[shoal_tour_cursor].entry_cell, "coastal_pickup", /*allow_cliff=*/true);
                        lost_streak = 0;
                        lost_scan_steps = 0;
                        continue;
                    }
                }
                if (nav.active() && !did_nav_recovery && lost_streak >= 4 && now >= nav_recovery_cooldown_until) {
                    did_nav_recovery = true;
                    nav_track.flush_pending_yaw();
                    if (run_shore_recovery(cap.value, stall_ticks >= 5, /*target_missing=*/true,
                                           /*out_of_zone_only=*/false, /*reset_hard_stall_on_arrive=*/false)) {
                        lost_scan_steps = 0;
                        continue;
                    }
                    nav_recovery_cooldown_until = now + 1.0;
                }

                const explore::LostCoastRecoveryStep rec_step = explore::plan_lost_coast_recovery_step(
                    lost_streak, side, ever_saw_coast_in_cycle, lost_scan_steps, pd_cfg.deg_per_camera_px_720);
                if (rec_step.kind == explore::LostCoastActionKind::CurveTowardOcean) {
                    if (nav.active()) nav.publish_state("coastal_pickup", std::nullopt, {}, false);
                    if (std::abs(rec_step.yaw_dx_px_720) >= 3.5) {
                        last_applied_cam_dx_720 = apply_smooth_yaw(rec_step.yaw_dx_px_720, /*need_pivot=*/false);
                    }
                    if (stick.walk_forward(1.0)) {
                        commanded_walk = true;
                        walk_angle = -VirtualJoystick::kPi * 0.5;
                        walk_mag = 0.9;
                    }
                } else if (rec_step.kind == explore::LostCoastActionKind::ScanInPlace) {
                    if (one_way && lost_scan_steps >= 4) break;
                    pd_adapter.force_state(explore::CoastalPickupState::HazardRecover, now);
                    suppress_sprint(now, 1.0);
                    stick.release_move(TouchReleaseReason::SharpTurn);
                    nav_track.flush_pending_yaw();
                    (void)stick.drag_camera(rec_step.yaw_dx_px_720, 0.0, 4, 0.015, false);
                    nav::record_cam_drag_yaw(nav, rec_step.yaw_dx_px_720);
                    last_applied_cam_dx_720 = rec_step.yaw_dx_px_720;
                    if (rec_step.clear_ocean_side) side = OceanSide::None;
                    if (rec_step.count_as_turnaround) ++res.turnarounds;
                    ++lost_scan_steps;
                    nav_recovery_stalls = 0;
                    nav_did_discrete_step = true;
                } else {
                    // BreakoutWalk：360° 原地环扫全无海，先背离初始阻挡方向再直线推进 2.2s 破出内陆/护城河死角。
                    if (one_way) break;
                    pd_adapter.force_state(explore::CoastalPickupState::HazardRecover, now);
                    suppress_sprint(now, 1.2);
                    stick.release_move(TouchReleaseReason::SharpTurn);
                    nav_track.flush_pending_yaw();
                    if (std::abs(rec_step.yaw_dx_px_720) >= 10.0) {
                        (void)stick.drag_camera(rec_step.yaw_dx_px_720, 0.0, 4, 0.015, false);
                        nav::record_cam_drag_yaw(nav, rec_step.yaw_dx_px_720);
                        last_applied_cam_dx_720 = rec_step.yaw_dx_px_720;
                    }
                    (void)stick.step_move(-VirtualJoystick::kPi * 0.5, 1.0, rec_step.walk_duration_s,
                                          /*release_after=*/false);
                    nav::record_kinematic_step(nav, -VirtualJoystick::kPi * 0.5, 1.0, rec_step.walk_duration_s);
                    if (rec_step.clear_ocean_side) side = OceanSide::None;
                    if (rec_step.reset_lost_streak) lost_streak = 0;
                    ++lost_scan_steps;
                    nav_recovery_stalls = 0;
                    nav_recovery_cooldown_until = -1e9;
                    nav_did_discrete_step = true;
                }
            }

            // 5.9 海岸推进看门狗：防顶崖/木码头引桥 L 角反复 slew 摆头、浪花雪花欺骗画面光流或低海滞留，
            //     命中即执行后退 + 大角向陆脱困并重置视觉锚帧；主动离散环扫拍不把自转角计入原地画圈。
            const double tick_yaw_deg =
                nav_did_discrete_step
                    ? 0.0
                    : (last_applied_cam_dx_720 * std::max(0.08, pd_cfg.deg_per_camera_px_720));
            const bool watchdog_busy =
                sweep_active_now || target_tracker.active_track().has_value() ||
                pd_out.state == explore::CoastalPickupState::CaptureInteract;
            double anchor_mad = 99.0;
            double anchor_shift = 99.0;
            if (watchdog_anchor_thumb.valid && cur_seg_thumb.valid) {
                const FrameMotionSample am = FrameMotionGate::compare_thumbs(watchdog_anchor_thumb, cur_seg_thumb);
                if (am.valid) {
                    anchor_mad = am.mad;
                    anchor_shift = am.shift_mag_thumb();
                }
            }
            double step_abs_shift_y = 99.0;
            if (commanded_walk && walk_mag >= 0.85 && !nav_did_discrete_step &&
                prev_watchdog_thumb.valid && cur_seg_thumb.valid) {
                const FrameMotionSample sm = FrameMotionGate::compare_thumbs(prev_watchdog_thumb, cur_seg_thumb);
                if (sm.valid) {
                    step_abs_shift_y = std::abs(sm.shift_y_thumb);
                }
            }
            if (cur_seg_thumb.valid) {
                prev_watchdog_thumb = cur_seg_thumb;
            }
            const bool suppress_wd_low_ocean =
                (pd_out.state == explore::CoastalPickupState::GrassReturn && unified_return_shore_goal.has_value());
            bool refresh_wd_anchor = !watchdog_anchor_thumb.valid;
            const explore::CoastalStuckReason wd_reason = coast_watchdog.update(
                now, tick_dt_s, tick_yaw_deg, ocean.ocean_ratio, scene.tidal_ratio, pier_ahead_ratio,
                scene.on_tidal_flat, watchdog_busy, anchor_mad, anchor_shift, &refresh_wd_anchor,
                explore::CoastalProgressWatchdogConfig{}, suppress_wd_low_ocean, step_abs_shift_y);
            if (refresh_wd_anchor && cur_seg_thumb.valid) {
                watchdog_anchor_thumb = cur_seg_thumb;
            }
            if (wd_reason != explore::CoastalStuckReason::None) {
                const char* wd_label =
                    (wd_reason == explore::CoastalStuckReason::YawOscillation)      ? "顶崖来回摆头震荡"
                    : (wd_reason == explore::CoastalStuckReason::SpinInPlace)       ? "原地持续画圈"
                    : (wd_reason == explore::CoastalStuckReason::PierBlocked)       ? "顶入木码头/引桥死角"
                    : (wd_reason == explore::CoastalStuckReason::VisualAnchorStall) ? "长窗静态景色无推进卡角"
                    : (wd_reason == explore::CoastalStuckReason::NoForwardFlow)     ? "慢摆顶礁无纵向推进"
                                                                                    : "持续低海困于内陆/码头底";
                detail::emit_info(ctx, std::string("海岸推进看门狗触发（") + wd_label + "），执行后退大角脱困");
                pd_adapter.force_state(explore::CoastalPickupState::HazardRecover, now);
                suppress_sprint(now, 1.5);
                stick.release_move(TouchReleaseReason::SharpTurn);
                nav_track.flush_pending_yaw();
                const double back_s = (wd_reason == explore::CoastalStuckReason::PierBlocked) ? 0.95 : 0.85;
                (void)stick.step_move(VirtualJoystick::kPi * 0.5, 1.0, back_s);
                nav::record_kinematic_step(nav, VirtualJoystick::kPi * 0.5, 1.0, back_s);
                const double esc_dir = (side == OceanSide::Left) ? 1.0 : -1.0;
                // 顶码头用 85° 向陆绕过引桥底端；慢摆顶礁用 115° 绕开凸角继续沿海岸推进；其余用 140° 强脱困。
                const double esc_deg =
                    (wd_reason == explore::CoastalStuckReason::PierBlocked)     ? 85.0
                    : (wd_reason == explore::CoastalStuckReason::NoForwardFlow) ? 115.0
                                                                                : 140.0;
                const double esc_turn_dx = esc_dir * std::clamp(esc_deg / std::max(0.10, pd_cfg.deg_per_camera_px_720), 240.0, 620.0);
                (void)stick.drag_camera(esc_turn_dx, 0.0, 4, 0.015, false);
                nav::record_cam_drag_yaw(nav, esc_turn_dx);
                (void)stick.step_move(-VirtualJoystick::kPi * 0.5, 1.0, 1.8, /*release_after=*/false);
                nav::record_kinematic_step(nav, -VirtualJoystick::kPi * 0.5, 1.0, 1.8);
                side = OceanSide::None;
                lost_streak = 0;
                lost_scan_steps = 0;
                real_coast_streak = 0;
                stall_ticks = 0;
                watchdog_anchor_thumb = {};
                prev_watchdog_thumb = {};
                last_applied_cam_dx_720 = 0.0;
                last_applied_walk_mag = 0.0;
                ++res.turnarounds;
                prev_frame = {};
                invalidate_all_motion_gates();
                nav_track.set_moving_from_stick(stick, ctx.clock->now_s());
                continue;
            }

            // 6. 卡死检测（三态视觉可观测性 + 地图里程联合验证：平滑雪岸/干沙滩无纹理时自动冻结基线绝不误报绕障，
            //    同时保留对水池游鱼欺骗视觉但长时间地图零位移真卡柱的兜底拦截）。
            const double cur_scene_motion =
                (!prev_frame.empty()) ? coastal_scene_motion(prev_frame.view(), fv, side) : 99.0;
            common::MotionEvidence pickup_me{};
            bool has_pickup_me = false;
            if (!prev_frame.empty() && (now - last_motion_t) >= 0.40) {
                common::MotionObservabilityConfig pickup_mcfg{};
                pickup_mcfg.preset = common::MotionMaskPreset::ThirdPersonWorld;
                pickup_mcfg.enable_far_band = true;
                pickup_mcfg.stale_max_abs_diff = 0.0f;
                pickup_me = common::evaluate_motion_evidence(prev_frame.view(), fv, {}, pickup_mcfg);
                has_pickup_me = true;
            }
            const bool pickup_moving = has_pickup_me && (pickup_me.verdict == common::MotionVerdict::ConfirmedMoving);
            const bool pickup_stationary =
                has_pickup_me && (pickup_me.verdict == common::MotionVerdict::ConfirmedStationary);
            const bool pickup_unobservable =
                has_pickup_me && (pickup_me.verdict == common::MotionVerdict::Unobservable ||
                                  pickup_me.verdict == common::MotionVerdict::CaptureStale);
            if (commanded_walk && map_pose_anchored) {
                if (!nav_stall_anchor_xy.has_value()) {
                    nav_stall_anchor_xy = cur_pose_xy;
                    nav_stall_check_t = now;
                } else {
                    const double moved_tiles = std::hypot(
                        cur_pose_xy.x - nav_stall_anchor_xy->x,
                        cur_pose_xy.y - nav_stall_anchor_xy->y);
                    if (moved_tiles >= 1.2 || cur_scene_motion >= 4.2 || pickup_moving) {
                        nav_stall_anchor_xy = cur_pose_xy;
                        nav_stall_check_t = now;
                        if (moved_tiles >= 2.2) {
                            local_unstuck_streak = 0;
                        }
                    } else if ((now - nav_stall_check_t) >= 5.5) {
                        stall_ticks = std::max(stall_ticks, 5);
                        nav_stall_anchor_xy = cur_pose_xy;
                        nav_stall_check_t = now;
                        detail::emit_info(ctx, "检测到地图与画面联合停滞（5.5s 内位移 <1.2 格），触发越障脱困");
                    }
                }
            } else {
                nav_stall_anchor_xy.reset();
                nav_stall_check_t = now;
            }
            if (!prev_frame.empty() && (now - last_motion_t) >= 0.40) {
                bool freeze_pickup_prev = false;
                if (pickup_unobservable && stall_ticks < 5) {
                    freeze_pickup_prev = ((now - last_motion_t) < 4.0);
                } else if (pickup_stationary || stall_ticks >= 5) {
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
                        const bool was_sprinting = stick.sprinting_state();
                        nav_track.flush_accessibility_pulse(
                            stick.is_multitouch(), commanded_walk, walk_angle, walk_mag, was_sprinting);
                        suppress_sprint(now, 1.4);
                        commanded_walk = false;
                        // 优先执行 1.0s 快速本地斜后绕障（前 2 次停滞不弹 15s M 大地图！），扫滩内同步跳过被礁石顶死的航点。
                        if (local_unstuck_streak < 2) {
                            ++local_unstuck_streak;
                            if (active_shoal_tracker.has_value() && shoal_wp_idx_cur.has_value()) {
                                active_shoal_tracker->mark_waypoint_reached(*shoal_wp_idx_cur);
                                shoal_wp_idx_cur.reset();
                            }
                            const double esc_sign = ((local_unstuck_streak % 2) == 1)
                                                        ? ((side == OceanSide::Left) ? 1.0 : -1.0)
                                                        : ((side == OceanSide::Left) ? -1.0 : 1.0);
                            const double back_angle = (esc_sign > 0.0) ? (0.30 * VirtualJoystick::kPi)
                                                                       : (0.70 * VirtualJoystick::kPi);
                            detail::emit_info(ctx, "执行快速本地绕障脱困（第 " +
                                                       std::to_string(local_unstuck_streak) +
                                                       "/2 次，免开大地图）");
                            stick.release_move(TouchReleaseReason::SharpTurn);
                            (void)stick.step_move(back_angle, 1.0, 0.45);
                            nav::record_kinematic_step(nav, back_angle, 1.0, 0.45);
                            const double esc_dx = esc_sign * 115.0;
                            (void)stick.drag_camera(esc_dx, 0.0, 3, 0.014, false);
                            nav::record_cam_drag_yaw(nav, esc_dx);
                            (void)stick.step_move(-VirtualJoystick::kPi * 0.5, 1.0, 0.35, /*release_after=*/false);
                            nav::record_kinematic_step(nav, -VirtualJoystick::kPi * 0.5, 1.0, 0.35);
                            nav_track.set_moving_from_stick(stick, ctx.clock->now_s());
                            stall_ticks = 0;
                            last_motion_t = ctx.clock->now_s();
                            prev_frame = {};
                            invalidate_all_motion_gates();
                            continue;
                        }
                        if (nav.active() && !did_nav_recovery) {
                            did_nav_recovery = true;
                            if (run_shore_recovery(cap.value, /*stalled=*/true, lost_streak >= 6,
                                                   /*out_of_zone_only=*/false, /*reset_hard_stall_on_arrive=*/false)) {
                                stall_ticks = 0;
                                local_unstuck_streak = 0;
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
                if (!freeze_pickup_prev) {
                    prev_frame = cap.value.clone();
                    last_motion_t = now;
                }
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

            // 7. 赶海自动疾跑维护（VisualTap 视觉光环闭环，仅在直线安全巡航/浅滩放行，遇转弯/深海/栈桥/礁石/追捕拾取立即抑制）
            //    并同步精确疾跑态给 NavMotionTracker 里程计，保证缓存地图航位推算不漂移。
            bool tick_sprinting_for_odometry = false;
            if (cfg.auto_sprint && stick.is_multitouch()) {
                explore::CoastalPickupSprintGateInput sp_in{};
                sp_in.auto_sprint_enabled = cfg.auto_sprint;
                sp_in.multitouch_available = stick.is_multitouch();
                sp_in.commanded_walk = commanded_walk;
                sp_in.walk_mag = walk_mag;
                sp_in.state = pd_out.state;
                sp_in.reef_avoid_blocked = reef_avoid.blocked;
                sp_in.out_of_zone = out_of_zone;
                sp_in.lobster_warning_active = lobster_warn_guard.waiting || has_near_warning;
                sp_in.need_pivot = pd_out.need_pivot;
                sp_in.abs_yaw_dx_720 = std::abs(last_applied_cam_dx_720);
                sp_in.deep_ahead_water_ratio = deep_coast.ahead_water_ratio;
                sp_in.deep_feet_water_ratio = deep_coast.feet_water_ratio;
                sp_in.pier_ahead_ratio = pier_ahead_ratio;
                sp_in.has_coastal_evidence =
                    (ocean.ocean_ratio >= 0.04) || (scene.tidal_ratio >= 0.10) || scene.on_tidal_flat ||
                    (map_pose_anchored && nav.terrain_zones() != nullptr &&
                     (nav.terrain_zones()->is_beach(static_cast<int>(std::floor(cur_pose_xy.x)),
                                                    static_cast<int>(std::floor(cur_pose_xy.y))) ||
                      map_in_true_shoal));
                sp_in.inland_grass_ratio = scene.inland_grass_ratio;
                sp_in.inland_snow_ratio = scene.inland_snow_ratio;
                sp_in.stall_ticks = stall_ticks;
                sp_in.lost_streak = lost_streak;
                sp_in.chase_or_pickup_active = false;
                sp_in.now_s = now;
                sp_in.suppress_until_s = sprint_suppress_until_t;

                const bool want_sprint = explore::should_engage_coastal_pickup_sprint(sp_in);
                const bool vis_sprinting = detect_is_sprinting(fv, *ctx.mapper);
                SprintHoldConfig sprint_cfg{};
                sprint_cfg.mode = SprintControlMode::VisualTap;
                sprint_cfg.full_hold_settle_s = 0.08;
                sprint_cfg.tap_debounce_s = 1.5;
                sprint_cfg.tap_hold_s = 0.055;
                sprint_cfg.max_dark_taps_per_gen = 2;
                sprint_cfg.resume_move_on_tap = true;
                if (want_sprint) {
                    (void)stick.maintain_sprint_hold(true, vis_sprinting, sprint_cfg);
                } else {
                    if (vis_sprinting) {
                        (void)stick.cancel_sprint_if_active(0.65, "sprint_button", /*resume_move=*/commanded_walk);
                    }
                    (void)stick.maintain_sprint_hold(false, vis_sprinting, sprint_cfg);
                }
                tick_sprinting_for_odometry = commanded_walk && (vis_sprinting || stick.sprinting_state());
            } else if (stick.is_sprint_held() || stick.sprinting_state()) {
                stick.release_sprint_hold(TouchReleaseReason::NormalHold, /*clear_sprinting=*/true);
            }

            last_applied_walk_angle_rad = walk_angle;
            last_applied_walk_mag = commanded_walk ? walk_mag : 0.0;
            nav_track.update_after_tick(stick, nav_did_discrete_step, commanded_walk, walk_angle, walk_mag,
                                        std::move(cap.value), ctx.clock->now_s(), tick_sprinting_for_odometry);
            // 9Hz 控频（0.11s）：兼顾丝滑连续 P/PD、零盲跑扫滩与高速移动生物预判捕捉。
            detail::sleep_until_deadline(ctx.clock, iter_start_t + 0.11);
        }

        nav_track.flush_pending_motion(ctx.clock->now_s());
        stick.release_sprint_hold(TouchReleaseReason::NormalHold, /*clear_sprinting=*/true);
        stick.release_move();
        if (ctx.should_stop()) cycle_interrupted = true;
        if (!cycle_interrupted) {
            ++res.cycles_completed;
            const std::string species_sum = format_harvest_summary(res.harvest_counts, res.tongs_caught);
            detail::emit_ok(ctx, "完成第 " + std::to_string(res.cycles_completed) +
                                     (target_cycles > 0 ? ("/" + std::to_string(target_cycles)) : "") +
                                     " 轮赶海｜拾取 " + std::to_string(res.items_picked) +
                                     " / 钳子 " + std::to_string(res.tongs_caught) +
                                     " / 拦雪球 " + std::to_string(res.snowballs_blocked) +
                                     " / 避NPC " + std::to_string(res.pier_npc_avoided) +
                                     " / 避水 " + std::to_string(res.water_evades) +
                                     (species_sum.empty() ? std::string{} : ("｜" + species_sum)));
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
    // PR #1787：退出清理统一结算所有残余待确认出钳，传 save=false 防止在终态摘要前覆写 running 状态。
    if (const std::size_t flushed_unconfirmed = clamp_tracker.expire_pending(
            ctx.clock->now_s(), ClampSettlementTracker::kDefaultConfirmTimeoutS,
            /*force_all=*/true, /*save=*/false);
        flushed_unconfirmed > 0u) {
        detail::emit_info(ctx, "赶海退出收尾：未确认出钳 +" + std::to_string(flushed_unconfirmed) +
                                   "（累计未确认 " + std::to_string(clamp_tracker.unconfirmed_count()) + "）");
    }
    const std::string final_species_sum = format_harvest_summary(res.harvest_counts, res.tongs_caught);
    const std::string stats = "轮次 " + std::to_string(res.cycles_completed) +
                              "，拾取 " + std::to_string(res.items_picked) +
                              "，钳子 " + std::to_string(res.tongs_caught) +
                              (clamp_tracker.unconfirmed_count() > 0
                                   ? ("，未确认钳 " + std::to_string(clamp_tracker.unconfirmed_count()))
                                   : std::string{}) +
                              "，拦雪球 " + std::to_string(res.snowballs_blocked) +
                              "，避NPC " + std::to_string(res.pier_npc_avoided) +
                              "，避水 " + std::to_string(res.water_evades) +
                              "，掉头 " + std::to_string(res.turnarounds) +
                              (final_species_sum.empty() ? std::string{} : ("｜" + final_species_sum));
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
