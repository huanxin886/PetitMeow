#include "side_internal.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <sstream>
#include <tuple>
#include <utility>
#include <vector>

#include "../../task_internal.hpp"
#include "../woodcut_hold.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/nav/camera_control.hpp"
#include "petit/nav/woodcutting_vision.hpp"

namespace petit::nav {
namespace {

constexpr double kTileMatchPx = 60.0;
constexpr double kTileNewGapPx = 110.0;
constexpr double kFixAgreePx = 20.0;
constexpr double kShiftMaxPx = 95.0;
constexpr double kFixOneMaxPx = 40.0;
constexpr int kTileNMax = 8;
constexpr double kEndMatchPx = 60.0;
constexpr double kBlindFirstPx = 90.0;
constexpr double kBlindBackPx = 420.0;
constexpr double kNearOncePx = 160.0;
constexpr double kCornerNoTilePx = 70.0;
constexpr double kStartIgnorePx = 100.0;
constexpr double kBehindFarPx = 450.0;
constexpr double kBehindOkPx = 100.0;
constexpr double kFeetAbsorbPx = 260.0;
constexpr double kNearObsPx = 120.0;
constexpr double kFeetEndPx = 120.0;
constexpr double kEndTilePx = 60.0;

} // namespace

void SideLegTrack::moved(double du) noexcept {
    s_ += du;
    walked_ += std::abs(du);
}

SideObserveInfo SideLegTrack::observe(const SideSight& sight, int step) {
    SideObserveInfo info{};
    if (!sight.road.has_value()) {
        return info;
    }
    const SideRoad& road = *sight.road;

    // 1. 砍树点沙土砖：先整体校正 s_，再更新/新增。
    const auto row_tiles = sight.tiles_on(1);
    std::vector<std::pair<double, SideTile>> seen;
    seen.reserve(row_tiles.size());
    for (const auto& t : row_tiles) {
        const double u = s_ + (t.x - kSideOx) * (kSidePitchRoad / side_pitch_at(t.y));
        seen.emplace_back(u, t);
    }
    const double fix = align_tiles(seen);
    if (std::abs(fix) > 1e-6) {
        s_ += fix;
        info.fix = std::round(fix * 10.0) / 10.0;
        info.has_fix = true;
    }
    for (const auto& [u0, t] : seen) {
        const double u = u0 + fix;
        SideTileRec* rec = nearest_tile(u);
        if (rec != nullptr && std::abs(rec->u - u) <= kTileMatchPx) {
            const int n = std::min(rec->n, kTileNMax - 1);
            rec->u = (rec->u * static_cast<double>(n) + u) / static_cast<double>(n + 1);
            rec->n += 1;
            rec->last_step = step;
            const char kc = t.kind.empty() ? 'f' : t.kind[0];
            if (rec->kinds.find(kc) == std::string::npos) {
                rec->kinds.push_back(kc);
            }
        } else if (rec == nullptr || std::abs(rec->u - u) > kTileNewGapPx) {
            const double first_f = (step > 0) ? fwd(u) : std::max(0.0, fwd(u));
            SideTileRec nr{};
            nr.u = u;
            nr.n = 1;
            nr.first_step = step;
            nr.last_step = step;
            nr.kinds.push_back(t.kind.empty() ? 'f' : t.kind[0]);
            nr.first_fwd = first_f;
            tiles_.push_back(std::move(nr));
        }
    }
    std::sort(tiles_.begin(), tiles_.end(), [](const SideTileRec& a, const SideTileRec& b) {
        return a.u < b.u;
    });

    // 2. 前方道路终点/拐角。
    const SideRoadEnd& e = road.end(ahead_ > 0 ? "right" : "left");
    if (e.x.has_value()) {
        const double u_end = s_ + (*e.x - kSideOx);
        if (e.reason == "edge" || e.reason == "hidden") {
            record_passes(u_end);
        }
        if (!e.turn.empty()) {
            const double tx = e.turn_x.value_or(*e.x);
            end_seen(s_ + (tx - kSideOx), e.turn, step);
        } else if (e.reason == "stop") {
            end_seen(u_end, "stop", step);
        }
        info.end_reason = e.reason;
        info.end_turn = e.turn;
        info.end_fwd = std::round(fwd(u_end));
    }

    // 3. 脚下竖路（正站在拐角上）。
    const double near_edge = (ahead_ > 0) ? (kSideCharX1 - kSideOx) : (kSideOx - kSideCharX0);
    const bool end_near = !e.x.has_value() ||
                          ((e.reason == "stop" || e.reason == "hidden" || e.reason == "none") &&
                           std::abs(*e.x - kSideOx) <= near_edge + kFeetEndPx);
    if (road.feet_turn.size() == 1 && end_near) {
        const std::string& kind = road.feet_turn[0];
        double u_feet = s_;
        if (const auto it = road.feet_x.find(kind); it != road.feet_x.end()) {
            u_feet = s_ + (it->second - kSideOx);
        }
        end_seen(u_feet, kind, step);
        info.feet_turn = kind;
        ends_.erase(
            std::remove_if(ends_.begin(), ends_.end(), [&](const SideEndRec& r) {
                if (r.kind != kind) return false;
                const double df = fwd(r.u) - fwd(u_feet);
                if (!(df > 0.0 && df <= kFeetAbsorbPx && std::abs(r.u - u_feet) > kEndMatchPx)) {
                    return false;
                }
                double min_dist = 1e18;
                for (const auto& o : r.obs) min_dist = std::min(min_dist, o.dist);
                return min_dist > kNearObsPx;
            }),
            ends_.end());
    }
    return info;
}

double SideLegTrack::align_tiles(const std::vector<std::pair<double, SideTile>>& seen) const {
    std::vector<const SideTileRec*> recs;
    for (const auto& r : tiles_) {
        if (!(r.kinds == "i" && r.n <= 2)) {
            recs.push_back(&r);
        }
    }
    if (seen.empty() || recs.empty()) {
        return 0.0;
    }
    std::vector<double> cands;
    for (const auto& [u, _] : seen) {
        for (const auto* r : recs) {
            if (std::abs(r->u - u) <= kShiftMaxPx) {
                cands.push_back(std::round((r->u - u) * 10.0) / 10.0);
            }
        }
    }
    std::sort(cands.begin(), cands.end());
    cands.erase(std::unique(cands.begin(), cands.end()), cands.end());

    bool has_best = false;
    std::tuple<int, int, double> best_key{};
    std::vector<std::pair<double, int>> best_res;
    for (double d : cands) {
        std::vector<std::pair<double, int>> res;
        int sum_n = 0;
        for (const auto& [u, _] : seen) {
            const SideTileRec* best_r = nullptr;
            double best_diff = 1e18;
            for (const auto* r : recs) {
                const double diff = std::abs(r->u - (u + d));
                if (diff < best_diff) {
                    best_diff = diff;
                    best_r = r;
                }
            }
            if (best_r != nullptr && best_diff <= kFixAgreePx) {
                res.emplace_back(best_r->u - u, best_r->n);
                sum_n += best_r->n;
            }
        }
        if (res.empty()) continue;
        const auto key = std::make_tuple(static_cast<int>(res.size()), sum_n, -std::abs(d));
        if (!has_best || key > best_key) {
            has_best = true;
            best_key = key;
            best_res = std::move(res);
        }
    }
    if (!has_best || best_res.empty()) {
        return 0.0;
    }
    if (best_res.size() >= 2) {
        double sum = 0.0;
        for (const auto& [r, _] : best_res) sum += r;
        return sum / static_cast<double>(best_res.size());
    }
    const auto [r, n] = best_res[0];
    return (n >= 2 && std::abs(r) <= kFixOneMaxPx) ? (0.5 * r) : 0.0;
}

SideTileRec* SideLegTrack::nearest_tile(double u) {
    SideTileRec* best = nullptr;
    double best_d = 1e18;
    for (auto& r : tiles_) {
        const double d = std::abs(r.u - u);
        if (d < best_d) {
            best_d = d;
            best = &r;
        }
    }
    return best;
}

void SideLegTrack::end_seen(double u, const std::string& kind, int step) {
    for (double v : vetoed_) {
        if (std::abs(u - v) <= kEndMatchPx) return;
    }
    if (std::abs(u) < kStartIgnorePx) return;

    const double dist = std::abs(u - s_);
    for (auto& r : ends_) {
        if (r.kind == kind && std::abs(r.u - u) <= kEndMatchPx + 0.25 * dist) {
            r.obs.push_back(SideEndRec::Obs{u, dist, step});
            std::vector<SideEndRec::Obs> sorted_obs = r.obs;
            std::sort(sorted_obs.begin(), sorted_obs.end(), [](const auto& a, const auto& b) {
                return a.dist < b.dist;
            });
            const std::size_t take = std::min<std::size_t>(3, sorted_obs.size());
            std::vector<double> us;
            us.reserve(take);
            for (std::size_t i = 0; i < take; ++i) us.push_back(sorted_obs[i].u);
            std::sort(us.begin(), us.end());
            r.u = (take % 2 == 1) ? us[take / 2] : 0.5 * (us[take / 2 - 1] + us[take / 2]);
            r.seen += 1;
            r.last_step = step;
            return;
        }
    }
    SideEndRec rec{};
    rec.u = u;
    rec.kind = kind;
    rec.seen = 1;
    rec.passes = 0;
    rec.obs.push_back(SideEndRec::Obs{u, dist, step});
    rec.last_step = step;
    ends_.push_back(std::move(rec));
}

void SideLegTrack::record_passes(double u_road) {
    for (auto& r : ends_) {
        if (fwd(u_road) - fwd(r.u) >= kSidePassMarginPx && fwd(r.u) > -kSidePassBehindPx) {
            r.passes += 1;
        }
    }
}

const SideEndRec* SideLegTrack::stop_at() const {
    std::vector<const SideEndRec*> cands;
    for (const auto& r : ends_) {
        if (r.ok() && fwd(r.u) > -kBehindOkPx) {
            cands.push_back(&r);
        }
    }
    if (cands.empty()) {
        const SideEndRec* best_back = nullptr;
        double best_f = -1e18;
        for (const auto& r : ends_) {
            if (r.ok() && r.kind != "stop" && fwd(r.u) > -kBehindFarPx) {
                if (fwd(r.u) > best_f) {
                    best_f = fwd(r.u);
                    best_back = &r;
                }
            }
        }
        if (best_back != nullptr) {
            cands.push_back(best_back);
        }
    }
    std::vector<const SideEndRec*> turns;
    for (const auto& r : ends_) {
        if (r.kind != "stop" && !r.overruled()) turns.push_back(&r);
    }
    const SideEndRec* best = nullptr;
    double best_f = 1e18;
    for (const auto* r : cands) {
        if (r->kind == "stop") {
            bool near_turn = false;
            for (const auto* t : turns) {
                if (std::abs(t->u - r->u) <= 2.0 * kEndMatchPx) {
                    near_turn = true;
                    break;
                }
            }
            if (near_turn) continue;
        }
        if (fwd(r->u) < best_f) {
            best_f = fwd(r->u);
            best = r;
        }
    }
    return best;
}

SideEndRec* SideLegTrack::stop_at_mut() {
    const SideEndRec* c = stop_at();
    return const_cast<SideEndRec*>(c);
}

std::pair<std::string, std::optional<double>> SideLegTrack::ahead_end(const SideSight& sight) const {
    if (!sight.road.has_value()) {
        return {"none", std::nullopt};
    }
    const SideRoadEnd& e = sight.road->end(ahead_ > 0 ? "right" : "left");
    if (!e.x.has_value()) {
        return {e.reason, std::nullopt};
    }
    return {e.reason, (*e.x - kSideOx) * static_cast<double>(ahead_)};
}

SideTileRec* SideLegTrack::target(const SideEndRec* limit, double back_px) {
    std::vector<double> corners;
    for (const auto& e : ends_) {
        if (e.kind != "stop" && !e.overruled()) corners.push_back(e.u);
    }
    SideTileRec* best = nullptr;
    double best_f = 1e18;
    for (auto& r : tiles_) {
        bool near_corner = false;
        for (double c : corners) {
            if (std::abs(r.u - c) <= kCornerNoTilePx) {
                near_corner = true;
                break;
            }
        }
        if (near_corner) continue;
        const double f = fwd(r.u);
        if (r.chopped || (r.n < 2 && !(f >= -back_px && f <= kNearOncePx))) {
            continue;
        }
        if (f < -back_px && !(r.first_fwd < -kBlindFirstPx && f >= -kBlindBackPx)) {
            continue;
        }
        if (limit != nullptr) {
            const double lim_f = fwd(limit->u) + (limit->kind == "stop" ? kEndTilePx : -30.0);
            if (f > lim_f) continue;
        }
        if (f < best_f) {
            best_f = f;
            best = &r;
        }
    }
    return best;
}

void SideLegTrack::veto(const SideEndRec& rec) {
    vetoed_.push_back(rec.u);
    ends_.erase(
        std::remove_if(ends_.begin(), ends_.end(), [&](const SideEndRec& r) {
            return r.kind == rec.kind && std::abs(r.u - rec.u) < 1e-6;
        }),
        ends_.end());
}

std::string SideLegTrack::summary() const {
    std::ostringstream oss;
    oss << "s=" << static_cast<int>(std::lround(s_)) << " 砖[";
    bool first = true;
    for (const auto& r : tiles_) {
        const double f = fwd(r.u);
        if (f < -400.0 || f > 1400.0) continue;
        if (!first) oss << ",";
        first = false;
        oss << static_cast<int>(std::lround(r.u - s_)) << (r.chopped ? "v" : "") << (r.n >= 2 ? "" : "?");
    }
    if (first) oss << "-";
    oss << "] 前方[";
    first = true;
    for (const auto& r : ends_) {
        if (!first) oss << ",";
        first = false;
        const char* zh = (r.kind == "up") ? "上拐" : (r.kind == "down" ? "下拐" : "尽头");
        oss << zh << static_cast<int>(std::lround(r.u - s_)) << "(见" << r.seen;
        if (r.passes > 0) oss << "越" << r.passes;
        oss << ")";
    }
    if (first) oss << "-";
    oss << "]";
    return oss.str();
}

void SideRouteState::reset_on_network_recovered() noexcept {
    track = SideLegTrack(ahead);
    walk_mark_base = 0.0;
    pending_turn.reset();
    turn_bad = 0;
    turn_d = 0.0;
    no_road = 0;
    last_skew.reset();
    yaw_flips = 0;
    last_rail = 0.0;
    stuck = 0;
    align_tries = 0;
    corner_tries = 0;
    end_waits = 0;
    // 故意保留 yaw_cal：会话级灵敏度标定在重连后继续有效（对齐 PR #1061）。
}

namespace side_detail {

std::optional<double> side_grid_skew_deg(const ImageView& frame, const CoordMapper* mapper) {
    if (const auto est = estimate_route_yaw_deg(frame, mapper, /*clock_free=*/true); est.has_value()) {
        return est;
    }
    const auto sight = see_side_frame(frame);
    if (sight.road.has_value()) {
        return skew_from_side_slope(sight.road->k);
    }
    return std::nullopt;
}

SideWoodRun::SideWoodRun(TaskContext& c, const AutoWoodcuttingConfig& config)
    : ctx(c),
      cfg(config),
      joy(*c.touch, *c.mapper, *c.clock),
      safe(c.mapper->safe_rect()),
      width(c.mapper->frame_width()),
      height(c.mapper->frame_height()),
      scale(safe.h / 720.0),
      deadline(now() + 60.0 * cfg.effective_max_total_minutes()),
      state(config.tree_side == "right" ? -1 : +1) {
    joy.set_external_stop_probe([this] { return stopped(); });
}

double SideWoodRun::now() const { return ctx.clock->now_s(); }

bool SideWoodRun::stopped() const {
    return ctx.should_stop() || now() >= deadline || ctx.mapper->safe_rect() != safe ||
           ctx.mapper->frame_width() != width || ctx.mapper->frame_height() != height;
}

bool SideWoodRun::custom_deadline_reached() const {
    return cfg.custom_stop && !ctx.should_stop() && now() >= deadline &&
           ctx.mapper->safe_rect() == safe && ctx.mapper->frame_width() == width &&
           ctx.mapper->frame_height() == height;
}

bool SideWoodRun::finish_stop_if_deadline() {
    if (custom_deadline_reached()) {
        return complete("已达自定义最长时长");
    }
    return false;
}

void SideWoodRun::wait(double s) {
    if (s > 0.0 && !stopped()) {
        ctx.clock->sleep_s(s);
    }
}

Image SideWoodRun::capture() {
    if (stopped()) return {};
    auto f = ctx.frames->capture();
    if (!f.ok() || stopped() || f.value.width() != width || f.value.height() != height ||
        f.value.channels() < 3) {
        return {};
    }
    return std::move(f.value);
}

bool SideWoodRun::fail(std::string_view what) {
    if (!ctx.should_stop() && !custom_deadline_reached()) {
        petit::detail::emit_err(ctx, "白线砍树（侧向平移）：" + std::string(what));
    }
    return false;
}

bool SideWoodRun::complete(const std::string& reason) {
    if (ctx.should_stop()) return false;
    petit::detail::emit_ok(ctx, "白线砍树（侧向平移）：" + reason + "，完成 " +
                             std::to_string(state.trees) + " 棵");
    return true;
}

void SideWoodRun::break_vo() {
    prev_frame_ = {};
    prev_sight_.reset();
    has_last_walk_ = false;
    last_walk_px_ = 0.0;
    last_walk_dur_ = 0.0;
}

int SideWoodRun::drag_yaw_deg(double deg, bool damped, std::optional<double> ppd_override) {
    if (deg == 0.0) return 0;
    const auto ppd = state.yaw_cal.px_per_deg().has_value()
                         ? state.yaw_cal.px_per_deg()
                         : ppd_override;
    int dx = 0;
    if (ppd.has_value()) {
        const double gain = damped ? kYawAlignDamping : 1.0;
        const double step_deg =
            std::clamp(deg * gain, -kYawTurnStepMaxDeg, kYawTurnStepMaxDeg);
        dx = static_cast<int>(std::lround(step_deg * *ppd));
        if (damped) {
            const int cap = std::max(
                220, static_cast<int>(std::lround(kYawTurnStepMaxDeg * *ppd)));
            dx = std::clamp(dx, -cap, cap);
            const int min_dx = std::clamp(static_cast<int>(std::lround(*ppd)), 6, 16);
            if (std::abs(dx) < min_dx) {
                dx = (deg >= 0.0) ? min_dx : -min_dx;
            }
        }
    } else {
        dx = static_cast<int>(std::lround(deg * kYawUnscaledAlignPxPerDeg));
        dx = std::clamp(dx, -kYawProbeDx, kYawProbeDx);
        if (damped && std::abs(dx) < 12) {
            dx = (deg >= 0.0) ? 12 : -12;
        }
    }
    if (dx != 0) {
        SegmentedYawConfig ycfg{};
        ycfg.max_seg_px = 140.0;
        ycfg.min_rem_px = 0.5;
        ycfg.steps = 6;
        ycfg.step_dt_s = 0.018;
        ycfg.inter_seg_wait_s = 0.04;
        ycfg.wait_after_last = true;
        ycfg.release_before = true;
        ycfg.release_reason = TouchReleaseReason::SharpTurn;
        ycfg.stop_on_drag_fail = false;
        ycfg.even_split = true;
        ycfg.min_segments = 1;
        ycfg.max_segments = 6;
        (void)drag_yaw_segmented(
            joy, static_cast<double>(dx), ycfg, [this]() { return stopped(); }, [this](double s) { wait(s); });
        wait(kYawCameraSettleS);
    }
    return dx;
}

void SideWoodRun::quarter_turn(int k) {
    auto skew_fn = [this](const ImageView& f) {
        return side_grid_skew_deg(f, ctx.mapper);
    };
    (void)turn_quarter_closed_loop(ctx, joy, k, state.yaw_cal, skew_fn);
    break_vo();
}

void SideWoodRun::align_grid_yaw(int max_iters, double tol_deg) {
    auto skew_fn = [this](const ImageView& f) {
        return side_grid_skew_deg(f, ctx.mapper);
    };
    (void)align_camera_to_line_closed_loop(ctx, joy, state.yaw_cal, skew_fn, max_iters, tol_deg);
    break_vo();
}

std::optional<double> SideWoodRun::sight_skew(const SideSight& s) const {
    if (!s.road.has_value()) return std::nullopt;
    return skew_from_side_slope(s.road->k);
}

void SideWoodRun::align_yaw(int max_iters) {
    std::optional<double> prev_sk;
    std::optional<int> last_dx;
    std::optional<double> local_ppd;
    for (int it = 0; it < max_iters && !stopped(); ++it) {
        Image f = capture();
        if (f.empty()) break;
        const auto sg = see_side_frame(f.view());
        const auto sk = sight_skew(sg);
        if (!sk.has_value()) break;
        if (prev_sk.has_value() && last_dx.has_value()) {
            const double step_deg = unwrap_yaw_step_deg(*prev_sk, *sk, *last_dx);
            (void)state.yaw_cal.record(*last_dx, step_deg);
            if (!state.yaw_cal.px_per_deg().has_value() &&
                static_cast<double>(*last_dx) * step_deg > 0.0 &&
                std::abs(step_deg) >= kYawLocalSampleMinDeg) {
                const double est = std::abs(static_cast<double>(*last_dx)) / std::abs(step_deg);
                if (est >= kYawMinPxPerDeg && est <= kYawMaxPxPerDeg) {
                    local_ppd = est;
                }
            }
        }
        prev_sk = *sk;
        if (std::abs(*sk) <= kSideYawAlignDeg) break;
        last_dx = drag_yaw_deg(*sk, /*damped=*/true, local_ppd);
        break_vo();
    }
    break_vo();
}

bool SideWoodRun::startup() {
    const bool live_runtime = (ctx.resolver != nullptr || ctx.coastal_ai != nullptr);
    if (live_runtime && !stopped()) {
        (void)lock_top_down_pitch(ctx, joy, 5);
        wait(0.15);
    }
    Image frame = capture();
    if (frame.empty()) {
        return fail("开局截图失败");
    }
    SideSight sight = see_side_frame(frame.view());
    for (int attempt = 0; attempt < 2 && !stopped(); ++attempt) {
        if (sight.road.has_value()) {
            const auto& e = sight.road->end(state.ahead > 0 ? "right" : "left");
            if (e.x.has_value() && (e.reason == "edge" || std::abs(*e.x - kSideOx) >= kSideTurnAheadPx)) {
                break;
            }
        }
        if (detect_side_forward_road(frame.view())) {
            const int k = -state.ahead;
            petit::detail::emit_info(ctx, "侧向平移：开局检测到白线朝前方延伸，闭环旋转 90° 使镜头面向树侧");
            quarter_turn(k);
            break;
        }
        const auto yaw = estimate_route_yaw_deg(frame.view(), ctx.mapper, /*clock_free=*/true);
        if (!yaw.has_value() || std::abs(*yaw) <= 4.0) {
            break;
        }
        petit::detail::emit_info(ctx, "侧向平移：镜头与路网偏 " +
                                   std::to_string(static_cast<int>(std::lround(*yaw))) + "°，先闭环回正");
        align_grid_yaw(6, 4.0);
        frame = capture();
        if (frame.empty()) return fail("开局回正后截图失败");
        sight = see_side_frame(frame.view());
    }
    align_yaw(6);
    break_vo();
    return !stopped();
}

void SideWoodRun::walk_lateral(double px_screen) {
    auto& tr = state.track;
    if (px_screen * static_cast<double>(state.ahead) > 0.0) {
        double nearest_unsure = std::numeric_limits<double>::infinity();
        for (const auto& r : tr.tiles()) {
            const double f = tr.fwd(r.u);
            if (r.n < 2 && !r.chopped && f > kSideUnsureLookPx + 40.0) {
                nearest_unsure = std::min(nearest_unsure, f);
            }
        }
        if (std::isfinite(nearest_unsure)) {
            px_screen = static_cast<double>(state.ahead) *
                        std::min(std::abs(px_screen), nearest_unsure - kSideUnsureLookPx);
        }
    }
    const double dist = std::abs(px_screen);
    if (dist < 4.0) return;
    const double angle = (px_screen >= 0.0) ? 0.0 : kPi;
    const double dur = std::clamp(
        kSideWalkDeadS + std::max(0.0, dist - kSideStandGlidePx) / lat_speed_, 0.08, 2.0);
    last_walk_s0_ = tr.s();
    last_walk_px_ = px_screen;
    last_walk_dur_ = dur;
    has_last_walk_ = true;
    (void)joy.step_move(angle, 0.85, dur, true);
    wait(0.08);
}

void SideWoodRun::step_vertical(double dy_up_pos, double lo, double hi) {
    if (std::abs(dy_up_pos) < 3.0) return;
    const double angle = (dy_up_pos > 0.0) ? (-kPi * 0.5) : (kPi * 0.5);
    const double dur = std::clamp(
        kSideWalkDeadS + std::abs(dy_up_pos) / vert_speed_, lo, hi);
    (void)joy.step_move(angle, 0.80, dur, true);
    wait(0.08);
}

void SideWoodRun::learn_speed(double measured_dx, bool vo_ok) {
    if (!has_last_walk_) return;
    has_last_walk_ = false;
    const double moved = std::abs(measured_dx);
    if (!vo_ok) {
        state.track.moved(last_walk_px_);
        return;
    }
    state.stuck = (last_walk_dur_ >= kSideStuckMinS && moved < kSideStuckPx) ? (state.stuck + 1) : 0;
    if (last_walk_dur_ < kSideLearnMinS || moved < kSideLearnMinFrac * std::abs(last_walk_px_)) {
        return;
    }
    const double sample =
        (moved - kSideStandGlidePx) / std::max(0.05, last_walk_dur_ - kSideWalkDeadS);
    const double old = lat_speed_;
    double next = 0.7 * old + 0.3 * sample;
    next = std::clamp(next, old * (1.0 - kSideLearnMaxStep), old * (1.0 + kSideLearnMaxStep));
    lat_speed_ = std::clamp(next, kSideLatSpeedMin, kSideLatSpeedMax);
}

void SideWoodRun::count_walked() {
    const double w = state.track.walked();
    state.no_tile_px += std::max(0.0, w - state.walk_mark_base);
    state.walk_mark_base = w;
}

} // namespace side_detail
} // namespace petit::nav
