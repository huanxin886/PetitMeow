#include "petit/harvest_catalog.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>

#include "petit/json_lite.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/zh_text.hpp"

namespace petit {

namespace {

std::string trim_ws(std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) {
        sv.remove_suffix(1);
    }
    return std::string(sv);
}

bool starts_with(std::string_view s, std::string_view p) {
    return s.size() >= p.size() && s.substr(0, p.size()) == p;
}

bool ends_with(std::string_view s, std::string_view suf) {
    return s.size() >= suf.size() && s.substr(s.size() - suf.size()) == suf;
}

std::size_t count_utf8_codepoints(std::string_view s) {
    std::size_t count = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0u) != 0x80u) ++count;
    }
    return count;
}

bool is_ascii_only(std::string_view s) {
    for (unsigned char c : s) {
        if (c >= 0x80u) return false;
    }
    return true;
}

// 剥离尾部数量标记，如 "x1" / "×2" / "*3" / "+1"
void strip_trailing_quantity(std::string& s) {
    // 先剥离末尾数字
    std::size_t end = s.size();
    while (end > 0 && std::isdigit(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    if (end == s.size()) return;
    const std::string_view head(s.data(), end);
    if (ends_with(head, "×")) {
        // U+00D7 为 UTF-8 2 字节乘号
        s.resize(end - std::string_view("×").size());
    } else if (ends_with(head, "✕") || ends_with(head, "✖")) {
        // UTF-8 3 字节乘号
        s.resize(end - 3);
    } else if (!head.empty() && (head.back() == 'x' || head.back() == 'X' ||
                                 head.back() == '*' || head.back() == '+')) {
        s.resize(end - 1);
    }
}

} // namespace

std::string HarvestCatalog::normalize_lookup_text(std::string_view raw) {
    const std::string simp = normalize_zh_recipe_name(raw);
    std::string cleaned;
    cleaned.reserve(simp.size());

    // 全角 ASCII（U+FF01..U+FF5E）折叠为半角，去除空白与常见中英文标点
    const auto* bytes = reinterpret_cast<const unsigned char*>(simp.data());
    const std::size_t n = simp.size();
    for (std::size_t i = 0; i < n;) {
        const unsigned char b0 = bytes[i];
        if (b0 < 0x80u) {
            if (std::isalnum(b0)) {
                cleaned.push_back(static_cast<char>(std::tolower(b0)));
            }
            ++i;
            continue;
        }
        // 全角空格 U+3000 (E3 80 80) 或中文标点 U+3001..U+301F
        if (i + 2 < n && b0 == 0xE3u && bytes[i + 1] == 0x80u && bytes[i + 2] <= 0x9Fu) {
            i += 3;
            continue;
        }
        // 全角 ASCII U+FF01..U+FF5E (EF BC 81 .. EF BD 9E)
        if (i + 2 < n && b0 == 0xEFu && (bytes[i + 1] == 0xBCu || bytes[i + 1] == 0xBDu)) {
            const std::uint32_t cp =
                ((static_cast<std::uint32_t>(b0) & 0x0Fu) << 12) |
                ((static_cast<std::uint32_t>(bytes[i + 1]) & 0x3Fu) << 6) |
                (static_cast<std::uint32_t>(bytes[i + 2]) & 0x3Fu);
            if (cp >= 0xFF01u && cp <= 0xFF5Eu) {
                const unsigned char ascii = static_cast<unsigned char>(cp - 0xFEE0u);
                if (std::isalnum(ascii)) {
                    cleaned.push_back(static_cast<char>(std::tolower(ascii)));
                }
                i += 3;
                continue;
            }
        }
        // 常见中英文间隔点/乘号保留给后续数量剥离，其余 UTF-8 字符按字节长度完整复制
        std::size_t len = 1;
        if ((b0 & 0xE0u) == 0xC0u) len = 2;
        else if ((b0 & 0xF0u) == 0xE0u) len = 3;
        else if ((b0 & 0xF8u) == 0xF0u) len = 4;
        if (i + len > n) break;

        const std::string_view ch(simp.data() + i, len);
        // 跳过常见全角标点与间隔符，但保留乘号给 strip_trailing_quantity
        if (ch == "·" || ch == "•" || ch == "—" || ch == "…" ||
            ch == "“" || ch == "”" || ch == "‘" || ch == "’") {
            i += len;
            continue;
        }
        cleaned.append(ch);
        i += len;
    }

    // 剥离 Toast 常见前缀（反复剥离以应对 "新获得了..." 等组合）
    static constexpr std::string_view kPrefixes[] = {
        "获得了", "獲得了", "获得", "獲得", "拾取了", "拾取", "采集了", "采集",
        "捕到了", "钓到了", "釣到了", "新图鉴", "新圖鑑", "new", "新",
    };
    bool stripped = true;
    while (stripped) {
        stripped = false;
        for (std::string_view p : kPrefixes) {
            if (starts_with(cleaned, p) && cleaned.size() > p.size()) {
                cleaned.erase(0, p.size());
                stripped = true;
                break;
            }
        }
    }

    strip_trailing_quantity(cleaned);

    // 最终去掉残留乘号
    for (std::string_view sym : {"×", "✕", "✖"}) {
        std::size_t pos = 0;
        while ((pos = cleaned.find(sym, pos)) != std::string::npos) {
            cleaned.erase(pos, sym.size());
        }
    }

    return cleaned;
}

Result<bool> HarvestCatalog::load_from_json(std::string_view json_text) {
    auto parsed = parse_json(json_text);
    if (!parsed.ok()) {
        return Result<bool>::failure("harvest_catalog: json parse failed: " + parsed.error);
    }
    const JsonValue& root = parsed.value;
    const JsonValue* arr = root.find("species");
    if (!arr || !arr->is_array()) {
        return Result<bool>::failure("harvest_catalog: missing 'species' array");
    }

    std::vector<HarvestSpecies> loaded;
    loaded.reserve(arr->as_array().size());
    for (const JsonValue& item : arr->as_array()) {
        if (!item.is_object()) continue;
        HarvestSpecies sp;
        if (const auto* v = item.find("id")) sp.id = v->as_string();
        if (const auto* v = item.find("kind")) sp.kind = v->as_string();
        if (const auto* v = item.find("name")) sp.name = v->as_string();
        if (const auto* v = item.find("name_tw")) sp.name_tw = v->as_string();
        if (const auto* v = item.find("name_en")) sp.name_en = v->as_string();
        if (const auto* v = item.find("rarity")) sp.rarity = v->as_string_or("normal");
        if (const auto* v = item.find("rank")) sp.rank = v->as_int(1);
        if (const auto* v = item.find("price")) sp.price = v->as_int(0);
        if (const auto* v = item.find("set")) sp.set_id = v->as_string();
        if (const auto* v = item.find("slot_index")) sp.slot_index = v->as_int(0);
        if (const auto* al = item.find("aliases"); al && al->is_array()) {
            for (const JsonValue& a : al->as_array()) {
                if (a.is_string() && !a.as_string().empty()) {
                    sp.aliases.push_back(a.as_string());
                }
            }
        }
        if (!sp.id.empty() && !sp.name.empty() && !sp.kind.empty()) {
            loaded.push_back(std::move(sp));
        }
    }

    if (loaded.empty()) {
        return Result<bool>::failure("harvest_catalog: empty species list");
    }
    species_ = std::move(loaded);
    rebuild_index();
    return Result<bool>::success(true);
}

Result<bool> HarvestCatalog::load_from_file(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return Result<bool>::failure("harvest_catalog: cannot open " + path.string());
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return load_from_json(oss.str());
}

Result<bool> HarvestCatalog::load_default(const ResourceResolver& resolver) {
    const auto path = resolver.resolve_data("harvest_catalog.json");
    if (!path.has_value()) {
        return Result<bool>::failure("harvest_catalog: data/harvest_catalog.json not found");
    }
    auto res = load_from_file(*path);
    if (!res.ok()) return res;
    if (const auto recipes_path = resolver.resolve_data("cuisine_recipes.json"); recipes_path.has_value()) {
        std::ifstream ifs(*recipes_path, std::ios::binary);
        if (ifs.is_open()) {
            std::ostringstream oss;
            oss << ifs.rdbuf();
            load_non_creature_recipes_json(oss.str());
        }
    }
    return res;
}

void HarvestCatalog::load_non_creature_recipes_json(std::string_view recipes_json) {
    auto parsed = parse_json(recipes_json);
    if (!parsed.ok() || !parsed.value.is_array()) return;
    for (const JsonValue& item : parsed.value.as_array()) {
        if (!item.is_object()) continue;
        for (const char* field : {"name", "id"}) {
            if (const auto* v = item.find(field); v && v->is_string()) {
                const std::string norm = normalize_lookup_text(v->as_string());
                if (!norm.empty() && by_norm_key_.find(norm) == by_norm_key_.end()) {
                    non_creature_names_.insert(norm);
                }
            }
        }
    }
}

bool HarvestCatalog::is_known_non_creature(std::string_view normalized_text) const {
    if (normalized_text.empty()) return false;
    const std::string key(normalized_text);
    // 真实生物规范名与别名永远优先，绝不被误杀
    if (by_norm_key_.find(key) != by_norm_key_.end()) return false;
    if (non_creature_names_.find(key) != non_creature_names_.end()) return true;

    // 作物品质/大小前缀剥离（如 瘦小草莓 / 奇异草莓 / 丰硕草莓 / 梦幻果王草莓）
    static constexpr std::string_view kCropGradePrefixes[] = {
        "梦幻果王", "果王", "瘦小", "奇异", "丰硕", "特大", "巨型", "精品", "新鲜",
    };
    for (std::string_view p : kCropGradePrefixes) {
        if (starts_with(key, p) && key.size() > p.size()) {
            const std::string rest(key.substr(p.size()));
            if (non_creature_names_.find(rest) != non_creature_names_.end()) {
                return true;
            }
        }
    }

    // 常见料理成品后缀（防止含生物食材名的料理如 海胆龙虾汤 / 独角仙米面包 / 草莓奶油蛋糕 命中子串匹配）
    static constexpr std::string_view kDishSuffixes[] = {
        "蛋糕", "面包", "披萨", "汉堡", "三明治", "沙拉", "果汁", "果茶", "花茶",
        "奶茶", "奶昔", "布丁", "饼干", "冰淇淋", "炒饭", "烩饭", "拉面", "寿司",
        "烤串", "果酱", "汽水", "苏打", "浓汤", "龙虾汤", "鲜汤", "米饭", "意面",
    };
    for (std::string_view suf : kDishSuffixes) {
        if (ends_with(key, suf) && key.size() > suf.size()) {
            return true;
        }
    }
    return false;
}

void HarvestCatalog::rebuild_index() {
    by_id_.clear();
    by_name_.clear();
    by_norm_key_.clear();
    keys_by_length_desc_.clear();
    non_creature_names_.clear();

    auto register_key = [&](std::string_view raw_key, std::size_t idx) {
        const std::string norm = normalize_lookup_text(raw_key);
        if (norm.empty()) return;
        // 规范名先入表，别名不覆盖已有规范名冲突
        by_norm_key_.emplace(norm, idx);
    };

    for (std::size_t i = 0; i < species_.size(); ++i) {
        const auto& sp = species_[i];
        by_id_[sp.id] = i;
        by_name_[sp.name] = i;
        register_key(sp.name, i);
    }
    for (std::size_t i = 0; i < species_.size(); ++i) {
        const auto& sp = species_[i];
        if (!sp.name_tw.empty()) register_key(sp.name_tw, i);
        if (!sp.name_en.empty()) register_key(sp.name_en, i);
        for (const auto& alias : sp.aliases) {
            register_key(alias, i);
        }
    }

    // #1275 内置已知非生物作物/水果/材料表（自动剔除与真实生物冲突项）
    static constexpr std::string_view kBuiltinNonCreatures[] = {
        "草莓", "菠萝", "凤梨", "仙人掌", "苹果", "橘子", "橙子", "柠檬", "桃子",
        "西瓜", "葡萄", "蓝莓", "香蕉", "樱桃", "椰子", "芒果", "梨", "石榴",
        "番茄", "土豆", "胡萝卜", "南瓜", "小麦", "玉米", "洋葱", "辣椒", "茄子",
        "蘑菇", "香菇", "松茸", "碎贝壳", "贝壳", "海草", "海带", "木材", "木头",
        "石头", "矿石", "泥土", "杂草", "树枝", "野花", "花瓣", "牛奶", "鸡蛋",
        "黄油", "面粉", "砂糖", "蜂蜜", "咖啡豆", "茶叶", "奶油", "芝士",
        "草莓奶油蛋糕", "海胆龙虾汤", "独角仙米面包",
    };
    for (std::string_view item : kBuiltinNonCreatures) {
        const std::string norm = normalize_lookup_text(item);
        if (!norm.empty() && by_norm_key_.find(norm) == by_norm_key_.end()) {
            non_creature_names_.insert(norm);
        }
    }

    keys_by_length_desc_.reserve(by_norm_key_.size());
    for (const auto& [k, idx] : by_norm_key_) {
        keys_by_length_desc_.emplace_back(k, idx);
    }
    std::sort(keys_by_length_desc_.begin(), keys_by_length_desc_.end(),
              [](const auto& a, const auto& b) {
                  if (a.first.size() != b.first.size()) return a.first.size() > b.first.size();
                  return a.first < b.first;
              });
}

HarvestMatchResult HarvestCatalog::match(std::string_view raw_ocr, std::string_view kind_hint) const {
    HarvestMatchResult res;
    res.raw_text = trim_ws(raw_ocr);
    res.normalized_text = normalize_lookup_text(res.raw_text);
    if (res.normalized_text.empty() || species_.empty()) {
        return res;
    }

    auto fill_match = [&](std::size_t idx) {
        const auto& sp = species_[idx];
        res.matched = true;
        res.id = sp.id;
        res.canonical_name = sp.name;
        res.kind = sp.kind;
        res.rarity = sp.rarity;
        return res;
    };

    // 1. 精确归一匹配
    if (auto it = by_norm_key_.find(res.normalized_text); it != by_norm_key_.end()) {
        if (kind_hint.empty() || species_[it->second].kind == kind_hint) {
            return fill_match(it->second);
        }
        // 即使 kind_hint 不同，精确命中已知生物名仍优于误判为未识别
        return fill_match(it->second);
    }

    // #1275 已知非生物作物/料理/材料防护：禁止在子串或截断回退阶段误判为赶海/昆虫生物
    if (is_known_non_creature(res.normalized_text)) {
        return res;
    }

    // 2. 最长包含匹配（用于整行 Toast 包含前缀/杂字时，要求候选名足够长以防误匹配）
    for (const auto& [key, idx] : keys_by_length_desc_) {
        if (!kind_hint.empty() && species_[idx].kind != kind_hint) continue;
        const bool ascii = is_ascii_only(key);
        const std::size_t cp = count_utf8_codepoints(key);
        if ((ascii && cp < 4) || (!ascii && cp < 2)) continue;
        if (res.normalized_text.find(key) != std::string::npos) {
            return fill_match(idx);
        }
    }

    // 3. 唯一截断前缀/后缀回退（仅当截断文本 >= 2 个非 ASCII 字符或 >= 5 个 ASCII 字符且唯一命中）
    const bool query_ascii = is_ascii_only(res.normalized_text);
    const std::size_t query_cp = count_utf8_codepoints(res.normalized_text);
    if ((query_ascii && query_cp >= 5) || (!query_ascii && query_cp >= 2)) {
        std::size_t unique_idx = species_.size();
        bool ambiguous = false;
        for (const auto& [key, idx] : keys_by_length_desc_) {
            if (!kind_hint.empty() && species_[idx].kind != kind_hint) continue;
            if (key.size() <= res.normalized_text.size()) continue;
            if (starts_with(key, res.normalized_text) || ends_with(key, res.normalized_text)) {
                if (unique_idx == species_.size()) {
                    unique_idx = idx;
                } else if (unique_idx != idx) {
                    ambiguous = true;
                    break;
                }
            }
        }
        if (!ambiguous && unique_idx < species_.size()) {
            return fill_match(unique_idx);
        }
    }

    return res;
}

std::size_t HarvestCatalog::count_by_kind(std::string_view kind) const {
    std::size_t count = 0;
    for (const auto& sp : species_) {
        if (sp.kind == kind) ++count;
    }
    return count;
}

const HarvestSpecies* HarvestCatalog::find_by_id(std::string_view id) const {
    auto it = by_id_.find(std::string(id));
    return (it != by_id_.end()) ? &species_[it->second] : nullptr;
}

const HarvestSpecies* HarvestCatalog::find_by_name(std::string_view canonical_name) const {
    auto it = by_name_.find(std::string(canonical_name));
    return (it != by_name_.end()) ? &species_[it->second] : nullptr;
}

} // namespace petit
