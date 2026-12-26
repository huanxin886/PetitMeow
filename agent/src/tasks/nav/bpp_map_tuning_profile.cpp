#include "petit/nav/bpp_map_tuning_profile.hpp"

#include <algorithm>
#include <string>
#include <string_view>

#include "petit/runtime_file_utils.hpp"

namespace petit::nav::bpp {

namespace {

using common::TaskProfile;
using common::TaskProfileView;

constexpr std::string_view kNavProfileRelPath = "task_profiles/nav.json";
constexpr double kDefaultDryIouWeight = 0.88;
constexpr double kDefaultNondeepIouWeight = 0.12;

void parse_deep_ocean(TaskProfileView sec, BppDeepOceanProfile& dst) noexcept {
    if (!sec.valid()) return;
    dst.h_min = sec.read_int("h_min", dst.h_min, 0, 179);
    dst.h_max = std::max(dst.h_min, sec.read_int("h_max", dst.h_max, 0, 179));
    dst.s_min = sec.read_int("s_min", dst.s_min, 0, 255);
    dst.v_min = sec.read_int("v_min", dst.v_min, 0, 255);
    dst.b_minus_g_min = sec.read_int("b_minus_g_min", dst.b_minus_g_min, -128, 128);
    dst.b_minus_r_gt = sec.read_int("b_minus_r_gt", dst.b_minus_r_gt, -128, 128);
}

void parse_shallow_water(TaskProfileView sec, BppShallowWaterProfile& dst) noexcept {
    if (!sec.valid()) return;
    dst.h_min = sec.read_int("h_min", dst.h_min, 0, 179);
    dst.h_max = std::max(dst.h_min, sec.read_int("h_max", dst.h_max, 0, 179));
    dst.s_min = sec.read_int("s_min", dst.s_min, 0, 255);
    dst.v_min = sec.read_int("v_min", dst.v_min, 0, 255);
    dst.b_minus_r_min = sec.read_int("b_minus_r_min", dst.b_minus_r_min, -128, 128);
}

void parse_edge_sea_sample(TaskProfileView sec, BppEdgeSeaSampleProfile& dst) noexcept {
    if (!sec.valid()) return;
    dst.h_min = sec.read_int("h_min", dst.h_min, 0, 179);
    dst.h_max = std::max(dst.h_min, sec.read_int("h_max", dst.h_max, 0, 179));
    dst.s_min = sec.read_int("s_min", dst.s_min, 0, 255);
}

void parse_adaptive_sea_fallback(TaskProfileView sec, BppAdaptiveSeaFallbackProfile& dst) noexcept {
    if (!sec.valid()) return;
    dst.h_min = sec.read_int("h_min", dst.h_min, 0, 179);
    dst.h_max = std::max(dst.h_min, sec.read_int("h_max", dst.h_max, 0, 179));
    dst.s_min_strict = sec.read_int("s_min_strict", dst.s_min_strict, 0, 255);
    dst.s_min_relaxed = sec.read_int("s_min_relaxed", dst.s_min_relaxed, 0, 255);
    dst.v_min = sec.read_int("v_min", dst.v_min, 0, 255);
    dst.b_minus_r_min = sec.read_int("b_minus_r_min", dst.b_minus_r_min, -128, 128);
}

void parse_fusion_costs(TaskProfileView sec, BppFusionCostsProfile& dst) noexcept {
    if (!sec.valid()) return;
    dst.bridge_cov_min =
        static_cast<float>(sec.read_double("bridge_cov_min", dst.bridge_cov_min, 0.01, 0.90));
    dst.walkable_cov_min =
        static_cast<float>(sec.read_double("walkable_cov_min", dst.walkable_cov_min, 0.01, 0.90));
    dst.walkable_hv_min =
        static_cast<float>(sec.read_double("walkable_hv_min", dst.walkable_hv_min, -20.0, 5.0));
    dst.cliff_cov_min =
        static_cast<float>(sec.read_double("cliff_cov_min", dst.cliff_cov_min, 0.10, 0.99));
    dst.cliff_soft_cost =
        static_cast<float>(sec.read_double("cliff_soft_cost", dst.cliff_soft_cost, 0.0, 10.0));
    dst.shallow_soft_cost =
        static_cast<float>(sec.read_double("shallow_soft_cost", dst.shallow_soft_cost, 0.0, 10.0));
    dst.low_cov_soft_cost =
        static_cast<float>(sec.read_double("low_cov_soft_cost", dst.low_cov_soft_cost, 0.0, 10.0));
    dst.low_cov_thr =
        static_cast<float>(sec.read_double("low_cov_thr", dst.low_cov_thr, 0.05, 0.99));
}

void parse_inland_hole_fill(TaskProfileView sec, BppInlandHoleFillProfile& dst) noexcept {
    if (!sec.valid()) return;
    dst.hole_cov_thr =
        static_cast<float>(sec.read_double("hole_cov_thr", dst.hole_cov_thr, 0.01, 0.90));
    dst.inland_cnt_min = sec.read_int("inland_cnt_min", dst.inland_cnt_min, 1, 100);
    dst.inland_ratio_min =
        sec.read_double("inland_ratio_min", dst.inland_ratio_min, 0.05, 0.99);
    dst.dry_ring_ratio_min =
        sec.read_double("dry_ring_ratio_min", dst.dry_ring_ratio_min, 0.0, 0.99);
    dst.inland_holes_min = sec.read_int("inland_holes_min", dst.inland_holes_min, 1, 100);
    dst.inland_hole_ratio_min =
        sec.read_double("inland_hole_ratio_min", dst.inland_hole_ratio_min, 0.05, 0.99);
}

void parse_chunk_lattice(TaskProfileView sec, BppChunkLatticeProfile& dst) noexcept {
    if (!sec.valid()) return;
    dst.peak_min_strength =
        static_cast<float>(sec.read_double("peak_min_strength", dst.peak_min_strength, 0.005, 0.50));
    dst.peak_rel_thr =
        static_cast<float>(sec.read_double("peak_rel_thr", dst.peak_rel_thr, 0.05, 0.90));
    dst.lattice_phase_tol_ratio =
        sec.read_double("lattice_phase_tol_ratio", dst.lattice_phase_tol_ratio, 0.02, 0.40);
    dst.period_max = sec.read_double("period_max", dst.period_max, 300.0, 2000.0);
    dst.rim_q65_min =
        static_cast<float>(sec.read_double("rim_q65_min", dst.rim_q65_min, 0.02, 0.80));
    dst.sea_thr_min =
        static_cast<float>(sec.read_double("sea_thr_min", dst.sea_thr_min, 2.0, 60.0));
    dst.sea_thr_max = std::max(
        dst.sea_thr_min,
        static_cast<float>(sec.read_double("sea_thr_max", dst.sea_thr_max, 4.0, 120.0)));

    const double raw_dry = sec.read_double("dry_iou_weight", dst.dry_iou_weight, 0.0, 1.0);
    const double raw_nondeep = sec.read_double("nondeep_iou_weight", dst.nondeep_iou_weight, 0.0, 1.0);
    const double w_sum = raw_dry + raw_nondeep;
    // 双 IoU 权重先裁剪再归一化确保权重和恒为 1.0；全 0 时安全回退默认 0.88 / 0.12，避免配准打分塌缩为全 0。
    if (w_sum <= 1e-9) {
        dst.dry_iou_weight = kDefaultDryIouWeight;
        dst.nondeep_iou_weight = kDefaultNondeepIouWeight;
    } else {
        dst.dry_iou_weight = raw_dry / w_sum;
        dst.nondeep_iou_weight = raw_nondeep / w_sum;
    }
}

void parse_coastal_shoal(TaskProfileView sec, BppCoastalShoalProfile& dst) noexcept {
    if (!sec.valid()) return;
    dst.shoal_nav_y_min =
        static_cast<float>(sec.read_double("shoal_nav_y_min", dst.shoal_nav_y_min, -1.50, -0.10));
    dst.shoal_deep_sea_inset_cells = static_cast<float>(
        sec.read_double("shoal_deep_sea_inset_cells", dst.shoal_deep_sea_inset_cells, 0.0, 6.0));
    dst.shoal_sweep_lane_spacing_cells = static_cast<float>(sec.read_double(
        "shoal_sweep_lane_spacing_cells", dst.shoal_sweep_lane_spacing_cells, 2.0, 12.0));
    dst.beach_seaward_offset_px_720 =
        sec.read_double("beach_seaward_offset_px_720", dst.beach_seaward_offset_px_720, 28.0, 160.0);
    // 保证靠内陆车道偏移严格大于靠海车道至少 15px，防止热更误填倒挂导致双车道退化重合。
    const double min_inland = std::max(60.0, dst.beach_seaward_offset_px_720 + 15.0);
    dst.beach_inland_offset_px_720 = std::max(
        min_inland,
        sec.read_double("beach_inland_offset_px_720", dst.beach_inland_offset_px_720, 60.0, 240.0));
    dst.beach_non_preferred_half_penalty = sec.read_double(
        "beach_non_preferred_half_penalty", dst.beach_non_preferred_half_penalty, 0.0, 4.0);
    dst.grass_near_penalty_no_pickup = sec.read_double(
        "grass_near_penalty_no_pickup", dst.grass_near_penalty_no_pickup, 0.0, 12.0);
    dst.grass_deep_penalty_no_pickup = std::max(
        dst.grass_near_penalty_no_pickup,
        sec.read_double("grass_deep_penalty_no_pickup", dst.grass_deep_penalty_no_pickup, 0.0, 16.0));
    dst.grass_near_penalty_with_pickup = sec.read_double(
        "grass_near_penalty_with_pickup", dst.grass_near_penalty_with_pickup, 0.0, 12.0);
    dst.grass_deep_penalty_with_pickup = std::max(
        dst.grass_near_penalty_with_pickup,
        sec.read_double("grass_deep_penalty_with_pickup", dst.grass_deep_penalty_with_pickup, 0.0, 16.0));
    dst.dock_apron_penalty =
        sec.read_double("dock_apron_penalty", dst.dock_apron_penalty, 0.0, 12.0);
}

thread_local const BppMapTuningProfile* g_tl_bpp_map_profile = nullptr;
thread_local ScopedBppMapTuningProfile* g_tl_bpp_map_top_scope = nullptr;

} // namespace

BppMapTuningProfile BppMapTuningProfile::from_task_profile(const TaskProfile& profile) {
    BppMapTuningProfile out{};
    out.has_data = profile.has_data();
    const TaskProfileView root = profile.root();
    if (!root.valid()) {
        return out;
    }
    out.schema_version = root.read_int("schema_version", 1, 1, 99);
    const TaskProfileView sec = root.section("bpp_map_rebuild");
    if (!sec.valid()) {
        return out;
    }
    parse_deep_ocean(sec.section("deep_ocean"), out.deep_ocean);
    parse_shallow_water(sec.section("shallow_water"), out.shallow_water);
    parse_edge_sea_sample(sec.section("edge_sea_sample"), out.edge_sea_sample);
    parse_adaptive_sea_fallback(sec.section("adaptive_sea_fallback"), out.adaptive_sea_fallback);
    out.black_bg_max_channel = sec.read_int("black_bg_max_channel", out.black_bg_max_channel, 0, 64);
    parse_fusion_costs(sec.section("fusion_costs"), out.fusion_costs);
    parse_inland_hole_fill(sec.section("inland_hole_fill"), out.inland_hole_fill);
    parse_chunk_lattice(sec.section("chunk_lattice"), out.chunk_lattice);
    parse_coastal_shoal(sec.section("coastal_shoal"), out.coastal_shoal);
    return out;
}

std::shared_ptr<const BppMapTuningProfile> load_bpp_map_tuning_profile(
    const ResourceResolver* resolver) {
    static const auto kDefault = std::make_shared<const BppMapTuningProfile>();
    if (resolver == nullptr) {
        return kDefault;
    }
    static common::FingerprintCache<BppMapTuningProfile> g_cache;
    const std::string fp = TaskProfile::layer_fingerprint(resolver, kNavProfileRelPath);
    return g_cache.get_or_load(fp, [&]() {
        const TaskProfile prof = TaskProfile::load(resolver, kNavProfileRelPath);
        return std::make_shared<BppMapTuningProfile>(BppMapTuningProfile::from_task_profile(prof));
    });
}

bool has_active_bpp_map_tuning_profile() noexcept {
    return g_tl_bpp_map_profile != nullptr;
}

const BppMapTuningProfile& active_bpp_map_tuning_profile() noexcept {
    static const BppMapTuningProfile kDefault{};
    return g_tl_bpp_map_profile != nullptr ? *g_tl_bpp_map_profile : kDefault;
}

ScopedBppMapTuningProfile::ScopedBppMapTuningProfile(const BppMapTuningProfile* profile) noexcept
    : prev_(g_tl_bpp_map_profile),
      prev_scope_(g_tl_bpp_map_top_scope),
      owner_thread_(std::this_thread::get_id()) {
    if (profile != nullptr) {
        installed_ = profile;
        if (prev_scope_ != nullptr) {
            prev_scope_->child_scope_ = this;
        }
        g_tl_bpp_map_profile = profile;
        g_tl_bpp_map_top_scope = this;
        active_ = true;
    }
}

ScopedBppMapTuningProfile::ScopedBppMapTuningProfile(const ResourceResolver* resolver)
    : owned_(resolver != nullptr ? load_bpp_map_tuning_profile(resolver) : nullptr),
      prev_(g_tl_bpp_map_profile),
      prev_scope_(g_tl_bpp_map_top_scope),
      owner_thread_(std::this_thread::get_id()) {
    if (owned_ != nullptr) {
        installed_ = owned_.get();
        if (prev_scope_ != nullptr) {
            prev_scope_->child_scope_ = this;
        }
        g_tl_bpp_map_profile = installed_;
        g_tl_bpp_map_top_scope = this;
        active_ = true;
    }
}

ScopedBppMapTuningProfile::~ScopedBppMapTuningProfile() noexcept {
    // 跨线程析构或未安装时绝不触碰任何 TLS 与他线程链表节点；
    // 同线程正常 LIFO 栈顶时回退 TLS；同线程非 LIFO 乱序析构时仅缝合子节点的 prev_，
    // 既不破坏内层 TLS，又防止内层稍后析构回退到本节点已释放的 owned_ 引发悬空 UAF。
    if (!active_ || std::this_thread::get_id() != owner_thread_) {
        return;
    }
    if (child_scope_ == nullptr &&
        g_tl_bpp_map_top_scope == this &&
        g_tl_bpp_map_profile == installed_) {
        if (prev_scope_ != nullptr) {
            prev_scope_->child_scope_ = nullptr;
        }
        g_tl_bpp_map_profile = prev_;
        g_tl_bpp_map_top_scope = prev_scope_;
    } else if (child_scope_ != nullptr) {
        child_scope_->prev_ = prev_;
        child_scope_->prev_scope_ = prev_scope_;
        if (prev_scope_ != nullptr) {
            prev_scope_->child_scope_ = child_scope_;
        }
    }
}

bool ScopedBppMapTuningProfile::refresh(const ResourceResolver* resolver) {
    if (std::this_thread::get_id() != owner_thread_) {
        return false;
    }
    if (active_) {
        if (child_scope_ != nullptr ||
            g_tl_bpp_map_top_scope != this ||
            g_tl_bpp_map_profile != installed_) {
            return false;
        }
    } else {
        if (g_tl_bpp_map_top_scope != prev_scope_ || g_tl_bpp_map_profile != prev_) {
            return false;
        }
    }
    if (resolver != nullptr) {
        auto next = load_bpp_map_tuning_profile(resolver);
        if (next != nullptr) {
            if (!active_ && prev_scope_ != nullptr) {
                prev_scope_->child_scope_ = this;
            }
            installed_ = next.get();
            g_tl_bpp_map_profile = installed_;
            g_tl_bpp_map_top_scope = this;
            active_ = true;
            owned_ = std::move(next);
            return true;
        }
    }
    if (active_) {
        if (prev_scope_ != nullptr) {
            prev_scope_->child_scope_ = nullptr;
        }
        g_tl_bpp_map_profile = prev_;
        g_tl_bpp_map_top_scope = prev_scope_;
        installed_ = nullptr;
        active_ = false;
        owned_.reset();
    }
    return true;
}

} // namespace petit::nav::bpp
