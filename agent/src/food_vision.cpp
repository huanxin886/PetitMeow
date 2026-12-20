#include "petit/food_vision.hpp"
#include "petit/intl_lexicon.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

#include "petit/png_loader.hpp"
#include "petit/zh_text.hpp"

namespace petit {

namespace {

std::string join_trimmed(const std::vector<std::string>& texts) {
    std::string out;
    for (const auto& t : texts) {
        std::size_t a = 0;
        std::size_t b = t.size();
        while (a < b && (t[a] == ' ' || t[a] == '\t' || t[a] == '\r' || t[a] == '\n')) ++a;
        while (b > a && (t[b - 1] == ' ' || t[b - 1] == '\t' || t[b - 1] == '\r' || t[b - 1] == '\n')) --b;
        if (b > a) {
            out.append(t.data() + a, b - a);
        }
    }
    return out;
}

} // namespace

const std::vector<std::string_view>& no_stamina_keywords() {
    static const std::vector<std::string_view> kList = {
        "没有力气", "无法使用工具", "食用食物", "体力不足", "饱食度不足",
    };
    return kList;
}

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

const std::vector<std::string_view>& bag_full_keywords() {
    static const std::vector<std::string_view> kList = {
        "背包已满", "背包空间不足", "背包满了", "鱼竿损坏", "工具耐久", "鱼饵不足", "没有鱼饵",
    };
    return kList;
}

const std::vector<std::string_view>& reject_cast_keywords() {
    // #265: 移除过宽/过时误判词："太远"（易误伤无关距离提示）、"不可钓鱼"/"不能钓鱼"（旧版冗余词）。
    static const std::vector<std::string_view> kList = {
        "离水面近一点", "无法钓鱼",
    };
    return kList;
}

const std::vector<std::string_view>& line_snap_keywords() {
    static const std::vector<std::string_view> kList = {
        "鱼线断了", "鱼线崩断", "断线", "鱼跑了", "逃走了", "脱钩",
        "线断了", "拉断", "鱼儿跑了", "跑掉了", "溜走了", "挣脱",
        "钓鱼失败", "没钓到", "太可惜",
    };
    return kList;
}

const std::vector<std::string_view>& overeat_confirm_keywords() {
    // 过食/重复食用确认关键词。
    static const std::vector<std::string_view> kList = {
        "还不是很饿", "不是很饿", "需要吃饭吗", "无法恢复", "无法完全恢复",
        "不会恢复", "溢出", "继续食用", "确定食用", "是否食用",
        "确认食用", "饱食度已满", "体力已满", "力气已满",
        "重复食用", "重复吃", "仍然食用", "仍要食用", "继续吃", "已有效果", "是否重复",
    };
    return kList;
}

const std::vector<std::string_view>& overeat_continue_keywords() {
    static const std::vector<std::string_view> kList = {
        "继续食用", "确定食用", "确认食用",
    };
    return kList;
}

const std::vector<std::string_view>& overeat_cancel_keywords() {
    static const std::vector<std::string_view> kList = {
        "取消", "cancel",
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

const std::vector<std::string_view>& blocking_overlay_prompt_keywords() {
    // 注意："点击空白处关闭" 必须经过 dismiss_blocking_overlay_if_safe 的唯一候选护栏（#321），
    // 严禁放入此表以免 task_start_game 命中第一条直接点击绕过多候选拦截。
    static const std::vector<std::string_view> kList = {
        "点击任意处领取奖励", "点击任意位置领取奖励", "点击空白处领取奖励", "点击屏幕领取奖励",
        "点击任意处领取", "点击任意位置领取", "点击任意区域领取",
        "点击空白处领取", "点击屏幕领取", "点击领取奖励", "领取今日奖励",
        "点击屏幕继续", "点击空白处继续", "点击任意位置继续", "点击任意处继续",
        "点击任意区域继续", "点击继续",
    };
    return kList;
}

const std::vector<std::string_view>& blocking_overlay_title_keywords() {
    // 严禁放入裸 "种星月卡"/"季卡"，避免推广或续费弹窗在无领取提示词时触发误点。
    static const std::vector<std::string_view> kList = {
        "种星月卡每日福利", "月卡每日福利", "每日月卡福利",
        "季卡每日赠礼", "季卡每日福利", "每日季卡赠礼", "每日季卡福利",
        "每日福利领取", "每日福利", "获得物品", "恭喜获得",
        "每日星光播报", "星光播报", "嗒啦",
    };
    return kList;
}

const std::vector<std::string_view>& blocking_overlay_forbid_keywords() {
    static const std::vector<std::string_view> kList = {
        "购买", "续费", "充值", "消耗", "前往", "退出游戏", "确定退出",
        "¥", "￥", "开通", "订阅", "商城",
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

const std::vector<std::string_view>& blocking_exit_forbid_keywords() {
    static const std::vector<std::string_view> kList = {
        "退出游戏", "确定退出",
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

const std::vector<std::string_view>& friend_summary_keywords() {
    static const std::vector<std::string_view> kList = {
        "好友互动总结", "难忘的互动记录", "更多卫星待解锁",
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
        joined += t;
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

namespace {

// 仅豁免月卡/季卡低天数提示行：(有效期|当前)?剩余<数字>天可?(前往)?续费。
bool is_daily_card_low_days_renewal_line(std::string_view raw) {
    std::string s;
    s.reserve(raw.size());
    for (unsigned char c : raw) {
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
    const bool is_daily_card = is_daily_card_overlay_texts(texts);
    std::vector<std::string> checked;
    checked.reserve(texts.size());
    for (const auto& t : texts) {
        if (is_daily_card && is_daily_card_low_days_renewal_line(t)) {
            continue;
        }
        checked.push_back(t);
    }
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
        std::string compact_zh;
        std::string trimmed_lower;
        for (unsigned char c : t) {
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

bool contains_any_keyword(const std::vector<std::string>& texts,
                          const std::vector<std::string_view>& keywords) {
    const std::string joined = normalize_zh_ocr(join_trimmed(texts));
    if (joined.empty()) {
        return false;
    }
    for (std::string_view kw : keywords) {
        if (joined.find(kw) != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool is_no_stamina_texts(const std::vector<std::string>& texts) {
    return contains_any_keyword(texts, no_stamina_keywords());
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

bool is_bag_full_texts(const std::vector<std::string>& texts) {
    return contains_any_keyword(texts, bag_full_keywords());
}

bool is_reject_cast_texts(const std::vector<std::string>& texts) {
    return contains_any_keyword(texts, reject_cast_keywords());
}

bool is_line_snap_texts(const std::vector<std::string>& texts) {
    return contains_any_keyword(texts, line_snap_keywords());
}

bool is_overeat_confirm_texts(const std::vector<std::string>& texts) {
    return contains_any_keyword(texts, overeat_confirm_keywords());
}

bool is_overeat_continue_texts(const std::vector<std::string>& texts) {
    return contains_any_keyword(texts, overeat_continue_keywords());
}

bool is_overeat_cancel_text(std::string_view text) {
    for (std::string_view kw : overeat_cancel_keywords()) {
        if (text.find(kw) != std::string_view::npos) {
            return true;
        }
    }
    return false;
}

bool is_miracle_food_confirm_texts(const std::vector<std::string>& texts) {
    return contains_any_keyword(texts, miracle_food_confirm_keywords());
}

bool is_miracle_confirm_button_text(std::string_view text) {
    for (std::string_view kw : miracle_confirm_button_labels()) {
        if (text.find(kw) != std::string_view::npos) {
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
    std::vector<uint8_t> yellow(static_cast<std::size_t>(w * h), 0);
    std::vector<int> bg_v;
    bg_v.reserve(static_cast<std::size_t>(w * h));

    for (int dy = 0; dy < h; ++dy) {
        const std::uint8_t* row = frame_bgr.row(r.y + dy);
        for (int dx = 0; dx < w; ++dx) {
            const std::uint8_t* p = row + (r.x + dx) * sc;
            const int b = p[0], g = p[1], rv = p[2];
            const int mx = std::max({b, g, rv});
            const int mn = std::min({b, g, rv});
            const int diff = mx - mn;
            const int sat = (mx > 0) ? ((diff * 255) / mx) : 0;
            int hue = 0;
            if (diff > 0) {
                double hd = 0.0;
                if (mx == rv) hd = 60.0 * (static_cast<double>(g - b) / static_cast<double>(diff));
                else if (mx == g) hd = 120.0 + 60.0 * (static_cast<double>(b - rv) / static_cast<double>(diff));
                else hd = 240.0 + 60.0 * (static_cast<double>(rv - g) / static_cast<double>(diff));
                if (hd < 0.0) hd += 360.0;
                hue = static_cast<int>(std::lround(hd * 0.5));
            }
            if (hue >= 12 && hue <= 42 && sat >= 90 && mx >= 140) {
                yellow[static_cast<std::size_t>(dy * w + dx)] = 1;
            } else {
                bg_v.push_back(mx);
            }
        }
    }
    if (bg_v.empty()) {
        return false;
    }
    std::nth_element(bg_v.begin(), bg_v.begin() + static_cast<std::ptrdiff_t>(bg_v.size() / 2u), bg_v.end());
    if (static_cast<double>(bg_v[bg_v.size() / 2u]) > 135.0) {
        return false;
    }

    // 4 邻域连通域标记
    std::vector<int> labels(static_cast<std::size_t>(w * h), 0);
    std::vector<int> q;
    q.reserve(1024);
    int next_label = 0;
    const double area_scale = s * s;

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
            // PR #1025：贴靠 ROI 左右边缘且同时接触上下边缘或宽度不超过 ROI 一半的金色块多为被裁切的鱼塘岸壁/岩石，跳过。
            const bool touches_side = (min_x == 0 || max_x == w - 1);
            if (touches_side && (min_y == 0 || max_y == h - 1 || cw <= w / 2)) {
                continue;
            }
            const double w_720 = static_cast<double>(cw) / s;
            const double h_720 = static_cast<double>(ch) / s;
            const double a_720 = static_cast<double>(area) / area_scale;
            if (w_720 < 72.0 || w_720 > 170.0 || h_720 < 40.0 || h_720 > 106.0 ||
                a_720 < 1800.0 || a_720 > 9000.0) {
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

bool FoodBagBackoff::record_opening() noexcept {
    ++openings_;
    recovered_streak_ = 0;
    if (openings_ >= limit_ && !tripped_reported_) {
        tripped_reported_ = true;
        return true;
    }
    return false;
}

bool FoodBagBackoff::observe_recovery(bool recovered) noexcept {
    if (!recovered) {
        recovered_streak_ = 0;
        return false;
    }
    if (openings_ <= 0) {
        recovered_streak_ = 0;
        return false;
    }
    ++recovered_streak_;
    if (recovered_streak_ >= kResetRecoveredPolls) {
        reset();
        return true;
    }
    return false;
}

void FoodBagBackoff::reset() noexcept {
    openings_ = 0;
    recovered_streak_ = 0;
    tripped_reported_ = false;
}

void FoodBagGuard::begin_close_sequence() noexcept {
    // 仅重置单次关窗序列的尝试配额与节流时钟，保留 opening_credited_ 确保单轮最多计 1 次误开。
    close_attempts_ = 0;
    next_retry_at_s_ = -1e9;
}

bool FoodBagGuard::should_attempt_close(bool bag_visible, double now_s) noexcept {
    if (!bag_visible) {
        return false;
    }
    saw_bag_ = true;
    if (close_attempts_ >= kMaxCloseAttempts || now_s < next_retry_at_s_) {
        return false;
    }
    ++close_attempts_;
    next_retry_at_s_ = now_s + kCloseRetryGapS;
    return true;
}

bool FoodBagGuard::consume_opening_credit() noexcept {
    if (opening_credited_) {
        return false;
    }
    opening_credited_ = true;
    return true;
}

void FoodBagGuard::reset() noexcept {
    close_attempts_ = 0;
    next_retry_at_s_ = -1e9;
    saw_bag_ = false;
    opening_credited_ = false;
}

Result<bool> FoodVision::load_from_resolver(const ResourceResolver& resolver) {
    // 严禁加载 exploration/food_z_key.png（含 PC [Z] 键帽，移动端不存在）。
    bool loaded_any = false;
    if (const auto p = resolver.resolve_image("exploration/food_zero_mask.png"); p.has_value()) {
        auto img = load_png_file(*p);
        if (!img.ok()) {
            return Result<bool>::failure("加载 food_zero_mask.png 失败: " + img.error);
        }
        set_zero_mask_template(img.value);
        zero_tpl_scale_ = resolver.resolve_image_scale_factor("exploration/food_zero_mask.png");
        loaded_any = true;
    }
    if (const auto p = resolver.resolve_image("exploration/food_empty.png"); p.has_value()) {
        auto img = load_png_file(*p);
        if (!img.ok()) {
            return Result<bool>::failure("加载 food_empty.png 失败: " + img.error);
        }
        set_empty_slot_template(img.value);
        empty_tpl_scale_ = resolver.resolve_image_scale_factor("exploration/food_empty.png");
        loaded_any = true;
    }
    if (const auto p = resolver.resolve_image("exploration/food_no_stamina.png"); p.has_value()) {
        auto img = load_png_file(*p);
        if (!img.ok()) {
            return Result<bool>::failure("加载 food_no_stamina.png 失败: " + img.error);
        }
        set_no_stamina_template(img.value);
        no_stamina_tpl_scale_ = resolver.resolve_image_scale_factor("exploration/food_no_stamina.png");
        loaded_any = true;
    }
    if (const auto p = resolver.resolve_image("exploration/food_bag_tab.png"); p.has_value()) {
        auto img = load_png_file(*p);
        if (!img.ok()) {
            return Result<bool>::failure("加载 food_bag_tab.png 失败: " + img.error);
        }
        set_food_bag_tab_template(img.value);
        bag_tab_tpl_scale_ = resolver.resolve_image_scale_factor("exploration/food_bag_tab.png");
        loaded_any = true;
    }
    if (const auto p = resolver.resolve_image("exploration/food_bag_slot.png"); p.has_value()) {
        auto img = load_png_file(*p);
        if (!img.ok()) {
            return Result<bool>::failure("加载 food_bag_slot.png 失败: " + img.error);
        }
        set_food_bag_slot_template(img.value);
        bag_slot_tpl_scale_ = resolver.resolve_image_scale_factor("exploration/food_bag_slot.png");
        loaded_any = true;
    }
    if (const auto p = resolver.resolve_image("exploration/food_bag_remove.png"); p.has_value()) {
        auto img = load_png_file(*p);
        if (!img.ok()) {
            return Result<bool>::failure("加载 food_bag_remove.png 失败: " + img.error);
        }
        set_food_bag_remove_template(img.value);
        bag_remove_tpl_scale_ = resolver.resolve_image_scale_factor("exploration/food_bag_remove.png");
        loaded_any = true;
    }
    if (const auto p = resolver.resolve_image("exploration/food_portable_entry.png"); p.has_value()) {
        auto img = load_png_file(*p);
        if (!img.ok()) {
            return Result<bool>::failure("加载 food_portable_entry.png 失败: " + img.error);
        }
        set_food_portable_entry_template(img.value);
        portable_entry_tpl_scale_ = resolver.resolve_image_scale_factor("exploration/food_portable_entry.png");
        loaded_any = true;
    }
    return Result<bool>::success(loaded_any);
}

void FoodVision::set_zero_mask_template(const Image& gray_mask) {
    zero_mask_ = to_gray8(gray_mask.view());
    zero_tpl_scale_ = 1.0;
}

void FoodVision::set_empty_slot_template(const Image& image) {
    empty_gray_ = to_gray8(image.view());
    empty_tpl_scale_ = 1.0;
}

void FoodVision::set_no_stamina_template(const Image& image) {
    no_stamina_gray_ = to_gray8(image.view());
    no_stamina_tpl_scale_ = 1.0;
}

void FoodVision::set_food_bag_tab_template(const Image& image) {
    bag_tab_gray_ = to_gray8(image.view());
    bag_tab_tpl_scale_ = 1.0;
}

void FoodVision::set_food_bag_slot_template(const Image& image) {
    bag_slot_gray_ = to_gray8(image.view());
    bag_slot_tpl_scale_ = 1.0;
}

void FoodVision::set_food_bag_remove_template(const Image& image) {
    bag_remove_gray_ = to_gray8(image.view());
    bag_remove_tpl_scale_ = 1.0;
}

void FoodVision::set_food_portable_entry_template(const Image& image) {
    portable_entry_gray_ = to_gray8(image.view());
    portable_entry_tpl_scale_ = 1.0;
}

Image FoodVision::scaled_template(const Image& base_gray, double ui_scale) {
    if (base_gray.empty()) {
        return {};
    }
    if (std::abs(ui_scale - 1.0) < 1e-3) {
        return base_gray;
    }
    const int tw = std::max(4, static_cast<int>(std::lround(base_gray.width() * ui_scale)));
    const int th = std::max(4, static_cast<int>(std::lround(base_gray.height() * ui_scale)));
    return resize(base_gray.view(), tw, th, ui_scale < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
}

double FoodVision::match_hunger_zero(const ImageView& frame,
                                     const CoordMapper& mapper,
                                     bool* out_geometry_ok,
                                     bool pre_eat) const {
    if (out_geometry_ok != nullptr) {
        *out_geometry_ok = false;
    }
    if (frame.empty() || frame.channels() < 3) {
        return 0.0;
    }
    const Rect roi = mapper.bottom_anchored_roi("hunger_zero", 0).clamped(frame.width(), frame.height());
    if (roi.empty()) {
        return 0.0;
    }
    const double s = std::max(0.25, mapper.scale());
    const ImageView crop = frame.subview(roi);
    const int w = crop.width();
    const int h = crop.height();
    const int sc = crop.channels();

    // 1280x720 下移动端实测单个橙色空心 "0" 约 137..153 像素（桌面端约 85 像素），范围放宽至 45..190。
    const int min_px = std::max(12, static_cast<int>(std::lround(45.0 * s * s)));
    const int max_px = std::max(min_px + 1, static_cast<int>(std::lround(190.0 * s * s)));
    const int min_bw = std::max(4, static_cast<int>(std::lround(7.0 * s)));
    const int max_bw = std::max(min_bw, static_cast<int>(std::lround(16.0 * s)));
    const int min_bh = std::max(6, static_cast<int>(std::lround(11.0 * s)));
    const int max_bh = std::max(min_bh, static_cast<int>(std::lround(21.0 * s)));

    auto eval_pass = [&](int max_hue, int min_sat, int min_val, int min_rg_diff, bool& geom_ok) -> double {
        geom_ok = false;
        Image mask(w, h, 1, 0);
        int px_count = 0;
        int min_x = w;
        int max_x = -1;
        int min_y = h;
        int max_y = -1;
        for (int y = 0; y < h; ++y) {
            const std::uint8_t* row = crop.row(y);
            std::uint8_t* mrow = mask.row(y);
            for (int x = 0; x < w; ++x) {
                const std::uint8_t* p = row + x * sc;
                const int g = static_cast<int>(p[1]);
                const int r = static_cast<int>(p[2]);
                if (min_rg_diff > 0 && (r - g) < min_rg_diff) {
                    continue;
                }
                std::uint8_t hv = 0, sv = 0, vv = 0;
                bgr_to_hsv_pixel(p[0], p[1], p[2], hv, sv, vv);
                if (hv >= 4 && hv <= max_hue && sv >= min_sat && vv >= min_val) {
                    mrow[x] = 255;
                    ++px_count;
                    min_x = std::min(min_x, x);
                    max_x = std::max(max_x, x);
                    min_y = std::min(min_y, y);
                    max_y = std::max(max_y, y);
                }
            }
        }
        if (px_count < min_px || px_count > max_px || max_x < min_x || max_y < min_y) {
            return 0.0;
        }
        const int bw = max_x - min_x + 1;
        const int bh = max_y - min_y + 1;
        // 拒绝两位数（如 "10" / "20" 宽 >= 18px）或扁长噪点。
        if (bw < min_bw || bw > max_bw || bh < min_bh || bh > max_bh) {
            return 0.0;
        }
        // 校验 "0" 中心空心，拒绝实心橙色色块或非零数字。
        const int cx0 = min_x + std::max(1, bw / 3);
        const int cx1 = max_x - std::max(1, bw / 3) + 1;
        const int cy0 = min_y + std::max(2, bh / 3);
        const int cy1 = max_y - std::max(2, bh / 3) + 1;
        if (cx1 > cx0 && cy1 > cy0) {
            const int inner_area = (cx1 - cx0) * (cy1 - cy0);
            const int inner_orange = count_nonzero(mask.view(), {cx0, cy0, cx1 - cx0, cy1 - cy0});
            if (static_cast<double>(inner_orange) / static_cast<double>(inner_area) > 0.35) {
                return 0.0;
            }
        }
        geom_ok = true;
        if (zero_mask_.empty()) {
            // 未提供模板文件时，仅凭橙色空心几何通过给出 0.85 兜底分（高于 0.76）。
            return 0.85;
        }
        const Image tpl = scaled_template(zero_mask_, s * zero_tpl_scale_);
        if (mask.width() < tpl.width() || mask.height() < tpl.height()) {
            return 0.0;
        }
        const MatchResult res = match_template_best(mask.view(), tpl.view(), MatchMethod::CCoeffNormed);
        return (res.valid && std::isfinite(res.score) && res.score <= 1.01) ? std::max(0.0, res.score) : 0.0;
    };

    bool best_geom_ok = false;
    double best_score = eval_pass(/*max_hue=*/22, /*min_sat=*/135, /*min_val=*/135, /*min_rg_diff=*/0, best_geom_ok);
    // PR #1025：已确认归零后的进食前复核（pre_eat=true）在默认阈值未命中时，
    // 依次以 R-G >= 58 / 50 的暗色阴影橙核阈值复核，避免鱼塘暗水面下发暗的 "0" 被误判为已恢复。
    if (pre_eat && best_score < kZeroMaskCcThreshold) {
        struct DimPass { int min_sat; int min_val; int min_rg; };
        constexpr DimPass kDimPasses[] = {
            {105, 105, 58},
            {90, 90, 50},
        };
        for (const auto& dp : kDimPasses) {
            bool gok = false;
            const double sc_val = eval_pass(/*max_hue=*/24, dp.min_sat, dp.min_val, dp.min_rg, gok);
            if (sc_val > best_score) {
                best_score = sc_val;
                best_geom_ok = gok;
            }
            if (best_score >= kZeroMaskCcThreshold) {
                break;
            }
        }
    }
    if (out_geometry_ok != nullptr) {
        *out_geometry_ok = best_geom_ok;
    }
    return best_score;
}

double FoodVision::match_low_stamina_toast(const ImageView& frame, const CoordMapper& mapper) const {
    if (no_stamina_gray_.empty() || frame.empty() || frame.channels() < 3) {
        return 0.0;
    }
    const Rect strip_roi = mapper.roi("low_stamina_strip").clamped(frame.width(), frame.height());
    if (strip_roi.empty()) {
        return 0.0;
    }
    const ImageView strip = frame.subview(strip_roi);
    const int sc = strip.channels();
    int dark_cnt = 0;
    const int total = strip.width() * strip.height();
    for (int y = 0; y < strip.height(); ++y) {
        const std::uint8_t* row = strip.row(y);
        for (int x = 0; x < strip.width(); ++x) {
            const int b = row[x * sc + 0];
            const int g = row[x * sc + 1];
            const int r = row[x * sc + 2];
            if (b < 118 && g < 118 && r < 122 && std::abs(r - b) < 35) {
                ++dark_cnt;
            }
        }
    }
    if (total == 0 || static_cast<double>(dark_cnt) / static_cast<double>(total) < 0.45) {
        return 0.0;
    }

    const Rect toast_roi = mapper.roi("low_stamina_toast").clamped(frame.width(), frame.height());
    if (toast_roi.empty()) {
        return 0.0;
    }
    const double s = std::max(0.25, mapper.scale());
    const Image crop_gray = to_gray8(frame.subview(toast_roi));
    const Image tpl = scaled_template(no_stamina_gray_, s * no_stamina_tpl_scale_);
    if (crop_gray.width() < tpl.width() || crop_gray.height() < tpl.height()) {
        return 0.0;
    }

    const MatchResult res = match_template_best(crop_gray.view(), tpl.view(), MatchMethod::CCoeffNormed);
    if (!res.valid || !std::isfinite(res.score) || res.score < kLowStaminaToastCcThreshold) {
        return res.valid ? std::max(0.0, res.score) : 0.0;
    }

    const ImageView patch = crop_gray.subview({res.location.x, res.location.y, tpl.width(), tpl.height()});
    const int margin_rows = std::min(std::max(1, static_cast<int>(std::lround(3.0 * s))), patch.height());
    std::vector<double> margin_vals;
    std::vector<double> all_vals;
    all_vals.reserve(static_cast<std::size_t>(patch.width() * patch.height()));
    for (int y = 0; y < patch.height(); ++y) {
        const std::uint8_t* row = patch.row(y);
        const bool is_margin = (y < margin_rows) || (y >= patch.height() - margin_rows);
        for (int x = 0; x < patch.width(); ++x) {
            const double gv = static_cast<double>(row[x]);
            all_vals.push_back(gv);
            if (is_margin) {
                margin_vals.push_back(gv);
            }
        }
    }
    if (median(std::move(margin_vals)) > 115.0) {
        return 0.0;
    }
    if ((percentile(all_vals, 96.0) - percentile(all_vals, 15.0)) < 65.0) {
        return 0.0;
    }
    return res.score;
}

double FoodVision::match_empty_slot(const ImageView& frame, const CoordMapper& mapper) const {
    if (empty_gray_.empty() || frame.empty() || frame.channels() < 3) {
        return 0.0;
    }
    const Rect slot_roi = mapper.bottom_anchored_roi("food_slot", 0).clamped(frame.width(), frame.height());
    if (slot_roi.empty()) {
        return 0.0;
    }
    const double s = std::max(0.25, mapper.scale());
    const Image crop_gray = to_gray8(frame.subview(slot_roi));
    const Image tpl = scaled_template(empty_gray_, s * empty_tpl_scale_);
    if (crop_gray.width() < tpl.width() || crop_gray.height() < tpl.height()) {
        return 0.0;
    }
    const MatchResult res = match_template_best(crop_gray.view(), tpl.view(), MatchMethod::CCoeffNormed);
    return (res.valid && std::isfinite(res.score) && res.score <= 1.01) ? std::max(0.0, res.score) : 0.0;
}

FoodBagHit FoodVision::detect_food_bag_open(const ImageView& frame, const CoordMapper& mapper) const {
    FoodBagHit hit{};
    if (frame.empty() || frame.channels() < 3 || bag_tab_gray_.empty()) {
        return hit;
    }

    const int fw = frame.width();
    const int fh = frame.height();
    const double s = std::max(0.25, mapper.scale());
    hit.close_pt = mapper.point("close_button");
    hit.portable_entry_pt = mapper.map_point({Anchor::BottomLeft, 68.0, -74.0});

    auto match_in_roi = [&](const Image& base_tpl, double tpl_scale, const RoiSpec& spec,
                            Rect* out_match_rect = nullptr) -> double {
        if (base_tpl.empty()) {
            return 0.0;
        }
        const Rect roi = mapper.map_roi(spec).clamped(fw, fh);
        if (roi.empty()) {
            return 0.0;
        }
        const Image tpl = scaled_template(base_tpl, s * tpl_scale);
        if (tpl.empty() || roi.w < tpl.width() || roi.h < tpl.height()) {
            return 0.0;
        }
        const Image crop_gray = to_gray8(frame.subview(roi));
        const MatchResult res = match_template_best(crop_gray.view(), tpl.view(), MatchMethod::CCoeffNormed);
        if (!res.valid || !std::isfinite(res.score) || res.score > 1.01) {
            return 0.0;
        }
        if (out_match_rect != nullptr) {
            *out_match_rect = {roi.x + res.location.x, roi.y + res.location.y, tpl.width(), tpl.height()};
        }
        return std::max(0.0, res.score);
    };

    // 1. 右侧消耗品页签选中图标（1280x720 位于 [1186,166,56,56]）。
    static constexpr RoiSpec kBagTabRoi{Anchor::TopRight, -130.0, 140.0, 120.0, 130.0};
    static constexpr double kBagTabSoftThreshold = 0.62;
    hit.tab_score = match_in_roi(bag_tab_gray_, bag_tab_tpl_scale_, kBagTabRoi);
    if (hit.tab_score < kBagTabSoftThreshold) {
        return hit;
    }

    // 2. 便携餐食包左下 3 格餐食槽与橙色移除钮（严格区别于普通背包）。
    static constexpr RoiSpec kBagSlotRoi{Anchor::BottomLeft, 90.0, -200.0, 320.0, 150.0};
    static constexpr RoiSpec kBagRemoveRoi{Anchor::BottomLeft, 110.0, -205.0, 290.0, 135.0};
    hit.slot_score = match_in_roi(bag_slot_gray_, bag_slot_tpl_scale_, kBagSlotRoi);

    Rect remove_rect{};
    hit.remove_score = match_in_roi(bag_remove_gray_, bag_remove_tpl_scale_, kBagRemoveRoi, &remove_rect);
    if (hit.remove_score >= kFoodBagCcThreshold && !remove_rect.empty()) {
        const Rect clamped = remove_rect.clamped(fw, fh);
        if (!clamped.empty()) {
            const ImageView badge = frame.subview(clamped);
            const int sc = badge.channels();
            int orange_cnt = 0;
            const int total = badge.width() * badge.height();
            for (int y = 0; y < badge.height(); ++y) {
                const std::uint8_t* row = badge.row(y);
                for (int x = 0; x < badge.width(); ++x) {
                    const std::uint8_t* p = row + x * sc;
                    std::uint8_t hv = 0, sv = 0, vv = 0;
                    bgr_to_hsv_pixel(p[0], p[1], p[2], hv, sv, vv);
                    if (hv >= 3 && hv <= 26 && sv >= 115 && vv >= 160) {
                        ++orange_cnt;
                    }
                }
            }
            if (total > 0) {
                hit.remove_orange_ratio = static_cast<double>(orange_cnt) / static_cast<double>(total);
            }
        }
    }

    const bool tab_strong = (hit.tab_score >= kFoodBagCcThreshold);
    const bool slot_ok = (hit.slot_score >= kFoodBagCcThreshold);
    const bool remove_ok = (hit.remove_score >= kFoodBagCcThreshold &&
                            hit.remove_orange_ratio >= kFoodBagRemoveOrangeMinRatio);
    // 高温抽帧/缩放偶发拉低右侧页签得分时，若仍高于软阈值且左下橙色移除钮高置信命中，仍判为便携餐食包。
    if ((tab_strong && (slot_ok || remove_ok)) || remove_ok) {
        hit.kind = FoodBagKind::PortableFoodBag;
        return hit;
    }

    if (!tab_strong) {
        return hit;
    }

    // 3. 普通背包兜底识别：右侧消耗品页签 + 左下 (68,646)「便携餐食包」圆钮入口。
    static constexpr RoiSpec kPortableEntryRoi{Anchor::BottomLeft, 15.0, -130.0, 120.0, 115.0};
    hit.portable_entry_score = match_in_roi(portable_entry_gray_, portable_entry_tpl_scale_, kPortableEntryRoi);
    if (hit.portable_entry_score >= kFoodBagCcThreshold) {
        hit.kind = FoodBagKind::RegularBagWithPortableEntry;
    }
    return hit;
}

bool FoodVision::is_quick_food_slot_visible(const ImageView& frame, const CoordMapper& mapper) const {
    if (frame.empty() || frame.channels() < 3) {
        return false;
    }
    if (detect_food_bag_open(frame, mapper).is_any_bag_open()) {
        return false;
    }
    if (match_hunger_zero(frame, mapper) >= kZeroMaskCcThreshold) {
        return true;
    }
    if (!empty_gray_.empty() && match_empty_slot(frame, mapper) >= kEmptySlotGrayCcThreshold) {
        return true;
    }

    // 移动端实机标定（45 帧正负全覆盖）：快捷食物槽可见时为半透明暗圆形底盘（r≈34px），
    // 挥斧/精准种植/自动淡出隐藏期该位置露出 3D 场景，无暗盘轮廓。
    const Rect slot_roi = mapper.bottom_anchored_roi("food_slot", 0).clamped(frame.width(), frame.height());
    if (slot_roi.w < 16 || slot_roi.h < 16) {
        return false;
    }
    const double s = std::max(0.25, mapper.scale());
    const double cx = static_cast<double>(slot_roi.x) + static_cast<double>(slot_roi.w) * 0.5;
    const double cy = static_cast<double>(slot_roi.y) + static_cast<double>(slot_roi.h) * 0.5;
    const double r_disc = 34.0 * s;
    const double r_in_lo = 26.0 * s;
    const double r_in_hi = 34.0 * s;
    const double r_out_lo = 39.0 * s;
    const double r_out_hi = 46.0 * s;

    const int x0 = std::max(0, static_cast<int>(std::floor(cx - r_out_hi)));
    const int x1 = std::min(frame.width() - 1, static_cast<int>(std::ceil(cx + r_out_hi)));
    const int y0 = std::max(0, static_cast<int>(std::floor(cy - r_out_hi)));
    const int y1 = std::min(frame.height() - 1, static_cast<int>(std::ceil(cy + r_out_hi)));
    if (x1 <= x0 || y1 <= y0) {
        return false;
    }

    constexpr int kSectors = 16;
    constexpr double kPi = 3.14159265358979323846;
    double in_luma_sum[kSectors]{};
    double out_luma_sum[kSectors]{};
    double in_bgr_sum[kSectors][3]{};
    double out_bgr_sum[kSectors][3]{};
    int in_cnt[kSectors]{};
    int out_cnt[kSectors]{};
    int disc_total = 0;
    int disc_dark = 0;
    double ring_in_total = 0.0;
    double ring_out_total = 0.0;
    int ring_in_n = 0;
    int ring_out_n = 0;

    const int sc = frame.channels();
    for (int y = y0; y <= y1; ++y) {
        const double dy = static_cast<double>(y) - cy;
        const std::uint8_t* row = frame.row(y);
        for (int x = x0; x <= x1; ++x) {
            const double dx = static_cast<double>(x) - cx;
            const double d = std::hypot(dx, dy);
            if (d > r_out_hi) {
                continue;
            }
            const std::uint8_t* p = row + x * sc;
            const double luma = 0.114 * static_cast<double>(p[0]) +
                                0.587 * static_cast<double>(p[1]) +
                                0.299 * static_cast<double>(p[2]);
            if (d <= r_disc) {
                ++disc_total;
                if (luma < 115.0) {
                    ++disc_dark;
                }
            }
            const bool is_in = (d >= r_in_lo && d <= r_in_hi);
            const bool is_out = (d >= r_out_lo && d <= r_out_hi);
            if (!is_in && !is_out) {
                continue;
            }
            const double ang = std::atan2(dy, dx); // [-pi, pi]
            int sec = static_cast<int>(std::floor((ang + kPi) / (2.0 * kPi) * kSectors));
            sec = std::clamp(sec, 0, kSectors - 1);
            if (is_in) {
                in_luma_sum[sec] += luma;
                in_bgr_sum[sec][0] += static_cast<double>(p[0]);
                in_bgr_sum[sec][1] += static_cast<double>(p[1]);
                in_bgr_sum[sec][2] += static_cast<double>(p[2]);
                ++in_cnt[sec];
                ring_in_total += luma;
                ++ring_in_n;
            } else {
                out_luma_sum[sec] += luma;
                out_bgr_sum[sec][0] += static_cast<double>(p[0]);
                out_bgr_sum[sec][1] += static_cast<double>(p[1]);
                out_bgr_sum[sec][2] += static_cast<double>(p[2]);
                ++out_cnt[sec];
                ring_out_total += luma;
                ++ring_out_n;
            }
        }
    }
    if (disc_total <= 0 || ring_in_n <= 0 || ring_out_n <= 0) {
        return false;
    }

    int darker_sec = 0;
    int color_diff_sec = 0;
    for (int k = 0; k < kSectors; ++k) {
        if (in_cnt[k] <= 0 || out_cnt[k] <= 0) {
            continue;
        }
        const double inv_i = 1.0 / static_cast<double>(in_cnt[k]);
        const double inv_o = 1.0 / static_cast<double>(out_cnt[k]);
        const double li = in_luma_sum[k] * inv_i;
        const double lo = out_luma_sum[k] * inv_o;
        if ((lo - li) >= 6.0) {
            ++darker_sec;
        }
        const double db = std::abs(in_bgr_sum[k][0] * inv_i - out_bgr_sum[k][0] * inv_o);
        const double dg = std::abs(in_bgr_sum[k][1] * inv_i - out_bgr_sum[k][1] * inv_o);
        const double dr = std::abs(in_bgr_sum[k][2] * inv_i - out_bgr_sum[k][2] * inv_o);
        if (std::max({db, dg, dr}) >= 35.0) {
            ++color_diff_sec;
        }
    }

    const double dark_in_ratio = static_cast<double>(disc_dark) / static_cast<double>(disc_total);
    const double ring_in_mean = ring_in_total / static_cast<double>(ring_in_n);
    const double ring_out_mean = ring_out_total / static_cast<double>(ring_out_n);
    const double ring_diff = ring_out_mean - ring_in_mean;
    // 1. 常规场景深色底盘；
    // 2. 晴天亮海面/亮沙滩半透明底盘叠加亮食物图标时，中心像素偏亮会拉低 dark_in_ratio，
    //    改以 >=10/16 扇区一致的同心环外亮内暗阶跃兜底，均匀背景与单向渐变均无法满足；
    // 3. 高对比彩色食物图标（全周色差 >=12 扇区，或 >=8 扇区色差且伴随暗环轮廓）。
    const bool dark_disc_visible = (darker_sec >= 8 && ring_diff >= 10.0 && dark_in_ratio >= 0.65);
    const bool sunlit_disc_visible =
        (darker_sec >= 10 && ring_diff >= 12.0 && (dark_in_ratio >= 0.25 || ring_in_mean <= 165.0));
    const bool bright_icon_visible =
        (color_diff_sec >= 12) || (color_diff_sec >= 8 && (darker_sec >= 6 || ring_diff >= 8.0));
    return dark_disc_visible || sunlit_disc_visible || bright_icon_visible;
}

FoodStatus FoodVision::inspect(const ImageView& frame, const CoordMapper& mapper) const {
    FoodStatus st{};
    if (frame.empty() || frame.channels() < 3) {
        return st;
    }

    // 若已误开便携餐食包或普通背包，直接返回避免把背包界面当成大世界进食态。
    if (detect_food_bag_open(frame, mapper).is_any_bag_open()) {
        st.food_bag_open = true;
        return st;
    }

    // 双轨检测：先橙色空心 "0"，再顶部暗条 "没有力气" 吐司。
    st.zero_score = match_hunger_zero(frame, mapper, &st.zero_geometry_ok);
    st.hunger_zero = (st.zero_score >= kZeroMaskCcThreshold);
    if (!st.hunger_zero) {
        st.toast_score = match_low_stamina_toast(frame, mapper);
        st.low_stamina_toast = (st.toast_score >= kLowStaminaToastCcThreshold);
    }
    if (!st.hunger_zero && !st.low_stamina_toast) {
        return st;
    }

    // 兼容移动端挥斧/挥工具隐藏快捷食物槽特性：仅命中顶部低体力吐司时，先确认食物槽可见；
    // 短暂隐藏期间不误判为食物耗尽（food_configured 保持 true，hud_visible=false 交由上层等待槽位显现）。
    st.food_slot_visible = st.hunger_zero ? true : is_quick_food_slot_visible(frame, mapper);
    if (!st.food_slot_visible) {
        st.hud_visible = false;
        st.food_configured = true;
        return st;
    }

    st.hud_visible = true;
    st.empty_score = match_empty_slot(frame, mapper);
    st.food_configured = empty_gray_.empty() ? true : (st.empty_score < kEmptySlotGrayCcThreshold);
    return st;
}

std::optional<IncomingCallHit> detect_incoming_call_popup(const ImageView& frame_bgr,
                                                          const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 ||
        frame_bgr.width() < 160 || frame_bgr.height() < 120) {
        return std::nullopt;
    }

    const Rect roi = mapper.map_roi(kIncomingCallRoiSpec).clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.w < 40 || roi.h < 20) {
        return std::nullopt;
    }

    Image norm_bgr;
    ImageView norm_view = frame_bgr.subview(roi);
    if (roi.w != kIncomingCallNormW || roi.h != kIncomingCallNormH || norm_view.channels() != 3) {
        if (norm_view.channels() != 3) {
            Image bgr_crop = to_bgr24(norm_view);
            norm_bgr = (roi.w == kIncomingCallNormW && roi.h == kIncomingCallNormH)
                           ? std::move(bgr_crop)
                           : resize(bgr_crop.view(), kIncomingCallNormW, kIncomingCallNormH, InterpMode::Area);
        } else {
            norm_bgr = resize(norm_view, kIncomingCallNormW, kIncomingCallNormH, InterpMode::Area);
        }
        norm_view = norm_bgr.view();
    }
    if (norm_view.empty()) {
        return std::nullopt;
    }

    const Image hsv = bgr_to_hsv(norm_view);
    Image red_mask(kIncomingCallNormW, kIncomingCallNormH, 1, 0);
    Image green_mask(kIncomingCallNormW, kIncomingCallNormH, 1, 0);
    Image cream_mask(kIncomingCallNormW, kIncomingCallNormH, 1, 0);

    for (int y = 0; y < kIncomingCallNormH; ++y) {
        const std::uint8_t* hrow = hsv.row(y);
        std::uint8_t* rrow = red_mask.row(y);
        std::uint8_t* grow = green_mask.row(y);
        std::uint8_t* crow = cream_mask.row(y);
        for (int x = 0; x < kIncomingCallNormW; ++x) {
            const int h = hrow[x * 3 + 0];
            const int s = hrow[x * 3 + 1];
            const int v = hrow[x * 3 + 2];
            if ((h <= 12 || h >= 172) && s >= 115 && v >= 175) {
                rrow[x] = 255;
            } else if (h >= 28 && h <= 58 && s >= 115 && v >= 130) {
                grow[x] = 255;
            } else if (s <= 48 && v >= 205) {
                crow[x] = 255;
            }
        }
    }

    struct ButtonCand {
        ComponentStat stat;
        double cx = 0.0;
        double cy = 0.0;
    };

    auto collect_buttons = [](const Image& mask) -> std::vector<ButtonCand> {
        std::vector<ButtonCand> cands;
        for (const auto& st : connected_components(mask.view())) {
            // 按钮中心含白色电话听筒镂空，实测填充率约 0.46/0.50，允许 [0.36, 0.90]。
            if (st.area < 320 || st.area > 2400) continue;
            if (st.w < 20 || st.w > 66 || st.h < 20 || st.h > 66) continue;
            const int long_side = std::max(st.w, st.h);
            const int short_side = std::min(st.w, st.h);
            if (static_cast<double>(long_side) / static_cast<double>(short_side) > 1.35) continue;
            const double fill = static_cast<double>(st.area) / static_cast<double>(st.w * st.h);
            if (fill < 0.36 || fill > 0.90) continue;

            double sum_x = 0.0;
            double sum_y = 0.0;
            int cnt = 0;
            for (int y = st.y; y < st.y + st.h; ++y) {
                const std::uint8_t* mrow = mask.row(y);
                for (int x = st.x; x < st.x + st.w; ++x) {
                    if (mrow[x] != 0) {
                        sum_x += static_cast<double>(x);
                        sum_y += static_cast<double>(y);
                        ++cnt;
                    }
                }
            }
            const double cx = (cnt > 0) ? (sum_x / cnt) : (st.x + st.w * 0.5);
            const double cy = (cnt > 0) ? (sum_y / cnt) : (st.y + st.h * 0.5);
            cands.push_back({st, cx, cy});
        }
        return cands;
    };

    const auto reds = collect_buttons(red_mask);
    if (reds.empty()) {
        return std::nullopt;
    }
    const auto greens = collect_buttons(green_mask);
    if (greens.empty()) {
        return std::nullopt;
    }

    auto mask_ratio = [](const Image& mask, int x0, int y0, int x1, int y1) -> double {
        x0 = std::clamp(x0, 0, kIncomingCallNormW);
        y0 = std::clamp(y0, 0, kIncomingCallNormH);
        x1 = std::clamp(x1, 0, kIncomingCallNormW);
        y1 = std::clamp(y1, 0, kIncomingCallNormH);
        if (x1 <= x0 || y1 <= y0) return 0.0;
        const int area = (x1 - x0) * (y1 - y0);
        return static_cast<double>(count_nonzero(mask.view(), {x0, y0, x1 - x0, y1 - y0})) /
               static_cast<double>(area);
    };

    const double sx = static_cast<double>(roi.w) / static_cast<double>(kIncomingCallNormW);
    const double sy = static_cast<double>(roi.h) / static_cast<double>(kIncomingCallNormH);
    const double ui_s = std::max(0.25, mapper.scale());
    const Rect safe = mapper.safe_rect();

    std::optional<IncomingCallHit> best;
    double best_score = -1.0;

    for (const auto& rc : reds) {
        for (const auto& gc : greens) {
            const double dx = gc.cx - rc.cx;
            if (dx < 38.0 || dx > 88.0) continue;
            if (std::abs(gc.cy - rc.cy) > 12.0) continue;
            const double area_ratio =
                static_cast<double>(std::max(rc.stat.area, gc.stat.area)) /
                static_cast<double>(std::min(rc.stat.area, gc.stat.area));
            if (area_ratio > 1.7) continue;

            // 红绿钮间隙奶油白校验（防止两块恰好相邻的红绿场景色块误报）。
            const int gap_x0 = rc.stat.x + rc.stat.w;
            const int gap_x1 = gc.stat.x;
            if (gap_x1 - gap_x0 < 2) continue;
            const int gap_y0 = std::min(rc.stat.y, gc.stat.y);
            const int gap_y1 = std::max(rc.stat.y + rc.stat.h, gc.stat.y + gc.stat.h);
            const double gap_cream = mask_ratio(cream_mask, gap_x0, gap_y0, gap_x1, gap_y1);
            if (gap_cream < 0.45) continue;

            // 以红绿钮间距 dx 推导胶囊奶油白主体框，保持 0.90x~1.22x 缩放不变性。
            const double mid_y = 0.5 * (rc.cy + gc.cy);
            const int cap_x0 = static_cast<int>(std::lround(rc.cx - 3.9 * dx));
            const int cap_x1 = static_cast<int>(std::lround(gc.cx + 0.55 * dx));
            const int cap_y0 = static_cast<int>(std::lround(mid_y - 0.65 * dx));
            const int cap_y1 = static_cast<int>(std::lround(mid_y + 0.65 * dx));
            const double cream_ratio = mask_ratio(cream_mask, cap_x0, cap_y0, cap_x1, cap_y1);
            if (cream_ratio < 0.35) continue;

            const double pair_score = cream_ratio + gap_cream;
            if (pair_score <= best_score) continue;
            best_score = pair_score;

            const double hx = static_cast<double>(roi.x) + rc.cx * sx;
            const double hy = static_cast<double>(roi.y) + rc.cy * sy;
            const double ax = static_cast<double>(roi.x) + gc.cx * sx;
            const double ay = static_cast<double>(roi.y) + gc.cy * sy;

            IncomingCallHit hit{};
            hit.hangup = {
                std::clamp(static_cast<int>(std::lround(hx)), 0, frame_bgr.width() - 1),
                std::clamp(static_cast<int>(std::lround(hy)), 0, frame_bgr.height() - 1),
            };
            hit.answer = {
                std::clamp(static_cast<int>(std::lround(ax)), 0, frame_bgr.width() - 1),
                std::clamp(static_cast<int>(std::lround(ay)), 0, frame_bgr.height() - 1),
            };
            // 反算 TopRight 锚点 1280x720 归一化坐标（16:9 零安全区下与 820+cx, 95+cy 一致）。
            hit.hangup_720 = {
                static_cast<int>(std::lround(1280.0 + (hx - static_cast<double>(safe.right())) / ui_s)),
                static_cast<int>(std::lround((hy - static_cast<double>(safe.y)) / ui_s)),
            };
            hit.answer_720 = {
                static_cast<int>(std::lround(1280.0 + (ax - static_cast<double>(safe.right())) / ui_s)),
                static_cast<int>(std::lround((ay - static_cast<double>(safe.y)) / ui_s)),
            };
            hit.cream_ratio = cream_ratio;
            hit.gap_cream = gap_cream;
            hit.red_px = rc.stat.area;
            hit.green_px = gc.stat.area;
            best = hit;
        }
    }
    return best;
}

std::optional<IncomingCallHit> detect_incoming_call_popup(const ImageView& frame_bgr) {
    if (frame_bgr.empty()) {
        return std::nullopt;
    }
    CoordMapper mapper(frame_bgr.width(), frame_bgr.height());
    return detect_incoming_call_popup(frame_bgr, mapper);
}

namespace {

double percentile_u8(std::vector<std::uint8_t>& vals, double q) {
    if (vals.empty()) return 0.0;
    std::sort(vals.begin(), vals.end());
    const double pos = std::clamp(q, 0.0, 1.0) * static_cast<double>(vals.size() - 1);
    const std::size_t lo = static_cast<std::size_t>(std::floor(pos));
    const std::size_t hi = std::min(vals.size() - 1, lo + 1);
    const double frac = pos - static_cast<double>(lo);
    return static_cast<double>(vals[lo]) * (1.0 - frac) + static_cast<double>(vals[hi]) * frac;
}

// 内部复用：同时返回关闭按钮的物理像素中心与对比度评分。
std::optional<FriendSummaryHit> locate_friend_summary_close_impl(const ImageView& frame_bgr,
                                                                 const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 ||
        frame_bgr.width() < 160 || frame_bgr.height() < 120) {
        return std::nullopt;
    }
    constexpr int kNormW = 114;
    constexpr int kNormH = 130;
    const Rect roi = mapper.map_roi(kFriendSummaryCloseRoiSpec).clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.w < 12 || roi.h < 20) {
        return std::nullopt;
    }

    const Image sub_bgr = to_bgr24(frame_bgr.subview(roi));
    const Image norm_bgr = (roi.w == kNormW && roi.h == kNormH)
                               ? sub_bgr.clone()
                               : resize(sub_bgr.view(), kNormW, kNormH,
                                        (roi.w >= kNormW && roi.h >= kNormH) ? InterpMode::Area
                                                                             : InterpMode::Bilinear);
    const Image hsv = bgr_to_hsv(norm_bgr.view());

    std::vector<std::uint8_t> white(static_cast<std::size_t>(kNormW * kNormH), 0);
    for (int y = 0; y < kNormH; ++y) {
        const std::uint8_t* hrow = hsv.row(y);
        for (int x = 0; x < kNormW; ++x) {
            const int s = hrow[x * 3 + 1];
            const int v = hrow[x * 3 + 2];
            if (s <= 85 && v >= 155) {
                white[static_cast<std::size_t>(y * kNormW + x)] = 1;
            }
        }
    }

    // 8-连通域 BFS 枚举白色 X 字形候选并校验周围深色圆形底盘。
    static constexpr int kDx8[8] = {-1, 0, 1, -1, 1, -1, 0, 1};
    static constexpr int kDy8[8] = {-1, -1, -1, 0, 0, 1, 1, 1};
    std::vector<int> labels(static_cast<std::size_t>(kNormW * kNormH), 0);
    std::vector<Point> q;
    q.reserve(256);
    std::vector<std::uint8_t> ring_v;
    std::vector<std::uint8_t> glyph_v;
    ring_v.reserve(512);
    glyph_v.reserve(256);

    int cur_label = 0;
    std::optional<FriendSummaryHit> best;
    const double sx = static_cast<double>(roi.w) / static_cast<double>(kNormW);
    const double sy = static_cast<double>(roi.h) / static_cast<double>(kNormH);

    for (int sy0 = 0; sy0 < kNormH; ++sy0) {
        for (int sx0 = 0; sx0 < kNormW; ++sx0) {
            const std::size_t sidx = static_cast<std::size_t>(sy0 * kNormW + sx0);
            if (white[sidx] == 0 || labels[sidx] != 0) continue;
            ++cur_label;
            q.clear();
            q.push_back({sx0, sy0});
            labels[sidx] = cur_label;
            int min_x = sx0, max_x = sx0, min_y = sy0, max_y = sy0;
            double sum_x = 0.0, sum_y = 0.0;
            glyph_v.clear();

            for (std::size_t head = 0; head < q.size(); ++head) {
                const Point p = q[head];
                min_x = std::min(min_x, p.x);
                max_x = std::max(max_x, p.x);
                min_y = std::min(min_y, p.y);
                max_y = std::max(max_y, p.y);
                sum_x += static_cast<double>(p.x);
                sum_y += static_cast<double>(p.y);
                glyph_v.push_back(hsv.row(p.y)[p.x * 3 + 2]);
                for (int d = 0; d < 8; ++d) {
                    const int nx = p.x + kDx8[d];
                    const int ny = p.y + kDy8[d];
                    if (nx < 0 || ny < 0 || nx >= kNormW || ny >= kNormH) continue;
                    const std::size_t nidx = static_cast<std::size_t>(ny * kNormW + nx);
                    if (white[nidx] != 0 && labels[nidx] == 0) {
                        labels[nidx] = cur_label;
                        q.push_back({nx, ny});
                    }
                }
            }

            const int area = static_cast<int>(q.size());
            const int bw = max_x - min_x + 1;
            const int bh = max_y - min_y + 1;
            if (bw < 10 || bw > 38 || bh < 10 || bh > 38 || area < 60 || area > 850) continue;
            const double aspect = static_cast<double>(bw) / static_cast<double>(std::max(1, bh));
            if (aspect < 0.58 || aspect > 1.72) continue;

            // 对齐 PR #828：5x5 X 字形几何校验（四对角白臂 + 四轴向凹口，过滤实心白圆/高亮图标误报）。
            double grid[5][5] = {};
            int gcnt[5][5] = {};
            for (int gy = 0; gy < bh; ++gy) {
                const int cy5 = std::min(4, (gy * 5) / bh);
                for (int gx = 0; gx < bw; ++gx) {
                    const int cx5 = std::min(4, (gx * 5) / bw);
                    ++gcnt[cy5][cx5];
                    const std::size_t gidx = static_cast<std::size_t>((min_y + gy) * kNormW + (min_x + gx));
                    if (labels[gidx] == cur_label) {
                        grid[cy5][cx5] += 1.0;
                    }
                }
            }
            for (int r5 = 0; r5 < 5; ++r5) {
                for (int c5 = 0; c5 < 5; ++c5) {
                    if (gcnt[r5][c5] > 0) {
                        grid[r5][c5] /= static_cast<double>(gcnt[r5][c5]);
                    }
                }
            }
            const double c_min = std::min({grid[0][0], grid[0][4], grid[4][0], grid[4][4]});
            const double c_mean = 0.25 * (grid[0][0] + grid[0][4] + grid[4][0] + grid[4][4]);
            const double n_mean = 0.25 * (grid[0][2] + grid[4][2] + grid[2][0] + grid[2][4]);
            if (grid[2][2] < 0.60 || c_min < 0.22 || (c_mean - n_mean) < 0.15) {
                continue;
            }

            const double cx = sum_x / static_cast<double>(area);
            const double cy = sum_y / static_cast<double>(area);
            const double span = static_cast<double>(std::max(bw, bh));
            const double r_in = std::max(7.5, span * 0.52);
            const double r_out = std::max(r_in + 3.5, span * 0.78);
            if (cx - r_out < -2.0 || cx + r_out > static_cast<double>(kNormW) + 2.0 ||
                cy - r_out < -2.0 || cy + r_out > static_cast<double>(kNormH) + 2.0) {
                continue;
            }

            ring_v.clear();
            const int rx0 = std::max(0, static_cast<int>(std::floor(cx - r_out)));
            const int rx1 = std::min(kNormW - 1, static_cast<int>(std::ceil(cx + r_out)));
            const int ry0 = std::max(0, static_cast<int>(std::floor(cy - r_out)));
            const int ry1 = std::min(kNormH - 1, static_cast<int>(std::ceil(cy + r_out)));
            for (int ry = ry0; ry <= ry1; ++ry) {
                const std::uint8_t* hrow = hsv.row(ry);
                for (int rx = rx0; rx <= rx1; ++rx) {
                    const double dist = std::hypot(static_cast<double>(rx) - cx, static_cast<double>(ry) - cy);
                    if (dist >= r_in && dist <= r_out) {
                        ring_v.push_back(hrow[rx * 3 + 2]);
                    }
                }
            }
            if (ring_v.size() < 40u) continue;
            const double ring_med = percentile_u8(ring_v, 0.50);
            const double ring_p75 = percentile_u8(ring_v, 0.75);
            const double glyph_med = percentile_u8(glyph_v, 0.50);
            if (ring_med > 120.0 || ring_p75 > 138.0 || (glyph_med - ring_med) < 75.0) continue;

            const double score = glyph_med - ring_med;
            if (!best.has_value() || score > best->score) {
                FriendSummaryHit hit{};
                hit.score = score;
                hit.close_pt = {
                    std::clamp(static_cast<int>(std::lround(static_cast<double>(roi.x) + cx * sx)),
                               0, frame_bgr.width() - 1),
                    std::clamp(static_cast<int>(std::lround(static_cast<double>(roi.y) + cy * sy)),
                               0, frame_bgr.height() - 1),
                };
                hit.close_pt_720 = {
                    static_cast<int>(std::lround(1010.0 + cx)),
                    static_cast<int>(std::lround(78.0 + cy)),
                };
                best = hit;
            }
        }
    }
    return best;
}

} // namespace

std::optional<Point> locate_friend_summary_close_button(const ImageView& frame_bgr,
                                                        const CoordMapper& mapper) {
    const auto hit = locate_friend_summary_close_impl(frame_bgr, mapper);
    return hit.has_value() ? std::optional<Point>(hit->close_pt) : std::nullopt;
}

std::optional<FriendSummaryHit> detect_friend_summary_popup(const ImageView& frame_bgr,
                                                            const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 ||
        frame_bgr.width() < 160 || frame_bgr.height() < 120) {
        return std::nullopt;
    }
    const int sc = frame_bgr.channels();
    const double ui_s = std::max(0.25, mapper.scale());
    const auto map_center_roi = [&](double x720, double y720, double w720, double h720) -> Rect {
        return mapper.map_roi({Anchor::Center, x720 - 640.0, y720 - 360.0, w720, h720})
            .clamped(frame_bgr.width(), frame_bgr.height());
    };
    const auto bgr_sv = [](int b, int g, int r, int& out_s, int& out_v) {
        const int mx = std::max({b, g, r});
        const int mn = std::min({b, g, r});
        out_v = mx;
        out_s = (mx > 0) ? ((mx - mn) * 255 / mx) : 0;
    };

    // 1. 右侧暖米白总结卡片内区 (500, 245, 515, 250)：S<=75 & V>=150 占比 >= 0.62。
    {
        const Rect card = map_center_roi(500.0, 245.0, 515.0, 250.0);
        if (card.empty()) return std::nullopt;
        const int step = std::max(1, static_cast<int>(std::lround(4.0 * ui_s)));
        int tot = 0, hit = 0;
        for (int y = card.y; y < card.bottom(); y += step) {
            const std::uint8_t* row = frame_bgr.row(y);
            for (int x = card.x; x < card.right(); x += step) {
                const std::uint8_t* p = row + x * sc;
                int s = 0, v = 0;
                bgr_sv(p[0], p[1], p[2], s, v);
                ++tot;
                if (s <= 75 && v >= 150) ++hit;
            }
        }
        if (tot <= 0 || static_cast<double>(hit) / static_cast<double>(tot) < 0.62) {
            return std::nullopt;
        }
    }

    // 2. 卡片上方深海蓝书册顶栏 (460, 125, 490, 65)：B-R>=12 & S>=60 & 20<=V<=170 占比 >= 0.55。
    {
        const Rect hdr = map_center_roi(460.0, 125.0, 490.0, 65.0);
        if (hdr.empty()) return std::nullopt;
        const int step = std::max(1, static_cast<int>(std::lround(3.0 * ui_s)));
        int tot = 0, hit = 0;
        for (int y = hdr.y; y < hdr.bottom(); y += step) {
            const std::uint8_t* row = frame_bgr.row(y);
            for (int x = hdr.x; x < hdr.right(); x += step) {
                const std::uint8_t* p = row + x * sc;
                const int b = p[0], g = p[1], r = p[2];
                int s = 0, v = 0;
                bgr_sv(b, g, r, s, v);
                ++tot;
                if ((b - r) >= 12 && s >= 60 && v >= 20 && v <= 170) ++hit;
            }
        }
        if (tot <= 0 || static_cast<double>(hit) / static_cast<double>(tot) < 0.55) {
            return std::nullopt;
        }
    }

    // 3. 卡片右侧深海蓝书边：对齐 PR #828 以检测到的 X 按钮中心锚定 (close_x - 6)，兼容裁剪/宽屏偏移。
    const auto close_hit = locate_friend_summary_close_impl(frame_bgr, mapper);
    if (!close_hit.has_value()) {
        return std::nullopt;
    }
    {
        const double border_x = static_cast<double>(close_hit->close_pt_720.x) - 6.0;
        const Rect rb = map_center_roi(border_x, 245.0, 38.0, 250.0);
        if (rb.empty()) return std::nullopt;
        const int step = std::max(1, static_cast<int>(std::lround(3.0 * ui_s)));
        int tot = 0, hit = 0;
        for (int y = rb.y; y < rb.bottom(); y += step) {
            const std::uint8_t* row = frame_bgr.row(y);
            for (int x = rb.x; x < rb.right(); x += step) {
                const std::uint8_t* p = row + x * sc;
                const int b = p[0], g = p[1], r = p[2];
                const int v = std::max({b, g, r});
                ++tot;
                if ((b - r) >= 10 && v >= 18 && v <= 190) ++hit;
            }
        }
        if (tot <= 0 || static_cast<double>(hit) / static_cast<double>(tot) < 0.55) {
            return std::nullopt;
        }
    }

    return close_hit;
}

std::optional<FriendSummaryHit> detect_friend_summary_popup(const ImageView& frame_bgr) {
    if (frame_bgr.empty()) {
        return std::nullopt;
    }
    CoordMapper mapper(frame_bgr.width(), frame_bgr.height());
    return detect_friend_summary_popup(frame_bgr, mapper);
}

} // namespace petit
