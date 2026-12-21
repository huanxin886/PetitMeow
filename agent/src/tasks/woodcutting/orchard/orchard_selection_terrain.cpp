#include "orchard_internal.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <queue>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/account_uid_reader.hpp"
#include "petit/json_lite.hpp"

namespace petit::nav {

namespace orchard_detail {

bool is_lower_hex(char ch) noexcept {
    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
}

bool parse_int_pair(std::string_view token, int& out_x, int& out_y) noexcept {
    const std::size_t comma = token.find(',');
    if (comma == std::string_view::npos || token.find(',', comma + 1) != std::string_view::npos) {
        return false;
    }
    auto parse_one = [](std::string_view sv, int& out) -> bool {
        if (sv.empty() || sv.size() > 5) return false;
        std::size_t i = 0;
        bool neg = false;
        if (sv[0] == '-') {
            neg = true;
            i = 1;
            if (i >= sv.size()) return false;
        }
        int digits = 0;
        int val = 0;
        for (; i < sv.size(); ++i) {
            const char ch = sv[i];
            if (ch < '0' || ch > '9') return false;
            val = val * 10 + (ch - '0');
            ++digits;
            if (digits > 4) return false;
        }
        out = neg ? -val : val;
        return true;
    };
    return parse_one(token.substr(0, comma), out_x) && parse_one(token.substr(comma + 1), out_y);
}

bool in_atlas_bounds(int x, int y) noexcept {
    return x >= 0 && x < kOrchardAtlasW && y >= 0 && y < kOrchardAtlasH;
}

std::string trim_ascii(std::string_view sv) {
    std::size_t b = 0;
    while (b < sv.size() && std::isspace(static_cast<unsigned char>(sv[b]))) ++b;
    std::size_t e = sv.size();
    while (e > b && std::isspace(static_cast<unsigned char>(sv[e - 1]))) --e;
    return std::string(sv.substr(b, e - b));
}

double median_value(std::vector<double> vals) {
    if (vals.empty()) return 0.0;
    std::sort(vals.begin(), vals.end());
    const std::size_t n = vals.size();
    return (n % 2 == 1) ? vals[n / 2] : 0.5 * (vals[n / 2 - 1] + vals[n / 2]);
}

} // namespace orchard_detail

namespace {

void carve_circle(std::vector<std::uint8_t>& mask, int w, int h, int cx, int cy, int r) {
    const int r2 = r * r;
    const int y0 = std::max(0, cy - r);
    const int y1 = std::min(h - 1, cy + r);
    const int x0 = std::max(0, cx - r);
    const int x1 = std::min(w - 1, cx + r);
    for (int y = y0; y <= y1; ++y) {
        const int dy = y - cy;
        for (int x = x0; x <= x1; ++x) {
            const int dx = x - cx;
            if (dx * dx + dy * dy <= r2) {
                mask[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                     static_cast<std::size_t>(x)] = 0;
            }
        }
    }
}

// 2D 积分图加速二值中值滤波（奇数核 k x k，阈值 thresh = (k*k + 1) / 2）。
std::vector<std::uint8_t> binary_box_threshold(const std::vector<std::uint8_t>& src,
                                               int w,
                                               int h,
                                               int radius,
                                               int min_count) {
    std::vector<int> integ(static_cast<std::size_t>(w + 1) * static_cast<std::size_t>(h + 1), 0);
    const int stride = w + 1;
    for (int y = 0; y < h; ++y) {
        int row_sum = 0;
        for (int x = 0; x < w; ++x) {
            row_sum += src[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                           static_cast<std::size_t>(x)]
                           ? 1
                           : 0;
            integ[static_cast<std::size_t>(y + 1) * static_cast<std::size_t>(stride) +
                  static_cast<std::size_t>(x + 1)] =
                integ[static_cast<std::size_t>(y) * static_cast<std::size_t>(stride) +
                      static_cast<std::size_t>(x + 1)] +
                row_sum;
        }
    }
    std::vector<std::uint8_t> dst(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
    for (int y = 0; y < h; ++y) {
        const int y0 = std::max(0, y - radius);
        const int y1 = std::min(h - 1, y + radius);
        for (int x = 0; x < w; ++x) {
            const int x0 = std::max(0, x - radius);
            const int x1 = std::min(w - 1, x + radius);
            const int s =
                integ[static_cast<std::size_t>(y1 + 1) * static_cast<std::size_t>(stride) +
                      static_cast<std::size_t>(x1 + 1)] -
                integ[static_cast<std::size_t>(y0) * static_cast<std::size_t>(stride) +
                      static_cast<std::size_t>(x1 + 1)] -
                integ[static_cast<std::size_t>(y1 + 1) * static_cast<std::size_t>(stride) +
                      static_cast<std::size_t>(x0)] +
                integ[static_cast<std::size_t>(y0) * static_cast<std::size_t>(stride) +
                      static_cast<std::size_t>(x0)];
            // 边界区域按实际窗口面积比例缩放阈值，避免贴边整片被侵蚀掉。
            const int area = (y1 - y0 + 1) * (x1 - x0 + 1);
            const int full_area = (2 * radius + 1) * (2 * radius + 1);
            const int eff_min = (min_count >= full_area)
                                    ? area
                                    : std::max(1, (min_count * area + full_area / 2) / full_area);
            dst[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                static_cast<std::size_t>(x)] = (s >= eff_min) ? 1 : 0;
        }
    }
    return dst;
}

} // namespace

// ---------------------------------------------------------------------------
// OrchardSelection
// ---------------------------------------------------------------------------

std::optional<OrchardSelection> OrchardSelection::parse(std::string_view code,
                                                        std::string* error_out) {
    auto fail = [&](const char* msg) -> std::optional<OrchardSelection> {
        if (error_out) *error_out = msg;
        return std::nullopt;
    };
    const std::string trimmed = orchard_detail::trim_ascii(code);
    if (trimmed.empty()) return fail("选树码为空");
    if (trimmed.size() > kOrchardMaxCodeLen) return fail("选树码超过 3000 字符上限");

    const std::size_t p1 = trimmed.find('|');
    if (p1 == std::string::npos) return fail("选树码缺少分隔符 |");
    const std::size_t p2 = trimmed.find('|', p1 + 1);
    if (p2 == std::string::npos || trimmed.find('|', p2 + 1) != std::string::npos) {
        return fail("选树码段数不等于 3");
    }

    const std::string_view ver = std::string_view(trimmed).substr(0, p1);
    const std::string_view trees_sv = std::string_view(trimmed).substr(p1 + 1, p2 - p1 - 1);
    const std::string_view blocked_sv = std::string_view(trimmed).substr(p2 + 1);

    if (ver.size() != 12) return fail("版本指纹长度必须为 12 位十六进制");
    for (char ch : ver) {
        if (!orchard_detail::is_lower_hex(ch)) return fail("版本指纹仅允许小写十六进制 [0-9a-f]");
    }
    if (trees_sv.empty()) return fail("选树码至少需要 1 棵树");

    OrchardSelection out;
    out.version = std::string(ver);

    auto parse_list = [&](std::string_view sv,
                          std::size_t max_count,
                          std::vector<OrchardPoint>& dst,
                          const char* label) -> bool {
        if (sv.empty()) return true;
        std::size_t start = 0;
        while (start <= sv.size()) {
            const std::size_t sep = sv.find(';', start);
            const std::string_view tok =
                (sep == std::string_view::npos) ? sv.substr(start) : sv.substr(start, sep - start);
            int x = 0, y = 0;
            if (!orchard_detail::parse_int_pair(tok, x, y)) {
                if (error_out) *error_out = std::string(label) + "坐标格式非法";
                return false;
            }
            if (!orchard_detail::in_atlas_bounds(x, y)) {
                if (error_out) *error_out = std::string(label) + "坐标超出图幅范围";
                return false;
            }
            if (dst.size() >= max_count) {
                if (error_out) *error_out = std::string(label) + "数量超出上限";
                return false;
            }
            dst.push_back({static_cast<double>(x), static_cast<double>(y)});
            if (sep == std::string_view::npos) break;
            start = sep + 1;
        }
        return true;
    };

    if (!parse_list(trees_sv, kOrchardMaxTrees, out.trees, "树木")) return std::nullopt;
    if (!parse_list(blocked_sv, kOrchardMaxBlocked, out.blocked, "禁行点")) return std::nullopt;
    if (out.trees.empty()) return fail("选树码至少需要 1 棵树");

    for (const auto& tp : out.trees) {
        if (tp.y + kOrchardTreeFootDy >= static_cast<double>(kOrchardAtlasH)) {
            return fail("树木根部坐标超出图幅下界");
        }
    }

    for (std::size_t i = 0; i < out.trees.size(); ++i) {
        for (std::size_t j = i + 1; j < out.trees.size(); ++j) {
            if (out.trees[i].dist(out.trees[j]) < kOrchardMinTreeDist) {
                return fail("存在两棵树间距小于 16px 的重复选点");
            }
        }
    }
    return out;
}

std::string OrchardSelection::encode() const {
    std::ostringstream oss;
    oss << version << '|';
    for (std::size_t i = 0; i < trees.size(); ++i) {
        if (i > 0) oss << ';';
        oss << static_cast<int>(std::llround(trees[i].x)) << ','
            << static_cast<int>(std::llround(trees[i].y));
    }
    oss << '|';
    for (std::size_t i = 0; i < blocked.size(); ++i) {
        if (i > 0) oss << ';';
        oss << static_cast<int>(std::llround(blocked[i].x)) << ','
            << static_cast<int>(std::llround(blocked[i].y));
    }
    return oss.str();
}

std::string OrchardSelection::compute_version(const ImageView& atlas_bgr) {
    if (atlas_bgr.empty() || atlas_bgr.channels() < 3) return "000000000000";
    // 对图幅维度与均匀采样像素计算 SHA-256，取前 12 位小写 hex。
    std::string payload;
    payload.reserve(4096);
    payload += std::to_string(atlas_bgr.width());
    payload.push_back('x');
    payload += std::to_string(atlas_bgr.height());
    payload.push_back(':');
    const int step_y = std::max(1, atlas_bgr.height() / 32);
    const int step_x = std::max(1, atlas_bgr.width() / 32);
    for (int y = 0; y < atlas_bgr.height(); y += step_y) {
        const std::uint8_t* row = atlas_bgr.row(y);
        for (int x = 0; x < atlas_bgr.width(); x += step_x) {
            const std::uint8_t* px = row + x * atlas_bgr.channels();
            payload.push_back(static_cast<char>(px[0]));
            payload.push_back(static_cast<char>(px[1]));
            payload.push_back(static_cast<char>(px[2]));
        }
    }
    return AccountUidReader::sha256_hex(payload).substr(0, 12);
}

bool OrchardSelection::save_candidates(const std::filesystem::path& folder,
                                       std::string_view version_hex,
                                       const std::vector<OrchardPoint>& candidate_points) {
    if (version_hex.size() != 12) return false;
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    JsonValue root = JsonValue::object();
    root.set("version", std::string(version_hex));
    JsonValue pts = JsonValue::array();
    for (const auto& p : candidate_points) {
        JsonValue pair = JsonValue::array();
        pair.push_back(static_cast<int>(std::llround(p.x)));
        pair.push_back(static_cast<int>(std::llround(p.y)));
        pts.push_back(std::move(pair));
    }
    root.set("points", std::move(pts));
    const auto target = folder / "candidates.json";
    std::ofstream ofs(target, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;
    ofs << root.dump();
    return ofs.good();
}

std::optional<std::vector<OrchardPoint>> OrchardSelection::load_obstacles(
    const std::filesystem::path& folder,
    std::string* error_out) const {
    auto fail = [&](const char* msg) -> std::optional<std::vector<OrchardPoint>> {
        if (error_out) *error_out = msg;
        return std::nullopt;
    };
    const auto cand_path = folder / "candidates.json";
    std::ifstream ifs(cand_path);
    if (!ifs.is_open()) {
        return fail("缺少当前地图的候选树位文件，请重新扫描");
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    const auto parsed = parse_json(oss.str());
    if (!parsed.ok() || !parsed.value.is_object()) {
        return fail("候选树位文件损坏，请重新扫描");
    }
    const auto* ver_f = parsed.value.find("version");
    if (!ver_f || !ver_f->is_string() || ver_f->as_string() != version) {
        return fail("候选树位版本与当前地图不匹配，请重新扫描");
    }
    const auto* pts_f = parsed.value.find("points");
    if (!pts_f || !pts_f->is_array()) {
        return fail("候选树位格式非法，请重新扫描");
    }

    auto same_foot_cell = [](const OrchardPoint& a, const OrchardPoint& b) -> bool {
        const auto fa = a.tree_foot();
        const auto fb = b.tree_foot();
        const int ax = static_cast<int>(std::llround(fa.x / static_cast<double>(kOrchardStep)));
        const int ay = static_cast<int>(std::llround(fa.y / static_cast<double>(kOrchardStep)));
        const int bx = static_cast<int>(std::llround(fb.x / static_cast<double>(kOrchardStep)));
        const int by = static_cast<int>(std::llround(fb.y / static_cast<double>(kOrchardStep)));
        return ax == bx && ay == by;
    };

    std::vector<OrchardPoint> candidates;
    candidates.reserve(pts_f->as_array().size());
    for (const auto& item : pts_f->as_array()) {
        if (!item.is_array() || item.as_array().size() != 2 ||
            !item.as_array()[0].is_number() || !item.as_array()[1].is_number()) {
            return fail("候选树位坐标非法，请重新扫描");
        }
        const int px = item.as_array()[0].as_int(-1);
        const int py = item.as_array()[1].as_int(-1);
        if (!orchard_detail::in_atlas_bounds(px, py)) {
            return fail("候选树位坐标超出图幅范围，请重新扫描");
        }
        candidates.push_back({static_cast<double>(px), static_cast<double>(py)});
    }

    // 校验手动补标树位不会跨格紧贴候选导致无法区分两棵树（PR #1128）。
    for (const auto& sel_p : trees) {
        for (const auto& cand_p : candidates) {
            if (same_foot_cell(sel_p, cand_p)) continue;
            if (sel_p.dist(cand_p) < kOrchardMinTreeDist) {
                return fail("手动补标树位与候选树干过近且跨格，请复核选树位置");
            }
        }
    }

    std::vector<OrchardPoint> obstacles;
    for (const auto& cand_p : candidates) {
        bool is_selected = false;
        for (const auto& sel_p : trees) {
            if (same_foot_cell(sel_p, cand_p)) {
                is_selected = true;
                break;
            }
        }
        if (!is_selected) {
            obstacles.push_back(cand_p);
        }
    }
    return obstacles;
}

// ---------------------------------------------------------------------------
// OrchardTerrain
// ---------------------------------------------------------------------------

bool OrchardTerrain::build_from_atlas(const ImageView& atlas_bgr,
                                      const OrchardSelection& selection,
                                      std::string* error_out,
                                      const std::vector<OrchardPoint>& unselected_obstacles) {
    auto fail = [&](const char* msg) -> bool {
        if (error_out) *error_out = msg;
        return false;
    };
    if (atlas_bgr.empty() || atlas_bgr.channels() < 3) {
        return fail("林区拼接图幅为空");
    }
    const int w = atlas_bgr.width();
    const int h = atlas_bgr.height();
    const std::size_t n_px = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);

    std::vector<std::uint8_t> vis_full(n_px, 0);
    std::vector<std::uint8_t> not_water_raw(n_px, 0);
    std::vector<std::uint8_t> bright_raw(n_px, 0);

    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = atlas_bgr.row(y);
        const std::size_t row_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const std::uint8_t* px = row + x * atlas_bgr.channels();
            const int b = px[0];
            const int g = px[1];
            const int r = px[2];
            vis_full[row_off + static_cast<std::size_t>(x)] =
                (g > 0 && b < g + 26 && b < r + 80) ? 1 : 0;
            not_water_raw[row_off + static_cast<std::size_t>(x)] = (b < g + 18) ? 1 : 0;
            bright_raw[row_off + static_cast<std::size_t>(x)] = (g > 18) ? 1 : 0;
        }
    }

    // 3x3 median on not_water (>=5 of 9), 5x5 erode (=25 of 25), 5x5 median on bright (>=13 of 25)
    auto not_water_med = binary_box_threshold(not_water_raw, w, h, 1, 5);
    auto not_water_eroded = binary_box_threshold(not_water_med, w, h, 2, 25);
    auto bright_med = binary_box_threshold(bright_raw, w, h, 2, 13);

    step = kOrchardStep;
    grid_w = (w + step - 1) / step;
    grid_h = (h + step - 1) / step;
    const std::size_t n_cells = static_cast<std::size_t>(grid_w) * static_cast<std::size_t>(grid_h);
    floor_mask.assign(n_cells, 0);
    visible_mask.assign(n_cells, 0);
    isolated_tint_mask.assign(n_cells, 0);

    for (int gy = 0; gy < grid_h; ++gy) {
        const int py = std::min(h - 1, gy * step);
        for (int gx = 0; gx < grid_w; ++gx) {
            const int px = std::min(w - 1, gx * step);
            const std::size_t pidx =
                static_cast<std::size_t>(py) * static_cast<std::size_t>(w) +
                static_cast<std::size_t>(px);
            const std::size_t cidx = cell_index(gx, gy);
            visible_mask[cidx] = vis_full[pidx];
            const bool walk = (vis_full[pidx] != 0) &&
                              (not_water_eroded[pidx] != 0) &&
                              (bright_med[pidx] != 0);
            floor_mask[cidx] = walk ? 1 : 0;
        }
    }

    // 在 floor_mask 上扣除禁行标注圆（半径 4 格）
    for (const auto& bp : selection.blocked) {
        const auto [bx, by] = to_grid(bp);
        carve_circle(floor_mask, grid_w, grid_h, bx, by, 4);
    }

    // 校验所有选中树木的树根必须位于可走 floor 上
    for (const auto& tp : selection.trees) {
        const auto [fx, fy] = to_grid(tp.tree_foot());
        if (!is_floor(fx, fy)) {
            return fail("存在选中的树木位于不可行走区域或禁行区内");
        }
    }

    // 识别暗影弱蓝单元格（仅用于异常回退至 last_stand）
    for (int gy = 0; gy < grid_h; ++gy) {
        for (int gx = 0; gx < grid_w; ++gx) {
            const std::size_t cidx = cell_index(gx, gy);
            if (floor_mask[cidx] == 0 && visible_mask[cidx] != 0) {
                bool near_floor = false;
                for (int dy = -2; dy <= 2 && !near_floor; ++dy) {
                    for (int dx = -2; dx <= 2; ++dx) {
                        if (is_floor(gx + dx, gy + dy)) {
                            near_floor = true;
                            break;
                        }
                    }
                }
                if (near_floor) {
                    isolated_tint_mask[cidx] = 1;
                }
            }
        }
    }

    // 禁行圆同样禁止暗影弱蓝穿透
    for (const auto& bp : selection.blocked) {
        const auto [bx, by] = to_grid(bp);
        carve_circle(isolated_tint_mask, grid_w, grid_h, bx, by, 4);
    }

    // grid_mask = floor_mask 扣除每棵树（含未选中候选障碍树干，PR #1128）树根圆（半径 1 格）
    grid_mask = floor_mask;
    for (const auto& tp : selection.trees) {
        const auto [fx, fy] = to_grid(tp.tree_foot());
        carve_circle(grid_mask, grid_w, grid_h, fx, fy, 1);
    }
    for (const auto& op : unselected_obstacles) {
        const auto [fx, fy] = to_grid(op.tree_foot());
        carve_circle(grid_mask, grid_w, grid_h, fx, fy, 1);
    }
    return true;
}

std::pair<int, int> OrchardTerrain::to_grid(const OrchardPoint& p) const noexcept {
    const int gx = static_cast<int>(std::llround(p.x / static_cast<double>(step)));
    const int gy = static_cast<int>(std::llround(p.y / static_cast<double>(step)));
    return {gx, gy};
}

OrchardPoint OrchardTerrain::to_world(int gx, int gy) const noexcept {
    return {static_cast<double>(gx * step), static_cast<double>(gy * step)};
}

bool OrchardTerrain::is_floor(int gx, int gy) const noexcept {
    return in_grid(gx, gy) && floor_mask[cell_index(gx, gy)] != 0;
}

bool OrchardTerrain::is_walkable_cell(int gx, int gy, bool allow_isolated) const noexcept {
    if (!in_grid(gx, gy)) return false;
    const std::size_t idx = cell_index(gx, gy);
    if (grid_mask[idx] != 0) return true;
    return allow_isolated && isolated_tint_mask[idx] != 0;
}

bool OrchardTerrain::is_walkable(const OrchardPoint& p, bool allow_isolated) const noexcept {
    const auto [gx, gy] = to_grid(p);
    return is_walkable_cell(gx, gy, allow_isolated);
}

bool OrchardTerrain::clear_segment(const OrchardPoint& a,
                                   const OrchardPoint& b,
                                   bool allow_isolated) const noexcept {
    const double d = a.dist(b);
    const int steps = std::max(1, static_cast<int>(std::ceil(d / std::max(1.0, step * 0.5))));
    for (int i = 0; i <= steps; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(steps);
        const OrchardPoint p{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t};
        if (!is_walkable(p, allow_isolated)) return false;
    }
    return true;
}

bool OrchardTerrain::clear_of_neighbours(const OrchardPoint& p,
                                         const OrchardTree& target,
                                         const std::vector<OrchardTree>& all_trees) noexcept {
    for (const auto& t : all_trees) {
        if (t.index == target.index) continue;
        if (p.dist(t.foot()) <= 14.0) return false;
    }
    return true;
}

bool OrchardTerrain::aligned_to_tree(const OrchardPoint& p,
                                     const OrchardTree& target,
                                     double spacing,
                                     const std::vector<OrchardTree>& all_trees) noexcept {
    const double along = (target.center.x - p.x) * static_cast<double>(target.side);
    const double max_along = std::min(17.0, spacing * 0.46);
    if (along < 2.0 || along > max_along) return false;
    const double cross = std::abs(p.y - target.foot().y);
    const double max_cross = std::min(7.0, 3.0 + 0.32 * along);
    if (cross > max_cross) return false;

    const double dist_target = p.dist(target.foot());
    for (const auto& t : all_trees) {
        if (t.index == target.index) continue;
        if (p.dist(t.foot()) <= dist_target + 2.0) return false;
    }
    return true;
}

OrchardStopPlan OrchardTerrain::next_stop(const OrchardPoint& start,
                                          const OrchardTree& target,
                                          const std::vector<OrchardTree>& all_trees,
                                          double spacing,
                                          bool allow_isolated) const {
    OrchardStopPlan plan;
    if (grid_w <= 0 || grid_h <= 0) return plan;

    auto [sx, sy] = to_grid(start);
    sx = std::clamp(sx, 0, grid_w - 1);
    sy = std::clamp(sy, 0, grid_h - 1);
    if (!is_walkable_cell(sx, sy, allow_isolated)) {
        // 起点若落在树根禁区边缘，搜索半径 2 格内最近可走格起步
        double best_d = 1e9;
        int best_x = -1, best_y = -1;
        for (int dy = -2; dy <= 2; ++dy) {
            for (int dx = -2; dx <= 2; ++dx) {
                const int nx = sx + dx;
                const int ny = sy + dy;
                if (is_walkable_cell(nx, ny, allow_isolated)) {
                    const double d = std::hypot(static_cast<double>(dx), static_cast<double>(dy));
                    if (d < best_d) {
                        best_d = d;
                        best_x = nx;
                        best_y = ny;
                    }
                }
            }
        }
        if (best_x < 0) return plan;
        sx = best_x;
        sy = best_y;
    }

    const std::size_t n_cells = static_cast<std::size_t>(grid_w) * static_cast<std::size_t>(grid_h);
    constexpr double kInf = std::numeric_limits<double>::infinity();
    std::vector<double> dist(n_cells, kInf);
    std::vector<int> parent(n_cells, -1);

    struct Node {
        double d;
        int idx;
        bool operator>(const Node& o) const noexcept { return d > o.d; }
    };
    std::priority_queue<Node, std::vector<Node>, std::greater<Node>> pq;
    const int start_idx = static_cast<int>(cell_index(sx, sy));
    dist[static_cast<std::size_t>(start_idx)] = 0.0;
    pq.push({0.0, start_idx});

    int goal_idx = -1;
    double best_fallback_score = kInf;
    int fallback_idx = -1;
    const OrchardPoint ideal_stand = target.stand(spacing);

    static constexpr int kDx[8] = {1, -1, 0, 0, 1, 1, -1, -1};
    static constexpr int kDy[8] = {0, 0, 1, -1, 1, -1, 1, -1};

    while (!pq.empty()) {
        const auto cur = pq.top();
        pq.pop();
        if (cur.d > dist[static_cast<std::size_t>(cur.idx)]) continue;

        const int cx = cur.idx % grid_w;
        const int cy = cur.idx / grid_w;
        const OrchardPoint wp = to_world(cx, cy);

        if (aligned_to_tree(wp, target, spacing, all_trees) &&
            clear_of_neighbours(wp, target, all_trees)) {
            goal_idx = cur.idx;
            break;
        }
        const double stand_d = wp.dist(ideal_stand);
        const bool same_side = (target.center.x - wp.x) * static_cast<double>(target.side) >= 0.0;
        if (stand_d <= 24.0 && same_side && clear_of_neighbours(wp, target, all_trees)) {
            const double score = stand_d + 0.15 * cur.d;
            if (score < best_fallback_score) {
                best_fallback_score = score;
                fallback_idx = cur.idx;
            }
        }

        for (int dir = 0; dir < 8; ++dir) {
            const int nx = cx + kDx[dir];
            const int ny = cy + kDy[dir];
            if (!is_walkable_cell(nx, ny, allow_isolated)) continue;
            // 禁止对角切角：斜向步必须两侧正交格均可走
            if (kDx[dir] != 0 && kDy[dir] != 0) {
                if (!is_walkable_cell(cx + kDx[dir], cy, allow_isolated) ||
                    !is_walkable_cell(cx, cy + kDy[dir], allow_isolated)) {
                    continue;
                }
            }
            const double step_cost =
                (kDx[dir] != 0 && kDy[dir] != 0) ? orchard_detail::kDiagCost : 1.0;
            const double nd = cur.d + step_cost;
            const int nidx = static_cast<int>(cell_index(nx, ny));
            if (nd < dist[static_cast<std::size_t>(nidx)]) {
                dist[static_cast<std::size_t>(nidx)] = nd;
                parent[static_cast<std::size_t>(nidx)] = cur.idx;
                pq.push({nd, nidx});
            }
        }
    }

    const int chosen = (goal_idx >= 0) ? goal_idx : fallback_idx;
    if (chosen < 0) return plan;

    plan.reachable = true;
    plan.cost = dist[static_cast<std::size_t>(chosen)];
    plan.goal = to_world(chosen % grid_w, chosen / grid_w);
    std::vector<OrchardPoint> rev;
    for (int cur = chosen; cur >= 0; cur = parent[static_cast<std::size_t>(cur)]) {
        rev.push_back(to_world(cur % grid_w, cur / grid_w));
        if (cur == start_idx) break;
    }
    std::reverse(rev.begin(), rev.end());
    plan.path = std::move(rev);
    return plan;
}

} // namespace petit::nav
