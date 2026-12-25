#include "pond_inner_bank_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

#include "petit/pond.hpp"
#include "../pond_cast_recovery_guards.hpp"

namespace petit {

using namespace inner_bank_detail;

bool InnerBankRoute::anticipate(const std::vector<FishShadow>& fishes,
                                double now_s,
                                double scale) noexcept {
    if (inward == 0) return now_s < careful_until_s;
    const double inv_s = 1.0 / std::max(0.25, scale);
    const double sign = (inward > 0) ? -1.0 : 1.0;
    for (const auto& f : fishes) {
        const double cx = static_cast<double>(f.cx) * inv_s;
        const double cy = static_cast<double>(f.cy) * inv_s;
        const double dist = std::hypot(cx - 640.0, cy - 450.0);
        if ((cx - 640.0) * sign >= -65.0 && cy >= 65.0 && cy < 560.0 && dist < 570.0 &&
            f.peak_contrast >= 32.0) {
            careful_until_s = now_s + 1.45;
            break;
        }
    }
    return now_s < careful_until_s;
}

double InnerBankRoute::backstep_seconds(const FishShadow& fish,
                                        double now_s,
                                        double scale) noexcept {
    const double cy720 = static_cast<double>(fish.cy) / std::max(0.25, scale);
    if (cy720 < 540.0 || (now_s - last_reverse_s) < 4.0) return 0.0;
    last_reverse_s = now_s;
    return std::clamp((cy720 - 440.0) / 305.0 + 0.06, 0.32, 0.74);
}

InnerBankPlan InnerBankRoute::plan(const ImageView& water_mask,
                                   const CoordMapper& mapper,
                                   double current_heading,
                                   bool focus_side) {
    InnerBankPlan out;
    out.observation.status = RouteStatus::Lost;
    out.observation.heading = current_heading;
    out.observation.angle = current_heading;
    out.observation.feet = route_feet(mapper);
    rejoin_dx_720 = 0;

    if (water_mask.empty()) {
        out.fallback_reason = "water_mask_missing";
        return out;
    }
    auto bank = InnerBankGeometry::build(water_mask, inward, focus_side);
    if (!bank) {
        out.fallback_reason = "inner_bank_geometry_unavailable";
        return out;
    }

    // 误入塘间岔路恢复：角色脚下在导航桥接带内但真实水面为干地时，检查向内圈回归路径是否全干地。
    if (bank->steering.row(kInnerBankFeetY)[kInnerBankCenterX] != 0 &&
        bank->raw_water.row(kInnerBankFeetY)[kInnerBankCenterX] == 0) {
        int mainland_offset = -1;
        for (int x = kInnerBankCenterX; x < kGridW; ++x) {
            if (bank->steering.row(kInnerBankFeetY)[x] == 0) {
                mainland_offset = x - kInnerBankCenterX - 1;
                break;
            }
        }
        if (mainland_offset > kInnerBankOffsetCells) {
            const int step = std::min(36, mainland_offset + 10);
            bool dry_strip = true;
            const int x_end = std::min(kGridW - 1, kInnerBankCenterX + step);
            for (int y = std::max(0, kInnerBankFeetY - 2);
                 y <= std::min(kGridH - 1, kInnerBankFeetY + 2) && dry_strip; ++y) {
                const std::uint8_t* wrow = bank->raw_water.row(y);
                for (int x = kInnerBankCenterX; x <= x_end; ++x) {
                    if (wrow[x] != 0) {
                        dry_strip = false;
                        break;
                    }
                }
            }
            if (dry_strip) {
                inward = bank->inward;
                rejoin_dx_720 = bank->inward * step * kInnerBankScale;
                out.rejoin_dx_720 = rejoin_dx_720;
                out.fallback_reason = "junction_rejoin_required";
                return out;
            }
        }
        out.fallback_reason = "in_divider_no_dry_rejoin";
        return out;
    }

    auto path = bank->trace(kInnerBankCenterY, kInnerBankOffsetCells * kInnerBankScale);
    if (path.empty()) {
        out.fallback_reason = "no_reachable_inner_contour";
        return out;
    }
    path = InnerBankGeometry::visible_arc(path);
    if (path.size() < 12) {
        out.fallback_reason = "visible_arc_too_short";
        return out;
    }

    const double closest_small = std::hypot(static_cast<double>(path[0].x - kInnerBankCenterX),
                                            static_cast<double>(path[0].y - kInnerBankCenterY));
    std::vector<double> lengths(path.size(), 0.0);
    for (std::size_t i = 1; i < path.size(); ++i) {
        lengths[i] = lengths[i - 1] +
                     std::hypot(static_cast<double>(path[i].x - path[i - 1].x),
                                static_cast<double>(path[i].y - path[i - 1].y)) *
                         kInnerBankScale;
    }
    auto sample_at = [&](double lookahead_720) -> Point {
        std::size_t idx = path.size() - 1;
        for (std::size_t i = 0; i < lengths.size(); ++i) {
            if (lengths[i] >= lookahead_720) {
                idx = std::min(path.size() - 1, i + 1);
                break;
            }
        }
        return bank->screen_xy_720(path[idx]);
    };

    const Point seed_720 = bank->screen_xy_720(path[0]);
    const Point near_720 = sample_at(138.0);
    const Point far_720 = sample_at(295.0);

    auto bearing_from_center = [](Point p) -> double {
        return std::atan2(static_cast<double>(p.x - kInnerBankCenterX * kInnerBankScale),
                          static_cast<double>(kInnerBankCenterY * kInnerBankScale - p.y)) *
               180.0 / kPi;
    };
    double bearing_deg = bearing_from_center(near_720);
    const double preview_deg = bearing_from_center(far_720);

    // 抛竿后背对岸线时沿有向切线原地回正，不把角色拉向草刺。
    if (bearing_deg * static_cast<double>(bank->inward) < -62.0 || std::abs(bearing_deg) > 141.0) {
        const double seed_to_near = std::hypot(static_cast<double>(near_720.x - seed_720.x),
                                               static_cast<double>(near_720.y - seed_720.y));
        if (inward == 0 || realignments >= kInnerBankMaxRealignments || seed_to_near < 110.0) {
            out.fallback_reason = "inner_bank_misaligned";
            return out;
        }
        const double tangent_deg =
            std::atan2(static_cast<double>(near_720.x - seed_720.x),
                       static_cast<double>(seed_720.y - near_720.y)) *
            180.0 / kPi;
        ++realignments;
        advance_once = true;
        out.realigning = true;
        bearing_deg = tangent_deg;
    } else {
        inward = bank->inward;
        realignments = 0;
        attempts = 0;
    }

    const double s = std::max(0.25, mapper.scale());
    out.near_xy_720 = near_720;
    out.far_xy_720 = far_720;
    out.bearing_deg = bearing_deg;
    out.preview_bearing_deg = preview_deg;
    out.reach_px_720 = lengths.back();
    out.dist_to_line_px_720 = closest_small * kInnerBankScale;

    // 屏幕弧度：上方 (-pi/2) + bearing_deg 偏转。
    const double screen_angle = std::remainder(-kPi * 0.5 + bearing_deg * kPi / 180.0, 2.0 * kPi);
    out.observation.status = RouteStatus::Follow;
    out.observation.angle = screen_angle;
    out.observation.heading = current_heading;
    out.observation.bend = (std::abs(bearing_deg) >= 26.0 || std::abs(preview_deg) >= 38.0 || out.realigning);
    out.observation.nearest = Point{
        static_cast<int>(std::lround(seed_720.x * s)),
        static_cast<int>(std::lround(seed_720.y * s)),
    };
    return out;
}

double compute_inner_bank_pivot_dx_720(double bearing_deg, double deg_per_px_720) noexcept {
    if (!std::isfinite(bearing_deg)) return 0.0;
    const double dpp = (std::isfinite(deg_per_px_720) && deg_per_px_720 >= 0.05) ? deg_per_px_720 : 0.48;
    return std::clamp(bearing_deg / dpp, -240.0, 240.0);
}

void InnerBankTurnGuard::reset() noexcept {
    turns = 0;
    walk_streak = 0;
    last_dx_720 = 0.0;
    reversals = 0;
    missing_search_step = 0;
    last_pivot_dx_720.reset();
}

void InnerBankTurnGuard::reset_search() noexcept {
    missing_search_step = 0;
    last_pivot_dx_720.reset();
}

double InnerBankTurnGuard::next_missing_search_dx_720(int inward, double deg_per_px_720) noexcept {
    if (missing_search_step == 0 && last_pivot_dx_720.has_value()) {
        const double peek = std::clamp(-std::round(*last_pivot_dx_720 * 0.5),
                                       -static_cast<double>(kInnerBankLockedSweepMaxDx720),
                                       static_cast<double>(kInnerBankLockedSweepMaxDx720));
        ++missing_search_step;
        return peek;
    }
    static constexpr std::array<int, 8> kSectorSteps = {1, 1, -2, -1, 2, 1, -2, -1};
    const int idx = std::min(missing_search_step, static_cast<int>(kSectorSteps.size()) - 1);
    const double dpp = (std::isfinite(deg_per_px_720) && deg_per_px_720 >= 0.05) ? deg_per_px_720 : 0.48;
    const double base_step = std::clamp(std::round(18.0 / dpp), 140.0, 240.0);
    double peek = static_cast<double>(kSectorSteps[static_cast<std::size_t>(idx)]) * base_step;
    if (inward > 0) {
        peek = -peek;
    }
    ++missing_search_step;
    return peek;
}

InnerBankTurnDecision InnerBankTurnGuard::record_turn(double raw_dx_720,
                                                      int inward,
                                                      bool after_pause) noexcept {
    InnerBankTurnDecision dec{};
    ++turns;
    if (turns > kInnerBankRepitchTurns + kInnerBankMaxNonProgressSearchTicks) {
        dec.action = InnerBankTurnAction::BankLost;
        return dec;
    }
    const bool was_locked = side_locked();
    if (inward != 0 && !was_locked) {
        // 仅统计原地连续大幅反向转动，排除正常过弯与暂停后转向。
        const double turn =
            (std::abs(raw_dx_720) >= static_cast<double>(kInnerBankLargeTurnDx720)) ? raw_dx_720 : 0.0;
        if (walk_streak == 0 && !after_pause && (turn * last_dx_720) < 0.0) {
            ++reversals;
        } else {
            reversals = 0;
        }
        last_dx_720 = turn;
        dec.newly_locked = (!was_locked && side_locked());
    }
    walk_streak = 0;
    if (turns == kInnerBankRepitchTurns) {
        last_pivot_dx_720.reset();
        missing_search_step = 0;
        dec.action = InnerBankTurnAction::Repitch;
        return dec;
    }
    double eff_dx = raw_dx_720;
    if (side_locked() && inward != 0 && (static_cast<double>(inward) * eff_dx) > 0.0) {
        // 锁侧恢复期屏蔽向岛侧的反向摆头，改为朝原水侧小幅回看后再重规划。
        eff_dx = -static_cast<double>(inward) *
                 std::min(std::abs(eff_dx), static_cast<double>(kInnerBankLockedSweepMaxDx720));
        dec.clamped_to_water_side = true;
    }
    dec.action = InnerBankTurnAction::Turn;
    dec.effective_dx_720 = eff_dx;
    return dec;
}

void InnerBankTurnGuard::record_forward_step() noexcept {
    if (turns > 0) {
        ++walk_streak;
        if (walk_streak >= kInnerBankResumeSteps) {
            reset();
        }
    }
}

InnerBankSnowRecheckResult recheck_inner_bank_snow_shore(
    const ImageView& frame,
    int expected_inward,
    const CoordMapper& mapper,
    double current_heading,
    const InnerBankVerifierWaterFn& verifier_water_fn) {
    InnerBankSnowRecheckResult res{};
    if (frame.empty() || (expected_inward != 1 && expected_inward != -1)) {
        return res;
    }
    Image verifier_mask;
    if (verifier_water_fn) {
        auto opt = verifier_water_fn(frame);
        if (!opt.has_value() || opt->empty() || opt->channels() != 1) {
            return res;
        }
        verifier_mask = std::move(*opt);
    } else {
        const RiverSegmentResult cv_water = segment_river_water(frame);
        if (cv_water.mask_small.empty() || cv_water.mask_small.channels() != 1) {
            return res;
        }
        verifier_mask = cv_water.mask_small.clone();
    }
    const int w = verifier_mask.width();
    const int h = verifier_mask.height();
    if (w <= 0 || h <= 0) {
        return res;
    }
    int nz = 0;
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = verifier_mask.row(y);
        for (int x = 0; x < w; ++x) {
            if (row[x] != 0) ++nz;
        }
    }
    const double water_px_720 =
        static_cast<double>(nz) * (1280.0 * 720.0) / (static_cast<double>(w) * static_cast<double>(h));
    if (water_px_720 < static_cast<double>(kInnerBankSnowVerifierMinWaterPx720)) {
        return res;
    }
    if (!is_inner_bank_island_side_dry(verifier_mask.view(), expected_inward)) {
        return res;
    }
    // 使用无预置方向的全新 InnerBankRoute 独立复核：既确认同一水岸方向，也杜绝篡改主巡逻方向或诱发跨岔路。
    InnerBankRoute probe{};
    InnerBankPlan plan = probe.plan(verifier_mask.view(), mapper, current_heading, /*focus_side=*/false);
    if (plan.observation.status != RouteStatus::Follow ||
        probe.inward != expected_inward ||
        plan.dist_to_line_px_720 > kInnerBankSnowRecheckMaxDistPx720 ||
        plan.reach_px_720 < kInnerBankSnowRecheckMinReachPx720) {
        return res;
    }
    res.plan = std::move(plan);
    res.verified = true;
    return res;
}

std::vector<FishShadow> order_fish_along_inner_bank(const std::vector<FishShadow>& candidates,
                                                    const ImageView& water_mask,
                                                    Size frame_size,
                                                    int inward_sign,
                                                    std::string_view quality,
                                                    double scale) {
    if (candidates.size() < 2) return candidates;
    const auto lane = build_bank_lane(water_mask, inward_sign);
    const bool gold_first = is_gold_priority_quality(quality);
    const double inv_s = 1.0 / std::max(0.25, scale);

    struct Keyed {
        bool non_gold_penalty;
        double along_key;
        double neg_cy;
        std::size_t orig_idx;
    };
    std::vector<Keyed> keyed;
    keyed.reserve(candidates.size());
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        const auto& f = candidates[i];
        const bool penalty = gold_first && !f.is_gold;
        const double cy720 = static_cast<double>(f.cy) * inv_s;
        double along = (450.0 - cy720) / 12.0;
        if (lane.has_value()) {
            if (const auto idx = bank_index_for_fish(f, water_mask, frame_size, *lane, 0.0, 0.0, scale)) {
                along = static_cast<double>(static_cast<std::ptrdiff_t>(*idx) -
                                            static_cast<std::ptrdiff_t>(lane->start_idx));
            }
        }
        keyed.push_back(Keyed{penalty, along, -cy720, i});
    }
    std::sort(keyed.begin(), keyed.end(), [](const Keyed& a, const Keyed& b) {
        if (a.non_gold_penalty != b.non_gold_penalty) return !a.non_gold_penalty;
        if (a.along_key != b.along_key) return a.along_key < b.along_key;
        if (a.neg_cy != b.neg_cy) return a.neg_cy < b.neg_cy;
        return a.orig_idx < b.orig_idx;
    });
    std::vector<FishShadow> out;
    out.reserve(candidates.size());
    for (const auto& k : keyed) {
        out.push_back(candidates[k.orig_idx]);
    }
    return out;
}

std::vector<FishShadow> select_inner_bank_targets(const std::vector<FishShadow>& eligible,
                                                  const ImageView& water_mask,
                                                  Size frame_size,
                                                  int inward_sign,
                                                  std::string_view quality,
                                                  bool tracking,
                                                  double scale) {
    if (water_mask.empty()) return {};
    const double s = std::max(0.25, scale);
    const double inv_s = 1.0 / s;
    const Point feet{
        static_cast<int>(std::lround(640.0 * s)),
        static_cast<int>(std::lround(450.0 * s)),
    };
    std::vector<FishShadow> candidates;
    for (const auto& f : eligible) {
        if (!fish_matches_quality(f, quality)) continue;
        const double dist = fish_dist_720(f, s);
        const double cy720 = static_cast<double>(f.cy) * inv_s;
        if (dist > (tracking ? kInnerBankTrackDistPx720 : kInnerBankFishMaxDistPx720)) continue;
        if (!tracking && ((cy720 < 215.0 && !close_ahead_720(f, s)) || (cy720 < 290.0 && dist > 475.0))) {
            continue;
        }
        if (tracking && cy720 < 165.0) continue;
        if (detail::pond_has_single_shore(water_mask, frame_size, feet, Point{f.cx, f.cy}, s)) {
            candidates.push_back(f);
        }
    }
    return order_fish_along_inner_bank(candidates, water_mask, frame_size, inward_sign, quality, s);
}

bool inner_bank_cast_in_range(const FishShadow& fish,
                              const ImageView& water_mask,
                              Size frame_size,
                              double scale) {
    if (water_mask.empty()) return false;
    const double s = std::max(0.25, scale);
    const double inv_s = 1.0 / s;
    const double cy720 = static_cast<double>(fish.cy) * inv_s;
    const double dist = fish_dist_720(fish, s);
    const Point feet{
        static_cast<int>(std::lround(640.0 * s)),
        static_cast<int>(std::lround(450.0 * s)),
    };
    if (close_ahead_720(fish, s) || (cy720 >= 300.0 && dist <= kInnerBankLowerReadyMaxDistPx720)) {
        return detail::pond_has_single_shore(water_mask, frame_size, feet, Point{fish.cx, fish.cy}, s);
    }
    return cy720 >= 215.0 && dist <= kInnerBankReadyMaxDistPx720 &&
           detail::pond_has_single_shore(water_mask, frame_size, feet, Point{fish.cx, fish.cy}, s);
}

std::optional<BankPosition> compute_inner_bank_position(const FishShadow& fish,
                                                        const ImageView& water_mask,
                                                        Size frame_size,
                                                        int inward_sign,
                                                        double vx_720,
                                                        double vy_720,
                                                        double scale) {
    const auto lane = build_bank_lane(water_mask, inward_sign);
    if (!lane) return std::nullopt;
    const auto idx_opt = bank_index_for_fish(fish, water_mask, frame_size, *lane, vx_720, vy_720, scale);
    if (!idx_opt) return std::nullopt;

    const std::size_t idx = *idx_opt;
    const std::size_t start = lane->start_idx;
    const Point origin = lane->origin_720;
    const Point target_pt = lane->pts_720[idx];
    const double inv_s = 1.0 / std::max(0.25, scale);
    const double fx = static_cast<double>(fish.cx) * inv_s;
    const double fy = static_cast<double>(fish.cy) * inv_s;

    if (idx < start && std::abs(fy - origin.y) <= 60.0 && std::abs(fx - origin.x) >= 145.0 &&
        std::hypot(static_cast<double>(origin.x - lane->pts_720[start].x),
                   static_cast<double>(origin.y - lane->pts_720[start].y)) < 85.0 &&
        inner_bank_cast_in_range(fish, water_mask, frame_size, scale)) {
        BankPosition stay;
        stay.path_720 = {origin, lane->pts_720[start]};
        return stay;
    }

    std::vector<Point> path;
    path.push_back(origin);
    if (idx >= start) {
        for (std::size_t i = start; i <= idx; ++i) path.push_back(lane->pts_720[i]);
    } else {
        for (std::size_t i = start + 1; i-- > idx;) path.push_back(lane->pts_720[i]);
    }

    const std::size_t step_diff = (idx >= start) ? (idx - start) : (start - idx);
    if (step_diff <= 7 && inner_bank_cast_in_range(fish, water_mask, frame_size, scale)) {
        const double d_orig_pt = std::hypot(static_cast<double>(origin.x - target_pt.x),
                                            static_cast<double>(origin.y - target_pt.y));
        const double d_orig_fish = std::hypot(origin.x - fx, origin.y - fy);
        const double d_pt_fish = std::hypot(target_pt.x - fx, target_pt.y - fy);
        if ((step_diff <= 3 && d_orig_pt < 85.0) || (d_orig_fish - d_pt_fish < 10.0)) {
            BankPosition stay;
            stay.path_720 = std::move(path);
            return stay;
        }
    }
    return compute_safe_stride(path, lane->ground_small, &fish, scale);
}

std::optional<BankPosition> plan_inner_bank_scan_behind(const ImageView& water_mask,
                                                        int inward_sign) {
    const auto lane = build_bank_lane(water_mask, inward_sign);
    if (!lane) return std::nullopt;
    std::vector<Point> arc;
    for (std::size_t i = lane->start_idx + 1; i-- > 0 && arc.size() < 13;) {
        arc.push_back(lane->pts_720[i]);
    }
    if (arc.size() < 6) return std::nullopt;
    if (std::hypot(static_cast<double>(arc[0].x - lane->origin_720.x),
                   static_cast<double>(arc[0].y - lane->origin_720.y)) > 100.0) {
        return std::nullopt;
    }

    std::vector<Point> shifted;
    shifted.reserve(arc.size());
    shifted.push_back(lane->origin_720);
    for (std::size_t i = 1; i < arc.size(); ++i) {
        shifted.push_back(Point{
            lane->origin_720.x + arc[i].x - arc[0].x,
            lane->origin_720.y + arc[i].y - arc[0].y,
        });
    }
    BankPosition step = compute_safe_stride(shifted, lane->ground_small, nullptr, 1.0);
    if (step.length_720() < 60.0) {
        std::vector<Point> direct;
        direct.reserve(arc.size() + 1);
        direct.push_back(lane->origin_720);
        direct.insert(direct.end(), arc.begin(), arc.end());
        step = compute_safe_stride(direct, lane->ground_small, nullptr, 1.0);
    }
    if (step.length_720() < 60.0) return std::nullopt;
    return step;
}

std::optional<FishShadow> match_fish_on_inner_bank(const std::vector<FishShadow>& previous,
                                                   const std::vector<FishShadow>& visible,
                                                   int direction,
                                                   double scale) {
    const double inv_s = 1.0 / std::max(0.25, scale);
    for (const auto& old_f : previous) {
        const FishShadow* best = nullptr;
        double best_dist = std::numeric_limits<double>::infinity();
        const double old_x = static_cast<double>(old_f.cx) * inv_s;
        const double old_y = static_cast<double>(old_f.cy) * inv_s;
        for (const auto& cur_f : visible) {
            if (cur_f.is_gold != old_f.is_gold) continue;
            const double cur_x = static_cast<double>(cur_f.cx) * inv_s;
            const double cur_y = static_cast<double>(cur_f.cy) * inv_s;
            if ((old_x - 640.0) * (cur_x - 640.0) < 0.0) continue;
            const double dx = cur_x - old_x;
            const double dy = cur_y - old_y;
            const double dist = std::hypot(dx, dy);
            const bool motion_ok =
                (direction != 0 && -35.0 <= static_cast<double>(direction) * dy &&
                 static_cast<double>(direction) * dy <= 255.0 && std::abs(dx) <= 180.0 &&
                 std::min(old_f.peak_contrast, cur_f.peak_contrast) >= 35.0 &&
                 old_f.area_px_720 > 0 &&
                 static_cast<double>(cur_f.area_px_720) >= 0.28 * old_f.area_px_720 &&
                 static_cast<double>(cur_f.area_px_720) <= 3.5 * old_f.area_px_720);
            if (dist > 95.0 && !motion_ok) continue;
            if (dist < best_dist) {
                best_dist = dist;
                best = &cur_f;
            }
        }
        if (best != nullptr) return *best;
    }
    return std::nullopt;
}

std::optional<FishShadow> select_paired_inner_bank_fish(const std::vector<FishShadow>& hits,
                                                        const FishShadow& current,
                                                        const FishShadow& partner) {
    std::vector<FishShadow> pair;
    for (const auto& f : hits) {
        if (f.is_gold == current.is_gold && f.from_onnx == current.from_onnx) {
            pair.push_back(f);
        }
    }
    if (pair.size() == 1) {
        const auto& fish = pair[0];
        const double gap = std::hypot(static_cast<double>(fish.cx - partner.cx),
                                      static_cast<double>(fish.cy - partner.cy));
        const double span = std::hypot(static_cast<double>(current.cx - partner.cx),
                                       static_cast<double>(current.cy - partner.cy));
        const double dist_cur = std::hypot(static_cast<double>(fish.cx - current.cx),
                                           static_cast<double>(fish.cy - current.cy));
        if (gap < 0.75 * span && gap + 35.0 < dist_cur) {
            return std::nullopt;  // 仅剩邻居鱼影，避免误切
        }
        return fish;
    }
    if (pair.size() != 2) return std::nullopt;

    FishShadow chosen = pair[0];
    FishShadow neighbour = pair[1];
    const double dx = static_cast<double>(current.cx - partner.cx);
    const double dy = static_cast<double>(current.cy - partner.cy);
    if (static_cast<double>(chosen.cx - neighbour.cx) * dx +
            static_cast<double>(chosen.cy - neighbour.cy) * dy <
        0.0) {
        std::swap(chosen, neighbour);
    }
    const double residual = std::hypot(static_cast<double>(chosen.cx - neighbour.cx) - dx,
                                       static_cast<double>(chosen.cy - neighbour.cy) - dy);
    const double span = std::hypot(dx, dy);
    if (span < 50.0 || residual > 0.6 * span) {
        return std::nullopt;
    }
    return chosen;
}

}  // namespace petit
