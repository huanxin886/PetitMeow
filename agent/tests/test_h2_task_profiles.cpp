#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "petit/coastal/coastal_obstacle_avoidance.hpp"
#include "petit/coastal/large_dock_escape.hpp"
#include "petit/common/runtime/task_profile.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "petit/fixed_fishing_helper.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/perception/lexicon/ui_lexicon.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/runtime_file_utils.hpp"
#include "test_framework.hpp"

namespace {
namespace fs = std::filesystem;

bool near_eq(double a, double b, double eps = 1e-6) {
    return std::fabs(a - b) <= eps;
}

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
    for (const char* name : {"task_profiles/l2_guards.json",
                             "task_profiles/routine.json",
                             "task_profiles/craft_shop.json",
                             "task_profiles/fishing.json",
                             "task_profiles/flower.json",
                             "task_profiles/woodcutting.json",
                             "task_profiles/nav.json"}) {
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

PETIT_TEST(H2RepoFishingAndFlowerProfilesMatchCppDefaults) {
    using namespace petit;

    const fs::path res_dir(PETIT_REPO_RESOURCE_DIR);
    ResourceResolver rr(res_dir, fs::path{});

    // 1. 验证仓库自带 fishing.json 全 10 个段可正常解析且开箱默认值与 C++ 默认结构体完全一致。
    const auto fish = load_fishing_tuning_profile(&rr);
    EXPECT_TRUE(fish != nullptr);
    EXPECT_TRUE(fish->has_data);
    EXPECT_EQ(fish->schema_version, 1);

    const FishingTuningProfile def_fish{};
    // pier_tuning（抽样覆盖 45 项首尾与关键物理阈值）
    EXPECT_EQ(fish->pier_tuning.texture_filter_enabled, def_fish.pier_tuning.texture_filter_enabled);
    EXPECT_EQ(fish->pier_tuning.texture_grad_thr, def_fish.pier_tuning.texture_grad_thr);
    EXPECT_TRUE(near_eq(fish->pier_tuning.tidal_ratio_guard, def_fish.pier_tuning.tidal_ratio_guard));
    EXPECT_EQ(fish->pier_tuning.under_feet_min_px, def_fish.pier_tuning.under_feet_min_px);
    EXPECT_TRUE(near_eq(fish->pier_tuning.pure_yaw_k_ocean, def_fish.pier_tuning.pure_yaw_k_ocean));
    EXPECT_TRUE(near_eq(fish->pier_tuning.v037_micro_sweep_step_720, def_fish.pier_tuning.v037_micro_sweep_step_720));

    // pond_tuning（含最优默认值与 44 项 pond_hot_tuning 零钳制自检）
    EXPECT_TRUE(near_eq(fish->pond_tuning.hot_reload_interval_s, def_fish.pond_tuning.hot_reload_interval_s));
    EXPECT_EQ(fish->pond_tuning.water_watch_slice_ms, def_fish.pond_tuning.water_watch_slice_ms);
    EXPECT_TRUE(near_eq(fish->pond_tuning.confirm_min_score, def_fish.pond_tuning.confirm_min_score));
    EXPECT_TRUE(near_eq(fish->pond_tuning.wl_min_fish_cy_720, def_fish.pond_tuning.wl_min_fish_cy_720));
    EXPECT_TRUE(near_eq(fish->pond_tuning.wl_max_fish_cy_720, def_fish.pond_tuning.wl_max_fish_cy_720));
    EXPECT_TRUE(near_eq(fish->pond_tuning.wl_max_fish_dist_720, def_fish.pond_tuning.wl_max_fish_dist_720));
    EXPECT_TRUE(near_eq(fish->pond_tuning.cruise_step_s, def_fish.pond_tuning.cruise_step_s));
    EXPECT_TRUE(near_eq(fish->pond_tuning.post_reel_wait_s, def_fish.pond_tuning.post_reel_wait_s));
    EXPECT_EQ(fish->pond_tuning.post_fish_pitch_passes, def_fish.pond_tuning.post_fish_pitch_passes);
    EXPECT_EQ(fish->pond_tuning.running_mode, def_fish.pond_tuning.running_mode);
    EXPECT_EQ(fish->pond_tuning.running_mode_target_laps, def_fish.pond_tuning.running_mode_target_laps);
    EXPECT_TRUE(!fish->pond_parse_report.has_clamps());
    EXPECT_TRUE(fish->pond_parse_report.applied_count >= 70);

    // white_line & pond_white_line
    EXPECT_EQ(fish->white_line.dead_end_mode, std::string("stop"));
    EXPECT_EQ(fish->white_line.corner_arm_min_px, def_fish.white_line.corner_arm_min_px);
    EXPECT_TRUE(near_eq(fish->white_line.stall_confirm_s, def_fish.white_line.stall_confirm_s));
    EXPECT_EQ(fish->pond_white_line.dead_end_mode, std::string("uturn"));
    EXPECT_EQ(fish->pond_white_line.up_straight_guard_px, def_fish.pond_white_line.up_straight_guard_px);

    // bite_detect
    EXPECT_TRUE(near_eq(fish->bite_detect.cast_btn.tier1_min_ratio, def_fish.bite_detect.cast_btn.tier1_min_ratio));
    EXPECT_EQ(fish->bite_detect.cast_btn.tier2_confirm_frames, def_fish.bite_detect.cast_btn.tier2_confirm_frames);
    EXPECT_TRUE(near_eq(fish->bite_detect.thresholds.cc_threshold, def_fish.bite_detect.thresholds.cc_threshold));
    EXPECT_TRUE(near_eq(fish->bite_detect.thresholds.gold_ring_ratio_threshold,
                        def_fish.bite_detect.thresholds.gold_ring_ratio_threshold));
    EXPECT_TRUE(near_eq(fish->bite_detect.calm_baseline_delay_s, def_fish.bite_detect.calm_baseline_delay_s));
    EXPECT_TRUE(near_eq(fish->bite_detect.patrol_calm_baseline_delay_s, def_fish.bite_detect.patrol_calm_baseline_delay_s));
    EXPECT_TRUE(near_eq(fish->bite_detect.wait_bite_fast_poll_s, def_fish.bite_detect.wait_bite_fast_poll_s));

    // reel
    EXPECT_TRUE(near_eq(fish->reel.ordinary_tap_down_s, def_fish.reel.ordinary_tap_down_s));
    EXPECT_TRUE(near_eq(fish->reel.initial_lift_hold_s, def_fish.reel.initial_lift_hold_s));
    EXPECT_EQ(fish->reel.redline_clear_confirm_frames, def_fish.reel.redline_clear_confirm_frames);
    EXPECT_TRUE(near_eq(fish->reel.round_lock_pad_x_720, def_fish.reel.round_lock_pad_x_720));
    EXPECT_EQ(fish->reel.toast_dark_luma_max, def_fish.reel.toast_dark_luma_max);
    EXPECT_TRUE(near_eq(fish->reel.toast_xor_ratio_min, def_fish.reel.toast_xor_ratio_min));

    // cast_aim（aim_verify_step + fixed_fishing + 3 套 cast_strategy）
    EXPECT_TRUE(near_eq(fish->cast_aim.aim_verify_step.centered_hit_dist_720,
                        def_fish.cast_aim.aim_verify_step.centered_hit_dist_720));
    EXPECT_TRUE(near_eq(fish->cast_aim.aim_verify_step.nudge_gain, def_fish.cast_aim.aim_verify_step.nudge_gain));
    EXPECT_EQ(fish->cast_aim.fixed_fishing.max_recenter_iters, def_fish.cast_aim.fixed_fishing.max_recenter_iters);
    EXPECT_TRUE(near_eq(fish->cast_aim.fixed_fishing.max_fish_bearing_deg,
                        def_fish.cast_aim.fixed_fishing.max_fish_bearing_deg));
    for (const CastStrategy st : {CastStrategy::V034Classic, CastStrategy::V037FastPrecise, CastStrategy::V040Adaptive}) {
        const auto expected = resolve_cast_strategy_profile(st);
        const auto actual = fish->cast_aim.strategy(st);
        EXPECT_TRUE(near_eq(actual.high_conf_instant_score, expected.high_conf_instant_score));
        EXPECT_TRUE(near_eq(actual.fast_first_jump_frac, expected.fast_first_jump_frac));
        EXPECT_TRUE(near_eq(actual.min_solid_conf, expected.min_solid_conf));
        EXPECT_EQ(actual.max_solid_center_nudges, expected.max_solid_center_nudges);
        EXPECT_EQ(actual.reel_immediate_hold_on_bite, expected.reel_immediate_hold_on_bite);
        EXPECT_EQ(actual.post_cast_pitch_passes, expected.post_cast_pitch_passes);
    }

    // pond_nav / line_route / coastal_avoid
    EXPECT_EQ(fish->pond_nav.max_lost_frames, def_fish.pond_nav.max_lost_frames);
    EXPECT_TRUE(near_eq(fish->pond_nav.cast_distance_720, def_fish.pond_nav.cast_distance_720));
    EXPECT_TRUE(near_eq(fish->pond_nav.ring_water_min, def_fish.pond_nav.ring_water_min));
    EXPECT_EQ(fish->pond_nav.water_l1_tol, def_fish.pond_nav.water_l1_tol);
    EXPECT_EQ(fish->line_route.line_tophat_kernel_px, def_fish.line_route.line_tophat_kernel_px);
    EXPECT_TRUE(near_eq(fish->line_route.bridge_max_span_720, def_fish.line_route.bridge_max_span_720));
    EXPECT_TRUE(near_eq(fish->line_route.vo_min_disp_divisor, def_fish.line_route.vo_min_disp_divisor));
    EXPECT_TRUE(near_eq(fish->coastal_avoid.inland_nudge_min_ocean_ratio,
                        def_fish.coastal_avoid.inland_nudge_min_ocean_ratio));
    EXPECT_TRUE(near_eq(fish->coastal_avoid.dock_ocean_penalty_weight,
                        def_fish.coastal_avoid.dock_ocean_penalty_weight));

    // 2. 验证仓库自带 flower.json 全 2 个段开箱默认值与 C++ 默认值完全一致。
    const auto flower = load_flower_tuning_profile(&rr);
    EXPECT_TRUE(flower != nullptr);
    EXPECT_TRUE(flower->has_data);
    EXPECT_EQ(flower->schema_version, 1);

    const FlowerTuningProfile def_flower{};
    EXPECT_EQ(flower->flower_picking.patrol_only, def_flower.flower_picking.patrol_only);
    EXPECT_EQ(flower->flower_picking.harvest_sides, def_flower.flower_picking.harvest_sides);
    EXPECT_EQ(flower->flower_picking.steps_per_stop, def_flower.flower_picking.steps_per_stop);
    EXPECT_TRUE(near_eq(flower->flower_picking.hold_pickup_seconds, def_flower.flower_picking.hold_pickup_seconds));
    EXPECT_EQ(flower->flower_picking.dead_end_mode, def_flower.flower_picking.dead_end_mode);
    EXPECT_TRUE(near_eq(flower->flower_picking.side_turn_radius, def_flower.flower_picking.side_turn_radius));
    EXPECT_TRUE(near_eq(flower->flower_picking.realign_wait_s, def_flower.flower_picking.realign_wait_s));
    EXPECT_EQ(flower->white_line.dead_end_mode, def_flower.white_line.dead_end_mode);
    EXPECT_EQ(flower->white_line.corner_arm_min_px, def_flower.white_line.corner_arm_min_px);
}

PETIT_TEST(H2FishingAndFlowerLayerMergeHotReloadAndAliases) {
    using namespace petit;
    using namespace petit::common;

    ScopedTempDir tmp("fish_flower_hotreload");
    const fs::path pi_root = tmp.dir / "pi";
    const fs::path fish_base = pi_root / "resource/data/task_profiles/fishing.json";
    const fs::path fish_hotfix = pi_root / "hotfix/resource/data/task_profiles/fishing.json";
    const fs::path fish_override = pi_root / "overrides/data/task_profiles/fishing.json";
    const fs::path flower_base = pi_root / "resource/data/task_profiles/flower.json";
    const fs::path flower_hotfix = pi_root / "hotfix/resource/data/task_profiles/flower.json";
    const fs::path flower_override = pi_root / "overrides/data/task_profiles/flower.json";

    write_text_file(pi_root / "interface.json", R"({"interface_version":2})");
    // 复刻仓库真实基础层显式带 running_mode=false / running_mode_target_laps=0，验证上层别名 patrol_only / target_laps 能正常覆盖。
    write_text_file(fish_base, R"({
        "schema_version": 1,
        "pier_tuning": { "texture_grad_thr": 15, "step_mag": 0.72 },
        "pond_tuning": { "running_mode": false, "running_mode_target_laps": 0, "confirm_min_score": 52.0 },
        "bite_detect": { "cc_threshold": 0.78, "safety_refine_stride": 5, "calm_baseline_delay_s": 0.20, "patrol_calm_baseline_delay_s": 0.15 },
        "reel": { "initial_lift_hold_s": 1.25 },
        "cast_aim": {
            "aim_verify_step": { "nudge_gain": 0.72 },
            "cast_strategy": { "v037_fast_precise": { "min_solid_conf": 0.62, "max_solid_center_nudges": 3 } }
        },
        "line_route": { "line_v_min": 150 },
        "coastal_avoid": { "dock_ocean_penalty_weight": 150.0 }
    })");
    write_text_file(fish_hotfix, R"({
        "pier_tuning": { "texture_grad_thr": 22 },
        "pond_tuning": { "patrol_only": true, "target_laps": 4 },
        "bite_detect": { "cc_threshold": 0.84, "patrol_calm_baseline_delay_s": 0.32 },
        "cast_aim": { "cast_strategy": { "v037_fast_precise": { "min_solid_conf": 0.71 } } }
    })");
    write_text_file(fish_override, R"({
        "reel": { "initial_lift_hold_s": 1.60 },
        "line_route": { "line_v_min": 175 }
    })");

    write_text_file(flower_base, R"({
        "schema_version": 1,
        "flower_picking": { "harvest_sides": "left", "steps_per_stop": 3, "hold_pickup_seconds": 0.95 },
        "white_line": { "dead_end_mode": "uturn", "corner_arm_min_px": 30 }
    })");
    write_text_file(flower_hotfix, R"({
        "flower_picking": { "steps_per_stop": 4 },
        "white_line": { "corner_arm_min_px": 36 }
    })");
    write_text_file(flower_override, R"({
        "flower_picking": { "harvest_sides": "right" }
    })");

    const ResourceResolver rr = ResourceResolver::from_pi_resource_json(pi_root, R"({"path":["./resource"]})");

    // 校验三层深度合并、pond_tuning 别名覆盖基础规范键、patrol_calm_baseline_delay_s 独立热调。
    const std::string fish_fp1 = TaskProfile::layer_fingerprint(&rr, "task_profiles/fishing.json");
    const auto f1 = load_fishing_tuning_profile(&rr);
    EXPECT_EQ(f1->pier_tuning.texture_grad_thr, 22);
    EXPECT_TRUE(near_eq(f1->pier_tuning.step_mag, 0.72));
    EXPECT_TRUE(f1->pond_tuning.running_mode);
    EXPECT_EQ(f1->pond_tuning.running_mode_target_laps, 4);
    EXPECT_TRUE(near_eq(f1->pond_tuning.confirm_min_score, 52.0));
    EXPECT_TRUE(near_eq(f1->bite_detect.thresholds.cc_threshold, 0.84));
    EXPECT_EQ(f1->bite_detect.safety_refine_stride, 5);
    EXPECT_TRUE(near_eq(f1->bite_detect.calm_baseline_delay_s, 0.20));
    EXPECT_TRUE(near_eq(f1->bite_detect.patrol_calm_baseline_delay_s, 0.32));
    EXPECT_TRUE(near_eq(f1->reel.initial_lift_hold_s, 1.60));
    EXPECT_TRUE(near_eq(f1->cast_aim.aim_verify_step.nudge_gain, 0.72));
    EXPECT_TRUE(near_eq(f1->cast_aim.strategy(CastStrategy::V037FastPrecise).min_solid_conf, 0.71));
    EXPECT_EQ(f1->cast_aim.strategy(CastStrategy::V037FastPrecise).max_solid_center_nudges, 3);
    EXPECT_EQ(f1->line_route.line_v_min, 175);
    EXPECT_TRUE(near_eq(f1->coastal_avoid.dock_ocean_penalty_weight, 150.0));

    const std::string flower_fp1 = TaskProfile::layer_fingerprint(&rr, "task_profiles/flower.json");
    const auto fl1 = load_flower_tuning_profile(&rr);
    EXPECT_EQ(fl1->flower_picking.harvest_sides, std::string("right"));
    EXPECT_EQ(fl1->flower_picking.steps_per_stop, 4);
    EXPECT_TRUE(near_eq(fl1->flower_picking.hold_pickup_seconds, 0.95));
    EXPECT_EQ(fl1->white_line.dead_end_mode, std::string("uturn"));
    EXPECT_EQ(fl1->white_line.corner_arm_min_px, 36);

    // 原地修改 hotfix 层文件后，layer_fingerprint 必须变化且缓存自动失效重读最新值。
    write_text_file(fish_hotfix, R"({
        "pier_tuning": { "texture_grad_thr": 31 },
        "bite_detect": { "cc_threshold": 0.91 },
        "pond_nav": { "max_lost_frames": 7 },
        "_hotfix_rev": "fishing_hotfix_v2_longer_payload"
    })");
    const std::string fish_fp2 = TaskProfile::layer_fingerprint(&rr, "task_profiles/fishing.json");
    EXPECT_TRUE(fish_fp1 != fish_fp2);
    const auto f2 = load_fishing_tuning_profile(&rr);
    EXPECT_EQ(f2->pier_tuning.texture_grad_thr, 31);
    EXPECT_TRUE(near_eq(f2->bite_detect.thresholds.cc_threshold, 0.91));
    EXPECT_EQ(f2->pond_nav.max_lost_frames, 7);

    write_text_file(flower_hotfix, R"({
        "flower_picking": { "steps_per_stop": 5, "hold_pickup_seconds": 1.15 },
        "white_line": { "corner_arm_min_px": 44 },
        "_hotfix_rev": "flower_hotfix_v2_longer_payload"
    })");
    const std::string flower_fp2 = TaskProfile::layer_fingerprint(&rr, "task_profiles/flower.json");
    EXPECT_TRUE(flower_fp1 != flower_fp2);
    const auto fl2 = load_flower_tuning_profile(&rr);
    EXPECT_EQ(fl2->flower_picking.steps_per_stop, 5);
    EXPECT_TRUE(near_eq(fl2->flower_picking.hold_pickup_seconds, 1.15));
    EXPECT_EQ(fl2->white_line.corner_arm_min_px, 44);
}

PETIT_TEST(H2FishingAndFlowerSafeClampingAndMalformedFallback) {
    using namespace petit;
    using namespace petit::common;

    const TaskProfile bad_fish_prof = TaskProfile::from_json_layers({R"({
        "schema_version": 999,
        "pier_tuning": { "texture_grad_thr": 1e30, "step_mag": -99.0, "texture_filter_enabled": "not_a_bool" },
        "pond_tuning": { "water_watch_slice_ms": -50, "post_fish_pitch_passes": 99, "confirm_min_score": "wrong_type" },
        "white_line": { "dead_end_mode": "invalid_mode", "stall_min_window_s": 4.2, "stall_confirm_s": 2.0 },
        "bite_detect": { "patrol_calm_baseline_delay_s": -1.5 },
        "reel": { "toast_window_s": 2.0, "toast_fresh_cutoff_s": 9.0, "redline_clear_confirm_frames": 0 },
        "pond_nav": { "area_720_min": 180.0, "area_720_max": 120.0 },
        "line_route": { "line_tophat_kernel_px": 40, "cruise_bend_mag": 999.0 },
        "coastal_avoid": { "inland_nudge_min_ocean_ratio": -5.0, "dock_inland_grass_cap": 5.0 }
    })"});

    const FishingTuningProfile fish = FishingTuningProfile::from_task_profile(bad_fish_prof);
    const FishingTuningProfile def_fish{};
    EXPECT_EQ(fish.schema_version, 99);
    EXPECT_EQ(fish.pier_tuning.texture_grad_thr, 60);
    EXPECT_TRUE(near_eq(fish.pier_tuning.step_mag, 0.45));
    EXPECT_EQ(fish.pier_tuning.texture_filter_enabled, def_fish.pier_tuning.texture_filter_enabled);
    EXPECT_EQ(fish.pond_tuning.water_watch_slice_ms, 20);
    EXPECT_EQ(fish.pond_tuning.post_fish_pitch_passes, 3);
    EXPECT_TRUE(near_eq(fish.pond_tuning.confirm_min_score, def_fish.pond_tuning.confirm_min_score));
    EXPECT_EQ(fish.white_line.dead_end_mode, std::string("stop"));
    EXPECT_TRUE(near_eq(fish.white_line.stall_min_window_s, 4.2));
    EXPECT_TRUE(near_eq(fish.white_line.stall_confirm_s, 4.2));
    EXPECT_TRUE(near_eq(fish.bite_detect.patrol_calm_baseline_delay_s, 0.0));
    EXPECT_TRUE(near_eq(fish.reel.toast_window_s, 2.0));
    EXPECT_TRUE(near_eq(fish.reel.toast_fresh_cutoff_s, 2.0));
    EXPECT_EQ(fish.reel.redline_clear_confirm_frames, 1);
    EXPECT_TRUE(near_eq(fish.pond_nav.area_720_min, 180.0));
    EXPECT_TRUE(near_eq(fish.pond_nav.area_720_max, 200.0));
    // 偶数 tophat 核尺寸必须向上修正为奇数。
    EXPECT_EQ(fish.line_route.line_tophat_kernel_px, 41);
    EXPECT_TRUE(near_eq(fish.line_route.cruise_bend_mag, 1.0));
    EXPECT_TRUE(near_eq(fish.coastal_avoid.inland_nudge_min_ocean_ratio, 0.02));
    EXPECT_TRUE(near_eq(fish.coastal_avoid.dock_inland_grass_cap, 0.90));

    const TaskProfile bad_flower_prof = TaskProfile::from_json_layers({R"({
        "flower_picking": {
            "harvest_sides": "diagonal",
            "dead_end_mode": "fly_away",
            "steps_per_stop": 999,
            "hold_pickup_seconds": "NaN_text",
            "side_turn_radius": -1.0
        }
    })"});
    const FlowerTuningProfile flower = FlowerTuningProfile::from_task_profile(bad_flower_prof);
    const FlowerTuningProfile def_flower{};
    EXPECT_EQ(flower.flower_picking.harvest_sides, std::string("both"));
    EXPECT_EQ(flower.flower_picking.dead_end_mode, std::string("stop"));
    EXPECT_EQ(flower.flower_picking.steps_per_stop, 6);
    EXPECT_TRUE(near_eq(flower.flower_picking.hold_pickup_seconds, def_flower.flower_picking.hold_pickup_seconds));
    EXPECT_TRUE(near_eq(flower.flower_picking.side_turn_radius, 0.15));
}

PETIT_TEST(H2PrecedenceAndRuntimeProfileHooks) {
    using namespace petit;

    ScopedTempDir tmp("precedence_hooks");
    const fs::path pi_root = tmp.dir / "pi";
    const fs::path legacy_file = tmp.dir / "legacy_pier_tuning.json";
    write_text_file(pi_root / "interface.json", R"({"interface_version":2})");
    write_text_file(pi_root / "resource/data/task_profiles/fishing.json", R"({
        "schema_version": 1,
        "pier_tuning": { "texture_grad_thr": 25, "step_mag": 0.65, "under_feet_min_px": 9500 },
        "cast_aim": {
            "cast_strategy": { "v037_fast_precise": { "min_solid_conf": 0.74, "nudge_settle_s": 0.19 } }
        },
        "line_route": { "line_v_min": 182 },
        "coastal_avoid": {
            "inland_nudge_min_ocean_ratio": 0.27, "dock_ocean_penalty_weight": 210.0, "dock_inland_grass_cap": 0.60
        }
    })");
    write_text_file(pi_root / "resource/data/task_profiles/flower.json", R"({
        "schema_version": 1,
        "flower_picking": { "dead_end_mode": "uturn", "harvest_sides": "left" },
        "white_line": { "dead_end_mode": "stop", "max_steps": 80, "corner_arm_min_px": 33 }
    })");
    write_text_file(pi_root / "hotfix/resource/data/task_profiles/fishing.json", R"({})");
    write_text_file(legacy_file, R"({"texture_grad_thr": 33, "step_mag": 0.88})");

    const ResourceResolver rr = ResourceResolver::from_pi_resource_json(pi_root, R"({"path":["./resource"]})");

    // 1. 优先级校验：defaults < task_profiles/fishing.json < legacy tuning_file < inline override JSON。
    PierBypassTuningConfig cfg{};
    cfg.tuning_file = legacy_file.string();
    cfg.has_inline_override = true;
    cfg.inline_override_json = R"({"texture_grad_thr": 44})";
    const PierBypassTuningConfig eff = resolve_effective_pier_tuning(cfg, nullptr, &rr);
    EXPECT_EQ(eff.texture_grad_thr, 44);
    EXPECT_TRUE(near_eq(eff.step_mag, 0.88));
    EXPECT_EQ(eff.under_feet_min_px, 9500);

    PierBypassTuningConfig direct_cfg{};
    direct_cfg.pure_yaw_steer_enabled = false;
    const PierBypassTuningConfig eff_direct = resolve_effective_pier_tuning(direct_cfg, nullptr, &rr);
    EXPECT_TRUE(!eff_direct.pure_yaw_steer_enabled);
    EXPECT_EQ(eff_direct.under_feet_min_px, 9500);

    // 2. AimSession 策略解析（P2 #7）：默认 pier_tuning.v037_* 不得吞噬 cast_strategy 热更项；仅定制项覆盖对应单字段。
    const auto aim_v037 = resolve_effective_aim_cast_profile(CastStrategy::V037FastPrecise, &rr);
    EXPECT_TRUE(near_eq(aim_v037.min_solid_conf, 0.74));
    EXPECT_TRUE(near_eq(aim_v037.nudge_settle_s, 0.19));
    PierBypassTuningConfig custom_pier{};
    custom_pier.v037_min_solid_conf = 0.81;
    const auto aim_v037_pier = resolve_effective_aim_cast_profile(CastStrategy::V037FastPrecise, &rr, &custom_pier);
    EXPECT_TRUE(near_eq(aim_v037_pier.min_solid_conf, 0.81));
    EXPECT_TRUE(near_eq(aim_v037_pier.nudge_settle_s, 0.19));
    EXPECT_TRUE(near_eq(resolve_effective_cast_strategy_profile(CastStrategy::V037FastPrecise, nullptr).min_solid_conf,
                        resolve_cast_strategy_profile(CastStrategy::V037FastPrecise).min_solid_conf));

    // 3. 采花 dead_end_mode 防覆写（P2 #2）与 inline 嵌套枚举校验（P2 #3）。
    nav::AutoFlowerPickingConfig fl_in{};
    fl_in.has_inline_override = true;
    fl_in.inline_override_json =
        R"({"flower_picking":{"harvest_sides":"bogus_side","dead_end_mode":"typo_loop","steps_per_stop":5,"max_steps":12}})";
    nav::AutoFlowerPickingConfig fl_eff{};
    nav::WhiteLineNavConfig fl_nav = nav::resolve_effective_flower_picking_nav_config(fl_in, &rr, fl_eff);
    EXPECT_EQ(fl_eff.harvest_sides, std::string("left"));
    EXPECT_EQ(fl_eff.dead_end_mode, std::string("uturn"));
    EXPECT_EQ(fl_eff.steps_per_stop, 5);
    EXPECT_TRUE(fl_nav.explicit_dead_end_mode);
    EXPECT_TRUE(fl_nav.explicit_max_steps);
    apply_white_line_tuning_profile(load_flower_tuning_profile(&rr)->white_line, fl_nav);
    EXPECT_EQ(fl_nav.dead_end_mode, std::string("uturn"));
    EXPECT_EQ(fl_nav.max_steps, 12);
    EXPECT_EQ(fl_nav.corner_arm_min_px, 33);

    // 4. 定点选鱼方位角热更透传（P2 #6）：~70.3° 侧鱼在 65° 下拦截、80° 下放行。
    FishShadowTracker tracker;
    FishShadow side_fish{};
    side_fish.cx = 920;
    side_fish.cy = 310;
    side_fish.area_px_720 = 400;
    side_fish.score = 0.90;
    (void)tracker.update(1.0, {side_fish}, 1.0, ImageView{}, 1280, 720);
    (void)tracker.update(1.2, {side_fish}, 1.0, ImageView{}, 1280, 720);
    const Point player_pt{640, 410};
    EXPECT_TRUE(!select_fixed_spot_target_fish(tracker, player_pt, "any", 1.0, true, false, {}, 1.2, 65.0).has_value());
    EXPECT_TRUE(select_fixed_spot_target_fish(tracker, player_pt, "any", 1.0, true, false, {}, 1.2, 80.0).has_value());

    // 5. 线程局部 Scoped*Profile 绑定、热重载 refresh（P2 #4）与退出还原。
    EXPECT_TRUE(!has_active_line_route_profile());
    coastal::LargeDockScanSample dock_sample{};
    dock_sample.ocean_ratio = 0.25;
    dock_sample.inland_grass_ratio = 0.55;
    const double base_dock_score = coastal::score_large_dock_exit_heading(dock_sample);
    EXPECT_TRUE(near_eq(coastal::select_main_inland_nudge_budget(false, 0, 0.30, 30.0, 0.0, 0.50).min_ocean_ratio, 0.12));
    {
        ScopedLineRouteProfile lr_scope(&rr);
        ScopedCoastalAvoidProfile ca_scope(&rr);
        EXPECT_TRUE(has_active_line_route_profile());
        EXPECT_EQ(active_line_route_profile().line_v_min, 182);
        EXPECT_TRUE(near_eq(coastal::select_main_inland_nudge_budget(false, 0, 0.30, 30.0, 0.0, 0.50).min_ocean_ratio, 0.27));
        EXPECT_TRUE(std::fabs(coastal::score_large_dock_exit_heading(dock_sample) - base_dock_score) > 1.0);

        write_text_file(pi_root / "hotfix/resource/data/task_profiles/fishing.json",
                        R"({"line_route":{"line_v_min":205},"coastal_avoid":{"inland_nudge_min_ocean_ratio":0.33}})");
        lr_scope.refresh(&rr);
        ca_scope.refresh(&rr);
        EXPECT_EQ(active_line_route_profile().line_v_min, 205);
        EXPECT_TRUE(near_eq(coastal::select_main_inland_nudge_budget(false, 0, 0.30, 30.0, 0.0, 0.50).min_ocean_ratio, 0.33));
    }
    EXPECT_TRUE(!has_active_line_route_profile());
    EXPECT_EQ(active_line_route_profile().line_v_min, LineRouteProfile{}.line_v_min);
    EXPECT_TRUE(near_eq(coastal::select_main_inland_nudge_budget(false, 0, 0.30, 30.0, 0.0, 0.50).min_ocean_ratio, 0.12));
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
