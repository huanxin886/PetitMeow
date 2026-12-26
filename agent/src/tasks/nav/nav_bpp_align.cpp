#include "nav_action_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "petit/common/io/atomic_file.hpp"
#include "petit/common/text/sha256.hpp"
#include "petit/common/vision/uid_mask.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/bpp_map_tuning_profile.hpp"
#include "petit/png_loader.hpp"
#include "../task_internal.hpp"

namespace petit::nav::action_detail {

namespace {

std::string join_layers(const std::vector<std::string>& layers) {
    if (layers.empty()) return "-";
    std::string out;
    for (std::size_t i = 0; i < layers.size(); ++i) {
        if (i != 0) out += ',';
        out += layers[i];
    }
    return out;
}

// 对 BPP 快照 UID 做带域前缀单向短哈希，严禁在日志中输出明文 UID 或沿用会被脱敏器整段抹除的 "UID=" 键名。
std::string format_bpp_uid_hash(std::string_view uid) {
    if (uid.empty()) {
        return "none";
    }
    std::string salted;
    salted.reserve(4u + uid.size());
    salted.append("bpp:");
    salted.append(uid);
    return petit::common::sha256_hex_lower(salted).substr(0, 8u);
}

void append_bpp_sidecar_staged(const BppTerrainProbe& bpp,
                               const IslandMeta& meta,
                               const GridData& grid,
                               std::vector<StagedIslandFile>& batch,
                               std::vector<std::string>& stale,
                               TaskContext* ctx = nullptr) {
    if (!bpp.available) {
        stale.emplace_back("bpp_terrain.json");
        stale.emplace_back("terrain_zones.bin");
        return;
    }
    try {
        bpp::PanoGridMapping m = bpp.mapping;
        m.tile_size_px = meta.tile_size_px;
        m.origin_px_x = meta.origin_px_x;
        m.origin_px_y = meta.origin_px_y;
        if (m.scale_x <= 0.0) m.scale_x = meta.tile_size_px;
        if (m.scale_y <= 0.0) m.scale_y = meta.tile_size_px;
        const std::string json = bpp::terrain_stats_json(
            bpp.fusion.model, &bpp.fusion, &m, meta.rebuild_tier, meta.terrain_only);
        batch.push_back({"bpp_terrain.json",
                         std::vector<std::uint8_t>(json.begin(), json.end()),
                         /*required=*/false});
    } catch (const std::exception& e) {
        if (ctx != nullptr) {
            petit::detail::emit_warn(*ctx, std::string("BPP sidecar 序列化异常：") + e.what());
        }
    } catch (...) {
        if (ctx != nullptr) petit::detail::emit_warn(*ctx, "BPP sidecar 序列化未知异常");
    }

    try {
        const auto& cs = bpp::active_bpp_map_tuning_profile().coastal_shoal;
        ShoalExtractConfig shoal_cfg{};
        shoal_cfg.shoal_nav_y_min = cs.shoal_nav_y_min;
        shoal_cfg.deep_sea_inset_cells = cs.shoal_deep_sea_inset_cells;
        const TerrainZonesData zones = build_terrain_zones_from_fusion(bpp.fusion, shoal_cfg);
        if (!zones.empty() && zones.width == grid.width && zones.height == grid.height) {
            auto tz_bytes = encode_terrain_zones_bin(zones, true);
            if (tz_bytes.ok()) {
                batch.push_back({"terrain_zones.bin", std::move(tz_bytes.value), /*required=*/false});
            } else {
                stale.emplace_back("terrain_zones.bin");
                if (ctx != nullptr) {
                    petit::detail::emit_warn(*ctx, "编码 terrain_zones.bin 失败：" + tz_bytes.error);
                }
            }
        } else {
            stale.emplace_back("terrain_zones.bin");
        }
    } catch (const std::exception& e) {
        stale.emplace_back("terrain_zones.bin");
        if (ctx != nullptr) {
            petit::detail::emit_warn(*ctx, std::string("构建 terrain_zones.bin 异常：") + e.what());
        }
    } catch (...) {
        stale.emplace_back("terrain_zones.bin");
        if (ctx != nullptr) petit::detail::emit_warn(*ctx, "构建 terrain_zones.bin 未知异常");
    }
}

bool has_nonempty_user_edits(const UserMapOverrides& ov) noexcept {
    return !ov.include_zones.empty() || !ov.exclude_zones.empty() ||
           !ov.excluded_ids.empty() || !ov.force_included_ids.empty() ||
           !ov.custom_nodes.empty() || !ov.type_overrides.empty() ||
           !ov.cell_overrides.empty();
}

// 评估重扫后新旧坐标框是否兼容既有 tile 级 user_overrides：
// 1) 同 BPP 网格及 navmesh 共享世界格坐标系，tile 坐标天然一致；

} // namespace

std::string bpp_source_summary(const BppTerrainProbe& probe) {
    if (!probe.available) return "-";
    const auto& snap = probe.fusion.snapshot;
    return "uid_hash=" + format_bpp_uid_hash(snap.uid) +
           " navmesh=" + snap.navmesh_path.filename().string() +
           " source=" +
           (snap.source_root.empty() ? snap.root : snap.source_root).string() +
           " missing=" + join_layers(snap.missing_layers);
}

// 由调用方 emit 一条 warn 后继续走 A（视觉重建）。
BppTerrainProbe probe_bpp_terrain(TaskContext& ctx,
                                  const std::filesystem::path& pi_root,
                                  const std::filesystem::path& game_cache_root,
                                  int scene,
                                  int map_id,
                                  int cell_px,
                                  bool enabled,
                                  std::string_view ocr_uid,
                                  std::string_view configured_package) {
    BppTerrainProbe probe{};
    probe.requested = enabled;
    if (!enabled) return probe;
    try {
        const int clamped_px = std::clamp(cell_px, 8, 128);
        const std::filesystem::path snap_root = pi_root / "cache" / "bpp_snapshot";
        const std::vector<std::string> candidate_packages =
            build_bpp_candidate_packages(configured_package, game_cache_root);

        std::string first_err;
        std::string matched_pkg;
        bpp::MapKey matched_key{scene, map_id};

        for (const std::string& pkg : candidate_packages) {
            std::string active_uid =
                bpp::resolve_active_account_uid(snap_root, game_cache_root, pkg);
            if (active_uid.empty() && !ocr_uid.empty()) {
                active_uid.assign(ocr_uid);
                (void)bpp::save_active_account_uid(snap_root, active_uid);
            }
            bpp::MapKey key{scene, map_id};

            // 默认主岛探测模式 (scene=2, map_id=10000031)：单次同步并按当前登录 UID 动态枚举全部可用岛屿缓存，
            // 自动剔除未烘焙矩形模板缓存（如 2_10000032），随后由 16x16 区块晶格对齐锁定 100% 匹配的那张岛屿缓存。
            if (scene == 2 && map_id == 10000031) {
                std::vector<bpp::MapKey> cand_keys = bpp::discover_scene_map_keys(
                    snap_root, scene, game_cache_root, pkg, active_uid);
                if (active_uid.empty()) {
                    // discover_scene_map_keys 内部单次 su 同步可能刚拉回 mihoyo_sdk_preference.xml
                    active_uid = bpp::resolve_active_account_uid(snap_root, game_cache_root, pkg);
                }
                if (cand_keys.empty()) {
                    static constexpr std::array<int, 8> kFallbackIds = {
                        10000031, 10000041, 10000011, 10000021, 10000051, 10000061, 10000032, 10000042};
                    for (int id : kFallbackIds) cand_keys.push_back(bpp::MapKey{scene, id});
                }
                std::vector<std::pair<bpp::MapKey, bpp::CacheFusion>> all_loaded;
                std::vector<std::pair<bpp::MapKey, bpp::CacheFusion>> baked_loaded;
                for (const auto& cand_key : cand_keys) {
                    auto cand_fusion = bpp::build_fusion_from_game_cache(
                        snap_root, cand_key, game_cache_root, pkg, clamped_px, active_uid);
                    if (cand_fusion.ok()) {
                        const bool unbaked = bpp::is_unbaked_template_fusion(cand_fusion.value);
                        if (!unbaked) {
                            baked_loaded.emplace_back(cand_key, cand_fusion.value);
                        }
                        all_loaded.emplace_back(cand_key, std::move(cand_fusion.value));
                    } else if (first_err.empty()) {
                        first_err = cand_fusion.error;
                    }
                }
                const bool fallback_to_unbaked = baked_loaded.empty() && !all_loaded.empty();
                auto chosen = !baked_loaded.empty() ? std::move(baked_loaded) : std::move(all_loaded);
                if (!chosen.empty()) {
                    probe.only_unbaked_templates = fallback_to_unbaked;
                    probe.candidates = std::move(chosen);
                    matched_key = probe.candidates.front().first;
                    probe.fusion = probe.candidates.front().second;
                    matched_pkg = pkg;
                    break;
                }
            } else {
                auto fusion = bpp::build_fusion_from_game_cache(
                    snap_root, key, game_cache_root, pkg, clamped_px, active_uid);
                if (fusion.ok()) {
                    probe.fusion = std::move(fusion.value);
                    probe.candidates.emplace_back(key, probe.fusion);
                    matched_key = key;
                    matched_pkg = pkg;
                    break;
                }
                if (first_err.empty()) {
                    first_err = fusion.error;
                }
            }
        }

        if (probe.candidates.empty()) {
            probe.error = first_err.empty() ? "未找到任何可用主岛 BPP 缓存" : first_err;
            return probe;
        }

        probe.available = true;
        const std::string uid_hash = format_bpp_uid_hash(probe.fusion.snapshot.uid);
        char buf[420];
        std::snprintf(buf, sizeof(buf),
                      "BPP 缓存地形就绪（pkg=%s 候选=%d）：uid_hash=%s map=%s poly=%d grid=%dx%d (gx>=%d,gz>=%d) "
                      "beach=%d fishing=%d cliff=%d grass=%d missing=%s",
                      matched_pkg.c_str(),
                      std::max(1, static_cast<int>(probe.candidates.size())),
                      uid_hash.c_str(),
                      matched_key.prefix().c_str(),
                      static_cast<int>(probe.fusion.polygons.size()),
                      probe.fusion.model.cols, probe.fusion.model.rows,
                      probe.fusion.grid.gx_min, probe.fusion.grid.gz_min,
                      probe.fusion.model.beach_cells, probe.fusion.model.fishing_cells,
                      probe.fusion.model.cliff_cells, probe.fusion.model.grass_cells,
                      join_layers(probe.fusion.snapshot.missing_layers).c_str());
        petit::detail::emit_info(ctx, buf);
    } catch (const std::exception& e) {
        probe.available = false;
        probe.error = std::string("BPP 探测异常: ") + e.what();
    } catch (...) {
        probe.available = false;
        probe.error = "BPP 探测未知异常";
    }
    return probe;
}

void warn_bpp_unavailable(TaskContext& ctx,
                          const BppTerrainProbe& probe,
                          bpp::RebuildTier tier) {
    if (!probe.requested || probe.available) return;
    petit::detail::emit_warn(
        ctx, "BPP 缓存地形不可用，已降级为 " + std::string(bpp::rebuild_tier_name(tier)) +
                 "（视觉重建继续，B 不阻塞建图）：" + probe.error);
}

// 把 B 的完整 WorldGrid (默认 208x144，超大岛按 16 格整区块无损扩展) 对齐到当前 pano 坐标系；
// 若存在多张候选主岛缓存（如曾拜访好友岛留下 2_10000041），按干陆地剪影 IoU 自动锁定与当前全景匹配的那张缓存！
bool apply_bpp_pano_mapping(TaskContext& ctx,
                            const ImageView& pano,
                            BppTerrainProbe& probe,
                            IslandMeta& meta,
                            const ChunkGridRectifyResult* chunk_rect) {
    if (!probe.available) return false;
    std::optional<bpp::ScopedBppMapTuningProfile> local_bpp_scope;
    if (!bpp::has_active_bpp_map_tuning_profile() && ctx.resolver != nullptr) {
        local_bpp_scope.emplace(ctx.resolver);
    }
    if (probe.only_unbaked_templates || bpp::is_unbaked_template_fusion(probe.fusion)) {
        petit::detail::emit_warn(
            ctx, "视觉重建失败，且游戏地形缓存仅命中未烘焙矩形模板，拒绝降级写盘为正式 terrain_only 岛屿");
        return false;
    }
    bpp::PanoGridMapping mapping{};
    bpp::ChunkLatticeHint hint{};
    if (chunk_rect != nullptr && chunk_rect->grid_detected && chunk_rect->tile_size_px >= 2.0) {
        hint.valid = true;
        hint.tile_size_px = chunk_rect->tile_size_px;
        hint.phase_x_px = chunk_rect->phase_x_px;
        hint.phase_y_px = chunk_rect->phase_y_px;
    }

    bool matched_ok = false;
    if (probe.candidates.size() > 1u) {
        double best_score = -1.0;
        std::size_t best_idx = 0;
        bpp::PanoGridMapping best_map{};
        for (std::size_t i = 0; i < probe.candidates.size(); ++i) {
            try {
                auto cand_map = bpp::estimate_pano_grid_mapping(
                    pano, probe.candidates[i].second.model, hint);
                if (!cand_map.ok() || cand_map.value.anisotropy > 0.45 ||
                    cand_map.value.tile_size_px < 2.0) {
                    continue;
                }
                const double sc = 0.85 * cand_map.value.iou_dry_land +
                                  0.15 * cand_map.value.iou_non_deep;
                if (sc > best_score) {
                    best_score = sc;
                    best_idx = i;
                    best_map = cand_map.value;
                    matched_ok = true;
                }
            } catch (...) {
            }
        }
        if (matched_ok) {
            probe.fusion = probe.candidates[best_idx].second;
            mapping = best_map;
            char mbuf[240];
            std::snprintf(mbuf, sizeof(mbuf),
                          "BPP 缓存剪影配准锁定：map=%s DryIoU=%.3f NonDeepIoU=%.3f sx=%.2f sy=%.2f ox=%.1f oy=%.1f locked=%d",
                          probe.candidates[best_idx].first.prefix().c_str(),
                          mapping.iou_dry_land, mapping.iou_non_deep,
                          mapping.scale_x, mapping.scale_y,
                          mapping.origin_px_x, mapping.origin_px_y,
                          mapping.chunk_locked ? 1 : 0);
            petit::detail::emit_info(ctx, mbuf);
        }
    }

    const int gw = (probe.fusion.model.cols > 0) ? probe.fusion.model.cols : bpp::kWorldGridWidth;
    const int gh = (probe.fusion.model.rows > 0) ? probe.fusion.model.rows : bpp::kWorldGridHeight;
    if (!matched_ok) {
        try {
            auto mapped = bpp::estimate_pano_grid_mapping(pano, probe.fusion.model, hint);
            if (mapped.ok() && mapped.value.anisotropy <= 0.45 &&
                mapped.value.tile_size_px >= 2.0) {
                mapping = mapped.value;
                char mbuf[220];
                std::snprintf(mbuf, sizeof(mbuf),
                              "BPP 缓存剪影配准完成：DryIoU=%.3f NonDeepIoU=%.3f sx=%.2f sy=%.2f ox=%.1f oy=%.1f locked=%d",
                              mapping.iou_dry_land, mapping.iou_non_deep,
                              mapping.scale_x, mapping.scale_y,
                              mapping.origin_px_x, mapping.origin_px_y,
                              mapping.chunk_locked ? 1 : 0);
                petit::detail::emit_info(ctx, mbuf);
            } else {
                mapping = bpp::full_frame_pano_grid_mapping(pano, gw, gh);
                petit::detail::emit_warn(
                    ctx, "BPP 全景陆地包围盒配准失败，回退全幅线性映射（B 地形仍保留）");
            }
        } catch (const std::exception& e) {
            mapping = bpp::full_frame_pano_grid_mapping(pano, gw, gh);
            petit::detail::emit_warn(ctx, std::string("BPP pano 配准异常，回退全幅线性映射：") +
                                              e.what());
        } catch (...) {
            mapping = bpp::full_frame_pano_grid_mapping(pano, gw, gh);
            petit::detail::emit_warn(ctx, "BPP pano 配准未知异常，回退全幅线性映射");
        }
    }
    probe.mapping = mapping;
    meta.tile_size_px = mapping.tile_size_px;
    meta.origin_px_x = mapping.origin_px_x;
    meta.origin_px_y = mapping.origin_px_y;
    meta.grid_w = gw;
    meta.grid_h = gh;
    return true;
}

// 将全景画布精确裁切/外海补边为与 BPP 208x144 网格 1:1 严丝合缝的规整矩形方框，
// 消除画布与网格在上下/左右错出半截的问题（origin_px 归零，尺寸等于 grid_w*tile_size_px x grid_h*tile_size_px）。
void frame_pano_to_grid_box(Image& pano_bgr,
                            IslandMeta& meta,
                            BppTerrainProbe& probe,
                            Image* grid_line_mask) {
    if (!probe.available || pano_bgr.empty() || pano_bgr.channels() < 3) return;
    if (meta.grid_w <= 0 || meta.grid_h <= 0 || !(meta.tile_size_px >= 2.0)) return;

    const double cell_px = meta.tile_size_px;
    const int target_w = std::clamp(static_cast<int>(std::lround(meta.grid_w * cell_px)), 64, 8192);
    const int target_h = std::clamp(static_cast<int>(std::lround(meta.grid_h * cell_px)), 64, 8192);
    const double src_sx = (probe.mapping.scale_x >= 1.0) ? probe.mapping.scale_x : cell_px;
    const double src_sy = (probe.mapping.scale_y >= 1.0) ? probe.mapping.scale_y : cell_px;
    const double src_ox = probe.mapping.origin_px_x;
    const double src_oy = probe.mapping.origin_px_y;
    const int sw = pano_bgr.width();
    const int sh = pano_bgr.height();
    if (std::abs(src_ox) < 0.5 && std::abs(src_oy) < 0.5 &&
        std::abs(src_sx - cell_px) < 1e-3 && std::abs(src_sy - cell_px) < 1e-3 &&
        sw == target_w && sh == target_h) {
        return;
    }

    std::vector<int> oc_b, oc_g, oc_r, all_b, all_g, all_r;
    auto sample_px = [&](int x, int y) {
        const std::uint8_t* p = pano_bgr.row(y) + static_cast<std::size_t>(x) * 3u;
        if (std::max({p[0], p[1], p[2]}) <= 4u) return;
        all_b.push_back(p[0]);
        all_g.push_back(p[1]);
        all_r.push_back(p[2]);
        if (static_cast<int>(p[0]) > static_cast<int>(p[2]) + 14 &&
            static_cast<int>(p[0]) >= static_cast<int>(p[1]) - 10) {
            oc_b.push_back(p[0]);
            oc_g.push_back(p[1]);
            oc_r.push_back(p[2]);
        }
    };
    const int step = std::max(1, std::min(sw, sh) / 256);
    for (int x = 0; x < sw; x += step) {
        sample_px(x, 0);
        sample_px(x, sh - 1);
    }
    for (int y = 0; y < sh; y += step) {
        sample_px(0, y);
        sample_px(sw - 1, y);
    }
    auto med = [](std::vector<int>& v, std::uint8_t fb) -> std::uint8_t {
        if (v.empty()) return fb;
        const std::size_t mid = v.size() / 2u;
        std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(mid), v.end());
        return static_cast<std::uint8_t>(std::clamp(v[mid], 0, 255));
    };
    const bool use_oc = oc_b.size() >= 16u;
    const std::uint8_t fb = use_oc ? med(oc_b, 85) : med(all_b, 85);
    const std::uint8_t fg = use_oc ? med(oc_g, 55) : med(all_g, 55);
    const std::uint8_t fr = use_oc ? med(oc_r, 15) : med(all_r, 15);

    Image framed(target_w, target_h, PixelFormat::BGR24, 0);
    for (int y = 0; y < target_h; ++y) {
        std::uint8_t* row = framed.row(y);
        for (int x = 0; x < target_w; ++x) {
            row[x * 3 + 0] = fb;
            row[x * 3 + 1] = fg;
            row[x * 3 + 2] = fr;
        }
    }

    // 按各向异性 (src_ox, src_oy, src_sx, src_sy) 双线性重采样到严格等轴 grid_w*cell_px x grid_h*cell_px 画布，
    // 消除 M 图俯仰残留纵横比误差导致上下/左右半截错位，并对超出源图边界的外海补边区做 24px 平滑羽化。
    const double ratio_x = src_sx / std::max(1e-6, cell_px);
    const double ratio_y = src_sy / std::max(1e-6, cell_px);
    constexpr double kFeather = 24.0;

    for (int dy = 0; dy < target_h; ++dy) {
        const double sy = src_oy + (static_cast<double>(dy) + 0.5) * ratio_y - 0.5;
        if (sy < 0.0 || sy > static_cast<double>(sh - 1)) continue;
        double ay = 1.0;
        if (src_oy < -0.5 && sy < kFeather) {
            const double t = std::clamp(sy / kFeather, 0.0, 1.0);
            ay = std::min(ay, t * t * (3.0 - 2.0 * t));
        }
        if ((src_oy + static_cast<double>(target_h) * ratio_y) > static_cast<double>(sh) + 0.5 &&
            (static_cast<double>(sh - 1) - sy) < kFeather) {
            const double t = std::clamp((static_cast<double>(sh - 1) - sy) / kFeather, 0.0, 1.0);
            ay = std::min(ay, t * t * (3.0 - 2.0 * t));
        }
        const int y0 = std::clamp(static_cast<int>(std::floor(sy)), 0, sh - 1);
        const int y1 = std::min(sh - 1, y0 + 1);
        const double wy = sy - static_cast<double>(y0);
        const std::uint8_t* r0 = pano_bgr.row(y0);
        const std::uint8_t* r1 = pano_bgr.row(y1);
        std::uint8_t* drow = framed.row(dy);

        for (int dx = 0; dx < target_w; ++dx) {
            const double sx = src_ox + (static_cast<double>(dx) + 0.5) * ratio_x - 0.5;
            if (sx < 0.0 || sx > static_cast<double>(sw - 1)) continue;
            double a = ay;
            if (src_ox < -0.5 && sx < kFeather) {
                const double t = std::clamp(sx / kFeather, 0.0, 1.0);
                a = std::min(a, t * t * (3.0 - 2.0 * t));
            }
            if ((src_ox + static_cast<double>(target_w) * ratio_x) > static_cast<double>(sw) + 0.5 &&
                (static_cast<double>(sw - 1) - sx) < kFeather) {
                const double t = std::clamp((static_cast<double>(sw - 1) - sx) / kFeather, 0.0, 1.0);
                a = std::min(a, t * t * (3.0 - 2.0 * t));
            }
            const int x0 = std::clamp(static_cast<int>(std::floor(sx)), 0, sw - 1);
            const int x1 = std::min(sw - 1, x0 + 1);
            const double wx = sx - static_cast<double>(x0);
            const std::uint8_t* p00 = r0 + static_cast<std::size_t>(x0) * 3u;
            const std::uint8_t* p01 = r0 + static_cast<std::size_t>(x1) * 3u;
            const std::uint8_t* p10 = r1 + static_cast<std::size_t>(x0) * 3u;
            const std::uint8_t* p11 = r1 + static_cast<std::size_t>(x1) * 3u;
            for (int c = 0; c < 3; ++c) {
                const double v0 = (1.0 - wx) * p00[c] + wx * p01[c];
                const double v1 = (1.0 - wx) * p10[c] + wx * p11[c];
                const double v = (1.0 - wy) * v0 + wy * v1;
                const std::uint8_t fbg = (c == 0) ? fb : ((c == 1) ? fg : fr);
                const double blended = (a >= 0.999) ? v : (a * v + (1.0 - a) * static_cast<double>(fbg));
                drow[dx * 3 + c] = static_cast<std::uint8_t>(std::clamp(std::lround(blended), 0L, 255L));
            }
        }
    }

    if (grid_line_mask != nullptr && !grid_line_mask->empty() &&
        grid_line_mask->width() == sw && grid_line_mask->height() == sh) {
        Image new_mask(target_w, target_h, PixelFormat::Gray8, 0);
        for (int dy = 0; dy < target_h; ++dy) {
            const int sy = static_cast<int>(std::lround(src_oy + (static_cast<double>(dy) + 0.5) * ratio_y - 0.5));
            if (sy < 0 || sy >= sh) continue;
            const std::uint8_t* srow = grid_line_mask->row(sy);
            std::uint8_t* drow = new_mask.row(dy);
            for (int dx = 0; dx < target_w; ++dx) {
                const int sx = static_cast<int>(std::lround(src_ox + (static_cast<double>(dx) + 0.5) * ratio_x - 0.5));
                if (sx >= 0 && sx < sw) drow[dx] = srow[sx];
            }
        }
        *grid_line_mask = std::move(new_mask);
    }

    pano_bgr = std::move(framed);
    meta.pano_w = target_w;
    meta.pano_h = target_h;
    meta.origin_px_x = 0.0;
    meta.origin_px_y = 0.0;
    probe.mapping.scale_x = cell_px;
    probe.mapping.scale_y = cell_px;
    probe.mapping.anisotropy = 0.0;
    probe.mapping.origin_px_x = 0.0;
    probe.mapping.origin_px_y = 0.0;
}

// PR #54：当拥有未拉正平面全景图时，直接在 16x16 绿色区块晶格上与 BPP WorldGrid 做逐区块对齐 + ±4 格逐格核验 + 单次分段正方形重采样，
// 一步产出 origin_px=(0,0)、尺寸精确等于 grid_w*cell_px x grid_h*cell_px 的 1:1 逐格锁定全景图！
bool try_align_and_rectify_flat_pano_to_bpp(TaskContext& ctx,
                                            const ImageView& unrect_pano,
                                            const ImageView& unrect_valid,
                                            BppTerrainProbe& probe,
                                            IslandMeta& meta,
                                            Image& io_pano,
                                            ChunkGridRectifyResult& io_chunk_rect,
                                            int target_cell_px) {
    if (!probe.available || unrect_pano.empty()) return false;
    std::optional<bpp::ScopedBppMapTuningProfile> local_bpp_scope;
    if (!bpp::has_active_bpp_map_tuning_profile() && ctx.resolver != nullptr) {
        local_bpp_scope.emplace(ctx.resolver);
    }

    bpp::AlignedChunkRectifyResult best_aligned{};
    std::size_t best_idx = 0;
    bool any_ok = false;

    if (!probe.candidates.empty()) {
        for (std::size_t i = 0; i < probe.candidates.size(); ++i) {
            auto res = bpp::align_and_rectify_pano_to_cache(
                unrect_pano, probe.candidates[i].second, unrect_valid, target_cell_px);
            if (!res.ok() || !res.value.aligned) continue;
            if (!any_ok || res.value.alignment_score > best_aligned.alignment_score) {
                best_aligned = std::move(res.value);
                best_idx = i;
                any_ok = true;
            }
        }
        if (any_ok) {
            probe.fusion = probe.candidates[best_idx].second;
        }
    } else {
        auto res = bpp::align_and_rectify_pano_to_cache(
            unrect_pano, probe.fusion, unrect_valid, target_cell_px);
        if (res.ok() && res.value.aligned) {
            best_aligned = std::move(res.value);
            any_ok = true;
        }
    }
    if (!any_ok) return false;

    const std::string chosen_map =
        (!probe.candidates.empty() && best_idx < probe.candidates.size())
            ? probe.candidates[best_idx].first.prefix()
            : "active";
    io_pano = std::move(best_aligned.rectified_bgr);
    meta.tile_size_px = best_aligned.tile_size_px;
    meta.grid_projection.pitch_x = best_aligned.raw_chunk_dx;
    meta.grid_projection.pitch_y = best_aligned.raw_chunk_dy;
    meta.origin_px_x = 0.0;
    meta.origin_px_y = 0.0;
    meta.pano_w = io_pano.width();
    meta.pano_h = io_pano.height();
    meta.grid_w = probe.fusion.model.cols;
    meta.grid_h = probe.fusion.model.rows;

    probe.mapping = {};
    probe.mapping.tile_size_px = best_aligned.tile_size_px;
    probe.mapping.scale_x = best_aligned.tile_size_px;
    probe.mapping.scale_y = best_aligned.tile_size_px;
    probe.mapping.anisotropy = 0.0;
    probe.mapping.origin_px_x = 0.0;
    probe.mapping.origin_px_y = 0.0;
    probe.mapping.used_land_bbox = true;
    probe.mapping.chunk_locked = true;
    probe.mapping.iou_dry_land = best_aligned.iou_island;
    probe.mapping.iou_non_deep = best_aligned.iou_island;

    io_chunk_rect.grid_detected = true;
    io_chunk_rect.tile_size_px = best_aligned.tile_size_px;
    io_chunk_rect.chunk_px = 16.0 * best_aligned.tile_size_px;
    io_chunk_rect.phase_x_px = 0.0;
    io_chunk_rect.phase_y_px = 0.0;
    io_chunk_rect.grid_line_mask = build_chunk_grid_line_mask(
        io_pano.view(), io_chunk_rect.chunk_px, 0.0, 0.0);

    const std::string uid_hash = format_bpp_uid_hash(probe.fusion.snapshot.uid);
    char mbuf[280];
    std::snprintf(mbuf, sizeof(mbuf),
                  "BPP 16x16 区块晶格逐格锁定完成：map=%s uid_hash=%s score=%.4f IslandIoU=%.3f "
                  "residual=(%d,%d)格 chunks=%dx%d cell_px=%.0f pano=%dx%d",
                  chosen_map.c_str(),
                  uid_hash.c_str(),
                  best_aligned.alignment_score,
                  best_aligned.iou_island,
                  best_aligned.residual_col_cells,
                  best_aligned.residual_row_cells,
                  best_aligned.chunks_x,
                  best_aligned.chunks_y,
                  best_aligned.tile_size_px,
                  meta.pano_w,
                  meta.pano_h);
    petit::detail::emit_info(ctx, mbuf);
    return true;
}

void fill_bpp_meta(IslandMeta& meta, const BppTerrainProbe& probe, bpp::RebuildTier tier) {
    meta.rebuild_tier = std::string(bpp::rebuild_tier_name(tier));
    meta.terrain_only = (tier == bpp::RebuildTier::B);
    meta.bpp_used = probe.available;
    meta.bpp_uid.clear();
    meta.bpp_navmesh.clear();
    meta.bpp_source_root.clear();
    meta.bpp_missing_layers.clear();
    if (!probe.available) return;
    const auto& snap = probe.fusion.snapshot;
    meta.bpp_uid = snap.uid;
    meta.bpp_navmesh = snap.navmesh_path.filename().string();
    meta.bpp_source_root =
        (snap.source_root.empty() ? snap.root : snap.source_root).string();
    meta.bpp_missing_layers = snap.missing_layers;
}

GridData choose_base_grid(const BppTerrainProbe& bpp,
                          const GridData& visual,
                          bpp::RebuildTier tier) {
    if (!bpp.available || !bpp::tier_has_terrain(tier)) return visual;
    GridData base = bpp::terrain_model_to_grid_data(bpp.fusion.model);
    bpp::apply_exact_cache_nav_fusion(base, bpp.fusion,
                                      bpp::tier_has_visual(tier) ? &visual : nullptr);
    return base;
}

Result<bool> commit_visual_island_generation(const std::filesystem::path& island_dir,
                                             const ImageView& pano_bgr,
                                             const ImageView& center_thumb,
                                             const IslandMeta& meta,
                                             const GridData& grid,
                                             const std::vector<MapObject>& objects,
                                             const BppTerrainProbe& bpp_probe,
                                             TaskContext* ctx) {
    auto pano_bytes = encode_png_bytes(pano_bgr);
    if (!pano_bytes.ok()) return Result<bool>::failure("编码 pano_rect.png 失败: " + pano_bytes.error);
    auto grid_bytes = encode_grid_bin(grid, true);
    if (!grid_bytes.ok()) return Result<bool>::failure("编码 grid.bin 失败: " + grid_bytes.error);

    auto str_bytes = [](std::string_view sv) {
        return std::vector<std::uint8_t>(sv.begin(), sv.end());
    };
    std::vector<StagedIslandFile> batch;
    std::vector<std::string> stale = {"bpp_terrain_only.json"};
    batch.push_back({"pano_rect.png", std::move(pano_bytes.value), true});
    if (!center_thumb.empty()) {
        // 克隆缩略图并涂黑右下角 UID（y>=93.75%，与 NCC 中央 10% 裁边严格不相交），保留调用方原帧不变。
        Image masked_thumb = Image::from_view(center_thumb);
        petit::common::mask_bottom_right_uid(masked_thumb);
        auto thumb_bytes = encode_png_bytes(masked_thumb.view());
        if (!thumb_bytes.ok()) {
            return Result<bool>::failure("编码 center_thumb.png 失败: " + thumb_bytes.error);
        }
        batch.push_back({"center_thumb.png", std::move(thumb_bytes.value), false});
    }
    batch.push_back({"pano_meta.json", str_bytes(encode_island_meta_json(meta)), true});
    batch.push_back({"grid.bin", std::move(grid_bytes.value), true});
    if (grid.has_elevation()) {
        auto elev_bytes = encode_grid_elevation_bin(grid, true);
        if (!elev_bytes.ok()) return Result<bool>::failure("编码 elevation.bin 失败: " + elev_bytes.error);
        batch.push_back({"elevation.bin", std::move(elev_bytes.value), true});
    } else {
        stale.emplace_back("elevation.bin");
    }
    if (grid.has_soft_cost()) {
        auto soft_bytes = encode_grid_soft_cost_bin(grid, true);
        if (!soft_bytes.ok()) return Result<bool>::failure("编码 soft_cost.bin 失败: " + soft_bytes.error);
        batch.push_back({"soft_cost.bin", std::move(soft_bytes.value), false});
    } else {
        stale.emplace_back("soft_cost.bin");
    }
    batch.push_back({"objects.json", str_bytes(encode_map_objects_json(objects)), true});
    append_bpp_sidecar_staged(bpp_probe, meta, grid, batch, stale, ctx);

    auto committed = commit_island_generation(
        island_dir, meta.island_id, meta.rebuild_tier, /*terrain_only=*/false, batch, stale);
    if (!committed.ok()) return Result<bool>::failure(committed.error);
    return Result<bool>::success(true);
}

bool are_override_frames_compatible(const IslandMeta& prev, const IslandMeta& next) noexcept {
    if (prev.grid_w <= 0 || prev.grid_h <= 0 ||
        prev.grid_w != next.grid_w || prev.grid_h != next.grid_h) {
        return false;
    }
    if (prev.bpp_used && next.bpp_used &&
        !prev.bpp_navmesh.empty() && prev.bpp_navmesh == next.bpp_navmesh) {
        return true;
    }
    if (prev.tile_size_px <= 1e-6 || next.tile_size_px <= 1e-6) {
        return false;
    }
    const double tile_tol = std::max(0.5, prev.tile_size_px * 0.02);
    const double origin_tol = std::max(1.5, prev.tile_size_px * 0.15);
    return std::abs(prev.tile_size_px - next.tile_size_px) <= tile_tol &&
           std::abs(prev.origin_px_x - next.origin_px_x) <= origin_tol &&
           std::abs(prev.origin_px_y - next.origin_px_y) <= origin_tol;
}

// 判断目标目录是否存在须保护的用户编辑（非空框选/排除/自定义节点，或旧文件存在但无法读取）。
// 注意：首建即写入空 user_overrides.json，空配置岛屿必须返回 false 以免无端阻塞重建。
bool has_protected_user_overrides(const std::filesystem::path& island_dir,
                                  UserMapOverrides* out_loaded,
                                  bool* out_file_corrupt) {
    if (out_file_corrupt != nullptr) *out_file_corrupt = false;
    const std::filesystem::path ov_path = island_dir / "user_overrides.json";
    std::error_code ec;
    const bool exists = std::filesystem::exists(ov_path, ec);
    if (ec) {
        if (out_file_corrupt != nullptr) *out_file_corrupt = true;
        return true;
    }
    if (!exists) return false;
    auto loaded = load_user_overrides(ov_path);
    if (!loaded.ok()) {
        if (out_file_corrupt != nullptr) *out_file_corrupt = true;
        return true;
    }
    const bool nonempty = has_nonempty_user_edits(loaded.value);
    if (out_loaded != nullptr) *out_loaded = std::move(loaded.value);
    return nonempty;
}

// B 单独可用时写 terrain_only 缓存。已有 A 视觉缓存时拒绝覆盖，避免丢树木/玩家地图。
bool write_terrain_only_fallback(TaskContext& ctx,
                                 const std::filesystem::path& island_dir,
                                 const std::string& island_id,
                                 const std::string& planet_name,
                                 const std::string& dhash_hex,
                                 const BppTerrainProbe& probe,
                                 std::string_view reason) {
    if (!probe.available) return false;
    if (probe.only_unbaked_templates || bpp::is_unbaked_template_fusion(probe.fusion)) {
        petit::detail::emit_warn(
            ctx, "视觉重建失败，且游戏地形缓存仅命中未烘焙矩形模板，拒绝降级写盘为正式 terrain_only 岛屿");
        return false;
    }
    auto existing = load_island_meta(island_dir / "pano_meta.json");
    std::error_code ec;
    const bool has_visual = (!existing.ok() || !existing.value.terrain_only) &&
                            (std::filesystem::exists(island_dir / "pano_rect.png", ec) ||
                             std::filesystem::exists(island_dir / "objects.json", ec));
    if (has_visual) {
        petit::detail::emit_warn(ctx, "B 可用但该岛屿已有 A 视觉缓存，拒绝用 terrain_only 覆盖");
        return false;
    }
    try {
        auto saved = bpp::save_terrain_only_island(island_dir, probe.fusion, island_id,
                                                   planet_name, dhash_hex, reason);
        if (!saved.ok()) {
            petit::detail::emit_err(ctx, "B 单独建图写盘失败：" + saved.error);
            return false;
        }
    } catch (const std::exception& e) {
        petit::detail::emit_err(ctx, std::string("B 单独建图写盘异常：") + e.what());
        return false;
    } catch (...) {
        petit::detail::emit_err(ctx, "B 单独建图写盘未知异常");
        return false;
    }
    petit::detail::emit_warn(
        ctx, "视觉重建失败，已降级为 B（terrain_only）：仅产出 grid.bin + bpp_terrain.json，"
             "可寻路，不含树木视觉数据；" + bpp_source_summary(probe) + "；原因=" +
                 std::string(reason));
    return true;
}


} // namespace petit::nav::action_detail
