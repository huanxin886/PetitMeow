#include "petit/shop_craft.hpp"
#include "petit/zh_text.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace petit {

namespace {

bool decode_next_utf8(std::string_view s, std::size_t& pos, std::uint32_t& out_cp) {
    if (pos >= s.size()) return false;
    const unsigned char c0 = static_cast<unsigned char>(s[pos]);
    if (c0 < 0x80u) {
        out_cp = c0;
        pos += 1;
        return true;
    }
    if ((c0 & 0xE0u) == 0xC0u && pos + 1 < s.size()) {
        const unsigned char c1 = static_cast<unsigned char>(s[pos + 1]);
        if ((c1 & 0xC0u) == 0x80u) {
            out_cp = ((c0 & 0x1Fu) << 6) | (c1 & 0x3Fu);
            pos += 2;
            return true;
        }
    }
    if ((c0 & 0xF0u) == 0xE0u && pos + 2 < s.size()) {
        const unsigned char c1 = static_cast<unsigned char>(s[pos + 1]);
        const unsigned char c2 = static_cast<unsigned char>(s[pos + 2]);
        if ((c1 & 0xC0u) == 0x80u && (c2 & 0xC0u) == 0x80u) {
            out_cp = ((c0 & 0x0Fu) << 12) | ((c1 & 0x3Fu) << 6) | (c2 & 0x3Fu);
            pos += 3;
            return true;
        }
    }
    if ((c0 & 0xF8u) == 0xF0u && pos + 3 < s.size()) {
        const unsigned char c1 = static_cast<unsigned char>(s[pos + 1]);
        const unsigned char c2 = static_cast<unsigned char>(s[pos + 2]);
        const unsigned char c3 = static_cast<unsigned char>(s[pos + 3]);
        if ((c1 & 0xC0u) == 0x80u && (c2 & 0xC0u) == 0x80u && (c3 & 0xC0u) == 0x80u) {
            out_cp = ((c0 & 0x07u) << 18) | ((c1 & 0x3Fu) << 12) | ((c2 & 0x3Fu) << 6) | (c3 & 0x3Fu);
            pos += 4;
            return true;
        }
    }
    pos += 1;
    out_cp = 0;
    return true;
}

void append_utf8(std::string& out, std::uint32_t cp) {
    if (cp == 0) return;
    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

std::vector<std::uint32_t> to_codepoints(std::string_view s) {
    std::vector<std::uint32_t> cps;
    cps.reserve(s.size());
    std::size_t pos = 0;
    std::uint32_t cp = 0;
    while (decode_next_utf8(s, pos, cp)) {
        if (cp != 0) cps.push_back(cp);
    }
    return cps;
}

bool is_ignorable_shop_punct(std::uint32_t cp) {
    if (cp <= 0x20u || cp == 0x7Fu) return true;
    switch (cp) {
    case ':': case ';': case ',': case '.': case '!': case '?':
    case '[': case ']': case '(': case ')': case '{': case '}':
    case '-': case '_': case '\'': case '"': case '`': case '~':
    case 0x00B7u: // ·
    case 0x2022u: // •
    case 0x3000u: // 全角空格
    case 0x3001u: // 、
    case 0x3002u: // 。
    case 0x300Cu: case 0x300Du: // 「」
    case 0x300Eu: case 0x300Fu: // 『』
    case 0x3010u: case 0x3011u: // 【】
    case 0xFF01u: case 0xFF08u: case 0xFF09u: case 0xFF0Cu:
    case 0xFF1Au: case 0xFF1Bu: case 0xFF1Fu:
        return true;
    default:
        return false;
    }
}

// 繁简与移动端 PP-OCR 常见异体字折叠（委托给统一 zh_text 码点映射表）。
std::uint32_t fold_trad_to_simp(std::uint32_t cp) {
    if (cp >= 'A' && cp <= 'Z') {
        return cp - 'A' + 'a';
    }
    return to_simplified_codepoint(cp);
}

std::string canonical_grocery_alias(std::string_view norm) {
    if (norm == "meat") return "肉";
    if (norm == "egg") return "蛋";
    if (norm == "milk") return "奶";
    return std::string(norm);
}

bool contains_casefold(std::string_view hay, std::string_view needle) {
    if (needle.empty()) return false;
    std::string h;
    h.reserve(hay.size());
    for (char c : hay) {
        h.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    std::string n;
    n.reserve(needle.size());
    for (char c : needle) {
        n.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return h.find(n) != std::string::npos;
}

bool is_pure_stock_or_price_label(std::string_view norm) {
    if (norm.empty()) return true;
    int digits = 0;
    for (unsigned char c : norm) {
        if (c >= '0' && c <= '9') {
            ++digits;
        } else if (c == 'x' || c == '*' || c == ',' || c == '/' || c == '+') {
            continue;
        } else {
            return false;
        }
    }
    return digits > 0;
}

Rect map_720(const CoordMapper& mapper, double x, double y, double w, double h) {
    return mapper.map_roi({Anchor::TopLeft, x, y, w, h});
}

Point map_pt_720(const CoordMapper& mapper, double x, double y) {
    return mapper.map_point({Anchor::TopLeft, x, y});
}

bool rect_contains(const Rect& r, const Point& p) {
    return !r.empty() && p.x >= r.x && p.x < r.right() && p.y >= r.y && p.y < r.bottom();
}

} // namespace

// ============================================================================
// ShopTab & Text Matching Helpers
// ============================================================================

ShopTab parse_shop_tab(std::string_view raw) {
    const std::string n = normalize_shop_text(raw);
    if (n.empty() || n == "all" || n == "全部" || n == "全部页签" || n == "auto") {
        return ShopTab::All;
    }
    if (n == "memo" || n == "wishlist" || n.find("备忘") != std::string::npos) {
        return ShopTab::Memo;
    }
    if (n == "groceries" || n == "grocery" || n == "sundries" || n == "general" ||
        n.find("杂货") != std::string::npos) {
        return ShopTab::Groceries;
    }
    if (n == "garden" || n == "gardening" || n.find("园艺") != std::string::npos ||
        n.find("缤纷") != std::string::npos) {
        return ShopTab::Garden;
    }
    if (n == "fashion" || n == "furniture" || n == "home" ||
        n.find("服饰") != std::string::npos || n.find("家居") != std::string::npos) {
        return ShopTab::Fashion;
    }
    return ShopTab::All;
}

const char* shop_tab_to_id(ShopTab tab) {
    switch (tab) {
    case ShopTab::All: return "all";
    case ShopTab::Memo: return "memo";
    case ShopTab::Groceries: return "groceries";
    case ShopTab::Garden: return "garden";
    case ShopTab::Fashion: return "fashion";
    }
    return "all";
}

const char* shop_tab_to_cn(ShopTab tab) {
    switch (tab) {
    case ShopTab::All: return "全部页签";
    case ShopTab::Memo: return "备忘所需";
    case ShopTab::Groceries: return "杂货小物";
    case ShopTab::Garden: return "缤纷园艺";
    case ShopTab::Fashion: return "服饰家居";
    }
    return "全部页签";
}

std::string normalize_shop_text(std::string_view raw) {
    const std::string normalized = normalize_zh_recipe_name(raw);
    std::string out;
    out.reserve(normalized.size());
    std::size_t pos = 0;
    std::uint32_t cp = 0;
    while (decode_next_utf8(normalized, pos, cp)) {
        if (cp == 0 || is_ignorable_shop_punct(cp)) {
            continue;
        }
        append_utf8(out, fold_trad_to_simp(cp));
    }
    return out;
}

int utf8_edit_distance(std::string_view a, std::string_view b) {
    const auto va = to_codepoints(a);
    const auto vb = to_codepoints(b);
    const std::size_t n = va.size();
    const std::size_t m = vb.size();
    if (n == 0) return static_cast<int>(m);
    if (m == 0) return static_cast<int>(n);

    std::vector<int> prev(m + 1), cur(m + 1);
    for (std::size_t j = 0; j <= m; ++j) prev[j] = static_cast<int>(j);
    for (std::size_t i = 1; i <= n; ++i) {
        cur[0] = static_cast<int>(i);
        for (std::size_t j = 1; j <= m; ++j) {
            const int cost = (va[i - 1] == vb[j - 1]) ? 0 : 1;
            cur[j] = std::min({prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + cost});
        }
        std::swap(prev, cur);
    }
    return prev[m];
}

double score_shop_item_name_match(std::string_view ocr_text, std::string_view target_name) {
    const std::string no = canonical_grocery_alias(normalize_shop_text(ocr_text));
    const std::string nt = canonical_grocery_alias(normalize_shop_text(target_name));
    if (no.empty() || nt.empty() || is_pure_stock_or_price_label(no)) {
        return 0.0;
    }
    if (no == nt) {
        return 1.0;
    }

    const auto cpo = to_codepoints(no);
    const auto cpt = to_codepoints(nt);
    // 1~2 字短商品名（如 肉/蛋/奶）严禁模糊/子串匹配，避免把「肉松/蛋挞」误认成基础食材。
    if (cpt.size() < 3 || cpo.size() < 3) {
        return 0.0;
    }
    const int len_diff = std::abs(static_cast<int>(cpo.size()) - static_cast<int>(cpt.size()));
    if (len_diff > 1) {
        return 0.0;
    }
    const int dist = utf8_edit_distance(no, nt);
    if (dist == 1) {
        return 0.85;
    }
    return 0.0;
}

bool shop_item_name_matches(std::string_view ocr_text, std::string_view target_name) {
    return score_shop_item_name_match(ocr_text, target_name) >= 0.80;
}

bool shop_item_name_exact_matches(std::string_view ocr_text, std::string_view target_name) {
    const std::string no = canonical_grocery_alias(normalize_shop_text(ocr_text));
    const std::string nt = canonical_grocery_alias(normalize_shop_text(target_name));
    if (no.empty() || nt.empty() || is_pure_stock_or_price_label(no)) {
        return false;
    }
    return no == nt;
}

std::optional<int> parse_shop_price_or_coin(std::string_view raw) {
    std::string digits;
    bool in_num = false;
    for (char c : raw) {
        if (c >= '0' && c <= '9') {
            digits.push_back(c);
            in_num = true;
        } else if (in_num && (c == ',' || c == ' ')) {
            continue;
        } else if (in_num) {
            break;
        }
    }
    if (digits.empty() || digits.size() > 9) {
        return std::nullopt;
    }
    try {
        return std::stoi(digits);
    } catch (...) {
        return std::nullopt;
    }
}

bool is_shop_sold_out_text(std::string_view raw) {
    static constexpr std::array<std::string_view, 10> kSoldOut = {
        "售罄", "已售罄", "售完", "已售完", "已购完", "缺货", "库存不足", "已达上限", "sold out", "soldout",
    };
    for (auto kw : kSoldOut) {
        if (contains_casefold(raw, kw)) return true;
    }
    const std::string n = normalize_shop_text(raw);
    if (n.rfind("0/", 0) == 0) return true;
    return false;
}

bool is_shop_insufficient_text(std::string_view raw) {
    static constexpr std::array<std::string_view, 7> kInsuff = {
        "金币不足", "货币不足", "余额不足", "不足", "insufficient", "not enough", "cannot afford",
    };
    for (auto kw : kInsuff) {
        if (contains_casefold(raw, kw)) return true;
    }
    return false;
}

bool is_shop_forbidden_modal_text(std::string_view raw) {
    static constexpr std::array<std::string_view, 23> kForbidden = {
        "充值", "兑换", "前往", "支付", "续费", "付款", "星钻", "星石",
        "点券", "结晶", "祈愿", "抽取", "解锁", "补足", "¥", "￥",
        "top up", "top-up", "recharge", "exchange", "convert", "payment", "subscribe",
    };
    for (auto kw : kForbidden) {
        if (contains_casefold(raw, kw)) return true;
    }
    return false;
}

ShopDialogueChoiceKind classify_shop_dialogue_choice(std::string_view raw) {
    const std::string n = normalize_shop_text(raw);
    if (n.empty()) return ShopDialogueChoiceKind::Other;

    // 严禁项优先于买东西/子菜单分支，防止"我想卖东西"/"下次再买"/"购买礼包"等短语误触。
    static constexpr std::array<std::string_view, 45> kForbidden = {
        "卖", "出售", "收购", "回收", "变卖", "售出", "卖掉", "换购", "回购", "交易", "寄售",
        "菜价", "菜市", "补签", "充值", "兑换", "付费", "续费", "订阅", "礼包", "商城",
        "抽卡", "许愿", "扭蛋", "删除", "丢弃", "分解", "销毁",
        "赠送", "送礼", "聊天", "聊聊", "闲聊", "没事", "再见", "回见",
        "离开", "取消", "先不", "晚点", "下次", "拍照", "搬家", "改造", "扩建",
    };
    for (const auto kw : kForbidden) {
        if (n.find(kw) != std::string::npos) {
            return ShopDialogueChoiceKind::Forbidden;
        }
    }

    static constexpr std::array<std::string_view, 13> kShop = {
        "我想买东西", "买东西", "买点什么", "我想买点", "看看商品", "逛逛商店",
        "购买商品", "格连商店", "杂货商店", "杂货小物", "商店", "逛街", "购买",
    };
    for (const auto kw : kShop) {
        if (n.find(kw) != std::string::npos) {
            return ShopDialogueChoiceKind::Shop;
        }
    }

    static constexpr std::array<std::string_view, 6> kSubmenu = {
        "找你有点事", "有点事找你", "有事找你", "找你有事", "有事想找你", "有点事",
    };
    for (const auto kw : kSubmenu) {
        if (n.find(kw) != std::string::npos) {
            return ShopDialogueChoiceKind::Submenu;
        }
    }

    return ShopDialogueChoiceKind::Other;
}

bool is_shop_overworld_hud_text(std::string_view raw) {
    const std::string n = normalize_shop_text(raw);
    if (n.empty()) return false;
    return n.find("活动中心") != std::string::npos ||
           n.find("络米足迹") != std::string::npos ||
           n.find("背包") != std::string::npos;
}

// ============================================================================
// ShopVision
// ============================================================================

Rect ShopVision::tabs_bar_roi(const CoordMapper& mapper) {
    // 实机 720P 顶栏页签区 [470,84,760,66]，严格封顶 y<=152 避开 y=161 卡片顶边。
    return map_720(mapper, 450.0, 76.0, 800.0, 76.0);
}

Rect ShopVision::header_roi(const CoordMapper& mapper) {
    // 实机 720P「格连商店」[66,29,109,40]。
    return map_720(mapper, 20.0, 15.0, 260.0, 68.0);
}

Rect ShopVision::coin_balance_roi(const CoordMapper& mapper) {
    // 实机 720P 金币数字 [1059,30,61,35]。
    return map_720(mapper, 980.0, 16.0, 200.0, 62.0);
}

Rect ShopVision::grid_roi(const CoordMapper& mapper) {
    // 实机 720P 4 列货架视口 [485,138,735,580]。
    return map_720(mapper, 485.0, 138.0, 735.0, 580.0);
}

Rect ShopVision::goodbye_choices_roi(const CoordMapper& mapper) {
    // 实机 720P 格连 5 选项菜单（含「下次再来……」[898,359,182,55]）。
    return map_720(mapper, 820.0, 95.0, 420.0, 425.0);
}

Point ShopVision::shop_close_x_point(const CoordMapper& mapper) {
    // 实机 720P 右上角商店关闭 X (1219, 46)。
    return mapper.map_point({Anchor::TopRight, -61.0, 46.0});
}

Point ShopVision::dialogue_advance_point(const CoordMapper& mapper) {
    // 实机 720P 推进格连告别对话安全点 (640, 580)。
    return mapper.map_point({Anchor::BottomCenter, 0.0, -140.0});
}

Point ShopVision::goodbye_option_point(const CoordMapper& mapper) {
    // 实机 720P「下次再来……」中心 (985, 386)。
    return map_pt_720(mapper, 985.0, 386.0);
}

Point ShopVision::reward_dismiss_point(const CoordMapper& mapper) {
    // 安全底部空白关闭点 (640, 675)。
    return mapper.map_point({Anchor::BottomCenter, 0.0, -45.0});
}

std::optional<ShopTab> ShopVision::match_tab_label(std::string_view ocr_text) {
    const std::string n = normalize_shop_text(ocr_text);
    if (n.empty()) return std::nullopt;
    if (n.find("备忘") != std::string::npos || n == "memo" || n == "wishlist") {
        return ShopTab::Memo;
    }
    if (n.find("杂货") != std::string::npos || n == "groceries" || n == "sundries" || n == "general") {
        return ShopTab::Groceries;
    }
    if (n.find("园艺") != std::string::npos || n.find("缤纷") != std::string::npos ||
        n == "garden" || n == "gardening") {
        return ShopTab::Garden;
    }
    if (n.find("服饰") != std::string::npos || n.find("家居") != std::string::npos ||
        n == "fashion" || n == "furniture") {
        return ShopTab::Fashion;
    }
    return std::nullopt;
}

bool ShopVision::is_tab_underlined(const ImageView& frame_bgr,
                                   const Rect& tab_box,
                                   const CoordMapper& mapper,
                                   double* out_max_row,
                                   double* out_mean) {
    if (out_max_row != nullptr) *out_max_row = 0.0;
    if (out_mean != nullptr) *out_mean = 0.0;
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || tab_box.empty()) {
        return false;
    }

    const double s = std::max(0.25, mapper.scale());
    const int pad_x = static_cast<int>(std::lround(16.0 * s));
    const int dy_min = std::max(1, static_cast<int>(std::lround(kUnderlineDyMin720 * s)));
    const int dy_max = std::max(dy_min + 4, static_cast<int>(std::lround(kUnderlineDyMax720 * s)));
    const int y_cap = map_pt_720(mapper, 0.0, kUnderlineYCap720).y;

    const int ux0 = std::clamp(tab_box.x - pad_x, 0, frame_bgr.width() - 1);
    const int ux1 = std::clamp(tab_box.right() + pad_x, 0, frame_bgr.width());
    const int uy0 = std::clamp(tab_box.bottom() + dy_min, 0, frame_bgr.height());
    const int uy1 = std::clamp(std::min(tab_box.bottom() + dy_max, y_cap), 0, frame_bgr.height());

    const int bw = ux1 - ux0;
    const int bh = uy1 - uy0;
    if (bw < 12 || bh < 4) {
        return false;
    }

    double max_row = 0.0;
    int total_bright = 0;
    for (int y = uy0; y < uy1; ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        int row_bright = 0;
        for (int x = ux0; x < ux1; ++x) {
            const std::uint8_t* p = row + x * frame_bgr.channels();
            const int b = p[0], g = p[1], r = p[2];
            if (r >= 225 && g >= 220 && b >= 185 && (r - b) <= 55) {
                ++row_bright;
            }
        }
        total_bright += row_bright;
        const double ratio = static_cast<double>(row_bright) / static_cast<double>(bw);
        if (ratio > max_row) max_row = ratio;
    }
    const double mean_all = static_cast<double>(total_bright) / static_cast<double>(bw * bh);
    if (out_max_row != nullptr) *out_max_row = max_row;
    if (out_mean != nullptr) *out_mean = mean_all;
    return max_row >= kUnderlineMaxRowMin && mean_all >= kUnderlineMeanMin;
}

std::vector<ShopTabDetection> ShopVision::detect_tabs(const ImageView& frame_bgr,
                                                      const std::vector<OcrHit>& tab_ocr_hits,
                                                      const CoordMapper& mapper) {
    std::vector<ShopTabDetection> out;
    for (const auto& h : tab_ocr_hits) {
        const auto tab = match_tab_label(h.text);
        if (!tab.has_value() || h.box.empty()) continue;

        double max_row = 0.0;
        double mean_all = 0.0;
        const bool active = is_tab_underlined(frame_bgr, h.box, mapper, &max_row, &mean_all);

        bool merged = false;
        for (auto& existing : out) {
            if (existing.tab == *tab) {
                if (mean_all > existing.underline_mean) {
                    existing.box = h.box;
                    existing.active = active;
                    existing.underline_max_row = max_row;
                    existing.underline_mean = mean_all;
                }
                merged = true;
                break;
            }
        }
        if (!merged) {
            out.push_back({*tab, h.box, active, max_row, mean_all});
        }
    }
    std::sort(out.begin(), out.end(), [](const ShopTabDetection& a, const ShopTabDetection& b) {
        return a.box.x < b.box.x;
    });
    return out;
}

bool ShopVision::is_card_visually_sold_out(const ImageView& frame_bgr,
                                           const Rect& estimated_card_box,
                                           const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || estimated_card_box.empty()) {
        return false;
    }
    const double s = std::max(0.25, mapper.scale());
    const int min_unclipped_y = map_pt_720(mapper, 0.0, 155.0).y;
    if (estimated_card_box.y < min_unclipped_y) {
        return false;
    }

    // 采样卡片顶部奶油边框带：正常在售卡片为高亮度奶油白 (BGR≈[223,243,253])；
    // 售罄态整卡覆灰压暗（边框亮度降到 ~90..150 且几乎无奶油亮像素），且不受深色服饰图标影响。
    const Rect border_strip{
        estimated_card_box.x + static_cast<int>(std::lround(14.0 * s)),
        estimated_card_box.y + static_cast<int>(std::lround(2.0 * s)),
        std::max(8, estimated_card_box.w - static_cast<int>(std::lround(28.0 * s))),
        std::max(4, static_cast<int>(std::lround(8.0 * s))),
    };
    const Rect clamped = border_strip.clamped(frame_bgr.width(), frame_bgr.height());
    if (clamped.empty()) return false;

    int total = 0;
    int cream_bright = 0;
    double gray_sum = 0.0;
    for (int y = clamped.y; y < clamped.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = clamped.x; x < clamped.right(); ++x) {
            const std::uint8_t* p = row + x * frame_bgr.channels();
            const int b = p[0], g = p[1], r = p[2];
            gray_sum += 0.114 * b + 0.587 * g + 0.299 * r;
            if (r >= 200 && g >= 200 && b >= 180) {
                ++cream_bright;
            }
            ++total;
        }
    }
    if (total <= 0) return false;
    const double mean_gray = gray_sum / static_cast<double>(total);
    const double cream_ratio = static_cast<double>(cream_bright) / static_cast<double>(total);
    // 低于 55 通常为纯黑测试合成底图，不误报售罄。
    return mean_gray >= 55.0 && mean_gray <= 165.0 && cream_ratio < 0.15;
}

std::optional<ShopCardHit> ShopVision::find_item_card_in_ocr(
    const ImageView& frame_bgr,
    const std::vector<OcrHit>& grid_ocr_hits,
    std::string_view target_name,
    const CoordMapper& mapper) {
    if (target_name.empty() || grid_ocr_hits.empty()) {
        return std::nullopt;
    }
    const double s = std::max(0.25, mapper.scale());
    const Rect groi = grid_roi(mapper).clamped(
        frame_bgr.empty() ? mapper.frame_width() : frame_bgr.width(),
        frame_bgr.empty() ? mapper.frame_height() : frame_bgr.height());

    std::optional<ShopCardHit> best;
    for (const auto& h : grid_ocr_hits) {
        if (h.box.empty()) continue;
        const double sc = score_shop_item_name_match(h.text, target_name);
        if (sc < 0.80) continue;

        const Point nc = h.box.center();
        const int click_x = std::clamp(nc.x + static_cast<int>(std::lround(kNameOcrToCardCenterDx720 * s)),
                                       groi.x + 8, std::max(groi.x + 8, groi.right() - 8));
        const int click_y = std::clamp(nc.y + static_cast<int>(std::lround(kNameOcrToCardCenterDy720 * s)),
                                       groi.y + 8, std::max(groi.y + 8, groi.bottom() - 8));

        const int cw = static_cast<int>(std::lround(169.0 * s));
        const int ch = static_cast<int>(std::lround(199.0 * s));
        const Rect est_card{click_x - cw / 2, click_y - ch / 2, cw, ch};

        bool sold_out = false;
        const int pad = static_cast<int>(std::lround(12.0 * s));
        const Rect check_box{est_card.x - pad, est_card.y - pad, est_card.w + 2 * pad, est_card.h + 2 * pad};
        for (const auto& oh : grid_ocr_hits) {
            if (!oh.box.empty() && rect_contains(check_box, oh.box.center()) && is_shop_sold_out_text(oh.text)) {
                sold_out = true;
                break;
            }
        }
        if (!sold_out && !frame_bgr.empty()) {
            sold_out = is_card_visually_sold_out(frame_bgr, est_card, mapper);
        }

        if (!best.has_value() || sc > best->score || (sc == best->score && !sold_out && best->sold_out)) {
            ShopCardHit hit{};
            hit.item_name = std::string(target_name);
            hit.matched_ocr_text = h.text;
            hit.name_box = h.box;
            hit.click_pt = {click_x, click_y};
            hit.estimated_card_box = est_card;
            hit.score = sc;
            hit.sold_out = sold_out;
            best = std::move(hit);
        }
    }
    return best;
}

Image ShopVision::compute_grid_signature(const ImageView& frame_bgr, const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return {};
    const Rect groi = grid_roi(mapper).clamped(frame_bgr.width(), frame_bgr.height());
    if (groi.empty()) return {};
    const Image gray = to_gray8(frame_bgr.subview(groi));
    return resize(gray.view(), 48, 36, InterpMode::Area);
}

bool ShopVision::is_same_grid_signature(const ImageView& a, const ImageView& b) {
    if (a.empty() || b.empty() || a.width() != b.width() || a.height() != b.height()) {
        return false;
    }
    return mean_absdiff_gray(a, b) < 3.5;
}

std::optional<Rect> ShopVision::find_cream_dialog_bbox(const ImageView& frame_bgr,
                                                       const CoordMapper& mapper,
                                                       int min_w_720,
                                                       int max_w_720,
                                                       int min_h_720,
                                                       int max_h_720) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return std::nullopt;
    }
    const double s = std::max(0.25, mapper.scale());
    const int min_w = std::max(80, static_cast<int>(std::lround(min_w_720 * s)));
    const int max_w = static_cast<int>(std::lround(max_w_720 * s));
    const int min_h = std::max(60, static_cast<int>(std::lround(min_h_720 * s)));
    const int max_h = static_cast<int>(std::lround(max_h_720 * s));

    Image mask(frame_bgr.width(), frame_bgr.height(), PixelFormat::Gray8, 0);
    for (int y = 0; y < frame_bgr.height(); ++y) {
        const std::uint8_t* brow = frame_bgr.row(y);
        std::uint8_t* mrow = mask.row(y);
        for (int x = 0; x < frame_bgr.width(); ++x) {
            const std::uint8_t* p = brow + x * frame_bgr.channels();
            const int b = p[0], g = p[1], r = p[2];
            if (b >= 195 && g >= 215 && r >= 218 &&
                std::abs(r - g) < 18 && (r - b) >= 6 && (r - b) <= 46) {
                mrow[x] = 255;
            }
        }
    }

    const auto comps = connected_components(mask.view());
    std::optional<Rect> best;
    int best_area = 0;
    for (const auto& c : comps) {
        if (c.w < min_w || c.w > max_w || c.h < min_h || c.h > max_h) continue;
        const double aspect = static_cast<double>(c.w) / static_cast<double>(std::max(1, c.h));
        if (aspect < 1.42 || aspect > 2.15) continue;
        if (c.area > best_area) {
            best_area = c.area;
            best = Rect{c.x, c.y, c.w, c.h};
        }
    }
    return best;
}

bool ShopVision::has_two_separated_buttons(const ImageView& frame_bgr, const Rect& bbox) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || bbox.empty()) return false;
    const int fh = frame_bgr.height();
    const int fw = frame_bgr.width();
    const int x0 = bbox.x, y0 = bbox.y, mw = bbox.w, mh = bbox.h;

    const std::array<Point, 2> btn_centers = {
        Point{static_cast<int>(std::lround(x0 + 0.311 * mw)), static_cast<int>(std::lround(y0 + 0.893 * mh))},
        Point{static_cast<int>(std::lround(x0 + 0.689 * mw)), static_cast<int>(std::lround(y0 + 0.893 * mh))},
    };
    const int hw = std::max(12, static_cast<int>(std::lround(0.08 * mw)));
    const int hh = std::max(8, static_cast<int>(std::lround(0.04 * mh)));
    for (const Point& c : btn_centers) {
        const Rect pr = Rect{c.x - hw, c.y - hh, 2 * hw, 2 * hh}.clamped(fw, fh);
        if (pr.empty()) return false;
        int dark = 0;
        const int total = pr.w * pr.h;
        for (int y = pr.y; y < pr.bottom(); ++y) {
            const std::uint8_t* row = frame_bgr.row(y);
            for (int x = pr.x; x < pr.right(); ++x) {
                const std::uint8_t* p = row + x * frame_bgr.channels();
                if (p[0] < 85 && p[1] < 85 && p[2] < 85) ++dark;
            }
        }
        if (static_cast<double>(dark) / static_cast<double>(total) < 0.45) {
            return false;
        }
    }

    // 校验左右双按钮之间的奶油色间隙，拒绝单颗宽按钮弹窗。
    const int gap_cx = static_cast<int>(std::lround(x0 + 0.50 * mw));
    const int gap_cy = static_cast<int>(std::lround(y0 + 0.893 * mh));
    const int ghw = std::max(3, static_cast<int>(std::lround(0.008 * mw)));
    const int ghh = std::max(8, static_cast<int>(std::lround(0.055 * mh)));
    const Rect gr = Rect{gap_cx - ghw, gap_cy - ghh, 2 * ghw, 2 * ghh}.clamped(fw, fh);
    if (gr.empty()) return false;
    for (int y = gr.y; y < gr.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        int bright_in_row = 0;
        for (int x = gr.x; x < gr.right(); ++x) {
            const std::uint8_t* p = row + x * frame_bgr.channels();
            if (std::min({p[0], p[1], p[2]}) >= 195) ++bright_in_row;
        }
        if (static_cast<double>(bright_in_row) / static_cast<double>(gr.w) < 0.75) {
            return false;
        }
    }
    return true;
}

bool ShopVision::has_header_wings(const ImageView& frame_bgr, const Rect& bbox) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || bbox.empty()) return false;
    const int fw = frame_bgr.width();
    const int x0 = bbox.x, y0 = bbox.y, mw = bbox.w, mh = bbox.h;
    const int hy0 = std::max(0, y0 - static_cast<int>(std::lround(0.095 * mh)));
    const int hy1 = std::max(0, y0 - 2);
    if (hy1 - hy0 < 8) return false;

    const std::array<std::pair<double, double>, 2> wings = {{{0.08, 0.32}, {0.68, 0.88}}};
    for (const auto& [rx0, rx1] : wings) {
        const int wx0 = std::clamp(static_cast<int>(std::lround(x0 + rx0 * mw)), 0, fw - 1);
        const int wx1 = std::clamp(static_cast<int>(std::lround(x0 + rx1 * mw)), 0, fw);
        if (wx1 - wx0 < 8) return false;
        int ok = 0;
        const int total = (hy1 - hy0) * (wx1 - wx0);
        for (int y = hy0; y < hy1; ++y) {
            const std::uint8_t* row = frame_bgr.row(y);
            for (int x = wx0; x < wx1; ++x) {
                const std::uint8_t* p = row + x * frame_bgr.channels();
                const int b = p[0], g = p[1], r = p[2];
                const int spread = std::max({r, g, b}) - std::min({r, g, b});
                if (b >= 30 && b <= 102 && g >= 30 && g <= 102 && r >= 30 && r <= 108 && spread <= 24) {
                    ++ok;
                }
            }
        }
        if (static_cast<double>(ok) / static_cast<double>(total) < 0.55) {
            return false;
        }
    }
    return true;
}

bool ShopVision::has_warm_preview_plate(const ImageView& frame_bgr, const Rect& bbox) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || bbox.empty()) return false;
    const int pcx = static_cast<int>(std::lround(bbox.x + 0.192 * bbox.w));
    const int pcy = static_cast<int>(std::lround(bbox.y + 0.409 * bbox.h));
    const int prx = std::max(16, static_cast<int>(std::lround(0.085 * bbox.w)));
    const int pry = std::max(16, static_cast<int>(std::lround(0.145 * bbox.h)));
    const Rect proi = Rect{pcx - prx, pcy - pry, 2 * prx, 2 * pry}.clamped(frame_bgr.width(), frame_bgr.height());
    if (proi.empty()) return false;

    // 移动端实机圆盘底色为暖米灰 BGR≈[173,193,198]（旧基线青蓝 teal_ratio=0，此处严禁使用 teal 门禁）。
    int warm_ok = 0;
    const int total = proi.w * proi.h;
    for (int y = proi.y; y < proi.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = proi.x; x < proi.right(); ++x) {
            const std::uint8_t* p = row + x * frame_bgr.channels();
            const int b = p[0], g = p[1], r = p[2];
            if (b >= 135 && b <= 215 && g >= 155 && g <= 225 && r >= 160 && r <= 230 &&
                std::abs(r - g) <= 20 && (r - b) >= -5 && (r - b) <= 40) {
                ++warm_ok;
            }
        }
    }
    return static_cast<double>(warm_ok) / static_cast<double>(total) >= 0.12;
}

std::optional<ShopPurchaseModal> ShopVision::detect_purchase_modal(const ImageView& frame_bgr,
                                                                   const CoordMapper& mapper) {
    const auto bbox_opt = find_cream_dialog_bbox(frame_bgr, mapper, 450, 1050, 260, 650);
    if (!bbox_opt.has_value()) {
        return std::nullopt;
    }
    const Rect bbox = *bbox_opt;
    const double aspect = static_cast<double>(bbox.w) / static_cast<double>(std::max(1, bbox.h));
    if (aspect < 1.45 || aspect > 2.02) {
        return std::nullopt;
    }
    if (!has_two_separated_buttons(frame_bgr, bbox)) {
        return std::nullopt;
    }
    if (!has_header_wings(frame_bgr, bbox)) {
        return std::nullopt;
    }

    const int fw = frame_bgr.width();
    const int fh = frame_bgr.height();
    const int x0 = bbox.x, y0 = bbox.y, mw = bbox.w, mh = bbox.h;
    const int header_h = static_cast<int>(std::lround(0.145 * mh));

    ShopPurchaseModal m{};
    m.cream_bbox = bbox;
    m.full_bbox = Rect{x0, std::max(0, y0 - header_h), mw, mh + header_h}.clamped(fw, fh);
    // 实机 1280x720 标定：滑块左端 (678,403)、右端 (849,403)（行程 171px）、[+] (893,404)。
    m.slider_left_xy = {static_cast<int>(std::lround(x0 + 0.556 * mw)),
                        static_cast<int>(std::lround(y0 + 0.546 * mh))};
    m.slider_right_xy = {static_cast<int>(std::lround(x0 + 0.806 * mw)),
                         static_cast<int>(std::lround(y0 + 0.546 * mh))};
    m.plus_btn_xy = {static_cast<int>(std::lround(x0 + 0.870 * mw)),
                     static_cast<int>(std::lround(y0 + 0.548 * mh))};
    m.cancel_xy = {static_cast<int>(std::lround(x0 + 0.311 * mw)),
                   static_cast<int>(std::lround(y0 + 0.893 * mh))};
    m.buy_xy = {static_cast<int>(std::lround(x0 + 0.689 * mw)),
                static_cast<int>(std::lround(y0 + 0.893 * mh))};
    m.header_roi = Rect{
        static_cast<int>(std::lround(x0 + 0.25 * mw)),
        std::max(0, y0 - header_h),
        static_cast<int>(std::lround(0.50 * mw)),
        header_h + 6,
    }.clamped(fw, fh);
    m.title_roi = Rect{
        static_cast<int>(std::lround(x0 + 0.34 * mw)),
        static_cast<int>(std::lround(y0 + 0.02 * mh)),
        static_cast<int>(std::lround(0.54 * mw)),
        static_cast<int>(std::lround(0.22 * mh)),
    }.clamped(fw, fh);
    m.total_cost_roi = Rect{
        static_cast<int>(std::lround(x0 + 0.54 * mw)),
        static_cast<int>(std::lround(y0 + 0.62 * mh)),
        static_cast<int>(std::lround(0.42 * mw)),
        static_cast<int>(std::lround(0.18 * mh)),
    }.clamped(fw, fh);
    m.cancel_btn_roi = Rect{
        static_cast<int>(std::lround(x0 + 0.13 * mw)),
        static_cast<int>(std::lround(y0 + 0.81 * mh)),
        static_cast<int>(std::lround(0.36 * mw)),
        static_cast<int>(std::lround(0.17 * mh)),
    }.clamped(fw, fh);
    m.buy_btn_roi = Rect{
        static_cast<int>(std::lround(x0 + 0.51 * mw)),
        static_cast<int>(std::lround(y0 + 0.81 * mh)),
        static_cast<int>(std::lround(0.36 * mw)),
        static_cast<int>(std::lround(0.17 * mh)),
    }.clamped(fw, fh);
    m.warm_plate_detected = has_warm_preview_plate(frame_bgr, bbox);
    return m;
}

std::optional<Point> ShopVision::detect_unexpected_dialog_cancel(const ImageView& frame_bgr,
                                                                 const CoordMapper& mapper) {
    const auto bbox_opt = find_cream_dialog_bbox(frame_bgr, mapper, 380, 1080, 200, 650);
    if (!bbox_opt.has_value()) {
        return std::nullopt;
    }
    const Rect bbox = *bbox_opt;
    if (has_two_separated_buttons(frame_bgr, bbox)) {
        return Point{
            static_cast<int>(std::lround(bbox.x + 0.311 * bbox.w)),
            static_cast<int>(std::lround(bbox.y + 0.893 * bbox.h)),
        };
    }
    return Point{-1, -1};
}

bool ShopVision::has_red_insufficient_price(const ImageView& frame_bgr, const Rect& total_cost_roi) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || total_cost_roi.empty()) {
        return false;
    }
    const Rect r = total_cost_roi.clamped(frame_bgr.width(), frame_bgr.height());
    if (r.empty()) return false;
    int red_px = 0;
    const int total = r.w * r.h;
    for (int y = r.y; y < r.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = r.x; x < r.right(); ++x) {
            const std::uint8_t* p = row + x * frame_bgr.channels();
            const int b = p[0], g = p[1], red = p[2];
            if (red >= 175 && (red - g) >= 55 && (red - b) >= 55) {
                ++red_px;
            }
        }
    }
    return static_cast<double>(red_px) / static_cast<double>(total) >= 0.012;
}

ShopModalValidation ShopVision::validate_modal_ocr(const ImageView& frame_bgr,
                                                   const ShopPurchaseModal& modal,
                                                   const std::vector<OcrHit>& modal_ocr_hits,
                                                   std::string_view target_name,
                                                   std::optional<int> coin_balance) {
    ShopModalValidation out{};
    out.resolved_cancel_xy = modal.cancel_xy;
    out.resolved_buy_xy = modal.buy_xy;

    if (modal_ocr_hits.empty()) {
        out.status = ShopModalCheckStatus::OcrEmpty;
        out.reason = "modal_ocr_empty";
        return out;
    }

    for (const auto& h : modal_ocr_hits) {
        if (is_shop_insufficient_text(h.text)) {
            out.status = ShopModalCheckStatus::InsufficientCoins;
            out.reason = "insufficient_coins_text";
            return out;
        }
        if (is_shop_forbidden_modal_text(h.text)) {
            out.status = ShopModalCheckStatus::ForbiddenPopup;
            out.reason = "forbidden_modal_keyword";
            return out;
        }
    }

    const int x0 = modal.cream_bbox.x;
    const int y0 = modal.cream_bbox.y;
    const int mw = modal.cream_bbox.w;
    const int mh = modal.cream_bbox.h;

    bool header_ok = false;
    bool cancel_ok = false;
    bool buy_ok = false;
    bool item_ok = false;

    for (const auto& h : modal_ocr_hits) {
        const Point c = h.box.center();
        const std::string norm = normalize_shop_text(h.text);

        if (c.y <= y0 + static_cast<int>(std::lround(0.08 * mh))) {
            if (norm.find("购买物品") != std::string::npos || norm.find("purchase") != std::string::npos) {
                header_ok = true;
            }
        }

        if (std::abs(c.x - modal.cancel_xy.x) <= static_cast<int>(std::lround(0.18 * mw)) &&
            std::abs(c.y - modal.cancel_xy.y) <= static_cast<int>(std::lround(0.10 * mh))) {
            if (norm == "取消" || norm == "cancel") {
                cancel_ok = true;
                out.resolved_cancel_xy = c;
            }
        }

        if (std::abs(c.x - modal.buy_xy.x) <= static_cast<int>(std::lround(0.18 * mw)) &&
            std::abs(c.y - modal.buy_xy.y) <= static_cast<int>(std::lround(0.10 * mh))) {
            if (norm == "购买" || norm == "buy") {
                buy_ok = true;
                out.resolved_buy_xy = c;
            }
        }

        if (c.y >= y0 && c.y <= y0 + static_cast<int>(std::lround(0.24 * mh)) &&
            c.x >= x0 + static_cast<int>(std::lround(0.30 * mw)) &&
            c.x <= x0 + static_cast<int>(std::lround(0.90 * mw))) {
            // 确认弹窗是真实消费闸门，严禁复用货架的编辑距离 1 模糊匹配，必须精确命中目标目录项。
            if (shop_item_name_exact_matches(h.text, target_name)) {
                item_ok = true;
            }
        }

        if (norm.find("购买数量") != std::string::npos || norm.find("数量") != std::string::npos) {
            if (auto q = parse_shop_price_or_coin(h.text); q.has_value()) {
                out.buy_qty = *q;
            }
        }

        const bool in_cost_box = rect_contains(modal.total_cost_roi, c);
        const bool is_merged_total_row =
            norm.find("合计") != std::string::npos &&
            c.y >= modal.total_cost_roi.y && c.y <= modal.total_cost_roi.bottom() &&
            c.x >= x0 + static_cast<int>(std::lround(0.35 * mw));
        if ((in_cost_box || is_merged_total_row) &&
            norm.find("购买数量") == std::string::npos) {
            if (auto p = parse_shop_price_or_coin(h.text); p.has_value() && *p > 0) {
                out.total_cost = *p;
            }
        }
    }

    if (!header_ok) {
        out.status = ShopModalCheckStatus::HeaderMismatch;
        out.reason = "modal_header_mismatch";
        return out;
    }
    if (!cancel_ok || !buy_ok) {
        out.status = ShopModalCheckStatus::ButtonMismatch;
        out.reason = !buy_ok ? "buy_button_mismatch" : "cancel_button_mismatch";
        return out;
    }
    if (!item_ok) {
        out.status = ShopModalCheckStatus::ItemNameMismatch;
        out.reason = "item_name_mismatch";
        return out;
    }

    if (!frame_bgr.empty() && has_red_insufficient_price(frame_bgr, modal.total_cost_roi)) {
        out.status = ShopModalCheckStatus::InsufficientCoins;
        out.reason = "insufficient_coins_red_price";
        return out;
    }
    if (coin_balance.has_value() && out.total_cost.has_value() && *out.total_cost > *coin_balance) {
        out.status = ShopModalCheckStatus::InsufficientCoins;
        out.reason = "insufficient_coins_balance";
        return out;
    }

    out.owned_stock = extract_modal_owned_stock(modal_ocr_hits, modal);
    out.status = ShopModalCheckStatus::Valid;
    return out;
}

std::optional<int> ShopVision::extract_modal_owned_stock(const std::vector<OcrHit>& modal_ocr_hits,
                                                         const ShopPurchaseModal& modal) {
    if (modal.full_bbox.w <= 0 || modal.full_bbox.h <= 0) {
        return std::nullopt;
    }
    std::vector<int> matched_values;
    for (const auto& h : modal_ocr_hits) {
        if (h.score < 0.90) continue;
        const Point c = h.box.center();
        const double rx = static_cast<double>(c.x - modal.full_bbox.x) / static_cast<double>(modal.full_bbox.w);
        const double ry = static_cast<double>(c.y - modal.full_bbox.y) / static_cast<double>(modal.full_bbox.h);
        if (rx < 0.43 || rx > 0.61 || ry < 0.145 || ry > 0.228) {
            continue;
        }
        // 去除首尾空白后必须严格匹配 [0-9]{1,7}，严禁携带文字/符号误采。
        std::size_t a = 0;
        std::size_t b = h.text.size();
        while (a < b && static_cast<unsigned char>(h.text[a]) <= 0x20u) ++a;
        while (b > a && static_cast<unsigned char>(h.text[b - 1]) <= 0x20u) --b;
        const std::string_view sv = std::string_view(h.text).substr(a, b - a);
        if (sv.empty() || sv.size() > 7) continue;
        bool all_digits = true;
        int value = 0;
        for (char ch : sv) {
            if (ch < '0' || ch > '9') {
                all_digits = false;
                break;
            }
            value = value * 10 + (ch - '0');
        }
        if (!all_digits) continue;
        matched_values.push_back(value);
    }
    if (matched_values.size() != 1) {
        return std::nullopt;
    }
    return matched_values.front();
}

double ShopVision::compute_card_crop_mean_abs_diff(const ImageView& frame_a,
                                                   const ImageView& frame_b,
                                                   const Rect& roi) {
    if (frame_a.empty() || frame_b.empty() ||
        frame_a.width() != frame_b.width() || frame_a.height() != frame_b.height() ||
        frame_a.channels() < 3 || frame_b.channels() < 3 || roi.empty()) {
        return 255.0;
    }
    const Rect r = roi.clamped(frame_a.width(), frame_a.height());
    if (r.empty()) return 255.0;
    double sum_abs = 0.0;
    const std::size_t samples = static_cast<std::size_t>(r.w) * static_cast<std::size_t>(r.h) * 3u;
    for (int y = r.y; y < r.bottom(); ++y) {
        const std::uint8_t* ra = frame_a.row(y);
        const std::uint8_t* rb = frame_b.row(y);
        for (int x = r.x; x < r.right(); ++x) {
            const std::uint8_t* pa = ra + x * frame_a.channels();
            const std::uint8_t* pb = rb + x * frame_b.channels();
            sum_abs += std::abs(static_cast<int>(pa[0]) - static_cast<int>(pb[0]));
            sum_abs += std::abs(static_cast<int>(pa[1]) - static_cast<int>(pb[1]));
            sum_abs += std::abs(static_cast<int>(pa[2]) - static_cast<int>(pb[2]));
        }
    }
    return sum_abs / static_cast<double>(samples);
}

bool ShopVision::is_plus_button_disabled(const ImageView& frame_bgr, const ShopPurchaseModal& modal) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || modal.cream_bbox.empty()) {
        return false;
    }
    const int fw = frame_bgr.width();
    const int fh = frame_bgr.height();
    const int x0 = modal.cream_bbox.x;
    const int y0 = modal.cream_bbox.y;
    const int mw = modal.cream_bbox.w;
    const int mh = modal.cream_bbox.h;

    const Rect plus = Rect{
        static_cast<int>(std::lround(x0 + 0.845 * mw)),
        static_cast<int>(std::lround(y0 + 0.50 * mh)),
        std::max(10, static_cast<int>(std::lround(0.052 * mw))),
        std::max(8, static_cast<int>(std::lround(0.09 * mh))),
    }.clamped(fw, fh);
    if (plus.empty()) return false;

    int plus_dark = 0;
    int plus_grey = 0;
    const int plus_total = plus.w * plus.h;
    for (int y = plus.y; y < plus.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = plus.x; x < plus.right(); ++x) {
            const std::uint8_t* p = row + x * frame_bgr.channels();
            const int b = p[0], g = p[1], r = p[2];
            if (r < 85 && g < 85 && b < 85) ++plus_dark;
            if (r >= 100 && r <= 185 && std::abs(r - g) <= 20 && std::abs(r - b) <= 20) ++plus_grey;
        }
    }
    const double plus_dark_ratio = static_cast<double>(plus_dark) / static_cast<double>(plus_total);
    const double plus_grey_ratio = static_cast<double>(plus_grey) / static_cast<double>(plus_total);
    return plus_dark_ratio < 0.08 && plus_grey_ratio >= 0.15;
}

bool ShopVision::is_slider_at_max(const ImageView& frame_bgr, const ShopPurchaseModal& modal) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || modal.cream_bbox.empty()) {
        return false;
    }
    const int fw = frame_bgr.width();
    const int fh = frame_bgr.height();
    const int x0 = modal.cream_bbox.x;
    const int y0 = modal.cream_bbox.y;
    const int mw = modal.cream_bbox.w;
    const int mh = modal.cream_bbox.h;

    // 1. 检查滑块右段：必须充满金色填充且无未填满的深炭色轨道。
    const Rect bar = Rect{
        static_cast<int>(std::lround(x0 + 0.72 * mw)),
        static_cast<int>(std::lround(y0 + 0.50 * mh)),
        std::max(10, static_cast<int>(std::lround(0.10 * mw))),
        std::max(8, static_cast<int>(std::lround(0.09 * mh))),
    }.clamped(fw, fh);
    if (bar.empty()) return false;

    int yel = 0;
    int dark_track = 0;
    const int bar_total = bar.w * bar.h;
    for (int y = bar.y; y < bar.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = bar.x; x < bar.right(); ++x) {
            const std::uint8_t* p = row + x * frame_bgr.channels();
            const int b = p[0], g = p[1], r = p[2];
            if (r > 210 && g > 170 && b < 140 && (r - b) > 80) ++yel;
            if (r < 85 && g < 85 && b < 85) ++dark_track;
        }
    }
    const double yel_ratio = static_cast<double>(yel) / static_cast<double>(bar_total);
    const double dark_ratio = static_cast<double>(dark_track) / static_cast<double>(bar_total);
    if (yel_ratio < 0.30 || dark_ratio > 0.10) {
        return false;
    }

    // 2. 检查 [+] 按钮已变为置灰禁用态（实机 5 份上限与 20 份上限均精确满足此判据）。
    return is_plus_button_disabled(frame_bgr, modal);
}

bool ShopVision::is_reward_overlay(const ImageView& frame_bgr,
                                   const CoordMapper& mapper,
                                   const CookingDetector* cooking,
                                   const std::vector<OcrHit>* ocr_hits) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;

    if (cooking != nullptr && cooking->has_any_template()) {
        if (cooking->detect_reward(frame_bgr, mapper).has_value()) {
            return true;
        }
    }

    if (ocr_hits != nullptr) {
        static constexpr std::array<std::string_view, 7> kRewardKw = {
            "获得物品", "点击屏幕继续", "点击继续", "item obtained", "items obtained",
            "tap to continue", "click to continue",
        };
        for (const auto& h : *ocr_hits) {
            for (auto kw : kRewardKw) {
                if (contains_casefold(h.text, kw)) return true;
            }
        }
    }

    // 结构兜底：暗化背景 + 顶部金色横幅 + 底部奶油提示条。
    const int fw = frame_bgr.width();
    const int fh = frame_bgr.height();
    const Rect corner = Rect{0, 0, std::max(8, fw * 8 / 100), std::max(8, fh * 8 / 100)}.clamped(fw, fh);
    const Rect banner = Rect{fw * 42 / 100, fh * 14 / 100, fw * 26 / 100, fh * 9 / 100}.clamped(fw, fh);
    const Rect prompt = Rect{fw * 40 / 100, fh * 89 / 100, fw * 20 / 100, fh * 7 / 100}.clamped(fw, fh);
    if (corner.empty() || banner.empty() || prompt.empty()) return false;

    double corner_sum = 0.0;
    for (int y = corner.y; y < corner.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = corner.x; x < corner.right(); ++x) {
            const std::uint8_t* p = row + x * frame_bgr.channels();
            corner_sum += (p[0] + p[1] + p[2]) / 3.0;
        }
    }
    const double corner_mean = corner_sum / static_cast<double>(corner.w * corner.h);
    if (corner_mean >= 105.0) return false;

    int gold_cnt = 0;
    for (int y = banner.y; y < banner.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = banner.x; x < banner.right(); ++x) {
            const std::uint8_t* p = row + x * frame_bgr.channels();
            const int b = p[0], g = p[1], r = p[2];
            if (r > 205 && g > 180 && b < 150 && (r - b) > 75) ++gold_cnt;
        }
    }
    const double gold_ratio = static_cast<double>(gold_cnt) / static_cast<double>(banner.w * banner.h);
    if (gold_ratio < 0.025) return false;

    int cream_cnt = 0;
    for (int y = prompt.y; y < prompt.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = prompt.x; x < prompt.right(); ++x) {
            const std::uint8_t* p = row + x * frame_bgr.channels();
            if (p[2] > 180 && p[1] > 175 && p[0] > 155) ++cream_cnt;
        }
    }
    const double cream_ratio = static_cast<double>(cream_cnt) / static_cast<double>(prompt.w * prompt.h);
    return cream_ratio >= 0.015;
}

std::optional<int> ShopVision::extract_coin_balance(const std::vector<OcrHit>& header_hits) {
    for (const auto& h : header_hits) {
        const std::string norm = normalize_shop_text(h.text);
        if (norm.empty() || norm == "x") continue;
        if (auto v = parse_shop_price_or_coin(h.text); v.has_value() && *v >= 0) {
            return *v;
        }
    }
    return std::nullopt;
}

} // namespace petit
