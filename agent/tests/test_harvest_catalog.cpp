#include "petit/harvest_catalog.hpp"
#include "petit/tasks.hpp"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>

namespace {

int g_failures = 0;

void expect_true(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failures;
    }
}

void expect_eq_str(const std::string& got, const std::string& want, const char* msg) {
    if (got != want) {
        std::cerr << "[FAIL] " << msg << " got='" << got << "' want='" << want << "'\n";
        ++g_failures;
    }
}

std::filesystem::path find_catalog_path() {
    if (const char* env_res = std::getenv("PETIT_REPO_RESOURCE_DIR"); env_res && *env_res) {
        auto p = std::filesystem::path(env_res) / "data" / "harvest_catalog.json";
        if (std::filesystem::exists(p)) return p;
        auto p2 = std::filesystem::path(env_res) / "resource" / "data" / "harvest_catalog.json";
        if (std::filesystem::exists(p2)) return p2;
    }
    for (const auto& rel : {
             std::filesystem::path("resource/resource/data/harvest_catalog.json"),
             std::filesystem::path("../resource/resource/data/harvest_catalog.json"),
             std::filesystem::path("../../resource/resource/data/harvest_catalog.json"),
         }) {
        if (std::filesystem::exists(rel)) return rel;
    }
    return {};
}

} // namespace

int main() {
    const auto path = find_catalog_path();
    expect_true(!path.empty(), "harvest_catalog.json should exist in repo resource dir");
    if (path.empty()) return 1;

    petit::HarvestCatalog catalog;
    auto loaded = catalog.load_from_file(path);
    expect_true(loaded.ok(), "load_from_file should succeed");

    // 1. 核对 317 种生物总数与三类精确分布
    expect_true(catalog.size() == 317, "total species count should be 317");
    expect_true(catalog.count_by_kind("fish") == 139, "fish count should be 139");
    expect_true(catalog.count_by_kind("shore") == 82, "shore count should be 82");
    expect_true(catalog.count_by_kind("insect") == 96, "insect count should be 96");

    // 2. 简体精确匹配 + Toast 前后缀归一
    {
        auto m = catalog.match("获得了 红纹刺鳅 ×1");
        expect_true(m.matched, "toast fish should match");
        expect_eq_str(m.canonical_name, "红纹刺鳅", "canonical fish name");
        expect_eq_str(m.kind, "fish", "fish kind");
        expect_eq_str(m.rarity, "purple", "fish rarity");
    }

    // 3. 繁体别名匹配（赶海 & 昆虫）
    {
        auto m1 = catalog.match("九孔");
        expect_true(m1.matched, "traditional shore alias should match");
        expect_eq_str(m1.canonical_name, "盘鲍", "traditional shore canonical name");
        expect_eq_str(m1.kind, "shore", "shore kind");

        auto m2 = catalog.match("獲得 蘭花螳螂 ×2");
        expect_true(m2.matched, "traditional insect alias should match");
        expect_eq_str(m2.canonical_name, "兰花螳螂", "traditional insect canonical name");
        expect_eq_str(m2.kind, "insect", "insect kind");
    }

    // 4. 英文别名大小写与全角归一
    {
        auto m = catalog.match("  Fire Eel x1 ");
        expect_true(m.matched, "english alias should match");
        expect_eq_str(m.canonical_name, "红纹刺鳅", "english alias canonical name");
    }

    // 5. 非生物物品与未知物种不误判，且保留 raw_text 供后续补词
    {
        auto m1 = catalog.match("获得 苹果 ×3");
        expect_true(!m1.matched, "apple should not match creature catalog");
        expect_eq_str(m1.raw_text, "获得 苹果 ×3", "unmatched keeps raw text");

        auto m2 = catalog.match("未知幻影新物种");
        expect_true(!m2.matched, "unknown species should not match");
        expect_eq_str(m2.raw_text, "未知幻影新物种", "unknown keeps raw text");
    }

    // 6. #1275 作物/水果/料理防误判为赶海/昆虫生物，且不影响真实生物匹配
    {
        for (const char* non_creature : {
                 "草莓", "菠萝", "凤梨", "仙人掌", "瘦小草莓", "奇异草莓",
                 "丰硕草莓", "梦幻果王草莓", "草莓奶油蛋糕", "海胆龙虾汤",
                 "独角仙米面包", "碎贝壳", "获得 草莓 ×2",
             }) {
            auto m = catalog.match(non_creature);
            expect_true(!m.matched, (std::string("non-creature must not match: ") + non_creature).c_str());
        }
        for (const char* real_creature : {"草莓蟹", "海菠萝", "海仙人掌", "海胆", "独角仙"}) {
            auto m = catalog.match(real_creature);
            expect_true(m.matched, (std::string("real creature must still match: ") + real_creature).c_str());
        }
    }

    // 7. Wave P1 交接：L3 繁体鱼名与图鉴查表归一验证
    {
        expect_eq_str(petit::normalize_fish_name("藍點銀鯧"), "蓝点银鲳", "normalize_fish_name_tw");
        expect_eq_str(petit::HarvestCatalog::normalize_lookup_text("銀鯧 ×2"), "银鲳", "harvest_catalog_tw");
    }

    if (g_failures == 0) {
        std::cout << "[PASS] test_harvest_catalog (317 species verified)\n";
        return 0;
    }
    return 1;
}
