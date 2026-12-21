#include "petit/nav/woodcut_orchard.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <ctime>
#include <fstream>
#include <limits>
#include <numbers>
#include <queue>
#include <sstream>

#include "../task_internal.hpp"
#include "petit/account_uid_reader.hpp"
#include "petit/axe_probe.hpp"
#include "petit/harvest_toast_ocr.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/map_player_locator.hpp"
#include "petit/nav/woodcutting_vision.hpp"
#include "petit/virtual_joystick.hpp"
#include "woodcut_hold.hpp"

namespace petit::nav {
namespace {

constexpr double kPi = std::numbers::pi;
constexpr double kDiagCost = 1.4142135623730951;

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

std::string format_utc8_day_key(std::int64_t epoch_sec) {
    // 每日 04:00 UTC+8 刷新（对齐上游游戏日常刷新口径）。
    constexpr std::int64_t kUtc8Sec = 8 * 3600;
    constexpr std::int64_t kResetOffsetSec = 4 * 3600;
    const std::time_t shifted = static_cast<std::time_t>(epoch_sec + kUtc8Sec - kResetOffsetSec);
    std::tm tm_val{};
#ifdef _WIN32
    gmtime_s(&tm_val, &shifted);
#else
    gmtime_r(&shifted, &tm_val);
#endif
    char buf[16]{};
    std::snprintf(buf,
                  sizeof(buf),
                  "%04d-%02d-%02d",
                  tm_val.tm_year + 1900,
                  tm_val.tm_mon + 1,
                  tm_val.tm_mday);
    return std::string(buf);
}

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

double median_value(std::vector<double> vals) {
    if (vals.empty()) return 0.0;
    std::sort(vals.begin(), vals.end());
    const std::size_t n = vals.size();
    return (n % 2 == 1) ? vals[n / 2] : 0.5 * (vals[n / 2 - 1] + vals[n / 2]);
}

int parse_trailing_quantity(std::string_view text) {
    // 识别 "x2" / "×3" / "+2" / "x 2" 等数量后缀，无后缀返回 1。
    int qty = 1;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(text[i]);
        bool marker = (ch == 'x' || ch == 'X' || ch == '+');
        std::size_t next_i = i + 1;
        if (!marker && i + 1 < text.size() &&
            static_cast<unsigned char>(text[i]) == 0xC3 &&
            static_cast<unsigned char>(text[i + 1]) == 0x97) { // UTF-8 '×'
            marker = true;
            next_i = i + 2;
        }
        if (!marker) continue;
        while (next_i < text.size() && text[next_i] == ' ') ++next_i;
        int val = 0;
        int digits = 0;
        while (next_i < text.size() && text[next_i] >= '0' && text[next_i] <= '9' && digits < 3) {
            val = val * 10 + (text[next_i] - '0');
            ++next_i;
            ++digits;
        }
        if (digits > 0 && val > 0) {
            qty = val;
        }
    }
    return qty;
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
    const std::string trimmed = trim_ascii(code);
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
        if (!is_lower_hex(ch)) return fail("版本指纹仅允许小写十六进制 [0-9a-f]");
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
            if (!parse_int_pair(tok, x, y)) {
                if (error_out) *error_out = std::string(label) + "坐标格式非法";
                return false;
            }
            if (!in_atlas_bounds(x, y)) {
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
        if (!in_atlas_bounds(px, py)) {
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
            const double step_cost = (kDx[dir] != 0 && kDy[dir] != 0) ? kDiagCost : 1.0;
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

// ---------------------------------------------------------------------------
// OrchardMotionHistory
// ---------------------------------------------------------------------------

void OrchardMotionHistory::record(double cmd_dx, double cmd_dy, double meas_dx, double meas_dy) {
    const double cmd_len = std::hypot(cmd_dx, cmd_dy);
    const double meas_len = std::hypot(meas_dx, meas_dy);
    if (cmd_len < 2.0 || meas_len < 1.0) return;
    const double ratio = meas_len / cmd_len;
    if (ratio < 0.25 || ratio > 3.0) return;
    samples_.push_back({cmd_dx, cmd_dy, meas_dx, meas_dy});
    while (samples_.size() > kMaxSamples) {
        samples_.pop_front();
    }
}

double OrchardMotionHistory::yaw_offset_rad() const noexcept {
    if (samples_.empty()) return 0.0;
    double sin_sum = 0.0;
    double cos_sum = 0.0;
    for (const auto& s : samples_) {
        const double cmd_ang = std::atan2(s.cmd_dy, s.cmd_dx);
        const double meas_ang = std::atan2(s.meas_dy, s.meas_dx);
        double diff = meas_ang - cmd_ang;
        while (diff > kPi) diff -= 2.0 * kPi;
        while (diff < -kPi) diff += 2.0 * kPi;
        if (std::abs(diff) > 0.75) continue; // 忽略异常碰撞折返样本
        const double w = std::hypot(s.cmd_dx, s.cmd_dy);
        sin_sum += w * std::sin(diff);
        cos_sum += w * std::cos(diff);
    }
    if (cos_sum <= 1e-6 && std::abs(sin_sum) <= 1e-6) return 0.0;
    return std::clamp(std::atan2(sin_sum, cos_sum), -0.45, 0.45);
}

double OrchardMotionHistory::gain_x() const noexcept {
    std::vector<double> ratios;
    ratios.reserve(samples_.size());
    const double yaw = yaw_offset_rad();
    const double c = std::cos(-yaw);
    const double s = std::sin(-yaw);
    for (const auto& sample : samples_) {
        if (std::abs(sample.cmd_dx) < 3.0 || std::abs(sample.cmd_dx) < std::abs(sample.cmd_dy)) continue;
        const double unrot_x = sample.meas_dx * c - sample.meas_dy * s;
        const double r = unrot_x / sample.cmd_dx;
        if (r > 0.3 && r < 2.5) ratios.push_back(r);
    }
    if (ratios.empty()) return 1.0;
    return std::clamp(median_value(std::move(ratios)), 0.55, 1.65);
}

double OrchardMotionHistory::gain_y() const noexcept {
    std::vector<double> ratios;
    ratios.reserve(samples_.size());
    const double yaw = yaw_offset_rad();
    const double c = std::cos(-yaw);
    const double s = std::sin(-yaw);
    for (const auto& sample : samples_) {
        if (std::abs(sample.cmd_dy) < 3.0 || std::abs(sample.cmd_dy) < std::abs(sample.cmd_dx)) continue;
        const double unrot_y = sample.meas_dx * s + sample.meas_dy * c;
        const double r = unrot_y / sample.cmd_dy;
        if (r > 0.3 && r < 2.5) ratios.push_back(r);
    }
    if (ratios.empty()) return 1.0;
    return std::clamp(median_value(std::move(ratios)), 0.55, 1.65);
}

OrchardPoint OrchardMotionHistory::compensate(double target_dx, double target_dy) const noexcept {
    const double yaw = yaw_offset_rad();
    const double c = std::cos(-yaw);
    const double s = std::sin(-yaw);
    const double rx = target_dx * c - target_dy * s;
    const double ry = target_dx * s + target_dy * c;
    return {rx / gain_x(), ry / gain_y()};
}

// ---------------------------------------------------------------------------
// OrchardRoute
// ---------------------------------------------------------------------------

double OrchardRoute::estimate_spacing(const std::vector<OrchardPoint>& pts) {
    if (pts.size() < 2) return kOrchardDefaultSpacing;
    std::vector<double> nearest;
    nearest.reserve(pts.size());
    for (std::size_t i = 0; i < pts.size(); ++i) {
        double best = 1e9;
        for (std::size_t j = 0; j < pts.size(); ++j) {
            if (i == j) continue;
            best = std::min(best, pts[i].dist(pts[j]));
        }
        if (best >= kOrchardMinTreeDist && best <= 120.0) {
            nearest.push_back(best);
        }
    }
    if (nearest.empty()) return kOrchardDefaultSpacing;
    return std::clamp(median_value(std::move(nearest)), 24.0, 80.0);
}

OrchardRoute OrchardRoute::from_selection(const OrchardSelection& sel,
                                          int heading_dir,
                                          const std::vector<OrchardPoint>& unselected_obstacles) {
    OrchardRoute r;
    r.heading = (heading_dir < 0) ? kOrchardHeadingSouth : kOrchardHeadingNorth;
    r.spacing = estimate_spacing(sel.trees);
    r.trees.reserve(sel.trees.size());
    for (std::size_t i = 0; i < sel.trees.size(); ++i) {
        OrchardTree t;
        t.index = static_cast<int>(i);
        t.center = sel.trees[i];
        t.side = 1;
        r.trees.push_back(t);
    }
    r.obstacle_trees.reserve(unselected_obstacles.size());
    for (std::size_t i = 0; i < unselected_obstacles.size(); ++i) {
        OrchardTree obs;
        obs.index = -1 - static_cast<int>(i);
        obs.center = unselected_obstacles[i];
        obs.side = 1;
        r.obstacle_trees.push_back(obs);
    }
    return r;
}

std::vector<OrchardTree> OrchardRoute::all_trees_with_obstacles() const {
    std::vector<OrchardTree> all = trees;
    all.insert(all.end(), obstacle_trees.begin(), obstacle_trees.end());
    return all;
}

bool OrchardRoute::near_target(const OrchardPoint& pos, const OrchardTree& target) const noexcept {
    const auto all = all_trees_with_obstacles();
    return pos.dist(target.stand(spacing)) <= 8.0 &&
           OrchardTerrain::aligned_to_tree(pos, target, spacing, all);
}

bool OrchardRoute::correctable(const OrchardPoint& pos,
                               const OrchardTree& target,
                               const OrchardTerrain& terrain) const noexcept {
    const OrchardPoint stand = target.stand(spacing);
    return pos.dist(stand) <= 32.0 && terrain.clear_segment(pos, stand, false);
}

bool OrchardRoute::correctable_landing(const OrchardPoint& start,
                                       const OrchardPoint& goal,
                                       const OrchardPoint& landed,
                                       const OrchardTerrain& terrain) const noexcept {
    if (!terrain.clear_segment(start, landed, false) ||
        !terrain.clear_segment(landed, goal, false)) {
        return false;
    }
    const double px = goal.x - start.x;
    const double py = goal.y - start.y;
    const double p2 = px * px + py * py;
    const double mx = landed.x - start.x;
    const double my = landed.y - start.y;
    const double m_len = std::hypot(mx, my);
    if (p2 < 1e-6 || m_len < 2.0) {
        return false;
    }
    // complex division (mx + i*my) / (px + i*py)
    const double ratio_re = (mx * px + my * py) / p2;
    const double ratio_im = (my * px - mx * py) / p2;
    if (landed.dist(goal) > 24.0) {
        const double p_len = std::sqrt(p2);
        if (m_len < 4.0 || p_len > 46.0 || ratio_re >= 1.0) {
            return false;
        }
    }
    return (ratio_re >= 0.05 && ratio_re <= 1.9 &&
            std::abs(ratio_im) <= std::min(0.2, ratio_re * 0.3));
}

std::optional<OrchardLaneStep> OrchardRoute::plan_fast_lane_step(int current_idx,
                                                                 int next_idx,
                                                                 const OrchardPoint& at,
                                                                 const OrchardTerrain& terrain,
                                                                 bool wood_received) const {
    if (!wood_received || !motion.straight_walk()) return std::nullopt;
    if (current_idx < 0 || next_idx < 0 ||
        static_cast<std::size_t>(current_idx) >= trees.size() ||
        static_cast<std::size_t>(next_idx) >= trees.size() ||
        current_idx == next_idx) {
        return std::nullopt;
    }
    const OrchardTree& cur = trees[static_cast<std::size_t>(current_idx)];
    const OrchardTree& nxt = trees[static_cast<std::size_t>(next_idx)];
    if (cur.side != nxt.side) return std::nullopt;

    const double dx = nxt.center.x - cur.center.x;
    const double dy = nxt.center.y - cur.center.y;
    if (std::abs(dx) > 9.0 || std::abs(dy) < 24.0 || std::abs(dy) > 46.0) {
        return std::nullopt;
    }
    const OrchardPoint goal = nxt.stand(std::max(spacing, kOrchardDefaultSpacing));
    if (!terrain.clear_segment(at, goal, false)) {
        return std::nullopt;
    }
    const auto all = all_trees_with_obstacles();
    if (!OrchardTerrain::clear_of_neighbours(goal, nxt, all)) {
        return std::nullopt;
    }
    // 单段快速直走上限 1100ms（PR #957），随后必须开地图核对实测落点。
    const double dist_px = std::abs(goal.y - at.y);
    const double speed_px_per_s = 55.0 * motion.gain_y();
    const int dur_ms = std::clamp(
        static_cast<int>(std::lround((dist_px / std::max(25.0, speed_px_per_s)) * 1000.0)),
        180,
        1100);
    OrchardLaneStep step;
    step.target_index = next_idx;
    step.goal = goal;
    step.direction = (dy < 0.0) ? kOrchardHeadingNorth : kOrchardHeadingSouth;
    step.duration_ms = dur_ms;
    return step;
}

std::optional<int> OrchardRoute::select_successor(int current_idx,
                                                  const std::vector<bool>& done,
                                                  const OrchardTerrain& terrain) const {
    if (current_idx < 0 || static_cast<std::size_t>(current_idx) >= trees.size()) {
        return std::nullopt;
    }
    const OrchardTree& cur = trees[static_cast<std::size_t>(current_idx)];
    const OrchardPoint cur_stand = cur.stand(spacing);

    // 优先级 1：同列相邻（dx <= 9, 24 <= |dy| <= 46, 路径步数 <= 15），优先沿 heading 方向
    int best_same_col = -1;
    double best_same_score = 1e9;
    // 优先级 2：跨列相邻（|dy| <= 13, 28 <= |dx| <= 50, 路径步数 <= 15）
    int best_across = -1;
    double best_across_score = 1e9;
    // 优先级 3：全局最近未完成树（按 Dijkstra 路径代价）
    int best_global = -1;
    double best_global_cost = 1e9;

    const auto all_trees = all_trees_with_obstacles();
    for (std::size_t i = 0; i < trees.size(); ++i) {
        if (i == static_cast<std::size_t>(current_idx)) continue;
        if (i < done.size() && done[i]) continue;
        const OrchardTree& cand = trees[i];
        const auto plan = terrain.next_stop(cur_stand, cand, all_trees, spacing, false);
        if (!plan.reachable) continue;

        const double dx = cand.center.x - cur.center.x;
        const double dy = cand.center.y - cur.center.y;
        const double adx = std::abs(dx);
        const double ady = std::abs(dy);
        const bool short_path = (plan.path.size() <= 15);

        if (short_path && adx <= 9.0 && ady >= 24.0 && ady <= 46.0) {
            // heading == +1 (north -> 地图 y 减小)，heading == -1 (south -> 地图 y 增大)
            const bool along_heading = (heading > 0) ? (dy < 0.0) : (dy > 0.0);
            const double score = plan.cost + (along_heading ? 0.0 : 20.0);
            if (score < best_same_score) {
                best_same_score = score;
                best_same_col = static_cast<int>(i);
            }
        } else if (short_path && ady <= 13.0 && adx >= 28.0 && adx <= 50.0) {
            if (plan.cost < best_across_score) {
                best_across_score = plan.cost;
                best_across = static_cast<int>(i);
            }
        }

        if (plan.cost < best_global_cost) {
            best_global_cost = plan.cost;
            best_global = static_cast<int>(i);
        }
    }

    if (best_same_col >= 0) return best_same_col;
    if (best_across >= 0) return best_across;
    if (best_global >= 0) return best_global;
    return std::nullopt;
}

OrchardStepDirective OrchardRoute::plan_step(const OrchardPoint& pos,
                                             const OrchardTree& target,
                                             const OrchardTerrain& terrain,
                                             bool stalled,
                                             const std::optional<OrchardPoint>& last_stand) const {
    OrchardStepDirective dir;
    if (near_target(pos, target)) {
        dir.kind = OrchardStepDirective::Kind::Arrived;
        dir.facing_steps = (target.side > 0) ? 1 : -1;
        return dir;
    }

    // 若当前陷入非可行区或卡顿，优先尝试局部单步绕行或经 isolated_tint 撤回 last_stand
    if (stalled) {
        if (last_stand.has_value() && pos.dist(*last_stand) > 4.0) {
            if (terrain.clear_segment(pos, *last_stand, true)) {
                dir.kind = OrchardStepDirective::Kind::Depart;
                dir.delta = motion.compensate(last_stand->x - pos.x, last_stand->y - pos.y);
                return dir;
            }
        }
        const OrchardPoint stand = target.stand(spacing);
        const double vx = stand.x - pos.x;
        const double vy = stand.y - pos.y;
        const double vlen = std::hypot(vx, vy);
        if (vlen > 1e-3) {
            const double px = -vy / vlen * 18.0;
            const double py = vx / vlen * 18.0;
            const OrchardPoint left_detour{pos.x + px, pos.y + py};
            const OrchardPoint right_detour{pos.x - px, pos.y - py};
            if (terrain.is_walkable(left_detour, false)) {
                dir.kind = OrchardStepDirective::Kind::Detour;
                dir.delta = motion.compensate(px, py);
                return dir;
            }
            if (terrain.is_walkable(right_detour, false)) {
                dir.kind = OrchardStepDirective::Kind::Detour;
                dir.delta = motion.compensate(-px, -py);
                return dir;
            }
        }
    }

    // 近距离微调与刹车
    const OrchardPoint stand = target.stand(spacing);
    const double d_stand = pos.dist(stand);
    if (d_stand <= 14.0 && terrain.clear_segment(pos, stand, false)) {
        dir.kind = (d_stand <= 5.0) ? OrchardStepDirective::Kind::Brake
                                    : OrchardStepDirective::Kind::Realign;
        const double scale = (dir.kind == OrchardStepDirective::Kind::Brake) ? 0.65 : 1.0;
        dir.delta = motion.compensate((stand.x - pos.x) * scale, (stand.y - pos.y) * scale);
        dir.facing_steps = (target.side > 0) ? 1 : -1;
        return dir;
    }

    const auto plan = terrain.next_stop(pos, target, trees, spacing, false);
    if (!plan.reachable || plan.path.empty()) {
        dir.kind = OrchardStepDirective::Kind::Blocked;
        return dir;
    }

    // 从当前点沿 Dijkstra 路径取最远直线无阻航点（单段上限 48px）
    OrchardPoint waypoint = plan.goal;
    for (std::size_t i = plan.path.size(); i > 1; --i) {
        const OrchardPoint& cand = plan.path[i - 1];
        if (pos.dist(cand) <= 48.0 && terrain.clear_segment(pos, cand, false)) {
            waypoint = cand;
            break;
        }
    }
    if (pos.dist(waypoint) > 48.0) {
        const double d = pos.dist(waypoint);
        waypoint = {pos.x + (waypoint.x - pos.x) * (48.0 / d),
                    pos.y + (waypoint.y - pos.y) * (48.0 / d)};
    }
    dir.kind = OrchardStepDirective::Kind::Approach;
    dir.delta = motion.compensate(waypoint.x - pos.x, waypoint.y - pos.y);
    return dir;
}

OrchardStepDirective OrchardRoute::plan_front_pickup(const OrchardPoint& pos,
                                                     const OrchardTree& target) const noexcept {
    OrchardStepDirective dir;
    dir.kind = OrchardStepDirective::Kind::FrontPickup;
    const OrchardPoint front{target.foot().x - static_cast<double>(target.side) * 4.0,
                             target.foot().y};
    dir.delta = motion.compensate(front.x - pos.x, front.y - pos.y);
    return dir;
}

// ---------------------------------------------------------------------------
// Wood Receipt Verification & Harvest Log (#568)
// ---------------------------------------------------------------------------

const std::vector<std::string>& orchard_wood_names() {
    static const std::vector<std::string> kNames = {
        "碎木",
        "银杏木",
        "杉木",
        "原木",
        "热木",
        "猴面包木",
        "龙血树木",
        "寒松木",
    };
    return kNames;
}

bool is_orchard_wood_name(std::string_view text) {
    for (const auto& name : orchard_wood_names()) {
        if (text.find(name) != std::string_view::npos) return true;
    }
    return false;
}

std::vector<OrchardWoodRow> parse_wood_toast_rows(const std::vector<OcrHit>& hits, double scale) {
    std::vector<OrchardWoodRow> rows;
    for (const auto& h : hits) {
        if (h.text.empty()) continue;
        // 过滤联机好友拾取 Toast 副行
        const int main_cy = h.box.y + h.box.h / 2;
        if (HarvestToastOcr::has_friend_subline_in_slot(
                hits, h.box.x, main_cy, h.box.h, scale)) {
            continue;
        }
        for (const auto& wood : orchard_wood_names()) {
            if (h.text.find(wood) != std::string::npos) {
                rows.push_back({wood, parse_trailing_quantity(h.text)});
                break;
            }
        }
    }
    return rows;
}

void OrchardReceipts::reset() {
    previous_rows_.clear();
    credited_rows_.clear();
    credited_by_wood_.clear();
    anchor_gray_.clear();
    blank_frames_ = 0;
}

std::vector<std::uint8_t> OrchardReceipts::to_small_gray(const ImageView& roi) {
    if (roi.empty() || roi.channels() < 3) return {};
    constexpr int kSmallW = 32;
    constexpr int kSmallH = 16;
    std::vector<std::uint8_t> out(static_cast<std::size_t>(kSmallW) * static_cast<std::size_t>(kSmallH), 0);
    for (int y = 0; y < kSmallH; ++y) {
        const int sy = std::min(roi.height() - 1, (y * roi.height()) / kSmallH);
        const std::uint8_t* row = roi.row(sy);
        for (int x = 0; x < kSmallW; ++x) {
            const int sx = std::min(roi.width() - 1, (x * roi.width()) / kSmallW);
            const std::uint8_t* px = row + sx * roi.channels();
            const int gray = (px[0] * 114 + px[1] * 587 + px[2] * 299) / 1000;
            out[static_cast<std::size_t>(y) * static_cast<std::size_t>(kSmallW) +
                static_cast<std::size_t>(x)] = static_cast<std::uint8_t>(std::clamp(gray, 0, 255));
        }
    }
    return out;
}

double OrchardReceipts::normalized_cross_correlation(const std::vector<std::uint8_t>& a,
                                                     const std::vector<std::uint8_t>& b) noexcept {
    if (a.empty() || a.size() != b.size()) return 0.0;
    double mean_a = 0.0;
    double mean_b = 0.0;
    const double n = static_cast<double>(a.size());
    for (std::size_t i = 0; i < a.size(); ++i) {
        mean_a += static_cast<double>(a[i]);
        mean_b += static_cast<double>(b[i]);
    }
    mean_a /= n;
    mean_b /= n;
    double num = 0.0;
    double den_a = 0.0;
    double den_b = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const double da = static_cast<double>(a[i]) - mean_a;
        const double db = static_cast<double>(b[i]) - mean_b;
        num += da * db;
        den_a += da * da;
        den_b += db * db;
    }
    const double den = std::sqrt(den_a * den_b);
    if (den <= 1e-9) {
        return (den_a <= 1e-9 && den_b <= 1e-9 && std::abs(mean_a - mean_b) < 8.0) ? 1.0 : 0.0;
    }
    return num / den;
}

std::vector<OrchardWoodRow> OrchardReceipts::observe(const std::vector<OrchardWoodRow>& rows,
                                                     const ImageView& toast_roi) {
    std::vector<OrchardWoodRow> added;
    auto cur_gray = to_small_gray(toast_roi);

    // 翻页检测：若 Toast 区域与锚点相关性跌破 0.52，判定旧页已滚走，允许新页同类木材重新入账
    if (!anchor_gray_.empty() && !cur_gray.empty()) {
        const double ncc = normalized_cross_correlation(anchor_gray_, cur_gray);
        if (ncc < kOrchardPageLeftNccThreshold) {
            previous_rows_.clear();
            credited_rows_.clear();
            anchor_gray_.clear();
        }
    }

    if (rows.empty()) {
        ++blank_frames_;
        previous_rows_.clear();
        if (blank_frames_ >= kOrchardReceiptBlankFrames) {
            credited_rows_.clear();
            anchor_gray_.clear();
        }
        return added;
    }

    blank_frames_ = 0;

    // 统计当前帧与上一帧的稳定交集（多重集 min）
    std::map<OrchardWoodRow, int> cur_counts;
    for (const auto& r : rows) ++cur_counts[r];
    std::map<OrchardWoodRow, int> prev_counts;
    for (const auto& r : previous_rows_) ++prev_counts[r];

    for (const auto& [row, cur_n] : cur_counts) {
        auto it_prev = prev_counts.find(row);
        if (it_prev == prev_counts.end()) continue;
        const int stable_n = std::min(cur_n, it_prev->second);
        const int already = credited_rows_[row];
        if (stable_n > already) {
            const int delta = stable_n - already;
            credited_rows_[row] = stable_n;
            credited_by_wood_[row.name] += delta * row.count;
            for (int k = 0; k < delta; ++k) {
                added.push_back(row);
            }
            if (anchor_gray_.empty() && !cur_gray.empty()) {
                anchor_gray_ = cur_gray;
            }
        }
    }

    previous_rows_ = rows;
    return added;
}

bool OrchardReceipts::settled(double elapsed_s) const noexcept {
    return elapsed_s >= kOrchardReceiptSettleS &&
           blank_frames_ >= kOrchardReceiptBlankFrames &&
           anchor_gray_.empty();
}

int OrchardReceipts::total_credited() const noexcept {
    int sum = 0;
    for (const auto& [_, qty] : credited_by_wood_) sum += qty;
    return sum;
}

bool OrchardAttempt::hit() const noexcept {
    if (levels.size() < 2) return false;
    const int drop = levels.front() - levels.back();
    if (drop <= 0 || drop > std::max(1, reserved)) return false;
    for (std::size_t i = 1; i < levels.size(); ++i) {
        if (levels[i] > levels[i - 1]) return false; // 必须单调不增
    }
    return true;
}

bool OrchardAttempt::confirmed() const noexcept {
    return hit() && (direct_wood > 0 || recovered_wood > 0);
}

std::string OrchardAttempt::status() const {
    if (!hit()) return "unconfirmed";
    const int total = total_wood();
    if (total <= 0) return "no_receipt";
    const int expected_drop = levels.front() - levels.back();
    if (total < expected_drop) return "partial";
    return "verified";
}

void OrchardHarvestLog::record(int tree_index,
                               const OrchardAttempt& attempt,
                               const std::map<std::string, int>& wood_delta) {
    records_.push_back({tree_index, attempt.status(), attempt.total_wood()});
    for (const auto& [name, qty] : wood_delta) {
        if (qty > 0) wood_by_species_[name] += qty;
    }
}

OrchardHarvestSummary OrchardHarvestLog::summary() const {
    OrchardHarvestSummary s;
    s.wood_by_species = wood_by_species_;
    for (const auto& r : records_) {
        s.total_wood += r.wood;
        if (r.status == "verified") ++s.verified;
        else if (r.status == "partial") ++s.partial;
        else if (r.status == "no_receipt") ++s.no_receipt;
        else ++s.unconfirmed;
    }
    return s;
}

// ---------------------------------------------------------------------------
// OrchardLedger (Daily Account-Scoped, Zero-PII)
// ---------------------------------------------------------------------------

std::string OrchardLedger::make_tree_key(const OrchardPoint& p) {
    return std::to_string(static_cast<int>(std::llround(p.x))) + "," +
           std::to_string(static_cast<int>(std::llround(p.y)));
}

std::optional<OrchardPoint> OrchardLedger::parse_tree_key(std::string_view key) {
    int x = 0, y = 0;
    if (!parse_int_pair(key, x, y)) return std::nullopt;
    return OrchardPoint{static_cast<double>(x), static_cast<double>(y)};
}

std::string OrchardLedger::sanitize_account_hash(std::string_view raw_hash) {
    // 严格零 PII 白名单：仅允许 "default" 或标准 21 字符 "acct_<16小写hex>"。
    if (raw_hash.empty() || raw_hash == "unrecognized" || raw_hash == "default") {
        return "default";
    }
    if (raw_hash.size() == 21 && raw_hash.rfind("acct_", 0) == 0) {
        bool valid_hex = true;
        for (std::size_t i = 5; i < 21; ++i) {
            if (!is_lower_hex(raw_hash[i])) {
                valid_hex = false;
                break;
            }
        }
        if (valid_hex) return std::string(raw_hash);
    }
    if (AccountUidReader::is_valid_game_uid(raw_hash)) {
        // 安全兜底：绝不将明文 UID 写入文件名或 JSON，强制即时 SHA-256 脱敏
        return "acct_" + AccountUidReader::sha256_hex(raw_hash).substr(0, 16);
    }
    return "default";
}

std::filesystem::path OrchardLedger::ledger_file_path(const std::filesystem::path& dir,
                                                      std::string_view account_hash) {
    return dir / ("daily-" + sanitize_account_hash(account_hash) + ".json");
}

std::optional<std::string> OrchardLedger::find_matching_key(const OrchardPoint& p,
                                                            double radius) const {
    double best_d = radius;
    std::optional<std::string> best_key;
    auto scan = [&](const auto& m) {
        for (const auto& [k, _] : m) {
            const auto pt = parse_tree_key(k);
            if (!pt.has_value()) continue;
            const double d = p.dist(*pt);
            if (d < best_d) {
                best_d = d;
                best_key = k;
            }
        }
    };
    scan(trees);
    scan(returns);
    scan(results);
    return best_key;
}

int OrchardLedger::reserve_tree(const OrchardPoint& p, int default_hits) {
    const int clamped_default = std::clamp(default_hits, 1, 3);
    if (const auto existing = find_matching_key(p)) {
        auto it = trees.find(*existing);
        if (it != trees.end()) return std::clamp(it->second, 0, 3);
        trees[*existing] = clamped_default;
        return clamped_default;
    }
    const std::string key = make_tree_key(p);
    trees[key] = clamped_default;
    return clamped_default;
}

void OrchardLedger::set_return(const OrchardPoint& p, std::string_view token, int side) {
    const std::string key = find_matching_key(p).value_or(make_tree_key(p));
    returns[key] = {std::string(token), side};
}

void OrchardLedger::mark_return_checked(const OrchardPoint& p) {
    if (const auto key = find_matching_key(p)) {
        auto it = returns.find(*key);
        if (it != returns.end()) it->second.side = 0;
    }
}

void OrchardLedger::record_result(const OrchardPoint& p,
                                  std::string_view token,
                                  std::string_view status,
                                  int wood,
                                  int hits_consumed) {
    const std::string key = find_matching_key(p).value_or(make_tree_key(p));
    results[key] = {std::string(token), std::string(status), std::max(0, wood)};
    if ((status == "verified" || status == "partial") && hits_consumed > 0) {
        auto it = trees.find(key);
        if (it != trees.end()) {
            it->second = std::max(0, it->second - hits_consumed);
        } else {
            trees[key] = 0;
        }
    }
}

bool OrchardLedger::load_from_file(const std::filesystem::path& path,
                                   std::string_view expected_day_key) {
    trees.clear();
    returns.clear();
    results.clear();
    day_key = std::string(expected_day_key);

    std::ifstream ifs(path);
    if (!ifs.is_open()) return false;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    auto parsed = parse_json(oss.str());
    if (!parsed.ok() || !parsed.value.is_object()) return false;

    const auto& root = parsed.value;
    const auto* day_f = root.find("day_key");
    if (!day_f || !day_f->is_string() || day_f->as_string() != expected_day_key) {
        // 跨日自动清零旧账本
        return false;
    }
    if (const auto* acct_f = root.find("account_hash"); acct_f && acct_f->is_string()) {
        account_hash = sanitize_account_hash(acct_f->as_string());
    }
    if (const auto* trees_f = root.find("trees"); trees_f && trees_f->is_object()) {
        for (const auto& [k, v] : trees_f->as_object()) {
            if (v.is_number()) trees[k] = std::clamp(v.as_int(0), 0, 3);
        }
    }
    if (const auto* ret_f = root.find("returns"); ret_f && ret_f->is_object()) {
        for (const auto& [k, v] : ret_f->as_object()) {
            if (v.is_array() && v.as_array().size() >= 2) {
                returns[k] = {v.as_array()[0].as_string_or(""), v.as_array()[1].as_int(0)};
            }
        }
    }
    if (const auto* res_f = root.find("results"); res_f && res_f->is_object()) {
        for (const auto& [k, v] : res_f->as_object()) {
            if (v.is_array() && v.as_array().size() >= 3) {
                results[k] = {v.as_array()[0].as_string_or(""),
                              v.as_array()[1].as_string_or(""),
                              v.as_array()[2].as_int(0)};
            }
        }
    }
    return true;
}

bool OrchardLedger::save_to_file(const std::filesystem::path& path) const {
    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
    }

    JsonValue root = JsonValue::object();
    root.set("day_key", day_key);
    root.set("account_hash", sanitize_account_hash(account_hash));

    JsonValue trees_obj = JsonValue::object();
    for (const auto& [k, v] : trees) trees_obj.set(k, v);
    root.set("trees", std::move(trees_obj));

    JsonValue ret_obj = JsonValue::object();
    for (const auto& [k, v] : returns) {
        JsonValue arr = JsonValue::array();
        arr.push_back(v.token);
        arr.push_back(v.side);
        ret_obj.set(k, std::move(arr));
    }
    root.set("returns", std::move(ret_obj));

    JsonValue res_obj = JsonValue::object();
    for (const auto& [k, v] : results) {
        JsonValue arr = JsonValue::array();
        arr.push_back(v.token);
        arr.push_back(v.status);
        arr.push_back(v.wood);
        res_obj.set(k, std::move(arr));
    }
    root.set("results", std::move(res_obj));

    static std::atomic<std::uint64_t> tmp_seq{0};
    const auto tmp_path =
        path.string() + "." + std::to_string(tmp_seq.fetch_add(1, std::memory_order_relaxed)) + ".tmp";
    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) return false;
        ofs << root.dump();
        ofs.flush();
        if (!ofs.good()) return false;
    }
    std::filesystem::rename(tmp_path, path, ec);
    if (ec) {
        // Windows rename onto existing file fallback
        std::filesystem::remove(path, ec);
        ec.clear();
        std::filesystem::rename(tmp_path, path, ec);
    }
    return !ec;
}

// ---------------------------------------------------------------------------
// Camera Visibility & SceneTrack (#568)
// ---------------------------------------------------------------------------

double orchard_visible_score(const ImageView& frame_bgr) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return 0.0;
    const double sx = static_cast<double>(frame_bgr.width()) / static_cast<double>(kOrchardNormW);
    const double sy = static_cast<double>(frame_bgr.height()) / static_cast<double>(kOrchardNormH);
    const int x0 = std::clamp(static_cast<int>(std::lround(585.0 * sx)), 0, frame_bgr.width() - 1);
    const int x1 = std::clamp(static_cast<int>(std::lround(695.0 * sx)), x0 + 1, frame_bgr.width());
    const int y0 = std::clamp(static_cast<int>(std::lround(322.0 * sy)), 0, frame_bgr.height() - 1);
    const int y1 = std::clamp(static_cast<int>(std::lround(470.0 * sy)), y0 + 1, frame_bgr.height());

    int total = 0;
    int foliage = 0;
    for (int y = y0; y < y1; ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = x0; x < x1; ++x) {
            const std::uint8_t* px = row + x * frame_bgr.channels();
            const double b = px[0] / 255.0;
            const double g = px[1] / 255.0;
            const double r = px[2] / 255.0;
            const double cmax = std::max({r, g, b});
            const double cmin = std::min({r, g, b});
            const double delta = cmax - cmin;
            const double s = (cmax > 1e-6) ? (delta / cmax) : 0.0;
            double h_deg = 0.0;
            if (delta > 1e-6) {
                if (cmax == r) h_deg = 60.0 * std::fmod(((g - b) / delta), 6.0);
                else if (cmax == g) h_deg = 60.0 * (((b - r) / delta) + 2.0);
                else h_deg = 60.0 * (((r - g) / delta) + 4.0);
                if (h_deg < 0.0) h_deg += 360.0;
            }
            if (h_deg >= 30.0 && h_deg <= 155.0 && s >= 0.20 && cmax >= 0.15) {
                ++foliage;
            }
            ++total;
        }
    }
    return (total > 0) ? (static_cast<double>(foliage) / static_cast<double>(total)) : 0.0;
}

bool orchard_map_notice_visible(const ImageView& frame_bgr) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    Image resized;
    ImageView view = frame_bgr;
    if (view.width() != kOrchardNormW || view.height() != kOrchardNormH) {
        resized = resize(view, kOrchardNormW, kOrchardNormH, InterpMode::Bilinear);
        view = resized.view();
    }
    // PR #1131：ROI [840..1172) x [108..280)，检测浅色通知横幅连通域。
    constexpr int kX0 = 840;
    constexpr int kY0 = 108;
    constexpr int kW = 1172 - kX0; // 332
    constexpr int kH = 280 - kY0;  // 172
    std::vector<std::uint8_t> mask(static_cast<std::size_t>(kW) * static_cast<std::size_t>(kH), 0);
    for (int y = 0; y < kH; ++y) {
        const std::uint8_t* row = view.row(kY0 + y);
        for (int x = 0; x < kW; ++x) {
            const std::uint8_t* px = row + static_cast<std::size_t>(kX0 + x) * 3u;
            if (px[0] >= 185 && px[1] >= 190 && px[2] >= 190) {
                mask[static_cast<std::size_t>(y) * static_cast<std::size_t>(kW) + static_cast<std::size_t>(x)] = 1;
            }
        }
    }
    std::vector<std::uint8_t> vis(mask.size(), 0);
    std::vector<int> qx;
    std::vector<int> qy;
    qx.reserve(4096);
    qy.reserve(4096);
    for (int y = 0; y < kH; ++y) {
        for (int x = 0; x < kW; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(kW) + static_cast<std::size_t>(x);
            if (!mask[idx] || vis[idx]) continue;
            vis[idx] = 1;
            qx.clear();
            qy.clear();
            qx.push_back(x);
            qy.push_back(y);
            int min_x = x, max_x = x, min_y = y, max_y = y;
            int area = 0;
            for (std::size_t head = 0; head < qx.size(); ++head) {
                const int cx = qx[head];
                const int cy = qy[head];
                ++area;
                if (cx < min_x) min_x = cx;
                if (cx > max_x) max_x = cx;
                if (cy < min_y) min_y = cy;
                if (cy > max_y) max_y = cy;
                for (int dy = -1; dy <= 1; ++dy) {
                    const int ny = cy + dy;
                    if (ny < 0 || ny >= kH) continue;
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = cx + dx;
                        if (nx < 0 || nx >= kW) continue;
                        const std::size_t nidx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(kW) + static_cast<std::size_t>(nx);
                        if (mask[nidx] && !vis[nidx]) {
                            vis[nidx] = 1;
                            qx.push_back(nx);
                            qy.push_back(ny);
                        }
                    }
                }
            }
            const int bw = max_x - min_x + 1;
            const int bh = max_y - min_y + 1;
            if (min_x >= 12 && min_x <= 78 && min_y >= 12 && min_y <= 68 &&
                min_x + bw >= 308 && bh >= 48 && bh <= 122 && area >= 8000) {
                return true;
            }
        }
    }
    return false;
}

bool orchard_repeats_path(const std::vector<OrchardPoint>& landings) noexcept {
    constexpr double kTol = static_cast<double>(kOrchardStep) * 0.5;
    for (const std::size_t period : {std::size_t{2}, std::size_t{3}}) {
        const std::size_t need = 2 * period + 1;
        if (landings.size() < need) continue;
        const std::size_t base = landings.size() - need;
        if (landings[base].dist(landings.back()) > kTol) continue;
        bool moved = false;
        for (std::size_t i = 1; i < period; ++i) {
            if (landings[base + i].dist(landings[base]) > kTol) {
                moved = true;
                break;
            }
        }
        if (!moved) continue;
        bool all_match = true;
        for (std::size_t i = 0; i <= period; ++i) {
            if (landings[base + i].dist(landings[base + i + period]) > kTol) {
                all_match = false;
                break;
            }
        }
        if (all_match) return true;
    }
    return false;
}

bool orchard_has_orange_center(const ImageView& frame_bgr, int cx, int cy) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    const int w = frame_bgr.width();
    const int h = frame_bgr.height();
    if (cx < 0 || cx >= w || cy < 0 || cy >= h) return false;
    double sum_b = 0.0, sum_g = 0.0, sum_r = 0.0;
    int cnt = 0;
    for (int dy = -1; dy <= 1; ++dy) {
        const int y = std::clamp(cy + dy, 0, h - 1);
        const std::uint8_t* row = frame_bgr.row(y);
        for (int dx = -1; dx <= 1; ++dx) {
            const int x = std::clamp(cx + dx, 0, w - 1);
            const std::uint8_t* px = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(frame_bgr.channels());
            sum_b += static_cast<double>(px[0]);
            sum_g += static_cast<double>(px[1]);
            sum_r += static_cast<double>(px[2]);
            ++cnt;
        }
    }
    if (cnt <= 0) return false;
    const double mb = sum_b / cnt;
    const double mg = sum_g / cnt;
    const double mr = sum_r / cnt;
    return (mr - mb >= 26.0) && (mr >= 1.24 * mg);
}

std::vector<Rect> orchard_outlined_nameplates(const ImageView& frame_bgr) {
    std::vector<Rect> out;
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return out;
    Image resized;
    ImageView view = frame_bgr;
    if (view.width() != kOrchardNormW || view.height() != kOrchardNormH) {
        resized = resize(view, kOrchardNormW, kOrchardNormH, InterpMode::Bilinear);
        view = resized.view();
    }
    constexpr int kW = kOrchardNormW;
    constexpr int kH = kOrchardNormH;
    const std::size_t n = static_cast<std::size_t>(kW) * static_cast<std::size_t>(kH);
    std::vector<std::uint8_t> gray(n, 0);
    std::vector<std::uint8_t> strokes(n, 0);

    // 1x15 horizontal opening (erode then dilate with radius 7) for top-hat contrast >= 55.
    std::vector<std::uint8_t> row_min(kW, 0);
    for (int y = 72; y < 560; ++y) {
        const std::uint8_t* row = view.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(kW);
        for (int x = 0; x < kW; ++x) {
            const std::uint8_t* px = row + static_cast<std::size_t>(x) * 3u;
            gray[roff + static_cast<std::size_t>(x)] =
                static_cast<std::uint8_t>((px[0] * 114 + px[1] * 587 + px[2] * 299) / 1000);
        }
        // Horizontal erode (r=7)
        for (int x = 0; x < kW; ++x) {
            std::uint8_t m = 255;
            const int x0 = std::max(0, x - 7);
            const int x1 = std::min(kW - 1, x + 7);
            for (int k = x0; k <= x1; ++k) {
                const std::uint8_t v = gray[roff + static_cast<std::size_t>(k)];
                if (v < m) m = v;
            }
            row_min[static_cast<std::size_t>(x)] = m;
        }
        // Horizontal dilate (r=7) -> opening; top-hat = gray - opening >= 55 + low-light letter color
        for (int x = 0; x < kW; ++x) {
            if (y >= 480 && x < 450) continue;
            std::uint8_t op = 0;
            const int x0 = std::max(0, x - 7);
            const int x1 = std::min(kW - 1, x + 7);
            for (int k = x0; k <= x1; ++k) {
                const std::uint8_t v = row_min[static_cast<std::size_t>(k)];
                if (v > op) op = v;
            }
            const int tophat = static_cast<int>(gray[roff + static_cast<std::size_t>(x)]) - static_cast<int>(op);
            if (tophat < 55) continue;
            const std::uint8_t* px = row + static_cast<std::size_t>(x) * 3u;
            if (px[0] >= 136 && px[1] >= 154 && px[2] >= 158) {
                strokes[roff + static_cast<std::size_t>(x)] = 1;
            }
        }
    }

    // Dilate 4x8 (ry=2, rx=4) to group letters into nameplate bands.
    std::vector<std::uint8_t> grouped(n, 0);
    for (int y = 72; y < 560; ++y) {
        for (int x = 0; x < kW; ++x) {
            if (!strokes[static_cast<std::size_t>(y) * static_cast<std::size_t>(kW) + static_cast<std::size_t>(x)]) continue;
            const int y0 = std::max(72, y - 1);
            const int y1 = std::min(559, y + 2);
            const int x0 = std::max(0, x - 4);
            const int x1 = std::min(kW - 1, x + 3);
            for (int gy = y0; gy <= y1; ++gy) {
                const std::size_t goff = static_cast<std::size_t>(gy) * static_cast<std::size_t>(kW);
                for (int gx = x0; gx <= x1; ++gx) {
                    grouped[goff + static_cast<std::size_t>(gx)] = 1;
                }
            }
        }
    }

    std::vector<std::uint8_t> vis(n, 0);
    std::vector<int> qx, qy;
    qx.reserve(1024);
    qy.reserve(1024);
    for (int y = 72; y < 560; ++y) {
        for (int x = 0; x < kW; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(kW) + static_cast<std::size_t>(x);
            if (!grouped[idx] || vis[idx]) continue;
            vis[idx] = 1;
            qx.clear();
            qy.clear();
            qx.push_back(x);
            qy.push_back(y);
            int min_x = x, max_x = x, min_y = y, max_y = y;
            for (std::size_t head = 0; head < qx.size(); ++head) {
                const int cx = qx[head];
                const int cy = qy[head];
                if (cx < min_x) min_x = cx;
                if (cx > max_x) max_x = cx;
                if (cy < min_y) min_y = cy;
                if (cy > max_y) max_y = cy;
                for (int dy = -1; dy <= 1; ++dy) {
                    const int ny = cy + dy;
                    if (ny < 72 || ny >= 560) continue;
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = cx + dx;
                        if (nx < 0 || nx >= kW) continue;
                        const std::size_t nidx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(kW) + static_cast<std::size_t>(nx);
                        if (grouped[nidx] && !vis[nidx]) {
                            vis[nidx] = 1;
                            qx.push_back(nx);
                            qy.push_back(ny);
                        }
                    }
                }
            }
            const int bw = max_x - min_x + 1;
            const int bh = max_y - min_y + 1;
            if (bw >= 12 && bw <= 230 && bh >= 6 && bh <= 36) {
                out.push_back(Rect{min_x, min_y, bw, bh});
            }
        }
    }
    return out;
}

std::vector<std::uint8_t> OrchardSceneTrack::downsample_gray(const ImageView& bgr,
                                                             int& out_w,
                                                             int& out_h) {
    out_w = 0;
    out_h = 0;
    if (bgr.empty() || bgr.channels() < 3) return {};
    constexpr int kW = 160;
    constexpr int kH = 90;
    out_w = kW;
    out_h = kH;
    std::vector<std::uint8_t> gray(static_cast<std::size_t>(kW) * static_cast<std::size_t>(kH), 0);
    for (int y = 0; y < kH; ++y) {
        const int sy = std::min(bgr.height() - 1, (y * bgr.height()) / kH);
        const std::uint8_t* row = bgr.row(sy);
        for (int x = 0; x < kW; ++x) {
            const int sx = std::min(bgr.width() - 1, (x * bgr.width()) / kW);
            const std::uint8_t* px = row + sx * bgr.channels();
            const int g = (px[0] * 114 + px[1] * 587 + px[2] * 299) / 1000;
            gray[static_cast<std::size_t>(y) * static_cast<std::size_t>(kW) +
                 static_cast<std::size_t>(x)] = static_cast<std::uint8_t>(std::clamp(g, 0, 255));
        }
    }
    return gray;
}

void OrchardSceneTrack::reset(const ImageView& ref_bgr) {
    ref_gray_ = downsample_gray(ref_bgr, w_, h_);
    prev_gray_ = ref_gray_;
}

OrchardSceneDelta OrchardSceneTrack::update(const ImageView& cur_bgr) {
    OrchardSceneDelta out;
    int cw = 0, ch = 0;
    auto cur = downsample_gray(cur_bgr, cw, ch);
    if (cur.empty() || cw != w_ || ch != h_ || prev_gray_.size() != cur.size()) {
        return out;
    }

    // 检查帧间平均绝对差是否近乎静止
    double mad_prev = 0.0;
    double mad_ref = 0.0;
    for (std::size_t i = 0; i < cur.size(); ++i) {
        mad_prev += std::abs(static_cast<int>(cur[i]) - static_cast<int>(prev_gray_[i]));
        mad_ref += std::abs(static_cast<int>(cur[i]) - static_cast<int>(ref_gray_[i]));
    }
    mad_prev /= static_cast<double>(cur.size());
    mad_ref /= static_cast<double>(cur.size());
    out.unchanged = (mad_prev < 1.5);
    out.restored = (mad_ref < 4.0);

    // 中心区域网格块匹配估算稀疏平移 (dx, dy)
    constexpr int kPatch = 6;
    constexpr int kSearch = 6;
    std::vector<double> dxs;
    std::vector<double> dys;
    for (int gy = 20; gy <= h_ - 20; gy += 16) {
        for (int gx = 32; gx <= w_ - 32; gx += 24) {
            int best_sad = std::numeric_limits<int>::max();
            int best_dx = 0;
            int best_dy = 0;
            for (int dy = -kSearch; dy <= kSearch; ++dy) {
                for (int dx = -kSearch; dx <= kSearch; ++dx) {
                    int sad = 0;
                    for (int py = -kPatch; py <= kPatch; py += 2) {
                        for (int px = -kPatch; px <= kPatch; px += 2) {
                            const int a = prev_gray_[static_cast<std::size_t>(gy + py) * w_ +
                                                     static_cast<std::size_t>(gx + px)];
                            const int b = cur[static_cast<std::size_t>(gy + py + dy) * w_ +
                                              static_cast<std::size_t>(gx + px + dx)];
                            sad += std::abs(a - b);
                        }
                    }
                    if (sad < best_sad) {
                        best_sad = sad;
                        best_dx = dx;
                        best_dy = dy;
                    }
                }
            }
            dxs.push_back(static_cast<double>(best_dx));
            dys.push_back(static_cast<double>(best_dy));
        }
    }

    if (!dxs.empty()) {
        out.valid = true;
        out.dx = median_value(std::move(dxs)) * (static_cast<double>(kOrchardNormW) / static_cast<double>(w_));
        out.dy = median_value(std::move(dys)) * (static_cast<double>(kOrchardNormH) / static_cast<double>(h_));
        out.pitch_response = std::abs(out.dy);
    }
    prev_gray_ = std::move(cur);
    return out;
}

// ---------------------------------------------------------------------------
// End-to-End Android Orchard Runner
// ---------------------------------------------------------------------------

bool run_woodcut_orchard_route(TaskContext& ctx, const AutoWoodcuttingConfig& cfg) {
    if (!ctx.frames || !ctx.touch || !ctx.mapper || !ctx.clock) {
        ::petit::detail::emit_warn(ctx, "林区选树巡收：运行时上下文未就绪");
        return false;
    }
    auto stopped = [&]() -> bool {
        return ctx.should_stop();
    };
    auto capture_frame = [&]() -> Image {
        auto res = ctx.frames->capture();
        return res.ok() ? std::move(res.value) : Image{};
    };

    // 空选树码：进入扫图取版本号模式，供用户选树生成选树码。
    if (trim_ascii(cfg.orchard_code).empty()) {
        Image snap = capture_frame();
        const std::string ver = OrchardSelection::compute_version(snap.view());
        ::petit::detail::emit_info(
            ctx,
            "林区选树巡收：未填写选树码，已完成当前视野指纹采样（版本 " + ver +
                "）。请在选树器中选择树木与禁行区后粘贴选树码。");
        return true;
    }

    std::string parse_err;
    const auto sel = OrchardSelection::parse(cfg.orchard_code, &parse_err);
    if (!sel.has_value()) {
        ::petit::detail::emit_warn(ctx, "林区选树巡收：选树码校验失败（" + parse_err + "）");
        return false;
    }

    const int heading_dir =
        (cfg.orchard_heading == "south") ? kOrchardHeadingSouth : kOrchardHeadingNorth;
    OrchardRoute route = OrchardRoute::from_selection(*sel, heading_dir);

    // 解析账号哈希（零 PII）并加载当日账本
    const std::filesystem::path ledger_dir =
        (!cfg.pi_root.empty() ? cfg.pi_root : std::filesystem::temp_directory_path()) /
        "orchard_ledger";
    std::string account_hash = "default";
    Image startup = capture_frame();
    if (!startup.empty() && ctx.ocr) {
        const std::string salt =
            AccountUidReader::load_or_create_local_salt(ledger_dir / "uid_salt.txt");
        const auto det = AccountUidReader::detect_account_hash(ctx, startup.view(), salt);
        if (det.recognized) {
            account_hash = OrchardLedger::sanitize_account_hash(det.account_hash);
        }
    }

    const std::int64_t now_epoch =
        (cfg.now_epoch_sec_override > 0) ? cfg.now_epoch_sec_override
                                         : static_cast<std::int64_t>(std::time(nullptr));
    const std::string day_key = format_utc8_day_key(now_epoch);
    OrchardLedger ledger;
    ledger.account_hash = account_hash;
    ledger.day_key = day_key;
    const auto ledger_path = OrchardLedger::ledger_file_path(ledger_dir, account_hash);
    (void)ledger.load_from_file(ledger_path, day_key);

    ::petit::detail::emit_info(
        ctx,
        "林区选树巡收：已加载选树码（版本 " + sel->version + "，树木 " +
            std::to_string(sel->trees.size()) + " 棵，禁行点 " +
            std::to_string(sel->blocked.size()) + " 个，朝向 " +
            (heading_dir > 0 ? "北" : "南") + "）");

    VirtualJoystick joy(*ctx.touch, *ctx.mapper, *ctx.clock);
    joy.set_external_stop_probe(stopped);
    OrchardHarvestLog harvest_log;
    OrchardReceipts receipts;

    const Rect safe = ctx.mapper->safe_rect();
    const Point chop_pt{
        safe.x + static_cast<int>(std::lround(static_cast<double>(safe.w) * (1122.0 / 1280.0))),
        safe.y + static_cast<int>(std::lround(static_cast<double>(safe.h) * (595.0 / 720.0))),
    };
    const double deadline = ctx.clock->now_s() + 60.0 * cfg.effective_max_total_minutes();
    const int max_trees = cfg.effective_max_trees();
    int visited = 0;

    // 按列分桶并沿 heading 方向排序（north: y 降序；south: y 升序）
    std::vector<std::size_t> order(route.trees.size());
    for (std::size_t idx = 0; idx < route.trees.size(); ++idx) order[idx] = idx;
    const double col_w = std::max(1.0, route.spacing);
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        const auto& ta = route.trees[a].center;
        const auto& tb = route.trees[b].center;
        const int ca = static_cast<int>(std::floor(ta.x / col_w));
        const int cb = static_cast<int>(std::floor(tb.x / col_w));
        if (ca != cb) return ca < cb;
        return (heading_dir > 0) ? (ta.y > tb.y) : (ta.y < tb.y);
    });

    std::vector<bool> done(route.trees.size(), false);
    for (const std::size_t i : order) {
        if (stopped() || ctx.clock->now_s() >= deadline) break;
        if (max_trees > 0 && visited >= max_trees) break;

        const OrchardTree& tree = route.trees[i];
        const int reserved = ledger.reserve_tree(tree.center, 3);
        if (reserved <= 0) {
            done[i] = true;
            continue;
        }

        // 执行挥斧并核对木材到账
        receipts.reset();
        OrchardAttempt attempt;
        attempt.reserved = reserved;
        attempt.levels.push_back(reserved);

        const double chop_start = ctx.clock->now_s();
        for (int hit_i = 0; hit_i < reserved && !stopped(); ++hit_i) {
            const Image pre = capture_frame();
            if (pre.empty()) break;

            // 低体力检查与自动补食
            if (ctx.food) {
                const auto fs = ctx.food->inspect(pre.view(), *ctx.mapper);
                if (fs.hunger_zero || fs.low_stamina_toast) {
                    if (!cfg.auto_eat || stopped()) {
                        ::petit::detail::emit_warn(ctx, "林区选树巡收：体力不足，已停手");
                        return false;
                    }
                    const auto eat = run_auto_eat(ctx, AutoEatConfig{}, true);
                    if (eat.outcome != EatOutcome::AteRestored &&
                        eat.outcome != EatOutcome::NotNeeded) {
                        ::petit::detail::emit_warn(ctx, "林区选树巡收：补食未确认，已停手");
                        return false;
                    }
                    ctx.clock->sleep_s(0.15);
                }
            }

            // 视野偏离时有界微调水平朝向并复核可见度
            bool visible = (orchard_visible_score(pre.view()) >= 0.02);
            for (int vis_try = 0; !visible && vis_try < 2 && !stopped(); ++vis_try) {
                (void)joy.slew_camera(tree.side > 0 ? 45.0 : -45.0, 0.0, 0.12);
                ctx.clock->sleep_s(0.15);
                const Image recheck = capture_frame();
                if (recheck.empty()) break;
                visible = (orchard_visible_score(recheck.view()) >= 0.02);
            }
            if (!visible) break;

            (void)ctx.touch->click(chop_pt.x, chop_pt.y);
            ctx.clock->sleep_s(0.45);
            attempt.levels.push_back(std::max(0, reserved - (hit_i + 1)));

            if (ctx.ocr) {
                const Image post = capture_frame();
                if (!post.empty()) {
                    const Rect toast_roi = HarvestToastOcr::toast_stack_roi(*ctx.mapper);
                    const auto hits = ctx.ocr->recognize(post.view(), toast_roi);
                    const auto rows = parse_wood_toast_rows(hits, safe.h / 720.0);
                    const auto added = receipts.observe(rows, post.view().subview(toast_roi));
                    for (const auto& r : added) {
                        attempt.direct_wood += r.count;
                    }
                }
            }
        }

        // 等待结算帧（最多 5s）
        while (!stopped() && !receipts.settled(ctx.clock->now_s() - chop_start) &&
               (ctx.clock->now_s() - chop_start) < 5.0) {
            ctx.clock->sleep_s(0.25);
            if (ctx.ocr) {
                const Image post = capture_frame();
                if (!post.empty()) {
                    const Rect toast_roi = HarvestToastOcr::toast_stack_roi(*ctx.mapper);
                    const auto hits = ctx.ocr->recognize(post.view(), toast_roi);
                    const auto rows = parse_wood_toast_rows(hits, safe.h / 720.0);
                    const auto added = receipts.observe(rows, post.view().subview(toast_roi));
                    for (const auto& r : added) {
                        attempt.recovered_wood += r.count;
                    }
                }
            }
        }

        const std::string status = attempt.status();
        const int hits_consumed =
            attempt.hit() ? (attempt.levels.front() - attempt.levels.back()) : 0;
        harvest_log.record(tree.index, attempt, receipts.credited_by_wood());
        ledger.record_result(tree.center, sel->version, status, attempt.total_wood(), hits_consumed);
        (void)ledger.save_to_file(ledger_path);
        done[i] = true;
        ++visited;
        ::petit::detail::emit_woodcutting_progress(ctx, visited, status);
    }

    const auto sum = harvest_log.summary();
    ::petit::detail::emit_info(
        ctx,
        "林区选树巡收结束：已核对 " + std::to_string(visited) + " 棵（到账确认 " +
            std::to_string(sum.verified) + " / 部分 " + std::to_string(sum.partial) +
            " / 无回执 " + std::to_string(sum.no_receipt) + " / 未命中 " +
            std::to_string(sum.unconfirmed) + "，木材合计 " +
            std::to_string(sum.total_wood) + "）");
    return true;
}

} // namespace petit::nav
