#include "petit/task_daily_friend_chat.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/runtime/task_profile.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/food_vision.hpp"
#include "petit/json_lite.hpp"
#include "petit/recovery_friend_paging.hpp"
#include "petit/services/overlay_guard.hpp"
#include "../lifecycle/recovery_hud_cues.hpp"
#include "../task_internal.hpp"
#include "routine_common.hpp"

namespace petit {

namespace {

// 实机原生 1280x720（MuMu 虚拟屏）标定的友呼聊天、表情面板与弹窗几何常数。
constexpr double kMsgBtnCenterX720 = 932.4;
constexpr double kMsgBtnCenterY720 = 653.0;
constexpr double kInteractCenterX720 = 1144.3;
constexpr double kInteractCenterY720 = 656.6;
constexpr double kMsgBtnOffsetFromInteractX720 = kMsgBtnCenterX720 - kInteractCenterX720; // -211.9
constexpr double kMsgBtnOffsetFromInteractY720 = kMsgBtnCenterY720 - kInteractCenterY720; // -3.6

constexpr double kSendBtnCenterX720 = 768.7;
constexpr double kEmojiBtnCenterX720 = 694.9;
constexpr double kEmojiBtnCenterY720 = 628.5;
constexpr double kEmojiOffsetFromSendX720 = kEmojiBtnCenterX720 - kSendBtnCenterX720; // -73.8

// 实机 5 列中心（1280x720 原生测得）与首屏/触底两套精确行中心：
// 滑到底部硬停位时第 4、5 排位于 y=388.5 / 475.0（因底部额外留白比首屏第 2/3 排高 33.5px）。
constexpr std::array<double, 5> kEmojiColCentersX720 = {524.0, 610.7, 697.4, 782.7, 870.6};
constexpr std::array<double, 3> kEmojiTopRowCentersY720 = {334.5, 422.0, 508.5};
constexpr std::array<double, 2> kEmojiBottomRowCentersY720 = {388.5, 475.0};

constexpr double kEmojiPopupX720 = 466.0;
constexpr double kEmojiPopupY720 = 277.0;
constexpr double kEmojiPopupW720 = 478.0;
constexpr double kEmojiPopupH720 = 297.0;

constexpr double kChatCloseX720 = 1212.0;
constexpr double kChatCloseY720 = 46.0;

int to_720_y(int py, const CoordMapper& mapper) noexcept {
    const double s = std::max(0.25, mapper.scale());
    return static_cast<int>(std::lround(static_cast<double>(py - mapper.safe_rect().y) / s));
}

int to_720_x(int px, const CoordMapper& mapper) noexcept {
    const double s = std::max(0.25, mapper.scale());
    return static_cast<int>(std::lround(static_cast<double>(px - mapper.safe_rect().x) / s));
}

bool is_utf8_fullwidth_space_at(std::string_view s, std::size_t i) noexcept {
    return (i + 2 < s.size() &&
            static_cast<unsigned char>(s[i]) == 0xE3 &&
            static_cast<unsigned char>(s[i + 1]) == 0x80 &&
            static_cast<unsigned char>(s[i + 2]) == 0x80);
}

bool is_utf8_chinese_comma_at(std::string_view s, std::size_t i) noexcept {
    return (i + 2 < s.size() &&
            static_cast<unsigned char>(s[i]) == 0xEF &&
            static_cast<unsigned char>(s[i + 1]) == 0xBC &&
            static_cast<unsigned char>(s[i + 2]) == 0x8C);
}

bool is_digits_or_badge(std::string_view s) noexcept {
    if (s.empty()) return true;
    for (unsigned char ch : s) {
        if ((ch >= '0' && ch <= '9') || ch == '+' || ch == '/' || ch == '.' || ch == ' ') {
            continue;
        }
        return false;
    }
    return true;
}

bool sleep_interruptible(TaskContext& ctx, double seconds) {
    if (!ctx.clock) return !ctx.should_stop();
    const double step = 0.15;
    double remaining = seconds;
    while (remaining > 0.0) {
        if (ctx.should_stop()) return false;
        const double chunk = std::min(step, remaining);
        ctx.clock->sleep_s(chunk);
        remaining -= chunk;
    }
    return !ctx.should_stop();
}

bool is_youhu_page(TaskContext& ctx, const ImageView& fv) {
    if (!ctx.mapper || fv.empty()) return false;
    if (detail::recovery::has_youhu_tab_visual_cue(fv, *ctx.mapper)) return true;
    const Rect tab_roi = detail::map_720(*ctx.mapper, 40.0, 10.0, 500.0, 90.0);
    if (detail::find_ocr_roi(ctx, fv, tab_roi, {"星空过客", "星空好友"}).has_value()) {
        return true;
    }
    const Rect footer_roi = detail::map_720(*ctx.mapper, 20.0, 600.0, 260.0, 110.0);
    if (detail::find_ocr_roi(ctx, fv, footer_roi, {"好友申请"}).has_value()) {
        return true;
    }
    return false;
}

bool has_chat_dark_input_bar(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    const Rect roi = detail::map_720(mapper, 360.0, 610.0, 260.0, 42.0)
                         .clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.empty()) return false;
    const int sc = frame_bgr.channels();
    int dark = 0;
    int total = 0;
    for (int y = roi.y; y < roi.bottom(); y += 3) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = roi.x; x < roi.right(); x += 3) {
            const std::uint8_t* p = row + x * sc;
            ++total;
            if (p[0] <= 115 && p[1] <= 115 && p[2] <= 115) ++dark;
        }
    }
    return total > 0 && (dark * 100 >= total * 55);
}

bool is_chat_page(TaskContext& ctx, const ImageView& fv) {
    if (!ctx.mapper || fv.empty()) return false;
    const Rect header_roi = detail::map_720(*ctx.mapper, 20.0, 10.0, 180.0, 75.0);
    if (detail::find_ocr_roi(ctx, fv, header_roi, {"聊天"}).has_value()) {
        return true;
    }
    const Rect input_roi = detail::map_720(*ctx.mapper, 320.0, 585.0, 360.0, 95.0);
    if (detail::find_ocr_roi(ctx, fv, input_roi, {"输入聊天信息", "输入聊天"}).has_value()) {
        return true;
    }
    return locate_chat_send_button(fv, *ctx.mapper).has_value() && has_chat_dark_input_bar(fv, *ctx.mapper);
}

// 与 is_visitor_tab_active 对称：正向检测右侧「星空好友」页签处于金黄激活态且左侧「星空过客」未激活。
bool is_friends_tab_active_visual(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    const Rect left_roi = detail::map_720(mapper, 66.0, 25.0, 144.0, 30.0)
                              .clamped(frame_bgr.width(), frame_bgr.height());
    const Rect right_roi = detail::map_720(mapper, 268.0, 25.0, 144.0, 30.0)
                               .clamped(frame_bgr.width(), frame_bgr.height());
    if (left_roi.empty() || right_roi.empty()) return false;
    const int sc = frame_bgr.channels();
    auto gold_ratio = [&](const Rect& roi) -> double {
        int total = 0;
        int gold = 0;
        for (int y = roi.y; y < roi.bottom(); ++y) {
            const std::uint8_t* row = frame_bgr.row(y);
            for (int x = roi.x; x < roi.right(); ++x) {
                const std::uint8_t* p = row + x * sc;
                const int b = p[0], g = p[1], r = p[2];
                const int maxc = std::max({r, g, b});
                const int minc = std::min({r, g, b});
                const int delta = maxc - minc;
                ++total;
                if (maxc < 130 || delta <= 0) continue;
                const int s = (delta * 255) / maxc;
                if (s < 80) continue;
                int h = 0;
                if (maxc == r) {
                    h = 30 * (g - b) / delta;
                    if (h < 0) h += 180;
                } else if (maxc == g) {
                    h = 60 + 30 * (b - r) / delta;
                } else {
                    h = 120 + 30 * (r - g) / delta;
                }
                if (h >= 12 && h <= 42) {
                    ++gold;
                }
            }
        }
        return (total > 0) ? (static_cast<double>(gold) / static_cast<double>(total)) : 0.0;
    };
    return gold_ratio(right_roi) > 0.40 && gold_ratio(left_roi) < 0.20;
}

bool is_empty_friends_list(TaskContext& ctx, const ImageView& fv) {
    if (!ctx.mapper || fv.empty()) return false;
    const Rect count_roi = detail::map_720(*ctx.mapper, 860.0, 15.0, 340.0, 75.0);
    // 若右上角仍显示「星空过客」或视觉尚未切到「星空好友」，严禁将过客空态文案误判为好友列表为空。
    if (detail::find_ocr_roi(ctx, fv, count_roi, {"星空过客"}).has_value()) {
        return false;
    }
    if (detail::find_ocr_roi(ctx, fv, count_roi, {"好友0/", "好友 0/"}).has_value()) {
        return true;
    }
    if (!is_friends_tab_active_visual(fv, *ctx.mapper) || is_visitor_tab_active(fv, *ctx.mapper)) {
        return false;
    }
    const Rect center_roi = detail::map_720(*ctx.mapper, 340.0, 320.0, 600.0, 180.0);
    if (detail::find_ocr_roi(ctx, fv, center_roi, {"添加好友一起来探索吧", "添加好友"}).has_value()) {
        return true;
    }
    return false;
}

// 解析右上角「好友N/75」中的当前好友总数，便于单页好友免回拉与全员遍历完提前收尾。
std::optional<int> parse_total_friends_count_from_text(std::string_view text) noexcept {
    const std::string_view marker = "好友";
    std::size_t pos = text.find(marker);
    if (pos == std::string_view::npos) return std::nullopt;
    pos += marker.size();
    while (pos < text.size() && (text[pos] == ' ' || text[pos] == ':' || text[pos] == '\t')) ++pos;
    if (pos >= text.size() || text[pos] < '0' || text[pos] > '9') return std::nullopt;
    int val = 0;
    while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
        val = val * 10 + (text[pos] - '0');
        if (val > 999) return std::nullopt;
        ++pos;
    }
    if (pos >= text.size() || text[pos] != '/') return std::nullopt;
    return val;
}

std::optional<int> read_total_friends_count(TaskContext& ctx, const ImageView& fv) {
    if (!ctx.mapper || !ctx.ocr || fv.empty()) return std::nullopt;
    const Rect count_roi = detail::map_720(*ctx.mapper, 860.0, 15.0, 340.0, 75.0);
    const auto hits = detail::ocr_roi(ctx, fv, count_roi);
    for (const auto& h : hits) {
        if (auto n = parse_total_friends_count_from_text(h.text); n.has_value()) {
            return n;
        }
    }
    return std::nullopt;
}

bool has_pinned_banner_visible(const std::vector<OcrHit>& hits, const CoordMapper& mapper) noexcept {
    for (const auto& h : hits) {
        const int cy = to_720_y(h.box.center().y, mapper);
        if (cy >= 85 && cy <= 140 &&
            (h.text.find("友呼列表") != std::string::npos || h.text.find("置顶显示") != std::string::npos)) {
            return true;
        }
    }
    return false;
}

// 有界回拉列表顶部：仅在未处于顶部且好友总数 > 5 时执行，最多 6 次，允许 OCR ±6px 抖动判稳。
void rewind_friends_list_bounded(TaskContext& ctx,
                                 Image& io_frame,
                                 const Rect& list_roi,
                                 std::optional<int> expected_total_friends) {
    if (!ctx.mapper || !ctx.touch || !ctx.frames || !ctx.clock) return;
    if (expected_total_friends.has_value() && *expected_total_friends <= 5) {
        return;
    }
    if (!io_frame.empty()) {
        const auto init_hits = detail::ocr_roi(ctx, io_frame.view(), list_roi);
        if (has_pinned_banner_visible(init_hits, *ctx.mapper)) {
            return;
        }
    }
    const Point start_pt = detail::map_pt_720(*ctx.mapper, static_cast<double>(kFriendCardClickX720), 220.0);
    const Point end_pt = detail::map_pt_720(*ctx.mapper, static_cast<double>(kFriendCardClickX720), 580.0);
    int still = 0;
    for (int i = 0; i < 6 && !ctx.should_stop(); ++i) {
        const auto before = read_friend_list_rows(ctx, io_frame.view());
        if (before.empty()) break;
        if (!ctx.touch->swipe(start_pt.x, start_pt.y, end_pt.x, end_pt.y, kFriendSwipeDurationMs)) break;
        sleep_interruptible(ctx, 0.35);
        auto ac = ctx.frames->capture();
        if (!ac.ok() || ac.value.empty()) break;
        io_frame = std::move(ac.value);
        const auto after_hits = detail::ocr_roi(ctx, io_frame.view(), list_roi);
        if (has_pinned_banner_visible(after_hits, *ctx.mapper)) {
            break;
        }
        const auto after = read_friend_list_rows(ctx, io_frame.view());
        const auto shift = compute_friend_page_shift(before, after);
        if (!shift.has_value() || std::abs(*shift) <= kFriendShiftTolerancePx) {
            if (++still >= 2) break;
        } else {
            still = 0;
        }
    }
}

std::optional<std::string> read_chat_header_friend_name(TaskContext& ctx, const ImageView& fv) {
    if (!ctx.mapper || !ctx.ocr || fv.empty()) return std::nullopt;
    const Rect header_roi = detail::map_720(*ctx.mapper, 390.0, 48.0, 360.0, 72.0);
    const auto hits = detail::ocr_roi(ctx, fv, header_roi);
    const OcrHit* best = nullptr;
    for (const auto& h : hits) {
        const std::string name = normalize_friend_chat_name(h.text);
        if (name.empty() || is_friend_status_or_meta_line(name)) {
            continue;
        }
        if (best == nullptr || h.box.y < best->box.y) {
            best = &h;
        }
    }
    if (best == nullptr) return std::nullopt;
    return normalize_friend_chat_name(best->text);
}

// 检测并关闭友呼互动期间随机弹出的「好友互动总结」蓝色手账弹窗（点击其顶部右侧书签 X 按钮，720p ≈ (1125, 86)）。
bool dismiss_friend_summary_modal_if_present(TaskContext& ctx, Image& io_frame) {
    if (!ctx.mapper || !ctx.touch || !ctx.frames) return false;
    bool dismissed_any = false;
    for (int attempt = 0; attempt < 2 && !ctx.should_stop(); ++attempt) {
        if (io_frame.empty()) {
            if (auto cap = ctx.frames->capture(); cap.ok() && !cap.value.empty()) {
                io_frame = std::move(cap.value);
            } else {
                break;
            }
        }
        const ImageView fv = io_frame.view();
        const auto vis_hit = detect_friend_summary_popup(fv, *ctx.mapper);
        const Rect title_roi = ctx.mapper->map_roi(kFriendSummaryTitleRoiSpec);
        const bool ocr_hit =
            detail::find_ocr_roi(ctx, fv, title_roi, {"好友互动总结", "你和好友", "一起难忘的互动记录"}).has_value();
        if (!vis_hit.has_value() && !ocr_hit) {
            break;
        }
        const Point close_pt = vis_hit.has_value()
                                   ? vis_hit->close_pt
                                   : locate_friend_summary_close_button(fv, *ctx.mapper)
                                         .value_or(ctx.mapper->map_point(kFriendSummaryClosePointSpec));
        if (!ctx.touch->click(close_pt.x, close_pt.y)) {
            break;
        }
        dismissed_any = true;
        sleep_interruptible(ctx, 0.65);
        if (auto after = ctx.frames->capture(); after.ok() && !after.value.empty()) {
            io_frame = std::move(after.value);
        }
    }
    return dismissed_any;
}

bool clear_blocking_popups_and_verify_ingame(TaskContext& ctx,
                                             DailyFriendChatResult& res,
                                             Image& out_frame) {
    double last_call_check = -1e9;
    int clean_world_or_ui_hits = 0;

    for (int round = 0; round < 10 && !ctx.should_stop(); ++round) {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            res.ok = false;
            res.message = "每日好友聊天启动截屏失败";
            return false;
        }
        Image cur = std::move(cap.value);
        const ImageView fv = cur.view();

        if (routine::dismiss_unity_keyboard_bar_on_frame(ctx, fv, /*allow_wide_right_scan=*/false)) {
            sleep_interruptible(ctx, 0.35);
            continue;
        }

        std::string kind;
        bool guard_tripped = false;
        if (detail::dismiss_blocking_overlay_if_safe(ctx, fv, &kind, &guard_tripped)) {
            if (guard_tripped) {
                res.ok = false;
                res.message = "检测到网络异常或付费风险弹窗，已安全中止每日好友聊天";
                return false;
            }
            sleep_interruptible(ctx, 0.45);
            continue;
        }
        if (detail::dismiss_incoming_call_if_present(ctx, fv, last_call_check, /*interval_s=*/0.0)) {
            sleep_interruptible(ctx, 0.45);
            continue;
        }
        if (dismiss_friend_summary_modal_if_present(ctx, cur)) {
            sleep_interruptible(ctx, 0.35);
            continue;
        }
        if (routine::has_reward_popup_overlay(ctx, fv)) {
            (void)routine::dismiss_reward_popup(ctx, 2, false);
            continue;
        }

        // 若上次意外残留在聊天页，先退回友呼列表再开始统一流程。
        if (is_chat_page(ctx, fv)) {
            const Point close_pt = detail::map_pt_720(*ctx.mapper, kChatCloseX720, kChatCloseY720);
            (void)ctx.touch->click(close_pt.x, close_pt.y);
            sleep_interruptible(ctx, 0.55);
            continue;
        }

        if (is_youhu_page(ctx, fv) || detail::is_phone_menu_open(ctx, fv) || detail::is_main_world_hud(ctx, fv)) {
            out_frame = std::move(cur);
            return true;
        }

        // 未命中主世界或手机/友呼时，避免无限空转：允许最多 2 轮等待过渡动画。
        ++clean_world_or_ui_hits;
        if (clean_world_or_ui_hits >= 3) {
            out_frame = std::move(cur);
            return true;
        }
        sleep_interruptible(ctx, 0.50);
    }

    if (ctx.should_stop()) {
        res.ok = false;
        res.message = "每日好友聊天已手动停止";
        return false;
    }
    res.ok = false;
    res.message = "未能确认处于无弹窗游戏界面，已取消每日好友聊天";
    return false;
}

bool open_youhu_friends_tab(TaskContext& ctx, Image& io_frame, DailyFriendChatResult& res) {
    const Rect full_roi(0, 0, io_frame.width(), io_frame.height());

    if (!is_youhu_page(ctx, io_frame.view())) {
        if (!detail::is_phone_menu_open(ctx, io_frame.view())) {
            if (!detail::open_phone_menu(ctx)) {
                res.ok = false;
                res.message = "未能打开手机菜单，已中止每日好友聊天";
                return false;
            }
            if (auto mc = ctx.frames->capture(); mc.ok() && !mc.value.empty()) {
                io_frame = std::move(mc.value);
            }
        }
        if (ctx.should_stop()) return false;

        const Rect menu_roi = detail::map_720(*ctx.mapper, 60.0, 80.0, 560.0, 580.0);
        Point entry_pt = detail::map_pt_720(*ctx.mapper, 412.0, 316.0);
        if (auto entry = detail::find_ocr_roi(ctx, io_frame.view(), menu_roi, {"友呼", "好友"});
            entry.has_value()) {
            entry_pt = entry->box.center();
        }
        if (!ctx.touch->click(entry_pt.x, entry_pt.y)) {
            res.ok = false;
            res.message = "点击「友呼」应用失败";
            return false;
        }

        sleep_interruptible(ctx, 0.85);
        bool entered_youhu = false;
        for (int poll = 0; poll < 8 && !ctx.should_stop(); ++poll) {
            auto yc = ctx.frames->capture();
            if (yc.ok() && !yc.value.empty()) {
                io_frame = std::move(yc.value);
                if (is_youhu_page(ctx, io_frame.view()) ||
                    detail::find_ocr_roi(ctx, io_frame.view(), full_roi, {"星空过客", "星空好友", "好友申请"})
                        .has_value()) {
                    entered_youhu = true;
                    break;
                }
            }
            sleep_interruptible(ctx, 0.50);
        }
        if (!entered_youhu) {
            res.ok = false;
            res.message = "未能进入「友呼」界面，已中止每日好友聊天";
            return false;
        }
    }

    // 正向切换至「星空好友」页签：等待右侧金黄激活态或右上角出现「好友X/Y」，避免过客淡出期误放行。
    const Rect tab_roi = detail::map_720(*ctx.mapper, 40.0, 10.0, 500.0, 90.0);
    for (int switch_try = 0; switch_try < 3 && !ctx.should_stop(); ++switch_try) {
        if (is_friends_tab_active_visual(io_frame.view(), *ctx.mapper) &&
            !is_visitor_tab_active(io_frame.view(), *ctx.mapper)) {
            break;
        }
        Point tab_pt = detail::map_pt_720(*ctx.mapper, 384.0, 46.0);
        if (auto tab = detail::find_ocr_roi(ctx, io_frame.view(), tab_roi, {"星空好友"}); tab.has_value()) {
            tab_pt = tab->box.center();
        }
        if (!ctx.touch->click(tab_pt.x, tab_pt.y)) {
            break;
        }
        for (int poll = 0; poll < 5 && !ctx.should_stop(); ++poll) {
            sleep_interruptible(ctx, 0.35);
            if (auto fc = ctx.frames->capture(); fc.ok() && !fc.value.empty()) {
                io_frame = std::move(fc.value);
                if (is_friends_tab_active_visual(io_frame.view(), *ctx.mapper) &&
                    !is_visitor_tab_active(io_frame.view(), *ctx.mapper)) {
                    break;
                }
            }
        }
    }

    if (!ensure_friends_tab_active(ctx, io_frame)) {
        res.ok = false;
        res.message = "未能切换到「星空好友」页签，已中止每日好友聊天";
        return false;
    }
    (void)dismiss_friend_summary_modal_if_present(ctx, io_frame);
    return true;
}

// 确定性将 5 排表情面板滑到底部硬停位（起终点 480->340 全程位于 ScrollRect 视口内，实测不关窗且抵住底部硬停位）。
bool scroll_emoji_popup_to_bottom(TaskContext& ctx) {
    if (!ctx.touch || !ctx.mapper) return true;
    const Point start_pt = detail::map_pt_720(*ctx.mapper, 700.0, 480.0);
    const Point end_pt = detail::map_pt_720(*ctx.mapper, 700.0, 340.0);
    for (int step = 0; step < 2 && !ctx.should_stop(); ++step) {
        if (!ctx.touch->swipe(start_pt.x, start_pt.y, end_pt.x, end_pt.y, 450)) {
            return false;
        }
        sleep_interruptible(ctx, 0.40);
    }
    sleep_interruptible(ctx, 0.25);
    return !ctx.should_stop();
}

bool exit_chat_back_to_youhu(TaskContext& ctx, Image& out_frame) {
    for (int attempt = 0; attempt < 3 && !ctx.should_stop(); ++attempt) {
        const Point close_pt = detail::map_pt_720(*ctx.mapper, kChatCloseX720, kChatCloseY720);
        (void)ctx.touch->click(close_pt.x, close_pt.y);
        sleep_interruptible(ctx, 0.55);
        auto cap = ctx.frames->capture();
        if (cap.ok() && !cap.value.empty()) {
            out_frame = std::move(cap.value);
            if (is_youhu_page(ctx, out_frame.view()) && !is_chat_page(ctx, out_frame.view())) {
                return true;
            }
        }
    }
    return false;
}

} // namespace

std::string normalize_friend_chat_name(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    bool pending_space = false;
    std::size_t i = 0;
    while (i < raw.size()) {
        const unsigned char ch = static_cast<unsigned char>(raw[i]);
        if (common::is_ascii_space(ch)) {
            if (!out.empty()) pending_space = true;
            ++i;
            continue;
        }
        if (is_utf8_fullwidth_space_at(raw, i)) {
            if (!out.empty()) pending_space = true;
            i += 3;
            continue;
        }
        if (pending_space) {
            out.push_back(' ');
            pending_space = false;
        }
        out.push_back(static_cast<char>(ch));
        ++i;
    }
    return out;
}

std::vector<std::string> parse_friend_name_list(std::string_view raw) {
    std::vector<std::string> names;
    std::set<std::string> dedup;
    std::size_t token_start = 0;
    auto push_token = [&](std::size_t end) {
        if (end <= token_start) return;
        std::string norm = normalize_friend_chat_name(raw.substr(token_start, end - token_start));
        if (!norm.empty() && dedup.insert(norm).second) {
            names.push_back(std::move(norm));
        }
    };

    std::size_t i = 0;
    while (i < raw.size()) {
        if (raw[i] == ',' || raw[i] == '\n' || raw[i] == '\r') {
            push_token(i);
            ++i;
            token_start = i;
            continue;
        }
        if (is_utf8_chinese_comma_at(raw, i)) {
            push_token(i);
            i += 3;
            token_start = i;
            continue;
        }
        ++i;
    }
    push_token(raw.size());
    return names;
}

DailyFriendChatConfig DailyFriendChatConfig::from_json(std::string_view json) {
    DailyFriendChatConfig cfg;
    const auto parsed = parse_json(json);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& obj = parsed.value;

    if (const auto* v = obj.find("filter_enabled"); v != nullptr && v->is_bool()) {
        cfg.filter_enabled = v->as_bool(false);
    }
    if (const auto* v = obj.find("filter_mode"); v != nullptr && v->is_string()) {
        const std::string mode = common::to_lower_ascii(common::trim_ascii(v->as_string()));
        if (mode == "blacklist") {
            cfg.filter_mode = FriendFilterMode::Blacklist;
        } else {
            cfg.filter_mode = FriendFilterMode::Whitelist;
        }
    }
    if (const auto* v = obj.find("filter_names"); v != nullptr && v->is_string()) {
        cfg.filter_names_raw = v->as_string();
        cfg.filter_names = parse_friend_name_list(cfg.filter_names_raw);
    }
    if (const auto* v = obj.find("emoji_mode"); v != nullptr && v->is_string()) {
        const std::string mode = common::to_lower_ascii(common::trim_ascii(v->as_string()));
        if (mode == "fixed") {
            cfg.emoji_mode = ChatEmojiMode::Fixed;
        } else {
            cfg.emoji_mode = ChatEmojiMode::Random;
        }
    }
    if (const auto* v = obj.find("emoji_row"); v != nullptr) {
        if (v->is_number()) {
            cfg.emoji_row = std::clamp(v->as_int(1), 1, 5);
        } else if (v->is_string()) {
            const std::string s = common::trim_ascii(v->as_string());
            if (!s.empty()) {
                try {
                    cfg.emoji_row = std::clamp(std::stoi(s), 1, 5);
                } catch (...) {
                }
            }
        }
    }
    if (const auto* v = obj.find("emoji_col"); v != nullptr) {
        if (v->is_number()) {
            cfg.emoji_col = std::clamp(v->as_int(1), 1, 5);
        } else if (v->is_string()) {
            const std::string s = common::trim_ascii(v->as_string());
            if (!s.empty()) {
                try {
                    cfg.emoji_col = std::clamp(std::stoi(s), 1, 5);
                } catch (...) {
                }
            }
        }
    }
    const auto [safe_r, safe_c] = clamp_valid_emoji_slot(cfg.emoji_row, cfg.emoji_col);
    cfg.emoji_row = safe_r;
    cfg.emoji_col = safe_c;
    if (const auto* v = obj.find("random_max_row"); v != nullptr && v->is_number()) {
        cfg.random_max_row = std::clamp(v->as_int(5), 1, 5);
    }
    if (const auto* v = obj.find("max_friends"); v != nullptr && v->is_number()) {
        cfg.max_friends = std::clamp(v->as_int(75), 1, 75);
    }
    if (const auto* v = obj.find("random_seed"); v != nullptr && v->is_number()) {
        const double raw_seed = v->as_double(0.0);
        if (raw_seed > 0.0) {
            cfg.random_seed = static_cast<std::uint64_t>(raw_seed);
        }
    }
    return cfg;
}

bool should_chat_with_friend(std::string_view full_name, const DailyFriendChatConfig& cfg) {
    if (!cfg.filter_enabled) {
        return true;
    }
    const std::string norm = normalize_friend_chat_name(full_name);
    if (norm.empty()) {
        return false;
    }
    const bool in_list = std::find(cfg.filter_names.begin(), cfg.filter_names.end(), norm) != cfg.filter_names.end();
    if (cfg.filter_mode == FriendFilterMode::Whitelist) {
        return in_list;
    }
    return !in_list;
}

bool is_friend_status_or_meta_line(std::string_view text) {
    const std::string norm = normalize_friend_chat_name(text);
    if (norm.empty() || is_digits_or_badge(norm)) {
        return true;
    }
    static const std::array<std::string_view, 16> kMetaNeedles = {
        "友呼列表",
        "置顶显示",
        "好友申请",
        "挚友将在",
        "分钟前",
        "分前在线",
        "小时前",
        "天前",
        "周前",
        "月前",
        "刚刚在线",
        "当前在线",
        "前在线",
        "离线",
        "星空好友",
        "星空过客",
    };
    for (std::string_view needle : kMetaNeedles) {
        if (norm.find(needle) != std::string_view::npos) {
            return true;
        }
    }
    if (norm == "在线" || norm == "离线" || norm == "互动" || norm == "聊天") {
        return true;
    }
    return false;
}

std::vector<FriendChatCard> extract_friend_chat_cards(const std::vector<OcrHit>& hits,
                                                      const CoordMapper& mapper) {
    struct Entry {
        std::string text;
        int x_720 = 0;
        int y_720 = 0;
        Point center{};
    };
    std::vector<Entry> entries;
    entries.reserve(hits.size());
    for (const auto& h : hits) {
        const int cy_720 = to_720_y(h.box.center().y, mapper);
        const int cx_720 = to_720_x(h.box.center().x, mapper);
        const std::string text = normalize_friend_chat_name(h.text);
        if (text.empty()) continue;
        if (cy_720 < kFriendListTopY720 || cy_720 > kFriendListTopY720 + kFriendListHeight720) continue;
        if (is_friend_pinned_banner(text, cy_720)) continue;
        if (text.find("好友申请") != std::string::npos) continue;
        // 排除卡片最右侧未读红点角标区域（720p x > 385）
        if (cx_720 > 385) continue;
        entries.push_back(Entry{text, cx_720, cy_720, h.box.center()});
    }
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
        if (a.y_720 != b.y_720) return a.y_720 < b.y_720;
        return a.x_720 < b.x_720;
    });

    // 同一张好友卡片高度约 92-94px（姓名行距底栏在线状态约 51px），按纵向跨度 <= 60px 聚类。
    std::vector<std::vector<Entry>> clusters;
    for (const auto& e : entries) {
        if (!clusters.empty() && (e.y_720 - clusters.back().front().y_720) <= 60) {
            clusters.back().push_back(e);
        } else {
            clusters.push_back({e});
        }
    }

    std::vector<FriendChatCard> cards;
    cards.reserve(clusters.size());
    for (const auto& cl : clusters) {
        const Entry* name_entry = nullptr;
        for (const auto& e : cl) {
            if (!is_friend_status_or_meta_line(e.text)) {
                name_entry = &e;
                break; // 已按 y_720 升序排列，首条非状态行即为卡片顶部好友全名
            }
        }
        if (name_entry == nullptr) continue;

        int sum_y = 0;
        for (const auto& e : cl) sum_y += e.y_720;
        const int card_cy = (cl.size() >= 2) ? (sum_y / static_cast<int>(cl.size())) : (name_entry->y_720 + 22);

        FriendChatCard card;
        card.full_name = name_entry->text;
        card.center_y_720 = card_cy;
        card.click_pt = detail::map_pt_720(mapper, static_cast<double>(kFriendCardClickX720),
                                           static_cast<double>(std::clamp(card_cy, 115, 625)));
        cards.push_back(std::move(card));
    }
    return cards;
}

std::optional<Point> locate_chat_message_button(const ImageView& frame_bgr,
                                                const CoordMapper& mapper,
                                                std::optional<Point> interact_center) noexcept {
    double expected_x720 = kMsgBtnCenterX720;
    double expected_y720 = kMsgBtnCenterY720;
    if (interact_center.has_value()) {
        const double ix720 = static_cast<double>(to_720_x(interact_center->x, mapper));
        const double iy720 = static_cast<double>(to_720_y(interact_center->y, mapper));
        expected_x720 = std::clamp(ix720 + kMsgBtnOffsetFromInteractX720, 760.0, 1020.0);
        expected_y720 = std::clamp(iy720 + kMsgBtnOffsetFromInteractY720, 590.0, 700.0);
    }

    if (!frame_bgr.empty() && frame_bgr.channels() >= 3) {
        const Rect roi = detail::map_720(mapper, expected_x720 - 44.0, expected_y720 - 34.0, 88.0, 68.0)
                             .clamped(frame_bgr.width(), frame_bgr.height());
        if (!roi.empty()) {
            const int sc = frame_bgr.channels();
            std::int64_t sum_x = 0;
            std::int64_t sum_y = 0;
            int white_cnt = 0;
            int dark_cnt = 0;
            int total = 0;
            for (int y = roi.y; y < roi.bottom(); y += 2) {
                const std::uint8_t* row = frame_bgr.row(y);
                for (int x = roi.x; x < roi.right(); x += 2) {
                    const std::uint8_t* p = row + x * sc;
                    const int b = p[0], g = p[1], r = p[2];
                    ++total;
                    if (r >= 210 && g >= 205 && b >= 190) {
                        sum_x += x;
                        sum_y += y;
                        ++white_cnt;
                    } else if (r <= 80 && g <= 75 && b <= 70) {
                        ++dark_cnt;
                    }
                }
            }
            if (total > 0 && white_cnt >= 16 && dark_cnt * 100 >= total * 20) {
                return Point(static_cast<int>(sum_x / white_cnt), static_cast<int>(sum_y / white_cnt));
            }
        }
    }

    return detail::map_pt_720(mapper, expected_x720, expected_y720);
}

std::optional<Point> locate_chat_send_button(const ImageView& frame_bgr,
                                             const CoordMapper& mapper) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return std::nullopt;
    // 紧贴发送按钮区域（x∈[715,830], y∈[592,666]），避免右侧 3D 人物衣鞋或岛屿地面黄绿色像素拉偏质心。
    const Rect roi = detail::map_720(mapper, 715.0, 592.0, 115.0, 74.0)
                         .clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.empty()) return std::nullopt;
    const int sc = frame_bgr.channels();
    std::int64_t sum_x = 0;
    std::int64_t sum_y = 0;
    int yellow_cnt = 0;
    for (int y = roi.y; y < roi.bottom(); y += 2) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = roi.x; x < roi.right(); x += 2) {
            const std::uint8_t* p = row + x * sc;
            const int b = p[0], g = p[1], r = p[2];
            if (r >= 205 && g >= 160 && b <= 105 && (r - b) >= 110) {
                sum_x += x;
                sum_y += y;
                ++yellow_cnt;
            }
        }
    }
    const double scale = std::max(0.25, mapper.scale());
    // 实机 720p 发送按钮约 755 个步长2黄色像素；要求 >=300 且质心落于真实底栏区间，过滤进页淡入/背景残影。
    const int min_hits = std::max(40, static_cast<int>(std::lround(300.0 * scale * scale)));
    if (yellow_cnt < min_hits) return std::nullopt;
    const Point center(static_cast<int>(sum_x / yellow_cnt), static_cast<int>(sum_y / yellow_cnt));
    const int cx720 = to_720_x(center.x, mapper);
    const int cy720 = to_720_y(center.y, mapper);
    if (cx720 < 750 || cx720 > 795 || cy720 < 608 || cy720 > 650) {
        return std::nullopt;
    }
    return center;
}

std::optional<Point> locate_chat_emoji_button(const ImageView& frame_bgr,
                                              const CoordMapper& mapper) noexcept {
    double expected_x720 = kEmojiBtnCenterX720;
    double expected_y720 = kEmojiBtnCenterY720;
    if (auto send_pt = locate_chat_send_button(frame_bgr, mapper); send_pt.has_value()) {
        expected_x720 = std::clamp(static_cast<double>(to_720_x(send_pt->x, mapper)) + kEmojiOffsetFromSendX720,
                                   610.0, 760.0);
        expected_y720 = std::clamp(static_cast<double>(to_720_y(send_pt->y, mapper)), 595.0, 675.0);
    }

    if (!frame_bgr.empty() && frame_bgr.channels() >= 3) {
        const Rect roi = detail::map_720(mapper, expected_x720 - 24.0, expected_y720 - 24.0, 48.0, 48.0)
                             .clamped(frame_bgr.width(), frame_bgr.height());
        if (!roi.empty()) {
            const int sc = frame_bgr.channels();
            std::int64_t sum_x = 0;
            std::int64_t sum_y = 0;
            int bright_cnt = 0;
            for (int y = roi.y; y < roi.bottom(); y += 2) {
                const std::uint8_t* row = frame_bgr.row(y);
                for (int x = roi.x; x < roi.right(); x += 2) {
                    const std::uint8_t* p = row + x * sc;
                    const int b = p[0], g = p[1], r = p[2];
                    const int maxc = std::max({r, g, b});
                    const int minc = std::min({r, g, b});
                    if (minc >= 150 && (maxc - minc) <= 40) {
                        sum_x += x;
                        sum_y += y;
                        ++bright_cnt;
                    }
                }
            }
            if (bright_cnt >= 16) {
                return Point(static_cast<int>(sum_x / bright_cnt), static_cast<int>(sum_y / bright_cnt));
            }
        }
    }
    return detail::map_pt_720(mapper, expected_x720, expected_y720);
}

bool is_emoji_popup_open(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    const Rect roi = detail::map_720(mapper, kEmojiPopupX720 + 18.0, kEmojiPopupY720 + 14.0,
                                     kEmojiPopupW720 - 36.0, kEmojiPopupH720 - 28.0)
                         .clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.empty()) return false;
    const int sc = frame_bgr.channels();
    int charcoal = 0;
    int yellow_emoji = 0;
    int total = 0;
    for (int y = roi.y; y < roi.bottom(); y += 4) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = roi.x; x < roi.right(); x += 4) {
            const std::uint8_t* p = row + x * sc;
            const int b = p[0], g = p[1], r = p[2];
            ++total;
            const int spread = std::max({r, g, b}) - std::min({r, g, b});
            // 弹窗深灰底 RGB≈(65,64,60)
            if (r >= 42 && r <= 96 && g >= 40 && g <= 94 && b >= 36 && b <= 90 && spread <= 20) {
                ++charcoal;
            }
            // 弹窗内黄色表情像素（用于与纯暗背景区分）
            if (r >= 190 && g >= 160 && b <= 115 && (r - b) >= 85) {
                ++yellow_emoji;
            }
        }
    }
    if (total <= 0) return false;
    const double charcoal_ratio = static_cast<double>(charcoal) / static_cast<double>(total);
    const double yellow_ratio = static_cast<double>(yellow_emoji) / static_cast<double>(total);
    return charcoal_ratio >= 0.38 && yellow_ratio >= 0.03;
}

std::pair<int, int> clamp_valid_emoji_slot(int row_1based, int col_1based) noexcept {
    const int r = std::clamp(row_1based, 1, 5);
    int c = std::clamp(col_1based, 1, 5);
    // 实机表情面板共 24 个表情，第 5 排第 5 列为空位，自动回落至 (5,4) 避免空点。
    if (r == 5 && c == 5) {
        c = 4;
    }
    return {r, c};
}

Point compute_emoji_cell_point_720(int row_1based, int col_1based, bool at_bottom_stop) noexcept {
    const auto [safe_r, safe_c] = clamp_valid_emoji_slot(row_1based, col_1based);
    const double cx = kEmojiColCentersX720[static_cast<std::size_t>(safe_c - 1)];
    double cy = kEmojiTopRowCentersY720[0];
    if (at_bottom_stop || safe_r >= 4) {
        const int bot_idx = std::clamp(safe_r - 4, 0, 1);
        cy = kEmojiBottomRowCentersY720[static_cast<std::size_t>(bot_idx)];
    } else {
        cy = kEmojiTopRowCentersY720[static_cast<std::size_t>(safe_r - 1)];
    }
    return Point(static_cast<int>(std::lround(cx)), static_cast<int>(std::lround(cy)));
}

DailyFriendChatResult run_daily_friend_chat(TaskContext& ctx, const DailyFriendChatConfig& cfg) {
    DailyFriendChatResult res;
    if (ctx.should_stop()) {
        res.ok = false;
        res.message = "每日好友聊天已手动停止";
        return res;
    }
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.message = "每日好友聊天缺少运行时截图、触控或坐标句柄";
        detail::emit_warn(ctx, res.message);
        return res;
    }

    if (cfg.filter_enabled && cfg.filter_mode == FriendFilterMode::Whitelist && cfg.filter_names.empty()) {
        res.ok = false;
        res.message = "已启用好友白名单筛选，但名单为空，已安全中止";
        detail::emit_warn(ctx, res.message);
        return res;
    }

    PETIT_OP_ROUND(ctx);
    PETIT_OP_SPAN(common::OpCategory::Action, "daily_friend_chat");

    // 1. 确认在游戏内且无其他显示弹窗。
    Image frame;
    if (!clear_blocking_popups_and_verify_ingame(ctx, res, frame)) {
        detail::emit_warn(ctx, res.message);
        return res;
    }

    // 2. 打开手机 -> 友呼 -> 星空好友。
    if (!open_youhu_friends_tab(ctx, frame, res)) {
        detail::emit_warn(ctx, res.message);
        return res;
    }

    // 宽容左侧列表 ROI（95..390），防止置顶横幅首字或长昵称尾字被裁切。
    const Rect list_roi = detail::map_720(*ctx.mapper,
                                          95.0,
                                          static_cast<double>(kFriendListTopY720),
                                          295.0,
                                          static_cast<double>(kFriendListHeight720));

    // 等待「星空好友」卡片从服务端渲染就绪（最多轮询 3.6s），避免刚切页时淡入期误判空列表。
    std::optional<int> expected_total_friends;
    std::vector<OcrHit> initial_hits;
    int empty_confirm_streak = 0;
    for (int wait_poll = 0; wait_poll < 8 && !ctx.should_stop(); ++wait_poll) {
        (void)dismiss_friend_summary_modal_if_present(ctx, frame);
        expected_total_friends = read_total_friends_count(ctx, frame.view());
        const bool explicit_zero = (expected_total_friends.has_value() && *expected_total_friends == 0);
        const bool visual_empty = is_empty_friends_list(ctx, frame.view());
        if (explicit_zero || visual_empty) {
            ++empty_confirm_streak;
            if (explicit_zero || empty_confirm_streak >= 2) {
                (void)detail::close_subapp_and_phone_to_world(
                    ctx, [&ctx](const ImageView& v) { return is_youhu_page(ctx, v) || is_chat_page(ctx, v); });
                res.ok = true;
                res.message = "星空好友列表为空，无需发送表情";
                detail::emit_info(ctx, res.message);
                return res;
            }
        } else {
            empty_confirm_streak = 0;
        }
        initial_hits = detail::ocr_roi(ctx, frame.view(), list_roi);
        if (!extract_friend_chat_cards(initial_hits, *ctx.mapper).empty()) {
            break;
        }
        sleep_interruptible(ctx, 0.45);
        if (auto wc = ctx.frames->capture(); wc.ok() && !wc.value.empty()) {
            frame = std::move(wc.value);
        }
    }

    // 仅在必要时执行有界回拉（最多 6 次；顶部横幅已见或好友数 <= 5 直接跳过）。
    rewind_friends_list_bounded(ctx, frame, list_roi, expected_total_friends);
    std::vector<FriendListRow> current_rows = read_friend_list_rows(ctx, frame.view());
    detail::emit_info(
        ctx,
        "已进入「星空好友」（识别总数=" +
            (expected_total_friends.has_value() ? std::to_string(*expected_total_friends) : std::string("未知")) +
            "，筛选=" + (cfg.filter_enabled ? (cfg.filter_mode == FriendFilterMode::Whitelist ? "白名单" : "黑名单")
                                            : "全部互动") +
            "）");

    const std::uint64_t seed =
        (cfg.random_seed != 0)
            ? cfg.random_seed
            : (static_cast<std::uint64_t>(ctx.clock->now_s() * 1000.0) ^
               static_cast<std::uint64_t>(std::random_device{}()));
    std::mt19937_64 rng(seed);

    std::set<std::string> visited_names;
    std::set<std::string> matched_whitelist_names;
    const std::set<std::string> whitelist_targets(cfg.filter_names.begin(), cfg.filter_names.end());

    const Rect interact_roi = detail::map_720(*ctx.mapper, 940.0, 600.0, 320.0, 115.0);

    bool whitelist_completed = false;

    for (int page = 0; page <= kMaxFriendScrolls && !ctx.should_stop(); ++page) {
        if (res.friends_chatted >= cfg.max_friends) break;
        if (frame.empty()) {
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) break;
            frame = std::move(cap.value);
        }
        if (!expected_total_friends.has_value()) {
            expected_total_friends = read_total_friends_count(ctx, frame.view());
        }

        const auto hits = detail::ocr_roi(ctx, frame.view(), list_roi);
        const auto cards = extract_friend_chat_cards(hits, *ctx.mapper);
        if (current_rows.empty()) {
            current_rows = read_friend_list_rows(ctx, frame.view());
        }

        for (const auto& card : cards) {
            if (ctx.should_stop() || res.friends_chatted >= cfg.max_friends) break;
            if (!visited_names.insert(card.full_name).second) {
                continue;
            }

            if (!should_chat_with_friend(card.full_name, cfg)) {
                ++res.friends_skipped;
                continue;
            }

            // 选中该好友卡片。
            if (!ctx.touch->click(card.click_pt.x, card.click_pt.y)) {
                ++res.friends_failed;
                detail::emit_warn(ctx, "每日好友聊天阶段失败：stage=click_card");
                continue;
            }
            sleep_interruptible(ctx, 0.45);
            if (ctx.should_stop()) break;

            Image detail_frame;
            if (auto dc = ctx.frames->capture(); dc.ok() && !dc.value.empty()) {
                detail_frame = std::move(dc.value);
            } else {
                ++res.friends_failed;
                detail::emit_warn(ctx, "每日好友聊天阶段失败：stage=capture_detail");
                continue;
            }
            (void)dismiss_friend_summary_modal_if_present(ctx, detail_frame);

            // 定位并点击「互动」左侧的消息气泡按钮。
            std::optional<Point> interact_pt;
            if (auto ih = detail::find_ocr_roi(ctx, detail_frame.view(), interact_roi, {"互动"}); ih.has_value()) {
                interact_pt = ih->box.center();
            }
            const auto msg_pt = locate_chat_message_button(detail_frame.view(), *ctx.mapper, interact_pt);
            if (!msg_pt.has_value()) {
                ++res.friends_failed;
                detail::emit_warn(ctx, "每日好友聊天阶段失败：stage=locate_msg_btn");
                continue;
            }

            bool entered_chat = false;
            Image chat_frame;
            for (int tap_try = 0; tap_try < 2 && !entered_chat && !ctx.should_stop(); ++tap_try) {
                if (!ctx.touch->click(msg_pt->x, msg_pt->y)) break;
                for (int poll = 0; poll < 6 && !ctx.should_stop(); ++poll) {
                    sleep_interruptible(ctx, 0.35);
                    if (auto cc = ctx.frames->capture(); cc.ok() && !cc.value.empty()) {
                        chat_frame = std::move(cc.value);
                        if (dismiss_friend_summary_modal_if_present(ctx, chat_frame)) {
                            // 互动期间弹出「好友互动总结」：已点击右上书签关闭，重新点击消息按钮进聊天。
                            break;
                        }
                        if (is_chat_page(ctx, chat_frame.view()) &&
                            locate_chat_send_button(chat_frame.view(), *ctx.mapper).has_value()) {
                            // 等待入页过渡动画完全落地后再取稳定帧，避免底栏仍在滑动时定位偏左。
                            sleep_interruptible(ctx, 0.25);
                            if (auto sc = ctx.frames->capture(); sc.ok() && !sc.value.empty()) {
                                chat_frame = std::move(sc.value);
                            }
                            entered_chat = true;
                            break;
                        }
                    }
                }
            }
            if (!entered_chat) {
                ++res.friends_failed;
                detail::emit_warn(ctx, "每日好友聊天阶段失败：stage=enter_chat msg=(" + std::to_string(msg_pt->x) +
                                           "," + std::to_string(msg_pt->y) + ")");
                continue;
            }

            // 启用黑白名单筛选时，在聊天窗顶部再次校验好友全名防止滚动错位误发。
            if (cfg.filter_enabled) {
                if (auto header_name = read_chat_header_friend_name(ctx, chat_frame.view());
                    header_name.has_value() && !should_chat_with_friend(*header_name, cfg)) {
                    ++res.friends_skipped;
                    (void)exit_chat_back_to_youhu(ctx, frame);
                    continue;
                }
            }

            // 每次重试均基于最新画面重新定位表情按钮，末次重试回退至实机标定锚点，避免复用过渡帧偏移坐标。
            bool popup_ready = false;
            Image popup_frame;
            Point last_emoji_btn = detail::map_pt_720(*ctx.mapper, kEmojiBtnCenterX720, kEmojiBtnCenterY720);
            for (int open_try = 0; open_try < 3 && !popup_ready && !ctx.should_stop(); ++open_try) {
                if (open_try > 0) {
                    if (auto rc = ctx.frames->capture(); rc.ok() && !rc.value.empty()) {
                        chat_frame = std::move(rc.value);
                    }
                }
                if (open_try < 2) {
                    const auto located = locate_chat_emoji_button(chat_frame.view(), *ctx.mapper);
                    last_emoji_btn = located.value_or(
                        detail::map_pt_720(*ctx.mapper, kEmojiBtnCenterX720, kEmojiBtnCenterY720));
                } else {
                    last_emoji_btn = detail::map_pt_720(*ctx.mapper, kEmojiBtnCenterX720, kEmojiBtnCenterY720);
                }
                if (!ctx.touch->click(last_emoji_btn.x, last_emoji_btn.y)) break;
                for (int poll = 0; poll < 4 && !ctx.should_stop(); ++poll) {
                    sleep_interruptible(ctx, 0.30);
                    if (auto pc = ctx.frames->capture(); pc.ok() && !pc.value.empty()) {
                        popup_frame = std::move(pc.value);
                        if (is_emoji_popup_open(popup_frame.view(), *ctx.mapper)) {
                            popup_ready = true;
                            break;
                        }
                    }
                }
            }
            if (!popup_ready) {
                ++res.friends_failed;
                detail::emit_warn(ctx, "每日好友聊天阶段失败：stage=open_emoji_popup btn=(" +
                                           std::to_string(last_emoji_btn.x) + "," +
                                           std::to_string(last_emoji_btn.y) + ")");
                (void)exit_chat_back_to_youhu(ctx, frame);
                continue;
            }

            // 计算目标表情排/列（随机或固定）：
            // - 第 1–3 排：首屏零滚动直点；
            // - 第 4–5 排：滑到底部硬停位（2 次上滑消除惯性漂移）后按实测底部行中心点击。
            int target_row = cfg.emoji_row;
            int target_col = cfg.emoji_col;
            if (cfg.emoji_mode == ChatEmojiMode::Random) {
                const int max_r = std::clamp(cfg.random_max_row, 1, 5);
                const int valid_total = (max_r >= 5) ? 24 : (max_r * 5);
                std::uniform_int_distribution<int> slot_dist(0, valid_total - 1);
                const int slot = slot_dist(rng);
                target_row = slot / 5 + 1;
                target_col = slot % 5 + 1;
            }
            const auto [clamped_r, clamped_c] = clamp_valid_emoji_slot(target_row, target_col);
            target_row = clamped_r;
            target_col = clamped_c;

            const bool need_bottom_scroll = (target_row >= 4);
            if (need_bottom_scroll) {
                (void)scroll_emoji_popup_to_bottom(ctx);
            }
            const Point cell_720 = compute_emoji_cell_point_720(target_row, target_col, need_bottom_scroll);
            const Point cell_pt = detail::map_pt_720(
                *ctx.mapper, static_cast<double>(cell_720.x), static_cast<double>(cell_720.y));

            bool sent_ok = false;
            for (int send_try = 0; send_try < 2 && !sent_ok && !ctx.should_stop(); ++send_try) {
                if (!ctx.touch->click(cell_pt.x, cell_pt.y)) break;
                sleep_interruptible(ctx, 0.45);
                if (auto ac = ctx.frames->capture(); ac.ok() && !ac.value.empty()) {
                    Image after_send = std::move(ac.value);
                    if (dismiss_friend_summary_modal_if_present(ctx, after_send)) {
                        sent_ok = true;
                        break;
                    }
                    if (!is_emoji_popup_open(after_send.view(), *ctx.mapper)) {
                        sent_ok = true;
                        break;
                    }
                }
            }

            if (sent_ok) {
                ++res.friends_chatted;
                detail::emit_info(ctx, "每日好友聊天已发送表情：第" + std::to_string(target_row) + "排第" +
                                           std::to_string(target_col) + "列（累计 " +
                                           std::to_string(res.friends_chatted) + " 位）");
                if (cfg.filter_enabled && cfg.filter_mode == FriendFilterMode::Whitelist) {
                    matched_whitelist_names.insert(card.full_name);
                }
            } else {
                ++res.friends_failed;
                detail::emit_warn(ctx, "每日好友聊天阶段失败：stage=confirm_emoji_sent slot=r" +
                                           std::to_string(target_row) + "c" + std::to_string(target_col) +
                                           " cell=(" + std::to_string(cell_pt.x) + "," +
                                           std::to_string(cell_pt.y) + ")");
            }

            // 返回友呼「星空好友」页并清掉可能顺带弹出的「好友互动总结」，继续下一位好友。
            if (!exit_chat_back_to_youhu(ctx, frame)) {
                break;
            }
            (void)dismiss_friend_summary_modal_if_present(ctx, frame);
            current_rows = read_friend_list_rows(ctx, frame.view());

            if (cfg.filter_enabled && cfg.filter_mode == FriendFilterMode::Whitelist &&
                matched_whitelist_names.size() >= whitelist_targets.size()) {
                whitelist_completed = true;
                break;
            }
        }

        if (whitelist_completed || ctx.should_stop() || res.friends_chatted >= cfg.max_friends) {
            break;
        }
        if (!expected_total_friends.has_value() && !frame.empty()) {
            expected_total_friends = read_total_friends_count(ctx, frame.view());
        }
        if (expected_total_friends.has_value() &&
            static_cast<int>(visited_names.size()) >= *expected_total_friends) {
            break;
        }

        // 向下翻页加载更多好友：若无位移则在原地最多重试 1 次滚动，绝不将未翻动的同一页回流重扫导致 OCR 抖动重复互动。
        bool moved_to_next_page = false;
        for (int scroll_try = 0; scroll_try < 2 && !ctx.should_stop(); ++scroll_try) {
            std::vector<FriendListRow> next_rows;
            Image next_frame;
            const auto shift = scroll_friends_list_down(ctx, current_rows, next_rows, &next_frame);
            if (!next_frame.empty()) {
                frame = std::move(next_frame);
            }
            if (!next_rows.empty()) {
                current_rows = std::move(next_rows);
            }
            if (shift.has_value() && *shift > kFriendShiftTolerancePx) {
                ++res.pages_scrolled;
                moved_to_next_page = true;
                break;
            }
        }
        if (!moved_to_next_page) {
            break;
        }
    }

    // 退回主世界 HUD，保证不影响后续日常任务。
    (void)detail::close_subapp_and_phone_to_world(
        ctx, [&ctx](const ImageView& v) { return is_youhu_page(ctx, v) || is_chat_page(ctx, v); });

    if (ctx.should_stop()) {
        res.ok = false;
        res.message = "每日好友聊天已手动停止（已互动 " + std::to_string(res.friends_chatted) + " 位，跳过 " +
                      std::to_string(res.friends_skipped) + " 位）";
        return res;
    }

    res.ok = (res.friends_failed == 0 || res.friends_chatted > 0);
    res.message = "每日好友聊天完成：已互动 " + std::to_string(res.friends_chatted) + " 位，跳过 " +
                  std::to_string(res.friends_skipped) + " 位" +
                  (res.friends_failed > 0 ? ("，失败 " + std::to_string(res.friends_failed) + " 位") : std::string()) +
                  "（翻页 " + std::to_string(res.pages_scrolled) + " 次）";
    detail::emit_info(ctx, res.message);
    return res;
}

} // namespace petit
