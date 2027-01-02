#include "nav_action_internal.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include "petit/nav/bpp_map_tuning_profile.hpp"
#include "petit/nav/flat_grid_stitch.hpp"
#include "petit/nav/homography_stitch.hpp"
#include "petit/nav/pose_estimator.hpp"
#include "petit/nav/spherical_stitch.hpp"
#include "petit/nav/voxel_detector.hpp"
#include "petit/png_loader.hpp"
#include "../task_internal.hpp"

namespace petit {

bool run_island_map_update(TaskContext& ctx) {
    return run_island_map_update(ctx, nav::IslandMapUpdateConfig{});
}

bool run_island_map_update(TaskContext& ctx, const nav::IslandMapUpdateConfig& cfg) {
    using namespace nav;
    using namespace nav::action_detail;
    PETIT_OP_ROUND(ctx);
    PETIT_OP_SPAN(common::OpCategory::Navigation, "island_map_update");
    if (!ctx.clock) {
        petit::detail::emit_err(ctx, "岛屿地图更新失败：TaskContext 缺少时钟依赖");
        return false;
    }
    bpp::ScopedBppMapTuningProfile bpp_tuning_scope(ctx.resolver);
    const double t0 = ctx.clock->now_s();
    const std::filesystem::path pi_root = resolve_pi_root(ctx, cfg.pi_root);

    // NAV-14：terrain_source="b_only" 走真实离线纯 B 地形增量更新与原子发布，零开图零触控，
    // 并严守 NAV-03 视觉岛保护红线（绝不覆盖任何已有 A/A+B 视觉地图目录）。
    if (cfg.terrain_source == "b_only") {
        if (!cfg.effective_use_game_cache_terrain()) {
            petit::detail::emit_err(
                ctx, "纯 B 档增量更新已拦截：全局开关 AllowGameCacheRead 未开启，禁止读取游戏本地缓存地形");
            return false;
        }
        if (ctx.should_stop()) return false;
        petit::detail::emit_info(ctx, "开始岛屿地图增量更新（档位=B 纯游戏缓存）：离线解析 NVDB + BTID 地形……");
        BppTerrainProbe bpp_probe = probe_bpp_terrain(
            ctx, pi_root, cfg.game_cache_root, cfg.game_cache_scene, cfg.game_cache_map_id,
            cfg.game_cache_cell_px, cfg.effective_use_game_cache_terrain(), /*ocr_uid=*/{}, cfg.package);
        if (!bpp_probe.available) {
            petit::detail::emit_err(ctx, "纯 B 档增量更新失败：未读到可用的 BPP 游戏缓存地形（" + bpp_probe.error + "）");
            return false;
        }
        if (bpp_probe.only_unbaked_templates || bpp::is_unbaked_template_fusion(bpp_probe.fusion)) {
            petit::detail::emit_err(ctx, "纯 B 档增量更新失败：仅检测到未烘焙矩形模板缓存，拒绝落盘为正式地形");
            return false;
        }

        const std::string nav_name = bpp_probe.fusion.snapshot.navmesh_path.filename().string();
        const std::string terrain_identity =
            "bpp_b_only_v1|" + bpp_probe.fusion.snapshot.uid + "|" + nav_name + "|" +
            std::to_string(bpp_probe.fusion.model.cols) + "x" +
            std::to_string(bpp_probe.fusion.model.rows);
        const std::string synth_hash = dhash64_to_hex(hash_target_key_fnv1a(terrain_identity));

        std::string island_id;
        std::filesystem::path island_dir;
        std::string display_name = "island";

        if (!cfg.island_id.empty()) {
            auto dir_res = island_dir_path(pi_root, cfg.island_id);
            if (!dir_res.ok()) {
                petit::detail::emit_err(ctx, dir_res.error);
                return false;
            }
            std::error_code ec;
            if (!std::filesystem::exists(dir_res.value / "pano_meta.json", ec) || ec) {
                petit::detail::emit_err(ctx, "未找到可更新的纯 B 岛屿缓存，请先执行 PetitIslandMapInit");
                return false;
            }
            if (has_visual_artifacts(dir_res.value)) {
                petit::detail::emit_err(
                    ctx, "纯 B 增量更新拒绝覆盖已有视觉岛屿目录（含 pano_rect/objects），请改用 A+B 或 A 档");
                return false;
            }
            auto existing = load_island_meta(dir_res.value / "pano_meta.json");
            if (!existing.ok() || !existing.value.terrain_only) {
                petit::detail::emit_err(
                    ctx, "纯 B 增量更新拒绝覆盖非纯地形岛屿（terrain_only=false），请改用 A+B 或 A 档");
                return false;
            }
            if (!existing.value.bpp_uid.empty() && !bpp_probe.fusion.snapshot.uid.empty() &&
                existing.value.bpp_uid != bpp_probe.fusion.snapshot.uid) {
                petit::detail::emit_err(ctx, "纯 B 增量更新拒绝跨账号 UID 覆盖既有地形缓存");
                return false;
            }
            island_id = cfg.island_id;
            island_dir = dir_res.value;
            if (!existing.value.display_name.empty()) {
                display_name = existing.value.display_name;
            }
        } else {
            // 未指定 island_id 时优先复用同身份（UID + navmesh + 尺寸 或 center_dhash）的既有纯 B 目录，
            // 严禁触碰任何含视觉产物的 A / A+B 岛屿目录。
            for (const std::string& cand_id : list_cached_island_ids(pi_root)) {
                auto cand_dir_res = island_dir_path(pi_root, cand_id);
                if (!cand_dir_res.ok()) continue;
                const std::filesystem::path& cand_dir = cand_dir_res.value;
                if (has_visual_artifacts(cand_dir)) continue;
                auto cand_meta = load_island_meta(cand_dir / "pano_meta.json");
                if (!cand_meta.ok() || !cand_meta.value.terrain_only) continue;
                const bool hash_match = (cand_meta.value.center_dhash == synth_hash);
                const bool identity_match =
                    !bpp_probe.fusion.snapshot.uid.empty() &&
                    cand_meta.value.bpp_uid == bpp_probe.fusion.snapshot.uid &&
                    cand_meta.value.bpp_navmesh == nav_name &&
                    cand_meta.value.grid_w == bpp_probe.fusion.model.cols &&
                    cand_meta.value.grid_h == bpp_probe.fusion.model.rows;
                if (hash_match || identity_match) {
                    island_id = cand_id;
                    island_dir = cand_dir;
                    if (!cand_meta.value.display_name.empty()) {
                        display_name = cand_meta.value.display_name;
                    }
                    break;
                }
            }
            if (island_id.empty()) {
                island_id = make_island_id("island_terrain", synth_hash);
                auto dir_res = island_dir_path(pi_root, island_id);
                if (!dir_res.ok()) {
                    petit::detail::emit_err(ctx, dir_res.error);
                    return false;
                }
                island_dir = dir_res.value;
            }
        }

        // 终态护栏（NAV-03）：无论命中既有目录还是回退派生目录，落盘前均禁止覆盖含视觉产物的岛屿目录。
        if (has_visual_artifacts(island_dir)) {
            petit::detail::emit_err(
                ctx, "纯 B 增量更新终态保护拒绝覆盖已有视觉岛屿目录（含 pano_rect/objects），请改用 A+B 或 A 档");
            return false;
        }
        auto saved = bpp::save_terrain_only_island(
            island_dir, bpp_probe.fusion, island_id, display_name, synth_hash, "map_update:terrain_source=b_only");
        if (!saved.ok()) {
            petit::detail::emit_err(ctx, "纯 B 档增量更新写盘失败：" + saved.error);
            return false;
        }

        UserMapOverrides ov{};
        if (auto ov_res = load_user_overrides(island_dir / "user_overrides.json"); ov_res.ok()) {
            ov = std::move(ov_res.value);
        }
        MinimapStateSnapshot snap{};
        snap.island_id = island_id;
        snap.revision = ov.revision;
        snap.targets_total = 0;
        snap.targets_done = 0;
        snap.pano_w = 0;
        snap.pano_h = 0;
        snap.pano_updated_at = current_epoch_sec();
        snap.phase = "ready";
        snap.status = "ready";
        snap.updated_at_ms = current_epoch_ms();
        (void)save_minimap_state(island_dir / "minimap_state.json", snap);

        const std::string opaque_tag = make_opaque_island_tag(island_id);
        const double elapsed = std::max(1e-3, ctx.clock->now_s() - t0);
        emit_nav_metric(ctx, opaque_tag, ov.revision, 0, 0,
                        static_cast<int>(ov.include_zones.size() + ov.exclude_zones.size()),
                        0.0, 0, 1.0 / elapsed);
        petit::detail::emit_ok(ctx, "岛屿地图增量更新完成：key=" + opaque_tag +
                                        "，档位=B（纯游戏缓存离线更新），B=" + bpp_source_summary(bpp_probe));
        return true;
    }

    if (!ctx.frames || !ctx.touch || !ctx.mapper) {
        petit::detail::emit_err(ctx, "岛屿地图更新失败：TaskContext 缺少核心依赖");
        return false;
    }
    const std::string sweep_mode = normalize_sweep_mode(cfg.sweep_mode);

    if (!open_mobile_map(ctx)) {
        petit::detail::emit_err(ctx, "打开移动端大地图失败或已停止");
        return false;
    }
    MapOverlayGuard close_guard(ctx, true);

    bool use_pr54_update = false;
    std::string eff_update_mode = sweep_mode;
    if (eff_update_mode == "flat_grid" && !(cfg.grid_cols == 1 && cfg.grid_rows == 1)) {
        if (set_mobile_region_load_grid(ctx, true)) {
            use_pr54_update = true;
        } else {
            eff_update_mode = "adaptive_ocean";
        }
    } else if (eff_update_mode == "flat_grid") {
        eff_update_mode = "fixed_grid";
    }
    if (use_pr54_update) {
        if (!ensure_max_map_zoom(ctx)) {
            (void)set_mobile_region_load_grid(ctx, false);
            return false;
        }
    } else {
        if (!ensure_min_map_zoom(ctx, cfg.assume_min_zoom, cfg.manual_zoom_grace_s)) {
            return false;
        }
    }

    CalibrationData calib{};
    auto sweep_res = use_pr54_update
                         ? nav::detail::capture_flat_grid_serpentine_tiles(
                               ctx, std::max(18, cfg.grid_cols), std::max(20, cfg.grid_rows),
                               calib.arrow_foot_offset_px, calib.self_player_name)
                         : ((eff_update_mode == "fixed_grid")
                                ? nav::detail::capture_fixed_serpentine_tiles(
                                      ctx, cfg.grid_cols, cfg.grid_rows, cfg.overlap_ratio,
                                      calib.arrow_foot_offset_px, calib.self_player_name)
                                : nav::detail::capture_adaptive_ocean_tiles(
                                      ctx, cfg.grid_cols, cfg.grid_rows, cfg.overlap_ratio,
                                      calib.arrow_foot_offset_px, calib.self_player_name));
    if (use_pr54_update && !ctx.should_stop()) {
        (void)set_mobile_region_load_grid(ctx, false);
    }
    close_guard.close_now();
    if (!sweep_res.ok()) {
        petit::detail::emit_err(ctx, "增量扫图失败：" + sweep_res.error);
        return false;
    }

    const Image& center_frame = sweep_res.value.center_frame;
    const std::string planet_name = ocr_planet_name(ctx, center_frame.view(), "island");
    const std::string dhash_hex = dhash64_to_hex(compute_dhash64(center_frame.view()));
    const std::string fp_id = make_island_id(planet_name, dhash_hex);
    const auto matched = locate_cached_island(pi_root, cfg.island_id, fp_id,
                                              center_frame.view(), 0.78, planet_name);
    if (!matched.has_value()) {
        petit::detail::emit_err(ctx, "未找到可更新的岛屿缓存，请先执行 PetitIslandMapInit");
        return false;
    }
    const std::string island_id = matched->first;
    auto dir_res = island_dir_path(pi_root, island_id);
    if (!dir_res.ok()) {
        petit::detail::emit_err(ctx, dir_res.error);
        return false;
    }
    const std::filesystem::path island_dir = dir_res.value;
    const std::string upd_ocr_uid = try_ocr_screen_uid(ctx, center_frame.view());
    if (cfg.save_debug_tiles) {
        save_scanned_debug_tiles(ctx, island_dir, sweep_res.value,
                                 use_pr54_update ? "flat_grid_update" : eff_update_mode);
    } else {
        cleanup_stale_debug_tiles(island_dir, &ctx);
    }

    auto prev_meta_res = load_island_meta(island_dir / "pano_meta.json");
    auto prev_objs_res = load_map_objects(island_dir / "objects.json");
    const double tile_px = prev_meta_res.ok() ? prev_meta_res.value.tile_size_px : cfg.tile_size_px;

    BppTerrainProbe bpp_probe = probe_bpp_terrain(
        ctx, pi_root, cfg.game_cache_root, cfg.game_cache_scene, cfg.game_cache_map_id,
        cfg.game_cache_cell_px, cfg.effective_use_game_cache_terrain(), upd_ocr_uid, cfg.package);
    const int target_bpp_w = (bpp_probe.available && bpp_probe.fusion.model.cols > 0)
                                 ? bpp_probe.fusion.model.cols
                                 : bpp::kWorldGridWidth;
    const int target_bpp_h = (bpp_probe.available && bpp_probe.fusion.model.rows > 0)
                                 ? bpp_probe.fusion.model.rows
                                 : bpp::kWorldGridHeight;
    const bool prev_has_bpp_frame =
        prev_meta_res.ok() && prev_meta_res.value.grid_w == target_bpp_w &&
        prev_meta_res.value.grid_h == target_bpp_h;
    if (bpp_probe.available && prev_meta_res.ok() && !prev_has_bpp_frame &&
        !prev_meta_res.value.terrain_only) {
        // 旧 A 缓存的 objects/user_overrides 都在旧网格坐标系里；增量更新直接切到 B
        // 会让坐标漂移。保持 A，提示用户显式重建（Init 会重新检测并重建对象）。
        petit::detail::emit_warn(
            ctx, "旧岛屿缓存不是 B 208x144 坐标系，增量更新保持 A 档以避免 objects/框选坐标漂移；"
                 "如需 A+B 请执行 PetitIslandMapInit 重建");
        bpp_probe.available = false;
        bpp_probe.requested = false;
        bpp_probe.error = "旧缓存坐标系不兼容 B";
    }

    bool used_spherical = false;
    ChunkGridRectifyResult upd_chunk_rect{};
    IslandMeta updated_grid{};
    bool grid_aligned = false;
    Result<StitchResult> stitch_res = Result<StitchResult>::failure("未初始化增量拼接");
    if (use_pr54_update) {
        const bool can_direct_bpp_align =
            prev_has_bpp_frame && bpp_probe.available && prev_meta_res.value.flat_max_zoom &&
            prev_meta_res.value.origin_px_x == 0 && prev_meta_res.value.origin_px_y == 0 &&
            tile_px >= 4 && tile_px <= 64 && tile_px == std::round(tile_px);
        FlatGridStitchConfig fcfg{};
        fcfg.apply_safe_crop = true;
        fcfg.rectify_chunk_grid = true;
        fcfg.skip_final_chunk_rectify = can_direct_bpp_align;
        fcfg.repair_black_holes = true;
        fcfg.default_tile_size_px = tile_px;
        fcfg.nominal_step_x_px = sweep_res.value.nominal_step_x_px;
        fcfg.nominal_step_y_px = sweep_res.value.nominal_step_y_px;
        fcfg.serpentine_sweep = sweep_res.value.serpentine_sweep;
        auto flat_res = stitch_flat_grid_rows(sweep_res.value.tiles, fcfg);
        if (flat_res.ok()) {
            upd_chunk_rect = std::move(flat_res.value.chunk_grid);
            // Keep legacy square caches at their original pitch (including
            // 15 px). Rebuilding at a different scale shifts saved regions.
            if (can_direct_bpp_align) {
                updated_grid.grid_projection = flat_res.value.grid_projection;
                grid_aligned = try_align_and_rectify_flat_pano_to_bpp(
                    ctx, flat_res.value.unrectified_pano_bgr.view(), flat_res.value.unrectified_valid_mask.view(),
                    bpp_probe, updated_grid, flat_res.value.stitch.panorama_bgr, upd_chunk_rect, static_cast<int>(tile_px));
                if (!grid_aligned && !flat_res.value.unrectified_pano_bgr.empty()) {
                    upd_chunk_rect = rectify_pano_by_chunk_grid(flat_res.value.unrectified_pano_bgr.view(), tile_px);
                    flat_res.value.stitch.panorama_bgr = std::move(upd_chunk_rect.rectified_bgr);
                }
            }
            stitch_res = Result<StitchResult>::success(std::move(flat_res.value.stitch));
        } else {
            stitch_res = Result<StitchResult>::failure(flat_res.error);
        }
    } else {
        stitch_res = nav::detail::stitch_island_tiles_with_retry(
            sweep_res.value.tiles, cfg.overlap_ratio, cfg.top_inset_ratio, cfg.use_spherical_unwarp, &used_spherical);
    }
    if (!stitch_res.ok()) {
        petit::detail::emit_err(ctx, "增量拼接失败（旧缓存完好未覆盖，档位=" +
                                         std::string(bpp::rebuild_tier_name(
                                             bpp::resolve_rebuild_tier(false, bpp_probe.available))) +
                                         "）：" + stitch_res.error);
        return false;
    }
    warn_bpp_unavailable(ctx, bpp_probe, bpp::RebuildTier::A);

    // 与旧全景配准并将新全景重采样回旧画布坐标系，确保与既有 user_overrides.json 零坐标系撕裂；
    // 初始局部配准失败时先以同态高通全图粗搜重试 1 次，若仍失败则拒绝覆盖旧缓存。
    Image aligned_pano = std::move(stitch_res.value.panorama_bgr);
    bool aligned_to_prev = false;
    bool prev_ov_corrupt_upd = false;
    const bool old_edits_exist_upd =
        has_protected_user_overrides(island_dir, nullptr, &prev_ov_corrupt_upd);
    if (auto prev_pano = load_png_file(island_dir / "pano_rect.png"); prev_pano.ok() && !prev_pano.value.empty()) {
        const int search_rad = std::clamp(static_cast<int>(std::ceil(tile_px * 1.25)), 24, 64);
        auto reg = register_tile_pair(prev_pano.value.view(), aligned_pano.view(), {0.0, 0.0}, search_rad);
        if (!reg.ok || reg.ncc < 0.35) {
            if (const auto coarse = estimate_coarse_highpass_shift(prev_pano.value.view(), aligned_pano.view());
                coarse.has_value()) {
                reg = register_tile_pair(prev_pano.value.view(), aligned_pano.view(), *coarse, search_rad);
            }
        }
        if (!reg.ok || reg.ncc < 0.35 || tile_px <= 1e-6 ||
            (grid_aligned && (prev_pano.value.width() != aligned_pano.width() ||
                              prev_pano.value.height() != aligned_pano.height() ||
                              std::hypot(reg.dx, reg.dy) > tile_px))) {
            petit::detail::emit_err(
                ctx, "增量更新与旧全景配准失败（NCC=" + std::to_string(reg.ncc) +
                         "，已拒绝覆盖旧缓存以保护既有 user_overrides 坐标系）");
            return false;
        }
        if (!grid_aligned) {
            aligned_pano = nav::detail::align_panorama_to_prev_frame(
                prev_pano.value.view(), aligned_pano.view(), reg.dx, reg.dy);
        }
        aligned_to_prev = true;
    } else if (old_edits_exist_upd || prev_ov_corrupt_upd) {
        // 旧 pano_rect.png 缺失或损坏时无法进行画布配准：若存在非空用户框选/排除（或文件损坏），
        // 除非同 BPP 正射锁同一世界格维度，否则必须拒绝盲覆以免既有框选错绑到新坐标系。
        const bool safe_bpp_orthophoto =
            grid_aligned && !prev_ov_corrupt_upd && prev_meta_res.ok() &&
            prev_meta_res.value.bpp_used &&
            prev_meta_res.value.grid_w == target_bpp_w &&
            prev_meta_res.value.grid_h == target_bpp_h;
        if (!safe_bpp_orthophoto) {
            petit::detail::emit_err(
                ctx, "旧全景图 pano_rect.png 缺失或不可读，无法校验既有 user_overrides 坐标系，已拒绝增量覆写");
            return false;
        }
    }

    IslandMeta meta = prev_meta_res.ok() ? prev_meta_res.value : IslandMeta{};
    meta.island_id = island_id;
    meta.center_dhash = dhash_hex;
    meta.tile_size_px = tile_px;
    meta.pano_w = aligned_pano.width();
    meta.pano_h = aligned_pano.height();
    if (grid_aligned) {
        meta.grid_projection = updated_grid.grid_projection;
        meta.use_spherical_unwarp = false;
    } else if (!aligned_to_prev) {
        meta.grid_projection = {};
        meta.flat_max_zoom = use_pr54_update;
        meta.use_spherical_unwarp = used_spherical;
    }
    const bool keep_prev_bpp_frame = (meta.grid_w == target_bpp_w &&
                                      meta.grid_h == target_bpp_h &&
                                      meta.tile_size_px > 1e-6);
    const double prev_tile_px = meta.tile_size_px;
    const double prev_origin_x = meta.origin_px_x;
    const double prev_origin_y = meta.origin_px_y;
    if (!grid_aligned && apply_bpp_pano_mapping(ctx, aligned_pano.view(), bpp_probe, meta,
                               use_pr54_update ? &upd_chunk_rect : nullptr) &&
        keep_prev_bpp_frame) {
        // 增量更新必须保持旧画布坐标系，绝不能重算 pano->grid 映射导致 user_overrides 漂移。
        meta.tile_size_px = prev_tile_px;
        meta.origin_px_x = prev_origin_x;
        meta.origin_px_y = prev_origin_y;
        bpp_probe.mapping.tile_size_px = prev_tile_px;
        bpp_probe.mapping.origin_px_x = prev_origin_x;
        bpp_probe.mapping.origin_px_y = prev_origin_y;
    }
    if (!bpp_probe.available &&
        (!aligned_to_prev || meta.grid_w <= 0 || meta.grid_h <= 0)) {
        meta.grid_w = std::max(1, static_cast<int>(std::ceil(meta.pano_w / tile_px)));
        meta.grid_h = std::max(1, static_cast<int>(std::ceil(meta.pano_h / tile_px)));
    }
    meta.updated_at = current_epoch_sec();

    ClassicalDetectorConfig upd_det_cfg{};
    if (!upd_chunk_rect.grid_line_mask.empty() &&
        upd_chunk_rect.grid_line_mask.width() == aligned_pano.width() &&
        upd_chunk_rect.grid_line_mask.height() == aligned_pano.height()) {
        upd_det_cfg.grid_line_exclusion = std::move(upd_chunk_rect.grid_line_mask);
    }
    const auto detector = make_voxel_object_detector(resolve_optional_voxel_model(ctx.resolver), nullptr, std::move(upd_det_cfg));
    auto det_res = detector.detect(aligned_pano.view(), meta);
    if (!det_res.ok()) {
        petit::detail::emit_err(ctx, "增量对象检测失败（旧缓存完好未覆盖，档位=" +
                                         std::string(bpp::rebuild_tier_name(
                                             bpp::resolve_rebuild_tier(false, bpp_probe.available))) +
                                         "）：" + det_res.error);
        return false;
    }

    const std::vector<MapObject> prev_objs = prev_objs_res.ok() ? prev_objs_res.value : std::vector<MapObject>{};
    auto merged = merge_incremental_objects(prev_objs, det_res.value.objects, {0.0, 0.0}, cfg.fruit_match_radius_tiles);
    const bool bpp_can_carry_visual = bpp_probe.available &&
                                      !bpp_probe.only_unbaked_templates &&
                                      !bpp::is_unbaked_template_fusion(bpp_probe.fusion) &&
                                      meta.pano_w >= 64 && meta.pano_h >= 64;
    if (is_degenerate_island_cache(meta, merged, stitch_res.value.stitched_count) &&
        !bpp_can_carry_visual) {
        petit::detail::emit_err(ctx, "增量更新检测到退化残图，已拒绝覆盖旧缓存");
        return false;
    }

    const auto tier = bpp::resolve_rebuild_tier(true, bpp_probe.available);
    fill_bpp_meta(meta, bpp_probe, tier);
    WeightedTraversableGrid wgrid(choose_base_grid(bpp_probe, det_res.value.grid, tier));
    int active_trees = 0;
    int preserved_shaken_fruits = 0;
    for (auto& obj : merged) {
        if (!obj.removed && (obj.species == "fruit" || obj.species == "plain")) {
            ++active_trees;
            if (obj.species == "fruit" && !obj.has_fruit_now) ++preserved_shaken_fruits;
            if (const auto spot = select_approach_xy(wgrid, obj); spot.has_value()) {
                obj.approach_x = spot->x;
                obj.approach_y = spot->y;
                obj.face_yaw_deg = spot->face_yaw_deg;
            }
        }
    }

    // 保留已有 user_overrides.json 与 calibration.json，绝不覆盖用户手动排除/框选！
    auto committed = commit_visual_island_generation(
        island_dir, aligned_pano.view(), center_frame.view(), meta,
        wgrid.data(), merged, bpp_probe, &ctx);
    if (!committed.ok()) {
        petit::detail::emit_err(ctx, "增量更新原子提交失败：" + committed.error);
        return false;
    }

    std::int64_t rev = 0;
    int zones = 0;
    if (auto ov = load_user_overrides(island_dir / "user_overrides.json"); ov.ok()) {
        rev = ov.value.revision;
        zones = static_cast<int>(ov.value.include_zones.size() + ov.value.exclude_zones.size());
    }

    // 立即发布 phase="ready" + 新 pano_updated_at，触发 Android PanoCacheTracker 热重载全景。
    MinimapStateSnapshot snap{};
    snap.island_id = island_id;
    snap.revision = rev;
    snap.targets_total = active_trees;
    snap.pano_w = meta.pano_w;
    snap.pano_h = meta.pano_h;
    snap.pano_updated_at = meta.updated_at;
    snap.phase = "ready";
    snap.status = "ready";
    snap.updated_at_ms = current_epoch_ms();
    (void)save_minimap_state(island_dir / "minimap_state.json", snap);

    const std::string opaque_tag = make_opaque_island_tag(island_id);
    const double elapsed = std::max(1e-3, ctx.clock->now_s() - t0);
    emit_nav_metric(ctx, opaque_tag, rev, active_trees, 0, zones, 0.15, 1,
                    static_cast<double>(stitch_res.value.stitched_count) / elapsed);
    petit::detail::emit_ok(ctx, "岛屿地图更新完成：key=" + opaque_tag + "，档位=" +
                                    meta.rebuild_tier + "，有效树木 " +
                                    std::to_string(active_trees) + "，保留已摇果树 " +
                                    std::to_string(preserved_shaken_fruits) + " 棵，B=" +
                                    bpp_source_summary(bpp_probe));
    return true;
}

} // namespace petit
