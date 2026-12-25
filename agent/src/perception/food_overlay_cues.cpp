#include "petit/food_vision.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/text/ascii_str.hpp"
#include "petit/intl_lexicon.hpp"
#include "petit/zh_text.hpp"

namespace petit {

const std::vector<std::string_view>& coop_stamina_depleted_keywords() {
    // #260/#265: 联机生机值耗尽无法通过进食恢复，命中后应直接安全停机而非反复吃食物。
    static const std::vector<std::string_view> kList = {
        "联机生机值已耗尽",
        "生机值已耗尽",
        "今日联机生机值已达上限",
        "联机生机已耗尽",
    };
    return kList;
}

const std::vector<std::string_view>& miracle_food_confirm_keywords() {
    // PR #806 奇迹料理确认弹窗关键词（需自动确认，绝不可按过饱取消）。
    static const std::vector<std::string_view> kList = {
        "难得烹饪", "難得烹飪", "奇迹般的美味", "奇蹟般的美味",
        "miracle of flavor", "exceptionally prepared",
    };
    return kList;
}

const std::vector<std::string_view>& miracle_confirm_button_labels() {
    static const std::vector<std::string_view> kList = {
        "继续食用", "繼續食用", "eat more",
        "确定", "確定", "确认", "確認", "confirm",
    };
    return kList;
}

const std::vector<std::string_view>& blocking_purchase_forbid_keywords() {
    static const std::vector<std::string_view> kList = {
        "购买", "充值", "支付", "消耗", "退出游戏", "确定退出",
        "¥", "￥", "开通", "订阅", "商城",
    };
    return kList;
}

const std::vector<std::string_view>& startup_overlay_forbid_keywords() {
    static const std::vector<std::string_view> kList = {
        "验证码", "密码登录", "扫码登录", "手机登录", "账号登录",
        "找回密码", "忘记密码", "用户协议", "隐私政策", "隐私保护", "服务协议",
        "发现新版本", "资源更新", "需要更新", "下载更新", "更新资源",
        "重新启动", "重启游戏", "需要重启", "请重启",
    };
    return kList;
}

bool is_daily_card_overlay_texts(const std::vector<std::string>& texts) {
    static const std::vector<std::string_view> kDirectDailyCardKeywords = {
        "种星月卡每日福利", "月卡每日福利", "每日月卡福利",
        "季卡每日赠礼", "季卡每日福利", "每日季卡赠礼", "每日季卡福利",
        "每日福利领取",
    };
    if (contains_any_keyword(texts, kDirectDailyCardKeywords)) {
        return true;
    }
    // 拆行并排标题（如「种星月卡」+「每日福利」或「季卡」+「每日赠礼/每日福利」）及英文月卡/季卡。
    std::string joined;
    for (const auto& t : texts) {
        joined += normalize_zh_ocr(t);
        joined.push_back(' ');
    }
    std::string compact;
    compact.reserve(joined.size());
    std::string lower;
    lower.reserve(joined.size());
    for (unsigned char c : joined) {
        if (c > 0x20u) {
            compact.push_back(static_cast<char>(c));
        }
        lower.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c));
    }
    if ((compact.find("种星月卡") != std::string::npos || compact.find("月卡") != std::string::npos) &&
        compact.find("每日福利") != std::string::npos) {
        return true;
    }
    if (compact.find("季卡") != std::string::npos &&
        (compact.find("每日赠礼") != std::string::npos || compact.find("每日福利") != std::string::npos)) {
        return true;
    }
    if (lower.find("planet nurturing pass") != std::string::npos &&
        lower.find("daily reward") != std::string::npos) {
        return true;
    }
    if (lower.find("season pass") != std::string::npos &&
        (lower.find("daily gift") != std::string::npos || lower.find("daily reward") != std::string::npos)) {
        return true;
    }
    return false;
}

// 仅豁免月卡/季卡低天数提示行：(有效期|当前)?剩余<数字>天可?(前往)?续费。
bool is_daily_card_low_days_renewal_line(std::string_view raw) {
    const std::string norm = normalize_zh_ocr(raw);
    std::string s;
    s.reserve(norm.size());
    for (unsigned char c : norm) {
        if (c > 0x20u) s.push_back(static_cast<char>(c));
    }
    std::string_view sv(s);
    if (sv.starts_with("有效期")) {
        sv.remove_prefix(std::string_view("有效期").size());
    } else if (sv.starts_with("当前")) {
        sv.remove_prefix(std::string_view("当前").size());
    }
    if (!sv.starts_with("剩余")) return false;
    sv.remove_prefix(std::string_view("剩余").size());
    std::size_t digits = 0;
    while (digits < sv.size() && sv[digits] >= '0' && sv[digits] <= '9') {
        ++digits;
    }
    if (digits == 0) return false;
    sv.remove_prefix(digits);
    if (!sv.starts_with("天")) return false;
    sv.remove_prefix(std::string_view("天").size());
    if (sv.starts_with("可")) {
        sv.remove_prefix(std::string_view("可").size());
    }
    if (sv.starts_with("前往")) {
        sv.remove_prefix(std::string_view("前往").size());
    }
    return sv == "续费";
}

std::vector<std::string> filter_daily_card_low_days_renewal_lines(const std::vector<std::string>& texts) {
    if (!is_daily_card_overlay_texts(texts)) {
        return texts;
    }
    std::vector<std::string> checked;
    checked.reserve(texts.size());
    for (const auto& t : texts) {
        if (!is_daily_card_low_days_renewal_line(t)) {
            checked.push_back(t);
        }
    }
    return checked;
}

namespace {

bool contains_ascii_word(std::string_view lower, std::string_view word) {
    auto is_alnum = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
    };
    std::size_t pos = 0;
    while ((pos = lower.find(word, pos)) != std::string_view::npos) {
        const bool left_ok = (pos == 0) || !is_alnum(lower[pos - 1]);
        const std::size_t end = pos + word.size();
        const bool right_ok = (end >= lower.size()) || !is_alnum(lower[end]);
        if (left_ok && right_ok) return true;
        pos += word.size();
    }
    return false;
}

} // namespace

bool has_blocking_overlay_forbid_texts(const std::vector<std::string>& texts) {
    if (contains_any_keyword(texts, blocking_purchase_forbid_keywords())) {
        return true;
    }
    const std::vector<std::string> checked = filter_daily_card_low_days_renewal_lines(texts);
    if (contains_any_keyword(checked, blocking_overlay_forbid_keywords())) {
        return true;
    }
    std::string lower;
    for (const auto& t : checked) {
        for (unsigned char c : t) {
            lower.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c));
        }
        lower.push_back(' ');
    }
    static constexpr std::string_view kShortWords[] = {
        "buy", "pay", "quit", "mua", "nap",
    };
    for (std::string_view w : kShortWords) {
        if (contains_ascii_word(lower, w)) return true;
    }
    static constexpr std::string_view kSubstrings[] = {
        "purchase", "renew", "price", "subscribe", "top up", "top-up",
        "mall", "exit game", "gia hạn", "gia han", "thanh toán", "thanh toan", "nạp",
    };
    for (std::string_view kw : kSubstrings) {
        if (lower.find(kw) != std::string::npos) return true;
    }
    return false;
}

bool has_startup_unsafe_overlay_texts(const std::vector<std::string>& texts) {
    if (contains_any_keyword(texts, startup_overlay_forbid_keywords())) {
        return true;
    }
    static constexpr std::string_view kExactForbidZh[] = {
        "开始游戏", "进入游戏", "点击进入", "点击开始游戏",
        "点击进入游戏", "点击屏幕开始游戏", "点击屏幕进入游戏",
    };
    static constexpr std::string_view kExactForbidEn[] = {
        "log in", "sign in", "login", "start game", "enter game",
        "tap to enter", "click to enter",
    };
    std::string lower_all;
    for (const auto& t : texts) {
        const std::string norm = normalize_zh_ocr(t);
        std::string compact_zh;
        std::string trimmed_lower;
        for (unsigned char c : norm) {
            if (c > 0x20u) compact_zh.push_back(static_cast<char>(c));
            const char lc = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c);
            lower_all.push_back(lc);
            if (c <= 0x20u) {
                if (!trimmed_lower.empty() && trimmed_lower.back() != ' ') trimmed_lower.push_back(' ');
            } else {
                trimmed_lower.push_back(lc);
            }
        }
        lower_all.push_back(' ');
        while (!trimmed_lower.empty() && trimmed_lower.back() == ' ') trimmed_lower.pop_back();
        for (std::string_view kw : kExactForbidZh) {
            if (compact_zh == kw) return true;
        }
        for (std::string_view kw : kExactForbidEn) {
            if (trimmed_lower == kw) return true;
        }
    }
    static constexpr std::string_view kEnglishForbid[] = {
        "verification code", "password", "qr code login", "scan to log in",
        "privacy policy", "terms of service", "user agreement",
        "update available", "new version", "restart game",
    };
    for (std::string_view kw : kEnglishForbid) {
        if (lower_all.find(kw) != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool is_coop_stamina_depleted_texts(const std::vector<std::string>& texts) {
    if (contains_any_keyword(texts, coop_stamina_depleted_keywords())) {
        return true;
    }
    for (const auto& t : texts) {
        if (lexicon_matches_any(t, LexiconDomain::CoopStatus, ClientLocale::Auto)) {
            return true;
        }
    }
    return false;
}

bool is_miracle_food_confirm_texts(const std::vector<std::string>& texts) {
    return contains_any_keyword(texts, miracle_food_confirm_keywords());
}

bool is_miracle_confirm_button_text(std::string_view text) {
    const std::string norm = common::to_lower_ascii(normalize_zh_ocr(text));
    for (std::string_view kw : miracle_confirm_button_labels()) {
        const std::string kw_norm = common::to_lower_ascii(normalize_zh_ocr(kw));
        if (!kw_norm.empty() && norm.find(kw_norm) != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool has_friendship_completion_cue(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return false;
    }
    const double s = std::max(0.25, mapper.scale());
    const Rect roi{
        mapper.safe_rect().x + static_cast<int>(std::lround(530.0 * s)),
        mapper.safe_rect().y + static_cast<int>(std::lround(120.0 * s)),
        static_cast<int>(std::lround(220.0 * s)),
        static_cast<int>(std::lround(136.0 * s)),
    };
    const Rect r = roi.clamped(frame_bgr.width(), frame_bgr.height());
    if (r.empty()) {
        return false;
    }
    const int w = r.w;
    const int h = r.h;
    const int sc = frame_bgr.channels();
    const std::size_t total_px = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    const double area_scale = s * s;

    std::vector<std::uint8_t> yellow(total_px, 0);
    std::vector<std::uint8_t> hue_buf(total_px, 0);
    std::vector<std::uint8_t> val_buf(total_px, 0);
    std::vector<int> bg_v;
    bg_v.reserve(total_px);
    int yellow_count = 0;

    // #1485：色相收紧至暖金黄 (H 18..34, S>=140, V>=180) 用于连通域提取，并要求压暗弹窗背景与
    // 每个候选连通域内部中位色相/亮度达标 (median H >= 21.5, median V >= 215)，防止向阳橙棕岸边土壁误判。
    for (int dy = 0; dy < h; ++dy) {
        const std::uint8_t* row = frame_bgr.row(r.y + dy);
        for (int dx = 0; dx < w; ++dx) {
            const std::uint8_t* p = row + (r.x + dx) * sc;
            std::uint8_t hh = 0;
            std::uint8_t ss = 0;
            std::uint8_t vv = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], hh, ss, vv);
            const std::size_t idx = static_cast<std::size_t>(dy) * static_cast<std::size_t>(w) +
                                    static_cast<std::size_t>(dx);
            hue_buf[idx] = hh;
            val_buf[idx] = vv;
            if (hh >= 18u && hh <= 34u && ss >= 140u && vv >= 180u) {
                yellow[idx] = 1;
                ++yellow_count;
            } else {
                bg_v.push_back(static_cast<int>(vv));
            }
        }
    }
    if (static_cast<double>(yellow_count) / area_scale < 1800.0 || bg_v.empty()) {
        return false;
    }
    auto exact_median_int = [](std::vector<int>& vals) -> double {
        const std::size_t n = vals.size();
        const std::size_t mid = n / 2u;
        std::nth_element(vals.begin(), vals.begin() + static_cast<std::ptrdiff_t>(mid), vals.end());
        const int hi = vals[mid];
        if ((n & 1u) != 0u) {
            return static_cast<double>(hi);
        }
        const int lo = *std::max_element(vals.begin(), vals.begin() + static_cast<std::ptrdiff_t>(mid));
        return 0.5 * static_cast<double>(lo + hi);
    };
    if (exact_median_int(bg_v) > 135.0) {
        return false;
    }

    // 4 邻域连通域标记
    std::vector<int> labels(total_px, 0);
    std::vector<int> q;
    q.reserve(1024);
    std::vector<int> comp_h;
    std::vector<int> comp_v;
    int next_label = 0;

    for (int sy = 0; sy < h; ++sy) {
        for (int sx = 0; sx < w; ++sx) {
            const int idx0 = sy * w + sx;
            if (!yellow[static_cast<std::size_t>(idx0)] || labels[static_cast<std::size_t>(idx0)] != 0) {
                continue;
            }
            ++next_label;
            q.clear();
            q.push_back(idx0);
            labels[static_cast<std::size_t>(idx0)] = next_label;
            int min_x = sx, max_x = sx, min_y = sy, max_y = sy, area = 0;
            for (std::size_t qi = 0; qi < q.size(); ++qi) {
                const int cur = q[qi];
                const int cy = cur / w;
                const int cx = cur % w;
                ++area;
                min_x = std::min(min_x, cx);
                max_x = std::max(max_x, cx);
                min_y = std::min(min_y, cy);
                max_y = std::max(max_y, cy);
                const int dirs[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
                for (const auto& d : dirs) {
                    const int nx = cx + d[0];
                    const int ny = cy + d[1];
                    if (nx >= 0 && nx < w && ny >= 0 && ny < h) {
                        const int nidx = ny * w + nx;
                        if (yellow[static_cast<std::size_t>(nidx)] && labels[static_cast<std::size_t>(nidx)] == 0) {
                            labels[static_cast<std::size_t>(nidx)] = next_label;
                            q.push_back(nidx);
                        }
                    }
                }
            }
            const int cw = max_x - min_x + 1;
            const int ch = max_y - min_y + 1;
            const double w_720 = static_cast<double>(cw) / s;
            const double h_720 = static_cast<double>(ch) / s;
            const double a_720 = static_cast<double>(area) / area_scale;
            if (w_720 < 72.0 || w_720 > 170.0 || h_720 < 40.0 || h_720 > 106.0 ||
                a_720 < 1800.0 || a_720 > 9000.0) {
                continue;
            }
            // #1485：复核连通域内部中位色相 >= 21.5 且中位亮度 >= 215，排除向阳橙棕土壁 (H≈19..22, V≈198..228)。
            comp_h.clear();
            comp_v.clear();
            comp_h.reserve(q.size());
            comp_v.reserve(q.size());
            for (const int cur : q) {
                const std::size_t uidx = static_cast<std::size_t>(cur);
                comp_h.push_back(static_cast<int>(hue_buf[uidx]));
                comp_v.push_back(static_cast<int>(val_buf[uidx]));
            }
            if (exact_median_int(comp_h) < 21.5 || exact_median_int(comp_v) < 215.0) {
                continue;
            }
            // PR #1025：贴靠 ROI 左右边缘且同时接触上下边缘或宽度不超过 ROI 一半的金色块多为被裁切的鱼塘岸壁/岩石，跳过。
            const bool touches_side = (min_x == 0 || max_x == w - 1);
            if (touches_side && (min_y == 0 || max_y == h - 1 || cw <= w / 2)) {
                continue;
            }
            // PR #847：暗色水面上的平顶金黄鱼塘岸壁顶部 1/5 几乎被实心填满，与星尖轮廓不同，跳过。
            if (static_cast<double>(area) >= 0.75 * static_cast<double>(cw * ch)) {
                const int upper_h = ch / 5;
                if (upper_h > 0) {
                    int upper_hits = 0;
                    const int upper_total = upper_h * cw;
                    for (int uy = min_y; uy < min_y + upper_h; ++uy) {
                        for (int ux = min_x; ux <= max_x; ++ux) {
                            if (labels[static_cast<std::size_t>(uy * w + ux)] == next_label) {
                                ++upper_hits;
                            }
                        }
                    }
                    if (static_cast<double>(upper_hits) >= 0.90 * static_cast<double>(upper_total)) {
                        continue;
                    }
                }
            }
            return true;
        }
    }
    return false;
}

std::optional<std::string_view> blocking_popup_cue(const ImageView& frame_bgr,
                                                   const CoordMapper& mapper) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return std::nullopt;
    }
    try {
        if (detect_friend_summary_popup(frame_bgr, mapper).has_value()) {
            return std::string_view("友邻摘要");
        }
        if (has_friendship_completion_cue(frame_bgr, mapper)) {
            return std::string_view("好友完成星标");
        }
        if (detect_incoming_call_popup(frame_bgr, mapper).has_value()) {
            return std::string_view("友邻来电");
        }
    } catch (...) {
        return std::nullopt;
    }
    return std::nullopt;
}

bool has_blocking_popup_cue(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept {
    return blocking_popup_cue(frame_bgr, mapper).has_value();
}

} // namespace petit
