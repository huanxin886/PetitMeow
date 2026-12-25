#include "petit/food_vision.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "petit/common/text/ascii_str.hpp"
#include "petit/common/vision/connected_components.hpp"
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

std::optional<VisitRequestHit> detect_visit_request(const ImageView& frame_bgr) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return std::nullopt;
    }
    const int width = frame_bgr.width();
    const int height = frame_bgr.height();
    if (height < 120 || width < 160) {
        return std::nullopt;
    }
    try {
        const int x0 = static_cast<int>(static_cast<double>(width) * 0.58);
        const int y0 = static_cast<int>(static_cast<double>(height) * 0.08);
        const int y1 = std::min(height, static_cast<int>(static_cast<double>(height) * 0.45));
        const int rw = width - x0;
        const int rh = y1 - y0;
        if (rw < 8 || rh < 8) {
            return std::nullopt;
        }

        const int sc = frame_bgr.channels();
        Image gold_mask(rw, rh, 1, 0);
        Image grey_mask(rw, rh, 1, 0);
        for (int dy = 0; dy < rh; ++dy) {
            const std::uint8_t* src = frame_bgr.row(y0 + dy);
            std::uint8_t* g_row = gold_mask.row(dy);
            std::uint8_t* x_row = grey_mask.row(dy);
            for (int dx = 0; dx < rw; ++dx) {
                const std::uint8_t* p = src + (x0 + dx) * sc;
                std::uint8_t hh = 0;
                std::uint8_t ss = 0;
                std::uint8_t vv = 0;
                bgr_to_hsv_pixel(p[0], p[1], p[2], hh, ss, vv);
                if (hh >= 15u && hh <= 40u && ss >= 80u && vv >= 150u) {
                    g_row[dx] = 255u;
                }
                if (ss <= 48u && vv >= 110u && vv <= 225u) {
                    x_row[dx] = 255u;
                }
            }
        }

        struct DiskCand {
            int cx = 0;
            int cy = 0;
            int w = 0;
            int h = 0;
            int area = 0;
        };
        const double fw = static_cast<double>(width);
        const double fh = static_cast<double>(height);
        const double frame_area = fw * fh;

        auto collect_disks = [&](const Image& mask) -> std::vector<DiskCand> {
            const common::GrayView gv{mask.data(), mask.width(), mask.height(), mask.width()};
            const auto comps = common::find_connected_components(gv, common::Connectivity::Eight);
            std::vector<DiskCand> disks;
            for (const auto& c : comps) {
                if (static_cast<double>(c.h) < 0.045 * fh || static_cast<double>(c.h) > 0.13 * fh) {
                    continue;
                }
                if (static_cast<double>(c.w) < 0.55 * static_cast<double>(c.h) ||
                    static_cast<double>(c.w) > 1.5 * static_cast<double>(c.h)) {
                    continue;
                }
                if (static_cast<double>(c.area) < 0.0006 * frame_area ||
                    static_cast<double>(c.area) > 0.015 * frame_area) {
                    continue;
                }
                const double fill =
                    static_cast<double>(c.area) / static_cast<double>(std::max(1, c.w * c.h));
                if (fill < 0.45 || fill > 0.96) {
                    continue;
                }
                DiskCand d{};
                d.cx = static_cast<int>(std::lround(c.cx)) + x0;
                d.cy = static_cast<int>(std::lround(c.cy)) + y0;
                d.w = c.w;
                d.h = c.h;
                d.area = c.area;
                disks.push_back(d);
            }
            return disks;
        };

        const auto gold_disks = collect_disks(gold_mask);
        if (gold_disks.empty()) {
            return std::nullopt;
        }
        const auto grey_disks = collect_disks(grey_mask);
        if (grey_disks.empty()) {
            return std::nullopt;
        }

        auto has_cream_backdrop = [&](const DiskCand& grey, const DiskCand& gold,
                                      double diameter, double gap) -> bool {
            const double cy = 0.5 * static_cast<double>(grey.cy + gold.cy);
            const int bx0 = std::max(0, static_cast<int>(std::floor(static_cast<double>(grey.cx) - 1.5 * gap)));
            const int bx1 = std::min(width, static_cast<int>(std::floor(static_cast<double>(gold.cx) + 0.5 * diameter)));
            const int by0 = std::max(0, static_cast<int>(std::floor(cy - 0.85 * diameter)));
            const int by1 = std::max(by0 + 1, static_cast<int>(std::floor(cy - 0.58 * diameter)));
            if (bx1 - bx0 < 4 || by1 - by0 < 2) {
                return false;
            }
            const int clamped_y1 = std::min(height, by1);
            if (clamped_y1 <= by0) {
                return false;
            }
            int hits = 0;
            const int total = (bx1 - bx0) * (clamped_y1 - by0);
            for (int y = by0; y < clamped_y1; ++y) {
                const std::uint8_t* row = frame_bgr.row(y);
                for (int x = bx0; x < bx1; ++x) {
                    const std::uint8_t* p = row + x * sc;
                    std::uint8_t hh = 0;
                    std::uint8_t ss = 0;
                    std::uint8_t vv = 0;
                    bgr_to_hsv_pixel(p[0], p[1], p[2], hh, ss, vv);
                    if (hh >= 20u && hh <= 42u && ss <= 65u && vv >= 190u) {
                        ++hits;
                    }
                }
            }
            return total > 0 && (static_cast<double>(hits) / static_cast<double>(total)) >= 0.75;
        };

        for (const auto& gold : gold_disks) {
            for (const auto& grey : grey_disks) {
                if (grey.cx >= gold.cx) {
                    continue;
                }
                const double diameter = static_cast<double>(std::max(gold.h, grey.h));
                const double gap = static_cast<double>(gold.cx - grey.cx);
                if (std::abs(gold.cy - grey.cy) > 0.18 * diameter) {
                    continue;
                }
                if (gap < 0.75 * diameter || gap > 1.85 * diameter) {
                    continue;
                }
                if (std::abs(gold.h - grey.h) > 0.25 * diameter) {
                    continue;
                }
                if (!has_cream_backdrop(grey, gold, diameter, gap)) {
                    continue;
                }
                const double disk_width = 0.5 * static_cast<double>(gold.w + grey.w);
                const double center_y = 0.5 * static_cast<double>(gold.cy + grey.cy);
                const int box_left =
                    static_cast<int>(std::lround(static_cast<double>(grey.cx) - 3.6 * disk_width));
                const int box_right = static_cast<int>(
                    std::lround(static_cast<double>(grey.cx) - static_cast<double>(grey.w) * 0.5 - 4.0));
                const int box_top = static_cast<int>(std::lround(center_y - 0.53 * diameter));
                const int box_height = static_cast<int>(std::lround(0.37 * diameter));
                if (box_right - box_left < 4 || box_height < 4) {
                    continue;
                }
                const int cap_left = std::clamp(
                    static_cast<int>(std::lround(static_cast<double>(grey.cx) - 3.6 * disk_width)),
                    0, width - 1);
                const int cap_top = std::clamp(
                    static_cast<int>(std::lround(center_y - 0.88 * diameter)),
                    0, height - 1);
                const int cap_bottom = std::clamp(
                    static_cast<int>(std::lround(center_y + 0.88 * diameter)),
                    cap_top + 1, height);

                VisitRequestHit hit{};
                hit.capsule_box = Rect{cap_left, cap_top, width - cap_left, cap_bottom - cap_top};
                hit.accept_point = Point{gold.cx, gold.cy};
                hit.decline_point = Point{grey.cx, grey.cy};
                hit.nickname_box = Rect{box_left, box_top, box_right - box_left, box_height};
                return hit;
            }
        }
    } catch (...) {
        return std::nullopt;
    }
    return std::nullopt;
}

std::string normalize_visit_nickname(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size();) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        // 剔除 ASCII 空白字符。
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f') {
            ++i;
            continue;
        }
        // 剔除 UTF-8 NBSP (U+00A0: C2 A0)。
        if (c == 0xC2u && i + 1 < raw.size() && static_cast<unsigned char>(raw[i + 1]) == 0xA0u) {
            i += 2;
            continue;
        }
        // 剔除 UTF-8 全角空格 (U+3000: E3 80 80)。
        if (c == 0xE3u && i + 2 < raw.size() &&
            static_cast<unsigned char>(raw[i + 1]) == 0x80u &&
            static_cast<unsigned char>(raw[i + 2]) == 0x80u) {
            i += 3;
            continue;
        }
        // 折算 UTF-8 全角 ASCII (U+FF01..U+FF5E -> U+0021..U+007E，对齐 NFKC)。
        if (c == 0xEFu && i + 2 < raw.size()) {
            const unsigned char b1 = static_cast<unsigned char>(raw[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(raw[i + 2]);
            int ascii = -1;
            if (b1 == 0xBCu && b2 >= 0x81u && b2 <= 0xBFu) {
                ascii = static_cast<int>(b2) - 0x60;  // 0x81 -> 0x21 ('!')
            } else if (b1 == 0xBDu && b2 >= 0x80u && b2 <= 0x9Eu) {
                ascii = static_cast<int>(b2) - 0x20;  // 0x80 -> 0x60 ('`')
            }
            if (ascii >= 0x21 && ascii <= 0x7E) {
                if (ascii >= 'A' && ascii <= 'Z') {
                    ascii = ascii - 'A' + 'a';
                }
                out.push_back(static_cast<char>(ascii));
                i += 3;
                continue;
            }
        }
        if (c >= 'A' && c <= 'Z') {
            out.push_back(static_cast<char>(c - 'A' + 'a'));
            ++i;
            continue;
        }
        out.push_back(static_cast<char>(c));
        ++i;
    }
    return out;
}

std::vector<std::string> parse_visit_whitelist(std::string_view raw) {
    std::vector<std::string> out;
    std::unordered_set<std::string> seen;
    std::size_t token_start = 0;

    auto flush = [&](std::size_t end_pos) {
        if (end_pos <= token_start) {
            return;
        }
        std::string cleaned = normalize_visit_nickname(raw.substr(token_start, end_pos - token_start));
        if (!cleaned.empty() && seen.insert(cleaned).second) {
            out.push_back(std::move(cleaned));
        }
    };

    for (std::size_t i = 0; i < raw.size();) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c == ';') {
            flush(i);
            ++i;
            token_start = i;
            continue;
        }
        // UTF-8 全角分号「；」(U+FF1B: EF BC 9B)。
        if (c == 0xEFu && i + 2 < raw.size() &&
            static_cast<unsigned char>(raw[i + 1]) == 0xBCu &&
            static_cast<unsigned char>(raw[i + 2]) == 0x9Bu) {
            flush(i);
            i += 3;
            token_start = i;
            continue;
        }
        ++i;
    }
    flush(raw.size());
    return out;
}

bool has_visit_whitelist(std::string_view raw) {
    return !parse_visit_whitelist(raw).empty();
}

bool match_visit_whitelist(std::string_view nickname, std::string_view whitelist) {
    const std::string normalized = normalize_visit_nickname(nickname);
    if (normalized.empty()) {
        return false;
    }
    const auto tokens = parse_visit_whitelist(whitelist);
    return std::find(tokens.begin(), tokens.end(), normalized) != tokens.end();
}

} // namespace petit
