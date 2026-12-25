#include "petit/nav/spot_tour_planner.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <map>
#include <numeric>
#include <queue>
#include <utility>

namespace petit::nav {

// ---------------- SpotBitset ----------------

SpotBitset::SpotBitset(std::size_t bit_count)
    : words_((bit_count + 63u) / 64u, 0ull) {}

SpotBitset SpotBitset::from_u64(std::uint64_t mask) {
    SpotBitset out;
    if (mask != 0ull) {
        out.words_.push_back(mask);
    }
    return out;
}

SpotBitset SpotBitset::from_indices(const std::vector<std::size_t>& bits) {
    SpotBitset out;
    for (const std::size_t b : bits) {
        out.set(b);
    }
    return out;
}

void SpotBitset::set(std::size_t bit) {
    const std::size_t word_idx = bit / 64u;
    const std::size_t bit_off = bit % 64u;
    if (word_idx >= words_.size()) {
        words_.resize(word_idx + 1u, 0ull);
    }
    words_[word_idx] |= (1ull << bit_off);
}

void SpotBitset::reset(std::size_t bit) noexcept {
    const std::size_t word_idx = bit / 64u;
    if (word_idx >= words_.size()) {
        return;
    }
    words_[word_idx] &= ~(1ull << (bit % 64u));
    trim_trailing_zeros();
}

bool SpotBitset::test(std::size_t bit) const noexcept {
    const std::size_t word_idx = bit / 64u;
    if (word_idx >= words_.size()) {
        return false;
    }
    return ((words_[word_idx] >> (bit % 64u)) & 1ull) != 0ull;
}

bool SpotBitset::empty() const noexcept {
    for (const std::uint64_t w : words_) {
        if (w != 0ull) {
            return false;
        }
    }
    return true;
}

int SpotBitset::popcount() const noexcept {
    int total = 0;
    for (const std::uint64_t w : words_) {
        total += static_cast<int>(std::popcount(w));
    }
    return total;
}

SpotBitset SpotBitset::operator|(const SpotBitset& rhs) const {
    SpotBitset out;
    const std::size_t n = std::max(words_.size(), rhs.words_.size());
    out.words_.resize(n, 0ull);
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint64_t a = (i < words_.size()) ? words_[i] : 0ull;
        const std::uint64_t b = (i < rhs.words_.size()) ? rhs.words_[i] : 0ull;
        out.words_[i] = a | b;
    }
    out.trim_trailing_zeros();
    return out;
}

SpotBitset SpotBitset::operator&(const SpotBitset& rhs) const {
    SpotBitset out;
    const std::size_t n = std::min(words_.size(), rhs.words_.size());
    out.words_.resize(n, 0ull);
    for (std::size_t i = 0; i < n; ++i) {
        out.words_[i] = words_[i] & rhs.words_[i];
    }
    out.trim_trailing_zeros();
    return out;
}

SpotBitset& SpotBitset::operator|=(const SpotBitset& rhs) {
    if (rhs.words_.size() > words_.size()) {
        words_.resize(rhs.words_.size(), 0ull);
    }
    for (std::size_t i = 0; i < rhs.words_.size(); ++i) {
        words_[i] |= rhs.words_[i];
    }
    trim_trailing_zeros();
    return *this;
}

SpotBitset SpotBitset::and_not(const SpotBitset& other) const {
    SpotBitset out;
    out.words_.resize(words_.size(), 0ull);
    for (std::size_t i = 0; i < words_.size(); ++i) {
        const std::uint64_t b = (i < other.words_.size()) ? other.words_[i] : 0ull;
        out.words_[i] = words_[i] & ~b;
    }
    out.trim_trailing_zeros();
    return out;
}

bool SpotBitset::intersects(const SpotBitset& other) const noexcept {
    const std::size_t n = std::min(words_.size(), other.words_.size());
    for (std::size_t i = 0; i < n; ++i) {
        if ((words_[i] & other.words_[i]) != 0ull) {
            return true;
        }
    }
    return false;
}

int SpotBitset::intersection_count(const SpotBitset& other) const noexcept {
    const std::size_t n = std::min(words_.size(), other.words_.size());
    int total = 0;
    for (std::size_t i = 0; i < n; ++i) {
        total += static_cast<int>(std::popcount(words_[i] & other.words_[i]));
    }
    return total;
}

int SpotBitset::and_not_count(const SpotBitset& other) const noexcept {
    int total = 0;
    for (std::size_t i = 0; i < words_.size(); ++i) {
        const std::uint64_t b = (i < other.words_.size()) ? other.words_[i] : 0ull;
        total += static_cast<int>(std::popcount(words_[i] & ~b));
    }
    return total;
}

bool SpotBitset::operator==(const SpotBitset& other) const noexcept {
    const std::size_t n = std::max(words_.size(), other.words_.size());
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint64_t a = (i < words_.size()) ? words_[i] : 0ull;
        const std::uint64_t b = (i < other.words_.size()) ? other.words_[i] : 0ull;
        if (a != b) {
            return false;
        }
    }
    return true;
}

void SpotBitset::trim_trailing_zeros() noexcept {
    while (!words_.empty() && words_.back() == 0ull) {
        words_.pop_back();
    }
}

// ---------------- SpotSelector ----------------

double FishingSpotCandidate::length_cells() const noexcept {
    if (path.size() < 2u) {
        return 0.0;
    }
    double total = 0.0;
    for (std::size_t i = 1u; i < path.size(); ++i) {
        total += std::hypot(static_cast<double>(path[i].x - path[i - 1u].x),
                            static_cast<double>(path[i].y - path[i - 1u].y));
    }
    return total;
}

double compute_spot_visit_seconds(const FishingSpotCandidate& spot,
                                  const SpotSelectorConfig& cfg) noexcept {
    const double scale = (std::isfinite(cfg.meters_per_cell) && cfg.meters_per_cell > 1e-6)
                             ? cfg.meters_per_cell
                             : 0.6;
    const double speed = (std::isfinite(cfg.walk_mps) && cfg.walk_mps > 1e-6)
                             ? cfg.walk_mps
                             : 2.895;
    const double overhead = (std::isfinite(spot.stop_overhead_sec) && spot.stop_overhead_sec > 0.0)
                                ? spot.stop_overhead_sec
                                : 0.0;
    const double penalty = (std::isfinite(spot.penalty_sec) && spot.penalty_sec > 0.0)
                               ? spot.penalty_sec
                               : 0.0;
    const double view_sec = (std::isfinite(spot.view_visit_sec) && spot.view_visit_sec > 0.0)
                                ? spot.view_visit_sec
                                : 0.0;
    const double sweep_sec = spot.length_cells() * scale / speed;
    return std::max(1e-6, overhead + penalty + view_sec + sweep_sec);
}

namespace {

bool is_small_pond_single(const WaterBodySpec& body,
                          const SpotBitset& bits,
                          const SpotSelectorConfig& cfg) noexcept {
    const int total = body.effective_total();
    if (total <= 0 || total > cfg.small_pond_cells) {
        return false;
    }
    const int needed = static_cast<int>(
        std::ceil(static_cast<double>(total) * cfg.small_pond_single_spot_target));
    return bits.popcount() >= needed;
}

} // namespace

std::vector<BodyCoverageReport> report_body_coverage(
    const std::vector<WaterBodySpec>& bodies,
    const std::vector<FishingSpotCandidate>& selected,
    const SpotSelectorConfig& cfg,
    bool timed_out,
    const SpotBitset& failed_mask) {
    SpotBitset all_covered;
    for (const auto& s : selected) {
        all_covered |= s.covered;
    }
    std::vector<BodyCoverageReport> reports;
    reports.reserve(bodies.size());
    for (const auto& body : bodies) {
        const int total = body.effective_total();
        const int covered = all_covered.intersection_count(body.mask);
        const SpotBitset missing = body.mask.and_not(all_covered);
        BodyCoverageReport rep{};
        rep.body_id = body.body_id;
        rep.covered = covered;
        rep.total = total;
        if (missing.intersects(body.unknown_mask)) {
            rep.reasons.push_back("UnknownWater");
        }
        if (missing.intersects(body.unreachable_mask) || missing.intersects(failed_mask)) {
            rep.reasons.push_back("Unreachable");
        }
        if (missing.intersects(body.height_mask)) {
            rep.reasons.push_back("HeightDifference");
        }
        if (missing.intersects(body.occluded_mask)) {
            rep.reasons.push_back("Occluded");
        }
        const int target_cells = static_cast<int>(
            std::ceil(static_cast<double>(total) * cfg.body_coverage_target));
        if (covered < target_cells) {
            bool satisfied_single = false;
            for (const auto& s : selected) {
                if (is_small_pond_single(body, body.mask & s.covered, cfg)) {
                    satisfied_single = true;
                    break;
                }
            }
            if (satisfied_single) {
                rep.reasons.push_back("SmallPondSingleSpot");
            } else if (timed_out) {
                rep.reasons.push_back("SelectorTimeout");
            }
        }
        reports.push_back(std::move(rep));
    }
    return reports;
}

SpotSelectionResult select_fishing_spots(const std::vector<FishingSpotCandidate>& candidates,
                                         const std::vector<WaterBodySpec>& bodies,
                                         const SpotSelectorConfig& cfg) {
    SpotSelectionResult out{};
    const auto t0 = std::chrono::steady_clock::now();
    bool expired = false;
    auto out_of_time = [&]() -> bool {
        if (cfg.time_limit_ms <= 0) {
            expired = true;
            return true;
        }
        if (expired) {
            return true;
        }
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - t0)
                                    .count();
        if (elapsed_ms >= cfg.time_limit_ms) {
            expired = true;
        }
        return expired;
    };

    if (bodies.empty() || candidates.empty()) {
        out.timed_out = out_of_time();
        out.coverage = report_body_coverage(bodies, out.spots, cfg, out.timed_out);
        return out;
    }

    std::map<int, std::size_t> body_index_by_id;
    std::vector<int> quota(bodies.size(), 0);
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        body_index_by_id[bodies[i].body_id] = i;
        quota[i] = static_cast<int>(
            std::ceil(static_cast<double>(bodies[i].effective_total()) * cfg.body_coverage_target));
    }

    struct Part {
        std::size_t body_idx = 0;
        SpotBitset mask;
        bool single = false;
    };
    struct CandidateInfo {
        std::size_t orig_idx = 0;
        double seconds = 1.0;
        int total_cov = 0;
        std::vector<Part> parts;
    };

    std::vector<CandidateInfo> cands;
    cands.reserve(candidates.size());
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        if (out_of_time()) {
            break;
        }
        const auto& sp = candidates[i];
        CandidateInfo info{};
        info.orig_idx = i;
        info.seconds = compute_spot_visit_seconds(sp, cfg);
        info.total_cov = sp.covered.popcount();
        for (const int wid : sp.water_body_ids) {
            const auto it = body_index_by_id.find(wid);
            if (it == body_index_by_id.end()) {
                continue;
            }
            const std::size_t bidx = it->second;
            SpotBitset m = bodies[bidx].mask & sp.covered;
            const bool single = is_small_pond_single(bodies[bidx], m, cfg);
            info.parts.push_back(Part{bidx, std::move(m), single});
        }
        // 若候选未显式列出 water_body_ids，自动按 covered 与各水体掩膜交集推断。
        if (info.parts.empty() && !sp.covered.empty()) {
            for (std::size_t bidx = 0; bidx < bodies.size(); ++bidx) {
                if (!sp.covered.intersects(bodies[bidx].mask)) {
                    continue;
                }
                SpotBitset m = bodies[bidx].mask & sp.covered;
                const bool single = is_small_pond_single(bodies[bidx], m, cfg);
                info.parts.push_back(Part{bidx, std::move(m), single});
            }
        }
        cands.push_back(std::move(info));
    }

    // 阶段 1：贪心性价比覆盖 (gain / cost_sec)
    std::vector<SpotBitset> covered(bodies.size());
    std::vector<int> credit(bodies.size(), 0);
    std::vector<std::size_t> chosen;
    std::vector<std::uint8_t> in_chosen(cands.size(), 0u);

    while (!out_of_time()) {
        std::size_t best_ci = cands.size();
        double best_score = 0.0;
        for (std::size_t ci = 0; ci < cands.size(); ++ci) {
            if (out_of_time()) {
                break;
            }
            if (in_chosen[ci] != 0u) {
                continue;
            }
            int gain = 0;
            for (const auto& part : cands[ci].parts) {
                const std::size_t bi = part.body_idx;
                if (credit[bi] >= quota[bi]) {
                    continue;
                }
                gain += part.single
                            ? (quota[bi] - credit[bi])
                            : std::min(quota[bi] - credit[bi], part.mask.and_not_count(covered[bi]));
            }
            if (gain <= 0) {
                continue;
            }
            const double score = static_cast<double>(gain) / cands[ci].seconds;
            if (best_ci == cands.size() || score > best_score + 1e-12 ||
                (std::abs(score - best_score) <= 1e-12 &&
                 cands[ci].total_cov > cands[best_ci].total_cov)) {
                best_ci = ci;
                best_score = score;
            }
        }
        if (best_ci == cands.size()) {
            break;
        }
        chosen.push_back(best_ci);
        in_chosen[best_ci] = 1u;
        for (const auto& part : cands[best_ci].parts) {
            const std::size_t bi = part.body_idx;
            covered[bi] |= part.mask;
            credit[bi] = part.single
                             ? quota[bi]
                             : std::max(credit[bi], std::min(quota[bi], covered[bi].popcount()));
        }
    }

    auto removable = [&](std::size_t old_ci, std::optional<std::size_t> replacement_ci) -> bool {
        for (const auto& part : cands[old_ci].parts) {
            const std::size_t bi = part.body_idx;
            const auto& body = bodies[bi];
            SpotBitset uni;
            if (replacement_ci.has_value()) {
                uni = candidates[cands[*replacement_ci].orig_idx].covered & body.mask;
                if (is_small_pond_single(body, uni, cfg)) {
                    continue;
                }
            }
            bool enough = false;
            for (const std::size_t other_ci : chosen) {
                if (other_ci == old_ci) {
                    continue;
                }
                const SpotBitset other_part =
                    candidates[cands[other_ci].orig_idx].covered & body.mask;
                if (is_small_pond_single(body, other_part, cfg)) {
                    enough = true;
                    break;
                }
                uni |= other_part;
            }
            if (!enough && uni.popcount() < credit[bi]) {
                return false;
            }
        }
        return true;
    };

    // 阶段 2：按访问耗时降序剔除冗余停靠点
    std::vector<std::size_t> prune_order = chosen;
    std::sort(prune_order.begin(), prune_order.end(), [&](std::size_t a, std::size_t b) {
        if (std::abs(cands[a].seconds - cands[b].seconds) > 1e-12) {
            return cands[a].seconds > cands[b].seconds;
        }
        return a < b;
    });
    for (const std::size_t old_ci : prune_order) {
        if (out_of_time()) {
            break;
        }
        if (in_chosen[old_ci] != 0u && removable(old_ci, std::nullopt)) {
            std::erase(chosen, old_ci);
            in_chosen[old_ci] = 0u;
        }
    }

    // 阶段 3：1-for-k 替换（例如用 1 条大 Sweep 替代多个重叠 Point）
    std::vector<std::size_t> replace_order(cands.size());
    std::iota(replace_order.begin(), replace_order.end(), std::size_t{0});
    std::sort(replace_order.begin(), replace_order.end(), [&](std::size_t a, std::size_t b) {
        if (cands[a].total_cov != cands[b].total_cov) {
            return cands[a].total_cov > cands[b].total_cov;
        }
        return cands[a].seconds < cands[b].seconds;
    });
    for (const std::size_t cand_ci : replace_order) {
        if (out_of_time()) {
            break;
        }
        if (in_chosen[cand_ci] != 0u) {
            continue;
        }
        const auto& cand_cov = candidates[cands[cand_ci].orig_idx].covered;
        std::vector<std::size_t> affected;
        double affected_sec = 0.0;
        for (const std::size_t cur_ci : chosen) {
            if (candidates[cands[cur_ci].orig_idx].covered.intersects(cand_cov)) {
                affected.push_back(cur_ci);
                affected_sec += cands[cur_ci].seconds;
            }
        }
        if (affected.empty() || affected_sec <= cands[cand_ci].seconds + 1e-9) {
            continue;
        }
        std::sort(affected.begin(), affected.end(), [&](std::size_t a, std::size_t b) {
            return cands[a].seconds > cands[b].seconds;
        });
        std::vector<std::size_t> removed;
        double removed_sec = 0.0;
        for (const std::size_t old_ci : affected) {
            if (out_of_time()) {
                break;
            }
            if (!removable(old_ci, cand_ci)) {
                continue;
            }
            std::erase(chosen, old_ci);
            in_chosen[old_ci] = 0u;
            removed.push_back(old_ci);
            removed_sec += cands[old_ci].seconds;
        }
        if (removed_sec > cands[cand_ci].seconds + 1e-9) {
            chosen.push_back(cand_ci);
            in_chosen[cand_ci] = 1u;
        } else {
            for (const std::size_t old_ci : removed) {
                chosen.push_back(old_ci);
                in_chosen[old_ci] = 1u;
            }
        }
    }

    // 阶段 4：单水体 3-for-2 合并（当 2 个优质点位即可达到同等水体覆盖且总耗时更低时，替换 3+ 个单水体散点）
    for (std::size_t bi = 0; bi < bodies.size() && !out_of_time(); ++bi) {
        const auto& body = bodies[bi];
        std::vector<std::size_t> body_chosen;
        double body_chosen_sec = 0.0;
        for (const std::size_t ci : chosen) {
            const auto& sp = candidates[cands[ci].orig_idx];
            if (sp.kind == FishingSpotKind::Point &&
                cands[ci].parts.size() == 1u &&
                cands[ci].parts[0].body_idx == bi) {
                body_chosen.push_back(ci);
                body_chosen_sec += cands[ci].seconds;
            }
        }
        if (body_chosen.size() < 3u) {
            continue;
        }

        std::vector<std::size_t> pool;
        for (std::size_t ci = 0; ci < cands.size(); ++ci) {
            if (candidates[cands[ci].orig_idx].kind != FishingSpotKind::Point) {
                continue;
            }
            bool touches = false;
            for (const auto& p : cands[ci].parts) {
                if (p.body_idx == bi) {
                    touches = true;
                    break;
                }
            }
            if (touches) {
                pool.push_back(ci);
            }
        }
        std::sort(pool.begin(), pool.end(), [&](std::size_t a, std::size_t b) {
            const int ca = candidates[cands[a].orig_idx].covered.intersection_count(body.mask);
            const int cb = candidates[cands[b].orig_idx].covered.intersection_count(body.mask);
            if (ca != cb) return ca > cb;
            return cands[a].seconds < cands[b].seconds;
        });
        const std::size_t pool_limit = static_cast<std::size_t>(std::max(2, cfg.pair_pool_limit));
        if (pool.size() > pool_limit) {
            pool.resize(pool_limit);
        }

        SpotBitset base_other;
        for (const std::size_t ci : chosen) {
            if (std::find(body_chosen.begin(), body_chosen.end(), ci) != body_chosen.end()) {
                continue;
            }
            base_other |= (candidates[cands[ci].orig_idx].covered & body.mask);
        }

        bool found_pair = false;
        std::size_t best_a = 0;
        std::size_t best_b = 0;
        double best_cost = kInfCost;
        int best_cov = -1;
        for (std::size_t i = 0; i < pool.size() && !out_of_time(); ++i) {
            const SpotBitset mask_i =
                candidates[cands[pool[i]].orig_idx].covered & body.mask;
            for (std::size_t j = i + 1u; j < pool.size(); ++j) {
                const SpotBitset mask_j =
                    candidates[cands[pool[j]].orig_idx].covered & body.mask;
                const SpotBitset uni = base_other | mask_i | mask_j;
                const int cov = uni.popcount();
                if (cov < credit[bi]) {
                    continue;
                }
                const double cost = cands[pool[i]].seconds + cands[pool[j]].seconds;
                if (!found_pair || cost + 1e-12 < best_cost ||
                    (std::abs(cost - best_cost) <= 1e-12 && cov > best_cov)) {
                    found_pair = true;
                    best_a = pool[i];
                    best_b = pool[j];
                    best_cost = cost;
                    best_cov = cov;
                }
            }
        }
        if (found_pair && best_cost + 1e-9 < body_chosen_sec) {
            for (const std::size_t old_ci : body_chosen) {
                std::erase(chosen, old_ci);
                in_chosen[old_ci] = 0u;
            }
            if (in_chosen[best_a] == 0u) {
                chosen.push_back(best_a);
                in_chosen[best_a] = 1u;
            }
            if (in_chosen[best_b] == 0u) {
                chosen.push_back(best_b);
                in_chosen[best_b] = 1u;
            }
        }
    }

    out.timed_out = expired;
    out.selected_indices.reserve(chosen.size());
    out.spots.reserve(chosen.size());
    for (const std::size_t ci : chosen) {
        out.selected_indices.push_back(cands[ci].orig_idx);
        out.spots.push_back(candidates[cands[ci].orig_idx]);
    }
    out.coverage = report_body_coverage(bodies, out.spots, cfg, out.timed_out);
    return out;
}

// ---------------- Directed 2-opt / Or-opt Closed-Cycle Tour Optimizer ----------------

namespace {

constexpr std::size_t kNoNode = std::numeric_limits<std::size_t>::max();
constexpr std::size_t kOriginNode = std::numeric_limits<std::size_t>::max() - 1u;

struct DirectedCostModel {
    std::size_t n = 0;
    const std::vector<double>* matrix = nullptr;
    const std::vector<double>* entry = nullptr;

    double raw_cost(std::size_t a, std::size_t b) const noexcept {
        if (b == kNoNode || b >= n) {
            return 0.0;
        }
        if (a == kOriginNode) {
            if (entry == nullptr || entry->size() != n) {
                return 0.0;
            }
            return (*entry)[b];
        }
        if (a >= n || matrix == nullptr || matrix->size() != n * n) {
            return kInfCost;
        }
        return (*matrix)[a * n + b];
    }

    DirectedCostDelta edge(std::size_t a, std::size_t b) const noexcept {
        if (b == kNoNode) {
            return {0, 0.0};
        }
        const double s = raw_cost(a, b);
        return std::isfinite(s) ? DirectedCostDelta{0, s} : DirectedCostDelta{1, 0.0};
    }

    DirectedCostDelta entry_delta(std::size_t node) const noexcept {
        return edge(kOriginNode, node);
    }

    DirectedCostDelta cycle_score(const std::vector<std::size_t>& order) const noexcept {
        DirectedCostDelta total{};
        const std::size_t m = order.size();
        for (std::size_t i = 0; i < m; ++i) {
            total = total + edge(order[i], order[(i + 1u) % m]);
        }
        return total;
    }

    DirectedCostDelta open_score(const std::vector<std::size_t>& order,
                                 std::size_t previous) const noexcept {
        DirectedCostDelta total{};
        for (std::size_t i = 0; i < order.size(); ++i) {
            total = total + edge((i == 0u) ? previous : order[i - 1u], order[i]);
        }
        return total;
    }
};

std::vector<std::size_t> improve_directed_order(std::vector<std::size_t> order,
                                                std::size_t open_prev,
                                                const DirectedCostModel& model,
                                                bool closed,
                                                int improvement_passes) {
    const std::size_t m = order.size();
    if (m < 2u) {
        return order;
    }
    const int max_passes = std::max(std::max(1, improvement_passes) * 6,
                                    static_cast<int>(m) * 4);
    std::vector<DirectedCostDelta> reversal(m);

    for (int pass = 0; pass < max_passes; ++pass) {
        // 前缀和保存区间反转带来的有向不对称净代价：反转 [l..r] 的内部增量严格等于 reversal[r] - reversal[l]。
        reversal[0] = {0, 0.0};
        for (std::size_t k = 1u; k < m; ++k) {
            reversal[k] = reversal[k - 1u] +
                          model.edge(order[k], order[k - 1u]) -
                          model.edge(order[k - 1u], order[k]);
        }

        DirectedCostDelta best{0, -1e-9};
        std::size_t best_left = kNoNode;
        std::size_t best_right = kNoNode;
        std::size_t best_split = kNoNode;
        bool best_rev_right = false;

        for (std::size_t i = 0; i + 1u < m; ++i) {
            const std::size_t before =
                (i == 0u) ? (closed ? order[m - 1u] : open_prev) : order[i - 1u];
            for (std::size_t j = i + 1u; j < m; ++j) {
                if (closed && i == 0u && j + 1u == m) {
                    continue; // 整环反转单独在外部评估，避免退化空转
                }
                const std::size_t after =
                    (j + 1u == m) ? (closed ? order[0] : kNoNode) : order[j + 1u];
                const DirectedCostDelta removed =
                    model.edge(before, order[i]) + model.edge(order[j], after);

                // 1) 有向 2-opt：反转子段 [i..j]
                const DirectedCostDelta rev_2opt =
                    model.edge(before, order[j]) + model.edge(order[i], after) - removed +
                    (reversal[j] - reversal[i]);
                if (rev_2opt.better_than(best)) {
                    best = rev_2opt;
                    best_left = i;
                    best_right = j;
                    best_split = kNoNode;
                    best_rev_right = false;
                }

                // 2) Or-opt：重排相邻块 [mid..j]（长度 1..4），同时测试正序与反序插入
                auto eval_rotate = [&](std::size_t mid) {
                    const DirectedCostDelta removed_mid =
                        removed + model.edge(order[mid - 1u], order[mid]);
                    const DirectedCostDelta fwd =
                        model.edge(before, order[mid]) +
                        model.edge(order[j], order[i]) +
                        model.edge(order[mid - 1u], after) - removed_mid;
                    if (fwd.better_than(best)) {
                        best = fwd;
                        best_left = i;
                        best_right = j;
                        best_split = mid;
                        best_rev_right = false;
                    }
                    if (j > mid) {
                        const DirectedCostDelta rev_blk =
                            model.edge(before, order[j]) +
                            model.edge(order[mid], order[i]) +
                            model.edge(order[mid - 1u], after) - removed_mid +
                            (reversal[j] - reversal[mid]);
                        if (rev_blk.better_than(best)) {
                            best = rev_blk;
                            best_left = i;
                            best_right = j;
                            best_split = mid;
                            best_rev_right = true;
                        }
                    }
                };

                const std::size_t span_len = j - i;
                for (std::size_t len = 1u; len <= 4u && len <= span_len; ++len) {
                    const std::size_t mid_a = i + len;
                    const std::size_t mid_b = j + 1u - len;
                    eval_rotate(mid_a);
                    if (mid_b != mid_a) {
                        eval_rotate(mid_b);
                    }
                }
            }
        }

        if (best_left == kNoNode) {
            break;
        }
        if (best_split != kNoNode) {
            std::reverse(order.begin() + static_cast<std::ptrdiff_t>(best_left),
                         order.begin() + static_cast<std::ptrdiff_t>(best_split));
            if (!best_rev_right) {
                std::reverse(order.begin() + static_cast<std::ptrdiff_t>(best_split),
                             order.begin() + static_cast<std::ptrdiff_t>(best_right + 1u));
            }
        }
        std::reverse(order.begin() + static_cast<std::ptrdiff_t>(best_left),
                     order.begin() + static_cast<std::ptrdiff_t>(best_right + 1u));
    }
    return order;
}

std::vector<std::size_t> nearest_neighbor_seed(const std::vector<std::size_t>& members,
                                               std::size_t first_node,
                                               const DirectedCostModel& model) {
    std::vector<std::size_t> pending;
    pending.reserve(members.size());
    for (const std::size_t id : members) {
        if (id != first_node) {
            pending.push_back(id);
        }
    }
    std::vector<std::size_t> out;
    out.reserve(members.size());
    out.push_back(first_node);
    while (!pending.empty()) {
        const std::size_t from = out.back();
        std::size_t best_pos = 0;
        DirectedCostDelta best_d = model.edge(from, pending[0]);
        for (std::size_t i = 1u; i < pending.size(); ++i) {
            const DirectedCostDelta d = model.edge(from, pending[i]);
            if (d.better_than(best_d)) {
                best_d = d;
                best_pos = i;
            }
        }
        out.push_back(pending[best_pos]);
        pending.erase(pending.begin() + static_cast<std::ptrdiff_t>(best_pos));
    }
    return out;
}

std::vector<std::size_t> nearest_neighbor_from_prev(const std::vector<std::size_t>& members,
                                                    std::size_t previous,
                                                    const DirectedCostModel& model) {
    if (members.empty()) {
        return {};
    }
    std::size_t best_first = members[0];
    DirectedCostDelta best_d = model.edge(previous, best_first);
    for (std::size_t i = 1u; i < members.size(); ++i) {
        const DirectedCostDelta d = model.edge(previous, members[i]);
        if (d.better_than(best_d)) {
            best_d = d;
            best_first = members[i];
        }
    }
    return nearest_neighbor_seed(members, best_first, model);
}

std::vector<std::size_t> cheapest_insertion_cycle(const std::vector<std::size_t>& indices,
                                                  const DirectedCostModel& model) {
    const std::size_t m = indices.size();
    if (m <= 2u) {
        return indices;
    }
    // 从双向有限代价最远的一对节点起手，使初始子环张开全局凸包。
    std::size_t a = indices[0];
    std::size_t b = indices[1];
    double farthest = -1.0;
    for (std::size_t i = 0; i < m; ++i) {
        for (std::size_t j = i + 1u; j < m; ++j) {
            const double c1 = model.raw_cost(indices[i], indices[j]);
            const double c2 = model.raw_cost(indices[j], indices[i]);
            if (!std::isfinite(c1) || !std::isfinite(c2)) {
                continue;
            }
            const double d = c1 + c2;
            if (d > farthest) {
                farthest = d;
                a = indices[i];
                b = indices[j];
            }
        }
    }

    std::vector<std::size_t> tour{a, b};
    tour.reserve(m);
    std::vector<std::size_t> remaining;
    remaining.reserve(m - 2u);
    for (const std::size_t id : indices) {
        if (id != a && id != b) {
            remaining.push_back(id);
        }
    }

    while (!remaining.empty()) {
        std::size_t best_rem_i = 0;
        std::size_t best_insert_pos = 1u;
        DirectedCostDelta best_delta{std::numeric_limits<int>::max(), kInfCost};
        for (std::size_t ri = 0; ri < remaining.size(); ++ri) {
            const std::size_t node = remaining[ri];
            for (std::size_t pos = 0; pos < tour.size(); ++pos) {
                const std::size_t u = tour[pos];
                const std::size_t v = tour[(pos + 1u) % tour.size()];
                const DirectedCostDelta delta =
                    model.edge(u, node) + model.edge(node, v) - model.edge(u, v);
                if (delta.better_than(best_delta)) {
                    best_delta = delta;
                    best_rem_i = ri;
                    best_insert_pos = pos + 1u;
                }
            }
        }
        tour.insert(tour.begin() + static_cast<std::ptrdiff_t>(best_insert_pos),
                    remaining[best_rem_i]);
        remaining.erase(remaining.begin() + static_cast<std::ptrdiff_t>(best_rem_i));
    }
    return tour;
}

std::vector<std::size_t> build_cluster_guided_seed(const DirectedTourRequest& req,
                                                   const DirectedCostModel& model) {
    const std::size_t n = req.node_count;
    std::vector<std::size_t> all_idx(n);
    std::iota(all_idx.begin(), all_idx.end(), std::size_t{0});
    if (req.cluster_keys.size() != n) {
        return nearest_neighbor_from_prev(all_idx, kOriginNode, model);
    }

    std::map<int, std::vector<std::size_t>> grouped;
    for (std::size_t i = 0; i < n; ++i) {
        grouped[req.cluster_keys[i]].push_back(i);
    }
    std::vector<std::vector<std::size_t>> groups;
    groups.reserve(grouped.size());
    for (auto& [key, members] : grouped) {
        (void)key;
        groups.push_back(std::move(members));
    }
    const std::size_t gcount = groups.size();
    if (gcount <= 1u) {
        return nearest_neighbor_from_prev(all_idx, kOriginNode, model);
    }

    // 聚类间最小代表边代价矩阵
    std::vector<double> g_entry(gcount, kInfCost);
    std::vector<double> g_mat(gcount * gcount, kInfCost);
    for (std::size_t gi = 0; gi < gcount; ++gi) {
        for (const std::size_t u : groups[gi]) {
            g_entry[gi] = std::min(g_entry[gi], model.raw_cost(kOriginNode, u));
        }
        for (std::size_t gj = 0; gj < gcount; ++gj) {
            if (gi == gj) {
                g_mat[gi * gcount + gj] = 0.0;
                continue;
            }
            double best = kInfCost;
            for (const std::size_t u : groups[gi]) {
                for (const std::size_t v : groups[gj]) {
                    best = std::min(best, model.raw_cost(u, v));
                }
            }
            g_mat[gi * gcount + gj] = best;
        }
    }

    std::vector<std::size_t> g_order;
    const std::size_t exact_cap = std::min<std::size_t>(req.exact_cluster_limit, 14u);
    if (gcount <= exact_cap) {
        // 小规模聚类执行精确 Held-Karp 开环 DP（带显式 gaps 防止不可达聚类引发 NaN）。
        const std::size_t full = (std::size_t{1} << gcount) - 1u;
        std::vector<DirectedCostDelta> dp((full + 1u) * gcount,
                                          DirectedCostDelta{std::numeric_limits<int>::max(), kInfCost});
        std::vector<int> parent((full + 1u) * gcount, -1);
        auto g_edge = [&](std::size_t a, std::size_t b) -> DirectedCostDelta {
            const double s = (a == kOriginNode) ? g_entry[b] : g_mat[a * gcount + b];
            return std::isfinite(s) ? DirectedCostDelta{0, s} : DirectedCostDelta{1, 0.0};
        };
        for (std::size_t mask = 1u; mask <= full; ++mask) {
            for (std::size_t end = 0; end < gcount; ++end) {
                if ((mask & (std::size_t{1} << end)) == 0u) {
                    continue;
                }
                const std::size_t prior = mask ^ (std::size_t{1} << end);
                if (prior == 0u) {
                    dp[mask * gcount + end] = g_edge(kOriginNode, end);
                    continue;
                }
                for (std::size_t prev = 0; prev < gcount; ++prev) {
                    if ((prior & (std::size_t{1} << prev)) == 0u) {
                        continue;
                    }
                    const DirectedCostDelta cand =
                        dp[prior * gcount + prev] + g_edge(prev, end);
                    if (cand.better_than(dp[mask * gcount + end])) {
                        dp[mask * gcount + end] = cand;
                        parent[mask * gcount + end] = static_cast<int>(prev);
                    }
                }
            }
        }
        std::size_t last = 0;
        for (std::size_t i = 1u; i < gcount; ++i) {
            if (dp[full * gcount + i].better_than(dp[full * gcount + last])) {
                last = i;
            }
        }
        g_order.resize(gcount);
        std::size_t cur_mask = full;
        for (std::size_t k = gcount; k > 0u; --k) {
            g_order[k - 1u] = last;
            const int prev = parent[cur_mask * gcount + last];
            cur_mask ^= (std::size_t{1} << last);
            last = (prev >= 0) ? static_cast<std::size_t>(prev) : 0u;
        }
    } else {
        DirectedCostModel g_model{gcount, &g_mat, &g_entry};
        std::vector<std::size_t> g_ids(gcount);
        std::iota(g_ids.begin(), g_ids.end(), std::size_t{0});
        g_order = improve_directed_order(
            nearest_neighbor_from_prev(g_ids, kOriginNode, g_model),
            kOriginNode, g_model, /*closed=*/false, req.improvement_passes);
    }

    std::vector<std::size_t> seed;
    seed.reserve(n);
    for (const std::size_t gi : g_order) {
        const std::size_t prev = seed.empty() ? kOriginNode : seed.back();
        const auto& members = groups[gi];
        if (members.size() < 2u) {
            seed.insert(seed.end(), members.begin(), members.end());
            continue;
        }
        std::vector<std::size_t> best = improve_directed_order(
            nearest_neighbor_from_prev(members, prev, model),
            prev, model, /*closed=*/false, req.improvement_passes);
        DirectedCostDelta best_score = model.open_score(best, prev);
        const std::size_t tries = std::min<std::size_t>(members.size(), 8u);
        for (std::size_t t = 0; t < tries; ++t) {
            const std::size_t first_node = members[(t * members.size()) / tries];
            std::vector<std::size_t> cand = improve_directed_order(
                nearest_neighbor_seed(members, first_node, model),
                prev, model, /*closed=*/false, req.improvement_passes);
            const DirectedCostDelta sc = model.open_score(cand, prev);
            if (sc.better_than(best_score)) {
                best_score = sc;
                best = std::move(cand);
            }
        }
        seed.insert(seed.end(), best.begin(), best.end());
    }
    return seed;
}

} // namespace

DirectedTourResult optimize_directed_tour(const DirectedTourRequest& req) {
    DirectedTourResult out{};
    const std::size_t n = req.node_count;
    if (n == 0u || req.cost_matrix.size() != n * n) {
        return out;
    }

    DirectedCostModel model{
        n,
        &req.cost_matrix,
        req.entry_costs.size() == n ? &req.entry_costs : nullptr,
    };

    if (n == 1u) {
        out.order = {0u};
        out.cycle_cost = model.edge(0u, 0u);
        out.loop1_cost = model.entry_delta(0u);
        return out;
    }

    std::vector<std::size_t> all_idx(n);
    std::iota(all_idx.begin(), all_idx.end(), std::size_t{0});

    std::vector<std::size_t> cluster_seed = build_cluster_guided_seed(req, model);
    if (!req.closed_cycle) {
        out.order = improve_directed_order(std::move(cluster_seed), kOriginNode, model,
                                           /*closed=*/false, req.improvement_passes);
        out.cycle_cost = model.cycle_score(out.order);
        out.loop1_cost = model.open_score(out.order, kOriginNode);
        return out;
    }

    // 闭环多起点种子集合：聚类引导 + 多起点最近邻 + 最廉价插入（小中规模）。
    std::vector<std::vector<std::size_t>> seeds;
    seeds.push_back(improve_directed_order(std::move(cluster_seed), kOriginNode, model,
                                           /*closed=*/true, req.improvement_passes));

    const std::size_t nn_starts =
        std::min<std::size_t>(n, static_cast<std::size_t>(std::max(1, req.max_nn_starts)));
    for (std::size_t s = 0; s < nn_starts; ++s) {
        const std::size_t start_node = all_idx[(s * n) / nn_starts];
        seeds.push_back(improve_directed_order(
            nearest_neighbor_seed(all_idx, start_node, model),
            kOriginNode, model, /*closed=*/true, req.improvement_passes));
    }
    if (n <= req.cheapest_insertion_max_n) {
        seeds.push_back(improve_directed_order(
            cheapest_insertion_cycle(all_idx, model),
            kOriginNode, model, /*closed=*/true, req.improvement_passes));
    }

    std::vector<std::size_t> best_cycle = seeds[0];
    DirectedCostDelta best_score = model.cycle_score(best_cycle);
    for (std::size_t s = 1u; s < seeds.size(); ++s) {
        const DirectedCostDelta sc = model.cycle_score(seeds[s]);
        if (sc.better_than(best_score)) {
            best_score = sc;
            best_cycle = seeds[s];
        }
    }

    // 同时优化反向闭环（不对称上下坡/单向步进封禁下反向可能更优或切入更顺滑）。
    std::vector<std::size_t> rev_seed = best_cycle;
    std::reverse(rev_seed.begin(), rev_seed.end());
    std::vector<std::size_t> rev_cycle = improve_directed_order(
        std::move(rev_seed), kOriginNode, model, /*closed=*/true, req.improvement_passes);
    const DirectedCostDelta rev_score = model.cycle_score(rev_cycle);

    const bool allow_rev =
        rev_score.gaps <= best_score.gaps &&
        rev_score.seconds <= best_score.seconds + std::max(0.0, req.reverse_orientation_tolerance_sec);

    struct OrientationCand {
        const std::vector<std::size_t>* cycle = nullptr;
        DirectedCostDelta score{};
        bool is_reversed = false;
    };
    std::vector<OrientationCand> orientations;
    orientations.push_back({&best_cycle, best_score, false});
    if (allow_rev) {
        orientations.push_back({&rev_cycle, rev_score, true});
    }

    // 枚举全部切入点 k，最小化首圈总代价 Loop1 = CycleCost + entry[k] - edge(prev, k)，
    // 兼顾后续多圈循环最优与首圈从当前位置切入最短。
    const std::vector<std::size_t>* chosen_cycle = &best_cycle;
    DirectedCostDelta chosen_cycle_score = best_score;
    std::size_t best_entry = 0;
    DirectedCostDelta best_loop1{std::numeric_limits<int>::max(), kInfCost};
    bool chosen_reversed = false;

    for (const auto& ori : orientations) {
        const auto& cyc = *ori.cycle;
        for (std::size_t k = 0; k < cyc.size(); ++k) {
            const std::size_t prev = cyc[(k + cyc.size() - 1u) % cyc.size()];
            const DirectedCostDelta loop1 =
                ori.score + model.entry_delta(cyc[k]) - model.edge(prev, cyc[k]);
            if (loop1.better_than(best_loop1)) {
                best_loop1 = loop1;
                chosen_cycle = ori.cycle;
                chosen_cycle_score = ori.score;
                best_entry = k;
                chosen_reversed = ori.is_reversed;
            }
        }
    }

    out.order.reserve(chosen_cycle->size());
    for (std::size_t i = 0; i < chosen_cycle->size(); ++i) {
        out.order.push_back((*chosen_cycle)[(best_entry + i) % chosen_cycle->size()]);
    }
    out.cycle_cost = chosen_cycle_score;
    out.loop1_cost = best_loop1;
    out.reversed_orientation_chosen = chosen_reversed;
    return out;
}

// ---------------- Grid Transfer Matrix & End-to-End SpotTour Planner ----------------

namespace {

std::vector<double> run_single_source_grid_dijkstra(const WeightedTraversableGrid& grid,
                                                    Point raw_origin,
                                                    bool allow_diagonal) {
    const int w = grid.width();
    const int h = grid.height();
    const std::size_t total = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<double> dist(total, kInfCost);
    if (grid.empty()) {
        return dist;
    }

    Point origin = raw_origin;
    if (!grid.in_bounds(origin.x, origin.y) || !grid.is_walkable(origin.x, origin.y)) {
        const auto snapped = grid.nearest_walkable_cell(origin.x, origin.y, 10, false);
        if (!snapped.has_value()) {
            return dist;
        }
        origin = *snapped;
    }

    auto idx_of = [w](int gx, int gy) noexcept -> std::size_t {
        return static_cast<std::size_t>(gy) * static_cast<std::size_t>(w) +
               static_cast<std::size_t>(gx);
    };
    struct Node {
        double cost = 0.0;
        int idx = 0;
        bool operator>(const Node& rhs) const noexcept { return cost > rhs.cost; }
    };
    std::priority_queue<Node, std::vector<Node>, std::greater<Node>> pq;
    const std::size_t sidx = idx_of(origin.x, origin.y);
    dist[sidx] = 0.0;
    pq.push(Node{0.0, static_cast<int>(sidx)});

    constexpr int kDx8[8] = {1, -1, 0, 0, 1, 1, -1, -1};
    constexpr int kDy8[8] = {0, 0, 1, -1, 1, -1, 1, -1};
    const int dir_count = allow_diagonal ? 8 : 4;

    while (!pq.empty()) {
        const Node cur = pq.top();
        pq.pop();
        const auto cidx = static_cast<std::size_t>(cur.idx);
        if (cur.cost > dist[cidx] + 1e-9) {
            continue;
        }
        const int cx = cur.idx % w;
        const int cy = cur.idx / w;
        for (int d = 0; d < dir_count; ++d) {
            const int nx = cx + kDx8[d];
            const int ny = cy + kDy8[d];
            if (!grid.in_bounds(nx, ny)) {
                continue;
            }
            const double ec = grid.edge_cost(cx, cy, nx, ny);
            if (!std::isfinite(ec)) {
                continue;
            }
            const double nc = cur.cost + ec;
            const std::size_t nidx = idx_of(nx, ny);
            if (nc + 1e-9 < dist[nidx]) {
                dist[nidx] = nc;
                pq.push(Node{nc, static_cast<int>(nidx)});
            }
        }
    }
    return dist;
}

double continuous_heading_turn_sec(double from_yaw_deg,
                                   double to_yaw_deg,
                                   double sec_per_180) noexcept {
    if (!std::isfinite(sec_per_180) || sec_per_180 <= 0.0) {
        return 0.0;
    }
    const double diff = std::abs(angle_diff_deg(to_yaw_deg, from_yaw_deg));
    return (diff / 180.0) * sec_per_180;
}

} // namespace

GridTransferMatrix build_grid_transfer_matrix(const WeightedTraversableGrid& grid,
                                              Vec2d start_xy,
                                              const std::vector<FishingSpotCandidate>& spots,
                                              double meters_per_cell,
                                              double walk_mps,
                                              double heading_turn_sec_per_180,
                                              bool allow_diagonal) {
    GridTransferMatrix out{};
    const std::size_t n = spots.size();
    out.node_count = n;
    out.cost_matrix.assign(n * n, kInfCost);
    out.entry_costs.assign(n, kInfCost);
    if (n == 0u || grid.empty() || !std::isfinite(start_xy.x) || !std::isfinite(start_xy.y)) {
        return out;
    }

    const double scale = (std::isfinite(meters_per_cell) && meters_per_cell > 1e-6)
                             ? meters_per_cell
                             : 0.6;
    const double speed = (std::isfinite(walk_mps) && walk_mps > 1e-6) ? walk_mps : 2.895;
    const double cell_to_sec = scale / speed;
    const int w = grid.width();
    auto idx_of = [w](Point pt) noexcept -> std::size_t {
        return static_cast<std::size_t>(pt.y) * static_cast<std::size_t>(w) +
               static_cast<std::size_t>(pt.x);
    };

    // 起点到各候选 stand 的切入代价
    const Point start_pt{
        std::clamp(static_cast<int>(std::floor(start_xy.x)), 0, grid.width() - 1),
        std::clamp(static_cast<int>(std::floor(start_xy.y)), 0, grid.height() - 1),
    };
    const std::vector<double> start_dist =
        run_single_source_grid_dijkstra(grid, start_pt, allow_diagonal);
    for (std::size_t i = 0; i < n; ++i) {
        const Point dst = spots[i].stand;
        if (grid.in_bounds(dst.x, dst.y)) {
            const double d = start_dist[idx_of(dst)];
            if (std::isfinite(d)) {
                out.entry_costs[i] = d * cell_to_sec;
            }
        }
    }

    // 复用到相同 end_cell() 的 Dijkstra 距离表，避免重复搜索
    std::map<std::pair<int, int>, std::vector<double>> dist_cache;
    for (std::size_t a = 0; a < n; ++a) {
        const Point src = spots[a].end_cell();
        const std::pair<int, int> src_key{src.x, src.y};
        auto it = dist_cache.find(src_key);
        if (it == dist_cache.end()) {
            it = dist_cache.emplace(
                src_key, run_single_source_grid_dijkstra(grid, src, allow_diagonal)).first;
        }
        const auto& dist = it->second;
        for (std::size_t b = 0; b < n; ++b) {
            if (a == b) {
                out.cost_matrix[a * n + b] = 0.0;
                continue;
            }
            const Point dst = spots[b].stand;
            if (!grid.in_bounds(dst.x, dst.y)) {
                continue;
            }
            const double d = dist[idx_of(dst)];
            if (std::isfinite(d)) {
                out.cost_matrix[a * n + b] =
                    d * cell_to_sec +
                    continuous_heading_turn_sec(spots[a].body_yaw_deg,
                                                spots[b].body_yaw_deg,
                                                heading_turn_sec_per_180);
            }
        }
    }
    return out;
}

SpotTourPlanResult plan_spot_tour(const WeightedTraversableGrid& grid,
                                  Vec2d start_xy,
                                  const std::vector<FishingSpotCandidate>& candidates,
                                  const std::vector<WaterBodySpec>& bodies,
                                  const SpotTourPlanConfig& cfg,
                                  const DockDepartureResult* dock_dep) {
    SpotTourPlanResult out{};
    if (candidates.empty()) {
        out.coverage = report_body_coverage(bodies, {}, cfg.selector, false);
        return out;
    }

    std::vector<FishingSpotCandidate> selected_spots;
    if (!bodies.empty()) {
        auto sel = select_fishing_spots(candidates, bodies, cfg.selector);
        out.coverage = std::move(sel.coverage);
        out.selector_timed_out = sel.timed_out;
        selected_spots = std::move(sel.spots);
    } else {
        selected_spots = candidates;
    }
    if (selected_spots.empty()) {
        return out;
    }

    WeightedTraversableGrid plan_grid = grid;
    if (dock_dep != nullptr && !dock_dep->forbidden_dock.empty()) {
        apply_dock_apron_policy(plan_grid, *dock_dep, /*forbid_dock_cells=*/true,
                                /*exempt_departure_path=*/false);
    }

    const GridTransferMatrix mat = build_grid_transfer_matrix(
        plan_grid, start_xy, selected_spots,
        cfg.selector.meters_per_cell, cfg.selector.walk_mps,
        cfg.heading_turn_sec_per_180, cfg.allow_diagonal);

    DirectedTourRequest req{};
    req.node_count = mat.node_count;
    req.cost_matrix = mat.cost_matrix;
    req.entry_costs = mat.entry_costs;
    req.closed_cycle = cfg.closed_cycle;
    req.improvement_passes = cfg.improvement_passes;
    req.max_nn_starts = cfg.max_nn_starts;
    req.reverse_orientation_tolerance_sec = cfg.reverse_orientation_tolerance_sec;
    // 移动端连续摇杆按高程层轻量聚类即可，不强行按 PC 4/8 向视角硬切簇。
    req.cluster_keys.reserve(selected_spots.size());
    for (const auto& sp : selected_spots) {
        req.cluster_keys.push_back(sp.layer);
    }

    const DirectedTourResult tour = optimize_directed_tour(req);
    out.ordered_spots.reserve(tour.order.size());
    for (const std::size_t idx : tour.order) {
        out.ordered_spots.push_back(selected_spots[idx]);
    }
    out.cycle_cost = tour.cycle_cost;
    out.loop1_cost = tour.loop1_cost;
    return out;
}

} // namespace petit::nav
