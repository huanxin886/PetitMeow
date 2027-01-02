#include "petit/backpack_scan.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "petit/account_uid_reader.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/utf8.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/json_lite.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/zh_text.hpp"
#include "../task_internal.hpp"

namespace petit {
namespace {

constexpr std::array<std::string_view, 6> kSortWords = {
    "默认顺序", "出售价格", "按品质", "按数量", "按获取", "排序",
};
constexpr std::string_view kGlennShopKeyword = "格连商店";
constexpr std::string_view kGlennShopAbortMsg =
    "现在打开的是格连商店的出售页，不能在这里扫描。请关掉商店，回到能走动的主界面，再重试。";
constexpr int kSwipeDurationMs = 380;
constexpr double kTabClickSettleS = 0.65;
constexpr double kCardClickSettleS = 0.20;
constexpr int kTabSwitchTries = 4;

std::vector<std::uint32_t> decode_utf8(std::string_view s) {
    std::vector<std::uint32_t> cps;
    cps.reserve(s.size());
    for (std::size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        auto cont = [&](std::size_t k) -> std::uint32_t { return static_cast<unsigned char>(s[i + k]) & 0x3Fu; };
        if (c < 0x80u) { cps.push_back(c); ++i; }
        else if ((c & 0xE0u) == 0xC0u && i + 1 < s.size()) { cps.push_back(((c & 0x1Fu) << 6) | cont(1)); i += 2; }
        else if ((c & 0xF0u) == 0xE0u && i + 2 < s.size()) { cps.push_back(((c & 0x0Fu) << 12) | (cont(1) << 6) | cont(2)); i += 3; }
        else if ((c & 0xF8u) == 0xF0u && i + 3 < s.size()) { cps.push_back(((c & 0x07u) << 18) | (cont(1) << 12) | (cont(2) << 6) | cont(3)); i += 4; }
        else { ++i; }
    }
    return cps;
}

void append_utf8(std::string& out, std::uint32_t cp) {
    if (cp < 0x80u) out.push_back(static_cast<char>(cp));
    else if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

std::string extract_cjk_only(std::string_view s) {
    std::string out;
    for (std::uint32_t cp : decode_utf8(s)) {
        if (cp >= 0x4E00u && cp <= 0x9FFFu) append_utf8(out, cp);
    }
    return out;
}

const std::unordered_map<std::uint32_t, std::uint32_t>& misread_codepoint_map() {
    static const std::unordered_map<std::uint32_t, std::uint32_t> kMap = []() {
        // 对齐上游 item_names.py: MISREAD = str.maketrans("国膨吡帯鬢茧漿菱鱂", "围嘭嘭带鬓萤浆萎鳉")
        const auto from = decode_utf8("国膨吡帯鬢茧漿菱鱂");
        const auto to = decode_utf8("围嘭嘭带鬓萤浆萎鳉");
        std::unordered_map<std::uint32_t, std::uint32_t> m;
        for (std::size_t i = 0; i < std::min(from.size(), to.size()); ++i) m.emplace(from[i], to[i]);
        return m;
    }();
    return kMap;
}

bool is_ascii_alnum(char ch) noexcept {
    return (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
}

std::vector<std::string> card_reading_candidates(std::string_view text) {
    std::vector<std::string> out;
    const std::string base = normalize_backpack_card_text(text);
    if (base.empty()) return out;
    out.push_back(base);
    if (base.size() >= 2u && is_ascii_alnum(base.front())) out.push_back(base.substr(1u));
    if (base.size() >= 2u && is_ascii_alnum(base.back())) out.push_back(base.substr(0, base.size() - 1u));
    return out;
}

std::string read_ocr_concat_norm(TaskContext& ctx, const ImageView& frame, const Rect& roi) {
    if (ctx.ocr == nullptr || frame.empty() || roi.empty()) return {};
    std::string raw;
    for (const auto& h : detail::ocr_roi(ctx, frame, roi)) raw += h.text;
    return common::compact_ascii_ws(normalize_zh_ocr(raw));
}

bool is_tab_header_shown(TaskContext& ctx, const ImageView& frame, const BackpackTabSpec& tab) {
    const Rect hdr = bag_right_anchored_roi(kBagHeaderRoi720, frame.width(), frame.height());
    return read_ocr_concat_norm(ctx, frame, hdr).find(tab.title) != std::string::npos;
}

bool is_cell_selected_on_frame(const ImageView& frame, Point centre) {
    if (frame.empty() || frame.channels() < 3) return false;
    int total = 0, hits = 0;
    for (int dy = -34; dy <= 34; ++dy) {
        const int py = centre.y + dy;
        if (py < 0 || py >= frame.height()) continue;
        for (int dx = -34; dx <= 34; ++dx) {
            const double r = std::hypot(static_cast<double>(dx), static_cast<double>(dy));
            const int px = centre.x + dx;
            if (r <= 30.5 || r >= 32.5 || px < 0 || px >= frame.width()) continue;
            ++total;
            const std::uint8_t* p = frame.ptr(px, py);
            const int diff = std::max({std::abs(static_cast<int>(p[0]) - kBagRingColorBgr[0]),
                                       std::abs(static_cast<int>(p[1]) - kBagRingColorBgr[1]),
                                       std::abs(static_cast<int>(p[2]) - kBagRingColorBgr[2])});
            if (diff < kBagRingDelta) ++hits;
        }
    }
    return total > 0 && (static_cast<double>(hits) / static_cast<double>(total)) >= kBagRingShownMin;
}

std::vector<std::string> read_card_texts(TaskContext& ctx, const ImageView& frame) {
    if (ctx.ocr == nullptr || frame.empty()) return {};
    const Rect roi = bag_right_anchored_roi(kBagCardRoi720, frame.width(), frame.height());
    if (roi.empty()) return {};
    std::vector<std::pair<int, std::string>> placed;
    for (const auto& h : detail::ocr_roi(ctx, frame, roi)) {
        if (h.score < 0.30 || h.box.empty()) continue;
        if (auto t = common::trim_ascii(normalize_zh_ocr(h.text)); !t.empty()) placed.emplace_back(h.box.y, std::move(t));
    }
    std::sort(placed.begin(), placed.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<std::string> out;
    if (!placed.empty() && placed.front().first >= kBagCardKindY720) out.emplace_back();
    for (auto& [y, t] : placed) { (void)y; out.push_back(std::move(t)); }
    return out;
}

const BackpackItemRecognizer* resolve_effective_recognizer(
    const TaskContext& ctx, const BackpackItemRecognizer* override_rec) {
    if (override_rec != nullptr) {
        return (override_rec->ready() && !override_rec->circuit_open()) ? override_rec : nullptr;
    }
    if (ctx.coastal_ai == nullptr) return nullptr;
    const BackpackItemRecognizer* bp = ctx.coastal_ai->resolve_backpack_item_recognizer(ctx.resolver);
    return (bp != nullptr && bp->ready() && !bp->circuit_open()) ? bp : nullptr;
}

std::string resolve_account_key_safe(TaskContext& ctx, const ImageView& frame, std::string_view configured) {
    const std::string trimmed = common::trim_ascii(configured);
    if (!trimmed.empty()) return trimmed;
    if (ctx.ocr != nullptr && ctx.mapper != nullptr && !frame.empty()) {
        const auto salt_path = AccountUidReader::resolve_salt_path(ctx.debug_root);
        if (!salt_path.empty()) {
            const std::string salt = AccountUidReader::load_or_create_local_salt(salt_path);
            if (!salt.empty()) {
                const auto det = AccountUidReader::detect_account_hash(ctx, frame, salt);
                if (det.recognized && !det.account_hash.empty() && det.account_hash != "unrecognized") {
                    return det.account_hash;
                }
            }
        }
    }
    return {};
}

BackpackScanResult make_fail(BackpackScanResult res, std::string reason, std::string msg, bool shop = false) {
    res.ok = false;
    res.shop_aborted = shop;
    res.stop_reason = std::move(reason);
    res.message = std::move(msg);
    return res;
}

std::optional<Image> settle_bag_frame(TaskContext& ctx, const BackpackScanConfig& cfg) {
    auto cap = ctx.frames->capture();
    if (!cap.ok() || cap.value.empty()) return std::nullopt;
    Image prev = std::move(cap.value);
    const int polls = std::clamp(cfg.max_settle_polls, 1, 30);
    for (int i = 0; i < polls && !ctx.should_stop(); ++i) {
        if (ctx.clock != nullptr && cfg.settle_interval_s > 0.0) ctx.clock->sleep_s(cfg.settle_interval_s);
        auto next = ctx.frames->capture();
        if (!next.ok() || next.value.empty()) return std::nullopt;
        if (bag_stands_still(prev.view(), next.value.view())) return next.value;
        prev = std::move(next.value);
    }
    return prev;
}

bool scroll_bag_checked(TaskContext& ctx, const ImageView& frame, bool upward, BagMove& out_move, bool& out_shop) {
    if (is_glenn_shop_sell_page(ctx, frame)) { out_shop = true; return false; }
    const int x = bag_right_anchored_point(kBagDragX720, 360, frame.width(), frame.height()).x;
    const int y0 = upward ? kBagDragUpFromY : kBagDragDownFromY;
    const int y1 = upward ? kBagDragUpToY : kBagDragDownToY;
    if (!ctx.touch->swipe(x, y0, x, y1, kSwipeDurationMs)) return false;
    out_move = BagMove{static_cast<double>(y0 - y1), kBagDragOff};
    return true;
}

struct WalkResult {
    bool ok = false;
    bool shop_aborted = false;
    bool certain = false;
    Image end_frame;
    std::string error;
};

// 将背包列表滚至顶/底并在 END_REPEATS 时执行 away-and-back 探针防假底。
WalkResult walk_bag_list(TaskContext& ctx, const BackpackScanConfig& cfg, const BackpackTabSpec& tab,
                         Image start_frame, BagList* listed) {
    WalkResult wr{};
    const bool up = (listed == nullptr);
    Image latest = std::move(start_frame);
    std::vector<BagRow> rows = detect_bag_rows(latest.view());
    int still = 0;
    bool stopped = up, certain = true;
    BagMove late{};
    const int max_moves = std::clamp(cfg.max_moves_per_tab, 1, 300);
    const int end_rep = std::clamp(cfg.end_repeats, 1, 10);
    const int rest_rep = std::clamp(cfg.rest_repeats, 1, end_rep);

    auto scroll_and_settle = [&](bool dir_up, BagMove& out_m, const char* fail_msg) -> bool {
        if (!scroll_bag_checked(ctx, latest.view(), dir_up, out_m, wr.shop_aborted)) {
            wr.error = wr.shop_aborted ? std::string(kGlennShopAbortMsg) : fail_msg;
            return false;
        }
        auto settled = settle_bag_frame(ctx, cfg);
        if (!settled.has_value()) { wr.error = "截屏失败"; return false; }
        latest = std::move(*settled);
        if (is_glenn_shop_sell_page(ctx, latest.view())) {
            wr.shop_aborted = true;
            wr.error = std::string(kGlennShopAbortMsg);
            return false;
        }
        return true;
    };

    for (int step = 0; step < max_moves && !ctx.should_stop(); ++step) {
        BagMove sent{};
        if (!scroll_and_settle(up, sent, "翻动背包失败")) return wr;
        BagMove moved = late + sent;
        auto page = detect_bag_rows(latest.view());
        const BagSamePlace same = bag_same_place(rows, page);
        if (same != BagSamePlace::Different) {
            ++still;
            certain = certain && (same == BagSamePlace::Same);
            late += sent.unanswered();
            const bool at_end = (!up && bag_ends_below(page, latest.view())) ||
                                (stopped && bag_rest_at_end(page, latest.height(), up));
            if (still >= rest_rep && at_end) {
                wr.ok = true; wr.certain = certain; wr.end_frame = std::move(latest);
                return wr;
            }
            if (still < end_rep) continue;

            // away-and-back 探针：先反向挪动再推回，确认确实到头而非短暂卡顿。
            BagMove away{};
            if (!scroll_and_settle(!up, away, "反向探针翻动失败")) return wr;
            const bool answered = (bag_same_place(page, detect_bag_rows(latest.view())) == BagSamePlace::Different);
            moved = late + (answered ? away : away.unanswered());
            for (int b = 0; b < (answered ? 2 : 1) && !ctx.should_stop(); ++b) {
                BagMove back_move{};
                if (!scroll_and_settle(up, back_move, "回推翻动失败")) return wr;
                moved += back_move;
            }
            page = detect_bag_rows(latest.view());
            const BagSamePlace after_probe = bag_same_place(rows, page);
            if (after_probe != BagSamePlace::Different) {
                wr.ok = true; wr.certain = answered && certain && (after_probe == BagSamePlace::Same);
                wr.end_frame = std::move(latest);
                return wr;
            }
        }

        if (!is_tab_header_shown(ctx, latest.view(), tab)) {
            wr.error = "背包已经不在「" + tab.title + "」，请不要操作游戏，重新扫描。";
            return wr;
        }
        still = 0; stopped = false; certain = true; late = BagMove{};
        if (listed != nullptr) {
            std::string add_err;
            if (!listed->add(page, moved, &add_err)) {
                auto retry = settle_bag_frame(ctx, cfg);
                if (!retry.has_value() || !listed->add(detect_bag_rows(retry->view()), moved, &add_err)) {
                    wr.error = add_err.empty() ? "背包两屏之间接不上" : add_err;
                    return wr;
                }
                latest = std::move(*retry);
                page = detect_bag_rows(latest.view());
            }
            stopped = moved.cut_short(listed->last_went());
        }
        rows = std::move(page);
    }
    wr.error = ctx.should_stop() ? "已停止" : ("背包的「" + tab.title + "」翻不到头。");
    return wr;
}

// 卡片 OCR 回退通道：从底部向上回翻，点选未识别格位并解析右侧名称卡（返回 false 表示命中格连商店安全门）。
bool read_unsure_cards_fallback(TaskContext& ctx, const BackpackScanConfig& cfg, const BackpackTabSpec& tab,
                                const BackpackSharedIconIndex& shared_idx, BagList& listed, Image& cur_frame,
                                std::map<std::pair<int, int>, Image>& unsure,
                                std::map<std::pair<int, int>, std::pair<int, std::string>>& resolved_items) {
    std::unordered_set<std::string> unread_distinct;
    int prev_start = -1, still_up = 0;
    BagMove moved_up{};

    for (int step = 0; step < cfg.max_moves_per_tab && !unsure.empty() && !ctx.should_stop(); ++step) {
        if (is_glenn_shop_sell_page(ctx, cur_frame.view())) return false;
        const auto page = detect_bag_rows(cur_frame.view());
        if (page.empty() || !is_tab_header_shown(ctx, cur_frame.view(), tab)) break;
        const auto start_opt = listed.find_above(page, moved_up);
        if (!start_opt.has_value()) break;
        const int start = *start_opt;

        for (int r = static_cast<int>(page.size()) - 1; r >= 0 && !unsure.empty() && !ctx.should_stop(); --r) {
            const int abs_row = start + r;
            for (const auto& [col, centre] : page[static_cast<std::size_t>(r)].centres) {
                const auto place = std::make_pair(abs_row, col);
                const auto it = unsure.find(place);
                if (it == unsure.end()) continue;
                if (is_glenn_shop_sell_page(ctx, cur_frame.view())) return false;

                constexpr int kHalf = kBagCellSize / 2;
                const Rect now_rect{centre.x - kHalf, centre.y - kHalf, kBagCellSize, kBagCellSize};
                if (now_rect.x < 0 || now_rect.y < 0 ||
                    now_rect.right() > cur_frame.width() || now_rect.bottom() > cur_frame.height() ||
                    bag_cell_difference(to_bgr24(cur_frame.subview(now_rect)).view(), it->second.view()) > kBagSameCell) {
                    continue;
                }

                (void)ctx.touch->click(centre.x, centre.y);
                ctx.clock->sleep_s(kCardClickSettleS);
                auto after_click = ctx.frames->capture();
                if (!after_click.ok() || after_click.value.empty()) break;
                cur_frame = std::move(after_click.value);

                std::optional<std::pair<int, std::string>> card_match;
                std::string joined_said;
                const auto texts = read_card_texts(ctx, cur_frame.view());
                if (is_cell_selected_on_frame(cur_frame.view(), centre) || !texts.empty()) {
                    for (const auto& t : texts) {
                        if (!joined_said.empty()) joined_said += "、";
                        joined_said += t;
                        if (!t.empty() && !card_match.has_value()) card_match = shared_idx.lookup_card_name(t, tab.bpp_tabs);
                    }
                    // 仅当卡片顶行（名称行，非下方分类行）非空且未命中目录时才兜底未收录名称。
                    if (!card_match.has_value() && !texts.empty() && !texts.front().empty()) {
                        const std::string norm_name = normalize_backpack_card_text(texts.front());
                        if (common::utf8_codepoint_count(extract_cjk_only(norm_name)) >= 2u) {
                            card_match = std::make_pair(0, norm_name);
                        }
                    }
                }

                unsure.erase(it);
                if (card_match.has_value()) {
                    unread_distinct.clear();
                    resolved_items.emplace(place, std::move(*card_match));
                } else {
                    unread_distinct.insert(joined_said.empty()
                                               ? (std::to_string(abs_row) + "," + std::to_string(col))
                                               : joined_said);
                    if (static_cast<int>(unread_distinct.size()) >= cfg.max_unread_cards) { unsure.clear(); break; }
                }
            }
        }

        if (unsure.empty() || start == 0) break;
        still_up = (start == prev_start) ? (still_up + 1) : 0;
        if (still_up >= cfg.end_repeats) break;
        prev_start = start;
        bool shop_abort_up = false;
        if (!scroll_bag_checked(ctx, cur_frame.view(), true, moved_up, shop_abort_up)) return !shop_abort_up;
        auto next_up = settle_bag_frame(ctx, cfg);
        if (!next_up.has_value()) break;
        cur_frame = std::move(*next_up);
    }
    return true;
}

} // namespace

const std::vector<BackpackTabSpec>& backpack_tabs() {
    static const std::vector<BackpackTabSpec> kTabs = {
        {"consumables", "消耗品", 215, true, false, {"Consumables", "DIYCard", "RecipeCard"}},
        {"planting", "种植及材料", 273, true, false, {"Planting"}},
        {"creatures", "生物", 331, true, true, {"Creatures"}},
        // 关键：本地模型目录中服装分类为 "Clothes"，严禁误写为 "Clothing"。
        {"clothing", "服装", 389, false, false, {"Clothes"}},
        {"furniture", "家具", 447, true, false, {"Furniture"}},
        {"others", "其他", 505, true, false, {"Other"}},
    };
    return kTabs;
}

const BackpackTabSpec* find_backpack_tab(std::string_view key_or_title) {
    const std::string trimmed = common::trim_ascii(key_or_title);
    const std::string lower = common::to_lower_ascii(trimmed);
    const std::string canonical = (lower == "other") ? std::string("others") : lower;
    const std::string zh = normalize_zh_ocr(trimmed);
    for (const auto& tab : backpack_tabs()) {
        if (canonical == tab.key || trimmed == tab.title || zh == tab.title) return &tab;
    }
    return nullptr;
}

std::string normalize_backpack_card_text(std::string_view raw) {
    const std::string zh = common::compact_ascii_ws(normalize_zh_ocr(raw));
    if (zh.empty()) return {};
    const auto& mp = misread_codepoint_map();
    std::string out;
    out.reserve(zh.size());
    for (std::uint32_t cp : decode_utf8(zh)) {
        const auto it = mp.find(cp);
        append_utf8(out, (it != mp.end()) ? it->second : cp);
    }
    return out;
}

bool BackpackSharedIconIndex::load_from_json(std::string_view json_text) {
    shared_class_ids_.clear();
    shared_item_ids_.clear();
    shared_names_.clear();
    norm_name_to_items_.clear();

    const auto parsed = ::petit::parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return false;

    if (const auto* items = parsed.value.find("items"); items != nullptr && items->is_array()) {
        for (const auto& item : items->as_array()) {
            if (!item.is_object()) continue;
            const auto* n_v = item.find("n");
            if (n_v == nullptr || !n_v->is_string()) continue;
            const auto* id_v = item.find("id");
            const auto* t_v = item.find("t");
            ItemMeta meta{
                (id_v != nullptr && id_v->is_number()) ? id_v->as_int(0) : 0,
                n_v->as_string(),
                (t_v != nullptr && t_v->is_string()) ? t_v->as_string() : std::string(),
            };
            const std::string key = normalize_backpack_card_text(meta.name);
            if (!key.empty()) norm_name_to_items_[key].push_back(std::move(meta));
        }
    }
    if (const auto* groups = parsed.value.find("shared_icon_groups"); groups != nullptr && groups->is_array()) {
        for (const auto& grp : groups->as_array()) {
            if (!grp.is_object()) continue;
            if (const auto* cid = grp.find("cid"); cid && cid->is_number()) shared_class_ids_.insert(cid->as_int(-1));
            if (const auto* n = grp.find("n"); n && n->is_string()) shared_names_.insert(normalize_backpack_card_text(n->as_string()));
            if (const auto* same_q = grp.find("same_q"); same_q && same_q->is_array()) {
                for (const auto& m : same_q->as_array()) {
                    if (!m.is_object()) continue;
                    if (const auto* id = m.find("id"); id && id->is_number()) shared_item_ids_.insert(id->as_int(0));
                    if (const auto* mn = m.find("n"); mn && mn->is_string()) shared_names_.insert(normalize_backpack_card_text(mn->as_string()));
                }
            }
        }
    }
    return true;
}

bool BackpackSharedIconIndex::load_from_resolver(const ResourceResolver* resolver) {
    if (resolver == nullptr) return false;
    const auto path = resolver->resolve_model("mobile_exp/backpack_item_catalog.json");
    if (!path.has_value()) return false;
    std::ifstream ifs(*path, std::ios::binary);
    if (!ifs.is_open()) return false;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return load_from_json(oss.str());
}

bool BackpackSharedIconIndex::is_shared_class(int class_index) const noexcept {
    return class_index >= 0 && shared_class_ids_.find(class_index) != shared_class_ids_.end();
}

bool BackpackSharedIconIndex::is_shared_item_id(int item_id) const noexcept {
    return item_id > 0 && shared_item_ids_.find(item_id) != shared_item_ids_.end();
}

bool BackpackSharedIconIndex::is_shared_name(std::string_view name) const {
    return !name.empty() && !shared_names_.empty() &&
           shared_names_.find(normalize_backpack_card_text(name)) != shared_names_.end();
}

std::optional<std::pair<int, std::string>> BackpackSharedIconIndex::lookup_card_name(
    std::string_view ocr_text, const std::vector<std::string>& allowed_bpp_tabs) const {
    auto tab_allowed = [&](std::string_view t) {
        if (allowed_bpp_tabs.empty() || t.empty()) return true;
        return std::any_of(allowed_bpp_tabs.begin(), allowed_bpp_tabs.end(),
                           [&](const std::string& a) { return common::ieq_ascii(a, t); });
    };
    for (const auto& cand : card_reading_candidates(ocr_text)) {
        const auto it = norm_name_to_items_.find(cand);
        if (it == norm_name_to_items_.end()) continue;
        std::unordered_set<int> unique_ids;
        const ItemMeta* unique_match = nullptr;
        for (const auto& m : it->second) {
            if (tab_allowed(m.bpp_tab)) {
                unique_ids.insert(m.id);
                if (unique_match == nullptr) unique_match = &m;
            }
        }
        if (unique_ids.size() == 1u && unique_match != nullptr) {
            return std::make_pair(unique_match->id, unique_match->name);
        }
        if (unique_ids.size() > 1u) {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

bool is_glenn_shop_sell_page(TaskContext& ctx, const ImageView& frame_bgr) {
    if (ctx.ocr == nullptr || frame_bgr.empty()) return false;
    const Rect shop_roi = kBagShopRoi720.clamped(frame_bgr.width(), frame_bgr.height());
    return read_ocr_concat_norm(ctx, frame_bgr, shop_roi).find(kGlennShopKeyword) != std::string::npos;
}

bool is_backpack_panel_open(TaskContext& ctx, const ImageView& frame_bgr, bool* out_glenn_shop) {
    if (out_glenn_shop != nullptr) *out_glenn_shop = false;
    if (ctx.ocr == nullptr || frame_bgr.empty()) return false;
    if (is_glenn_shop_sell_page(ctx, frame_bgr)) {
        if (out_glenn_shop != nullptr) *out_glenn_shop = true;
        return false;
    }
    const Rect hdr = bag_right_anchored_roi(kBagHeaderRoi720, frame_bgr.width(), frame_bgr.height());
    const std::string title_cjk = extract_cjk_only(read_ocr_concat_norm(ctx, frame_bgr, hdr));
    for (const auto& tab : backpack_tabs()) {
        if (title_cjk == tab.title) return true;
    }
    const Rect foot = bag_right_anchored_roi(kBagFooterRoi720, frame_bgr.width(), frame_bgr.height());
    const std::string foot_txt = read_ocr_concat_norm(ctx, frame_bgr, foot);
    return std::any_of(kSortWords.begin(), kSortWords.end(),
                       [&](std::string_view w) { return foot_txt.find(w) != std::string::npos; });
}

BackpackScanConfig BackpackScanConfig::from_json(std::string_view json_text) {
    BackpackScanConfig cfg{};
    if (json_text.empty()) return cfg;
    const auto parsed = ::petit::parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& o = parsed.value;
    if (const auto* v = o.find("session"); v && v->is_string()) cfg.session = common::trim_ascii(v->as_string());
    if (const auto* v = o.find("account_key"); v && v->is_string()) cfg.account_key = common::trim_ascii(v->as_string());
    if (const auto* v = o.find("tabs"); v != nullptr) {
        if (v->is_array()) {
            for (const auto& e : v->as_array()) {
                if (e.is_string()) {
                    if (const auto* t = find_backpack_tab(e.as_string())) cfg.tabs.push_back(t->key);
                }
            }
        } else if (v->is_string()) {
            const std::string raw_tabs = common::trim_ascii(v->as_string());
            const std::string lower_tabs = common::to_lower_ascii(raw_tabs);
            // 显式 "all" / "全部" / 空字符串统一视为扫描全 6 页签。
            if (!lower_tabs.empty() && lower_tabs != "all" && raw_tabs != "全部") {
                std::string_view sv = raw_tabs;
                while (!sv.empty()) {
                    const std::size_t pos = sv.find(',');
                    if (const auto* t = find_backpack_tab(sv.substr(0, pos))) cfg.tabs.push_back(t->key);
                    if (pos == std::string_view::npos) break;
                    sv.remove_prefix(pos + 1u);
                }
            }
        }
    }
    if (const auto* v = o.find("max_moves_per_tab"); v && v->is_number()) cfg.max_moves_per_tab = std::clamp(v->as_int(kBagMaxMoves), 1, 300);
    if (const auto* v = o.find("end_repeats"); v && v->is_number()) cfg.end_repeats = std::clamp(v->as_int(kBagEndRepeats), 1, 10);
    if (const auto* v = o.find("rest_repeats"); v && v->is_number()) cfg.rest_repeats = std::clamp(v->as_int(kBagRestRepeats), 1, 10);
    if (const auto* v = o.find("max_unread_cards"); v && v->is_number()) cfg.max_unread_cards = std::clamp(v->as_int(kBagMaxUnreadCards), 1, 20);
    if (const auto* v = o.find("enable_card_ocr_fallback"); v && v->is_bool()) cfg.enable_card_ocr_fallback = v->as_bool(true);
    if (const auto* v = o.find("auto_open_backpack"); v && v->is_bool()) cfg.auto_open_backpack = v->as_bool(false);
    if (const auto* v = o.find("settle_interval_s"); v && v->is_number()) cfg.settle_interval_s = std::clamp(v->as_double(0.12), 0.0, 2.0);
    if (const auto* v = o.find("max_settle_polls"); v && v->is_number()) cfg.max_settle_polls = std::clamp(v->as_int(10), 1, 30);
    return cfg;
}

JsonValue build_backpack_scan_sync_metric_json(std::string_view account_key,
                                               const BackpackTabScanResult& tab_result) {
    JsonValue items_arr = JsonValue::array();
    for (const auto& item : tab_result.items) {
        JsonValue entry = JsonValue::object();
        entry.set("id", item.id);
        entry.set("name", item.name);
        entry.set("count", item.count.has_value() ? JsonValue(*item.count) : JsonValue(nullptr));
        entry.set("stars", item.stars);
        items_arr.push_back(std::move(entry));
    }
    JsonValue obj = JsonValue::object();
    obj.set("phase", "backpack_scan_sync");
    obj.set("account_key", std::string(account_key));
    obj.set("tab", tab_result.tab);
    obj.set("cells", tab_result.cells);
    obj.set("unknown", tab_result.unknown);
    obj.set("whole", tab_result.whole);
    obj.set("items", std::move(items_arr));
    return obj;
}

BackpackScanResult run_backpack_scan(TaskContext& ctx,
                                     const BackpackScanConfig& cfg,
                                     const BackpackItemRecognizer* recognizer_override,
                                     const BackpackSharedIconIndex* shared_icons_override) {
    BackpackScanResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.ocr) {
        return make_fail(std::move(res), "missing_dependencies", "背包扫描缺少必要运行依赖");
    }
    auto init_cap = ctx.frames->capture();
    if (!init_cap.ok() || init_cap.value.empty()) {
        return make_fail(std::move(res), "capture_failed", "截屏失败: " + init_cap.error);
    }

    auto abort_glenn_shop = [&]() -> BackpackScanResult {
        detail::emit_err(ctx, kGlennShopAbortMsg);
        return make_fail(std::move(res), "glenn_shop_guard", std::string(kGlennShopAbortMsg), true);
    };

    // 首帧格连商店安全拦截门：命中即零点击立即返回。
    bool shop_detected = false;
    bool open = is_backpack_panel_open(ctx, init_cap.value.view(), &shop_detected);
    if (shop_detected) return abort_glenn_shop();
    res.account_key = resolve_account_key_safe(ctx, init_cap.value.view(), cfg.account_key);

    if (!open && cfg.auto_open_backpack && !ctx.should_stop()) {
        const Rect entry = bag_right_anchored_roi({1060, 0, 220, 110}, init_cap.value.width(), init_cap.value.height());
        for (const auto& h : detail::ocr_roi(ctx, init_cap.value.view(), entry)) {
            if (normalize_zh_ocr(h.text).find("背包") != std::string::npos && !h.box.empty()) {
                (void)ctx.touch->click(h.box.center().x, h.box.center().y);
                ctx.clock->sleep_s(kTabClickSettleS);
                if (auto after = settle_bag_frame(ctx, cfg); after.has_value()) {
                    init_cap.value = std::move(*after);
                    open = is_backpack_panel_open(ctx, init_cap.value.view(), &shop_detected);
                }
                break;
            }
        }
        if (shop_detected) return abort_glenn_shop();
    }
    if (!open) {
        detail::emit_warn(ctx, "未检测到已打开的背包面板，请先打开背包后重试。");
        return make_fail(std::move(res), "backpack_not_open", "未检测到已打开的背包面板，请先打开背包后重试。");
    }

    std::vector<const BackpackTabSpec*> plan_tabs;
    std::unordered_set<std::string> requested(cfg.tabs.begin(), cfg.tabs.end());
    for (const auto& t : backpack_tabs()) {
        if (cfg.tabs.empty() || requested.find(t.key) != requested.end()) plan_tabs.push_back(&t);
    }
    if (plan_tabs.empty()) return make_fail(std::move(res), "no_valid_tabs", "未指定有效的背包页签");

    const BackpackItemRecognizer* recognizer = resolve_effective_recognizer(ctx, recognizer_override);
    BackpackSharedIconIndex owned_shared;
    const BackpackSharedIconIndex* shared_idx = shared_icons_override;
    if (shared_idx == nullptr) { (void)owned_shared.load_from_resolver(ctx.resolver); shared_idx = &owned_shared; }

    Image cur_frame = std::move(init_cap.value);
    for (const BackpackTabSpec* tab : plan_tabs) {
        if (ctx.should_stop()) { res.stopped = true; res.stop_reason = "stopped"; break; }

        bool tab_ready = is_tab_header_shown(ctx, cur_frame.view(), *tab);
        for (int tries = 0; !tab_ready && tries < kTabSwitchTries && !ctx.should_stop(); ++tries) {
            if (is_glenn_shop_sell_page(ctx, cur_frame.view())) return abort_glenn_shop();
            const Point pt = bag_right_anchored_point(kBagTabX720, tab->y_720, cur_frame.width(), cur_frame.height());
            (void)ctx.touch->click(pt.x, pt.y);
            ctx.clock->sleep_s(kTabClickSettleS);
            auto next = settle_bag_frame(ctx, cfg);
            if (!next.has_value()) return make_fail(std::move(res), "capture_failed", "切换页签后截屏失败");
            cur_frame = std::move(*next);
            if (is_glenn_shop_sell_page(ctx, cur_frame.view())) return abort_glenn_shop();
            tab_ready = is_tab_header_shown(ctx, cur_frame.view(), *tab);
        }
        if (!tab_ready) return make_fail(std::move(res), "tab_switch_failed", "未能切换到背包页签「" + tab->title + "」");

        WalkResult to_top = walk_bag_list(ctx, cfg, *tab, std::move(cur_frame), nullptr);
        if (!to_top.ok) {
            res.stopped = ctx.should_stop();
            return make_fail(std::move(res), to_top.shop_aborted ? "glenn_shop_guard" : "walk_top_failed",
                             to_top.error, to_top.shop_aborted);
        }
        BagList listed;
        (void)listed.add(detect_bag_rows(to_top.end_frame.view()));
        WalkResult to_end = walk_bag_list(ctx, cfg, *tab, std::move(to_top.end_frame), &listed);
        if (!to_end.ok) {
            res.stopped = ctx.should_stop();
            return make_fail(std::move(res), to_end.shop_aborted ? "glenn_shop_guard" : "walk_end_failed",
                             to_end.error, to_end.shop_aborted);
        }
        cur_frame = std::move(to_end.end_frame);

        const auto cells = listed.cells();
        const auto loose = listed.loose_rows();
        std::map<std::pair<int, int>, std::pair<int, std::string>> resolved_items;
        std::map<std::pair<int, int>, Image> unsure;

        BackpackScanOptions rec_opts{};
        rec_opts.tabs = tab->bpp_tabs;
        rec_opts.skip_empty_check = true;
        auto classify_non_shared = [&](const ImageView& view) -> std::optional<std::pair<int, std::string>> {
            if (recognizer == nullptr || view.empty()) return std::nullopt;
            const Rect full{0, 0, view.width(), view.height()};
            const auto pred = recognizer->classify_crop(view, full, rec_opts);
            if (!pred.has_value() || !pred->is_high_confidence() || pred->canonical_name.empty()) {
                return std::nullopt;
            }
            const bool is_shared = shared_idx->is_shared_class(pred->class_index) ||
                                   shared_idx->is_shared_item_id(pred->item_id) ||
                                   shared_idx->is_shared_name(pred->canonical_name);
            if (is_shared) {
                return std::nullopt;
            }
            return std::make_pair(pred->item_id, pred->canonical_name);
        };
        for (const auto& [place, cell] : cells) {
            if (ctx.should_stop()) break;
            bool matched = false;
            if (recognizer != nullptr) {
                const auto own_pred = classify_non_shared(cell.view());
                ReadingAgreement<std::pair<int, std::string>> item_agree(own_pred);
                if (loose.find(place.first) == loose.end()) {
                    const auto& views = listed.views(place.first, place.second);
                    if (views.size() > 1u) {
                        for (const auto& v : views) {
                            if (v.data() == cell.data()) continue;
                            item_agree.add(classify_non_shared(v.view()));
                            if (item_agree.conflict) break;
                        }
                    }
                }
                // PR #1939：多视角分类冲突时严格置未知进入 unsure（绝不按首帧或多数票误判）。
                if (!item_agree.conflict) {
                    if (const auto agreed = item_agree.value(); agreed.has_value()) {
                        resolved_items.emplace(place, *agreed);
                        matched = true;
                    }
                }
            }
            if (!matched) unsure.emplace(place, cell.clone());
        }

        if (!unsure.empty() && cfg.enable_card_ocr_fallback && !ctx.should_stop()) {
            if (!read_unsure_cards_fallback(ctx, cfg, *tab, *shared_idx, listed, cur_frame, unsure, resolved_items)) {
                return abort_glenn_shop();
            }
        }

        BackpackTabScanResult tab_res{};
        tab_res.tab = tab->key;
        tab_res.from_top = to_top.certain;
        tab_res.to_end = to_end.certain;
        tab_res.whole = tab_res.from_top && tab_res.to_end && loose.empty();

        BagNumberOcrFn num_ocr = [&](const ImageView& wide_img, const Rect& roi) -> std::pair<std::string, double> {
            OcrOptions opts{};
            opts.only_rec = true;
            const auto hits = detail::ocr_roi(ctx, wide_img, roi, opts);
            return hits.empty() ? std::make_pair(std::string(), 0.0)
                                : std::make_pair(common::trim_ascii(hits.front().text), hits.front().score);
        };

        int unknown_cells = 0;
        for (const auto& [place, cell] : cells) {
            const auto it = resolved_items.find(place);
            if (it == resolved_items.end()) {
                ++unknown_cells;
                continue;
            }
            // 未收录到目录（id <= 0）的卡片 OCR 兜底条目同步计入 unknown，防止下游误判完整清扫而清空 carried。
            if (it->second.first <= 0) {
                ++unknown_cells;
            }
            BackpackScannedItem item{it->second.first, it->second.second, std::nullopt, 0};
            const auto& views = listed.views(place.first, place.second);
            if (!tab->stacks) {
                item.count = 1;
            } else {
                const auto own_cnt = read_bag_number(cell.view(), num_ocr);
                std::vector<std::optional<int>> view_cnts;
                view_cnts.reserve(views.size());
                for (const auto& v : views) view_cnts.push_back(read_bag_number(v.view(), num_ocr));
                item.count = vote_stack_count(own_cnt, view_cnts);
            }
            const bool is_loose_row = (loose.find(place.first) != loose.end());
            if (is_loose_row) item.count = std::nullopt;
            if (tab->stars) {
                const int own_stars = detect_creature_stars(cell.view());
                if (is_loose_row) {
                    item.stars = own_stars;
                } else {
                    std::vector<int> view_stars;
                    view_stars.reserve(views.size());
                    for (const auto& v : views) view_stars.push_back(detect_creature_stars(v.view()));
                    item.stars = vote_creature_stars(own_stars, view_stars);
                }
            }
            tab_res.items.push_back(std::move(item));
        }

        const int unseen = tab_res.whole ? 0 : 1;
        tab_res.cells = static_cast<int>(cells.size()) + unseen;
        tab_res.unknown = unknown_cells + unseen;
        detail::emit_metric_json(ctx, build_backpack_scan_sync_metric_json(res.account_key, tab_res));
        res.tab_results.push_back(std::move(tab_res));
    }

    res.ok = !res.stopped && !res.shop_aborted;
    if (res.message.empty()) {
        res.message = res.ok ? ("背包扫描完成（已扫 " + std::to_string(res.tab_results.size()) + " 个页签）") : "背包扫描已中止";
    }
    return res;
}

bool execute_backpack_scan_action(TaskContext& ctx, std::string_view param_json) {
    const auto res = run_backpack_scan(ctx, BackpackScanConfig::from_json(param_json));
    if (res.ok) detail::emit_ok(ctx, res.message);
    else if (res.stopped) detail::emit_warn(ctx, res.message);
    else detail::emit_err(ctx, res.message);
    return res.ok;
}

} // namespace petit
