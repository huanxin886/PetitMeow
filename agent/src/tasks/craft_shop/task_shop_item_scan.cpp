#include "petit/shop_item_scan.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/utf8.hpp"
#include "petit/zh_text.hpp"
#include "../task_internal.hpp"
#include "shop_nav_internal.hpp"

namespace petit {
namespace {

constexpr std::size_t kMaxScanItemCodepoints = 20u;
constexpr double kMinGridNameOcrScore = 0.45;
constexpr double kMinGridPriceOcrScore = 0.40;
constexpr int kMaxReasonableShopPrice = 9999999;

// 720p 左侧商品详情栏安全只读区域（当页面展示高亮商品详情时辅助补全名称与价格）。
constexpr common::Rect720 kDetailPaneRoi720{28, 118, 436, 520};

// 默认全量扫描的三类商品货架页签（跳过「备忘所需」，因其仅为心愿单子集重复展示）。
constexpr std::array<ShopTab, 3> kDefaultScanTabs = {
    ShopTab::Fashion,
    ShopTab::Garden,
    ShopTab::Groceries,
};

// 1 字短商品名白名单：仅允许格连杂货已知单字基础食材，阻断单字 OCR 噪点误入。
bool is_known_single_char_shop_item(std::string_view norm) noexcept {
    return norm == "肉" || norm == "蛋" || norm == "奶";
}

bool contains_cjk_ideograph(std::string_view s) noexcept {
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char b0 = static_cast<unsigned char>(s[i]);
        if (b0 < 0x80u) {
            ++i;
            continue;
        }
        if ((b0 & 0xF0u) == 0xE0u && i + 2 < s.size()) {
            const std::uint32_t cp =
                ((static_cast<std::uint32_t>(b0 & 0x0Fu)) << 12) |
                ((static_cast<std::uint32_t>(static_cast<unsigned char>(s[i + 1]) & 0x3Fu)) << 6) |
                static_cast<std::uint32_t>(static_cast<unsigned char>(s[i + 2]) & 0x3Fu);
            if (cp >= 0x4E00u && cp <= 0x9FFFu) {
                return true;
            }
            i += 3;
            continue;
        }
        if ((b0 & 0xE0u) == 0xC0u) i += 2;
        else if ((b0 & 0xF8u) == 0xF0u) i += 4;
        else ++i;
    }
    return false;
}

bool contains_ascii_letter(std::string_view s) noexcept {
    for (unsigned char ch : s) {
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')) {
            return true;
        }
    }
    return false;
}

// 过滤价格、库存、限购与计数类纯数值文本（如 "1200"、"2,400"、"x5"、"0/5"、"1/10"）。
bool is_numeric_or_quantity_token(std::string_view raw) noexcept {
    bool has_digit = false;
    for (std::size_t i = 0; i < raw.size();) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c >= '0' && c <= '9') {
            has_digit = true;
            ++i;
            continue;
        }
        if (c == ' ' || c == ',' || c == '.' || c == '/' || c == ':' || c == '+' || c == '-' ||
            c == 'x' || c == 'X' || c == '*') {
            ++i;
            continue;
        }
        // UTF-8 乘号「×」(C3 97) 或全角斜杠「／」(EF BC 8F)
        if (c == 0xC3u && i + 1 < raw.size() && static_cast<unsigned char>(raw[i + 1]) == 0x97u) {
            i += 2;
            continue;
        }
        if (c == 0xEFu && i + 2 < raw.size() && static_cast<unsigned char>(raw[i + 1]) == 0xBCu &&
            static_cast<unsigned char>(raw[i + 2]) == 0x8Fu) {
            i += 3;
            continue;
        }
        return false;
    }
    return has_digit;
}

// 严格提取单个卡片价格文本：允许纯数字/千分位或「售价/价格/金币」前缀，严禁把 "1/5" / "x5" 误当价格。
std::optional<int> parse_card_price_text(std::string_view raw) {
    const std::string trimmed = common::trim_ascii(raw);
    if (trimmed.empty()) return std::nullopt;
    // 排除比率/限购/倍率计数
    if (trimmed.find('/') != std::string::npos ||
        trimmed.find("\xEF\xBC\x8F") != std::string::npos || // 全角／
        trimmed.find('x') != std::string::npos ||
        trimmed.find('X') != std::string::npos ||
        trimmed.find("\xC3\x97") != std::string::npos || // ×
        trimmed.find("限购") != std::string::npos ||
        trimmed.find("剩余") != std::string::npos ||
        trimmed.find("持有") != std::string::npos ||
        trimmed.find("拥有") != std::string::npos ||
        trimmed.find("库存") != std::string::npos ||
        trimmed.find("数量") != std::string::npos) {
        return std::nullopt;
    }

    std::string body = trimmed;
    static constexpr std::array<std::string_view, 5> kPricePrefixes = {
        "售价", "价格", "单价", "金币", "碎钱",
    };
    for (const auto pfx : kPricePrefixes) {
        if (body.rfind(pfx, 0) == 0) {
            body = common::trim_ascii(std::string_view(body).substr(pfx.size()));
            break;
        }
    }
    // 剥离前导冒号（半角/全角）
    if (!body.empty() && body.front() == ':') {
        body = common::trim_ascii(std::string_view(body).substr(1));
    } else if (body.size() >= 3 && body.compare(0, 3, "\xEF\xBC\x9A") == 0) {
        body = common::trim_ascii(std::string_view(body).substr(3));
    }

    if (body.empty()) return std::nullopt;
    // 剥离尾随「金币 / 碎钱」单位
    for (const std::string_view sfx : {"金币", "碎钱"}) {
        if (body.size() > sfx.size() &&
            body.compare(body.size() - sfx.size(), sfx.size(), sfx) == 0) {
            body = common::trim_ascii(std::string_view(body).substr(0, body.size() - sfx.size()));
            break;
        }
    }

    // 剩余部分必须全部是数字与千分位分隔符
    bool has_digit = false;
    for (unsigned char c : body) {
        if (c >= '0' && c <= '9') {
            has_digit = true;
        } else if (c == ',' || c == ' ') {
            continue;
        } else {
            return std::nullopt;
        }
    }
    if (!has_digit) return std::nullopt;
    const auto val = parse_shop_price_or_coin(body);
    if (!val.has_value() || *val <= 0 || *val > kMaxReasonableShopPrice) {
        return std::nullopt;
    }
    return val;
}

bool is_ignored_ui_or_meta_text(std::string_view norm) {
    static constexpr std::array<std::string_view, 43> kExactIgnored = {
        // 对齐 PC shop_item_scan.py IGNORED_RECOGNITION_TEXTS
        "格连", "打开货柜", "进入格连商店", "回收服饰", "查看展牌",
        // 格连商店移动端界面与按钮词
        "格连商店", "商店", "备忘所需", "杂货小物", "缤纷园艺", "服饰家居", "星球建设",
        "购买", "取消", "出售", "收购", "确认", "关闭", "返回", "全部", "刷新",
        "金币", "碎钱", "合计", "详情", "预览", "试穿", "已装备", "换装",
        "购买物品", "购买数量", "点击屏幕继续", "点击继续", "获得物品",
        "活动中心", "络米足迹", "背包", "新品", "热卖", "推荐", "折扣", "特惠", "已拥有",
    };
    for (const auto w : kExactIgnored) {
        if (norm == w) return true;
    }

    static constexpr std::array<std::string_view, 13> kPrefixIgnored = {
        "限购", "每日限购", "本周限购", "剩余", "持有", "拥有",
        "库存", "售价", "单价", "价格", "今日限购", "刷新倒计时", "距离刷新",
    };
    for (const auto pfx : kPrefixIgnored) {
        if (norm.rfind(pfx, 0) == 0) return true;
    }
    return false;
}

bool has_sentence_punctuation(std::string_view s) noexcept {
    return s.find("。") != std::string_view::npos ||
           s.find("！") != std::string_view::npos ||
           s.find("？") != std::string_view::npos ||
           s.find("，") != std::string_view::npos ||
           s.find('!') != std::string_view::npos ||
           s.find('?') != std::string_view::npos;
}

bool rect_contains_pt(const Rect& r, const Point& p) noexcept {
    return !r.empty() && p.x >= r.x && p.x < r.right() && p.y >= r.y && p.y < r.bottom();
}

// 统一检查当前帧是否存在高风险弹窗（购买弹窗 / 付费充值 / 退出禁词）或格连出售页；命中即零点击中止。
bool check_frame_safety(TaskContext& ctx,
                        const ImageView& frame_bgr,
                        const ShopProfile& profile,
                        std::string& out_reason,
                        std::string& out_message) {
    if (ShopVision::detect_purchase_modal(frame_bgr, *ctx.mapper).has_value()) {
        out_reason = "purchase_modal_open";
        out_message = "检测到商店购买确认弹窗处于打开状态，为防止误购已零点击中止扫描，请先关闭弹窗后重试";
        return false;
    }

    const Rect modal_roi = ctx.mapper->roi("center_dialog").clamped(frame_bgr.width(), frame_bgr.height());
    if (!modal_roi.empty()) {
        for (const auto& h : detail::ocr_roi(ctx, frame_bgr, modal_roi)) {
            if (!std::isfinite(h.score) || h.score < 0.25) continue;
            if (is_shop_forbidden_modal_text(h.text, &profile)) {
                out_reason = "forbidden_modal_guard";
                out_message = "检测到付费或高风险弹窗关键词，已零点击安全中止商店物品识别";
                return false;
            }
        }
    }

    const auto hdr_hits = detail::ocr_roi(ctx, frame_bgr, ShopVision::header_roi(*ctx.mapper, &profile));
    const auto tab_hits = detail::ocr_roi(ctx, frame_bgr, ShopVision::tabs_bar_roi(*ctx.mapper, &profile));
    if (is_shop_sell_page_hits(hdr_hits, tab_hits)) {
        out_reason = "shop_sell_page_guard";
        out_message = "当前处于格连出售页面而非商品货架页，已零点击安全中止扫描";
        return false;
    }
    return true;
}

enum class EnsureScanTabStatus {
    Ready,
    NotReady,
    SafetyAbort,
};

// 解析单页可见页签并安全切换（严格校验下划线高亮，绝不盲点固定坐标；重抓帧后二次点击前必复核安全门）。
EnsureScanTabStatus ensure_scan_tab(TaskContext& ctx,
                                    ShopTab target_tab,
                                    Image& cur_frame,
                                    std::vector<ShopTabDetection>& tabs_out,
                                    const ShopProfile& profile,
                                    double tab_settle_s,
                                    std::string& out_abort_reason,
                                    std::string& out_abort_message) {
    for (int attempt = 0; attempt < 2 && !ctx.should_stop(); ++attempt) {
        if (attempt > 0) {
            if (!check_frame_safety(ctx, cur_frame.view(), profile, out_abort_reason, out_abort_message)) {
                return EnsureScanTabStatus::SafetyAbort;
            }
        }
        const auto tab_hits =
            detail::ocr_roi(ctx, cur_frame.view(), ShopVision::tabs_bar_roi(*ctx.mapper, &profile));
        tabs_out = ShopVision::detect_tabs(cur_frame.view(), tab_hits, *ctx.mapper);
        const ShopTabDetection* matched = nullptr;
        for (const auto& td : tabs_out) {
            if (td.tab == target_tab) {
                matched = &td;
                break;
            }
        }
        if (matched == nullptr) {
            return EnsureScanTabStatus::NotReady;
        }
        if (matched->active) {
            return EnsureScanTabStatus::Ready;
        }
        const Point pt = matched->box.center();
        if (!ctx.touch->click(pt.x, pt.y)) {
            return EnsureScanTabStatus::NotReady;
        }
        if (tab_settle_s > 0.0) {
            ctx.clock->sleep_s(tab_settle_s);
        }
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            return EnsureScanTabStatus::NotReady;
        }
        cur_frame = std::move(cap.value);
    }
    if (!check_frame_safety(ctx, cur_frame.view(), profile, out_abort_reason, out_abort_message)) {
        return EnsureScanTabStatus::SafetyAbort;
    }
    const auto tab_hits =
        detail::ocr_roi(ctx, cur_frame.view(), ShopVision::tabs_bar_roi(*ctx.mapper, &profile));
    tabs_out = ShopVision::detect_tabs(cur_frame.view(), tab_hits, *ctx.mapper);
    for (const auto& td : tabs_out) {
        if (td.tab == target_tab && td.active) {
            return EnsureScanTabStatus::Ready;
        }
    }
    return EnsureScanTabStatus::NotReady;
}

bool scroll_scan_grid_down(TaskContext& ctx, const ShopProfile& profile, double settle_s) {
    const Rect groi = ShopVision::grid_roi(*ctx.mapper, &profile);
    if (groi.w < 20 || groi.h < 40) return false;
    const int sx = groi.x + groi.w / 2;
    const int y_low = groi.y + static_cast<int>(std::lround(groi.h * 0.78));
    const int y_high = groi.y + static_cast<int>(std::lround(groi.h * 0.24));
    if (!ctx.touch->swipe(sx, y_low, sx, y_high, 320)) {
        return false;
    }
    if (settle_s > 0.0) {
        ctx.clock->sleep_s(settle_s);
    }
    return true;
}

std::string build_page_fingerprint(const std::vector<ShopScannedItem>& page_items) {
    std::string fp;
    for (const auto& item : page_items) {
        if (!fp.empty()) fp.push_back('|');
        fp += normalize_shop_text(item.name);
        fp.push_back(':');
        fp.push_back(item.sold_out ? '1' : '0');
    }
    return fp;
}

std::vector<ShopTab> resolve_scan_plan(const ShopItemScanConfig& cfg) {
    if (cfg.tabs.empty()) {
        return {kDefaultScanTabs.begin(), kDefaultScanTabs.end()};
    }
    std::vector<ShopTab> plan;
    for (ShopTab t : cfg.tabs) {
        if (t == ShopTab::All) {
            return {kDefaultScanTabs.begin(), kDefaultScanTabs.end()};
        }
        if (std::find(plan.begin(), plan.end(), t) == plan.end()) {
            plan.push_back(t);
        }
    }
    if (plan.empty()) {
        return {kDefaultScanTabs.begin(), kDefaultScanTabs.end()};
    }
    return plan;
}

} // namespace

// ============================================================================
// day_key（UTC+8 06:00 商店窗口边界）
// ============================================================================

std::string compute_shop_day_key(std::int64_t epoch_sec) noexcept {
    // UTC+8 (28800s) - 06:00 重置偏移 (21600s) = +7200s；
    // 任意时刻加 7200s 后的 UTC 日历日即精确对应 UTC+8 06:00 商店窗口日期。
    constexpr std::int64_t kWindowShiftSec = 2 * 3600;
    constexpr std::int64_t kSecondsPerDay = 86400;
    const std::int64_t shifted = epoch_sec + kWindowShiftSec;
    std::int64_t z = shifted / kSecondsPerDay;
    if (shifted < 0 && (shifted % kSecondsPerDay) != 0) {
        --z;
    }

    // Howard Hinnant civil_from_days：纯整数无时区依赖，覆盖任意合法 Unix 时间戳。
    z += 719468;
    const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const std::int64_t doe = z - era * 146097;
    const std::int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    std::int64_t y = yoe + era * 400;
    const std::int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const std::int64_t mp = (5 * doy + 2) / 153;
    const std::int64_t d = doy - (153 * mp + 2) / 5 + 1;
    const std::int64_t m = mp + (mp < 10 ? 3 : -9);
    y += (m <= 2 ? 1 : 0);

    char buf[32]{};
    const int n = std::snprintf(
        buf, sizeof(buf), "%04lld-%02lld-%02lld",
        static_cast<long long>(y), static_cast<long long>(m), static_cast<long long>(d));
    if (n <= 0 || static_cast<std::size_t>(n) >= sizeof(buf)) {
        return "1970-01-01";
    }
    return std::string(buf, static_cast<std::size_t>(n));
}

std::string current_shop_day_key() {
    const auto now = std::chrono::system_clock::now();
    const auto sec = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
    return compute_shop_day_key(static_cast<std::int64_t>(sec));
}

// ============================================================================
// Config Parsing
// ============================================================================

ShopItemScanConfig ShopItemScanConfig::from_json(std::string_view json_text) {
    ShopItemScanConfig cfg{};
    if (json_text.empty()) return cfg;

    const auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& o = parsed.value;

    auto append_tab_token = [&](std::string_view tok) {
        const std::string t = common::trim_ascii(tok);
        if (t.empty()) return;
        const std::string low = common::to_lower_ascii(t);
        if (low == "all" || t == "全部" || t == "全部页签") {
            cfg.tabs.clear();
            return;
        }
        const ShopTab parsed_tab = parse_shop_tab(t);
        if (parsed_tab != ShopTab::All &&
            std::find(cfg.tabs.begin(), cfg.tabs.end(), parsed_tab) == cfg.tabs.end()) {
            cfg.tabs.push_back(parsed_tab);
        }
    };

    if (const auto* v = o.find("tabs"); v != nullptr) {
        if (v->is_array()) {
            for (const auto& elem : v->as_array()) {
                if (elem.is_string()) {
                    const std::string low = common::to_lower_ascii(common::trim_ascii(elem.as_string()));
                    if (low == "all" || elem.as_string() == "全部") {
                        cfg.tabs.clear();
                        break;
                    }
                    append_tab_token(elem.as_string());
                }
            }
        } else if (v->is_string()) {
            std::string_view sv = v->as_string();
            while (!sv.empty()) {
                const std::size_t comma = sv.find(',');
                const std::string_view part =
                    (comma == std::string_view::npos) ? sv : sv.substr(0, comma);
                const std::string low = common::to_lower_ascii(common::trim_ascii(part));
                if (low == "all" || common::trim_ascii(part) == "全部") {
                    cfg.tabs.clear();
                    break;
                }
                append_tab_token(part);
                if (comma == std::string_view::npos) break;
                sv.remove_prefix(comma + 1u);
            }
        }
    }

    if (const auto* v = o.find("auto_publish_draft"); v && v->is_bool()) {
        cfg.auto_publish_draft = v->as_bool(true);
    }
    if (const auto* v = o.find("max_scroll_steps_per_tab"); v && v->is_number()) {
        cfg.max_scroll_steps_per_tab = std::clamp(v->as_int(6), 0, 20);
    }
    if (const auto* v = o.find("max_items"); v && v->is_number()) {
        cfg.max_items = std::clamp(v->as_int(120), 1, 500);
    }
    if (const auto* v = o.find("tab_settle_s"); v && v->is_number()) {
        cfg.tab_settle_s = std::clamp(v->as_double(0.55), 0.0, 5.0);
    }
    if (const auto* v = o.find("scroll_settle_s"); v && v->is_number()) {
        cfg.scroll_settle_s = std::clamp(v->as_double(0.45), 0.0, 5.0);
    }
    if (const auto* v = o.find("day_key_override"); v && v->is_string()) {
        cfg.day_key_override = common::trim_ascii(v->as_string());
    }
    return cfg;
}

// ============================================================================
// Name Filtering & Sell-Page Detection
// ============================================================================

std::string sanitize_shop_scan_item_name(std::string_view raw) {
    const std::string zh = common::compact_ascii_ws(normalize_zh_ocr(raw));
    std::string out;
    out.reserve(zh.size());
    for (std::size_t i = 0; i < zh.size();) {
        const unsigned char c = static_cast<unsigned char>(zh[i]);
        if (c < 0x80u) {
            ++i;
            if (c <= 0x20u || c == 0x7Fu) continue;
            const char ch = static_cast<char>(c);
            if (ch == ':' || ch == ';' || ch == ',' || ch == '.' || ch == '!' || ch == '?' ||
                ch == '[' || ch == ']' || ch == '(' || ch == ')' || ch == '{' || ch == '}' ||
                ch == '"' || ch == '\'' || ch == '`' || ch == '|' || ch == '\\' || ch == '/' ||
                ch == '<' || ch == '>') {
                continue;
            }
            out.push_back(ch);
            continue;
        }
        std::size_t seq_len = 0;
        if ((c & 0xE0u) == 0xC0u) seq_len = 2;
        else if ((c & 0xF0u) == 0xE0u) seq_len = 3;
        else if ((c & 0xF8u) == 0xF0u) seq_len = 4;
        else {
            ++i;
            continue;
        }
        if (i + seq_len > zh.size()) break;
        const std::string_view cp = std::string_view(zh).substr(i, seq_len);
        i += seq_len;
        // 剔除常见中文括号、顿号与全角标点噪点
        if (cp == "「" || cp == "」" || cp == "『" || cp == "』" || cp == "【" || cp == "】" ||
            cp == "（" || cp == "）" || cp == "：" || cp == "，" || cp == "。" || cp == "！" ||
            cp == "？" || cp == "、" || cp == "\xE3\x80\x80") {
            continue;
        }
        out.append(cp);
    }
    return common::trim_ascii(out);
}

bool is_valid_shop_scan_item_name(std::string_view raw, const ShopProfile* profile) {
    if (is_numeric_or_quantity_token(raw)) return false;
    if (is_shop_sold_out_text(raw, profile)) return false;
    if (is_shop_insufficient_text(raw, profile)) return false;
    if (is_shop_forbidden_modal_text(raw, profile)) return false;
    if (parse_card_price_text(raw).has_value()) return false;

    const std::string cleaned = sanitize_shop_scan_item_name(raw);
    if (cleaned.empty()) return false;

    const std::string norm = normalize_shop_text(cleaned);
    if (norm.empty()) return false;
    if (is_numeric_or_quantity_token(norm)) return false;
    if (is_ignored_ui_or_meta_text(norm)) return false;

    const std::size_t cp_len = common::utf8_codepoint_count(norm);
    if (cp_len == 0u || cp_len > kMaxScanItemCodepoints) return false;
    if (cp_len == 1u) {
        return is_known_single_char_shop_item(norm);
    }
    if (contains_cjk_ideograph(norm)) {
        return true;
    }
    // 兼容英文客户端商品名（至少 3 个字母）
    return cp_len >= 3u && contains_ascii_letter(norm);
}

bool is_shop_sell_page_hits(const std::vector<OcrHit>& header_hits,
                            const std::vector<OcrHit>& body_hits) {
    auto contains_sell_kw = [](std::string_view text) -> bool {
        const std::string norm = normalize_shop_text(text);
        return norm.find("出售") != std::string::npos ||
               norm.find("收购") != std::string::npos ||
               norm.find("回收") != std::string::npos ||
               norm.find("我要卖") != std::string::npos ||
               norm.find("全部出售") != std::string::npos ||
               norm.find("预计获得") != std::string::npos;
    };
    for (const auto& h : header_hits) {
        if (std::isfinite(h.score) && h.score >= 0.35 && contains_sell_kw(h.text)) {
            return true;
        }
    }
    for (const auto& h : body_hits) {
        if (std::isfinite(h.score) && h.score >= 0.45 && contains_sell_kw(h.text)) {
            return true;
        }
    }
    return false;
}

// ============================================================================
// Grid & Detail-Pane OCR Parsing
// ============================================================================

std::vector<ShopScannedItem> parse_shop_grid_items_from_ocr(
    const ImageView& frame_bgr,
    const std::vector<OcrHit>& grid_ocr_hits,
    ShopTab tab,
    const CoordMapper& mapper,
    const ShopProfile* profile) {
    if (grid_ocr_hits.empty()) return {};

    const double s = std::max(0.25, mapper.scale());
    const int fw = frame_bgr.empty() ? mapper.frame_width() : frame_bgr.width();
    const int fh = frame_bgr.empty() ? mapper.frame_height() : frame_bgr.height();
    const Rect groi = ShopVision::grid_roi(mapper, profile).clamped(fw, fh);
    const int cw = static_cast<int>(std::lround(169.0 * s));
    const int ch = static_cast<int>(std::lround(199.0 * s));
    const int min_box_h = std::max(4, static_cast<int>(std::lround(10.0 * s)));

    struct NameCandidate {
        std::string cleaned_name;
        Rect name_box{};
        Rect est_card{};
        int row_bucket = 0;
        int col_x = 0;
        bool sold_out = false;
    };
    struct PriceCandidate {
        int price = 0;
        Point center{};
    };

    std::vector<NameCandidate> names;
    std::vector<PriceCandidate> prices;
    std::vector<const OcrHit*> sold_out_hits;

    for (const auto& h : grid_ocr_hits) {
        if (h.box.empty() || !std::isfinite(h.score)) continue;
        if (is_shop_sold_out_text(h.text, profile)) {
            sold_out_hits.push_back(&h);
            continue;
        }
        if (h.score >= kMinGridPriceOcrScore) {
            if (const auto price = parse_card_price_text(h.text); price.has_value()) {
                prices.push_back({*price, h.box.center()});
                continue;
            }
        }
        if (h.score < kMinGridNameOcrScore || h.box.h < min_box_h) {
            continue;
        }
        if (!is_valid_shop_scan_item_name(h.text, profile)) {
            continue;
        }

        const Point nc = h.box.center();
        const int card_cx = std::clamp(
            nc.x + static_cast<int>(std::lround(ShopVision::kNameOcrToCardCenterDx720 * s)),
            groi.x + 8, std::max(groi.x + 8, groi.right() - 8));
        const int card_cy = std::clamp(
            nc.y + static_cast<int>(std::lround(ShopVision::kNameOcrToCardCenterDy720 * s)),
            groi.y + 8, std::max(groi.y + 8, groi.bottom() - 8));
        const Rect est_card{card_cx - cw / 2, card_cy - ch / 2, cw, ch};

        NameCandidate cand{};
        cand.cleaned_name = sanitize_shop_scan_item_name(h.text);
        cand.name_box = h.box;
        cand.est_card = est_card;
        cand.row_bucket = static_cast<int>(std::lround(static_cast<double>(nc.y) / std::max(1.0, 90.0 * s)));
        cand.col_x = nc.x;
        names.push_back(std::move(cand));
    }

    // 按视觉阅读顺序（从上到下、从左到右）排序，确保扫描输出稳定可复现。
    std::sort(names.begin(), names.end(), [](const NameCandidate& a, const NameCandidate& b) {
        if (a.row_bucket != b.row_bucket) return a.row_bucket < b.row_bucket;
        return a.col_x < b.col_x;
    });

    // 为每个价格标签寻找其正上方最近且同列的商品名卡片，避免相邻行互相抢价。
    std::vector<std::optional<int>> matched_prices(names.size(), std::nullopt);
    std::vector<double> matched_price_dist(names.size(), 1e9);
    const double max_dx = static_cast<double>(cw) * 0.58;
    const double max_dy = 78.0 * s;

    for (const auto& pc : prices) {
        int best_idx = -1;
        double best_score = 1e9;
        for (std::size_t i = 0; i < names.size(); ++i) {
            const auto& nc = names[i];
            const Point ncenter = nc.name_box.center();
            const double dx = std::abs(static_cast<double>(pc.center.x - ncenter.x));
            if (dx > max_dx) continue;
            const double dy = static_cast<double>(pc.center.y - nc.name_box.bottom());
            if (dy < -static_cast<double>(nc.name_box.h) * 0.5 || dy > max_dy) continue;
            const double score = std::max(0.0, dy) + dx * 0.35;
            if (score < best_score) {
                best_score = score;
                best_idx = static_cast<int>(i);
            }
        }
        if (best_idx >= 0 && best_score < matched_price_dist[static_cast<std::size_t>(best_idx)]) {
            matched_prices[static_cast<std::size_t>(best_idx)] = pc.price;
            matched_price_dist[static_cast<std::size_t>(best_idx)] = best_score;
        }
    }

    const int pad = static_cast<int>(std::lround(14.0 * s));
    std::vector<ShopScannedItem> out;
    out.reserve(names.size());
    for (std::size_t i = 0; i < names.size(); ++i) {
        const auto& nc = names[i];
        const Rect check_box{
            nc.est_card.x - pad,
            nc.est_card.y - pad,
            nc.est_card.w + 2 * pad,
            nc.est_card.h + 2 * pad,
        };
        bool sold_out = false;
        for (const OcrHit* sh : sold_out_hits) {
            if (rect_contains_pt(check_box, sh->box.center())) {
                sold_out = true;
                break;
            }
        }
        if (!sold_out && !frame_bgr.empty()) {
            sold_out = ShopVision::is_card_visually_sold_out(frame_bgr, nc.est_card, mapper);
        }
        out.push_back(ShopScannedItem{
            nc.cleaned_name,
            tab,
            matched_prices[i],
            sold_out,
        });
    }
    return out;
}

std::optional<ShopScannedItem> parse_shop_detail_pane_from_ocr(
    const std::vector<OcrHit>& detail_ocr_hits,
    ShopTab tab,
    const ShopProfile* profile) {
    if (detail_ocr_hits.empty()) return std::nullopt;

    bool has_detail_anchor = false;
    std::optional<int> detail_price;
    bool detail_sold_out = false;

    std::vector<const OcrHit*> name_candidates;
    for (const auto& h : detail_ocr_hits) {
        if (h.box.empty() || !std::isfinite(h.score) || h.score < 0.45) continue;
        if (is_shop_forbidden_modal_text(h.text, profile)) {
            return std::nullopt;
        }
        const std::string norm = normalize_shop_text(h.text);
        if (is_shop_sold_out_text(h.text, profile)) {
            detail_sold_out = true;
            has_detail_anchor = true;
            continue;
        }
        if (norm.find("售价") != std::string::npos ||
            norm.find("价格") != std::string::npos ||
            norm.find("单价") != std::string::npos ||
            norm.find("限购") != std::string::npos ||
            norm.find("持有") != std::string::npos) {
            has_detail_anchor = true;
        }
        if (const auto p = parse_card_price_text(h.text); p.has_value() && !detail_price.has_value()) {
            detail_price = *p;
            continue;
        }
        if (!has_sentence_punctuation(h.text) && is_valid_shop_scan_item_name(h.text, profile)) {
            name_candidates.push_back(&h);
        }
    }

    if (!has_detail_anchor || name_candidates.empty()) {
        return std::nullopt;
    }

    // 详情栏顶部（y 最小）的合法名称行即为商品标题。
    std::sort(name_candidates.begin(), name_candidates.end(),
              [](const OcrHit* a, const OcrHit* b) { return a->box.y < b->box.y; });
    const std::string cleaned = sanitize_shop_scan_item_name(name_candidates.front()->text);
    if (cleaned.empty()) return std::nullopt;

    return ShopScannedItem{cleaned, tab, detail_price, detail_sold_out};
}

// ============================================================================
// Prefix Pruning & Deduplication
// ============================================================================

std::vector<ShopScannedItem> finalize_shop_scanned_items(
    const std::vector<ShopScannedItem>& raw_items) {
    struct Entry {
        ShopScannedItem item;
        std::string norm_name;
    };

    std::vector<Entry> deduped;
    std::unordered_map<std::string, std::size_t> index_by_key;

    for (const auto& raw : raw_items) {
        const std::string cleaned = sanitize_shop_scan_item_name(raw.name);
        const std::string norm = normalize_shop_text(cleaned);
        if (cleaned.empty() || norm.empty()) continue;

        const std::string key = std::string(shop_tab_to_id(raw.tab)) + ":" + norm;
        const auto it = index_by_key.find(key);
        if (it == index_by_key.end()) {
            index_by_key.emplace(key, deduped.size());
            ShopScannedItem copy = raw;
            copy.name = cleaned;
            deduped.push_back({std::move(copy), norm});
        } else {
            auto& dst = deduped[it->second].item;
            if (!dst.price.has_value() && raw.price.has_value()) {
                dst.price = raw.price;
            }
            if (raw.sold_out) {
                dst.sold_out = true;
            }
        }
    }

    // 裁剪同页签内的截断短前缀残名（>=3 码点且无不同价格冲突，例如「殿黄恐龙」vs「殿黄恐龙睡衣」；
    // 保留 1~2 字合法独立短名如「肉」与「肉松」共存）。
    std::vector<ShopScannedItem> out;
    out.reserve(deduped.size());
    for (std::size_t i = 0; i < deduped.size(); ++i) {
        const auto& cur = deduped[i];
        const std::size_t cp_len = common::utf8_codepoint_count(cur.norm_name);
        bool shadowed_by_longer = false;
        if (cp_len >= 3u) {
            for (std::size_t j = 0; j < deduped.size(); ++j) {
                if (i == j) continue;
                const auto& other = deduped[j];
                if (other.item.tab != cur.item.tab) continue;
                if (other.norm_name.size() <= cur.norm_name.size()) continue;
                if (other.norm_name.rfind(cur.norm_name, 0) != 0) continue;
                const bool price_compatible =
                    !cur.item.price.has_value() ||
                    !other.item.price.has_value() ||
                    *cur.item.price == *other.item.price;
                if (price_compatible) {
                    shadowed_by_longer = true;
                    break;
                }
            }
        }
        if (!shadowed_by_longer) {
            out.push_back(cur.item);
        }
    }
    return out;
}

// ============================================================================
// Structured Event Serialization & Emission
// ============================================================================

JsonValue build_shop_item_scan_event_json(const ShopItemScanResult& result) {
    JsonValue tabs_arr = JsonValue::array();
    for (ShopTab t : result.tabs_scanned) {
        tabs_arr.push_back(std::string(shop_tab_to_id(t)));
    }

    JsonValue items_arr = JsonValue::array();
    for (const auto& item : result.items) {
        JsonValue entry = JsonValue::object();
        entry.set("name", item.name);
        entry.set("tab", std::string(shop_tab_to_id(item.tab)));
        entry.set("price", item.price.has_value() ? JsonValue(*item.price) : JsonValue(nullptr));
        entry.set("sold_out", item.sold_out);
        items_arr.push_back(std::move(entry));
    }

    JsonValue obj = JsonValue::object();
    obj.set("event", std::string(kShopItemScanEventName));
    obj.set("phase", std::string(kShopItemScanEventName));
    obj.set("task", "PetitShopItemScan");
    obj.set("schema_version", kShopItemScanSchemaVersion);
    obj.set("day_key", result.day_key);
    obj.set("auto_publish_draft", result.auto_publish_draft);
    obj.set("tabs_scanned", std::move(tabs_arr));
    obj.set("items", std::move(items_arr));
    obj.set("truncated", result.truncated);
    return obj;
}

void emit_shop_item_scan_event(TaskContext& ctx, const ShopItemScanResult& result) {
    detail::emit_metric_json(ctx, build_shop_item_scan_event_json(result));
}

// ============================================================================
// Main Runner
// ============================================================================

ShopItemScanResult run_shop_item_scan(TaskContext& ctx, const ShopItemScanConfig& cfg) {
    ShopItemScanResult res{};
    res.auto_publish_draft = cfg.auto_publish_draft;
    res.day_key = cfg.day_key_override.empty() ? current_shop_day_key() : cfg.day_key_override;

    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.stop_reason = "missing_dependencies";
        res.message = "格连商店物品识别缺少必要运行依赖";
        return res;
    }
    if (ctx.ocr == nullptr) {
        res.ok = false;
        res.stop_reason = "ocr_unavailable";
        res.message = "格连商店物品识别依赖 PP-OCR，但当前未初始化 OCR 引擎";
        return res;
    }

    const ShopProfile profile = ShopProfile::load(ctx.resolver);

    auto cap0 = ctx.frames->capture();
    if (!cap0.ok() || cap0.value.empty()) {
        res.ok = false;
        res.stop_reason = "capture_failed";
        res.message = "截屏失败: " + cap0.error;
        return res;
    }
    Image cur_frame = std::move(cap0.value);

    // 1. 首帧安全门：购买弹窗 / 付费禁词 / 格连出售页立即零点击中止。
    if (!check_frame_safety(ctx, cur_frame.view(), profile, res.stop_reason, res.message)) {
        res.ok = false;
        detail::emit_warn(ctx, res.message);
        return res;
    }

    // 2. 确认当前处于格连商店货架页面且页签栏可见（非商店页优雅失败，绝不盲点）。
    std::vector<ShopTabDetection> visible_tabs;
    if (!detail::shop::has_shop_ui_visible(ctx, cur_frame.view(), &visible_tabs, &profile) ||
        visible_tabs.empty()) {
        res.ok = false;
        res.stop_reason = "shop_not_open";
        res.message = "未检测到格连商店货架页面，请先打开格连商店后再运行识别（未执行任何点击）";
        detail::emit_warn(ctx, res.message);
        return res;
    }

    const std::vector<ShopTab> plan_tabs = resolve_scan_plan(cfg);
    const int max_scrolls = std::clamp(cfg.max_scroll_steps_per_tab, 0, 20);
    const int max_items = std::clamp(cfg.max_items, 1, 500);

    detail::emit_info(ctx, "格连商店物品识别启动（只读模式，草稿同步=" +
                               std::string(cfg.auto_publish_draft ? "开" : "关") +
                               "，窗口日=" + res.day_key + "）");

    std::vector<ShopScannedItem> collected;
    std::set<std::string> unique_keys;
    bool hit_item_cap = false;
    bool fatal_abort = false;

    const Rect detail_roi = detail::map_720(
        *ctx.mapper,
        static_cast<double>(kDetailPaneRoi720.x),
        static_cast<double>(kDetailPaneRoi720.y),
        static_cast<double>(kDetailPaneRoi720.w),
        static_cast<double>(kDetailPaneRoi720.h));

    auto collect_current_viewport = [&](ShopTab active_tab, const ImageView& fv) -> std::vector<ShopScannedItem> {
        const Rect groi = ShopVision::grid_roi(*ctx.mapper, &profile);
        const auto grid_hits = detail::ocr_roi(ctx, fv, groi);
        auto page_items = parse_shop_grid_items_from_ocr(fv, grid_hits, active_tab, *ctx.mapper, &profile);

        const Rect clamped_detail = detail_roi.clamped(fv.width(), fv.height());
        if (!clamped_detail.empty()) {
            const auto detail_hits = detail::ocr_roi(ctx, fv, clamped_detail);
            if (auto det = parse_shop_detail_pane_from_ocr(detail_hits, active_tab, &profile);
                det.has_value()) {
                page_items.push_back(std::move(*det));
            }
        }

        for (const auto& item : page_items) {
            const std::string key =
                std::string(shop_tab_to_id(item.tab)) + ":" + normalize_shop_text(item.name);
            if (unique_keys.find(key) == unique_keys.end()) {
                if (static_cast<int>(unique_keys.size()) >= max_items) {
                    hit_item_cap = true;
                    res.truncated = true;
                    break;
                }
                unique_keys.insert(key);
            }
            collected.push_back(item);
        }
        return page_items;
    };

    for (ShopTab target_tab : plan_tabs) {
        if (ctx.should_stop()) {
            res.stopped = true;
            res.truncated = true;
            res.stop_reason = "stopped";
            break;
        }
        if (hit_item_cap) {
            break;
        }

        const bool has_tab = std::any_of(
            visible_tabs.begin(), visible_tabs.end(),
            [target_tab](const ShopTabDetection& td) { return td.tab == target_tab; });
        if (!has_tab) {
            continue;
        }

        const EnsureScanTabStatus tab_status = ensure_scan_tab(
            ctx, target_tab, cur_frame, visible_tabs, profile, cfg.tab_settle_s,
            res.stop_reason, res.message);
        if (tab_status == EnsureScanTabStatus::SafetyAbort) {
            fatal_abort = true;
            break;
        }
        if (tab_status != EnsureScanTabStatus::Ready) {
            if (ctx.should_stop()) {
                res.stopped = true;
                res.truncated = true;
                res.stop_reason = "stopped";
                break;
            }
            detail::emit_warn(ctx, std::string("未能切换到商店页签「") + shop_tab_to_cn(target_tab) + "」，已跳过");
            continue;
        }

        if (!check_frame_safety(ctx, cur_frame.view(), profile, res.stop_reason, res.message)) {
            fatal_abort = true;
            break;
        }

        res.tabs_scanned.push_back(target_tab);

        auto first_page = collect_current_viewport(target_tab, cur_frame.view());
        if (hit_item_cap) {
            break;
        }

        Image prev_sig = ShopVision::compute_grid_signature(cur_frame.view(), *ctx.mapper, &profile);
        std::string prev_fp = build_page_fingerprint(first_page);
        int same_fp_streak = 0;
        bool reached_bottom = (max_scrolls == 0);

        for (int step = 0; step < max_scrolls && !ctx.should_stop() && !hit_item_cap; ++step) {
            if (!scroll_scan_grid_down(ctx, profile, cfg.scroll_settle_s)) {
                res.truncated = true;
                break;
            }
            auto next_cap = ctx.frames->capture();
            if (!next_cap.ok() || next_cap.value.empty()) {
                res.ok = false;
                res.stop_reason = "capture_failed";
                res.message = "翻页后截屏失败: " + next_cap.error;
                fatal_abort = true;
                break;
            }
            cur_frame = std::move(next_cap.value);

            if (!check_frame_safety(ctx, cur_frame.view(), profile, res.stop_reason, res.message)) {
                fatal_abort = true;
                break;
            }
            const bool shop_ui_visible =
                detail::shop::has_shop_ui_visible(ctx, cur_frame.view(), &visible_tabs, &profile);
            if (!shop_ui_visible || visible_tabs.empty()) {
                // 页签栏消失时额外复核正文/详情区出售特征与安全门，防止出售页顶栏仍含「格连商店」漏检。
                const auto hdr_hits =
                    detail::ocr_roi(ctx, cur_frame.view(), ShopVision::header_roi(*ctx.mapper, &profile));
                std::vector<OcrHit> body_hits =
                    detail::ocr_roi(ctx, cur_frame.view(), ShopVision::grid_roi(*ctx.mapper, &profile));
                const Rect clamped_detail = detail_roi.clamped(cur_frame.width(), cur_frame.height());
                if (!clamped_detail.empty()) {
                    const auto det_hits = detail::ocr_roi(ctx, cur_frame.view(), clamped_detail);
                    body_hits.insert(body_hits.end(), det_hits.begin(), det_hits.end());
                }
                if (is_shop_sell_page_hits(hdr_hits, body_hits)) {
                    res.stop_reason = "shop_sell_page_guard";
                    res.message = "翻页后页签栏消失且检测到格连出售页面特征，已零点击安全中止扫描";
                    fatal_abort = true;
                    break;
                }
                if (!check_frame_safety(ctx, cur_frame.view(), profile, res.stop_reason, res.message)) {
                    fatal_abort = true;
                    break;
                }
                res.truncated = true;
                detail::emit_warn(ctx, "翻页后已离开格连商店页面，安全结束当前页签扫描");
                break;
            }

            Image next_sig = ShopVision::compute_grid_signature(cur_frame.view(), *ctx.mapper, &profile);
            if (ShopVision::is_same_grid_signature(prev_sig.view(), next_sig.view())) {
                reached_bottom = true;
                break;
            }
            prev_sig = std::move(next_sig);

            auto page_items = collect_current_viewport(target_tab, cur_frame.view());
            const std::string next_fp = build_page_fingerprint(page_items);
            if (!next_fp.empty() && next_fp == prev_fp) {
                if (++same_fp_streak >= 2) {
                    reached_bottom = true;
                    break;
                }
            } else {
                same_fp_streak = 0;
                prev_fp = next_fp;
            }
        }

        if (fatal_abort) {
            break;
        }
        if (ctx.should_stop()) {
            res.stopped = true;
            res.truncated = true;
            res.stop_reason = "stopped";
            break;
        }
        if (!reached_bottom && max_scrolls > 0 && !hit_item_cap) {
            res.truncated = true;
        }
    }

    if (fatal_abort) {
        res.ok = false;
        if (!res.message.empty()) {
            detail::emit_warn(ctx, res.message);
        }
        return res;
    }

    if (res.tabs_scanned.empty() && !res.stopped) {
        res.ok = false;
        res.stop_reason = "no_matching_tabs";
        res.message = "当前商店页面未找到目标扫描页签，未执行盲点";
        detail::emit_warn(ctx, res.message);
        return res;
    }

    res.items = finalize_shop_scanned_items(collected);
    res.ok = !res.stopped;
    if (res.stop_reason.empty()) {
        res.stop_reason = res.truncated ? "truncated" : "completed";
    }

    // 只要至少扫描过 1 个页签，即发出结构化事件供宿主本地收集对照与发布草稿消费。
    if (!res.tabs_scanned.empty()) {
        emit_shop_item_scan_event(ctx, res);
    }

    res.message = res.ok
                      ? ("格连商店物品识别完成：已扫 " + std::to_string(res.tabs_scanned.size()) +
                         " 个页签，识别 " + std::to_string(res.items.size()) + " 件商品" +
                         (res.truncated ? "（已达翻页或数量上限截断）" : ""))
                      : ("格连商店物品识别已中止（已识别 " + std::to_string(res.items.size()) + " 件商品）");
    return res;
}

} // namespace petit
