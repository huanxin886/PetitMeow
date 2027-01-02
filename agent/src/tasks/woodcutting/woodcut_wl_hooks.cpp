#include "woodcut_wl_hooks.hpp"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <unordered_map>
#include <utility>

#include "../task_internal.hpp"
#include "petit/common/math/angle.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "petit/nav/camera_control.hpp"
#include "petit/nav/pose_estimator.hpp"
#include "petit/perception/onnx/chop_viewgen_ai.hpp"
#include "petit/task_woodcut_pickup.hpp"

namespace petit::nav {

namespace {

// 低纹理土路 VO 返回 Unknown 时，只要帧已真实刷新且白线连续可跟进，允许按白线位移与有界步数兜底 ([H-05])。
constexpr int kMaxLowTextureFallbackSteps = 8;
constexpr int kTurnHintDecayFrames = 10;
constexpr double kPivotExitDeg = 18.0;

// 计算剔除 HUD 边距与角色中心动画框后的背景归一化灰度帧差 MAD（用于纯白雪地/极低纹理直道进展复核）。
double normalized_background_mad_excluding_char(const ImageView& prev_norm,
                                                const ImageView& cur_norm) noexcept {
    if (prev_norm.empty() || cur_norm.empty() || prev_norm.channels() != 1 || cur_norm.channels() != 1 ||
        prev_norm.width() != cur_norm.width() || prev_norm.height() != cur_norm.height()) {
        return 0.0;
    }
    const int w = prev_norm.width();
    const int h = prev_norm.height();
    const int x0 = w * 16 / 100;
    const int x1 = w * 84 / 100;
    const int y0 = h * 16 / 100;
    const int y1 = h * 84 / 100;
    const int cx0 = w * 38 / 100;
    const int cx1 = w * 62 / 100;
    const int cy0 = h * 32 / 100;
    const int cy1 = h * 70 / 100;
    double sum = 0.0;
    int cnt = 0;
    for (int y = y0; y < y1; y += 4) {
        const std::uint8_t* pr = prev_norm.row(y);
        const std::uint8_t* cr = cur_norm.row(y);
        const bool in_cy = (y >= cy0 && y < cy1);
        for (int x = x0; x < x1; x += 4) {
            if (in_cy && x >= cx0 && x < cx1) continue;
            sum += std::abs(static_cast<int>(pr[x]) - static_cast<int>(cr[x]));
            ++cnt;
        }
    }
    return (cnt > 0) ? (sum / static_cast<double>(cnt)) : 0.0;
}

std::mutex g_post_chop_mem_rail_mu;
std::unordered_map<const WoodcutHooks*, double> g_post_chop_mem_rail_x;

// 统计已砍记忆在给定横向平移 dx_720 下命中实时候选砖的数量（对齐上游 _memory_match_score）。
int count_memory_tile_matches(const ChopMemoryTracker& mem,
                              const std::vector<ChopTileCandidate>& tiles,
                              double progress_dy_720,
                              double dx_720) noexcept {
    if (tiles.empty() || mem.entries().empty()) {
        return 0;
    }
    const double match_px = active_chop_tile_profile().chop_memory_match_px_720;
    int hits = 0;
    for (const auto& t : tiles) {
        const double t_dx = t.across_720;
        const double t_dy = -t.along_720;
        for (const auto& m : mem.entries()) {
            const double dist = std::hypot((m.pred_dx_720 + dx_720) - t_dx,
                                           (m.pred_dy_720 + progress_dy_720) - t_dy);
            if (dist <= match_px) {
                ++hits;
                break;
            }
        }
    }
    return hits;
}

} // namespace

namespace detail {

void set_post_chop_mem_rail_x(const WoodcutHooks* owner, std::optional<double> rail_x_720) {
    if (owner == nullptr) return;
    std::lock_guard<std::mutex> lock(g_post_chop_mem_rail_mu);
    if (!rail_x_720.has_value() || !std::isfinite(*rail_x_720)) {
        g_post_chop_mem_rail_x.erase(owner);
        return;
    }
    if (g_post_chop_mem_rail_x.size() >= 64u &&
        g_post_chop_mem_rail_x.find(owner) == g_post_chop_mem_rail_x.end()) {
        g_post_chop_mem_rail_x.clear();
    }
    g_post_chop_mem_rail_x[owner] = *rail_x_720;
}

std::optional<double> take_post_chop_mem_rail_x(const WoodcutHooks* owner) {
    if (owner == nullptr) return std::nullopt;
    std::lock_guard<std::mutex> lock(g_post_chop_mem_rail_mu);
    const auto it = g_post_chop_mem_rail_x.find(owner);
    if (it == g_post_chop_mem_rail_x.end()) {
        return std::nullopt;
    }
    const double val = it->second;
    g_post_chop_mem_rail_x.erase(it);
    return val;
}

void clear_post_chop_mem_rail_x(const WoodcutHooks* owner) {
    if (owner == nullptr) return;
    std::lock_guard<std::mutex> lock(g_post_chop_mem_rail_mu);
    g_post_chop_mem_rail_x.erase(owner);
}

} // namespace detail

WoodcutHooks::WoodcutHooks(TaskContext& ctx,
                           const AutoWoodcuttingConfig& cfg,
                           const InlandSegmenterAI* inland_ai,
                           const ChopTileSegmenterAI* chop_tile_ai)
    : ctx_(ctx),
      cfg_(cfg),
      inland_ai_(inland_ai),
      chop_tile_ai_(chop_tile_ai),
      ops_(ctx, cfg, "白线砍树"),
      scale_(ops_.scale()),
      station_deadline_(ctx.clock->now_s() + cfg.nav_timeout_per_tree_s),
      eff_max_trees_(cfg.effective_max_trees()),
      eff_max_steps_(cfg.effective_max_steps()),
      step_budget_no_tree_(cfg.max_steps_without_tree > 0 ? std::max(1, cfg.max_steps_without_tree) : 0) {
    tile_tracker_.reset();
    chop_memory_.clear();
    detail::clear_post_chop_mem_rail_x(this);
    detail::init_pickup_on_move_guard(this, cfg_.pickup_on_move);
    scene_cache_.set_line_segmenter_tag(reinterpret_cast<std::uintptr_t>(inland_ai_));
    scene_cache_.set_tile_segmenter_tag(reinterpret_cast<std::uintptr_t>(chop_tile_ai_));
    if (!has_active_woodcutting_profile() && ctx_.resolver != nullptr) {
        fallback_profile_ = load_woodcutting_tuning_profile(ctx_.resolver);
    }
}

WoodcutHooks::~WoodcutHooks() {
    detail::clear_post_chop_mem_rail_x(this);
    detail::clear_pickup_on_move_guard(this);
}

void WoodcutHooks::set_line_segmenter(const InlandSegmenterAI* inland_ai) {
    inland_ai_ = inland_ai;
    scene_cache_.set_line_segmenter_tag(reinterpret_cast<std::uintptr_t>(inland_ai_));
}

void WoodcutHooks::set_tile_segmenter(const ChopTileSegmenterAI* chop_tile_ai) {
    chop_tile_ai_ = chop_tile_ai;
    scene_cache_.set_tile_segmenter_tag(reinterpret_cast<std::uintptr_t>(chop_tile_ai_));
}

void WoodcutHooks::clear_scene_cache() {
    scene_cache_.clear();
}

WoodcutHooks::StepStopKind WoodcutHooks::advance_and_check_steps() noexcept {
    ++trip_steps_;
    if (eff_max_steps_ > 0 && trip_steps_ >= eff_max_steps_) {
        return StepStopKind::MaxSteps;
    }
    if (step_budget_no_tree_ > 0 && (trip_steps_ - last_tree_step_) >= step_budget_no_tree_) {
        return StepStopKind::NoTreeBudget;
    }
    return StepStopKind::None;
}

WhiteLineHookResult WoodcutHooks::make_step_stop_result(StepStopKind kind) const {
    if (kind == StepStopKind::MaxSteps) {
        return {HookDecision::Complete,
                "已达单趟最大步数保护上限（" + std::to_string(trip_steps_) + " 步）"};
    }
    return {HookDecision::Abort,
            "连续 " + std::to_string(step_budget_no_tree_) +
                " 步没有砍到树，自动砍树停止（共完成 " + std::to_string(done_) +
                " 处砍树点）。请检查角色是否走偏了路线，或路线是否首尾相连成环。"};
}

WhiteLineHookResult WoodcutHooks::on_pitch_locked(VirtualJoystick& joy) {
    Image startup_frame = capture();
    if (!startup_frame.empty() && !ops_.ensure_axe_equipped(startup_frame, joy)) {
        return {HookDecision::Abort, "自动切换「镐斧」失败，请确认工具栏中包含镐斧后重试"};
    }
    return {};
}

WhiteLineHookResult WoodcutHooks::on_tick_begin() {
    step_progressed_ = false;
    pending_low_texture_verify_ = false;
    last_motion_progress_720_ = 0.0;
    if (now() >= station_deadline_) {
        return {HookDecision::Abort, "寻找下一站超时，已停止移动"};
    }
    return {};
}

WhiteLineHookResult WoodcutHooks::on_frame_motion(const ImageView& prev,
                                                  const ImageView& cur,
                                                  bool frame_changed,
                                                  VirtualJoystick& joy) {
    if (!frame_changed) {
        still_ = 0;
        step_progressed_ = false;
        pending_low_texture_verify_ = false;
        return {};
    }
    auto motion = route_motion_detail(prev, cur);
    if (motion.status == RouteMotionStatus::Unknown && motion.low_texture_vo) {
        // 冷蓝雪地/低对比夜景在原始 BGR 通道下易被动态水面 HSV 掩膜挖空导致 VO 报低纹理；
        // 复用与 SlidingWindowStallGuard 一致的单通道局部对比度归一化灰度 VO 复核真实背景位移，
        // 彻底避免白线拉直笔直前行时因 nearest/heading 零抖动而触发低纹理误中止。
        const Image norm_prev = normalize_luma_for_motion(prev);
        const Image norm_cur = normalize_luma_for_motion(cur);
        if (!norm_prev.empty() && !norm_cur.empty()) {
            const auto norm_vo = VisualOdometry2D{}.estimate(norm_prev.view(), norm_cur.view());
            if (norm_vo.valid && !norm_vo.match_failed &&
                norm_vo.inlier_cells >= std::max(1, norm_vo.required_inlier_cells)) {
                const double min_disp = std::max(
                    0.6, static_cast<double>(cur.height()) / active_line_route_profile().vo_min_disp_divisor);
                motion.vo_dx_px = norm_vo.dx_px;
                motion.vo_dy_px = norm_vo.dy_px;
                motion.low_texture_vo = false;
                motion.status = (std::hypot(norm_vo.dx_px, norm_vo.dy_px) < min_disp)
                                    ? RouteMotionStatus::NoProgress
                                    : RouteMotionStatus::Progress;
            } else if (normalized_background_mad_excluding_char(norm_prev.view(), norm_cur.view()) >= 2.5) {
                motion.vo_dx_px = 0.0;
                motion.vo_dy_px = 0.0;
                motion.low_texture_vo = false;
                motion.status = RouteMotionStatus::Progress;
            }
        }
    }
    if (motion.status == RouteMotionStatus::Unknown && motion.low_texture_vo) {
        // 画面已变但低纹理土路 VO 不可信：先观察白线连续性，再决定是否按白线兜底续走 ([H-05])。
        still_ = 0;
        pending_low_texture_verify_ = true;
    } else if (motion.status == RouteMotionStatus::NoProgress) {
        low_texture_steps_ = 0;
        if (++still_ == 1) still_since_ = now();
        if (still_ == 2) {
            // 连续两次无进展时先主动释放摇杆重置触点，防止虚拟摇杆漂移卡死。
            joy.release_all();
            wait(0.10);
        }
        if (still_ >= 3 && now() - still_since_ >= 2.5) {
            return {HookDecision::Abort, "连续移动后确认受阻"};
        }
    } else {
        still_ = 0;
        low_texture_steps_ = 0;
        step_progressed_ = true;
        const double disp_720 =
            std::hypot(motion.vo_dx_px, motion.vo_dy_px) / std::max(0.25, scale_);
        if (std::isfinite(disp_720) && disp_720 > 1.0) {
            last_motion_progress_720_ = std::clamp(disp_720, 15.0, 120.0);
        }
    }
    return {};
}

void WoodcutHooks::on_network_recovered() {
    still_ = 0;
    leg_pos_px_720_ = 0.0;
    behind_cleared_720_[0] = -1e9;
    behind_cleared_720_[1] = -1e9;
    pending_odometry_step_ = false;
    last_motion_progress_720_ = 0.0;
    untrusted_ready_.reset();
    behind_reveal_ = {};
    end_catchup_count_ = 0;
    missing_line_recovery_side_ = 0;
    missing_line_recovery_budget_ = 0;
    detail::clear_post_chop_mem_rail_x(this);
    detail::reset_pickup_on_move_guard_transient(this);
}

LineObservation WoodcutHooks::observe_internal(const ImageView& frame,
                                               double query_heading,
                                               bool returning,
                                               Image* out_recovery_wl,
                                               bool include_tiles,
                                               BehindRevealPick* out_behind_reveal,
                                               bool* out_tile_ahead,
                                               bool* out_has_opposite_pair,
                                               bool* out_has_unmasked_row_cand,
                                               std::optional<ChopTileCandidate>* out_untrusted_ready,
                                               std::vector<ChopTileCandidate>* out_fresh_tiles) {
    if (out_tile_ahead != nullptr) *out_tile_ahead = false;
    if (out_has_opposite_pair != nullptr) *out_has_opposite_pair = false;
    if (out_has_unmasked_row_cand != nullptr) *out_has_unmasked_row_cand = false;
    if (out_untrusted_ready != nullptr) out_untrusted_ready->reset();
    if (out_fresh_tiles != nullptr) out_fresh_tiles->clear();
    // 优先复用外层单帧入口（如 WhiteLineNavigator / on_startup_align / harvest）已绑定的同帧缓存，
    // 消除同帧多角度探测时的重复 reset_for_frame；未绑定时就地兜底绑定以共享 chop_tile_seg + inland_seg 缩放。
    std::optional<perception::onnx::ScopedFramePerception> local_fp_scope;
    if (!perception::onnx::ScopedFramePerception::matches_frame(frame)) {
        frame_perception_.reset_for_frame(frame, ops_.next_frame_seq());
        local_fp_scope.emplace(frame_perception_, /*detach_on_exit=*/true);
    }

    const int minute = server_minute();
    // 第一层白线分割缓存（#1584 + #777）：同帧 line_only -> full 升级与起步四向探测共享结果，零重复推理。
    std::shared_ptr<const InlandSegResult> inland_seg;
    if (inland_ai_ != nullptr && inland_ai_->ready()) {
        inland_seg = scene_cache_.get_or_compute_line(
            frame, frame.width(), frame.height(), [&]() -> std::shared_ptr<const InlandSegResult> {
                if (auto seg = inland_ai_->segment(frame, frame.width(), frame.height());
                    seg.has_value() && !seg->white_line_mask.empty()) {
                    return std::make_shared<InlandSegResult>(std::move(*seg));
                }
                return nullptr;
            });
    }

    // 第二层砍树点分割缓存（#1584 + #777）：控制帧跳过推理，且当 AI 白线掩膜全空（非白线画面）时跳过推理。
    const bool has_white_line_for_tiles =
        (inland_ai_ == nullptr) || (inland_seg != nullptr && inland_seg->white_line_px > 0);
    std::shared_ptr<const ChopTileSegResult> tile_seg;
    if (include_tiles && !returning && has_white_line_for_tiles &&
        chop_tile_ai_ != nullptr && chop_tile_ai_->ready()) {
        tile_seg = scene_cache_.get_or_compute_tile(
            frame, frame.width(), frame.height(),
            ChopTileSegmenterAI::kDefaultTileThr,
            ChopTileSegmenterAI::kDefaultGrowThr,
            ChopTileSegmenterAI::kDefaultSoilThr,
            [&]() -> std::shared_ptr<const ChopTileSegResult> {
                if (auto seg = chop_tile_ai_->segment(
                        frame, frame.width(), frame.height(),
                        ChopTileSegmenterAI::kDefaultTileThr,
                        ChopTileSegmenterAI::kDefaultSoilThr,
                        /*mask_hud_and_player=*/true,
                        ctx_.mapper,
                        ChopTileSegmenterAI::kDefaultGrowThr);
                    seg.has_value() && !seg->tile_mask.empty()) {
                    return std::make_shared<ChopTileSegResult>(std::move(*seg));
                }
                return nullptr;
            });
    }
    const bool use_ai_tiles = (tile_seg != nullptr && !tile_seg->tile_mask.empty());

    LineObservation obs{};
    bool observed = false;
    ImageView ai_wl_view{};
    if (inland_seg != nullptr && !inland_seg->white_line_mask.empty()) {
        ai_wl_view = inland_seg->white_line_mask.view();
        obs = observe_route(frame,
                            *ctx_.mapper,
                            query_heading,
                            "white_line",
                            {},
                            minute,
                            cfg_.sunrise,
                            cfg_.sunset,
                            /*wood_stations=*/include_tiles && !use_ai_tiles,
                            returning,
                            inland_seg->white_line_mask.view(),
                            inland_seg->water_mask_small.view(),
                            inland_seg->soil_mask.view(),
                            /*prefer_neural_white_line=*/true);
        bool used_cv_fallback = false;
        if (obs.status == RouteStatus::Lost) {
            const auto fallback_obs = observe_route(frame,
                                                    *ctx_.mapper,
                                                    query_heading,
                                                    "white_line",
                                                    {},
                                                    minute,
                                                    cfg_.sunrise,
                                                    cfg_.sunset,
                                                    /*wood_stations=*/include_tiles && !use_ai_tiles,
                                                    returning,
                                                    inland_seg->white_line_mask.view(),
                                                    inland_seg->water_mask_small.view(),
                                                    inland_seg->soil_mask.view(),
                                                    /*prefer_neural_white_line=*/false);
            if (fallback_obs.status == RouteStatus::Follow || fallback_obs.status == RouteStatus::End) {
                obs = fallback_obs;
                used_cv_fallback = true;
            }
        }
        // 所有状态均向 snap.fused_mask 填入真实白线掩膜（严禁 Follow/Ambiguous 留空退回整片 soil_mask 污染臂长与横向偏移）。
        if (out_recovery_wl != nullptr) {
            const bool need_cv_sandwich =
                (obs.status == RouteStatus::Lost || obs.status == RouteStatus::End ||
                 used_cv_fallback || inland_seg->white_line_px < 120);
            *out_recovery_wl = fuse_inland_white_line_mask(frame,
                                                           inland_seg->white_line_mask.view(),
                                                           inland_seg->water_mask_small.view(),
                                                           ctx_.mapper,
                                                           /*include_soil_sandwich=*/need_cv_sandwich,
                                                           inland_seg->soil_mask.view());
        }
        observed = true;
    }
    if (!observed) {
        obs = observe_route(frame,
                            *ctx_.mapper,
                            query_heading,
                            "white_line",
                            {},
                            minute,
                            cfg_.sunrise,
                            cfg_.sunset,
                            /*wood_stations=*/include_tiles && !use_ai_tiles,
                            returning);
    }

    // 若外层未挂任务级 ScopedWoodcuttingProfile（如直接单测 WoodcutHooks），在局部函数栈上临时挂载兜底快照，
    // 严格保持纯栈 LIFO 作用域并供下方里程平移与 chop_tile 纯函数读取一致阈值。
    std::optional<ScopedWoodcuttingProfile> local_wc_scope;
    if (!has_active_woodcutting_profile() && fallback_profile_ != nullptr) {
        local_wc_scope.emplace(fallback_profile_.get());
    }

    // 预提取本帧实时砍树砖（供 #1803 砍树后 260px 限幅 rail_x 记忆对账评估 unshifted_better 与后续追踪共享）。
    const bool route_has_rail =
        (obs.status == RouteStatus::Follow || obs.status == RouteStatus::End) && obs.nearest.x > 0;
    std::vector<ChopTileCandidate> raw_fresh;
    if (use_ai_tiles && include_tiles && !returning &&
        (obs.status == RouteStatus::Follow || obs.status == RouteStatus::End)) {
        raw_fresh = extract_chop_tile_candidates(
            tile_seg->tile_mask.view(), obs.feet, obs.heading, scale_, /*using_ai=*/true);
    }

    // 消费上一拍 on_step_progress 登记的待结算步进里程：此时 on_frame_motion(prev, cur) 已算出本步真实 VO，
    // 且 obs.nearest 已反映本步最新横向位置，实现零 1-tick 滞后的同拍精确平移（并在 NoProgress 受阻帧跳过误推进）。
    const double step_progress_for_reconcile = 0.0;
    bool reconciled_post_chop = false;
    if (route_has_rail) {
        if (const auto mem_rail = detail::take_post_chop_mem_rail_x(this); mem_rail.has_value()) {
            const double cur_rail_x_720 =
                static_cast<double>(obs.nearest.x) / std::max(0.25, scale_);
            const double cand_dx = cur_rail_x_720 - *mem_rail;
            const bool unshifted_better =
                !raw_fresh.empty() &&
                (count_memory_tile_matches(chop_memory_, raw_fresh, step_progress_for_reconcile, 0.0) >
                 count_memory_tile_matches(chop_memory_, raw_fresh, step_progress_for_reconcile, cand_dx));
            const PostChopMemoryReconcileResult rec =
                compute_post_chop_memory_reconcile(mem_rail, cur_rail_x_720, unshifted_better);
            if (rec.applied) {
                chop_memory_.shift(rec.dx_720, 0.0);
                tile_tracker_.shift(rec.dx_720, 0.0);
                reconciled_post_chop = true;
            }
        }
    }
    if (pending_odometry_step_) {
        pending_odometry_step_ = false;
        if (still_ == 0) {
            const double step_progress_720 =
                (last_motion_progress_720_ > 0.0) ? last_motion_progress_720_ : pending_step_fallback_720_;
            double rail_shift_720 = 0.0;
            if (!reconciled_post_chop && has_prev_route_ &&
                (obs.status == RouteStatus::Follow || obs.status == RouteStatus::End)) {
                rail_shift_720 = std::clamp(
                    static_cast<double>(obs.nearest.x - prev_nearest_.x) / std::max(0.25, scale_),
                    -40.0, 40.0);
            }
            chop_memory_.shift(rail_shift_720, step_progress_720);
            tile_tracker_.shift(rail_shift_720, step_progress_720);
            leg_pos_px_720_ += step_progress_720;
        }
        last_motion_progress_720_ = 0.0;
    }

    if (use_ai_tiles && include_tiles && !returning &&
        (obs.status == RouteStatus::Follow || obs.status == RouteStatus::End)) {
        const auto& chop_cfg = chop_tile_profile();
        const auto fresh = chop_memory_.absorb_and_filter(raw_fresh, 0.0);
        if (out_fresh_tiles != nullptr) {
            *out_fresh_tiles = fresh;
        }
        auto trusted = tile_tracker_.update_and_filter(
            fresh, 0.0, 0.0, chop_cfg.task_ai_trust_area_px_720);
        // 正常直道保持紧凑停步容差（默认 42px）防止提前斜跨；仅当已达白线断尾端头（RouteStatus::End）
        // 无法继续沿白线前迈时，放宽至 78px 收割紧邻端头的最后一对末站树木。
        const double ready_along_tol_720 =
            (obs.status == RouteStatus::End)
                ? std::max(chop_cfg.ready_along_tol_720, 78.0)
                : chop_cfg.ready_along_tol_720;
        const double row_mask_tol_720 = std::max(62.0, ready_along_tol_720 + 20.0);
        auto filter_masked = [&](std::vector<ChopTileCandidate>& list) {
            if (chopped_row_side_mask_ == 0) return;
            list.erase(std::remove_if(list.begin(),
                                      list.end(),
                                      [&](const ChopTileCandidate& t) {
                                          if (std::abs(t.along_720) > row_mask_tol_720) return false;
                                          const int bit = (t.side < 0) ? 1 : (t.side > 0 ? 2 : 0);
                                          return (chopped_row_side_mask_ & bit) != 0;
                                      }),
                       list.end());
        };
        if (chopped_row_side_mask_ != 0 && out_has_unmasked_row_cand != nullptr) {
            for (const auto& t : fresh) {
                if (std::abs(t.along_720) <= row_mask_tol_720) {
                    const int bit = (t.side < 0) ? 1 : (t.side > 0 ? 2 : 0);
                    if (bit != 0 && (chopped_row_side_mask_ & bit) == 0) {
                        *out_has_unmasked_row_cand = true;
                        break;
                    }
                }
            }
        }
        filter_masked(trusted);
        const auto pick = pick_trusted_chop_station(
            trusted, ready_along_tol_720, /*allow_opposite_pair=*/true);
        if (pick.ambiguous) {
            obs.status = RouteStatus::Ambiguous;
            obs.station_side = 0;
            obs.station = {};
        } else if (pick.found) {
            obs.station_side = pick.side;
            obs.station = pick.station;
            if (out_has_opposite_pair != nullptr) {
                *out_has_opposite_pair = pick.has_opposite_pair;
            }
        } else {
            if (out_untrusted_ready != nullptr) {
                auto unmasked_fresh = fresh;
                filter_masked(unmasked_fresh);
                const ChopTileCandidate* best_u = nullptr;
                double best_abs = ready_along_tol_720;
                for (const auto& t : unmasked_fresh) {
                    const double abs_a = std::abs(t.along_720);
                    if (abs_a <= best_abs) {
                        best_abs = abs_a;
                        best_u = &t;
                    }
                }
                if (best_u != nullptr) {
                    *out_untrusted_ready = *best_u;
                }
            }
            if (out_tile_ahead != nullptr) {
                for (const auto& t : trusted) {
                    if (t.along_720 > ready_along_tol_720 && t.along_720 <= 135.0) {
                        *out_tile_ahead = true;
                        break;
                    }
                }
                if (!*out_tile_ahead) {
                    // 曾连续看到但当前暂时钻入树冠下、即将到达脚下行的站点也触发慢步减速，防止高速冲过（#777）。
                    for (const auto& s : tile_tracker_.tracked_tiles()) {
                        if (s.misses > 0 && s.hits >= chop_cfg.seen_tile_min_hits &&
                            s.pred_along_720 > ready_along_tol_720 && s.pred_along_720 <= 170.0) {
                            *out_tile_ahead = true;
                            break;
                        }
                    }
                }
            }
            if (out_behind_reveal != nullptr) {
                bool has_behind_cand = false;
                for (const auto& t : fresh) {
                    if (-t.along_720 > chop_cfg.behind_reveal_min_dy_720) {
                        has_behind_cand = true;
                        break;
                    }
                }
                double behind_px_720 = 0.0;
                if (has_behind_cand) {
                    Image cv_wl;
                    ImageView wl_v = ai_wl_view;
                    if (wl_v.empty()) {
                        cv_wl = extract_soil_sandwich_white_line(frame, {}, ctx_.mapper);
                        wl_v = cv_wl.view();
                    }
                    behind_px_720 = analyze_white_line_geometry(wl_v, obs.feet, scale_).behind_px_720;
                }
                BehindRevealContext bctx{};
                bctx.behind_px_720 = behind_px_720;
                bctx.leg_pos_px_720 = leg_pos_px_720_;
                bctx.cleared_up_to_720[0] = behind_cleared_720_[0];
                bctx.cleared_up_to_720[1] = behind_cleared_720_[1];
                bctx.chop_memory = &chop_memory_;
                last_behind_ctx_ = bctx;
                last_fresh_tiles_ = fresh;
                *out_behind_reveal = pick_behind_reveal_station(fresh, bctx);
            }
        }
    }
    return obs;
}

std::optional<WhiteLineSnapshot> WoodcutHooks::custom_observe(const ImageView& frame, double heading) {
    observed_heading_ = heading;
    behind_reveal_ = {};
    untrusted_ready_.reset();
    last_fresh_tiles_.clear();
    tile_ahead_ = false;
    has_opposite_pair_ = false;
    bool has_unmasked_row_cand = false;
    if (!leaving_ && chopped_row_side_mask_ != 0 &&
        chopped_row_mask_step_ >= 0 && (trip_steps_ - chopped_row_mask_step_) >= 2) {
        chopped_row_side_mask_ = 0;
        chopped_row_mask_step_ = -1;
    }

    WhiteLineSnapshot snap{};
    Image recovery_wl;
    snap.route = observe_internal(frame,
                                  heading,
                                  leaving_,
                                  &recovery_wl,
                                  /*include_tiles=*/!leaving_,
                                  &behind_reveal_,
                                  &tile_ahead_,
                                  &has_opposite_pair_,
                                  &has_unmasked_row_cand,
                                  &untrusted_ready_);
    if (!leaving_ && chopped_row_side_mask_ != 0 && !snap.route.station_side && !has_unmasked_row_cand) {
        chopped_row_side_mask_ = 0;
        chopped_row_mask_step_ = -1;
    }
    // 非 Follow 且非可进站末端 End（包括 Lost / Ambiguous / leaving 中的 End）清零停滞计数，对齐原版语义。
    if (snap.route.status != RouteStatus::Follow &&
        !(snap.route.status == RouteStatus::End && snap.route.station_side != 0 && !leaving_)) {
        still_ = 0;
    }
    if (!recovery_wl.empty()) {
        snap.fused_mask = std::move(recovery_wl);
    } else if (snap.route.status == RouteStatus::Lost || snap.route.status == RouteStatus::End) {
        snap.fused_mask = extract_soil_sandwich_white_line(frame, {}, ctx_.mapper);
    }
    populate_white_line_snapshot_arms(snap, scale_);
    return snap;
}

std::optional<WhiteLineSnapshot> WoodcutHooks::custom_observe_line_only(const ImageView& frame,
                                                                        double heading) {
    observed_heading_ = heading;
    WhiteLineSnapshot snap{};
    Image recovery_wl;
    snap.route = observe_internal(frame, heading, leaving_, &recovery_wl, /*include_tiles=*/false);
    if (snap.route.status != RouteStatus::Follow) {
        still_ = 0;
    }
    if (!recovery_wl.empty()) {
        snap.fused_mask = std::move(recovery_wl);
    } else if (snap.route.status == RouteStatus::Lost || snap.route.status == RouteStatus::End) {
        snap.fused_mask = extract_soil_sandwich_white_line(frame, {}, ctx_.mapper);
    }
    populate_white_line_snapshot_arms(snap, scale_);
    return snap;
}

WhiteLineHookResult WoodcutHooks::on_frame_observed(Image& frame,
                                                    int forward_steps,
                                                    const WhiteLineSnapshot& snap,
                                                    VirtualJoystick& joy) {
    const auto& route = snap.route;
    if (route.status == RouteStatus::End && (!route.station_side || leaving_)) {
        still_ = 0;
        return {};
    }

    if (pending_low_texture_verify_) {
        const bool ahead_progressed =
            has_prev_route_ && prev_ahead_px_720_ > 0.0 && snap.ahead_px_720 > 0.0 &&
            std::abs(snap.ahead_px_720 - prev_ahead_px_720_) >= 8.0;
        const bool route_progressed =
            route.station_side != 0 || ahead_progressed ||
            (has_prev_route_ &&
             (std::hypot(route.nearest.x - prev_nearest_.x, route.nearest.y - prev_nearest_.y) >= 2.0 * scale_ ||
              std::abs(common::wrap_rad_pi(route.heading - prev_heading_)) >= 0.03));
        if (route_progressed) {
            low_texture_steps_ = 0;
            step_progressed_ = true;
        } else if (++low_texture_steps_ > kMaxLowTextureFallbackSteps) {
            return {HookDecision::Abort, "低纹理路段连续移动未确认进展，已停止推杆"};
        }
    }

    // #1803：主循环一旦在安全阈值内重新稳定看到白线，立即清除残留横向找线提示。
    if (snap.rail_x_720.has_value() && std::abs(snap.lateral_offset_720) <= kRailOffRoadPx) {
        clear_missing_line_recovery_hint();
    }

    // 弯向记忆（TURN_HINT）与转正退出门限：为直角弯脱线重获提供优先弯向；
    // 同时接入 #1713 corner_here 守卫：无当前帧实见分支且前方白线仍延续（>= kPeekLegMinPx=150px）时，
    // 清除历史雪地边缘残留弯向记忆，避免误判拐角。
    if (route.status == RouteStatus::Follow) {
        const double turn_rad = common::wrap_rad_pi(route.angle - observed_heading_);
        const double turn_deg = std::abs(turn_rad) * (180.0 / common::kPi);
        const bool corner_here = should_turn_at_corner_here(
            snap.has_near_branch || turn_hint_sign_ != 0,
            snap.has_near_branch,
            snap.ahead_px_720,
            /*ahead_gap_px_720=*/0.0);
        if (route.bend || turn_deg >= 32.0) {
            turn_hint_sign_ = (turn_rad >= 0.0) ? 1 : -1;
            turn_hint_decay_ = kTurnHintDecayFrames;
            pivot_turn_active_ = true;
        } else if (!snap.has_near_branch && !corner_here && peek_leg_is_valid(snap.ahead_px_720)) {
            pivot_turn_active_ = false;
            turn_hint_sign_ = 0;
            turn_hint_decay_ = 0;
        } else if (pivot_turn_active_ && turn_deg <= kPivotExitDeg) {
            pivot_turn_active_ = false;
        } else if (turn_hint_decay_ > 0 && --turn_hint_decay_ == 0) {
            turn_hint_sign_ = 0;
        }
    }

    if (leaving_) {
        // 每次采收后必须真实推进至少 2 步并重新经过普通白线，防止静止/抖动帧或离站跳过 tile 推理时过早解除冷却导致同站复砍。
        if (route.station_side ||
            std::hypot(route.nearest.x - route.feet.x, route.nearest.y - route.feet.y) > 22.0 * scale_) {
            clear_steps_ = 0;
        } else if (steps_since_harvest_ >= 2 && step_progressed_ && ++clear_steps_ >= 2) {
            leaving_ = false;
            chopped_row_side_mask_ = 0;
            chopped_row_mask_step_ = -1;
        }
    }

    // 若外层未挂任务级 ScopedWoodcuttingProfile（如独立/自定义配置调用），挂载兜底快照确保下述纯函数阈值一致。
    std::optional<ScopedWoodcuttingProfile> local_wc_scope;
    if (!has_active_woodcutting_profile() && fallback_profile_ != nullptr) {
        local_wc_scope.emplace(fallback_profile_.get());
    }

    const bool has_route_continuation =
        snap.has_near_branch || peek_leg_is_valid(snap.ahead_px_720) ||
        snap.up_px >= 24 || snap.left_px >= 24 || snap.right_px >= 24;

    // 1. 首见未信任露角砖（如 280 <= area < 650）：原地等 0.06s 重抓一帧复核，严禁修改 tile_tracker_ misses。
    if (!route.station_side && !leaving_ && untrusted_ready_.has_value() &&
        chop_tile_ai_ != nullptr && chop_tile_ai_->ready() && !stopped()) {
        const ChopTileCandidate cand = *untrusted_ready_;
        untrusted_ready_.reset();
        wait(0.06);
        if (stopped()) {
            return {HookDecision::SkipStep, ""};
        }
        if (Image confirm_frame = capture(); !confirm_frame.empty()) {
            const auto seg = scene_cache_.get_or_compute_tile(
                confirm_frame.view(), confirm_frame.width(), confirm_frame.height(),
                ChopTileSegmenterAI::kDefaultTileThr,
                ChopTileSegmenterAI::kDefaultGrowThr,
                ChopTileSegmenterAI::kDefaultSoilThr,
                [&]() -> std::shared_ptr<const ChopTileSegResult> {
                    if (auto r = chop_tile_ai_->segment(
                            confirm_frame.view(), confirm_frame.width(), confirm_frame.height(),
                            ChopTileSegmenterAI::kDefaultTileThr, ChopTileSegmenterAI::kDefaultSoilThr,
                            /*mask_hud_and_player=*/true, ctx_.mapper, ChopTileSegmenterAI::kDefaultGrowThr);
                        r.has_value() && !r->tile_mask.empty()) {
                        return std::make_shared<ChopTileSegResult>(std::move(*r));
                    }
                    return nullptr;
                });
            if (seg != nullptr && !seg->tile_mask.empty()) {
                const auto confirm_fresh = extract_chop_tile_candidates(
                    seg->tile_mask.view(), route.feet, route.heading, scale_, /*using_ai=*/true);
                if (const auto confirmed = confirm_untrusted_ready_tile(cand, confirm_fresh, chop_memory_);
                    confirmed.has_value()) {
                    const auto& chop_cfg = chop_tile_profile();
                    // 已通过双帧复核的半露砖直接晋升追踪并允许停步盲进站兜底，防止树冠晃动或末站单帧波动导致误跳过。
                    tile_tracker_.promote_twin(confirmed->side, confirmed->across_720, confirmed->along_720);
                    bool pair_found = false;
                    for (const auto& t : confirm_fresh) {
                        if (t.side == -confirmed->side &&
                            std::abs(t.along_720) <= chop_cfg.ready_along_tol_720 &&
                            std::abs(t.along_720 - confirmed->along_720) <= chop_cfg.opposite_pair_tol_720 &&
                            !chop_memory_.is_chopped_candidate(t)) {
                            tile_tracker_.promote_twin(t.side, t.across_720, t.along_720);
                            pair_found = true;
                            break;
                        }
                    }
                    frame = std::move(confirm_frame);
                    still_ = 0;
                    low_texture_steps_ = 0;
                    has_opposite_pair_ = has_opposite_pair_ || pair_found;
                    pending_harvest_blind_canopy_ = true;
                    pending_harvest_has_continuation_ = has_route_continuation;
                    pending_harvest_route_ = route;
                    pending_harvest_route_.station_side = confirmed->side;
                    pending_harvest_route_.station = confirmed->center;
                    return {HookDecision::PauseAndAct, ""};
                }
            }
        }
    }

    // 2. 曾连续多帧看到（或同排对侧预登记）但当前恰好钻入树冠下的脚下行站点，按预测位置进站。
    if (!route.station_side && !leaving_ && chop_tile_ai_ != nullptr && chop_tile_ai_->ready()) {
        const auto hidden = tile_tracker_.find_hidden_ready(
            route.feet, route.heading, scale_, chop_tile_profile().ready_along_tol_720,
            &chop_memory_, chopped_row_side_mask_);
        if (hidden.has_value()) {
            still_ = 0;
            low_texture_steps_ = 0;
            pending_harvest_blind_canopy_ = true;
            pending_harvest_has_continuation_ = has_route_continuation;
            pending_harvest_route_ = route;
            pending_harvest_route_.station_side = hidden->side;
            pending_harvest_route_.station = hidden->center;
            return {HookDecision::PauseAndAct, ""};
        }
    }

    // 3. #762 密集树冠下身后晚露点位短距回退补砍（由分侧单调水位 + ChopMemoryTracker 防重砍，不误拦对侧）。
    if (behind_reveal_.found && !route.station_side && !leaving_ && forward_steps > 0) {
        const auto& chop_cfg = chop_tile_profile();
        constexpr double kWalkSpeedPxS = 220.0;
        constexpr double kBackwardTurnS = 0.08;
        const double max_back_s = std::max(0.16, chop_cfg.behind_reveal_max_back_s);
        const double back_s = std::clamp(
            kBackwardTurnS + std::max(0.0, behind_reveal_.back_dist_720 - 6.0) / kWalkSpeedPxS,
            0.16, max_back_s);
        const double expect_back_px = kWalkSpeedPxS * std::max(0.0, back_s - kBackwardTurnS);
        const int s_idx = (behind_reveal_.side < 0) ? 0 : 1;
        const double back_angle = common::wrap_rad_pi(observed_heading_ + common::kPi);
        PETIT_DBG_LOG(ctx_, "[WOODCUT] behind_reveal side=" + std::to_string(behind_reveal_.side) +
                                " dist=" + std::to_string(static_cast<int>(std::lround(behind_reveal_.back_dist_720))) +
                                " back_s=" + std::to_string(static_cast<int>(std::lround(back_s * 1000.0))) + "ms");
        if (!stopped() && joy.step_move(back_angle, 0.72, back_s, /*release_after=*/true)) {
            behind_cleared_720_[s_idx] = std::max(
                behind_cleared_720_[s_idx],
                (leg_pos_px_720_ - behind_reveal_.back_dist_720) + chop_cfg.behind_reveal_clear_margin_720);
            joy.release_all();
            wait(0.08);
            if (stopped()) {
                return {HookDecision::SkipStep, ""};
            }
            // 仅在后退真正执行且未停机时预登记同排对侧完整砖（必须在 shift 之前，以对齐退步前坐标）。
            const bool promoted_behind_twin =
                promote_behind_reveal_twins(last_fresh_tiles_, behind_reveal_, last_behind_ctx_, tile_tracker_) > 0;
            if (Image settled = capture(); !settled.empty()) {
                // 先在 settled 帧上读取白线位置与实时砍树砖（结果进入 scene_cache_，后续完整观测零重复推理），
                // 用实测回退位移与横向漂移精确修正记忆与追踪器，并在砖再次钻回树冠下时按估算坐标进站（#777）。
                const double expect_dy = behind_reveal_.back_dist_720 - expect_back_px;
                const auto line_probe = observe_internal(
                    settled.view(), observed_heading_, /*returning=*/false, nullptr, /*include_tiles=*/false);
                const bool line_valid =
                    (line_probe.status == RouteStatus::Follow || line_probe.status == RouteStatus::End);
                double rail_shift_back = 0.0;
                if (line_valid && (route.status == RouteStatus::Follow || route.status == RouteStatus::End)) {
                    rail_shift_back = std::clamp(
                        static_cast<double>(line_probe.nearest.x - route.nearest.x) / std::max(0.25, scale_),
                        -150.0, 150.0);
                }

                double actual_back_px = expect_back_px;
                if (line_valid && chop_tile_ai_ != nullptr && chop_tile_ai_->ready()) {
                    const auto settled_tile = scene_cache_.get_or_compute_tile(
                        settled.view(), settled.width(), settled.height(),
                        ChopTileSegmenterAI::kDefaultTileThr,
                        ChopTileSegmenterAI::kDefaultGrowThr,
                        ChopTileSegmenterAI::kDefaultSoilThr,
                        [&]() -> std::shared_ptr<const ChopTileSegResult> {
                            if (auto r = chop_tile_ai_->segment(
                                    settled.view(), settled.width(), settled.height(),
                                    ChopTileSegmenterAI::kDefaultTileThr, ChopTileSegmenterAI::kDefaultSoilThr,
                                    /*mask_hud_and_player=*/true, ctx_.mapper, ChopTileSegmenterAI::kDefaultGrowThr);
                                r.has_value() && !r->tile_mask.empty()) {
                                return std::make_shared<ChopTileSegResult>(std::move(*r));
                            }
                            return nullptr;
                        });
                    if (settled_tile != nullptr && !settled_tile->tile_mask.empty()) {
                        const auto live_tiles = extract_chop_tile_candidates(
                            settled_tile->tile_mask.view(), line_probe.feet, line_probe.heading, scale_,
                            /*using_ai=*/true);
                        double best_err = 65.0;
                        for (const auto& t : live_tiles) {
                            if (t.side != behind_reveal_.side) continue;
                            const double t_dy = -t.along_720;
                            const double err = std::abs(t_dy - expect_dy);
                            if (err <= best_err) {
                                best_err = err;
                                actual_back_px = behind_reveal_.back_dist_720 - t_dy;
                            }
                        }
                    }
                }

                chop_memory_.shift(rail_shift_back, -actual_back_px);
                tile_tracker_.shift(rail_shift_back, -actual_back_px);
                leg_pos_px_720_ = std::max(0.0, leg_pos_px_720_ - actual_back_px);

                bool reobs_has_opposite_pair = false;
                const auto reobs = observe_internal(
                    settled.view(),
                    observed_heading_,
                    /*returning=*/false,
                    /*out_recovery_wl=*/nullptr,
                    /*include_tiles=*/true,
                    /*out_behind_reveal=*/nullptr,
                    /*out_tile_ahead=*/nullptr,
                    &reobs_has_opposite_pair);
                if (reobs.status == RouteStatus::Follow || reobs.status == RouteStatus::End) {
                    // 仅接受与本次回退目标同侧（或本次刚晋升的未砍同排对侧）的站点，防止回退里程漂移误重砍对侧已砍树。
                    if (reobs.station_side != 0 &&
                        (reobs.station_side == behind_reveal_.side || promoted_behind_twin)) {
                        frame = std::move(settled);
                        still_ = 0;
                        low_texture_steps_ = 0;
                        has_opposite_pair_ = reobs_has_opposite_pair || promoted_behind_twin;
                        pending_harvest_blind_canopy_ = false;
                        pending_harvest_has_continuation_ = has_route_continuation;
                        pending_harvest_route_ = reobs;
                        return {HookDecision::PauseAndAct, ""};
                    }
                    // 退回脚下行后若目标砖再次钻入密集树冠遮挡，按修正后的估算坐标盲进站补砍（对齐上游 #762/#777）。
                    const double ux = std::cos(reobs.heading);
                    const double uy = std::sin(reobs.heading);
                    const double est_across = behind_reveal_.across_720 + rail_shift_back;
                    const double est_along = -expect_dy;
                    const double est_dx = (ux * est_along - uy * est_across) * scale_;
                    const double est_dy = (uy * est_along + ux * est_across) * scale_;
                    frame = std::move(settled);
                    still_ = 0;
                    low_texture_steps_ = 0;
                    has_opposite_pair_ = promoted_behind_twin;
                    pending_harvest_blind_canopy_ = true;
                    pending_harvest_has_continuation_ = has_route_continuation;
                    pending_harvest_route_ = reobs;
                    pending_harvest_route_.station_side = behind_reveal_.side;
                    pending_harvest_route_.station = {
                        static_cast<int>(std::lround(static_cast<double>(reobs.feet.x) + est_dx)),
                        static_cast<int>(std::lround(static_cast<double>(reobs.feet.y) + est_dy)),
                    };
                    return {HookDecision::PauseAndAct, ""};
                }
                return {HookDecision::SkipStep, ""};
            }
            chop_memory_.shift(0.0, -expect_back_px);
            tile_tracker_.shift(0.0, -expect_back_px);
            leg_pos_px_720_ = std::max(0.0, leg_pos_px_720_ - expect_back_px);
            return {HookDecision::SkipStep, ""};
        }
    }

    if (route.station_side && !leaving_) {
        still_ = 0;
        low_texture_steps_ = 0;
        pending_harvest_blind_canopy_ = false;
        pending_harvest_has_continuation_ = has_route_continuation;
        pending_harvest_route_ = route;
        return {HookDecision::PauseAndAct, ""};
    }

    // 4. 沿白线砍树移步间隙随手拾取（pickup_on_move 默认 false，开启后在非进站移步间隙顺手拾取可见木材/水果）：
    //    - 复用 has_woodcut_pickup_pill / interact_woodcut_pill 自动排除雪球与友邻对话；
    //    - 受背包满停机检测、单趟/无树步数上限与防同点死循环冷却保护。
    if (cfg_.pickup_on_move && forward_steps > 0 && route.status == RouteStatus::Follow && !stopped()) {
        const PickupOnMoveGuard guard = detail::snapshot_pickup_on_move_guard(this);
        const PickupOnMoveSkipReason decision = guard.evaluate(
            forward_steps, trip_steps_, eff_max_steps_, step_budget_no_tree_, last_tree_step_);
        if (decision == PickupOnMoveSkipReason::StepBudgetReached) {
            return make_step_stop_result(StepStopKind::MaxSteps);
        }
        if (decision == PickupOnMoveSkipReason::NoTreeBudgetReached) {
            return make_step_stop_result(StepStopKind::NoTreeBudget);
        }
        if (decision == PickupOnMoveSkipReason::Allowed) {
            if (ops_.is_bag_or_tool_stopped(frame.view())) {
                detail::update_pickup_on_move_guard(this, forward_steps, 0, /*bag_full=*/true);
                return {HookDecision::Abort, "随手拾取检测到背包已满或工具耐久耗尽，已安全停止"};
            }
            if (ops_.has_pickup_pill(frame.view())) {
                joy.release_all(TouchReleaseReason::Interact);
                int picked_actions = 0;
                const bool interact_ok = ops_.interact_pill(
                    frame, joy, /*shake=*/false, /*quiet_if_missing=*/true, &picked_actions);
                if (stopped() || !interact_ok) {
                    detail::update_pickup_on_move_guard(this, forward_steps, picked_actions, /*bag_full=*/false);
                    if (custom_deadline_reached()) {
                        joy.release_all();
                        return {HookDecision::Complete, "已达自定义最长时长"};
                    }
                    return {HookDecision::Abort, "移步间隙随手拾取未确认或已停止"};
                }
                const bool bag_full = ops_.is_bag_or_tool_stopped(frame.view());
                detail::update_pickup_on_move_guard(this, forward_steps, picked_actions, bag_full);
                if (bag_full) {
                    return {HookDecision::Abort, "随手拾取检测到背包已满或工具耐久耗尽，已安全停止"};
                }
                PETIT_DBG_LOG(ctx_, "[WOODCUT] pickup_on_move step=" + std::to_string(forward_steps) +
                                        " holds=" + std::to_string(picked_actions));
                still_ = 0;
                low_texture_steps_ = 0;
                if (const auto stop_kind = advance_and_check_steps(); stop_kind != StepStopKind::None) {
                    return make_step_stop_result(stop_kind);
                }
                return {HookDecision::SkipStep, ""};
            }
        }
    }
    return {};
}

WhiteLineHookResult WoodcutHooks::on_pause_act(Image& frame,
                                               double heading,
                                               VirtualJoystick& joy) {
    PETIT_OP_SPAN(common::OpCategory::Action, "chop");
    const LineObservation route = pending_harvest_route_;
    const int side_bit = (route.station_side < 0) ? 1 : 2;
    last_fatal_reason_.clear();
    const HarvestOutcome outcome = harvest(route, frame, joy, heading);
    if (outcome == HarvestOutcome::Fatal) {
        if (custom_deadline_reached()) {
            joy.release_all();
            return {HookDecision::Complete, "已达自定义最长时长"};
        }
        return {HookDecision::Abort, last_fatal_reason_};
    }
    const bool station_settled = (outcome == HarvestOutcome::Done || outcome == HarvestOutcome::EmptyOrCooldown);
    if (station_settled) {
        std::optional<ScopedWoodcuttingProfile> local_wc_scope;
        if (!has_active_woodcutting_profile() && fallback_profile_ != nullptr) {
            local_wc_scope.emplace(fallback_profile_.get());
        }
        chopped_row_side_mask_ |= side_bit;
        const double ux = std::cos(route.heading);
        const double uy = std::sin(route.heading);
        const double inv_s = 1.0 / std::max(0.25, scale_);
        const double raw_dx = static_cast<double>(route.station.x - route.feet.x) * inv_s;
        const double raw_dy = static_cast<double>(route.station.y - route.feet.y) * inv_s;
        const double along_720 = ux * raw_dx + uy * raw_dy;
        const double across_720 = -uy * raw_dx + ux * raw_dy;
        const double mem_dy = -along_720;
        chop_memory_.record(across_720, mem_dy);
        tile_tracker_.prune_chopped(chop_memory_);
        const int side_idx = (route.station_side < 0) ? 0 : 1;
        behind_cleared_720_[side_idx] = std::max(
            behind_cleared_720_[side_idx],
            (leg_pos_px_720_ - mem_dy) + chop_tile_profile().behind_reveal_clear_margin_720);

        if (outcome == HarvestOutcome::Done) {
            ++done_;
            consecutive_empty_chops_ = 0;
            last_tree_step_ = trip_steps_;
            petit::detail::emit_woodcutting_progress(ctx_, done_, "confirmed");
            petit::detail::emit_info(ctx_, "站点命中已确认，本次完成 " + std::to_string(done_) + " 棵");
            if (eff_max_trees_ > 0 && done_ >= eff_max_trees_) {
                return {HookDecision::Complete,
                        cfg_.custom_stop ? "已达到自定义砍树上限" : "已达到采集上限"};
            }
        } else {
            if (++consecutive_empty_chops_ >= 4) {
                return {HookDecision::Abort, "连续 4 处砍树站点均未确认命中，请检查斧头工具或站位后重试"};
            }
        }
        // 仅在无任何前向/侧向续臂（非拐角顶点树）时按末站完成，避免砍完 90° 拐角旁树木后跳过拐弯提前退出。
        if (route.status == RouteStatus::End && !pending_harvest_has_continuation_ &&
            (!has_opposite_pair_ || chopped_row_side_mask_ == 3)) {
            return (done_ > 0)
                       ? WhiteLineHookResult{HookDecision::Complete, "已完成开放路线末站"}
                       : WhiteLineHookResult{HookDecision::Abort, "已到尽头，未确认任何砍树站点"};
        }
    } else if (route.status == RouteStatus::End && !pending_harvest_has_continuation_) {
        return (done_ > 0)
                   ? WhiteLineHookResult{HookDecision::Complete, "已到开放路线尽头"}
                   : WhiteLineHookResult{HookDecision::Abort, "已到尽头，未确认任何砍树站点"};
    }
    station_deadline_ = now() + cfg_.nav_timeout_per_tree_s;
    // 双侧对称沙土站点（左右同行两棵树）：砍完或跳过一侧后留在同行并屏蔽该侧，直接砍对侧树，不再跳过对侧。
    if (station_settled && has_opposite_pair_ && chopped_row_side_mask_ != 3) {
        leaving_ = false;
        chopped_row_mask_step_ = trip_steps_;
    } else {
        leaving_ = true;
        chopped_row_side_mask_ = 0;
        chopped_row_mask_step_ = -1;
    }
    clear_steps_ = 0;
    steps_since_harvest_ = 0;
    pivot_turn_active_ = false;
    has_prev_route_ = false;
    pending_odometry_step_ = false;
    last_motion_progress_720_ = 0.0;
    return {};
}

WhiteLineHookResult WoodcutHooks::on_step_progress(int /*forward_steps*/,
                                                   const WhiteLineSnapshot& snap) {
    // 仅按相邻有效步的真实航向增量累加（配合 on_corner_turned 的 90° 转角累加），
    // 避免导航器在出角步/大偏角将 heading_ 重置为正上方时，每步重复叠加同一偏角导致直走数步误报成环。
    if (snap.route.status == RouteStatus::Follow && has_prev_route_) {
        total_turn_ += common::wrap_rad_pi(snap.route.heading - prev_heading_);
    }
    if (std::abs(total_turn_) > 1.96 * common::kPi) {
        return {HookDecision::Abort, "路线疑似成环，防止重复采集"};
    }
    if (const auto stop_kind = advance_and_check_steps(); stop_kind != StepStopKind::None) {
        return make_step_stop_result(stop_kind);
    }
    // 登记待结算步进里程，待下一帧抓图并经 on_frame_motion 计算真实 VO 后在 observe_internal 同拍精确平移。
    pending_odometry_step_ = true;
    pending_step_fallback_720_ = snap.route.bend ? 38.0 : 55.0;
    if (leaving_) {
        ++steps_since_harvest_;
    } else if (chopped_row_side_mask_ != 0 &&
               chopped_row_mask_step_ >= 0 && (trip_steps_ - chopped_row_mask_step_) >= 2) {
        chopped_row_side_mask_ = 0;
        chopped_row_mask_step_ = -1;
    }
    // PR #1803：nav.advance 正常步进后立即清空遗留横向恢复方向/预算与旧锚点，防止泄漏至后续弯道或丢线分支。
    {
        PostAdvanceRecoveryState rec{
            missing_line_recovery_side_,
            missing_line_recovery_budget_,
            detail::take_post_chop_mem_rail_x(this),
        };
        reconcile_recovery_after_advance(
            rec, LineAdvanceKind::Forward, snap.rail_x_720.has_value(), snap.rail_x_720, 0.0);
        missing_line_recovery_side_ = rec.return_side;
        missing_line_recovery_budget_ = rec.return_budget;
        detail::clear_post_chop_mem_rail_x(this);
    }
    prev_nearest_ = snap.route.nearest;
    prev_heading_ = snap.route.heading;
    prev_ahead_px_720_ = snap.ahead_px_720;
    has_prev_route_ = true;
    return {};
}

WhiteLineHookResult WoodcutHooks::on_recovery_step(int side_sign) {
    if (side_sign != 0) {
        turn_hint_sign_ = side_sign;
        turn_hint_decay_ = kTurnHintDecayFrames;
    } else {
        // PR #1803：jog_reverted / 越角回退无线分支清空遗留横向恢复方向与预算，
        // 并在无 prev_rail_x 时按既有锚点或上一拍白线 X 锚定 mem_rail_x 供后续对账。
        PostAdvanceRecoveryState rec{
            missing_line_recovery_side_,
            missing_line_recovery_budget_,
            detail::take_post_chop_mem_rail_x(this),
        };
        const std::optional<double> prev_view_rail =
            (has_prev_route_ && prev_nearest_.x > 0)
                ? std::optional<double>(static_cast<double>(prev_nearest_.x) / std::max(0.25, scale_))
                : std::nullopt;
        reconcile_recovery_after_advance(
            rec, LineAdvanceKind::JogReverted, /*nav_has_prev_rail_x=*/false, prev_view_rail, 0.0);
        missing_line_recovery_side_ = rec.return_side;
        missing_line_recovery_budget_ = rec.return_budget;
        detail::set_post_chop_mem_rail_x(this, rec.mem_rail_x_720);
    }
    leg_pos_px_720_ = 0.0;
    behind_cleared_720_[0] = -1e9;
    behind_cleared_720_[1] = -1e9;
    pending_odometry_step_ = false;
    last_motion_progress_720_ = 0.0;
    untrusted_ready_.reset();
    behind_reveal_ = {};
    end_catchup_count_ = 0;
    if (const auto stop_kind = advance_and_check_steps(); stop_kind != StepStopKind::None) {
        return make_step_stop_result(stop_kind);
    }
    return {};
}

WhiteLineHookResult WoodcutHooks::on_corner_before_turn(Image& /*frame*/,
                                                        double /*heading*/,
                                                        VirtualJoystick& /*joy*/) {
    pivot_turn_active_ = false;
    has_prev_route_ = false;
    pending_odometry_step_ = false;
    last_motion_progress_720_ = 0.0;
    untrusted_ready_.reset();
    behind_reveal_ = {};
    return {};
}

void WoodcutHooks::on_corner_turned(int quarter_turns) {
    std::optional<ScopedWoodcuttingProfile> local_wc_scope;
    if (!has_active_woodcutting_profile() && fallback_profile_ != nullptr) {
        local_wc_scope.emplace(fallback_profile_.get());
    }
    if (std::abs(quarter_turns) == 1) {
        total_turn_ += static_cast<double>(quarter_turns) * (common::kPi * 0.5);
    }
    chop_memory_.rotate_quarter_turns(quarter_turns);
    tile_tracker_.rotate_quarter_turns(quarter_turns);
    leg_pos_px_720_ = 0.0;
    behind_cleared_720_[0] = -1e9;
    behind_cleared_720_[1] = -1e9;
    pending_odometry_step_ = false;
    last_motion_progress_720_ = 0.0;
    leaving_ = false;
    clear_steps_ = 0;
    steps_since_harvest_ = 0;
    chopped_row_side_mask_ = 0;
    chopped_row_mask_step_ = -1;
    untrusted_ready_.reset();
    behind_reveal_ = {};
    end_catchup_count_ = 0;
    missing_line_recovery_side_ = 0;
    missing_line_recovery_budget_ = 0;
    detail::clear_post_chop_mem_rail_x(this);
    detail::reset_pickup_on_move_guard_transient(this);
}

int WoodcutHooks::consume_missing_line_recovery_side() {
    if (missing_line_recovery_side_ == 0 || missing_line_recovery_budget_ <= 0) {
        missing_line_recovery_side_ = 0;
        missing_line_recovery_budget_ = 0;
        return 0;
    }
    --missing_line_recovery_budget_;
    const int side = missing_line_recovery_side_;
    if (missing_line_recovery_budget_ <= 0) {
        missing_line_recovery_side_ = 0;
    }
    return side;
}

void WoodcutHooks::clear_missing_line_recovery_hint() {
    missing_line_recovery_side_ = 0;
    missing_line_recovery_budget_ = 0;
}

WhiteLineHookResult WoodcutHooks::on_dead_end(int /*uturn_count*/,
                                              Image& frame,
                                              double heading,
                                              VirtualJoystick& joy) {
    // 对齐上游 #1801：终点判定前检查脚下旁（含遮挡隐匿）与身后晚露（turn_margin=0）尚未砍伐的任务点，
    // 使用只读记忆过滤（不重复改动 tile_tracker_）并受限于 kRouteEndCatchupMax 次上限。
    if (!stopped() && end_catchup_count_ < kRouteEndCatchupMax) {
        std::optional<ScopedWoodcuttingProfile> local_wc_scope;
        if (!has_active_woodcutting_profile() && fallback_profile_ != nullptr) {
            local_wc_scope.emplace(fallback_profile_.get());
        }
        Image fresh_frame = capture();
        if (!fresh_frame.empty()) {
            frame = std::move(fresh_frame);
        }
        if (!frame.empty()) {
            const auto& chop_cfg = chop_tile_profile();
            const Point feet = route_feet(*ctx_.mapper);
            const auto line_probe = observe_internal(
                frame.view(), heading, /*returning=*/false, nullptr, /*include_tiles=*/false);
            double behind_px_720 = last_behind_ctx_.behind_px_720;
            if (!line_probe.mask.empty()) {
                behind_px_720 = analyze_white_line_geometry(line_probe.mask.view(), feet, scale_).behind_px_720;
            }
            std::vector<ChopTileCandidate> raw_tiles;
            if (chop_tile_ai_ != nullptr && chop_tile_ai_->ready()) {
                const auto tile_res = scene_cache_.get_or_compute_tile(
                    frame.view(), frame.width(), frame.height(),
                    ChopTileSegmenterAI::kDefaultTileThr,
                    ChopTileSegmenterAI::kDefaultGrowThr,
                    ChopTileSegmenterAI::kDefaultSoilThr,
                    [&]() -> std::shared_ptr<const ChopTileSegResult> {
                        if (auto r = chop_tile_ai_->segment(
                                frame.view(), frame.width(), frame.height(),
                                ChopTileSegmenterAI::kDefaultTileThr, ChopTileSegmenterAI::kDefaultSoilThr,
                                /*mask_hud_and_player=*/true, ctx_.mapper, ChopTileSegmenterAI::kDefaultGrowThr);
                            r.has_value() && !r->tile_mask.empty()) {
                            return std::make_shared<ChopTileSegResult>(std::move(*r));
                        }
                        return nullptr;
                    });
                if (tile_res != nullptr && !tile_res->tile_mask.empty()) {
                    raw_tiles = extract_chop_tile_candidates(
                        tile_res->tile_mask.view(), feet, heading, scale_, /*using_ai=*/true);
                }
            }
            const std::vector<ChopTileCandidate> unchopped =
                raw_tiles.empty() ? chop_memory_.filter_unchopped(last_fresh_tiles_)
                                  : chop_memory_.filter_unchopped(raw_tiles);
            BehindRevealContext bctx{};
            bctx.behind_px_720 = behind_px_720;
            bctx.leg_pos_px_720 = leg_pos_px_720_;
            bctx.cleared_up_to_720[0] = behind_cleared_720_[0];
            bctx.cleared_up_to_720[1] = behind_cleared_720_[1];
            bctx.chop_memory = &chop_memory_;
            bctx.turn_margin_override_720 = 0.0;
            const int trust_min_area = (chop_tile_ai_ != nullptr && chop_tile_ai_->ready())
                                           ? chop_cfg.task_ai_trust_area_px_720
                                           : chop_cfg.task_min_area_px_720;
            const RouteEndCatchupPick pick = select_route_end_catchup_tile(
                unchopped, tile_tracker_, chop_memory_, bctx, feet, heading, scale_, trust_min_area);
            if (pick.found) {
                ++end_catchup_count_;
                if (pick.needs_backup) {
                    petit::detail::emit_info(
                        ctx_, "白线砍树：终点判定前检测到身后未砍任务点，先短退补砍再确认终点");
                    constexpr double kWalkSpeedPxS = 220.0;
                    constexpr double kBackwardTurnS = 0.08;
                    const double max_back_s = std::max(0.16, chop_cfg.behind_reveal_max_back_s);
                    const double back_s = std::clamp(
                        kBackwardTurnS + std::max(0.0, pick.back_dist_720 - 6.0) / kWalkSpeedPxS,
                        0.16, max_back_s);
                    const double expect_back_px = kWalkSpeedPxS * std::max(0.0, back_s - kBackwardTurnS);
                    const int s_idx = (pick.side < 0) ? 0 : 1;
                    const double back_angle = common::wrap_rad_pi(heading + common::kPi);
                    if (!stopped() && joy.step_move(back_angle, 0.72, back_s, /*release_after=*/true)) {
                        behind_cleared_720_[s_idx] = std::max(
                            behind_cleared_720_[s_idx],
                            (leg_pos_px_720_ - pick.back_dist_720) + chop_cfg.behind_reveal_clear_margin_720);
                        joy.release_all();
                        wait(0.08);
                        if (stopped()) {
                            return {HookDecision::Abort, "终点补砍退步时已停止"};
                        }
                        chop_memory_.shift(0.0, -expect_back_px);
                        tile_tracker_.shift(0.0, -expect_back_px);
                        leg_pos_px_720_ = std::max(0.0, leg_pos_px_720_ - expect_back_px);
                        if (Image settled = capture(); !settled.empty()) {
                            frame = std::move(settled);
                        }
                        LineObservation catchup_route = line_probe;
                        catchup_route.status = RouteStatus::Follow;
                        catchup_route.feet = feet;
                        catchup_route.heading = heading;
                        catchup_route.station_side = pick.side;
                        const double ux = std::cos(heading);
                        const double uy = std::sin(heading);
                        const double est_along = -(pick.back_dist_720 - expect_back_px);
                        catchup_route.station = {
                            static_cast<int>(std::lround(
                                static_cast<double>(feet.x) + (ux * est_along - uy * pick.across_720) * scale_)),
                            static_cast<int>(std::lround(
                                static_cast<double>(feet.y) + (uy * est_along + ux * pick.across_720) * scale_)),
                        };
                        pending_harvest_blind_canopy_ = true;
                        pending_harvest_has_continuation_ = true;
                        pending_harvest_route_ = catchup_route;
                        const auto act_r = on_pause_act(frame, heading, joy);
                        if (act_r.decision == HookDecision::Complete || act_r.decision == HookDecision::Abort) {
                            return act_r;
                        }
                        return {HookDecision::SkipStep, ""};
                    }
                } else {
                    petit::detail::emit_info(
                        ctx_, "白线砍树：终点判定前检测到脚下旁未砍任务点，先补砍再确认终点");
                    LineObservation catchup_route = line_probe;
                    catchup_route.status = RouteStatus::Follow;
                    catchup_route.feet = feet;
                    catchup_route.heading = heading;
                    catchup_route.station_side = pick.side;
                    catchup_route.station = pick.station;
                    pending_harvest_blind_canopy_ = pick.blind_canopy;
                    pending_harvest_has_continuation_ = true;
                    pending_harvest_route_ = catchup_route;
                    const auto act_r = on_pause_act(frame, heading, joy);
                    if (act_r.decision == HookDecision::Complete || act_r.decision == HookDecision::Abort) {
                        return act_r;
                    }
                    return {HookDecision::SkipStep, ""};
                }
            }
        }
    }
    return (done_ > 0)
               ? WhiteLineHookResult{HookDecision::Complete, "已到开放路线尽头"}
               : WhiteLineHookResult{HookDecision::Abort, "已到尽头，未确认任何砍树站点"};
}

} // namespace petit::nav
