// 体素对象检测器入口模块：ONNX 后端适配、透明回退封装、工厂装配与增量对象 ID 稳定合并。
#include "petit/nav/voxel_detector.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "petit/image.hpp"
#include "petit/nav/nav_types.hpp"
#include "petit/nav/route_planner.hpp"
#include "petit/types.hpp"
#include "voxel_detector_internal.hpp"

namespace petit::nav {

namespace {

int parse_numeric_suffix(std::string_view id) {
    const auto pos = id.rfind('_');
    if (pos == std::string_view::npos || pos + 1 >= id.size()) {
        return 0;
    }
    int val = 0;
    for (std::size_t i = pos + 1; i < id.size(); ++i) {
        const char c = id[i];
        if (c < '0' || c > '9') {
            return 0;
        }
        val = val * 10 + (c - '0');
        if (val > 999999) {
            break;
        }
    }
    return val;
}

} // namespace

Result<VoxelDetectionResult> OnnxVoxelObjectDetector::detect(const ImageView& pano_bgr,
                                                             const IslandMeta& meta) const {
    if (!cb_) {
        return Result<VoxelDetectionResult>::failure(
            "OnnxVoxelObjectDetector: 未注入 ONNX 推理回调（Phase 2 占位后端）");
    }
    if (pano_bgr.empty()) {
        return Result<VoxelDetectionResult>::failure("OnnxVoxelObjectDetector: 输入全景图为空");
    }
    auto raw = cb_(pano_bgr, meta);
    if (!raw.ok()) {
        return Result<VoxelDetectionResult>::failure(raw.error);
    }

    const bool has_mask_payload =
        !raw.value.semantic_mask.empty() || raw.value.mask_w != 0 || raw.value.mask_h != 0;
    if (has_mask_payload) {
        if (raw.value.mask_w <= 0 || raw.value.mask_h <= 0 ||
            raw.value.semantic_mask.size() !=
                static_cast<std::size_t>(raw.value.mask_w) *
                    static_cast<std::size_t>(raw.value.mask_h)) {
            return Result<VoxelDetectionResult>::failure(
                "OnnxVoxelObjectDetector: semantic_mask 尺寸与 mask_w*mask_h 不匹配");
        }
    }

    const double tile_px = (meta.tile_size_px > 4.0) ? meta.tile_size_px : 32.0;
    VoxelDetectionResult out{};
    const int gw = (raw.value.mask_w > 0)
                       ? raw.value.mask_w
                       : ((meta.grid_w > 0) ? meta.grid_w
                                            : std::max(1, static_cast<int>(std::ceil(pano_bgr.width() / tile_px))));
    const int gh = (raw.value.mask_h > 0)
                       ? raw.value.mask_h
                       : ((meta.grid_h > 0) ? meta.grid_h
                                            : std::max(1, static_cast<int>(std::ceil(pano_bgr.height() / tile_px))));
    out.grid.width = gw;
    out.grid.height = gh;
    out.grid.tile_size_px = tile_px;
    out.grid.cells.assign(static_cast<std::size_t>(gw) * static_cast<std::size_t>(gh),
                          static_cast<std::uint8_t>(GridCellKind::Walkable));

    if (raw.value.mask_w == gw && raw.value.mask_h == gh &&
        raw.value.semantic_mask.size() == out.grid.cells.size()) {
        for (std::size_t i = 0; i < out.grid.cells.size(); ++i) {
            const auto cls = static_cast<VoxelSemanticClass>(raw.value.semantic_mask[i]);
            GridCellKind kind = GridCellKind::Walkable;
            switch (cls) {
            case VoxelSemanticClass::Walkable: kind = GridCellKind::Walkable; break;
            case VoxelSemanticClass::Bridge: kind = GridCellKind::Bridge; break;
            case VoxelSemanticClass::Cliff1: kind = GridCellKind::Cliff1; break;
            case VoxelSemanticClass::CliffHigh: kind = GridCellKind::CliffHigh; break;
            case VoxelSemanticClass::Water: kind = GridCellKind::WaterDeep; break;
            case VoxelSemanticClass::Building: kind = GridCellKind::Building; break;
            case VoxelSemanticClass::TreePlain:
            case VoxelSemanticClass::TreeFruit: kind = GridCellKind::Trunk; break;
            default: kind = GridCellKind::Blocked; break;
            }
            out.grid.cells[i] = static_cast<std::uint8_t>(kind);
        }
    }

    int tree_seq = 1;
    int bldg_seq = 1;
    for (const auto& box : raw.value.boxes) {
        if (box.cls != VoxelSemanticClass::TreePlain &&
            box.cls != VoxelSemanticClass::TreeFruit &&
            box.cls != VoxelSemanticClass::Building) {
            continue;
        }
        MapObject obj{};
        const bool is_bldg = (box.cls == VoxelSemanticClass::Building);
        const bool is_fruit = (box.cls == VoxelSemanticClass::TreeFruit);
        obj.id = is_bldg ? voxel_detail::format_id("bldg", bldg_seq++)
                         : voxel_detail::format_id("tree", tree_seq++);
        obj.species = is_bldg ? "building" : (is_fruit ? "fruit" : "plain");
        obj.has_fruit_now = is_fruit;
        const Vec2d t = meta.px_to_tile(box.x_px + box.w_px * 0.5, box.y_px + box.h_px * 0.5);
        obj.x = t.x;
        obj.y = t.y;
        obj.trunk_x = t.x;
        obj.trunk_y = t.y;
        obj.approach_x = t.x;
        obj.approach_y = is_bldg ? t.y : std::min(static_cast<double>(gh) - 0.5, t.y + 1.0);
        obj.confidence = box.confidence;
        obj.detector = name();
        obj.bbox_px = {static_cast<int>(std::lround(box.x_px)),
                       static_cast<int>(std::lround(box.y_px)),
                       static_cast<int>(std::lround(box.w_px)),
                       static_cast<int>(std::lround(box.h_px))};
        out.objects.push_back(std::move(obj));
    }

    apply_hazard_soft_buffer(out.grid);
    return Result<VoxelDetectionResult>::success(std::move(out));
}

FallbackVoxelObjectDetector::FallbackVoxelObjectDetector(
    std::unique_ptr<OnnxVoxelObjectDetector> primary,
    ClassicalDetectorConfig fallback_cfg)
    : primary_(std::move(primary)), fallback_(fallback_cfg) {}

FallbackVoxelObjectDetector::FallbackVoxelObjectDetector(
    FallbackVoxelObjectDetector&& other) noexcept
    : primary_(std::move(other.primary_)),
      fallback_(other.fallback_),
      used_onnx_(other.used_onnx_.load(std::memory_order_relaxed)),
      onnx_hit_count_(other.onnx_hit_count_.load(std::memory_order_relaxed)),
      fallback_count_(other.fallback_count_.load(std::memory_order_relaxed)) {}

FallbackVoxelObjectDetector& FallbackVoxelObjectDetector::operator=(
    FallbackVoxelObjectDetector&& other) noexcept {
    if (this != &other) {
        primary_ = std::move(other.primary_);
        fallback_ = other.fallback_;
        used_onnx_.store(other.used_onnx_.load(std::memory_order_relaxed),
                         std::memory_order_relaxed);
        onnx_hit_count_.store(other.onnx_hit_count_.load(std::memory_order_relaxed),
                              std::memory_order_relaxed);
        fallback_count_.store(other.fallback_count_.load(std::memory_order_relaxed),
                              std::memory_order_relaxed);
    }
    return *this;
}

std::string FallbackVoxelObjectDetector::name() const {
    return has_primary_onnx() ? "onnx_voxel_v2+classical_fallback" : fallback_.name();
}

Result<VoxelDetectionResult> FallbackVoxelObjectDetector::detect(const ImageView& pano_bgr,
                                                                 const IslandMeta& meta) const {
    if (primary_ != nullptr && primary_->is_ready()) {
        try {
            auto res = primary_->detect(pano_bgr, meta);
            if (res.ok()) {
                const auto& g = res.value.grid;
                const bool grid_ok =
                    g.width > 0 && g.height > 0 &&
                    g.cells.size() ==
                        static_cast<std::size_t>(g.width) * static_cast<std::size_t>(g.height);
                const bool has_non_walkable =
                    grid_ok &&
                    std::any_of(g.cells.begin(), g.cells.end(), [](std::uint8_t c) {
                        return c != static_cast<std::uint8_t>(GridCellKind::Walkable);
                    });
                if (grid_ok && (!res.value.objects.empty() || has_non_walkable)) {
                    used_onnx_.store(true, std::memory_order_relaxed);
                    onnx_hit_count_.fetch_add(1, std::memory_order_relaxed);
                    return res;
                }
            }
        } catch (...) {
            // 主 ONNX 回调抛异常时透明回退经典几何检测，避免中断岛图构建。
        }
    }
    used_onnx_.store(false, std::memory_order_relaxed);
    fallback_count_.fetch_add(1, std::memory_order_relaxed);
    return fallback_.detect(pano_bgr, meta);
}

FallbackVoxelObjectDetector make_voxel_object_detector(
    const std::filesystem::path& model_path,
    OnnxVoxelObjectDetector::InferenceCallback cb,
    ClassicalDetectorConfig fallback_cfg) {
    if (!model_path.empty() && static_cast<bool>(cb)) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(model_path, ec) && !ec) {
            const auto sz = std::filesystem::file_size(model_path, ec);
            if (!ec && sz > 0) {
                return FallbackVoxelObjectDetector(
                    std::make_unique<OnnxVoxelObjectDetector>(std::move(cb)), fallback_cfg);
            }
        }
    }
    return FallbackVoxelObjectDetector(nullptr, fallback_cfg);
}

std::vector<MapObject> merge_incremental_objects(const std::vector<MapObject>& prev_objects,
                                                 const std::vector<MapObject>& fresh_objects,
                                                 Vec2d shift_tiles,
                                                 double fruit_match_radius_tiles) {
    const double tree_r = std::max(0.05, fruit_match_radius_tiles);
    const double bldg_r = std::max(0.90, tree_r * 2.0);

    std::vector<MapObject> shifted_fresh = fresh_objects;
    for (auto& f : shifted_fresh) {
        f.x += shift_tiles.x;
        f.y += shift_tiles.y;
        f.trunk_x += shift_tiles.x;
        f.trunk_y += shift_tiles.y;
        f.approach_x += shift_tiles.x;
        f.approach_y += shift_tiles.y;
    }

    auto is_tree = [](const MapObject& o) {
        return o.species == "fruit" || o.species == "plain";
    };

    struct PairCand {
        double dist;
        std::size_t pi;
        std::size_t fi;
    };
    std::vector<PairCand> cands;
    for (std::size_t pi = 0; pi < prev_objects.size(); ++pi) {
        const auto& p = prev_objects[pi];
        const bool pt = is_tree(p);
        for (std::size_t fi = 0; fi < shifted_fresh.size(); ++fi) {
            const auto& f = shifted_fresh[fi];
            if (f.removed) {
                continue;
            }
            const bool ft = is_tree(f);
            if (pt != ft && p.species != f.species) {
                continue;
            }
            const double d = std::hypot(f.x - p.x, f.y - p.y);
            const double max_r = pt ? tree_r : bldg_r;
            if (d <= max_r + 1e-9) {
                cands.push_back({d, pi, fi});
            }
        }
    }

    std::sort(cands.begin(), cands.end(), [](const PairCand& a, const PairCand& b) {
        return a.dist < b.dist;
    });

    std::vector<bool> prev_matched(prev_objects.size(), false);
    std::vector<bool> fresh_matched(shifted_fresh.size(), false);
    std::vector<MapObject> merged;
    merged.reserve(prev_objects.size() + shifted_fresh.size());

    std::set<std::string> used_ids;
    int max_tree_num = 0;
    int max_bldg_num = 0;
    for (const auto& p : prev_objects) {
        used_ids.insert(p.id);
        if (p.id.rfind("tree_", 0) == 0) {
            max_tree_num = std::max(max_tree_num, parse_numeric_suffix(p.id));
        } else if (p.id.rfind("bldg_", 0) == 0) {
            max_bldg_num = std::max(max_bldg_num, parse_numeric_suffix(p.id));
        }
    }

    std::vector<int> prev_to_fresh(prev_objects.size(), -1);
    for (const auto& c : cands) {
        if (prev_matched[c.pi] || fresh_matched[c.fi]) {
            continue;
        }
        prev_matched[c.pi] = true;
        fresh_matched[c.fi] = true;
        prev_to_fresh[c.pi] = static_cast<int>(c.fi);
    }

    for (std::size_t pi = 0; pi < prev_objects.size(); ++pi) {
        const auto& p = prev_objects[pi];
        if (prev_to_fresh[pi] < 0) {
            MapObject gone = p;
            gone.removed = true;
            gone.has_fruit_now = false;
            merged.push_back(std::move(gone));
            continue;
        }
        MapObject updated = shifted_fresh[static_cast<std::size_t>(prev_to_fresh[pi])];
        updated.id = p.id;
        updated.removed = false;

        // 摇光果树防退化规则：已知 fruit 树在 <= 0.45 格内新检测呈 plain（果已摇落），
        // 必须保留 species = "fruit" 且置 has_fruit_now = false，防止「只砍普通树」误砍。
        if (p.species == "fruit" && updated.species == "plain") {
            updated.species = "fruit";
            updated.has_fruit_now = false;
            updated.confidence = std::max(updated.confidence, p.confidence * 0.95);
        } else if (updated.species == "fruit") {
            updated.has_fruit_now = true;
        }
        merged.push_back(std::move(updated));
    }

    for (std::size_t fi = 0; fi < shifted_fresh.size(); ++fi) {
        if (fresh_matched[fi] || shifted_fresh[fi].removed) {
            continue;
        }
        MapObject added = shifted_fresh[fi];
        if (added.id.empty() || used_ids.count(added.id) > 0) {
            const bool is_b = (added.species == "building");
            do {
                added.id = is_b ? voxel_detail::format_id("bldg", ++max_bldg_num)
                                : voxel_detail::format_id("tree", ++max_tree_num);
            } while (used_ids.count(added.id) > 0);
        }
        used_ids.insert(added.id);
        merged.push_back(std::move(added));
    }

    return merged;
}

} // namespace petit::nav
