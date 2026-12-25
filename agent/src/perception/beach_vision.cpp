#include "petit/beach_vision.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

#include "petit/common/math/geometry.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/food_vision.hpp"
#include "petit/perception/lexicon/ui_lexicon.hpp"
#include "petit/perception/ocr/ocr_utils.hpp"

namespace petit {

namespace {

bool sample_mask_near(const ImageView& mask, double fx, double fy, int frame_w, int frame_h, int radius = 1) noexcept {
    if (mask.empty() || mask.channels() != 1 || frame_w <= 0 || frame_h <= 0) {
        return false;
    }
    const int mw = mask.width();
    const int mh = mask.height();
    const int mx = std::clamp(static_cast<int>(std::floor(fx * static_cast<double>(mw) / static_cast<double>(frame_w))),
                              0, mw - 1);
    const int my = std::clamp(static_cast<int>(std::floor(fy * static_cast<double>(mh) / static_cast<double>(frame_h))),
                              0, mh - 1);
    const int y0 = std::max(0, my - radius);
    const int y1 = std::min(mh - 1, my + radius);
    const int x0 = std::max(0, mx - radius);
    const int x1 = std::min(mw - 1, mx + radius);
    for (int y = y0; y <= y1; ++y) {
        const std::uint8_t* row = mask.row(y);
        for (int x = x0; x <= x1; ++x) {
            if (row[x] != 0) {
                return true;
            }
        }
    }
    return false;
}

bool rect_overlaps_mask(const ImageView& mask, int x0, int y0, int x1, int y1) noexcept {
    if (mask.empty() || mask.channels() != 1) {
        return false;
    }
    const int cx0 = std::clamp(x0, 0, mask.width());
    const int cy0 = std::clamp(y0, 0, mask.height());
    const int cx1 = std::clamp(x1, cx0, mask.width());
    const int cy1 = std::clamp(y1, cy0, mask.height());
    for (int y = cy0; y < cy1; ++y) {
        const std::uint8_t* row = mask.row(y);
        for (int x = cx0; x < cx1; ++x) {
            if (row[x] != 0) {
                return true;
            }
        }
    }
    return false;
}

} // namespace

BeachTargetTier beach_target_tier(int class_id) noexcept {
    if (is_beach_clawed_lobster(class_id)) return BeachTargetTier::ClawedLobster;
    if (is_beach_langoustine(class_id)) return BeachTargetTier::Langoustine;
    if (is_beach_small_seafood(class_id)) return BeachTargetTier::SmallSeafood;
    return BeachTargetTier::None;
}

int erase_reef_rocks_from_deep_ocean(const std::vector<BeachDetection>& raw_dets,
                                     int frame_w,
                                     int frame_h,
                                     Image& deep_ocean_mask_small,
                                     const ImageView& shoal_mask_small,
                                     float min_conf,
                                     int pad_px,
                                     bool require_near_water,
                                     std::vector<BeachDetection>* out_used_reefs) {
    if (out_used_reefs != nullptr) {
        out_used_reefs->clear();
    }
    if (frame_w <= 0 || frame_h <= 0 || deep_ocean_mask_small.empty() || deep_ocean_mask_small.channels() != 1) {
        return 0;
    }

    const int mw = deep_ocean_mask_small.width();
    const int mh = deep_ocean_mask_small.height();
    const int safe_pad = std::max(0, pad_px);
    const int near_margin = std::max(safe_pad + 4, 6);
    const double sx = static_cast<double>(mw) / static_cast<double>(frame_w);
    const double sy = static_cast<double>(mh) / static_cast<double>(frame_h);

    // 先在擦除前用快照判断近海/近浅滩邻接关系，避免前一个礁岩擦除影响相邻礁岩判定。
    const Image deep_snapshot = require_near_water ? deep_ocean_mask_small.clone() : Image{};
    int erased_count = 0;

    for (const BeachDetection& det : raw_dets) {
        if (det.class_id != kBeachClassReefRock || det.confidence < min_conf) {
            continue;
        }
        const int mx0 = std::clamp(static_cast<int>(std::floor(det.x1 * sx)), 0, mw);
        const int my0 = std::clamp(static_cast<int>(std::floor(det.y1 * sy)), 0, mh);
        const int mx1 = std::clamp(static_cast<int>(std::ceil(det.x2 * sx)), mx0, mw);
        const int my1 = std::clamp(static_cast<int>(std::ceil(det.y2 * sy)), my0, mh);
        if (mx1 <= mx0 || my1 <= my0) {
            continue;
        }

        if (require_near_water) {
            const bool near_deep =
                rect_overlaps_mask(deep_snapshot.view(), mx0 - near_margin, my0 - near_margin,
                                   mx1 + near_margin, my1 + near_margin);
            const bool near_shoal =
                (!shoal_mask_small.empty() && shoal_mask_small.width() == mw && shoal_mask_small.height() == mh) &&
                rect_overlaps_mask(shoal_mask_small, mx0 - near_margin, my0 - near_margin,
                                   mx1 + near_margin, my1 + near_margin);
            if (!near_deep && !near_shoal) {
                continue;
            }
        }

        const int ex0 = std::max(0, mx0 - safe_pad);
        const int ey0 = std::max(0, my0 - safe_pad);
        const int ex1 = std::min(mw, mx1 + safe_pad);
        const int ey1 = std::min(mh, my1 + safe_pad);
        for (int y = ey0; y < ey1; ++y) {
            std::uint8_t* row = deep_ocean_mask_small.row(y);
            for (int x = ex0; x < ex1; ++x) {
                row[x] = 0;
            }
        }
        ++erased_count;
        if (out_used_reefs != nullptr) {
            out_used_reefs->push_back(det);
        }
    }
    return erased_count;
}

int apply_reef_rock_erasure_to_scene(const std::vector<BeachDetection>& raw_dets,
                                     int frame_w,
                                     int frame_h,
                                     CoastalSceneSegment& scene,
                                     const CoordMapper* mapper,
                                     float min_conf,
                                     int pad_px,
                                     std::vector<BeachDetection>* out_used_reefs) {
    if (frame_w <= 0 || frame_h <= 0 || raw_dets.empty()) {
        if (out_used_reefs != nullptr) {
            out_used_reefs->clear();
        }
        return 0;
    }

    const ImageView shoal_v = !scene.beach_shoal_mask_small.empty()
                                  ? scene.beach_shoal_mask_small.view()
                                  : scene.tidal_mask_small.view();
    std::vector<BeachDetection> used_reefs;
    int erased = 0;
    if (!scene.raw_deep_mask_small.empty()) {
        erased = erase_reef_rocks_from_deep_ocean(raw_dets, frame_w, frame_h, scene.raw_deep_mask_small,
                                                  shoal_v, min_conf, pad_px, /*require_near_water=*/true,
                                                  &used_reefs);
    }
    if (!scene.ocean.mask_small.empty()) {
        if (!used_reefs.empty()) {
            // 对已确认近海的同一批礁岩框同步从 ocean.mask_small 外扩 4px 擦除。
            (void)erase_reef_rocks_from_deep_ocean(used_reefs, frame_w, frame_h, scene.ocean.mask_small,
                                                   shoal_v, min_conf, pad_px, /*require_near_water=*/false,
                                                   nullptr);
        } else {
            erased = erase_reef_rocks_from_deep_ocean(raw_dets, frame_w, frame_h, scene.ocean.mask_small,
                                                      shoal_v, min_conf, pad_px, /*require_near_water=*/true,
                                                      &used_reefs);
        }
    }

    if (erased > 0) {
        const int mw = !scene.ocean.mask_small.empty() ? scene.ocean.mask_small.width() : scene.raw_deep_mask_small.width();
        const int mh = !scene.ocean.mask_small.empty() ? scene.ocean.mask_small.height() : scene.raw_deep_mask_small.height();
        const Image hud = build_hud_valid_mask_small(mw, mh, /*bazaar_layout=*/false, mapper);
        const int total_valid = std::max(1, count_nonzero(hud.view()));
        const double area_scale_720 = (1280.0 * 720.0) / std::max(1.0, static_cast<double>(mw) * static_cast<double>(mh));

        if (!scene.raw_deep_mask_small.empty()) {
            const int deep_px = count_nonzero(scene.raw_deep_mask_small.view());
            scene.raw_deep_ocean_ratio = static_cast<double>(deep_px) / static_cast<double>(total_valid);
            scene.ocean.strict_area_720 = static_cast<int>(std::lround(static_cast<double>(deep_px) * area_scale_720));
        }
        if (!scene.ocean.mask_small.empty()) {
            const int oc_px = count_nonzero(scene.ocean.mask_small.view());
            scene.ocean.ocean_ratio = static_cast<double>(oc_px) / static_cast<double>(total_valid);
            scene.ocean.ocean_area_720 = static_cast<int>(std::lround(static_cast<double>(oc_px) * area_scale_720));
        }
    }

    if (out_used_reefs != nullptr) {
        *out_used_reefs = std::move(used_reefs);
    }
    return erased;
}

std::optional<BeachDetection> verify_clawed_lobster_with_crop_detections(
    const BeachDetection& full_det,
    const std::vector<BeachDetection>& crop_dets,
    double frame_s,
    float min_verified_conf) {
    if (!is_beach_clawed_lobster(full_det.class_id)) {
        return std::nullopt;
    }

    const double s = std::max(0.25, frame_s);
    const double max_center_dist = std::max(full_det.width(), full_det.height()) * 1.25 + 48.0 * s;

    float best_crop_conf = 0.0f;
    const BeachDetection* best_match = nullptr;
    bool crop_saw_raised = false;

    for (const BeachDetection& cd : crop_dets) {
        if (!is_beach_clawed_lobster(cd.class_id)) {
            continue;
        }
        const double iou = common::box_iou(full_det, cd);
        const double dist = std::hypot(full_det.cx() - cd.cx(), full_det.cy() - cd.cy());
        if (iou < 0.12 && dist > max_center_dist) {
            continue;
        }
        if (cd.class_id == kBeachClassClawedLobsterRaised || cd.warning_class_id == kBeachClassClawedLobsterRaised) {
            crop_saw_raised = true;
        }
        if (cd.confidence > best_crop_conf) {
            best_crop_conf = cd.confidence;
            best_match = &cd;
        }
    }

    const float verified_conf = std::max(full_det.confidence, best_crop_conf);
    if (verified_conf < min_verified_conf) {
        return std::nullopt;
    }

    BeachDetection out = (best_match != nullptr && best_match->confidence > full_det.confidence) ? *best_match : full_det;
    out.confidence = verified_conf;
    if (crop_saw_raised || full_det.class_id == kBeachClassClawedLobsterRaised ||
        full_det.warning_class_id == kBeachClassClawedLobsterRaised) {
        out.warning_class_id = kBeachClassClawedLobsterRaised;
    }
    return out;
}

BeachTargetPlan filter_and_rank_beach_detections(const std::vector<BeachDetection>& raw_dets,
                                                 int frame_w,
                                                 int frame_h,
                                                 const ImageView& ocean_mask_small,
                                                 const ImageView& shoal_mask_small,
                                                 const ImageView& sand_mask_small,
                                                 const BeachFilterOptions& opts,
                                                 const ImageView& bgr_frame_for_crop,
                                                 const BeachDetectorAI* crop_det) {
    BeachTargetPlan plan{};
    plan.used_onnx_detector = true;
    if (frame_w <= 0 || frame_h <= 0) {
        return plan;
    }

    const double frame_s = std::max(0.25, std::min(static_cast<double>(frame_w) / 1280.0,
                                                   static_cast<double>(frame_h) / 720.0));
    const double player_x = static_cast<double>(frame_w) * 0.5;
    const double player_y = static_cast<double>(frame_h) * 0.58;
    const float track_conf = std::max(0.14f, opts.base_conf * 0.65f);

    for (const BeachDetection& raw : raw_dets) {
        if (raw.class_id < 0 || raw.class_id >= kBeachDetectorNumClasses) {
            continue;
        }
        // 10..13（龙虾/未知/其他/鱼影）忽略或不作赶海目标。
        if (is_beach_ignored_class(raw.class_id)) {
            continue;
        }
        // 14（礁岩）不作为采集目标，仅单独收集供深海掩膜 4px 擦除。
        if (raw.class_id == kBeachClassReefRock) {
            if (raw.confidence >= opts.reef_rock_conf) {
                plan.reef_rocks.push_back(raw);
            }
            continue;
        }

        // 判定目标是否落于水域/浅滩或干沙滩（兼顾目标中心与底缘贴地点）。
        const double gx = raw.cx();
        const double gy_mid = raw.cy();
        const double gy_bot = raw.y2 - 0.15 * raw.height();
        const bool in_water =
            sample_mask_near(ocean_mask_small, gx, gy_mid, frame_w, frame_h, 1) ||
            sample_mask_near(ocean_mask_small, gx, gy_bot, frame_w, frame_h, 1) ||
            sample_mask_near(shoal_mask_small, gx, gy_mid, frame_w, frame_h, 1) ||
            sample_mask_near(shoal_mask_small, gx, gy_bot, frame_w, frame_h, 1);
        const bool on_sand_exact = sample_mask_near(sand_mask_small, gx, gy_bot, frame_w, frame_h, 0);
        const bool on_ocean_exact = sample_mask_near(ocean_mask_small, gx, gy_bot, frame_w, frame_h, 0) ||
                                    sample_mask_near(shoal_mask_small, gx, gy_bot, frame_w, frame_h, 0);
        const bool in_dry_sand = !in_water || (on_sand_exact && !on_ocean_exact);

        BeachDetection cand = raw;
        if (is_beach_lobster_warning(cand.class_id)) {
            cand.warning_class_id = cand.class_id;
        }

        // 分层门槛严格对齐表 3.1：
        if (cand.class_id >= kBeachClassShrimp && cand.class_id <= kBeachClassSeaUrchin) {
            // 0..3 小海鲜：重追 >= 0.38，水域 >= 0.45，干沙滩 >= 0.72。
            const float thr = opts.rechase
                                  ? std::max(opts.small_rechase_conf, opts.base_conf)
                                  : (in_water ? std::max(opts.small_water_conf, opts.base_conf)
                                              : std::max(opts.small_dry_sand_conf, opts.base_conf));
            if (cand.confidence < thr) {
                continue;
            }
        } else if (cand.class_id == kBeachClassShell) {
            // 4 贝壳：干沙滩易有装饰性假贝壳，必须 >= max(0.75, base)；水域内沿用小海鲜水域门槛。
            const float thr = in_dry_sand ? std::max(opts.shell_dry_sand_conf, opts.base_conf)
                                          : std::max(opts.small_water_conf, opts.base_conf);
            if (cand.confidence < thr) {
                continue;
            }
        } else if (is_beach_langoustine(cand.class_id)) {
            // 5..6 海螯虾：基础 >= base(0.25)；正面 6 observe 校验 >= max(0.35, base) 并带预警。
            const float thr = (cand.class_id == kBeachClassLangoustineFront && opts.observe_mode)
                                  ? std::max(opts.langoustine_observe_conf, opts.base_conf)
                                  : opts.base_conf;
            if (cand.confidence < thr) {
                continue;
            }
        } else if (is_beach_clawed_lobster(cand.class_id)) {
            // 7..9 螯龙虾：基础 >= base(0.25)；远距框经 beach_crop_det (512x512) 复核 max(full, crop) >= 0.40。
            if (cand.confidence < opts.base_conf) {
                continue;
            }
            const double dist_px = std::hypot(cand.cx() - player_x, cand.cy() - player_y);
            const bool is_remote = opts.force_crop_verify ||
                                   (dist_px > opts.remote_lobster_dist_px_720 * frame_s) ||
                                   (cand.width() < opts.remote_lobster_max_box_w_720 * frame_s);
            if (is_remote) {
                if (crop_det != nullptr && crop_det->ready() && !bgr_frame_for_crop.empty()) {
                    const Point center{
                        static_cast<int>(std::lround(cand.cx())),
                        static_cast<int>(std::lround(cand.cy())),
                    };
                    const auto crop_dets = crop_det->detect_crop(
                        bgr_frame_for_crop, center, opts.crop_verify_size, track_conf, BeachDetectorAI::kDefaultNmsIou);
                    const auto verified = verify_clawed_lobster_with_crop_detections(
                        cand, crop_dets, frame_s, opts.lobster_crop_verified_conf);
                    if (!verified.has_value()) {
                        continue;
                    }
                    cand = *verified;
                } else if (cand.confidence < opts.lobster_crop_verified_conf) {
                    // 无裁窗模型可复核时，远距低分 (<0.40) 保守拒收，防远景礁石误认螯龙虾。
                    continue;
                }
            }
        } else {
            continue;
        }

        plan.targets.push_back(cand);
    }

    // 按价值分层（螯龙虾 > 海螯虾 > 小海鲜/贝壳）+ 距离角色由近及远 + 置信度降序排序。
    std::stable_sort(plan.targets.begin(), plan.targets.end(), [&](const BeachDetection& a, const BeachDetection& b) {
        const int ta = static_cast<int>(beach_target_tier(a.class_id));
        const int tb = static_cast<int>(beach_target_tier(b.class_id));
        if (ta != tb) return ta > tb;
        const double da = std::hypot(a.cx() - player_x, a.cy() - player_y);
        const double db = std::hypot(b.cx() - player_x, b.cy() - player_y);
        if (std::abs(da - db) > 24.0 * frame_s) return da < db;
        return a.confidence > b.confidence;
    });

    // 仅对距角色 <= lobster_warning_max_dist_px_720 (默认 280px@720p) 的 {6, 9} 警戒框触发近身停步等待，
    // 远景边缘低分警戒框绝不锁死赶海行进。
    const double max_warn_dist_px = std::max(0.0, opts.lobster_warning_max_dist_px_720) * frame_s;
    double best_warn_dist_px = 1e18;
    for (const BeachDetection& t : plan.targets) {
        if (!t.has_warning()) {
            continue;
        }
        const double dist_px = std::hypot(t.cx() - player_x, t.cy() - player_y);
        if (dist_px <= max_warn_dist_px && dist_px < best_warn_dist_px) {
            best_warn_dist_px = dist_px;
            plan.has_lobster_warning = true;
            plan.active_warning = t;
            plan.active_warning_dist_px_720 = dist_px / frame_s;
        }
    }
    return plan;
}

bool LobsterWarningPauseGuard::should_pause(double now_s,
                                            bool has_near_warning,
                                            bool* out_just_timed_out) noexcept {
    if (out_just_timed_out != nullptr) {
        *out_just_timed_out = false;
    }
    if (now_s < cooldown_until_s) {
        waiting = false;
        return false;
    }
    if (!has_near_warning) {
        waiting = false;
        return false;
    }
    if (!waiting) {
        waiting = true;
        wait_start_s = now_s;
        return true;
    }
    const double limit_s = std::max(0.0, max_wait_s);
    if ((now_s - wait_start_s) >= limit_s) {
        waiting = false;
        cooldown_until_s = now_s + std::max(0.0, bypass_cooldown_s);
        if (out_just_timed_out != nullptr) {
            *out_just_timed_out = true;
        }
        return false;
    }
    return true;
}

void LobsterWarningPauseGuard::reset() noexcept {
    waiting = false;
    wait_start_s = 0.0;
    cooldown_until_s = -1e9;
}

BeachTargetPlan evaluate_beachcombing_frame(const ImageView& frame_bgr,
                                            CoastalSceneSegment& scene,
                                            const BeachDetectorAI* full_det,
                                            const BeachDetectorAI* crop_det,
                                            const CoordMapper* mapper,
                                            const BeachFilterOptions& opts) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return {};
    }
    // 赶海检测器未就绪时 100% 无缝回退现有 LAB 显著度 detect_beach_collectibles。
    if (full_det == nullptr || !full_det->ready()) {
        BeachTargetPlan fb{};
        fb.used_onnx_detector = false;
        fb.lab_fallback = detect_beach_collectibles(frame_bgr, scene.ocean.mask_small.view());
        return fb;
    }

    const auto raw_dets = full_det->detect(frame_bgr, opts.base_conf, BeachDetectorAI::kDefaultNmsIou);
    std::vector<BeachDetection> used_reefs;
    const int erased = apply_reef_rock_erasure_to_scene(
        raw_dets, frame_bgr.width(), frame_bgr.height(), scene, mapper,
        opts.reef_rock_conf, opts.reef_erase_pad_px, &used_reefs);

    BeachTargetPlan plan = filter_and_rank_beach_detections(
        raw_dets,
        frame_bgr.width(),
        frame_bgr.height(),
        scene.ocean.mask_small.view(),
        !scene.beach_shoal_mask_small.empty() ? scene.beach_shoal_mask_small.view() : scene.tidal_mask_small.view(),
        scene.beach_sand_mask_small.view(),
        opts,
        frame_bgr,
        crop_det);
    plan.reef_rocks = std::move(used_reefs);
    plan.reef_rocks_erased = erased;
    return plan;
}

namespace {

std::vector<OcrHit> run_readonly_ocr_clamped(const ImageView& frame_bgr,
                                             const Rect& roi,
                                             const BeachReadOnlyOcrFn& ocr_fn) {
    if (!ocr_fn || frame_bgr.empty() || roi.empty()) {
        return {};
    }
    const Rect clamped = roi.clamped(frame_bgr.width(), frame_bgr.height());
    if (clamped.empty()) {
        return {};
    }
    return ocr_fn(frame_bgr, clamped);
}

std::string ascii_letters_lower(const std::vector<OcrHit>& hits) {
    std::string out;
    for (const auto& h : hits) {
        for (unsigned char c : h.text) {
            if (c >= 'A' && c <= 'Z') {
                out.push_back(static_cast<char>(c - 'A' + 'a'));
            } else if (c >= 'a' && c <= 'z') {
                out.push_back(static_cast<char>(c));
            }
        }
    }
    return out;
}

bool has_any_substring(std::string_view haystack, std::initializer_list<std::string_view> needles) noexcept {
    for (std::string_view n : needles) {
        if (!n.empty() && haystack.find(n) != std::string_view::npos) {
            return true;
        }
    }
    return false;
}

bool has_unsafe_overlay_texts(const std::vector<std::string>& texts,
                              const perception::UiLexicon& lexicon) {
    if (texts.empty()) {
        return false;
    }
    return has_blocking_overlay_forbid_texts(texts) ||
           lexicon.has_payment_or_forbid_risk(texts) ||
           lexicon.has_exit_forbid(texts);
}

bool has_guide_confirm_line(const std::vector<std::string>& prompt_texts,
                            const std::vector<std::string>& all_texts,
                            const perception::UiLexicon& lexicon) {
    const bool has_ctx = lexicon.has_guide_modal_context(all_texts);
    for (const auto& line : prompt_texts) {
        if (lexicon.is_guide_modal_button(line, has_ctx)) {
            return true;
        }
    }
    return false;
}

} // namespace

bool matches_friendship_completion_popup(const ImageView& frame_bgr,
                                         const CoordMapper& mapper,
                                         const BeachReadOnlyOcrFn& ocr_fn) {
    if (!ocr_fn || frame_bgr.empty()) {
        return false;
    }
    const auto title_hits =
        run_readonly_ocr_clamped(frame_bgr, mapper.map_roi(kBeachFriendshipTitleRoiSpec), ocr_fn);
    if (title_hits.empty()) {
        return false;
    }
    const std::string title_letters = ascii_letters_lower(title_hits);
    const std::vector<std::string> title_texts = perception::extract_ocr_texts(title_hits);
    const bool en_title =
        has_any_substring(title_letters, {"yourenowfriends", "youarenowfriends"});
    bool zh_title = false;
    for (const auto& t : title_texts) {
        if (t.find("成为好友") != std::string::npos || t.find("互为好友") != std::string::npos) {
            zh_title = true;
            break;
        }
    }
    if (!en_title && !zh_title) {
        return false;
    }

    const auto prompt_hits =
        run_readonly_ocr_clamped(frame_bgr, mapper.map_roi(kBeachFriendshipPromptRoiSpec), ocr_fn);
    if (prompt_hits.empty()) {
        return false;
    }
    const std::string footer_letters = ascii_letters_lower(prompt_hits);
    if (has_any_substring(footer_letters, {"clickanywheretoclose", "tapanywheretoclose"})) {
        return true;
    }
    const std::vector<std::string> footer_texts = perception::extract_ocr_texts(prompt_hits);
    const perception::UiLexicon& lexicon = perception::default_ui_lexicon();
    return lexicon.contains_any(footer_texts, perception::LexiconCategory::BlankClosePrompt) ||
           lexicon.contains_any(footer_texts, perception::LexiconCategory::BlockingOverlayPrompt);
}

bool confirm_beach_blocking_popup(const ImageView& frame_bgr,
                                  const CoordMapper& mapper,
                                  const BeachReadOnlyOcrFn& ocr_fn,
                                  std::optional<std::string_view> cue) {
    if (frame_bgr.empty()) {
        return false;
    }
    const std::optional<std::string_view> detected_cue =
        cue.has_value() ? cue : blocking_popup_cue(frame_bgr, mapper);
    if (!detected_cue.has_value() || detected_cue->empty()) {
        return false;
    }
    if (*detected_cue == "友邻来电") {
        return true;
    }
    if (!ocr_fn) {
        return false;
    }

    const perception::UiLexicon& lexicon = perception::default_ui_lexicon();

    if (*detected_cue == "好友完成星标") {
        return matches_friendship_completion_popup(frame_bgr, mapper, ocr_fn);
    }

    if (*detected_cue == "友邻摘要") {
        const auto modal_hits = run_readonly_ocr_clamped(frame_bgr, mapper.roi("blocking_modal"), ocr_fn);
        const auto prompt_hits = run_readonly_ocr_clamped(frame_bgr, mapper.roi("blocking_prompt"), ocr_fn);
        const std::vector<std::string> modal_texts = perception::extract_ocr_texts(modal_hits);
        const std::vector<std::string> prompt_texts = perception::extract_ocr_texts(prompt_hits);
        std::vector<std::string> texts;
        texts.reserve(modal_texts.size() + prompt_texts.size());
        texts.insert(texts.end(), modal_texts.begin(), modal_texts.end());
        texts.insert(texts.end(), prompt_texts.begin(), prompt_texts.end());

        if (lexicon.is_friend_summary(texts) ||
            has_unsafe_overlay_texts(texts, lexicon) ||
            has_guide_confirm_line(prompt_texts, texts, lexicon)) {
            return true;
        }
        const auto title_hits =
            run_readonly_ocr_clamped(frame_bgr, mapper.map_roi(kFriendSummaryTitleRoiSpec), ocr_fn);
        const std::vector<std::string> title_texts = perception::extract_ocr_texts(title_hits);
        texts.insert(texts.end(), title_texts.begin(), title_texts.end());
        return lexicon.is_friend_summary(texts) || has_unsafe_overlay_texts(texts, lexicon);
    }

    if (*detected_cue == "功能引导按钮") {
        const auto prompt_hits = run_readonly_ocr_clamped(frame_bgr, mapper.roi("blocking_prompt"), ocr_fn);
        const auto modal_hits = run_readonly_ocr_clamped(frame_bgr, mapper.roi("blocking_modal"), ocr_fn);
        const std::vector<std::string> prompt_texts = perception::extract_ocr_texts(prompt_hits);
        const std::vector<std::string> modal_texts = perception::extract_ocr_texts(modal_hits);
        std::vector<std::string> texts;
        texts.reserve(prompt_texts.size() + modal_texts.size());
        texts.insert(texts.end(), prompt_texts.begin(), prompt_texts.end());
        texts.insert(texts.end(), modal_texts.begin(), modal_texts.end());

        if (has_unsafe_overlay_texts(texts, lexicon) || lexicon.is_friend_summary(texts)) {
            return true;
        }
        if (has_guide_confirm_line(prompt_texts, texts, lexicon) ||
            has_guide_confirm_line(modal_texts, texts, lexicon)) {
            return true;
        }
        if (lexicon.is_monthly_card_overlay(texts) ||
            is_daily_card_overlay_texts(texts) ||
            lexicon.evaluate_battle_pass(texts).is_battle_pass ||
            lexicon.contains_any(prompt_texts, perception::LexiconCategory::BlockingOverlayPrompt) ||
            lexicon.contains_any(modal_texts, perception::LexiconCategory::BlockingOverlayTitle) ||
            lexicon.contains_any(texts, perception::LexiconCategory::BlankClosePrompt)) {
            return true;
        }
        return false;
    }

    return false;
}

BeachPopupBlockGuard::BeachPopupBlockGuard(double false_positive_cooldown_s) noexcept
    : cooldown_s_(std::isfinite(false_positive_cooldown_s) ? std::max(0.0, false_positive_cooldown_s)
                                                           : kDefaultFalsePositiveCooldownS) {}

BeachPopupCheckResult BeachPopupBlockGuard::evaluate(
    const ImageView& frame_bgr,
    const CoordMapper& mapper,
    double now_s,
    const BeachReadOnlyOcrFn& ocr_fn,
    std::optional<std::string_view> visual_cue_override) {
    BeachPopupCheckResult out{};
    if (frame_bgr.empty()) {
        last_popup_cue_.clear();
        return out;
    }

    std::optional<std::string_view> cue;
    if (visual_cue_override.has_value()) {
        if (!visual_cue_override->empty()) {
            cue = *visual_cue_override;
        }
    } else {
        if (detect_incoming_call_popup(frame_bgr, mapper).has_value()) {
            out.blocked = true;
            out.cue = "友邻来电";
            return out;
        }
        cue = blocking_popup_cue(frame_bgr, mapper);
    }

    if (!cue.has_value() || cue->empty()) {
        last_popup_cue_.clear();
        return out;
    }
    out.cue.assign(*cue);

    if (*cue == "友邻来电") {
        out.blocked = true;
        return out;
    }

    // 同类视觉误报（如首次捕获特写角色帽饰星标）在冷却期内节流跳过重复 OCR，保持追击与巡逻帧率。
    if (*cue == last_popup_cue_ && std::isfinite(now_s) && now_s < next_popup_ocr_at_s_) {
        out.throttled = true;
        return out;
    }

    out.ocr_invoked = true;
    if (confirm_beach_blocking_popup(frame_bgr, mapper, ocr_fn, cue)) {
        out.blocked = true;
        return out;
    }

    last_popup_cue_.assign(*cue);
    if (std::isfinite(now_s)) {
        next_popup_ocr_at_s_ = now_s + cooldown_s_;
    }
    return out;
}

void BeachPopupBlockGuard::reset() noexcept {
    last_popup_cue_.clear();
    next_popup_ocr_at_s_ = -1e9;
}

} // namespace petit
