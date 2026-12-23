// S8 Astra Low 批处理 C++ 专项离线单测：
// 覆盖 NAV-13、02-10、02-11、02-14、02-25、02-33、VIS-01 与 #836。

#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

#include "petit/coastal/coastal_micro_runner.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/nav/island_cache.hpp"
#include "petit/nav/nav_types.hpp"
#include "petit/nav/route_planner.hpp"
#include "petit/ort_session.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"

namespace {

int g_failures = 0;

void check(bool cond, const std::string& msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failures;
    }
}

void check_near(double a, double b, double eps, const std::string& msg) {
    if (std::fabs(a - b) > eps) {
        std::cerr << "[FAIL] " << msg << " (got " << a << ", expected " << b << ")\n";
        ++g_failures;
    }
}

void test_nav13_soft_cost_sidecar_and_preserve() {
    petit::nav::GridData g{};
    g.width = 5;
    g.height = 5;
    g.tile_size_px = 16.0;
    g.cells.assign(25, static_cast<std::uint8_t>(petit::nav::GridCellKind::Walkable));
    g.soft_cost.assign(25, 0.0f);
    g.set(2, 2, petit::nav::GridCellKind::CliffHigh);
    g.soft_cost[static_cast<std::size_t>(0 * 5 + 0)] = 3.25f;
    g.soft_cost[static_cast<std::size_t>(2 * 5 + 1)] = 5.50f;
    g.soft_cost[static_cast<std::size_t>(2 * 5 + 3)] = 0.40f;
    g.soft_cost[static_cast<std::size_t>(4 * 5 + 4)] = -2.0f;
    g.soft_cost[static_cast<std::size_t>(4 * 5 + 3)] = std::numeric_limits<float>::quiet_NaN();

    for (bool compress : {false, true}) {
        auto enc = petit::nav::encode_grid_soft_cost_bin(g, compress);
        check(enc.ok() && enc.value.size() >= 16, "NAV-13 encode_grid_soft_cost_bin ok");
        if (enc.ok() && enc.value.size() >= 4) {
            check(enc.value[0] == 'P' && enc.value[1] == 'M' &&
                      enc.value[2] == 'S' && enc.value[3] == 'C',
                  "NAV-13 soft_cost.bin magic is PMSC");
        }
        auto dec = petit::nav::decode_grid_soft_cost_bin(
            enc.value.data(), enc.value.size(), g.width, g.height);
        check(dec.ok() && dec.value.size() == 25, "NAV-13 decode_grid_soft_cost_bin ok");
        if (dec.ok() && dec.value.size() == 25) {
            petit::nav::GridData decoded{};
            decoded.width = g.width;
            decoded.height = g.height;
            decoded.cells = g.cells;
            decoded.soft_cost = std::move(dec.value);
            check(decoded.has_soft_cost(), "NAV-13 decoded grid has_soft_cost");
            check_near(decoded.soft_cost_at(0, 0), 3.25, 1e-4, "NAV-13 far BPP soft cost preserved");
            check_near(decoded.soft_cost_at(1, 2), 5.50, 1e-4, "NAV-13 high adjacent BPP soft cost preserved");
            check_near(decoded.soft_cost_at(3, 2), 0.40, 1e-4, "NAV-13 low adjacent BPP soft cost preserved");
            check_near(decoded.soft_cost_at(4, 4), 0.0, 1e-4, "NAV-13 negative soft cost sanitized to 0");
            check_near(decoded.soft_cost_at(3, 4), 0.0, 1e-4, "NAV-13 NaN soft cost sanitized to 0");
        }
    }

    const std::filesystem::path tmp_dir =
        std::filesystem::temp_directory_path() / "petit_s8_nav13_soft_cost_test";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);
    const auto grid_path = tmp_dir / "grid.bin";
    const auto soft_path = tmp_dir / "soft_cost.bin";

    check(petit::nav::save_grid_bin(grid_path, g, true).ok(), "NAV-13 save_grid_bin ok");
    check(petit::nav::save_grid_soft_cost_bin(soft_path, g, true).ok(), "NAV-13 save_grid_soft_cost_bin ok");

    auto loaded_grid = petit::nav::load_grid_bin(grid_path);
    check(loaded_grid.ok(), "NAV-13 load_grid_bin backward-compatible");
    if (loaded_grid.ok()) {
        check(!loaded_grid.value.has_soft_cost(), "NAV-13 grid.bin itself stays soft_cost-free");
        auto loaded_sc = petit::nav::load_grid_soft_cost_bin(
            soft_path, loaded_grid.value.width, loaded_grid.value.height);
        check(loaded_sc.ok(), "NAV-13 load_grid_soft_cost_bin ok");
        if (loaded_sc.ok()) {
            loaded_grid.value.soft_cost = std::move(loaded_sc.value);
        }
        petit::nav::apply_hazard_soft_buffer(loaded_grid.value, 2.2, 4.5);
        check_near(loaded_grid.value.soft_cost_at(0, 0), 3.25, 1e-4,
                   "NAV-13 apply_hazard_soft_buffer preserves non-adjacent BPP soft_cost");
        check_near(loaded_grid.value.soft_cost_at(1, 2), 5.50, 1e-4,
                   "NAV-13 apply_hazard_soft_buffer keeps higher BPP soft_cost via std::max");
        check_near(loaded_grid.value.soft_cost_at(3, 2), 1.20, 1e-4,
                   "NAV-13 apply_hazard_soft_buffer raises lower soft_cost to hazard buffer");
    }
    std::filesystem::remove_all(tmp_dir, ec);
}

void test_02_10_allow_spinning_ack_reflects_real_state() {
    const std::string param =
        R"({"_petit_stamp":{"sessionId":"s1","taskName":"PetitTest","configHash":"cfg123"}})";

    // 回归测试：冷启动零 ORT 会话态（尚未创建任何会话）不得误报自旋违约，
    // 确保零模型任务与 ACK 抢跑在 prepare_for_action 前发射的任务不会触发 CONFIG_ORT_SPINNING_VIOLATION 秒停。
    check(petit::ort_sessions_created_count() == 0u, "02-10 cold-start zero ORT sessions created");
    check(petit::ort_allow_spinning_disabled(), "02-10 cold-start default allow_spinning_disabled is true");
    const auto ack_cold = petit::coastal::format_pi_config_ack_line("PetitTest", param);
    check(ack_cold.has_value() &&
              ack_cold->find("\"ortAllowSpinningDisabled\":true") != std::string::npos,
          "02-10 cold-start pi ACK reports ortAllowSpinningDisabled:true");
    const auto ack_v2_cold = petit::coastal::evaluate_generic_config_ack_v2("PetitTest", param);
    check(ack_v2_cold.ack_line.find("\"ortAllowSpinningDisabled\":true") != std::string::npos,
          "02-10 cold-start generic v2 ACK reports ortAllowSpinningDisabled:true");

    // 显式模拟真实违约（锁存自旋违约标记）后，必须输出 false 供上层硬拦截。
    petit::set_ort_allow_spinning_disabled_for_test(false);
    check(!petit::ort_allow_spinning_disabled(), "02-10 state getter returns false on latched violation");
    const auto ack_false = petit::coastal::format_pi_config_ack_line("PetitTest", param);
    check(ack_false.has_value() &&
              ack_false->find("\"ortAllowSpinningDisabled\":false") != std::string::npos,
          "02-10 pi ACK reports ortAllowSpinningDisabled:false");
    const auto ack_v2_false = petit::coastal::evaluate_generic_config_ack_v2("PetitTest", param);
    check(ack_v2_false.ack_line.find("\"ortAllowSpinningDisabled\":false") != std::string::npos,
          "02-10 generic v2 ACK reports ortAllowSpinningDisabled:false");

    // 复位无违约态后恢复 true，且不向后续测试残留违约污染。
    petit::set_ort_allow_spinning_disabled_for_test(true);
    check(petit::ort_allow_spinning_disabled(), "02-10 state getter returns true after reset");
    const auto ack_true = petit::coastal::format_pi_config_ack_line("PetitTest", param);
    check(ack_true.has_value() &&
              ack_true->find("\"ortAllowSpinningDisabled\":true") != std::string::npos,
          "02-10 pi ACK reports ortAllowSpinningDisabled:true");
    const auto ack_v2_true = petit::coastal::evaluate_generic_config_ack_v2("PetitTest", param);
    check(ack_v2_true.ack_line.find("\"ortAllowSpinningDisabled\":true") != std::string::npos,
          "02-10 generic v2 ACK reports ortAllowSpinningDisabled:true");
}

class FailingClickBackend : public petit::ITouchBackend {
public:
    bool click_result = true;
    bool touch_up_result = true;
    std::vector<int> released_contacts;

    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int contact) override {
        released_contacts.push_back(contact);
        return touch_up_result;
    }
    bool click(int, int, int, int) override { return click_result; }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
};

void test_02_11_touch_guard_click_tracks_active_on_failure() {
    FailingClickBackend backend;
    petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));

    backend.click_result = true;
    check(guard.click(100, 200, 2), "02-11 succeeding click returns true");
    check(!guard.is_pressed(2), "02-11 succeeding click clears active contact");

    backend.click_result = false;
    backend.touch_up_result = true;
    check(!guard.click(100, 200, 2), "02-11 failing click with immediate touch_up returns false");
    check(!guard.is_pressed(2), "02-11 failing click cleared when immediate touch_up succeeds");
    check(backend.released_contacts.size() == 1 && backend.released_contacts[0] == 2,
          "02-11 failing click invokes immediate touch_up");

    backend.released_contacts.clear();
    backend.touch_up_result = false;
    check(!guard.click(100, 200, 3), "02-11 failing click returns false");
    check(guard.is_pressed(3), "02-11 failing click leaves contact active for recovery");

    backend.touch_up_result = true;
    guard.emergency_stop();
    check(!guard.is_pressed(3), "02-11 emergency_stop clears failed click contact");
    check(backend.released_contacts.size() == 2 && backend.released_contacts[1] == 3,
          "02-11 emergency_stop calls touch_up on failed click contact");
}

void test_02_14_redeem_code_redaction_and_masking() {
    const std::string param =
        R"({"_petit_stamp":{"sessionId":"s1","taskName":"PetitRedeemCodes","configHash":"cfg456"},)"
        R"("custom_codes":"SECRET1234","online_codes":"ONLINE9999","skip_codes":"SKIP8888","use_builtin":true})";
    const auto ack = petit::coastal::evaluate_generic_config_ack_v2("PetitRedeemCodes", param);
    check(ack.has_stamp, "02-14 generic ACK parsed stamp");
    check(ack.ack_line.find("SECRET1234") == std::string::npos, "02-14 custom_codes redacted in ACK");
    check(ack.ack_line.find("ONLINE9999") == std::string::npos, "02-14 online_codes redacted in ACK");
    check(ack.ack_line.find("SKIP8888") == std::string::npos, "02-14 skip_codes redacted in ACK");
    check(ack.ack_line.find("[REDACTED_SECRET]") != std::string::npos, "02-14 ACK contains redaction marker");

    check(petit::mask_redeem_code_for_log("").empty(), "02-14 empty code stays empty");
    check(petit::mask_redeem_code_for_log("AB").compare("***") == 0, "02-14 2-char code masked to ***");
    check(petit::mask_redeem_code_for_log("ABCD").compare("***") == 0, "02-14 4-char code masked to ***");
    check(petit::mask_redeem_code_for_log("ABCD1234XY").compare("AB***XY") == 0,
          "02-14 long code masked to first2+***+last2");
    check(petit::mask_redeem_code_for_log("  PETIT2026  ").compare("PE***26") == 0,
          "02-14 trimmed code masked properly");
}

void test_02_25_ep_apply_state_not_locked_on_failure() {
    bool ep_applied = false;
    std::int32_t last_val = 0;
    int calls = 0;

    const auto r1 = petit::apply_inference_ep_option_state(
        ep_applied, last_val, 2, false, [&](std::int32_t) {
            ++calls;
            return false;
        });
    check(r1 == petit::EpApplyOutcome::Failed, "02-25 failed ResourceSetOption returns Failed");
    check(!ep_applied && last_val == 0, "02-25 failed set does not latch ep_applied");
    check(calls == 1, "02-25 first attempt invoked setter once");

    const auto r2 = petit::apply_inference_ep_option_state(
        ep_applied, last_val, 2, false, [&](std::int32_t v) {
            ++calls;
            return v == 2;
        });
    check(r2 == petit::EpApplyOutcome::Applied, "02-25 retry succeeds and returns Applied");
    check(ep_applied && last_val == 2, "02-25 succeeded set latches ep_applied and value");
    check(calls == 2, "02-25 retry invoked setter");

    const auto r3 = petit::apply_inference_ep_option_state(
        ep_applied, last_val, 2, false, [&](std::int32_t) {
            ++calls;
            return true;
        });
    check(r3 == petit::EpApplyOutcome::AlreadyApplied && calls == 2,
          "02-25 already-applied EP short-circuits without re-invoking setter");
}

void test_02_33_fish_detector_infer_ok_distinguishes_failure() {
    petit::FishDetectorOnnx det;
    petit::Image frame(640, 360, 3, 0);

    bool infer_ok = true;
    auto boxes = det.detect(frame.view(), 0.18f, 0.24f, 0.45f, &infer_ok);
    check(boxes.empty(), "02-33 unloaded detector returns empty boxes");
    check(!infer_ok, "02-33 unloaded detector sets infer_ok=false");

    auto boxes_default = det.detect(frame.view());
    check(boxes_default.empty(), "02-33 default infer_ok=nullptr call remains compatible");
}

void test_vis01_idle_hud_decoupled_from_rod_equipped() {
    petit::TemplateHudProbe probe;
    petit::Image rod_tpl(64, 64, 3, 0);
    for (int y = 0; y < 64; ++y) {
        for (int x = 0; x < 64; ++x) {
            const std::uint8_t v = (((x / 8) + (y / 8)) % 2 == 0) ? 240 : 20;
            std::uint8_t* p = rod_tpl.row(y) + x * 3;
            p[0] = v;
            p[1] = v;
            p[2] = v;
        }
    }
    probe.set_rod_action_template(rod_tpl);

    petit::CoordMapper mapper(1280, 720);

    petit::Image blank(1280, 720, 3, 0);
    check(!probe.is_idle_hud(blank.view(), mapper), "VIS-01 blank frame is not idle HUD");
    check(!probe.is_rod_equipped(blank.view(), mapper), "VIS-01 blank frame has no rod equipped");

    petit::Image hud_fishing_active(1280, 720, 3, 0);
    hud_fishing_active.fill_rect_bgr(petit::Rect{48, 24, 30, 40}, 80, 180, 220);
    hud_fishing_active.fill_rect_bgr(petit::Rect{1192, 28, 44, 38}, 60, 150, 210);
    check(!probe.is_idle_hud(hud_fishing_active.view(), mapper),
          "VIS-01 active fishing (corner icons without tool wheel) is not idle HUD");

    petit::Image hud_no_rod = hud_fishing_active.clone();
    const petit::Point wheel = mapper.point("tool_wheel");
    for (int dy = -36; dy <= 36; ++dy) {
        for (int dx = -36; dx <= 36; ++dx) {
            const int d2 = dx * dx + dy * dy;
            if (d2 > 34 * 34) continue;
            const int px = wheel.x + dx;
            const int py = wheel.y + dy;
            if (px < 0 || py < 0 || px >= 1280 || py >= 720) continue;
            std::uint8_t* p = hud_no_rod.row(py) + px * 3;
            if (d2 <= 12 * 12) {
                p[0] = 60; p[1] = 70; p[2] = 90;
            } else {
                p[0] = 220; p[1] = 235; p[2] = 240;
            }
        }
    }

    const bool idle = probe.is_idle_hud(hud_no_rod.view(), mapper);
    const bool rod = probe.is_rod_equipped(hud_no_rod.view(), mapper);
    check(idle, "VIS-01 main-world corner icons + tool wheel make is_idle_hud true");
    check(!rod, "VIS-01 absent rod icon keeps is_rod_equipped false");
    check(idle && !rod, "VIS-01 is_idle_hud && !is_rod_equipped is reachable");

    // 场景 B3（Run 71 回归）：等咬态无真实 tool_wheel，但在 dy=-16 处存在浅黄高饱和石边 + 暗影，
    // 其外缘中位数虽擦线达到 190，但 16 射线均匀米白占比极低，必须判为非空闲 HUD（严禁锁死浮漂校验与安全收竿）。
    petit::Image hud_false_stone = hud_fishing_active.clone();
    const petit::Point shifted_wheel{wheel.x, wheel.y - 16};
    for (int dy = -38; dy <= 38; ++dy) {
        for (int dx = -38; dx <= 38; ++dx) {
            const int d2 = dx * dx + dy * dy;
            if (d2 > 36 * 36) continue;
            const int px = shifted_wheel.x + dx;
            const int py = shifted_wheel.y + dy;
            if (px < 0 || py < 0 || px >= 1280 || py >= 720) continue;
            std::uint8_t* p = hud_false_stone.row(py) + px * 3;
            if (d2 <= 10 * 10) {
                p[0] = 95; p[1] = 110; p[2] = 100; // 模拟树影暗斑
            } else if (dx >= 0) {
                // 半侧暖黄石边：luma≈195 但饱和度约 62（超米白 UI 饱和上限）
                p[0] = 148; p[1] = 200; p[2] = 210;
            } else {
                // 另一侧暗草地/阴影：luma≈120
                p[0] = 95; p[1] = 128; p[2] = 112;
            }
        }
    }
    check(!probe.is_idle_hud(hud_false_stone.view(), mapper),
          "Run 71 regression: half-bright warm stone edge at tool_wheel dy=-16 must NOT trigger is_idle_hud");

    const std::array<int, 16> real_rim_luma{224, 224, 225, 226, 224, 223, 224, 225, 224, 223, 225, 226, 224, 222, 102, 110};
    const std::array<int, 16> real_rim_sat{35, 34, 36, 35, 33, 35, 36, 34, 35, 35, 34, 36, 35, 36, 40, 42};
    check(petit::TemplateHudProbe::is_tool_wheel_cream_rim_uniform(real_rim_luma, real_rim_sat),
          "real tool_wheel with 14/16 uniform cream rim rays must pass");
    const std::array<int, 16> fake_rim_luma{195, 198, 200, 196, 194, 192, 191, 190, 190, 145, 120, 119, 118, 116, 114, 113};
    const std::array<int, 16> fake_rim_sat{54, 58, 62, 55, 53, 52, 56, 54, 53, 70, 82, 85, 86, 87, 84, 80};
    check(!petit::TemplateHudProbe::is_tool_wheel_cream_rim_uniform(fake_rim_luma, fake_rim_sat),
          "stone-edge rim with median=190 but only 0/16 low-sat cream rays must be rejected");
}

void test_836_reticle_cls_threads_capped_at_2() {
    petit::ResourceResolver empty_resolver;

    petit::CoastalAiBundle bundle_8c;
    petit::CoastalAiLoadOptions opts_8c{};
    opts_8c.inference = petit::InferenceConfig::from_cores(8, 0);
    check(opts_8c.inference.single_model_threads() == 4, "#836 8-core single_model_threads is 4");
    (void)bundle_8c.load_from_resolver_with_options(empty_resolver, opts_8c);
    check(bundle_8c.load_report().reticle.intra_threads == 2,
          "#836 load_from_resolver_with_options caps reticle_cls threads to 2 on 8-core");

    petit::CoastalAiBundle bundle_1c;
    petit::CoastalAiLoadOptions opts_1c{};
    opts_1c.inference = petit::InferenceConfig::from_cores(1, 0);
    (void)bundle_1c.load_from_resolver_with_options(empty_resolver, opts_1c);
    check(bundle_1c.load_report().reticle.intra_threads == 1,
          "#836 load_from_resolver_with_options keeps 1 thread on 1-core");

    petit::CoastalAiBundle bundle_4t;
    (void)bundle_4t.load_from_resolver(empty_resolver, 4);
    check(bundle_4t.load_report().reticle.intra_threads == 2,
          "#836 load_from_resolver(4) caps reticle_cls threads to 2");
}

} // namespace

int main() {
    test_nav13_soft_cost_sidecar_and_preserve();
    test_02_10_allow_spinning_ack_reflects_real_state();
    test_02_11_touch_guard_click_tracks_active_on_failure();
    test_02_14_redeem_code_redaction_and_masking();
    test_02_25_ep_apply_state_not_locked_on_failure();
    test_02_33_fish_detector_infer_ok_distinguishes_failure();
    test_vis01_idle_hud_decoupled_from_rod_equipped();
    test_836_reticle_cls_threads_capped_at_2();

    if (g_failures > 0) {
        std::cerr << "test_s8_astra_low_cpp FAILED (" << g_failures << " failures)\n";
        return 1;
    }
    std::cout << "test_s8_astra_low_cpp PASSED\n";
    return 0;
}
