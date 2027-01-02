#include "petit/task_daily_neighbor.hpp"
#include "petit/neighbor_ext.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/common/runtime/task_profile.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/dialogue_detector.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/nav/resident_catalog.hpp"
#include "petit/perception/onnx/backpack_item_recognizer.hpp"
#include "petit/services/overlay_guard.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/virtual_joystick.hpp"
#include "../task_internal.hpp"
#include "npc_chat_dialogue.hpp"
#include "routine_common.hpp"

namespace petit {

namespace {

// 实机 1280x720 地图底部「友邻」头像栏标定（8 槽等距 step=119px + 翻页后第 9 槽）。
constexpr double kMapPortraitY720 = 612.0;
constexpr std::array<double, 9> kMapPortraitXs720 = {
    122.0, 241.0, 360.0, 479.0, 598.0, 717.0, 836.0, 955.0, 1074.0,
};
constexpr double kMapNeighborTabX720 = 152.0;
constexpr double kMapNeighborTabY720 = 497.0;
constexpr double kMapTrackBtnX720 = 1122.0;
constexpr double kMapTrackBtnY720 = 496.0;
constexpr double kGiftCloseX720 = 1212.0;
constexpr double kGiftCloseY720 = 45.0;

// 实机 1280x720 标定的赠礼界面 4×4 弧形背包网格中心坐标（由 MuMu 原生帧精确量测）。
constexpr std::array<std::array<Point, 4>, 4> kGiftGridCenters720 = {{
    {{{886, 115}, {966, 116}, {1046, 119}, {1127, 121}}},
    {{{876, 193}, {955, 195}, {1036, 197}, {1116, 199}}},
    {{{870, 273}, {950, 274}, {1030, 276}, {1112, 278}}},
    {{{868, 352}, {948, 353}, {1028, 354}, {1109, 356}}},
}};

int to_720_x(int px, const CoordMapper& mapper) noexcept {
    const double s = std::max(0.25, mapper.scale());
    return static_cast<int>(std::lround(static_cast<double>(px - mapper.safe_rect().x) / s));
}

int to_720_y(int py, const CoordMapper& mapper) noexcept {
    const double s = std::max(0.25, mapper.scale());
    return static_cast<int>(std::lround(static_cast<double>(py - mapper.safe_rect().y) / s));
}

bool is_utf8_fullwidth_space_at(std::string_view s, std::size_t pos) noexcept {
    return pos + 2 < s.size() && static_cast<unsigned char>(s[pos]) == 0xE3 &&
           static_cast<unsigned char>(s[pos + 1]) == 0x80 &&
           static_cast<unsigned char>(s[pos + 2]) == 0x80;
}

bool is_utf8_chinese_comma_at(std::string_view s, std::size_t pos) noexcept {
    return pos + 2 < s.size() && static_cast<unsigned char>(s[pos]) == 0xEF &&
           static_cast<unsigned char>(s[pos + 1]) == 0xBC &&
           static_cast<unsigned char>(s[pos + 2]) == 0x8C;
}

std::string trim_name_ws(std::string_view sv) {
    std::size_t b = 0;
    std::size_t e = sv.size();
    while (b < e) {
        const unsigned char c = static_cast<unsigned char>(sv[b]);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            ++b;
        } else if (is_utf8_fullwidth_space_at(sv, b)) {
            b += 3;
        } else {
            break;
        }
    }
    while (e > b) {
        const unsigned char c = static_cast<unsigned char>(sv[e - 1]);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            --e;
        } else if (e >= b + 3 && is_utf8_fullwidth_space_at(sv, e - 3)) {
            e -= 3;
        } else {
            break;
        }
    }
    return std::string(sv.substr(b, e - b));
}

void sleep_interruptible(TaskContext& ctx, double seconds) {
    if (!ctx.clock || seconds <= 0.0) return;
    double left = seconds;
    while (left > 0.0 && !ctx.should_stop()) {
        const double step = std::min(0.15, left);
        ctx.clock->sleep_s(step);
        left -= step;
    }
}

// 解析紧凑计划串："云果:1:1,伊佐奇:1:0,蛮蛮:0:1"（名称:闲聊0|1:送礼0|1），支持省略开关默认全开。
void parse_compact_neighbor_plan(std::string_view raw, std::vector<DailyNeighborTargetRule>& out) {
    std::set<std::string> seen;
    auto push_token = [&](std::string_view token) {
        const std::string clean = trim_name_ws(token);
        if (clean.empty()) return;
        std::vector<std::string_view> parts;
        std::size_t p0 = 0;
        while (p0 <= clean.size()) {
            const std::size_t colon = clean.find(':', p0);
            if (colon == std::string::npos) {
                parts.push_back(std::string_view(clean).substr(p0));
                break;
            }
            parts.push_back(std::string_view(clean).substr(p0, colon - p0));
            p0 = colon + 1;
        }
        std::string name = canonicalize_neighbor_name(parts.empty() ? std::string_view{} : parts[0]);
        if (name.empty() || !seen.insert(name).second) return;
        auto parse_flag = [](std::string_view sv) -> bool {
            const std::string low = common::to_lower_ascii(common::trim_ascii(sv));
            return !(low == "0" || low == "false" || low == "off" || low == "no");
        };
        const bool chat = parts.size() >= 2 ? parse_flag(parts[1]) : true;
        const bool gift = parts.size() >= 3 ? parse_flag(parts[2]) : true;
        out.push_back(DailyNeighborTargetRule{std::move(name), chat, gift});
    };

    std::size_t start = 0;
    std::size_t i = 0;
    while (i < raw.size()) {
        if (raw[i] == ',' || raw[i] == ';' || raw[i] == '\n' || raw[i] == '\r') {
            push_token(raw.substr(start, i - start));
            ++i;
            start = i;
            continue;
        }
        if (is_utf8_chinese_comma_at(raw, i)) {
            push_token(raw.substr(start, i - start));
            i += 3;
            start = i;
            continue;
        }
        ++i;
    }
    push_token(raw.substr(start));
}

bool is_panel_meta_text(std::string_view text) noexcept {
    static constexpr std::array<std::string_view, 12> kMeta = {
        "亲密度", "等级", "每日闲聊", "闲聊", "每日送礼", "送礼", "日送礼",
        "寻找", "取消寻找", "区域负荷", "友邻", "设施",
    };
    return common::contains_any(text, kMeta);
}

// 统计某一行（每日闲聊 / 每日送礼）左侧图标区的黄色 ✓ 像素数与图标/文字区的亮白像素数。
// 实机 720p 标定：已完成 yel_chk≈99..102 且 ico/txt_bright≈0；未完成 yel_chk=0 且亮白像素≈189..323。
struct RowVisualStats {
    int yellow_check = 0;
    int icon_bright = 0;
    int text_bright = 0;
};

RowVisualStats sample_map_row_visual(const ImageView& frame_bgr,
                                     const CoordMapper& mapper,
                                     double y0_720,
                                     double y1_720) noexcept {
    RowVisualStats st{};
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return st;
    const Rect icon_roi = detail::map_720(mapper, 1035.0, y0_720, 52.0, std::max(8.0, y1_720 - y0_720))
                              .clamped(frame_bgr.width(), frame_bgr.height());
    const Rect text_roi = detail::map_720(mapper, 1082.0, y0_720, 92.0, std::max(8.0, y1_720 - y0_720))
                              .clamped(frame_bgr.width(), frame_bgr.height());
    const int sc = frame_bgr.channels();
    const double inv_s2 = 1.0 / std::max(0.0625, mapper.scale() * mapper.scale());

    if (!icon_roi.empty()) {
        int yc = 0;
        int ib = 0;
        for (int y = icon_roi.y; y < icon_roi.bottom(); ++y) {
            const std::uint8_t* row = frame_bgr.row(y);
            for (int x = icon_roi.x; x < icon_roi.right(); ++x) {
                const std::uint8_t* p = row + x * sc;
                const int b = p[0], g = p[1], r = p[2];
                if (r >= 200 && g >= 170 && b <= 125 && (r - b) >= 85) {
                    ++yc;
                } else if (r >= 195 && g >= 195 && b >= 175) {
                    ++ib;
                }
            }
        }
        st.yellow_check = static_cast<int>(std::lround(static_cast<double>(yc) * inv_s2));
        st.icon_bright = static_cast<int>(std::lround(static_cast<double>(ib) * inv_s2));
    }

    if (!text_roi.empty()) {
        int tb = 0;
        for (int y = text_roi.y; y < text_roi.bottom(); ++y) {
            const std::uint8_t* row = frame_bgr.row(y);
            for (int x = text_roi.x; x < text_roi.right(); ++x) {
                const std::uint8_t* p = row + x * sc;
                const int b = p[0], g = p[1], r = p[2];
                if (r >= 200 && g >= 200 && b >= 180) {
                    ++tb;
                }
            }
        }
        st.text_bright = static_cast<int>(std::lround(static_cast<double>(tb) * inv_s2));
    }
    return st;
}

bool row_stats_indicate_done(const RowVisualStats& st) noexcept {
    if (st.yellow_check >= 25) return true;
    return st.icon_bright < 30 && st.text_bright < 35;
}

// 粗判底部头像槽是否非空（跳过尾部空白底条），避免对空白处浪费点击与 OCR。
bool map_portrait_slot_occupied(const ImageView& frame_bgr,
                                const CoordMapper& mapper,
                                double cx_720,
                                double cy_720) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return true;
    const Rect roi = detail::map_720(mapper, cx_720 - 26.0, cy_720 - 26.0, 52.0, 52.0)
                         .clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.empty()) return false;
    const int sc = frame_bgr.channels();
    int bright_or_color = 0;
    int total = 0;
    for (int y = roi.y; y < roi.bottom(); y += 3) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = roi.x; x < roi.right(); x += 3) {
            const std::uint8_t* p = row + x * sc;
            const int b = p[0], g = p[1], r = p[2];
            const int mx = std::max({r, g, b});
            const int mn = std::min({r, g, b});
            if (mx >= 120 || (mx - mn) >= 35) ++bright_or_color;
            ++total;
        }
    }
    return total > 0 && bright_or_color * 100 >= total * 22;
}

double roi_mean_abs_diff(const ImageView& a, const ImageView& b, const Rect& roi) noexcept {
    if (a.empty() || b.empty() || a.width() != b.width() || a.height() != b.height() ||
        a.channels() < 3 || b.channels() < 3) {
        return 0.0;
    }
    const Rect r = roi.clamped(a.width(), a.height());
    if (r.empty()) return 0.0;
    const int ca = a.channels();
    const int cb = b.channels();
    double sum = 0.0;
    std::int64_t cnt = 0;
    for (int y = r.y; y < r.bottom(); y += 2) {
        const std::uint8_t* ra = a.row(y);
        const std::uint8_t* rb = b.row(y);
        for (int x = r.x; x < r.right(); x += 2) {
            const std::uint8_t* pa = ra + x * ca;
            const std::uint8_t* pb = rb + x * cb;
            sum += std::abs(static_cast<int>(pa[0]) - static_cast<int>(pb[0])) +
                   std::abs(static_cast<int>(pa[1]) - static_cast<int>(pb[1])) +
                   std::abs(static_cast<int>(pa[2]) - static_cast<int>(pb[2]));
            cnt += 3;
        }
    }
    return cnt > 0 ? (sum / static_cast<double>(cnt)) : 0.0;
}

// 粗判赠礼格子是否为有内容的物品（过滤淡黄星形空槽），最终仍以点击后是否出现「赠送」为准。
bool gift_slot_looks_non_empty(const ImageView& frame_bgr,
                               const CoordMapper& mapper,
                               const Point& center_720) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return true;
    const Rect roi = detail::map_720(mapper, static_cast<double>(center_720.x) - 22.0,
                                     static_cast<double>(center_720.y) - 22.0, 44.0, 44.0)
                         .clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.empty()) return false;
    const int sc = frame_bgr.channels();
    int min_lum = 255;
    int max_lum = 0;
    int sat_cnt = 0;
    int total = 0;
    for (int y = roi.y; y < roi.bottom(); y += 3) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = roi.x; x < roi.right(); x += 3) {
            const std::uint8_t* p = row + x * sc;
            const int b = p[0], g = p[1], r = p[2];
            const int lum = (r * 3 + g * 6 + b) / 10;
            min_lum = std::min(min_lum, lum);
            max_lum = std::max(max_lum, lum);
            if (std::max({r, g, b}) - std::min({r, g, b}) >= 38) ++sat_cnt;
            ++total;
        }
    }
    return (max_lum - min_lum) >= 55 || (total > 0 && sat_cnt * 100 >= total * 12);
}

// 判断赠礼 4×4 背包网格底行（第 4 行）是否全部排满物品，用于决定 page==1 停滞时是否值得执行一次偏移重试滑屏。
bool gift_grid_bottom_row_full(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept {
    if (frame_bgr.empty()) return false;
    for (int c = 0; c < 4; ++c) {
        if (!gift_slot_looks_non_empty(frame_bgr, mapper, gift_grid_slot_center_720(3, c))) {
            return false;
        }
    }
    return true;
}

// 实时检测当前帧是否处于室内场景（基于实机标定的右上角顶栏右移 + 络米足迹消失特征）。
bool is_indoor_scene(TaskContext& ctx, const ImageView& frame_bgr) {
    if (!ctx.mapper || !ctx.ocr || frame_bgr.empty()) return false;
    const Rect top_hud_roi = detail::map_720(*ctx.mapper, 740.0, 40.0, 535.0, 70.0);
    const auto top_hits = detail::ocr_roi(ctx, frame_bgr, top_hud_roi);
    return is_indoor_hud_hits(top_hits, *ctx.mapper);
}

bool is_outdoor_main_world(TaskContext& ctx, const ImageView& frame_bgr) {
    if (!ctx.mapper || frame_bgr.empty()) return false;
    if (!detail::is_main_world_hud(ctx, frame_bgr)) return false;
    return !is_indoor_scene(ctx, frame_bgr);
}

// 通用深色交互胶囊扫描（优先 pickup_prompt ROI，再兜底暗色胶囊局部 OCR）。
template <typename Pred>
std::optional<OcrHit> find_interact_pill_matching(TaskContext& ctx, const ImageView& fv, Pred&& pred) {
    const Rect pickup_roi = ctx.mapper->has_roi("pickup_prompt")
                                ? ctx.mapper->roi("pickup_prompt")
                                : detail::map_720(*ctx.mapper, 660.0, 240.0, 480.0, 300.0);
    const auto near_hits = detail::ocr_roi(ctx, fv, pickup_roi);
    if (ctx.should_stop()) return std::nullopt;
    for (const auto& h : near_hits) {
        if (pred(h.text)) {
            return h;
        }
    }
    const double s = std::max(0.25, ctx.mapper->scale());
    const int pad_x = std::max(2, static_cast<int>(std::lround(6.0 * s)));
    const int pad_y = std::max(2, static_cast<int>(std::lround(4.0 * s)));
    for (const Rect& pill : PickupDetector::detect_dark_interact_pills(fv, *ctx.mapper)) {
        if (ctx.should_stop()) return std::nullopt;
        const Rect padded = Rect{pill.x - pad_x, pill.y - pad_y, pill.w + 2 * pad_x, pill.h + 2 * pad_y}
                                .clamped(fv.width(), fv.height());
        auto pill_hits = detail::ocr_roi(ctx, fv, padded);
        if (ctx.should_stop() || pill_hits.empty()) continue;
        routine::sort_hits_reading_order(pill_hits);
        std::string combined;
        for (const auto& h : pill_hits) combined += common::trim_ascii(h.text);
        if (pred(combined)) {
            return OcrHit{combined, pill, 1.0};
        }
    }
    return std::nullopt;
}

std::optional<OcrHit> detect_house_entry_prompt(TaskContext& ctx,
                                                const ImageView& fv,
                                                std::string_view target_name) {
    return find_interact_pill_matching(ctx, fv, [&](std::string_view text) {
        return is_house_entry_prompt(text, target_name);
    });
}

std::optional<OcrHit> detect_house_exit_prompt(TaskContext& ctx, const ImageView& fv) {
    return find_interact_pill_matching(ctx, fv, [&](std::string_view text) {
        return is_house_exit_prompt(text);
    });
}

std::optional<OcrHit> detect_neighbor_talk_prompt(TaskContext& ctx,
                                                  const ImageView& fv,
                                                  std::string_view target_name) {
    return find_interact_pill_matching(ctx, fv, [&](std::string_view text) {
        if (is_house_entry_prompt(text, {}) || is_house_exit_prompt(text)) return false;
        const auto ck = routine::classify_npc_choice(text, "");
        if (ck == routine::ChatPillKind::ChatEntry || ck == routine::ChatPillKind::Submenu ||
            ck == routine::ChatPillKind::Exit || is_gift_entry_choice(text)) {
            return false;
        }
        return detail::matches_resident_name_fuzzy(text, target_name);
    });
}

// 从室内走出房屋回到室外主世界：
// 阶段 1：优先沿出生视角后方（南向走道）退步触发「出门」胶囊；
// 阶段 2：若对话曾旋转镜头，视觉定位「黑色门洞」并自动对准走近触发「出门」，点击后校验回归室外主世界 HUD。
bool exit_neighbor_house_to_world(TaskContext& ctx) {
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) return false;
    VirtualJoystick stick(*ctx.touch, *ctx.mapper, *ctx.clock);
    const Rect safe = ctx.mapper->safe_rect();
    const double center_x = static_cast<double>(safe.x) + static_cast<double>(safe.w) * 0.5;
    const double s = std::max(0.25, ctx.mapper->scale());

    auto wait_return_outdoors = [&]() -> bool {
        for (int wait = 0; wait < 18 && !ctx.should_stop(); ++wait) {
            sleep_interruptible(ctx, 0.45);
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) continue;
            if (is_outdoor_main_world(ctx, cap.value.view())) {
                return true;
            }
        }
        return false;
    };

    auto check_or_click_exit = [&]() -> int {
        // 返回：1 = 已回到室外，0 = 仍在室内，-1 = 停止/失败
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) return -1;
        const ImageView fv = cap.value.view();
        if (is_outdoor_main_world(ctx, fv)) return 1;
        if (auto exit_pill = detect_house_exit_prompt(ctx, fv); exit_pill.has_value()) {
            detail::emit_info(ctx, "每日友邻：检测到室内出口胶囊「" + exit_pill->text + "」，点击出门返回大世界");
            (void)ctx.touch->click(exit_pill->box.center().x, exit_pill->box.center().y);
            return wait_return_outdoors() ? 1 : 0;
        }
        return 0;
    };

    if (const int rc = check_or_click_exit(); rc != 0) {
        return rc > 0;
    }

    // 阶段 1：向南退入入口走廊（初始进屋镜头朝北，走廊正对正南方向）
    for (int step = 0; step < 6 && !ctx.should_stop(); ++step) {
        (void)stick.step_move(VirtualJoystick::kPi * 0.5, 0.95, 0.72, /*release_after=*/true);
        sleep_interruptible(ctx, 0.35);
        const int rc = check_or_click_exit();
        if (rc != 0) {
            stick.release_all();
            return rc > 0;
        }
    }

    // 阶段 2：视觉定位黑色出口门洞（适配对话导致视角水平旋转 90°/180°/270° 的场景）
    Image prev_frame;
    int stall_count = 0;
    int strafe_sign = 1;
    const Rect motion_roi = detail::map_720(*ctx.mapper, 260.0, 180.0, 760.0, 360.0);

    for (int step = 0; step < 14 && !ctx.should_stop(); ++step) {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) break;
        const ImageView fv = cap.value.view();
        if (is_outdoor_main_world(ctx, fv)) {
            stick.release_all();
            return true;
        }
        if (auto exit_pill = detect_house_exit_prompt(ctx, fv); exit_pill.has_value()) {
            detail::emit_info(ctx, "每日友邻：视觉寻门命中「" + exit_pill->text + "」，点击出门返回大世界");
            (void)ctx.touch->click(exit_pill->box.center().x, exit_pill->box.center().y);
            if (wait_return_outdoors()) {
                stick.release_all();
                return true;
            }
            continue;
        }

        if (auto door_x = detect_black_exit_door_center_x(fv, *ctx.mapper); door_x.has_value()) {
            const double err_x = (static_cast<double>(*door_x) - center_x) / s;
            if (std::abs(err_x) > 85.0) {
                const double dx = std::clamp(err_x * 0.55, -260.0, 260.0);
                (void)stick.drag_camera(dx, 0.0, 4, 0.015, false);
                sleep_interruptible(ctx, 0.25);
            }
            if (!prev_frame.empty() && roi_mean_abs_diff(prev_frame.view(), fv, motion_roi) < 2.2) {
                ++stall_count;
            } else {
                stall_count = 0;
            }
            prev_frame = cap.value.clone();

            if (stall_count >= 2) {
                // 被室内桌椅/壁炉挡住时横移绕障一步
                const double strafe_ang = (strafe_sign > 0) ? 0.0 : VirtualJoystick::kPi;
                (void)stick.step_move(strafe_ang, 0.90, 0.55, /*release_after=*/true);
                strafe_sign = -strafe_sign;
                stall_count = 0;
            } else {
                (void)stick.step_move(-VirtualJoystick::kPi * 0.5, 0.90, 0.72, /*release_after=*/true);
            }
            sleep_interruptible(ctx, 0.35);
        } else {
            // 未看到黑门洞，水平旋转 ~90° 扫描四壁
            (void)stick.drag_camera(260.0, 0.0, 5, 0.015, false);
            sleep_interruptible(ctx, 0.35);
            prev_frame = {};
        }
    }

    stick.release_all();
    if (auto end_cap = ctx.frames->capture(); end_cap.ok() && !end_cap.value.empty()) {
        return is_outdoor_main_world(ctx, end_cap.value.view());
    }
    return false;
}

// 点击「进入<友邻名>的家」并等待过场进入室内场景。
bool enter_neighbor_house(TaskContext& ctx, std::string_view target_name, const OcrHit& door_hit) {
    detail::emit_info(ctx, "每日友邻：检测到房门入口「" + door_hit.text + "」，进入「" +
                               std::string(target_name) + "」屋内寻人");
    if (!ctx.touch->click(door_hit.box.center().x, door_hit.box.center().y)) return false;

    for (int wait = 0; wait < 18 && !ctx.should_stop(); ++wait) {
        sleep_interruptible(ctx, 0.45);
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) continue;
        const ImageView fv = cap.value.view();
        if (is_indoor_scene(ctx, fv) || detect_neighbor_talk_prompt(ctx, fv, target_name).has_value()) {
            sleep_interruptible(ctx, 0.35);
            return true;
        }
    }
    return false;
}

// 在友邻屋内结合蓝色追踪信标轻步接近目标友邻（不疾跑、不开地图、不跳跃）。
bool approach_neighbor_indoors(TaskContext& ctx, std::string_view target_name, double timeout_s) {
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) return false;
    VirtualJoystick stick(*ctx.touch, *ctx.mapper, *ctx.clock);
    const double deadline = ctx.clock->now_s() + std::clamp(timeout_s, 8.0, 25.0);
    const Rect safe = ctx.mapper->safe_rect();
    const double center_x = static_cast<double>(safe.x) + static_cast<double>(safe.w) * 0.5;
    const double s = std::max(0.25, ctx.mapper->scale());

    int no_beacon_turns = 0;
    int zero_meter_ticks = 0;
    bool stepped_into_room = false;

    while (ctx.clock->now_s() < deadline && !ctx.should_stop()) {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) break;
        const ImageView fv = cap.value.view();

        if (detect_neighbor_talk_prompt(ctx, fv, target_name).has_value()) {
            stick.release_all();
            return true;
        }
        // 若意外已回到室外则提前退出屋内接近
        if (is_outdoor_main_world(ctx, fv)) {
            stick.release_all();
            return false;
        }

        const auto beacon = (ctx.vision && ctx.vision->beacon.has_template())
                                ? ctx.vision->beacon.detect(fv, *ctx.mapper)
                                : std::nullopt;
        if (beacon.has_value()) {
            no_beacon_turns = 0;
            const double err_x = (static_cast<double>(beacon->center.x) - center_x) / s;
            const double by = (static_cast<double>(beacon->center.y) - safe.y) / s;
            // 若信标持续贴在脚下/门口（by>480）且无对话提示，多为友邻其实不在屋内，避免原地死等。
            if (by > 480.0 && std::abs(err_x) < 120.0) {
                if (++zero_meter_ticks >= 4) {
                    detail::emit_warn(ctx, "每日友邻：屋内信标停留在门洞处且未发现「" +
                                               std::string(target_name) + "」，准备退出房屋");
                    break;
                }
            } else {
                zero_meter_ticks = 0;
            }
            if (std::abs(err_x) > 85.0) {
                const double dx = std::clamp(err_x * 0.52, -240.0, 240.0);
                (void)stick.drag_camera(dx, 0.0, 4, 0.015, false);
                sleep_interruptible(ctx, 0.25);
            } else {
                (void)stick.step_move(-VirtualJoystick::kPi * 0.5, 0.80, 0.50, /*release_after=*/true);
                sleep_interruptible(ctx, 0.35);
            }
            continue;
        }

        if (!stepped_into_room) {
            stepped_into_room = true;
            (void)stick.step_move(-VirtualJoystick::kPi * 0.5, 0.85, 0.85, /*release_after=*/true);
            sleep_interruptible(ctx, 0.35);
            continue;
        }

        if (++no_beacon_turns > 6) {
            break;
        }
        (void)stick.drag_camera(240.0, 0.0, 4, 0.015, false);
        sleep_interruptible(ctx, 0.35);
    }

    stick.release_all();
    return false;
}

bool clear_blocking_popups_to_world(TaskContext& ctx, DailyNeighborResult& res) {
    double last_call_check = -1e9;
    int fallback_clean_hits = 0;

    for (int round = 0; round < 10 && !ctx.should_stop(); ++round) {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            res.ok = false;
            res.message = "每日友邻启动截屏失败";
            return false;
        }
        const ImageView fv = cap.value.view();

        if (routine::dismiss_unity_keyboard_bar_on_frame(ctx, fv, /*allow_wide_right_scan=*/false)) {
            sleep_interruptible(ctx, 0.35);
            continue;
        }
        std::string kind;
        bool guard_tripped = false;
        if (detail::dismiss_blocking_overlay_if_safe(ctx, fv, &kind, &guard_tripped)) {
            if (guard_tripped) {
                res.ok = false;
                res.message = "检测到网络异常或付费风险弹窗，已安全中止每日友邻";
                return false;
            }
            sleep_interruptible(ctx, 0.45);
            continue;
        }
        if (detail::dismiss_incoming_call_if_present(ctx, fv, last_call_check, /*interval_s=*/0.0)) {
            sleep_interruptible(ctx, 0.45);
            continue;
        }
        if (routine::has_reward_popup_overlay(ctx, fv)) {
            (void)routine::dismiss_reward_popup(ctx, 2, false);
            continue;
        }
        if (is_gift_screen_open(ctx, fv)) {
            const Point close_pt = detail::map_pt_720(*ctx.mapper, kGiftCloseX720, kGiftCloseY720);
            (void)ctx.touch->click(close_pt.x, close_pt.y);
            sleep_interruptible(ctx, 0.55);
            continue;
        }
        if (detail::is_main_world_hud(ctx, fv)) {
            // 若启动时角色正身处屋内，先自动走出屋子再打开手机地图（室内地图服务受限）。
            if (is_indoor_scene(ctx, fv)) {
                detail::emit_info(ctx, "每日友邻：检测到启动时身处室内，先自动出门返回大世界");
                if (!exit_neighbor_house_to_world(ctx)) {
                    res.ok = false;
                    res.message = "启动时身处室内且未能自动出门返回大世界";
                    return false;
                }
            }
            return true;
        }
        if (detail::is_phone_menu_open(ctx, fv)) {
            const Point blank = detail::map_pt_720(*ctx.mapper, 960.0, 360.0);
            (void)ctx.touch->click(blank.x, blank.y);
            sleep_interruptible(ctx, 0.55);
            continue;
        }
        ++fallback_clean_hits;
        if (fallback_clean_hits >= 3) {
            return true;
        }
        sleep_interruptible(ctx, 0.45);
    }

    if (ctx.should_stop()) {
        res.ok = false;
        res.message = "每日友邻已手动停止";
        return false;
    }
    res.ok = false;
    res.message = "未能确认处于无弹窗主世界界面，已取消每日友邻";
    return false;
}

void ensure_closed_to_world_after_map(TaskContext& ctx) {
    (void)nav::close_mobile_map(ctx);
    sleep_interruptible(ctx, 0.35);
    for (int i = 0; i < 3 && !ctx.should_stop(); ++i) {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) break;
        const ImageView fv = cap.value.view();
        if (detail::is_main_world_hud(ctx, fv)) break;
        if (detail::is_phone_menu_open(ctx, fv)) {
            const Point blank = detail::map_pt_720(*ctx.mapper, 960.0, 360.0);
            (void)ctx.touch->click(blank.x, blank.y);
            sleep_interruptible(ctx, 0.55);
            continue;
        }
        break;
    }
}

struct PlannedNeighborVisit {
    std::string name;
    bool need_chat = false;
    bool need_gift = false;
    bool need_request = false;
    bool need_ability = false;
    bool need_companion = false;
    bool map_chat_done = false;
    bool map_gift_done = false;
};

bool is_ability_enabled_for_neighbor(std::string_view neighbor_name, const NeighborExtConfig& cfg) noexcept {
    if (!cfg.use_special_ability) return false;
    switch (lookup_neighbor_ability(neighbor_name)) {
        case NeighborAbilityKind::DollExchange:
            return cfg.ability_doll_exchange;
        case NeighborAbilityKind::HatBlindBox:
            return cfg.ability_hat_blindbox;
        case NeighborAbilityKind::LuckyStone:
            return cfg.ability_lucky_stone;
        case NeighborAbilityKind::TrafficQuiz:
            return cfg.ability_traffic_quiz;
        case NeighborAbilityKind::None:
        default:
            return false;
    }
}

bool is_companion_eligible_for_neighbor(std::string_view neighbor_name,
                                        const NeighborExtConfig& cfg,
                                        bool companion_already_invited) {
    if (!cfg.invite_companion || companion_already_invited) return false;
    if (cfg.companion_target.empty()) return true;
    const std::string canonical = canonicalize_neighbor_name(neighbor_name);
    const std::string target_canonical = canonicalize_neighbor_name(cfg.companion_target);
    if (!target_canonical.empty() && canonical == target_canonical) return true;
    const std::string target_by_id = neighbor_id_to_name(cfg.companion_target);
    return !target_by_id.empty() && canonical == target_by_id;
}

NeighborDailyReportRow& ensure_report_row(std::map<std::string, NeighborDailyReportRow>& report_rows,
                                          std::string_view canonical_name) {
    const std::string name_str(canonical_name);
    std::string id = neighbor_name_to_id(name_str);
    if (id.empty()) id = name_str;
    auto it = report_rows.find(id);
    if (it == report_rows.end()) {
        NeighborDailyReportRow row{};
        row.neighbor_id = id;
        row.neighbor_name = name_str;
        if (!neighbor_supports_any_ability(name_str)) {
            row.special.status = NeighborTaskStatus::Unavailable;
            row.special.reason_code = "no_ability";
        }
        it = report_rows.emplace(id, std::move(row)).first;
    }
    return it->second;
}

// 打开大地图 -> 切换「友邻」页签 -> 扫描所有头像槽（含横向翻页），跳过已完成或未勾选友邻，
// 找到下一位待互动友邻后点击「寻找」并干净退出地图回到主世界。
std::optional<PlannedNeighborVisit> find_and_track_next_neighbor_on_map(
    TaskContext& ctx,
    const NeighborExtConfig& ext_cfg,
    bool companion_already_invited,
    const std::set<std::string>& processed_names,
    std::set<std::string>& skipped_names,
    std::map<std::string, NeighborDailyReportRow>& report_rows,
    DailyNeighborResult& res) {
    const DailyNeighborConfig& cfg = ext_cfg.base;
    if (!nav::open_mobile_map(ctx)) {
        detail::emit_warn(ctx, "每日友邻：未能打开移动端大地图");
        return std::nullopt;
    }

    auto map_guard = common::make_scope_guard([&ctx]() { ensure_closed_to_world_after_map(ctx); });

    const Rect tabs_roi = detail::map_720(*ctx.mapper, 50.0, 465.0, 440.0, 95.0);
    const Point tab_fb = detail::map_pt_720(*ctx.mapper, kMapNeighborTabX720, kMapNeighborTabY720);
    if (auto tc = ctx.frames->capture(); tc.ok() && !tc.value.empty()) {
        const auto tab_hit = detail::find_ocr_roi(ctx, tc.value.view(), tabs_roi, {"友邻", "Neighbors"});
        detail::click_hit_or(ctx, tab_hit, tab_fb);
        sleep_interruptible(ctx, 0.50);
    }

    const Rect panel_roi = detail::map_720(*ctx.mapper, 940.0, 250.0, 335.0, 290.0);
    const Rect strip_roi = detail::map_720(*ctx.mapper, 40.0, 570.0, 1180.0, 90.0);

    std::set<std::string> seen_in_this_scan;
    Image page_frame;
    if (auto ic = ctx.frames->capture(); ic.ok() && !ic.value.empty()) {
        page_frame = std::move(ic.value);
    } else {
        return std::nullopt;
    }

    constexpr int kMaxMapPages = 4;
    for (int page = 0; page < kMaxMapPages && !ctx.should_stop(); ++page) {
        int new_names_on_page = 0;
        for (double sx : kMapPortraitXs720) {
            if (ctx.should_stop()) return std::nullopt;
            if (!map_portrait_slot_occupied(page_frame.view(), *ctx.mapper, sx, kMapPortraitY720)) {
                continue;
            }
            const Point slot_pt = detail::map_pt_720(*ctx.mapper, sx, kMapPortraitY720);
            if (!ctx.touch->click(slot_pt.x, slot_pt.y)) continue;
            sleep_interruptible(ctx, 0.48);

            auto sc = ctx.frames->capture();
            if (!sc.ok() || sc.value.empty()) continue;
            const ImageView fv = sc.value.view();
            const auto panel_hits = detail::ocr_roi(ctx, fv, panel_roi);
            const NeighborMapStatus st = inspect_neighbor_map_panel(fv, *ctx.mapper, panel_hits);
            if (st.name.empty()) continue;
            if (!seen_in_this_scan.insert(st.name).second) continue;
            ++new_names_on_page;

            if (!st.has_affinity_panel) {
                continue;
            }
            if (processed_names.count(st.name) > 0) {
                continue;
            }

            const auto rule = resolve_neighbor_rule(st.name, cfg);
            const bool selected_in_plan = rule.has_value();
            const bool want_chat = selected_in_plan && rule->chat;
            const bool want_gift = selected_in_plan && rule->gift;
            const bool need_request = selected_in_plan && ext_cfg.accept_requests;
            const bool need_ability = selected_in_plan && is_ability_enabled_for_neighbor(st.name, ext_cfg);
            const bool need_companion =
                selected_in_plan && is_companion_eligible_for_neighbor(st.name, ext_cfg, companion_already_invited);

            if (!want_chat && !want_gift && !need_request && !need_ability && !need_companion) {
                if (skipped_names.insert(st.name).second) {
                    ++res.neighbors_skipped;
                }
                continue;
            }

            const bool need_chat = want_chat && !st.chat_done;
            const bool need_gift = want_gift && !st.gift_done;

            // 先把地图已确认的黄钩完成态同步进日报行，避免全跳过时遗漏已完成项。
            auto& row = ensure_report_row(report_rows, st.name);
            if (st.chat_done && row.chat.status == NeighborTaskStatus::Pending) {
                row.chat.status = NeighborTaskStatus::Done;
                row.chat.reason_code = "already_done";
            }
            if (st.gift_done && row.gift.status == NeighborTaskStatus::Pending) {
                row.gift.status = NeighborTaskStatus::Done;
                row.gift.reason_code = "already_done";
            }

            if (!need_chat && !need_gift && !need_request && !need_ability && !need_companion) {
                if (skipped_names.insert(st.name).second) {
                    ++res.neighbors_skipped;
                    detail::emit_info(ctx, "每日友邻：友邻「" + st.name + "」今日已互动（黄钩已完成），跳过");
                }
                continue;
            }

            if (!st.already_tracking) {
                (void)ctx.touch->click(st.track_btn_pt.x, st.track_btn_pt.y);
                sleep_interruptible(ctx, 0.45);
            }
            detail::emit_info(ctx, "每日友邻：已锁定「" + st.name + "」（闲聊=" +
                                       (need_chat ? "是" : "否") + "，送礼=" +
                                       (need_gift ? "是" : "否") + "，委托=" +
                                       (need_request ? "是" : "否") + "，能力=" +
                                       (need_ability ? "是" : "否") + "，同行=" +
                                       (need_companion ? "是" : "否") + "），开始追踪寻路");
            return PlannedNeighborVisit{
                st.name,
                need_chat,
                need_gift,
                need_request,
                need_ability,
                need_companion,
                st.chat_done,
                st.gift_done,
            };
        }

        const Point s_from = detail::map_pt_720(*ctx.mapper, 920.0, kMapPortraitY720);
        const Point s_to = detail::map_pt_720(*ctx.mapper, 200.0, kMapPortraitY720);
        if (!ctx.touch->swipe(s_from.x, s_from.y, s_to.x, s_to.y, 420)) break;
        sleep_interruptible(ctx, 0.55);
        auto nc = ctx.frames->capture();
        if (!nc.ok() || nc.value.empty()) break;
        const double diff = roi_mean_abs_diff(page_frame.view(), nc.value.view(), strip_roi);
        page_frame = std::move(nc.value);
        if (diff < 2.5 || (page > 0 && new_names_on_page == 0)) {
            break;
        }
    }
    return std::nullopt;
}

enum class SubmenuMode {
    NeedChat,
    NeedGift,
    NeedRequest,
    NeedAbility,
    NeedCompanion,
};

enum class SubmenuEnterStatus {
    Entered,
    AlreadyGiftedExited,
    EntryAbsentExited,
    PaymentBlockedExited,
    Failed,
};

// 点击友邻对话并严格按「一级菜单=找你有点事 / 其余选项=随机对话」推进至二级菜单；
// 若目标子任务进入二级菜单后未出现对应入口，立即点击退出选项干净结束对话。
SubmenuEnterStatus enter_neighbor_submenu(TaskContext& ctx,
                                          std::string_view target_name,
                                          SubmenuMode mode,
                                          std::vector<OcrHit>& out_submenu_hits) {
    out_submenu_hits.clear();
    const Rect choice_roi = ctx.mapper->has_roi("dialogue_choice")
                                ? ctx.mapper->roi("dialogue_choice")
                                : detail::map_720(*ctx.mapper, 680.0, 140.0, 580.0, 420.0);
    const Rect modal_btns_roi = ctx.mapper->has_roi("modal_buttons")
                                    ? ctx.mapper->roi("modal_buttons")
                                    : detail::map_720(*ctx.mapper, 280.0, 380.0, 720.0, 220.0);
    const Rect modal_title_roi = ctx.mapper->has_roi("modal_title")
                                     ? ctx.mapper->roi("modal_title")
                                     : detail::map_720(*ctx.mapper, 280.0, 120.0, 720.0, 180.0);
    const Point advance_pt = detail::map_pt_720(*ctx.mapper, 640.0, 540.0);
    const NeighborAbilityKind ability_kind = lookup_neighbor_ability(target_name);

    std::set<std::string> avoided_keys;
    int talk_reentries = 0;
    int world_wait_polls = 0;
    int dialogue_steps = 0;
    int beacon_nudges = 0;
    bool clicked_level1_submenu = false;

    auto cleanup_dialogue_exit = [&](std::optional<Rect> exit_box = std::nullopt) {
        if (exit_box.has_value()) {
            (void)ctx.touch->click(exit_box->center().x, exit_box->center().y);
            sleep_interruptible(ctx, 0.55);
        }
        (void)routine::wait_dialogue_exit(ctx, choice_roi, modal_btns_roi, modal_title_roi, target_name, exit_box);
    };

    while (dialogue_steps < 48 && world_wait_polls < 16 && !ctx.should_stop()) {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) return SubmenuEnterStatus::Failed;
        const ImageView fv = cap.value.view();

        if (routine::has_reward_popup_overlay(ctx, fv)) {
            (void)routine::dismiss_reward_popup(ctx, 2, false);
            continue;
        }
        if (auto cancel = routine::find_modal_cancel_hit(ctx, fv, modal_btns_roi, modal_title_roi);
            cancel.has_value()) {
            (void)ctx.touch->click(cancel->box.center().x, cancel->box.center().y);
            sleep_interruptible(ctx, 0.45);
            continue;
        }

        const auto pills = DialogueDetector::find_choice_pills(fv, *ctx.mapper);
        const bool has_bubble = DialogueDetector::has_cream_bubble_body(fv, *ctx.mapper);
        const bool in_world = !has_bubble && detail::is_main_world_hud(ctx, fv);
        const bool in_dialogue = has_bubble || (!in_world && !pills.empty());

        if (!in_dialogue) {
            clicked_level1_submenu = false;
            if (auto talk = detect_neighbor_talk_prompt(ctx, fv, target_name); talk.has_value()) {
                if (talk_reentries >= 4) {
                    detail::emit_warn(ctx, "每日友邻：多次点击对话提示后未能进入二级菜单");
                    return SubmenuEnterStatus::Failed;
                }
                ++talk_reentries;
                world_wait_polls = 0;
                (void)ctx.touch->click(talk->box.center().x, talk->box.center().y);
                sleep_interruptible(ctx, 1.25);
                continue;
            }
            if (in_world && beacon_nudges < 3 && ctx.vision && ctx.vision->beacon.has_template()) {
                if (auto bh = ctx.vision->beacon.detect(fv, *ctx.mapper); bh.has_value()) {
                    ++beacon_nudges;
                    const double dx = static_cast<double>(bh->center.x - fv.width() / 2);
                    const double norm_dx = std::clamp(dx / std::max(1.0, static_cast<double>(fv.width()) * 0.35),
                                                      -0.75, 0.75);
                    VirtualJoystick joy(*ctx.touch, *ctx.mapper, *ctx.clock);
                    const double angle = std::atan2(-1.0, norm_dx);
                    (void)joy.step_move(angle, 0.85, 0.38, /*release_after=*/true);
                    sleep_interruptible(ctx, 0.35);
                    continue;
                }
            }
            ++world_wait_polls;
            sleep_interruptible(ctx, 0.45);
            continue;
        }

        world_wait_polls = 0;
        ++dialogue_steps;

        if (!pills.empty()) {
            auto hits = routine::collect_dialogue_choices(ctx, fv, choice_roi, pills, target_name);

            struct SubmenuScanFlags {
                bool has_chat = false;
                bool has_gift = false;
                bool has_request = false;
                bool has_ability = false;
                bool has_companion = false;
                bool has_companion_active = false;
                bool has_payment_risk = false;
                std::optional<OcrHit> sub;
                std::optional<OcrHit> exit;
                std::vector<OcrHit> normals;
            };

            auto analyze_hits = [&](const std::vector<OcrHit>& cur_hits, SubmenuScanFlags& fl) {
                fl = SubmenuScanFlags{};
                for (const auto& h : cur_hits) {
                    if (is_neighbor_payment_risk_text(h.text)) {
                        fl.has_payment_risk = true;
                        continue;
                    }
                    if (is_gift_entry_choice(h.text)) {
                        fl.has_gift = true;
                        continue;
                    }
                    if (is_neighbor_request_entry(h.text)) {
                        fl.has_request = true;
                        continue;
                    }
                    if (ability_kind != NeighborAbilityKind::None &&
                        is_neighbor_ability_entry(h.text, ability_kind)) {
                        fl.has_ability = true;
                        continue;
                    }
                    if (is_neighbor_companion_already_active(h.text)) {
                        fl.has_companion_active = true;
                        continue;
                    }
                    if (is_neighbor_companion_entry(h.text)) {
                        fl.has_companion = true;
                        continue;
                    }
                    const auto kind = routine::classify_npc_choice(h.text, target_name);
                    if (kind == routine::ChatPillKind::ChatEntry) {
                        fl.has_chat = true;
                    } else if (kind == routine::ChatPillKind::Submenu && !fl.sub.has_value()) {
                        fl.sub = h;
                    } else if (kind == routine::ChatPillKind::Exit && !fl.exit.has_value()) {
                        fl.exit = h;
                    } else if (kind == routine::ChatPillKind::NormalReply) {
                        fl.normals.push_back(h);
                    }
                }
            };

            SubmenuScanFlags fl{};
            analyze_hits(hits, fl);

            if (fl.has_payment_risk && !fl.sub.has_value() && !fl.has_chat && !fl.has_gift &&
                !fl.has_request && !fl.has_ability && !fl.has_companion) {
                detail::emit_warn(ctx, "每日友邻：对话选项出现付费/星钻提示，已安全退出");
                cleanup_dialogue_exit(fl.exit.has_value() ? std::optional<Rect>(fl.exit->box) : std::nullopt);
                return SubmenuEnterStatus::PaymentBlockedExited;
            }

            // 规则 0：部分友邻的委托/能力/同行入口可能直接挂在一级菜单中，若目标入口已出现则立即返回。
            const bool target_entry_ready = [&]() {
                switch (mode) {
                    case SubmenuMode::NeedRequest:
                        return fl.has_request;
                    case SubmenuMode::NeedAbility:
                        return fl.has_ability;
                    case SubmenuMode::NeedCompanion:
                        return fl.has_companion || fl.has_companion_active;
                    case SubmenuMode::NeedChat:
                        return fl.has_chat;
                    case SubmenuMode::NeedGift:
                        return fl.has_gift;
                }
                return false;
            }();
            if (target_entry_ready &&
                (mode == SubmenuMode::NeedRequest || mode == SubmenuMode::NeedAbility ||
                 mode == SubmenuMode::NeedCompanion)) {
                out_submenu_hits = std::move(hits);
                return SubmenuEnterStatus::Entered;
            }

            // 规则 1：一级菜单必然含「找你有点事 / 我有事找你」，优先点入二级菜单。
            if (fl.sub.has_value()) {
                clicked_level1_submenu = true;
                (void)ctx.touch->click(fl.sub->box.center().x, fl.sub->box.center().y);
                sleep_interruptible(ctx, 1.05);
                continue;
            }

            // 规则 2：已进入二级菜单（含聊天/送礼/扩展入口，或点过一级菜单后出现二级退出项）。
            const bool in_level2_menu = fl.has_chat || fl.has_gift || fl.has_request || fl.has_ability ||
                                        fl.has_companion || fl.has_companion_active ||
                                        (clicked_level1_submenu && fl.exit.has_value());
            if (in_level2_menu) {
                if (!target_entry_ready) {
                    // 二次防抖复核（避免动画未完全展开漏扫入口胶囊）。
                    sleep_interruptible(ctx, 0.40);
                    if (auto re = ctx.frames->capture(); re.ok() && !re.value.empty()) {
                        const auto re_pills = DialogueDetector::find_choice_pills(re.value.view(), *ctx.mapper);
                        if (!re_pills.empty()) {
                            hits = routine::collect_dialogue_choices(
                                ctx, re.value.view(), choice_roi, re_pills, target_name);
                            analyze_hits(hits, fl);
                        }
                    }
                    const bool re_ready =
                        (mode == SubmenuMode::NeedGift && fl.has_gift) ||
                        (mode == SubmenuMode::NeedChat && fl.has_chat) ||
                        (mode == SubmenuMode::NeedRequest && fl.has_request) ||
                        (mode == SubmenuMode::NeedAbility && fl.has_ability) ||
                        (mode == SubmenuMode::NeedCompanion && (fl.has_companion || fl.has_companion_active));
                    if (!re_ready && !fl.sub.has_value()) {
                        if (mode == SubmenuMode::NeedGift) {
                            detail::emit_info(ctx, "每日友邻：「" + std::string(target_name) +
                                                       "」二级菜单未见送礼入口（今日已送礼），自动退出对话");
                            cleanup_dialogue_exit(fl.exit.has_value() ? std::optional<Rect>(fl.exit->box)
                                                                      : std::nullopt);
                            return SubmenuEnterStatus::AlreadyGiftedExited;
                        }
                        if (mode != SubmenuMode::NeedChat) {
                            cleanup_dialogue_exit(fl.exit.has_value() ? std::optional<Rect>(fl.exit->box)
                                                                      : std::nullopt);
                            return SubmenuEnterStatus::EntryAbsentExited;
                        }
                    }
                }
                if (fl.has_chat || fl.has_gift || fl.has_request || fl.has_ability ||
                    fl.has_companion || fl.has_companion_active) {
                    out_submenu_hits = std::move(hits);
                    return SubmenuEnterStatus::Entered;
                }
            }

            // 规则 3：未见一级菜单「找你有点事」且未进二级菜单 -> 判定为友邻随机对话分支，安全推进完毕后再对话进菜单。
            if (auto reply = routine::choose_best_normal_reply(fl.normals, avoided_keys); reply.has_value()) {
                if (!is_neighbor_payment_risk_text(reply->text)) {
                    avoided_keys.insert(routine::normalize_reply_key(reply->text));
                    (void)ctx.touch->click(reply->box.center().x, reply->box.center().y);
                    sleep_interruptible(ctx, 0.90);
                    continue;
                }
            }
            if (fl.exit.has_value() && !clicked_level1_submenu) {
                (void)ctx.touch->click(fl.exit->box.center().x, fl.exit->box.center().y);
                sleep_interruptible(ctx, 0.85);
                continue;
            }
        }

        (void)ctx.touch->click(advance_pt.x, advance_pt.y);
        sleep_interruptible(ctx, 0.75);
    }

    detail::emit_warn(ctx, "每日友邻：进入二级菜单超时（world_wait=" + std::to_string(world_wait_polls) +
                               ", dlg_steps=" + std::to_string(dialogue_steps) +
                               ", talk_reentries=" + std::to_string(talk_reentries) + "）");
    cleanup_dialogue_exit();
    return SubmenuEnterStatus::Failed;
}

// 执行「每日闲聊」：在二级菜单中点击「闲聊一下 / 找你聊天」，推进至闲聊结束退回主世界或菜单。
bool execute_neighbor_daily_chat(TaskContext& ctx,
                                 std::string_view target_name,
                                 const std::vector<OcrHit>& submenu_hits) {
    std::optional<OcrHit> chat_entry;
    for (const auto& h : submenu_hits) {
        if (!is_gift_entry_choice(h.text) &&
            routine::classify_npc_choice(h.text, target_name) == routine::ChatPillKind::ChatEntry) {
            chat_entry = h;
            break;
        }
    }
    if (!chat_entry.has_value()) {
        detail::emit_warn(ctx, "每日友邻：二级菜单未找到「闲聊一下 / 找你聊天」入口");
        return false;
    }

    if (!ctx.touch->click(chat_entry->box.center().x, chat_entry->box.center().y)) return false;
    sleep_interruptible(ctx, 1.00);

    const Rect choice_roi = ctx.mapper->has_roi("dialogue_choice")
                                ? ctx.mapper->roi("dialogue_choice")
                                : detail::map_720(*ctx.mapper, 680.0, 140.0, 580.0, 420.0);
    const Rect modal_btns_roi = ctx.mapper->has_roi("modal_buttons")
                                    ? ctx.mapper->roi("modal_buttons")
                                    : detail::map_720(*ctx.mapper, 280.0, 380.0, 720.0, 220.0);
    const Rect modal_title_roi = ctx.mapper->has_roi("modal_title")
                                     ? ctx.mapper->roi("modal_title")
                                     : detail::map_720(*ctx.mapper, 280.0, 120.0, 720.0, 180.0);
    const Point advance_pt = detail::map_pt_720(*ctx.mapper, 640.0, 540.0);

    std::set<std::string> avoided_keys;
    bool progressed = false;

    for (int step = 0; step < 30 && !ctx.should_stop(); ++step) {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) break;
        const ImageView fv = cap.value.view();

        if (routine::has_reward_popup_overlay(ctx, fv)) {
            (void)routine::dismiss_reward_popup(ctx, 2, false);
            progressed = true;
            continue;
        }
        if (auto cancel = routine::find_modal_cancel_hit(ctx, fv, modal_btns_roi, modal_title_roi);
            cancel.has_value()) {
            (void)ctx.touch->click(cancel->box.center().x, cancel->box.center().y);
            sleep_interruptible(ctx, 0.45);
            continue;
        }

        const auto pills = DialogueDetector::find_choice_pills(fv, *ctx.mapper);
        const bool has_bubble = DialogueDetector::has_cream_bubble_body(fv, *ctx.mapper);
        const bool in_world = !has_bubble && detail::is_main_world_hud(ctx, fv);
        const bool in_dialogue = has_bubble || (!in_world && !pills.empty());

        if (!in_dialogue) {
            if (in_world || detect_neighbor_talk_prompt(ctx, fv, target_name).has_value()) {
                return true;
            }
            sleep_interruptible(ctx, 0.45);
            continue;
        }

        progressed = true;
        if (!pills.empty()) {
            const auto hits = routine::collect_dialogue_choices(ctx, fv, choice_roi, pills, target_name);
            std::vector<OcrHit> normal_hits;
            std::optional<OcrHit> exit_hit;
            bool back_to_menu = false;
            for (const auto& h : hits) {
                if (is_gift_entry_choice(h.text)) {
                    back_to_menu = true;
                    continue;
                }
                const auto kind = routine::classify_npc_choice(h.text, target_name);
                if (kind == routine::ChatPillKind::Submenu || kind == routine::ChatPillKind::ChatEntry) {
                    back_to_menu = true;
                } else if (kind == routine::ChatPillKind::Exit && !exit_hit.has_value()) {
                    exit_hit = h;
                } else if (kind == routine::ChatPillKind::NormalReply) {
                    normal_hits.push_back(h);
                }
            }
            if (back_to_menu && step >= 2) {
                if (exit_hit.has_value()) {
                    (void)routine::wait_dialogue_exit(
                        ctx, choice_roi, modal_btns_roi, modal_title_roi, target_name, exit_hit->box);
                }
                return true;
            }
            if (auto reply = routine::choose_best_normal_reply(normal_hits, avoided_keys); reply.has_value()) {
                avoided_keys.insert(routine::normalize_reply_key(reply->text));
                (void)ctx.touch->click(reply->box.center().x, reply->box.center().y);
                sleep_interruptible(ctx, 0.85);
                continue;
            }
            if (exit_hit.has_value()) {
                (void)ctx.touch->click(exit_hit->box.center().x, exit_hit->box.center().y);
                sleep_interruptible(ctx, 0.85);
                return true;
            }
        }

        (void)ctx.touch->click(advance_pt.x, advance_pt.y);
        sleep_interruptible(ctx, 0.75);
    }
    return progressed;
}

std::string extract_gift_card_title(const std::vector<OcrHit>& card_hits) {
    static constexpr std::array<std::string_view, 6> kIgnore = {
        "赠送", "送出", "拥有", "数量", "背包", "喜好清单",
    };
    int best_y = 99999;
    std::string title;
    for (const auto& h : card_hits) {
        const std::string t = trim_name_ws(h.text);
        if (t.empty() || common::contains_any(t, kIgnore)) continue;
        if (h.box.y < best_y) {
            best_y = h.box.y;
            title = t;
        }
    }
    return title;
}

bool try_send_selected_gift(TaskContext& ctx,
                            std::string_view target_name,
                            Point send_pt,
                            bool& out_rejected_back_to_gift,
                            Image& out_after_frame) {
    out_rejected_back_to_gift = false;
    if (!ctx.touch->click(send_pt.x, send_pt.y)) return false;
    sleep_interruptible(ctx, 1.35);

    const Point advance_pt = detail::map_pt_720(*ctx.mapper, 640.0, 540.0);
    // 送出喜爱物品可能触发回礼与亲密度升级多段对白，留足 28 步推进预算。
    for (int react = 0; react < 28 && !ctx.should_stop(); ++react) {
        auto rc = ctx.frames->capture();
        if (!rc.ok() || rc.value.empty()) break;
        const ImageView rfv = rc.value.view();

        if (routine::has_reward_popup_overlay(ctx, rfv)) {
            (void)routine::dismiss_reward_popup(ctx, 2, false);
            continue;
        }
        if (react >= 1 && is_gift_screen_open(ctx, rfv)) {
            out_rejected_back_to_gift = true;
            out_after_frame = std::move(rc.value);
            return false;
        }
        if (detail::is_main_world_hud(ctx, rfv) ||
            detect_neighbor_talk_prompt(ctx, rfv, target_name).has_value()) {
            return true;
        }
        const auto pills = DialogueDetector::find_choice_pills(rfv, *ctx.mapper);
        if (!pills.empty()) {
            const Rect choice_roi = ctx.mapper->has_roi("dialogue_choice")
                                        ? ctx.mapper->roi("dialogue_choice")
                                        : detail::map_720(*ctx.mapper, 680.0, 140.0, 580.0, 420.0);
            const auto dhits = routine::collect_dialogue_choices(ctx, rfv, choice_roi, pills, target_name);
            for (const auto& dh : dhits) {
                if (routine::classify_npc_choice(dh.text, target_name) == routine::ChatPillKind::Exit) {
                    (void)ctx.touch->click(dh.box.center().x, dh.box.center().y);
                    sleep_interruptible(ctx, 0.85);
                    return true;
                }
            }
        }
        (void)ctx.touch->click(advance_pt.x, advance_pt.y);
        sleep_interruptible(ctx, 0.80);
    }
    return false;
}

std::string gift_category_to_bpp_tab(DailyNeighborGiftCategory cat) {
    switch (cat) {
        case DailyNeighborGiftCategory::Consumables:
            return "Consumables";
        case DailyNeighborGiftCategory::Creatures:
            return "Creatures";
        case DailyNeighborGiftCategory::Furniture:
            return "Furniture";
        case DailyNeighborGiftCategory::Clothing:
            return "Clothes";
        case DailyNeighborGiftCategory::Other:
            return "Other";
        case DailyNeighborGiftCategory::Materials:
        case DailyNeighborGiftCategory::Auto:
        default:
            // 材料栏跨越 Planting 与 Other 两个原型库页签，留空不做单一 tab 过滤。
            return {};
    }
}

bool gift_text_matches_item(std::string_view candidate,
                            std::string_view target,
                            const BackpackPrototypeBank* bank) {
    if (candidate.empty() || target.empty()) return false;
    if (candidate == target || candidate.find(target) != std::string::npos) return true;
    return bank != nullptr && bank->names_match(candidate, target);
}

bool gift_text_matches_tag(std::string_view candidate,
                           std::string_view tag,
                           const BackpackPrototypeBank* bank) {
    if (candidate.empty() || tag.empty()) return false;
    if (candidate.find(tag) != std::string::npos) return true;
    if (bank != nullptr) {
        const std::string resolved = bank->resolve_alias(candidate);
        if (!resolved.empty() && resolved != candidate && resolved.find(tag) != std::string::npos) {
            return true;
        }
    }
    return false;
}

GiftCardScore score_gift_texts_for_neighbor(std::string_view neighbor_name,
                                            const std::vector<std::string>& texts,
                                            const std::vector<std::string>& user_preferred_items,
                                            bool prefer_favorite,
                                            const BackpackPrototypeBank* bank) {
    GiftCardScore res{};
    if (texts.empty()) return res;

    // 1. 用户显式自选物品列表始终最高优先级（tier=3）。
    for (const std::string& pref : user_preferred_items) {
        if (pref.empty()) continue;
        for (const std::string& t : texts) {
            if (gift_text_matches_item(t, pref, bank)) {
                res.tier = 3;
                res.score = 1000;
                res.matched_reason = "自选:" + pref;
                return res;
            }
        }
    }

    const auto pref_opt = lookup_neighbor_gift_preference(neighbor_name);
    if (!pref_opt.has_value()) {
        return res;
    }

    // 2. 命中友邻讨厌/忌口标签或类别 -> 硬跳过（tier=-1）。
    for (std::string_view bad : pref_opt->disliked_tags) {
        if (bad.empty()) continue;
        for (const std::string& t : texts) {
            if (gift_text_matches_tag(t, bad, bank)) {
                res.tier = -1;
                res.score = -1000;
                res.matched_reason = "忌口:" + std::string(bad);
                return res;
            }
        }
    }

    if (!prefer_favorite) {
        return res;
    }

    // 3. 命中友邻最爱物品（tier=2）。
    for (std::string_view fav : pref_opt->favorite_items) {
        if (fav.empty()) continue;
        for (const std::string& t : texts) {
            if (gift_text_matches_item(t, fav, bank)) {
                res.tier = 2;
                res.score = 200;
                res.matched_reason = "最爱:" + std::string(fav);
                return res;
            }
        }
    }

    // 4. 命中友邻喜爱标签（tier=1，多标签叠加加分）。
    int liked_hits = 0;
    std::string first_tag;
    for (std::string_view tag : pref_opt->liked_tags) {
        if (tag.empty()) continue;
        for (const std::string& t : texts) {
            if (gift_text_matches_tag(t, tag, bank)) {
                ++liked_hits;
                if (first_tag.empty()) first_tag = std::string(tag);
                break;
            }
        }
    }
    if (liked_hits > 0) {
        res.tier = 1;
        res.score = liked_hits * 50;
        res.matched_reason = "喜爱标签:" + first_tag;
    }
    return res;
}

GiftCardScore score_gift_card_with_bank(std::string_view neighbor_name,
                                        const std::vector<OcrHit>& card_hits,
                                        const std::vector<std::string>& user_preferred_items,
                                        bool prefer_favorite,
                                        const BackpackPrototypeBank* bank) {
    static constexpr std::array<std::string_view, 6> kMeta = {
        "赠送", "送出", "拥有", "数量", "背包", "喜好清单",
    };

    std::vector<std::string> texts;
    texts.reserve(card_hits.size());
    for (const auto& h : card_hits) {
        const std::string clean = trim_name_ws(h.text);
        if (clean.empty() || common::contains_any(clean, kMeta)) continue;
        texts.push_back(clean);
    }
    return score_gift_texts_for_neighbor(neighbor_name, texts, user_preferred_items, prefer_favorite, bank);
}

// 赠礼品质安全护栏：
// 1. 炫彩（Radiant 或 rarity_probs[4] >= 0.25）永久拦截，严禁误送；
// 2. 金品（Gold）仅在明确命中用户自选白名单（preferred_gift_names）时放行，其余一律跳过。
bool is_gift_prediction_rarity_blocked(const BackpackSlotPrediction& pred,
                                       const std::vector<std::string>& whitelisted_preferred_items,
                                       const BackpackPrototypeBank* bank,
                                       bool allow_uncertain_gold_for_custom_pass) {
    if (pred.is_empty()) return false;
    if (pred.rarity == BackpackItemRarity::Radiant || pred.rarity_probs[4] >= 0.25f) {
        return true;
    }
    if (pred.rarity == BackpackItemRarity::Gold) {
        if (pred.is_high_confidence()) {
            for (const std::string& pref : whitelisted_preferred_items) {
                if (gift_text_matches_item(pred.canonical_name, pref, bank)) {
                    return false;
                }
            }
            return true;
        }
        return !(allow_uncertain_gold_for_custom_pass && !whitelisted_preferred_items.empty());
    }
    return false;
}

enum class LegacyGiftSlotPixelRarity {
    SafeOrUnknown,
    Gold,
    Radiant,
};

// 非神经槽位背景/边框像素品质分类（供模型缺失/熔断或不确定逐槽回退时 Fail-Closed 拦截炫彩与金品）：
// - 炫彩：背景环或外边框出现 >=3 种高饱和色相桶（彩虹渐变），或非纯色槽位出现高饱和粉紫/品红边框；
// - 金品：背景环匹配 CookingDetector 金品底盘色样且无紫/蓝/普通底色污染。
LegacyGiftSlotPixelRarity classify_legacy_gift_slot_pixels(const ImageView& page_frame,
                                                           const Rect& slot_rect) {
    if (page_frame.empty() || page_frame.channels() < 3 || slot_rect.empty()) {
        return LegacyGiftSlotPixelRarity::SafeOrUnknown;
    }
    const Rect r = slot_rect.clamped(page_frame.width(), page_frame.height());
    if (r.w < 8 || r.h < 8) {
        return LegacyGiftSlotPixelRarity::SafeOrUnknown;
    }

    const double cx = static_cast<double>(r.x) + static_cast<double>(r.w - 1) * 0.5;
    const double cy = static_cast<double>(r.y) + static_cast<double>(r.h - 1) * 0.5;
    const double hx = std::max(1.0, static_cast<double>(r.w) * 0.5);
    const double hy = std::max(1.0, static_cast<double>(r.h) * 0.5);
    const int step = std::max(1, std::min(r.w, r.h) / 32);
    const int ch = page_frame.channels();

    int min_b = 255;
    int max_b = 0;
    int min_g = 255;
    int max_g = 0;
    int min_r = 255;
    int max_r = 0;

    std::vector<std::array<double, 3>> bg_px;
    bg_px.reserve(256u);

    int ring_total = 0;
    int ring_vivid = 0;
    int ring_pink_violet = 0;
    std::array<int, 6> ring_hue_buckets{};

    int border_total = 0;
    int border_vivid = 0;
    int border_pink_violet = 0;
    std::array<int, 6> border_hue_buckets{};

    for (int y = r.y; y < r.bottom(); y += step) {
        const std::uint8_t* row = page_frame.row(y);
        const double dy = static_cast<double>(y) - cy;
        const double ny = std::abs(dy) / hy;
        for (int x = r.x; x < r.right(); x += step) {
            const std::uint8_t* p = row + x * ch;
            const std::uint8_t b = p[0];
            const std::uint8_t g = p[1];
            const std::uint8_t rv = p[2];

            min_b = std::min(min_b, static_cast<int>(b));
            max_b = std::max(max_b, static_cast<int>(b));
            min_g = std::min(min_g, static_cast<int>(g));
            max_g = std::max(max_g, static_cast<int>(g));
            min_r = std::min(min_r, static_cast<int>(rv));
            max_r = std::max(max_r, static_cast<int>(rv));

            const double dx = static_cast<double>(x) - cx;
            const double nx = std::abs(dx) / hx;
            const double r_cheb = std::max(nx, ny);
            // 跳过右下角堆叠数量角标，避免白色/深色数字污染背景统计。
            const bool in_qty_badge = (dx > 0.25 * hx) && (dy > 0.45 * hy);
            if (in_qty_badge) {
                continue;
            }

            const bool in_bg_ring = (r_cheb >= 0.36 && r_cheb <= 0.72);
            const bool in_outer_border = (r_cheb >= 0.62 && r_cheb <= 0.92);
            if (!in_bg_ring && !in_outer_border) {
                continue;
            }

            std::uint8_t h = 0;
            std::uint8_t s = 0;
            std::uint8_t v = 0;
            bgr_to_hsv_pixel(b, g, rv, h, s, v);
            const int bucket = std::min(5, static_cast<int>(h) / 30);
            const bool is_vivid = (s >= 90u && v >= 110u);
            const bool is_pink_violet = (h >= 138u && h <= 172u && s >= 120u && v >= 140u);

            if (in_bg_ring) {
                bg_px.push_back({static_cast<double>(b), static_cast<double>(g), static_cast<double>(rv)});
                ++ring_total;
                if (is_vivid) {
                    ++ring_vivid;
                    ++ring_hue_buckets[static_cast<std::size_t>(bucket)];
                }
                if (is_pink_violet) {
                    ++ring_pink_violet;
                }
            }
            if (in_outer_border) {
                ++border_total;
                if (is_vivid) {
                    ++border_vivid;
                    ++border_hue_buckets[static_cast<std::size_t>(bucket)];
                }
                if (is_pink_violet) {
                    ++border_pink_violet;
                }
            }
        }
    }

    const int max_spread = std::max({max_b - min_b, max_g - min_g, max_r - min_r});
    const bool non_uniform = (max_spread >= 16);

    auto looks_radiant_band = [&](int total,
                                  int vivid,
                                  int pink_violet,
                                  const std::array<int, 6>& buckets) noexcept -> bool {
        if (total <= 0) return false;
        int distinct_buckets = 0;
        for (int cnt : buckets) {
            if (cnt * 100 >= total * 8) {
                ++distinct_buckets;
            }
        }
        if (distinct_buckets >= 3 && vivid * 100 >= total * 40) {
            return true;
        }
        if (non_uniform && pink_violet * 100 >= total * 45) {
            return true;
        }
        return false;
    };

    if (looks_radiant_band(ring_total, ring_vivid, ring_pink_violet, ring_hue_buckets) ||
        looks_radiant_band(border_total, border_vivid, border_pink_violet, border_hue_buckets)) {
        return LegacyGiftSlotPixelRarity::Radiant;
    }

    if (!bg_px.empty()) {
        const IngredientSlotInspection ins = CookingDetector::classify_slot_bg_pixels(bg_px);
        if (ins.gold_ratio >= CookingDetector::kSlotNormalMinRatio &&
            ins.purple_ratio < 0.15 &&
            ins.blue_ratio < 0.15 &&
            ins.normal_ratio < 0.25) {
            return LegacyGiftSlotPixelRarity::Gold;
        }
    }

    return LegacyGiftSlotPixelRarity::SafeOrUnknown;
}

std::vector<std::string> collect_gift_card_texts(const std::vector<OcrHit>& card_hits) {
    std::vector<std::string> texts;
    texts.reserve(card_hits.size());
    for (const auto& h : card_hits) {
        const std::string clean = trim_name_ws(h.text);
        if (!clean.empty()) {
            texts.push_back(clean);
        }
    }
    return texts;
}

bool is_name_in_preferred_gift_list(const std::string& item_name,
                                    const std::vector<std::string>& card_texts,
                                    const std::vector<std::string>& preferred_gift_names,
                                    const BackpackPrototypeBank* bank = nullptr) {
    if (preferred_gift_names.empty()) {
        return false;
    }
    static constexpr std::array<std::string_view, 6> kMeta = {
        "赠送", "送出", "拥有", "数量", "背包", "喜好清单",
    };
    for (const std::string& pref : preferred_gift_names) {
        if (pref.empty()) continue;
        if (!item_name.empty() && gift_text_matches_item(item_name, pref, bank)) {
            return true;
        }
        for (const std::string& t : card_texts) {
            if (t.empty() || common::contains_any(t, kMeta)) continue;
            if (gift_text_matches_item(t, pref, bank)) {
                return true;
            }
        }
    }
    return false;
}

// 传统逐格 OCR 回退路径及最终点击赠送前的 Fail-Closed 品质安全护栏：
// 1. 炫彩/焕彩（OCR 文本或槽位背景/边框像素启发式）无条件永久拦截（即使命中 Pass 0 白名单亦不放行）；
// 2. 金品（OCR 品质词或槽位金底像素启发式）仅在 allow_whitelisted_gold 且明确命中用户自选白名单时放行。
bool is_legacy_gift_slot_rarity_blocked(const ImageView& page_frame,
                                        const Rect& slot_rect,
                                        const std::vector<std::string>& card_texts,
                                        const std::string& item_name,
                                        const DailyNeighborConfig& cfg,
                                        bool allow_whitelisted_gold,
                                        const BackpackPrototypeBank* bank = nullptr) {
    static constexpr std::array<std::string_view, 2> kRadiantKeywords = {
        "炫彩", "焕彩",
    };
    static constexpr std::array<std::string_view, 3> kGoldKeywords = {
        "金色", "传说", "金品",
    };

    if (!item_name.empty() && common::contains_any(item_name, kRadiantKeywords)) {
        return true;
    }
    for (const std::string& t : card_texts) {
        if (common::contains_any(t, kRadiantKeywords)) {
            return true;
        }
    }

    const LegacyGiftSlotPixelRarity px_rarity =
        classify_legacy_gift_slot_pixels(page_frame, slot_rect);
    if (px_rarity == LegacyGiftSlotPixelRarity::Radiant) {
        return true;
    }

    bool is_gold = (px_rarity == LegacyGiftSlotPixelRarity::Gold);
    if (!is_gold) {
        if (!item_name.empty() && common::contains_any(item_name, kGoldKeywords)) {
            is_gold = true;
        } else {
            for (const std::string& t : card_texts) {
                if (common::contains_any(t, kGoldKeywords)) {
                    is_gold = true;
                    break;
                }
            }
        }
    }
    if (is_gold) {
        if (allow_whitelisted_gold &&
            is_name_in_preferred_gift_list(item_name, card_texts, cfg.preferred_gift_names, bank)) {
            return false;
        }
        return true;
    }

    return false;
}

std::optional<std::vector<BackpackSlotPrediction>> scan_gift_page_with_model(
    const ImageView& page_frame,
    const CoordMapper& mapper,
    const BackpackItemRecognizer* bp,
    DailyNeighborGiftCategory tab) {
    if (bp == nullptr || !bp->ready() || bp->circuit_open() || page_frame.empty()) {
        return std::nullopt;
    }
    std::vector<Rect> rois;
    rois.reserve(16u);
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            const Point slot_720 = gift_grid_slot_center_720(r, c);
            if (!gift_slot_looks_non_empty(page_frame, mapper, slot_720)) {
                // 淡黄星形空槽传入空 Rect，scan_slots 直接返回 Empty 跳过推理，同时保持 16 槽下标对齐。
                rois.push_back(Rect{});
                continue;
            }
            rois.push_back(detail::map_720(mapper,
                                           static_cast<double>(slot_720.x) - 32.0,
                                           static_cast<double>(slot_720.y) - 32.0,
                                           64.0,
                                           64.0)
                               .clamped(page_frame.width(), page_frame.height()));
        }
    }
    BackpackScanOptions scan_opts{};
    scan_opts.tab = gift_category_to_bpp_tab(tab);
    scan_opts.exclude_cards = true;
    scan_opts.skip_empty_check = true;
    auto preds = bp->scan_slots(page_frame, rois, scan_opts);
    if (!preds.has_value() || preds->size() != 16u) {
        return std::nullopt;
    }
    return preds;
}

} // namespace

std::vector<DailyNeighborGiftCategory> build_gift_tab_order(std::string_view neighbor_name,
                                                            DailyNeighborGiftCategory cat) {
    std::vector<DailyNeighborGiftCategory> tabs;
    auto push_unique = [&](DailyNeighborGiftCategory c) {
        if (std::find(tabs.begin(), tabs.end(), c) == tabs.end()) {
            tabs.push_back(c);
        }
    };

    switch (cat) {
        case DailyNeighborGiftCategory::Materials:
        case DailyNeighborGiftCategory::Consumables:
        case DailyNeighborGiftCategory::Creatures:
        case DailyNeighborGiftCategory::Clothing:
        case DailyNeighborGiftCategory::Furniture:
        case DailyNeighborGiftCategory::Other:
            push_unique(cat);
            return tabs;
        case DailyNeighborGiftCategory::Auto:
            break;
    }

    if (auto pref = lookup_neighbor_gift_preference(neighbor_name); pref.has_value()) {
        for (DailyNeighborGiftCategory c : pref->preferred_safe_tabs) {
            push_unique(c);
        }
    }
    push_unique(DailyNeighborGiftCategory::Materials);
    push_unique(DailyNeighborGiftCategory::Consumables);
    push_unique(DailyNeighborGiftCategory::Creatures);
    // 已开放服装、家具与其他分类参与自动回退检索，品质护栏仍全程硬拦截炫彩与非白名单金品。
    push_unique(DailyNeighborGiftCategory::Furniture);
    push_unique(DailyNeighborGiftCategory::Clothing);
    push_unique(DailyNeighborGiftCategory::Other);
    return tabs;
}

bool is_extended_gift_scroll_tab(DailyNeighborGiftCategory cat) noexcept {
    return cat == DailyNeighborGiftCategory::Furniture ||
           cat == DailyNeighborGiftCategory::Clothing ||
           cat == DailyNeighborGiftCategory::Other;
}

GiftScrollBudget compute_gift_scroll_budget(DailyNeighborGiftCategory tab,
                                            GiftGridFilterScope filter,
                                            GiftScrollBudgetMode mode) noexcept {
    if (mode != GiftScrollBudgetMode::ExtendedBudget) {
        return GiftScrollBudget{
            kMaxGiftGridPages - 1,
            kGiftBaseTimeoutS,
            kGiftBaseTimeoutS,
        };
    }
    // PR #1887：仅「全部」未筛选视图（家具/服装/自动扩展全量扫页）允许 30 次下滑与 45s；
    // 具体子分类或较窄页签限制在 5 次下滑与 12s，整次访问总超时统一扩展至 105s。
    const bool unfiltered_all =
        (filter == GiftGridFilterScope::All) &&
        (tab == DailyNeighborGiftCategory::Furniture ||
         tab == DailyNeighborGiftCategory::Clothing ||
         tab == DailyNeighborGiftCategory::Auto);
    return GiftScrollBudget{
        unfiltered_all ? kBudgetAllScrolls : kBudgetFilterScrolls,
        unfiltered_all ? kBudgetAllTimeoutS : kBudgetItemTimeoutS,
        kGiftBaseTimeoutS + kBudgetAllTimeoutS,
    };
}

GiftGridScrollState GiftGridScrollState::start(const GiftScrollBudget& budget,
                                               double now_s,
                                               double total_deadline_s) noexcept {
    const int limit = std::max(0, budget.scroll_limit);
    const double item_dl = std::min(total_deadline_s, now_s + std::max(0.0, budget.item_timeout_s));
    GiftGridScrollState st{};
    st.scroll_limit = limit;
    st.remaining_scrolls = limit;
    st.page = 0;
    st.stagnant_retry_used = false;
    st.item_deadline_s = item_dl;
    st.total_deadline_s = total_deadline_s;
    return st;
}

double GiftGridScrollState::effective_deadline_s() const noexcept {
    return std::min(item_deadline_s, total_deadline_s);
}

bool GiftGridScrollState::is_expired(double now_s) const noexcept {
    return now_s >= effective_deadline_s();
}

bool GiftGridScrollState::can_scan_current_page(double now_s) const noexcept {
    return !is_expired(now_s) && page <= scroll_limit;
}

bool GiftGridScrollState::try_consume_stagnant_page1_retry(bool grid_is_full, double now_s) noexcept {
    if (is_expired(now_s)) return false;
    if (page != 1 || stagnant_retry_used || !grid_is_full || remaining_scrolls <= 0) {
        return false;
    }
    stagnant_retry_used = true;
    --remaining_scrolls;
    return true;
}

bool GiftGridScrollState::try_consume_next_scroll(double now_s) noexcept {
    if (is_expired(now_s) || remaining_scrolls <= 0) {
        return false;
    }
    --remaining_scrolls;
    ++page;
    return true;
}

// 执行「每日送礼」：进入赠礼界面，支持多页背包下滑翻页检索与 PR #1887 扩展预算/超时护栏；
// 优先级：用户自选物品 > 友邻最爱物品 > 友邻喜爱标签 > 中立安全回退，硬跳过友邻忌口/讨厌物品与炫彩/非白名单金品，
// 若仍遇隐藏拒收（自动退回赠礼页），自动记录并换下一安全候选继续尝试。
bool execute_neighbor_daily_gift(TaskContext& ctx,
                                 std::string_view target_name,
                                 const DailyNeighborConfig& cfg,
                                 const std::vector<OcrHit>& submenu_hits,
                                 const BackpackItemRecognizer* recognizer_override) {
    std::optional<OcrHit> gift_entry;
    for (const auto& h : submenu_hits) {
        if (is_gift_entry_choice(h.text)) {
            gift_entry = h;
            break;
        }
    }
    if (!gift_entry.has_value()) {
        detail::emit_warn(ctx, "每日友邻：二级菜单未找到送礼入口");
        return false;
    }

    if (!ctx.touch->click(gift_entry->box.center().x, gift_entry->box.center().y)) return false;
    sleep_interruptible(ctx, 1.15);

    const Point advance_pt = detail::map_pt_720(*ctx.mapper, 640.0, 540.0);
    bool gift_ui_ready = false;
    for (int wait_step = 0; wait_step < 6 && !ctx.should_stop(); ++wait_step) {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) break;
        if (is_gift_screen_open(ctx, cap.value.view())) {
            gift_ui_ready = true;
            break;
        }
        (void)ctx.touch->click(advance_pt.x, advance_pt.y);
        sleep_interruptible(ctx, 0.85);
    }
    if (!gift_ui_ready) {
        detail::emit_warn(ctx, "每日友邻：未能进入「赠礼」背包界面");
        return false;
    }

    const BackpackItemRecognizer* bp = recognizer_override;
    if (bp == nullptr && ctx.coastal_ai != nullptr) {
        bp = ctx.coastal_ai->resolve_backpack_item_recognizer(ctx.resolver);
    }
    const BackpackPrototypeBank* bank = (bp != nullptr && bp->bank_ready()) ? &bp->bank() : nullptr;

    const Rect card_roi = detail::map_720(*ctx.mapper, 500.0, 165.0, 300.0, 370.0);
    const Rect grid_roi = detail::map_720(*ctx.mapper, 830.0, 80.0, 340.0, 315.0);
    const Point scroll_from = detail::map_pt_720(*ctx.mapper, 1000.0, 345.0);
    const Point scroll_to = detail::map_pt_720(*ctx.mapper, 1000.0, 125.0);
    // 首屏翻页（page == 1）遇停滞时左偏避开右中浮层，避免误判已到底部。
    const Point retry_scroll_from = detail::map_pt_720(*ctx.mapper, 915.0, 350.0);
    const Point retry_scroll_to = detail::map_pt_720(*ctx.mapper, 915.0, 130.0);

    const auto now_s = [&]() -> double {
        return ctx.clock != nullptr ? ctx.clock->now_s() : 0.0;
    };
    const auto tabs = build_gift_tab_order(target_name, cfg.gift_category);
    const bool visit_uses_extended_scan =
        std::any_of(tabs.begin(), tabs.end(), is_extended_gift_scroll_tab);
    const double total_timeout_s =
        visit_uses_extended_scan ? (kGiftBaseTimeoutS + kBudgetAllTimeoutS) : kGiftBaseTimeoutS;
    const double total_deadline_s = now_s() + total_timeout_s;

    const auto bp_unavailable = [&]() -> bool {
        return bp == nullptr || !bp->ready() || bp->circuit_open();
    };
    const auto should_skip_extended_tab_fail_closed = [&](DailyNeighborGiftCategory tab) -> bool {
        return cfg.gift_category == DailyNeighborGiftCategory::Auto &&
               is_extended_gift_scroll_tab(tab) &&
               bp_unavailable();
    };
    const auto make_slot_rect = [&](const ImageView& frame, int r, int c) -> Rect {
        const Point slot_720 = gift_grid_slot_center_720(r, c);
        return detail::map_720(*ctx.mapper,
                               static_cast<double>(slot_720.x) - 32.0,
                               static_cast<double>(slot_720.y) - 32.0,
                               64.0,
                               64.0)
            .clamped(frame.width(), frame.height());
    };

    auto start_tab_scroll_state = [&](DailyNeighborGiftCategory tab) -> GiftGridScrollState {
        const GiftScrollBudgetMode mode = is_extended_gift_scroll_tab(tab)
                                              ? GiftScrollBudgetMode::ExtendedBudget
                                              : GiftScrollBudgetMode::Standard;
        const GiftGridFilterScope filter = (tab == DailyNeighborGiftCategory::Other)
                                               ? GiftGridFilterScope::Subcategory
                                               : GiftGridFilterScope::All;
        const GiftScrollBudget budget = compute_gift_scroll_budget(tab, filter, mode);
        return GiftGridScrollState::start(budget, now_s(), total_deadline_s);
    };

    std::set<std::string> rejected_titles;

    struct BestCandidate {
        bool valid = false;
        int row = 0;
        int col = 0;
        GiftCardScore score{};
        std::string title;
    };

    auto open_tab = [&](DailyNeighborGiftCategory tab, Image& out_frame) -> bool {
        const Point tab_720 = gift_category_tab_center_720(tab);
        const Point tab_pt = detail::map_pt_720(
            *ctx.mapper, static_cast<double>(tab_720.x), static_cast<double>(tab_720.y));
        (void)ctx.touch->click(tab_pt.x, tab_pt.y);
        sleep_interruptible(ctx, 0.55);
        auto tc = ctx.frames->capture();
        if (!tc.ok() || tc.value.empty()) return false;
        out_frame = std::move(tc.value);
        return true;
    };

    auto advance_to_next_page = [&](GiftGridScrollState& scroll_state, Image& page_frame) -> bool {
        if (!scroll_state.try_consume_next_scroll(now_s())) return false;
        if (!ctx.touch->swipe(scroll_from.x, scroll_from.y, scroll_to.x, scroll_to.y, 420)) return false;
        sleep_interruptible(ctx, 0.55);
        if (ctx.should_stop() || scroll_state.is_expired(now_s())) return false;
        auto nc = ctx.frames->capture();
        if (!nc.ok() || nc.value.empty()) return false;
        double diff = roi_mean_abs_diff(page_frame.view(), nc.value.view(), grid_roi);
        if (diff >= 3.0) {
            page_frame = std::move(nc.value);
            return true;
        }
        // page == 1 且底行排满时消耗 1 次剩余翻页配额执行偏移重试，重试后仍停滞则确认到底。
        const bool grid_full = gift_grid_bottom_row_full(nc.value.view(), *ctx.mapper);
        if (!scroll_state.try_consume_stagnant_page1_retry(grid_full, now_s())) {
            return false;
        }
        if (!ctx.touch->swipe(retry_scroll_from.x, retry_scroll_from.y,
                              retry_scroll_to.x, retry_scroll_to.y, 520)) {
            return false;
        }
        sleep_interruptible(ctx, 0.55);
        if (ctx.should_stop() || scroll_state.is_expired(now_s())) return false;
        auto rc = ctx.frames->capture();
        if (!rc.ok() || rc.value.empty()) return false;
        diff = roi_mean_abs_diff(page_frame.view(), rc.value.view(), grid_roi);
        if (diff >= 3.0) {
            page_frame = std::move(rc.value);
            return true;
        }
        return false;
    };

    auto send_recorded_slot_on_current_page =
        [&](const BestCandidate& cand,
            const std::vector<std::string>& pass_preferred_items,
            Image& page_frame,
            bool* out_rejected = nullptr) -> bool {
        if (out_rejected != nullptr) *out_rejected = false;
        const Point slot_720 = gift_grid_slot_center_720(cand.row, cand.col);
        const Rect slot_rect = make_slot_rect(page_frame.view(), cand.row, cand.col);
        const bool allow_whitelisted_gold = !pass_preferred_items.empty();
        const Point slot_pt = detail::map_pt_720(
            *ctx.mapper, static_cast<double>(slot_720.x), static_cast<double>(slot_720.y));
        if (!ctx.touch->click(slot_pt.x, slot_pt.y)) return false;
        sleep_interruptible(ctx, 0.55);
        auto cc = ctx.frames->capture();
        if (!cc.ok() || cc.value.empty()) return false;
        const auto chits = detail::ocr_roi(ctx, cc.value.view(), card_roi);
        const auto send_hit = detail::find_ocr_any(chits, {"赠送", "送出"});
        if (!send_hit.has_value()) return false;
        const std::string card_title = extract_gift_card_title(chits);
        if (!card_title.empty() && rejected_titles.count(card_title) > 0) return false;
        const auto card_texts = collect_gift_card_texts(chits);
        // 点击赠送前最终品质复核：严禁因模型漏判或传统回退路径误送炫彩/非白名单金品。
        if (is_legacy_gift_slot_rarity_blocked(
                page_frame.view(), slot_rect, card_texts, card_title, cfg, allow_whitelisted_gold, bank)) {
            return false;
        }
        // 二次安全带：即便模型命中也复核弹窗 OCR，硬拦截仅在详情标签中出现的友邻忌口。
        const GiftCardScore ocr_sc = score_gift_card_with_bank(
            target_name, chits, pass_preferred_items, cfg.prefer_favorite_gift, bank);
        if (ocr_sc.tier < 0) {
            if (!cand.title.empty()) rejected_titles.insert(cand.title);
            if (!card_title.empty()) rejected_titles.insert(card_title);
            return false;
        }
        bool rejected = false;
        if (try_send_selected_gift(ctx, target_name, send_hit->box.center(), rejected, page_frame)) {
            const std::string& reason = !cand.score.matched_reason.empty()
                                            ? cand.score.matched_reason
                                            : ocr_sc.matched_reason;
            detail::emit_info(ctx, "每日友邻：已向「" + std::string(target_name) + "」赠送" +
                                       (reason.empty() ? "物品" : ("（" + reason + "）")));
            return true;
        }
        if (rejected) {
            if (out_rejected != nullptr) *out_rejected = true;
            if (!cand.title.empty()) rejected_titles.insert(cand.title);
            if (!card_title.empty()) rejected_titles.insert(card_title);
            detail::emit_info(ctx, "每日友邻：友邻「" + std::string(target_name) + "」拒收当前物品，自动更换候选");
        }
        return false;
    };

    auto probe_pass0_slot_legacy = [&](int r, int c, const GiftGridScrollState& scroll_state, Image& page_frame) -> bool {
        if (scroll_state.is_expired(now_s())) return false;
        const Point slot_720 = gift_grid_slot_center_720(r, c);
        if (!gift_slot_looks_non_empty(page_frame.view(), *ctx.mapper, slot_720)) return false;
        const Rect slot_rect = make_slot_rect(page_frame.view(), r, c);
        // 炫彩槽位点击前直接跳过；金品槽位在 Pass 0 需先翻开详情卡核对是否命中自选白名单。
        if (classify_legacy_gift_slot_pixels(page_frame.view(), slot_rect) ==
            LegacyGiftSlotPixelRarity::Radiant) {
            return false;
        }
        const Point slot_pt = detail::map_pt_720(
            *ctx.mapper, static_cast<double>(slot_720.x), static_cast<double>(slot_720.y));
        if (!ctx.touch->click(slot_pt.x, slot_pt.y)) return false;
        sleep_interruptible(ctx, 0.55);
        auto cc = ctx.frames->capture();
        if (!cc.ok() || cc.value.empty()) return false;
        const auto card_hits = detail::ocr_roi(ctx, cc.value.view(), card_roi);
        const auto send_hit = detail::find_ocr_any(card_hits, {"赠送", "送出"});
        if (!send_hit.has_value()) return false;
        const std::string title = extract_gift_card_title(card_hits);
        if (!title.empty() && rejected_titles.count(title) > 0) return false;
        const auto card_texts = collect_gift_card_texts(card_hits);
        if (is_legacy_gift_slot_rarity_blocked(
                page_frame.view(), slot_rect, card_texts, title, cfg, /*allow_whitelisted_gold=*/true, bank)) {
            return false;
        }
        const GiftCardScore sc = score_gift_card_with_bank(
            target_name, card_hits, cfg.preferred_gift_names, cfg.prefer_favorite_gift, bank);
        if (sc.tier >= 3) {
            if (is_legacy_gift_slot_rarity_blocked(
                    page_frame.view(), slot_rect, card_texts, title, cfg, /*allow_whitelisted_gold=*/true, bank)) {
                return false;
            }
            bool rejected = false;
            if (try_send_selected_gift(ctx, target_name, send_hit->box.center(), rejected, page_frame)) {
                detail::emit_info(ctx, "每日友邻：已按自选列表向「" + std::string(target_name) +
                                           "」赠送（" + sc.matched_reason + "）");
                return true;
            }
            if (rejected && !title.empty()) rejected_titles.insert(title);
        }
        return false;
    };

    // Pass 0：用户显式自选物品列表（按目标分类或自动全 6 页签顺序多页下滑查找，命中立即赠送）
    if (!cfg.preferred_gift_names.empty()) {
        for (DailyNeighborGiftCategory tab : tabs) {
            if (ctx.should_stop() || now_s() >= total_deadline_s) break;
            Image page_frame;
            if (!open_tab(tab, page_frame)) continue;
            GiftGridScrollState scroll_state = start_tab_scroll_state(tab);
            while (!ctx.should_stop() && scroll_state.can_scan_current_page(now_s())) {
                const auto model_preds = scan_gift_page_with_model(page_frame.view(), *ctx.mapper, bp, tab);
                if (model_preds.has_value()) {
                    std::vector<BestCandidate> immediate_hits;
                    std::vector<std::pair<int, int>> uncertain_slots;
                    for (int r = 0; r < 4; ++r) {
                        for (int c = 0; c < 4; ++c) {
                            const auto& pred = (*model_preds)[static_cast<std::size_t>(r * 4 + c)];
                            if (pred.is_empty()) continue;
                            if (is_gift_prediction_rarity_blocked(
                                    pred, cfg.preferred_gift_names, bank, /*allow_uncertain_gold_for_custom_pass=*/true)) {
                                continue;
                            }
                            if (pred.is_high_confidence()) {
                                if (!pred.canonical_name.empty() && rejected_titles.count(pred.canonical_name) > 0) {
                                    continue;
                                }
                                const GiftCardScore sc = score_gift_item_for_neighbor(
                                    target_name, pred.canonical_name, cfg.preferred_gift_names,
                                    cfg.prefer_favorite_gift, bank);
                                if (sc.tier >= 3) {
                                    immediate_hits.push_back(BestCandidate{true, r, c, sc, pred.canonical_name});
                                }
                            } else {
                                uncertain_slots.emplace_back(r, c);
                            }
                        }
                    }
                    for (const auto& hit : immediate_hits) {
                        if (ctx.should_stop() || scroll_state.is_expired(now_s())) break;
                        if (send_recorded_slot_on_current_page(hit, cfg.preferred_gift_names, page_frame)) {
                            return true;
                        }
                    }
                    for (const auto& [r, c] : uncertain_slots) {
                        if (ctx.should_stop() || scroll_state.is_expired(now_s())) break;
                        if (probe_pass0_slot_legacy(r, c, scroll_state, page_frame)) return true;
                    }
                } else {
                    for (int r = 0; r < 4 && !ctx.should_stop() && !scroll_state.is_expired(now_s()); ++r) {
                        for (int c = 0; c < 4 && !ctx.should_stop() && !scroll_state.is_expired(now_s()); ++c) {
                            if (probe_pass0_slot_legacy(r, c, scroll_state, page_frame)) return true;
                        }
                    }
                }
                if (!advance_to_next_page(scroll_state, page_frame)) break;
            }
        }
    }

    // Pass 1：按友邻偏好与配置分类顺序扫描页签（Auto 涵盖家具/服装/其他，按翻页配额与超时预算控制扫描上限）：
    // - 命中友邻最爱（tier=2）立即赠送；
    // - 命中喜爱标签（tier=1）记入本页最佳，扫完本页未见最爱时立即赠送该喜爱物品；
    // - 全程硬跳过命中友邻忌口标签（tier=-1）与炫彩/非白名单金品的物品。
    bool had_any_neutral = false;
    const std::vector<std::string> kNoCustomPreferred{};
    for (DailyNeighborGiftCategory tab : tabs) {
        if (ctx.should_stop() || now_s() >= total_deadline_s) break;
        if (should_skip_extended_tab_fail_closed(tab)) {
            detail::emit_info(ctx, "每日友邻：背包物品模型不可用或已熔断，自动模式安全跳过扩展分类页签");
            continue;
        }
        Image page_frame;
        if (!open_tab(tab, page_frame)) continue;

        GiftGridScrollState scroll_state = start_tab_scroll_state(tab);
        int rejections_in_tab = 0;
        while (!ctx.should_stop() && scroll_state.can_scan_current_page(now_s())) {
            BestCandidate page_best_liked{};
            BestCandidate page_first_neutral{};

            auto probe_pass1_slot_legacy = [&](int r, int c) -> bool {
                if (scroll_state.is_expired(now_s())) return false;
                const Point slot_720 = gift_grid_slot_center_720(r, c);
                if (!gift_slot_looks_non_empty(page_frame.view(), *ctx.mapper, slot_720)) return false;
                const Rect slot_rect = make_slot_rect(page_frame.view(), r, c);
                if (is_legacy_gift_slot_rarity_blocked(
                        page_frame.view(), slot_rect, {}, {}, cfg, /*allow_whitelisted_gold=*/false, bank)) {
                    return false;
                }

                const Point slot_pt = detail::map_pt_720(
                    *ctx.mapper, static_cast<double>(slot_720.x), static_cast<double>(slot_720.y));
                if (!ctx.touch->click(slot_pt.x, slot_pt.y)) return false;
                sleep_interruptible(ctx, 0.55);

                auto cc = ctx.frames->capture();
                if (!cc.ok() || cc.value.empty()) return false;
                const auto card_hits = detail::ocr_roi(ctx, cc.value.view(), card_roi);
                const auto send_hit = detail::find_ocr_any(card_hits, {"赠送", "送出"});
                if (!send_hit.has_value()) return false;

                const std::string title = extract_gift_card_title(card_hits);
                if (!title.empty() && rejected_titles.count(title) > 0) return false;
                const auto card_texts = collect_gift_card_texts(card_hits);
                if (is_legacy_gift_slot_rarity_blocked(
                        page_frame.view(), slot_rect, card_texts, title, cfg, /*allow_whitelisted_gold=*/false, bank)) {
                    return false;
                }

                const GiftCardScore sc = score_gift_card_with_bank(
                    target_name, card_hits, kNoCustomPreferred, cfg.prefer_favorite_gift, bank);
                if (sc.tier < 0) {
                    if (!title.empty()) rejected_titles.insert(title);
                    return false; // 硬跳过友邻讨厌/忌口标签
                }

                // 命中友邻最爱（tier>=2），或关闭喜爱优先时的首个安全项 -> 立即赠送！
                if (sc.tier >= 2 || !cfg.prefer_favorite_gift) {
                    if (is_legacy_gift_slot_rarity_blocked(
                            page_frame.view(), slot_rect, card_texts, title, cfg, /*allow_whitelisted_gold=*/false, bank)) {
                        return false;
                    }
                    bool rejected = false;
                    if (try_send_selected_gift(ctx, target_name, send_hit->box.center(), rejected, page_frame)) {
                        detail::emit_info(ctx, "每日友邻：已向「" + std::string(target_name) + "」赠送" +
                                                   (sc.matched_reason.empty() ? "安全物品" : ("喜爱物品（" + sc.matched_reason + "）")));
                        return true;
                    }
                    if (rejected) {
                        ++rejections_in_tab;
                        if (!title.empty()) rejected_titles.insert(title);
                        detail::emit_info(ctx, "每日友邻：友邻「" + std::string(target_name) +
                                                   "」拒收当前物品，自动更换物品/分类重试");
                    }
                    return false;
                }

                if (sc.tier == 1 && (!page_best_liked.valid || sc.score > page_best_liked.score.score)) {
                    page_best_liked = BestCandidate{true, r, c, sc, title};
                } else if (sc.tier == 0 && !page_first_neutral.valid) {
                    page_first_neutral = BestCandidate{true, r, c, sc, title};
                    had_any_neutral = true;
                }
                return false;
            };

            const auto model_preds = scan_gift_page_with_model(page_frame.view(), *ctx.mapper, bp, tab);
            if (model_preds.has_value()) {
                std::vector<BestCandidate> immediate_hits;
                std::vector<std::pair<int, int>> uncertain_slots;
                std::vector<std::pair<int, int>> high_neutral_slots;
                for (int r = 0; r < 4; ++r) {
                    for (int c = 0; c < 4; ++c) {
                        const auto& pred = (*model_preds)[static_cast<std::size_t>(r * 4 + c)];
                        if (pred.is_empty()) continue;
                        if (is_gift_prediction_rarity_blocked(
                                pred, cfg.preferred_gift_names, bank, /*allow_uncertain_gold_for_custom_pass=*/false)) {
                            continue;
                        }
                        if (pred.is_high_confidence()) {
                            if (!pred.canonical_name.empty() && rejected_titles.count(pred.canonical_name) > 0) {
                                continue;
                            }
                            const GiftCardScore sc = score_gift_item_for_neighbor(
                                target_name, pred.canonical_name, kNoCustomPreferred,
                                cfg.prefer_favorite_gift, bank);
                            if (sc.tier < 0) continue;
                            if (sc.tier >= 2 || !cfg.prefer_favorite_gift) {
                                immediate_hits.push_back(BestCandidate{true, r, c, sc, pred.canonical_name});
                            } else if (sc.tier == 1 &&
                                       (!page_best_liked.valid || sc.score > page_best_liked.score.score)) {
                                page_best_liked = BestCandidate{true, r, c, sc, pred.canonical_name};
                            } else if (sc.tier == 0) {
                                high_neutral_slots.emplace_back(r, c);
                                if (!page_first_neutral.valid) {
                                    page_first_neutral = BestCandidate{true, r, c, sc, pred.canonical_name};
                                    had_any_neutral = true;
                                }
                            }
                        } else {
                            uncertain_slots.emplace_back(r, c);
                        }
                    }
                }

                for (const auto& hit : immediate_hits) {
                    if (ctx.should_stop() || rejections_in_tab >= 2 || scroll_state.is_expired(now_s())) break;
                    bool rejected = false;
                    if (send_recorded_slot_on_current_page(hit, kNoCustomPreferred, page_frame, &rejected)) {
                        return true;
                    }
                    if (rejected) ++rejections_in_tab;
                }

                for (const auto& [r, c] : uncertain_slots) {
                    if (ctx.should_stop() || rejections_in_tab >= 2 || scroll_state.is_expired(now_s())) break;
                    if (probe_pass1_slot_legacy(r, c)) return true;
                }

                // 仅当本页既无最爱(tier>=2)也无离线可判定的喜爱标签(tier==1)时，对剩余高置信中立槽补查详情卡，
                // 以覆盖仅在卡片标签中出现的偏好（如「饮品」「甜点」「烧烤」「炖菜」及颜色），同时保持命中快路径零多余点击。
                if (cfg.prefer_favorite_gift && immediate_hits.empty() && !page_best_liked.valid) {
                    for (const auto& [r, c] : high_neutral_slots) {
                        if (ctx.should_stop() || rejections_in_tab >= 2 || scroll_state.is_expired(now_s())) break;
                        if (probe_pass1_slot_legacy(r, c)) return true;
                    }
                }
            } else {
                if (should_skip_extended_tab_fail_closed(tab)) {
                    detail::emit_info(ctx, "每日友邻：背包物品模型不可用或已熔断，自动模式安全跳过扩展分类页签");
                    break;
                }
                for (int r = 0; r < 4 && !ctx.should_stop() && !scroll_state.is_expired(now_s()); ++r) {
                    for (int c = 0; c < 4 && !ctx.should_stop() && !scroll_state.is_expired(now_s()); ++c) {
                        if (rejections_in_tab >= 2) break;
                        if (probe_pass1_slot_legacy(r, c)) return true;
                    }
                    if (rejections_in_tab >= 2) break;
                }
            }

            if (rejections_in_tab >= 2 || ctx.should_stop() || scroll_state.is_expired(now_s())) break;
            if (page_best_liked.valid) {
                bool rejected = false;
                if (send_recorded_slot_on_current_page(page_best_liked, kNoCustomPreferred, page_frame, &rejected)) {
                    return true;
                }
                ++rejections_in_tab;
                if (rejections_in_tab >= 2) break;
            }
            // 未找到最爱/喜爱项时，若仍有剩余翻页配额且未超时则继续下滑；否则先扫描其余页签，最后统一中立兜底。
            if (!advance_to_next_page(scroll_state, page_frame)) break;
        }
    }

    // Pass 2（中立安全兜底）：开启「优先喜爱」但背包中无任何最爱/喜爱项时，按顺序回到首屏赠送首个中立非忌口物品。
    if (cfg.prefer_favorite_gift && had_any_neutral && !ctx.should_stop() && now_s() < total_deadline_s) {
        for (DailyNeighborGiftCategory tab : tabs) {
            if (ctx.should_stop() || now_s() >= total_deadline_s) break;
            if (should_skip_extended_tab_fail_closed(tab)) {
                detail::emit_info(ctx, "每日友邻：背包物品模型不可用或已熔断，自动模式安全跳过扩展分类页签");
                continue;
            }
            Image page_frame;
            if (!open_tab(tab, page_frame)) continue;
            int rejections_in_tab = 0;

            auto probe_pass2_slot_legacy = [&](int r, int c) -> bool {
                if (now_s() >= total_deadline_s) return false;
                const Point slot_720 = gift_grid_slot_center_720(r, c);
                if (!gift_slot_looks_non_empty(page_frame.view(), *ctx.mapper, slot_720)) return false;
                const Rect slot_rect = make_slot_rect(page_frame.view(), r, c);
                if (is_legacy_gift_slot_rarity_blocked(
                        page_frame.view(), slot_rect, {}, {}, cfg, /*allow_whitelisted_gold=*/false, bank)) {
                    return false;
                }
                const Point slot_pt = detail::map_pt_720(
                    *ctx.mapper, static_cast<double>(slot_720.x), static_cast<double>(slot_720.y));
                if (!ctx.touch->click(slot_pt.x, slot_pt.y)) return false;
                sleep_interruptible(ctx, 0.55);
                auto cc = ctx.frames->capture();
                if (!cc.ok() || cc.value.empty()) return false;
                const auto card_hits = detail::ocr_roi(ctx, cc.value.view(), card_roi);
                const auto send_hit = detail::find_ocr_any(card_hits, {"赠送", "送出"});
                if (!send_hit.has_value()) return false;
                const std::string title = extract_gift_card_title(card_hits);
                if (!title.empty() && rejected_titles.count(title) > 0) return false;
                const auto card_texts = collect_gift_card_texts(card_hits);
                if (is_legacy_gift_slot_rarity_blocked(
                        page_frame.view(), slot_rect, card_texts, title, cfg, /*allow_whitelisted_gold=*/false, bank)) {
                    return false;
                }
                const GiftCardScore sc = score_gift_card_with_bank(
                    target_name, card_hits, kNoCustomPreferred, /*prefer_favorite=*/true, bank);
                if (sc.tier < 0) return false;
                if (is_legacy_gift_slot_rarity_blocked(
                        page_frame.view(), slot_rect, card_texts, title, cfg, /*allow_whitelisted_gold=*/false, bank)) {
                    return false;
                }
                bool rejected = false;
                if (try_send_selected_gift(ctx, target_name, send_hit->box.center(), rejected, page_frame)) {
                    detail::emit_info(ctx, "每日友邻：背包未见「" + std::string(target_name) +
                                               "」专属喜爱物品，已安全回退赠送中立物品");
                    return true;
                }
                if (rejected) {
                    ++rejections_in_tab;
                    if (!title.empty()) rejected_titles.insert(title);
                }
                return false;
            };

            const auto model_preds = scan_gift_page_with_model(page_frame.view(), *ctx.mapper, bp, tab);
            if (model_preds.has_value()) {
                std::vector<BestCandidate> safe_high_slots;
                std::vector<std::pair<int, int>> uncertain_slots;
                for (int r = 0; r < 4; ++r) {
                    for (int c = 0; c < 4; ++c) {
                        const auto& pred = (*model_preds)[static_cast<std::size_t>(r * 4 + c)];
                        if (pred.is_empty()) continue;
                        if (is_gift_prediction_rarity_blocked(
                                pred, cfg.preferred_gift_names, bank, /*allow_uncertain_gold_for_custom_pass=*/false)) {
                            continue;
                        }
                        if (pred.is_high_confidence()) {
                            if (!pred.canonical_name.empty() && rejected_titles.count(pred.canonical_name) > 0) {
                                continue;
                            }
                            const GiftCardScore sc = score_gift_item_for_neighbor(
                                target_name, pred.canonical_name, kNoCustomPreferred,
                                /*prefer_favorite=*/true, bank);
                            if (sc.tier >= 0) {
                                safe_high_slots.push_back(BestCandidate{true, r, c, sc, pred.canonical_name});
                            }
                        } else {
                            uncertain_slots.emplace_back(r, c);
                        }
                    }
                }
                for (const auto& cand : safe_high_slots) {
                    if (ctx.should_stop() || rejections_in_tab >= 2 || now_s() >= total_deadline_s) break;
                    bool rejected = false;
                    if (send_recorded_slot_on_current_page(cand, kNoCustomPreferred, page_frame, &rejected)) {
                        return true;
                    }
                    if (rejected) ++rejections_in_tab;
                }
                for (const auto& [r, c] : uncertain_slots) {
                    if (ctx.should_stop() || rejections_in_tab >= 2 || now_s() >= total_deadline_s) break;
                    if (probe_pass2_slot_legacy(r, c)) return true;
                }
            } else {
                if (should_skip_extended_tab_fail_closed(tab)) {
                    detail::emit_info(ctx, "每日友邻：背包物品模型不可用或已熔断，自动模式安全跳过扩展分类页签");
                    continue;
                }
                for (int r = 0; r < 4 && !ctx.should_stop() && now_s() < total_deadline_s; ++r) {
                    for (int c = 0; c < 4 && !ctx.should_stop() && now_s() < total_deadline_s; ++c) {
                        if (rejections_in_tab >= 2) break;
                        if (probe_pass2_slot_legacy(r, c)) return true;
                    }
                    if (rejections_in_tab >= 2) break;
                }
            }
        }
    }

    // 未能成功送出时关闭赠礼界面并退出对话，保证不遗留界面状态。
    if (auto ec = ctx.frames->capture(); ec.ok() && !ec.value.empty() && is_gift_screen_open(ctx, ec.value.view())) {
        const Point close_pt = detail::map_pt_720(*ctx.mapper, kGiftCloseX720, kGiftCloseY720);
        (void)ctx.touch->click(close_pt.x, close_pt.y);
        sleep_interruptible(ctx, 0.65);
    }
    const Rect choice_roi = ctx.mapper->has_roi("dialogue_choice")
                                ? ctx.mapper->roi("dialogue_choice")
                                : detail::map_720(*ctx.mapper, 680.0, 140.0, 580.0, 420.0);
    const Rect modal_btns_roi = ctx.mapper->has_roi("modal_buttons")
                                    ? ctx.mapper->roi("modal_buttons")
                                    : detail::map_720(*ctx.mapper, 280.0, 380.0, 720.0, 220.0);
    const Rect modal_title_roi = ctx.mapper->has_roi("modal_title")
                                     ? ctx.mapper->roi("modal_title")
                                     : detail::map_720(*ctx.mapper, 280.0, 120.0, 720.0, 180.0);
    (void)routine::wait_dialogue_exit(ctx, choice_roi, modal_btns_roi, modal_title_roi, target_name);
    return false;
}

std::string canonicalize_neighbor_name(std::string_view raw) {
    const std::string s = trim_name_ws(raw);
    if (s.empty()) return {};
    if (s == "棉朵莉" || s == "棉朵" || s == "绵朵") return "绵朵莉";
    if (s == "萨菲里") return "萨飞里";
    if (s == "媞卡") return "缇卡";
    if (s == "热贝儿") return "热贝尔";
    if (s == "莎莎") return "艾莎莎尼";
    return s;
}

std::vector<std::string> parse_neighbor_gift_item_list(std::string_view raw) {
    std::vector<std::string> out;
    std::set<std::string> seen;
    auto push = [&](std::string_view part) {
        std::string clean = trim_name_ws(part);
        if (!clean.empty() && seen.insert(clean).second) {
            out.push_back(std::move(clean));
        }
    };
    std::size_t start = 0;
    std::size_t i = 0;
    while (i < raw.size()) {
        if (raw[i] == ',' || raw[i] == ';' || raw[i] == '\n' || raw[i] == '\r') {
            push(raw.substr(start, i - start));
            ++i;
            start = i;
            continue;
        }
        if (is_utf8_chinese_comma_at(raw, i)) {
            push(raw.substr(start, i - start));
            i += 3;
            start = i;
            continue;
        }
        ++i;
    }
    push(raw.substr(start));
    return out;
}

DailyNeighborConfig DailyNeighborConfig::from_json(std::string_view json) {
    DailyNeighborConfig cfg;
    const auto parsed = parse_json(json);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& obj = parsed.value;

    if (const auto* v = obj.find("neighbor_plan"); v != nullptr) {
        if (v->is_string()) {
            const std::string raw = common::trim_ascii(v->as_string());
            if (!raw.empty()) {
                if (raw.front() == '[' || raw.front() == '{') {
                    if (const auto nested = parse_json(raw); nested.ok()) {
                        const JsonValue* arr = nested.value.is_array()
                                                   ? &nested.value
                                                   : (nested.value.is_object() ? nested.value.find("entries") : nullptr);
                        if (arr != nullptr && arr->is_array()) {
                            for (const auto& item : arr->as_array()) {
                                if (!item.is_object()) continue;
                                const auto* nv = item.find("name");
                                if (nv == nullptr || !nv->is_string()) continue;
                                std::string name = canonicalize_neighbor_name(nv->as_string());
                                if (name.empty()) continue;
                                const bool c = item.find("chat") ? item.find("chat")->as_bool(true) : true;
                                const bool g = item.find("gift") ? item.find("gift")->as_bool(true) : true;
                                cfg.entries.push_back(DailyNeighborTargetRule{std::move(name), c, g});
                            }
                        }
                    }
                } else {
                    parse_compact_neighbor_plan(raw, cfg.entries);
                }
            }
        } else if (v->is_array()) {
            for (const auto& item : v->as_array()) {
                if (!item.is_object()) continue;
                const auto* nv = item.find("name");
                if (nv == nullptr || !nv->is_string()) continue;
                std::string name = canonicalize_neighbor_name(nv->as_string());
                if (name.empty()) continue;
                const bool c = item.find("chat") ? item.find("chat")->as_bool(true) : true;
                const bool g = item.find("gift") ? item.find("gift")->as_bool(true) : true;
                cfg.entries.push_back(DailyNeighborTargetRule{std::move(name), c, g});
            }
        }
        cfg.custom_selection = !cfg.entries.empty();
    }

    if (const auto* v = obj.find("prefer_favorite_gift"); v != nullptr) {
        if (v->is_bool()) {
            cfg.prefer_favorite_gift = v->as_bool(true);
        } else if (v->is_string()) {
            const std::string low = common::to_lower_ascii(common::trim_ascii(v->as_string()));
            cfg.prefer_favorite_gift = !(low == "false" || low == "off" || low == "0" || low == "no");
        }
    }

    if (const auto* v = obj.find("gift_category"); v != nullptr && v->is_string()) {
        const std::string cat = common::to_lower_ascii(common::trim_ascii(v->as_string()));
        if (cat == "materials") cfg.gift_category = DailyNeighborGiftCategory::Materials;
        else if (cat == "consumables") cfg.gift_category = DailyNeighborGiftCategory::Consumables;
        else if (cat == "creatures") cfg.gift_category = DailyNeighborGiftCategory::Creatures;
        else if (cat == "clothing") cfg.gift_category = DailyNeighborGiftCategory::Clothing;
        else if (cat == "furniture") cfg.gift_category = DailyNeighborGiftCategory::Furniture;
        else if (cat == "other") cfg.gift_category = DailyNeighborGiftCategory::Other;
        else cfg.gift_category = DailyNeighborGiftCategory::Auto;
    }

    if (const auto* v = obj.find("gift_items"); v != nullptr && v->is_string()) {
        cfg.preferred_gift_names = parse_neighbor_gift_item_list(v->as_string());
    }

    if (const auto* v = obj.find("nav_timeout_s"); v != nullptr) {
        if (v->is_number()) {
            cfg.nav_timeout_s = std::clamp(v->as_double(60.0), 15.0, 300.0);
        } else if (v->is_string()) {
            try {
                cfg.nav_timeout_s = std::clamp(std::stod(common::trim_ascii(v->as_string())), 15.0, 300.0);
            } catch (...) {
            }
        }
    }

    if (const auto* v = obj.find("use_cached_map"); v != nullptr && v->is_bool()) {
        cfg.use_cached_map = v->as_bool(true);
    }
    if (const auto* v = obj.find("island_id"); v != nullptr && v->is_string()) {
        cfg.island_id = common::trim_ascii(v->as_string());
    }
    if (const auto* v = obj.find("max_neighbors"); v != nullptr && v->is_number()) {
        cfg.max_neighbors = std::clamp(v->as_int(24), 1, 48);
    }
    return cfg;
}

std::optional<DailyNeighborTargetRule> resolve_neighbor_rule(std::string_view neighbor_name,
                                                             const DailyNeighborConfig& cfg) {
    const std::string canonical = canonicalize_neighbor_name(neighbor_name);
    if (canonical.empty()) return std::nullopt;
    if (!cfg.custom_selection) {
        return DailyNeighborTargetRule{canonical, true, true};
    }
    for (const auto& entry : cfg.entries) {
        if (entry.name == canonical || nav::text_matches_resident_name(canonical, entry.name)) {
            return entry;
        }
    }
    return std::nullopt;
}

std::optional<NeighborGiftPreference> lookup_neighbor_gift_preference(std::string_view neighbor_name) {
    const std::string canonical = canonicalize_neighbor_name(neighbor_name);
    if (canonical.empty()) return std::nullopt;

    using C = DailyNeighborGiftCategory;
    static const std::vector<NeighborGiftPreference> kCatalog = {
        {
            "云果",
            {"外婆菜饭", "竹香苹果冰", "苹果", "竹子"},
            {"农牧装饰", "绿色", "红色", "肥料", "肥料袋", "竹制", "神秘的菜", "神秘菜肴"},
            {"黑色", "塑料"},
            {C::Materials, C::Consumables, C::Creatures},
        },
        {
            "伊佐奇",
            {"独角仙", "野趣犬屋", "黄金大兜丸雕像", "独角仙米面包"},
            {"甲虫", "黄色", "街道装饰", "运动", "木制"},
            {"水生生物", "海鱼", "河鱼", "鱼", "古典"},
            {C::Materials, C::Consumables, C::Creatures},
        },
        {
            "蛮蛮",
            {"桃林侠风木人桩", "桃林侠风梅花桩", "专业放映机"},
            {"含水果", "水果", "树生水果", "黑色", "白色", "拖鞋"},
            {"辣椒", "含辣椒"},
            {C::Consumables, C::Materials, C::Creatures},
        },
        {
            "绵朵莉",
            {"杂草", "眠月睡袍", "云朵小饼干", "毛绒天空玩偶"},
            {"玩偶", "蓝色", "白色", "连衣裙", "鲜花", "含鲜花", "含番茄", "番茄"},
            {"金属", "海岸生物", "赶海生物", "含海鲜", "海鲜"},
            {C::Materials, C::Consumables, C::Creatures},
        },
        {
            "幻雪",
            {"星野之境礼服裙", "碧璃水景潭", "羽笔星空书", "小雪棉花娃娃"},
            {"蝴蝶", "书架", "书桌", "连衣裙", "紫色"},
            {"赶海生物", "海岸生物", "菠萝", "含菠萝"},
            {C::Creatures, C::Materials, C::Consumables},
        },
        {
            "热贝尔",
            {"流金石", "轰炸大菇肉", "煎炸大块肉"},
            {"绿色", "石制", "青色", "荤菜", "冰箱"},
            {"素菜", "古典", "塑料"},
            {C::Materials, C::Consumables, C::Creatures},
        },
        {
            "多杰朗",
            {"冬虫夏草煲", "牧流云制帽箱", "牧流云刺绣箱"},
            {"红色", "橙色", "浪漫", "藤草", "藤蔓", "烧烤", "头部饰品", "头戴物", "含海鲜", "海鲜"},
            {"甲虫", "独角仙", "金属"},
            {C::Consumables, C::Materials, C::Creatures},
        },
        {
            "萨飞里",
            {"拾穗麦草垛", "黄花仙人球盆栽", "手作虎斑猫玩偶", "骄阳橙运动鞋", "落日原风滚草"},
            {"烧烤", "棕色", "藤草", "藤蔓"},
            {"浴缸", "饮品"},
            {C::Consumables, C::Materials, C::Creatures},
        },
        {
            "纳蕾娜",
            {"乐谣拾音演出服", "星空街风铃", "潮间曲乐谱架", "澜沙枕椅"},
            {"浴缸", "蓝色", "艺术", "花洒", "饮品", "碎贝壳", "沙滩生物"},
            {"时钟", "辣椒", "含辣椒"},
            {C::Consumables, C::Materials, C::Creatures},
        },
        {
            "哈佩诺",
            {"泊光启航氛围灯", "卡拉红汁炖肉", "卡拉红汁烩肉", "泊光充能书柜", "有电充电桩"},
            {"彩色", "炖菜", "木制", "眼镜"},
            {"玻璃", "笔记本电脑"},
            {C::Consumables, C::Materials, C::Creatures},
        },
        {
            "缇卡",
            {"牛油果", "时尚黑猫眼墨镜", "时尚黑框护目镜", "百果甜甜圈", "果果乐实验箱"},
            {"毛线", "木制", "绿色", "树生水果", "水果", "含水果", "农牧装饰"},
            {"学术用品", "杂草"},
            {C::Consumables, C::Materials, C::Creatures},
        },
        {
            "鹤玉",
            {"鹤长生书法组", "地三鲜", "得闲茶炉", "迎客松种子"},
            {"白色", "黑色", "甜点", "浴缸", "水景"},
            {"荤菜", "含鱼", "含海鲜", "海鲜", "水生生物", "鱼"},
            {C::Consumables, C::Materials, C::Creatures},
        },
    };

    for (const auto& entry : kCatalog) {
        if (entry.canonical_name == canonical || nav::text_matches_resident_name(canonical, entry.canonical_name)) {
            return entry;
        }
    }
    return std::nullopt;
}

GiftCardScore score_gift_item_for_neighbor(std::string_view neighbor_name,
                                           std::string_view title,
                                           const std::vector<std::string>& user_preferred_items,
                                           bool prefer_favorite,
                                           const BackpackPrototypeBank* bank) {
    static constexpr std::array<std::string_view, 6> kMeta = {
        "赠送", "送出", "拥有", "数量", "背包", "喜好清单",
    };
    const std::string clean = trim_name_ws(title);
    if (clean.empty() || common::contains_any(clean, kMeta)) {
        return GiftCardScore{};
    }

    std::vector<std::string> texts;
    texts.reserve(12u);
    auto push_unique = [&](std::string_view tag) {
        if (tag.empty()) return;
        for (const auto& existing : texts) {
            if (existing == tag) return;
        }
        texts.emplace_back(tag);
    };
    push_unique(clean);

    const std::string resolved = (bank != nullptr) ? bank->resolve_alias(clean) : clean;
    if (!resolved.empty() && resolved != clean) {
        push_unique(resolved);
    }

    // Layer A：依据原型库食材词元与生物命名规律补全友邻偏好/忌口标签，避免仅靠单品名漏判水果/海鲜/鱼/蝴蝶/甲虫。
    // 注意：绝不将 raw meat_dish 映射为「荤菜」，因为生鱼与螃蟹均带有 meat_dish 词元。
    if (bank != nullptr) {
        auto enrich_from_tokens = [&](std::string_view key) {
            for (const std::string& tok : bank->resolve_ingredient_tokens(key)) {
                if (tok == "any_fruit") {
                    push_unique("水果");
                    push_unique("含水果");
                } else if (tok == "apple" || tok == "plum" || tok == "avocado" ||
                           tok == "mango" || tok == "cactus_fruit") {
                    push_unique("水果");
                    push_unique("含水果");
                    push_unique("树生水果");
                } else if (tok == "any_fish") {
                    push_unique("鱼");
                    push_unique("含鱼");
                    push_unique("水生生物");
                } else if (tok == "freshwater_fish") {
                    push_unique("鱼");
                    push_unique("含鱼");
                    push_unique("水生生物");
                    push_unique("河鱼");
                } else if (tok == "sea_fish") {
                    push_unique("鱼");
                    push_unique("含鱼");
                    push_unique("水生生物");
                    push_unique("海鱼");
                } else if (tok == "any_seafood" || tok == "crab" || tok == "shrimp" ||
                           tok == "lobster" || tok == "sea_urchin" || tok == "shellfish") {
                    push_unique("海鲜");
                    push_unique("含海鲜");
                    push_unique("海岸生物");
                    push_unique("赶海生物");
                } else if (tok == "flower") {
                    push_unique("鲜花");
                    push_unique("含鲜花");
                } else if (tok == "tomato") {
                    push_unique("番茄");
                    push_unique("含番茄");
                } else if (tok == "chili") {
                    push_unique("辣椒");
                    push_unique("含辣椒");
                } else if (tok == "pineapple") {
                    push_unique("菠萝");
                    push_unique("含菠萝");
                }
            }
        };
        enrich_from_tokens(clean);
        if (!resolved.empty() && resolved != clean) {
            enrich_from_tokens(resolved);
        }
    }

    auto enrich_creature_tags = [&](std::string_view name) {
        if (name.empty()) return;
        // 排除雕像/挂画/发饰/面包/创想卡等非生物制品，避免「木大兜丸像」「蝴蝶结发箍」误标生物标签。
        static constexpr std::array<std::string_view, 8> kNonCreature = {
            "雕像", "挂画", "挂饰", "创想卡", "面包", "发箍", "发饰", "像",
        };
        if (common::contains_any(name, kNonCreature)) return;
        if (name.find("蝶鱼") == std::string::npos && common::ends_with(name, "蝶")) {
            push_unique("蝴蝶");
        }
        static constexpr std::array<std::string_view, 6> kBeetleTokens = {
            "锹", "兜", "金龟", "天牛", "瓢虫", "甲虫",
        };
        if (common::contains_any(name, kBeetleTokens) ||
            common::ends_with(name, "步甲") ||
            common::ends_with(name, "叶甲") ||
            common::ends_with(name, "木甲")) {
            push_unique("甲虫");
        }
    };
    enrich_creature_tags(clean);
    if (!resolved.empty() && resolved != clean) {
        enrich_creature_tags(resolved);
    }

    return score_gift_texts_for_neighbor(
        neighbor_name, texts, user_preferred_items, prefer_favorite, bank);
}

GiftCardScore score_gift_card_for_neighbor(std::string_view neighbor_name,
                                           const std::vector<OcrHit>& card_hits,
                                           const std::vector<std::string>& user_preferred_items,
                                           bool prefer_favorite) {
    return score_gift_card_with_bank(neighbor_name, card_hits, user_preferred_items, prefer_favorite, nullptr);
}

NeighborMapStatus inspect_neighbor_map_panel(const ImageView& frame_bgr,
                                             const CoordMapper& mapper,
                                             const std::vector<OcrHit>& panel_hits) noexcept {
    NeighborMapStatus st{};
    st.track_btn_pt = detail::map_pt_720(mapper, kMapTrackBtnX720, kMapTrackBtnY720);

    std::optional<int> affinity_y720;
    std::optional<int> chat_y720;
    std::optional<int> gift_y720;
    int best_name_y720 = 9999;

    for (const auto& h : panel_hits) {
        const std::string clean = trim_name_ws(h.text);
        if (clean.empty()) continue;
        const int cy720 = to_720_y(h.box.center().y, mapper);

        if (clean.find("取消寻找") != std::string::npos || clean.find("取消追踪") != std::string::npos) {
            st.already_tracking = true;
            st.track_btn_pt = h.box.center();
            continue;
        }
        if (clean.find("寻找") != std::string::npos) {
            st.already_tracking = false;
            st.track_btn_pt = h.box.center();
            continue;
        }
        if (clean.find("亲密度") != std::string::npos) {
            st.has_affinity_panel = true;
            affinity_y720 = cy720;
            continue;
        }
        if (clean.find("闲聊") != std::string::npos) {
            st.has_affinity_panel = true;
            chat_y720 = cy720;
            continue;
        }
        if (clean.find("送礼") != std::string::npos) {
            st.has_affinity_panel = true;
            gift_y720 = cy720;
            continue;
        }
        if (is_panel_meta_text(clean)) continue;
        bool has_non_ascii = false;
        for (unsigned char ch : clean) {
            if (ch >= 0x80) {
                has_non_ascii = true;
                break;
            }
        }
        if (!has_non_ascii || clean.size() < 3) continue;
        if (cy720 >= 265 && cy720 <= 455 && cy720 < best_name_y720) {
            best_name_y720 = cy720;
            st.name = canonicalize_neighbor_name(clean);
        }
    }

    if (st.has_affinity_panel) {
        const double chat_cy = chat_y720.has_value()
                                   ? static_cast<double>(*chat_y720)
                                   : (affinity_y720.has_value() ? static_cast<double>(*affinity_y720 + 35) : 398.0);
        const double gift_cy = gift_y720.has_value()
                                   ? static_cast<double>(*gift_y720)
                                   : (affinity_y720.has_value() ? static_cast<double>(*affinity_y720 + 71) : 434.0);
        const RowVisualStats chat_vis = sample_map_row_visual(frame_bgr, mapper, chat_cy - 16.0, chat_cy + 16.0);
        const RowVisualStats gift_vis = sample_map_row_visual(frame_bgr, mapper, gift_cy - 16.0, gift_cy + 16.0);
        st.chat_done = row_stats_indicate_done(chat_vis);
        st.gift_done = row_stats_indicate_done(gift_vis);
    }
    return st;
}

bool is_gift_entry_choice(std::string_view text) {
    const std::string compact = detail::compact_ascii_ws(text);
    if (compact.empty()) return false;
    static constexpr std::array<std::string_view, 5> kExclude = {
        "喜好清单", "礼物清单", "领奖", "领取", "礼物星",
    };
    if (common::contains_any(compact, kExclude)) return false;
    static constexpr std::array<std::string_view, 8> kGiftNeedles = {
        "想送你礼物", "送你礼物", "这礼物", "送份礼物", "送礼物", "送礼", "赠礼", "礼物",
    };
    return common::contains_any(compact, kGiftNeedles);
}

bool is_house_entry_prompt(std::string_view text, std::string_view target_name) {
    const std::string compact = detail::compact_ascii_ws(text);
    if (compact.empty()) return false;
    static constexpr std::array<std::string_view, 4> kNotHouse = {
        "进入游戏", "进入星海", "进入星空", "进入商店",
    };
    if (common::contains_any(compact, kNotHouse)) return false;
    const bool has_enter = (compact.find("进入") != std::string::npos ||
                            compact.find("拜访") != std::string::npos ||
                            compact.find("进屋") != std::string::npos);
    const bool has_house = (compact.find("的家") != std::string::npos ||
                            compact.find("房屋") != std::string::npos ||
                            compact.find("小屋") != std::string::npos ||
                            compact.find("屋") != std::string::npos);
    if (!has_enter || !has_house) return false;
    if (!target_name.empty()) {
        return detail::matches_resident_name_fuzzy(compact, target_name);
    }
    return true;
}

bool is_house_exit_prompt(std::string_view text) {
    const std::string compact = detail::compact_ascii_ws(text);
    if (compact.empty()) return false;
    if (compact == "出门" || compact == "离开" || compact == "出去") return true;
    static constexpr std::array<std::string_view, 5> kExitHouse = {
        "出门", "离开房间", "离开房屋", "离开小屋", "回到星球",
    };
    return common::contains_any(compact, kExitHouse);
}

bool is_indoor_hud_hits(const std::vector<OcrHit>& top_hud_hits, const CoordMapper& mapper) noexcept {
    if (top_hud_hits.empty()) return false;
    int indoor_votes = 0;
    int outdoor_votes = 0;
    for (const auto& h : top_hud_hits) {
        const std::string clean = detail::compact_ascii_ws(h.text);
        if (clean.empty()) continue;
        // 室外独有「络米足迹」，只要出现即铁定在室外。
        if (clean.find("足迹") != std::string::npos || clean.find("络米") != std::string::npos) {
            return false;
        }
        const int cx = to_720_x(h.box.center().x, mapper);
        if (clean.find("活动中心") != std::string::npos) {
            if (cx >= 933) ++indoor_votes;
            else if (cx <= 915) ++outdoor_votes;
        } else if (clean.find("星海唤") != std::string::npos || clean.find("海唤舟") != std::string::npos) {
            if (cx >= 1013) ++indoor_votes;
            else if (cx <= 995) ++outdoor_votes;
        } else if (clean.find("星湾") != std::string::npos) {
            if (cx >= 1098) ++indoor_votes;
            else if (cx <= 1080) ++outdoor_votes;
        } else if (clean.find("沐雪") != std::string::npos) {
            if (cx >= 849) ++indoor_votes;
            else if (cx <= 832) ++outdoor_votes;
        }
    }
    return indoor_votes > 0 && outdoor_votes == 0;
}

std::optional<int> detect_black_exit_door_center_x(const ImageView& frame_bgr,
                                                   const CoordMapper& mapper) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return std::nullopt;
    const Rect band = detail::map_720(mapper, 160.0, 150.0, 960.0, 350.0)
                          .clamped(frame_bgr.width(), frame_bgr.height());
    if (band.empty() || band.w < 60 || band.h < 60) return std::nullopt;

    const double s = std::max(0.25, mapper.scale());
    const int sc = frame_bgr.channels();
    const int step_x = std::max(2, static_cast<int>(std::lround(4.0 * s)));
    const int step_y = std::max(2, static_cast<int>(std::lround(4.0 * s)));
    const int num_cols = (band.w + step_x - 1) / step_x;
    const int num_rows = (band.h + step_y - 1) / step_y;
    if (num_cols <= 0 || num_rows <= 0) return std::nullopt;

    std::vector<bool> col_is_door_black(static_cast<std::size_t>(num_cols), false);
    std::vector<bool> col_is_wall(static_cast<std::size_t>(num_cols), false);

    for (int ci = 0; ci < num_cols; ++ci) {
        const int x = band.x + ci * step_x;
        int black_cnt = 0;
        int wall_cnt = 0;
        for (int ri = 0; ri < num_rows; ++ri) {
            const int y = band.y + ri * step_y;
            const std::uint8_t* p = frame_bgr.row(y) + x * sc;
            const int mx = std::max({static_cast<int>(p[0]), static_cast<int>(p[1]), static_cast<int>(p[2])});
            if (mx <= 18) ++black_cnt;
            else if (mx >= 55) ++wall_cnt;
        }
        col_is_door_black[static_cast<std::size_t>(ci)] = (black_cnt * 100 >= num_rows * 42);
        col_is_wall[static_cast<std::size_t>(ci)] = (wall_cnt * 100 >= num_rows * 45);
    }

    const int min_door_cols = std::max(3, static_cast<int>(std::lround(75.0 * s / step_x)));
    const int max_door_cols = std::max(min_door_cols + 4, static_cast<int>(std::lround(430.0 * s / step_x)));
    int best_center_x = -1;
    int best_width = 0;

    int ci = 0;
    while (ci < num_cols) {
        if (!col_is_door_black[static_cast<std::size_t>(ci)]) {
            ++ci;
            continue;
        }
        const int run_start = ci;
        while (ci < num_cols && col_is_door_black[static_cast<std::size_t>(ci)]) ++ci;
        const int run_len = ci - run_start;
        if (run_len < min_door_cols || run_len > max_door_cols) continue;

        // 真正门洞两侧（而非屏幕外侧纯黑虚空）必有墙面/门框暖色像素邻接。
        bool left_wall = false;
        for (int k = std::max(0, run_start - 5); k < run_start; ++k) {
            if (col_is_wall[static_cast<std::size_t>(k)]) {
                left_wall = true;
                break;
            }
        }
        bool right_wall = false;
        for (int k = ci; k < std::min(num_cols, ci + 5); ++k) {
            if (col_is_wall[static_cast<std::size_t>(k)]) {
                right_wall = true;
                break;
            }
        }
        if (left_wall && right_wall && run_len > best_width) {
            best_width = run_len;
            best_center_x = band.x + ((run_start + ci - 1) * step_x) / 2;
        }
    }

    if (best_center_x >= 0) return best_center_x;
    return std::nullopt;
}

Point gift_grid_slot_center_720(int row_0based, int col_0based) noexcept {
    const int r = std::clamp(row_0based, 0, 3);
    const int c = std::clamp(col_0based, 0, 3);
    return kGiftGridCenters720[static_cast<std::size_t>(r)][static_cast<std::size_t>(c)];
}

Point gift_category_tab_center_720(DailyNeighborGiftCategory cat) noexcept {
    switch (cat) {
        case DailyNeighborGiftCategory::Consumables:
            return Point(1216, 193);
        case DailyNeighborGiftCategory::Materials:
            return Point(1220, 254);
        case DailyNeighborGiftCategory::Creatures:
            return Point(1220, 321);
        case DailyNeighborGiftCategory::Clothing:
            return Point(1220, 387);
        case DailyNeighborGiftCategory::Furniture:
            return Point(1220, 454);
        case DailyNeighborGiftCategory::Other:
            return Point(1220, 521);
        case DailyNeighborGiftCategory::Auto:
        default:
            return Point(1220, 254);
    }
}

bool is_gift_screen_open(TaskContext& ctx, const ImageView& frame_bgr) {
    if (!ctx.mapper || !ctx.ocr || frame_bgr.empty()) return false;
    const Rect title_roi = detail::map_720(*ctx.mapper, 40.0, 10.0, 280.0, 135.0);
    return detail::find_ocr_roi(ctx, frame_bgr, title_roi, {"赠礼", "喜好清单"}).has_value();
}

// ============================================================================
// Wave 3 友邻扩展（委托 / 能力 / 同行 / 安全禁词护栏 / 结构化日报事件）
// ============================================================================

namespace {

bool parse_bool_field(const JsonValue& obj, std::string_view key, bool fallback) {
    const auto* v = obj.find(key);
    if (v == nullptr) return fallback;
    if (v->is_bool()) return v->as_bool(fallback);
    if (v->is_number()) return v->as_int(fallback ? 1 : 0) != 0;
    if (v->is_string()) {
        const std::string low = common::to_lower_ascii(common::trim_ascii(v->as_string()));
        if (low == "true" || low == "1" || low == "on" || low == "yes") return true;
        if (low == "false" || low == "0" || low == "off" || low == "no") return false;
    }
    return fallback;
}

JsonValue serialize_task_outcome(const NeighborTaskOutcome& out) {
    JsonValue o = JsonValue::object();
    o.set("status", std::string(neighbor_task_status_to_wire(out.status)));
    if (!out.reason_code.empty()) o.set("reason_code", out.reason_code);
    if (!out.detail.empty()) o.set("detail", out.detail);
    if (!out.item_name.empty()) o.set("item_name", out.item_name);
    if (out.stone_count.has_value()) o.set("stone_count", *out.stone_count);
    return o;
}

} // namespace

std::string neighbor_name_to_id(std::string_view name) {
    const std::string c = canonicalize_neighbor_name(name);
    if (c == "云果") return "yunguo";
    if (c == "伊佐奇") return "isaki";
    if (c == "蛮蛮") return "manna";
    if (c == "绵朵莉") return "medowlyn";
    if (c == "幻雪") return "huanxue";
    if (c == "热贝尔") return "rebella";
    if (c == "多杰朗") return "dorjelang";
    if (c == "萨飞里") return "msafiri";
    if (c == "纳蕾娜") return "naleina";
    if (c == "哈佩诺") return "harpeno";
    if (c == "缇卡") return "tika";
    if (c == "鹤玉") return "heyu";
    return {};
}

std::string neighbor_id_to_name(std::string_view id) {
    const std::string low = common::to_lower_ascii(common::trim_ascii(id));
    if (low == "yunguo") return "云果";
    if (low == "isaki" || low == "izuoqi" || low == "yizuoqi") return "伊佐奇";
    if (low == "manna" || low == "manman") return "蛮蛮";
    if (low == "medowlyn" || low == "mianduoli") return "绵朵莉";
    if (low == "huanxue") return "幻雪";
    if (low == "rebella" || low == "rebeier") return "热贝尔";
    if (low == "dorjelang" || low == "duojielang") return "多杰朗";
    if (low == "msafiri" || low == "safeili") return "萨飞里";
    if (low == "naleina") return "纳蕾娜";
    if (low == "harpeno" || low == "hapeinuo") return "哈佩诺";
    if (low == "tika") return "缇卡";
    if (low == "heyu") return "鹤玉";
    return {};
}

NeighborAbilityKind lookup_neighbor_ability(std::string_view neighbor_name) noexcept {
    const std::string c = canonicalize_neighbor_name(neighbor_name);
    if (c == "绵朵莉") return NeighborAbilityKind::DollExchange;
    if (c == "多杰朗") return NeighborAbilityKind::HatBlindBox;
    if (c == "热贝尔") return NeighborAbilityKind::LuckyStone;
    if (c == "哈佩诺") return NeighborAbilityKind::TrafficQuiz;
    return NeighborAbilityKind::None;
}

bool neighbor_has_automated_ability(std::string_view neighbor_name) noexcept {
    return lookup_neighbor_ability(neighbor_name) != NeighborAbilityKind::None;
}

bool neighbor_supports_any_ability(std::string_view neighbor_name) noexcept {
    const std::string c = canonicalize_neighbor_name(neighbor_name);
    // 对齐 PC NeighborReport.tsx：`hasAbility = name !== '云果' && name !== '鹤玉'`。
    return !c.empty() && c != "云果" && c != "鹤玉";
}

std::string_view neighbor_ability_to_wire(NeighborAbilityKind kind) noexcept {
    switch (kind) {
        case NeighborAbilityKind::DollExchange:
            return "doll_exchange";
        case NeighborAbilityKind::HatBlindBox:
            return "hat_blindbox";
        case NeighborAbilityKind::LuckyStone:
            return "lucky_stone";
        case NeighborAbilityKind::TrafficQuiz:
            return "traffic_quiz";
        case NeighborAbilityKind::None:
        default:
            return "none";
    }
}

std::string_view neighbor_task_status_to_wire(NeighborTaskStatus status) noexcept {
    switch (status) {
        case NeighborTaskStatus::Done:
            return "done";
        case NeighborTaskStatus::Failed:
            return "failed";
        case NeighborTaskStatus::NeedsVerify:
            return "verify";
        case NeighborTaskStatus::LimitReached:
            return "limit";
        case NeighborTaskStatus::Skipped:
            return "skipped";
        case NeighborTaskStatus::Accepted:
            return "accepted";
        case NeighborTaskStatus::NotRefreshed:
            return "no_refresh";
        case NeighborTaskStatus::Unavailable:
            return "unavailable";
        case NeighborTaskStatus::Pending:
        default:
            return "pending";
    }
}

std::string current_neighbor_game_day_key() {
    // 遵循游戏 06:00 日切边界（本地时间回退 6 小时取 YYYY-MM-DD）。
    const auto now = std::chrono::system_clock::now() - std::chrono::hours(6);
    const std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm_buf{};
#ifdef _WIN32
    localtime_s(&tm_buf, &tt);
#else
    localtime_r(&tt, &tm_buf);
#endif
    char buf[16]{};
    const int n = std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d",
                                tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday);
    return (n > 0 && n < static_cast<int>(sizeof(buf))) ? std::string(buf) : std::string("1970-01-01");
}

NeighborExtConfig NeighborExtConfig::from_json(std::string_view json) {
    NeighborExtConfig cfg{};
    cfg.base = DailyNeighborConfig::from_json(json);
    const auto parsed = parse_json(json);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& obj = parsed.value;

    cfg.accept_requests = parse_bool_field(obj, "accept_requests",
                                           parse_bool_field(obj, "visit_accept_requests", false));
    cfg.use_special_ability = parse_bool_field(obj, "use_special_ability",
                                               parse_bool_field(obj, "visit_special", false));
    cfg.invite_companion = parse_bool_field(obj, "invite_companion",
                                            parse_bool_field(obj, "visit_invite", false));

    cfg.ability_doll_exchange = parse_bool_field(obj, "ability_doll_exchange", true);
    cfg.ability_hat_blindbox = parse_bool_field(obj, "ability_hat_blindbox", true);
    cfg.ability_lucky_stone = parse_bool_field(obj, "ability_lucky_stone", true);
    cfg.ability_traffic_quiz = parse_bool_field(obj, "ability_traffic_quiz", true);
    if (const auto* v = obj.find("rebeier_max_stones"); v != nullptr && v->is_number()) {
        cfg.rebeier_max_stones = std::clamp(v->as_int(kRebeierMaxDailyStones), 1, kRebeierMaxDailyStones);
    }
    if (const auto* v = obj.find("companion_target"); v != nullptr && v->is_string()) {
        cfg.companion_target = trim_name_ws(v->as_string());
    }
    cfg.emit_daily_report = parse_bool_field(obj, "emit_daily_report", true);
    if (const auto* v = obj.find("day_key_override"); v != nullptr && v->is_string()) {
        cfg.day_key_override = common::trim_ascii(v->as_string());
    }
    return cfg;
}

bool is_neighbor_payment_risk_text(std::string_view text) noexcept {
    const std::string compact = detail::compact_ascii_ws(text);
    if (compact.empty()) return false;
    static constexpr std::array<std::string_view, 28> kPayRisk = {
        "星钻", "钻石", "充值", "付费", "氪金", "首充", "购买星钻", "消耗星钻",
        "花费星钻", "商城", "礼包", "月卡", "季卡", "通行证", "特惠礼", "直购",
        "支付", "微信支付", "支付宝", "花钱", "点数", "代金券", "续费", "开通",
        "¥", "￥", "$", "USD",
    };
    if (common::contains_any(compact, kPayRisk)) return true;
    // 检测带数字价格的「XX元」付费标注（避免误伤「元气」「元素」等正常对话词）。
    const std::size_t yuan_pos = compact.find("元");
    if (yuan_pos != std::string::npos && yuan_pos > 0) {
        const unsigned char prev = static_cast<unsigned char>(compact[yuan_pos - 1]);
        if (prev >= '0' && prev <= '9') return true;
    }
    return false;
}

bool are_neighbor_texts_payment_safe(const std::vector<std::string>& texts) noexcept {
    for (const auto& t : texts) {
        if (is_neighbor_payment_risk_text(t)) return false;
    }
    return true;
}

bool are_neighbor_ocr_hits_payment_safe(const std::vector<OcrHit>& hits) noexcept {
    for (const auto& h : hits) {
        if (is_neighbor_payment_risk_text(h.text)) return false;
    }
    return true;
}

bool is_neighbor_request_entry(std::string_view text) noexcept {
    const std::string compact = detail::compact_ascii_ws(text);
    if (compact.empty() || is_neighbor_payment_risk_text(compact)) return false;
    static constexpr std::array<std::string_view, 4> kExclude = {
        "取消", "放弃", "不帮", "没空",
    };
    if (common::contains_any(compact, kExclude)) return false;
    static constexpr std::array<std::string_view, 8> kNeedles = {
        "友邻委托", "今日委托", "接取委托", "委托", "有什么需要帮忙", "需要帮忙", "有什么事需要", "帮忙",
    };
    return common::contains_any(compact, kNeedles);
}

bool is_neighbor_request_accept_choice(std::string_view text) noexcept {
    const std::string compact = detail::compact_ascii_ws(text);
    if (compact.empty() || is_neighbor_payment_risk_text(compact)) return false;
    static constexpr std::array<std::string_view, 6> kExclude = {
        "拒绝", "取消", "没空", "算了", "下次", "放弃",
    };
    if (common::contains_any(compact, kExclude)) return false;
    static constexpr std::array<std::string_view, 10> kAccept = {
        "接受委托", "接下委托", "接受", "交给我", "没问题", "我来帮", "好的", "答应", "收下委托", "帮这个忙",
    };
    return common::contains_any(compact, kAccept);
}

bool is_neighbor_request_unavailable_text(std::string_view text) noexcept {
    const std::string compact = detail::compact_ascii_ws(text);
    if (compact.empty()) return false;
    static constexpr std::array<std::string_view, 9> kUnavail = {
        "没有委托", "暂无委托", "未刷新", "已经接了", "已接取", "今天已经", "明天再", "完成了", "没什么需要帮",
    };
    return common::contains_any(compact, kUnavail);
}

RequestDialogStep decide_neighbor_request_step(const std::vector<OcrHit>& choice_hits,
                                               const std::vector<OcrHit>& body_hits,
                                               std::optional<OcrHit>& out_click) {
    out_click.reset();
    if (!are_neighbor_ocr_hits_payment_safe(choice_hits) || !are_neighbor_ocr_hits_payment_safe(body_hits)) {
        return RequestDialogStep::PaymentBlocked;
    }
    for (const auto& h : body_hits) {
        const std::string c = detail::compact_ascii_ws(h.text);
        if (c.find("已经接") != std::string::npos || c.find("已接取") != std::string::npos ||
            c.find("正在进行") != std::string::npos) {
            return RequestDialogStep::AlreadyAccepted;
        }
        if (is_neighbor_request_unavailable_text(c)) {
            return RequestDialogStep::NotRefreshed;
        }
    }
    for (const auto& h : choice_hits) {
        if (is_neighbor_request_accept_choice(h.text)) {
            out_click = h;
            return RequestDialogStep::Accept;
        }
    }
    for (const auto& h : choice_hits) {
        if (routine::classify_npc_choice(h.text, {}) == routine::ChatPillKind::Exit) {
            out_click = h;
            return RequestDialogStep::Exit;
        }
    }
    return RequestDialogStep::Advance;
}

bool is_neighbor_ability_entry(std::string_view text, NeighborAbilityKind kind) noexcept {
    const std::string compact = detail::compact_ascii_ws(text);
    if (compact.empty() || is_neighbor_payment_risk_text(compact)) return false;
    switch (kind) {
        case NeighborAbilityKind::DollExchange: {
            static constexpr std::array<std::string_view, 6> kDoll = {
                "玩偶兑换", "兑换玩偶", "交换玩偶", "手工玩偶", "毛绒玩偶", "玩偶",
            };
            return common::contains_any(compact, kDoll);
        }
        case NeighborAbilityKind::HatBlindBox: {
            static constexpr std::array<std::string_view, 6> kHat = {
                "帽子盲盒", "盲盒", "抽帽子", "制帽", "牧流云", "帽子",
            };
            return common::contains_any(compact, kHat);
        }
        case NeighborAbilityKind::LuckyStone: {
            static constexpr std::array<std::string_view, 7> kStone = {
                "好运猜猜石", "猜猜石", "开石", "敲石头", "砸石头", "碰碰运气", "开个石头",
            };
            return common::contains_any(compact, kStone);
        }
        case NeighborAbilityKind::TrafficQuiz: {
            static constexpr std::array<std::string_view, 7> kQuiz = {
                "交通问答", "交通安全", "安全知识", "交通", "问答", "小测验", "答题",
            };
            return common::contains_any(compact, kQuiz);
        }
        case NeighborAbilityKind::None:
        default:
            return false;
    }
}

DollExchangeStep decide_doll_exchange_step(const std::vector<OcrHit>& ocr_hits,
                                           std::optional<OcrHit>& out_click) {
    out_click.reset();
    if (!are_neighbor_ocr_hits_payment_safe(ocr_hits)) {
        return DollExchangeStep::PaymentBlocked;
    }
    for (const auto& h : ocr_hits) {
        const std::string c = detail::compact_ascii_ws(h.text);
        if (c.find("今日已兑换") != std::string::npos || c.find("已达上限") != std::string::npos ||
            c.find("次数已用完") != std::string::npos || c.find("明天再来") != std::string::npos) {
            return DollExchangeStep::LimitReached;
        }
        if (c.find("材料不足") != std::string::npos || c.find("数量不足") != std::string::npos ||
            c.find("不足以兑换") != std::string::npos) {
            return DollExchangeStep::MaterialInsufficient;
        }
    }
    for (const auto& h : ocr_hits) {
        const std::string c = detail::compact_ascii_ws(h.text);
        if (c.find("获得") != std::string::npos || c.find("点击空白") != std::string::npos ||
            c.find("领取") != std::string::npos) {
            out_click = h;
            return DollExchangeStep::ClaimReward;
        }
    }
    for (const auto& h : ocr_hits) {
        const std::string c = detail::compact_ascii_ws(h.text);
        if (c == "确认兑换" || c == "确定兑换" || c == "确定" || c == "确认") {
            out_click = h;
            return DollExchangeStep::Confirm;
        }
    }
    for (const auto& h : ocr_hits) {
        const std::string c = detail::compact_ascii_ws(h.text);
        if (c.find("兑换") != std::string::npos && c.find("不可") == std::string::npos) {
            out_click = h;
            return DollExchangeStep::Exchange;
        }
    }
    for (const auto& h : ocr_hits) {
        if (routine::classify_npc_choice(h.text, {}) == routine::ChatPillKind::Exit) {
            out_click = h;
            return DollExchangeStep::Exit;
        }
    }
    return DollExchangeStep::Advance;
}

BlindBoxStep decide_hat_blindbox_step(const std::vector<OcrHit>& ocr_hits,
                                      std::optional<OcrHit>& out_click) {
    out_click.reset();
    if (!are_neighbor_ocr_hits_payment_safe(ocr_hits)) {
        return BlindBoxStep::PaymentBlocked;
    }
    for (const auto& h : ocr_hits) {
        const std::string c = detail::compact_ascii_ws(h.text);
        if (c.find("今日次数已用完") != std::string::npos || c.find("已达上限") != std::string::npos ||
            c.find("今日已领取") != std::string::npos || c.find("明天再来") != std::string::npos ||
            c.find("已抽完") != std::string::npos) {
            return BlindBoxStep::LimitReached;
        }
    }
    for (const auto& h : ocr_hits) {
        const std::string c = detail::compact_ascii_ws(h.text);
        if (c.find("获得") != std::string::npos || c.find("点击空白") != std::string::npos ||
            c.find("收入囊中") != std::string::npos || c.find("收下") != std::string::npos) {
            out_click = h;
            return BlindBoxStep::ClaimReward;
        }
    }
    for (const auto& h : ocr_hits) {
        const std::string c = detail::compact_ascii_ws(h.text);
        if (c == "确定" || c == "确认" || c == "确认开启" || c == "好的") {
            out_click = h;
            return BlindBoxStep::Confirm;
        }
    }
    for (const auto& h : ocr_hits) {
        const std::string c = detail::compact_ascii_ws(h.text);
        if (c.find("开启盲盒") != std::string::npos || c.find("打开盲盒") != std::string::npos ||
            c.find("免费开启") != std::string::npos || c.find("抽一顶") != std::string::npos ||
            c.find("试一试") != std::string::npos || c == "开启" || c == "打开") {
            out_click = h;
            return BlindBoxStep::OpenFree;
        }
    }
    for (const auto& h : ocr_hits) {
        if (routine::classify_npc_choice(h.text, {}) == routine::ChatPillKind::Exit) {
            out_click = h;
            return BlindBoxStep::Exit;
        }
    }
    return BlindBoxStep::Advance;
}

LuckyStoneStep decide_lucky_stone_step(const std::vector<OcrHit>& ocr_hits,
                                       int stones_opened,
                                       int max_stones,
                                       std::optional<OcrHit>& out_click) {
    out_click.reset();
    if (!are_neighbor_ocr_hits_payment_safe(ocr_hits)) {
        return LuckyStoneStep::PaymentBlocked;
    }
    for (const auto& h : ocr_hits) {
        const std::string c = detail::compact_ascii_ws(h.text);
        if (c.find("今日开石次数已用完") != std::string::npos || c.find("次数已用完") != std::string::npos ||
            c.find("已达上限") != std::string::npos || c.find("明天再来") != std::string::npos ||
            c.find("没有石头") != std::string::npos) {
            return LuckyStoneStep::LimitReached;
        }
    }
    if (stones_opened >= std::clamp(max_stones, 1, kRebeierMaxDailyStones)) {
        return LuckyStoneStep::MaxStonesReached;
    }
    for (const auto& h : ocr_hits) {
        const std::string c = detail::compact_ascii_ws(h.text);
        if (c.find("获得") != std::string::npos || c.find("点击空白") != std::string::npos ||
            c.find("收下") != std::string::npos || c.find("领取") != std::string::npos) {
            out_click = h;
            return LuckyStoneStep::ClaimReward;
        }
    }
    for (const auto& h : ocr_hits) {
        const std::string c = detail::compact_ascii_ws(h.text);
        if (c.find("再来一次") != std::string::npos || c.find("继续开石") != std::string::npos ||
            c.find("再开一颗") != std::string::npos) {
            out_click = h;
            return LuckyStoneStep::ContinueNext;
        }
    }
    for (const auto& h : ocr_hits) {
        const std::string c = detail::compact_ascii_ws(h.text);
        if (c.find("开石") != std::string::npos || c.find("敲开") != std::string::npos ||
            c.find("猜猜石") != std::string::npos || c.find("选这颗") != std::string::npos ||
            c == "确定" || c == "开始") {
            out_click = h;
            return LuckyStoneStep::CrackStone;
        }
    }
    for (const auto& h : ocr_hits) {
        if (routine::classify_npc_choice(h.text, {}) == routine::ChatPillKind::Exit) {
            out_click = h;
            return LuckyStoneStep::Exit;
        }
    }
    return LuckyStoneStep::Advance;
}

TrafficQuizDecision choose_traffic_quiz_answer(std::string_view question_text,
                                               const std::vector<std::string>& options) {
    TrafficQuizDecision decision{};
    if (options.empty()) return decision;

    const std::string q = detail::compact_ascii_ws(question_text);
    const bool asks_wrong = (q.find("错误") != std::string::npos || q.find("不正确") != std::string::npos ||
                             q.find("不应该") != std::string::npos || q.find("禁止") != std::string::npos ||
                             q.find("违反") != std::string::npos);

    struct Rule {
        std::string_view q_key;
        std::string_view a_key;
        const char* tag;
    };
    // 哈佩诺交通安全常识确定性题库规则（题目关键词 -> 正向答案关键词）。
    static constexpr std::array<Rule, 14> kRules = {{
        {"红灯", "停", "red_light_stop"},
        {"绿灯", "行", "green_light_go"},
        {"黄灯", "等", "yellow_light_wait"},
        {"斑马线", "礼让", "crosswalk_yield"},
        {"人行横道", "走", "crosswalk_walk"},
        {"安全带", "系好", "seatbelt"},
        {"头盔", "佩戴", "helmet"},
        {"酒", "不开车", "no_dui"},
        {"护栏", "不翻越", "no_climb_rail"},
        {"靠哪", "右", "keep_right"},
        {"盲区", "远离", "avoid_blindspot"},
        {"转弯", "转向灯", "turn_signal"},
        {"学校", "减速", "school_slow"},
        {"鸣笛", "禁止", "no_honk"},
    }};

    static constexpr std::array<std::string_view, 16> kSafePositive = {
        "停车等待", "停下来", "礼让行人", "减速慢行", "走斑马线", "人行横道", "系好安全带", "佩戴头盔",
        "一停二看", "观察来车", "靠右行驶", "不闯红灯", "不开车", "开启转向灯", "保持安全距离", "遵守交通规则",
    };
    static constexpr std::array<std::string_view, 14> kUnsafeNegative = {
        "加速冲过", "闯红灯", "翻越护栏", "酒后驾驶", "逆行", "超速", "边走边看手机", "随意变道",
        "占应急车道", "不系安全带", "不戴头盔", "直接冲过去", "强行抢行", "无视信号灯",
    };

    int best_idx = -1;
    int best_score = -100000;
    std::string best_reason;

    for (std::size_t i = 0; i < options.size(); ++i) {
        const std::string opt = detail::compact_ascii_ws(options[i]);
        if (opt.empty() || is_neighbor_payment_risk_text(opt)) continue;

        int score = 0;
        std::string reason;

        for (const auto& rule : kRules) {
            if (q.find(rule.q_key) != std::string::npos && opt.find(rule.a_key) != std::string::npos) {
                score += asks_wrong ? -80 : 120;
                reason = rule.tag;
                break;
            }
        }
        for (const auto pos_kw : kSafePositive) {
            if (opt.find(pos_kw) != std::string::npos) {
                score += asks_wrong ? -50 : 60;
                if (reason.empty()) reason = "safe_rule";
            }
        }
        for (const auto neg_kw : kUnsafeNegative) {
            if (opt.find(neg_kw) != std::string::npos) {
                score += asks_wrong ? 80 : -90;
                if (reason.empty()) reason = asks_wrong ? "unsafe_pick_wrong" : "unsafe_penalty";
            }
        }

        if (score > best_score) {
            best_score = score;
            best_idx = static_cast<int>(i);
            best_reason = reason;
        }
    }

    if (best_idx >= 0) {
        decision.matched = (best_score > 0);
        decision.choice_index = best_idx;
        decision.reason = best_reason.empty() ? "safe_fallback" : best_reason;
    }
    return decision;
}

bool is_neighbor_companion_entry(std::string_view text) noexcept {
    const std::string compact = detail::compact_ascii_ws(text);
    if (compact.empty() || is_neighbor_payment_risk_text(compact)) return false;
    if (is_neighbor_companion_already_active(compact)) return false;
    static constexpr std::array<std::string_view, 7> kCompanion = {
        "邀你同行", "邀请同行", "一起散步", "一起玩", "跟我走", "一起逛逛", "同行",
    };
    return common::contains_any(compact, kCompanion);
}

bool is_neighbor_companion_already_active(std::string_view text) noexcept {
    const std::string compact = detail::compact_ascii_ws(text);
    if (compact.empty()) return false;
    static constexpr std::array<std::string_view, 6> kActive = {
        "结束同行", "取消同行", "不再同行", "正在同行", "解散同行", "先分开吧",
    };
    return common::contains_any(compact, kActive);
}

NeighborTaskOutcome execute_neighbor_accept_request(TaskContext& ctx,
                                                    std::string_view target_name,
                                                    const std::vector<OcrHit>& submenu_hits) {
    NeighborTaskOutcome out{};
    if (!ctx.frames || !ctx.touch || !ctx.mapper) {
        out.status = NeighborTaskStatus::Failed;
        out.reason_code = "missing_deps";
        return out;
    }
    if (!are_neighbor_ocr_hits_payment_safe(submenu_hits)) {
        out.status = NeighborTaskStatus::Skipped;
        out.reason_code = "payment_blocked";
        out.detail = "检测到付费/星钻提示，已安全跳过接委托";
        return out;
    }

    std::optional<OcrHit> req_entry;
    for (const auto& h : submenu_hits) {
        if (is_neighbor_request_entry(h.text)) {
            req_entry = h;
            break;
        }
    }
    if (!req_entry.has_value()) {
        out.status = NeighborTaskStatus::NotRefreshed;
        out.reason_code = "not_refreshed";
        out.detail = "菜单未见可接委托入口";
        return out;
    }

    if (!ctx.touch->click(req_entry->box.center().x, req_entry->box.center().y)) {
        out.status = NeighborTaskStatus::Failed;
        out.reason_code = "touch_failed";
        return out;
    }
    sleep_interruptible(ctx, 0.95);

    const Rect choice_roi = ctx.mapper->has_roi("dialogue_choice")
                                ? ctx.mapper->roi("dialogue_choice")
                                : detail::map_720(*ctx.mapper, 680.0, 140.0, 580.0, 420.0);
    const Rect body_roi = detail::map_720(*ctx.mapper, 180.0, 470.0, 920.0, 210.0);
    const Rect modal_btns_roi = ctx.mapper->has_roi("modal_buttons")
                                    ? ctx.mapper->roi("modal_buttons")
                                    : detail::map_720(*ctx.mapper, 280.0, 380.0, 720.0, 220.0);
    const Rect modal_title_roi = ctx.mapper->has_roi("modal_title")
                                     ? ctx.mapper->roi("modal_title")
                                     : detail::map_720(*ctx.mapper, 280.0, 120.0, 720.0, 180.0);
    const Point advance_pt = detail::map_pt_720(*ctx.mapper, 640.0, 540.0);

    bool clicked_accept = false;
    for (int step = 0; step < 24 && !ctx.should_stop(); ++step) {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) break;
        const ImageView fv = cap.value.view();

        if (routine::has_reward_popup_overlay(ctx, fv)) {
            (void)routine::dismiss_reward_popup(ctx, 2, false);
            continue;
        }
        const auto pills = DialogueDetector::find_choice_pills(fv, *ctx.mapper);
        const bool has_bubble = DialogueDetector::has_cream_bubble_body(fv, *ctx.mapper);
        const bool in_world = !has_bubble && detail::is_main_world_hud(ctx, fv);
        if (in_world && pills.empty()) {
            out.status = clicked_accept ? NeighborTaskStatus::Accepted : NeighborTaskStatus::NeedsVerify;
            out.reason_code = clicked_accept ? "ok" : "verify_world_exit";
            return out;
        }

        const auto body_hits = detail::ocr_roi(ctx, fv, body_roi);
        const auto choice_hits =
            pills.empty() ? std::vector<OcrHit>{} : routine::collect_dialogue_choices(ctx, fv, choice_roi, pills, target_name);
        std::optional<OcrHit> click_hit;
        const RequestDialogStep dstep = decide_neighbor_request_step(choice_hits, body_hits, click_hit);

        if (dstep == RequestDialogStep::PaymentBlocked) {
            (void)routine::wait_dialogue_exit(ctx, choice_roi, modal_btns_roi, modal_title_roi, target_name);
            out.status = NeighborTaskStatus::Skipped;
            out.reason_code = "payment_blocked";
            out.detail = "检测到付费/星钻提示，已安全退出委托对话";
            return out;
        }
        if (dstep == RequestDialogStep::AlreadyAccepted) {
            (void)routine::wait_dialogue_exit(ctx, choice_roi, modal_btns_roi, modal_title_roi, target_name);
            out.status = NeighborTaskStatus::Accepted;
            out.reason_code = "already_accepted";
            return out;
        }
        if (dstep == RequestDialogStep::NotRefreshed) {
            (void)routine::wait_dialogue_exit(ctx, choice_roi, modal_btns_roi, modal_title_roi, target_name);
            out.status = NeighborTaskStatus::NotRefreshed;
            out.reason_code = "not_refreshed";
            return out;
        }
        if (dstep == RequestDialogStep::Accept && click_hit.has_value()) {
            clicked_accept = true;
            (void)ctx.touch->click(click_hit->box.center().x, click_hit->box.center().y);
            sleep_interruptible(ctx, 0.90);
            continue;
        }
        if (dstep == RequestDialogStep::Exit && click_hit.has_value()) {
            (void)ctx.touch->click(click_hit->box.center().x, click_hit->box.center().y);
            sleep_interruptible(ctx, 0.75);
            out.status = clicked_accept ? NeighborTaskStatus::Accepted : NeighborTaskStatus::NotRefreshed;
            out.reason_code = clicked_accept ? "ok" : "exited_without_accept";
            return out;
        }
        (void)ctx.touch->click(advance_pt.x, advance_pt.y);
        sleep_interruptible(ctx, 0.75);
    }

    (void)routine::wait_dialogue_exit(ctx, choice_roi, modal_btns_roi, modal_title_roi, target_name);
    out.status = clicked_accept ? NeighborTaskStatus::Accepted : NeighborTaskStatus::Failed;
    out.reason_code = clicked_accept ? "ok" : "timeout";
    return out;
}

NeighborTaskOutcome execute_neighbor_special_ability(TaskContext& ctx,
                                                     std::string_view target_name,
                                                     const NeighborExtConfig& cfg,
                                                     const std::vector<OcrHit>& submenu_hits) {
    NeighborTaskOutcome out{};
    if (!ctx.frames || !ctx.touch || !ctx.mapper) {
        out.status = NeighborTaskStatus::Failed;
        out.reason_code = "missing_deps";
        return out;
    }
    const NeighborAbilityKind kind = lookup_neighbor_ability(target_name);
    if (kind == NeighborAbilityKind::None) {
        out.status = neighbor_supports_any_ability(target_name) ? NeighborTaskStatus::Skipped
                                                                : NeighborTaskStatus::Unavailable;
        out.reason_code = neighbor_supports_any_ability(target_name) ? "unsupported_ability" : "no_ability";
        return out;
    }
    if (!are_neighbor_ocr_hits_payment_safe(submenu_hits)) {
        out.status = NeighborTaskStatus::Skipped;
        out.reason_code = "payment_blocked";
        out.detail = "检测到付费/星钻提示，已安全跳过友邻能力";
        return out;
    }

    std::optional<OcrHit> ability_entry;
    for (const auto& h : submenu_hits) {
        if (is_neighbor_ability_entry(h.text, kind)) {
            ability_entry = h;
            break;
        }
    }
    if (!ability_entry.has_value()) {
        out.status = NeighborTaskStatus::Skipped;
        out.reason_code = "no_entry";
        out.detail = "未发现该友邻能力对话入口";
        return out;
    }

    if (!ctx.touch->click(ability_entry->box.center().x, ability_entry->box.center().y)) {
        out.status = NeighborTaskStatus::Failed;
        out.reason_code = "touch_failed";
        return out;
    }
    sleep_interruptible(ctx, 1.00);

    const Rect full_roi = detail::map_720(*ctx.mapper, 80.0, 80.0, 1120.0, 580.0);
    const Rect choice_roi = ctx.mapper->has_roi("dialogue_choice")
                                ? ctx.mapper->roi("dialogue_choice")
                                : detail::map_720(*ctx.mapper, 680.0, 140.0, 580.0, 420.0);
    const Rect body_roi = detail::map_720(*ctx.mapper, 180.0, 470.0, 920.0, 210.0);
    const Rect modal_btns_roi = ctx.mapper->has_roi("modal_buttons")
                                    ? ctx.mapper->roi("modal_buttons")
                                    : detail::map_720(*ctx.mapper, 280.0, 380.0, 720.0, 220.0);
    const Rect modal_title_roi = ctx.mapper->has_roi("modal_title")
                                     ? ctx.mapper->roi("modal_title")
                                     : detail::map_720(*ctx.mapper, 280.0, 120.0, 720.0, 180.0);
    const Point advance_pt = detail::map_pt_720(*ctx.mapper, 640.0, 540.0);

    auto safe_exit_ability = [&]() {
        if (auto ec = ctx.frames->capture(); ec.ok() && !ec.value.empty() && !detail::is_main_world_hud(ctx, ec.value.view())) {
            routine::click_close_x_or_fallback(ctx, ec.value.view());
            sleep_interruptible(ctx, 0.45);
        }
        (void)routine::wait_dialogue_exit(ctx, choice_roi, modal_btns_roi, modal_title_roi, target_name);
    };

    if (kind == NeighborAbilityKind::DollExchange) {
        bool exchanged = false;
        for (int step = 0; step < 20 && !ctx.should_stop(); ++step) {
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) break;
            const ImageView fv = cap.value.view();
            if (detail::is_main_world_hud(ctx, fv) && !DialogueDetector::has_cream_bubble_body(fv, *ctx.mapper)) {
                out.status = exchanged ? NeighborTaskStatus::Done : NeighborTaskStatus::NeedsVerify;
                out.reason_code = exchanged ? "ok" : "verify";
                return out;
            }
            const auto hits = detail::ocr_roi(ctx, fv, full_roi);
            std::optional<OcrHit> click_hit;
            const DollExchangeStep ds = decide_doll_exchange_step(hits, click_hit);
            if (ds == DollExchangeStep::PaymentBlocked) {
                safe_exit_ability();
                out.status = NeighborTaskStatus::Skipped;
                out.reason_code = "payment_blocked";
                out.detail = "玩偶兑换出现付费/星钻提示，已安全拦截";
                return out;
            }
            if (ds == DollExchangeStep::LimitReached) {
                safe_exit_ability();
                out.status = exchanged ? NeighborTaskStatus::Done : NeighborTaskStatus::LimitReached;
                out.reason_code = "limit_reached";
                return out;
            }
            if (ds == DollExchangeStep::MaterialInsufficient) {
                safe_exit_ability();
                out.status = NeighborTaskStatus::Skipped;
                out.reason_code = "material_insufficient";
                out.detail = "兑换材料不足，已跳过";
                return out;
            }
            if (ds == DollExchangeStep::ClaimReward) {
                exchanged = true;
                (void)routine::dismiss_reward_popup(ctx, 2, false);
                sleep_interruptible(ctx, 0.55);
                continue;
            }
            if ((ds == DollExchangeStep::Exchange || ds == DollExchangeStep::Confirm) && click_hit.has_value()) {
                if (ds == DollExchangeStep::Confirm) exchanged = true;
                (void)ctx.touch->click(click_hit->box.center().x, click_hit->box.center().y);
                sleep_interruptible(ctx, 0.85);
                continue;
            }
            if (ds == DollExchangeStep::Exit && click_hit.has_value()) {
                (void)ctx.touch->click(click_hit->box.center().x, click_hit->box.center().y);
                sleep_interruptible(ctx, 0.70);
                break;
            }
            (void)ctx.touch->click(advance_pt.x, advance_pt.y);
            sleep_interruptible(ctx, 0.70);
        }
        safe_exit_ability();
        out.status = exchanged ? NeighborTaskStatus::Done : NeighborTaskStatus::Failed;
        out.reason_code = exchanged ? "ok" : "timeout";
        return out;
    }

    if (kind == NeighborAbilityKind::HatBlindBox) {
        bool opened = false;
        for (int step = 0; step < 20 && !ctx.should_stop(); ++step) {
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) break;
            const ImageView fv = cap.value.view();
            if (detail::is_main_world_hud(ctx, fv) && !DialogueDetector::has_cream_bubble_body(fv, *ctx.mapper)) {
                out.status = opened ? NeighborTaskStatus::Done : NeighborTaskStatus::NeedsVerify;
                out.reason_code = opened ? "ok" : "verify";
                return out;
            }
            const auto hits = detail::ocr_roi(ctx, fv, full_roi);
            std::optional<OcrHit> click_hit;
            const BlindBoxStep bs = decide_hat_blindbox_step(hits, click_hit);
            if (bs == BlindBoxStep::PaymentBlocked) {
                safe_exit_ability();
                out.status = NeighborTaskStatus::Skipped;
                out.reason_code = "payment_blocked";
                out.detail = "帽子盲盒出现付费/星钻提示，已安全拦截";
                return out;
            }
            if (bs == BlindBoxStep::LimitReached) {
                safe_exit_ability();
                out.status = opened ? NeighborTaskStatus::Done : NeighborTaskStatus::LimitReached;
                out.reason_code = "limit_reached";
                return out;
            }
            if (bs == BlindBoxStep::ClaimReward) {
                opened = true;
                (void)routine::dismiss_reward_popup(ctx, 2, false);
                sleep_interruptible(ctx, 0.55);
                continue;
            }
            if ((bs == BlindBoxStep::OpenFree || bs == BlindBoxStep::Confirm) && click_hit.has_value()) {
                if (bs == BlindBoxStep::OpenFree) opened = true;
                (void)ctx.touch->click(click_hit->box.center().x, click_hit->box.center().y);
                sleep_interruptible(ctx, 0.90);
                continue;
            }
            if (bs == BlindBoxStep::Exit && click_hit.has_value()) {
                (void)ctx.touch->click(click_hit->box.center().x, click_hit->box.center().y);
                sleep_interruptible(ctx, 0.70);
                break;
            }
            (void)ctx.touch->click(advance_pt.x, advance_pt.y);
            sleep_interruptible(ctx, 0.70);
        }
        safe_exit_ability();
        out.status = opened ? NeighborTaskStatus::Done : NeighborTaskStatus::Failed;
        out.reason_code = opened ? "ok" : "timeout";
        return out;
    }

    if (kind == NeighborAbilityKind::LuckyStone) {
        int stones_opened = 0;
        const int max_stones = std::clamp(cfg.rebeier_max_stones, 1, kRebeierMaxDailyStones);
        for (int step = 0; step < 30 && !ctx.should_stop(); ++step) {
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) break;
            const ImageView fv = cap.value.view();
            if (detail::is_main_world_hud(ctx, fv) && !DialogueDetector::has_cream_bubble_body(fv, *ctx.mapper)) {
                out.stone_count = stones_opened;
                out.status = stones_opened > 0 ? NeighborTaskStatus::Done : NeighborTaskStatus::NeedsVerify;
                out.reason_code = stones_opened > 0 ? "ok" : "verify";
                return out;
            }
            const auto hits = detail::ocr_roi(ctx, fv, full_roi);
            std::optional<OcrHit> click_hit;
            const LuckyStoneStep ls = decide_lucky_stone_step(hits, stones_opened, max_stones, click_hit);
            if (ls == LuckyStoneStep::PaymentBlocked) {
                safe_exit_ability();
                out.stone_count = stones_opened;
                out.status = stones_opened > 0 ? NeighborTaskStatus::Done : NeighborTaskStatus::Skipped;
                out.reason_code = "payment_blocked";
                out.detail = "猜猜石出现付费/星钻提示，已安全停止";
                return out;
            }
            if (ls == LuckyStoneStep::LimitReached) {
                safe_exit_ability();
                out.stone_count = std::max(stones_opened, kRebeierMaxDailyStones);
                out.status = stones_opened > 0 ? NeighborTaskStatus::Done : NeighborTaskStatus::LimitReached;
                out.reason_code = "stones_exhausted";
                out.detail = "今日开石次数已用完";
                return out;
            }
            if (ls == LuckyStoneStep::MaxStonesReached) {
                safe_exit_ability();
                // 已达用户配置上限：保留真实已开颗数，严禁误报为 3/3 耗尽
                out.stone_count = stones_opened;
                out.status = NeighborTaskStatus::Done;
                out.reason_code = "max_stones_reached";
                out.detail = "已达配置开石上限（" + std::to_string(stones_opened) + "/" +
                             std::to_string(max_stones) + "）";
                return out;
            }
            if (ls == LuckyStoneStep::ClaimReward) {
                ++stones_opened;
                (void)routine::dismiss_reward_popup(ctx, 2, false);
                sleep_interruptible(ctx, 0.55);
                continue;
            }
            if ((ls == LuckyStoneStep::CrackStone || ls == LuckyStoneStep::ContinueNext) && click_hit.has_value()) {
                (void)ctx.touch->click(click_hit->box.center().x, click_hit->box.center().y);
                sleep_interruptible(ctx, 0.90);
                continue;
            }
            if (ls == LuckyStoneStep::Exit && click_hit.has_value()) {
                (void)ctx.touch->click(click_hit->box.center().x, click_hit->box.center().y);
                sleep_interruptible(ctx, 0.70);
                break;
            }
            (void)ctx.touch->click(advance_pt.x, advance_pt.y);
            sleep_interruptible(ctx, 0.70);
        }
        safe_exit_ability();
        out.stone_count = stones_opened;
        out.status = stones_opened > 0 ? NeighborTaskStatus::Done : NeighborTaskStatus::Failed;
        out.reason_code = stones_opened > 0 ? "ok" : "timeout";
        return out;
    }

    // NeighborAbilityKind::TrafficQuiz（哈佩诺交通问答）
    int answered_rounds = 0;
    for (int step = 0; step < 30 && !ctx.should_stop(); ++step) {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) break;
        const ImageView fv = cap.value.view();
        if (routine::has_reward_popup_overlay(ctx, fv)) {
            (void)routine::dismiss_reward_popup(ctx, 2, false);
            continue;
        }
        const auto pills = DialogueDetector::find_choice_pills(fv, *ctx.mapper);
        const bool has_bubble = DialogueDetector::has_cream_bubble_body(fv, *ctx.mapper);
        if (!has_bubble && detail::is_main_world_hud(ctx, fv) && pills.empty()) {
            out.status = answered_rounds > 0 ? NeighborTaskStatus::Done : NeighborTaskStatus::NeedsVerify;
            out.reason_code = answered_rounds > 0 ? "quiz_answered" : "verify";
            return out;
        }
        const auto body_hits = detail::ocr_roi(ctx, fv, body_roi);
        if (!are_neighbor_ocr_hits_payment_safe(body_hits)) {
            safe_exit_ability();
            out.status = NeighborTaskStatus::Skipped;
            out.reason_code = "payment_blocked";
            out.detail = "交通问答出现付费/星钻提示，已安全退出";
            return out;
        }
        std::string qtext;
        for (const auto& bh : body_hits) qtext += bh.text;
        if (qtext.find("今日已答") != std::string::npos || qtext.find("次数已用完") != std::string::npos ||
            qtext.find("明天再来") != std::string::npos) {
            safe_exit_ability();
            out.status = answered_rounds > 0 ? NeighborTaskStatus::Done : NeighborTaskStatus::LimitReached;
            out.reason_code = "limit_reached";
            return out;
        }

        if (!pills.empty()) {
            const auto chits = routine::collect_dialogue_choices(ctx, fv, choice_roi, pills, target_name);
            if (!are_neighbor_ocr_hits_payment_safe(chits)) {
                safe_exit_ability();
                out.status = NeighborTaskStatus::Skipped;
                out.reason_code = "payment_blocked";
                return out;
            }
            std::vector<std::string> opt_texts;
            opt_texts.reserve(chits.size());
            for (const auto& ch : chits) opt_texts.push_back(ch.text);
            const TrafficQuizDecision qdec = choose_traffic_quiz_answer(qtext, opt_texts);
            if (qdec.choice_index >= 0 && static_cast<std::size_t>(qdec.choice_index) < chits.size()) {
                ++answered_rounds;
                const auto& chosen = chits[static_cast<std::size_t>(qdec.choice_index)];
                (void)ctx.touch->click(chosen.box.center().x, chosen.box.center().y);
                sleep_interruptible(ctx, 0.90);
                continue;
            }
        }
        (void)ctx.touch->click(advance_pt.x, advance_pt.y);
        sleep_interruptible(ctx, 0.75);
    }

    safe_exit_ability();
    out.status = answered_rounds > 0 ? NeighborTaskStatus::Done : NeighborTaskStatus::Failed;
    out.reason_code = answered_rounds > 0 ? "quiz_answered" : "timeout";
    return out;
}

NeighborTaskOutcome execute_neighbor_invite_companion(TaskContext& ctx,
                                                      std::string_view target_name,
                                                      const std::vector<OcrHit>& submenu_hits) {
    NeighborTaskOutcome out{};
    if (!ctx.frames || !ctx.touch || !ctx.mapper) {
        out.status = NeighborTaskStatus::Failed;
        out.reason_code = "missing_deps";
        return out;
    }
    if (!are_neighbor_ocr_hits_payment_safe(submenu_hits)) {
        out.status = NeighborTaskStatus::Skipped;
        out.reason_code = "payment_blocked";
        return out;
    }

    const Rect choice_roi = ctx.mapper->has_roi("dialogue_choice")
                                ? ctx.mapper->roi("dialogue_choice")
                                : detail::map_720(*ctx.mapper, 680.0, 140.0, 580.0, 420.0);
    const Rect modal_btns_roi = ctx.mapper->has_roi("modal_buttons")
                                    ? ctx.mapper->roi("modal_buttons")
                                    : detail::map_720(*ctx.mapper, 280.0, 380.0, 720.0, 220.0);
    const Rect modal_title_roi = ctx.mapper->has_roi("modal_title")
                                     ? ctx.mapper->roi("modal_title")
                                     : detail::map_720(*ctx.mapper, 280.0, 120.0, 720.0, 180.0);

    for (const auto& h : submenu_hits) {
        if (is_neighbor_companion_already_active(h.text)) {
            (void)routine::wait_dialogue_exit(ctx, choice_roi, modal_btns_roi, modal_title_roi, target_name);
            out.status = NeighborTaskStatus::Done;
            out.reason_code = "companion_active";
            return out;
        }
    }

    std::optional<OcrHit> comp_entry;
    for (const auto& h : submenu_hits) {
        if (is_neighbor_companion_entry(h.text)) {
            comp_entry = h;
            break;
        }
    }
    if (!comp_entry.has_value()) {
        out.status = NeighborTaskStatus::Skipped;
        out.reason_code = "no_entry";
        return out;
    }

    if (!ctx.touch->click(comp_entry->box.center().x, comp_entry->box.center().y)) {
        out.status = NeighborTaskStatus::Failed;
        out.reason_code = "touch_failed";
        return out;
    }
    sleep_interruptible(ctx, 1.00);

    const Point advance_pt = detail::map_pt_720(*ctx.mapper, 640.0, 540.0);
    for (int step = 0; step < 16 && !ctx.should_stop(); ++step) {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) break;
        const ImageView fv = cap.value.view();
        const auto pills = DialogueDetector::find_choice_pills(fv, *ctx.mapper);
        const bool has_bubble = DialogueDetector::has_cream_bubble_body(fv, *ctx.mapper);
        if (!has_bubble && detail::is_main_world_hud(ctx, fv) && pills.empty()) {
            out.status = NeighborTaskStatus::Done;
            out.reason_code = "ok";
            return out;
        }
        if (!pills.empty()) {
            const auto chits = routine::collect_dialogue_choices(ctx, fv, choice_roi, pills, target_name);
            if (!are_neighbor_ocr_hits_payment_safe(chits)) {
                (void)routine::wait_dialogue_exit(ctx, choice_roi, modal_btns_roi, modal_title_roi, target_name);
                out.status = NeighborTaskStatus::Skipped;
                out.reason_code = "payment_blocked";
                return out;
            }
            std::optional<OcrHit> confirm_hit;
            for (const auto& ch : chits) {
                const std::string c = detail::compact_ascii_ws(ch.text);
                if (c.find("好的") != std::string::npos || c.find("出发") != std::string::npos ||
                    c.find("一起走") != std::string::npos || c == "确定" || c == "确认") {
                    confirm_hit = ch;
                    break;
                }
            }
            if (confirm_hit.has_value()) {
                (void)ctx.touch->click(confirm_hit->box.center().x, confirm_hit->box.center().y);
                sleep_interruptible(ctx, 0.85);
                continue;
            }
        }
        (void)ctx.touch->click(advance_pt.x, advance_pt.y);
        sleep_interruptible(ctx, 0.75);
    }

    (void)routine::wait_dialogue_exit(ctx, choice_roi, modal_btns_roi, modal_title_roi, target_name);
    out.status = NeighborTaskStatus::NeedsVerify;
    out.reason_code = "verify";
    return out;
}

JsonValue build_neighbor_daily_report_event_json(const NeighborDailyReport& report) {
    JsonValue rows_arr = JsonValue::array();
    for (const auto& row : report.rows) {
        JsonValue item = JsonValue::object();
        item.set("neighbor_id", row.neighbor_id);
        item.set("neighbor_name", row.neighbor_name);
        item.set("request", serialize_task_outcome(row.request));
        item.set("chat", serialize_task_outcome(row.chat));
        item.set("gift", serialize_task_outcome(row.gift));
        item.set("special", serialize_task_outcome(row.special));
        item.set("companion", serialize_task_outcome(row.companion));
        rows_arr.push_back(std::move(item));
    }

    JsonValue obj = JsonValue::object();
    obj.set("phase", std::string(kNeighborDailyReportPhase));
    obj.set("event", std::string(kNeighborDailyReportPhase));
    obj.set("task", "PetitDailyNeighbor");
    obj.set("schema_version", kNeighborDailyReportSchemaVersion);
    obj.set("day_key", report.day_key);
    obj.set("rows", std::move(rows_arr));
    return obj;
}

void emit_neighbor_daily_report_event(TaskContext& ctx, const NeighborDailyReport& report) {
    if (report.rows.empty()) return;
    detail::emit_metric_json(ctx, build_neighbor_daily_report_event_json(report));
}

DailyNeighborExtResult run_daily_neighbor_ext(TaskContext& ctx, const NeighborExtConfig& ext_cfg) {
    DailyNeighborExtResult ext_res{};
    const DailyNeighborConfig& cfg = ext_cfg.base;
    DailyNeighborResult& res = ext_res.base;
    ext_res.report.day_key =
        ext_cfg.day_key_override.empty() ? current_neighbor_game_day_key() : ext_cfg.day_key_override;

    auto sync_return = [&]() -> DailyNeighborExtResult {
        ext_res.ok = res.ok;
        ext_res.message = res.message;
        return ext_res;
    };

    if (ctx.should_stop()) {
        res.ok = false;
        res.message = "每日友邻已手动停止";
        return sync_return();
    }
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.message = "每日友邻缺少运行时截图、触控或坐标句柄";
        detail::emit_warn(ctx, res.message);
        return sync_return();
    }

    if (cfg.custom_selection && !ext_cfg.accept_requests && !ext_cfg.use_special_ability && !ext_cfg.invite_companion) {
        bool any_action_enabled = false;
        for (const auto& e : cfg.entries) {
            if (e.chat || e.gift) {
                any_action_enabled = true;
                break;
            }
        }
        if (!any_action_enabled) {
            res.ok = true;
            res.neighbors_skipped = static_cast<int>(cfg.entries.size());
            res.message = "已选友邻的闲聊与送礼开关均已关闭，无需执行";
            detail::emit_info(ctx, res.message);
            return sync_return();
        }
    }

    PETIT_OP_ROUND(ctx);
    PETIT_OP_SPAN(common::OpCategory::Action, "daily_neighbor");

    if (!clear_blocking_popups_to_world(ctx, res)) {
        detail::emit_warn(ctx, res.message);
        return sync_return();
    }

    nav::NavSession nav;
    bool nav_attach_attempted = false;

    std::set<std::string> processed_names;
    std::set<std::string> skipped_names;
    std::map<std::string, NeighborDailyReportRow> report_rows;
    bool companion_already_invited = false;

    auto all_custom_targets_handled = [&]() -> bool {
        if (!cfg.custom_selection) return false;
        for (const auto& e : cfg.entries) {
            const bool need_any = e.chat || e.gift || ext_cfg.accept_requests ||
                                  is_ability_enabled_for_neighbor(e.name, ext_cfg) ||
                                  is_companion_eligible_for_neighbor(e.name, ext_cfg, companion_already_invited);
            if (!need_any) continue;
            if (processed_names.count(e.name) == 0 && skipped_names.count(e.name) == 0) {
                return false;
            }
        }
        return true;
    };

    for (int iter = 0; iter < cfg.max_neighbors && !ctx.should_stop(); ++iter) {
        if (all_custom_targets_handled()) {
            break;
        }
        auto next_visit = find_and_track_next_neighbor_on_map(
            ctx, ext_cfg, companion_already_invited, processed_names, skipped_names, report_rows, res);
        if (ctx.should_stop()) break;
        if (!next_visit.has_value()) {
            break;
        }

        const std::string target_name = next_visit->name;
        processed_names.insert(target_name);
        NeighborDailyReportRow& report_row = ensure_report_row(report_rows, target_name);

        bool near_target = false;
        bool entered_house = false;
        std::optional<OcrHit> door_entry_hit;

        if (auto pre = ctx.frames->capture(); pre.ok() && !pre.value.empty()) {
            const ImageView pfv = pre.value.view();
            door_entry_hit = detect_house_entry_prompt(ctx, pfv, target_name);
            if (!door_entry_hit.has_value()) {
                near_target = detect_neighbor_talk_prompt(ctx, pfv, target_name).has_value();
            }
        }

        if (!near_target && !door_entry_hit.has_value()) {
            const double primary_beacon_s =
                cfg.use_cached_map ? std::max(25.0, cfg.nav_timeout_s * 0.72) : cfg.nav_timeout_s;

            AutoNavigateConfig beacon_cfg{};
            beacon_cfg.target_type = "npc";
            beacon_cfg.target_name = target_name;
            beacon_cfg.timeout_s = primary_beacon_s;
            beacon_cfg.allow_sprint = true;
            beacon_cfg.allow_jump = true;
            beacon_cfg.use_cached_map = false;
            beacon_cfg.auto_open_map_track = false;

            auto check_post_nav_arrival = [&](bool reported_arrived) {
                if (auto ac = ctx.frames->capture(); ac.ok() && !ac.value.empty()) {
                    const ImageView afv = ac.value.view();
                    door_entry_hit = detect_house_entry_prompt(ctx, afv, target_name);
                    if (!door_entry_hit.has_value()) {
                        near_target = reported_arrived || detect_neighbor_talk_prompt(ctx, afv, target_name).has_value();
                    }
                } else if (reported_arrived) {
                    near_target = true;
                }
            };

            const auto bres = run_auto_navigate_with_nav(ctx, beacon_cfg, /*nav_session=*/nullptr);
            if (ctx.should_stop()) break;
            if (bres.interrupt_reason == "network_fatal") {
                res.ok = false;
                res.message = bres.message;
                return sync_return();
            }
            check_post_nav_arrival(bres.arrived);

            if (!near_target && !door_entry_hit.has_value() && cfg.use_cached_map && !ctx.should_stop()) {
                const double aux_budget_s = std::clamp(cfg.nav_timeout_s - bres.elapsed_s, 18.0, 45.0);
                detail::emit_info(ctx, "每日友邻：信标直追暂未抵达「" + target_name +
                                           "」，启用缓存地图低频辅助寻路（" +
                                           std::to_string(static_cast<int>(std::lround(aux_budget_s))) + "s）");
                if (!nav_attach_attempted) {
                    nav_attach_attempted = true;
                    nav::NavSessionOptions nopt{};
                    nav::apply_checkpoint_density(nav::MapCheckpointDensity::Low, nopt);
                    nopt.use_cached_map = true;
                    nopt.island_id = cfg.island_id;
                    nopt.auto_jump_on_prompt = true;
                    (void)nav.try_attach(ctx, "daily_neighbor", nopt);
                    if (ctx.should_stop()) break;
                }
                AutoNavigateConfig aux_cfg{};
                aux_cfg.target_type = "npc";
                aux_cfg.target_name = target_name;
                aux_cfg.timeout_s = aux_budget_s;
                aux_cfg.allow_sprint = true;
                aux_cfg.allow_jump = true;
                aux_cfg.use_cached_map = true;
                aux_cfg.island_id = cfg.island_id;
                aux_cfg.map_checkpoint_density = "low";
                aux_cfg.auto_open_map_track = false;

                const auto ares = nav.active() ? run_auto_navigate_with_nav(ctx, aux_cfg, &nav)
                                               : run_auto_navigate(ctx, aux_cfg);
                if (ctx.should_stop()) break;
                if (ares.interrupt_reason == "network_fatal") {
                    res.ok = false;
                    res.message = ares.message;
                    return sync_return();
                }
                check_post_nav_arrival(ares.arrived);
            }
        }

        if (!near_target && door_entry_hit.has_value() && !ctx.should_stop()) {
            if (enter_neighbor_house(ctx, target_name, *door_entry_hit)) {
                entered_house = true;
                near_target = approach_neighbor_indoors(ctx, target_name, std::min(22.0, cfg.nav_timeout_s));
            }
        }

        bool any_failed_for_target = false;
        if (!near_target) {
            any_failed_for_target = true;
            if (next_visit->need_chat) {
                report_row.chat.status = NeighborTaskStatus::Failed;
                report_row.chat.reason_code = "nav_failed";
            }
            if (next_visit->need_gift) {
                report_row.gift.status = NeighborTaskStatus::Failed;
                report_row.gift.reason_code = "nav_failed";
            }
            if (next_visit->need_request) {
                report_row.request.status = NeighborTaskStatus::Failed;
                report_row.request.reason_code = "nav_failed";
            }
            if (next_visit->need_ability) {
                report_row.special.status = NeighborTaskStatus::Failed;
                report_row.special.reason_code = "nav_failed";
            }
            if (next_visit->need_companion) {
                report_row.companion.status = NeighborTaskStatus::Failed;
                report_row.companion.reason_code = "nav_failed";
            }
            detail::emit_warn(ctx, "每日友邻：未能接近「" + target_name + "」对话位置，继续下一位");
        } else {
            // 0) 可选：接取友邻委托（accept_requests）
            if (next_visit->need_request && !ctx.should_stop()) {
                std::vector<OcrHit> submenu_hits;
                const auto st = enter_neighbor_submenu(ctx, target_name, SubmenuMode::NeedRequest, submenu_hits);
                if (st == SubmenuEnterStatus::EntryAbsentExited) {
                    report_row.request.status = NeighborTaskStatus::NotRefreshed;
                    report_row.request.reason_code = "not_refreshed";
                } else if (st == SubmenuEnterStatus::PaymentBlockedExited) {
                    report_row.request.status = NeighborTaskStatus::Skipped;
                    report_row.request.reason_code = "payment_blocked";
                } else if (st == SubmenuEnterStatus::Entered) {
                    report_row.request = execute_neighbor_accept_request(ctx, target_name, submenu_hits);
                    if (report_row.request.status == NeighborTaskStatus::Accepted) {
                        ++ext_res.requests_accepted;
                        detail::emit_info(ctx, "每日友邻：已接取「" + target_name + "」今日委托");
                    } else if (report_row.request.status == NeighborTaskStatus::Failed) {
                        any_failed_for_target = true;
                    }
                } else {
                    report_row.request.status = NeighborTaskStatus::Failed;
                    report_row.request.reason_code = "submenu_failed";
                    any_failed_for_target = true;
                }
                sleep_interruptible(ctx, 0.50);
            }

            // 1) 执行每日闲聊
            if (next_visit->need_chat && !ctx.should_stop()) {
                std::vector<OcrHit> submenu_hits;
                const auto st = enter_neighbor_submenu(ctx, target_name, SubmenuMode::NeedChat, submenu_hits);
                if (st == SubmenuEnterStatus::Entered &&
                    execute_neighbor_daily_chat(ctx, target_name, submenu_hits)) {
                    ++res.neighbors_chatted;
                    report_row.chat.status = NeighborTaskStatus::Done;
                    report_row.chat.reason_code = "ok";
                    detail::emit_info(ctx, "每日友邻：已完成与「" + target_name + "」的每日闲聊");
                } else {
                    any_failed_for_target = true;
                    report_row.chat.status = NeighborTaskStatus::Failed;
                    report_row.chat.reason_code = "chat_failed";
                    detail::emit_warn(ctx, "每日友邻：与「" + target_name + "」每日闲聊未完成");
                }
                sleep_interruptible(ctx, 0.55);
            }

            // 2) 执行每日送礼（严格按二级菜单无送礼选项=今日已送礼自动退出）
            if (next_visit->need_gift && !ctx.should_stop()) {
                std::vector<OcrHit> submenu_hits;
                const auto st = enter_neighbor_submenu(ctx, target_name, SubmenuMode::NeedGift, submenu_hits);
                if (st == SubmenuEnterStatus::AlreadyGiftedExited) {
                    ++res.neighbors_skipped;
                    report_row.gift.status = NeighborTaskStatus::Done;
                    report_row.gift.reason_code = "already_done";
                } else if (st == SubmenuEnterStatus::Entered &&
                           execute_neighbor_daily_gift(ctx, target_name, cfg, submenu_hits)) {
                    ++res.neighbors_gifted;
                    report_row.gift.status = NeighborTaskStatus::Done;
                    report_row.gift.reason_code = "ok";
                    detail::emit_info(ctx, "每日友邻：已完成向「" + target_name + "」每日送礼");
                } else {
                    any_failed_for_target = true;
                    report_row.gift.status = NeighborTaskStatus::Failed;
                    report_row.gift.reason_code = "gift_failed";
                    detail::emit_warn(ctx, "每日友邻：向「" + target_name + "」每日送礼未完成");
                }
                sleep_interruptible(ctx, 0.55);
            }

            // 3) 可选：执行友邻特殊能力（绵朵莉玩偶兑换 / 多杰朗帽子盲盒 / 热贝尔猜猜石 / 哈佩诺交通问答）
            if (next_visit->need_ability && !ctx.should_stop()) {
                std::vector<OcrHit> submenu_hits;
                const auto st = enter_neighbor_submenu(ctx, target_name, SubmenuMode::NeedAbility, submenu_hits);
                if (st == SubmenuEnterStatus::EntryAbsentExited) {
                    report_row.special.status = NeighborTaskStatus::Skipped;
                    report_row.special.reason_code = "no_entry";
                } else if (st == SubmenuEnterStatus::PaymentBlockedExited) {
                    report_row.special.status = NeighborTaskStatus::Skipped;
                    report_row.special.reason_code = "payment_blocked";
                } else if (st == SubmenuEnterStatus::Entered) {
                    report_row.special = execute_neighbor_special_ability(ctx, target_name, ext_cfg, submenu_hits);
                    if (report_row.special.status == NeighborTaskStatus::Done) {
                        ++ext_res.abilities_used;
                        detail::emit_info(ctx, "每日友邻：已完成「" + target_name + "」友邻能力");
                    } else if (report_row.special.status == NeighborTaskStatus::Failed) {
                        any_failed_for_target = true;
                    }
                } else {
                    report_row.special.status = NeighborTaskStatus::Failed;
                    report_row.special.reason_code = "submenu_failed";
                    any_failed_for_target = true;
                }
                sleep_interruptible(ctx, 0.55);
            }

            // 4) 可选：邀请同行（invite_companion；同一时间最多同行一位）
            if (next_visit->need_companion && !companion_already_invited && !ctx.should_stop()) {
                std::vector<OcrHit> submenu_hits;
                const auto st = enter_neighbor_submenu(ctx, target_name, SubmenuMode::NeedCompanion, submenu_hits);
                if (st == SubmenuEnterStatus::EntryAbsentExited) {
                    report_row.companion.status = NeighborTaskStatus::Skipped;
                    report_row.companion.reason_code = "no_entry";
                } else if (st == SubmenuEnterStatus::PaymentBlockedExited) {
                    report_row.companion.status = NeighborTaskStatus::Skipped;
                    report_row.companion.reason_code = "payment_blocked";
                } else if (st == SubmenuEnterStatus::Entered) {
                    report_row.companion = execute_neighbor_invite_companion(ctx, target_name, submenu_hits);
                    if (report_row.companion.status == NeighborTaskStatus::Done) {
                        companion_already_invited = true;
                        ++ext_res.companions_invited;
                        detail::emit_info(ctx, "每日友邻：已邀请「" + target_name + "」同行");
                    } else if (report_row.companion.status == NeighborTaskStatus::Failed) {
                        any_failed_for_target = true;
                    }
                } else {
                    report_row.companion.status = NeighborTaskStatus::Failed;
                    report_row.companion.reason_code = "submenu_failed";
                    any_failed_for_target = true;
                }
                sleep_interruptible(ctx, 0.50);
            }
        }

        if (!ctx.should_stop()) {
            bool still_indoor = entered_house;
            if (!still_indoor) {
                if (auto ic = ctx.frames->capture(); ic.ok() && !ic.value.empty()) {
                    still_indoor = is_indoor_scene(ctx, ic.value.view());
                }
            }
            if (still_indoor) {
                if (exit_neighbor_house_to_world(ctx)) {
                    detail::emit_info(ctx, "每日友邻：已离开「" + target_name + "」房屋回到室外大世界");
                } else {
                    any_failed_for_target = true;
                    detail::emit_warn(ctx, "每日友邻：离开「" + target_name + "」房屋未确认回到室外");
                }
            }
        }

        if (any_failed_for_target) {
            ++res.neighbors_failed;
        }
    }

    ext_res.report.rows.reserve(report_rows.size());
    for (auto& kv : report_rows) {
        ext_res.report.rows.push_back(std::move(kv.second));
    }
    if (ext_cfg.emit_daily_report && !ext_res.report.rows.empty()) {
        emit_neighbor_daily_report_event(ctx, ext_res.report);
    }

    if (ctx.should_stop()) {
        res.ok = false;
        res.message = "每日友邻已手动停止（闲聊 " + std::to_string(res.neighbors_chatted) + " 位，送礼 " +
                      std::to_string(res.neighbors_gifted) + " 位）";
        return sync_return();
    }

    const int total_done = res.neighbors_chatted + res.neighbors_gifted + ext_res.requests_accepted +
                           ext_res.abilities_used + ext_res.companions_invited;
    res.ok = (res.neighbors_failed == 0 || total_done > 0);
    res.message = "每日友邻完成：闲聊 " + std::to_string(res.neighbors_chatted) + " 位，送礼 " +
                  std::to_string(res.neighbors_gifted) + " 位";
    if (ext_res.requests_accepted > 0) {
        res.message += "，委托 " + std::to_string(ext_res.requests_accepted) + " 位";
    }
    if (ext_res.abilities_used > 0) {
        res.message += "，能力 " + std::to_string(ext_res.abilities_used) + " 位";
    }
    if (ext_res.companions_invited > 0) {
        res.message += "，同行 " + std::to_string(ext_res.companions_invited) + " 位";
    }
    res.message += "，跳过 " + std::to_string(res.neighbors_skipped) + " 位";
    if (res.neighbors_failed > 0) {
        res.message += "，失败 " + std::to_string(res.neighbors_failed) + " 位";
    }
    detail::emit_info(ctx, res.message);
    return sync_return();
}

DailyNeighborResult run_daily_neighbor(TaskContext& ctx, const DailyNeighborConfig& cfg) {
    NeighborExtConfig ext_cfg{};
    ext_cfg.base = cfg;
    return run_daily_neighbor_ext(ctx, ext_cfg).base;
}

} // namespace petit
