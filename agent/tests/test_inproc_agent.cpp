#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "petit/inproc_agent_api.h"
#include "petit/maa_agent_runtime.hpp"
#include "petit/maa_api_dispatch.hpp"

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
    int fail_on_index = -1;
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
}

void test_action_count_and_lifecycle() {
    EXPECT_TRUE(petit_agent_inproc_action_count() == 41);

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
    EXPECT_TRUE(g_fake_state.registered.size() == 41u);
    EXPECT_TRUE(g_fake_state.unregistered.empty());

    bool saw_inproc_diag = false;
    for (const auto& [line, is_err] : logs.lines) {
        if (!is_err && line.find("已进程内直连注册 41 个自定义 Action") != std::string::npos) {
            saw_inproc_diag = true;
        }
    }
    EXPECT_TRUE(saw_inproc_diag);

    petit_agent_inproc_request_stop(handle);
    petit_agent_inproc_reset_stop(handle);
    petit_agent_inproc_unregister(handle);
    EXPECT_TRUE(g_fake_state.unregistered.size() == 41u);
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
}

void test_empty_env_json_clears_previous_managed_env() {
    g_fake_state = FakeRegistryState{};
    CapturedLogs logs;
    auto api = make_fake_inproc_api();
    int dummy_res = 77;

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
    const char* dm1 = std::getenv("PETIT_DISPLAY_MODE");
    EXPECT_TRUE(dm1 != nullptr && std::string(dm1) == "primary");
    petit_agent_inproc_unregister(h1);

    // 传入空 JSON 对象 "{}" 时必须清理上一轮写入的托管环境变量，不能残留旧值
    void* h2 = petit::agent_rt::register_inproc_with_api(
        reinterpret_cast<MaaResource*>(&dummy_res),
        api,
        ".",
        "{}",
        capture_log_cb,
        &logs);
    EXPECT_TRUE(h2 != nullptr);
    const char* dm2 = std::getenv("PETIT_DISPLAY_MODE");
    const char* insets2 = std::getenv("PETIT_SAFE_INSETS");
    EXPECT_TRUE(dm2 == nullptr || dm2[0] == '\0');
    EXPECT_TRUE(insets2 == nullptr || insets2[0] == '\0');
    petit_agent_inproc_unregister(h2);
}

} // namespace

int main() {
    test_api_table_validation();
    test_action_count_and_lifecycle();
    test_partial_registration_rollback();
    test_empty_env_json_clears_previous_managed_env();
    std::cout << "[test_inproc_agent] ALL PASSED (41 actions verified)\n";
    return 0;
}
