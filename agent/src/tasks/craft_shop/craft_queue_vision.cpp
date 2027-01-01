#include "petit/craft_queue.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <limits>
#include <queue>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "petit/common/math/stats.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/number_parse.hpp"
#include "petit/zh_text.hpp"
#include "../task_internal.hpp"

namespace petit {
namespace {

constexpr std::string_view kTableWord = "手工图桌";
constexpr std::string_view kDetailWord = "家具详情";
constexpr std::string_view kMaterialsWord = "需要材料";
constexpr std::string_view kConfirmWord = "确认制作";
constexpr std::string_view kDoneWord = "制作完成";
constexpr std::string_view kMoreWord = "继续制作";

std::vector<std::uint32_t> decode_utf8(std::string_view s) {
    std::vector<std::uint32_t> cps;
    cps.reserve(s.size());
    for (std::size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80u) {
            cps.push_back(c);
            ++i;
        } else if ((c & 0xE0u) == 0xC0u && i + 1 < s.size()) {
            cps.push_back(((c & 0x1Fu) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3Fu));
            i += 2;
        } else if ((c & 0xF0u) == 0xE0u && i + 2 < s.size()) {
            cps.push_back(((c & 0x0Fu) << 12) |
                          ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
                          (static_cast<unsigned char>(s[i + 2]) & 0x3Fu));
            i += 3;
        } else if ((c & 0xF8u) == 0xF0u && i + 3 < s.size()) {
            cps.push_back(((c & 0x07u) << 18) |
                          ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 12) |
                          ((static_cast<unsigned char>(s[i + 2]) & 0x3Fu) << 6) |
                          (static_cast<unsigned char>(s[i + 3]) & 0x3Fu));
            i += 4;
        } else {
            ++i;
        }
    }
    return cps;
}

void append_utf8(std::string& out, std::uint32_t cp) {
    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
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

int count_cjk_chars(std::string_view s) {
    int count = 0;
    for (std::uint32_t cp : decode_utf8(s)) {
        if (cp >= 0x4E00u && cp <= 0x9FFFu) ++count;
    }
    return count;
}

const std::unordered_map<std::uint32_t, std::uint32_t>& misread_map() {
    static const std::unordered_map<std::uint32_t, std::uint32_t> kMap = []() {
        const auto from = decode_utf8("国膨吡帯鬢茧漿菱鱂");
        const auto to = decode_utf8("围嘭嘭带鬓萤浆萎鳉");
        std::unordered_map<std::uint32_t, std::uint32_t> m;
        for (std::size_t i = 0; i < std::min(from.size(), to.size()); ++i) m.emplace(from[i], to[i]);
        return m;
    }();
    return kMap;
}

struct MarkComponent {
    int w = 0;
    int h = 0;
    int area = 0;
    double cx = 0.0;
    double cy = 0.0;
};

// 8 连通分量及质心统计（精确对齐 cv2.connectedComponentsWithStats）。
std::vector<MarkComponent> connected_components_with_centroids(const ImageView& binary_mask) {
    std::vector<MarkComponent> comps;
    if (binary_mask.empty()) return comps;
    const int w = binary_mask.width();
    const int h = binary_mask.height();
    std::vector<std::uint8_t> vis(static_cast<std::size_t>(w * h), 0u);
    std::queue<std::pair<int, int>> q;

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::size_t sidx = static_cast<std::size_t>(y * w + x);
            if (vis[sidx] != 0u || binary_mask.ptr(x, y)[0] == 0u) continue;
            vis[sidx] = 1u;
            q.emplace(x, y);
            int x0 = x, x1 = x, y0 = y, y1 = y, area = 0;
            double sx = 0.0, sy = 0.0;
            while (!q.empty()) {
                const auto [cx, cy] = q.front();
                q.pop();
                x0 = std::min(x0, cx);
                x1 = std::max(x1, cx);
                y0 = std::min(y0, cy);
                y1 = std::max(y1, cy);
                ++area;
                sx += static_cast<double>(cx);
                sy += static_cast<double>(cy);
                for (int dy = -1; dy <= 1; ++dy) {
                    const int ny = cy + dy;
                    if (ny < 0 || ny >= h) continue;
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int nx = cx + dx;
                        if ((dx == 0 && dy == 0) || nx < 0 || nx >= w) continue;
                        const std::size_t nidx = static_cast<std::size_t>(ny * w + nx);
                        if (vis[nidx] == 0u && binary_mask.ptr(nx, ny)[0] != 0u) {
                            vis[nidx] = 1u;
                            q.emplace(nx, ny);
                        }
                    }
                }
            }
            comps.push_back(MarkComponent{x1 - x0 + 1, y1 - y0 + 1, area,
                                          sx / static_cast<double>(area), sy / static_cast<double>(area)});
        }
    }
    return comps;
}

struct OcrTextItem {
    std::string key;
    double left = 0.0;
    double cx = 0.0;
    double cy = 0.0;
};

bool parse_material_ratio(std::string_view text, int& out_held, int& out_need) noexcept {
    const std::size_t slash = text.find('/');
    if (slash == std::string_view::npos || slash == 0u || slash + 1u >= text.size()) return false;
    const auto lhs = text.substr(0, slash);
    const auto rhs = text.substr(slash + 1u);
    auto digits_only = [](std::string_view sv) {
        return !sv.empty() && std::all_of(sv.begin(), sv.end(), [](char c) { return c >= '0' && c <= '9'; });
    };
    if (!digits_only(lhs) || !digits_only(rhs)) return false;
    const auto h = common::parse_int(lhs);
    const auto n = common::parse_int(rhs);
    if (!h.has_value() || !n.has_value() || *h < 0 || *n <= 0) return false;
    out_held = *h;
    out_need = *n;
    return true;
}

bool parse_result_name_and_count(std::string_view concat, std::string& out_name_key, int& out_count) {
    static constexpr std::array<std::string_view, 4> kSeps = {"\xc3\x97", "\xe2\x9c\x95", "x", "X"};
    for (std::string_view sep : kSeps) {
        const std::size_t pos = concat.rfind(sep);
        if (pos == std::string_view::npos || pos == 0u) continue;
        const std::string_view suf = concat.substr(pos + sep.size());
        if (suf.empty() || suf.front() < '1' || suf.front() > '9') continue;
        if (!std::all_of(suf.begin(), suf.end(), [](char c) { return c >= '0' && c <= '9'; })) continue;
        const auto parsed = common::parse_int(suf);
        if (!parsed.has_value() || *parsed < 1) continue;
        out_name_key = std::string(concat.substr(0, pos));
        out_count = *parsed;
        return true;
    }
    return false;
}

std::optional<std::string> resolve_furniture_exact(const CraftQueueCatalog& catalog, std::string_view key) {
    if (key.empty()) return std::nullopt;
    if (catalog.has_furniture_names()) return catalog.match_furniture(key);
    return (count_cjk_chars(key) >= 2) ? std::optional<std::string>(std::string(key)) : std::nullopt;
}

std::optional<std::string> resolve_detail_name(TaskContext& ctx,
                                               const ImageView& frame_bgr,
                                               const std::vector<OcrTextItem>& texts,
                                               const OcrTextItem& heading,
                                               const CraftQueueCatalog& catalog) {
    const double line_y = heading.cy - static_cast<double>(kCraftQueueNameAbove);
    for (const auto& t : texts) {
        // 严格校验左边界对齐「需要材料」，杜绝长名拆行后的尾部子串（如「双色雏菊盆栽」->「雏菊盆栽」）误命中。
        if (std::abs(t.cy - line_y) < static_cast<double>(kCraftQueueNameHalf) &&
            std::abs(t.left - heading.left) < static_cast<double>(kCraftQueueNameBegins)) {
            if (auto m = resolve_furniture_exact(catalog, t.key); m.has_value()) return m;
        }
    }
    const Rect roi = Rect{
        std::max(0, static_cast<int>(std::lround(heading.left)) - 8),
        std::max(0, static_cast<int>(std::lround(line_y)) - kCraftQueueNameHalf),
        kCraftQueueNameWidth + 8,
        2 * kCraftQueueNameHalf,
    }.clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.empty()) return std::nullopt;
    std::string concat;
    for (const auto& h : detail::ocr_roi(ctx, frame_bgr, roi)) {
        if (h.score >= kCraftQueueMinTextScore) concat += h.text;
    }
    return resolve_furniture_exact(catalog, craft_queue_text_key(concat));
}

bool is_valid_session_id(std::string_view session) noexcept {
    if (session.empty() || session.size() > 64u) return false;
    return std::all_of(session.begin(), session.end(), [](unsigned char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
               (ch >= '0' && ch <= '9') || ch == '-' || ch == '_';
    });
}

} // namespace

// ============================================================================
// CraftPlan / CraftListPage / CraftDetailPage / CraftQueueCatalog
// ============================================================================

Result<CraftPlan> CraftPlan::parse_json(std::string_view json_text) {
    const auto parsed = ::petit::parse_json(json_text.empty() ? std::string_view("{}") : json_text);
    if (!parsed.ok()) {
        return Result<CraftPlan>::failure(ErrorCode::TaskInvalidConfig, "家具制作参数 JSON 解析失败: " + parsed.error);
    }
    return parse_value(parsed.value);
}

Result<CraftPlan> CraftPlan::parse_value(const JsonValue& root) {
    if (!root.is_object()) {
        return Result<CraftPlan>::failure(ErrorCode::TaskInvalidConfig, "家具制作参数必须是 JSON 对象。");
    }
    const auto* sess_v = root.find("session");
    const std::string session = (sess_v && sess_v->is_string()) ? common::trim_ascii(sess_v->as_string()) : std::string();
    if (!is_valid_session_id(session)) {
        return Result<CraftPlan>::failure(ErrorCode::TaskInvalidConfig, "家具制作缺少有效的会话编号。");
    }
    const auto* queue_v = root.find("queue");
    if (queue_v == nullptr) {
        queue_v = root.find("orders");
    }
    if (queue_v == nullptr || !queue_v->is_array() || queue_v->as_array().empty()) {
        return Result<CraftPlan>::failure(ErrorCode::TaskInvalidConfig, "制作队列是空的。");
    }
    const auto& arr = queue_v->as_array();
    if (static_cast<int>(arr.size()) > kCraftQueueMaxOrders) {
        return Result<CraftPlan>::failure(ErrorCode::TaskInvalidConfig,
                                          "制作队列最多 " + std::to_string(kCraftQueueMaxOrders) + " 种家具。");
    }

    CraftPlan plan{session, {}};
    plan.orders.reserve(arr.size());
    std::unordered_set<std::string> seen_names;
    std::unordered_set<std::string> seen_ids;

    for (const auto& entry : arr) {
        if (!entry.is_object()) {
            return Result<CraftPlan>::failure(ErrorCode::TaskInvalidConfig, "制作队列项格式无效。");
        }
        const auto* name_v = entry.find("name");
        const std::string name = (name_v && name_v->is_string()) ? common::trim_ascii(name_v->as_string()) : std::string();
        if (name.empty()) {
            return Result<CraftPlan>::failure(ErrorCode::TaskInvalidConfig, "制作队列里有一项没有家具名字。");
        }
        const auto* count_v = entry.find("count");
        const double raw_num = (count_v && count_v->is_number()) ? count_v->as_double(-1.0) : -1.0;
        if (!std::isfinite(raw_num) || std::floor(raw_num) != raw_num ||
            raw_num < 1.0 || raw_num > static_cast<double>(kCraftQueueMaxWanted)) {
            return Result<CraftPlan>::failure(ErrorCode::TaskInvalidConfig,
                                              "「" + name + "」的制作数量要是 1 到 " +
                                                  std::to_string(kCraftQueueMaxWanted) + " 的整数。");
        }
        std::string id;
        if (const auto* id_v = entry.find("id"); id_v != nullptr) {
            if (id_v->is_string()) id = common::trim_ascii(id_v->as_string());
            else if (id_v->is_number()) id = std::to_string(id_v->as_int64(0));
        }
        if (!seen_names.insert(name).second) {
            return Result<CraftPlan>::failure(ErrorCode::TaskInvalidConfig, "制作队列里有重复的家具。");
        }
        if (!id.empty() && !seen_ids.insert(id).second) {
            return Result<CraftPlan>::failure(ErrorCode::TaskInvalidConfig, "制作队列里有重复的家具编号。");
        }
        plan.orders.push_back(CraftOrder{std::move(id), name, static_cast<int>(raw_num), 0, "waiting", {}});
    }
    return Result<CraftPlan>::success(std::move(plan));
}

const CraftCard* CraftListPage::find_card(std::string_view name) const noexcept {
    const CraftCard* found = nullptr;
    for (const auto& c : cards) {
        if (c.name == name) {
            if (found != nullptr) return nullptr;
            found = &c;
        }
    }
    return found;
}

int CraftDetailPage::limit() const noexcept {
    if (!enabled || materials.empty()) return 0;
    int lim = kCraftQueueMaxCount;
    for (const auto& m : materials) {
        if (m.need <= 0) return 0;
        lim = std::min(lim, m.held / m.need);
    }
    return std::max(0, lim);
}

void CraftQueueCatalog::add_furniture_name(std::string_view name, std::string_view id) {
    const std::string trimmed = common::trim_ascii(name);
    const std::string key = craft_queue_text_key(trimmed);
    if (key.empty()) return;
    furniture_by_key_[key] = trimmed;
    const std::string clean_id = common::trim_ascii(id);
    if (clean_id.empty()) return;
    if (ambiguous_furniture_id_keys_.find(key) != ambiguous_furniture_id_keys_.end()) return;
    const auto it = furniture_id_by_key_.find(key);
    if (it == furniture_id_by_key_.end()) {
        furniture_id_by_key_.emplace(key, clean_id);
    } else if (it->second != clean_id) {
        furniture_id_by_key_.erase(it);
        ambiguous_furniture_id_keys_.insert(key);
    }
}

void CraftQueueCatalog::add_material_name(std::string_view name) {
    const std::string trimmed = common::trim_ascii(name);
    const std::string key = craft_queue_text_key(trimmed);
    if (!key.empty()) material_by_key_[key] = trimmed;
}

bool CraftQueueCatalog::load_from_catalog_json(std::string_view json_text) {
    const auto parsed = ::petit::parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return false;
    const auto* items = parsed.value.find("items");
    if (items == nullptr || !items->is_array()) return false;
    for (const auto& item : items->as_array()) {
        if (!item.is_object()) continue;
        const auto* n = item.find("n");
        const auto* t = item.find("t");
        if (!n || !n->is_string() || !t || !t->is_string()) continue;
        const std::string& tab = t->as_string();
        if (common::ieq_ascii(tab, "Furniture")) {
            std::string item_id;
            if (const auto* id_v = item.find("id"); id_v != nullptr) {
                if (id_v->is_string()) {
                    const std::string raw_id = common::trim_ascii(id_v->as_string());
                    const auto num = common::parse_int(raw_id);
                    if (!raw_id.empty() && (!num.has_value() || *num > 0)) {
                        item_id = raw_id;
                    }
                } else if (id_v->is_number()) {
                    const std::int64_t id_num = id_v->as_int64(0);
                    if (id_num > 0) item_id = std::to_string(id_num);
                }
            }
            add_furniture_name(n->as_string(), item_id);
        } else if (common::ieq_ascii(tab, "Planting") || common::ieq_ascii(tab, "Consumables") ||
                   common::ieq_ascii(tab, "Other")) {
            add_material_name(n->as_string());
        }
    }
    return !furniture_by_key_.empty();
}

bool CraftQueueCatalog::load_from_resolver(const ResourceResolver* resolver) {
    if (resolver == nullptr) return false;
    const auto path = resolver->resolve_model("mobile_exp/backpack_item_catalog.json");
    if (!path.has_value()) return false;
    std::ifstream ifs(*path, std::ios::binary);
    if (!ifs.is_open()) return false;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return load_from_catalog_json(oss.str());
}

std::optional<std::string> CraftQueueCatalog::match_furniture(std::string_view normalized_key) const {
    const auto it = furniture_by_key_.find(std::string(normalized_key));
    return (it != furniture_by_key_.end()) ? std::optional<std::string>(it->second) : std::nullopt;
}

std::optional<std::string> CraftQueueCatalog::lookup_id_by_name(std::string_view name) const {
    const std::string key = craft_queue_text_key(name);
    if (key.empty() || ambiguous_furniture_id_keys_.find(key) != ambiguous_furniture_id_keys_.end()) {
        return std::nullopt;
    }
    const auto it = furniture_id_by_key_.find(key);
    if (it == furniture_id_by_key_.end() || it->second.empty()) {
        return std::nullopt;
    }
    return it->second;
}

std::string CraftQueueCatalog::resolve_material(std::string_view normalized_key) const {
    std::size_t best_len = 0;
    const std::string* best_name = nullptr;
    for (const auto& [k, canonical] : material_by_key_) {
        if (k.size() > best_len && common::ends_with(normalized_key, k)) {
            best_len = k.size();
            best_name = &canonical;
        }
    }
    return (best_name != nullptr) ? *best_name : std::string(normalized_key);
}

// ============================================================================
// 视觉原语实现
// ============================================================================

std::string craft_queue_text_key(std::string_view raw) {
    const std::string zh = common::compact_ascii_ws(normalize_zh_ocr(raw));
    if (zh.empty()) return {};
    const auto& mp = misread_map();
    std::string out;
    out.reserve(zh.size());
    for (std::uint32_t cp : decode_utf8(zh)) {
        const auto it = mp.find(cp);
        append_utf8(out, (it != mp.end()) ? it->second : cp);
    }
    return out;
}

std::optional<int> parse_craft_bubble_quantity(std::string_view text) noexcept {
    const std::string c = common::compact_ascii_ws(text);
    if (c.empty() || c.size() > 2u || c.front() < '1' || c.front() > '9') return std::nullopt;
    int val = 0;
    for (char ch : c) {
        if (ch < '0' || ch > '9') return std::nullopt;
        val = val * 10 + (ch - '0');
    }
    return (val >= 1 && val <= kCraftQueueMaxCount) ? std::optional<int>(val) : std::nullopt;
}

std::pair<bool, bool> detect_craft_card_marks(const ImageView& frame_bgr, double name_x, double name_y) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return {false, false};
    const int left = std::max(0, static_cast<int>(std::lround(name_x)) + kCraftQueueMarkX - kCraftQueueMarkHalf);
    const int top = std::max(kCraftQueueListTop,
                             static_cast<int>(std::lround(name_y)) + kCraftQueueMarkHigh - kCraftQueueMarkHalf);
    const int right = std::min(frame_bgr.width(), left + 2 * kCraftQueueMarkHalf);
    const int bottom = std::min(frame_bgr.height(),
                                std::max(top, static_cast<int>(std::lround(name_y)) + kCraftQueueMarkLow + kCraftQueueMarkHalf));
    if (right <= left || bottom <= top) return {false, false};

    const Image gray = to_gray8(frame_bgr.subview({left, top, right - left, bottom - top}));
    Image dark(gray.width(), gray.height(), PixelFormat::Gray8, 0);
    for (int y = 0; y < gray.height(); ++y) {
        for (int x = 0; x < gray.width(); ++x) {
            if (gray.row(y)[x] < kCraftQueueMarkDark) dark.row(y)[x] = 255;
        }
    }

    bool crafted = false;
    bool carried = false;
    for (const auto& c : connected_components_with_centroids(dark.view())) {
        if (c.w < kCraftQueueMarkWMin || c.w > kCraftQueueMarkWMax ||
            c.h < kCraftQueueMarkHMin || c.h > kCraftQueueMarkHMax) {
            continue;
        }
        const double abs_cx = static_cast<double>(left) + c.cx;
        const double abs_cy = static_cast<double>(top) + c.cy;
        if (std::abs(abs_cx - (name_x + kCraftQueueMarkX)) > kCraftQueueMarkOff) continue;
        const bool at_low = std::abs(abs_cy - (name_y + kCraftQueueMarkLow)) <= kCraftQueueMarkOff;
        const bool at_high = std::abs(abs_cy - (name_y + kCraftQueueMarkHigh)) <= kCraftQueueMarkOff;
        if (!at_low && !at_high) continue;
        const double filled = static_cast<double>(c.area) / static_cast<double>(c.w * c.h);
        if (filled <= kCraftQueueCheckFillsMax && at_low) crafted = true;
        else if (filled >= kCraftQueueBagFillsMin) carried = true;
    }
    return {crafted, carried};
}

bool is_craft_detail_confirm_enabled(const ImageView& frame_bgr, Point confirm_center) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    const Rect roi = Rect{confirm_center.x + kCraftQueuePillDx - 2, confirm_center.y - 2, 5, 5}
                         .clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.empty()) return false;
    const Image gray = to_gray8(frame_bgr.subview(roi));
    std::vector<double> vals;
    vals.reserve(static_cast<std::size_t>(gray.width() * gray.height()));
    for (int y = 0; y < gray.height(); ++y) {
        for (int x = 0; x < gray.width(); ++x) vals.push_back(static_cast<double>(gray.row(y)[x]));
    }
    return !vals.empty() && common::median_small(vals) <= kCraftQueuePillDarkMax;
}

std::optional<Rect> detect_craft_quantity_bubble_roi(const ImageView& frame_bgr, Point confirm_center) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return std::nullopt;
    const Rect band = Rect{
        confirm_center.x + kCraftQueueBubbleBandRel.x, confirm_center.y + kCraftQueueBubbleBandRel.y,
        kCraftQueueBubbleBandRel.w, kCraftQueueBubbleBandRel.h,
    }.clamped(frame_bgr.width(), frame_bgr.height());
    if (band.empty()) return std::nullopt;

    const ImageView bv = frame_bgr.subview(band);
    Image mask(band.w, band.h, PixelFormat::Gray8, 0);
    const int ch = bv.channels();
    for (int y = 0; y < band.h; ++y) {
        const std::uint8_t* sr = bv.row(y);
        std::uint8_t* dr = mask.row(y);
        for (int x = 0; x < band.w; ++x) {
            const std::uint8_t* p = sr + static_cast<std::size_t>(x * ch);
            std::uint8_t h = 0, s = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, s, v);
            if (h >= kCraftQueueBubbleHsvHMin && h <= kCraftQueueBubbleHsvHMax &&
                s >= kCraftQueueBubbleHsvSMin && s <= kCraftQueueBubbleHsvSMax &&
                v >= kCraftQueueBubbleHsvVMin && v <= kCraftQueueBubbleHsvVMax) {
                dr[x] = 255;
            }
        }
    }

    std::vector<ComponentStat> found;
    for (const auto& c : connected_components(mask.view())) {
        if (c.area > kCraftQueueBubbleMinArea &&
            c.w > kCraftQueueBubbleWMin && c.w < kCraftQueueBubbleWMax &&
            c.h > kCraftQueueBubbleHMin && c.h < kCraftQueueBubbleHMax) {
            found.push_back(c);
        }
    }
    if (found.size() != 1u) return std::nullopt;
    const auto& b = found.front();
    const int iw = b.w - 2 * kCraftQueueBubbleInsideSide;
    if (iw <= 0) return std::nullopt;
    const Rect inside = Rect{band.x + b.x + kCraftQueueBubbleInsideSide,
                             band.y + b.y + kCraftQueueBubbleInsideTop, iw, kCraftQueueBubbleInsideH}
                            .clamped(frame_bgr.width(), frame_bgr.height());
    return inside.empty() ? std::nullopt : std::optional<Rect>(inside);
}

std::optional<int> read_craft_bubble_count(TaskContext& ctx, const ImageView& frame_bgr, const CraftDetailPage& detail) {
    if (ctx.ocr == nullptr || frame_bgr.empty()) return std::nullopt;
    const auto roi = detect_craft_quantity_bubble_roi(frame_bgr, detail.confirm_center);
    if (!roi.has_value()) return std::nullopt;
    OcrOptions opts{};
    opts.only_rec = true;
    std::string concat;
    for (const auto& h : detail::ocr_roi(ctx, frame_bgr, *roi, opts)) {
        if (h.score >= kCraftQueueMinBubbleOcrScore) concat += common::trim_ascii(h.text);
    }
    return parse_craft_bubble_quantity(concat);
}

bool has_craft_quantity_bar(const ImageView& frame_bgr,
                            Point confirm_center,
                            const CraftQueueStepperOffsets& offsets) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    const std::array<std::pair<int, int>, 2> deltas = {{
        {offsets.minus_dx, offsets.minus_dy},
        {offsets.plus_dx, offsets.plus_dy},
    }};
    for (const auto& [dx, dy] : deltas) {
        const Rect roi = Rect{confirm_center.x + dx - 3, confirm_center.y + dy + 7, 7, 2}
                             .clamped(frame_bgr.width(), frame_bgr.height());
        if (roi.empty()) continue;
        const Image gray = to_gray8(frame_bgr.subview(roi));
        double sum = 0.0;
        const int total = gray.width() * gray.height();
        for (int y = 0; y < gray.height(); ++y) {
            for (int x = 0; x < gray.width(); ++x) sum += static_cast<double>(gray.row(y)[x]);
        }
        if (total > 0 && (sum / static_cast<double>(total)) < kCraftQueueHasBarGrayMax) return true;
    }
    return false;
}

CraftPageSnapshot parse_craft_page(TaskContext& ctx, const ImageView& frame_bgr, const CraftQueueCatalog& catalog) {
    CraftPageSnapshot snap{};
    if (ctx.ocr == nullptr || frame_bgr.empty()) return snap;
    std::vector<OcrTextItem> texts;
    for (const auto& h : detail::ocr_roi(ctx, frame_bgr, {0, 0, frame_bgr.width(), frame_bgr.height()})) {
        if (h.score < kCraftQueueMinTextScore || h.box.empty()) continue;
        const std::string key = craft_queue_text_key(h.text);
        if (!key.empty()) {
            texts.push_back(OcrTextItem{key, static_cast<double>(h.box.x),
                                        h.box.x + h.box.w * 0.5, h.box.y + h.box.h * 0.5});
        }
    }

    bool has_detail_head = false;
    bool has_table_head = false;
    for (const auto& t : texts) {
        if (t.cy < kCraftQueueHeadY) {
            if (t.key == kDetailWord) has_detail_head = true;
            if (t.key == kTableWord) has_table_head = true;
        }
    }

    if (has_detail_head) {
        const OcrTextItem* heading = nullptr;
        const OcrTextItem* confirm = nullptr;
        for (const auto& t : texts) {
            if (!heading && t.key.find(kMaterialsWord) != std::string::npos) heading = &t;
            if (!confirm && t.key.find(kConfirmWord) != std::string::npos) confirm = &t;
        }
        if (!heading || !confirm) return snap;
        const auto name = resolve_detail_name(ctx, frame_bgr, texts, *heading, catalog);
        if (!name.has_value()) return snap;

        std::vector<const OcrTextItem*> rows;
        const double y_lo = heading->cy + 20.0;
        const double y_hi = confirm->cy + kCraftQueueBubbleBandRel.y;
        const double x_lo = heading->left + kCraftQueueMaterialIconDx;
        for (const auto& t : texts) {
            if (t.cy > y_lo && t.cy < y_hi && t.cx > x_lo) rows.push_back(&t);
        }

        std::vector<CraftMaterial> materials;
        int cjk_rows = 0;
        for (const OcrTextItem* r : rows) {
            if (count_cjk_chars(r->key) > 0) ++cjk_rows;
            int held = 0, need = 0;
            if (!parse_material_ratio(r->key, held, need)) continue;
            std::vector<const OcrTextItem*> beside;
            for (const OcrTextItem* cand : rows) {
                if (std::abs(cand->cy - r->cy) < 12.0 && cand->left < r->left && count_cjk_chars(cand->key) > 0) {
                    beside.push_back(cand);
                }
            }
            if (beside.size() != 1u) return snap;
            materials.push_back(CraftMaterial{catalog.resolve_material(beside.front()->key), held, need});
        }
        if (materials.empty() || cjk_rows != static_cast<int>(materials.size())) return snap;

        snap.kind = CraftPageKind::Detail;
        snap.detail.name = *name;
        snap.detail.materials = std::move(materials);
        snap.detail.confirm_center = Point{static_cast<int>(std::lround(confirm->cx)),
                                           static_cast<int>(std::lround(confirm->cy))};
        snap.detail.enabled = is_craft_detail_confirm_enabled(frame_bgr, snap.detail.confirm_center);
        return snap;
    }

    if (has_table_head) {
        snap.kind = CraftPageKind::List;
        double best_left = std::numeric_limits<double>::infinity();
        for (const auto& t : texts) {
            if (t.cy < kCraftQueueHeadY && t.key != kTableWord && t.left < best_left) {
                best_left = t.left;
                snap.list.tab = t.key;
            }
        }
        const double foot = static_cast<double>(frame_bgr.height() - kCraftQueueListFoot);
        for (const auto& t : texts) {
            if (t.cy <= kCraftQueueListTop || t.cy >= foot) continue;
            if (auto m = resolve_furniture_exact(catalog, t.key); m.has_value()) {
                const auto [crafted, carried] = detect_craft_card_marks(frame_bgr, t.cx, t.cy);
                snap.list.cards.push_back(CraftCard{*m, t.cx, t.cy, crafted, carried});
            } else if (count_cjk_chars(t.key) > 1) {
                snap.list.unread.push_back(t.key);
            }
        }
        return snap;
    }

    const OcrTextItem* title = nullptr;
    const OcrTextItem* more = nullptr;
    for (const auto& t : texts) {
        if (!title && t.key == kDoneWord && t.cy < 200.0) title = &t;
        if (!more && t.key == kMoreWord) more = &t;
    }
    if (!title || !more) return snap;

    std::vector<const OcrTextItem*> line_items;
    for (const auto& t : texts) {
        const double dy = t.cy - title->cy;
        if (dy > 50.0 && dy < 110.0) line_items.push_back(&t);
    }
    std::sort(line_items.begin(), line_items.end(), [](const auto* a, const auto* b) { return a->left < b->left; });
    std::string concat;
    for (const auto* item : line_items) concat += item->key;

    snap.kind = CraftPageKind::Result;
    snap.result.more_center = Point{static_cast<int>(std::lround(more->cx)), static_cast<int>(std::lround(more->cy))};
    std::string name_key;
    int cnt = 0;
    if (parse_result_name_and_count(concat, name_key, cnt)) {
        if (auto canonical = resolve_furniture_exact(catalog, name_key); canonical.has_value()) {
            snap.result.name = std::move(*canonical);
            snap.result.count = cnt;
        }
    }
    return snap;
}

bool same_craft_page(const CraftPageSnapshot& a, const CraftPageSnapshot& b) noexcept {
    if (a.kind != b.kind || a.kind == CraftPageKind::None) return false;
    if (a.kind == CraftPageKind::Detail) {
        return a.detail.name == b.detail.name && a.detail.materials == b.detail.materials &&
               a.detail.enabled == b.detail.enabled;
    }
    if (a.kind == CraftPageKind::Result) {
        return a.result.name == b.result.name && a.result.count == b.result.count;
    }
    return true;
}

std::optional<int> read_craft_quantity(TaskContext& ctx,
                                       const ImageView& frame_bgr,
                                       const CraftDetailPage& detail,
                                       const CraftQueueCatalog& catalog,
                                       const CraftQueueStepperOffsets& offsets) {
    // 必须复核仍在同一 CraftDetailPage，杜绝离页或切卡后误触 limit==1 兜底。
    const CraftPageSnapshot cur = parse_craft_page(ctx, frame_bgr, catalog);
    CraftPageSnapshot expected{CraftPageKind::Detail, {}, detail, {}};
    if (!same_craft_page(cur, expected)) return std::nullopt;
    if (const auto cnt = read_craft_bubble_count(ctx, frame_bgr, cur.detail); cnt.has_value()) return cnt;
    if (detail.limit() == 1 && !has_craft_quantity_bar(frame_bgr, cur.detail.confirm_center, offsets)) return 1;
    return std::nullopt;
}

std::optional<int> read_clear_craft_count(TaskContext& ctx,
                                          const CraftDetailPage& detail,
                                          const CraftQueueCatalog& catalog,
                                          const CraftQueueStepperOffsets& offsets,
                                          int max_looks,
                                          double poll_wait_s,
                                          Image* out_last_frame) {
    if (ctx.frames == nullptr) return std::nullopt;
    const int looks = std::clamp(max_looks, 2, 32);
    std::optional<int> last;
    for (int i = 0; i < looks && !ctx.should_stop(); ++i) {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            last = std::nullopt;
        } else {
            const auto cnt = read_craft_quantity(ctx, cap.value.view(), detail, catalog, offsets);
            if (out_last_frame != nullptr) *out_last_frame = cap.value.clone();
            if (cnt.has_value() && last.has_value() && *cnt == *last) return cnt;
            last = cnt;
        }
        if (ctx.clock != nullptr && poll_wait_s > 0.0 && i + 1 < looks) ctx.clock->sleep_s(poll_wait_s);
    }
    return std::nullopt;
}

double craft_list_frame_diff(const ImageView& a_bgr, const ImageView& b_bgr) {
    if (a_bgr.empty() || b_bgr.empty() ||
        a_bgr.width() != b_bgr.width() || a_bgr.height() != b_bgr.height() ||
        a_bgr.channels() < 3 || b_bgr.channels() < 3) {
        return 255.0;
    }
    const int y0 = std::clamp(kCraftQueueListTop, 0, a_bgr.height());
    const int y1 = std::clamp(a_bgr.height() - kCraftQueueListFoot, y0, a_bgr.height());
    if (y1 <= y0) return 255.0;
    double sum = 0.0;
    const std::size_t total = static_cast<std::size_t>(y1 - y0) * static_cast<std::size_t>(a_bgr.width()) * 3u;
    const int ca = a_bgr.channels(), cb = b_bgr.channels();
    for (int y = y0; y < y1; ++y) {
        const std::uint8_t* ra = a_bgr.row(y);
        const std::uint8_t* rb = b_bgr.row(y);
        for (int x = 0; x < a_bgr.width(); ++x) {
            const std::uint8_t* pa = ra + static_cast<std::size_t>(x * ca);
            const std::uint8_t* pb = rb + static_cast<std::size_t>(x * cb);
            sum += std::abs(static_cast<int>(pa[0]) - static_cast<int>(pb[0])) +
                   std::abs(static_cast<int>(pa[1]) - static_cast<int>(pb[1])) +
                   std::abs(static_cast<int>(pa[2]) - static_cast<int>(pb[2]));
        }
    }
    return sum / static_cast<double>(std::max<std::size_t>(1u, total));
}

bool has_materials_for_one_more(const std::vector<CraftMaterial>& materials, int made_in_batch) noexcept {
    if (materials.empty()) return false;
    for (const auto& m : materials) {
        if (m.need <= 0) return false;
        const std::int64_t rem = static_cast<std::int64_t>(m.held) -
                                 static_cast<std::int64_t>(m.need) * static_cast<std::int64_t>(made_in_batch);
        if (rem < static_cast<std::int64_t>(m.need)) return false;
    }
    return true;
}

std::map<std::string, int> compute_craft_lacking(const std::vector<CraftMaterial>& materials,
                                                 int made_in_batch,
                                                 int remaining_left) {
    std::map<std::string, int> out;
    if (remaining_left <= 0) return out;
    for (const auto& m : materials) {
        const std::int64_t after = static_cast<std::int64_t>(m.held) -
                                   static_cast<std::int64_t>(m.need) * static_cast<std::int64_t>(made_in_batch);
        const std::int64_t deficit = static_cast<std::int64_t>(m.need) * static_cast<std::int64_t>(remaining_left) - after;
        if (deficit > 0) out[m.name] = static_cast<int>(std::min<std::int64_t>(deficit, std::numeric_limits<int>::max()));
    }
    return out;
}

} // namespace petit
