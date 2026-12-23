#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "petit/common/runtime/op_tracer.hpp"
#include "petit/common/runtime/telemetry.hpp"
#include "petit/fishing_funnel.hpp"
#include "petit/json_lite.hpp"
#include "petit/maa_agent_runtime.hpp"
#include "petit/maa_api_dispatch.hpp"
#include "petit/model_metrics.hpp"
#include "petit/task_metric_stream.hpp"
#include "petit/tasks.hpp"
#include "test_framework.hpp"

namespace {

using namespace petit;
using namespace petit::common;

struct FakeIntegNsClock {
    std::int64_t current_ns = 1'000'000'000LL;

    void advance_ms(double ms) noexcept {
        current_ns += static_cast<std::int64_t>(std::llround(ms * 1'000'000.0));
    }

    static std::int64_t now_ns(void* ctx) noexcept {
        return static_cast<const FakeIntegNsClock*>(ctx)->current_ns;
    }
};

// ---- 11. FishingFunnel 结构化发射 + 归因四元组 + 保留原中文摘要 ----
PETIT_TEST(FishingFunnelStructuredMetricAndChineseSummaryPreserved) {
    TaskContext ctx;
    std::vector<std::string> lines;
    ctx.log = [&](std::string_view s) { lines.emplace_back(s); };
    ActiveTaskContext owner{};
    owner.execution_id = "run-u2-test";
    owner.task_instance_id = "inst-u2-1";
    owner.task_attempt = 2;
    bind_task_metrics(ctx, owner);

    FishingFunnel funnel;
    for (int i = 0; i < 10; ++i) funnel.record_cast();
    for (int i = 0; i < 8; ++i) funnel.record_catch();
    funnel.record_pre_bite_escape();
    funnel.record_hooked_lost();
    funnel.record_empty_cast();
    funnel.record_verify_reject();
    funnel.record_aim_cancel();

    const std::string cn = funnel.format_summary_cn(120.0);
    EXPECT_TRUE(cn.find("钓鱼诊断漏斗") != std::string::npos);
    EXPECT_TRUE(cn.find("抛竿 10") != std::string::npos);
    EXPECT_TRUE(cn.find("上鱼 8") != std::string::npos);

    funnel.emit_summary_metric(ctx, "PetitFixedFishing");
    EXPECT_EQ(lines.size(), 1u);
    EXPECT_TRUE(lines[0].starts_with(kPrefixMetric));
    auto parsed = parse_json(lines[0].substr(kPrefixMetric.size()));
    EXPECT_TRUE(parsed.ok() && parsed.value.is_object());
    const JsonValue& ev = parsed.value;
    EXPECT_EQ(ev.find("event")->as_string(), std::string("fishing_funnel_summary"));
    EXPECT_EQ(ev.find("schema_version")->as_int(), 2);
    EXPECT_EQ(ev.find("task")->as_string(), std::string("PetitFixedFishing"));
    EXPECT_EQ(ev.find("casts")->as_int(), 10);
    EXPECT_EQ(ev.find("catches")->as_int(), 8);
    EXPECT_EQ(ev.find("pre_bite_escape")->as_int(), 1);
    EXPECT_EQ(ev.find("hooked_lost")->as_int(), 1);
    EXPECT_EQ(ev.find("empty_casts")->as_int(), 1);
    EXPECT_EQ(ev.find("verify_rejects")->as_int(), 1);
    EXPECT_EQ(ev.find("aim_cancels")->as_int(), 1);
    EXPECT_EQ(ev.find("metric_run")->as_string(), std::string("run-u2-test"));
    EXPECT_EQ(ev.find("metric_instance")->as_string(), std::string("inst-u2-1"));
    EXPECT_EQ(ev.find("metric_attempt")->as_string(), std::string("2"));
    EXPECT_TRUE(ev.find("metric_seq") != nullptr && !ev.find("metric_seq")->as_string().empty());
}

// ---- 12. OperationTracer 挂接 TaskContext::protocol_emitter() 与 bind_task_metrics 归因联动 ----
PETIT_TEST(OperationTracerWithBindTaskMetricsAttribution) {
    FakeIntegNsClock clk;
    TaskContext ctx;
    std::vector<JsonValue> events;
    ctx.log = [&](std::string_view line) {
        if (line.starts_with(kPrefixMetric)) {
            auto parsed = parse_json(line.substr(kPrefixMetric.size()));
            if (parsed.ok() && parsed.value.is_object()) events.push_back(std::move(parsed.value));
        }
    };
    ActiveTaskContext owner{};
    owner.execution_id = "run-u2-attr";
    owner.task_instance_id = "inst-u2-9";
    owner.task_attempt = 1;
    bind_task_metrics(ctx, owner);

    OperationTracer tracer("PetitAutoCraft", "PetitAutoCraft", "craft_shop",
                           ctx.protocol_emitter(), &FakeIntegNsClock::now_ns, &clk);
    ctx.tracer = &tracer;
    ScopedOpTracerBinding bind(&tracer);
    {
        PETIT_OP_ROUND(ctx);
        PETIT_OP_SPAN(OpCategory::Action, "craft");
        clk.advance_ms(45.0);
    }
    EXPECT_TRUE(tracer.flush_task_timing());
    EXPECT_EQ(events.size(), 2u);
    EXPECT_EQ(events[0].find("event")->as_string(), std::string("round_metrics"));
    EXPECT_EQ(events[0].find("metric_run")->as_string(), std::string("run-u2-attr"));
    EXPECT_EQ(events[0].find("metric_instance")->as_string(), std::string("inst-u2-9"));
    EXPECT_EQ(events[0].find("metric_attempt")->as_string(), std::string("1"));
    const std::string seq0 = events[0].find("metric_seq")->as_string();
    EXPECT_TRUE(!seq0.empty());
    EXPECT_EQ(events[1].find("event")->as_string(), std::string("task_timing"));
    EXPECT_EQ(events[1].find("metric_run")->as_string(), std::string("run-u2-attr"));
    EXPECT_EQ(events[1].find("metric_instance")->as_string(), std::string("inst-u2-9"));
    EXPECT_EQ(events[1].find("metric_attempt")->as_string(), std::string("1"));
    const std::string seq1 = events[1].find("metric_seq")->as_string();
    EXPECT_TRUE(!seq1.empty() && std::stoull(seq1) == std::stoull(seq0) + 1u);
}

// ---- 13. run_guarded_action 早退与异常分支下 task_timing 严格先于 TASK_RESULT 发出 ----
struct U2MockMaa {
    int tasker = 1;
    int ctrl = 2;
    int ctx = 3;
    std::vector<std::uint8_t> img;
} g_u2_maa;

MaaCtrlId MAA_CALL u2_c4(MaaController*, int32_t, int32_t, int32_t, int32_t) { return 1; }
MaaCtrlId MAA_CALL u2_c1(MaaController*, int32_t) { return 1; }
MaaCtrlId MAA_CALL u2_sw(MaaController*, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t) { return 1; }
MaaCtrlId MAA_CALL u2_cs(MaaController*, const char*) { return 1; }
MaaCtrlId MAA_CALL u2_sc(MaaController*) { return 1; }
MaaStatus MAA_CALL u2_wt(const MaaController*, MaaCtrlId) { return MaaStatus_Succeeded; }
MaaBool MAA_CALL u2_ci(const MaaController*, MaaImageBuffer*) { return g_u2_maa.img.empty() ? 0 : 1; }
MaaBool MAA_CALL u2_rs(const MaaController*, int32_t* w, int32_t* h) {
    if (w) *w = 1280;
    if (h) *h = 720;
    return 1;
}
MaaBool MAA_CALL u2_in(const MaaController*, MaaStringBuffer*) { return 0; }
MaaImageBuffer* MAA_CALL u2_ic(void) { return reinterpret_cast<MaaImageBuffer*>(&g_u2_maa.img); }
void MAA_CALL u2_id(MaaImageBuffer*) {}
MaaBool MAA_CALL u2_ie(const MaaImageBuffer*) { return g_u2_maa.img.empty() ? 1 : 0; }
int32_t MAA_CALL u2_i16(const MaaImageBuffer*) { return 16; }
int32_t MAA_CALL u2_i3(const MaaImageBuffer*) { return 3; }
void* MAA_CALL u2_ir(const MaaImageBuffer*) { return g_u2_maa.img.empty() ? nullptr : g_u2_maa.img.data(); }
MaaBool MAA_CALL u2_is(MaaImageBuffer*, void*, int32_t, int32_t, int32_t) { return 1; }
MaaStringBuffer* MAA_CALL u2_sc2(void) { return reinterpret_cast<MaaStringBuffer*>(&g_u2_maa.ctx); }
void MAA_CALL u2_sd(MaaStringBuffer*) {}
MaaBool MAA_CALL u2_se(const MaaStringBuffer*) { return 1; }
const char* MAA_CALL u2_sg(const MaaStringBuffer*) { return ""; }
MaaSize MAA_CALL u2_ss(const MaaStringBuffer*) { return 0; }
MaaTasker* MAA_CALL u2_gt(const MaaContext*) { return reinterpret_cast<MaaTasker*>(&g_u2_maa.tasker); }
MaaRecoId MAA_CALL u2_rc(MaaContext*, const char*, const char*, const MaaImageBuffer*) { return 0; }
MaaController* MAA_CALL u2_gc(const MaaTasker*) { return reinterpret_cast<MaaController*>(&g_u2_maa.ctrl); }
MaaResource* MAA_CALL u2_gr(const MaaTasker*) { return nullptr; }
MaaBool MAA_CALL u2_gd(const MaaTasker*, MaaRecoId, MaaStringBuffer*, MaaStringBuffer*,
                       MaaBool*, MaaRect*, MaaStringBuffer*, MaaImageBuffer*, MaaImageListBuffer*) { return 0; }
MaaTaskId MAA_CALL u2_st(MaaTasker*) { return 1; }
MaaBool MAA_CALL u2_sp(const MaaTasker*) { return 0; }
MaaBool MAA_CALL u2_ro(MaaResource*, MaaResOption, MaaOptionValue, MaaOptionValueSize) { return 1; }

MaaApiTable make_u2_mock_api() {
    MaaApiTable t{};
    t.ControllerPostTouchDown = u2_c4; t.ControllerPostTouchMove = u2_c4; t.ControllerPostTouchUp = u2_c1;
    t.ControllerPostSwipeV2 = u2_sw; t.ControllerPostClickKey = u2_c1; t.ControllerPostInputText = u2_cs;
    t.ControllerPostStartApp = u2_cs; t.ControllerPostScreencap = u2_sc; t.ControllerWait = u2_wt;
    t.ControllerCachedImage = u2_ci; t.ControllerGetResolution = u2_rs; t.ControllerGetInfo = u2_in;
    t.ImageBufferCreate = u2_ic; t.ImageBufferDestroy = u2_id; t.ImageBufferIsEmpty = u2_ie;
    t.ImageBufferWidth = u2_i16; t.ImageBufferHeight = u2_i16; t.ImageBufferChannels = u2_i3;
    t.ImageBufferGetRawData = u2_ir; t.ImageBufferSetRawData = u2_is;
    t.StringBufferCreate = u2_sc2; t.StringBufferDestroy = u2_sd; t.StringBufferIsEmpty = u2_se;
    t.StringBufferGet = u2_sg; t.StringBufferSize = u2_ss;
    t.ContextGetTasker = u2_gt; t.ContextRunRecognitionDirect = u2_rc; t.ContextRunRecognition = u2_rc;
    t.TaskerGetController = u2_gc; t.TaskerGetResource = u2_gr; t.TaskerGetRecognitionDetail = u2_gd;
    t.TaskerPostStop = u2_st; t.TaskerStopping = u2_sp; t.ResourceSetOption = u2_ro;
    return t;
}

PETIT_TEST(GuardedActionFlushesTaskTimingBeforeTaskResultOnEarlyExitAndException) {
    const MaaApiTable api = make_u2_mock_api();
    g_u2_maa.img.assign(16u * 16u * 3u, 64u);
    std::vector<std::string> lines;
    auto cb = [](const char* line, int, void* ud) {
        if (line && ud) static_cast<std::vector<std::string>*>(ud)->emplace_back(line);
    };
    agent_rt::AgentRuntime rt{};
    rt.api = &api;
    rt.log_sink = {cb, &lines};
    auto* fake_ctx = reinterpret_cast<MaaContext*>(&g_u2_maa.ctx);

    auto find_indices = [&]() -> std::tuple<int, int, int> {
        int tt_idx = -1, tr_idx = -1, tt_cnt = 0;
        for (int i = 0; i < static_cast<int>(lines.size()); ++i) {
            if (lines[i].starts_with(kPrefixMetric) &&
                lines[i].find("\"event\":\"task_timing\"") != std::string::npos) {
                if (tt_idx < 0) tt_idx = i;
                ++tt_cnt;
            }
            if (lines[i].starts_with(kPrefixTaskResult) && tr_idx < 0) tr_idx = i;
        }
        return {tt_idx, tr_idx, tt_cnt};
    };

    // 场景 A：config_ack 语义校验失败早退（传入不匹配的 semanticHash）。
    lines.clear();
    const char* bad_stamp =
        R"({"_petit_stamp":{"schemaVersion":2,"sessionId":"s1","taskInstanceId":"i1","taskName":"PetitClaimMail","action":"PetitClaimMail","sequence":1,"configHash":"c1","semanticHash":"0000000000000000"}})";
    const MaaBool ack_rc = agent_rt::run_guarded_action(
        fake_ctx, bad_stamp, &rt, "PetitClaimMail", false,
        [](TaskContext&, std::string_view) { return true; }, true);
    EXPECT_EQ(ack_rc, 0);
    const auto [ack_tt, ack_tr, ack_cnt] = find_indices();
    EXPECT_EQ(ack_cnt, 1);
    EXPECT_TRUE(ack_tt >= 0 && ack_tr >= 0 && ack_tt < ack_tr);

    // 场景 B：回调记录 Span 后抛出异常，验证 task_timing 含该 Span 且严格先于 TASK_RESULT 发出。
    lines.clear();
    const MaaBool exc_rc = agent_rt::run_guarded_action(
        fake_ctx, "{}", &rt, "PetitClaimMail", false,
        [](TaskContext&, std::string_view) -> bool {
            PETIT_OP_SPAN(OpCategory::Action, "before_boom");
            throw std::runtime_error("intentional_u2_boom");
        },
        true);
    EXPECT_EQ(exc_rc, 0);
    const auto [exc_tt, exc_tr, exc_cnt] = find_indices();
    EXPECT_EQ(exc_cnt, 1);
    EXPECT_TRUE(exc_tt >= 0 && exc_tr >= 0 && exc_tt < exc_tr);
    EXPECT_TRUE(lines[exc_tt].find("\"before_boom\"") != std::string::npos);

    // 场景 C：内层业务主动发 TASK_RESULT + ModelMetricsRegistry 推理记录，
    // 验证 task_timing 与 model_inference_summary 均携带完整四元归属且严格先于内层 TASK_RESULT 发出。
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto tmp_dir = std::filesystem::temp_directory_path() / ("petit_u2_rt_" + std::to_string(stamp));
    std::filesystem::create_directories(tmp_dir);
    struct DirCleanup {
        std::filesystem::path p;
        ~DirCleanup() {
            std::error_code ec;
            std::filesystem::remove_all(p, ec);
        }
    } cleanup{tmp_dir};
    {
        std::ofstream ofs(tmp_dir / "active_task.json", std::ios::binary | std::ios::trunc);
        ofs << R"({"executionId":"exec-u2-inner","taskInstanceId":"inst-u2-inner","taskAttempt":3,"displayGeneration":5,"taskName":"FixedFishing","entry":"PetitFixedFishing","resultFile":"res_u2.json"})";
    }
    rt.result_dir = tmp_dir;
    ModelMetricsRegistry::instance().reset_for_tests();
    lines.clear();

    const MaaBool inner_rc = agent_rt::run_guarded_action(
        fake_ctx, "{}", &rt, "PetitFixedFishing", false,
        [](TaskContext& tctx, std::string_view) -> bool {
            {
                PETIT_OP_SPAN(OpCategory::Action, "inner_work");
                ModelMetricsRegistry::instance().record("fishing/fish_det", 14.5, true);
            }
            tctx.emit_task_result(R"({"action":"PetitFixedFishing","ok":true,"outcome":"SUCCEEDED"})");
            return true;
        },
        true);
    EXPECT_EQ(inner_rc, 1);

    int tt_i = -1, mm_i = -1, tr_i = -1;
    int tt_n = 0, mm_n = 0;
    for (int i = 0; i < static_cast<int>(lines.size()); ++i) {
        if (lines[i].starts_with(kPrefixMetric)) {
            if (lines[i].find("\"event\":\"task_timing\"") != std::string::npos) {
                if (tt_i < 0) tt_i = i;
                ++tt_n;
            }
            if (lines[i].find("\"event\":\"model_inference_summary\"") != std::string::npos) {
                if (mm_i < 0) mm_i = i;
                ++mm_n;
            }
        }
        if (lines[i].starts_with(kPrefixTaskResult) && tr_i < 0) tr_i = i;
    }
    EXPECT_EQ(tt_n, 1);
    EXPECT_EQ(mm_n, 1);
    EXPECT_TRUE(tt_i >= 0 && mm_i >= 0 && tr_i >= 0);
    EXPECT_TRUE(tt_i < tr_i);
    EXPECT_TRUE(mm_i < tr_i);

    auto check_attr = [](const std::string& line, std::string_view expected_event) {
        auto parsed = parse_json(std::string_view(line).substr(kPrefixMetric.size()));
        EXPECT_TRUE(parsed.ok() && parsed.value.is_object());
        const JsonValue& ev = parsed.value;
        EXPECT_EQ(ev.find("event")->as_string(), std::string(expected_event));
        EXPECT_EQ(ev.find("metric_run")->as_string(), std::string("exec-u2-inner"));
        EXPECT_EQ(ev.find("metric_instance")->as_string(), std::string("inst-u2-inner"));
        EXPECT_EQ(ev.find("metric_attempt")->as_string(), std::string("3"));
        EXPECT_TRUE(ev.find("metric_seq") != nullptr && !ev.find("metric_seq")->as_string().empty());
        return ev;
    };
    const JsonValue tt_ev = check_attr(lines[tt_i], "task_timing");
    const JsonValue mm_ev = check_attr(lines[mm_i], "model_inference_summary");
    EXPECT_EQ(tt_ev.find("task")->as_string(), std::string("FixedFishing"));
    EXPECT_EQ(mm_ev.find("task")->as_string(), std::string("FixedFishing"));
    EXPECT_EQ(mm_ev.find("model")->as_string(), std::string("fishing/fish_det"));
}

} // namespace
