#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "petit/types.hpp"

namespace petit {

class ResourceResolver;

// 317 种生物统一目录条目（鱼类 / 赶海 / 昆虫）
struct HarvestSpecies {
    std::string id;
    std::string kind;    // "fish" | "shore" | "insect"
    std::string name;    // 简体规范名
    std::string name_tw; // 繁体名
    std::string name_en; // 英文名
    std::string rarity;  // "gold" | "purple" | "normal"
    int rank = 1;
    int price = 0;
    std::string set_id;
    int slot_index = 0;
    std::vector<std::string> aliases;
};

// OCR 物种名归一化匹配结果；未命中时保留 raw_text 供后续补词
struct HarvestMatchResult {
    bool matched = false;
    std::string id;
    std::string canonical_name;
    std::string kind;
    std::string rarity;
    std::string raw_text;
    std::string normalized_text;
};

// 统一 317 种生物目录与 OCR 归一匹配引擎（线程安全只读查询）
class HarvestCatalog {
public:
    Result<bool> load_from_json(std::string_view json_text);
    Result<bool> load_from_file(const std::filesystem::path& path);
    Result<bool> load_default(const ResourceResolver& resolver);
    void load_non_creature_recipes_json(std::string_view recipes_json);

    // 对 OCR 原文做去噪、去 Toast 前后缀、全角转半角与小写归一
    static std::string normalize_lookup_text(std::string_view raw);

    // #1275 判断归一化文本是否属于已知非生物作物/料理/材料，防止被子串或截断回退误判为赶海/昆虫生物
    bool is_known_non_creature(std::string_view normalized_text) const;

    // 按精准归一 -> 非生物防护 -> 最长包含 -> 唯一截断回退匹配；失败返回 matched=false 并保留原文
    HarvestMatchResult match(std::string_view raw_ocr, std::string_view kind_hint = {}) const;

    bool empty() const { return species_.empty(); }
    std::size_t size() const { return species_.size(); }
    std::size_t count_by_kind(std::string_view kind) const;

    const HarvestSpecies* find_by_id(std::string_view id) const;
    const HarvestSpecies* find_by_name(std::string_view canonical_name) const;
    const std::vector<HarvestSpecies>& all() const { return species_; }

private:
    void rebuild_index();

    std::vector<HarvestSpecies> species_;
    std::unordered_map<std::string, std::size_t> by_id_;
    std::unordered_map<std::string, std::size_t> by_name_;
    // normalized_key -> species index
    std::unordered_map<std::string, std::size_t> by_norm_key_;
    // 按字节长度降序排列的 (normalized_key, species_index)，用于最长包含匹配
    std::vector<std::pair<std::string, std::size_t>> keys_by_length_desc_;
    // #1275 已知非生物名称表（作物/水果/食材/料理，排除所有真实生物规范名与别名）
    std::unordered_set<std::string> non_creature_names_;
};

} // namespace petit
