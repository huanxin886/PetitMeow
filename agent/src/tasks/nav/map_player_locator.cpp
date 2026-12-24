#include "petit/nav/map_player_locator.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/common/vision/connected_components.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "player_locator_detail.hpp"
#include "../task_internal.hpp"

namespace petit::nav {

namespace {

constexpr std::array<const char*, 8> kCardinal8Labels = {{
    "RIGHT",
    "DOWN_RIGHT",
    "DOWN",
    "DOWN_LEFT",
    "LEFT",
    "UP_LEFT",
    "UP",
    "UP_RIGHT",
}};

// PR #303 + PR #54 固定 M 大地图 HUD 排除区（相对于去黑边后的 16:9 活跃视口归一化坐标）。
struct NormRect {
    double x0 = 0.0;
    double y0 = 0.0;
    double x1 = 0.0;
    double y1 = 0.0;
};

constexpr std::array<NormRect, 5> kHudExcludeRects = {{
    {0.000, 0.000, 0.245, 0.095}, // 左上岛屿标题
    {0.720, 0.000, 1.000, 0.095}, // 右上区域负荷开关与关闭 X
    {0.000, 0.250, 0.065, 0.680}, // 左侧缩放条 +/-
    {0.030, 0.645, 0.432, 0.790}, // 左下友邻/设施/房屋页签（实测 x=68..545, y=469..537，留出 x<0.030 左侧离屏 ◀）
    {0.000, 0.785, 1.000, 1.000}, // 底部友邻头像栏与右下 UID
}};

constexpr NormRect kSafeMapRect{0.10, 0.12, 0.88, 0.66};

struct StrokeBlob {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
    int area = 0;
    double stroke_ratio = 0.0;
};

double cross2(Vec2d o, Vec2d a, Vec2d b) noexcept {
    return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x);
}

std::vector<Vec2d> compute_convex_hull(std::vector<Vec2d> pts) {
    if (pts.size() <= 2u) return pts;
    std::sort(pts.begin(), pts.end(), [](const Vec2d& a, const Vec2d& b) {
        return (a.x != b.x) ? (a.x < b.x) : (a.y < b.y);
    });
    pts.erase(std::unique(pts.begin(), pts.end(), [](const Vec2d& a, const Vec2d& b) {
        return std::abs(a.x - b.x) < 1e-9 && std::abs(a.y - b.y) < 1e-9;
    }), pts.end());
    if (pts.size() <= 2u) return pts;

    std::vector<Vec2d> hull;
    hull.reserve(pts.size() * 2u);
    for (const Vec2d& p : pts) {
        while (hull.size() >= 2u && cross2(hull[hull.size() - 2u], hull.back(), p) <= 0.0) {
            hull.pop_back();
        }
        hull.push_back(p);
    }
    const std::size_t lower_sz = hull.size();
    for (std::size_t i = pts.size() - 1u; i > 0u; --i) {
        const Vec2d& p = pts[i - 1u];
        while (hull.size() > lower_sz && cross2(hull[hull.size() - 2u], hull.back(), p) <= 0.0) {
            hull.pop_back();
        }
        hull.push_back(p);
    }
    if (hull.size() > 1u) hull.pop_back();
    return hull;
}

double hull_polygon_area(const std::vector<Vec2d>& poly) {
    if (poly.size() < 3u) return 0.0;
    double sum = 0.0;
    for (std::size_t i = 0; i < poly.size(); ++i) {
        const Vec2d& a = poly[i];
        const Vec2d& b = poly[(i + 1u) % poly.size()];
        sum += a.x * b.y - a.y * b.x;
    }
    return 0.5 * std::abs(sum);
}

// 旋转卡壳/遍历凸包边求最小外接旋转矩形面积 rw * rh，用于过滤矩形帽子/木箱（三角 <= 0.75，矩形 ~0.90..1.0）。
double min_area_rect_product(const std::vector<Vec2d>& hull) {
    if (hull.size() < 3u) return 1.0;
    double best = std::numeric_limits<double>::infinity();
    for (std::size_t i = 0; i < hull.size(); ++i) {
        const Vec2d& a = hull[i];
        const Vec2d& b = hull[(i + 1u) % hull.size()];
        const double ex = b.x - a.x;
        const double ey = b.y - a.y;
        const double len = std::hypot(ex, ey);
        if (len < 1e-6) continue;
        const double ux = ex / len;
        const double uy = ey / len;
        double min_u = std::numeric_limits<double>::infinity();
        double max_u = -std::numeric_limits<double>::infinity();
        double min_v = std::numeric_limits<double>::infinity();
        double max_v = -std::numeric_limits<double>::infinity();
        for (const Vec2d& p : hull) {
            const double pu = p.x * ux + p.y * uy;
            const double pv = -p.x * uy + p.y * ux;
            min_u = std::min(min_u, pu);
            max_u = std::max(max_u, pu);
            min_v = std::min(min_v, pv);
            max_v = std::max(max_v, pv);
        }
        const double w = std::max(1.0, (max_u - min_u) + 1.0);
        const double h = std::max(1.0, (max_v - min_v) + 1.0);
        best = std::min(best, w * h);
    }
    return std::isfinite(best) ? std::max(1.0, best) : 1.0;
}

Image morph_close_rect(const ImageView& src, int kw, int kh) {
    const Image ker = make_rect_kernel(std::max(1, kw), std::max(1, kh));
    const Image dil = dilate_binary(src, ker.view(), 1);
    return erode_binary(dil.view(), ker.view(), 1);
}

Image morph_close_ellipse(const ImageView& src, int kw, int kh) {
    const Image ker = make_ellipse_kernel(std::max(1, kw), std::max(1, kh));
    const Image dil = dilate_binary(src, ker.view(), 1);
    return erode_binary(dil.view(), ker.view(), 1);
}

bool is_near_edge_in_act(Vec2d pos, const Rect& act) {
    const double nx = (pos.x - static_cast<double>(act.x)) / static_cast<double>(std::max(1, act.w));
    const double ny = (pos.y - static_cast<double>(act.y)) / static_cast<double>(std::max(1, act.h));
    return nx < 0.22 || nx > 0.78 || ny < 0.20 || ny > 0.60;
}

Image build_valid_hud_mask(int w, int h, const Rect& act, bool apply_hud) {
    Image mask(w, h, PixelFormat::Gray8, apply_hud ? 0 : 255);
    if (!apply_hud) return mask;
    const Rect clamped_act = act.clamped(w, h);
    for (int y = clamped_act.y; y < clamped_act.bottom(); ++y) {
        std::uint8_t* mr = mask.row(y);
        for (int x = clamped_act.x; x < clamped_act.right(); ++x) mr[x] = 255;
    }
    for (const auto& nr : kHudExcludeRects) {
        const int x0 = std::clamp(clamped_act.x + static_cast<int>(std::lround(nr.x0 * clamped_act.w)), 0, w);
        const int y0 = std::clamp(clamped_act.y + static_cast<int>(std::lround(nr.y0 * clamped_act.h)), 0, h);
        const int x1 = std::clamp(clamped_act.x + static_cast<int>(std::lround(nr.x1 * clamped_act.w)), x0, w);
        const int y1 = std::clamp(clamped_act.y + static_cast<int>(std::lround(nr.y1 * clamped_act.h)), y0, h);
        for (int y = y0; y < y1; ++y) {
            std::uint8_t* mr = mask.row(y);
            for (int x = x0; x < x1; ++x) mr[x] = 0;
        }
    }
    return mask;
}

// PR #303 + PR #54 (commits 43f43a5 / 5abb3f3) 2D 米白字 + 深棕描边铭牌候选提取：
// 兼容 576p/720p/1080p 及黄昏边角强暗角衰减（边缘铭牌 BGR 低至 ~144,160,166），同时兼容纯白合成测试铭牌 (245,248,250)；
// 控制水平闭运算核宽 <= 5.5*scale，防止距铭牌仅 4~6px 的离屏白色小三角（◀/▶）被吞并进 plate 框。
std::vector<Rect> detect_nameplate_candidates(const ImageView& frame_bgr,
                                              const ImageView& valid_mask,
                                              const ImageView& lum_gray,
                                              const pl_detail::HsvLabCache& cache,
                                              double scale) {
    const int w = frame_bgr.width();
    const int h = frame_bgr.height();
    Image cream_mask(w, h, PixelFormat::Gray8, 0);
    Image dark_mask(w, h, PixelFormat::Gray8, 0);

    for (int y = 0; y < h; ++y) {
        const std::uint8_t* brow = frame_bgr.row(y);
        const std::uint8_t* vrow = valid_mask.row(y);
        const std::uint8_t* lrow = lum_gray.row(y);
        std::uint8_t* crow = cream_mask.row(y);
        std::uint8_t* drow = dark_mask.row(y);
        for (int x = 0; x < w; ++x) {
            if (lrow[x] < 172u) drow[x] = 255;
            if (vrow[x] == 0) continue;
            const std::uint8_t* p = brow + static_cast<std::size_t>(x) * 3u;
            const int b = p[0];
            const int g = p[1];
            const int r = p[2];
            if (b < 136 || g < 154 || r < 158) continue;
            const int rb = r - b;
            const int gb = g - b;
            const int rg_abs = std::abs(r - g);
            if (rb >= -8 && rb <= 48 && gb >= -8 && gb <= 42 && rg_abs <= 26) {
                crow[x] = 255;
            }
        }
    }

    const int reach_r = std::max(2, static_cast<int>(std::lround(5.0 * scale)));
    const Image ker_reach = make_ellipse_kernel(2 * reach_r + 1, 2 * reach_r + 1);
    const Image near_dark = dilate_binary(dark_mask.view(), ker_reach.view(), 1);

    Image stroked_cream(w, h, PixelFormat::Gray8, 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* cr = cream_mask.row(y);
        const std::uint8_t* nd = near_dark.row(y);
        std::uint8_t* sr = stroked_cream.row(y);
        for (int x = 0; x < w; ++x) {
            if (cr[x] != 0 && nd[x] != 0) sr[x] = 255;
        }
    }

    const int min_area = std::max(4, static_cast<int>(std::lround(7.5 * scale * scale)));
    const int max_area = std::max(120, static_cast<int>(std::lround(850.0 * scale * scale)));
    const int max_gw = std::max(6, static_cast<int>(std::lround(44.0 * scale)));
    const int max_gh = std::max(6, static_cast<int>(std::lround(36.0 * scale)));
    const int ring_r = std::max(1, static_cast<int>(std::lround(2.0 * scale)));
    const Image ker_ring = make_ellipse_kernel(2 * ring_r + 1, 2 * ring_r + 1);

    Image glyph_mask(w, h, PixelFormat::Gray8, 0);
    std::vector<std::int32_t> labels;
    const auto comps = common::find_connected_components(
        common::GrayView{stroked_cream.data(), w, h, stroked_cream.stride()},
        common::Connectivity::Eight,
        &labels);
    if (static_cast<int>(labels.size()) == w * h) {
        for (std::size_t ci = 0; ci < comps.size(); ++ci) {
            const auto& comp = comps[ci];
            if (comp.area < min_area || comp.area > max_area || comp.w > max_gw || comp.h > max_gh) {
                continue;
            }
            const std::int32_t target_lb = static_cast<std::int32_t>(ci + 1u);
            const int x0 = comp.x;
            const int y0 = comp.y;
            const int x1 = comp.x + comp.w - 1;
            const int y1 = comp.y + comp.h - 1;

            const int pad = ring_r + 2;
            const int rx0 = std::max(0, x0 - pad);
            const int ry0 = std::max(0, y0 - pad);
            const int rx1 = std::min(w, x1 + 1 + pad);
            const int ry1 = std::min(h, y1 + 1 + pad);
            const int rw = rx1 - rx0;
            const int rh = ry1 - ry0;
            Image sub_comp(rw, rh, PixelFormat::Gray8, 0);
            double lum_sum = 0.0;
            for (int y = y0; y <= y1; ++y) {
                const std::int32_t* lrow = labels.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
                const std::uint8_t* lum_row = lum_gray.row(y);
                std::uint8_t* srow = sub_comp.row(y - ry0);
                for (int x = x0; x <= x1; ++x) {
                    if (lrow[x] == target_lb) {
                        srow[x - rx0] = 255;
                        lum_sum += static_cast<double>(lum_row[x]);
                    }
                }
            }
            const Image dilated = dilate_binary(sub_comp.view(), ker_ring.view(), 1);
            int ring_cnt = 0;
            int dark_cnt = 0;
            const double fill_lum = lum_sum / static_cast<double>(comp.area);
            const double max_allowed = std::min(172.0, fill_lum - 42.0);
            for (int yy = 0; yy < rh; ++yy) {
                const std::uint8_t* sc = sub_comp.row(yy);
                const std::uint8_t* dl = dilated.row(yy);
                const std::uint8_t* lr = lum_gray.row(ry0 + yy);
                for (int xx = 0; xx < rw; ++xx) {
                    if (dl[xx] != 0 && sc[xx] == 0) {
                        ++ring_cnt;
                        if (static_cast<double>(lr[rx0 + xx]) < max_allowed) ++dark_cnt;
                    }
                }
            }
            if (ring_cnt <= 0) continue;
            const double dark_ratio = static_cast<double>(dark_cnt) / static_cast<double>(ring_cnt);
            if (dark_ratio >= 0.40) {
                for (int y = y0; y <= y1; ++y) {
                    const std::int32_t* lrow = labels.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
                    std::uint8_t* grow = glyph_mask.row(y);
                    for (int x = x0; x <= x1; ++x) {
                        if (lrow[x] == target_lb) {
                            grow[x] = 255;
                        }
                    }
                }
            }
        }
    }

    const int mw = std::max(3, static_cast<int>(std::lround(5.5 * scale)));
    const int mh = std::max(1, static_cast<int>(std::lround(3.5 * scale)));
    // Some scaled fonts split every stroke into components too small for
    // the glyph filter. Retry those pixels only if no regular plate survived.
    auto collect_plates = [&](const Image& glyphs, int close_h) {
        const Image merged = morph_close_rect(glyphs.view(), mw, close_h);

        // 放宽单字中文昵称宽度下限至 max(8, round(13.0*scale))，兼容 Issue #5 单字昵称如「月」。
        const int min_pw = std::max(8, static_cast<int>(std::lround(13.0 * scale)));
        const int max_pw = std::max(40, static_cast<int>(std::lround(320.0 * scale)));
        const int min_ph = std::max(6, static_cast<int>(std::lround(10.0 * scale)));
        const int max_ph = std::max(14, static_cast<int>(std::lround(38.0 * scale)));
        const int min_raw_px = std::max(10, static_cast<int>(std::lround(32.0 * scale * scale)));

        std::vector<Rect> plates;
        for (const auto& st : connected_components(merged.view())) {
            if (st.w < min_pw || st.w > max_pw || st.h < min_ph || st.h > max_ph) continue;
            if (st.w <= 1) continue;
            int raw_px = 0;
            int h_trans_cnt = 0;
            for (int yy = st.y; yy < st.y + st.h; ++yy) {
                const std::uint8_t* gr = glyphs.row(yy);
                for (int xx = st.x; xx < st.x + st.w; ++xx) {
                    const bool cur_on = (gr[xx] != 0);
                    if (cur_on) ++raw_px;
                    if (xx > st.x && cur_on != (gr[xx - 1] != 0)) ++h_trans_cnt;
                }
            }
            if (raw_px < min_raw_px) continue;
            const double fill_density = static_cast<double>(raw_px) / static_cast<double>(st.w * st.h);
            if (fill_density < 0.14 || fill_density > 0.78) continue;
            const double h_trans = static_cast<double>(h_trans_cnt) / static_cast<double>(st.h);
            if (h_trans < 2.0) continue;
            plates.push_back({st.x, st.y, st.w, st.h});
        }

        return plates;
    };
    auto plates = collect_plates(glyph_mask, mh);
    if (plates.empty()) {
        plates = collect_plates(stroked_cream, std::max(3, mh));
    }

    // 补充棕色描边铭牌通道：在雪地/白广场等亮背景下，cream_mask 易与外晕融合导致常规通道漏检；
    // 游戏 UI 铭牌外描边呈稳定深棕色（H∈[4..32], S>=35, V∈[18..155]）且水平笔画跳变密集（htrans>=3.5）。
    {
        Image brown_mask(w, h, PixelFormat::Gray8, 0);
        for (int y = 0; y < h; ++y) {
            const std::uint8_t* vrow = valid_mask.row(y);
            std::uint8_t* brow = brown_mask.row(y);
            for (int x = 0; x < w; ++x) {
                if (vrow[x] == 0) continue;
                const std::size_t idx = cache.at(x, y);
                const std::uint8_t hh = cache.h_u8[idx];
                const std::uint8_t ss = cache.s_u8[idx];
                const std::uint8_t vv = cache.v_u8[idx];
                if (hh >= 4u && hh <= 32u && ss >= 35u && vv >= 18u && vv <= 155u) {
                    brow[x] = 255;
                }
            }
        }
        const int bmw = std::max(3, static_cast<int>(std::lround(6.0 * scale)));
        const int bmh = std::max(1, static_cast<int>(std::lround(2.5 * scale)));
        const Image bmerged = morph_close_rect(brown_mask.view(), bmw, bmh);

        const int min_pw = std::max(8, static_cast<int>(std::lround(13.0 * scale)));
        const int max_pw = std::max(40, static_cast<int>(std::lround(320.0 * scale)));
        const int min_ph = std::max(6, static_cast<int>(std::lround(10.0 * scale)));
        const int max_ph = std::max(14, static_cast<int>(std::lround(38.0 * scale)));
        const int min_brn_px = std::max(15, static_cast<int>(std::lround(40.0 * scale * scale)));

        auto rect_iou = [](const Rect& a, const Rect& b) -> double {
            const int ix0 = std::max(a.x, b.x);
            const int iy0 = std::max(a.y, b.y);
            const int ix1 = std::min(a.right(), b.right());
            const int iy1 = std::min(a.bottom(), b.bottom());
            const int iw = std::max(0, ix1 - ix0);
            const int ih = std::max(0, iy1 - iy0);
            const double inter = static_cast<double>(iw * ih);
            if (inter <= 0.0) return 0.0;
            const double uni = static_cast<double>(a.w * a.h + b.w * b.h) - inter;
            return (uni > 0.0) ? (inter / uni) : 0.0;
        };

        for (const auto& st : connected_components(bmerged.view())) {
            if (st.w < min_pw || st.w > max_pw || st.h < min_ph || st.h > max_ph) continue;
            int brn_px = 0;
            int cream_px = 0;
            int h_trans_cnt = 0;
            for (int yy = st.y; yy < st.y + st.h; ++yy) {
                const std::uint8_t* br = brown_mask.row(yy);
                const std::uint8_t* cr = cream_mask.row(yy);
                for (int xx = st.x; xx < st.x + st.w; ++xx) {
                    const bool bon = (br[xx] != 0);
                    if (bon) ++brn_px;
                    if (cr[xx] != 0) ++cream_px;
                    if (xx > st.x && bon != (br[xx - 1] != 0)) ++h_trans_cnt;
                }
            }
            const double area_d = static_cast<double>(std::max(1, st.w * st.h));
            const double brn_ratio = static_cast<double>(brn_px) / area_d;
            const double cream_ratio = static_cast<double>(cream_px) / area_d;
            const double h_trans = static_cast<double>(h_trans_cnt) / static_cast<double>(st.h);
            if (brn_px < min_brn_px || cream_ratio < 0.20 ||
                brn_ratio < 0.14 || brn_ratio > 0.72 || h_trans < 3.5) {
                continue;
            }
            const Rect cand{st.x, st.y, st.w, st.h};
            bool dup = false;
            for (const Rect& ex : plates) {
                if (rect_iou(ex, cand) >= 0.35) {
                    dup = true;
                    break;
                }
            }
            if (!dup) plates.push_back(cand);
        }
    }

    std::sort(plates.begin(), plates.end(), [](const Rect& a, const Rect& b) {
        return (a.y != b.y) ? (a.y < b.y) : (a.x < b.x);
    });
    return plates;
}

struct CharacterCubeAnchor {
    Vec2d center_xy{};
    Vec2d foot_xy{};
    Rect bbox{};
    double score = 0.0;
};

// 检测铭牌正下方棕/橙棕色 3D 角色体素「小方块」，供 player_hint 与精确落脚点锚定（剥离高亮橙色方向箭头防粘连）。
std::optional<CharacterCubeAnchor> detect_character_cube_below_plate(
    const pl_detail::HsvLabCache& cache,
    const Rect& plate,
    double scale) {
    const double scale720 = scale * (1080.0 / 720.0);
    const double ncx = plate.x + plate.w * 0.5;
    const double ref_h = std::max(14.0 * scale720, static_cast<double>(plate.h));
    const double cube_half_w = std::max({18.0 * scale720, ref_h * 0.90, plate.w * 0.35});
    const Rect cube_roi = Rect{
        static_cast<int>(std::floor(ncx - cube_half_w)),
        std::max(0, plate.bottom() + 1),
        static_cast<int>(std::ceil(2.0 * cube_half_w)),
        static_cast<int>(std::ceil(std::max(54.0 * scale720, ref_h * 3.10))),
    }.clamped(cache.w, cache.h);
    if (cube_roi.w < 6 || cube_roi.h < 6) return std::nullopt;

    const Rect bg_r = Rect{cube_roi.x - 16, cube_roi.y - 4, cube_roi.w + 32, cube_roi.h + 16}
                          .clamped(cache.w, cache.h);
    std::vector<std::uint8_t> bg_l, bg_a, bg_b;
    bg_l.reserve(static_cast<std::size_t>(bg_r.w * bg_r.h));
    bg_a.reserve(bg_l.capacity());
    bg_b.reserve(bg_l.capacity());
    for (int y = bg_r.y; y < bg_r.bottom(); ++y) {
        for (int x = bg_r.x; x < bg_r.right(); ++x) {
            if (x >= cube_roi.x && x < cube_roi.right() && y >= cube_roi.y && y < cube_roi.bottom()) continue;
            const std::size_t idx = cache.at(x, y);
            bg_l.push_back(cache.l_u8[idx]);
            bg_a.push_back(cache.a_u8[idx]);
            bg_b.push_back(cache.b_u8[idx]);
        }
    }
    if (bg_l.empty()) return std::nullopt;
    const double med_bl = pl_detail::median_u8(bg_l);
    const double med_ba = pl_detail::median_u8(bg_a);
    const double med_bb = pl_detail::median_u8(bg_b);

    Image cube_mask(cube_roi.w, cube_roi.h, PixelFormat::Gray8, 0);
    for (int y = 0; y < cube_roi.h; ++y) {
        std::uint8_t* cr = cube_mask.row(y);
        for (int x = 0; x < cube_roi.w; ++x) {
            const std::size_t idx = cache.at(cube_roi.x + x, cube_roi.y + y);
            const std::uint8_t hh = cache.h_u8[idx];
            const std::uint8_t ss = cache.s_u8[idx];
            const std::uint8_t vv = cache.v_u8[idx];
            const std::uint8_t aa = cache.a_u8[idx];
            const std::uint8_t bb = cache.b_u8[idx];
            const bool is_bright_arrow =
                ((hh <= 22 || hh >= 176) && ss >= 135 && vv >= 196 && aa >= 142 && bb >= 164);
            if (is_bright_arrow) continue;

            const bool is_tan_brown_cube =
                (hh >= 7 && hh <= 34 && ss >= 42 && ss <= 205 && vv >= 72 && vv <= 228 &&
                 aa >= 129 && bb >= 135);
            const double dl = static_cast<double>(cache.l_u8[idx]) - med_bl;
            const double da = static_cast<double>(aa) - med_ba;
            const double db = static_cast<double>(bb) - med_bb;
            const double de = std::sqrt(dl * dl + da * da + db * db);
            if (is_tan_brown_cube || (de >= 24.0 && vv >= 56 && vv <= 224)) {
                cr[x] = 255;
            }
        }
    }

    const int area_min = std::max(16, static_cast<int>(std::lround(20.0 * scale720 * scale720)));
    const int area_max = std::min(static_cast<int>(0.70 * cube_roi.w * cube_roi.h),
                                  std::max(800, static_cast<int>(std::lround(960.0 * scale720 * scale720))));
    std::optional<CharacterCubeAnchor> best;
    double best_sc = -1.0;

    for (const auto& st : connected_components(cube_mask.view())) {
        if (st.area < area_min || st.area > area_max || st.w < 4 || st.h < 4) continue;
        const double aspect = static_cast<double>(st.w) / static_cast<double>(st.h);
        if (aspect < 0.42 || aspect > 2.35) continue;
        const double fill = static_cast<double>(st.area) / static_cast<double>(st.w * st.h);
        if (fill < 0.42) continue;

        const double gx = cube_roi.x + st.x + st.w * 0.5;
        const double gy = cube_roi.y + st.y + st.h * 0.5;
        if (std::abs(gx - ncx) > std::max(15.0 * scale720, 1.10 * ref_h)) continue;

        int warm_px = 0;
        for (int yy = st.y; yy < st.y + st.h; ++yy) {
            const std::uint8_t* mr = cube_mask.row(yy);
            for (int xx = st.x; xx < st.x + st.w; ++xx) {
                if (mr[xx] == 0) continue;
                const std::size_t gidx = cache.at(cube_roi.x + xx, cube_roi.y + yy);
                if (cache.h_u8[gidx] >= 7 && cache.h_u8[gidx] <= 34 && cache.s_u8[gidx] >= 42 &&
                    cache.a_u8[gidx] >= 129 && cache.b_u8[gidx] >= 135) {
                    ++warm_px;
                }
            }
        }
        const double warm_ratio = static_cast<double>(warm_px) / static_cast<double>(std::max(1, st.area));
        if (warm_ratio < 0.25) continue;
        const double squareness = 1.0 / (1.0 + std::abs(std::log(aspect)));
        const double center_pen = 1.0 + std::abs(gx - ncx) / std::max(8.0, 0.5 * ref_h) +
                                  0.35 * std::abs(gy - (plate.bottom() + 1.35 * ref_h)) / std::max(10.0, ref_h);
        const double sc = fill * squareness * (0.45 + 0.95 * warm_ratio) / center_pen;
        if (sc > best_sc) {
            best_sc = sc;
            best = CharacterCubeAnchor{
                {gx, gy},
                {gx, cube_roi.y + st.y + 0.65 * st.h},
                {cube_roi.x + st.x, cube_roi.y + st.y, st.w, st.h},
                sc,
            };
        }
    }
    return best;
}

Image segment_orange_mask_in_roi(const ImageView& frame_bgr,
                                 const pl_detail::HsvLabCache& cache,
                                 const Rect& roi,
                                 int s_min,
                                 int v_min,
                                 int lab_a_min,
                                 double rg_ratio_min,
                                 int rb_diff_min) {
    Image mask(roi.w, roi.h, PixelFormat::Gray8, 0);
    for (int y = 0; y < roi.h; ++y) {
        const std::uint8_t* brow = frame_bgr.row(roi.y + y);
        std::uint8_t* mrow = mask.row(y);
        for (int x = 0; x < roi.w; ++x) {
            const int gx = roi.x + x;
            const std::size_t idx = cache.at(gx, roi.y + y);
            const std::uint8_t hh = cache.h_u8[idx];
            if (!(hh <= 21u || hh >= 176u)) continue;
            if (cache.s_u8[idx] < s_min || cache.v_u8[idx] < v_min || cache.a_u8[idx] < lab_a_min) continue;
            const std::uint8_t* p = brow + static_cast<std::size_t>(gx) * 3u;
            const double b = static_cast<double>(p[0]);
            const double g = static_cast<double>(p[1]);
            const double r = static_cast<double>(p[2]);
            if ((r - b) >= static_cast<double>(rb_diff_min) && r >= g * rg_ratio_min) {
                mrow[x] = 255;
            }
        }
    }
    return mask;
}

double measure_arrow_sharpness(const ImageView& lum_gray, const Rect& global_rect) {
    constexpr int kPad = 4;
    const int x1 = std::max(0, global_rect.x - kPad);
    const int y1 = std::max(0, global_rect.y - kPad);
    const int x2 = std::min(lum_gray.width(), global_rect.right() + kPad);
    const int y2 = std::min(lum_gray.height(), global_rect.bottom() + kPad);
    if (x2 - x1 < 6 || y2 - y1 < 6) return 0.0;

    double sum_mag = 0.0;
    double max_grad = 0.0;
    int cnt = 0;
    for (int y = y1; y < y2; ++y) {
        const int ym = std::max(y1, y - 1);
        const int yp = std::min(y2 - 1, y + 1);
        const std::uint8_t* rm = lum_gray.row(ym);
        const std::uint8_t* r0 = lum_gray.row(y);
        const std::uint8_t* rp = lum_gray.row(yp);
        for (int x = x1; x < x2; ++x) {
            const int xm = std::max(x1, x - 1);
            const int xp = std::min(x2 - 1, x + 1);
            const double gx = static_cast<double>(rm[xp] + 2 * r0[xp] + rp[xp]) -
                              static_cast<double>(rm[xm] + 2 * r0[xm] + rp[xm]);
            const double gy = static_cast<double>(rp[xm] + 2 * rp[x] + rp[xp]) -
                              static_cast<double>(rm[xm] + 2 * rm[x] + rm[xp]);
            const double mag = std::hypot(gx, gy);
            sum_mag += mag;
            max_grad = std::max(max_grad, mag);
            ++cnt;
        }
    }
    if (cnt <= 0) return 0.0;
    return ((sum_mag / static_cast<double>(cnt)) + max_grad * 0.15) * 0.25;
}

// PR #303 + PR #54 解析式 2x2 PCA + 双主轴标准化三阶矩偏度 (s1, s2) + player_hint 轨道射线消歧解算橙箭头方向。
std::optional<MapOrangeArrowInfo> extract_orange_arrow_component(
    const ImageView& lum_gray,
    const pl_detail::HsvLabCache& cache,
    const std::vector<Point>& local_pts,
    const Rect& local_bbox,
    int ox,
    int oy,
    double scale,
    std::optional<Vec2d> player_hint,
    bool strict,
    bool relaxed_blur) {
    const int area = static_cast<int>(local_pts.size());
    if (area < 10) return std::nullopt;

    // 展开像素四角顶点计算精确栅格凸包面积与旋转最小外接矩形填充率（对齐 OpenCV contourArea / minAreaRect）。
    std::vector<Vec2d> corners;
    corners.reserve(local_pts.size() * 4u);
    double sum_x = 0.0, sum_y = 0.0;
    double sum_h = 0.0, sum_s = 0.0, sum_v = 0.0, sum_a = 0.0;
    for (const Point& p : local_pts) {
        const double px = static_cast<double>(p.x);
        const double py = static_cast<double>(p.y);
        sum_x += px;
        sum_y += py;
        corners.push_back({px - 0.5, py - 0.5});
        corners.push_back({px + 0.5, py - 0.5});
        corners.push_back({px + 0.5, py + 0.5});
        corners.push_back({px - 0.5, py + 0.5});
        const std::size_t gidx = cache.at(ox + p.x, oy + p.y);
        sum_h += cache.h_u8[gidx];
        sum_s += cache.s_u8[gidx];
        sum_v += cache.v_u8[gidx];
        sum_a += cache.a_u8[gidx];
    }

    const std::vector<Vec2d> hull = compute_convex_hull(std::move(corners));
    const double hull_area = hull_polygon_area(hull);
    if (hull_area <= 1.0) return std::nullopt;

    const double solidity = std::min(1.0, static_cast<double>(area) / hull_area);
    const double min_sol = strict ? 0.78 : (relaxed_blur ? 0.63 : 0.68);
    if (solidity < min_sol) return std::nullopt;

    const double mar_area = min_area_rect_product(hull);
    const double rect_fill = static_cast<double>(area) / std::max(1.0, mar_area);
    const double max_rect_fill = strict ? 0.76 : (relaxed_blur ? 0.89 : 0.83);
    if (rect_fill > max_rect_fill) return std::nullopt;

    const double inv_n = 1.0 / static_cast<double>(area);
    const double mean_x = sum_x * inv_n;
    const double mean_y = sum_y * inv_n;
    double sxx = 0.0, syy = 0.0, sxy = 0.0;
    for (const Point& p : local_pts) {
        const double dx = static_cast<double>(p.x) - mean_x;
        const double dy = static_cast<double>(p.y) - mean_y;
        sxx += dx * dx;
        syy += dy * dy;
        sxy += dx * dy;
    }
    sxx *= inv_n;
    syy *= inv_n;
    sxy *= inv_n;

    const double trace = sxx + syy;
    const double det_term = std::hypot(sxx - syy, 2.0 * sxy);
    const double lam_max = std::max(1e-6, 0.5 * (trace + det_term));
    const double lam_min = std::max(1e-6, 0.5 * (trace - det_term));

    const double theta = 0.5 * std::atan2(2.0 * sxy, sxx - syy);
    const double u1x = std::cos(theta);
    const double u1y = std::sin(theta);
    const double u2x = -u1y;
    const double u2y = u1x;

    double p1_min = std::numeric_limits<double>::infinity();
    double p1_max = -std::numeric_limits<double>::infinity();
    double p2_min = std::numeric_limits<double>::infinity();
    double p2_max = -std::numeric_limits<double>::infinity();
    double m3_1 = 0.0;
    double m3_2 = 0.0;
    for (const Point& p : local_pts) {
        const double dx = static_cast<double>(p.x) - mean_x;
        const double dy = static_cast<double>(p.y) - mean_y;
        const double p1 = dx * u1x + dy * u1y;
        const double p2 = dx * u2x + dy * u2y;
        p1_min = std::min(p1_min, p1);
        p1_max = std::max(p1_max, p1);
        p2_min = std::min(p2_min, p2);
        p2_max = std::max(p2_max, p2);
        m3_1 += p1 * p1 * p1;
        m3_2 += p2 * p2 * p2;
    }
    const double span1 = p1_max - p1_min;
    const double span2 = p2_max - p2_min;
    const double min_span = std::min(span1, span2);
    const double max_span = std::max(span1, span2);
    if (min_span < 3.0 || max_span < 4.0 || (max_span / std::max(1e-6, min_span)) > 3.20) {
        return std::nullopt;
    }

    const double s1 = (m3_1 * inv_n) / std::max(1e-6, std::pow(lam_max, 1.5));
    const double s2 = (m3_2 * inv_n) / std::max(1e-6, std::pow(lam_min, 1.5));
    if (strict && std::max(std::abs(s1), std::abs(s2)) < 0.20) {
        return std::nullopt;
    }

    double fx = 0.0, fy = 0.0;
    if (std::abs(s1) >= std::abs(s2)) {
        fx = (s1 >= 0.0) ? u1x : -u1x;
        fy = (s1 >= 0.0) ? u1y : -u1y;
    } else {
        fx = (s2 >= 0.0) ? u2x : -u2x;
        fy = (s2 >= 0.0) ? u2y : -u2y;
    }

    const double cx = mean_x + static_cast<double>(ox);
    const double cy = mean_y + static_cast<double>(oy);
    const double anisotropy = (lam_max - lam_min) / std::max(1e-6, lam_max + lam_min);

    if (player_hint.has_value()) {
        const double vx = cx - player_hint->x;
        const double vy = cy - player_hint->y;
        const double vnorm = std::hypot(vx, vy);
        if (vnorm > 4.0 * scale) {
            const double ox_u = vx / vnorm;
            const double oy_u = vy / vnorm;
            double dot = fx * ox_u + fy * oy_u;
            if (dot < -0.25) {
                fx = -fx;
                fy = -fy;
                dot = -dot;
            }
            // 近等边退化 (b/h ≈ 2/sqrt(3) -> lam_max ≈ lam_min) 或边缘景深模糊导致偏度抖动时，用角色中心指向箭头的轨道射线解算航向。
            if (anisotropy < 0.12 || dot < 0.65) {
                fx = ox_u;
                fy = oy_u;
            }
        }
    }

    std::vector<double> proj_facing;
    proj_facing.reserve(local_pts.size());
    double pf_min = std::numeric_limits<double>::infinity();
    double pf_max = -std::numeric_limits<double>::infinity();
    double po_min = std::numeric_limits<double>::infinity();
    double po_max = -std::numeric_limits<double>::infinity();
    for (const Point& p : local_pts) {
        const double dx = static_cast<double>(p.x) - mean_x;
        const double dy = static_cast<double>(p.y) - mean_y;
        const double pf = dx * fx + dy * fy;
        const double po = dx * (-fy) + dy * fx;
        proj_facing.push_back(pf);
        pf_min = std::min(pf_min, pf);
        pf_max = std::max(pf_max, pf);
        po_min = std::min(po_min, po);
        po_max = std::max(po_max, po);
    }
    const double height_len = pf_max - pf_min;
    const double base_len = po_max - po_min;
    if (height_len < 3.0 || base_len < 3.0) return std::nullopt;

    std::vector<double> sorted_pf = proj_facing;
    const std::size_t tip_idx =
        std::min(sorted_pf.size() - 1u, static_cast<std::size_t>(sorted_pf.size() * 0.95));
    std::nth_element(sorted_pf.begin(), sorted_pf.begin() + static_cast<std::ptrdiff_t>(tip_idx), sorted_pf.end());
    const double tip_thr = sorted_pf[tip_idx];
    double tip_sx = 0.0, tip_sy = 0.0;
    int tip_cnt = 0;
    for (std::size_t i = 0; i < local_pts.size(); ++i) {
        if (proj_facing[i] >= tip_thr) {
            tip_sx += static_cast<double>(local_pts[i].x);
            tip_sy += static_cast<double>(local_pts[i].y);
            ++tip_cnt;
        }
    }
    const double tx = (tip_cnt > 0) ? (tip_sx / tip_cnt + ox) : cx;
    const double ty = (tip_cnt > 0) ? (tip_sy / tip_cnt + oy) : cy;

    const double mean_h = sum_h * inv_n;
    const double mean_s = sum_s * inv_n;
    const double mean_v = sum_v * inv_n;
    const double mean_lab_a = sum_a * inv_n;
    if (strict && mean_h > 16.0 && mean_h < 175.0) return std::nullopt;

    const Rect global_bbox{local_bbox.x + ox, local_bbox.y + oy, local_bbox.w, local_bbox.h};
    const double sharpness = measure_arrow_sharpness(lum_gray, global_bbox);
    const bool is_blurred = relaxed_blur || sharpness < 18.0 || mean_v < 78.0;

    const double sol_score = std::clamp((solidity - 0.65) / 0.30, 0.0, 1.0);
    const double sat_score = std::clamp((mean_s - 125.0) / 85.0, 0.0, 1.0);
    const double lab_score = std::clamp((mean_lab_a - 135.0) / 25.0, 0.0, 1.0);
    const double skew_score = std::clamp((std::max(std::abs(s1), std::abs(s2)) - 0.08) / 0.30, 0.0, 1.0);
    const double v_score = std::clamp((mean_v - 135.0) / 85.0, 0.0, 1.0);
    double conf = 0.25 * sol_score + 0.25 * sat_score + 0.25 * lab_score + 0.15 * skew_score + 0.10 * v_score;
    if (relaxed_blur) conf *= 0.80;

    MapOrangeArrowInfo info{};
    info.bbox = global_bbox;
    info.centroid = {cx, cy};
    info.tip = {tx, ty};
    info.facing_vec = {fx, fy};
    info.facing_angle_deg = std::atan2(fy, fx) * kRadToDeg;
    info.compass_heading_deg = compass_heading_from_vec(fx, fy);
    info.area = area;
    info.base_len = base_len;
    info.height_len = height_len;
    info.solidity = solidity;
    info.mean_h = mean_h;
    info.mean_s = mean_s;
    info.mean_v = mean_v;
    info.mean_lab_a = mean_lab_a;
    info.edge_sharpness = sharpness;
    info.is_blurred = is_blurred;
    info.confidence = conf;
    return info;
}

std::optional<MapOrangeArrowInfo> search_orange_in_mask(
    const ImageView& lum_gray,
    const pl_detail::HsvLabCache& cache,
    const ImageView& omask,
    int ox,
    int oy,
    double scale,
    std::optional<Vec2d> player_hint,
    bool strict,
    bool relaxed_blur) {
    const int rw = omask.width();
    const int rh = omask.height();
    // 兼容 720p 单测合成小三角 (area≈90..110 px -> 1080p 等效 200..250 px) 与最大放大实机大三角。
    const double min_a = std::max(14.0, (strict ? 180.0 : (relaxed_blur ? 72.0 : 95.0)) * scale * scale);
    const double max_a = std::max(1600.0, (strict ? 1800.0 : 2800.0) * scale * scale);

    std::vector<std::uint8_t> vis(static_cast<std::size_t>(rw) * static_cast<std::size_t>(rh), 0);
    std::vector<Point> pts;
    pts.reserve(256);

    std::optional<MapOrangeArrowInfo> best;
    double best_score = -1.0;

    for (int sy = 0; sy < rh; ++sy) {
        for (int sx = 0; sx < rw; ++sx) {
            const std::size_t sidx = static_cast<std::size_t>(sy) * static_cast<std::size_t>(rw) +
                                     static_cast<std::size_t>(sx);
            if (omask.row(sy)[sx] == 0 || vis[sidx] != 0) continue;
            vis[sidx] = 1;
            pts.clear();
            pts.push_back({sx, sy});
            int x0 = sx, x1 = sx, y0 = sy, y1 = sy;
            for (std::size_t head = 0; head < pts.size(); ++head) {
                const Point pt = pts[head];
                x0 = std::min(x0, pt.x);
                x1 = std::max(x1, pt.x);
                y0 = std::min(y0, pt.y);
                y1 = std::max(y1, pt.y);
                for (int d = 0; d < 8; ++d) {
                    const int nx = pt.x + pl_detail::kDx8[d];
                    const int ny = pt.y + pl_detail::kDy8[d];
                    if (nx < 0 || ny < 0 || nx >= rw || ny >= rh) continue;
                    const std::size_t nidx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(rw) +
                                             static_cast<std::size_t>(nx);
                    if (vis[nidx] == 0 && omask.row(ny)[nx] != 0) {
                        vis[nidx] = 1;
                        pts.push_back({nx, ny});
                    }
                }
            }
            const double area = static_cast<double>(pts.size());
            if (area < min_a || area > max_a) continue;

            const Rect lbbox{x0, y0, x1 - x0 + 1, y1 - y0 + 1};
            auto info = extract_orange_arrow_component(
                lum_gray, cache, pts, lbbox, ox, oy, scale, player_hint, strict, relaxed_blur);
            if (!info.has_value()) continue;

            double score = info->confidence;
            if (player_hint.has_value()) {
                const double dist = std::hypot(info->centroid.x - player_hint->x,
                                               info->centroid.y - player_hint->y);
                const double dist_score = std::max(0.0, 1.0 - dist / std::max(1.0, 65.0 * scale));
                score = 0.65 * info->confidence + 0.35 * dist_score;
                // PR #54 (commit 43f43a5)：角色头顶棕橙色方块帽恰好落在 player_hint 正中心且 Lab_a < 150，显式降权避免压过真实亮橙方向三角！
                if (dist < 10.0 * scale && info->mean_lab_a < 150.0) {
                    score *= 0.55;
                }
            }
            if (score > best_score) {
                best_score = score;
                best = std::move(info);
            }
        }
    }
    return best;
}

std::optional<MapOrangeArrowInfo> find_local_orange_arrow(
    const ImageView& frame_bgr,
    const ImageView& lum_gray,
    const pl_detail::HsvLabCache& cache,
    const Rect& plate,
    double scale,
    const std::optional<CharacterCubeAnchor>& cube_anchor) {
    const int w = frame_bgr.width();
    const int h = frame_bgr.height();
    const double pcx = plate.x + plate.w * 0.5;
    const double pcy = plate.y + plate.h * 0.5;
    const int dx_rad = std::max(static_cast<int>(std::lround(58.0 * scale)),
                                static_cast<int>(std::lround(plate.h * 3.1)));
    const int dy_min = static_cast<int>(std::lround(plate.h * 0.15));
    const int dy_max = std::max(static_cast<int>(std::lround(98.0 * scale)),
                                static_cast<int>(std::lround(plate.h * 4.8)));

    const int x1 = std::max(0, static_cast<int>(std::lround(pcx)) - dx_rad);
    const int x2 = std::min(w, static_cast<int>(std::lround(pcx)) + dx_rad);
    const int y1 = std::max(0, static_cast<int>(std::lround(pcy)) + dy_min);
    const int y2 = std::min(h, static_cast<int>(std::lround(pcy)) + dy_max);
    if (x2 - x1 < 8 || y2 - y1 < 8) return std::nullopt;

    const Rect roi{x1, y1, x2 - x1, y2 - y1};
    const Vec2d player_hint = cube_anchor.has_value()
                                  ? cube_anchor->center_xy
                                  : Vec2d{pcx, pcy + 47.0 * scale};

    const Image omask_raw = segment_orange_mask_in_roi(
        frame_bgr, cache, roi, /*s_min=*/138, /*v_min=*/40, /*lab_a_min=*/139,
        /*rg_ratio_min=*/1.36, /*rb_diff_min=*/38);
    if (auto found = search_orange_in_mask(lum_gray, cache, omask_raw.view(), x1, y1, scale,
                                           player_hint, /*strict=*/false, /*relaxed_blur=*/false);
        found.has_value()) {
        return found;
    }

    const int k_close = std::max(3, static_cast<int>(std::lround(3.0 * scale)) | 1);
    const Image closed = morph_close_rect(omask_raw.view(), k_close, k_close);
    if (auto found = search_orange_in_mask(lum_gray, cache, closed.view(), x1, y1, scale,
                                           player_hint, /*strict=*/false, /*relaxed_blur=*/false);
        found.has_value()) {
        return found;
    }

    const Image blur_mask = segment_orange_mask_in_roi(
        frame_bgr, cache, roi, /*s_min=*/105, /*v_min=*/35, /*lab_a_min=*/134,
        /*rg_ratio_min=*/1.24, /*rb_diff_min=*/26);
    return search_orange_in_mask(lum_gray, cache, blur_mask.view(), x1, y1, scale,
                                 player_hint, /*strict=*/false, /*relaxed_blur=*/true);
}

std::vector<MapOrangeArrowInfo> find_global_orange_arrows(
    const ImageView& frame_bgr,
    const ImageView& lum_gray,
    const pl_detail::HsvLabCache& cache,
    const ImageView& valid_mask,
    double scale) {
    const int w = frame_bgr.width();
    const int h = frame_bgr.height();
    Image omask = segment_orange_mask_in_roi(
        frame_bgr, cache, {0, 0, w, h}, /*s_min=*/170, /*v_min=*/40, /*lab_a_min=*/146,
        /*rg_ratio_min=*/1.36, /*rb_diff_min=*/38);
    for (int y = 0; y < h; ++y) {
        std::uint8_t* mr = omask.row(y);
        const std::uint8_t* vr = valid_mask.row(y);
        for (int x = 0; x < w; ++x) {
            if (vr[x] == 0) mr[x] = 0;
        }
    }

    const double min_a = std::max(20.0, 180.0 * scale * scale);
    const double max_a = std::max(1600.0, 1800.0 * scale * scale);
    std::vector<std::uint8_t> vis(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
    std::vector<Point> pts;
    pts.reserve(256);
    std::vector<MapOrangeArrowInfo> results;

    for (int sy = 0; sy < h; ++sy) {
        for (int sx = 0; sx < w; ++sx) {
            const std::size_t sidx = static_cast<std::size_t>(sy) * static_cast<std::size_t>(w) +
                                     static_cast<std::size_t>(sx);
            if (omask.row(sy)[sx] == 0 || vis[sidx] != 0) continue;
            vis[sidx] = 1;
            pts.clear();
            pts.push_back({sx, sy});
            int x0 = sx, x1 = sx, y0 = sy, y1 = sy;
            for (std::size_t head = 0; head < pts.size(); ++head) {
                const Point pt = pts[head];
                x0 = std::min(x0, pt.x);
                x1 = std::max(x1, pt.x);
                y0 = std::min(y0, pt.y);
                y1 = std::max(y1, pt.y);
                for (int d = 0; d < 8; ++d) {
                    const int nx = pt.x + pl_detail::kDx8[d];
                    const int ny = pt.y + pl_detail::kDy8[d];
                    if (nx < 0 || ny < 0 || nx >= w || ny >= h) continue;
                    const std::size_t nidx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) +
                                             static_cast<std::size_t>(nx);
                    if (vis[nidx] == 0 && omask.row(ny)[nx] != 0) {
                        vis[nidx] = 1;
                        pts.push_back({nx, ny});
                    }
                }
            }
            const double area = static_cast<double>(pts.size());
            if (area < min_a || area > max_a) continue;
            auto info = extract_orange_arrow_component(
                lum_gray, cache, pts, {x0, y0, x1 - x0 + 1, y1 - y0 + 1}, 0, 0, scale,
                std::nullopt, /*strict=*/true, /*relaxed_blur=*/false);
            if (info.has_value() && info->confidence >= 0.72) {
                results.push_back(std::move(*info));
            }
        }
    }
    return results;
}

Vec2d estimate_player_center_pos(const Rect& plate,
                                 const MapOrangeArrowInfo& orange,
                                 double scale,
                                 const std::optional<CharacterCubeAnchor>& cube_anchor) {
    if (cube_anchor.has_value() && cube_anchor->score >= 0.28) {
        return cube_anchor->foot_xy;
    }
    const double r_orbit = 0.56 * std::max(orange.base_len, orange.height_len);
    const double pa_x = orange.centroid.x - r_orbit * orange.facing_vec.x;
    const double pa_y = orange.centroid.y - r_orbit * orange.facing_vec.y;
    const double pp_x = plate.x + plate.w * 0.5;
    const double pp_y = plate.y + plate.h * 0.5 + 47.0 * scale;
    if (std::hypot(pa_x - pp_x, pa_y - pp_y) <= 18.0 * scale) {
        return {0.70 * pa_x + 0.30 * pp_x, 0.70 * pa_y + 0.30 * pp_y};
    }
    return {pa_x, pa_y};
}

// PR #303 + PR #54 (commits 43f43a5 / 5abb3f3) 离屏米白色边缘小三角检测（紧邻铭牌上/下/左/右）：
// 并入强暗角低亮度描边 (lum < 152) 防止边角 V<18 纯黑描边归零，利用相对铭牌四正方位 (◀ 名字 / 名字 ▶ / ▲ / ▼) 消除小栅格离散量化噪声。
std::optional<MapWhiteArrowInfo> find_local_white_arrow(
    const ImageView& lum_gray,
    const pl_detail::HsvLabCache& cache,
    const Rect& plate,
    double scale,
    const ImageView& valid_mask,
    const Rect& act) {
    const int w_img = lum_gray.width();
    const int h_img = lum_gray.height();
    const double pcx = plate.x + plate.w * 0.5;
    const double pcy = plate.y + plate.h * 0.5;

    const int pad_x = std::max(14, static_cast<int>(std::lround(48.0 * scale)));
    const int pad_y_top = std::max(14, static_cast<int>(std::lround(44.0 * scale)));
    const int pad_y_bot = std::max(18, static_cast<int>(std::lround(62.0 * scale)));
    const int rx0 = std::max(0, plate.x - pad_x);
    const int ry0 = std::max(0, plate.y - pad_y_top);
    const int rx1 = std::min(w_img, plate.right() + pad_x);
    const int ry1 = std::min(h_img, plate.bottom() + pad_y_bot);
    const int rw = rx1 - rx0;
    const int rh = ry1 - ry0;
    if (rw < 10 || rh < 10) return std::nullopt;

    Image white_mask(rw, rh, PixelFormat::Gray8, 0);
    Image stroke_mask(rw, rh, PixelFormat::Gray8, 0);
    for (int y = 0; y < rh; ++y) {
        const std::uint8_t* vr = valid_mask.row(ry0 + y);
        const std::uint8_t* lr = lum_gray.row(ry0 + y);
        std::uint8_t* wm = white_mask.row(y);
        std::uint8_t* sm = stroke_mask.row(y);
        for (int x = 0; x < rw; ++x) {
            const int gx = rx0 + x;
            const std::size_t idx = cache.at(gx, ry0 + y);
            const std::uint8_t hh = cache.h_u8[idx];
            const std::uint8_t ss = cache.s_u8[idx];
            const std::uint8_t vv = cache.v_u8[idx];
            const bool brown_stroke = (hh >= 4u && hh <= 32u && ss >= 35u && vv >= 18u && vv <= 145u);
            if (brown_stroke || lr[gx] < 152u) {
                sm[x] = 255;
            } else if (vr[gx] != 0 && ss <= 78u && vv >= 168u) {
                // 严格排除深色描边像素，防止冬季雪地背景跨描边与离屏白三角连通融合。
                wm[x] = 255;
            }
        }
    }

    // 挖掉铭牌自身矩形（外扩 2*scale），杜绝把文字笔画误当指示小三角。
    const int margin = std::max(1, static_cast<int>(std::lround(2.0 * scale)));
    const int ex0 = std::max(0, plate.x - rx0 - margin);
    const int ey0 = std::max(0, plate.y - ry0 - margin);
    const int ex1 = std::min(rw, plate.right() - rx0 + margin);
    const int ey1 = std::min(rh, plate.bottom() - ry0 + margin);
    for (int y = ey0; y < ey1; ++y) {
        std::uint8_t* wm = white_mask.row(y);
        for (int x = ex0; x < ex1; ++x) wm[x] = 0;
    }

    const double scale2 = scale * scale;
    const int min_a = std::max(7, static_cast<int>(std::lround(22.0 * scale2)));
    const int max_a = std::max(200, static_cast<int>(std::lround(1400.0 * scale2)));
    const Image k_ring = make_ellipse_kernel(5, 5);

    std::vector<std::uint8_t> vis(static_cast<std::size_t>(rw) * static_cast<std::size_t>(rh), 0);
    std::vector<Point> pts;
    pts.reserve(128);

    std::optional<MapWhiteArrowInfo> best;
    double best_score = 0.0;
    const double vp_cx = act.x + act.w * 0.5;
    const double vp_cy = act.y + act.h * 0.5;

    // 优先在未做闭运算的描边隔离掩膜上检出白三角（保住雪地上 1px 描边）；
    // 仅在无命中时再尝试闭运算兜底（且闭运算后仍强制挖回描边屏障）。
    auto scan_white_mask = [&](const Image& wmask) {
        std::fill(vis.begin(), vis.end(), 0);
        for (int sy = 0; sy < rh; ++sy) {
            for (int sx = 0; sx < rw; ++sx) {
                const std::size_t sidx = static_cast<std::size_t>(sy) * static_cast<std::size_t>(rw) +
                                         static_cast<std::size_t>(sx);
                if (wmask.row(sy)[sx] == 0 || vis[sidx] != 0) continue;
                vis[sidx] = 1;
                pts.clear();
                pts.push_back({sx, sy});
                int x0 = sx, x1 = sx, y0 = sy, y1 = sy;
                double sum_x = 0.0, sum_y = 0.0;
                for (std::size_t head = 0; head < pts.size(); ++head) {
                    const Point pt = pts[head];
                    x0 = std::min(x0, pt.x);
                    x1 = std::max(x1, pt.x);
                    y0 = std::min(y0, pt.y);
                    y1 = std::max(y1, pt.y);
                    sum_x += static_cast<double>(pt.x);
                    sum_y += static_cast<double>(pt.y);
                    for (int d = 0; d < 8; ++d) {
                        const int nx = pt.x + pl_detail::kDx8[d];
                        const int ny = pt.y + pl_detail::kDy8[d];
                        if (nx < 0 || ny < 0 || nx >= rw || ny >= rh) continue;
                        const std::size_t nidx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(rw) +
                                                 static_cast<std::size_t>(nx);
                        if (vis[nidx] == 0 && wmask.row(ny)[nx] != 0) {
                            vis[nidx] = 1;
                            pts.push_back({nx, ny});
                        }
                    }
                }
                const int area = static_cast<int>(pts.size());
                const int bw = x1 - x0 + 1;
                const int bh = y1 - y0 + 1;
                if (area < min_a || area > max_a || bw < 3 || bh < 3) continue;
                if (static_cast<double>(std::max(bw, bh)) / static_cast<double>(std::min(bw, bh)) > 2.6) continue;

                std::vector<Vec2d> corners;
                corners.reserve(pts.size() * 4u);
                for (const Point& pt : pts) {
                    const double px = static_cast<double>(pt.x);
                    const double py = static_cast<double>(pt.y);
                    corners.push_back({px - 0.5, py - 0.5});
                    corners.push_back({px + 0.5, py - 0.5});
                    corners.push_back({px + 0.5, py + 0.5});
                    corners.push_back({px - 0.5, py + 0.5});
                }
                const double hull_area = hull_polygon_area(compute_convex_hull(std::move(corners)));
                if (hull_area <= 1.0) continue;
                const double solidity = std::min(1.0, static_cast<double>(area) / hull_area);
                if (solidity < 0.52) continue;

                constexpr int kPad = 3;
                const int sx0 = std::max(0, x0 - kPad);
                const int sy0 = std::max(0, y0 - kPad);
                const int sx1 = std::min(rw, x1 + 1 + kPad);
                const int sy1 = std::min(rh, y1 + 1 + kPad);
                const int sw = sx1 - sx0;
                const int sh = sy1 - sy0;
                Image local_comp(sw, sh, PixelFormat::Gray8, 0);
                for (const Point& pt : pts) {
                    local_comp.row(pt.y - sy0)[pt.x - sx0] = 255;
                }
                const Image dilated = dilate_binary(local_comp.view(), k_ring.view(), 1);
                int ring_px = 0, stroke_hits = 0;
                for (int yy = 0; yy < sh; ++yy) {
                    const std::uint8_t* lc = local_comp.row(yy);
                    const std::uint8_t* dl = dilated.row(yy);
                    const std::uint8_t* sm = stroke_mask.row(sy0 + yy);
                    for (int xx = 0; xx < sw; ++xx) {
                        if (dl[xx] != 0 && lc[xx] == 0) {
                            ++ring_px;
                            if (sm[sx0 + xx] != 0) ++stroke_hits;
                        }
                    }
                }
                if (ring_px <= 0) continue;
                const double stroke_ratio = static_cast<double>(stroke_hits) / static_cast<double>(ring_px);
                if (stroke_ratio < 0.18) continue;

                const double cx_local = sum_x / static_cast<double>(area);
                const double cy_local = sum_y / static_cast<double>(area);
                const double gx = static_cast<double>(rx0) + cx_local;
                const double gy = static_cast<double>(ry0) + cy_local;

                const double rvx = gx - pcx;
                const double rvy = gy - pcy;
                const double rnorm = std::hypot(rvx, rvy);

                double vx = 0.0, vy = 0.0;
                if (gx >= plate.right() && std::abs(gy - pcy) <= plate.h * 0.95) {
                    vx = 1.0;
                    vy = 0.0;
                } else if (gx <= plate.x && std::abs(gy - pcy) <= plate.h * 0.95) {
                    vx = -1.0;
                    vy = 0.0;
                } else if (gy <= plate.y && std::abs(gx - pcx) <= plate.w * 0.65) {
                    vx = 0.0;
                    vy = -1.0;
                } else if (gy >= plate.bottom() && std::abs(gx - pcx) <= plate.w * 0.65) {
                    vx = 0.0;
                    vy = 1.0;
                } else {
                    const double inv_n = 1.0 / static_cast<double>(area);
                    double cxx = 0.0, cyy = 0.0, cxy = 0.0;
                    for (const Point& pt : pts) {
                        const double dx = static_cast<double>(pt.x) - cx_local;
                        const double dy = static_cast<double>(pt.y) - cy_local;
                        cxx += dx * dx;
                        cyy += dy * dy;
                        cxy += dx * dy;
                    }
                    cxx *= inv_n;
                    cyy *= inv_n;
                    cxy *= inv_n;
                    const double trace = cxx + cyy;
                    const double det_term = std::hypot(cxx - cyy, 2.0 * cxy);
                    const double lam_max = std::max(1e-6, 0.5 * (trace + det_term));
                    const double lam_min = std::max(1e-6, 0.5 * (trace - det_term));
                    const double theta = 0.5 * std::atan2(2.0 * cxy, cxx - cyy);
                    const double u1x = std::cos(theta), u1y = std::sin(theta);
                    const double u2x = -u1y, u2y = u1x;
                    double m3_1 = 0.0, m3_2 = 0.0;
                    for (const Point& pt : pts) {
                        const double dx = static_cast<double>(pt.x) - cx_local;
                        const double dy = static_cast<double>(pt.y) - cy_local;
                        const double p1 = dx * u1x + dy * u1y;
                        const double p2 = dx * u2x + dy * u2y;
                        m3_1 += p1 * p1 * p1;
                        m3_2 += p2 * p2 * p2;
                    }
                    const double s1 = (m3_1 * inv_n) / std::max(1e-6, std::pow(lam_max, 1.5));
                    const double s2 = (m3_2 * inv_n) / std::max(1e-6, std::pow(lam_min, 1.5));
                    if (area >= 24 && std::abs(s1) >= std::abs(s2) && std::abs(s1) >= 0.12) {
                        vx = (s1 > 0.0) ? u1x : -u1x;
                        vy = (s1 > 0.0) ? u1y : -u1y;
                    } else if (area >= 24 && std::abs(s2) >= 0.12) {
                        vx = (s2 > 0.0) ? u2x : -u2x;
                        vy = (s2 > 0.0) ? u2y : -u2y;
                    } else {
                        if (rnorm < 1e-3) continue;
                        vx = rvx / rnorm;
                        vy = rvy / rnorm;
                    }
                    if (rnorm > 2.0 && (vx * rvx + vy * rvy) < 0.0) {
                        vx = -vx;
                        vy = -vy;
                    }
                }

                const double out_x = gx - vp_cx;
                const double out_y = gy - vp_cy;
                const double out_norm = std::hypot(out_x, out_y);
                if (out_norm > 1.0 && ((vx * out_x + vy * out_y) / out_norm) < -0.25) {
                    vx = -vx;
                    vy = -vy;
                }

                const double dist = std::hypot(gx - pcx, gy - pcy);
                const double max_dist = std::max(48.0, 110.0 * scale);
                if (dist > max_dist) continue;
                const double prox = std::max(0.0, 1.0 - dist / max_dist);
                const double conf = std::min(
                    0.98, 0.35 + 0.30 * std::min(1.0, stroke_ratio / 0.55) + 0.20 * solidity + 0.15 * prox);
                if (conf > best_score) {
                    best_score = conf;
                    double ang = std::fmod(std::atan2(vy, vx) * kRadToDeg, 360.0);
                    if (ang < 0.0) ang += 360.0;
                    MapWhiteArrowInfo info{};
                    info.bbox = {rx0 + x0, ry0 + y0, bw, bh};
                    info.centroid = {gx, gy};
                    info.direction_vec = {vx, vy};
                    info.direction_angle_deg = ang;
                    info.cardinal_direction = angle_to_cardinal8(ang);
                    info.area = area;
                    info.solidity = solidity;
                    info.stroke_ratio = stroke_ratio;
                    info.confidence = conf;
                    best = std::move(info);
                }
            }
        }
    };

    scan_white_mask(white_mask);
    if (!best.has_value()) {
        Image closed_wm = morph_close_ellipse(white_mask.view(), 3, 3);
        for (int y = 0; y < rh; ++y) {
            std::uint8_t* cw = closed_wm.row(y);
            const std::uint8_t* sm = stroke_mask.row(y);
            for (int x = 0; x < rw; ++x) {
                if (sm[x] != 0) cw[x] = 0;
            }
        }
        scan_white_mask(closed_wm);
    }
    return best;
}

std::string read_nameplate_crop(const ImageView& frame_bgr,
                                const Rect& plate,
                                double scale,
                                const MapCropOcrReader& ocr_reader,
                                std::string_view planet_name) {
    if (!ocr_reader) return {};
    const int pad_x = std::max(6, static_cast<int>(std::lround(10.0 * scale)));
    const int pad_y = std::max(4, static_cast<int>(std::lround(8.0 * scale)));
    const Rect roi = Rect{plate.x - pad_x, plate.y - pad_y, plate.w + 2 * pad_x, plate.h + 2 * pad_y}
                         .clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.w < 8 || roi.h < 8) return {};
    const std::string raw = ocr_reader(frame_bgr, roi);
    return pl_detail::clean_name_token(raw, planet_name, /*allow_single_char=*/true);
}

std::optional<MapPlayerDetection> select_primary_detection(
    const std::vector<MapPlayerDetection>& detections,
    std::string_view target_name) {
    if (detections.empty()) return std::nullopt;
    const std::string clean_target = pl_detail::clean_name_token(target_name, {}, /*allow_single_char=*/true);
    if (!clean_target.empty()) {
        std::size_t best_idx = 0;
        double best_sim = -1.0;
        double best_sc = -1.0;
        bool any_named_candidate = false;
        for (std::size_t i = 0; i < detections.size(); ++i) {
            if (!detections[i].name_text.empty()) any_named_candidate = true;
            const double sim = pl_detail::fuzzy_name_sim(detections[i].name_text, clean_target);
            const double sc = detections[i].confidence +
                              (detections[i].state == MapPlayerLocateState::InView ? 0.08 : 0.0);
            if (sim > best_sim + 1e-6 || (std::abs(sim - best_sim) <= 1e-6 && sc > best_sc)) {
                best_sim = sim;
                best_sc = sc;
                best_idx = i;
            }
        }
        if (best_sim >= 0.45) {
            MapPlayerDetection chosen = detections[best_idx];
            chosen.identity_confirmed = true;
            return chosen;
        }
        // 防雷分流：
        // - 显式异名冲突（检出他人名牌）或多候选无法确证身份 -> 强制拒识，绝不锁他人；
        // - 单候选且无异名冲突（单人岛偶发名牌遮挡/OCR 漏识或 global_orange_fallback）->
        //   允许降级返回用于引导，但标记 identity_confirmed=false，禁止写入持久化 calibration.json。
        if (any_named_candidate || detections.size() >= 2u) {
            return std::nullopt;
        }
        MapPlayerDetection fallback = detections.front();
        fallback.identity_confirmed = false;
        return fallback;
    }

    auto rank_det = [](const MapPlayerDetection& d) {
        const int in_view = (d.state == MapPlayerLocateState::InView) ? 1 : 0;
        const int sharp = (d.orange_arrow.has_value() && !d.orange_arrow->is_blurred) ? 1 : 0;
        return std::tuple<int, int, double>{in_view, sharp, d.confidence};
    };
    return *std::max_element(detections.begin(), detections.end(),
                             [&](const MapPlayerDetection& a, const MapPlayerDetection& b) {
                                 return rank_det(a) < rank_det(b);
                             });
}

} // namespace

std::string angle_to_cardinal8(double angle_deg) {
    double mod = std::fmod(angle_deg, 360.0);
    if (mod < 0.0) mod += 360.0;
    const int idx = static_cast<int>(std::lround(mod / 45.0)) % 8;
    return std::string(kCardinal8Labels[static_cast<std::size_t>(idx)]);
}

double compass_heading_from_vec(double vx, double vy) {
    double deg = std::fmod(std::atan2(vx, -vy) * kRadToDeg, 360.0);
    if (deg < 0.0) deg += 360.0;
    return deg;
}

Vec2d to_normalized_1280x720(Vec2d pos, int frame_width, int frame_height, Rect active_rect) {
    if (active_rect.empty()) {
        active_rect = {0, 0, std::max(1, frame_width), std::max(1, frame_height)};
    }
    const double nx = (pos.x - static_cast<double>(active_rect.x)) * 1280.0 /
                      static_cast<double>(std::max(1, active_rect.w));
    const double ny = (pos.y - static_cast<double>(active_rect.y)) * 720.0 /
                      static_cast<double>(std::max(1, active_rect.h));
    return {nx, ny};
}

MapPlayerLocateFrameResult locate_map_player(
    const ImageView& frame_bgr,
    std::string_view target_name,
    const MapCropOcrReader& ocr_reader,
    bool enable_global_fallback,
    std::optional<bool> apply_hud_mask,
    std::string_view planet_name) {
    MapPlayerLocateFrameResult out{};
    if (frame_bgr.empty() || frame_bgr.width() < 64 || frame_bgr.height() < 64) {
        return out;
    }

    Image owned;
    ImageView view = frame_bgr;
    if (frame_bgr.channels() != 3) {
        owned = to_bgr24(frame_bgr);
        view = owned.view();
    }

    const int w = view.width();
    const int h = view.height();
    out.frame_width = w;
    out.frame_height = h;

    bool is_full = false;
    const Rect act = pl_detail::active_16_9_frame_rect(view, apply_hud_mask, &is_full);
    const double scale = is_full
                             ? (static_cast<double>(act.h) / kMapLocatorRefHeight)
                             : std::max(0.35, static_cast<double>(h) / 597.0);

    const Image valid_mask = build_valid_hud_mask(w, h, act, is_full);
    const Image lum_gray = to_gray8(view);
    const pl_detail::HsvLabCache cache = pl_detail::HsvLabCache::build(view);

    const std::vector<Rect> plates = detect_nameplate_candidates(
        view, valid_mask.view(), lum_gray.view(), cache, scale);
    out.candidate_plate_count = static_cast<int>(plates.size());

    std::vector<MapPlayerDetection> detections;
    detections.reserve(plates.size() + 2u);

    for (const Rect& plate : plates) {
        const auto cube_anchor = detect_character_cube_below_plate(cache, plate, scale);
        if (auto orange = find_local_orange_arrow(view, lum_gray.view(), cache, plate, scale, cube_anchor);
            orange.has_value()) {
            const Vec2d pos = estimate_player_center_pos(plate, *orange, scale, cube_anchor);
            MapPlayerDetection det{};
            det.state = MapPlayerLocateState::InView;
            det.player_pos = pos;
            det.nameplate_bbox = plate;
            det.name_text = read_nameplate_crop(view, plate, scale, ocr_reader, planet_name);
            det.orange_arrow = std::move(*orange);
            det.confidence = det.orange_arrow->confidence;
            det.source = "nameplate_anchor";
            det.is_near_viewport_edge = is_near_edge_in_act(pos, act);
            det.has_character_cube = cube_anchor.has_value();
            detections.push_back(std::move(det));
            continue;
        }

        if (auto white = find_local_white_arrow(lum_gray.view(), cache, plate, scale, valid_mask.view(), act);
            white.has_value()) {
            MapPlayerDetection det{};
            det.state = MapPlayerLocateState::OffScreen;
            det.player_pos = white->centroid;
            det.nameplate_bbox = plate;
            det.name_text = read_nameplate_crop(view, plate, scale, ocr_reader, planet_name);
            det.white_arrow = std::move(*white);
            det.confidence = det.white_arrow->confidence;
            det.source = "white_arrow_edge";
            det.is_near_viewport_edge = true;
            detections.push_back(std::move(det));
        }
    }

    if (detections.empty() && enable_global_fallback) {
        for (auto& orange : find_global_orange_arrows(view, lum_gray.view(), cache, valid_mask.view(), scale)) {
            const double r_orbit = 0.56 * std::max(orange.base_len, orange.height_len);
            const Vec2d pos{
                orange.centroid.x - r_orbit * orange.facing_vec.x,
                orange.centroid.y - r_orbit * orange.facing_vec.y,
            };
            MapPlayerDetection det{};
            det.state = MapPlayerLocateState::InView;
            det.player_pos = pos;
            det.confidence = orange.confidence * 0.92;
            det.orange_arrow = std::move(orange);
            det.source = "global_orange_fallback";
            det.is_near_viewport_edge = is_near_edge_in_act(pos, act);
            detections.push_back(std::move(det));
        }
    }

    out.primary = select_primary_detection(detections, target_name);
    out.state = out.primary.has_value() ? out.primary->state : MapPlayerLocateState::NotFound;
    out.all_detections = std::move(detections);
    return out;
}

std::pair<std::string, double> choose_pan_axis(
    double ex,
    double ey,
    const std::map<std::string, bool>& stalled,
    std::string_view last_dir,
    double threshold_x,
    double threshold_y,
    double alt_floor) {
    const std::string h_dir = (ex > 0.0) ? "east" : "west";
    const std::string v_dir = (ey > 0.0) ? "south" : "north";
    const double ax = std::abs(ex);
    const double ay = std::abs(ey);

    const auto is_stalled = [&](const std::string& d) {
        const auto it = stalled.find(d);
        return it != stalled.end() && it->second;
    };
    const bool can_h = (ax >= threshold_x) && !is_stalled(h_dir);
    const bool can_v = (ay >= threshold_y) && !is_stalled(v_dir);

    if (!can_h && !can_v) return {{}, 0.0};
    if (can_h && !can_v) return {h_dir, ax};
    if (can_v && !can_h) return {v_dir, ay};

    if ((last_dir == "east" || last_dir == "west") && ay >= alt_floor) return {v_dir, ay};
    if ((last_dir == "north" || last_dir == "south") && ax >= alt_floor) return {h_dir, ax};
    return (ax >= ay) ? std::make_pair(h_dir, ax) : std::make_pair(v_dir, ay);
}

MapPanPlan plan_pan_direction(
    const MapPlayerLocateFrameResult& result,
    const std::map<std::string, bool>& stalled,
    std::string_view last_dir,
    int not_found_step) {
    const int fw = std::max(1, result.frame_width);
    const int fh = std::max(1, result.frame_height);
    const double res_mul = (fw >= 2200 || fh >= 1300) ? 1.0 : 1.45;

    // 自动处理 1600x720 超宽屏两侧黑边，使居中目标锚定在中央 16:9 活跃视口。
    double act_x = 0.0;
    double act_w = static_cast<double>(fw);
    if (static_cast<double>(fw) / static_cast<double>(fh) > 1.85) {
        act_w = static_cast<double>(fh) * (16.0 / 9.0);
        act_x = 0.5 * (static_cast<double>(fw) - act_w);
    }

    if (result.state == MapPlayerLocateState::InView && result.primary.has_value()) {
        const auto& det = *result.primary;
        const double nx = (det.player_pos.x - act_x) / std::max(1.0, act_w);
        const double ny = det.player_pos.y / static_cast<double>(fh);
        const double ex = nx - kMapTargetCenterX;
        const double ey = ny - kMapTargetCenterY;
        const bool is_blurred = det.orange_arrow.has_value() && det.orange_arrow->is_blurred;
        const double tol_x = is_blurred ? kMapBlurTolX : kMapClearTolX;
        const double tol_y = is_blurred ? kMapBlurTolY : kMapClearTolY;

        if (std::abs(ex) <= tol_x && std::abs(ey) <= tol_y && !is_blurred) {
            return {{}, 0, "centered_clear"};
        }
        if (std::abs(ex) <= tol_x && std::abs(ey) <= tol_y && is_blurred) {
            const auto [dir, err] = choose_pan_axis(ex, ey, stalled, last_dir, 0.05, 0.05, 0.05);
            if (dir.empty()) return {{}, 0, "centered_blurred_boundary"};
            const int hold_ms = static_cast<int>(std::lround(
                std::clamp(err * 340.0 * res_mul, 65.0 * res_mul, 240.0 * res_mul)));
            return {dir, hold_ms, "deblur_center"};
        }

        const auto [dir, err] = choose_pan_axis(ex, ey, stalled, last_dir, tol_x * 0.5, tol_y * 0.5, 0.08);
        if (dir.empty()) return {{}, 0, "boundary_stalled"};
        const int hold_ms = static_cast<int>(std::lround(
            std::clamp(err * 340.0 * res_mul, 65.0 * res_mul, 240.0 * res_mul)));
        return {dir, hold_ms, "center_player"};
    }

    if (result.state == MapPlayerLocateState::OffScreen && result.primary.has_value()) {
        const auto& det = *result.primary;
        const double nx = (det.player_pos.x - act_x) / std::max(1.0, act_w);
        const double ny = det.player_pos.y / static_cast<double>(fh);
        const double ex = nx - kMapTargetCenterX;
        const double ey = ny - kMapTargetCenterY;
        const Vec2d v = det.white_arrow.has_value() ? det.white_arrow->direction_vec : Vec2d{0.0, 0.0};
        const double pull_x = v.x * 0.70 + std::clamp(ex * 1.8, -1.0, 1.0) * 0.65;
        const double pull_y = v.y * 0.70 + std::clamp(ey * 1.8, -1.0, 1.0) * 0.65;

        auto [dir, err] = choose_pan_axis(pull_x, pull_y, stalled, last_dir, 0.28, 0.28, 0.14);
        if (dir.empty()) {
            std::tie(dir, err) = choose_pan_axis(pull_x, pull_y, stalled, last_dir, 0.10, 0.10, 0.10);
        }
        if (dir.empty()) return {{}, 0, "off_screen_boundary_stalled"};
        return {dir, static_cast<int>(std::lround(240.0 * res_mul)), "pull_off_screen"};
    }

    // 螺旋外扩扫图，避免首两步 south->north 立即折返原点空耗定位预算。
    static constexpr std::array<const char*, 11> kSweepPlan = {{
        "south", "east", "north", "north", "west", "west", "south", "south", "east", "east", "south",
    }};
    const int start_idx = std::max(0, not_found_step) % static_cast<int>(kSweepPlan.size());
    for (std::size_t off = 0; off < kSweepPlan.size(); ++off) {
        const std::string cand = kSweepPlan[(static_cast<std::size_t>(start_idx) + off) % kSweepPlan.size()];
        const auto it = stalled.find(cand);
        if (it == stalled.end() || !it->second) {
            return {cand, static_cast<int>(std::lround(260.0 * res_mul)), "not_found_sweep"};
        }
    }
    return {{}, 0, "sweep_all_stalled"};
}

double compute_safe_map_mad(const ImageView& frame_a, const ImageView& frame_b) {
    if (frame_a.empty() || frame_b.empty()) return 0.0;
    if (frame_a.width() != frame_b.width() || frame_a.height() != frame_b.height() ||
        frame_a.channels() < 3 || frame_b.channels() < 3) {
        return 255.0;
    }
    const Rect act = pl_detail::active_16_9_frame_rect(frame_a, std::nullopt, nullptr);
    const int x0 = std::clamp(act.x + static_cast<int>(std::lround(kSafeMapRect.x0 * act.w)), 0, frame_a.width());
    const int y0 = std::clamp(act.y + static_cast<int>(std::lround(kSafeMapRect.y0 * act.h)), 0, frame_a.height());
    const int x1 = std::clamp(act.x + static_cast<int>(std::lround(kSafeMapRect.x1 * act.w)), x0, frame_a.width());
    const int y1 = std::clamp(act.y + static_cast<int>(std::lround(kSafeMapRect.y1 * act.h)), y0, frame_a.height());
    if (x1 <= x0 || y1 <= y0) return 0.0;

    long long sum = 0;
    long long cnt = 0;
    for (int y = y0; y < y1; ++y) {
        const std::uint8_t* ra = frame_a.row(y);
        const std::uint8_t* rb = frame_b.row(y);
        for (int x = x0; x < x1; ++x) {
            const std::uint8_t* pa = ra + static_cast<std::size_t>(x) * static_cast<std::size_t>(frame_a.channels());
            const std::uint8_t* pb = rb + static_cast<std::size_t>(x) * static_cast<std::size_t>(frame_b.channels());
            sum += std::abs(static_cast<int>(pa[0]) - static_cast<int>(pb[0])) +
                   std::abs(static_cast<int>(pa[1]) - static_cast<int>(pb[1])) +
                   std::abs(static_cast<int>(pa[2]) - static_cast<int>(pb[2]));
            cnt += 3;
        }
    }
    return (cnt > 0) ? (static_cast<double>(sum) / static_cast<double>(cnt)) : 0.0;
}

MapPlayerLocateSummary locate_player_on_map_closed_loop(
    TaskContext& ctx,
    std::string_view target_name,
    int max_steps,
    bool ensure_map_open,
    bool close_on_finish,
    bool enable_ocr,
    double settle_s,
    bool zoom_max_after_found,
    std::string_view planet_name,
    double deadline_s) {
    MapPlayerLocateSummary summary{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        summary.message = "TaskContext missing required dependencies.";
        return summary;
    }

    const double t0 = ctx.clock->now_s();
    max_steps = std::max(1, max_steps);
    auto is_timed_out = [&]() -> bool {
        return deadline_s > 0.0 && ctx.clock->now_s() >= deadline_s;
    };

    if (ensure_map_open) {
        if (!open_mobile_map(ctx, 1.85)) {
            summary.message = "Failed to open M-map.";
            summary.elapsed_seconds = ctx.clock->now_s() - t0;
            return summary;
        }
    }
    MapOverlayGuard map_guard(ctx, close_on_finish);
    if (is_timed_out()) {
        summary.elapsed_seconds = ctx.clock->now_s() - t0;
        summary.message = "timeout";
        return summary;
    }

    MapCropOcrReader ocr_reader;
    if ((enable_ocr || !target_name.empty()) && ctx.ocr != nullptr) {
        ocr_reader = [&ctx](const ImageView& fr, const Rect& roi) -> std::string {
            std::string joined;
            for (const auto& h : ctx.ocr->recognize(fr, roi.clamped(fr.width(), fr.height()))) {
                joined += h.text;
            }
            return joined;
        };
    }

    auto pan_mobile_map = [&](const std::string& direction, int hold_ms) {
        const int fw = ctx.mapper->frame_width();
        const int fh = ctx.mapper->frame_height();
        const double ratio = std::clamp(static_cast<double>(hold_ms) / 340.0, 0.12, 0.48);
        Vec2d dir_xy{0.0, 0.0};
        if (direction == "east") dir_xy = {1.0, 0.0};
        else if (direction == "west") dir_xy = {-1.0, 0.0};
        else if (direction == "south") dir_xy = {0.0, 1.0};
        else if (direction == "north") dir_xy = {0.0, -1.0};
        const MapSwipeCmd sw = compute_offscreen_follow_swipe(dir_xy, fw, fh, ratio, ratio * 0.85);
        const int dur_ms = std::max(200, hold_ms);
        swipe_controlled_no_inertia(
            ctx, sw.from.x, sw.from.y, sw.to.x, sw.to.y, dur_ms, 10, 0.07, 340, is_timed_out);
    };

    auto opposite_dir = [](const std::string& d) -> std::string {
        if (d == "north") return "south";
        if (d == "south") return "north";
        if (d == "east") return "west";
        if (d == "west") return "east";
        return {};
    };

    std::map<std::string, bool> stalled;
    std::map<std::string, int> stall_hits;
    std::string last_dir;
    MapPlayerLocateState prev_state = MapPlayerLocateState::NotFound;
    int sweep_cursor = 0;
    int reversal_damp = 0;
    bool saw_offscreen_south = false;
    int offscreen_south_pans = 0;
    int pan_steps = 0;
    bool reached_boundary = false;
    bool zoomed_to_max = false;
    bool allow_one_post_zoom_cap = false;
    Image last_frame;
    Image pending_frame;
    MapPlayerLocateFrameResult last_result{};

    for (int step = 0; step < max_steps + 7; ++step) {
        if (ctx.should_stop() || (is_timed_out() && !allow_one_post_zoom_cap)) {
            summary.succeeded = false;
            summary.final_state = last_result.state;
            summary.detection = last_result.primary;
            summary.pan_steps = pan_steps;
            summary.elapsed_seconds = ctx.clock->now_s() - t0;
            summary.reached_boundary = reached_boundary;
            summary.frame = std::move(last_frame);
            summary.message = ctx.should_stop() ? "Task stopped by user." : "timeout";
            break;
        }
        allow_one_post_zoom_cap = false;

        if (!pending_frame.empty()) {
            last_frame = std::move(pending_frame);
        } else {
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) break;
            last_frame = std::move(cap.value);
        }
        if (is_timed_out() && !zoomed_to_max) {
            summary.succeeded = false;
            summary.final_state = last_result.state;
            summary.detection = last_result.primary;
            summary.pan_steps = pan_steps;
            summary.elapsed_seconds = ctx.clock->now_s() - t0;
            summary.reached_boundary = reached_boundary;
            summary.frame = std::move(last_frame);
            summary.message = "timeout";
            break;
        }
        last_result = locate_map_player(last_frame.view(), target_name, ocr_reader, true, std::nullopt, planet_name);

        if (last_result.state == MapPlayerLocateState::OffScreen && last_result.primary.has_value() &&
            !zoomed_to_max) {
            const Rect act_s = pl_detail::active_16_9_frame_rect(last_frame.view(), std::nullopt, nullptr);
            const double ny_s = (last_result.primary->player_pos.y - static_cast<double>(act_s.y)) /
                                static_cast<double>(std::max(1, act_s.h));
            const bool arrow_south = last_result.primary->white_arrow.has_value() &&
                                     last_result.primary->white_arrow->direction_vec.y > 0.45;
            if (ny_s >= 0.58 || arrow_south) {
                saw_offscreen_south = true;
                offscreen_south_pans = 0;
            }
        } else if (last_result.state == MapPlayerLocateState::InView) {
            saw_offscreen_south = false;
            offscreen_south_pans = 0;
        }

        // 宽视野南岸在向南拖图 1~2 次后角色易沉入底部友邻头像栏背后导致离屏箭头被隐藏；
        // 直接切最大平面倍率让南岸升回头像栏上方继续闭环定位，避免盲扫 spiral 超时。
        if (zoom_max_after_found && !zoomed_to_max && saw_offscreen_south &&
            last_result.state == MapPlayerLocateState::NotFound && offscreen_south_pans <= 2) {
            if (!ensure_max_map_zoom(ctx, deadline_s)) {
                summary.succeeded = false;
                summary.final_state = last_result.state;
                summary.detection = last_result.primary;
                summary.pan_steps = pan_steps;
                summary.elapsed_seconds = ctx.clock->now_s() - t0;
                summary.reached_boundary = reached_boundary;
                summary.frame = last_frame.clone();
                summary.message = is_timed_out()
                                      ? "timeout"
                                      : (ctx.should_stop() ? "Task stopped by user." : "zoom_max_failed");
                return summary;
            }
            zoomed_to_max = true;
            allow_one_post_zoom_cap = true;
            saw_offscreen_south = false;
            offscreen_south_pans = 0;
            prev_state = MapPlayerLocateState::NotFound;
            reversal_damp = 0;
            stalled.clear();
            stall_hits.clear();
            last_dir.clear();
            pending_frame = Image{};
            continue;
        }

        MapPanPlan plan{};
        const std::string opp_last = opposite_dir(last_dir);
        const bool opp_stalled = opp_last.empty() || stalled[opp_last];
        if (last_result.state == MapPlayerLocateState::NotFound &&
            prev_state != MapPlayerLocateState::NotFound && !opp_stalled) {
            // 上一拍刚看到角色，本拍滑出视野：先短步回拉反向避免重置回 kSweepPlan[0]="south" 越拖越远。
            plan = {opp_last, 150, "recover_overshoot"};
        } else {
            plan = plan_pan_direction(last_result, stalled, last_dir, sweep_cursor);
            if (last_result.state == MapPlayerLocateState::NotFound && !plan.direction.empty()) {
                ++sweep_cursor;
                reversal_damp = 0;
            } else if (!plan.direction.empty() && !opp_last.empty() && plan.direction == opp_last) {
                // 离屏/居中来回反向过冲时按二分法指数衰减拖图步长，防止固定大步长在角色两侧无限振荡超时。
                reversal_damp = std::min(3, reversal_damp + 1);
                plan.hold_ms = std::max(75, plan.hold_ms >> reversal_damp);
            } else if (!plan.direction.empty() && plan.direction != last_dir) {
                reversal_damp = 0;
            }
        }
        prev_state = last_result.state;
        // PR #54 快速居中：宽视野仅需拉入安全内框 [0.18..0.82]x[0.16..0.60] 即可放心放大 8 档 '+'（防止海岸边缘反复拖图超时）；
        // 最大平面倍率下 register_grid_player 全屏配准高达 ncc=0.94+，未贴 HUD 或临近超时预算时即可直接返回配准。
        if (zoom_max_after_found && last_result.state == MapPlayerLocateState::InView &&
            last_result.primary.has_value() && !last_frame.empty()) {
            const Rect act = pl_detail::active_16_9_frame_rect(last_frame.view(), std::nullopt, nullptr);
            const double nx = (last_result.primary->player_pos.x - static_cast<double>(act.x)) /
                              static_cast<double>(std::max(1, act.w));
            const double ny = (last_result.primary->player_pos.y - static_cast<double>(act.y)) /
                              static_cast<double>(std::max(1, act.h));
            const bool is_blurred =
                last_result.primary->orange_arrow.has_value() && last_result.primary->orange_arrow->is_blurred;
            const bool in_bottom_left_hud = (nx < 0.42 && ny > 0.76);
            const bool in_top_right_hud = (nx > 0.88 && ny < 0.27);
            const bool near_deadline =
                (deadline_s > 0.0 && (deadline_s - ctx.clock->now_s()) <= 2.2) || (pan_steps >= 4);
            if (!zoomed_to_max && nx >= 0.18 && nx <= 0.82 && ny >= 0.16 && ny <= 0.60) {
                plan = {{}, 0, "ready_for_zoom_max"};
            } else if (zoomed_to_max && !is_blurred && !in_bottom_left_hud && !in_top_right_hud &&
                       nx >= 0.12 && nx <= 0.88 && ny >= 0.12 && ny <= 0.78) {
                // 最大平面倍率全屏配准在非 HUD 遮挡区均高达 ncc=0.94+，南岸边缘（ny<=0.78）无需反复撞边界超时。
                plan = {{}, 0, "in_view_max_zoom_fast"};
            } else if (zoomed_to_max && (near_deadline || reached_boundary) &&
                       (!is_blurred || last_result.primary->identity_confirmed) &&
                       (target_name.empty() || last_result.primary->identity_confirmed) &&
                       nx >= 0.06 && nx <= 0.94 && ny >= 0.08 && ny <= 0.86) {
                plan = {{}, 0, "in_view_max_zoom_budget"};
            }
        }
        const int eff_limit = max_steps + (zoomed_to_max ? 6 : 0);

        if (plan.direction.empty() || step >= eff_limit) {
            const bool succeeded =
                (last_result.state == MapPlayerLocateState::InView && last_result.primary.has_value());
            // PR #54 (commit 43f43a5)：先在宽视野下找到并居中角色，再放大至最大平面倍率做二次微调，彻底避开球面畸变与盲搜！
            // NAV-15：显式检查 ensure_max_map_zoom 返回值与统一超时截止，失败绝不假报最大倍率定位成功。
            if (succeeded && zoom_max_after_found && !zoomed_to_max) {
                if (!ensure_max_map_zoom(ctx, deadline_s)) {
                    summary.succeeded = false;
                    summary.final_state = last_result.state;
                    summary.detection = last_result.primary;
                    summary.pan_steps = pan_steps;
                    summary.elapsed_seconds = ctx.clock->now_s() - t0;
                    summary.reached_boundary = reached_boundary;
                    summary.frame = last_frame.clone();
                    summary.message = is_timed_out()
                                          ? "timeout"
                                          : (ctx.should_stop() ? "Task stopped by user." : "zoom_max_failed");
                    return summary;
                }
                zoomed_to_max = true;
                allow_one_post_zoom_cap = true;
                reversal_damp = 0;
                stalled.clear();
                stall_hits.clear();
                last_dir.clear();
                pending_frame = Image{};
                continue;
            }
            if (plan.reason == "boundary_stalled" || plan.reason == "centered_blurred_boundary" ||
                plan.reason == "off_screen_boundary_stalled" || plan.reason == "sweep_all_stalled") {
                reached_boundary = true;
            }
            summary.succeeded = succeeded;
            summary.final_state = last_result.state;
            summary.detection = last_result.primary;
            summary.pan_steps = pan_steps;
            summary.elapsed_seconds = ctx.clock->now_s() - t0;
            summary.reached_boundary = reached_boundary;
            summary.frame = last_frame.clone();
            summary.message = plan.reason;
            return summary;
        }

        if (is_timed_out()) {
            summary.succeeded = false;
            summary.final_state = last_result.state;
            summary.detection = last_result.primary;
            summary.pan_steps = pan_steps;
            summary.elapsed_seconds = ctx.clock->now_s() - t0;
            summary.reached_boundary = reached_boundary;
            summary.frame = std::move(last_frame);
            summary.message = "timeout";
            break;
        }
        const Image before_pan = last_frame.clone();
        pan_mobile_map(plan.direction, plan.hold_ms);
        ++pan_steps;
        if (saw_offscreen_south && plan.direction == "south") {
            ++offscreen_south_pans;
        }
        last_dir = plan.direction;
        if (settle_s > 0.0) {
            const double target_dl = ctx.clock->now_s() + settle_s;
            const double dl = (deadline_s > 0.0) ? std::min(target_dl, deadline_s) : target_dl;
            while (!ctx.should_stop() && !is_timed_out() && ctx.clock->now_s() < dl) {
                ctx.clock->sleep_s(std::min(0.10, dl - ctx.clock->now_s()));
            }
        }
        if (ctx.should_stop() || is_timed_out()) {
            summary.succeeded = false;
            summary.final_state = last_result.state;
            summary.detection = last_result.primary;
            summary.pan_steps = pan_steps;
            summary.elapsed_seconds = ctx.clock->now_s() - t0;
            summary.reached_boundary = reached_boundary;
            summary.frame = std::move(last_frame);
            summary.message = ctx.should_stop() ? "Task stopped by user." : "timeout";
            break;
        }

        auto after_cap = ctx.frames->capture();
        if (after_cap.ok() && !after_cap.value.empty()) {
            const double mad = compute_safe_map_mad(before_pan.view(), after_cap.value.view());
            if (mad < kMapStallMadThreshold) {
                const int hits = ++stall_hits[plan.direction];
                if (hits >= 2 || plan.hold_ms >= 180) {
                    stalled[plan.direction] = true;
                    reached_boundary = true;
                }
            } else {
                stall_hits[plan.direction] = 0;
                stalled[plan.direction] = false;
                const std::string opp = opposite_dir(plan.direction);
                if (!opp.empty()) {
                    stall_hits[opp] = 0;
                    stalled[opp] = false;
                }
            }
            // 复用本拍拖图后截图作为下一轮定位输入，省去每步一次重复抓屏以留足重定位预算。
            pending_frame = std::move(after_cap.value);
        }
    }

    return summary;
}

} // namespace petit::nav
