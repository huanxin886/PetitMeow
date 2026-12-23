#include "petit/woodcutting_tuning_profile.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>

#include "petit/runtime_file_utils.hpp"

namespace petit {

namespace {

using common::TaskProfile;
using common::TaskProfileView;

constexpr std::string_view kWoodcuttingProfileRelPath = "task_profiles/woodcutting.json";
constexpr int kOrchardNormWidth = 1280;
constexpr int kOrchardNormHeight = 720;

// 读取 2 元数值区间 [lo, hi] 并施加边界钳制与逆序归整，保证结果恒满足 min_bound <= io_lo <= io_hi <= max_bound。
void read_range_pair(TaskProfileView sec,
                     std::string_view key,
                     double min_bound,
                     double max_bound,
                     double& io_lo,
                     double& io_hi) noexcept {
    if (!sec.valid()) return;
    const auto* v = sec.raw()->find(key);
    if (v == nullptr || !v->is_array()) return;
    const auto& arr = v->as_array();
    if (arr.size() != 2u || !arr[0].is_number() || !arr[1].is_number()) return;
    const double raw0 = arr[0].as_double();
    const double raw1 = arr[1].as_double();
    if (!std::isfinite(raw0) || !std::isfinite(raw1)) return;
    const double a = std::clamp(raw0, min_bound, max_bound);
    const double b = std::clamp(raw1, min_bound, max_bound);
    io_lo = std::min(a, b);
    io_hi = std::max(a, b);
}

void parse_chop_tile(TaskProfileView sec, ChopTileTuningProfile& dst) noexcept {
    if (!sec.valid()) return;
    dst.task_min_area_px_720 = sec.read_int("task_min_area_px_720", dst.task_min_area_px_720, 200, 6000);
    dst.task_partial_min_area_px_720 = std::min(
        dst.task_min_area_px_720,
        sec.read_int("task_partial_min_area_px_720", dst.task_partial_min_area_px_720, 80, 3000));
    dst.task_partial_min_side_px_720 =
        sec.read_int("task_partial_min_side_px_720", dst.task_partial_min_side_px_720, 6, 80);
    dst.task_partial_min_fill =
        sec.read_double("task_partial_min_fill", dst.task_partial_min_fill, 0.10, 0.95);
    dst.task_ai_partial_min_area_px_720 =
        sec.read_int("task_ai_partial_min_area_px_720", dst.task_ai_partial_min_area_px_720, 60, 2500);
    dst.task_ai_partial_min_side_px_720 =
        sec.read_int("task_ai_partial_min_side_px_720", dst.task_ai_partial_min_side_px_720, 6, 80);
    dst.task_ai_partial_min_fill =
        sec.read_double("task_ai_partial_min_fill", dst.task_ai_partial_min_fill, 0.10, 0.95);
    dst.task_ai_trust_area_px_720 = std::max(
        dst.task_ai_partial_min_area_px_720,
        sec.read_int("task_ai_trust_area_px_720", dst.task_ai_trust_area_px_720, 150, 4000));
    dst.task_partial_max_dy_720 =
        sec.read_double("task_partial_max_dy_720", dst.task_partial_max_dy_720, 20.0, 240.0);
    dst.task_max_box_w_720 =
        sec.read_double("task_max_box_w_720", dst.task_max_box_w_720, 40.0, 360.0);
    dst.task_max_box_h_720 =
        sec.read_double("task_max_box_h_720", dst.task_max_box_h_720, 30.0, 300.0);
    dst.task_side_dx_min_720 =
        sec.read_double("task_side_dx_min_720", dst.task_side_dx_min_720, 10.0, 160.0);
    dst.task_side_dx_max_720 = std::max(
        dst.task_side_dx_min_720 + 10.0,
        sec.read_double("task_side_dx_max_720", dst.task_side_dx_max_720, 60.0, 360.0));
    dst.seen_tile_min_hits = sec.read_int("seen_tile_min_hits", dst.seen_tile_min_hits, 1, 8);
    dst.opposite_pair_tol_720 =
        sec.read_double("opposite_pair_tol_720", dst.opposite_pair_tol_720, 15.0, 220.0);
    dst.behind_reveal_min_dy_720 =
        sec.read_double("behind_reveal_min_dy_720", dst.behind_reveal_min_dy_720, 10.0, 180.0);
    dst.behind_reveal_max_dy_720 = std::max(
        dst.behind_reveal_min_dy_720 + 20.0,
        sec.read_double("behind_reveal_max_dy_720", dst.behind_reveal_max_dy_720, 80.0, 480.0));
    dst.behind_reveal_memory_guard_dy_720 = sec.read_double(
        "behind_reveal_memory_guard_dy_720", dst.behind_reveal_memory_guard_dy_720, 20.0, 300.0);
    dst.behind_reveal_line_margin_720 = sec.read_double(
        "behind_reveal_line_margin_720", dst.behind_reveal_line_margin_720, 0.0, 160.0);
    dst.behind_reveal_turn_margin_720 = sec.read_double(
        "behind_reveal_turn_margin_720", dst.behind_reveal_turn_margin_720, 0.0, 160.0);
    dst.behind_reveal_clear_margin_720 = sec.read_double(
        "behind_reveal_clear_margin_720", dst.behind_reveal_clear_margin_720, 0.0, 160.0);
    dst.behind_reveal_twin_row_tol_720 = sec.read_double(
        "behind_reveal_twin_row_tol_720", dst.behind_reveal_twin_row_tol_720, 10.0, 160.0);
    dst.behind_reveal_max_back_s =
        sec.read_double("behind_reveal_max_back_s", dst.behind_reveal_max_back_s, 0.25, 4.00);
    dst.chop_memory_forget_ahead_dy_720 = sec.read_double(
        "chop_memory_forget_ahead_dy_720", dst.chop_memory_forget_ahead_dy_720, -800.0, -60.0);
    dst.chop_memory_forget_behind_dy_720 = sec.read_double(
        "chop_memory_forget_behind_dy_720", dst.chop_memory_forget_behind_dy_720, 120.0, 1200.0);
    dst.chop_memory_match_px_720 = sec.read_double(
        "chop_memory_match_px_720", dst.chop_memory_match_px_720, 15.0, 140.0);
    dst.leg_near_px_720 = sec.read_double("leg_near_px_720", dst.leg_near_px_720, 20.0, 260.0);
    dst.leg_min_inlier_rows = sec.read_int("leg_min_inlier_rows", dst.leg_min_inlier_rows, 4, 60);
    dst.leg_inlier_px_720 = sec.read_double("leg_inlier_px_720", dst.leg_inlier_px_720, 2.0, 25.0);

    dst.whole_min_fill = sec.read_double("whole_min_fill", dst.whole_min_fill, 0.10, 0.90);
    dst.scan_win_radius_720 =
        sec.read_double("scan_win_radius_720", dst.scan_win_radius_720, 120.0, 560.0);
    dst.track_match_tol_720 =
        sec.read_double("track_match_tol_720", dst.track_match_tol_720, 12.0, 140.0);
    dst.track_max_misses = sec.read_int("track_max_misses", dst.track_max_misses, 1, 12);
    dst.ready_along_tol_720 =
        sec.read_double("ready_along_tol_720", dst.ready_along_tol_720, 15.0, 140.0);
}

void parse_orchard(TaskProfileView sec, OrchardTuningProfile& dst) noexcept {
    if (!sec.valid()) return;
    read_range_pair(sec, "spacing_clamp", 10.0, 160.0, dst.spacing_clamp_min, dst.spacing_clamp_max);
    dst.near_target_dist = sec.read_double("near_target_dist", dst.near_target_dist, 2.0, 24.0);
    dst.correctable_dist = std::max(
        dst.near_target_dist,
        sec.read_double("correctable_dist", dst.correctable_dist, 8.0, 96.0));
    dst.fast_lane_speed_px_per_s =
        sec.read_double("fast_lane_speed_px_per_s", dst.fast_lane_speed_px_per_s, 15.0, 160.0);
    dst.fast_lane_min_ms = sec.read_int("fast_lane_min_ms", dst.fast_lane_min_ms, 50, 1000);
    dst.fast_lane_max_ms = std::max(
        dst.fast_lane_min_ms,
        sec.read_int("fast_lane_max_ms", dst.fast_lane_max_ms, 200, 3000));
    dst.same_col_dx_max = sec.read_double("same_col_dx_max", dst.same_col_dx_max, 2.0, 30.0);
    read_range_pair(sec, "same_col_dy_range", 8.0, 120.0, dst.same_col_dy_min, dst.same_col_dy_max);
    dst.across_dy_max = sec.read_double("across_dy_max", dst.across_dy_max, 2.0, 40.0);
    read_range_pair(sec, "across_dx_range", 8.0, 120.0, dst.across_dx_min, dst.across_dx_max);
    dst.realign_dist = sec.read_double("realign_dist", dst.realign_dist, 4.0, 40.0);
    dst.brake_dist = std::min(
        dst.realign_dist,
        sec.read_double("brake_dist", dst.brake_dist, 1.0, 20.0));
    dst.brake_scale = sec.read_double("brake_scale", dst.brake_scale, 0.20, 1.00);
    dst.max_waypoint_px = sec.read_double("max_waypoint_px", dst.max_waypoint_px, 12.0, 120.0);

    dst.visible_foliage_min_score =
        sec.read_double("visible_foliage_min_score", dst.visible_foliage_min_score, 0.002, 0.30);
    read_range_pair(sec, "visible_hsv_hue_range", 0.0, 360.0, dst.visible_hsv_hue_min, dst.visible_hsv_hue_max);
    dst.visible_hsv_sat_min =
        sec.read_double("visible_hsv_sat_min", dst.visible_hsv_sat_min, 0.02, 0.90);
    dst.visible_hsv_val_min =
        sec.read_double("visible_hsv_val_min", dst.visible_hsv_val_min, 0.02, 0.90);
    dst.orange_r_minus_b_min =
        sec.read_double("orange_r_minus_b_min", dst.orange_r_minus_b_min, 5.0, 120.0);
    dst.orange_r_over_g_min =
        sec.read_double("orange_r_over_g_min", dst.orange_r_over_g_min, 1.02, 2.50);

    auto roi = sec.read_rect720("map_notice_roi_720",
                                dst.map_notice_roi_720.x,
                                dst.map_notice_roi_720.y,
                                dst.map_notice_roi_720.w,
                                dst.map_notice_roi_720.h);
    // 严格钳制在 1280x720 规范图幅内，避免异常热更矩形引发通知横幅 BFS 越界读内存。
    roi.x = std::clamp(roi.x, 0, kOrchardNormWidth - 16);
    roi.y = std::clamp(roi.y, 0, kOrchardNormHeight - 16);
    roi.w = std::clamp(roi.w, 16, kOrchardNormWidth - roi.x);
    roi.h = std::clamp(roi.h, 16, kOrchardNormHeight - roi.y);
    dst.map_notice_roi_720 = roi;

    dst.map_notice_min_area = sec.read_int("map_notice_min_area", dst.map_notice_min_area, 1000, 40000);
    dst.nameplate_tophat_min = sec.read_int("nameplate_tophat_min", dst.nameplate_tophat_min, 15, 160);
    dst.scene_unchanged_mad =
        sec.read_double("scene_unchanged_mad", dst.scene_unchanged_mad, 0.2, 15.0);
    dst.scene_restored_mad = std::max(
        dst.scene_unchanged_mad,
        sec.read_double("scene_restored_mad", dst.scene_restored_mad, 0.5, 25.0));
    dst.chop_settle_max_s = sec.read_double("chop_settle_max_s", dst.chop_settle_max_s, 1.0, 20.0);
}

thread_local const WoodcuttingTuningProfile* g_tl_woodcutting_profile = nullptr;
thread_local ScopedWoodcuttingProfile* g_tl_woodcutting_top_scope = nullptr;

} // namespace

WoodcuttingTuningProfile WoodcuttingTuningProfile::from_task_profile(const TaskProfile& profile) {
    WoodcuttingTuningProfile out{};
    out.has_data = profile.has_data();
    const TaskProfileView root = profile.root();
    if (!root.valid()) {
        return out;
    }
    out.schema_version = root.read_int("schema_version", 1, 1, 99);
    parse_chop_tile(root.section("chop_tile"), out.chop_tile);
    parse_orchard(root.section("orchard"), out.orchard);
    return out;
}

std::shared_ptr<const WoodcuttingTuningProfile> load_woodcutting_tuning_profile(
    const ResourceResolver* resolver) {
    static const auto kDefault = std::make_shared<const WoodcuttingTuningProfile>();
    if (resolver == nullptr) {
        return kDefault;
    }
    static common::FingerprintCache<WoodcuttingTuningProfile> g_cache;
    const std::string fp = TaskProfile::layer_fingerprint(resolver, kWoodcuttingProfileRelPath);
    return g_cache.get_or_load(fp, [&]() {
        const TaskProfile prof = TaskProfile::load(resolver, kWoodcuttingProfileRelPath);
        return std::make_shared<WoodcuttingTuningProfile>(WoodcuttingTuningProfile::from_task_profile(prof));
    });
}

bool has_active_woodcutting_profile() noexcept {
    return g_tl_woodcutting_profile != nullptr;
}

const WoodcuttingTuningProfile& active_woodcutting_tuning_profile() noexcept {
    static const WoodcuttingTuningProfile kDefault{};
    return g_tl_woodcutting_profile != nullptr ? *g_tl_woodcutting_profile : kDefault;
}

const ChopTileTuningProfile& active_chop_tile_profile() noexcept {
    return active_woodcutting_tuning_profile().chop_tile;
}

const OrchardTuningProfile& active_orchard_profile() noexcept {
    return active_woodcutting_tuning_profile().orchard;
}

ScopedWoodcuttingProfile::ScopedWoodcuttingProfile(const WoodcuttingTuningProfile* profile) noexcept
    : prev_(g_tl_woodcutting_profile),
      prev_scope_(g_tl_woodcutting_top_scope),
      owner_thread_(std::this_thread::get_id()) {
    if (profile != nullptr) {
        installed_ = profile;
        if (prev_scope_ != nullptr) {
            prev_scope_->child_scope_ = this;
        }
        g_tl_woodcutting_profile = profile;
        g_tl_woodcutting_top_scope = this;
        active_ = true;
    }
}

ScopedWoodcuttingProfile::ScopedWoodcuttingProfile(const ResourceResolver* resolver)
    : owned_(resolver != nullptr ? load_woodcutting_tuning_profile(resolver) : nullptr),
      prev_(g_tl_woodcutting_profile),
      prev_scope_(g_tl_woodcutting_top_scope),
      owner_thread_(std::this_thread::get_id()) {
    if (owned_ != nullptr) {
        installed_ = owned_.get();
        if (prev_scope_ != nullptr) {
            prev_scope_->child_scope_ = this;
        }
        g_tl_woodcutting_profile = installed_;
        g_tl_woodcutting_top_scope = this;
        active_ = true;
    }
}

ScopedWoodcuttingProfile::~ScopedWoodcuttingProfile() noexcept {
    // 跨线程析构或未安装时绝不触碰任何 TLS 与他线程链表节点；
    // 同线程正常 LIFO 栈顶时回退 TLS；同线程非 LIFO 乱序析构时仅缝合子节点的 prev_，
    // 既不破坏内层 TLS，又防止内层稍后析构回退到本节点已释放的 owned_ 引发悬空 UAF。
    if (!active_ || std::this_thread::get_id() != owner_thread_) {
        return;
    }
    if (child_scope_ == nullptr &&
        g_tl_woodcutting_top_scope == this &&
        g_tl_woodcutting_profile == installed_) {
        if (prev_scope_ != nullptr) {
            prev_scope_->child_scope_ = nullptr;
        }
        g_tl_woodcutting_profile = prev_;
        g_tl_woodcutting_top_scope = prev_scope_;
    } else if (child_scope_ != nullptr) {
        child_scope_->prev_ = prev_;
        child_scope_->prev_scope_ = prev_scope_;
        if (prev_scope_ != nullptr) {
            prev_scope_->child_scope_ = child_scope_;
        }
    }
}

bool ScopedWoodcuttingProfile::refresh(const ResourceResolver* resolver) {
    if (std::this_thread::get_id() != owner_thread_) {
        return false;
    }
    if (active_) {
        if (child_scope_ != nullptr ||
            g_tl_woodcutting_top_scope != this ||
            g_tl_woodcutting_profile != installed_) {
            return false;
        }
    } else {
        if (g_tl_woodcutting_top_scope != prev_scope_ || g_tl_woodcutting_profile != prev_) {
            return false;
        }
    }
    if (resolver != nullptr) {
        auto next = load_woodcutting_tuning_profile(resolver);
        if (next != nullptr) {
            if (!active_ && prev_scope_ != nullptr) {
                prev_scope_->child_scope_ = this;
            }
            installed_ = next.get();
            g_tl_woodcutting_profile = installed_;
            g_tl_woodcutting_top_scope = this;
            active_ = true;
            owned_ = std::move(next);
            return true;
        }
    }
    if (active_) {
        if (prev_scope_ != nullptr) {
            prev_scope_->child_scope_ = nullptr;
        }
        g_tl_woodcutting_profile = prev_;
        g_tl_woodcutting_top_scope = prev_scope_;
        installed_ = nullptr;
        active_ = false;
        owned_.reset();
    }
    return true;
}

} // namespace petit
