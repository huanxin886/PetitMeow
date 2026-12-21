#include "petit/nav/task_nav_actions.hpp"
#include "woodcut_hold.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <iomanip>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "petit/json_lite.hpp"
#include "petit/nav/bpp_map_rebuild.hpp"
#include "petit/nav/flat_grid_stitch.hpp"
#include "petit/nav/homography_stitch.hpp"
#include "petit/nav/island_cache.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/nav/pose_estimator.hpp"
#include "petit/nav/route_planner.hpp"
#include "petit/nav/spherical_stitch.hpp"
#include "petit/nav/voxel_detector.hpp"
#include "petit/nav/woodcut_orchard.hpp"
#include "petit/png_loader.hpp"
#include "petit/resource_resolver.hpp"
#include "../chop_viewgen_ai.hpp"
#include "../task_internal.hpp"

namespace petit {

namespace nav {

namespace detail {

// 与 map_sweep_calib.cpp 保持完全一致的内部契约（模块化拆分避免单文件膨胀）。
struct SweepCaptureResult {
    std::vector<StitchTileInput> tiles;
    Image center_frame;
    int eff_rows = 1;
    int eff_cols = 1;
    int expanded_tiles = 0;
    std::string south_stop_reason = "fixed_grid";
    OuterBorderLandRatios border_ratios{};
    std::optional<std::size_t> player_tile_idx;
    std::optional<PlayerArrowHit> player_tile_hit;
};

Result<SweepCaptureResult> capture_fixed_serpentine_tiles(TaskContext& ctx,
                                                          int cols,
                                                          int rows,
                                                          double overlap_ratio,
                                                          double foot_offset_px,
                                                          std::string& io_self_name);

Result<SweepCaptureResult> capture_adaptive_ocean_tiles(TaskContext& ctx,
                                                        int base_cols,
                                                        int base_rows,
                                                        double overlap_ratio,
                                                        double foot_offset_px,
                                                        std::string& io_self_name);

Result<SweepCaptureResult> capture_flat_grid_serpentine_tiles(TaskContext& ctx,
                                                              int max_cols,
                                                              int max_rows,
                                                              double foot_offset_px,
                                                              std::string& io_self_name);

Result<StitchResult> stitch_island_tiles_with_retry(const std::vector<StitchTileInput>& tiles,
                                                    double overlap_ratio,
                                                    double top_inset_ratio,
                                                    bool use_spherical_unwarp,
                                                    bool* out_used_spherical = nullptr);

Image align_panorama_to_prev_frame(const ImageView& prev_bgr,
                                   const ImageView& new_bgr,
                                   double reg_dx,
                                   double reg_dy);

} // namespace detail

namespace {

// RAII 移动端大地图关闭守卫：退出作用域必点击右上角 X (1212,54)，严禁发送 Android keyevent 4。
struct MapCloseGuard {
    TaskContext* ctx = nullptr;
    bool armed = false;

    explicit MapCloseGuard(TaskContext& c, bool active = true) noexcept : ctx(&c), armed(active) {}
    void close_now() noexcept {
        if (!armed || ctx == nullptr) return;
        armed = false;
        try {
            (void)close_mobile_map(*ctx);
        } catch (...) {
        }
    }
    ~MapCloseGuard() noexcept { close_now(); }
    MapCloseGuard(const MapCloseGuard&) = delete;
    MapCloseGuard& operator=(const MapCloseGuard&) = delete;
};

// 生成无 PII 不透明岛屿日志/METRIC 键，避免日志暴露原始星球名或昵称。
std::string make_opaque_island_tag(std::string_view island_id) {
    std::ostringstream oss;
    oss << "island_" << std::hex << std::setfill('0') << std::setw(16)
        << hash_target_key_fnv1a(island_id);
    return oss.str();
}

std::filesystem::path resolve_optional_voxel_model(const ResourceResolver* resolver) {
    if (resolver == nullptr) return {};
    if (auto p = resolver->resolve_model("detect/nav/voxel_n.onnx"); p.has_value()) return *p;
    if (auto p = resolver->resolve_model("nav/voxel_n.onnx"); p.has_value()) return *p;
    return {};
}

std::string normalize_sweep_mode(std::string_view raw) {
    if (raw == "fixed_grid") return "fixed_grid";
    if (raw == "adaptive_ocean") return "adaptive_ocean";
    return "flat_grid";
}

struct BppTerrainProbe {
    bool requested = false;
    bool available = false;
    bool only_unbaked_templates = false;
    std::string error;
    bpp::CacheFusion fusion;
    std::vector<std::pair<bpp::MapKey, bpp::CacheFusion>> candidates;
    bpp::PanoGridMapping mapping;
};

std::string join_layers(const std::vector<std::string>& layers) {
    if (layers.empty()) return "-";
    std::string out;
    for (std::size_t i = 0; i < layers.size(); ++i) {
        if (i != 0) out += ',';
        out += layers[i];
    }
    return out;
}

std::string bpp_source_summary(const BppTerrainProbe& probe) {
    if (!probe.available) return "-";
    const auto& snap = probe.fusion.snapshot;
    return "UID=" + snap.uid + " navmesh=" + snap.navmesh_path.filename().string() +
           " source=" +
           (snap.source_root.empty() ? snap.root : snap.source_root).string() +
           " missing=" + join_layers(snap.missing_layers);
}

std::string try_ocr_screen_uid(TaskContext& ctx, const ImageView& frame) {
    if (frame.empty() || frame.width() < 320 || frame.height() < 180) return {};
    try {
        auto ocr_cb = make_name_ocr_cb(ctx);
        if (!ocr_cb) return {};
        const int x0 = (frame.width() * 70) / 100;
        const int y0 = (frame.height() * 90) / 100;
        const Rect roi{x0, y0, frame.width() - x0, frame.height() - y0};
        const std::string raw = ocr_cb(frame, roi);
        if (raw.empty()) return {};
        std::string best_digits;
        std::string cur;
        for (const char ch : raw) {
            if (ch >= '0' && ch <= '9') {
                cur.push_back(ch);
            } else {
                if (cur.size() > best_digits.size()) best_digits = cur;
                cur.clear();
            }
        }
        if (cur.size() > best_digits.size()) best_digits = cur;
        if (best_digits.size() >= 6u && best_digits.size() <= 14u) return best_digits;
    } catch (...) {
    }
    return {};
}

void save_scanned_debug_tiles(TaskContext& ctx,
                              const std::filesystem::path& island_dir,
                              const detail::SweepCaptureResult& sweep,
                              std::string_view sweep_mode) {
    try {
        const std::filesystem::path dbg_dir = island_dir / "debug_tiles";
        std::error_code ec;
        std::filesystem::create_directories(dbg_dir, ec);
        if (ec) {
            petit::detail::emit_warn(ctx, "Debug 分段图目录创建失败：" + dbg_dir.string());
            return;
        }
        for (const auto& entry : std::filesystem::directory_iterator(dbg_dir, ec)) {
            if (ec) break;
            if (!entry.is_regular_file(ec)) continue;
            const std::string fn = entry.path().filename().string();
            if (fn.rfind("tile_", 0) == 0 && fn.size() > 4 && fn.substr(fn.size() - 4) == ".png") {
                std::filesystem::remove(entry.path(), ec);
            }
        }
        if (!sweep.center_frame.empty()) {
            (void)save_png_file(dbg_dir / "center_frame.png", sweep.center_frame.view());
        }
        JsonValue manifest = JsonValue::object();
        manifest.set("sweep_mode", std::string(sweep_mode));
        manifest.set("eff_rows", sweep.eff_rows);
        manifest.set("eff_cols", sweep.eff_cols);
        manifest.set("expanded_tiles", sweep.expanded_tiles);
        manifest.set("south_stop_reason", sweep.south_stop_reason);
        manifest.set("tile_count", static_cast<int>(sweep.tiles.size()));
        JsonValue arr = JsonValue::array();
        int saved_cnt = 0;
        for (std::size_t i = 0; i < sweep.tiles.size(); ++i) {
            const auto& t = sweep.tiles[i];
            char fn[64];
            std::snprintf(fn, sizeof(fn), "tile_%03zu_r%02d_c%02d.png", i, t.grid_row, t.grid_col);
            if (!t.bgr.empty() && save_png_file(dbg_dir / fn, t.bgr.view()).ok()) {
                ++saved_cnt;
            }
            JsonValue item = JsonValue::object();
            item.set("index", static_cast<int>(i));
            item.set("row", t.grid_row);
            item.set("col", t.grid_col);
            item.set("width", t.bgr.width());
            item.set("height", t.bgr.height());
            item.set("file", std::string(fn));
            arr.push_back(std::move(item));
        }
        manifest.set("tiles", std::move(arr));
        (void)atomic_write_text(dbg_dir / "tiles_manifest.json", manifest.dump());
        petit::detail::emit_info(ctx, "Debug 已保存原始扫描分段图 " + std::to_string(saved_cnt) +
                                          " 张至 debug_tiles/");
    } catch (const std::exception& e) {
        petit::detail::emit_warn(ctx, std::string("保存 Debug 分段图异常：") + e.what());
    } catch (...) {
        petit::detail::emit_warn(ctx, "保存 Debug 分段图未知异常");
    }
}

// B 只负责 BTID/NVDB 地形；读取失败/权限拒绝/缺层/MapKey 不匹配一律静默降级，
// 由调用方 emit 一条 warn 后继续走 A（视觉重建）。
BppTerrainProbe probe_bpp_terrain(TaskContext& ctx,
                                  const std::filesystem::path& pi_root,
                                  const std::filesystem::path& game_cache_root,
                                  int scene,
                                  int map_id,
                                  int cell_px,
                                  bool enabled,
                                  std::string_view ocr_uid = {},
                                  std::string_view configured_package = {}) {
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
        char buf[420];
        std::snprintf(buf, sizeof(buf),
                      "BPP 缓存地形就绪（pkg=%s 候选=%d）：UID=%s map=%s poly=%d grid=%dx%d (gx>=%d,gz>=%d) "
                      "beach=%d fishing=%d cliff=%d grass=%d missing=%s",
                      matched_pkg.c_str(),
                      std::max(1, static_cast<int>(probe.candidates.size())),
                      probe.fusion.snapshot.uid.c_str(),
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
                            const ChunkGridRectifyResult* chunk_rect = nullptr) {
    if (!probe.available) return false;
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
                            Image* grid_line_mask = nullptr) {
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
                                            int target_cell_px = 0) {
    if (!probe.available || unrect_pano.empty()) return false;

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

    char mbuf[280];
    std::snprintf(mbuf, sizeof(mbuf),
                  "BPP 16x16 区块晶格逐格锁定完成：map=%s UID=%s score=%.4f IslandIoU=%.3f "
                  "residual=(%d,%d)格 chunks=%dx%d cell_px=%.0f pano=%dx%d",
                  chosen_map.c_str(),
                  probe.fusion.snapshot.uid.c_str(),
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

void append_bpp_sidecar_staged(const BppTerrainProbe& bpp,
                               const IslandMeta& meta,
                               std::vector<StagedIslandFile>& batch,
                               std::vector<std::string>& stale,
                               TaskContext* ctx = nullptr) {
    if (!bpp.available) {
        stale.emplace_back("bpp_terrain.json");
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
}

Result<bool> commit_visual_island_generation(const std::filesystem::path& island_dir,
                                             const ImageView& pano_bgr,
                                             const ImageView& center_thumb,
                                             const IslandMeta& meta,
                                             const GridData& grid,
                                             const std::vector<MapObject>& objects,
                                             const BppTerrainProbe& bpp_probe,
                                             TaskContext* ctx = nullptr) {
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
        auto thumb_bytes = encode_png_bytes(center_thumb);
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
    append_bpp_sidecar_staged(bpp_probe, meta, batch, stale, ctx);

    auto committed = commit_island_generation(
        island_dir, meta.island_id, meta.rebuild_tier, /*terrain_only=*/false, batch, stale);
    if (!committed.ok()) return Result<bool>::failure(committed.error);
    return Result<bool>::success(true);
}

bool has_nonempty_user_edits(const UserMapOverrides& ov) noexcept {
    return !ov.include_zones.empty() || !ov.exclude_zones.empty() ||
           !ov.excluded_ids.empty() || !ov.force_included_ids.empty() ||
           !ov.custom_nodes.empty() || !ov.type_overrides.empty() ||
           !ov.cell_overrides.empty();
}

// 评估重扫后新旧坐标框是否兼容既有 tile 级 user_overrides：
// 1) 同 BPP 网格及 navmesh 共享世界格坐标系，tile 坐标天然一致；
// 2) 非 BPP 或通用路径下允许重扫带来的小幅像素/原点微漂（替代 1e-6 严苛阈值）。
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
                                  UserMapOverrides* out_loaded = nullptr,
                                  bool* out_file_corrupt = nullptr) {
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

} // namespace

std::string normalize_android_package_name(std::string_view raw_package) {
    auto trim = [](std::string_view sv) -> std::string_view {
        std::size_t b = 0;
        while (b < sv.size() && std::isspace(static_cast<unsigned char>(sv[b])) != 0) ++b;
        std::size_t e = sv.size();
        while (e > b && std::isspace(static_cast<unsigned char>(sv[e - 1])) != 0) --e;
        return sv.substr(b, e - b);
    };
    std::string_view sv = trim(raw_package);
    if (const std::size_t slash = sv.find('/'); slash != std::string_view::npos) {
        sv = trim(sv.substr(0, slash));
    }
    return std::string(sv);
}

namespace {

int score_package_cache_presence(const std::string& pkg,
                                 const std::filesystem::path& game_cache_root,
                                 const std::vector<std::filesystem::path>& probe_storage_roots) {
    namespace fs = std::filesystem;
    std::error_code ec;
    int best = 0;
    auto check_files_dir = [&](const fs::path& files_dir) {
        if (files_dir.empty()) return;
        if (fs::is_directory(files_dir / "Navmesh", ec) ||
            fs::is_directory(files_dir / "BlockTerrainInfo", ec)) {
            best = std::max(best, 2);
            return;
        }
        if (fs::is_directory(files_dir, ec)) {
            best = std::max(best, 1);
        }
    };
    auto check_prefs_xml = [&](const fs::path& xml_path) {
        if (!xml_path.empty() && fs::is_regular_file(xml_path, ec)) {
            best = std::max(best, 1);
        }
    };

    if (!game_cache_root.empty()) {
        const std::string raw = game_cache_root.generic_string();
        if (raw.find("/" + pkg + "/") != std::string::npos ||
            (raw.size() >= pkg.size() && raw.compare(raw.size() - pkg.size(), pkg.size(), pkg) == 0)) {
            best = std::max(best, 2);
        }
    }

    if (!probe_storage_roots.empty()) {
        for (const auto& root : probe_storage_roots) {
            if (root.empty()) continue;
            check_files_dir(root / "Android" / "data" / pkg / "files");
            check_files_dir(root / "data" / "data" / pkg / "files");
            check_files_dir(root / "data" / "user" / "0" / pkg / "files");
            check_prefs_xml(root / "data" / "data" / pkg / "shared_prefs" / "mihoyo_sdk_preference.xml");
            check_prefs_xml(root / "data" / "user" / "0" / pkg / "shared_prefs" / "mihoyo_sdk_preference.xml");
        }
    } else {
        check_files_dir(fs::path("/storage/emulated/0/Android/data/" + pkg + "/files"));
        check_files_dir(fs::path("/sdcard/Android/data/" + pkg + "/files"));
        check_files_dir(fs::path("/data/media/0/Android/data/" + pkg + "/files"));
        check_files_dir(fs::path("/data/data/" + pkg + "/files"));
        check_files_dir(fs::path("/data/user/0/" + pkg + "/files"));
        check_files_dir(fs::path("/data/user_de/0/" + pkg + "/files"));
        check_prefs_xml(fs::path("/data/data/" + pkg + "/shared_prefs/mihoyo_sdk_preference.xml"));
        check_prefs_xml(fs::path("/data/user/0/" + pkg + "/shared_prefs/mihoyo_sdk_preference.xml"));
    }
    return best;
}

} // namespace

std::vector<std::string> build_bpp_candidate_packages(
    std::string_view configured_package,
    const std::filesystem::path& game_cache_root,
    const std::vector<std::filesystem::path>& probe_storage_roots) {
    const std::string normalized = normalize_android_package_name(configured_package);
    if (!normalized.empty()) {
        return {normalized};
    }

    static constexpr std::array<std::string_view, 3> kDefaultOrder = {
        kOfficialGamePackage,
        kBilibiliGamePackage,
        kGlobalGamePackage,
    };
    std::vector<std::pair<int, std::string>> scored;
    scored.reserve(kDefaultOrder.size());
    for (const std::string_view pkg_sv : kDefaultOrder) {
        std::string pkg(pkg_sv);
        const int score = score_package_cache_presence(pkg, game_cache_root, probe_storage_roots);
        scored.emplace_back(score, std::move(pkg));
    }
    std::stable_sort(scored.begin(), scored.end(), [](const auto& a, const auto& b) {
        return a.first > b.first;
    });
    std::vector<std::string> out;
    out.reserve(scored.size());
    for (auto& [score, pkg] : scored) {
        (void)score;
        out.push_back(std::move(pkg));
    }
    return out;
}

std::string resolve_bpp_target_package(
    std::string_view configured_package,
    const std::filesystem::path& game_cache_root,
    const std::vector<std::filesystem::path>& probe_storage_roots) {
    const auto candidates = build_bpp_candidate_packages(configured_package, game_cache_root, probe_storage_roots);
    return candidates.empty() ? std::string(kOfficialGamePackage) : candidates.front();
}

IslandMapInitConfig IslandMapInitConfig::from_json(std::string_view json_text) {
    IslandMapInitConfig c{};
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return c;
    const auto& o = parsed.value;
    if (const auto* f = o.find("pi_root"); f && f->is_string()) c.pi_root = f->as_string();
    if (const auto* f = o.find("grid_cols")) c.grid_cols = std::clamp(f->as_int(c.grid_cols), 1, 10);
    if (const auto* f = o.find("grid_rows")) c.grid_rows = std::clamp(f->as_int(c.grid_rows), 1, 12);
    if (const auto* f = o.find("overlap_ratio")) {
        c.overlap_ratio = std::clamp(f->as_double(c.overlap_ratio), 0.35, 0.80);
    }
    if (const auto* f = o.find("top_inset_ratio")) {
        c.top_inset_ratio = std::clamp(f->as_double(c.top_inset_ratio), 0.0, 0.25);
    }
    if (const auto* f = o.find("tile_size_px")) {
        c.tile_size_px = std::clamp(f->as_double(c.tile_size_px), 8.0, 256.0);
    }
    if (const auto* f = o.find("preserve_overrides")) c.preserve_overrides = f->as_bool(c.preserve_overrides);
    if (const auto* f = o.find("run_auto_calibration")) {
        c.run_auto_calibration = f->as_bool(c.run_auto_calibration);
    }
    if (const auto* f = o.find("assume_min_zoom")) c.assume_min_zoom = f->as_bool(c.assume_min_zoom);
    if (const auto* f = o.find("manual_zoom_grace_s")) {
        c.manual_zoom_grace_s = std::clamp(f->as_double(c.manual_zoom_grace_s), 0.0, 30.0);
    }
    if (const auto* f = o.find("fallback_island_name"); f && f->is_string() && !f->as_string().empty()) {
        c.fallback_island_name = f->as_string();
    }
    if (const auto* f = o.find("sweep_mode"); f && f->is_string()) {
        c.sweep_mode = normalize_sweep_mode(f->as_string());
    }
    if (const auto* f = o.find("use_spherical_unwarp")) {
        c.use_spherical_unwarp = f->as_bool(c.use_spherical_unwarp);
    }
    if (const auto* f = o.find("use_game_cache_terrain")) {
        c.use_game_cache_terrain = f->as_bool(c.use_game_cache_terrain);
    }
    // terrain_source 优先于 use_game_cache_terrain：界面只暴露一个档位选择，
    // 避免「勾了开关但选的还是 A」这类矛盾配置；未知档位自动无视保持默认。
    if (const auto* f = o.find("terrain_source"); f && f->is_string()) {
        const std::string& src = f->as_string();
        if (src == "a_only") {
            c.terrain_source = src;
            c.use_game_cache_terrain = false;
        } else if (src == "a_plus_b" || src == "b_only") {
            c.terrain_source = src;
            c.use_game_cache_terrain = true;
        }
    }
    if (const auto* f = o.find("game_cache_root"); f && f->is_string()) {
        c.game_cache_root = f->as_string();
    }
    if (const auto* f = o.find("game_cache_scene")) {
        c.game_cache_scene = f->as_int(c.game_cache_scene);
    }
    if (const auto* f = o.find("game_cache_map_id")) {
        c.game_cache_map_id = f->as_int(c.game_cache_map_id);
    }
    if (const auto* f = o.find("game_cache_cell_px")) {
        c.game_cache_cell_px = std::clamp(f->as_int(c.game_cache_cell_px), 8, 128);
    }
    if (const auto* f = o.find("save_debug_tiles")) {
        c.save_debug_tiles = f->as_bool(c.save_debug_tiles);
    }
    if (const auto* f = o.find("package"); f && f->is_string()) {
        c.package = normalize_android_package_name(f->as_string());
    }
    return c;
}

IslandMapUpdateConfig IslandMapUpdateConfig::from_json(std::string_view json_text) {
    IslandMapUpdateConfig c{};
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return c;
    const auto& o = parsed.value;
    if (const auto* f = o.find("pi_root"); f && f->is_string()) c.pi_root = f->as_string();
    if (const auto* f = o.find("island_id"); f && f->is_string()) c.island_id = f->as_string();
    if (const auto* f = o.find("grid_cols")) c.grid_cols = std::clamp(f->as_int(c.grid_cols), 1, 10);
    if (const auto* f = o.find("grid_rows")) c.grid_rows = std::clamp(f->as_int(c.grid_rows), 1, 12);
    if (const auto* f = o.find("overlap_ratio")) {
        c.overlap_ratio = std::clamp(f->as_double(c.overlap_ratio), 0.35, 0.80);
    }
    if (const auto* f = o.find("top_inset_ratio")) {
        c.top_inset_ratio = std::clamp(f->as_double(c.top_inset_ratio), 0.0, 0.25);
    }
    if (const auto* f = o.find("tile_size_px")) {
        c.tile_size_px = std::clamp(f->as_double(c.tile_size_px), 8.0, 256.0);
    }
    if (const auto* f = o.find("fruit_match_radius_tiles")) {
        c.fruit_match_radius_tiles = std::clamp(f->as_double(c.fruit_match_radius_tiles), 0.1, 2.0);
    }
    if (const auto* f = o.find("assume_min_zoom")) c.assume_min_zoom = f->as_bool(c.assume_min_zoom);
    if (const auto* f = o.find("manual_zoom_grace_s")) {
        c.manual_zoom_grace_s = std::clamp(f->as_double(c.manual_zoom_grace_s), 0.0, 30.0);
    }
    if (const auto* f = o.find("sweep_mode"); f && f->is_string()) {
        c.sweep_mode = normalize_sweep_mode(f->as_string());
    }
    if (const auto* f = o.find("use_spherical_unwarp")) {
        c.use_spherical_unwarp = f->as_bool(c.use_spherical_unwarp);
    }
    if (const auto* f = o.find("use_game_cache_terrain")) {
        c.use_game_cache_terrain = f->as_bool(c.use_game_cache_terrain);
    }
    if (const auto* f = o.find("terrain_source"); f && f->is_string()) {
        const std::string& src = f->as_string();
        if (src == "a_only") {
            c.terrain_source = src;
            c.use_game_cache_terrain = false;
        } else if (src == "a_plus_b" || src == "b_only") {
            c.terrain_source = src;
            c.use_game_cache_terrain = true;
        }
    }
    if (const auto* f = o.find("game_cache_root"); f && f->is_string()) {
        c.game_cache_root = f->as_string();
    }
    if (const auto* f = o.find("game_cache_scene")) {
        c.game_cache_scene = f->as_int(c.game_cache_scene);
    }
    if (const auto* f = o.find("game_cache_map_id")) {
        c.game_cache_map_id = f->as_int(c.game_cache_map_id);
    }
    if (const auto* f = o.find("game_cache_cell_px")) {
        c.game_cache_cell_px = std::clamp(f->as_int(c.game_cache_cell_px), 8, 128);
    }
    if (const auto* f = o.find("save_debug_tiles")) {
        c.save_debug_tiles = f->as_bool(c.save_debug_tiles);
    }
    if (const auto* f = o.find("package"); f && f->is_string()) {
        c.package = normalize_android_package_name(f->as_string());
    }
    return c;
}

AutoWoodcuttingConfig AutoWoodcuttingConfig::from_json(std::string_view json_text) {
    AutoWoodcuttingConfig c{};
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) {
        c.valid = false;
        return c;
    }
    const auto& o = parsed.value;
    if (const auto* f = o.find("pi_root"); f && f->is_string()) c.pi_root = f->as_string();
    if (const auto* f = o.find("island_id"); f && f->is_string()) c.island_id = f->as_string();
    if (const auto* f = o.find("species_mode")) c.species_mode = f->as_string_or("");
    if (const auto* f = o.find("route_style")) {
        if (!f->is_string()) {
            c.valid = false;
        } else {
            std::string rs = f->as_string();
            std::transform(rs.begin(), rs.end(), rs.begin(), [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });
            if (rs == "white_line" || rs == "low_angle_backward" || rs == "orchard_select") {
                c.route_style = std::move(rs);
            } else {
                c.valid = false;
            }
        }
    }
    if (const auto* f = o.find("orchard_code")) {
        if (!f->is_string()) {
            c.valid = false;
        } else {
            c.orchard_code = f->as_string();
            const bool has_non_ws = std::any_of(
                c.orchard_code.begin(), c.orchard_code.end(), [](unsigned char ch) {
                    return !std::isspace(ch);
                });
            if (has_non_ws && !nav::OrchardSelection::parse(c.orchard_code).has_value()) {
                c.valid = false;
            }
        }
    }
    if (const auto* f = o.find("orchard_heading")) {
        if (!f->is_string()) {
            c.valid = false;
        } else {
            std::string oh = f->as_string();
            std::transform(oh.begin(), oh.end(), oh.begin(), [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });
            if (oh == "north" || oh == "south") {
                c.orchard_heading = std::move(oh);
            } else {
                c.valid = false;
            }
        }
    }
    if (const auto* f = o.find("orchard_fast")) {
        if (f->is_bool()) {
            c.orchard_fast = f->as_bool();
        } else {
            c.valid = false;
        }
    }
    if (const auto* f = o.find("line_walk")) {
        if (!f->is_string()) {
            c.valid = false;
        } else {
            std::string lw = f->as_string();
            std::transform(lw.begin(), lw.end(), lw.begin(), [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });
            if (lw == "forward" || lw == "side") {
                c.line_walk = std::move(lw);
            } else {
                c.valid = false;
            }
        }
    }
    if (const auto* f = o.find("tree_side")) {
        if (!f->is_string()) {
            c.valid = false;
        } else {
            std::string ts = f->as_string();
            std::transform(ts.begin(), ts.end(), ts.begin(), [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });
            if (ts == "left" || ts == "right") {
                c.tree_side = std::move(ts);
            } else if (!(ts.empty() && c.line_walk != "side")) {
                c.valid = false;
            }
        }
    }
    if (const auto* f = o.find("low_angle_pitch_u")) {
        std::optional<double> parsed_u;
        if (f->is_number()) {
            parsed_u = normalize_low_angle_pitch_u(f->as_double(-1.0));
        } else if (f->is_string()) {
            parsed_u = parse_low_angle_pitch_u(f->as_string());
        }
        if (parsed_u.has_value()) {
            c.low_angle_pitch_u = *parsed_u;
        } else {
            c.valid = false;
        }
    }
    if (const auto* f = o.find("line_detector")) {
        if (!f->is_string()) {
            c.valid = false;
        } else {
            std::string det = f->as_string();
            std::transform(det.begin(), det.end(), det.begin(), [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });
            if (det == "cv" || det == "ai") {
                c.line_detector = std::move(det);
            } else {
                c.valid = false;
            }
        }
    }
    auto parse_hhmm = [](const std::string& s) -> int {
        std::size_t a = 0;
        while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
        std::size_t b = s.size();
        while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
        const std::string t = s.substr(a, b - a);
        const std::size_t colon = t.find(':');
        if (colon == std::string::npos || colon == 0 || colon > 2 || t.size() - colon - 1 != 2) {
            return -1;
        }
        auto all_digits = [](std::string_view sv) {
            for (char ch : sv) {
                if (ch < '0' || ch > '9') return false;
            }
            return !sv.empty();
        };
        const std::string_view hs(t.data(), colon);
        const std::string_view ms(t.data() + colon + 1, 2);
        if (!all_digits(hs) || !all_digits(ms)) return -1;
        const int h = std::stoi(std::string(hs));
        const int m = std::stoi(std::string(ms));
        return (h >= 0 && h < 24 && m >= 0 && m < 60) ? (60 * h + m) : -1;
    };
    const bool sun_hours_applicable = !(c.route_style == "white_line" && c.line_walk == "side");
    if (const auto* f = o.find("sun_hours"); f && sun_hours_applicable) {
        const auto text = f->as_string_or("");
        auto minutes = [&](std::size_t i) -> int {
            auto digit = [&](std::size_t k) {
                return i + k < text.size() && text[i + k] >= '0' && text[i + k] <= '9';
            };
            if (!digit(0) || !digit(1) || i + 2 >= text.size() || text[i + 2] != ':' ||
                !digit(3) || !digit(4)) {
                return -1;
            }
            const int h = 10 * (text[i] - '0') + (text[i + 1] - '0');
            const int m = 10 * (text[i + 3] - '0') + (text[i + 4] - '0');
            return (h < 24 && m < 60) ? (60 * h + m) : -1;
        };
        c.valid = c.valid && text.size() == 11 && text[5] == '-' &&
                  (c.sunrise = minutes(0)) >= 0 && (c.sunset = minutes(6)) >= 0 &&
                  c.sunrise != c.sunset;
    }
    if (const auto* f = o.find("sunrise"); f && f->is_string() && sun_hours_applicable) {
        const int sr = parse_hhmm(f->as_string());
        if (sr >= 0) {
            c.sunrise = sr;
        } else {
            c.valid = false;
        }
    }
    if (const auto* f = o.find("sunset"); f && f->is_string() && sun_hours_applicable) {
        const int ss = parse_hhmm(f->as_string());
        if (ss >= 0) {
            c.sunset = ss;
        } else {
            c.valid = false;
        }
    }
    if (sun_hours_applicable && c.sunrise == c.sunset) {
        c.valid = false;
    }
    if (const auto* f = o.find("max_trees")) c.max_trees = std::clamp(f->as_int(c.max_trees), 0, 500);
    if (const auto* f = o.find("hits_per_tree")) {
        c.hits_per_tree = std::clamp(f->as_int(c.hits_per_tree), 1, 8);
    }
    if (const auto* f = o.find("chop_mode")) {
        if (!f->is_string() || !parse_chop_mode(f->as_string(), c.chop_mode)) {
            c.valid = false;
        }
    }
    if (const auto* f = o.find("hold_chop_seconds")) {
        double sec = -1.0;
        bool parsed_sec = false;
        if (f->is_number()) {
            sec = f->as_double(-1.0);
            parsed_sec = true;
        } else if (f->is_string()) {
            const std::string& raw = f->as_string();
            try {
                std::size_t pos = 0;
                sec = std::stod(raw, &pos);
                while (pos < raw.size() && std::isspace(static_cast<unsigned char>(raw[pos]))) {
                    ++pos;
                }
                parsed_sec = (pos == raw.size());
            } catch (...) {
                parsed_sec = false;
            }
        }
        if (!parsed_sec || !is_valid_hold_chop_seconds(sec)) {
            c.valid = false;
        } else {
            c.hold_chop_seconds = sec;
        }
    }
    if (const auto* f = o.find("auto_pickup")) c.auto_pickup = f->as_bool(c.auto_pickup);
    if (const auto* f = o.find("auto_eat")) c.auto_eat = f->as_bool(c.auto_eat);
    if (const auto* f = o.find("nav_timeout_per_tree_s")) {
        c.nav_timeout_per_tree_s = std::clamp(f->as_double(c.nav_timeout_per_tree_s), 5.0, 180.0);
    }
    if (const auto* f = o.find("max_total_minutes")) {
        c.max_total_minutes = std::clamp(f->as_double(c.max_total_minutes), 0.1, 360.0);
    }
    if (const auto* f = o.find("custom_stop"); f && f->is_bool()) {
        c.custom_stop = f->as_bool();
    }
    auto parse_non_neg_double = [](const JsonValue* v) -> double {
        if (!v) return 0.0;
        if (v->is_number()) return std::max(0.0, v->as_double(0.0));
        if (v->is_string() && !v->as_string().empty()) {
            try { return std::max(0.0, std::stod(v->as_string())); } catch (...) { return 0.0; }
        }
        return 0.0;
    };
    if (const auto* f = o.find("custom_target_trees")) {
        c.custom_target_trees = std::clamp(static_cast<int>(std::lround(parse_non_neg_double(f))), 0, 999);
    }
    if (const auto* f = o.find("custom_max_duration_minutes")) {
        c.custom_max_duration_minutes = std::clamp(parse_non_neg_double(f), 0.0, 1440.0);
    }
    if (const auto* f = o.find("max_steps")) {
        c.max_steps = std::clamp(static_cast<int>(std::lround(parse_non_neg_double(f))), 0, 9999);
    }
    if (const auto* f = o.find("max_steps_without_tree")) {
        c.max_steps_without_tree = std::clamp(
            static_cast<int>(std::lround(parse_non_neg_double(f))),
            AutoWoodcuttingConfig::kMinStepsWithoutTree,
            9999);
    }
    if (const auto* f = o.find("custom_max_steps")) {
        c.custom_max_steps = std::clamp(static_cast<int>(std::lround(parse_non_neg_double(f))), 0, 9999);
    }
    if (const auto* f = o.find("auto_jump"); f && f->is_bool()) {
        c.auto_jump = f->as_bool();
    }
    if (const auto* f = o.find("package"); f && f->is_string()) {
        c.package = normalize_android_package_name(f->as_string());
    }
    return c;
}

} // namespace nav

namespace {

// 判定岛屿目录是否已存在任意视觉建图产物（用于纯 B 档保护，防止覆盖 A / A+B 视觉岛缓存）。
bool has_visual_artifacts(const std::filesystem::path& dir) {
    std::error_code ec;
    for (const char* name : {"pano_rect.png", "objects.json", "center_thumb.png"}) {
        if (std::filesystem::exists(dir / name, ec) || ec) return true;
    }
    return false;
}

} // namespace

bool run_island_map_init(TaskContext& ctx) {
    return run_island_map_init(ctx, nav::IslandMapInitConfig{});
}

bool run_island_map_init(TaskContext& ctx, const nav::IslandMapInitConfig& cfg) {
    using namespace nav;
    if (!ctx.clock) {
        petit::detail::emit_err(ctx, "岛屿地图初始化失败：TaskContext 缺少时钟依赖");
        return false;
    }
    const double t0 = ctx.clock->now_s();
    if (cfg.terrain_source == "b_only") {
        if (ctx.should_stop()) return false;
        const std::filesystem::path pi_root = resolve_pi_root(ctx, cfg.pi_root);
        petit::detail::emit_info(ctx, "开始岛屿地图初始化/重建（档位=B 纯游戏缓存）：直接解析 NVDB + BTID 地形……");
        BppTerrainProbe bpp_probe = probe_bpp_terrain(
            ctx, pi_root, cfg.game_cache_root, cfg.game_cache_scene, cfg.game_cache_map_id,
            cfg.game_cache_cell_px, /*enabled=*/true, /*ocr_uid=*/{}, cfg.package);
        if (!bpp_probe.available) {
            petit::detail::emit_err(ctx, "纯 B 档建图失败：未读到可用的 BPP 游戏缓存地形（" + bpp_probe.error + "）");
            return false;
        }
        if (bpp_probe.only_unbaked_templates || bpp::is_unbaked_template_fusion(bpp_probe.fusion)) {
            petit::detail::emit_err(ctx, "纯 B 档建图失败：仅检测到未烘焙矩形模板缓存，拒绝落盘为正式地形");
            return false;
        }
        const std::string planet_name =
            cfg.fallback_island_name.empty() ? std::string("island") : cfg.fallback_island_name;
        // 纯 B 建图必须落入独立身份目录（绑定 UID + navmesh + 网格尺寸，经哈希派生不暴露明文 UID），
        // 严禁按 UID 复用同账号已有 A/A+B 视觉岛目录，避免破坏既有视觉全景与树木对象。
        const std::string terrain_identity =
            "bpp_b_only_v1|" + bpp_probe.fusion.snapshot.uid + "|" +
            bpp_probe.fusion.snapshot.navmesh_path.filename().string() + "|" +
            std::to_string(bpp_probe.fusion.model.cols) + "x" +
            std::to_string(bpp_probe.fusion.model.rows);
        const std::string synth_hash = dhash64_to_hex(hash_target_key_fnv1a(terrain_identity));
        const std::string island_id = make_island_id(planet_name + "_terrain", synth_hash);
        auto dir_res = island_dir_path(pi_root, island_id);
        if (!dir_res.ok()) {
            petit::detail::emit_err(ctx, dir_res.error);
            return false;
        }
        if (has_visual_artifacts(dir_res.value)) {
            petit::detail::emit_err(
                ctx, "纯 B 建图终态保护拒绝覆盖已有视觉岛屿目录（含 pano_rect/objects），请改用 A+B 或 A 档");
            return false;
        }
        auto saved = bpp::save_terrain_only_island(
            dir_res.value, bpp_probe.fusion, island_id, planet_name, synth_hash, "terrain_source=b_only");
        if (!saved.ok()) {
            petit::detail::emit_err(ctx, "纯 B 档写盘失败：" + saved.error);
            return false;
        }
        const std::string opaque_tag = make_opaque_island_tag(island_id);
        petit::detail::emit_ok(ctx, "岛屿地图初始化完成：key=" + opaque_tag +
                                        "，档位=B（纯游戏缓存 208x144），B=" + bpp_source_summary(bpp_probe));
        return true;
    }
    if (!ctx.frames || !ctx.touch || !ctx.mapper) {
        petit::detail::emit_err(ctx, "岛屿地图初始化失败：TaskContext 缺少核心依赖");
        return false;
    }
    std::string sweep_mode = normalize_sweep_mode(cfg.sweep_mode);
    petit::detail::emit_info(ctx, "开始岛屿地图初始化/重建（模式=" + sweep_mode + "）：打开移动端大地图……");

    if (!open_mobile_map(ctx)) {
        petit::detail::emit_err(ctx, "打开移动端大地图失败或已停止");
        return false;
    }
    MapCloseGuard close_guard(ctx, true);

    bool use_pr54_flat_grid = false;
    if (sweep_mode == "flat_grid" && !(cfg.grid_cols == 1 && cfg.grid_rows == 1)) {
        // PR #54 Tier-A：开启「区域负荷显示」+ 放大至最大档 '+' + 西南角起步逐格扫图；
        // 若当前为无「区域负荷显示」开关的合成单测帧则无感退回 adaptive_ocean 以保持 100% 向后兼容。
        if (set_mobile_region_load_grid(ctx, true)) {
            use_pr54_flat_grid = true;
            petit::detail::emit_info(ctx, "已开启「区域负荷显示」，将地图放大至最大档（+）并从西南角逐格拼接……");
        } else {
            sweep_mode = "adaptive_ocean";
        }
    } else if (sweep_mode == "flat_grid") {
        sweep_mode = "fixed_grid";
    }

    if (use_pr54_flat_grid) {
        if (!ensure_max_map_zoom(ctx)) {
            (void)set_mobile_region_load_grid(ctx, false);
            petit::detail::emit_warn(ctx, "地图最大缩放阶段已中止");
            return false;
        }
    } else {
        if (!ensure_min_map_zoom(ctx, cfg.assume_min_zoom, cfg.manual_zoom_grace_s)) {
            petit::detail::emit_warn(ctx, "地图缩放阶段已中止");
            return false;
        }
    }

    CalibrationData calib{};
    sanitize_calibration(calib);
    auto sweep_res = use_pr54_flat_grid
                         ? nav::detail::capture_flat_grid_serpentine_tiles(
                               ctx, std::max(18, cfg.grid_cols), std::max(20, cfg.grid_rows),
                               calib.arrow_foot_offset_px, calib.self_player_name)
                         : ((sweep_mode == "fixed_grid")
                                ? nav::detail::capture_fixed_serpentine_tiles(
                                      ctx, cfg.grid_cols, cfg.grid_rows, cfg.overlap_ratio,
                                      calib.arrow_foot_offset_px, calib.self_player_name)
                                : nav::detail::capture_adaptive_ocean_tiles(
                                      ctx, cfg.grid_cols, cfg.grid_rows, cfg.overlap_ratio,
                                      calib.arrow_foot_offset_px, calib.self_player_name));
    if (use_pr54_flat_grid && !ctx.should_stop()) {
        (void)set_mobile_region_load_grid(ctx, false);
    }
    if (!sweep_res.ok()) {
        petit::detail::emit_err(ctx, "扫图失败：" + sweep_res.error);
        return false;
    }

    const Image& center_frame = sweep_res.value.center_frame;
    const std::string planet_name = ocr_planet_name(ctx, center_frame.view(), cfg.fallback_island_name);
    const std::string dhash_hex = dhash64_to_hex(compute_dhash64(center_frame.view()));
    const std::string fp_id = make_island_id(planet_name, dhash_hex);
    const std::filesystem::path pi_root = resolve_pi_root(ctx, cfg.pi_root);

    // 优先高通边缘/外观复用同岛既有目录（防换季/改建产生重复岛屿目录并丢失用户框选）。
    std::string island_id = fp_id;
    if (const auto reused = locate_cached_island(pi_root, {}, fp_id, center_frame.view(), 0.78, planet_name);
        reused.has_value()) {
        island_id = reused->first;
    }
    auto dir_res = island_dir_path(pi_root, island_id);
    if (!dir_res.ok()) {
        petit::detail::emit_err(ctx, dir_res.error);
        return false;
    }
    const std::filesystem::path island_dir = dir_res.value;

    const std::string screen_ocr_uid = try_ocr_screen_uid(ctx, center_frame.view());
    if (cfg.save_debug_tiles) {
        save_scanned_debug_tiles(ctx, island_dir, sweep_res.value,
                                 use_pr54_flat_grid ? "flat_grid" : sweep_mode);
    }

    std::optional<PlayerArrowHit> center_arrow;
    {
        const auto loc = locate_player_adaptive(center_frame.view(), make_name_ocr_cb(ctx), make_full_ocr_cb(ctx),
                                                calib.self_player_name, planet_name, calib.arrow_foot_offset_px);
        if (loc.found) {
            if (calib.self_player_name.empty() && !loc.player.matched_name.empty()) {
                calib.self_player_name = loc.player.matched_name;
            }
            center_arrow = loc.player;
            center_arrow->matched_name.clear();
        }
    }

    // 扫图与中心定位完成后立刻关闭地图浮层，再执行离线拼接、对象检测与多速度平地标定。
    close_guard.close_now();

    // B 侧缓存先探测：即使后续 A（拼接/检测）失败，也能降级产出 terrain_only 缓存。
    BppTerrainProbe bpp_probe = probe_bpp_terrain(
        ctx, pi_root, cfg.game_cache_root, cfg.game_cache_scene, cfg.game_cache_map_id,
        cfg.game_cache_cell_px, cfg.use_game_cache_terrain, screen_ocr_uid, cfg.package);

    bool used_spherical = false;
    MapGridProjection grid_projection{};
    ChunkGridRectifyResult chunk_rect{};
    Image unrect_flat_pano;
    Image unrect_flat_valid;
    Result<StitchResult> stitch_res = Result<StitchResult>::failure("未初始化拼接");
    if (use_pr54_flat_grid) {
        FlatGridStitchConfig fcfg{};
        fcfg.apply_safe_crop = true;
        fcfg.rectify_chunk_grid = true;
        fcfg.repair_black_holes = true;
        fcfg.default_tile_size_px = cfg.tile_size_px;
        auto flat_res = stitch_flat_grid_rows(sweep_res.value.tiles, fcfg);
        if (flat_res.ok()) {
            grid_projection = flat_res.value.grid_projection;
            chunk_rect = std::move(flat_res.value.chunk_grid);
            unrect_flat_pano = std::move(flat_res.value.unrectified_pano_bgr);
            unrect_flat_valid = std::move(flat_res.value.unrectified_valid_mask);
            stitch_res = Result<StitchResult>::success(std::move(flat_res.value.stitch));
        } else {
            stitch_res = Result<StitchResult>::failure(flat_res.error);
        }
    } else {
        stitch_res = nav::detail::stitch_island_tiles_with_retry(
            sweep_res.value.tiles, cfg.overlap_ratio, cfg.top_inset_ratio, cfg.use_spherical_unwarp, &used_spherical);
    }
    if (!stitch_res.ok()) {
        petit::detail::emit_err(ctx, "全景拼接失败（已拒绝覆盖旧缓存，档位=" +
                                         std::string(bpp::rebuild_tier_name(
                                             bpp::resolve_rebuild_tier(false, bpp_probe.available))) +
                                         "）：" + stitch_res.error);
        if (write_terrain_only_fallback(ctx, island_dir, island_id, planet_name, dhash_hex,
                                        bpp_probe, "视觉拼接失败: " + stitch_res.error)) {
            return true;
        }
        return false;
    }
    warn_bpp_unavailable(ctx, bpp_probe, bpp::RebuildTier::A);

    IslandMeta meta{};
    meta.island_id = island_id;
    meta.display_name = planet_name;
    meta.center_dhash = dhash_hex;
    meta.tile_size_px = (use_pr54_flat_grid && chunk_rect.grid_detected && chunk_rect.tile_size_px > 2.0)
                            ? chunk_rect.tile_size_px
                            : cfg.tile_size_px;
    meta.origin_px_x = 0.0;
    meta.origin_px_y = 0.0;
    meta.pano_w = stitch_res.value.panorama_bgr.width();
    meta.pano_h = stitch_res.value.panorama_bgr.height();
    meta.use_spherical_unwarp = use_pr54_flat_grid ? false : used_spherical;
    meta.flat_max_zoom = use_pr54_flat_grid;
    meta.grid_projection = grid_projection;
    const bool direct_chunk_aligned =
        use_pr54_flat_grid && bpp_probe.available && !unrect_flat_pano.empty() &&
        try_align_and_rectify_flat_pano_to_bpp(ctx, unrect_flat_pano.view(), unrect_flat_valid.view(),
                                               bpp_probe, meta, stitch_res.value.panorama_bgr, chunk_rect, 16);
    if (!direct_chunk_aligned) {
        if (apply_bpp_pano_mapping(ctx, stitch_res.value.panorama_bgr.view(), bpp_probe, meta,
                                   use_pr54_flat_grid ? &chunk_rect : nullptr)) {
            frame_pano_to_grid_box(stitch_res.value.panorama_bgr, meta, bpp_probe, &chunk_rect.grid_line_mask);
        }
    }
    if (!bpp_probe.available) {
        meta.grid_w = std::max(1, static_cast<int>(std::ceil(meta.pano_w / meta.tile_size_px)));
        meta.grid_h = std::max(1, static_cast<int>(std::ceil(meta.pano_h / meta.tile_size_px)));
    }
    meta.h_rect = default_mobile_map_homography(center_frame.width(), center_frame.height(), cfg.top_inset_ratio);
    meta.updated_at = current_epoch_sec();

    // 将单帧屏幕像素中心玩家位姿统一投影配准到刚建好的全景画布坐标系，再供标定与 minimap_state 使用；
    // 若角色位于南岸/赶海浅滩导致 center_frame 漏检（落在底部栏画外），自动回退使用扫图瓦片中检出的最佳玩家帧。
    if (center_arrow.has_value()) {
        center_arrow = project_map_hit_to_pano_px(
            center_frame.view(), *center_arrow, stitch_res.value.panorama_bgr.view(), meta);
    }
    if (!center_arrow && sweep_res.value.player_tile_idx.has_value() && sweep_res.value.player_tile_hit.has_value() &&
        *sweep_res.value.player_tile_idx < sweep_res.value.tiles.size()) {
        const Image& pframe = sweep_res.value.tiles[*sweep_res.value.player_tile_idx].bgr;
        PlayerArrowHit phit = *sweep_res.value.player_tile_hit;
        phit.matched_name.clear();
        center_arrow = project_map_hit_to_pano_px(
            pframe.view(), phit, stitch_res.value.panorama_bgr.view(), meta);
    }

    ClassicalDetectorConfig det_cfg{};
    if (!chunk_rect.grid_line_mask.empty()) {
        det_cfg.grid_line_exclusion = std::move(chunk_rect.grid_line_mask);
    }
    const auto detector = make_voxel_object_detector(resolve_optional_voxel_model(ctx.resolver), nullptr, std::move(det_cfg));
    auto det_res = detector.detect(stitch_res.value.panorama_bgr.view(), meta);
    if (!det_res.ok()) {
        petit::detail::emit_err(ctx, "体素对象检测失败（档位=" +
                                         std::string(bpp::rebuild_tier_name(
                                             bpp::resolve_rebuild_tier(false, bpp_probe.available))) +
                                         "）：" + det_res.error);
        if (write_terrain_only_fallback(ctx, island_dir, island_id, planet_name, dhash_hex,
                                        bpp_probe, "视觉对象检测失败: " + det_res.error)) {
            return true;
        }
        return false;
    }

    auto objects = std::move(det_res.value.objects);
    const bool bpp_can_carry_visual = bpp_probe.available &&
                                      !bpp_probe.only_unbaked_templates &&
                                      !bpp::is_unbaked_template_fusion(bpp_probe.fusion) &&
                                      meta.pano_w >= 64 && meta.pano_h >= 64;
    if (is_degenerate_island_cache(meta, objects, stitch_res.value.stitched_count) &&
        !bpp_can_carry_visual) {
        const std::string reason = "视觉检测退化（零树木或异常尺寸）";
        petit::detail::emit_err(ctx, "检测到退化单帧残图（零树木或异常尺寸，档位=" +
                                         std::string(bpp::rebuild_tier_name(
                                             bpp::resolve_rebuild_tier(false, bpp_probe.available))) +
                                         "），已拒绝覆盖岛屿缓存");
        if (write_terrain_only_fallback(ctx, island_dir, island_id, planet_name, dhash_hex,
                                        bpp_probe, reason)) {
            return true;
        }
        return false;
    }

    const auto tier = bpp::resolve_rebuild_tier(true, bpp_probe.available);
    fill_bpp_meta(meta, bpp_probe, tier);
    WeightedTraversableGrid wgrid(choose_base_grid(bpp_probe, det_res.value.grid, tier));
    int tree_count = 0;
    int fruit_count = 0;
    for (auto& obj : objects) {
        if (obj.species == "fruit" || obj.species == "plain") {
            ++tree_count;
            if (obj.species == "fruit") ++fruit_count;
            if (const auto spot = select_approach_xy(wgrid, obj); spot.has_value()) {
                obj.approach_x = spot->x;
                obj.approach_y = spot->y;
                obj.face_yaw_deg = spot->face_yaw_deg;
            }
        }
    }

    if (cfg.run_auto_calibration && !ctx.should_stop()) {
        if (!center_arrow.has_value()) {
            // 若全图瓦片均未命中玩家箭头（如站位恰在暗角/底部栏缝隙），主动重探一次大地图（含南向优先翻屏）后再标定。
            Pose2D pred{};
            pred.x = static_cast<double>(meta.grid_w) * 0.5;
            pred.y = static_cast<double>(meta.grid_h) * 0.5;
            const auto reprobe = reprobe_player_on_map(
                ctx, meta, pred, calib, cfg.assume_min_zoom, cfg.manual_zoom_grace_s, nullptr,
                stitch_res.value.panorama_bgr.view());
            if (reprobe.has_value()) {
                center_arrow = reprobe;
            }
        }
        if (center_arrow.has_value()) {
            nav::detail::run_multi_speed_flat_calibration(ctx, wgrid, meta, objects, *center_arrow, calib,
                                                          cfg.assume_min_zoom, cfg.manual_zoom_grace_s,
                                                          stitch_res.value.panorama_bgr.view());
        }
    }
    sanitize_calibration(calib);

    UserMapOverrides ov{};
    ov.schema_version = 1;
    ov.revision = 1;
    ov.island_id = island_id;
    ov.zone_mode = "include_only_if_nonempty";
    if (cfg.preserve_overrides) {
        UserMapOverrides prev_ov{};
        bool prev_ov_corrupt = false;
        const bool old_edits_exist = has_protected_user_overrides(island_dir, &prev_ov, &prev_ov_corrupt);
        if (prev_ov_corrupt) {
            petit::detail::emit_err(
                ctx, "旧 user_overrides.json 损坏或无法核验，已拒绝覆盖旧缓存以防清空用户编辑");
            return false;
        }
        if (old_edits_exist) {
            const auto prev_meta_for_ov = load_island_meta(island_dir / "pano_meta.json");
            if (!prev_meta_for_ov.ok()) {
                petit::detail::emit_err(
                    ctx, "旧 pano_meta.json 缺失或损坏，无法核验既有用户框选坐标系，已拒绝覆盖旧缓存");
                return false;
            }
            if (!are_override_frames_compatible(prev_meta_for_ov.value, meta)) {
                petit::detail::emit_err(
                    ctx, "本次重建网格/坐标系与旧缓存不兼容且存在非空用户框选/排除，已保留原缓存未覆盖");
                return false;
            }
            ov = std::move(prev_ov);
            ov.island_id = island_id;
        } else if (prev_ov.revision > 0) {
            // 空配置岛屿允许跨尺寸/原点自由重建，但延续 revision 不回退。
            ov.revision = prev_ov.revision;
        }
    }

    auto sc = save_calibration(island_dir / "calibration.json", calib);
    auto su = save_user_overrides(island_dir / "user_overrides.json", ov);
    if (!sc.ok() || !su.ok()) {
        petit::detail::emit_err(ctx, "写入岛屿标定/用户配置失败");
        return false;
    }
    auto committed = commit_visual_island_generation(
        island_dir, stitch_res.value.panorama_bgr.view(), center_frame.view(), meta,
        wgrid.data(), objects, bpp_probe, &ctx);
    if (!committed.ok()) {
        petit::detail::emit_err(ctx, "原子提交岛屿缓存代次失败：" + committed.error);
        return false;
    }

    MinimapStateSnapshot snap{};
    snap.island_id = island_id;
    snap.revision = ov.revision;
    snap.targets_total = tree_count;
    snap.targets_done = 0;
    snap.pano_w = meta.pano_w;
    snap.pano_h = meta.pano_h;
    snap.pano_updated_at = meta.updated_at;
    snap.phase = "ready";
    snap.status = "ready";
    snap.updated_at_ms = current_epoch_ms();
    if (center_arrow.has_value()) {
        const Vec2d pt = meta.px_to_tile(center_arrow->foot_px.x, center_arrow->foot_px.y);
        snap.player_x = pt.x;
        snap.player_y = pt.y;
        snap.player_yaw_deg = center_arrow->yaw_deg;
    }
    (void)save_minimap_state(island_dir / "minimap_state.json", snap);

    // 收尾强保障：无论标定是否迁址重开过地图，退出前都确认残留手机菜单已彻底关闭回到 3D 主世界。
    if (!ctx.should_stop()) {
        (void)petit::detail::close_phone_menu(ctx);
    }

    const std::string opaque_tag = make_opaque_island_tag(island_id);
    const double elapsed = std::max(1e-3, ctx.clock->now_s() - t0);
    emit_nav_metric(ctx, opaque_tag, ov.revision, tree_count, 0,
                    static_cast<int>(ov.include_zones.size() + ov.exclude_zones.size()),
                    0.15, 1, static_cast<double>(stitch_res.value.stitched_count) / elapsed);
    petit::detail::emit_ok(ctx, "岛屿地图初始化完成：key=" + opaque_tag +
                                    "，档位=" + meta.rebuild_tier +
                                    "，网格 " + std::to_string(sweep_res.value.eff_rows) + "x" +
                                    std::to_string(sweep_res.value.eff_cols) +
                                    "，尺寸 " + std::to_string(meta.pano_w) + "x" + std::to_string(meta.pano_h) +
                                    "，树木 " + std::to_string(tree_count) + "（果树 " +
                                    std::to_string(fruit_count) + "），平均 NCC=" +
                                    std::to_string(stitch_res.value.mean_pair_ncc) +
                                    "，B=" + bpp_source_summary(bpp_probe));
    return true;
}

bool run_island_map_update(TaskContext& ctx) {
    return run_island_map_update(ctx, nav::IslandMapUpdateConfig{});
}

bool run_island_map_update(TaskContext& ctx, const nav::IslandMapUpdateConfig& cfg) {
    using namespace nav;
    if (!ctx.clock) {
        petit::detail::emit_err(ctx, "岛屿地图更新失败：TaskContext 缺少时钟依赖");
        return false;
    }
    const double t0 = ctx.clock->now_s();
    const std::filesystem::path pi_root = resolve_pi_root(ctx, cfg.pi_root);

    // NAV-14：terrain_source="b_only" 走真实离线纯 B 地形增量更新与原子发布，零开图零触控，
    // 并严守 NAV-03 视觉岛保护红线（绝不覆盖任何已有 A/A+B 视觉地图目录）。
    if (cfg.terrain_source == "b_only") {
        if (ctx.should_stop()) return false;
        petit::detail::emit_info(ctx, "开始岛屿地图增量更新（档位=B 纯游戏缓存）：离线解析 NVDB + BTID 地形……");
        BppTerrainProbe bpp_probe = probe_bpp_terrain(
            ctx, pi_root, cfg.game_cache_root, cfg.game_cache_scene, cfg.game_cache_map_id,
            cfg.game_cache_cell_px, /*enabled=*/true, /*ocr_uid=*/{}, cfg.package);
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
    MapCloseGuard close_guard(ctx, true);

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
    }

    auto prev_meta_res = load_island_meta(island_dir / "pano_meta.json");
    auto prev_objs_res = load_map_objects(island_dir / "objects.json");
    const double tile_px = prev_meta_res.ok() ? prev_meta_res.value.tile_size_px : cfg.tile_size_px;

    BppTerrainProbe bpp_probe = probe_bpp_terrain(
        ctx, pi_root, cfg.game_cache_root, cfg.game_cache_scene, cfg.game_cache_map_id,
        cfg.game_cache_cell_px, cfg.use_game_cache_terrain, upd_ocr_uid, cfg.package);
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
        FlatGridStitchConfig fcfg{};
        fcfg.apply_safe_crop = true;
        fcfg.rectify_chunk_grid = true;
        fcfg.repair_black_holes = true;
        fcfg.default_tile_size_px = tile_px;
        auto flat_res = stitch_flat_grid_rows(sweep_res.value.tiles, fcfg);
        if (flat_res.ok()) {
            upd_chunk_rect = std::move(flat_res.value.chunk_grid);
            // Keep legacy square caches at their original pitch (including
            // 15 px). Rebuilding at a different scale shifts saved regions.
            if (prev_has_bpp_frame && bpp_probe.available && prev_meta_res.value.flat_max_zoom &&
                prev_meta_res.value.origin_px_x == 0 && prev_meta_res.value.origin_px_y == 0 &&
                tile_px >= 4 && tile_px <= 64 && tile_px == std::round(tile_px)) {
                updated_grid.grid_projection = flat_res.value.grid_projection;
                grid_aligned = try_align_and_rectify_flat_pano_to_bpp(
                    ctx, flat_res.value.unrectified_pano_bgr.view(), flat_res.value.unrectified_valid_mask.view(),
                    bpp_probe, updated_grid, flat_res.value.stitch.panorama_bgr, upd_chunk_rect, static_cast<int>(tile_px));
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

std::string nav_probe_detect_json(const ImageView& img, const std::string& mode) {
    using namespace nav;
    JsonValue root = JsonValue::object();
    if (img.empty()) {
        root.set("ok", false);
        root.set("error", "empty image");
        return root.dump();
    }
    root.set("ok", true);
    root.set("mode", mode);
    root.set("width", img.width());
    root.set("height", img.height());

    const bool want_all = (mode.empty() || mode == "all");
    if (want_all || mode == "dhash") {
        root.set("dhash64", dhash64_to_hex(compute_dhash64(img)));
    }
    if (want_all || mode == "arrow") {
        const auto arrows = detect_all_map_player_arrows(img);
        JsonValue arr = JsonValue::array();
        for (const auto& a : arrows) {
            JsonValue item = JsonValue::object();
            item.set("cx", a.centroid_px.x);
            item.set("cy", a.centroid_px.y);
            item.set("foot_x", a.foot_px.x);
            item.set("foot_y", a.foot_px.y);
            item.set("yaw_deg", a.yaw_deg);
            item.set("confidence", a.confidence);
            item.set("area_px", a.area_px);
            arr.push_back(std::move(item));
        }
        root.set("arrows", std::move(arr));
    }
    if (want_all || mode == "objects") {
        IslandMeta meta{};
        meta.tile_size_px = 32.0;
        meta.pano_w = img.width();
        meta.pano_h = img.height();
        std::error_code cwd_ec;
        const auto cwd = std::filesystem::current_path(cwd_ec);
        const auto env_resolver = ResourceResolver::from_environment(
            cwd_ec ? std::filesystem::path(".") : cwd);
        const auto det = make_voxel_object_detector(resolve_optional_voxel_model(&env_resolver));
        const auto r = det.detect(img, meta);
        if (r.ok()) {
            JsonValue oarr = JsonValue::array();
            for (const auto& o : r.value.objects) {
                JsonValue item = JsonValue::object();
                item.set("id", o.id);
                item.set("species", o.species);
                item.set("has_fruit_now", o.has_fruit_now);
                item.set("x", o.x);
                item.set("y", o.y);
                item.set("dot_count", o.dot_count);
                item.set("confidence", o.confidence);
                oarr.push_back(std::move(item));
            }
            root.set("objects", std::move(oarr));
            root.set("grid_w", r.value.grid.width);
            root.set("grid_h", r.value.grid.height);
        } else {
            root.set("ok", false);
            root.set("error", r.error);
        }
    }
    return root.dump();
}

} // namespace petit
