#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "petit/common/runtime/task_profile.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/perception/lexicon/ui_lexicon.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/runtime_file_utils.hpp"
#include "test_framework.hpp"

namespace {
namespace fs = std::filesystem;

void write_text_file(const fs::path& path, const std::string& content) {
    fs::create_directories(path.parent_path());
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    ofs << content;
}

struct ScopedTempDir {
    fs::path dir;
    explicit ScopedTempDir(const std::string& tag) {
        dir = fs::temp_directory_path() / ("petit_h2_" + tag);
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir, ec);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

} // namespace

PETIT_TEST(H2TaskProfileDeepMergeAndCorruptLayerFallback) {
    using namespace petit;
    using namespace petit::common;

    ScopedTempDir tmp("deep_merge");
    const fs::path pi_root = tmp.dir / "pi";

    write_text_file(pi_root / "interface.json", R"({"interface_version":2})");
    write_text_file(pi_root / "resource/data/task_profiles/routine.json", R"({
        "claim_mail": {
            "header_roi": [20, 15, 480, 120],
            "mail_tpl_thr": 0.74,
            "claim_keywords": ["领取全部", "一键领取"]
        },
        "star_visit": {
            "notice_roi": [260, 140, 760, 440]
        }
    })");
    // 热更层仅局部覆写 claim_mail.mail_tpl_thr 与新增关键词，不应抹除 header_roi 或 star_visit。
    write_text_file(pi_root / "hotfix/resource/data/task_profiles/routine.json", R"({
        "claim_mail": {
            "mail_tpl_thr": 0.81,
            "claim_keywords": ["一键领取全部"]
        }
    })");
    // overrides 层放入损坏 JSON，应安全跳过而不破坏前两层合并结果。
    write_text_file(pi_root / "overrides/data/task_profiles/routine.json", "{BROKEN_JSON!!!");

    const ResourceResolver rr = ResourceResolver::from_pi_resource_json(pi_root, R"({"path":["./resource"]})");
    const TaskProfile prof = TaskProfile::load(&rr, "task_profiles/routine.json");
    EXPECT_EQ(prof.loaded_layer_count(), std::size_t{2});

    const auto mail = prof.root().section("claim_mail");
    EXPECT_TRUE(mail.valid());
    const Rect720 hdr = mail.read_rect720("header_roi", 0, 0, 10, 10);
    EXPECT_EQ(hdr.x, 20);
    EXPECT_EQ(hdr.w, 480);
    EXPECT_TRUE(mail.read_double("mail_tpl_thr", 0.5, 0.1, 0.99) > 0.80);
    const auto kws = mail.read_string_list("claim_keywords", {"fallback"});
    EXPECT_EQ(kws.size(), std::size_t{1});
    EXPECT_EQ(kws[0], std::string("一键领取全部"));

    const auto star = prof.root().section("star_visit");
    const Rect720 notice = star.read_rect720("notice_roi", 0, 0, 10, 10);
    EXPECT_EQ(notice.x, 260);
}

PETIT_TEST(H2ProfileKeywordAndRectFreeOverrideAndFallback) {
    using namespace petit::common;

    // 热更层可自由覆盖、删减或替换词表与矩形（不再强锁只增不减），仅字段缺失时回退内置默认值。
    const TaskProfile prof = TaskProfile::from_json_layers({
        R"({"claim":{"forbid_claim_keywords":["购买","充值","祈愿"]},"glen":{"forbidden_sell_rect_hardguard":[620,625,250,90]}})",
        R"({"claim":{"forbid_claim_keywords":["充值","新氪金弹窗"]},"glen":{"forbidden_sell_rect_hardguard":[650,640,200,70]}})",
    });

    const auto claim = prof.root().section("claim");
    const std::vector<std::string> builtin_forbid = {"购买", "充值", "祈愿"};
    const auto overridden = claim.read_string_list("forbid_claim_keywords", builtin_forbid, /*allow_empty=*/true);
    EXPECT_EQ(overridden.size(), std::size_t{2});
    EXPECT_EQ(overridden[0], std::string("充值"));
    EXPECT_EQ(overridden[1], std::string("新氪金弹窗"));

    // 允许显式空数组清空（allow_empty=true）及缺失字段安全回退。
    const TaskProfile empty_override = TaskProfile::from_json_layers({
        R"({"claim":{"forbid_claim_keywords":[]}})",
    });
    EXPECT_TRUE(empty_override.root().section("claim").read_string_list("forbid_claim_keywords", builtin_forbid, true).empty());
    EXPECT_EQ(empty_override.root().section("claim").read_string_list("missing_key", builtin_forbid, true).size(), std::size_t{3});

    // 矩形允许热更自由修改位置和尺寸，非法尺寸回退内置默认值。
    const auto glen = prof.root().section("glen");
    const Rect720 rect = glen.read_rect720("forbidden_sell_rect_hardguard", 620, 625, 250, 90);
    EXPECT_EQ(rect.x, 650);
    EXPECT_EQ(rect.y, 640);
    EXPECT_EQ(rect.w, 200);
    EXPECT_EQ(rect.h, 70);

    const TaskProfile bad_rect = TaskProfile::from_json_layers({
        R"({"glen":{"forbidden_sell_rect_hardguard":[650,640,0,-10]}})",
    });
    const Rect720 fb = bad_rect.root().section("glen").read_rect720("forbidden_sell_rect_hardguard", 620, 625, 250, 90);
    EXPECT_EQ(fb.x, 620);
    EXPECT_EQ(fb.w, 250);
}

PETIT_TEST(H2RepoTaskProfilesParseCleanly) {
    using namespace petit;
    using namespace petit::common;

    const fs::path res_dir(PETIT_REPO_RESOURCE_DIR);
    ResourceResolver rr(res_dir, fs::path{});
    for (const char* name : {"task_profiles/l2_guards.json", "task_profiles/routine.json", "task_profiles/craft_shop.json"}) {
        const TaskProfile prof = TaskProfile::load(&rr, name);
        EXPECT_EQ(prof.loaded_layer_count(), std::size_t{1});
        EXPECT_TRUE(prof.has_data());
        EXPECT_EQ(prof.root().read_int("schema_version", 0, 1, 99), 1);
    }
    const TaskProfile routine = TaskProfile::load(&rr, "task_profiles/routine.json");
    const CoordMapper mapper(1920, 1080);
    const Rect mapped = routine.root().section("claim_mail").read_mapped_rect720(mapper, "header_roi", 0, 0, 1, 1);
    EXPECT_TRUE(mapped.w > 600 && mapped.h > 150);
}

PETIT_TEST(H2LayerFingerprintAndMalformedInputsGuard) {
    using namespace petit;
    using namespace petit::common;

    ScopedTempDir tmp("fp_guard");
    const fs::path pi_root = tmp.dir / "pi";
    const fs::path hf_file = pi_root / "hotfix/resource/data/task_profiles/routine.json";
    write_text_file(pi_root / "interface.json", R"({"interface_version":2})");
    write_text_file(pi_root / "resource/data/task_profiles/routine.json", R"({"claim_mail":{"mail_tpl_thr":0.74}})");
    write_text_file(hf_file, R"({"claim_mail":{"mail_tpl_thr":0.80}})");

    const ResourceResolver rr = ResourceResolver::from_pi_resource_json(pi_root, R"({"path":["./resource"]})");
    const std::string fp1 = TaskProfile::layer_fingerprint(&rr, "task_profiles/routine.json");
    EXPECT_TRUE(!fp1.empty());

    // 同路径热更写入不同内容与大小后，指纹必须变化并刷新读取结果。
    write_text_file(hf_file, R"({"claim_mail":{"mail_tpl_thr":0.91,"extra_pad":"hotfix_v2"}})");
    const std::string fp2 = TaskProfile::layer_fingerprint(&rr, "task_profiles/routine.json");
    EXPECT_TRUE(fp1 != fp2);
    const TaskProfile reloaded = TaskProfile::load(&rr, "task_profiles/routine.json");
    EXPECT_TRUE(reloaded.root().section("claim_mail").read_double("mail_tpl_thr", 0.5, 0.1, 0.99) > 0.90);

    // 超大有限 double 安全裁剪、畸形数组 [123]/[""] 回退默认、allow_empty 字符串覆写。
    const TaskProfile edge = TaskProfile::from_json_layers({R"({
        "sec": {
            "huge_pos": 1e30,
            "huge_neg": -1e30,
            "huge_rect": [1e30, -1e30, 1e30, 1e30],
            "bad_list_num": [123],
            "bad_list_mix": ["ok", 42],
            "bad_list_empty_str": [""],
            "explicit_empty": [],
            "empty_str": ""
        }
    })"});
    const auto sec = edge.root().section("sec");
    EXPECT_EQ(sec.read_int("huge_pos", 5, 1, 100), 100);
    EXPECT_EQ(sec.read_int("huge_neg", 5, 1, 100), 1);
    const Rect720 hr = sec.read_rect720("huge_rect", 1, 2, 3, 4);
    EXPECT_EQ(hr.x, 2560);
    EXPECT_EQ(hr.y, -1440);
    EXPECT_EQ(hr.w, 2560);
    EXPECT_EQ(hr.h, 1440);

    const std::vector<std::string> fb{"fallback_kw"};
    EXPECT_EQ(sec.read_string_list("bad_list_num", fb, true), fb);
    EXPECT_EQ(sec.read_string_list("bad_list_mix", fb, true), fb);
    EXPECT_EQ(sec.read_string_list("bad_list_empty_str", fb, true), fb);
    EXPECT_TRUE(sec.read_string_list("explicit_empty", fb, true).empty());
    EXPECT_EQ(sec.read_string("empty_str", "def"), std::string("def"));
    EXPECT_EQ(sec.read_string("empty_str", "def", /*allow_empty=*/true), std::string(""));
}

PETIT_TEST(H2UiLexiconMalformedRejectAndConcurrentSafety) {
    using namespace petit::perception;

    UiLexicon lex;
    const std::size_t orig_forbid_count = lex.keywords(LexiconCategory::BlockingOverlayForbid).size();
    EXPECT_TRUE(orig_forbid_count > 0u);

    // 含非字符串元素的分类数组必须整体拒绝且零脏写入。
    const auto bad = lex.load_overrides_json(R"({"blocking_overlay_forbid":[123]})", /*replace_categories=*/true);
    EXPECT_TRUE(!bad.ok());
    EXPECT_EQ(lex.keywords(LexiconCategory::BlockingOverlayForbid).size(), orig_forbid_count);

    // 并发写（replace + reset）与并发读（keywords/find_first_match/contains_any）下零数据竞争与 UAF。
    std::atomic<bool> stop{false};
    std::thread reader([&]() {
        while (!stop.load(std::memory_order_relaxed)) {
            const auto& kws = lex.keywords(LexiconCategory::BlockingOverlayForbid);
            for (const auto& kw : kws) {
                (void)kw.size();
            }
            (void)lex.find_first_match("确认充值", LexiconCategory::BlockingOverlayForbid);
            (void)lex.contains_any("立即购买", LexiconCategory::BlockingOverlayForbid);
        }
    });
    for (int i = 0; i < 40; ++i) {
        const auto ok_ov = lex.load_overrides_json(
            R"({"blocking_overlay_forbid":["自定义热更词A","自定义热更词B"]})", true);
        EXPECT_TRUE(ok_ov.ok());
        lex.reset_overrides();
    }
    stop.store(true, std::memory_order_relaxed);
    reader.join();
    EXPECT_EQ(lex.keywords(LexiconCategory::BlockingOverlayForbid).size(), orig_forbid_count);
}

PETIT_TEST(H2RuntimeFileUtilsBoundedReadFingerprintAndCache) {
    using namespace petit::common;

    ScopedTempDir tmp("runtime_file_utils");
    const fs::path sample_file = tmp.dir / "sample.txt";
    const std::string payload(5000u, 'x');
    write_text_file(sample_file, payload);

    // 1. read_bounded_file：正常读取、精确上限放行、超限清空输出、缺失与空路径失败。
    std::string content = "stale";
    EXPECT_TRUE(read_bounded_file(sample_file, 5000u, content));
    EXPECT_EQ(content.size(), std::size_t{5000});

    content = "stale_before_oversize";
    EXPECT_TRUE(!read_bounded_file(sample_file, 4999u, content));
    EXPECT_TRUE(content.empty());

    content = "stale_before_missing";
    EXPECT_TRUE(!read_bounded_file(tmp.dir / "missing.txt", 1024u, content));
    EXPECT_TRUE(content.empty());

    content = "stale_before_empty_path";
    EXPECT_TRUE(!read_bounded_file(fs::path{}, 1024u, content));
    EXPECT_TRUE(content.empty());

    // 2. file_fingerprint_token：空/nullopt 统一为 "-"，文件变更后指纹必然变化。
    EXPECT_EQ(file_fingerprint_token(fs::path{}), std::string("-"));
    EXPECT_EQ(file_fingerprint_token(std::optional<fs::path>{}), std::string("-"));
    const std::string tok1 = file_fingerprint_token(sample_file);
    const std::string tok1_opt = file_fingerprint_token(std::optional<fs::path>{sample_file});
    EXPECT_EQ(tok1, tok1_opt);
    EXPECT_TRUE(tok1.find("#5000@") != std::string::npos);

    write_text_file(sample_file, "short");
    const std::string tok2 = file_fingerprint_token(sample_file);
    EXPECT_TRUE(tok1 != tok2);
    EXPECT_TRUE(tok2.find("#5@") != std::string::npos);

    // 3. FingerprintCache / cached_by_fingerprint：命中复用、指纹变更重载、reset 失效与多线程安全。
    FingerprintCache<int> cache;
    std::atomic<int> loads{0};
    auto v1 = cache.get_or_load("fp_a", [&]() {
        loads.fetch_add(1, std::memory_order_relaxed);
        return std::make_shared<int>(101);
    });
    auto v2 = cache.get_or_load("fp_a", [&]() {
        loads.fetch_add(1, std::memory_order_relaxed);
        return std::make_shared<int>(202);
    });
    EXPECT_EQ(*v1, 101);
    EXPECT_EQ(*v2, 101);
    EXPECT_EQ(loads.load(), 1);

    auto v3 = cache.get_or_load("fp_b", [&]() {
        loads.fetch_add(1, std::memory_order_relaxed);
        return std::make_shared<int>(303);
    });
    EXPECT_EQ(*v3, 303);
    EXPECT_EQ(loads.load(), 2);

    cache.reset();
    auto v4 = cache.get_or_load("fp_b", [&]() {
        loads.fetch_add(1, std::memory_order_relaxed);
        return std::make_shared<int>(404);
    });
    EXPECT_EQ(*v4, 404);
    EXPECT_EQ(loads.load(), 3);

    struct TestCacheTag {};
    std::atomic<int> tag_loads{0};
    auto t1 = cached_by_fingerprint<int, TestCacheTag>("tag_fp_1", [&]() {
        tag_loads.fetch_add(1, std::memory_order_relaxed);
        return std::make_shared<int>(77);
    });
    auto t2 = cached_by_fingerprint<int, TestCacheTag>("tag_fp_1", [&]() {
        tag_loads.fetch_add(1, std::memory_order_relaxed);
        return std::make_shared<int>(88);
    });
    EXPECT_EQ(*t1, 77);
    EXPECT_EQ(*t2, 77);
    EXPECT_EQ(tag_loads.load(), 1);

    // 并发读写回归：多线程同时读取并轮换指纹时零崩溃且返回非空一致快照。
    FingerprintCache<int> concurrent_cache;
    std::atomic<bool> stop{false};
    std::atomic<bool> bad{false};
    std::thread reader([&]() {
        while (!stop.load(std::memory_order_relaxed)) {
            auto cur = concurrent_cache.get_or_load("steady", []() { return std::make_shared<int>(1); });
            if (cur == nullptr || *cur <= 0) {
                bad.store(true, std::memory_order_relaxed);
            }
        }
    });
    for (int i = 1; i <= 40; ++i) {
        const std::string key = (i % 2 == 0) ? "steady" : ("rot_" + std::to_string(i));
        auto val = concurrent_cache.get_or_load(key, [i]() { return std::make_shared<int>(i); });
        EXPECT_TRUE(val != nullptr && *val > 0);
    }
    stop.store(true, std::memory_order_relaxed);
    reader.join();
    EXPECT_TRUE(!bad.load());
}

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : petit::test::registry()) {
        try {
            tc.fn();
            ++passed;
        } catch (const std::exception& ex) {
            ++failed;
            std::cerr << "[FAIL] " << tc.name << ": " << ex.what() << "\n";
        }
    }
    std::cout << "[test_h2_task_profiles] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
