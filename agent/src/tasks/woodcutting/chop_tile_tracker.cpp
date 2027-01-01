#include "chop_tile_ai.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

#include "petit/woodcutting_tuning_profile.hpp"

namespace petit {

ChopMemoryTracker::ChopMemoryTracker(double forget_ahead_720,
                                     double forget_behind_720,
                                     double match_px_720) noexcept
    : custom_bounds_(true),
      forget_ahead_720_(forget_ahead_720),
      forget_behind_720_(forget_behind_720),
      match_px_720_(match_px_720) {}

double ChopMemoryTracker::eff_forget_ahead() const noexcept {
    return custom_bounds_ ? forget_ahead_720_ : active_chop_tile_profile().chop_memory_forget_ahead_dy_720;
}

double ChopMemoryTracker::eff_forget_behind() const noexcept {
    return custom_bounds_ ? forget_behind_720_ : active_chop_tile_profile().chop_memory_forget_behind_dy_720;
}

double ChopMemoryTracker::eff_match_px() const noexcept {
    return custom_bounds_ ? match_px_720_ : active_chop_tile_profile().chop_memory_match_px_720;
}

void ChopMemoryTracker::record(double dx_720, double dy_720) {
    if (!std::isfinite(dx_720) || !std::isfinite(dy_720)) return;
    const double ahead = eff_forget_ahead();
    const double behind = eff_forget_behind();
    if (dy_720 < ahead || dy_720 > behind) return;
    const double match_px = eff_match_px();
    for (auto& m : entries_) {
        if (std::hypot(m.pred_dx_720 - dx_720, m.pred_dy_720 - dy_720) <= match_px) {
            m.pred_dx_720 = dx_720;
            m.pred_dy_720 = dy_720;
            return;
        }
    }
    entries_.push_back(ChopMemoryEntry{dx_720, dy_720});
}

void ChopMemoryTracker::record_candidate(const ChopTileCandidate& cand) {
    record(cand.across_720, -cand.along_720);
}

bool ChopMemoryTracker::is_chopped(double dx_720, double dy_720) const noexcept {
    const double match_px = eff_match_px();
    for (const auto& m : entries_) {
        if (std::hypot(m.pred_dx_720 - dx_720, m.pred_dy_720 - dy_720) <= match_px) {
            return true;
        }
    }
    return false;
}

bool ChopMemoryTracker::is_chopped_candidate(const ChopTileCandidate& cand) const noexcept {
    return is_chopped(cand.across_720, -cand.along_720);
}

bool ChopMemoryTracker::has_same_side_near(int side, double dy_720, double dy_tol_720) const noexcept {
    if (side == 0) return false;
    for (const auto& m : entries_) {
        const int m_side = (m.pred_dx_720 < 0.0) ? -1 : (m.pred_dx_720 > 0.0 ? 1 : 0);
        if (m_side == side && std::abs(m.pred_dy_720 - dy_720) <= dy_tol_720) {
            return true;
        }
    }
    return false;
}

std::vector<ChopTileCandidate> ChopMemoryTracker::filter_unchopped(
    const std::vector<ChopTileCandidate>& tiles) const {
    std::vector<ChopTileCandidate> out;
    out.reserve(tiles.size());
    for (const auto& t : tiles) {
        if (!is_chopped_candidate(t)) {
            out.push_back(t);
        }
    }
    return out;
}

std::vector<ChopTileCandidate> ChopMemoryTracker::absorb_and_filter(
    const std::vector<ChopTileCandidate>& fresh,
    double progress_dy_720) {
    const double ahead = eff_forget_ahead();
    const double behind = eff_forget_behind();
    const double match_px = eff_match_px();
    std::vector<bool> absorbed(fresh.size(), false);
    std::vector<ChopMemoryEntry> kept;
    kept.reserve(entries_.size());

    for (auto mem : entries_) {
        const double expect_dy = mem.pred_dy_720 + progress_dy_720;
        int best_idx = -1;
        double best_dist = match_px;
        for (std::size_t i = 0; i < fresh.size(); ++i) {
            if (absorbed[i]) continue;
            const double t_dx = fresh[i].across_720;
            const double t_dy = -fresh[i].along_720;
            const double d = std::hypot(mem.pred_dx_720 - t_dx, expect_dy - t_dy);
            if (d <= best_dist) {
                best_dist = d;
                best_idx = static_cast<int>(i);
            }
        }
        if (best_idx >= 0) {
            absorbed[static_cast<std::size_t>(best_idx)] = true;
            mem.pred_dx_720 = fresh[static_cast<std::size_t>(best_idx)].across_720;
            mem.pred_dy_720 = -fresh[static_cast<std::size_t>(best_idx)].along_720;
        } else {
            mem.pred_dy_720 = expect_dy;
        }
        if (mem.pred_dy_720 >= ahead && mem.pred_dy_720 <= behind) {
            kept.push_back(mem);
        }
    }
    entries_ = std::move(kept);

    std::vector<ChopTileCandidate> remaining;
    remaining.reserve(fresh.size());
    for (std::size_t i = 0; i < fresh.size(); ++i) {
        if (!absorbed[i]) {
            remaining.push_back(fresh[i]);
        }
    }
    return remaining;
}

void ChopMemoryTracker::shift(double dx_720, double dy_720) {
    const double ahead = eff_forget_ahead();
    const double behind = eff_forget_behind();
    std::vector<ChopMemoryEntry> kept;
    kept.reserve(entries_.size());
    for (auto m : entries_) {
        m.pred_dx_720 += dx_720;
        m.pred_dy_720 += dy_720;
        if (m.pred_dy_720 >= ahead && m.pred_dy_720 <= behind) {
            kept.push_back(m);
        }
    }
    entries_ = std::move(kept);
}

void ChopMemoryTracker::rotate_quarter_turns(int quarter_turns) {
    if (quarter_turns == 0) return;
    constexpr double kForeshorten = 0.75;
    const double ahead = eff_forget_ahead();
    const double behind = eff_forget_behind();
    std::vector<ChopMemoryEntry> out;
    out.reserve(entries_.size());
    for (const auto& m : entries_) {
        double gx = m.pred_dx_720;
        double gy = m.pred_dy_720 / kForeshorten;
        for (int k = 0; k < std::abs(quarter_turns); ++k) {
            const double nx = (quarter_turns > 0) ? gy : -gy;
            const double ny = (quarter_turns > 0) ? -gx : gx;
            gx = nx;
            gy = ny;
        }
        const double pred_dy = gy * kForeshorten;
        if (std::abs(gx) <= 260.0 && pred_dy >= ahead && pred_dy <= behind) {
            out.push_back(ChopMemoryEntry{gx, pred_dy});
        }
    }
    entries_ = std::move(out);
}

std::vector<ChopTileCandidate> ChopTileTrustTracker::update_and_filter(
    const std::vector<ChopTileCandidate>& fresh,
    double step_along_720,
    double step_across_720,
    int trust_min_area_px_720) {
    const auto& cfg = active_chop_tile_profile();
    const double match_tol_720 = cfg.track_match_tol_720;
    const int max_misses = cfg.track_max_misses;
    const int eff_trust_min_area =
        (trust_min_area_px_720 > 0) ? trust_min_area_px_720 : cfg.task_min_area_px_720;

    for (auto& s : seen_) {
        s.pred_along_720 -= step_along_720;
        s.pred_across_720 -= step_across_720;
        ++s.misses;
    }

    std::vector<bool> track_matched(seen_.size(), false);
    std::vector<ChopTileCandidate> trusted;
    trusted.reserve(fresh.size());

    for (const auto& t : fresh) {
        int best_idx = -1;
        double best_dist = match_tol_720;
        for (std::size_t i = 0; i < seen_.size(); ++i) {
            if (track_matched[i] || seen_[i].side != t.side) continue;
            const double d = std::hypot(seen_[i].pred_along_720 - t.along_720,
                                        seen_[i].pred_across_720 - t.across_720);
            if (d <= best_dist) {
                best_dist = d;
                best_idx = static_cast<int>(i);
            }
        }
        int hits = 1;
        if (best_idx >= 0) {
            auto& s = seen_[static_cast<std::size_t>(best_idx)];
            track_matched[static_cast<std::size_t>(best_idx)] = true;
            s.pred_along_720 = t.along_720;
            s.pred_across_720 = t.across_720;
            s.misses = 0;
            ++s.hits;
            hits = s.hits;
        } else {
            seen_.push_back(SeenTile{t.side, t.along_720, t.across_720, 1, 0});
            track_matched.push_back(true);
            hits = 1;
        }

        const bool single_frame_ok =
            (!t.is_partial) || (t.area_px_720 >= static_cast<double>(eff_trust_min_area));
        if (single_frame_ok || hits >= cfg.seen_tile_min_hits) {
            trusted.push_back(t);
        }
    }

    seen_.erase(std::remove_if(seen_.begin(), seen_.end(),
                               [max_misses](const SeenTile& s) { return s.misses > max_misses; }),
                seen_.end());
    return trusted;
}

void ChopTileTrustTracker::shift(double dx_720, double dy_720) {
    for (auto& s : seen_) {
        s.pred_across_720 += dx_720;
        s.pred_along_720 -= dy_720;
    }
}

void ChopTileTrustTracker::rotate_quarter_turns(int quarter_turns) {
    if (quarter_turns == 0) return;
    const auto& cfg = active_chop_tile_profile();
    constexpr double kForeshorten = 0.75;
    std::vector<SeenTile> rotated;
    rotated.reserve(seen_.size());
    for (const auto& s : seen_) {
        // 对齐上游 _rotate_seen_tiles：pred_dy = -pred_along_720（+向下/身后，-向上/前方）。
        double gx = s.pred_across_720;
        double gy = -s.pred_along_720 / kForeshorten;
        for (int k = 0; k < std::abs(quarter_turns); ++k) {
            const double nx = (quarter_turns > 0) ? gy : -gy;
            const double ny = (quarter_turns > 0) ? -gx : gx;
            gx = nx;
            gy = ny;
        }
        const double pred_dy = gy * kForeshorten;
        const double abs_gx = std::abs(gx);
        if (abs_gx >= cfg.task_side_dx_min_720 && abs_gx <= cfg.task_side_dx_max_720 &&
            pred_dy >= -cfg.behind_reveal_max_dy_720 && pred_dy <= cfg.behind_reveal_min_dy_720) {
            rotated.push_back(SeenTile{gx > 0.0 ? 1 : -1, -pred_dy, gx, s.hits, s.misses});
        }
    }
    seen_ = std::move(rotated);
}

void ChopTileTrustTracker::promote_twin(int side, double across_720, double along_720, int min_hits) {
    if (side == 0) return;
    const auto& cfg = active_chop_tile_profile();
    const int target_hits = (min_hits > 0) ? min_hits : cfg.seen_tile_min_hits;
    const double match_px = cfg.chop_memory_match_px_720;
    for (auto& s : seen_) {
        if (s.side == side &&
            std::hypot(s.pred_across_720 - across_720, s.pred_along_720 - along_720) <= match_px) {
            s.pred_across_720 = across_720;
            s.pred_along_720 = along_720;
            s.hits = std::max(s.hits, target_hits);
            s.misses = 0;
            return;
        }
    }
    seen_.push_back(SeenTile{side, along_720, across_720, target_hits, 0});
}

void ChopTileTrustTracker::prune_chopped(const ChopMemoryTracker& memory) {
    seen_.erase(std::remove_if(seen_.begin(), seen_.end(),
                               [&](const SeenTile& s) {
                                   return memory.is_chopped(s.pred_across_720, -s.pred_along_720);
                               }),
                seen_.end());
}

std::optional<ChopTileCandidate> ChopTileTrustTracker::find_hidden_ready(
    Point feet,
    double heading,
    double scale,
    double max_abs_along_720,
    const ChopMemoryTracker* memory,
    int masked_side_bits) const {
    const auto& cfg = active_chop_tile_profile();
    const SeenTile* best = nullptr;
    double best_abs_along = std::numeric_limits<double>::infinity();
    for (const auto& s : seen_) {
        if (s.misses <= 0 || s.hits < cfg.seen_tile_min_hits) continue;
        const double abs_a = std::abs(s.pred_along_720);
        if (abs_a > max_abs_along_720) continue;
        const int bit = (s.side < 0) ? 1 : (s.side > 0 ? 2 : 0);
        if (bit != 0 && (masked_side_bits & bit) != 0) continue;
        if (memory != nullptr && memory->is_chopped(s.pred_across_720, -s.pred_along_720)) continue;
        if (abs_a < best_abs_along) {
            best_abs_along = abs_a;
            best = &s;
        }
    }
    if (best == nullptr) return std::nullopt;
    const double ux = std::cos(heading);
    const double uy = std::sin(heading);
    const double dx = (ux * best->pred_along_720 - uy * best->pred_across_720) * scale;
    const double dy = (uy * best->pred_along_720 + ux * best->pred_across_720) * scale;
    ChopTileCandidate out{};
    out.side = best->side;
    out.center = {static_cast<int>(std::lround(feet.x + dx)), static_cast<int>(std::lround(feet.y + dy))};
    out.along_720 = best->pred_along_720;
    out.across_720 = best->pred_across_720;
    return out;
}

std::optional<ChopTileCandidate> confirm_untrusted_ready_tile(
    const ChopTileCandidate& untrusted_ready,
    const std::vector<ChopTileCandidate>& confirm_fresh,
    const ChopMemoryTracker& memory) {
    const double match_px = active_chop_tile_profile().chop_memory_match_px_720;
    const ChopTileCandidate* best = nullptr;
    double best_dist = match_px;
    for (const auto& t : confirm_fresh) {
        if (t.side != untrusted_ready.side) continue;
        const double d = std::hypot(t.across_720 - untrusted_ready.across_720,
                                    t.along_720 - untrusted_ready.along_720);
        if (d > best_dist) continue;
        if (memory.is_chopped_candidate(t)) continue;
        best_dist = d;
        best = &t;
    }
    if (best == nullptr) return std::nullopt;
    return *best;
}

ChopStationPick pick_trusted_chop_station(const std::vector<ChopTileCandidate>& trusted,
                                          double max_abs_along_720,
                                          bool allow_opposite_pair) {
    bool has_left = false;
    bool has_right = false;
    double best_left_abs = std::numeric_limits<double>::infinity();
    double best_right_abs = std::numeric_limits<double>::infinity();
    double best_left_along = 0.0;
    double best_right_along = 0.0;
    Point left_pt{};
    Point right_pt{};

    for (const auto& t : trusted) {
        const double abs_a = std::abs(t.along_720);
        if (abs_a > max_abs_along_720) continue;
        if (t.side < 0) {
            if (!has_left || abs_a < best_left_abs) {
                has_left = true;
                best_left_abs = abs_a;
                best_left_along = t.along_720;
                left_pt = t.center;
            }
        } else if (t.side > 0) {
            if (!has_right || abs_a < best_right_abs) {
                has_right = true;
                best_right_abs = abs_a;
                best_right_along = t.along_720;
                right_pt = t.center;
            }
        }
    }

    const auto& cfg = active_chop_tile_profile();
    ChopStationPick pick{};
    if (has_left && has_right) {
        if (allow_opposite_pair &&
            std::abs(best_left_along - best_right_along) <= cfg.opposite_pair_tol_720) {
            pick.found = true;
            pick.has_opposite_pair = true;
            if (best_left_abs <= best_right_abs) {
                pick.side = -1;
                pick.station = left_pt;
            } else {
                pick.side = 1;
                pick.station = right_pt;
            }
            return pick;
        }
        pick.ambiguous = true;
        return pick;
    }
    if (has_left) {
        pick.found = true;
        pick.side = -1;
        pick.station = left_pt;
    } else if (has_right) {
        pick.found = true;
        pick.side = 1;
        pick.station = right_pt;
    }
    return pick;
}

BehindRevealPick pick_behind_reveal_station(const std::vector<ChopTileCandidate>& fresh,
                                            const BehindRevealContext& ctx) {
    const auto& cfg = active_chop_tile_profile();
    BehindRevealPick pick{};
    double best_back = std::numeric_limits<double>::infinity();
    double best_abs_across = std::numeric_limits<double>::infinity();
    for (const auto& t : fresh) {
        if (t.side != -1 && t.side != 1) continue;
        if (t.area_px_720 < static_cast<double>(cfg.task_min_area_px_720)) continue;
        // along_720 < 0 表示在角色脚下后方，dy = -along_720 > 0。
        const double dy = -t.along_720;
        if (dy <= cfg.behind_reveal_min_dy_720 || dy > cfg.behind_reveal_max_dy_720) {
            continue;
        }
        if (ctx.behind_px_720 < dy - cfg.behind_reveal_line_margin_720) {
            continue;
        }
        const double turn_margin =
            ctx.turn_margin_override_720.value_or(cfg.behind_reveal_turn_margin_720);
        if (ctx.leg_pos_px_720 < dy + turn_margin) {
            continue;
        }
        const int side_idx = (t.side < 0) ? 0 : 1;
        if ((ctx.leg_pos_px_720 - dy) <= ctx.cleared_up_to_720[side_idx]) {
            continue;
        }
        if (ctx.chop_memory != nullptr &&
            ctx.chop_memory->has_same_side_near(t.side, dy, cfg.behind_reveal_memory_guard_dy_720)) {
            continue;
        }
        const double abs_across = std::abs(t.across_720);
        if (dy < best_back - 1e-6 || (std::abs(dy - best_back) <= 1e-6 && abs_across < best_abs_across)) {
            best_back = dy;
            best_abs_across = abs_across;
            pick.found = true;
            pick.side = t.side;
            pick.station = t.center;
            pick.back_dist_720 = dy;
            pick.across_720 = t.across_720;
            pick.area_px_720 = t.area_px_720;
        }
    }
    return pick;
}

int promote_behind_reveal_twins(const std::vector<ChopTileCandidate>& fresh,
                                const BehindRevealPick& chosen,
                                const BehindRevealContext& ctx,
                                ChopTileTrustTracker& tracker) {
    if (!chosen.found || chosen.side == 0) return 0;
    const auto& cfg = active_chop_tile_profile();
    int promoted = 0;
    for (const auto& twin : fresh) {
        if ((twin.side != -1 && twin.side != 1) || twin.side == chosen.side) continue;
        if (twin.area_px_720 < static_cast<double>(cfg.task_min_area_px_720)) continue;
        const double twin_dy = -twin.along_720;
        if (std::abs(twin_dy - chosen.back_dist_720) > cfg.behind_reveal_twin_row_tol_720) continue;
        const int twin_idx = (twin.side < 0) ? 0 : 1;
        if ((ctx.leg_pos_px_720 - twin_dy) <= ctx.cleared_up_to_720[twin_idx]) continue;
        if (ctx.chop_memory != nullptr &&
            ctx.chop_memory->has_same_side_near(twin.side, twin_dy, cfg.behind_reveal_memory_guard_dy_720)) {
            continue;
        }
        tracker.promote_twin(twin.side, twin.across_720, twin.along_720, cfg.seen_tile_min_hits);
        ++promoted;
    }
    return promoted;
}

RouteEndCatchupPick select_route_end_catchup_tile(
    const std::vector<ChopTileCandidate>& fresh_unchopped,
    const ChopTileTrustTracker& tracker,
    const ChopMemoryTracker& memory,
    const BehindRevealContext& behind_ctx,
    Point feet,
    double heading,
    double scale,
    int trust_min_area_px_720,
    double ready_ahead_dy_720,
    double ready_behind_dy_720) {
    const auto& cfg = active_chop_tile_profile();
    const double eff_trust_area =
        (trust_min_area_px_720 > 0) ? static_cast<double>(trust_min_area_px_720)
                                    : static_cast<double>(cfg.task_min_area_px_720);
    const double match_px = cfg.chop_memory_match_px_720;

    auto is_trusted = [&](const ChopTileCandidate& c) -> bool {
        if (!c.is_partial && c.area_px_720 >= eff_trust_area) {
            return true;
        }
        for (const auto& s : tracker.tracked_tiles()) {
            if (s.side != c.side || s.hits < cfg.seen_tile_min_hits) continue;
            if (std::hypot(s.pred_across_720 - c.across_720, s.pred_along_720 - c.along_720) <= match_px) {
                return true;
            }
        }
        return false;
    };

    RouteEndCatchupPick best_ready{};
    double best_abs_dy = std::numeric_limits<double>::infinity();
    double best_abs_dx = std::numeric_limits<double>::infinity();
    for (const auto& c : fresh_unchopped) {
        if (c.side != -1 && c.side != 1) continue;
        if (memory.is_chopped_candidate(c)) continue;
        if (!is_trusted(c)) continue;
        const double dy = -c.along_720;
        if (dy < -ready_ahead_dy_720 || dy > ready_behind_dy_720) continue;
        const double ady = std::abs(dy);
        const double adx = std::abs(c.across_720);
        if (ady < best_abs_dy - 1e-6 || (std::abs(ady - best_abs_dy) <= 1e-6 && adx < best_abs_dx)) {
            best_abs_dy = ady;
            best_abs_dx = adx;
            best_ready.found = true;
            best_ready.needs_backup = false;
            best_ready.blind_canopy = false;
            best_ready.side = c.side;
            best_ready.station = c.center;
            best_ready.across_720 = c.across_720;
        }
    }
    if (best_ready.found) {
        return best_ready;
    }

    if (const auto hidden = tracker.find_hidden_ready(
            feet, heading, scale, ready_behind_dy_720, &memory);
        hidden.has_value()) {
        RouteEndCatchupPick pick{};
        pick.found = true;
        pick.needs_backup = false;
        pick.blind_canopy = true;
        pick.side = hidden->side;
        pick.station = hidden->center;
        pick.across_720 = hidden->across_720;
        return pick;
    }

    BehindRevealContext end_bctx = behind_ctx;
    end_bctx.chop_memory = &memory;
    end_bctx.turn_margin_override_720 = 0.0;
    const BehindRevealPick behind = pick_behind_reveal_station(fresh_unchopped, end_bctx);
    if (behind.found) {
        RouteEndCatchupPick pick{};
        pick.found = true;
        pick.needs_backup = true;
        pick.blind_canopy = false;
        pick.side = behind.side;
        pick.station = behind.station;
        pick.back_dist_720 = behind.back_dist_720;
        pick.across_720 = behind.across_720;
        return pick;
    }

    return {};
}

} // namespace petit
