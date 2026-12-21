// S8 Astra Low 批处理 C++ 专项离线单测：
// 覆盖 NAV-13、02-10、02-11、02-14、02-25、02-33、VIS-01 与 #836。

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

// 1. NAV-13：sidecar soft_cost.bin 持久化往返 + apply_hazard_soft_buffer 保留 BPP 软代价（std::max）
void test_nav13_soft_cost_sidecar_and_preserve() {
    petit::nav::GridData g{};
    g.width = 5;
    g.height = 5;
    g.tile_size_px = 16.0;
    g.cells.assign(25, static_cast<std::uint8_t>(petit::nav::GridCellKind::Walkable));
    g.soft_cost.assign(25, 0.0f);
    // 中心放一格 CliffHigh，周围放两类软代价：高于与低于缓冲代价。
    g.set(2, 2, petit::nav::GridCellKind::CliffHigh);
    g.soft_cost[static_cast<std::size_t>(0 * 5 + 0)] = 3.25f; // 远离危险格的 BPP 软代价
    g.soft_cost[static_cast<std::size_t>(2 * 5 + 1)] = 5.50f; // 紧邻危险格且高于默认缓冲 (1.2) 的 BPP 软代价
    g.soft_cost[static_cast<std::size_t>(2 * 5 + 3)] = 0.40f; // 紧邻危险格但低于默认缓冲 (1.2) 的 BPP 软代价
    g.soft_cost[static_cast<std::size_t>(4 * 5 + 4)] = -2.0f; // 非法负值应清洗为 0
    g.soft_cost[static_cast<std::size_t>(4 * 5 + 3)] = std::numeric_limits<float>::quiet_NaN();

    // 校验压缩与非压缩编码往返及 PMSC 魔数头。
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

    // 校验文件落盘/读取不影响 grid.bin 兼容性。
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
        // apply_hazard_soft_buffer 应按 std::max 合并而非清零已有 BPP soft_cost。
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

// 2. 02-10：ACK 中 ortAllowSpinningDisabled 反映真实 ORT 状态而非硬编码 true
void test_02_10_allow_spinning_ack_reflects_real_state() {
    const std::string param =
        R"({"_petit_stamp":{"sessionId":"s1","taskName":"PetitTest","configHash":"cfg123"}})";

    petit::set_ort_allow_spinning_disabled_for_test(false);
    check(!petit::ort_allow_spinning_disabled(), "02-10 state getter returns false");
    const auto ack_false = petit::coastal::format_pi_config_ack_line("PetitTest", param);
    check(ack_false.has_value() &&
              ack_false->find("\"ortAllowSpinningDisabled\":false") != std::string::npos,
          "02-10 pi ACK reports ortAllowSpinningDisabled:false");
    const auto ack_v2_false = petit::coastal::evaluate_generic_config_ack_v2("PetitTest", param);
    check(ack_v2_false.ack_line.find("\"ortAllowSpinningDisabled\":false") != std::string::npos,
          "02-10 generic v2 ACK reports ortAllowSpinningDisabled:false");

    petit::set_ort_allow_spinning_disabled_for_test(true);
    check(petit::ort_allow_spinning_disabled(), "02-10 state getter returns true");
    const auto ack_true = petit::coastal::format_pi_config_ack_line("PetitTest", param);
    check(ack_true.has_value() &&
              ack_true->find("\"ortAllowSpinningDisabled\":true") != std::string::npos,
          "02-10 pi ACK reports ortAllowSpinningDisabled:true");
    const auto ack_v2_true = petit::coastal::evaluate_generic_config_ack_v2("PetitTest", param);
    check(ack_v2_true.ack_line.find("\"ortAllowSpinningDisabled\":true") != std::string::npos,
          "02-10 generic v2 ACK reports ortAllowSpinningDisabled:true");

    // 恢复默认测试前状态。
    petit::set_ort_allow_spinning_disabled_for_test(false);
}

// 3. 02-11：TouchGuard::click 失败时立即尝试 touch_up；若补救失败则保留活跃触点供 emergency_stop() 释放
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

    // 失败但即时 touch_up 成功：立即清理活跃触点。
    backend.click_result = false;
    backend.touch_up_result = true;
    check(!guard.click(100, 200, 2), "02-11 failing click with immediate touch_up returns false");
    check(!guard.is_pressed(2), "02-11 failing click cleared when immediate touch_up succeeds");
    check(backend.released_contacts.size() == 1 && backend.released_contacts[0] == 2,
          "02-11 failing click invokes immediate touch_up");

    // 失败且即时 touch_up 也失败：保留活跃触点供 emergency_stop() 补救释放。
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

// 4. 02-14：敏感兑换码键在通用 ACK 中脱敏 + mask_redeem_code_for_log 掩码规则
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

// 5. 02-25：ResourceSetOption 失败时不置 ep_applied=true，允许后续重试
void test_02_25_ep_apply_state_not_locked_on_failure() {
    bool ep_applied = false;
    std::int32_t last_val = 0;
    int calls = 0;

    // 首次设置 NNAPI(2) 失败：ep_applied 必须保持 false，last_val 保持 0。
    const auto r1 = petit::apply_inference_ep_option_state(
        ep_applied, last_val, 2, false, [&](std::int32_t) {
            ++calls;
            return false;
        });
    check(r1 == petit::EpApplyOutcome::Failed, "02-25 failed ResourceSetOption returns Failed");
    check(!ep_applied && last_val == 0, "02-25 failed set does not latch ep_applied");
    check(calls == 1, "02-25 first attempt invoked setter once");

    // 再次重试设置 NNAPI(2) 成功：应再次调用并锁定状态。
    const auto r2 = petit::apply_inference_ep_option_state(
        ep_applied, last_val, 2, false, [&](std::int32_t v) {
            ++calls;
            return v == 2;
        });
    check(r2 == petit::EpApplyOutcome::Applied, "02-25 retry succeeds and returns Applied");
    check(ep_applied && last_val == 2, "02-25 succeeded set latches ep_applied and value");
    check(calls == 2, "02-25 retry invoked setter");

    // 相同 EP 再次调用直接短路。
    const auto r3 = petit::apply_inference_ep_option_state(
        ep_applied, last_val, 2, false, [&](std::int32_t) {
            ++calls;
            return true;
        });
    check(r3 == petit::EpApplyOutcome::AlreadyApplied && calls == 2,
          "02-25 already-applied EP short-circuits without re-invoking setter");
}

// 6. 02-33：FishDetectorOnnx::detect 通过 infer_ok 区分 ORT 失败与正常 0 检测
void test_02_33_fish_detector_infer_ok_distinguishes_failure() {
    petit::FishDetectorOnnx det;
    petit::Image frame(640, 360, 3, 0);

    bool infer_ok = true;
    auto boxes = det.detect(frame.view(), 0.18f, 0.24f, 0.45f, &infer_ok);
    check(boxes.empty(), "02-33 unloaded detector returns empty boxes");
    check(!infer_ok, "02-33 unloaded detector sets infer_ok=false");

    // 默认 infer_ok=nullptr 保持向后兼容调用。
    auto boxes_default = det.detect(frame.view());
    check(boxes_default.empty(), "02-33 default infer_ok=nullptr call remains compatible");
}

// 7. VIS-01：TemplateHudProbe::is_idle_hud 与 is_rod_equipped 解耦，主世界无竿时 is_idle_hud && !is_rod_equipped 为真
void test_vis01_idle_hud_decoupled_from_rod_equipped() {
    petit::TemplateHudProbe probe;
    // 构造一个 64x64 棋盘纹理作为钓竿模板（确保全黑区域 CC 极低）。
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

    // 场景 A：全黑画面 -> 非主世界 HUD 且未持竿。
    petit::Image blank(1280, 720, 3, 0);
    check(!probe.is_idle_hud(blank.view(), mapper), "VIS-01 blank frame is not idle HUD");
    check(!probe.is_rod_equipped(blank.view(), mapper), "VIS-01 blank frame has no rod equipped");

    // 场景 B1：仅左上手机与右上背包常驻、右侧工具轮圆钮隐藏（典型抛竿入水/等咬态）-> 必须判为非空闲 HUD。
    petit::Image hud_fishing_active(1280, 720, 3, 0);
    // 手机暖色: r > 175 && g > 145 && b < 155
    hud_fishing_active.fill_rect_bgr(petit::Rect{48, 24, 30, 40}, 80, 180, 220);
    // 背包暖色: r > 165 && g > 115 && b < 120
    hud_fishing_active.fill_rect_bgr(petit::Rect{1192, 28, 44, 38}, 60, 150, 210);
    check(!probe.is_idle_hud(hud_fishing_active.view(), mapper),
          "VIS-01 active fishing (corner icons without tool wheel) is not idle HUD");

    // 场景 B2：主世界空闲无竿（手机+背包+右侧米白工具轮圆钮可见，右下无钓竿图标）-> is_idle_hud && !is_rod_equipped 为真。
    petit::Image hud_no_rod = hud_fishing_active.clone();
    const petit::Point wheel = mapper.point("tool_wheel");
    // 绘制米白圆盘（r<=34）+ 内部深色工具笔画（r<=14）
    for (int dy = -36; dy <= 36; ++dy) {
        for (int dx = -36; dx <= 36; ++dx) {
            const int d2 = dx * dx + dy * dy;
            if (d2 > 34 * 34) continue;
            const int px = wheel.x + dx;
            const int py = wheel.y + dy;
            if (px < 0 || py < 0 || px >= 1280 || py >= 720) continue;
            std::uint8_t* p = hud_no_rod.row(py) + px * 3;
            if (d2 <= 12 * 12) {
                p[0] = 60; p[1] = 70; p[2] = 90; // 深色工具笔画
            } else {
                p[0] = 220; p[1] = 235; p[2] = 240; // 米白圆盘底色与亮圈
            }
        }
    }

    const bool idle = probe.is_idle_hud(hud_no_rod.view(), mapper);
    const bool rod = probe.is_rod_equipped(hud_no_rod.view(), mapper);
    check(idle, "VIS-01 main-world corner icons + tool wheel make is_idle_hud true");
    check(!rod, "VIS-01 absent rod icon keeps is_rod_equipped false");
    check(idle && !rod, "VIS-01 is_idle_hud && !is_rod_equipped is reachable");
}

// 8. #836：多核设备上 reticle_cls 线程数封顶 2 线程
void test_836_reticle_cls_threads_capped_at_2() {
    petit::ResourceResolver empty_resolver;

    // 8 核设备：single_model_threads == 4，但 reticle_cls 必须封顶 2。
    petit::CoastalAiBundle bundle_8c;
    petit::CoastalAiLoadOptions opts_8c{};
    opts_8c.inference = petit::InferenceConfig::from_cores(8, 0);
    check(opts_8c.inference.single_model_threads() == 4, "#836 8-core single_model_threads is 4");
    (void)bundle_8c.load_from_resolver_with_options(empty_resolver, opts_8c);
    check(bundle_8c.load_report().reticle.intra_threads == 2,
          "#836 load_from_resolver_with_options caps reticle_cls threads to 2 on 8-core");

    // 1 核设备：保持 1 线程不抬升。
    petit::CoastalAiBundle bundle_1c;
    petit::CoastalAiLoadOptions opts_1c{};
    opts_1c.inference = petit::InferenceConfig::from_cores(1, 0);
    (void)bundle_1c.load_from_resolver_with_options(empty_resolver, opts_1c);
    check(bundle_1c.load_report().reticle.intra_threads == 1,
          "#836 load_from_resolver_with_options keeps 1 thread on 1-core");

    // 显式分核接口 load_from_resolver_split(4, 4, 4) 同样封顶 2。
    petit::CoastalAiBundle bundle_split;
    (void)bundle_split.load_from_resolver_split(empty_resolver, 4, 4, 4);
    check(bundle_split.load_report().reticle.intra_threads == 2,
          "#836 load_from_resolver_split caps reticle_cls threads to 2");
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
