#include "petit/recovery_friend_paging.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "../task_internal.hpp"

namespace petit {

namespace {

// BGR 转 OpenCV 8-bit HSV（H∈[0,179], S∈[0,255], V∈[0,255]）。
inline void bgr_to_hsv_cv(int b, int g, int r, int& out_h, int& out_s, int& out_v) noexcept {
    const int mx = std::max({b, g, r});
    const int mn = std::min({b, g, r});
    const int diff = mx - mn;
    out_v = mx;
    out_s = (mx > 0) ? ((diff * 255) / mx) : 0;
    if (diff == 0) {
        out_h = 0;
        return;
    }
    double h_deg = 0.0;
    if (mx == r) {
        h_deg = 60.0 * (static_cast<double>(g - b) / static_cast<double>(diff));
    } else if (mx == g) {
        h_deg = 120.0 + 60.0 * (static_cast<double>(b - r) / static_cast<double>(diff));
    } else {
        h_deg = 240.0 + 60.0 * (static_cast<double>(r - g) / static_cast<double>(diff));
    }
    if (h_deg < 0.0) h_deg += 360.0;
    out_h = std::clamp(static_cast<int>(std::lround(h_deg * 0.5)), 0, 179);
}

std::string compact_text(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) {
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            out.push_back(c);
        }
    }
    return out;
}

int to_720_y(int py, const CoordMapper& mapper) noexcept {
    const double s = std::max(0.25, mapper.scale());
    return static_cast<int>(std::lround(static_cast<double>(py - mapper.safe_rect().y) / s));
}

bool has_any_non_banner_row(const std::vector<FriendListRow>& rows) noexcept {
    for (const auto& r : rows) {
        if (!r.label.empty() && !is_friend_pinned_banner(r.label, r.center_y_720)) {
            return true;
        }
    }
    return false;
}

} // namespace

bool is_visitor_tab_active(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return false;
    }
    const Rect left_roi = detail::map_720(mapper, 66.0, 25.0, 144.0, 30.0)
                              .clamped(frame_bgr.width(), frame_bgr.height());
    const Rect right_roi = detail::map_720(mapper, 268.0, 25.0, 144.0, 30.0)
                               .clamped(frame_bgr.width(), frame_bgr.height());
    if (left_roi.empty() || right_roi.empty()) {
        return false;
    }
    const int sc = frame_bgr.channels();
    auto gold_ratio = [&](const Rect& roi) -> double {
        int total = 0;
        int gold = 0;
        for (int y = roi.y; y < roi.bottom(); ++y) {
            const std::uint8_t* row = frame_bgr.row(y);
            for (int x = roi.x; x < roi.right(); ++x) {
                const std::uint8_t* p = row + x * sc;
                int h = 0, s = 0, v = 0;
                bgr_to_hsv_cv(p[0], p[1], p[2], h, s, v);
                ++total;
                if (h >= 12 && h <= 42 && s >= 80 && v >= 130) {
                    ++gold;
                }
            }
        }
        return (total > 0) ? (static_cast<double>(gold) / static_cast<double>(total)) : 0.0;
    };
    return gold_ratio(left_roi) > 0.55 && gold_ratio(right_roi) < 0.20;
}

bool is_friend_pinned_banner(std::string_view label, int center_y_720) noexcept {
    if (center_y_720 < 90 || center_y_720 > 122) {
        return false;
    }
    return label.find("友呼列表") != std::string_view::npos ||
           label.find("置顶显示") != std::string_view::npos;
}

std::optional<int> compute_friend_page_shift(const std::vector<FriendListRow>& before,
                                             const std::vector<FriendListRow>& after) {
    auto build_unique = [](const std::vector<FriendListRow>& rows) {
        std::unordered_map<std::string, int> counts;
        for (const auto& r : rows) {
            if (!r.label.empty() && !is_friend_pinned_banner(r.label, r.center_y_720)) {
                counts[r.label] += 1;
            }
        }
        std::unordered_map<std::string, int> unique_y;
        for (const auto& r : rows) {
            if (!r.label.empty() && !is_friend_pinned_banner(r.label, r.center_y_720) &&
                counts[r.label] == 1) {
                unique_y.emplace(r.label, r.center_y_720);
            }
        }
        return unique_y;
    };

    const auto old_map = build_unique(before);
    const auto new_map = build_unique(after);
    std::vector<int> deltas;
    deltas.reserve(std::min(old_map.size(), new_map.size()));
    for (const auto& [key, old_y] : old_map) {
        if (const auto it = new_map.find(key); it != new_map.end()) {
            deltas.push_back(old_y - it->second);
        }
    }
    if (deltas.empty()) {
        return std::nullopt;
    }
    std::sort(deltas.begin(), deltas.end());
    const int median = deltas[deltas.size() / 2u];
    for (int d : deltas) {
        if (std::abs(d - median) > kFriendShiftTolerancePx) {
            return std::nullopt;
        }
    }
    return median;
}

std::optional<int> detect_selected_friend_y_720(const ImageView& frame_bgr,
                                                const CoordMapper& mapper) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return std::nullopt;
    }
    const int sc = frame_bgr.channels();
    // 1. 优先扫描左侧黄色选中标记条（720P x∈[12,40], y∈[96,644]）。
    const Rect marker_roi = detail::map_720(mapper, 12.0, 96.0, 28.0, 548.0)
                                .clamped(frame_bgr.width(), frame_bgr.height());
    if (!marker_roi.empty()) {
        const double scale = std::max(0.25, mapper.scale());
        std::vector<int> row_hits(static_cast<std::size_t>(marker_roi.h), 0);
        std::vector<int> row_min_x(static_cast<std::size_t>(marker_roi.h), marker_roi.right());
        std::vector<int> row_max_x(static_cast<std::size_t>(marker_roi.h), marker_roi.x);
        for (int dy = 0; dy < marker_roi.h; ++dy) {
            const std::uint8_t* row = frame_bgr.row(marker_roi.y + dy);
            for (int x = marker_roi.x; x < marker_roi.right(); ++x) {
                const std::uint8_t* p = row + x * sc;
                int h = 0, s = 0, v = 0;
                bgr_to_hsv_cv(p[0], p[1], p[2], h, s, v);
                if (h >= 12 && h <= 40 && s >= 90 && v >= 140) {
                    row_hits[static_cast<std::size_t>(dy)] += 1;
                    row_min_x[static_cast<std::size_t>(dy)] = std::min(row_min_x[static_cast<std::size_t>(dy)], x);
                    row_max_x[static_cast<std::size_t>(dy)] = std::max(row_max_x[static_cast<std::size_t>(dy)], x);
                }
            }
        }
        int best_area = 0;
        std::optional<int> best_y_720;
        int dy = 0;
        while (dy < marker_roi.h) {
            if (row_hits[static_cast<std::size_t>(dy)] == 0) {
                ++dy;
                continue;
            }
            const int y0 = dy;
            int area = 0;
            int min_x = marker_roi.right();
            int max_x = marker_roi.x;
            while (dy < marker_roi.h && row_hits[static_cast<std::size_t>(dy)] > 0) {
                area += row_hits[static_cast<std::size_t>(dy)];
                min_x = std::min(min_x, row_min_x[static_cast<std::size_t>(dy)]);
                max_x = std::max(max_x, row_max_x[static_cast<std::size_t>(dy)]);
                ++dy;
            }
            const int h_720 = static_cast<int>(std::lround(static_cast<double>(dy - y0) / scale));
            const int w_720 = static_cast<int>(std::lround(static_cast<double>(max_x - min_x + 1) / scale));
            const int area_720 = static_cast<int>(std::lround(static_cast<double>(area) / (scale * scale)));
            if (w_720 >= 6 && w_720 <= 24 && h_720 >= 11 && h_720 <= 30 &&
                area_720 >= 55 && area_720 <= 480 && area_720 > best_area) {
                best_area = area_720;
                best_y_720 = to_720_y(marker_roi.y + (y0 + dy) / 2, mapper);
            }
        }
        if (best_y_720.has_value()) {
            return best_y_720;
        }
    }

    // 2. 回退：奶白/浅青高亮卡片底色扫描（720P x∈[130,325], y∈[96,644]）。
    const Rect card_roi = detail::map_720(mapper, 130.0, 96.0, 195.0, 548.0)
                              .clamped(frame_bgr.width(), frame_bgr.height());
    if (card_roi.empty()) {
        return std::nullopt;
    }
    int best_card_y = -1;
    double best_score = 0.0;
    for (int cy_720 : kFriendCardCentersY720) {
        const Rect band = detail::map_720(mapper, 130.0, static_cast<double>(cy_720 - 26), 195.0, 52.0)
                              .clamped(frame_bgr.width(), frame_bgr.height());
        if (band.empty()) continue;
        int total = 0;
        int highlight = 0;
        for (int y = band.y; y < band.bottom(); y += 2) {
            const std::uint8_t* row = frame_bgr.row(y);
            for (int x = band.x; x < band.right(); x += 2) {
                const std::uint8_t* p = row + x * sc;
                const int b = p[0], g = p[1], r = p[2];
                ++total;
                const bool cream = (r >= 225 && g >= 215 && b >= 185);
                const bool cyan = (b >= 200 && g >= 205 && r >= 150 && b >= r + 15);
                if (cream || cyan) {
                    ++highlight;
                }
            }
        }
        const double ratio = (total > 0) ? (static_cast<double>(highlight) / static_cast<double>(total)) : 0.0;
        if (ratio > best_score) {
            best_score = ratio;
            best_card_y = cy_720;
        }
    }
    if (best_score >= 0.45 && best_card_y > 0) {
        return best_card_y;
    }
    return std::nullopt;
}

std::vector<FriendListRow> read_friend_list_rows(TaskContext& ctx, const ImageView& frame_bgr) {
    std::vector<FriendListRow> rows;
    if (!ctx.mapper || !ctx.ocr || frame_bgr.empty()) {
        return rows;
    }
    const Rect list_roi = detail::map_720(*ctx.mapper,
                                          static_cast<double>(kFriendCardTextX720),
                                          static_cast<double>(kFriendListTopY720),
                                          static_cast<double>(kFriendCardTextWidth720),
                                          static_cast<double>(kFriendListHeight720));
    const auto hits = detail::ocr_roi(ctx, frame_bgr, list_roi);
    rows.reserve(hits.size());
    for (const auto& h : hits) {
        const std::string c = compact_text(h.text);
        if (c.empty() || c.find("好友申请") != std::string::npos) {
            continue;
        }
        FriendListRow r;
        r.label = c;
        r.center_y_720 = to_720_y(h.box.center().y, *ctx.mapper);
        r.click_pt = h.box.center();
        rows.push_back(std::move(r));
    }
    return rows;
}

bool ensure_friends_tab_active(TaskContext& ctx, Image& io_frame) {
    if (!ctx.mapper || !ctx.frames || !ctx.touch || !ctx.clock) {
        return true;
    }
    const Rect tab_roi = detail::map_720(*ctx.mapper, 40.0, 10.0, 500.0, 90.0);
    int visitors_streak = 0;
    int retries = 0;
    constexpr int kMaxPolls = 8;
    for (int poll = 0; poll < kMaxPolls && !ctx.should_stop(); ++poll) {
        if (poll > 0) {
            ctx.clock->sleep_s(0.25);
            if (ctx.should_stop()) return false;
            if (auto cap = ctx.frames->capture(); cap.ok() && !cap.value.empty()) {
                io_frame = std::move(cap.value);
            }
        }
        if (io_frame.empty() || io_frame.channels() < 3) {
            if (auto cap = ctx.frames->capture();
                cap.ok() && !cap.value.empty() && cap.value.channels() >= 3) {
                io_frame = std::move(cap.value);
            } else {
                continue;
            }
        }
        const ImageView fv = io_frame.view();
        if (is_visitor_tab_active(fv, *ctx.mapper)) {
            ++visitors_streak;
            if (visitors_streak >= 2 && retries < 2 && poll + 1 < kMaxPolls) {
                detail::emit_info(ctx, "自动复位：仍在「星空过客」，重试切换「星空好友」。");
                Point tab_pt = detail::map_pt_720(*ctx.mapper, 384.0, 46.0);
                if (auto tab = detail::find_ocr_roi(ctx, fv, tab_roi, {"星空好友"}); tab.has_value()) {
                    tab_pt = tab->box.center();
                }
                if (!ctx.touch->click(tab_pt.x, tab_pt.y)) {
                    return false;
                }
                ctx.clock->sleep_s(0.65);
                ++retries;
                visitors_streak = 0;
            }
            continue;
        }
        // 已拿到有效彩色帧且非「星空过客」金黄激活态：放行进入好友卡片扫描。
        return true;
    }
    detail::emit_warn(ctx, "自动复位：未确认切到「星空好友」页签，未发送拜访请求。");
    return false;
}

bool rewind_friends_list_to_top(TaskContext& ctx,
                                std::vector<FriendListRow>& out_top_rows,
                                bool& out_has_pinned_banner,
                                int max_scrolls) {
    out_top_rows.clear();
    out_has_pinned_banner = false;
    if (!ctx.mapper || !ctx.frames || !ctx.touch || !ctx.clock) {
        return false;
    }
    const Point start_pt = detail::map_pt_720(*ctx.mapper, static_cast<double>(kFriendCardClickX720), 220.0);
    const Point end_pt = detail::map_pt_720(*ctx.mapper, static_cast<double>(kFriendCardClickX720), 580.0);
    int still = 0;
    for (int i = 0; i < max_scrolls && !ctx.should_stop(); ++i) {
        auto bc = ctx.frames->capture();
        if (!bc.ok() || bc.value.empty()) {
            return false;
        }
        if (is_visitor_tab_active(bc.value.view(), *ctx.mapper)) {
            return false;
        }
        const auto before = read_friend_list_rows(ctx, bc.value.view());
        if (!has_any_non_banner_row(before)) {
            return false;
        }
        if (!ctx.touch->swipe(start_pt.x, start_pt.y, end_pt.x, end_pt.y, kFriendSwipeDurationMs)) {
            return false;
        }
        ctx.clock->sleep_s(0.35);
        if (ctx.should_stop()) return false;
        auto ac = ctx.frames->capture();
        if (!ac.ok() || ac.value.empty()) {
            return false;
        }
        const auto after = read_friend_list_rows(ctx, ac.value.view());
        const auto shift = compute_friend_page_shift(before, after);
        if (!shift.has_value()) {
            return false;
        }
        still = (*shift == 0) ? (still + 1) : 0;
        if (still >= 2) {
            out_top_rows = after;
            for (const auto& r : before) {
                if (is_friend_pinned_banner(r.label, r.center_y_720)) {
                    out_has_pinned_banner = true;
                }
            }
            for (const auto& r : after) {
                if (is_friend_pinned_banner(r.label, r.center_y_720)) {
                    out_has_pinned_banner = true;
                }
            }
            return true;
        }
    }
    return false;
}

std::optional<int> scroll_friends_list_down(TaskContext& ctx,
                                            const std::vector<FriendListRow>& before,
                                            std::vector<FriendListRow>& out_after,
                                            Image* out_after_frame) {
    out_after.clear();
    if (out_after_frame != nullptr) {
        *out_after_frame = Image{};
    }
    if (!ctx.mapper || !ctx.frames || !ctx.touch || !ctx.clock || !has_any_non_banner_row(before)) {
        return std::nullopt;
    }
    const Point start_pt = detail::map_pt_720(*ctx.mapper, static_cast<double>(kFriendCardClickX720), 580.0);
    const Point end_pt = detail::map_pt_720(*ctx.mapper, static_cast<double>(kFriendCardClickX720), 220.0);
    if (!ctx.touch->swipe(start_pt.x, start_pt.y, end_pt.x, end_pt.y, kFriendSwipeDurationMs)) {
        return std::nullopt;
    }
    ctx.clock->sleep_s(0.35);
    if (ctx.should_stop()) {
        return std::nullopt;
    }
    auto ac = ctx.frames->capture();
    if (!ac.ok() || ac.value.empty()) {
        return std::nullopt;
    }
    if (is_visitor_tab_active(ac.value.view(), *ctx.mapper)) {
        return std::nullopt;
    }
    out_after = read_friend_list_rows(ctx, ac.value.view());
    const auto shift = compute_friend_page_shift(before, out_after);
    if (out_after_frame != nullptr) {
        *out_after_frame = std::move(ac.value);
    }
    return shift;
}

} // namespace petit
