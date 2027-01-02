#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "petit/common/runtime/log.hpp"
#include "petit/common/runtime/runtime_env.hpp"
#include "petit/fishing_audio.hpp"
#include "petit/inproc_agent_api.h"
#include "petit/maa_agent_adapters.hpp"
#include "petit/maa_agent_runtime.hpp"
#include "petit/maa_api_dispatch.hpp"
#include "petit/perception/onnx/ep_policy.hpp"
#include "petit/perception/onnx/ops.hpp"
#include "petit/services/overlay_guard.hpp"
#include "petit/tasks_v2.hpp"

#define EXPECT_TRUE(cond)                                                                              \
    do {                                                                                               \
        if (!(cond)) {                                                                                 \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " (" << #cond << ")\n";           \
            std::exit(1);                                                                              \
        }                                                                                              \
    } while (0)

namespace {

struct FakeRegistryState {
    std::vector<std::string> registered;
    std::vector<std::string> unregistered;
    std::vector<std::string> registered_recos;
    std::vector<std::string> unregistered_recos;
    int fail_on_index = -1;
    int fail_on_reco_index = -1;
};

FakeRegistryState g_fake_state;

MaaCtrlId MAA_CALL stub_ctrl_touch_down(MaaController*, int32_t, int32_t, int32_t, int32_t) { return 1; }
MaaCtrlId MAA_CALL stub_ctrl_touch_move(MaaController*, int32_t, int32_t, int32_t, int32_t) { return 1; }
MaaCtrlId MAA_CALL stub_ctrl_touch_up(MaaController*, int32_t) { return 1; }
MaaCtrlId MAA_CALL stub_ctrl_swipe_v2(MaaController*, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t) { return 1; }
MaaCtrlId MAA_CALL stub_ctrl_click_key(MaaController*, int32_t) { return 1; }
MaaCtrlId MAA_CALL stub_ctrl_input_text(MaaController*, const char*) { return 1; }
MaaCtrlId MAA_CALL stub_ctrl_start_app(MaaController*, const char*) { return 1; }
MaaCtrlId MAA_CALL stub_ctrl_screencap(MaaController*) { return 1; }
MaaStatus MAA_CALL stub_ctrl_wait(const MaaController*, MaaCtrlId) { return MaaStatus_Succeeded; }
MaaBool MAA_CALL stub_ctrl_cached_image(const MaaController*, MaaImageBuffer*) { return 0; }
MaaBool MAA_CALL stub_ctrl_get_res(const MaaController*, int32_t*, int32_t*) { return 0; }
MaaImageBuffer* MAA_CALL stub_img_create(void) { return nullptr; }
void MAA_CALL stub_img_destroy(MaaImageBuffer*) {}
MaaBool MAA_CALL stub_img_empty(const MaaImageBuffer*) { return 1; }
int32_t MAA_CALL stub_img_dim(const MaaImageBuffer*) { return 0; }
void* MAA_CALL stub_img_raw(const MaaImageBuffer*) { return nullptr; }
MaaBool MAA_CALL stub_img_set_raw(MaaImageBuffer*, void*, int32_t, int32_t, int32_t) { return 0; }
MaaStringBuffer* MAA_CALL stub_str_create(void) { return nullptr; }
void MAA_CALL stub_str_destroy(MaaStringBuffer*) {}
MaaBool MAA_CALL stub_str_empty(const MaaStringBuffer*) { return 1; }
const char* MAA_CALL stub_str_get(const MaaStringBuffer*) { return ""; }
MaaSize MAA_CALL stub_str_size(const MaaStringBuffer*) { return 0; }
MaaBool MAA_CALL stub_str_set(MaaStringBuffer*, const char*) { return 1; }
MaaTasker* MAA_CALL stub_ctx_tasker(const MaaContext*) { return nullptr; }
MaaRecoId MAA_CALL stub_ctx_reco(MaaContext*, const char*, const char*, const MaaImageBuffer*) { return 0; }
MaaController* MAA_CALL stub_tasker_ctrl(const MaaTasker*) { return nullptr; }
MaaResource* MAA_CALL stub_tasker_res(const MaaTasker*) { return nullptr; }
MaaBool MAA_CALL stub_tasker_detail(const MaaTasker*, MaaRecoId, MaaStringBuffer*, MaaStringBuffer*,
                                    MaaBool*, MaaRect*, MaaStringBuffer*, MaaImageBuffer*, MaaImageListBuffer*) { return 0; }
MaaTaskId MAA_CALL stub_tasker_stop(MaaTasker*) { return 1; }
MaaBool MAA_CALL stub_tasker_stopping(const MaaTasker*) { return 0; }
MaaBool MAA_CALL stub_res_set_opt(MaaResource*, MaaResOption, MaaOptionValue, MaaOptionValueSize) { return 1; }

MaaBool MAA_CALL fake_res_register_action(MaaResource*, const char* name, MaaCustomActionCallback, void*) {
    if (g_fake_state.fail_on_index >= 0 &&
        static_cast<int>(g_fake_state.registered.size()) == g_fake_state.fail_on_index) {
        return 0;
    }
    g_fake_state.registered.emplace_back(name ? name : "");
    return 1;
}

MaaBool MAA_CALL fake_res_unregister_action(MaaResource*, const char* name) {
    g_fake_state.unregistered.emplace_back(name ? name : "");
    return 1;
}

MaaBool MAA_CALL fake_res_register_reco(MaaResource*, const char* name, MaaCustomRecognitionCallback, void*) {
    if (g_fake_state.fail_on_reco_index >= 0 &&
        static_cast<int>(g_fake_state.registered_recos.size()) == g_fake_state.fail_on_reco_index) {
        return 0;
    }
    g_fake_state.registered_recos.emplace_back(name ? name : "");
    return 1;
}

MaaBool MAA_CALL fake_res_unregister_reco(MaaResource*, const char* name) {
    g_fake_state.unregistered_recos.emplace_back(name ? name : "");
    return 1;
}

petit::MaaApiTable make_fake_inproc_api() {
    petit::MaaApiTable t{};
    t.ControllerPostTouchDown = stub_ctrl_touch_down;
    t.ControllerPostTouchMove = stub_ctrl_touch_move;
    t.ControllerPostTouchUp = stub_ctrl_touch_up;
    t.ControllerPostSwipeV2 = stub_ctrl_swipe_v2;
    t.ControllerPostClickKey = stub_ctrl_click_key;
    t.ControllerPostInputText = stub_ctrl_input_text;
    t.ControllerPostStartApp = stub_ctrl_start_app;
    t.ControllerPostScreencap = stub_ctrl_screencap;
    t.ControllerWait = stub_ctrl_wait;
    t.ControllerCachedImage = stub_ctrl_cached_image;
    t.ControllerGetResolution = stub_ctrl_get_res;
    t.ImageBufferCreate = stub_img_create;
    t.ImageBufferDestroy = stub_img_destroy;
    t.ImageBufferIsEmpty = stub_img_empty;
    t.ImageBufferWidth = stub_img_dim;
    t.ImageBufferHeight = stub_img_dim;
    t.ImageBufferChannels = stub_img_dim;
    t.ImageBufferGetRawData = stub_img_raw;
    t.ImageBufferSetRawData = stub_img_set_raw;
    t.StringBufferCreate = stub_str_create;
    t.StringBufferDestroy = stub_str_destroy;
    t.StringBufferIsEmpty = stub_str_empty;
    t.StringBufferGet = stub_str_get;
    t.StringBufferSize = stub_str_size;
    t.StringBufferSet = stub_str_set;
    t.ContextGetTasker = stub_ctx_tasker;
    t.ContextRunRecognitionDirect = stub_ctx_reco;
    t.ContextRunRecognition = stub_ctx_reco;
    t.TaskerGetController = stub_tasker_ctrl;
    t.TaskerGetResource = stub_tasker_res;
    t.TaskerGetRecognitionDetail = stub_tasker_detail;
    t.TaskerPostStop = stub_tasker_stop;
    t.TaskerStopping = stub_tasker_stopping;
    t.ResourceSetOption = stub_res_set_opt;
    t.ResourceRegisterCustomAction = fake_res_register_action;
    t.ResourceUnregisterCustomAction = fake_res_unregister_action;
    t.ResourceRegisterCustomRecognition = fake_res_register_reco;
    t.ResourceUnregisterCustomRecognition = fake_res_unregister_reco;
    return t;
}

struct CapturedLogs {
    std::vector<std::pair<std::string, bool>> lines;
};

void capture_log_cb(const char* line, int32_t from_stderr, void* user_data) {
    auto* cap = static_cast<CapturedLogs*>(user_data);
    if (cap && line) {
        cap->lines.emplace_back(line, from_stderr != 0);
    }
}

void test_api_table_validation() {
    petit::MaaApiTable empty{};
    std::string missing;
    EXPECT_TRUE(!empty.has_common_api(&missing));
    EXPECT_TRUE(!missing.empty());

    auto full = make_fake_inproc_api();
    EXPECT_TRUE(full.has_common_api(&missing));
    EXPECT_TRUE(full.has_inproc_api(&missing));
    EXPECT_TRUE(!full.has_agent_server_api(&missing));

    // 缺少 StringBufferSet 或 CustomRecognition 符号时，对应校验必须失败并报告准确符号名。
    auto no_set = full;
    no_set.StringBufferSet = nullptr;
    missing.clear();
    EXPECT_TRUE(!no_set.has_common_api(&missing));
    EXPECT_TRUE(missing == "MaaStringBufferSet");

    auto no_reg_reco = full;
    no_reg_reco.ResourceRegisterCustomRecognition = nullptr;
    missing.clear();
    EXPECT_TRUE(!no_reg_reco.has_inproc_api(&missing));
    EXPECT_TRUE(missing == "MaaResourceRegisterCustomRecognition");

    auto no_unreg_reco = full;
    no_unreg_reco.ResourceUnregisterCustomRecognition = nullptr;
    missing.clear();
    EXPECT_TRUE(!no_unreg_reco.has_inproc_api(&missing));
    EXPECT_TRUE(missing == "MaaResourceUnregisterCustomRecognition");
}

void test_action_count_and_lifecycle() {
    EXPECT_TRUE(petit_agent_inproc_action_count() == 62);

    std::size_t reco_count = 0;
    const auto* recos = petit::agent_rt::get_registered_recognitions(reco_count);
    EXPECT_TRUE(recos != nullptr && reco_count == 3u);

    g_fake_state = FakeRegistryState{};
    CapturedLogs logs;
    auto api = make_fake_inproc_api();
    int dummy_res = 42;

    const char* env_json = R"({
        "PETIT_BACKEND_MODE": "accessibility",
        "PETIT_DISPLAY_MODE": "primary",
        "PETIT_SAFE_INSETS": "10,20,30,40",
        "PETIT_SAFE_INSETS_REF_SHORT_SIDE": "1080",
        "PETIT_INFERENCE_EP": "cpu"
    })";
    void* handle = petit::agent_rt::register_inproc_with_api(
        reinterpret_cast<MaaResource*>(&dummy_res),
        api,
        ".",
        env_json,
        capture_log_cb,
        &logs);
    EXPECT_TRUE(handle != nullptr);
    EXPECT_TRUE(g_fake_state.registered.size() == 62u);
    {
        bool has_six_fish = false;
        bool has_six_cal = false;
        bool has_shop_scan = false;
        bool has_dyeing = false;
        bool has_glen_dishes = false;
        bool has_neighbor_pref = false;
        bool has_cook_inv_scan = false;
        bool has_cook_rec_scan = false;
        bool has_recipe_explore = false;
        bool has_music_play = false;
        bool has_hd_stitch = false;
        for (const auto& name : g_fake_state.registered) {
            if (name == "PetitSixPondFishing") has_six_fish = true;
            if (name == "PetitSixPondCalibrate") has_six_cal = true;
            if (name == "PetitShopItemScan") has_shop_scan = true;
            if (name == "PetitFurnitureDyeing") has_dyeing = true;
            if (name == "PetitGlenSellDishes") has_glen_dishes = true;
            if (name == "PetitNeighborPreferenceScan") has_neighbor_pref = true;
            if (name == "PetitCookingInventoryScan") has_cook_inv_scan = true;
            if (name == "PetitCookingRecipeScan") has_cook_rec_scan = true;
            if (name == "PetitRecipeExplore") has_recipe_explore = true;
            if (name == "PetitMusicPlay") has_music_play = true;
            if (name == "PetitIslandHdStitch") has_hd_stitch = true;
        }
        EXPECT_TRUE(has_six_fish);
        EXPECT_TRUE(!has_six_cal);
        EXPECT_TRUE(has_shop_scan);
        EXPECT_TRUE(has_dyeing);
        EXPECT_TRUE(has_glen_dishes);
        EXPECT_TRUE(has_neighbor_pref);
        EXPECT_TRUE(has_cook_inv_scan);
        EXPECT_TRUE(has_cook_rec_scan);
        EXPECT_TRUE(has_recipe_explore);
        EXPECT_TRUE(has_music_play);
        EXPECT_TRUE(has_hd_stitch);
    }
    EXPECT_TRUE(g_fake_state.unregistered.empty());
    EXPECT_TRUE(g_fake_state.registered_recos.size() == 3u);
    EXPECT_TRUE(g_fake_state.registered_recos[0] == "PetitSafeClaimButtonReco");
    EXPECT_TRUE(g_fake_state.registered_recos[1] == "PetitGiftBadgeReco");
    EXPECT_TRUE(g_fake_state.registered_recos[2] == "PetitMeteorItemReco");
    EXPECT_TRUE(g_fake_state.unregistered_recos.empty());

    bool saw_inproc_diag = false;
    for (const auto& [line, is_err] : logs.lines) {
        if (!is_err &&
            line.find("已进程内直连注册 62 个自定义 Action 与 3 个自定义 Recognition") != std::string::npos) {
            saw_inproc_diag = true;
        }
    }
    EXPECT_TRUE(saw_inproc_diag);

    petit_agent_inproc_request_stop(handle);
    petit_agent_inproc_reset_stop(handle);
    petit_agent_inproc_unregister(handle);
    EXPECT_TRUE(g_fake_state.unregistered.size() == 62u);
    EXPECT_TRUE(g_fake_state.unregistered_recos.size() == 3u);
}

void test_partial_registration_rollback() {
    g_fake_state = FakeRegistryState{};
    g_fake_state.fail_on_index = 5;
    CapturedLogs logs;
    auto api = make_fake_inproc_api();
    int dummy_res = 99;

    void* handle = petit::agent_rt::register_inproc_with_api(
        reinterpret_cast<MaaResource*>(&dummy_res),
        api,
        ".",
        "{}",
        capture_log_cb,
        &logs);
    EXPECT_TRUE(handle == nullptr);
    EXPECT_TRUE(g_fake_state.registered.size() == 5u);
    EXPECT_TRUE(g_fake_state.unregistered.size() == 5u);
    EXPECT_TRUE(g_fake_state.registered_recos.empty());
    EXPECT_TRUE(g_fake_state.unregistered_recos.empty());

    // CustomRecognition 注册中途失败时，必须回滚全部已注册的 50 个 Action 与已注册的 Recognition。
    g_fake_state = FakeRegistryState{};
    g_fake_state.fail_on_reco_index = 1;
    logs.lines.clear();
    void* handle2 = petit::agent_rt::register_inproc_with_api(
        reinterpret_cast<MaaResource*>(&dummy_res),
        api,
        ".",
        "{}",
        capture_log_cb,
        &logs);
    EXPECT_TRUE(handle2 == nullptr);
    EXPECT_TRUE(g_fake_state.registered.size() == 62u);
    EXPECT_TRUE(g_fake_state.unregistered.size() == 62u);
    EXPECT_TRUE(g_fake_state.registered_recos.size() == 1u);
    EXPECT_TRUE(g_fake_state.unregistered_recos.size() == 1u);
    // 回滚必须清空全局 Logger 与 ModelDiagnostics 回调，不能向已释放的 session 派发日志。
    const std::size_t log_count_after_rollback = logs.lines.size();
    petit::common::Logger::instance().log(petit::common::LogLevel::Info, "rollback_probe", "should_not_reach_callback");
    EXPECT_TRUE(logs.lines.size() == log_count_after_rollback);
}

void test_empty_env_json_clears_previous_managed_env() {
    g_fake_state = FakeRegistryState{};
    CapturedLogs logs;
    auto api = make_fake_inproc_api();
    int dummy_res = 77;

    // 确认测试前 OS 环境变量未预设 PETIT_DISPLAY_MODE（确保下方能验证进程内注册不写 OS environ）。
    const char* os_before_dm = std::getenv("PETIT_DISPLAY_MODE");
    const std::string os_before_dm_str = (os_before_dm != nullptr) ? std::string(os_before_dm) : std::string{};

    const char* first_env = R"({
        "PETIT_DISPLAY_MODE": "primary",
        "PETIT_SAFE_INSETS": "12,24,36,48"
    })";
    void* h1 = petit::agent_rt::register_inproc_with_api(
        reinterpret_cast<MaaResource*>(&dummy_res),
        api,
        ".",
        first_env,
        capture_log_cb,
        &logs);
    EXPECT_TRUE(h1 != nullptr);
    const auto dm1 = petit::common::get_runtime_env("PETIT_DISPLAY_MODE");
    EXPECT_TRUE(dm1.has_value() && *dm1 == "primary");
    const auto insets1 = petit::common::get_runtime_env("PETIT_SAFE_INSETS");
    EXPECT_TRUE(insets1.has_value() && *insets1 == "12,24,36,48");
    // CPP-03 硬约束：进程内注册严禁调用 POSIX setenv/unsetenv 修改宿主进程全局 environ。
    const char* os_during_dm = std::getenv("PETIT_DISPLAY_MODE");
    const std::string os_during_dm_str = (os_during_dm != nullptr) ? std::string(os_during_dm) : std::string{};
    EXPECT_TRUE(os_during_dm_str == os_before_dm_str);

    // 不断开直接传入空 JSON 对象 "{}" 覆写同一托管快照，必须清理上一轮写入的托管键，绝不残留旧值。
    petit::agent_rt::AgentRuntime second_rt;
    second_rt.init_from_config(".", "{}");
    const auto dm_cleared_inline = petit::common::get_runtime_env("PETIT_DISPLAY_MODE");
    const auto insets_cleared_inline = petit::common::get_runtime_env("PETIT_SAFE_INSETS");
    EXPECT_TRUE(!dm_cleared_inline.has_value());
    EXPECT_TRUE(!insets_cleared_inline.has_value());

    petit_agent_inproc_unregister(h1);

    // 注销后再传入空 JSON 对象 "{}" 注册，同样不得残留任何旧托管值。
    void* h2 = petit::agent_rt::register_inproc_with_api(
        reinterpret_cast<MaaResource*>(&dummy_res),
        api,
        ".",
        "{}",
        capture_log_cb,
        &logs);
    EXPECT_TRUE(h2 != nullptr);
    const auto dm2 = petit::common::get_runtime_env("PETIT_DISPLAY_MODE");
    const auto insets2 = petit::common::get_runtime_env("PETIT_SAFE_INSETS");
    EXPECT_TRUE(!dm2.has_value() || dm2->empty());
    EXPECT_TRUE(!insets2.has_value() || insets2->empty());
    petit_agent_inproc_unregister(h2);
}

void test_inproc_lifecycle_resets_shared_network_quota() {
    auto& quota = petit::services::shared_session_network_quota();
    quota.reset();
    auto exhaust_quota = [&]() {
        EXPECT_TRUE(quota.try_consume(100.0));
        EXPECT_TRUE(quota.try_consume(110.0));
        EXPECT_TRUE(quota.try_consume(120.0));
        EXPECT_TRUE(quota.is_open(130.0));
    };

    // 1. init_from_config（进程内注册）必须重置共享断网熔断配额。
    exhaust_quota();
    g_fake_state = FakeRegistryState{};
    CapturedLogs logs;
    auto api = make_fake_inproc_api();
    int dummy_res = 123;
    void* handle = petit::agent_rt::register_inproc_with_api(
        reinterpret_cast<MaaResource*>(&dummy_res),
        api,
        ".",
        "{}",
        capture_log_cb,
        &logs);
    EXPECT_TRUE(handle != nullptr);
    EXPECT_TRUE(quota.retries_in_window(130.0) == 0 && !quota.is_open(130.0));

    // 2. petit_agent_inproc_reset_stop（复用句柄开启下一轮运行）必须重置共享断网熔断配额。
    exhaust_quota();
    petit_agent_inproc_reset_stop(handle);
    EXPECT_TRUE(quota.retries_in_window(130.0) == 0 && !quota.is_open(130.0));

    // 3. petit_agent_inproc_unregister（会话卸载）必须重置共享断网熔断配额。
    exhaust_quota();
    petit_agent_inproc_unregister(handle);
    EXPECT_TRUE(quota.retries_in_window(130.0) == 0 && !quota.is_open(130.0));
}

void test_onnx_scratch_release_memory() {
    EXPECT_TRUE(petit_agent_inproc_action_count() == 62);

    // 1. 直接验证 OnnxScratch::release_memory() 真正通过空容器 swap 归还堆容量（capacity() == 0）
    petit::perception::onnx::OnnxScratch local_scratch;
    local_scratch.resized_bgr = petit::Image(64, 64, 3, 128);
    local_scratch.input_nchw.assign(1024u, 0.5f);
    local_scratch.output_buf.assign(2048u, 0.25f);
    local_scratch.output_shape = {1, 8, 256};
    EXPECT_TRUE(!local_scratch.resized_bgr.empty());
    EXPECT_TRUE(local_scratch.resized_bgr.data() != nullptr);
    EXPECT_TRUE(local_scratch.input_nchw.capacity() >= 1024u);
    EXPECT_TRUE(local_scratch.output_buf.capacity() >= 2048u);
    EXPECT_TRUE(local_scratch.output_shape.capacity() >= 3u);

    local_scratch.release_memory();
    EXPECT_TRUE(local_scratch.resized_bgr.empty());
    EXPECT_TRUE(local_scratch.resized_bgr.byte_size() == 0u);
    EXPECT_TRUE(local_scratch.resized_bgr.data() == nullptr);
    EXPECT_TRUE(local_scratch.input_nchw.empty() && local_scratch.input_nchw.capacity() == 0u);
    EXPECT_TRUE(local_scratch.output_buf.empty() && local_scratch.output_buf.capacity() == 0u);
    EXPECT_TRUE(local_scratch.output_shape.empty() && local_scratch.output_shape.capacity() == 0u);

    // 2. 验证 petit_agent_inproc_unregister 析构 session 后顺手释放当前线程 TLS 暂存缓冲堆容量
    g_fake_state = FakeRegistryState{};
    CapturedLogs logs;
    auto api = make_fake_inproc_api();
    int dummy_res = 88;
    void* handle = petit::agent_rt::register_inproc_with_api(
        reinterpret_cast<MaaResource*>(&dummy_res),
        api,
        ".",
        "{}",
        capture_log_cb,
        &logs);
    EXPECT_TRUE(handle != nullptr);

    auto& tls = petit::perception::onnx::tls_onnx_scratch();
    tls.resized_bgr = petit::Image(32, 32, 3, 64);
    tls.input_nchw.assign(512u, 1.0f);
    tls.output_buf.assign(512u, 2.0f);
    tls.output_shape = {1, 4, 128};
    EXPECT_TRUE(tls.input_nchw.capacity() >= 512u);
    EXPECT_TRUE(tls.output_buf.capacity() >= 512u);
    EXPECT_TRUE(tls.output_shape.capacity() >= 3u);

    petit_agent_inproc_unregister(handle);
    EXPECT_TRUE(tls.resized_bgr.empty());
    EXPECT_TRUE(tls.resized_bgr.data() == nullptr);
    EXPECT_TRUE(tls.input_nchw.empty() && tls.input_nchw.capacity() == 0u);
    EXPECT_TRUE(tls.output_buf.empty() && tls.output_buf.capacity() == 0u);
    EXPECT_TRUE(tls.output_shape.empty() && tls.output_shape.capacity() == 0u);
}

void test_maa_ocr_provider_crops_roi_and_offsets_boxes() {
    struct MockOcrState {
        int last_w = 0;
        int last_h = 0;
        int last_type = 0;
        std::vector<std::uint8_t> last_pixels;
        std::string last_param;
        int reco_calls = 0;
        std::string response_json;
    };
    static MockOcrState s_ocr;
    s_ocr = MockOcrState{};

    auto api = make_fake_inproc_api();
    api.ImageBufferCreate = []() -> MaaImageBuffer* { return reinterpret_cast<MaaImageBuffer*>(0x1); };
    api.ImageBufferDestroy = [](MaaImageBuffer*) {};
    api.ImageBufferSetRawData = [](MaaImageBuffer*, void* data, int32_t w, int32_t h, int32_t type) -> MaaBool {
        s_ocr.last_w = w;
        s_ocr.last_h = h;
        s_ocr.last_type = type;
        const auto bytes = static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 3u;
        s_ocr.last_pixels.resize(bytes);
        if (data && bytes > 0) std::memcpy(s_ocr.last_pixels.data(), data, bytes);
        return 1;
    };
    api.ContextRunRecognitionDirect = [](MaaContext*, const char*, const char* param, const MaaImageBuffer*) -> MaaRecoId {
        ++s_ocr.reco_calls;
        s_ocr.last_param = param ? param : "";
        return 7;
    };
    api.StringBufferCreate = []() -> MaaStringBuffer* { return reinterpret_cast<MaaStringBuffer*>(0x2); };
    api.StringBufferDestroy = [](MaaStringBuffer*) {};
    api.StringBufferIsEmpty = [](const MaaStringBuffer*) -> MaaBool { return s_ocr.response_json.empty() ? 1 : 0; };
    api.StringBufferGet = [](const MaaStringBuffer*) -> const char* { return s_ocr.response_json.c_str(); };
    api.StringBufferSize = [](const MaaStringBuffer*) -> MaaSize { return s_ocr.response_json.size(); };
    api.TaskerGetRecognitionDetail = [](const MaaTasker*, MaaRecoId, MaaStringBuffer*, MaaStringBuffer*, MaaBool*,
                                        MaaRect*, MaaStringBuffer*, MaaImageBuffer*, MaaImageListBuffer*) -> MaaBool {
        return 1;
    };

    petit::agent_rt::MaaOcrProvider ocr(
        api, reinterpret_cast<MaaContext*>(0x3), reinterpret_cast<MaaTasker*>(0x4));

    petit::Image frame(100, 60, 3);
    frame.fill_bgr(10, 20, 30);
    frame.set_bgr(30, 15, 111, 222, 233);

    // 1. 越界子 ROI：先钳位到 (20,10,80,30)，送紧凑小图并传 {0,0,80,30}，返回值按 (20,10) 精确回算。
    s_ocr.response_json = R"({"filtered":[{"text":"背包已满","score":0.95,"box":[10,5,32,12]}]})";
    const auto hits = ocr.recognize(frame.view(), {20, 10, 200, 30});
    EXPECT_TRUE(s_ocr.reco_calls == 1);
    EXPECT_TRUE(s_ocr.last_w == 80 && s_ocr.last_h == 30 && s_ocr.last_type == 16);
    EXPECT_TRUE(s_ocr.last_param.find("[0,0,80,30]") != std::string::npos);
    const std::size_t off = (static_cast<std::size_t>(5) * 80u + 10u) * 3u;
    EXPECT_TRUE(s_ocr.last_pixels[off + 0] == 111 &&
                s_ocr.last_pixels[off + 1] == 222 &&
                s_ocr.last_pixels[off + 2] == 233);
    EXPECT_TRUE(hits.size() == 1u);
    EXPECT_TRUE(hits[0].box.x == 30 && hits[0].box.y == 15 && hits[0].box.w == 32 && hits[0].box.h == 12);

    // 2. 整帧 ROI：保持零偏移与原整帧语义。
    s_ocr.response_json = R"({"filtered":[{"text":"确认","score":0.92,"box":[4,6,20,10]}]})";
    const auto full_hits = ocr.recognize(frame.view(), {0, 0, 100, 60});
    EXPECT_TRUE(s_ocr.last_w == 100 && s_ocr.last_h == 60);
    EXPECT_TRUE(s_ocr.last_param.find("[0,0,100,60]") != std::string::npos);
    EXPECT_TRUE(full_hits.size() == 1u && full_hits[0].box.x == 4 && full_hits[0].box.y == 6);

    // 3. 完全越界非法 ROI：零调用返回空。
    const auto empty_hits = ocr.recognize(frame.view(), {150, 80, 20, 20});
    EXPECT_TRUE(empty_hits.empty() && s_ocr.reco_calls == 2);
}

void test_audio_arm_disarm_and_demand_callback() {
    // 1. 默认未上膛；arm 后 is_armed == 1；disarm 后立刻清零，feed_pcm16 零 FFT 开销
    petit_agent_inproc_disarm_knock_audio();
    EXPECT_TRUE(petit_agent_inproc_is_knock_audio_armed() == 0);

    const std::uint64_t fft_before = petit::global_knock_audio_gate().hop_fft_count();
    std::vector<int16_t> samples(960, 1200);
    petit_agent_inproc_feed_audio_pcm16(samples.data(), static_cast<int32_t>(samples.size()), 48000);
    EXPECT_TRUE(petit::global_knock_audio_gate().hop_fft_count() == fft_before);

    petit::global_knock_audio_gate().arm(1.0);
    EXPECT_TRUE(petit_agent_inproc_is_knock_audio_armed() == 1);
    petit_agent_inproc_feed_audio_pcm16(samples.data(), static_cast<int32_t>(samples.size()), 48000);
    EXPECT_TRUE(petit::global_knock_audio_gate().hop_fft_count() > fft_before);

    // 2. unregister 必须兜底 disarm 全局碰钩门控
    g_fake_state = FakeRegistryState{};
    CapturedLogs logs;
    auto api = make_fake_inproc_api();
    int dummy_res = 101;
    void* handle = petit::agent_rt::register_inproc_with_api(
        reinterpret_cast<MaaResource*>(&dummy_res),
        api,
        ".",
        "{}",
        capture_log_cb,
        &logs);
    EXPECT_TRUE(handle != nullptr);
    EXPECT_TRUE(petit_agent_inproc_is_knock_audio_armed() == 1);
    petit_agent_inproc_unregister(handle);
    EXPECT_TRUE(petit_agent_inproc_is_knock_audio_armed() == 0);

    // 3. 音频按需回调注册与注销安全无崩溃
    int cb_calls = 0;
    petit_agent_inproc_set_audio_demand_callback(
        [](int32_t, void* ud) {
            if (ud) ++(*static_cast<int*>(ud));
        },
        &cb_calls);
    EXPECT_TRUE(cb_calls == 0);
    petit_agent_inproc_set_audio_demand_callback(nullptr, nullptr);
}

void test_unregister_clears_audio_demand_refs_and_multi_round_reuse() {
    g_fake_state = FakeRegistryState{};
    CapturedLogs logs;
    auto api = make_fake_inproc_api();
    int dummy_res = 202;

    const char* round1_env = R"({
        "PETIT_BACKEND_MODE": "shizuku",
        "PETIT_DISPLAY_MODE": "virtual",
        "PETIT_RUN_ID": "run-001",
        "PETIT_TRACE_ID": "11111111111111111111111111111111",
        "PETIT_SPAN_ID": "1111111111111111"
    })";
    void* handle = petit::agent_rt::register_inproc_with_api(
        reinterpret_cast<MaaResource*>(&dummy_res),
        api,
        ".",
        round1_env,
        capture_log_cb,
        &logs);
    EXPECT_TRUE(handle != nullptr);
    EXPECT_TRUE(g_fake_state.registered.size() == 62u);
    EXPECT_TRUE(g_fake_state.unregistered.empty());

    // 连续多轮 request_stop -> reset_stop -> update_run_env：无需 unregister，保留静态配置并精准刷新追踪键。
    for (int round = 2; round <= 4; ++round) {
        petit_agent_inproc_request_stop(handle);
        petit_agent_inproc_reset_stop(handle);
        const std::string run_id = "run-00" + std::to_string(round);
        const std::string trace_id = std::string(32, static_cast<char>('0' + round));
        const std::string span_id = std::string(16, static_cast<char>('0' + round));
        const std::string patch_json =
            std::string("{\"PETIT_RUN_ID\":\"") + run_id +
            "\",\"PETIT_TRACE_ID\":\"" + trace_id +
            "\",\"PETIT_SPAN_ID\":\"" + span_id +
            "\",\"PETIT_DISPLAY_MODE\":\"forged_must_be_ignored\"}";
        petit_agent_inproc_update_run_env(handle, patch_json.c_str());

        const auto got_run = petit::common::get_runtime_env("PETIT_RUN_ID");
        const auto got_trace = petit::common::get_runtime_env("PETIT_TRACE_ID");
        const auto got_span = petit::common::get_runtime_env("PETIT_SPAN_ID");
        const auto got_dm = petit::common::get_runtime_env("PETIT_DISPLAY_MODE");
        EXPECT_TRUE(got_run.has_value() && *got_run == run_id);
        EXPECT_TRUE(got_trace.has_value() && *got_trace == trace_id);
        EXPECT_TRUE(got_span.has_value() && *got_span == span_id);
        EXPECT_TRUE(got_dm.has_value() && *got_dm == "virtual");
    }
    EXPECT_TRUE(g_fake_state.unregistered.empty());

    // 省略可选追踪键时必须写入 tombstone 清空旧值，避免跨轮串味。
    petit_agent_inproc_update_run_env(handle, R"({"PETIT_RUN_ID":"run-005"})");
    EXPECT_TRUE(petit::common::get_runtime_env("PETIT_RUN_ID") == std::optional<std::string>("run-005"));
    EXPECT_TRUE(!petit::common::get_runtime_env("PETIT_TRACE_ID").has_value());
    EXPECT_TRUE(!petit::common::get_runtime_env("PETIT_SPAN_ID").has_value());
    EXPECT_TRUE(petit::common::get_runtime_env("PETIT_DISPLAY_MODE") == std::optional<std::string>("virtual"));
    petit_agent_inproc_update_run_env(nullptr, "{}");

    // 模拟异常中断残留音频引用计数：unregister 必须在 g_audio_demand_mu 锁下归零，避免下轮误触发音频采集。
    petit::agent_rt::set_audio_demand_refs_for_test(2);
    EXPECT_TRUE(petit::agent_rt::get_audio_demand_refs_for_test() == 2);
    petit_agent_inproc_unregister(handle);
    EXPECT_TRUE(petit::agent_rt::get_audio_demand_refs_for_test() == 0);
    EXPECT_TRUE(g_fake_state.unregistered.size() == 62u);

    int cb_demanded = 0;
    petit_agent_inproc_set_audio_demand_callback(
        [](int32_t demanded, void* ud) {
            if (ud && demanded != 0) ++(*static_cast<int*>(ud));
        },
        &cb_demanded);
    EXPECT_TRUE(cb_demanded == 0);
    petit_agent_inproc_set_audio_demand_callback(nullptr, nullptr);
}

void test_inproc_onnx_benchmark_api_and_new_task_params() {
    // 1. 校验进程内 ONNX 基准测速 C ABI（供 libbridge.so JNI 桥接调用）与安全释放。
    petit_agent_inproc_free_string(nullptr);
    char* empty_json = petit_agent_inproc_run_onnx_benchmark("", 2, 1, 5);
    EXPECT_TRUE(empty_json != nullptr);
    const std::string empty_str(empty_json);
    petit_agent_inproc_free_string(empty_json);
    const auto parsed = petit::parse_json(empty_str);
    EXPECT_TRUE(parsed.ok() && parsed.value.is_object());
    EXPECT_TRUE(parsed.value.find("schema_version") != nullptr &&
                parsed.value.find("schema_version")->as_int() == 1);
    EXPECT_TRUE(parsed.value.find("ok") != nullptr && !parsed.value.find("ok")->as_bool(true));
    EXPECT_TRUE(parsed.value.find("error_code") != nullptr &&
                parsed.value.find("error_code")->as_string() == "MODELS_DIR_EMPTY");

    // 2. 校验 Explore_EnableRhythmFreePress 与 BazaarDaily_AutoReturnHome 参数解析。
    const auto exp_def = petit::ExplorationAssistConfig::from_json("{}");
    EXPECT_TRUE(!exp_def.enable_rhythm_free_press);
    EXPECT_TRUE(!exp_def.has_explicit_rhythm_free_press);
    const auto exp_on = petit::ExplorationAssistConfig::from_json(R"({"enable_rhythm_free_press":true})");
    EXPECT_TRUE(exp_on.enable_rhythm_free_press);
    EXPECT_TRUE(exp_on.has_explicit_rhythm_free_press);

    const auto rhy_on = petit::AutoRhythmConfig::from_json(R"({"enable_rhythm_free_press":true})");
    EXPECT_TRUE(rhy_on.enable_rhythm_free_press && rhy_on.has_explicit_rhythm_free_press);

    const auto baz_def = petit::ClaimBazaarDailyConfig::from_json("{}");
    EXPECT_TRUE(!baz_def.auto_return_home);
    const auto baz_on = petit::ClaimBazaarDailyConfig::from_json(R"({"auto_return_home":true,"max_rounds":15})");
    EXPECT_TRUE(baz_on.auto_return_home && baz_on.max_rounds == 15);
}

} // namespace

int main() {
    test_api_table_validation();
    test_action_count_and_lifecycle();
    test_partial_registration_rollback();
    test_empty_env_json_clears_previous_managed_env();
    test_inproc_lifecycle_resets_shared_network_quota();
    test_onnx_scratch_release_memory();
    test_maa_ocr_provider_crops_roi_and_offsets_boxes();
    test_audio_arm_disarm_and_demand_callback();
    test_unregister_clears_audio_demand_refs_and_multi_round_reuse();
    test_inproc_onnx_benchmark_api_and_new_task_params();
    std::cout << "[test_inproc_agent] ALL PASSED (62 actions + 3 recognitions + benchmark C API verified)\n";
    return 0;
}
