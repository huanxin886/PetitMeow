#include "test_framework.hpp"

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

#include "petit/inproc_agent_api.h"
#include "petit/maa_agent_runtime.hpp"
#include "petit/maa_api_dispatch.hpp"
#include "petit/ort_session.hpp"
#include "petit/perception/onnx/ep_policy.hpp"

namespace {

class ScopedEnvGuard {
public:
    ScopedEnvGuard(const char* key, std::optional<std::string> next_val) : key_(key) {
        if (const char* old = std::getenv(key); old != nullptr) {
            prev_ = std::string(old);
        }
        apply(next_val);
    }
    ~ScopedEnvGuard() { apply(prev_); }

private:
    void apply(const std::optional<std::string>& val) {
#ifdef _WIN32
        _putenv_s(key_.c_str(), val.has_value() ? val->c_str() : "");
#else
        if (val.has_value()) {
            setenv(key_.c_str(), val->c_str(), 1);
        } else {
            unsetenv(key_.c_str());
        }
#endif
    }

    std::string key_;
    std::optional<std::string> prev_;
};

struct EpCaptureState {
    int set_option_calls = 0;
    std::vector<MaaResOption> options;
    std::vector<std::int32_t> values;
    bool next_result = true;
};

EpCaptureState g_ep_cap;

MaaCtrlId MAA_CALL stub_ctrl_touch_down(MaaController*, int32_t, int32_t, int32_t, int32_t) { return 1; }
MaaCtrlId MAA_CALL stub_ctrl_touch_move(MaaController*, int32_t, int32_t, int32_t, int32_t) { return 1; }
MaaCtrlId MAA_CALL stub_ctrl_touch_up(MaaController*, int32_t) { return 1; }
MaaCtrlId MAA_CALL stub_ctrl_swipe_v2(MaaController*, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t) {
    return 1;
}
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
MaaBool MAA_CALL stub_tasker_detail(const MaaTasker*, MaaRecoId, MaaStringBuffer*, MaaStringBuffer*, MaaBool*,
                                    MaaRect*, MaaStringBuffer*, MaaImageBuffer*, MaaImageListBuffer*) {
    return 0;
}
MaaTaskId MAA_CALL stub_tasker_stop(MaaTasker*) { return 1; }
MaaBool MAA_CALL stub_tasker_stopping(const MaaTasker*) { return 0; }
MaaBool MAA_CALL stub_res_reg_act(MaaResource*, const char*, MaaCustomActionCallback, void*) { return 1; }
MaaBool MAA_CALL stub_res_unreg_act(MaaResource*, const char*) { return 1; }
MaaBool MAA_CALL stub_res_reg_reco(MaaResource*, const char*, MaaCustomRecognitionCallback, void*) { return 1; }
MaaBool MAA_CALL stub_res_unreg_reco(MaaResource*, const char*) { return 1; }

MaaBool MAA_CALL capture_res_set_opt(MaaResource*,
                                     MaaResOption opt,
                                     MaaOptionValue val,
                                     MaaOptionValueSize size) {
    ++g_ep_cap.set_option_calls;
    g_ep_cap.options.push_back(opt);
    if (val != nullptr && size >= sizeof(std::int32_t)) {
        g_ep_cap.values.push_back(*static_cast<const std::int32_t*>(val));
    }
    return g_ep_cap.next_result ? 1 : 0;
}

petit::MaaApiTable make_mock_api() {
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
    t.ResourceSetOption = capture_res_set_opt;
    t.ResourceRegisterCustomAction = stub_res_reg_act;
    t.ResourceUnregisterCustomAction = stub_res_unreg_act;
    t.ResourceRegisterCustomRecognition = stub_res_reg_reco;
    t.ResourceUnregisterCustomRecognition = stub_res_unreg_reco;
    return t;
}

void noop_log_cb(const char*, int32_t, void*) {}

} // namespace

PETIT_TEST(EpPolicyParsingAndDispatchPlanV01) {
    using namespace petit;

    // 1. 基础枚举解析与 MaaFramework 常量映射保持不变，新增显式 Ncnn 档位。
    EXPECT_EQ(parse_inference_ep("auto"), InferenceEp::Auto);
    EXPECT_EQ(parse_inference_ep("ncnn"), InferenceEp::Ncnn);
    EXPECT_EQ(parse_inference_ep(" NCNN "), InferenceEp::Ncnn);
    EXPECT_EQ(parse_inference_ep("cpu"), InferenceEp::Cpu);
    EXPECT_EQ(parse_inference_ep("nnapi"), InferenceEp::Auto);
    EXPECT_EQ(std::string(inference_ep_to_string(InferenceEp::Ncnn)), "ncnn");
    EXPECT_EQ(inference_ep_to_maa_value(InferenceEp::Auto), 0);
    EXPECT_EQ(inference_ep_to_maa_value(InferenceEp::Ncnn), 0);
    EXPECT_EQ(inference_ep_to_maa_value(InferenceEp::Cpu), 1);

    // 2. V-01 核心判据：当本端默认走纯 CPU 时，Auto 与 Ncnn 均向 MaaFramework 显式下发 CPU(1)，不跳过设置。
    {
        const auto plan = resolve_maa_ep_dispatch_plan(InferenceEp::Auto, /*local_auto_uses_cpu=*/true);
        EXPECT_EQ(plan.effective_ep, InferenceEp::Cpu);
        EXPECT_EQ(plan.maa_ep_value, 1);
        EXPECT_FALSE(plan.skip_auto);
    }
    {
        const auto plan = resolve_maa_ep_dispatch_plan(InferenceEp::Ncnn, /*local_auto_uses_cpu=*/true);
        EXPECT_EQ(plan.effective_ep, InferenceEp::Cpu);
        EXPECT_EQ(plan.maa_ep_value, 1);
        EXPECT_FALSE(plan.skip_auto);
    }
    {
        const auto plan = resolve_maa_ep_dispatch_plan(InferenceEp::Cpu, /*local_auto_uses_cpu=*/true);
        EXPECT_EQ(plan.effective_ep, InferenceEp::Cpu);
        EXPECT_EQ(plan.maa_ep_value, 1);
        EXPECT_FALSE(plan.skip_auto);
    }
    {
        const auto plan = resolve_maa_ep_dispatch_plan(InferenceEp::Cpu, /*local_auto_uses_cpu=*/false);
        EXPECT_EQ(plan.effective_ep, InferenceEp::Cpu);
        EXPECT_EQ(plan.maa_ep_value, 1);
        EXPECT_FALSE(plan.skip_auto);
    }
    {
        // 仅当显式开启实验性非纯 CPU Auto 时才保留 Auto 跳过语义。
        const auto plan = resolve_maa_ep_dispatch_plan(InferenceEp::Auto, /*local_auto_uses_cpu=*/false);
        EXPECT_EQ(plan.effective_ep, InferenceEp::Auto);
        EXPECT_EQ(plan.maa_ep_value, 0);
        EXPECT_TRUE(plan.skip_auto);
    }

    // 3. 进程环境开关 ort_auto_uses_cpu_only 默认返回 true（XNNPACK 默认禁用）。
    {
        ScopedEnvGuard g1("PETIT_ORT_ENABLE_XNNPACK", std::nullopt);
        ScopedEnvGuard g2("PETIT_ORT_DISABLE_XNNPACK", std::nullopt);
        EXPECT_TRUE(ort_auto_uses_cpu_only());
    }

    // 4. PETIT_NCNN_FP16 开关解析：默认 true，0/false/off/fp32 关闭 FP16 直走 FP32 兼容模式。
    EXPECT_TRUE(parse_ncnn_fp16_flag(""));
    EXPECT_TRUE(parse_ncnn_fp16_flag("1"));
    EXPECT_TRUE(parse_ncnn_fp16_flag("true"));
    EXPECT_FALSE(parse_ncnn_fp16_flag("0"));
    EXPECT_FALSE(parse_ncnn_fp16_flag("false"));
    EXPECT_FALSE(parse_ncnn_fp16_flag("OFF"));
    EXPECT_FALSE(parse_ncnn_fp16_flag("fp32"));
    {
        ScopedEnvGuard g("PETIT_NCNN_FP16", std::nullopt);
        EXPECT_TRUE(read_ncnn_fp16_from_env());
    }
    {
        ScopedEnvGuard g("PETIT_NCNN_FP16", std::string("0"));
        EXPECT_FALSE(read_ncnn_fp16_from_env());
    }
    {
        ScopedEnvGuard g1("PETIT_ORT_ENABLE_XNNPACK", "1");
        ScopedEnvGuard g2("PETIT_ORT_DISABLE_XNNPACK", std::nullopt);
        EXPECT_FALSE(ort_auto_uses_cpu_only());
    }
    {
        ScopedEnvGuard g1("PETIT_ORT_ENABLE_XNNPACK", "1");
        ScopedEnvGuard g2("PETIT_ORT_DISABLE_XNNPACK", "1");
        EXPECT_TRUE(ort_auto_uses_cpu_only());
    }
}

PETIT_TEST(InprocRegistrationExplicitlyLocksMaaCpuEpOnDefaultAutoV01) {
    // 1. 默认环境 + PETIT_INFERENCE_EP=auto：register_inproc_with_api 必须主动向 MaaResource 锁定 CPU(1)。
    {
        ScopedEnvGuard g1("PETIT_ORT_ENABLE_XNNPACK", std::nullopt);
        ScopedEnvGuard g2("PETIT_ORT_DISABLE_XNNPACK", std::nullopt);
        g_ep_cap = EpCaptureState{};
        auto api = make_mock_api();
        int dummy_res = 7;

        void* handle = petit::agent_rt::register_inproc_with_api(
            reinterpret_cast<MaaResource*>(&dummy_res),
            api,
            ".",
            R"({"PETIT_INFERENCE_EP":"auto"})",
            noop_log_cb,
            nullptr);
        EXPECT_TRUE(handle != nullptr);
        EXPECT_EQ(g_ep_cap.set_option_calls, 1);
        EXPECT_EQ(g_ep_cap.options.size(), std::size_t{1});
        EXPECT_EQ(g_ep_cap.options[0], MaaResOption_InferenceExecutionProvider);
        EXPECT_EQ(g_ep_cap.values.size(), std::size_t{1});
        EXPECT_EQ(g_ep_cap.values[0], 1);
        petit_agent_inproc_unregister(handle);
    }

    // 2. ResourceSetOption 失败时不得误锁存，允许后续 ActionSession 再次尝试（保留状态机重试契约）。
    {
        bool ep_applied = false;
        std::int32_t last_val = 0;
        int calls = 0;
        const auto plan = petit::resolve_maa_ep_dispatch_plan(petit::InferenceEp::Auto, true);
        const auto fail_res = petit::apply_inference_ep_option_state(
            ep_applied, last_val, plan.maa_ep_value, plan.skip_auto,
            [&](std::int32_t v) {
                ++calls;
                EXPECT_EQ(v, 1);
                return false;
            });
        EXPECT_EQ(fail_res, petit::EpApplyOutcome::Failed);
        EXPECT_FALSE(ep_applied);
        EXPECT_EQ(calls, 1);

        const auto ok_res = petit::apply_inference_ep_option_state(
            ep_applied, last_val, plan.maa_ep_value, plan.skip_auto,
            [&](std::int32_t v) {
                ++calls;
                return v == 1;
            });
        EXPECT_EQ(ok_res, petit::EpApplyOutcome::Applied);
        EXPECT_TRUE(ep_applied);
        EXPECT_EQ(last_val, 1);
        EXPECT_EQ(calls, 2);

        const auto dup_res = petit::apply_inference_ep_option_state(
            ep_applied, last_val, plan.maa_ep_value, plan.skip_auto,
            [&](std::int32_t) {
                ++calls;
                return true;
            });
        EXPECT_EQ(dup_res, petit::EpApplyOutcome::AlreadyApplied);
        EXPECT_EQ(calls, 2);
    }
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
    std::cout << "[test_ep_policy] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
